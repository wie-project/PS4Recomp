// Frame generation, Metal part (ps4_framegen.h, ps4_framegen_metal.h). Every texture is made once
// per working size (a size change remakes them), lives in the default hazard-tracked mode on the
// presenter's own queue and is never put in a residency set, so the GPU memory rules of the
// renderer (safe residency order, hard cap) are not touched; the device-allocated delta is what
// the hard cap sees and is logged.
#import "ps4_framegen_metal.h"
#import <MetalFX/MetalFX.h>
#include "ps4_framegen.h"
#include "ps4_framegen_msl.h"

typedef struct {
    int radius, window, prior, subpixel;
    float lambda, zero_bias;
} FgSearchPrm;

@implementation PS4FrameGen {
    id<MTLDevice> _dev;
    int _lines;
    id<MTLComputePipelineState> _resize, _luma, _down, _search, _median, _motionPso;
    id _fi; // id<MTLFXFrameInterpolator> (macOS 26+)
    id<MTLTexture> _ring[2];
    id<MTLTexture> _lum[2][PS4_FG_LEVELS + 1]; // [ring][level 1..4]
    id<MTLTexture> _flow[PS4_FG_LEVELS + 1], _tmp[PS4_FG_LEVELS + 1];
    id<MTLTexture> _mv, _depth, _out;
    id<MTLTexture> _full; // the generated picture at the source size (the presenter shows both at one size)
    id<MTLFence> _fence;
    int _cur;
    int _have;          // frames in the ring since the last reset (0..2)
    int _evals;         // evaluations since the last reset
    bool _depthCleared;
    unsigned _w, _h;
    double _mib;
    bool _lastReset;
    bool _fiPrimed; // the interpolator has had an evaluation since it was made
    int _finest; // finest searched level (1, or 2 = vectors per 4 x 4 working pixels)
}
@synthesize motionOnly = _motionOnly;

static id<MTLComputePipelineState> fg_pso(id<MTLDevice> d, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> f = [lib newFunctionWithName:name];
    if (!f) return nil;
    NSError *err = nil;
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:f error:&err];
    if (!p) fprintf(stderr, "[framegen] pipeline %s: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return p;
}

+ (instancetype)frameGenWithDevice:(id<MTLDevice>)device lines:(int)lines why:(const char **)why {
    const char *dummy = NULL;
    if (!why) why = &dummy;
    if (@available(macOS 26.0, *)) {
        if (!device || ![MTLFXFrameInterpolatorDescriptor supportsDevice:device]) {
            *why = "MetalFX frame interpolation is not supported on this GPU";
            return nil;
        }
    } else {
        *why = "MetalFX frame interpolation needs macOS 26";
        return nil;
    }
    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@PS4_FRAMEGEN_MSL options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "[framegen] shaders: %s\n", err.localizedDescription.UTF8String);
        *why = "the motion search shaders did not build";
        return nil;
    }
    PS4FrameGen *g = [PS4FrameGen new];
    g->_dev = device;
    g->_lines = lines;
    const char *fe = getenv("PS4_FRAMEGEN_FINEST");
    g->_finest = (fe && !strcmp(fe, "1")) ? 1 : (fe && !strcmp(fe, "2")) ? 2 : PS4_FG_FINEST_DEFAULT;
    g->_resize = fg_pso(device, lib, @"fg_resize");
    g->_luma = fg_pso(device, lib, @"fg_luma");
    g->_down = fg_pso(device, lib, @"fg_down");
    g->_search = fg_pso(device, lib, @"fg_search");
    g->_median = fg_pso(device, lib, @"fg_median");
    g->_motionPso = fg_pso(device, lib, @"fg_motion");
    g->_fence = [device newFence];
    if (!g->_resize || !g->_luma || !g->_down || !g->_search || !g->_median || !g->_motionPso || !g->_fence) {
        *why = "the motion search pipelines did not build";
        return nil;
    }
    return g;
}

- (unsigned)width { return _w; }
- (unsigned)height { return _h; }
- (double)mib { return _mib; }
- (id<MTLTexture>)previous { return _ring[1 - _cur]; }
- (id<MTLTexture>)current { return _ring[_cur]; }
- (id<MTLTexture>)motion { return _mv; }
- (id<MTLTexture>)generated { return _out; }
- (bool)lastWasReset { return _lastReset; }

static id<MTLTexture> fg_tex(id<MTLDevice> d, MTLPixelFormat f, unsigned w, unsigned h, MTLTextureUsage u) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = u;
    return [d newTextureWithDescriptor:td];
}

- (void)drop {
    _fi = nil;
    _ring[0] = _ring[1] = nil;
    for (int r = 0; r < 2; r++)
        for (int l = 0; l <= PS4_FG_LEVELS; l++) _lum[r][l] = nil;
    for (int l = 0; l <= PS4_FG_LEVELS; l++) _flow[l] = _tmp[l] = nil;
    _mv = _depth = _out = _full = nil;
    _w = _h = 0;
    _have = _evals = 0;
    _fiPrimed = false;
    _depthCleared = false;
}

- (bool)fit:(unsigned)w h:(unsigned)h API_AVAILABLE(macos(26.0)) {
    if (_fi && _w == w && _h == h) return true;
    [self drop];
    const uint64_t before = _dev.currentAllocatedSize;
    MTLFXFrameInterpolatorDescriptor *d = [MTLFXFrameInterpolatorDescriptor new];
    d.colorTextureFormat = MTLPixelFormatBGRA8Unorm;
    d.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
    d.depthTextureFormat = MTLPixelFormatDepth32Float;
    d.motionTextureFormat = MTLPixelFormatRG16Float;
    d.inputWidth = d.outputWidth = w;
    d.inputHeight = d.outputHeight = h;
    id<MTLFXFrameInterpolator> fi = [d newFrameInterpolatorWithDevice:_dev];
    if (!fi) {
        fprintf(stderr, "[framegen] MetalFX made no interpolator for %ux%u\n", w, h);
        return false;
    }
    const MTLTextureUsage col = fi.colorTextureUsage | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    _ring[0] = fg_tex(_dev, MTLPixelFormatBGRA8Unorm, w, h, col);
    _ring[1] = fg_tex(_dev, MTLPixelFormatBGRA8Unorm, w, h, col);
    _mv = fg_tex(_dev, MTLPixelFormatRG16Float, w, h, fi.motionTextureUsage | MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
    _depth = fg_tex(_dev, MTLPixelFormatDepth32Float, w, h, fi.depthTextureUsage | MTLTextureUsageRenderTarget);
    _out = fg_tex(_dev, MTLPixelFormatBGRA8Unorm, w, h, fi.outputTextureUsage | MTLTextureUsageShaderRead);
    bool ok = _ring[0] && _ring[1] && _mv && _depth && _out;
    for (int l = 1; l <= PS4_FG_LEVELS && ok; l++) {
        unsigned lw, lh;
        ps4_fg_level_size(w, h, l, &lw, &lh);
        const MTLTextureUsage u = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        _lum[0][l] = fg_tex(_dev, MTLPixelFormatR16Float, lw, lh, u);
        _lum[1][l] = fg_tex(_dev, MTLPixelFormatR16Float, lw, lh, u);
        _flow[l] = fg_tex(_dev, MTLPixelFormatRG16Float, lw, lh, u);
        _tmp[l] = fg_tex(_dev, MTLPixelFormatRG16Float, lw, lh, u);
        ok = _lum[0][l] && _lum[1][l] && _flow[l] && _tmp[l];
    }
    if (!ok) {
        [self drop];
        fprintf(stderr, "[framegen] textures for %ux%u could not be made\n", w, h);
        return false;
    }
    _fi = fi;
    _w = w;
    _h = h;
    _cur = 0;
    _mib = (double)(_dev.currentAllocatedSize - before) / 1048576.0;
    fprintf(stderr, "[framegen] interpolator %ux%u, %.1f MiB (textures + MetalFX)\n", w, h, _mib);
    return true;
}

static void fg_dispatch(id<MTLComputeCommandEncoder> e, id<MTLComputePipelineState> p, NSUInteger w, NSUInteger h) {
    [e setComputePipelineState:p];
    [e dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
}

- (id<MTLTexture>)encode:(id<MTLCommandBuffer>)cb source:(id<MTLTexture>)src reset:(bool)reset deltaTime:(float)dt {
    if (reset) _evals = 0;
    const bool first = _evals++ == 0;
    return [self encode:cb source:src cut:reset interpolate:true resetHistory:first deltaTime:dt];
}

- (id<MTLTexture>)encode:(id<MTLCommandBuffer>)cb
                 source:(id<MTLTexture>)src
                    cut:(bool)reset
            interpolate:(bool)interp
           resetHistory:(bool)fiReset
              deltaTime:(float)dt {
    if (@available(macOS 26.0, *)) {
        unsigned w, h;
        if (!src || !ps4_fg_size((unsigned)src.width, (unsigned)src.height, _lines, &w, &h)) return nil;
        if (_w != w || _h != h) reset = true;
        if (![self fit:w h:h]) return nil;
        if (reset) _have = 0;
        if (!_depthCleared) { // a flat depth (the title gives none): cleared once
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.depthAttachment.texture = _depth;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.clearDepth = 0.5;
            rp.depthAttachment.storeAction = MTLStoreActionStore;
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
            _depthCleared = true;
        }
        _cur = 1 - _cur;
        const int c = _cur, p = 1 - _cur;
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        e.label = @"framegen: motion";
        [e setTexture:src atIndex:0];
        [e setTexture:_ring[c] atIndex:1];
        fg_dispatch(e, _resize, w, h);
        [e setTexture:_ring[c] atIndex:0];
        [e setTexture:_lum[c][1] atIndex:1];
        fg_dispatch(e, _luma, _lum[c][1].width, _lum[c][1].height);
        for (int l = 2; l <= PS4_FG_LEVELS; l++) {
            [e setTexture:_lum[c][l - 1] atIndex:0];
            [e setTexture:_lum[c][l] atIndex:1];
            fg_dispatch(e, _down, _lum[c][l].width, _lum[c][l].height);
        }
        if (_have < 2) _have++;
        if (_have < 2 || !interp) {
            [e endEncoding];
            if (_have < 2) _evals = 0; // the convenience form: the first pair resets
            return nil;
        }
        const int fl = _finest;
        for (int l = PS4_FG_LEVELS; l >= fl; l--) {
            FgSearchPrm prm = {0, 0, l < PS4_FG_LEVELS, l == fl, 0.002f * (float)(1 << (l - 1)), 0.05f};
            ps4_fg_level_search(l, &prm.radius, &prm.window);
            if (l == fl && prm.window < 2 && fl > 1) prm.window = 2;
            [e setTexture:_lum[c][l] atIndex:0];
            [e setTexture:_lum[p][l] atIndex:1];
            [e setTexture:(l < PS4_FG_LEVELS ? _flow[l + 1] : _flow[l]) atIndex:2];
            const bool med = l != fl || PS4_FG_MEDIAN_FINEST; // the finest level's median: optional (cost)
            [e setTexture:(med ? _tmp[l] : _flow[l]) atIndex:3];
            [e setBytes:&prm length:sizeof(prm) atIndex:0];
            fg_dispatch(e, _search, _lum[c][l].width, _lum[c][l].height);
            if (med) {
                [e setTexture:_tmp[l] atIndex:0];
                [e setTexture:_flow[l] atIndex:1];
                fg_dispatch(e, _median, _lum[c][l].width, _lum[c][l].height);
            }
        }
        const float scale[2] = {(float)w / (float)_flow[fl].width, (float)h / (float)_flow[fl].height};
        [e setTexture:_flow[fl] atIndex:0];
        [e setTexture:_mv atIndex:1];
        [e setBytes:scale length:sizeof(scale) atIndex:0];
        fg_dispatch(e, _motionPso, w, h);
        [e updateFence:_fence];
        [e endEncoding];
        if (_motionOnly) return nil;

        id<MTLFXFrameInterpolator> fi = _fi;
        _lastReset = fiReset || !_fiPrimed;
        _fiPrimed = true;
        fi.colorTexture = _ring[c];
        fi.prevColorTexture = _ring[p];
        fi.depthTexture = _depth;
        fi.motionTexture = _mv;
        fi.outputTexture = _out;
        fi.motionVectorScaleX = 1.0f; // prev - cur in working pixels
        fi.motionVectorScaleY = 1.0f;
        fi.jitterOffsetX = 0.0f;
        fi.jitterOffsetY = 0.0f;
        fi.deltaTime = dt > 0 ? dt : 1.0f / 20.0f;
        fi.nearPlane = 0.1f;
        fi.farPlane = 1000.0f;
        fi.fieldOfView = 60.0f;
        fi.aspectRatio = (float)w / (float)h;
        fi.depthReversed = YES;
        fi.shouldResetHistory = _lastReset ? YES : NO;
        fi.fence = _fence;
        [fi encodeToCommandBuffer:cb];
        fi.colorTexture = fi.prevColorTexture = fi.depthTexture = fi.motionTexture = fi.outputTexture = nil;
        // later encoders of this buffer (the present) wait for the interpolator's work
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b waitForFence:_fence];
        [b endEncoding];
        // shown at the real frame's size: a working size below the source would otherwise resize the
        // drawable (and the upscaler) at every generated/real alternation
        const NSUInteger sw = src.width, sh = src.height;
        if (sw == w && sh == h) return _out;
        if (!_full || _full.width != sw || _full.height != sh) {
            const uint64_t before = _dev.currentAllocatedSize;
            _full = fg_tex(_dev, MTLPixelFormatBGRA8Unorm, (unsigned)sw, (unsigned)sh,
                           MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
            if (!_full) return nil;
            _mib += (double)(_dev.currentAllocatedSize - before) / 1048576.0; // counted with the rest
        }
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        e2.label = @"framegen: to source size";
        [e2 waitForFence:_fence];
        [e2 setTexture:_out atIndex:0];
        [e2 setTexture:_full atIndex:1];
        fg_dispatch(e2, _resize, sw, sh);
        [e2 endEncoding];
        return _full;
    }
    return nil;
}
@end

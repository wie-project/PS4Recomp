// Frame generation, Metal part (ps4_framegen.h): motion search + MetalFX frame interpolation.
#pragma once
#import <Metal/Metal.h>
#include <stdbool.h>

@interface PS4FrameGen : NSObject
// nil when MetalFX frame interpolation is not available (macOS < 26, GPU without it) or the
// shaders do not build; *why says which.
+ (instancetype)frameGenWithDevice:(id<MTLDevice>)device lines:(int)lines why:(const char **)why;
// Encodes, into cb: the picture `src` (BGRA8, any size) into the ring at the working size; when a
// previous frame is there, the motion search and the interpolation of the frame halfway between them.
// Returns the generated texture (working size, BGRA8) or nil (first frame after a reset, or a
// resource failure). `reset` drops the history first; a size change does too.
- (id<MTLTexture>)encode:(id<MTLCommandBuffer>)cb source:(id<MTLTexture>)src reset:(bool)reset deltaTime:(float)dt;
// The presenter's form (history from ps4_fg_history_frame): cut empties the ring first;
// interpolate:false keeps the ring current (the frame becomes the next one's previous) without the
// search and the interpolation (a frame fast enough to need no generated one); resetHistory: the
// interpolator's first evaluation since the cut.
- (id<MTLTexture>)encode:(id<MTLCommandBuffer>)cb
                 source:(id<MTLTexture>)src
                    cut:(bool)cut
            interpolate:(bool)interp
           resetHistory:(bool)resetHistory
              deltaTime:(float)dt;
@property(readonly) unsigned width, height;
@property(readonly) double mib;                 // what the textures + interpolator took (device allocated delta)
@property(readonly) id<MTLTexture> previous;    // working colour of the previous frame (after encode)
@property(readonly) id<MTLTexture> current;     // working colour of the frame just encoded
@property(readonly) id<MTLTexture> generated;   // the last generated picture at the working size (encode returns
                                                // it at the source size)
@property(readonly) id<MTLTexture> motion;      // the working-size motion (RG16F, prev - cur, working pixels)
@property(readonly) bool lastWasReset;          // the last evaluation reset the history
@property bool motionOnly;                      // test word: the motion search only (no interpolation)
@end

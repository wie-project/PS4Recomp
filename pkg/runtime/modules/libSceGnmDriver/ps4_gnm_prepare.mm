// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - fills a title's library store before it is played (see ps4_gnm_prepare.h).
#include "ps4_gnm_prepare.h"

#import <Foundation/Foundation.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <unordered_map>

#include "ps4_gnm_compile_options.h"
#include "ps4_gnm_library_store.h"
#include "ps4_gnm_pipeline_archive.h"
#include "ps4_gnm_pipeline_state.h"
#include "ps4_gnm_prepare_threads.h"
#include "ps4_gnm_rectlist.h"

namespace ps4gnm_prepare {

namespace {

constexpr uint32_t kPackMagic = 0x4c534d50u; // "PMSL"
constexpr uint32_t kMaxText = 64u << 20;

// The lines of "struct <name>\n{ ... };" in msl.
std::vector<std::string> StructLines(const std::string& msl, const char* name) {
    std::vector<std::string> out;
    const std::string head = std::string("struct ") + name + "\n{\n";
    size_t at = msl.find(head);
    if (at == std::string::npos) return out;
    at += head.size();
    const size_t end = msl.find("};", at);
    if (end == std::string::npos) return out;
    while (at < end) {
        size_t nl = msl.find('\n', at);
        if (nl == std::string::npos || nl > end) nl = end;
        const size_t p = msl.find_first_not_of(' ', at);
        if (p < nl) out.push_back(msl.substr(p, nl - p));
        at = nl + 1;
    }
    return out;
}

// The number in "key(<number>" on a line; false if the key is not there.
bool NumberIn(const std::string& line, const char* key, uint32_t* out) {
    const size_t p = line.find(key);
    if (p == std::string::npos) return false;
    *out = (uint32_t)strtoul(line.c_str() + p + strlen(key), nullptr, 10);
    return true;
}

id<MTLFunction> Main0(id<MTLLibrary> lib) {
    if (!lib) return nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"main0" constantValues:[MTLFunctionConstantValues new] error:nil];
    return fn ? fn : [lib newFunctionWithName:@"main0"];
}

// Any vertex layout the function's attributes accept: the entry keeps the function, not the layout.
MTLVertexDescriptor* AnyLayout(id<MTLFunction> fn) {
    if (!fn.vertexAttributes.count) return nil;
    MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
    for (MTLVertexAttribute* a in fn.vertexAttributes) {
        if (!a.active) continue;
        MTLVertexFormat f = MTLVertexFormatFloat4;
        switch (a.attributeType) {
            case MTLDataTypeUInt: case MTLDataTypeUInt2: case MTLDataTypeUInt3: case MTLDataTypeUInt4:
                f = MTLVertexFormatUInt4;
                break;
            case MTLDataTypeInt: case MTLDataTypeInt2: case MTLDataTypeInt3: case MTLDataTypeInt4:
                f = MTLVertexFormatInt4;
                break;
            default: break;
        }
        vd.attributes[a.attributeIndex].format = f;
        vd.attributes[a.attributeIndex].offset = 0;
        vd.attributes[a.attributeIndex].bufferIndex = 30;
        vd.layouts[30].stride = 16;
    }
    return vd;
}

} // namespace

bool NextText(const uint8_t* data, size_t n, size_t* at, Text* out) {
    uint32_t h[3];
    if (*at > n || n - *at < sizeof(h)) return false;
    memcpy(h, data + *at, sizeof(h));
    if (h[0] != kPackMagic || h[1] < kVertex || h[1] > kExpansion || h[2] > kMaxText || h[2] > n - *at - sizeof(h))
        return false;
    out->kind = (Kind)h[1];
    out->msl.assign((const char*)data + *at + sizeof(h), h[2]);
    *at += sizeof(h) + h[2];
    return true;
}

PixelInterface ParsePixel(const std::string& msl) {
    PixelInterface p;
    for (const std::string& l : StructLines(msl, "main0_in")) {
        uint32_t loc;
        if (NumberIn(l, "user(locn", &loc)) p.inputs.push_back({l.substr(0, l.find(' ')), loc});
    }
    for (const std::string& l : StructLines(msl, "main0_out")) {
        uint32_t n;
        if (NumberIn(l, "[[color(", &n)) p.colors.push_back({n, l[0]});
        else if (l.find("[[depth(") != std::string::npos) p.depth = true;
        else if (l.find("[[stencil]]") != std::string::npos) p.stencil = true;
    }
    return p;
}

std::string StandInVertex(const PixelInterface& p) {
    std::string s = "#include <metal_stdlib>\nusing namespace metal;\nstruct O\n{\n    float4 pos [[position]];\n";
    for (const auto& [type, loc] : p.inputs)
        s += "    " + type + " a" + std::to_string(loc) + " [[user(locn" + std::to_string(loc) + ")]];\n";
    s += "};\nvertex O ps4_prepare_vs(uint v [[vertex_id]])\n{\n    O o;\n    o.pos = float4(0.0, 0.0, 0.0, float(v));\n";
    for (const auto& [type, loc] : p.inputs) s += "    o.a" + std::to_string(loc) + " = " + type + "(0);\n";
    return s + "    return o;\n}\n";
}

namespace {

struct Context {
    id<MTLDevice> dev;
    std::mutex mu; // stand-ins
    NSMutableDictionary<NSString*, id<MTLFunction>>* stand_ins = [NSMutableDictionary new];
};

id<MTLFunction> StandIn(Context& c, const PixelInterface& p) {
    NSString* src = @(StandInVertex(p).c_str());
    {
        std::lock_guard<std::mutex> lk(c.mu);
        if (id<MTLFunction> fn = c.stand_ins[src]) return fn;
    }
    NSError* e = nil;
    id<MTLLibrary> lib = [c.dev newLibraryWithSource:src options:ps4gnm::ShaderCompileOptions() error:&e];
    id<MTLFunction> fn = [lib newFunctionWithName:@"ps4_prepare_vs"];
    if (!fn) {
        fprintf(stderr, "[gnm-prepare] stand-in vertex shader: %s\n", e ? e.localizedDescription.UTF8String : "no function");
        return nil;
    }
    std::lock_guard<std::mutex> lk(c.mu);
    c.stand_ins[src] = fn;
    return fn;
}

MTLPixelFormat ColorFormat(char type) {
    return type == 'u' ? MTLPixelFormatRGBA16Uint : type == 'i' ? MTLPixelFormatRGBA16Sint : MTLPixelFormatRGBA16Float;
}

// Compiles one text and queues its store entry. False if Metal refused it.
bool Prepare(Context& c, const Text& t, const ps4gnm_lib_store::Key& key) {
    namespace ls = ps4gnm_lib_store;
    NSError* e = nil;
    const bool rect = t.kind == kCapture || t.kind == kExpansion;
    id<MTLLibrary> lib = [c.dev newLibraryWithSource:@(t.msl.c_str())
                                             options:rect ? ps4gnm_rect::LibraryOptions() : ps4gnm::ShaderCompileOptions(t.msl.c_str())
                                               error:&e];
    id<MTLFunction> fn = Main0(lib);
    if (!fn) {
        fprintf(stderr, "[gnm-prepare] %016llx (kind %u): %s\n", (unsigned long long)key.h1, (unsigned)t.kind,
                e ? e.localizedDescription.UTF8String : "no main0");
        return false;
    }
    if (t.kind == kCompute) {
        MTLComputePipelineDescriptor* d = [MTLComputePipelineDescriptor new];
        d.computeFunction = fn;
        ls::StoreCompute(key, d);
        return true;
    }
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    if (t.kind == kPixel) {
        const PixelInterface p = ParsePixel(t.msl);
        d.vertexFunction = StandIn(c, p);
        if (!d.vertexFunction) return false;
        d.fragmentFunction = fn;
        for (const auto& [n, type] : p.colors)
            if (n < 8) d.colorAttachments[n].pixelFormat = ColorFormat(type);
        d.depthAttachmentPixelFormat = p.stencil ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth32Float;
        if (p.stencil) d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        ls::StoreRender(nullptr, &key, d);
        return true;
    }
    d.vertexFunction = fn;
    d.vertexDescriptor = AnyLayout(fn);
    d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    d.rasterizationEnabled = t.kind != kCapture;
    ls::StoreRender(&key, nullptr, d);
    return true;
}

// Worker j of a controlled run waits while the controller wants fewer threads; false once nothing is left.
bool ParkedUntilNeeded(ps4gnm_threads::Controller* ctl, unsigned j, const std::atomic<size_t>& next, size_t n) {
    while (ctl && !ctl->Allowed(j)) {
        if (next.load() >= n) return false;
        usleep(20000);
    }
    return true;
}

} // namespace

Progress Run(id<MTLDevice> dev, const std::vector<uint8_t>& pack, unsigned jobs, size_t limit,
             const std::function<void(const Progress&)>& tick, bool seen, ps4gnm_threads::Controller* ctl) {
    namespace ls = ps4gnm_lib_store;
    // where each text starts: the texts themselves are read one per thread
    std::vector<size_t> at;
    {
        Text t;
        for (size_t p = 0, q = 0; NextText(pack.data(), pack.size(), &p, &t) && (!limit || at.size() < limit); q = p) at.push_back(q);
    }
    ls::SetPreparing(!seen);
    Progress pr;
    pr.total = at.size();
    Context c;
    c.dev = dev;
    std::atomic<size_t> next{0}, done{0}, present{0}, stored{0}, failed{0};
    std::vector<std::thread> threads;
    for (unsigned j = 0; j < (ctl ? ctl->Threads() : (jobs ? jobs : 1)); ++j)
        threads.emplace_back([&, j] {
            Text t;
            for (size_t i; ParkedUntilNeeded(ctl, j, next, at.size()) && (i = next.fetch_add(1)) < at.size();) {
                @autoreleasepool {
                    size_t p = at[i];
                    NextText(pack.data(), pack.size(), &p, &t);
                    const uint32_t stage = t.kind == kPixel ? ls::kFragment : t.kind == kCompute ? ls::kKernel : ls::kVertex;
                    // (an entry whose text differs in nothing that is compiled serves this one too)
                    const ls::Key key = ls::Resolve(t.msl.data(), t.msl.size(), stage);
                    if (ls::Has(key)) present++;
                    else if (Prepare(c, t, key)) stored++, ls::NoteText(t.msl.data(), t.msl.size(), key, stage);
                    else failed++;
                }
                // the store writes on one queue: do not run away from it
                if (i % 16 == 15) ls::Flush(60);
                done++;
            }
        });
    const auto read = [&] {
        pr.done = done;
        pr.present = present;
        pr.stored = stored;
        pr.failed = failed;
    };
    while (done < at.size()) {
        usleep(500000);
        read();
        if (ctl) ctl->Tick(done, CFAbsoluteTimeGetCurrent());
        if (tick) tick(pr);
    }
    for (std::thread& t : threads) t.join();
    ls::Flush(600);
    ls::SetPreparing(false);
    read();
    if (tick) tick(pr);
    return pr;
}

namespace {

// The store's functions by MSL hash (a pipeline key names its shaders so).
struct Functions {
    std::unordered_map<uint64_t, std::pair<ps4gnm_lib_store::Key, uint32_t>> entries; // key, stage
    std::unordered_map<uint64_t, id<MTLFunction>> loaded;
    std::mutex mu;

    Functions() {
        namespace ls = ps4gnm_lib_store;
        DIR* d = opendir(ls::Dir().c_str());
        if (!d) return;
        while (dirent* de = readdir(d)) {
            ls::Key k, full;
            uint32_t stage = 0;
            if (ls::ParseFileName(de->d_name, &k) && ls::Peek(k, &full, &stage)) entries[k.h1] = {full, stage};
        }
        closedir(d);
    }
    id<MTLFunction> Get(uint64_t h, uint32_t stage) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = loaded.find(h);
        if (it != loaded.end()) return it->second;
        auto e = entries.find(h);
        if (e == entries.end() || e->second.second != stage) return nil;
        return loaded[h] = ps4gnm_lib_store::Load(e->second.first, stage, nullptr);
    }
};

} // namespace

Progress RunPipelines(id<MTLDevice> dev, const std::vector<std::string>& states, unsigned jobs,
                      const std::function<void(const Progress&)>& tick, std::vector<uint64_t>* built,
                      std::vector<uint64_t>* refused, ps4gnm_threads::Controller* ctl) {
    namespace ls = ps4gnm_lib_store;
    namespace ar = ps4gnm_pso_archive;
    namespace st = ps4gnm_pipeline_state;
    Progress pr;
    std::vector<std::pair<const std::string*, uint64_t>> todo;
    for (const std::string& s : states) {
        const uint64_t h = st::StableHash(s.data(), s.size());
        if (!ar::Contains(h)) todo.push_back({&s, h});
    }
    pr.total = states.size();
    if (todo.empty()) {
        pr.done = pr.present = pr.total;
        return pr;
    }
    // files of 64 (the default): a file of many more costs several times the memory once it is open
    Functions fns;
    const size_t there = states.size() - todo.size();
    std::atomic<size_t> next{0}, done{there}, present{there}, stored{0}, failed{0};
    std::mutex mu; // *built, *refused
    std::vector<std::thread> threads;
    for (unsigned j = 0; j < (ctl ? ctl->Threads() : (jobs ? jobs : 1)); ++j)
        threads.emplace_back([&, j] {
            for (size_t i; ParkedUntilNeeded(ctl, j, next, todo.size()) && (i = next.fetch_add(1)) < todo.size(); done++) {
                @autoreleasepool {
                    const std::string& key = *todo[i].first;
                    NSError* e = nil;
                    bool missing = false, ok = false;
                    if (key.size() == st::kComputeKeyBytes) {
                        uint64_t k[2];
                        memcpy(k, key.data(), sizeof(k));
                        MTLComputePipelineDescriptor* d = [MTLComputePipelineDescriptor new];
                        // (Metal ends the process if the function is nil)
                        id<MTLFunction> fn = fns.Get(k[0], ls::kKernel);
                        missing = !fn;
                        if (fn) d.computeFunction = fn;
                        if (k[1] > 0 && k[1] <= 1024) d.maxTotalThreadsPerThreadgroup = (NSUInteger)k[1];
                        // built here first: the archive adds on one thread, from Metal's cache then
                        ok = !missing && [dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone
                                                                         reflection:nil error:&e] != nil;
                        if (ok) ar::Add(todo[i].second, d);
                    } else if (st::State s; st::Parse(key.data(), key.size(), &s)) {
                        id<MTLFunction> vs = fns.Get(s.vs, ls::kVertex), ps = s.ps ? fns.Get(s.ps, ls::kFragment) : nil;
                        missing = !vs || (s.ps && !ps);
                        MTLRenderPipelineDescriptor* d = missing ? nil : st::Describe(s, vs, ps);
                        ok = d && [dev newRenderPipelineStateWithDescriptor:d error:&e] != nil;
                        if (ok) ar::Add(todo[i].second, d);
                    }
                    if (missing) {
                        present++; // nothing to build it from
                    } else if (ok) {
                        stored++;
                        std::lock_guard<std::mutex> lk(mu);
                        if (built) built->push_back(todo[i].second);
                    } else {
                        failed++;
                        {
                            std::lock_guard<std::mutex> lk(mu);
                            if (refused) refused->push_back(todo[i].second);
                        }
                        fprintf(stderr, "[gnm-prepare] pipeline %016llx: %s\n", (unsigned long long)todo[i].second,
                                e ? e.localizedDescription.UTF8String : "not a pipeline key");
                    }
                }
            }
        });
    // a pipeline counts as stored once the archive has it: that takes longer than building it
    const auto read = [&] {
        const size_t built_n = stored, waiting = std::min(built_n, ar::Pending());
        pr.done = done - waiting;
        pr.present = present;
        pr.stored = built_n - waiting;
        pr.failed = failed;
    };
    while (done < states.size()) {
        usleep(200000);
        read();
        if (ctl) ctl->Tick(done - there, CFAbsoluteTimeGetCurrent());
        if (tick) tick(pr);
    }
    for (std::thread& t : threads) t.join();
    // The archive adds on one thread, 20 to 50 a second: thousands take minutes. A pipeline reported as
    // built must be in it: the renderer builds those inside a frame.
    std::atomic<bool> saved{false};
    std::thread save([&] {
        if (!ar::SaveNow(3600)) fprintf(stderr, "[gnm-prepare] the pipeline archive was not saved\n");
        saved = true;
    });
    while (!saved) {
        usleep(200000);
        read();
        if (tick) tick(pr);
    }
    save.join();
    ar::SetSaveBatch(0);
    read();
    if (tick) tick(pr);
    return pr;
}

void PutText(std::vector<uint8_t>* pack, uint32_t kind, const std::string& msl) {
    const uint32_t h[3] = {kPackMagic, kind, (uint32_t)msl.size()};
    pack->insert(pack->end(), (const uint8_t*)h, (const uint8_t*)h + sizeof(h));
    pack->insert(pack->end(), msl.begin(), msl.end());
}

uint32_t KindOf(const std::string& msl) {
    if (msl.find("\nkernel void main0(") != std::string::npos) return kCompute;
    if (msl.find("\nvertex void main0(") != std::string::npos) return kCapture; // writes a buffer, no position
    // a function attribute may precede the stage ("[[early_fragment_tests]] fragment ...")
    for (size_t at = 0; (at = msl.find(" main0(", at)) != std::string::npos; ++at) {
        const size_t nl = msl.rfind('\n', at);
        const std::string line = msl.substr(nl == std::string::npos ? 0 : nl + 1, at - (nl == std::string::npos ? 0 : nl + 1));
        if (line.find("fragment ") != std::string::npos) return kPixel;
        if (line.find("vertex ") != std::string::npos) return kVertex;
        if (line.find("kernel ") != std::string::npos) return kCompute;
    }
    return 0;
}

std::vector<uint8_t> MissingTexts(const std::string& msl_dir) {
    namespace ls = ps4gnm_lib_store;
    std::vector<uint8_t> pack, text;
    std::vector<std::string> names;
    if (DIR* d = opendir(msl_dir.c_str())) {
        while (dirent* de = readdir(d))
            if (strlen(de->d_name) == 22 && !strcmp(de->d_name + 16, ".metal")) names.push_back(de->d_name);
        closedir(d);
    }
    // in the order the game met them (the files' birth)
    std::vector<std::pair<double, std::string>> born;
    for (const std::string& n : names) {
        struct stat st;
        const bool ok = stat((msl_dir + "/" + n).c_str(), &st) == 0;
        born.push_back({ok ? (double)st.st_birthtimespec.tv_sec + st.st_birthtimespec.tv_nsec / 1e9 : 0, n});
    }
    std::sort(born.begin(), born.end());
    for (size_t i = 0; i < born.size(); ++i) names[i] = born[i].second;
    std::unordered_map<uint64_t, bool> have;
    if (DIR* d = opendir(ls::Dir().c_str())) {
        while (dirent* de = readdir(d))
            if (ls::Key k; ls::ParseFileName(de->d_name, &k)) have[k.h1] = true;
        closedir(d);
    }
    for (const std::string& n : names) {
        if (have.count(strtoull(n.substr(0, 16).c_str(), nullptr, 16)) || !ReadFile(msl_dir + "/" + n, &text)) continue;
        const uint32_t kind = KindOf(std::string(text.begin(), text.end()));
        if (!kind) continue;
        PutText(&pack, kind, std::string(text.begin(), text.end()));
    }
    return pack;
}

bool ReadFile(const std::string& path, std::vector<uint8_t>* out) {
    out->clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<uint8_t> chunk(1u << 16);
    for (size_t k; (k = fread(chunk.data(), 1, chunk.size(), f)) > 0;) out->insert(out->end(), chunk.begin(), chunk.begin() + (ptrdiff_t)k);
    const bool ok = !ferror(f);
    fclose(f);
    if (!ok) out->clear();
    return ok;
}

} // namespace ps4gnm_prepare

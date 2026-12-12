// Host test for libSceNgs2: the create entry points that take a caller-supplied context buffer,
// and sampler voices (PCM16, PCM24, ATRAC9) played through submixer and mastering voices into
// sceNgs2SystemRender's buffers. Build and run (from the repository root, after
// ./scripts/build.sh has built 3rdparty/libatrac9/libatrac9.a):
//   clang++ -std=c++17 -I pkg/runtime/core -I pkg/runtime/modules/libSceNgs2 -I 3rdparty/libatrac9/C/src \
//     tests/ngs2_test/main.cpp pkg/runtime/modules/libSceNgs2/ps4_ngs2.cpp \
//     -x c++ pkg/runtime/core/ps4_atrac9_lock.c -x none 3rdparty/libatrac9/libatrac9.a \
//     -o /tmp/ngs2_test && /tmp/ngs2_test
// To also exercise concurrent AJM config parsing, compile ps4_ajm.c as C with the libatrac9
// and minimp3 include directories, then link its object into the command above with
// -DNGS2_TEST_AJM_CONCURRENCY and -Wl,-undefined,dynamic_lookup (on macOS).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <new>
#include <vector>
#ifdef NGS2_TEST_AJM_CONCURRENCY
#include <atomic>
#include <thread>
#endif

#include "libatrac9.h"
#include "ps4_ngs2.h"
#include "ps4_vag.h"
#include "recomp_context.h"

#ifdef NGS2_TEST_AJM_CONCURRENCY
extern "C" void shim_sceAjmDecAt9ParseConfigData(GuestContext *);
#endif

// The caller-buffer variants must neither run guest code nor allocate guest memory.
extern "C" recomp_fn_t **g_dispatch_l1[DISPATCH_LEVEL_SIZE] = {};

static bool g_vm_alloc_fails;
static bool g_vm_alloc_enabled;
static uint64_t g_vm_next = 0x300000;
static uint64_t g_vm_addresses[2];
static uint64_t g_vm_sizes[2];
static uint32_t g_vm_allocations;
static uint32_t g_vm_frees;
extern "C" uint64_t recomp_vm_alloc_named_aligned(GuestContext *, uint64_t size, uint64_t, int, int, const char *) {
    if (g_vm_alloc_fails) return UINT64_MAX;
    if (g_vm_alloc_enabled && g_vm_allocations < 2) {
        const uint64_t address = g_vm_next;
        g_vm_next += (size + 4095) & ~uint64_t(4095);
        if (g_vm_next > (4u << 20)) abort();
        g_vm_addresses[g_vm_allocations] = address;
        g_vm_sizes[g_vm_allocations++] = size;
        return address;
    }
    fprintf(stderr, "[ngs2-test] FAIL: runtime allocation of %llu bytes\n", (unsigned long long)size);
    abort();
}
extern "C" int recomp_vm_free(GuestContext *, uint64_t address, size_t size) {
    if (g_vm_alloc_enabled) {
        for (uint32_t i = 0; i < g_vm_allocations; ++i) {
            if (g_vm_addresses[i] == address && g_vm_sizes[i] == size) {
                g_vm_addresses[i] = 0;
                ++g_vm_frees;
                return 0;
            }
        }
    }
    fprintf(stderr, "[ngs2-test] FAIL: unexpected runtime buffer release\n");
    abort();
}

// C++ heap allocations, to check that rendering makes none.
static size_t g_news;
void *operator new(size_t n) {
    ++g_news;
    if (void *p = malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "[ngs2-test] FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

namespace {

constexpr uint64_t kMemSize = 4 << 20;
constexpr uint64_t kStack = 0x80000;     // guest stack top
constexpr uint64_t kInfo = 0x10000;      // OrbisNgs2ContextBufferInfo
constexpr uint64_t kOut = 0x11000;       // out handle
constexpr uint64_t kSysInfo = 0x12000;   // OrbisNgs2SystemInfo / OrbisNgs2RackInfo
constexpr uint64_t kSysBuf = 0x20000;    // system context buffer
constexpr uint64_t kRackBuf = 0x40000;   // rack context buffers
constexpr uint64_t kBufSize = 0x20000;   // fits the default 512-sample system context
constexpr uint64_t kParams = 0x90000;    // VoiceControl param chain
constexpr uint64_t kOption = 0x91000;    // OrbisNgs2RackOption
constexpr uint64_t kState = 0x92000;     // OrbisNgs2SamplerVoiceState
constexpr uint64_t kRender = 0x93000;    // OrbisNgs2RenderBufferInfo
constexpr uint64_t kOutBuf = 0x94000;    // render buffer
constexpr uint64_t kBlocks = 0x98000;    // OrbisNgs2WaveformBlock arrays
constexpr uint64_t kLevels = 0x99000;    // matrix levels
constexpr uint64_t kWave = 0x100000;     // waveform data
constexpr uint32_t kGrain = 256;         // the default numGrainSamples
constexpr uint32_t kSamplerVoices = 4;

GuestContext g_ctx;

struct FixtureRack {
    OrbisNgs2Handle system;
    OrbisNgs2Handle rack;
};
std::vector<FixtureRack> g_fixture_racks;

template <typename T>
T *At(uint64_t addr) {
    return (T *)(g_ctx.mem_base + addr);
}

// Calls a shim the way guest code does: with a return address on the stack.
uint32_t Call(void (*shim)(GuestContext *), uint64_t a, uint64_t b, uint64_t c, uint64_t d = 0, uint64_t e = 0) {
    GuestContext &ctx = g_ctx;
    ctx.rsp = kStack - 8;
    ctx.rdi = a;
    ctx.rsi = b;
    ctx.rdx = c;
    ctx.rcx = d;
    ctx.r8 = e;
    shim(&ctx);
    CHECK(ctx.rsp == kStack);
    if (ctx.rax == 0 && (shim == shim_sceNgs2RackCreate || shim == shim_sceNgs2RackCreateWithAllocator))
        g_fixture_racks.push_back({a, *At<OrbisNgs2Handle>(e)});
    if (ctx.rax == 0 && shim == shim_sceNgs2RackDestroy)
        g_fixture_racks.erase(std::remove_if(g_fixture_racks.begin(), g_fixture_racks.end(),
                                            [a](const FixtureRack &r) { return r.rack == a; }),
                              g_fixture_racks.end());
    return (uint32_t)ctx.rax;
}

void SetBufferInfo(uint64_t host_buffer, uint64_t size) {
    auto *info = At<OrbisNgs2ContextBufferInfo>(kInfo);
    memset(info, 0, sizeof(*info));
    info->hostBuffer = host_buffer;
    info->hostBufferSize = size;
}

OrbisNgs2Handle OutHandle() { return *At<OrbisNgs2Handle>(kOut); }

// A VoiceControl param chain at kParams.
class Params {
  public:
    template <typename T>
    Params &Add(uint32_t id, T p) {
        p.header.size = sizeof(T);
        p.header.next = 0;
        p.header.id = id;
        if (last_) At<OrbisNgs2VoiceParamHeader>(last_)->next = (int16_t)(at_ - last_);
        memcpy(At<T>(at_), &p, sizeof(T));
        last_ = at_;
        at_ += (sizeof(T) + 7) & ~size_t(7);
        return *this;
    }
    uint32_t Send(OrbisNgs2Handle voice) { return Call(shim_sceNgs2VoiceControl, voice, kParams, 0); }

  private:
    uint64_t at_ = kParams;
    uint64_t last_ = 0;
};

Params &Event(Params &p, uint32_t event) {
    OrbisNgs2VoiceEventParam e{};
    e.eventId = event;
    return p.Add(ORBIS_NGS2_VOICE_PARAM_EVENT, e);
}

Params &Patch(Params &p, uint32_t port, OrbisNgs2Handle dest) {
    OrbisNgs2VoicePatchParam m{};
    m.port = port;
    m.destHandle = dest;
    return p.Add(ORBIS_NGS2_VOICE_PARAM_PATCH, m);
}

Params &Setup(Params &p, uint32_t type, uint32_t channels, uint32_t rate, uint32_t config = 0) {
    OrbisNgs2SamplerVoiceSetupParam s{};
    s.format.waveformType = type;
    s.format.numChannels = channels;
    s.format.sampleRate = rate;
    s.format.configData = config;
    return p.Add(ORBIS_NGS2_SAMPLER_VOICE_PARAM_SETUP, s);
}

// Queues `blocks` (written at kBlocks + slot * 0x100) of data at `data`.
Params &Blocks(Params &p, uint64_t data, uint32_t flags, const std::vector<OrbisNgs2WaveformBlock> &blocks,
               uint32_t slot = 0) {
    const uint64_t addr = kBlocks + slot * 0x100;
    if (!blocks.empty()) memcpy(At<OrbisNgs2WaveformBlock>(addr), blocks.data(), blocks.size() * sizeof(blocks[0]));
    OrbisNgs2SamplerVoiceWaveformBlocksParam b{};
    b.data = data;
    b.flags = flags;
    b.numBlocks = (uint32_t)blocks.size();
    b.aBlock = blocks.empty() ? 0 : addr;
    return p.Add(ORBIS_NGS2_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, b);
}

OrbisNgs2WaveformBlock Block(uint32_t offset, uint32_t size, uint32_t samples, uint32_t skip = 0, uint32_t repeats = 0,
                             uint64_t user = 0) {
    OrbisNgs2WaveformBlock b{};
    b.dataOffset = offset;
    b.dataSize = size;
    b.numSamples = samples;
    b.numSkipSamples = skip;
    b.numRepeats = repeats;
    b.userData = user;
    return b;
}

OrbisNgs2SamplerVoiceState State(OrbisNgs2Handle voice) {
    CHECK(Call(shim_sceNgs2VoiceGetState, voice, kState, sizeof(OrbisNgs2SamplerVoiceState)) == 0);
    return *At<OrbisNgs2SamplerVoiceState>(kState);
}

uint32_t Flags(OrbisNgs2Handle voice) {
    CHECK(Call(shim_sceNgs2VoiceGetStateFlags, voice, kState, 0) == 0);
    return *At<uint32_t>(kState);
}

constexpr uint32_t kPlaying = ORBIS_NGS2_VOICE_STATE_FLAG_INUSE | ORBIS_NGS2_VOICE_STATE_FLAG_PLAYING;
constexpr uint32_t kEmpty = ORBIS_NGS2_VOICE_STATE_FLAG_EMPTY;

// A system with sampler voices -> one submixer -> one mastering voice -> buffer 0, both of
// `mix_channels` channels (stereo by default; Gravity Rush mixes 8).
struct Graph {
    OrbisNgs2Handle system = 0;
    OrbisNgs2Handle mastering = 0;
    OrbisNgs2Handle submixer = 0;
    OrbisNgs2Handle voices[kSamplerVoices] = {};
    OrbisNgs2Handle racks[3] = {};
};

OrbisNgs2Handle CreateRack(OrbisNgs2Handle sys, uint32_t rack_id, uint32_t voices, uint32_t slot,
                          uint32_t max_ports = 0) {
    auto *opt = At<OrbisNgs2RackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->size = sizeof(*opt);
    opt->maxVoices = voices;
    opt->maxPorts = max_ports;
    SetBufferInfo(kRackBuf + slot * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, sys, rack_id, kOption, kInfo, kOut) == 0);
    return OutHandle();
}

OrbisNgs2Handle VoiceOf(OrbisNgs2Handle rack, uint32_t index) {
    CHECK(Call(shim_sceNgs2RackGetVoiceHandle, rack, index, kOut) == 0);
    return OutHandle();
}

Graph CreateGraph(uint32_t sampler_voices = kSamplerVoices, uint32_t mix_channels = 2,
                  uint32_t sampler_ports = 0) {
    Graph g;
    SetBufferInfo(kSysBuf, kBufSize);
    CHECK(Call(shim_sceNgs2SystemCreate, 0, kInfo, kOut) == 0);
    g.system = OutHandle();
    g.racks[0] = CreateRack(g.system, ORBIS_NGS2_RACK_ID_MASTERING, 1, 0);
    g.racks[1] = CreateRack(g.system, ORBIS_NGS2_RACK_ID_SUBMIXER, 1, 1);
    g.racks[2] = CreateRack(g.system, ORBIS_NGS2_RACK_ID_SAMPLER, sampler_voices, 2, sampler_ports);
    g.mastering = VoiceOf(g.racks[0], 0);
    g.submixer = VoiceOf(g.racks[1], 0);
    {
        Params p;
        OrbisNgs2MasteringVoiceSetupParam s{};
        s.numInputChannels = mix_channels;
        p.Add(ORBIS_NGS2_MASTERING_VOICE_PARAM_SETUP, s);
        OrbisNgs2MasteringVoiceOutputParam o{};
        o.outputId = 0;
        p.Add(ORBIS_NGS2_MASTERING_VOICE_PARAM_OUTPUT, o);
        CHECK(p.Send(g.mastering) == 0);
    }
    {
        Params p;
        OrbisNgs2SubmixerVoiceSetupParam s{};
        s.numIoChannels = mix_channels;
        p.Add(ORBIS_NGS2_SUBMIXER_VOICE_PARAM_SETUP, s);
        Patch(p, 0, g.racks[0]); // a rack handle stands for its first voice
        CHECK(p.Send(g.submixer) == 0);
    }
    for (uint32_t i = 0; i < sampler_voices; ++i) {
        const OrbisNgs2Handle v = VoiceOf(g.racks[2], i);
        if (i < kSamplerVoices) g.voices[i] = v;
        Params p;
        CHECK(Patch(p, 0, g.submixer).Send(v) == 0);
        CHECK(Flags(v) == 0); // a voice nobody played is not in use
    }
    return g;
}

void DestroyGraph(const Graph &g) {
    for (size_t i = g_fixture_racks.size(); i > 0; --i) {
        const FixtureRack r = g_fixture_racks[i - 1];
        if (r.system == g.system) CHECK(Call(shim_sceNgs2RackDestroy, r.rack, 0, 0) == 0);
    }
    CHECK(Call(shim_sceNgs2SystemDestroy, g.system, 0, 0) == 0);
}

// Renders one grain into a stereo float (or int16) buffer at kOutBuf; checks it allocates nothing.
uint32_t RenderTo(const Graph &g, uint32_t type, uint32_t channels, uint64_t size) {
    auto *info = At<OrbisNgs2RenderBufferInfo>(kRender);
    memset(info, 0, sizeof(*info));
    info->buffer = kOutBuf;
    info->bufferSize = size;
    info->waveformType = type;
    info->numChannels = channels;
    memset(At<uint8_t>(kOutBuf), 0x5A, size); // the render clears it
    const size_t news = g_news;
    const uint32_t r = Call(shim_sceNgs2SystemRender, g.system, kRender, 1);
    CHECK(g_news == news);
    return r;
}

const float *Render(const Graph &g) {
    CHECK(RenderTo(g, ORBIS_NGS2_WAVEFORM_TYPE_PCM_F32L, 2, kGrain * 2 * sizeof(float)) == 0);
    return At<float>(kOutBuf);
}

int16_t Pcm16Value(uint32_t i, uint32_t c) { return (int16_t)((int32_t)(i * 97 + c * 5000) % 30000 - 15000); }
int32_t Pcm24Value(uint32_t i, uint32_t c) { return (int32_t)((i * 39119u + c * 1000003u) % 8000000u) - 4000000; }

void WritePcm16(uint64_t addr, uint32_t frames, uint32_t channels) {
    for (uint32_t i = 0; i < frames; ++i) {
        for (uint32_t c = 0; c < channels; ++c) {
            int16_t x = Pcm16Value(i, c);
            memcpy(At<uint8_t>(addr + (i * channels + c) * 2), &x, 2);
        }
    }
}

void WritePcm24(uint64_t addr, uint32_t frames, uint32_t channels) {
    for (uint32_t i = 0; i < frames; ++i) {
        for (uint32_t c = 0; c < channels; ++c) {
            const uint32_t x = (uint32_t)Pcm24Value(i, c);
            uint8_t *p = At<uint8_t>(addr + (i * channels + c) * 3);
            p[0] = (uint8_t)x;
            p[1] = (uint8_t)(x >> 8);
            p[2] = (uint8_t)(x >> 16);
        }
    }
}

float Pcm16(uint32_t i, uint32_t c) { return (float)Pcm16Value(i, c) * (1.0f / 32768.0f); }
float Pcm24(uint32_t i, uint32_t c) { return (float)Pcm24Value(i, c) * (1.0f / 8388608.0f); }

void TestHighPortRouting() {
    Graph g = CreateGraph(1, 2, 16);
    const OrbisNgs2Handle v = g.voices[0];
    WritePcm16(kWave, kGrain, 1);
    At<float>(kLevels)[0] = 0.0f;
    At<float>(kLevels)[1] = 1.0f;
    Params p;
    Patch(p, 0, 0);
    Patch(p, 8, g.submixer);
    Patch(p, 15, g.submixer);
    Patch(p, 16, g.submixer);
    OrbisNgs2VoicePortVolumeParam volume{};
    volume.port = 8;
    volume.level = 0.25f;
    p.Add(ORBIS_NGS2_VOICE_PARAM_PORT_VOLUME, volume);
    volume.port = 15;
    volume.level = 0.5f;
    p.Add(ORBIS_NGS2_VOICE_PARAM_PORT_VOLUME, volume);
    OrbisNgs2VoiceMatrixLevelsParam levels{};
    levels.matrixId = 1;
    levels.numLevels = 2;
    levels.aLevel = kLevels;
    p.Add(ORBIS_NGS2_VOICE_PARAM_MATRIX_LEVELS, levels);
    OrbisNgs2VoicePortMatrixParam matrix{};
    matrix.port = 15;
    matrix.matrixId = 1;
    p.Add(ORBIS_NGS2_VOICE_PARAM_PORT_MATRIX, matrix);
    Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 1, 48000);
    Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kGrain * 2, kGrain)});
    Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
    CHECK(p.Send(v) == 0);
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(f, 0) * 0.25f);
        CHECK(out[f * 2 + 1] == Pcm16(f, 0) * 0.5f);
    }
    DestroyGraph(g);
    printf("[+] ports 8 and 15 route audio with independent volume and matrix\n");
}

void TestCustomSubmixer() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSubmixerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 15;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->maxChannels = 2;
    opt->maxInputs = 1;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle custom = VoiceOf(OutHandle(), 0);
    {
        Params p;
        OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
        setup.numInputChannels = setup.numOutputChannels = 2;
        p.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, setup);
        Patch(p, 15, g.mastering);
        Patch(p, 14, g.mastering);
        CHECK(p.Send(custom) == 0);
    }
    WritePcm16(kWave, kGrain * 7, 2);
    {
        Params p;
        Patch(p, 0, custom);
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE,
               {Block(0, kGrain * 7 * 4, kGrain * 7)});
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(g.voices[0]) == 0);
    }
    const float *out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.0f);
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(custom) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        for (uint32_t c = 0; c < 2; ++c) CHECK(out[f * 2 + c] == Pcm16(f + kGrain, c));

    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PAUSE).Send(custom) == 0);
    }
    out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.0f);
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_RESUME).Send(custom) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        for (uint32_t c = 0; c < 2; ++c) CHECK(out[f * 2 + c] == Pcm16(f + kGrain * 3, c));

    {
        Params p;
        OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
        setup.numInputChannels = 2;
        setup.numOutputChannels = 8;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, setup).Send(custom) == 0);
    }
    out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.0f);

    {
        Params p;
        OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
        setup.numInputChannels = setup.numOutputChannels = 2;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, setup).Send(custom) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        for (uint32_t c = 0; c < 2; ++c) CHECK(out[f * 2 + c] == Pcm16(f + kGrain * 5, c));

    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->numModules = 1;
    opt->maxChannels = 2;
    opt->maxInputs = 1;
    SetBufferInfo(kRackBuf + 4 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle unsupported = VoiceOf(OutHandle(), 0);
    {
        Params p;
        CHECK(Patch(p, 0, unsupported).Send(g.voices[0]) == 0);
    }
    out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.0f);
    DestroyGraph(g);
    printf("[+] module-free custom submixer routes audio and leaves unsupported configurations silent\n");
}

void TestCustomSubmixerChannelExpansion() {
    Graph g = CreateGraph(1, 8);
    auto *opt = At<OrbisNgs2CustomSubmixerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->maxChannels = 8;
    opt->maxInputs = 1;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle custom = VoiceOf(OutHandle(), 0);
    auto setup = [&](uint32_t inputs) {
        Params p;
        OrbisNgs2CustomSubmixerVoiceSetupParam s{};
        s.numInputChannels = inputs;
        s.numOutputChannels = 8;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, s).Send(custom) == 0);
    };
    setup(2);
    {
        Params p;
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(custom) == 0);
    }
    float levels[16]{};
    levels[0] = levels[3] = levels[14] = 1.0f;
    memcpy(At<float>(kLevels), levels, sizeof(levels));
    WritePcm16(kWave, 3 * kGrain, 2);
    {
        Params p;
        Patch(p, 0, custom);
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000);
        OrbisNgs2VoiceMatrixLevelsParam matrix{};
        matrix.matrixId = 0;
        matrix.numLevels = 16;
        matrix.aLevel = kLevels;
        p.Add(ORBIS_NGS2_VOICE_PARAM_MATRIX_LEVELS, matrix);
        OrbisNgs2VoicePortMatrixParam port{};
        port.matrixId = 0;
        p.Add(ORBIS_NGS2_VOICE_PARAM_PORT_MATRIX, port);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE,
               {Block(0, 3 * kGrain * 4, 3 * kGrain)});
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(g.voices[0]) == 0);
    }
    auto check = [&](uint32_t grain, bool extra_channel) {
        CHECK(RenderTo(g, ORBIS_NGS2_WAVEFORM_TYPE_PCM_F32L, 8, kGrain * 8 * sizeof(float)) == 0);
        const float *out = At<float>(kOutBuf);
        for (uint32_t f = 0; f < kGrain; ++f) {
            CHECK(out[f * 8] == Pcm16(f + grain * kGrain, 0));
            CHECK(out[f * 8 + 1] == Pcm16(f + grain * kGrain, 1));
            for (uint32_t c = 2; c < 8; ++c)
                CHECK(out[f * 8 + c] == (c == 7 && extra_channel ? Pcm16(f + grain * kGrain, 0) : 0.0f));
        }
    };
    check(0, false);
    setup(8);
    check(1, true);
    setup(2);
    check(2, false);
    DestroyGraph(g);
    printf("[+] custom submixer routes two inputs to eight outputs without stale channels\n");
}

void TestCustomSubmixerBufferRouting() {
    Graph g = CreateGraph(2);
    auto *opt = At<OrbisNgs2CustomSubmixerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 2;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 4;
    opt->numModules = 2;
    opt->maxChannels = 2;
    opt->maxInputs = 2;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN;
    opt->modules[0].sourceBufferId = 1;
    opt->modules[0].destBufferId = 2;
    opt->modules[1].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER;
    opt->modules[1].sourceBufferId = 2;
    opt->modules[1].destBufferId = 3;
    opt->ports[1].sourceBufferId = 3;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle custom = VoiceOf(OutHandle(), 0);
    {
        Params p;
        OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
        setup.numInputChannels = setup.numOutputChannels = 2;
        p.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2CustomVoiceGainParam gain{};
        for (float &level : gain.levels) level = 0.5f;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain);
        OrbisNgs2CustomVoiceFilterParam filter{};
        filter.type = ORBIS_NGS2_CUSTOM_FILTER_TYPE_DIRECT;
        filter.coefficients[0] = 0.5f;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER | 1, filter);
        Patch(p, 0, g.mastering);
        Patch(p, 1, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(custom) == 0);
    }
    const int16_t samples[] = {8192, 8192, 4096, 4096};
    for (uint32_t f = 0; f < 3 * kGrain; ++f) {
        memcpy(At<uint8_t>(kWave + f * 4), samples, 4);
        memcpy(At<uint8_t>(kWave + 0x10000 + f * 4), samples + 2, 4);
    }
    for (uint32_t i = 0; i < 2; ++i) {
        Params p;
        OrbisNgs2VoicePatchParam patch{};
        patch.destHandle = custom;
        patch.destInputId = i;
        p.Add(ORBIS_NGS2_VOICE_PARAM_PATCH, patch);
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000);
        Blocks(p, kWave + i * 0x10000, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE,
               {Block(0, 3 * kGrain * 4, 3 * kGrain)});
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(g.voices[i]) == 0);
    }
    const float *out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.28125f);
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PAUSE).Send(g.voices[1]) == 0);
    }
    out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.25f);
    {
        Params p;
        OrbisNgs2VoicePatchParam patch{};
        patch.destHandle = custom;
        patch.destInputId = 2;
        p.Add(ORBIS_NGS2_VOICE_PARAM_PATCH, patch);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_RESUME).Send(g.voices[1]) == 0);
    }
    out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.25f);
    DestroyGraph(g);
    printf("[+] custom submixer input and module buffer routing\n");
}

void TestCustomSubmixerDirectFilter() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSubmixerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->numModules = 2;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN;
    opt->modules[1].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER;
    opt->maxChannels = 2;
    opt->maxInputs = 1;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle voice = VoiceOf(OutHandle(), 0);
    OrbisNgs2CustomVoiceFilterParam filter{};
    filter.type = ORBIS_NGS2_CUSTOM_FILTER_TYPE_DIRECT;
    filter.channelMask = 2;
    filter.coefficients[0] = 0.5f;
    filter.coefficients[1] = 0.25f;
    {
        Params p;
        OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
        setup.numInputChannels = setup.numOutputChannels = 2;
        p.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2CustomVoiceGainParam gain{};
        for (float &level : gain.levels) level = 0.5f;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER | 1, filter);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    const int16_t samples[2] = {16384, 8192};
    for (uint32_t f = 0; f < 3 * kGrain; ++f)
        memcpy(At<uint8_t>(kWave + f * 4), samples, sizeof(samples));
    {
        Params p;
        Patch(p, 0, voice);
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE,
               {Block(0, 3 * kGrain * 4, 3 * kGrain)});
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(g.voices[0]) == 0);
    }
    const float *out = Render(g);
    CHECK(out[0] == 0.125f);
    for (uint32_t f = 1; f < kGrain; ++f) CHECK(out[f * 2] == 0.1875f);
    for (uint32_t f = 0; f < kGrain; ++f) CHECK(out[f * 2 + 1] == 0.125f);
    filter.type = 11;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER | 1, filter).Send(voice) == ORBIS_NGS2_ERROR_FAIL);
    }
    out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.0f);
    filter.type = ORBIS_NGS2_CUSTOM_FILTER_TYPE_BYPASS;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER | 1, filter).Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) CHECK(out[f * 2] == 0.25f && out[f * 2 + 1] == 0.125f);
    DestroyGraph(g);
    printf("[+] custom submixer applies gain and direct filter in module order\n");
}

void TestCustomSubmixerGain() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSubmixerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->numModules = 2;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN;
    opt->modules[1].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN;
    opt->maxChannels = 2;
    opt->maxInputs = 1;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle custom = VoiceOf(OutHandle(), 0);
    OrbisNgs2CustomVoiceGainParam gain{};
    for (float &level : gain.levels) level = 0.5f;
    {
        Params p;
        OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
        setup.numInputChannels = setup.numOutputChannels = 2;
        p.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, setup);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(custom) == 0);
    }
    WritePcm16(kWave, kGrain * 5, 2);
    {
        Params p;
        Patch(p, 0, custom);
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE,
               {Block(0, kGrain * 5 * 4, kGrain * 5)});
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(g.voices[0]) == 0);
    }
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        for (uint32_t c = 0; c < 2; ++c) CHECK(out[f * 2 + c] == Pcm16(f, c) * 0.5f);

    gain.levels[0] = gain.levels[1] = 1.0f;
    {
        Params p;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain);
        gain.levels[0] = 0.5f;
        gain.levels[1] = -1.0f;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN | 1, gain);
        CHECK(p.Send(custom) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        const float t = (float)f / kGrain;
        CHECK(out[f * 2] == Pcm16(f + kGrain, 0) * (0.5f + 0.5f * t) * (1.0f - 0.5f * t));
        CHECK(out[f * 2 + 1] == Pcm16(f + kGrain, 1) * (0.5f + 0.5f * t) * (1.0f - 2.0f * t));
    }
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN | 2, gain).Send(custom) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID);
    }
    {
        struct ShortGain { OrbisNgs2VoiceParamHeader header; float level; } short_gain{};
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, short_gain).Send(custom) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(f + kGrain * 2, 0) * 0.5f);
        CHECK(out[f * 2 + 1] == -Pcm16(f + kGrain * 2, 1));
    }
    gain.levels[0] = 100.0f;
    gain.levels[1] = -100.0f;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain).Send(custom) == 0);
    }
    Render(g);
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(f + kGrain * 4, 0) * 16.0f);
        CHECK(out[f * 2 + 1] == Pcm16(f + kGrain * 4, 1) * 32.0f);
    }
    {
        Params p;
        Event(p, ORBIS_NGS2_VOICE_EVENT_STOP_IMM);
        gain.levels[0] = gain.levels[1] = 0.25f;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(custom) == 0);
    }
    {
        Params p;
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kGrain * 4, kGrain)});
        CHECK(p.Send(g.voices[0]) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(f, 0) * 0.125f);
        CHECK(out[f * 2 + 1] == Pcm16(f, 1) * -0.25f);
    }

    opt->numModules = 1;
    opt->modules[0].sourceBufferId = 1;
    SetBufferInfo(kRackBuf + 4 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle unsupported = VoiceOf(OutHandle(), 0);
    {
        Params p;
        Patch(p, 0, unsupported);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kGrain * 4, kGrain)});
        CHECK(p.Send(g.voices[0]) == 0);
    }
    out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.0f);
    DestroyGraph(g);
    printf("[+] custom submixer gains: defaults, ramps, limits, restart and unsupported routing\n");
}

void TestCreateEntryPoints() {
    // sceNgs2SystemCreate: invalid buffer info is rejected.
    CHECK(Call(shim_sceNgs2SystemCreate, 0, 0, kOut) == ORBIS_NGS2_ERROR_INVALID_BUFFER_INFO);
    SetBufferInfo(0, kBufSize);
    CHECK(Call(shim_sceNgs2SystemCreate, 0, kInfo, kOut) == ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS);
    SetBufferInfo(kSysBuf, 16);
    CHECK(Call(shim_sceNgs2SystemCreate, 0, kInfo, kOut) == ORBIS_NGS2_ERROR_INVALID_BUFFER_SIZE);
    CHECK(Call(shim_sceNgs2SystemCreate, 0, kInfo, 0) == ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS);
    printf("[+] sceNgs2SystemCreate rejects invalid buffer info\n");

    // sceNgs2SystemCreate: the context lives in the caller's buffer.
    SetBufferInfo(kSysBuf, kBufSize);
    CHECK(Call(shim_sceNgs2SystemCreate, 0, kInfo, kOut) == 0);
    OrbisNgs2Handle sys = OutHandle();
    CHECK(sys != 0);
    CHECK(Call(shim_sceNgs2SystemGetInfo, sys, kSysInfo, sizeof(OrbisNgs2SystemInfo)) == 0);
    const auto *sys_info = At<const OrbisNgs2SystemInfo>(kSysInfo);
    CHECK(sys_info->systemHandle == sys && sys_info->sampleRate == 48000 && sys_info->rackCount == 0);
    printf("[+] sceNgs2SystemCreate uses the caller buffer\n");

    // sceNgs2RackCreate: invalid buffer info is rejected.
    CHECK(Call(shim_sceNgs2RackCreate, sys, 0x1000, 0, 0, kOut) == ORBIS_NGS2_ERROR_INVALID_BUFFER_INFO);
    SetBufferInfo(0, kBufSize);
    CHECK(Call(shim_sceNgs2RackCreate, sys, 0x1000, 0, kInfo, kOut) == ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS);
    SetBufferInfo(kRackBuf, 16);
    CHECK(Call(shim_sceNgs2RackCreate, sys, 0x1000, 0, kInfo, kOut) == ORBIS_NGS2_ERROR_INVALID_BUFFER_SIZE);
    SetBufferInfo(kRackBuf, kBufSize);
    CHECK(Call(shim_sceNgs2RackCreate, sys + 1000, 0x1000, 0, kInfo, kOut) == ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE);
    printf("[+] sceNgs2RackCreate rejects invalid arguments\n");

    // sceNgs2RackCreate: this used to treat bufferInfo as an allocator and jump to hostBuffer.
    CHECK(Call(shim_sceNgs2RackCreate, sys, 0x1000, 0, kInfo, kOut) == 0);
    OrbisNgs2Handle rack = OutHandle();
    CHECK(rack != 0 && rack != sys);
    CHECK(Call(shim_sceNgs2RackGetInfo, rack, kSysInfo, sizeof(OrbisNgs2RackInfo)) == 0);
    const auto *rack_info = At<const OrbisNgs2RackInfo>(kSysInfo);
    CHECK(rack_info->rackHandle == rack && rack_info->ownerSystemHandle == sys);
    CHECK(rack_info->rackId == 0x1000 && rack_info->maxVoices == 64 && rack_info->activeVoiceCount == 0);
    CHECK(Call(shim_sceNgs2SystemGetInfo, sys, kSysInfo, sizeof(OrbisNgs2SystemInfo)) == 0);
    CHECK(sys_info->rackCount == 1);
    printf("[+] sceNgs2RackCreate uses the caller buffer\n");

    CHECK(Call(shim_sceNgs2RackDestroy, rack, 0, 0) == 0);
    CHECK(Call(shim_sceNgs2SystemDestroy, sys, 0, 0) == 0);
}

static OrbisNgs2Handle g_callback_system;
static uint32_t g_free_callbacks;

void GuestBufferAllocator(GuestContext *ctx) {
    CHECK((ctx->rsp & 15) == 8);
    ctx->rsp -= 128;
    memset(ctx->mem_base + ctx->rsp, 0x5a, 128);
    auto *info = (OrbisNgs2ContextBufferInfo *)(ctx->mem_base + ctx->rdi);
    CHECK(info->hostBufferSize > sizeof(OrbisNgs2SystemInfo));
    CHECK(info->userData == 0x1234 || info->userData == 0x5678 ||
          info->userData == 0x9abc || info->userData == 0xdef0 || info->userData == 0x8888 ||
          info->userData == 0xffff);
    if (info->userData == 0x5678) {
        ctx->rsp -= 8;
        ctx->rdi = g_callback_system;
        ctx->rsi = kSysInfo;
        ctx->rdx = sizeof(OrbisNgs2SystemInfo);
        shim_sceNgs2SystemGetInfo(ctx);
        CHECK(ctx->rax == 0 && At<OrbisNgs2SystemInfo>(kSysInfo)->systemHandle == g_callback_system);
        ctx->rsp -= 8;
        ctx->rdi = g_callback_system;
        shim_sceNgs2SystemDestroy(ctx);
        CHECK(ctx->rax == ORBIS_NGS2_ERROR_FAIL);
    }
    info->hostBuffer = info->userData == 0x1234 ? kSysBuf : kRackBuf;
    if (info->userData == 0x8888) info->hostBuffer += 0x2000;
    if (info->userData == 0x9abc) --info->hostBufferSize;
    if (info->userData == 0xdef0) info->hostBuffer = kMemSize - 1;
    info->reserved[0] = 0xcafe;
    ctx->r10 = 0x1111;
    ctx->r11 = 0x2222;
    ctx->xmm[0].u64[0] = 0x3333;
    ctx->rax = info->userData == 0x8888 ? 1 : info->userData == 0xffff ? 0x804a0123u : 0;
    ctx->rsp += 136;
}

void GuestBufferFree(GuestContext *ctx) {
    auto *info = (OrbisNgs2ContextBufferInfo *)(ctx->mem_base + ctx->rdi);
    CHECK(info->reserved[0] == 0xcafe);
    if (info->userData == 0x8888) {
        ctx->rsp -= 8;
        ctx->rdi = g_callback_system;
        ctx->rsi = kSysInfo;
        ctx->rdx = sizeof(OrbisNgs2SystemInfo);
        shim_sceNgs2SystemGetInfo(ctx);
        CHECK(ctx->rax == 0 && At<OrbisNgs2SystemInfo>(kSysInfo)->systemHandle == g_callback_system);
    }
    info->reserved[1] = 0xfade;
    ++g_free_callbacks;
    ctx->rax = 0;
    ctx->rsp += 8;
}

void TestGuestAllocatorCallback() {
    constexpr uint64_t kCallback = 0x1000;
    constexpr uint64_t kFreeCallback = 0x1010;
    CHECK(recomp_dispatch_set(kCallback, GuestBufferAllocator));
    CHECK(recomp_dispatch_set(kFreeCallback, GuestBufferFree));
    auto *option = At<OrbisNgs2SystemOption>(kOption);
    *option = {};
    auto *allocator = At<OrbisNgs2BufferAllocator>(kParams);
    *allocator = {};
    g_vm_alloc_fails = true;
    CHECK(Call(shim_sceNgs2SystemCreateWithAllocator, kOption, kParams, kOut) == ORBIS_NGS2_ERROR_FAIL);
    g_vm_alloc_fails = false;
    *allocator = {kCallback, kFreeCallback, 0x1234};
    g_ctx.r10 = 0xaaaa;
    g_ctx.r11 = 0xbbbb;
    g_ctx.xmm[0].u64[0] = 0xcccc;
    CHECK(Call(shim_sceNgs2SystemCreateWithAllocator, kOption, kParams, kOut) == 0);
    CHECK(g_ctx.r10 == 0xaaaa && g_ctx.r11 == 0xbbbb && g_ctx.xmm[0].u64[0] == 0xcccc);
    const OrbisNgs2Handle sys = OutHandle();
    g_callback_system = sys;
    allocator->userData = 0x5678;
    auto *rack_option = At<OrbisNgs2RackOption>(kOption);
    *rack_option = {};
    rack_option->size = sizeof(*rack_option);
    rack_option->maxVoices = 1;
    CHECK(Call(shim_sceNgs2RackCreateWithAllocator, sys, ORBIS_NGS2_RACK_ID_SAMPLER,
               kOption, kParams, kOut) == 0);
    const OrbisNgs2Handle rack = OutHandle();
    CHECK(g_ctx.r10 == 0xaaaa && g_ctx.r11 == 0xbbbb && g_ctx.xmm[0].u64[0] == 0xcccc);
    allocator->userData = 0x9abc;
    CHECK(Call(shim_sceNgs2RackCreateWithAllocator, sys, ORBIS_NGS2_RACK_ID_SAMPLER,
               kOption, kParams, kOut) == ORBIS_NGS2_ERROR_INVALID_BUFFER_SIZE);
    allocator->userData = 0xdef0;
    CHECK(Call(shim_sceNgs2RackCreateWithAllocator, sys, ORBIS_NGS2_RACK_ID_SAMPLER,
               kOption, kParams, kOut) == ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS);
    allocator->userData = 0xffff;
    CHECK(Call(shim_sceNgs2RackCreateWithAllocator, sys, ORBIS_NGS2_RACK_ID_SAMPLER,
               kOption, kParams, kOut) == 0x804a0123u);
    allocator->userData = 0x8888;
    CHECK(Call(shim_sceNgs2RackCreateWithAllocator, sys, ORBIS_NGS2_RACK_ID_SAMPLER,
               kOption, kParams, kOut) == 0);
    const OrbisNgs2Handle extra_rack = OutHandle();
    g_ctx.rsp = 8;
    g_ctx.rdi = extra_rack;
    g_ctx.rsi = 0;
    shim_sceNgs2RackDestroy(&g_ctx);
    CHECK(g_ctx.rax == ORBIS_NGS2_ERROR_FAIL && g_free_callbacks == 2);
    CHECK(Call(shim_sceNgs2RackDestroy, extra_rack, kInfo, 0) == 0);
    CHECK(g_free_callbacks == 3 && At<OrbisNgs2ContextBufferInfo>(kInfo)->reserved[1] == 0xfade);
    g_vm_alloc_fails = true;
    allocator->allocHandler = 0;
    CHECK(Call(shim_sceNgs2RackCreateWithAllocator, sys, ORBIS_NGS2_RACK_ID_SAMPLER,
               kOption, kParams, kOut) == ORBIS_NGS2_ERROR_FAIL);
    g_vm_alloc_fails = false;
    CHECK(Call(shim_sceNgs2SystemDestroy, sys, kInfo, 0) == 0);
    CHECK(g_free_callbacks == 4 && At<OrbisNgs2ContextBufferInfo>(kInfo)->reserved[1] == 0xfade);
    CHECK(Call(shim_sceNgs2RackGetInfo, rack, kSysInfo, sizeof(OrbisNgs2RackInfo)) == 0);
    CHECK(At<OrbisNgs2RackInfo>(kSysInfo)->ownerSystemHandle == 0);
    CHECK(VoiceOf(rack, 0) != 0);
    CHECK(Call(shim_sceNgs2RackDestroy, rack, kInfo, 0) == 0);
    CHECK(g_free_callbacks == 5 && At<OrbisNgs2ContextBufferInfo>(kInfo)->reserved[1] == 0xfade);
    g_vm_alloc_enabled = true;
    auto *system_option = At<OrbisNgs2SystemOption>(kOption);
    *system_option = {};
    CHECK(Call(shim_sceNgs2SystemCreateWithAllocator, kOption, kParams, kOut) == 0);
    const OrbisNgs2Handle vm_system = OutHandle();
    rack_option = At<OrbisNgs2RackOption>(kOption);
    *rack_option = {};
    rack_option->size = sizeof(*rack_option);
    rack_option->maxVoices = 1;
    CHECK(Call(shim_sceNgs2RackCreateWithAllocator, vm_system, ORBIS_NGS2_RACK_ID_SAMPLER,
               kOption, kParams, kOut) == 0);
    const OrbisNgs2Handle vm_rack = OutHandle();
    CHECK(Call(shim_sceNgs2SystemDestroy, vm_system, 0, 0) == 0);
    CHECK(g_vm_allocations == 2 && g_vm_frees == 1);
    CHECK(Call(shim_sceNgs2RackDestroy, vm_rack, 0, 0) == 0);
    CHECK(g_vm_allocations == 2 && g_vm_frees == 2);
    g_vm_alloc_enabled = false;
    free(g_dispatch_l1[0][0]);
    free(g_dispatch_l1[0]);
    g_dispatch_l1[0] = nullptr;
    printf("[+] guest allocator callback stack and register preservation\n");
}

// A PCM16 one-shot: samples in time, the state flags of a voice whose queue runs dry, then ends.
void TestPcm16StateAndTiming() {
    Graph g = CreateGraph();
    const OrbisNgs2Handle v = g.voices[0];
    constexpr uint32_t kFrames = 600;
    WritePcm16(kWave, kFrames, 1);
    Ps4Ngs2Perf perf0, perf;
    ps4_ngs2_perf_totals(&perf0);
    {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 1, 48000);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kFrames * 2, kFrames, 0, 0, 77)});
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    }
    OrbisNgs2SamplerVoiceState s = State(v);
    CHECK(s.stateFlags == kPlaying && s.numDecodedSamples == 0 && s.numDecodedBytes == 0);
    CHECK(s.userData == 77 && s.waveformData == kWave);
    CHECK(Call(shim_sceNgs2RackGetInfo, g.racks[2], kSysInfo, sizeof(OrbisNgs2RackInfo)) == 0);
    CHECK(At<OrbisNgs2RackInfo>(kSysInfo)->activeVoiceCount == 1);

    uint32_t played = 0;
    for (int r = 0; r < 3; ++r) {
        const float *out = Render(g);
        for (uint32_t f = 0; f < kGrain; ++f, ++played) {
            // Mono through identity ports: the left channel only.
            const float want = played < kFrames ? Pcm16(played, 0) : 0.0f;
            CHECK(out[f * 2] == want);
            CHECK(out[f * 2 + 1] == 0.0f);
        }
        s = State(v);
        if (r == 0) {
            // Decoding runs one 256-sample chunk ahead of playback.
            CHECK(s.stateFlags == kPlaying && s.numDecodedSamples == kGrain && s.numDecodedBytes == 2 * kGrain * 2);
            CHECK(s.peakHeight > 0.0f && s.envelopeHeight == 1.0f);
        }
    }
    // The queue ran dry and no end of data came: still in use and playing, flagged empty.
    CHECK(s.stateFlags == (kPlaying | kEmpty));
    CHECK(s.numDecodedSamples == kFrames && s.numDecodedBytes == kFrames * 2);
    ps4_ngs2_perf_totals(&perf);
    CHECK(perf.renders == perf0.renders + 3 && perf.voice_underruns == perf0.voice_underruns + 1);
    CHECK(s.waveformData == 0);
    printf("[+] PCM16 voice plays its block sample for sample and reports decoded samples / bytes\n");

    // More data while empty: the flag clears and the voice plays on.
    {
        Params p;
        CHECK(Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, 20, 10)}).Send(v) == 0);
    }
    CHECK(Flags(v) == kPlaying);
    const float *out = Render(g);
    for (uint32_t f = 0; f < 10; ++f) CHECK(out[f * 2] == Pcm16(f, 0));
    CHECK(out[10 * 2] == 0.0f);
    CHECK(Flags(v) == (kPlaying | kEmpty));
    Render(g); // still dry: the same underrun
    ps4_ngs2_perf_totals(&perf);
    CHECK(perf.voice_underruns == perf0.voice_underruns + 2);
    // End of data (no queue flag, no blocks): the voice finishes at the next render.
    {
        Params p;
        CHECK(Blocks(p, kWave, 0, {}).Send(v) == 0);
    }
    CHECK(Flags(v) == (kPlaying | kEmpty));
    Render(g);
    s = State(v);
    CHECK(s.stateFlags == 0 && s.numDecodedSamples == kFrames + 10);
    ps4_ngs2_perf_totals(&perf);
    CHECK(perf.voice_underruns == perf0.voice_underruns + 2); // an ended voice is no underrun
    CHECK(Call(shim_sceNgs2RackGetInfo, g.racks[2], kSysInfo, sizeof(OrbisNgs2RackInfo)) == 0);
    CHECK(At<OrbisNgs2RackInfo>(kSysInfo)->activeVoiceCount == 0);
    printf("[+] an empty voice resumes with new blocks and finishes after the end of its data\n");
    DestroyGraph(g);
}

// PCM24 stereo through a port matrix that swaps the channels at half level, with skipped samples,
// a repeat and the mastering gain.
void TestPcm24MatrixSkipRepeat() {
    Graph g = CreateGraph();
    const OrbisNgs2Handle v = g.voices[1];
    constexpr uint32_t kFrames = 150, kSkip = 10, kSamples = 100;
    WritePcm24(kWave, kFrames, 2);
    const float levels[4] = {0.0f, 0.5f, 0.5f, 0.0f}; // level[out * 2 + in]
    memcpy(At<float>(kLevels), levels, sizeof(levels));
    {
        Params p;
        OrbisNgs2MasteringVoiceGainParam gain{};
        gain.fbwLevel = 0.5f;
        gain.lfeLevel = 1.0f;
        CHECK(p.Add(ORBIS_NGS2_MASTERING_VOICE_PARAM_GAIN, gain).Send(g.mastering) == 0);
    }
    {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I24L, 2, 48000);
        OrbisNgs2VoiceMatrixLevelsParam m{};
        m.matrixId = 1;
        m.numLevels = 4;
        m.aLevel = kLevels;
        p.Add(ORBIS_NGS2_VOICE_PARAM_MATRIX_LEVELS, m);
        OrbisNgs2VoicePortMatrixParam pm{};
        pm.port = 0;
        pm.matrixId = 1;
        p.Add(ORBIS_NGS2_VOICE_PARAM_PORT_MATRIX, pm);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kFrames * 6, kSamples, kSkip, 1)});
        Blocks(p, kWave, 0, {}, 1); // the only block: end of data
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    }
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        float l = 0.0f, r = 0.0f;
        if (f < 2 * kSamples) {
            const uint32_t i = kSkip + f % kSamples;
            l = Pcm24(i, 1) * 0.25f;
            r = Pcm24(i, 0) * 0.25f;
        }
        CHECK(out[f * 2] == l);
        CHECK(out[f * 2 + 1] == r);
    }
    const OrbisNgs2SamplerVoiceState s = State(v);
    CHECK(s.stateFlags == 0);
    CHECK(s.numDecodedSamples == 2 * kSamples);
    CHECK(s.numDecodedBytes == 2 * (kSkip + kSamples) * 6); // each pass reads what it plays
    printf("[+] PCM24 stereo voice: matrix levels, skip, repeat and mastering gain\n");
    DestroyGraph(g);
}

// Gravity Rush's layout: 8-channel submixer and mastering into an 8-channel float buffer. A
// stereo stream through the game's 4-level matrix (0.3 0 0 0.3), a stereo voice without a
// matrix and a mono voice with an 8-level centre matrix land on L, R and C, each on its own.
void TestEightChannelRouting() {
    Graph g = CreateGraph(kSamplerVoices, 8);
    constexpr uint32_t kFrames = kGrain;
    constexpr uint64_t kStereo = kWave, kMono = kWave + 0x10000;
    WritePcm16(kStereo, kFrames, 2); // Pcm16Value differs per channel: L and R are distinct
    WritePcm16(kMono, kFrames, 1);
    const float stereo_levels[4] = {0.3f, 0.0f, 0.0f, 0.3f}; // level[out * 2 + in]
    const float centre_levels[8] = {0, 0, 1.0f, 0, 0, 0, 0, 0}; // level[out]
    memcpy(At<float>(kLevels), stereo_levels, sizeof(stereo_levels));
    memcpy(At<float>(kLevels + 0x100), centre_levels, sizeof(centre_levels));
    auto play = [&](OrbisNgs2Handle v, uint64_t data, uint32_t channels, uint64_t levels, uint32_t num_levels) {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, channels, 48000);
        if (num_levels) {
            OrbisNgs2VoiceMatrixLevelsParam m{};
            m.matrixId = 0;
            m.numLevels = num_levels;
            m.aLevel = levels;
            p.Add(ORBIS_NGS2_VOICE_PARAM_MATRIX_LEVELS, m);
            OrbisNgs2VoicePortMatrixParam pm{};
            pm.port = 0;
            pm.matrixId = 0;
            p.Add(ORBIS_NGS2_VOICE_PARAM_PORT_MATRIX, pm);
        }
        Blocks(p, data, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kFrames * 2 * channels, kFrames)});
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    };
    auto render8 = [&] {
        CHECK(RenderTo(g, ORBIS_NGS2_WAVEFORM_TYPE_PCM_F32L, 8, kGrain * 8 * sizeof(float)) == 0);
        return At<float>(kOutBuf);
    };

    play(g.voices[0], kStereo, 2, kLevels, 4);
    const float *out = render8();
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 8 + 0] == Pcm16(f, 0) * 0.3f);
        CHECK(out[f * 8 + 1] == Pcm16(f, 1) * 0.3f);
        for (uint32_t c = 2; c < 8; ++c) CHECK(out[f * 8 + c] == 0.0f);
    }
    printf("[+] 8ch mix: stereo stream through a 4-level matrix keeps L on L and R on R\n");

    play(g.voices[1], kStereo, 2, 0, 0);
    out = render8();
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 8 + 0] == Pcm16(f, 0));
        CHECK(out[f * 8 + 1] == Pcm16(f, 1));
        for (uint32_t c = 2; c < 8; ++c) CHECK(out[f * 8 + c] == 0.0f);
    }
    printf("[+] 8ch mix: stereo voice without a matrix keeps L on L and R on R\n");

    play(g.voices[2], kMono, 1, kLevels + 0x100, 8);
    out = render8();
    for (uint32_t f = 0; f < kGrain; ++f) {
        for (uint32_t c = 0; c < 8; ++c) CHECK(out[f * 8 + c] == (c == 2 ? Pcm16(f, 0) : 0.0f));
    }
    printf("[+] 8ch mix: mono voice through a centre matrix lands on C only\n");
    DestroyGraph(g);
}

// Pitch: a 24 kHz waveform plays at half speed with linear interpolation; pitch 2 skips samples.
void TestPitch() {
    Graph g = CreateGraph();
    const OrbisNgs2Handle v = g.voices[2];
    WritePcm16(kWave, 1000, 1);
    {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 1, 24000);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, 2000, 1000)});
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    }
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        const float a = Pcm16(f / 2, 0), b = Pcm16(f / 2 + 1, 0);
        CHECK(out[f * 2] == (f % 2 ? a + (b - a) * 0.5f : a));
    }
    CHECK(State(v).numDecodedSamples == kGrain / 2);
    {
        Params p;
        OrbisNgs2SamplerVoicePitchParam pitch{};
        pitch.ratio = 4.0f; // 24 kHz at pitch 4: two input samples per output sample
        CHECK(p.Add(ORBIS_NGS2_SAMPLER_VOICE_PARAM_PITCH, pitch).Send(v) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) CHECK(out[f * 2] == Pcm16(kGrain / 2 + 2 * f, 0));
    CHECK(State(v).numDecodedSamples == kGrain / 2 + 2 * kGrain);
    printf("[+] sample rate and pitch resample the voice\n");
    DestroyGraph(g);
}

// Pause holds the voice where it is; stop and kill end it at once.
void TestPauseStopKill() {
    Graph g = CreateGraph();
    const OrbisNgs2Handle a = g.voices[0], b = g.voices[3];
    WritePcm16(kWave, 4000, 1);
    for (OrbisNgs2Handle v : {a, b}) {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 1, 48000);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, 8000, 4000)});
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    }
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PAUSE).Send(b) == 0);
    }
    CHECK(Flags(b) == (kPlaying | ORBIS_NGS2_VOICE_STATE_FLAG_PAUSED));
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) CHECK(out[f * 2] == Pcm16(f, 0)); // voice a alone
    CHECK(State(b).numDecodedSamples == 0);
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_RESUME).Send(b) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) CHECK(out[f * 2] == Pcm16(kGrain + f, 0) + Pcm16(f, 0));
    CHECK(State(a).numDecodedSamples == 2 * kGrain && State(b).numDecodedSamples == kGrain);
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_STOP).Send(a) == 0);
    }
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_KILL).Send(b) == 0);
    }
    CHECK(Flags(a) == 0 && Flags(b) == 0);
    out = Render(g);
    for (uint32_t f = 0; f < kGrain * 2; ++f) CHECK(out[f] == 0.0f);
    printf("[+] pause holds a voice, stop and kill clear its in-use flag\n");
    DestroyGraph(g);
}

// An int16 render buffer, and render buffers the system cannot fill.
void TestRenderBuffers() {
    Graph g = CreateGraph();
    const OrbisNgs2Handle v = g.voices[0];
    WritePcm16(kWave, kGrain, 1);
    {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 1, 48000);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kGrain * 2, kGrain)});
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    }
    CHECK(RenderTo(g, ORBIS_NGS2_WAVEFORM_TYPE_PCM_F32L, 2, kGrain * 2 * 4 - 4) == ORBIS_NGS2_ERROR_INVALID_BUFFER_SIZE);
    CHECK(RenderTo(g, 0x14, 2, kGrain * 2 * 4) == ORBIS_NGS2_ERROR_INVALID_BUFFER_INFO);
    CHECK(State(v).numDecodedSamples == 0); // a failed render plays nothing
    CHECK(RenderTo(g, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, kGrain * 2 * 2) == 0);
    const auto *out = At<int16_t>(kOutBuf);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == (int16_t)lrintf(Pcm16(f, 0) * 32767.0f));
        CHECK(out[f * 2 + 1] == 0);
    }
    printf("[+] int16 render buffer; undersized and unsupported buffers are rejected\n");
    DestroyGraph(g);
}

// ---- ATRAC9 ----
//
// There is no ATRAC9 encoder here and no sample may come from a game, so the test writes its own
// bitstream: mono 48 kHz frames with valid band, gradient and scale factor headers followed by
// pseudo-random spectral bits, two frames per superframe. libatrac9 decodes them to some
// non-silent signal; the reference is that same stream decoded by libatrac9 directly, and the
// test checks that the voice delivers exactly it (superframe padding, block boundaries, skip).

constexpr uint32_t kAt9FrameBytes = 256;
constexpr uint32_t kAt9SuperframeBytes = 2 * kAt9FrameBytes;
constexpr uint32_t kAt9Config = 0xFEu << 24 | 7u << 20 | 0u << 17 | (kAt9FrameBytes - 1) << 5 | 1u << 3;

void TestWaveformFrameInfo() {
    auto *format = At<OrbisNgs2WaveformFormat>(kOption);
    auto *out = At<uint32_t>(kState);
    *format = {ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, 48000, kAt9Config, 0, 0};
    out[0] = out[1] = out[2] = out[3] = 0xdeadbeef;
    const size_t allocations = g_news;
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, kState + 8, kState + 12) == 0);
    CHECK(g_news == allocations);
    CHECK(out[0] == kAt9SuperframeBytes && out[1] == 512 && out[2] == 2 && out[3] == 256);

    // Pang passes a null units-per-frame output.
    out[2] = 0xdeadbeef;
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, 0, kState + 12) == 0);
    CHECK(out[0] == 512 && out[1] == 512 && out[2] == 0xdeadbeef && out[3] == 256);

    format->configData = (kAt9Config & ~(3u << 3)) | (3u << 3);
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, kState + 8, kState + 12) == 0);
    CHECK(out[0] == 2048 && out[1] == 2048 && out[2] == 8 && out[3] == 256);

    format->configData = (kAt9Config & ~(0xfu << 20)) | (4u << 20);
    format->sampleRate = 24000;
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, kState + 8, kState + 12) == 0);
    CHECK(out[0] == 512 && out[1] == 256 && out[2] == 2 && out[3] == 128);
    format->configData = (kAt9Config & ~(0xfu << 20)) | (1u << 20);
    format->sampleRate = 12000;
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, kState + 8, kState + 12) == 0);
    CHECK(out[0] == 512 && out[1] == 128 && out[2] == 2 && out[3] == 64);
    format->configData = (kAt9Config & ~(0xfu << 20)) | (6u << 20);
    format->sampleRate = 44100;
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, 0, kState + 12) ==
          ORBIS_NGS2_ERROR_INVALID_WAVEFORM_SAMPLE_RATE);

    *format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I24L, 2, 44100, 0, 0, 0};
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, kState + 8, kState + 12) == 0);
    CHECK(out[0] == 6 && out[1] == 1 && out[2] == 1 && out[3] == 0);
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, 0, 0, 0, 0) == ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS);
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kMemSize - 2, 0, 0) ==
          ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS);
    CHECK(out[0] == 6);

    *format = {ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, 48000, kAt9Config | 0x10000, 0, 0};
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, 0, kState + 12) ==
          ORBIS_NGS2_ERROR_INVALID_WAVEFORM_FORMAT);
    format->configData = kAt9Config;
    format->numChannels = 2;
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, 0, kState + 12) ==
          ORBIS_NGS2_ERROR_INVALID_WAVEFORM_FORMAT);
    format->numChannels = 1;
    format->waveformType = 0xff;
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, 0, kState + 12) ==
          ORBIS_NGS2_ERROR_UNKNOWN_WAVEFORM_FORMAT);
    CHECK(out[0] == 6 && out[1] == 1 && out[3] == 0);
    printf("[+] waveform frame info: ATRAC9 superframes, PCM and invalid inputs\n");
}

struct BitWriter {
    uint8_t *data;
    size_t bit = 0;
    void Put(uint32_t value, int bits) {
        for (int i = bits - 1; i >= 0; --i, ++bit) {
            if ((value >> i) & 1) data[bit >> 3] |= (uint8_t)(0x80 >> (bit & 7));
        }
    }
};

// Writes `superframes` superframes at `dst` and their decoded samples to `pcm`.
void BuildAtrac9(uint8_t *dst, uint32_t superframes, std::vector<float> *pcm) {
    unsigned char cfg[4] = {(unsigned char)(kAt9Config >> 24), (unsigned char)(kAt9Config >> 16),
                            (unsigned char)(kAt9Config >> 8), (unsigned char)kAt9Config};
    void *h = Atrac9GetHandle();
    CHECK(h && Atrac9InitDecoder(h, cfg) == 0);
    Atrac9CodecInfo info;
    CHECK(Atrac9GetCodecInfo(h, &info) == 0);
    CHECK(info.channels == 1 && info.samplingRate == 48000 && info.frameSamples == 256 &&
          info.framesInSuperframe == 2 && info.superframeSize == (int)kAt9SuperframeBytes);
    memset(dst, 0, (size_t)superframes * kAt9SuperframeBytes);
    uint32_t seed = 0x2468ace1u;
    float frame[256];
    for (uint32_t sf = 0; sf < superframes; ++sf) {
        size_t off = (size_t)sf * kAt9SuperframeBytes;
        for (int f = 0; f < 2; ++f) {
            BitWriter w{dst + off};
            w.Put(f ? 1 : 0, 1); // first frame of the superframe
            w.Put(0, 1);         // band params follow
            w.Put(5, 4);         // 8 bands
            w.Put(0, 1);         // no band extension
            w.Put(1, 2);         // gradient mode 1, start unit 0, start value 0, boundary 0
            w.Put(0, 5);
            w.Put(0, 5);
            w.Put(0, 4);
            w.Put(0, 1);  // no extension data
            w.Put(1, 2);  // constant-length scale factors: 2 bits over a base of 22
            w.Put(0, 2);
            w.Put(22, 5);
            while (w.bit < 100 * 8) {
                seed = seed * 1103515245u + 12345u;
                w.Put((seed >> 16) & 1, 1);
            }
            int used = 0;
            CHECK(Atrac9DecodeF32(h, dst + off, (int)((size_t)(sf + 1) * kAt9SuperframeBytes - off), frame, &used, 0) == 0);
            CHECK(used > 0 && (uint32_t)used < kAt9FrameBytes);
            memset(dst + off + used, 0, (size_t)(sf + 1) * kAt9SuperframeBytes - off - used); // bits past the frame
            off += (size_t)used;
            pcm->insert(pcm->end(), frame, frame + 256);
        }
    }
    Atrac9ReleaseHandle(h);
    float peak = 0.0f;
    for (float x : *pcm) peak = std::max(peak, std::fabs(x));
    CHECK(peak > 0.01f && peak < 1.0f);
}

void TestCustomSampler() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->maxChannelWorks = 2;
    opt->maxWaveformBlocks = 2;
    opt->maxAtrac9Decoders = 1;
    opt->maxAtrac9ChannelWorks = 2;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER, kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle voice = VoiceOf(OutHandle(), 0);
    WritePcm16(kWave, kGrain * 4, 2);
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, kGrain * 4 * 4, kGrain * 4, 0, 0, 0x1234);
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        Patch(p, 0, g.mastering);
        Patch(p, 1, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(f, 0));
        CHECK(out[f * 2 + 1] == Pcm16(f, 1));
    }
    CHECK(Call(shim_sceNgs2VoiceGetState, voice, kState, sizeof(OrbisNgs2CustomSamplerVoiceState)) == 0);
    const auto state = *At<OrbisNgs2CustomSamplerVoiceState>(kState);
    CHECK(state.stateFlags == kPlaying && state.waveformData == kWave && state.userData == 0x1234);
    CHECK(state.numDecodedSamples == kGrain && state.decodedDataSize >= kGrain * 4);
    {
        Params p;
        OrbisNgs2SamplerVoicePitchParam pitch{};
        pitch.ratio = 2.0f;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_PITCH, pitch);
        CHECK(p.Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(kGrain + 2 * f, 0));
        CHECK(out[f * 2 + 1] == Pcm16(kGrain + 2 * f, 1));
    }

    std::vector<float> ref;
    BuildAtrac9(At<uint8_t>(kWave), 2, &ref);
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, 2 * kAt9SuperframeBytes, 1024);
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, 48000, kAt9Config, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoicePitchParam pitch{};
        pitch.ratio = 1.0f;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_PITCH, pitch);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
#ifdef NGS2_TEST_AJM_CONCURRENCY
    std::atomic<bool> ready{false};
    std::atomic<bool> stop{false};
    std::thread ajm([&] {
        alignas(8) uint8_t memory[2048]{};
        memory[0x100] = (uint8_t)(kAt9Config >> 24);
        memory[0x101] = (uint8_t)(kAt9Config >> 16);
        memory[0x102] = (uint8_t)(kAt9Config >> 8);
        memory[0x103] = (uint8_t)kAt9Config;
        GuestContext ctx{};
        ctx.mem_base = memory;
        ctx.mem_size = sizeof(memory);
        do {
            ctx.rdi = 0x100;
            ctx.rsi = 0x200;
            ctx.rsp = 0x700;
            shim_sceAjmDecAt9ParseConfigData(&ctx);
            CHECK(ctx.rax == 0);
            ready.store(true);
        } while (!stop.load());
    });
    while (!ready.load()) std::this_thread::yield();
#endif
    for (uint32_t grain = 0; grain < 4; ++grain) {
        out = Render(g);
        for (uint32_t f = 0; f < kGrain; ++f) {
            CHECK(out[f * 2] == ref[grain * kGrain + f] && out[f * 2 + 1] == 0.0f);
        }
    }
#ifdef NGS2_TEST_AJM_CONCURRENCY
    stop.store(true);
    ajm.join();
#endif

    // A setup exceeding the rack's channel resources must stop the previous waveform.
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 3, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain * 2; ++f) CHECK(out[f] == 0.0f);

    WritePcm16(kWave, kGrain * 3, 2);
    for (uint32_t i = 0; i < 3; ++i)
        At<OrbisNgs2WaveformBlock>(kBlocks)[i] = Block(i * kGrain * 4, kGrain * 4, kGrain);
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 3;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    for (uint32_t grain = 0; grain < 3; ++grain) {
        out = Render(g);
        for (uint32_t f = 0; f < kGrain; ++f) {
            const uint32_t sample = grain * kGrain + f;
            CHECK(out[f * 2] == (grain < 2 ? Pcm16(sample, 0) : 0.0f));
            CHECK(out[f * 2 + 1] == (grain < 2 ? Pcm16(sample, 1) : 0.0f));
        }
    }

    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_KILL).Send(voice) == 0);
    }

    // An unsupported module must not be treated as a module-free sampler.
    opt->numModules = 1;
    opt->modules[0].moduleId = 0x12;
    SetBufferInfo(kRackBuf + 4 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER, kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle unsupported = VoiceOf(OutHandle(), 0);
    WritePcm16(kWave, kGrain, 2);
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, kGrain * 4, kGrain);
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(unsupported) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain * 2; ++f) CHECK(out[f] == 0.0f);
    DestroyGraph(g);
    printf("[+] module-free custom sampler: PCM, pitch, ATRAC9, state and unsupported graphs\n");
}

static int32_t g_fx2_result;
static uint32_t g_fx2_calls;
static uint32_t g_fx2_first_flags;
static uint32_t g_fx2_setup_calls;
static uint32_t g_fx2_cleanup_calls;
static OrbisNgs2Handle g_fx2_system;
static OrbisNgs2Handle g_fx2_rack;

void Fx2ProcessHandler(GuestContext *ctx) {
    auto *process = At<OrbisNgs2CustomFx2ProcessContext>(ctx->rdi);
    CHECK(process->numInputChannels == 2 && process->numOutputChannels == 2);
    CHECK(process->numGrainSamples == kGrain && process->sampleRate == 48000);
    if (g_fx2_calls == 0) g_fx2_first_flags = process->flags;
    const uint64_t saved_rsp = ctx->rsp;
    const uint64_t saved_rax = ctx->rax;
    const uint64_t saved_rdi = ctx->rdi;
    const uint64_t saved_rsi = ctx->rsi;
    ctx->rsp -= 8;
    ctx->rdi = g_fx2_system;
    ctx->rsi = 0;
    shim_sceNgs2SystemDestroy(ctx);
    CHECK(ctx->rax == ORBIS_NGS2_ERROR_FAIL);
    ctx->rsp = saved_rsp;
    ctx->rax = saved_rax;
    ctx->rdi = saved_rdi;
    ctx->rsi = saved_rsi;
    const uint64_t *channels = At<uint64_t>(process->channelData);
    const float multiplier = *At<float>(process->param);
    for (uint32_t c = 0; c < process->numOutputChannels; ++c) {
        float *samples = At<float>(channels[c]);
        for (uint32_t f = 0; f < process->numGrainSamples; ++f) samples[f] *= multiplier;
    }
    ++g_fx2_calls;
    ctx->rax = (uint64_t)(int64_t)g_fx2_result;
}

void Fx2SetupHandler(GuestContext *ctx) {
    auto *setup = At<OrbisNgs2CustomFx2SetupContext>(ctx->rdi);
    CHECK(setup->maxVoices == 1 && setup->voiceIndex == 0 && setup->userData == 0x77);
    const uint64_t saved_rsp = ctx->rsp;
    const uint64_t saved_rax = ctx->rax;
    const uint64_t saved_rdi = ctx->rdi;
    const uint64_t saved_rsi = ctx->rsi;
    ctx->rsp -= 8;
    ctx->rdi = g_fx2_system;
    ctx->rsi = 0;
    shim_sceNgs2SystemDestroy(ctx);
    CHECK(ctx->rax == ORBIS_NGS2_ERROR_FAIL);
    ctx->rsp = saved_rsp;
    ctx->rax = saved_rax;
    ctx->rdi = saved_rdi;
    ctx->rsi = saved_rsi;
    ++g_fx2_setup_calls;
    ctx->rax = 0;
}

void Fx2CleanupHandler(GuestContext *ctx) {
    const uint64_t saved_rsp = ctx->rsp;
    const uint64_t saved_rax = ctx->rax;
    const uint64_t saved_rdi = ctx->rdi;
    const uint64_t saved_rsi = ctx->rsi;
    ctx->rsp -= 8;
    ctx->rdi = g_fx2_rack;
    ctx->rsi = 0;
    shim_sceNgs2RackDestroy(ctx);
    CHECK(ctx->rax == ORBIS_NGS2_ERROR_FAIL);
    ctx->rsp = saved_rsp;
    ctx->rax = saved_rax;
    ctx->rdi = saved_rdi;
    ctx->rsi = saved_rsi;
    ++g_fx2_cleanup_calls;
    ctx->rax = 0;
}

void TestCustomSamplerFx2() {
    constexpr uint64_t kFx2Handler = 0x1900;
    constexpr uint64_t kFx2SetupHandler = 0x1910;
    constexpr uint64_t kFx2CleanupHandler = 0x1920;
    CHECK(recomp_dispatch_set(kFx2Handler, Fx2ProcessHandler));
    CHECK(recomp_dispatch_set(kFx2SetupHandler, Fx2SetupHandler));
    CHECK(recomp_dispatch_set(kFx2CleanupHandler, Fx2CleanupHandler));
    Graph g = CreateGraph(1);
    g_fx2_system = g.system;
    g_fx2_setup_calls = 0;
    g_fx2_cleanup_calls = 0;
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->numModules = 1;
    opt->maxChannelWorks = 2;
    opt->maxWaveformBlocks = 2;
    opt->maxAtrac9Decoders = 1;
    opt->maxAtrac9ChannelWorks = 2;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2;
    opt->modules[0].option = kLevels;
    *At<OrbisNgs2CustomFx2ModuleOption>(kLevels) = {};
    auto *fx2 = At<OrbisNgs2CustomFx2ModuleOption>(kLevels);
    fx2->size = sizeof(*fx2);
    fx2->setupHandler = kFx2SetupHandler;
    fx2->cleanupHandler = kFx2CleanupHandler;
    fx2->processHandler = kFx2Handler;
    fx2->paramSize = sizeof(float);
    fx2->userData = 0x77;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x8000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER, kOption, kInfo, kOut) == 0);
    g_fx2_rack = OutHandle();
    CHECK(g_fx2_setup_calls == 1);
    const OrbisNgs2Handle voice = VoiceOf(g_fx2_rack, 0);

    *At<float>(kLevels + 0x100) = 2.0f;
    OrbisNgs2CustomVoiceFx2Param fx2_param{};
    fx2_param.data = kLevels + 0x100;
    fx2_param.dataSize = sizeof(float);
    Params params;
    params.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_USER_FX2, fx2_param);
    CHECK(params.Send(voice) == 0);

    WritePcm16(kWave, kGrain * 4, 2);
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, kGrain * 4, kGrain);
    Params setup;
    OrbisNgs2SamplerVoiceSetupParam sampler{};
    sampler.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
    setup.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, sampler);
    OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
    blocks.data = kWave;
    blocks.numBlocks = 1;
    blocks.aBlock = kBlocks;
    setup.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
    Patch(setup, 0, g.mastering);
    Event(setup, ORBIS_NGS2_VOICE_EVENT_PLAY);
    CHECK(setup.Send(voice) == 0);

    g_fx2_result = 0;
    g_fx2_calls = 0;
    g_fx2_first_flags = 0;
    const float *out = Render(g);
    CHECK(g_fx2_calls == 1);
    CHECK(g_fx2_first_flags == 3);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(f, 0) * 2.0f);
        CHECK(out[f * 2 + 1] == Pcm16(f, 1) * 2.0f);
    }

    g_fx2_result = -42;
    CHECK(RenderTo(g, ORBIS_NGS2_WAVEFORM_TYPE_PCM_F32L, 2, kGrain * 2 * sizeof(float)) == (uint32_t)-42);
    CHECK(g_fx2_calls == 2);
    DestroyGraph(g);
    CHECK(g_fx2_cleanup_calls == 1);
    printf("[+] custom sampler FX2 lifecycle, processing, reentrancy, errors and allocation-free render\n");
}

void TestCustomSubmixerReverb() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSubmixerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->numModules = 1;
    opt->maxInputs = 1;
    opt->maxChannels = 2;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_REVERB;
    opt->modules[0].option = kLevels;
    *At<OrbisNgs2CustomReverbModuleOption>(kLevels) = {
        sizeof(OrbisNgs2CustomReverbModuleOption), 0, 0};
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x20000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle rack = OutHandle();
    const OrbisNgs2Handle voice = VoiceOf(rack, 0);
    {
        Params p;
        OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
        setup.numInputChannels = 2;
        setup.numOutputChannels = 2;
        p.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, setup);
        Patch(p, 0, g.mastering);
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(voice) == 0);
    }

    memset(At<uint8_t>(kWave), 0, kGrain * 4);
    At<int16_t>(kWave)[0] = 32767;
    At<int16_t>(kWave)[1] = 32767;
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, kGrain * 4, kGrain);
    auto play_sampler = [&] {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000);
        Blocks(p, kWave, 0, {Block(0, kGrain * 4, kGrain)});
        Patch(p, 0, rack);
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(g.voices[0]) == 0);
    };
    auto set_reverb = [&](float wet, float dry) {
        Params p;
        OrbisNgs2CustomVoiceReverbParam param{};
        param.reverb.wet = wet;
        param.reverb.dry = dry;
        param.reverb.decayTime = 1.0f;
        param.reverb.decayHfRatio = 1.0f;
        param.reverb.reflectionsDelay = 0.0f;
        param.reverb.reverbDelay = 0.0f;
        param.reverb.diffusion = 50.0f;
        param.reverb.density = 50.0f;
        param.reverb.hfReference = 5000.0f;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_REVERB, param);
        CHECK(p.Send(voice) == 0);
    };

    set_reverb(0.0f, 1.0f);
    play_sampler();
    const float *out = Render(g);
    CHECK(std::fabs(out[0] - 32767.0f / 32768.0f) < 1e-6f);
    for (uint32_t f = 1; f < kGrain; ++f) CHECK(out[f * 2] == 0.0f && out[f * 2 + 1] == 0.0f);

    set_reverb(1.0f, 0.0f);
    play_sampler();
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) CHECK(out[f * 2] == 0.0f && out[f * 2 + 1] == 0.0f);
    out = Render(g);
    CHECK(std::fabs(out[32 * 2]) > 0.1f && out[32 * 2 + 1] == out[32 * 2]);
    DestroyGraph(g);
    printf("[+] custom submixer reverb dry path and allocation-free early-reflection tail\n");
}

void TestCustomSubmixerFx2() {
    Graph g = CreateGraph(1);
    g_fx2_system = g.system;
    g_fx2_result = 0;
    g_fx2_calls = 0;
    g_fx2_first_flags = 0;
    auto *opt = At<OrbisNgs2CustomSubmixerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->numModules = 1;
    opt->maxInputs = 1;
    opt->maxChannels = 2;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2;
    opt->modules[0].option = kLevels;
    auto *fx2 = At<OrbisNgs2CustomFx2ModuleOption>(kLevels);
    *fx2 = {};
    fx2->size = sizeof(*fx2);
    fx2->processHandler = 0x1900;
    fx2->paramSize = sizeof(float);
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x8000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER,
               kOption, kInfo, kOut) == 0);
    g_fx2_rack = OutHandle();
    const OrbisNgs2Handle voice = VoiceOf(g_fx2_rack, 0);
    *At<float>(kLevels + 0x100) = 2.0f;
    OrbisNgs2CustomVoiceFx2Param param{};
    param.data = kLevels + 0x100;
    param.dataSize = sizeof(float);
    Params effect;
    effect.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_USER_FX2, param);
    CHECK(effect.Send(voice) == 0);
    {
        Params p;
        OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
        setup.numInputChannels = 2;
        setup.numOutputChannels = 2;
        p.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, setup);
        Patch(p, 0, g.mastering);
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(voice) == 0);
    }

    WritePcm16(kWave, kGrain, 2);
    {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kGrain * 4, kGrain)});
        Patch(p, 0, g_fx2_rack);
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(g.voices[0]) == 0);
    }
    const float *out = Render(g);
    CHECK(g_fx2_calls == 1 && g_fx2_first_flags == 3);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(f, 0) * 2.0f);
        CHECK(out[f * 2 + 1] == Pcm16(f, 1) * 2.0f);
    }
    DestroyGraph(g);
    printf("[+] custom submixer FX2 processing and allocation-free render\n");
}

void TestCustomSamplerEnvelope() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->stateSize = 48 + sizeof(OrbisNgs2CustomEnvelopeModuleState);
    opt->numBuffers = 2;
    opt->numModules = 1;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_ENVELOPE;
    opt->modules[0].destBufferId = 1;
    opt->modules[0].stateOffset = 48;
    opt->modules[0].stateSize = sizeof(OrbisNgs2CustomEnvelopeModuleState);
    opt->ports[0].sourceBufferId = 1;
    opt->maxChannelWorks = 2;
    opt->maxWaveformBlocks = 1;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle voice = VoiceOf(OutHandle(), 0);
    const int16_t samples[] = {16384, 16384};
    for (uint32_t f = 0; f < 4 * kGrain; ++f)
        memcpy(At<uint8_t>(kWave + f * 4), samples, sizeof(samples));
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, 4 * kGrain * 4, 4 * kGrain);
    auto *points = At<OrbisNgs2EnvelopePoint>(kLevels);
    points[0] = {0, 2 * kGrain, 1.0f};
    points[1] = {0, kGrain / 2, 0.0f};
    OrbisNgs2CustomVoiceEnvelopeParam envelope{};
    envelope.numForwardPoints = envelope.numReleasePoints = 1;
    envelope.points = kLevels;
    auto play = [&] {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_ENVELOPE, envelope);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    };
    play();
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        CHECK(out[f * 2] == (float)f / 1024.0f && out[f * 2 + 1] == out[f * 2]);
    CHECK(Call(shim_sceNgs2VoiceGetState, voice, kState, opt->stateSize) == 0);
    CHECK(At<OrbisNgs2CustomSamplerVoiceState>(kState)->waveformData == kWave);
    CHECK(At<OrbisNgs2CustomSamplerVoiceState>(kState)->numDecodedSamples == kGrain);
    CHECK(At<OrbisNgs2CustomEnvelopeModuleState>(kState + 48)->height == 0.5f);
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_STOP).Send(voice) == 0);
        CHECK(Flags(voice) & ORBIS_NGS2_VOICE_STATE_FLAG_PLAYING);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        const float expected = f < kGrain / 2 ? 0.25f * (1.0f - (float)f / 128.0f) : 0.0f;
        CHECK(out[f * 2] == expected && out[f * 2 + 1] == expected);
    }
    CHECK(Flags(voice) == 0);
    {
        Params p;
        OrbisNgs2CustomVoiceEnvelopeParam query{};
        query.points = kState;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_ENVELOPE | 0x8000, query).Send(voice) == 0);
        CHECK(At<OrbisNgs2CustomVoiceEnvelopeParam>(kParams)->numReleasePoints == 1);
        CHECK(At<OrbisNgs2EnvelopePoint>(kState)[0].duration == 2 * kGrain);
    }
    envelope.numForwardPoints = 2;
    points[0] = {0, 0, 1.0f};
    points[1] = {0, kGrain, 0.5f};
    points[2] = {0, kGrain, 0.0f};
    play();
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        const float expected = 0.5f - (float)f / (4.0f * kGrain);
        CHECK(out[f * 2] == expected && out[f * 2 + 1] == expected);
    }
    points[1] = {0, 0, 0.5f};
    play();
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        CHECK(out[f * 2] == 0.25f && out[f * 2 + 1] == 0.25f);
    envelope.numForwardPoints = 1;
    points[1] = {0, kGrain / 2, 0.0f};
    const int expected_midpoint[] = {7872, 24260, 16384, 16383, 23169};
    for (uint32_t curve = 1; curve <= 5; ++curve) {
        points[0] = {curve, kGrain, 1.0f};
        play();
        out = Render(g);
        CHECK(std::fabs(out[kGrain] - 0.5f * expected_midpoint[curve - 1] / 32768.0f) < 0.00004f);
        const float last = out[(kGrain - 1) * 2];
        out = Render(g);
        CHECK(out[0] == last && out[1] == last);
    }
    points[0] = {0, 2 * kGrain, 1.0f};
    play();
    Render(g);
    points[0].duration = kGrain / 4;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_ENVELOPE, envelope).Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        CHECK(out[f * 2] == 0.25f && out[f * 2 + 1] == 0.25f);
    CHECK(Flags(voice) & ORBIS_NGS2_VOICE_STATE_FLAG_PLAYING);
    {
        Params p;
        points[0].curve = 6;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_ENVELOPE, envelope).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_ENVELOPE_CURVE);
    }
    {
        Params p;
        envelope.numForwardPoints = 9;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_ENVELOPE, envelope).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_NUM_ENVELOPE_POINTS);
    }
    DestroyGraph(g);
    printf("[+] custom sampler envelope curves, release, state and control validation\n");
}

void TestCustomSamplerDistortion() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 2;
    opt->numModules = 1;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_DISTORTION;
    opt->modules[0].destBufferId = 1;
    opt->ports[0].sourceBufferId = 1;
    opt->maxChannelWorks = 2;
    opt->maxWaveformBlocks = 1;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle voice = VoiceOf(OutHandle(), 0);
    {
        Params p;
        OrbisNgs2CustomVoiceDistortionParam query{};
        query.reserved = 0x12345678;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DISTORTION | 0x8000, query).Send(voice) == 0);
        const auto *result = At<OrbisNgs2CustomVoiceDistortionParam>(kParams);
        CHECK(result->flags == 0 && result->a == 0 && result->wetLevel == 0);
        CHECK(result->reserved == 0x12345678);
    }
    const int16_t samples[] = {2048, 4096, 8192, 16384, -2048, -4096, -8192, -16384};
    for (uint32_t f = 0; f < 3 * kGrain; ++f) {
        const int16_t sample = samples[f % 8];
        const int16_t stereo[] = {sample, sample};
        memcpy(At<uint8_t>(kWave + f * 4), stereo, sizeof(stereo));
    }
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, 3 * kGrain * 4, 3 * kGrain);
    OrbisNgs2CustomVoiceDistortionParam distortion{};
    distortion.a = 2.0f;
    distortion.b = 1.0f;
    distortion.clip = 0.5f;
    distortion.gate = 0.125f;
    distortion.wetLevel = 0.5f;
    distortion.dryLevel = 0.25f;
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DISTORTION, distortion);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    const float expected[] = {0.015625f, 0.1484375f, 0.28125f, 0.375f,
                              -0.015625f, -0.1484375f, -0.28125f, -0.375f};
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        CHECK(out[f * 2] == expected[f % 8] && out[f * 2 + 1] == expected[f % 8]);

    distortion.flags = 3;
    distortion.a = -1;
    distortion.b = 50;
    distortion.clip = 1.5f;
    distortion.gate = 2;
    distortion.wetLevel = 40;
    distortion.dryLevel = -1;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DISTORTION, distortion).Send(voice) == 0);
    }
    {
        Params p;
        OrbisNgs2CustomVoiceDistortionParam query{};
        query.reserved = 0x12345678;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DISTORTION | 0x8000, query).Send(voice) == 0);
        const auto *result = At<OrbisNgs2CustomVoiceDistortionParam>(kParams);
        CHECK(result->flags == 1 && result->a == 0 && result->b == 10);
        CHECK(result->clip == 1 && result->gate == 1 && result->wetLevel == 32 && result->dryLevel == 0);
        CHECK(result->reserved == 0x12345678);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        CHECK(out[f * 2] == samples[f % 8] / 32768.0f && out[f * 2 + 1] == out[f * 2]);
    distortion.flags = 0;
    distortion.a = 1;
    distortion.b = 0;
    distortion.clip = 1;
    distortion.gate = 0.125f;
    distortion.wetLevel = 1;
    distortion.dryLevel = 0;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DISTORTION, distortion).Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        const float input = samples[f % 8] / 32768.0f;
        const float expected_gate = std::fabs(input) < 0.125f ? 0.0f : input;
        CHECK(out[f * 2] == expected_gate && out[f * 2 + 1] == expected_gate);
    }
    {
        Params p;
        struct ShortDistortion { OrbisNgs2VoiceParamHeader header; } short_param{};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DISTORTION, short_param).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE);
    }
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DISTORTION | 1, distortion).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID);
    }
    DestroyGraph(g);
    printf("[+] custom sampler distortion processing, bypass and controls\n");
}

void TestCustomSamplerDirectFilter() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 2;
    opt->numModules = 1;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER;
    opt->modules[0].destBufferId = 1;
    opt->ports[0].sourceBufferId = 1;
    opt->maxChannelWorks = 2;
    opt->maxWaveformBlocks = 2;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle voice = VoiceOf(OutHandle(), 0);
    const int16_t samples[2] = {16384, 8192};
    for (uint32_t f = 0; f < 6 * kGrain; ++f)
        memcpy(At<uint8_t>(kWave + f * 4), samples, sizeof(samples));
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, 6 * kGrain * 4, 6 * kGrain);
    OrbisNgs2CustomVoiceFilterParam filter{};
    filter.type = ORBIS_NGS2_CUSTOM_FILTER_TYPE_DIRECT;
    filter.channelMask = 2;
    filter.coefficients[0] = 0.5f;
    filter.coefficients[1] = 0.25f;
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, filter);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    const float *out = Render(g);
    CHECK(out[0] == 0.25f);
    for (uint32_t f = 1; f < kGrain; ++f) CHECK(out[f * 2] == 0.375f);
    for (uint32_t f = 0; f < kGrain; ++f) CHECK(out[f * 2 + 1] == 0.25f);
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) CHECK(out[f * 2] == 0.375f && out[f * 2 + 1] == 0.25f);
    filter.coefficients[0] = filter.coefficients[1] = 0;
    filter.coefficients[3] = 0.5f;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, filter).Send(voice) == 0);
    }
    out = Render(g);
    CHECK(out[0] == 0.1875f && out[2] == 0.09375f && out[4] == 0.046875f);
    filter.type = ORBIS_NGS2_CUSTOM_FILTER_TYPE_BYPASS;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, filter).Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) CHECK(out[f * 2] == 0.5f && out[f * 2 + 1] == 0.25f);
    filter.type = ORBIS_NGS2_CUSTOM_FILTER_TYPE_DIRECT;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, filter).Send(voice) == 0);
    }
    out = Render(g);
    CHECK(out[0] == 0.25f && out[2] == 0.125f);
    {
        Params p;
        OrbisNgs2CustomVoiceFilterParam query{};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER | 0x8000, query).Send(voice) == 0);
        const auto *result = At<OrbisNgs2CustomVoiceFilterParam>(kParams);
        CHECK(result->type == ORBIS_NGS2_CUSTOM_FILTER_TYPE_DIRECT && result->channelMask == 2);
        CHECK(result->coefficients[3] == 0.5f);
    }
    filter.type = 11;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, filter).Send(voice) == ORBIS_NGS2_ERROR_FAIL);
    }
    out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.0f);
    filter.type = ORBIS_NGS2_CUSTOM_FILTER_TYPE_BYPASS;
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, filter).Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) CHECK(out[f * 2] == 0.5f && out[f * 2 + 1] == 0.25f);
    {
        Params p;
        OrbisNgs2CustomVoiceGainParam gain{};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID);
    }
    {
        Params p;
        struct ShortFilter { OrbisNgs2VoiceParamHeader header; } short_filter{};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, short_filter).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE);
    }
    filter.type = ORBIS_NGS2_CUSTOM_FILTER_TYPE_DIRECT;
    filter.coefficients[0] = 0.5f;
    filter.coefficients[1] = 0.25f;
    filter.coefficients[3] = 0.0f;
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, filter);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    out = Render(g);
    CHECK(out[0] == 0.25f && out[2] == 0.375f);
    const float expected[5][3] = {
        {0.125f, 0.375f, 0.5f},
        {0.125f, -0.125f, 0.0f},
        {0.125f, 0.125f, 0.0f},
        {0.25f, 0.25f, 0.0f},
        {0.25f, 0.25f, 0.5f},
    };
    for (uint32_t type = ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOWPASS;
         type <= ORBIS_NGS2_CUSTOM_FILTER_TYPE_NOTCH; ++type) {
        filter.type = type;
        filter.coefficients[0] = 12000.0f;
        filter.coefficients[1] = 0.5f;
        {
            Params p;
            OrbisNgs2SamplerVoiceSetupParam setup{};
            setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
            p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
            OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
            blocks.data = kWave;
            blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
            blocks.numBlocks = 1;
            blocks.aBlock = kBlocks;
            p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
            p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, filter);
            CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
        }
        out = Render(g);
        for (uint32_t f = 0; f < 3; ++f) {
            CHECK(std::fabs(out[f * 2] - expected[type - 1][f]) < 1e-6f);
            CHECK(out[f * 2 + 1] == 0.25f);
        }
    }
    struct FirstSamples { float values[4]; };
    auto lowpass = [&](float frequency, float q) {
        filter.type = ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOWPASS;
        filter.coefficients[0] = frequency;
        filter.coefficients[1] = q;
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, filter);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
        const float *audio = Render(g);
        FirstSamples result{};
        for (uint32_t f = 0; f < 4; ++f) result.values[f] = audio[f * 2];
        return result;
    };
    const FirstSamples min_clamped = lowpass(-100.0f, 0.0f);
    const FirstSamples min_boundary = lowpass(48.0f, 0.0001f);
    const FirstSamples max_clamped = lowpass(100000.0f, 100.0f);
    const FirstSamples max_boundary = lowpass(23952.0f, 32.0f);
    for (uint32_t f = 0; f < 4; ++f) {
        CHECK(std::fabs(min_clamped.values[f] - min_boundary.values[f]) < 1e-6f);
        CHECK(std::fabs(max_clamped.values[f] - max_boundary.values[f]) < 1e-6f);
    }
    const auto response = [&](uint32_t type, uint32_t signal) {
        for (uint32_t f = 0; f < 6 * kGrain; ++f) {
            const int16_t sample = signal == 0 ? 2048 :
                                   signal == 1 ? (f % 2 ? -2048 : 2048) :
                                   f % 4 == 0 ? 2048 : f % 4 == 2 ? -2048 : 0;
            const int16_t stereo[] = {sample, 0};
            memcpy(At<uint8_t>(kWave + f * 4), stereo, sizeof(stereo));
        }
        filter.type = type;
        filter.channelMask = 0;
        filter.coefficients[0] = 12000.0f;
        filter.coefficients[1] = 1.0f;
        filter.coefficients[2] = 4.0f;
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER, filter);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
        return Render(g)[(kGrain - 4) * 2];
    };
    constexpr float amplitude = 0.0625f;
    CHECK(std::fabs(response(ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOW_SHELF, 0) - 4 * amplitude) < 1e-5f);
    CHECK(std::fabs(response(ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOW_SHELF, 1) - amplitude) < 1e-5f);
    CHECK(std::fabs(response(ORBIS_NGS2_CUSTOM_FILTER_TYPE_HIGH_SHELF, 0) - amplitude) < 1e-5f);
    CHECK(std::fabs(response(ORBIS_NGS2_CUSTOM_FILTER_TYPE_HIGH_SHELF, 1) - 4 * amplitude) < 1e-5f);
    CHECK(std::fabs(response(ORBIS_NGS2_CUSTOM_FILTER_TYPE_PEAK, 2) - 4 * amplitude) < 1e-5f);
    CHECK(std::fabs(response(ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOWPASS_FIRST_ORDER, 0) - amplitude) < 1e-5f);
    CHECK(std::fabs(response(ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOWPASS_FIRST_ORDER, 1)) < 1e-5f);
    CHECK(std::fabs(response(ORBIS_NGS2_CUSTOM_FILTER_TYPE_HIGHPASS_FIRST_ORDER, 0)) < 1e-5f);
    CHECK(std::fabs(response(ORBIS_NGS2_CUSTOM_FILTER_TYPE_HIGHPASS_FIRST_ORDER, 1) - amplitude) < 1e-5f);
    DestroyGraph(g);
    printf("[+] custom sampler direct and frequency filters, state and unsupported type handling\n");
}

void TestCustomSamplerPeakMeter() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 2;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->stateSize = sizeof(OrbisNgs2CustomSamplerVoiceState) + sizeof(OrbisNgs2CustomPeakMeterModuleState);
    opt->numBuffers = 1;
    opt->numModules = 2;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN;
    opt->modules[1].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_PEAK_METER;
    opt->modules[1].stateOffset = sizeof(OrbisNgs2CustomSamplerVoiceState);
    opt->modules[1].stateSize = sizeof(OrbisNgs2CustomPeakMeterModuleState);
    opt->modules[1].option = kLevels;
    *At<OrbisNgs2CustomPeakMeterModuleOption>(kLevels) = {sizeof(OrbisNgs2CustomPeakMeterModuleOption), 2, 0};
    opt->maxChannelWorks = 4;
    opt->maxWaveformBlocks = 4;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle rack = OutHandle();
    const OrbisNgs2Handle voice = VoiceOf(rack, 0);
    const OrbisNgs2Handle other_voice = VoiceOf(rack, 1);
    const int16_t samples[3][2] = {{8192, 16384}, {24576, 4096}, {4096, 8192}};
    for (uint32_t grain = 0; grain < 3; ++grain) {
        for (uint32_t f = 0; f < kGrain; ++f)
            memcpy(At<uint8_t>(kWave + (grain * kGrain + f) * 4), samples[grain], sizeof(samples[grain]));
    }
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, 3 * kGrain * 4, 3 * kGrain);
    auto play = [&](uint32_t mode) {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        OrbisNgs2CustomVoiceGainParam gain{};
        for (float &level : gain.levels) level = 0.5f;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain);
        OrbisNgs2CustomVoicePeakMeterParam meter{};
        meter.enableFlag = mode;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_PEAK_METER | 1, meter);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    };
    auto check = [&](uint32_t grain, float left, float right) {
        const float *out = Render(g);
        for (uint32_t f = 0; f < kGrain; ++f) {
            CHECK(out[f * 2] == (float)samples[grain][0] / 65536.0f);
            CHECK(out[f * 2 + 1] == (float)samples[grain][1] / 65536.0f);
        }
        CHECK(Call(shim_sceNgs2VoiceGetState, voice, kState, opt->stateSize) == 0);
        const auto *state = At<OrbisNgs2CustomPeakMeterModuleState>(
            kState + sizeof(OrbisNgs2CustomSamplerVoiceState));
        CHECK(std::fabs(state->channelPeak[0] - left) < 1e-6f);
        CHECK(std::fabs(state->channelPeak[1] - right) < 1e-6f);
        CHECK(std::fabs(state->peak - std::max(left, right)) < 1e-6f);
        for (uint32_t c = 2; c < 8; ++c) CHECK(state->channelPeak[c] == 0.0f);
    };
    play(1);
    check(0, 0.125f, 0.25f);
    CHECK(Call(shim_sceNgs2VoiceGetState, other_voice, kState, opt->stateSize) == 0);
    CHECK(At<OrbisNgs2CustomPeakMeterModuleState>(
              kState + sizeof(OrbisNgs2CustomSamplerVoiceState))->peak == 0.0f);
    check(1, 0.375f, 0.25f);
    check(2, 0.375f, 0.125f);
    {
        Params p;
        OrbisNgs2CustomVoicePeakMeterParam meter{};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_PEAK_METER | 0x8001, meter).Send(voice) == 0);
        CHECK(At<OrbisNgs2CustomVoicePeakMeterParam>(kParams)->enableFlag == 1);
    }
    {
        Params p;
        OrbisNgs2CustomVoicePeakMeterParam meter{};
        meter.enableFlag = 3;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_PEAK_METER | 1, meter).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_PEAKMETER_FLAG);
    }
    {
        Params p;
        OrbisNgs2CustomVoicePeakMeterParam meter{};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_PEAK_METER | 0x8001, meter).Send(voice) == 0);
        CHECK(At<OrbisNgs2CustomVoicePeakMeterParam>(kParams)->enableFlag == 1);
    }
    {
        Params p;
        OrbisNgs2CustomVoiceGainParam gain{};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN | 1, gain).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID);
    }
    {
        Params p;
        OrbisNgs2CustomVoicePeakMeterParam meter{};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_PEAK_METER, meter).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID);
    }
    {
        Params p;
        struct ShortMeter { OrbisNgs2VoiceParamHeader header; } short_meter{};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_PEAK_METER | 1, short_meter).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE);
    }
    play(2);
    check(0, 0.125f, 0.25f);
    check(1, std::sqrt((0.125f * 0.125f + 0.375f * 0.375f) / 2),
          std::sqrt((0.25f * 0.25f + 0.0625f * 0.0625f) / 2));
    check(2, std::sqrt((0.375f * 0.375f + 0.0625f * 0.0625f) / 2),
          std::sqrt((0.0625f * 0.0625f + 0.125f * 0.125f) / 2));
    CHECK(Call(shim_sceNgs2VoiceGetState, voice, kState, opt->stateSize) == 0);
    const auto previous = *At<OrbisNgs2CustomPeakMeterModuleState>(
        kState + sizeof(OrbisNgs2CustomSamplerVoiceState));
    play(0);
    const float *disabled_out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(disabled_out[f * 2] == (float)samples[0][0] / 65536.0f);
        CHECK(disabled_out[f * 2 + 1] == (float)samples[0][1] / 65536.0f);
    }
    CHECK(Call(shim_sceNgs2VoiceGetState, voice, kState, opt->stateSize) == 0);
    const auto *disabled = At<OrbisNgs2CustomPeakMeterModuleState>(
        kState + sizeof(OrbisNgs2CustomSamplerVoiceState));
    CHECK(disabled->peak == 0.0f);
    for (uint32_t c = 0; c < 8; ++c) CHECK(disabled->channelPeak[c] == previous.channelPeak[c]);
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_KILL).Send(voice) == 0);
    }
    opt->numBuffers = 2;
    opt->modules[1].destBufferId = 1;
    SetBufferInfo(kRackBuf + 4 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle unsupported = VoiceOf(OutHandle(), 0);
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(unsupported) == 0);
    }
    const float *silent = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(silent[i] == 0.0f);
    DestroyGraph(g);
    printf("[+] custom sampler peak and RMS meter windows preserve audio\n");
}

void TestCustomSamplerGain() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->numModules = 2;
    opt->modules[0].moduleId = opt->modules[1].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN;
    opt->maxChannelWorks = 2;
    opt->maxWaveformBlocks = 2;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle voice = VoiceOf(OutHandle(), 0);
    const uint32_t samples = kGrain * 2 + kGrain / 2;
    WritePcm16(kWave, samples, 2);
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, samples * 4, samples);
    OrbisNgs2CustomVoiceGainParam gain{};
    for (float &level : gain.levels) level = 0.5f;
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain);
        gain.levels[1] = -1.0f;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN | 1, gain);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(f, 0) * 0.25f);
        CHECK(out[f * 2 + 1] == Pcm16(f, 1) * -0.5f);
    }
    {
        Params p;
        gain.levels[0] = gain.levels[1] = 1.0f;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain).Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        const float level = 0.5f + 0.5f * (float)f / kGrain;
        CHECK(out[f * 2] == Pcm16(f + kGrain, 0) * level * 0.5f);
        CHECK(out[f * 2 + 1] == Pcm16(f + kGrain, 1) * level * -1.0f);
    }
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN | 2, gain).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID);
    }
    {
        struct ShortGain { OrbisNgs2VoiceParamHeader header; float level; } short_gain{};
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, short_gain).Send(voice) ==
              ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == (f < kGrain / 2 ? Pcm16(f + kGrain * 2, 0) * 0.5f : 0.0f));
        CHECK(out[f * 2 + 1] == (f < kGrain / 2 ? -Pcm16(f + kGrain * 2, 1) : 0.0f));
    }

    opt->numBuffers = 2;
    opt->modules[1].sourceBufferId = 2;
    opt->modules[1].destBufferId = 1;
    SetBufferInfo(kRackBuf + 4 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle unsupported = VoiceOf(OutHandle(), 0);
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(unsupported) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain * 2; ++f) CHECK(out[f] == 0.0f);
    DestroyGraph(g);
    printf("[+] single-buffer custom sampler gains and ramps\n");
}

void TestCustomSamplerBuffers() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 2;
    opt->rackOption.maxMatrices = 2;
    opt->numBuffers = 3;
    opt->numModules = 4;
    for (uint32_t i = 0; i < opt->numModules; ++i)
        opt->modules[i].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN;
    opt->modules[0].destBufferId = 1;
    opt->modules[1].destBufferId = 1;
    opt->modules[3].destBufferId = 2;
    opt->ports[0].sourceBufferId = 1;
    opt->ports[1].sourceBufferId = 2;
    opt->maxChannelWorks = 1;
    opt->maxWaveformBlocks = 4;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle voice = VoiceOf(OutHandle(), 0);
    WritePcm16(kWave, kGrain * 3, 1);
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, kGrain * 3 * 2, kGrain * 3);
    const float levels[] = {1.0f, 0.0f, 0.0f, 1.0f};
    memcpy(At<float>(kLevels), levels, sizeof(levels));
    OrbisNgs2CustomVoiceGainParam gain{};
    for (float &level : gain.levels) level = 0.5f;
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 1, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain);
        gain.levels[0] = 0.25f;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN | 2, gain);
        for (uint32_t i = 0; i < 2; ++i) {
            OrbisNgs2VoiceMatrixLevelsParam matrix{};
            matrix.matrixId = i;
            matrix.numLevels = 2;
            matrix.aLevel = kLevels + i * 2 * sizeof(float);
            p.Add(ORBIS_NGS2_VOICE_PARAM_MATRIX_LEVELS, matrix);
            OrbisNgs2VoicePortMatrixParam port{};
            port.port = i;
            port.matrixId = i;
            p.Add(ORBIS_NGS2_VOICE_PARAM_PORT_MATRIX, port);
            Patch(p, i, g.mastering);
        }
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(f, 0));
        CHECK(out[f * 2 + 1] == 0.0f);
    }
    {
        Params p;
        gain.levels[0] = 0.25f;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN | 1, gain);
        gain.levels[0] = 0.5f;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN | 3, gain).Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == Pcm16(f + kGrain, 0) * 0.25f);
        CHECK(out[f * 2 + 1] == Pcm16(f + kGrain, 0) * 0.125f);
    }
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN | 2, gain).Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        const float ramp = 0.25f + 0.25f * (float)f / kGrain;
        CHECK(out[f * 2] == Pcm16(f + 2 * kGrain, 0) * 0.25f);
        CHECK(out[f * 2 + 1] == Pcm16(f + 2 * kGrain, 0) * ramp * 0.5f);
    }
    DestroyGraph(g);
    printf("[+] custom sampler buffer routing, module order and ramps\n");
}

void TestCustomSamplerBufferChain() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 3;
    opt->numModules = 2;
    opt->modules[0].moduleId = opt->modules[1].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN;
    opt->modules[0].destBufferId = 1;
    opt->modules[1].sourceBufferId = 1;
    opt->modules[1].destBufferId = 2;
    opt->ports[0].sourceBufferId = 2;
    opt->maxChannelWorks = 2;
    opt->maxWaveformBlocks = 4;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle voice = VoiceOf(OutHandle(), 0);
    WritePcm16(kWave, kGrain * 2, 2);
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, kGrain * 2 * 4, kGrain * 2);
    OrbisNgs2CustomVoiceGainParam gain{};
    for (float &level : gain.levels) level = 0.5f;
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam setup{};
        setup.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, setup);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN | 1, gain);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    const float *out = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(out[i] == 0.0f);
    {
        Params p;
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain).Send(voice) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        for (uint32_t c = 0; c < 2; ++c)
            CHECK(out[f * 2 + c] == Pcm16(f + kGrain, c) * 0.25f);
    DestroyGraph(g);
    printf("[+] custom sampler gain chains clear unwritten input buffers\n");
}

void TestCustomSamplerVoices() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 3;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 2;
    opt->numModules = 1;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN;
    opt->modules[0].destBufferId = 1;
    opt->ports[0].sourceBufferId = 1;
    opt->maxChannelWorks = 6;
    opt->maxWaveformBlocks = 2;
    opt->maxAtrac9Decoders = 3;
    opt->maxAtrac9ChannelWorks = 6;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle rack = OutHandle();
    const OrbisNgs2Handle voices[] = {VoiceOf(rack, 0), VoiceOf(rack, 1)};
    WritePcm16(kWave, kGrain * 3, 2);
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, kGrain * 3 * 4, kGrain * 3);
    auto setup = [&](OrbisNgs2Handle voice, uint32_t type, uint32_t channels, uint32_t config, float level) {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam format{};
        format.format = {type, channels, 48000, config, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, format);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        OrbisNgs2CustomVoiceGainParam gain{};
        for (float &value : gain.levels) value = level;
        p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN, gain);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    };
    setup(voices[0], ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 0, 0.5f);
    setup(voices[1], ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 0, 0.25f);
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        for (uint32_t c = 0; c < 2; ++c)
            CHECK(out[f * 2 + c] == Pcm16(f, c) * 0.5f + Pcm16(f, c) * 0.25f);
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_STOP_IMM).Send(voices[0]) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f)
        for (uint32_t c = 0; c < 2; ++c)
            CHECK(out[f * 2 + c] == Pcm16(f + kGrain, c) * 0.25f);
    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam invalid{};
        invalid.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 3, 48000, 0, 0, 0};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, invalid).Send(voices[1]) == 0);
    }
    out = Render(g);
    for (uint32_t f = 0; f < kGrain * 2; ++f) CHECK(out[f] == 0.0f);

    std::vector<float> reference;
    BuildAtrac9(At<uint8_t>(kWave), 2, &reference);
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, 2 * kAt9SuperframeBytes, 1024);
    setup(voices[0], ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, kAt9Config, 0.5f);
    setup(voices[1], ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, kAt9Config, 0.25f);
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == reference[f] * 0.5f + reference[f] * 0.25f);
        CHECK(out[f * 2 + 1] == 0.0f);
    }

    WritePcm16(kWave, kGrain * 3, 2);
    for (uint32_t i = 0; i < 3; ++i)
        At<OrbisNgs2WaveformBlock>(kBlocks)[i] = Block(i * kGrain * 4, kGrain * 4, kGrain);
    for (OrbisNgs2Handle voice : voices) {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam format{};
        format.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 2, 48000, 0, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, format);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 3;
        blocks.aBlock = kBlocks;
        CHECK(Event(p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks),
                    ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    }
    for (uint32_t grain = 0; grain < 3; ++grain) {
        out = Render(g);
        for (uint32_t f = 0; f < kGrain; ++f)
            for (uint32_t c = 0; c < 2; ++c) {
                const float sample = grain < 2 ? Pcm16(grain * kGrain + f, c) : 0.0f;
                CHECK(out[f * 2 + c] == sample * 0.5f + sample * 0.25f);
            }
    }
    DestroyGraph(g);
    printf("[+] custom sampler voice isolation and reserved PCM/ATRAC9 resources\n");
}

void TestCustomSamplerAtrac9Pool() {
    Graph g = CreateGraph(1);
    auto *opt = At<OrbisNgs2CustomSamplerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 2;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->maxChannelWorks = 2;
    opt->maxWaveformBlocks = 2;
    opt->maxAtrac9Decoders = 1;
    opt->maxAtrac9ChannelWorks = 1;
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x2000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER,
               kOption, kInfo, kOut) == 0);
    const OrbisNgs2Handle rack = OutHandle();
    const OrbisNgs2Handle voices[] = {VoiceOf(rack, 0), VoiceOf(rack, 1)};
    std::vector<float> reference;
    BuildAtrac9(At<uint8_t>(kWave), 2, &reference);
    *At<OrbisNgs2WaveformBlock>(kBlocks) = Block(0, 2 * kAt9SuperframeBytes, 1024);

    auto setup = [&](OrbisNgs2Handle voice) {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam format{};
        format.format = {ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, 48000, kAt9Config, 0, 0};
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, format);
        OrbisNgs2SamplerVoiceWaveformBlocksParam blocks{};
        blocks.data = kWave;
        blocks.flags = ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE;
        blocks.numBlocks = 1;
        blocks.aBlock = kBlocks;
        p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS, blocks);
        Patch(p, 0, g.mastering);
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(voice) == 0);
    };

    setup(voices[0]);
    setup(voices[1]);
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == reference[f]);
        CHECK(out[f * 2 + 1] == 0.0f);
    }

    {
        Params p;
        OrbisNgs2SamplerVoiceSetupParam format{};
        format.format = {ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 1, 48000, 0, 0, 0};
        CHECK(p.Add(ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP, format).Send(voices[0]) == 0);
    }
    setup(voices[1]);
    out = Render(g);
    for (uint32_t f = 0; f < kGrain; ++f) {
        CHECK(out[f * 2] == reference[f]);
        CHECK(out[f * 2 + 1] == 0.0f);
    }

    DestroyGraph(g);
    printf("[+] custom sampler ATRAC9 pool exhaustion and reuse\n");
}

void TestAtrac9() {
    std::vector<float> ref;
    BuildAtrac9(At<uint8_t>(kWave), 2, &ref);
    CHECK(ref.size() == 1024);
    Graph g = CreateGraph();
    const OrbisNgs2Handle v = g.voices[0];
    // A stream: one block per superframe, queued separately, then the end of data.
    {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, 48000, kAt9Config);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kAt9SuperframeBytes, 0)});
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    }
    {
        Params p;
        Blocks(p, kWave + kAt9SuperframeBytes, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kAt9SuperframeBytes, 0)});
        Blocks(p, kWave, 0, {}, 1);
        CHECK(p.Send(v) == 0);
    }
    for (uint32_t r = 0; r < 4; ++r) {
        const float *out = Render(g);
        for (uint32_t f = 0; f < kGrain; ++f) {
            CHECK(out[f * 2] == ref[r * kGrain + f]);
            CHECK(out[f * 2 + 1] == 0.0f);
        }
        if (r < 3) CHECK(Flags(v) == kPlaying);
    }
    OrbisNgs2SamplerVoiceState s = State(v);
    CHECK(s.stateFlags == 0 && s.numDecodedSamples == 1024 && s.numDecodedBytes == 2 * kAt9SuperframeBytes);
    printf("[+] ATRAC9 stream: two queued blocks decode to libatrac9's samples, then the voice ends\n");

    // One block of both superframes, skipping into the first frame and stopping in the fourth.
    {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, 48000, kAt9Config);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, 2 * kAt9SuperframeBytes, 500, 300)});
        Blocks(p, kWave, 0, {}, 1);
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    }
    for (uint32_t r = 0; r < 2; ++r) {
        const float *out = Render(g);
        for (uint32_t f = 0; f < kGrain; ++f) {
            const uint32_t i = r * kGrain + f;
            CHECK(out[f * 2] == (i < 500 ? ref[300 + i] : 0.0f));
        }
    }
    s = State(v);
    CHECK(s.stateFlags == 0 && s.numDecodedSamples == 500);
    printf("[+] ATRAC9 block with skipped samples and a sample count\n");

    // A block that ends inside a superframe, then the next superframe in its own block: the
    // decoder starts that block on a superframe (else libatrac9 rejects all its frames). The
    // decoder's overlap carries on from frame 1, so only timing and sound are checked here.
    {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, 48000, kAt9Config);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE,
               {Block(0, kAt9SuperframeBytes, 200), Block(kAt9SuperframeBytes, kAt9SuperframeBytes, 0)});
        Blocks(p, kWave, 0, {}, 1);
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    }
    float peak = 0.0f;
    for (uint32_t r = 0; r < 3; ++r) {
        const float *out = Render(g);
        for (uint32_t f = 0; f < kGrain; ++f) {
            const uint32_t i = r * kGrain + f;
            if (i < 200) CHECK(out[f * 2] == ref[i]);
            else if (i < 712) peak = std::max(peak, std::fabs(out[f * 2]));
            else CHECK(out[f * 2] == 0.0f);
        }
    }
    CHECK(peak > 0.01f);
    s = State(v);
    // Block A's decoding stops after its first frame; block B is decoded whole.
    CHECK(s.stateFlags == 0 && s.numDecodedSamples == 712);
    CHECK(s.numDecodedBytes > kAt9SuperframeBytes && s.numDecodedBytes < kAt9SuperframeBytes + kAt9FrameBytes);
    printf("[+] ATRAC9 block cut inside a superframe; the next block decodes from its superframe\n");

    // A config libatrac9 cannot take leaves the voice silent: its blocks are dropped and it ends.
    {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, 48000, 0x12345678);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, kAt9SuperframeBytes, 0)});
        Blocks(p, kWave, 0, {}, 1);
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    }
    const float *out = Render(g);
    for (uint32_t f = 0; f < kGrain * 2; ++f) CHECK(out[f] == 0.0f);
    CHECK(Flags(v) == 0);
    printf("[+] a rejected ATRAC9 config makes a silent voice that still ends\n");
    DestroyGraph(g);
}

// The cost of a render with Gravity Rush's 256 sampler voices, 96 of them playing looped blocks:
// 64 PCM24 stereo, 32 ATRAC9. Printed, not checked (machine dependent).
void TestRenderCost() {
    std::vector<float> ref;
    BuildAtrac9(At<uint8_t>(kWave), 2, &ref);
    constexpr uint64_t kPcm = kWave + 2 * kAt9SuperframeBytes;
    WritePcm24(kPcm, 4800, 2);
    Graph g = CreateGraph(256);
    for (uint32_t i = 0; i < 96; ++i) {
        CHECK(Call(shim_sceNgs2RackGetVoiceHandle, g.racks[2], i, kOut) == 0);
        const OrbisNgs2Handle v = OutHandle();
        Params p;
        if (i < 64) {
            Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I24L, 2, 44100 + i * 10);
            Blocks(p, kPcm, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, 4800 * 6, 4800, 0, 0xFFFFFFFFu)});
        } else {
            Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9, 1, 48000, kAt9Config);
            Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, {Block(0, 2 * kAt9SuperframeBytes, 0, 0, 0xFFFFFFFFu)});
        }
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(v) == 0);
    }
    constexpr int kRenders = 400;
    timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int r = 0; r < kRenders; ++r) Render(g);
    clock_gettime(CLOCK_MONOTONIC, &b);
    const double us = ((double)(b.tv_sec - a.tv_sec) * 1e6 + (double)(b.tv_nsec - a.tv_nsec) / 1e3) / kRenders;
    printf("[+] render cost: %.1f us per 256-sample render (5333 us of audio), 96 voices playing\n", us);
    DestroyGraph(g);
}

#include "vag_delay_fx.h"

} // namespace

int main() {
    g_ctx.mem_size = kMemSize;
    g_ctx.mem_base = (uint8_t *)calloc(1, kMemSize);
    CHECK(g_ctx.mem_base);

    TestCreateEntryPoints();
    TestGuestAllocatorCallback();
    TestHighPortRouting();
    TestCustomSubmixer();
    TestCustomSubmixerChannelExpansion();
    TestCustomSubmixerBufferRouting();
    TestCustomSubmixerDirectFilter();
    TestCustomSubmixerGain();
    TestPcm16StateAndTiming();
    TestPcm24MatrixSkipRepeat();
    TestEightChannelRouting();
    TestPitch();
    TestPauseStopKill();
    TestRenderBuffers();
    TestWaveformFrameInfo();
    TestCustomSampler();
    TestCustomSamplerFx2();
    TestCustomSubmixerReverb();
    TestCustomSubmixerFx2();
    TestCustomSamplerEnvelope();
    TestCustomSamplerDistortion();
    TestCustomSamplerDirectFilter();
    TestCustomSamplerPeakMeter();
    TestCustomSamplerGain();
    TestCustomSamplerBuffers();
    TestCustomSamplerBufferChain();
    TestCustomSamplerVoices();
    TestCustomSamplerAtrac9Pool();
    TestAtrac9();
    TestVagDecoder();
    TestVagVoices();
    TestNoClicks();
    TestDelay();
    TestReverbRack();
    TestUserFx();
    TestRenderCost();

    CHECK(g_fixture_racks.empty());
    printf("[ngs2-test] all passed\n");
    free(g_ctx.mem_base);
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later

// libSceNgs2 HLE: systems, racks and voices, mixed by sceNgs2SystemRender into the render
// buffers the guest passes (float 0x18 or int16 0x12).
//
// Switches (environment):
//   PS4_NGS2_VAG=0      VAG / HE-VAG waveforms are silent, as before they were decoded
//   PS4_NGS2_DELAY=0    racks with a delay module are not modelled: what is sent to them is dropped
//   PS4_NGS2_USERFX=1   run the titles' own effects on submixers (param 0x20000004) and keep a
//                       submixer's second input apart, as their side chain; off by default
//   PS4_NGS2_REVERB=1   reverb racks (0x2001) use the custom submixers' reverb model, which only
//                       approximates the console's; off by default: what is sent to them is dropped
//   PS4_NGS2_TRACE=1    log sampler voices
//
// Sampler voices (rack 0x1000) decode PCM16 (0x12), PCM24 (0x14), VAG (0x1C) or ATRAC9 (0x40,
// libatrac9) waveform blocks into a small FIFO, resample it linearly to the system rate and send it through
// their patched ports (volume, matrix) to submixer (0x2000) or mastering (0x3000) voices.
// Submixer voices sum their inputs and send them on. Custom samplers support multiple voices with
// partitioned resources, up to eight buffers, and gain modules with bounded routing, distortion,
// in-place peak meters, a subset of filters, and guest FX2 callbacks. Custom submixers support
// multiple inputs and buffers, gains, filters, guest FX2 callbacks and a preallocated reverb model,
// with input channel counts no larger than their output channel counts.
// Mastering voices apply their gain and limiter and write the render buffer of their output param.
// Standalone reverb racks (0x2001) are not modelled: what is sent to them is dropped. Custom FX2
// and reverb behavior is based provisionally on a public PS5 implementation, not verified as
// equivalent to PS4. Params without a model here are logged once per id.
//
// Sampler voice semantics follow a game sound library (SNDX): every waveform blocks param queues
// after the pending blocks; a list without the queue flag and without blocks ends the voice's
// data. A voice whose queue runs dry keeps playing with the empty flag (0x20) until more blocks
// come, or, once its data was ended, finishes (all flags cleared). Stop, stop-immediately and kill
// end a voice at once. The state reports decoded samples (input samples played) and decoded bytes
// (data bytes decoded), which the game uses to pace its streams.
//
// The render path does not allocate: FIFOs, mixer inputs and ATRAC9 decoders are allocated when a
// rack is created or a voice is set up.

#include "ps4_ngs2.h"
#include "ps4_vag.h"
#include "../../core/recomp_runtime.h"
#include "../../core/recomp_context.h"
#include "../../core/ps4_atrac9_lock.h"

#include "libatrac9.h"
// Atrac9Handle: a voice resets its decoder in place, without reallocating it.
#include "structures.h"
extern "C" {
#include "tables.h"
}

#include <algorithm>
#include <cstdarg>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// Guest layouts.
static_assert(sizeof(OrbisNgs2VoiceParamHeader) == 8);
static_assert(sizeof(OrbisNgs2WaveformFormat) == 24);
static_assert(sizeof(OrbisNgs2WaveformBlock) == 32);
static_assert(sizeof(OrbisNgs2RenderBufferInfo) == 24);
static_assert(sizeof(OrbisNgs2VoiceMatrixLevelsParam) == 24);
static_assert(sizeof(OrbisNgs2VoicePortVolumeParam) == 16);
static_assert(sizeof(OrbisNgs2VoicePortMatrixParam) == 16);
static_assert(sizeof(OrbisNgs2VoicePatchParam) == 24);
static_assert(sizeof(OrbisNgs2VoiceEventParam) == 12);
static_assert(sizeof(OrbisNgs2SamplerVoiceSetupParam) == 40);
static_assert(sizeof(OrbisNgs2SamplerVoiceWaveformBlocksParam) == 32);
static_assert(sizeof(OrbisNgs2SamplerVoicePitchParam) == 16);
static_assert(sizeof(OrbisNgs2SamplerVoiceState) == 48);
static_assert(sizeof(OrbisNgs2CustomSubmixerRackOption) == 0x4d8);
static_assert(sizeof(OrbisNgs2CustomSamplerRackOption) == 0x4e8);
static_assert(sizeof(OrbisNgs2CustomSamplerVoiceState) == 48);
static_assert(sizeof(OrbisNgs2CustomSubmixerVoiceSetupParam) == 24);
static_assert(sizeof(OrbisNgs2CustomVoiceGainParam) == 40);
static_assert(sizeof(OrbisNgs2CustomFx2ModuleOption) == 72);
static_assert(sizeof(OrbisNgs2CustomFx2SetupContext) == 72);
static_assert(sizeof(OrbisNgs2CustomFx2ProcessContext) == 104);
static_assert(sizeof(OrbisNgs2CustomReverbModuleOption) == 12);
static_assert(sizeof(OrbisNgs2CustomReverbParam) == 88);
static_assert(sizeof(OrbisNgs2CustomVoiceReverbParam) == 96);
static_assert(sizeof(OrbisNgs2CustomVoiceFx2Param) == 24);
static_assert(sizeof(OrbisNgs2CustomVoiceDelayParam) == 136);
static_assert(sizeof(OrbisNgs2SubmixerVoiceUserFxParam) == 40);
static_assert(sizeof(OrbisNgs2UserFxProcessContext) == 48);
static_assert(sizeof(OrbisNgs2EnvelopePoint) == 12);
static_assert(sizeof(OrbisNgs2CustomVoiceEnvelopeParam) == 24);
static_assert(sizeof(OrbisNgs2CustomEnvelopeModuleState) == 8);
static_assert(sizeof(OrbisNgs2CustomVoiceDistortionParam) == 40);
static_assert(sizeof(OrbisNgs2CustomVoiceFilterParam) == 40);
static_assert(sizeof(OrbisNgs2CustomPeakMeterModuleOption) == 12);
static_assert(sizeof(OrbisNgs2CustomVoicePeakMeterParam) == 16);
static_assert(sizeof(OrbisNgs2CustomPeakMeterModuleState) == 40);

constexpr uint32_t MinGrainSamples = 64;
constexpr uint32_t MaxGrainSamples = 1024;

constexpr uint32_t StateInUse = ORBIS_NGS2_VOICE_STATE_FLAG_INUSE;
constexpr uint32_t StatePlaying = ORBIS_NGS2_VOICE_STATE_FLAG_PLAYING;
constexpr uint32_t StatePaused = ORBIS_NGS2_VOICE_STATE_FLAG_PAUSED;
constexpr uint32_t StateEmpty = ORBIS_NGS2_VOICE_STATE_FLAG_EMPTY;

constexpr uint32_t MaxChannels = 8;   // PS4 order: L R C LFE SL SR BL BR
constexpr uint32_t LfeChannel = 3;
constexpr uint32_t MaxPorts = 16;
constexpr uint32_t MaxMatrices = 4;
constexpr uint32_t MaxMatrixLevels = MaxChannels * MaxChannels;
constexpr uint32_t MaxQueuedBlocks = 32;
constexpr uint32_t DecodeChunk = 256;             // samples per decode step: one ATRAC9 frame at most
constexpr uint32_t FifoFrames = 9 * DecodeChunk;  // eight grains of lookahead plus room for one decode step
constexpr uint32_t MaxParams = 64;                // params followed per sceNgs2VoiceControl call
constexpr uint32_t MaxCustomModules = 24;
constexpr uint32_t MaxCustomBuffers = 8;
constexpr uint32_t MaxEnvelopePoints = 32;
constexpr uint32_t MaxMixerPasses = 16;           // depth of submixer chains
constexpr uint64_t PerfWindowUs = 5000000;        // a perf line every 5 s of renders

// Prints at most `limit` lines from one call site.
#define NGS2_WARN(limit, ...)                                                                      \
    do {                                                                                           \
        static unsigned warned_;                                                                   \
        if (warned_ < (limit)) {                                                                   \
            ++warned_;                                                                             \
            fprintf(stderr, "[ngs2] " __VA_ARGS__);                                                \
        }                                                                                          \
    } while (0)

enum class RackKind {
    Sampler,
    Submixer,
    Reverb,
    Mastering,
    Unknown,
};

enum class Decoder {
    None,
    Pcm16,
    Pcm24,
    Atrac9,
    Vag,
};

struct Rack;
struct Voice;

struct ContextBuffer {
    uint64_t addr = 0;
    uint64_t size = 0;
    uint32_t error = ORBIS_NGS2_ERROR_FAIL;
    OrbisNgs2ContextBufferInfo info{};
    uint64_t free_handler = 0;
    bool vm_owned = false;
};

struct Port {
    Voice* dest = nullptr;
    uint32_t dest_input = 0;
    float volume = 1.0f;
    int32_t matrix = -1;
};

struct QueuedBlock {
    uint64_t data = 0; // guest address the block's dataOffset counts from
    OrbisNgs2WaveformBlock block{};
};

struct Sampler {
    Decoder decoder = Decoder::None;
    uint32_t sample_rate = 0; // 0: the system's
    float pitch = 1.0f;
    QueuedBlock queue[MaxQueuedBlocks];
    uint32_t head = 0;
    uint32_t count = 0;
    bool ended = false; // no more blocks will come: finish when the queue is played
    // The pass through queue[head] being decoded (a block plays 1 + numRepeats passes).
    bool pass_open = false;
    uint32_t byte = 0;         // decoder position in the block's data
    uint32_t skip_left = 0;    // samples still to drop at the start of the pass
    uint32_t pass_samples = 0; // samples the pass put in the FIFO
    uint32_t repeats_done = 0;
    // ATRAC9 decoder and its place in the current superframe.
    Atrac9Handle* at9 = nullptr;
    Atrac9CodecInfo at9_info{};
    uint32_t at9_frames = 0;
    uint32_t at9_left = 0;
    uint32_t atrac9_channel_works = 0;
    float vag_history[MaxChannels][4] = {}; // runs on through a waveform's blocks and repeats
    // Decoded samples (MaxChannels floats each); the resampler sits between the first two.
    float* fifo = nullptr;
    uint32_t fifo_read = 0;
    uint32_t fifo_count = 0;
    double phase = 0.0;
    uint64_t decoded_samples = 0; // input samples played since setup
    uint64_t decoded_bytes = 0;   // data bytes decoded since setup
    float peak = 0.0f;            // of the last render
    bool trace_active = false;
    float trace_source_peak = 0.0f;
    float trace_send_peak = 0.0f;
    float trace_module_peaks[MaxCustomModules] = {};
};

struct CustomGain {
    float target[MaxChannels] = {1, 1, 1, 1, 1, 1, 1, 1};
    float current[MaxChannels] = {};
    bool first = true;
    bool configured = false;
};

struct CustomPeakMeter {
    float* history = nullptr;
    OrbisNgs2CustomPeakMeterModuleState state{};
    uint32_t mode = 0;
    uint32_t cursor = 0;
    uint32_t count = 0;
    bool reset = true;
};

struct CustomFilter {
    float params[5] = {};
    float coefficients[5] = {};
    float history[MaxChannels][4] = {};
    uint32_t type = 0;
    uint32_t channel_mask = 0;
    bool reset = true;
    bool unsupported = false;
};

struct CustomDistortion {
    uint32_t flags = 0;
    float a = 0.0f;
    float b = 0.0f;
    float clip = 0.0f;
    float gate = 0.0f;
    float wet = 0.0f;
    float dry = 0.0f;
};

struct CustomEnvelope {
    OrbisNgs2EnvelopePoint points[MaxEnvelopePoints] = {};
    uint32_t forward = 0;
    uint32_t release = 0;
    uint32_t index = 0;
    uint32_t elapsed = 0;
    float start = 1.0f;
    float height = 1.0f;
    bool first = true;
    bool releasing = false;
};

struct ReverbComb {
    std::vector<float> buffer;
    uint32_t cursor = 0;
    uint32_t active_length = 0;
    float feedback = 0.0f;
    float lowpass = 0.0f;
    float lowpass_in = 0.0f;
};

struct ReverbAllpass {
    std::vector<float> buffer;
    uint32_t cursor = 0;
};

constexpr uint32_t ReverbCombCount = 8;

struct CustomReverb {
    OrbisNgs2CustomReverbParam params{};
    std::vector<float> ring;
    uint32_t ring_cursor = 0;
    std::array<std::array<ReverbComb, ReverbCombCount>, MaxChannels> combs;
    std::array<std::array<ReverbAllpass, 4>, MaxChannels> allpasses;
    float wet = 0.0f;
    float dry = 1.0f;
    bool active = false;
    bool reset = true;
};

// A delay line with up to 8 taps. Levels move to new values across a render; tap times at once.
struct CustomDelay {
    OrbisNgs2CustomVoiceDelayParam params{};
    uint32_t num_taps = 0;
    uint32_t tap_frames[ORBIS_NGS2_CUSTOM_DELAY_MAX_TAPS] = {};
    float tap_level[ORBIS_NGS2_CUSTOM_DELAY_MAX_TAPS] = {};
    float input[MaxChannels] = {};
    float feedback = 0.0f;
    float lowpass = 1.0f; // one pole: 1 leaves the delayed signal as it is
    float dry = 0.0f, wet = 0.0f;           // targets
    float dry_now = 0.0f, wet_now = 0.0f;   // at the end of the last render
    uint32_t mask = 0;
    std::vector<float> line; // `length` frames of MaxChannels
    uint32_t length = 0;
    uint32_t cursor = 0;
    float lowpass_state[MaxChannels] = {};
    bool active = false;
    bool first = true;
};

struct Fx2ModuleModel {
    uint64_t setup_handler = 0;
    uint64_t cleanup_handler = 0;
    uint64_t control_handler = 0;
    uint64_t process_handler = 0;
    uint64_t common_size = 0;
    uint64_t param_size = 0;
    uint64_t work_size = 0;
    uint64_t user_data = 0;
    uint32_t state_size = 0;
};

struct Fx2VoiceRuntime {
    uint64_t param_addr = 0;
    uint64_t work_addr = 0;
    uint64_t state_addr = 0;
    uint64_t setup_context_addr = 0;
    uint64_t control_context_addr = 0;
    uint32_t flags = 1;
    bool active = false;
    bool configured = false;
    bool setup_complete = false;
};

struct Fx2ModuleRuntime {
    Fx2ModuleModel model;
    uint64_t common_addr = 0;
    uint64_t initial_param_addr = 0;
    std::vector<Fx2VoiceRuntime> voices;
};

struct Voice {
    OrbisNgs2Handle handle = 0;
    Rack* rack = nullptr;
    uint32_t voice_index = 0;
    uint32_t state = 0;
    uint32_t channels = 2;
    uint32_t input_channels = 2;
    bool custom_mixer_ready = false;
    CustomGain* custom_gains = nullptr;
    CustomPeakMeter* custom_meters = nullptr;
    CustomFilter* custom_filters = nullptr;
    CustomDistortion* custom_distortions = nullptr;
    CustomEnvelope* custom_envelopes = nullptr;
    CustomReverb* custom_reverbs = nullptr;
    CustomDelay* custom_delays = nullptr;
    // The title's own effect on a submixer (PS4_NGS2_USERFX).
    uint64_t user_fx = 0;
    uint64_t user_fx_data[3] = {};
    uint32_t user_fx_idle = 0; // renders in a row with nothing in and nothing out
    bool envelope_finished = false;
    float* custom_sampler_samples = nullptr;
    Port ports[MaxPorts];
    uint32_t matrix_levels[MaxMatrices] = {};
    float matrix[MaxMatrices][MaxMatrixLevels] = {};
    // Mixer voices: this render's inputs, MaxChannels planes of MaxGrainSamples.
    float* input = nullptr;
    int pending = 0; // submixers feeding this one that have not sent yet, this render
    Sampler sampler;
    // Mastering voices.
    uint32_t output = 0;
    float fbw_level = 1.0f;
    float lfe_level = 1.0f;
    bool limiter = false;
    float limiter_threshold = 1.0f;
    float limiter_gain = 1.0f;
};

struct Rack {
    OrbisNgs2Handle handle = 0;
    OrbisNgs2Handle system_handle = 0;
    uint32_t rack_id = 0;
    RackKind kind = RackKind::Unknown;
    uint32_t max_channels = MaxChannels;
    uint32_t max_blocks = MaxQueuedBlocks;
    uint32_t sample_rate = 0;
    uint32_t max_atrac9_decoders = UINT32_MAX;
    uint32_t max_atrac9_channel_works = UINT32_MAX;
    uint32_t active_atrac9_decoders = 0;
    uint32_t active_atrac9_channel_works = 0;
    uint32_t num_custom_gains = 0;
    uint32_t num_custom_buffers = 1;
    uint32_t max_custom_inputs = 1;
    uint8_t gain_source[MaxCustomModules] = {};
    uint8_t gain_dest[MaxCustomModules] = {};
    uint8_t module_id[MaxCustomModules] = {};
    uint16_t meter_blocks[MaxCustomModules] = {};
    uint32_t meter_state_offset[MaxCustomModules] = {};
    uint32_t envelope_state_offset[MaxCustomModules] = {};
    uint8_t envelope_max_points[MaxCustomModules] = {};
    uint32_t meter_history_per_voice = 0;
    bool has_custom_filters = false;
    bool has_custom_distortions = false;
    bool has_custom_envelopes = false;
    uint8_t port_buffer[MaxPorts] = {};
    OrbisNgs2RackOption option{};
    uint64_t buffer_addr = 0;
    uint64_t buffer_size = 0;
    ContextBuffer context_buffer;
    uint64_t user_data = 0;
    std::vector<Voice> voices;
    std::vector<float> storage; // sampler FIFOs or mixer inputs of the voices
    std::vector<CustomGain> gains;
    std::vector<CustomPeakMeter> meters;
    std::vector<CustomFilter> filters;
    std::vector<CustomDistortion> distortions;
    std::vector<CustomEnvelope> envelopes;
    std::vector<CustomReverb> reverbs;
    std::vector<CustomDelay> delays;
    std::array<Fx2ModuleRuntime, MaxCustomModules> fx2_modules;
    std::vector<float> meter_history;
    bool initializing = false;
    bool destroying = false;
};

struct System {
    OrbisNgs2Handle handle = 0;
    OrbisNgs2SystemOption option{};
    uint64_t buffer_addr = 0;
    uint64_t buffer_size = 0;
    ContextBuffer context_buffer;
    uint64_t user_data = 0;
    uint32_t uid = 0;
    uint32_t pending_rack_creates = 0;
    bool rendering = false;
    int64_t render_count = 0;
    bool render_logged = false;
    std::vector<Rack*> racks;
};

// Render counters: totals (ps4_ngs2_perf_totals) and the current perf line window.
struct Perf {
    Ps4Ngs2Perf total{};
    uint64_t window_start_us = 0;
    uint64_t renders = 0;
    uint64_t render_us = 0;
    uint64_t render_max_us = 0;
    uint32_t playing_max = 0;
    uint64_t voice_underruns = 0;
    uint64_t atrac9_errors = 0;
    uint64_t dropped_blocks = 0;
    uint64_t user_fx_calls = 0;
    uint64_t user_fx_us = 0;
    uint64_t user_fx_errors = 0;
};

struct Registry {
    std::mutex mtx;
    Perf perf;
    OrbisNgs2Handle next_handle = 0x100;
    uint32_t next_uid = 1;
    std::unordered_map<OrbisNgs2Handle, System> systems;
    std::unordered_map<OrbisNgs2Handle, Rack> racks; // nodes: Rack and Voice pointers stay valid
    std::unordered_map<OrbisNgs2Handle, Voice*> voices;
    float scratch[DecodeChunk * MaxChannels]; // one decode step, interleaved
};

static Registry g_ngs2;

static bool SamplerTraceEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("PS4_NGS2_TRACE");
        return value && strcmp(value, "1") == 0;
    }();
    return enabled;
}

static bool EnvSwitch(const char* name, bool fallback) {
    const char* value = std::getenv(name);
    return value && *value ? strcmp(value, "0") != 0 : fallback;
}

// Read when a voice is set up or a rack created, not on the render path.
static bool VagEnabled() { return EnvSwitch("PS4_NGS2_VAG", true); }
static bool DelayEnabled() { return EnvSwitch("PS4_NGS2_DELAY", true); }
static bool UserFxEnabled() { return EnvSwitch("PS4_NGS2_USERFX", false); }
static bool ReverbEnabled() { return EnvSwitch("PS4_NGS2_REVERB", false); }

// Set while this thread runs a title's submixer effect, which it does with g_ngs2.mtx held: an
// effect that calls this library back gets an error instead of waiting for itself. A known limit of
// PS4_NGS2_USERFX: an effect that waits for a lock of the title's own, held by a thread that waits
// for g_ngs2.mtx in an NGS2 call, stops both threads.
static thread_local bool t_in_user_fx;

// At the start of every entry point that takes g_ngs2.mtx: a call from a title's effect is refused.
#define NGS2_REFUSE_IN_USER_FX(name)                                                                   \
    do {                                                                                               \
        if (t_in_user_fx) {                                                                            \
            NGS2_WARN(4, name " from a title's effect; refused\n");                                    \
            ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_FAIL;                                                \
            SHIM_RETURN();                                                                             \
        }                                                                                              \
    } while (0)

static uint64_t MonotonicUs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static inline bool ValidGrain(uint32_t grain) {
    return grain >= MinGrainSamples && grain <= MaxGrainSamples && (grain % MinGrainSamples) == 0;
}

static inline size_t SystemBufferSize(const OrbisNgs2SystemOption& option) {
    return sizeof(OrbisNgs2SystemInfo) + (32 * option.maxGrainSamples * sizeof(float));
}

static inline size_t RackBufferBaseSize(const OrbisNgs2RackOption& option) {
    return sizeof(OrbisNgs2RackInfo) + (option.maxVoices * sizeof(uint64_t) * 2);
}

static RackKind KindOfRack(uint32_t rack_id) {
    switch (rack_id) {
    case ORBIS_NGS2_RACK_ID_SAMPLER: return RackKind::Sampler;
    case ORBIS_NGS2_RACK_ID_SUBMIXER: return RackKind::Submixer;
    case ORBIS_NGS2_RACK_ID_REVERB: return RackKind::Reverb;
    case ORBIS_NGS2_RACK_ID_MASTERING: return RackKind::Mastering;
    default: return RackKind::Unknown;
    }
}

// Host pointer to [addr, addr + size) of guest memory, or null when it is not all there.
static uint8_t* GuestRange(const GuestContext* ctx, uint64_t addr, uint64_t size) {
    if (!addr || addr > ctx->mem_size || size > ctx->mem_size - addr) return nullptr;
    return ctx->mem_base + addr;
}

struct RackModel {
    RackKind kind;
    uint32_t max_channels;
    uint32_t max_blocks = MaxQueuedBlocks;
    uint32_t num_custom_gains = 0;
    uint32_t num_custom_buffers = 1;
    uint32_t max_custom_inputs = 1;
    uint32_t max_atrac9_decoders = UINT32_MAX;
    uint32_t max_atrac9_channel_works = UINT32_MAX;
    uint8_t gain_source[MaxCustomModules] = {};
    uint8_t gain_dest[MaxCustomModules] = {};
    uint8_t module_id[MaxCustomModules] = {};
    uint16_t meter_blocks[MaxCustomModules] = {};
    uint32_t meter_state_offset[MaxCustomModules] = {};
    uint32_t envelope_state_offset[MaxCustomModules] = {};
    uint8_t envelope_max_points[MaxCustomModules] = {};
    uint8_t reverb_size[MaxCustomModules] = {};
    Fx2ModuleModel fx2_modules[MaxCustomModules] = {};
    size_t fx2_storage_size = 0;
    uint32_t meter_history_per_voice = 0;
    bool has_custom_filters = false;
    bool has_custom_distortions = false;
    bool has_custom_envelopes = false;
    uint8_t port_buffer[MaxPorts] = {};
};

static bool AddAlignedBufferSize(size_t* total, uint64_t size) {
    constexpr size_t alignment = 16;
    if (size > SIZE_MAX - (alignment - 1)) return false;
    const size_t aligned = ((size_t)size + alignment - 1) & ~(alignment - 1);
    if (*total > SIZE_MAX - aligned) return false;
    *total += aligned;
    return true;
}

static size_t RackBufferSize(const OrbisNgs2RackOption& option, const RackModel& model) {
    size_t size = RackBufferBaseSize(option);
    size = (size + 15) & ~(size_t)15;
    const size_t alignment_slack = model.fx2_storage_size ? 15 : 0;
    if (size > SIZE_MAX - model.fx2_storage_size ||
        size + model.fx2_storage_size > SIZE_MAX - alignment_slack) return 0;
    return size + model.fx2_storage_size + alignment_slack;
}

static bool EmptyModuleOptionSupported(const GuestContext* ctx, uint64_t address) {
    if (!address) return true;
    const uint8_t* bytes = GuestRange(ctx, address, sizeof(uint32_t));
    if (!bytes) return false;
    uint32_t size;
    memcpy(&size, bytes, sizeof(size));
    return size == sizeof(uint32_t);
}

static bool ConfigureFx2Module(const GuestContext* ctx, const OrbisNgs2CustomRackModuleInfo& module,
                              uint32_t index, uint32_t voices, RackModel* model) {
    const uint8_t* bytes = GuestRange(ctx, module.option, sizeof(OrbisNgs2CustomFx2ModuleOption));
    if (!bytes) return false;
    OrbisNgs2CustomFx2ModuleOption option{};
    memcpy(&option, bytes, sizeof(option));
    if (option.size != sizeof(option) || option.reserved != 0 || !option.processHandler || option.controlHandler ||
        option.commonSize > ctx->mem_size || option.paramSize > ctx->mem_size ||
        option.workSize > ctx->mem_size || module.stateSize > ctx->mem_size) {
        return false;
    }

    Fx2ModuleModel fx2{};
    fx2.setup_handler = option.setupHandler;
    fx2.cleanup_handler = option.cleanupHandler;
    fx2.process_handler = option.processHandler;
    fx2.common_size = option.commonSize;
    fx2.param_size = option.paramSize;
    fx2.work_size = option.workSize;
    fx2.user_data = option.userData;
    fx2.state_size = module.stateSize;
    model->fx2_modules[index] = fx2;

    size_t storage_size = model->fx2_storage_size;
    if (!AddAlignedBufferSize(&storage_size, fx2.common_size) ||
        !AddAlignedBufferSize(&storage_size, fx2.param_size)) {
        return false;
    }
    for (uint32_t voice = 0; voice < voices; ++voice) {
        if (!AddAlignedBufferSize(&storage_size, fx2.param_size) ||
            !AddAlignedBufferSize(&storage_size, fx2.work_size) ||
            !AddAlignedBufferSize(&storage_size, fx2.state_size) ||
            !AddAlignedBufferSize(&storage_size, sizeof(OrbisNgs2CustomFx2SetupContext))) {
            return false;
        }
    }
    model->fx2_storage_size = storage_size;
    return true;
}

static bool ConfigureReverbModule(const GuestContext* ctx, const OrbisNgs2CustomRackModuleInfo& module,
                                  uint32_t index, RackModel* model) {
    OrbisNgs2CustomReverbModuleOption option{sizeof(option), 1, 0};
    if (module.option) {
        const uint8_t* bytes = GuestRange(ctx, module.option, sizeof(option));
        if (!bytes) return false;
        memcpy(&option, bytes, sizeof(option));
    }
    if (option.size != sizeof(option) || option.reverbSize > 1 || option.reserved != 0 ||
        module.stateOffset != 0 || module.stateSize != 0) {
        return false;
    }
    model->reverb_size[index] = (uint8_t)option.reverbSize;
    return true;
}

static RackModel IdentifyRack(const GuestContext* ctx, uint32_t rack_id, uint64_t option_addr) {
    if (rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER) {
        const uint8_t* size_bytes = GuestRange(ctx, option_addr, sizeof(uint64_t));
        uint64_t size = 0;
        if (size_bytes) memcpy(&size, size_bytes, sizeof(size));
        const uint8_t* bytes = size >= sizeof(OrbisNgs2CustomSamplerRackOption)
                                   ? GuestRange(ctx, option_addr, sizeof(OrbisNgs2CustomSamplerRackOption))
                                   : nullptr;
        OrbisNgs2CustomSamplerRackOption option{};
        if (bytes) memcpy(&option, bytes, sizeof(option));
        if (!bytes || option.rackOption.flags != 0 ||
            option.rackOption.maxVoices == 0 || option.rackOption.maxVoices > 256 ||
            option.rackOption.maxInputDelayBlocks != 0 ||
            option.rackOption.maxPorts == 0 || option.rackOption.maxPorts > MaxPorts ||
            option.rackOption.maxMatrices == 0 || option.rackOption.maxMatrices > MaxMatrices ||
            option.numBuffers == 0 || option.numBuffers > MaxCustomBuffers || option.numModules > MaxCustomModules ||
            option.maxChannelWorks < option.rackOption.maxVoices ||
            option.maxChannelWorks > option.rackOption.maxVoices * MaxChannels ||
            option.maxWaveformBlocks == 0 || option.maxWaveformBlocks > MaxQueuedBlocks) {
            NGS2_WARN(16, "custom sampler: unsupported rack configuration "
                          "(size=%llu flags=0x%x voices=%u delay=%u ports=%u matrices=%u "
                          "buffers=%u modules=%u channel_works=%u blocks=%u)\n",
                      (unsigned long long)size, option.rackOption.flags, option.rackOption.maxVoices,
                      option.rackOption.maxInputDelayBlocks, option.rackOption.maxPorts,
                      option.rackOption.maxMatrices, option.numBuffers, option.numModules,
                      option.maxChannelWorks, option.maxWaveformBlocks);
            return {RackKind::Unknown, MaxChannels};
        }
        const uint32_t voices = option.rackOption.maxVoices;
        const uint32_t channels_per_voice = std::min(MaxChannels, option.maxChannelWorks / voices);
        const uint32_t blocks_per_voice = option.maxWaveformBlocks;
        if (voices > 1)
            NGS2_WARN(16, "custom sampler: partitioning resources across %u voices "
                          "(%u channels each; %u waveform blocks per voice; ATRAC9 pool %u decoders, "
                          "%u channel works)\n",
                      voices, channels_per_voice, blocks_per_voice, option.maxAtrac9Decoders,
                      option.maxAtrac9ChannelWorks);
        RackModel model{RackKind::Sampler, channels_per_voice, blocks_per_voice,
                        option.numModules, option.numBuffers};
        model.max_atrac9_decoders = option.maxAtrac9Decoders;
        model.max_atrac9_channel_works = option.maxAtrac9ChannelWorks;
        bool possible[1u << MaxCustomBuffers] = {};
        possible[1] = true;
        for (uint32_t i = 0; i < option.numModules; ++i) {
            const auto& module = option.modules[i];
            if (module.sourceBufferId >= option.numBuffers || module.destBufferId >= option.numBuffers) {
                NGS2_WARN(16, "custom sampler: module %u (id 0x%x) or its routing is not modelled\n",
                          i, module.moduleId);
                return {RackKind::Unknown, MaxChannels};
            }
            if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_ENVELOPE) {
                OrbisNgs2CustomEnvelopeModuleOption envelope{sizeof(envelope), 8, 0};
                if (module.option) {
                    const uint8_t* option_bytes = GuestRange(ctx, module.option, sizeof(envelope));
                    if (!option_bytes) {
                        NGS2_WARN(16, "custom sampler: envelope %u has an invalid option address\n", i);
                        return {RackKind::Unknown, MaxChannels};
                    }
                    memcpy(&envelope, option_bytes, sizeof(envelope));
                }
                if (envelope.size != sizeof(envelope) || envelope.maxPoints > MaxEnvelopePoints ||
                    (module.stateOffset == 0 ? module.stateSize != 0 :
                     module.stateOffset < sizeof(OrbisNgs2CustomSamplerVoiceState) ||
                     module.stateSize != sizeof(OrbisNgs2CustomEnvelopeModuleState) ||
                     module.stateOffset > option.stateSize ||
                     module.stateSize > option.stateSize - module.stateOffset)) {
                    NGS2_WARN(16, "custom sampler: envelope %u has unsupported options or state "
                                  "(option_size=%u points=%u state_offset=%u state_size=%u rack_state_size=%u)\n",
                              i, envelope.size, envelope.maxPoints, module.stateOffset, module.stateSize,
                              option.stateSize);
                    return {RackKind::Unknown, MaxChannels};
                }
                for (uint32_t j = 0; j < i; ++j) {
                    const auto& prior = option.modules[j];
                    if (module.stateOffset && prior.stateOffset && prior.stateSize &&
                        module.stateOffset < prior.stateOffset + prior.stateSize &&
                        prior.stateOffset < module.stateOffset + module.stateSize) {
                        NGS2_WARN(16, "custom sampler: envelope %u has overlapping state\n", i);
                        return {RackKind::Unknown, MaxChannels};
                    }
                }
                model.envelope_max_points[i] = (uint8_t)envelope.maxPoints;
                model.envelope_state_offset[i] = module.stateOffset;
                model.has_custom_envelopes = true;
            } else if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN) {
                if (module.option != 0 || module.stateOffset != 0 || module.stateSize != 0) {
                    NGS2_WARN(16, "custom sampler: gain module %u has unsupported options or state\n", i);
                    return {RackKind::Unknown, MaxChannels};
                }
            } else if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER) {
                if (!EmptyModuleOptionSupported(ctx, module.option) || module.stateOffset != 0 || module.stateSize != 0) {
                    NGS2_WARN(16, "custom sampler: filter %u has unsupported options or state\n", i);
                    return {RackKind::Unknown, MaxChannels};
                }
                model.has_custom_filters = true;
            } else if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_DISTORTION) {
                if (!EmptyModuleOptionSupported(ctx, module.option) || module.stateOffset != 0 || module.stateSize != 0) {
                    NGS2_WARN(16, "custom sampler: distortion %u has unsupported options or state\n", i);
                    return {RackKind::Unknown, MaxChannels};
                }
                model.has_custom_distortions = true;
            } else if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_PEAK_METER) {
                OrbisNgs2CustomPeakMeterModuleOption meter{sizeof(meter), 8, 0};
                if (module.option) {
                    const uint8_t* meter_bytes = GuestRange(ctx, module.option, sizeof(meter));
                    if (!meter_bytes) {
                        NGS2_WARN(16, "custom sampler: peak meter %u has an invalid option address\n", i);
                        return {RackKind::Unknown, MaxChannels};
                    }
                    memcpy(&meter, meter_bytes, sizeof(meter));
                }
                if (meter.size != sizeof(meter) || meter.numBlocks == 0 || meter.numBlocks > 255 ||
                    module.sourceBufferId != module.destBufferId ||
                    (module.stateOffset == 0 ? module.stateSize != 0 :
                     module.stateOffset < sizeof(OrbisNgs2CustomSamplerVoiceState) ||
                     module.stateSize != sizeof(OrbisNgs2CustomPeakMeterModuleState) ||
                     module.stateOffset > option.stateSize ||
                     module.stateSize > option.stateSize - module.stateOffset)) {
                    NGS2_WARN(16, "custom sampler: peak meter %u has unsupported options, routing or state\n", i);
                    return {RackKind::Unknown, MaxChannels};
                }
                for (uint32_t j = 0; j < i; ++j) {
                    const auto& prior = option.modules[j];
                    if (prior.stateOffset && prior.stateSize && module.stateOffset &&
                        module.stateOffset < prior.stateOffset + prior.stateSize &&
                        prior.stateOffset < module.stateOffset + module.stateSize) {
                        NGS2_WARN(16, "custom sampler: peak meter %u has overlapping state\n", i);
                        return {RackKind::Unknown, MaxChannels};
                    }
                }
                model.meter_blocks[i] = (uint16_t)meter.numBlocks;
                model.meter_state_offset[i] = module.stateOffset;
                model.meter_history_per_voice += meter.numBlocks * MaxChannels;
            } else if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2) {
                if (!ConfigureFx2Module(ctx, module, i, voices, &model)) {
                    NGS2_WARN(16, "custom sampler: FX2 module %u has an unsupported option or state size\n", i);
                    return {RackKind::Unknown, MaxChannels};
                }
            } else {
                NGS2_WARN(16, "custom sampler: module %u (id 0x%x%s) is not modelled\n", i,
                          module.moduleId,
                          module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2 ? ", user FX2" : "");
                return {RackKind::Unknown, MaxChannels};
            }
            model.module_id[i] = (uint8_t)module.moduleId;
            const uint32_t source_bit = 1u << module.sourceBufferId;
            const uint32_t dest_bit = 1u << module.destBufferId;
            bool next[1u << MaxCustomBuffers] = {};
            for (uint32_t mask = 0; mask < (1u << option.numBuffers); ++mask) {
                if (!possible[mask]) continue;
                if (source_bit != dest_bit && !(mask & source_bit) && (mask & dest_bit)) {
                    NGS2_WARN(16, "custom sampler: module %u can bypass an unwritten source into a written buffer\n", i);
                    return {RackKind::Unknown, MaxChannels};
                }
                next[mask] = true;
                next[mask | dest_bit] = true;
            }
            std::copy_n(next, 1u << MaxCustomBuffers, possible);
            model.gain_source[i] = (uint8_t)module.sourceBufferId;
            model.gain_dest[i] = (uint8_t)module.destBufferId;
        }
        for (uint32_t i = 0; i < option.rackOption.maxPorts; ++i) {
            if (option.ports[i].sourceBufferId >= option.numBuffers) {
                NGS2_WARN(16, "custom sampler: port %u selects an unsupported buffer\n", i);
                return {RackKind::Unknown, MaxChannels};
            }
            model.port_buffer[i] = (uint8_t)option.ports[i].sourceBufferId;
        }
        return model;
    }
    if (rack_id == ORBIS_NGS2_RACK_ID_SUBMIXER && UserFxEnabled()) {
        RackModel model{RackKind::Submixer, MaxChannels};
        model.num_custom_buffers = model.max_custom_inputs = 2; // the bus and its side chain
        return model;
    }
    if (rack_id == ORBIS_NGS2_RACK_ID_REVERB && ReverbEnabled()) { // a submixer with the one module
        RackModel model{RackKind::Submixer, MaxChannels};
        model.num_custom_gains = 1;
        model.module_id[0] = ORBIS_NGS2_CUSTOM_MODULE_ID_REVERB;
        model.reverb_size[0] = 1;
        return model;
    }
    if (rack_id != ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER) return {KindOfRack(rack_id), MaxChannels};

    const uint8_t* size_bytes = GuestRange(ctx, option_addr, sizeof(uint64_t));
    uint64_t size = 0;
    if (size_bytes) memcpy(&size, size_bytes, sizeof(size));
    const uint8_t* bytes = size >= sizeof(OrbisNgs2CustomSubmixerRackOption)
                               ? GuestRange(ctx, option_addr, sizeof(OrbisNgs2CustomSubmixerRackOption))
                               : nullptr;
    OrbisNgs2CustomSubmixerRackOption option{};
    if (bytes) memcpy(&option, bytes, sizeof(option));
    if (!bytes || option.rackOption.flags != 0 ||
        option.rackOption.maxPorts == 0 || option.rackOption.maxPorts > MaxPorts ||
        option.rackOption.maxMatrices == 0 || option.rackOption.maxMatrices > MaxMatrices ||
        option.numBuffers == 0 || option.numBuffers > MaxCustomBuffers || option.numModules > MaxCustomModules ||
        option.maxInputs == 0 || option.maxInputs > option.numBuffers ||
        option.maxChannels == 0 || option.maxChannels > MaxChannels) {
        NGS2_WARN(16, "custom submixer: unsupported rack configuration\n");
        return {RackKind::Unknown, MaxChannels};
    }
    RackModel model{RackKind::Submixer, option.maxChannels, MaxQueuedBlocks, option.numModules,
                    option.numBuffers, option.maxInputs};
    for (uint32_t i = 0; i < option.numModules; ++i) {
        const auto& module = option.modules[i];
        if (module.sourceBufferId >= option.numBuffers || module.destBufferId >= option.numBuffers ||
            module.extraBufferId >= option.numBuffers) {
            NGS2_WARN(16, "custom submixer: module %u (id 0x%x) or its routing is not modelled\n", i,
                      module.moduleId);
            return {RackKind::Unknown, MaxChannels};
        }
        if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN && module.option == 0 &&
            module.stateOffset == 0 && module.stateSize == 0) {
            model.module_id[i] = ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN;
        } else if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER &&
                   module.stateOffset == 0 && module.stateSize == 0 &&
                   EmptyModuleOptionSupported(ctx, module.option)) {
            model.module_id[i] = ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER;
            model.has_custom_filters = true;
        } else if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_REVERB &&
                   ConfigureReverbModule(ctx, module, i, &model)) {
            model.module_id[i] = ORBIS_NGS2_CUSTOM_MODULE_ID_REVERB;
        } else if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_DELAY && DelayEnabled()) {
            // The module's option (its tap count and longest time) is not read: the line is sized by the voice's
            // param, up to the longest tap time it accepts (20 s).
            model.module_id[i] = ORBIS_NGS2_CUSTOM_MODULE_ID_DELAY;
            if (module.stateSize)
                NGS2_WARN(4, "custom submixer: delay module %u has %u bytes of state, which is not written\n", i,
                          module.stateSize);
        } else if (module.moduleId == ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2 &&
                   ConfigureFx2Module(ctx, module, i, option.rackOption.maxVoices, &model)) {
            model.module_id[i] = ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2;
        } else {
            NGS2_WARN(16, "custom submixer: module %u (id 0x%x) or its options are not modelled\n", i,
                      module.moduleId);
            return {RackKind::Unknown, MaxChannels};
        }
        model.gain_source[i] = (uint8_t)module.sourceBufferId;
        model.gain_dest[i] = (uint8_t)module.destBufferId;
    }
    for (uint32_t i = 0; i < option.rackOption.maxPorts; ++i) {
        if (option.ports[i].sourceBufferId >= option.numBuffers) {
            NGS2_WARN(16, "custom submixer: port %u selects an unsupported buffer\n", i);
            return {RackKind::Unknown, MaxChannels};
        }
        model.port_buffer[i] = (uint8_t)option.ports[i].sourceBufferId;
    }
    return model;
}

// ---- Sampler voices ----

static void TraceSampler(const Voice& v, const char* reason) {
    const Sampler& s = v.sampler;
    if (!s.trace_active) return;
    fprintf(stderr, "[ngs2-trace] voice 0x%llx rack 0x%llx %s: decoder=%u channels=%u "
                    "samples=%llu bytes=%llu queued=%u source_peak=%.7g send_peak=%.7g\n",
            (unsigned long long)v.handle, (unsigned long long)v.rack->handle, reason, (unsigned)s.decoder,
            v.channels, (unsigned long long)s.decoded_samples, (unsigned long long)s.decoded_bytes, s.count,
            (double)s.trace_source_peak, (double)s.trace_send_peak);
    for (uint32_t m = 0; m < v.rack->num_custom_gains; ++m) {
        const bool active = v.rack->module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2
                                ? v.rack->fx2_modules[m].voices[v.voice_index].active
                                : v.custom_gains[m].configured;
        fprintf(stderr, "[ngs2-trace]   module %u id=0x%x %u->%u active=%u peak=%.7g\n", m,
                v.rack->module_id[m], v.rack->gain_source[m], v.rack->gain_dest[m], active ? 1u : 0u,
                (double)s.trace_module_peaks[m]);
    }
}

static void ClearQueue(Sampler& s) {
    s.head = s.count = 0;
    s.ended = false;
    s.pass_open = false;
    s.repeats_done = 0;
    s.fifo_read = s.fifo_count = 0;
    s.phase = 0.0;
}

// Stop, kill and the end of a voice's data: not in use any more, queue dropped.
// Empties the delay lines of a voice's delay modules: a voice that is stopped or set up again does not
// play the tail of its last sound into the next one.
static void ClearCustomDelays(Voice& v) {
    if (!v.custom_delays) return;
    for (uint32_t i = 0; i < v.rack->num_custom_gains; ++i) {
        CustomDelay& d = v.custom_delays[i];
        std::fill(d.line.begin(), d.line.end(), 0.0f);
        std::fill(std::begin(d.lowpass_state), std::end(d.lowpass_state), 0.0f);
        d.cursor = 0;
        d.first = true;
    }
}

static void EndVoice(Voice& v) {
    if (v.rack->kind == RackKind::Sampler) TraceSampler(v, "end");
    v.sampler.trace_active = false;
    v.state = 0;
    v.envelope_finished = false;
    ClearQueue(v.sampler);
    memset(v.sampler.vag_history, 0, sizeof(v.sampler.vag_history)); // the next waveform starts afresh
    ClearCustomDelays(v);
    for (uint32_t i = 0; i < v.rack->num_custom_gains; ++i) v.custom_gains[i].first = true;
    if (v.custom_meters) {
        for (uint32_t i = 0; i < v.rack->num_custom_gains; ++i) v.custom_meters[i].reset = true;
    }
    if (v.custom_filters) {
        for (uint32_t i = 0; i < v.rack->num_custom_gains; ++i) v.custom_filters[i].reset = true;
    }
    if (v.custom_envelopes) {
        for (uint32_t i = 0; i < v.rack->num_custom_gains; ++i) {
            v.custom_envelopes[i].first = true;
            v.custom_envelopes[i].releasing = false;
        }
    }
}

// A fresh ATRAC9 decoder for config word `config` (its bytes, most significant first, are the
// ATRAC9 config data starting with 0xFE). Reuses the voice's decoder memory.
static bool SetupAtrac9(Voice& v, uint32_t config) {
    Sampler& s = v.sampler;
    unsigned char cfg[4] = {(unsigned char)(config >> 24), (unsigned char)(config >> 16),
                            (unsigned char)(config >> 8), (unsigned char)config};
    if (cfg[0] != 0xFE) {
        NGS2_WARN(16, "voice 0x%llx: ATRAC9 config 0x%08x has no 0xFE header; voice is silent\n",
                  (unsigned long long)v.handle, config);
        return false;
    }
    if (!s.at9) s.at9 = (Atrac9Handle*)Atrac9GetHandle();
    if (!s.at9) {
        NGS2_WARN(4, "voice 0x%llx: out of memory for an ATRAC9 decoder\n", (unsigned long long)v.handle);
        return false;
    }
    memset(s.at9, 0, sizeof(*s.at9)); // what Atrac9GetHandle returns: no state of the last waveform
    Atrac9CodecInfo info{};
    pthread_mutex_lock(&ps4_atrac9_lock);
    const int init_result = Atrac9InitDecoder(s.at9, cfg);
    pthread_mutex_unlock(&ps4_atrac9_lock);
    if (init_result != 0 || Atrac9GetCodecInfo(s.at9, &info) != 0 || info.channels <= 0 ||
        (uint32_t)info.channels > MaxChannels || info.frameSamples <= 0 ||
        (uint32_t)info.frameSamples > DecodeChunk || info.framesInSuperframe <= 0 || info.superframeSize <= 0) {
        NGS2_WARN(16, "voice 0x%llx: ATRAC9 config 0x%08x rejected by libatrac9; voice is silent\n",
                  (unsigned long long)v.handle, config);
        return false;
    }
    if ((uint32_t)info.channels != v.channels) {
        NGS2_WARN(16, "voice 0x%llx: ATRAC9 config has %d channels, the waveform format %u; using the config's\n",
                  (unsigned long long)v.handle, info.channels, v.channels);
        v.input_channels = v.channels = (uint32_t)info.channels;
    }
    s.at9_info = info;
    return true;
}

static void ReleaseAtrac9(Voice& v) {
    Sampler& s = v.sampler;
    if (s.at9) {
        Atrac9ReleaseHandle(s.at9);
        s.at9 = nullptr;
    }
    if (s.atrac9_channel_works) {
        --v.rack->active_atrac9_decoders;
        v.rack->active_atrac9_channel_works -= s.atrac9_channel_works;
        s.atrac9_channel_works = 0;
    }
}

static bool ReserveAtrac9(Voice& v, uint32_t channel_works) {
    Rack& rack = *v.rack;
    if (rack.active_atrac9_decoders >= rack.max_atrac9_decoders ||
        rack.active_atrac9_channel_works > rack.max_atrac9_channel_works ||
        channel_works > rack.max_atrac9_channel_works - rack.active_atrac9_channel_works) {
        NGS2_WARN(16, "custom sampler voice 0x%llx: ATRAC9 pool exhausted "
                      "(%u/%u decoders, %u/%u channel works)\n",
                  (unsigned long long)v.handle, rack.active_atrac9_decoders, rack.max_atrac9_decoders,
                  rack.active_atrac9_channel_works, rack.max_atrac9_channel_works);
        return false;
    }
    ++rack.active_atrac9_decoders;
    rack.active_atrac9_channel_works += channel_works;
    v.sampler.atrac9_channel_works = channel_works;
    return true;
}

static void SetupSampler(Voice& v, const OrbisNgs2WaveformFormat& format) {
    EndVoice(v);
    Sampler& s = v.sampler;
    const bool custom_sampler = v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER;
    if (custom_sampler || format.waveformType != ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9)
        ReleaseAtrac9(v);
    s.decoder = Decoder::None;
    s.sample_rate = format.sampleRate;
    s.decoded_samples = s.decoded_bytes = 0;
    s.peak = 0.0f;
    if (format.numChannels == 0 || format.numChannels > MaxChannels) {
        NGS2_WARN(16, "voice 0x%llx: waveform with %u channels; voice is silent\n", (unsigned long long)v.handle,
                  format.numChannels);
        return;
    }
    v.input_channels = v.channels = format.numChannels;
    switch (format.waveformType) {
    case ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L: s.decoder = Decoder::Pcm16; break;
    case ORBIS_NGS2_WAVEFORM_TYPE_PCM_I24L: s.decoder = Decoder::Pcm24; break;
    case ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9:
        if (custom_sampler) {
            const uint32_t config_index = (format.configData >> 17) & 7;
            if (config_index >= 6 ||
                !ReserveAtrac9(v, (uint32_t)ChannelConfigs[config_index].ChannelCount))
                return;
        }
        if (SetupAtrac9(v, format.configData)) s.decoder = Decoder::Atrac9;
        else if (custom_sampler) ReleaseAtrac9(v);
        break;
    case ORBIS_NGS2_WAVEFORM_TYPE_VAG:
        if (VagEnabled()) {
            memset(s.vag_history, 0, sizeof(s.vag_history));
            s.decoder = Decoder::Vag;
            break;
        }
        [[fallthrough]];
    default:
        NGS2_WARN(16, "voice 0x%llx: waveform type 0x%x is not supported; voice is silent\n",
                  (unsigned long long)v.handle, format.waveformType);
        break;
    }
    if (SamplerTraceEnabled())
        fprintf(stderr, "[ngs2-trace] voice 0x%llx setup: type=0x%x channels=%u rate=%u config=0x%x decoder=%u\n",
                (unsigned long long)v.handle, format.waveformType, format.numChannels, format.sampleRate,
                format.configData, (unsigned)s.decoder);
}

static void QueueBlocks(GuestContext* ctx, Voice& v, const OrbisNgs2SamplerVoiceWaveformBlocksParam& p) {
    Sampler& s = v.sampler;
    if (!(p.flags & ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE) && p.numBlocks == 0) {
        s.ended = true;
        return;
    }
    const auto* blocks = (const OrbisNgs2WaveformBlock*)GuestRange(ctx, p.aBlock,
                                                                    (uint64_t)p.numBlocks * sizeof(OrbisNgs2WaveformBlock));
    if (!blocks) {
        NGS2_WARN(16, "voice 0x%llx: waveform blocks at 0x%llx (%u) are not in guest memory\n",
                  (unsigned long long)v.handle, (unsigned long long)p.aBlock, p.numBlocks);
        return;
    }
    uint32_t added = 0;
    for (; added < p.numBlocks && s.count < v.rack->max_blocks; ++added) {
        QueuedBlock& q = s.queue[(s.head + s.count++) % MaxQueuedBlocks];
        q.data = p.data;
        memcpy(&q.block, &blocks[added], sizeof(q.block));
        if (SamplerTraceEnabled())
            fprintf(stderr, "[ngs2-trace] voice 0x%llx block: size=%u samples=%u skip=%u repeats=%u\n",
                    (unsigned long long)v.handle, q.block.dataSize, q.block.numSamples, q.block.numSkipSamples,
                    q.block.numRepeats);
    }
    if (added < p.numBlocks) {
        g_ngs2.perf.total.dropped_blocks += p.numBlocks - added;
        g_ngs2.perf.dropped_blocks += p.numBlocks - added;
        NGS2_WARN(16, "voice 0x%llx: waveform block queue full (%u); %u blocks dropped\n",
                  (unsigned long long)v.handle, v.rack->max_blocks, p.numBlocks - added);
    }
    if (added) {
        s.ended = false;
        v.state &= ~StateEmpty;
    }
}

// Puts samples [0, n) of the interleaved `src` (`channels` each) in the FIFO, after the pass's
// skipped samples and up to its numSamples.
static void PushSamples(Sampler& s, const QueuedBlock& q, const float* src, uint32_t n, uint32_t channels) {
    for (uint32_t i = 0; i < n; ++i) {
        if (s.skip_left) {
            --s.skip_left;
            continue;
        }
        if (q.block.numSamples && s.pass_samples >= q.block.numSamples) break;
        if (s.fifo_count == FifoFrames) break;
        float* dst = s.fifo + (size_t)((s.fifo_read + s.fifo_count) % FifoFrames) * MaxChannels;
        memcpy(dst, src + (size_t)i * channels, channels * sizeof(float));
        ++s.fifo_count;
        ++s.pass_samples;
    }
}

static void OpenPass(Sampler& s, const QueuedBlock& q) {
    s.pass_open = true;
    s.byte = 0;
    s.skip_left = q.block.numSkipSamples;
    // NBA 2K14 repeats the full track length and encoder delay on each
    // streaming chunk. Only the first chunk contains the encoder priming.
    if (s.decoder == Decoder::Atrac9 && s.decoded_bytes && !q.block.numRepeats &&
        s.at9_info.superframeSize > 0 && q.block.dataSize % s.at9_info.superframeSize == 0) {
        const uint64_t capacity = uint64_t(q.block.dataSize / s.at9_info.superframeSize) *
                                  s.at9_info.framesInSuperframe * s.at9_info.frameSamples;
        if (q.block.numSamples > capacity) s.skip_left = 0;
    }
    s.pass_samples = 0;
    if (s.decoder == Decoder::Atrac9) {
        // A block starts on a superframe, and so must the decoder (libatrac9 rejects a superframe
        // start in the middle of one).
        s.at9->Frame.IndexInSuperframe = 0;
        s.at9_frames = 0;
        s.at9_left = (uint32_t)s.at9_info.superframeSize;
    }
}

// The end of a pass: the block plays again, or the next one comes. A pass that gave no samples
// ends the block's repeats (an endless repeat of nothing would never let the voice go on).
static void ClosePass(Sampler& s) {
    const OrbisNgs2WaveformBlock& b = s.queue[s.head].block;
    s.pass_open = false;
    if (s.pass_samples && (b.numRepeats == 0xFFFFFFFFu || s.repeats_done < b.numRepeats)) {
        ++s.repeats_done;
        return;
    }
    s.repeats_done = 0;
    s.head = (s.head + 1) % MaxQueuedBlocks;
    --s.count;
}

static void DecodePcm(Sampler& s, const QueuedBlock& q, const uint8_t* data, uint32_t channels) {
    const uint32_t bytes = s.decoder == Decoder::Pcm16 ? 2 : 3;
    const uint32_t frame_bytes = bytes * channels;
    const uint32_t frames_left = (q.block.dataSize - s.byte) / frame_bytes;
    uint32_t n = std::min(frames_left, DecodeChunk);
    if (q.block.numSamples) n = std::min(n, s.skip_left + (q.block.numSamples - s.pass_samples));
    if (n == 0) { // a partial frame at the end
        s.decoded_bytes += q.block.dataSize - s.byte;
        s.byte = q.block.dataSize;
        return;
    }
    const uint8_t* p = data + s.byte;
    float* out = g_ngs2.scratch;
    for (uint32_t i = 0; i < n * channels; ++i, p += bytes) {
        if (bytes == 2) {
            int16_t x;
            memcpy(&x, p, 2);
            out[i] = (float)x * (1.0f / 32768.0f);
        } else {
            const int32_t x = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) >> 8;
            out[i] = (float)x * (1.0f / 8388608.0f);
        }
    }
    s.byte += n * frame_bytes;
    s.decoded_bytes += n * frame_bytes;
    PushSamples(s, q, out, n, channels);
}

// VAG: a frame of each channel in turn. Frames decode whole, whatever the pass's skipped and
// wanted samples, so that the next one finds the history it was made with.
static void DecodeVag(Sampler& s, const QueuedBlock& q, const uint8_t* data, uint32_t channels) {
    const uint32_t group = PS4_VAG_FRAME_BYTES * channels;
    uint32_t frames = std::min((q.block.dataSize - s.byte) / group, DecodeChunk / PS4_VAG_FRAME_SAMPLES);
    if (q.block.numSamples) {
        const uint32_t wanted = s.skip_left + (q.block.numSamples - s.pass_samples);
        frames = std::min(frames, (wanted + PS4_VAG_FRAME_SAMPLES - 1) / PS4_VAG_FRAME_SAMPLES);
    }
    if (frames == 0) { // a partial group at the end
        s.decoded_bytes += q.block.dataSize - s.byte;
        s.byte = q.block.dataSize;
        return;
    }
    float* out = g_ngs2.scratch;
    for (uint32_t i = 0; i < frames; ++i) {
        for (uint32_t c = 0; c < channels; ++c) {
            ps4_vag_decode_frame(data + s.byte, s.vag_history[c],
                                 out + (size_t)i * PS4_VAG_FRAME_SAMPLES * channels + c, channels);
            s.byte += PS4_VAG_FRAME_BYTES;
        }
    }
    s.decoded_bytes += (uint64_t)frames * group;
    PushSamples(s, q, out, frames * PS4_VAG_FRAME_SAMPLES, channels);
}

static void DecodeAtrac9(Voice& v, const QueuedBlock& q, const uint8_t* data) {
    Sampler& s = v.sampler;
    const uint32_t left = q.block.dataSize - s.byte;
    int used = 0;
    pthread_mutex_lock(&ps4_atrac9_lock);
    const int err = Atrac9DecodeF32(s.at9, data + s.byte, (int)left, g_ngs2.scratch, &used, 0);
    pthread_mutex_unlock(&ps4_atrac9_lock);
    if (err != 0 || used <= 0 || (uint32_t)used > left) {
        ++g_ngs2.perf.total.atrac9_errors;
        ++g_ngs2.perf.atrac9_errors;
        NGS2_WARN(32, "voice 0x%llx: ATRAC9 decode error 0x%x at byte %u of %u; rest of the block skipped\n",
                  (unsigned long long)v.handle, (unsigned)err, s.byte, q.block.dataSize);
        s.decoded_bytes += left;
        s.byte = q.block.dataSize;
        return;
    }
    s.byte += (uint32_t)used;
    s.decoded_bytes += (uint32_t)used;
    s.at9_left -= std::min((uint32_t)used, s.at9_left);
    if (++s.at9_frames == (uint32_t)s.at9_info.framesInSuperframe) { // skip the superframe's padding
        const uint32_t pad = std::min(s.at9_left, q.block.dataSize - s.byte);
        s.byte += pad;
        s.decoded_bytes += pad;
        s.at9_frames = 0;
        s.at9_left = (uint32_t)s.at9_info.superframeSize;
    }
    PushSamples(s, q, g_ngs2.scratch, (uint32_t)s.at9_info.frameSamples, (uint32_t)s.at9_info.channels);
}

// One step through the voice's queue: decodes a chunk of the current block into the FIFO, or
// moves on to the next pass or block. False when the queue is empty.
static bool DecodeStep(GuestContext* ctx, Voice& v) {
    Sampler& s = v.sampler;
    if (s.count == 0) return false;
    const QueuedBlock& q = s.queue[s.head];
    if (!s.pass_open) OpenPass(s, q);
    if (s.byte >= q.block.dataSize || (q.block.numSamples && s.pass_samples >= q.block.numSamples)) {
        ClosePass(s);
        return true;
    }
    const uint8_t* data = GuestRange(ctx, q.data + q.block.dataOffset, q.block.dataSize);
    if (!data || s.decoder == Decoder::None) {
        if (!data) {
            NGS2_WARN(16, "voice 0x%llx: block data 0x%llx+%u (%u bytes) is not in guest memory; skipped\n",
                      (unsigned long long)v.handle, (unsigned long long)q.data, q.block.dataOffset, q.block.dataSize);
        }
        s.decoded_bytes += q.block.dataSize - s.byte;
        s.byte = q.block.dataSize;
        return true;
    }
    if (s.decoder == Decoder::Atrac9) DecodeAtrac9(v, q, data);
    else if (s.decoder == Decoder::Vag) DecodeVag(s, q, data, v.channels);
    else DecodePcm(s, q, data, v.channels);
    return true;
}

// Gains from input channel c to output channel o of `port`: its matrix when it has one with
// levels (level[o * in + c], missing levels are 0), else channel to same channel; times its volume.
static void PortGains(const Voice& v, const Port& port, uint32_t in, uint32_t out,
                      float g[MaxChannels][MaxChannels]) {
    const int32_t m = port.matrix;
    const bool matrix = m >= 0 && (uint32_t)m < MaxMatrices && v.matrix_levels[m] > 0;
    for (uint32_t c = 0; c < in; ++c) {
        for (uint32_t o = 0; o < out; ++o) {
            float level;
            if (matrix) {
                const uint32_t i = o * in + c;
                level = i < v.matrix_levels[m] ? v.matrix[m][i] : 0.0f;
            } else {
                level = c == o ? 1.0f : 0.0f;
            }
            g[c][o] = level * port.volume;
        }
    }
}

struct Send {
    float* input;
    uint32_t out;
    uint32_t source_buffer;
    float g[MaxChannels][MaxChannels];
};

// The voice's ports that lead to a mixing input; returns how many.
static uint32_t CollectSends(const Voice& v, Send* sends) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < MaxPorts; ++i) {
        const Port& port = v.ports[i];
        if (!port.dest || !port.dest->input || port.volume == 0.0f) continue;
        Send& snd = sends[n++];
        snd.input = port.dest->input + (size_t)port.dest_input * MaxChannels * MaxGrainSamples;
        snd.out = port.dest->input_channels;
        snd.source_buffer = v.rack->port_buffer[i];
        PortGains(v, port, v.channels, snd.out, snd.g);
    }
    return n;
}

static void ProcessCustomGain(CustomGain& gain, uint32_t channels, const float* src, float* dst, uint32_t frames) {
    for (uint32_t c = 0; c < channels; ++c) {
        const float* in = src + (size_t)c * MaxGrainSamples;
        float* out = dst + (size_t)c * MaxGrainSamples;
        const float target = gain.target[c];
        const float from = gain.first ? target : gain.current[c];
        if (from == target) {
            if (target == 0.0f) std::fill_n(out, frames, 0.0f);
            else if (target == 1.0f) {
                if (in != out) std::copy_n(in, frames, out);
            } else {
                for (uint32_t f = 0; f < frames; ++f) out[f] = in[f] * target;
            }
        } else {
            const float step = (target - from) / (float)frames;
            // PS4 advances four gain lanes separately, preserving its rounding across a grain.
            float levels[4] = {from, from + step, from + step * 2.0f, from + step * 3.0f};
            const float advance = step * 4.0f;
            for (uint32_t f = 0; f < frames; f += 4) {
                for (uint32_t lane = 0; lane < 4; ++lane) {
                    out[f + lane] = in[f + lane] * levels[lane];
                    levels[lane] += advance;
                }
            }
        }
        gain.current[c] = target;
    }
    gain.first = false;
}

static void TraceModulePeak(Voice& v, uint32_t module, const float* buffer, uint32_t frames) {
    if (!v.sampler.trace_active) return;
    float& peak = v.sampler.trace_module_peaks[module];
    for (uint32_t c = 0; c < v.channels; ++c)
        for (uint32_t f = 0; f < frames; ++f)
            peak = std::max(peak, std::fabs(buffer[(size_t)c * MaxGrainSamples + f]));
}

static void ProcessCustomGains(Voice& v, float* buffer, uint32_t frames) {
    for (uint32_t m = 0; m < v.rack->num_custom_gains; ++m) {
        ProcessCustomGain(v.custom_gains[m], v.channels, buffer, buffer, frames);
        TraceModulePeak(v, m, buffer, frames);
    }
}

static void ProcessCustomPeakMeter(CustomPeakMeter& meter, uint32_t blocks, uint32_t channels,
                                   const float* buffer, uint32_t frames) {
    if (meter.mode == 0) {
        meter.state.peak = 0.0f;
        return;
    }
    if (meter.reset) {
        meter.cursor = meter.count = 0;
        meter.reset = false;
    }
    meter.state = {};
    for (uint32_t c = 0; c < channels; ++c) {
        const float* input = buffer + (size_t)c * MaxGrainSamples;
        float value = 0.0f;
        if (meter.mode == 1) {
            for (uint32_t f = 0; f < frames; ++f) value = std::max(value, std::fabs(input[f]));
        } else {
            for (uint32_t f = 0; f < frames; ++f) value += input[f] * input[f];
        }
        float* history = meter.history + (size_t)c * blocks;
        history[meter.cursor] = value;
        float aggregate = 0.0f;
        const uint32_t count = std::min(meter.count + 1, blocks);
        for (uint32_t i = 0; i < count; ++i) {
            if (meter.mode == 1) aggregate = std::max(aggregate, history[i]);
            else aggregate += history[i];
        }
        if (meter.mode == 2) aggregate = std::sqrt(aggregate / ((float)count * frames));
        meter.state.channelPeak[c] = aggregate;
        meter.state.peak = std::max(meter.state.peak, aggregate);
    }
    meter.count = std::min(meter.count + 1, blocks);
    meter.cursor = (meter.cursor + 1) % blocks;
}

static void ProcessCustomFilter(CustomFilter& filter, uint32_t channels, const float* src, float* dst,
                                uint32_t frames) {
    if (filter.reset) {
        memset(filter.history, 0, sizeof(filter.history));
        filter.reset = false;
    }
    for (uint32_t c = 0; c < channels; ++c) {
        const float* in = src + (size_t)c * MaxGrainSamples;
        float* out = dst + (size_t)c * MaxGrainSamples;
        float* history = filter.history[c];
        // PS4's filter mask selects channels to bypass.
        if (filter.channel_mask & (1u << c)) {
            if (in != out) std::copy_n(in, frames, out);
            std::fill_n(history, 4, 0.0f);
        } else if (filter.type == ORBIS_NGS2_CUSTOM_FILTER_TYPE_BYPASS) {
            const float last = in[frames - 1], previous = in[frames - 2];
            if (in != out) std::copy_n(in, frames, out);
            history[0] = history[2] = last;
            history[1] = history[3] = previous;
        } else {
            for (uint32_t f = 0; f < frames; ++f) {
                const float x = in[f];
                const float y = filter.coefficients[0] * x + filter.coefficients[1] * history[0] +
                                filter.coefficients[2] * history[1] + filter.coefficients[3] * history[2] +
                                filter.coefficients[4] * history[3];
                history[1] = history[0];
                history[0] = x;
                history[3] = history[2];
                history[2] = y;
                out[f] = y;
            }
        }
    }
}

static void ProcessCustomDistortion(const CustomDistortion& distortion, uint32_t channels, const float* src,
                                    float* dst, uint32_t frames) {
    for (uint32_t c = 0; c < channels; ++c) {
        const float* in = src + (size_t)c * MaxGrainSamples;
        float* out = dst + (size_t)c * MaxGrainSamples;
        if (distortion.flags & 1) {
            if (in != out) std::copy_n(in, frames, out);
            continue;
        }
        for (uint32_t f = 0; f < frames; ++f) {
            const float x = in[f];
            float wet = (distortion.a - distortion.b * std::fabs(x)) * x;
            wet = std::clamp(wet, -distortion.clip, distortion.clip);
            if (wet > -distortion.gate && wet < distortion.gate) wet = 0.0f;
            out[f] = x * distortion.dry + wet * distortion.wet;
        }
    }
}

static float MillibelGain(int32_t value) {
    return std::pow(10.0f, (float)value / 2000.0f);
}

static void ProcessCustomReverb(CustomReverb& reverb, uint32_t channels, uint32_t sample_rate,
                                const float* src, float* dst, uint32_t frames) {
    if (!reverb.active || reverb.ring.empty()) {
        for (uint32_t c = 0; c < channels; ++c) {
            const float* input = src + (size_t)c * MaxGrainSamples;
            float* output = dst + (size_t)c * MaxGrainSamples;
            if (input != output) std::copy_n(input, frames, output);
        }
        return;
    }
    if (reverb.reset) {
        std::fill(reverb.ring.begin(), reverb.ring.end(), 0.0f);
        for (uint32_t c = 0; c < MaxChannels; ++c) {
            for (ReverbComb& comb : reverb.combs[c]) {
                std::fill(comb.buffer.begin(), comb.buffer.end(), 0.0f);
                comb.cursor = 0;
                comb.lowpass_in = 0.0f;
            }
            for (ReverbAllpass& allpass : reverb.allpasses[c]) {
                std::fill(allpass.buffer.begin(), allpass.buffer.end(), 0.0f);
                allpass.cursor = 0;
            }
        }
        reverb.ring_cursor = 0;
        reverb.reset = false;
    }

    constexpr float reflection_offsets[6] = {0.006f, 0.013f, 0.021f, 0.032f, 0.047f, 0.071f};
    constexpr float reflection_levels[6] = {0.55f, -0.46f, 0.38f, -0.31f, 0.24f, -0.18f};
    const uint32_t ring_frames = (uint32_t)(reverb.ring.size() / MaxChannels);
    const uint32_t reverb_delay_frames =
        std::min(ring_frames - 1, (uint32_t)std::lrintf(reverb.params.reverbDelay * sample_rate));
    const float room_gain = MillibelGain(std::clamp(reverb.params.room, -10000, 0));
    const float reflection_gain = MillibelGain(std::clamp(reverb.params.reflections, -10000, 0));
    const float late_gain = MillibelGain(std::clamp(reverb.params.reverb, -10000, 0));
    const float allpass_gain = 0.25f + 0.002f * std::clamp(reverb.params.diffusion, 0.0f, 100.0f);

    for (uint32_t f = 0; f < frames; ++f) {
        for (uint32_t c = 0; c < channels; ++c) {
            const float input = src[(size_t)c * MaxGrainSamples + f];
            reverb.ring[(size_t)reverb.ring_cursor * MaxChannels + c] = input;

            float early = 0.0f;
            for (uint32_t tap = 0; tap < 6; ++tap) {
                const float delay = std::clamp(reverb.params.reflectionsDelay + reflection_offsets[tap],
                                               0.001f, 0.299f);
                const uint32_t delay_frames =
                    std::min(ring_frames - 1, std::max(1u, (uint32_t)std::lrintf(delay * sample_rate)));
                const uint32_t read_frame = (reverb.ring_cursor + ring_frames - delay_frames) % ring_frames;
                early += reverb.ring[(size_t)read_frame * MaxChannels + c] * reflection_levels[tap];
            }

            float late = 0.0f;
            for (ReverbComb& comb : reverb.combs[c]) {
                float delayed = comb.buffer[comb.cursor];
                comb.lowpass_in += comb.lowpass * (delayed - comb.lowpass_in);
                const uint32_t input_frame = (reverb.ring_cursor + ring_frames - reverb_delay_frames) % ring_frames;
                const float late_input = reverb.ring[(size_t)input_frame * MaxChannels + c];
                comb.buffer[comb.cursor] = late_input * room_gain + comb.lowpass_in * comb.feedback;
                comb.cursor = (comb.cursor + 1) % comb.active_length;
                late += delayed;
            }
            late /= ReverbCombCount;
            for (ReverbAllpass& allpass : reverb.allpasses[c]) {
                const float delayed = allpass.buffer[allpass.cursor];
                const float output = delayed - allpass_gain * late;
                allpass.buffer[allpass.cursor] = late + allpass_gain * output;
                allpass.cursor = (allpass.cursor + 1) % (uint32_t)allpass.buffer.size();
                late = output;
            }
            dst[(size_t)c * MaxGrainSamples + f] =
                reverb.dry * input + reverb.wet * (room_gain * reflection_gain * early + late_gain * late);
        }
        reverb.ring_cursor = (reverb.ring_cursor + 1) % ring_frames;
    }
}

static void ProcessCustomDelay(CustomDelay& d, uint32_t channels, const float* src, float* dst, uint32_t frames) {
    if (!d.active) {
        for (uint32_t c = 0; c < channels && src != dst; ++c)
            std::copy_n(src + (size_t)c * MaxGrainSamples, frames, dst + (size_t)c * MaxGrainSamples);
        return;
    }
    if (d.first) {
        d.dry_now = d.dry;
        d.wet_now = d.wet;
        d.first = false;
    }
    const float dry_step = (d.dry - d.dry_now) / (float)frames;
    const float wet_step = (d.wet - d.wet_now) / (float)frames;
    for (uint32_t c = 0; c < channels; ++c) {
        const float* in = src + (size_t)c * MaxGrainSamples;
        float* out = dst + (size_t)c * MaxGrainSamples;
        float dry = d.dry_now, wet = d.wet_now;
        if (c == LfeChannel || (d.mask >> c & 1)) { // no delayed part, but the dry level still applies
            for (uint32_t f = 0; f < frames; ++f) out[f] = in[f] * (dry += dry_step);
            continue;
        }
        float low = d.lowpass_state[c];
        uint32_t at = d.cursor;
        for (uint32_t f = 0; f < frames; ++f) {
            float delayed = 0.0f;
            for (uint32_t t = 0; t < d.num_taps; ++t) {
                const uint32_t tap = d.tap_frames[t];
                const uint32_t from = at >= tap ? at - tap : at + d.length - tap;
                delayed += d.tap_level[t] * d.line[(size_t)from * MaxChannels + c];
            }
            low = d.lowpass < 1.0f ? low + d.lowpass * (delayed - low) : delayed;
            const float x = in[f];
            d.line[(size_t)at * MaxChannels + c] = x * d.input[c] + low * d.feedback;
            out[f] = x * (dry += dry_step) + low * (wet += wet_step);
            if (++at == d.length) at = 0;
        }
        d.lowpass_state[c] = std::fabs(low) < 1e-20f ? 0.0f : low; // no denormals in a tail
    }
    d.cursor = (d.cursor + frames) % d.length;
    d.dry_now = d.dry;
    d.wet_now = d.wet;
}

static int16_t g_envelope_curves[6][257];
static bool g_envelope_curves_ready;

static void InitEnvelopeCurves() {
    if (g_envelope_curves_ready) return;
    constexpr double pi = 3.14159265358979323846;
    for (uint32_t i = 0; i <= 256; ++i) {
        const double x = (double)i / 256.0;
        const double values[] = {std::sin(pi * x / 2.0), 1.0 - std::cos(pi * x / 2.0),
                                 (std::pow(10.0, x) - 1.0) / 9.0, std::log10(1.0 + 9.0 * x),
                                 (1.0 - std::cos(pi * x)) / 2.0, std::acos(1.0 - 2.0 * x) / pi};
        for (uint32_t c = 0; c < 6; ++c) {
            const double scale = c == 2 || c == 3 || c == 4 ? 32768.0 : 32767.0;
            g_envelope_curves[c][i] = (int16_t)std::clamp(std::floor(values[c] * scale), 0.0, 32767.0);
        }
    }
    g_envelope_curves_ready = true;
}

static bool ProcessCustomEnvelope(CustomEnvelope& envelope, uint32_t channels, const float* src, float* dst,
                                  uint32_t frames) {
    if (envelope.first) {
        envelope.first = false;
        envelope.index = envelope.releasing ? envelope.forward : 0;
        envelope.elapsed = 0;
        envelope.start = envelope.height = envelope.forward ? 0.0f : 1.0f;
    }
    uint32_t frame = 0;
    bool finished = false;
    const uint32_t end = envelope.forward + (envelope.releasing ? envelope.release : 0);
    while (frame < frames) {
        if (envelope.index >= end) {
            finished = envelope.releasing || envelope.height == 0.0f;
            const float level = finished ? 0.0f : envelope.height;
            for (uint32_t c = 0; c < channels; ++c) {
                const float* in = src + (size_t)c * MaxGrainSamples;
                float* out = dst + (size_t)c * MaxGrainSamples;
                for (uint32_t f = frame; f < frames; ++f) out[f] = in[f] * level;
            }
            if (finished) envelope.height = 0.0f;
            break;
        }
        const OrbisNgs2EnvelopePoint& point = envelope.points[envelope.index];
        const uint32_t count = envelope.elapsed < point.duration
                                   ? std::min(frames - frame, point.duration - envelope.elapsed)
                                   : 0;
        if (count) {
            const float delta = point.height - envelope.start;
            if (point.curve == 0) {
                const float to = envelope.height + delta * (float)count / (float)point.duration;
                const float step = (to - envelope.height) / (float)count;
                for (uint32_t c = 0; c < channels; ++c) {
                    const float* in = src + (size_t)c * MaxGrainSamples;
                    float* out = dst + (size_t)c * MaxGrainSamples;
                    float levels[4] = {envelope.height, envelope.height + step,
                                       envelope.height + 2.0f * step, envelope.height + 3.0f * step};
                    for (uint32_t f = 0; f < count; ++f) {
                        const uint32_t lane = f & 3;
                        out[frame + f] = in[frame + f] * levels[lane];
                        levels[lane] += 4.0f * step;
                    }
                }
                envelope.height = to;
            } else {
                const uint32_t table = point.curve == 5 ? (delta > 0.0f ? 0 : 1) : point.curve + 1;
                const float step = 256.0f / (float)point.duration;
                float position = (float)envelope.elapsed * step;
                for (uint32_t f = 0; f < count; ++f) {
                    const uint32_t i = std::min((uint32_t)position, 255u);
                    const float fraction = position - (float)i;
                    const float curve = ((1.0f - fraction) * g_envelope_curves[table][i] +
                                         fraction * g_envelope_curves[table][i + 1]) / 32768.0f;
                    envelope.height = envelope.start + delta * curve;
                    for (uint32_t c = 0; c < channels; ++c) {
                        const float* in = src + (size_t)c * MaxGrainSamples;
                        float* out = dst + (size_t)c * MaxGrainSamples;
                        out[frame + f] = in[frame + f] * envelope.height;
                    }
                    position += step;
                }
            }
            frame += count;
            envelope.elapsed += count;
        }
        if (envelope.elapsed >= point.duration) {
            if (point.duration == 0) envelope.height = point.height;
            envelope.start = point.height;
            envelope.elapsed = 0;
            ++envelope.index;
        }
    }
    return finished;
}

// Renders a playing sampler voice; returns whether it was playing.
static uint32_t ProcessFx2(GuestContext* ctx, System& sys, Voice& voice, uint32_t module_index,
                           const float* source, float* dest, uint32_t input_channels, uint32_t output_channels,
                           uint32_t frames, std::unique_lock<std::mutex>& lock);

static bool RenderSampler(GuestContext* ctx, System& sys, Voice& v, uint32_t frames,
                          std::unique_lock<std::mutex>& lock, uint32_t* render_error) {
    Sampler& s = v.sampler;
    if ((v.state & (StatePlaying | StatePaused)) != StatePlaying) return false;
    if (v.custom_filters) {
        for (uint32_t m = 0; m < v.rack->num_custom_gains; ++m)
            if (v.rack->module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER && v.custom_filters[m].unsupported)
                return true;
    }
    const uint32_t channels = v.channels;
    const uint32_t system_rate = sys.option.sampleRate;
    const double step = (double)s.pitch * (double)(s.sample_rate ? s.sample_rate : system_rate) / (double)system_rate;
    Send sends[MaxPorts];
    const uint32_t num_sends = CollectSends(v, sends);
    if (v.custom_sampler_samples) {
        for (uint32_t c = 0; c < channels; ++c)
            std::fill_n(v.custom_sampler_samples + (size_t)c * MaxGrainSamples, frames, 0.0f);
    }
    float peak = 0.0f;
    for (uint32_t f = 0; f < frames; ++f) {
        // Decode ahead so the title sees consumed blocks in time to refill the stream.
        while (s.fifo_count <= FifoFrames - DecodeChunk && DecodeStep(ctx, v)) {
        }
        if (s.fifo_count == 0) break;
        const float* a = s.fifo + (size_t)s.fifo_read * MaxChannels;
        const float* b = s.fifo_count > 1 ? s.fifo + (size_t)((s.fifo_read + 1) % FifoFrames) * MaxChannels : a;
        const float t = (float)s.phase;
        float x[MaxChannels];
        for (uint32_t c = 0; c < channels; ++c) {
            x[c] = a[c] + (b[c] - a[c]) * t;
            peak = std::max(peak, std::fabs(x[c]));
        }
        if (v.custom_sampler_samples) {
            for (uint32_t c = 0; c < channels; ++c)
                v.custom_sampler_samples[(size_t)c * MaxGrainSamples + f] = x[c];
        } else {
            for (uint32_t k = 0; k < num_sends; ++k) {
                const Send& snd = sends[k];
                for (uint32_t o = 0; o < snd.out; ++o) {
                    float acc = 0.0f;
                    for (uint32_t c = 0; c < channels; ++c) acc += x[c] * snd.g[c][o];
                    if (s.trace_active) s.trace_send_peak = std::max(s.trace_send_peak, std::fabs(acc));
                    snd.input[(size_t)o * MaxGrainSamples + f] += acc;
                }
            }
        }
        s.phase += step;
        while (s.phase >= 1.0 && s.fifo_count) {
            s.phase -= 1.0;
            s.fifo_read = (s.fifo_read + 1) % FifoFrames;
            --s.fifo_count;
            ++s.decoded_samples;
        }
    }
    if (v.custom_sampler_samples) {
        uint32_t written = 1;
        bool has_fx2 = false;
        for (uint32_t m = 0; m < v.rack->num_custom_gains; ++m)
            has_fx2 |= v.rack->module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2;
        if (v.rack->num_custom_buffers == 1 && !v.custom_meters && !v.custom_filters &&
            !v.custom_distortions && !v.custom_envelopes && !has_fx2) {
            ProcessCustomGains(v, v.custom_sampler_samples, frames);
        } else {
            for (uint32_t m = 0; m < v.rack->num_custom_gains; ++m) {
                CustomGain& gain = v.custom_gains[m];
                const uint32_t source = v.rack->gain_source[m];
                const uint32_t dest = v.rack->gain_dest[m];
                float* in = v.custom_sampler_samples + (size_t)source * MaxChannels * MaxGrainSamples;
                float* out = v.custom_sampler_samples + (size_t)dest * MaxChannels * MaxGrainSamples;
                const bool fx2_active = v.rack->module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2 &&
                                        v.rack->fx2_modules[m].voices[v.voice_index].active;
                if (gain.configured || fx2_active) {
                    if (!(written & (1u << source))) {
                        for (uint32_t c = 0; c < channels; ++c)
                            std::fill_n(in + (size_t)c * MaxGrainSamples, frames, 0.0f);
                    }
                    if (v.rack->module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_PEAK_METER) {
                        if (!v.custom_meters) {
                            NGS2_WARN(4, "custom sampler voice 0x%llx: peak meter state is missing\n",
                                      (unsigned long long)v.handle);
                            return true;
                        }
                        ProcessCustomPeakMeter(v.custom_meters[m], v.rack->meter_blocks[m], channels, in, frames);
                    } else if (v.rack->module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER) {
                        if (!v.custom_filters) {
                            NGS2_WARN(4, "custom sampler voice 0x%llx: filter state is missing\n",
                                      (unsigned long long)v.handle);
                            return true;
                        }
                        ProcessCustomFilter(v.custom_filters[m], channels, in, out, frames);
                    } else if (v.rack->module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_DISTORTION) {
                        if (!v.custom_distortions) {
                            NGS2_WARN(4, "custom sampler voice 0x%llx: distortion state is missing\n",
                                      (unsigned long long)v.handle);
                            return true;
                        }
                        ProcessCustomDistortion(v.custom_distortions[m], channels, in, out, frames);
                    } else if (v.rack->module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_ENVELOPE) {
                        if (!v.custom_envelopes) {
                            NGS2_WARN(4, "custom sampler voice 0x%llx: envelope state is missing\n",
                                      (unsigned long long)v.handle);
                            return true;
                        }
                        v.envelope_finished |= ProcessCustomEnvelope(v.custom_envelopes[m], channels, in, out, frames);
                    } else if (v.rack->module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2) {
                        const uint32_t error = ProcessFx2(ctx, sys, v, m, in, out, channels, channels, frames, lock);
                        if (error) {
                            *render_error = error;
                            return true;
                        }
                    } else {
                        ProcessCustomGain(gain, channels, in, out, frames);
                    }
                    TraceModulePeak(v, m, out, frames);
                    written |= 1u << dest;
                } else if (dest != source && (written & (1u << source))) {
                    // The PS4 bypass copies the source but does not mark the destination as written.
                    for (uint32_t c = 0; c < channels; ++c)
                        std::copy_n(in + (size_t)c * MaxGrainSamples, frames, out + (size_t)c * MaxGrainSamples);
                    TraceModulePeak(v, m, out, frames);
                } else if (written & (1u << source)) {
                    TraceModulePeak(v, m, in, frames);
                }
            }
        }
        for (uint32_t k = 0; k < num_sends; ++k) {
            const Send& snd = sends[k];
            if (!(written & (1u << snd.source_buffer))) continue;
            const float* samples = v.custom_sampler_samples +
                                   (size_t)snd.source_buffer * MaxChannels * MaxGrainSamples;
            for (uint32_t o = 0; o < snd.out; ++o) {
                float* dst = snd.input + (size_t)o * MaxGrainSamples;
                for (uint32_t f = 0; f < frames; ++f) {
                    float acc = 0.0f;
                    for (uint32_t c = 0; c < channels; ++c)
                        acc += samples[(size_t)c * MaxGrainSamples + f] * snd.g[c][o];
                    if (s.trace_active) s.trace_send_peak = std::max(s.trace_send_peak, std::fabs(acc));
                    dst[f] += acc;
                }
            }
        }
    }
    s.peak = peak;
    if (s.trace_active) s.trace_source_peak = std::max(s.trace_source_peak, peak);
    if (v.envelope_finished) {
        EndVoice(v);
    } else if (s.fifo_count == 0 && s.count == 0) {
        if (s.ended) {
            EndVoice(v);
        } else if (!(v.state & StateEmpty)) { // a stream ran dry: its next data comes late
            v.state |= StateEmpty;
            TraceSampler(v, "empty");
            ++g_ngs2.perf.total.voice_underruns;
            ++g_ngs2.perf.voice_underruns;
        }
    }
    return true;
}

// ---- Mixer voices ----

static void ProcessUserFx(GuestContext* ctx, System& sys, Voice& v, uint32_t frames);

static uint32_t SendMixer(GuestContext* ctx, System& sys, Voice& v, uint32_t frames,
                          std::unique_lock<std::mutex>& lock) {
    if (v.user_fx && !(v.state & StatePaused)) ProcessUserFx(ctx, sys, v, frames);
    if (v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER &&
        (!v.custom_mixer_ready || (v.state & (StatePlaying | StatePaused)) != StatePlaying)) return 0;
    if (v.rack->has_custom_filters && !v.custom_filters) {
        NGS2_WARN(4, "custom submixer voice 0x%llx: filter state is missing\n", (unsigned long long)v.handle);
        return 0;
    }
    if (v.custom_filters) {
        for (uint32_t m = 0; m < v.rack->num_custom_gains; ++m)
            if (v.rack->module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER && v.custom_filters[m].unsupported)
                return 0;
    }
    for (uint32_t m = 0; m < v.rack->num_custom_gains; ++m) {
        const float* src = v.input + (size_t)v.rack->gain_source[m] * MaxChannels * MaxGrainSamples;
        float* dst = v.input + (size_t)v.rack->gain_dest[m] * MaxChannels * MaxGrainSamples;
        const uint8_t module_id = v.rack->module_id[m];
        if (module_id == ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER) {
            if (v.custom_gains[m].configured) {
                ProcessCustomFilter(v.custom_filters[m], v.channels, src, dst, frames);
            } else if (src != dst) {
                for (uint32_t c = 0; c < v.channels; ++c)
                    std::copy_n(src + (size_t)c * MaxGrainSamples, frames, dst + (size_t)c * MaxGrainSamples);
            }
        } else if (module_id == ORBIS_NGS2_CUSTOM_MODULE_ID_REVERB) {
            ProcessCustomReverb(v.custom_reverbs[m], v.channels, sys.option.sampleRate, src, dst, frames);
        } else if (module_id == ORBIS_NGS2_CUSTOM_MODULE_ID_DELAY) {
            ProcessCustomDelay(v.custom_delays[m], v.channels, src, dst, frames);
        } else if (module_id == ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2) {
            const Fx2VoiceRuntime& fx = v.rack->fx2_modules[m].voices[v.voice_index];
            if (fx.active) {
                if (const uint32_t error = ProcessFx2(ctx, sys, v, m, src, dst,
                                                      v.input_channels, v.channels, frames, lock)) {
                    return error;
                }
            } else if (src != dst) {
                for (uint32_t c = 0; c < v.channels; ++c)
                    std::copy_n(src + (size_t)c * MaxGrainSamples, frames, dst + (size_t)c * MaxGrainSamples);
            }
        } else {
            ProcessCustomGain(v.custom_gains[m], v.channels, src, dst, frames);
        }
    }
    Send sends[MaxPorts];
    const uint32_t num_sends = CollectSends(v, sends);
    for (uint32_t k = 0; k < num_sends; ++k) {
        const Send& snd = sends[k];
        for (uint32_t o = 0; o < snd.out; ++o) {
            float* dst = snd.input + (size_t)o * MaxGrainSamples;
            for (uint32_t c = 0; c < v.channels; ++c) {
                const float g = snd.g[c][o];
                if (g == 0.0f) continue;
                const float* src = v.input + (size_t)snd.source_buffer * MaxChannels * MaxGrainSamples +
                                   (size_t)c * MaxGrainSamples;
                for (uint32_t f = 0; f < frames; ++f) dst[f] += src[f] * g;
            }
        }
    }
    return 0;
}

// The mastering voice's inputs through its gain and limiter, added to its render buffer.
static void WriteMastering(GuestContext* ctx, Voice& v, const OrbisNgs2RenderBufferInfo* bufs, uint32_t num_bufs,
                           uint32_t frames) {
    if (v.output >= num_bufs || !bufs[v.output].buffer) {
        NGS2_WARN(8, "mastering voice 0x%llx: output %u has no render buffer (%u given)\n",
                  (unsigned long long)v.handle, v.output, num_bufs);
        return;
    }
    const OrbisNgs2RenderBufferInfo& b = bufs[v.output];
    const uint32_t channels = std::min(v.channels, b.numChannels);
    float level[MaxChannels];
    float peak = 0.0f;
    for (uint32_t c = 0; c < v.channels; ++c) {
        level[c] = c == LfeChannel ? v.lfe_level : v.fbw_level;
        const float* in = v.input + (size_t)c * MaxGrainSamples;
        for (uint32_t f = 0; f < frames; ++f) peak = std::max(peak, std::fabs(in[f] * level[c]));
    }
    // Limiter: a render whose peak passes the threshold is brought under it, the gain ramping
    // across the render (no clicks); the gain recovers by 5% of the way to 1 per render.
    float from = v.limiter_gain, to = 1.0f;
    if (v.limiter) {
        to = std::min(1.0f, from + (1.0f - from) * 0.05f);
        if (peak * to > v.limiter_threshold) to = v.limiter_threshold / peak;
    } else {
        from = 1.0f;
    }
    v.limiter_gain = to;
    uint8_t* dst = ctx->mem_base + b.buffer; // checked by the render
    for (uint32_t f = 0; f < frames; ++f) {
        const float k = from + (to - from) * (float)(f + 1) / (float)frames;
        for (uint32_t c = 0; c < channels; ++c) {
            const float x = v.input[(size_t)c * MaxGrainSamples + f] * level[c] * k;
            const size_t i = (size_t)f * b.numChannels + c;
            if (b.waveformType == ORBIS_NGS2_WAVEFORM_TYPE_PCM_F32L) {
                float y;
                memcpy(&y, dst + i * 4, 4);
                y += x;
                memcpy(dst + i * 4, &y, 4);
            } else {
                int16_t y;
                memcpy(&y, dst + i * 2, 2);
                const float sum = std::clamp((float)y + x * 32767.0f, -32768.0f, 32767.0f);
                y = (int16_t)std::lrintf(sum);
                memcpy(dst + i * 2, &y, 2);
            }
        }
    }
}

// Checks the render buffers and clears them. Returns 0 or the ORBIS_NGS2_ERROR code.
static uint32_t PrepareRenderBuffers(GuestContext* ctx, const OrbisNgs2RenderBufferInfo* bufs, uint32_t n,
                                     uint32_t frames) {
    for (uint32_t i = 0; i < n; ++i) {
        const OrbisNgs2RenderBufferInfo& b = bufs[i];
        if (!b.buffer) continue;
        uint32_t bytes;
        if (b.waveformType == ORBIS_NGS2_WAVEFORM_TYPE_PCM_F32L) bytes = 4;
        else if (b.waveformType == ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L) bytes = 2;
        else {
            NGS2_WARN(8, "render buffer %u: waveform type 0x%x is not supported\n", i, b.waveformType);
            return ORBIS_NGS2_ERROR_INVALID_BUFFER_INFO;
        }
        if (b.numChannels == 0 || b.numChannels > MaxChannels) return ORBIS_NGS2_ERROR_INVALID_NUM_CHANNELS;
        if (b.bufferSize < (uint64_t)frames * b.numChannels * bytes) {
            NGS2_WARN(8, "render buffer %u: %llu bytes, %u samples of %u channels need %llu\n", i,
                      (unsigned long long)b.bufferSize, frames, b.numChannels,
                      (unsigned long long)frames * b.numChannels * bytes);
            return ORBIS_NGS2_ERROR_INVALID_BUFFER_SIZE;
        }
        uint8_t* dst = GuestRange(ctx, b.buffer, b.bufferSize);
        if (!dst) return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
        memset(dst, 0, b.bufferSize);
    }
    return 0;
}

static uint32_t Render(GuestContext* ctx, System& sys, const OrbisNgs2RenderBufferInfo* bufs, uint32_t num_bufs,
                       std::unique_lock<std::mutex>& lock) {
    const uint32_t frames = sys.option.numGrainSamples;
    for (Rack* r : sys.racks) {
        if (r->kind == RackKind::Sampler || r->kind == RackKind::Unknown) continue;
        for (Voice& v : r->voices) {
            // Sends and the mastering write only touch the voice's channels.
            for (uint32_t b = 0; b < r->num_custom_buffers; ++b)
                for (uint32_t c = 0; c < v.channels; ++c)
                    memset(v.input + ((size_t)b * MaxChannels + c) * MaxGrainSamples, 0, frames * sizeof(float));
            v.pending = 0;
        }
    }
    for (Rack* r : sys.racks) {
        if (r->kind != RackKind::Submixer) continue;
        for (Voice& v : r->voices) {
            for (const Port& port : v.ports) {
                if (port.dest && port.dest->rack->kind == RackKind::Submixer) ++port.dest->pending;
            }
        }
    }
    uint32_t playing = 0;
    for (Rack* r : sys.racks) {
        if (r->kind != RackKind::Sampler) continue;
        for (Voice& v : r->voices) {
            uint32_t render_error = 0;
            playing += RenderSampler(ctx, sys, v, frames, lock, &render_error) ? 1 : 0;
            if (render_error) return render_error;
        }
    }
    g_ngs2.perf.playing_max = std::max(g_ngs2.perf.playing_max, playing);
    // Submixers send once everything feeding them is in.
    bool waiting = false;
    for (uint32_t pass = 0; pass < MaxMixerPasses; ++pass) {
        bool progress = false;
        waiting = false;
        for (Rack* r : sys.racks) {
            if (r->kind != RackKind::Submixer) continue;
            for (Voice& v : r->voices) {
                if (v.pending < 0) continue;
                if (v.pending > 0) {
                    waiting = true;
                    continue;
                }
                v.pending = -1;
                progress = true;
                if (const uint32_t error = SendMixer(ctx, sys, v, frames, lock)) return error;
                for (const Port& port : v.ports) {
                    if (port.dest && port.dest->rack->kind == RackKind::Submixer) --port.dest->pending;
                }
            }
        }
        if (!waiting || !progress) break;
    }
    if (waiting) NGS2_WARN(4, "system 0x%llx: submixer patches form a cycle; those submixers are silent\n",
                           (unsigned long long)sys.handle);
    for (Rack* r : sys.racks) {
        if (r->kind != RackKind::Mastering) continue;
        for (Voice& v : r->voices) WriteMastering(ctx, v, bufs, num_bufs, frames);
    }
    return 0;
}

// ---- Voice control ----

template <typename T>
static bool ReadParam(const uint8_t* p, uint16_t size, T* out) {
    if (size < sizeof(T)) {
        NGS2_WARN(16, "param 0x%x: size %u, expected %zu\n", ((const OrbisNgs2VoiceParamHeader*)p)->id, size,
                  sizeof(T));
        return false;
    }
    memcpy(out, p, sizeof(T));
    return true;
}

static void WarnUnknownParam(const Voice& v, uint32_t id) {
    static uint32_t seen[64];
    static uint32_t num_seen;
    for (uint32_t i = 0; i < num_seen; ++i) {
        if (seen[i] == id) return;
    }
    if (num_seen == 64) return;
    seen[num_seen++] = id;
    fprintf(stderr, "[ngs2] rack 0x%x voice param 0x%x is not modelled; ignored\n", v.rack->rack_id, id);
}

static uint32_t ApplyCustomGainParam(Voice& v, const uint8_t* p, uint32_t id, uint16_t size) {
    const uint32_t index = id & 0x1f;
    if ((id & 0xe0) != 0 || index >= v.rack->num_custom_gains ||
        v.rack->module_id[index] != ORBIS_NGS2_CUSTOM_MODULE_ID_GAIN) {
        NGS2_WARN(16, "custom voice 0x%llx: invalid gain parameter 0x%x\n",
                  (unsigned long long)v.handle, id);
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
    }
    if (size != sizeof(OrbisNgs2CustomVoiceGainParam)) {
        NGS2_WARN(16, "custom voice 0x%llx: gain parameter size %u, expected %zu\n",
                  (unsigned long long)v.handle, size, sizeof(OrbisNgs2CustomVoiceGainParam));
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    }
    OrbisNgs2CustomVoiceGainParam param;
    memcpy(&param, p, sizeof(param));
    for (uint32_t c = 0; c < MaxChannels; ++c)
        v.custom_gains[index].target[c] = std::clamp(param.levels[c], -32.0f, 32.0f);
    v.custom_gains[index].configured = true;
    return 0;
}

static uint32_t ApplyCustomPeakMeterParam(Voice& v, uint8_t* p, uint32_t id, uint16_t size) {
    const uint32_t index = id & 0x1f;
    if ((id & 0xe0) != 0 || index >= v.rack->num_custom_gains ||
        v.rack->module_id[index] != ORBIS_NGS2_CUSTOM_MODULE_ID_PEAK_METER) {
        NGS2_WARN(16, "custom voice 0x%llx: invalid peak meter parameter 0x%x\n",
                  (unsigned long long)v.handle, id);
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
    }
    if (size != sizeof(OrbisNgs2CustomVoicePeakMeterParam)) {
        NGS2_WARN(16, "custom voice 0x%llx: peak meter parameter size %u, expected %zu\n",
                  (unsigned long long)v.handle, size, sizeof(OrbisNgs2CustomVoicePeakMeterParam));
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    }
    OrbisNgs2CustomVoicePeakMeterParam param;
    memcpy(&param, p, sizeof(param));
    CustomPeakMeter& meter = v.custom_meters[index];
    if (id & 0x8000) {
        param.enableFlag = meter.mode;
        param.reserved = 0;
        memcpy(p, &param, sizeof(param));
    } else {
        if (param.enableFlag > 2) {
            NGS2_WARN(16, "custom voice 0x%llx: invalid peak meter mode %u\n",
                      (unsigned long long)v.handle, param.enableFlag);
            return ORBIS_NGS2_ERROR_INVALID_PEAKMETER_FLAG;
        }
        meter.mode = param.enableFlag;
        v.custom_gains[index].configured = true;
    }
    return 0;
}

static uint32_t ApplyCustomEnvelopeParam(GuestContext* ctx, Voice& v, uint8_t* p, uint32_t id, uint16_t size) {
    const uint32_t index = id & 0x1f;
    if ((id & 0xe0) != 0 || index >= v.rack->num_custom_gains ||
        v.rack->module_id[index] != ORBIS_NGS2_CUSTOM_MODULE_ID_ENVELOPE) {
        NGS2_WARN(16, "custom voice 0x%llx: invalid envelope parameter 0x%x\n",
                  (unsigned long long)v.handle, id);
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
    }
    if (size != sizeof(OrbisNgs2CustomVoiceEnvelopeParam)) {
        NGS2_WARN(16, "custom voice 0x%llx: envelope parameter size %u, expected %zu\n",
                  (unsigned long long)v.handle, size, sizeof(OrbisNgs2CustomVoiceEnvelopeParam));
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    }
    OrbisNgs2CustomVoiceEnvelopeParam param;
    memcpy(&param, p, sizeof(param));
    CustomEnvelope& envelope = v.custom_envelopes[index];
    if (id & 0x8000) {
        const uint32_t count = envelope.forward + envelope.release;
        if (param.points && count) {
            uint8_t* dst = GuestRange(ctx, param.points, (uint64_t)count * sizeof(OrbisNgs2EnvelopePoint));
            if (!dst) {
                NGS2_WARN(16, "custom voice 0x%llx: invalid envelope query point address\n",
                          (unsigned long long)v.handle);
                return ORBIS_NGS2_ERROR_INVALID_ENVELOPE_POINT_ADDRESS;
            }
            memcpy(dst, envelope.points, (size_t)count * sizeof(OrbisNgs2EnvelopePoint));
        }
        param.numForwardPoints = envelope.forward;
        param.numReleasePoints = envelope.release;
        memcpy(p, &param, sizeof(param));
        return 0;
    }
    const uint64_t count = (uint64_t)param.numForwardPoints + param.numReleasePoints;
    if (count > v.rack->envelope_max_points[index]) {
        NGS2_WARN(16, "custom voice 0x%llx: too many envelope points (%llu)\n",
                  (unsigned long long)v.handle, (unsigned long long)count);
        return ORBIS_NGS2_ERROR_INVALID_NUM_ENVELOPE_POINTS;
    }
    const uint8_t* data = count ? GuestRange(ctx, param.points, count * sizeof(OrbisNgs2EnvelopePoint)) : nullptr;
    if (count && !data) {
        NGS2_WARN(16, "custom voice 0x%llx: invalid envelope point address\n", (unsigned long long)v.handle);
        return ORBIS_NGS2_ERROR_INVALID_ENVELOPE_POINT_ADDRESS;
    }
    OrbisNgs2EnvelopePoint points[MaxEnvelopePoints];
    if (count) memcpy(points, data, (size_t)count * sizeof(points[0]));
    for (uint32_t i = 0; i < count; ++i) {
        if (points[i].curve > 5 || !std::isfinite(points[i].height)) {
            NGS2_WARN(16, "custom voice 0x%llx: invalid envelope point %u\n", (unsigned long long)v.handle, i);
            return ORBIS_NGS2_ERROR_INVALID_ENVELOPE_CURVE;
        }
        points[i].height = std::clamp(points[i].height, 0.0f, 1.0f);
    }
    if (count) std::copy_n(points, (size_t)count, envelope.points);
    envelope.forward = param.numForwardPoints;
    envelope.release = param.numReleasePoints;
    v.custom_gains[index].configured = true;
    if (SamplerTraceEnabled()) {
        fprintf(stderr, "[ngs2-trace] voice 0x%llx envelope %u: forward=%u release=%u\n",
                (unsigned long long)v.handle, index, envelope.forward, envelope.release);
        for (uint32_t i = 0; i < count; ++i)
            fprintf(stderr, "[ngs2-trace]   point %u curve=%u duration=%u height=%.7g\n",
                    i, points[i].curve, points[i].duration, (double)points[i].height);
    }
    return 0;
}

static uint32_t ApplyCustomDistortionParam(Voice& v, uint8_t* p, uint32_t id, uint16_t size) {
    const uint32_t index = id & 0x1f;
    if ((id & 0xe0) != 0 || index >= v.rack->num_custom_gains ||
        v.rack->module_id[index] != ORBIS_NGS2_CUSTOM_MODULE_ID_DISTORTION) {
        NGS2_WARN(16, "custom voice 0x%llx: invalid distortion parameter 0x%x\n",
                  (unsigned long long)v.handle, id);
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
    }
    if (size != sizeof(OrbisNgs2CustomVoiceDistortionParam)) {
        NGS2_WARN(16, "custom voice 0x%llx: distortion parameter size %u, expected %zu\n",
                  (unsigned long long)v.handle, size, sizeof(OrbisNgs2CustomVoiceDistortionParam));
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    }
    OrbisNgs2CustomVoiceDistortionParam param;
    memcpy(&param, p, sizeof(param));
    CustomDistortion& distortion = v.custom_distortions[index];
    if (id & 0x8000) {
        param.flags = distortion.flags;
        param.a = distortion.a;
        param.b = distortion.b;
        param.clip = distortion.clip;
        param.gate = distortion.gate;
        param.wetLevel = distortion.wet;
        param.dryLevel = distortion.dry;
        memcpy(p, &param, sizeof(param));
    } else {
        distortion.flags = param.flags & 1;
        distortion.a = std::clamp(param.a, 0.0f, 10.0f);
        distortion.b = std::clamp(param.b, 0.0f, 10.0f);
        distortion.clip = std::clamp(param.clip, 0.0f, 1.0f);
        distortion.gate = std::clamp(param.gate, 0.0f, 1.0f);
        distortion.wet = std::clamp(param.wetLevel, 0.0f, 32.0f);
        distortion.dry = std::clamp(param.dryLevel, 0.0f, 32.0f);
        v.custom_gains[index].configured = true;
    }
    return 0;
}

static uint32_t ApplyCustomFilterParam(Voice& v, uint8_t* p, uint32_t id, uint16_t size) {
    const uint32_t index = id & 0x1f;
    if ((id & 0xe0) != 0 || index >= v.rack->num_custom_gains ||
        v.rack->module_id[index] != ORBIS_NGS2_CUSTOM_MODULE_ID_FILTER) {
        NGS2_WARN(16, "custom voice 0x%llx: invalid filter parameter 0x%x\n",
                  (unsigned long long)v.handle, id);
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
    }
    if (size != sizeof(OrbisNgs2CustomVoiceFilterParam)) {
        NGS2_WARN(16, "custom voice 0x%llx: filter parameter size %u, expected %zu\n",
                  (unsigned long long)v.handle, size, sizeof(OrbisNgs2CustomVoiceFilterParam));
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    }
    OrbisNgs2CustomVoiceFilterParam param;
    memcpy(&param, p, sizeof(param));
    CustomFilter& filter = v.custom_filters[index];
    if (id & 0x8000) {
        param.type = filter.type;
        param.channelMask = filter.channel_mask;
        std::copy_n(filter.params, 5, param.coefficients);
        param.reserved = 0;
        memcpy(p, &param, sizeof(param));
    } else {
        const uint32_t type = param.type & 0xff;
        if (type > ORBIS_NGS2_CUSTOM_FILTER_TYPE_HIGHPASS_FIRST_ORDER &&
            type != ORBIS_NGS2_CUSTOM_FILTER_TYPE_DIRECT) {
            filter.unsupported = true;
            NGS2_WARN(16, "custom voice 0x%llx: filter type 0x%x is not modelled; voice is silent\n",
                      (unsigned long long)v.handle, type);
            return ORBIS_NGS2_ERROR_FAIL;
        }
        const bool frequency_filter = type >= ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOWPASS &&
                                      type <= ORBIS_NGS2_CUSTOM_FILTER_TYPE_HIGHPASS_FIRST_ORDER;
        if (frequency_filter &&
            (!std::isfinite(param.coefficients[0]) ||
             (type <= ORBIS_NGS2_CUSTOM_FILTER_TYPE_PEAK && !std::isfinite(param.coefficients[1])) ||
             (type >= ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOW_SHELF &&
              type <= ORBIS_NGS2_CUSTOM_FILTER_TYPE_PEAK && !std::isfinite(param.coefficients[2])))) {
            filter.unsupported = true;
            NGS2_WARN(16, "custom voice 0x%llx: non-finite filter frequency or Q; voice is silent\n",
                      (unsigned long long)v.handle);
            return ORBIS_NGS2_ERROR_FAIL;
        }
        filter.type = type;
        filter.channel_mask = param.channelMask & 0xff;
        std::copy_n(param.coefficients, 5, filter.params);
        if (frequency_filter) {
            const float frequency = std::clamp(param.coefficients[0] / (float)v.rack->sample_rate, 0.001f, 0.499f);
            const float angle = frequency * 6.2831854820251465f;
            const float sine = std::sin(angle);
            const float cosine = std::cos(angle);
            if (type >= ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOWPASS_FIRST_ORDER) {
                const float denominator = 1.0f + cosine + sine;
                const float numerator = type == ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOWPASS_FIRST_ORDER
                                            ? sine : 1.0f + cosine;
                const float gain = numerator / denominator;
                filter.coefficients[0] = gain;
                filter.coefficients[1] = type == ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOWPASS_FIRST_ORDER ? gain : -gain;
                filter.coefficients[2] = 0.0f;
                filter.coefficients[3] = (1.0f + cosine - sine) / denominator;
                filter.coefficients[4] = 0.0f;
                filter.unsupported = false;
                v.custom_gains[index].configured = true;
                return 0;
            }
            const float q = std::clamp(param.coefficients[1], 0.0001f, 32.0f);
            const float alpha = sine / (2.0f * q);
            float b0 = 0.0f, b1 = 0.0f, b2 = 0.0f;
            float a0 = 1.0f + alpha, a1 = -2.0f * cosine, a2 = 1.0f - alpha;
            switch (type) {
            case ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOWPASS:
                b1 = 1.0f - cosine;
                b0 = b2 = b1 * 0.5f;
                break;
            case ORBIS_NGS2_CUSTOM_FILTER_TYPE_HIGHPASS:
                b1 = -(1.0f + cosine);
                b0 = b2 = -b1 * 0.5f;
                break;
            case ORBIS_NGS2_CUSTOM_FILTER_TYPE_BANDPASS:
                b0 = sine * 0.5f;
                b2 = -b0;
                break;
            case ORBIS_NGS2_CUSTOM_FILTER_TYPE_BANDPASS_PEAK:
                b0 = alpha;
                b2 = -b0;
                break;
            case ORBIS_NGS2_CUSTOM_FILTER_TYPE_NOTCH:
                b0 = b2 = 1.0f;
                b1 = -2.0f * cosine;
                break;
            case ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOW_SHELF:
            case ORBIS_NGS2_CUSTOM_FILTER_TYPE_HIGH_SHELF: {
                const float amplitude = std::sqrt(std::max(param.coefficients[2], 0.0001f));
                const float width = std::sqrt(amplitude) * sine / q;
                const float plus = amplitude + 1.0f, minus = amplitude - 1.0f;
                if (type == ORBIS_NGS2_CUSTOM_FILTER_TYPE_LOW_SHELF) {
                    b0 = amplitude * (plus - minus * cosine + width);
                    b1 = 2.0f * amplitude * (minus - plus * cosine);
                    b2 = amplitude * (plus - minus * cosine - width);
                    a0 = plus + minus * cosine + width;
                    a1 = -2.0f * (minus + plus * cosine);
                    a2 = plus + minus * cosine - width;
                } else {
                    b0 = amplitude * (plus + minus * cosine + width);
                    b1 = -2.0f * amplitude * (minus + plus * cosine);
                    b2 = amplitude * (plus + minus * cosine - width);
                    a0 = plus - minus * cosine + width;
                    a1 = 2.0f * (minus - plus * cosine);
                    a2 = plus - minus * cosine - width;
                }
                break;
            }
            case ORBIS_NGS2_CUSTOM_FILTER_TYPE_PEAK: {
                const float amplitude = std::sqrt(std::max(param.coefficients[2], 0.0001f));
                b0 = 1.0f + alpha * amplitude;
                b1 = -2.0f * cosine;
                b2 = 1.0f - alpha * amplitude;
                a0 = 1.0f + alpha / amplitude;
                a2 = 1.0f - alpha / amplitude;
                break;
            }
            }
            const float scale = 1.0f / a0;
            filter.coefficients[0] = b0 * scale;
            filter.coefficients[1] = b1 * scale;
            filter.coefficients[2] = b2 * scale;
            filter.coefficients[3] = -a1 * scale;
            filter.coefficients[4] = -a2 * scale;
        } else {
            std::copy_n(param.coefficients, 5, filter.coefficients);
        }
        filter.unsupported = false;
        v.custom_gains[index].configured = true;
    }
    return 0;
}

// The voice a patch leads to: a voice handle, or a rack handle for its first voice.
static Voice* PatchDestination(OrbisNgs2Handle h) {
    auto vit = g_ngs2.voices.find(h);
    if (vit != g_ngs2.voices.end()) return vit->second;
    auto rit = g_ngs2.racks.find(h);
    if (rit != g_ngs2.racks.end() && !rit->second.voices.empty()) return &rit->second.voices[0];
    return nullptr;
}

static uint32_t ApplyCustomReverbParam(Voice& v, uint8_t* p, uint32_t id, uint16_t size) {
    const uint32_t index = id & 0x1f;
    if ((id & 0xe0) != 0 || index >= v.rack->num_custom_gains ||
        v.rack->module_id[index] != ORBIS_NGS2_CUSTOM_MODULE_ID_REVERB) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
    }
    if (size != sizeof(OrbisNgs2CustomVoiceReverbParam)) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    }
    OrbisNgs2CustomVoiceReverbParam param{};
    memcpy(&param, p, sizeof(param));
    CustomReverb& reverb = v.custom_reverbs[index];
    if (id & 0x8000) {
        param.reverb = reverb.params;
        memcpy(p, &param, sizeof(param));
        return 0;
    }
    if (!std::isfinite(param.reverb.wet) || !std::isfinite(param.reverb.dry) ||
        !std::isfinite(param.reverb.decayTime) || !std::isfinite(param.reverb.decayHfRatio) ||
        !std::isfinite(param.reverb.reflectionsDelay) || !std::isfinite(param.reverb.reverbDelay) ||
        !std::isfinite(param.reverb.diffusion) || !std::isfinite(param.reverb.density) ||
        !std::isfinite(param.reverb.hfReference)) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    }
    if (param.reverb.decayTime <= 0.0f || param.reverb.decayHfRatio <= 0.0f) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    }
    reverb.params = param.reverb;
    reverb.params.room = std::clamp(reverb.params.room, -10000, 0);
    reverb.params.roomHf = std::clamp(reverb.params.roomHf, -10000, 0);
    reverb.params.reflections = std::clamp(reverb.params.reflections, -10000, 1000);
    reverb.params.reverb = std::clamp(reverb.params.reverb, -10000, 2000);
    reverb.wet = std::clamp(param.reverb.wet, 0.0f, 1.0f);
    reverb.dry = std::clamp(param.reverb.dry, 0.0f, 1.0f);
    reverb.params.wet = reverb.wet;
    reverb.params.dry = reverb.dry;
    reverb.params.decayTime = std::clamp(param.reverb.decayTime, 0.1f, 20.0f);
    reverb.params.decayHfRatio = std::clamp(param.reverb.decayHfRatio, 0.1f, 2.0f);
    reverb.params.reflectionsDelay = std::clamp(param.reverb.reflectionsDelay, 0.0f, 0.3f);
    reverb.params.reverbDelay = std::clamp(param.reverb.reverbDelay, 0.0f, 0.1f);
    reverb.params.diffusion = std::clamp(param.reverb.diffusion, 0.0f, 100.0f);
    reverb.params.density = std::clamp(param.reverb.density, 0.0f, 100.0f);
    reverb.params.hfReference = std::clamp(param.reverb.hfReference, 20.0f, 20000.0f);
    const float room_hf_gain = MillibelGain(reverb.params.roomHf);
    const float cutoff = std::clamp(reverb.params.hfReference * reverb.params.decayHfRatio * room_hf_gain,
                                    20.0f, 0.49f * (float)v.rack->sample_rate);
    const float lowpass = 1.0f - std::exp(-6.28318530718f * cutoff / (float)v.rack->sample_rate);
    constexpr float comb_delays[ReverbCombCount] = {0.0297f, 0.0371f, 0.0411f, 0.0437f,
                                                    0.0473f, 0.0531f, 0.0599f, 0.0677f};
    const float density = 0.5f + reverb.params.density / 100.0f;
    for (auto& channel_combs : reverb.combs) {
        for (uint32_t i = 0; i < ReverbCombCount; ++i) {
            ReverbComb& comb = channel_combs[i];
            const uint32_t base_length = std::max(1u, (uint32_t)std::lrintf(comb_delays[i] * v.rack->sample_rate));
            comb.active_length = std::min((uint32_t)comb.buffer.size(),
                                          std::max(1u, (uint32_t)std::lrintf(base_length * density)));
            comb.cursor %= comb.active_length;
            const float delay = (float)comb.active_length / (float)v.rack->sample_rate;
            comb.feedback = std::pow(10.0f, -3.0f * delay / reverb.params.decayTime);
            comb.lowpass = lowpass;
        }
    }
    reverb.active = true;
    reverb.reset = true;
    return 0;
}

static uint32_t ApplyCustomDelayParam(Voice& v, uint8_t* p, uint32_t id, uint16_t size) {
    const uint32_t index = id & 0x1f;
    if ((id & 0xe0) != 0 || index >= v.rack->num_custom_gains ||
        v.rack->module_id[index] != ORBIS_NGS2_CUSTOM_MODULE_ID_DELAY) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
    }
    if (size != sizeof(OrbisNgs2CustomVoiceDelayParam)) return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    CustomDelay& d = v.custom_delays[index];
    OrbisNgs2CustomVoiceDelayParam param;
    memcpy(&param, p, sizeof(param));
    if (id & 0x8000) {
        const OrbisNgs2VoiceParamHeader header = param.header;
        param = d.params;
        param.header = header;
        memcpy(p, &param, sizeof(param));
        return 0;
    }
    param.numTaps = std::min(param.numTaps, (uint32_t)ORBIS_NGS2_CUSTOM_DELAY_MAX_TAPS);
    bool finite = std::isfinite(param.dryLevel) && std::isfinite(param.wetLevel) && std::isfinite(param.inputLevel) &&
                  std::isfinite(param.feedbackLevel) && std::isfinite(param.lowpassFc);
    for (uint32_t t = 0; t < param.numTaps; ++t)
        finite = finite && std::isfinite(param.taps[t].level) && std::isfinite(param.taps[t].delayTime);
    const bool mix = param.flags & ORBIS_NGS2_CUSTOM_DELAY_FLAG_INPUT_MIX;
    for (uint32_t c = 0; mix && c < MaxChannels; ++c) finite = finite && std::isfinite(param.inputMixLevels[c]);
    if (!finite) {
        NGS2_WARN(16, "custom voice 0x%llx: delay parameter with a level or time that is not a number; kept the last one\n",
                  (unsigned long long)v.handle);
        return ORBIS_NGS2_ERROR_FAIL;
    }

    const auto level = [](float x) { return std::clamp(x, -1.0f, 1.0f); };
    const float rate = (float)v.rack->sample_rate;
    d.params = param;
    d.dry = level(param.inputLevel) * level(param.dryLevel);
    d.wet = level(param.inputLevel) * level(param.wetLevel);
    d.mask = param.channelMask;
    d.num_taps = param.numTaps;
    uint32_t longest = 1;
    float levels = 0.0f;
    for (uint32_t t = 0; t < d.num_taps; ++t) {
        const float ms = std::clamp(param.taps[t].delayTime, 0.0f, 20000.0f);
        d.tap_frames[t] = std::max(1u, (uint32_t)std::lrintf(ms * 0.001f * rate));
        d.tap_level[t] = level(param.taps[t].level);
        longest = std::max(longest, d.tap_frames[t]);
        levels += std::fabs(d.tap_level[t]);
    }
    // All the taps feed the line: above a loop gain of 1 the echo would grow without end.
    d.feedback = level(param.feedbackLevel);
    if (std::fabs(d.feedback) * levels > 0.99f) d.feedback = std::copysign(0.99f / levels, d.feedback);
    d.lowpass = (param.flags & ORBIS_NGS2_CUSTOM_DELAY_FLAG_LOWPASS) && param.lowpassFc > 0.0f &&
                        param.lowpassFc < 0.5f * rate
                    ? 1.0f - std::exp(-6.28318530718f * param.lowpassFc / rate)
                    : 1.0f;
    for (uint32_t c = 0; c < MaxChannels; ++c) d.input[c] = mix ? level(param.inputMixLevels[c]) : 1.0f;
    if (longest >= d.length) {
        // A longer line keeps what the old one holds, oldest first: echoes already on their way go on.
        const uint32_t new_length = longest + 1;
        std::vector<float> grown((size_t)new_length * MaxChannels, 0.0f);
        for (uint32_t i = 0; i < d.length; ++i) {
            const uint32_t from = (d.cursor + i) % d.length;
            std::copy_n(&d.line[(size_t)from * MaxChannels], MaxChannels, &grown[(size_t)i * MaxChannels]);
        }
        d.cursor = d.length % new_length;
        d.length = new_length;
        d.line.swap(grown);
    }
    d.active = true;

    char line[512];
    int n = snprintf(line, sizeof(line),
                     "delay: dry %.3f wet %.3f input %.3f feedback %.3f lowpass %.0f Hz mask 0x%x flags 0x%x, %u taps:",
                     (double)param.dryLevel, (double)param.wetLevel, (double)param.inputLevel,
                     (double)param.feedbackLevel, (double)param.lowpassFc, param.channelMask, param.flags, d.num_taps);
    for (uint32_t t = 0; t < d.num_taps && n >= 0 && (size_t)n < sizeof(line); ++t) // the title's values can be long
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %.3f at %.1f ms", (double)param.taps[t].level,
                      (double)param.taps[t].delayTime);
    NGS2_WARN(16, "custom voice 0x%llx: %s\n", (unsigned long long)v.handle, line);
    return 0;
}

static uint32_t ApplyCustomFx2Param(GuestContext* ctx, Voice& v, uint8_t* p, uint32_t id, uint16_t size) {
    const uint32_t index = id & 0x1f;
    if ((id & 0xe0) != 0 || index >= v.rack->num_custom_gains ||
        v.rack->module_id[index] != ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
    }
    if (size != sizeof(OrbisNgs2CustomVoiceFx2Param)) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    }
    OrbisNgs2CustomVoiceFx2Param param{};
    memcpy(&param, p, sizeof(param));
    Fx2ModuleRuntime& module = v.rack->fx2_modules[index];
    Fx2VoiceRuntime& fx = module.voices[v.voice_index];
    if (id & 0x8000) {
        if (param.dataSize != module.model.param_size) return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        uint8_t* data = GuestRange(ctx, param.data, param.dataSize);
        const uint8_t* current = GuestRange(ctx, fx.param_addr, param.dataSize);
        if (param.dataSize && (!data || !current)) return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
        if (param.dataSize && data != current) memcpy(data, current, (size_t)param.dataSize);
        memcpy(p, &param, sizeof(param));
        return 0;
    }
    if (param.dataSize != module.model.param_size) return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
    const uint8_t* data = GuestRange(ctx, param.data, param.dataSize);
    uint8_t* destination = GuestRange(ctx, fx.param_addr, param.dataSize);
    if (param.dataSize && (!data || !destination)) return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
    if (param.dataSize && data != destination) memcpy(destination, data, (size_t)param.dataSize);
    fx.flags |= 2;
    fx.active = true;
    fx.configured = true;
    return 0;
}

static void ApplyEvent(Voice& v, uint32_t event) {
    switch (event) {
    case ORBIS_NGS2_VOICE_EVENT_PLAY:
        if (v.rack->kind == RackKind::Sampler && SamplerTraceEnabled() && !(v.state & StatePlaying)) {
            Sampler& s = v.sampler;
            s.trace_active = true;
            s.trace_source_peak = s.trace_send_peak = 0.0f;
            std::fill_n(s.trace_module_peaks, MaxCustomModules, 0.0f);
            fprintf(stderr, "[ngs2-trace] voice 0x%llx rack 0x%llx play: decoder=%u channels=%u queued=%u\n",
                    (unsigned long long)v.handle, (unsigned long long)v.rack->handle, (unsigned)s.decoder,
                    v.channels, s.count);
        }
        v.state = StateInUse | StatePlaying;
        break;
    case ORBIS_NGS2_VOICE_EVENT_STOP:
        if (v.custom_envelopes && (v.state & StatePlaying)) {
            bool releasing = false;
            for (uint32_t i = 0; i < v.rack->num_custom_gains; ++i) {
                if (v.rack->module_id[i] != ORBIS_NGS2_CUSTOM_MODULE_ID_ENVELOPE ||
                    !v.custom_gains[i].configured) continue;
                CustomEnvelope& envelope = v.custom_envelopes[i];
                if (!envelope.releasing) {
                    envelope.index = envelope.forward;
                    envelope.elapsed = 0;
                    envelope.start = envelope.height;
                    envelope.releasing = true;
                }
                releasing = true;
            }
            if (releasing) break;
        }
        EndVoice(v);
        break;
    case ORBIS_NGS2_VOICE_EVENT_STOP_IMM:
    case ORBIS_NGS2_VOICE_EVENT_KILL: EndVoice(v); break;
    case ORBIS_NGS2_VOICE_EVENT_PAUSE:
        if (v.state) v.state |= StatePaused;
        break;
    case ORBIS_NGS2_VOICE_EVENT_RESUME: v.state &= ~StatePaused; break;
    default: NGS2_WARN(16, "voice 0x%llx: unknown event %u\n", (unsigned long long)v.handle, event); break;
    }
}

static void ApplyParam(GuestContext* ctx, Voice& v, const uint8_t* p, uint32_t id, uint16_t size) {
    const RackKind kind = v.rack->kind;
    const bool custom_mixer = v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER && kind == RackKind::Submixer;
    const bool custom_sampler = v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER && kind == RackKind::Sampler;
    const bool custom = custom_mixer || custom_sampler;
    const uint32_t max_ports = custom ? v.rack->option.maxPorts : MaxPorts;
    const uint32_t max_matrices = custom ? v.rack->option.maxMatrices : MaxMatrices;
    switch (id) {
    case ORBIS_NGS2_VOICE_PARAM_MATRIX_LEVELS: {
        OrbisNgs2VoiceMatrixLevelsParam m;
        if (!ReadParam(p, size, &m)) return;
        const uint32_t n = std::min(m.numLevels, MaxMatrixLevels);
        const auto* levels = (const float*)GuestRange(ctx, m.aLevel, (uint64_t)n * sizeof(float));
        if (m.matrixId >= max_matrices || (n && !levels)) {
            NGS2_WARN(16, "voice 0x%llx: matrix %u with %u levels at 0x%llx rejected\n", (unsigned long long)v.handle,
                      m.matrixId, m.numLevels, (unsigned long long)m.aLevel);
            return;
        }
        if (n) memcpy(v.matrix[m.matrixId], levels, n * sizeof(float));
        v.matrix_levels[m.matrixId] = n;
        return;
    }
    case ORBIS_NGS2_VOICE_PARAM_PORT_VOLUME: {
        OrbisNgs2VoicePortVolumeParam m;
        if (!ReadParam(p, size, &m)) return;
        if (m.port < max_ports && std::isfinite(m.level)) v.ports[m.port].volume = m.level;
        else NGS2_WARN(16, "voice 0x%llx: port %u volume rejected\n", (unsigned long long)v.handle, m.port);
        return;
    }
    case ORBIS_NGS2_VOICE_PARAM_PORT_MATRIX: {
        OrbisNgs2VoicePortMatrixParam m;
        if (!ReadParam(p, size, &m)) return;
        if (m.port < max_ports && (!custom || m.matrixId == -1 ||
                                   (m.matrixId >= 0 && (uint32_t)m.matrixId < max_matrices)))
            v.ports[m.port].matrix = m.matrixId;
        else NGS2_WARN(16, "voice 0x%llx: port %u matrix rejected\n", (unsigned long long)v.handle, m.port);
        return;
    }
    case ORBIS_NGS2_VOICE_PARAM_PATCH: {
        OrbisNgs2VoicePatchParam m;
        if (!ReadParam(p, size, &m)) return;
        if (m.port >= max_ports) {
            NGS2_WARN(16, "voice 0x%llx: patch of port %u rejected\n", (unsigned long long)v.handle, m.port);
            return;
        }
        Voice* dest = m.destHandle ? PatchDestination(m.destHandle) : nullptr;
        if (dest && dest->rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER &&
            m.destInputId >= dest->rack->max_custom_inputs) {
            NGS2_WARN(16, "voice 0x%llx: custom submixer input %u is not modelled\n",
                      (unsigned long long)v.handle, m.destInputId);
            dest = nullptr;
        }
        else if (m.destHandle && (!dest || dest->rack->kind == RackKind::Sampler || dest->rack->kind == RackKind::Unknown)) {
            NGS2_WARN(16, "voice 0x%llx: port %u patched to 0x%llx, which takes no input\n",
                      (unsigned long long)v.handle, m.port, (unsigned long long)m.destHandle);
            dest = nullptr;
        }
        v.ports[m.port].dest = dest;
        v.ports[m.port].dest_input = dest && m.destInputId < dest->rack->max_custom_inputs ? m.destInputId : 0;
        if (dest && v.ports[m.port].dest_input != m.destInputId)
            NGS2_WARN(16, "voice 0x%llx: port %u patched to input %u of 0x%llx, which is mixed into its first input\n",
                      (unsigned long long)v.handle, m.port, m.destInputId, (unsigned long long)m.destHandle);
        return;
    }
    case ORBIS_NGS2_VOICE_PARAM_EVENT: {
        OrbisNgs2VoiceEventParam m;
        if (ReadParam(p, size, &m)) ApplyEvent(v, m.eventId);
        return;
    }
    default: break;
    }

    if (kind == RackKind::Sampler) {
        if (custom_sampler) {
            switch (id) {
            case ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_SETUP: id = ORBIS_NGS2_SAMPLER_VOICE_PARAM_SETUP; break;
            case ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS: id = ORBIS_NGS2_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS; break;
            case ORBIS_NGS2_CUSTOM_SAMPLER_VOICE_PARAM_PITCH: id = ORBIS_NGS2_SAMPLER_VOICE_PARAM_PITCH; break;
            default: WarnUnknownParam(v, id); return;
            }
        }
        switch (id) {
        case ORBIS_NGS2_SAMPLER_VOICE_PARAM_SETUP: {
            OrbisNgs2SamplerVoiceSetupParam m;
            if (!ReadParam(p, size, &m)) return;
            if (custom_sampler && (m.flags != 0 || m.format.numChannels == 0 ||
                                   m.format.numChannels > v.rack->max_channels ||
                                   (m.format.waveformType == ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9 &&
                                    (((m.format.configData >> 17) & 7) >= 6 ||
                                     (uint32_t)ChannelConfigs[(m.format.configData >> 17) & 7].ChannelCount != m.format.numChannels)))) {
                EndVoice(v);
                ReleaseAtrac9(v);
                v.sampler.decoder = Decoder::None;
                NGS2_WARN(16, "custom sampler voice 0x%llx: unsupported waveform setup\n",
                          (unsigned long long)v.handle);
                return;
            }
            SetupSampler(v, m.format);
            return;
        }
        case ORBIS_NGS2_SAMPLER_VOICE_PARAM_WAVEFORM_BLOCKS: {
            OrbisNgs2SamplerVoiceWaveformBlocksParam m;
            if (!ReadParam(p, size, &m)) return;
            if (custom_sampler && (m.flags & ~ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE)) {
                NGS2_WARN(16, "custom sampler voice 0x%llx: waveform block flags 0x%x are not modelled\n",
                          (unsigned long long)v.handle, m.flags);
                return;
            }
            QueueBlocks(ctx, v, m);
            return;
        }
        case ORBIS_NGS2_SAMPLER_VOICE_PARAM_PITCH: {
            OrbisNgs2SamplerVoicePitchParam m;
            if (!ReadParam(p, size, &m)) return;
            if (m.ratio > 0.0f && m.ratio < 1024.0f) v.sampler.pitch = m.ratio;
            else NGS2_WARN(16, "voice 0x%llx: pitch ratio %g rejected\n", (unsigned long long)v.handle, (double)m.ratio);
            return;
        }
        default: break;
        }
    } else if (kind == RackKind::Submixer && v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER &&
               id == ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP) {
        OrbisNgs2CustomSubmixerVoiceSetupParam m;
        if (!ReadParam(p, size, &m)) return;
        v.custom_mixer_ready = false;
        if (m.flags != 0 || m.numInputChannels == 0 || m.numInputChannels > v.rack->max_channels ||
            m.numOutputChannels < m.numInputChannels || m.numOutputChannels > v.rack->max_channels) {
            NGS2_WARN(16, "custom submixer voice 0x%llx: setup %u input / %u output channels, flags 0x%x is not modelled\n",
                      (unsigned long long)v.handle, m.numInputChannels, m.numOutputChannels, m.flags);
            return;
        }
        v.input_channels = m.numInputChannels;
        v.channels = m.numOutputChannels;
        ClearCustomDelays(v);
        for (uint32_t i = 0; i < v.rack->num_custom_gains; ++i) v.custom_gains[i].first = true;
        if (v.custom_filters) {
            for (uint32_t i = 0; i < v.rack->num_custom_gains; ++i) v.custom_filters[i].reset = true;
        }
        v.custom_mixer_ready = true;
        return;
    } else if (kind == RackKind::Submixer && v.rack->rack_id == ORBIS_NGS2_RACK_ID_SUBMIXER &&
               id == ORBIS_NGS2_SUBMIXER_VOICE_PARAM_SETUP) {
        OrbisNgs2SubmixerVoiceSetupParam m;
        if (!ReadParam(p, size, &m)) return;
        if (m.numIoChannels >= 1 && m.numIoChannels <= MaxChannels)
            v.input_channels = v.channels = m.numIoChannels;
        else NGS2_WARN(16, "submixer voice 0x%llx: %u channels rejected\n", (unsigned long long)v.handle, m.numIoChannels);
        return;
    } else if (kind == RackKind::Submixer && v.rack->rack_id == ORBIS_NGS2_RACK_ID_REVERB &&
               id == ORBIS_NGS2_REVERB_VOICE_PARAM_SETUP) {
        OrbisNgs2CustomSubmixerVoiceSetupParam m; // the same layout
        if (!ReadParam(p, size, &m)) return;
        if (m.numInputChannels == 0 || m.numInputChannels > m.numOutputChannels || m.numOutputChannels > MaxChannels) {
            NGS2_WARN(16, "reverb voice 0x%llx: %u input / %u output channels are not modelled\n",
                      (unsigned long long)v.handle, m.numInputChannels, m.numOutputChannels);
            return;
        }
        v.input_channels = m.numInputChannels;
        v.channels = m.numOutputChannels;
        return;
    } else if (kind == RackKind::Submixer && v.rack->rack_id == ORBIS_NGS2_RACK_ID_REVERB &&
               id == ORBIS_NGS2_REVERB_VOICE_PARAM_I3DL2) {
        OrbisNgs2CustomVoiceReverbParam m; // the same layout
        if (!ReadParam(p, size, &m)) return;
        if (ApplyCustomReverbParam(v, (uint8_t*)&m, ORBIS_NGS2_CUSTOM_VOICE_PARAM_REVERB, sizeof(m)))
            NGS2_WARN(16, "reverb voice 0x%llx: parameter rejected\n", (unsigned long long)v.handle);
        return;
    } else if (kind == RackKind::Submixer && v.rack->rack_id == ORBIS_NGS2_RACK_ID_SUBMIXER &&
               id == ORBIS_NGS2_SUBMIXER_VOICE_PARAM_USER_FX && v.rack->max_custom_inputs > 1) {
        OrbisNgs2SubmixerVoiceUserFxParam m;
        if (!ReadParam(p, size, &m)) return;
        if (m.handler && !recomp_dispatch_find(m.handler)) {
            NGS2_WARN(16, "submixer voice 0x%llx: effect at 0x%llx is not a guest function; ignored\n",
                      (unsigned long long)v.handle, (unsigned long long)m.handler);
            return;
        }
        if (m.handler != v.user_fx)
            NGS2_WARN(64, "submixer voice 0x%llx: title effect at 0x%llx\n", (unsigned long long)v.handle,
                      (unsigned long long)m.handler);
        v.user_fx = m.handler;
        std::copy_n(m.userData, 3, v.user_fx_data);
        v.user_fx_idle = 0;
        return;
    } else if (kind == RackKind::Mastering) {
        switch (id) {
        case ORBIS_NGS2_MASTERING_VOICE_PARAM_SETUP: {
            OrbisNgs2MasteringVoiceSetupParam m;
            if (!ReadParam(p, size, &m)) return;
            if (m.numInputChannels >= 1 && m.numInputChannels <= MaxChannels)
                v.input_channels = v.channels = m.numInputChannels;
            else NGS2_WARN(16, "mastering voice 0x%llx: %u channels rejected\n", (unsigned long long)v.handle,
                           m.numInputChannels);
            return;
        }
        case ORBIS_NGS2_MASTERING_VOICE_PARAM_LIMITER: {
            OrbisNgs2MasteringVoiceLimiterParam m;
            if (!ReadParam(p, size, &m)) return;
            if (m.threshold > 0.0f && std::isfinite(m.threshold)) {
                v.limiter = m.enableFlag != 0;
                v.limiter_threshold = m.threshold;
                v.limiter_gain = 1.0f;
            } else {
                NGS2_WARN(16, "mastering voice 0x%llx: limiter threshold %g rejected\n", (unsigned long long)v.handle,
                          (double)m.threshold);
            }
            return;
        }
        case ORBIS_NGS2_MASTERING_VOICE_PARAM_GAIN: {
            OrbisNgs2MasteringVoiceGainParam m;
            if (!ReadParam(p, size, &m)) return;
            if (std::isfinite(m.fbwLevel) && std::isfinite(m.lfeLevel)) {
                v.fbw_level = m.fbwLevel;
                v.lfe_level = m.lfeLevel;
            }
            return;
        }
        case ORBIS_NGS2_MASTERING_VOICE_PARAM_OUTPUT: {
            OrbisNgs2MasteringVoiceOutputParam m;
            if (ReadParam(p, size, &m)) v.output = m.outputId;
            return;
        }
        default: break;
        }
    }
    WarnUnknownParam(v, id);
}

__attribute__((format(printf, 4, 5))) static void Append(char* line, size_t cap, size_t& at, const char* fmt, ...) {
    if (at >= cap) return;
    va_list args;
    va_start(args, fmt);
    at += (size_t)vsnprintf(line + at, cap - at, fmt, args);
    va_end(args);
}

// Logs where a voice's ports lead (channels, volume, matrix levels) the first time a routing of
// that shape is seen: the channel layout the game mixes with, for checking it by ear. Bounded.
static void LogRoute(const Voice& v) {
    static uint64_t seen[32];
    static uint32_t num_seen;
    uint64_t sig = 1469598103934665603ULL;
    auto mix = [&sig](uint64_t x) { sig = (sig ^ x) * 1099511628211ULL; };
    mix(v.rack->rack_id);
    mix(v.channels);
    mix(v.output);
    for (uint32_t i = 0; i < MaxPorts; ++i) {
        const Port& port = v.ports[i];
        if (!port.dest) continue;
        mix(i);
        mix(port.dest->rack->rack_id);
        mix(port.dest->input_channels);
        uint32_t vol;
        memcpy(&vol, &port.volume, 4);
        mix(vol);
        mix((uint32_t)port.matrix);
        if (port.matrix >= 0 && (uint32_t)port.matrix < MaxMatrices) {
            const uint32_t n = v.matrix_levels[port.matrix];
            mix(n);
            for (uint32_t k = 0; k < n; ++k) {
                uint32_t l;
                memcpy(&l, &v.matrix[port.matrix][k], 4);
                mix(l);
            }
        }
    }
    for (uint32_t i = 0; i < num_seen; ++i) {
        if (seen[i] == sig) return;
    }
    if (num_seen == 32) return;
    seen[num_seen++] = sig;
    char line[1024];
    size_t at = (size_t)snprintf(line, sizeof(line), "[ngs2] route: rack 0x%x voice 0x%llx, %u ch", v.rack->rack_id,
                                 (unsigned long long)v.handle, v.channels);
    if (v.rack->kind == RackKind::Mastering) Append(line, sizeof(line), at, ", output %u", v.output);
    bool any = false;
    for (uint32_t i = 0; i < MaxPorts; ++i) {
        const Port& port = v.ports[i];
        if (!port.dest) continue;
        any = true;
        Append(line, sizeof(line), at, "; port %u -> rack 0x%x (%u ch) volume %.3f matrix %d", i, port.dest->rack->rack_id,
            port.dest->input_channels, (double)port.volume, port.matrix);
        if (port.matrix >= 0 && (uint32_t)port.matrix < MaxMatrices) {
            const uint32_t n = v.matrix_levels[port.matrix];
            Append(line, sizeof(line), at, " [%u:", n);
            for (uint32_t k = 0; k < n; ++k) Append(line, sizeof(line), at, " %.3f", (double)v.matrix[port.matrix][k]);
            Append(line, sizeof(line), at, "]");
        }
    }
    if (!any && v.rack->kind != RackKind::Mastering) Append(line, sizeof(line), at, "; no port patched");
    if (at >= sizeof(line)) at = sizeof(line) - 1;
    fprintf(stderr, "%.*s\n", (int)at, line);
}

// ---- Registry ----

static bool GuestBufferHandlerStackValid(const GuestContext* ctx) {
    return ctx->rsp >= 144 && GuestRange(ctx, ctx->rsp - 128, sizeof(OrbisNgs2ContextBufferInfo)) &&
           GuestRange(ctx, ((ctx->rsp - 128) & ~(uint64_t)15) - 8, 8);
}

static int32_t CallGuestBufferHandler(GuestContext* ctx, uint64_t fn_addr, uint64_t info_guest_addr) {
    if (!fn_addr) return -1;
    if (!GuestBufferHandlerStackValid(ctx)) {
        NGS2_WARN(4, "guest buffer handler: invalid callback stack\n");
        return -1;
    }
    return (int32_t)recomp_shim_call_guest(ctx, fn_addr, 0, info_guest_addr, 0, 0, 0);
}

static OrbisNgs2SystemOption NormalizeSystemOption(const OrbisNgs2SystemOption* opt) {
    OrbisNgs2SystemOption norm{};
    if (opt) norm = *opt;
    if (norm.maxGrainSamples == 0) norm.maxGrainSamples = 512;
    if (norm.numGrainSamples == 0) norm.numGrainSamples = 256;
    if (norm.sampleRate == 0) norm.sampleRate = 48000;
    return norm;
}

static OrbisNgs2RackOption NormalizeRackOption(const OrbisNgs2RackOption* opt, const System& sys) {
    OrbisNgs2RackOption norm{};
    if (opt) norm = *opt;
    if (norm.maxVoices == 0) norm.maxVoices = 64;
    if (norm.maxGrainSamples == 0) norm.maxGrainSamples = sys.option.maxGrainSamples;
    return norm;
}

// Asks the guest OrbisNgs2BufferAllocator for a context buffer of req_sz bytes (the
// *WithAllocator entry points). Returns an empty buffer when the handler is null or fails.
static ContextBuffer AllocWithGuestAllocator(GuestContext* ctx, const OrbisNgs2BufferAllocator* alloc,
                                             size_t req_sz) {
    if (!alloc->allocHandler) return {};
    // Place a temporary OrbisNgs2ContextBufferInfo on the guest stack.
    if (!GuestBufferHandlerStackValid(ctx)) {
        NGS2_WARN(4, "guest allocator: invalid context buffer stack\n");
        return {};
    }
    const uint64_t info_guest_addr = ctx->rsp - 128;
    auto* info = (OrbisNgs2ContextBufferInfo*)GuestRange(ctx, info_guest_addr, sizeof(OrbisNgs2ContextBufferInfo));
    if (!info) {
        NGS2_WARN(4, "guest allocator: context buffer is outside guest memory\n");
        return {};
    }
    memset(info, 0, sizeof(*info));
    info->hostBufferSize = req_sz;
    info->userData = alloc->userData;

    int32_t alloc_res = CallGuestBufferHandler(ctx, alloc->allocHandler, info_guest_addr);
    if (alloc_res < 0) {
        NGS2_WARN(16, "guest allocator callback failed (result=0x%x)\n", (unsigned)alloc_res);
        return {0, 0, (uint32_t)alloc_res};
    }
    ContextBuffer result{info->hostBuffer, info->hostBufferSize};
    result.info = *info;
    result.free_handler = alloc->freeHandler;
    if (info->hostBufferSize < req_sz) {
        NGS2_WARN(16, "guest allocator returned an undersized buffer\n");
        result.addr = 0;
        result.error = ORBIS_NGS2_ERROR_INVALID_BUFFER_SIZE;
        return result;
    }
    if (!GuestRange(ctx, info->hostBuffer, req_sz)) {
        NGS2_WARN(16, "guest allocator returned an invalid buffer address\n");
        result.addr = 0;
        result.error = ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
        return result;
    }
    return result;
}

static uint32_t ReleaseContextBuffer(GuestContext* ctx, ContextBuffer& buf, uint64_t out_addr) {
    uint32_t result = 0;
    if (buf.free_handler) {
        if (!GuestBufferHandlerStackValid(ctx)) {
            NGS2_WARN(16, "guest free handler: invalid callback stack\n");
            result = ORBIS_NGS2_ERROR_FAIL;
        } else {
            const uint64_t info_addr = ctx->rsp - 128;
            auto* info = (OrbisNgs2ContextBufferInfo*)GuestRange(ctx, info_addr, sizeof(buf.info));
            if (!info) {
                NGS2_WARN(16, "guest free handler: context buffer is outside guest memory\n");
                result = ORBIS_NGS2_ERROR_FAIL;
            } else {
                *info = buf.info;
                const int32_t status = CallGuestBufferHandler(ctx, buf.free_handler, info_addr);
                buf.info = *info;
                if (status < 0) {
                    NGS2_WARN(16, "guest free handler failed (result=0x%x)\n", (unsigned)status);
                    result = (uint32_t)status;
                }
            }
        }
    } else if (buf.vm_owned && recomp_vm_free(ctx, buf.addr, buf.size) != 0) {
        NGS2_WARN(16, "failed to release NGS2 guest buffer at 0x%llx\n", (unsigned long long)buf.addr);
        result = ORBIS_NGS2_ERROR_FAIL;
    }
    if (out_addr) memcpy(GuestRange(ctx, out_addr, sizeof(buf.info)), &buf.info, sizeof(buf.info));
    return result;
}

// Takes the caller-supplied context buffer of sceNgs2SystemCreate and sceNgs2RackCreate.
// Returns 0, or the ORBIS_NGS2_ERROR code for an invalid OrbisNgs2ContextBufferInfo.
static uint32_t TakeCallerBuffer(GuestContext* ctx, uint64_t info_addr, size_t req_sz, ContextBuffer* out) {
    if (!info_addr) return ORBIS_NGS2_ERROR_INVALID_BUFFER_INFO;
    const uint8_t* bytes = GuestRange(ctx, info_addr, sizeof(OrbisNgs2ContextBufferInfo));
    if (!bytes) return ORBIS_NGS2_ERROR_INVALID_BUFFER_INFO;
    const auto* info = (const OrbisNgs2ContextBufferInfo*)bytes;
    if (!info->hostBuffer) return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
    if (info->hostBufferSize < req_sz) return ORBIS_NGS2_ERROR_INVALID_BUFFER_SIZE;
    if (!GuestRange(ctx, info->hostBuffer, req_sz)) return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
    *out = {info->hostBuffer, info->hostBufferSize};
    out->info = *info;
    return 0;
}

// Registers a system whose context lives in buf. The caller holds g_ngs2.mtx.
static OrbisNgs2Handle RegisterSystem(const OrbisNgs2SystemOption& norm, ContextBuffer buf) {
    OrbisNgs2Handle h = g_ngs2.next_handle++;
    System& sys = g_ngs2.systems[h];
    sys.handle = h;
    sys.option = norm;
    sys.buffer_addr = buf.addr;
    sys.buffer_size = buf.size;
    sys.context_buffer = buf;
    sys.uid = g_ngs2.next_uid++;
    sys.render_count = 0;
    return h;
}

// Registers a rack of sys whose context lives in buf. The caller holds g_ngs2.mtx.
static OrbisNgs2Handle RegisterRack(System& sys, uint32_t rack_id, const OrbisNgs2RackOption& norm,
                                    ContextBuffer buf, RackModel model, GuestContext* ctx) {
    OrbisNgs2Handle rack_h = g_ngs2.next_handle++;
    Rack& rack = g_ngs2.racks[rack_h];
    rack.handle = rack_h;
    rack.system_handle = sys.handle;
    rack.rack_id = rack_id;
    rack.kind = model.kind;
    rack.max_channels = model.max_channels;
    rack.max_blocks = model.max_blocks;
    rack.sample_rate = sys.option.sampleRate;
    rack.max_atrac9_decoders = model.max_atrac9_decoders;
    rack.max_atrac9_channel_works = model.max_atrac9_channel_works;
    rack.num_custom_gains = model.num_custom_gains;
    rack.num_custom_buffers = model.num_custom_buffers;
    rack.max_custom_inputs = model.max_custom_inputs;
    std::copy_n(model.gain_source, MaxCustomModules, rack.gain_source);
    std::copy_n(model.gain_dest, MaxCustomModules, rack.gain_dest);
    std::copy_n(model.module_id, MaxCustomModules, rack.module_id);
    std::copy_n(model.meter_blocks, MaxCustomModules, rack.meter_blocks);
    std::copy_n(model.meter_state_offset, MaxCustomModules, rack.meter_state_offset);
    std::copy_n(model.envelope_state_offset, MaxCustomModules, rack.envelope_state_offset);
    std::copy_n(model.envelope_max_points, MaxCustomModules, rack.envelope_max_points);
    rack.meter_history_per_voice = model.meter_history_per_voice;
    rack.has_custom_filters = model.has_custom_filters;
    rack.has_custom_distortions = model.has_custom_distortions;
    rack.has_custom_envelopes = model.has_custom_envelopes;
    std::copy_n(model.port_buffer, MaxPorts, rack.port_buffer);
    rack.option = norm;
    rack.buffer_addr = buf.addr;
    rack.buffer_size = buf.size;
    rack.context_buffer = buf;

    uint64_t fx2_cursor = buf.addr + ((RackBufferBaseSize(norm) + 15) & ~(size_t)15);
    auto allocate_fx2_region = [&](uint64_t size) {
        if (!size) return uint64_t{0};
        const uint64_t aligned = (fx2_cursor + 15) & ~uint64_t{15};
        const uint64_t padded = (size + 15) & ~uint64_t{15};
        uint8_t* region = GuestRange(ctx, aligned, padded);
        if (!region) return uint64_t{0};
        memset(region, 0, (size_t)padded);
        fx2_cursor = aligned + padded;
        return aligned;
    };
    bool has_custom_reverbs = false;
    for (uint32_t m = 0; m < rack.num_custom_gains; ++m) {
        if (rack.module_id[m] == ORBIS_NGS2_CUSTOM_MODULE_ID_REVERB) has_custom_reverbs = true;
        if (rack.module_id[m] != ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2) continue;
        Fx2ModuleRuntime& module = rack.fx2_modules[m];
        module.model = model.fx2_modules[m];
        module.voices.resize(norm.maxVoices);
        module.common_addr = allocate_fx2_region(module.model.common_size);
        module.initial_param_addr = allocate_fx2_region(module.model.param_size);
        if ((module.model.common_size && !module.common_addr) ||
            (module.model.param_size && !module.initial_param_addr)) {
            fprintf(stderr, "[ngs2] FX2 module %u guest storage is outside its rack buffer\n", m);
            g_ngs2.racks.erase(rack_h);
            return 0;
        }
        for (Fx2VoiceRuntime& voice : module.voices) {
            voice.param_addr = allocate_fx2_region(module.model.param_size);
            voice.work_addr = allocate_fx2_region(module.model.work_size);
            voice.state_addr = allocate_fx2_region(module.model.state_size);
            voice.setup_context_addr = allocate_fx2_region(sizeof(OrbisNgs2CustomFx2SetupContext));
            if ((module.model.param_size && !voice.param_addr) ||
                (module.model.work_size && !voice.work_addr) ||
                (module.model.state_size && !voice.state_addr) || !voice.setup_context_addr) {
                fprintf(stderr, "[ngs2] FX2 module %u voice storage is outside its rack buffer\n", m);
                g_ngs2.racks.erase(rack_h);
                return 0;
            }
        }
    }

    size_t per_voice = 0;
    switch (rack.kind) {
    case RackKind::Sampler:
        per_voice = (size_t)FifoFrames * MaxChannels;
        if (rack.num_custom_gains || rack.num_custom_buffers > 1)
            per_voice += (size_t)rack.num_custom_buffers * MaxChannels * MaxGrainSamples;
        break;
    case RackKind::Submixer:
    case RackKind::Reverb:
    case RackKind::Mastering: per_voice = (size_t)rack.num_custom_buffers * MaxChannels * MaxGrainSamples; break;
    case RackKind::Unknown:
        fprintf(stderr, "[ngs2] rack id 0x%x is not modelled: its voices make no sound\n", rack_id);
        break;
    }
    if (rack.kind == RackKind::Reverb) {
        fprintf(stderr, "[ngs2] reverb rack 0x%llx: reverb is not modelled, what is sent to it is dropped\n",
                (unsigned long long)rack_h);
    }
    rack.storage.assign(per_voice * norm.maxVoices, 0.0f);
    rack.gains.resize((size_t)rack.num_custom_gains * norm.maxVoices);
    if (rack.meter_history_per_voice) {
        rack.meters.resize((size_t)rack.num_custom_gains * norm.maxVoices);
        rack.meter_history.resize((size_t)rack.meter_history_per_voice * norm.maxVoices);
    }
    if (rack.has_custom_filters) rack.filters.resize((size_t)rack.num_custom_gains * norm.maxVoices);
    if (rack.has_custom_distortions) rack.distortions.resize((size_t)rack.num_custom_gains * norm.maxVoices);
    if (rack.has_custom_envelopes) {
        InitEnvelopeCurves();
        rack.envelopes.resize((size_t)rack.num_custom_gains * norm.maxVoices);
    }
    const bool has_custom_delays = std::find(rack.module_id, rack.module_id + rack.num_custom_gains,
                                             ORBIS_NGS2_CUSTOM_MODULE_ID_DELAY) !=
                                   rack.module_id + rack.num_custom_gains;
    if (has_custom_delays) rack.delays.resize((size_t)rack.num_custom_gains * norm.maxVoices);
    if (has_custom_reverbs) {
        rack.reverbs.resize((size_t)rack.num_custom_gains * norm.maxVoices);
        constexpr float comb_delays[ReverbCombCount] = {0.0297f, 0.0371f, 0.0411f, 0.0437f,
                                                        0.0473f, 0.0531f, 0.0599f, 0.0677f};
        constexpr float allpass_delays[4] = {0.0050f, 0.0017f, 0.0006f, 0.0002f};
        for (uint32_t voice = 0; voice < norm.maxVoices; ++voice) {
            for (uint32_t module = 0; module < rack.num_custom_gains; ++module) {
                if (rack.module_id[module] != ORBIS_NGS2_CUSTOM_MODULE_ID_REVERB) continue;
                CustomReverb& reverb = rack.reverbs[(size_t)voice * rack.num_custom_gains + module];
                const uint32_t ring_frames = model.reverb_size[module] ? 14400 : 4800;
                reverb.ring.resize((size_t)ring_frames * MaxChannels);
                for (uint32_t channel = 0; channel < MaxChannels; ++channel) {
                    for (uint32_t i = 0; i < ReverbCombCount; ++i) {
                        const uint32_t length = std::max(1u, (uint32_t)std::lrintf(comb_delays[i] * rack.sample_rate));
                        ReverbComb& comb = reverb.combs[channel][i];
                        comb.buffer.resize(length + length / 2);
                        comb.active_length = length;
                    }
                    for (uint32_t i = 0; i < 4; ++i) {
                        const uint32_t length = std::max(1u, (uint32_t)std::lrintf(allpass_delays[i] * rack.sample_rate));
                        reverb.allpasses[channel][i].buffer.resize(length);
                    }
                }
            }
        }
    }
    rack.voices.resize(norm.maxVoices);
    for (uint32_t i = 0; i < norm.maxVoices; ++i) {
        Voice& v = rack.voices[i];
        v.handle = g_ngs2.next_handle++;
        v.rack = &rack;
        v.voice_index = i;
        if (rack.num_custom_gains) v.custom_gains = rack.gains.data() + (size_t)i * rack.num_custom_gains;
        if (rack.has_custom_filters) v.custom_filters = rack.filters.data() + (size_t)i * rack.num_custom_gains;
        if (rack.has_custom_distortions)
            v.custom_distortions = rack.distortions.data() + (size_t)i * rack.num_custom_gains;
        if (rack.has_custom_envelopes)
            v.custom_envelopes = rack.envelopes.data() + (size_t)i * rack.num_custom_gains;
        if (has_custom_reverbs)
            v.custom_reverbs = rack.reverbs.data() + (size_t)i * rack.num_custom_gains;
        if (has_custom_delays)
            v.custom_delays = rack.delays.data() + (size_t)i * rack.num_custom_gains;
        if (rack.meter_history_per_voice) {
            v.custom_meters = rack.meters.data() + (size_t)i * rack.num_custom_gains;
            size_t history_offset = (size_t)i * rack.meter_history_per_voice;
            for (uint32_t m = 0; m < rack.num_custom_gains; ++m) {
                if (!rack.meter_blocks[m]) continue;
                v.custom_meters[m].history = rack.meter_history.data() + history_offset;
                history_offset += (size_t)rack.meter_blocks[m] * MaxChannels;
            }
        }
        float* mem = per_voice ? rack.storage.data() + per_voice * i : nullptr;
        if (rack.kind == RackKind::Sampler) {
            v.sampler.fifo = mem;
            if (rack.num_custom_gains || rack.num_custom_buffers > 1)
                v.custom_sampler_samples = mem + (size_t)FifoFrames * MaxChannels;
        } else v.input = mem;
        g_ngs2.voices[v.handle] = &v;
    }
    sys.racks.push_back(&rack);
    return rack_h;
}

static int32_t CallFx2Handler(GuestContext* ctx, uint64_t handler, uint64_t context_addr, size_t context_size) {
    if (!handler) return 0;
    if (!GuestRange(ctx, context_addr, context_size) ||
        !GuestBufferHandlerStackValid(ctx)) {
        NGS2_WARN(8, "custom FX2: invalid callback context or stack\n");
        return ORBIS_NGS2_ERROR_FAIL;
    }
    if (!recomp_dispatch_find(handler)) {
        NGS2_WARN(8, "custom FX2: guest callback 0x%llx is not registered\n",
                  (unsigned long long)handler);
        return ORBIS_NGS2_ERROR_FAIL;
    }
    return (int32_t)recomp_shim_call_guest(ctx, handler, 0, context_addr, 0, 0, 0);
}

static uint32_t ProcessFx2(GuestContext* ctx, System& sys, Voice& voice, uint32_t module_index, const float* source,
                           float* dest, uint32_t input_channels, uint32_t output_channels, uint32_t frames,
                           std::unique_lock<std::mutex>& lock) {
    Fx2ModuleRuntime& module = voice.rack->fx2_modules[module_index];
    Fx2VoiceRuntime& fx = module.voices[voice.voice_index];
    const uint32_t max_frames = sys.option.maxGrainSamples;
    const uint64_t unaligned_scratch = sys.buffer_addr + sizeof(OrbisNgs2SystemInfo);
    if (unaligned_scratch > UINT64_MAX - 15) return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
    const uint64_t scratch = (unaligned_scratch + 15) & ~uint64_t{15};
    const uint64_t audio_addr = scratch;
    const uint64_t pointer_array_addr = audio_addr + (uint64_t)MaxChannels * max_frames * sizeof(float);
    const uint64_t context_addr = (pointer_array_addr + MaxChannels * sizeof(uint64_t) + 15) & ~uint64_t{15};
    uint8_t* audio_bytes = GuestRange(ctx, audio_addr, (uint64_t)MaxChannels * max_frames * sizeof(float));
    auto* channel_ptrs = (uint64_t*)GuestRange(ctx, pointer_array_addr, MaxChannels * sizeof(uint64_t));
    auto* process = (OrbisNgs2CustomFx2ProcessContext*)GuestRange(
        ctx, context_addr, sizeof(OrbisNgs2CustomFx2ProcessContext));
    if (!audio_bytes || !channel_ptrs || !process || frames > max_frames ||
        input_channels == 0 || input_channels > MaxChannels || output_channels == 0 ||
        output_channels > MaxChannels || context_addr < sys.buffer_addr ||
        context_addr - sys.buffer_addr > sys.buffer_size ||
        sizeof(OrbisNgs2CustomFx2ProcessContext) > sys.buffer_size - (context_addr - sys.buffer_addr)) {
        return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
    }

    for (uint32_t c = 0; c < output_channels; ++c) {
        float* audio = (float*)(audio_bytes + (size_t)c * max_frames * sizeof(float));
        const float* input = source + (size_t)c * MaxGrainSamples;
        std::copy_n(input, frames, audio);
        channel_ptrs[c] = audio_addr + (uint64_t)c * max_frames * sizeof(float);
    }
    for (uint32_t c = output_channels; c < MaxChannels; ++c) channel_ptrs[c] = 0;

    *process = {};
    process->channelData = pointer_array_addr;
    process->common = module.common_addr;
    process->param = fx.param_addr;
    process->work = fx.work_addr;
    process->state = fx.state_addr;
    process->userData = module.model.user_data;
    process->flags = fx.flags;
    process->numInputChannels = input_channels;
    process->numOutputChannels = output_channels;
    process->numGrainSamples = frames;
    process->sampleRate = sys.option.sampleRate;

    lock.unlock();
    const int32_t result = CallFx2Handler(ctx, module.model.process_handler, context_addr,
                                           sizeof(OrbisNgs2CustomFx2ProcessContext));
    lock.lock();

    if (process->channelData != pointer_array_addr) return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
    for (uint32_t c = 0; c < output_channels; ++c) {
        if (channel_ptrs[c] != audio_addr + (uint64_t)c * max_frames * sizeof(float))
            return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
    }
    for (uint32_t c = 0; c < output_channels; ++c) {
        const float* audio = (const float*)(audio_bytes + (size_t)c * max_frames * sizeof(float));
        std::copy_n(audio, frames, dest + (size_t)c * MaxGrainSamples);
    }
    if (result != 0) {
        NGS2_WARN(8, "custom FX2 process handler failed with 0x%x\n", (unsigned)result);
        return (uint32_t)result;
    }
    fx.flags = 0;
    return 0;
}

// Runs the title's own effect on a submixer's mixed input. Its handler gets 16 channel pointers, 8
// of the bus and 8 of its side chain (the second input, silent without a patch): a ducking
// compressor reads the last 8, and with an array of 8 would follow whatever lies behind it. The
// channels are copied to and from guest memory in the system's context buffer. g_ngs2.mtx stays
// held: other threads' voice controls wait for the render, as they do without effects, and find no
// voice half mixed.
static void ProcessUserFx(GuestContext* ctx, System& sys, Voice& v, uint32_t frames) {
    constexpr uint32_t Inputs = 2, Pointers = Inputs * MaxChannels;
    constexpr uint32_t IdleRenders = 1024; // no signal for so long: nothing is left in the effect
    float peak = 0.0f;
    for (uint32_t c = 0; c < v.channels; ++c) {
        const float* in = v.input + (size_t)c * MaxGrainSamples;
        for (uint32_t f = 0; f < frames; ++f) peak = std::max(peak, std::fabs(in[f]));
    }
    if (peak == 0.0f && v.user_fx_idle >= IdleRenders) return;

    Perf& perf = g_ngs2.perf;
    ++perf.total.user_fx_calls;
    ++perf.user_fx_calls;
    const uint32_t stride = sys.option.maxGrainSamples;
    const uint64_t audio = (sys.buffer_addr + sizeof(OrbisNgs2SystemInfo) + 63) & ~uint64_t{63};
    const uint64_t pointers = audio + (uint64_t)Pointers * stride * sizeof(float);
    const uint64_t context = pointers + Pointers * sizeof(uint64_t);
    const uint64_t end = context + sizeof(OrbisNgs2UserFxProcessContext);
    uint8_t* bytes = GuestRange(ctx, audio, end - audio);
    if (!bytes || frames > stride || end - sys.buffer_addr > sys.buffer_size || !GuestBufferHandlerStackValid(ctx)) {
        NGS2_WARN(8, "submixer voice 0x%llx: no room for its effect's buffers; not run\n", (unsigned long long)v.handle);
        ++perf.total.user_fx_errors;
        ++perf.user_fx_errors;
        return;
    }
    const uint64_t start = MonotonicUs();
    auto* samples = (float*)bytes;
    auto* channel = (uint64_t*)(bytes + (pointers - audio));
    for (uint32_t p = 0; p < Pointers; ++p) {
        float* to = samples + (size_t)p * stride;
        if (p % MaxChannels < v.channels) std::copy_n(v.input + (size_t)p * MaxGrainSamples, frames, to);
        else std::fill_n(to, frames, 0.0f);
        channel[p] = audio + (uint64_t)p * stride * sizeof(float);
    }
    auto* process = (OrbisNgs2UserFxProcessContext*)(bytes + (context - audio));
    *process = {};
    process->channelData = pointers;
    std::copy_n(v.user_fx_data, 3, process->userData);
    process->numChannels = v.channels;
    process->numGrainSamples = frames;
    process->sampleRate = sys.option.sampleRate;

    {
        struct InUserFx {
            InUserFx() { t_in_user_fx = true; }
            ~InUserFx() { t_in_user_fx = false; }
        } in_user_fx;
        recomp_shim_call_guest(ctx, v.user_fx, 0, context, 0, 0, 0);
    }

    float out_peak = 0.0f;
    bool finite = true;
    for (uint32_t c = 0; c < v.channels; ++c) {
        for (uint32_t f = 0; f < frames; ++f) {
            const float x = std::fabs(samples[(size_t)c * stride + f]);
            finite &= x <= 3.4e38f; // false for NaN and infinity
            out_peak = std::max(out_peak, x);
        }
    }
    if (finite) {
        for (uint32_t c = 0; c < v.channels; ++c)
            std::copy_n(samples + (size_t)c * stride, frames, v.input + (size_t)c * MaxGrainSamples);
    } else {
        NGS2_WARN(8, "submixer voice 0x%llx: its effect made samples that are not numbers; dropped\n",
                  (unsigned long long)v.handle);
        ++perf.total.user_fx_errors;
        ++perf.user_fx_errors;
    }
    v.user_fx_idle = peak == 0.0f && out_peak < 1e-7f ? v.user_fx_idle + 1 : 0;
    perf.user_fx_us += MonotonicUs() - start;
}

static int32_t SetupFx2Rack(GuestContext* ctx, Rack& rack, std::unique_lock<std::mutex>& lock) {
    rack.initializing = true;
    for (uint32_t module_index = 0; module_index < rack.num_custom_gains; ++module_index) {
        if (rack.module_id[module_index] != ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2) continue;
        Fx2ModuleRuntime& module = rack.fx2_modules[module_index];
        for (uint32_t voice_index = 0; voice_index < module.voices.size(); ++voice_index) {
            Fx2VoiceRuntime& voice = module.voices[voice_index];
            voice.setup_complete = true;
            if (module.model.setup_handler) {
                auto* setup = (OrbisNgs2CustomFx2SetupContext*)GuestRange(
                    ctx, voice.setup_context_addr, sizeof(OrbisNgs2CustomFx2SetupContext));
                if (!setup) return ORBIS_NGS2_ERROR_FAIL;
                *setup = {};
                setup->common = module.common_addr;
                setup->param = module.initial_param_addr;
                setup->work = voice.work_addr;
                setup->userData = module.model.user_data;
                setup->maxVoices = (uint32_t)rack.voices.size();
                setup->voiceIndex = voice_index;
                lock.unlock();
                const int32_t result = CallFx2Handler(ctx, module.model.setup_handler, voice.setup_context_addr,
                                                       sizeof(OrbisNgs2CustomFx2SetupContext));
                lock.lock();
                if (result != 0) {
                    NGS2_WARN(8, "custom FX2 setup handler failed with 0x%x\n", (unsigned)result);
                    return result;
                }
            }
        }
        if (module.model.param_size) {
            const uint8_t* initial = GuestRange(ctx, module.initial_param_addr, module.model.param_size);
            if (!initial) return ORBIS_NGS2_ERROR_FAIL;
            for (Fx2VoiceRuntime& voice : module.voices) {
                uint8_t* param = GuestRange(ctx, voice.param_addr, module.model.param_size);
                if (!param) return ORBIS_NGS2_ERROR_FAIL;
                memcpy(param, initial, (size_t)module.model.param_size);
            }
        }
    }
    rack.initializing = false;
    return 0;
}

static int32_t CleanupFx2Rack(GuestContext* ctx, Rack& rack, std::unique_lock<std::mutex>& lock) {
    int32_t first_error = 0;
    for (uint32_t module_index = 0; module_index < rack.num_custom_gains; ++module_index) {
        if (rack.module_id[module_index] != ORBIS_NGS2_CUSTOM_MODULE_ID_USER_FX2) continue;
        Fx2ModuleRuntime& module = rack.fx2_modules[module_index];
        if (!module.model.cleanup_handler) continue;
        for (uint32_t voice_index = 0; voice_index < module.voices.size(); ++voice_index) {
            Fx2VoiceRuntime& voice = module.voices[voice_index];
            if (!voice.setup_complete) continue;
            auto* cleanup = (OrbisNgs2CustomFx2SetupContext*)GuestRange(
                ctx, voice.setup_context_addr, sizeof(OrbisNgs2CustomFx2SetupContext));
            if (!cleanup) {
                if (!first_error) first_error = ORBIS_NGS2_ERROR_FAIL;
                continue;
            }
            *cleanup = {};
            cleanup->common = module.common_addr;
            cleanup->param = module.initial_param_addr;
            cleanup->work = voice.work_addr;
            cleanup->userData = module.model.user_data;
            cleanup->maxVoices = (uint32_t)rack.voices.size();
            cleanup->voiceIndex = voice_index;
            lock.unlock();
            const int32_t result = CallFx2Handler(ctx, module.model.cleanup_handler, voice.setup_context_addr,
                                                   sizeof(OrbisNgs2CustomFx2SetupContext));
            lock.lock();
            if (result != 0) {
                NGS2_WARN(8, "custom FX2 cleanup handler failed with 0x%x\n", (unsigned)result);
                if (!first_error) first_error = result;
            }
            voice.setup_complete = false;
        }
    }
    rack.initializing = false;
    return first_error;
}

static void DisconnectRack(Rack& rack) {
    for (auto& [h, other] : g_ngs2.racks) {
        for (Voice& v : other.voices) {
            for (Port& port : v.ports) {
                if (&other == &rack || (port.dest && port.dest->rack == &rack)) port.dest = nullptr;
            }
        }
    }
}

// Unregisters a rack's voices and frees their decoders. The caller holds g_ngs2.mtx.
static void ReleaseRack(Rack& rack) {
    DisconnectRack(rack);
    for (Voice& v : rack.voices) {
        ReleaseAtrac9(v);
        g_ngs2.voices.erase(v.handle);
    }
}

} // namespace

extern "C" {

void shim_sceNgs2SystemCreateWithAllocator(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2SystemCreateWithAllocator");
    if (!ctx->rsi || !ctx->rdx) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }

    const auto* opt = ctx->rdi ? (const OrbisNgs2SystemOption*)(ctx->mem_base + ctx->rdi) : nullptr;
    const uint8_t* alloc_bytes = GuestRange(ctx, ctx->rsi, sizeof(OrbisNgs2BufferAllocator));
    if (!alloc_bytes) {
        NGS2_WARN(16, "system allocator at 0x%llx is outside guest memory\n", (unsigned long long)ctx->rsi);
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    OrbisNgs2BufferAllocator alloc;
    memcpy(&alloc, alloc_bytes, sizeof(alloc));
    auto* out_handle = (OrbisNgs2Handle*)(ctx->mem_base + ctx->rdx);

    OrbisNgs2SystemOption norm = NormalizeSystemOption(opt);
    size_t req_sz = SystemBufferSize(norm);

    ContextBuffer buf = AllocWithGuestAllocator(ctx, &alloc, req_sz);
    if (!GuestRange(ctx, buf.addr, req_sz)) {
        if (alloc.allocHandler) {
            if (buf.free_handler) ReleaseContextBuffer(ctx, buf, 0);
            ctx->rax = buf.error;
            SHIM_RETURN();
        }
        buf = {recomp_vm_alloc_named_aligned(ctx, req_sz, 4096, 0x3, 0, "Ngs2System"), req_sz};
        if (!GuestRange(ctx, buf.addr, req_sz)) {
            NGS2_WARN(16, "system buffer allocation failed\n");
            ctx->rax = ORBIS_NGS2_ERROR_FAIL;
            SHIM_RETURN();
        }
        buf.info.hostBuffer = buf.addr;
        buf.info.hostBufferSize = buf.size;
        buf.vm_owned = true;
    }

    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    OrbisNgs2Handle h = RegisterSystem(norm, buf);
    *out_handle = h;
    fprintf(stderr, "[ngs2] SystemCreateWithAllocator: handle=0x%llx, grain=%u, rate=%u, buf=0x%llx (%llu bytes)\n",
            (unsigned long long)h, norm.numGrainSamples, norm.sampleRate, (unsigned long long)buf.addr,
            (unsigned long long)buf.size);

    ctx->rax = 0;
    SHIM_RETURN();
}

// sceNgs2SystemCreate(option, bufferInfo, outHandle): the context lives in the caller's buffer.
void shim_sceNgs2SystemCreate(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2SystemCreate");
    uint64_t opt_addr = ctx->rdi;
    uint64_t info_addr = ctx->rsi;
    uint64_t out_h_addr = ctx->rdx;

    if (!out_h_addr) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }

    OrbisNgs2SystemOption norm =
        NormalizeSystemOption(opt_addr ? (const OrbisNgs2SystemOption*)(ctx->mem_base + opt_addr) : nullptr);
    ContextBuffer buf;
    if (uint32_t err = TakeCallerBuffer(ctx, info_addr, SystemBufferSize(norm), &buf)) {
        ctx->rax = (uint64_t)err;
        SHIM_RETURN();
    }

    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    OrbisNgs2Handle h = RegisterSystem(norm, buf);
    *(OrbisNgs2Handle*)(ctx->mem_base + out_h_addr) = h;
    fprintf(stderr, "[ngs2] SystemCreate: handle=0x%llx, grain=%u, rate=%u, buf=0x%llx (%llu bytes)\n",
            (unsigned long long)h, norm.numGrainSamples, norm.sampleRate, (unsigned long long)buf.addr,
            (unsigned long long)buf.size);

    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2SystemDestroy(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2SystemDestroy");
    OrbisNgs2Handle h = (OrbisNgs2Handle)ctx->rdi;
    const uint64_t out_addr = ctx->rsi;
    if (out_addr && !GuestRange(ctx, out_addr, sizeof(OrbisNgs2ContextBufferInfo))) {
        ctx->rax = ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }
    std::unique_lock<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.systems.find(h);
    if (it == g_ngs2.systems.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
        SHIM_RETURN();
    }
    if (it->second.rendering) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    if (it->second.pending_rack_creates) {
        NGS2_WARN(16, "system 0x%llx: destruction requested during rack creation\n",
                  (unsigned long long)h);
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    for (const auto& [rack_handle, rack] : g_ngs2.racks) {
        (void)rack_handle;
        if (rack.system_handle == h && (rack.initializing || rack.destroying)) {
            ctx->rax = ORBIS_NGS2_ERROR_FAIL;
            SHIM_RETURN();
        }
    }
    if (it->second.context_buffer.free_handler && !GuestBufferHandlerStackValid(ctx)) {
        NGS2_WARN(16, "system 0x%llx: invalid guest stack for buffer release\n", (unsigned long long)h);
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }

    for (auto& [rack_handle, rack] : g_ngs2.racks) {
        for (Voice& voice : rack.voices) {
            for (Port& port : voice.ports) {
                if (rack.system_handle == h || (port.dest && port.dest->rack->system_handle == h))
                    port.dest = nullptr;
            }
        }
    }
    for (Rack* rack : it->second.racks) rack->system_handle = 0;
    ContextBuffer buffer = it->second.context_buffer;
    g_ngs2.systems.erase(it);
    lock.unlock();
    ctx->rax = ReleaseContextBuffer(ctx, buffer, out_addr);
    SHIM_RETURN();
}

void shim_sceNgs2SystemSetGrainSamples(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2SystemSetGrainSamples");
    OrbisNgs2Handle h = (OrbisNgs2Handle)ctx->rdi;
    uint32_t grain = (uint32_t)ctx->rsi;
    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.systems.find(h);
    if (it == g_ngs2.systems.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
        SHIM_RETURN();
    }
    if (it->second.rendering) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    if (!ValidGrain(grain)) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_NUM_GRAIN_SAMPLES;
        SHIM_RETURN();
    }
    it->second.option.numGrainSamples = grain;
    ctx->rax = 0;
    SHIM_RETURN();
}

// sceNgs2SystemRender(systemHandle, bufferInfo, numBufferInfo): renders numGrainSamples samples
// of every voice of the system into the buffers.
void shim_sceNgs2SystemRender(GuestContext *ctx) {
    OrbisNgs2Handle h = (OrbisNgs2Handle)ctx->rdi;
    uint64_t buffers_addr = ctx->rsi;
    uint32_t num_buffers = (uint32_t)ctx->rdx;

    if (t_in_user_fx) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    std::unique_lock<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.systems.find(h);
    if (it == g_ngs2.systems.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
        SHIM_RETURN();
    }
    System& sys = it->second;
    if (sys.rendering) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }

    const auto* bufs = (const OrbisNgs2RenderBufferInfo*)GuestRange(
        ctx, buffers_addr, (uint64_t)num_buffers * sizeof(OrbisNgs2RenderBufferInfo));
    if (num_buffers && !bufs) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_BUFFER_INFO;
        SHIM_RETURN();
    }
    if (!sys.render_logged && num_buffers) {
        sys.render_logged = true;
        fprintf(stderr, "[ngs2] SystemRender: system 0x%llx, %u samples, %u buffers\n", (unsigned long long)h,
                sys.option.numGrainSamples, num_buffers);
        for (uint32_t i = 0; i < num_buffers; ++i) {
            fprintf(stderr, "[ngs2]   buffer %u: 0x%llx, type 0x%x, %u channels, %llu bytes\n", i,
                    (unsigned long long)bufs[i].buffer, bufs[i].waveformType, bufs[i].numChannels,
                    (unsigned long long)bufs[i].bufferSize);
        }
        for (Rack* r : sys.racks) {
            if (r->kind != RackKind::Submixer && r->kind != RackKind::Mastering) continue;
            for (const Voice& mv : r->voices) LogRoute(mv);
        }
    }
    if (uint32_t err = PrepareRenderBuffers(ctx, bufs, num_buffers, sys.option.numGrainSamples)) {
        ctx->rax = (uint64_t)err;
        SHIM_RETURN();
    }

    const uint64_t start = MonotonicUs();
    sys.rendering = true;
    const uint32_t render_error = Render(ctx, sys, bufs, num_buffers, lock);
    sys.rendering = false;
    if (render_error) {
        ctx->rax = render_error;
        SHIM_RETURN();
    }
    const uint64_t end = MonotonicUs();
    sys.render_count++;

    Perf& perf = g_ngs2.perf;
    ++perf.total.renders;
    ++perf.renders;
    perf.render_us += end - start;
    perf.render_max_us = std::max(perf.render_max_us, end - start);
    if (!perf.window_start_us) perf.window_start_us = start;
    char line[640];
    line[0] = 0;
    if (end - perf.window_start_us >= PerfWindowUs) {
        const double secs = (double)(end - perf.window_start_us) / 1e6;
        char effects[128];
        effects[0] = 0;
        if (perf.user_fx_calls)
            snprintf(effects, sizeof(effects), ", %.1f title effects per render (%.0f us), %llu of them failed",
                     (double)perf.user_fx_calls / (double)perf.renders,
                     (double)perf.user_fx_us / (double)perf.renders, (unsigned long long)perf.user_fx_errors);
        snprintf(line, sizeof(line),
                 "[ngs2] perf: %.2f s, %llu renders (expected %.1f), render avg %.0f us max %llu us, up to %u voices "
                 "playing, %llu voice underruns (streams ran dry), %llu ATRAC9 errors, %llu blocks dropped%s\n",
                 secs, (unsigned long long)perf.renders,
                 secs * sys.option.sampleRate / sys.option.numGrainSamples,
                 (double)perf.render_us / (double)perf.renders, (unsigned long long)perf.render_max_us,
                 perf.playing_max, (unsigned long long)perf.voice_underruns, (unsigned long long)perf.atrac9_errors,
                 (unsigned long long)perf.dropped_blocks, effects);
        const Ps4Ngs2Perf total = perf.total;
        perf = Perf{};
        perf.total = total;
        perf.window_start_us = end;
    }
    lock.unlock();
    if (line[0]) fputs(line, stderr);
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2RackCreateWithAllocator(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2RackCreateWithAllocator");
    OrbisNgs2Handle sys_h = (OrbisNgs2Handle)ctx->rdi;
    uint32_t rack_id = (uint32_t)ctx->rsi;
    uint64_t opt_addr = ctx->rdx;
    uint64_t alloc_addr = ctx->rcx;
    uint64_t out_h_addr = ctx->r8;

    if (!out_h_addr) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }

    std::unique_lock<std::mutex> lock(g_ngs2.mtx);
    auto sys_it = g_ngs2.systems.find(sys_h);
    if (sys_it == g_ngs2.systems.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
        SHIM_RETURN();
    }

    OrbisNgs2RackOption norm = NormalizeRackOption(
        opt_addr ? (const OrbisNgs2RackOption*)(ctx->mem_base + opt_addr) : nullptr, sys_it->second);
    const RackModel model = IdentifyRack(ctx, rack_id, opt_addr);
    size_t req_sz = RackBufferSize(norm, model);
    if (!req_sz) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    OrbisNgs2BufferAllocator alloc{};
    if (alloc_addr) {
        const uint8_t* bytes = GuestRange(ctx, alloc_addr, sizeof(alloc));
        if (!bytes) {
            NGS2_WARN(16, "rack allocator at 0x%llx is outside guest memory\n", (unsigned long long)alloc_addr);
            ctx->rax = ORBIS_NGS2_ERROR_FAIL;
            SHIM_RETURN();
        }
        memcpy(&alloc, bytes, sizeof(alloc));
    }

    ++sys_it->second.pending_rack_creates;
    lock.unlock();
    ContextBuffer buf;
    if (alloc_addr) {
        buf = AllocWithGuestAllocator(ctx, &alloc, req_sz);
    }
    if (!buf.addr && !alloc.allocHandler) {
        buf = {recomp_vm_alloc_named_aligned(ctx, req_sz, 4096, 0x3, 0, "Ngs2Rack"), req_sz};
        buf.info.hostBuffer = buf.addr;
        buf.info.hostBufferSize = buf.size;
        buf.vm_owned = true;
    }
    if (!buf.addr && buf.free_handler) ReleaseContextBuffer(ctx, buf, 0);
    lock.lock();
    sys_it = g_ngs2.systems.find(sys_h);
    if (!GuestRange(ctx, buf.addr, req_sz)) {
        if (sys_it != g_ngs2.systems.end()) --sys_it->second.pending_rack_creates;
        NGS2_WARN(16, "system 0x%llx: rack buffer allocation failed\n", (unsigned long long)sys_h);
        ctx->rax = buf.error;
        SHIM_RETURN();
    }

    OrbisNgs2Handle rack_h = RegisterRack(sys_it->second, rack_id, norm, buf, model, ctx);
    if (!rack_h) {
        --sys_it->second.pending_rack_creates;
        lock.unlock();
        ReleaseContextBuffer(ctx, buf, 0);
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    Rack& rack = g_ngs2.racks.at(rack_h);
    const int32_t setup_result = SetupFx2Rack(ctx, rack, lock);
    sys_it = g_ngs2.systems.find(sys_h);
    if (setup_result != 0) {
        CleanupFx2Rack(ctx, rack, lock);
        ReleaseRack(rack);
        sys_it = g_ngs2.systems.find(sys_h);
        if (sys_it != g_ngs2.systems.end()) {
            auto& racks = sys_it->second.racks;
            racks.erase(std::remove(racks.begin(), racks.end(), &rack), racks.end());
            --sys_it->second.pending_rack_creates;
        }
        g_ngs2.racks.erase(rack_h);
        lock.unlock();
        const uint32_t free_result = ReleaseContextBuffer(ctx, buf, 0);
        if (free_result != 0)
            NGS2_WARN(4, "failed to release rack buffer after FX2 setup error 0x%x\n", free_result);
        ctx->rax = (uint32_t)setup_result;
        SHIM_RETURN();
    }
    if (sys_it != g_ngs2.systems.end()) --sys_it->second.pending_rack_creates;
    *(OrbisNgs2Handle*)(ctx->mem_base + out_h_addr) = rack_h;

    fprintf(stderr, "[ngs2] RackCreateWithAllocator: sys=0x%llx, rack_id=0x%x, handle=0x%llx, voices=%u\n",
            (unsigned long long)sys_h, rack_id, (unsigned long long)rack_h, norm.maxVoices);

    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2RackDestroy(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2RackDestroy");
    OrbisNgs2Handle h = (OrbisNgs2Handle)ctx->rdi;
    const uint64_t out_addr = ctx->rsi;
    if (out_addr && !GuestRange(ctx, out_addr, sizeof(OrbisNgs2ContextBufferInfo))) {
        ctx->rax = ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }
    std::unique_lock<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.racks.find(h);
    if (it == g_ngs2.racks.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_RACK_HANDLE;
        SHIM_RETURN();
    }

    Rack* rack = &it->second;
    if (rack->initializing || rack->destroying) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    auto system_it = g_ngs2.systems.find(rack->system_handle);
    if (system_it != g_ngs2.systems.end() && system_it->second.rendering) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    if (rack->context_buffer.free_handler && !GuestBufferHandlerStackValid(ctx)) {
        NGS2_WARN(16, "rack 0x%llx: invalid guest stack for buffer release\n", (unsigned long long)h);
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    ContextBuffer buffer = rack->context_buffer;
    rack->destroying = true;
    const int32_t cleanup_result = CleanupFx2Rack(ctx, *rack, lock);
    ReleaseRack(*rack);
    if (system_it != g_ngs2.systems.end()) {
        auto& rv = system_it->second.racks;
        rv.erase(std::remove(rv.begin(), rv.end(), rack), rv.end());
    }

    g_ngs2.racks.erase(it);
    lock.unlock();
    const uint32_t buffer_result = ReleaseContextBuffer(ctx, buffer, out_addr);
    ctx->rax = cleanup_result != 0 ? (uint32_t)cleanup_result : buffer_result;
    SHIM_RETURN();
}

void shim_sceNgs2RackGetVoiceHandle(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2RackGetVoiceHandle");
    OrbisNgs2Handle rack_h = (OrbisNgs2Handle)ctx->rdi;
    uint32_t voice_idx = (uint32_t)ctx->rsi;
    uint64_t out_h_addr = ctx->rdx;

    if (!out_h_addr) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }

    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.racks.find(rack_h);
    if (it == g_ngs2.racks.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_RACK_HANDLE;
        SHIM_RETURN();
    }

    if (voice_idx >= it->second.voices.size()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_VOICE_INDEX;
        SHIM_RETURN();
    }

    *(OrbisNgs2Handle*)(ctx->mem_base + out_h_addr) = it->second.voices[voice_idx].handle;
    ctx->rax = 0;
    SHIM_RETURN();
}

// sceNgs2VoiceControl(voiceHandle, paramList): applies a chain of params, each header's `next`
// giving the byte offset of the following one (0 ends the chain).
void shim_sceNgs2VoiceControl(GuestContext *ctx) {
    OrbisNgs2Handle v_h = (OrbisNgs2Handle)ctx->rdi;
    uint64_t param_addr = ctx->rsi;
    if (t_in_user_fx) {
        NGS2_WARN(4, "sceNgs2VoiceControl from a title's effect; refused\n");
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }

    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.voices.find(v_h);
    if (it == g_ngs2.voices.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_VOICE_HANDLE;
        SHIM_RETURN();
    }
    Voice& v = *it->second;
    if (v.rack->initializing || v.rack->destroying) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    auto system_it = g_ngs2.systems.find(v.rack->system_handle);
    if (system_it != g_ngs2.systems.end() && system_it->second.rendering) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    const uint32_t state_before = v.state;

    for (uint32_t n = 0; param_addr && n < MaxParams; ++n) {
        const uint8_t* hp = GuestRange(ctx, param_addr, sizeof(OrbisNgs2VoiceParamHeader));
        if (!hp) {
            NGS2_WARN(16, "voice 0x%llx: param at 0x%llx is not in guest memory\n", (unsigned long long)v_h,
                      (unsigned long long)param_addr);
            break;
        }
        OrbisNgs2VoiceParamHeader header;
        memcpy(&header, hp, sizeof(header));
        uint8_t* p = GuestRange(ctx, param_addr, header.size);
        if (!p || header.size < sizeof(header)) {
            NGS2_WARN(16, "voice 0x%llx: param 0x%x at 0x%llx has a bad size %u\n", (unsigned long long)v_h,
                      header.id, (unsigned long long)param_addr, header.size);
            break;
        }
        if (((v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER && v.rack->kind == RackKind::Submixer) ||
             (v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER && v.rack->kind == RackKind::Sampler)) &&
            (header.id & 0xffffff00u) == ORBIS_NGS2_CUSTOM_VOICE_PARAM_GAIN) {
            if (const uint32_t err = ApplyCustomGainParam(v, p, header.id, header.size)) {
                ctx->rax = err;
                SHIM_RETURN();
            }
        } else if (v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER &&
                   v.rack->kind == RackKind::Sampler &&
                   (header.id & 0xffff7f00u) == ORBIS_NGS2_CUSTOM_VOICE_PARAM_PEAK_METER) {
            if (const uint32_t err = ApplyCustomPeakMeterParam(v, p, header.id, header.size)) {
                ctx->rax = err;
                SHIM_RETURN();
            }
        } else if (v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER &&
                   v.rack->kind == RackKind::Sampler &&
                   (header.id & 0xffff7f00u) == ORBIS_NGS2_CUSTOM_VOICE_PARAM_DISTORTION) {
            if (const uint32_t err = ApplyCustomDistortionParam(v, p, header.id, header.size)) {
                ctx->rax = err;
                SHIM_RETURN();
            }
        } else if (v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER &&
                   v.rack->kind == RackKind::Sampler &&
                   (header.id & 0xffff7f00u) == ORBIS_NGS2_CUSTOM_VOICE_PARAM_ENVELOPE) {
            if (const uint32_t err = ApplyCustomEnvelopeParam(ctx, v, p, header.id, header.size)) {
                ctx->rax = err;
                SHIM_RETURN();
            }
        } else if (((v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER && v.rack->kind == RackKind::Sampler) ||
                    (v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER && v.rack->kind == RackKind::Submixer)) &&
                   (header.id & 0xffff7f00u) == ORBIS_NGS2_CUSTOM_VOICE_PARAM_FILTER) {
            if (const uint32_t err = ApplyCustomFilterParam(v, p, header.id, header.size)) {
                ctx->rax = err;
                SHIM_RETURN();
            }
        } else if (((v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER && v.rack->kind == RackKind::Sampler) ||
                    (v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER && v.rack->kind == RackKind::Submixer)) &&
                   (header.id & 0xffff7f00u) == ORBIS_NGS2_CUSTOM_VOICE_PARAM_USER_FX2) {
            if (const uint32_t err = ApplyCustomFx2Param(ctx, v, p, header.id, header.size)) {
                ctx->rax = err;
                SHIM_RETURN();
            }
        } else if (v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER &&
                   v.rack->kind == RackKind::Submixer &&
                   (header.id & 0xffff7f00u) == ORBIS_NGS2_CUSTOM_VOICE_PARAM_REVERB) {
            if (const uint32_t err = ApplyCustomReverbParam(v, p, header.id, header.size)) {
                ctx->rax = err;
                SHIM_RETURN();
            }
        } else if (v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER && v.rack->kind == RackKind::Submixer &&
                   v.custom_delays && (header.id & 0xffff7f00u) == ORBIS_NGS2_CUSTOM_VOICE_PARAM_DELAY) {
            if (const uint32_t err = ApplyCustomDelayParam(v, p, header.id, header.size)) {
                ctx->rax = err;
                SHIM_RETURN();
            }
        } else {
            ApplyParam(ctx, v, p, header.id, header.size);
        }
        if (header.next == 0) break;
        param_addr += (int64_t)header.next;
    }
    if (!(state_before & StatePlaying) && (v.state & StatePlaying)) LogRoute(v);

    ctx->rax = 0;
    SHIM_RETURN();
}

// sceNgs2VoiceGetState(voiceHandle, state, stateSize): sampler-specific layouts, or flags.
void shim_sceNgs2VoiceGetState(GuestContext *ctx) {
    OrbisNgs2Handle v_h = (OrbisNgs2Handle)ctx->rdi;
    uint64_t state_addr = ctx->rsi;
    size_t state_sz = (size_t)ctx->rdx;

    uint8_t* dst = state_sz >= sizeof(OrbisNgs2VoiceState) ? GuestRange(ctx, state_addr, state_sz) : nullptr;
    if (t_in_user_fx) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    if (!dst) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }

    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.voices.find(v_h);
    if (it == g_ngs2.voices.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_VOICE_HANDLE;
        SHIM_RETURN();
    }
    const Voice& v = *it->second;

    auto flags = v.state;
    // Request the next compressed block while already decoded samples still play.
    if (v.rack->kind == RackKind::Sampler && !v.sampler.count && v.sampler.fifo_count && !v.sampler.ended)
        flags |= StateEmpty;

    if (v.rack->kind == RackKind::Sampler && v.rack->rack_id == ORBIS_NGS2_RACK_ID_CUSTOM_SAMPLER) {
        OrbisNgs2CustomSamplerVoiceState s{};
        s.stateFlags = flags;
        const Sampler& smp = v.sampler;
        s.numDecodedSamples = smp.decoded_samples + smp.fifo_count;
        s.decodedDataSize = smp.decoded_bytes;
        if (smp.count) {
            const QueuedBlock& q = smp.queue[smp.head];
            s.userData = q.block.userData;
            s.waveformData = q.data + q.block.dataOffset;
        }
        memset(dst, 0, state_sz);
        memcpy(dst, &s, std::min(state_sz, sizeof(s)));
        if (v.custom_meters) {
            for (uint32_t i = 0; i < v.rack->num_custom_gains; ++i) {
                const uint32_t offset = v.rack->meter_state_offset[i];
                if (offset && offset < state_sz) {
                    memcpy(dst + offset, &v.custom_meters[i].state,
                           std::min(state_sz - offset, sizeof(v.custom_meters[i].state)));
                }
            }
        }
        if (v.custom_envelopes) {
            for (uint32_t i = 0; i < v.rack->num_custom_gains; ++i) {
                const uint32_t offset = v.rack->envelope_state_offset[i];
                if (offset && offset < state_sz) {
                    const OrbisNgs2CustomEnvelopeModuleState state{v.custom_envelopes[i].height, 0};
                    memcpy(dst + offset, &state, std::min(state_sz - offset, sizeof(state)));
                }
            }
        }
        ctx->rax = 0;
        SHIM_RETURN();
    }

    OrbisNgs2SamplerVoiceState s{};
    s.stateFlags = flags;
    if (v.rack->kind == RackKind::Sampler) {
        const Sampler& smp = v.sampler;
        s.envelopeHeight = (v.state & StatePlaying) ? 1.0f : 0.0f;
        s.peakHeight = smp.peak;
        s.numDecodedSamples = smp.decoded_samples + smp.fifo_count;
        s.numDecodedBytes = smp.decoded_bytes;
        if (smp.count) {
            const QueuedBlock& q = smp.queue[smp.head];
            s.userData = q.block.userData;
            s.waveformData = q.data + q.block.dataOffset;
        }
    }
    const size_t n = v.rack->kind == RackKind::Sampler ? sizeof(s) : sizeof(OrbisNgs2VoiceState);
    memset(dst, 0, state_sz);
    memcpy(dst, &s, std::min(state_sz, n));

    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2VoiceGetStateFlags(GuestContext *ctx) {
    OrbisNgs2Handle v_h = (OrbisNgs2Handle)ctx->rdi;
    uint64_t flags_addr = ctx->rsi;

    if (t_in_user_fx) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    if (!flags_addr) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }

    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.voices.find(v_h);
    if (it == g_ngs2.voices.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_VOICE_HANDLE;
        SHIM_RETURN();
    }

    *(uint32_t*)(ctx->mem_base + flags_addr) = it->second->state;
    ctx->rax = 0;
    SHIM_RETURN();
}

// ATRAC9 frame outputs follow superframe geometry. This convention is based on the
// PS5-native waveform parser and has not been verified against the PS4 library.
// Pang passes a null units-per-frame output; optional outputs are inferred from that call.
void shim_sceNgs2GetWaveformFrameInfo(GuestContext *ctx) {
    const uint8_t* format_bytes = GuestRange(ctx, ctx->rdi, sizeof(OrbisNgs2WaveformFormat));
    if (!format_bytes) {
        ctx->rax = ORBIS_NGS2_ERROR_INVALID_WAVEFORM_FORMAT;
        SHIM_RETURN();
    }
    OrbisNgs2WaveformFormat format;
    memcpy(&format, format_bytes, sizeof(format));
    if (format.numChannels == 0 || format.numChannels > MaxChannels ||
        format.sampleRate == 0 || format.sampleRate > 192000) {
        ctx->rax = ORBIS_NGS2_ERROR_INVALID_WAVEFORM_FORMAT;
        SHIM_RETURN();
    }

    uint32_t values[4];
    if (format.waveformType == ORBIS_NGS2_WAVEFORM_TYPE_ATRAC9) {
        const uint32_t config = format.configData;
        const uint32_t rate_index = (config >> 20) & 0xf;
        const uint32_t channel_index = (config >> 17) & 0x7;
        if ((config >> 24) != 0xfe || (config & 0x10000) || channel_index >= 6 ||
            (uint32_t)ChannelConfigs[channel_index].ChannelCount != format.numChannels ||
            (uint32_t)SampleRates[rate_index] != format.sampleRate) {
            ctx->rax = ORBIS_NGS2_ERROR_INVALID_WAVEFORM_FORMAT;
            SHIM_RETURN();
        }
        // The PS5-native parser only documents these three rate indices.
        if (rate_index != 1 && rate_index != 4 && rate_index != 7) {
            ctx->rax = ORBIS_NGS2_ERROR_INVALID_WAVEFORM_SAMPLE_RATE;
            SHIM_RETURN();
        }
        const uint32_t frames = 1u << ((config >> 3) & 3);
        const uint32_t samples = 1u << SamplingRateIndexToFrameSamplesPower[rate_index];
        values[0] = (((config >> 5) & 0x7ff) + 1) * frames;
        values[1] = samples * frames;
        values[2] = frames;
        values[3] = samples;
    } else {
        uint32_t bytes_per_sample;
        switch (format.waveformType) {
        case ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L: bytes_per_sample = 2; break;
        case ORBIS_NGS2_WAVEFORM_TYPE_PCM_I24L: bytes_per_sample = 3; break;
        case ORBIS_NGS2_WAVEFORM_TYPE_PCM_F32L: bytes_per_sample = 4; break;
        case ORBIS_NGS2_WAVEFORM_TYPE_VAG: bytes_per_sample = 0; break;
        default:
            ctx->rax = ORBIS_NGS2_ERROR_UNKNOWN_WAVEFORM_FORMAT;
            SHIM_RETURN();
        }
        values[0] = format.numChannels * bytes_per_sample;
        values[1] = values[2] = 1;
        values[3] = 0;
        if (format.waveformType == ORBIS_NGS2_WAVEFORM_TYPE_VAG) { // one frame of every channel
            values[0] = format.numChannels * PS4_VAG_FRAME_BYTES;
            values[1] = values[3] = PS4_VAG_FRAME_SAMPLES;
        }
    }

    const uint64_t addresses[4] = {ctx->rsi, ctx->rdx, ctx->rcx, ctx->r8};
    uint8_t* outputs[4] = {};
    bool any_output = false;
    for (unsigned i = 0; i < 4; ++i) {
        if (!addresses[i]) continue;
        any_output = true;
        outputs[i] = GuestRange(ctx, addresses[i], sizeof(uint32_t));
        if (!outputs[i]) {
            ctx->rax = ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
            SHIM_RETURN();
        }
    }
    if (!any_output) {
        ctx->rax = ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }
    for (unsigned i = 0; i < 4; ++i) {
        if (outputs[i]) memcpy(outputs[i], &values[i], sizeof(values[i]));
    }
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2ParseWaveformData(GuestContext *ctx) {
    uint64_t data_addr = ctx->rdi;
    size_t data_sz = (size_t)ctx->rsi;
    uint64_t out_info_addr = ctx->rdx;

    if (!out_info_addr) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }

    auto* info = (OrbisNgs2WaveformInfo*)(ctx->mem_base + out_info_addr);
    memset(info, 0, sizeof(*info));
    info->format.waveformType = 0x12; // PCM 16-bit LE
    info->format.numChannels = 2;
    info->format.sampleRate = 48000;
    info->dataSize = (uint32_t)data_sz;
    info->numSamples = data_sz >= 4 ? (uint32_t)(data_sz / 4) : 0;
    info->numBlocks = 1;
    info->aBlock[0].numSamples = info->numSamples;
    info->aBlock[0].dataSize = (uint32_t)data_sz;

    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2CalcWaveformBlock(GuestContext *ctx) {
    uint64_t fmt_addr = ctx->rdi;
    uint32_t sample_pos = (uint32_t)ctx->rsi;
    uint32_t num_samples = (uint32_t)ctx->rdx;
    uint64_t out_block_addr = ctx->rcx;

    if (!out_block_addr) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }

    auto* block = (OrbisNgs2WaveformBlock*)(ctx->mem_base + out_block_addr);
    memset(block, 0, sizeof(*block));
    block->numSamples = num_samples;
    block->dataOffset = sample_pos * 4;

    ctx->rax = 0;
    SHIM_RETURN();
}

// sceNgs2RackCreate(systemHandle, rackId, option, bufferInfo, outHandle): the context lives in
// the caller's buffer.
void shim_sceNgs2RackCreate(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2RackCreate");
    OrbisNgs2Handle sys_h = (OrbisNgs2Handle)ctx->rdi;
    uint32_t rack_id = (uint32_t)ctx->rsi;
    uint64_t opt_addr = ctx->rdx;
    uint64_t info_addr = ctx->rcx;
    uint64_t out_h_addr = ctx->r8;

    if (!out_h_addr) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }

    std::unique_lock<std::mutex> lock(g_ngs2.mtx);
    auto sys_it = g_ngs2.systems.find(sys_h);
    if (sys_it == g_ngs2.systems.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
        SHIM_RETURN();
    }
    if (sys_it->second.rendering) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }

    OrbisNgs2RackOption norm = NormalizeRackOption(
        opt_addr ? (const OrbisNgs2RackOption*)(ctx->mem_base + opt_addr) : nullptr, sys_it->second);
    const RackModel model = IdentifyRack(ctx, rack_id, opt_addr);
    ContextBuffer buf;
    const size_t req_sz = RackBufferSize(norm, model);
    if (!req_sz) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    if (uint32_t err = TakeCallerBuffer(ctx, info_addr, req_sz, &buf)) {
        ctx->rax = (uint64_t)err;
        SHIM_RETURN();
    }

    ++sys_it->second.pending_rack_creates;
    OrbisNgs2Handle rack_h = RegisterRack(sys_it->second, rack_id, norm, buf, model, ctx);
    if (!rack_h) {
        --sys_it->second.pending_rack_creates;
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    Rack& rack = g_ngs2.racks.at(rack_h);
    const int32_t setup_result = SetupFx2Rack(ctx, rack, lock);
    sys_it = g_ngs2.systems.find(sys_h);
    if (setup_result != 0) {
        CleanupFx2Rack(ctx, rack, lock);
        ReleaseRack(rack);
        sys_it = g_ngs2.systems.find(sys_h);
        if (sys_it != g_ngs2.systems.end()) {
            auto& racks = sys_it->second.racks;
            racks.erase(std::remove(racks.begin(), racks.end(), &rack), racks.end());
            --sys_it->second.pending_rack_creates;
        }
        g_ngs2.racks.erase(rack_h);
        ctx->rax = (uint32_t)setup_result;
        SHIM_RETURN();
    }
    if (sys_it != g_ngs2.systems.end()) --sys_it->second.pending_rack_creates;
    *(OrbisNgs2Handle*)(ctx->mem_base + out_h_addr) = rack_h;
    fprintf(stderr, "[ngs2] RackCreate: sys=0x%llx, rack_id=0x%x, handle=0x%llx, voices=%u, buf=0x%llx (%llu bytes)\n",
            (unsigned long long)sys_h, rack_id, (unsigned long long)rack_h, norm.maxVoices,
            (unsigned long long)buf.addr, (unsigned long long)buf.size);

    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2SystemQueryBufferSize(GuestContext *ctx) {
    if (!ctx->rsi) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }
    OrbisNgs2SystemOption norm{};
    if (ctx->rdi) {
        norm = *(const OrbisNgs2SystemOption*)(ctx->mem_base + ctx->rdi);
    }
    if (norm.maxGrainSamples == 0) norm.maxGrainSamples = 512;
    auto* out = (OrbisNgs2ContextBufferInfo*)(ctx->mem_base + ctx->rsi);
    memset(out, 0, sizeof(*out));
    out->hostBufferSize = SystemBufferSize(norm);
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2RackQueryBufferSize(GuestContext *ctx) {
    if (!ctx->rdx) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }
    OrbisNgs2RackOption norm{};
    if (ctx->rsi) {
        const uint8_t* bytes = GuestRange(ctx, ctx->rsi, sizeof(norm));
        if (!bytes) {
            ctx->rax = ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
            SHIM_RETURN();
        }
        memcpy(&norm, bytes, sizeof(norm));
    }
    if (norm.maxVoices == 0) norm.maxVoices = 64;
    const RackModel model = IdentifyRack(ctx, (uint32_t)ctx->rdi, ctx->rsi);
    const size_t req_sz = RackBufferSize(norm, model);
    if (!req_sz) {
        ctx->rax = ORBIS_NGS2_ERROR_FAIL;
        SHIM_RETURN();
    }
    auto* out = (OrbisNgs2ContextBufferInfo*)(ctx->mem_base + ctx->rdx);
    memset(out, 0, sizeof(*out));
    out->hostBufferSize = req_sz;
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2SystemGetInfo(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2SystemGetInfo");
    OrbisNgs2Handle h = (OrbisNgs2Handle)ctx->rdi;
    uint64_t info_addr = ctx->rsi;
    size_t sz = (size_t)ctx->rdx;
    if (!info_addr || sz < sizeof(OrbisNgs2SystemInfo)) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }
    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.systems.find(h);
    if (it == g_ngs2.systems.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
        SHIM_RETURN();
    }
    auto* info = (OrbisNgs2SystemInfo*)(ctx->mem_base + info_addr);
    memset(info, 0, sz);
    memcpy(info->name, it->second.option.name, sizeof(info->name));
    info->systemHandle = h;
    info->uid = it->second.uid;
    info->minGrainSamples = MinGrainSamples;
    info->maxGrainSamples = it->second.option.maxGrainSamples;
    info->numGrainSamples = it->second.option.numGrainSamples;
    info->sampleRate = it->second.option.sampleRate;
    info->stateFlags = StateInUse;
    info->rackCount = (uint32_t)it->second.racks.size();
    info->renderCount = it->second.render_count;
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2RackGetInfo(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2RackGetInfo");
    OrbisNgs2Handle h = (OrbisNgs2Handle)ctx->rdi;
    uint64_t info_addr = ctx->rsi;
    size_t sz = (size_t)ctx->rdx;
    if (!info_addr || sz < sizeof(OrbisNgs2RackInfo)) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
        SHIM_RETURN();
    }
    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.racks.find(h);
    if (it == g_ngs2.racks.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_RACK_HANDLE;
        SHIM_RETURN();
    }
    auto* info = (OrbisNgs2RackInfo*)(ctx->mem_base + info_addr);
    memset(info, 0, sz);
    memcpy(info->name, it->second.option.name, sizeof(info->name));
    info->rackHandle = h;
    info->ownerSystemHandle = it->second.system_handle;
    info->rackId = it->second.rack_id;
    info->maxVoices = it->second.option.maxVoices;
    info->maxGrainSamples = it->second.option.maxGrainSamples;
    info->stateFlags = StateInUse;
    info->activeVoiceCount = (uint32_t)std::count_if(it->second.voices.begin(), it->second.voices.end(),
                                                     [](const Voice& v) { return (v.state & StateInUse) != 0; });
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2SystemLock(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2SystemUnlock(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2RackLock(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2RackUnlock(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2VoiceGetOwner(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2VoiceGetOwner");
    OrbisNgs2Handle v_h = (OrbisNgs2Handle)ctx->rdi;
    uint64_t out_rack_addr = ctx->rsi;
    uint64_t out_voice_id_addr = ctx->rdx;

    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.voices.find(v_h);
    if (it == g_ngs2.voices.end()) {
        ctx->rax = (uint64_t)ORBIS_NGS2_ERROR_INVALID_VOICE_HANDLE;
        SHIM_RETURN();
    }

    if (out_rack_addr) *(OrbisNgs2Handle*)(ctx->mem_base + out_rack_addr) = it->second->rack->handle;
    if (out_voice_id_addr) *(uint32_t*)(ctx->mem_base + out_voice_id_addr) = it->second->voice_index;

    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2SystemSetUserData(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2SystemSetUserData");
    OrbisNgs2Handle h = (OrbisNgs2Handle)ctx->rdi;
    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.systems.find(h);
    if (it != g_ngs2.systems.end()) it->second.user_data = ctx->rsi;
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2SystemGetUserData(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2SystemGetUserData");
    OrbisNgs2Handle h = (OrbisNgs2Handle)ctx->rdi;
    if (ctx->rsi) {
        std::lock_guard<std::mutex> lock(g_ngs2.mtx);
        auto it = g_ngs2.systems.find(h);
        *(uint64_t*)(ctx->mem_base + ctx->rsi) = (it != g_ngs2.systems.end()) ? it->second.user_data : 0;
    }
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2RackSetUserData(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2RackSetUserData");
    OrbisNgs2Handle h = (OrbisNgs2Handle)ctx->rdi;
    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    auto it = g_ngs2.racks.find(h);
    if (it != g_ngs2.racks.end()) it->second.user_data = ctx->rsi;
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNgs2RackGetUserData(GuestContext *ctx) {
    NGS2_REFUSE_IN_USER_FX("sceNgs2RackGetUserData");
    OrbisNgs2Handle h = (OrbisNgs2Handle)ctx->rdi;
    if (ctx->rsi) {
        std::lock_guard<std::mutex> lock(g_ngs2.mtx);
        auto it = g_ngs2.racks.find(h);
        *(uint64_t*)(ctx->mem_base + ctx->rsi) = (it != g_ngs2.racks.end()) ? it->second.user_data : 0;
    }
    ctx->rax = 0;
    SHIM_RETURN();
}

void ps4_ngs2_perf_totals(Ps4Ngs2Perf *out) {
    std::lock_guard<std::mutex> lock(g_ngs2.mtx);
    *out = g_ngs2.perf.total;
}

} // extern "C"

// VAG waveforms, the delay module and the titles' submixer effects. Part of main.cpp, inside its
// anonymous namespace, for its fixtures.

// ---- VAG ----

// The decoder against hand-made frames, whose values follow from the format alone.
void TestVagDecoder() {
    float out[PS4_VAG_FRAME_SAMPLES];
    // Predictor 0: the codes themselves, low half of a byte first, times 4096 >> shift.
    {
        const uint8_t frame[16] = {0x00, 0x00, 0x21, 0x78, 0xF0};
        float history[4] = {};
        ps4_vag_decode_frame(frame, history, out, 1);
        const float want[6] = {4096, 8192, -32768, 28672, 0, -4096};
        for (int i = 0; i < 6; ++i) CHECK(out[i] * 32768.0f == want[i]);
        for (uint32_t i = 6; i < PS4_VAG_FRAME_SAMPLES; ++i) CHECK(out[i] == 0.0f);
        const uint8_t shifted[16] = {0x0C, 0x00, 0x21, 0x78, 0xF0};
        ps4_vag_decode_frame(shifted, history, out, 1);
        const float small[6] = {1, 2, -8, 7, 0, -1};
        for (int i = 0; i < 6; ++i) CHECK(out[i] * 32768.0f == small[i]);
    }
    // Predictor 1 (15/16 of the last sample): 4096 dies away.
    {
        const uint8_t frame[16] = {0x10, 0x00, 0x01};
        float history[4] = {};
        ps4_vag_decode_frame(frame, history, out, 1);
        const float want[5] = {4096, 3840, 3600, 3375, 3164.0625f};
        for (int i = 0; i < 5; ++i) CHECK(out[i] * 32768.0f == want[i]);
        // The next frame goes on from there.
        const float last = history[0];
        ps4_vag_decode_frame(frame, history, out, 1);
        CHECK(out[0] * 32768.0f == 4096 + last * 0.9375f);
    }
    // Predictor 2 (115/64, -52/64), predictor 4 (122/64, -60/64).
    {
        const uint8_t frame[16] = {0x24, 0x00, 0x01};
        float history[4] = {};
        ps4_vag_decode_frame(frame, history, out, 1);
        CHECK(out[0] * 32768.0f == 256 && out[1] * 32768.0f == 460);
        CHECK(out[2] * 32768.0f == 460 * 1.796875f - 256 * 0.8125f);
        const uint8_t four[16] = {0x44, 0x00, 0x01};
        float h4[4] = {};
        ps4_vag_decode_frame(four, h4, out, 1);
        CHECK(out[1] * 32768.0f == 488 && out[2] * 32768.0f == 488 * 1.90625f - 256 * 0.9375f);
    }
    // HE-VAG: predictor 39 is 7 in byte 0 and 2 in byte 1, and uses 4 samples. Byte 1's low half is
    // a flag, which changes nothing unless it is 7.
    {
        const uint8_t frame[16] = {0x76, 0x21, 0x13, 0x7F, 0x02, 0xE0, 0x55, 0xA1, 0x00, 0x90, 0x3C};
        const double c[4] = {13021 / 8192.0, -3044 / 8192.0, -3792 / 8192.0, 1267 / 8192.0};
        float history[4] = {100, -200, 300, -400};
        double h[4] = {100, -200, 300, -400};
        ps4_vag_decode_frame(frame, history, out, 1);
        for (uint32_t i = 0; i < PS4_VAG_FRAME_SAMPLES; ++i) {
            int code = i & 1 ? frame[2 + i / 2] >> 4 : frame[2 + i / 2] & 15;
            if (code > 7) code -= 16;
            const double x = code * 64 + h[0] * c[0] + h[1] * c[1] + h[2] * c[2] + h[3] * c[3];
            h[3] = h[2], h[2] = h[1], h[1] = h[0], h[0] = x;
            CHECK(std::fabs(out[i] * 32768.0 - x) < 0.01);
        }
    }
    // An end frame has no samples; predictors over 127 read as 0; full scale limits the output,
    // not the history.
    {
        const uint8_t end[16] = {0x10, 0x07, 0x77, 0x77};
        float history[4] = {1, 2, 3, 4};
        ps4_vag_decode_frame(end, history, out, 1);
        for (float x : out) CHECK(x == 0.0f);
        for (float x : history) CHECK(x == 0.0f);
        const uint8_t odd[16] = {0x1C, 0x90, 0x07};
        ps4_vag_decode_frame(odd, history, out, 1);
        CHECK(out[0] * 32768.0f == 7 && out[1] == 0.0f);
        const uint8_t loud[16] = {0x40, 0x00, 0x77, 0x77, 0x88};
        ps4_vag_decode_frame(loud, history, out, 1);
        CHECK(out[3] == 1.0f);
        float quiet[4] = {70000, 0, 0, 0};
        const uint8_t hold[16] = {0x10};
        ps4_vag_decode_frame(hold, quiet, out, 1);
        CHECK(out[0] == 1.0f && out[1] == 1.0f && out[27] < 1.0f); // 65625, 61523.4, ...
    }
    // Damaged data: the history stays within PS4_VAG_HISTORY_LIMIT whatever the frames and whatever
    // it held, so no frame after it decodes to something that is no number.
    {
        uint32_t seed = 12345;
        for (uint32_t predictor = 0; predictor < 128; ++predictor) {
            float history[4] = {3.0e38f, -3.0e38f, 3.0e38f, -3.0e38f};
            for (int n = 0; n < 200; ++n) {
                uint8_t frame[16];
                for (uint8_t& b : frame) b = (uint8_t)((seed = seed * 1664525u + 1013904223u) >> 24);
                frame[0] = (uint8_t)((predictor & 0xF) << 4); // shift 0: the largest codes
                frame[1] = (uint8_t)(predictor & 0xF0);       // flag 0
                ps4_vag_decode_frame(frame, history, out, 1);
                for (float x : out) CHECK(x >= -1.0f && x <= 1.0f);
                for (float x : history) CHECK(x >= -PS4_VAG_HISTORY_LIMIT && x <= PS4_VAG_HISTORY_LIMIT);
            }
        }
        float bad[4] = {NAN, 0, 0, 0};
        const uint8_t frame[16] = {0x10, 0x00, 0x01};
        ps4_vag_decode_frame(frame, bad, out, 1);
        for (float x : out) CHECK(x >= -1.0f && x <= 1.0f);
    }
    // Two channels side by side.
    {
        const uint8_t frame[16] = {0x00, 0x00, 0x21};
        float history[4] = {}, pair[PS4_VAG_FRAME_SAMPLES * 2];
        for (float &x : pair) x = 9.0f;
        ps4_vag_decode_frame(frame, history, pair + 1, 2);
        CHECK(pair[0] == 9.0f && pair[1] * 32768.0f == 4096 && pair[2] == 9.0f && pair[3] * 32768.0f == 8192);
    }
    printf("[+] VAG decoder: predictors, shift, history, HE-VAG, end frames and limits\n");
}

// Writes `frames` frames for each of `channels` channels at `addr`: codes, predictors (plain and
// HE-VAG) and a shift that differ by channel and frame, ending with no end frame.
void WriteVag(uint64_t addr, uint32_t frames, uint32_t channels) {
    const uint32_t predictors[5] = {2, 39, 4, 60, 1};
    uint32_t rnd = 12345;
    for (uint32_t i = 0; i < frames * channels; ++i) {
        uint8_t *frame = At<uint8_t>(addr + i * PS4_VAG_FRAME_BYTES);
        const uint32_t predictor = predictors[(i * 7 + i % channels) % 5];
        frame[0] = (uint8_t)((predictor & 15) << 4 | (6 + i % 3));
        frame[1] = (uint8_t)(predictor & 0xF0);
        for (int b = 2; b < 16; ++b) frame[b] = (uint8_t)((rnd = rnd * 1103515245u + 12345u) >> 16);
    }
}

std::vector<float> DecodeVagRef(uint64_t addr, uint32_t frames, uint32_t channels, uint32_t passes = 1) {
    std::vector<float> out((size_t)frames * passes * PS4_VAG_FRAME_SAMPLES * channels);
    float history[8][4] = {};
    float *at = out.data();
    for (uint32_t p = 0; p < passes; ++p)
        for (uint32_t i = 0; i < frames; ++i, at += PS4_VAG_FRAME_SAMPLES * channels)
            for (uint32_t c = 0; c < channels; ++c)
                ps4_vag_decode_frame(At<uint8_t>(addr + (i * channels + c) * PS4_VAG_FRAME_BYTES), history[c], at + c,
                                     channels);
    return out;
}

bool Near(float a, float b) { return std::fabs(a - b) < 1e-6f; }

// Renders until the voice ends (or `most` renders) and returns the stereo samples.
std::vector<float> RenderAll(const Graph &g, OrbisNgs2Handle voice, uint32_t most = 64) {
    std::vector<float> out;
    for (uint32_t r = 0; r < most && Flags(voice); ++r) {
        const float *x = Render(g);
        out.insert(out.end(), x, x + kGrain * 2);
    }
    return out;
}

void PlayVag(OrbisNgs2Handle voice, uint32_t channels, uint32_t rate,
             const std::vector<std::vector<OrbisNgs2WaveformBlock>> &lists) {
    Params p;
    Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_VAG, channels, rate);
    uint32_t slot = 0;
    for (const auto &l : lists) Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE, l, slot++);
    Blocks(p, kWave, 0, {}, slot);
    Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
    CHECK(p.Send(voice) == 0);
}

void TestVagVoices() {
    constexpr uint32_t F = PS4_VAG_FRAME_SAMPLES, B = PS4_VAG_FRAME_BYTES;
    Graph g = CreateGraph();
    const OrbisNgs2Handle v = g.voices[0];
    // Mono, sample for sample, across renders that do not end on frames.
    WriteVag(kWave, 40, 1);
    const std::vector<float> mono = DecodeVagRef(kWave, 40, 1);
    PlayVag(v, 1, 48000, {{Block(0, 40 * B, 0)}});
    std::vector<float> got = RenderAll(g, v);
    CHECK(Flags(v) == 0 && got.size() / 2 >= 40 * F);
    for (uint32_t i = 0; i < got.size() / 2; ++i)
        CHECK(Near(got[i * 2], i < 40 * F ? mono[i] : 0.0f) && got[i * 2 + 1] == 0.0f);
    // Again: nothing of the last waveform is left in the decoder.
    PlayVag(v, 1, 48000, {{Block(0, 40 * B, 0)}});
    CHECK(RenderAll(g, v) == got);
    // Cut off half way, then again.
    PlayVag(v, 1, 48000, {{Block(0, 40 * B, 0)}});
    Render(g);
    const OrbisNgs2SamplerVoiceState state = State(v);
    CHECK(state.numDecodedSamples == kGrain && state.numDecodedBytes % B == 0 && state.numDecodedBytes >= 9 * B);
    {
        Params p;
        CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_STOP).Send(v) == 0);
    }
    const float *silence = Render(g);
    for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(silence[i] == 0.0f);
    PlayVag(v, 1, 48000, {{Block(0, 40 * B, 0)}});
    CHECK(RenderAll(g, v) == got);
    // The same data in blocks of any number of frames sounds the same: no seam between them.
    PlayVag(v, 1, 48000, {{Block(0, 3 * B, 0), Block(3 * B, 10 * B, 0)}, {Block(13 * B, B, 0)}, {Block(14 * B, 26 * B, 0)}});
    CHECK(RenderAll(g, v) == got);

    // Skipped samples, a sample count inside a frame, and a partial frame behind the last.
    PlayVag(v, 1, 48000, {{Block(0, 40 * B, 300, 37)}});
    got = RenderAll(g, v);
    for (uint32_t i = 0; i < got.size() / 2; ++i) CHECK(Near(got[i * 2], i < 300 ? mono[37 + i] : 0.0f));
    PlayVag(v, 1, 48000, {{Block(0, 5 * B + 9, 0)}});
    got = RenderAll(g, v);
    for (uint32_t i = 0; i < got.size() / 2; ++i) CHECK(Near(got[i * 2], i < 5 * F ? mono[i] : 0.0f));

    // A loop: the decoder runs on through it, 1 + 3 passes.
    const std::vector<float> loop = DecodeVagRef(kWave, 12, 1, 4);
    PlayVag(v, 1, 48000, {{Block(0, 12 * B, 0, 0, 3)}});
    got = RenderAll(g, v);
    for (uint32_t i = 0; i < got.size() / 2; ++i) CHECK(Near(got[i * 2], i < loop.size() ? loop[i] : 0.0f));

    // Stereo: a frame of the left channel, a frame of the right.
    WriteVag(kWave, 30, 2);
    const std::vector<float> stereo = DecodeVagRef(kWave, 30, 2);
    PlayVag(v, 2, 48000, {{Block(0, 60 * B, 0)}});
    got = RenderAll(g, v);
    for (uint32_t i = 0; i < got.size(); ++i) CHECK(Near(got[i], i < stereo.size() ? stereo[i] : 0.0f));

    // Half the system's rate: every other sample is the waveform's, the ones between their mean.
    WriteVag(kWave, 20, 1);
    const std::vector<float> half = DecodeVagRef(kWave, 20, 1);
    PlayVag(v, 1, 24000, {{Block(0, 20 * B, 0)}});
    got = RenderAll(g, v);
    for (uint32_t i = 0; i + 1 < half.size(); ++i) {
        CHECK(Near(got[i * 4], half[i]));
        CHECK(Near(got[i * 4 + 2], (half[i] + half[i + 1]) * 0.5f));
    }
    // Two voices at once add up, each with its own history.
    PlayVag(v, 1, 48000, {{Block(0, 20 * B, 0)}});
    PlayVag(g.voices[1], 1, 48000, {{Block(0, 20 * B, 0)}});
    got = RenderAll(g, v);
    for (uint32_t i = 0; i < half.size(); ++i) CHECK(Near(got[i * 2], 2.0f * half[i]));
    // From VAG to PCM and back.
    WritePcm16(kWave + 0x4000, kGrain, 1);
    {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 1, 48000);
        Blocks(p, kWave + 0x4000, 0, {Block(0, kGrain * 2, 0)});
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(v) == 0);
    }
    const float *pcm = Render(g);
    for (uint32_t i = 0; i < kGrain; ++i) CHECK(pcm[i * 2] == Pcm16(i, 0));

    // The switch: silent as before, but the voice ends.
    setenv("PS4_NGS2_VAG", "0", 1);
    PlayVag(g.voices[2], 1, 48000, {{Block(0, 20 * B, 0)}});
    got = RenderAll(g, g.voices[2]);
    for (float x : got) CHECK(x == 0.0f);
    CHECK(Flags(g.voices[2]) == 0);
    unsetenv("PS4_NGS2_VAG");

    auto *format = At<OrbisNgs2WaveformFormat>(kOption);
    auto *out = At<uint32_t>(kState);
    *format = {ORBIS_NGS2_WAVEFORM_TYPE_VAG, 2, 48000, 0, 0, 0};
    CHECK(Call(shim_sceNgs2GetWaveformFrameInfo, kOption, kState, kState + 4, kState + 8, kState + 12) == 0);
    CHECK(out[0] == 32 && out[1] == 28 && out[2] == 1 && out[3] == 28);
    DestroyGraph(g);
    printf("[+] VAG voices: mono, stereo, blocks, loops, skips, rates, restarts and the switch\n");
}

// A sine through a resampled, looped and block-split voice has no jump at a render's, a block's or
// a loop's edge: its second difference stays that of the sine.
void TestNoClicks() {
    constexpr uint32_t kPeriod = 100, kFrames = 2400; // 441 Hz at 44.1 kHz, whole periods
    for (uint32_t i = 0; i < kFrames; ++i)
        At<int16_t>(kWave)[i] = (int16_t)std::lrint(16000.0 * std::sin(2 * M_PI * i / kPeriod));
    Graph g = CreateGraph();
    for (uint32_t rate : {44100u, 48000u, 22050u}) {
        Params p;
        Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 1, rate);
        Blocks(p, kWave, ORBIS_NGS2_WAVEFORM_BLOCKS_FLAG_QUEUE,
               {Block(0, 1400, 0), Block(1400, 3400, 0), Block(0, kFrames * 2, 0, 0, 1)});
        Blocks(p, kWave, 0, {}, 1);
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(g.voices[0]) == 0);
        const std::vector<float> x = RenderAll(g, g.voices[0], 100);
        const uint32_t played = (uint32_t)((uint64_t)kFrames * 3 * 48000 / rate) - 4;
        CHECK(x.size() / 2 >= played);
        // Linear resampling bends the line at each input sample: by up to one step's worth.
        const double bend = 2.0 * 0.5 * std::pow(2 * M_PI / kPeriod, 2) + 2.0 / 32768;
        for (uint32_t i = 2; i < played; ++i)
            CHECK(std::fabs(x[i * 2] - 2 * x[(i - 1) * 2] + x[(i - 2) * 2]) < bend);
    }
    DestroyGraph(g);
    printf("[+] no clicks at the edges of renders, blocks and loops\n");
}

// ---- The delay module ----

struct DelayRack {
    OrbisNgs2Handle rack = 0;
    OrbisNgs2Handle voice = 0;
};

DelayRack CreateDelay(const Graph &g, uint32_t channels) {
    auto *opt = At<OrbisNgs2CustomSubmixerRackOption>(kOption);
    memset(opt, 0, sizeof(*opt));
    opt->rackOption.size = sizeof(*opt);
    opt->rackOption.maxVoices = 1;
    opt->rackOption.maxPorts = 1;
    opt->rackOption.maxMatrices = 1;
    opt->numBuffers = 1;
    opt->numModules = 1;
    opt->maxInputs = 1;
    opt->maxChannels = channels;
    opt->modules[0].moduleId = ORBIS_NGS2_CUSTOM_MODULE_ID_DELAY;
    opt->modules[0].option = kLevels; // size, type, taps, longest time
    const uint32_t option[5] = {20, 1, 8, 0x447A0000, 0};
    memcpy(At<uint8_t>(kLevels), option, sizeof(option));
    SetBufferInfo(kRackBuf + 3 * 0x2000, 0x8000);
    CHECK(Call(shim_sceNgs2RackCreate, g.system, ORBIS_NGS2_RACK_ID_CUSTOM_SUBMIXER, kOption, kInfo, kOut) == 0);
    DelayRack d;
    d.rack = OutHandle();
    d.voice = VoiceOf(d.rack, 0);
    Params p;
    OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
    setup.numInputChannels = setup.numOutputChannels = channels;
    p.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, setup);
    Patch(p, 0, g.mastering);
    Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
    CHECK(p.Send(d.voice) == 0);
    return d;
}

OrbisNgs2CustomVoiceDelayParam DelayParam(float dry, float wet, float feedback,
                                          const std::vector<OrbisNgs2CustomDelayTap> &taps) {
    OrbisNgs2CustomVoiceDelayParam d{};
    d.dryLevel = dry;
    d.wetLevel = wet;
    d.inputLevel = 1.0f;
    d.feedbackLevel = feedback;
    d.numTaps = (uint32_t)taps.size();
    std::copy(taps.begin(), taps.end(), d.taps);
    return d;
}

uint32_t SetDelay(OrbisNgs2Handle voice, const OrbisNgs2CustomVoiceDelayParam &d) {
    Params p;
    return p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DELAY, d).Send(voice);
}

// Plays `frames` frames of one value on `channels` channels of a sampler voice into `dest`.
void PlayConstant(OrbisNgs2Handle voice, OrbisNgs2Handle dest, uint32_t channels, uint32_t frames, int16_t value) {
    for (uint32_t i = 0; i < frames * channels; ++i) At<int16_t>(kWave)[i] = value;
    Params p;
    Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, channels, 48000);
    Blocks(p, kWave, 0, {Block(0, frames * channels * 2, 0)});
    Patch(p, 0, dest);
    Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
    CHECK(p.Send(voice) == 0);
}

std::vector<float> RenderMany(const Graph &g, uint32_t renders, uint32_t channels = 2) {
    std::vector<float> out;
    for (uint32_t r = 0; r < renders; ++r) {
        CHECK(RenderTo(g, ORBIS_NGS2_WAVEFORM_TYPE_PCM_F32L, channels, kGrain * channels * sizeof(float)) == 0);
        out.insert(out.end(), At<float>(kOutBuf), At<float>(kOutBuf) + kGrain * channels);
    }
    return out;
}

void TestDelay() {
    const OrbisNgs2CustomDelayTap two[2] = {{0.5f, 10.0f}, {0.25f, 25.0f}}; // 480 and 1200 frames
    {
        Graph g = CreateGraph(1);
        const DelayRack d = CreateDelay(g, 2);
        // No parameter yet: the bus passes what it gets.
        PlayConstant(g.voices[0], d.rack, 2, 1, 16384);
        std::vector<float> x = RenderMany(g, 8);
        for (uint32_t i = 0; i < x.size() / 2; ++i) CHECK(x[i * 2] == (i == 0 ? 0.5f : 0.0f));

        // Dry and two taps.
        CHECK(SetDelay(d.voice, DelayParam(1.0f, 1.0f, 0.0f, {two[0], two[1]})) == 0);
        PlayConstant(g.voices[0], d.rack, 2, 1, 16384);
        x = RenderMany(g, 8);
        for (uint32_t i = 0; i < x.size() / 2; ++i) {
            const float want = i == 0 ? 0.5f : i == 480 ? 0.25f : i == 1200 ? 0.125f : 0.0f;
            CHECK(Near(x[i * 2], want) && Near(x[i * 2 + 1], want));
        }
        // A voice that is stopped and set up again does not play the echoes of what it got before.
        PlayConstant(g.voices[0], d.rack, 2, 1, 16384);
        RenderMany(g, 1); // kGrain frames: the echoes at 480 and 1200 frames are still in the line
        {
            Params p;
            Event(p, ORBIS_NGS2_VOICE_EVENT_KILL);
            CHECK(p.Send(d.voice) == 0);
            Params again;
            OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
            setup.numInputChannels = setup.numOutputChannels = 2;
            again.Add(ORBIS_NGS2_CUSTOM_SUBMIXER_VOICE_PARAM_SETUP, setup);
            Event(again, ORBIS_NGS2_VOICE_EVENT_PLAY);
            CHECK(again.Send(d.voice) == 0);
        }
        x = RenderMany(g, 8);
        for (float y : x) CHECK(y == 0.0f);
        // Values that print long (a title's garbage) do not overrun the log line.
        {
            std::vector<OrbisNgs2CustomDelayTap> wide(ORBIS_NGS2_CUSTOM_DELAY_MAX_TAPS, {-1e30f, 10.0f});
            SetDelay(d.voice, DelayParam(-1e30f, -1e30f, -1e30f, wide));
        }
        // A tap moved further out makes the line longer: the echo already on its way still comes.
        CHECK(SetDelay(d.voice, DelayParam(1.0f, 1.0f, 0.0f, {two[0]})) == 0);
        RenderMany(g, 8);
        PlayConstant(g.voices[0], d.rack, 2, 1, 16384);
        RenderMany(g, 1);
        CHECK(SetDelay(d.voice, DelayParam(1.0f, 1.0f, 0.0f, {two[0], {0.5f, 60.0f}})) == 0); // 2880 frames
        x = RenderMany(g, 2);
        for (uint32_t i = 0; i < x.size() / 2; ++i) CHECK(Near(x[i * 2], i == 480 - kGrain ? 0.25f : 0.0f));
        // Wet only, at half the input level, through a feedback: echoes of echoes.
        OrbisNgs2CustomVoiceDelayParam q = DelayParam(0.0f, 1.0f, 0.5f, {{1.0f, 10.0f}});
        q.inputLevel = 0.5f;
        CHECK(SetDelay(d.voice, q) == 0);
        RenderMany(g, 8); // the levels settle
        PlayConstant(g.voices[0], d.rack, 2, 1, 16384);
        x = RenderMany(g, 8);
        for (uint32_t i = 0; i < x.size() / 2; ++i) {
            const float want = i == 0 || i % 480 ? 0.0f : 0.25f * std::pow(0.5f, (float)(i / 480 - 1));
            CHECK(Near(x[i * 2], want));
        }
        // Reading the parameter back.
        {
            Params p;
            p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DELAY | 0x8000, OrbisNgs2CustomVoiceDelayParam{});
            CHECK(p.Send(d.voice) == 0);
            const auto *r = At<OrbisNgs2CustomVoiceDelayParam>(kParams);
            CHECK(r->wetLevel == 1.0f && r->inputLevel == 0.5f && r->numTaps == 1 && r->taps[0].delayTime == 10.0f);
        }
        // Parameters that are wrong change nothing.
        q.wetLevel = NAN;
        CHECK(SetDelay(d.voice, q) == ORBIS_NGS2_ERROR_FAIL);
        {
            Params p;
            OrbisNgs2VoiceEventParam tiny{};
            CHECK(p.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DELAY, tiny).Send(d.voice) ==
                  ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE);
            Params other;
            CHECK(other.Add(ORBIS_NGS2_CUSTOM_VOICE_PARAM_DELAY + 1, DelayParam(1, 0, 0, {})).Send(d.voice) ==
                  ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID);
        }
        // A feedback that would grow without end is held under it.
        CHECK(SetDelay(d.voice, DelayParam(0.0f, 1.0f, 1.0f, {{1.0f, 10.0f}, {1.0f, 20.0f}})) == 0);
        PlayConstant(g.voices[0], d.rack, 2, 100, 16384);
        float early = 0.0f, late = 0.0f;
        for (uint32_t r = 0; r < 800; ++r) {
            const float *y = Render(g);
            for (uint32_t i = 0; i < kGrain * 2; ++i) {
                CHECK(std::isfinite(y[i]));
                float &peak = r < 100 ? early : late;
                if (r < 100 || r >= 700) peak = std::max(peak, std::fabs(y[i]));
            }
        }
        CHECK(early > 0.1f && late < early && late < 1.0f);
        // Levels move across a render, not at its edge.
        CHECK(SetDelay(d.voice, DelayParam(1.0f, 0.0f, 0.0f, {{1.0f, 1000.0f}})) == 0);
        RenderMany(g, 2);
        PlayConstant(g.voices[0], d.rack, 2, kGrain * 6, 16384);
        x = RenderMany(g, 2);
        CHECK(SetDelay(d.voice, DelayParam(0.0f, 0.0f, 0.0f, {{1.0f, 1000.0f}})) == 0);
        const std::vector<float> rest = RenderMany(g, 2);
        x.insert(x.end(), rest.begin(), rest.end());
        for (uint32_t i = 1; i < x.size() / 2; ++i) CHECK(std::fabs(x[i * 2] - x[i * 2 - 2]) < 0.5f / kGrain + 1e-5f);
        CHECK(x[0] == 0.5f && Near(x[x.size() - 2], 0.0f));
        DestroyGraph(g);
    }
    {
        // 8 channels: the LFE has no delayed part, nor has a masked channel; an input mix.
        Graph g = CreateGraph(1, 8);
        const DelayRack d = CreateDelay(g, 8);
        OrbisNgs2CustomVoiceDelayParam q = DelayParam(0.25f, 1.0f, 0.0f, {{1.0f, 10.0f}});
        q.channelMask = 1u << 5;
        q.flags = ORBIS_NGS2_CUSTOM_DELAY_FLAG_INPUT_MIX;
        for (uint32_t c = 0; c < 8; ++c) q.inputMixLevels[c] = 0.1f * (float)(c + 1);
        CHECK(SetDelay(d.voice, q) == 0);
        PlayConstant(g.voices[0], d.rack, 8, 1, 16384);
        const std::vector<float> x = RenderMany(g, 4, 8);
        for (uint32_t i = 0; i < x.size() / 8; ++i)
            for (uint32_t c = 0; c < 8; ++c) {
                const bool delayed = c != 3 && c != 5;
                CHECK(Near(x[i * 8 + c], i == 0 ? 0.125f : i == 480 && delayed ? 0.05f * (float)(c + 1) : 0.0f));
            }
        // A low pass takes the highs of the delayed part: an impulse comes back lower and longer.
        q = DelayParam(0.0f, 1.0f, 0.0f, {{1.0f, 10.0f}});
        q.flags = ORBIS_NGS2_CUSTOM_DELAY_FLAG_LOWPASS;
        q.lowpassFc = 2000.0f;
        CHECK(SetDelay(d.voice, q) == 0);
        RenderMany(g, 4, 8);
        PlayConstant(g.voices[0], d.rack, 8, 1, 16384);
        const std::vector<float> y = RenderMany(g, 8, 8);
        float sum = 0.0f;
        for (uint32_t i = 0; i < y.size() / 8; ++i) sum += y[i * 8];
        CHECK(y[480 * 8] > 0.05f && y[480 * 8] < 0.2f && y[481 * 8] > 0.05f && std::fabs(sum - 0.5f) < 1e-3f);
        DestroyGraph(g);
    }
    {
        // The switch: the rack is not modelled, as before.
        setenv("PS4_NGS2_DELAY", "0", 1);
        Graph g = CreateGraph(1);
        const DelayRack d = CreateDelay(g, 2);
        unsetenv("PS4_NGS2_DELAY");
        PlayConstant(g.voices[0], d.rack, 2, kGrain, 16384);
        const float *x = Render(g);
        for (uint32_t i = 0; i < kGrain * 2; ++i) CHECK(x[i] == 0.0f);
        DestroyGraph(g);
    }
    printf("[+] delay module: taps, feedback, low pass, channels, level ramps, bad parameters and the switch\n");
}

// ---- Reverb racks ----

void TestReverbRack() {
    for (bool on : {false, true}) {
        if (on) setenv("PS4_NGS2_REVERB", "1", 1);
        Graph g = CreateGraph(1, 8);
        const OrbisNgs2Handle rack = CreateRack(g.system, ORBIS_NGS2_RACK_ID_REVERB, 1, 3);
        unsetenv("PS4_NGS2_REVERB");
        const OrbisNgs2Handle voice = VoiceOf(rack, 0);
        Params p;
        OrbisNgs2CustomSubmixerVoiceSetupParam setup{};
        setup.numInputChannels = 2;
        setup.numOutputChannels = 8;
        p.Add(ORBIS_NGS2_REVERB_VOICE_PARAM_SETUP, setup);
        OrbisNgs2CustomVoiceReverbParam reverb{};
        reverb.reverb.wet = 1.0f;
        reverb.reverb.decayTime = 0.5f;
        reverb.reverb.decayHfRatio = 1.0f;
        reverb.reverb.reverbDelay = 0.01f;
        reverb.reverb.diffusion = reverb.reverb.density = 50.0f;
        reverb.reverb.hfReference = 5000.0f;
        p.Add(ORBIS_NGS2_REVERB_VOICE_PARAM_I3DL2, reverb);
        Patch(p, 0, g.submixer);
        Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
        CHECK(p.Send(voice) == 0);
        PlayConstant(g.voices[0], rack, 2, 1, 16384);
        const std::vector<float> x = RenderMany(g, 400, 8);
        float start = 0.0f, tail = 0.0f, end = 0.0f;
        for (uint32_t i = 0; i < x.size() / 8; ++i) {
            CHECK(std::isfinite(x[i * 8]) && x[i * 8] == x[i * 8 + 1]);
            for (uint32_t c = 2; c < 8; ++c) CHECK(x[i * 8 + c] == 0.0f); // nothing went in there
            float &peak = i < 32 ? start : i < 24000 ? tail : end;
            if (i < 32 || i < 24000 || i >= x.size() / 8 - 4800) peak = std::max(peak, std::fabs(x[i * 8]));
        }
        CHECK(start == 0.0f); // the direct sound is not in it
        if (on) CHECK(tail > 0.05f && end < tail * 0.01f);
        else CHECK(tail == 0.0f && end == 0.0f);
        DestroyGraph(g);
    }
    printf("[+] reverb rack: a tail that dies away with its switch on, silent as before without\n");
}

// ---- Titles' effects on submixers ----

struct FxCalls {
    uint32_t calls = 0;
    uint64_t user[3] = {};
    uint32_t channels = 0;
    bool nan = false;
    float side_peak = 0.0f;
};
FxCalls g_fx;
OrbisNgs2Handle g_fx_voice;

// A ducking effect: the bus at a quarter of its level while there is a signal on its side chain.
void DuckHandler(GuestContext *ctx) {
    const auto *process = At<OrbisNgs2UserFxProcessContext>(ctx->rdi);
    CHECK(ctx->rsp % 16 == 8); // as after a call
    CHECK(process->numGrainSamples == kGrain && process->sampleRate == 48000 && process->flags == 0);
    ++g_fx.calls;
    g_fx.channels = process->numChannels;
    for (int i = 0; i < 3; ++i) g_fx.user[i] = process->userData[i];
    const uint64_t *channels = At<uint64_t>(process->channelData);
    for (int i = 0; i < 16; ++i) {
        CHECK(channels[i] % 16 == 0 && channels[i] >= kSysBuf && channels[i] + kGrain * 4 <= kSysBuf + kBufSize);
        for (int k = 0; k < i; ++k)
            CHECK(channels[i] >= channels[k] + kGrain * 4 || channels[k] >= channels[i] + kGrain * 4);
    }
    g_fx.side_peak = 0.0f;
    for (int c = 8; c < 16; ++c)
        for (uint32_t f = 0; f < kGrain; ++f) g_fx.side_peak = std::max(g_fx.side_peak, std::fabs(At<float>(channels[c])[f]));
    const float gain = g_fx.side_peak > 0.0f ? 0.25f : 1.0f;
    for (uint32_t c = 0; c < process->numChannels; ++c)
        for (uint32_t f = 0; f < kGrain; ++f) At<float>(channels[c])[f] *= gain;
    if (g_fx.nan) At<float>(channels[0])[5] = NAN;

    // A call back into the library gets an error and returns; it does not wait for this render.
    const uint64_t saved[4] = {ctx->rsp, ctx->rdi, ctx->rsi, ctx->rdx};
    for (void (*shim)(GuestContext *) : {shim_sceNgs2VoiceControl, shim_sceNgs2VoiceGetStateFlags}) {
        ctx->rsp -= 8;
        ctx->rdi = g_fx_voice;
        ctx->rsi = kState;
        shim(ctx);
        CHECK((uint32_t)ctx->rax == ORBIS_NGS2_ERROR_FAIL);
        ctx->rsp = saved[0];
    }
    ctx->rdi = saved[1];
    ctx->rsi = saved[2];
    ctx->rdx = saved[3];
    for (int i = 0; i < 8; ++i) memset(&ctx->xmm[i], 0xEE, sizeof(ctx->xmm[i])); // a callback's right
    ctx->rbx = ctx->r12 = 0xDEAD; // and what a wrong one would do
    ctx->rax = 0;
}

uint32_t SetUserFx(OrbisNgs2Handle voice, uint64_t handler, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
    OrbisNgs2SubmixerVoiceUserFxParam fx{};
    fx.handler = handler;
    fx.userData[0] = a;
    fx.userData[1] = b;
    fx.userData[2] = c;
    Params p;
    return p.Add(ORBIS_NGS2_SUBMIXER_VOICE_PARAM_USER_FX, fx).Send(voice);
}

// Plays one grain of `value` on a mono voice into input `input` of `dest`.
void PlayInto(OrbisNgs2Handle voice, OrbisNgs2Handle dest, uint32_t input, uint64_t wave, uint32_t frames, int16_t value) {
    for (uint32_t i = 0; i < frames; ++i) At<int16_t>(wave)[i] = value;
    Params p;
    Setup(p, ORBIS_NGS2_WAVEFORM_TYPE_PCM_I16L, 1, 48000);
    Blocks(p, wave, 0, {Block(0, frames * 2, 0)});
    OrbisNgs2VoicePatchParam patch{};
    patch.destHandle = dest;
    patch.destInputId = input;
    p.Add(ORBIS_NGS2_VOICE_PARAM_PATCH, patch);
    Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY);
    CHECK(p.Send(voice) == 0);
}

void TestUserFx() {
    constexpr uint64_t kHandler = 0x1930;
    CHECK(recomp_dispatch_set(kHandler, DuckHandler));
    Ps4Ngs2Perf before{}, after{};
    {
        setenv("PS4_NGS2_USERFX", "1", 1);
        Graph g = CreateGraph();
        unsetenv("PS4_NGS2_USERFX"); // it counts when the rack is created
        g_fx = {};
        g_fx_voice = g.submixer;
        // Not a function: ignored. Then the effect, with no side chain.
        CHECK(SetUserFx(g.submixer, 0x1990) == 0);
        Render(g);
        CHECK(g_fx.calls == 0);
        CHECK(SetUserFx(g.submixer, kHandler, 0x11, 0x22, 0x33) == 0);
        ps4_ngs2_perf_totals(&before);
        PlayInto(g.voices[0], g.submixer, 0, kWave, kGrain * 8, 16384);
        g_ctx.rbx = 0x1234;
        g_ctx.r12 = 0x5678;
        const float *x = Render(g);
        CHECK(g_ctx.rbx == 0x1234 && g_ctx.r12 == 0x5678);
        CHECK(g_fx.calls == 1 && g_fx.channels == 2 && g_fx.side_peak == 0.0f);
        CHECK(g_fx.user[0] == 0x11 && g_fx.user[1] == 0x22 && g_fx.user[2] == 0x33);
        for (uint32_t i = 0; i < kGrain; ++i) CHECK(x[i * 2] == 0.5f && x[i * 2 + 1] == 0.0f);
        // A voice on the side chain ducks the bus and is not heard itself; when it ends, so does that.
        PlayInto(g.voices[1], g.submixer, 1, kWave + 0x8000, kGrain, 8192);
        x = Render(g);
        CHECK(g_fx.calls == 2 && g_fx.side_peak == 0.25f);
        for (uint32_t i = 0; i < kGrain; ++i) CHECK(x[i * 2] == 0.125f);
        Render(g);
        x = Render(g);
        for (uint32_t i = 0; i < kGrain; ++i) CHECK(x[i * 2] == 0.5f);
        // Samples that are not numbers stay out of the mix.
        g_fx.nan = true;
        x = Render(g);
        for (uint32_t i = 0; i < kGrain; ++i) CHECK(x[i * 2] == 0.5f);
        g_fx.nan = false;
        ps4_ngs2_perf_totals(&after);
        CHECK(after.user_fx_calls - before.user_fx_calls == 5 && after.user_fx_errors - before.user_fx_errors == 1);
        // Another thread's control is not lost between two renders, nor is one paused bus run.
        {
            Params p;
            CHECK(Event(p, ORBIS_NGS2_VOICE_EVENT_PLAY).Send(g.submixer) == 0);
            Params q;
            CHECK(Event(q, ORBIS_NGS2_VOICE_EVENT_PAUSE).Send(g.submixer) == 0);
            const uint32_t calls = g_fx.calls;
            Render(g);
            CHECK(g_fx.calls == calls);
            Params r;
            CHECK(Event(r, ORBIS_NGS2_VOICE_EVENT_RESUME).Send(g.submixer) == 0);
            Render(g);
            CHECK(g_fx.calls == calls + 1);
        }
        // With nothing to work on for long it rests, and is back with the next sound.
        for (uint32_t r = 0; r < 1100; ++r) Render(g);
        uint32_t calls = g_fx.calls;
        Render(g);
        CHECK(g_fx.calls == calls);
        PlayInto(g.voices[0], g.submixer, 0, kWave, kGrain, 16384);
        x = Render(g);
        CHECK(g_fx.calls == calls + 1 && x[0] == 0.5f);
        // None again.
        CHECK(SetUserFx(g.submixer, 0) == 0);
        calls = g_fx.calls;
        PlayInto(g.voices[0], g.submixer, 0, kWave, kGrain, 16384);
        x = Render(g);
        CHECK(g_fx.calls == calls && x[0] == 0.5f);
        DestroyGraph(g);
    }
    {
        // All 8 channels.
        setenv("PS4_NGS2_USERFX", "1", 1);
        Graph g = CreateGraph(1, 8);
        unsetenv("PS4_NGS2_USERFX");
        CHECK(SetUserFx(g.submixer, kHandler) == 0);
        PlayConstant(g.voices[0], g.submixer, 8, kGrain, 16384);
        const std::vector<float> x = RenderMany(g, 1, 8);
        CHECK(g_fx.channels == 8);
        for (float y : x) CHECK(y == 0.5f);
        DestroyGraph(g);
    }
    {
        // Off, the default: the parameter is ignored and a second input is mixed in, as before.
        Graph g = CreateGraph();
        g_fx = {};
        CHECK(SetUserFx(g.submixer, kHandler) == 0);
        PlayInto(g.voices[0], g.submixer, 1, kWave, kGrain, 16384);
        const float *x = Render(g);
        CHECK(g_fx.calls == 0 && x[0] == 0.5f);
        DestroyGraph(g);
    }
    printf("[+] titles' submixer effects: 16 channels, side chain, bad output, re-entry, rest and the switch\n");
}

// SPDX-License-Identifier: GPL-2.0-or-later

// The libSceAudioOut mastering chain: what each module does to a steady sine or a step.
#include "ps4_audioout_mastering.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

#define ALL_BYPASSED 15u

static MasteringChain chain;
static OrbisMasteringParamsV2 p;

static void params(uint32_t on) {
    memset(&p, 0, sizeof(p));
    p.paramsHeader.paramsId = MASTERING_PARAMS_ID_V2;
    p.moduleBypassFlags = ALL_BYPASSED & ~on;
}

// The gain in dB of a sine of the given frequency and amplitude, once the filters have settled.
static double sine_gain_at(double frequency, double amplitude, double *peak) {
    double in = 0.0, out = 0.0;
    *peak = 0.0;
    mastering_begin(&chain, 2);
    for (int i = 0; i < 96000; i++) {
        double x[MASTERING_CHANNELS] = {amplitude * sin(2.0 * M_PI * frequency * i / 48000.0)};
        const double before = x[0];
        mastering_frame(&chain, x, false);
        if (i >= 48000) {
            in += before * before;
            out += x[0] * x[0];
            *peak = fmax(*peak, fabs(x[0]));
        }
    }
    mastering_end(&chain);
    return 10.0 * log10(out / in);
}

static double sine_gain(double frequency, double amplitude) {
    double peak;
    return sine_gain_at(frequency, amplitude, &peak);
}

static void near(double value, double want, double tolerance) {
    if (!(fabs(value - want) <= tolerance)) {
        fprintf(stderr, "%f is not %f\n", value, want);
        exit(1);
    }
}

static void case_eq(void) {
    static const struct { uint32_t mode; float q, gain; double low, mid, high; } modes[] = {
        {3, 1.0f, 6.0f, 0.0, 6.0, 0.0},            // peak
        {4, 1.0f, 6.0f, 0.0, 3.0, 6.0},            // high shelf
        {5, 1.0f, -6.0f, -6.0, -3.0, 0.0},         // low shelf
        {1, 2.0f, 0.0f, 0.0, 6.02, -1000.0},       // lowpass: gain Q at the frequency
        {2, 1.0f, 0.0f, -1000.0, 0.0, 0.0},        // highpass
        {6, 1.0f, 0.0f, 0.0, -3.01, -1000.0},      // one pole
        {7, 1.0f, 0.0f, -1000.0, -3.01, 0.0},
    };
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        params(MASTERING_BYPASS_EQ);
        p.paramEqParams.numBands = 1;
        p.paramEqParams.filterParams[0] =
            (OrbisMasteringParamEqFilterParams){modes[i].mode, 1000.0f, modes[i].q, modes[i].gain};
        mastering_set_params(&chain, &p, false);
        CHECK(chain.active);
        const double got[3] = {sine_gain(20.0, 0.1), sine_gain(1000.0, 0.1), sine_gain(20000.0, 0.1)};
        const double want[3] = {modes[i].low, modes[i].mid, modes[i].high};
        for (int k = 0; k < 3; k++) {
            if (want[k] < -100.0) {
                CHECK(got[k] < -25.0);
            } else {
                near(got[k], want[k], 0.2);
            }
        }
        mastering_disable(&chain);
    }
}

static void case_compressor(void) {
    for (uint32_t bands = 1; bands <= 3; bands++) {
        params(MASTERING_BYPASS_COMPRESSOR);
        p.compressorParams.numBands = bands;
        p.compressorParams.crossoverFrequencies[0] = 200.0f;
        p.compressorParams.crossoverFrequencies[1] = 4000.0f;
        for (int i = 0; i < 3; i++) {
            p.compressorParams.bandParams[i] =
                (OrbisMasteringCompressorBandParams){-20.0f, 4.0f, 0.01f, 0.1f, 0.0f, 0.0f};
        }
        mastering_set_params(&chain, &p, false);
        near(sine_gain(1000.0, 0.01), 0.0, 0.1); // below the threshold the bands add up to the input
        // An amplitude of 1 is -3 dB RMS, 17 dB over the threshold; ratio 4 leaves a quarter.
        near(sine_gain(1000.0, 1.0), -17.0 * 0.75, 0.6);
        OrbisMasteringStates s;
        s.statesHeader.statesId = MASTERING_STATES_ID_DEFAULT;
        mastering_states_init(&s);
        mastering_states_add(&s, &chain);
        near(s.compressorStates.compressionCoeff[bands == 1 ? 0 : 1][0], pow(10.0, -12.75 / 20.0), 0.03);
        mastering_disable(&chain);
    }
}

static void case_volume(void) {
    params(MASTERING_BYPASS_VOLUME);
    p.masterVolumeParams.volume[0] = -6.0f;
    p.masterVolumeParams.volume[4] = -12.0f;
    mastering_set_params(&chain, &p, false);
    mastering_begin(&chain, 8);
    double x[MASTERING_CHANNELS] = {1, 1, 1, 1, 1, 1, 1, 1};
    mastering_frame(&chain, x, true);
    near(x[0], pow(10.0, -6.0 / 20.0), 1e-6);
    near(x[4], 1.0, 1e-6);
    near(x[6], pow(10.0, -12.0 / 20.0), 1e-6); // the pairs are swapped in the standard layout

    OrbisMasteringParams v1 = {0};
    v1.paramsHeader.paramsId = MASTERING_PARAMS_ID_DEFAULT;
    v1.moduleBypassFlags = ALL_BYPASSED & ~(MASTERING_BYPASS_VOLUME | MASTERING_BYPASS_LIMITER);
    v1.masterVolumeParams.volume = 6.0f;
    v1.limiterParams.mode = 1;
    v1.limiterParams.threshold = -6.0f;
    memset(&p, 0, sizeof(p));
    memcpy(&p, &v1, sizeof(v1));
    mastering_set_params(&chain, &p, false);
    near(sine_gain(1000.0, 0.1), 6.0, 1e-3);
    double peak;
    sine_gain_at(1000.0, 1.0, &peak);
    near(peak, pow(10.0, -6.0 / 20.0), 1e-6);
}

static void case_limiter(void) {
    params(MASTERING_BYPASS_LIMITER);
    p.limiterParams.threshold = -6.0f;
    p.limiterParams.release = 0.5f;
    mastering_set_params(&chain, &p, false);
    near(sine_gain(1000.0, 0.25), 0.0, 1e-3);
    double peak;
    sine_gain_at(1000.0, 1.0, &peak);
    CHECK(peak <= 0.502); // attack 0: never over the threshold
    params(0);
    mastering_set_params(&chain, &p, false);
    CHECK(!chain.active && !chain.measured);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    if (strcmp(argv[1], "eq") == 0) {
        case_eq();
    } else if (strcmp(argv[1], "compressor") == 0) {
        case_compressor();
    } else if (strcmp(argv[1], "volume") == 0) {
        case_volume();
    } else if (strcmp(argv[1], "limiter") == 0) {
        case_limiter();
    } else {
        return 2;
    }
    printf("PASS %s\n", argv[1]);
    return 0;
}

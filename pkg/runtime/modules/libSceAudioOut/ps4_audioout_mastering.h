// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The mastering chain of libSceAudioOut (parametric EQ, multiband compressor, master volume,
// limiter) and its parameter layout, ported from shadPS4's audioout_mastering.{h,cpp}. One
// MasteringChain per port; the caller serializes all calls (the mixer lock).

#ifndef PS4_AUDIOOUT_MASTERING_H
#define PS4_AUDIOOUT_MASTERING_H

#include <stdbool.h>
#include <stdint.h>

#define MASTERING_CHANNELS 8
#define MASTERING_EQ_BANDS 4
#define MASTERING_COMP_BANDS 3

#define MASTERING_ERROR_INVALID_API_PARAM ((int32_t)0x80260101)
#define MASTERING_ERROR_INVALID_CONFIG ((int32_t)0x80260102)
#define MASTERING_ERROR_NOT_INITIALIZED ((int32_t)0x80260103)
#define MASTERING_ERROR_INVALID_STATES_ID ((int32_t)0x80260104)

#define MASTERING_PARAMS_ID_DEFAULT 1u
#define MASTERING_PARAMS_ID_V2 2u
#define MASTERING_STATES_ID_DEFAULT 1u
#define MASTERING_STATES_STRUCT_ID_COMPRESSOR 0x01010001u
#define MASTERING_STATES_STRUCT_ID_LIMITER 0x01010003u

// moduleBypassFlags
#define MASTERING_BYPASS_EQ 1u
#define MASTERING_BYPASS_COMPRESSOR 2u
#define MASTERING_BYPASS_VOLUME 4u
#define MASTERING_BYPASS_LIMITER 8u

// sceAudioOutMasteringSetParam flags
#define MASTERING_FLAG_SWAP_EQ_COMPRESSOR 1u

typedef struct {
    uint32_t paramsId;
} OrbisMasteringParamsHeader;

typedef struct {
    uint32_t id;
    uint32_t size;
} OrbisMasteringParamsDescriptor;

typedef struct {
    uint32_t filterMode; // 0 off, 1/2 low/highpass, 3 peak, 4/5 high/low shelf, 6/7 one-pole low/highpass
    float frequency; // Hz, 10.0 to 24000.0
    float resonance; // Q, 0.1 to 12.0
    float gain;      // dB, -20.0 to 20.0
} OrbisMasteringParamEqFilterParams;

typedef struct {
    OrbisMasteringParamsDescriptor descriptor;
    uint32_t numBands; // 1 to 4
    uint32_t reserved;
    OrbisMasteringParamEqFilterParams filterParams[4];
} OrbisMasteringParamEqParams;

typedef struct {
    float threshold;  // dB, -60.0 to 0.0
    float ratio;      // 1.0 to 30.0
    float attack;     // seconds, 0.0 to 0.5
    float release;    // seconds, 0.0 to 5.0
    float makeupGain; // dB, -18.0 to 18.0
    float knee;       // dB, 0.0 to 20.0 (0.0 = hard knee)
} OrbisMasteringCompressorBandParams;

typedef struct {
    OrbisMasteringParamsDescriptor descriptor;
    uint32_t numBands; // 1 to 3
    uint32_t linkMode; // 0 none, 1 all channels, 2 partial
    float linkStrength; // %, 0.0 to 100.0
    uint32_t linkStereoPairs;
    uint32_t bandsBypassFlags;
    uint32_t reserved[2];
    float crossoverFrequencies[2]; // Hz, 10.0 to 24000.0
    OrbisMasteringCompressorBandParams bandParams[3];
} OrbisMasteringCompressorParams;

typedef struct {
    OrbisMasteringParamsDescriptor descriptor;
    float volume; // dB, -100.0 to 12.0
    uint32_t reserved;
} OrbisMasteringMasterVolumeParams;

typedef struct {
    OrbisMasteringParamsDescriptor descriptor;
    float volume[8]; // dB, -100.0 to 12.0
    uint32_t reserved[2];
} OrbisMasteringMasterVolumeParamsV2;

typedef struct {
    OrbisMasteringParamsDescriptor descriptor;
    uint32_t mode;   // 0 soft, 1 hard
    float threshold; // dB, -30.0 to 0.0
    float attack;    // seconds, 0.0 to 2.6
    float release;   // seconds, 0.0 to 5.0
    uint32_t reserved[2];
} OrbisMasteringLimiterParams;

typedef struct {
    OrbisMasteringParamsHeader paramsHeader;
    uint32_t moduleBypassFlags;
    OrbisMasteringParamEqParams paramEqParams;
    OrbisMasteringCompressorParams compressorParams;
    OrbisMasteringMasterVolumeParams masterVolumeParams;
    OrbisMasteringLimiterParams limiterParams;
    uint32_t reserved[2];
} OrbisMasteringParams;

typedef struct {
    OrbisMasteringParamsHeader paramsHeader;
    uint32_t moduleBypassFlags;
    OrbisMasteringParamEqParams paramEqParams;
    OrbisMasteringCompressorParams compressorParams;
    OrbisMasteringMasterVolumeParamsV2 masterVolumeParams;
    OrbisMasteringLimiterParams limiterParams;
    uint32_t reserved[2];
} OrbisMasteringParamsV2;

typedef struct {
    uint32_t statesId;
} OrbisMasteringStatesHeader;

typedef struct {
    uint32_t id;
    uint32_t size;
} OrbisMasteringStatesDescriptor;

typedef struct {
    OrbisMasteringStatesDescriptor descriptor;
    uint32_t reserved[2];
    float inputRms[3][8];         // [band][channel], linear scale
    float compressionCoeff[3][8]; // [band][channel]
} OrbisMasteringCompressorStates;

typedef struct {
    OrbisMasteringStatesDescriptor descriptor;
    uint32_t reserved[2];
    float inputPeak[8];  // absolute linear value
    float outputPeak[8]; // absolute linear value
    float gainPeak[8];   // linear gain applied
} OrbisMasteringLimiterStates;

typedef struct {
    OrbisMasteringStatesHeader statesHeader;
    uint32_t reserved[3];
    OrbisMasteringCompressorStates compressorStates;
    OrbisMasteringLimiterStates limiterStates;
} OrbisMasteringStates;

_Static_assert(sizeof(OrbisMasteringParamEqParams) == 80, "guest ABI");
_Static_assert(sizeof(OrbisMasteringCompressorParams) == 116, "guest ABI");
_Static_assert(sizeof(OrbisMasteringLimiterParams) == 32, "guest ABI");
_Static_assert(sizeof(OrbisMasteringParams) == 260, "guest ABI");
_Static_assert(sizeof(OrbisMasteringParamsV2) == 292, "guest ABI");
_Static_assert(sizeof(OrbisMasteringStates) == 336, "guest ABI");

typedef struct {
    double b0, b1, b2, a1, a2;
} MasteringBiquad;

typedef struct {
    double z1, z2;
} MasteringBiquadState;

// 4th order Linkwitz-Riley filter: two identical 2nd order sections.
typedef struct {
    MasteringBiquadState s[2];
} MasteringLr4State;

typedef struct {
    bool bypass;
    double threshold_db;
    double slope;          // 1/ratio - 1, <= 0
    double knee_db;        // knee width, 0 = hard knee
    double knee_start_pow; // mean square below which no reduction happens
    double attack_coeff;
    double release_coeff;
    double makeup; // linear
} MasteringCompBand;

typedef struct {
    bool active, eq_on, compressor_on, volume_on, limiter_on, swap_eq_compressor;

    uint32_t eq_num_bands;
    bool eq_band_on[MASTERING_EQ_BANDS];
    MasteringBiquad eq_coeffs[MASTERING_EQ_BANDS];
    MasteringBiquadState eq_state[MASTERING_EQ_BANDS][MASTERING_CHANNELS];

    uint32_t comp_num_bands;
    uint32_t comp_link_mode;
    double comp_link_strength; // 0..1
    bool comp_link_stereo_pairs;
    MasteringCompBand comp_bands[MASTERING_COMP_BANDS];
    MasteringBiquad xover_lp[2], xover_hp[2];
    MasteringLr4State xo1_lp[MASTERING_CHANNELS], xo1_hp[MASTERING_CHANNELS];
    MasteringLr4State xo2_lp[MASTERING_CHANNELS], xo2_hp[MASTERING_CHANNELS];
    MasteringLr4State xo2_ap_lp[MASTERING_CHANNELS], xo2_ap_hp[MASTERING_CHANNELS];
    double comp_mean_square[MASTERING_COMP_BANDS][MASTERING_CHANNELS];
    double comp_envelope_db[MASTERING_COMP_BANDS][MASTERING_CHANNELS]; // smoothed gain reduction
    double rms_coeff;

    double volume_gain[MASTERING_CHANNELS]; // linear

    bool limiter_hard;
    double limiter_threshold; // linear
    double limiter_attack_coeff;
    double limiter_release_coeff;
    double limiter_gain[MASTERING_CHANNELS];

    // Of the grain last finished with mastering_end (the peaks: since mastering_begin).
    bool measured;
    uint32_t channels;
    double input_peak[MASTERING_CHANNELS], output_peak[MASTERING_CHANNELS], gain_peak[MASTERING_CHANNELS];
} MasteringChain;

// Takes the parameters of either version (paramsId); the filters keep their state while the
// chain stays active.
void mastering_set_params(MasteringChain *m, const OrbisMasteringParamsV2 *params, bool swap);
void mastering_disable(MasteringChain *m);

// A grain: begin, then every frame (channel samples, 1.0 = 0 dB), then end.
void mastering_begin(MasteringChain *m, uint32_t channels);
void mastering_frame(MasteringChain *m, double *x, bool is_std);
void mastering_end(MasteringChain *m);

// Joins the measurements of one chain into the states; mastering_states_init first.
void mastering_states_init(OrbisMasteringStates *out);
void mastering_states_add(OrbisMasteringStates *out, const MasteringChain *m);

#endif // PS4_AUDIOOUT_MASTERING_H

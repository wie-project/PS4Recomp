// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// See ps4_audioout_mastering.h.

#include "ps4_audioout_mastering.h"
#include <math.h>
#include <stddef.h>
#include <string.h>

#define SAMPLE_RATE 48000.0
#define LN10_OVER_20 (M_LN10 / 20.0)
#define MAX_FILTER_FREQUENCY (SAMPLE_RATE * 0.49)
#define RMS_WINDOW_SECONDS 0.010

enum {
    MODE_OFF = 0,
    MODE_LOWPASS = 1,
    MODE_HIGHPASS = 2,
    MODE_PEAK = 3,
    MODE_HIGH_SHELF = 4,
    MODE_LOW_SHELF = 5,
    MODE_LOWPASS_ONE_POLE = 6,
    MODE_HIGHPASS_ONE_POLE = 7,
};

enum { LINK_ALL = 1, LINK_PARTIAL = 2 };

static double db_to_linear(double db) { return exp(db * LN10_OVER_20); }

static double time_coeff(double seconds) {
    return seconds > 0.0 ? exp(-1.0 / (seconds * SAMPLE_RATE)) : 0.0;
}

static double clamp(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

static double clamp_finite(double v, double lo, double hi, double fallback) {
    return isfinite(v) ? clamp(v, lo, hi) : fallback;
}

// Transposed direct form II
static double tick(const MasteringBiquad *c, MasteringBiquadState *s, double x) {
    const double y = c->b0 * x + s->z1;
    s->z1 = c->b1 * x - c->a1 * y + s->z2;
    s->z2 = c->b2 * x - c->a2 * y;
    return y;
}

static double tick_lr4(const MasteringBiquad *c, MasteringLr4State *s, double x) {
    return tick(c, &s->s[1], tick(c, &s->s[0], x));
}

static MasteringBiquad design(uint32_t mode, double frequency, double q, double gain_db) {
    frequency = clamp_finite(frequency, 10.0, MAX_FILTER_FREQUENCY, 1000.0);
    q = clamp_finite(q, 0.1, 12.0, 0.7071);
    gain_db = clamp_finite(gain_db, -20.0, 20.0, 0.0);

    const double w0 = 2.0 * M_PI * frequency / SAMPLE_RATE;
    const double cs = cos(w0);
    const double sn = sin(w0);
    const double alpha = sn / (2.0 * q);
    const double a = exp(gain_db * LN10_OVER_20 / 2.0);         // 10^(dB/40)
    const double beta = 2.0 * sqrt(a) * (sn / 2.0 * M_SQRT2); // shelf slope 1
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a0 = 1.0, a1 = 0.0, a2 = 0.0;

    switch (mode) {
    case MODE_LOWPASS:
        // Gain at the cut-off frequency equals Q: -3 dB at 0.7, 0 dB at 1.0, +6 dB at 2.0.
        b1 = 1.0 - cs;
        b0 = b2 = b1 / 2.0;
        a0 = 1.0 + alpha;
        a1 = -2.0 * cs;
        a2 = 1.0 - alpha;
        break;
    case MODE_HIGHPASS:
        b1 = -(1.0 + cs);
        b0 = b2 = -b1 / 2.0;
        a0 = 1.0 + alpha;
        a1 = -2.0 * cs;
        a2 = 1.0 - alpha;
        break;
    case MODE_PEAK:
        b0 = 1.0 + alpha * a;
        b1 = -2.0 * cs;
        b2 = 1.0 - alpha * a;
        a0 = 1.0 + alpha / a;
        a1 = -2.0 * cs;
        a2 = 1.0 - alpha / a;
        break;
    case MODE_LOW_SHELF:
        b0 = a * ((a + 1.0) - (a - 1.0) * cs + beta);
        b1 = 2.0 * a * ((a - 1.0) - (a + 1.0) * cs);
        b2 = a * ((a + 1.0) - (a - 1.0) * cs - beta);
        a0 = (a + 1.0) + (a - 1.0) * cs + beta;
        a1 = -2.0 * ((a - 1.0) + (a + 1.0) * cs);
        a2 = (a + 1.0) + (a - 1.0) * cs - beta;
        break;
    case MODE_HIGH_SHELF:
        b0 = a * ((a + 1.0) + (a - 1.0) * cs + beta);
        b1 = -2.0 * a * ((a - 1.0) + (a + 1.0) * cs);
        b2 = a * ((a + 1.0) + (a - 1.0) * cs - beta);
        a0 = (a + 1.0) - (a - 1.0) * cs + beta;
        a1 = 2.0 * ((a - 1.0) - (a + 1.0) * cs);
        a2 = (a + 1.0) - (a - 1.0) * cs - beta;
        break;
    case MODE_LOWPASS_ONE_POLE:
    case MODE_HIGHPASS_ONE_POLE: {
        // First order: -3 dB at the cut-off frequency, 6 dB per octave.
        const double k = tan(w0 / 2.0);
        a0 = 1.0 + k;
        a1 = k - 1.0;
        b0 = mode == MODE_LOWPASS_ONE_POLE ? k : 1.0;
        b1 = mode == MODE_LOWPASS_ONE_POLE ? k : -1.0;
        break;
    }
    default:
        break;
    }
    return (MasteringBiquad){b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
}

void mastering_disable(MasteringChain *m) {
    m->active = m->eq_on = m->compressor_on = m->volume_on = m->limiter_on = false;
    m->measured = false;
}

void mastering_set_params(MasteringChain *m, const OrbisMasteringParamsV2 *p, bool swap) {
    const bool is_v2 = p->paramsHeader.paramsId == MASTERING_PARAMS_ID_V2;
    // Both versions agree up to the compressor; the first has one master volume.
    OrbisMasteringMasterVolumeParams volume_v1;
    memcpy(&volume_v1, &p->masterVolumeParams, sizeof(volume_v1));
    OrbisMasteringLimiterParams limiter;
    memcpy(&limiter,
           (const uint8_t *)p + (is_v2 ? offsetof(OrbisMasteringParamsV2, limiterParams)
                                       : offsetof(OrbisMasteringParams, limiterParams)),
           sizeof(limiter));
    const uint32_t bypass = p->moduleBypassFlags;
    m->swap_eq_compressor = swap;

    const OrbisMasteringParamEqParams *eq = &p->paramEqParams;
    m->eq_num_bands = eq->numBands < MASTERING_EQ_BANDS ? eq->numBands : MASTERING_EQ_BANDS;
    bool any_eq_band = false;
    for (uint32_t band = 0; band < MASTERING_EQ_BANDS; band++) {
        const OrbisMasteringParamEqFilterParams *f = &eq->filterParams[band];
        m->eq_band_on[band] = band < m->eq_num_bands && f->filterMode != MODE_OFF &&
                              f->filterMode <= MODE_HIGHPASS_ONE_POLE;
        m->eq_coeffs[band] =
            design(m->eq_band_on[band] ? f->filterMode : MODE_OFF, f->frequency, f->resonance, f->gain);
        any_eq_band |= m->eq_band_on[band];
    }
    m->eq_on = !(bypass & MASTERING_BYPASS_EQ) && any_eq_band;

    const OrbisMasteringCompressorParams *comp = &p->compressorParams;
    m->comp_num_bands = comp->numBands < 1                      ? 1
                        : comp->numBands > MASTERING_COMP_BANDS ? MASTERING_COMP_BANDS
                                                                : comp->numBands;
    m->comp_link_mode = comp->linkMode;
    m->comp_link_strength = clamp_finite(comp->linkStrength, 0.0, 100.0, 0.0) / 100.0;
    m->comp_link_stereo_pairs = comp->linkStereoPairs != 0;
    m->rms_coeff = time_coeff(RMS_WINDOW_SECONDS);
    const double f0 = clamp_finite(comp->crossoverFrequencies[0], 10.0, MAX_FILTER_FREQUENCY, 200.0);
    const double f1 =
        fmax(f0, clamp_finite(comp->crossoverFrequencies[1], 10.0, MAX_FILTER_FREQUENCY, 2000.0));
    for (int i = 0; i < 2; i++) { // Butterworth sections
        m->xover_lp[i] = design(MODE_LOWPASS, i ? f1 : f0, M_SQRT1_2, 0.0);
        m->xover_hp[i] = design(MODE_HIGHPASS, i ? f1 : f0, M_SQRT1_2, 0.0);
    }
    bool any_comp_band = false;
    for (uint32_t band = 0; band < MASTERING_COMP_BANDS; band++) {
        const OrbisMasteringCompressorBandParams *in = &comp->bandParams[band];
        MasteringCompBand *out = &m->comp_bands[band];
        out->bypass = band >= m->comp_num_bands || (comp->bandsBypassFlags & (1u << band)) != 0;
        out->threshold_db = clamp_finite(in->threshold, -60.0, 0.0, 0.0);
        out->slope = 1.0 / clamp_finite(in->ratio, 1.0, 30.0, 1.0) - 1.0;
        out->knee_db = clamp_finite(in->knee, 0.0, 20.0, 0.0);
        out->knee_start_pow = exp((out->threshold_db - out->knee_db / 2.0) * LN10_OVER_20 * 2.0);
        out->attack_coeff = time_coeff(clamp_finite(in->attack, 0.0, 0.5, 0.0));
        out->release_coeff = time_coeff(clamp_finite(in->release, 0.0, 5.0, 0.0));
        out->makeup = db_to_linear(clamp_finite(in->makeupGain, -18.0, 18.0, 0.0));
        any_comp_band |= !out->bypass;
    }
    m->compressor_on = !(bypass & MASTERING_BYPASS_COMPRESSOR) && any_comp_band;

    for (uint32_t ch = 0; ch < MASTERING_CHANNELS; ch++) {
        const double db = is_v2 ? p->masterVolumeParams.volume[ch] : volume_v1.volume;
        m->volume_gain[ch] = db_to_linear(clamp_finite(db, -100.0, 12.0, 0.0));
    }
    m->volume_on = !(bypass & MASTERING_BYPASS_VOLUME);

    m->limiter_hard = limiter.mode == 1;
    m->limiter_threshold = db_to_linear(clamp_finite(limiter.threshold, -30.0, 0.0, 0.0));
    m->limiter_attack_coeff = time_coeff(clamp_finite(limiter.attack, 0.0, 2.6, 0.0));
    m->limiter_release_coeff = time_coeff(clamp_finite(limiter.release, 0.0, 5.0, 0.0));
    m->limiter_on = !(bypass & MASTERING_BYPASS_LIMITER);

    const bool was_active = m->active;
    m->active = m->eq_on || m->compressor_on || m->volume_on || m->limiter_on;
    if (m->active && !was_active) {
        memset(m->eq_state, 0, sizeof(m->eq_state));
        memset(m->xo1_lp, 0, sizeof(m->xo1_lp));
        memset(m->xo1_hp, 0, sizeof(m->xo1_hp));
        memset(m->xo2_lp, 0, sizeof(m->xo2_lp));
        memset(m->xo2_hp, 0, sizeof(m->xo2_hp));
        memset(m->xo2_ap_lp, 0, sizeof(m->xo2_ap_lp));
        memset(m->xo2_ap_hp, 0, sizeof(m->xo2_ap_hp));
        memset(m->comp_mean_square, 0, sizeof(m->comp_mean_square));
        memset(m->comp_envelope_db, 0, sizeof(m->comp_envelope_db));
        for (uint32_t ch = 0; ch < MASTERING_CHANNELS; ch++) {
            m->limiter_gain[ch] = 1.0;
        }
    }
    if (!m->active) {
        m->measured = false;
    }
}

static void process_eq(MasteringChain *m, double *x) {
    for (uint32_t band = 0; band < m->eq_num_bands; band++) {
        for (uint32_t ch = 0; m->eq_band_on[band] && ch < m->channels; ch++) {
            x[ch] = tick(&m->eq_coeffs[band], &m->eq_state[band][ch], x[ch]);
        }
    }
}

static void process_compressor(MasteringChain *m, double *x) {
    const uint32_t channels = m->channels;
    double bands[MASTERING_COMP_BANDS][MASTERING_CHANNELS] = {0};
    for (uint32_t ch = 0; ch < channels; ch++) {
        if (m->comp_num_bands == 1) {
            bands[0][ch] = x[ch];
            continue;
        }
        const double low = tick_lr4(&m->xover_lp[0], &m->xo1_lp[ch], x[ch]);
        const double high = tick_lr4(&m->xover_hp[0], &m->xo1_hp[ch], x[ch]);
        if (m->comp_num_bands == 2) {
            bands[0][ch] = low;
            bands[1][ch] = high;
        } else {
            // The low band goes through an all-pass with the second crossover's phase.
            bands[0][ch] = tick_lr4(&m->xover_lp[1], &m->xo2_ap_lp[ch], low) +
                           tick_lr4(&m->xover_hp[1], &m->xo2_ap_hp[ch], low);
            bands[1][ch] = tick_lr4(&m->xover_lp[1], &m->xo2_lp[ch], high);
            bands[2][ch] = tick_lr4(&m->xover_hp[1], &m->xo2_hp[ch], high);
        }
    }

    for (uint32_t band = 0; band < m->comp_num_bands; band++) {
        const MasteringCompBand *cfg = &m->comp_bands[band];
        double target_db[MASTERING_CHANNELS];
        for (uint32_t ch = 0; ch < channels; ch++) {
            const double sample = bands[band][ch];
            double *const ms = &m->comp_mean_square[band][ch];
            *ms = m->rms_coeff * *ms + (1.0 - m->rms_coeff) * sample * sample;
            double reduction = 0.0;
            if (!cfg->bypass && *ms > cfg->knee_start_pow) {
                const double over = 10.0 * log10(*ms) - cfg->threshold_db;
                if (cfg->knee_db > 0.0 && 2.0 * over < cfg->knee_db) {
                    const double t = over + cfg->knee_db / 2.0;
                    reduction = cfg->slope * t * t / (2.0 * cfg->knee_db);
                } else {
                    reduction = cfg->slope * over;
                }
            }
            target_db[ch] = reduction;
        }
        if (cfg->bypass) {
            continue;
        }
        if (channels > 1) {
            uint32_t lead = 0;
            for (uint32_t ch = 1; ch < channels; ch++) {
                if (target_db[ch] < target_db[lead]) {
                    lead = ch;
                }
            }
            const double lead_db = target_db[lead];
            const double strength = m->comp_link_mode == LINK_ALL       ? 1.0
                                    : m->comp_link_mode == LINK_PARTIAL ? m->comp_link_strength
                                                                        : 0.0;
            for (uint32_t ch = 0; ch < channels; ch++) {
                target_db[ch] += (lead_db - target_db[ch]) * strength;
            }
            const uint32_t partner = lead ^ 1;
            if (m->comp_link_stereo_pairs && (lead < 2 || lead >= 4) && partner < channels) {
                target_db[partner] = lead_db;
            }
        }
        for (uint32_t ch = 0; ch < channels; ch++) {
            double *const envelope = &m->comp_envelope_db[band][ch];
            const double coeff = target_db[ch] < *envelope ? cfg->attack_coeff : cfg->release_coeff;
            *envelope = coeff * *envelope + (1.0 - coeff) * target_db[ch];
            bands[band][ch] *= (*envelope < -1.0e-6 ? db_to_linear(*envelope) : 1.0) * cfg->makeup;
        }
    }

    for (uint32_t ch = 0; ch < channels; ch++) {
        x[ch] = bands[0][ch];
        for (uint32_t band = 1; band < m->comp_num_bands; band++) {
            x[ch] += bands[band][ch];
        }
    }
}

void mastering_begin(MasteringChain *m, uint32_t channels) {
    m->channels = channels < MASTERING_CHANNELS ? channels : MASTERING_CHANNELS;
    for (uint32_t ch = 0; ch < MASTERING_CHANNELS; ch++) {
        m->input_peak[ch] = m->output_peak[ch] = 0.0;
        m->gain_peak[ch] = 1.0;
    }
}

void mastering_frame(MasteringChain *m, double *x, bool is_std) {
    if (m->swap_eq_compressor && m->compressor_on) {
        process_compressor(m, x);
    }
    if (m->eq_on) {
        process_eq(m, x);
    }
    if (!m->swap_eq_compressor && m->compressor_on) {
        process_compressor(m, x);
    }
    for (uint32_t ch = 0; m->volume_on && ch < m->channels; ch++) {
        // The standard layout has the side and back pairs the other way round.
        x[ch] *= m->volume_gain[is_std && ch >= 4 ? ch ^ 2 : ch];
    }
    for (uint32_t ch = 0; m->limiter_on && ch < m->channels; ch++) {
        const double level = fabs(x[ch]);
        double out;
        if (m->limiter_hard) {
            out = clamp(x[ch], -m->limiter_threshold, m->limiter_threshold);
        } else {
            const double target = level > m->limiter_threshold ? m->limiter_threshold / level : 1.0;
            double *const gain = &m->limiter_gain[ch];
            const double coeff = target < *gain ? m->limiter_attack_coeff : m->limiter_release_coeff;
            *gain = coeff * *gain + (1.0 - coeff) * target;
            out = clamp(x[ch] * *gain, -1.0, 1.0); // what still overshoots is cut off at full scale
        }
        m->input_peak[ch] = fmax(m->input_peak[ch], level);
        m->output_peak[ch] = fmax(m->output_peak[ch], fabs(out));
        if (level > 0.0) {
            m->gain_peak[ch] = fmin(m->gain_peak[ch], fabs(out) / level);
        }
        x[ch] = out;
    }
}

static void flush(void *values, size_t bytes) {
    double *const v = values;
    for (size_t i = 0; i < bytes / sizeof(double); i++) {
        if (!(fabs(v[i]) >= 1.0e-30)) { // denormals, and a NaN that would stay in the filter
            v[i] = 0.0;
        }
    }
}

void mastering_end(MasteringChain *m) {
    flush(m->eq_state, sizeof(m->eq_state));
    flush(m->xo1_lp, sizeof(m->xo1_lp));
    flush(m->xo1_hp, sizeof(m->xo1_hp));
    flush(m->xo2_lp, sizeof(m->xo2_lp));
    flush(m->xo2_hp, sizeof(m->xo2_hp));
    flush(m->xo2_ap_lp, sizeof(m->xo2_ap_lp));
    flush(m->xo2_ap_hp, sizeof(m->xo2_ap_hp));
    flush(m->comp_mean_square, sizeof(m->comp_mean_square));
    flush(m->comp_envelope_db, sizeof(m->comp_envelope_db));
    m->measured = true;
}

// Start from an idle chain: no measured signal and unity gain everywhere.
void mastering_states_init(OrbisMasteringStates *out) {
    const OrbisMasteringStatesHeader header = out->statesHeader;
    memset(out, 0, sizeof(*out));
    out->statesHeader = header;
    out->compressorStates.descriptor.id = MASTERING_STATES_STRUCT_ID_COMPRESSOR;
    out->compressorStates.descriptor.size = sizeof(out->compressorStates);
    out->limiterStates.descriptor.id = MASTERING_STATES_STRUCT_ID_LIMITER;
    out->limiterStates.descriptor.size = sizeof(out->limiterStates);
    for (int ch = 0; ch < MASTERING_CHANNELS; ch++) {
        for (int band = 0; band < MASTERING_COMP_BANDS; band++) {
            out->compressorStates.compressionCoeff[band][ch] = 1.0f;
        }
        out->limiterStates.gainPeak[ch] = 1.0f;
    }
}

void mastering_states_add(OrbisMasteringStates *out, const MasteringChain *m) {
    if (!m->measured) {
        return;
    }
    OrbisMasteringCompressorStates *const c = &out->compressorStates;
    OrbisMasteringLimiterStates *const l = &out->limiterStates;
    for (uint32_t ch = 0; ch < m->channels; ch++) {
        for (uint32_t band = 0; m->compressor_on && band < m->comp_num_bands; band++) {
            c->inputRms[band][ch] =
                (float)hypot(c->inputRms[band][ch], sqrt(m->comp_mean_square[band][ch]));
            c->compressionCoeff[band][ch] =
                fminf(c->compressionCoeff[band][ch], (float)db_to_linear(m->comp_envelope_db[band][ch]));
        }
        if (m->limiter_on) {
            l->inputPeak[ch] = fmaxf(l->inputPeak[ch], (float)m->input_peak[ch]);
            l->outputPeak[ch] = fmaxf(l->outputPeak[ch], (float)m->output_peak[ch]);
            l->gainPeak[ch] = fminf(l->gainPeak[ch], (float)m->gain_peak[ch]);
        }
    }
}

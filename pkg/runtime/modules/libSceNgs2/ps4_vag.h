// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef PS4_VAG_H
#define PS4_VAG_H

// PlayStation ADPCM: VAG, and HE-VAG, its extension with 4 history samples and 128 predictors.
//
// A frame is 16 bytes and holds 28 samples of one channel; a stream of n channels has one frame of
// each channel in turn. Byte 0: predictor (bits 0-3 of it) << 4 | shift. Byte 1: predictor (bits
// 4-7) in its high half, flag in its low half. Then 28 4-bit codes, low half of each byte first.
// Flag 7 is an end frame: it has no samples (they read 0). The other flags mark loop points, which
// the caller has from elsewhere.
//
// sample = (code * 4096 >> shift) + the last 4 samples times the predictor's coefficients. Only
// predictors over 28 use the 3rd and 4th last sample, so plain VAG (0-4) is a subset.

#include <stdint.h>

#define PS4_VAG_FRAME_BYTES 16u
#define PS4_VAG_FRAME_SAMPLES 28u
#define PS4_VAG_END_FLAG 7u
#define PS4_VAG_HISTORY_LIMIT 131072.0f

// Coefficients times 8192, newest sample first. The values are those vgmstream documents (ISC
// license, Copyright (c) 2008-2025 Adam Gashlin, Fastelbja, Ronny Elfert, bnnm, Christopher
// Snowhill, NicknineTheEagle, bxaimc, Thealexbarney, CyberBotX, et al).
static const int16_t ps4_vag_coefs[128][4] = {
    {0, 0, 0, 0}, {7680, 0, 0, 0}, {14720, -6656, 0, 0}, {12544, -7040, 0, 0},
    {15616, -7680, 0, 0}, {14731, -7059, 0, 0}, {14507, -7366, 0, 0}, {13920, -7522, 0, 0},
    {13133, -7680, 0, 0}, {12028, -7680, 0, 0}, {10764, -7680, 0, 0}, {9359, -7680, 0, 0},
    {7832, -7680, 0, 0}, {6201, -7680, 0, 0}, {4488, -7680, 0, 0}, {2717, -7680, 0, 0},
    {910, -7680, 0, 0}, {-910, -7680, 0, 0}, {-2717, -7680, 0, 0}, {-4488, -7680, 0, 0},
    {-6201, -7680, 0, 0}, {-7832, -7680, 0, 0}, {-9359, -7680, 0, 0}, {-10764, -7680, 0, 0},
    {-12028, -7680, 0, 0}, {-13133, -7680, 0, 0}, {-13920, -7522, 0, 0}, {-14507, -7366, 0, 0},
    {-14731, -7059, 0, 0}, {5376, -9216, 3328, -3072}, {-6400, -7168, -3328, -2304}, {-10496, -7424, -3584, -1024},
    {-167, -2722, -494, -541}, {-7430, -2221, -2298, 424}, {-8001, -3166, -2814, 289}, {6018, -4750, 2649, -1298},
    {3798, -6946, 3875, -1216}, {-8237, -2596, -2071, 227}, {9199, 1982, -1382, -2316}, {13021, -3044, -3792, 1267},
    {13112, -4487, -2250, 1665}, {-1668, -3744, -6456, 840}, {7819, -4328, 2111, -506}, {9571, -1336, -757, 487},
    {10032, -2562, 300, 199}, {-4745, -4122, -5486, -1493}, {-5896, 2378, -4787, -6947}, {-1193, -9117, -1237, -3114},
    {2783, -7108, -1575, -1447}, {-7334, -2062, -2212, 446}, {6127, -2577, -315, -18}, {9457, -1858, 102, 258},
    {7876, -4483, 2126, -538}, {-7172, -1795, -2069, 482}, {-7358, -2102, -2233, 440}, {-9170, -3509, -2674, -391},
    {-2638, -2647, -1929, -1637}, {1873, 9183, 1860, -5746}, {9214, 1859, -1124, -2427}, {13204, -3012, -4139, 1370},
    {12437, -4792, -256, 622}, {-2653, -1144, -3182, -6878}, {9331, -1048, -828, 507}, {1642, -620, -946, -4229},
    {4246, -7585, -533, -2259}, {-8988, -3891, -2807, 44}, {-2562, -2735, -1730, -1899}, {3182, -483, -714, -1421},
    {7937, -3844, 2821, -1019}, {10069, -2609, 314, 195}, {8400, -3297, 1551, -155}, {-8529, -2775, -2432, -336},
    {9477, -1882, 108, 256}, {75, -2241, -298, -6937}, {-9143, -4160, -2963, 5}, {-7270, -1958, -2156, 460},
    {-2740, 3745, 5936, -1089}, {8993, 1948, -683, -2704}, {13101, -2835, -3854, 1055}, {9543, -1961, 130, 250},
    {5272, -4270, 3124, -3157}, {-7696, -3383, -2907, -456}, {7309, 2523, 434, -2461}, {10275, -2867, 391, 172},
    {10940, -3721, 665, 97}, {24, -310, -1262, 320}, {-8122, -2411, -2311, -271}, {-8511, -3067, -2337, 163},
    {326, -3846, 419, -933}, {8895, 2194, -541, -2880}, {12073, -1876, -2017, -601}, {8729, -3423, 1674, -169},
    {12950, -3847, -3007, 1946}, {10038, -2570, 302, 198}, {9385, -2757, 1008, 41}, {-4720, -5006, -2852, -1161},
    {7869, -4326, 2135, -501}, {2450, -8597, 1299, -2780}, {10192, -2763, 360, 181}, {11313, -4213, 833, 53},
    {10154, -2716, 345, 185}, {9638, -1417, -737, 482}, {3854, -4554, 2843, -3397}, {6699, -5659, 2249, -1074},
    {11082, -3908, 728, 80}, {-1026, -9810, -805, -3462}, {10396, -3746, 1367, -96}, {10287, 988, -1915, -1437},
    {7953, 3878, -764, -3263}, {12689, -3375, -3354, 2079}, {6641, 3166, 231, -2089}, {-2348, -7354, -1944, -4122},
    {9290, -4039, 1885, -246}, {4633, -6403, 1748, -1619}, {11247, -4125, 802, 61}, {9807, -2284, 219, 222},
    {9736, -1536, -706, 473}, {8440, -3436, 1562, -176}, {9307, -1021, -835, 509}, {1698, -9025, 688, -3037},
    {10214, -2791, 368, 179}, {8390, 3248, -758, -2989}, {7201, 3316, 46, -2614}, {-88, -7809, -538, -4571},
    {6193, -5189, 2760, -1245}, {12325, -1290, -3284, 253}, {13064, -4075, -2824, 1877}, {5333, 2999, 775, -1132},
};

// Decodes one frame of one channel into out[0], out[stride], ... (28 samples, full scale 1.0,
// limited to it). `history` holds the channel's last 4 samples, newest first, at 16-bit scale and
// limited only to PS4_VAG_HISTORY_LIMIT, four times full scale: an overshoot dies away as it was
// encoded, but damaged data cannot make it grow until it is no number. Zero it to start a waveform. A frame with a predictor over 127 is decoded with
// predictor 0.
static inline void ps4_vag_decode_frame(const uint8_t *frame, float history[4], float *out, uint32_t stride) {
    uint32_t predictor = (uint32_t)(frame[0] >> 4) | (frame[1] & 0xF0u);
    const uint32_t shift = frame[0] & 0xFu;
    const int end = (frame[1] & 0xFu) == PS4_VAG_END_FLAG;
    if (predictor > 127) predictor = 0;
    float c[4];
    for (uint32_t k = 0; k < 4; ++k) c[k] = (float)ps4_vag_coefs[predictor][k] * (1.0f / 8192.0f);
    for (uint32_t i = 0; i < PS4_VAG_FRAME_SAMPLES; ++i) {
        float sample = 0.0f;
        if (!end) {
            const uint8_t two = frame[2 + i / 2];
            int32_t code = (i & 1) ? two >> 4 : two & 0xF;
            if (code > 7) code -= 16;
            sample = (float)((code * 4096) >> shift) + history[0] * c[0] + history[1] * c[1] + history[2] * c[2] +
                     history[3] * c[3];
            // (written so that a value that is no number is limited too)
            if (!(sample <= PS4_VAG_HISTORY_LIMIT)) sample = PS4_VAG_HISTORY_LIMIT;
            if (!(sample >= -PS4_VAG_HISTORY_LIMIT)) sample = -PS4_VAG_HISTORY_LIMIT;
        }
        history[3] = history[2];
        history[2] = history[1];
        history[1] = history[0];
        history[0] = sample;
        const float y = sample * (1.0f / 32768.0f);
        out[i * stride] = y > 1.0f ? 1.0f : y < -1.0f ? -1.0f : y;
    }
}

#endif // PS4_VAG_H

// SPDX-License-Identifier: GPL-2.0-or-later

// SSE4.2 string compares: (V)PCMPISTRI and (V)PCMPESTRI, after the Intel SDM (Vol. 1 4.1,
// Vol. 2 PCMPxSTRx). The lifter calls them through the _recomp_vpcmpistri and
// _recomp_vpcmpe_stri trampolines with the first operand (xmm1, the character set, the range
// list or the needle) in src1 and the second (xmm2/m128, the string scanned) in src2. Every
// intermediate result is indexed by the elements of the second operand.

#include "recomp_context.h"

#include <stdint.h>

// imm8 fields.
#define CMPSTR_WORDS 0x01
#define CMPSTR_SIGNED 0x02
#define CMPSTR_AGG(imm) (((imm) >> 2) & 3)
#define CMPSTR_POLARITY(imm) (((imm) >> 4) & 3)
#define CMPSTR_MSB 0x40

enum { AGG_EQUAL_ANY, AGG_RANGES, AGG_EQUAL_EACH, AGG_EQUAL_ORDERED };
enum { POL_POSITIVE, POL_NEGATIVE, POL_MASKED_POSITIVE, POL_MASKED_NEGATIVE };

static int elem(const uint8_t *p, int i, uint8_t imm) {
    if (imm & CMPSTR_WORDS) {
        const uint16_t v = (uint16_t)(p[2 * i] | p[2 * i + 1] << 8);
        return (imm & CMPSTR_SIGNED) ? (int)(int16_t)v : (int)v;
    }
    return (imm & CMPSTR_SIGNED) ? (int)(int8_t)p[i] : (int)p[i];
}

// The number of elements before the first zero one (the implicit length).
static int implicit_len(const uint8_t *p, int n, uint8_t imm) {
    for (int i = 0; i < n; i++) {
        if (elem(p, i, imm) == 0) {
            return i;
        }
    }
    return n;
}

// IntRes2 of operand a (xmm1, la valid elements) against b (xmm2/m128, lb valid elements).
static uint32_t cmpstr(const uint8_t *a, int la, const uint8_t *b, int lb, int n, uint8_t imm) {
    uint32_t res1 = 0;
    for (int j = 0; j < n; j++) {
        int bit = 0;
        switch (CMPSTR_AGG(imm)) {
        case AGG_EQUAL_ANY:
            // An invalid element of either operand never matches.
            if (j < lb) {
                for (int i = 0; i < la && !bit; i++) {
                    bit = elem(a, i, imm) == elem(b, j, imm);
                }
            }
            break;
        case AGG_RANGES:
            // a holds [lo, hi] pairs; a pair with an invalid bound never matches.
            if (j < lb) {
                const int v = elem(b, j, imm);
                for (int i = 0; i + 1 < la && !bit; i += 2) {
                    bit = v >= elem(a, i, imm) && v <= elem(a, i + 1, imm);
                }
            }
            break;
        case AGG_EQUAL_EACH:
            // Both invalid: true; one invalid: false.
            if (j < la && j < lb) {
                bit = elem(a, j, imm) == elem(b, j, imm);
            } else {
                bit = j >= la && j >= lb;
            }
            break;
        default: // AGG_EQUAL_ORDERED: does the needle a start at b[j]?
            bit = 1;
            for (int i = 0; j + i < n && bit; i++) {
                if (i >= la) {
                    break; // the needle ended: the rest is true
                }
                bit = j + i < lb && elem(a, i, imm) == elem(b, j + i, imm);
            }
            break;
        }
        res1 |= (uint32_t)bit << j;
    }
    const uint32_t all = (1u << n) - 1;
    switch (CMPSTR_POLARITY(imm)) {
    case POL_NEGATIVE:
        return ~res1 & all;
    case POL_MASKED_NEGATIVE:
        // Only the valid elements of b are negated.
        return (res1 ^ ((1u << lb) - 1)) & all;
    default:
        return res1;
    }
}

// ECX and the flags of PCMPxSTRI from IntRes2 and the two lengths.
static void cmpstri_result(GuestContext *ctx, uint32_t res2, int la, int lb, int n, uint8_t imm) {
    int index = n;
    if (res2 != 0) {
        index = (imm & CMPSTR_MSB) ? 31 - __builtin_clz(res2) : __builtin_ctz(res2);
    }
    ctx->rcx = (uint64_t)(uint32_t)index;
    ctx->cf = res2 != 0;
    ctx->zf = lb < n;
    ctx->sf = la < n;
    ctx->of = res2 & 1;
    ctx->af = 0;
    ctx->pf = 0;
}

void recomp_vpcmpistri_impl(GuestContext *ctx, const void *src2_ptr, const void *src1_ptr, uint8_t imm8) {
    const uint8_t *a = (const uint8_t *)src1_ptr;
    const uint8_t *b = (const uint8_t *)src2_ptr;
    const int n = (imm8 & CMPSTR_WORDS) ? 8 : 16;
    const int la = implicit_len(a, n, imm8);
    const int lb = implicit_len(b, n, imm8);
    cmpstri_result(ctx, cmpstr(a, la, b, lb, n, imm8), la, lb, n, imm8);
}

// An explicit length: the absolute value of the 32-bit register, saturated to the element count.
static int explicit_len(uint64_t reg, int n) {
    const int64_t v = (int64_t)(int32_t)(uint32_t)reg;
    const int64_t m = v < 0 ? -v : v;
    return m > n ? n : (int)m;
}

void recomp_vpcmpe_stri_impl(GuestContext *ctx, const void *src2_ptr, const void *src1_ptr, uint8_t imm8) {
    const uint8_t *a = (const uint8_t *)src1_ptr;
    const uint8_t *b = (const uint8_t *)src2_ptr;
    const int n = (imm8 & CMPSTR_WORDS) ? 8 : 16;
    const int la = explicit_len(ctx->rax, n);
    const int lb = explicit_len(ctx->rdx, n);
    cmpstri_result(ctx, cmpstr(a, la, b, lb, n, imm8), la, lb, n, imm8);
}

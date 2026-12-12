/*
 * Results of the QFloat arithmetic of v79 and later, whose qf32 and qf16
 * values carry extension bits that make their rounding exact.
 *
 * The explicit cases check the sign of a zero, the exponent of a zero, the
 * rounding of an exact negative result, a significand of -2 and the rounding
 * of a denormal IEEE result.  The sweep covers the same areas with random
 * operands, and chains of ops that use the extension bits of earlier results.
 * The test must be run on a v79 or later CPU: the results of the earlier ones
 * differ.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <hexagon_types.h>
#include <hvx_hexagon_protos.h>

int err;

/*
 * The ISA version, in AT_HWCAP, of the CPU.  These are the values of the
 * kernel and of QEMU, not those of the headers of every toolchain.
 */
#define HWCAP_ISA_MASK 0x7f
#define HWCAP_ISA_V79 17

#include "hex_test.h"

typedef union {
    HVX_Vector v;
    uint16_t h[64];
    uint32_t w[32];
} Vec;

enum { ADD, SUB, MPY, ADD_MPY, SUB_ADD, MPY_NEG };

/*
 * The IEEE result of an op on qf32 or qf16, with the same operand in all
 * lanes.  A qf value is converted before any copy of it, as a copy of a
 * vector register drops the extension bits of a qf value: each op is a
 * function of its own, so that the compiler cannot merge the ops and copy
 * their results.
 */
#define SF_OP(NAME, EXPR) \
    static __attribute__((noinline)) uint32_t NAME(uint32_t x, uint32_t y) \
    { \
        Vec a, b, r; \
        a.v = Q6_V_vsplat_R(x); \
        b.v = Q6_V_vsplat_R(y); \
        r.v = Q6_Vsf_equals_Vqf32(EXPR); \
        return r.w[0]; \
    }

#define HF_OP(NAME, EXPR) \
    static __attribute__((noinline)) uint16_t NAME(uint16_t x, uint16_t y) \
    { \
        Vec a, b, r; \
        a.v = Q6_V_vsplat_R(x | (x << 16)); \
        b.v = Q6_V_vsplat_R(y | (y << 16)); \
        r.v = Q6_Vhf_equals_Vqf16(EXPR); \
        return r.h[0]; \
    }

SF_OP(sf_add, Q6_Vqf32_vadd_VsfVsf(a.v, b.v))
SF_OP(sf_sub, Q6_Vqf32_vsub_VsfVsf(a.v, b.v))
SF_OP(sf_mpy, Q6_Vqf32_vmpy_VsfVsf(a.v, b.v))
SF_OP(sf_add_mpy,
      Q6_Vqf32_vadd_Vqf32Vsf(Q6_Vqf32_vmpy_VsfVsf(a.v, b.v), a.v))
SF_OP(sf_sub_add,
      Q6_Vqf32_vsub_Vqf32Vsf(Q6_Vqf32_vadd_VsfVsf(a.v, b.v), b.v))
SF_OP(sf_mpy_neg,
      Q6_Vqf32_vmpy_Vqf32Vqf32(Q6_Vqf32_vsub_VsfVsf(a.v, b.v),
                               Q6_Vqf32_vadd_VsfVsf(a.v, b.v)))

HF_OP(hf_add, Q6_Vqf16_vadd_VhfVhf(a.v, b.v))
HF_OP(hf_sub, Q6_Vqf16_vsub_VhfVhf(a.v, b.v))
HF_OP(hf_mpy, Q6_Vqf16_vmpy_VhfVhf(a.v, b.v))
HF_OP(hf_add_mpy,
      Q6_Vqf16_vadd_Vqf16Vhf(Q6_Vqf16_vmpy_VhfVhf(a.v, b.v), a.v))
HF_OP(hf_sub_add,
      Q6_Vqf16_vsub_Vqf16Vhf(Q6_Vqf16_vadd_VhfVhf(a.v, b.v), b.v))
HF_OP(hf_mpy_neg,
      Q6_Vqf16_vmpy_Vqf16Vqf16(Q6_Vqf16_vsub_VhfVhf(a.v, b.v),
                               Q6_Vqf16_vadd_VhfVhf(a.v, b.v)))

static uint32_t (*const sf_ops[])(uint32_t, uint32_t) = {
    sf_add, sf_sub, sf_mpy, sf_add_mpy, sf_sub_add, sf_mpy_neg,
};

static uint16_t (*const hf_ops[])(uint16_t, uint16_t) = {
    hf_add, hf_sub, hf_mpy, hf_add_mpy, hf_sub_add, hf_mpy_neg,
};

static uint32_t sf_op(int op, uint32_t x, uint32_t y)
{
    return sf_ops[op](x, y);
}

static uint16_t hf_op(int op, uint16_t x, uint16_t y)
{
    return hf_ops[op](x, y);
}

static const struct {
    int op;
    uint32_t a, b, expect;
} sf_cases[] = {
    { 2, 0x3f800000, 0xbf800000, 0xbf800000 },
    { 2, 0xbf800000, 0xbf800000, 0x3f800000 },
    { 0, 0x80000000, 0x80000000, 0x80000000 },
    { 0, 0x3f800000, 0xbf800000, 0x00000000 },
    { 1, 0x3f800000, 0x3f800000, 0x00000000 },
    { 1, 0x80000000, 0x00000000, 0x80000000 },
    { 2, 0x00000000, 0xbf800000, 0x80000000 },
    { 2, 0x00000000, 0x3f800000, 0x00000000 },
    { 2, 0x80000000, 0xbf800000, 0x00000000 },
    { 2, 0x3e87ad30, 0x005163fe, 0x00159165 },
    { 0, 0x3f800000, 0xc0000000, 0xbf800000 },
    { 0, 0xc0000000, 0x00000000, 0xc0000000 },
    { 3, 0xbf800000, 0x3f800000, 0xc0000000 },
    { 4, 0xc019f7dd, 0x80000000, 0xc019f7dd },
    { 5, 0xbf778805, 0x8005a8b7, 0x3f6f57c2 },
    { 0, 0x3e87ad30, 0x005163fe, 0x3e87ad30 },
    { 5, 0x807d039f, 0xbf10295d, 0xbea25d1f },
    { 3, 0x0061a598, 0x3e80cf00, 0x007a3678 },
    { 1, 0x004545da, 0x3e492edb, 0xbe492edb },
    { 0, 0x8035e55b, 0x3e945636, 0x3e945636 },
    { 2, 0x00800000, 0xbf800000, 0x80800000 },
    { 1, 0xbf800000, 0x80000000, 0xbf800000 },
};

static const struct {
    int op;
    uint16_t a, b, expect;
} hf_cases[] = {
    { 2, 0x3c00, 0xbc00, 0xbc00 },
    { 0, 0x8000, 0x8000, 0x8000 },
    { 0, 0x3c00, 0xbc00, 0x0000 },
    { 2, 0x0000, 0xbc00, 0x8000 },
    { 2, 0x0000, 0x3c00, 0x0000 },
    { 0, 0x8001, 0x8001, 0x8002 },
    { 0, 0x0001, 0x8001, 0x0000 },
    { 0, 0xc000, 0x0000, 0xc000 },
    { 1, 0xb000, 0x0000, 0xb000 },
    { 0, 0x8400, 0xbc00, 0xbc00 },
    { 3, 0xc000, 0x8000, 0xc000 },
    { 5, 0xc000, 0x8000, 0x4400 },
    { 2, 0x8000, 0xbc00, 0x0000 },
    { 4, 0xbc00, 0x8000, 0xbc00 },
    { 1, 0x8000, 0x0000, 0x8000 },
};

static uint64_t rng = 0x9e3779b97f4a7c15ULL;

static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng >> 16;
}

/* Zeros, denormals, and values of a few binades around 1 */
static uint32_t rand_sf(void)
{
    uint32_t kind = rnd() % 8;
    uint32_t sign = (rnd() & 1) << 31;
    uint32_t frac = (rnd() & 1) ? 0 : rnd() & 0x7fffff;

    if (kind == 0) {
        return sign;
    }
    if (kind == 1) {
        return sign | (rnd() & 0x7fffff);
    }
    return sign | ((124 + rnd() % 8) << 23) | frac;
}

static uint16_t rand_hf(void)
{
    uint32_t kind = rnd() % 8;
    uint16_t sign = (rnd() & 1) << 15;
    uint16_t frac = (rnd() & 1) ? 0 : rnd() & 0x3ff;

    if (kind == 0) {
        return sign;
    }
    if (kind == 1) {
        return sign | (rnd() & 0x3ff);
    }
    return sign | ((12 + rnd() % 8) << 10) | frac;
}

static uint64_t fnv(uint64_t h, uint32_t w)
{
    return (h ^ w) * 0x100000001b3ULL;
}

static uint64_t sweep_sf(void)
{
    uint64_t h = 0xcbf29ce484222325ULL;

    for (int i = 0; i < 1500; i++) {
        uint32_t a = rand_sf(), b = rand_sf();

        for (int op = ADD; op <= MPY_NEG; op++) {
            h = fnv(h, sf_op(op, a, b));
        }
    }
    return h;
}

static uint64_t sweep_hf(void)
{
    uint64_t h = 0xcbf29ce484222325ULL;

    for (int i = 0; i < 1500; i++) {
        uint16_t a = rand_hf(), b = rand_hf();

        for (int op = ADD; op <= MPY_NEG; op++) {
            h = fnv(h, hf_op(op, a, b));
        }
    }
    return h;
}

int main(void)
{
    /* The extension bits of the QFloat are those of v79 and later. */
    assert((getauxval(AT_HWCAP) & HWCAP_ISA_MASK) >= HWCAP_ISA_V79);

    for (int i = 0; i < ARRAY_SIZE(sf_cases); i++) {
        uint32_t got = sf_op(sf_cases[i].op, sf_cases[i].a, sf_cases[i].b);

        if (got != sf_cases[i].expect) {
            printf("sf case %d (op %d, 0x%08x, 0x%08x): ", i, sf_cases[i].op,
                   (unsigned)sf_cases[i].a, (unsigned)sf_cases[i].b);
        }
        check32(got, sf_cases[i].expect);
    }
    for (int i = 0; i < ARRAY_SIZE(hf_cases); i++) {
        uint16_t got = hf_op(hf_cases[i].op, hf_cases[i].a, hf_cases[i].b);

        if (got != hf_cases[i].expect) {
            printf("hf case %d (op %d, 0x%04x, 0x%04x): ", i, hf_cases[i].op,
                   hf_cases[i].a, hf_cases[i].b);
        }
        check16(got, hf_cases[i].expect);
    }
    check64(sweep_sf(), 0x0167b5de70d4eb4dULL);
    check64(sweep_hf(), 0xbf3b283ad3bd7155ULL);

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}

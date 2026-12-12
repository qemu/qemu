/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdio.h>
#include <string.h>

#include <hexagon_types.h>
#include <hvx_hexagon_protos.h>

static int err;

#include "hvx_misc.h"

static void expect_h(int output_index, uint16_t value)
{
    for (int i = 0; i < MAX_VEC_SIZE_BYTES / 2; i++) {
        expect[output_index].uh[i] = value;
    }
}

static void expect_w(int output_index, uint32_t value)
{
    for (int i = 0; i < MAX_VEC_SIZE_BYTES / 4; i++) {
        expect[output_index].uw[i] = value;
    }
}

static void test_qf16(void)
{
    asm volatile(
        "r0 = #0x3c003c00\n"
        "v1 = vsplat(r0)\n"
        "r0 = #0x40004000\n"
        "v2 = vsplat(r0)\n"
        "v0.qf16 = vadd(v1.hf, v2.hf)\n"
        "v3.hf = v0.qf16\n"
        "r0 = #0x10001000\n"
        "v2 = vsplat(r0)\n"
        "v0.qf16 = vadd(v1.hf, v2.hf)\n"
        "v5.hf = v0.qf16\n"
        "r0 = #0xc000c000\n"
        "v1 = vsplat(r0)\n"
        "v0.qf16 = vabs(v1.hf)\n"
        "v6.hf = v0.qf16\n"
        "r0 = #0x40004000\n"
        "v1 = vsplat(r0)\n"
        "v0.qf16 = vneg(v1.hf)\n"
        "v7.hf = v0.qf16\n"
        "vmemu(%[out0]) = v3\n"
        "vmemu(%[out1]) = v5\n"
        "vmemu(%[out2]) = v6\n"
        "vmemu(%[out3]) = v7\n"
        :
        : [out0] "r"(&output[0]), [out1] "r"(&output[1]),
          [out2] "r"(&output[2]), [out3] "r"(&output[3])
        : "r0", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "memory");

    expect_h(0, 0x4200);
    expect_h(1, 0x3c00);
    expect_h(2, 0x4000);
    expect_h(3, 0xc000);
    check_output_h(__LINE__, 4);
}

static void test_qf32(void)
{
    asm volatile(
        "r0 = #0x3f800000\n"
        "v1 = vsplat(r0)\n"
        "r0 = #0x40000000\n"
        "v2 = vsplat(r0)\n"
        "v0.qf32 = vadd(v1.sf, v2.sf)\n"
        "v3.sf = v0.qf32\n"
        "v4.w = vilog2(v0.qf32)\n"
        "r0 = #0x7f800000\n"
        "v1 = vsplat(r0)\n"
        "r0 = #0xff800000\n"
        "v2 = vsplat(r0)\n"
        "v0.qf32 = vadd(v1.sf, v2.sf)\n"
        "v5.sf = v0.qf32\n"
        "vmemu(%[out0]) = v3\n"
        "vmemu(%[out1]) = v4\n"
        "vmemu(%[out2]) = v5\n"
        :
        : [out0] "r"(&output[0]), [out1] "r"(&output[1]),
          [out2] "r"(&output[2])
        : "r0", "v0", "v1", "v2", "v3", "v4", "v5", "memory");

    expect_w(0, 0x40400000);
    expect_w(1, 1);
    expect_w(2, 0x7fffffff);
    check_output_w(__LINE__, 3);
}

/*
 * The maximum and the minimum with a NaN is a NaN of all ones, of the sign
 * of the NaN, and for NaNs of both signs it is the one that the order of the
 * NaNs gives: +NaN is the maximum and -NaN is the minimum.
 */
static void test_vmax_vmin_nan(void)
{
    asm volatile(
        "r0 = #0x3f800000\n"
        "v1 = vsplat(r0)\n"
        "r0 = #0x7fc00000\n"
        "v2 = vsplat(r0)\n"
        "r0 = #0xffc00000\n"
        "v3 = vsplat(r0)\n"
        "v4.sf = vmax(v1.sf, v3.sf)\n"
        "v5.sf = vmin(v1.sf, v2.sf)\n"
        "v6.sf = vmax(v2.sf, v3.sf)\n"
        "v7.sf = vmin(v2.sf, v3.sf)\n"
        "vmemu(%[out0]) = v4\n"
        "vmemu(%[out1]) = v5\n"
        "vmemu(%[out2]) = v6\n"
        "vmemu(%[out3]) = v7\n"
        "r0 = #0x3c003c00\n"
        "v1 = vsplat(r0)\n"
        "r0 = #0x7e007e00\n"
        "v2 = vsplat(r0)\n"
        "r0 = #0xfe00fe00\n"
        "v3 = vsplat(r0)\n"
        "v4.hf = vmax(v1.hf, v3.hf)\n"
        "v5.hf = vmin(v1.hf, v2.hf)\n"
        "v6.hf = vmax(v2.hf, v3.hf)\n"
        "v7.hf = vmin(v2.hf, v3.hf)\n"
        "vmemu(%[out4]) = v4\n"
        "vmemu(%[out5]) = v5\n"
        "vmemu(%[out6]) = v6\n"
        "vmemu(%[out7]) = v7\n"
        :
        : [out0] "r"(&output[0]), [out1] "r"(&output[1]),
          [out2] "r"(&output[2]), [out3] "r"(&output[3]),
          [out4] "r"(&output[4]), [out5] "r"(&output[5]),
          [out6] "r"(&output[6]), [out7] "r"(&output[7])
        : "r0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "memory");

    expect_w(0, 0xffffffff);
    expect_w(1, 0x7fffffff);
    expect_w(2, 0x7fffffff);
    expect_w(3, 0xffffffff);
    check_output_w(__LINE__, 4);
    for (int i = 0; i < 4; i++) {
        output[i] = output[4 + i];
    }
    expect_h(0, 0xffff);
    expect_h(1, 0x7fff);
    expect_h(2, 0x7fff);
    expect_h(3, 0xffff);
    check_output_h(__LINE__, 4);
}

/*
 * The exponent of the NaNs and infinities of qf16: a negative one is a qf16
 * value with the sign bit set, which must not be extended to more than 16 bits.
 */
static void test_qf16_ilog2_nan_inf(void)
{
    asm volatile(
        "r0 = #0\n"
        "v2 = vsplat(r0)\n"
        "r0 = #0xfc00fc00\n"
        "v1 = vsplat(r0)\n"
        "v0.qf16 = vadd(v1.hf, v2.hf)\n"
        "v3.w = vilog2(v0.qf16)\n"
        "r0 = #0xfe00fe00\n"
        "v1 = vsplat(r0)\n"
        "v0.qf16 = vadd(v1.hf, v2.hf)\n"
        "v4.w = vilog2(v0.qf16)\n"
        "r0 = #0x7c007c00\n"
        "v1 = vsplat(r0)\n"
        "v0.qf16 = vadd(v1.hf, v2.hf)\n"
        "v5.w = vilog2(v0.qf16)\n"
        "r0 = #0x7e007e00\n"
        "v1 = vsplat(r0)\n"
        "v0.qf16 = vadd(v1.hf, v2.hf)\n"
        "v6.w = vilog2(v0.qf16)\n"
        "vmemu(%[out0]) = v3\n"
        "vmemu(%[out1]) = v4\n"
        "vmemu(%[out2]) = v5\n"
        "vmemu(%[out3]) = v6\n"
        :
        : [out0] "r"(&output[0]), [out1] "r"(&output[1]),
          [out2] "r"(&output[2]), [out3] "r"(&output[3])
        : "r0", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "memory");

    expect_h(0, 0x7ffe);
    expect_h(1, 0x7fff);
    expect_h(2, 0x7ffe);
    expect_h(3, 0x7fff);
    check_output_h(__LINE__, 4);
}

/*
 * A negative power of two is representable with the exponent below, so it is
 * the exponent of a sum with a zero, as in the negation of a value that rounds
 * up to a power of two.  Each result is checked as it is stored.
 */
static void test_qf_negative_power_of_two(void)
{
    asm volatile(
        "r0 = #0x3c013c01\n"
        "v1 = vsplat(r0)\n"
        "r0 = #0x03ff03ff\n"
        "v2 = vsplat(r0)\n"
        "v0.qf16 = vmpy(v2.hf, v1.hf)\n"
        "v3.qf16 = vneg(v0.qf16)\n"
        "r0 = #0x80000000\n"
        "v1 = vsplat(r0)\n"
        "r0 = #0x3f800001\n"
        "v2 = vsplat(r0)\n"
        "v4.qf32 = vmpy(v1.sf, v2.sf)\n"
        "r0 = #0x00000001\n"
        "v1 = vsplat(r0)\n"
        "r0 = #0x3f7fffff\n"
        "v2 = vsplat(r0)\n"
        "v5.qf32 = vmpy(v1.sf, v2.sf)\n"
        "v6.qf32 = vsub(v4.qf32, v5.qf32)\n"
        "vmemu(%[out0]) = v3\n"
        "vmemu(%[out1]) = v6\n"
        :
        : [out0] "r"(&output[0]), [out1] "r"(&output[1])
        : "r0", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "memory");

    expect_h(0, 0x8000);
    check_output_h(__LINE__, 1);
    output[0] = output[1];
    expect_w(0, 0x800000e9);
    check_output_w(__LINE__, 1);
}

/*
 * The qf32 pair must go from the multiply to the conversion without the
 * compiler copying or spilling it: a copy of a qf register is not a qf value
 * and some compilers convert it to sf around the copy, which gives a
 * different result.
 */
static void test_qf32_bf_conversion(void)
{
    asm volatile(
        "r0 = #0x3c003c00\n"
        "v0 = vsplat(r0)\n"
        "v3:2.qf32 = vmpy(v0.hf, v0.hf)\n"
        "v4.bf = v3:2.qf32\n"
        "vmemu(%[out]) = v4\n"
        :
        : [out] "r"(&output[0])
        : "r0", "v0", "v2", "v3", "v4", "memory");
    for (int i = 0; i < MAX_VEC_SIZE_BYTES / 2; i++) {
        expect[0].uh[i] = 0x3f80;
    }
    check_output_h(__LINE__, 1);
}

/* v81 FP8/qf16 conversions use exponent bias 7, unlike v79 vcvt. */
#define F8_NAN 0x80
#define QF16_NAN 0x801f

static void f8_to_qf16_parts(uint8_t f8, int *sig11, int *exp)
{
    int e = (f8 >> 3) & 0xf;
    int sig = e ? 8 | (f8 & 7) : f8 & 7;
    int p = 31 - __builtin_clz(sig);

    *exp = p + (e ? e : 1) - 10;
    *sig11 = sig << (9 - p);
}

static uint16_t ref_f8_to_qf16(uint8_t f8)
{
    int sig11, exp;

    if (f8 == 0) {
        return 0;
    }
    if (f8 == F8_NAN) {
        return QF16_NAN;
    }
    f8_to_qf16_parts(f8, &sig11, &exp);
    /* qf16 negative significands are complemented. */
    if (f8 & 0x80) {
        sig11 = ~sig11 & 0x7ff;
    }
    return sig11 << 5 | (exp + 15);
}

#define WIDEN_VEC(I) ((I) % 2)
#define WIDEN_IDX(I) (2 * ((I) / 4) + (((I) % 4) / 2))

static void test_vconv_qf16_f8(void)
{
    for (int blk = 0; blk < 2; blk++) {
        MMVector input;

        for (int i = 0; i < MAX_VEC_SIZE_BYTES; i++) {
            input.ub[i] = blk * MAX_VEC_SIZE_BYTES + i;
            expect[WIDEN_VEC(i)].uh[WIDEN_IDX(i)] = ref_f8_to_qf16(input.ub[i]);
        }
        asm volatile(
            "v2 = vmemu(%[in])\n"
            "v1:0.qf16 = v2.f8\n"
            "vmemu(%[out0]) = v0\n"
            "vmemu(%[out1]) = v1\n"
            :
            : [in] "r"(&input), [out0] "r"(&output[0]),
              [out1] "r"(&output[1])
            : "v0", "v1", "v2", "memory");
        check_output_uh(__LINE__, 2);
    }
}

/* Round half precision to FP8, nearest-even without saturation. */
static uint8_t ref_hf_to_f8(uint16_t hf)
{
    _Float16 h;
    double x, ax;
    int sign = hf >> 15;
    int code;

    memcpy(&h, &hf, sizeof(h));
    x = h;
    if (x != x || __builtin_isinf(x)) {
        return F8_NAN;
    }
    ax = __builtin_fabs(x);
    if (ax < 1.0 / 64) {
        /* Subnormal units are 2^-9. */
        code = __builtin_rint(ax * 512);
    } else {
        int e = __builtin_ilogb(ax);
        int m = __builtin_rint(__builtin_scalbn(ax, 3 - e));

        code = (e + 7) * 8 + m - 8;
    }
    if (code > 0x7f) {
        return F8_NAN;
    }
    return code ? sign << 7 | code : 0;
}

/* Form qf16 values from each half-precision input. */
static void test_vconv_f8_qf16(void)
{
    for (int base = 0; base < 0x10000; base += MAX_VEC_SIZE_BYTES / 2) {
        MMVector input;

        for (int i = 0; i < MAX_VEC_SIZE_BYTES / 2; i++) {
            input.uh[i] = base + i;
            expect[0].uh[i] = ref_hf_to_f8(base + i);
        }
        asm volatile(
            "v2 = vmemu(%[in])\n"
            "v3 = vxor(v3, v3)\n"
            "v0.qf16 = vadd(v2.hf, v3.hf)\n"
            "v1.f8 = v0.qf16\n"
            "vmemu(%[out]) = v1\n"
            :
            : [in] "r"(&input), [out] "r"(&output[0])
            : "v0", "v1", "v2", "v3", "memory");
        check_output_uh(__LINE__, 1);
    }
}

enum { QOP_ADD, QOP_SUB, QOP_MPY };

static HVX_Vector qf16_op(int op, HVX_Vector a, HVX_Vector b)
{
    switch (op) {
    case QOP_ADD:
        return Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(a, b));
    case QOP_SUB:
        return Q6_Vhf_equals_Vqf16(Q6_Vqf16_vsub_VhfVhf(a, b));
    default:
        return Q6_Vhf_equals_Vqf16(Q6_Vqf16_vmpy_VhfVhf(a, b));
    }
}

static HVX_Vector qf32_op(int op, HVX_Vector a, HVX_Vector b)
{
    switch (op) {
    case QOP_ADD:
        return Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(a, b));
    case QOP_SUB:
        return Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(a, b));
    default:
        return Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(a, b));
    }
}

/*
 * Zero results and negative results, the former with the sign that a
 * negative operand gives them, and the latter with the fraction bits that
 * a negative number carries.
 */
static void test_qf_zero_negative(void)
{
    static const struct {
        int op;
        uint16_t a, b, result;
    } hf_cases[] = {
        { QOP_ADD, 0x3c00, 0xbc00, 0x0000 },
        { QOP_ADD, 0x0000, 0x0000, 0x0000 },
        { QOP_ADD, 0x8000, 0x8000, 0x8000 },
        { QOP_SUB, 0x3c00, 0x3c00, 0x0000 },
        { QOP_SUB, 0x8000, 0x0000, 0x8000 },
        { QOP_MPY, 0x0000, 0x3c00, 0x0000 },
        { QOP_MPY, 0x8000, 0x3c00, 0x8000 },
        { QOP_MPY, 0x0000, 0xbc00, 0x8000 },
        { QOP_MPY, 0x8000, 0xbc00, 0x0000 },
        { QOP_MPY, 0xbc00, 0x3c00, 0xbc00 },
        { QOP_MPY, 0xbd00, 0x3c00, 0xbd00 },
        { QOP_MPY, 0xbc01, 0x3c03, 0xbc04 },
        { QOP_ADD, 0xbc01, 0xbc03, 0xc002 },
    };
    static const struct {
        int op;
        uint32_t a, b, result;
    } sf_cases[] = {
        { QOP_ADD, 0x3f800000, 0xbf800000, 0x00000000 },
        { QOP_ADD, 0x80000000, 0x80000000, 0x80000000 },
        { QOP_MPY, 0x80000000, 0x3f800000, 0x80000000 },
        { QOP_MPY, 0xbf800000, 0x3f800000, 0xbf800000 },
    };

    for (int i = 0; i < ARRAY_SIZE(hf_cases); i++) {
        HVX_Vector result = qf16_op(hf_cases[i].op,
                                    Q6_Vh_vsplat_R(hf_cases[i].a),
                                    Q6_Vh_vsplat_R(hf_cases[i].b));

        memcpy(output, &result, sizeof(result));
        expect_h(0, hf_cases[i].result);
        check_output_h(__LINE__, 1);
    }
    for (int i = 0; i < ARRAY_SIZE(sf_cases); i++) {
        HVX_Vector result = qf32_op(sf_cases[i].op,
                                    Q6_V_vsplat_R(sf_cases[i].a),
                                    Q6_V_vsplat_R(sf_cases[i].b));

        memcpy(output, &result, sizeof(result));
        expect_w(0, sf_cases[i].result);
        check_output_w(__LINE__, 1);
    }
}

/*
 * The significand and extension bits of negative results.  The qf values
 * are checked as they're stored, and not only after converting back to an IEEE
 * format.
 */
static void test_qf_encoding(void)
{
    static const struct {
        int op;
        uint16_t a, b, qf;
    } hf_cases[] = {
        { QOP_ADD, 0xbc00, 0x0000, 0x800e },
        { QOP_ADD, 0x8400, 0x0000, 0xc001 },
        { QOP_ADD, 0xc000, 0x159a, 0x800f },
        { QOP_ADD, 0x0001, 0x0000, 0x0001 },
        { QOP_ADD, 0x8001, 0x0000, 0xffe1 },
        { QOP_ADD, 0xbc01, 0x3c03, 0x002f },
        { QOP_ADD, 0x3c01, 0xbc03, 0xffef },
        { QOP_ADD, 0xbc01, 0xbc03, 0xbfd0 },
        { QOP_ADD, 0x3c00, 0xbc00, 0x000f },
        { QOP_ADD, 0x8000, 0x8000, 0xffe1 },
        { QOP_SUB, 0xbc00, 0xbc00, 0x000f },
        { QOP_SUB, 0x8000, 0x0000, 0xffe1 },
        { QOP_MPY, 0xbc00, 0x3c00, 0xbfef },
        { QOP_MPY, 0xbc01, 0x3c03, 0xbfaf },
        { QOP_MPY, 0x0001, 0xdc00, 0xffe9 },
        /* 2^16 is too large, and so is -2^16 */
        { QOP_MPY, 0x5c00, 0x5c00, 0x7fff },
        { QOP_MPY, 0xdc00, 0x5c00, 0x801f },
    };
    static const struct {
        int op;
        uint32_t a, b, qf;
    } sf_cases[] = {
        { QOP_ADD, 0xbf800000, 0x00000000, 0x8000007e },
        { QOP_ADD, 0x80000001, 0x00000000, 0xffffff01 },
        { QOP_ADD, 0xbf800000, 0x3f800001, 0x0000007f },
        { QOP_SUB, 0xbf800000, 0xbf800000, 0x0000007f },
        { QOP_MPY, 0xbf800000, 0x3f800000, 0xbfffff7f },
        { QOP_MPY, 0xbf800001, 0x3f800003, 0xbffffd7f },
    };

    for (int i = 0; i < ARRAY_SIZE(hf_cases); i++) {
        HVX_Vector a = Q6_Vh_vsplat_R(hf_cases[i].a);
        HVX_Vector b = Q6_Vh_vsplat_R(hf_cases[i].b);
        HVX_Vector qf;

        switch (hf_cases[i].op) {
        case QOP_ADD:
            qf = Q6_Vqf16_vadd_VhfVhf(a, b);
            break;
        case QOP_SUB:
            qf = Q6_Vqf16_vsub_VhfVhf(a, b);
            break;
        default:
            qf = Q6_Vqf16_vmpy_VhfVhf(a, b);
            break;
        }
        memcpy(output, &qf, sizeof(qf));
        expect_h(0, hf_cases[i].qf);
        check_output_h(__LINE__, 1);
    }
    for (int i = 0; i < ARRAY_SIZE(sf_cases); i++) {
        HVX_Vector a = Q6_V_vsplat_R(sf_cases[i].a);
        HVX_Vector b = Q6_V_vsplat_R(sf_cases[i].b);
        HVX_Vector qf;

        switch (sf_cases[i].op) {
        case QOP_ADD:
            qf = Q6_Vqf32_vadd_VsfVsf(a, b);
            break;
        case QOP_SUB:
            qf = Q6_Vqf32_vsub_VsfVsf(a, b);
            break;
        default:
            qf = Q6_Vqf32_vmpy_VsfVsf(a, b);
            break;
        }
        memcpy(output, &qf, sizeof(qf));
        expect_w(0, sf_cases[i].qf);
        check_output_w(__LINE__, 1);
    }
}

/*
 * Convert a qf32 with the given significand, exponent and extension bits
 * to sf.  The extension bits are the Q, E, R and L bits, in that order from
 * the least significant.
 */
static void qf32_ext_to_sf(uint32_t qf, uint32_t ext, HVX_Vector *result)
{
    MMVector bits;

    for (int i = 0; i < MAX_VEC_SIZE_BYTES; i++) {
        bits.ub[i] = (ext >> (i % 4)) & 1;
    }
    asm volatile(
        "v1 = vmemu(%[bits])\n"
        "v2 = vsplat(%[qf])\n"
        "v3.x = vsetqfext(v1, %[mask])\n"
        "v4 = vmerge(v3.x, v2.w)\n"
        "v5.sf = v4.qf32\n"
        "vmemu(%[out]) = v5\n"
        :
        : [bits] "r"(&bits), [qf] "r"(qf), [mask] "r"(-1), [out] "r"(result)
        : "v1", "v2", "v3", "v4", "v5", "memory");
}

/*
 * Rounding a qf32 to a subnormal sf.  The inexact bit is R != Q, and the
 * number is a little less than the one its significand says if R is set and
 * a little more otherwise, which matters when it's at a tie.
 */
static void test_qf32_to_sf_subnormal(void)
{
    static const struct {
        uint32_t qf, ext, sf;
    } cases[] = {
        { 0x555556ff, 0x0, 0x002aaaab },
        { 0x555556ff, 0x1, 0x002aaaab },
        { 0x555556ff, 0x4, 0x002aaaab },
        { 0x555556ff, 0xc, 0x002aaaab },
        { 0x555556ff, 0xd, 0x002aaaac },
        { 0xaaaaacff, 0x4, 0x802aaaaa },
        { 0xaaaaacff, 0x8, 0x802aaaaa },
        { 0xaaaaacff, 0xc, 0x802aaaaa },
        { 0x008000ff, 0xc, 0x00004000 },
        { 0x800000ff, 0xc, 0x80400000 },
        { 0x555557fc, 0xc, 0x00055555 },
        { 0xaaaaabfd, 0xc, 0x800aaaab },
    };

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        HVX_Vector result;

        qf32_ext_to_sf(cases[i].qf, cases[i].ext, &result);
        memcpy(output, &result, sizeof(result));
        expect_w(0, cases[i].sf);
        check_output_w(__LINE__, 1);
    }
}

/*
 * Converting an hf value that has few significant bits to qf16 and back must
 * give the same value, which checks the extension bits as well.
 */
static uint16_t small_hf(int code)
{
    int e = (code >> 3) & 0xf;
    int frac = code & 7;
    _Float16 h = e ? __builtin_scalbn(8 | frac, e - 10)
                   : __builtin_scalbn(frac, -9);
    uint16_t bits;

    if (code & 0x80) {
        h = -h;
    }
    memcpy(&bits, &h, sizeof(bits));
    return bits;
}

static void test_qf16_hf_round_trip(void)
{
    for (int blk = 0; blk < 2; blk++) {
        MMVector input;

        for (int i = 0; i < MAX_VEC_SIZE_BYTES / 2; i++) {
            int code = blk * MAX_VEC_SIZE_BYTES / 2 + i;

            /* 0x80 would be negative zero */
            input.uh[i] = code == 0x80 ? 0 : small_hf(code);
            expect[0].uh[i] = input.uh[i];
        }
        asm volatile(
            "v2 = vmemu(%[in])\n"
            "v0.qf16 = v2.hf\n"
            "v1.hf = v0.qf16\n"
            "vmemu(%[out]) = v1\n"
            :
            : [in] "r"(&input), [out] "r"(&output[0])
            : "v0", "v1", "v2", "memory");
        check_output_uh(__LINE__, 1);
    }
}

int main()
{
    test_qf16();
    test_qf32();
    test_qf_negative_power_of_two();
    test_qf16_ilog2_nan_inf();
    test_vmax_vmin_nan();
    test_qf32_bf_conversion();
    test_qf_zero_negative();
    test_qf_encoding();
    test_qf32_to_sf_subnormal();
    test_qf16_hf_round_trip();
    test_vconv_qf16_f8();
    test_vconv_f8_qf16();

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}

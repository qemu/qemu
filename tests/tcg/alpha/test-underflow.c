/*
 * Test Alpha underflow detection and flush to zero.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FPCR_DYN_NORMAL (2ULL << 58)
#define FPCR_DYN_PLUS   (3ULL << 58)
#define FPCR_INE        (1ULL << 56)
#define FPCR_UNF        (1ULL << 55)

#define D_MIN           0x0010000000000000ULL   /* 0x4p-1024 */
#define D_ONE           0x3ff0000000000000ULL
#define D_TWO           0x4000000000000000ULL

static int failed;

static double from_bits(uint64_t x)
{
    double d;

    memcpy(&d, &x, sizeof(d));
    return d;
}

static uint64_t to_bits(double d)
{
    uint64_t x;

    memcpy(&x, &d, sizeof(x));
    return x;
}

static void set_fpcr(uint64_t fpcr)
{
    asm volatile("excb\n\tmt_fpcr %0\n\texcb" : : "f"(from_bits(fpcr)));
}

static uint64_t get_fpcr(void)
{
    double fpcr;

    asm volatile("excb\n\tmf_fpcr %0\n\texcb" : "=f"(fpcr));
    return to_bits(fpcr);
}

#define OP(name, insn)                                                  \
static uint64_t name(uint64_t a, uint64_t b)                            \
{                                                                       \
    double r;                                                           \
                                                                        \
    asm volatile(insn " %1,%2,%0\n\ttrapb"                              \
                 : "=&f"(r) : "f"(from_bits(a)), "f"(from_bits(b)));    \
    return to_bits(r);                                                  \
}

OP(mult, "mult")
OP(divt_d, "divt/d")
OP(divt_sud, "divt/sud")
OP(mulg, "mulg")
OP(addt, "addt")
OP(addt_sui, "addt/sui")

static uint64_t cvtts_sud(uint64_t a)
{
    double r;

    asm volatile("cvtts/sud %1,%0\n\ttrapb" : "=&f"(r) : "f"(from_bits(a)));
    return to_bits(r);
}

static void check(const char *name, uint64_t r, uint64_t want_r,
                  uint64_t want_exc)
{
    uint64_t exc = get_fpcr() & (FPCR_INE | FPCR_UNF);

    if (r != want_r || exc != want_exc) {
        printf("FAIL %s: got %016llx exc %016llx, "
               "want %016llx exc %016llx\n", name,
               (unsigned long long)r, (unsigned long long)exc,
               (unsigned long long)want_r, (unsigned long long)want_exc);
        failed = 1;
    }
}

int main(void)
{
    uint64_t r;

    /* Rounds up to the smallest normal: not tiny, so no underflow. */
    set_fpcr(FPCR_DYN_PLUS);
    r = divt_d(D_MIN, 0x3ff0000000000001ULL);
    check("divt/d up", r, D_MIN, FPCR_INE);

    /*
     * A denormal operand traps to the kernel, which detects tininess
     * after rounding. The quotient is delivered as the smallest normal
     * but is tiny with an unbounded exponent.
     */
    set_fpcr(FPCR_DYN_PLUS);
    r = divt_sud(0x000fffffffffffffULL, 0x3fefffffffffffffULL);
    check("divt/sud denormal up", r, D_MIN, FPCR_UNF | FPCR_INE);

    /* Normal operands go back to the hardware's tininess. */
    set_fpcr(FPCR_DYN_PLUS);
    r = divt_sud(D_MIN, 0x3ff0000000000001ULL);
    check("divt/sud up", r, D_MIN, FPCR_INE);

    /*
     * A conversion after a divide with a denormal operand uses the
     * hardware's tininess too. It rounds up to FLT_MIN.
     */
    set_fpcr(FPCR_DYN_PLUS);
    divt_sud(0x000fffffffffffffULL, 0x3fefffffffffffffULL);
    set_fpcr(FPCR_DYN_PLUS);
    r = cvtts_sud(0x380fffffc0080000ULL);
    check("cvtts/sud up", r, 0x3810000000000000ULL, FPCR_INE);

    /* Rounds to the smallest normal, which is delivered, not flushed. */
    set_fpcr(FPCR_DYN_NORMAL);
    r = mult(D_MIN, 0x3fefffffffffffffULL);
    check("mult to min normal", r, D_MIN, FPCR_INE);

    /* An exact denormal is flushed to zero with underflow and inexact. */
    set_fpcr(FPCR_DYN_NORMAL);
    r = mult(D_MIN, 0x3fd0000000000000ULL);
    check("mult denormal", r, 0, FPCR_UNF | FPCR_INE);

    /* A negative one is flushed to +0. */
    set_fpcr(FPCR_DYN_NORMAL);
    r = mult(D_MIN | (1ULL << 63), 0x3fd0000000000000ULL);
    check("mult -denormal", r, 0, FPCR_UNF | FPCR_INE);

    /*
     * A flushed VAX result does not affect the next IEEE instruction.
     * The MULT without /U turns on flush to zero.
     */
    set_fpcr(FPCR_DYN_NORMAL);
    mult(D_ONE, D_ONE);
    mulg(0x0100000000000000ULL, 0x0100000000000000ULL);
    r = addt(D_ONE, D_ONE);
    if (r != D_TWO) {
        printf("FAIL addt after mulg: got %016llx\n", (unsigned long long)r);
        failed = 1;
    }

    /*
     * Clearing INED in the FPCR does not enable the trap: SWCR still
     * disables it, so the kernel records inexact without a signal.
     */
    set_fpcr(FPCR_DYN_NORMAL);
    r = addt_sui(D_ONE, 0x3c30000000000000ULL);
    check("addt/sui inexact", r, D_ONE, FPCR_INE);

    puts(failed ? "FAILED" : "OK");
    return failed;
}

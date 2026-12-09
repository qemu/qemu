/*
 * Test base register modification by PA 2.0 prefetches,
 * which are loads to %r0.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdio.h>

static int buf[64];

#define TEST(insn, idx, expect)                                         \
    do {                                                                \
        unsigned long b = (unsigned long)&buf[32];                      \
        unsigned long x = (idx);                                        \
        long d;                                                         \
        asm volatile(insn : "+r"(b) : "r"(x) : "memory");               \
        d = b - (unsigned long)&buf[32];                                \
        if (d != (expect)) {                                            \
            fprintf(stderr, "%s: base moved by %ld, expected %d\n",     \
                    insn, d, (expect));                                 \
            err = 1;                                                    \
        }                                                               \
    } while (0)

int main(void)
{
    int err = 0;

    TEST("ldws,mb 8(%0),%%r0", 0, 8);
    TEST("ldws,ma 8(%0),%%r0", 0, 8);
    TEST("ldwm 64(%0),%%r0", 0, 64);
    TEST("ldwx,sm %1(%0),%%r0", 3, 12);
    TEST("ldwx,m %1(%0),%%r0", 3, 3);
    TEST("ldwm -64(%0),%%r0", 0, -64);
    TEST("ldw 8(%0),%%r0", 0, 0);
    return err;
}

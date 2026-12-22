/*
 * Test if reserved pmpaddr bits are zero on read and write.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

.option norvc
	.text
	.global _start

_start:
	lla	t0, trap
	csrw	mtvec, t0

	la	x8, dpage

        /* A=TOR, RWX */
	li	t0, 0x0f
	csrw	pmpcfg0, t0
	srli	x9, x8, 2

	/* Reserved bits [63:54].  */
	li	t0, 0xffc0000000000000
	or	x9, x9, t0
	csrw	pmpaddr0, x9

	csrr	t1, pmpaddr0
	and	t1, t1, t0
	bnez	t1, _fail

	li	a0, 0
	j	_exit

_fail:
	li	a0, 1
	j	_exit

trap:
	# Any trap is a fail code 1
	li	a0, 1

# Exit code in a0
_exit:
	lla	a1, semiargs
	li	t0, 0x20026	# ADP_Stopped_ApplicationExit
	sd	t0, 0(a1)
	sd	a0, 8(a1)
	li	a0, 0x20	# TARGET_SYS_EXIT_EXTENDED

	# Semihosting call sequence
	.balign	16
	slli	zero, zero, 0x1f
	ebreak
	srai	zero, zero, 0x7
	j	.

	.data

	.balign	64
cbo_step:
	.word 0
buffer:
	.fill 64, 1, 0xa5

	.balign	16
semiargs:
	.space	16

	.p2align 12
dpage:
	.fill 4096, 1, 0x5a

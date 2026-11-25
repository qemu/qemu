/*
 * Test that UXL will never be read as greater than SXL.
 *
 * Based on Gitlab 4821 testcase, which is derived from riscv-arch-test.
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

	csrr	s0, mstatus
	li	t0, 0xf
	slli	t0, t0, 32
	not	t0, t0
	and	t1, s0, t0
	li	t2, 0x6                // SXL = 01, UXL = 10
	slli	t2, t2, 32
	or	t1, t1, t2
	csrw	mstatus, t1
	csrr	s1, mstatus
	csrw	mstatus, s0            // restore

	srli	t1, s1, 34
	andi	t1, t1, 3              // SXL
	srli	t2, s1, 32
	andi	t2, t2, 3              // UXL
	sltu	a0, t1, t2             // fail if SXL < UXL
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
	.balign	16
semiargs:
	.space	16

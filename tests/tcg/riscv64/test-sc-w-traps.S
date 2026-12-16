/*
 * Test that lr.w and sc.w correctly generate faults.
 * Derived from Gitlab 4100.
 *
 * Copyright (c) 2026 Western Digital
 * Author:  Alistair Francis <alistair.francis@wdc.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

.option norvc
	.text
	.global _start

_start:
	lla	t0, trap_load_fault
	csrw	mtvec, t0

	li	x8, 0x100
	li	x15, 0xADDEDCAB
	li	x14, 0xBAD

	lr.w	x14, (x8)       # should raise load access fault

_fail_load:
	li	a0, 1
	j	_exit

	addi	x6, x0, -1107

	lla	t0, trap_store_fault
	csrw	mtvec, t0

	sc.w	x6, x15, (x8)   # should raise store/AMO access fault

_fail_store:
	li	a0, 1
	j	_exit

trap_load_fault:
	csrr	t0, mcause
	li	t1, 5		/* Load access fault. */
	bne	t0, t1, trap_fail

	/* Skip next two instructions in _fail_load */
	csrr	t0, mepc
	addi	t0, t0, 12
	csrw	mepc, t0
	mret

trap_store_fault:
	csrr	t0, mcause
	li	t1, 7		/* Store/AMO access fault. */
	bne	t0, t1, trap_fail

	li	a0, 0
	j	_exit

trap_fail:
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

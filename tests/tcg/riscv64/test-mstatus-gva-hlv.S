/*
 * Test that a hlv fault will set mstatus.GVA.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define MSTATUS_GVA                             (1 << 38)
#define RISCV_EXCP_LOAD_GUEST_ACCESS_FAULT      21

.option norvc
	.text
	.global _start

_start:
	/*
	 * hlv accesses are done with the effective privilege of the
	 * guest, so PMP applies even in M-mode.  Allow all memory.
	 */
	li	t0, -1
	csrw	pmpaddr0, t0
	/* NAPOT, RWX.  */
	li	t0, 0x1f
	csrw	pmpcfg0, t0

	lla	t0, trap
	csrw mtvec, t0

	/*
	 * Enable two-stage translation (Sv39x4 in hgatp) pointing to an
	 * empty (all zeroes) root page table in .data.  Sv39x4 root tables
	 * are 16KiB and must be 16KiB aligned.
	 */
	lla		t0, gstage_root_pt
	srli		t0, t0, 12
	/* Mode = 8 (Sv39x4).  */
	li		t1, 8 << 60
	or		t0, t0, t1
	csrw		hgatp, t0
	hfence.gvma	zero, zero

	/* Set vsatp to Bare, i.e. guest virtual == guest physical.  */
	csrw		vsatp, zero
	hfence.vvma	zero, zero

	/* This should trigger a load guest page fault into M-mode. */
	li      a0, 0x1000
	hlv.w   a1, (a0)

	/* hlv must fault; reaching this point is an error. */
	li	a0, 1
	j	_exit

trap:
	/* Assert that we got ourselves a load guest-page fault.  */
	csrr	t0, mcause
	li	t1, RISCV_EXCP_LOAD_GUEST_ACCESS_FAULT
	li	a0, 2
	bne	t0, t1, _exit

	csrr	t0, mstatus
	li      t1, MSTATUS_GVA
	and	t0, t0, t1
	li	a0, 3
	beqz	t0, _exit

	li	a0, 0

/* Exit code in a0. */
_exit:
	lla	a1, semiargs
	li	t0, 0x20026	/* ADP_Stopped_ApplicationExit */
	sd	t0, 0(a1)
	sd	a0, 8(a1)
	li	a0, 0x20	/* TARGET_SYS_EXIT_EXTENDED */

	/* Semihosting call sequence. */
	.balign	16
	slli	zero, zero, 0x1f
	ebreak
	srai	zero, zero, 0x7
	j	.

	.data
	.balign	16384
gstage_root_pt:
	.space	16384

	.balign	16
semiargs:
	.space	16

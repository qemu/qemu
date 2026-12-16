/*
 * Test that a breakpoint taken from VS-mode into HS-mode sets hstatus.GVA,
 * since stval holds a guest virtual address (the ebreak pc).
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define MSTATUS_MPP_S   (1 << 11)
#define MSTATUS_MPV     (1 << 39)
#define HSTATUS_GVA     (1 << 6)
#define CAUSE_BREAKPOINT 3

	.option	norvc
	.text
	.global	_start
_start:
	/* Allow lower privilege modes to access all memory. */
	li	t0, -1
	csrw	pmpaddr0, t0
	li	t0, 0x1f	/* NAPOT, RWX */
	csrw	pmpcfg0, t0

	/* Delegate breakpoints from M-mode to HS-mode; hedeleg stays 0. */
	li	t0, 1 << CAUSE_BREAKPOINT
	csrw	medeleg, t0
	lla	t0, hs_trap
	csrw	stvec, t0

	/* mret into VS-mode (MPP=S, MPV=1) at vs_code. */
	li	t0, MSTATUS_MPP_S | MSTATUS_MPV
	csrs	mstatus, t0
	lla	t0, vs_code
	csrw	mepc, t0
	mret

vs_code:
	nop
vs_ebreak:
	ebreak
	j	.

hs_trap:
	/*
	 * Use a0 to write distinct error codes based on
	 * what went wrong.  Makes for a more pleasant time
	 * trying to find out why the test refuses to pass.
	 */
	csrr	t0, scause
	li	t1, CAUSE_BREAKPOINT
	li	a0, 1
	bne	t0, t1, _exit

	csrr	t0, stval
	lla	t1, vs_ebreak
	li	a0, 2
	bne	t0, t1, _exit

	csrr	t0, hstatus
	andi	t0, t0, HSTATUS_GVA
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
	.balign	16
semiargs:
	.space	16

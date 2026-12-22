/*
 * Test that a trap taken into VS-mode does not modify hstatus.GVA, htval
 * or htinst. These are HS-level state, written only by traps taken into
 * HS-mode.
 *
 * A breakpoint is delegated to VS-mode via medeleg and hedeleg. The
 * ecall from VS-mode (never delegated) brings us back to M-mode, where
 * the three registers are checked against the values set up before.
 *
 * AI reduced from the reproducer attached to
 * https://gitlab.com/qemu-project/qemu/-/work_items/4951.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 */

#define MSTATUS_MPP_S   (1 << 11)
#define MSTATUS_MPV     (1 << 39)
#define HSTATUS_GVA     (1 << 6)
#define CAUSE_BREAKPOINT 3
#define CAUSE_VS_ECALL  10

#define HTVAL_VAL       0x45670
#define HTINST_VAL      0x3000

#define CSR_HEDELEG     0x602
#define CSR_VSTVEC      0x205

	.option	norvc
	.text
	.global	_start

_start:
	/* Allow lower privilege modes to access all memory. */
	li	t0, -1
	csrw	pmpaddr0, t0
	li	t0, 0x1f	/* NAPOT, RWX */
	csrw	pmpcfg0, t0

	lla	t0, m_trap
	csrw	mtvec, t0
	lla	t0, vs_trap
	csrw	CSR_VSTVEC, t0

	/* Delegate breakpoints M -> HS (medeleg) and HS -> VS (hedeleg). */
	li	t0, 1 << CAUSE_BREAKPOINT
	csrw	medeleg, t0
	csrw	CSR_HEDELEG, t0

	/* Set up the state that must survive a trap into VS-mode. */
	li	t0, HTVAL_VAL
	csrw	htval, t0
	li	t0, HTINST_VAL
	csrw	htinst, t0
	li	t0, HSTATUS_GVA
	csrs	hstatus, t0

	/*
	 * Save what htval/htinst read back, in case an implementation
	 * does not hold the values as written.
	 */
	csrr	s1, htval
	csrr	s2, htinst

	/* Sanity check: the setup itself must have worked. */
	csrr	t0, hstatus
	andi	t0, t0, HSTATUS_GVA
	li	a0, 1
	beqz	t0, _exit

	/* mret into VS-mode (MPP=S, MPV=1) at vs_code. */
	li	t0, MSTATUS_MPP_S | MSTATUS_MPV
	csrs	mstatus, t0
	lla	t0, vs_code
	csrw	mepc, t0
	mret

vs_code:
	ebreak
	/* Not reached: the breakpoint is taken into VS-mode. */
	li	a0, 2
	j	_exit

vs_trap:
	/* Trap taken into VS-mode. Go back to M-mode. */
	ecall
	j	.

m_trap:
	csrr	t0, mcause
	li	t1, CAUSE_VS_ECALL
	li	a0, 3		/* not the ecall from vs_trap */
	bne	t0, t1, _exit

	csrr	t0, hstatus
	andi	t0, t0, HSTATUS_GVA
	li	a0, 4		/* hstatus.GVA was cleared */
	beqz	t0, _exit

	csrr	t0, htval
	li	a0, 5		/* htval was overwritten */
	bne	t0, s1, _exit

	csrr	t0, htinst
	li	a0, 6		/* htinst was overwritten */
	bne	t0, s2, _exit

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

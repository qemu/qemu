/*
 * Test that an illegal instruction from VS mode into M mode
 * does not set mstatus.GVA.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define MSTATUS_MPP		(0b11 << 11)
#define MSTATUS_MPV		(1 << 39)
#define MSTATUS_GVA		(1 << 38)
#define RISCV_EXCP_ILLEGAL_INST	2

.option norvc
	.text
	.global _start

_start:
	lla	t0, trap
	csrw	mtvec, t0

	/* All traps go to M-mode.  */
	csrw	medeleg, zero

	/*
	 * We need to set PMP to avoid that 'mret' to lower priv
	 * cause an insn access fault ...
	 */
	li      t0, -1
	csrw    pmpaddr0, t0
	/* NAPOT, RWX */
	li	t0, 0x1F
	csrw	pmpcfg0, t0

	/*
	 * Set mstatus to drop into VS-mode:
	 * - MPP (12:11) = 01 (S-mode)
	 * - MPV (39) = 1 (V mode enabled)
	 */
	li	t1, MSTATUS_MPP | MSTATUS_MPV
	csrc	mstatus, t1
	li	t1, (1 << 11) | MSTATUS_MPV
	csrs	mstatus, t1

	lla	t0, vs_mode
	csrw    mepc, t0
	mret

vs_mode:
	/*
	 * This should always throw an illegal insn excp
	 * if we're not on machine mode.  In other words,
	 * we'll go to 'trap'.
	 */
	csrr	t0, mstatus

	/* If we're here we failed.  */
	li	a0, 1
	j	_exit

trap:
	/* Check for illegal insn cause.  */
	csrr	t0, mcause
	li	a0, 2
	li	t1, RISCV_EXCP_ILLEGAL_INST
	bne	t0, t1, _exit

	/*
	 * In theory we could skip checks for MPP and MPV to
	 * assert we came from VS-mode (what else could happen?).
	 * Alas, life is hard, writing ASM tests is harder and
	 * all sorts of weird stuff happens.
	 */
	csrr	t0, mstatus
	li	a0, 3
	srli	t1, t0, 11
	andi	t1, t1, 0b11
	li	t2, 1
	bne	t1, t2, _exit

	li	a0, 4
	srli	t1, t0, 39
	andi	t1, t1, 1
	li	t2, 1
	bne	t1, t2, _exit

	/* Finally, check if GVA is zero.  */
	li	a0, 5
	li	t1, MSTATUS_GVA
	and	t1, t1, t0
	bnez	t1, _exit

	/* We made it.  */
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
semiargs:
	.space	16

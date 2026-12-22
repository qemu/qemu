/*
 * fli.h with Zfa and Zvfh but not Zfh. zfa.adoc: "If the Zfh or
 * Zvfh extension is implemented, FLI.H performs the analogous
 * operation" (fli.h is listed under Zfa for Zfh or Zvfh).
 *
 * Exit codes:
 *  1 = fli.h raised illegal instruction
 *  2 = fli.h wrote the wrong value
 *  0 = success
 *
 * Adapted from the attached testcase in:
 * https://gitlab.com/qemu-project/qemu/-/work_items/4684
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

	/* mstatus.FS = Initial */
	li	t0, 0x2000
	csrs	mstatus, t0

	li	a5, 0

	/* fli.h fa0, 1.0 (rs1 = 16 selects 1.0) */
	.insn r 0x53, 0, 0x7a, f10, x16, x1

	/* Zfhmin */
	fmv.x.h a0, fa0

	/* binary16 1.0 */
	li a1, 0x3c00
	mv a2, a5

	bnez a2, 1f

	beq a0, a1, 1f

	li a2, 2

1:	slli a0, a2, 16
	li t2, 0x5555
	beqz a2, 2f
	li t2, 0x3333

2:	or a0, a0, t2
	li t1, 0x100000
	sw a0, 0(t1)

	j	_exit

trap:
	/* Record the trap and skip the instruction.  */
	li a5, 1
	csrr t1, mepc
	addi t1, t1, 4
	csrw mepc, t1
	mret

/*
 * Exit code must be in a0 but the original testcase wrote it in
 * a2. Copy it beforehand.
 */
_exit:
	mv	a0, a2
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

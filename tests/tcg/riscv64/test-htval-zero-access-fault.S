/*
 * Test that htval/mtval2 are zero when a load access fault is raised
 * because a G-stage page table read hits a physical address with no
 * memory.  This is not a guest-page fault, so the CSRs must not
 * carry a guest physical address.
 *
 * Reduced from the reproducer attached to
 * https://gitlab.com/qemu-project/qemu/-/work_items/4955.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define LOAD_ACCESS_FAULT	5

#define mstatus_MPP_S		(1 << 11)
#define hstatus_SPV		(1 << 7)
#define hstatus_SPP		(1 << 8)

#define CSR_MTVAL2		0x34b

/* No memory is mapped here in the virt machine. */
#define NOMEM			0x2000000000

/* Start of RAM in the virt machine, see semihost.ld. */
#define RAM_BASE		0x80000000

.option norvc
	.text
	.global _start

_start:
	lla	t0, m_trap
	csrw	mtvec, t0
	lla	t0, hs_trap
	csrw	stvec, t0

	/* Allow S-mode access through PMP (NAPOT, RWX).  */
	li	t0, -1
	csrw	pmpaddr0, t0
	li	t0, 0x1f
	csrw	pmpcfg0, t0

	/*
	 * G-stage root table (Sv39x4):
	 * - entry 0 is a non-leaf PTE (V=1, R=W=X=0) pointing to a page
	 *   with no memory.
	 * - entry 2 identity maps the 1 GiB at RAM_BASE (our code) as a
	 *   leaf with V, R, W, X, U, A, D set.
	 */
	lla	t0, gstage_root_pt
	li	t1, ((NOMEM >> 12) << 10) | 1
	sd	t1, 0(t0)
	li	t1, ((RAM_BASE >> 12) << 10) | 0xdf
	sd	t1, 16(t0)

	srli	t0, t0, 12
	li	t1, (8 << 60)
	or	t0, t0, t1
	csrw	hgatp, t0
	hfence.gvma

	/* GVA == GPA. */
	csrw	vsatp, zero

	/* Phase 0: the access fault is taken into M-mode. */
	li	s0, 0
	csrw	medeleg, zero

enter_vs:
	/* sret into VS-mode (SPV=1, SPP=1) */
	li	t0, hstatus_SPV | hstatus_SPP
	csrs	hstatus, t0
	lla	t0, vs_payload
	csrw	sepc, t0
	sret

vs_payload:
	/*
	 * The VS-stage is Bare, so the G-stage walk starts right away
	 * and reads the PTE from NOMEM: load access fault.  Use a
	 * non-zero GPA, otherwise a stale htval could not be told apart
	 * from zero.
	 */
	li	t0, 0x1000
	ld	t1, 0(t0)
	j	_fail

m_trap:
	csrr	t0, mcause
	li	t1, LOAD_ACCESS_FAULT
	bne	t0, t1, _fail
	csrr	t0, CSR_MTVAL2
	bnez	t0, _fail
	bnez	s0, _fail

	/* Phase 1: delegate the access fault to HS-mode and try again. */
	li	s0, 1
	li	t0, (1 << LOAD_ACCESS_FAULT)
	csrw	medeleg, t0
	j	enter_vs

hs_trap:
	csrr	t0, scause
	li	t1, LOAD_ACCESS_FAULT
	bne	t0, t1, _fail
	csrr	t0, htval
	bnez	t0, _fail
	/* We must have gone through the M-mode phase first. */
	beqz	s0, _fail

	li	a0, 0
	j	_exit

_fail:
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

# Root G-stage page table (16 KiB aligned for Sv39x4)
.section .bss
	.align 14
gstage_root_pt:
	.space 16384

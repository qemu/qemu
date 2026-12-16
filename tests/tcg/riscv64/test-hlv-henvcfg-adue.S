/*
 * Test that a HLV instruction executed with V=0 honors henvcfg.ADUE for
 * its VS-stage translation.
 *
 * With menvcfg.ADUE=1 and henvcfg.ADUE=0, the VS-stage must behave as
 * Svade: a leaf PTE with A=0 raises a load page fault instead of having
 * its A bit updated by hardware.
 *
 * AI reduced from the reproducer attached to
 * https://gitlab.com/qemu-project/qemu/-/work_items/4815.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define MENVCFG_ADUE    (1 << 61)
#define HENVCFG_ADUE    (1 << 61)
#define HSTATUS_SPVP    (1 << 8)
#define SATP_SV39       (8 << 60)
#define CAUSE_LOAD_PAGE_FAULT 13

#define CSR_HENVCFG     0x60a

/* Sv39 gigapage leaf: V | R | W | X, A = D = 0, U = 0. */
#define PTE_VRWX        0xf

#define VA              0x80000000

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

	/* menvcfg.ADUE=1, henvcfg.ADUE=0. */
	li	t0, MENVCFG_ADUE
	csrs	menvcfg, t0
	li	a0, 1		/* menvcfg.ADUE not settable: no Svadu? */
	csrr	t1, menvcfg
	and	t1, t1, t0
	beqz	t1, _exit
	li	t0, HENVCFG_ADUE
	csrc	CSR_HENVCFG, t0
	li	a0, 2		/* henvcfg.ADUE did not clear */
	csrr	t1, CSR_HENVCFG
	and	t1, t1, t0
	bnez	t1, _exit

	/*
	 * VS-stage: Sv39, root table with a single 1 GiB identity leaf
	 * for VA 0x80000000 with A=0. hgatp stays Bare.
	 */
	csrw	hgatp, zero
	lla	t0, vs_root
	srli	t0, t0, 12
	li	t1, SATP_SV39
	or	t0, t0, t1
	csrw	vsatp, t0

	li	t0, (VA >> 12) << 10	/* PPN of the leaf */
	ori	t0, t0, PTE_VRWX
	lla	t1, vs_root
	sd	t0, 2 * 8(t1)		/* VPN[2] of VA is 2 */

	hfence.gvma
	hfence.vvma

	/* HLV accesses use the VS privilege level. */
	li	t0, HSTATUS_SPVP
	csrs	hstatus, t0

	li	t1, VA
	li	a0, 3		/* HLV succeeded, expected a page fault */
	hlv.w	t2, (t1)
	j	_exit

m_trap:
	csrr	t0, mcause
	li	t1, CAUSE_LOAD_PAGE_FAULT
	li	a0, 4		/* wrong exception cause */
	bne	t0, t1, _exit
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

	.balign	4096
vs_root:
	.space	4096

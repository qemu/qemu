/*
 * ARM hflags
 *
 * This code is licensed under the GNU GPL v2 or later.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "helper.h"
#include "internals.h"
#include "cpu-features.h"
#include "exec/translation-block.h"
#include "accel/tcg/cpu-ops.h"
#include "cpregs.h"

static inline bool fgt_svc(const CPUARMState *env, int el)
{
    /*
     * Assuming fine-grained-traps are active, return true if we
     * should be trapping on SVC instructions. Only AArch64 can
     * trap on an SVC at EL1, but we don't need to special-case this
     * because if this is AArch32 EL1 then arm_fgt_active() is false.
     * We also know el is 0 or 1.
     */
    return el == 0 ?
        FIELD_EX64(env->cp15.fgt_exec[FGTREG_HFGITR], HFGITR_EL2, SVC_EL0) :
        FIELD_EX64(env->cp15.fgt_exec[FGTREG_HFGITR], HFGITR_EL2, SVC_EL1);
}

/* Return true if memory alignment should be enforced. */
static bool aprofile_require_alignment(const CPUARMState *env,
                                       int el, uint64_t sctlr)
{
#ifdef CONFIG_USER_ONLY
    return false;
#else
    /* Check the alignment enable bit. */
    if (sctlr & SCTLR_A) {
        return true;
    }

    /*
     * With PMSA, when the MPU is disabled, all memory types in the
     * default map are Normal, so don't need aligment enforcing.
     */
    if (arm_feature(env, ARM_FEATURE_PMSA)) {
        return false;
    }

    /*
     * Pre-v6 had a completely different model for unaligned accesses,
     * which doesn't include taking unaligned faults for Device memory.
     * v6 has the new model only when SCTLR.U is set. Later architecture
     * versions repurpose the SCTLR bit for something else, so we mustn't
     * test it except for actual v6 CPUs.
     */
    if (!arm_feature(env, ARM_FEATURE_V6) ||
        (!arm_feature(env, ARM_FEATURE_V7) && !(sctlr & SCTLR_U))) {
        return false;
    }

    /*
     * With VMSA, if translation is disabled, then the default memory type
     * is Device(-nGnRnE) instead of Normal, which requires that alignment
     * be enforced.  Since this affects all ram, it is most efficient
     * to handle this during translation.
     */
    if (sctlr & SCTLR_M) {
        /* Translation enabled: memory type in PTE via MAIR_ELx. */
        return false;
    }
    if (el < 2 && (arm_hcr_el2_eff(env) & (HCR_DC | HCR_VM))) {
        /* Stage 2 translation enabled: memory type in PTE. */
        return false;
    }
    return true;
#endif
}

bool access_secure_reg(const CPUARMState *env)
{
    bool ret = (arm_feature(env, ARM_FEATURE_EL3) &&
                !arm_el_is_aa64(env, 3) &&
                !(env->cp15.scr_el3 & SCR_NS));

    return ret;
}

static CPUARMTBFlags rebuild_hflags_common(const CPUARMState *env, int fp_el,
                                           ARMMMUIdx mmu_idx)
{
    CPUARMTBFlags flags = {};

    DP_TBFLAG_ANY(flags, FPEXC_EL, fp_el);
    DP_TBFLAG_ANY(flags, MMUIDX, arm_to_core_mmu_idx(mmu_idx));

    if (arm_singlestep_active(env)) {
        DP_TBFLAG_ANY(flags, SS_ACTIVE, 1);
    }

    return flags;
}

static void rebuild_hflags_common_32(CPUARMTBFlags *flags,
                                     const CPUARMState *env)
{
    bool sctlr_b = arm_sctlr_b(env);

    if (sctlr_b) {
        DP_TBFLAG_A32(*flags, SCTLR__B, 1);
    }
    if (arm_cpu_data_is_big_endian_a32(env, sctlr_b)) {
        DP_TBFLAG_ANY(*flags, BE_DATA, 1);
    }
    DP_TBFLAG_A32(*flags, NS, !access_secure_reg(env));
}

static void rebuild_hflags_common_aprofile(CPUARMTBFlags *flags,
                                           const CPUARMState *env, int el,
                                           uint64_t sctlr, bool il)
{
    if (il) {
        DP_TBFLAG_ANY(*flags, PSTATE__IL, 1);
    }
    if (env->pstate & PSTATE_UINJ) {
        DP_TBFLAG_ANY(*flags, PSTATE__UINJ, 1);
    }
    if (aprofile_require_alignment(env, el, sctlr)) {
        DP_TBFLAG_ANY(*flags, ALIGN_MEM, 1);
    }
    if (arm_fgt_active(env, el)) {
        DP_TBFLAG_ANY(*flags, FGT_ACTIVE, 1);
        if (fgt_svc(env, el)) {
            DP_TBFLAG_ANY(*flags, FGT_SVC, 1);
        }
    }
}

static CPUARMTBFlags rebuild_hflags_m32(const CPUARMState *env, int fp_el,
                                        ARMMMUIdx mmu_idx)
{
    CPUARMTBFlags flags = rebuild_hflags_common(env, fp_el, mmu_idx);
    uint32_t ccr;

    rebuild_hflags_common_32(&flags, env);
    ccr = env->v7m.ccr[env->v7m.secure];

    /* Without HaveMainExt, CCR.UNALIGN_TRP is RES1. */
    if (ccr & R_V7M_CCR_UNALIGN_TRP_MASK) {
        DP_TBFLAG_ANY(flags, ALIGN_MEM, 1);
    }

    if (arm_v7m_is_handler_mode(env)) {
        DP_TBFLAG_M32(flags, HANDLER, 1);
    }

    /*
     * v8M always applies stack limit checks unless CCR.STKOFHFNMIGN
     * is suppressing them because the requested execution priority
     * is less than 0.
     */
    if (arm_feature(env, ARM_FEATURE_V8) &&
        !((mmu_idx & ARM_MMU_IDX_M_NEGPRI) &&
          (ccr & R_V7M_CCR_STKOFHFNMIGN_MASK))) {
        DP_TBFLAG_M32(flags, STACKCHECK, 1);
    }

    if (arm_feature(env, ARM_FEATURE_M_SECURITY) && env->v7m.secure) {
        DP_TBFLAG_M32(flags, SECURE, 1);
    }
    return flags;
}

/* This corresponds to the ARM pseudocode function IsFullA64Enabled(). */
static bool sme_fa64(const CPUARMState *env, int el)
{
    if (!cpu_isar_feature(aa64_sme_fa64, env_archcpu(env))) {
        return false;
    }

    if (el <= 1 && !el_is_in_host(env, el)) {
        if (!FIELD_EX64(env->vfp.smcr_el[1], SMCR, FA64)) {
            return false;
        }
    }
    if (el <= 2 && arm_is_el2_enabled(env)) {
        if (!FIELD_EX64(env->vfp.smcr_el[2], SMCR, FA64)) {
            return false;
        }
    }
    if (arm_feature(env, ARM_FEATURE_EL3)) {
        if (!FIELD_EX64(env->vfp.smcr_el[3], SMCR, FA64)) {
            return false;
        }
    }

    return true;
}

static int neon_exception_el(const CPUARMState *env, int cur_el)
{
    /*
     * Return the EL to trap to for A32 Neon specific traps
     * (CPACR.ASEDIS and HCPTR.TASE). In the pseudocode these are
     * checked in the same function as the more general trap bits that
     * we handle in fp_exception_el(). Fortunately it is always the
     * case that if the trap/enable bits specify taking an exception
     * to different ELs for the Neon-specific insns and the general fp
     * insns then the trap to the lower of the two ELs has priority,
     * so we can calculate the two target ELs separately and pick the
     * right destination later.  Compare AArch32_CheckAdvSIMDOrFPEnabled().
     *
     * CPACR doesn't exist before v6, but neither does Neon, so we can
     * assume that if we're here testing this then the register exists.
     * HCPTR always exists if EL2 is present.
     */
    uint64_t hcr_el2 = arm_hcr_el2_eff(env);
    bool cpacr_asedis = FIELD_EX64(env->cp15.cpacr_el1, CPACR, ASEDIS);
    bool hcptr_tase = FIELD_EX64(env->cp15.cptr_el[2], HCPTR, TASE);
    bool have_aarch32_el3 =
        arm_feature(env, ARM_FEATURE_EL3) && !arm_el_is_aa64(env, 3);

    if (!arm_feature(env, ARM_FEATURE_NEON_TRAPS)) {
        /* This CPU doesn't implement the trap bits (Cortex-A8) */
        return 0;
    }

    if (arm_feature(env, ARM_FEATURE_EL2) && arm_el_is_aa64(env, 2)) {
        /*
         * The AArch64 CPTR_EL2 has no equivalent to HCPTR.TASE; only
         * an AArch32 EL2 can trap Neon specifically.
         */
        hcptr_tase = false;
    }

    /*
     * We know we're in AArch32, but if this is EL0 and EL1 is AArch64
     * then CPACR_EL1 applies rather than CPACR, and it doesn't have
     * ASEDIS (instead using the same bit for TCPAC).
     */
    if (cur_el == 0 && arm_el_is_aa64(env, 1)) {
        cpacr_asedis = false;
    }

    /* CPACR is ignored if E2H+TGE are both set */
    if ((hcr_el2 & (HCR_E2H | HCR_TGE)) == (HCR_E2H | HCR_TGE)) {
        cpacr_asedis = false;
    }

    /*
     * NSACR.NSASEDIS makes the effective values of HCPTR.TASE and
     * CPACR.ASEDIS be 1 in NonSecure state. NSACR has no
     * effect unless EL3 exists and is AArch32.
     */
    if (have_aarch32_el3 && cur_el <= 2 && !arm_is_secure_below_el3(env)) {
        if (FIELD_EX32(env->cp15.nsacr, NSACR, NSASEDIS)) {
            cpacr_asedis = true;
            hcptr_tase = true;
        }
    }

    if (cpacr_asedis) {
        if (have_aarch32_el3 && (cur_el == 3 || arm_is_secure_below_el3(env))) {
            /* Trap from Secure PL0 or PL1 to Secure PL1 */
            return 3;
        }
        if (cur_el <= 1) {
            /* trap from EL0 or EL1 to EL1 */
            return 1;
        }
    }

    /* HCPTR.TASE traps to EL2, including for execution at EL2 */
    if (hcptr_tase && cur_el <= 2) {
        return 2;
    }
    return 0;
}

static bool arm_d32dis(const CPUARMState *env, int cur_el)
{
    bool cpacr_d32dis = FIELD_EX64(env->cp15.cpacr_el1, CPACR, D32DIS);

    if (!arm_feature(env, ARM_FEATURE_D32DIS)) {
        return false;
    }

    /* If NSACR.NSD32DIS is set, CPACR.D32DIS acts as 1 in NonSecure */
    if ((arm_feature(env, ARM_FEATURE_EL3) && !arm_el_is_aa64(env, 3) &&
         cur_el <= 2 && !arm_is_secure_below_el3(env))) {
        if (FIELD_EX32(env->cp15.nsacr, NSACR, NSD32DIS)) {
            cpacr_d32dis = true;
        }
    }
    return cpacr_d32dis;
}

static CPUARMTBFlags rebuild_hflags_a32(const CPUARMState *env, int fp_el,
                                        ARMMMUIdx mmu_idx)
{
    CPUARMTBFlags flags = rebuild_hflags_common(env, fp_el, mmu_idx);
    int el;
    uint64_t sctlr;

    rebuild_hflags_common_32(&flags, env);

    el = arm_current_el(env);
    sctlr = arm_sctlr(env, el);
    rebuild_hflags_common_aprofile(&flags, env, el, sctlr,
                                   env->uncached_cpsr & CPSR_IL);

    if (arm_el_is_aa64(env, 1)) {
        DP_TBFLAG_A32(flags, VFPEN, 1);
    }

    if (el < 2 && env->cp15.hstr_el2 && arm_is_el2_enabled(env) &&
        (arm_hcr_el2_eff(env) & (HCR_E2H | HCR_TGE)) != (HCR_E2H | HCR_TGE)) {
        DP_TBFLAG_A32(flags, HSTR_ACTIVE, 1);
    }

    /*
     * The SME exception we are testing for is raised via
     * AArch64.CheckFPAdvSIMDEnabled(), as called from
     * AArch32.CheckAdvSIMDOrFPEnabled().
     */
    if (el == 0
        && FIELD_EX64(env->svcr, SVCR, SM)
        && (!arm_is_el2_enabled(env)
            || (arm_el_is_aa64(env, 2) && !(env->cp15.hcr_el2 & HCR_TGE)))
        && arm_el_is_aa64(env, 1)
        && !sme_fa64(env, el)) {
        DP_TBFLAG_A32(flags, SME_TRAP_NONSTREAMING, 1);
    }

    DP_TBFLAG_A32(flags, NEONEXC_EL, neon_exception_el(env, el));

    DP_TBFLAG_A32(flags, D32DIS, arm_d32dis(env, el));

    return flags;
}

/*
 * Return the exception level to which exceptions should be taken for ZT0.
 * C.f. the ARM pseudocode function CheckSMEZT0Enabled, after the ZA check.
 */
static int zt0_exception_el(const CPUARMState *env, int el)
{
#ifndef CONFIG_USER_ONLY
    if (el <= 1
        && !el_is_in_host(env, el)
        && !FIELD_EX64(env->vfp.smcr_el[1], SMCR, EZT0)) {
        return 1;
    }
    if (el <= 2
        && arm_is_el2_enabled(env)
        && !FIELD_EX64(env->vfp.smcr_el[2], SMCR, EZT0)) {
        return 2;
    }
    if (arm_feature(env, ARM_FEATURE_EL3)
        && !FIELD_EX64(env->vfp.smcr_el[3], SMCR, EZT0)) {
        return 3;
    }
#endif
    return 0;
}

/*
 * Return the exception level to which exceptions should be taken for FPMR.
 * Compare the EnFPM bits in the "Accessing FPMR" pseudocode.  Note that
 * the floating-point enabled check will be handled separately.
 */
static int fpmr_exception_el(const CPUARMState *env, int el)
{
    switch (el) {
    case 0:
        if (el_is_in_host(env, 0)) {
            if (!(env->cp15.sctlr_el[2] & SCTLR_EnFPM)) {
                return 2;
            }
            break;
        }
        if (!(env->cp15.sctlr_el[1] & SCTLR_EnFPM)) {
            return 1;
        }
        /* fall through */
    case 1:
        if (!(arm_hcrx_el2_eff(env) & HCRX_ENFPM)) {
            return 2;
        }
        break;
    case 2:
        break;
    case 3:
        return 0;
    default:
        g_assert_not_reached();
    }
    if (arm_feature(env, ARM_FEATURE_EL3)
        && !(env->cp15.scr_el3 & SCR_ENFPM)) {
        return 3;
    }
    return 0;
}

static CPUARMTBFlags rebuild_hflags_a64(const CPUARMState *env, int el,
                                        int fp_el, ARMMMUIdx mmu_idx)
{
    CPUARMTBFlags flags = rebuild_hflags_common(env, fp_el, mmu_idx);
    ARMMMUIdx stage1 = stage_1_mmu_idx(mmu_idx);
    uint64_t sctlr = regime_sctlr(env, stage1);
    uint64_t tcr, hcr;
    int tbii, tbid, mtx;

    rebuild_hflags_common_aprofile(&flags, env, el, sctlr,
                                   env->pstate & PSTATE_IL);

    DP_TBFLAG_ANY(flags, AARCH64_STATE, 1);

    if (arm_cpu_data_is_big_endian_a64(el, sctlr)) {
        DP_TBFLAG_ANY(flags, BE_DATA, 1);
    }

    /* Get control bits for tagged addresses.  */
    tcr = regime_tcr(env, mmu_idx);
    tbid = aa64_va_parameter_tbi(tcr, mmu_idx);
    tbii = tbid & ~aa64_va_parameter_tbid(tcr, mmu_idx);
    mtx = cpu_isar_feature(aa64_mte_mtx, env_archcpu(env)) ?
          aa64_va_parameter_mtx(tcr, mmu_idx) :
          0;

    DP_TBFLAG_A64(flags, TBII, tbii);
    DP_TBFLAG_A64(flags, TBID, tbid);

    /* E2H is used by both VHE and NV2. */
    hcr = arm_hcr_el2_eff(env);
    if (hcr & HCR_E2H) {
        DP_TBFLAG_A64(flags, E2H, 1);
    }

    if (cpu_isar_feature(aa64_sve, env_archcpu(env))) {
        int sve_el = sve_exception_el(env, el);

        /*
         * If either FP or SVE are disabled, translator does not need len.
         * If SVE EL > FP EL, FP exception has precedence, and translator
         * does not need SVE EL.  Save potential re-translations by forcing
         * the unneeded data to zero.
         */
        if (fp_el != 0) {
            if (sve_el > fp_el) {
                sve_el = 0;
            }
        } else if (sve_el == 0) {
            DP_TBFLAG_A64(flags, VL, sve_vqm1_for_el(env, el));
        }
        DP_TBFLAG_A64(flags, SVEEXC_EL, sve_el);
    }
    if (cpu_isar_feature(aa64_sme, env_archcpu(env))) {
        int sme_el = sme_exception_el(env, el);
        bool sm = FIELD_EX64(env->svcr, SVCR, SM);

        DP_TBFLAG_A64(flags, SMEEXC_EL, sme_el);
        if (sme_el == 0) {
            /* Similarly, do not compute SVL if SME is disabled. */
            int svl = sve_vqm1_for_el_sm(env, el, true);
            DP_TBFLAG_A64(flags, SVL, svl);
            if (sm) {
                /* If SVE is disabled, we will not have set VL above. */
                DP_TBFLAG_A64(flags, VL, svl);
            }
        }
        if (sm) {
            DP_TBFLAG_A64(flags, PSTATE_SM, 1);
            DP_TBFLAG_A64(flags, SME_TRAP_NONSTREAMING, !sme_fa64(env, el));
        }

        if (FIELD_EX64(env->svcr, SVCR, ZA)) {
            DP_TBFLAG_A64(flags, PSTATE_ZA, 1);
            if (cpu_isar_feature(aa64_sme2, env_archcpu(env))) {
                int zt0_el = zt0_exception_el(env, el);
                DP_TBFLAG_A64(flags, ZT0EXC_EL, zt0_el);
            }
        }
    }

    if (cpu_isar_feature(aa64_pauth, env_archcpu(env))) {
        /*
         * In order to save space in flags, we record only whether
         * pauth is "inactive", meaning all insns are implemented as
         * a nop, or "active" when some action must be performed.
         * The decision of which action to take is left to a helper.
         */
        if (sctlr & (SCTLR_EnIA | SCTLR_EnIB | SCTLR_EnDA | SCTLR_EnDB)) {
            DP_TBFLAG_A64(flags, PAUTH_ACTIVE, 1);
        }
    }

    if (cpu_isar_feature(aa64_bti, env_archcpu(env))) {
        /* Note that SCTLR_EL[23].BT == SCTLR_BT1.  */
        if (sctlr & (el == 0 ? SCTLR_BT0 : SCTLR_BT1)) {
            DP_TBFLAG_A64(flags, BT, 1);
        }
    }

    if (cpu_isar_feature(aa64_lse2, env_archcpu(env))) {
        if (sctlr & SCTLR_nAA) {
            DP_TBFLAG_A64(flags, NAA, 1);
        }
    }

    /* Compute the condition for using AccType_UNPRIV for LDTR et al. */
    if (!(env->pstate & PSTATE_UAO)) {
        switch (mmu_idx) {
        case ARMMMUIdx_E10_1:
        case ARMMMUIdx_E10_1_PAN:
            /* FEAT_NV: NV,NV1 == 1,1 means we don't do UNPRIV accesses */
            if ((hcr & (HCR_NV | HCR_NV1)) != (HCR_NV | HCR_NV1)) {
                DP_TBFLAG_A64(flags, UNPRIV, 1);
            }
            break;
        case ARMMMUIdx_E20_2:
        case ARMMMUIdx_E20_2_PAN:
            /*
             * Note that EL20_2 is gated by HCR_EL2.E2H == 1, but EL20_0 is
             * gated by HCR_EL2.<E2H,TGE> == '11', and so is LDTR.
             */
            if (env->cp15.hcr_el2 & HCR_TGE) {
                DP_TBFLAG_A64(flags, UNPRIV, 1);
            }
            break;
        default:
            break;
        }
    }

    if (EX_TBFLAG_ANY(flags, FGT_ACTIVE) &&
        FIELD_EX64(env->cp15.fgt_exec[FGTREG_HFGITR], HFGITR_EL2, ERET)) {
        DP_TBFLAG_A64(flags, TRAP_ERET, 1);
    }

    /*
     * ERET can also be trapped for FEAT_NV. arm_hcr_el2_eff() takes care
     * of "is EL2 enabled" and the NV bit can only be set if FEAT_NV is present.
     */
    if (el == 1 && (hcr & HCR_NV)) {
        DP_TBFLAG_A64(flags, TRAP_ERET, 1);
        DP_TBFLAG_A64(flags, NV, 1);
        if (hcr & HCR_NV1) {
            DP_TBFLAG_A64(flags, NV1, 1);
        }
        if (hcr & HCR_NV2) {
            DP_TBFLAG_A64(flags, NV2, 1);
            if (env->cp15.sctlr_el[2] & SCTLR_EE) {
                DP_TBFLAG_A64(flags, NV2_MEM_BE, 1);
            }
        }
    }

    if (cpu_isar_feature(aa64_mte, env_archcpu(env))) {
        /*
         * Set MTE_ACTIVE if any access may be Checked, and leave clear
         * if all accesses must be Unchecked:
         * 1) If TBI and MTX are both unset, accesses are Unchecked.
         * 2) If Tag Check Override, then all accesses are Unchecked,
         * 3) If Tag Check Fail == 0, then Checked access have no effect,
         * 4) If no Allocation Tag Access, then all accesses are Unchecked.
         */
        if (allocation_tag_access_enabled(env, el, sctlr)) {
            DP_TBFLAG_A64(flags, ATA, 1);
            if ((tbid || mtx)
                && !(env->pstate & PSTATE_TCO)
                && (sctlr & (el == 0 ? SCTLR_TCF0 : SCTLR_TCF))) {
                DP_TBFLAG_A64(flags, MTE_ACTIVE, 1);
                if (!EX_TBFLAG_A64(flags, UNPRIV)) {
                    /*
                     * In non-unpriv contexts (eg EL0), unpriv load/stores
                     * act like normal ones; duplicate the MTE info to
                     * avoid translate-a64.c having to check UNPRIV to see
                     * whether it is OK to index into MTE_ACTIVE[].
                     */
                    DP_TBFLAG_A64(flags, MTE0_ACTIVE, 1);
                }
                /*
                 * Repeat for MTE_STORE_ONLY
                 */
                if ((el == 0 ? SCTLR_TCSO0 : SCTLR_TCSO) & sctlr) {
                    DP_TBFLAG_A64(flags, MTE_STORE_ONLY, 1);
                    if (!EX_TBFLAG_A64(flags, UNPRIV)) {
                        DP_TBFLAG_A64(flags, MTE0_STORE_ONLY, 1);
                    }
                }
            }
        }
        /* And again for unprivileged accesses, if required.  */
        if (EX_TBFLAG_A64(flags, UNPRIV)
            && (tbid || mtx)
            && !(env->pstate & PSTATE_TCO)
            && (sctlr & SCTLR_TCF0)
            && allocation_tag_access_enabled(env, 0, sctlr)) {
            DP_TBFLAG_A64(flags, MTE0_ACTIVE, 1);
            if (SCTLR_TCSO0 & sctlr) {
                DP_TBFLAG_A64(flags, MTE0_STORE_ONLY, 1);
            }
        }
        /*
         * For unpriv tag-setting accesses we also need ATA0. Again, in
         * contexts where unpriv and normal insns are the same we
         * duplicate the ATA bit to save effort for translate-a64.c.
         */
        if (EX_TBFLAG_A64(flags, UNPRIV)) {
            if (allocation_tag_access_enabled(env, 0, sctlr)) {
                DP_TBFLAG_A64(flags, ATA0, 1);
            }
        } else {
            DP_TBFLAG_A64(flags, ATA0, EX_TBFLAG_A64(flags, ATA));
        }
        /* Cache TCMA as well as TBI. */
        DP_TBFLAG_A64(flags, TCMA, aa64_va_parameter_tcma(tcr, mmu_idx));
        /* Cache MTX. */
        DP_TBFLAG_A64(flags, MTX, mtx);
    }

    if (cpu_isar_feature(aa64_gcs, env_archcpu(env))) {
        /* C.f. GCSEnabled */
        if (env->cp15.gcscr_el[el] & GCSCR_PCRSEL) {
            switch (el) {
            default:
                if (!el_is_in_host(env, el)
                    && !(arm_hcrx_el2_eff(env) & HCRX_GCSEN)) {
                    break;
                }
                /* fall through */
            case 2:
                if (arm_feature(env, ARM_FEATURE_EL3)
                    && !(env->cp15.scr_el3 & SCR_GCSEN)) {
                    break;
                }
                /* fall through */
            case 3:
                DP_TBFLAG_A64(flags, GCS_EN, 1);
                break;
            }
        }

        /* C.f. GCSReturnValueCheckEnabled */
        if (env->cp15.gcscr_el[el] & GCSCR_RVCHKEN) {
            DP_TBFLAG_A64(flags, GCS_RVCEN, 1);
        }

        /* C.f. CheckGCSSTREnabled */
        if (!(env->cp15.gcscr_el[el] & GCSCR_STREN)) {
            DP_TBFLAG_A64(flags, GCSSTR_EL, el ? el : 1);
        } else if (el == 1
                   && EX_TBFLAG_ANY(flags, FGT_ACTIVE)
                   && !FIELD_EX64(env->cp15.fgt_exec[FGTREG_HFGITR],
                                  HFGITR_EL2, NGCSSTR_EL1)) {
            DP_TBFLAG_A64(flags, GCSSTR_EL, 2);
        }
    }

    if (env->vfp.fpcr & FPCR_AH) {
        DP_TBFLAG_A64(flags, AH, 1);
    }
    if (env->vfp.fpcr & FPCR_NEP) {
        /*
         * In streaming-SVE without FA64, NEP behaves as if zero;
         * compare pseudocode IsMerging()
         */
        if (!(EX_TBFLAG_A64(flags, PSTATE_SM) && !sme_fa64(env, el))) {
            DP_TBFLAG_A64(flags, NEP, 1);
        }
    }

    if (cpu_isar_feature(aa64_fpmr, env_archcpu(env))) {
        DP_TBFLAG_A64(flags, FPMR_EL, fpmr_exception_el(env, el));
    }
    return flags;
}

static CPUARMTBFlags rebuild_hflags_internal(const CPUARMState *env)
{
    int el = arm_current_el(env);
    int fp_el = fp_exception_el(env, el);
    ARMMMUIdx mmu_idx = arm_mmu_idx_el(env, el);

    if (is_a64(env)) {
        return rebuild_hflags_a64(env, el, fp_el, mmu_idx);
    } else if (arm_feature(env, ARM_FEATURE_M)) {
        return rebuild_hflags_m32(env, fp_el, mmu_idx);
    } else {
        return rebuild_hflags_a32(env, fp_el, mmu_idx);
    }
}

void arm_rebuild_hflags(CPUARMState *env)
{
    env->hflags = rebuild_hflags_internal(env);
}

/*
 * If we have triggered a EL state change we can't rely on the
 * translator having passed it to us, we need to recompute.
 */
void HELPER(rebuild_hflags_m32_newel)(CPUARMState *env)
{
    int el = arm_current_el(env);
    int fp_el = fp_exception_el(env, el);
    ARMMMUIdx mmu_idx = arm_mmu_idx_el(env, el);

    env->hflags = rebuild_hflags_m32(env, fp_el, mmu_idx);
}

void HELPER(rebuild_hflags_m32)(CPUARMState *env, int el)
{
    int fp_el = fp_exception_el(env, el);
    ARMMMUIdx mmu_idx = arm_mmu_idx_el(env, el);

    env->hflags = rebuild_hflags_m32(env, fp_el, mmu_idx);
}

/*
 * If we have triggered a EL state change we can't rely on the
 * translator having passed it to us, we need to recompute.
 */
void HELPER(rebuild_hflags_a32_newel)(CPUARMState *env)
{
    int el = arm_current_el(env);
    int fp_el = fp_exception_el(env, el);
    ARMMMUIdx mmu_idx = arm_mmu_idx_el(env, el);
    env->hflags = rebuild_hflags_a32(env, fp_el, mmu_idx);
}

void HELPER(rebuild_hflags_a32)(CPUARMState *env, int el)
{
    int fp_el = fp_exception_el(env, el);
    ARMMMUIdx mmu_idx = arm_mmu_idx_el(env, el);

    env->hflags = rebuild_hflags_a32(env, fp_el, mmu_idx);
}

void HELPER(rebuild_hflags_a64)(CPUARMState *env, int el)
{
    int fp_el = fp_exception_el(env, el);
    ARMMMUIdx mmu_idx = arm_mmu_idx_el(env, el);

    env->hflags = rebuild_hflags_a64(env, el, fp_el, mmu_idx);
}

static void assert_hflags_rebuild_correctly(const CPUARMState *env)
{
#ifdef CONFIG_DEBUG_TCG
    CPUARMTBFlags c = env->hflags;
    CPUARMTBFlags r = rebuild_hflags_internal(env);

    if (unlikely(c.flags != r.flags || c.flags2 != r.flags2)) {
        fprintf(stderr, "TCG hflags mismatch "
                        "(current:(0x%016" PRIx64 ",0x%016" PRIx64 ")"
                        " rebuilt:(0x%016" PRIx64 ",0x%016" PRIx64 ")\n",
                c.flags, c.flags2, r.flags, r.flags2);
        abort();
    }
#endif
}

static bool mve_no_pred(const CPUARMState *env)
{
    /*
     * Return true if there is definitely no predication of MVE
     * instructions by VPR or LTPSIZE. (Returning false even if there
     * isn't any predication is OK; generated code will just be
     * a little worse.)
     * If the CPU does not implement MVE then this TB flag is always 0.
     *
     * NOTE: if you change this logic, the "recalculate s->mve_no_pred"
     * logic in gen_update_fp_context() needs to be updated to match.
     *
     * We do not include the effect of the ECI bits here -- they are
     * tracked in other TB flags. This simplifies the logic for
     * "when did we emit code that changes the MVE_NO_PRED TB flag
     * and thus need to end the TB?".
     */
    if (cpu_isar_feature(aa32_mve, env_archcpu(env))) {
        return false;
    }
    if (env->v7m.vpr) {
        return false;
    }
    if (env->v7m.ltpsize < 4) {
        return false;
    }
    return true;
}

TCGTBCPUState arm_get_tb_cpu_state(CPUState *cs)
{
    CPUARMState *env = cpu_env(cs);
    CPUARMTBFlags flags;
    vaddr pc;

    assert_hflags_rebuild_correctly(env);
    flags = env->hflags;

    if (EX_TBFLAG_ANY(flags, AARCH64_STATE)) {
        pc = env->pc;
        if (cpu_isar_feature(aa64_bti, env_archcpu(env))) {
            DP_TBFLAG_A64(flags, BTYPE, env->btype);
        }
    } else {
        pc = env->regs[15];

        if (arm_feature(env, ARM_FEATURE_M)) {
            if (arm_feature(env, ARM_FEATURE_M_SECURITY) &&
                FIELD_EX32(env->v7m.fpccr[M_REG_S], V7M_FPCCR, S)
                != env->v7m.secure) {
                DP_TBFLAG_M32(flags, FPCCR_S_WRONG, 1);
            }

            if ((env->v7m.fpccr[env->v7m.secure] & R_V7M_FPCCR_ASPEN_MASK) &&
                (!(env->v7m.control[M_REG_S] & R_V7M_CONTROL_FPCA_MASK) ||
                 (env->v7m.secure &&
                  !(env->v7m.control[M_REG_S] & R_V7M_CONTROL_SFPA_MASK)))) {
                /*
                 * ASPEN is set, but FPCA/SFPA indicate that there is no
                 * active FP context; we must create a new FP context before
                 * executing any FP insn.
                 */
                DP_TBFLAG_M32(flags, NEW_FP_CTXT_NEEDED, 1);
            }

            bool is_secure = env->v7m.fpccr[M_REG_S] & R_V7M_FPCCR_S_MASK;
            if (env->v7m.fpccr[is_secure] & R_V7M_FPCCR_LSPACT_MASK) {
                DP_TBFLAG_M32(flags, LSPACT, 1);
            }

            if (mve_no_pred(env)) {
                DP_TBFLAG_M32(flags, MVE_NO_PRED, 1);
            }
        } else {
            /* Note that VECLEN+VECSTRIDE are RES0 for M-profile. */
            DP_TBFLAG_A32(flags, VECLEN, env->vfp.vec_len);
            DP_TBFLAG_A32(flags, VECSTRIDE, env->vfp.vec_stride);
            if (env->vfp.xregs[ARM_VFP_FPEXC] & (1 << 30)) {
                DP_TBFLAG_A32(flags, VFPEN, 1);
            }
        }

        DP_TBFLAG_AM32(flags, THUMB, env->thumb);
        DP_TBFLAG_AM32(flags, CONDEXEC, env->condexec_bits);
    }

    /*
     * The SS_ACTIVE and PSTATE_SS bits correspond to the state machine
     * states defined in the ARM ARM for software singlestep:
     *  SS_ACTIVE   PSTATE.SS   State
     *     0            x       Inactive (the TB flag for SS is always 0)
     *     1            0       Active-pending
     *     1            1       Active-not-pending
     * SS_ACTIVE is set in hflags; PSTATE__SS is computed every TB.
     */
    if (EX_TBFLAG_ANY(flags, SS_ACTIVE) && (env->pstate & PSTATE_SS)) {
        DP_TBFLAG_ANY(flags, PSTATE__SS, 1);
    }

    return (TCGTBCPUState){
        .pc = pc,
        .flags = flags.flags,
        .cs_base = flags.flags2,
    };
}

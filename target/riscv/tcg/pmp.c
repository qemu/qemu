/*
 * QEMU RISC-V PMP (Physical Memory Protection)
 *
 * Author: Daire McNamara, daire.mcnamara@emdalo.com
 *         Ivan Griffin, ivan.griffin@emdalo.com
 *
 * This provides a RISC-V Physical Memory Protection implementation
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2 or later, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "cpu.h"
#include "target/riscv/tcg/csr.h"
#include "trace.h"
#include "exec/cputlb.h"
#include "exec/page-protection.h"
#include "exec/target_page.h"

static bool pmp_write_cfg(CPURISCVState *env, uint32_t addr_index,
                          uint8_t val);
static uint8_t pmp_read_cfg(CPURISCVState *env, uint32_t addr_index);

/*
 * Convert the PMP permissions to match the truth table in the Smepmp spec.
 */
static inline uint8_t pmp_get_smepmp_operation(uint8_t cfg)
{
    return ((cfg & PMP_LOCK) >> 4) | ((cfg & PMP_READ) << 2) |
           (cfg & PMP_WRITE) | ((cfg & PMP_EXEC) >> 2);
}

/*
 * Accessor method to extract address matching type 'a field' from cfg reg
 */
static inline uint8_t pmp_get_a_field(uint8_t cfg)
{
    uint8_t a = cfg >> 3;
    return a & 0x3;
}

/*
 * Check whether a PMP is locked or not.
 */
static inline int pmp_is_locked(CPURISCVState *env, uint32_t pmp_index)
{
    if (env->pmp_state.pmp[pmp_index].cfg_reg & PMP_LOCK) {
        return 1;
    }

    return 0;
}

/*
 * Check whether a PMP is locked for writing or not.
 * (i.e. has LOCK flag and mseccfg.RLB is unset)
 */
static int pmp_is_readonly(CPURISCVState *env, uint32_t pmp_index)
{
    return pmp_is_locked(env, pmp_index) && !MSECCFG_RLB_ISSET(env);
}

/*
 * Check whether `val` is an invalid Smepmp config value
 */
static int pmp_is_invalid_smepmp_cfg(CPURISCVState *env, uint8_t val)
{
    bool r_w_bits_reserved = !riscv_cpu_cfg(env)->ext_smepmp
                             || !MSECCFG_MML_ISSET(env);

    if (r_w_bits_reserved
        && (val & (PMP_WRITE | PMP_READ)) == 0b10) {
        return 1;
    }

    /* No check if mseccfg.MML is not set or if mseccfg.RLB is set */
    if (!MSECCFG_MML_ISSET(env) || MSECCFG_RLB_ISSET(env)) {
        return 0;
    }

    /*
     * Adding a rule with executable privileges that either is M-mode-only
     * or a locked Shared-Region is not possible
     */
    switch (pmp_get_smepmp_operation(val)) {
    case 0:
    case 1:
    case 2:
    case 3:
    case 4:
    case 5:
    case 6:
    case 7:
    case 8:
    case 12:
    case 14:
    case 15:
        return 0;
    case 9:
    case 10:
    case 11:
    case 13:
        return 1;
    default:
        g_assert_not_reached();
    }
}
/*
 * Calculate PMP granularity value 'g'
 *
 * The granularity value 'g' is defined as log2(granularity) - 2, where
 * granularity is the minimum alignment requirement for PMP regions in bytes.
 */
static inline int pmp_get_granularity_g(CPURISCVState *env)
{
    return __builtin_ctz(riscv_cpu_cfg(env)->pmp_granularity >> 2);
}


/*
 * Count the number of active rules.
 */
uint32_t pmp_get_num_rules(CPURISCVState *env)
{
     return env->pmp_state.num_rules;
}

/*
 * Accessor to get the cfg reg for a specific PMP/HART
 */
static inline uint8_t pmp_read_cfg(CPURISCVState *env, uint32_t pmp_index)
{
    uint8_t pmp_regions = riscv_cpu_cfg(env)->pmp_regions;

    if (pmp_index < pmp_regions) {
        return env->pmp_state.pmp[pmp_index].cfg_reg;
    }

    return 0;
}


/*
 * Accessor to set the cfg reg for a specific PMP/HART
 * Bounds checks and relevant lock bit.
 */
static bool pmp_write_cfg(CPURISCVState *env, uint32_t pmp_index, uint8_t val)
{
    uint8_t pmp_regions = riscv_cpu_cfg(env)->pmp_regions;

    if (pmp_index < pmp_regions) {
        if (env->pmp_state.pmp[pmp_index].cfg_reg == val) {
            /* no change */
            return false;
        }

        if (pmp_is_readonly(env, pmp_index)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "ignoring pmpcfg write - read only\n");
        } else if (pmp_is_invalid_smepmp_cfg(env, val)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "ignoring pmpcfg write - invalid\n");
        } else {
            uint8_t a_field = pmp_get_a_field(val);

            if (!riscv_cpu_cfg(env)->ext_smpmpmt) {
                /* If smpmpmt not supported, clear the MTMATCH bit */
                val &= ~PMP_MTMATCH;
            } else if ((val & PMP_MTMATCH) == PMP_MTMATCH) {
                /*
                 * If trying to set reserved value (0x3) for MT field,
                 * preserve the original MT field from current config.
                 */
                val = (val & ~PMP_MTMATCH) |
                    (env->pmp_state.pmp[pmp_index].cfg_reg & PMP_MTMATCH);
            }
            /*
             * When granularity g >= 1 (i.e., granularity > 4 bytes),
             * the NA4 (Naturally Aligned 4-byte) mode is not selectable.
             * In this case, an NA4 setting is reinterpreted as a NAPOT mode.
             */
            if ((riscv_cpu_cfg(env)->pmp_granularity >
                MIN_RISCV_PMP_GRANULARITY) && (a_field == PMP_AMATCH_NA4)) {
                    val |= PMP_AMATCH;
            }
            env->pmp_state.pmp[pmp_index].cfg_reg = val;
            pmp_update_rule_addr(env, pmp_index);
            return true;
        }
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ignoring pmpcfg write - out of bounds\n");
    }

    return false;
}

void pmp_unlock_entries(CPURISCVState *env)
{
    uint32_t pmp_num = riscv_cpu_cfg(env)->pmp_regions;
    int i;

    for (i = 0; i < pmp_num; i++) {
        env->pmp_state.pmp[i].cfg_reg &= ~(PMP_LOCK | PMP_AMATCH);
    }

    /*
     * addr[] and num_rules are derived from the pmpaddr and pmpcfg write
     * paths and are not recomputed at reset. Clear them here so they
     * cannot disagree with the architectural fields cleared above.
     */
    memset(env->pmp_state.addr, 0, sizeof(env->pmp_state.addr));
    env->pmp_state.num_rules = 0;
}

static void pmp_decode_napot(hwaddr a, hwaddr *sa, hwaddr *ea)
{
    /*
     * aaaa...aaa0   8-byte NAPOT range
     * aaaa...aa01   16-byte NAPOT range
     * aaaa...a011   32-byte NAPOT range
     * ...
     * aa01...1111   2^XLEN-byte NAPOT range
     * a011...1111   2^(XLEN+1)-byte NAPOT range
     * 0111...1111   2^(XLEN+2)-byte NAPOT range
     * 1111...1111   Reserved
     */
    a = (a << 2) | 0x3;
    *sa = a & (a + 1);
    *ea = a | (a + 1);
}

void pmp_update_rule_addr(CPURISCVState *env, uint32_t pmp_index)
{
    uint8_t this_cfg = env->pmp_state.pmp[pmp_index].cfg_reg;
    hwaddr this_addr = env->pmp_state.pmp[pmp_index].addr_reg;
    hwaddr prev_addr = 0u;
    hwaddr sa = 0u;
    hwaddr ea = 0u;
    int g = pmp_get_granularity_g(env);

    if (pmp_index >= 1u) {
        prev_addr = env->pmp_state.pmp[pmp_index - 1].addr_reg;
    }

    switch (pmp_get_a_field(this_cfg)) {
    case PMP_AMATCH_OFF:
        sa = 0u;
        ea = -1;
        break;

    case PMP_AMATCH_TOR:
        /* Bits pmpaddr[G-1:0] do not affect the TOR address-matching logic. */
        if (g >= 1) {
            uint64_t granule = 1ULL << g;
            prev_addr = ROUND_DOWN(prev_addr, granule);
            this_addr = ROUND_DOWN(this_addr, granule);
        }
        if (prev_addr >= this_addr) {
            sa = ea = 0u;
            break;
        }
        sa = prev_addr << 2; /* shift up from [xx:0] to [xx+2:2] */
        ea = (this_addr << 2) - 1u;
        break;

    case PMP_AMATCH_NA4:
        sa = this_addr << 2; /* shift up from [xx:0] to [xx+2:2] */
        ea = (sa + 4u) - 1u;
        break;

    case PMP_AMATCH_NAPOT:
        /* Bits [g-2:0] need to be all one to align pmp granularity */
        if (g >= 2) {
            this_addr = deposit64(this_addr, 0, g - 1, -1ULL);
        }

        pmp_decode_napot(this_addr, &sa, &ea);
        break;

    default:
        sa = 0u;
        ea = 0u;
        break;
    }

    env->pmp_state.addr[pmp_index].sa = sa;
    env->pmp_state.addr[pmp_index].ea = ea;
}

void pmp_update_rule_nums(CPURISCVState *env)
{
    int i;
    uint8_t pmp_regions = riscv_cpu_cfg(env)->pmp_regions;

    env->pmp_state.num_rules = 0;
    for (i = 0; i < pmp_regions; i++) {
        const uint8_t a_field =
            pmp_get_a_field(env->pmp_state.pmp[i].cfg_reg);
        if (PMP_AMATCH_OFF != a_field) {
            env->pmp_state.num_rules++;
        }
    }
}

static int pmp_is_in_range(CPURISCVState *env, int pmp_index, hwaddr addr)
{
    int result = 0;

    if ((addr >= env->pmp_state.addr[pmp_index].sa) &&
        (addr <= env->pmp_state.addr[pmp_index].ea)) {
        result = 1;
    } else {
        result = 0;
    }

    return result;
}

/*
 * Check if the address has required RWX privs when no PMP entry is matched.
 */
static bool pmp_hart_has_privs_default(CPURISCVState *env, pmp_priv_t privs,
                                       pmp_priv_t *allowed_privs,
                                       privilege_mode_t mode)
{
    bool ret;

    if (MSECCFG_MMWP_ISSET(env)) {
        /*
         * The Machine Mode Whitelist Policy (mseccfg.MMWP) is set
         * so we default to deny all, even for M-mode.
         */
        *allowed_privs = 0;
        return false;
    } else if (MSECCFG_MML_ISSET(env)) {
        /*
         * The Machine Mode Lockdown (mseccfg.MML) bit is set
         * so we can only execute code in M-mode with an applicable
         * rule. Other modes are disabled.
         */
        if (mode == PRV_M && !(privs & PMP_EXEC)) {
            ret = true;
            *allowed_privs = PMP_READ | PMP_WRITE;
        } else {
            ret = false;
            *allowed_privs = 0;
        }

        return ret;
    }

    if (!riscv_cpu_cfg(env)->pmp || (mode == PRV_M)) {
        /*
         * Privileged spec v1.10 states if HW doesn't implement any PMP entry
         * or no PMP entry matches an M-Mode access, the access succeeds.
         */
        ret = true;
        *allowed_privs = PMP_READ | PMP_WRITE | PMP_EXEC;
    } else {
        /*
         * Other modes are not allowed to succeed if they don't * match a rule,
         * but there are rules. We've checked for no rule earlier in this
         * function.
         */
        ret = false;
        *allowed_privs = 0;
    }

    return ret;
}


/*
 * Public Interface
 */

/*
 * Check if the address has required RWX privs to complete desired operation
 * Return true if a pmp rule match or default match
 * Return false if no match
 *
 * Note: The MT (Memory Type) field from Smpmpmt extension is stored in
 * pmpcfg but is not acted upon during access checks. Cache attributes
 * have no functional impact in QEMU emulation.
 */
bool pmp_hart_has_privs(CPURISCVState *env, hwaddr addr,
                        int size, pmp_priv_t privs,
                        pmp_priv_t *allowed_privs,
                        privilege_mode_t mode)
{
    int i = 0;
    int pmp_size = 0;
    hwaddr s = 0;
    hwaddr e = 0;
    uint8_t pmp_regions = riscv_cpu_cfg(env)->pmp_regions;

    /* Short cut if no rules */
    if (0 == pmp_get_num_rules(env)) {
        return pmp_hart_has_privs_default(env, privs, allowed_privs, mode);
    }

    if (size == 0) {
        if (riscv_cpu_cfg(env)->mmu) {
            /*
             * If size is unknown (0), assume that all bytes
             * from addr to the end of the page will be accessed.
             */
            pmp_size = -(addr | TARGET_PAGE_MASK);
        } else {
            pmp_size = 2 << riscv_cpu_mxl(env);
        }
    } else {
        pmp_size = size;
    }

    /*
     * 1.10 draft priv spec states there is an implicit order
     * from low to high
     */
    for (i = 0; i < pmp_regions; i++) {
        s = pmp_is_in_range(env, i, addr);
        e = pmp_is_in_range(env, i, addr + pmp_size - 1);

        /* partially inside */
        if ((s + e) == 1) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "pmp violation - access is partially inside\n");
            *allowed_privs = 0;
            return false;
        }

        /* fully inside */
        const uint8_t a_field =
            pmp_get_a_field(env->pmp_state.pmp[i].cfg_reg);

        if (((s + e) == 2) && (PMP_AMATCH_OFF != a_field)) {
            /*
             * If the PMP entry is not off and the address is in range,
             * do the priv check
             */
            if (!MSECCFG_MML_ISSET(env)) {
                /*
                 * If mseccfg.MML Bit is not set, do pmp priv check
                 * This will always apply to regular PMP.
                 */
                *allowed_privs = PMP_READ | PMP_WRITE | PMP_EXEC;
                if ((mode != PRV_M) || pmp_is_locked(env, i)) {
                    *allowed_privs &= env->pmp_state.pmp[i].cfg_reg;
                }
            } else {
                /*
                 * If mseccfg.MML Bit set, do the enhanced pmp priv check
                 */
                const uint8_t smepmp_operation =
                    pmp_get_smepmp_operation(env->pmp_state.pmp[i].cfg_reg);

                if (mode == PRV_M) {
                    switch (smepmp_operation) {
                    case 0:
                    case 1:
                    case 4:
                    case 5:
                    case 6:
                    case 7:
                    case 8:
                        *allowed_privs = 0;
                        break;
                    case 2:
                    case 3:
                    case 14:
                        *allowed_privs = PMP_READ | PMP_WRITE;
                        break;
                    case 9:
                    case 10:
                        *allowed_privs = PMP_EXEC;
                        break;
                    case 11:
                    case 13:
                        *allowed_privs = PMP_READ | PMP_EXEC;
                        break;
                    case 12:
                    case 15:
                        *allowed_privs = PMP_READ;
                        break;
                    default:
                        g_assert_not_reached();
                    }
                } else {
                    switch (smepmp_operation) {
                    case 0:
                    case 8:
                    case 9:
                    case 12:
                    case 13:
                    case 14:
                        *allowed_privs = 0;
                        break;
                    case 1:
                    case 10:
                    case 11:
                        *allowed_privs = PMP_EXEC;
                        break;
                    case 2:
                    case 4:
                    case 15:
                        *allowed_privs = PMP_READ;
                        break;
                    case 3:
                    case 6:
                        *allowed_privs = PMP_READ | PMP_WRITE;
                        break;
                    case 5:
                        *allowed_privs = PMP_READ | PMP_EXEC;
                        break;
                    case 7:
                        *allowed_privs = PMP_READ | PMP_WRITE | PMP_EXEC;
                        break;
                    default:
                        g_assert_not_reached();
                    }
                }
            }

            /*
             * If matching address range was found, the protection bits
             * defined with PMP must be used. We shouldn't fallback on
             * finding default privileges.
             */
            return (privs & *allowed_privs) == privs;
        }
    }

    /* No rule matched */
    return pmp_hart_has_privs_default(env, privs, allowed_privs, mode);
}

/*
 * Handle a write to a pmpcfg CSR
 */
void pmpcfg_csr_write(CPURISCVState *env, uint32_t reg_index,
                      target_ulong val)
{
    int i;
    uint8_t cfg_val;
    int pmpcfg_nums = 2 << riscv_cpu_mxl(env);
    bool modified = false;

    trace_pmpcfg_csr_write(env->mhartid, reg_index, val);

    for (i = 0; i < pmpcfg_nums; i++) {
        cfg_val = (val >> 8 * i)  & 0xff;
        modified |= pmp_write_cfg(env, (reg_index * 4) + i, cfg_val);
    }

    /* If PMP permission of any addr has been changed, flush TLB pages. */
    if (modified) {
        pmp_update_rule_nums(env);
        tlb_flush(env_cpu(env));
    }
}


/*
 * Handle a read from a pmpcfg CSR
 */
target_ulong pmpcfg_csr_read(CPURISCVState *env, uint32_t reg_index)
{
    int i;
    target_ulong cfg_val = 0;
    target_ulong val = 0;
    int pmpcfg_nums = 2 << riscv_cpu_mxl(env);

    for (i = 0; i < pmpcfg_nums; i++) {
        val = pmp_read_cfg(env, (reg_index * 4) + i);
        cfg_val |= (val << (i * 8));
    }
    trace_pmpcfg_csr_read(env->mhartid, reg_index, cfg_val);

    return cfg_val;
}


/*
 * Handle a write to a pmpaddr CSR
 */
void pmpaddr_csr_write(CPURISCVState *env, uint32_t addr_index,
                       target_ulong val)
{
    trace_pmpaddr_csr_write(env->mhartid, addr_index, val);
    bool is_next_cfg_tor = false;
    uint8_t pmp_regions = riscv_cpu_cfg(env)->pmp_regions;

     /*
      * For RV64, bits 54-63 of the address registers
      * PMPAADDR(0-63) is a WARL zero field (priv spec,
      * section "Physical Memory Protection CSRs").
      *
      * Similar to what we're doing in pmpaddr_csr_read() we need to
      * check for TARGET_RISCV64 to avoid compiler warnings with
      * the target_ulong 'val' being a 32 bit variable.
      */
#ifdef TARGET_RISCV64
    if (riscv_cpu_mxl(env) == MXL_RV64) {
        val &= PMPADDR_RV64_RWMASK;
    }
#endif

    if (addr_index < pmp_regions) {
        if (env->pmp_state.pmp[addr_index].addr_reg == val) {
            /* no change */
            return;
        }

        /*
         * In TOR mode, need to check the lock bit of the next pmp
         * (if there is a next).
         */
        if (addr_index + 1 < pmp_regions) {
            uint8_t pmp_cfg = env->pmp_state.pmp[addr_index + 1].cfg_reg;
            is_next_cfg_tor = PMP_AMATCH_TOR == pmp_get_a_field(pmp_cfg);

            if (pmp_is_readonly(env, addr_index + 1) && is_next_cfg_tor) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "ignoring pmpaddr write - pmpcfg+1 read only\n");
                return;
            }
        }

        if (!pmp_is_readonly(env, addr_index)) {
            env->pmp_state.pmp[addr_index].addr_reg = val;
            pmp_update_rule_addr(env, addr_index);
            if (is_next_cfg_tor) {
                pmp_update_rule_addr(env, addr_index + 1);
            }
            tlb_flush(env_cpu(env));
        } else {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "ignoring pmpaddr write - read only\n");
        }
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ignoring pmpaddr write - out of bounds\n");
    }
}


/*
 * Handle a read from a pmpaddr CSR
 * Change A field of pmpcfg affects the read value of pmpaddr
 */
target_ulong pmpaddr_csr_read(CPURISCVState *env, uint32_t addr_index)
{
    target_ulong val = 0;
    uint8_t pmp_regions = riscv_cpu_cfg(env)->pmp_regions;

    if (addr_index < pmp_regions) {
        val = env->pmp_state.pmp[addr_index].addr_reg;
        int g = pmp_get_granularity_g(env);
        switch (pmp_get_a_field(env->pmp_state.pmp[addr_index].cfg_reg)) {
        case PMP_AMATCH_OFF:
            /* fallthrough */
        case PMP_AMATCH_TOR:
            /* Bit [g-1:0] read all zero */
            if (g >= 1 && g < TARGET_LONG_BITS) {
                uint64_t granule = 1ULL << g;
                val = ROUND_DOWN(val, granule);
            }
            break;
        case PMP_AMATCH_NAPOT:
            /* Bit [g-2:0] read all one */
            if (g >= 2 && g < TARGET_LONG_BITS) {
                val = deposit64(val, 0, g - 1, -1ULL);
            }
            break;
        default:
            break;
        }

        /*
         * For RV64, bits 54-63 of the address registers
         * PMPAADDR(0-63) is a WARL zero field (priv spec,
         * section "Physical Memory Protection CSRs").
         *
         * We'll have to add an annoying TARGET_RISCV64 gate
         * here to avoid complaints about masking bits 0-53
         * of a potential 32 bit target_ulong '*var'.
         */
#ifdef TARGET_RISCV64
        if (env->misa_mxl == MXL_RV64) {
            val &= PMPADDR_RV64_RWMASK;
        }
#endif

        trace_pmpaddr_csr_read(env->mhartid, addr_index, val);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ignoring pmpaddr read - out of bounds\n");
    }

    return val;
}

/*
 * Handle a write to a mseccfg CSR
 */
void mseccfg_csr_write(CPURISCVState *env, uint64_t val)
{
    uint64_t sticky_bits_mask = 0;
    uint64_t mask = 0;

    trace_mseccfg_csr_write(env->mhartid, val);

    /* Update PMM field only if the value is valid according to Zjpm v1.0 */
    if (riscv_cpu_cfg(env)->ext_smmpm &&
        riscv_cpu_mxl(env) == MXL_RV64 &&
        get_field(val, MSECCFG_PMM) != PMM_FIELD_RESERVED) {
        mask |= MSECCFG_PMM;
    }

    if (riscv_cpu_cfg(env)->ext_smepmp) {
        bool rlb_writable = true;

        /*
         * RLB cannot be enabled if it's already 0 and
         * if any regions are locked.
         */
        if (!MSECCFG_RLB_ISSET(env)) {
            uint8_t pmp_regions = riscv_cpu_cfg(env)->pmp_regions;

            for (int i = 0; i < pmp_regions; i++) {
                if (pmp_is_locked(env, i)) {
                    rlb_writable = false;
                    break;
                }
            }
        }

        if (rlb_writable) {
            mask |= MSECCFG_RLB;
        }

        sticky_bits_mask |= MSECCFG_MMWP | MSECCFG_MML;
        val |= (env->mseccfg & sticky_bits_mask);

        if ((val ^ env->mseccfg) & sticky_bits_mask) {
            tlb_flush(env_cpu(env));
        }
    }

    if (riscv_cpu_cfg(env)->ext_zicfilp) {
        mask |= MSECCFG_MLPE;
    }

    if (riscv_cpu_cfg(env)->ext_zkr) {
        if (riscv_has_ext(env, RVS)) {
            mask |= MSECCFG_SSEED;
        }

        if (riscv_has_ext(env, RVU)) {
            mask |= MSECCFG_USEED;
        }
    }

    env->mseccfg = (env->mseccfg & ~mask) | (val & (mask | sticky_bits_mask));
}

/*
 * Handle a read from a mseccfg CSR
 */
uint64_t mseccfg_csr_read(CPURISCVState *env)
{
    trace_mseccfg_csr_read(env->mhartid, env->mseccfg);
    return env->mseccfg;
}

/*
 * Calculate the TLB size.
 * It's possible that PMP regions only cover partial of the TLB page, and
 * this may split the page into regions with different permissions.
 * For example if PMP0 is (0x80000008~0x8000000F, R) and PMP1 is (0x80000000
 * ~0x80000FFF, RWX), then region 0x80000008~0x8000000F has R permission, and
 * the other regions in this page have RWX permissions.
 * A write access to 0x80000000 will match PMP1. However we cannot cache the
 * translation result in the TLB since this will make the write access to
 * 0x80000008 bypass the check of PMP0.
 * To avoid this we return a size of 1 (which means no caching) if the PMP
 * region only covers partial of the TLB page.
 */
uint64_t pmp_get_tlb_size(CPURISCVState *env, hwaddr addr)
{
    hwaddr pmp_sa;
    hwaddr pmp_ea;
    hwaddr tlb_sa = addr & ~(TARGET_PAGE_SIZE - 1);
    hwaddr tlb_ea = tlb_sa + TARGET_PAGE_SIZE - 1;
    int i;
    uint8_t pmp_regions = riscv_cpu_cfg(env)->pmp_regions;

    /*
     * If PMP is not supported or there are no PMP rules, the TLB page will not
     * be split into regions with different permissions by PMP so we set the
     * size to TARGET_PAGE_SIZE.
     */
    if (!riscv_cpu_cfg(env)->pmp || !pmp_get_num_rules(env)) {
        return TARGET_PAGE_SIZE;
    }

    for (i = 0; i < pmp_regions; i++) {
        if (pmp_get_a_field(env->pmp_state.pmp[i].cfg_reg) == PMP_AMATCH_OFF) {
            continue;
        }

        pmp_sa = env->pmp_state.addr[i].sa;
        pmp_ea = env->pmp_state.addr[i].ea;

        /*
         * Only the first PMP entry that covers (whole or partial of) the TLB
         * page really matters:
         * If it covers the whole TLB page, set the size to TARGET_PAGE_SIZE,
         * since the following PMP entries have lower priority and will not
         * affect the permissions of the page.
         * If it only covers partial of the TLB page, set the size to 1 since
         * the allowed permissions of the region may be different from other
         * region of the page.
         */
        if (pmp_sa <= tlb_sa && pmp_ea >= tlb_ea) {
            return TARGET_PAGE_SIZE;
        } else if ((pmp_sa >= tlb_sa && pmp_sa <= tlb_ea) ||
                   (pmp_ea >= tlb_sa && pmp_ea <= tlb_ea)) {
            return 1;
        }
    }

    /*
     * If no PMP entry matches the TLB page, the TLB page will also not be
     * split into regions with different permissions by PMP so we set the size
     * to TARGET_PAGE_SIZE.
     */
    return TARGET_PAGE_SIZE;
}

/*
 * Convert PMP privilege to TLB page privilege.
 */
int pmp_priv_to_page_prot(pmp_priv_t pmp_priv)
{
    int prot = 0;

    if (pmp_priv & PMP_READ) {
        prot |= PAGE_READ;
    }
    if (pmp_priv & PMP_WRITE) {
        prot |= PAGE_WRITE;
    }
    if (pmp_priv & PMP_EXEC) {
        prot |= PAGE_EXEC;
    }

    return prot;
}

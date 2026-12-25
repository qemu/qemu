/*
 *  Copyright(c) 2019-2023 Qualcomm Innovation Center, Inc. All Rights Reserved.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/qemu-print.h"
#include "qemu/cutils.h"
#include "cpu.h"
#include "internal.h"
#include "exec/cputlb.h"
#include "exec/translation-block.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "fpu/softfloat-helpers.h"
#include "hw/hexagon/hexagon_tlb.h"
#include "tcg/tcg.h"
#include "exec/gdbstub.h"
#include "accel/tcg/cpu-ops.h"
#include "cpu_helper.h"
#include "hex_mmu.h"

#ifndef CONFIG_USER_ONLY
#include "macros.h"
#include "sys_macros.h"
#include "accel/tcg/cpu-ldst.h"
#include "qemu/main-loop.h"
#include "hex_interrupts.h"
#include "hexswi.h"
#include "exec/cpu-interrupt.h"
#include "exec/page-protection.h"
#include "hw/hexagon/hexagon_hlx.h"
#include "exec/target_page.h"
#include "hw/hexagon/hexagon_globalreg.h"
#include "hw/hexagon/hexagon_hvx_context.h"
#include "hw/hexagon/hexagon_hmx_context.h"
#include "hw/hexagon/hexagon_pmu.h"
#endif

static ObjectClass *hexagon_cpu_class_by_name(const char *cpu_model)
{
    ObjectClass *oc;
    char *typename;
    char **cpuname;

    cpuname = g_strsplit(cpu_model, ",", 1);
    typename = g_strdup_printf(HEXAGON_CPU_TYPE_NAME("%s"), cpuname[0]);
    oc = object_class_by_name(typename);
    g_strfreev(cpuname);
    g_free(typename);

    return oc;
}

static const Property hexagon_cpu_properties[] = {
#ifndef CONFIG_USER_ONLY
    DEFINE_PROP_LINK("tlb", HexagonCPU, tlb, TYPE_HEXAGON_TLB,
                     HexagonTLBState *),
    DEFINE_PROP_UINT32("exec-start-addr", HexagonCPU, boot_addr, 0xffffffff),
    DEFINE_PROP_LINK("l2vic", HexagonCPU, l2vic,
                     TYPE_HEX_L2VIC_INTERFACE, HexL2VicInterface *),
    DEFINE_PROP_LINK("global-regs", HexagonCPU, globalregs,
        TYPE_HEXAGON_GLOBALREG, HexagonGlobalRegState *),
    DEFINE_PROP_UINT32("htid", HexagonCPU, htid, 0),
    DEFINE_PROP_LINK("hlx", HexagonCPU, hlx,
                     TYPE_HEXAGON_HLX, HexagonHLXState *),
    DEFINE_PROP_LINK("pmu", HexagonCPU, pmu, TYPE_HEXAGON_PMU,
                     HexagonPMUState *),
#endif
    DEFINE_PROP_BOOL("lldb-compat", HexagonCPU, cfg.lldb_compat, false),
    DEFINE_PROP_UNSIGNED("lldb-stack-adjust", HexagonCPU, cfg.lldb_stack_adjust,
                         0, qdev_prop_uint32, target_ulong),
    DEFINE_PROP_BOOL("short-circuit", HexagonCPU, cfg.short_circuit, true),
    DEFINE_PROP_BOOL("ieee-fp", HexagonCPU, cfg.ieee_fp_extension, true),
};

const char * const hexagon_regnames[TOTAL_PER_THREAD_REGS] = {
   "r0", "r1",  "r2",  "r3",  "r4",   "r5",  "r6",  "r7",
   "r8", "r9",  "r10", "r11", "r12",  "r13", "r14", "r15",
  "r16", "r17", "r18", "r19", "r20",  "r21", "r22", "r23",
  "r24", "r25", "r26", "r27", "r28",  "r29", "r30", "r31",
  "sa0", "lc0", "sa1", "lc1", "p3_0", "c5",  "m0",  "m1",
  "usr", "pc",  "ugp", "gp",  "cs0",  "cs1", "c14", "c15",
  "c16", "c17", "c18", "c19", "pkt_cnt",  "insn_cnt", "hvx_cnt", "c23",
  "c24", "c25", "c26", "c27", "vframelimit", "vsp", "c30", "c31",
};

#ifndef CONFIG_USER_ONLY
const char * const hexagon_sregnames[] = {
    "sgp0",       "sgp1",       "stid",       "elr",        "badva0",
    "badva1",     "ssr",        "ccr",        "htid",       "badva",
    "imask",      "gevb",       "vwctrl",     "s13",        "s14",
    "s15",        "evb",        "modectl",    "syscfg",     "segment",
    "ipendad",    "vid",        "vid1",       "bestwait",   "s24",
    "schedcfg",   "s26",        "cfgbase",    "diag",       "rev",
    "pcyclelo",   "pcyclehi",   "isdbst",     "isdbcfg0",   "isdbcfg1",
    "livelock",   "brkptpc0",   "brkptcfg0",  "brkptpc1",   "brkptcfg1",
    "isdbmbxin",  "isdbmbxout", "isdben",     "isdbgpr",    "pmucnt4",
    "pmucnt5",    "pmucnt6",    "pmucnt7",    "pmucnt0",    "pmucnt1",
    "pmucnt2",    "pmucnt3",    "pmuevtcfg",  "pmustid0",   "pmuevtcfg1",
    "pmustid1",   "timerlo",    "timerhi",    "pmucfg",     "s59",
    "s60",        "s61",        "s62",        "s63",        "commit1t",
    "commit2t",   "commit3t",   "commit4t",   "commit5t",   "commit6t",
    "pcycle1t",   "pcycle2t",   "pcycle3t",   "pcycle4t",   "pcycle5t",
    "pcycle6t",   "stfinst",    "isdbcmd",    "isdbver",    "brkptinfo",
    "s80",        "commit7t",   "commit8t",   "pcycle7t",   "pcycle8t",
    "commit9t",   "commit10t",  "commit11t",  "commit12t",  "commit13t",
    "commit14t",  "commit15t",  "commit16t",  "pcycle9t",   "pcycle10t",
    "pcycle11t",  "pcycle12t",  "pcycle13t",  "pcycle14t",  "pcycle15t",
    "pcycle16t",  "ipend",      "iad",        "isdbst1",    "isdbst2",
    "brkptinfo1", "s106",       "s107",       "s108",       "s109",
    "s110",       "pmuevtcfg2", "s112",       "s113",       "s114",
    "s115",       "pmucnt8",    "pmucnt9",    "pmucnt10",   "pmucnt11",
    "pmustid2",
};

G_STATIC_ASSERT(NUM_SREGS == ARRAY_SIZE(hexagon_sregnames));

const char * const hexagon_gregnames[] = {
    "gelr",       "gsr",       "gosp",      "gbadva",    "gcommit1t",
    "gcommit2t",  "gcommit3t", "gcommit4t", "gcommit5t", "gcommit6t",
    "gpcycle1t",  "gpcycle2t", "gpcycle3t", "gpcycle4t", "gpcycle5t",
    "gpcycle6t",  "gpmucnt4",  "gpmucnt5",  "gpmucnt6",  "gpmucnt7",
    "gcommit7t",  "gcommit8t", "gpcycle7t", "gpcycle8t", "gpcyclelo",
    "gpcyclehi",  "gpmucnt0",  "gpmucnt1",  "gpmucnt2",  "gpmucnt3",
    "gpmucnt8",   "gpmucnt9",
};
#endif
/*
 * One of the main debugging techniques is to use "-d cpu" and compare against
 * LLDB output when single stepping.  However, the target and qemu put the
 * stacks at different locations.  This is used to compensate so the diff is
 * cleaner.
 */
static target_ulong adjust_stack_ptrs(CPUHexagonState *env, target_ulong addr)
{
    HexagonCPU *cpu = env_archcpu(env);
    target_ulong stack_adjust = cpu->cfg.lldb_stack_adjust;
    target_ulong stack_start = env->stack_start;
    target_ulong stack_size = 0x10000;

    if (stack_adjust == 0) {
        return addr;
    }

    if (stack_start + 0x1000 >= addr && addr >= (stack_start - stack_size)) {
        return addr - stack_adjust;
    }
    return addr;
}

/* HEX_REG_P3_0_ALIASED (aka C4) is an alias for the predicate registers */
static target_ulong read_p3_0(CPUHexagonState *env)
{
    int32_t control_reg = 0;
    int i;
    for (i = NUM_PREGS - 1; i >= 0; i--) {
        control_reg <<= 8;
        control_reg |= env->pred[i] & 0xff;
    }
    return control_reg;
}

static void print_reg(FILE *f, CPUHexagonState *env, int regnum)
{
    target_ulong value;

    if (regnum == HEX_REG_P3_0_ALIASED) {
        value = read_p3_0(env);
    } else {
        value = regnum < 32 ? adjust_stack_ptrs(env, env->gpr[regnum])
                            : env->gpr[regnum];
    }

    qemu_fprintf(f, "  %s = 0x" TARGET_FMT_lx "\n",
                 hexagon_regnames[regnum], value);
}

#ifndef CONFIG_USER_ONLY
static void print_t_sreg(FILE *f, const CPUHexagonState *env, int regnum)
{
    qemu_fprintf(f, "  %s = 0x" TARGET_FMT_lx "\n",
                 hexagon_sregnames[regnum], env->t_sreg[regnum]);
}
#endif

static void print_vreg(FILE *f, CPUHexagonState *env, int regnum,
                       bool skip_if_zero)
{
    if (skip_if_zero) {
        bool nonzero_found = false;
        for (int i = 0; i < sizeof_field(MMVector, ub); i++) {
            if (hexagon_mmvec_get_byte(&hex_hvx(env)->VRegs[regnum], i) != 0) {
                nonzero_found = true;
                break;
            }
        }
        if (!nonzero_found) {
            return;
        }
    }

    qemu_fprintf(f, "  v%d = ( ", regnum);
    qemu_fprintf(f, "0x%02x",
                 hexagon_mmvec_get_byte(&hex_hvx(env)->VRegs[regnum],
                                        sizeof_field(MMVector, ub) - 1));
    for (int i = sizeof_field(MMVector, ub) - 2; i >= 0; i--) {
        qemu_fprintf(f, ", 0x%02x",
                     hexagon_mmvec_get_byte(&hex_hvx(env)->VRegs[regnum], i));
    }
    qemu_fprintf(f, " )\n");
}

void hexagon_debug_vreg(CPUHexagonState *env, int regnum)
{
    print_vreg(stdout, env, regnum, false);
}

static void print_qreg(FILE *f, CPUHexagonState *env, int regnum,
                       bool skip_if_zero)
{
    if (skip_if_zero) {
        bool nonzero_found = false;
        for (int i = 0; i < sizeof(MMQReg); i++) {
            if (hexagon_mmqreg_get_byte(&hex_hvx(env)->QRegs[regnum], i) != 0) {
                nonzero_found = true;
                break;
            }
        }
        if (!nonzero_found) {
            return;
        }
    }

    qemu_fprintf(f, "  q%d = ( ", regnum);
    qemu_fprintf(f, "0x%02x",
                 hexagon_mmqreg_get_byte(&hex_hvx(env)->QRegs[regnum],
                                         sizeof(MMQReg) - 1));
    for (int i = sizeof(MMQReg) - 2; i >= 0; i--) {
        qemu_fprintf(f, ", 0x%02x",
                     hexagon_mmqreg_get_byte(&hex_hvx(env)->QRegs[regnum], i));
    }
    qemu_fprintf(f, " )\n");
}

void hexagon_debug_qreg(CPUHexagonState *env, int regnum)
{
    print_qreg(stdout, env, regnum, false);
}

void hexagon_dump(CPUHexagonState *env, FILE *f, int flags)
{
    HexagonCPU *cpu = env_archcpu(env);

    if (cpu->cfg.lldb_compat) {
        /*
         * When comparing with LLDB, it doesn't step through single-cycle
         * hardware loops the same way.  So, we just skip them here
         */
        if (env->gpr[HEX_REG_PC] == env->last_pc_dumped) {
            return;
        }
        env->last_pc_dumped = env->gpr[HEX_REG_PC];
    }

    qemu_fprintf(f, "General Purpose Registers = {\n");
    for (int i = 0; i < 32; i++) {
        print_reg(f, env, i);
    }
    print_reg(f, env, HEX_REG_SA0);
    print_reg(f, env, HEX_REG_LC0);
    print_reg(f, env, HEX_REG_SA1);
    print_reg(f, env, HEX_REG_LC1);
    print_reg(f, env, HEX_REG_M0);
    print_reg(f, env, HEX_REG_M1);
    print_reg(f, env, HEX_REG_USR);
    print_reg(f, env, HEX_REG_P3_0_ALIASED);
    print_reg(f, env, HEX_REG_GP);
    print_reg(f, env, HEX_REG_UGP);
    print_reg(f, env, HEX_REG_PC);
#ifdef CONFIG_USER_ONLY
    /*
     * Not modelled in user mode, print junk to minimize the diff's
     * with LLDB output
     */
    qemu_fprintf(f, "  cause = 0x000000db\n");
    qemu_fprintf(f, "  badva = 0x00000000\n");
    qemu_fprintf(f, "  cs0 = 0x00000000\n");
    qemu_fprintf(f, "  cs1 = 0x00000000\n");
#else
    print_t_sreg(f, env, HEX_SREG_BADVA);
    print_reg(f, env, HEX_REG_CS0);
    print_reg(f, env, HEX_REG_CS1);
#endif
    qemu_fprintf(f, "}\n");

    if (flags & CPU_DUMP_FPU) {
        qemu_fprintf(f, "Vector Registers = {\n");
        for (int i = 0; i < NUM_VREGS; i++) {
            print_vreg(f, env, i, true);
        }
        for (int i = 0; i < NUM_QREGS; i++) {
            print_qreg(f, env, i, true);
        }
        qemu_fprintf(f, "}\n");
    }
}

static void hexagon_dump_state(CPUState *cs, FILE *f, int flags)
{
    hexagon_dump(cpu_env(cs), f, flags);
}

void hexagon_debug(CPUHexagonState *env)
{
    hexagon_dump(env, stdout, CPU_DUMP_FPU);
}

const char *hexagon_event_name(int event)
{
    static const char * const event_name[] = {
        [HEX_EVENT_RESET] = "HEX_EVENT_RESET",
        [HEX_EVENT_IMPRECISE] = "HEX_EVENT_IMPRECISE",
        [HEX_EVENT_PRECISE] = "HEX_EVENT_PRECISE",
        [HEX_EVENT_TLB_MISS_X] = "HEX_EVENT_TLB_MISS_X",
        [HEX_EVENT_TLB_MISS_RW] = "HEX_EVENT_TLB_MISS_RW",
        [HEX_EVENT_TRAP0] = "HEX_EVENT_TRAP0",
        [HEX_EVENT_TRAP1] = "HEX_EVENT_TRAP1",
        [HEX_EVENT_FPTRAP] = "HEX_EVENT_FPTRAP",
        [HEX_EVENT_DEBUG] = "HEX_EVENT_DEBUG",
        [HEX_EVENT_INT0] = "HEX_EVENT_INT0",
        [HEX_EVENT_INT1] = "HEX_EVENT_INT1",
        [HEX_EVENT_INT2] = "HEX_EVENT_INT2",
        [HEX_EVENT_INT3] = "HEX_EVENT_INT3",
        [HEX_EVENT_INT4] = "HEX_EVENT_INT4",
        [HEX_EVENT_INT5] = "HEX_EVENT_INT5",
        [HEX_EVENT_INT6] = "HEX_EVENT_INT6",
        [HEX_EVENT_INT7] = "HEX_EVENT_INT7",
        [HEX_EVENT_INT8] = "HEX_EVENT_INT8",
        [HEX_EVENT_INT9] = "HEX_EVENT_INT9",
        [HEX_EVENT_INTA] = "HEX_EVENT_INTA",
        [HEX_EVENT_INTB] = "HEX_EVENT_INTB",
        [HEX_EVENT_INTC] = "HEX_EVENT_INTC",
        [HEX_EVENT_INTD] = "HEX_EVENT_INTD",
        [HEX_EVENT_INTE] = "HEX_EVENT_INTE",
        [HEX_EVENT_INTF] = "HEX_EVENT_INTF",
    };

    return STR_ARRAY_ELEM_OR_NULL(event_name, event) ?: "unknown";
}

static void hexagon_cpu_set_pc(CPUState *cs, vaddr value)
{
    cpu_env(cs)->gpr[HEX_REG_PC] = value;
}

static vaddr hexagon_cpu_get_pc(CPUState *cs)
{
    return cpu_env(cs)->gpr[HEX_REG_PC];
}

static TCGTBCPUState hexagon_get_tb_cpu_state(CPUState *cs)
{
    CPUHexagonState *env = cpu_env(cs);
    vaddr pc = env->gpr[HEX_REG_PC];
    uint32_t hex_flags = 0;
#ifndef CONFIG_USER_ONLY
    HexagonCPU *cpu;
#endif

    if (pc == env->gpr[HEX_REG_SA0]) {
        hex_flags = FIELD_DP32(hex_flags, TB_FLAGS, IS_TIGHT_LOOP, 1);
    }
    if (pc & PCALIGN_MASK) {
        env->cause_code = HEX_CAUSE_PC_NOT_ALIGNED;
        hexagon_raise_exception_err(env, HEX_EVENT_PRECISE, pc);
    }

#ifndef CONFIG_USER_ONLY
    cpu = env_archcpu(env);
    hex_flags = FIELD_DP32(hex_flags, TB_FLAGS, MMU_INDEX,
                           cpu_mmu_index(env_cpu(env), false));
    hex_flags = FIELD_DP32(hex_flags, TB_FLAGS, HVX_COPROC_ENABLED,
                           cpu->hvx_ctx[0] &&
                           GET_SSR_FIELD(SSR_XE, env->t_sreg[HEX_SREG_SSR]));
    hex_flags = FIELD_DP32(hex_flags, TB_FLAGS, CPU_MODE,
                           get_cpu_mode(env));
    /* Single-step applies only to user and guest mode packets */
    hex_flags = FIELD_DP32(hex_flags, TB_FLAGS, SS_ACTIVE,
                           GET_SSR_FIELD(SSR_SS, env->t_sreg[HEX_SREG_SSR]) &&
                           get_cpu_mode(env) != HEX_CPU_MODE_MONITOR);
    hex_flags = FIELD_DP32(hex_flags, TB_FLAGS, HMX_COPROC_ENABLED,
                           cpu->hmx &&
                           GET_SSR_FIELD(SSR_XE2, env->t_sreg[HEX_SREG_SSR]));
    /* Like the MMU index, this runs per TB lookup: read SYSCFG unlocked. */
    hex_flags = FIELD_DP32(hex_flags, TB_FLAGS, PMU_ENABLED,
                           GET_SYSCFG_FIELD(SYSCFG_PM,
                               hexagon_globalreg_read_syscfg_unlocked(
                                   cpu->globalregs)));
#else
    hex_flags = FIELD_DP32(hex_flags, TB_FLAGS, MMU_INDEX, MMU_USER_IDX);
#endif

    return (TCGTBCPUState){ .pc = pc, .flags = hex_flags };
}

static void hexagon_cpu_synchronize_from_tb(CPUState *cs,
                                            const TranslationBlock *tb)
{
    tcg_debug_assert(!tcg_cflags_has(cs, CF_PCREL));
    cpu_env(cs)->gpr[HEX_REG_PC] = tb->pc;
}

#ifndef CONFIG_USER_ONLY
bool hexagon_thread_is_enabled(const CPUHexagonState *env)
{
    const HexagonCPU *cpu = env_archcpu(env);
    uint32_t modectl;
    uint32_t thread_enabled_mask;
    bool E_bit;

    if (!cpu->globalregs) {
        return true;
    }
    modectl =
        hexagon_globalreg_read(cpu->globalregs, HEX_SREG_MODECTL,
                               env->threadId);
    thread_enabled_mask = GET_FIELD(MODECTL_E, modectl);
    E_bit = thread_enabled_mask & (0x1 << env->threadId);

    return E_bit;
}

static bool hexagon_cpu_has_work(const CPUState *cs)
{
    const CPUHexagonState *env = cpu_env(cs);

    if (qatomic_read(&cs->exception_index) != HEX_EVENT_NONE) {
        return true;
    }
    return hexagon_thread_is_enabled(env) &&
        (cs->interrupt_request & (CPU_INTERRUPT_HARD | CPU_INTERRUPT_SWI
            | CPU_INTERRUPT_K0_UNLOCK | CPU_INTERRUPT_TLB_UNLOCK
            | CPU_INTERRUPT_NMI));
}
#endif

static void hexagon_restore_state_to_opc(CPUState *cs,
                                         const TranslationBlock *tb,
                                         const uint64_t *data)
{
    cpu_env(cs)->gpr[HEX_REG_PC] = data[0];
}


#ifndef CONFIG_USER_ONLY
void hexagon_cpu_soft_reset(CPUHexagonState *env)
{
    HexagonCPU *cpu;

    BQL_LOCK_GUARD();
    env->llsc_addr = ~0;
    env->cfi_active = 0;
    env->cfi_active_log = 0;
    env->cfi_updated = 0;
    env->t_sreg[HEX_SREG_SSR] = 0;
    hexagon_ssr_set_cause(env, HEX_CAUSE_RESET);

    cpu = env_archcpu(env);
    if (cpu->globalregs) {
        uint32_t evb =
            hexagon_globalreg_read(cpu->globalregs, HEX_SREG_EVB,
                                   env->threadId);
        env->gpr[HEX_REG_PC] = evb;
    } else {
        env->gpr[HEX_REG_PC] = cpu->boot_addr;
    }
}
#endif

static void hexagon_cpu_reset_hold(Object *obj, ResetType type)
{
    CPUState *cs = CPU(obj);
    HexagonCPUClass *mcc = HEXAGON_CPU_GET_CLASS(obj);
    CPUHexagonState *env = cpu_env(cs);
#ifndef CONFIG_USER_ONLY
    HexagonCPU *cpu = HEXAGON_CPU(cs);
#endif

    if (mcc->parent_phases.hold) {
        mcc->parent_phases.hold(obj, type);
    }

    set_default_nan_mode(1, &env->fp_status);
    set_float_detect_tininess(float_tininess_before_rounding, &env->fp_status);
    /* Default NaN value: sign bit set, all frac bits set */
    set_float_default_nan_pattern(0b11111111, &env->fp_status);

    set_default_nan_mode(1, &env->hvx_fp_status);
    set_float_default_nan_pattern(0b01111111, &env->hvx_fp_status);

    env->llsc_addr = ~0;
    env->cfi_active = 0;
    env->cfi_active_log = 0;
    env->cfi_updated = 0;
#ifdef CONFIG_USER_ONLY
    memset(&env->hlx_user_ctx, 0, sizeof(env->hlx_user_ctx));
    env->hlx_ctx = &env->hlx_user_ctx;
#else
    env->hlx_ctx = NULL;
#endif
#ifndef CONFIG_USER_ONLY
    memset(env->t_sreg, 0, sizeof(uint32_t) * NUM_SREGS);
    memset(env->greg, 0, sizeof(uint32_t) * NUM_GREGS);
    env->tlb_lock_state = HEX_LOCK_UNLOCKED;
    env->k0_lock_state = HEX_LOCK_UNLOCKED;
    env->tlb_lock_count = 0;
    env->k0_lock_count = 0;
    memset(&env->pmu_tally, 0, sizeof(env->pmu_tally));

    env->t_sreg[HEX_SREG_HTID] = cpu->htid;
    env->threadId = cpu->htid;
    if (cs->cpu_index == 0 && cpu->hlx) {
        hexagon_hlx_reset_all(cpu->hlx);
    }

    hexagon_cpu_soft_reset(env);
    hexagon_hvx_select_context(env, env->t_sreg[HEX_SREG_SSR]);
    env->cause_code = HEX_EVENT_NONE;
    env->gpr[HEX_REG_PC] = cpu->boot_addr;
#endif

    memset(env->future_LRegs, 0, sizeof(env->future_LRegs));
    memset(env->tmp_LRegs, 0, sizeof(env->tmp_LRegs));
}

static void hexagon_cpu_disas_set_info(const CPUState *cs,
                                       disassemble_info *info)
{
    const HexagonCPU *cpu = HEXAGON_CPU(cs);
    info->print_insn = print_insn_hexagon;
    info->endian = BFD_ENDIAN_LITTLE;
    info->target_info = &cpu->cfg;
}

static bool hexagon_cpu_has_hlx(HexagonCPU *cpu)
{
    if (cpu->cfg.hex_def->hex_version < HEX_VER_V85) {
        return false;
    }
#ifdef CONFIG_USER_ONLY
    return true;
#else
    return cpu->hlx && cpu->hlx->num_contexts > 0;
#endif
}

static void hexagon_cpu_realize(DeviceState *dev, Error **errp)
{
    CPUState *cs = CPU(dev);
    HexagonCPU *cpu = HEXAGON_CPU(dev);
    HexagonCPUClass *mcc = HEXAGON_CPU_GET_CLASS(dev);
    Error *local_err = NULL;

    cpu_common_realize(cs, &local_err);
    if (local_err != NULL) {
        error_propagate(errp, local_err);
        return;
    }

    cpu->cfg.hex_def = mcc->hex_def;

    hmx_init_config(cpu);
#ifdef CONFIG_USER_ONLY
    /* All threads of the process share one HMX unit */
    static HmxState *user_hmx;

    if (cpu->hmx_cfg.hmx_present) {
        if (!user_hmx) {
            user_hmx = g_new0(HmxState, 1);
        }
        cpu->hmx = user_hmx;
    }
#else
    if (cpu->hmx_ctx && cpu->hmx_cfg.hmx_present) {
        cpu->hmx = &cpu->hmx_ctx->regs;
    }
#endif
    cpu_env(cs)->hmx_state = cpu->hmx;

    gdb_register_coprocessor(cs, hexagon_hvx_gdb_read_register,
                             hexagon_hvx_gdb_write_register,
                             gdb_find_static_feature("hexagon-hvx.xml"));

    if (hexagon_cpu_has_hlx(cpu)) {
        gdb_register_coprocessor(cs, hexagon_hlx_gdb_read_register,
                                 hexagon_hlx_gdb_write_register,
                                 gdb_find_static_feature("hexagon-hlx.xml"));
    }

#ifndef CONFIG_USER_ONLY
    gdb_register_coprocessor(cs, hexagon_sys_gdb_read_register,
                             hexagon_sys_gdb_write_register,
                             gdb_find_static_feature("hexagon-sys.xml"));

    if (!HEXAGON_CPU(dev)->tlb) {
        error_setg(errp, "hexagon cpu requires 'tlb' link property to be set");
        return;
    }
    if (!HEXAGON_CPU(dev)->l2vic) {
        error_setg(errp,
                   "hexagon cpu requires 'l2vic' link property to be set");
        return;
    }
#endif

    qemu_init_vcpu(cs);

    cpu_reset(cs);
    mcc->parent_realize(dev, errp);
}

static int hexagon_cpu_mmu_index(const CPUState *cs, bool ifetch)
{
#ifndef CONFIG_USER_ONLY
    const CPUHexagonState *env = cpu_env(cs);
    const HexagonCPU *cpu = HEXAGON_CPU(cs);
    int cpu_mode;

    /*
     * No BQL: this runs for every translation block lookup, and the vCPU
     * threads would otherwise queue up on it.  SYSCFG is read atomically and
     * the rest is this vCPU's own state.
     */
    if (cpu->globalregs) {
        uint32_t syscfg =
            hexagon_globalreg_read_syscfg_unlocked(cpu->globalregs);
        uint8_t mmuen = GET_SYSCFG_FIELD(SYSCFG_MMUEN, syscfg);
        if (!mmuen) {
            return MMU_KERNEL_IDX;
        }
    }

    cpu_mode = get_cpu_mode(env);
    if (cpu_mode == HEX_CPU_MODE_MONITOR) {
        return MMU_KERNEL_IDX;
    } else if (cpu_mode == HEX_CPU_MODE_GUEST) {
        return MMU_GUEST_IDX;
    }
#endif

    return MMU_USER_IDX;
}

#ifndef CONFIG_USER_ONLY
static void hexagon_cpu_set_irq(void *opaque, int irq, int level)
{
    HexagonCPU *cpu = HEXAGON_CPU(opaque);
    CPUState *cs = CPU(cpu);
    CPUHexagonState *env = cpu_env(cs);

    switch (irq) {
    case HEXAGON_CPU_IRQ_0 ... HEXAGON_CPU_IRQ_7:
        qemu_log_mask(CPU_LOG_INT, "%s: irq %d, level %d\n",
                      __func__, irq, level);
        if (level) {
            hex_raise_interrupts(env, 1 << irq, CPU_INTERRUPT_HARD);
        }
        break;
    default:
        g_assert_not_reached();
    }
}
#endif

static void hexagon_cpu_init(Object *obj)
{
#ifndef CONFIG_USER_ONLY
    HexagonCPU *cpu = HEXAGON_CPU(obj);

    qdev_init_gpio_in(DEVICE(cpu), hexagon_cpu_set_irq, 8);

    for (int i = 0; i < HVX_CONTEXTS_MAX; i++) {
        object_property_add_link(obj, "hvx-context[*]",
                                 TYPE_HEXAGON_HVX_CONTEXT,
                                 (Object **)&cpu->hvx_ctx[i],
                                 qdev_prop_allow_set_link_before_realize,
                                 OBJ_PROP_LINK_STRONG);
    }
    object_property_add_link(obj, "hmx-context", TYPE_HEXAGON_HMX_CONTEXT,
                             (Object **)&cpu->hmx_ctx,
                             qdev_prop_allow_set_link_before_realize,
                             OBJ_PROP_LINK_STRONG);
#endif
}

#ifndef CONFIG_USER_ONLY
static bool get_physical_address(CPUHexagonState *env, hwaddr *phys, int *prot,
                                 uint64_t *size, int32_t *excp,
                                 uint32_t address,
                                 MMUAccessType access_type, int mmu_idx)

{
    if (hexagon_cpu_mmu_enabled(env)) {
        return hex_tlb_find_match(env, address, access_type, phys, prot, size,
                                  excp, mmu_idx);
    } else {
        *phys = address & 0xFFFFFFFF;
        *prot = PAGE_VALID | PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        *size = TARGET_PAGE_SIZE;
        return true;
    }
}

/* qemu seems to only want to know about TARGET_PAGE_SIZE pages */
static void find_qemu_subpage(vaddr *addr, hwaddr *phys, uint64_t page_size)
{
    vaddr page_start = *addr & ~((vaddr)(page_size - 1));
    vaddr offset = ((*addr - page_start) / TARGET_PAGE_SIZE) * TARGET_PAGE_SIZE;
    *addr = page_start + offset;
    *phys += offset;
}

static bool hexagon_cpu_translate_for_debug(CPUState *cs, vaddr addr,
                                            TranslateForDebugResult *result)
{
    CPUHexagonState *env = cpu_env(cs);
    hwaddr phys_addr;
    int prot;
    uint64_t page_size = 0;
    int32_t excp = 0;
    int mmu_idx = MMU_KERNEL_IDX;

    if (get_physical_address(env, &phys_addr, &prot, &page_size, &excp,
                             addr, 0, mmu_idx)) {
        vaddr page_offset = addr & (TARGET_PAGE_SIZE - 1);
        find_qemu_subpage(&addr, &phys_addr, page_size);
        phys_addr += hexagon_cpu_mmu_enabled(env) ? page_offset : 0;

        *result = (TranslateForDebugResult) {
            .physaddr = phys_addr,
            .lg_page_size = TARGET_PAGE_BITS,
            .attrs.debug = 1,
        };
        return true;
    }

    return false;
}


#define INVALID_BADVA 0xbadabada

static void set_badva_regs(CPUHexagonState *env, uint32_t VA, int slot,
                           MMUAccessType access_type)
{
    env->t_sreg[HEX_SREG_BADVA] = VA;

    if (access_type == MMU_INST_FETCH || slot == 0) {
        env->t_sreg[HEX_SREG_BADVA0] = VA;
        env->t_sreg[HEX_SREG_BADVA1] = INVALID_BADVA;
        SET_SSR_FIELD(env, SSR_V0, 1);
        SET_SSR_FIELD(env, SSR_V1, 0);
        SET_SSR_FIELD(env, SSR_BVS, 0);
    } else if (slot == 1) {
        env->t_sreg[HEX_SREG_BADVA0] = INVALID_BADVA;
        env->t_sreg[HEX_SREG_BADVA1] = VA;
        SET_SSR_FIELD(env, SSR_V0, 0);
        SET_SSR_FIELD(env, SSR_V1, 1);
        SET_SSR_FIELD(env, SSR_BVS, 1);
    } else {
        g_assert_not_reached();
    }
}

static void raise_tlbmiss_exception(CPUState *cs, uint32_t VA, int slot,
                                    MMUAccessType access_type)
{
    CPUHexagonState *env = cpu_env(cs);

    set_badva_regs(env, VA, slot, access_type);

    switch (access_type) {
    case MMU_INST_FETCH:
        cs->exception_index = HEX_EVENT_TLB_MISS_X;
        if ((VA & ~TARGET_PAGE_MASK) == 0) {
            env->cause_code = HEX_CAUSE_TLBMISSX_CAUSE_NEXTPAGE;
        } else {
            env->cause_code = HEX_CAUSE_TLBMISSX_CAUSE_NORMAL;
        }
        break;
    case MMU_DATA_LOAD:
        cs->exception_index = HEX_EVENT_TLB_MISS_RW;
        env->cause_code = HEX_CAUSE_TLBMISSRW_CAUSE_READ;
        break;
    case MMU_DATA_STORE:
        cs->exception_index = HEX_EVENT_TLB_MISS_RW;
        env->cause_code = HEX_CAUSE_TLBMISSRW_CAUSE_WRITE;
        break;
    }
}

static void raise_perm_exception(CPUState *cs, uint32_t VA, int slot,
                                 MMUAccessType access_type, int32_t excp)
{
    CPUHexagonState *env = cpu_env(cs);

    set_badva_regs(env, VA, slot, access_type);
    cs->exception_index = excp;
}

static void raise_misaligned_exception(CPUState *cs, uint32_t VA, int slot,
                                       MMUAccessType access_type)
{
    CPUHexagonState *env = cpu_env(cs);
    int32_t excp = (access_type == MMU_DATA_STORE) ?
                   HEX_CAUSE_MISALIGNED_STORE : HEX_CAUSE_MISALIGNED_LOAD;

    set_badva_regs(env, VA, slot, access_type);
    cs->exception_index = HEX_EVENT_PRECISE;
    env->cause_code = excp;
}

static const char *access_type_names[] = { "MMU_DATA_LOAD ", "MMU_DATA_STORE",
                                           "MMU_INST_FETCH" };

static const char *mmu_idx_names[] = { "MMU_USER_IDX", "MMU_GUEST_IDX",
                                       "MMU_KERNEL_IDX" };

static bool hexagon_tlb_fill(CPUState *cs, vaddr address, int size,
                             MMUAccessType access_type, int mmu_idx, bool probe,
                             uintptr_t retaddr)
{
    CPUHexagonState *env = cpu_env(cs);
    int slot = 0;
    hwaddr phys;
    int prot = 0;
    uint64_t page_size = 0;
    int32_t excp = 0;
    bool ret = 0;

    qemu_log_mask(
        CPU_LOG_MMU,
        "%s: tid = 0x%" PRIx32 ", pc = 0x%08" PRIx32
        ", vaddr = 0x%08" VADDR_PRIx ", size = %d, %s,\tprobe = %d, %s\n",
        __func__, env->threadId, env->gpr[HEX_REG_PC], address, size,
        access_type_names[access_type], probe, mmu_idx_names[mmu_idx]);
    ret = get_physical_address(env, &phys, &prot, &page_size, &excp, address,
                               access_type, mmu_idx);
    if (ret) {
        if (!excp) {
            find_qemu_subpage(&address, &phys, page_size);
            tlb_set_page(cs, address, phys, prot, mmu_idx, TARGET_PAGE_SIZE);
            return ret;
        }
        if (probe) {
            return false;
        }
        raise_perm_exception(cs, address, slot, access_type, excp);
        do_raise_exception(env, cs->exception_index, env->gpr[HEX_REG_PC],
                           retaddr);
    }
    if (probe) {
        return false;
    }
    raise_tlbmiss_exception(cs, address, slot, access_type);
    do_raise_exception(env, cs->exception_index, env->gpr[HEX_REG_PC], retaddr);
}

#include "hw/core/sysemu-cpu-ops.h"

static bool hexagon_cpu_get_paging_enabled(const CPUState *cs)
{
    const HexagonCPU *cpu = HEXAGON_CPU(cs);

    return GET_SYSCFG_FIELD(SYSCFG_MMUEN,
        hexagon_globalreg_read_syscfg_unlocked(cpu->globalregs));
}

static const struct SysemuCPUOps hexagon_sysemu_ops = {
    .has_work = hexagon_cpu_has_work,
    .get_memory_mapping = hexagon_cpu_get_memory_mapping,
    .get_paging_enabled = hexagon_cpu_get_paging_enabled,
    .translate_for_debug = hexagon_cpu_translate_for_debug,
    .write_elf32_note = hexagon_cpu_write_elf32_note,
    .get_dump_info = hexagon_get_dump_info,
    .get_note_size = hexagon_get_note_size,
};

static bool hexagon_cpu_exec_interrupt(CPUState *cs, int interrupt_request)
{
    CPUHexagonState *env = cpu_env(cs);
    if (interrupt_request & CPU_INTERRUPT_NMI) {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_NMI);
        cs->halted = false;
        cs->exception_index = HEX_EVENT_IMPRECISE;
        env->cause_code = HEX_CAUSE_IMPRECISE_NMI;
        hexagon_cpu_do_interrupt(cs);
        return true;
    }
    if (interrupt_request & CPU_INTERRUPT_TLB_UNLOCK) {
        cs->halted = false;
        cpu_reset_interrupt(cs, CPU_INTERRUPT_TLB_UNLOCK);
        return true;
    }
    if (interrupt_request & CPU_INTERRUPT_K0_UNLOCK) {
        cs->halted = false;
        cpu_reset_interrupt(cs, CPU_INTERRUPT_K0_UNLOCK);
        return true;
    }
    if (interrupt_request & (CPU_INTERRUPT_HARD | CPU_INTERRUPT_SWI)) {
        return hex_check_interrupts(env);
    }
    return false;
}

static vaddr hexagon_pointer_wrap(CPUState *cs, int mmu_idx,
                                  vaddr result, vaddr base)
{
    return result;
}

static G_NORETURN
void hexagon_cpu_do_unaligned_access(CPUState *cs, vaddr addr,
                                     MMUAccessType access_type, int mmu_idx,
                                     uintptr_t retaddr)
{
    CPUHexagonState *env = cpu_env(cs);

    raise_misaligned_exception(cs, addr, 0, access_type);
    do_raise_exception(env, cs->exception_index, env->gpr[HEX_REG_PC],
                       retaddr);
}

#endif

static const TCGCPUOps hexagon_tcg_ops = {
    .guest_default_memory_order = TCG_MO_ALL,
    .mttcg_supported = true,
    .initialize = hexagon_translate_init,
    .translate_code = hexagon_translate_code,
    .get_tb_cpu_state = hexagon_get_tb_cpu_state,
    .synchronize_from_tb = hexagon_cpu_synchronize_from_tb,
    .restore_state_to_opc = hexagon_restore_state_to_opc,
    .mmu_index = hexagon_cpu_mmu_index,
#ifndef CONFIG_USER_ONLY
    .cpu_exec_interrupt = hexagon_cpu_exec_interrupt,
    .pointer_wrap = hexagon_pointer_wrap,
    .cpu_exec_reset = cpu_reset,
    .tlb_fill = hexagon_tlb_fill,
    .do_unaligned_access = hexagon_cpu_do_unaligned_access,
    .do_interrupt = hexagon_cpu_do_interrupt,
#endif /* !CONFIG_USER_ONLY */
};

static const gchar *hexagon_gdb_arch_name(CPUState *cs)
{
    return "hexagon";
}

static void hexagon_cpu_class_init(ObjectClass *c, const void *data)
{
    HexagonCPUClass *mcc = HEXAGON_CPU_CLASS(c);
    CPUClass *cc = CPU_CLASS(c);
    DeviceClass *dc = DEVICE_CLASS(c);
    ResettableClass *rc = RESETTABLE_CLASS(c);

    device_class_set_parent_realize(dc, hexagon_cpu_realize,
                                    &mcc->parent_realize);

    device_class_set_props(dc, hexagon_cpu_properties);
    resettable_class_set_parent_phases(rc, NULL, hexagon_cpu_reset_hold, NULL,
                                       &mcc->parent_phases);

    cc->class_by_name = hexagon_cpu_class_by_name;
    cc->exception_name = hexagon_event_name;
    cc->dump_state = hexagon_dump_state;
    cc->set_pc = hexagon_cpu_set_pc;
    cc->get_pc = hexagon_cpu_get_pc;
    cc->gdb_read_register = hexagon_gdb_read_register;
    cc->gdb_write_register = hexagon_gdb_write_register;
    cc->gdb_stop_before_watchpoint = true;
    cc->gdb_core_xml_file = "hexagon-core.xml";
    cc->gdb_arch_name = hexagon_gdb_arch_name;
    cc->disas_set_info = hexagon_cpu_disas_set_info;
#ifndef CONFIG_USER_ONLY
    cc->sysemu_ops = &hexagon_sysemu_ops;
    dc->vmsd = &vmstate_hexagon_cpu;
    /* semihosting is only supported in system mode for Hexagon */
    cc->semi_ops = &hexagon_semihosting_ops;
#endif
#ifdef CONFIG_TCG
    cc->tcg_ops = &hexagon_tcg_ops;
#endif
}

#ifndef CONFIG_USER_ONLY
uint32_t hexagon_greg_read(const CPUHexagonState *env, uint32_t reg)
{
    uint32_t ssr = env->t_sreg[HEX_SREG_SSR];
    int ssr_ce = GET_SSR_FIELD(SSR_CE, ssr);
    const HexagonCPU *cpu = env_archcpu(env);

    if (reg <= HEX_GREG_G3) {
        return env->greg[reg];
    }
    switch (reg) {
    case HEX_GREG_GPCYCLELO:
        return ssr_ce ?
            hexagon_globalreg_read(cpu->globalregs, HEX_SREG_PCYCLELO,
                                   env->threadId) : 0;
    case HEX_GREG_GPCYCLEHI:
        return ssr_ce ?
            hexagon_globalreg_read(cpu->globalregs, HEX_SREG_PCYCLEHI,
                                   env->threadId) : 0;
    case HEX_GREG_GPMUCNT0:
    case HEX_GREG_GPMUCNT1:
    case HEX_GREG_GPMUCNT2:
    case HEX_GREG_GPMUCNT3:
    case HEX_GREG_GPMUCNT4:
    case HEX_GREG_GPMUCNT5:
    case HEX_GREG_GPMUCNT6:
    case HEX_GREG_GPMUCNT7:
    case HEX_GREG_GPMUCNT8:
    case HEX_GREG_GPMUCNT9:
        /*
         * Reading a counter walks the other threads' stats, which takes a
         * non-const env.  The read itself doesn't modify @env.
         */
        return hexagon_get_pmu_greg((CPUHexagonState *)env, reg);
    default:
        return env->greg[reg];
    }
}

void hexagon_greg_write(CPUHexagonState *env, uint32_t reg, uint32_t val)
{
    env->greg[reg] = val;
}
#endif

static void hexagon_cpu_class_base_init(ObjectClass *c, const void *data)
{
    HexagonCPUClass *mcc = HEXAGON_CPU_CLASS(c);
    /* Make sure all CPU models define a HexagonCPUDef */
    g_assert(!object_class_is_abstract(c) && data != NULL);
    mcc->hex_def = data;
}

#define DEFINE_CPU(type_name, version)         \
    {                                          \
        .name = type_name,                     \
        .parent = TYPE_HEXAGON_CPU,            \
        .class_data = &(const HexagonCPUDef) { \
            .hex_version = version,            \
        }                                      \
    }

static const TypeInfo hexagon_cpu_type_infos[] = {
    {
        .name = TYPE_HEXAGON_CPU,
        .parent = TYPE_CPU,
        .instance_size = sizeof(HexagonCPU),
        .instance_align = __alignof(HexagonCPU),
        .instance_init = hexagon_cpu_init,
        .abstract = true,
        .class_size = sizeof(HexagonCPUClass),
        .class_init = hexagon_cpu_class_init,
        .class_base_init = hexagon_cpu_class_base_init,
    },
    DEFINE_CPU(TYPE_HEXAGON_CPU_V5,               HEX_VER_V5),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V55,              HEX_VER_V55),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V60,              HEX_VER_V60),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V61,              HEX_VER_V61),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V62,              HEX_VER_V62),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V65,              HEX_VER_V65),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V66,              HEX_VER_V66),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V67,              HEX_VER_V67),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V68,              HEX_VER_V68),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V69,              HEX_VER_V69),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V71,              HEX_VER_V71),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V73,              HEX_VER_V73),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V75,              HEX_VER_V75),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V79,              HEX_VER_V79),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V81,              HEX_VER_V81),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V83,              HEX_VER_V83),
    DEFINE_CPU(TYPE_HEXAGON_CPU_V85,              HEX_VER_V85),
};

DEFINE_TYPES(hexagon_cpu_type_infos)

/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "cpu.h"
#include "cpu_helper.h"
#include "exec/cpu-interrupt.h"
#include "hex_interrupts.h"
#include "hw/intc/hex-l2vic.h"
#include "macros.h"
#include "sys_macros.h"
#include "system/cpus.h"
#include "hw/hexagon/hexagon_globalreg.h"

static bool hex_is_qualified_for_int(CPUHexagonState *env, int int_num);

static bool get_syscfg_gie(CPUHexagonState *env)
{
    const HexagonCPU *cpu = env_archcpu(env);
    uint32_t syscfg =
        hexagon_globalreg_read(cpu->globalregs, HEX_SREG_SYSCFG,
                               env->threadId);
    return GET_SYSCFG_FIELD(SYSCFG_GIE, syscfg);
}

static bool get_ssr_ex(CPUHexagonState *env)
{
    uint32_t ssr = env->t_sreg[HEX_SREG_SSR];
    return GET_SSR_FIELD(SSR_EX, ssr);
}

static bool get_ssr_ie(CPUHexagonState *env)
{
    uint32_t ssr = env->t_sreg[HEX_SREG_SSR];
    return GET_SSR_FIELD(SSR_IE, ssr);
}

/* Do these together so we only have to call hexagon_modify_ssr once */
static void set_ssr_ex_cause(CPUHexagonState *env, int ex, uint32_t cause)
{
    uint32_t old, new;

    old = env->t_sreg[HEX_SREG_SSR];
    SET_SYSTEM_FIELD(env, HEX_SREG_SSR, SSR_EX, ex);
    SET_SYSTEM_FIELD(env, HEX_SREG_SSR, SSR_CAUSE, cause);
    SET_SYSTEM_FIELD(env, HEX_SREG_SSR, SSR_CFI, env->cfi_active);
    new = env->t_sreg[HEX_SREG_SSR];
    hexagon_modify_ssr(env, new, old);
}

static bool has_split_ipend_iad(const CPUHexagonState *env)
{
    const HexagonCPU *cpu = env_archcpu(env);

    return cpu->cfg.hex_def->hex_version >= HEX_VER_V81;
}

static uint32_t get_iad(CPUHexagonState *env)
{
    HexagonCPU *cpu = env_archcpu(env);

    if (has_split_ipend_iad(env)) {
        return hexagon_globalreg_read(cpu->globalregs, HEX_SREG_IAD,
                                      env->threadId);
    }
    return GET_FIELD(IPENDAD_IAD,
                     hexagon_globalreg_read(cpu->globalregs,
                                            HEX_SREG_IPENDAD,
                                            env->threadId));
}

static void set_iad(CPUHexagonState *env, uint32_t iad)
{
    HexagonCPU *cpu = env_archcpu(env);

    if (has_split_ipend_iad(env)) {
        hexagon_globalreg_write(cpu->globalregs, HEX_SREG_IAD, iad,
                                env->threadId);
    } else {
        uint32_t ipendad =
            hexagon_globalreg_read(cpu->globalregs, HEX_SREG_IPENDAD,
                                   env->threadId);

        fSET_FIELD(ipendad, IPENDAD_IAD, iad);
        hexagon_globalreg_write(cpu->globalregs, HEX_SREG_IPENDAD,
                                ipendad, env->threadId);
    }
}

static bool get_iad_bit(CPUHexagonState *env, int int_num)
{
    uint32_t iad = get_iad(env);

    return extract32(iad, int_num, 1);
}

static void set_iad_bit(CPUHexagonState *env, int int_num, int val)
{
    uint32_t iad = get_iad(env);

    iad = deposit32(iad, int_num, 1, val);
    set_iad(env, iad);
}

static uint32_t get_ipend(CPUHexagonState *env)
{
    HexagonCPU *cpu = env_archcpu(env);

    if (has_split_ipend_iad(env)) {
        return hexagon_globalreg_read(cpu->globalregs, HEX_SREG_IPEND,
                                      env->threadId);
    }
    return GET_FIELD(IPENDAD_IPEND,
                     hexagon_globalreg_read(cpu->globalregs,
                                            HEX_SREG_IPENDAD,
                                            env->threadId));
}

static inline bool get_ipend_bit(CPUHexagonState *env, int int_num)
{
    uint32_t ipend = get_ipend(env);
    return extract32(ipend, int_num, 1);
}

static void clear_ipend(CPUHexagonState *env, uint32_t mask)
{
    HexagonCPU *cpu = env_archcpu(env);
    uint32_t ipend = get_ipend(env);

    ipend &= ~mask;
    if (has_split_ipend_iad(env)) {
        hexagon_globalreg_write(cpu->globalregs, HEX_SREG_IPEND, ipend,
                                env->threadId);
    } else {
        uint32_t ipendad =
            hexagon_globalreg_read(cpu->globalregs, HEX_SREG_IPENDAD,
                                   env->threadId);

        fSET_FIELD(ipendad, IPENDAD_IPEND, ipend);
        hexagon_globalreg_write(cpu->globalregs, HEX_SREG_IPENDAD,
                                ipendad, env->threadId);
    }
}

static void set_ipend(CPUHexagonState *env, uint32_t mask)
{
    HexagonCPU *cpu = env_archcpu(env);
    uint32_t ipend = get_ipend(env);

    ipend |= mask;
    if (has_split_ipend_iad(env)) {
        hexagon_globalreg_write(cpu->globalregs, HEX_SREG_IPEND, ipend,
                                env->threadId);
    } else {
        uint32_t ipendad =
            hexagon_globalreg_read(cpu->globalregs, HEX_SREG_IPENDAD,
                                   env->threadId);

        fSET_FIELD(ipendad, IPENDAD_IPEND, ipend);
        hexagon_globalreg_write(cpu->globalregs, HEX_SREG_IPENDAD,
                                ipendad, env->threadId);
    }
}

static void set_ipend_bit(CPUHexagonState *env, int int_num, int val)
{
    HexagonCPU *cpu = env_archcpu(env);
    uint32_t ipend = get_ipend(env);

    ipend = deposit32(ipend, int_num, 1, val);
    if (has_split_ipend_iad(env)) {
        hexagon_globalreg_write(cpu->globalregs, HEX_SREG_IPEND, ipend,
                                env->threadId);
    } else {
        uint32_t ipendad =
            hexagon_globalreg_read(cpu->globalregs, HEX_SREG_IPENDAD,
                                   env->threadId);

        fSET_FIELD(ipendad, IPENDAD_IPEND, ipend);
        hexagon_globalreg_write(cpu->globalregs, HEX_SREG_IPENDAD,
                                ipendad, env->threadId);
    }
}

static bool get_imask_bit(CPUHexagonState *env, int int_num)
{
    uint32_t imask = env->t_sreg[HEX_SREG_IMASK];
    return extract32(imask, int_num, 1);
}

static uint32_t get_prio(CPUHexagonState *env)
{
    uint32_t stid = env->t_sreg[HEX_SREG_STID];
    return extract32(stid, reg_field_info[STID_PRIO].offset,
                     reg_field_info[STID_PRIO].width);
}

static void set_elr(CPUHexagonState *env, uint32_t val)
{
    env->t_sreg[HEX_SREG_ELR] = val;
}

static bool get_schedcfgen(CPUHexagonState *env)
{
    HexagonCPU *cpu = env_archcpu(env);
    uint32_t schedcfg =
        hexagon_globalreg_read(cpu->globalregs, HEX_SREG_SCHEDCFG,
                               env->threadId);
    return extract32(schedcfg, reg_field_info[SCHEDCFG_EN].offset,
                     reg_field_info[SCHEDCFG_EN].width);
}

static bool is_lowest_prio(CPUHexagonState *env, int int_num)
{
    uint32_t my_prio = get_prio(env);
    CPUState *cs;

    CPU_FOREACH(cs) {
        CPUHexagonState *hex_env = cpu_env(cs);
        if (!hex_is_qualified_for_int(hex_env, int_num)) {
            continue;
        }

        /* Note that lower values indicate *higher* priority */
        if (my_prio < get_prio(hex_env)) {
            return false;
        }
    }
    return true;
}

static bool hex_is_qualified_for_int(CPUHexagonState *env, int int_num)
{
    bool syscfg_gie = get_syscfg_gie(env);
    bool iad = get_iad_bit(env, int_num);
    bool ssr_ie = get_ssr_ie(env);
    bool ssr_ex = get_ssr_ex(env);
    bool imask = get_imask_bit(env, int_num);
    bool lock_pending = env->k0_lock_state == HEX_LOCK_WAITING ||
                        env->k0_lock_state == HEX_LOCK_QUEUED ||
                        env->tlb_lock_state == HEX_LOCK_WAITING ||
                        env->tlb_lock_state == HEX_LOCK_QUEUED;

    return syscfg_gie && !iad && ssr_ie && !ssr_ex && !imask && !lock_pending;
}

static void clear_pending_locks(CPUHexagonState *env)
{
    g_assert(bql_locked());
    if (env->k0_lock_state == HEX_LOCK_WAITING) {
        env->k0_lock_state = HEX_LOCK_UNLOCKED;
    }
    if (env->tlb_lock_state == HEX_LOCK_WAITING) {
        env->tlb_lock_state = HEX_LOCK_UNLOCKED;
    }
}

static bool should_not_exec(CPUHexagonState *env)
{
    return get_exe_mode(env) == HEX_EXE_MODE_WAIT ||
           env->k0_lock_state == HEX_LOCK_WAITING ||
           env->tlb_lock_state == HEX_LOCK_WAITING;
}

static void restore_state(CPUHexagonState *env, bool int_accepted)
{
    CPUState *cs = env_cpu(env);
    cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD | CPU_INTERRUPT_SWI);
    if (!int_accepted && should_not_exec(env)) {
        cpu_interrupt(cs, CPU_INTERRUPT_HALT);
    }
}

/*
 * Direct-to-guest interrupts bypass the need for monitor-mode
 * forwarding of interrupts into the guest OS.
 */
static bool int_should_dtg(CPUHexagonState *env, int int_num)
{
    uint32_t ccr = env->t_sreg[HEX_SREG_CCR];

    switch (int_num) {
    case 3:
        if (!GET_FIELD(CCR_VV1, ccr)) {
            return false;
        }
        break;
    case 4:
        if (!GET_FIELD(CCR_VV2, ccr)) {
            return false;
        }
        break;
    case 5:
        if (!GET_FIELD(CCR_VV3, ccr)) {
            return false;
        }
        break;
    default:
        return false;
    }

    return GET_FIELD(CCR_GIE, ccr);
}

static void guest_interrupt_entry(CPUHexagonState *env, int int_num,
                                  uint32_t cause, uint32_t event_pc)
{
    uint32_t old_ssr = env->t_sreg[HEX_SREG_SSR];
    uint32_t new_ssr = old_ssr;
    uint32_t ccr = env->t_sreg[HEX_SREG_CCR];
    uint32_t gsr = 0;

    gsr = deposit32(gsr, reg_field_info[GSR_CAUSE].offset,
                    reg_field_info[GSR_CAUSE].width, cause);
    gsr = deposit32(gsr, reg_field_info[GSR_SS].offset,
                    reg_field_info[GSR_SS].width,
                    GET_SSR_FIELD(SSR_SS, old_ssr));
    gsr = deposit32(gsr, reg_field_info[GSR_UM].offset,
                    reg_field_info[GSR_UM].width,
                    !GET_SSR_FIELD(SSR_GM, old_ssr));
    gsr = deposit32(gsr, reg_field_info[GSR_IE].offset,
                    reg_field_info[GSR_IE].width,
                    GET_FIELD(CCR_GIE, ccr));
    env->greg[HEX_GREG_GSR] = gsr;

    fSET_FIELD(new_ssr, SSR_SS, 0);
    fSET_FIELD(new_ssr, SSR_GM, 1);
    fSET_FIELD(new_ssr, SSR_CAUSE, HEX_CAUSE_INT0 | int_num);
    env->t_sreg[HEX_SREG_SSR] = new_ssr;
    hexagon_modify_ssr(env, new_ssr, old_ssr);

    SET_SYSTEM_FIELD(env, HEX_SREG_CCR, CCR_GIE, 0);
    env->greg[HEX_GREG_GELR] = event_pc;
    env->gpr[HEX_REG_PC] = env->t_sreg[HEX_SREG_GEVB] |
                           (HEX_EVENT_INT0 << 2);
}

static void hex_accept_int(CPUHexagonState *env, int int_num)
{
    CPUState *cs = env_cpu(env);
    HexagonCPU *cpu = env_archcpu(env);
    const int exe_mode = get_exe_mode(env);
    const bool in_wait_mode = exe_mode == HEX_EXE_MODE_WAIT;
    uint32_t elr;

    set_ipend_bit(env, int_num, 0);
    set_iad_bit(env, int_num, 1);
    cs->exception_index = HEX_EVENT_INT0 + int_num;
    env->cause_code = HEX_EVENT_INT0 + int_num;
    clear_pending_locks(env);
    if (in_wait_mode) {
        qemu_log_mask(CPU_LOG_INT,
            "%s: thread " TARGET_FMT_ld " resuming, exiting WAIT mode\n",
            __func__, env->threadId);
        clear_wait_mode(env);
        cs->halted = false;
    } else if (env->k0_lock_state == HEX_LOCK_WAITING) {
        g_assert_not_reached();
    }
    elr = env->gpr[HEX_REG_PC];

    if (int_should_dtg(env, int_num)) {
        int vic_group = int_num - 2;
        uint32_t vid_packed = l2vic_read_vid(cpu->l2vic, vic_group / 2);
        uint32_t vid = extract32(vid_packed,
                                 (vic_group & 1) ? 16 : 0, 16);

        guest_interrupt_entry(env, int_num, vid, elr);
    } else {
        uint32_t evb =
            hexagon_globalreg_read(cpu->globalregs, HEX_SREG_EVB,
                                   env->threadId);

        set_ssr_ex_cause(env, 1, HEX_CAUSE_INT0 | int_num);
        env->cfi_active = 0;
        env->cfi_updated = 0;
        set_elr(env, elr);
        env->gpr[HEX_REG_PC] = evb | (cs->exception_index << 2);
    }
    if (get_ipend(env) == 0) {
        restore_state(env, true);
    }
}


bool hex_check_interrupts(CPUHexagonState *env)
{
    CPUState *cs = env_cpu(env);
    bool int_handled = false;
    int max_ints = 32;
    bool schedcfgen;

    BQL_LOCK_GUARD();

    /* Early exit if nothing pending */
    if (get_ipend(env) == 0) {
        restore_state(env, false);
        return false;
    }
    /* Only check priorities when schedcfgen is set */
    schedcfgen = get_schedcfgen(env);
    for (int i = 0; i < max_ints; i++) {
        if (!get_iad_bit(env, i) && get_ipend_bit(env, i)) {
            bool syscfg_gie, iad, ssr_ie, ssr_ex, imask;

            qemu_log_mask(CPU_LOG_INT,
                          "%s: thread[" TARGET_FMT_ld "] "
                          "pc = 0x" TARGET_FMT_lx
                          " found int %d\n",
                          __func__, env->threadId,
                          env->gpr[HEX_REG_PC], i);
            if (hex_is_qualified_for_int(env, i) &&
                (!schedcfgen || is_lowest_prio(env, i))) {
                qemu_log_mask(CPU_LOG_INT,
                              "%s: thread[" TARGET_FMT_ld "] int %d handled_\n",
                              __func__, env->threadId, i);
                hex_accept_int(env, i);
                int_handled = true;
                break;
            }
            syscfg_gie = get_syscfg_gie(env);
            iad = get_iad_bit(env, i);
            ssr_ie = get_ssr_ie(env);
            ssr_ex = get_ssr_ex(env);
            imask = get_imask_bit(env, i);

            qemu_log_mask(CPU_LOG_INT,
                          "%s: thread[" TARGET_FMT_ld "] "
                          "int %d not handled, qualified: %d, "
                          "schedcfg_en: %d, low prio %d\n",
                          __func__, env->threadId, i,
                          hex_is_qualified_for_int(env, i), schedcfgen,
                          is_lowest_prio(env, i));

            qemu_log_mask(CPU_LOG_INT,
                          "%s: thread[" TARGET_FMT_ld "] "
                          "int %d not handled, GIE %d, iad %d, "
                          "SSR:IE %d, SSR:EX: %d, imask bit %d\n",
                          __func__, env->threadId, i, syscfg_gie, iad, ssr_ie,
                          ssr_ex, imask);
        }
    }

    /*
     * If we didn't handle the interrupt then we won't be able to execute
     * it on this CPU unless something changes in the CPU state.  That
     * includes leaving EX state: hexagon_modify_ssr() raises the
     * interrupt_request bit(s) again when EX is cleared.  Clear the
     * interrupt_request bits while preserving the IPEND bits, and we can
     * re-assert the interrupt_request bit(s) when we execute one of those
     * instructions.
     */
    if (!int_handled) {
        restore_state(env, int_handled);
    } else {
        assert(!cs->halted);
    }

    return int_handled;
}

void hex_clear_interrupts(CPUHexagonState *env, uint32_t mask, uint32_t type)
{
    if (mask == 0) {
        return;
    }

    /*
     * Notify all CPUs that the interrupt has happened
     */
    BQL_LOCK_GUARD();
    clear_ipend(env, mask);
    hex_interrupt_update(env);
}

void hex_raise_interrupts(CPUHexagonState *env, uint32_t mask, uint32_t type)
{
    g_assert(bql_locked());
    if (mask == 0) {
        return;
    }

    /*
     * Notify all CPUs that the interrupt has happened
     */
    set_ipend(env, mask);
    hex_interrupt_update(env);
}

void hex_interrupt_update(CPUHexagonState *env)
{
    CPUState *cs;

    g_assert(bql_locked());
    if (get_ipend(env) != 0) {
        CPU_FOREACH(cs) {
            CPUHexagonState *hex_env = cpu_env(cs);
            const int exe_mode = get_exe_mode(hex_env);
            if (exe_mode != HEX_EXE_MODE_OFF) {
                cpu_interrupt(cs, CPU_INTERRUPT_SWI);
                qemu_cpu_kick(cs);
            }
        }
    }
}

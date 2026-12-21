/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * QEMU LoongArch CPU
 *
 * Copyright (c) 2021 Loongson Technology Corporation Limited
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/qemu-print.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "system/qtest.h"
#include "system/tcg.h"
#include "system/kvm.h"
#include "kvm/kvm_loongarch.h"
#include "hw/core/qdev-properties.h"
#include "exec/translation-block.h"
#include "cpu.h"
#include "cpu-mmu.h"
#include "internals.h"
#include "fpu/softfloat-helpers.h"
#include "csr.h"
#ifndef CONFIG_USER_ONLY
#include "system/reset.h"
#endif
#include "vec.h"
#ifdef CONFIG_KVM
#include <linux/kvm.h>
#endif
#include "tcg/tcg_loongarch.h"
#include "disas/capstone.h"

const char * const regnames[32] = {
    "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
    "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
    "r16", "r17", "r18", "r19", "r20", "r21", "r22", "r23",
    "r24", "r25", "r26", "r27", "r28", "r29", "r30", "r31",
};

const char * const fregnames[32] = {
    "f0", "f1", "f2", "f3", "f4", "f5", "f6", "f7",
    "f8", "f9", "f10", "f11", "f12", "f13", "f14", "f15",
    "f16", "f17", "f18", "f19", "f20", "f21", "f22", "f23",
    "f24", "f25", "f26", "f27", "f28", "f29", "f30", "f31",
};

static void loongarch_cpu_set_pc(CPUState *cs, vaddr value)
{
    set_pc(cpu_env(cs), value);
}

static vaddr loongarch_cpu_get_pc(CPUState *cs)
{
    return cpu_env(cs)->pc;
}

#ifndef CONFIG_USER_ONLY
#include "hw/loongarch/virt.h"

void loongarch_cpu_update_irq(LoongArchCPU *cpu)
{
    CPULoongArchState *env = &cpu->env;
    CPUState *cs = CPU(cpu);
    CPUSysState *sys = env_sys(env);

    if (FIELD_EX64(sys->CSR_ESTAT, CSR_ESTAT, IS)) {
        cpu_interrupt(cs, CPU_INTERRUPT_HARD);
    } else {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
    }
}

static void loongarch_cpu_self_set_irq(CPUState *cs, run_on_cpu_data data)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(cs);
    CPULoongArchState *env = cpu_env(cs);
    CPUSysState *sys = env_sys(env);
    int irq, level;

    irq = data.host_int & ~BIT(31);
    level = (data.host_int >> 31) & 1;
    sys->CSR_ESTAT = deposit64(sys->CSR_ESTAT, irq, 1, level != 0);
    loongarch_cpu_update_irq(cpu);
}

void loongarch_cpu_set_irq(void *opaque, int irq, int level)
{
    LoongArchCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);
    CPULoongArchState *env = &cpu->env;

    if (irq < 0 || irq >= env->irq_nr) {
        return;
    }

    if (kvm_enabled()) {
        kvm_loongarch_set_interrupt(cpu, irq, level);
    } else if (tcg_enabled()) {
        irq |= (level & 1) << 31;
        async_run_on_cpu(cs, loongarch_cpu_self_set_irq,
                         RUN_ON_CPU_HOST_INT(irq));
    }
}

/* Check if there is pending and not masked out interrupt */
bool cpu_loongarch_hw_interrupts_pending(const CPULoongArchState *env)
{
    uint32_t pending;
    uint32_t status;
    const CPUSysState *sys = env_sys(env);

    pending = FIELD_EX64(sys->CSR_ESTAT, CSR_ESTAT, IS);
    status  = FIELD_EX64(sys->CSR_ECFG, CSR_ECFG, LIE);

    return (pending & status) != 0;
}
#endif

#ifndef CONFIG_USER_ONLY
static bool loongarch_cpu_has_work(const CPUState *cs)
{
    bool has_work = false;

    if (cpu_test_interrupt(cs, CPU_INTERRUPT_HARD) &&
        cpu_loongarch_hw_interrupts_pending(cpu_env(cs))) {
        has_work = true;
    }

    return has_work;
}
#endif /* !CONFIG_USER_ONLY */

static void loongarch_la464_init_csr(DeviceState *dev)
{
#ifndef CONFIG_USER_ONLY
    static bool initialized;
    LoongArchCPU *cpu = LOONGARCH_CPU(dev);
    CPULoongArchState *env = &cpu->env;
    CPUSysState *sys = env_sys(env);
    int i, num;
    uint64_t romask;

    if (!initialized) {
        initialized = true;
        num = FIELD_EX64(sys->CSR_PRCFG1, CSR_PRCFG1, SAVE_NUM);
        for (i = num; i < 16; i++) {
            set_csr_flag(LOONGARCH_CSR_SAVE(i), CSRFL_UNUSED);
        }
        set_csr_flag(LOONGARCH_CSR_IMPCTL1, CSRFL_UNUSED);
        set_csr_flag(LOONGARCH_CSR_IMPCTL2, CSRFL_UNUSED);

        for (i = env->perf_event_num; i < MAX_PERF_EVENTS; i++) {
            set_csr_flag(LOONGARCH_CSR_PERFCTRL(i), CSRFL_UNUSED);
            set_csr_flag(LOONGARCH_CSR_PERFCNTR(i), CSRFL_UNUSED);
        }

        if (tcg_enabled()) {
            if (FIELD_EX32(env->cpucfg[2], CPUCFG2, HPTW)) {
                set_csr_wrmask(LOONGARCH_CSR_PWCH, R_CSR_PWCH_HPTW_EN_MASK);
            } else {
                /* Bit P and W is hardware bit with PTE entry */
                romask = R_TLBENTRY_P_MASK | R_TLBENTRY_W_MASK;
                clear_csr_wrmask(LOONGARCH_CSR_TLBELO0, romask);
                clear_csr_wrmask(LOONGARCH_CSR_TLBELO1, romask);
                clear_csr_wrmask(LOONGARCH_CSR_TLBRELO0, romask);
                clear_csr_wrmask(LOONGARCH_CSR_TLBRELO1, romask);
            }
        }
    }
#endif
}

static bool loongarch_get_lsx(Object *obj, Error **errp)
{
    return LOONGARCH_CPU(obj)->lsx != ON_OFF_AUTO_OFF;
}

static void loongarch_set_lsx(Object *obj, bool value, Error **errp)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);
    uint32_t val;

    cpu->lsx = value ? ON_OFF_AUTO_ON : ON_OFF_AUTO_OFF;
    if (cpu->lsx == ON_OFF_AUTO_OFF) {
        cpu->lasx = ON_OFF_AUTO_OFF;
        if (cpu->lasx == ON_OFF_AUTO_ON) {
            error_setg(errp, "Failed to disable LSX since LASX is enabled");
            return;
        }
    }

    if (kvm_enabled()) {
        /* kvm feature detection in function kvm_arch_init_vcpu */
        return;
    }

    /* LSX feature detection in TCG mode */
    val = cpu->env.cpucfg[2];
    if (cpu->lsx == ON_OFF_AUTO_ON) {
        if (FIELD_EX32(val, CPUCFG2, LSX) == 0) {
            error_setg(errp, "Failed to enable LSX in TCG mode");
            return;
        }
    } else {
        cpu->env.cpucfg[2] = FIELD_DP32(val, CPUCFG2, LASX, 0);
        val = cpu->env.cpucfg[2];
    }

    cpu->env.cpucfg[2] = FIELD_DP32(val, CPUCFG2, LSX, value);
}

static bool loongarch_get_lasx(Object *obj, Error **errp)
{
    return LOONGARCH_CPU(obj)->lasx != ON_OFF_AUTO_OFF;
}

static void loongarch_set_lasx(Object *obj, bool value, Error **errp)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);
    uint32_t val;

    cpu->lasx = value ? ON_OFF_AUTO_ON : ON_OFF_AUTO_OFF;
    if ((cpu->lsx == ON_OFF_AUTO_OFF) && (cpu->lasx == ON_OFF_AUTO_ON)) {
        error_setg(errp, "Failed to enable LASX since lSX is disabled");
        return;
    }

    if (kvm_enabled()) {
        /* kvm feature detection in function kvm_arch_init_vcpu */
        return;
    }

    /* LASX feature detection in TCG mode */
    val = cpu->env.cpucfg[2];
    if (cpu->lasx == ON_OFF_AUTO_ON) {
        if (FIELD_EX32(val, CPUCFG2, LASX) == 0) {
            error_setg(errp, "Failed to enable LASX in TCG mode");
            return;
        }
    }

    cpu->env.cpucfg[2] = FIELD_DP32(val, CPUCFG2, LASX, value);
}

static bool loongarch_get_msgint(Object *obj, Error **errp)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);

    return cpu_has_msgint(&cpu->env);
}

static void loongarch_set_msgint(Object *obj, bool value, Error **errp)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);

    cpu->msgint = value ? ON_OFF_AUTO_ON : ON_OFF_AUTO_OFF;

    if (kvm_enabled()) {
        /* kvm feature detection in function kvm_arch_init_vcpu */
        return;
    }

     cpu->env.cpucfg[1] = FIELD_DP32(cpu->env.cpucfg[1], CPUCFG1, MSG_INT, value);
}

static bool loongarch_get_ptw(Object *obj, Error **errp)
{
    return LOONGARCH_CPU(obj)->ptw != ON_OFF_AUTO_OFF;
}

static void loongarch_set_ptw(Object *obj, bool value, Error **errp)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);

    cpu->ptw = value ? ON_OFF_AUTO_ON : ON_OFF_AUTO_OFF;

    if (kvm_enabled()) {
        /* kvm feature detection in function kvm_arch_init_vcpu */
        return;
    }

    cpu->env.cpucfg[2] = FIELD_DP32(cpu->env.cpucfg[2], CPUCFG2, HPTW, value);
}

static void loongarch_cpu_post_init(Object *obj)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);

    cpu->lbt = ON_OFF_AUTO_OFF;
    cpu->pmu = ON_OFF_AUTO_OFF;
    cpu->lsx = ON_OFF_AUTO_AUTO;
    cpu->lasx = ON_OFF_AUTO_AUTO;
    object_property_add_bool(obj, "lsx", loongarch_get_lsx,
                             loongarch_set_lsx);
    object_property_add_bool(obj, "lasx", loongarch_get_lasx,
                             loongarch_set_lasx);
    object_property_add_bool(obj, "msgint", loongarch_get_msgint,
                             loongarch_set_msgint);
    object_property_add_bool(obj, "ptw", loongarch_get_ptw,
                             loongarch_set_ptw);
    /* lbt is enabled only in kvm mode, not supported in tcg mode */

    if (kvm_enabled()) {
        kvm_loongarch_cpu_post_init(cpu);
    }
}

static void loongarch_la464_initfn(Object *obj)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);
    CPULoongArchState *env = &cpu->env;
    CPUSysState *sys;
    uint32_t data = 0, field;
    int i;

    set_sys(env, VM_LEVEL0);
    for (i = 0; i < 21; i++) {
        env->cpucfg[i] = 0x0;
    }

    cpu->dtb_compatible = "loongarch,Loongson-3A5000";
    data = FIELD_DP32(data, CPUCFG0, PRID, 0x10);
    data = FIELD_DP32(data, CPUCFG0, SERID, PRID_SERIES_LA464);
    data = FIELD_DP32(data, CPUCFG0, VENID, PRID_VENDOR_LOONGSON);
    env->cpucfg[0] = data;
    memccpy((void *)&env->vendor_id, CPU_VENDOR_LOONGSON, 0, 8);
    memccpy((void *)&env->cpu_id, CPU_MODEL_3A5000, 0, 8);

    data = 0;
    data = FIELD_DP32(data, CPUCFG1, ARCH, 2);
    data = FIELD_DP32(data, CPUCFG1, PGMMU, 1);
    data = FIELD_DP32(data, CPUCFG1, IOCSR, 1);
    if (kvm_enabled()) {
        /* GPA address width of VM is 47, field value is 47 - 1 */
        field = 0x2e;
    } else {
        field = 0x2f; /* 48 bit - 1 */
    }
    data = FIELD_DP32(data, CPUCFG1, PALEN, field);
    data = FIELD_DP32(data, CPUCFG1, VALEN, 0x2f);
    data = FIELD_DP32(data, CPUCFG1, UAL, 1);
    data = FIELD_DP32(data, CPUCFG1, RI, 1);
    data = FIELD_DP32(data, CPUCFG1, EP, 1);
    data = FIELD_DP32(data, CPUCFG1, RPLV, 1);
    data = FIELD_DP32(data, CPUCFG1, HP, 1);
    data = FIELD_DP32(data, CPUCFG1, CRC, 1);
    env->cpucfg[1] = data;

    data = 0;
    data = FIELD_DP32(data, CPUCFG2, FP, 1);
    data = FIELD_DP32(data, CPUCFG2, FP_SP, 1);
    data = FIELD_DP32(data, CPUCFG2, FP_DP, 1);
    data = FIELD_DP32(data, CPUCFG2, FP_VER, 1);
    data = FIELD_DP32(data, CPUCFG2, LSX, 1),
    data = FIELD_DP32(data, CPUCFG2, LASX, 1),
    data = FIELD_DP32(data, CPUCFG2, LLFTP, 1);
    data = FIELD_DP32(data, CPUCFG2, LLFTP_VER, 1);
    data = FIELD_DP32(data, CPUCFG2, LSPW, 1);
    data = FIELD_DP32(data, CPUCFG2, LAM, 1);
    env->cpucfg[2] = data;

    data = 0;
    data = FIELD_DP32(data, CPUCFG3, CCDMA, 1);
    data = FIELD_DP32(data, CPUCFG3, UCACC, 1);
    data = FIELD_DP32(data, CPUCFG3, LLEXC, 1);
    data = FIELD_DP32(data, CPUCFG3, SCDLY, 1);
    data = FIELD_DP32(data, CPUCFG3, LLDBAR, 1);
    data = FIELD_DP32(data, CPUCFG3, ITLBHMC, 1);
    data = FIELD_DP32(data, CPUCFG3, ICHMC, 1);
    data = FIELD_DP32(data, CPUCFG3, SPW_LVL, 4);
    data = FIELD_DP32(data, CPUCFG3, SPW_HP_HF, 1);
    if (kvm_enabled()) {
        data = FIELD_DP32(data, CPUCFG3, RVA, 1);
        data = FIELD_DP32(data, CPUCFG3, RVAMAX, 7);
    }
    env->cpucfg[3] = data;

    env->cpucfg[4] = 100 * 1000 * 1000; /* Crystal frequency */

    data = 0;
    data = FIELD_DP32(data, CPUCFG5, CC_MUL, 1);
    data = FIELD_DP32(data, CPUCFG5, CC_DIV, 1);
    env->cpucfg[5] = data;

    data = 0;
    data = FIELD_DP32(data, CPUCFG16, L1_IUPRE, 1);
    data = FIELD_DP32(data, CPUCFG16, L1_DPRE, 1);
    data = FIELD_DP32(data, CPUCFG16, L2_IUPRE, 1);
    data = FIELD_DP32(data, CPUCFG16, L2_IUUNIFY, 1);
    data = FIELD_DP32(data, CPUCFG16, L2_IUPRIV, 1);
    data = FIELD_DP32(data, CPUCFG16, L3_IUPRE, 1);
    data = FIELD_DP32(data, CPUCFG16, L3_IUUNIFY, 1);
    data = FIELD_DP32(data, CPUCFG16, L3_IUINCL, 1);
    env->cpucfg[16] = data;

    data = 0;
    data = FIELD_DP32(data, CPUCFG17, L1IU_WAYS, 3);
    data = FIELD_DP32(data, CPUCFG17, L1IU_SETS, 8);
    data = FIELD_DP32(data, CPUCFG17, L1IU_SIZE, 6);
    env->cpucfg[17] = data;

    data = 0;
    data = FIELD_DP32(data, CPUCFG18, L1D_WAYS, 3);
    data = FIELD_DP32(data, CPUCFG18, L1D_SETS, 8);
    data = FIELD_DP32(data, CPUCFG18, L1D_SIZE, 6);
    env->cpucfg[18] = data;

    data = 0;
    data = FIELD_DP32(data, CPUCFG19, L2IU_WAYS, 15);
    data = FIELD_DP32(data, CPUCFG19, L2IU_SETS, 8);
    data = FIELD_DP32(data, CPUCFG19, L2IU_SIZE, 6);
    env->cpucfg[19] = data;

    data = 0;
    data = FIELD_DP32(data, CPUCFG20, L3IU_WAYS, 15);
    data = FIELD_DP32(data, CPUCFG20, L3IU_SETS, 14);
    data = FIELD_DP32(data, CPUCFG20, L3IU_SIZE, 6);
    env->cpucfg[20] = data;

    sys = env_sys(env);
    sys->CSR_ASID = FIELD_DP64(0, CSR_ASID, ASIDBITS, 0xa);

    sys->CSR_PRCFG1 = FIELD_DP64(sys->CSR_PRCFG1, CSR_PRCFG1, SAVE_NUM, 8);
    sys->CSR_PRCFG1 = FIELD_DP64(sys->CSR_PRCFG1, CSR_PRCFG1, TIMER_BITS, 0x2f);
    sys->CSR_PRCFG1 = FIELD_DP64(sys->CSR_PRCFG1, CSR_PRCFG1, VSMAX, 7);

    sys->CSR_PRCFG2 = 0x3ffff000;

    sys->CSR_PRCFG3 = FIELD_DP64(sys->CSR_PRCFG3, CSR_PRCFG3, TLB_TYPE, 2);
    sys->CSR_PRCFG3 = FIELD_DP64(sys->CSR_PRCFG3, CSR_PRCFG3, MTLB_ENTRY, 63);
    sys->CSR_PRCFG3 = FIELD_DP64(sys->CSR_PRCFG3, CSR_PRCFG3, STLB_WAYS, 7);
    sys->CSR_PRCFG3 = FIELD_DP64(sys->CSR_PRCFG3, CSR_PRCFG3, STLB_SETS, 8);

    cpu->msgint = ON_OFF_AUTO_OFF;
    cpu->ptw = ON_OFF_AUTO_OFF;
    loongarch_cpu_post_init(obj);
}

static void loongarch_la132_initfn(Object *obj)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);
    CPULoongArchState *env = &cpu->env;
    uint32_t data = 0;
    int i;

    set_sys(env, VM_LEVEL0);
    for (i = 0; i < 21; i++) {
        env->cpucfg[i] = 0x0;
    }

    cpu->dtb_compatible = "loongarch,Loongson-1C103";
    data = FIELD_DP32(data, CPUCFG0, PRID, 0x42);
    data = FIELD_DP32(data, CPUCFG0, SERID, PRID_SERIES_LA132);
    data = FIELD_DP32(data, CPUCFG0, VENID, PRID_VENDOR_LOONGSON);
    env->cpucfg[0] = data;
    memccpy((void *)&env->vendor_id, CPU_VENDOR_LOONGSON, 0, 8);
    memccpy((void *)&env->cpu_id, CPU_MODEL_1C101, 0, 8);

    data = 0;
    data = FIELD_DP32(data, CPUCFG1, ARCH, 1); /* LA32 */
    data = FIELD_DP32(data, CPUCFG1, PGMMU, 1);
    data = FIELD_DP32(data, CPUCFG1, IOCSR, 1);
    data = FIELD_DP32(data, CPUCFG1, PALEN, 0x1f); /* 32 bits */
    data = FIELD_DP32(data, CPUCFG1, VALEN, 0x1f); /* 32 bits */
    data = FIELD_DP32(data, CPUCFG1, UAL, 1);
    data = FIELD_DP32(data, CPUCFG1, RI, 0);
    data = FIELD_DP32(data, CPUCFG1, EP, 0);
    data = FIELD_DP32(data, CPUCFG1, RPLV, 0);
    data = FIELD_DP32(data, CPUCFG1, HP, 1);
    data = FIELD_DP32(data, CPUCFG1, CRC, 1);
    env->cpucfg[1] = data;
    cpu->msgint = ON_OFF_AUTO_OFF;
    cpu->ptw = ON_OFF_AUTO_OFF;
}

static void loongarch_la664_initfn(Object *obj)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);
    uint32_t data;

    loongarch_la464_initfn(obj);

    data = FIELD_DP32(cpu->env.cpucfg[0], CPUCFG0, PRID, 0);
    cpu->env.cpucfg[0] = FIELD_DP32(data, CPUCFG0, SERID, PRID_SERIES_LA664);
    memccpy(&cpu->env.cpu_id, CPU_MODEL_3A6000, 0, 8);

    cpu->env.cpucfg[2] = FIELD_DP32(cpu->env.cpucfg[2], CPUCFG2, HPTW, 1);
    cpu->ptw = ON_OFF_AUTO_AUTO;
    cpu->env.cpucfg[1] = FIELD_DP32(cpu->env.cpucfg[1], CPUCFG1, MSG_INT, 1);
    cpu->msgint = ON_OFF_AUTO_AUTO;

    /* Enable LA v1.1 instructions */
    data = cpu->env.cpucfg[2];
    data = FIELD_DP32(data, CPUCFG2, FRECIPE, 1);
    data = FIELD_DP32(data, CPUCFG2, LAM_BH, 1);
    data = FIELD_DP32(data, CPUCFG2, LAMCAS, 1);
    data = FIELD_DP32(data, CPUCFG2, LLACQ_SCREL, 1);
    data = FIELD_DP32(data, CPUCFG2, SCQ, 1);
    cpu->env.cpucfg[2] = data;

    data = cpu->env.cpucfg[3];
    data = FIELD_DP32(data, CPUCFG3, DBAR_HINTS, 1);
    cpu->env.cpucfg[3] = data;
}

static void loongarch_max_initfn(Object *obj)
{
    /* '-cpu max': use it for max supported CPU features */
    loongarch_la664_initfn(obj);
}

#if defined(CONFIG_KVM)
static int read_cpuinfo(const char *field, char *value, int len)
{
    FILE *f;
    int ret = -1;
    int field_len = strlen(field);
    char line[512];

    f = fopen("/proc/cpuinfo", "r");
    if (!f) {
        return -1;
    }

    do {
        if (!fgets(line, sizeof(line), f)) {
            break;
        }
        if (!strncmp(line, field, field_len)) {
            strncpy(value, line, len);
            ret = 0;
            break;
        }
    } while (*line);

    fclose(f);

    return ret;
}

static uint64_t get_host_cpu_model(void)
{
    char line[512];
    char *ns;
    static uint64_t cpuid;

    if (cpuid) {
        return cpuid;
    }

    if (read_cpuinfo("Model Name", line, sizeof(line))) {
        return 0;
    }

    ns = strchr(line, ':');
    if (!ns) {
        return 0;
    }

    ns = strstr(ns, "Loongson-");
    if (!ns) {
        return 0;
    }

    ns += strlen("Loongson-");
    memccpy((void *)&cpuid, ns, 0, 8);
    return cpuid;
}

static uint32_t get_host_cpucfg(int number)
{
    unsigned int data = 0;

#ifdef __loongarch__
    asm volatile("cpucfg %[val], %[reg]"
                 : [val] "=r" (data)
                 : [reg] "r" (number)
                 : "memory");
#endif

    return data;
}

static void loongarch_host_initfn(Object *obj)
{
    uint32_t data, cpucfg, field;
    uint64_t cpuid;
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);

    loongarch_max_initfn(obj);
    data = get_host_cpucfg(0);
    if (data) {
        cpu->env.cpucfg[0] = data;
    }

   /*
    * There is no exception in KVM hypervisor when these intructions are
    * executed if HW support, KVM hypervisor cannot control this.
    *
    * Set cpucfg bits which cannot be controlled by KVM hypervisor.
    */
    data = get_host_cpucfg(2);
    cpucfg = cpu->env.cpucfg[2];
    field = FIELD_EX32(data, CPUCFG2, FRECIPE);
    cpucfg = FIELD_DP32(cpucfg, CPUCFG2, FRECIPE, field);
    field = FIELD_EX32(data, CPUCFG2, DIV32);
    cpucfg = FIELD_DP32(cpucfg, CPUCFG2, DIV32, field);
    field = FIELD_EX32(data, CPUCFG2, LAM_BH);
    cpucfg = FIELD_DP32(cpucfg, CPUCFG2, LAM_BH, field);
    field = FIELD_EX32(data, CPUCFG2, LAMCAS);
    cpucfg = FIELD_DP32(cpucfg, CPUCFG2, LAMCAS, field);
    field = FIELD_EX32(data, CPUCFG2, LLACQ_SCREL);
    cpucfg = FIELD_DP32(cpucfg, CPUCFG2, LLACQ_SCREL, field);
    field = FIELD_EX32(data, CPUCFG2, SCQ);
    cpucfg = FIELD_DP32(cpucfg, CPUCFG2, SCQ, field);
    cpu->env.cpucfg[2] = cpucfg;

    data = get_host_cpucfg(3);
    cpucfg = cpu->env.cpucfg[3];
    field = FIELD_EX32(data, CPUCFG3, DBAR_HINTS);
    cpucfg = FIELD_DP32(cpucfg, CPUCFG3, DBAR_HINTS, field);
    field = FIELD_EX32(data, CPUCFG3, ALDORDER_STA);
    cpucfg = FIELD_DP32(cpucfg, CPUCFG3, ALDORDER_STA, field);
    field = FIELD_EX32(data, CPUCFG3, ASTORDER_STA);
    cpucfg = FIELD_DP32(cpucfg, CPUCFG3, ASTORDER_STA, field);
    field = FIELD_EX32(data, CPUCFG3, SLDORDER_STA);
    cpucfg = FIELD_DP32(cpucfg, CPUCFG3, SLDORDER_STA, field);
    cpu->env.cpucfg[3] = cpucfg;

    cpuid = get_host_cpu_model();
    if (cpuid) {
        cpu->env.cpu_id = cpuid;
    }
}
#endif

static void loongarch_cpu_reset_hold(Object *obj, ResetType type)
{
    uint8_t tlb_ps;
    CPUState *cs = CPU(obj);
    LoongArchCPUClass *lacc = LOONGARCH_CPU_GET_CLASS(obj);
    CPULoongArchState *env = cpu_env(cs);
    CPUSysState *sys = env_sys(env);

    if (lacc->parent_phases.hold) {
        lacc->parent_phases.hold(obj, type);
    }

    /*
     * Workaround for edk2-stable202408, CSR PGD register is set only if
     * its value is equal to zero for boot cpu, it causes reboot issue.
     */
    memset(env, 0, offsetof(CPULoongArchState, end_reset_fields));
    memset(sys, 0, offsetof(CPUSysState, end_reset_fields));

#ifdef CONFIG_TCG
    env->fcsr0_mask = FCSR0_M1 | FCSR0_M2 | FCSR0_M3;

    if (is_la64(env)) {
        env->hw_pte_mask = MAKE_64BIT_MASK(0, 9) |
                           R_TLBENTRY_64_PPN_MASK |
                           R_TLBENTRY_64_NR_MASK |
                           R_TLBENTRY_64_NX_MASK |
                           R_TLBENTRY_64_RPLV_MASK;
    } else {
        env->hw_pte_mask = MAKE_64BIT_MASK(0, 9) |
                           R_TLBENTRY_32_PPN_MASK;
    }
#endif

    sys->CSR_CRMD = FIELD_DP64(sys->CSR_CRMD, CSR_CRMD, DA, 1);
    sys->CSR_CPUID = cs->cpu_index;
    sys->CSR_TID = cs->cpu_index;

    /* set CSR_PWCL.PTBASE and CSR_STLBPS.PS bits from CSR_PRCFG2 */
    if (sys->CSR_PRCFG2 == 0) {
        sys->CSR_PRCFG2 = 0x3fffff000;
    }
    tlb_ps = ctz32(sys->CSR_PRCFG2);
    sys->CSR_STLBPS = FIELD_DP64(sys->CSR_STLBPS, CSR_STLBPS, PS, tlb_ps);
    sys->CSR_PWCL = FIELD_DP64(sys->CSR_PWCL, CSR_PWCL, PTBASE, tlb_ps);

#ifndef CONFIG_USER_ONLY
    env->pc = 0x1c000000;
    if (kvm_enabled()) {
        kvm_arch_reset_vcpu(cs);
    }
#endif

#ifdef CONFIG_TCG
    restore_fp_status(env);
#endif
    cs->exception_index = -1;
}

static void loongarch_cpu_disas_set_info(const CPUState *cs,
                                         disassemble_info *info)
{
    CPULoongArchState *env = cpu_env((CPUState *)cs);

    info->endian = BFD_ENDIAN_LITTLE;
    info->print_insn = print_insn_loongarch;

    info->cap_arch = CS_ARCH_LOONGARCH;
    info->cap_insn_unit = 4;
    info->cap_insn_split = 4;
    info->cap_mode = is_la64(env) ? CS_MODE_LOONGARCH64 : CS_MODE_LOONGARCH32;
}

static void loongarch_cpu_realizefn(DeviceState *dev, Error **errp)
{
    CPUState *cs = CPU(dev);
    LoongArchCPUClass *lacc = LOONGARCH_CPU_GET_CLASS(dev);
    Error *local_err = NULL;

    cpu_common_realize(cs, &local_err);
    if (local_err != NULL) {
        error_propagate(errp, local_err);
        return;
    }

    loongarch_cpu_register_gdb_regs_for_features(cs);

    qemu_init_vcpu(cs);
    cpu_reset(cs);
    loongarch_la464_init_csr(dev);

    lacc->parent_realize(dev, errp);
}

static void loongarch_cpu_unrealizefn(DeviceState *dev)
{
    LoongArchCPUClass *lacc = LOONGARCH_CPU_GET_CLASS(dev);

#ifndef CONFIG_USER_ONLY
    cpu_remove_sync(CPU(dev));
#endif

    lacc->parent_unrealize(dev);
}

static void loongarch_cpu_init(Object *obj)
{
#ifndef CONFIG_USER_ONLY
    LoongArchCPU *cpu = LOONGARCH_CPU(obj);
    CPULoongArchState *env = &cpu->env;
#ifdef CONFIG_TCG
    CPUTimerState *timer;
#endif

    env->irq_nr = N_IRQS;
    qdev_init_gpio_in(DEVICE(cpu), loongarch_cpu_set_irq, env->irq_nr);
#ifdef CONFIG_TCG
    timer = env_timer(env);
    timer->irq = IRQ_TIMER;
    timer->cs  = CPU(obj);
    timer_init_ns(&timer->timer, QEMU_CLOCK_VIRTUAL,
                  &cpu_loongarch_timer_cb, timer);
#endif
#endif
}

static ObjectClass *loongarch_cpu_class_by_name(const char *cpu_model)
{
    ObjectClass *oc;

    oc = object_class_by_name(cpu_model);
    if (!oc) {
        g_autofree char *typename
            = g_strdup_printf(LOONGARCH_CPU_TYPE_NAME("%s"), cpu_model);
        oc = object_class_by_name(typename);
    }

    return oc;
}

static void loongarch_cpu_dump_csr(CPUState *cs, FILE *f)
{
#ifndef CONFIG_USER_ONLY
    CPULoongArchState *env = cpu_env(cs);
    const CSRInfo *csr_info;
    int64_t *addr;
    int i, j, len, col = 0;

    qemu_fprintf(f, "\n");

    /* Dump all generic CSR register */
    for (i = 0; i < LOONGARCH_CSR_MAX; i++) {
        csr_info = get_csr(i);
        if (!csr_info || (csr_info->flags & CSRFL_UNUSED)) {
            if (i == (col + 3)) {
                qemu_fprintf(f, "\n");
            }

            continue;
        }

        if ((i >  (col + 3)) || (i == col)) {
            col = i & ~3;
            qemu_fprintf(f, " CSR%03d:", col);
        }

        addr = (void *)env + get_csr_offset(csr_info, 0);
        qemu_fprintf(f, " %s ", csr_info->name);
        len = strlen(csr_info->name);
        for (; len < 6; len++) {
            qemu_fprintf(f, " ");
        }

        qemu_fprintf(f, "%" PRIx64, *addr);
        j = find_last_bit((void *)addr, BITS_PER_LONG) & (BITS_PER_LONG - 1);
        len += j / 4 + 1;
        for (; len < 22; len++) {
                qemu_fprintf(f, " ");
        }

        if (i == (col + 3)) {
            qemu_fprintf(f, "\n");
        }
    }
    qemu_fprintf(f, "\n");
#endif
}

static void loongarch_cpu_dump_state(CPUState *cs, FILE *f, int flags)
{
    CPULoongArchState *env = cpu_env(cs);
    int i;

    qemu_fprintf(f, " PC=%016" PRIx64 " ", env->pc);
    qemu_fprintf(f, " FCSR0 0x%08x\n", env->fcsr0);

    /* gpr */
    for (i = 0; i < 32; i++) {
        if ((i & 3) == 0) {
            qemu_fprintf(f, " GPR%02d:", i);
        }
        qemu_fprintf(f, " %s %016" PRIx64, regnames[i], env->gpr[i]);
        if ((i & 3) == 3) {
            qemu_fprintf(f, "\n");
        }
    }

    /* csr */
    loongarch_cpu_dump_csr(cs, f);

    /* fpr */
    if (flags & CPU_DUMP_FPU) {
        for (i = 0; i < 32; i++) {
            qemu_fprintf(f, " %s %016" PRIx64, fregnames[i], env->fpr[i].vreg.D(0));
            if ((i & 3) == 3) {
                qemu_fprintf(f, "\n");
            }
        }
    }
}

static const struct {
    int32_t exccode;
    const char * const name;
} excp_names[] = {
    {EXCCODE_INT, "Interrupt"},
    {EXCCODE_PIL, "Page invalid exception for load"},
    {EXCCODE_PIS, "Page invalid exception for store"},
    {EXCCODE_PIF, "Page invalid exception for fetch"},
    {EXCCODE_PME, "Page modified exception"},
    {EXCCODE_PNR, "Page Not Readable exception"},
    {EXCCODE_PNX, "Page Not Executable exception"},
    {EXCCODE_PPI, "Page Privilege error"},
    {EXCCODE_ADEF, "Address error for instruction fetch"},
    {EXCCODE_ADEM, "Address error for Memory access"},
    {EXCCODE_SYS, "Syscall"},
    {EXCCODE_BRK, "Break"},
    {EXCCODE_INE, "Instruction Non-Existent"},
    {EXCCODE_IPE, "Instruction privilege error"},
    {EXCCODE_FPD, "Floating Point Disabled"},
    {EXCCODE_FPE, "Floating Point Exception"},
    {EXCCODE_DBP, "Debug breakpoint"},
    {EXCCODE_BCE, "Bound Check Exception"},
    {EXCCODE_SXD, "128 bit vector instructions Disable exception"},
    {EXCCODE_ASXD, "256 bit vector instructions Disable exception"},
    {EXCP_HLT, "EXCP_HLT"},
};

const char *loongarch_exception_name(int exception)
{
    for (size_t i = 0; i < ARRAY_SIZE(excp_names); i++) {
        if (excp_names[i].exccode == exception) {
            return excp_names[i].name;
        }
    }
    return "unknown";
}

#ifndef CONFIG_USER_ONLY
#include "hw/core/sysemu-cpu-ops.h"

static const struct SysemuCPUOps loongarch_sysemu_ops = {
    .has_work = loongarch_cpu_has_work,
    .write_elf64_note = loongarch_cpu_write_elf64_note,
    .get_dump_info = loongarch_get_dump_info,
    .get_note_size = loongarch_get_note_size,
    .translate_for_debug = loongarch_cpu_translate_for_debug,
};

static int64_t loongarch_cpu_get_arch_id(CPUState *cs)
{
    LoongArchCPU *cpu = LOONGARCH_CPU(cs);

    return cpu->phy_id;
}
#endif

static const Property loongarch_cpu_properties[] = {
    DEFINE_PROP_INT32("socket-id", LoongArchCPU, socket_id, 0),
    DEFINE_PROP_INT32("core-id", LoongArchCPU, core_id, 0),
    DEFINE_PROP_INT32("thread-id", LoongArchCPU, thread_id, 0),
    DEFINE_PROP_INT32("node-id", LoongArchCPU, node_id, CPU_UNSET_NUMA_NODE_ID),
};

static void loongarch_cpu_class_init(ObjectClass *c, const void *data)
{
    LoongArchCPUClass *lacc = LOONGARCH_CPU_CLASS(c);
    CPUClass *cc = CPU_CLASS(c);
    DeviceClass *dc = DEVICE_CLASS(c);
    ResettableClass *rc = RESETTABLE_CLASS(c);

    device_class_set_props(dc, loongarch_cpu_properties);
    device_class_set_parent_realize(dc, loongarch_cpu_realizefn,
                                    &lacc->parent_realize);
    device_class_set_parent_unrealize(dc, loongarch_cpu_unrealizefn,
                                      &lacc->parent_unrealize);
    resettable_class_set_parent_phases(rc, NULL, loongarch_cpu_reset_hold, NULL,
                                       &lacc->parent_phases);

    cc->class_by_name = loongarch_cpu_class_by_name;
    cc->exception_name = loongarch_exception_name;
    cc->dump_state = loongarch_cpu_dump_state;
    cc->set_pc = loongarch_cpu_set_pc;
    cc->get_pc = loongarch_cpu_get_pc;
#ifndef CONFIG_USER_ONLY
    cc->get_arch_id = loongarch_cpu_get_arch_id;
    dc->vmsd = &vmstate_loongarch_cpu;
    cc->sysemu_ops = &loongarch_sysemu_ops;
#endif
    cc->disas_set_info = loongarch_cpu_disas_set_info;
    cc->gdb_read_register = loongarch_cpu_gdb_read_register;
    cc->gdb_write_register = loongarch_cpu_gdb_write_register;
    cc->gdb_stop_before_watchpoint = true;

#ifdef CONFIG_TCG
    cc->tcg_ops = &loongarch_tcg_ops;
#endif
    dc->user_creatable = true;
}

static const gchar *loongarch32_gdb_arch_name(CPUState *cs)
{
    return "loongarch32";
}

static void loongarch32_cpu_class_init(ObjectClass *c, const void *data)
{
    CPUClass *cc = CPU_CLASS(c);

    cc->gdb_core_xml_file = "loongarch-base32.xml";
    cc->gdb_arch_name = loongarch32_gdb_arch_name;
}

static const gchar *loongarch64_gdb_arch_name(CPUState *cs)
{
    return "loongarch64";
}

static void loongarch64_cpu_class_init(ObjectClass *c, const void *data)
{
    CPUClass *cc = CPU_CLASS(c);

    cc->gdb_core_xml_file = "loongarch-base64.xml";
    cc->gdb_arch_name = loongarch64_gdb_arch_name;
}

#define DEFINE_LOONGARCH_CPU_TYPE(size, model, initfn) \
    { \
        .parent = TYPE_LOONGARCH##size##_CPU, \
        .instance_init = initfn, \
        .name = LOONGARCH_CPU_TYPE_NAME(model), \
    }

static const TypeInfo loongarch_cpu_type_infos[] = {
    {
        .name = TYPE_LOONGARCH_CPU,
        .parent = TYPE_CPU,
        .instance_size = sizeof(LoongArchCPU),
        .instance_align = __alignof(LoongArchCPU),
        .instance_init = loongarch_cpu_init,

        .abstract = true,
        .class_size = sizeof(LoongArchCPUClass),
        .class_init = loongarch_cpu_class_init,
    },
    {
        .name = TYPE_LOONGARCH32_CPU,
        .parent = TYPE_LOONGARCH_CPU,

        .abstract = true,
        .class_init = loongarch32_cpu_class_init,
    },
    {
        .name = TYPE_LOONGARCH64_CPU,
        .parent = TYPE_LOONGARCH_CPU,

        .abstract = true,
        .class_init = loongarch64_cpu_class_init,
    },

    DEFINE_LOONGARCH_CPU_TYPE(64, "la664", loongarch_la664_initfn),
    DEFINE_LOONGARCH_CPU_TYPE(64, "la464", loongarch_la464_initfn),
    DEFINE_LOONGARCH_CPU_TYPE(32, "la132", loongarch_la132_initfn),
    DEFINE_LOONGARCH_CPU_TYPE(64, "max", loongarch_max_initfn),
#if defined(CONFIG_KVM)
    DEFINE_LOONGARCH_CPU_TYPE(64, "host", loongarch_host_initfn),
#endif
};

DEFINE_TYPES(loongarch_cpu_type_infos)

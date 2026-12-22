/*
 * RISC-V VMState Description
 *
 * Copyright (c) 2020 Huawei Technologies Co., Ltd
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
#include "cpu.h"
#include "qemu/error-report.h"
#include "system/kvm.h"
#include "system/tcg.h"
#include "migration/cpu.h"
#include "exec/icount.h"
#include "target/riscv/tcg/debug.h"
#ifdef CONFIG_KVM
#include "kvm/kvm_riscv.h"
#endif

static bool pmp_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;

    if (kvm_enabled()) {
        return false;
    }

    return tcg_enabled() && cpu->cfg.pmp;
}

static int pmp_post_load(void *opaque, int version_id)
{
#ifdef CONFIG_TCG
    RISCVCPU *cpu = opaque;
    CPURISCVState *env = &cpu->env;
    uint8_t pmp_regions = riscv_cpu_cfg(env)->pmp_regions;

    for (int i = 0; i < pmp_regions; i++) {
        pmp_update_rule_addr(env, i);
    }
    pmp_update_rule_nums(env);
#endif
    return 0;
}

static const VMStateDescription vmstate_pmp_entry = {
    .name = "cpu/pmp/entry",
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(addr_reg, pmp_entry_t),
        VMSTATE_UINT8(cfg_reg, pmp_entry_t),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_pmp = {
    .name = "cpu/pmp",
    .version_id = 2,
    .minimum_version_id = 2,
    .needed = pmp_needed,
    .post_load = pmp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(env.pmp_state.pmp, RISCVCPU, MAX_RISCV_PMPS,
                             0, vmstate_pmp_entry, pmp_entry_t),
        VMSTATE_END_OF_LIST()
    }
};

static bool hyper_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;
    CPURISCVState *env = &cpu->env;

    return riscv_has_ext(env, RVH);
}

static const VMStateDescription vmstate_hyper = {
    .name = "cpu/hyper",
    .version_id = 5,
    .minimum_version_id = 5,
    .needed = hyper_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(env.hstatus, RISCVCPU),
        VMSTATE_UINT64(env.hedeleg, RISCVCPU),
        VMSTATE_UINT64(env.hideleg, RISCVCPU),
        VMSTATE_UINT32(env.hcounteren, RISCVCPU),
        VMSTATE_UINT64(env.htval, RISCVCPU),
        VMSTATE_UINT64(env.htinst, RISCVCPU),
        VMSTATE_UINT64(env.hgatp, RISCVCPU),
        VMSTATE_UINT64(env.hgeie, RISCVCPU),
        VMSTATE_UINT64(env.hgeip, RISCVCPU),
        VMSTATE_UINT64(env.hvien, RISCVCPU),
        VMSTATE_UINT64(env.hvip, RISCVCPU),
        VMSTATE_UINT64(env.htimedelta, RISCVCPU),
        VMSTATE_UINT64(env.vstimecmp, RISCVCPU),

        VMSTATE_UINT32(env.hvictl, RISCVCPU),
        VMSTATE_UINT8_ARRAY(env.hviprio, RISCVCPU, 64),

        VMSTATE_UINT64(env.vsstatus, RISCVCPU),
        VMSTATE_UINT64(env.vstvec, RISCVCPU),
        VMSTATE_UINT64(env.vsscratch, RISCVCPU),
        VMSTATE_UINT64(env.vsepc, RISCVCPU),
        VMSTATE_UINT64(env.vscause, RISCVCPU),
        VMSTATE_UINT64(env.vstval, RISCVCPU),
        VMSTATE_UINT64(env.vsatp, RISCVCPU),
        VMSTATE_UINT16(env.vsiselect, RISCVCPU),
        VMSTATE_UINT64(env.vsie, RISCVCPU),

        VMSTATE_UINT64(env.mtval2, RISCVCPU),
        VMSTATE_UINT64(env.mtinst, RISCVCPU),

        VMSTATE_UINT64(env.stvec_hs, RISCVCPU),
        VMSTATE_UINT64(env.sscratch_hs, RISCVCPU),
        VMSTATE_UINT64(env.sepc_hs, RISCVCPU),
        VMSTATE_UINT64(env.scause_hs, RISCVCPU),
        VMSTATE_UINT64(env.stval_hs, RISCVCPU),
        VMSTATE_UINT64(env.satp_hs, RISCVCPU),
        VMSTATE_UINT64(env.mstatus_hs, RISCVCPU),

        VMSTATE_END_OF_LIST()
    }
};

static bool vector_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;
    CPURISCVState *env = &cpu->env;

    return kvm_enabled() ? riscv_has_ext(env, RVV) :
                           riscv_cpu_cfg(env)->ext_zve32x;
}

static const VMStateDescription vmstate_vector = {
    .name = "cpu/vector",
    .version_id = 3,
    .minimum_version_id = 3,
    .needed = vector_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(env.vreg, RISCVCPU, 32 * RV_VLEN_MAX / 64),
        VMSTATE_UINT64(env.vtype, RISCVCPU),
        VMSTATE_UINT32(env.vl, RISCVCPU),
        VMSTATE_UINT32(env.vstart, RISCVCPU),
        VMSTATE_UINT8(env.vxrm, RISCVCPU),
        VMSTATE_UINT8(env.vxsat, RISCVCPU),
        VMSTATE_BOOL(env.vill, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool pointermasking_needed(void *opaque)
{
    return false;
}

static const VMStateDescription vmstate_pointermasking = {
    .name = "cpu/pointer_masking",
    .version_id = 2,
    .minimum_version_id = 2,
    .needed = pointermasking_needed,
    .fields = (const VMStateField[]) {

        VMSTATE_END_OF_LIST()
    }
};

static bool rv128_needed(void *opaque)
{
    RISCVCPUClass *mcc = RISCV_CPU_GET_CLASS(opaque);

    return mcc->def->misa_mxl_max == MXL_RV128;
}

static const VMStateDescription vmstate_rv128 = {
    .name = "cpu/rv128",
    .version_id = 2,
    .minimum_version_id = 2,
    .needed = rv128_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(env.gprh, RISCVCPU, 32),
        VMSTATE_UINT64(env.mscratchh, RISCVCPU),
        VMSTATE_UINT64(env.sscratchh, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

#ifdef CONFIG_KVM
static bool kvm_timer_frequency_needed(void *opaque)
{
    return kvm_enabled();
}

static int kvm_timer_frequency_post_load(void *opaque, int version_id)
{
    RISCVCPU *cpu = opaque;

    if (!kvm_enabled()) {
        return -ENOTSUP;
    }

    cpu->env.kvm_timer_frequency_loaded = true;
    return kvm_riscv_check_timer_frequency(cpu);
}

static const VMStateDescription vmstate_kvm_timer_frequency = {
    .name = "cpu/kvm-timer-frequency",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = kvm_timer_frequency_needed,
    .post_load = kvm_timer_frequency_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(env.kvm_timer_frequency, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool kvm_fcsr_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;
    CPURISCVState *env = &cpu->env;

    return kvm_enabled() &&
           (riscv_has_ext(env, RVF) || riscv_has_ext(env, RVD));
}

static int kvm_fcsr_post_load(void *opaque, int version_id)
{
    return kvm_enabled() ? 0 : -ENOTSUP;
}

static const VMStateDescription vmstate_kvm_fcsr = {
    .name = "cpu/kvm-fcsr",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = kvm_fcsr_needed,
    .post_load = kvm_fcsr_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.kvm_fcsr, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool kvmtimer_needed(void *opaque)
{
    return kvm_enabled();
}

static int cpu_kvmtimer_post_load(void *opaque, int version_id)
{
    RISCVCPU *cpu = opaque;
    CPURISCVState *env = &cpu->env;

    env->kvm_timer_dirty = true;
    return 0;
}

static const VMStateDescription vmstate_kvmtimer = {
    .name = "cpu/kvmtimer",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = kvmtimer_needed,
    .post_load = cpu_kvmtimer_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(env.kvm_timer_time, RISCVCPU),
        VMSTATE_UINT64(env.kvm_timer_compare, RISCVCPU),
        VMSTATE_UINT64(env.kvm_timer_state, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

static int riscv_cpu_kvm_pre_load(void *opaque)
{
    RISCVCPU *cpu = opaque;

    cpu->env.kvm_timer_frequency_loaded = false;
    cpu->env.kvm_mp_state_loaded = false;
    return 0;
}

static bool kvm_mp_state_needed(void *opaque)
{
    return kvm_enabled() && kvm_riscv_has_mp_state();
}

static int kvm_mp_state_post_load(void *opaque, int version_id)
{
    RISCVCPU *cpu = opaque;
    CPURISCVState *env = &cpu->env;

    if (!kvm_enabled() || !kvm_riscv_has_mp_state()) {
        return -ENOTSUP;
    }

    env->kvm_mp_state_loaded = true;
    return 0;
}

static const VMStateDescription vmstate_kvm_mp_state = {
    .name = "cpu/kvm-mp-state",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = kvm_mp_state_needed,
    .post_load = kvm_mp_state_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.kvm_mp_state, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool kvm_sbi_state_needed(void *opaque)
{
    return kvm_enabled() && kvm_riscv_has_sbi_sta_state();
}

static const VMStateDescription vmstate_kvm_sbi_state = {
    .name = "cpu/kvm-sbi-state",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = kvm_sbi_state_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(env.kvm_sbi_sta.shmem_lo, RISCVCPU),
        VMSTATE_UINT64(env.kvm_sbi_sta.shmem_hi, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};
#endif

static bool debug_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;

    return tcg_enabled() && (cpu->cfg.debug || cpu->cfg.ext_sdtrig);
}

static bool sdext_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;

    return cpu->cfg.ext_sdext;
}

static int debug_post_load(void *opaque, int version_id)
{
    RISCVCPU *cpu = opaque;
    CPURISCVState *env = &cpu->env;

    if (icount_enabled()) {
        env->itrigger_enabled = riscv_itrigger_enabled(env);
    }

    return 0;
}

static const VMStateDescription vmstate_debug = {
    .name = "cpu/debug",
    .version_id = 4,
    .minimum_version_id = 4,
    .needed = debug_needed,
    .post_load = debug_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(env.mcontext, RISCVCPU),
        VMSTATE_UINT8(env.trigger_cur, RISCVCPU),
        VMSTATE_VARRAY_UINT32(env.tdata1, RISCVCPU,
                              env.num_triggers, 0,
                              vmstate_info_uint64, uint64_t),
        VMSTATE_VARRAY_UINT32(env.tdata2, RISCVCPU,
                              env.num_triggers, 0,
                              vmstate_info_uint64, uint64_t),
        VMSTATE_VARRAY_UINT32(env.tdata3, RISCVCPU,
                              env.num_triggers, 0,
                              vmstate_info_uint64, uint64_t),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_sdext = {
    .name = "cpu/sdext",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sdext_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(env.debug_mode, RISCVCPU),
        VMSTATE_UINT32(env.dcsr, RISCVCPU),
        VMSTATE_UINTTL(env.dpc, RISCVCPU),
        VMSTATE_UINTTL_ARRAY(env.dscratch, RISCVCPU, 2),
        VMSTATE_END_OF_LIST()
    }
};

static int riscv_cpu_post_load(void *opaque, int version_id)
{
    RISCVCPU *cpu = opaque;
    CPURISCVState *env = &cpu->env;

    env->xl = cpu_recompute_xl(env);
    return 0;
}

static bool smstateen_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;

    return cpu->cfg.ext_smstateen;
}

static const VMStateDescription vmstate_smstateen = {
    .name = "cpu/smtateen",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = smstateen_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(env.mstateen, RISCVCPU, 4),
        VMSTATE_UINT64_ARRAY(env.hstateen, RISCVCPU, 4),
        VMSTATE_UINT64_ARRAY(env.sstateen, RISCVCPU, 4),
        VMSTATE_END_OF_LIST()
    }
};

static bool envcfg_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;
    CPURISCVState *env = &cpu->env;

    return (env->priv_ver >= PRIV_VERSION_1_12_0 ? 1 : 0);
}

static const VMStateDescription vmstate_envcfg = {
    .name = "cpu/envcfg",
    .version_id = 2,
    .minimum_version_id = 2,
    .needed = envcfg_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(env.menvcfg, RISCVCPU),
        VMSTATE_UINT64(env.senvcfg, RISCVCPU),
        VMSTATE_UINT64(env.henvcfg, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool ctr_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;

    return cpu->cfg.ext_smctr || cpu->cfg.ext_ssctr;
}

static const VMStateDescription vmstate_ctr = {
    .name = "cpu/ctr",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = ctr_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(env.mctrctl, RISCVCPU),
        VMSTATE_UINT32(env.sctrdepth, RISCVCPU),
        VMSTATE_UINT32(env.sctrstatus, RISCVCPU),
        VMSTATE_UINT64(env.vsctrctl, RISCVCPU),
        VMSTATE_UINT64_ARRAY(env.ctr_src, RISCVCPU, 16 << SCTRDEPTH_MAX),
        VMSTATE_UINT64_ARRAY(env.ctr_dst, RISCVCPU, 16 << SCTRDEPTH_MAX),
        VMSTATE_UINT64_ARRAY(env.ctr_data, RISCVCPU, 16 << SCTRDEPTH_MAX),
        VMSTATE_END_OF_LIST()
    }
};

static bool pmu_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;

    return (cpu->cfg.pmu_mask > 0);
}

static const VMStateDescription vmstate_pmu_ctr_state = {
    .name = "cpu/pmu",
    .version_id = 3,
    .minimum_version_id = 3,
    .needed = pmu_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(mhpmcounter_val, PMUCTRState),
        VMSTATE_UINT64(mhpmcounter_prev, PMUCTRState),
        VMSTATE_END_OF_LIST()
    }
};

static bool jvt_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;

    return cpu->cfg.ext_zcmt;
}

static const VMStateDescription vmstate_jvt = {
    .name = "cpu/jvt",
    .version_id = 2,
    .minimum_version_id = 2,
    .needed = jvt_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(env.jvt, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool elp_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;

    return cpu->cfg.ext_zicfilp;
}

static const VMStateDescription vmstate_elp = {
    .name = "cpu/elp",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = elp_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(env.elp, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool ssp_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;

    return cpu->cfg.ext_zicfiss;
}

static const VMStateDescription vmstate_ssp = {
    .name = "cpu/ssp",
    .version_id = 2,
    .minimum_version_id = 2,
    .needed = ssp_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(env.ssp, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool sstc_timer_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;
    CPURISCVState *env = &cpu->env;

    if (!cpu->cfg.ext_sstc) {
        return false;
    }

    return env->stimer != NULL || env->vstimer != NULL;
}

static const VMStateDescription vmstate_sstc = {
    .name = "cpu/timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sstc_timer_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(env.stimer, RISCVCPU),
        VMSTATE_TIMER_PTR(env.vstimer, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool mseccfg_needed(void *opaque)
{
    RISCVCPU *cpu = opaque;

    return cpu->cfg.ext_smepmp || cpu->cfg.ext_zkr
        || cpu->cfg.ext_smmpm || cpu->cfg.ext_zicfilp;
}

static const VMStateDescription vmstate_mseccfg = {
    .name = "cpu/mseccfg",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = mseccfg_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(env.mseccfg, RISCVCPU),
        VMSTATE_END_OF_LIST()
    }
};

const VMStateDescription vmstate_riscv_cpu = {
    .name = "cpu",
    .version_id = 12,
    .minimum_version_id = 12,
#ifdef CONFIG_KVM
    .pre_load = riscv_cpu_kvm_pre_load,
#endif
    .post_load = riscv_cpu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(env.gpr, RISCVCPU, 32),
        VMSTATE_UINT64_ARRAY(env.fpr, RISCVCPU, 32),
        VMSTATE_UINT8_ARRAY(env.miprio, RISCVCPU, 64),
        VMSTATE_UINT8_ARRAY(env.siprio, RISCVCPU, 64),
        VMSTATE_UINT64(env.pc, RISCVCPU),
        VMSTATE_UINT64(env.load_res, RISCVCPU),
        VMSTATE_UINT64(env.load_val, RISCVCPU),
        VMSTATE_UINT8(env.frm, RISCVCPU),
        VMSTATE_UINT64(env.badaddr, RISCVCPU),
        VMSTATE_UINT64(env.guest_phys_fault_addr, RISCVCPU),
        VMSTATE_UINT32(env.priv_ver, RISCVCPU),
        VMSTATE_UINT32(env.vext_ver, RISCVCPU),
        VMSTATE_UINT32(env.misa_mxl, RISCVCPU),
        VMSTATE_UINT32(env.misa_ext, RISCVCPU),
        VMSTATE_UNUSED(4),
        VMSTATE_UINT32(env.misa_ext_mask, RISCVCPU),
        VMSTATE_UINT8(env.priv, RISCVCPU),
        VMSTATE_BOOL(env.virt_enabled, RISCVCPU),
        VMSTATE_UINT64(env.resetvec, RISCVCPU),
        VMSTATE_UINT64(env.mhartid, RISCVCPU),
        VMSTATE_UINT64(env.mstatus, RISCVCPU),
        VMSTATE_UINT64(env.mip, RISCVCPU),
        VMSTATE_UINT64(env.miclaim, RISCVCPU),
        VMSTATE_UINT64(env.mie, RISCVCPU),
        VMSTATE_UINT64(env.mvien, RISCVCPU),
        VMSTATE_UINT64(env.mvip, RISCVCPU),
        VMSTATE_UINT64(env.sie, RISCVCPU),
        VMSTATE_UINT64(env.mideleg, RISCVCPU),
        VMSTATE_UINT64(env.satp, RISCVCPU),
        VMSTATE_UINT64(env.stval, RISCVCPU),
        VMSTATE_UINT64(env.medeleg, RISCVCPU),
        VMSTATE_UINT64(env.stvec, RISCVCPU),
        VMSTATE_UINT64(env.sepc, RISCVCPU),
        VMSTATE_UINT64(env.scause, RISCVCPU),
        VMSTATE_UINT64(env.mtvec, RISCVCPU),
        VMSTATE_UINT64(env.mepc, RISCVCPU),
        VMSTATE_UINT64(env.mcause, RISCVCPU),
        VMSTATE_UINT64(env.mtval, RISCVCPU),
        VMSTATE_UINT16(env.miselect, RISCVCPU),
        VMSTATE_UINT16(env.siselect, RISCVCPU),
        VMSTATE_UINT32(env.scounteren, RISCVCPU),
        VMSTATE_UINT32(env.mcounteren, RISCVCPU),
        VMSTATE_UINT32(env.scountinhibit, RISCVCPU),
        VMSTATE_UINT32(env.mcountinhibit, RISCVCPU),
        VMSTATE_STRUCT_ARRAY(env.pmu_ctrs, RISCVCPU, RV_MAX_MHPMCOUNTERS, 0,
                             vmstate_pmu_ctr_state, PMUCTRState),
        VMSTATE_UINT64_ARRAY(env.mhpmevent_val, RISCVCPU, RV_MAX_MHPMEVENTS),
        VMSTATE_UINT64(env.sscratch, RISCVCPU),
        VMSTATE_UINT64(env.mscratch, RISCVCPU),
        VMSTATE_UINT64(env.stimecmp, RISCVCPU),

        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_pmp,
        &vmstate_hyper,
        &vmstate_vector,
        &vmstate_pointermasking,
        &vmstate_rv128,
#ifdef CONFIG_KVM
        &vmstate_kvm_fcsr,
        &vmstate_kvm_timer_frequency,
        &vmstate_kvmtimer,
        &vmstate_kvm_mp_state,
        &vmstate_kvm_sbi_state,
#endif
        &vmstate_envcfg,
        &vmstate_debug,
        &vmstate_smstateen,
        &vmstate_jvt,
        &vmstate_elp,
        &vmstate_ssp,
        &vmstate_ctr,
        &vmstate_sstc,
        &vmstate_mseccfg,
        &vmstate_sdext,
        NULL
    }
};

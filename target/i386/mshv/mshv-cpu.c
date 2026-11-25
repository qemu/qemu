/*
 * QEMU MSHV support
 *
 * Copyright Microsoft, Corp. 2025
 *
 * Authors: Ziqiao Zhou   <ziqiaozhou@microsoft.com>
 *          Magnus Kulke  <magnuskulke@microsoft.com>
 *          Jinank Jain   <jinankjain@microsoft.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/memalign.h"

#include "system/mshv.h"
#include "system/mshv_int.h"
#include "system/address-spaces.h"
#include "linux/mshv.h"
#include "hw/hyperv/hvgdk.h"
#include "hw/hyperv/hvgdk_mini.h"
#include "hw/hyperv/hvhdk_mini.h"

#include "cpu.h"
#include "host-cpu.h"
#include "emulate/x86_decode.h"
#include "emulate/x86_emu.h"
#include "emulate/x86_flags.h"
#include "gdbstub/enums.h"

#include "accel/accel-cpu-target.h"

#include "trace-accel_mshv.h"
#include "trace.h"

#include <sys/ioctl.h>

#define MSHV_MP_STATE_RUNNABLE       0
#define MSHV_MP_STATE_UNINITIALIZED  1
#define MSHV_MP_STATE_INIT_RECEIVED  2
#define MSHV_MP_STATE_HALTED         3

#define MAX_REGISTER_COUNT (MAX_CONST(ARRAY_SIZE(STANDARD_REGISTER_NAMES), \
                            MAX_CONST(ARRAY_SIZE(SPECIAL_REGISTER_NAMES), \
                                      ARRAY_SIZE(FPU_REGISTER_NAMES))))

static enum hv_register_name STANDARD_REGISTER_NAMES[18] = {
    HV_X64_REGISTER_RAX,
    HV_X64_REGISTER_RBX,
    HV_X64_REGISTER_RCX,
    HV_X64_REGISTER_RDX,
    HV_X64_REGISTER_RSI,
    HV_X64_REGISTER_RDI,
    HV_X64_REGISTER_RSP,
    HV_X64_REGISTER_RBP,
    HV_X64_REGISTER_R8,
    HV_X64_REGISTER_R9,
    HV_X64_REGISTER_R10,
    HV_X64_REGISTER_R11,
    HV_X64_REGISTER_R12,
    HV_X64_REGISTER_R13,
    HV_X64_REGISTER_R14,
    HV_X64_REGISTER_R15,
    HV_X64_REGISTER_RIP,
    HV_X64_REGISTER_RFLAGS,
};

static enum hv_register_name SPECIAL_REGISTER_NAMES[17] = {
    HV_X64_REGISTER_CS,
    HV_X64_REGISTER_DS,
    HV_X64_REGISTER_ES,
    HV_X64_REGISTER_FS,
    HV_X64_REGISTER_GS,
    HV_X64_REGISTER_SS,
    HV_X64_REGISTER_TR,
    HV_X64_REGISTER_LDTR,
    HV_X64_REGISTER_GDTR,
    HV_X64_REGISTER_IDTR,
    HV_X64_REGISTER_CR0,
    HV_X64_REGISTER_CR2,
    HV_X64_REGISTER_CR3,
    HV_X64_REGISTER_CR4,
    HV_X64_REGISTER_CR8,
    HV_X64_REGISTER_EFER,
    HV_X64_REGISTER_APIC_BASE,
};

static enum hv_register_name FPU_REGISTER_NAMES[26] = {
    HV_X64_REGISTER_XMM0,
    HV_X64_REGISTER_XMM1,
    HV_X64_REGISTER_XMM2,
    HV_X64_REGISTER_XMM3,
    HV_X64_REGISTER_XMM4,
    HV_X64_REGISTER_XMM5,
    HV_X64_REGISTER_XMM6,
    HV_X64_REGISTER_XMM7,
    HV_X64_REGISTER_XMM8,
    HV_X64_REGISTER_XMM9,
    HV_X64_REGISTER_XMM10,
    HV_X64_REGISTER_XMM11,
    HV_X64_REGISTER_XMM12,
    HV_X64_REGISTER_XMM13,
    HV_X64_REGISTER_XMM14,
    HV_X64_REGISTER_XMM15,
    HV_X64_REGISTER_FP_MMX0,
    HV_X64_REGISTER_FP_MMX1,
    HV_X64_REGISTER_FP_MMX2,
    HV_X64_REGISTER_FP_MMX3,
    HV_X64_REGISTER_FP_MMX4,
    HV_X64_REGISTER_FP_MMX5,
    HV_X64_REGISTER_FP_MMX6,
    HV_X64_REGISTER_FP_MMX7,
    HV_X64_REGISTER_FP_CONTROL_STATUS,
    HV_X64_REGISTER_XMM_CONTROL_STATUS,
};

static int set_special_regs(const CPUState *cpu);

static int get_synic_state(CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    int cpu_fd = mshv_vcpufd(cpu);
    int ret;

    ret = mshv_get_synthetic_timers(cpu_fd, env->hv_synthetic_timers_state);
    if (ret < 0) {
        error_report("failed to get synthetic timers");
        return -1;
    }

    /* SIMP/SIEFP can only be read when SynIC is enabled */
    if (!mshv_synic_enabled(cpu)) {
        return 0;
    }

    ret = mshv_get_simp(cpu_fd, env->hv_simp_page);
    if (ret < 0) {
        error_report("failed to get simp state");
        return -1;
    }

    ret = mshv_get_siefp(cpu_fd, env->hv_siefp_page);
    if (ret < 0) {
        error_report("failed to get siefp state");
        return -1;
    }

    return 0;
}

static int get_xsave_state(CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    int cpu_fd = mshv_vcpufd(cpu);
    int ret;
    void *xsavec_buf;
    const size_t page = HV_HYP_PAGE_SIZE;
    size_t xsavec_buf_len = mshv_state->xsavec_data_size;

    xsavec_buf = qemu_memalign(page, xsavec_buf_len);
    memset(xsavec_buf, 0, xsavec_buf_len);

    struct mshv_get_set_vp_state args = {
        .type = MSHV_VP_STATE_XSAVE,
        .buf_sz = xsavec_buf_len,
        .buf_ptr = (uintptr_t)xsavec_buf,
    };

    ret = ioctl(cpu_fd, MSHV_GET_VP_STATE, &args);
    if (ret < 0) {
        error_report("failed to get xsave state: %s", strerror(errno));
        qemu_vfree(xsavec_buf);
        return -errno;
    }

    ret = decompact_xsave_area(xsavec_buf, xsavec_buf_len, env);
    qemu_vfree(xsavec_buf);
    if (ret < 0) {
        error_report("failed to decompact xsave area");
        return ret;
    }
    x86_cpu_xrstor_all_areas(x86cpu, env->xsave_buf, env->xsave_buf_len);

    return 0;
}

static int set_xsave_state(const CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    int cpu_fd = mshv_vcpufd(cpu);
    int ret;
    void *xsavec_buf;
    size_t page = HV_HYP_PAGE_SIZE, xsavec_buf_len;

    /* allocate and populate compacted buffer */
    xsavec_buf_len = mshv_state->xsavec_data_size;
    xsavec_buf = qemu_memalign(page, xsavec_buf_len);

    /* save registers to standard format buffer */
    x86_cpu_xsave_all_areas(x86cpu, env->xsave_buf, env->xsave_buf_len);

    /* store compacted version of xsave area in xsavec_buf */
    compact_xsave_area(env, xsavec_buf, xsavec_buf_len);

    struct mshv_get_set_vp_state args = {
        .type = MSHV_VP_STATE_XSAVE,
        .buf_sz = xsavec_buf_len,
        .buf_ptr = (uintptr_t)xsavec_buf,
    };

    ret = ioctl(cpu_fd, MSHV_SET_VP_STATE, &args);
    qemu_vfree(xsavec_buf);
    if (ret < 0) {
        error_report("failed to set xsave state: %s", strerror(errno));
        return -errno;
    }

    return 0;
}

static void populate_fpu(const hv_register_assoc *assocs, X86CPU *x86cpu)
{
    union hv_register_value value;
    const union hv_x64_fp_control_status_register *ctrl_status;
    const union hv_x64_xmm_control_status_register *xmm_ctrl;
    CPUX86State *env = &x86cpu->env;
    size_t i, fp_i;
    bool valid;

    /* first 16 registers are xmm0-xmm15 */
    for (i = 0; i < 16; i++) {
        value = assocs[i].value;
        env->xmm_regs[i].ZMM_Q(0) = value.reg128.low_part;
        env->xmm_regs[i].ZMM_Q(1) = value.reg128.high_part;
    }

    /* next 8 registers are fp_mmx0-fp_mmx7 */
    for (i = 16; i < 24; i++) {
        fp_i = i - 16;
        value = assocs[i].value;
        env->fpregs[fp_i].d.low = value.fp.mantissa;
        env->fpregs[fp_i].d.high = (value.fp.sign << 15)
                                 | (value.fp.biased_exponent & 0x7FFF);
    }

    /* last two registers are fp_control_status and xmm_control_status */
    ctrl_status = &assocs[24].value.fp_control_status;
    env->fpuc = ctrl_status->fp_control;

    env->fpus = ctrl_status->fp_status & ~0x3800;
    /* bits 11,12,13 are the top of stack pointer */
    env->fpstt = (ctrl_status->fp_status >> 11) & 0x7;

    for (i = 0; i < 8; i++) {
        valid = ctrl_status->fp_tag & (1 << i);
        env->fptags[i] = valid ? 0 : 1;
    }

    env->fpop = ctrl_status->last_fp_op;
    env->fpip = ctrl_status->last_fp_rip;

    xmm_ctrl = &assocs[25].value.xmm_control_status;
    env->mxcsr = xmm_ctrl->xmm_status_control;
    env->fpdp = xmm_ctrl->last_fp_rdp;
}

static int get_fpu(CPUState *cpu)
{
    struct hv_register_assoc assocs[ARRAY_SIZE(FPU_REGISTER_NAMES)];
    int ret;
    X86CPU *x86cpu = X86_CPU(cpu);
    size_t n_regs = ARRAY_SIZE(FPU_REGISTER_NAMES);

    for (size_t i = 0; i < n_regs; i++) {
        assocs[i].name = FPU_REGISTER_NAMES[i];
    }
    ret = mshv_get_generic_regs(cpu, assocs, n_regs);
    if (ret < 0) {
        error_report("failed to get special registers");
        return -errno;
    }

    populate_fpu(assocs, x86cpu);

    return 0;
}

static int get_xc_reg(CPUState *cpu)
{
    int ret;
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    struct hv_register_assoc assocs[1];

    assocs[0].name = HV_X64_REGISTER_XFEM;

    ret = mshv_get_generic_regs(cpu, assocs, 1);
    if (ret < 0) {
        error_report("failed to get xcr0");
        return -1;
    }
    env->xcr0 = assocs[0].value.reg64;

    return 0;
}

static int translate_gva(const CPUState *cpu, uint64_t gva, uint64_t *gpa,
                         uint64_t flags)
{
    int ret;
    int cpu_fd = mshv_vcpufd(cpu);
    int vp_index = cpu->cpu_index;

    hv_input_translate_virtual_address in = { 0 };
    hv_output_translate_virtual_address out = { 0 };
    struct mshv_root_hvcall args = {0};
    uint64_t gva_page = gva >> HV_HYP_PAGE_SHIFT;

    in.vp_index = vp_index;
    in.control_flags = flags;
    in.gva_page = gva_page;

    /* create the hvcall envelope */
    args.code = HVCALL_TRANSLATE_VIRTUAL_ADDRESS;
    args.in_sz = sizeof(in);
    args.in_ptr = (uint64_t) &in;
    args.out_sz = sizeof(out);
    args.out_ptr = (uint64_t) &out;

    /* perform the call */
    ret = mshv_hvcall(cpu_fd, &args);
    if (ret < 0) {
        error_report("Failed to invoke gva->gpa translation");
        return -errno;
    }

    if (out.translation_result.result_code != HV_TRANSLATE_GVA_SUCCESS) {
        error_report("Failed to translate gva (" TARGET_FMT_lx ") to gpa", gva);
        return -1;
    }

    *gpa = ((out.gpa_page << HV_HYP_PAGE_SHIFT)
         | (gva & ~(uint64_t)HV_HYP_PAGE_MASK));

    return 0;
}

int mshv_set_generic_regs(const CPUState *cpu, const hv_register_assoc *assocs,
                          size_t n_regs)
{
    int cpu_fd = mshv_vcpufd(cpu);
    int vp_index = cpu->cpu_index;
    size_t in_sz, assocs_sz;
    hv_input_set_vp_registers *in = cpu->accel->hvcall_args.input_page;
    struct mshv_root_hvcall args = {0};
    int ret;

    /* find out the size of the struct w/ a flexible array at the tail */
    assocs_sz = n_regs * sizeof(hv_register_assoc);
    in_sz = sizeof(hv_input_set_vp_registers) + assocs_sz;

    /* fill the input struct */
    memset(in, 0, sizeof(hv_input_set_vp_registers));
    in->vp_index = vp_index;
    memcpy(in->elements, assocs, assocs_sz);

    /* create the hvcall envelope */
    args.code = HVCALL_SET_VP_REGISTERS;
    args.in_sz = in_sz;
    args.in_ptr = (uint64_t) in;
    args.reps = (uint16_t) n_regs;

    /* perform the call */
    ret = mshv_hvcall(cpu_fd, &args);
    if (ret < 0) {
        error_report("Failed to set registers");
        return -1;
    }

    /* assert we set all registers */
    if (args.reps != n_regs) {
        error_report("Failed to set registers: expected %zu elements"
                     ", got %u", n_regs, args.reps);
        return -1;
    }

    return 0;
}

int mshv_get_generic_regs(CPUState *cpu, hv_register_assoc *assocs,
                          size_t n_regs)
{
    int cpu_fd = mshv_vcpufd(cpu);
    int vp_index = cpu->cpu_index;
    hv_input_get_vp_registers *in = cpu->accel->hvcall_args.input_page;
    hv_register_value *values = cpu->accel->hvcall_args.output_page;
    size_t in_sz, names_sz, values_sz;
    int i, ret;
    struct mshv_root_hvcall args = {0};

    /* find out the size of the struct w/ a flexible array at the tail */
    names_sz = n_regs * sizeof(hv_register_name);
    in_sz = sizeof(hv_input_get_vp_registers) + names_sz;

    /* fill the input struct */
    memset(in, 0, sizeof(hv_input_get_vp_registers));
    in->vp_index = vp_index;
    for (i = 0; i < n_regs; i++) {
        in->names[i] = assocs[i].name;
    }

    /* determine size of value output buffer */
    values_sz = n_regs * sizeof(union hv_register_value);

    /* create the hvcall envelope */
    args.code = HVCALL_GET_VP_REGISTERS;
    args.in_sz = in_sz;
    args.in_ptr = (uint64_t) in;
    args.out_sz = values_sz;
    args.out_ptr = (uint64_t) values;
    args.reps = (uint16_t) n_regs;

    /* perform the call */
    ret = mshv_hvcall(cpu_fd, &args);
    if (ret < 0) {
        error_report("Failed to retrieve registers");
        return -1;
    }

    /* assert we got all registers */
    if (args.reps != n_regs) {
        error_report("Failed to retrieve registers: expected %zu elements"
                     ", got %u", n_regs, args.reps);
        return -1;
    }

    /* copy values into assoc */
    for (i = 0; i < n_regs; i++) {
        assocs[i].value = values[i];
    }

    return 0;
}

static int set_standard_regs(const CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    hv_register_assoc assocs[ARRAY_SIZE(STANDARD_REGISTER_NAMES)];
    int ret;
    size_t n_regs = ARRAY_SIZE(STANDARD_REGISTER_NAMES);

    /* set names */
    for (size_t i = 0; i < ARRAY_SIZE(STANDARD_REGISTER_NAMES); i++) {
        assocs[i].name = STANDARD_REGISTER_NAMES[i];
    }
    assocs[0].value.reg64 = env->regs[R_EAX];
    assocs[1].value.reg64 = env->regs[R_EBX];
    assocs[2].value.reg64 = env->regs[R_ECX];
    assocs[3].value.reg64 = env->regs[R_EDX];
    assocs[4].value.reg64 = env->regs[R_ESI];
    assocs[5].value.reg64 = env->regs[R_EDI];
    assocs[6].value.reg64 = env->regs[R_ESP];
    assocs[7].value.reg64 = env->regs[R_EBP];
    assocs[8].value.reg64 = env->regs[R_R8];
    assocs[9].value.reg64 = env->regs[R_R9];
    assocs[10].value.reg64 = env->regs[R_R10];
    assocs[11].value.reg64 = env->regs[R_R11];
    assocs[12].value.reg64 = env->regs[R_R12];
    assocs[13].value.reg64 = env->regs[R_R13];
    assocs[14].value.reg64 = env->regs[R_R14];
    assocs[15].value.reg64 = env->regs[R_R15];
    assocs[16].value.reg64 = env->eip;
    lflags_to_rflags(env);
    assocs[17].value.reg64 = env->eflags;

    ret = mshv_set_generic_regs(cpu, assocs, n_regs);
    if (ret < 0) {
        error_report("failed to set standard registers");
        return -errno;
    }
    return 0;
}

static void set_standard_regs_vp_page(CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;

    env->regs_page->rax = env->regs[R_EAX];
    env->regs_page->rbx = env->regs[R_EBX];
    env->regs_page->rcx = env->regs[R_ECX];
    env->regs_page->rdx = env->regs[R_EDX];
    env->regs_page->rsi = env->regs[R_ESI];
    env->regs_page->rdi = env->regs[R_EDI];
    env->regs_page->rsp = env->regs[R_ESP];
    env->regs_page->rbp = env->regs[R_EBP];
    env->regs_page->r8  = env->regs[R_R8];
    env->regs_page->r9  = env->regs[R_R9];
    env->regs_page->r10 = env->regs[R_R10];
    env->regs_page->r11 = env->regs[R_R11];
    env->regs_page->r12 = env->regs[R_R12];
    env->regs_page->r13 = env->regs[R_R13];
    env->regs_page->r14 = env->regs[R_R14];
    env->regs_page->r15 = env->regs[R_R15];
    env->regs_page->rip = env->eip;
    lflags_to_rflags(env);
    env->regs_page->rflags = env->eflags;

    env->regs_page->dirty |= (1u << HV_X64_REGISTER_CLASS_GENERAL)
                                | (1u << HV_X64_REGISTER_CLASS_IP)
                                | (1u << HV_X64_REGISTER_CLASS_FLAGS);
}

static void store_regs(CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;

    /* Check register page pointer and abort if in unexpected state */
    if (!env->regs_page) {
        error_report(
                "store regs: register page not set for vcpu %d",
                cpu->cpu_index);
        abort();
    }
    if (env->regs_page->isvalid == 0) {
        error_report(
                "store regs: register page invalid for vcpu %d",
                cpu->cpu_index);
        abort();
    }

    set_standard_regs_vp_page(cpu);
}

static void populate_standard_regs(const hv_register_assoc *assocs,
                                   CPUX86State *env)
{
    env->regs[R_EAX] = assocs[0].value.reg64;
    env->regs[R_EBX] = assocs[1].value.reg64;
    env->regs[R_ECX] = assocs[2].value.reg64;
    env->regs[R_EDX] = assocs[3].value.reg64;
    env->regs[R_ESI] = assocs[4].value.reg64;
    env->regs[R_EDI] = assocs[5].value.reg64;
    env->regs[R_ESP] = assocs[6].value.reg64;
    env->regs[R_EBP] = assocs[7].value.reg64;
    env->regs[R_R8]  = assocs[8].value.reg64;
    env->regs[R_R9]  = assocs[9].value.reg64;
    env->regs[R_R10] = assocs[10].value.reg64;
    env->regs[R_R11] = assocs[11].value.reg64;
    env->regs[R_R12] = assocs[12].value.reg64;
    env->regs[R_R13] = assocs[13].value.reg64;
    env->regs[R_R14] = assocs[14].value.reg64;
    env->regs[R_R15] = assocs[15].value.reg64;

    env->eip = assocs[16].value.reg64;
    env->eflags = assocs[17].value.reg64;
    rflags_to_lflags(env);
}

static int get_standard_regs(CPUState *cpu)
{
    struct hv_register_assoc assocs[ARRAY_SIZE(STANDARD_REGISTER_NAMES)];
    int ret;
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    size_t n_regs = ARRAY_SIZE(STANDARD_REGISTER_NAMES);

    for (size_t i = 0; i < n_regs; i++) {
        assocs[i].name = STANDARD_REGISTER_NAMES[i];
    }
    ret = mshv_get_generic_regs(cpu, assocs, n_regs);
    if (ret < 0) {
        error_report("failed to get standard registers");
        return -1;
    }

    populate_standard_regs(assocs, env);
    return 0;
}

static inline void populate_segment_reg(const hv_x64_segment_register *hv_seg,
                                        SegmentCache *seg)
{
    memset(seg, 0, sizeof(SegmentCache));

    seg->base = hv_seg->base;
    seg->limit = hv_seg->limit;
    seg->selector = hv_seg->selector;

    seg->flags = (hv_seg->segment_type << DESC_TYPE_SHIFT)
                 | (hv_seg->present * DESC_P_MASK)
                 | (hv_seg->descriptor_privilege_level << DESC_DPL_SHIFT)
                 | (hv_seg->_default << DESC_B_SHIFT)
                 | (hv_seg->non_system_segment * DESC_S_MASK)
                 | (hv_seg->_long << DESC_L_SHIFT)
                 | (hv_seg->granularity * DESC_G_MASK)
                 | (hv_seg->available * DESC_AVL_MASK);

}

static inline void populate_table_reg(const hv_x64_table_register *hv_seg,
                                      SegmentCache *tbl)
{
    memset(tbl, 0, sizeof(SegmentCache));

    tbl->base = hv_seg->base;
    tbl->limit = hv_seg->limit;
}

static void populate_special_regs(const hv_register_assoc *assocs,
                                  X86CPU *x86cpu)
{
    CPUX86State *env = &x86cpu->env;

    populate_segment_reg(&assocs[0].value.segment, &env->segs[R_CS]);
    populate_segment_reg(&assocs[1].value.segment, &env->segs[R_DS]);
    populate_segment_reg(&assocs[2].value.segment, &env->segs[R_ES]);
    populate_segment_reg(&assocs[3].value.segment, &env->segs[R_FS]);
    populate_segment_reg(&assocs[4].value.segment, &env->segs[R_GS]);
    populate_segment_reg(&assocs[5].value.segment, &env->segs[R_SS]);

    populate_segment_reg(&assocs[6].value.segment, &env->tr);
    populate_segment_reg(&assocs[7].value.segment, &env->ldt);

    populate_table_reg(&assocs[8].value.table, &env->gdt);
    populate_table_reg(&assocs[9].value.table, &env->idt);

    env->cr[0] = assocs[10].value.reg64;
    env->cr[2] = assocs[11].value.reg64;
    env->cr[3] = assocs[12].value.reg64;
    env->cr[4] = assocs[13].value.reg64;

    cpu_set_apic_tpr(x86cpu->apic_state, assocs[14].value.reg64);
    env->efer = assocs[15].value.reg64;
    cpu_set_apic_base(x86cpu->apic_state, assocs[16].value.reg64);
}

static void get_standard_regs_vp_page(CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;

    /* General Purpose Registers  */
    env->regs[R_EAX] = env->regs_page->rax;
    env->regs[R_EBX] = env->regs_page->rbx;
    env->regs[R_ECX] = env->regs_page->rcx;
    env->regs[R_EDX] = env->regs_page->rdx;
    env->regs[R_ESI] = env->regs_page->rsi;
    env->regs[R_EDI] = env->regs_page->rdi;
    env->regs[R_ESP] = env->regs_page->rsp;
    env->regs[R_EBP] = env->regs_page->rbp;
    env->regs[R_R8]  = env->regs_page->r8;
    env->regs[R_R9]  = env->regs_page->r9;
    env->regs[R_R10] = env->regs_page->r10;
    env->regs[R_R11] = env->regs_page->r11;
    env->regs[R_R12] = env->regs_page->r12;
    env->regs[R_R13] = env->regs_page->r13;
    env->regs[R_R14] = env->regs_page->r14;
    env->regs[R_R15] = env->regs_page->r15;

    env->eip = env->regs_page->rip;
    env->eflags = env->regs_page->rflags;
    rflags_to_lflags(env);
}

/*
 * This function synchronizes the special registers present in the
 * register vp page, which are not all the special registers.
 * The rest of the special registers (LD, TR, GDT, IDT, CR2, APIC_BASE)
 * are not synchronized to avoid the overhead of a hypercall.
 *
 * These special registers are not normally used by the guest,
 * and are only used in some specific cases.
 */
static void get_special_regs_vp_page(CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    hv_x64_segment_register seg;

    /* Populate special registers that are in the VP register page */
    env->cr[0] = env->regs_page->cr0;
    env->cr[3] = env->regs_page->cr3;
    env->cr[4] = env->regs_page->cr4;
    env->efer = env->regs_page->efer;
    cpu_set_apic_tpr(x86cpu->apic_state, env->regs_page->cr8);

    /* Segment Registers - copy from packed struct to avoid unaligned access */
    memcpy(&seg, &env->regs_page->es, sizeof(hv_x64_segment_register));
    populate_segment_reg(&seg, &env->segs[R_ES]);
    memcpy(&seg, &env->regs_page->cs, sizeof(hv_x64_segment_register));
    populate_segment_reg(&seg, &env->segs[R_CS]);
    memcpy(&seg, &env->regs_page->ss, sizeof(hv_x64_segment_register));
    populate_segment_reg(&seg, &env->segs[R_SS]);
    memcpy(&seg, &env->regs_page->ds, sizeof(hv_x64_segment_register));
    populate_segment_reg(&seg, &env->segs[R_DS]);
    memcpy(&seg, &env->regs_page->fs, sizeof(hv_x64_segment_register));
    populate_segment_reg(&seg, &env->segs[R_FS]);
    memcpy(&seg, &env->regs_page->gs, sizeof(hv_x64_segment_register));
    populate_segment_reg(&seg, &env->segs[R_GS]);
}

static void get_registers_vp_page(CPUState *cpu)
{
    /* General Purpose Registers  */
    get_standard_regs_vp_page(cpu);

    /* Special Registers */
    get_special_regs_vp_page(cpu);
}


static int get_special_regs(CPUState *cpu)
{
    struct hv_register_assoc assocs[ARRAY_SIZE(SPECIAL_REGISTER_NAMES)];
    int ret;
    X86CPU *x86cpu = X86_CPU(cpu);
    size_t n_regs = ARRAY_SIZE(SPECIAL_REGISTER_NAMES);

    for (size_t i = 0; i < n_regs; i++) {
        assocs[i].name = SPECIAL_REGISTER_NAMES[i];
    }
    ret = mshv_get_generic_regs(cpu, assocs, n_regs);
    if (ret < 0) {
        error_report("failed to get special registers");
        return -errno;
    }

    populate_special_regs(assocs, x86cpu);
    return 0;
}

static void load_regs(CPUState *cpu)
{
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = &x86_cpu->env;

    /* Check register page pointer and abort if in unexpected state */
    if (!env->regs_page) {
        error_report(
                "load regs: register page not set for vcpu %d",
                cpu->cpu_index);
        abort();
    }
    if (env->regs_page->isvalid == 0) {
        error_report(
                "load regs: register page invalid for vcpu %d",
                cpu->cpu_index);
        abort();
    }

    get_registers_vp_page(cpu);
}

static int get_vcpu_events(CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    struct hv_register_assoc assocs[] = {
        { .name = HV_REGISTER_PENDING_INTERRUPTION },
        { .name = HV_REGISTER_INTERRUPT_STATE },
        { .name = HV_REGISTER_PENDING_EVENT0 },
    };
    union hv_x64_pending_interruption_register pending_int;
    union hv_x64_interrupt_state_register int_state;
    union hv_x64_pending_exception_event pending_exc;
    union hv_x64_pending_ext_int_event pending_ext_int;
    int ret;

    ret = mshv_get_generic_regs(cpu, assocs, ARRAY_SIZE(assocs));
    if (ret < 0) {
        error_report("failed to get vcpu event registers");
        return -1;
    }

    pending_int.as_uint64 = assocs[0].value.reg64;
    int_state.as_uint64 = assocs[1].value.reg64;
    pending_exc = assocs[2].value.pending_exception_event;
    pending_ext_int = assocs[2].value.pending_ext_int_event;

    /* Clear previous state. injected ints/excs are blanked w/ -1 */
    env->interrupt_injected    = -1;
    env->soft_interrupt        = 0;
    env->exception_injected    = 0;
    env->exception_pending     = 0;
    env->exception_nr          = -1;
    env->has_error_code        = 0;
    env->error_code            = 0;
    env->exception_has_payload = 0;
    env->exception_payload     = 0;
    env->nmi_injected          = 0;

    if (pending_int.interruption_pending) {
        switch (pending_int.interruption_type) {
        case MSHV_HV_INTERRUPTION_TYPE_EXT_INT:
            env->interrupt_injected = pending_int.interruption_vector;
            break;
        case MSHV_HV_INTERRUPTION_TYPE_NMI:
            env->nmi_injected = 1;
            break;
        case MSHV_HV_INTERRUPTION_TYPE_HW_EXC:
            env->exception_injected = 1;
            env->exception_nr       = pending_int.interruption_vector;
            env->has_error_code     = pending_int.deliver_error_code;
            env->error_code         = pending_int.error_code;
            break;
        case MSHV_HV_INTERRUPTION_TYPE_SW_INT:
            env->interrupt_injected = pending_int.interruption_vector;
            env->soft_interrupt     = 1;
            break;
        case MSHV_HV_INTERRUPTION_TYPE_SW_EXC:
        case MSHV_HV_INTERRUPTION_TYPE_PRIV_SW_EXC:
            env->exception_injected = 1;
            env->exception_nr       = pending_int.interruption_vector;
            env->has_error_code     = pending_int.deliver_error_code;
            env->error_code         = pending_int.error_code;
            break;
        default:
            error_report("unknown interruption type %u",
                         pending_int.interruption_type);
            return -EINVAL;
        }
    }

    /* disabled for one instr after STI, MOV/POP SS, see hvf_store_events() */
    if (int_state.interrupt_shadow) {
        env->hflags |= HF_INHIBIT_IRQ_MASK;
    } else {
        env->hflags &= ~HF_INHIBIT_IRQ_MASK;
    }

    /* see kvm_get_vcpu_events(), hvf_store_events() */
    if (int_state.nmi_masked) {
        env->hflags2 |= HF2_NMI_MASK;
    } else {
        env->hflags2 &= ~HF2_NMI_MASK;
    }

    /* HV_REGISTER_PENDING_EVENT0: event not yet injected */
    if (pending_exc.event_pending) {
        switch (pending_exc.event_type) {
        case HV_X64_PENDING_EVENT_EXCEPTION:
            env->exception_pending     = 1;
            env->exception_nr          = pending_exc.vector;
            env->has_error_code        = pending_exc.deliver_error_code;
            env->error_code            = pending_exc.error_code;
            env->exception_has_payload = pending_exc.exception_parameter != 0;
            env->exception_payload     = pending_exc.exception_parameter;
            break;
        case HV_X64_PENDING_EVENT_EXT_INT:
            env->interrupt_injected = pending_ext_int.vector;
            break;
        default:
            error_report("unknown pending event type %u",
                         pending_exc.event_type);
            return -EINVAL;
        }
    }

    /*
     * Ignoring HV_REGISTER_PENDING_EVENT1, virtualization fault events, MSHV
     * does not support nested virtualization.
     */

    return 0;
}

static int set_vcpu_events(const CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    union hv_x64_pending_interruption_register pending_int = { 0 };
    union hv_x64_interrupt_state_register int_state = { 0 };
    union hv_x64_pending_exception_event pending_exc = { 0 };
    struct hv_register_assoc assocs[3];
    int ret;

    /* build pending_int from CPUX86State */
    if (env->exception_injected) {
        pending_int.interruption_pending = 1;
        pending_int.interruption_type    = MSHV_HV_INTERRUPTION_TYPE_HW_EXC;
        pending_int.interruption_vector  = env->exception_nr;
        pending_int.deliver_error_code   = env->has_error_code;
        pending_int.error_code           = env->error_code;
    } else if (env->nmi_injected) {
        pending_int.interruption_pending = 1;
        pending_int.interruption_type    = MSHV_HV_INTERRUPTION_TYPE_NMI;
        pending_int.interruption_vector  = EXCP02_NMI;
    } else if (env->interrupt_injected >= 0) {
        pending_int.interruption_pending = 1;
        pending_int.interruption_type    = env->soft_interrupt
            ? MSHV_HV_INTERRUPTION_TYPE_SW_INT
            : MSHV_HV_INTERRUPTION_TYPE_EXT_INT;
        pending_int.interruption_vector  = env->interrupt_injected;
    }

    /* build int_state, normalize to bool */
    int_state.interrupt_shadow = !!(env->hflags  & HF_INHIBIT_IRQ_MASK);
    int_state.nmi_masked       = !!(env->hflags2 & HF2_NMI_MASK);

    /* build pending_exc */
    if (env->exception_pending) {
        pending_exc.event_pending       = 1;
        pending_exc.vector              = env->exception_nr;
        pending_exc.deliver_error_code  = env->has_error_code;
        pending_exc.error_code          = env->error_code;
        pending_exc.exception_parameter = env->exception_payload;
    }

    assocs[0].name = HV_REGISTER_PENDING_INTERRUPTION;
    assocs[0].value.reg64 = pending_int.as_uint64;
    assocs[1].name = HV_REGISTER_INTERRUPT_STATE;
    assocs[1].value.reg64 = int_state.as_uint64;
    assocs[2].name = HV_REGISTER_PENDING_EVENT0;
    assocs[2].value.pending_exception_event = pending_exc;

    ret = mshv_set_generic_regs(cpu, assocs, ARRAY_SIZE(assocs));
    if (ret < 0) {
        error_report("failed to set vcpu event registers");
        return -1;
    }

    return 0;
}

static int get_mp_state(CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    struct hv_register_assoc assoc = {
        .name = HV_REGISTER_INTERNAL_ACTIVITY_STATE,
    };
    union hv_internal_activity_register activity;
    int ret;

    ret = mshv_get_generic_regs(cpu, &assoc, 1);
    if (ret < 0) {
        error_report("failed to get internal activity state");
        return -1;
    }

    activity.as_uint64 = assoc.value.reg64;

    /*
     * map MSHV activity state to KVM mp_state values, which are used as the
     * shared representation in env->mp_state and serialized by vmstate_x86_cpu.
     */

    if (activity.startup_suspend) {
        env->mp_state = MSHV_MP_STATE_UNINITIALIZED;
    } else if (activity.halt_suspend) {
        env->mp_state = MSHV_MP_STATE_HALTED;
    } else {
        env->mp_state = MSHV_MP_STATE_RUNNABLE;
    }

    cpu->halted = (env->mp_state == MSHV_MP_STATE_HALTED);

    return 0;
}

int mshv_arch_set_mp_state(const CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    union hv_internal_activity_register activity = { 0 };
    struct hv_register_assoc assoc = {
        .name = HV_REGISTER_INTERNAL_ACTIVITY_STATE,
    };
    int ret;

    switch (env->mp_state) {
    case MSHV_MP_STATE_HALTED:
        activity.halt_suspend = 1;
        break;
    case MSHV_MP_STATE_UNINITIALIZED:
    case MSHV_MP_STATE_INIT_RECEIVED:
        activity.startup_suspend = 1;
        break;
    case MSHV_MP_STATE_RUNNABLE:
    default:
        break;
    }

    assoc.value.reg64 = activity.as_uint64;

    ret = mshv_set_generic_regs(cpu, &assoc, 1);
    if (ret < 0) {
        error_report("failed to set internal activity state");
        return -1;
    }

    return 0;
}

static int update_hflags(CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;

    x86_update_hflags(env);

    return 0;
}

int mshv_arch_load_vcpu_state(CPUState *cpu)
{
    int ret;

    ret = get_standard_regs(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = get_special_regs(cpu);
    if (ret < 0) {
        return ret;
    }

    /* INVARIANT: hflags are derived from regs+sregs, need to get both first */
    update_hflags(cpu);

    ret = get_xc_reg(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = get_xsave_state(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = mshv_get_lapic(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = mshv_get_msrs(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = get_fpu(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = get_synic_state(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = get_vcpu_events(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = get_mp_state(cpu);
    if (ret < 0) {
        return ret;
    }

    return 0;
}

static void add_cpuid_entry(GList **cpuid_entries,
                            uint32_t function, uint32_t index,
                            uint32_t eax, uint32_t ebx,
                            uint32_t ecx, uint32_t edx)
{
    struct hv_cpuid_entry *entry;

    entry = g_malloc0(sizeof(struct hv_cpuid_entry));
    entry->function = function;
    entry->index = index;
    entry->eax = eax;
    entry->ebx = ebx;
    entry->ecx = ecx;
    entry->edx = edx;

    *cpuid_entries = g_list_append(*cpuid_entries, entry);
}

static void collect_cpuid_entries(const CPUState *cpu, GList **cpuid_entries)
{
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = &x86_cpu->env;
    uint32_t eax, ebx, ecx, edx;
    uint32_t leaf, subleaf;
    uint32_t max_basic_leaf, max_extended_leaf, max_subleaf_7;
    uint32_t max_subleaf = 0x20;
    uint32_t leaves_with_subleaves[] = {0x04, 0x07, 0x0d, 0x0f, 0x10};
    int n_subleaf_leaves = ARRAY_SIZE(leaves_with_subleaves);

    /* Get maximum basic and and extended CPUID leaves */
    cpu_x86_cpuid(env, 0, 0, &max_basic_leaf, &ebx, &ecx, &edx);
    cpu_x86_cpuid(env, 0x80000000, 0, &max_extended_leaf, &ebx, &ecx, &edx);

    /* Collect basic leaves (0x0 to max_basic_leaf) */
    for (leaf = 0; leaf <= max_basic_leaf; leaf++) {
        bool has_subleaves = false;
        for (int i = 0; i < n_subleaf_leaves; i++) {
            if (leaf == leaves_with_subleaves[i]) {
                has_subleaves = true;
                break;
            }
        }

        if (!has_subleaves) {
            cpu_x86_cpuid(env, leaf, 0, &eax, &ebx, &ecx, &edx);
            add_cpuid_entry(cpuid_entries, leaf, 0, eax, ebx, ecx, edx);
            continue;
        }

        /*
         * Valid XSAVE components can exist at a higher index se we need to set
         * all subleaves for leaf 0x0d, even if we encounter an empty one.
         */
        if (leaf == 0x0d) {
            for (subleaf = 0; subleaf <= 63; subleaf++) {
                cpu_x86_cpuid(env, leaf, subleaf, &eax, &ebx, &ecx, &edx);
                add_cpuid_entry(cpuid_entries, leaf, subleaf,
                                eax, ebx, ecx, edx);
            }
            continue;
        }

        /*
         * Valid subleaves for are reported in 7.0:EAX. We need to register all
         * subleaves to the maximum subleaf, even if they are 0. Otherwise the
         * host will supply its own values for a unregistered subleaf, which
         * can result in an inconsistent feature set.
         */
        if (leaf == 0x07) {
            cpu_x86_cpuid(env, leaf, 0, &max_subleaf_7, &ebx, &ecx, &edx);
            for (subleaf = 0; subleaf <= max_subleaf_7; subleaf++) {
                cpu_x86_cpuid(env, leaf, subleaf, &eax, &ebx, &ecx, &edx);
                add_cpuid_entry(cpuid_entries, leaf, subleaf,
                                eax, ebx, ecx, edx);
            }
            continue;
        }

        subleaf = 0;
        while (subleaf < max_subleaf) {
            cpu_x86_cpuid(env, leaf, subleaf, &eax, &ebx, &ecx, &edx);

            /* register the "terminator" to the guest, before breaking */
            add_cpuid_entry(cpuid_entries, leaf, subleaf, eax, ebx, ecx, edx);
            if (eax == 0 && ebx == 0 && ecx == 0 && edx == 0) {
                break;
            }
            subleaf++;
        }
    }

    /* Collect extended leaves (0x80000000 to max_extended_leaf) */
    for (leaf = 0x80000000; leaf <= max_extended_leaf; leaf++) {
        cpu_x86_cpuid(env, leaf, 0, &eax, &ebx, &ecx, &edx);
        add_cpuid_entry(cpuid_entries, leaf, 0, eax, ebx, ecx, edx);
    }
}

static int register_intercept_result_cpuid_entry(const CPUState *cpu,
                                                 uint8_t subleaf_specific,
                                                 uint8_t always_override,
                                                 uint32_t ebx_mask,
                                                 struct hv_cpuid_entry *entry)
{
    int ret;
    int vp_index = cpu->cpu_index;
    int cpu_fd = mshv_vcpufd(cpu);

    struct hv_register_x64_cpuid_result_parameters cpuid_params = {
        .input.eax = entry->function,
        .input.ecx = entry->index,
        .input.subleaf_specific = subleaf_specific,
        .input.always_override = always_override,
        .input.padding = 0,
        /*
         * Masks specify which bits to override. Set to 0xFFFFFFFF to
         * override all bits with the values from the QEMU CPU model.
         * A mask of 0 lets the hypervisor supply its own value.
         */
        .result.eax = entry->eax,
        .result.eax_mask = 0xFFFFFFFF,
        .result.ebx = entry->ebx,
        .result.ebx_mask = ebx_mask,
        .result.ecx = entry->ecx,
        .result.ecx_mask = 0xFFFFFFFF,
        .result.edx = entry->edx,
        .result.edx_mask = 0xFFFFFFFF,
    };
    union hv_register_intercept_result_parameters parameters = {
        .cpuid = cpuid_params,
    };

    hv_input_register_intercept_result in = {0};
    in.vp_index = vp_index;
    in.intercept_type = HV_INTERCEPT_TYPE_X64_CPUID;
    in.parameters = parameters;

    struct mshv_root_hvcall args = {0};
    args.code   = HVCALL_REGISTER_INTERCEPT_RESULT;
    args.in_sz  = sizeof(in);
    args.in_ptr = (uint64_t)&in;

    ret = mshv_hvcall(cpu_fd, &args);
    if (ret < 0) {
        error_report("failed to register intercept result for cpuid");
        return -1;
    }

    return 0;
}

static int register_intercept_result_cpuid(const CPUState *cpu,
                                           struct hv_cpuid *cpuid)
{
    int ret = 0, entry_ret;
    struct hv_cpuid_entry *entry;
    uint8_t subleaf_specific, always_override;
    uint32_t ebx_mask;

    for (size_t i = 0; i < cpuid->nent; i++) {
        entry = &cpuid->entries[i];

        /* set defaults */
        subleaf_specific = 0;
        always_override = 1;
        ebx_mask = 0xFFFFFFFF;

        /*
         * Intel
         * 0xb - Extended Topology Enumeration Leaf
         * 0x1f - V2 Extended Topology Enumeration Leaf
         * AMD
         * 0x8000_001e - Processor Topology Information
         * 0x8000_0026 - Extended CPU Topology
         */
        if (entry->function == 0xb ||
            entry->function == 0x1f ||
            entry->function == 0x8000001e ||
            entry->function == 0x80000026) {
            subleaf_specific = 1;
            always_override = 1;
        /*
         * Feature enumeration leaves (subleaf-specific)
         * 0x04: Deterministic Cache Parameters
         * 0x07: Structured Extended Feature Flags
         * 0x0D: Processor Extended State Enumeration
         * 0x0F: Platform QoS Monitoring
         * 0x10: Platform QoS Enforcement
         */
        } else if (entry->function == 0x04 ||
                   entry->function == 0x07 ||
                   entry->function == 0x0d ||
                   entry->function == 0x0f ||
                   entry->function == 0x10) {
            subleaf_specific = 1;
            always_override = 1;
        /* Basic feature leaves (no subleaves) */
        } else if (entry->function == 0x00000001 ||
                   entry->function == 0x80000000 ||
                   entry->function == 0x80000001 ||
                   entry->function == 0x80000008) {
            subleaf_specific = 0;
            always_override = 1;
        }

        /*
         * CPUID[0xD,0].EBX and CPUID[0xD,1].EBX report the XSAVE area
         * size based on features currently enabled in XCR0/XSS. These
         * values are dynamic and must not be overridden with static
         * results from the QEMU CPU model. Setting ebx_mask to 0 lets
         * the hypervisor supply EBX based on the guest's actual state.
         */
        if (entry->function == 0x0d &&
           (entry->index == 0 || entry->index == 1)) {
            ebx_mask = 0;
        }

        entry_ret = register_intercept_result_cpuid_entry(cpu,
                                                          subleaf_specific,
                                                          always_override,
                                                          ebx_mask,
                                                          entry);
        if ((entry_ret < 0) && (ret == 0)) {
            ret = entry_ret;
        }
    }

    return ret;
}

static int init_cpuid2(const CPUState *cpu)
{
    int ret;
    size_t n_entries, cpuid_size;
    struct hv_cpuid *cpuid;
    struct hv_cpuid_entry *entry;
    GList *entries = NULL;

    collect_cpuid_entries(cpu, &entries);
    n_entries = g_list_length(entries);

    cpuid_size = sizeof(struct hv_cpuid)
        + n_entries * sizeof(struct hv_cpuid_entry);

    cpuid = g_malloc0(cpuid_size);
    cpuid->nent = n_entries;
    cpuid->padding = 0;

    for (size_t i = 0; i < n_entries; i++) {
        entry = g_list_nth_data(entries, i);
        cpuid->entries[i] = *entry;
        g_free(entry);
    }
    g_list_free(entries);

    ret = register_intercept_result_cpuid(cpu, cpuid);
    g_free(cpuid);
    if (ret < 0) {
        return ret;
    }

    return 0;
}

static inline void populate_hv_segment_reg(SegmentCache *seg,
                                           hv_x64_segment_register *hv_reg)
{
    uint32_t flags = seg->flags;

    hv_reg->base = seg->base;
    hv_reg->limit = seg->limit;
    hv_reg->selector = seg->selector;
    hv_reg->segment_type = (flags >> DESC_TYPE_SHIFT) & 0xF;
    hv_reg->non_system_segment = (flags & DESC_S_MASK) != 0;
    hv_reg->descriptor_privilege_level = (flags >> DESC_DPL_SHIFT) & 0x3;
    hv_reg->present = (flags & DESC_P_MASK) != 0;
    hv_reg->reserved = 0;
    hv_reg->available = (flags & DESC_AVL_MASK) != 0;
    hv_reg->_long = (flags >> DESC_L_SHIFT) & 0x1;
    hv_reg->_default = (flags >> DESC_B_SHIFT) & 0x1;
    hv_reg->granularity = (flags & DESC_G_MASK) != 0;
}

static inline void populate_hv_table_reg(const struct SegmentCache *seg,
                                         hv_x64_table_register *hv_reg)
{
    memset(hv_reg, 0, sizeof(*hv_reg));

    hv_reg->base = seg->base;
    hv_reg->limit = seg->limit;
}

static int set_special_regs(const CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    struct hv_register_assoc assocs[ARRAY_SIZE(SPECIAL_REGISTER_NAMES)];
    size_t n_regs = ARRAY_SIZE(SPECIAL_REGISTER_NAMES);
    int ret;

    /* set names */
    for (size_t i = 0; i < n_regs; i++) {
        assocs[i].name = SPECIAL_REGISTER_NAMES[i];
    }
    populate_hv_segment_reg(&env->segs[R_CS], &assocs[0].value.segment);
    populate_hv_segment_reg(&env->segs[R_DS], &assocs[1].value.segment);
    populate_hv_segment_reg(&env->segs[R_ES], &assocs[2].value.segment);
    populate_hv_segment_reg(&env->segs[R_FS], &assocs[3].value.segment);
    populate_hv_segment_reg(&env->segs[R_GS], &assocs[4].value.segment);
    populate_hv_segment_reg(&env->segs[R_SS], &assocs[5].value.segment);
    populate_hv_segment_reg(&env->tr, &assocs[6].value.segment);
    populate_hv_segment_reg(&env->ldt, &assocs[7].value.segment);

    populate_hv_table_reg(&env->gdt, &assocs[8].value.table);
    populate_hv_table_reg(&env->idt, &assocs[9].value.table);

    assocs[10].value.reg64 = env->cr[0];
    assocs[11].value.reg64 = env->cr[2];
    assocs[12].value.reg64 = env->cr[3];
    assocs[13].value.reg64 = env->cr[4];
    assocs[14].value.reg64 = cpu_get_apic_tpr(x86cpu->apic_state);
    assocs[15].value.reg64 = env->efer;
    assocs[16].value.reg64 = cpu_get_apic_base(x86cpu->apic_state);

    ret = mshv_set_generic_regs(cpu, assocs, n_regs);
    if (ret < 0) {
        error_report("failed to set special registers");
        return -1;
    }

    return 0;
}

static int set_fpu(const CPUState *cpu)
{
    struct hv_register_assoc assocs[ARRAY_SIZE(FPU_REGISTER_NAMES)];
    union hv_register_value *value;
    union hv_x64_fp_control_status_register *ctrl_status;
    union hv_x64_xmm_control_status_register *xmm_ctrl_status;
    int ret;
    size_t n_regs = ARRAY_SIZE(FPU_REGISTER_NAMES);
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    size_t i, fp_i;
    bool valid;

    /* first 16 registers are xmm0-xmm15 */
    for (i = 0; i < 16; i++) {
        assocs[i].name = FPU_REGISTER_NAMES[i];
        value = &assocs[i].value;
        value->reg128.low_part  = env->xmm_regs[i].ZMM_Q(0);
        value->reg128.high_part = env->xmm_regs[i].ZMM_Q(1);
    }

    /* next 8 registers are fp_mmx0-fp_mmx7 */
    for (i = 16; i < 24; i++) {
        fp_i = (i - 16);
        assocs[i].name = FPU_REGISTER_NAMES[i];
        value = &assocs[i].value;
        value->fp.mantissa        = env->fpregs[fp_i].d.low;
        value->fp.biased_exponent = env->fpregs[fp_i].d.high & 0x7FFF;
        value->fp.sign            = (env->fpregs[fp_i].d.high >> 15) & 0x1;
        value->fp.reserved        = 0;
    }

    /* last two registers are fp_control_status and xmm_control_status */
    assocs[24].name = FPU_REGISTER_NAMES[24];
    value = &assocs[24].value;
    ctrl_status = &value->fp_control_status;

    ctrl_status->fp_control = env->fpuc;
    /* bits 11,12,13 are the top of stack pointer */
    ctrl_status->fp_status = (env->fpus & ~0x3800) | ((env->fpstt & 0x7) << 11);

    ctrl_status->fp_tag = 0;
    for (i = 0; i < 8; i++) {
        valid = (env->fptags[i] == 0);
        if (valid) {
            ctrl_status->fp_tag |= (1u << i);
        }
    }

    ctrl_status->reserved = 0;
    ctrl_status->last_fp_op = env->fpop;
    ctrl_status->last_fp_rip = env->fpip;

    assocs[25].name = FPU_REGISTER_NAMES[25];
    value = &assocs[25].value;
    xmm_ctrl_status = &value->xmm_control_status;
    xmm_ctrl_status->xmm_status_control = env->mxcsr;
    xmm_ctrl_status->xmm_status_control_mask = 0x0000ffff;
    xmm_ctrl_status->last_fp_rdp = env->fpdp;

    ret = mshv_set_generic_regs(cpu, assocs, n_regs);
    if (ret < 0) {
        error_report("failed to set fpu registers");
        return -1;
    }

    return 0;
}

static int set_xc_reg(const CPUState *cpu)
{
    int ret;
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;

    struct hv_register_assoc assoc = {
        .name = HV_X64_REGISTER_XFEM,
        .value.reg64 = env->xcr0,
    };

    ret = mshv_set_generic_regs(cpu, &assoc, 1);
    if (ret < 0) {
        error_report("failed to set xcr0");
        return -errno;
    }
    return 0;
}

static int set_synic_state(const CPUState *cpu)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    int cpu_fd = mshv_vcpufd(cpu);
    int ret;

    ret = mshv_set_synthetic_timers(cpu_fd, env->hv_synthetic_timers_state);
    if (ret < 0) {
        error_report("failed to set synthetic timers state");
        return -1;
    }

    /* SIMP/SIEFP can only be written when SynIC is enabled */
    if (!mshv_synic_enabled(cpu)) {
        return 0;
    }

    ret = mshv_set_simp(cpu_fd, env->hv_simp_page);
    if (ret < 0) {
        error_report("failed to set simp state");
        return -1;
    }

    ret = mshv_set_siefp(cpu_fd, env->hv_siefp_page);
    if (ret < 0) {
        error_report("failed to set siefp state");
        return -1;
    }

    return 0;
}

/*
 * The put_state param is passed to decide whether we need a full restoration
 * of all registers (e.g. after a migration ) or just a subset during runtime
 * (e.g after "info registers"). The latter should avoid writing registers that
 * cause a side-effect.
 */
int mshv_arch_store_vcpu_state(const CPUState *cpu, MshvPutState put_state)
{
    int ret;

    ret = set_standard_regs(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = set_special_regs(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = set_xc_reg(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = set_xsave_state(cpu);
    if (ret < 0) {
        return ret;
    }

    /* INVARIANT: special regs (APIC_BASE) must be restored before LAPIC */
    ret = mshv_set_lapic(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = mshv_set_msrs(cpu, put_state);
    if (ret < 0) {
        return ret;
    }

    /* INVARIANT: legacy FPU state must be restored after XSAVE */
    ret = set_fpu(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = set_synic_state(cpu);
    if (ret < 0) {
        return ret;
    }

    ret = set_vcpu_events(cpu);
    if (ret < 0) {
        return ret;
    }

    return 0;
}

int mshv_arch_set_partition_msrs(const CPUState *cpu)
{
    CPUX86State *env = &X86_CPU(cpu)->env;
    struct hv_register_assoc assocs[] = {
        { .name = HV_REGISTER_GUEST_OS_ID,
          .value.reg64 = env->msr_hv_guest_os_id },
        { .name = HV_REGISTER_REFERENCE_TSC,
          .value.reg64 = env->msr_hv_tsc },
        { .name = HV_X64_REGISTER_HYPERCALL,
          .value.reg64 = env->msr_hv_hypercall },
    };

    return mshv_set_generic_regs(cpu, assocs, ARRAY_SIZE(assocs));
}

void mshv_arch_amend_proc_features(
    union hv_partition_synthetic_processor_features *features)
{
    features->access_guest_idle_reg = 1;
}

void mshv_arch_disable_partition_proc_features(
     union hv_partition_processor_features *disabled_features)
{
    disabled_features->la57_support = 1;
}

static int set_memory_info(const struct hyperv_message *msg,
                           struct hv_x64_memory_intercept_message *info)
{
    if (msg->header.message_type != HVMSG_GPA_INTERCEPT
            && msg->header.message_type != HVMSG_UNMAPPED_GPA
            && msg->header.message_type != HVMSG_UNACCEPTED_GPA) {
        error_report("invalid message type");
        return -1;
    }
    memcpy(info, msg->payload, sizeof(*info));

    return 0;
}

static void emulate_instruction(CPUState *cpu,
                               const uint8_t *insn_bytes, size_t insn_len,
                               uint64_t gva, uint64_t gpa)
{
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = &x86_cpu->env;
    struct x86_decode decode = { 0 };
    x86_insn_stream stream = { .bytes = insn_bytes, .len = insn_len };

    load_regs(cpu);

    decode_instruction_stream(env, &decode, &stream);
    exec_instruction(env, &decode);

    store_regs(cpu);
}

static int handle_mmio(CPUState *cpu, const struct hyperv_message *msg,
                       MshvVmExit *exit_reason)
{
    struct hv_x64_memory_intercept_message info = { 0 };
    size_t insn_len;
    uint8_t access_type;
    uint8_t *instruction_bytes;
    int ret;

    ret = set_memory_info(msg, &info);
    if (ret < 0) {
        error_report("failed to convert message to memory info");
        return -1;
    }
    insn_len = info.instruction_byte_count;
    access_type = info.header.intercept_access_type;

    if (access_type == HV_X64_INTERCEPT_ACCESS_TYPE_EXECUTE) {
        error_report("invalid intercept access type: execute");
        return -1;
    }

    if (insn_len > 16) {
        error_report("invalid mmio instruction length: %zu", insn_len);
        return -1;
    }

    trace_mshv_handle_mmio(info.guest_virtual_address,
                           info.guest_physical_address,
                           info.instruction_byte_count, access_type);

    instruction_bytes = info.instruction_bytes;

    emulate_instruction(cpu, instruction_bytes, insn_len,
                              info.guest_virtual_address,
                              info.guest_physical_address);

    *exit_reason = MshvVmExitIgnore;

    return 0;
}

static int set_ioport_info(const struct hyperv_message *msg,
                           hv_x64_io_port_intercept_message *info)
{
    if (msg->header.message_type != HVMSG_X64_IO_PORT_INTERCEPT) {
        error_report("Invalid message type");
        return -1;
    }
    memcpy(info, msg->payload, sizeof(*info));

    return 0;
}

static int set_x64_registers(const CPUState *cpu, const uint32_t *names,
                             const uint64_t *values)
{

    hv_register_assoc assocs[2];
    int ret;

    for (size_t i = 0; i < ARRAY_SIZE(assocs); i++) {
        assocs[i].name = names[i];
        assocs[i].value.reg64 = values[i];
    }

    ret = mshv_set_generic_regs(cpu, assocs, ARRAY_SIZE(assocs));
    if (ret < 0) {
        error_report("failed to set x64 registers");
        return -1;
    }

    return 0;
}

static inline MemTxAttrs get_mem_attrs(bool is_secure_mode)
{
    MemTxAttrs memattr = {0};
    memattr.secure = is_secure_mode;
    return memattr;
}

static void pio_read(uint64_t port, uint8_t *data, uintptr_t size,
                     bool is_secure_mode)
{
    int ret = 0;
    MemTxAttrs memattr = get_mem_attrs(is_secure_mode);
    ret = address_space_rw(&address_space_io, port, memattr, (void *)data, size,
                           false);
    if (ret != MEMTX_OK) {
        error_report("Failed to read from port %lx: %d", port, ret);
        abort();
    }
}

static int pio_write(uint64_t port, const uint8_t *data, uintptr_t size,
                     bool is_secure_mode)
{
    int ret = 0;
    MemTxAttrs memattr = get_mem_attrs(is_secure_mode);
    ret = address_space_rw(&address_space_io, port, memattr, (void *)data, size,
                           true);
    return ret;
}

static int handle_pio_non_str(CPUState *cpu,
                              hv_x64_io_port_intercept_message *info)
{
    size_t len = info->access_info.access_size;
    uint8_t access_type = info->header.intercept_access_type;
    int ret;
    uint32_t val, eax;
    const uint32_t eax_mask =  0xffffffffu >> (32 - len * 8);
    size_t insn_len;
    uint64_t rip;
    uint32_t reg_names[2];
    uint64_t reg_values[2];
    uint16_t port = info->port_number;
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = &x86_cpu->env;

    if (access_type == HV_X64_INTERCEPT_ACCESS_TYPE_WRITE) {
        union {
            uint32_t u32;
            uint8_t bytes[4];
        } conv;

        /* convert the first 4 bytes of rax to bytes */
        conv.u32 = (uint32_t)info->rax;
        /* secure mode is set to false */
        ret = pio_write(port, conv.bytes, len, false);
        if (ret < 0) {
            error_report("Failed to write to io port");
            return -1;
        }
    } else {
        uint8_t data[4] = { 0 };
        /* secure mode is set to false */
        pio_read(info->port_number, data, len, false);

        /* Preserve high bits in EAX, but clear out high bits in RAX */
        val = *(uint32_t *)data;
        eax = (((uint32_t)info->rax) & ~eax_mask) | (val & eax_mask);
        info->rax = (uint64_t)eax;
    }

    insn_len = info->header.instruction_length;

    /* Advance RIP and update RAX */
    rip = info->header.rip + insn_len;

    if (cpu->vcpu_dirty) {
        env->eip = rip;
        if (access_type != HV_X64_INTERCEPT_ACCESS_TYPE_WRITE) {
            /*
             * For reads, merge the I/O result into the current RAX.
             * Use env->regs[R_EAX] as the base since a device handler
             * (e.g. vmport) may have called cpu_synchronize_state()
             * and modified registers.
             */
            eax = (((uint32_t)env->regs[R_EAX]) & ~eax_mask)
                  | (val & eax_mask);
            env->regs[R_EAX] = (uint64_t)eax;
        }
        /* Sync modified standard registers back and clear dirty. */
        store_regs(cpu);
        cpu->vcpu_dirty = false;
    } else {
        reg_names[0] = HV_X64_REGISTER_RIP;
        reg_values[0] = rip;
        reg_names[1] = HV_X64_REGISTER_RAX;
        reg_values[1] = info->rax;

        ret = set_x64_registers(cpu, reg_names, reg_values);
        if (ret < 0) {
            error_report("Failed to set x64 registers");
            return -1;
        }
    }

    return 0;
}

static int read_memory(const CPUState *cpu, uint64_t initial_gva,
                       uint64_t initial_gpa, uint64_t gva, uint8_t *data,
                       size_t len)
{
    int ret;
    uint64_t gpa, flags;
    uint64_t cur_gva = gva;
    size_t page_left, chunk;
    uint8_t *cur_data = data;

    /*
     * If the read spans multiple pages,
     * we need to translate and read each page separately
     */
    while (len > 0) {
        page_left = HV_HYP_PAGE_SIZE - (cur_gva & (HV_HYP_PAGE_SIZE - 1));
        chunk = MIN(len, page_left);

        if (cur_gva == initial_gva) {
            gpa = initial_gpa;
        } else {
            flags = HV_TRANSLATE_GVA_VALIDATE_READ;
            ret = translate_gva(cpu, cur_gva, &gpa, flags);
            if (ret < 0) {
                return -1;
            }
        }

        ret = mshv_guest_mem_read(gpa, cur_data, chunk,
                                  false, false);
        if (ret < 0) {
            error_report("failed to read guest mem");
            return -1;
        }

        cur_gva += chunk;
        cur_data += chunk;
        len -= chunk;
    }

    return 0;
}

static int write_memory(const CPUState *cpu, uint64_t gva, const uint8_t *data,
                        size_t len)
{
    int ret;
    uint64_t gpa, flags;
    uint64_t cur_gva = gva;
    size_t page_left, chunk;
    const uint8_t *cur_data = data;

    /*
     * If the write spans multiple pages,
     * we need to translate and write each page separately
     */
    while (len > 0) {
        page_left = HV_HYP_PAGE_SIZE - (cur_gva & (HV_HYP_PAGE_SIZE - 1));
        chunk = MIN(len, page_left);

        flags = HV_TRANSLATE_GVA_VALIDATE_WRITE;
        ret = translate_gva(cpu, cur_gva, &gpa, flags);
        if (ret < 0) {
            error_report("failed to translate gva to gpa");
            return -1;
        }

        ret = mshv_guest_mem_write(gpa, cur_data, chunk, false);
        if (ret != MEMTX_OK) {
            error_report("failed to write to mmio");
            return -1;
        }

        cur_gva += chunk;
        cur_data += chunk;
        len -= chunk;
    }

    return 0;
}

static int handle_pio_str_write(CPUState *cpu,
                                hv_x64_io_port_intercept_message *info,
                                size_t repeat, uint16_t port,
                                bool direction_flag)
{
    int ret;
    uint64_t src;
    uint8_t data[4] = { 0 };
    size_t len = info->access_info.access_size;

    src = linear_addr(cpu, info->rsi, R_DS);

    for (size_t i = 0; i < repeat; i++) {
        ret = read_memory(cpu, 0, 0, src, data, len);
        if (ret < 0) {
            error_report("Failed to read memory");
            return -1;
        }
        ret = pio_write(port, data, len, false);
        if (ret < 0) {
            error_report("Failed to write to io port");
            return -1;
        }
        src += direction_flag ? -len : len;
        info->rsi += direction_flag ? -len : len;
    }

    return 0;
}

static int handle_pio_str_read(CPUState *cpu,
                               hv_x64_io_port_intercept_message *info,
                               size_t repeat, uint16_t port,
                               bool direction_flag)
{
    int ret;
    uint64_t dst;
    size_t len = info->access_info.access_size;
    uint8_t data[4] = { 0 };

    dst = linear_addr(cpu, info->rdi, R_ES);

    for (size_t i = 0; i < repeat; i++) {
        pio_read(port, data, len, false);

        ret = write_memory(cpu, dst, data, len);
        if (ret < 0) {
            error_report("Failed to write memory");
            return -1;
        }
        dst += direction_flag ? -len : len;
        info->rdi += direction_flag ? -len : len;
    }

    return 0;
}

static int handle_pio_str(CPUState *cpu, hv_x64_io_port_intercept_message *info)
{
    uint8_t access_type = info->header.intercept_access_type;
    uint16_t port = info->port_number;
    bool repop = info->access_info.rep_prefix == 1;
    size_t repeat = repop ? info->rcx : 1;
    size_t insn_len = info->header.instruction_length;
    uint64_t rip;
    bool direction_flag;
    uint32_t reg_names[3];
    uint64_t reg_values[3];
    int ret;
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = &x86_cpu->env;

    load_regs(cpu);

    direction_flag = (env->eflags & DESC_E_MASK) != 0;

    if (access_type == HV_X64_INTERCEPT_ACCESS_TYPE_WRITE) {
        ret = handle_pio_str_write(cpu, info, repeat, port, direction_flag);
        if (ret < 0) {
            error_report("Failed to handle pio str write");
            return -1;
        }
        reg_names[0] = HV_X64_REGISTER_RSI;
        reg_values[0] = info->rsi;
    } else {
        ret = handle_pio_str_read(cpu, info, repeat, port, direction_flag);
        if (ret < 0) {
            error_report("Failed to handle pio str read");
            return -1;
        }
        reg_names[0] = HV_X64_REGISTER_RDI;
        reg_values[0] = info->rdi;
    }

    rip = info->header.rip + insn_len;

    if (cpu->vcpu_dirty) {
        env->eip = rip;
        if (access_type == HV_X64_INTERCEPT_ACCESS_TYPE_WRITE) {
            env->regs[R_ESI] = info->rsi;
        } else {
            env->regs[R_EDI] = info->rdi;
        }
        /* Sync modified standard registers back and clear dirty. */
        store_regs(cpu);
        cpu->vcpu_dirty = false;
    } else {
        reg_names[1] = HV_X64_REGISTER_RIP;
        reg_values[1] = rip;

        ret = set_x64_registers(cpu, reg_names, reg_values);
        if (ret < 0) {
            error_report("Failed to set x64 registers");
            return -1;
        }
    }

    return 0;
}

static int handle_pio(CPUState *cpu, const struct hyperv_message *msg)
{
    struct hv_x64_io_port_intercept_message info = { 0 };
    int ret;

    ret = set_ioport_info(msg, &info);
    if (ret < 0) {
        error_report("Failed to convert message to ioport info");
        return -1;
    }

    if (info.access_info.string_op) {
        return handle_pio_str(cpu, &info);
    }

    return handle_pio_non_str(cpu, &info);
}

/* Re-inject a guest-owned #DB via a pending event */
static int reinject_exception(CPUState *cpu,
    const struct hv_x64_exception_intercept_message *info)
{
    hv_register_assoc assoc = { .name = HV_REGISTER_PENDING_EVENT0 };

    assoc.value.pending_exception_event.event_pending = 1;
    assoc.value.pending_exception_event.event_type =
        HV_X64_PENDING_EVENT_EXCEPTION;
    assoc.value.pending_exception_event.exception_parameter =
        info->exception_parameter;
    assoc.value.pending_exception_event.vector = info->exception_vector;

    return mshv_set_generic_regs(cpu, &assoc, 1);
}

/* Check if the intercepted #DB has been set by gdb. */
static bool is_debug_exception(CPUState *cpu, const hv_message *msg)
{
    struct hv_x64_exception_intercept_message *info = (void *)msg->payload;

    /* Only #DB is intercepted */
    if (info->exception_vector != EXCP01_DB) {
        return false;
    }

    /* INT1 hit: RIP points at the breakpoint */
    if (mshv_find_sw_breakpoint(cpu, info->header.rip) != NULL) {
        return true;
    }

    /* Check if single stepping */
    if (cpu_single_stepping(cpu)) {
        return true;
    }

    /* The guest's own #DB; caller re-injects it. */
    return false;
}

static int handle_exception_interrupt(CPUState *cpu,
                                       const struct hyperv_message *msg,
                                       MshvVmExit *exit_reason)
{
    int ret;

    if (is_debug_exception(cpu, msg)) {
        /* Exit early reporting debug exception */
        *exit_reason = MshvVmExitDebug;
        return 0;
    }

    /* Not ours - hand the #DB back to the guest and keep running. */
    ret = reinject_exception(cpu,
        (struct hv_x64_exception_intercept_message *) msg->payload);
    if (ret < 0) {
        error_report("failed to reinject exception on vcpu %d",
                     cpu->cpu_index);
        return -1;
    }

    *exit_reason = MshvVmExitIgnore;

    return 0;
}

static int set_pic_interrupt_window(CPUState *cpu, bool enabled)
{
    union hv_x64_deliverability_notifications_register notifications = { 0 };
    struct hv_register_assoc assoc = { 0 };
    AccelCPUState *cpu_state = cpu->accel;
    int ret;

    notifications.interrupt_notification = enabled;

    assoc.name        = HV_REGISTER_DELIVERABILITY_NOTIFICATIONS;
    assoc.value.reg64 = notifications.as_uint64;

    /* we are already waiting for a PIC interrupt window */
    if (cpu_state->pic_interrupt_window == enabled) {
        return 0;
    }

    trace_mshv_set_pic_interrupt_window(cpu->cpu_index, enabled);

    ret = mshv_set_generic_regs(cpu, &assoc, 1);
    if (ret < 0) {
        error_report("failed to set deliverability notifications register");
        return ret;
    }

    cpu_state->pic_interrupt_window = enabled;
    return 0;
}

static inline int request_pic_interrupt_window(CPUState *cpu)
{
    return set_pic_interrupt_window(cpu, true);
}

static inline int clear_pic_interrupt_window(CPUState *cpu)
{
    return set_pic_interrupt_window(cpu, false);
}

static int handle_interrupt_deliverable(CPUState *cpu,
                                        const struct hyperv_message *msg)
{
    CPUX86State *env = &X86_CPU(cpu)->env;
    struct hv_x64_interruption_deliverable_message info;
    union hv_x64_pending_ext_int_event event = { 0 };
    struct hv_register_assoc assocs[2] = { 0 };
    struct hv_register_assoc *event_assoc = &assocs[0],
                             *activity_assoc = &assocs[1];
    union hv_internal_activity_register activity;
    bool is_suspended;
    int ret, vector;

    memcpy(&info, msg->payload, sizeof(info));
    if (info.deliverable_type != MSHV_HV_INTERRUPTION_TYPE_EXT_INT) {
        error_report("unexpected deliverable interruption type %u",
                     info.deliverable_type);
        return -1;
    }

    ret = clear_pic_interrupt_window(cpu);
    if (ret < 0) {
        error_report("failed to clear PIC interrupt window");
        return -1;
    }

    bql_lock();
    cpu_reset_interrupt(cpu, CPU_INTERRUPT_HARD);
    vector = cpu_get_pic_interrupt(env);
    bql_unlock();

    /* vector == -1 means the PIC has no longer a pending interrupt */
    if (vector < 0) {
        return 0;
    }

    trace_mshv_pic_interrupt(cpu->cpu_index, vector);

    /* we check whether the vcpu is halted first */
    activity_assoc->name = HV_REGISTER_INTERNAL_ACTIVITY_STATE;
    ret = mshv_get_generic_regs(cpu, activity_assoc, 1);
    if (ret < 0) {
        error_report("failed to read activity state before PIC delivery");
        return -1;
    }

    event.event_pending = 1;
    event.event_type    = HV_X64_PENDING_EVENT_EXT_INT;
    event.vector        = vector;

    event_assoc->name                        = HV_REGISTER_PENDING_EVENT0;
    event_assoc->value.pending_ext_int_event = event;

    /*
     * If the vcpu was hlt suspended we clear the suspend bit, otherwise we
     * only set the pending event.
     */
    activity = activity_assoc->value.internal_activity;
    is_suspended = activity.halt_suspend;
    if (is_suspended) {
        activity.halt_suspend = 0;
        activity_assoc->value.internal_activity = activity;
    }

    ret = mshv_set_generic_regs(cpu, assocs, is_suspended ? 2 : 1);
    if (ret < 0) {
        error_report("failed to set pending event%s",
                     is_suspended ? " and activity state" : "");
        return ret;
    }

    return 0;
}

/*
 * Flip RFLAGS.TF like WHPX. Set it only on the live register, not env->eflags,
 * so a later store won't put it back.
 */
static int arch_set_single_step(CPUState *cpu, bool enable)
{
    X86CPU *x86cpu = X86_CPU(cpu);
    CPUX86State *env = &x86cpu->env;
    hv_register_assoc assoc = { .name = HV_X64_REGISTER_RFLAGS };
    uint64_t rflags;
    int ret;

    if (env->regs_page && env->regs_page->isvalid != 0) {
        rflags = env->regs_page->rflags;
        rflags = enable ? (rflags | TF_MASK) : (rflags & ~TF_MASK);
        env->regs_page->rflags = rflags;
        env->regs_page->dirty |= (1u << HV_X64_REGISTER_CLASS_FLAGS);
        return 0;
    }

    ret = mshv_get_generic_regs(cpu, &assoc, 1);
    if (ret < 0) {
        return ret;
    }
    rflags = assoc.value.reg64;
    rflags = enable ? (rflags | TF_MASK) : (rflags & ~TF_MASK);
    assoc.value.reg64 = rflags;
    return mshv_set_generic_regs(cpu, &assoc, 1);
}

int mshv_run_vcpu(int vm_fd, CPUState *cpu, hv_message *msg, MshvVmExit *exit)
{
    int ret;
    int cpu_fd = mshv_vcpufd(cpu);
    bool single_step;

    /* enable single stepping by flipping RFLAGS.TF */
    single_step = cpu_single_stepping(cpu);
    if (single_step) {
        ret = arch_set_single_step(cpu, true);
        if (ret < 0) {
            error_report("Failed to arm single-step (TF) on vcpu %d: %s",
                         cpu->cpu_index, strerror(-ret));
            *exit = MshvVmExitShutdown;
            return -1;
        }
    }

    if (cpu_test_interrupt(cpu, CPU_INTERRUPT_HARD)) {
        ret = request_pic_interrupt_window(cpu);
        if (ret < 0) {
            error_report("failed to request PIC interrupt window");
            return -1;
        }
    }

    ret = ioctl(cpu_fd, MSHV_RUN_VP, msg);
    if (ret < 0) {
        if (errno == EINTR) {
            *exit = MshvVmExitSpecial;
            return 0;
        }
        error_report("failed to run vCPU: %s", strerror(errno));
        return -errno;
    }

    /* disable single stepping by flipping RFLAGS.TF */
    if (single_step && arch_set_single_step(cpu, false) < 0) {
        error_report("Failed to clear single-step (TF) on vcpu %d",
                     cpu->cpu_index);
        return -1;
    }

    switch (msg->header.message_type) {
    case HVMSG_UNRECOVERABLE_EXCEPTION:
        *exit = MshvVmExitShutdown;
        return 0;
    case HVMSG_UNMAPPED_GPA:
    case HVMSG_GPA_INTERCEPT:
        ret = handle_mmio(cpu, msg, exit);
        if (ret < 0) {
            error_report("failed to handle mmio");
            return ret;
        }
        return 0;
    case HVMSG_X64_IO_PORT_INTERCEPT:
        ret = handle_pio(cpu, msg);
        if (ret < 0) {
            error_report("failed to handle PIO");
            return ret;
        }
        *exit = MshvVmExitIgnore;
        return 0;
    case HVMSG_X64_EXCEPTION_INTERCEPT:
        bql_lock();
        ret = handle_exception_interrupt(cpu, msg, exit);
        bql_unlock();
        if (ret < 0) {
            error_report("failed to handle exception intercept");
            return -1;
        }
        return 0;
    case HVMSG_X64_INTERRUPTION_DELIVERABLE:
        ret = handle_interrupt_deliverable(cpu, msg);
        if (ret < 0) {
            return ret;
        }
        *exit = MshvVmExitIgnore;
        return 0;
    default:
        break;
    }

    *exit = MshvVmExitIgnore;
    return 0;
}

void mshv_remove_vcpu(int vm_fd, int cpu_fd)
{
    close(cpu_fd);
}

int mshv_arch_insert_sw_breakpoint(CPUState *cpu, struct MshvSwBreakpoint *bp)
{
    static const uint8_t int1 = 0xf1;

    if (cpu_memory_rw_debug(cpu, bp->pc, (uint8_t *)&bp->saved_insn, 1, 0) ||
        cpu_memory_rw_debug(cpu, bp->pc, (uint8_t *)&int1, 1, 1)) {
        return -EINVAL;
    }
    return 0;
}

int mshv_arch_remove_sw_breakpoint(CPUState *cpu, struct MshvSwBreakpoint *bp)
{
    uint8_t int1;

    if (cpu_memory_rw_debug(cpu, bp->pc, &int1, 1, 0)) {
        return -EINVAL;
    }
    if (int1 != 0xf1) {
        return 0;
    }
    if (cpu_memory_rw_debug(cpu, bp->pc, (uint8_t *)&bp->saved_insn, 1, 1)) {
        return -EINVAL;
    }
    return 0;
}

int mshv_create_vcpu(int vm_fd, uint8_t vp_index, int *cpu_fd)
{
    int ret;
    struct mshv_create_vp vp_arg = {
        .vp_index = vp_index,
    };
    ret = ioctl(vm_fd, MSHV_CREATE_VP, &vp_arg);
    if (ret < 0) {
        ret = -errno;
        error_report("failed to create mshv vcpu: %s", strerror(-ret));
        return ret;
    }

    *cpu_fd = ret;

    return 0;
}

static void read_segment_descriptor(CPUState *cpu,
                                    struct x86_segment_descriptor *desc,
                                    enum X86Seg seg_idx)
{
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = &x86_cpu->env;
    SegmentCache *seg = &env->segs[seg_idx];
    uint32_t limit;

    memset(desc, 0, sizeof(struct x86_segment_descriptor));

    desc->type = (seg->flags & DESC_TYPE_MASK) >> DESC_TYPE_SHIFT;
    desc->s    = (seg->flags & DESC_S_MASK)    >> DESC_S_SHIFT;
    desc->dpl  = (seg->flags & DESC_DPL_MASK)  >> DESC_DPL_SHIFT;
    desc->p    = (seg->flags & DESC_P_MASK)    >> DESC_P_SHIFT;
    desc->avl  = (seg->flags & DESC_AVL_MASK)  >> DESC_AVL_SHIFT;
    desc->l    = (seg->flags & DESC_L_MASK)    >> DESC_L_SHIFT;
    desc->db   = (seg->flags & DESC_B_MASK)    >> DESC_B_SHIFT;
    desc->g    = (seg->flags & DESC_G_MASK)    >> DESC_G_SHIFT;

    /*
     * SegmentCache stores the hypervisor-provided value verbatim (populated by
     * load_regs). We need to convert it to format expected by the
     * instruction emulator. We can have a limit value > 0xfffff with
     * granularity of 0 (byte granularity), which is not representable
     * in real x86_segment_descriptor. In this case we set granularity to 1
     * (4k granularity) and shift the limit accordingly.
     *
     * This quirk has been adopted from "whpx_segment_to_x86_description()"
     */

    if (!desc->g && seg->limit <= 0xfffff) {
        limit = seg->limit;
    } else {
        limit = seg->limit >> 12;
        desc->g = 1;
    }

    x86_set_segment_limit(desc, limit);
    x86_set_segment_base(desc, seg->base);
}

static const struct x86_emul_ops mshv_x86_emul_ops = {
    .read_segment_descriptor = read_segment_descriptor,
};

void mshv_init_mmio_emu(void)
{
    init_decoder();
    init_emu(&mshv_x86_emul_ops);
}

void mshv_arch_init_vcpu(CPUState *cpu)
{
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = &x86_cpu->env;
    AccelCPUState *state = cpu->accel;
    size_t page = HV_HYP_PAGE_SIZE, xsave_len;
    void *regs_page;
    void *mem = qemu_memalign(page, 2 * page);
    int ret;
    X86XSaveHeader *header;

    /* get the xsave data size */
    if (cpu == first_cpu) {
        ret = mshv_get_max_xsave_size(mshv_state->vm,
                                      &mshv_state->xsavec_data_size);
        /* If this fails, something is broken */
        assert(ret == 0);
    }

    /* sanity check, to make sure we don't overflow the page */
    QEMU_BUILD_BUG_ON((MAX_REGISTER_COUNT
                      * sizeof(hv_register_assoc)
                      + sizeof(hv_input_get_vp_registers)
                      > HV_HYP_PAGE_SIZE));

    /* mmap the registers page */
    regs_page = mmap(NULL, page, PROT_READ | PROT_WRITE,
                    MAP_SHARED, mshv_vcpufd(cpu),
                    MSHV_VP_MMAP_OFFSET_REGISTERS * page);
    if (regs_page == MAP_FAILED) {
        /* This shouldn't fail, so we treat it as a fatal error */
        error_report("register page mmap failed: %s", strerror(errno));
        abort();
    }
    env->regs_page = (struct hv_vp_register_page *) regs_page;

    if (env->regs_page->version != HV_VP_REGISTER_PAGE_VERSION_1) {
        error_report("register page version mismatch: got %u, expected %u",
                     env->regs_page->version, HV_VP_REGISTER_PAGE_VERSION_1);
        abort();
    }

    state->hvcall_args.base = mem;
    state->hvcall_args.input_page = mem;
    state->hvcall_args.output_page = (uint8_t *)mem + page;

    env->emu_mmio_buf = g_new(char, 4096);

    xsave_len = mshv_state->xsavec_data_size;
    env->xsave_buf = qemu_memalign(page, xsave_len);
    env->xsave_buf_len = xsave_len;
    memset(env->xsave_buf, 0, env->xsave_buf_len);

    /* we need to set the compacted format bit in xsave header for mshv */
    header = (X86XSaveHeader *)(env->xsave_buf + sizeof(X86LegacyXSaveArea));
    header->xcomp_bv = header->xstate_bv | (1ULL << 63);

    /*
     * TODO: populate topology info:
     * X86CPUTopoInfo *topo_info = &env->topo_info;
     */

    ret = init_cpuid2(cpu);
    assert(ret == 0);

    ret = mshv_init_msrs(cpu);
    assert(ret == 0);

    ret = mshv_init_lint(cpu);
    assert(ret == 0);
}

void mshv_arch_destroy_vcpu(CPUState *cpu)
{
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = &x86_cpu->env;
    AccelCPUState *state = cpu->accel;

    /* Unmap the register page */
    if (env->regs_page) {
        munmap(env->regs_page, HV_HYP_PAGE_SIZE);
        env->regs_page = NULL;
    }
    g_free(state->hvcall_args.base);
    state->hvcall_args = (MshvHvCallArgs){0};
    g_clear_pointer(&env->emu_mmio_buf, g_free);

    qemu_vfree(env->xsave_buf);
    env->xsave_buf = NULL;
    env->xsave_buf_len = 0;
}

uint32_t mshv_get_supported_cpuid(uint32_t func, uint32_t idx, int reg)
{
    uint32_t eax, ebx, ecx, edx;
    uint32_t ret = 0;

    host_cpuid(func, idx, &eax, &ebx, &ecx, &edx);
    switch (reg) {
    case R_EAX:
        ret = eax; break;
    case R_EBX:
        ret = ebx; break;
    case R_ECX:
        ret = ecx; break;
    case R_EDX:
        ret = edx; break;
    }

    /* Disable nested virtualization features not yet supported by MSHV */
    if (func == 0x80000001 && reg == R_ECX) {
        ret &= ~CPUID_EXT3_SVM;
    }
    if (func == 0x01       && reg == R_ECX) {
        ret &= ~CPUID_EXT_VMX;
    }

    if (func == 0x07 && idx == 0 && reg == R_ECX) {
        /*
         * LA57 (5-level paging) causes incorrect GVA=>GPA translations
         * in the instruction decoder/emulator. Disable until page table
         * walk in x86_mmu.c works w/ 5-level paging.
         */
        ret &= ~CPUID_7_0_ECX_LA57;
    }

    return ret;
}

/*
 * Default Microsoft Hypervisor behavior for unimplemented MSR is to send a
 * fault to the guest if it tries to access it. It is possible to override
 * this behavior with a more suitable option i.e., ignore writes from the guest
 * and return zero in attempt to read unimplemented.
 */
static int set_unimplemented_msr_action(int vm_fd)
{
    struct hv_input_set_partition_property in = {0};
    struct mshv_root_hvcall args = {0};

    in.property_code  = HV_PARTITION_PROPERTY_UNIMPLEMENTED_MSR_ACTION;
    in.property_value = HV_UNIMPLEMENTED_MSR_ACTION_IGNORE_WRITE_READ_ZERO;

    args.code   = HVCALL_SET_PARTITION_PROPERTY;
    args.in_sz  = sizeof(in);
    args.in_ptr = (uint64_t)&in;

    trace_mshv_hvcall_args("unimplemented_msr_action", args.code, args.in_sz);

    int ret = mshv_hvcall(vm_fd, &args);
    if (ret < 0) {
        error_report("Failed to set unimplemented MSR action");
        return -1;
    }
    return 0;
}

void mshv_arch_reset_vcpu(CPUState *cpu)
{
    mshv_init_synic(cpu);
}

int mshv_arch_post_init_vm(int vm_fd)
{
    int ret;

    ret = set_unimplemented_msr_action(vm_fd);
    if (ret < 0) {
        error_report("Failed to set unimplemented MSR action");
    }

    return ret;
}

static void mshv_cpu_xsave_init(void)
{
    static bool first = true;
    uint32_t eax, ebx, ecx, edx;
    int i;

    if (!first) {
        return;
    }
    first = false;

    /* x87 and SSE states are in the legacy region of the XSAVE area. */
    x86_ext_save_areas[XSTATE_FP_BIT].offset = 0;
    x86_ext_save_areas[XSTATE_SSE_BIT].offset = 0;

    for (i = XSTATE_SSE_BIT + 1; i < XSAVE_STATE_AREA_COUNT; i++) {
        ExtSaveArea *esa = &x86_ext_save_areas[i];

        if (!esa->size) {
            continue;
        }
        host_cpuid(0xd, i, &eax, &ebx, &ecx, &edx);
        if (eax != 0) {
            assert(esa->size == eax);
            esa->offset = ebx;
            esa->ecx = ecx;
        }
    }
}

int mshv_set_vp_state(int cpu_fd, const struct mshv_get_set_vp_state *state)
{
    int ret;

    ret = ioctl(cpu_fd, MSHV_SET_VP_STATE, state);
    if (ret < 0) {
        error_report("failed to set partition state: %s", strerror(errno));
        return -1;
    }

    return 0;
}


int mshv_get_vp_state(int cpu_fd, struct mshv_get_set_vp_state *state)
{
    int ret;

    ret = ioctl(cpu_fd, MSHV_GET_VP_STATE, state);
    if (ret < 0) {
        error_report("failed to get partition state: %s", strerror(errno));
        return -1;
    }

    return 0;
}

static void mshv_cpu_instance_init(CPUState *cs)
{
    X86CPU *cpu = X86_CPU(cs);

    host_cpu_instance_init(cpu);
    mshv_cpu_xsave_init();
}

static void mshv_cpu_accel_class_init(ObjectClass *oc, const void *data)
{
    AccelCPUClass *acc = ACCEL_CPU_CLASS(oc);

    acc->cpu_instance_init = mshv_cpu_instance_init;
}

static const TypeInfo mshv_cpu_accel_type_info = {
    .name = ACCEL_CPU_NAME("mshv"),
    .parent = TYPE_ACCEL_CPU,
    .class_init = mshv_cpu_accel_class_init,
    .abstract = true,
};

static void mshv_cpu_accel_register_types(void)
{
    type_register_static(&mshv_cpu_accel_type_info);
}

type_init(mshv_cpu_accel_register_types);

/*
 * QEMU RISC-V CPU
 *
 * Copyright (c) 2016-2017 Sagar Karandikar, sagark@eecs.berkeley.edu
 * Copyright (c) 2017-2018 SiFive, Inc.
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
#include "qemu/cutils.h"
#include "qemu/qemu-print.h"
#include "qemu/ctype.h"
#include "qemu/log.h"
#include "qemu/guest-random.h"
#include "qemu/atomic.h"
#include "cpu.h"
#include "cpu_vendorid.h"
#include "target/riscv/tcg/csr.h"
#include "internals.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-prop-internal.h"
#include "migration/vmstate.h"
#include "fpu/softfloat-helpers.h"
#include "system/device_tree.h"
#include "system/kvm.h"
#include "system/qtest.h"
#include "system/tcg.h"
#include "kvm/kvm_riscv.h"
#include "tcg/tcg-cpu.h"
#include "disas/capstone.h"
#if !defined(CONFIG_USER_ONLY)
#include "target/riscv/tcg/debug.h"
#endif

/* RISC-V CPU definitions */
static const char riscv_single_letter_exts[] = "IEMAFDQCBPVH";
const uint32_t misa_bits[] = {RVI, RVE, RVM, RVA, RVF, RVD, RVV,
                              RVC, RVS, RVU, RVH, RVG, RVB, 0};
#define RISCV_CPU_MVENDORID 0
#define RISCV_CPU_MIMPID 0
/*
 * marchid allocated for qemu:
 * https://github.com/riscv/riscv-isa-manual/blob/main/marchid.md
 */
#define RISCV_CPU_MARCHID 42

/*
 * From vector_helper.c
 * Note that vector data is stored in host-endian 64-bit chunks,
 * so addressing bytes needs a host-endian fixup.
 */
#if HOST_BIG_ENDIAN
#define BYTE(x)   ((x) ^ 7)
#else
#define BYTE(x)   (x)
#endif

/* SATP bits that are shared between TCG and KVM */
const bool valid_vm_1_10_32[16] = {
    [VM_1_10_MBARE] = true,
    [VM_1_10_SV32] = true
};

const bool valid_vm_1_10_64[16] = {
    [VM_1_10_MBARE] = true,
    [VM_1_10_SV39] = true,
    [VM_1_10_SV48] = true,
    [VM_1_10_SV57] = true
};

bool riscv_cpu_is_32bit(RISCVCPU *cpu)
{
    return riscv_cpu_mxl(&cpu->env) == MXL_RV32;
}

static void cpu_option_add_user_setting(RISCVCPU *cpu, const char *optname)
{
    g_hash_table_add(cpu->user_options, (gpointer)optname);
}

bool riscv_cpu_option_set(RISCVCPU *cpu, const char *optname)
{
    return g_hash_table_contains(cpu->user_options, optname);
}

#ifndef CONFIG_USER_ONLY
/* This is used in runtime only. */
void cpu_set_exception_base(int vp_index, uint64_t address)
{
    RISCVCPU *cpu;
    CPUState *cs = qemu_get_cpu(vp_index);
    if (cs == NULL) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "cpu_set_exception_base: invalid vp_index: %u",
                      vp_index);
        return;
    }
    cpu = RISCV_CPU(cs);
    cpu->env.resetvec = address;
}
#endif

static void riscv_cpu_cfg_merge(RISCVCPUConfig *dest, const RISCVCPUConfig *src)
{
#define BOOL_FIELD(x) dest->x |= src->x;
#define TYPED_FIELD(type, x, default_) if (src->x != default_) dest->x = src->x;
#include "cpu_cfg_fields.h.inc"
}

/* Use this for regular user facing extensions */
#define ISA_EXT_DATA_ENTRY(_name, _min_ver, _prop) \
    {#_name, #_name, _min_ver, CPU_CFG_OFFSET(_prop)}

/*
 * Same as above but for experimental extensions. We'll add a
 * "x-" right after "_name" when creating the user property.
 */
#define ISA_EXPERIMENTAL_EXT_DATA_ENTRY(_name, _min_ver, _prop) \
    {#_name, "x-" #_name, _min_ver, CPU_CFG_OFFSET(_prop)}

/*
 * Internal extensions are extensions we will declare in the
 * riscv,isa DT but they don't have an user property, i.e.
 * users/management can't enable/disable them.
 */
#define ISA_INTERNAL_EXT_DATA_ENTRY(_name, _min_ver, _prop) \
    {#_name, NULL, _min_ver, CPU_CFG_OFFSET(_prop)}

/*
 * Here are the ordering rules of extension naming defined by RISC-V
 * specification :
 * 1. All extensions should be separated from other multi-letter extensions
 *    by an underscore.
 * 2. The first letter following the 'Z' conventionally indicates the most
 *    closely related alphabetical extension category, IMAFDQLCBKJTPVH.
 *    If multiple 'Z' extensions are named, they should be ordered first
 *    by category, then alphabetically within a category.
 * 3. Standard supervisor-level extensions (starts with 'S') should be
 *    listed after standard unprivileged extensions.  If multiple
 *    supervisor-level extensions are listed, they should be ordered
 *    alphabetically.
 * 4. Non-standard extensions (starts with 'X') must be listed after all
 *    standard extensions. They must be separated from other multi-letter
 *    extensions by an underscore.
 *
 * Single letter extensions are checked in riscv_cpu_validate_misa_priv()
 * instead.
 */
const RISCVIsaExtData isa_edata_arr[] = {
    ISA_INTERNAL_EXT_DATA_ENTRY(zic64b, PRIV_VERSION_1_12_0, ext_zic64b),
    ISA_EXT_DATA_ENTRY(zicbom, PRIV_VERSION_1_12_0, ext_zicbom),
    ISA_EXT_DATA_ENTRY(zicbop, PRIV_VERSION_1_12_0, ext_zicbop),
    ISA_EXT_DATA_ENTRY(zicboz, PRIV_VERSION_1_12_0, ext_zicboz),
    ISA_INTERNAL_EXT_DATA_ENTRY(ziccamoa, PRIV_VERSION_1_11_0, has_priv_1_11),
    ISA_INTERNAL_EXT_DATA_ENTRY(ziccif, PRIV_VERSION_1_11_0, has_priv_1_11),
    ISA_EXT_DATA_ENTRY(zicclsm, PRIV_VERSION_1_11_0, ext_zicclsm),
    ISA_EXT_DATA_ENTRY(ziccrse, PRIV_VERSION_1_11_0, ext_ziccrse),
    ISA_EXT_DATA_ENTRY(zicfilp, PRIV_VERSION_1_12_0, ext_zicfilp),
    ISA_EXT_DATA_ENTRY(zicfiss, PRIV_VERSION_1_13_0, ext_zicfiss),
    ISA_EXT_DATA_ENTRY(zicond, PRIV_VERSION_1_12_0, ext_zicond),
    ISA_EXT_DATA_ENTRY(zicntr, PRIV_VERSION_1_12_0, ext_zicntr),
    ISA_EXT_DATA_ENTRY(zicsr, PRIV_VERSION_1_10_0, ext_zicsr),
    ISA_EXT_DATA_ENTRY(zifencei, PRIV_VERSION_1_10_0, ext_zifencei),
    ISA_EXT_DATA_ENTRY(zihintntl, PRIV_VERSION_1_10_0, ext_zihintntl),
    ISA_EXT_DATA_ENTRY(zihintpause, PRIV_VERSION_1_10_0, ext_zihintpause),
    ISA_EXT_DATA_ENTRY(zihpm, PRIV_VERSION_1_12_0, ext_zihpm),
    ISA_EXT_DATA_ENTRY(zilsd, PRIV_VERSION_1_12_0, ext_zilsd),
    ISA_EXT_DATA_ENTRY(zimop, PRIV_VERSION_1_13_0, ext_zimop),
    ISA_EXT_DATA_ENTRY(zmmul, PRIV_VERSION_1_12_0, ext_zmmul),
    ISA_INTERNAL_EXT_DATA_ENTRY(za64rs, PRIV_VERSION_1_12_0, has_priv_1_12),
    ISA_EXT_DATA_ENTRY(zaamo, PRIV_VERSION_1_12_0, ext_zaamo),
    ISA_EXT_DATA_ENTRY(zabha, PRIV_VERSION_1_13_0, ext_zabha),
    ISA_EXT_DATA_ENTRY(zacas, PRIV_VERSION_1_12_0, ext_zacas),
    ISA_EXT_DATA_ENTRY(zalasr, PRIV_VERSION_1_12_0, ext_zalasr),
    ISA_EXT_DATA_ENTRY(zalrsc, PRIV_VERSION_1_12_0, ext_zalrsc),
    ISA_EXT_DATA_ENTRY(zama16b, PRIV_VERSION_1_13_0, ext_zama16b),
    ISA_EXT_DATA_ENTRY(zawrs, PRIV_VERSION_1_12_0, ext_zawrs),
    ISA_EXT_DATA_ENTRY(zfa, PRIV_VERSION_1_12_0, ext_zfa),
    ISA_EXT_DATA_ENTRY(zfbfmin, PRIV_VERSION_1_12_0, ext_zfbfmin),
    ISA_EXT_DATA_ENTRY(zfh, PRIV_VERSION_1_11_0, ext_zfh),
    ISA_EXT_DATA_ENTRY(zfhmin, PRIV_VERSION_1_11_0, ext_zfhmin),
    ISA_EXT_DATA_ENTRY(zfinx, PRIV_VERSION_1_12_0, ext_zfinx),
    ISA_EXT_DATA_ENTRY(zdinx, PRIV_VERSION_1_12_0, ext_zdinx),
    ISA_EXT_DATA_ENTRY(zca, PRIV_VERSION_1_12_0, ext_zca),
    ISA_EXT_DATA_ENTRY(zcb, PRIV_VERSION_1_12_0, ext_zcb),
    ISA_EXT_DATA_ENTRY(zcf, PRIV_VERSION_1_12_0, ext_zcf),
    ISA_EXT_DATA_ENTRY(zcd, PRIV_VERSION_1_12_0, ext_zcd),
    ISA_EXT_DATA_ENTRY(zce, PRIV_VERSION_1_12_0, ext_zce),
    ISA_EXT_DATA_ENTRY(zcmop, PRIV_VERSION_1_13_0, ext_zcmop),
    ISA_EXT_DATA_ENTRY(zcmp, PRIV_VERSION_1_12_0, ext_zcmp),
    ISA_EXT_DATA_ENTRY(zcmt, PRIV_VERSION_1_12_0, ext_zcmt),
    ISA_EXT_DATA_ENTRY(zclsd, PRIV_VERSION_1_12_0, ext_zclsd),
    ISA_EXT_DATA_ENTRY(zba, PRIV_VERSION_1_12_0, ext_zba),
    ISA_EXT_DATA_ENTRY(zbb, PRIV_VERSION_1_12_0, ext_zbb),
    ISA_EXT_DATA_ENTRY(zbc, PRIV_VERSION_1_12_0, ext_zbc),
    ISA_EXT_DATA_ENTRY(zbkb, PRIV_VERSION_1_12_0, ext_zbkb),
    ISA_EXT_DATA_ENTRY(zbkc, PRIV_VERSION_1_12_0, ext_zbkc),
    ISA_EXT_DATA_ENTRY(zbkx, PRIV_VERSION_1_12_0, ext_zbkx),
    ISA_EXT_DATA_ENTRY(zbs, PRIV_VERSION_1_12_0, ext_zbs),
    ISA_EXT_DATA_ENTRY(zk, PRIV_VERSION_1_12_0, ext_zk),
    ISA_EXT_DATA_ENTRY(zkn, PRIV_VERSION_1_12_0, ext_zkn),
    ISA_EXT_DATA_ENTRY(zknd, PRIV_VERSION_1_12_0, ext_zknd),
    ISA_EXT_DATA_ENTRY(zkne, PRIV_VERSION_1_12_0, ext_zkne),
    ISA_EXT_DATA_ENTRY(zknh, PRIV_VERSION_1_12_0, ext_zknh),
    ISA_EXT_DATA_ENTRY(zkr, PRIV_VERSION_1_12_0, ext_zkr),
    ISA_EXT_DATA_ENTRY(zks, PRIV_VERSION_1_12_0, ext_zks),
    ISA_EXT_DATA_ENTRY(zksed, PRIV_VERSION_1_12_0, ext_zksed),
    ISA_EXT_DATA_ENTRY(zksh, PRIV_VERSION_1_12_0, ext_zksh),
    ISA_EXT_DATA_ENTRY(zkt, PRIV_VERSION_1_12_0, ext_zkt),
    ISA_EXT_DATA_ENTRY(ztso, PRIV_VERSION_1_12_0, ext_ztso),
    ISA_EXPERIMENTAL_EXT_DATA_ENTRY(zvabd, PRIV_VERSION_1_13_0, ext_zvabd),
    ISA_EXT_DATA_ENTRY(zvbb, PRIV_VERSION_1_12_0, ext_zvbb),
    ISA_EXT_DATA_ENTRY(zvbc, PRIV_VERSION_1_12_0, ext_zvbc),
    ISA_EXT_DATA_ENTRY(zve32f, PRIV_VERSION_1_10_0, ext_zve32f),
    ISA_EXT_DATA_ENTRY(zve32x, PRIV_VERSION_1_10_0, ext_zve32x),
    ISA_EXT_DATA_ENTRY(zve64f, PRIV_VERSION_1_10_0, ext_zve64f),
    ISA_EXT_DATA_ENTRY(zve64d, PRIV_VERSION_1_10_0, ext_zve64d),
    ISA_EXT_DATA_ENTRY(zve64x, PRIV_VERSION_1_10_0, ext_zve64x),
    ISA_EXT_DATA_ENTRY(zvfbfa, PRIV_VERSION_1_13_0, ext_zvfbfa),
    ISA_EXT_DATA_ENTRY(zvfbfmin, PRIV_VERSION_1_12_0, ext_zvfbfmin),
    ISA_EXT_DATA_ENTRY(zvfbfwma, PRIV_VERSION_1_12_0, ext_zvfbfwma),
    ISA_EXT_DATA_ENTRY(zvfh, PRIV_VERSION_1_12_0, ext_zvfh),
    ISA_EXT_DATA_ENTRY(zvfhmin, PRIV_VERSION_1_12_0, ext_zvfhmin),
    ISA_EXT_DATA_ENTRY(zvkb, PRIV_VERSION_1_12_0, ext_zvkb),
    ISA_EXT_DATA_ENTRY(zvkg, PRIV_VERSION_1_12_0, ext_zvkg),
    ISA_EXT_DATA_ENTRY(zvkn, PRIV_VERSION_1_12_0, ext_zvkn),
    ISA_EXT_DATA_ENTRY(zvknc, PRIV_VERSION_1_12_0, ext_zvknc),
    ISA_EXT_DATA_ENTRY(zvkned, PRIV_VERSION_1_12_0, ext_zvkned),
    ISA_EXT_DATA_ENTRY(zvkng, PRIV_VERSION_1_12_0, ext_zvkng),
    ISA_EXT_DATA_ENTRY(zvknha, PRIV_VERSION_1_12_0, ext_zvknha),
    ISA_EXT_DATA_ENTRY(zvknhb, PRIV_VERSION_1_12_0, ext_zvknhb),
    ISA_EXT_DATA_ENTRY(zvks, PRIV_VERSION_1_12_0, ext_zvks),
    ISA_EXT_DATA_ENTRY(zvksc, PRIV_VERSION_1_12_0, ext_zvksc),
    ISA_EXT_DATA_ENTRY(zvksed, PRIV_VERSION_1_12_0, ext_zvksed),
    ISA_EXT_DATA_ENTRY(zvksg, PRIV_VERSION_1_12_0, ext_zvksg),
    ISA_EXT_DATA_ENTRY(zvksh, PRIV_VERSION_1_12_0, ext_zvksh),
    ISA_EXT_DATA_ENTRY(zvkt, PRIV_VERSION_1_12_0, ext_zvkt),
    ISA_EXT_DATA_ENTRY(zhinx, PRIV_VERSION_1_12_0, ext_zhinx),
    ISA_EXT_DATA_ENTRY(zhinxmin, PRIV_VERSION_1_12_0, ext_zhinxmin),
    ISA_EXT_DATA_ENTRY(sdext, PRIV_VERSION_1_12_0, ext_sdext),
    ISA_EXT_DATA_ENTRY(sdtrig, PRIV_VERSION_1_12_0, ext_sdtrig),
    ISA_INTERNAL_EXT_DATA_ENTRY(shcounterenw, PRIV_VERSION_1_12_0,
                                has_priv_1_12),
    ISA_INTERNAL_EXT_DATA_ENTRY(sha, PRIV_VERSION_1_12_0, ext_sha),
    ISA_INTERNAL_EXT_DATA_ENTRY(shgatpa, PRIV_VERSION_1_12_0, has_priv_1_12),
    ISA_INTERNAL_EXT_DATA_ENTRY(shtvala, PRIV_VERSION_1_12_0, has_priv_1_12),
    ISA_INTERNAL_EXT_DATA_ENTRY(shvsatpa, PRIV_VERSION_1_12_0, has_priv_1_12),
    ISA_INTERNAL_EXT_DATA_ENTRY(shvstvala, PRIV_VERSION_1_12_0, has_priv_1_12),
    ISA_INTERNAL_EXT_DATA_ENTRY(shvstvecd, PRIV_VERSION_1_12_0, has_priv_1_12),
    ISA_EXT_DATA_ENTRY(smaia, PRIV_VERSION_1_12_0, ext_smaia),
    ISA_EXT_DATA_ENTRY(smcdeleg, PRIV_VERSION_1_13_0, ext_smcdeleg),
    ISA_EXT_DATA_ENTRY(smcntrpmf, PRIV_VERSION_1_12_0, ext_smcntrpmf),
    ISA_EXT_DATA_ENTRY(smcsrind, PRIV_VERSION_1_13_0, ext_smcsrind),
    ISA_EXT_DATA_ENTRY(smctr, PRIV_VERSION_1_12_0, ext_smctr),
    ISA_EXT_DATA_ENTRY(smdbltrp, PRIV_VERSION_1_13_0, ext_smdbltrp),
    ISA_EXT_DATA_ENTRY(smepmp, PRIV_VERSION_1_12_0, ext_smepmp),
    ISA_EXT_DATA_ENTRY(smpmpmt, PRIV_VERSION_1_12_0, ext_smpmpmt),
    ISA_EXT_DATA_ENTRY(smrnmi, PRIV_VERSION_1_12_0, ext_smrnmi),
    ISA_EXT_DATA_ENTRY(smmpm, PRIV_VERSION_1_13_0, ext_smmpm),
    ISA_EXT_DATA_ENTRY(smnpm, PRIV_VERSION_1_13_0, ext_smnpm),
    ISA_EXT_DATA_ENTRY(smstateen, PRIV_VERSION_1_12_0, ext_smstateen),
    ISA_EXT_DATA_ENTRY(ssaia, PRIV_VERSION_1_12_0, ext_ssaia),
    ISA_EXT_DATA_ENTRY(ssccfg, PRIV_VERSION_1_13_0, ext_ssccfg),
    ISA_INTERNAL_EXT_DATA_ENTRY(ssccptr, PRIV_VERSION_1_11_0, has_priv_1_11),
    ISA_EXT_DATA_ENTRY(sscofpmf, PRIV_VERSION_1_12_0, ext_sscofpmf),
    ISA_INTERNAL_EXT_DATA_ENTRY(sscounterenw, PRIV_VERSION_1_12_0,
                                has_priv_1_12),
    ISA_EXT_DATA_ENTRY(sscsrind, PRIV_VERSION_1_12_0, ext_sscsrind),
    ISA_EXT_DATA_ENTRY(ssctr, PRIV_VERSION_1_12_0, ext_ssctr),
    ISA_EXT_DATA_ENTRY(ssdbltrp, PRIV_VERSION_1_13_0, ext_ssdbltrp),
    ISA_EXT_DATA_ENTRY(ssnpm, PRIV_VERSION_1_13_0, ext_ssnpm),
    ISA_EXT_DATA_ENTRY(sspm, PRIV_VERSION_1_13_0, ext_sspm),
    ISA_INTERNAL_EXT_DATA_ENTRY(ssstateen, PRIV_VERSION_1_12_0, ext_ssstateen),
    ISA_INTERNAL_EXT_DATA_ENTRY(ssstrict, PRIV_VERSION_1_12_0, has_priv_1_12),
    ISA_EXT_DATA_ENTRY(sstc, PRIV_VERSION_1_12_0, ext_sstc),
    ISA_INTERNAL_EXT_DATA_ENTRY(sstvala, PRIV_VERSION_1_12_0, has_priv_1_12),
    ISA_INTERNAL_EXT_DATA_ENTRY(sstvecd, PRIV_VERSION_1_12_0, has_priv_1_12),
    ISA_INTERNAL_EXT_DATA_ENTRY(ssu64xl, PRIV_VERSION_1_12_0, has_priv_1_12),
    ISA_EXT_DATA_ENTRY(supm, PRIV_VERSION_1_13_0, ext_supm),
    ISA_EXT_DATA_ENTRY(svade, PRIV_VERSION_1_11_0, ext_svade),
    ISA_EXT_DATA_ENTRY(svadu, PRIV_VERSION_1_12_0, ext_svadu),
    ISA_EXT_DATA_ENTRY(svinval, PRIV_VERSION_1_12_0, ext_svinval),
    ISA_EXT_DATA_ENTRY(svnapot, PRIV_VERSION_1_12_0, ext_svnapot),
    ISA_EXT_DATA_ENTRY(svpbmt, PRIV_VERSION_1_12_0, ext_svpbmt),
    ISA_EXT_DATA_ENTRY(svrsw60t59b, PRIV_VERSION_1_13_0, ext_svrsw60t59b),
    ISA_EXPERIMENTAL_EXT_DATA_ENTRY(svukte, PRIV_VERSION_1_13_0, ext_svukte),
    ISA_EXT_DATA_ENTRY(svvptc, PRIV_VERSION_1_13_0, ext_svvptc),
    ISA_EXT_DATA_ENTRY(xlrbr, PRIV_VERSION_1_13_0, ext_xlrbr),
    ISA_EXT_DATA_ENTRY(xmipscbop, PRIV_VERSION_1_12_0, ext_xmipscbop),
    ISA_EXT_DATA_ENTRY(xmipscmov, PRIV_VERSION_1_12_0, ext_xmipscmov),
    ISA_EXT_DATA_ENTRY(xmipslsp, PRIV_VERSION_1_12_0, ext_xmipslsp),
    ISA_EXT_DATA_ENTRY(xsfvqmaccdod, PRIV_VERSION_1_13_0, ext_xsfvqmaccdod),
    ISA_EXT_DATA_ENTRY(xsfvqmaccqoq, PRIV_VERSION_1_13_0, ext_xsfvqmaccqoq),
    ISA_EXT_DATA_ENTRY(xtheadba, PRIV_VERSION_1_11_0, ext_xtheadba),
    ISA_EXT_DATA_ENTRY(xtheadbb, PRIV_VERSION_1_11_0, ext_xtheadbb),
    ISA_EXT_DATA_ENTRY(xtheadbs, PRIV_VERSION_1_11_0, ext_xtheadbs),
    ISA_EXT_DATA_ENTRY(xtheadcmo, PRIV_VERSION_1_11_0, ext_xtheadcmo),
    ISA_EXT_DATA_ENTRY(xtheadcondmov, PRIV_VERSION_1_11_0, ext_xtheadcondmov),
    ISA_EXT_DATA_ENTRY(xtheadfmemidx, PRIV_VERSION_1_11_0, ext_xtheadfmemidx),
    ISA_EXT_DATA_ENTRY(xtheadfmv, PRIV_VERSION_1_11_0, ext_xtheadfmv),
    ISA_EXT_DATA_ENTRY(xtheadmac, PRIV_VERSION_1_11_0, ext_xtheadmac),
    ISA_EXT_DATA_ENTRY(xtheadmemidx, PRIV_VERSION_1_11_0, ext_xtheadmemidx),
    ISA_EXT_DATA_ENTRY(xtheadmempair, PRIV_VERSION_1_11_0, ext_xtheadmempair),
    ISA_EXT_DATA_ENTRY(xtheadsync, PRIV_VERSION_1_11_0, ext_xtheadsync),
    ISA_EXT_DATA_ENTRY(xventanacondops, PRIV_VERSION_1_12_0, ext_XVentanaCondOps),

    { },
};

bool isa_ext_is_enabled(RISCVCPU *cpu, uint32_t ext_offset)
{
    bool *ext_enabled = (void *)&cpu->cfg + ext_offset;

    return *ext_enabled;
}

void isa_ext_update_enabled(RISCVCPU *cpu, uint32_t ext_offset, bool en)
{
    bool *ext_enabled = (void *)&cpu->cfg + ext_offset;

    *ext_enabled = en;
}

bool riscv_cpu_is_vendor(Object *cpu_obj)
{
    return object_dynamic_cast(cpu_obj, TYPE_RISCV_VENDOR_CPU) != NULL;
}

bool riscv_cpu_has_supervisor_mode(RISCVCPU *cpu)
{
#ifndef CONFIG_USER_ONLY
    /* KVM always provides supervisor mode, regardless of the ISA string */
    if (kvm_enabled()) {
        return true;
    }

    return riscv_has_ext(&cpu->env, RVS);
#else
    return false;
#endif
}

const char * const riscv_int_regnames[] = {
    "x0/zero", "x1/ra",  "x2/sp",  "x3/gp",  "x4/tp",  "x5/t0",   "x6/t1",
    "x7/t2",   "x8/s0",  "x9/s1",  "x10/a0", "x11/a1", "x12/a2",  "x13/a3",
    "x14/a4",  "x15/a5", "x16/a6", "x17/a7", "x18/s2", "x19/s3",  "x20/s4",
    "x21/s5",  "x22/s6", "x23/s7", "x24/s8", "x25/s9", "x26/s10", "x27/s11",
    "x28/t3",  "x29/t4", "x30/t5", "x31/t6"
};

const char * const riscv_int_regnamesh[] = {
    "x0h/zeroh", "x1h/rah",  "x2h/sph",   "x3h/gph",   "x4h/tph",  "x5h/t0h",
    "x6h/t1h",   "x7h/t2h",  "x8h/s0h",   "x9h/s1h",   "x10h/a0h", "x11h/a1h",
    "x12h/a2h",  "x13h/a3h", "x14h/a4h",  "x15h/a5h",  "x16h/a6h", "x17h/a7h",
    "x18h/s2h",  "x19h/s3h", "x20h/s4h",  "x21h/s5h",  "x22h/s6h", "x23h/s7h",
    "x24h/s8h",  "x25h/s9h", "x26h/s10h", "x27h/s11h", "x28h/t3h", "x29h/t4h",
    "x30h/t5h",  "x31h/t6h"
};

const char * const riscv_fpr_regnames[] = {
    "f0/ft0",   "f1/ft1",  "f2/ft2",   "f3/ft3",   "f4/ft4",  "f5/ft5",
    "f6/ft6",   "f7/ft7",  "f8/fs0",   "f9/fs1",   "f10/fa0", "f11/fa1",
    "f12/fa2",  "f13/fa3", "f14/fa4",  "f15/fa5",  "f16/fa6", "f17/fa7",
    "f18/fs2",  "f19/fs3", "f20/fs4",  "f21/fs5",  "f22/fs6", "f23/fs7",
    "f24/fs8",  "f25/fs9", "f26/fs10", "f27/fs11", "f28/ft8", "f29/ft9",
    "f30/ft10", "f31/ft11"
};

const char * const riscv_rvv_regnames[] = {
  "v0",  "v1",  "v2",  "v3",  "v4",  "v5",  "v6",
  "v7",  "v8",  "v9",  "v10", "v11", "v12", "v13",
  "v14", "v15", "v16", "v17", "v18", "v19", "v20",
  "v21", "v22", "v23", "v24", "v25", "v26", "v27",
  "v28", "v29", "v30", "v31"
};

static const char * const riscv_excp_names[] = {
    [RISCV_EXCP_INST_ADDR_MIS] = "misaligned_fetch",
    [RISCV_EXCP_INST_ACCESS_FAULT] = "fault_fetch",
    [RISCV_EXCP_ILLEGAL_INST] = "illegal_instruction",
    [RISCV_EXCP_BREAKPOINT] = "breakpoint",
    [RISCV_EXCP_LOAD_ADDR_MIS] = "misaligned_load",
    [RISCV_EXCP_LOAD_ACCESS_FAULT] = "fault_load",
    [RISCV_EXCP_STORE_AMO_ADDR_MIS] = "misaligned_store",
    [RISCV_EXCP_STORE_AMO_ACCESS_FAULT] = "fault_store",
    [RISCV_EXCP_U_ECALL] = "user_ecall",
    [RISCV_EXCP_S_ECALL] = "supervisor_ecall",
    [RISCV_EXCP_VS_ECALL] = "hypervisor_ecall",
    [RISCV_EXCP_M_ECALL] = "machine_ecall",
    [RISCV_EXCP_INST_PAGE_FAULT] = "exec_page_fault",
    [RISCV_EXCP_LOAD_PAGE_FAULT] = "load_page_fault",
    [RISCV_EXCP_STORE_PAGE_FAULT] = "store_page_fault",
    [RISCV_EXCP_DOUBLE_TRAP] = "double_trap",
    [RISCV_EXCP_SW_CHECK] = "sw_check",
    [RISCV_EXCP_HW_ERR] = "hw_error",
    [RISCV_EXCP_INST_GUEST_PAGE_FAULT] = "guest_exec_page_fault",
    [RISCV_EXCP_LOAD_GUEST_ACCESS_FAULT] = "guest_load_page_fault",
    [RISCV_EXCP_VIRT_INSTRUCTION_FAULT] = "virt_illegal_instruction",
    [RISCV_EXCP_STORE_GUEST_AMO_ACCESS_FAULT] = "guest_store_page_fault",
    [RISCV_EXCP_SEMIHOST] = "semihost",
};

const char *riscv_excp_name(int excp)
{
    return STR_ARRAY_ELEM_OR_NULL(riscv_excp_names, excp) ?: "unknown";
}

static const char * const riscv_intr_names[] = {
    [IRQ_U_SOFT] = "u_software",
    [IRQ_S_SOFT] = "s_software",
    [IRQ_VS_SOFT] = "vs_software",
    [IRQ_M_SOFT] = "m_software",
    [IRQ_U_TIMER] = "u_timer",
    [IRQ_S_TIMER] = "s_timer",
    [IRQ_VS_TIMER] = "vs_timer",
    [IRQ_M_TIMER] = "m_timer",
    [IRQ_U_EXT] = "u_external",
    [IRQ_S_EXT] = "s_external",
    [IRQ_VS_EXT] = "vs_external",
    [IRQ_M_EXT] = "m_external",
    [IRQ_S_GEXT] = "s_guest_external",
    [IRQ_PMU_OVF] = "counter_overflow",
};

const char *riscv_cpu_get_trap_name(uint64_t cause, bool async)
{
    const char *name = async ? STR_ARRAY_ELEM_OR_NULL(riscv_intr_names, cause)
                             : STR_ARRAY_ELEM_OR_NULL(riscv_excp_names, cause);

    return name ?: "unknown";
}

void riscv_cpu_set_misa_ext(CPURISCVState *env, uint32_t ext)
{
    env->misa_ext_mask = env->misa_ext = ext;
}

int riscv_cpu_max_xlen(RISCVCPUClass *mcc)
{
    return 16 << mcc->def->misa_mxl_max;
}

#ifndef CONFIG_USER_ONLY
static uint8_t satp_mode_from_str(const char *satp_mode_str)
{
    if (!strncmp(satp_mode_str, "svbare", 6)) {
        return VM_1_10_MBARE;
    }

    if (!strncmp(satp_mode_str, "sv32", 4)) {
        return VM_1_10_SV32;
    }

    if (!strncmp(satp_mode_str, "sv39", 4)) {
        return VM_1_10_SV39;
    }

    if (!strncmp(satp_mode_str, "sv48", 4)) {
        return VM_1_10_SV48;
    }

    if (!strncmp(satp_mode_str, "sv57", 4)) {
        return VM_1_10_SV57;
    }

    if (!strncmp(satp_mode_str, "sv64", 4)) {
        return VM_1_10_SV64;
    }

    g_assert_not_reached();
}

static uint8_t satp_mode_max_from_map(uint32_t map)
{
    /*
     * 'map = 0' will make us return (31 - 32), which C will
     * happily overflow to UINT_MAX. There's no good result to
     * return if 'map = 0' (e.g. returning 0 will be ambiguous
     * with the result for 'map = 1').
     *
     * Assert out if map = 0. Callers will have to deal with
     * it outside of this function.
     */
    g_assert(map > 0);

    /* map here has at least one bit set, so no problem with clz */
    return 31 - __builtin_clz(map);
}

const char *satp_mode_str(uint8_t satp_mode, bool is_32_bit)
{
    if (is_32_bit) {
        switch (satp_mode) {
        case VM_1_10_SV32:
            return "sv32";
        case VM_1_10_MBARE:
            return "none";
        }
    } else {
        switch (satp_mode) {
        case VM_1_10_SV64:
            return "sv64";
        case VM_1_10_SV57:
            return "sv57";
        case VM_1_10_SV48:
            return "sv48";
        case VM_1_10_SV39:
            return "sv39";
        case VM_1_10_MBARE:
            return "none";
        }
    }

    g_assert_not_reached();
}

static bool get_satp_mode_supported(RISCVCPU *cpu, uint16_t *supported)
{
    bool rv32 = riscv_cpu_is_32bit(cpu);
    const bool *valid_vm = rv32 ? valid_vm_1_10_32 : valid_vm_1_10_64;
    int satp_mode = cpu->cfg.max_satp_mode;

    if (satp_mode == -1) {
        return false;
    }

    *supported = 0;
    for (int i = 0; i <= satp_mode; ++i) {
        if (valid_vm[i]) {
            *supported |= (1 << i);
        }
    }
    return true;
}

/* Set the satp mode to the max supported */
static void set_satp_mode_default_map(RISCVCPU *cpu)
{
    /*
     * Bare CPUs do not default to the max available.
     * Users must set a valid satp_mode in the command
     * line.  Otherwise, leave the existing max_satp_mode
     * in place.
     */
    if (object_dynamic_cast(OBJECT(cpu), TYPE_RISCV_BARE_CPU) != NULL) {
        warn_report("No satp mode set. Defaulting to 'bare'");
        cpu->cfg.max_satp_mode = VM_1_10_MBARE;
    }
}
#endif

/* Used by csr.c and the KVM driver */
target_ulong riscv_new_csr_seed(target_ulong new_value,
                                target_ulong write_mask)
{
    uint16_t random_v;
    Error *random_e = NULL;
    int random_r;
    target_ulong rval;

    random_r = qemu_guest_getrandom(&random_v, 2, &random_e);
    if (unlikely(random_r < 0)) {
        /*
         * Failed, for unknown reasons in the crypto subsystem.
         * The best we can do is log the reason and return a
         * failure indication to the guest.  There is no reason
         * we know to expect the failure to be transitory, so
         * indicate DEAD to avoid having the guest spin on WAIT.
         */
        qemu_log_mask(LOG_UNIMP, "%s: Crypto failure: %s",
                      __func__, error_get_pretty(random_e));
        error_free(random_e);
        rval = SEED_OPST_DEAD;
    } else {
        rval = random_v | SEED_OPST_ES16;
    }

    return rval;
}

#ifndef CONFIG_USER_ONLY
/* Used by lots of folks in hw/intc */
int riscv_cpu_claim_interrupts(RISCVCPU *cpu, uint64_t interrupts)
{
    CPURISCVState *env = &cpu->env;
    if (env->miclaim & interrupts) {
        return -1;
    } else {
        env->miclaim |= interrupts;
        return 0;
    }
}
#endif

static ObjectClass *riscv_cpu_class_by_name(const char *cpu_model)
{
    ObjectClass *oc;
    char *typename;
    char **cpuname;

    cpuname = g_strsplit(cpu_model, ",", 1);
    typename = g_strdup_printf(RISCV_CPU_TYPE_NAME("%s"), cpuname[0]);
    oc = object_class_by_name(typename);
    g_strfreev(cpuname);
    g_free(typename);

    return oc;
}

char *riscv_cpu_get_name(RISCVCPU *cpu)
{
    RISCVCPUClass *rcc = RISCV_CPU_GET_CLASS(cpu);
    const char *typename = object_class_get_name(OBJECT_CLASS(rcc));

    g_assert(g_str_has_suffix(typename, RISCV_CPU_TYPE_SUFFIX));

    return cpu_model_from_type(typename);
}

/* Note: this function needs a KVM implementation.  */
static void riscv_dump_csr(CPURISCVState *env, int csrno, FILE *f)
{
#ifdef CONFIG_TCG
    target_ulong val = 0;
    RISCVException res = riscv_csrrw_debug(env, csrno, &val, 0, 0);

    /*
     * Rely on the smode, hmode, etc, predicates within csr.c
     * to do the filtering of the registers that are present.
     */
    if (res == RISCV_EXCP_NONE) {
        qemu_fprintf(f, " %-13s " TARGET_FMT_lx "\n",
                     csr_ops[csrno].name, val);
    }
#endif
}

#if !defined(CONFIG_USER_ONLY)
static const char *riscv_priv_str(uint32_t priv)
{
    switch (priv) {
    case PRV_M:
        return "M";
    case PRV_S:
        return "S";
    case PRV_U:
        return "U";
    }

    return "?";
}
#endif

static void riscv_cpu_dump_state(CPUState *cs, FILE *f, int flags)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;
    bool rv32 = riscv_cpu_is_32bit(cpu);
    int width = rv32 ? 8 : 16;
    uint64_t mask = rv32 ? UINT32_MAX : UINT64_MAX;
    int i, j;
    uint8_t *p;

#if !defined(CONFIG_USER_ONLY)
    qemu_fprintf(f, " %-13s %s\n", "priv", riscv_priv_str(env->priv));

    if (riscv_has_ext(env, RVH)) {
        qemu_fprintf(f, " %-13s %d\n", "V", env->virt_enabled);
    }

    if (cpu->cfg.ext_zicfilp) {
        qemu_fprintf(f, " %-13s %d\n", "elp", env->elp);
    }
#endif
    qemu_fprintf(f, " %-13s %0*" PRIx64 "\n", "pc", width, env->pc & mask);
#if defined(CONFIG_TCG) && !defined(CONFIG_USER_ONLY)
    for (i = 0; i < ARRAY_SIZE(csr_ops); i++) {
        int csrno = i;

        /*
         * Early skip when possible since we're going
         * through a lot of NULL entries.
         */
        if (csr_ops[csrno].predicate == NULL) {
            continue;
        }

        /*
         * FPU and VPU CSRs will be printed in the
         * CPU_DUMP_FPU/CPU_DUMP_VPU blocks later.
         */
        if (riscv_csr_is_fpu(csrno) ||
            riscv_csr_is_vpu(csrno)) {
            continue;
        }

        riscv_dump_csr(env, csrno, f);
    }
#endif

    for (i = 0; i < 32; i++) {
        qemu_fprintf(f, " %-8s %0*" PRIx64,
                     riscv_int_regnames[i], width, env->gpr[i] & mask);
        if ((i & 3) == 3) {
            qemu_fprintf(f, "\n");
        }
    }
    if (flags & CPU_DUMP_FPU) {
        riscv_dump_csr(env, CSR_FFLAGS, f);
        riscv_dump_csr(env, CSR_FRM, f);
        riscv_dump_csr(env, CSR_FCSR, f);

        for (i = 0; i < 32; i++) {
            qemu_fprintf(f, " %-8s %016" PRIx64,
                         riscv_fpr_regnames[i], env->fpr[i]);
            if ((i & 3) == 3) {
                qemu_fprintf(f, "\n");
            }
        }
    }
    if (riscv_cpu_cfg(env)->ext_zve32x && (flags & CPU_DUMP_VPU)) {
        static const int dump_rvv_csrs[] = {
                    CSR_VSTART,
                    CSR_VXSAT,
                    CSR_VXRM,
                    CSR_VCSR,
                    CSR_VL,
                    CSR_VTYPE,
                    CSR_VLENB,
        };
        uint16_t vlenb = cpu->cfg.vlenb;

        for (i = 0; i < ARRAY_SIZE(dump_rvv_csrs); ++i) {
            riscv_dump_csr(env, dump_rvv_csrs[i], f);
        }

        for (i = 0; i < 32; i++) {
            qemu_fprintf(f, " %-8s ", riscv_rvv_regnames[i]);
            p = (uint8_t *)env->vreg;
            for (j = vlenb - 1 ; j >= 0; j--) {
                qemu_fprintf(f, "%02x", *(p + i * vlenb + BYTE(j)));
            }
            qemu_fprintf(f, "\n");
        }
    }
}

static void riscv_cpu_set_pc(CPUState *cs, vaddr value)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;

    if (env->xl == MXL_RV32) {
        env->pc = (int32_t)value;
    } else {
        env->pc = value;
    }
}

static vaddr riscv_cpu_get_pc(CPUState *cs)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;

    /* Match cpu_get_tb_cpu_state. */
    if (env->xl == MXL_RV32) {
        return env->pc & UINT32_MAX;
    }
    return env->pc;
}

#ifndef CONFIG_USER_ONLY
/*
 * Default priorities of local interrupts are defined in the
 * RISC-V Advanced Interrupt Architecture specification.
 *
 * ----------------------------------------------------------------
 *  Default  |
 *  Priority | Major Interrupt Numbers
 * ----------------------------------------------------------------
 *  Highest  | 47, 23, 46, 45, 22, 44,
 *           | 43, 21, 42, 41, 20, 40
 *           |
 *           | 11 (0b),  3 (03),  7 (07)
 *           |  9 (09),  1 (01),  5 (05)
 *           | 12 (0c)
 *           | 10 (0a),  2 (02),  6 (06)
 *           |
 *           | 39, 19, 38, 37, 18, 36,
 *  Lowest   | 35, 17, 34, 33, 16, 32
 * ----------------------------------------------------------------
 */
static const uint8_t default_iprio[64] = {
    /* Custom interrupts 48 to 63 */
    [63] = IPRIO_MMAXIPRIO,
    [62] = IPRIO_MMAXIPRIO,
    [61] = IPRIO_MMAXIPRIO,
    [60] = IPRIO_MMAXIPRIO,
    [59] = IPRIO_MMAXIPRIO,
    [58] = IPRIO_MMAXIPRIO,
    [57] = IPRIO_MMAXIPRIO,
    [56] = IPRIO_MMAXIPRIO,
    [55] = IPRIO_MMAXIPRIO,
    [54] = IPRIO_MMAXIPRIO,
    [53] = IPRIO_MMAXIPRIO,
    [52] = IPRIO_MMAXIPRIO,
    [51] = IPRIO_MMAXIPRIO,
    [50] = IPRIO_MMAXIPRIO,
    [49] = IPRIO_MMAXIPRIO,
    [48] = IPRIO_MMAXIPRIO,

    /* Custom interrupts 24 to 31 */
    [31] = IPRIO_MMAXIPRIO,
    [30] = IPRIO_MMAXIPRIO,
    [29] = IPRIO_MMAXIPRIO,
    [28] = IPRIO_MMAXIPRIO,
    [27] = IPRIO_MMAXIPRIO,
    [26] = IPRIO_MMAXIPRIO,
    [25] = IPRIO_MMAXIPRIO,
    [24] = IPRIO_MMAXIPRIO,

    [47] = IPRIO_DEFAULT_UPPER,
    [23] = IPRIO_DEFAULT_UPPER + 1,
    [46] = IPRIO_DEFAULT_UPPER + 2,
    [45] = IPRIO_DEFAULT_UPPER + 3,
    [22] = IPRIO_DEFAULT_UPPER + 4,
    [44] = IPRIO_DEFAULT_UPPER + 5,

    [43] = IPRIO_DEFAULT_UPPER + 6,
    [21] = IPRIO_DEFAULT_UPPER + 7,
    [42] = IPRIO_DEFAULT_UPPER + 8,
    [41] = IPRIO_DEFAULT_UPPER + 9,
    [20] = IPRIO_DEFAULT_UPPER + 10,
    [40] = IPRIO_DEFAULT_UPPER + 11,

    [11] = IPRIO_DEFAULT_M,
    [3]  = IPRIO_DEFAULT_M + 1,
    [7]  = IPRIO_DEFAULT_M + 2,

    [9]  = IPRIO_DEFAULT_S,
    [1]  = IPRIO_DEFAULT_S + 1,
    [5]  = IPRIO_DEFAULT_S + 2,

    [12] = IPRIO_DEFAULT_SGEXT,

    [10] = IPRIO_DEFAULT_VS,
    [2]  = IPRIO_DEFAULT_VS + 1,
    [6]  = IPRIO_DEFAULT_VS + 2,

    [39] = IPRIO_DEFAULT_LOWER,
    [19] = IPRIO_DEFAULT_LOWER + 1,
    [38] = IPRIO_DEFAULT_LOWER + 2,
    [37] = IPRIO_DEFAULT_LOWER + 3,
    [18] = IPRIO_DEFAULT_LOWER + 4,
    [36] = IPRIO_DEFAULT_LOWER + 5,

    [35] = IPRIO_DEFAULT_LOWER + 6,
    [17] = IPRIO_DEFAULT_LOWER + 7,
    [34] = IPRIO_DEFAULT_LOWER + 8,
    [33] = IPRIO_DEFAULT_LOWER + 9,
    [16] = IPRIO_DEFAULT_LOWER + 10,
    [32] = IPRIO_DEFAULT_LOWER + 11,
};

uint8_t riscv_cpu_default_priority(int irq)
{
    if (irq < 0 || irq > 63) {
        return IPRIO_MMAXIPRIO;
    }

    return default_iprio[irq] ? default_iprio[irq] : IPRIO_MMAXIPRIO;
};

int riscv_cpu_pending_to_irq(const CPURISCVState *env,
                             int extirq, unsigned int extirq_def_prio,
                             uint64_t pending, const uint8_t *iprio)
{
    int irq, best_irq = RISCV_EXCP_NONE;
    unsigned int prio, best_prio = UINT_MAX;

    if (!pending) {
        return RISCV_EXCP_NONE;
    }

    irq = ctz64(pending);
    if (!((extirq == IRQ_M_EXT) ? riscv_cpu_cfg(env)->ext_smaia :
                                  riscv_cpu_cfg(env)->ext_ssaia)) {
        return irq;
    }

    pending = pending >> irq;
    while (pending) {
        prio = iprio[irq];
        if (!prio) {
            if (irq == extirq) {
                prio = extirq_def_prio;
            } else {
                prio = (riscv_cpu_default_priority(irq) < extirq_def_prio) ?
                       1 : IPRIO_MMAXIPRIO;
            }
        }
        if ((pending & 0x1) && (prio <= best_prio)) {
            best_irq = irq;
            best_prio = prio;
        }
        irq++;
        pending = pending >> 1;
    }

    return best_irq;
}

/*
 * Doesn't report interrupts inserted using mvip from M-mode firmware or
 * using hvip bits 13:63 from HS-mode. Those are returned in
 * riscv_cpu_sirq_pending() and riscv_cpu_vsirq_pending().
 */
uint64_t riscv_cpu_all_pending(const CPURISCVState *env)
{
    uint32_t gein = get_field(env->hstatus, HSTATUS_VGEIN);
    uint64_t vsgein = (env->hgeip & (1ULL << gein)) ? MIP_VSEIP : 0;
    uint64_t vstip = (env->vstime_irq) ? MIP_VSTIP : 0;
    uint64_t mip = riscv_cpu_get_mip(env);

    return (mip | vsgein | vstip) & env->mie;
}

int riscv_cpu_mirq_pending(const CPURISCVState *env)
{
    uint64_t irqs = riscv_cpu_all_pending(env) & ~env->mideleg &
                    ~(MIP_SGEIP | MIP_VSSIP | MIP_VSTIP | MIP_VSEIP);

    return riscv_cpu_pending_to_irq(env, IRQ_M_EXT, IPRIO_DEFAULT_M,
                                    irqs, env->miprio);
}

int riscv_cpu_sirq_pending(const CPURISCVState *env)
{
    uint64_t irqs = riscv_cpu_all_pending(env) & env->mideleg & ~env->hideleg;
    uint64_t irqs_f = env->mvip & env->mvien & ~env->mideleg & env->sie;

    return riscv_cpu_pending_to_irq(env, IRQ_S_EXT, IPRIO_DEFAULT_S,
                                    irqs | irqs_f, env->siprio);
}

int riscv_cpu_vsirq_pending(const CPURISCVState *env)
{
    uint64_t irqs = riscv_cpu_all_pending(env) & env->mideleg & env->hideleg;
    uint64_t irqs_f_vs = env->hvip & env->hvien & ~env->hideleg & env->vsie;
    uint64_t vsbits;

    /* Bring VS-level bits to correct position */
    vsbits = irqs & VS_MODE_INTERRUPTS;
    irqs &= ~VS_MODE_INTERRUPTS;
    irqs |= vsbits >> 1;

    return riscv_cpu_pending_to_irq(env, IRQ_S_EXT, IPRIO_DEFAULT_S,
                                    (irqs | irqs_f_vs), env->hviprio);
}

uint64_t riscv_cpu_get_mip(const CPURISCVState *env)
{
    return qatomic_read(&env->mip);
}

static bool riscv_cpu_has_work(CPUState *cs)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;
    /*
     * Definition of the WFI instruction requires it to ignore the privilege
     * mode and delegation registers, but respect individual enables
     */
    return riscv_cpu_all_pending(env) != 0 ||
        riscv_cpu_sirq_pending(env) != RISCV_EXCP_NONE ||
        riscv_cpu_vsirq_pending(env) != RISCV_EXCP_NONE;
}
#endif /* !CONFIG_USER_ONLY */

static void riscv_cpu_reset_hold(Object *obj, ResetType type)
{
    CPUState *cs = CPU(obj);
    RISCVCPU *cpu = RISCV_CPU(cs);
    RISCVCPUClass *mcc = RISCV_CPU_GET_CLASS(obj);
    CPURISCVState *env = &cpu->env;

    if (mcc->parent_phases.hold) {
        mcc->parent_phases.hold(obj, type);
    }
#ifndef CONFIG_USER_ONLY
    env->misa_mxl = mcc->def->misa_mxl_max;
    env->priv = PRV_M;
    env->mstatus &= ~(MSTATUS_MIE | MSTATUS_MPRV);
    if (env->misa_mxl > MXL_RV32) {
        /*
         * The reset status of SXL/UXL is undefined, but mstatus is WARL
         * and we must ensure that the value after init is valid for read.
         */
        if (riscv_has_ext(env, RVS)) {
            env->mstatus = set_field(env->mstatus,
                                     MSTATUS64_SXL, env->misa_mxl);
        }

        if (riscv_has_ext(env, RVU)) {
            env->mstatus = set_field(env->mstatus,
                                     MSTATUS64_UXL, env->misa_mxl);
        }

        if (riscv_has_ext(env, RVH)) {
            env->vsstatus = set_field(env->vsstatus,
                                      MSTATUS64_SXL, env->misa_mxl);
            env->vsstatus = set_field(env->vsstatus,
                                      MSTATUS64_UXL, env->misa_mxl);
            env->mstatus_hs = set_field(env->mstatus_hs,
                                        MSTATUS64_SXL, env->misa_mxl);
            env->mstatus_hs = set_field(env->mstatus_hs,
                                        MSTATUS64_UXL, env->misa_mxl);
        }
        if (riscv_cpu_cfg(env)->ext_smdbltrp) {
            env->mstatus = set_field(env->mstatus, MSTATUS_MDT, 1);
        }
    }
    /*
     * Model fixed-endian harts: MBE/SBE/UBE are initialized from the
     * CPU configuration and are intentionally not writable via status CSRs.
     */
    env->mstatus = set_field(env->mstatus, MSTATUS_MBE, cpu->cfg.big_endian);
    env->mstatus = set_field(env->mstatus, MSTATUS_SBE, cpu->cfg.big_endian);
    env->mstatus = set_field(env->mstatus, MSTATUS_UBE, cpu->cfg.big_endian);
    env->mcause = 0;
    env->miclaim = MIP_SGEIP;
    env->pc = env->resetvec;
    env->bins = 0;
    env->two_stage_lookup = false;

    env->menvcfg = (cpu->cfg.ext_svpbmt ? MENVCFG_PBMTE : 0) |
                   (!cpu->cfg.ext_svade && cpu->cfg.ext_svadu ?
                    MENVCFG_ADUE : 0);
    env->henvcfg = 0;

#ifdef CONFIG_TCG
    uint8_t iprio;
    int i, irq, rdzero;

    /* Initialized default priorities of local interrupts. */
    for (i = 0; i < ARRAY_SIZE(env->miprio); i++) {
        iprio = riscv_cpu_default_priority(i);
        env->miprio[i] = (i == IRQ_M_EXT) ? 0 : iprio;
        env->siprio[i] = (i == IRQ_S_EXT) ? 0 : iprio;
        env->hviprio[i] = 0;
    }
    i = 0;
    while (!riscv_cpu_hviprio_index2irq(i, &irq, &rdzero)) {
        if (!rdzero) {
            env->hviprio[irq] = env->miprio[irq];
        }
        i++;
    }

    /*
     * Bits 10, 6, 2 and 12 of mideleg are read only 1 when the Hypervisor
     * extension is enabled.
     */
    if (riscv_has_ext(env, RVH)) {
        env->mideleg |= HS_MODE_INTERRUPTS;
    }

    /*
     * Clear mseccfg and unlock all the PMP entries upon reset.
     * This is required as per the priv, smepmp, and other security
     * extension specifications that share this CSR, and is needed
     * to clear stale entries across reboots.
     */
    if (riscv_cpu_cfg(env)->ext_smepmp ||
        riscv_cpu_cfg(env)->ext_zkr ||
        riscv_cpu_cfg(env)->ext_smmpm ||
        riscv_cpu_cfg(env)->ext_zicfilp) {
        env->mseccfg = 0;
    }

    pmp_unlock_entries(env);
#endif /* ifdef CONFIG_TCG */
#else
    env->priv = PRV_U;
    env->senvcfg = 0;
    /*
     * Match the user-mode view of a typical firmware/kernel setup where
     * cbo.zero is enabled for user mode; the CBCFE/CBIE bits stay zero,
     * so the cache-management operations remain illegal in user mode.
     */
    if (riscv_cpu_cfg(env)->ext_zicboz) {
        env->senvcfg |= SENVCFG_CBZE;
    }
    env->menvcfg = 0;
#endif /* !CONFIG_USER_ONLY */

    /* on reset elp is clear */
    env->elp = false;
    /* on reset ssp is set to 0 */
    env->ssp = 0;

    env->xl = riscv_cpu_mxl(env);
    cs->exception_index = RISCV_EXCP_NONE;
    env->load_res = -1;
    set_default_nan_mode(1, &env->fp_status);
    /* Default NaN value: sign bit clear, frac msb set */
    set_float_default_nan_pattern(0b01000000, &env->fp_status);
    env->vill = true;

#ifndef CONFIG_USER_ONLY
#ifdef CONFIG_TCG
    env->debug_mode = false;
    env->dcsr = DCSR_DEBUGVER(4);
    env->dpc = 0;
    env->dscratch[0] = 0;
    env->dscratch[1] = 0;

    if (cpu->cfg.debug || cpu->cfg.ext_sdtrig) {
        riscv_trigger_reset_hold(env);
    }
#endif

    if (cpu->cfg.ext_smrnmi) {
        env->rnmip = 0;
        env->mnstatus = set_field(env->mnstatus, MNSTATUS_NMIE, false);
    }

    if (kvm_enabled()) {
        kvm_riscv_reset_vcpu(cpu);
    }
#endif
}

static void riscv_cpu_disas_set_info(const CPUState *s, disassemble_info *info)
{
    const RISCVCPU *cpu = RISCV_CPU(s);
    const CPURISCVState *env = &cpu->env;
    int cap_mode;

    info->target_info = &cpu->cfg;

    /*
     * RISC-V instructions are always little-endian, regardless of the
     * data endianness configured via MSTATUS UBE/SBE/MBE bits.
     */
    info->endian = BFD_ENDIAN_LITTLE;

    switch (env->xl) {
    case MXL_RV32:
        info->print_insn = print_insn_riscv32;
        cap_mode = CS_MODE_RISCV32;
        break;
    case MXL_RV64:
        info->print_insn = print_insn_riscv64;
        cap_mode = CS_MODE_RISCV64;
        break;
    case MXL_RV128:
        info->print_insn = print_insn_riscv128;
        /* capstone v6 doesn't support RV128 */
        return;
    default:
        g_assert_not_reached();
    }

    info->cap_arch = CS_ARCH_RISCV;
    info->cap_insn_unit = 4;
    info->cap_insn_split = 4;

    /*
     * Capstone compresses some features together. See RISCV_getFeatureBits,
     * which maps LLVM feature bits to capstone bits.
     */
    if (riscv_has_ext(env, RVC) || cpu->cfg.ext_zca) {
        cap_mode |= CS_MODE_RISCV_C;
    }
    if (riscv_has_ext(env, RVF)) {
        cap_mode |= CS_MODE_RISCV_FD;
    }
    if (riscv_has_ext(env, RVV)) {
        cap_mode |= CS_MODE_RISCV_V;
    }
    if (cpu->cfg.ext_zfinx || cpu->cfg.ext_zdinx || cpu->cfg.ext_zhinx) {
        cap_mode |= CS_MODE_RISCV_ZFINX;
    }
    if (cpu->cfg.ext_zcmp || cpu->cfg.ext_zcmt || cpu->cfg.ext_zce) {
        cap_mode |= CS_MODE_RISCV_ZCMP_ZCMT_ZCE;
    }
    if (cpu->cfg.ext_zicfiss) {
        cap_mode |= CS_MODE_RISCV_ZICFISS;
    }
    if (riscv_has_ext(env, RVE)) {
        cap_mode |= CS_MODE_RISCV_E;
    }
    if (riscv_has_ext(env, RVA)) {
        cap_mode |= CS_MODE_RISCV_A;
    }
    if (cpu->cfg.ext_xlrbr) {
        cap_mode |= CS_MODE_RISCV_BITMANIP;
    }
    if (cpu->cfg.ext_zba) {
        cap_mode |= CS_MODE_RISCV_ZBA;
    }
    if (cpu->cfg.ext_zbb) {
        cap_mode |= CS_MODE_RISCV_ZBB;
    }
    if (cpu->cfg.ext_zbc) {
        cap_mode |= CS_MODE_RISCV_ZBC;
    }
    if (cpu->cfg.ext_zbkb) {
        cap_mode |= CS_MODE_RISCV_ZBKB;
    }
    if (cpu->cfg.ext_zbkc) {
        cap_mode |= CS_MODE_RISCV_ZBKC;
    }
    if (cpu->cfg.ext_zbkx) {
        cap_mode |= CS_MODE_RISCV_ZBKX;
    }
    if (cpu->cfg.ext_zbs) {
        cap_mode |= CS_MODE_RISCV_ZBS;
    }
    if (cpu->cfg.ext_xtheadba ||
        cpu->cfg.ext_xtheadbb ||
        cpu->cfg.ext_xtheadbs ||
        cpu->cfg.ext_xtheadcmo ||
        cpu->cfg.ext_xtheadcondmov ||
        cpu->cfg.ext_xtheadfmemidx ||
        cpu->cfg.ext_xtheadfmv ||
        cpu->cfg.ext_xtheadmac ||
        cpu->cfg.ext_xtheadmemidx ||
        cpu->cfg.ext_xtheadmempair ||
        cpu->cfg.ext_xtheadsync) {
        cap_mode |= CS_MODE_RISCV_THEAD;
    }
    if (cpu->cfg.ext_XVentanaCondOps) {
        cap_mode |= CS_MODE_RISCV_VENTANA;
    }
    info->cap_mode = cap_mode;
}

#ifndef CONFIG_USER_ONLY
static void riscv_cpu_satp_mode_finalize(RISCVCPU *cpu, Error **errp)
{
    bool rv32 = riscv_cpu_is_32bit(cpu);
    uint16_t supported;
    uint8_t satp_mode_map_max;

    if (!get_satp_mode_supported(cpu, &supported)) {
        /* The CPU wants the hypervisor to decide which satp mode to allow */
        return;
    }

    if (cpu->satp_modes.map == 0) {
        if (cpu->satp_modes.init == 0) {
            /* If unset by the user, we fallback to the default satp mode. */
            set_satp_mode_default_map(cpu);
        } else {
            /*
             * Find the lowest level that was disabled and then enable the
             * first valid level below which can be found in
             * valid_vm_1_10_32/64.
             */
            for (int i = 1; i < 16; ++i) {
                if ((cpu->satp_modes.init & (1 << i)) &&
                    supported & (1 << i)) {
                    for (int j = i - 1; j >= 0; --j) {
                        if (supported & (1 << j)) {
                            cpu->cfg.max_satp_mode = j;
                            return;
                        }
                    }
                }
            }
        }
        return;
    }

    satp_mode_map_max = satp_mode_max_from_map(cpu->satp_modes.map);

    /* Make sure the user asked for a supported configuration (HW and qemu) */
    if (satp_mode_map_max > cpu->cfg.max_satp_mode) {
        error_setg(errp, "satp_mode %s is higher than hw max capability %s",
                   satp_mode_str(satp_mode_map_max, rv32),
                   satp_mode_str(cpu->cfg.max_satp_mode, rv32));
        return;
    }

    /*
     * Make sure the user did not ask for an invalid configuration as per
     * the specification.
     */
    if (!rv32) {
        for (int i = satp_mode_map_max - 1; i >= 0; --i) {
            if (!(cpu->satp_modes.map & (1 << i)) &&
                (cpu->satp_modes.init & (1 << i)) &&
                (supported & (1 << i))) {
                error_setg(errp, "cannot disable %s satp mode if %s "
                           "is enabled", satp_mode_str(i, false),
                           satp_mode_str(satp_mode_map_max, false));
                return;
            }
        }
    }

    cpu->cfg.max_satp_mode = satp_mode_map_max;
}
#endif

void riscv_cpu_finalize_features(RISCVCPU *cpu, Error **errp)
{
    Error *local_err = NULL;

#ifndef CONFIG_USER_ONLY
    riscv_cpu_satp_mode_finalize(cpu, &local_err);
    if (local_err != NULL) {
        error_propagate(errp, local_err);
        return;
    }
#endif

    if (tcg_enabled()) {
        riscv_tcg_cpu_finalize_features(cpu, &local_err);
        if (local_err != NULL) {
            error_propagate(errp, local_err);
            return;
        }
        riscv_tcg_cpu_finalize_dynamic_decoder(cpu);
    } else if (kvm_enabled()) {
        riscv_kvm_cpu_finalize_features(cpu, &local_err);
        if (local_err != NULL) {
            error_propagate(errp, local_err);
            return;
        }
    }
}

static void riscv_cpu_realize(DeviceState *dev, Error **errp)
{
    CPUState *cs = CPU(dev);
    RISCVCPU *cpu = RISCV_CPU(dev);
    RISCVCPUClass *mcc = RISCV_CPU_GET_CLASS(dev);
    Error *local_err = NULL;

    cpu_common_realize(cs, &local_err);
    if (local_err != NULL) {
        error_propagate(errp, local_err);
        return;
    }

    riscv_cpu_finalize_features(cpu, &local_err);
    if (local_err != NULL) {
        error_propagate(errp, local_err);
        return;
    }

    riscv_cpu_register_gdb_regs_for_features(cs);

#if defined(CONFIG_TCG) && !defined(CONFIG_USER_ONLY)
    if (cpu->cfg.debug || cpu->cfg.ext_sdtrig) {
        riscv_trigger_realize(&cpu->env);
    }
#endif

    qemu_init_vcpu(cs);
    cpu_reset(cs);

    mcc->parent_realize(dev, errp);
}

static void riscv_cpu_unrealize(DeviceState *dev)
{
    RISCVCPUClass *mcc = RISCV_CPU_GET_CLASS(dev);
#if defined(CONFIG_TCG) && !defined(CONFIG_USER_ONLY)
    RISCVCPU *cpu = RISCV_CPU(dev);

    if (cpu->cfg.debug || cpu->cfg.ext_sdtrig) {
        riscv_trigger_unrealize(&cpu->env);
    }
#endif
    mcc->parent_unrealize(dev);
}

bool riscv_cpu_accelerator_compatible(RISCVCPU *cpu)
{
    if (tcg_enabled()) {
        return riscv_cpu_tcg_compatible(cpu);
    }

    return true;
}

#ifndef CONFIG_USER_ONLY
static void cpu_riscv_get_satp(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    RISCVSATPModes *satp_modes = opaque;
    uint8_t satp = satp_mode_from_str(name);
    bool value;

    value = satp_modes->map & (1 << satp);

    visit_type_bool(v, name, &value, errp);
}

static void cpu_riscv_set_satp(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    RISCVSATPModes *satp_modes = opaque;
    uint8_t satp = satp_mode_from_str(name);
    bool value;

    if (!visit_type_bool(v, name, &value, errp)) {
        return;
    }

    satp_modes->map = deposit32(satp_modes->map, satp, 1, value);
    satp_modes->init |= 1 << satp;
}

void riscv_add_satp_mode_properties(Object *obj)
{
    RISCVCPU *cpu = RISCV_CPU(obj);

    object_property_add(obj, "svbare", "bool", &bool_type_info,
                        cpu_riscv_get_satp,
                        cpu_riscv_set_satp, NULL, &cpu->satp_modes);

    if (cpu->env.misa_mxl == MXL_RV32) {
        object_property_add(obj, "sv32", "bool", &bool_type_info,
                            cpu_riscv_get_satp,
                            cpu_riscv_set_satp, NULL, &cpu->satp_modes);
    } else {
        object_property_add(obj, "sv39", "bool", &bool_type_info,
                            cpu_riscv_get_satp,
                            cpu_riscv_set_satp, NULL, &cpu->satp_modes);
        object_property_add(obj, "sv48", "bool", &bool_type_info,
                            cpu_riscv_get_satp,
                            cpu_riscv_set_satp, NULL, &cpu->satp_modes);
        object_property_add(obj, "sv57", "bool", &bool_type_info,
                            cpu_riscv_get_satp,
                            cpu_riscv_set_satp, NULL, &cpu->satp_modes);
        object_property_add(obj, "sv64", "bool", &bool_type_info,
                            cpu_riscv_get_satp,
                            cpu_riscv_set_satp, NULL, &cpu->satp_modes);
    }
}

static void riscv_cpu_set_irq(void *opaque, int irq, int level)
{
    RISCVCPU *cpu = RISCV_CPU(opaque);
    CPURISCVState *env = &cpu->env;

    if (irq < IRQ_LOCAL_MAX) {
        switch (irq) {
        case IRQ_U_SOFT:
        case IRQ_S_SOFT:
        case IRQ_VS_SOFT:
        case IRQ_M_SOFT:
        case IRQ_U_TIMER:
        case IRQ_S_TIMER:
        case IRQ_VS_TIMER:
        case IRQ_M_TIMER:
        case IRQ_U_EXT:
        case IRQ_VS_EXT:
        case IRQ_M_EXT:
            if (kvm_enabled()) {
                kvm_riscv_set_irq(cpu, irq, level);
            }

#ifdef CONFIG_TCG
            if (tcg_enabled() || qtest_enabled()) {
                riscv_cpu_update_mip(env, 1 << irq, BOOL_TO_MASK(level));
            }
#endif
             break;
        case IRQ_S_EXT:
            if (kvm_enabled()) {
                kvm_riscv_set_irq(cpu, irq, level);
            }

#ifdef CONFIG_TCG
            if (tcg_enabled() || qtest_enabled()) {
                env->external_seip = level;
                riscv_cpu_update_mip(env, 1 << irq,
                                     BOOL_TO_MASK(level | env->software_seip));
            }
#endif
            break;
        default:
            g_assert_not_reached();
        }
    } else if (irq < (IRQ_LOCAL_MAX + IRQ_LOCAL_GUEST_MAX)) {
        /* Require H-extension for handling guest local interrupts */
        if (!riscv_has_ext(env, RVH)) {
            g_assert_not_reached();
        }

        /* Compute bit position in HGEIP CSR */
        irq = irq - IRQ_LOCAL_MAX + 1;
        if (env->geilen < irq) {
            g_assert_not_reached();
        }

        /* Update HGEIP CSR */
        env->hgeip &= ~(1ULL << irq);
        if (level) {
            env->hgeip |= 1ULL << irq;
        }

        if (kvm_enabled()) {
            kvm_riscv_set_irq(cpu, irq, level);
        }
#ifdef CONFIG_TCG
        if (tcg_enabled() || qtest_enabled()) {
            /* Update mip.SGEIP bit */
            riscv_cpu_update_mip(env, MIP_SGEIP,
                                 BOOL_TO_MASK(!!(env->hgeie & env->hgeip)));
        }
#endif
    } else {
        g_assert_not_reached();
    }
}
#endif /* CONFIG_USER_ONLY */

static bool riscv_cpu_is_dynamic(Object *cpu_obj)
{
    return object_dynamic_cast(cpu_obj, TYPE_RISCV_DYNAMIC_CPU) != NULL;
}

static void riscv_cpu_init(Object *obj)
{
    RISCVCPUClass *mcc = RISCV_CPU_GET_CLASS(obj);
    RISCVCPU *cpu = RISCV_CPU(obj);
    CPURISCVState *env = &cpu->env;

    env->misa_mxl = mcc->def->misa_mxl_max;

#ifndef CONFIG_USER_ONLY
    qdev_init_gpio_in(DEVICE(obj), riscv_cpu_set_irq,
                      IRQ_LOCAL_MAX + IRQ_LOCAL_GUEST_MAX);
    if (mcc->def->num_triggers) {
        env->num_triggers = mcc->def->num_triggers;
    }

#endif /* CONFIG_USER_ONLY */

    cpu->user_options = g_hash_table_new(g_str_hash, g_str_equal);

    /*
     * The timer and performance counters extensions were supported
     * in QEMU before they were added as discrete extensions in the
     * ISA. To keep compatibility we'll always default them to 'true'
     * for all CPUs. Each accelerator will decide what to do when
     * users disable them.
     */
    RISCV_CPU(obj)->cfg.ext_zicntr = !mcc->def->bare;
    RISCV_CPU(obj)->cfg.ext_zihpm = !mcc->def->bare;

    /* Default values for non-bool cpu properties */
    cpu->cfg.pmu_mask = MAKE_64BIT_MASK(3, 16);
    cpu->cfg.vlenb = 128 >> 3;
    cpu->cfg.elen = 64;
    cpu->cfg.cbom_blocksize = 64;
    cpu->cfg.cbop_blocksize = 64;
    cpu->cfg.cboz_blocksize = 64;
    cpu->cfg.pmp_regions = 16;
#ifndef CONFIG_USER_ONLY
    cpu->cfg.pmp_granularity = MIN_RISCV_PMP_GRANULARITY;
#endif
    cpu->env.vext_ver = VEXT_VERSION_1_00_0;
    cpu->cfg.max_satp_mode = -1;

    /*
     * The way we're handling profiles does not cope well with QMP
     * instropection.  We have a static array that stores RISCVCPUProfiles
     * objs that hold runtime state for the lifetime of the QEMU process.
     * Thus setting profile->enabled once, e.g. when instropecting a
     * profile CPU, will leave the flag set for subsequent intropections.
     *
     * For now, clear all 'enabled' flags to avoid misleading QMP w.r.t
     * profiles being set.
     *
     * FIXME: a better long term solution is to remove profile->enabled
     * and just use regular cpu->cfg flags, avoiding static variables
     * storing dynamic state.  This will help us not only with QMP but
     * also single-binary support.
     */
    for (int i = 0; riscv_profiles[i] != NULL; i++) {
        riscv_profiles[i]->enabled = false;
    }

    if (mcc->def->profile) {
        mcc->def->profile->enabled = true;
    }

    cpu->cfg.mvendorid = RISCV_CPU_MVENDORID;
    cpu->cfg.marchid = RISCV_CPU_MARCHID;
    cpu->cfg.mimpid = RISCV_CPU_MIMPID;

    env->misa_ext_mask = env->misa_ext = mcc->def->misa_ext;
    riscv_cpu_cfg_merge(&cpu->cfg, &mcc->def->cfg);

    if (mcc->def->priv_spec != RISCV_PROFILE_ATTR_UNUSED) {
        cpu->env.priv_ver = mcc->def->priv_spec;
    }
    if (mcc->def->vext_spec != RISCV_PROFILE_ATTR_UNUSED) {
        cpu->env.vext_ver = mcc->def->vext_spec;
    }

    accel_cpu_instance_init(CPU(obj));
}

typedef struct misa_ext_info {
    const char *name;
    const char *description;
} MISAExtInfo;

#define MISA_INFO_IDX(_bit) \
    __builtin_ctz(_bit)

#define MISA_EXT_INFO(_bit, _propname, _descr) \
    [MISA_INFO_IDX(_bit)] = {.name = _propname, .description = _descr}

static const MISAExtInfo misa_ext_info_arr[] = {
    MISA_EXT_INFO(RVA, "a", "Atomic instructions"),
    MISA_EXT_INFO(RVC, "c", "Compressed instructions"),
    MISA_EXT_INFO(RVD, "d", "Double-precision float point"),
    MISA_EXT_INFO(RVF, "f", "Single-precision float point"),
    MISA_EXT_INFO(RVI, "i", "Base integer instruction set"),
    MISA_EXT_INFO(RVE, "e", "Base integer instruction set (embedded)"),
    MISA_EXT_INFO(RVM, "m", "Integer multiplication and division"),
    MISA_EXT_INFO(RVS, "s", "Supervisor-level instructions"),
    MISA_EXT_INFO(RVU, "u", "User-level instructions"),
    MISA_EXT_INFO(RVH, "h", "Hypervisor"),
    MISA_EXT_INFO(RVV, "v", "Vector operations"),
    MISA_EXT_INFO(RVG, "g", "General purpose (IMAFD_Zicsr_Zifencei)"),
    MISA_EXT_INFO(RVB, "b", "Bit manipulation (Zba_Zbb_Zbs)")
};

static void riscv_cpu_validate_misa_mxl(RISCVCPUClass *mcc)
{
    CPUClass *cc = CPU_CLASS(mcc);

    /* Validate that MISA_MXL is set properly. */
    switch (mcc->def->misa_mxl_max) {
#ifdef TARGET_RISCV64
    case MXL_RV64:
    case MXL_RV128:
        cc->gdb_core_xml_file = "riscv-64bit-cpu.xml";
        break;
#endif
    case MXL_RV32:
        cc->gdb_core_xml_file = "riscv-32bit-cpu.xml";
        break;
    default:
        g_assert_not_reached();
    }
}

static int riscv_validate_misa_info_idx(uint32_t bit)
{
    int idx;

    /*
     * Our lowest valid input (RVA) is 1 and
     * __builtin_ctz() is UB with zero.
     */
    g_assert(bit != 0);
    idx = MISA_INFO_IDX(bit);

    g_assert(idx < ARRAY_SIZE(misa_ext_info_arr));
    return idx;
}

const char *riscv_get_misa_ext_name(uint32_t bit)
{
    int idx = riscv_validate_misa_info_idx(bit);
    const char *val = misa_ext_info_arr[idx].name;

    g_assert(val != NULL);
    return val;
}

const char *riscv_get_misa_ext_description(uint32_t bit)
{
    int idx = riscv_validate_misa_info_idx(bit);
    const char *val = misa_ext_info_arr[idx].description;

    g_assert(val != NULL);
    return val;
}

static void cpu_set_prop_err(RISCVCPU *cpu, const char *propname,
                             Error **errp)
{
    g_autofree char *cpuname = riscv_cpu_get_name(cpu);
    error_setg(errp, "CPU '%s' does not allow changing the value of '%s'",
               cpuname, propname);
}

static void prop_pmu_num_set(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint8_t pmu_num, curr_pmu_num;
    uint32_t pmu_mask;

    visit_type_uint8(v, name, &pmu_num, errp);

    curr_pmu_num = ctpop32(cpu->cfg.pmu_mask);

    if (pmu_num != curr_pmu_num && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        error_append_hint(errp, "Current '%s' val: %u\n",
                          name, curr_pmu_num);
        return;
    }

    if (pmu_num > (RV_MAX_MHPMCOUNTERS - 3)) {
        error_setg(errp, "Number of counters exceeds maximum available");
        return;
    }

    if (pmu_num == 0) {
        pmu_mask = 0;
    } else {
        pmu_mask = MAKE_64BIT_MASK(3, pmu_num);
    }

    warn_report("\"pmu-num\" property is deprecated; use \"pmu-mask\"");
    cpu->cfg.pmu_mask = pmu_mask;
    cpu_option_add_user_setting(cpu, "pmu-mask");
}

static void prop_pmu_num_get(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint8_t pmu_num = ctpop32(cpu->cfg.pmu_mask);

    visit_type_uint8(v, name, &pmu_num, errp);
}

static const PropertyInfo prop_pmu_num = {
    .type = "uint8",
    .qapi_type = &uint8_type_info,
    .description = "pmu-num",
    .get = prop_pmu_num_get,
    .set = prop_pmu_num_set,
};

static void prop_pmu_mask_set(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint32_t value;
    uint8_t pmu_num;

    visit_type_uint32(v, name, &value, errp);

    if (value != cpu->cfg.pmu_mask && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        error_append_hint(errp, "Current '%s' val: %x\n",
                          name, cpu->cfg.pmu_mask);
        return;
    }

    pmu_num = ctpop32(value);

    if (pmu_num > (RV_MAX_MHPMCOUNTERS - 3)) {
        error_setg(errp, "Number of counters exceeds maximum available");
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->cfg.pmu_mask = value;
}

static void prop_pmu_mask_get(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    uint32_t pmu_mask = RISCV_CPU(obj)->cfg.pmu_mask;

    visit_type_uint32(v, name, &pmu_mask, errp);
}

static const PropertyInfo prop_pmu_mask = {
    .type = "uint32",
    .qapi_type = &uint32_type_info,
    .description = "pmu-mask",
    .get = prop_pmu_mask_get,
    .set = prop_pmu_mask_set,
};

static void prop_mmu_set(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    bool value;

    visit_type_bool(v, name, &value, errp);

    if (cpu->cfg.mmu != value && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, "mmu", errp);
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->cfg.mmu = value;
}

static void prop_mmu_get(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    bool value = RISCV_CPU(obj)->cfg.mmu;

    visit_type_bool(v, name, &value, errp);
}

static const PropertyInfo prop_mmu = {
    .type = "bool",
    .qapi_type = &bool_type_info,
    .description = "mmu",
    .get = prop_mmu_get,
    .set = prop_mmu_set,
};

#ifndef CONFIG_USER_ONLY
static void prop_pmp_set(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    bool value;

    visit_type_bool(v, name, &value, errp);

    if (cpu->cfg.pmp != value && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->cfg.pmp = value;
}

static void prop_pmp_get(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    bool value = RISCV_CPU(obj)->cfg.pmp;

    visit_type_bool(v, name, &value, errp);
}

static const PropertyInfo prop_pmp = {
    .type = "bool",
    .qapi_type = &bool_type_info,
    .description = "pmp",
    .get = prop_pmp_get,
    .set = prop_pmp_set,
};

static void prop_num_pmp_regions_set(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint8_t value;

    visit_type_uint8(v, name, &value, errp);

    if (cpu->cfg.pmp_regions != value && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        return;
    }

    if (cpu->env.priv_ver < PRIV_VERSION_1_12_0 && value > OLD_MAX_RISCV_PMPS) {
        error_setg(errp, "Number of PMP regions exceeds maximum available");
        return;
    } else if (value > MAX_RISCV_PMPS) {
        error_setg(errp, "Number of PMP regions exceeds maximum available");
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->cfg.pmp_regions = value;
}

static void prop_num_pmp_regions_get(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    uint8_t value = RISCV_CPU(obj)->cfg.pmp_regions;

    visit_type_uint8(v, name, &value, errp);
}

static const PropertyInfo prop_num_pmp_regions = {
    .type = "uint8",
    .qapi_type = &uint8_type_info,
    .description = "num-pmp-regions",
    .get = prop_num_pmp_regions_get,
    .set = prop_num_pmp_regions_set,
};

static void prop_pmp_granularity_set(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint32_t value;

    visit_type_uint32(v, name, &value, errp);

    if ((value < MIN_RISCV_PMP_GRANULARITY) && (value & (value - 1))) {
        error_setg(errp, "PMP granularity must be a power of 2 and at least %d",
                   MIN_RISCV_PMP_GRANULARITY);
        return;
    }

    if (cpu->cfg.pmp_granularity != value && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->cfg.pmp_granularity = value;
}

static void prop_pmp_granularity_get(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    uint32_t value = RISCV_CPU(obj)->cfg.pmp_granularity;

    visit_type_uint32(v, name, &value, errp);
}

static const PropertyInfo prop_pmp_granularity = {
    .type = "uint32",
    .qapi_type = &uint32_type_info,
    .description = "pmp-granularity",
    .get = prop_pmp_granularity_get,
    .set = prop_pmp_granularity_set,
};
#endif /* !CONFIG_USER_ONLY */

static int priv_spec_from_str(const char *priv_spec_str)
{
    int priv_version = -1;

    if (!g_strcmp0(priv_spec_str, PRIV_VER_1_13_0_STR)) {
        priv_version = PRIV_VERSION_1_13_0;
    } else if (!g_strcmp0(priv_spec_str, PRIV_VER_1_12_0_STR)) {
        priv_version = PRIV_VERSION_1_12_0;
    } else if (!g_strcmp0(priv_spec_str, PRIV_VER_1_11_0_STR)) {
        priv_version = PRIV_VERSION_1_11_0;
    } else if (!g_strcmp0(priv_spec_str, PRIV_VER_1_10_0_STR)) {
        priv_version = PRIV_VERSION_1_10_0;
    }

    return priv_version;
}

const char *priv_spec_to_str(int priv_version)
{
    switch (priv_version) {
    case PRIV_VERSION_1_10_0:
        return PRIV_VER_1_10_0_STR;
    case PRIV_VERSION_1_11_0:
        return PRIV_VER_1_11_0_STR;
    case PRIV_VERSION_1_12_0:
        return PRIV_VER_1_12_0_STR;
    case PRIV_VERSION_1_13_0:
        return PRIV_VER_1_13_0_STR;
    default:
        return NULL;
    }
}

static void prop_priv_spec_set(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    g_autofree char *value = NULL;
    int priv_version = -1;

    visit_type_str(v, name, &value, errp);

    priv_version = priv_spec_from_str(value);
    if (priv_version < 0) {
        error_setg(errp, "Unsupported privilege spec version '%s'", value);
        return;
    }

    if (priv_version != cpu->env.priv_ver && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        error_append_hint(errp, "Current '%s' val: %s\n", name,
                          object_property_get_str(obj, name, NULL));
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->env.priv_ver = priv_version;
}

static void prop_priv_spec_get(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    const char *value = priv_spec_to_str(cpu->env.priv_ver);

    visit_type_str(v, name, (char **)&value, errp);
}

static const PropertyInfo prop_priv_spec = {
    .type = "str",
    .qapi_type = &str_type_info,
    .description = "priv_spec",
    /* FIXME enum? */
    .get = prop_priv_spec_get,
    .set = prop_priv_spec_set,
};

static void prop_vext_spec_set(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    g_autofree char *value = NULL;

    visit_type_str(v, name, &value, errp);

    if (g_strcmp0(value, VEXT_VER_1_00_0_STR) != 0) {
        error_setg(errp, "Unsupported vector spec version '%s'", value);
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->env.vext_ver = VEXT_VERSION_1_00_0;
}

static void prop_vext_spec_get(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    const char *value = VEXT_VER_1_00_0_STR;

    visit_type_str(v, name, (char **)&value, errp);
}

static const PropertyInfo prop_vext_spec = {
    .type = "str",
    .qapi_type = &str_type_info,
    .description = "vext_spec",
    /* FIXME enum? */
    .get = prop_vext_spec_get,
    .set = prop_vext_spec_set,
};

static void prop_vlen_set(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint16_t cpu_vlen = cpu->cfg.vlenb << 3;
    uint16_t value;

    if (!visit_type_uint16(v, name, &value, errp)) {
        return;
    }

    if (!is_power_of_2(value)) {
        error_setg(errp, "Vector extension VLEN must be power of 2");
        return;
    }

    if (value != cpu_vlen && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        error_append_hint(errp, "Current '%s' val: %u\n",
                          name, cpu_vlen);
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->cfg.vlenb = value >> 3;
}

static void prop_vlen_get(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    uint16_t value = RISCV_CPU(obj)->cfg.vlenb << 3;

    visit_type_uint16(v, name, &value, errp);
}

static const PropertyInfo prop_vlen = {
    .type = "uint16",
    .qapi_type = &uint16_type_info,
    .description = "vlen",
    .get = prop_vlen_get,
    .set = prop_vlen_set,
};

static void prop_elen_set(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint16_t value;

    if (!visit_type_uint16(v, name, &value, errp)) {
        return;
    }

    if (!is_power_of_2(value)) {
        error_setg(errp, "Vector extension ELEN must be power of 2");
        return;
    }

    if (value != cpu->cfg.elen && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        error_append_hint(errp, "Current '%s' val: %u\n",
                          name, cpu->cfg.elen);
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->cfg.elen = value;
}

static void prop_elen_get(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    uint16_t value = RISCV_CPU(obj)->cfg.elen;

    visit_type_uint16(v, name, &value, errp);
}

static const PropertyInfo prop_elen = {
    .type = "uint16",
    .qapi_type = &uint16_type_info,
    .description = "elen",
    .get = prop_elen_get,
    .set = prop_elen_set,
};

static void prop_cbom_blksize_set(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint16_t value;

    if (!visit_type_uint16(v, name, &value, errp)) {
        return;
    }

    if (value != cpu->cfg.cbom_blocksize && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        error_append_hint(errp, "Current '%s' val: %u\n",
                          name, cpu->cfg.cbom_blocksize);
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->cfg.cbom_blocksize = value;
}

static void prop_cbom_blksize_get(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    uint16_t value = RISCV_CPU(obj)->cfg.cbom_blocksize;

    visit_type_uint16(v, name, &value, errp);
}

static const PropertyInfo prop_cbom_blksize = {
    .type = "uint16",
    .qapi_type = &uint16_type_info,
    .description = "cbom_blocksize",
    .get = prop_cbom_blksize_get,
    .set = prop_cbom_blksize_set,
};

static void prop_cbop_blksize_set(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint16_t value;

    if (!visit_type_uint16(v, name, &value, errp)) {
        return;
    }

    if (value != cpu->cfg.cbop_blocksize && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        error_append_hint(errp, "Current '%s' val: %u\n",
                          name, cpu->cfg.cbop_blocksize);
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->cfg.cbop_blocksize = value;
}

static void prop_cbop_blksize_get(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    uint16_t value = RISCV_CPU(obj)->cfg.cbop_blocksize;

    visit_type_uint16(v, name, &value, errp);
}

static const PropertyInfo prop_cbop_blksize = {
    .type = "uint16",
    .qapi_type = &uint16_type_info,
    .description = "cbop_blocksize",
    .get = prop_cbop_blksize_get,
    .set = prop_cbop_blksize_set,
};

static void prop_cboz_blksize_set(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint16_t value;

    if (!visit_type_uint16(v, name, &value, errp)) {
        return;
    }

    if (value != cpu->cfg.cboz_blocksize && riscv_cpu_is_vendor(obj)) {
        cpu_set_prop_err(cpu, name, errp);
        error_append_hint(errp, "Current '%s' val: %u\n",
                          name, cpu->cfg.cboz_blocksize);
        return;
    }

    cpu_option_add_user_setting(cpu, name);
    cpu->cfg.cboz_blocksize = value;
}

static void prop_cboz_blksize_get(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    uint16_t value = RISCV_CPU(obj)->cfg.cboz_blocksize;

    visit_type_uint16(v, name, &value, errp);
}

static const PropertyInfo prop_cboz_blksize = {
    .type = "uint16",
    .qapi_type = &uint16_type_info,
    .description = "cboz_blocksize",
    .get = prop_cboz_blksize_get,
    .set = prop_cboz_blksize_set,
};

static void prop_mvendorid_set(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    bool dynamic_cpu = riscv_cpu_is_dynamic(obj);
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint32_t prev_val = cpu->cfg.mvendorid;
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }

    if (!dynamic_cpu && prev_val != value) {
        error_setg(errp, "Unable to change %s mvendorid (0x%x)",
                   object_get_typename(obj), prev_val);
        return;
    }

    cpu->cfg.mvendorid = value;
}

static void prop_mvendorid_get(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    uint32_t value = RISCV_CPU(obj)->cfg.mvendorid;

    visit_type_uint32(v, name, &value, errp);
}

static const PropertyInfo prop_mvendorid = {
    .type = "uint32",
    .qapi_type = &uint32_type_info,
    .description = "mvendorid",
    .get = prop_mvendorid_get,
    .set = prop_mvendorid_set,
};

static void prop_mimpid_set(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    bool dynamic_cpu = riscv_cpu_is_dynamic(obj);
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint64_t prev_val = cpu->cfg.mimpid;
    uint64_t value;

    if (!visit_type_uint64(v, name, &value, errp)) {
        return;
    }

    if (!dynamic_cpu && prev_val != value) {
        error_setg(errp, "Unable to change %s mimpid (0x%" PRIu64 ")",
                   object_get_typename(obj), prev_val);
        return;
    }

    cpu->cfg.mimpid = value;
}

static void prop_mimpid_get(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    uint64_t value = RISCV_CPU(obj)->cfg.mimpid;

    visit_type_uint64(v, name, &value, errp);
}

static const PropertyInfo prop_mimpid = {
    .type = "uint64",
    .qapi_type = &uint64_type_info,
    .description = "mimpid",
    .get = prop_mimpid_get,
    .set = prop_mimpid_set,
};

static void prop_marchid_set(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    bool dynamic_cpu = riscv_cpu_is_dynamic(obj);
    RISCVCPU *cpu = RISCV_CPU(obj);
    uint64_t prev_val = cpu->cfg.marchid;
    uint64_t value, invalid_val;
    uint32_t mxlen = 0;

    if (!visit_type_uint64(v, name, &value, errp)) {
        return;
    }

    if (!dynamic_cpu && prev_val != value) {
        error_setg(errp, "Unable to change %s marchid (0x%" PRIu64 ")",
                   object_get_typename(obj), prev_val);
        return;
    }

    switch (riscv_cpu_mxl(&cpu->env)) {
    case MXL_RV32:
        mxlen = 32;
        break;
    case MXL_RV64:
    case MXL_RV128:
        mxlen = 64;
        break;
    default:
        g_assert_not_reached();
    }

    invalid_val = 1ULL << (mxlen - 1);

    if (value == invalid_val) {
        error_setg(errp, "Unable to set marchid with MSB (%u) bit set "
                         "and the remaining bits zero", mxlen);
        return;
    }

    cpu->cfg.marchid = value;
}

static void prop_marchid_get(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    uint64_t value = RISCV_CPU(obj)->cfg.marchid;

    visit_type_uint64(v, name, &value, errp);
}

static const PropertyInfo prop_marchid = {
    .type = "uint64",
    .qapi_type = &uint64_type_info,
    .description = "marchid",
    .get = prop_marchid_get,
    .set = prop_marchid_set,
};

/*
 * RVA22U64 defines some 'named features' that are cache
 * related: Za64rs, Zic64b, Ziccif, Ziccrse, Ziccamoa
 * and Zicclsm. They are always implemented in TCG and
 * doesn't need to be manually enabled by the profile.
 */
static RISCVCPUProfile RVA22U64 = {
    .u_parent = NULL,
    .s_parent = NULL,
    .name = "rva22u64",
    .misa_ext = RVI | RVM | RVA | RVF | RVD | RVC | RVB | RVU,
    .priv_spec = RISCV_PROFILE_ATTR_UNUSED,
    .satp_mode = RISCV_PROFILE_ATTR_UNUSED,
    .ext_offsets = {
        CPU_CFG_OFFSET(ext_zicsr), CPU_CFG_OFFSET(ext_zihintpause),
        CPU_CFG_OFFSET(ext_zba), CPU_CFG_OFFSET(ext_zbb),
        CPU_CFG_OFFSET(ext_zbs), CPU_CFG_OFFSET(ext_zfhmin),
        CPU_CFG_OFFSET(ext_zkt), CPU_CFG_OFFSET(ext_zicntr),
        CPU_CFG_OFFSET(ext_zihpm), CPU_CFG_OFFSET(ext_zicbom),
        CPU_CFG_OFFSET(ext_zicbop), CPU_CFG_OFFSET(ext_zicboz),
        CPU_CFG_OFFSET(ext_zicclsm),

        /* mandatory named features for this profile */
        CPU_CFG_OFFSET(ext_zic64b),

        RISCV_PROFILE_EXT_LIST_END
    }
};

/*
 * As with RVA22U64, RVA22S64 also defines 'named features'.
 *
 * Cache related features that we consider enabled since we don't
 * implement cache: Ssccptr
 *
 * Other named features that we already implement: Sstvecd, Sstvala,
 * Sscounterenw
 *
 * The remaining features/extensions comes from RVA22U64.
 */
static RISCVCPUProfile RVA22S64 = {
    .u_parent = &RVA22U64,
    .s_parent = NULL,
    .name = "rva22s64",
    .misa_ext = RVS,
    .priv_spec = PRIV_VERSION_1_12_0,
    .satp_mode = VM_1_10_SV39,
    .ext_offsets = {
        /* rva22s64 exts */
        CPU_CFG_OFFSET(ext_zifencei), CPU_CFG_OFFSET(ext_svpbmt),
        CPU_CFG_OFFSET(ext_svinval), CPU_CFG_OFFSET(ext_svade),

        RISCV_PROFILE_EXT_LIST_END
    }
};

/*
 * All mandatory extensions from RVA22U64 are present
 * in RVA23U64 so set RVA22 as a parent. We need to
 * declare just the newly added mandatory extensions.
 */
static RISCVCPUProfile RVA23U64 = {
    .u_parent = &RVA22U64,
    .s_parent = NULL,
    .name = "rva23u64",
    .misa_ext = RVV,
    .priv_spec = RISCV_PROFILE_ATTR_UNUSED,
    .satp_mode = RISCV_PROFILE_ATTR_UNUSED,
    .ext_offsets = {
        CPU_CFG_OFFSET(ext_zvfhmin), CPU_CFG_OFFSET(ext_zvbb),
        CPU_CFG_OFFSET(ext_zvkt), CPU_CFG_OFFSET(ext_zihintntl),
        CPU_CFG_OFFSET(ext_zicond), CPU_CFG_OFFSET(ext_zimop),
        CPU_CFG_OFFSET(ext_zcmop), CPU_CFG_OFFSET(ext_zcb),
        CPU_CFG_OFFSET(ext_zfa), CPU_CFG_OFFSET(ext_zawrs),
        CPU_CFG_OFFSET(ext_supm),

        RISCV_PROFILE_EXT_LIST_END
    }
};

/*
 * As with RVA23U64, RVA23S64 also defines 'named features'.
 *
 * Cache related features that we consider enabled since we don't
 * implement cache: Ssccptr
 *
 * Other named features that we already implement: Sstvecd, Sstvala,
 * Sscounterenw, Ssu64xl
 *
 * The remaining features/extensions comes from RVA23S64.
 */
static RISCVCPUProfile RVA23S64 = {
    .u_parent = &RVA23U64,
    .s_parent = &RVA22S64,
    .name = "rva23s64",
    .misa_ext = RVS,
    .priv_spec = PRIV_VERSION_1_13_0,
    .satp_mode = VM_1_10_SV39,
    .ext_offsets = {
        /* New in RVA23S64 */
        CPU_CFG_OFFSET(ext_svnapot), CPU_CFG_OFFSET(ext_sstc),
        CPU_CFG_OFFSET(ext_sscofpmf), CPU_CFG_OFFSET(ext_ssnpm),

        /* Named features: Sha */
        CPU_CFG_OFFSET(ext_sha),

        RISCV_PROFILE_EXT_LIST_END
    }
};

/*
 * This riscv-server-ref entry isn't a profile per se but its
 * CPU definition can be modelled as a profile that extends
 * RVA23, with additional things on top of it, and allowing
 * future CPUs to derive from it via
 * ".profile = &RVServerRef1_0;".
 */
static RISCVCPUProfile RVServerRef1_0 = {
    .s_parent = &RVA23S64,
    .name = "riscv-server-ref-1.0",
    .satp_mode = VM_1_10_SV48,
    .priv_spec = PRIV_VERSION_1_13_0,
    .ext_offsets = {
        CPU_CFG_OFFSET(ext_zkr),
        CPU_CFG_OFFSET(ext_sdext),
        CPU_CFG_OFFSET(ext_sdtrig),
        CPU_CFG_OFFSET(ext_ssaia),
        CPU_CFG_OFFSET(ext_ssccfg),
        /* ssstrict is always enabled for PRIV_VER_1_12+ */

        RISCV_PROFILE_EXT_LIST_END
    }
};


RISCVCPUProfile *riscv_profiles[] = {
    &RVA22U64,
    &RVA22S64,
    &RVA23U64,
    &RVA23S64,
    &RVServerRef1_0,
    NULL,
};

static RISCVCPUImpliedExtsRule RVA_IMPLIED = {
    .is_misa = true,
    .ext = RVA,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zalrsc), CPU_CFG_OFFSET(ext_zaamo),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule RVD_IMPLIED = {
    .is_misa = true,
    .ext = RVD,
    .implied_misa_exts = RVF,
    .implied_multi_exts = { RISCV_IMPLIED_EXTS_RULE_END },
};

static RISCVCPUImpliedExtsRule RVF_IMPLIED = {
    .is_misa = true,
    .ext = RVF,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zicsr),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule RVM_IMPLIED = {
    .is_misa = true,
    .ext = RVM,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zmmul),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule RVV_IMPLIED = {
    .is_misa = true,
    .ext = RVV,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve64d),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule RVG_IMPLIED = {
    .is_misa = true,
    .ext = RVG,
    .implied_misa_exts = RVI | RVM | RVA | RVF | RVD,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zicsr),
        CPU_CFG_OFFSET(ext_zifencei),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule RVB_IMPLIED = {
    .is_misa = true,
    .ext = RVB,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zba), CPU_CFG_OFFSET(ext_zbb),
        CPU_CFG_OFFSET(ext_zbs),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZCB_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zcb),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zca),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZCD_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zcd),
    .implied_misa_exts = RVD,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zca),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZCE_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zce),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zcb), CPU_CFG_OFFSET(ext_zcmp),
        CPU_CFG_OFFSET(ext_zcmt),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZCF_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zcf),
    .implied_misa_exts = RVF,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zca),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZCMP_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zcmp),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zca),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZCMT_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zcmt),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zca), CPU_CFG_OFFSET(ext_zicsr),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZDINX_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zdinx),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zfinx),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZFA_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zfa),
    .implied_misa_exts = RVF,
    .implied_multi_exts = { RISCV_IMPLIED_EXTS_RULE_END },
};

static RISCVCPUImpliedExtsRule ZFBFMIN_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zfbfmin),
    .implied_misa_exts = RVF,
    .implied_multi_exts = { RISCV_IMPLIED_EXTS_RULE_END },
};

static RISCVCPUImpliedExtsRule ZFH_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zfh),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zfhmin),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZFHMIN_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zfhmin),
    .implied_misa_exts = RVF,
    .implied_multi_exts = { RISCV_IMPLIED_EXTS_RULE_END },
};

static RISCVCPUImpliedExtsRule ZFINX_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zfinx),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zicsr),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZHINX_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zhinx),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zhinxmin),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZHINXMIN_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zhinxmin),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zfinx),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZICNTR_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zicntr),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zicsr),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZIHPM_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zihpm),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zicsr),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZK_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zk),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zkn), CPU_CFG_OFFSET(ext_zkr),
        CPU_CFG_OFFSET(ext_zkt),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZKN_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zkn),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zbkb), CPU_CFG_OFFSET(ext_zbkc),
        CPU_CFG_OFFSET(ext_zbkx), CPU_CFG_OFFSET(ext_zkne),
        CPU_CFG_OFFSET(ext_zknd), CPU_CFG_OFFSET(ext_zknh),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZKS_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zks),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zbkb), CPU_CFG_OFFSET(ext_zbkc),
        CPU_CFG_OFFSET(ext_zbkx), CPU_CFG_OFFSET(ext_zksed),
        CPU_CFG_OFFSET(ext_zksh),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVBB_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvbb),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zvkb),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVE32F_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zve32f),
    .implied_misa_exts = RVF,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve32x),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVE32X_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zve32x),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zicsr),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVE64D_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zve64d),
    .implied_misa_exts = RVD,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve64f),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVE64F_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zve64f),
    .implied_misa_exts = RVF,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve32f), CPU_CFG_OFFSET(ext_zve64x),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVE64X_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zve64x),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve32x),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVFBFMIN_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvfbfmin),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve32f),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVFBFWMA_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvfbfwma),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zvfbfmin), CPU_CFG_OFFSET(ext_zfbfmin),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVFH_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvfh),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zvfhmin), CPU_CFG_OFFSET(ext_zfhmin),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVFHMIN_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvfhmin),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve32f),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVKN_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvkn),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zvkned), CPU_CFG_OFFSET(ext_zvknhb),
        CPU_CFG_OFFSET(ext_zvkb), CPU_CFG_OFFSET(ext_zvkt),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVKNC_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvknc),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zvkn), CPU_CFG_OFFSET(ext_zvbc),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVKNG_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvkng),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zvkn), CPU_CFG_OFFSET(ext_zvkg),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVKNHB_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvknhb),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve64x), CPU_CFG_OFFSET(ext_zvknha),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVKS_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvks),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zvksed), CPU_CFG_OFFSET(ext_zvksh),
        CPU_CFG_OFFSET(ext_zvkb), CPU_CFG_OFFSET(ext_zvkt),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVKSC_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvksc),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zvks), CPU_CFG_OFFSET(ext_zvbc),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVKSG_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvksg),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zvks), CPU_CFG_OFFSET(ext_zvkg),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule SHA_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_sha),
    .implied_misa_exts = RVH,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_smstateen),
        CPU_CFG_OFFSET(ext_ssstateen),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule SSCFG_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_ssccfg),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_smcsrind), CPU_CFG_OFFSET(ext_sscsrind),
        CPU_CFG_OFFSET(ext_smcdeleg),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule SUPM_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_supm),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_ssnpm), CPU_CFG_OFFSET(ext_smnpm),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule SSPM_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_sspm),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_smnpm),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule SMCTR_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_smctr),
    .implied_misa_exts = RVS,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_sscsrind),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule SSCTR_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_ssctr),
    .implied_misa_exts = RVS,
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_sscsrind),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule SSSTATEEN_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_ssstateen),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_smstateen),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule ZVFBFA_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_zvfbfa),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve32f), CPU_CFG_OFFSET(ext_zfbfmin),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule XSFVQMACCDOD_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_xsfvqmaccdod),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve32x),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

static RISCVCPUImpliedExtsRule XSFVQMACCQOQ_IMPLIED = {
    .ext = CPU_CFG_OFFSET(ext_xsfvqmaccqoq),
    .implied_multi_exts = {
        CPU_CFG_OFFSET(ext_zve32x),

        RISCV_IMPLIED_EXTS_RULE_END
    },
};

RISCVCPUImpliedExtsRule *riscv_misa_ext_implied_rules[] = {
    &RVA_IMPLIED, &RVD_IMPLIED, &RVF_IMPLIED,
    &RVM_IMPLIED, &RVV_IMPLIED, &RVG_IMPLIED,
    &RVB_IMPLIED, NULL
};

RISCVCPUImpliedExtsRule *riscv_multi_ext_implied_rules[] = {
    &ZCB_IMPLIED,
    &ZCD_IMPLIED,
    &ZCE_IMPLIED,
    &ZCF_IMPLIED,
    &ZCMP_IMPLIED,
    &ZCMT_IMPLIED,
    &ZDINX_IMPLIED,
    &ZFA_IMPLIED,
    &ZFBFMIN_IMPLIED,
    &ZFH_IMPLIED,
    &ZFHMIN_IMPLIED,
    &ZFINX_IMPLIED,
    &ZHINX_IMPLIED,
    &ZHINXMIN_IMPLIED,
    &ZICNTR_IMPLIED,
    &ZIHPM_IMPLIED,
    &ZK_IMPLIED,
    &ZKN_IMPLIED,
    &ZKS_IMPLIED,
    &ZVBB_IMPLIED,
    &ZVE32F_IMPLIED,
    &ZVE32X_IMPLIED,
    &ZVE64D_IMPLIED,
    &ZVE64F_IMPLIED,
    &ZVE64X_IMPLIED,
    &ZVFBFA_IMPLIED,
    &ZVFBFMIN_IMPLIED,
    &ZVFBFWMA_IMPLIED,
    &ZVFH_IMPLIED,
    &ZVFHMIN_IMPLIED,
    &ZVKN_IMPLIED,
    &ZVKNC_IMPLIED,
    &ZVKNG_IMPLIED,
    &ZVKNHB_IMPLIED,
    &ZVKS_IMPLIED,
    &ZVKSC_IMPLIED,
    &ZVKSG_IMPLIED,
    &SHA_IMPLIED,
    &SSCFG_IMPLIED,
    &SUPM_IMPLIED,
    &SSPM_IMPLIED,
    &SMCTR_IMPLIED,
    &SSCTR_IMPLIED,
    &SSSTATEEN_IMPLIED,
    &XSFVQMACCDOD_IMPLIED,
    &XSFVQMACCQOQ_IMPLIED,
    NULL
};

static const Property riscv_cpu_properties[] = {
    /*
     * The 'debug' flag enables support for the legacy Debug
     * 0.13 spec.  In case cpu->ext.ext_sdtrig is also enabled
     * the CPU will enable Debug 1.0 instead.
     */
    DEFINE_PROP_BOOL("debug", RISCVCPU, cfg.debug, true),
    DEFINE_PROP_BOOL("big-endian", RISCVCPU, cfg.big_endian, false),

    {.name = "pmu-mask", .info = &prop_pmu_mask},
    {.name = "pmu-num", .info = &prop_pmu_num}, /* Deprecated */

    {.name = "mmu", .info = &prop_mmu},
#ifndef CONFIG_USER_ONLY
    {.name = "pmp", .info = &prop_pmp},
    {.name = "num-pmp-regions", .info = &prop_num_pmp_regions},
    {.name = "pmp-granularity", .info = &prop_pmp_granularity},
#endif

    {.name = "priv_spec", .info = &prop_priv_spec},
    {.name = "vext_spec", .info = &prop_vext_spec},

    {.name = "vlen", .info = &prop_vlen},
    {.name = "elen", .info = &prop_elen},

    {.name = "cbom_blocksize", .info = &prop_cbom_blksize},
    {.name = "cbop_blocksize", .info = &prop_cbop_blksize},
    {.name = "cboz_blocksize", .info = &prop_cboz_blksize},

    {.name = "mvendorid", .info = &prop_mvendorid},
    {.name = "mimpid", .info = &prop_mimpid},
    {.name = "marchid", .info = &prop_marchid},

#ifndef CONFIG_USER_ONLY
    DEFINE_PROP_UINT64("resetvec", RISCVCPU, env.resetvec, DEFAULT_RSTVEC),
    DEFINE_PROP_UINT64("rnmi-interrupt-vector", RISCVCPU, env.rnmi_irqvec,
                       DEFAULT_RNMI_IRQVEC),
    DEFINE_PROP_UINT64("rnmi-exception-vector", RISCVCPU, env.rnmi_excpvec,
                       DEFAULT_RNMI_EXCPVEC),
    DEFINE_PROP_UINT32("num-triggers", RISCVCPU, env.num_triggers,
                       RV_DEFAULT_NUM_TRIGGERS),
#endif

    DEFINE_PROP_BOOL("short-isa-string", RISCVCPU, cfg.short_isa_string, false),

    DEFINE_PROP_BOOL("rvv_ta_all_1s", RISCVCPU, cfg.rvv_ta_all_1s, false),
    DEFINE_PROP_BOOL("rvv_ma_all_1s", RISCVCPU, cfg.rvv_ma_all_1s, false),
    DEFINE_PROP_BOOL("rvv_vl_half_avl", RISCVCPU, cfg.rvv_vl_half_avl, false),
    DEFINE_PROP_BOOL("rvv_vsetvl_x0_vill", RISCVCPU, cfg.rvv_vsetvl_x0_vill, false),

    /*
     * write_misa() is marked as experimental for now so mark
     * it with -x and default to 'false'.
     */
    DEFINE_PROP_BOOL("x-misa-w", RISCVCPU, cfg.misa_w, false),
};

static const gchar *riscv_gdb_arch_name(CPUState *cs)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;

    switch (riscv_cpu_mxl(env)) {
    case MXL_RV32:
        return "riscv:rv32";
    case MXL_RV64:
    case MXL_RV128:
        return "riscv:rv64";
    default:
        g_assert_not_reached();
    }
}

#ifndef CONFIG_USER_ONLY
static int64_t riscv_get_arch_id(CPUState *cs)
{
    RISCVCPU *cpu = RISCV_CPU(cs);

    return cpu->env.mhartid;
}

#include "hw/core/sysemu-cpu-ops.h"

static const struct SysemuCPUOps riscv_sysemu_ops = {
    .has_work = riscv_cpu_has_work,
    .write_elf64_note = riscv_cpu_write_elf64_note,
    .write_elf32_note = riscv_cpu_write_elf32_note,
    .get_dump_info = riscv_get_dump_info,
    .get_note_size = riscv_get_note_size,
    .legacy_vmsd = &vmstate_riscv_cpu,
#ifdef CONFIG_TCG
    .translate_for_debug = riscv_cpu_translate_for_debug,
    .monitor_get_register = riscv_monitor_get_register_legacy,
#endif
};
#endif

static void riscv_cpu_common_class_init(ObjectClass *c, const void *data)
{
    RISCVCPUClass *mcc = RISCV_CPU_CLASS(c);
    CPUClass *cc = CPU_CLASS(c);
    DeviceClass *dc = DEVICE_CLASS(c);
    ResettableClass *rc = RESETTABLE_CLASS(c);

    device_class_set_parent_realize(dc, riscv_cpu_realize,
                                    &mcc->parent_realize);
    device_class_set_parent_unrealize(dc, riscv_cpu_unrealize,
                                      &mcc->parent_unrealize);

    resettable_class_set_parent_phases(rc, NULL, riscv_cpu_reset_hold, NULL,
                                       &mcc->parent_phases);

    cc->class_by_name = riscv_cpu_class_by_name;
    cc->exception_name = riscv_excp_name;
    cc->dump_state = riscv_cpu_dump_state;
    cc->set_pc = riscv_cpu_set_pc;
    cc->get_pc = riscv_cpu_get_pc;
    cc->gdb_read_register = riscv_cpu_gdb_read_register;
    cc->gdb_write_register = riscv_cpu_gdb_write_register;
    cc->gdb_stop_before_watchpoint = true;
    cc->disas_set_info = riscv_cpu_disas_set_info;
#ifndef CONFIG_USER_ONLY
    cc->sysemu_ops = &riscv_sysemu_ops;
    cc->get_arch_id = riscv_get_arch_id;
#endif
    cc->gdb_arch_name = riscv_gdb_arch_name;
#ifdef CONFIG_TCG
    cc->tcg_ops = &riscv_tcg_ops;
#if !defined(CONFIG_USER_ONLY) || defined(CONFIG_LINUX)
    /* semihosting is not supported for bsd-user */
    cc->semi_ops = &riscv_semihosting_ops;
#endif
#endif /* CONFIG_TCG */

    device_class_set_props(dc, riscv_cpu_properties);
}

static bool profile_extends(RISCVCPUProfile *trial, RISCVCPUProfile *parent)
{
    RISCVCPUProfile *curr;
    if (!parent) {
        return true;
    }

    curr = trial;
    while (curr) {
        if (curr == parent) {
            return true;
        }
        curr = curr->u_parent;
    }

    curr = trial;
    while (curr) {
        if (curr == parent) {
            return true;
        }
        curr = curr->s_parent;
    }

    return false;
}

static void riscv_cpu_class_base_init(ObjectClass *c, const void *data)
{
    RISCVCPUClass *mcc = RISCV_CPU_CLASS(c);
    RISCVCPUClass *pcc = RISCV_CPU_CLASS(object_class_get_parent(c));

    if (pcc->def) {
        mcc->def = g_memdup2(pcc->def, sizeof(*pcc->def));
    } else {
        mcc->def = g_new0(RISCVCPUDef, 1);
    }

    if (data) {
        const RISCVCPUDef *def = data;
        mcc->def->bare |= def->bare;
        if (def->profile) {
            assert(profile_extends(def->profile, mcc->def->profile));
            mcc->def->profile = def->profile;
        }
        if (def->misa_mxl_max) {
            assert(def->misa_mxl_max <= MXL_RV128);
            mcc->def->misa_mxl_max = def->misa_mxl_max;

#ifndef CONFIG_USER_ONLY
            /*
             * Hack to simplify CPU class hierarchies that include both 32- and
             * 64-bit models: reduce SV39/48/57/64 to SV32 for 32-bit models.
             */
            if (mcc->def->misa_mxl_max == MXL_RV32 &&
                !valid_vm_1_10_32[mcc->def->cfg.max_satp_mode]) {
                mcc->def->cfg.max_satp_mode = VM_1_10_SV32;
            }

            if (def->num_triggers) {
                mcc->def->num_triggers = def->num_triggers;
            }
#endif
        }
        if (def->priv_spec != RISCV_PROFILE_ATTR_UNUSED) {
            assert(def->priv_spec <= PRIV_VERSION_LATEST);
            mcc->def->priv_spec = def->priv_spec;
        }
        if (def->vext_spec != RISCV_PROFILE_ATTR_UNUSED) {
            assert(def->vext_spec != 0);
            mcc->def->vext_spec = def->vext_spec;
        }
        mcc->def->misa_ext |= def->misa_ext;

        riscv_cpu_cfg_merge(&mcc->def->cfg, &def->cfg);

#if defined(CONFIG_TCG) && !defined(CONFIG_USER_ONLY)
        if (def->custom_csrs) {
            assert(!mcc->def->custom_csrs);
            mcc->def->custom_csrs = def->custom_csrs;
        }
#endif
    }

    if (!object_class_is_abstract(c)) {
        riscv_cpu_validate_misa_mxl(mcc);
    }
}

static void riscv_isa_string_ext(RISCVCPU *cpu, char **isa_str,
                                 int max_str_len)
{
    const RISCVIsaExtData *edata;
    char *old = *isa_str;
    char *new = *isa_str;

    for (edata = isa_edata_arr; edata && edata->name; edata++) {
        if (isa_ext_is_enabled(cpu, edata->ext_enable_offset)
            /*
             * We've been adding 'sdtrig' in riscv,isa for
             * Debug 0.13 for awhile.  Until we decide to
             * move away from it we'll keep doing it.
             */
            || (!g_strcmp0(edata->name, "sdtrig") && cpu->cfg.debug)) {
            new = g_strconcat(old, "_", edata->name, NULL);
            g_free(old);
            old = new;
        }
    }

    *isa_str = new;
}

char *riscv_isa_string(RISCVCPU *cpu)
{
    RISCVCPUClass *mcc = RISCV_CPU_GET_CLASS(cpu);
    int i;
    const size_t maxlen = sizeof("rv128") + sizeof(riscv_single_letter_exts);
    char *isa_str = g_new(char, maxlen);
    int xlen = riscv_cpu_max_xlen(mcc);
    char *p = isa_str + snprintf(isa_str, maxlen, "rv%d", xlen);

    for (i = 0; i < sizeof(riscv_single_letter_exts) - 1; i++) {
        if (cpu->env.misa_ext & RV(riscv_single_letter_exts[i])) {
            *p++ = qemu_tolower(riscv_single_letter_exts[i]);
        }
    }
    *p = '\0';
    if (!cpu->cfg.short_isa_string) {
        riscv_isa_string_ext(cpu, &isa_str, maxlen);
    }
    return isa_str;
}

#ifndef CONFIG_USER_ONLY
static char **riscv_isa_extensions_list(RISCVCPU *cpu, int *count)
{
    int maxlen = ARRAY_SIZE(riscv_single_letter_exts) + ARRAY_SIZE(isa_edata_arr);
    char **extensions = g_new(char *, maxlen);

    for (int i = 0; i < sizeof(riscv_single_letter_exts) - 1; i++) {
        if (cpu->env.misa_ext & RV(riscv_single_letter_exts[i])) {
            extensions[*count] = g_new(char, 2);
            snprintf(extensions[*count], 2, "%c",
                     qemu_tolower(riscv_single_letter_exts[i]));
            (*count)++;
        }
    }

    for (const RISCVIsaExtData *edata = isa_edata_arr; edata->name; edata++) {
        if (isa_ext_is_enabled(cpu, edata->ext_enable_offset)) {
            extensions[*count] = g_strdup(edata->name);
            (*count)++;
        }
    }

    return extensions;
}

void riscv_isa_write_fdt(RISCVCPU *cpu, void *fdt, char *nodename)
{
    RISCVCPUClass *mcc = RISCV_CPU_GET_CLASS(cpu);
    const size_t maxlen = sizeof("rv128i");
    g_autofree char *isa_base = g_new(char, maxlen);
    g_autofree char *riscv_isa;
    char **isa_extensions;
    int count = 0;
    int xlen = riscv_cpu_max_xlen(mcc);

    riscv_isa = riscv_isa_string(cpu);
    qemu_fdt_setprop_string(fdt, nodename, "riscv,isa", riscv_isa);

    snprintf(isa_base, maxlen, "rv%di", xlen & 0xFF);
    qemu_fdt_setprop_string(fdt, nodename, "riscv,isa-base", isa_base);

    isa_extensions = riscv_isa_extensions_list(cpu, &count);
    qemu_fdt_setprop_string_array(fdt, nodename, "riscv,isa-extensions",
                                  isa_extensions, count);

    for (int i = 0; i < count; i++) {
        g_free(isa_extensions[i]);
    }

    g_free(isa_extensions);
}
#endif

#define DEFINE_ABSTRACT_RISCV_CPU(type_name, parent_type_name, ...) \
    {                                                       \
        .name = (type_name),                                \
        .parent = (parent_type_name),                       \
        .abstract = true,                                   \
        .class_data = &(const RISCVCPUDef) {                \
             .priv_spec = RISCV_PROFILE_ATTR_UNUSED,        \
             .vext_spec = RISCV_PROFILE_ATTR_UNUSED,        \
             .cfg.max_satp_mode = -1,                       \
             __VA_ARGS__                                    \
        },                                                  \
    }

#define DEFINE_RISCV_CPU(type_name, parent_type_name, ...)  \
    {                                                       \
        .name = (type_name),                                \
        .parent = (parent_type_name),                       \
        .class_data = &(const RISCVCPUDef) {                \
             .priv_spec = RISCV_PROFILE_ATTR_UNUSED,        \
             .vext_spec = RISCV_PROFILE_ATTR_UNUSED,        \
             .cfg.max_satp_mode = -1,                       \
             __VA_ARGS__                                    \
        },                                                  \
    }

#define DEFINE_PROFILE_CPU(type_name, parent_type_name, profile_)    \
    DEFINE_RISCV_CPU(type_name, parent_type_name,             \
        .profile = &(profile_))

static void riscv_cpu_instance_finalize(Object *obj)
{
    RISCVCPU *cpu = RISCV_CPU(obj);

#ifndef CONFIG_USER_ONLY
    g_clear_pointer(&cpu->pmu_timer, timer_free);
    g_clear_pointer(&cpu->pmu_event_ctr_map, g_hash_table_destroy);
#endif
    g_clear_pointer(&cpu->user_options, g_hash_table_destroy);
    g_clear_pointer(&cpu->misa_ext_user_opts, g_hash_table_destroy);
    g_clear_pointer(&cpu->multi_ext_user_opts, g_hash_table_destroy);
}

static const TypeInfo riscv_cpu_type_infos[] = {
    {
        .name = TYPE_RISCV_CPU,
        .parent = TYPE_CPU,
        .instance_size = sizeof(RISCVCPU),
        .instance_align = __alignof(RISCVCPU),
        .instance_init = riscv_cpu_init,
        .instance_finalize = riscv_cpu_instance_finalize,
        .abstract = true,
        .class_size = sizeof(RISCVCPUClass),
        .class_init = riscv_cpu_common_class_init,
        .class_base_init = riscv_cpu_class_base_init,
    },

    DEFINE_ABSTRACT_RISCV_CPU(TYPE_RISCV_DYNAMIC_CPU, TYPE_RISCV_CPU,
        .cfg.mmu = true,
        .cfg.pmp = true,
        .priv_spec = PRIV_VERSION_LATEST,
    ),

    DEFINE_ABSTRACT_RISCV_CPU(TYPE_RISCV_VENDOR_CPU, TYPE_RISCV_CPU),
    DEFINE_ABSTRACT_RISCV_CPU(TYPE_RISCV_BARE_CPU, TYPE_RISCV_CPU,
        /*
         * Bare CPUs do not inherit the timer and performance
         * counters from the parent class (see riscv_cpu_init()
         * for info on why the parent enables them).
         *
         * Users have to explicitly enable these counters for
         * bare CPUs.
         */
        .bare = true,

        /* Set to QEMU's first supported priv version */
        .priv_spec = PRIV_VERSION_1_10_0,

        /*
         * Support all available satp_mode settings. By default
         * only MBARE will be available if the user doesn't enable
         * a mode manually (see riscv_cpu_satp_mode_finalize()).
         */
#ifdef TARGET_RISCV32
        .cfg.max_satp_mode = VM_1_10_SV32,
#else
        .cfg.max_satp_mode = VM_1_10_SV57,
#endif
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_MAX, TYPE_RISCV_DYNAMIC_CPU,
#if defined(TARGET_RISCV32)
        .misa_mxl_max = MXL_RV32,
        .cfg.max_satp_mode = VM_1_10_SV32,
#elif defined(TARGET_RISCV64)
        .misa_mxl_max = MXL_RV64,
        .cfg.max_satp_mode = VM_1_10_SV57,
#endif
    ),

    DEFINE_ABSTRACT_RISCV_CPU(TYPE_RISCV_CPU_SIFIVE_E, TYPE_RISCV_VENDOR_CPU,
        .misa_ext = RVI | RVM | RVA | RVC | RVU,
        .priv_spec = PRIV_VERSION_1_10_0,
        .cfg.max_satp_mode = VM_1_10_MBARE,
        .cfg.ext_zifencei = true,
        .cfg.ext_zicsr = true,
        .cfg.pmp = true,
        .cfg.pmp_regions = 8
    ),

    DEFINE_ABSTRACT_RISCV_CPU(TYPE_RISCV_CPU_SIFIVE_U, TYPE_RISCV_VENDOR_CPU,
        .misa_ext = RVI | RVM | RVA | RVF | RVD | RVC | RVS | RVU,
        .priv_spec = PRIV_VERSION_1_10_0,

        .cfg.max_satp_mode = VM_1_10_SV39,
        .cfg.ext_zifencei = true,
        .cfg.ext_zicsr = true,
        .cfg.mmu = true,
        .cfg.pmp = true,
        .cfg.pmp_regions = 8
    ),

#if defined(CONFIG_TCG) && !defined(CONFIG_USER_ONLY)
    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_TT_RCPU, TYPE_RISCV_VENDOR_CPU,
        .misa_mxl_max = MXL_RV32,
        .misa_ext = RVI | RVM | RVA | RVB | RVC | RVD | RVF | RVU,
        .priv_spec = PRIV_VERSION_1_13_0,

        .cfg.mmu = false,
        .cfg.ext_zbc = true,

        .cfg.ext_zba = true,
        .cfg.ext_zbb = true,
        .cfg.ext_zbs = true,
        .cfg.ext_zca = true,
        .cfg.ext_zcb = true,
        .cfg.ext_zifencei = true,
        .cfg.ext_zicsr = true,
        .cfg.ext_zicbom = true,
        .cfg.ext_zicntr = true,
        .cfg.ext_zihpm = true,
        .cfg.ext_zicond = true,
        .cfg.pmp = true,
        /*
         * marchid for the Atlantis RCPU. The RCPU is based off the Rondel CPU.
         * Future Rondel cores may have a different marchid
         */
        .cfg.marchid = 0x80000171,
        .custom_csrs = tt_csr_list,
    ),
#endif

#if defined(TARGET_RISCV32) || \
    (defined(TARGET_RISCV64) && !defined(CONFIG_USER_ONLY))
    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_BASE32, TYPE_RISCV_DYNAMIC_CPU,
        .cfg.max_satp_mode = VM_1_10_SV32,
        .misa_mxl_max = MXL_RV32,

        /*  Default extensions as of QEMU 11.1.  */
        .cfg.ext_zicbom = true,
        .cfg.ext_zicbop = true,
        .cfg.ext_zicboz = true,
        .cfg.ext_zicclsm = true,
        .cfg.ext_zicntr = true,
        .cfg.ext_zicsr = true,
        .cfg.ext_zifencei = true,
        .cfg.ext_zihintntl = true,
        .cfg.ext_zihintpause = true,
        .cfg.ext_zihpm = true,
        .cfg.ext_zawrs = true,
        .cfg.ext_zfa = true,
        .cfg.ext_zba = true,
        .cfg.ext_zbb = true,
        .cfg.ext_zbc = true,
        .cfg.ext_zbs = true,
        .cfg.ext_sstc = true,
        .cfg.ext_svadu = true,
        .cfg.ext_svvptc = true,
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_IBEX, TYPE_RISCV_VENDOR_CPU,
        .misa_mxl_max = MXL_RV32,
        .misa_ext = RVI | RVM | RVC | RVU,
        .priv_spec = PRIV_VERSION_1_12_0,
        .cfg.max_satp_mode = VM_1_10_MBARE,
        .cfg.ext_zifencei = true,
        .cfg.ext_zicsr = true,
        .cfg.pmp = true,
        .cfg.ext_smepmp = true,

        .cfg.ext_zba = true,
        .cfg.ext_zbb = true,
        .cfg.ext_zbc = true,
        .cfg.ext_zbs = true,
        .cfg.ext_xlrbr = true
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_SIFIVE_E31, TYPE_RISCV_CPU_SIFIVE_E,
        .misa_mxl_max = MXL_RV32
    ),
    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_SIFIVE_E34, TYPE_RISCV_CPU_SIFIVE_E,
        .misa_mxl_max = MXL_RV32,
        .misa_ext = RVF,  /* IMAFCU */
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_SIFIVE_U34, TYPE_RISCV_CPU_SIFIVE_U,
        .misa_mxl_max = MXL_RV32,
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_RV32I, TYPE_RISCV_BARE_CPU,
        .misa_mxl_max = MXL_RV32,
        .misa_ext = RVI
    ),
    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_RV32E, TYPE_RISCV_BARE_CPU,
        .misa_mxl_max = MXL_RV32,
        .misa_ext = RVE
    ),
#endif

#if (defined(TARGET_RISCV64) && !defined(CONFIG_USER_ONLY))
    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_MAX32, TYPE_RISCV_DYNAMIC_CPU,
        .cfg.max_satp_mode = VM_1_10_SV32,
        .misa_mxl_max = MXL_RV32,
    ),
#endif

#if defined(TARGET_RISCV64)
    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_BASE64, TYPE_RISCV_DYNAMIC_CPU,
        .cfg.max_satp_mode = VM_1_10_SV57,
        .misa_mxl_max = MXL_RV64,

        /*  Default extensions as of QEMU 11.1.  */
        .cfg.ext_zicbom = true,
        .cfg.ext_zicbop = true,
        .cfg.ext_zicboz = true,
        .cfg.ext_zicclsm = true,
        .cfg.ext_zicntr = true,
        .cfg.ext_zicsr = true,
        .cfg.ext_zifencei = true,
        .cfg.ext_zihintntl = true,
        .cfg.ext_zihintpause = true,
        .cfg.ext_zihpm = true,
        .cfg.ext_zawrs = true,
        .cfg.ext_zfa = true,
        .cfg.ext_zba = true,
        .cfg.ext_zbb = true,
        .cfg.ext_zbc = true,
        .cfg.ext_zbs = true,
        .cfg.ext_sstc = true,
        .cfg.ext_svadu = true,
        .cfg.ext_svvptc = true,
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_SIFIVE_E51, TYPE_RISCV_CPU_SIFIVE_E,
        .misa_mxl_max = MXL_RV64
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_SIFIVE_S7_AD, TYPE_RISCV_VENDOR_CPU,
        .misa_mxl_max = MXL_RV64,
        .misa_ext = RVI | RVM | RVA | RVC | RVS | RVU,
        .priv_spec = PRIV_VERSION_1_12_0,

        .cfg.mmu = true,
        .cfg.ext_zifencei = true,
        .cfg.ext_zicsr = true,
        .cfg.pmp = true,
        .cfg.pmp_regions = 8,
        .cfg.ext_zihintpause = true,
        .cfg.ext_zba = true,
        .cfg.ext_zbb = true,
        .cfg.ext_zkt = true,
        .cfg.ext_sscofpmf = true,
        .cfg.ext_svadu = false,
        .cfg.pmu_mask = MAKE_64BIT_MASK(3, 29),
        .cfg.max_satp_mode = VM_1_10_MBARE,

        .cfg.mvendorid = 0x489,
        .cfg.marchid = UINT64_C(0x8000000000000d07),
        .cfg.mimpid = UINT64_C(0x0a231123),
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_SIFIVE_U54, TYPE_RISCV_CPU_SIFIVE_U,
        .misa_mxl_max = MXL_RV64,
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_SHAKTI_C, TYPE_RISCV_CPU_SIFIVE_U,
        .misa_mxl_max = MXL_RV64,
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_THEAD_C906, TYPE_RISCV_VENDOR_CPU,
        .misa_mxl_max = MXL_RV64,
        .misa_ext = RVG | RVC | RVS | RVU,
        .priv_spec = PRIV_VERSION_1_11_0,

        .cfg.ext_zfa = true,
        .cfg.ext_zfh = true,
        .cfg.mmu = true,
        .cfg.ext_xtheadba = true,
        .cfg.ext_xtheadbb = true,
        .cfg.ext_xtheadbs = true,
        .cfg.ext_xtheadcmo = true,
        .cfg.ext_xtheadcondmov = true,
        .cfg.ext_xtheadfmemidx = true,
        .cfg.ext_xtheadmac = true,
        .cfg.ext_xtheadmemidx = true,
        .cfg.ext_xtheadmempair = true,
        .cfg.ext_xtheadsync = true,
        .cfg.pmp = true,

        .cfg.mvendorid = THEAD_VENDOR_ID,

        .cfg.max_satp_mode = VM_1_10_SV39,
#if defined(CONFIG_TCG) && !defined(CONFIG_USER_ONLY)
        .custom_csrs = th_csr_list,
#endif
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_THEAD_C908, TYPE_RISCV_VENDOR_CPU,
        .misa_mxl_max = MXL_RV64,
        .misa_ext = RVI | RVM | RVA | RVF | RVD | RVC | RVS | RVU,
        .priv_spec = PRIV_VERSION_1_12_0,

        /* ISA extensions */
        .cfg.ext_xtheadba = true,
        .cfg.ext_xtheadbb = true,
        .cfg.ext_xtheadbs = true,
        .cfg.ext_xtheadcmo = true,
        .cfg.ext_xtheadcondmov = true,
        .cfg.ext_xtheadfmv = true,
        .cfg.ext_xtheadfmemidx = true,
        .cfg.ext_xtheadmac = true,
        .cfg.ext_xtheadmemidx = true,
        .cfg.ext_xtheadmempair = true,
        .cfg.ext_xtheadsync = true,
        .cfg.ext_smepmp = true,
        .cfg.ext_sscofpmf = true,
        .cfg.ext_sstc = true,
        .cfg.ext_svpbmt = true,
        .cfg.ext_svinval = true,
        .cfg.ext_svnapot = true,
        .cfg.ext_zba = true,
        .cfg.ext_zbb = true,
        .cfg.ext_zbc = true,
        .cfg.ext_zbs = true,
        .cfg.ext_zkt = true,
        .cfg.ext_zbkc = true,
        .cfg.ext_zicclsm = true,
        .cfg.ext_zicsr = true,
        .cfg.ext_zifencei = true,
        .cfg.ext_zihintpause = true,
        .cfg.ext_zicbom = true,
        .cfg.ext_zicboz = true,

        .cfg.pmp = true,
        .cfg.mmu = true,
        .cfg.max_satp_mode = VM_1_10_SV48,

        .cfg.marchid = 0x8d143000,
        .cfg.mvendorid = THEAD_VENDOR_ID,
#if defined(CONFIG_TCG) && !defined(CONFIG_USER_ONLY)
        .custom_csrs = th_csr_list,
#endif
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_THEAD_C908V, TYPE_RISCV_CPU_THEAD_C908,
        .misa_ext = RVI | RVM | RVA | RVF | RVD | RVC | RVS | RVU | RVV,
        .vext_spec = VEXT_VERSION_1_00_0,
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_TT_ASCALON, TYPE_RISCV_VENDOR_CPU,
        .misa_mxl_max = MXL_RV64,
        .misa_ext = RVG | RVC | RVS | RVU | RVH | RVV,
        .priv_spec = PRIV_VERSION_1_13_0,
        .vext_spec = VEXT_VERSION_1_00_0,

        /* ISA extensions */
        .cfg.mmu = true,
        .cfg.vlenb = 256 >> 3,
        .cfg.elen = 64,
        .cfg.rvv_ma_all_1s = true,
        .cfg.rvv_ta_all_1s = true,
        .cfg.misa_w = true,
        .cfg.pmp = true,
        .cfg.cbom_blocksize = 64,
        .cfg.cbop_blocksize = 64,
        .cfg.cboz_blocksize = 64,
        .cfg.ext_zic64b = true,
        .cfg.ext_zicbom = true,
        .cfg.ext_zicbop = true,
        .cfg.ext_zicboz = true,
        .cfg.ext_zicclsm = true,
        .cfg.ext_zicntr = true,
        .cfg.ext_zicond = true,
        .cfg.ext_zicsr = true,
        .cfg.ext_zifencei = true,
        .cfg.ext_zihintntl = true,
        .cfg.ext_zihintpause = true,
        .cfg.ext_zihpm = true,
        .cfg.ext_zimop = true,
        .cfg.ext_zawrs = true,
        .cfg.ext_zfa = true,
        .cfg.ext_zfbfmin = true,
        .cfg.ext_zfh = true,
        .cfg.ext_zfhmin = true,
        .cfg.ext_zcb = true,
        .cfg.ext_zcmop = true,
        .cfg.ext_zba = true,
        .cfg.ext_zbb = true,
        .cfg.ext_zbs = true,
        .cfg.ext_zkr = true,
        .cfg.ext_zkt = true,
        .cfg.ext_zvbb = true,
        .cfg.ext_zvbc = true,
        .cfg.ext_zvfbfmin = true,
        .cfg.ext_zvfbfwma = true,
        .cfg.ext_zvfh = true,
        .cfg.ext_zvfhmin = true,
        .cfg.ext_zvkng = true,
        .cfg.ext_smaia = true,
        .cfg.ext_smstateen = true,
        .cfg.ext_ssaia = true,
        .cfg.ext_sscofpmf = true,
        .cfg.ext_sstc = true,
        .cfg.ext_svade = true,
        .cfg.ext_svinval = true,
        .cfg.ext_svnapot = true,
        .cfg.ext_svpbmt = true,

        .cfg.mvendorid = TENSTORRENT_VENDOR_ID,

        .cfg.max_satp_mode = VM_1_10_SV57,
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_VEYRON_V1, TYPE_RISCV_VENDOR_CPU,
        .misa_mxl_max = MXL_RV64,
        .misa_ext = RVG | RVC | RVS | RVU | RVH,
        .priv_spec = PRIV_VERSION_1_12_0,

        /* ISA extensions */
        .cfg.mmu = true,
        .cfg.ext_zicclsm = true,
        .cfg.ext_zifencei = true,
        .cfg.ext_zicsr = true,
        .cfg.pmp = true,
        .cfg.ext_zicbom = true,
        .cfg.cbom_blocksize = 64,
        .cfg.cboz_blocksize = 64,
        .cfg.ext_zicboz = true,
        .cfg.ext_smaia = true,
        .cfg.ext_ssaia = true,
        .cfg.ext_sscofpmf = true,
        .cfg.ext_sstc = true,
        .cfg.ext_svinval = true,
        .cfg.ext_svnapot = true,
        .cfg.ext_svpbmt = true,
        .cfg.ext_smstateen = true,
        .cfg.ext_zba = true,
        .cfg.ext_zbb = true,
        .cfg.ext_zbc = true,
        .cfg.ext_zbs = true,
        .cfg.ext_XVentanaCondOps = true,

        .cfg.mvendorid = VEYRON_V1_MVENDORID,
        .cfg.marchid = VEYRON_V1_MARCHID,
        .cfg.mimpid = VEYRON_V1_MIMPID,

        .cfg.max_satp_mode = VM_1_10_SV48,
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_XIANGSHAN_NANHU, TYPE_RISCV_VENDOR_CPU,
        .misa_mxl_max = MXL_RV64,
        .misa_ext = RVG | RVC | RVB | RVS | RVU,
        .priv_spec = PRIV_VERSION_1_12_0,

        /* ISA extensions */
        .cfg.ext_zbc = true,
        .cfg.ext_zbkb = true,
        .cfg.ext_zbkc = true,
        .cfg.ext_zbkx = true,
        .cfg.ext_zknd = true,
        .cfg.ext_zkne = true,
        .cfg.ext_zknh = true,
        .cfg.ext_zksed = true,
        .cfg.ext_zksh = true,
        .cfg.ext_svinval = true,

        .cfg.mmu = true,
        .cfg.pmp = true,

        .cfg.max_satp_mode = VM_1_10_SV39,
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_XIANGSHAN_KMH, TYPE_RISCV_VENDOR_CPU,
        .misa_mxl_max = MXL_RV64,
        .misa_ext = RVG | RVC | RVB | RVS | RVU | RVH | RVV,
        .priv_spec = PRIV_VERSION_1_13_0,
    /*
     * The RISC-V Instruction Set Manual: Volume I
     * Unprivileged Architecture
     */
    .cfg.ext_zicclsm = true,
    .cfg.ext_zicntr = true,
    .cfg.ext_zihpm = true,
    .cfg.ext_zihintntl = true,
    .cfg.ext_zihintpause = true,
    .cfg.ext_zimop = true,
    .cfg.ext_zcmop = true,
    .cfg.ext_zicond = true,
    .cfg.ext_zawrs = true,
    .cfg.ext_zacas = true,
    .cfg.ext_zfh = true,
    .cfg.ext_zfa = true,
    .cfg.ext_zcb = true,
    .cfg.ext_zbc = true,
    .cfg.ext_zvfh = true,
    .cfg.ext_zkn = true,
    .cfg.ext_zks = true,
    .cfg.ext_zkt = true,
    .cfg.ext_zvbb = true,
    .cfg.ext_zvkt = true,
    /*
     * The RISC-V Instruction Set Manual: Volume II
     * Privileged Architecture
     */
    .cfg.ext_smstateen = true,
    .cfg.ext_smcsrind = true,
    .cfg.ext_sscsrind = true,
    .cfg.ext_svnapot = true,
    .cfg.ext_svpbmt = true,
    .cfg.ext_svinval = true,
    .cfg.ext_sstc = true,
    .cfg.ext_sscofpmf = true,
    .cfg.ext_ssdbltrp = true,
    .cfg.ext_ssnpm = true,
    .cfg.ext_smnpm = true,
    .cfg.ext_smmpm = true,
    .cfg.ext_sspm = true,
    .cfg.ext_supm = true,
    /* The RISC-V Advanced Interrupt Architecture */
    .cfg.ext_smaia = true,
    .cfg.ext_ssaia = true,
    /* RVA23 Profiles */
    .cfg.ext_zicbom = true,
    .cfg.ext_zicbop = true,
    .cfg.ext_zicboz = true,
    .cfg.ext_svade = true,
        .cfg.mmu = true,
        .cfg.pmp = true,
        .cfg.max_satp_mode = VM_1_10_SV48,
    ),

    /* https://mips.com/products/hardware/p8700/ */
    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_MIPS_P8700, TYPE_RISCV_VENDOR_CPU,
        .misa_mxl_max = MXL_RV64,
        .misa_ext = RVI | RVM | RVA | RVF | RVD | RVC | RVS | RVU,
        .priv_spec = PRIV_VERSION_1_12_0,
        .cfg.max_satp_mode = VM_1_10_SV48,
        .cfg.ext_zicclsm = true,
        .cfg.ext_zifencei = true,
        .cfg.ext_zicsr = true,
        .cfg.mmu = true,
        .cfg.pmp = true,
        .cfg.ext_zba = true,
        .cfg.ext_zbb = true,
        .cfg.ext_xmipslsp = true,
        .cfg.ext_xmipscbop = true,
        .cfg.ext_xmipscmov = true,
        .cfg.marchid = 0x8000000000000201,
        .cfg.mvendorid = MIPS_VENDOR_ID,
#if defined(CONFIG_TCG) && !defined(CONFIG_USER_ONLY)
        .custom_csrs = mips_csr_list,
#endif
    ),

    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_RVSERVER_REF, TYPE_RISCV_BARE_CPU,
        .profile = &RVServerRef1_0,
        .misa_mxl_max = MXL_RV64,
        .cfg.max_satp_mode = VM_1_10_SV57,
        .cfg.pmu_mask = MAKE_64BIT_MASK(3, 6),
        .num_triggers = 11,
    ),

#if defined(CONFIG_TCG) && !defined(CONFIG_USER_ONLY)
    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_BASE128, TYPE_RISCV_DYNAMIC_CPU,
        .cfg.max_satp_mode = VM_1_10_SV57,
        .misa_mxl_max = MXL_RV128,
    ),
#endif /* CONFIG_TCG */
    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_RV64I, TYPE_RISCV_BARE_CPU,
        .misa_mxl_max = MXL_RV64,
        .misa_ext = RVI
    ),
    DEFINE_RISCV_CPU(TYPE_RISCV_CPU_RV64E, TYPE_RISCV_BARE_CPU,
        .misa_mxl_max = MXL_RV64,
        .misa_ext = RVE
    ),

    DEFINE_PROFILE_CPU(TYPE_RISCV_CPU_RVA22U64,  TYPE_RISCV_CPU_RV64I,  RVA22U64),
    DEFINE_PROFILE_CPU(TYPE_RISCV_CPU_RVA22S64,  TYPE_RISCV_CPU_RV64I,  RVA22S64),
    DEFINE_PROFILE_CPU(TYPE_RISCV_CPU_RVA23U64,  TYPE_RISCV_CPU_RV64I,  RVA23U64),
    DEFINE_PROFILE_CPU(TYPE_RISCV_CPU_RVA23S64,  TYPE_RISCV_CPU_RV64I,  RVA23S64),
#endif /* TARGET_RISCV64 */
};

DEFINE_TYPES(riscv_cpu_type_infos)

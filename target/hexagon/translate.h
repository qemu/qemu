/*
 *  Copyright(c) 2019-2024 Qualcomm Innovation Center, Inc. All Rights Reserved.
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

#ifndef HEXAGON_TRANSLATE_H
#define HEXAGON_TRANSLATE_H

#include "qemu/bitmap.h"
#include "qemu/log.h"
#include "cpu.h"
#include "exec/translator.h"
#include "tcg/tcg-op.h"
#include "insn.h"
#include "internal.h"

typedef struct DisasContext {
    DisasContextBase base;
    Packet pkt;
    Insn *insn;
    const HexagonCPUDef *hex_def;
    uint32_t next_PC;
    uint32_t mem_idx;
    int reg_log[REG_WRITES_MAX];
    int reg_log_idx;
    DECLARE_BITMAP(regs_written, TOTAL_PER_THREAD_REGS);
    DECLARE_BITMAP(predicated_regs, TOTAL_PER_THREAD_REGS);
    bool pkt_ends_tb;
    DECLARE_BITMAP(gpr_multi_write, TOTAL_PER_THREAD_REGS);
    DECLARE_BITMAP(gpr_uncond, TOTAL_PER_THREAD_REGS);
    bool implicit_usr_write;
#ifndef CONFIG_USER_ONLY
    uint32_t cpu_mode;
    bool ss_active;
    int greg_log[GREG_WRITES_MAX];
    int greg_log_idx;
    DECLARE_BITMAP(gregs_written, NUM_GREGS);
    DECLARE_BITMAP(gregs_multi_write, NUM_GREGS);
    int sreg_log[SREG_WRITES_MAX];
    int sreg_log_idx;
    DECLARE_BITMAP(sregs_written, NUM_SREGS);
    DECLARE_BITMAP(sregs_multi_write, NUM_SREGS);
    TCGv_i32 t_sreg_new_value[HEX_SREG_GLB_START];
    TCGv_i32 greg_new_value[NUM_GREGS];
#endif
    int preg_log[PRED_WRITES_MAX];
    int preg_log_idx;
    DECLARE_BITMAP(pregs_written, NUM_PREGS);
    uint8_t store_width[STORES_MAX];
    bool s1_store_processed;
    int future_vregs_idx;
    int future_vregs_num[VECTOR_TEMPS_MAX];
    int tmp_vregs_idx;
    int tmp_vregs_num[VECTOR_TEMPS_MAX];
    int vreg_log[NUM_VREGS];
    int vreg_log_idx;
    DECLARE_BITMAP(vregs_written, NUM_VREGS);
    DECLARE_BITMAP(insn_vregs_written, NUM_VREGS);
    DECLARE_BITMAP(vregs_updated_tmp, NUM_VREGS);
    DECLARE_BITMAP(vregs_updated, NUM_VREGS);
    DECLARE_BITMAP(vregs_select, NUM_VREGS);
    DECLARE_BITMAP(predicated_future_vregs, NUM_VREGS);
    DECLARE_BITMAP(predicated_tmp_vregs, NUM_VREGS);
    DECLARE_BITMAP(vregs_multi_write, NUM_VREGS);
    DECLARE_BITMAP(vregs_uncond, NUM_VREGS);
    DECLARE_BITMAP(insn_vregs_read, NUM_VREGS);
    int qreg_log[NUM_QREGS];
    int qreg_log_idx;
    DECLARE_BITMAP(qregs_written, NUM_QREGS);
    DECLARE_BITMAP(qregs_multi_write, NUM_QREGS);
    DECLARE_BITMAP(qregs_uncond, NUM_QREGS);
    DECLARE_BITMAP(insn_qregs_written, NUM_QREGS);
    DECLARE_BITMAP(insn_qregs_read, NUM_QREGS);
    bool pre_commit;
    bool need_commit;
    TCGCond branch_cond;
    target_ulong branch_dest;
    bool is_tight_loop;
    bool hlx_check_emitted;
    bool short_circuit;
    bool ieee_fp_extension;
    bool read_after_write;
    bool has_hvx_overlap;
    TCGv new_value[TOTAL_PER_THREAD_REGS];
    TCGv new_pred_value[NUM_PREGS];
    TCGv branch_taken;
    TCGv dczero_addr;
    bool hvx_coproc_enabled;
    bool hvx_check_emitted;
    bool hlx_coproc_enabled;
    TCGv_ptr hlx_base;
    bool     hlx_base_loaded;
    int lreg_log[NUM_LREGS];
    int lreg_log_idx;
    int lreg_tmp_log[NUM_LREGS];
    int lreg_tmp_log_idx;
    DECLARE_BITMAP(lregs_updated, NUM_LREGS);
    DECLARE_BITMAP(lregs_multi_write, NUM_LREGS);
    DECLARE_BITMAP(lregs_updated_tmp, NUM_LREGS);
    bool hmx_coproc_enabled;
    bool hmx_check_emitted;
#ifndef CONFIG_USER_ONLY
    bool pmu_enabled;
    /*
     * PMU events from packets already translated in this TB but not yet
     * added to the vCPU's tallies; see gen_pmu_flush().
     */
    PMUTallies pmu_pend;
#endif
} DisasContext;

bool is_gather_store_insn(DisasContext *ctx);

static inline TCGv_ptr ctx_get_hlx_base(DisasContext *ctx)
{
    if (!ctx->hlx_base_loaded) {
        ctx->hlx_base = tcg_temp_new_ptr();
        tcg_gen_ld_ptr(ctx->hlx_base, tcg_env,
                       offsetof(CPUHexagonState, hlx_ctx));
        ctx->hlx_base_loaded = true;
    }
    return ctx->hlx_base;
}

static inline void ctx_log_lreg_write(DisasContext *ctx, int rnum)
{
    if (test_bit(rnum, ctx->lregs_updated)) {
        set_bit(rnum, ctx->lregs_multi_write);
    } else {
        ctx->lreg_log[ctx->lreg_log_idx] = rnum;
        ctx->lreg_log_idx++;
        set_bit(rnum, ctx->lregs_updated);
    }
}

static inline void ctx_log_lreg_write_pair(DisasContext *ctx, int rnum)
{
    ctx_log_lreg_write(ctx, rnum ^ 0);
    ctx_log_lreg_write(ctx, rnum ^ 1);
}

static inline void ctx_log_lreg_tmp_write(DisasContext *ctx, int rnum)
{
    if (!test_bit(rnum, ctx->lregs_updated_tmp)) {
        ctx->lreg_tmp_log[ctx->lreg_tmp_log_idx] = rnum;
        ctx->lreg_tmp_log_idx++;
        set_bit(rnum, ctx->lregs_updated_tmp);
    }
}

#ifndef CONFIG_USER_ONLY
static inline void ctx_log_greg_write(DisasContext *ctx, int rnum)
{
    if (rnum > HEX_GREG_G3) {
        return;
    }
    if (!test_bit(rnum, ctx->gregs_written)) {
        set_bit(rnum, ctx->gregs_written);
        ctx->greg_log[ctx->greg_log_idx] = rnum;
        ctx->greg_log_idx++;
    } else {
        set_bit(rnum, ctx->gregs_multi_write);
    }
}

static inline void ctx_log_greg_write_pair(DisasContext *ctx, int rnum)
{
    assert(!(rnum % 2));
    ctx_log_greg_write(ctx, rnum);
    ctx_log_greg_write(ctx, rnum + 1);
}

static inline void ctx_log_sreg_write(DisasContext *ctx, int rnum)
{
    if (!test_bit(rnum, ctx->sregs_written)) {
        set_bit(rnum, ctx->sregs_written);
        ctx->sreg_log[ctx->sreg_log_idx] = rnum;
        ctx->sreg_log_idx++;
    } else {
        set_bit(rnum, ctx->sregs_multi_write);
    }
}

static inline void ctx_log_sreg_write_pair(DisasContext *ctx, int rnum)
{
    ctx_log_sreg_write(ctx, rnum);
    ctx_log_sreg_write(ctx, rnum + 1);
}
#endif

static inline void ctx_log_pred_write(DisasContext *ctx, int pnum)
{
    if (!test_bit(pnum, ctx->pregs_written)) {
        ctx->preg_log[ctx->preg_log_idx] = pnum;
        ctx->preg_log_idx++;
        set_bit(pnum, ctx->pregs_written);
    }
}

static inline void ctx_log_pred_read(DisasContext *ctx, int pnum)
{
    if (test_bit(pnum, ctx->pregs_written)) {
        ctx->read_after_write = true;
    }
}

static inline void ctx_log_pred_read_new(DisasContext *ctx, int pnum)
{
    g_assert(test_bit(pnum, ctx->pregs_written));
}

static inline void ctx_log_reg_write(DisasContext *ctx, int rnum,
                                     bool is_predicated)
{
    if (rnum == HEX_REG_P3_0_ALIASED) {
        for (int i = 0; i < NUM_PREGS; i++) {
            ctx_log_pred_write(ctx, i);
        }
    } else {
        if (!test_bit(rnum, ctx->regs_written)) {
            ctx->reg_log[ctx->reg_log_idx] = rnum;
            ctx->reg_log_idx++;
            set_bit(rnum, ctx->regs_written);
        } else {
            set_bit(rnum, ctx->gpr_multi_write);
        }
        if (is_predicated) {
            set_bit(rnum, ctx->predicated_regs);
        } else {
            set_bit(rnum, ctx->gpr_uncond);
        }
    }
}

static inline void ctx_log_reg_write_pair(DisasContext *ctx, int rnum,
                                          bool is_predicated)
{
    ctx_log_reg_write(ctx, rnum, is_predicated);
    ctx_log_reg_write(ctx, rnum + 1, is_predicated);
}

static inline void ctx_log_reg_read(DisasContext *ctx, int rnum)
{
    if (rnum == HEX_REG_P3_0_ALIASED) {
        for (int i = 0; i < NUM_PREGS; i++) {
            ctx_log_pred_read(ctx, i);
        }
    } else if (test_bit(rnum, ctx->regs_written)) {
        ctx->read_after_write = true;
    }
}

static inline void ctx_log_reg_read_new(DisasContext *ctx, int rnum)
{
    g_assert(test_bit(rnum, ctx->regs_written));
}

static inline void ctx_log_reg_read_pair(DisasContext *ctx, int rnum)
{
    ctx_log_reg_read(ctx, rnum);
    ctx_log_reg_read(ctx, rnum + 1);
}

intptr_t ctx_future_vreg_off(DisasContext *ctx, int regnum,
                             int num, bool alloc_ok, TCGv_ptr *base);
intptr_t ctx_tmp_vreg_off(DisasContext *ctx, int regnum,
                          int num, bool alloc_ok, TCGv_ptr *base);

static inline void ctx_start_hvx_insn(DisasContext *ctx)
{
    bitmap_zero(ctx->insn_vregs_written, NUM_VREGS);
    bitmap_zero(ctx->insn_vregs_read, NUM_VREGS);
    bitmap_zero(ctx->insn_qregs_written, NUM_QREGS);
    bitmap_zero(ctx->insn_qregs_read, NUM_QREGS);
}

static inline void ctx_log_vreg_write(DisasContext *ctx,
                                      int rnum, VRegWriteType type,
                                      bool is_predicated, bool has_helper)
{
    if (has_helper) {
        set_bit(rnum, ctx->insn_vregs_written);
        if (test_bit(rnum, ctx->insn_vregs_read)) {
            ctx->has_hvx_overlap = true;
        }
    }

    if (type != EXT_TMP) {
        if (!test_bit(rnum, ctx->vregs_written)) {
            set_bit(rnum, ctx->vregs_written);
        } else {
            set_bit(rnum, ctx->vregs_multi_write);
        }
        if (!test_bit(rnum, ctx->vregs_updated)) {
            ctx->vreg_log[ctx->vreg_log_idx] = rnum;
            ctx->vreg_log_idx++;
            set_bit(rnum, ctx->vregs_updated);
        }

        set_bit(rnum, ctx->vregs_updated);
        if (is_predicated) {
            set_bit(rnum, ctx->predicated_future_vregs);
        } else {
            set_bit(rnum, ctx->vregs_uncond);
        }
    }
    if (type == EXT_NEW) {
        set_bit(rnum, ctx->vregs_select);
    }
    if (type == EXT_TMP) {
        set_bit(rnum, ctx->vregs_updated_tmp);
        if (is_predicated) {
            set_bit(rnum, ctx->predicated_tmp_vregs);
        }
    }
}

static inline void ctx_log_vreg_write_pair(DisasContext *ctx,
                                           int rnum, VRegWriteType type,
                                           bool is_predicated, bool has_helper)
{
    ctx_log_vreg_write(ctx, rnum ^ 0, type, is_predicated, has_helper);
    ctx_log_vreg_write(ctx, rnum ^ 1, type, is_predicated, has_helper);
}

static inline void ctx_log_vreg_read(DisasContext *ctx, int rnum,
                                     bool has_helper)
{
    if (has_helper) {
        set_bit(rnum, ctx->insn_vregs_read);
        if (test_bit(rnum, ctx->insn_vregs_written)) {
            ctx->has_hvx_overlap = true;
        }
    }
    if (test_bit(rnum, ctx->vregs_written)) {
        ctx->read_after_write = true;
    }
}

static inline void ctx_log_vreg_read_new(DisasContext *ctx, int rnum,
                                         bool has_helper)
{
    g_assert(is_gather_store_insn(ctx) ||
             test_bit(rnum, ctx->vregs_updated) ||
             test_bit(rnum, ctx->vregs_select) ||
             test_bit(rnum, ctx->vregs_updated_tmp));
    if (has_helper) {
        set_bit(rnum, ctx->insn_vregs_read);
        if (test_bit(rnum, ctx->insn_vregs_written)) {
            ctx->has_hvx_overlap = true;
        }
    }
    if (is_gather_store_insn(ctx)) {
        ctx->read_after_write = true;
    }
}

static inline void ctx_log_vreg_read_pair(DisasContext *ctx, int rnum,
                                          bool has_helper)
{
    ctx_log_vreg_read(ctx, rnum ^ 0, has_helper);
    ctx_log_vreg_read(ctx, rnum ^ 1, has_helper);
}

static inline void ctx_log_qreg_write(DisasContext *ctx,
                                       int rnum, bool predicated,
                                       bool has_helper)
{
    if (has_helper) {
        set_bit(rnum, ctx->insn_qregs_written);
        if (test_bit(rnum, ctx->insn_qregs_read)) {
            ctx->has_hvx_overlap = true;
        }
    }
    if (!test_bit(rnum, ctx->qregs_written)) {
        set_bit(rnum, ctx->qregs_written);
    } else {
        set_bit(rnum, ctx->qregs_multi_write);
    }
    if (!predicated) {
        set_bit(rnum, ctx->qregs_uncond);
    }
    ctx->qreg_log[ctx->qreg_log_idx] = rnum;
    ctx->qreg_log_idx++;
}

static inline void ctx_log_qreg_read(DisasContext *ctx,
                                     int qnum, bool has_helper)
{
    if (has_helper) {
        set_bit(qnum, ctx->insn_qregs_read);
        if (test_bit(qnum, ctx->insn_qregs_written)) {
            ctx->has_hvx_overlap = true;
        }
    }
    if (test_bit(qnum, ctx->qregs_written)) {
        ctx->read_after_write = true;
    }
}

extern TCGv hex_gpr[TOTAL_PER_THREAD_REGS];
extern TCGv hex_pred[NUM_PREGS];
extern TCGv hex_slot_cancelled;
extern TCGv hex_new_value_usr;
extern TCGv hex_store_addr[STORES_MAX];
extern TCGv_i32 hex_store_width[STORES_MAX];
extern TCGv hex_store_val32[STORES_MAX];
extern TCGv_i64 hex_store_val64[STORES_MAX];
extern TCGv hex_llsc_addr;
extern TCGv hex_llsc_val;
extern TCGv_i64 hex_llsc_val_i64;
extern TCGv hex_vstore_addr[VSTORES_MAX];
extern TCGv hex_vstore_size[VSTORES_MAX];
extern TCGv hex_vstore_pending[VSTORES_MAX];
extern TCGv_i32 hex_cfi_active;
extern TCGv_i32 hex_cfi_active_log;
extern TCGv_i32 hex_cfi_updated;
void gen_precise_exception(int cause, uint32_t pc);
#ifdef CONFIG_USER_ONLY
#define hex_hvx_ptr tcg_env
#define HEX_HVX_OFFSET(member) offsetof(CPUHexagonState, hvx_ctx.member)
#else
extern TCGv_ptr hex_hvx_ptr;
#define HEX_HVX_OFFSET(member) offsetof(HexagonHVXContext, member)
#endif
#ifndef CONFIG_USER_ONLY
extern TCGv_i32 hex_greg[NUM_GREGS];
extern TCGv_i32 hex_t_sreg[NUM_SREGS];
#endif


void hex_gen_exception_end_tb(DisasContext *ctx, int cause);
#ifndef CONFIG_USER_ONLY
void gen_pmu_flush(DisasContext *ctx);
#endif

void process_store(DisasContext *ctx, int slot_num);

FIELD(PROBE_PKT_SCALAR_STORE_S0, MMU_IDX,       0, 2)
FIELD(PROBE_PKT_SCALAR_STORE_S0, IS_PREDICATED, 2, 1)

FIELD(PROBE_PKT_SCALAR_HVX_STORES, HAS_ST0,        0, 1)
FIELD(PROBE_PKT_SCALAR_HVX_STORES, HAS_ST1,        1, 1)
FIELD(PROBE_PKT_SCALAR_HVX_STORES, HAS_HVX_STORES, 2, 1)
FIELD(PROBE_PKT_SCALAR_HVX_STORES, S0_IS_PRED,     3, 1)
FIELD(PROBE_PKT_SCALAR_HVX_STORES, S1_IS_PRED,     4, 1)
FIELD(PROBE_PKT_SCALAR_HVX_STORES, MMU_IDX,        5, 2)

void gen_framecheck(DisasContext *ctx, TCGv_i32 addr, TCGv_i32 ea);

#endif

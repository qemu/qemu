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

#define QEMU_GENERATE
#include "qemu/osdep.h"
#include "cpu.h"
#include "hw/hexagon/hexagon_hlx.h"
#include "tcg/tcg-op.h"
#include "tcg/tcg-op-gvec.h"
#include "exec/helper-gen.h"
#include "exec/helper-proto.h"
#include "exec/translation-block.h"
#include "accel/tcg/cpu-ldst.h"
#include "exec/log.h"
#include "internal.h"
#include "attribs.h"
#include "insn.h"
#include "decode.h"
#include "translate.h"
#include "genptr.h"
#include "printinsn.h"
#include "exec/target_page.h"
#include "hlx/hlx.h"
#include "trace.h"

#define HELPER_H "helper.h"
#include "exec/helper-info.c.inc"
#undef  HELPER_H

/* Forward declarations referenced in analyze_funcs_generated.c.inc */
static void mark_implicit_reads(DisasContext *ctx);
static void mark_implicit_writes(DisasContext *ctx);

#include "analyze_funcs_generated.c.inc"

typedef void (*AnalyzeInsn)(DisasContext *ctx);
static const AnalyzeInsn opcode_analyze[XX_LAST_OPCODE] = {
#define OPCODE(X)    [X] = analyze_##X
#include "opcodes_def_generated.h.inc"
#undef OPCODE
};

TCGv hex_gpr[TOTAL_PER_THREAD_REGS];
TCGv hex_pred[NUM_PREGS];
TCGv hex_slot_cancelled;
TCGv hex_new_value_usr;
TCGv hex_store_addr[STORES_MAX];
TCGv_i32 hex_store_width[STORES_MAX];
TCGv hex_store_val32[STORES_MAX];
TCGv_i64 hex_store_val64[STORES_MAX];
TCGv hex_llsc_addr;
TCGv hex_llsc_val;
TCGv_i64 hex_llsc_val_i64;
#ifndef CONFIG_USER_ONLY
TCGv hex_imprecise_exception;
#endif
TCGv hex_vstore_addr[VSTORES_MAX];
TCGv hex_vstore_size[VSTORES_MAX];
TCGv hex_vstore_pending[VSTORES_MAX];
TCGv_i32 hex_cfi_active;
TCGv_i32 hex_cfi_active_log;
TCGv_i32 hex_cfi_updated;
#ifndef CONFIG_USER_ONLY
TCGv_ptr hex_hvx_ptr;
#endif

#ifndef CONFIG_USER_ONLY
TCGv_i32 hex_greg[NUM_GREGS];
TCGv_i32 hex_t_sreg[NUM_SREGS];
/*
 * Per-vCPU PMU tallies, mapped onto the tally[] array of CPUHexagonState's
 * embedded PMUTallies (see cpu.h).  Packet commit only accumulates
 * translation-time constants in DisasContext.pmu_pend; gen_pmu_flush() adds
 * them to these at the points where the tallies can be observed.  See
 * update_pmu_counters().
 */
static TCGv_i32 hex_pmu_tally[NUM_PMU_TALLIES];
#endif
static TCGv_i32 hex_cause_code;

static const char * const hexagon_prednames[] = {
  "p0", "p1", "p2", "p3"
};

intptr_t ctx_future_vreg_off(DisasContext *ctx, int regnum,
                          int num, bool alloc_ok, TCGv_ptr *base)
{
    intptr_t offset;

    if (!ctx->need_commit) {
        /* Short circuit: the write goes straight to the register file. */
        *base = hex_hvx_ptr;
        return HEX_HVX_OFFSET(VRegs[regnum]);
    }

    *base = tcg_env;

    /* See if it is already allocated */
    for (int i = 0; i < ctx->future_vregs_idx; i++) {
        if (ctx->future_vregs_num[i] == regnum) {
            return offsetof(CPUHexagonState, future_VRegs[i]);
        }
    }

    g_assert(alloc_ok);
    offset = offsetof(CPUHexagonState, future_VRegs[ctx->future_vregs_idx]);
    for (int i = 0; i < num; i++) {
        ctx->future_vregs_num[ctx->future_vregs_idx + i] = regnum++;
    }
    ctx->future_vregs_idx += num;
    g_assert(ctx->future_vregs_idx <= VECTOR_TEMPS_MAX);
    return offset;
}

intptr_t ctx_tmp_vreg_off(DisasContext *ctx, int regnum,
                          int num, bool alloc_ok, TCGv_ptr *base)
{
    intptr_t offset;

    *base = tcg_env;

    /* See if it is already allocated */
    for (int i = 0; i < ctx->tmp_vregs_idx; i++) {
        if (ctx->tmp_vregs_num[i] == regnum) {
            return offsetof(CPUHexagonState, tmp_VRegs[i]);
        }
    }

    g_assert(alloc_ok);
    offset = offsetof(CPUHexagonState, tmp_VRegs[ctx->tmp_vregs_idx]);
    for (int i = 0; i < num; i++) {
        ctx->tmp_vregs_num[ctx->tmp_vregs_idx + i] = regnum++;
    }
    ctx->tmp_vregs_idx += num;
    g_assert(ctx->tmp_vregs_idx <= VECTOR_TEMPS_MAX);
    return offset;
}

void gen_precise_exception(int cause, uint32_t PC)
{
    tcg_gen_movi_i32(hex_cause_code, cause);
    gen_helper_raise_exception(tcg_env, tcg_constant_i32(HEX_EVENT_PRECISE),
                               tcg_constant_i32(PC));
}

static bool use_goto_tb(DisasContext *ctx, target_ulong dest)
{
    return translator_use_goto_tb(&ctx->base, dest);
}

static void gen_goto_tb(DisasContext *ctx, unsigned tb_slot_idx,
                        target_ulong dest, bool move_to_pc)
{
    if (use_goto_tb(ctx, dest)) {
        tcg_gen_goto_tb(tb_slot_idx);
        if (move_to_pc) {
            tcg_gen_movi_tl(hex_gpr[HEX_REG_PC], dest);
        }
        tcg_gen_exit_tb(ctx->base.tb, tb_slot_idx);
    } else {
        if (move_to_pc) {
            tcg_gen_movi_tl(hex_gpr[HEX_REG_PC], dest);
        }
        tcg_gen_lookup_and_goto_ptr();
    }
}

#ifndef CONFIG_USER_ONLY
/*
 * Raise the single-step debug event once the packet has retired.  PC
 * already holds the address of the next packet, which becomes ELR.
 */
static void gen_singlestep_exception(DisasContext *ctx)
{
    tcg_gen_movi_i32(hex_cause_code, HEX_CAUSE_DEBUG_SINGLESTEP);
    gen_helper_raise_exception(tcg_env,
                               tcg_constant_i32(HEX_EVENT_DEBUG),
                               hex_gpr[HEX_REG_PC]);
    ctx->base.is_jmp = DISAS_NORETURN;
}

static void gen_end_tb_singlestep(DisasContext *ctx)
{
    TCGv pc = hex_gpr[HEX_REG_PC];

    if (ctx->branch_cond == TCG_COND_ALWAYS) {
        tcg_gen_movi_tl(pc, ctx->branch_dest);
    } else if (ctx->branch_cond != TCG_COND_NEVER) {
        tcg_gen_movcond_tl(ctx->branch_cond, pc, ctx->branch_taken,
                           tcg_constant_tl(1), tcg_constant_tl(ctx->next_PC),
                           tcg_constant_tl(ctx->branch_dest));
    } else if (!ctx->pkt.pkt_has_cof) {
        tcg_gen_movi_tl(pc, ctx->next_PC);
    }
    gen_singlestep_exception(ctx);
}
#endif

static void gen_end_tb(DisasContext *ctx)
{
#ifndef CONFIG_USER_ONLY
    gen_pmu_flush(ctx);
    if (ctx->ss_active) {
        gen_end_tb_singlestep(ctx);
        return;
    }
#endif

    if (ctx->branch_cond != TCG_COND_NEVER) {
        if (ctx->branch_cond != TCG_COND_ALWAYS) {
            TCGLabel *skip = gen_new_label();
            tcg_gen_brcondi_tl(ctx->branch_cond, ctx->branch_taken, 1, skip);
            gen_goto_tb(ctx, 0, ctx->branch_dest, true);
            gen_set_label(skip);
            gen_goto_tb(ctx, 1, ctx->next_PC, false);
        } else {
            gen_goto_tb(ctx, 0, ctx->branch_dest, true);
        }
    } else if (ctx->is_tight_loop &&
               ctx->pkt.insn[ctx->pkt.num_insns - 1].opcode == J2_endloop0) {
        /*
         * When we're in a tight loop, we defer the endloop0 processing
         * to take advantage of direct block chaining
         */
        TCGLabel *skip = gen_new_label();
        tcg_gen_brcondi_tl(TCG_COND_LEU, hex_gpr[HEX_REG_LC0], 1, skip);
        tcg_gen_subi_tl(hex_gpr[HEX_REG_LC0], hex_gpr[HEX_REG_LC0], 1);
        gen_goto_tb(ctx, 0, ctx->base.tb->pc, true);
        gen_set_label(skip);
        gen_goto_tb(ctx, 1, ctx->next_PC, false);
    } else if (!ctx->pkt.pkt_has_cof) {
        /*
         * Packet with no deferred COF that still ends the TB. PC is
         * not updated during commit, so set it explicitly to next_PC.
         */
         gen_goto_tb(ctx, 0, ctx->next_PC, true);
    } else {
        tcg_gen_lookup_and_goto_ptr();
    }

    ctx->base.is_jmp = DISAS_NORETURN;
}

void hex_gen_exception_end_tb(DisasContext *ctx, int cause)
{
#ifndef CONFIG_USER_ONLY
    gen_pmu_flush(ctx);
#endif
    gen_precise_exception(cause, ctx->pkt.pc);
    ctx->base.is_jmp = DISAS_NORETURN;
}

/*
 * Generate exception for decode failures. Unlike gen_exception_end_tb,
 * this is used when decode fails before ctx->next_PC is initialized.
 */
static void gen_exception_decode_fail(DisasContext *ctx, int nwords, int cause)
{
    target_ulong next_pc = ctx->base.pc_next + nwords * sizeof(uint32_t);
#ifdef CONFIG_USER_ONLY
    target_ulong fail_pc = next_pc;
#else
    /*
     * A guest handler skips the packet by advancing ELR, so it must be the
     * address of the faulting packet and not the one after it.
     */
    target_ulong fail_pc = ctx->base.pc_next;
#endif

#ifndef CONFIG_USER_ONLY
    gen_pmu_flush(ctx);
#endif
    tcg_gen_movi_tl(hex_gpr[HEX_REG_PC], fail_pc);
    gen_precise_exception(cause, fail_pc);
    ctx->base.is_jmp = DISAS_NORETURN;
    ctx->base.pc_next = next_pc;
}

static int read_packet_words(CPUHexagonState *env, DisasContext *ctx,
                             uint32_t words[])
{
    bool found_end = false;
    int nwords, max_words;

    memset(words, 0, PACKET_WORDS_MAX * sizeof(uint32_t));
    for (nwords = 0; !found_end && nwords < PACKET_WORDS_MAX; nwords++) {
        words[nwords] =
            translator_ldl_end(env, &ctx->base,
                               ctx->base.pc_next + nwords * sizeof(uint32_t),
                               MO_LE);
        found_end = is_packet_end(words[nwords]);
    }
    if (!found_end) {
        /* Read too many words without finding the end */
        return 0;
    }

    /* Check for page boundary crossing */
    max_words = -(ctx->base.pc_next | TARGET_PAGE_MASK) / sizeof(uint32_t);
    if (nwords > max_words) {
        /* We can only cross a page boundary at the beginning of a TB */
        g_assert(ctx->base.num_insns == 1);
    }

    return nwords;
}

static bool check_for_attrib(Packet *pkt, int attrib)
{
    for (int i = 0; i < pkt->num_insns; i++) {
        if (GET_ATTRIB(pkt->insn[i].opcode, attrib)) {
            return true;
        }
    }
    return false;
}

#ifndef CONFIG_USER_ONLY
static bool check_for_opcode(Packet *pkt, uint16_t opcode)
{
    for (int i = 0; i < pkt->num_insns; i++) {
        if (pkt->insn[i].opcode == opcode) {
            return true;
        }
    }
    return false;
}
#endif

static bool need_slot_cancelled(Packet *pkt)
{
    /* We only need slot_cancelled for conditional store instructions */
    for (int i = 0; i < pkt->num_insns; i++) {
        uint16_t opcode = pkt->insn[i].opcode;
        if (GET_ATTRIB(opcode, A_CONDEXEC) &&
            GET_ATTRIB(opcode, A_SCALAR_STORE)) {
            return true;
        }
    }
    return false;
}

#ifndef CONFIG_USER_ONLY
static void gen_hlx_check(DisasContext *ctx)
{
    TCGv xe = tcg_temp_new();
    TCGv_ptr hlx_ctx = tcg_temp_new_ptr();
    TCGLabel *raise = gen_new_label();
    TCGLabel *enabled = gen_new_label();

    tcg_gen_extract_tl(xe, hex_t_sreg[HEX_SREG_CCR],
            reg_field_info[CCR_XE3].offset,
            reg_field_info[CCR_XE3].width);
    tcg_gen_brcondi_tl(TCG_COND_EQ, xe, 0, raise);
    tcg_gen_ld_ptr(hlx_ctx, tcg_env, offsetof(CPUHexagonState, hlx_ctx));
    tcg_gen_brcondi_ptr(TCG_COND_NE, hlx_ctx, 0, enabled);
    gen_set_label(raise);
    gen_precise_exception(HEX_CAUSE_NO_COPROC3_ENABLE, ctx->pkt.pc);
    gen_set_label(enabled);
}
#endif

#ifndef CONFIG_USER_ONLY
static bool sreg_write_ends_tb(int reg_num)
{
    return reg_num == HEX_SREG_SSR ||
           reg_num == HEX_SREG_CCR ||
           reg_num == HEX_SREG_STID ||
           reg_num == HEX_SREG_IMASK ||
           reg_num == HEX_SREG_IPENDAD ||
           reg_num == HEX_SREG_IPEND ||
           reg_num == HEX_SREG_IAD ||
           reg_num == HEX_SREG_BESTWAIT ||
           reg_num == HEX_SREG_SCHEDCFG;
}

static bool has_sreg_write_ends_tb(Packet const *pkt)
{
    for (int i = 0; i < pkt->num_insns; i++) {
        Insn const *insn = &pkt->insn[i];
        uint16_t opcode = insn->opcode;
        if (opcode == Y2_tfrsrcr) {
            /* Write to a single sreg */
            int reg_num = insn->regno[0];
            if (sreg_write_ends_tb(reg_num)) {
                return true;
            }
        } else if (opcode == Y4_tfrspcp) {
            /* Write to a sreg pair */
            int reg_num = insn->regno[0];
            if (sreg_write_ends_tb(reg_num)) {
                return true;
            }
            if (sreg_write_ends_tb(reg_num + 1)) {
                return true;
            }
        }
    }
    return false;
}

/* Does the packet read a UPMUCNT register, alone or as part of a pair? */
static bool pkt_reads_upmucnt(Packet const *pkt)
{
    for (int i = 0; i < pkt->num_insns; i++) {
        Insn const *insn = &pkt->insn[i];
        int reg_num = insn->regno[1] + HEX_REG_SA0;

        if (insn->opcode == A2_tfrcrr) {
            if (reg_num >= HEX_REG_UPMUCNT0 && reg_num <= HEX_REG_UPMUCNT7) {
                return true;
            }
        } else if (insn->opcode == A4_tfrcpp) {
            if (reg_num + 1 >= HEX_REG_UPMUCNT0 &&
                reg_num <= HEX_REG_UPMUCNT7) {
                return true;
            }
        }
    }
    return false;
}
#endif

static bool pkt_ends_tb(Packet *pkt)
{
    if (pkt->pkt_has_cof) {
        return true;
    }
    if (check_for_attrib(pkt, A_ICFLUSHOP)) {
        return true;
    }
#ifndef CONFIG_USER_ONLY
    /* System mode instructions that end TLB */
    if (check_for_opcode(pkt, Y2_swi) ||
        check_for_opcode(pkt, Y2_cswi) ||
        check_for_opcode(pkt, Y2_ciad) ||
        check_for_opcode(pkt, Y4_siad) ||
        check_for_opcode(pkt, Y2_wait) ||
        check_for_opcode(pkt, Y2_resume) ||
        check_for_opcode(pkt, Y2_iassignw) ||
        check_for_opcode(pkt, Y2_setimask) ||
        check_for_opcode(pkt, Y4_nmi) ||
        check_for_opcode(pkt, Y2_setprio) ||
        check_for_opcode(pkt, Y2_start) ||
        check_for_opcode(pkt, Y2_stop) ||
        check_for_opcode(pkt, Y2_k0lock) ||
        check_for_opcode(pkt, Y2_k0unlock) ||
        check_for_opcode(pkt, Y2_tlblock) ||
        check_for_opcode(pkt, Y2_tlbunlock) ||
        check_for_opcode(pkt, Y2_break) ||
        check_for_opcode(pkt, Y2_isync) ||
        check_for_opcode(pkt, Y2_syncht) ||
        check_for_opcode(pkt, Y2_tlbp) ||
        check_for_opcode(pkt, Y2_tlbw) ||
        check_for_opcode(pkt, Y5_ctlbw) ||
        check_for_opcode(pkt, Y5_tlbasidi)) {
        return true;
    }

    /*
     * Check for sreg writes that would end the TB
     */
    if (check_for_attrib(pkt, A_IMPLICIT_WRITES_SSR)) {
        return true;
    }
    if (has_sreg_write_ends_tb(pkt)) {
        return true;
    }
#endif
    return false;
}


/*
 * True when the PC has to be preloaded with the address of the next packet
 * before the packet runs: either a conditional change-of-flow leaves it
 * untouched when the condition fails, or the packet ends the TB without
 * any change-of-flow to advance it.
 */
static bool need_pc_preload(DisasContext *ctx)
{
    Packet *pkt = &ctx->pkt;
    if (pkt->pkt_has_cof || ctx->pkt_ends_tb) {
        for (int i = 0; i < pkt->num_insns; i++) {
            uint16_t opcode = pkt->insn[i].opcode;
            if ((GET_ATTRIB(opcode, A_CONDEXEC) && GET_ATTRIB(opcode, A_COF)) ||
                GET_ATTRIB(opcode, A_HWLOOP0_END) ||
                GET_ATTRIB(opcode, A_HWLOOP1_END)) {
                return true;
            }
        }
    }
    /*
     * We end the TB on some instructions that do not change the flow (for
     * other reasons). In these cases, we must set pc too, as the insn won't
     * do it themselves.
     */
    if (ctx->pkt_ends_tb && !check_for_attrib(pkt, A_COF)) {
        return true;
    }
    return false;
}

/*
 * The opcode_analyze functions mark most of the writes in a packet
 * However, there are some implicit writes marked as attributes
 * of the applicable instructions.
 */
static void mark_implicit_reg_write(DisasContext *ctx, int attrib, int rnum)
{
    uint16_t opcode = ctx->insn->opcode;
    if (GET_ATTRIB(opcode, attrib)) {
        bool is_predicated = GET_ATTRIB(opcode, A_CONDEXEC);

        /* LC0/LC1 is conditionally written by endloop instructions */
        if ((rnum == HEX_REG_LC0 || rnum == HEX_REG_LC1) &&
            (opcode == J2_endloop0 ||
             opcode == J2_endloop1 ||
             opcode == J2_endloop01)) {
            is_predicated = true;
        }

        ctx_log_reg_write(ctx, rnum, is_predicated);
    }
}

static bool pkt_legal_cfi_target(const Packet *pkt)
{
    int i;

    for (i = 0; i < pkt->num_insns; i++) {
        if (GET_ATTRIB(pkt->insn[i].opcode, A_RESTRICT_TARGET) ||
            pkt->insn[i].opcode == Y2_break ||
            (pkt->insn[i].opcode == J2_trap0 &&
             pkt->insn[i].immed[0] == 0xdb)) {
            return true;
        }
    }
    return false;
}

static void gen_cfi_check(DisasContext *ctx)
{
    TCGLabel *skip;

    if (ctx->hex_def->hex_version < HEX_VER_V83 ||
        pkt_legal_cfi_target(&ctx->pkt)) {
        return;
    }

    skip = gen_new_label();
    tcg_gen_brcondi_i32(TCG_COND_EQ, hex_cfi_active, 0, skip);
    gen_precise_exception(HEX_CAUSE_CFI_VIOLATION, ctx->pkt.pc);
    gen_set_label(skip);
}

static void gen_cfi_target_update(DisasContext *ctx)
{
    if (ctx->hex_def->hex_version >= HEX_VER_V83 &&
        pkt_legal_cfi_target(&ctx->pkt)) {
        tcg_gen_movi_i32(hex_cfi_active_log, 0);
        tcg_gen_movi_i32(hex_cfi_updated, 1);
    }
}

static void mark_implicit_usr_write(DisasContext *ctx, int attrib)
{
    uint16_t opcode = ctx->insn->opcode;
    if (GET_ATTRIB(opcode, attrib)) {
        ctx->implicit_usr_write = true;
    }
}

#ifndef CONFIG_USER_ONLY
static void mark_implicit_sreg_write(DisasContext *ctx, int attrib, int snum)
{
    uint16_t opcode = ctx->insn->opcode;
    if (GET_ATTRIB(opcode, attrib)) {
        ctx_log_sreg_write(ctx, snum);
    }
}
#endif

static void mark_implicit_reg_writes(DisasContext *ctx)
{
    mark_implicit_reg_write(ctx, A_IMPLICIT_WRITES_FP,  HEX_REG_FP);
    mark_implicit_reg_write(ctx, A_IMPLICIT_WRITES_SP,  HEX_REG_SP);
    mark_implicit_reg_write(ctx, A_IMPLICIT_WRITES_LR,  HEX_REG_LR);
    mark_implicit_reg_write(ctx, A_IMPLICIT_WRITES_LC0, HEX_REG_LC0);
    mark_implicit_reg_write(ctx, A_IMPLICIT_WRITES_SA0, HEX_REG_SA0);
    mark_implicit_reg_write(ctx, A_IMPLICIT_WRITES_LC1, HEX_REG_LC1);
    mark_implicit_reg_write(ctx, A_IMPLICIT_WRITES_SA1, HEX_REG_SA1);

    mark_implicit_usr_write(ctx, A_IMPLICIT_WRITES_USR);
    mark_implicit_usr_write(ctx, A_FPOP);

#ifndef CONFIG_USER_ONLY
    mark_implicit_sreg_write(ctx, A_IMPLICIT_WRITES_SGP0, HEX_SREG_SGP0);
    mark_implicit_sreg_write(ctx, A_IMPLICIT_WRITES_SGP1, HEX_SREG_SGP1);
    mark_implicit_sreg_write(ctx, A_IMPLICIT_WRITES_SSR, HEX_SREG_SSR);
#endif
}

static void mark_implicit_pred_write(DisasContext *ctx, int attrib, int pnum)
{
    if (GET_ATTRIB(ctx->insn->opcode, attrib)) {
        ctx_log_pred_write(ctx, pnum);
    }
}

static void mark_implicit_pred_writes(DisasContext *ctx)
{
    mark_implicit_pred_write(ctx, A_IMPLICIT_WRITES_P0, 0);
    mark_implicit_pred_write(ctx, A_IMPLICIT_WRITES_P1, 1);
    mark_implicit_pred_write(ctx, A_IMPLICIT_WRITES_P2, 2);
    mark_implicit_pred_write(ctx, A_IMPLICIT_WRITES_P3, 3);
}

static bool pkt_raises_exception(Packet *pkt)
{
    if (check_for_attrib(pkt, A_LOAD) ||
        check_for_attrib(pkt, A_STORE)) {
        return true;
    }
    return false;
}

static bool need_commit(DisasContext *ctx)
{
    /*
     * If the short-circuit property is set to false, we'll always do the commit
     */
    if (!ctx->short_circuit) {
        return true;
    }

    if (pkt_raises_exception(&ctx->pkt)) {
        return true;
    }

    /* Registers with immutability flags require new_value */
    for (int i = 0; i < ctx->reg_log_idx; i++) {
        int rnum = ctx->reg_log[i];
        if (reg_immut_masks[rnum]) {
            return true;
        }
    }

    if (ctx->read_after_write || ctx->has_hvx_overlap) {
        return true;
    }

    return false;
}

static void mark_implicit_pred_read(DisasContext *ctx, int attrib, int pnum)
{
    if (GET_ATTRIB(ctx->insn->opcode, attrib)) {
        ctx_log_pred_read(ctx, pnum);
    }
}

static void mark_implicit_pred_reads(DisasContext *ctx)
{
    mark_implicit_pred_read(ctx, A_IMPLICIT_READS_P0, 0);
    mark_implicit_pred_read(ctx, A_IMPLICIT_READS_P1, 1);
    mark_implicit_pred_read(ctx, A_IMPLICIT_READS_P3, 2);
    mark_implicit_pred_read(ctx, A_IMPLICIT_READS_P3, 3);
}

static void mark_implicit_reads(DisasContext *ctx)
{
    mark_implicit_pred_reads(ctx);
}

static void mark_implicit_writes(DisasContext *ctx)
{
    mark_implicit_reg_writes(ctx);
    mark_implicit_pred_writes(ctx);
}

/* Clear out the disassembly context */
static void clear_pkt_ctx(DisasContext *ctx)
{
    Packet *pkt = &ctx->pkt;
    target_ulong next_PC = ctx->base.pc_next + pkt->encod_pkt_size_in_bytes;
    int i;

    ctx->next_PC = next_PC;
    ctx->reg_log_idx = 0;
    bitmap_zero(ctx->regs_written, TOTAL_PER_THREAD_REGS);
    bitmap_zero(ctx->predicated_regs, TOTAL_PER_THREAD_REGS);
    ctx->implicit_usr_write = false;
#ifndef CONFIG_USER_ONLY
    ctx->greg_log_idx = 0;
    bitmap_zero(ctx->gregs_written, NUM_GREGS);
    bitmap_zero(ctx->gregs_multi_write, NUM_GREGS);
    ctx->sreg_log_idx = 0;
    bitmap_zero(ctx->sregs_written, NUM_SREGS);
    bitmap_zero(ctx->sregs_multi_write, NUM_SREGS);
#endif
    bitmap_zero(ctx->gpr_multi_write, TOTAL_PER_THREAD_REGS);
    bitmap_zero(ctx->gpr_uncond, TOTAL_PER_THREAD_REGS);
    ctx->preg_log_idx = 0;
    bitmap_zero(ctx->pregs_written, NUM_PREGS);
    ctx->future_vregs_idx = 0;
    ctx->tmp_vregs_idx = 0;
    ctx->vreg_log_idx = 0;
    bitmap_zero(ctx->vregs_written, NUM_VREGS);
    bitmap_zero(ctx->vregs_updated_tmp, NUM_VREGS);
    bitmap_zero(ctx->vregs_updated, NUM_VREGS);
    bitmap_zero(ctx->vregs_select, NUM_VREGS);
    bitmap_zero(ctx->predicated_future_vregs, NUM_VREGS);
    bitmap_zero(ctx->vregs_multi_write, NUM_VREGS);
    bitmap_zero(ctx->vregs_uncond, NUM_VREGS);
    bitmap_zero(ctx->predicated_tmp_vregs, NUM_VREGS);
    bitmap_zero(ctx->qregs_written, NUM_QREGS);
    bitmap_zero(ctx->qregs_multi_write, NUM_QREGS);
    bitmap_zero(ctx->qregs_uncond, NUM_QREGS);
    ctx->qreg_log_idx = 0;
    ctx->lreg_log_idx = 0;
    ctx->lreg_tmp_log_idx = 0;
    bitmap_zero(ctx->lregs_updated, NUM_LREGS);
    bitmap_zero(ctx->lregs_multi_write, NUM_LREGS);
    bitmap_zero(ctx->lregs_updated_tmp, NUM_LREGS);
    ctx->hlx_base_loaded = false;
    for (i = 0; i < STORES_MAX; i++) {
        ctx->store_width[i] = 0;
    }
    ctx->s1_store_processed = false;
    ctx->pre_commit = true;
    for (i = 0; i < TOTAL_PER_THREAD_REGS; i++) {
        ctx->new_value[i] = NULL;
    }
    for (i = 0; i < NUM_PREGS; i++) {
        ctx->new_pred_value[i] = NULL;
    }
}

static bool pkt_has_write_conflict(DisasContext *ctx)
{
    DECLARE_BITMAP(gpr_conflict, TOTAL_PER_THREAD_REGS);

    bitmap_and(gpr_conflict, ctx->gpr_multi_write, ctx->gpr_uncond,
               TOTAL_PER_THREAD_REGS);
    if (!bitmap_empty(gpr_conflict, TOTAL_PER_THREAD_REGS)) {
        return true;
    }

    /* HLX instructions are unpredicated, so multiple writes conflict. */
    if (!bitmap_empty(ctx->lregs_multi_write, NUM_LREGS)) {
        return true;
    }

#ifndef CONFIG_USER_ONLY
    if (!bitmap_empty(ctx->gregs_multi_write, NUM_GREGS)) {
        return true;
    }

    if (!bitmap_empty(ctx->sregs_multi_write, NUM_SREGS)) {
        return true;
    }
#endif

    return false;
}

static bool pkt_has_hvx_write_conflict(DisasContext *ctx)
{
    DECLARE_BITMAP(vregs_conflict, NUM_VREGS);
    DECLARE_BITMAP(qregs_conflict, NUM_QREGS);

    bitmap_and(vregs_conflict, ctx->vregs_multi_write, ctx->vregs_uncond,
               NUM_VREGS);
    bitmap_and(qregs_conflict, ctx->qregs_multi_write, ctx->qregs_uncond,
               NUM_QREGS);
    return !bitmap_empty(vregs_conflict, NUM_VREGS) ||
           !bitmap_empty(qregs_conflict, NUM_QREGS);
}

static void analyze_packet(DisasContext *ctx)
{
    ctx->read_after_write = false;
    ctx->has_hvx_overlap = false;
    for (int i = 0; i < ctx->pkt.num_insns; i++) {
        Insn *insn = &ctx->pkt.insn[i];
        ctx->insn = insn;
        if (opcode_analyze[insn->opcode]) {
            opcode_analyze[insn->opcode](ctx);
        }
    }

    ctx->need_commit = need_commit(ctx);
}

static bool pkt_has_hlx_store(Packet *pkt)
{
    for (int i = 0; i < pkt->num_insns; i++) {
        int opcode = pkt->insn[i].opcode;
        if (GET_ATTRIB(opcode, A_HLX) && GET_ATTRIB(opcode, A_STORE)) {
            return true;
        }
    }
    return false;
}

static void gen_start_packet(DisasContext *ctx)
{
    int i;

    /*
     * pregs_written is used both in the analyze phase as well as the code
     * gen phase, so clear it again.
     */
    bitmap_zero(ctx->pregs_written, NUM_PREGS);
#ifndef CONFIG_USER_ONLY
    for (i = 0; i < HEX_SREG_GLB_START; i++) {
        ctx->t_sreg_new_value[i] = NULL;
    }
    for (i = 0; i < ctx->sreg_log_idx; i++) {
        int reg_num = ctx->sreg_log[i];
        if (reg_num < HEX_SREG_GLB_START) {
            ctx->t_sreg_new_value[reg_num] = tcg_temp_new();
            if (reg_num == HEX_SREG_IMASK) {
                gen_helper_sreg_read(ctx->t_sreg_new_value[reg_num], tcg_env,
                                     tcg_constant_i32(reg_num));
            } else {
                tcg_gen_mov_tl(ctx->t_sreg_new_value[reg_num],
                              hex_t_sreg[reg_num]);
            }
        }
    }
    for (i = 0; i < NUM_GREGS; i++) {
        ctx->greg_new_value[i] = NULL;
    }
    for (i = 0; i < ctx->greg_log_idx; i++) {
        int reg_num = ctx->greg_log[i];
        ctx->greg_new_value[reg_num] = tcg_temp_new();
    }
#endif

#ifndef CONFIG_USER_ONLY
    /*
     * Privileged and guest instructions and UPMUCNT reads can read or write
     * the PMU registers (or stop the thread), and a memory access can fault,
     * which abandons the translation block, so make the tallies current
     * first.
     */
    if (ctx->pmu_enabled &&
        (check_for_attrib(&ctx->pkt, A_PRIV) ||
         check_for_attrib(&ctx->pkt, A_GUEST) ||
         check_for_attrib(&ctx->pkt, A_LOAD) ||
         check_for_attrib(&ctx->pkt, A_STORE) ||
         check_for_attrib(&ctx->pkt, A_CVI_VM) ||
         check_for_attrib(&ctx->pkt, A_HLX_MEM) ||
         check_for_attrib(&ctx->pkt, A_HMX) ||
         pkt_reads_upmucnt(&ctx->pkt))) {
        gen_pmu_flush(ctx);
    }
#endif

    /* Initialize the runtime state for packet semantics */
    if (need_slot_cancelled(&ctx->pkt)) {
        tcg_gen_movi_tl(hex_slot_cancelled, 0);
    }
    if (pkt_has_hlx_store(&ctx->pkt)) {
        /* An earlier fault can leave a store logged. */
        tcg_gen_st8_i32(tcg_constant_i32(0), tcg_env,
                        offsetof(CPUHexagonState, hlx_store_pending));
    }
    ctx->branch_taken = NULL;
    if (ctx->pkt.pkt_has_cof) {
        ctx->branch_taken = tcg_temp_new();
    }
    if (ctx->pkt.pkt_has_multi_cof) {
        tcg_gen_movi_tl(ctx->branch_taken, 0);
    }
    ctx->pkt_ends_tb = pkt_ends_tb(&ctx->pkt);
    /*
     * Any change-of-flow in this packet overwrites the preloaded value, and
     * the k0lock/tlblock helpers rewind it when the lock is contested.
     */
    if (need_pc_preload(ctx)) {
        tcg_gen_movi_tl(hex_gpr[HEX_REG_PC], ctx->next_PC);
    }

    gen_cfi_target_update(ctx);
    gen_cfi_check(ctx);

    /* Preload the predicated registers into get_result_gpr(ctx, i) */
    if (ctx->need_commit &&
        !bitmap_empty(ctx->predicated_regs, TOTAL_PER_THREAD_REGS)) {
        i = find_first_bit(ctx->predicated_regs, TOTAL_PER_THREAD_REGS);
        while (i < TOTAL_PER_THREAD_REGS) {
            tcg_gen_mov_tl(get_result_gpr(ctx, i), hex_gpr[i]);
            i = find_next_bit(ctx->predicated_regs, TOTAL_PER_THREAD_REGS,
                              i + 1);
        }
    }

    /* Preload usr to new_value_usr */
    if (ctx->need_commit && ctx->implicit_usr_write &&
        !test_bit(HEX_REG_USR, ctx->regs_written)) {
        tcg_gen_mov_tl(hex_new_value_usr, hex_gpr[HEX_REG_USR]);
    }

    /*
     * Preload the predicated pred registers into ctx->new_pred_value[pred_num]
     * Only endloop instructions conditionally write to pred registers
     */
    if (ctx->need_commit && ctx->pkt.pkt_has_endloop) {
        for (i = 0; i < ctx->preg_log_idx; i++) {
            int pred_num = ctx->preg_log[i];
            ctx->new_pred_value[pred_num] = tcg_temp_new();
            tcg_gen_mov_tl(ctx->new_pred_value[pred_num], hex_pred[pred_num]);
        }
    }

    /* Preload the predicated HVX registers into future_VRegs and tmp_VRegs */
    if (!bitmap_empty(ctx->predicated_future_vregs, NUM_VREGS)) {
        i = find_first_bit(ctx->predicated_future_vregs, NUM_VREGS);
        while (i < NUM_VREGS) {
            TCGv_ptr VdV_base;
            const intptr_t VdV_off =
                ctx_future_vreg_off(ctx, i, 1, true, &VdV_base);
            intptr_t src_off = HEX_HVX_OFFSET(VRegs[i]);
            tcg_gen_gvec_mov_var(MO_64, VdV_base, VdV_off,
                                 hex_hvx_ptr, src_off,
                                 sizeof(MMVector),
                                 sizeof(MMVector));
            i = find_next_bit(ctx->predicated_future_vregs, NUM_VREGS, i + 1);
        }
    }
    if (!bitmap_empty(ctx->predicated_tmp_vregs, NUM_VREGS)) {
        i = find_first_bit(ctx->predicated_tmp_vregs, NUM_VREGS);
        while (i < NUM_VREGS) {
            TCGv_ptr VdV_base;
            const intptr_t VdV_off =
                ctx_tmp_vreg_off(ctx, i, 1, true, &VdV_base);
            intptr_t src_off = HEX_HVX_OFFSET(VRegs[i]);
            tcg_gen_gvec_mov_var(MO_64, VdV_base, VdV_off,
                                 hex_hvx_ptr, src_off,
                                 sizeof(MMVector),
                                 sizeof(MMVector));
            i = find_next_bit(ctx->predicated_tmp_vregs, NUM_VREGS, i + 1);
        }
    }

#ifndef CONFIG_USER_ONLY
    if (ctx->pkt.pkt_has_hvx && !ctx->hvx_coproc_enabled &&
        !ctx->hvx_check_emitted) {
        gen_precise_exception(HEX_CAUSE_NO_COPROC_ENABLE, ctx->pkt.pc);
        ctx->hvx_check_emitted = true;
    }
    if (ctx->pkt.pkt_has_hlx) {
        if (!ctx->hlx_coproc_enabled) {
            gen_precise_exception(HEX_CAUSE_NO_COPROC3_ENABLE, ctx->pkt.pc);
        } else if (!ctx->hlx_check_emitted) {
            gen_hlx_check(ctx);
            ctx->hlx_check_emitted = true;
        }
    }
#endif

    if (ctx->pkt.pkt_has_hmx) {
        for (i = 0; i < ctx->pkt.num_insns; i++) {
            if (GET_ATTRIB(ctx->pkt.insn[i].opcode, A_HMX) &&
                ctx->pkt.insn[i].opcode != M8_mxclracc) {
                qemu_log_mask(LOG_UNIMP, "'%s' is not implemented\n",
                              opcode_names[ctx->pkt.insn[i].opcode]);
            }
        }
    }

#ifndef CONFIG_USER_ONLY
    /* HMX needs SSR:XE2 */
    if (ctx->pkt.pkt_has_hmx && !ctx->hmx_coproc_enabled &&
        !ctx->hmx_check_emitted) {
        gen_precise_exception(HEX_CAUSE_NO_COPROC2_ENABLE, ctx->pkt.pc);
        ctx->hmx_check_emitted = true;
    }
#endif
}

bool is_gather_store_insn(DisasContext *ctx)
{
    if (GET_ATTRIB(ctx->insn->opcode, A_CVI_NEW) &&
        ctx->insn->new_value_producer_slot == 1) {
        /* Look for gather instruction */
        for (int i = 0; i < ctx->pkt.num_insns; i++) {
            Insn *in = &ctx->pkt.insn[i];
            if (GET_ATTRIB(in->opcode, A_CVI_GATHER) && in->slot == 1) {
                return true;
            }
        }
    }
    return false;
}

static void mark_store_width(DisasContext *ctx)
{
    uint16_t opcode = ctx->insn->opcode;
    uint32_t slot = ctx->insn->slot;
    uint8_t width = 0;

    if (GET_ATTRIB(opcode, A_SCALAR_STORE)) {
        if (GET_ATTRIB(opcode, A_MEMSIZE_0B)) {
            return;
        }
        if (GET_ATTRIB(opcode, A_MEMSIZE_1B)) {
            width |= 1;
        }
        if (GET_ATTRIB(opcode, A_MEMSIZE_2B)) {
            width |= 2;
        }
        if (GET_ATTRIB(opcode, A_MEMSIZE_4B)) {
            width |= 4;
        }
        if (GET_ATTRIB(opcode, A_MEMSIZE_8B)) {
            width |= 8;
        }
        tcg_debug_assert(is_power_of_2(width));
        ctx->store_width[slot] = width;
    }
}

static void gen_insn(DisasContext *ctx)
{
    uint16_t opcode = ctx->insn->opcode;

    if (GET_ATTRIB(opcode, A_RELEASE) ||
        GET_ATTRIB(opcode, A_CVI_SCATTER_RELEASE)) {
        tcg_gen_mb(TCG_MO_ALL | TCG_BAR_STRL);
    }

    if (ctx->insn->generate) {
        ctx->insn->generate(ctx);
        mark_store_width(ctx);
    } else {
        hex_gen_exception_end_tb(ctx, HEX_CAUSE_INVALID_OPCODE);
    }

    if (GET_ATTRIB(opcode, A_ACQUIRE)) {
        tcg_gen_mb(TCG_MO_ALL | TCG_BAR_LDAQ);
    }
    if (opcode == Y2_barrier || opcode == Y2_syncht ||
        opcode == Y2_isync || opcode == Y6_dmsyncht) {
        tcg_gen_mb(TCG_MO_ALL | TCG_BAR_SC);
    }
}

/*
 * Helpers for generating the packet commit
 */
static void gen_reg_writes(DisasContext *ctx)
{
    int i;

    /* Early exit if not needed */
    if (!ctx->need_commit) {
        return;
    }

    for (i = 0; i < ctx->reg_log_idx; i++) {
        int reg_num = ctx->reg_log[i];

        tcg_gen_mov_tl(hex_gpr[reg_num], get_result_gpr(ctx, reg_num));

        /*
         * ctx->is_tight_loop is set when SA0 points to the beginning of the TB.
         * If we write to SA0, we have to turn off tight loop handling.
         */
        if (reg_num == HEX_REG_SA0) {
            ctx->is_tight_loop = false;
        }
    }

    if (ctx->implicit_usr_write && !test_bit(HEX_REG_USR, ctx->regs_written)) {
        tcg_gen_mov_tl(hex_gpr[HEX_REG_USR], hex_new_value_usr);
    }
}

#ifndef CONFIG_USER_ONLY
static void gen_greg_writes(DisasContext *ctx)
{
    int i;

    for (i = 0; i < ctx->greg_log_idx; i++) {
        int reg_num = ctx->greg_log[i];

        tcg_gen_mov_tl(hex_greg[reg_num], ctx->greg_new_value[reg_num]);
    }
}


static void gen_sreg_writes(DisasContext *ctx)
{
    int i;

    TCGv_i32 old_reg = tcg_temp_new_i32();
    for (i = 0; i < ctx->sreg_log_idx; i++) {
        int reg_num = ctx->sreg_log[i];

        if (reg_num == HEX_SREG_SSR) {
            tcg_gen_mov_tl(old_reg, hex_t_sreg[reg_num]);
            tcg_gen_mov_tl(hex_t_sreg[reg_num], ctx->t_sreg_new_value[reg_num]);
            gen_helper_modify_ssr(tcg_env, ctx->t_sreg_new_value[reg_num],
                                  old_reg);
        } else if (reg_num == HEX_SREG_CCR) {
            tcg_gen_mov_tl(old_reg, hex_t_sreg[reg_num]);
            tcg_gen_mov_tl(hex_t_sreg[reg_num], ctx->t_sreg_new_value[reg_num]);
            gen_helper_modify_ccr(tcg_env, ctx->t_sreg_new_value[reg_num],
                                  old_reg);
            /* A CCR write can change context, so end the TB. */
            ctx->base.is_jmp = DISAS_NORETURN;
        } else if (reg_num == HEX_SREG_IMASK) {
            gen_helper_sreg_write_masked(tcg_env, tcg_constant_i32(reg_num),
                                         ctx->t_sreg_new_value[reg_num]);
            gen_helper_pending_interrupt(tcg_env);
        } else if ((reg_num == HEX_SREG_STID) ||
                   (reg_num == HEX_SREG_IPENDAD) ||
                   (reg_num == HEX_SREG_IPEND) ||
                   (reg_num == HEX_SREG_IAD)) {
            if (ctx->need_commit && reg_num < HEX_SREG_GLB_START) {
                tcg_gen_mov_tl(hex_t_sreg[reg_num],
                               ctx->t_sreg_new_value[reg_num]);
            }
            gen_helper_pending_interrupt(tcg_env);
        } else if ((reg_num == HEX_SREG_BESTWAIT) ||
                   (reg_num == HEX_SREG_SCHEDCFG)) {
            gen_helper_resched(tcg_env);
        } else if (ctx->need_commit && reg_num < HEX_SREG_GLB_START) {
            tcg_gen_mov_tl(hex_t_sreg[reg_num], ctx->t_sreg_new_value[reg_num]);
        }
    }
}
#endif

static void gen_pred_writes(DisasContext *ctx)
{
    /* Early exit if not needed or the log is empty */
    if (!ctx->need_commit || !ctx->preg_log_idx) {
        return;
    }

    for (int i = 0; i < ctx->preg_log_idx; i++) {
        int pred_num = ctx->preg_log[i];
        tcg_gen_mov_tl(hex_pred[pred_num], ctx->new_pred_value[pred_num]);
    }
}

static bool slot_is_predicated(Packet *pkt, int slot_num)
{
    for (int i = 0; i < pkt->num_insns; i++) {
        if (pkt->insn[i].slot == slot_num) {
            return GET_ATTRIB(pkt->insn[i].opcode, A_CONDEXEC);
        }
    }
    /* If we get to here, we didn't find an instruction in the requested slot */
    g_assert_not_reached();
}

void process_store(DisasContext *ctx, int slot_num)
{
    bool is_predicated = slot_is_predicated(&ctx->pkt, slot_num);
    TCGLabel *label_end = NULL;

    /*
     * We may have already processed this store
     * See CHECK_NOSHUF in macros.h
     */
    if (slot_num == 1 && ctx->s1_store_processed) {
        return;
    }
    ctx->s1_store_processed = true;

    if (is_predicated) {
        TCGv cancelled = tcg_temp_new();
        label_end = gen_new_label();

        /* Don't do anything if the slot was cancelled */
        tcg_gen_extract_tl(cancelled, hex_slot_cancelled, slot_num, 1);
        tcg_gen_brcondi_tl(TCG_COND_NE, cancelled, 0, label_end);
    }
    {
        TCGv address = tcg_temp_new();
        tcg_gen_mov_tl(address, hex_store_addr[slot_num]);

        /*
         * If we know the width from the DisasContext, we can
         * generate much cleaner code.
         * Unfortunately, not all instructions execute the fSTORE
         * macro during code generation.  Anything that uses the
         * generic helper will have this problem.  Instructions
         * that use fWRAP to generate proper TCG code will be OK.
         */
        switch (ctx->store_width[slot_num]) {
        case 1:
            tcg_gen_qemu_st_tl(hex_store_val32[slot_num],
                               hex_store_addr[slot_num],
                               ctx->mem_idx, MO_UB);
            break;
        case 2:
            tcg_gen_qemu_st_tl(hex_store_val32[slot_num],
                               hex_store_addr[slot_num],
                               ctx->mem_idx, MO_LE | MO_UW | MO_ALIGN);
            break;
        case 4:
            tcg_gen_qemu_st_tl(hex_store_val32[slot_num],
                               hex_store_addr[slot_num],
                               ctx->mem_idx, MO_LE | MO_UL | MO_ALIGN);
            break;
        case 8:
            tcg_gen_qemu_st_i64(hex_store_val64[slot_num],
                                hex_store_addr[slot_num],
                                ctx->mem_idx, MO_LE | MO_UQ | MO_ALIGN);
            break;
        default:
            {
                /*
                 * If we get to here, we don't know the width at
                 * TCG generation time, we'll use a helper to
                 * avoid branching based on the width at runtime.
                 */
                TCGv slot = tcg_constant_tl(slot_num);
                gen_helper_commit_store(tcg_env, slot);
            }
        }
    }
    if (is_predicated) {
        gen_set_label(label_end);
    }
}

static void process_store_log(DisasContext *ctx)
{
    /*
     *  When a packet has two stores, the hardware processes
     *  slot 1 and then slot 0.  This will be important when
     *  the memory accesses overlap.
     */
    if (ctx->pkt.pkt_has_scalar_store_s1) {
        g_assert(!ctx->pkt.pkt_has_dczeroa);
        process_store(ctx, 1);
    }
    if (ctx->pkt.pkt_has_scalar_store_s0) {
        g_assert(!ctx->pkt.pkt_has_dczeroa);
        process_store(ctx, 0);
    }
}

/* Zero out a 32-bit cache line */
static void process_dczeroa(DisasContext *ctx)
{
    if (ctx->pkt.pkt_has_dczeroa) {
        /* Store 32 bytes of zero starting at (addr & ~0x1f) */
        TCGv addr = tcg_temp_new();
        TCGv_i64 zero = tcg_constant_i64(0);

        tcg_gen_andi_tl(addr, ctx->dczero_addr, ~0x1f);
        tcg_gen_qemu_st_i64(zero, addr, ctx->mem_idx, MO_UQ);
        tcg_gen_addi_tl(addr, addr, 8);
        tcg_gen_qemu_st_i64(zero, addr, ctx->mem_idx, MO_UQ);
        tcg_gen_addi_tl(addr, addr, 8);
        tcg_gen_qemu_st_i64(zero, addr, ctx->mem_idx, MO_UQ);
        tcg_gen_addi_tl(addr, addr, 8);
        tcg_gen_qemu_st_i64(zero, addr, ctx->mem_idx, MO_UQ);
    }
}

static bool pkt_has_hvx_store(Packet *pkt)
{
    int i;
    for (i = 0; i < pkt->num_insns; i++) {
        int opcode = pkt->insn[i].opcode;
        if (GET_ATTRIB(opcode, A_CVI) && GET_ATTRIB(opcode, A_STORE)) {
            return true;
        }
    }
    return false;
}

static void gen_commit_hvx(DisasContext *ctx)
{
    int i;

    /* Early exit if not needed */
    if (!ctx->need_commit) {
        g_assert(!pkt_has_hvx_store(&ctx->pkt));
        return;
    }

    /*
     *    for (i = 0; i < ctx->vreg_log_idx; i++) {
     *        int rnum = ctx->vreg_log[i];
     *        env->hvx->VRegs[rnum] = env->future_VRegs[rnum];
     *    }
     */
    for (i = 0; i < ctx->vreg_log_idx; i++) {
        int rnum = ctx->vreg_log[i];
        intptr_t dstoff = HEX_HVX_OFFSET(VRegs[rnum]);
        TCGv_ptr srcbase;
        intptr_t srcoff = ctx_future_vreg_off(ctx, rnum, 1, false, &srcbase);
        size_t size = sizeof(MMVector);

        tcg_gen_gvec_mov_var(MO_64, hex_hvx_ptr, dstoff, srcbase, srcoff,
                             size, size);
    }

    /*
     *    for (i = 0; i < ctx->qreg_log_idx; i++) {
     *        int rnum = ctx->qreg_log[i];
     *        env->hvx->QRegs[rnum] = env->future_QRegs[rnum];
     *    }
     */
    for (i = 0; i < ctx->qreg_log_idx; i++) {
        int rnum = ctx->qreg_log[i];
        intptr_t dstoff = HEX_HVX_OFFSET(QRegs[rnum]);
        intptr_t srcoff = offsetof(CPUHexagonState, future_QRegs[rnum]);
        size_t size = sizeof(MMQReg);

        tcg_gen_gvec_mov_var(MO_64, hex_hvx_ptr, dstoff, tcg_env, srcoff,
                             size, size);
    }

    if (pkt_has_hvx_store(&ctx->pkt)) {
        gen_helper_commit_hvx_stores(tcg_env);
    }
}

/* A .new store without a producer reads zeroed future_LRegs. */
static void gen_hlx_new_zero(Insn *insn)
{
    int rnum = insn->regno[insn->new_read_idx];

    tcg_gen_gvec_dup_imm(MO_64, offsetof(CPUHexagonState, future_LRegs[rnum]),
                         sizeof(HLXVector), sizeof(HLXVector), 0);
}

static void gen_commit_hlx(DisasContext *ctx)
{
    int i;

    for (i = 0; i < ctx->lreg_log_idx; i++) {
        int rnum = ctx->lreg_log[i];
        gen_helper_hlx_commit_reg(tcg_env, tcg_constant_i32(rnum));
    }
}

static void gen_commit_hmx(DisasContext *ctx)
{
    int i;

    for (i = 0; i < ctx->pkt.num_insns; i++) {
        if (ctx->pkt.insn[i].opcode == M8_mxclracc) {
            gen_helper_mxclracc(tcg_env);
        }
    }
}

#ifndef CONFIG_USER_ONLY
/*
 * Add the events accumulated in ctx->pmu_pend to the vCPU's tallies. The
 * per-packet counts are translation-time constants, so packet commit only
 * sums them in the DisasContext and this emits one update per event, not
 * one per packet. It must run, in straight-line code, before anything that
 * can observe or leave the tallies: every TB exit and exception, any packet
 * that reads or writes a PMU register, and any packet that can fault, so
 * that a fault only loses the packet that raised it.
 */
void gen_pmu_flush(DisasContext *ctx)
{
    if (!ctx->pmu_enabled) {
        return;
    }
    for (int i = 0; i < NUM_PMU_TALLIES; i++) {
        if (ctx->pmu_pend.tally[i]) {
            tcg_gen_addi_i32(hex_pmu_tally[i], hex_pmu_tally[i],
                             ctx->pmu_pend.tally[i]);
        }
    }
    memset(&ctx->pmu_pend, 0, sizeof(ctx->pmu_pend));
}

/*
 * Account for the packet just committed. Emits no TCG ops itself: it only
 * accumulates counts in ctx->pmu_pend (see gen_pmu_flush()), and only when
 * PMU_ENABLED is set for this TB (ctx->pmu_enabled), computed once in
 * hexagon_get_tb_cpu_state() from SYSCFG.PM -- so a guest that hasn't
 * enabled the PMU generates none of this code.
 */
static void update_pmu_counters(DisasContext *ctx)
{
    PMUTallies *pend = &ctx->pmu_pend;

    if (!ctx->pmu_enabled) {
        return;
    }

    for (int i = 0; i < ctx->pkt.num_insns; i++) {
        int opcode = ctx->pkt.insn[i].opcode;

        /*
         * COMMITTED_LD/ST count scalar loads and stores only: memops have
         * their own event, and loads and stores of the coprocessors are
         * excluded.
         */
        if (GET_ATTRIB(opcode, A_MEMOP)) {
            pend->committed_memops++;
        } else if (!GET_ATTRIB(opcode, A_CVI) &&
                   !GET_ATTRIB(opcode, A_HLX) &&
                   !GET_ATTRIB(opcode, A_HMX)) {
            if (GET_ATTRIB(opcode, A_LOAD)) {
                pend->committed_loads++;
            }
            if (GET_ATTRIB(opcode, A_STORE)) {
                pend->committed_stores++;
            }
        }
        if (GET_ATTRIB(opcode, A_HLX)) {
            /* The HLX pipes are the slots the instruction is restricted to. */
            if (GET_ATTRIB(opcode, A_HLX_MEM)) {
                if (GET_ATTRIB(opcode, A_LOAD)) {
                    pend->hlx_slot_ld++;
                } else if (GET_ATTRIB(opcode, A_STORE)) {
                    pend->hlx_slot_st++;
                }
            } else if (GET_ATTRIB(opcode, A_HLX_MPY)) {
                pend->hlx_slot_mpy++;
            } else if (GET_ATTRIB(opcode, A_HLX_SHIFT)) {
                pend->hlx_slot_shift++;
            } else if (GET_ATTRIB(opcode, A_HLX_COMMON_ALU)) {
                pend->hlx_slot_alu++;
            }
            continue;
        }
        if (!GET_ATTRIB(opcode, A_CVI)) {
            continue;
        }
        /*
         * Double-vector ops occupy two pipes of their kind.  Ops that can
         * use more than one kind of pipe aren't attributed to any, as decode
         * attributes alone don't say which pipe executes them.
         */
        if (GET_ATTRIB(opcode, A_CVI_VA)) {
            pend->hvx_pipe_alu++;
        } else if (GET_ATTRIB(opcode, A_CVI_VA_DV)) {
            pend->hvx_pipe_alu += 2;
        } else if (GET_ATTRIB(opcode, A_CVI_VX)) {
            pend->hvx_pipe_mpy++;
        } else if (GET_ATTRIB(opcode, A_CVI_VX_DV)) {
            pend->hvx_pipe_mpy += 2;
        } else if (GET_ATTRIB(opcode, A_CVI_VS)) {
            pend->hvx_pipe_shift++;
        } else if (GET_ATTRIB(opcode, A_CVI_VP)) {
            pend->hvx_pipe_perm++;
        }
    }

    pend->num_packets++;
    if (ctx->hvx_coproc_enabled) {
        pend->xe_packets++;
    }
    if (ctx->pkt.pkt_has_hvx) {
        pend->hvx_packets++;
    }
    if (ctx->pkt.pkt_has_hlx) {
        pend->hlx_packets++;
    }
}
#endif

#ifndef CONFIG_USER_ONLY
/*
 * A tlbp instruction may detect multiple TLB matches and set a pending
 * imprecise exception, and a floating point instruction may set a pending
 * floating point exception.  Raise them after the packet that caused them.
 *
 * A floating point exception establishes the exception point after the
 * packet, like trap0.  ELR is the last word of the packet, so a handler
 * resumes at the next packet by advancing ELR by one word.
 */
static void check_imprecise_exception(DisasContext *ctx)
{
    TCGv PC = tcg_constant_tl(check_for_attrib(&ctx->pkt, A_FPOP) ?
                              ctx->next_PC - 4 : ctx->pkt.pc);
    TCGLabel *label = gen_new_label();

    tcg_gen_brcondi_tl(TCG_COND_EQ, hex_imprecise_exception, 0, label);
    gen_helper_raise_exception(tcg_env, hex_imprecise_exception, PC);
    gen_set_label(label);
}
#endif

static void gen_commit_packet(DisasContext *ctx)
{
    /*
     * If there is more than one store in a packet, make sure they are all OK
     * before proceeding with the rest of the packet commit.
     *
     * dczeroa has to be the only store operation in the packet, so we go
     * ahead and process that first.
     *
     * When there is an HVX store, there can also be a scalar store in either
     * slot 0 or slot1, so we create a mask for the helper to indicate what
     * work to do.
     *
     * When there are two scalar stores, we probe the one in slot 0.
     *
     * Note that we don't call the probe helper for packets with only one
     * store.  Therefore, we call process_store_log before anything else
     * involved in committing the packet.
     */
    bool has_store_s0 = ctx->pkt.pkt_has_scalar_store_s0;
    bool has_store_s1 =
        (ctx->pkt.pkt_has_scalar_store_s1 && !ctx->s1_store_processed);
    bool has_hvx_store = pkt_has_hvx_store(&ctx->pkt);
    if (ctx->pkt.pkt_has_dczeroa) {
        /*
         * The dczeroa will be the store in slot 0, check that we don't have
         * a store in slot 1 or an HVX store.
         */
        g_assert(!has_store_s1 && !has_hvx_store);
        process_dczeroa(ctx);
    } else if (has_hvx_store) {
        if (!has_store_s0 && !has_store_s1) {
            TCGv mem_idx = tcg_constant_tl(ctx->mem_idx);
            gen_helper_probe_hvx_stores(tcg_env, mem_idx);
        } else {
            int mask = 0;

            if (has_store_s0) {
                mask =
                    FIELD_DP32(mask, PROBE_PKT_SCALAR_HVX_STORES, HAS_ST0, 1);
            }
            if (has_store_s1) {
                mask =
                    FIELD_DP32(mask, PROBE_PKT_SCALAR_HVX_STORES, HAS_ST1, 1);
            }
            if (has_hvx_store) {
                mask =
                    FIELD_DP32(mask, PROBE_PKT_SCALAR_HVX_STORES,
                               HAS_HVX_STORES, 1);
            }
            if (has_store_s0 && slot_is_predicated(&ctx->pkt, 0)) {
                mask = FIELD_DP32(mask, PROBE_PKT_SCALAR_HVX_STORES, S0_IS_PRED,
                                  1);
            }
            if (has_store_s1 && slot_is_predicated(&ctx->pkt, 1)) {
                mask =
                    FIELD_DP32(mask, PROBE_PKT_SCALAR_HVX_STORES,
                               S1_IS_PRED, 1);
            }
            mask = FIELD_DP32(mask, PROBE_PKT_SCALAR_HVX_STORES, MMU_IDX,
                              ctx->mem_idx);
            gen_helper_probe_pkt_scalar_hvx_stores(tcg_env,
                                                   tcg_constant_tl(mask));
        }
    } else if (has_store_s0 && has_store_s1) {
        /*
         * process_store_log will execute the slot 1 store first,
         * so we only have to probe the store in slot 0
         */
        int args = 0;
        args =
            FIELD_DP32(args, PROBE_PKT_SCALAR_STORE_S0, MMU_IDX, ctx->mem_idx);
        if (slot_is_predicated(&ctx->pkt, 0)) {
            args =
                FIELD_DP32(args, PROBE_PKT_SCALAR_STORE_S0, IS_PREDICATED, 1);
        }
        TCGv args_tcgv = tcg_constant_tl(args);
        gen_helper_probe_pkt_scalar_store_s0(tcg_env, args_tcgv);
    }

    if (ctx->hex_def->hex_version >= HEX_VER_V83) {
        /* A restricted branch commits before a faulting store in its packet. */
        tcg_gen_movcond_i32(TCG_COND_NE, hex_cfi_active, hex_cfi_updated,
                            tcg_constant_i32(0), hex_cfi_active_log,
                            hex_cfi_active);
        tcg_gen_movi_i32(hex_cfi_updated, 0);
    }

    process_store_log(ctx);
    if (pkt_has_hlx_store(&ctx->pkt)) {
        gen_helper_hlx_commit_store(tcg_env);
    }

    gen_reg_writes(ctx);
#ifndef CONFIG_USER_ONLY
    gen_greg_writes(ctx);
    gen_sreg_writes(ctx);
#endif
    gen_pred_writes(ctx);
    if (ctx->pkt.pkt_has_hvx) {
        gen_commit_hvx(ctx);
    }
    if (ctx->pkt.pkt_has_hlx) {
        gen_commit_hlx(ctx);
    }
    if (ctx->pkt.pkt_has_hmx) {
        gen_commit_hmx(ctx);
    }
#ifndef CONFIG_USER_ONLY
    update_pmu_counters(ctx);
#endif

    if (ctx->pkt.vhist_insn != NULL) {
        ctx->pre_commit = false;
        ctx->insn = ctx->pkt.vhist_insn;
        ctx->pkt.vhist_insn->generate(ctx);
    }

#ifndef CONFIG_USER_ONLY
    check_imprecise_exception(ctx);
#endif

    if (ctx->pkt_ends_tb || ctx->base.is_jmp == DISAS_NORETURN) {
        gen_end_tb(ctx);
    }
}

static void decode_and_translate_packet(CPUHexagonState *env, DisasContext *ctx)
{
    uint32_t words[PACKET_WORDS_MAX];
    int nwords, words_read;
    int i;

    nwords = read_packet_words(env, ctx, words);
    if (!nwords) {
        gen_exception_decode_fail(ctx, 0, HEX_CAUSE_INVALID_PACKET);
        return;
    }

    words_read = decode_packet(ctx, nwords, words, &ctx->pkt, false);
    if (words_read > 0) {
        ctx->pkt.pc = ctx->base.pc_next;

        clear_pkt_ctx(ctx);
        analyze_packet(ctx);

        if (pkt_has_hvx_write_conflict(ctx)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "multiple HVX register writes at PC 0x" TARGET_FMT_lx
                          "\n", ctx->pkt.pc);
        }

        if (pkt_has_write_conflict(ctx)) {
            gen_exception_decode_fail(ctx, words_read,
                                      HEX_CAUSE_REG_WRITE_CONFLICT);
            return;
        }
#ifndef CONFIG_USER_ONLY
        if (check_for_attrib(&ctx->pkt, A_PRIV) &&
            ctx->cpu_mode != HEX_CPU_MODE_MONITOR) {
            hex_gen_exception_end_tb(ctx, HEX_CAUSE_PRIV_USER_NO_SINSN);
            ctx->base.pc_next += ctx->pkt.encod_pkt_size_in_bytes;
            return;
        }
        if (check_for_attrib(&ctx->pkt, A_GUEST) &&
            ctx->cpu_mode == HEX_CPU_MODE_USER) {
            hex_gen_exception_end_tb(ctx, HEX_CAUSE_PRIV_USER_NO_GINSN);
            ctx->base.pc_next += ctx->pkt.encod_pkt_size_in_bytes;
            return;
        }
#endif
        gen_start_packet(ctx);
        if (ctx->pkt.pkt_has_hlx) {
            /* Run .tmp loads first and stores last. */
            for (int pass = 0; pass < 3; pass++) {
                for (i = 0; i < ctx->pkt.num_insns; i++) {
                    Insn *insn = &ctx->pkt.insn[i];
                    bool hlx = GET_ATTRIB(insn->opcode, A_HLX);
                    bool tmp = GET_ATTRIB(insn->opcode, A_HLX_TMP);
                    bool store = !tmp && hlx &&
                                 GET_ATTRIB(insn->opcode, A_STORE);
                    if (pass != (tmp ? 0 : store ? 2 : 1)) {
                        continue;
                    }
                    ctx->insn = insn;
                    if (insn->hlx_new_zero) {
                        gen_hlx_new_zero(insn);
                    }
                    if (hlx && trace_event_get_state_backends(
                            TRACE_HEXAGON_HLX_OP)) {
                        gen_helper_hlx_trace_op(tcg_env,
                            tcg_constant_i32(insn->opcode));
                    }
                    gen_insn(ctx);
                }
            }
        } else {
            for (i = 0; i < ctx->pkt.num_insns; i++) {
                ctx->insn = &ctx->pkt.insn[i];
                gen_insn(ctx);
            }
        }
        gen_commit_packet(ctx);
        ctx->base.pc_next += ctx->pkt.encod_pkt_size_in_bytes;
    } else {
        gen_exception_decode_fail(ctx, nwords, HEX_CAUSE_INVALID_PACKET);
    }
}

static void hexagon_tr_init_disas_context(DisasContextBase *dcbase,
                                          CPUState *cs)
{
    DisasContext *ctx = container_of(dcbase, DisasContext, base);
    HexagonCPU *hex_cpu = env_archcpu(cpu_env(cs));
    uint32_t hex_flags = dcbase->tb->flags;

    ctx->mem_idx = FIELD_EX32(hex_flags, TB_FLAGS, MMU_INDEX);
#ifndef CONFIG_USER_ONLY
    ctx->hlx_coproc_enabled = hex_cpu->hlx != NULL &&
                              hex_cpu->hlx->contexts_bitmap != 0;
    ctx->hlx_check_emitted = false;
#endif
    ctx->branch_cond = TCG_COND_NEVER;
    ctx->is_tight_loop = FIELD_EX32(hex_flags, TB_FLAGS, IS_TIGHT_LOOP);
    ctx->short_circuit = hex_cpu->cfg.short_circuit;
    ctx->hex_def = HEXAGON_CPU_GET_CLASS(hex_cpu)->hex_def;
    ctx->ieee_fp_extension = hex_cpu->cfg.ieee_fp_extension;
#ifndef CONFIG_USER_ONLY
    ctx->hvx_coproc_enabled =
        FIELD_EX32(hex_flags, TB_FLAGS, HVX_COPROC_ENABLED);
    ctx->hvx_check_emitted = false;
    ctx->pmu_enabled = FIELD_EX32(hex_flags, TB_FLAGS, PMU_ENABLED);
    memset(&ctx->pmu_pend, 0, sizeof(ctx->pmu_pend));
    ctx->cpu_mode = FIELD_EX32(hex_flags, TB_FLAGS, CPU_MODE);
    ctx->ss_active = FIELD_EX32(hex_flags, TB_FLAGS, SS_ACTIVE);
    if (ctx->ss_active) {
        /* Step one packet, and let endloop0 branch within the packet */
        ctx->base.max_insns = 1;
        ctx->is_tight_loop = false;
    }
    ctx->hmx_coproc_enabled =
        FIELD_EX32(hex_flags, TB_FLAGS, HMX_COPROC_ENABLED);
    ctx->hmx_check_emitted = false;
#endif
}

static void hexagon_tr_tb_start(DisasContextBase *db, CPUState *cpu)
{
}

static void hexagon_tr_insn_start(DisasContextBase *dcbase, CPUState *cpu)
{
    DisasContext *ctx = container_of(dcbase, DisasContext, base);

    tcg_gen_insn_start(ctx->base.pc_next, 0, 0);
}

static bool pkt_crosses_page(CPUHexagonState *env, DisasContext *ctx)
{
    target_ulong page_start = ctx->base.pc_first & TARGET_PAGE_MASK;
    bool found_end = false;
    int nwords;

    for (nwords = 0; !found_end && nwords < PACKET_WORDS_MAX; nwords++) {
        /* Look ahead only on this page; a fault must not discard this TB. */
        if (ctx->base.pc_next + nwords * sizeof(uint32_t) - page_start >=
            TARGET_PAGE_SIZE) {
            return true;
        }
        uint32_t word = translator_ldl_end(env, &ctx->base,
                                           ctx->base.pc_next
                                           + nwords * sizeof(uint32_t),
                                           MO_LE);
        found_end = is_packet_end(word);
    }
    uint32_t next_ptr =  ctx->base.pc_next + nwords * sizeof(uint32_t);
    return found_end && next_ptr - page_start >= TARGET_PAGE_SIZE;
}

static void hexagon_tr_translate_packet(DisasContextBase *dcbase, CPUState *cpu)
{
    DisasContext *ctx = container_of(dcbase, DisasContext, base);
    CPUHexagonState *env = cpu_env(cpu);

    decode_and_translate_packet(env, ctx);

    if (ctx->base.is_jmp == DISAS_NEXT) {
        target_ulong page_start = ctx->base.pc_first & TARGET_PAGE_MASK;
        target_ulong bytes_max = PACKET_WORDS_MAX * sizeof(target_ulong);

        if (ctx->base.pc_next - page_start >= TARGET_PAGE_SIZE ||
            (ctx->base.pc_next - page_start >= TARGET_PAGE_SIZE - bytes_max &&
             pkt_crosses_page(env, ctx))) {
            ctx->base.is_jmp = DISAS_TOO_MANY;
        }

        /*
         * The CPU log is used to compare against LLDB single stepping,
         * so end the TLB after every packet.
         */
        HexagonCPU *hex_cpu = env_archcpu(env);
        if (hex_cpu->cfg.lldb_compat && qemu_loglevel_mask(CPU_LOG_TB_CPU)) {
            ctx->base.is_jmp = DISAS_TOO_MANY;
        }
    }
}

static void hexagon_tr_tb_stop(DisasContextBase *dcbase, CPUState *cpu)
{
    DisasContext *ctx = container_of(dcbase, DisasContext, base);

    switch (ctx->base.is_jmp) {
    case DISAS_TOO_MANY:
#ifndef CONFIG_USER_ONLY
        gen_pmu_flush(ctx);
#endif
        tcg_gen_movi_tl(hex_gpr[HEX_REG_PC], ctx->base.pc_next);
#ifndef CONFIG_USER_ONLY
        if (ctx->ss_active) {
            gen_singlestep_exception(ctx);
            break;
        }
#endif
        tcg_gen_exit_tb(NULL, 0);
        break;
    case DISAS_NORETURN:
        break;
    default:
        g_assert_not_reached();
    }
}

static const TranslatorOps hexagon_tr_ops = {
    .init_disas_context = hexagon_tr_init_disas_context,
    .tb_start           = hexagon_tr_tb_start,
    .insn_start         = hexagon_tr_insn_start,
    .translate_insn     = hexagon_tr_translate_packet,
    .tb_stop            = hexagon_tr_tb_stop,
};

void hexagon_translate_code(CPUState *cs, TranslationBlock *tb,
                            int *max_insns, vaddr pc, void *host_pc)
{
    DisasContext ctx;

    translator_loop(cs, tb, max_insns, pc, host_pc,
                    &hexagon_tr_ops, &ctx.base,
                    TCG_TYPE_VA);
}

#define NAME_LEN               64
static char store_addr_names[STORES_MAX][NAME_LEN];
static char store_width_names[STORES_MAX][NAME_LEN];
static char store_val32_names[STORES_MAX][NAME_LEN];
static char store_val64_names[STORES_MAX][NAME_LEN];
static char vstore_addr_names[VSTORES_MAX][NAME_LEN];
static char vstore_size_names[VSTORES_MAX][NAME_LEN];
static char vstore_pending_names[VSTORES_MAX][NAME_LEN];

#ifndef CONFIG_USER_ONLY
#define PMU_TALLY_NAME(f) "pmu_" #f,
static const char * const pmu_tally_names[NUM_PMU_TALLIES] = {
    HEX_PMU_TALLIES(PMU_TALLY_NAME)
};
#undef PMU_TALLY_NAME
#endif

void hexagon_translate_init(void)
{
    int i;

    opcode_init();

#ifndef CONFIG_USER_ONLY
    hex_hvx_ptr = tcg_global_mem_new_ptr(tcg_env,
        offsetof(CPUHexagonState, hvx), "hvx");
    for (i = 0; i < NUM_GREGS; i++) {
            hex_greg[i] = tcg_global_mem_new_i32(tcg_env,
                offsetof(CPUHexagonState, greg[i]),
                hexagon_gregnames[i]);
    }
    for (i = 0; i < NUM_SREGS; i++) {
        if (i < HEX_SREG_GLB_START && i != HEX_SREG_IMASK) {
            hex_t_sreg[i] = tcg_global_mem_new_i32(tcg_env,
                offsetof(CPUHexagonState, t_sreg[i]),
                hexagon_sregnames[i]);
        }
    }
    for (i = 0; i < NUM_PMU_TALLIES; i++) {
        hex_pmu_tally[i] = tcg_global_mem_new_i32(tcg_env,
            offsetof(CPUHexagonState, pmu_tally.tally[i]),
            pmu_tally_names[i]);
    }
#endif
    for (i = 0; i < TOTAL_PER_THREAD_REGS; i++) {
        hex_gpr[i] = tcg_global_mem_new(tcg_env,
            offsetof(CPUHexagonState, gpr[i]),
            hexagon_regnames[i]);
    }
    hex_new_value_usr = tcg_global_mem_new(tcg_env,
        offsetof(CPUHexagonState, new_value_usr), "new_value_usr");
    hex_cfi_active = tcg_global_mem_new_i32(tcg_env,
        offsetof(CPUHexagonState, cfi_active), "cfi_active");
    hex_cfi_active_log = tcg_global_mem_new_i32(tcg_env,
        offsetof(CPUHexagonState, cfi_active_log), "cfi_active_log");
    hex_cfi_updated = tcg_global_mem_new_i32(tcg_env,
        offsetof(CPUHexagonState, cfi_updated), "cfi_updated");

    for (i = 0; i < NUM_PREGS; i++) {
        hex_pred[i] = tcg_global_mem_new(tcg_env,
            offsetof(CPUHexagonState, pred[i]),
            hexagon_prednames[i]);
    }
    hex_slot_cancelled = tcg_global_mem_new(tcg_env,
        offsetof(CPUHexagonState, slot_cancelled), "slot_cancelled");
    hex_llsc_addr = tcg_global_mem_new(tcg_env,
        offsetof(CPUHexagonState, llsc_addr), "llsc_addr");
    hex_llsc_val = tcg_global_mem_new(tcg_env,
        offsetof(CPUHexagonState, llsc_val), "llsc_val");
    hex_llsc_val_i64 = tcg_global_mem_new_i64(tcg_env,
        offsetof(CPUHexagonState, llsc_val_i64), "llsc_val_i64");
    hex_cause_code = tcg_global_mem_new_i32(tcg_env,
        offsetof(CPUHexagonState, cause_code), "cause_code");
#ifndef CONFIG_USER_ONLY
    hex_imprecise_exception = tcg_global_mem_new(tcg_env,
        offsetof(CPUHexagonState, imprecise_exception), "imprecise_exception");
#endif

    for (i = 0; i < STORES_MAX; i++) {
        snprintf(store_addr_names[i], NAME_LEN, "store_addr_%d", i);
        hex_store_addr[i] = tcg_global_mem_new(tcg_env,
            offsetof(CPUHexagonState, mem_log_stores[i].va),
            store_addr_names[i]);

        snprintf(store_width_names[i], NAME_LEN, "store_width_%d", i);
        hex_store_width[i] = tcg_global_mem_new_i32(tcg_env,
            offsetof(CPUHexagonState, mem_log_stores[i].width),
            store_width_names[i]);

        snprintf(store_val32_names[i], NAME_LEN, "store_val32_%d", i);
        hex_store_val32[i] = tcg_global_mem_new(tcg_env,
            offsetof(CPUHexagonState, mem_log_stores[i].data32),
            store_val32_names[i]);

        snprintf(store_val64_names[i], NAME_LEN, "store_val64_%d", i);
        hex_store_val64[i] = tcg_global_mem_new_i64(tcg_env,
            offsetof(CPUHexagonState, mem_log_stores[i].data64),
            store_val64_names[i]);
    }
    for (i = 0; i < VSTORES_MAX; i++) {
        snprintf(vstore_addr_names[i], NAME_LEN, "vstore_addr_%d", i);
        hex_vstore_addr[i] = tcg_global_mem_new(tcg_env,
            offsetof(CPUHexagonState, vstore[i].va),
            vstore_addr_names[i]);

        snprintf(vstore_size_names[i], NAME_LEN, "vstore_size_%d", i);
        hex_vstore_size[i] = tcg_global_mem_new(tcg_env,
            offsetof(CPUHexagonState, vstore[i].size),
            vstore_size_names[i]);

        snprintf(vstore_pending_names[i], NAME_LEN, "vstore_pending_%d", i);
        hex_vstore_pending[i] = tcg_global_mem_new(tcg_env,
            offsetof(CPUHexagonState, vstore_pending[i]),
            vstore_pending_names[i]);
    }
}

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

#ifndef HEXAGON_CPU_H
#define HEXAGON_CPU_H

typedef struct HexagonHLXContext HexagonHLXContext;

#ifdef CONFIG_USER_ONLY
/* linux-user embeds an HLX context and needs the full type. */
#include "hw/hexagon/hexagon_hlx.h"
#endif

#include "fpu/softfloat-types.h"

#ifndef CONFIG_USER_ONLY
#define NUM_GREGS 32
#define GREG_WRITES_MAX 2
#define NUM_SREGS 121
#define SREG_WRITES_MAX 2
#endif

typedef struct HexagonTLBState HexagonTLBState;
typedef struct HexagonGlobalRegState HexagonGlobalRegState;
typedef struct HexagonHVXContextState HexagonHVXContextState;
typedef struct HexagonHLXState HexagonHLXState;
typedef struct HexagonHMXContextState HexagonHMXContextState;
typedef struct HexagonPMUState HexagonPMUState;

#include "cpu-qom.h"
#include "exec/cpu-common.h"
#include "exec/target_long.h"
#include "hex_regs.h"
#include "hlx/hlx.h"
#include "mmvec/mmvec.h"
#include "hmx_config.h"
#include "hmx_state.h"
#include "hw/core/registerfields.h"
#include "qemu/bitmap.h"

#include "target/hexagon/reg_fields.h"
#include "hw/intc/hex-l2vic.h"

#define NUM_PREGS 4
#define TOTAL_PER_THREAD_REGS 64

#define SLOTS_MAX 4
#define STORES_MAX 2
#define REG_WRITES_MAX 32
#define PRED_WRITES_MAX 5                   /* 4 insns + endloop */
#define VSTORES_MAX 2
#define HVX_CONTEXTS_MAX 8
#define MAX_TLB_ENTRIES 1024
#define THREADS_MAX 16

#define CPU_RESOLVING_TYPE TYPE_HEXAGON_CPU
#ifndef CONFIG_USER_ONLY
#define CPU_INTERRUPT_SWI      CPU_INTERRUPT_TGT_INT_0
#define CPU_INTERRUPT_K0_UNLOCK CPU_INTERRUPT_TGT_INT_1
#define CPU_INTERRUPT_TLB_UNLOCK CPU_INTERRUPT_TGT_INT_2
#define CPU_INTERRUPT_NMI CPU_INTERRUPT_TGT_EXT_0

#define HEX_CPU_MODE_USER    1
#define HEX_CPU_MODE_GUEST   2
#define HEX_CPU_MODE_MONITOR 3

#define HEX_EXE_MODE_OFF     1
#define HEX_EXE_MODE_RUN     2
#define HEX_EXE_MODE_WAIT    3
#define HEX_EXE_MODE_DEBUG   4
#endif

#define MMU_USER_IDX         0
#ifndef CONFIG_USER_ONLY
#define MMU_GUEST_IDX        1
#define MMU_KERNEL_IDX       2

/*
 * TLB entry match is by ASID and global bit, neither of which is encoded in
 * mmu_idx, so a JTLB change has to be flushed out of every mmu_idx.
 */
#define MMU_IDX_ALL          ((1 << MMU_USER_IDX) | \
                              (1 << MMU_GUEST_IDX) | \
                              (1 << MMU_KERNEL_IDX))

typedef enum {
    HEX_LOCK_UNLOCKED       = 0,
    HEX_LOCK_WAITING        = 1,
    HEX_LOCK_OWNER          = 2,
    HEX_LOCK_QUEUED        = 3
} hex_lock_state_t;
#endif


#define HEXAGON_CPU_IRQ_0 0
#define HEXAGON_CPU_IRQ_1 1
#define HEXAGON_CPU_IRQ_2 2
#define HEXAGON_CPU_IRQ_3 3
#define HEXAGON_CPU_IRQ_4 4
#define HEXAGON_CPU_IRQ_5 5
#define HEXAGON_CPU_IRQ_6 6
#define HEXAGON_CPU_IRQ_7 7

typedef struct {
    target_ulong va;
    uint32_t width;
    uint32_t data32;
    uint64_t data64;
} MemLog;

typedef struct {
    target_ulong va;
    int size;
    DECLARE_BITMAP(mask, sizeof_field(MMVector, ub)) QEMU_ALIGNED(16);
    MMVector data QEMU_ALIGNED(16);
} VStoreLog;

#define EXEC_STATUS_OK          0x0000
#define EXEC_STATUS_STOP        0x0002
#define EXEC_STATUS_REPLAY      0x0010
#define EXEC_STATUS_LOCKED      0x0020
#define EXEC_STATUS_EXCEPTION   0x0100


#define EXCEPTION_DETECTED      (env->status & EXEC_STATUS_EXCEPTION)
#define REPLAY_DETECTED         (env->status & EXEC_STATUS_REPLAY)
#define CLEAR_EXCEPTION         (env->status &= (~EXEC_STATUS_EXCEPTION))
#define SET_EXCEPTION           (env->status |= EXEC_STATUS_EXCEPTION)

/* Maximum number of vector temps in a packet */
#define VECTOR_TEMPS_MAX            4

typedef struct HexagonHVXContext {
    MMVector VRegs[NUM_VREGS];
    MMQReg QRegs[NUM_QREGS];
} QEMU_ALIGNED(16) HexagonHVXContext;

#ifndef CONFIG_USER_ONLY
/*
 * Per-vCPU PMU tallies. Translated code addresses these directly (see the
 * hex_pmu_tally TCG globals in translate.c), so they can't live in the
 * "hexagon-pmu" QOM device, which holds the guest-configurable state shared
 * by all threads. See hexagon_get_pmu_counter() in cpu_helper.c for how the
 * two combine.
 *
 * Each tally is a named field and also an element of the tally[] array,
 * so that code can address them by name or loop over all of them.  To add
 * one, add it to HEX_PMU_TALLIES.
 */
#define HEX_PMU_TALLIES(X) \
    X(num_packets) \
    X(xe_packets) \
    X(committed_loads) \
    X(committed_stores) \
    X(committed_memops) \
    X(hvx_packets) \
    X(hvx_pipe_alu) \
    X(hvx_pipe_mpy) \
    X(hvx_pipe_shift) \
    X(hvx_pipe_perm) \
    X(hlx_packets) \
    X(hlx_slot_alu) \
    X(hlx_slot_shift) \
    X(hlx_slot_mpy) \
    X(hlx_slot_ld) \
    X(hlx_slot_st)

#define HEX_PMU_TALLY_FIELD(f) uint32_t f;
#define NUM_PMU_TALLIES \
    (sizeof(struct { HEX_PMU_TALLIES(HEX_PMU_TALLY_FIELD) }) / sizeof(uint32_t))

typedef union PMUTallies {
    struct {
        HEX_PMU_TALLIES(HEX_PMU_TALLY_FIELD)
    };
    uint32_t tally[NUM_PMU_TALLIES];
} PMUTallies;

/* The index in PMUTallies.tally[] of the tally named @f */
#define PMU_TALLY_INDEX(f) (offsetof(PMUTallies, f) / sizeof(uint32_t))
#endif

typedef struct CPUArchState {
    target_ulong gpr[TOTAL_PER_THREAD_REGS];
    target_ulong pred[NUM_PREGS];
    uint32_t cause_code;
    uint32_t cfi_active;
    uint32_t cfi_active_log;
    uint32_t cfi_updated;

    /* For comparing with LLDB on target - see adjust_stack_ptrs function */
    target_ulong last_pc_dumped;
    target_ulong stack_start;

    uint8_t slot_cancelled;

#ifndef CONFIG_USER_ONLY
    /* Some system registers are per thread and some are global. */
    uint32_t t_sreg[NUM_SREGS];

    uint32_t greg[NUM_GREGS];

    /* This alias of CPUState.cpu_index is used by imported sources: */
    uint32_t threadId;
    hex_lock_state_t tlb_lock_state;
    hex_lock_state_t k0_lock_state;
    uint32_t tlb_lock_count;
    uint32_t k0_lock_count;

    PMUTallies pmu_tally;
#endif
    uint32_t imprecise_exception;
    target_ulong new_value_usr;

    MemLog mem_log_stores[STORES_MAX];

    float_status fp_status;
    float_status hvx_fp_status;

    target_ulong llsc_addr;
    target_ulong llsc_val;
    uint64_t     llsc_val_i64;

#ifdef CONFIG_USER_ONLY
    HexagonHVXContext hvx_ctx;
#else
    HexagonHVXContext *hvx;
#endif

    MMVector future_VRegs[VECTOR_TEMPS_MAX] QEMU_ALIGNED(16);
    MMVector tmp_VRegs[VECTOR_TEMPS_MAX] QEMU_ALIGNED(16);

    MMQReg future_QRegs[NUM_QREGS] QEMU_ALIGNED(16);

    /* Active HLX context, or NULL when disabled or unavailable. */
    HexagonHLXContext *hlx_ctx;

#ifdef CONFIG_USER_ONLY
    HexagonHLXContext hlx_user_ctx;
#endif

    HLXVector future_LRegs[NUM_LREGS] QEMU_ALIGNED(16);
    HLXVector tmp_LRegs[NUM_LREGS] QEMU_ALIGNED(16);
    /* Pending HLX store. */
    HLXVector hlx_store_data QEMU_ALIGNED(16);
    target_ulong hlx_store_va;
    bool hlx_store_pending;

    /* Temporaries used within instructions */
    MMVectorPair VuuV QEMU_ALIGNED(16);
    MMVectorPair VvvV QEMU_ALIGNED(16);
    MMVectorPair VxxV QEMU_ALIGNED(16);
    MMVector     vtmp QEMU_ALIGNED(16);
    MMQReg       qtmp QEMU_ALIGNED(16);

    VStoreLog vstore[VSTORES_MAX];
    target_ulong vstore_pending[VSTORES_MAX];
    bool vtcm_pending;
    VTCMStoreLog vtcm_log;

    HmxState *hmx_state;
} CPUHexagonState;

typedef struct HexagonCPUClass {
    CPUClass parent_class;

    DeviceRealize parent_realize;
    ResettablePhases parent_phases;

    const HexagonCPUDef *hex_def;
} HexagonCPUClass;

#include "cpu_bits.h"

struct ArchCPU {
    CPUState parent_obj;

    CPUHexagonState env;
    HexagonCPUConfig cfg;
#ifndef CONFIG_USER_ONLY
    HexagonHVXContextState *hvx_ctx[HVX_CONTEXTS_MAX];
    HexagonHMXContextState *hmx_ctx;
    HexagonTLBState *tlb;
    uint32_t boot_addr;
    HexagonGlobalRegState *globalregs;
    uint32_t htid;
    HexL2VicInterface *l2vic;
    HexagonHLXState *hlx;
    HexagonPMUState *pmu;
#endif
    HmxState *hmx;
    HmxConfig hmx_cfg;
};

static inline HexagonHVXContext *hex_hvx(CPUHexagonState *env)
{
#ifdef CONFIG_USER_ONLY
    return &env->hvx_ctx;
#else
    return env->hvx;
#endif
}

FIELD(TB_FLAGS, IS_TIGHT_LOOP, 0, 1)
FIELD(TB_FLAGS, MMU_INDEX, 1, 3)
FIELD(TB_FLAGS, HVX_COPROC_ENABLED, 5, 1)
FIELD(TB_FLAGS, CPU_MODE, 6, 2)
FIELD(TB_FLAGS, SS_ACTIVE, 8, 1)
FIELD(TB_FLAGS, PMU_ENABLED, 9, 1)
FIELD(TB_FLAGS, HMX_COPROC_ENABLED, 15, 1)

G_NORETURN void hexagon_raise_exception_err(CPUHexagonState *env,
                                            uint32_t exception,
                                            uintptr_t pc);

#ifndef CONFIG_USER_ONLY
/*
 * @return true if the @a thread_env hardware thread is
 * not stopped.
 */
bool hexagon_thread_is_enabled(const CPUHexagonState *thread_env);
uint32_t hexagon_greg_read(const CPUHexagonState *env, uint32_t reg);
void hexagon_greg_write(CPUHexagonState *env, uint32_t reg, uint32_t val);
void hexagon_cpu_soft_reset(CPUHexagonState *env);
#endif

typedef HexagonCPU ArchCPU;

void hexagon_translate_init(void);
void hexagon_translate_code(CPUState *cs, TranslationBlock *tb,
                            int *max_insns, vaddr pc, void *host_pc);

#endif /* HEXAGON_CPU_H */

/*
 * Hexagon PMU definitions
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HEXAGON_TARGET_PMU_H
#define HEXAGON_TARGET_PMU_H

#include "hex_regs.h"

enum {
    PMU_NO_EVENT = 0x000,
};

#define HEX_PMU_IMPLEMENTED_EVENTS \
    DECL_PMU_EVENT(PMU_NO_EVENT,       0x000)

#define NUM_PMU_CTRS 12

/* An event id is 10 bits: PMUEVTCFG[7:0] and PMUCFG.MSBCNT[1:0]. */
#define PMU_NUM_EVENT_IDS 1024

/*
 * In both the sreg and the greg numbering, counters 4-7 precede counters 0-3.
 */
#define IS_PMU_CNT_SREG(REG) \
    (((REG) >= HEX_SREG_PMUCNT4 && (REG) <= HEX_SREG_PMUCNT3) || \
     ((REG) >= HEX_SREG_PMUCNT8 && (REG) <= HEX_SREG_PMUCNT11))
#define IS_PMU_CFG_SREG(REG) \
    ((REG) == HEX_SREG_PMUEVTCFG || (REG) == HEX_SREG_PMUEVTCFG1 || \
     (REG) == HEX_SREG_PMUEVTCFG2 || (REG) == HEX_SREG_PMUCFG || \
     (REG) == HEX_SREG_PMUSTID0 || (REG) == HEX_SREG_PMUSTID1 || \
     (REG) == HEX_SREG_PMUSTID2)
#define IS_PMU_SREG(REG) (IS_PMU_CNT_SREG(REG) || IS_PMU_CFG_SREG(REG))

#ifndef CONFIG_USER_ONLY
#define IS_PMU_GREG(REG) \
    (((REG) >= HEX_GREG_GPMUCNT4 && (REG) <= HEX_GREG_GPMUCNT7) || \
     ((REG) >= HEX_GREG_GPMUCNT0 && (REG) <= HEX_GREG_GPMUCNT3) || \
     ((REG) >= HEX_GREG_GPMUCNT8 && (REG) <= HEX_GREG_GPMUCNT9))

static inline unsigned int pmu_index_from_sreg(int reg)
{
    g_assert(IS_PMU_CNT_SREG(reg));
    if (reg >= HEX_SREG_PMUCNT8) {
        return 8 + reg - HEX_SREG_PMUCNT8;
    }
    if (reg >= HEX_SREG_PMUCNT0) {
        return reg - HEX_SREG_PMUCNT0;
    }
    return 4 + reg - HEX_SREG_PMUCNT4;
}

/* The first counter whose event is selected by this PMUEVTCFG register */
static inline unsigned int pmu_evtcfg_base(int reg)
{
    switch (reg) {
    case HEX_SREG_PMUEVTCFG:
        return 0;
    case HEX_SREG_PMUEVTCFG1:
        return 4;
    default:
        g_assert(reg == HEX_SREG_PMUEVTCFG2);
        return 8;
    }
}

/* Which PMUSTID register holds the STID match of this counter */
static inline unsigned int pmu_stid_index(int reg)
{
    switch (reg) {
    case HEX_SREG_PMUSTID0:
        return 0;
    case HEX_SREG_PMUSTID1:
        return 1;
    default:
        g_assert(reg == HEX_SREG_PMUSTID2);
        return 2;
    }
}

/*
 * Where PMUCFG holds the upper bits of counter @index's event.  The thread
 * mode field sits between the fields of the first eight counters and the
 * rest.
 */
static inline unsigned int pmu_cfg_msb_shift(unsigned int index)
{
    return index < 8 ? index * 2 : 21 + (index - 8) * 2;
}

static inline unsigned int pmu_index_from_greg(int reg)
{
    g_assert(IS_PMU_GREG(reg));
    if (reg >= HEX_GREG_GPMUCNT8) {
        return 8 + reg - HEX_GREG_GPMUCNT8;
    }
    if (reg >= HEX_GREG_GPMUCNT0) {
        return reg - HEX_GREG_GPMUCNT0;
    }
    return 4 + reg - HEX_GREG_GPMUCNT4;
}
#endif /* !CONFIG_USER_ONLY */

#endif /* HEXAGON_TARGET_PMU_H */

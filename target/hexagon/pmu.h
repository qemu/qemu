/*
 * Hexagon PMU definitions
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HEXAGON_TARGET_PMU_H
#define HEXAGON_TARGET_PMU_H

#define NUM_PMU_CTRS 12

/* An event id is 10 bits: PMUEVTCFG[7:0] and PMUCFG.MSBCNT[1:0]. */
#define PMU_NUM_EVENT_IDS 1024

#endif /* HEXAGON_TARGET_PMU_H */

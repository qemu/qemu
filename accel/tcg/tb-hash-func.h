/*
 * TranslationBlock hash functions, target independent.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ACCEL_TCG_TB_HASH_FUNC_H
#define ACCEL_TCG_TB_HASH_FUNC_H

#include "qemu/xxhash.h"

static inline
uint32_t tb_hash_func_xxhash(uint64_t phys_pc, uint64_t pc,
                             uint64_t flags, uint64_t flags2, uint32_t cflags)
{
    /* Fold the upper flag bits into the cflags slot. */
    return qemu_xxhash8(phys_pc, pc, flags2, flags, cflags ^ (flags >> 32));
}

#endif

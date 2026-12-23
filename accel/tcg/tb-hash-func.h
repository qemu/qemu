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
    /* Hash the upper flag bits separately, so they do not alias cflags. */
    return qemu_xxhash8(phys_pc, pc, flags2, flags, cflags)
           ^ qemu_xxhash2(flags >> 32);
}

#endif

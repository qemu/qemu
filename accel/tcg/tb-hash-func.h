/*
 * TranslationBlock hash functions, target independent.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ACCEL_TCG_TB_HASH_FUNC_H
#define ACCEL_TCG_TB_HASH_FUNC_H

#include "qemu/xxhash.h"
#include "crypto/aes-round.h"

static inline
uint32_t tb_hash_func_xxhash(uint64_t phys_pc, uint64_t pc,
                             uint64_t flags, uint64_t flags2, uint32_t cflags)
{
    /* Hash the upper flag bits separately, so they do not alias cflags. */
    return qemu_xxhash8(phys_pc, pc, flags2, flags, cflags)
           ^ qemu_xxhash2(flags >> 32);
}

/*
 * Fractional bits of pi (the Blowfish P-array),
 * used as round key by tb_hash_func_aes().
 */
#define TB_HASH_AES_K2_LO   0x243f6a8885a308d3ull
#define TB_HASH_AES_K2_HI   0x13198a2e03707344ull

/*
 * Mix the 288 bits of input with four AES rounds. The inputs are
 * injected as round keys (XORed between rounds); the last two rounds
 * diffuse the late inputs over the whole state, the constant only
 * breaks the symmetry between rounds. Not cryptographic.
 */
static inline
uint32_t tb_hash_func_aes(uint64_t phys_pc, uint64_t pc,
                          uint64_t flags, uint64_t flags2, uint32_t cflags)
{
    AESState s = { .d = { phys_pc, pc } };
    const AESState k0 = { .d = { flags, flags2 } };
    const AESState k1 = { .d = { cflags, 0 } };
    const AESState k2 = { .d = { TB_HASH_AES_K2_LO, TB_HASH_AES_K2_HI } };
    const AESState k3 = { };

    aesenc_SB_SR_MC_AK(&s, &s, &k0, HOST_BIG_ENDIAN);
    aesenc_SB_SR_MC_AK(&s, &s, &k1, HOST_BIG_ENDIAN);
    aesenc_SB_SR_MC_AK(&s, &s, &k2, HOST_BIG_ENDIAN);
    aesenc_SB_SR_MC_AK(&s, &s, &k3, HOST_BIG_ENDIAN);

    return s.w[0];
}

#endif

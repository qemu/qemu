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

#ifndef HEXAGON_MMVEC_MACROS_H
#define HEXAGON_MMVEC_MACROS_H

#include "qemu/host-utils.h"
#include "arch.h"
#include "mmvec/system_ext_mmvec.h"
#include "accel/tcg/getpc.h"
#include "accel/tcg/probe.h"
#include "mmvec/hvx_ieee_fp.h"
#include "mmvec/mmvec_qfloat.h"

#define fBFLOAT()
#define fCVI_VX_NO_TMP_LD()

#ifndef QEMU_GENERATE
#define VdV      (*(MMVector *restrict)(VdV_void))
#define VsV      (*(MMVector *restrict)(VsV_void))
#define VuV      (*(MMVector *restrict)(VuV_void))
#define VvV      (*(MMVector *restrict)(VvV_void))
#define VwV      (*(MMVector *restrict)(VwV_void))
#define VxV      (*(MMVector *restrict)(VxV_void))
#define VyV      (*(MMVector *restrict)(VyV_void))

#define VddV     (*(MMVectorPair *restrict)(VddV_void))
#define VuuV     (*(MMVectorPair *restrict)(VuuV_void))
#define VvvV     (*(MMVectorPair *restrict)(VvvV_void))
#define VxxV     (*(MMVectorPair *restrict)(VxxV_void))

#define QeV      (*(MMQReg *restrict)(QeV_void))
#define QdV      (*(MMQReg *restrict)(QdV_void))
#define QsV      (*(MMQReg *restrict)(QsV_void))
#define QtV      (*(MMQReg *restrict)(QtV_void))
#define QuV      (*(MMQReg *restrict)(QuV_void))
#define QvV      (*(MMQReg *restrict)(QvV_void))
#define QxV      (*(MMQReg *restrict)(QxV_void))
#endif

#define LOG_VTCM_BYTE(VA, MASK, VAL, IDX) \
    do { \
        hexagon_mmvec_set_byte(&env->vtcm_log.data, IDX, VAL); \
        if (MASK) { \
            set_bit((IDX), env->vtcm_log.mask); \
        } else { \
            clear_bit((IDX), env->vtcm_log.mask); \
        } \
        env->vtcm_log.va[IDX] = (VA); \
    } while (0)

#define fNOTQ(VAL) \
    ({ \
        MMQReg _ret;  \
        int _i_;  \
        for (_i_ = 0; _i_ < fVECSIZE() / 64; _i_++) { \
            _ret.ud[_i_] = ~VAL.ud[_i_]; \
        } \
        _ret;\
     })
#define fGETQBITS(REG, WIDTH, MASK, BITNO) \
    ((MASK) & (REG.w[(BITNO) >> 5] >> ((BITNO) & 0x1f)))
#define fGETQBIT(REG, BITNO) fGETQBITS(REG, 1, 1, BITNO)
#define fGENMASKW(QREG, IDX) \
    (((fGETQBIT(QREG, (IDX * 4 + 0)) ? 0xFF : 0x0) << 0)  | \
     ((fGETQBIT(QREG, (IDX * 4 + 1)) ? 0xFF : 0x0) << 8)  | \
     ((fGETQBIT(QREG, (IDX * 4 + 2)) ? 0xFF : 0x0) << 16) | \
     ((fGETQBIT(QREG, (IDX * 4 + 3)) ? 0xFF : 0x0) << 24))
#define fGETNIBBLE(IDX, SRC) (fSXTN(4, 8, (SRC >> (4 * IDX)) & 0xF))
#define fGETCRUMB(IDX, SRC) (fSXTN(2, 8, (SRC >> (2 * IDX)) & 0x3))
#define fGETCRUMB_SYMMETRIC(IDX, SRC) \
    ((fGETCRUMB(IDX, SRC) >= 0 ? (2 - fGETCRUMB(IDX, SRC)) \
                               : fGETCRUMB(IDX, SRC)))
#define fGENMASKH(QREG, IDX) \
    (((fGETQBIT(QREG, (IDX * 2 + 0)) ? 0xFF : 0x0) << 0) | \
     ((fGETQBIT(QREG, (IDX * 2 + 1)) ? 0xFF : 0x0) << 8))
#define fGETMASKW(VREG, QREG, IDX) (VREG.w[IDX] & fGENMASKW((QREG), IDX))
#define fGETMASKH(VREG, QREG, IDX) (VREG.h[IDX] & fGENMASKH((QREG), IDX))
#define fCONDMASK8(QREG, IDX, YESVAL, NOVAL) \
    (fGETQBIT(QREG, IDX) ? (YESVAL) : (NOVAL))
#define fCONDMASK16(QREG, IDX, YESVAL, NOVAL) \
    ((fGENMASKH(QREG, IDX) & (YESVAL)) | \
     (fGENMASKH(fNOTQ(QREG), IDX) & (NOVAL)))
#define fCONDMASK32(QREG, IDX, YESVAL, NOVAL) \
    ((fGENMASKW(QREG, IDX) & (YESVAL)) | \
     (fGENMASKW(fNOTQ(QREG), IDX) & (NOVAL)))
#define fSETQBITS(REG, WIDTH, MASK, BITNO, VAL) \
    do { \
        uint32_t __TMP = (VAL); \
        REG.w[(BITNO) >> 5] &= ~((MASK) << ((BITNO) & 0x1f)); \
        REG.w[(BITNO) >> 5] |= (((__TMP) & (MASK)) << ((BITNO) & 0x1f)); \
    } while (0)
#define fSETQBIT(REG, BITNO, VAL) fSETQBITS(REG, 1, 1, BITNO, VAL)
#define fVBYTES() (fVECSIZE())
#define fVALIGN(ADDR, LOG2_ALIGNMENT) (ADDR = ADDR & ~(LOG2_ALIGNMENT - 1))
#define fVLASTBYTE(ADDR, LOG2_ALIGNMENT) (ADDR = ADDR | (LOG2_ALIGNMENT - 1))
#define fVELEM(WIDTH) ((fVECSIZE() * 8) / WIDTH)
#define fVECLOGSIZE() (7)
#define fVECSIZE() (1 << fVECLOGSIZE())
#define fSWAPB(A, B) do { uint8_t tmp = A; A = B; B = tmp; } while (0)
#define fV_AL_CHECK(EA, MASK) \
    if ((EA) & (MASK)) { \
        warn("aligning misaligned vector. EA=%08x", (EA)); \
    }
#define fSCATTER_INIT(REGION_START, LENGTH, ELEMENT_SIZE) \
    mem_vector_scatter_init(env)
#define fGATHER_INIT(REGION_START, LENGTH, ELEMENT_SIZE) \
    mem_vector_gather_init(env)
#define fSCATTER_FINISH(OP)
#define fGATHER_FINISH()
#define fLOG_SCATTER_OP(SIZE) \
    do { \
        env->vtcm_log.op = true; \
        env->vtcm_log.op_size = SIZE; \
    } while (0)
#define fVLOG_VTCM_WORD_INCREMENT(EA, OFFSET, INC, IDX, ALIGNMENT, \
                                   OFFS_REG_END) \
    do { \
        int log_byte = 0; \
        target_ulong va = EA; \
        int in_region = (OFFSET) <= (OFFS_REG_END); \
        for (int i0 = 0; i0 < 4; i0++) { \
            log_byte = in_region; \
            LOG_VTCM_BYTE(va + i0, log_byte, \
                           hexagon_mmvec_get_byte(&(INC), 4 * IDX + i0), \
                          4 * IDX + i0); \
        } \
    } while (0)
#define fVLOG_VTCM_HALFWORD_INCREMENT(EA, OFFSET, INC, IDX, ALIGNMENT, \
                                       OFFS_REG_END) \
    do { \
        int log_byte = 0; \
        target_ulong va = EA; \
        int in_region = (OFFSET) <= (OFFS_REG_END); \
        for (int i0 = 0; i0 < 2; i0++) { \
            log_byte = in_region; \
            LOG_VTCM_BYTE(va + i0, log_byte, \
                           hexagon_mmvec_get_byte(&(INC), 2 * IDX + i0), \
                          2 * IDX + i0); \
        } \
    } while (0)

#define fVLOG_VTCM_HALFWORD_INCREMENT_DV(EA, OFFSET, INC, IDX, IDX2, IDX_H, \
                                         ALIGNMENT, OFFS_REG_END) \
    do { \
        int log_byte = 0; \
        target_ulong va = EA; \
        int in_region = (OFFSET) <= (OFFS_REG_END); \
        for (int i0 = 0; i0 < 2; i0++) { \
            log_byte = in_region; \
            LOG_VTCM_BYTE(va + i0, log_byte, \
                           hexagon_mmvec_get_byte(&(INC), 2 * IDX + i0), \
                          2 * IDX + i0); \
        } \
    } while (0)

/* NOTE - Will this always be tmp_VRegs[0]; */
#define GATHER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, ELEMENT_SIZE, \
                         BANK_IDX, QVAL) \
    do { \
        int i0; \
        target_ulong va = EA; \
        uintptr_t ra = GETPC(); \
        int log_byte = 0; \
        int in_region = (OFFSET) <= (OFFS_REG_END); \
        for (i0 = 0; i0 < ELEMENT_SIZE; i0++) { \
            uint8_t B = 0; \
            \
            log_byte = in_region && QVAL; \
            if (log_byte) { \
                B = cpu_ldub_data_ra(env, va + i0, ra); \
                hexagon_mmvec_set_byte(&env->tmp_VRegs[0], \
                                       ELEMENT_SIZE * IDX + i0, B); \
            } \
            LOG_VTCM_BYTE(va + i0, log_byte, B, ELEMENT_SIZE * IDX + i0); \
        } \
    } while (0)
#define fVLOG_VTCM_GATHER_WORD(EA, OFFSET, IDX, OFFS_REG_END) \
    do { \
        GATHER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 4, IDX, 1); \
    } while (0)
#define fVLOG_VTCM_GATHER_HALFWORD(EA, OFFSET, IDX, OFFS_REG_END) \
    do { \
        GATHER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 2, IDX, 1); \
    } while (0)
#define fVLOG_VTCM_GATHER_HALFWORD_DV(EA, OFFSET, IDX, IDX2, IDX_H, \
                                       OFFS_REG_END) \
    do { \
        GATHER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 2, \
                         (2 * IDX2 + IDX_H), 1); \
    } while (0)
#define fVLOG_VTCM_GATHER_WORDQ(EA, OFFSET, IDX, Q, OFFS_REG_END) \
    do { \
        GATHER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 4, IDX, \
                        fGETQBIT(QsV, 4 * IDX + i0)); \
    } while (0)
#define fVLOG_VTCM_GATHER_HALFWORDQ(EA, OFFSET, IDX, Q, OFFS_REG_END) \
    do { \
        GATHER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 2, IDX, \
                        fGETQBIT(QsV, 2 * IDX + i0)); \
    } while (0)
#define fVLOG_VTCM_GATHER_HALFWORDQ_DV(EA, OFFSET, IDX, IDX2, IDX_H, Q, \
                                        OFFS_REG_END) \
    do { \
        GATHER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 2, (2 * IDX2 + IDX_H), \
                        fGETQBIT(QsV, 2 * IDX + i0)); \
    } while (0)
#define SCATTER_OP_WRITE_TO_MEM(TYPE) \
    do { \
        ra = GETPC(); \
        for (int i = 0; i < VECTOR_SIZE_BYTE; i += sizeof(TYPE)) { \
            if (test_bit(i, env->vtcm_log.mask)) { \
                TYPE dst = 0; \
                TYPE inc = 0; \
                for (int j = 0; j < sizeof(TYPE); j++) { \
                    uint8_t val; \
                    val = cpu_ldub_data_ra(env, env->vtcm_log.va[i + j], ra); \
                    dst |= val << (8 * j); \
                    inc |= hexagon_mmvec_get_byte(&env->vtcm_log.data, j + i) \
                           << (8 * j); \
                    clear_bit(j + i, env->vtcm_log.mask); \
                    hexagon_mmvec_set_byte(&env->vtcm_log.data, j + i, 0); \
                } \
                dst += inc; \
                for (int j = 0; j < sizeof(TYPE); j++) { \
                    cpu_stb_data_ra(env, env->vtcm_log.va[i + j], \
                                    (dst >> (8 * j)) & 0xFF, ra); \
                } \
            } \
        } \
    } while (0)
#define SCATTER_OP_PROBE_MEM(TYPE, MMU_IDX, RETADDR) \
    do { \
        for (int i = 0; i < VECTOR_SIZE_BYTE; i += sizeof(TYPE)) { \
            if (test_bit(i, env->vtcm_log.mask)) { \
                for (int j = 0; j < sizeof(TYPE); j++) { \
                    probe_read(env, env->vtcm_log.va[i + j], 1, \
                               MMU_IDX, RETADDR); \
                    probe_write(env, env->vtcm_log.va[i + j], 1, \
                                MMU_IDX, RETADDR); \
                } \
            } \
        } \
    } while (0)
#define SCATTER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, ELEM_SIZE, \
                          BANK_IDX, QVAL, IN) \
    do { \
        int i0; \
        target_ulong va = EA; \
        int log_byte = 0; \
        int in_region = (OFFSET) <= (OFFS_REG_END); \
        for (i0 = 0; i0 < ELEM_SIZE; i0++) { \
            log_byte = in_region && QVAL; \
            LOG_VTCM_BYTE(va + i0, log_byte, \
                           hexagon_mmvec_get_byte(&(IN), \
                                                    ELEM_SIZE * IDX + i0), \
                          ELEM_SIZE * IDX + i0); \
        } \
    } while (0)
#define fVLOG_VTCM_HALFWORD(EA, OFFSET, IN, IDX, OFFS_REG_END) \
    do { \
        SCATTER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 2, IDX, 1, IN); \
    } while (0)
#define fVLOG_VTCM_WORD(EA, OFFSET, IN, IDX, OFFS_REG_END) \
    do { \
        SCATTER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 4, IDX, 1, IN); \
    } while (0)
#define fVLOG_VTCM_HALFWORDQ(EA, OFFSET, IN, IDX, Q, OFFS_REG_END) \
    do { \
        SCATTER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 2, IDX, \
                         fGETQBIT(QsV, 2 * IDX + i0), IN); \
    } while (0)
#define fVLOG_VTCM_WORDQ(EA, OFFSET, IN, IDX, Q, OFFS_REG_END) \
    do { \
        SCATTER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 4, IDX, \
                         fGETQBIT(QsV, 4 * IDX + i0), IN); \
    } while (0)
#define fVLOG_VTCM_HALFWORD_DV(EA, OFFSET, IN, IDX, IDX2, IDX_H, OFFS_REG_END) \
    do { \
        SCATTER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 2, \
                         (2 * IDX2 + IDX_H), 1, IN); \
    } while (0)
#define fVLOG_VTCM_HALFWORDQ_DV(EA, OFFSET, IN, IDX, Q, IDX2, IDX_H, \
                                 OFFS_REG_END) \
    do { \
        SCATTER_FUNCTION(EA, OFFSET, IDX, OFFS_REG_END, 2, (2 * IDX2 + IDX_H), \
                         fGETQBIT(QsV, 2 * IDX + i0), IN); \
    } while (0)
#define fSTORERELEASE(EA, TYPE) \
    do { \
        fV_AL_CHECK(EA, fVECSIZE() - 1); \
    } while (0)
#ifdef QEMU_GENERATE
#define fLOADMMV(EA, DST) gen_vreg_load(ctx, DST##_base, DST##_off, EA, true)
#endif
#ifdef QEMU_GENERATE
#define fLOADMMVU(EA, DST) gen_vreg_load(ctx, DST##_base, DST##_off, EA, false)
#endif
#ifdef QEMU_GENERATE
#define fSTOREMMV(EA, SRC) \
    gen_vreg_store(ctx, EA, SRC##_base, SRC##_off, insn->slot, true)
#endif
#ifdef QEMU_GENERATE
#define fSTOREMMVQ(EA, SRC, MASK) \
    gen_vreg_masked_store(ctx, EA, SRC##_base, SRC##_off, \
                          MASK##_base, MASK##_off, insn->slot, false)
#endif
#ifdef QEMU_GENERATE
#define fSTOREMMVNQ(EA, SRC, MASK) \
    gen_vreg_masked_store(ctx, EA, SRC##_base, SRC##_off, \
                          MASK##_base, MASK##_off, insn->slot, true)
#endif
#ifdef QEMU_GENERATE
#define fSTOREMMVU(EA, SRC) \
    gen_vreg_store(ctx, EA, SRC##_base, SRC##_off, insn->slot, false)
#endif
#define fVFOREACH(WIDTH, VAR) for (VAR = 0; VAR < fVELEM(WIDTH); VAR++)
#define fVARRAY_ELEMENT_ACCESS(ARRAY, TYPE, INDEX) \
    ARRAY.v[(INDEX) / (fVECSIZE() / (sizeof(ARRAY.v[0].TYPE[0])))] \
        .TYPE[(INDEX) % (fVECSIZE() / (sizeof(ARRAY.v[0].TYPE[0])))]

#define fVSATDW(U, V) fVSATW(((((long long)U) << 32) | fZXTN(32, 64, V)))
#define fVASL_SATHI(U, V) fVSATW(((U) << 1) | ((V) >> 31))
#define fVUADDSAT(WIDTH, U, V) \
    fVSATUN(WIDTH, fZXTN(WIDTH, 2 * WIDTH, U) + fZXTN(WIDTH, 2 * WIDTH, V))
#define fVSADDSAT(WIDTH, U, V) \
    fVSATN(WIDTH, fSXTN(WIDTH, 2 * WIDTH, U) + fSXTN(WIDTH, 2 * WIDTH, V))
#define fVUSUBSAT(WIDTH, U, V) \
    fVSATUN(WIDTH, fZXTN(WIDTH, 2 * WIDTH, U) - fZXTN(WIDTH, 2 * WIDTH, V))
/* Signed inputs, result saturated to the unsigned range */
#define fVUSADDSAT(WIDTH, U, V) \
    fVSATUN(WIDTH, fSXTN(WIDTH, 2 * WIDTH, U) + fSXTN(WIDTH, 2 * WIDTH, V))
#define fVUSSUBSAT(WIDTH, U, V) \
    fVSATUN(WIDTH, fSXTN(WIDTH, 2 * WIDTH, U) - fSXTN(WIDTH, 2 * WIDTH, V))
#define fVSSUBSAT(WIDTH, U, V) \
    fVSATN(WIDTH, fSXTN(WIDTH, 2 * WIDTH, U) - fSXTN(WIDTH, 2 * WIDTH, V))
#define fVAVGU(WIDTH, U, V) \
    ((fZXTN(WIDTH, 2 * WIDTH, U) + fZXTN(WIDTH, 2 * WIDTH, V)) >> 1)
#define fVAVGURND(WIDTH, U, V) \
    ((fZXTN(WIDTH, 2 * WIDTH, U) + fZXTN(WIDTH, 2 * WIDTH, V) + 1) >> 1)
#define fVNAVGU(WIDTH, U, V) \
    ((fZXTN(WIDTH, 2 * WIDTH, U) - fZXTN(WIDTH, 2 * WIDTH, V)) >> 1)
#define fVNAVGURNDSAT(WIDTH, U, V) \
    fVSATUN(WIDTH, ((fZXTN(WIDTH, 2 * WIDTH, U) - \
                     fZXTN(WIDTH, 2 * WIDTH, V) + 1) >> 1))
#define fVAVGS(WIDTH, U, V) \
    ((fSXTN(WIDTH, 2 * WIDTH, U) + fSXTN(WIDTH, 2 * WIDTH, V)) >> 1)
#define fVAVGSRND(WIDTH, U, V) \
    ((fSXTN(WIDTH, 2 * WIDTH, U) + fSXTN(WIDTH, 2 * WIDTH, V) + 1) >> 1)
#define fVNAVGS(WIDTH, U, V) \
    ((fSXTN(WIDTH, 2 * WIDTH, U) - fSXTN(WIDTH, 2 * WIDTH, V)) >> 1)
#define fVNAVGSRND(WIDTH, U, V) \
    ((fSXTN(WIDTH, 2 * WIDTH, U) - fSXTN(WIDTH, 2 * WIDTH, V) + 1) >> 1)
#define fVNAVGSRNDSAT(WIDTH, U, V) \
    fVSATN(WIDTH, ((fSXTN(WIDTH, 2 * WIDTH, U) - \
                    fSXTN(WIDTH, 2 * WIDTH, V) + 1) >> 1))
#define fVNOROUND(VAL, SHAMT) VAL
#define fVNOSAT(VAL) VAL
#define fVROUND(VAL, SHAMT) \
    ((VAL) + (((SHAMT) > 0) ? (1LL << ((SHAMT) - 1)) : 0))
#define fCARRY_FROM_ADD32(A, B, C) \
    (((fZXTN(32, 64, A) + fZXTN(32, 64, B) + C) >> 32) & 1)
#define fUARCH_NOTE_PUMP_4X()
#define fUARCH_NOTE_PUMP_2X()

#define IV1DEAD()

#define fGET10BIT(COE, VAL, POS) \
    do { \
        COE = (sextract32(VAL, 24 + 2 * POS, 2) << 8) | \
               extract32(VAL, POS * 8, 8); \
    } while (0) \
    ;

#define fCMPGT_SF(A, B) cmpgt_sf(A, B, &env->hvx_fp_status)
#define fCMPGT_HF(A, B) cmpgt_hf(A, B, &env->hvx_fp_status)
#define fCMPGT_BF(A, B) fCMPGT_SF((uint32_t)(A) << 16, (uint32_t)(B) << 16)
#define fCMPEQ_SF(A, B) cmpeq_sf(A, B, &env->hvx_fp_status)
#define fCMPEQ_HF(A, B) cmpeq_hf(A, B, &env->hvx_fp_status)

/*
 * qfloat extended-precision bits: {G,S}ET_VEXT access a vector element's
 * ext; f{G,S}ETQFEXT_BIT view that storage as one raw bit per source byte,
 * for the v{g,s}etqfext.
 */
#define GET_VEXT(VSRC, IDX, SIZE) get_extended_bits(&(VSRC), IDX, SIZE)
#define SET_VEXT(VDEST, IDX, SIZE, VAL) \
    set_extended_bits(&(VDEST), IDX, SIZE, VAL)
#define GET_VEXT_PAIR(VSRC, PAIR_IDX, IDX, SIZE) \
    get_extended_bits(&(VSRC).v[PAIR_IDX], IDX, SIZE)

#define fGETQFEXT_BIT(REG, BITNO) \
    (0x1 & ((REG).ext[(BITNO) / 4] >> ((BITNO) % 4)))
#define fSETQFEXT_BIT(REG, BITNO, VAL) \
    do { \
        uint32_t bitno_val = (VAL); \
        (REG).ext[(BITNO) / 4] &= ~(1 << ((BITNO) % 4)); \
        (REG).ext[(BITNO) / 4] |= (bitno_val & 1) << ((BITNO) % 4); \
    } while (0)

#define fPARSEHF(A) parse_hf(A)
#define fPARSESF(A) parse_sf_daz(A, is_daz_mode(env))
#define fPARSEQF_EXT(SIZE, A, IDX) \
    (qfloat_is_extended(env) ? \
     parse_extqf##SIZE((A).qf##SIZE[IDX], \
                       get_extended_bits(&(A), IDX, SIZE)) : \
     legacy_parse_qf##SIZE((A).qf##SIZE[IDX]))

#define fQF_VILOG2(TYPE, A, AEXT) qf_vilog2(TYPE, A, AEXT)

/*
 * Convert an FP8 element to the qf16 element (V).qf16[i].  FP8 is exactly
 * representable in hf, so go through that.  The one FP8 NaN becomes the
 * negative qf16 NaN.
 */
#define fCONVERT_F8_TO_QF16(V, A) \
    do { \
        if ((A) == F8_NAN) { \
            (V).qf16[i] = (int16_t)(extqf16_neg_nan >> 4); \
            set_extended_bits(&(V), i, 16, \
                              extqf16_neg_nan & EXT16_BITMASK); \
        } else { \
            unfloat u = fPARSEHF(f8_bias7_to_f16(A, &env->hvx_fp_status)); \
            INIT_UNFLOAT(v) \
            v.exp = E_MIN_EXTQF16; \
            v.sign = 1; \
            fQFADD(16, V, u, v); \
        } \
    } while (0)

#define fCONVERT_QF32_TO_SF(A, AEXT) \
    (qfloat_is_extended(env) ? \
     conv_sf_extqf32(A, AEXT, CVI_QFRND_MODE) : legacy_conv_sf_qf32(A))
#define fCONVERT_QF32_TO_HF(A, AEXT) \
    (qfloat_is_extended(env) ? \
     conv_hf_extqf32(A, AEXT, CVI_QFRND_MODE) : legacy_conv_hf_qf32(A))
#define fCONVERT_QF32_TO_BF(A, AEXT) conv_qf32_to_bf(A, AEXT, CVI_QFRND_MODE)
#define fCONVERT_QF16_TO_HF(A, AEXT) \
    (qfloat_is_extended(env) ? \
     conv_hf_extqf16(A, AEXT, CVI_QFRND_MODE) : legacy_conv_hf_qf16(A))

/*
 * Add/multiply two qfloat operands in the extended-precision "unfloat"
 * domain and round+pack the result back into V.qf{16,32}[i] / V's ext bits
 * at index i.
 */
#define fQFADD(SIZE, V, A, B) \
    do { \
        if (!qfloat_is_extended(env)) { \
            (V).qf##SIZE[i] = legacy_qf_add(SIZE, A, B); \
        } else if ((A).inf || (A).nan || (B).inf || (B).nan) { \
            uint64_t sig_36 = handle_infinity_nan_add((A), (B), \
                extqf##SIZE##_pos_nan, extqf##SIZE##_neg_nan, \
                extqf##SIZE##_pos_inf, extqf##SIZE##_neg_inf); \
            (V).qf##SIZE[i] = sig_36 >> 4; \
            set_extended_bits(&(V), i, SIZE, sig_36 & EXT##SIZE##_BITMASK); \
        } else { \
            FloatParts64 pa = qfloat_unfloat_parts(A); \
            FloatParts64 pb = qfloat_unfloat_parts(B); \
            float_status status = { 0 }; \
            int sub = pa.sign ^ pb.sign; \
            int rexp; \
            if ((A).exp > (B).exp) { \
                rexp = pa.cls == float_class_zero ? (B).exp : \
                       MAX(qfloat_leading_exp(A, pa) - sub, (B).exp); \
            } else { \
                rexp = pb.cls == float_class_zero ? (A).exp : \
                       MAX(qfloat_leading_exp(B, pb) - sub, (A).exp); \
            } \
            FloatParts64 pr = parts64_addsub(&pa, &pb, \
                                              &status, false); \
            uint64_t result = qfloat_round_ext_parts(SIZE, pr, rexp, \
                                                      (A).sign && (B).sign, \
                                                      CVI_QFRND_MODE); \
            (V).qf##SIZE[i] = (result >> (SIZE / 8)) & QF##SIZE##_BITMASK; \
            set_extended_bits(&(V), i, SIZE, result & EXT##SIZE##_BITMASK); \
        } \
    } while (0)

#define fQFMPY(SIZE, V, A, B) \
    do { \
        if (!qfloat_is_extended(env)) { \
            (V).qf##SIZE[i] = legacy_qf_mpy(SIZE, A, B); \
        } else if ((A).inf || (A).nan || (B).inf || (B).nan) { \
            uint64_t sig_36 = handle_infinity_nan_mpy((A), (B), \
                extqf##SIZE##_pos_nan, extqf##SIZE##_neg_nan, \
                extqf##SIZE##_pos_inf, extqf##SIZE##_neg_inf); \
            (V).qf##SIZE[i] = sig_36 >> 4; \
            set_extended_bits(&(V), i, SIZE, sig_36 & EXT##SIZE##_BITMASK); \
        } else { \
            FloatParts64 pa = qfloat_unfloat_parts(A); \
            FloatParts64 pb = qfloat_unfloat_parts(B); \
            float_status status = { 0 }; \
            int rexp = pa.cls == float_class_zero || \
                       pb.cls == float_class_zero ? \
                       E_MIN_EXTQF##SIZE : (A).exp + (B).exp; \
            bool defer = (A).sign ^ (B).sign ^ (A).parts.sign ^ \
                         (B).parts.sign ^ \
                         ((A).parts.sign && (B).parts.sign); \
            FloatParts64 pr = parts64_mul(&pa, &pb, &status); \
            uint64_t result = qfloat_round_ext_parts(SIZE, pr, rexp, \
                                                      defer, \
                                                      CVI_QFRND_MODE); \
            (V).qf##SIZE[i] = (result >> (SIZE / 8)) & QF##SIZE##_BITMASK; \
            set_extended_bits(&(V), i, SIZE, result & EXT##SIZE##_BITMASK); \
        } \
    } while (0)

#endif

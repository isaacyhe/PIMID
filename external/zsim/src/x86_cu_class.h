/** (1.14.20) x86-64 instruction classes for the compute unit class model.
 *
 * For each instruction of a translation block this assigns one cuclass::Class
 * (compute_unit.h) and one operand width (scalar, 128-bit, 256-bit), from the
 * x86 decoder's result (x86_decoder.h decodeOne) and the instruction's own
 * prefix bytes (the decoder keeps the mandatory prefix and VEX.L only as local
 * state, so they are read again here). A block's counts by (class, width) are
 * what the compute unit prices (alu_core.cpp).
 *
 * The classes are the compute unit's, not the micro-op profile's
 * (isa_profile.h): a shuffle and a packed-integer add share the VECALU profile
 * class, and the compute unit costs them apart. The rule per class:
 *
 *   int_alu  scalar integer add/sub/logic/compare/shift/lea/cmov/setcc, packed-integer
 *            add/compare/min/max/logic/shift/blend
 *   int_mul  imul/mul, pdep/pext, packed-integer multiply (pmullw, pmuludq, pmaddwd,
 *            pmaddubsw, pmulld, pmulhrsw)
 *   int_div  div/idiv
 *   fp_add   addss..vaddpd, subtract, min/max, compare (ucomiss, cmpps), round, x87
 *   fp_mul   mulss..vmulpd
 *   fp_fma   vfmadd/vfmsub/vfnmadd families, dpps/dppd
 *   fp_div   divss..vdivpd, sqrtss..vsqrtpd
 *   shuffle  the punpck and pack forms, pshufd/pshufb/shufps/palignr, the vperm forms, vinsert/vextract,
 *            pinsr/pextr, broadcast from a register
 *   convert  cvt* (int<->FP, single<->double), vcvtph2ps/vcvtps2ph, pmovsx/pmovzx
 *   move     mov, movaps/movups/movdqa/movdqu/movd/movq, push/pop, string moves,
 *            broadcast from memory
 *   branch   jcc, jmp, call, ret
 *   other    nop, fences, and every instruction the decoder does not classify
 *
 * Width: a scalar-form SSE/AVX operation (the F3/F2 forms of 0F 10/11/51/58/59/5A/5C-5F/C2,
 * cvtsi2ss..cvtss2si, comiss, movd/movq, the scalar FMA forms, roundss, pinsr/pextr) and every
 * GPR instruction are scalar; any other vector operation is 128-bit, or 256-bit with VEX.L.
 *
 * ASCII only. SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef X86_CU_CLASS_H_
#define X86_CU_CLASS_H_

#include <stdint.h>
#include <string.h>
#include "x86_decoder.h"
#include "compute_unit.h"

namespace x86cu {

using namespace x86dec;

/* The prefix state decodeOne keeps as locals. */
struct Pfx { bool p66, pF2, pF3, vex, vexL; };

static inline Pfx scanPrefix(const uint8_t* b, uint32_t len) {
    Pfx p;
    memset(&p, 0, sizeof(p));
    uint32_t i = 0;
    while (i < len) {   /* the legacy prefixes decodeOne skips */
        const uint8_t c = b[i];
        if (c == 0x66) { p.p66 = true; i++; }
        else if (c == 0xF2) { p.pF2 = true; i++; }
        else if (c == 0xF3) { p.pF3 = true; i++; }
        else if (c == 0xF0 || c == 0x67 || c == 0x2E || c == 0x36 || c == 0x3E ||
                 c == 0x26 || c == 0x64 || c == 0x65) { i++; }
        else break;
    }
    if (i < len && b[i] == 0xC5 && i + 1 < len) {            /* 2-byte VEX */
        const uint8_t v1 = b[i + 1];
        const int pp = v1 & 3;
        p.vex = true; p.vexL = ((v1 >> 2) & 1) != 0;
        p.p66 = (pp == 1); p.pF3 = (pp == 2); p.pF2 = (pp == 3);
    } else if (i < len && b[i] == 0xC4 && i + 2 < len) {     /* 3-byte VEX */
        const uint8_t v2 = b[i + 2];
        const int pp = v2 & 3;
        p.vex = true; p.vexL = ((v2 >> 2) & 1) != 0;
        p.p66 = (pp == 1); p.pF3 = (pp == 2); p.pF2 = (pp == 3);
    }
    return p;
}

static inline bool isXmm(uint16_t id) { return id >= SB_XMM_BASE && id < (uint16_t)(SB_XMM_BASE + 32); }

/* The class of a vector-ALU-class instruction (the decoder's C_VECALU), by opcode map and byte. */
static inline int vecAluClass(const Decoded& d) {
    const int map = d.dbgMapIdx;
    const uint8_t op = d.dbgOp;
    if (map == 1) {                                         /* 0F */
        switch (op) {
            case 0x5A: case 0x5B: case 0x2A: case 0x2C: case 0x2D: case 0xE6:
                return cuclass::CONVERT;
            case 0x2E: case 0x2F: case 0xC2: case 0x7C: case 0x7D: case 0xD0:
                return cuclass::FP_ADD;                     /* compares, horizontal add, addsub */
            case 0x60: case 0x61: case 0x62: case 0x63: case 0x67: case 0x68: case 0x69:
            case 0x6A: case 0x6B: case 0x6C: case 0x6D: case 0x70: case 0xC6: case 0x14: case 0x15:
                return cuclass::SHUFFLE;
            default:
                return cuclass::INT_ALU;
        }
    }
    if (map == 2) {                                         /* 0F 38 */
        switch (op) {
            case 0x00: case 0x0C: case 0x0D: case 0x16: case 0x36: case 0x2B:
                return cuclass::SHUFFLE;                    /* pshufb, vpermilps/pd, vpermps, vpermd, packusdw */
            case 0x04: case 0x0B: case 0x28: case 0x40:
                return cuclass::INT_MUL;                    /* pmaddubsw, pmulhrsw, pmuldq, pmulld */
            case 0x13:
                return cuclass::CONVERT;                    /* vcvtph2ps */
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35:
                return cuclass::CONVERT;                    /* pmovsx / pmovzx */
            case 0x18: case 0x19: case 0x1A: case 0x58: case 0x59: case 0x5A:
                return (d.mem == MEM_LOAD) ? cuclass::MOVE : cuclass::SHUFFLE;   /* broadcast */
            default:
                return cuclass::INT_ALU;
        }
    }
    if (map == 3) {                                         /* 0F 3A */
        switch (op) {
            case 0x00: case 0x01: case 0x04: case 0x05: case 0x06: case 0x0F: case 0x18: case 0x19:
            case 0x38: case 0x39: case 0x46: case 0x14: case 0x15: case 0x16: case 0x17:
            case 0x20: case 0x21: case 0x22:
                return cuclass::SHUFFLE;
            case 0x08: case 0x09: case 0x0A: case 0x0B:
                return cuclass::FP_ADD;                     /* round */
            case 0x40: case 0x41:
                return cuclass::FP_FMA;                     /* dpps, dppd */
            case 0x1D:
                return cuclass::CONVERT;                    /* vcvtps2ph */
            default:
                return cuclass::INT_ALU;
        }
    }
    return cuclass::INT_ALU;
}

/* Is this a scalar-form vector instruction (one element, whatever the register width)? */
static inline bool scalarForm(const Decoded& d, const Pfx& p) {
    const int map = d.dbgMapIdx;
    const uint8_t op = d.dbgOp;
    if (map == 1) {
        switch (op) {
            case 0x2A: case 0x2C: case 0x2D: case 0x2E: case 0x2F:   /* cvtsi2ss, cvt(t)ss2si, (u)comiss */
            case 0x6E: case 0x7E: case 0xD6:                         /* movd/movq */
            case 0x12: case 0x13: case 0x16: case 0x17:              /* movlps/movhps: 64 bits */
            case 0xC4: case 0xC5:                                    /* pinsrw/pextrw */
                return true;
            case 0x10: case 0x11: case 0x51: case 0x58: case 0x59: case 0x5A:
            case 0x5C: case 0x5D: case 0x5E: case 0x5F: case 0xC2:
                return p.pF3 || p.pF2;                               /* ss / sd forms */
            default:
                break;
        }
        /* a legacy MMX form (no 66 prefix, no VEX): 64-bit, one pass on any unit */
        if (!p.p66 && !p.vex && !p.pF2 && !p.pF3 &&
            ((op >= 0x60 && op <= 0x7F) || (op >= 0xD0 && op <= 0xFE))) return true;
        return false;
    }
    if (map == 2)   /* the scalar FMA forms: vfmadd132ss ... (low nibble 9, B, D, F) */
        return d.cls == C_FMA && ((op & 0xF) == 0x9 || (op & 0xF) == 0xB || (op & 0xF) == 0xD || (op & 0xF) == 0xF);
    if (map == 3)
        return op == 0x0A || op == 0x0B || (op >= 0x14 && op <= 0x17) || (op >= 0x20 && op <= 0x22);
    return false;
}

/* The class and width of one decoded instruction. */
static inline void classify1(const Decoded& d, const Pfx& p, int& cls, int& wcode) {
    switch (d.cls) {
        case C_ALU: case C_LEA:  cls = cuclass::INT_ALU; break;
        case C_MOV:              cls = (d.isPureMove || d.strKind) ? cuclass::MOVE : cuclass::INT_ALU; break;
        case C_IMUL:             cls = cuclass::INT_MUL; break;
        case C_IDIV:             cls = cuclass::INT_DIV; break;
        case C_FADD:             cls = cuclass::FP_ADD; break;
        case C_FMUL:             cls = d.vecInt ? cuclass::INT_MUL : cuclass::FP_MUL; break;
        case C_FDIV:             cls = cuclass::FP_DIV; break;
        case C_FMA:              cls = cuclass::FP_FMA; break;
        case C_VECMOV:           cls = d.isPureMove ? cuclass::MOVE : cuclass::INT_ALU; break;
        case C_VECALU:           cls = vecAluClass(d); break;
        case C_BRANCH:           cls = cuclass::BRANCH; break;
        default:                 cls = cuclass::OTHER; break;
    }
    wcode = cuclass::W_SCALAR;
    if ((isXmm(d.regId) || isXmm(d.rmRegId)) && !scalarForm(d, p))
        wcode = (p.vex && p.vexL) ? cuclass::W_256 : cuclass::W_128;
}

/* The census of one translation block: instruction k is bytes[k], lens[k]. */
static inline void classifyBlock(const uint8_t (*bytes)[16], const uint8_t* lens, uint32_t n,
                                 cuclass::Census& c) {
    memset(&c, 0, sizeof(c));
    for (uint32_t k = 0; k < n; k++) {
        Decoded d;
        decodeOne(bytes[k], lens[k], d);
        const Pfx p = scanPrefix(bytes[k], lens[k]);
        int cls = cuclass::OTHER, w = cuclass::W_SCALAR;
        classify1(d, p, cls, w);
        if (c.n[cls][w] != 0xFFFFu) c.n[cls][w]++;
    }
}

}  // namespace x86cu

#endif  // X86_CU_CLASS_H_

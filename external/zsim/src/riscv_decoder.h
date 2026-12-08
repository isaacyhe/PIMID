/** RISC-V RV64GC instruction decoder for QEMU-driven timing simulation.
 *
 * The plugin sees raw guest instruction bytes (QEMU/TCG provides nothing
 * decoded). This header turns them into the same DynUop form x86_decoder.h
 * produces for x86-64: source/destination scoreboard registers, a latency
 * class, functional-unit port masks and load/store markers, so the PE core
 * models (alu_core, in_order_core, ooo_core) and the host cores consume the
 * same internal instruction-class stream for a RISC-V workload as for an
 * x86-64 one.
 *
 * Scope: RV64GC -- I, M, A, F, D, C (compressed forms are expanded to their
 * 32-bit equivalents), Zicsr and Zifencei. Every instruction maps to one of
 * the classes below; an encoding that is not recognised is counted, printed
 * once per opcode and emitted as one generic ALU uop (never fatal), the same
 * approximation policy as the x86 decoder. The width-dependent forms (C.JAL,
 * C.FLW/C.FSW, OP-IMM-32, OP-32 and the 5-bit shifts) are the kXlen branches
 * below; kXlen is 64 here.
 *
 * Register numbering (the scoreboard indices in [1, REG_LAST)):
 *   x1..x31 -> 1..31            (x0 is SB_NONE: never a dependence)
 *   f0..f31 -> 96..127
 * The numbers are consistent and injective; the core models only need that.
 *
 * (1.14.16) The decoder assigns each instruction a profile class
 * (isa_profile.h) and tags its micro-op with it; the executing core replaces
 * the micro-op's latency, ports and occupancy with the entry of its own
 * profile (params/isa/rv64.yaml; the in-order core reads the SpacemiT X60
 * table, the out-of-order core the SiFive P550 table). A profile gives the
 * reference core's instruction timings only; core size is the run's
 * configuration. Loads and
 * stores keep UOP_LOAD/UOP_STORE and are timed by the cache model; an
 * atomic is a load followed by a store, a fence is UOP_FENCE.
 *
 * This header is included only by qemu_zsim_plugin.cpp (static linkage), so
 * there are no ODR or build-system concerns.
 *
 * ASCII only. SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef RISCV_DECODER_H_
#define RISCV_DECODER_H_

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <map>
#include <mutex>
#include <vector>
#include "core.h"
#include "decoder_simple.h"
#include "galloc.h"
#include "isa_profile.h"

namespace riscvdec {

/* (1.14.14) kXlen is the decoder's width: 64 here. The width-dependent forms
 * (C.JAL vs C.ADDIW, C.FLW/C.FSW vs C.LD/C.SD, OP-IMM-32/OP-32, the 5-bit
 * shifts) are the kXlen branches below; nothing else in the decoder
 * assumes a width. */
static const uint32_t kXlen = 64;

/* ---- Scoreboard register ids (all < REG_LAST == 512) ---- */
static const uint16_t SB_NONE     = 0;
static const uint16_t SB_GPR_BASE = 1;    /* x1..x31 -> 1..31 */
static const uint16_t SB_FPR_BASE = 96;   /* f0..f31 -> 96..127 */

static inline uint16_t gprId(uint32_t r) { return r == 0 ? SB_NONE : (uint16_t)(SB_GPR_BASE + (r & 31)); }
static inline uint16_t fprId(uint32_t r) { return (uint16_t)(SB_FPR_BASE + (r & 31)); }

/* ---- Functional-unit ports (bit per port; see ooo_core WindowStructure) ---- */
static const uint8_t P0 = 0x01, P1 = 0x02, P2 = 0x04 /*load*/,
                     P3 = 0x08, P4 = 0x10 /*store*/, P5 = 0x20;
static const uint8_t PORTS_ALU   = P0 | P1 | P5;
static const uint8_t PORTS_FADD  = P1;
static const uint8_t PORTS_FMUL  = P0;
static const uint8_t PORTS_FMA   = P0 | P1;
static const uint8_t PORTS_FDIV  = P0;
static const uint8_t PORTS_IMUL  = P0;
static const uint8_t PORTS_LOAD  = P2;
static const uint8_t PORTS_STORE = P4;
static const uint8_t PORTS_BR    = P5;

enum OpClass {
    C_ALU, C_MOV, C_LEA, C_IMUL, C_IDIV,
    C_FADD, C_FMUL, C_FDIV, C_FMA, C_VECMOV, C_VECALU,
    C_BRANCH, C_NOP, C_FENCE, C_GENERIC
};

/* (1.14.16) A class the reference core distinguishes but the shared class set
 * cannot: the decoder records the sub-form here and profileClass() maps it.
 * All latency/port/occupancy values live in the core's profile. */
struct Decoded;
static inline uint8_t profileClass(const Decoded& d);

enum MemRole { MEM_NONE, MEM_LOAD, MEM_STORE, MEM_RMW };

/* Branch/jump shape of an instruction, for the core models' control feed. */
enum TermKind { TERM_NONE = 0, TERM_COND, TERM_DIR_CALL, TERM_IND_CALL, TERM_RET, TERM_DIR_JMP, TERM_IND_JMP };

struct Decoded {
    OpClass  cls;
    MemRole  mem;
    bool     isPureMove;
    bool     rdIsSrc, rdIsDst;
    bool     rs1IsSrc, rs2IsSrc, rs3IsSrc;
    bool     rdIsFloat, rs1IsFloat, rs2IsFloat, rs3IsFloat;
    bool     approx;
    bool     fence;
    bool     amo;
    bool     mulHigh;     /* (1.14.16) MULH/MULHSU/MULHU */
    bool     sqrt;        /* (1.14.16) FSQRT, not FDIV */
    bool     convert;     /* (1.14.16) FCVT between formats or to/from an integer */
    bool     fcmp;        /* (1.14.16) FP compare or FCLASS */
    uint8_t  fpCat1;      /* FpOpCensus category + 1, 0 = not a counted FP op */
    uint8_t  fpLanes;     /* scalar operations the instruction performs (1) */
    uint8_t  intW;        /* operand width in bits (census) */
    uint8_t  rd, rs1, rs2, rs3;
    uint8_t  amoop;       /* AMO funct5 (0x02 LR, 0x03 SC, ...) */
    int64_t  imm;         /* branch/jump byte offset */
    uint8_t  term;        /* TermKind */
    uint32_t dbgOp;       /* major opcode, funct3 and funct7 for the census/report */
};

/* ---- Unknown-encoding census ---- */
static std::mutex& unknownMu() { static std::mutex m; return m; }
static std::map<uint32_t, uint64_t>& unknownMap() { static std::map<uint32_t, uint64_t> m; return m; }
static uint64_t& decodedInsns() { static uint64_t n; return n; }
static uint64_t& decodedBlocks() { static uint64_t n; return n; }
static uint64_t& unknownInsns() { static uint64_t n; return n; }

static inline uint32_t unknownKey(uint32_t w) {
    return (w & 0x7f) | (((w >> 12) & 7) << 7) | (((w >> 25) & 0x7f) << 10);
}

static inline void noteUnknown(uint32_t w) {
    const uint32_t k = unknownKey(w);
    std::lock_guard<std::mutex> g(unknownMu());
    unknownMap()[k]++;
    unknownInsns()++;
}

/* One line per distinct unknown opcode, with its count. Called at plugin exit
 * when the guest is not x86-64. */
static inline void report() {
    std::lock_guard<std::mutex> g(unknownMu());
    fprintf(stderr, "[pe] decoder: rv%u %lu static instructions in %lu blocks, %lu unknown in %zu distinct opcode(s)\n",
            (unsigned)kXlen, (unsigned long)decodedInsns(), (unsigned long)decodedBlocks(),
            (unsigned long)unknownInsns(), unknownMap().size());
    uint32_t shown = 0;
    for (const auto& kv : unknownMap()) {
        if (shown++ >= 32) break;
        fprintf(stderr, "[pe] decoder:   unknown opcode 0x%02x funct3 %u funct7 0x%02x: %lu instruction(s)\n",
                (unsigned)(kv.first & 0x7f), (unsigned)((kv.first >> 7) & 7),
                (unsigned)((kv.first >> 10) & 0x7f), (unsigned long)kv.second);
    }
}

/* ---- Encoding helpers ---- */
static inline uint32_t bits(uint32_t w, int hi, int lo) {
    return (w >> lo) & ((1u << (hi - lo + 1)) - 1);
}

static inline int32_t sext(uint32_t v, int nbits) {
    const uint32_t m = 1u << (nbits - 1);
    return (int32_t)((v ^ m) - m);
}

static inline int32_t immI(uint32_t w) { return (int32_t)w >> 20; }
static inline int32_t immS(uint32_t w) { return sext((bits(w, 31, 25) << 5) | bits(w, 11, 7), 12); }
static inline int32_t immB(uint32_t w) {
    const uint32_t v = (bits(w, 31, 31) << 12) | (bits(w, 7, 7) << 11) | (bits(w, 30, 25) << 5) | (bits(w, 11, 8) << 1);
    return sext(v, 13);
}
static inline int32_t immJ(uint32_t w) {
    const uint32_t v = (bits(w, 31, 31) << 20) | (bits(w, 19, 12) << 12) | (bits(w, 20, 20) << 11) | (bits(w, 30, 21) << 1);
    return sext(v, 21);
}
static inline int32_t immU(uint32_t w) { return (int32_t)(w & 0xfffff000u); }

/* Build 32-bit encodings for the compressed expansion. */
static inline uint32_t encI(uint32_t imm, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t opc) {
    return ((imm & 0xfffu) << 20) | ((rs1 & 31) << 15) | ((f3 & 7) << 12) | ((rd & 31) << 7) | (opc & 0x7f);
}
static inline uint32_t encS(uint32_t imm, uint32_t rs1, uint32_t f3, uint32_t rs2, uint32_t opc) {
    return ((imm & 0xfe0u) << 25) | ((rs2 & 31) << 20) | ((rs1 & 31) << 15) | ((f3 & 7) << 12) |
           ((imm & 0x1fu) << 7) | (opc & 0x7f);
}
static inline uint32_t encB(uint32_t imm, uint32_t rs1, uint32_t f3, uint32_t rs2) {
    const uint32_t v = (uint32_t)imm;
    return (((v >> 12) & 1) << 31) | (((v >> 5) & 0x3f) << 25) | ((rs2 & 31) << 20) | ((rs1 & 31) << 15) |
           ((f3 & 7) << 12) | (((v >> 1) & 0xf) << 8) | (((v >> 11) & 1) << 7) | 0x63;
}
static inline uint32_t encJ(uint32_t imm, uint32_t rd) {
    const uint32_t v = (uint32_t)imm;
    return (((v >> 20) & 1) << 31) | (((v >> 1) & 0x3ff) << 21) | (((v >> 11) & 1) << 20) |
           (((v >> 12) & 0xff) << 12) | ((rd & 31) << 7) | 0x6f;
}
static inline uint32_t encR(uint32_t f7, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t opc) {
    return ((f7 & 0x7f) << 25) | ((rs2 & 31) << 20) | ((rs1 & 31) << 15) | ((f3 & 7) << 12) | ((rd & 31) << 7) | (opc & 0x7f);
}

/* Expand a 16-bit compressed instruction to its 32-bit equivalent. false: not
 * a valid C form (the caller counts it as unknown). */
static inline bool expandCompressed(uint16_t c, uint32_t* out) {
    const uint32_t op = c & 3;
    const uint32_t f3 = (c >> 13) & 7;
    const uint32_t rdf = (c >> 7) & 31;
    const uint32_t rdp = 8 + ((c >> 2) & 7);
    const uint32_t rs1p = 8 + ((c >> 7) & 7);
    const uint32_t rs2p = 8 + ((c >> 2) & 7);
    const uint32_t rs2 = (c >> 2) & 31;

    if (op == 0) {
        switch (f3) {
            case 0: {   /* C.ADDI4SPN: addi rd', x2, nzuimm */
                const uint32_t u = (bits(c, 10, 7) << 6) | (bits(c, 12, 11) << 4) | (bits(c, 5, 5) << 3) | (bits(c, 6, 6) << 2);
                if (u == 0) return false;
                *out = encI(u, 2, 0, rdp, 0x13);
                return true;
            }
            case 1: {   /* C.FLD: fld rd', uimm(rs1') */
                const uint32_t u = (bits(c, 12, 10) << 3) | (bits(c, 6, 5) << 6);
                *out = encI(u, rs1p, 3, rdp, 0x07);
                return true;
            }
            case 2: {   /* C.LW: lw rd', uimm(rs1') */
                const uint32_t u = (bits(c, 12, 10) << 3) | (bits(c, 6, 6) << 2) | (bits(c, 5, 5) << 6);
                *out = encI(u, rs1p, 2, rdp, 0x03);
                return true;
            }
            case 3:
                if (kXlen == 64) {   /* C.LD */
                    const uint32_t u = (bits(c, 12, 10) << 3) | (bits(c, 6, 5) << 6);
                    *out = encI(u, rs1p, 3, rdp, 0x03);
                } else {             /* C.FLW */
                    const uint32_t u = (bits(c, 12, 10) << 3) | (bits(c, 6, 6) << 2) | (bits(c, 5, 5) << 6);
                    *out = encI(u, rs1p, 2, rdp, 0x07);
                }
                return true;
            case 5: {   /* C.FSD */
                const uint32_t u = (bits(c, 12, 10) << 3) | (bits(c, 6, 5) << 6);
                *out = encS(u, rs1p, 3, rs2p, 0x27);
                return true;
            }
            case 6: {   /* C.SW */
                const uint32_t u = (bits(c, 12, 10) << 3) | (bits(c, 6, 6) << 2) | (bits(c, 5, 5) << 6);
                *out = encS(u, rs1p, 2, rs2p, 0x23);
                return true;
            }
            case 7:
                if (kXlen == 64) {   /* C.SD */
                    const uint32_t u = (bits(c, 12, 10) << 3) | (bits(c, 6, 5) << 6);
                    *out = encS(u, rs1p, 3, rs2p, 0x23);
                } else {             /* C.FSW */
                    const uint32_t u = (bits(c, 12, 10) << 3) | (bits(c, 6, 6) << 2) | (bits(c, 5, 5) << 6);
                    *out = encS(u, rs1p, 2, rs2p, 0x27);
                }
                return true;
            default:
                return false;
        }
    }
    if (op == 1) {
        switch (f3) {
            case 0: {   /* C.ADDI / C.NOP */
                const int32_t imm = sext((bits(c, 12, 12) << 5) | bits(c, 6, 2), 6);
                *out = encI((uint32_t)imm, rdf, 0, rdf, 0x13);
                return true;
            }
            case 1:
                if (kXlen == 64) {   /* C.ADDIW */
                    if (rdf == 0) return false;
                    const int32_t imm = sext((bits(c, 12, 12) << 5) | bits(c, 6, 2), 6);
                    *out = encI((uint32_t)imm, rdf, 0, rdf, 0x1b);
                } else {             /* C.JAL */
                    const uint32_t v = (bits(c, 12, 12) << 11) | (bits(c, 11, 11) << 4) | (bits(c, 10, 9) << 8) |
                                       (bits(c, 8, 8) << 10) | (bits(c, 7, 7) << 6) | (bits(c, 6, 6) << 7) |
                                       (bits(c, 5, 3) << 1) | (bits(c, 2, 2) << 5);
                    *out = encJ(sext(v, 12), 1);
                }
                return true;
            case 2: {   /* C.LI */
                const int32_t imm = sext((bits(c, 12, 12) << 5) | bits(c, 6, 2), 6);
                *out = encI((uint32_t)imm, 0, 0, rdf, 0x13);
                return true;
            }
            case 3:
                if (rdf == 2) {   /* C.ADDI16SP */
                    const uint32_t v = (bits(c, 12, 12) << 9) | (bits(c, 6, 6) << 4) | (bits(c, 5, 5) << 6) |
                                       (bits(c, 4, 3) << 7) | (bits(c, 2, 2) << 5);
                    const int32_t imm = sext(v, 10);
                    if (imm == 0) return false;
                    *out = encI((uint32_t)imm, 2, 0, 2, 0x13);
                    return true;
                }
                if (rdf == 0) return false;
                {   /* C.LUI */
                    const uint32_t v = (bits(c, 12, 12) << 17) | (bits(c, 6, 2) << 12);
                    const int32_t imm = sext(v, 18);
                    if (imm == 0) return false;
                    *out = ((uint32_t)imm & 0xfffff000u) | (rdf << 7) | 0x37;
                    return true;
                }
            case 4: {
                const uint32_t f2 = (c >> 10) & 3;
                if (f2 == 0 || f2 == 1) {   /* C.SRLI / C.SRAI */
                    const uint32_t sh = (bits(c, 12, 12) << 5) | bits(c, 6, 2);
                    *out = encI(((f2 == 1) ? 0x400u : 0u) | sh, rs1p, 5, rs1p, 0x13);
                    return true;
                }
                if (f2 == 2) {   /* C.ANDI */
                    const int32_t imm = sext((bits(c, 12, 12) << 5) | bits(c, 6, 2), 6);
                    *out = encI((uint32_t)imm, rs1p, 7, rs1p, 0x13);
                    return true;
                }
                {   /* C.SUB/C.XOR/C.OR/C.AND and RV64 C.SUBW/C.ADDW */
                    const uint32_t sub = bits(c, 12, 12);
                    const uint32_t lo = bits(c, 6, 5);
                    if (kXlen == 64 && sub) {
                        if (lo == 0) *out = encR(0x20, rs2p, rs1p, 0, rs1p, 0x3b);        /* subw */
                        else if (lo == 1) *out = encR(0x00, rs2p, rs1p, 0, rs1p, 0x3b);   /* addw */
                        else return false;
                        return true;
                    }
                    if (sub) return false;
                    if (lo == 0) *out = encR(0x20, rs2p, rs1p, 0, rs1p, 0x33);            /* sub */
                    else if (lo == 1) *out = encR(0x00, rs2p, rs1p, 4, rs1p, 0x33);       /* xor */
                    else if (lo == 2) *out = encR(0x00, rs2p, rs1p, 6, rs1p, 0x33);       /* or */
                    else *out = encR(0x00, rs2p, rs1p, 7, rs1p, 0x33);                    /* and */
                    return true;
                }
            }
            case 5: {   /* C.J */
                const uint32_t v = (bits(c, 12, 12) << 11) | (bits(c, 11, 11) << 4) | (bits(c, 10, 9) << 8) |
                                   (bits(c, 8, 8) << 10) | (bits(c, 7, 7) << 6) | (bits(c, 6, 6) << 7) |
                                   (bits(c, 5, 3) << 1) | (bits(c, 2, 2) << 5);
                *out = encJ(sext(v, 12), 0);
                return true;
            }
            case 6: case 7: {   /* C.BEQZ / C.BNEZ */
                const uint32_t v = (bits(c, 12, 12) << 8) | (bits(c, 11, 10) << 3) | (bits(c, 6, 5) << 6) |
                                   (bits(c, 4, 3) << 1) | (bits(c, 2, 2) << 5);
                *out = encB((uint32_t)sext(v, 9), rs1p, (f3 == 6) ? 0 : 1, 0);
                return true;
            }
            default:
                return false;
        }
    }
    /* op == 2 */
    switch (f3) {
        case 0: {   /* C.SLLI */
            const uint32_t sh = (bits(c, 12, 12) << 5) | bits(c, 6, 2);
            *out = encI(sh, rdf, 1, rdf, 0x13);
            return true;
        }
        case 1: {   /* C.FLDSP */
            const uint32_t u = (bits(c, 12, 12) << 5) | (bits(c, 6, 5) << 3) | (bits(c, 4, 2) << 6);
            *out = encI(u, 2, 3, rdf, 0x07);
            return true;
        }
        case 2: {   /* C.LWSP */
            if (rdf == 0) return false;
            const uint32_t u = (bits(c, 12, 12) << 5) | (bits(c, 6, 4) << 2) | (bits(c, 3, 2) << 6);
            *out = encI(u, 2, 2, rdf, 0x03);
            return true;
        }
        case 3:
            if (kXlen == 64) {   /* C.LDSP */
                if (rdf == 0) return false;
                const uint32_t u = (bits(c, 12, 12) << 5) | (bits(c, 6, 5) << 3) | (bits(c, 4, 2) << 6);
                *out = encI(u, 2, 3, rdf, 0x03);
            } else {             /* C.FLWSP */
                const uint32_t u = (bits(c, 12, 12) << 5) | (bits(c, 6, 4) << 2) | (bits(c, 3, 2) << 6);
                *out = encI(u, 2, 2, rdf, 0x07);
            }
            return true;
        case 4: {
            const uint32_t b12 = bits(c, 12, 12);
            if (!b12) {
                if (rdf == 0) return false;
                if (rs2 == 0) { *out = encI(0, rdf, 0, 0, 0x67); return true; }      /* C.JR (rs1 = bits 11:7) */
                *out = encR(0, rs2, 0, 0, rdf, 0x33); return true;                   /* C.MV: rd = rs2 */
            }
            if (rdf == 0) {
                if (rs2 != 0) return false;
                *out = 0x00100073u; return true;                                     /* C.EBREAK */
            }
            if (rs2 == 0) { *out = encI(0, rdf, 0, 1, 0x67); return true; }           /* C.JALR */
            *out = encR(0, rs2, rdf, 0, rdf, 0x33); return true;                     /* C.ADD */
        }
        case 5: {   /* C.FSDSP */
            const uint32_t u = (bits(c, 12, 10) << 3) | (bits(c, 9, 7) << 6);
            *out = encS(u, 2, 3, rs2, 0x27);
            return true;
        }
        case 6: {   /* C.SWSP */
            const uint32_t u = (bits(c, 12, 9) << 2) | (bits(c, 8, 7) << 6);
            *out = encS(u, 2, 2, rs2, 0x23);
            return true;
        }
        case 7:
            if (kXlen == 64) {   /* C.SDSP */
                const uint32_t u = (bits(c, 12, 10) << 3) | (bits(c, 9, 7) << 6);
                *out = encS(u, 2, 3, rs2, 0x23);
            } else {             /* C.FSWSP */
                const uint32_t u = (bits(c, 12, 9) << 2) | (bits(c, 8, 7) << 6);
                *out = encS(u, 2, 2, rs2, 0x27);
            }
            return true;
        default:
            return false;
    }
}

/* ---- The classifier ---- */
static inline void decodeWord(uint32_t w, Decoded& d) {
    const uint32_t opcode = w & 0x7f;
    const uint32_t rd = bits(w, 11, 7), f3 = bits(w, 14, 12);
    const uint32_t rs1 = bits(w, 19, 15), rs2 = bits(w, 24, 20), f7 = bits(w, 31, 25);

    d.rd = (uint8_t)rd; d.rs1 = (uint8_t)rs1; d.rs2 = (uint8_t)rs2; d.rs3 = (uint8_t)bits(w, 31, 27);
    d.intW = (uint8_t)kXlen;
    d.dbgOp = (opcode & 0x7f) | (f3 << 7) | (f7 << 10);

    switch (opcode) {
        case 0x37:   /* LUI */
            d.cls = C_MOV; d.isPureMove = true;
            d.rdIsDst = true;
            return;
        case 0x17:   /* AUIPC */
            d.cls = C_MOV; d.isPureMove = true;
            d.rdIsDst = true;
            return;
        case 0x6F:   /* JAL */
            d.cls = C_BRANCH; d.term = TERM_DIR_CALL;
            d.imm = immJ(w);
            d.rdIsDst = true;
            return;
        case 0x67:   /* JALR */
            d.cls = C_BRANCH; d.term = TERM_IND_CALL;
            d.rs1IsSrc = true; d.rdIsDst = true;
            return;
        case 0x63:   /* BRANCH */
            if (f3 == 2 || f3 == 3) { d.cls = C_GENERIC; d.approx = true; return; }   /* reserved */
            d.cls = C_BRANCH; d.term = TERM_COND;
            d.rs1IsSrc = true; d.rs2IsSrc = true;
            d.imm = immB(w);
            return;
        case 0x03:   /* LOAD */
            if (f3 == 3 && kXlen != 64) { d.cls = C_GENERIC; d.approx = true; return; }
            if (f3 == 0 || f3 == 1 || f3 == 2 || f3 == 3 || f3 == 4 || f3 == 5 || f3 == 6) {
                d.cls = C_MOV; d.isPureMove = true; d.mem = MEM_LOAD;
                d.rs1IsSrc = true; d.rdIsDst = true;
                if (f3 == 0 || f3 == 4) d.intW = 8;
                else if (f3 == 1 || f3 == 5) d.intW = 16;
                else if (f3 == 2 || f3 == 6) d.intW = 32;   /* lw/lwu: a 32-bit value */
                return;
            }
            d.cls = C_GENERIC; d.approx = true;
            return;
        case 0x23:   /* STORE */
            if (f3 == 3 && kXlen == 64) {
                d.cls = C_MOV; d.isPureMove = true; d.mem = MEM_STORE;
                d.rs1IsSrc = true; d.rs2IsSrc = true;
                return;
            }
            if (f3 == 0 || f3 == 1 || f3 == 2) {
                d.cls = C_MOV; d.isPureMove = true; d.mem = MEM_STORE;
                d.rs1IsSrc = true; d.rs2IsSrc = true;
                return;
            }
            d.cls = C_GENERIC; d.approx = true;
            return;
        case 0x13:   /* OP-IMM */
            switch (f3) {
                case 0:   /* ADDI (rd=x0: a HINT) */
                    d.cls = (rd == 0) ? C_NOP : C_ALU;
                    d.rs1IsSrc = (rd != 0);
                    d.rdIsDst = (rd != 0);
                    return;
                case 1:   /* SLLI */
                    /* RV64: funct6 = 0, bit25 is shamt[5] */
                    if (f7 > 1) { d.cls = C_GENERIC; d.approx = true; return; }
                    d.cls = C_ALU; d.rs1IsSrc = true; d.rdIsDst = true;
                    return;
                case 5:   /* SRLI / SRAI */
                    if (kXlen == 64) {
                        if (f7 != 0 && f7 != 1 && f7 != 0x20 && f7 != 0x21) { d.cls = C_GENERIC; d.approx = true; return; }
                    } else if (f7 != 0 && f7 != 0x20) {
                        d.cls = C_GENERIC; d.approx = true;
                        return;
                    }
                    d.cls = C_ALU; d.rs1IsSrc = true; d.rdIsDst = true;
                    return;
                case 2: case 3: case 4: case 6: case 7:
                    d.cls = C_ALU; d.rs1IsSrc = true; d.rdIsDst = true;
                    return;
                default:
                    d.cls = C_GENERIC; d.approx = true;
                    return;
            }
        case 0x1B:   /* OP-IMM-32 (RV64) */
            if (kXlen != 64) { d.cls = C_GENERIC; d.approx = true; return; }
            if (f3 == 0) { d.cls = C_ALU; d.intW = 32; d.rs1IsSrc = true; d.rdIsDst = true; return; }
            if (f3 == 1 && f7 == 0) { d.cls = C_ALU; d.intW = 32; d.rs1IsSrc = true; d.rdIsDst = true; return; }
            if (f3 == 5 && (f7 == 0 || f7 == 0x20)) { d.cls = C_ALU; d.intW = 32; d.rs1IsSrc = true; d.rdIsDst = true; return; }
            d.cls = C_GENERIC; d.approx = true;
            return;
        case 0x33:   /* OP */
            if (f7 == 0x01) {   /* RV64M */
                d.cls = (f3 == 4 || f3 == 5 || f3 == 6 || f3 == 7) ? C_IDIV : C_IMUL;
                d.mulHigh = (f3 == 1 || f3 == 2 || f3 == 3);
                d.rs1IsSrc = true; d.rs2IsSrc = true; d.rdIsDst = true;
                return;
            }
            if (f7 == 0x00 || f7 == 0x20) {
                if (f7 == 0x20 && f3 != 0 && f3 != 5) { d.cls = C_GENERIC; d.approx = true; return; }
                d.cls = C_ALU; d.rs1IsSrc = true; d.rs2IsSrc = true; d.rdIsDst = true;
                return;
            }
            d.cls = C_GENERIC; d.approx = true;
            return;
        case 0x3B:   /* OP-32 (RV64) */
            if (kXlen != 64) { d.cls = C_GENERIC; d.approx = true; return; }
            d.intW = 32;
            if (f7 == 0x01) {
                d.cls = (f3 == 4 || f3 == 5 || f3 == 6 || f3 == 7) ? C_IDIV : C_IMUL;
                d.mulHigh = (f3 == 1 || f3 == 2 || f3 == 3);
                d.rs1IsSrc = true; d.rs2IsSrc = true; d.rdIsDst = true;
                return;
            }
            if (f7 == 0x00 || f7 == 0x20) {
                if (f7 == 0x20 && f3 != 0 && f3 != 5) { d.cls = C_GENERIC; d.approx = true; return; }
                d.cls = C_ALU; d.rs1IsSrc = true; d.rs2IsSrc = true; d.rdIsDst = true;
                return;
            }
            d.cls = C_GENERIC; d.approx = true;
            return;
        case 0x0F:   /* MISC-MEM: FENCE, FENCE.I, and Zihintpause's PAUSE */
            /* (1.14.14) PAUSE (0x0100000F) is the spin-wait hint: the FENCE encoding's hint space, executed as a
             * no-op. It is a NOP here, as PAUSE (F3 90) is in the x86-64 decoder, not a serializing fence. */
            if (w == 0x0100000Fu) { d.cls = C_NOP; return; }
            if (f3 == 0 || f3 == 1) { d.cls = C_FENCE; d.fence = true; return; }
            d.cls = C_GENERIC; d.approx = true;
            return;
        case 0x73: {   /* SYSTEM */
            if (f3 == 0) {
                if (bits(w, 31, 20) == 0 || bits(w, 31, 20) == 1 || bits(w, 31, 20) == 0x102 ||
                    bits(w, 31, 20) == 0x302 || bits(w, 31, 20) == 0x105) {
                    d.cls = C_NOP;   /* ecall, ebreak, sret, mret, wfi */
                    return;
                }
                d.cls = C_GENERIC; d.approx = true;
                return;
            }
            if (f3 == 4) { d.cls = C_GENERIC; d.approx = true; return; }
            d.cls = C_ALU;   /* Zicsr: csrrw/s/c and the immediate forms */
            if (f3 == 1 || f3 == 2 || f3 == 3) d.rs1IsSrc = (rs1 != 0);
            d.rdIsDst = (rd != 0);
            return;
        }
        case 0x2F: {   /* AMO */
            const uint32_t f5 = bits(w, 31, 27);
            const bool opw = (f3 == 2), opd = (f3 == 3 && kXlen == 64);
            if (!opw && !opd) { d.cls = C_GENERIC; d.approx = true; return; }
            const bool lr = (f5 == 0x02), sc = (f5 == 0x03);
            const bool valid = lr || sc || f5 == 0x01 || f5 == 0x00 || f5 == 0x04 || f5 == 0x08 ||
                               f5 == 0x0c || f5 == 0x10 || f5 == 0x14 || f5 == 0x18 || f5 == 0x1c;
            if (!valid) { d.cls = C_GENERIC; d.approx = true; return; }
            d.cls = C_ALU; d.mem = MEM_RMW; d.amo = true; d.fence = true;
            d.amoop = (uint8_t)f5;
            d.rs1IsSrc = true;
            if (!lr) d.rs2IsSrc = true;
            d.rdIsDst = true;
            return;
        }
        case 0x07:   /* LOAD-FP */
            if (f3 != 2 && f3 != 3) { d.cls = C_GENERIC; d.approx = true; return; }
            d.cls = C_VECMOV; d.isPureMove = true; d.mem = MEM_LOAD;
            d.rs1IsSrc = true; d.rdIsDst = true; d.rdIsFloat = true;
            return;
        case 0x27:   /* STORE-FP */
            if (f3 != 2 && f3 != 3) { d.cls = C_GENERIC; d.approx = true; return; }
            d.cls = C_VECMOV; d.isPureMove = true; d.mem = MEM_STORE;
            d.rs1IsSrc = true; d.rs2IsSrc = true; d.rs2IsFloat = true;
            return;
        case 0x43: case 0x47: case 0x4B: case 0x4F: {   /* FMA */
            const uint32_t fmt = bits(w, 26, 25);
            if (fmt > 1) { d.cls = C_GENERIC; d.approx = true; return; }
            d.cls = C_FMA;
            /* (1.14.14) three sources: rs1 * rs2 + rs3; rd is a destination only. */
            d.rs1IsSrc = true; d.rs1IsFloat = true;
            d.rs2IsSrc = true; d.rs2IsFloat = true;
            d.rs3 = (uint8_t)bits(w, 31, 27);
            d.rs3IsSrc = true; d.rs3IsFloat = true;
            d.rdIsSrc = false;
            d.rdIsDst = true; d.rdIsFloat = true;
            d.fpCat1 = (uint8_t)((fmt == 0 ? 4 : 5) + 1);
            d.fpLanes = 1;
            return;
        }
        case 0x53: {   /* OP-FP */
            const bool dbl = (f7 & 1) != 0;
            switch (f7) {
                case 0x00: case 0x01:   /* FADD */
                    d.cls = C_FADD; d.fpCat1 = (uint8_t)((dbl ? 2 : 0) + 1);
                    break;
                case 0x04: case 0x05:   /* FSUB */
                    d.cls = C_FADD; d.fpCat1 = (uint8_t)((dbl ? 2 : 0) + 1);
                    break;
                case 0x08: case 0x09:   /* FMUL */
                    d.cls = C_FMUL; d.fpCat1 = (uint8_t)((dbl ? 3 : 1) + 1);
                    break;
                case 0x0C: case 0x0D:   /* FDIV */
                    d.cls = C_FDIV; d.fpCat1 = (uint8_t)((dbl ? 7 : 6) + 1);
                    break;
                case 0x2C: case 0x2D:   /* FSQRT */
                    if (rs2 != 0) { d.cls = C_GENERIC; d.approx = true; return; }
                    d.cls = C_FDIV; d.sqrt = true; d.fpCat1 = (uint8_t)((dbl ? 7 : 6) + 1);
                    d.rs1IsSrc = true; d.rs1IsFloat = true;
                    d.rdIsDst = true; d.rdIsFloat = true;
                    d.fpLanes = 1;
                    return;
                case 0x10: case 0x11:   /* FSGNJ/N/X */
                    d.cls = C_VECALU;
                    break;
                case 0x14: case 0x15:   /* FMIN/FMAX */
                    d.cls = C_VECALU;
                    break;
                case 0x20: case 0x21:   /* FCVT.S.D / FCVT.D.S */
                    d.cls = C_VECALU; d.convert = true;
                    d.rs1IsSrc = true; d.rs1IsFloat = true;
                    d.rdIsDst = true; d.rdIsFloat = true;
                    return;
                case 0x50: case 0x51:   /* FEQ/FLT/FLE: an integer result */
                    if (f3 > 2) { d.cls = C_GENERIC; d.approx = true; return; }
                    d.cls = C_VECALU; d.fcmp = true;
                    d.rs1IsSrc = true; d.rs1IsFloat = true;
                    d.rs2IsSrc = true; d.rs2IsFloat = true;
                    d.rdIsDst = true;
                    return;
                case 0x60: case 0x61: {   /* FCVT.W[U]/L[U].S/D */
                    const uint32_t r2 = rs2;
                    if (r2 > 3) {
                        d.cls = C_GENERIC; d.approx = true; return;
                    }
                    (void)r2;
                    d.cls = C_VECALU; d.convert = true;
                    d.rs1IsSrc = true; d.rs1IsFloat = true;
                    d.rdIsDst = true;
                    return;
                }
                case 0x68: case 0x69:   /* FCVT.S/D.W[U]/L[U] */
                    d.cls = C_VECALU; d.convert = true;
                    d.rs1IsSrc = true;
                    d.rdIsDst = true; d.rdIsFloat = true;
                    return;
                case 0x70: case 0x71:   /* FMV.X.W/D or FCLASS */
                    if (f3 == 0) { d.cls = C_VECMOV; d.isPureMove = true; d.rs1IsSrc = true; d.rs1IsFloat = true; d.rdIsDst = true; return; }
                    if (f3 == 1) { d.cls = C_VECALU; d.fcmp = true; d.rs1IsSrc = true; d.rs1IsFloat = true; d.rdIsDst = true; return; }
                    d.cls = C_GENERIC; d.approx = true;
                    return;
                case 0x78: case 0x79:   /* FMV.W/D.X */
                    d.cls = C_VECMOV; d.isPureMove = true;
                    d.rs1IsSrc = true; d.rdIsDst = true; d.rdIsFloat = true;
                    return;
                default:
                    d.cls = C_GENERIC; d.approx = true;
                    return;
            }
            /* two-operand FP arithmetic and compares */
            d.rs1IsSrc = true; d.rs1IsFloat = true;
            d.rs2IsSrc = true; d.rs2IsFloat = true;
            d.rdIsDst = true; d.rdIsFloat = true;
            d.fpLanes = 1;
            return;
        }
        default:
            d.cls = C_GENERIC; d.approx = true;
            return;
    }
}

/* Decode one guest instruction (2 or 4 bytes, as QEMU reports it). */
static inline void decodeOne(const uint8_t* b, uint32_t len, Decoded& d) {
    memset(&d, 0, sizeof(d));
    d.cls = C_GENERIC;
    d.mem = MEM_NONE;
    d.intW = (uint8_t)kXlen;
    uint32_t w = 0;
    bool ok = false;
    if (len == 2) {
        uint16_t c;
        memcpy(&c, b, 2);
        ok = expandCompressed(c, &w);
        if (!ok) {
            /* an illegal compressed form: key it on the 16-bit value's low
             * seven bits so the report stays per opcode */
            noteUnknown((uint32_t)(c & 0x7f));
            d.cls = C_GENERIC; d.approx = true;
            return;
        }
    } else if (len == 4) {
        memcpy(&w, b, 4);
        ok = true;
    }
    if (!ok) {
        noteUnknown(0x7f);
        d.cls = C_GENERIC; d.approx = true;
        return;
    }
    decodeWord(w, d);
    if (d.cls == C_GENERIC && d.approx) noteUnknown(w);
    decodedInsns()++;
}

/* (1.14.16) Map the decoder class and its sub-form to the profile class. */
static inline uint8_t profileClass(const Decoded& d) {
    switch (d.cls) {
        case C_ALU:    return isaprofile::ALU;
        case C_MOV:    return isaprofile::MOV;
        case C_LEA:    return isaprofile::LEA;
        case C_IMUL:   return d.mulHigh ? isaprofile::IMULH : isaprofile::IMUL;
        case C_IDIV:   return isaprofile::IDIV;
        case C_FADD:   return (d.fpCat1 == 3) ? isaprofile::FADDD : isaprofile::FADDS;
        case C_FMUL:   return (d.fpCat1 == 4) ? isaprofile::FMULD : isaprofile::FMULS;
        case C_FDIV:
            if (d.sqrt) return (d.fpCat1 == 8) ? isaprofile::FSQRTSD : isaprofile::FSQRTS;
            return (d.fpCat1 == 8) ? isaprofile::FDIVD : isaprofile::FDIVS;
        case C_FMA:    return (d.fpCat1 == 6) ? isaprofile::FMAD : isaprofile::FMAS;
        case C_VECMOV: return isaprofile::VECMOV;
        case C_VECALU:
            if (d.fcmp) return isaprofile::FCMP;
            return d.convert ? isaprofile::CONVERT : isaprofile::VECALU;
        case C_BRANCH: return isaprofile::BRANCH;
        case C_NOP:    return isaprofile::NOP;
        case C_FENCE:  return isaprofile::FENCE;
        default:       return isaprofile::GENERIC;
    }
}

/* ---- Emit uops for one decoded instruction ---- */
static inline void pushUop(std::vector<DynUop>& v, UopType type, uint16_t rs0,
                           uint16_t rs1, uint16_t rs2, uint16_t rd0, uint16_t rd1,
                           uint16_t lat, uint8_t port, uint8_t extraSlots,
                           uint32_t decCycle, uint8_t profCls = 0, bool profAcc = false) {
    DynUop u; u.clear();
    u.rs[0] = rs0; u.rs[1] = rs1; u.rs[2] = rs2;
    u.rd[0] = rd0; u.rd[1] = rd1;
    u.lat = lat;
    u.type = type;
    u.portMask = port ? port : PORTS_ALU;
    u.extraSlots = extraSlots;
    u.decCycle = (uint16_t)decCycle;
    /* (1.14.16) loads and stores take their port from the profile too; the
     * cache model still times them (their UOP_LOAD/UOP_STORE type). */
    if (!profCls && type == UOP_LOAD) profCls = isaprofile::LOAD;
    if (!profCls && type == UOP_STORE) profCls = isaprofile::STORE;
    u.pad = isaprofile::padOf(profCls, profAcc);
    v.push_back(u);
}

static inline void emitUops(const Decoded& d, std::vector<DynUop>& v,
                            uint32_t decCycle, uint32_t& loads, uint32_t& stores) {
    const uint8_t pc = profileClass(d);
    const uint16_t LT = REG_LOAD_TEMP;
    const uint16_t r1 = d.rs1IsFloat ? fprId(d.rs1) : gprId(d.rs1);
    const uint16_t r2 = d.rs2IsFloat ? fprId(d.rs2) : gprId(d.rs2);
    const uint16_t r3 = d.rs3IsFloat ? fprId(d.rs3) : gprId(d.rs3);
    const uint16_t rd = d.rdIsFloat ? fprId(d.rd) : gprId(d.rd);
    const bool acc = (d.cls == C_FMA) && (d.rs3IsSrc || d.rdIsSrc);

    if (d.cls == C_FENCE) {
        pushUop(v, UOP_FENCE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, 0, PORTS_ALU, 0, decCycle, pc);
        return;
    }
    if (d.mem == MEM_LOAD) {
        pushUop(v, UOP_LOAD, r1, SB_NONE, SB_NONE, rd, SB_NONE, 0, PORTS_LOAD, 0, decCycle);
        loads++;
        return;
    }
    if (d.mem == MEM_STORE) {
        pushUop(v, UOP_STORE, r2, r1, SB_NONE, SB_NONE, SB_NONE, 0, PORTS_STORE, 0, decCycle);
        stores++;
        return;
    }
    if (d.amo) {
        /* an atomic is a load, the compute and a store; LR only loads, SC only
         * stores and defines its status, an AMO reads, combines and writes */
        const bool lr = (d.amoop == 0x02);
        const bool sc = (d.amoop == 0x03);
        if (!sc) {
            pushUop(v, UOP_LOAD, r1, SB_NONE, SB_NONE, lr ? rd : LT, SB_NONE, 0, PORTS_LOAD, 0, decCycle);
            loads++;
        }
        if (!lr) {
            if (sc) pushUop(v, UOP_GENERAL, SB_NONE, SB_NONE, SB_NONE, rd, SB_NONE, 1, PORTS_ALU, 0, decCycle);
            else pushUop(v, UOP_GENERAL, LT, r2, SB_NONE, rd, SB_NONE, 0, PORTS_ALU, 0, decCycle, pc);
            pushUop(v, UOP_STORE, sc ? r2 : rd, r1, SB_NONE, SB_NONE, SB_NONE, 0, PORTS_STORE, 0, decCycle);
            stores++;
        }
        pushUop(v, UOP_FENCE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, 0, PORTS_ALU, 0, decCycle, isaprofile::FENCE);
        return;
    }
    if (d.term != TERM_NONE) {
        uint16_t s0 = SB_NONE, s1 = SB_NONE;
        if (d.rs1IsSrc) s0 = r1;
        if (d.rs2IsSrc) s1 = r2;
        pushUop(v, UOP_GENERAL, s0, s1, SB_NONE, d.rdIsDst ? rd : SB_NONE, SB_NONE,
                0, PORTS_ALU, 0, decCycle, pc);
        return;
    }
    if (d.cls == C_NOP) {
        pushUop(v, UOP_GENERAL, SB_NONE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, 0, PORTS_ALU, 0, decCycle, pc);
        return;
    }
    uint16_t src[3] = {SB_NONE, SB_NONE, SB_NONE};
    int ns = 0;
    auto addS = [&](uint16_t r) { if (r && ns < 3) src[ns++] = r; };
    if (d.rs1IsSrc) addS(r1);
    if (d.rs2IsSrc) addS(r2);
    if (d.rs3IsSrc) addS(r3);
    if (d.rdIsSrc) addS(rd);   /* a destination read as a source (no RV64GC form does) */
    pushUop(v, UOP_GENERAL, src[0], src[1], src[2], d.rdIsDst ? rd : SB_NONE, SB_NONE,
            0, PORTS_ALU, 0, decCycle, pc, acc);
}

/* ---- Census ---- */
static inline int intCensusCat(const Decoded& d) {
    int base;
    if (d.cls == C_ALU) base = 0;
    else if (d.cls == C_IMUL) base = 4;
    else if (d.cls == C_IDIV) return 8 + 1;
    else return 0;
    const int w = (d.intW == 64) ? 3 : (d.intW == 16 ? 1 : 2);
    return base + w + 1;
}

/* ---- Build a fully-decoded BblInfo for a TB ---- */
static inline BblInfo* createDecodedBblInfo(uint64_t bblAddr,
        const uint8_t (*insnBytes)[16], const uint8_t* insnLens,
        uint32_t nInsns, uint32_t tbBytes) {
    std::vector<DynUop> uops;
    uops.reserve(nInsns * 2 + 1);
    uint32_t approx = 0;
    uint32_t repInstrs = 0;
    uint32_t decWidth = 4;
    uint32_t emitted = 0;

    uint32_t cInt = 0, cMul = 0, cFp = 0, cBr = 0, cLd = 0, cSt = 0;
    uint32_t cVmR = 0, cVmL = 0, cVmS = 0;
    FpOpCensus fpc; memset(&fpc, 0, sizeof(fpc));
    bool anyFpc = false;
    for (uint32_t k = 0; k < nInsns; k++) {
        Decoded d;
        decodeOne(insnBytes[k], insnLens[k], d);
        uint32_t loads = 0, stores = 0;
        uint32_t decCycle = emitted / decWidth;
        emitUops(d, uops, decCycle, loads, stores);
        emitted = (uint32_t)uops.size();
        cLd += loads; cSt += stores;
        switch (d.cls) {
            case C_IMUL: case C_IDIV: cMul++; break;
            case C_FMUL: cFp++; break;
            case C_VECALU: case C_VECMOV:
                cFp++;
                if (d.cls == C_VECMOV && d.isPureMove) {
                    if (d.mem == MEM_LOAD) cVmL++;
                    else if (d.mem == MEM_STORE) cVmS++;
                    else cVmR++;
                }
                break;
            case C_FADD: case C_FDIV: case C_FMA: cFp++; break;
            case C_BRANCH: cBr++; break;
            default: cInt++; break;
        }
        if (d.fpCat1 && !d.approx) {
            fpc.ins[d.fpCat1 - 1]++; fpc.lanes[d.fpCat1 - 1] += d.fpLanes ? d.fpLanes : 1;
            anyFpc = true;
        }
        if (const int ic = intCensusCat(d)) { fpc.iops[ic - 1]++; anyFpc = true; }
        (void)repInstrs;
        if (d.approx || d.cls == C_GENERIC) approx++;
    }
    auto sat16 = [](uint32_t v) -> uint16_t { return (uint16_t)((v > 0xFFFFu) ? 0xFFFFu : v); };

    uint32_t nUops = (uint32_t)uops.size();
    uint32_t hdrUops = nUops ? nUops : 1;
    size_t total = sizeof(BblInfo) + DynBbl::bytes(hdrUops);
    BblInfo* bbl = static_cast<BblInfo*>(__gm_calloc(1, total));
    bbl->instrs = nInsns;
    bbl->bytes = tbBytes;
    bbl->nInt = sat16(cInt); bbl->nMul = sat16(cMul); bbl->nFp = sat16(cFp);
    bbl->nBr  = sat16(cBr);  bbl->nLoad = sat16(cLd); bbl->nStore = sat16(cSt);
    auto sat8 = [](uint32_t v) -> uint8_t { return (uint8_t)((v > 0xFFu) ? 0xFFu : v); };
    bbl->nVmovReg = sat8(cVmR); bbl->nVmovLd = sat8(cVmL); bbl->nVmovSt = sat8(cVmS);
    DynBbl& db = bbl->oooBbl[0];
    db.addr = bblAddr;
    db.uops = nUops;
    db.approxInstrs = sat16(approx);
    db.repInstrs = 0;
    db.fpCensusIdx = anyFpc ? fpCensusAdd(fpc) : 0;
    for (uint32_t u = 0; u < nUops; u++) db.uop[u] = uops[u];
    decodedBlocks()++;
    return bbl;
}

/* ---- Control-flow classification of a TB's last instruction ---- */
struct TermInfo {
    uint8_t kind;        /* TermKind */
    bool    conditional;
    uint64_t target;     /* the taken target, when known */
    uint64_t retAddr;    /* the return address a call writes */
    bool    valid;
};

static inline TermInfo classify(const uint8_t* b, uint32_t len, uint64_t pc) {
    TermInfo t;
    memset(&t, 0, sizeof(t));
    uint32_t w = 0;
    if (len == 2) {
        uint16_t c; memcpy(&c, b, 2);
        if (!expandCompressed(c, &w)) return t;
        len = 4;
    } else if (len == 4) {
        memcpy(&w, b, 4);
    } else {
        return t;
    }
    (void)len;
    const uint32_t opcode = w & 0x7f;
    const uint32_t f3 = bits(w, 14, 12);
    const uint32_t rd = bits(w, 11, 7), rs1 = bits(w, 19, 15);
    switch (opcode) {
        case 0x63:
            if (f3 == 2 || f3 == 3) return t;
            t.kind = TERM_COND; t.conditional = true;
            t.target = pc + (uint64_t)(int64_t)immB(w);
            t.valid = true;
            return t;
        case 0x6F:
            t.kind = (rd == 1) ? TERM_DIR_CALL : TERM_DIR_JMP;
            t.target = pc + (uint64_t)(int64_t)immJ(w);
            t.retAddr = pc + 4;
            t.valid = true;
            return t;
        case 0x67:
            if (rs1 == 1 && rd == 0) t.kind = TERM_RET;
            else t.kind = (rd == 1) ? TERM_IND_CALL : TERM_IND_JMP;
            t.retAddr = pc + 4;
            t.valid = true;
            return t;
        default:
            return t;
    }
}

}  // namespace riscvdec

#endif  // RISCV_DECODER_H_

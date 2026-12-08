/** AArch64 (ARMv8-A, A64) instruction decoder for QEMU-driven timing simulation.
 *
 * (1.14.15) The plugin sees raw guest instruction bytes (QEMU/TCG provides
 * nothing decoded). This header turns them into the same DynUop form
 * x86_decoder.h and riscv_decoder.h produce: source/destination scoreboard
 * registers, a latency class, functional-unit port masks and load/store
 * markers, so the PE core models (alu_core, in_order_core, ooo_core) and the
 * host cores consume the same internal instruction-class stream for an
 * AArch64 workload as for an x86-64 or RISC-V one.
 *
 * Scope: the A64 base instruction set (ARMv8-A, the default -march of the
 * cross compiler) as GCC 13 -O2 emits it for the PIM kernels and libgomp:
 * integer data processing, branches, loads and stores (including the
 * pre/post-index writeback, LDP/STP pairs, exclusives and LSE atomics),
 * scalar floating point and the Advanced SIMD forms of the vectorised loops.
 * NZCV is one scoreboard register: flag-setting operations write it, and
 * B.cond, CSEL/CSINC/CSINV/CSNEG, CCMP and the carry forms read it.
 * DMB/DSB/ISB are fences, YIELD and every HINT encoding are NOPs.
 *
 * An encoding that is not recognised is counted, printed once per encoding
 * and emitted as one generic ALU uop (never fatal), the same approximation
 * policy as the x86 and RISC-V decoders.
 *
 * Register numbering (the scoreboard indices in [1, REG_LAST)):
 *   x0..x30 -> 1..31             (x31 is SP (32) or the zero register, by context)
 *   sp      -> 32
 *   nzcv    -> 33
 *   v0..v31 -> 96..127           (scalar and vector views share one index)
 * The numbers are consistent and injective; the core models only need that.
 *
 * (1.14.16) The decoder assigns each instruction a profile class
 * (isa_profile.h) and tags its micro-op with it; the executing core replaces
 * the micro-op's latency, ports and occupancy with the entry of its own
 * profile (params/isa/aarch64.yaml; the in-order core reads the Arm
 * Cortex-A520 table, the out-of-order core the Cortex-X925 table). A
 * profile gives a reference core's instruction timings only; core size is
 * the run's configuration. Loads and
 * stores keep UOP_LOAD/UOP_STORE and are timed by the cache model; an atomic
 * or exclusive operation is a load and a store, a fence is UOP_FENCE. An FMA
 * reads all three source operands (Rn, Rm, Ra; FMLA/FMLS also read their
 * destination); a pair load/store performs two accesses, an index
 * writeback adds one ALU uop, and a register-offset address is a second
 * address source of the same access micro-op (one memory access, no extra
 * uop).
 *
 * This header is included only by qemu_zsim_plugin.cpp (static linkage), so
 * there are no ODR or build-system concerns.
 *
 * ASCII only. SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef AARCH64_DECODER_H_
#define AARCH64_DECODER_H_

#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <map>
#include <set>
#include <string>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <vector>
#include "core.h"
#include "decoder_simple.h"
#include "galloc.h"
#include "isa_profile.h"

namespace a64dec {

/* ---- Scoreboard register ids (all < REG_LAST == 512) ---- */
static const uint16_t SB_NONE     = 0;
static const uint16_t SB_GPR_BASE = 1;    /* x0..x30 -> 1..31 */
static const uint16_t SB_SP       = 32;
static const uint16_t SB_NZCV     = 33;
static const uint16_t SB_FPR_BASE = 96;   /* v0..v31 -> 96..127 */

static inline uint16_t gprId(uint32_t r) { return r < 31 ? (uint16_t)(SB_GPR_BASE + r) : SB_NONE; }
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

/* (1.14.16) Sub-forms the reference cores distinguish; profileClass() maps
 * them. All latency/port/occupancy values live in the core's profile. */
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
    bool     rdIsSp, rs1IsSp, rs2IsSp, rs3IsSp, rt2IsSp;
    bool     writesFlags, readsFlags;
    bool     approx;
    bool     fence;
    bool     amo;
    bool     mulHigh;    /* (1.14.16) SMULH/UMULH */
    bool     mac;        /* (1.14.16) MADD/MSUB/SMADDL/UMADDL with an addend */
    bool     sqrt;       /* (1.14.16) FSQRT, not FDIV */
    bool     convert;    /* (1.14.16) FCVT/SCVTF/UCVTF between files or formats */
    bool     fcmp;       /* (1.14.16) FCMP/FCMPE */
    bool     wb;         /* base-register writeback */
    bool     wbPre;      /* the writeback happens before the transfer (pre-index) */
    bool     xrdIsDst;   /* an extra status destination (STXR) */
    bool     exclStore;  /* (1.14.15) STXR/STXP: an internal load feeds the conditional store */
    uint8_t  fpCat1;     /* FpOpCensus category + 1, 0 = not a counted FP op */
    uint8_t  fpLanes;    /* scalar operations the instruction performs */
    uint8_t  intW;       /* operand width in bits (census) */
    uint8_t  rd, rs1, rs2, rs3, rt2, xrd;
    uint8_t  rd2;        /* (1.14.15) second destination (CASP's Rs pair) */
    bool     rd2IsDst;
    uint8_t  term;       /* TermKind */
    uint32_t dbgOp;      /* the encoding, for the census/report */
    int64_t  imm;        /* branch/jump byte offset, or load/store offset */
    const char* mnem;    /* (1.14.15) form name, for the PIMID_DEBUG_CHECKS report */
    /* (1.14.15) QEMU 11.1.2 delivers one plugin memory callback per TCG memory
     * operation, not per architectural access: an integer LDP/STP pair is
     * one 128-bit (or one 64-bit) operation, a 128-bit LDR/STR is one
     * 16-byte operation, an FP/SIMD LDP/STP is two operations, an LD1/ST1
     * multiple structure is one operation per 8-byte beat, an LD2..LD4 is
     * one per element and structure register, an STXR/STXP is a load and a
     * conditional store. These arrays are those operations in callback
     * order; emitUops() turns each into one load/store micro-op. */
    struct MemAcc {
        uint8_t r0, r1;     /* register ids (0..31); r1 is used when two */
        uint8_t width;      /* bytes the callback covers (census only) */
        bool    f0, f1;     /* SIMD&FP register, not a GPR */
        bool    two;        /* this operation transfers two registers */
    };
    uint8_t nLoad, nStore;
    MemAcc  ldAcc[64], stAcc[64];
};

static inline void addLd(Decoded& d, uint8_t r, bool fp, uint8_t width) {
    if (d.nLoad < 64) {
        Decoded::MemAcc& a = d.ldAcc[d.nLoad++];
        a.r0 = r; a.r1 = 0; a.f0 = fp; a.f1 = false; a.two = false; a.width = width;
    }
}
static inline void addSt(Decoded& d, uint8_t r, bool fp, uint8_t width) {
    if (d.nStore < 64) {
        Decoded::MemAcc& a = d.stAcc[d.nStore++];
        a.r0 = r; a.r1 = 0; a.f0 = fp; a.f1 = false; a.two = false; a.width = width;
    }
}
static inline void addLdPair(Decoded& d, uint8_t r0, uint8_t r1, bool fp, uint8_t width) {
    if (d.nLoad < 64) {
        Decoded::MemAcc& a = d.ldAcc[d.nLoad++];
        a.r0 = r0; a.r1 = r1; a.f0 = fp; a.f1 = fp; a.two = true; a.width = width;
    }
}
static inline void addStPair(Decoded& d, uint8_t r0, uint8_t r1, bool fp, uint8_t width) {
    if (d.nStore < 64) {
        Decoded::MemAcc& a = d.stAcc[d.nStore++];
        a.r0 = r0; a.r1 = r1; a.f0 = fp; a.f1 = fp; a.two = true; a.width = width;
    }
}

/* ---- Unknown-encoding census ---- */
static std::mutex& unknownMu() { static std::mutex m; return m; }
static std::map<uint32_t, uint64_t>& unknownMap() { static std::map<uint32_t, uint64_t> m; return m; }
static uint64_t& decodedInsns() { static uint64_t n; return n; }
static uint64_t& decodedBlocks() { static uint64_t n; return n; }
static uint64_t& unknownInsns() { static uint64_t n; return n; }

static inline void noteUnknown(uint32_t w) {
    std::lock_guard<std::mutex> g(unknownMu());
    unknownMap()[w]++;
    unknownInsns()++;
}

/* One line per distinct unknown encoding, with its count. Called at plugin
 * exit when the guest is not x86-64. */
static inline void report() {
    std::lock_guard<std::mutex> g(unknownMu());
    fprintf(stderr, "[pe] decoder: aarch64 %lu static instructions in %lu blocks, %lu unknown in %zu distinct encoding(s)\n",
            (unsigned long)decodedInsns(), (unsigned long)decodedBlocks(),
            (unsigned long)unknownInsns(), unknownMap().size());
    uint32_t shown = 0;
    for (const auto& kv : unknownMap()) {
        if (shown++ >= 32) break;
        fprintf(stderr, "[pe] decoder:   unknown encoding 0x%08x: %lu instruction(s)\n",
                (unsigned)kv.first, (unsigned long)kv.second);
    }
}

/* ---- Encoding helpers ---- */
static inline uint32_t bits(uint32_t w, int hi, int lo) {
    return (w >> lo) & ((1u << (hi - lo + 1)) - 1);
}
static inline int32_t sext32(uint32_t v, int nbits) {
    const uint32_t m = 1u << (nbits - 1);
    return (int32_t)((v ^ m) - m);
}
static inline int64_t imm19(uint32_t w) { return (int64_t)sext32(bits(w, 23, 5), 19) << 2; }
static inline int64_t imm26(uint32_t w) { return (int64_t)sext32(bits(w, 25, 0), 26) << 2; }
static inline int64_t imm14(uint32_t w) { return (int64_t)sext32(bits(w, 18, 5), 14) << 2; }

static inline bool isHint(uint32_t w) { return (w & 0xfffff01f) == 0xd503201f; }
static inline bool isBarrier(uint32_t w) {
    return (w & 0xfffff09f) == 0xd503309f ||   /* DSB */
           (w & 0xfffff09f) == 0xd50330bf ||   /* DMB */
           (w & 0xfffff0ff) == 0xd50330df;     /* ISB */
}

/* ---- Classifier helpers ---- */
static inline void setAlu(Decoded& d, uint8_t rd, uint8_t rn, uint8_t rm, bool sf,
                          bool setFlags, bool readFlags) {
    d.cls = C_ALU;
    d.intW = (uint8_t)(sf ? 64 : 32);
    d.rd = rd; d.rdIsDst = (rd != 31);
    d.rs1 = rn; d.rs1IsSrc = (rn != 31);
    d.rs2 = rm; d.rs2IsSrc = (rm != 31);
    d.writesFlags = setFlags;
    d.readsFlags = readFlags;
}
static inline void setFlagsOnly(Decoded& d, uint8_t rn, uint8_t rm, bool sf) {
    d.cls = C_ALU;
    d.intW = (uint8_t)(sf ? 64 : 32);
    d.rs1 = rn; d.rs1IsSrc = (rn != 31);
    d.rs2 = rm; d.rs2IsSrc = (rm != 31);
    d.writesFlags = true;
}
static inline void setFp2(Decoded& d, OpClass c, uint8_t cat, uint8_t lanes, bool dbl,
                          uint8_t rd, uint8_t rn, uint8_t rm) {
    d.cls = c;
    d.intW = (uint8_t)(dbl ? 64 : 32);
    d.rd = rd; d.rdIsDst = true; d.rdIsFloat = true;
    d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsFloat = true;
    d.rs2 = rm; d.rs2IsSrc = true; d.rs2IsFloat = true;
    d.fpCat1 = cat ? (uint8_t)(cat + 1) : 0;
    d.fpLanes = lanes;
}

/* ---- Data processing -- immediate ---- */
static inline void dpImm(uint32_t w, Decoded& d) {
    const uint32_t rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    const bool sf = bits(w, 31, 31) != 0;
    if ((w & 0x1f000000) == 0x10000000) {   /* ADR / ADRP */
        const bool page = bits(w, 31, 31) != 0;
        int64_t imm = ((int64_t)bits(w, 23, 5) << 2) | bits(w, 30, 29);
        imm = (int64_t)sext32((uint32_t)imm, 21);
        if (page) imm <<= 12;
        d.cls = C_LEA; d.intW = 64;
        d.rd = rd; d.rdIsDst = true;
        d.imm = imm;
        return;
    }
    if ((w & 0x1f000000) == 0x11000000) {   /* ADD/ADDS/SUB/SUBS (immediate) */
        const bool op = bits(w, 30, 30) != 0;   /* SUB when 1 */
        const bool s = bits(w, 29, 29) != 0;
        uint32_t imm = bits(w, 21, 10);
        if (bits(w, 22, 22)) imm <<= 12;
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
        d.writesFlags = s;
        if (s) { d.rdIsDst = (rd != 31); d.rdIsSp = false; }   /* Rd = XZR: flags only */
        else { d.rdIsDst = true; d.rdIsSp = (rd == 31); }       /* Rd = SP */
        d.rd = rd;
        (void)op;
        return;
    }
    if ((w & 0x1f800000) == 0x12000000) {   /* AND/ORR/EOR/ANDS (immediate) */
        const uint32_t opc = bits(w, 30, 29);
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31);
        d.rs1 = rn; d.rs1IsSrc = (rn != 31);
        d.writesFlags = (opc == 3);
        (void)rm;
        return;
    }
    if ((w & 0x1f800000) == 0x12800000) {   /* MOVN/MOVZ/MOVK */
        d.cls = C_MOV; d.isPureMove = true; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31);
        return;
    }
    if ((w & 0x1f800000) == 0x13000000) {   /* SBFM/BFM/UBFM */
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31);
        d.rs1 = rn; d.rs1IsSrc = true;
        d.rdIsSrc = (rd == rn);   /* BFM reads the destination as its first source */
        return;
    }
    if ((w & 0x1f800000) == 0x13800000) {   /* EXTR */
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31);
        d.rs1 = rn; d.rs1IsSrc = true;
        d.rs2 = rm; d.rs2IsSrc = true;
        return;
    }
    d.cls = C_GENERIC; d.approx = true;
}

/* ---- Branches, exceptions and system instructions ---- */
static inline void branchSys(uint32_t w, Decoded& d) {
    const uint32_t rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    if ((w & 0x7c000000) == 0x14000000) {   /* B / BL */
        const bool bl = bits(w, 31, 31) != 0;
        d.cls = C_BRANCH;
        d.term = (uint8_t)(bl ? TERM_DIR_CALL : TERM_DIR_JMP);
        d.imm = imm26(w);
        if (bl) { d.rd = 30; d.rdIsDst = true; }
        return;
    }
    if ((w & 0xff000010) == 0x54000000) {   /* B.cond */
        d.cls = C_BRANCH; d.term = TERM_COND;
        d.imm = imm19(w);
        d.readsFlags = true;
        return;
    }
    if ((w & 0x7e000000) == 0x34000000) {   /* CBZ / CBNZ */
        d.cls = C_BRANCH; d.term = TERM_COND;
        d.imm = imm19(w);
        d.rs1 = rd; d.rs1IsSrc = (rd != 31);
        return;
    }
    if ((w & 0x7e000000) == 0x36000000) {   /* TBZ / TBNZ */
        d.cls = C_BRANCH; d.term = TERM_COND;
        d.imm = imm14(w);
        d.rs1 = rd; d.rs1IsSrc = (rd != 31);
        return;
    }
    if ((w & 0xfffffc1f) == 0xd61f0000 ||
        (w & 0xfffffc1f) == 0xd63f0000 ||
        (w & 0xfffffc1f) == 0xd65f0000) {   /* BR / BLR / RET */
        const uint32_t op = (w >> 21) & 7;
        d.cls = C_BRANCH;
        d.term = (uint8_t)(op == 0 ? TERM_IND_JMP : op == 1 ? TERM_IND_CALL : TERM_RET);
        d.rs1 = rn; d.rs1IsSrc = (rn != 31);
        if (op == 1) { d.rd = 30; d.rdIsDst = true; }
        d.dbgOp = w;
        return;
    }
    if (isBarrier(w)) {   /* DMB / DSB / ISB */
        d.cls = C_FENCE; d.fence = true;
        return;
    }
    if ((w & 0xff000000) == 0xd4000000) {   /* SVC / HVC / SMC / BRK / HLT */
        d.cls = C_NOP;
        return;
    }
    if ((w & 0xfff00000) == 0xd5300000) {   /* MRS */
        d.cls = C_MOV; d.isPureMove = true; d.intW = 64;
        d.rd = rd; d.rdIsDst = (rd != 31);
        const uint32_t sys = w & 0xffff;
        if (sys == 0x4200) {   /* NZCV */
            d.cls = C_ALU; d.isPureMove = false; d.readsFlags = true;
        }
        return;
    }
    if ((w & 0xfff00000) == 0xd5100000) {   /* MSR (register) */
        d.cls = C_ALU; d.intW = 64;
        d.rs1 = rd; d.rs1IsSrc = (rd != 31);
        if ((w & 0xffff) == 0x4200) d.writesFlags = true;   /* MSR NZCV */
        return;
    }
    if ((w & 0xffc00000) == 0xd5000000) {   /* SYS/SYSL and MSR (immediate) */
        d.cls = C_ALU; d.intW = 64;
        return;
    }
    d.cls = C_GENERIC; d.approx = true;
}

/* ---- Data processing -- register ---- */
static inline void dpReg(uint32_t w, Decoded& d) {
    const uint32_t rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    const bool sf = bits(w, 31, 31) != 0;

    if ((w & 0x1f000000) == 0x0a000000) {   /* logical (shifted register) */
        const uint32_t opc = bits(w, 30, 29);
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31 || opc == 3);
        d.rs1 = rn; d.rs1IsSrc = (rn != 31) && !(opc == 1 && rn == 31);
        d.rs2 = rm; d.rs2IsSrc = (rm != 31);
        d.writesFlags = (opc == 3);
        if (opc == 1 && rn == 31) { d.cls = C_MOV; d.isPureMove = true; }   /* MOV alias */
        return;
    }
    if ((w & 0x1f200000) == 0x0b000000) {   /* add/sub (shifted register) */
        const bool s = bits(w, 29, 29) != 0;
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31);
        d.rs1 = rn; d.rs1IsSrc = (rn != 31);
        d.rs2 = rm; d.rs2IsSrc = (rm != 31);
        d.writesFlags = s;
        return;
    }
    if ((w & 0x1f200000) == 0x0b200000) {   /* add/sub (extended register) */
        const bool s = bits(w, 29, 29) != 0;
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = true; d.rdIsSp = (rd == 31 && !s);
        if (s) d.rdIsDst = (rd != 31);
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
        d.rs2 = rm; d.rs2IsSrc = (rm != 31);
        d.writesFlags = s;
        return;
    }
    if ((w & 0x7fe0fc00) == 0x1a000000 || (w & 0x7fe0fc00) == 0x3a000000 ||
        (w & 0x7fe0fc00) == 0x5a000000 || (w & 0x7fe0fc00) == 0x7a000000) {   /* ADC/ADCS/SBC/SBCS */
        const uint32_t opc = bits(w, 30, 29);
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31);
        d.rs1 = rn; d.rs1IsSrc = (rn != 31);
        d.rs2 = rm; d.rs2IsSrc = (rm != 31);
        d.readsFlags = true;
        d.writesFlags = (opc & 1) != 0;
        return;
    }
    if (((w & 0x7fe00800) == 0x1a800000 || (w & 0x7fe00800) == 0x5a800000) &&
        bits(w, 23, 21) == 4) {   /* CSEL/CSINC/CSINV/CSNEG */
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31);
        d.rs1 = rn; d.rs1IsSrc = (rn != 31);
        d.rs2 = rm; d.rs2IsSrc = (rm != 31);
        d.readsFlags = true;
        return;
    }
    if ((w & 0x3fe00400) == 0x3a400000) {   /* CCMP / CCMN */
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rs1 = rn; d.rs1IsSrc = (rn != 31);
        if (bits(w, 11, 11)) { d.rs2 = rm; d.rs2IsSrc = (rm != 31); }   /* register form */
        d.readsFlags = true;
        d.writesFlags = true;
        return;
    }
    if ((w & 0x7f000000) == 0x1b000000) {   /* MADD/MSUB/SMADDL/UMADDL/SMULH/UMULH */
        const uint32_t op = bits(w, 23, 21);
        const uint32_t ra = bits(w, 14, 10);
        d.cls = C_IMUL;
        d.mulHigh = (op == 4 || op == 7);   /* SMULH / UMULH */
        d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31);
        d.rs1 = rn; d.rs1IsSrc = (rn != 31);
        d.rs2 = rm; d.rs2IsSrc = (rm != 31);
        if (op == 0 || op == 1 || op == 5) {   /* the addend forms read Ra */
            d.rs3 = ra; d.rs3IsSrc = (ra != 31);
            d.mac = (ra != 31);
        }
        return;
    }
    if ((w & 0x7fe00000) == 0x1ac00000) {   /* 2-source: divide, shifts, CRC */
        const uint32_t op = bits(w, 15, 10);
        const bool div = (op == 0x02 || op == 0x03);
        d.cls = div ? C_IDIV : C_ALU;
        d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31);
        d.rs1 = rn; d.rs1IsSrc = (rn != 31);
        d.rs2 = rm; d.rs2IsSrc = (rm != 31);
        return;
    }
    if ((w & 0x7fe00000) == 0x5ac00000) {   /* 1-source: RBIT/REV/CLZ/... */
        d.cls = C_ALU; d.intW = (uint8_t)(sf ? 64 : 32);
        d.rd = rd; d.rdIsDst = (rd != 31);
        d.rs1 = rn; d.rs1IsSrc = (rn != 31);
        return;
    }
    d.cls = C_GENERIC; d.approx = true;
}

/* ---- Loads and stores ---- */
static inline void ldst(uint32_t w, Decoded& d) {
    const uint32_t rt = bits(w, 4, 0), rn = bits(w, 9, 5), rt2 = bits(w, 14, 10);

    if ((w & 0x3f000000) == 0x18000000 || (w & 0x3f000000) == 0x1c000000) {   /* load register (literal) */
        const bool v = bits(w, 26, 26) != 0;
        const uint32_t opc = bits(w, 31, 30);
        if (!v && opc == 3) { d.cls = C_NOP; d.mnem = "PRFM"; return; }   /* PRFM (literal) */
        if (v && opc == 3) { d.cls = C_GENERIC; d.approx = true; d.mnem = "unknown"; return; }
        d.cls = v ? C_VECMOV : C_MOV; d.isPureMove = true; d.mem = MEM_LOAD;
        d.rd = rt; d.rdIsDst = true;
        d.imm = imm19(w);
        d.intW = (uint8_t)(v ? (opc == 0 ? 32 : opc == 1 ? 64 : 128) : 64);
        d.mnem = v ? "LDR-literal-V" : "LDR-literal";
        addLd(d, rt, v, (uint8_t)(v ? (4u << opc) : (opc == 1 ? 8u : 4u)));
        return;
    }
    if ((w & 0x3a000000) == 0x28000000) {   /* STP/LDP, signed offset / pre / post */
        const bool v = bits(w, 26, 26) != 0;
        const bool l = bits(w, 22, 22) != 0;
        const uint32_t mode = bits(w, 24, 23);
        const uint32_t size = bits(w, 31, 30);
        d.cls = v ? C_VECMOV : C_MOV;
        d.isPureMove = true;
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
        d.rd = rt; d.rdIsDst = l; d.rdIsFloat = v;
        d.rt2 = rt2;
        d.imm = (int64_t)sext32(bits(w, 21, 15), 7) << (2 + size);
        d.wb = (mode == 1 || mode == 3);
        d.wbPre = (mode == 3);
        if (v) {
            /* (1.14.15) QEMU's trans_LDP_v/trans_STP_v issue two separate accesses, one
             * per SIMD&FP register, of 4 (S), 8 (D) or 16 (Q) bytes. */
            const uint8_t width = (uint8_t)(4u << size);
            d.intW = (uint8_t)(width * 8);
            d.mnem = l ? (size == 0 ? "LDP-S" : size == 1 ? "LDP-D" : "LDP-Q")
                       : (size == 0 ? "STP-S" : size == 1 ? "STP-D" : "STP-Q");
            if (l) {
                d.mem = MEM_LOAD;
                addLd(d, rt, true, width); addLd(d, rt2, true, width);
            } else {
                d.mem = MEM_STORE;
                addSt(d, rt, true, width); addSt(d, rt2, true, width);
            }
        } else {
            /* (1.14.15) QEMU's trans_LDP/trans_STP merge an integer pair into ONE
             * memory operation: 8 bytes for two W registers (and LDPSW) and
             * 16 bytes for two X registers. */
            const uint8_t width = (uint8_t)(size == 2 ? 16 : 8);
            d.intW = (uint8_t)(size == 0 ? 32 : 64);
            d.mnem = l ? (size == 0 ? "LDP-W" : size == 1 ? "LDPSW" : "LDP-X")
                       : (size == 0 ? "STP-W" : "STP-X");
            if (l) {
                d.mem = MEM_LOAD;
                addLdPair(d, rt, rt2, false, width);
            } else {
                d.mem = MEM_STORE;
                addStPair(d, rt, rt2, false, width);
            }
        }
        return;
    }
    if ((w & 0x3f000000) == 0x0c000000) {   /* AdvSIMD load/store multiple structures */
        const bool q = bits(w, 30, 30) != 0;
        const bool p = bits(w, 23, 23) != 0;
        const bool l = bits(w, 22, 22) != 0;
        const uint32_t rm = bits(w, 20, 16);
        const uint32_t opcode = bits(w, 15, 12);
        const uint32_t size = bits(w, 11, 10);
        uint32_t rpt = 0, selem = 0;
        switch (opcode) {
            case 0:  rpt = 1; selem = 4; break;   /* LD4/ST4 */
            case 2:  rpt = 4; selem = 1; break;   /* LD1/ST1, four registers */
            case 4:  rpt = 1; selem = 3; break;   /* LD3/ST3 */
            case 6:  rpt = 3; selem = 1; break;   /* LD1/ST1, three registers */
            case 7:  rpt = 1; selem = 1; break;   /* LD1/ST1, one register */
            case 8:  rpt = 1; selem = 2; break;   /* LD2/ST2 */
            case 10: rpt = 2; selem = 1; break;   /* LD1/ST1, two registers */
            default: d.cls = C_GENERIC; d.approx = true; d.mnem = "unknown"; return;
        }
        d.cls = C_VECMOV; d.isPureMove = true;
        d.mem = l ? MEM_LOAD : MEM_STORE;
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
        d.rd = rt; d.rdIsDst = l; d.rdIsFloat = true;
        d.intW = q ? 128 : 64;
        d.wb = p;
        (void)rm;
        d.mnem = (selem == 1) ? (l ? "LD1-mult" : "ST1-mult")
                              : (selem == 2 ? (l ? "LD2-mult" : "ST2-mult")
                                            : (selem == 3 ? (l ? "LD3-mult" : "ST3-mult")
                                                          : (l ? "LD4-mult" : "ST4-mult")));
        if (selem == 1) {
            /* (1.14.15) Consecutive elements of one structure are promoted to 8-byte
             * operations on a little-endian guest: two beats for Q, one for
             * the 64-bit forms. */
            const uint32_t beats = q ? 2 : 1;
            for (uint32_t r = 0; r < rpt; r++)
                for (uint32_t e = 0; e < beats; e++) {
                    const uint8_t reg = (uint8_t)((rt + r) & 31);
                    if (l) addLd(d, reg, true, 8); else addSt(d, reg, true, 8);
                }
        } else {
            const uint32_t elements = (q ? 16u : 8u) >> size;
            const uint8_t width = (uint8_t)(1u << size);
            for (uint32_t r = 0; r < rpt; r++)
                for (uint32_t e = 0; e < elements; e++)
                    for (uint32_t xs = 0; xs < selem; xs++) {
                        const uint8_t reg = (uint8_t)((rt + r + xs) & 31);
                        if (l) addLd(d, reg, true, width); else addSt(d, reg, true, width);
                    }
        }
        return;
    }
    if ((w & 0x3f000000) == 0x0d000000) {   /* AdvSIMD load/store single structure */
        const bool p = bits(w, 23, 23) != 0;
        const bool l = bits(w, 22, 22) != 0;
        const uint32_t rm = bits(w, 20, 16);
        const uint32_t selem = 1u + 2u * bits(w, 13, 13) + bits(w, 21, 21);
        const uint32_t scale = bits(w, 11, 10);
        const bool repl = bits(w, 22, 22) && bits(w, 15, 14) == 3 && bits(w, 12, 12) == 0;
        d.cls = C_VECMOV; d.isPureMove = true;
        d.mem = l ? MEM_LOAD : MEM_STORE;
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
        d.rd = rt; d.rdIsDst = l; d.rdIsFloat = true;
        d.intW = 64;
        d.wb = p;
        (void)rm;
        d.mnem = repl ? (l ? "LD1R-repl" : "ST1R-repl")
                      : (l ? (selem == 1 ? "LD1-lane" : selem == 2 ? "LD2-lane" : selem == 3 ? "LD3-lane" : "LD4-lane")
                           : (selem == 1 ? "ST1-lane" : selem == 2 ? "ST2-lane" : selem == 3 ? "ST3-lane" : "ST4-lane"));
        /* (1.14.15) One access per structure register, of the addressed element size. */
        for (uint32_t xs = 0; xs < selem; xs++) {
            const uint8_t reg = (uint8_t)((rt + xs) & 31);
            if (l) addLd(d, reg, true, (uint8_t)(1u << scale));
            else   addSt(d, reg, true, (uint8_t)(1u << scale));
        }
        return;
    }
    if ((w & 0x3f000000) == 0x08000000) {   /* load/store exclusive, CAS */
        const uint32_t op = bits(w, 23, 21);
        const uint32_t size = bits(w, 31, 30);
        d.fence = true;
        if (op == 0 || op == 4) {   /* STXR/STLXR (op 0), STLR/STLLR (op 4) */
            const uint8_t width = (uint8_t)(1u << size);
            d.cls = C_MOV; d.isPureMove = true;
            d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
            d.rd = rt; d.rdIsDst = false;
            d.intW = (uint8_t)(8u << size);
            d.mnem = (op == 0) ? "STXR" : "STLR";
            if (op == 0) {
                /* (1.14.15) QEMU implements STXR as a compare-and-swap: a load of the
                 * monitored word, then a conditional store. */
                d.mem = MEM_RMW; d.exclStore = true;
                addLd(d, rt, false, width);
                addSt(d, rt, false, width);
                const uint32_t rs = bits(w, 20, 16);
                if (rs != 31) { d.xrd = (uint8_t)rs; d.xrdIsDst = true; }
            } else {
                d.mem = MEM_STORE;
                addSt(d, rt, false, width);
            }
            return;
        }
        if (op == 2 || op == 6) {   /* LDXR/LDAXR (op 2), LDAR/LDLAR (op 6) */
            d.cls = C_MOV; d.isPureMove = true; d.mem = MEM_LOAD;
            d.rd = rt; d.rdIsDst = (rt != 31);
            d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
            d.intW = (uint8_t)(8u << size);
            d.mnem = (op == 2) ? "LDXR" : "LDAR";
            addLd(d, rt, false, (uint8_t)(1u << size));
            return;
        }
        if ((op == 1 || op == 3) && bits(w, 31, 31)) {   /* STXP / LDXP */
            const bool l = (op == 3);
            const uint8_t width = (uint8_t)(size == 3 ? 16 : 8);
            d.cls = C_MOV; d.isPureMove = true;
            d.mem = l ? MEM_LOAD : MEM_RMW;
            d.rd = rt; d.rdIsDst = l;
            d.rt2 = rt2;
            d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
            d.intW = (uint8_t)(8u << size);
            d.mnem = l ? "LDXP" : "STXP";
            if (l) {
                addLdPair(d, rt, rt2, false, width);
            } else {
                d.exclStore = true;
                addLdPair(d, rt, rt2, false, width);
                addStPair(d, rt, rt2, false, width);
            }
            return;
        }
        if (op == 1 || op == 3) {   /* CASP: one 128/64-bit compare-and-swap */
            const uint32_t rs = bits(w, 20, 16);
            const bool pair64 = bits(w, 30, 30) != 0;
            const uint8_t width = pair64 ? 16 : 8;
            d.cls = C_ALU; d.amo = true;
            d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
            d.rs2 = (uint8_t)rs; d.rs2IsSrc = true;
            d.rs3 = (uint8_t)rt; d.rs3IsSrc = (rt != 31);
            d.rd = (uint8_t)rs; d.rdIsDst = true;
            d.rd2 = (uint8_t)((rs + 1) & 31); d.rd2IsDst = true;
            d.intW = pair64 ? 64 : 32;
            d.mnem = "CASP";
            addLd(d, rt, false, width);
            addSt(d, rt, false, width);
            return;
        }
        if (op == 5) {   /* CAS / CASA / CASL */
            const uint32_t rs = bits(w, 20, 16);
            d.cls = C_ALU; d.amo = true;
            d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
            d.rs2 = (uint8_t)rs; d.rs2IsSrc = true;
            d.rs3 = (uint8_t)rt; d.rs3IsSrc = (rt != 31);
            d.rd = (uint8_t)rs; d.rdIsDst = (rs != 31);
            d.intW = (uint8_t)(8u << size);
            d.mnem = "CAS";
            addLd(d, rt, false, (uint8_t)(1u << size));
            addSt(d, rt, false, (uint8_t)(1u << size));
            return;
        }
        d.cls = C_GENERIC; d.approx = true; d.mnem = "unknown";
        return;
    }
    if ((w & 0x3f200c00) == 0x38200000 && bits(w, 15, 12) <= 8) {   /* LSE atomics: LDADD..SWP */
        const uint32_t rs = bits(w, 20, 16);
        d.cls = C_ALU; d.amo = true; d.fence = true;
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
        d.rs2 = (uint8_t)rs; d.rs2IsSrc = true;
        d.rd = rt; d.rdIsDst = (rt != 31);
        d.intW = (uint8_t)(8u << bits(w, 31, 30));
        d.mnem = "LSE-atomic";
        addLd(d, rt, false, (uint8_t)(1u << bits(w, 31, 30)));
        addSt(d, rt, false, (uint8_t)(1u << bits(w, 31, 30)));
        return;
    }
    if ((w & 0x3a000000) == 0x38000000) {   /* single-register load/store */
        const bool v = bits(w, 26, 26) != 0;
        const uint32_t size = bits(w, 31, 30);
        const uint32_t opc = bits(w, 23, 22);
        const uint32_t mode = bits(w, 25, 24);
        /* For SIMD&FP the Q forms use opc 2 (store) and 3 (load) with size 0;
         * the shorter forms use opc 0/1 with the size field selecting B/H/S/D. */
        const bool vq = v && size == 0 && opc >= 2;
        const bool l = v ? (vq ? opc == 3 : opc == 1) : (opc != 0);
        if (!v && size == 3 && opc == 2) { d.cls = C_NOP; d.mnem = "PRFM"; return; }   /* PRFM */
        if (v && !vq && opc >= 2) { d.cls = C_GENERIC; d.approx = true; d.mnem = "unknown"; return; }
        d.cls = v ? C_VECMOV : C_MOV;
        d.isPureMove = true;
        d.mem = l ? MEM_LOAD : MEM_STORE;
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsSp = (rn == 31);
        d.rd = rt; d.rdIsDst = l; d.rdIsFloat = v;
        d.intW = v ? (uint8_t)(vq ? 128 : (8u << size)) : (uint8_t)(8u << size);
        d.mnem = v ? (l ? "LDR-V" : "STR-V") : (l ? "LDR" : "STR");
        const uint8_t width = v ? (uint8_t)(vq ? 16 : (1u << size)) : (uint8_t)(1u << size);
        d.wb = false;
        if (l) addLd(d, rt, v, width); else addSt(d, rt, v, width);
        if (mode == 1) {   /* unsigned immediate */
            d.imm = (int64_t)bits(w, 21, 10) << size;
        } else if (mode == 0 && bits(w, 21, 21)) {   /* register offset */
            d.rs2 = (uint8_t)bits(w, 20, 16); d.rs2IsSrc = (d.rs2 != 31);
            d.imm = 0;
        } else {
            d.imm = (int64_t)sext32(bits(w, 20, 12), 9);
            if (mode == 0) {
                const uint32_t wbop = bits(w, 11, 10);
                if (wbop == 1 || wbop == 3) d.wb = true;
                d.wbPre = (wbop == 3);
            } else if (mode == 3) {
                d.wb = true;
                d.wbPre = true;
            }
        }
        return;
    }
    d.cls = C_GENERIC; d.approx = true; d.mnem = "unknown";
}

/* ---- Scalar floating point ---- */
static inline void scalarFp(uint32_t w, Decoded& d) {
    const uint32_t rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    const uint32_t type = bits(w, 23, 22);   /* 0 S, 1 D, 3 H */
    const uint8_t prec = (uint8_t)(type == 1 ? 64 : type == 0 ? 32 : 16);

    if ((w & 0x1f000000) == 0x1f000000) {   /* FMADD/FMSUB/FNMADD/FNMSUB */
        const uint32_t ra = bits(w, 14, 10);
        d.cls = C_FMA;
        d.intW = prec;
        d.rd = rd; d.rdIsDst = true; d.rdIsFloat = true;
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsFloat = true;
        d.rs2 = rm; d.rs2IsSrc = true; d.rs2IsFloat = true;
        d.rs3 = ra; d.rs3IsSrc = true; d.rs3IsFloat = true;
        if (type == 0) { d.fpCat1 = 5; }        /* FmaS */
        else if (type == 1) { d.fpCat1 = 6; }   /* FmaD */
        d.fpLanes = 1;
        return;
    }

    const uint32_t opc = bits(w, 15, 10);
    if (bits(w, 11, 10) == 3) {   /* FCSEL */
        d.cls = C_VECALU; d.intW = prec;
        d.rd = rd; d.rdIsDst = true; d.rdIsFloat = true;
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsFloat = true;
        d.rs2 = rm; d.rs2IsSrc = true; d.rs2IsFloat = true;
        d.readsFlags = true;
        return;
    }
    if (bits(w, 14, 10) == 0x10) {   /* 1-source: FMOV/FABS/FNEG/FSQRT/FRINT */
        const bool sqrtS = ((w & 0xfffffc00u) == 0x1e21c000u);
        const bool sqrtD = ((w & 0xfffffc00u) == 0x1e61c000u);
        const bool mov = (bits(w, 20, 15) == 0);
        d.cls = (sqrtS || sqrtD) ? C_FDIV : (mov ? C_VECMOV : C_VECALU);
        d.sqrt = (sqrtS || sqrtD);
        d.isPureMove = mov;
        d.intW = prec;
        d.rd = rd; d.rdIsDst = true; d.rdIsFloat = true;
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsFloat = true;
        if (sqrtS) d.fpCat1 = 7;        /* DivS */
        else if (sqrtD) d.fpCat1 = 8;   /* DivD */
        d.fpLanes = 1;
        return;
    }
    if (bits(w, 14, 10) == 0) {   /* conversions between FP and general registers */
        const uint32_t gop = bits(w, 20, 15);
        const bool movWS = ((w & 0xfffffc00u) == 0x1e260000u);
        const bool movSW = ((w & 0xfffffc00u) == 0x1e270000u);
        const bool movXD = ((w & 0xfffffc00u) == 0x9e660000u);
        const bool movDX = ((w & 0xfffffc00u) == 0x9e670000u);
        if (movWS || movXD) {   /* FP -> general */
            d.cls = C_VECMOV; d.isPureMove = true;
            d.rd = rd; d.rdIsDst = true;
            d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsFloat = true;
            d.intW = 64;
            return;
        }
        if (movSW || movDX) {   /* general -> FP */
            d.cls = C_VECMOV; d.isPureMove = true;
            d.rd = rd; d.rdIsDst = true; d.rdIsFloat = true;
            d.rs1 = rn; d.rs1IsSrc = true;
            d.intW = 64;
            return;
        }
        const bool toFp = (gop == 0x22 || gop == 0x23);   /* SCVTF / UCVTF */
        d.cls = C_VECALU; d.convert = true; d.intW = prec;
        d.rd = rd; d.rdIsDst = true;
        d.rs1 = rn; d.rs1IsSrc = true;
        if (toFp) { d.rdIsFloat = true; }
        else { d.rs1IsFloat = true; }
        return;
    }
    /* two-source floating point */
    switch (opc) {
        case 0x02: d.cls = C_FMUL; if (type == 0) d.fpCat1 = 2; else if (type == 1) d.fpCat1 = 4; break;   /* MulS/MulD */
        case 0x06: d.cls = C_FDIV; if (type == 0) d.fpCat1 = 7; else if (type == 1) d.fpCat1 = 8; break;   /* DivS/DivD */
        case 0x0a: case 0x0e: d.cls = C_FADD; if (type == 0) d.fpCat1 = 1; else if (type == 1) d.fpCat1 = 3; break;   /* AddS/AddD */
        case 0x08:   /* FCMP / FCMPE */
            d.cls = C_VECALU; d.fcmp = true; d.intW = prec;
            d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsFloat = true;
            d.rs2 = rm; d.rs2IsSrc = true; d.rs2IsFloat = true;
            d.writesFlags = true;
            d.fpLanes = 1;
            return;
        default:
            d.cls = C_VECALU;
            break;
    }
    d.intW = prec;
    d.rd = rd; d.rdIsDst = true; d.rdIsFloat = true;
    d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsFloat = true;
    d.rs2 = rm; d.rs2IsSrc = true; d.rs2IsFloat = true;
    d.fpLanes = 1;
}

/* ---- Advanced SIMD ---- */
static inline void simd(uint32_t w, Decoded& d) {
    const uint32_t rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    const uint32_t opc = bits(w, 15, 10);
    const uint32_t sub = bits(w, 29, 28);  /* 0: FADD/FMLA/FMULX, 2: FMUL/FDIV/... */
    const bool q = bits(w, 30, 30) != 0;
    /* bit23 selects the negated form (FSUB/FMLS); bit22 is the precision. */
    const bool dbl = bits(w, 22, 22) != 0;
    const uint8_t lanes = (uint8_t)(dbl ? (q ? 2 : 1) : (q ? 4 : 2));
    const bool neg = bits(w, 23, 23) != 0; /* FSUB vs FADD, FMLS vs FMLA */

    if ((w & 0x1f000000) == 0x0f000000) {   /* modified immediate / shift by immediate */
        if (bits(w, 23, 21) == 0) {
            d.cls = C_VECMOV; d.isPureMove = true;
            d.rd = rd; d.rdIsDst = true; d.rdIsFloat = true;
            d.intW = 64;
        } else {
            d.cls = C_VECALU;
            d.rd = rd; d.rdIsDst = true; d.rdIsFloat = true;
            d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsFloat = true;
            d.intW = 64;
        }
        return;
    }
    if ((w & 0x1f000000) == 0x0e000000) {   /* three same / two misc / copy */
        bool fp2 = false;
        if (sub == 0) {
            switch (opc) {
                case 0x35:   /* FADD / FSUB */
                    d.cls = C_FADD; fp2 = true;
                    d.fpCat1 = (uint8_t)(dbl ? 3 : 1);   /* AddD/AddS */
                    break;
                case 0x33:   /* FMLA / FMLS: the destination is the accumulator */
                    d.cls = C_FMA; fp2 = true;
                    d.fpCat1 = (uint8_t)(dbl ? 6 : 5);   /* FmaD/FmaS */
                    d.rdIsSrc = true;
                    break;
                case 0x37:   /* FMULX */
                    d.cls = C_FMUL; fp2 = true;
                    d.fpCat1 = (uint8_t)(dbl ? 4 : 2);
                    break;
                default:
                    break;
            }
        } else if (sub == 2) {
            switch (opc) {
                case 0x37:   /* FMUL (the U form) */
                    d.cls = C_FMUL; fp2 = true;
                    d.fpCat1 = (uint8_t)(dbl ? 4 : 2);
                    break;
                case 0x3f:   /* FDIV (the U form) */
                    d.cls = C_FDIV; fp2 = true;
                    d.fpCat1 = (uint8_t)(dbl ? 8 : 7);
                    break;
                default:
                    break;
            }
        }
        if (!fp2) {
            d.cls = (bits(w, 23, 21) == 0 && sub == 0) ? C_VECMOV : C_VECALU;
            d.isPureMove = (d.cls == C_VECMOV);
        }
        d.intW = (uint8_t)(dbl ? 64 : 32);
        d.rd = rd; d.rdIsDst = true; d.rdIsFloat = true;
        d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsFloat = true;
        d.rs2 = rm; d.rs2IsSrc = (d.cls != C_VECMOV); d.rs2IsFloat = true;
        d.fpLanes = fp2 ? lanes : 1;
        (void)neg;
        return;
    }
    /* two-register miscellaneous, across lanes, permute and copy */
    d.cls = C_VECALU;
    d.intW = 64;
    d.rd = rd; d.rdIsDst = true; d.rdIsFloat = true;
    d.rs1 = rn; d.rs1IsSrc = true; d.rs1IsFloat = true;
    if (bits(w, 23, 22) != 2) {   /* the three-register forms read Rm */
        d.rs2 = rm; d.rs2IsSrc = true; d.rs2IsFloat = true;
    }
    d.fpLanes = 1;
}

static inline void fpSimd(uint32_t w, Decoded& d) {
    if ((w & 0x1f000000) == 0x1f000000) { scalarFp(w, d); return; }
    /* 0x1E is the 32/64-bit register form, 0x9E the X<->D form: bit31 differs. */
    if ((w & 0x5f000000) == 0x1e000000) { scalarFp(w, d); return; }
    if ((w & 0x9f000000) == 0x0e000000 || (w & 0x9f000000) == 0x0f000000) { simd(w, d); return; }
    d.cls = C_GENERIC; d.approx = true;
}

/* ---- The classifier ---- */
static inline void decodeWord(uint32_t w, Decoded& d) {
    d.dbgOp = w;
    d.intW = 64;
    if (isHint(w)) {   /* NOP / YIELD and every unallocated HINT: no architectural effect */
        d.cls = C_NOP;
        return;
    }
    const uint32_t op0 = (w >> 25) & 0xf;
    if (op0 == 8 || op0 == 9) { dpImm(w, d); return; }
    if (op0 == 10 || op0 == 11) { branchSys(w, d); return; }
    if (op0 == 4 || op0 == 6 || op0 == 12 || op0 == 14) { ldst(w, d); return; }
    if (op0 == 5 || op0 == 13) { dpReg(w, d); return; }
    if (op0 == 7 || op0 == 15) { fpSimd(w, d); return; }
    d.cls = C_GENERIC; d.approx = true;
}

/* (1.14.15) Decode one guest instruction (A64 instructions are 4 bytes) without
 * touching the census: the PIMID_DEBUG_CHECKS memory-access check decodes a
 * block a second time and must not change the printed decoder counts. */
static inline const char* className(OpClass c) {
    switch (c) {
        case C_ALU: return "ALU";
        case C_MOV: return "MOV";
        case C_LEA: return "LEA";
        case C_IMUL: return "IMUL";
        case C_IDIV: return "IDIV";
        case C_FADD: return "FADD";
        case C_FMUL: return "FMUL";
        case C_FDIV: return "FDIV";
        case C_FMA: return "FMA";
        case C_VECMOV: return "VECMOV";
        case C_VECALU: return "VECALU";
        case C_BRANCH: return "BRANCH";
        case C_NOP: return "NOP";
        case C_FENCE: return "FENCE";
        default: return "GENERIC";
    }
}

static inline void decodeInstr(const uint8_t* b, uint32_t len, Decoded& d) {
    memset(&d, 0, sizeof(d));
    d.cls = C_GENERIC;
    d.mem = MEM_NONE;
    d.intW = 64;
    uint32_t w = 0;
    if (len != 4) {
        d.cls = C_GENERIC; d.approx = true; d.mnem = "unknown";
        return;
    }
    memcpy(&w, b, 4);
    decodeWord(w, d);
    if (!d.mnem) d.mnem = className(d.cls);
}

/* Decode one guest instruction (A64 instructions are 4 bytes). */
static inline void decodeOne(const uint8_t* b, uint32_t len, Decoded& d) {
    decodeInstr(b, len, d);
    if (len != 4) {
        noteUnknown(0xffffffffu);
        return;
    }
    if (d.cls == C_GENERIC && d.approx) noteUnknown(d.dbgOp);
    decodedInsns()++;
}

/* (1.14.16) Map the decoder class and its sub-form to the profile class. */
static inline uint8_t profileClass(const Decoded& d) {
    switch (d.cls) {
        case C_ALU:    return isaprofile::ALU;
        case C_MOV:    return isaprofile::MOV;
        case C_LEA:    return isaprofile::LEA;
        case C_IMUL:   return d.mac ? isaprofile::MAC : (d.mulHigh ? isaprofile::IMULH : isaprofile::IMUL);
        case C_IDIV:   return isaprofile::IDIV;
        case C_FADD:   return (d.intW == 64) ? isaprofile::FADDD : isaprofile::FADDS;
        case C_FMUL:   return (d.intW == 64) ? isaprofile::FMULD : isaprofile::FMULS;
        case C_FDIV:
            if (d.sqrt) return (d.intW == 64) ? isaprofile::FSQRTSD : isaprofile::FSQRTS;
            return (d.intW == 64) ? isaprofile::FDIVD : isaprofile::FDIVS;
        case C_FMA:    return (d.intW == 64) ? isaprofile::FMAD : isaprofile::FMAS;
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
    const uint16_t r1 = d.rs1IsFloat ? fprId(d.rs1) : (d.rs1IsSp ? SB_SP : gprId(d.rs1));
    const uint16_t r2 = d.rs2IsFloat ? fprId(d.rs2) : (d.rs2IsSp ? SB_SP : gprId(d.rs2));
    const uint16_t r3 = d.rs3IsFloat ? fprId(d.rs3) : (d.rs3IsSp ? SB_SP : gprId(d.rs3));
    const uint16_t rd = d.rdIsFloat ? fprId(d.rd) : (d.rdIsSp ? SB_SP : gprId(d.rd));
    const uint16_t rx = d.xrdIsDst ? gprId(d.xrd) : SB_NONE;
    const bool acc = ((d.cls == C_FMA) || (d.cls == C_IMUL && d.mac)) &&
                     (d.rs3IsSrc || d.rdIsSrc);
    auto accReg = [](const Decoded::MemAcc& a, bool second) -> uint16_t {
        const uint8_t r = second ? a.r1 : a.r0;
        const bool f = second ? a.f1 : a.f0;
        return f ? fprId(r) : gprId(r);
    };

    if (d.cls == C_FENCE) {
        pushUop(v, UOP_FENCE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, 0, PORTS_ALU, 0, decCycle, pc);
        return;
    }
    if (d.amo) {
        /* (1.14.15) a load, the operation and a store; CAS reads its compare value too */
        pushUop(v, UOP_LOAD, r1, SB_NONE, SB_NONE, LT, SB_NONE, 0, PORTS_LOAD, 0, decCycle);
        pushUop(v, UOP_GENERAL, LT, d.rs3IsSrc ? r3 : r2, d.rs3IsSrc ? r2 : SB_NONE,
                rd, d.rd2IsDst ? gprId(d.rd2) : SB_NONE,
                0, PORTS_ALU, 0, decCycle, pc);
        pushUop(v, UOP_STORE, d.rd2IsDst ? gprId(d.rd2) : rd, r1, SB_NONE, SB_NONE, SB_NONE, 0, PORTS_STORE, 0, decCycle);
        pushUop(v, UOP_FENCE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, 0, PORTS_ALU, 0, decCycle, isaprofile::FENCE);
        loads++; stores++;
        return;
    }
    if (d.nLoad || d.nStore) {
        /* (1.14.16) A register-offset load/store carries its index register as
         * a second address source of the same micro-op: the access count (and
         * QEMU's callbacks) stays one, while the core waits for both address
         * registers. No extra micro-op is emitted. */
        const uint16_t idx = d.rs2IsSrc ? r2 : SB_NONE;
        if (d.wb && d.wbPre) {   /* pre-index form: the base is written before the access */
            pushUop(v, UOP_GENERAL, r1, SB_NONE, SB_NONE, r1, SB_NONE, 1, PORTS_ALU, 0, decCycle);
        }
        for (uint32_t i = 0; i < d.nLoad; i++) {
            const Decoded::MemAcc& a = d.ldAcc[i];
            uint16_t dst0, dst1;
            if (d.exclStore) {   /* (1.14.15) STXR/STXP's monitor load writes no guest register */
                dst0 = LT; dst1 = SB_NONE;
            } else {
                dst0 = accReg(a, false);
                dst1 = a.two ? accReg(a, true) : SB_NONE;
            }
            pushUop(v, UOP_LOAD, r1, idx, SB_NONE, dst0, dst1, 0, PORTS_LOAD, 0, decCycle);
            loads++;
        }
        for (uint32_t i = 0; i < d.nStore; i++) {
            const Decoded::MemAcc& a = d.stAcc[i];
            const uint16_t src0 = accReg(a, false);
            const uint16_t src1 = a.two ? accReg(a, true) : SB_NONE;
            /* rs[0]/rs[1] are the store data; a register-offset store's index
             * takes the free second slot (a single register), and a pair store
             * has no register-offset form. */
            pushUop(v, UOP_STORE, src0, d.rs2IsSrc ? idx : src1, r1, SB_NONE, SB_NONE, 0, PORTS_STORE, 0, decCycle);
            stores++;
        }
        if (d.wb && !d.wbPre) {   /* post-index form: the base is written after the access */
            pushUop(v, UOP_GENERAL, r1, SB_NONE, SB_NONE, r1, SB_NONE, 1, PORTS_ALU, 0, decCycle);
        }
        if (d.fence) {
            pushUop(v, UOP_FENCE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, SB_NONE, 0, PORTS_ALU, 0, decCycle, isaprofile::FENCE);
        }
        if (rx != SB_NONE) {   /* STXR's status register */
            pushUop(v, UOP_GENERAL, SB_NONE, SB_NONE, SB_NONE, rx, SB_NONE, 1, PORTS_ALU, 0, decCycle);
        }
        return;
    }
    if (d.term != TERM_NONE) {
        uint16_t s0 = SB_NONE, s1 = SB_NONE, s2 = SB_NONE;
        if (d.rs1IsSrc) s0 = r1;
        if (d.rs2IsSrc) s1 = r2;
        if (d.readsFlags) s2 = SB_NZCV;   /* B.cond and friends read the flags */
        pushUop(v, UOP_GENERAL, s0, s1, s2, d.rdIsDst ? rd : SB_NONE, SB_NONE,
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
    if (d.rdIsSrc) addS(rd);
    if (d.readsFlags) addS(SB_NZCV);
    uint16_t dest0 = d.rdIsDst ? rd : SB_NONE;
    uint16_t dest1 = d.writesFlags ? SB_NZCV : (d.rd2IsDst ? gprId(d.rd2) : SB_NONE);
    if (d.xrdIsDst && dest0 == SB_NONE) { dest0 = rx; }
    pushUop(v, UOP_GENERAL, src[0], src[1], src[2], dest0, dest1,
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
    if (len != 4) return t;
    uint32_t w = 0;
    memcpy(&w, b, 4);
    if ((w & 0x7c000000) == 0x14000000) {   /* B / BL */
        t.kind = bits(w, 31, 31) ? TERM_DIR_CALL : TERM_DIR_JMP;
        t.target = pc + (uint64_t)imm26(w);
        t.retAddr = pc + 4;
        t.valid = true;
        return t;
    }
    if ((w & 0xff000010) == 0x54000000) {   /* B.cond */
        t.kind = TERM_COND; t.conditional = true;
        t.target = pc + (uint64_t)imm19(w);
        t.valid = true;
        return t;
    }
    if ((w & 0x7e000000) == 0x34000000) {   /* CBZ / CBNZ */
        t.kind = TERM_COND; t.conditional = true;
        t.target = pc + (uint64_t)imm19(w);
        t.valid = true;
        return t;
    }
    if ((w & 0x7e000000) == 0x36000000) {   /* TBZ / TBNZ */
        t.kind = TERM_COND; t.conditional = true;
        t.target = pc + (uint64_t)imm14(w);
        t.valid = true;
        return t;
    }
    if ((w & 0xfffffc1f) == 0xd61f0000) {   /* BR */
        t.kind = TERM_IND_JMP; t.valid = true; return t;
    }
    if ((w & 0xfffffc1f) == 0xd63f0000) {   /* BLR */
        t.kind = TERM_IND_CALL; t.retAddr = pc + 4; t.valid = true; return t;
    }
    if ((w & 0xfffffc1f) == 0xd65f0000) {   /* RET */
        t.kind = TERM_RET; t.valid = true; return t;
    }
    return t;
}

/* ---- (1.14.15) PIMID_DEBUG_CHECKS memory-access histogram ----
 *
 * The core models charge a mismatch when the decoded load/store micro-ops of
 * an instruction differ in number from the accesses QEMU's plugin reports.
 * This block compares the two per dynamic instruction, grouped by decoded
 * form, so the forms responsible are visible. It is enabled only by
 * PIMID_DEBUG_CHECKS=1 and only for aarch64; nothing is printed or registered
 * otherwise. */
namespace diag {

struct Rec {
    const char* mnem;
    const char* cls;
    uint32_t decL, decS;              /* decoded callbacks per execution */
    std::atomic<uint64_t> exec[2];    /* dynamic executions, [0] pre-ROI [1] ROI */
    std::atomic<uint64_t> runL[2], runS[2];
    std::set<uint64_t> pcs;           /* distinct guest PCs (translation time) */
    Rec(const char* m, const char* c, uint32_t l, uint32_t s)
        : mnem(m), cls(c), decL(l), decS(s) {
        for (int i = 0; i < 2; i++) { exec[i] = 0; runL[i] = 0; runS[i] = 0; }
    }
};

static inline std::mutex& mu() { static std::mutex m; return m; }
static inline std::map<std::string, Rec*>& table() { static std::map<std::string, Rec*> t; return t; }
static inline bool& roiFlag() { static bool b = false; return b; }
static inline bool& onFlag() { static bool b = false; return b; }

static inline bool init() {
    static int state = -1;
    if (state < 0) {
        const char* e = getenv("PIMID_DEBUG_CHECKS");
        state = (e && e[0] && strcmp(e, "0") != 0) ? 1 : 0;
    }
    onFlag() = (state == 1);
    return onFlag();
}
static inline bool on() { return onFlag(); }
static inline void roiMark() { roiFlag() = true; }
static inline int phase() { return roiFlag() ? 1 : 0; }

static inline Rec* rec(const Decoded& d, uint64_t pc) {
    std::string key(d.mnem ? d.mnem : "?");
    key += '|'; key += className(d.cls);
    key += '|'; key += std::to_string((unsigned)d.nLoad);
    key += '|'; key += std::to_string((unsigned)d.nStore);
    std::lock_guard<std::mutex> g(mu());
    Rec*& r = table()[key];
    if (!r) r = new Rec(d.mnem ? d.mnem : "?", className(d.cls), d.nLoad, d.nStore);
    if (r->pcs.size() < 200000) r->pcs.insert(pc);
    return r;
}
static inline void exec(Rec* r) { if (r) r->exec[phase()]++; }
static inline void mem(Rec* r, bool store) {
    if (!r) return;
    if (store) r->runS[phase()]++; else r->runL[phase()]++;
}

static inline void execCb(unsigned int, void* ud) { exec(static_cast<Rec*>(ud)); }

static inline void report() {
    if (!on()) return;
    static const char* pname[2] = {"pre-ROI", "ROI"};
    std::lock_guard<std::mutex> g(mu());
    for (int p = 0; p < 2; p++) {
        uint64_t tl = 0, ts = 0, rl = 0, rs = 0;
        uint64_t bad = 0;
        std::vector<std::pair<uint64_t, Rec*>> top;
        for (auto& kv : table()) {
            Rec* r = kv.second;
            const int64_t dl = (int64_t)r->exec[p] * r->decL - (int64_t)r->runL[p];
            const int64_t ds = (int64_t)r->exec[p] * r->decS - (int64_t)r->runS[p];
            tl += r->exec[p] * r->decL; ts += r->exec[p] * r->decS;
            rl += r->runL[p]; rs += r->runS[p];
            if (dl || ds) { bad++; top.push_back({(uint64_t)(std::abs(dl) + std::abs(ds)), r}); }
        }
        std::sort(top.begin(), top.end(), [](const std::pair<uint64_t, Rec*>& a,
                                             const std::pair<uint64_t, Rec*>& b) {
            if (a.first != b.first) return a.first > b.first;
            return strcmp(a.second->mnem, b.second->mnem) < 0;
        });
        fprintf(stderr, "[pe] aarch64 memcheck %s: %lu encoding(s), decoded %lu loads/%lu stores, "
                        "QEMU %lu loads/%lu stores, difference %+ld/%+ld\n", pname[p],
                (unsigned long)table().size(), (unsigned long)tl, (unsigned long)ts,
                (unsigned long)rl, (unsigned long)rs, (long)(tl - rl), (long)(ts - rs));
        uint32_t shown = 0;
        for (auto& e : top) {
            if (shown++ >= 25) break;
            Rec* r = e.second;
            const long dl = (long)((int64_t)r->exec[p] * r->decL - (int64_t)r->runL[p]);
            const long ds = (long)((int64_t)r->exec[p] * r->decS - (int64_t)r->runS[p]);
            fprintf(stderr, "[pe] aarch64 memcheck %s: %-12s %-7s L%u S%u exec %lu run %lu/%lu "
                            "delta %+ld/%+ld pcs %lu\n", pname[p], r->mnem, r->cls,
                    (unsigned)r->decL, (unsigned)r->decS, (unsigned long)r->exec[p],
                    (unsigned long)r->runL[p], (unsigned long)r->runS[p], dl, ds,
                    (unsigned long)r->pcs.size());
        }
    }
}

}  // namespace diag

}  // namespace a64dec

#endif  // AARCH64_DECODER_H_

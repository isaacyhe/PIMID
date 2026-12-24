/** Minimal x86-64 instruction decoder for QEMU-driven OOO simulation.
 *
 * Purpose (PIMID "option B"): under QEMU/TCG the plugin only sees raw
 * instruction bytes, not a decoded micro-op stream with register operands.
 * ZSim's OOOCore, however, contains a full dependency-driven pipeline that
 * consumes DynUop descriptors (source/dest register sets, latency class,
 * functional-unit port masks, load/store markers). This decoder recovers just
 * enough per-instruction semantics to build those DynUops so the REAL OOO path
 * (ROB + dataflow-order issue + port contention + load/store queues) runs,
 * instead of the synthetic 1-CPI fallback.
 *
 * Scope: this is NOT a full x86 decoder. It classifies the common integer,
 * SSE, and AVX(VEX) forms that dominate compiled compute kernels (movs, ALU,
 * imul/idiv, FP add/mul/div/fma, load-op, store, rmw, lea, push/pop, branches)
 * and produces faithful dependency + latency + memory-access uops for them.
 * Anything it does not recognize is emitted as a single generic ALU uop with
 * no memory uop; any memory accesses such an instruction actually performs are
 * absorbed by the OOO core's tolerant load/store drain (see ooo_core.cpp), so
 * counts never desync and the simulator never asserts. Instructions decoded
 * approximately are tallied in BblInfo->oooBbl[0].approxInstrs.
 *
 * Register numbering: we only need a consistent injective map from
 * architectural registers to scoreboard indices in [1, REG_LAST). It need NOT
 * match XED's enum. All widths of a GPR alias to one id (al/ax/eax/rax share).
 *
 * (1.14.17) Every micro-op carries a profile class in DynUop::pad, the same
 * wire form the rv64 and aarch64 decoders use; the executing core replaces
 * the inline latency/port/occupancy below with the entry of its own profile
 * (params/isa/x86_64.yaml: the out-of-order table is Golden Cove, the
 * in-order table Skymont). The inline values remain the fallback for a zsim
 * configuration that names no profile. The decoder also marks the two x86
 * micro-op rules: the execution half of a load+op pair (FUSE_MICRO) and the
 * Jcc of a flag-setting instruction + Jcc pair (FUSE_MACRO). A core applies
 * a mark only when its profile states the rule.
 *
 * This header is included ONLY by qemu_zsim_plugin.cpp (static linkage), so no
 * build-system or ODR concerns. No external decoder library is required.
 *
 * ASCII only. SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef X86_DECODER_H_
#define X86_DECODER_H_

#include <stdint.h>
#include <string.h>
#include <vector>
#include "core.h"
#include "decoder_simple.h"
#include "galloc.h"
#include "isa_profile.h"

namespace x86dec {

/* ---- Scoreboard register ids (all < REG_LAST == 512) ---- */
static const uint16_t SB_NONE     = 0;    /* "no register" (scoreboard[0] is
                                             reset to curCycle every uop) */
static const uint16_t SB_GPR_BASE = 1;    /* rax..r15 -> 1..16 */
static const uint16_t SB_FLAGS    = 17;   /* x86 RFLAGS (single lumped reg) */
static const uint16_t SB_XMM_BASE = 64;   /* xmm0..xmm31 -> 64..95 */

static inline uint16_t gprId(int r) { return (uint16_t)(SB_GPR_BASE + (r & 31)); }
static inline uint16_t xmmId(int r) { return (uint16_t)(SB_XMM_BASE + (r & 31)); }

/* ---- Functional-unit ports (bit per port; see ooo_core WindowStructure) ---- */
static const uint8_t P0 = 0x01, P1 = 0x02, P2 = 0x04 /*load*/,
                     P3 = 0x08, P4 = 0x10 /*store*/, P5 = 0x20;
static const uint8_t PORTS_ALU   = P0 | P1 | P5;  /* 3 integer ALU ports */
static const uint8_t PORTS_FADD  = P1;
static const uint8_t PORTS_FMUL  = P0;
static const uint8_t PORTS_FMA   = P0 | P1;
static const uint8_t PORTS_FDIV  = P0;
static const uint8_t PORTS_IMUL  = P0;
static const uint8_t PORTS_LOAD  = P2;
static const uint8_t PORTS_STORE = P4;
static const uint8_t PORTS_BR    = P5;

/* ---- Latency/port class ---- */
enum OpClass {
    C_ALU, C_MOV, C_LEA, C_IMUL, C_IDIV,
    C_FADD, C_FMUL, C_FDIV, C_FMA, C_VECMOV, C_VECALU,
    C_BRANCH, C_NOP, C_GENERIC
};

struct ClassInfo { uint8_t lat; uint8_t port; uint8_t extraSlots; };

static inline ClassInfo classInfo(OpClass c) {
    switch (c) {
        case C_ALU:    return {1,  PORTS_ALU,   0};
        case C_MOV:    return {1,  PORTS_ALU,   0};
        case C_LEA:    return {1,  P0 | P1,     0};
        case C_IMUL:   return {3,  PORTS_IMUL,  0};
        case C_IDIV:   return {20, PORTS_IMUL,  9};
        case C_FADD:   return {3,  PORTS_FADD,  0};
        case C_FMUL:   return {5,  PORTS_FMUL,  0};
        case C_FDIV:   return {20, PORTS_FDIV,  9};
        case C_FMA:    return {5,  PORTS_FMA,   0};
        case C_VECMOV: return {1,  PORTS_ALU,   0};
        case C_VECALU: return {3,  PORTS_FADD,  0};
        case C_BRANCH: return {1,  PORTS_BR,    0};
        case C_NOP:    return {1,  PORTS_ALU,   0};
        default:       return {1,  PORTS_ALU,   0};
    }
}

/* Memory role of the (single) memory operand, if any. */
enum MemRole { MEM_NONE, MEM_LOAD, MEM_STORE, MEM_RMW, MEM_LEA /*addr only, no access*/ };

/* Register-file of a register operand. */
enum RegFile { RF_GPR, RF_VEC };

/* Fully-resolved per-instruction decode result used to emit uops. */
struct Decoded {
    OpClass  cls;
    MemRole  mem;
    bool     hasModrm;
    bool     isPureMove;   /* value moves mem<->reg with no computation */
    /* 1.11.47 (FIX-PRE-FLEET L201): vector-INTEGER marker. The census used to
     * collapse C_VECALU/C_VECMOV (and packed-int C_FMUL) into the FP bucket,
     * so paddb/pxor-class integer SIMD was priced as floating point AND
     * charged soft-float emulation on FPU-less elements. Timing classes are
     * untouched -- this flag corrects CLASSIFICATION only. */
    bool     vecInt;
    bool     regIsSrc, regIsDst;
    bool     rmIsSrc,  rmIsDst;
    bool     readsFlags, writesFlags;
    bool     approx;
    bool     fence;        /* lock-prefixed / atomic fence -> serialize (the 1.12 path) */
    /* (1.14.20) isaprofile::FenceKind of an explicit 0F AE instruction
     * (LFENCE, MFENCE, SFENCE, CLFLUSH, CLFLUSHOPT, CLWB, the XSAVE and XRSTOR
     * families, LDMXCSR, STMXCSR); 0 for every other instruction. */
    uint8_t  fenceKind;
    /* (1.14.17) instruction-form markers for the profile class and the x86
     * micro-op rules. */
    bool     sqrt;         /* 0F 51 sqrtss/sqrtsd/sqrtps/sqrtpd */
    bool     xgprMove;     /* movd/movq between a GPR and an XMM register */
    bool     ripRel;       /* memory operand is RIP-relative (mod=00, r/m=101) */
    /* 1.12.18: FP-operation census category + 1 (FpOpCensus,
     * decoder_simple.h; 0 = not a classified FP operation) and the scalar
     * operations the instruction performs (lanes). */
    uint8_t  fpCat1;
    uint8_t  fpLanes;
    /* PIMID 1.12.18: operand size of a GPR
     * instruction from the prefixes: REX.W (VEX.W on VEX forms) 64, 66h 16,
     * else 32; the byte opcode forms are recognised in intCensusCat. */
    uint8_t  intW;
    /* grp3 (0xF6/0xF7 /4../7) widening-mul / divide rdx:rax pair semantics:
     * 0 = not grp3 mul/div; 1 = widening mul (reads rax, writes rdx:rax);
     * 2 = div/idiv (reads rdx:rax AND rm, writes rdx:rax -> needs 2 uops);
     * 3 = 8-bit form (al/ah/ax all alias the rax scoreboard id -> the
     *     single-register model is already exact). */
    uint8_t  gp3;
    /* String ops: 0 = none, 1 = movs, 2 = stos, 3 = lods. repPrefixed set for
     * F3/F2 forms (dynamic iteration count -> memory uops intentionally not
     * emitted; the cores drain the actual QEMU-delivered accesses at serial
     * L1 throughput and classify them as expected rep traffic). */
    uint8_t  strKind;
    uint8_t  swPf;         /* (1.14.27) a software prefetch (g_x86SwPrefetch) */
    uint8_t  ntBytes;      /* (1.14.27) a streaming store: the bytes it writes; 0 otherwise (g_x86NtStores) */
    bool     repPrefixed;
    /* resolved register ids (SB_NONE if absent) */
    uint16_t regId;        /* ModRM.reg operand */
    uint16_t rmRegId;      /* ModRM.rm operand when it is a register (mod==3) */
    uint16_t baseId;       /* memory base GPR (address computation) */
    uint16_t indexId;      /* memory index GPR */
    uint16_t vvvvId;       /* VEX 3rd operand source (SB_NONE if none) */
    /* profiling signature (for PIMID_OOO_DUMP): opcode map/byte/reg-ext */
    uint8_t  dbgMapIdx;    /* 0=1B, 1=0F, 2=0F38, 3=0F3A */
    uint8_t  dbgOp;        /* primary opcode byte */
    uint8_t  dbgReg;       /* ModRM.reg (group extension), 0 if none */
};

/* Pack a decode signature into a 16-bit key: [mapIdx:2][op:8][reg:3]. */
static inline uint16_t dbgKey(const Decoded& d) {
    return (uint16_t)(((d.dbgMapIdx & 3) << 11) | ((uint16_t)d.dbgOp << 3) | (d.dbgReg & 7));
}
static inline void dbgUnpack(uint16_t k, int& mapIdx, int& op, int& reg) {
    mapIdx = (k >> 11) & 3; op = (k >> 3) & 0xFF; reg = k & 7;
}

/* ---- Small helper to append a uop ---- */
static inline void pushUop(std::vector<DynUop>& v, UopType type, uint16_t rs0,
                           uint16_t rs1, uint16_t rd0, uint16_t rd1,
                           uint16_t lat, uint8_t port, uint8_t extraSlots,
                           uint32_t decCycle, uint16_t rs2 = SB_NONE,
                           uint8_t pcls = 0, uint8_t fuse = 0, bool acc = false,
                           uint8_t fkind = 0) {
    DynUop u; u.clear();
    /* (1.14.14) rs2 is the third source; SB_NONE (0) for every uop except an
     * x86 FMA, whose VEX.vvvv operand the caller passes here. */
    u.rs[0] = rs0; u.rs[1] = rs1; u.rs[2] = rs2;
    u.rd[0] = rd0; u.rd[1] = rd1;
    u.lat = lat;
    u.type = type;
    u.portMask = port ? port : PORTS_ALU;  /* never 0 (would hang scheduler) */
    u.extraSlots = extraSlots;
    u.decCycle = (uint16_t)decCycle;
    /* (1.14.17) The class tag the executing core resolves against its profile,
     * and the micro-op-rule mark. Class 0 keeps the inline values. */
    u.pad = pcls ? isaprofile::padOf(pcls, acc) : 0;
    u.fuse = fuse;
    u.fkind = fkind;   /* (1.14.20) */
    v.push_back(u);
}

/* (1.14.20) The 0F AE group, by ModRM.reg (ext) and ModRM.mod:
 *
 *   mod  prefix  ext  instruction            decoded as
 *   mem  none    0    FXSAVE                  one microcoded micro-op (XSAVE kind)
 *   mem  none    1    FXRSTOR                 one microcoded micro-op (XRSTOR kind)
 *   mem  none    2    LDMXCSR (VEX: VLDMXCSR) one load
 *   mem  none    3    STMXCSR (VEX: VSTMXCSR) one store
 *   mem  none    4    XSAVE                   one microcoded micro-op (XSAVE kind)
 *   mem  none    5    XRSTOR                  one microcoded micro-op (XRSTOR kind)
 *   mem  none    6    XSAVEOPT                one microcoded micro-op (XSAVE kind)
 *   mem  none    7    CLFLUSH                 store-like flush
 *   mem  66      6    CLWB                    store-like flush
 *   mem  66      7    CLFLUSHOPT              store-like flush
 *   reg  none    5    LFENCE                  dispatch-serialising fence
 *   reg  none    6    MFENCE                  full memory fence
 *   reg  none    7    SFENCE                  store fence
 *
 * Every other encoding of the group (the F3 forms RDFSBASE, RDGSBASE, WRFSBASE,
 * WRGSBASE, INCSSP, UMONITOR, CLRSSBSY, PTWRITE, the F2 and 66 forms UMWAIT and
 * TPAUSE, the register forms of /0../4) is not decoded here and keeps the
 * generic decode. The mod=3 test is what keeps LFENCE (0F AE E8) apart from
 * XRSTOR (0F AE /5 with a memory operand). Returns true when it decoded. */
static inline bool decodeGroupAE(Decoded& d, bool vex, bool p66, bool pF2, bool pF3,
                                 bool memOperand, int ext) {
    uint8_t kind = 0;
    MemRole mem = MEM_NONE;
    if (vex) {
        if (memOperand && !p66 && !pF2 && !pF3) {
            if (ext == 2) { kind = isaprofile::FK_LDMXCSR; mem = MEM_LOAD; }
            else if (ext == 3) { kind = isaprofile::FK_STMXCSR; mem = MEM_STORE; }
        }
    } else if (pF2 || pF3) {
        /* RDFSBASE, UMONITOR, UMWAIT, PTWRITE and the other prefixed forms */
    } else if (!memOperand) {
        if (!p66) {
            if (ext == 5) kind = isaprofile::FK_LFENCE;
            else if (ext == 6) kind = isaprofile::FK_MFENCE;
            else if (ext == 7) kind = isaprofile::FK_SFENCE;
        }
    } else if (p66) {
        if (ext == 6) kind = isaprofile::FK_CLWB;
        else if (ext == 7) kind = isaprofile::FK_CLFLUSHOPT;
    } else {
        switch (ext) {
            case 0: case 4: case 6: kind = isaprofile::FK_XSAVE; mem = MEM_STORE; break;
            case 1: case 5:         kind = isaprofile::FK_XRSTOR; mem = MEM_LOAD; break;
            case 2:                 kind = isaprofile::FK_LDMXCSR; mem = MEM_LOAD; break;
            case 3:                 kind = isaprofile::FK_STMXCSR; mem = MEM_STORE; break;
            case 7:                 kind = isaprofile::FK_CLFLUSH; break;
            default: break;
        }
    }
    if (!kind) return false;
    d.cls = C_NOP;               /* an integer-side instruction for the mix census */
    d.fenceKind = kind;
    d.mem = mem;                 /* (1.14.27) flushes get a separate flush address callback; fences get no access */
    return true;
}

static inline bool decodeOne(const uint8_t* b, uint32_t len, Decoded& d);

/* (1.14.27): non-zero FK_CLFLUSH/FK_CLFLUSHOPT/FK_CLWB iff `b[0..len)` is a cache flush instruction. */
static inline uint8_t flushKindOf(const uint8_t* b, uint32_t len) {
    Decoded d;
    decodeOne(b, len, d);
    return (d.fenceKind == isaprofile::FK_CLFLUSH ||
            d.fenceKind == isaprofile::FK_CLFLUSHOPT ||
            d.fenceKind == isaprofile::FK_CLWB) ? d.fenceKind : 0;
}

/* (1.14.27) instructions the cores time as something else, found by their bytes whatever the keys say: 1 a streaming store (MOVNTI,
 * MOVNTPS/PD/SS/SD, MOVNTDQ, MOVNTQ and the VEX forms), 2 PREFETCHNTA/T0/T1/T2, 3 PREFETCH/PREFETCHW (0F 0D); 0 any other */
static inline uint8_t silentKind(const uint8_t* b, uint32_t len) {
    uint32_t i = 0; bool f2 = false, f3 = false, vex = false;
    for (; i < len; i++) {
        const uint8_t c = b[i];
        if (c == 0xF2) f2 = true; else if (c == 0xF3) f3 = true;
        else if (!(c == 0x66 || c == 0xF0 || c == 0x2E || c == 0x36 || c == 0x3E || c == 0x26 || c == 0x64 || c == 0x65 || c == 0x67)) break;
    }
    if (i < len && (b[i] & 0xF0) == 0x40) i++;                                     // REX
    if (i + 2 < len && b[i] == 0xC5) { i += 2; vex = true; }                       // map 0F
    else if (i + 3 < len && b[i] == 0xC4 && (b[i + 1] & 0x1F) == 1) { i += 3; vex = true; }
    else if (i + 1 < len && b[i] == 0x0F) i++;
    else return 0;
    if (i + 1 >= len || (b[i + 1] >> 6) == 3) return 0;                            // a memory operand
    const uint8_t op = b[i];
    if (op == 0x2B || op == 0xE7) return (op == 0xE7 && (f2 || f3)) ? 0 : 1;
    if (vex) return 0;
    if (op == 0xC3) return (f2 || f3) ? 0 : 1;
    if (op == 0x18) return ((b[i + 1] >> 3) & 7) <= 3 ? 2 : 0;
    return op == 0x0D ? 3 : 0;
}

/* (1.14.27) the bytes a streaming store writes (4, 8, 16, 32); 0 for any other instruction */
static inline uint32_t ntStoreBytesOf(const uint8_t* b, uint32_t len) {
    if (!g_x86NtStores) return 0;
    Decoded d;
    decodeOne(b, len, d);
    return d.ntBytes;
}

/* (1.14.27) the operand of a software prefetch: the translator reports no access for it, so the plugin computes the address */
struct PfEa { bool pf = false, known = false, rip = false; int8_t base = -1, index = -1; uint8_t scale = 0; int32_t disp = 0; };
static inline PfEa swPrefetchEa(const uint8_t* b, uint32_t len) {
    PfEa e;
    if (!g_x86SwPrefetch) return e;
    Decoded d;
    decodeOne(b, len, d);
    if (!d.swPf) return e;
    e.pf = true;
    uint32_t i = 0; int rex = 0; bool odd = false;   // a segment base or a 32-bit address: not followed
    for (; i < len; i++) {
        const uint8_t c = b[i];
        if (c == 0x64 || c == 0x65 || c == 0x67) odd = true;
        else if (!(c == 0x66 || c == 0xF2 || c == 0xF3 || c == 0xF0 || c == 0x2E || c == 0x36 || c == 0x3E || c == 0x26)) break;
    }
    if (i < len && (b[i] & 0xF0) == 0x40) rex = b[i++];
    i += 2;                                          // 0F 18, 0F 0D
    if (odd || i >= len) return e;
    const uint8_t m = b[i++], mod = m >> 6, rm = m & 7;
    bool d32 = mod == 2;
    if (rm == 4) {
        if (i >= len) return e;
        const uint8_t s = b[i++];
        const int x = ((s >> 3) & 7) | (rex & 2 ? 8 : 0);
        if (x != 4) { e.index = (int8_t)x; e.scale = s >> 6; }
        if ((s & 7) == 5 && mod == 0) d32 = true; else e.base = (int8_t)((s & 7) | (rex & 1 ? 8 : 0));
    } else if (rm == 5 && mod == 0) { e.rip = true; d32 = true; }
    else e.base = (int8_t)(rm | (rex & 1 ? 8 : 0));
    if (d32) { if (i + 4 > len) return e; e.disp = (int32_t)((uint32_t)b[i] | (uint32_t)b[i + 1] << 8 | (uint32_t)b[i + 2] << 16 | (uint32_t)b[i + 3] << 24); }
    else if (mod == 1) { if (i >= len) return e; e.disp = (int8_t)b[i]; }
    e.known = true;
    return e;
}

/* ==================================================================== *
 *  Instruction classifier
 *  Parses prefixes/REX/VEX + opcode + ModRM from the raw bytes (length
 *  is authoritative from QEMU, so we only parse up to the ModRM/SIB we
 *  need). Fills `d`. Returns true if a ModRM was consumed.
 * ==================================================================== */
static inline bool decodeOne(const uint8_t* b, uint32_t len, Decoded& d) {
    memset(&d, 0, sizeof(d));
    d.cls = C_GENERIC;
    d.mem = MEM_NONE;
    d.regId = d.rmRegId = d.baseId = d.indexId = d.vvvvId = SB_NONE;

    uint32_t i = 0;
    bool p66 = false, pF2 = false, pF3 = false, pLock = false;
    int rex = 0;
    bool vex = false; int vexMap = 1; int vvvv = 0; bool vexW = false;
    bool vexL = false;   /* 1.12.18: VEX.L, 256-bit vector length */

    /* legacy prefixes */
    while (i < len) {
        uint8_t c = b[i];
        if (c == 0x66) { p66 = true; i++; }
        else if (c == 0xF2) { pF2 = true; i++; }
        else if (c == 0xF3) { pF3 = true; i++; }
        else if (c == 0xF0) { pLock = true; i++; }  /* LOCK -> fenced rmw */
        else if (c == 0x67 || c == 0x2E || c == 0x36 || c == 0x3E ||
                 c == 0x26 || c == 0x64 || c == 0x65) { i++; }
        else break;
    }
    if (i >= len) { d.cls = C_NOP; return false; }

    /* VEX / REX */
    int map = 1;  /* 1 == one-byte, 0x0F, 0x0F38, 0x0F3A distinguished below */
    uint8_t op = 0;
    if (b[i] == 0xC5 && i + 1 < len) {           /* 2-byte VEX */
        vex = true; uint8_t v1 = b[i + 1];
        vvvv = (~(v1 >> 3)) & 0xF;
        vexL = ((v1 >> 2) & 1) != 0;   /* 1.12.18 */
        int pp = v1 & 3; p66 = (pp == 1); pF3 = (pp == 2); pF2 = (pp == 3);
        vexMap = 1; map = 0x0F;
        if ((v1 >> 7) == 0) rex |= 4; /* REX.R */
        i += 2; if (i >= len) return false; op = b[i++];
    } else if (b[i] == 0xC4 && i + 2 < len) {    /* 3-byte VEX */
        vex = true; uint8_t v1 = b[i + 1], v2 = b[i + 2];
        vexMap = v1 & 0x1F;
        vvvv = (~(v2 >> 3)) & 0xF;
        vexW = (v2 >> 7) & 1; (void)vexW;
        vexL = ((v2 >> 2) & 1) != 0;   /* 1.12.18 */
        int pp = v2 & 3; p66 = (pp == 1); pF3 = (pp == 2); pF2 = (pp == 3);
        if ((v1 >> 7) == 0) rex |= 4;  /* REX.R = ~bit7 */
        if (((v1 >> 6) & 1) == 0) rex |= 2;  /* REX.X = ~bit6 */
        if (((v1 >> 5) & 1) == 0) rex |= 1;  /* REX.B = ~bit5 */
        map = (vexMap == 2) ? 0x0F38 : (vexMap == 3) ? 0x0F3A : 0x0F;
        i += 3; if (i >= len) return false; op = b[i++];
    } else {
        /* REX prefix: low nibble carries B(bit0)/X(bit1)/R(bit2)/W(bit3). */
        if (i < len && b[i] >= 0x40 && b[i] <= 0x4F) { rex = b[i] & 0xF; i++; }
        if (i >= len) return false;
        if (b[i] == 0x0F) {
            i++;
            if (i >= len) return false;
            if (b[i] == 0x38) { map = 0x0F38; i++; }
            else if (b[i] == 0x3A) { map = 0x0F3A; i++; }
            else map = 0x0F;
            if (i >= len) return false;
            op = b[i++];
        } else {
            map = 1; op = b[i++];
        }
    }
    (void)p66; (void)pF2; (void)vex; (void)vexMap;
    d.intW = (uint8_t)(vex ? (vexW ? 64 : 32) : ((rex & 8) ? 64 : (p66 ? 16 : 32)));   /* PIMID 1.12.18: */
    /* 1.12.18: SSE/AVX FP arithmetic format
     * from the mandatory prefix (or VEX.pp): F3 = ss (1 single), F2 = sd
     * (1 double), 66 = pd (2 doubles), none = ps (4 singles); VEX.L doubles
     * the packed lane count (256-bit). kind: 0 add/sub, 1 mul, 2 div/sqrt. */
    auto sseFp = [&](int kind) {
        const bool dbl = pF2 || (p66 && !pF3);
        const bool scal = pF3 || pF2;
        d.fpLanes = (uint8_t)(scal ? 1 : (dbl ? 2 : 4) * (vexL ? 2 : 1));
        const int cat = (kind == 0) ? (dbl ? 2 : 0) : (kind == 1) ? (dbl ? 3 : 1) : (dbl ? 7 : 6);
        d.fpCat1 = (uint8_t)(cat + 1);
    };
    bool rexR = (rex & 4) != 0;
    bool rexX = (rex & 2) != 0;
    bool rexB = (rex & 1) != 0;
    if (vvvv) d.vvvvId = xmmId(vvvv);  /* VEX 3rd operand is a vector reg for the
                                          FP forms we model */

    /* ---- Does this opcode have a ModRM? (for the forms we classify) ---- */
    bool hasModrm = true;
    if (map == 1) {
        /* one-byte opcodes without ModRM that we may encounter */
        if ((op >= 0x50 && op <= 0x5F) ||      /* push/pop reg */
            (op >= 0xB0 && op <= 0xBF) ||      /* mov reg, imm */
            op == 0x68 || op == 0x6A ||        /* push imm */
            op == 0xE8 || op == 0xE9 || op == 0xEB || /* call/jmp rel */
            (op >= 0x70 && op <= 0x7F) ||      /* jcc rel8 */
            op == 0xC3 || op == 0xC2 ||        /* ret */
            op == 0xC9 || op == 0x90 ||        /* leave / nop */
            op == 0x99 || op == 0x98 ||        /* cltd / cltq */
            (op >= 0x04 && op <= 0x05) ||      /* al/eax imm arith share below via &7 */
            op == 0xCC)
            hasModrm = false;
    } else if (map == 0x0F) {
        if (op >= 0x80 && op <= 0x8F) hasModrm = false; /* jcc rel32 */
        if (op == 0x05 || op == 0x0B || op == 0x31 || op == 0x77 ||
            op == 0xA2 || op == 0x0E) hasModrm = false; /* syscall/ud2/rdtsc/... */
    }
    d.hasModrm = hasModrm;

    /* ---- Parse ModRM/SIB to resolve operands ---- */
    int mod = 3, reg = 0, rm = 0;
    bool memOperand = false;
    if (hasModrm && i < len) {
        uint8_t modrm = b[i++];
        mod = modrm >> 6;
        reg = ((modrm >> 3) & 7) | (rexR ? 8 : 0);
        rm  = (modrm & 7) | (rexB ? 8 : 0);
        memOperand = (mod != 3);
        if (memOperand) {
            if ((modrm & 7) == 4) {           /* SIB */
                if (i < len) {
                    uint8_t sib = b[i++];
                    int idx = ((sib >> 3) & 7) | (rexX ? 8 : 0);
                    int bs  = (sib & 7) | (rexB ? 8 : 0);
                    if (((sib >> 3) & 7) != 4) d.indexId = gprId(idx); /* rsp=no index */
                    if (mod == 0 && (sib & 7) == 5) d.baseId = SB_NONE; /* disp32 */
                    else d.baseId = gprId(bs);
                }
            } else if (mod == 0 && (modrm & 7) == 5) {
                d.baseId = SB_NONE;            /* RIP-relative */
                d.ripRel = true;               /* (1.14.17) */
            } else {
                d.baseId = gprId(rm);
            }
        }
    }

    /* Record profiling signature (map/opcode/reg-extension). */
    d.dbgMapIdx = (map == 1) ? 0 : (map == 0x0F) ? 1 : (map == 0x0F38) ? 2 : 3;
    d.dbgOp = op;
    d.dbgReg = (uint8_t)(reg & 7);
    d.fence = pLock;   /* LOCK prefix => the rmw serializes as a fence */

    /* Default operand register files */
    RegFile regF = RF_GPR, rmF = RF_GPR;

    /* Convenience: default roles for a two-operand op using direction bit.
     * For the classic arithmetic/mov encodings, bit1 of the opcode selects
     * RM (dest=reg) vs MR (dest=rm). */
    auto setRegIds = [&](RegFile rf_reg, RegFile rf_rm) {
        regF = rf_reg; rmF = rf_rm;
        d.regId = (rf_reg == RF_VEC) ? xmmId(reg) : gprId(reg);
        if (!memOperand) d.rmRegId = (rf_rm == RF_VEC) ? xmmId(rm) : gprId(rm);
    };

    /* ============================ classify ============================ */
    if (map == 1) {
        uint8_t hi = op & 0xF8;
        uint8_t lo = op & 0x07;
        if (op == 0x8D) {                      /* lea */
            d.cls = C_LEA; setRegIds(RF_GPR, RF_GPR);
            d.regIsDst = true; d.mem = MEM_LEA;
            return hasModrm;
        }
        if (hi == 0x00 || hi == 0x08 || hi == 0x10 || hi == 0x18 ||
            hi == 0x20 || hi == 0x28 || hi == 0x30 || hi == 0x38) {
            /* arithmetic group: add/or/adc/sbb/and/sub/xor/cmp */
            bool isCmp = (hi == 0x38);
            d.writesFlags = true;
            if (hi == 0x10 || hi == 0x18) d.readsFlags = true; /* adc/sbb */
            if (lo == 4 || lo == 5) {          /* al/eax, imm : no modrm */
                d.cls = C_ALU; d.hasModrm = false;
                d.regId = gprId(0); d.regIsSrc = true; d.regIsDst = !isCmp;
                return false;
            }
            setRegIds(RF_GPR, RF_GPR);
            bool rmIsDest = (lo == 0 || lo == 1);   /* MR form */
            d.cls = C_ALU;
            if (rmIsDest) {
                d.regIsSrc = true;
                d.rmIsSrc = true;                     /* rmw reads dest too */
                d.rmIsDst = !isCmp;
                if (memOperand) d.mem = isCmp ? MEM_LOAD : MEM_RMW;
            } else {                                   /* RM form: dest=reg */
                d.regIsDst = !isCmp; d.regIsSrc = true;
                d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
            }
            return hasModrm;
        }
        switch (op) {
            case 0x88: case 0x89:              /* mov r/m, r  (MR) */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_MOV; d.isPureMove = true;
                d.regIsSrc = true; d.rmIsDst = true;
                if (memOperand) d.mem = MEM_STORE;
                return hasModrm;
            case 0x8A: case 0x8B:              /* mov r, r/m  (RM) */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_MOV; d.isPureMove = true;
                d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x80: case 0x81: case 0x83: {  /* GROUP 1: <alu> r/m, imm
                                                 * (reg field selects the op).
                                                 * THE loop counter/bound ops. */
                int opidx = reg & 7;             /* 0 add..7 cmp */
                bool isCmp = (opidx == 7);
                d.cls = C_ALU; d.writesFlags = true;
                if (opidx == 2 || opidx == 3) d.readsFlags = true;  /* adc/sbb */
                /* ModRM.reg is the opcode extension here, NOT a register. */
                d.regId = SB_NONE;
                d.rmRegId = memOperand ? SB_NONE : gprId(rm);
                d.rmIsSrc = true;
                d.rmIsDst = !isCmp;
                if (memOperand) d.mem = isCmp ? MEM_LOAD : MEM_RMW;
                return hasModrm;
            }
            case 0x69: case 0x6B:              /* imul r, r/m, imm */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_IMUL; d.writesFlags = true;
                d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0xA8: case 0xA9:              /* test al/eax, imm (no modrm) */
                d.cls = C_ALU; d.hasModrm = false; d.writesFlags = true;
                d.regId = gprId(0); d.regIsSrc = true;
                return false;
            case 0xB0: case 0xB1: case 0xB2: case 0xB3:
            case 0xB4: case 0xB5: case 0xB6: case 0xB7:  /* mov r8, imm8 */
            case 0xB8: case 0xB9: case 0xBA: case 0xBB:
            case 0xBC: case 0xBD: case 0xBE: case 0xBF:  /* mov r32/64, imm */
                d.cls = C_MOV; d.isPureMove = true;
                d.regId = gprId((op & 7) | (rexB ? 8 : 0)); d.regIsDst = true;
                return false;
            case 0x86: case 0x87: {            /* xchg r/m, r (implicitly atomic
                                                * when mem -> fenced rmw) */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_MOV;
                d.regIsSrc = true; d.regIsDst = true;
                d.rmIsSrc = true; d.rmIsDst = true;
                if (memOperand) d.mem = MEM_RMW;
                return hasModrm;
            }
            case 0x63:                         /* movsxd r64, r/m32 (very common
                                                * array-index sign-extend in loops) */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_MOV; d.isPureMove = true;
                d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x84: case 0x85:              /* test r/m, r */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_ALU; d.writesFlags = true;
                d.regIsSrc = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0xC6: case 0xC7:              /* mov r/m, imm */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_MOV; d.isPureMove = true; d.rmIsDst = true;
                if (memOperand) d.mem = MEM_STORE;
                return hasModrm;
            case 0xC0: case 0xC1: case 0xD0: case 0xD1:
            case 0xD2: case 0xD3:              /* shift/rotate r/m */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_ALU; d.writesFlags = true;
                d.rmIsSrc = true; d.rmIsDst = true;
                if (op == 0xD2 || op == 0xD3) d.readsFlags = false;
                if (memOperand) d.mem = MEM_RMW;
                return hasModrm;
            case 0xF6: case 0xF7: {            /* grp3: test/not/neg/mul/imul/div/idiv */
                setRegIds(RF_GPR, RF_GPR);
                int ext = reg & 7;
                if (ext == 0 || ext == 1) {   /* test r/m, imm */
                    d.cls = C_ALU; d.writesFlags = true; d.rmIsSrc = true;
                    if (memOperand) d.mem = MEM_LOAD;
                } else if (ext == 2 || ext == 3) { /* not/neg */
                    d.cls = C_ALU; d.rmIsSrc = true; d.rmIsDst = true;
                    if (ext == 3) d.writesFlags = true;
                    if (memOperand) d.mem = MEM_RMW;
                } else {                       /* mul/imul/div/idiv: rdx:rax pair */
                    d.cls = (ext == 6 || ext == 7) ? C_IDIV : C_IMUL;
                    d.rmIsSrc = true;
                    /* Exact pair semantics (emitUops consumes d.gp3):
                     *  - 16/32/64-bit widening mul (F7 /4,/5): reads rax + rm,
                     *    writes BOTH rax (low) and rdx (high) -> gp3=1.
                     *  - 16/32/64-bit div/idiv (F7 /6,/7): reads rdx:rax + rm,
                     *    writes BOTH rax (quotient) and rdx (remainder). Three
                     *    sources exceed the 2-slot uop -> merge uop + div uop
                     *    (gp3=2).
                     *  - 8-bit forms (F6): operate on al/ah/ax, which ALL alias
                     *    the single rax scoreboard id -> one uop reading
                     *    {rm, rax} and writing rax is exact (gp3=3).
                     * FLAGS after mul/div are undefined (mul's OF/CF are defined
                     * but in practice never consumed); dropping the FLAGS write
                     * frees the 2nd dest slot for rdx. */
                    d.gp3 = (op == 0xF6) ? 3 : ((ext == 6 || ext == 7) ? 2 : 1);
                    d.regId = gprId(0);        /* rax */
                    d.regIsSrc = true; d.regIsDst = true;
                    if (memOperand) d.mem = MEM_LOAD;
                }
                return hasModrm;
            }
            case 0xFF: {                       /* grp5: inc/dec/call/jmp/push r/m */
                setRegIds(RF_GPR, RF_GPR);
                int ext = reg & 7;
                if (ext == 0 || ext == 1) {   /* inc/dec */
                    d.cls = C_ALU; d.writesFlags = true;
                    d.rmIsSrc = true; d.rmIsDst = true;
                    if (memOperand) d.mem = MEM_RMW;
                } else if (ext == 6) {        /* push r/m (mem-operand: load value +
                                               * store to stack = 1 load + 1 store) */
                    d.cls = C_MOV; d.rmIsSrc = true;
                    if (memOperand) d.mem = MEM_RMW; else d.mem = MEM_STORE;
                } else {                       /* call/jmp indirect */
                    d.cls = C_BRANCH; d.rmIsSrc = true;
                    if (memOperand) d.mem = MEM_LOAD;
                    if (ext == 2) d.mem = memOperand ? MEM_RMW : MEM_STORE; /* call pushes retaddr */
                }
                return hasModrm;
            }
            case 0x50: case 0x51: case 0x52: case 0x53:
            case 0x54: case 0x55: case 0x56: case 0x57: /* push reg */
                d.cls = C_MOV; d.isPureMove = true; d.mem = MEM_STORE;
                d.regId = gprId((op & 7) | (rexB ? 8 : 0)); d.regIsSrc = true;
                return false;
            case 0x58: case 0x59: case 0x5A: case 0x5B:
            case 0x5C: case 0x5D: case 0x5E: case 0x5F: /* pop reg */
                d.cls = C_MOV; d.isPureMove = true; d.mem = MEM_LOAD;
                d.regId = gprId((op & 7) | (rexB ? 8 : 0)); d.regIsDst = true;
                return false;
            case 0x68: case 0x6A:              /* push imm */
                d.cls = C_MOV; d.isPureMove = true; d.mem = MEM_STORE; return false;
            case 0xC3: case 0xC2:              /* ret */
                d.cls = C_BRANCH; d.mem = MEM_LOAD; return false;
            case 0xC9:                          /* leave: pop rbp */
                d.cls = C_MOV; d.isPureMove = true; d.mem = MEM_LOAD;
                d.regId = gprId(5); d.regIsDst = true; return false;
            case 0xE8:                          /* call rel: push retaddr */
                d.cls = C_BRANCH; d.mem = MEM_STORE; return false;
            case 0xE9: case 0xEB:              /* jmp rel */
                d.cls = C_BRANCH; return false;
            case 0x90:                          /* nop / pause */
                d.cls = C_NOP; return false;
            case 0x91: case 0x92: case 0x93:   /* xchg r, eax (0x90+r) */
            case 0x94: case 0x95: case 0x96: case 0x97:
                d.cls = C_MOV;
                d.regId = gprId((op & 7) | (rexB ? 8 : 0));
                d.regIsSrc = d.regIsDst = true;
                d.rmRegId = gprId(0);          /* eax */
                d.rmIsSrc = d.rmIsDst = true;
                return false;
            case 0x98: case 0x99:              /* cltq/cltd */
                d.cls = C_ALU; d.regId = gprId(0); d.regIsSrc = d.regIsDst = true;
                return false;
            /* --- string ops (no ModRM). cmps (A6/A7) / scas (AE/AF) remain
             * generic: zero dynamic occurrences in the 5-kernel dump. --- */
            case 0xA4: case 0xA5:              /* movs[bwdq]: [rsi] -> [rdi] */
                d.cls = C_MOV; d.hasModrm = false;
                d.strKind = 1; d.repPrefixed = (pF3 || pF2);
                return false;
            case 0xAA: case 0xAB:              /* stos: rax -> [rdi] */
                d.cls = C_MOV; d.hasModrm = false;
                d.strKind = 2; d.repPrefixed = (pF3 || pF2);
                return false;
            case 0xAC: case 0xAD:              /* lods: [rsi] -> rax */
                d.cls = C_MOV; d.hasModrm = false;
                d.strKind = 3; d.repPrefixed = (pF3 || pF2);
                return false;
            default:
                if (op >= 0x70 && op <= 0x7F) { /* jcc rel8 */
                    d.cls = C_BRANCH; d.readsFlags = true; return false;
                }
                d.cls = C_GENERIC; d.approx = true;
                if (memOperand) d.mem = MEM_NONE; /* unknown mem role -> let drain handle */
                return hasModrm;
        }
    }

    if (map == 0x0F) {
        /* (1.14.20) the 0F AE group: fences, flushes, XSAVE/XRSTOR, LDMXCSR/STMXCSR */
        if (op == 0xAE && decodeGroupAE(d, vex, p66, pF2, pF3, memOperand, reg & 7)) return hasModrm;
        /* (1.14.27) streaming stores: MOVNTI (0F C3), MOVNTPS and MOVNTPD (NP and 66 0F 2B; F3 and F2: MOVNTSS and
         * MOVNTSD), MOVNTDQ (66 0F E7), MOVNTQ (NP 0F E7) and the VEX forms. Always a store: without the key they are the
         * micro-ops of the ordinary store, so the core waits for them as for any other; only the key sets ntBytes */
        if (memOperand) {
            uint8_t nb = 0;
            if (op == 0xC3 && !vex && !p66 && !pF2 && !pF3) nb = (rex & 8) ? 8 : 4;
            else if (op == 0x2B) nb = pF3 ? 4 : pF2 ? 8 : (vexL ? 32 : 16);
            else if (op == 0xE7 && !pF2 && !pF3) nb = p66 ? (vexL ? 32 : 16) : 8;
            if (nb) {
                if (op == 0xC3) { setRegIds(RF_GPR, RF_GPR); d.cls = C_MOV; }
                else { setRegIds(RF_VEC, RF_VEC); d.cls = C_VECMOV; }
                d.isPureMove = true; d.regIsSrc = true; d.rmIsDst = true; d.mem = MEM_STORE; d.ntBytes = g_x86NtStores ? nb : 0;
                return hasModrm;
            }
        }
        /* SSE / two-byte forms. Pick register file: most of these are vector. */
        switch (op) {
            case 0x10: case 0x28: case 0x6F:  /* movss/sd/ups/upd, movaps/apd, movdqa/u : RM */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECMOV; d.isPureMove = true;
                d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x11: case 0x29: case 0x7F:  /* store forms MR */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECMOV; d.isPureMove = true;
                d.regIsSrc = true; d.rmIsDst = true;
                if (memOperand) d.mem = MEM_STORE;
                return hasModrm;
            case 0xD6:                         /* movq xmm -> r/m (store) */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECMOV; d.isPureMove = true;
                d.regIsSrc = true; d.rmIsDst = true;
                if (memOperand) d.mem = MEM_STORE;
                return hasModrm;
            case 0x2E: case 0x2F:              /* ucomiss/comiss: reads, sets flags */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECALU; d.writesFlags = true;
                d.regIsSrc = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x54: case 0x55: case 0x56: case 0x57: /* andps/andnps/orps/xorps */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECMOV;             /* logic: cheap */
                d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x51:                         /* sqrt */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_FDIV; d.sqrt = true; d.regIsDst = true; d.rmIsSrc = true;
                sseFp(2);   /* 1.12.18 */
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x58: case 0x5C: case 0x5D: case 0x5F: /* add/sub/min/max */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_FADD;
                if (op == 0x58 || op == 0x5C) sseFp(0);   /* 1.12.18: add/sub only; min/max are compares */
                d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x59:                         /* mul */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_FMUL; d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                sseFp(1);   /* 1.12.18 */
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x5E:                         /* div */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_FDIV; d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                sseFp(2);   /* 1.12.18 */
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x5A: case 0x5B:              /* cvt ps<->pd / dq */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECALU; d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0xAF:                         /* imul r, r/m */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_IMUL; d.writesFlags = true;
                d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0xB6: case 0xB7: case 0xBE: case 0xBF: /* movzx/movsx */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_MOV; d.isPureMove = true;
                d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x1F:                         /* multi-byte NOP (no mem access!) */
                d.cls = C_NOP; return hasModrm;
            case 0x2A:                         /* cvtsi2ss/sd : gpr/mem -> xmm */
                setRegIds(RF_VEC, RF_GPR);
                d.cls = C_VECALU; d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x2C: case 0x2D:              /* cvtss2si etc : xmm/mem -> gpr */
                setRegIds(RF_GPR, RF_VEC);
                d.cls = C_VECALU; d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x6E:                         /* movd/movq gpr/mem -> xmm */
                setRegIds(RF_VEC, RF_GPR);
                d.cls = C_VECMOV; d.isPureMove = true;
                d.xgprMove = !memOperand; d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0x7E:                         /* movd/movq xmm -> gpr/mem (or F3: xmm<-mem) */
                if (pF3) {                     /* movq xmm, xmm/m64 (load form) */
                    setRegIds(RF_VEC, RF_VEC);
                    d.cls = C_VECMOV; d.isPureMove = true;
                    d.regIsDst = true; d.rmIsSrc = true;
                    if (memOperand) d.mem = MEM_LOAD;
                } else {
                    setRegIds(RF_VEC, RF_GPR);
                    d.cls = C_VECMOV; d.isPureMove = true;
                    d.xgprMove = !memOperand; d.regIsSrc = true; d.rmIsDst = true;
                    if (memOperand) d.mem = MEM_STORE;
                }
                return hasModrm;
            case 0x12: case 0x13: case 0x16: case 0x17: /* movlps/movhps */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECMOV; d.isPureMove = true;
                if (op == 0x13 || op == 0x17) { d.regIsSrc = true; d.rmIsDst = true;
                    if (memOperand) d.mem = MEM_STORE; }
                else { d.regIsDst = true; d.rmIsSrc = true;
                    if (memOperand) d.mem = MEM_LOAD; }
                return hasModrm;
            /* --- hint / NOP forms (0x18..0x1F): prefetch, endbr, multi-byte nop.
             * QEMU does not raise a memory callback for these, so NO mem uop. */
            case 0x18: case 0x19: case 0x1A: case 0x1B:
            case 0x1C: case 0x1D: case 0x1E:
                d.cls = C_NOP;
                if (g_x86SwPrefetch && op == 0x18 && memOperand && (reg & 7) <= 3) d.swPf = 1;   /* (1.14.27) PREFETCHNTA, T0, T1, T2 */
                return hasModrm;
            case 0x77:                         /* emms */
                d.cls = C_NOP; return false;
            /* --- SSE2 packed-integer logic (cheap) --- */
            case 0xEF: case 0xEB: case 0xDB: case 0xDF: /* pxor/por/pand/pandn */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECMOV; d.vecInt = true;   /* L201 */
                d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            /* --- SSE2 packed-integer compare / add / sub (vector ALU) --- */
            case 0x74: case 0x75: case 0x76:   /* pcmpeqb/w/d */
            case 0x64: case 0x65: case 0x66:   /* pcmpgtb/w/d */
            case 0xFC: case 0xFD: case 0xFE: case 0xD4: /* paddb/w/d/q */
            case 0xF8: case 0xF9: case 0xFA: case 0xFB: /* psubb/w/d/q */
            case 0xEC: case 0xED: case 0xDC: case 0xDD: /* padds/paddus */
            case 0xE8: case 0xE9: case 0xD8: case 0xD9: /* psubs/psubus */
            case 0xDA: case 0xDE: case 0xEA: case 0xEE: /* pmin/pmax ub/sw */
            case 0xF6:                         /* psadbw */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECALU; d.vecInt = true;   /* L201 */
                d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            /* --- SSE2 packed-integer multiply (higher latency) --- */
            case 0xD5: case 0xE4: case 0xE5: case 0xF4: /* pmullw/pmulhuw/pmulhw/pmuludq */
            case 0xF5:                         /* pmaddwd */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_FMUL; d.vecInt = true;     /* L201: integer multiply on the FP unit */
                d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            /* --- SSE2 packed shifts by xmm/mem --- */
            case 0xD1: case 0xD2: case 0xD3:   /* psrlw/d/q */
            case 0xE1: case 0xE2:              /* psraw/d */
            case 0xF1: case 0xF2: case 0xF3:   /* psllw/d/q */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECALU;
                d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            /* --- SSE2 packed shifts by imm (reg field = ext; rm is the xmm) --- */
            case 0x71: case 0x72: case 0x73:
                d.cls = C_VECALU;
                d.regId = SB_NONE;
                d.rmRegId = memOperand ? SB_NONE : xmmId(rm);
                d.rmIsSrc = true; d.rmIsDst = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            /* --- unpack / pack / shuffle (vector ALU) --- */
            case 0x60: case 0x61: case 0x62: case 0x63:
            case 0x67: case 0x68: case 0x69: case 0x6A:
            case 0x6B: case 0x6C: case 0x6D:   /* punpck and pack ops */
            case 0x70:                         /* pshufd/pshuflw/pshufhw (imm) */
            case 0xC6:                         /* shufps/shufpd */
            case 0x14: case 0x15:              /* unpcklps/unpckhps */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECALU;
                d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            /* --- xmm mask extraction -> GPR --- */
            case 0xD7:                         /* pmovmskb r32, xmm */
            case 0x50:                         /* movmskps/pd r32, xmm */
                setRegIds(RF_GPR, RF_VEC);
                d.cls = C_MOV; d.regIsDst = true; d.rmIsSrc = true;
                /* source is a register (xmm); no memory form */
                return hasModrm;
            /* --- bit scan / count --- */
            case 0xBC: case 0xBD:              /* bsf/bsr (F3: tzcnt/lzcnt) */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_ALU; d.writesFlags = true;
                d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0xB8:                         /* popcnt (F3) r, r/m */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_ALU; d.writesFlags = true;
                d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            /* --- atomics --- */
            case 0xB0: case 0xB1:              /* cmpxchg r/m, r
                                                * (rax implicit operand approximated
                                                * away; explicit reg + rm modeled) */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_ALU; d.writesFlags = true;
                d.regIsSrc = true;              /* the source reg */
                d.rmIsSrc = true; d.rmIsDst = true;
                if (memOperand) d.mem = MEM_RMW;
                if (pLock || memOperand) d.fence = true;
                return hasModrm;
            case 0xC0: case 0xC1:              /* xadd r/m, r */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_ALU; d.writesFlags = true;
                d.regIsSrc = true; d.regIsDst = true;
                d.rmIsSrc = true; d.rmIsDst = true;
                if (memOperand) d.mem = MEM_RMW;
                if (pLock || memOperand) d.fence = true;
                return hasModrm;
            /* --- bit test group --- */
            case 0xA3:                         /* bt  r/m, r (read only) */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_ALU; d.writesFlags = true;
                d.regIsSrc = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                return hasModrm;
            case 0xAB: case 0xB3: case 0xBB:   /* bts/btr/btc r/m, r (rmw) */
                setRegIds(RF_GPR, RF_GPR);
                d.cls = C_ALU; d.writesFlags = true;
                d.regIsSrc = true; d.rmIsSrc = true; d.rmIsDst = true;
                if (memOperand) d.mem = MEM_RMW;
                if (pLock) d.fence = true;
                return hasModrm;
            case 0xBA:                         /* grp8: bt/bts/btr/btc r/m, imm8 */
                d.cls = C_ALU; d.writesFlags = true;
                d.regId = SB_NONE;
                d.rmRegId = memOperand ? SB_NONE : gprId(rm);
                d.rmIsSrc = true;
                if ((reg & 7) >= 5) { d.rmIsDst = true; if (memOperand) d.mem = MEM_RMW; }
                else if (memOperand) d.mem = MEM_LOAD;   /* bt = read only */
                if (pLock) d.fence = true;
                return hasModrm;
            default:
                if (op >= 0x40 && op <= 0x4F) {           /* cmovcc */
                    setRegIds(RF_GPR, RF_GPR);
                    d.cls = C_MOV; d.readsFlags = true;
                    d.regIsDst = true; d.regIsSrc = true; d.rmIsSrc = true;
                    if (memOperand) d.mem = MEM_LOAD;
                    return hasModrm;
                }
                if (op >= 0x90 && op <= 0x9F) {           /* setcc r/m8 */
                    setRegIds(RF_GPR, RF_GPR);
                    d.cls = C_MOV; d.readsFlags = true; d.rmIsDst = true;
                    if (memOperand) d.mem = MEM_STORE;
                    return hasModrm;
                }
                if (op >= 0x80 && op <= 0x8F) {           /* jcc rel32 */
                    d.cls = C_BRANCH; d.readsFlags = true; return false;
                }
                /* other SSE ALU-ish (pxor, packed int, shuffles): treat as
                 * vector ALU with load if mem. */
                setRegIds(RF_VEC, RF_VEC);
                d.cls = C_VECALU; d.vecInt = true;   /* L201: packed-int-ish fallback */
                d.regIsSrc = d.regIsDst = true; d.rmIsSrc = true;
                if (memOperand) d.mem = MEM_LOAD;
                d.approx = true;
                return hasModrm;
        }
    }

    if (map == 0x0F38) {
        if (op == 0xF5) {                 /* BMI2: bzhi (no pp) / pext (F3) /
                                           * pdep (F2): GPR dst = f(rm, vvvv) */
            setRegIds(RF_GPR, RF_GPR);
            d.cls = (pF3 || pF2) ? C_IMUL : C_ALU;  /* pdep/pext ~3cy, bzhi 1cy */
            d.regIsDst = true; d.rmIsSrc = true;
            if (d.vvvvId) d.vvvvId = gprId(d.vvvvId - SB_XMM_BASE); /* vvvv is a GPR here */
            d.writesFlags = (!pF3 && !pF2);          /* bzhi writes flags */
            if (memOperand) d.mem = MEM_LOAD;
            return hasModrm;
        }
        if (op == 0x78 || op == 0x79) {   /* vpbroadcastb/w: pure vec move */
            setRegIds(RF_VEC, RF_VEC);
            d.cls = C_VECMOV; d.isPureMove = true;
            d.regIsDst = true; d.rmIsSrc = true;
            if (memOperand) d.mem = MEM_LOAD;
            return hasModrm;
        }
        setRegIds(RF_VEC, RF_VEC);
        if (op == 0x04) {                 /* (1.14.20) pmaddubsw / vpmaddubsw: packed-integer multiply-add.
                                           * An integer multiply on the vector multiplier, as pmaddwd (0F F5):
                                           * it fell to the approximate vector ALU entry below before. */
            d.cls = C_FMUL; d.vecInt = true;
            d.regIsDst = true; d.rmIsSrc = true;
            d.regIsSrc = !vex;            /* legacy: the destination is also a source; VEX: vvvv is */
            if (vex && !d.vvvvId) d.vvvvId = xmmId(vvvv);
            if (memOperand) d.mem = MEM_LOAD;
            return hasModrm;
        }
        if (op == 0x13 && vex) {          /* (1.14.20) vcvtph2ps (F16C): packed half -> single, a conversion
                                           * (profileClass CONVERT); it fell to the approximate vector ALU
                                           * entry below before. The result is VEX.L wide. */
            d.cls = C_VECALU; d.regIsDst = true; d.rmIsSrc = true;
            if (memOperand) d.mem = MEM_LOAD;
            return hasModrm;
        }
        if (op >= 0x96 && op <= 0xBF) {   /* vfmadd/vfmsub family (VEX) */
            d.cls = C_FMA;
            /* (1.14.14) every FMA reads VEX.vvvv; xmm0 is encoded by a vvvv
             * field of 1111, which the VEX decode above leaves as SB_NONE. */
            if (vex && !d.vvvvId) d.vvvvId = xmmId(vvvv);
            {   /* 1.12.18: precision is VEX.W (W1 = double); the
                 * scalar forms are the odd low nibbles 9/B/D/F (vfmadd132ss
                 * 0x99, ...), the rest packed (VEX.L = 256-bit). */
                const uint8_t lo = op & 0xF;
                const bool scal = (lo == 0x9 || lo == 0xB || lo == 0xD || lo == 0xF);
                d.fpLanes = (uint8_t)(scal ? 1 : (vexW ? 2 : 4) * (vexL ? 2 : 1));
                d.fpCat1 = (uint8_t)((vexW ? 5 : 4) + 1);
            }
            d.regIsDst = d.regIsSrc = true;   /* accumulator dest is also a src */
            d.rmIsSrc = true;
            if (memOperand) d.mem = MEM_LOAD;
            return hasModrm;
        }
        d.cls = C_VECALU; d.regIsDst = true; d.rmIsSrc = true;
        if (memOperand) d.mem = MEM_LOAD;
        d.approx = true;
        return hasModrm;
    }
    if (map == 0x0F3A) {
        setRegIds(RF_VEC, RF_VEC);
        d.cls = C_VECALU; d.regIsDst = true; d.rmIsSrc = true;
        if (memOperand) d.mem = MEM_LOAD;
        d.approx = true;
        return hasModrm;
    }

    /* 1.11.47 (FIX-PRE-FLEET L210): x87 (D8-DF, one-byte map) is REAL
     * floating point and used to fall through to C_GENERIC -> the census's
     * integer bucket -- FP work priced as integer AND escaping the soft-float
     * charge on FPU-less elements, the mirror image of L201. Classed as FP;
     * still approx (no per-op x87 uop model, and none is invented). */
    if (map == 1 && op >= 0xD8 && op <= 0xDF) {
        d.cls = C_FADD; d.approx = true;
        d.fpCat1 = 8 + 1; d.fpLanes = 1;   /* 1.12.18: x87, precision unknown statically */
        if (memOperand) d.mem = MEM_LOAD;
        return hasModrm;
    }
    d.cls = C_GENERIC; d.approx = true;
    return hasModrm;
}

/* ==================================================================== *
 *  (1.14.17) Profile class and micro-op rules.
 *  The instruction forms below are the ones whose timing differs from the
 *  class that carried them before. See params/isa/x86_64.yaml for the values
 *  and their sources.
 * ==================================================================== */
static inline bool insnHasImmediate(const Decoded& d) {
    const uint8_t op = d.dbgOp;
    if (d.dbgMapIdx == 0) {
        if (op == 0x04 || op == 0x05 || op == 0x0C || op == 0x0D ||
            op == 0x14 || op == 0x15 || op == 0x1C || op == 0x1D ||
            op == 0x24 || op == 0x25 || op == 0x2C || op == 0x2D ||
            op == 0x34 || op == 0x35 || op == 0x3C || op == 0x3D) return true;
        if (op == 0x68 || op == 0x69 || op == 0x6A || op == 0x6B) return true;
        if (op >= 0x80 && op <= 0x83) return true;
        if (op == 0xA8 || op == 0xA9) return true;
        if (op >= 0xB0 && op <= 0xBF) return true;
        if (op == 0xC0 || op == 0xC1 || op == 0xC2 || op == 0xC6 || op == 0xC7) return true;
        if (op == 0xCD) return true;
        if ((op == 0xF6 || op == 0xF7) && (d.dbgReg == 0 || d.dbgReg == 1)) return true;
        return false;
    }
    if (d.dbgMapIdx == 1) {
        if (op >= 0x70 && op <= 0x73) return true;
        if (op == 0xA4 || op == 0xA5 || op == 0xAC || op == 0xAD || op == 0xBA) return true;
        if (op == 0xC2 || op == 0xC4 || op == 0xC5 || op == 0xC6) return true;
        return false;
    }
    if (d.dbgMapIdx == 3) return true;   /* 0F 3A forms take imm8 */
    return false;
}

static inline bool isIntShift(const Decoded& d) {
    if (d.dbgMapIdx == 0)
        return (d.dbgOp == 0xC0 || d.dbgOp == 0xC1 ||
                (d.dbgOp >= 0xD0 && d.dbgOp <= 0xD3));
    if (d.dbgMapIdx == 1)
        return (d.dbgOp == 0xA4 || d.dbgOp == 0xA5 || d.dbgOp == 0xAC || d.dbgOp == 0xAD);
    return false;
}

static inline bool isVecShift(const Decoded& d) {
    if (d.dbgMapIdx != 1) return false;
    switch (d.dbgOp) {
        case 0xD1: case 0xD2: case 0xD3:
        case 0xE1: case 0xE2:
        case 0xF1: case 0xF2: case 0xF3:
        case 0x71: case 0x72: case 0x73:
            return true;
        default:
            return false;
    }
}

static inline bool isConvert(const Decoded& d) {
    if (d.dbgMapIdx == 2) return d.dbgOp == 0x13;   /* (1.14.20) vcvtph2ps */
    if (d.dbgMapIdx != 1) return false;
    switch (d.dbgOp) {
        case 0x2A: case 0x2C: case 0x2D:       /* cvtsi2ss/sd, cvtss/sd2si */
        case 0x5A: case 0x5B:                 /* cvtps2pd/cvtpd2ps, cvtps2dq/... */
        case 0xE6:                            /* cvttpd2dq/cvtdq2pd/... */
            return true;
        default:
            return false;
    }
}

static inline bool isPlainGprMove(const Decoded& d) {
    return d.cls == C_MOV && d.isPureMove && d.mem == MEM_NONE && d.dbgMapIdx == 0 &&
           (d.dbgOp == 0x88 || d.dbgOp == 0x89 || d.dbgOp == 0x8A || d.dbgOp == 0x8B);
}

static inline uint8_t profileClass(const Decoded& d) {
    switch (d.cls) {
        case C_ALU:    return isIntShift(d) ? isaprofile::SHIFT : isaprofile::ALU;
        case C_MOV:
            if (d.dbgMapIdx == 1 && d.dbgOp >= 0x40 && d.dbgOp <= 0x4F)
                return isaprofile::CMOV;
            if (d.xgprMove) return isaprofile::XGMOV;
            /* movzx/movsx, mov imm, movsxd, setcc, xchg: an ALU operation,
             * not a register move that can be eliminated. */
            if (d.dbgMapIdx == 0 && isPlainGprMove(d)) return isaprofile::MOV;
            return isaprofile::ALU;
        case C_LEA:    return isaprofile::LEA;
        case C_IMUL:   return isaprofile::IMUL;
        case C_IDIV:   return isaprofile::IDIV;
        case C_FADD:
            if (d.fpCat1 == 1) return isaprofile::FADDS;
            return isaprofile::FADDD;      /* fpCat1 3 (double) or 0 (min/max) */
        case C_FMUL:
            if (d.vecInt) return isaprofile::VECMUL;
            if (d.fpCat1 == 2) return isaprofile::FMULS;
            return isaprofile::FMULD;
        case C_FDIV:
            if (d.sqrt) return (d.fpCat1 == 8) ? isaprofile::FSQRTSD : isaprofile::FSQRTS;
            return (d.fpCat1 == 8) ? isaprofile::FDIVD : isaprofile::FDIVS;
        case C_FMA:
            return (d.fpCat1 == 6) ? isaprofile::FMAD : isaprofile::FMAS;
        case C_VECMOV:
            /* (1.14.17) movd/movq between a GPR and an XMM register is a
             * cross-register-file move, not a vector register move. */
            if (d.xgprMove) return isaprofile::XGMOV;
            return isaprofile::VECMOV;
        case C_VECALU:
            if (d.dbgMapIdx == 1 && (d.dbgOp == 0x2E || d.dbgOp == 0x2F))
                return isaprofile::FCMP;
            if (isVecShift(d)) return isaprofile::VECSHIFT;
            if (isConvert(d)) return isaprofile::CONVERT;
            return isaprofile::VECALU;
        case C_BRANCH: return isaprofile::BRANCH;
        case C_NOP:    return isaprofile::NOP;
        default:       return isaprofile::GENERIC;
    }
}

/* (1.14.17) The macro-fusion rule of the Intel optimization manual, Table 3-1
 * (Sandy Bridge) and Table 3-2 (Haswell; the manual's last published
 * macro-fusion table): TEST/AND fuse with every Jcc condition, ADD/SUB/CMP
 * with carry/zero/be/a and l/ge/le/g, INC/DEC with equal/not-equal and
 * l/ge/le/g. A memory-immediate first instruction does not fuse. */
enum FlagOpKind { FOK_NONE, FOK_TESTAND, FOK_ADDSUBCMP, FOK_INCDEC };

static inline FlagOpKind flagOpKind(const Decoded& d) {
    if (d.cls != C_ALU || !d.writesFlags || d.dbgMapIdx != 0) return FOK_NONE;
    const uint8_t op = d.dbgOp;
    if (op == 0x84 || op == 0x85 || op == 0xA8 || op == 0xA9) return FOK_TESTAND;
    if ((op == 0xF6 || op == 0xF7) && (d.dbgReg == 0 || d.dbgReg == 1)) return FOK_TESTAND;
    if ((op == 0xFE || op == 0xFF) && (d.dbgReg == 0 || d.dbgReg == 1)) return FOK_INCDEC;
    if (op >= 0x80 && op <= 0x83) {
        switch (d.dbgReg) {
            case 0: case 5: case 7: return FOK_ADDSUBCMP;   /* add, sub, cmp */
            case 4:                 return FOK_TESTAND;     /* and */
            default:                return FOK_NONE;        /* or, adc, sbb, xor */
        }
    }
    const uint8_t hi = op & 0xF8;
    if (hi == 0x00 || hi == 0x28 || hi == 0x38) return FOK_ADDSUBCMP;  /* add, sub, cmp */
    if (hi == 0x20) return FOK_TESTAND;                               /* and */
    return FOK_NONE;
}

static inline bool macroFuses(const Decoded& first, const Decoded& second) {
    if (second.cls != C_BRANCH) return false;
    int cond = -1;
    if (second.dbgMapIdx == 0 && second.dbgOp >= 0x70 && second.dbgOp <= 0x7F)
        cond = second.dbgOp & 0x0F;
    else if (second.dbgMapIdx == 1 && second.dbgOp >= 0x80 && second.dbgOp <= 0x8F)
        cond = second.dbgOp & 0x0F;
    if (cond < 0) return false;
    const FlagOpKind k = flagOpKind(first);
    if (k == FOK_NONE) return false;
    if ((first.mem == MEM_LOAD || first.mem == MEM_RMW) && insnHasImmediate(first))
        return false;   /* memory-immediate comparison does not macro-fuse */
    if (k == FOK_TESTAND) return true;
    if (k == FOK_ADDSUBCMP) return (cond >= 2 && cond <= 7) || cond >= 0x0C;
    return cond == 4 || cond == 5 || cond >= 0x0C;   /* INC/DEC */
}

/* (1.14.20) The micro-ops of a decoded 0F AE instruction (decodeGroupAE).
 * A fence is one UOP_FENCE carrying its kind; the cores give each kind its
 * ordering (ooo_core.cpp, in_order_core.cpp). A flush (CLFLUSH, CLFLUSHOPT,
 * CLWB) is one store-like micro-op that takes a store-queue entry but consumes
 * no delivered access: the translator reports no memory access for it, so the
 * block's load and store counts do not include it. XSAVE and XRSTOR (and the
 * FX forms) are one microcoded micro-op of their kind and no load or store:
 * the translator reports no access for them either (a decoded load or store
 * would find no address on every execution), so the area is not charged to the
 * cache model. LDMXCSR and STMXCSR are one load and one store, which the
 * translator does report. */
static inline void emitFenceUops(const Decoded& d, std::vector<DynUop>& v,
                                 uint32_t decCycle, uint32_t& loads, uint32_t& stores) {
    const uint8_t k = d.fenceKind;
    switch (k) {
        case isaprofile::FK_LFENCE: case isaprofile::FK_MFENCE: case isaprofile::FK_SFENCE:
            pushUop(v, UOP_FENCE, SB_NONE, SB_NONE, SB_NONE, SB_NONE,
                    1, PORTS_ALU, 0, decCycle, SB_NONE, isaprofile::FENCE, 0, false, k);
            break;
        case isaprofile::FK_CLFLUSH: case isaprofile::FK_CLFLUSHOPT: case isaprofile::FK_CLWB:
            pushUop(v, UOP_STORE, d.baseId, d.indexId, SB_NONE, SB_NONE,
                    0, PORTS_STORE, 0, decCycle, SB_NONE, isaprofile::STORE, 0, false, k);
            break;
        case isaprofile::FK_XSAVE: case isaprofile::FK_XRSTOR:
            pushUop(v, UOP_FENCE, d.baseId, d.indexId, SB_NONE, SB_NONE,
                    1, PORTS_ALU, 0, decCycle, SB_NONE, isaprofile::FENCE, 0, false, k);
            break;
        case isaprofile::FK_LDMXCSR:
            pushUop(v, UOP_LOAD, d.baseId, d.indexId, SB_NONE, SB_NONE,
                    0, PORTS_LOAD, 0, decCycle, SB_NONE, isaprofile::LOAD);
            loads++;
            break;
        default:   /* FK_STMXCSR */
            pushUop(v, UOP_STORE, SB_NONE, d.baseId, SB_NONE, SB_NONE,
                    0, PORTS_STORE, 0, decCycle, SB_NONE, isaprofile::STORE);
            stores++;
            break;
    }
}

/* ==================================================================== *
 *  Emit uops for one decoded instruction into `v`.
 *  li/si: running load/store temp indices reset per instruction.
 *  decCycle: front-end decode cycle for this instruction's uops.
 *  Returns via loads/stores the count of memory-access uops emitted.
 * ==================================================================== */
static inline void emitUops(const Decoded& d, std::vector<DynUop>& v,
                            uint32_t decCycle, uint32_t& loads, uint32_t& stores) {
    if (d.fenceKind) { emitFenceUops(d, v, decCycle, loads, stores); return; }   /* (1.14.20) */
    if (d.swPf) {   /* (1.14.27) no delivered access belongs to it: the block's load count leaves it out */
        pushUop(v, UOP_LOAD, d.baseId, d.indexId, SB_NONE, SB_NONE, 0, PORTS_LOAD, 0, decCycle, SB_NONE, isaprofile::LOAD, 0, false, kSwPrefetchKind);
        return;
    }
    ClassInfo ci = classInfo(d.cls);
    const uint8_t pcls = profileClass(d);
    const uint16_t LT = REG_LOAD_TEMP;    /* per-instruction load temp */
    bool doLoad  = (d.mem == MEM_LOAD || d.mem == MEM_RMW);
    bool doStore = (d.mem == MEM_STORE || d.mem == MEM_RMW);
    /* (1.14.17) A load+op pair is one micro-op at the front end and two in the
     * scheduler (manual 3.4.2.1). A RIP-relative access that also needs an
     * immediate is the documented exception. */
    const bool microFuse = doLoad && !(d.ripRel && insnHasImmediate(d));
    /* (1.14.17) A store whose address is RIP-relative and which also needs an
     * immediate does not micro-fuse its address and data micro-ops. */
    const uint8_t storeFuse = (d.ripRel && insnHasImmediate(d)) ? FUSE_STORE_UNFUSED : 0;

    /* ---- string ops (movs/stos/lods) ---- */
    if (d.strKind) {
        const uint16_t RAX = gprId(0), RCX = gprId(1), RSI = gprId(6), RDI = gprId(7);
        if (d.repPrefixed) {
            /* REP form: the iteration count is dynamic (rcx), so the memory
             * uops are intentionally NOT emitted statically -- the cores drain
             * the ACTUAL QEMU-delivered accesses through the cache at serial
             * L1 throughput (block-copy cost model) and classify them as rep
             * traffic (DynBbl.repInstrs > 0). Here we only model the register
             * side: pointer/count updates depending on rcx. */
            if (d.strKind == 1) {           /* rep movs: rsi, rdi, rcx */
                pushUop(v, UOP_GENERAL, RCX, RSI, RSI, SB_NONE, 1, PORTS_ALU, 0, decCycle, SB_NONE, isaprofile::ALU);
                pushUop(v, UOP_GENERAL, RCX, RDI, RDI, RCX, 1, PORTS_ALU, 0, decCycle, SB_NONE, isaprofile::ALU);
            } else if (d.strKind == 2) {    /* rep stos: rax value, rdi, rcx */
                pushUop(v, UOP_GENERAL, RCX, RDI, RDI, RCX, 1, PORTS_ALU, 0, decCycle, SB_NONE, isaprofile::ALU);
            } else {                        /* rep lods (rare): rsi, rcx, rax */
                pushUop(v, UOP_GENERAL, RCX, RSI, RSI, RAX, 1, PORTS_ALU, 0, decCycle, SB_NONE, isaprofile::ALU);
            }
            return;
        }
        /* Non-REP single-shot forms: exactly one load and/or store -- emit
         * matching memory uops so runtime callback counts line up exactly. */
        if (d.strKind == 1) {               /* movs: [rsi] -> [rdi], ptr updates */
            pushUop(v, UOP_LOAD, RSI, SB_NONE, LT, RSI, 0, PORTS_LOAD, 0, decCycle, SB_NONE, isaprofile::LOAD);
            pushUop(v, UOP_STORE, LT, RDI, RDI, SB_NONE, 0, PORTS_STORE, 0, decCycle, SB_NONE, isaprofile::STORE);
            loads++; stores++;
        } else if (d.strKind == 2) {        /* stos: rax -> [rdi] */
            pushUop(v, UOP_STORE, RAX, RDI, RDI, SB_NONE, 0, PORTS_STORE, 0, decCycle, SB_NONE, isaprofile::STORE);
            stores++;
        } else {                            /* lods: [rsi] -> rax */
            pushUop(v, UOP_LOAD, RSI, SB_NONE, RAX, RSI, 0, PORTS_LOAD, 0, decCycle, SB_NONE, isaprofile::LOAD);
            loads++;
        }
        return;
    }

    /* ---- grp3 widening mul / div with correct rdx:rax pair semantics ---- */
    if (d.gp3) {
        const uint16_t RAX = gprId(0), RDX = gprId(2);
        uint16_t src = d.rmRegId;           /* rm register source... */
        if (doLoad) {                       /* ...or loaded memory operand */
            pushUop(v, UOP_LOAD, d.baseId, d.indexId, LT, SB_NONE,
                    0, PORTS_LOAD, 0, decCycle, SB_NONE, isaprofile::LOAD);
            loads++;
            src = LT;
        }
        if (d.gp3 == 2) {
            /* div/idiv: reads rdx:rax + src (3 sources > 2 slots) -> merge the
             * rdx:rax pair into an exec temp, then divide. Both rax (quotient)
             * and rdx (remainder) become ready at divide completion. */
            pushUop(v, UOP_GENERAL, RAX, RDX, REG_EXEC_TEMP, SB_NONE,
                    1, PORTS_ALU, 0, decCycle, SB_NONE, isaprofile::ALU);
            pushUop(v, UOP_GENERAL, REG_EXEC_TEMP, src, RAX, RDX,
                    ci.lat, ci.port, ci.extraSlots, decCycle, SB_NONE, pcls);
        } else if (d.gp3 == 1) {
            /* widening mul: rdx:rax = rax * src (2 sources, 2 dests: exact) */
            pushUop(v, UOP_GENERAL, RAX, src, RAX, RDX,
                    ci.lat, ci.port, ci.extraSlots, decCycle, SB_NONE, pcls);
        } else {
            /* 8-bit form: al/ah/ax all alias the rax scoreboard id */
            pushUop(v, UOP_GENERAL, RAX, src, RAX, SB_NONE,
                    ci.lat, ci.port, ci.extraSlots, decCycle, SB_NONE, pcls);
        }
        return;
    }

    /* Collect up to 2 source and 2 dest registers for the compute uop. */
    uint16_t src[2] = {SB_NONE, SB_NONE}; int ns = 0;
    uint16_t dst[2] = {SB_NONE, SB_NONE}; int nd = 0;
    auto addS = [&](uint16_t r){ if (r && ns < 2) src[ns++] = r; };
    auto addD = [&](uint16_t r){ if (r && nd < 2) dst[nd++] = r; };

    /* ---- pure move: mem<->reg with no computation ---- */
    if (d.isPureMove && d.mem == MEM_LOAD) {
        /* value flows mem -> dest reg: single LOAD uop writing the dest reg */
        uint16_t rd = d.regIsDst ? d.regId : (d.rmIsDst ? d.rmRegId : SB_NONE);
        pushUop(v, UOP_LOAD, d.baseId, d.indexId, rd, SB_NONE,
                0, PORTS_LOAD, 0, decCycle, SB_NONE, isaprofile::LOAD);
        loads++; return;
    }
    if (d.isPureMove && d.mem == MEM_STORE) {
        uint16_t val = d.regIsSrc ? d.regId : (d.rmIsSrc ? d.rmRegId : SB_NONE);
        pushUop(v, UOP_STORE, val, d.baseId, SB_NONE, SB_NONE,
                0, PORTS_STORE, 0, decCycle, SB_NONE, isaprofile::STORE, storeFuse);
        stores++; return;
    }
    if (d.isPureMove && d.mem == MEM_NONE) {
        /* reg<->reg or reg<-imm move */
        if (d.rmIsSrc) addS(d.rmRegId);
        if (d.regIsSrc) addS(d.regId);
        if (d.regIsDst) addD(d.regId);
        if (d.rmIsDst)  addD(d.rmRegId);
        pushUop(v, UOP_GENERAL, src[0], src[1], dst[0], dst[1],
                ci.lat, ci.port, ci.extraSlots, decCycle, SB_NONE, pcls);
        return;
    }

    /* ---- lea: address computation, no memory access ---- */
    if (d.cls == C_LEA) {
        addS(d.baseId); addS(d.indexId);
        addD(d.regId);
        pushUop(v, UOP_GENERAL, src[0], src[1], dst[0], dst[1],
                ci.lat, ci.port, ci.extraSlots, decCycle, SB_NONE, pcls);
        return;
    }

    /* ---- general path (ALU / FP / vector, optionally load-op / rmw) ---- */
    uint32_t computeDec = decCycle;
    if (doLoad) {
        pushUop(v, UOP_LOAD, d.baseId, d.indexId, LT, SB_NONE,
                0, PORTS_LOAD, 0, decCycle, SB_NONE, isaprofile::LOAD);
        loads++;
        computeDec = decCycle;  /* same decode group; dep enforced by scoreboard */
    }

    /* compute sources */
    if (d.cls == C_FMA) {
        /* (1.14.17) The accumulator is the destination register and source
         * slot 2, where the core's accumulate-forwarding rule reads it; the
         * two multiplicands take slots 0 and 1. */
        if (d.mem == MEM_LOAD) addS(LT);
        else if (d.rmIsSrc) addS(d.rmRegId);
        if (d.vvvvId) addS(d.vvvvId);
    } else {
        if (d.mem == MEM_LOAD || d.mem == MEM_RMW) addS(LT);  /* loaded value */
        if (d.rmIsSrc && d.mem == MEM_NONE) addS(d.rmRegId);
        if (d.regIsSrc) addS(d.regId);
        /* VEX third operand (vvvv), lowest priority: consumed only when a
         * source slot remains (e.g. BMI2 bzhi/pdep/pext reg forms). */
        if (d.vvvvId) addS(d.vvvvId);
    }
    if (d.readsFlags) addS(SB_FLAGS);

    /* compute dests */
    uint16_t resultReg = SB_NONE;
    if (d.regIsDst) { addD(d.regId); resultReg = d.regId; }
    if (d.rmIsDst && d.mem == MEM_NONE) { addD(d.rmRegId); resultReg = d.rmRegId; }
    if (doStore) {
        /* result must be produced into a temp the store can read */
        resultReg = LT;
        addD(LT);
    }
    if (d.writesFlags) addD(SB_FLAGS);

    UopType ct = (d.cls == C_BRANCH) ? UOP_GENERAL : UOP_GENERAL;
    uint16_t src2 = (d.cls == C_FMA) ? d.regId : SB_NONE;
    pushUop(v, ct, src[0], src[1], dst[0], dst[1],
            ci.lat, ci.port, ci.extraSlots, computeDec, src2,
            pcls, microFuse ? FUSE_MICRO : 0, d.cls == C_FMA);

    if (doStore) {
        pushUop(v, UOP_STORE, resultReg, d.baseId, SB_NONE, SB_NONE,
                0, PORTS_STORE, 0, computeDec, SB_NONE, isaprofile::STORE, storeFuse);
        stores++;
    }

    /* Fence (lock-prefixed atomics / mfence): serialize younger memory ops. */
    if (d.fence) {
        pushUop(v, UOP_FENCE, SB_NONE, SB_NONE, SB_NONE, SB_NONE,
                1, PORTS_ALU, 0, computeDec, SB_NONE, isaprofile::FENCE);
    }
}

/* PIMID 1.12.18: integer census
 * category + 1 of a decoded instruction (decoder_simple.h; 0 = not
 * counted): scalar GPR add/logic (C_ALU) and multiply (C_IMUL of the
 * one-byte map and 0F AF; the 0F38 F5 pdep/pext is a bit deposit, not a
 * multiply) by operand width, and divide (C_IDIV). Byte forms (8 bit):
 * one-byte map 00-3F with low bits 0/2/4, 80, 82, 84, A8, C0, D0, D2, F6,
 * FE; 0F B0 (cmpxchg), 0F C0 (xadd) (Intel SDM Vol. 2, opcode map A.3). */
static inline int intCensusCat(const Decoded& d) {
    int base;
    if (d.cls == C_ALU) base = 0;
    else if (d.cls == C_IMUL && d.dbgMapIdx != 2) base = 4;
    else if (d.cls == C_IDIV) return 8 + 1;
    else return 0;
    const uint8_t op = d.dbgOp;
    bool byteForm = false;
    if (d.dbgMapIdx == 0)
        byteForm = (op < 0x40 && (op & 1) == 0 && (op & 7) <= 4) || op == 0x80 || op == 0x82 ||
                   op == 0x84 || op == 0xA8 || op == 0xC0 || op == 0xD0 || op == 0xD2 || op == 0xF6 || op == 0xFE;
    else if (d.dbgMapIdx == 1)
        byteForm = (op == 0xB0 || op == 0xC0);
    const int w = byteForm ? 0 : (d.intW == 64 ? 3 : (d.intW == 16 ? 1 : 2));
    return base + w + 1;
}

/* ==================================================================== *
 *  Build a fully-decoded BblInfo (with populated oooBbl) for a TB.
 *  insnBytes[k] / insnLens[k] describe instruction k. Allocated from the
 *  ZSim global heap so it persists across phases (matches decoder_simple).
 * ==================================================================== */
static inline BblInfo* createDecodedBblInfo(uint64_t bblAddr,
        const uint8_t (*insnBytes)[16], const uint8_t* insnLens,
        uint32_t nInsns, uint32_t tbBytes,
        std::vector<uint16_t>* outApproxKeys = nullptr) {
    std::vector<DynUop> uops;
    uops.reserve(nInsns * 2 + 1);
    uint32_t approx = 0;
    uint32_t repInstrs = 0;
    uint32_t decWidth = 4;  /* front-end decode/issue width for decCycle spread */
    uint32_t emitted = 0;

    /* 1.11.10: census the classes the decoder already determines, so
     * the instruction mix is COUNTED rather than assumed. Saturating at
     * uint16_t max because a basic block with 65k instructions of one class
     * is not a thing that happens -- if it ever did, clamping is visible in
     * the ratios while wrapping would silently invert them. */
    uint32_t cInt = 0, cMul = 0, cFp = 0, cBr = 0, cLd = 0, cSt = 0;
    uint32_t cVmR = 0, cVmL = 0, cVmS = 0;   /* 1.12.18: pure vector moves (a subset of cFp), by form */
    FpOpCensus fpc; memset(&fpc, 0, sizeof(fpc));   /* 1.12.18: FP operations by type/precision */
    bool anyFpc = false;
    Decoded prevD;                     /* (1.14.17) macro-fusion looks at the previous instruction */
    memset(&prevD, 0, sizeof(prevD));
    bool havePrev = false;
    uint32_t fusedMicroCount = 0, fusedMacroCount = 0;
    const isaprofile::Model& oooProf = isaprofile::oooModel();   /* (1.14.17) the decode-width compression is a property of this model */
    for (uint32_t k = 0; k < nInsns; k++) {
        Decoded d;
        decodeOne(insnBytes[k], insnLens[k], d);
        /* (1.14.20) the debug census: explicit fences and flushes decoded (printed under
         * PIMID_DEBUG_CHECKS only) */
        if (d.fenceKind) isaprofile::fenceCount(isaprofile::g_fenceCensus.decoded[d.fenceKind]);
        if (d.fence) isaprofile::fenceCount(isaprofile::g_fenceCensus.locked);
        uint32_t loads = 0, stores = 0;
        uint32_t decCycle = emitted / decWidth;
        const uint32_t nBefore = (uint32_t)uops.size();
        emitUops(d, uops, decCycle, loads, stores);
        if (havePrev && d.cls == C_BRANCH && (uint32_t)uops.size() > nBefore &&
            macroFuses(prevD, d)) {
            uops.back().fuse |= FUSE_MACRO;
            fusedMacroCount++;
        }
        for (uint32_t u = nBefore; u < (uint32_t)uops.size(); u++) {
            if (uops[u].fuse & FUSE_MICRO) fusedMicroCount++;
        }
        prevD = d; havePrev = true;
        /* (1.14.17) A stated micro-op rule counts the pair once at the
         * decoder's front end too. A model that does not state the rule keeps
         * the per-uop decode spread (the 1.14.16 behaviour). */
        const uint32_t fused = (oooProf.microFusion ? fusedMicroCount : 0) +
                               (oooProf.macroFusion ? fusedMacroCount : 0);
        emitted = (uint32_t)uops.size() - fused;
        cLd += loads; cSt += stores;
        switch (d.cls) {
            case C_IMUL: case C_IDIV:                       cMul++; break;
            /* 1.11.47 (L201): vecInt routes packed-INTEGER SIMD to the int
             * (or mul) bucket the work belongs to; only genuinely
             * floating-point vector ops stay FP. */
            case C_FMUL: if (d.vecInt) { cMul++; break; }
                         cFp++; break;
            case C_VECALU: case C_VECMOV:
                         if (d.vecInt) { cInt++; break; }
                         cFp++;
                         /* 1.12.18: (bug 1b) a PURE vector move (movss/movsd/
                          * movaps/movd/movq ...: a load, a store or a register
                          * copy) stays in the FP class -- the instruction counts
                          * and the soft-float timing charge read cFp and are
                          * unchanged -- and is ALSO counted here by form, so the
                          * power model prices it as register-file / load-store
                          * activity and never as an FPU operation. */
                         if (d.cls == C_VECMOV && d.isPureMove) {
                             if (d.mem == MEM_LOAD) cVmL++;
                             else if (d.mem == MEM_STORE) cVmS++;
                             else cVmR++;
                         }
                         break;
            case C_FADD: case C_FDIV: case C_FMA:           cFp++;  break;
            case C_BRANCH:                                  cBr++;  break;
            default:                                        cInt++; break;
        }
        if (d.fpCat1 && !d.vecInt) {   /* 1.12.18: a subset of cFp */
            fpc.ins[d.fpCat1 - 1]++; fpc.lanes[d.fpCat1 - 1] += d.fpLanes; anyFpc = true;
        }
        if (const int ic = intCensusCat(d)) {   /* PIMID 1.12.18: a subset of cInt / cMul */
            fpc.iops[ic - 1]++; anyFpc = true;
        }
        if (d.strKind && d.repPrefixed) repInstrs++;
        if (d.approx || d.cls == C_GENERIC) {
            approx++;
            if (outApproxKeys) outApproxKeys->push_back(dbgKey(d));
        }
    }
    auto sat16 = [](uint32_t v) -> uint16_t {
        return (uint16_t)((v > 0xFFFFu) ? 0xFFFFu : v);
    };

    uint32_t nUops = (uint32_t)uops.size();
    /* Allocate BblInfo + DynBbl with room for nUops (at least 1 for the header). */
    uint32_t hdrUops = nUops ? nUops : 1;
    size_t total = sizeof(BblInfo) + DynBbl::bytes(hdrUops);
    BblInfo* bbl = static_cast<BblInfo*>(__gm_calloc(1, total));
    bbl->instrs = nInsns;
    bbl->bytes = tbBytes;
    bbl->nInt = sat16(cInt); bbl->nMul = sat16(cMul); bbl->nFp = sat16(cFp);
    bbl->nBr  = sat16(cBr);  bbl->nLoad = sat16(cLd); bbl->nStore = sat16(cSt);
    auto sat8 = [](uint32_t v) -> uint8_t { return (uint8_t)((v > 0xFFu) ? 0xFFu : v); };   // 1.12.18
    bbl->nVmovReg = sat8(cVmR); bbl->nVmovLd = sat8(cVmL); bbl->nVmovSt = sat8(cVmS);   // 1.12.18 (bug 1b)
    DynBbl& db = bbl->oooBbl[0];
    db.addr = bblAddr;
    db.uops = nUops;
    db.approxInstrs = sat16(approx);       /* 1.12.18: <= 1024 per block, exact */
    db.repInstrs = sat16(repInstrs);
    db.fpCensusIdx = anyFpc ? fpCensusAdd(fpc) : 0;   /* 1.12.18 */
    for (uint32_t u = 0; u < nUops; u++) db.uop[u] = uops[u];
    return bbl;
}

}  // namespace x86dec

#endif  // X86_DECODER_H_

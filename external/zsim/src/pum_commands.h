/* (1.14.19) PuM command sequences and their timing.
 *
 * A PuM operation expands into DRAM primitives: a two-wordline activation
 * (AAP), a three-wordline activation (AP/TRA), or a commodity RowClone
 * fast-parallel-mode copy (AAP_FPM, two full activations). The counts per
 * operation and width follow the published sequences:
 *
 *   copy / init      RowClone FPM, ACT-ACT-PRE, 2*tRAS + tRP
 *                    [R] arXiv:1805.03502 Sec. 2.1 p.2
 *   AND/OR/NAND/NOR  Ambit AAP sequences, 4 or 5 AAPs
 *                    [A] arXiv:1905.09822 Fig. 20 pp.20-21
 *   NOT              two AAPs, [A] Sec. 3.2 pp.17-18
 *   XOR/XNOR         5 AAPs and 2 APs, [A] Fig. 20c p.21
 *   AP/TRA           one three-wordline activation and precharge, tRAS + tRP
 *   add/sub          6n+1 AAPs and 2n APs for n bits
 *                    [S] arXiv:2105.12839 Fig. 5c p.6, Table 5 p.21
 *   mul/cmp/relu     totals from [S] Table 5 p.21; the AAP/AP split is the
 *                    implementation's micro-program allocation (the paper
 *                    publishes the sum only), and the sum is what the golden
 *                    test checks.
 *
 * The Ambit AAP overlaps its two activations through the split B-group
 * decoder: tRAS + 4 ns + tRP [A] Sec. 4.3 p.22. The 4 ns is a SPICE-derived
 * overlap, not a JEDEC parameter, and is a per-technology parameter
 * (pum.aap_overhead_ns). A commodity RowClone FPM copy keeps two full
 * activations (2*tRAS + tRP) because it has no such decoder.
 */
#ifndef PIMID_PUM_COMMANDS_H
#define PIMID_PUM_COMMANDS_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace pimid {

enum PumOpCode : uint32_t {
    PUM_COPY = 1,
    PUM_INIT0,
    PUM_INIT1,
    PUM_AND,
    PUM_OR,
    PUM_NOT,
    PUM_XOR,
    PUM_NAND,
    PUM_NOR,
    PUM_XNOR,
    PUM_ADD,
    PUM_SUB,
    PUM_MUL,
    PUM_CMP_EQ,
    PUM_CMP_GT,
    PUM_CMP_GE,
    PUM_RELU,
    PUM_TRANSPOSE
};

inline const char* pumOpName(uint32_t op) {
    switch (op) {
        case PUM_COPY: return "copy";
        case PUM_INIT0: return "init0";
        case PUM_INIT1: return "init1";
        case PUM_AND: return "and";
        case PUM_OR: return "or";
        case PUM_NOT: return "not";
        case PUM_XOR: return "xor";
        case PUM_NAND: return "nand";
        case PUM_NOR: return "nor";
        case PUM_XNOR: return "xnor";
        case PUM_ADD: return "add";
        case PUM_SUB: return "sub";
        case PUM_MUL: return "mul";
        case PUM_CMP_EQ: return "cmp_eq";
        case PUM_CMP_GT: return "cmp_gt";
        case PUM_CMP_GE: return "cmp_ge";
        case PUM_RELU: return "relu";
        case PUM_TRANSPOSE: return "transpose";
        default: return "?";
    }
}

inline bool pumOpIsArithmetic(uint32_t op) {
    return op == PUM_ADD || op == PUM_SUB || op == PUM_MUL ||
           op == PUM_CMP_EQ || op == PUM_CMP_GT || op == PUM_CMP_GE || op == PUM_RELU;
}

inline bool pumWidthValid(unsigned width) {
    return width == 1 || width == 8 || width == 16 || width == 32 || width == 64;
}

struct PumTiming {
    double tckNs = 0.625;   /* part record: one DRAM clock */
    int nRAS = 0;           /* part record: row active time, DRAM clocks */
    int nRP = 0;            /* part record: precharge time, DRAM clocks */
    double aapOverheadNs = 4.0;   /* [A] Sec. 4.3 p.22 */
};

inline double pumTRASNs(const PumTiming& t) { return (double)t.nRAS * t.tckNs; }
inline double pumTRPNs(const PumTiming& t) { return (double)t.nRP * t.tckNs; }

enum PumPrimKind : uint8_t { PUM_PRIM_AAP_FPM = 0, PUM_PRIM_AAP = 1, PUM_PRIM_AP = 2, PUM_PRIM_LISA = 3 };

/* One primitive family's latency. FPM copies are commodity RowClone
 * (2*tRAS + tRP); an Ambit AAP overlaps its second activation (tRAS + 4 ns +
 * tRP); an AP raises three wordlines in one activation (tRAS + tRP). A LISA
 * row-buffer movement's latency comes from [L] Table 1 p.3 and is set by the
 * caller (durNs), not by this function. */
inline double pumPrimitiveLatencyNs(PumPrimKind kind, const PumTiming& t) {
    if (kind == PUM_PRIM_AAP_FPM) return 2.0 * pumTRASNs(t) + pumTRPNs(t);
    if (kind == PUM_PRIM_AP) return pumTRASNs(t) + pumTRPNs(t);
    if (kind == PUM_PRIM_LISA) return 0.0;
    return pumTRASNs(t) + t.aapOverheadNs + pumTRPNs(t);
}

struct PumPhase {
    PumPrimKind kind;
    uint64_t count;
    /* (1.14.19) the replay's units: the weighted activation-window tokens
     * (milli-tokens) and the primitive's duration in DRAM clocks.  Both are
     * filled by the model from the part record; a LISA phase's duration is its
     * [L] Table 1 p.3 latency. */
    uint32_t tokensMilli = 0;
    uint64_t durTicks = 0;
};

struct PumPlan {
    std::vector<PumPhase> phases;   /* one entry per run of equal primitives */
    uint64_t aaps = 0, aps = 0, activations = 0;
    double latencyNs = 0.0;
    uint64_t rows = 0, blocks = 0;  /* rows for bitwise, n-bit blocks for arithmetic */
};

/* Counts per operation. The width scaling and the published totals are
 * stated in the file header; the AAP/AP split for the operations whose paper
 * prints only a total is recorded here as the micro-program allocation. */
inline void pumPrimitiveCounts(uint32_t op, unsigned width, uint64_t& aapFpm,
                               uint64_t& aap, uint64_t& ap) {
    aapFpm = aap = ap = 0;
    const uint64_t n = width;
    switch (op) {
        case PUM_COPY: case PUM_INIT0: case PUM_INIT1:
            aapFpm = 1; break;
        case PUM_NOT: aap = 2; break;
        case PUM_AND: case PUM_OR: aap = 4; break;
        case PUM_NAND: case PUM_NOR: aap = 5; break;
        case PUM_XOR: case PUM_XNOR: aap = 5; ap = 2; break;
        case PUM_ADD: case PUM_SUB: aap = 6 * n + 1; ap = 2 * n; break;
        case PUM_MUL: aap = 10 * n * n - 5 * n - 1; ap = n * n; break;
        case PUM_CMP_EQ: aap = 3 * n + 3; ap = n; break;
        case PUM_CMP_GT: case PUM_CMP_GE: aap = n + 2; ap = 2 * n; break;
        case PUM_RELU: aap = n + ((n - 1) % 2); ap = 2 * n; break;
        default: break;
    }
}

/* An operation's plan: rows for the row-wide bitwise/copy operations, n-bit
 * blocks for the arithmetic ones. For arithmetic, one block holds
 * 8*rowBytes elements (one bit of each element per row, [S] Sec. 3.3 p.5). */
inline PumPlan pumBuildPlan(uint32_t op, unsigned width, uint64_t bytes,
                            uint32_t rowBytes, const PumTiming& timing) {
    PumPlan p;
    if (!rowBytes) rowBytes = 1024;
    uint64_t units = 0;   /* rows for bitwise, blocks for arithmetic */
    if (pumOpIsArithmetic(op)) {
        const uint64_t elements = (bytes * 8ull) / (width ? width : 1);
        const uint64_t perBlock = 8ull * rowBytes;
        units = std::max<uint64_t>(1, (elements + perBlock - 1) / perBlock);
        p.blocks = units;
    } else {
        units = std::max<uint64_t>(1, (bytes + rowBytes - 1) / rowBytes);
        p.rows = units;
    }
    uint64_t aapFpm = 0, aap = 0, ap = 0;
    pumPrimitiveCounts(op, width, aapFpm, aap, ap);
    auto add = [&](PumPrimKind k, uint64_t n) {
        if (!n) return;
        p.phases.push_back(PumPhase{k, n});
        if (k == PUM_PRIM_AAP_FPM) { p.aaps += n; p.activations += 2 * n; }
        else if (k == PUM_PRIM_AAP) { p.aaps += n; p.activations += 2 * n; }
        else { p.aps += n; p.activations += 3 * n; }
    };
    for (uint64_t u = 0; u < units; u++) {
        add(PUM_PRIM_AAP_FPM, aapFpm);
        add(PUM_PRIM_AAP, aap);
        add(PUM_PRIM_AP, ap);
    }
    /* p.aaps counts the FPM primitive too; its latency is the FPM one, not
     * the Ambit one. */
    p.latencyNs = (double)aapFpm * pumPrimitiveLatencyNs(PUM_PRIM_AAP_FPM, timing) +
                  (double)(p.aaps - aapFpm) * pumPrimitiveLatencyNs(PUM_PRIM_AAP, timing) +
                  (double)p.aps * pumPrimitiveLatencyNs(PUM_PRIM_AP, timing);
    return p;
}

/* tFAW accounting (1.14.19): each primitive charges 1 + k*(W-1) tokens against
 * the part record's four-activation window, where W is the number of wordlines
 * the primitive raises. W is 2 for an AAP (two ACTIVATEs) and 3 for an AP/TRA;
 * a commodity FPM copy raises two wordlines as well, in two full activations.
 * With k = 0.22 (Ambit's extra activation energy per additional wordline,
 * [A] Sec. 7 p.27) an AAP charges 1.22 and a TRA 1.44 tokens. The window holds
 * at most 4 tokens of fractional size: a sliding sum over the tokens issued in
 * the last nFAW clocks, not a count of commands. */
inline int pumPrimitiveWordlines(PumPrimKind k) {
    return (k == PUM_PRIM_AP) ? 3 : 2;
}
inline double pumPrimitiveTokens(PumPrimKind k, int mode, double tfawK) {
    const double W = (double)pumPrimitiveWordlines(k);
    switch (mode) {
        case 1: return 1.0;          /* per_primitive */
        case 2: return W;            /* per_wordline */
        case 3: return 0.0;          /* exempt */
        default: return 1.0 + tfawK * (W - 1.0);   /* weighted */
    }
}

}  // namespace pimid

#endif  // PIMID_PUM_COMMANDS_H

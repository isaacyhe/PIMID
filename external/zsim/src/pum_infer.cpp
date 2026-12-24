/* (1.14.21) PuM inference: the glue between the ALU core and the detector (pum_infer_core.h).
 *
 * Where it hooks, and why.  The observing point is the ALU core's call table
 * (ALUCore::GetFuncPtrs): the block, load and store calls the plugin makes for
 * the PE, in program order, with the block's address, its instruction-class
 * counts and every access address.  The alternatives see less: the PE memory
 * interface sees only the accesses that leave the PE's own unit, at line
 * granularity; the decoder's micro-op classes are per block and cannot tell an
 * AND from an ADD, and each ISA has its own decoder.  The detector asks the data
 * what a loop did instead (pum_infer_core.h), so the code does not depend on the
 * ISA (it has been measured on x86-64 only).  With pim.pe.pum.infer off the table is the unmodified one:
 * the hot path does not change at all.
 *
 * The detector only observes.  It never calls a function that claims a page for
 * the PE (it queries the placement only of addresses the PE has already accessed,
 * after the access), reads guest memory with process_vm_readv (a bad address
 * is an error, never a fault), and holds all of its state in objects allocated
 * here, so no simulator object, counter or clock changes. */
#include "alu_core.h"
#include "pe_memory_interface.h"
#include "pum_model.h"
#include "pum_infer.h"
#include "pum_infer_core.h"
#include "zsim.h"
#include "constants.h"
#include "log.h"

#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace pimid {

int g_pumInferMode = 0;

namespace {

using infer::Candidate;

struct Served {
    uint32_t op = 0;
    unsigned width = 0;
    uint64_t bytes = 0, n = 0;
    uint32_t flags = 0;
    uint64_t dst = 0, a = 0, b = 0;
    bool local = false, sameBank = false, selfOk = true, checked = false;
};

struct PeState {
    std::atomic<bool> busy{false};
    bool roi = false;
    bool hasSpm = false;   /* the PE has a scratchpad: its accesses need not reach the array, so no placement is queried */
    PEMemoryInterface* mi = nullptr;
    infer::PeDetector det;
    std::vector<Served> served;
};

struct PeLock {
    PeState& s;
    explicit PeLock(PeState& x) : s(x) { while (s.busy.exchange(true, std::memory_order_acquire)) {} }
    ~PeLock() { s.busy.store(false, std::memory_order_release); }
};

PeState* g_pe[MAX_THREADS];
std::mutex g_peMu;
InstrFuncPtrs g_inner;
std::atomic<bool> g_innerSet{false};

/* guest memory is host memory in user mode (guest_base 0, the plugin's convention) */
bool readGuest(uint64_t addr, void* buf, size_t n) {
    size_t done = 0;
    while (done < n) {
        struct iovec l, r;
        l.iov_base = (char*)buf + done;
        l.iov_len = n - done;
        r.iov_base = (void*)(uintptr_t)(addr + done);
        r.iov_len = n - done;
        const ssize_t k = process_vm_readv(getpid(), &l, 1, &r, 1, 0);
        if (k <= 0) return false;
        done += (size_t)k;
    }
    return true;
}

PeState* getPe(uint32_t id) {
    if (id >= MAX_THREADS) return nullptr;
    PeState* s = g_pe[id];
    if (s) return s;
    std::lock_guard<std::mutex> g(g_peMu);
    if (!g_pe[id]) {
        PeState* n = new PeState();
        infer::Params p;
        const PumTech& t = pumEngine().tech();
        p.minBytes = t.rowStrideBytes ? t.rowStrideBytes : 1024;
        n->det.configure(id, p, readGuest);
        g_pe[id] = n;
    }
    return g_pe[id];
}

inline PeState* peOf(THREADID tid) {
    Core* c = cores[tid];
    if (!c) return nullptr;
    const uint32_t id = c->getSrcId();
    return id < MAX_THREADS ? g_pe[id] : nullptr;
}

/* the PuM fallback loop of a command-model cell is not on the core's books; the plugin does not deliver it, and
 * neither is it observed here */
inline bool untimedWindow() { return zinfo->hierarchy.pumCommand && pumEngine().emuActive(); }

void wLoad(THREADID tid, ADDRINT addr) {
    PeState* s = peOf(tid);
    if (s && s->roi && !untimedWindow()) { PeLock l(*s); s->det.access(false, (uint64_t)addr); }
    g_inner.loadPtr(tid, addr);
}
void wStore(THREADID tid, ADDRINT addr) {
    PeState* s = peOf(tid);
    if (s && s->roi && !untimedWindow()) { PeLock l(*s); s->det.access(true, (uint64_t)addr); }
    g_inner.storePtr(tid, addr);
}
void wPredLoad(THREADID tid, ADDRINT addr, BOOL pred) {
    if (pred) {
        PeState* s = peOf(tid);
        if (s && s->roi && !untimedWindow()) { PeLock l(*s); s->det.access(false, (uint64_t)addr); }
    }
    g_inner.predLoadPtr(tid, addr, pred);
}
void wPredStore(THREADID tid, ADDRINT addr, BOOL pred) {
    if (pred) {
        PeState* s = peOf(tid);
        if (s && s->roi && !untimedWindow()) { PeLock l(*s); s->det.access(true, (uint64_t)addr); }
    }
    g_inner.predStorePtr(tid, addr, pred);
}
void wFlush(THREADID tid, ADDRINT addr, uint8_t kind) {
    if (g_inner.flushPtr) g_inner.flushPtr(tid, addr, kind);
}
void wBbl(THREADID tid, ADDRINT addr, BblInfo* b) {
    PeState* s = peOf(tid);
    if (s && s->roi && !g_ffPreRoi && b && !b->synth && !untimedWindow()) {
        PeLock l(*s);
        s->det.block((uint64_t)addr, b->instrs, b->nInt, b->nMul, b->nFp, b->nBr, b->nLoad, b->nStore);
    }
    g_inner.bblPtr(tid, addr, b);
}

/* ---- the run's mapping: the same rule ALUCore::pumOp applies to a real call ---- */

struct OperandPlace {
    uint32_t unit = 0, slot = 0, sub = 0, unitEnd = 0, slotEnd = 0, subEnd = 0;
    uint64_t row = 0, rowEnd = 0;
    bool aligned = false;
};

struct Verdict {
    bool valid = false;   /* the cell has a PuM part record and a memory interface */
    uint64_t stride = 1024;
    OperandPlace d, a, b;
    bool hasA = false, hasB = false;
    bool local = false, sameBank = false, aligned = false;
    const char* copyPath = "none";
};

/* q: the addresses whose placement is queried, d0 d1 a0 a1 b0 b1; null = each operand's first and last byte (an API call's
 * operands, which the call itself has just looked up).  A candidate's are the PE's own first and last accesses: a page the
 * PE has not accessed would be claimed for it by the lookup, and the detector must not change that state. */
Verdict judgeOperands(PEMemoryInterface* mi, uint64_t dlo, uint64_t dhi, bool hasA, uint64_t alo, uint64_t ahi,
                      bool hasB, uint64_t blo, uint64_t bhi, bool bScalar, bool inplace, bool forceCopy,
                      const uint64_t* q = nullptr, bool mapOk = true) {
    Verdict v;
    const PumTech& pt = pumEngine().tech();
    v.stride = pt.rowStrideBytes ? pt.rowStrideBytes : 1024;
    v.hasA = hasA; v.hasB = hasB;
    auto al = [&](uint64_t lo, uint64_t hi, bool addrOnly) {
        return (lo % v.stride) == 0 && (addrOnly || ((hi - lo) % v.stride) == 0);
    };
    v.d.aligned = al(dlo, dhi, false);
    if (hasA) v.a.aligned = al(alo, ahi, false);
    if (hasB) v.b.aligned = al(blo, bhi, bScalar);
    v.aligned = v.d.aligned && (!hasA || v.a.aligned) && (!hasB || v.b.aligned);
    if (!mi || !pt.valid || !mapOk) return v;
    v.valid = true;

    const uint32_t subCnt = std::max<uint32_t>(1, pt.subarraysPerBank);
    const uint32_t rowsPerBank = pt.rowsPerBank ? pt.rowsPerBank : zinfo->hierarchy.dramRowsPerBank;
    const uint32_t rps = std::max<uint32_t>(1, rowsPerBank / subCnt);
    static const bool unitLocalRows = []() {
        const char* e = std::getenv("PIMID_PAGE_ROWS");
        return !e || !e[0] || std::strcmp(e, "address") != 0;
    }();
    const uint32_t pl = zinfo->hierarchy.placementLevel;
    auto sameBankOf = [pl, subCnt](uint32_t u1, uint32_t sl1, uint32_t u2, uint32_t sl2) -> bool {
        if (pl == 0) return (u1 / subCnt) == (u2 / subCnt);
        if (pl == 1) return u1 == u2;
        return u1 == u2 && sl1 == sl2;
    };
    auto subOfPos = [pl, subCnt, rps](uint32_t u, uint64_t row) -> uint32_t {
        if (pl == 0 && unitLocalRows) return u % subCnt;
        return (uint32_t)std::min<uint64_t>(row / rps, subCnt - 1);
    };
    auto place = [&](uint64_t first, uint64_t last, OperandPlace& o) {
        mi->pumTrafficPosition(first, o.unit, o.slot, o.row);
        o.sub = subOfPos(o.unit, o.row);
        mi->pumTrafficPosition(last, o.unitEnd, o.slotEnd, o.rowEnd);
        o.subEnd = subOfPos(o.unitEnd, o.rowEnd);
    };
    place(q ? q[0] : dlo, q ? q[1] : dhi - 1, v.d);
    if (hasA) place(q ? q[2] : alo, q ? q[3] : ahi - 1, v.a);
    if (hasB) place(q ? q[4] : blo, q ? q[5] : (bScalar ? blo : bhi - 1), v.b);

    const bool dstSameBank = sameBankOf(v.d.unit, v.d.slot, v.d.unitEnd, v.d.slotEnd);
    const bool dstSingleSub = dstSameBank && (pl == 0 ? (v.d.unitEnd == v.d.unit) : true) && (v.d.sub == v.d.subEnd);
    bool aSameBank = true, aSameSub = true, bSameBank = true, bSameSub = true;
    if (hasA) {
        aSameBank = sameBankOf(v.d.unit, v.d.slot, v.a.unit, v.a.slot) &&
                    sameBankOf(v.d.unit, v.d.slot, v.a.unitEnd, v.a.slotEnd);
        const bool single = sameBankOf(v.a.unit, v.a.slot, v.a.unitEnd, v.a.slotEnd) &&
                            (pl == 0 ? (v.a.unitEnd == v.a.unit) : true) && (v.a.sub == v.a.subEnd);
        aSameSub = aSameBank && single && (v.a.sub == v.d.sub);
    }
    if (hasB) {
        bSameBank = sameBankOf(v.d.unit, v.d.slot, v.b.unit, v.b.slot) &&
                    sameBankOf(v.d.unit, v.d.slot, v.b.unitEnd, v.b.slotEnd);
        const bool single = sameBankOf(v.b.unit, v.b.slot, v.b.unitEnd, v.b.slotEnd) &&
                            (pl == 0 ? (v.b.unitEnd == v.b.unit) : true) && (v.b.sub == v.b.subEnd);
        bSameSub = bSameBank && single && (v.b.sub == v.d.sub);
    }
    v.sameBank = dstSameBank && aSameBank && bSameBank;
    v.local = dstSingleSub && aSameSub && bSameSub;
    const bool needCopy = !v.aligned || !v.local || inplace || forceCopy;
    if (!needCopy) v.copyPath = "none";
    else if (pt.lisa && v.sameBank) v.copyPath = "lisa";
    else if (v.local && !forceCopy) v.copyPath = "fpm";
    else v.copyPath = "controller";
    return v;
}

/* ---- the estimate: the model's own primitive counts and latencies, no new number ---- */

struct Est {
    uint64_t fpm = 0, aap = 0, ap = 0, acts = 0, units = 0;
    double tokens = 0.0, ns = 0.0;
    bool timed = false;
};

void addEstimate(Est& e, uint32_t op, unsigned width, uint64_t bytes) {
    const PumTech& pt = pumEngine().tech();
    const PumTiming t{pt.tckNs, pt.nRAS, pt.nRP, pt.aapOverheadNs};
    const PumPlan plan = pumBuildPlan(op, width, bytes, pt.rowBytes ? pt.rowBytes : 1024, t);
    for (const auto& ph : plan.phases) {
        if (ph.kind == PUM_PRIM_AAP_FPM) e.fpm += ph.count;
        else if (ph.kind == PUM_PRIM_AAP) e.aap += ph.count;
        else if (ph.kind == PUM_PRIM_AP) e.ap += ph.count;
        e.tokens += (double)ph.count * pumPrimitiveTokens(ph.kind, pt.tfawMode, pt.tfawK);
    }
    e.acts += plan.activations;
    e.units += plan.rows + plan.blocks;
    if (pt.valid) { e.ns += plan.latencyNs; e.timed = true; }
}

std::string upper(const char* s) {
    std::string r(s);
    for (auto& ch : r) ch = (char)toupper((unsigned char)ch);
    return r;
}

std::string opConst(uint32_t op) { return "PIMID_PUM_" + upper(pumOpName(op)); }

/* the explicit API call the region corresponds to */
std::string apiText(const Candidate& c) {
    char b[400];
    const unsigned long by = (unsigned long)c.bytes;
    if (!strcmp(c.cls, "init")) {
        if (c.op) {
            snprintf(b, sizeof b, "pimid_pum_op(%s, dst, NULL, NULL, %lu, 8)", opConst(c.op).c_str(), by);
        } else {
            snprintf(b, sizeof b, "none for a fill of 0x%lx (the shipped fills are INIT0 and INIT1): "
                     "pimid_pum_op(PIMID_PUM_COPY, dst, pattern, NULL, %lu, 8) from rows holding the pattern would serve",
                     (unsigned long)c.imm, by);
        }
        return b;
    }
    if (c.op2) {
        snprintf(b, sizeof b, "pimid_pum_op_ex(%s, t, src_b, &k, %lu, %u, PIMID_PUM_F_VERTICAL | PIMID_PUM_F_BROADCAST) "
                 "with k = %lu, then pimid_pum_op(%s, dst, src_a, t, %lu, %u)",
                 opConst(c.op).c_str(), by, c.width, (unsigned long)c.imm, opConst(c.op2).c_str(), by, c.width);
        return b;
    }
    if (c.bScalar) {
        snprintf(b, sizeof b, "pimid_pum_op_ex(%s, dst, src_a, &k, %lu, %u, PIMID_PUM_F_VERTICAL | PIMID_PUM_F_BROADCAST) with k = %lu",
                 opConst(c.op).c_str(), by, c.width, (unsigned long)c.imm);
        return b;
    }
    if (c.op == PUM_COPY) {
        snprintf(b, sizeof b, "pimid_pum_op(PIMID_PUM_COPY, dst, src_a, NULL, %lu, 8)", by);
    } else if (!c.b.valid) {
        snprintf(b, sizeof b, "pimid_pum_op(%s, dst, src_a, NULL, %lu, %u)", opConst(c.op).c_str(), by, c.width);
    } else {
        snprintf(b, sizeof b, "pimid_pum_op(%s, dst, src_a, src_b, %lu, %u)", opConst(c.op).c_str(), by, c.width);
    }
    return b;
}

const char* clsOf(const Candidate& c) { return c.cls; }

std::string opNames(const Candidate& c) {
    if (c.op2) return std::string(pumOpName(c.op)) + "+" + pumOpName(c.op2);
    if (!c.op) return "fill";
    return pumOpName(c.op);
}

void printOperand(const char* nm, const infer::Operand& o, const OperandPlace& pl, bool aligned, bool placed, bool scalar) {
    if (!o.valid) return;
    char where[160] = "";
    if (placed) snprintf(where, sizeof where, ", unit %u subarray %u row %" PRIu64, pl.unit, pl.sub, pl.row);
    info("[pum-infer]   %-5s [0x%" PRIx64 ", 0x%" PRIx64 ") %" PRIu64 " B, row-aligned %s%s%s", nm, o.lo, o.hi,
         o.bytes(), aligned ? "yes" : "no", where, scalar ? " (read as a scalar)" : "");
}

void printCandidate(uint32_t pe, int idx, PeState& s, const Candidate& c) {
    const uint64_t q[6] = {c.dst.q0, c.dst.q1, c.a.q0, c.a.q1, c.b.q0, c.b.q1};
    const Verdict v = judgeOperands(s.mi, c.dst.lo, c.dst.hi, c.a.valid, c.a.lo, c.a.hi, c.b.valid, c.b.lo, c.b.hi, false,
                                    false, false, q, !s.hasSpm);
    info("[pum-infer] pe %u candidate %d: %s %s width %u%s, %" PRIu64 " elements, %" PRIu64 " B, block 0x%" PRIx64, pe, idx,
         clsOf(c), opNames(c).c_str(), c.width,
         c.widthAny ? " (any)" : (c.widthAmbiguous ? " (a vector access: the widths 8 to 64 all fit)" : ""), c.elems,
         c.bytes, c.blk);
    printOperand("dst", c.dst, v.d, v.d.aligned, v.valid, false);
    printOperand("src_a", c.a, v.a, v.a.aligned, v.valid, false);
    printOperand("src_b", c.b, v.b, v.b.aligned, v.valid, false);
    if (v.valid) {
        char subs[160];
        int n = snprintf(subs, sizeof subs, "dst %u", v.d.sub);
        if (c.a.valid && n < (int)sizeof subs) n += snprintf(subs + n, sizeof subs - n, ", src_a %u", v.a.sub);
        if (c.b.valid && n < (int)sizeof subs) n += snprintf(subs + n, sizeof subs - n, ", src_b %u", v.b.sub);
        info("[pum-infer]   mapping: all operands in one subarray: %s (subarrays %s); in one bank: %s; a call would take "
             "the copy path: %s",
             v.local ? "yes" : "no", subs, v.sameBank ? "yes" : "no", v.copyPath);
    } else if (s.hasSpm) {
        info("[pum-infer]   mapping: not available (the PE has a scratchpad: its accesses need not reach the array, and no placement is queried)");
    } else {
        info("[pum-infer]   mapping: not available (this cell has no PuM part record: it is not a PuM design point)");
    }
    info("[pum-infer]   API: %s", apiText(c).c_str());
    if (!strcmp(c.cls, "arith")) {
        const int srcs = (c.b.valid ? 1 : 0) + (c.a.valid ? 1 : 0);
        info("[pum-infer]   layout: integer operations run on bit-sliced (vertical) data: %d transpositions of %" PRIu64
             " B (%d in, 1 out), as read and write traffic through the controller", srcs + 1, c.bytes, srcs);
    }
    if (c.op || c.op2) {
        Est e;
        const unsigned w = c.widthAny ? 8 : c.width;
        addEstimate(e, c.op, w, c.bytes);
        if (c.op2) addEstimate(e, c.op2, w, c.bytes);
        if (e.timed) {
            info("[pum-infer]   commands (the operation itself, without a staging copy or a transposition): %" PRIu64
                 " row/block operation(s): RowClone x %" PRIu64 ", AAP x %" PRIu64
                 ", AP x %" PRIu64 ", %" PRIu64 " activations, %.2f tFAW tokens, %.1f ns uncontended on one bank",
                 e.units, e.fpm, e.aap, e.ap, e.acts, e.tokens, e.ns);
        } else {
            info("[pum-infer]   commands (the operation itself, without a staging copy or a transposition): %" PRIu64
                 " row/block operation(s): RowClone x %" PRIu64 ", AAP x %" PRIu64
                 ", AP x %" PRIu64 ", %" PRIu64 " activations (no part record: no time)", e.units, e.fpm, e.aap, e.ap,
                 e.acts);
        }
    }
    if (!c.also.empty())
        info("[pum-infer]   note: the data also fits: %s (the values the loop saw cannot tell them apart)", c.also.c_str());
    if (!c.alt.empty())
        info("[pum-infer]   note: the same values also read as: %s (the loop's constants are not told apart by this data)", c.alt.c_str());
    info("[pum-infer]   loop: %" PRIu64 " instructions per element (%" PRIu64 " int, %" PRIu64 " mul, %" PRIu64 " fp, %"
         PRIu64 " branch, %" PRIu64 " load, %" PRIu64 " store)",
         c.mix.instrs, c.mix.nInt, c.mix.nMul, c.mix.nFp, c.mix.nBr, c.mix.nLoad, c.mix.nStore);
}

}  // namespace

/* ---- the public hooks ---- */

void pumInferConfigure(int mode) {
    g_pumInferMode = mode ? 1 : 0;
    if (g_pumInferMode)
        info("[pum-infer] pim.pe.pum.infer: warn -- the alu_core PEs' accesses are watched in the ROI and the regions a PuM "
             "unit could have served are reported at its end; nothing in the run changes [(1.14.21)]");
}

void pumInferWrap(InstrFuncPtrs& f, uint32_t srcId, PEMemoryInterface* mi) {
    if (zinfo->guestMem.on) {   /* a guest kernel (os: linux): the guest's addresses are not this process's, nothing is read */
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            info("[pum-infer] os: linux is not observed: the guest's addresses are not readable here; the key has no effect [(1.14.21)]");
        return;
    }
    PeState* s = getPe(srcId);
    if (!s) return;
    s->mi = mi;
    {
        uint64_t cap = 0, mode = 0;
        Core* c = zinfo->cores ? zinfo->cores[srcId] : nullptr;
        if (c) c->spmQuery(&cap, &mode);
        s->hasSpm = cap != 0;
    }
    if (!g_innerSet.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> g(g_peMu);
        if (!g_innerSet.load()) { g_inner = f; g_innerSet.store(true, std::memory_order_release); }
    }
    f.loadPtr = wLoad;
    f.storePtr = wStore;
    f.bblPtr = wBbl;
    f.predLoadPtr = wPredLoad;
    f.predStorePtr = wPredStore;
    f.flushPtr = wFlush;
}

void pumInferRoiBegin(uint32_t srcId) {
    PeState* s = getPe(srcId);
    if (!s) return;
    PeLock l(*s);
    s->det.reset();
    s->served.clear();
    s->roi = true;
}

void pumInferServed(uint32_t srcId, PEMemoryInterface* mi, const PimidPumParams& p, bool localOperands, bool sameBank) {
    PeState* s = getPe(srcId);
    if (!s) return;
    PeLock l(*s);
    if (!s->roi) return;
    if (mi) s->mi = mi;
    Served r;
    r.op = p.op; r.width = p.width; r.bytes = p.bytes; r.flags = p.flags;
    r.dst = p.dst; r.a = p.src_a; r.b = p.src_b;
    r.local = localOperands; r.sameBank = sameBank;
    if (p.op != PUM_TRANSPOSE) {
        const bool scalarB = (p.flags & PUM_F_BROADCAST) != 0;
        const uint64_t bBytes = scalarB ? std::max<uint64_t>(1, p.width / 8) : p.bytes;
        const Verdict v = judgeOperands(s->mi, p.dst, p.dst + p.bytes, p.src_a != 0, p.src_a, p.src_a + p.bytes,
                                        p.src_b != 0, p.src_b, p.src_b + bBytes, scalarB, p.dst == p.src_a, false);
        r.checked = v.valid;
        r.selfOk = !v.valid || (v.local == localOperands && v.sameBank == sameBank);
    }
    for (auto& x : s->served)
        if (x.op == r.op && x.width == r.width && x.bytes == r.bytes && x.flags == r.flags && x.local == r.local &&
            x.sameBank == r.sameBank && x.dst == r.dst && x.a == r.a && x.b == r.b) { x.n++; return; }
    r.n = 1;
    if (s->served.size() < 256) s->served.push_back(r);
}

void pumInferReportRoi() {
    if (!g_pumInferMode) return;
    static std::atomic<bool> once{false};
    if (once.exchange(true)) return;
    uint32_t nRejShown = 0;
    uint64_t nCand = 0, nServed = 0, nPe = 0, nAcc = 0, nBlk = 0, nLoops = 0, nSelf = 0, nSelfBad = 0;
    std::map<std::string, uint64_t> rejects;
    info("[pum-infer] ROI report (observation only; the run's timing, counters and power are as without the key)");
    for (uint32_t id = 0; id < MAX_THREADS; id++) {
        PeState* s = g_pe[id];
        if (!s) continue;
        PeLock l(*s);
        if (!s->roi) continue;
        s->det.flush();
        s->roi = false;
        nAcc += s->det.accesses();
        nBlk += s->det.blocks();
        nLoops += s->det.clusters();
        for (const auto& r : s->det.rejects()) rejects[r.why] += r.n;
        for (const auto& d : s->det.rejectDetail()) {
            if (nRejShown >= 12) break;
            nRejShown++;
            info("[pum-infer] pe %u: a loop at block 0x%" PRIx64 " (%" PRIu64 " B) was not reported: %s [%s]", id, d.blk, d.bytes,
                 d.why.c_str(), d.streams.c_str());
        }
        std::vector<Candidate> cand = s->det.found();
        std::sort(cand.begin(), cand.end(), [](const Candidate& x, const Candidate& y) { return x.ord < y.ord; });
        if (cand.empty() && s->served.empty()) continue;
        nPe++;
        info("[pum-infer] pe %u: %zu candidate region(s), %zu distinct API operation(s) already served", id, cand.size(), s->served.size());
        int k = 0;
        for (const auto& c : cand) { printCandidate(id, ++k, *s, c); nCand++; }
        for (const auto& r : s->served) {
            nServed += r.n;
            info("[pum-infer] pe %u served by the API: %s width %u, %" PRIu64 " B, %" PRIu64 " call(s), dst 0x%" PRIx64
                 " src_a 0x%" PRIx64 " src_b 0x%" PRIx64 ", operands co-located %s, same bank %s%s",
                 id, pumOpName(r.op), r.width, r.bytes, r.n, r.dst, r.a, r.b, r.local ? "yes" : "no", r.sameBank ? "yes" : "no",
                 !r.checked ? "" : (r.selfOk ? " [the detector's mapping verdict agrees with the call's]"
                                              : " [the detector's mapping verdict DISAGREES with the call's]"));
            if (r.checked) { nSelf++; if (!r.selfOk) nSelfBad++; }
        }
    }
    for (const auto& kv : rejects)
        info("[pum-infer] loops judged and not reported: %" PRIu64 " x %s", kv.second, kv.first.c_str());
    info("[pum-infer] summary: %" PRIu64 " candidate region(s) on %" PRIu64 " PE(s), %" PRIu64 " API operation(s) served; watched %" PRIu64
         " blocks, %" PRIu64 " accesses, %" PRIu64 " stream groups judged; mapping self-check against the API calls: %" PRIu64 " of %"
         PRIu64 " agree",
         nCand, nPe, nServed, nBlk, nAcc, nLoops, nSelf - nSelfBad, nSelf);
}

}  // namespace pimid

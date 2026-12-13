/* (1.14.19) See pum_model.h. */
#include "pum_model.h"
#include "pum_infer.h"   // (1.14.21)

#include <cerrno>
#include <cmath>
#include <cstdio>

#include "log.h"
#include "dram_epoch_replay.h"
#include "zsim.h"

namespace pimid {

PumEngine& pumEngine() {
    static PumEngine e;
    return e;
}

/* (1.14.19) one untimed window per thread: a thread's PUM_EMU_BEGIN/END pair
 * covers only its own fallback loop. */
static thread_local int t_pumEmu = 0;
void PumEngine::emuBegin() { ++t_pumEmu; }
void PumEngine::emuEnd() { if (t_pumEmu > 0) --t_pumEmu; }
bool PumEngine::emuActive() const { return t_pumEmu > 0; }

/* The energy of one additional wordline: Ambit's activation energy rises by
 * 22 % for each additional wordline raised [A] Sec. 7 p.27, Table 4 p.27. */
static const double kPumEnergyWordline = 0.22;

double PumEngine::tfawReady(uint32_t channel, double tokens, double now) {
    if (tech_.tfawMode == PUM_TFAW_EXEMPT || tokens <= 0.0 ||
        tech_.nFAW <= 0 || tech_.tckNs <= 0.0)
        return now;
    const double windowNs = (double)tech_.nFAW * tech_.tckNs;
    auto& q = window_[channel];
    /* Drop tokens that have left the rolling window. */
    size_t drop = 0;
    while (drop < q.size() && q[drop].at + windowNs <= now) drop++;
    if (drop) q.erase(q.begin(), q.begin() + drop);
    double sum = 0.0;
    for (const auto& e : q) sum += e.tokens;
    double ready = now;
    /* Fractional tokens sit against the window's capacity of four activation
     * slots: while the tokens in the window plus this primitive exceed four,
     * wait for the oldest token to expire. */
    while (sum + tokens > 4.0 && !q.empty()) {
        ready = std::max(ready, q.front().at + windowNs + 1e-9);
        drop = 0;
        while (drop < q.size() && q[drop].at + windowNs <= ready) drop++;
        if (drop) q.erase(q.begin(), q.begin() + drop);
        sum = 0.0;
        for (const auto& e : q) sum += e.tokens;
    }
    q.push_back(TfawEnt{ready, tokens});
    return ready;
}

/* Charge one copy of req.bytes through the selected path.  The LISA path is
 * the row-buffer movement of [L] Table 1 p.3: an 8 KB copy costs 148.5 ns for
 * one hop and grows linearly; a page-sized copy is scaled from that row.
 * The controller path reads and writes the lines through the replayed
 * controller; here it is priced as one activation per row read and written,
 * with the part's array read and write energies per 64-byte line. */
double PumEngine::copyPath(const PumRequest& req, bool& lisa, uint64_t& bytes,
                           double& ns, double& nj) {
    const uint64_t stride = tech_.rowStrideBytes ? tech_.rowStrideBytes : 1024;
    const uint64_t rows = std::max<uint64_t>(1, (req.bytes + stride - 1) / stride);
    bytes = req.bytes;
    const double actpre = tech_.actPrechargeNJ;
    lisa = tech_.lisa && req.sameBank;
    if (lisa) {
        /* [L] Table 1 p.3: 8 KB in 148.5 ns for one hop, 196.5 ns for seven,
         * 260.5 ns for fifteen.  A page of this part is scaled from the 8 KB
         * row the table measured; one hop is the common case. */
        const double perRow = ((double)stride / 8192.0) * 148.5;
        ns = perRow * (double)rows;
        nj = (double)rows * 2.0 * actpre;
        if (rows) return ns;
    }
    if (req.localOperands && !(req.flags & PUM_F_FORCE_COPY)) {
        /* RowClone FPM: two full activations and a precharge per row. */
        ns = (double)rows * (2.0 * pumTRASNs(PumTiming{tech_.tckNs, tech_.nRAS, tech_.nRP, tech_.aapOverheadNs})
                             + pumTRPNs(PumTiming{tech_.tckNs, tech_.nRAS, tech_.nRP, tech_.aapOverheadNs}));
        nj = (double)rows * 2.0 * actpre;   /* upper bound: two activations */
    } else {
        /* Controller copy: a row read plus a row write, through the array. */
        PumTiming t{tech_.tckNs, tech_.nRAS, tech_.nRP, tech_.aapOverheadNs};
        ns = (double)rows * 2.0 * (pumTRASNs(t) + pumTRPNs(t));
        nj = ((double)req.bytes / 64.0) * (tech_.arrayReadNJ + tech_.arrayWriteNJ);
    }
    return ns;
}

PumResult PumEngine::submit(const PumRequest& req, uint64_t nowCycles, double freqMHz,
                            DramEpochReplay* replay) {
    PumResult r;
    if (!configured_ || !tech_.valid) { r.status = -ENOTSUP; return r; }
    if (req.op < PUM_COPY || req.op > PUM_TRANSPOSE) { r.status = -EINVAL; return r; }
    if (!pumWidthValid(req.width) && req.op != PUM_TRANSPOSE) { r.status = -EINVAL; return r; }
    if (!req.bytes) { r.status = -EINVAL; return r; }
    std::lock_guard<std::mutex> g(mu_);
    const double nsPerCycle = (freqMHz > 0.0) ? 1000.0 / freqMHz : 1.0;
    const double nowNs = (double)nowCycles * nsPerCycle;

    auto account = [&](PumResult& rr) {
        stats_.ops++;
        stats_.aaps += rr.aaps; stats_.aps += rr.aps; stats_.acts += rr.activations;
        stats_.tokens += rr.tfawTokens; stats_.tfawWaits += rr.tfawWaits;
        stats_.tfawWaitNs += rr.tfawWaitNs;
        stats_.bankWaits += rr.bankWaits; stats_.bankWaitNs += rr.bankWaitNs;
        stats_.trrdWaits += rr.trrdWaits; stats_.refreshWaits += rr.refreshWaits; stats_.preWaits += rr.preWaits;
        stats_.energyNJ += rr.energy_nj;
        stats_.copyBytes += rr.copyBytes; stats_.copyNs += rr.copyNs;
        stats_.bytesMoved += rr.copyBytes;
        OpStat& s = stats_.byOp[req.op];
        s.calls++; s.aaps += rr.aaps; s.aps += rr.aps; s.acts += rr.activations;
        s.tokens += rr.tfawTokens; s.tfawWaits += rr.tfawWaits; s.bankWaits += rr.bankWaits;
        s.trrdWaits += rr.trrdWaits; s.refreshWaits += rr.refreshWaits; s.preWaits += rr.preWaits;
        s.ns += rr.ns; s.energy_nj += rr.energy_nj; s.bankWaitNs += rr.bankWaitNs;
        s.copyBytes += (double)rr.copyBytes; s.copyNs += rr.copyNs;
    };

    const PumTiming timing{tech_.tckNs, tech_.nRAS, tech_.nRP, tech_.aapOverheadNs};
    const bool exempt = (tech_.tfawMode == PUM_TFAW_EXEMPT);
    const uint64_t stride = tech_.rowStrideBytes ? tech_.rowStrideBytes : 1024;
    const uint64_t rows = std::max<uint64_t>(1, (req.bytes + stride - 1) / stride);

    /* (1.14.19) LISA's row-buffer movement: [L] Table 1 p.3 gives 148.5 ns for
     * an 8 KB copy over one hop and linear growth with the page size; the
     * model uses one hop. */
    auto lisaRowNs = [&]() { return ((double)stride / 8192.0) * 148.5; };
    auto addLisa = [&](PumPlan& p, uint64_t n) {
        if (!n) return;
        p.phases.push_back(PumPhase{PUM_PRIM_LISA, n, 0, 0});
        p.activations += 2 * n;
    };
    auto addFpm = [&](PumPlan& p, uint64_t n) {
        if (!n) return;
        p.phases.push_back(PumPhase{PUM_PRIM_AAP_FPM, n, 0, 0});
        p.aaps += n; p.activations += 2 * n;
    };

    /* the copy/transposition traffic: one ordinary read or write record per
     * 64-byte line at the caller's stamp, priced by the replay's own service
     * latency.  Without a replay (trace mode) the analytical charge stands. */
    uint64_t trafficCycles = 0;
    auto traffic = [&](uint64_t addr, uint64_t bytes, bool write) {
        if (!req.traffic || !bytes || !replay || !replay->available()) return;
        uint64_t off = 0;
        while (off < bytes) {
            const uint64_t n = std::min<uint64_t>(64, bytes - off);
            trafficCycles += req.traffic(addr + off, n, write);
            off += n;
        }
    };

    if (req.op == PUM_TRANSPOSE) {
        /* Transposition is the traffic of the transpose: read the horizontal
         * lines and write the vertical lines, two passes over the range
         * ([S] Sec. 5.1 pp.8-9).  It has no in-array primitive. */
        bool lisa = false; uint64_t cb = 0; double cns = 0.0, cnj = 0.0;
        PumRequest c = req;
        c.bytes = req.bytes * 2;
        c.localOperands = false;
        c.sameBank = false;
        copyPath(c, lisa, cb, cns, cnj);
        r.copyBytes = cb;
        r.copyNJ = cnj;
        traffic(req.srcA ? req.srcA : req.dst, req.bytes, false);
        traffic(req.dst, req.bytes, true);
        if (req.traffic && trafficCycles) {
            r.copyNs = (double)trafficCycles * nsPerCycle;
            r.trafficCycles = trafficCycles;
        } else {
            r.copyNs = cns;
            r.trafficCycles = (uint64_t)std::ceil(cns / nsPerCycle);
            trafficCycles = r.trafficCycles;
        }
        r.energy_nj = cnj;
        r.cycles = trafficCycles;
        r.ns = (double)r.cycles * nsPerCycle;
        info("[pum] copy path=transpose bytes=%lu ns=%.1f nJ=%.3f",
             (unsigned long)r.copyBytes, r.copyNs, r.copyNJ);
        account(r);
        return r;
    }

    const bool inplace = (req.dst && req.srcA && req.dst == req.srcA);
    const bool aligned = ((req.dst % stride) == 0) && ((req.bytes % stride) == 0) &&
                         (!req.srcA || (req.srcA % stride) == 0) &&
                         (!req.srcB || (req.srcB % stride) == 0);
    bool needCopy = !aligned || !req.localOperands || inplace ||
                    (req.flags & PUM_F_FORCE_COPY);

    enum CopyPath { CP_NONE, CP_FPM, CP_LISA, CP_CTRL };
    CopyPath path = CP_NONE;
    uint64_t copyBytes = 0;
    double copyNj = 0.0, copyNs = 0.0;

    if (needCopy) {
        bool lisa = false; uint64_t cb = 0; double cns = 0.0, cnj = 0.0;
        copyPath(req, lisa, cb, cns, cnj);
        copyBytes = cb; copyNj = cnj; copyNs = cns;
        path = lisa ? CP_LISA
                    : ((req.localOperands && !(req.flags & PUM_F_FORCE_COPY)) ? CP_FPM : CP_CTRL);
        info("[pum] copy path=%s bytes=%lu ns=%.1f nJ=%.3f%s",
             path == CP_LISA ? "lisa" : (path == CP_FPM ? "fpm" : "controller"),
             (unsigned long)cb, cns, cnj, inplace ? " (in-place)" : "");
        if (inplace) {
            /* dst == src is charged an extra copy through the same path; the
             * guest fallback computes the result in place, so the data and the
             * charged sequence agree. */
            copyBytes += cb; copyNj += cnj; copyNs += cns;
            info("[pum] copy path=%s bytes=%lu ns=%.1f nJ=%.3f (in-place extra copy)",
                 path == CP_LISA ? "lisa" : (path == CP_FPM ? "fpm" : "controller"),
                 (unsigned long)cb, cns, cnj);
        }
    }

    const bool copyOp = (req.op == PUM_COPY || req.op == PUM_INIT0 || req.op == PUM_INIT1);
    PumPlan plan = pumBuildPlan(req.op, req.width, req.bytes, tech_.rowBytes, timing);

    if (copyOp) {
        /* the operation itself is the copy: an in-array primitive, or ordinary
         * read and write traffic through the controller */
        if (path == CP_CTRL) {
            plan.phases.clear(); plan.aaps = plan.aps = plan.activations = 0;
            traffic(req.srcA ? req.srcA : req.dst, req.bytes, false);
            if (req.srcB) traffic(req.srcB, req.bytes, false);
            traffic(req.dst, req.bytes, true);
            if (inplace) { traffic(req.srcA, req.bytes, false); traffic(req.dst, req.bytes, true); }
        } else if (path == CP_LISA) {
            plan.phases.clear(); plan.aaps = plan.aps = plan.activations = 0;
            addLisa(plan, rows);
            if (inplace) addLisa(plan, rows);
        }
    } else if (needCopy) {
        /* operands staged into the destination's rows; the operation's own
         * primitives follow */
        const uint64_t n = (path == CP_CTRL) ? 0 : rows;
        if (path == CP_LISA) addLisa(plan, n);
        else if (path == CP_FPM) addFpm(plan, n);
        else {
            traffic(req.srcA ? req.srcA : req.dst, req.bytes, false);
            if (req.srcB) traffic(req.srcB, req.bytes, false);
            traffic(req.dst, req.bytes, true);
        }
        if (inplace) {
            if (path == CP_LISA) addLisa(plan, rows);
            else if (path == CP_FPM) addFpm(plan, rows);
            else {
                traffic(req.srcA, req.bytes, false);
                traffic(req.dst, req.bytes, true);
            }
        }
    }

    /* fill the replay's units and price the primitives */
    double primNs = 0.0;
    /* (1.14.19) a part record with no PuM clock falls back to the replay's
     * DRAM clock; a zero divisor would make every primitive's duration
     * unbounded. */
    double tck = (tech_.tckNs > 0.0) ? tech_.tckNs : (replay ? replay->pumTckNs() : 0.0);
    if (!(tck > 0.0)) tck = 0.416;
    for (auto& ph : plan.phases) {
        const double lat = (ph.kind == PUM_PRIM_LISA) ? lisaRowNs() : pumPrimitiveLatencyNs(ph.kind, timing);
        ph.durTicks = (uint64_t)std::max(1.0, std::ceil(lat / tck - 1e-9));
        const double tok = pumPrimitiveTokens(ph.kind, tech_.tfawMode, tech_.tfawK);
        ph.tokensMilli = exempt ? 0u : (uint32_t)std::llround(tok * 1000.0);
        primNs += (double)ph.count * lat;
        double primNJ = 0.0;
        if (ph.kind == PUM_PRIM_AAP_FPM || ph.kind == PUM_PRIM_LISA) primNJ = 2.0 * tech_.actPrechargeNJ;
        else if (ph.kind == PUM_PRIM_AAP) primNJ = tech_.actPrechargeNJ * (1.0 + kPumEnergyWordline);
        else primNJ = tech_.actPrechargeNJ * (1.0 + 2.0 * kPumEnergyWordline);
        r.energy_nj += (double)ph.count * primNJ;
        r.tfawTokens += (uint64_t)ph.count * ph.tokensMilli;
    }
    r.aaps = plan.aaps; r.aps = plan.aps; r.activations = plan.activations;
    r.copyBytes = copyBytes;
    r.copyNJ += copyNj;

    uint64_t trafficCyclesFallback = 0;
    if (path == CP_CTRL && !req.traffic) trafficCyclesFallback = (uint64_t)std::ceil(copyNs / nsPerCycle);
    r.trafficCycles = trafficCycles + trafficCyclesFallback;
    r.primCycles = (uint64_t)std::ceil(primNs / nsPerCycle);
    r.copyNs = (req.traffic && path == CP_CTRL) ? (double)trafficCycles * nsPerCycle : copyNs;
    if (path == CP_CTRL) r.energy_nj += copyNj;   /* the controller copy's array energy */

    if (replay && replay->available()) {
        /* (1.14.19) One record at the PE's stamp and epoch; the charge is the
         * command list's uncontended time plus the interface's measured PuM
         * wait of the previous epoch.  The copy traffic's records were made
         * above at the same stamp and are priced and settled as ordinary
         * accesses. */
        replay->pumConfigure(tech_.nFAW, tech_.nRRD, tech_.tckNs);
        r.waitCycles = replay->pumWaitPrice(req.mi, req.epoch);
        r.cycles = r.primCycles + r.trafficCycles + r.waitCycles;
        r.ns = (double)r.cycles * nsPerCycle;
        if (!plan.phases.empty()) {
            const uint64_t primStamp = req.stampCycles + r.trafficCycles;
            const uint32_t primChg = (uint32_t)std::min<uint64_t>(r.primCycles + r.waitCycles, 0xffffffffull);
            replay->recordPum(req.epoch, primStamp, req.unit, req.slot, req.row, req.dst,
                              req.srcUnit, req.srcSlot, req.srcRow, req.srcA,
                              req.srcBUnit, req.srcBSlot, req.srcBRow, req.srcB,
                              req.mi, req.core, primChg, tech_.tfawMode, plan.phases,
                              req.spanSet, req.subLo, req.subHi);
        }
    } else {
        /* trace mode: the engine's private per-bank (or per-subarray under
         * parallel) timeline, no replay */
        const uint32_t sub = tech_.subarrayParallel ? req.subarray : 0;
        const BankKey key{req.channel, req.bank, sub};
        double bankFree = 0.0;
        auto bi = bankFreeNs_.find(key);
        if (bi != bankFreeNs_.end()) bankFree = bi->second;
        double lastPrim = 0.0;
        auto li = lastPrimNs_.find(req.channel);
        if (li != lastPrimNs_.end()) lastPrim = li->second;
        double t = nowNs;
        const double t0 = nowNs;
        for (const auto& ph : plan.phases) {
            const double lat = (ph.kind == PUM_PRIM_LISA) ? lisaRowNs() : pumPrimitiveLatencyNs(ph.kind, timing);
            const double tokens = pumPrimitiveTokens(ph.kind, tech_.tfawMode, tech_.tfawK);
            for (uint64_t i = 0; i < ph.count; i++) {
                double start = std::max(t, bankFree);
                if (!exempt) {
                    if (tech_.nRRD > 0)
                        start = std::max(start, lastPrim + (double)tech_.nRRD * tech_.tckNs);
                    const double ready = tfawReady(req.channel, tokens, start);
                    if (ready > start) {
                        r.tfawWaits++;
                        r.tfawWaitNs += ready - start;
                        start = ready;
                    }
                }
                t = start + lat;
                bankFree = t;
                lastPrim = start;
            }
        }
        bankFreeNs_[key] = bankFree;
        lastPrimNs_[req.channel] = lastPrim;
        r.ns = (t - t0) + (double)r.trafficCycles * nsPerCycle;
        r.cycles = (uint64_t)std::ceil(r.ns / nsPerCycle);
        r.primCycles = (uint64_t)std::ceil((t - t0) / nsPerCycle);
    }
    account(r);
    return r;
}

void PumEngine::printRoi() {
    std::lock_guard<std::mutex> g(mu_);
    if (!configured_ || printed_) return;
    printed_ = true;
    if (stats_.ops == 0) {
        info("[pum] this ROI executed no pimid_pum_op: charging its instruction stream with the factor model "
             "(compute_factor and throughput_factor); no in-array commands were issued [(1.14.19)]");
        return;
    }
    const double n = (double)stats_.ops;
    uint64_t rops = 0, rtok = 0, rtw = 0, rbw = 0, rtr = 0, rrf = 0, rpd = 0, rpre = 0;
    uint64_t rmeas = 0, rchg = 0, rlateN = 0, rlateT = 0, rpde = 0, rpdx = 0, rspan = 0;
    double rtwns = 0.0, rbwns = 0.0, rtrns = 0.0, rrfns = 0.0, rpdns = 0.0, rprens = 0.0;
    std::string wunit;
    if (zinfo && zinfo->dramReplay) {
        zinfo->dramReplay->pumStats(rops, rtok, rtw, rbw, rtr, rrf, rpd, rpre, rtwns, rbwns, rtrns, rrfns, rpdns, rprens,
                                    rmeas, rchg, rlateN, rlateT, rpde, rpdx, rspan);
        wunit = zinfo->dramReplay->pumWindowName();
    }
    const uint64_t ops = rops ? rops : stats_.ops;
    const uint64_t tokens = rops ? rtok : stats_.tokens;
    const uint64_t tfawWaits = rops ? rtw : stats_.tfawWaits;
    const uint64_t bankWaits = rops ? rbw : stats_.bankWaits;
    const uint64_t trrdWaits = rops ? rtr : stats_.trrdWaits;
    const uint64_t refreshWaits = rops ? rrf : stats_.refreshWaits;
    const uint64_t pdWaits = rops ? rpd : 0;
    const uint64_t preWaits = rops ? rpre : stats_.preWaits;
    const double tfawWaitNs = rops ? rtwns : stats_.tfawWaitNs;
    const double bankWaitNs = rops ? rbwns : stats_.bankWaitNs;
    const double trrdWaitNs = rops ? rtrns : 0.0;
    const double refreshWaitNs = rops ? rrfns : 0.0;
    const double pdWaitNs = rops ? rpdns : 0.0;
    const double preWaitNs = rops ? rprens : 0.0;
    if (rops) {
        info("[pum] model=command ops=%lu aaps=%lu aps=%lu activations=%lu tfaw_tokens=%.2f tfaw_waits=%lu tfaw_wait_ns=%.1f "
             "bank_waits=%lu bank_wait_ns=%.1f trrd_waits=%lu trrd_wait_ns=%.1f refresh_waits=%lu refresh_wait_ns=%.1f "
             "pd_waits=%lu pd_wait_ns=%.1f pre_waits=%lu pre_wait_ns=%.1f copies=%lu copy_bytes=%lu copy_ns=%.1f energy_nj=%.1f "
             "charged_cycles=%lu measured_cycles=%lu pd_entries=%lu pd_exits=%lu pum_span=%lu "
             "late_records=%lu late_ticks=%lu window_unit=%s dram_tck_ns=%.3f",
             (unsigned long)ops, (unsigned long)stats_.aaps, (unsigned long)stats_.aps,
             (unsigned long)stats_.acts, (double)tokens / 1000.0,
             (unsigned long)tfawWaits, tfawWaitNs,
             (unsigned long)bankWaits, bankWaitNs,
             (unsigned long)trrdWaits, trrdWaitNs,
             (unsigned long)refreshWaits, refreshWaitNs,
             (unsigned long)pdWaits, pdWaitNs,
             (unsigned long)preWaits, preWaitNs,
             (unsigned long)(stats_.copyBytes ? 1 : 0), (unsigned long)stats_.copyBytes,
             stats_.copyNs, stats_.energyNJ,
             (unsigned long)rchg, (unsigned long)rmeas, (unsigned long)rpde, (unsigned long)rpdx, (unsigned long)rspan,
             (unsigned long)rlateN, (unsigned long)rlateT,
             wunit.empty() ? "-" : wunit.c_str(),
             (zinfo && zinfo->dramReplay) ? zinfo->dramReplay->pumTckNs() : 0.0);
    } else {
        info("[pum] model=command ops=%lu aaps=%lu aps=%lu activations=%lu tfaw_tokens=%.2f tfaw_waits=%lu tfaw_wait_ns=%.1f "
             "bank_waits=%lu bank_wait_ns=%.1f trrd_waits=%lu refresh_waits=%lu pre_waits=%lu "
             "copies=%lu copy_bytes=%lu copy_ns=%.1f energy_nj=%.1f "
             "(the measured totals and late-record count follow at the run's end)",
             (unsigned long)ops, (unsigned long)stats_.aaps, (unsigned long)stats_.aps,
             (unsigned long)stats_.acts, (double)tokens / 1000.0,
             (unsigned long)tfawWaits, tfawWaitNs,
             (unsigned long)bankWaits, bankWaitNs,
             (unsigned long)trrdWaits, (unsigned long)refreshWaits, (unsigned long)preWaits,
             (unsigned long)(stats_.copyBytes ? 1 : 0), (unsigned long)stats_.copyBytes,
             stats_.copyNs, stats_.energyNJ);
    }
    info("[pum] op         calls  AAPs  APs  acts  tfaw_tokens  tfaw_waits  bank_waits  trrd_waits  refresh_waits  pre_waits   ns/op  nJ/op  copy_bytes");
    char line[320];
    for (const auto& kv : stats_.byOp) {
        const OpStat& s = kv.second;
        snprintf(line, sizeof(line), "[pum] %-10s %5lu %5lu %4lu %5lu %12.2f %11lu %11lu %11lu %13lu %10lu %7.1f %6.2f %10.0f",
                 pumOpName(kv.first), (unsigned long)s.calls, (unsigned long)s.aaps,
                 (unsigned long)s.aps, (unsigned long)s.acts, (double)s.tokens / 1000.0,
                 (unsigned long)s.tfawWaits, (unsigned long)s.bankWaits,
                 (unsigned long)s.trrdWaits, (unsigned long)s.refreshWaits, (unsigned long)s.preWaits,
                 s.calls ? s.ns / (double)s.calls : 0.0,
                 s.calls ? s.energy_nj / (double)s.calls : 0.0, s.copyBytes);
        info("%s", line);
    }
    (void)n;
}

void pumReportRoi() {
    if (pumInferActive()) pumInferReportRoi();   // (1.14.21): the warn-only inference report, before the table
    pumEngine().printRoi();
}

}  // namespace pimid

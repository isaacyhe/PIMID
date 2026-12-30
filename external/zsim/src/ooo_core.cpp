/** $lic$
 * Copyright (C) 2012-2015 by Massachusetts Institute of Technology
 * Copyright (C) 2010-2013 by The Board of Trustees of Stanford University
 *
 * This file is part of zsim.
 *
 * zsim is free software; you can redistribute it and/or modify it under the
 * terms of the GNU General Public License as published by the Free Software
 * Foundation, version 2.
 *
 * If you use this software in your research, we request that you reference
 * the zsim paper ("ZSim: Fast and Accurate Microarchitectural Simulation of
 * Thousand-Core Systems", Sanchez and Kozyrakis, ISCA-40, June 2013) as the
 * source of the simulator in any publications that use this software, and that
 * you send us a citation of your work.
 *
 * zsim is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "ooo_core.h"
#include "fixed_wait.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <queue>
#include <string>
#include <vector>
#include "bithacks.h"
#include "decoder_simple.h"
#include "dram_epoch_replay.h"   // system mode: the REP throttle mark (repLineAccess)
#include "filter_cache.h"
#include "mem_ctrls.h"
#include "one_line.h"
#include "store_skip.h"
#include "zsim.h"

uint32_t g_storeSkip = 0;
static std::vector<StoreSkip*>& skAll() { static std::vector<StoreSkip*>* v = new std::vector<StoreSkip*>(); return *v; }

/* (1.14.27): the core's loads and stores on their way to the L1D; with store_read_skip a store goes through skipStore */
inline uint64_t OOOCore::storeL1(Address a, uint32_t i, uint64_t cycle) {
    if (likely(sk == nullptr)) return l1d->store(a, cycle);
    return skipStore(a, i < 256 ? sk->code[i] : 0, cycle);
}
inline uint64_t OOOCore::loadL1(Address a, uint64_t cycle) {
    const uint64_t r = l1d->load(a, cycle);
    return likely(sk == nullptr) ? r : skipLoad(a, cycle, r);
}

/* (1.14.27) the cores that model streaming stores. Never destroyed: the report at the simulator's exit reads it after the
 * library's static objects are gone. */
static std::vector<SwPrefetch*>& swPfAll() { static std::vector<SwPrefetch*>* v = new std::vector<SwPrefetch*>(); return *v; }
static std::vector<NtStores*>& ntAll() { static std::vector<NtStores*>* v = new std::vector<NtStores*>(); return *v; }

bool (*OOOCore::wrongPathXlate)(Address vaddr, Address* paddr) = nullptr;

/* Uncomment to induce backpressure to the IW when the load/store buffers fill up. In theory, more detailed,
 * but sometimes much slower (as it relies on range poisoning in the IW, potentially O(n^2)), and in practice
 * makes a negligible difference (ROB backpressures).
 */
//#define LSU_IW_BACKPRESSURE

#define DEBUG_MSG(args...)
//#define DEBUG_MSG(args...) info(args)

// Core parameters
// TODO(dsm): Make OOOCore templated, subsuming these

// Stages --- more or less matched to Westmere, but have not seen detailed pipe diagrams anywhare
#define FETCH_STAGE 1
#define DECODE_STAGE 4  // NOTE: Decoder adds predecode delays to decode
#define ISSUE_STAGE 7
#define DISPATCH_STAGE 13  // RAT + ROB + RS, each is easily 2 cycles

/* 1.12.0: R, the refill the stage
 * constants above already charge between a fetch restart and the earliest
 * dispatch of the first uop fetched there (bbl(), front end then the next
 * call's uop loop):
 *   fetch -> decode     DECODE_STAGE - FETCH_STAGE   = 3  (minFetchDecCycle)
 *   decode -> issue     not charged: the decode-stall loop advances the issue
 *                       clock curCycle straight to decodeCycle, and a block's
 *                       first uop has decCycle 0 (x86_decoder.h)
 *   issue -> dispatch   DISPATCH_STAGE - ISSUE_STAGE = 6  (dispatchCycle)
 * R = 3 + 6 = 9 cycles. Through 1.11.x a mispredict restarted fetch AT the
 * branch's resolution, so its whole cost was R and the core record's
 * mispredict penalty only sized the wrong-path fetch. A mispredict now
 * restarts fetch redirectGap = penalty - R cycles after resolution, so the
 * first correct-path uop dispatches no earlier than resolution + penalty:
 * the record value is the TOTAL redirect cost, not a bubble stacked on R
 * (17 = 8 + 9 at the record default). An L1I miss on the correct path still
 * adds its latency on top, as it would in hardware. */
#define REDIRECT_REFILL_CYCLES ((uint32_t)((DECODE_STAGE - FETCH_STAGE) + (DISPATCH_STAGE - ISSUE_STAGE)))

/* 1.11.99: the L1D hit latency the out-of-order core
 * adds on top of the filter cache's availability cycle is the CONFIGURED one
 * (FilterCache::getHitLatency: the CACTI-derived value, or the cache
 * override), as the in-order core charges since 1.11.97. Through 1.11.98 it
 * was the literal L1D_LAT 4 ("fixed, and FilterCache does not include L1
 * delay"), 4 cycles at every clock while the in-order core charged 1 at 500
 * MHz for the same array; the L1I fetch stays as it was on both cores (a hit
 * returns the line's availability, the fetch latency hidden by the
 * pipeline). */
/* 1.11.97: FETCH_BYTES_PER_CYCLE 16 is gone; its only use (the
 * wrong-path throughput step) reads the core record's ooo.fetch_width_bytes
 * (fetchBytesPerCycle, ooo_core.h). The record carries the 16 and why. */
#define ISSUES_PER_CYCLE 4
#define RF_READS_PER_CYCLE 3

OOOCore::OOOCore(FilterCache* _l1i, FilterCache* _l1d, g_string& _name,
                 uint32_t _mispredPenalty, uint32_t _fetchBytesPerCycle, const Sizes& sizes,
                 const char* _isaProfile) : Core(_name), l1i(_l1i), l1d(_l1d), cRec(0, _name) {
    if (sizes.rob < 4 || sizes.rob > 512 || sizes.lq < 1 || sizes.lq > 256 || sizes.sq < 1 || sizes.sq > 256 ||
        sizes.window < 1 || sizes.window > 255 || sizes.fillBuffers > 64)
        panic("%s: out-of-order window sizes outside the model's ranges (ROB 4..512, load queue 1..256, store queue 1..256, "
              "scheduler 1..255, fill buffers 0..64): %u / %u / %u / %u / %u", _name.c_str(), sizes.rob, sizes.lq, sizes.sq, sizes.window, sizes.fillBuffers);
    /* (1.14.16) the micro-op profile this core model executes: emitted by
     * PIMID from params/isa/<isa>.yaml. An empty key keeps the x86-64 table
     * (a zsim configuration built outside PIMID). The table is one per core
     * model and run, held outside the core object (isa_profile.h). */
    if (_isaProfile && _isaProfile[0]) {
        char perr[256];
        if (!isaprofile::oooModel().parse(_isaProfile, perr, sizeof(perr)))
            panic("%s: isaProfile: %s", _name.c_str(), perr);
    }
    rob.setSize(sizes.rob); loadQueue.setSize(sizes.lq); storeQueue.setSize(sizes.sq); insWindow.setSize(sizes.window);
    fillBuffers.setSize(sizes.fillBuffers ? sizes.fillBuffers : 1); fillBufferN = sizes.fillBuffers; storesDrainAfterRetire = sizes.storeBuffer; repHeld = sizes.repHeld;
    lqEntries_ = sizes.lq; sqEntries_ = sizes.sq;   // (1.12.189)
    if (sizes.ntStores) {   // (1.14.27)
        if (zinfo->lineSize > 64) panic("%s: nt_stores: model needs cache lines of at most 64 bytes (%u)", _name.c_str(), zinfo->lineSize);
        nt = new NtStores();
        ntAll().push_back(nt);
    }
    if (sizes.depLoads) regMiss = new MissRef[MAX_REGISTERS];   // (1.14.27)
    if (sizes.ltage) ltage = new LTage();   // (1.14.27)
    if (sizes.swPrefetch) { swpf = new SwPrefetch(); swPfAll().push_back(swpf); }   // (1.14.27)
    if (sizes.skipShare >= 0.0) {   // (1.14.27)
        if (zinfo->lineSize > 64) panic("%s: store_read_skip needs cache lines of at most 64 bytes (%u)", _name.c_str(), zinfo->lineSize);
        sk = new StoreSkip(sizes.skipFrom, sizes.skipShare, zinfo->lineSize);
        skAll().push_back(sk);
    }
    /* 1.11.97: the wrong-path depth, derived from the core
     * record (see ooo_core.h). A zero fetch width cannot fetch; refuse. */
    if (_fetchBytesPerCycle == 0) panic("%s: fetchBytesPerCycle must be >= 1 (core record ooo.fetch_width_bytes)", _name.c_str());
    fetchBytesPerCycle = _fetchBytesPerCycle;
    wrongPathBytes = _mispredPenalty * _fetchBytesPerCycle;
    /* 1.12.0: the same record value is the
     * TOTAL redirect cost of a mispredict, counted from the branch's
     * resolution; the fetch restart is placed penalty - R cycles after it
     * (REDIRECT_REFILL_CYCLES above, R = 9). A total below the refill the
     * stage model charges by itself cannot be honoured without changing the
     * stage model; refuse it rather than charge R under the record's name. */
    if (_mispredPenalty < REDIRECT_REFILL_CYCLES) {
        panic("%s: mispredPenalty %u is below the %u-cycle refill the OOO stage model charges after a fetch "
              "restart (fetch->decode %u + issue->dispatch %u); the core record's ooo.mispredict_penalty_cycles "
              "is the TOTAL redirect cost of a mispredict and cannot be smaller (1.12.0)",
              _name.c_str(), _mispredPenalty, REDIRECT_REFILL_CYCLES,
              (uint32_t)(DECODE_STAGE - FETCH_STAGE), (uint32_t)(DISPATCH_STAGE - ISSUE_STAGE));
    }
    redirectGap = _mispredPenalty - REDIRECT_REFILL_CYCLES;
    decodeCycle = DECODE_STAGE;  // allow subtracting from it
    curCycle = 0;
    phaseEndCycle = zinfo->phaseLength;

    for (uint32_t i = 0; i < MAX_REGISTERS; i++) {
        regScoreboard[i] = 0;
        regProducerClass[i] = 0;
    }
    prevBbl = nullptr;

    lastStoreCommitCycle = 0;
    lastStoreAddrCommitCycle = 0;
    memset(tlbLat, 0, sizeof(tlbLat)); memset(tlbPte, 0, sizeof(tlbPte)); memset(tlbIsWalk, 0, sizeof(tlbIsWalk));   // system mode
    memset(tlbWalkerFree, 0, sizeof(tlbWalkerFree)); tlbNotes = 0; tlbWalkers = 0;
    repFillsMax = 0; repFills.setSize(1); repPace = 0; repCursor = 0; repThrottleMark = false;
    curCycleRFReads = 0;
    curCycleIssuedUops = 0;
    branchPc = 0;

    instrs = uops = bbls = approxInstrs = branches = mispredBranches = 0;
    decodedBbls = syntheticBbls = memMismatchLoads = memMismatchStores = 0;
    repDrainedLoads = repDrainedStores = 0;
    oooDebug = (getenv("PIMID_OOO_DEBUG") != nullptr);
    oooDebugBbls = 0;

    for (uint32_t i = 0; i < FWD_ENTRIES; i++) fwdArray[i].set((Address)(-1L), 0);
}

void OOOCore::initStats(AggregateStat* parentStat) {
    AggregateStat* coreStat = new AggregateStat();
    coreStat->init(name.c_str(), "Core stats");
    // 1.11.18: pgActivePhases now emitted (ROI-relative) by mixInitStats.
    mixInitStats(coreStat);   // 1.11.10 measured instruction mix

    // Report cycles/instrs RELATIVE to the ROI baseline (roi_begin); roiBase* are
    // 0 until roi_begin, so non-ROI workloads are unaffected.
    /* 1.11.57 (latent F026/F027): WHICH COUNTERS ARE ON WHICH WINDOW.
     *
     * This note used to end "cCycles/uops/bbls/approxInstrs/mispredBranches
     * are left absolute as diagnostic counters" -- naming four counters that
     * 1.9.33 and 1.11.9 subsequently windowed. cCycles, uops, bbls and
     * mispredBranches are all LambdaStats against a roiBase below; only
     * approxInstrs is still a raw ProxyStat. A reader trusting the comment
     * would have believed four ROI-windowed numbers were whole-run.
     *
     * The counters that ARE whole-run, and are emitted in this same block
     * beside the windowed ones, are the raw ProxyStats: approxInstrs,
     * decodedBbls, syntheticBbls, memMismatch{Loads,Stores},
     * repDrained{Loads,Stores}, indirBranches, indirMispreds, rasReturns,
     * rasMispreds, depStalls, issueStalls, mispredStallCycles. Their
     * descriptions now say so, because nothing else in the output does:
     * docs/cores.md lists them next to instrs with no base annotation, and a
     * ratio taken across the two bases divides an ROI numerator by a
     * whole-run denominator. No consumer forms such a ratio today (none of
     * these names appears in src/main.cpp or src/power/), so this is a reader
     * trap rather than a live number -- which is precisely why the trap is
     * closed in the label rather than by rebasing counters nothing reads. */
    auto x = [this]() {
        uint64_t c = cRec.getUnhaltedCycles(curCycle);
        c = (c > pimidPhantomWait) ? (c - pimidPhantomWait) : 0;   // 1.6.1 wall-free
        return (c > roiBaseCycle) ? (c - roiBaseCycle) : 0;
    };
    LambdaStat<decltype(x)>* cyclesStat = new LambdaStat<decltype(x)>(x);
    cyclesStat->init("cycles", "Simulated unhalted cycles");

    auto y = [this]() -> uint64_t {
        uint64_t c = cRec.getContentionCycles();
        /* 1.11.9: ROI-windowed. 1.11.51 (L255), correcting the record: the
         * 1.11.9 note motivated this as a host_wall_cycles consistency fix,
         * but the rebase applies to EVERY core's cCycles in EVERY scope --
         * device PEs included -- so it moved contention-derived numbers for
         * every node in system scope, not just the host sum. The windowing
         * itself is correct (all activity stats share the ROI window); what
         * was wrong was the stated blast radius. */
        return (c > roiBaseCCycles) ? (c - roiBaseCCycles) : 0;
    };
    LambdaStat<decltype(y)>* cCyclesStat = new LambdaStat<decltype(y)>(y);
    cCyclesStat->init("cCycles", "Cycles due to contention stalls");

    auto z = [this]() -> uint64_t { return instrs - roiBaseInstrs; };
    LambdaStat<decltype(z)>* instrsStat = new LambdaStat<decltype(z)>(z);
    instrsStat->init("instrs", "Simulated instructions");
    /* 1.9.33: ROI-windowed, matching instrs above. These were raw whole-run
     * ProxyStats while instrs was windowed, so any mix derived from their
     * ratio divided an ROI numerator by a whole-run denominator. */
    auto zu = [this]() -> uint64_t { return uops - roiBaseUops; };
    LambdaStat<decltype(zu)>* uopsStat = new LambdaStat<decltype(zu)>(zu);
    uopsStat->init("uops", "Retired micro-ops");
    auto zb = [this]() -> uint64_t { return bbls - roiBaseBbls; };
    LambdaStat<decltype(zb)>* bblsStat = new LambdaStat<decltype(zb)>(zb);
    bblsStat->init("bbls", "Basic blocks");
    auto zfc = [this]() -> uint64_t { return ifetchChunks - roiBaseIfetchChunks; };   // PIMID (1.12.71)
    LambdaStat<decltype(zfc)>* ifetchChunksStat = new LambdaStat<decltype(zfc)>(zfc);
    ifetchChunksStat->init("ifetchChunks", "Instruction-cache reads at the fetch width (aligned fetch-width chunks fetched, wrong path included)");
    auto zbr = [this]() -> uint64_t { return branches - roiBaseBranches; };
    LambdaStat<decltype(zbr)>* branchesStat = new LambdaStat<decltype(zbr)>(zbr);
    branchesStat->init("branches", "Resolved branches fed to the predictor");
    ProxyStat* approxInstrsStat = new ProxyStat();
    approxInstrsStat->init("approxInstrs", "Instrs with approx uop decoding [whole run]", &approxInstrs);
    auto zm = [this]() -> uint64_t { return mispredBranches - roiBaseMispred; };
    LambdaStat<decltype(zm)>* mispredBranchesStat = new LambdaStat<decltype(zm)>(zm);
    mispredBranchesStat->init("mispredBranches", "Mispredicted branches");
    ProxyStat* decodedBblsStat = new ProxyStat();
    decodedBblsStat->init("decodedBbls", "BBLs run through the decoded dataflow OOO path [whole run]", &decodedBbls);
    ProxyStat* syntheticBblsStat = new ProxyStat();
    syntheticBblsStat->init("syntheticBbls", "BBLs run through the synthetic 1-CPI fallback [whole run]", &syntheticBbls);
    ProxyStat* memMismatchLoadsStat = new ProxyStat();
    memMismatchLoadsStat->init("memMismatchLoads", "Decoded/runtime load-count divergences drained [whole run]", &memMismatchLoads);
    ProxyStat* memMismatchStoresStat = new ProxyStat();
    memMismatchStoresStat->init("memMismatchStores", "Decoded/runtime store-count divergences drained [whole run]", &memMismatchStores);
    ProxyStat* repDrainedLoadsStat = new ProxyStat();
    repDrainedLoadsStat->init("repDrainedLoads", "Expected rep-string loads drained (block-copy model) [whole run]", &repDrainedLoads);
    ProxyStat* repDrainedStoresStat = new ProxyStat();
    repDrainedStoresStat->init("repDrainedStores", "Expected rep-string stores drained (block-copy model) [whole run]", &repDrainedStores);
    ProxyStat* indirBranchesStat = new ProxyStat();
    indirBranchesStat->init("indirBranches", "Indirect jmp/call resolutions fed to the BTB [whole run]", &indirBranches);
    ProxyStat* indirMispredsStat = new ProxyStat();
    indirMispredsStat->init("indirMispreds", "Indirect jmp/call target mispredictions [whole run]", &indirMispreds);
    ProxyStat* rasReturnsStat = new ProxyStat();
    rasReturnsStat->init("rasReturns", "Returns resolved against the RAS [whole run]", &rasReturns);
    ProxyStat* rasMispredsStat = new ProxyStat();
    rasMispredsStat->init("rasMispreds", "Return-target mispredictions (RAS miss) [whole run]", &rasMispreds);

    coreStat->append(cyclesStat);
    coreStat->append(cCyclesStat);
    coreStat->append(instrsStat);
    coreStat->append(uopsStat);
    coreStat->append(bblsStat);
    coreStat->append(ifetchChunksStat);   // PIMID (1.12.71)
    coreStat->append(approxInstrsStat);
    coreStat->append(branchesStat);   // 1.9.33
    /* 1.11.16 (verification audit): the oooBbl-null-based syntheticInstrs
     * stat is GONE -- it also counted real >1024-insn fallback TBs as
     * synthetic (subtracting real work from the retired base), and the
     * flag-based counter in Core::mixInitStats now reports the stat for
     * every core type. Emitting both here would make the parser sum two
     * "syntheticInstrs" keys in this core's group and subtract twice. The
     * syntheticBbls stat below is unchanged: it describes the MODELING path
     * taken (decoded vs 1-CPI fallback), not injected charges. */
    coreStat->append(mispredBranchesStat);
    coreStat->append(decodedBblsStat);
    coreStat->append(syntheticBblsStat);
    coreStat->append(memMismatchLoadsStat);
    coreStat->append(memMismatchStoresStat);
    coreStat->append(repDrainedLoadsStat);
    coreStat->append(repDrainedStoresStat);
    coreStat->append(indirBranchesStat);
    coreStat->append(indirMispredsStat);
    coreStat->append(rasReturnsStat);
    coreStat->append(rasMispredsStat);
    /* 1.11.93 (F6): ROI-windowed twins of indirBranches/rasReturns -- the
     * BTB and RAS activity the power model prices (in_order_core.h). */
    auto zib = [this]() -> uint64_t { return indirBranches - roiBaseIndir; };
    LambdaStat<decltype(zib)>* roiIndirStat = new LambdaStat<decltype(zib)>(zib);
    roiIndirStat->init("roiIndirBranches", "Indirect jmp/call resolutions fed to the BTB (ROI)");
    coreStat->append(roiIndirStat);
    auto zrr = [this]() -> uint64_t { return rasReturns - roiBaseRas; };
    LambdaStat<decltype(zrr)>* roiRasStat = new LambdaStat<decltype(zrr)>(zrr);
    roiRasStat->init("roiRasReturns", "Returns resolved against the RAS (ROI)");
    coreStat->append(roiRasStat);
    /* 1.11.97 / 1.11.98: measured predictor table writes (one per update,
     * updates, BranchPredictorPAg::predict), ROI-windowed -- McPAT's
     * level-1 / level-2 local predictor write counts. */
    auto zbh = [this]() -> uint64_t { return branchPred.histWrites - roiBaseBpHist; };
    LambdaStat<decltype(zbh)>* roiBpHistStat = new LambdaStat<decltype(zbh)>(zbh);
    roiBpHistStat->init("roiBpHistWrites", "Branch-history table writes, one per resolved branch (ROI)");
    coreStat->append(roiBpHistStat);
    auto zbp = [this]() -> uint64_t { return branchPred.phtWrites - roiBaseBpPht; };
    LambdaStat<decltype(zbp)>* roiBpPhtStat = new LambdaStat<decltype(zbp)>(zbp);
    roiBpPhtStat->init("roiBpPhtWrites", "Predictor counter-table writes, one per resolved branch (ROI)");
    coreStat->append(roiBpPhtStat);

#ifdef OOO_STALL_STATS
    profFetchStalls.init("fetchStalls",  "Fetch stalls");  coreStat->append(&profFetchStalls);
    profDecodeStalls.init("decodeStalls", "Decode stalls"); coreStat->append(&profDecodeStalls);
    profIssueStalls.init("issueStalls",  "Issue stalls");  coreStat->append(&profIssueStalls);
#endif

    parentStat->append(coreStat);
}

uint64_t OOOCore::getInstrs() const {return instrs;}
uint64_t OOOCore::pimidClkIn(uint64_t t) const { return pimidDevClock ? pimidHostToDev(t) : t; }   // (1.12.288), core.h
uint64_t OOOCore::pimidClkOut(uint64_t c) const { return pimidDevClock ? pimidDevToHost(c) : c; }

uint64_t OOOCore::getPhaseCycles() const {return pimidDevClock ? pimidDevPhaseCycles(curCycle) : curCycle % zinfo->phaseLength;}   // (1.12.288): core.h; (1.14.0): exact

void OOOCore::contextSwitch(int32_t gid) {
    if (gid == -1) {
        // Do not execute previous BBL, as we were context-switched
        prevBbl = nullptr;
        indirMispredPending = false;  // pending redirect belongs to a dropped BBL

        // Invalidate virtually-addressed filter caches
        l1i->contextSwitch();
        l1d->contextSwitch();
    }
}


const isaprofile::Model& oooCoreProfile() { return isaprofile::oooModel(); }

InstrFuncPtrs OOOCore::GetFuncPtrs() {return {LoadFunc, StoreFunc, BblFunc, BranchFunc, PredLoadFunc, PredStoreFunc, FPTR_ANALYSIS, FlushFunc};}

/* (1.14.20) The region's cold start (simulation.roi_start: cold) empties the pipeline at the core's current cycle, so the
 * region begins on the same pipeline in both modes: OS mode's cores have not run before the region, and SE mode's, with
 * simulation.pre_roi: detailed, held the instructions still in flight at the ROI begin (with pre_roi: fast nothing was
 * simulated before the region, and only a branch left pending by the last block is dropped).
 *
 * This model keeps its in-flight work as completion cycles in the future of the issue clock: the reorder buffer's
 * retirements, the load and store queues' and the L1D fill buffers' entries, the micro-ops scheduled in the issue window,
 * each register's result cycle, the store-to-load forwarding entries and the last stores' commit cycles, the issue queue
 * and the decode cursor, and the last block, which is held until its addresses arrive (prevBbl) with its pending branch.
 * They are cleared to what a core that has not run holds. The instructions in flight are squashed, not retired: they are
 * not timed (the held block would be timed against the caches the cold start has just emptied), and the clock, the phase
 * end, the counters (their ROI base is the same cycle) and the weave recorder do not move, so nothing is charged as ROI
 * cycles. The decode cursor is pulled back to where a fetch started now reaches decode; one that trails it (a front end
 * running ahead of the issue clock) is left as it is: a wait no longer leaves it behind, as join() moves the cursor with
 * the clock of a core parked by thread-MPI. The branch predictors are reset by coldReset as before, and the caches by
 * theirs; the memory requests the hierarchy and the recorder already hold stay with them.
 *
 * coldReset only asks (drainPending_); the core's own thread empties the pipeline at the start of its next block, as
 * another core's thread may be running (thread-MPI ranks) and must not have its pipeline written. */
/* (1.14.72) simulation.ooo_replay: core: the region's record of its micro-ops; it begins with the next block, with an empty pipeline */
uop_line::Recorder* OOOCore::uopRecord() { if (!urec) urec = new uop_line::Recorder(); urec->stop(); urec->want = true; return urec; }
void OOOCore::uopStart() {
    static_assert(MAX_REGISTERS <= 1024, "uop_line::Recorder::reg");
    uop_line::Cfg c; c.rob = rob.size(); c.lq = loadQueue.size(); c.sq = storeQueue.size(); c.win = insWindow.size(); c.fb = fillBufferN; c.hit = l1d ? l1d->getHitLatency() : 0;
    c.gap = redirectGap; c.drain = storesDrainAfterRetire; c.cur = curCycle; c.dec = decodeCycle;
    urec->want = false; urec->clk = &curCycle; urec->start(c); if (nt || swpf || sk || tlbNotes) urec->odd = true;   // settings of a host's core: no rule for them there
}
void OOOCore::uopEnd() { if (urec && urec->on) { if (urec->slept) urec->woke(); urec->endI = urec->next(); urec->endClk = curCycle; } }
void OOOCore::drainPipeline() {
    drainPending_.store(false, std::memory_order_relaxed);
    const uint64_t now = curCycle, emptyDecode = curCycle + DECODE_STAGE;   // emptyDecode: where a fetch started now reaches decode
    const uint32_t nRob = rob.entriesAfter(now), nLq = loadQueue.entriesAfter(now), nSq = storeQueue.entriesAfter(now);
    const uint32_t nFb = fillBuffers.entriesAfter(now), nIw = insWindow.occupied();
    uint32_t nReg = 0;
    uint64_t last = std::max(std::max(rob.latest(), loadQueue.latest()), std::max(storeQueue.latest(), fillBuffers.latest()));
    last = std::max(last, std::max(lastStoreCommitCycle, lastStoreAddrCommitCycle));
    for (uint32_t i = 1; i < MAX_REGISTERS; i++) if (regScoreboard[i] > now) { nReg++; if (regScoreboard[i] > last) last = regScoreboard[i]; }
    const uint64_t decodeAhead = decodeCycle > emptyDecode ? decodeCycle - emptyDecode : 0;
    const bool held = (prevBbl != nullptr);
    if (nRob || nLq || nSq || nFb || nIw || nReg || decodeAhead || held)
        info("[roi] cold start (simulation.roi_start: cold): %s's pipeline emptied at cycle %lu, the clock unchanged: %u reorder-buffer, "
             "%u load-queue, %u store-queue, %u issue-window entries, %u fill buffers and %u results in flight%s, the last due %lu cycles "
             "ahead, the decode cursor %lu cycles ahead; squashed untimed [1.14.20]",
             name.c_str(), (unsigned long)now, nRob, nLq, nSq, nIw, nFb, nReg, held ? " and its last block held" : "",
             (unsigned long)(last > now ? last - now : 0), (unsigned long)decodeAhead);

    rob.clear(); loadQueue.clear(); storeQueue.clear(); fillBuffers.clear(); uopQueue.clear(); insWindow.clear();
    repFills.clear(); repCursor = 0;
    if (nt) { nt->openN = 0; nt->lastDone = 0; nt->own.clear(); }
    for (uint32_t i = 0; i < MAX_REGISTERS; i++) { regScoreboard[i] = 0; regProducerClass[i] = 0; if (regMiss) regMiss[i] = MissRef(); }
    lastStoreCommitCycle = 0;
    lastStoreAddrCommitCycle = 0;
    for (uint32_t i = 0; i < FWD_ENTRIES; i++) fwdArray[i].set((Address)(-1L), 0);
    memset(tlbWalkerFree, 0, sizeof(tlbWalkerFree));
    if (tlbNotes) { memset(tlbLat, 0, sizeof(tlbLat)); tlbNotes = 0; }
    curCycleRFReads = 0;
    curCycleIssuedUops = 0;
    if (decodeCycle > emptyDecode) decodeCycle = emptyDecode;   // the front end empty: the next block's fetch starts now
    prevBbl = nullptr;   // the region's first block starts the pipeline, as after a join
    loads = stores = 0;
    if (l1d && l1d->getSourceId() < MAX_THREADS) g_coreFlushBuf[l1d->getSourceId()].clear();
    branchPc = 0;
    indirMispredPending = false;
}

inline void OOOCore::load(Address addr) {
    if (loads < 256) loadAddrs[loads] = addr;
    else accessOverflow(0, loads);
    loads++;
}

void OOOCore::store(Address addr) {
    if (unlikely(sk != nullptr) && stores < 256) sk->code[stores] = 0;
    if (unlikely(nt != nullptr) && stores < 256) nt->code[stores] = 0;   // (1.14.27): marked afterwards (FlushFunc)
    if (stores < 256) storeAddrs[stores] = addr;
    else accessOverflow(1, stores);
    stores++;
}

// Predicated loads and stores call this function, gets recorded as a 0-cycle op.
// Predication is rare enough that we don't need to model it perfectly to be accurate (i.e. the uops still execute, retire, etc), but this is needed for correctness.
void OOOCore::predFalseLoad() {
    if (loads < 256) loadAddrs[loads] = -1L;
    else accessOverflow(0, loads);
    loads++;
}

void OOOCore::predFalseStore() {
    if (unlikely(sk != nullptr) && stores < 256) sk->code[stores] = 0;
    if (unlikely(nt != nullptr) && stores < 256) nt->code[stores] = 0;
    if (stores < 256) storeAddrs[stores] = -1L;
    else accessOverflow(1, stores);
    stores++;
}

void OOOCore::branch(Address pc, bool taken, Address takenNpc, Address notTakenNpc) {
    branchPc = pc;
    branchTaken = taken;
    branchTakenNpc = takenNpc;
    branchNotTakenNpc = notTakenNpc;
}

/* The one timeline: an access to a first-level cache as the record keeps it: whether it went past the filter, and the number of the access that went out. */
struct UopAccess {
    uop_line::Recorder* const u; FilterCache* const c; const Address a; uint32_t rc0 = 0; bool had = false;
    UopAccess(uop_line::Recorder* u_, FilterCache* c_, Address a_) : u(u_ && u_->on ? u_ : nullptr), c(c_), a(a_) {
        if (likely(u == nullptr)) return;
        rc0 = c->replaceCount(); had = c->holds(a); auto& hc = one_line::capture(); hc.active = true; hc.hit = false;
    }
    /* r: its micro-op; it started at `at`, the cache answered at `resp`, the core has it at `done` */
    void end(uop_line::Rec& r, std::vector<uint64_t>& lines, uint64_t at, uint64_t resp, uint64_t done) {
        auto& hc = one_line::capture(); hc.active = false;
        u->access(r, lines, c->setOf(a), c->replaceCount() != rc0, had, resp - at, hc.hit ? (int64_t)hc.seq : -1);
        if (hc.hit) one_line::Table::get().record(hc.core, hc.seq, at, done, (r.op == uop_line::OP_UOP && r.type != uop_line::T_LOAD && !u->cfg.drain) || ((r.op == uop_line::OP_UOP || r.op == uop_line::OP_DRAIN) && r.type == uop_line::T_LOAD));   // does the core wait for it
    }
};
/* (1.14.71) One line access of a REP string in user mode, drained at dc: it goes when a load- or store-queue entry and a ROB entry are free, and holds them until the
 * line arrives (a store's ROB entry until it commits, when the core has a store buffer); a line it fetches holds a fill buffer of the L1D. Returns its completion. */
inline uint64_t OOOCore::repHeldAccess(Address a, uint32_t i, uint64_t dc, bool store, uop_line::Recorder* ue) {
    dc = MAX(dc, MAX(store ? storeQueue.minAllocCycle() : loadQueue.minAllocCycle(), rob.minAllocCycle()));
    const uint64_t rc0 = l1d->replaceCount();
    UopAccess ua(ue, l1d, a);
    uint64_t resp = store ? storeL1(a, i, dc) : loadL1(a, dc);
    if (unlikely(ue != nullptr)) { uop_line::Rec q; q.op = uop_line::OP_DRAIN; q.type = store ? uop_line::T_STORE : uop_line::T_LOAD; ua.end(q, ue->dl, dc, resp, resp + l1d->getHitLatency()); ue->add(q); }
    if (fillBufferN && l1d->replaceCount() != rc0 && resp > dc + l1d->getHitLatency()) {
        const uint64_t fb = fillBuffers.minAllocCycle();
        if (fb > dc) resp += fb - dc;
        fillBuffers.markLeave(resp);
    }
    const uint64_t r = resp + l1d->getHitLatency();
    cRec.record(curCycle, dc, r);
    if (store) {
        storeQueue.markRetire(r); rob.markRetire(storesDrainAfterRetire ? dc + 1 : r);
        if (r > lastStoreCommitCycle) lastStoreCommitCycle = r;
    } else { loadQueue.markRetire(r); rob.markRetire(r); }
    return r;
}

inline void OOOCore::bbl(Address bblAddr, BblInfo* bblInfo) {
    const isaprofile::Model& prof = isaprofile::oooModel();
    if (unlikely(g_ffPreRoi)) {   // (1.13.3) the pre-ROI fast phase (core.h): g_ffCpi cycles per instruction, nothing simulated
        const uint32_t n = bblInfo->instrs;
        instrs += n; bbls++;
        if (n) advance(curCycle + (uint64_t)n * g_ffCpi);   // the window and the decode cursor move with the clock, as addDelay
        prevBbl = nullptr;   // the region's first block starts the pipeline, as after a join
        loads = stores = 0;
        if (l1d && l1d->getSourceId() < MAX_THREADS) g_coreFlushBuf[l1d->getSourceId()].clear();
        return;
    }
    if (unlikely(drainPending_.load(std::memory_order_relaxed))) drainPipeline();   // (1.14.20) the region's cold start: the pipeline empty at this cycle
    if (unlikely(urec != nullptr) && unlikely(urec->want)) uopStart();   // (1.14.72)
    if (unlikely(urec != nullptr) && unlikely(urec->slept)) urec->woke();
    if (!prevBbl) {
        // This is the 1st BBL since scheduled, nothing to simulate
        prevBbl = bblInfo;
        // Kill lingering ops from previous BBL
        loads = stores = 0;
        if (l1d && l1d->getSourceId() < MAX_THREADS) g_coreFlushBuf[l1d->getSourceId()].clear();
        if (swpf) swpf->n = swpf->idx = 0;
        if (unlikely(tlbNotes)) { memset(tlbLat, 0, sizeof(tlbLat)); tlbNotes = 0; }   // system mode
        return;
    }

    /* Simulate execution of previous BBL */

    uint32_t flushIdx = 0;
    const uint32_t flushSid = (l1d && l1d->getSourceId() < MAX_THREADS) ? l1d->getSourceId() : 0;
    CoreFlushBuf& flushBuf = g_coreFlushBuf[flushSid];

    uint32_t bblInstrs = prevBbl->instrs;
    DynBbl* bbl = &(prevBbl->oooBbl[0]);
    /* 1.11.51 (L207): keep the pointer to the BBL being RETIRED. Everything
     * charged "at retire" below -- the measured mix, the PG-residency
     * activity mark, the FP soft-float penalty -- used to read bblInfo, the
     * NEXT block that just arrived, while the cycle cost came from this
     * one: a one-block attribution shift on every accumulator, and a wrong
     * window class whenever a real block retired as a synthetic one arrived
     * (or vice versa). Run totals barely moved; per-window attribution and
     * the synth/real split did. */
    BblInfo* retiredBbl = prevBbl;
    prevBbl = bblInfo;

    /* The completion (writeback) cycle of the block's LAST uop in program
     * order. zsim's "commit" means execute-complete here, not ROB retirement:
     * ReorderBuffer computes retirement internally and it is read back only
     * for the ROB-full allocation stall. For a block ending in jcc / jmp* /
     * ret the last uop is the branch's, so this is the branch's RESOLUTION,
     * the point a mispredict's redirect is counted from (1.12.0, #50: the
     * redirect is resolution-bound and costs the core record's penalty in
     * total; see REDIRECT_REFILL_CYCLES). Where it is not the branch uop's
     * own completion (unchanged by 1.12.0): the drain below raises it to the
     * responses of leftover rep / mismatch accesses, an indirect call's last
     * uop is its return-address push store, and a synthetic block's value is
     * its 1-CPI end. */
    uint64_t lastCommitCycle = 0;

    uint32_t fusedRetired = 0;   // (1.14.17) second halves that do not retire separately
    if (bbl->uops > 0) {
        /* Full OOO simulation with decoded micro-ops */
        uint32_t loadIdx = 0;
        uop_line::Recorder* const ue = urec && urec->on ? urec : nullptr;
        uint32_t storeIdx = 0;
        uint32_t prevDecCycle = 0;

        for (uint32_t i = 0; i < bbl->uops; i++) {
            DynUop* uop = &(bbl->uop[i]);

            // (1.14.16) A profile micro-op takes its latency, ports and
            // occupancy from this core model's profile. A micro-op with pad 0
            // keeps its inline values (a configuration that names no profile).
            const uint8_t pc = isaprofile::padClass(uop->pad);
            const bool profUop = (pc != 0);
            // (1.14.17) The x86-64 micro-op rules, applied only when this
            // model's profile states them. A macro-fused Jcc is the second
            // half of one micro-op: it takes no issue slot and no port. A
            // micro-fused load+op keeps its execution slot (below) but not
            // the front-end issue slot.
            const bool fusedMicro = profUop && (uop->fuse & FUSE_MICRO) && prof.microFusion;
            const bool fusedMacro = profUop && (uop->fuse & FUSE_MACRO) && prof.macroFusion;
            if (fusedMacro) {
                /* The fused pair is one micro-op: the Jcc adds no decode slot,
                 * no issue slot and no port. Carry its decode stamp so the
                 * next micro-op's spacing does not charge it again. */
                fusedRetired++;
                prevDecCycle = uop->decCycle;
                continue;
            }
            uint32_t portMask = uop->portMask;
            uint16_t uopLat = uop->lat;
            uint8_t uopSlots = uop->extraSlots;
            if (profUop) {
                portMask = prof.ports[pc];
                uopLat = prof.lat[pc];
                uopSlots = prof.slots[pc];
            }

            // Decode stalls
            uint32_t decDiff = uop->decCycle - prevDecCycle;
            decodeCycle = MAX(decodeCycle + decDiff, uopQueue.minAllocCycle());
            if (decodeCycle > curCycle) {
                uint32_t cdDiff = decodeCycle - curCycle;
#ifdef OOO_STALL_STATS
                profDecodeStalls.inc(cdDiff);
#endif
                curCycleIssuedUops = 0;
                curCycleRFReads = 0;
                for (uint32_t j = 0; j < cdDiff; j++) insWindow.advancePos(curCycle);
            }
            uop_line::Rec ur; ur.dec = (uint16_t)decDiff;
            prevDecCycle = uop->decCycle;
            uopQueue.markLeave(curCycle);

            // Implement issue width limit --- we can only issue 4 uops/cycle.
            // (1.14.17) The execution half of a micro-fused load+op pair takes
            // its port but not a second front-end issue slot.
            if (!fusedMicro) {
                if (curCycleIssuedUops >= ISSUES_PER_CYCLE) {
#ifdef OOO_STALL_STATS
                    profIssueStalls.inc();
#endif
                    curCycleIssuedUops = 0;
                    curCycleRFReads = 0;
                    insWindow.advancePos(curCycle);
                }
                curCycleIssuedUops++;
            }

            regScoreboard[0] = curCycle;

            uint64_t c0 = regScoreboard[uop->rs[0]];
            uint64_t c1 = regScoreboard[uop->rs[1]];
            uint64_t cs2 = regScoreboard[uop->rs[2]];   /* (1.14.14) the third source slot; 0 when unused */
            MissRef um; uint64_t umFrom = 0; bool umNew = false;   // (1.14.27): the miss behind the source that is ready last
            if (unlikely(regMiss != nullptr)) {
                uint64_t last = 0;
                for (int k = 0; k < 3; k++) if (uop->rs[k] && regScoreboard[uop->rs[k]] >= last) { last = regScoreboard[uop->rs[k]]; um = regMiss[uop->rs[k]]; }
            }
            /* (1.14.16) An FMA's accumulator (source slot 2) may be forwarded
             * earlier than the full result latency; only that slot's issue
             * dependence is adjusted, not its register-file read. */
            uint64_t cs2Issue = cs2;
            if (profUop && isaprofile::padAcc(uop->pad)) {
                /* Only a producer of a class with a documented accumulate
                 * latency opens the late-forwarding path; a load or an FADD
                 * as the accumulator source pays the full dependence. */
                const uint8_t prodCls = regProducerClass[uop->rs[2]];
                if (prodCls && prof.acc[prodCls] > 0)
                    cs2Issue = isaprofile::accReady(cs2, (uint8_t)uopLat, prof.acc[pc]);
            }

            curCycleRFReads += ((c0 < curCycle)? 1 : 0) + ((c1 < curCycle)? 1 : 0) +
                               ((cs2 < curCycle)? 1 : 0);
            if (curCycleRFReads > RF_READS_PER_CYCLE) {
                curCycleRFReads -= RF_READS_PER_CYCLE;
                curCycleIssuedUops = 0;
                insWindow.advancePos(curCycle);
            }

            uint64_t c2 = rob.minAllocCycle();
            uint64_t c3 = curCycle;

            if (unlikely(ue != nullptr)) {
                uop_line::Recorder& u = *ue;
                for (int k = 0; k < 3; k++) if (uop->rs[k]) { ur.src[k] = (uint16_t)u.back(u.reg[uop->rs[k]]); if (!ur.src[k]) ur.src[k] = uop_line::kOld; }
                ur.lat = (uint16_t)uopLat; ur.ports = portMask; ur.slots = uopSlots; if (fusedMicro) ur.flags |= uop_line::F_FUSED; if (cs2Issue != cs2) ur.early = (uint8_t)(uopLat - prof.acc[pc]);
                ur.type = uop->type == UOP_LOAD ? uop_line::T_LOAD : uop->type == UOP_STORE ? uop_line::T_STORE : uop->type == UOP_STORE_ADDR ? uop_line::T_STADDR : uop->type == UOP_FENCE ? uop_line::T_FENCE : uop_line::T_GEN;
                if (uop->fkind) {
                    ur.flags |= uop_line::F_KIND; ur.x = uop->type == UOP_LOAD ? 0 : (uint32_t)prof.fenceCycles[uop->fkind];
                    ur.av = uop->type == UOP_LOAD ? uop_line::K_PREFETCH : uop->type == UOP_STORE ? uop_line::K_FLUSH : uop->fkind == isaprofile::FK_LFENCE ? uop_line::K_LFENCE :
                            uop->fkind == isaprofile::FK_MFENCE ? uop_line::K_MFENCE : uop->fkind == isaprofile::FK_SFENCE ? uop_line::K_SFENCE : uop_line::K_STATE;
                }
                else if (profUop && uop->type == UOP_STORE && prof.present[isaprofile::STORE_DATA]) {
                    ur.data = prof.ports[isaprofile::STORE_DATA];
                    if (ur.data && (!prof.microFusion || (uop->fuse & FUSE_STORE_UNFUSED))) ur.flags |= uop_line::F_DISS;
                }
            }
            uint64_t cOps = MAX(c0, MAX(c1, cs2Issue));
            uint64_t dispatchCycle = MAX(cOps, MAX(c2, c3) + (DISPATCH_STAGE - ISSUE_STAGE));

            insWindow.schedule(curCycle, dispatchCycle, portMask, uopSlots);
            if (profUop && uop->type == UOP_STORE && !uop->fkind && prof.present[isaprofile::STORE_DATA]) {
                /* (1.14.16) A Cortex-X925 store MOP is split into a store
                 * address and a store data micro-op (guide 3.9, p. 20); the
                 * decoded memory access stays one UOP_STORE, and this second
                 * issue occupies a store-data pipeline. (1.14.17) Golden Cove
                 * documents the same split (optimization manual 3.4.2.1); its
                 * profile also states micro-fusion, so the data half takes a
                 * port but not a second front-end issue slot; a store marked
                 * FUSE_STORE_UNFUSED (RIP-relative with an immediate) counts
                 * that slot. A model that does not name STORE_DATA keeps one
                 * store micro-op. */
                const uint32_t dmask = prof.ports[isaprofile::STORE_DATA];
                if (dmask) {
                    uint64_t dataCycle = dispatchCycle;
                    insWindow.schedule(curCycle, dataCycle, dmask, 0);
                    if (dataCycle > dispatchCycle) dispatchCycle = dataCycle;
                    if (!prof.microFusion || (uop->fuse & FUSE_STORE_UNFUSED)) curCycleIssuedUops++;
                }
            }

            if (curCycle > c3) {
                curCycleIssuedUops = 0;
                curCycleRFReads = 0;
            }

            uint64_t commitCycle;

            switch (uop->type) {
                case UOP_GENERAL:
                    commitCycle = dispatchCycle + uopLat;
                    break;

                case UOP_LOAD:
                    {
                        uint64_t lqCycle = loadQueue.minAllocCycle();
                        if (lqCycle > dispatchCycle) {
#ifdef LSU_IW_BACKPRESSURE
                            insWindow.poisonRange(curCycle, lqCycle, 0x4 /*PORT_2, loads*/);
#endif
                            dispatchCycle = lqCycle;
                        }
                        dispatchCycle = MAX(lastStoreAddrCommitCycle+1, dispatchCycle);

                        if (unlikely(uop->fkind)) {   // (1.14.27): a software prefetch; nothing waits for it
                            if (swpf) {
                                const Address pa = swpf->idx < swpf->n ? swpf->addr[swpf->idx] : (Address)-1L;
                                swpf->idx++; swpf->nExec++;
                                if (pa == (Address)-1L) swpf->nNoAddr++;
                                else swPrefetch(pa, unlikely(tlbNotes) && tlbLat[2][swpf->idx - 1] ? tlbMissStart(2, swpf->idx - 1, dispatchCycle) : dispatchCycle);   // system mode: its TLB miss
                            }
                            commitCycle = dispatchCycle + 1;
                            loadQueue.markRetire(commitCycle);
                            break;
                        }

                        // Tolerant consumption: the decoder's static load count
                        // may not exactly match QEMU's dynamic per-access
                        // callbacks (e.g. rep-string ops, or instructions the
                        // minimal decoder approximates). If the decoded stream
                        // expects more loads than were delivered, treat the
                        // extra as a predicated/no-op load (0-cycle) rather than
                        // reading past the buffer. Any UNDER-count (runtime
                        // loads beyond the decoded uops) is drained after the
                        // loop so memory traffic/NoC stay accounted.
                        Address addr;
                        if (loadIdx < loads) {
                            /* (1.14.20) only the first 256 accesses of a block are recorded (load()); one past them
                             * has no address, like an access the runtime did not deliver */
                            if (likely(loadIdx < 256)) addr = loadAddrs[loadIdx];
                            else { addr = (Address)-1L; memMismatchLoads++; }
                            loadIdx++;
                        }
                        else { addr = (Address)-1L; memMismatchLoads++; }
                        umFrom = dispatchCycle;   // a page walk is work on the address
                        if (unlikely(tlbNotes) && loadIdx && loadIdx <= 256 && tlbLat[0][loadIdx - 1]) dispatchCycle = tlbMissStart(0, loadIdx - 1, dispatchCycle);   // system mode: its TLB miss
                        uint64_t reqSatisfiedCycle = dispatchCycle;
                        if (addr != ((Address)-1L)) {
                            if (unlikely(nt != nullptr) && nt->openN) ntTouch(addr, dispatchCycle);   // (1.14.27)
                            const uint64_t rc0 = l1d->replaceCount();
                            FixedWait::cyc = 0;   // (1.14.27)
                            if (unlikely(regMiss != nullptr)) DramEpochReplay::loadNeeds(um.inst, um.seq, umFrom > um.done + um.work ? umFrom - um.done - um.work : 0);   // (1.14.27)
                            UopAccess ua(ue, l1d, addr);
                            uint64_t resp = loadL1(addr, dispatchCycle);
                            if (unlikely(ue != nullptr)) {
                                uop_line::Recorder& u = *ue; ua.end(ur, u.dl, dispatchCycle, resp, resp + l1d->getHitLatency());
                                const uint32_t fi = (addr>>2) & (FWD_ENTRIES-1); if (fwdArray[fi].addr == addr) ur.fw = (uint16_t)u.back(u.fwd[fi]);
                            }
                            if (unlikely(regMiss != nullptr)) umNew = DramEpochReplay::loadMissed(um.inst, um.seq);
                            if (unlikely(swpf != nullptr) && swpf->flyN) resp = swPfUse(addr, dispatchCycle, resp, l1d->replaceCount() != rc0 && resp > dispatchCycle + l1d->getHitLatency(), true);
                            if (fillBufferN && l1d->replaceCount() != rc0 && resp > dispatchCycle + l1d->getHitLatency()) {
                                /* a line request to the next level takes one of the L1D fill buffers until the line arrives */
                                const uint64_t fb = fillBuffers.minAllocCycle();
                                if (fb > dispatchCycle) resp = FixedWait::shift(resp, fb - dispatchCycle);   // (1.14.27): a wait that ends at a fixed time does not move
                                fillBuffers.markLeave(resp);
                            }
                            reqSatisfiedCycle = resp + l1d->getHitLatency();
                            cRec.record(curCycle, dispatchCycle, reqSatisfiedCycle);
                        }

                        uint32_t fwdIdx = (addr>>2) & (FWD_ENTRIES-1);
                        if (fwdArray[fwdIdx].addr == addr) {
                            reqSatisfiedCycle = MAX(reqSatisfiedCycle, fwdArray[fwdIdx].storeCycle);
                        }

                        commitCycle = reqSatisfiedCycle;
                        loadQueue.markRetire(commitCycle);
                    }
                    break;

                case UOP_STORE:
                    {
                        uint64_t sqCycle = storeQueue.minAllocCycle();
                        if (sqCycle > dispatchCycle) {
#ifdef LSU_IW_BACKPRESSURE
                            insWindow.poisonRange(curCycle, sqCycle, 0x10 /*PORT_4, stores*/);
#endif
                            dispatchCycle = sqCycle;
                        }
                        dispatchCycle = MAX(lastStoreAddrCommitCycle+1, dispatchCycle);

                        if (unlikely(uop->fkind)) {
                            /* (1.14.27) CLFLUSH, CLFLUSHOPT, CLWB: store-like pipeline timing kept; when an address
                             * arrived from the emulator, flush/clean the host caches as a flush (not a load/fill). */
                            const uint8_t fk = uop->fkind;
                            isaprofile::fenceCount(isaprofile::g_fenceCensus.executed[fk]);
                            const uint64_t flushDone = dispatchCycle + uopLat + prof.fenceCycles[fk];
                            if (flushIdx < flushBuf.count) {
                                const Address fAddr = flushBuf.addrs[flushIdx++];
                                const Address lineAddr = l1d ? l1d->toLineAddr(fAddr) : (fAddr >> lineBits);
                                pimidFlushHostLine(lineAddr, fk, dispatchCycle, flushSid);
                                cRec.record(curCycle, dispatchCycle, flushDone);
                            } else {
                                pimidWarnMissingFlushAddrOnce();
                            }
                            commitCycle = storesDrainAfterRetire ? dispatchCycle + 1 : flushDone;
                            lastStoreCommitCycle = MAX(lastStoreCommitCycle, flushDone);
                            storeQueue.markRetire(flushDone);
                            break;
                        }

                        // Tolerant consumption (see UOP_LOAD note above).
                        Address addr;
                        if (storeIdx < stores) {
                            if (likely(storeIdx < 256)) addr = storeAddrs[storeIdx];   // (1.14.20) as for loads
                            else { addr = (Address)-1L; memMismatchStores++; }
                            storeIdx++;
                        }
                        else { addr = (Address)-1L; memMismatchStores++; }
                        if (unlikely(tlbNotes) && storeIdx && storeIdx <= 256 && tlbLat[1][storeIdx - 1]) dispatchCycle = tlbMissStart(1, storeIdx - 1, dispatchCycle);   // system mode: its TLB miss
                        uint64_t reqSatisfiedCycle = dispatchCycle;
                        if (unlikely(nt != nullptr) && addr != ((Address)-1L) && storeIdx <= 256 && nt->code[storeIdx - 1]) {
                            /* (1.14.27) a streaming store: its bytes are in a write-combining buffer when it leaves the
                             * store queue; an instruction the emulator splits in two takes both addresses */
                            uint8_t c = nt->code[storeIdx - 1];
                            reqSatisfiedCycle = ntStore(addr, c, dispatchCycle);
                            while ((c & 0x10) && storeIdx < stores && storeIdx < 256 && nt->code[storeIdx]) {
                                c = nt->code[storeIdx];
                                reqSatisfiedCycle = MAX(reqSatisfiedCycle, ntStore(storeAddrs[storeIdx], c, dispatchCycle));
                                storeIdx++;
                            }
                        } else if (addr != ((Address)-1L)) {
                            if (unlikely(nt != nullptr) && nt->openN) ntTouch(addr, dispatchCycle);
                            const uint64_t rc0 = l1d->replaceCount();
                            FixedWait::cyc = 0;   // (1.14.27)
                            UopAccess ua(ue, l1d, addr);
                            uint64_t resp = storeL1(addr, storeIdx - 1, dispatchCycle);
                            if (unlikely(ue != nullptr)) {
                                uop_line::Recorder& u = *ue; ua.end(ur, u.dl, dispatchCycle, resp, resp + l1d->getHitLatency());
                                u.fwd[(addr>>2) & (FWD_ENTRIES-1)] = u.next() + 1;
                            }
                            if (unlikely(swpf != nullptr) && swpf->flyN) resp = swPfUse(addr, dispatchCycle, resp, l1d->replaceCount() != rc0 && resp > dispatchCycle + l1d->getHitLatency(), false);
                            if (fillBufferN && l1d->replaceCount() != rc0 && resp > dispatchCycle + l1d->getHitLatency()) {
                                const uint64_t fb = fillBuffers.minAllocCycle();
                                if (fb > dispatchCycle) resp = FixedWait::shift(resp, fb - dispatchCycle);   // (1.14.27): a wait that ends at a fixed time does not move
                                fillBuffers.markLeave(resp);
                            }
                            reqSatisfiedCycle = resp + l1d->getHitLatency();
                            cRec.record(curCycle, dispatchCycle, reqSatisfiedCycle);
                            fwdArray[(addr>>2) & (FWD_ENTRIES-1)].set(addr, reqSatisfiedCycle);
                        }

                        /* A store leaves the ROB when it commits and its line is written to the L1D from the store queue
                         * afterwards (x86 keeps stores in program order), so the queue entry is held until the write; with
                         * storeBuffer off the ROB entry is held too, as this model did before. */
                        commitCycle = storesDrainAfterRetire ? dispatchCycle + 1 : reqSatisfiedCycle;
                        lastStoreCommitCycle = MAX(lastStoreCommitCycle, reqSatisfiedCycle);
                        storeQueue.markRetire(reqSatisfiedCycle);
                    }
                    break;

                case UOP_STORE_ADDR:
                    commitCycle = dispatchCycle + uopLat;
                    lastStoreAddrCommitCycle = MAX(lastStoreAddrCommitCycle, commitCycle);
                    break;

                default:
                    assert((UopType) uop->type == UOP_FENCE);
                    if (likely(!uop->fkind)) {
                        /* lock-prefixed or atomic fence (unchanged) */
                        commitCycle = dispatchCycle + uopLat;
                        if (unlikely(nt != nullptr)) {   // (1.14.27): a locked instruction empties the write-combining buffers
                            ntDrain(dispatchCycle);
                            if (nt->lastDone > dispatchCycle) commitCycle = MAX(commitCycle, nt->lastDone + uopLat);
                        }
                        lastStoreAddrCommitCycle = MAX(commitCycle, MAX(lastStoreAddrCommitCycle, lastStoreCommitCycle + uopLat));
                    } else {
                        /* (1.14.20) An explicit x86 fence or a microcoded state instruction. `res` is the profile's
                         * residual cost of the kind: cycles beyond what the waits below produce. */
                        const uint8_t fk = uop->fkind;
                        const uint64_t res = prof.fenceCycles[fk];
                        isaprofile::fenceCount(isaprofile::g_fenceCensus.executed[fk]);
                        switch (fk) {
                            case isaprofile::FK_LFENCE: {
                                /* dispatch-serialising: it completes once every earlier micro-op has (the last
                                 * in-order retirement of the ROB), and no later micro-op dispatches before then;
                                 * memory ordering is not touched */
                                const uint64_t done = MAX(dispatchCycle + uopLat, rob.lastRetireCycle()) + res;
                                commitCycle = done;
                                const uint64_t resume = done > (DISPATCH_STAGE - ISSUE_STAGE) ? done - (DISPATCH_STAGE - ISSUE_STAGE) : 0;
                                if (resume > decodeCycle) decodeCycle = resume;
                                break;
                            }
                            case isaprofile::FK_MFENCE: {
                                /* a full memory fence: it completes once every earlier load has returned and every
                                 * earlier store has been written (the store queue drained); later loads and stores
                                 * dispatch after it, other micro-ops are not held */
                                uint64_t mem = MAX(MAX(loadQueue.lastRetireCycle(), storeQueue.lastRetireCycle()), lastStoreCommitCycle);
                                if (unlikely(nt != nullptr)) { ntDrain(MAX(dispatchCycle, lastStoreCommitCycle)); mem = MAX(mem, nt->lastDone); }   // (1.14.27)
                                const uint64_t done = MAX(dispatchCycle + uopLat, mem) + res;
                                commitCycle = done;
                                lastStoreAddrCommitCycle = MAX(lastStoreAddrCommitCycle, done);
                                break;
                            }
                            case isaprofile::FK_SFENCE: {
                                /* a store fence: it completes once every earlier store has been written; a later
                                 * store takes a store-queue entry only after it, later loads are not held */
                                uint64_t st = MAX(storeQueue.lastRetireCycle(), lastStoreCommitCycle);
                                if (unlikely(nt != nullptr)) { ntDrain(MAX(dispatchCycle, lastStoreCommitCycle)); st = MAX(st, nt->lastDone); }   // (1.14.27)
                                const uint64_t done = MAX(dispatchCycle + uopLat, st) + res;
                                commitCycle = done;
                                storeQueue.holdUntil(done);
                                break;
                            }
                            default: {
                                /* XSAVE and XRSTOR families: a microcoded sequence. Its own completion is the
                                 * class latency; the sequence holds the issue stage for the residual cost */
                                commitCycle = dispatchCycle + uopLat;
                                if (res && curCycle + res > decodeCycle) decodeCycle = curCycle + res;
                                break;
                            }
                        }
                    }
            }

            rob.markRetire(commitCycle);
            regScoreboard[uop->rd[0]] = commitCycle;
            regScoreboard[uop->rd[1]] = commitCycle;
            if (unlikely(regMiss != nullptr)) {
                if (umNew) { um.done = commitCycle; um.work = 0; }
                else if (um.inst) um.work += commitCycle - MIN(commitCycle, umFrom ? umFrom : dispatchCycle);
                regMiss[uop->rd[0]] = um; regMiss[uop->rd[1]] = um; regMiss[0] = MissRef();
            }   // (1.14.27)
            if (profUop && uop->rd[0]) regProducerClass[uop->rd[0]] = pc;
            if (profUop && uop->rd[1]) regProducerClass[uop->rd[1]] = pc;
            if (unlikely(ue != nullptr)) {
                uop_line::Recorder& u = *ue;
                if (uop->rd[0]) u.reg[uop->rd[0]] = u.next() + 1;
                if (uop->rd[1]) u.reg[uop->rd[1]] = u.next() + 1;
                u.add(ur);
            }
            lastCommitCycle = commitCycle;
        }

        // Drain any runtime accesses not consumed by the decoded uop stream.
        // Two distinct populations, counted separately:
        //  - EXPECTED rep-string traffic (bbl->repInstrs > 0): rep movs/stos
        //    iteration counts are dynamic, so the decoder intentionally leaves
        //    their per-iteration accesses to this drain (block-copy cost
        //    model) -> repDrained{Loads,Stores}.
        //  - true decode/runtime divergences (approximated instructions that
        //    still touched memory) -> memMismatch{Loads,Stores}.
        // Either way the accesses go through the cache so DRAM/NoC traffic
        // stays accounted. 1.12.0 (correcting this note, which said "serial
        // L1-latency chain"): on this core they are NOT a serial chain (the
        // in-order core chains them). All are issued together at drainCycle,
        // cost no issue cycles (curCycle does not move) and only raise
        // lastCommitCycle -- so a mispredicted terminator of such a block
        // redirects from the latest response, not from its branch's own
        // resolution.
        bool repBbl = (bbl->repInstrs > 0);
        uint64_t drainCycle = MAX(lastCommitCycle, curCycle);
        if (unlikely(ue != nullptr) && (loadIdx < loads || storeIdx < stores)) ue->op(uop_line::OP_DRAIN0);
        while (loadIdx < loads) {
            const Address a = likely(loadIdx < 256) ? loadAddrs[loadIdx] : (Address)-1L;   // (1.14.20) past 256: no address
            loadIdx++;
            if (repBbl) repDrainedLoads++; else memMismatchLoads++;
            if (a != (Address)-1L) {
                const uint64_t dc = (unlikely(tlbNotes) && tlbLat[0][loadIdx - 1]) ? tlbMissStart(0, loadIdx - 1, drainCycle) : drainCycle;   // system mode
                uint64_t r;
                if (unlikely(repFillsMax) && repBbl) r = repLineAccess(a, dc, false);   // system mode: a REP string's line read
                else if (repBbl && repHeld) r = repHeldAccess(a, loadIdx - 1, dc, false, ue);
                else {
                    UopAccess ua(ue, l1d, a);
                    const uint64_t resp = loadL1(a, dc);
                    r = resp + l1d->getHitLatency();
                    if (unlikely(ue != nullptr)) { uop_line::Rec q; q.op = uop_line::OP_DRAIN; ua.end(q, ue->dl, dc, resp, r); ue->add(q); }
                    cRec.record(curCycle, dc, r);
                }
                lastCommitCycle = MAX(lastCommitCycle, r);
            }
        }
        while (storeIdx < stores) {
            const Address a = likely(storeIdx < 256) ? storeAddrs[storeIdx] : (Address)-1L;   // (1.14.20)
            storeIdx++;
            if (repBbl) repDrainedStores++; else memMismatchStores++;
            if (a != (Address)-1L) {
                const uint64_t dc = (unlikely(tlbNotes) && tlbLat[1][storeIdx - 1]) ? tlbMissStart(1, storeIdx - 1, drainCycle) : drainCycle;   // system mode
                uint64_t r;
                if (unlikely(nt != nullptr) && nt->code[storeIdx - 1]) r = ntStore(a, nt->code[storeIdx - 1], dc);   // (1.14.27)
                else if (unlikely(repFillsMax) && repBbl) r = repLineAccess(a, dc, true);   // system mode: a REP string's line write
                else if (repBbl && repHeld) r = repHeldAccess(a, storeIdx - 1, dc, true, ue);
                else {
                    UopAccess ua(ue, l1d, a);
                    const uint64_t resp = storeL1(a, storeIdx - 1, dc);
                    r = resp + l1d->getHitLatency();
                    if (unlikely(ue != nullptr)) { uop_line::Rec q; q.op = uop_line::OP_DRAIN; ua.end(q, ue->dl, dc, resp, r); ue->add(q); }
                    cRec.record(curCycle, dc, r);
                }
                lastCommitCycle = MAX(lastCommitCycle, r);
            }
        }
        while (flushIdx < flushBuf.count) {
            const Address fAddr = flushBuf.addrs[flushIdx];
            const Address lineAddr = l1d ? l1d->toLineAddr(fAddr) : (fAddr >> lineBits);
            pimidFlushHostLine(lineAddr, flushBuf.kinds[flushIdx], drainCycle, flushSid);
            cRec.record(curCycle, drainCycle, drainCycle + 1);
            flushIdx++;
        }
        decodedBbls++;

    } else {
        /* Synthetic BBL (trace/QEMU path): no decoded uops available.
         * Process buffered loads/stores through the cache hierarchy directly,
         * and model execution as a simple 1-CPI pipeline + memory latency. */
        uint64_t commitCycle = curCycle;
        uop_line::Recorder* const ue = urec && urec->on ? urec : nullptr;
        if (unlikely(ue != nullptr)) ue->op(uop_line::OP_SYN0);
        uint32_t cappedLoads = MIN(loads, (uint32_t)256);
        uint32_t cappedStores = MIN(stores, (uint32_t)256);

        for (uint32_t i = 0; i < cappedLoads; i++) {
            Address addr = loadAddrs[i];
            if (addr != (Address)-1L) {
                if (unlikely(tlbNotes) && tlbLat[0][i]) commitCycle = tlbMissStart(0, i, commitCycle);   // system mode
                UopAccess ua(ue, l1d, addr);
                const uint64_t resp = loadL1(addr, commitCycle);
                uint64_t respCycle = resp + l1d->getHitLatency();
                if (unlikely(ua.u != nullptr)) { uop_line::Rec q; q.op = uop_line::OP_SYN; ua.end(q, ue->dl, commitCycle, resp, respCycle); ue->add(q); }
                cRec.record(curCycle, commitCycle, respCycle);
                commitCycle = MAX(commitCycle, respCycle);
            }
        }
        for (uint32_t i = 0; i < cappedStores; i++) {
            Address addr = storeAddrs[i];
            if (unlikely(tlbNotes) && tlbLat[1][i]) commitCycle = tlbMissStart(1, i, commitCycle);   // system mode
            if (unlikely(nt != nullptr) && addr != (Address)-1L && nt->code[i]) { commitCycle = MAX(commitCycle, ntStore(addr, nt->code[i], commitCycle)); continue; }   // (1.14.27)
            UopAccess ua(addr != (Address)-1L ? ue : nullptr, l1d, addr);
            const uint64_t resp = storeL1(addr, i, commitCycle);
            uint64_t respCycle = resp + l1d->getHitLatency();
            if (unlikely(ua.u != nullptr)) { uop_line::Rec q; q.op = uop_line::OP_SYN; ua.end(q, ue->dl, commitCycle, resp, respCycle); ue->add(q); }
            cRec.record(curCycle, commitCycle, respCycle);
            commitCycle = MAX(commitCycle, respCycle);
        }
        for (uint32_t i = 0; i < flushBuf.count; i++) {
            const Address fAddr = flushBuf.addrs[i];
            const Address lineAddr = l1d ? l1d->toLineAddr(fAddr) : (fAddr >> lineBits);
            pimidFlushHostLine(lineAddr, flushBuf.kinds[i], commitCycle, flushSid);
            cRec.record(curCycle, commitCycle, commitCycle + 1);
        }

        // Advance by at least 1 cycle per instruction
        lastCommitCycle = MAX(commitCycle, curCycle + bblInstrs);
        if (unlikely(ue != nullptr)) ue->op(uop_line::OP_SYN1, bblInstrs);

        // ADVANCE THE CORE CLOCK. The decoded-uop path advances curCycle inside
        // its scheduling loop; this synthetic path computed lastCommitCycle but
        // never applied it, so under QEMU (no decoded uops) curCycle stayed
        // frozen at ~0 and the core reported "cycles: 0" with nonzero instrs.
        // Applying it implements the stated 1-CPI + memory-latency model.
        /* (1.14.20) The decode cursor moves with the clock, as advance() and join() move it: an injected charge (a barrier's
         * latency) or a block run at 1 CPI leaves the front end where the clock leaves it, not behind it, so the
         * instruction-fetch latency of what the core runs next is not hidden by the charge. */
        decodeCycle += lastCommitCycle - curCycle;
        curCycle = lastCommitCycle;
        syntheticBbls++;
        syntheticInstrs += bblInstrs;   // 1.9.33: these are injected CYCLES, not instructions
    }

    instrs += bblInstrs;
        { /* 1.11.8 PG residency. 1.11.18: an INJECTED timing charge is a
           * WAIT (barrier/flush/launch), not retirement -- marking it
           * active credited the very windows power gating exists for as
           * busy, so a co-sim PE could never show idle residency.
           * 1.11.51 (L207): classify by the block being RETIRED. */
          if (!retiredBbl->synth) { uint64_t _ph = zinfo->numPhases;
              pgAct.touch(_ph); zinfo->pgres.anyCore.touch(_ph); zinfo->pgres.hostUnion.touch(_ph); } }
    mixAdd(retiredBbl);  // 1.11.10 measured mix; 1.11.51 (L207): the RETIRED block
    /* 1.11.47 (L203): soft-float on an FPU-less OOO element -- the same
     * charge simple/in-order/alu cores have carried since 1.11.11. Applied at
     * retire alongside the mix, as a serialising penalty: emulated FP is a
     * library call chain the OOO window cannot hide. (L207's known off-by-one
     * BBL attribution applies to this the same way it applies to the mix --
     * one finding, not two.) */
    if (!coreHasFpu_ && coreFpEmulCycles_ && retiredBbl->nFp) {
        /* (1.14.20) the decode cursor moves with the clock (see the synthetic block above): the emulation's instructions
         * are not hidden behind a front end the charge left behind */
        decodeCycle += (uint64_t)retiredBbl->nFp * coreFpEmulCycles_;
        curCycle += (uint64_t)retiredBbl->nFp * coreFpEmulCycles_;
        if (unlikely(urec != nullptr) && urec->on) urec->op(uop_line::OP_SHIFT, (uint32_t)(retiredBbl->nFp * coreFpEmulCycles_));
    }
    uops += bbl->uops - fusedRetired;   // (1.14.17) a fused pair retires one micro-op
    bbls++;
    approxInstrs += bbl->approxInstrs;

    // Env-gated visibility into the decoded OOO path (proves the improvement is
    // decode-driven, not a constant): dump the first few decoded BBLs' uop mix
    // and the cycles they advanced.
    if (unlikely(oooDebug) && bbl->uops > 0 && oooDebugBbls < 40) {
        oooDebugBbls++;
        info("[ooo-dbg %s] bbl@0x%lx instrs=%u uops=%u approx=%u loads=%u stores=%u "
             "curCycle=%lu", name.c_str(), (unsigned long)bblAddr, bblInstrs,
             bbl->uops, bbl->approxInstrs, loads, stores, (unsigned long)curCycle);
    }

#ifdef BBL_PROFILING
    if (approxInstrs) Decoder::profileBbl(bbl->bblIdx);
#endif

    loads = stores = 0;
    flushBuf.clear();
    if (swpf) swpf->n = swpf->idx = 0;
    if (unlikely(tlbNotes)) { memset(tlbLat, 0, sizeof(tlbLat)); tlbNotes = 0; }   // system mode


    /* Simulate frontend for branch pred + fetch of this BBL
     *
     * NOTE: We assume that the instruction length predecoder and the IQ are
     * weak enough that they can't hide any ifetch or bpred stalls. In fact,
     * predecoder stalls are incorporated in the decode stall component (see
     * decoder.cpp). So here, we compute fetchCycle, then use it to adjust
     * decodeCycle.
     */

    // Model fetch-decode delay (fixed, weak predec/IQ assumption)
    uint64_t fetchCycle = decodeCycle - (DECODE_STAGE - FETCH_STAGE);
    uint32_t lineSize = 1 << lineBits;

    // Simulate branch prediction
    /* 1.9.33: count the branch itself, not only the misses. branchPc != 0 is
     * exactly the core's own test for "this BBL ended in a branch", so this
     * adds a measured total without touching the predictor call or its
     * ordering -- predict() is still invoked identically. */
    if (branchPc) branches++;
    uop_line::Recorder* const uf = urec && urec->on ? urec : nullptr; uint8_t urEnd = 0;
    if (branchPc && !predictCond(branchPc, branchTaken)) {
        mispredBranches++; urEnd |= uop_line::F_COND;

        /* Simulate wrong-path fetches
         *
         * This is not for a latency reason, but sometimes it increases fetched
         * code footprint and L1I MPKI significantly. Also, we assume a perfect
         * BTB here: we always have the right address to missfetch on, and we
         * never need resteering.
         *
         * NOTE: Resteering due to BTB misses is done at the BAC unit, is
         * relatively rare, and carries an 8-cycle penalty, which should be
         * partially hidden if the branch is predicted correctly --- so we
         * don't simulate it.
         *
         * Since we don't have a BTB, we just assume the next branch is not
         * taken. With a typical branch mispred penalty of 17 cycles, we
         * typically fetch 3-4 lines in advance (16B/cycle). This sets a higher
         * limit, which can happen with branches that take a long time to
         * resolve (because e.g., they depend on a load). To set this upper
         * bound, assume a completely backpressured IQ (18 instrs), uop queue
         * (28 uops), IW (36 uops), and 16B instr length predecoder buffer. At
         * ~3.5 bytes/instr, 1.2 uops/instr, this is about 5 64-byte lines.
         *
         * PIMID 1.11.97: the bound is no longer that literal
         * (5*64/lineSize). It is derived: the bytes the front end fetches
         * during one mispredict penalty, penalty cycles x fetch bytes per
         * cycle, rounded up to whole lines (a partly-used line is still
         * fetched) -- both from the core record (ooo.mispredict_penalty_cycles
         * 17, ooo.fetch_width_bytes 16: ceil(272 / 64) = 5 lines, the old
         * count at 64 B). The early exit at lastCommitCycle is unchanged.
         *
         * PIMID 1.12.0: the same penalty is
         * now also the redirect's TOTAL cost (the fetchCycle placement after
         * this loop). The wrong-path depth and its early exit at the
         * branch's resolution (lastCommitCycle) are unchanged.
         */

        // info("Mispredicted branch, %ld %ld %ld | %ld %ld", decodeCycle, curCycle, lastCommitCycle,
        //         lastCommitCycle-decodeCycle, lastCommitCycle-curCycle);
        Address wrongPathAddr = branchTaken? branchNotTakenNpc : branchTakenNpc;
        uint64_t reqCycle = fetchCycle;
        const uint32_t wrongPathLines = (wrongPathBytes + lineSize - 1) / lineSize;
        for (uint32_t i = 0; i < wrongPathLines; i++) {
            Address fetchAddr = wrongPathAddr + lineSize*i;
            if (wrongPathXlate && !wrongPathXlate(fetchAddr, &fetchAddr)) break;   // system mode: see ooo_core.h
            UopAccess ua(uf, l1i, fetchAddr);
            one_line::fetching() = true; const uint64_t fetchResp = l1i->load(fetchAddr, curCycle); one_line::fetching() = false;
            if (unlikely(uf != nullptr)) { uop_line::Rec q; q.op = uop_line::OP_WPATH; ua.end(q, uf->il, curCycle, fetchResp, fetchResp); uf->add(q); }
            uint64_t fetchLat = fetchResp - curCycle;
            cRec.record(curCycle, curCycle, curCycle + fetchLat);
            ifetchChunks += lineSize / fetchBytesPerCycle;   // PIMID (1.12.71): a wrong-path line, read chunk by chunk
            uint64_t respCycle = reqCycle + fetchLat;
            if (respCycle > lastCommitCycle) {
                break;
            }
            // Model fetch throughput limit (1.11.97: the record's fetch width)
            reqCycle = respCycle + lineSize/fetchBytesPerCycle;
        }

        /* 1.12.0: resolution-bound
         * redirect whose TOTAL cost is the core record's penalty. Fetch
         * restarts redirectGap = penalty - R cycles after the branch
         * resolves, and the stage model adds its own R = 9-cycle refill
         * (REDIRECT_REFILL_CYCLES), so the first correct-path uop dispatches
         * no earlier than resolution + penalty (17 = 8 + 9 at the record
         * default). Through 1.11.x this was fetchCycle = lastCommitCycle, a
         * total cost of R alone. */
        fetchCycle = lastCommitCycle + redirectGap;
    }
    branchPc = 0;  // clear for next BBL

    // Indirect jmp/call/ret target misprediction (BTB/RAS miss, flagged by
    // ctrlFlow): charge the same front-end redirect a conditional mispredict
    // pays -- resolution-bound, the fetch restart placed redirectGap cycles
    // after the branch resolves, a TOTAL cost of the core record's penalty
    // (1.12.0, #50 (b); through 1.11.x the restart was at resolution, a cost
    // of the 9-cycle stage refill alone). Wrong-path ifetches are NOT
    // simulated for indirects (no plausible wrong-path stream worth modeling
    // for a first-target BTB).
    if (indirMispredPending) {
        indirMispredPending = false; urEnd |= uop_line::F_IND;
        fetchCycle = MAX(fetchCycle, lastCommitCycle + redirectGap);
    }

    if (unlikely(uf != nullptr)) uf->op(uop_line::OP_BEND, 0, urEnd);
    // Simulate current bbl ifetch
    Address endAddr = bblAddr + bblInfo->bytes;
    /* PIMID (1.12.71): the instruction-cache reads this block costs at the fetch
     * width: the aligned fetch-width chunks [bblAddr, endAddr) spans. */
    if (bblInfo->bytes > 0)
        ifetchChunks += (endAddr - 1) / fetchBytesPerCycle - bblAddr / fetchBytesPerCycle + 1;
    for (Address fetchAddr = bblAddr; fetchAddr < endAddr; fetchAddr += lineSize) {
        // The Nehalem frontend fetches instructions in 16-byte-wide accesses.
        // Do not model fetch throughput limit here, decoder-generated stalls already include it
        // We always call fetches with curCycle to avoid upsetting the weave
        // models (but we could move to a fetch-centric recorder to avoid this)
        UopAccess ua(uf, l1i, fetchAddr);
        one_line::fetching() = true; const uint64_t fetchResp = l1i->load(fetchAddr, curCycle); one_line::fetching() = false;
        if (unlikely(uf != nullptr)) { uop_line::Rec q; q.op = uop_line::OP_IFETCH; ua.end(q, uf->il, curCycle, fetchResp, fetchResp); uf->add(q); }
        uint64_t fetchLat = fetchResp - curCycle;
        cRec.record(curCycle, curCycle, curCycle + fetchLat);
        fetchCycle += fetchLat;
    }

    // If fetch rules, take into account delay between fetch and decode;
    // If decode rules, different BBLs make the decoders skip a cycle
    decodeCycle++;
    uint64_t minFetchDecCycle = fetchCycle + (DECODE_STAGE - FETCH_STAGE);
    if (minFetchDecCycle > decodeCycle) {
#ifdef OOO_STALL_STATS
        /* 1.12.0: the operands were reversed (upstream zsim) and the
         * difference underflowed inside this branch. Compiled out by default
         * (OOO_STALL_STATS, ooo_core.h). */
        profFetchStalls.inc(minFetchDecCycle - decodeCycle);
#endif
        decodeCycle = minFetchDecCycle;
    }
    if (unlikely(uf != nullptr)) uf->op(uop_line::OP_FEND);
}

// Timing simulation code
void OOOCore::join() {
    DEBUG_MSG("[%s] Joining, curCycle %ld phaseEnd %ld", name.c_str(), curCycle, phaseEndCycle);
    uint64_t targetCycle = cRec.notifyJoin(curCycle);
    if (targetCycle > curCycle) {
        // 1.9.2: window-safe bulk clock advance under thread-MPI rendezvous.
        // The parked-join path used to raw-jump curCycle=targetCycle assuming
        // an "empty pipeline". That assumption is false at the 1.6.3 weave-
        // quantum boundary: bfs's per-frontier-level collectives park the core
        // while long-latency NoC loads still sit in insWindow's unbounded
        // window (ubWin). A raw jump of 100K-1M+ cycles orphans those entries
        // behind curCycle; the next advancePos rebase then computes a negative
        // nextWinPos and trips ooo_core.h:226. longAdvance() drains the window
        // (retiring the in-flight uops) before jumping, and is byte-identical
        // to the old raw jump when the window is genuinely empty (occupancy==0).
        // Draining is bounded by the 1024-cycle window horizon, not the delta.
        if (pimidCommParked) {
            // (1.14.20) The decode cursor moves with the clock, as advance() moves it: a parked core resumes with its
            // front end at the clock it resumes at, not behind it (a cursor left behind hides the instruction-fetch
            // latency of everything the core runs after the wait).
            if (unlikely(urec != nullptr) && urec->on) urec->op(uop_line::OP_IDLE, targetCycle - curCycle, uop_line::F_FUSED);
            decodeCycle += targetCycle - curCycle;
            insWindow.longAdvance(curCycle, targetCycle);
        } else {
            const bool rec = unlikely(urec != nullptr) && urec->on && !urec->mute && !one_line::paying();
            if (rec) { urec->slept += targetCycle - curCycle; urec->mute = true; }
            advance(targetCycle);
            if (rec) urec->mute = false;
        }
    }
    phaseEndCycle = pimidDevClock ? pimidHostToDev(zinfo->globPhaseCycles + zinfo->phaseLength)   // (1.12.288): core.h; (1.14.0): exact
                                  : zinfo->globPhaseCycles + zinfo->phaseLength;
    // assert(targetCycle <= phaseEndCycle);
    DEBUG_MSG("[%s] Joined, curCycle %ld phaseEnd %ld", name.c_str(), curCycle, phaseEndCycle);
}

void OOOCore::leave() {
    DEBUG_MSG("[%s] Leaving, curCycle %ld phaseEnd %ld", name.c_str(), curCycle, phaseEndCycle);
    cRec.notifyLeave(curCycle);
}

void OOOCore::cutHoldWait(uint64_t t) {   /* (1.12.188), see core.h */
    if (t <= curCycle) return;
    const uint64_t skip = t - curCycle;
    advance(t);   // as syncToWaker
    cRec.pimidAddWait(skip);   // waiting, not unhalted
}

void OOOCore::heldPhase() {   /* (1.12.216), see core.h */
    cutHoldWait(phaseEndCycle + 1);
    phaseEndCycle = pimidDevClock ? pimidDevNext(phaseEndCycle) : phaseEndCycle + zinfo->phaseLength;   // (1.12.288): core.h; (1.14.0): exact
}

uint64_t OOOCore::uopMark() { return likely(urec == nullptr) || !urec->on ? ~0ull : urec->mark(curCycle); }
void OOOCore::uopWait(uint32_t core, uint64_t mark) {
    if (likely(urec == nullptr) || mark == ~0ull) return;
    if (drainPending_.load(std::memory_order_relaxed)) drainPipeline();   // a core that slept when the region began: its record starts before the wait
    if (urec->want) uopStart();
    uop_line::Recorder& u = *urec; if (!u.on) return;
    u.wOn = true; u.wCore = core; u.wMark = mark;
}
void OOOCore::uopJoin(const std::vector<std::pair<uint32_t, uint64_t>>& who, uint64_t own) {
    if (likely(urec == nullptr) || !urec->on || own == ~0ull) return;
    uop_line::Recorder& u = *urec; u.op(uop_line::OP_SYN0);
    for (const auto& w : who) if (w.second != ~0ull) u.join(w.first, w.second, own);
    u.mute = true;   // the clock's move that follows is what they stand for
}
void OOOCore::uopJoined() { if (unlikely(urec != nullptr)) urec->mute = false; }
struct UopWaitScope {   // the wait is in the record as such, not as cycles
    uop_line::Recorder* u = nullptr;
    UopWaitScope(uop_line::Recorder* r, uint64_t now, uint64_t to) { if (r && r->on && r->wOn) { r->wait(now, to); r->mute = true; u = r; } }
    ~UopWaitScope() { if (u) u->mute = false; }
};

uint64_t OOOCore::syncToWaker(uint64_t t) {   /* 1.12.21, see core.h */
    UopWaitScope ws(urec, curCycle, t);
    if (t <= curCycle) return 0;
    const uint64_t skip = t - curCycle;
    advance(t);   // as syncToLock: window and decode cursor move together
    cRec.pimidAddWait(skip);   // waiting, not unhalted (see core.h)
    clkWakeSyncCycles += skip; clkWakeSyncs++;
    return skip;
}

uint64_t OOOCore::syncToLock(uint64_t t) {   /* 1.12.18 (model the lock word), see core.h */
    UopWaitScope ws(urec, curCycle, t);
    if (t <= curCycle) return 0;
    const uint64_t skip = t - curCycle;
    advance(t);   // as addDelay: the whole core moves in lockstep; a jump past phaseEndCycle takes the barrier at the next BBL
    cRec.pimidAddWait(skip);   // 1.12.21: waiting, not unhalted (as the ALU PE)
    lockSyncCycles += skip; lockSyncs++;
    return skip;
}

/* System mode: the access at position i of the block (kind 0 loads, 1 stores) took a TLB miss; t = the cycle it could
 * otherwise start. Returns the cycle it starts. A second-level hit adds its latency; a page walk waits for a free page
 * walker, takes its latency when the leaf entry's line is in the L1D, and reads that line through the hierarchy. */
uint64_t OOOCore::tlbMissStart(uint32_t kind, uint32_t i, uint64_t t) {
    const uint32_t lat = tlbLat[kind][i];
    tlbLat[kind][i] = 0;
    if (!tlbIsWalk[kind][i]) return t + lat;
    uint32_t w = 0;
    if (tlbWalkers) {
        for (uint32_t k = 1; k < tlbWalkers; k++) if (tlbWalkerFree[k] < tlbWalkerFree[w]) w = k;
        if (tlbWalkerFree[w] > t) t = tlbWalkerFree[w];
    }
    uint64_t done = t + lat;
    const uint64_t pte = tlbPte[kind][i];
    if (pte) {
        const uint64_t hl = l1d->getHitLatency(), req = lat > hl ? done - hl : done;
        const uint64_t r = l1d->load(pte, req) + hl;
        cRec.record(curCycle, req, r);
        if (r > done) done = r;
    }
    if (tlbWalkers) tlbWalkerFree[w] = done;
    return done;
}

/* System mode: one line access of a REP string, drained at dc. It waits for a load- or store-queue entry; a line it
 * fetches waits for one of the string's fill slots and arrives no later than repPace after the string's previous
 * missing line; the queue entry and a ROB entry are held until the line arrives (a store's ROB entry until it
 * commits, when the core has a store buffer). With the REP throttle the access's DRAM records are marked. Returns its
 * completion. */
uint64_t OOOCore::repLineAccess(Address a, uint64_t dc, bool store) {
    const uint64_t q = store ? storeQueue.minAllocCycle() : loadQueue.minAllocCycle();
    if (q > dc) dc = q;
    const uint64_t rc0 = l1d->replaceCount();
    if (repThrottleMark) DramEpochReplay::repStringLine(true);
    uint64_t resp = store ? l1d->store(a, dc) : l1d->load(a, dc);
    if (repThrottleMark) DramEpochReplay::repStringLine(false);
    const uint64_t own = resp;   // the hierarchy's own response (the recorder's)
    if (l1d->replaceCount() != rc0 && resp > dc + l1d->getHitLatency()) {
        const uint64_t fb = repFills.minAllocCycle();
        if (fb > dc) resp += fb - dc;
        if (repPace) {
            const uint64_t pace = MAX(dc, repCursor) + repPace;
            if (resp > pace) resp = pace;
            repCursor = resp;
        }
        repFills.markLeave(resp);
    }
    const uint64_t r = resp + l1d->getHitLatency();
    cRec.record(curCycle, dc, MAX(r, own + l1d->getHitLatency()));
    if (store) {
        storeQueue.markRetire(r);
        rob.markRetire(storesDrainAfterRetire ? dc + 1 : r);
        if (r > lastStoreCommitCycle) lastStoreCommitCycle = r;
    } else {
        loadQueue.markRetire(r);
        rob.markRetire(r);
    }
    return r;
}

/* (1.14.27) One access of a streaming store, dispatched at dc; returns the cycle its bytes are in a write-combining
 * buffer (the store queue's entry leaves then). See NtStores. */
uint64_t OOOCore::ntStore(Address a, uint8_t code, uint64_t dc) {
    const uint32_t lsz = zinfo->lineSize;
    const uint32_t off = (uint32_t)(a & (lsz - 1)), n = std::min<uint32_t>(1u << (code & 0xf), lsz - off);
    const uint64_t whole = lsz >= 64 ? ~0ull : ((1ull << lsz) - 1);
    const Address line = a & ~(Address)(lsz - 1);
    CycleQueue<64>& bufs = fillBufferN ? fillBuffers : nt->own;
    nt->nStores++;
    uint32_t b = 0;
    while (b < nt->openN && nt->open[b].line != line) b++;
    if (b == nt->openN) {
        if (nt->openN == bufs.size()) ntClose(0, dc, 0);   // every buffer gathers a line: the oldest leaves
        b = nt->openN;
        nt->open[b] = NtStores::Buf{line, 0, MAX(dc, bufs.allocCycleAhead(b)), 0};
        nt->openN++;
    }
    NtStores::Buf& B = nt->open[b];
    const uint64_t done = MAX(dc, B.start) + l1d->getHitLatency();
    B.mask |= (n >= 64 ? ~0ull : ((1ull << n) - 1)) << off;
    B.last = MAX(B.last, done);
    if (B.mask == whole) ntClose(b, done, 0);
    return done;
}

/* The write-combining buffer b leaves: the line (or the bytes it holds) goes to memory around the caches. */
void OOOCore::ntClose(uint32_t b, uint64_t cycle, uint32_t why) {
    const NtStores::Buf B = nt->open[b];
    for (uint32_t i = b + 1; i < nt->openN; i++) nt->open[i - 1] = nt->open[i];
    nt->openN--;
    const uint32_t lsz = zinfo->lineSize;
    const bool full = B.mask == (lsz >= 64 ? ~0ull : ((1ull << lsz) - 1));
    const uint64_t at = MAX(cycle, B.last);
    const Address line = l1d->toLineAddr(B.line);
    const uint32_t sid = l1d->getSourceId();
    if (pimidDropHostLine(line, at, sid, full)) nt->nDropped++;
    cRec.record(curCycle, at, at + 1);   // a modified copy's writeback
    MESIState st = M;
    MemReq req = {line, PUTX, 0, &st, at, nullptr, M, sid, 0 /*no flags*/};
    DramEpochReplay::setHostStream(true);
    const uint64_t resp = l1d->writeAround(req);
    DramEpochReplay::setHostStream(false);
    cRec.record(curCycle, at, resp);
    (fillBufferN ? fillBuffers : nt->own).markLeave(resp);
    nt->lastDone = MAX(nt->lastDone, resp);
    if (full) nt->nFull++; else { nt->nPartial++; nt->nPartialWhy[why]++; }
}

/* Another access of the core touches a line that a write-combining buffer holds: the buffer leaves first. */
inline void OOOCore::ntTouch(Address a, uint64_t cycle) {
    const Address line = a & ~(Address)(zinfo->lineSize - 1);
    for (uint32_t b = 0; b < nt->openN; b++)
        if (nt->open[b].line == line) { ntClose(b, cycle, 2); return; }
}

void OOOCore::swPrefetch(Address a, uint64_t cycle) {
    const Address line = a & ~(Address)(zinfo->lineSize - 1);
    for (uint32_t i = 0; i < swpf->flyN; i++) if (swpf->fly[i].line == line) { swpf->nHere++; return; }
    if (nt && nt->openN) ntTouch(a, cycle);
    const uint64_t rc0 = l1d->replaceCount();
    const uint32_t tag = 0x80000000u | (++swpf->seq & 0x7FFFFFFFu);   // the replay's record of it carries the tag; the L2 prefetcher's start at 1
    FixedWait::cyc = 0;
    DramEpochReplay::setPrefetchTag(tag);
    uint64_t resp = l1d->prefetch(a, cycle);
    DramEpochReplay::setPrefetchTag(0);
    if (l1d->replaceCount() == rc0 || resp <= cycle + l1d->getHitLatency()) { swpf->nHere++; cRec.record(curCycle, cycle, cycle + 1); return; }
    swpf->nMiss++;
    if (fillBufferN) {
        const uint64_t fb = fillBuffers.minAllocCycle();
        if (fb > cycle) resp = FixedWait::shift(resp, fb - cycle);
        fillBuffers.markLeave(resp);
    }
    cRec.record(curCycle, cycle, resp + l1d->getHitLatency());
    if (swpf->flyN == 64) {   // the oldest one is not followed any more
        uint32_t o = 0;
        for (uint32_t i = 1; i < 64; i++) if ((int32_t)(swpf->fly[i].tag << 1) - (int32_t)(swpf->fly[o].tag << 1) < 0) o = i;
        DramEpochReplay::prefetchDropped(swpf->fly[o].tag, l1d->getSourceId());
        swpf->fly[o] = swpf->fly[--swpf->flyN];
    }
    swpf->fly[swpf->flyN++] = SwPrefetch::Ent{line, resp, cycle, tag};
}

/* An access of the core to a line it prefetched: the rest of the line's way is waited for. missed: the line has left the L1D again. */
uint64_t OOOCore::swPfUse(Address a, uint64_t cycle, uint64_t resp, bool missed, bool load) {
    const Address line = a & ~(Address)(zinfo->lineSize - 1);
    for (uint32_t i = 0; i < swpf->flyN; i++) {
        if (swpf->fly[i].line != line) continue;
        const SwPrefetch::Ent e = swpf->fly[i];
        swpf->fly[i] = swpf->fly[--swpf->flyN];
        if (missed) swpf->nEvicted++; else { swpf->nUsed++; if (e.resp > cycle) swpf->nLate++; }
        if (missed || !load) DramEpochReplay::prefetchDropped(e.tag, l1d->getSourceId());
        else DramEpochReplay::prefetchConsumed(e.tag, l1d->getSourceId(), cycle, e.resp, e.iss);   // settled against the replayed arrival
        return missed ? resp : MAX(resp, e.resp);
    }
    return resp;
}

/* (1.14.27) An ordinary store under store_read_skip: it arms the memory's question (StoreSkip::take) when the line below or
 * above was written in full, and notes the bytes it writes. */
uint64_t OOOCore::skipStore(Address a, uint8_t code, uint64_t cycle) {
    const uint32_t lsz = zinfo->lineSize, off = (uint32_t)(a & (lsz - 1));
    const uint64_t line = l1d->toLineAddr(a);
    if (code && (sk->full(line - 1) || sk->full(line + 1))) { sk->curLine = line; StoreSkip::cur() = sk; }
    const uint64_t resp = l1d->store(a, cycle);
    StoreSkip::cur() = nullptr;
    while (sk->claimed.size() > StoreSkip::kClaimed && !sk->order.empty()) {   // the oldest claimed line is not followed any more
        const std::pair<uint64_t, uint64_t> o = sk->order.front(); sk->order.pop_front();
        auto c = sk->claimed.find(o.first);
        if (c != sk->claimed.end() && c->second.seq == o.second) skipLate(o.first, cycle, 0);
    }
    if (sk->order.size() > 4 * StoreSkip::kClaimed) {   // forget the lines written in full meanwhile
        std::deque<std::pair<uint64_t, uint64_t>> k;
        for (const auto& o : sk->order) { auto c = sk->claimed.find(o.first); if (c != sk->claimed.end() && c->second.seq == o.second) k.push_back(o); }
        sk->order.swap(k);
    }
    if (!code) return resp;   // a store of unknown size (a string instruction's) fills no line
    const uint32_t size = 1u << (code - 1), n0 = std::min<uint32_t>(size, lsz - off);
    for (uint32_t part = 0; part < 2; part++) {   // a store that crosses a line's end writes bytes of two lines
        const uint32_t n = part ? std::min<uint32_t>(size - n0, lsz) : n0;
        if (!n) break;
        const uint64_t ln = line + part;
        StoreSkip::Ent* e = sk->find(ln);
        if (!e) {
            if (sk->openN < StoreSkip::kOpen) e = &sk->open[sk->openN++];
            else {
                e = &sk->open[0];
                for (uint32_t i = 1; i < sk->openN; i++) if (sk->open[i].ts < e->ts) e = &sk->open[i];
                if (e->mask != sk->whole && sk->claimed.count(e->line)) skipLate(e->line, cycle, 1);
            }
            *e = StoreSkip::Ent{ln, 0, 0};
        }
        e->mask |= (n >= 64 ? ~0ull : ((1ull << n) - 1)) << (part ? 0 : off);
        e->ts = ++sk->clock;
        if (e->mask == sk->whole && !sk->claimed.empty()) sk->claimed.erase(ln);
    }
    return resp;
}

/* A load of a claimed line: bytes the core has written are there, others come from memory. */
uint64_t OOOCore::skipLoad(Address a, uint64_t cycle, uint64_t resp) {
    if (sk->claimed.empty()) return resp;
    const uint64_t line = l1d->toLineAddr(a);
    if (!sk->claimed.count(line)) return resp;
    const StoreSkip::Ent* e = sk->find(line);
    if (e && ((e->mask >> (a & (zinfo->lineSize - 1))) & 1)) return resp;
    return MAX(resp, skipLate(line, cycle, 2));
}

uint64_t OOOCore::skipLate(uint64_t line, uint64_t cycle, uint32_t why) {
    const StoreSkip::Claim c = sk->claimed[line];
    sk->claimed.erase(line);
    sk->nLate[why]++;
    return c.mem->lateRead(c.local, cycle, l1d->getSourceId());
}

void pimidDumpStoreSkipSummary() {
    if (skAll().empty()) return;
    uint64_t r = 0, b = 0, s = 0, p = 0, x = 0, l[3] = {0, 0, 0}, o = 0;
    for (const StoreSkip* k : skAll()) { r += k->nRun; b += k->nBusy; s += k->nSkip; p += k->nSkipPf; x += k->nElse; o += k->claimed.size(); for (int i = 0; i < 3; i++) l[i] += k->nLate[i]; }
    info("Host stores that skip their line's read (store_read_skip: from_load %.3f, share %.3f): %llu memory reads for stores that continued a run of full lines, "
         "%llu of them with the memory at or above from_load, %llu left out (%llu of them L2 prefetches); late reads %llu (no room to follow the line %llu, given up before it was full %llu, "
         "read before it was full %llu); %llu claimed lines not full at the end; %llu reads of other lines during such a store",
         skAll()[0]->from, skAll()[0]->share, (unsigned long long)r, (unsigned long long)b, (unsigned long long)s, (unsigned long long)p,
         (unsigned long long)(l[0] + l[1] + l[2]), (unsigned long long)l[0], (unsigned long long)l[1], (unsigned long long)l[2], (unsigned long long)o, (unsigned long long)x);
}

void pimidDumpSwPrefetchSummary() {
    if (swPfAll().empty()) return;
    uint64_t x = 0, a = 0, h = 0, m = 0, u = 0, l = 0, e = 0;
    for (const SwPrefetch* s : swPfAll()) { x += s->nExec; a += s->nNoAddr; h += s->nHere; m += s->nMiss; u += s->nUsed; l += s->nLate; e += s->nEvicted; }
    info("Host software prefetches: %llu executed, %llu without a mapped address (dropped), %llu found their line in the L1D or on its way, %llu fetched it; "
         "of the fetched lines %llu were used (%llu before they had arrived), %llu had left the L1D again", (unsigned long long)x, (unsigned long long)a,
         (unsigned long long)h, (unsigned long long)m, (unsigned long long)u, (unsigned long long)l, (unsigned long long)e);
}

void pimidDumpNtStoreSummary() {
    if (ntAll().empty()) return;
    uint64_t s = 0, f = 0, p = 0, d = 0, o = 0, w[3] = {0, 0, 0};
    for (const NtStores* n : ntAll()) { s += n->nStores; f += n->nFull; p += n->nPartial; d += n->nDropped; o += n->openN; for (int i = 0; i < 3; i++) w[i] += n->nPartialWhy[i]; }
    info("Host streaming stores: %llu accesses, %llu whole lines and %llu partial lines written (%llu for want of a buffer, %llu at a fence or a locked instruction, "
         "%llu at another access to the line), %llu modified cached copies dropped, "
         "%llu lines still gathering at the end", (unsigned long long)s, (unsigned long long)f, (unsigned long long)p,
         (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[2],
         (unsigned long long)d, (unsigned long long)o);
}

void OOOCore::addDelay(uint32_t cycles) {   /* 1.11.97 */
    if (cycles == 0) return;
    advance(curCycle + cycles);
}

/* (1.14.59) addDelay moves the clock and the decode cursor only: what the core still waits for (registers, queues, lines on their way) keeps its time, so a
 * delay is lost as far as that lies ahead of the clock, and an access that waits for a late one started as if it had been in time. Here all of it moves. */
void OOOCore::settleDelay(uint32_t d) {
    if (!d) return;
    const uint64_t now = curCycle;
    insWindow.shift(curCycle, d); decodeCycle += d;
    for (uint32_t i = 0; i < MAX_REGISTERS; i++) if (regScoreboard[i] > now) regScoreboard[i] += d;
    rob.shift(now, d); loadQueue.shift(now, d); storeQueue.shift(now, d); fillBuffers.shift(now, d);
    uopQueue.shift(0, d);   // all of its times: they lie behind the clock, but hold back the decode cursor, which lies behind it too
    for (uint64_t& w : tlbWalkerFree) if (w > now) w += d;   // system mode: page walks and the line fills of a REP string on their way
    repFills.shift(now, d); if (repCursor > now) repCursor += d;
    if (regMiss) for (uint32_t i = 0; i < MAX_REGISTERS; i++) if (regMiss[i].done > now) regMiss[i].done += d;
    if (lastStoreCommitCycle > now) lastStoreCommitCycle += d;
    if (lastStoreAddrCommitCycle > now) lastStoreAddrCommitCycle += d;
    for (uint32_t i = 0; i < FWD_ENTRIES; i++) if (fwdArray[i].storeCycle > now) fwdArray[i].storeCycle += d;
    if (l1d) l1d->shiftPending(now, d);
    if (l1i) l1i->shiftPending(now, d);
    if (unlikely(urec != nullptr) && l1d) one_line::Table::get().settled(l1d->getSourceId(), now, d);
}

void OOOCore::cSimStart() {
    uint64_t targetCycle = cRec.cSimStart(curCycle);
    assert(targetCycle >= curCycle);
    if (targetCycle > curCycle) advance(targetCycle);
}

void OOOCore::cSimEnd() {
    uint64_t targetCycle = cRec.cSimEnd(curCycle);
    assert(targetCycle >= curCycle);
    if (targetCycle > curCycle) advance(targetCycle);
}

void OOOCore::advance(uint64_t targetCycle) {
    assert(targetCycle > curCycle);
    if (unlikely(urec != nullptr) && urec->on && !urec->mute && !one_line::paying()) { if (urec->slept) urec->slept += targetCycle - curCycle; else urec->op(uop_line::OP_IDLE, targetCycle - curCycle); }
    decodeCycle += targetCycle - curCycle;
    insWindow.longAdvance(curCycle, targetCycle);
    curCycleRFReads = 0;
    curCycleIssuedUops = 0;
    assert(targetCycle == curCycle);
    /* NOTE: Validation with weave mems shows that not advancing internal cycle
     * counters in e.g., the ROB does not change much; consider full-blown
     * rebases though if weave models fail to validate for some app.
     */
}

// Pin interface code

void OOOCore::LoadFunc(THREADID tid, ADDRINT addr) {static_cast<OOOCore*>(cores[tid])->load(addr);}
void OOOCore::StoreFunc(THREADID tid, ADDRINT addr) {static_cast<OOOCore*>(cores[tid])->store(addr);}
void OOOCore::FlushFunc(THREADID tid, ADDRINT addr, uint8_t kind) {
    OOOCore* core = static_cast<OOOCore*>(cores[tid]);
    if (kind == kSwPrefetchKind) { if (core->swpf && core->swpf->n < 256) core->swpf->addr[core->swpf->n++] = addr; return; }   // (1.14.27)
    if ((kind & 0xF0) == kStoreSizeKind) {   // (1.14.27): the size of the store just recorded
        if (core->sk && core->stores && core->stores <= 256) core->sk->code[core->stores - 1] = (uint8_t)(1 + (kind & 0xF));
        return;
    }
    if (kind & 0x80) {   // (1.14.27): the store just recorded is a streaming store's
        if (core->nt && core->stores && core->stores <= 256) core->nt->code[core->stores - 1] = kind;
        return;
    }
    uint32_t sid = core->l1d ? core->l1d->getSourceId() : 0;
    if (sid < MAX_THREADS) g_coreFlushBuf[sid].push(addr, kind);
}

void OOOCore::PredLoadFunc(THREADID tid, ADDRINT addr, BOOL pred) {
    OOOCore* core = static_cast<OOOCore*>(cores[tid]);
    if (pred) core->load(addr);
    else core->predFalseLoad();
}

void OOOCore::PredStoreFunc(THREADID tid, ADDRINT addr, BOOL pred) {
    OOOCore* core = static_cast<OOOCore*>(cores[tid]);
    if (pred) core->store(addr);
    else core->predFalseStore();
}

void OOOCore::BblFunc(THREADID tid, ADDRINT bblAddr, BblInfo* bblInfo) {
    OOOCore* core = static_cast<OOOCore*>(cores[tid]);
    core->bbl(bblAddr, bblInfo);

    while (core->curCycle > core->phaseEndCycle) {
        core->phaseEndCycle = core->pimidDevClock ? pimidDevNext(core->phaseEndCycle) : core->phaseEndCycle + zinfo->phaseLength;   // (1.12.288): core.h; (1.14.0): exact

        uint32_t cid = getCid(tid);
        // NOTE: TakeBarrier may take ownership of the core, and so it will be used by some other thread. If TakeBarrier context-switches us,
        // the *only* safe option is to return inmmediately after we detect this, or we can race and corrupt core state. However, the information
        // here is insufficient to do that, so we could wind up double-counting phases.
        uint32_t newCid = TakeBarrier(tid, cid);
        // NOTE: Upon further observation, we cannot race if newCid == cid, so this code should be enough.
        // It may happen that we had an intervening context-switch and we are now back to the same core.
        // This is fine, since the loop looks at core values directly and there are no locals involved,
        // so we should just advance as needed and move on.
        if (newCid != cid) break;  /*context-switch, we do not own this context anymore*/
        /* (1.12.188): held by the cut hold (core.h): the next barrier without running, the clock frozen */
        while (cid < MAX_THREADS && g_peCutHold[cid].load(std::memory_order_acquire)) {
            core->cutHoldWait(core->phaseEndCycle + 1);   // the held phase (past its end, as the loop above), booked as waiting (core.h)
            core->phaseEndCycle = core->pimidDevClock ? pimidDevNext(core->phaseEndCycle) : core->phaseEndCycle + zinfo->phaseLength;   // (1.12.288): core.h; (1.14.0): exact
            newCid = TakeBarrier(tid, cid);
            if (newCid != cid) break;
        }
        if (newCid != cid) break;
    }
}

/* Indirect control-flow resolution (kind >= CF_IND_JMP, see CtrlFlowKind).
 * target = the resolved actual target (next TB start); retAddr = the call's
 * fall-through address (calls only). A wrong prediction arms the same
 * front-end redirect a conditional mispredict pays, consumed in bbl(). */
void OOOCore::ctrlFlow(uint32_t kind, Address pc, Address target, Address retAddr) {
    if (ltage) ltage->other(pc);   // (1.14.27) jumps, calls and returns are in its history too
    switch (kind) {
        case CF_DIR_CALL:
            indirPred.push(retAddr);  /* direct call: target always predicted */
            break;
        case CF_IND_CALL:
            indirBranches++;
            if (!indirPred.indirect(pc, target)) { indirMispreds++; indirMispredPending = true; }
            indirPred.push(retAddr);
            break;
        case CF_IND_JMP:
            indirBranches++;
            if (!indirPred.indirect(pc, target)) { indirMispreds++; indirMispredPending = true; }
            break;
        case CF_RET:
            rasReturns++;
            if (!indirPred.ret(target)) { rasMispreds++; indirMispredPending = true; }
            break;
        default: break;
    }
}

void OOOCore::BranchFunc(THREADID tid, ADDRINT pc, BOOL taken, ADDRINT takenNpc, ADDRINT notTakenNpc) {
    OOOCore* core = static_cast<OOOCore*>(cores[tid]);
    // taken <= 1: classic conditional direction feed. taken >= 2: CtrlFlowKind
    // for indirect jmp/call/ret and direct-call RAS pushes (takenNpc carries
    // the resolved target, notTakenNpc the call fall-through address).
    if (taken <= CF_COND_T) core->branch(pc, taken, takenNpc, notTakenNpc);
    else core->ctrlFlow((uint32_t)taken, pc, takenNpc, notTakenNpc);
}


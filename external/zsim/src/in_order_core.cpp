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

#include "in_order_core.h"
#include <cstdlib>
#include "bithacks.h"
#include "decoder_simple.h"
#include "filter_cache.h"
#include "zsim.h"

#define DEBUG_MSG(args...)
//#define DEBUG_MSG(args...) info(args)

InOrderCore::InOrderCore(FilterCache* _l1i, FilterCache* _l1d, uint32_t _domain, g_string& _name,
                         uint32_t _issueWidth, uint32_t _mispredPenalty, uint32_t _resteerPenalty,
                         bool _staticNotTaken, const char* _isaProfile)
    : Core(_name), l1i(_l1i), l1d(_l1d), instrs(0), uops(0), bbls(0),
      curCycle(0), cRec(_domain, _name) {
    /* 1.11.44: the legacy IPC=1 NODECODE path is DELETED. Its
     * A/B purpose ended with the 1.4.x validation; releases are the baseline
     * now, and the path bred audit findings (E25: a year of structurally
     * inert mix/FP code). One core, one timing model. */
    // In-order superscalar issue width. Precedence (highest wins):
    //   1. PIMID_INORDER_WIDTH env var  (experimentation override)
    //   2. _issueWidth ctor arg         (YAML pim.pe.issue_width -> ZSim issueWidth)
    //   3. default 2 (dual-issue)
    // Clamped to [1, NUM_PORTS]; out-of-range values fall back to the default.
    issueWidth = (_issueWidth >= 1 && _issueWidth <= NUM_PORTS) ? _issueWidth : 2;
    const char* w = getenv("PIMID_INORDER_WIDTH");
    if (w) {
        int v = atoi(w);
        if (v >= 1 && v <= (int)NUM_PORTS) issueWidth = (uint32_t)v;
    }

    /* (1.14.16) the micro-op profile this core model executes: emitted by
     * PIMID from params/isa/<isa>.yaml. An empty key keeps the x86-64 table
     * (a zsim configuration built outside PIMID); the x86-64 decoder carries
     * its values inline and does not read the profile. The table is one per
     * core model and run, held outside the core object (isa_profile.h). */
    if (_isaProfile && _isaProfile[0]) {
        char perr[256];
        if (!isaprofile::inOrderModel().parse(_isaProfile, perr, sizeof(perr)))
            panic("isaProfile: %s (in-order core %s)", perr, _name.c_str());
    }

    prevBbl = nullptr;
    loads = stores = 0;
    for (uint32_t i = 0; i < MAX_REGISTERS; i++) { regScoreboard[i] = 0; regProducerClass[i] = 0; }
    for (uint32_t i = 0; i < NUM_PORTS; i++) portFreeCycle[i] = 0;
    memRespCycle = 0;
    slotsUsed = 0;
    slotCycle = 0;
    maxOutstanding = 0;

    decodedBbls = syntheticBbls = depStalls = issueStalls = 0;
    memMismatchLoads = memMismatchStores = 0;
    repDrainedLoads = repDrainedStores = 0;
    phaseEndCycle = 0;

    // Branch misprediction: front-end flush/refill bubbles.
    /* 1.11.97: the literal 7 is gone. Two penalties, passed in
     * from the zsim config (keys mispredPenalty / resteerPenalty, emitted by
     * PIMID from the core record params/core/default.yaml or the config's
     * core.in_order.* keys; derivations in the record):
     *   mispredPenalty  conditional direction mispredict, resolved at
     *                   execute (record 7 = ISSUE_STAGE, fetch-to-issue);
     *   resteerPenalty  BTB/RAS target resteer, decode depth (record 4 =
     *                   DECODE_STAGE).
     * Overridable via PIMID_INORDER_MISPRED_PENALTY (execute depth, as
     * before) and PIMID_INORDER_RESTEER_PENALTY (decode depth) for
     * sensitivity studies. The whole feed is disabled by
     * PIMID_INORDER_NOBRANCH=1 (plugin-side gate). */
    branchPc = 0;
    branchTaken = false;
    mispredPenalty = _mispredPenalty;
    resteerPenalty = _resteerPenalty;
    const char* mp = getenv("PIMID_INORDER_MISPRED_PENALTY");
    if (mp) {
        int v = atoi(mp);
        if (v >= 0 && v <= 1000) mispredPenalty = (uint32_t)v;
    }
    const char* rp = getenv("PIMID_INORDER_RESTEER_PENALTY");
    if (rp) {
        int v = atoi(rp);
        if (v >= 0 && v <= 1000) resteerPenalty = (uint32_t)v;
    }
    branches = mispredBranches = mispredStallCycles = 0;
    /* 1.12.1: branchPredictor "none" -- no prediction
     * structure, static not-taken (see bblAndRecord / ctrlFlow). */
    staticNotTaken = _staticNotTaken;
    takenBranches = 0;

    // Indirect control flow (BTB + RAS; IndirectPredictor default-constructs).
    indirMispredPend = false;
    indirBranches = indirMispreds = rasReturns = rasMispreds = 0;
    directResteerPend = false; directBranches = btbMisses = 0; branchTarget = 0;   // 1.11.98
}

uint64_t InOrderCore::pimidClkIn(uint64_t t) const { return pimidDevClock ? pimidHostToDev(t) : t; }   // (1.12.288), core.h
uint64_t InOrderCore::pimidClkOut(uint64_t c) const { return pimidDevClock ? pimidDevToHost(c) : c; }

uint64_t InOrderCore::getPhaseCycles() const {
    return pimidDevClock ? pimidDevPhaseCycles(curCycle) : curCycle % zinfo->phaseLength;   // (1.12.288): core.h; (1.14.0): exact
}

void InOrderCore::initStats(AggregateStat* parentStat) {
    AggregateStat* coreStat = new AggregateStat();
    coreStat->init(name.c_str(), "Core stats");
    // 1.11.18: pgActivePhases now emitted (ROI-relative) by mixInitStats.
    mixInitStats(coreStat);   // 1.11.10 measured instruction mix

    // Report cycles/instrs RELATIVE to the ROI baseline (roi_begin); roiBase* are
    // 0 until roi_begin, so non-ROI workloads are unaffected. cCycles (contention)
    // is left absolute as it is a diagnostic counter, not an ROI duration metric.
    auto x = [this]() {
        uint64_t c = cRec.getUnhaltedCycles(curCycle);
        c = (c > pimidPhantomWait) ? (c - pimidPhantomWait) : 0;   // 1.6.1 wall-free
        return (c > roiBaseCycle) ? (c - roiBaseCycle) : 0;
    };
    LambdaStat<decltype(x)>* cyclesStat = new LambdaStat<decltype(x)>(x);
    cyclesStat->init("cycles", "Simulated unhalted cycles");
    coreStat->append(cyclesStat);

    /* 1.11.17: ROI-rebased like the OOO core (1.11.9
     * blocker 3) -- this copy still reported absolute contention cycles
     * against ROI-windowed cycles/instrs. */
    auto y = [this]() {
        uint64_t c = cRec.getContentionCycles();
        return (c > roiBaseCCycles) ? (c - roiBaseCCycles) : 0;
    };
    LambdaStat<decltype(y)>* cCyclesStat = new LambdaStat<decltype(y)>(y);
    cCyclesStat->init("cCycles", "Cycles due to contention stalls");
    coreStat->append(cCyclesStat);

    auto z = [this]() -> uint64_t { return instrs - roiBaseInstrs; };
    LambdaStat<decltype(z)>* instrsStat = new LambdaStat<decltype(z)>(z);
    instrsStat->init("instrs", "Simulated instructions");
    coreStat->append(instrsStat);

    // In-order pipeline diagnostics (analogous to the OOO core).
    /* 1.9.33: ROI-windowed, matching instrs above. */
    auto zu = [this]() -> uint64_t { return uops - roiBaseUops; };
    LambdaStat<decltype(zu)>* uopsStat = new LambdaStat<decltype(zu)>(zu);
    uopsStat->init("uops", "Retired micro-ops");
    coreStat->append(uopsStat);
    auto zb = [this]() -> uint64_t { return bbls - roiBaseBbls; };
    LambdaStat<decltype(zb)>* bblsStat = new LambdaStat<decltype(zb)>(zb);
    bblsStat->init("bbls", "Basic blocks");
    coreStat->append(bblsStat);
    auto zfc = [this]() -> uint64_t { return ifetchChunks - roiBaseIfetchChunks; };   // PIMID (1.12.71)
    LambdaStat<decltype(zfc)>* ifetchChunksStat = new LambdaStat<decltype(zfc)>(zfc);
    ifetchChunksStat->init("ifetchChunks", "Instruction-cache reads at the fetch width (aligned fetch-width chunks fetched)");
    coreStat->append(ifetchChunksStat);
    ProxyStat* decodedBblsStat = new ProxyStat();
    decodedBblsStat->init("decodedBbls", "BBLs run through the decoded in-order scoreboard [whole run]", &decodedBbls);
    coreStat->append(decodedBblsStat);
    ProxyStat* syntheticBblsStat = new ProxyStat();
    syntheticBblsStat->init("syntheticBbls", "BBLs run through the synthetic 1-CPI fallback [whole run]", &syntheticBbls);
    coreStat->append(syntheticBblsStat);
    ProxyStat* depStallsStat = new ProxyStat();
    depStallsStat->init("depStalls", "Cycles lost to RAW dependency stalls [whole run]", &depStalls);
    coreStat->append(depStallsStat);
    ProxyStat* issueStallsStat = new ProxyStat();
    issueStallsStat->init("issueStalls", "Cycles lost to issue-width/port stalls [whole run]", &issueStalls);
    coreStat->append(issueStallsStat);
    ProxyStat* memMismatchLoadsStat = new ProxyStat();
    memMismatchLoadsStat->init("memMismatchLoads", "Decoded/runtime load-count divergences drained [whole run]", &memMismatchLoads);
    coreStat->append(memMismatchLoadsStat);
    ProxyStat* memMismatchStoresStat = new ProxyStat();
    memMismatchStoresStat->init("memMismatchStores", "Decoded/runtime store-count divergences drained [whole run]", &memMismatchStores);
    coreStat->append(memMismatchStoresStat);
    ProxyStat* repDrainedLoadsStat = new ProxyStat();
    repDrainedLoadsStat->init("repDrainedLoads", "Expected rep-string loads drained (block-copy model) [whole run]", &repDrainedLoads);
    coreStat->append(repDrainedLoadsStat);
    ProxyStat* repDrainedStoresStat = new ProxyStat();
    repDrainedStoresStat->init("repDrainedStores", "Expected rep-string stores drained (block-copy model) [whole run]", &repDrainedStores);
    coreStat->append(repDrainedStoresStat);
    auto zbr = [this]() -> uint64_t { return branches - roiBaseBranches; };
    LambdaStat<decltype(zbr)>* branchesStat = new LambdaStat<decltype(zbr)>(zbr);
    branchesStat->init("branches", "Resolved conditional branches fed to the predictor");
    coreStat->append(branchesStat);
    /* 1.12.1: taken conditional branches, both modes (ROI).
     * Under branchPredictor none every taken one is a static-not-taken
     * mispredict, so mispredBranches == takenBranches there. */
    auto ztk = [this]() -> uint64_t { return takenBranches - roiBaseTaken; };
    LambdaStat<decltype(ztk)>* takenBranchesStat = new LambdaStat<decltype(ztk)>(ztk);
    takenBranchesStat->init("takenBranches", "Resolved conditional branches that were taken");
    coreStat->append(takenBranchesStat);
    auto zm = [this]() -> uint64_t { return mispredBranches - roiBaseMispred; };
    LambdaStat<decltype(zm)>* mispredBranchesStat = new LambdaStat<decltype(zm)>(zm);
    mispredBranchesStat->init("mispredBranches", "Mispredicted branches");
    coreStat->append(mispredBranchesStat);
    ProxyStat* mispredStallCyclesStat = new ProxyStat();
    mispredStallCyclesStat->init("mispredStallCycles", "Cycles charged for mispredict flush/refill bubbles [whole run]", &mispredStallCycles);
    coreStat->append(mispredStallCyclesStat);
    ProxyStat* indirBranchesStat = new ProxyStat();
    indirBranchesStat->init("indirBranches", "Indirect jmp/call resolutions fed to the BTB [whole run]", &indirBranches);
    coreStat->append(indirBranchesStat);
    ProxyStat* indirMispredsStat = new ProxyStat();
    indirMispredsStat->init("indirMispreds", "Indirect jmp/call target mispredictions [whole run]", &indirMispreds);
    coreStat->append(indirMispredsStat);
    ProxyStat* rasReturnsStat = new ProxyStat();
    rasReturnsStat->init("rasReturns", "Returns resolved against the RAS [whole run]", &rasReturns);
    coreStat->append(rasReturnsStat);
    ProxyStat* rasMispredsStat = new ProxyStat();
    rasMispredsStat->init("rasMispreds", "Return-target mispredictions (RAS miss) [whole run]", &rasMispreds);
    coreStat->append(rasMispredsStat);
    /* 1.11.98: direct branches through the BTB. */
    ProxyStat* directBranchesStat = new ProxyStat();
    directBranchesStat->init("directBranches", "Taken direct branches (jcc taken, call rel) looked up in the BTB [whole run]", &directBranches);
    coreStat->append(directBranchesStat);
    ProxyStat* btbMissesStat = new ProxyStat();
    btbMissesStat->init("btbMisses", "Direct-branch BTB misses (decode-depth resteer unless the direction already mispredicted) [whole run]", &btbMisses);
    coreStat->append(btbMissesStat);
    /* 1.11.93 (F6): ROI-windowed twins of indirBranches/rasReturns -- the
     * BTB and RAS activity the power model prices. */
    auto zib = [this]() -> uint64_t { return indirBranches - roiBaseIndir; };
    LambdaStat<decltype(zib)>* roiIndirStat = new LambdaStat<decltype(zib)>(zib);
    roiIndirStat->init("roiIndirBranches", "Indirect jmp/call resolutions fed to the BTB (ROI)");
    coreStat->append(roiIndirStat);
    auto zrr = [this]() -> uint64_t { return rasReturns - roiBaseRas; };
    LambdaStat<decltype(zrr)>* roiRasStat = new LambdaStat<decltype(zrr)>(zrr);
    roiRasStat->init("roiRasReturns", "Returns resolved against the RAS (ROI)");
    coreStat->append(roiRasStat);
    auto zbm = [this]() -> uint64_t { return btbMisses - roiBaseBtbMiss; };
    LambdaStat<decltype(zbm)>* roiBtbMissStat = new LambdaStat<decltype(zbm)>(zbm);
    roiBtbMissStat->init("roiBtbMisses", "Direct-branch BTB misses (ROI)");
    coreStat->append(roiBtbMissStat);
    /* PIMID (1.12.32): the taken direct branches looked up in the BTB, ROI-windowed --
     * with roiIndirBranches, the BTB reads the power model prices for an in-order core. */
    auto zdb = [this]() -> uint64_t { return directBranches - roiBaseDirect; };
    LambdaStat<decltype(zdb)>* roiDirectStat = new LambdaStat<decltype(zdb)>(zdb);
    roiDirectStat->init("roiDirectBranches", "Taken direct branches (jcc taken, call rel) looked up in the BTB (ROI)");
    coreStat->append(roiDirectStat);
    /* 1.11.97 / 1.11.98: measured predictor table writes (one per update,
     * updates, BranchPredictorPAg::predict in ooo_core.h), ROI-windowed --
     * McPAT's level-1 / level-2 local predictor write counts. */
    auto zbh = [this]() -> uint64_t { return branchPred.histWrites - roiBaseBpHist; };
    LambdaStat<decltype(zbh)>* roiBpHistStat = new LambdaStat<decltype(zbh)>(zbh);
    roiBpHistStat->init("roiBpHistWrites", "Branch-history table writes, one per resolved branch (ROI)");
    coreStat->append(roiBpHistStat);
    auto zbp = [this]() -> uint64_t { return branchPred.phtWrites - roiBaseBpPht; };
    LambdaStat<decltype(zbp)>* roiBpPhtStat = new LambdaStat<decltype(zbp)>(zbp);
    roiBpPhtStat->init("roiBpPhtWrites", "Predictor counter-table writes, one per resolved branch (ROI)");
    coreStat->append(roiBpPhtStat);

    parentStat->append(coreStat);
}


void InOrderCore::contextSwitch(int32_t gid) {
    if (gid == -1) {
        // Do not simulate the lingering previous BBL across a context switch.
        prevBbl = nullptr;
        loads = stores = 0;
        branchPc = 0; branchTarget = 0;
        indirMispredPend = false;
        directResteerPend = false;   // 1.11.98
        drainPipeline();  // scheduler boundary: no overlap across a switch
        l1i->contextSwitch();
        l1d->contextSwitch();
    }
}

void InOrderCore::join() {
    DEBUG_MSG("[%s] Joining, curCycle %ld phaseEnd %ld", name.c_str(), curCycle, phaseEndCycle);
    drainPipeline();  // scheduler boundary: outstanding completions charge here
    curCycle = cRec.notifyJoin(curCycle);
    phaseEndCycle = pimidDevClock ? pimidHostToDev(zinfo->globPhaseCycles + zinfo->phaseLength)   // (1.12.288): core.h; (1.14.0): exact
                                  : zinfo->globPhaseCycles + zinfo->phaseLength;
    DEBUG_MSG("[%s] Joined, curCycle %ld phaseEnd %ld", name.c_str(), curCycle, phaseEndCycle);
}

void InOrderCore::leave() {
    drainPipeline();  // taper must cover all outstanding completions
    /* 1.11.97 (the weave assertion): the thread leaves no earlier
     * than its last memory response. memRespCycle is this core's serialization
     * cursor for the accesses threaded through the weave; when the last
     * response outran the issue cursor (a miss at a barrier), leaving at
     * curCycle handed the recorder a taper that ended BEFORE its previous
     * response, a negative delay the 32-bit postDelay wrapped to ~2^32. */
    if (memRespCycle > curCycle) curCycle = memRespCycle;
    cRec.notifyLeave(curCycle);
}

/* ---- Load/store address capture for the deferred decoded path ---- */

void InOrderCore::loadAndRecord(Address addr) {
    if (loads < 256) loadAddrs[loads] = addr;
    else accessOverflow(0, loads);
    loads++;
}

void InOrderCore::storeAndRecord(Address addr) {
    if (stores < 256) storeAddrs[stores] = addr;
    else accessOverflow(1, stores);
    stores++;
}

/* ---- Instruction fetch of the current BBL ---- */

inline void InOrderCore::ifetch(Address bblAddr, BblInfo* bblInfo) {
    Address endBblAddr = bblAddr + bblInfo->bytes;
    /* PIMID (1.12.71): the instruction-cache reads this block costs at the fetch
     * width: the aligned fetch-width chunks [bblAddr, endBblAddr) spans. */
    if (bblInfo->bytes > 0 && fetchChunkBytes > 0)
        ifetchChunks += (endBblAddr - 1) / fetchChunkBytes - bblAddr / fetchChunkBytes + 1;
    for (Address fetchAddr = bblAddr; fetchAddr < endBblAddr; fetchAddr += (1 << lineBits)) {
        // Recorder-safe issue point: the serialized CoreRecorder chain requires
        // each RECORDED access to start at/after the previous response, so the
        // cache call is made at MAX(curCycle, memRespCycle). The FRONT-END,
        // however, pays only the fetch LATENCY from its own clock (the I-port
        // is separate hardware; an L1I hit must not re-serialize the front-end
        // behind an outstanding trailing data miss -- same practice as the OOO
        // core's "always call fetches with curCycle" note).
        uint64_t startCycle = MAX(curCycle, memRespCycle);
        uint64_t resp = l1i->load(fetchAddr, startCycle);
        cRec.record(startCycle);
        memRespCycle = resp;
        uint64_t fetchLat = resp - startCycle;
        curCycle += fetchLat;  // fetch latency stalls the in-order front-end
        if (curCycle > maxOutstanding) maxOutstanding = curCycle;
    }
}

/* ---- Synthetic 1-CPI fallback (no decoded uops for this BBL) ---- */

inline void InOrderCore::simulateSyntheticBbl(BblInfo* bblInfo) {
    const uint32_t flushSid = (l1d && l1d->getSourceId() < MAX_THREADS) ? l1d->getSourceId() : 0;
    CoreFlushBuf& flushBuf = g_coreFlushBuf[flushSid];
    uint64_t commitCycle = curCycle + bblInfo->instrs;  // 1-CPI compute
    for (uint32_t i = 0; i < loads && i < 256; i++) {
        Address addr = loadAddrs[i];
        if (addr == (Address)-1L) continue;
        uint64_t startCycle = MAX(commitCycle, memRespCycle);
        uint64_t resp = l1d->load(addr, startCycle);
        cRec.record(startCycle);
        memRespCycle = resp;
        commitCycle = MAX(resp, startCycle + (uint64_t)l1d->getHitLatency());   // 1.11.97: the L1 hit latency on the synthetic path too
    }
    for (uint32_t i = 0; i < stores && i < 256; i++) {
        Address addr = storeAddrs[i];
        if (addr == (Address)-1L) continue;
        uint64_t startCycle = MAX(commitCycle, memRespCycle);
        uint64_t resp = l1d->store(addr, startCycle);
        cRec.record(startCycle);
        memRespCycle = resp;
        commitCycle = resp;
    }
    for (uint32_t i = 0; i < flushBuf.count; i++) {
        const Address fAddr = flushBuf.addrs[i];
        const Address lineAddr = l1d ? l1d->toLineAddr(fAddr) : (fAddr >> lineBits);
        uint64_t startCycle = MAX(commitCycle, memRespCycle);
        pimidFlushHostLine(lineAddr, flushBuf.kinds[i], startCycle, flushSid);
        cRec.record(startCycle);
    }
    if (commitCycle > curCycle) curCycle = commitCycle;
    syntheticBbls++;
}

/* ---- Real in-order scoreboard simulation of one BBL ---- */

inline void InOrderCore::simulateDecodedBbl(BblInfo* bblInfo) {
    DynBbl* db = &(bblInfo->oooBbl[0]);
    const isaprofile::Model& prof = isaprofile::inOrderModel();
    uint32_t nUops = db->uops;
    uint32_t loadIdx = 0, storeIdx = 0, flushIdx = 0;
    const uint32_t flushSid = (l1d && l1d->getSourceId() < MAX_THREADS) ? l1d->getSourceId() : 0;
    CoreFlushBuf& flushBuf = g_coreFlushBuf[flushSid];
    uint64_t lastDone = curCycle;

    regScoreboard[0] = 0;  // SB_NONE is always ready
    uint32_t fusedRetired = 0;   // (1.14.17) second halves that do not retire separately

    for (uint32_t i = 0; i < nUops; i++) {
        DynUop* uop = &(db->uop[i]);

        // (1.14.16) A profile micro-op takes its latency, ports and occupancy
        // from this core model's profile. A micro-op with pad 0 keeps its
        // inline values (a configuration that names no profile).
        const uint8_t pc = isaprofile::padClass(uop->pad);
        const bool profUop = (pc != 0);
        // (1.14.17) The x86-64 micro-op rules apply only where this model's
        // profile states them. A macro-fused Jcc is the second half of one
        // micro-op and takes neither an issue slot nor a port; a micro-fused
        // load+op keeps its port but not the front-end issue slot.
        const bool fusedMicro = profUop && (uop->fuse & FUSE_MICRO) && prof.microFusion;
        const bool fusedMacro = profUop && (uop->fuse & FUSE_MACRO) && prof.macroFusion;
        if (fusedMacro) { fusedRetired++; continue; }
        uint32_t mask = uop->portMask ? uop->portMask : 0x01u;
        uint16_t lat = uop->lat;
        uint8_t slots = 0;
        if (profUop) {
            mask = prof.ports[pc];
            lat = prof.lat[pc];
            slots = prof.slots[pc];
        }

        // --- RAW hazard: sources must be ready before issue (in-order stall) ---
        // (1.14.14) all three source slots; slot 2 is SB_NONE (0), always ready, when unused.
        // (1.14.16) An FMA's accumulator (source slot 2) may be forwarded
        // earlier than the full result latency; only that slot is adjusted.
        uint64_t r2Ready = regScoreboard[uop->rs[2]];
        if (profUop && isaprofile::padAcc(uop->pad)) {
            const uint8_t prodCls = regProducerClass[uop->rs[2]];
            if (prodCls && prof.acc[prodCls] > 0)
                r2Ready = isaprofile::accReady(r2Ready, (uint8_t)lat, prof.acc[pc]);
        }
        uint64_t srcReady = MAX(regScoreboard[uop->rs[0]],
                                MAX(regScoreboard[uop->rs[1]], r2Ready));
        uint64_t iss = curCycle;
        if (srcReady > iss) { depStalls += (srcReady - iss); iss = srcReady; }
        /* (1.14.20) LFENCE: nothing issues before every earlier micro-op has completed; the wait for their results
         * is a dependence stall. */
        if (unlikely(uop->fkind == isaprofile::FK_LFENCE) && maxOutstanding > iss) {
            depStalls += (maxOutstanding - iss); iss = maxOutstanding;
        }

        // --- Issue width: at most issueWidth independent uops per cycle.
        // slotsUsed counts uops issued at cycle slotCycle; slotCycle carries
        // across BBL boundaries so cross-BBL same-cycle issue is limited too.
        // (1.14.17) A micro-fused load+op's execution half does not take a
        // second front-end slot. ---
        if (!fusedMicro && iss == slotCycle && slotsUsed >= issueWidth) { iss++; issueStalls++; }

        // --- Functional-unit port contention (in-order: whole front-end waits)
        // (1.14.17) Visit the mask's set bits only; the lowest-numbered port
        // still wins a tie, so the rv64/aarch64 schedules are unchanged.
        uint64_t bestFree = (uint64_t)-1L; int bestPort = -1;
        const uint32_t portLimit = (NUM_PORTS >= 32) ? 0xffffffffu : ((1u << NUM_PORTS) - 1);
        for (uint32_t pm = mask & portLimit; pm; pm &= pm - 1) {
            const int p = __builtin_ffs((int)pm) - 1;
            if (portFreeCycle[p] < bestFree) { bestFree = portFreeCycle[p]; bestPort = p; }
        }
        if (bestPort < 0) { bestPort = 0; bestFree = portFreeCycle[0]; }
        if (bestFree > iss) { issueStalls += (bestFree - iss); iss = bestFree; }

        // Commit the issue at cycle `iss`.
        if (iss != slotCycle) { slotCycle = iss; slotsUsed = 0; }
        // 1 uop/cycle throughput on this port; a profiled non-pipelined unit
        // (integer or FP divide, square root) keeps its port for its occupancy.
        portFreeCycle[bestPort] = iss + 1 + (profUop ? slots : 0);
        if (!fusedMicro) slotsUsed++;
        curCycle = iss;  // in-order issue cursor advances monotonically

        // --- Execute / complete ---
        uint64_t done;
        if (uop->type == UOP_LOAD && unlikely(uop->fkind)) {
            done = iss;   // (1.14.27): a software prefetch; modelled on an out-of-order host core only
        } else if (uop->type == UOP_LOAD) {
            Address addr;
            if (loadIdx < loads) {
                /* (1.14.20) only the first 256 accesses of a block are recorded (loadAndRecord); one past them has no
                 * address, like an access the runtime did not deliver */
                if (likely(loadIdx < 256)) addr = loadAddrs[loadIdx];
                else { addr = (Address)-1L; memMismatchLoads++; }
                loadIdx++;
            }
            else { addr = (Address)-1L; memMismatchLoads++; }
            if (addr != (Address)-1L) {
                uint64_t startCycle = MAX(iss, memRespCycle);
                uint64_t resp = l1d->load(addr, startCycle);
                cRec.record(startCycle);
                memRespCycle = resp;
                /* 1.11.97: a filter-cache hit returns the
                 * line's availability, which for a resident line is the issue
                 * cycle itself -- zero load-use latency. The destination is
                 * ready no earlier than the L1's own access latency. */
                done = MAX(resp, startCycle + (uint64_t)l1d->getHitLatency());   // 1207D: the configured L1 latency (accLat is 0 on terminal caches)
            } else {
                done = iss;   // predicated / mismatched -> 0-cycle
            }
        } else if (uop->type == UOP_STORE && unlikely(uop->fkind)) {
            /* (1.14.27) CLFLUSH, CLFLUSHOPT, CLWB: pipeline cost kept; flush/clean host caches when an address arrived. */
            isaprofile::fenceCount(isaprofile::g_fenceCensus.executed[uop->fkind]);
            const uint64_t startCycle = MAX(iss, memRespCycle);
            if (flushIdx < flushBuf.count) {
                const Address fAddr = flushBuf.addrs[flushIdx++];
                const Address lineAddr = l1d ? l1d->toLineAddr(fAddr) : (fAddr >> lineBits);
                pimidFlushHostLine(lineAddr, uop->fkind, startCycle, flushSid);
                cRec.record(startCycle);
            } else {
                pimidWarnMissingFlushAddrOnce();
            }
            done = startCycle + lat + prof.fenceCycles[uop->fkind];
            memRespCycle = done;
        } else if (uop->type == UOP_STORE) {
            Address addr;
            if (storeIdx < stores) {
                if (likely(storeIdx < 256)) addr = storeAddrs[storeIdx];   // (1.14.20) as for loads
                else { addr = (Address)-1L; memMismatchStores++; }
                storeIdx++;
            }
            else { addr = (Address)-1L; memMismatchStores++; }
            if (addr != (Address)-1L) {
                uint64_t startCycle = MAX(iss, memRespCycle);
                uint64_t resp = l1d->store(addr, startCycle);
                cRec.record(startCycle);
                memRespCycle = resp;
                done = resp;
            } else {
                done = iss;
            }
        } else {
            // UOP_GENERAL / UOP_STORE_ADDR / UOP_FENCE: fixed FU latency
            // (the profile's for a profiled micro-op).
            done = iss + lat;
            if (unlikely(uop->fkind)) {
                /* (1.14.20) An explicit x86 fence or a microcoded state instruction; res is the profile's residual
                 * cost of the kind. The core has one in-order memory pipeline (each access starts after the
                 * previous response, memRespCycle): MFENCE and SFENCE complete once that pipeline is empty and
                 * later accesses start after them. LFENCE already waited for the earlier micro-ops at issue, and
                 * nothing issues after it until it has completed. XSAVE and XRSTOR hold the issue stage for the
                 * residual cost. */
                const uint8_t fk = uop->fkind;
                const uint64_t res = prof.fenceCycles[fk];
                isaprofile::fenceCount(isaprofile::g_fenceCensus.executed[fk]);
                if (fk == isaprofile::FK_LFENCE) {
                    done = iss + lat + res;
                    curCycle = done;
                } else if (fk == isaprofile::FK_MFENCE || fk == isaprofile::FK_SFENCE) {
                    done = MAX(iss + lat, memRespCycle) + res;
                    memRespCycle = done;
                } else {
                    curCycle = iss + res;
                }
            }
        }

        // --- Scoreboard: destination registers become ready at `done` ---
        if (uop->rd[0]) { regScoreboard[uop->rd[0]] = done; if (profUop) regProducerClass[uop->rd[0]] = pc; }
        if (uop->rd[1]) { regScoreboard[uop->rd[1]] = done; if (profUop) regProducerClass[uop->rd[1]] = pc; }
        if (done > lastDone) lastDone = done;
        if (done > maxOutstanding) maxOutstanding = done;
    }

    // Drain any runtime memory accesses not consumed by the decoded uop stream.
    // Two populations, counted separately (same convention as the OOO core):
    //  - EXPECTED rep-string traffic (db->repInstrs > 0): rep movs/stos have
    //    dynamic iteration counts, so their per-iteration accesses are left to
    //    this serial drain (block-copy cost model) -> repDrained{Loads,Stores};
    //  - true decode/runtime divergences -> memMismatch{Loads,Stores}.
    // Either way they go through the cache so DRAM/NoC traffic stays accounted.
    bool repBbl = (db->repInstrs > 0);
    while (loadIdx < loads) {
        const Address a = likely(loadIdx < 256) ? loadAddrs[loadIdx] : (Address)-1L;   // (1.14.20) past 256: no address
        loadIdx++;
        if (repBbl) repDrainedLoads++; else memMismatchLoads++;
        if (a != (Address)-1L) {
            uint64_t startCycle = MAX(lastDone, memRespCycle);
            uint64_t resp = l1d->load(a, startCycle);
            cRec.record(startCycle);
            memRespCycle = resp;
            if (resp > lastDone) lastDone = resp;
        }
    }
    while (storeIdx < stores) {
        const Address a = likely(storeIdx < 256) ? storeAddrs[storeIdx] : (Address)-1L;   // (1.14.20)
        storeIdx++;
        if (repBbl) repDrainedStores++; else memMismatchStores++;
        if (a != (Address)-1L) {
            uint64_t startCycle = MAX(lastDone, memRespCycle);
            uint64_t resp = l1d->store(a, startCycle);
            cRec.record(startCycle);
            memRespCycle = resp;
            if (resp > lastDone) lastDone = resp;
        }
    }
    while (flushIdx < flushBuf.count) {
        const Address fAddr = flushBuf.addrs[flushIdx];
        const Address lineAddr = l1d ? l1d->toLineAddr(fAddr) : (fAddr >> lineBits);
        uint64_t startCycle = MAX(lastDone, memRespCycle);
        pimidFlushHostLine(lineAddr, flushBuf.kinds[flushIdx], startCycle, flushSid);
        cRec.record(startCycle);
        flushIdx++;
    }

    // NO end-of-BBL drain: the scoreboard (register ready cycles, port free
    // cycles, issue slot cursor) carries across BBL boundaries, so a trailing
    // load overlaps with independent work in the next block -- still strictly
    // in program order (only true dependencies and issue/port limits stall).
    // Drained accesses (rep/mismatch) fold into maxOutstanding so flush and
    // scheduler-boundary drains still cover them.
    if (lastDone > maxOutstanding) maxOutstanding = lastDone;
    uops += nUops - fusedRetired;   // (1.14.17) a fused pair retires one micro-op
    decodedBbls++;
}

/* ---- BBL entry point ---- */

void InOrderCore::bblAndRecord(Address bblAddr, BblInfo* bblInfo) {
    if (unlikely(g_ffPreRoi)) {   // (1.13.3) the pre-ROI fast phase (core.h): g_ffCpi cycles per instruction, nothing simulated
        instrs += bblInfo->instrs; bbls++;
        curCycle += (uint64_t)bblInfo->instrs * g_ffCpi;   // the issue cursor, as addDelay
        prevBbl = nullptr;   // the region's first block starts the pipeline, as after a join
        loads = stores = 0;
        if (l1d && l1d->getSourceId() < MAX_THREADS) g_coreFlushBuf[l1d->getSourceId()].clear();
        branchPc = 0;
        indirMispredPend = false;
        return;
    }
    if (unlikely(coldEmptyPending_.load(std::memory_order_relaxed))) coldEmpty();   // (1.14.20) the region's cold start: the pipeline empty at this cycle

    // Deferred decoded path: simulate the PREVIOUS BBL now that its memory
    // addresses have all been buffered (mem_cb fires between BBL callbacks).
    if (!prevBbl) {
        prevBbl = bblInfo;
        loads = stores = 0;
        if (l1d && l1d->getSourceId() < MAX_THREADS) g_coreFlushBuf[l1d->getSourceId()].clear();
        branchPc = 0;  // any pending branch belongs to a BBL we never simulated
        indirMispredPend = false;
        return;
    }

    BblInfo* sim = prevBbl;
    prevBbl = bblInfo;

    instrs += sim->instrs;
    /* 1.11.8 PG residency; 1.11.18: the SIMULATED block decides (deferred
     * path), and an injected charge is a wait, not retirement. */
    if (!sim->synth) { uint64_t _ph = zinfo->numPhases;
        pgAct.touch(_ph); zinfo->pgres.anyCore.touch(_ph); zinfo->pgres.hostUnion.touch(_ph); }
    /* 1.11.16 (verification audit): count the mix and charge soft-float for
     * the BBL being SIMULATED (sim = the deferred previous BBL), not the one
     * just arriving -- instrs and the census were offset by one basic block
     * (the exact counter pair the deficit guard compares), and the FP charge
     * landed for a block whose execution had not been simulated yet. */
    mixAdd(sim);  // 1.11.10 measured instruction mix
    if (!coreHasFpu_ && coreFpEmulCycles_ &&
        sim->nFp) {   // 1.11.11: soft-float on an FPU-less element
        curCycle += (uint64_t)sim->nFp * coreFpEmulCycles_;
    }
    bbls++;

    if (sim->oooBbl[0].uops > 0) {
        simulateDecodedBbl(sim);
    } else {
        simulateSyntheticBbl(sim);
    }

    // Branch misprediction: the plugin delivered (right before this bblPtr) the
    // resolved direction of the conditional branch TERMINATING `sim`. Query and
    // update the predictor; on a mispredict, charge the front-end flush/refill
    // bubble. In-order cores resolve the branch at execute, so the redirect
    // lands after the BBL drains (curCycle is at last completion here).
    if (branchPc && staticNotTaken) {
        /* 1.12.1: branchPredictor none. Fetch continued at the
         * fall-through, so a NOT-taken jcc costs nothing; a TAKEN one is
         * known only when it executes -- the execute-depth flush/refill, the
         * same drain + mispredPenalty a PAg direction mispredict pays. No
         * predictor is read or trained and no BTB is looked up. */
        branches++;
        if (branchTaken) {
            takenBranches++;
            mispredBranches++;
            mispredStallCycles += mispredPenalty;
            drainPipeline();
            curCycle += mispredPenalty;
            directResteerPend = false;   // subsumed by the execute-depth flush, as below
        }
        branchPc = 0; branchTarget = 0;
    } else if (branchPc) {
        branches++;
        if (branchTaken) takenBranches++;   // 1.12.1: diagnostic only
        const bool dirOk = branchPred.predict(branchPc, branchTaken);
        /* 1.11.98: a TAKEN direct branch also needs its
         * target from the BTB at fetch. The lookup trains the BTB either way;
         * a miss is charged the decode-depth resteer ONLY when the direction
         * was predicted right -- a direction mispredict already flushes and
         * refills at execute depth, which subsumes the shorter resteer. */
        if (branchTaken && branchTarget) {
            directBranches++;
            const bool btbHit = indirPred.indirect(branchPc, branchTarget);
            if (!btbHit) { btbMisses++; if (dirOk) directResteerPend = true; }
        }
        if (!dirOk) {
            mispredBranches++;
            mispredStallCycles += mispredPenalty;
            // A mispredict FLUSHES the front-end: the redirect cannot begin
            // until the outstanding work (incl. whatever resolved the branch)
            // completes, so this boundary DRAINS. Correctly-predicted and
            // fall-through boundaries do not (cross-BBL overlap flows on).
            drainPipeline();
            curCycle += mispredPenalty;
            directResteerPend = false;   // subsumed by the execute-depth flush
        }
        branchPc = 0; branchTarget = 0;
    }

    // Indirect jmp/call/ret target misprediction (BTB/RAS miss, armed by
    // ctrlFlow for the terminator of `sim`): same flush semantics as a
    // conditional mispredict, but the DECODE-depth bubble (1.11.97, R2313
    // (b): resteerPenalty; through 1.11.96 the execute-depth mispredPenalty).
    /* 1.11.98: an indirect jmp/call/ret target is known only
     * when the branch EXECUTES, so its miss is the execute-depth flush/refill
     * bubble (1.11.97 charged the decode-depth resteer here). */
    if (indirMispredPend) {
        indirMispredPend = false;
        directResteerPend = false;
        mispredStallCycles += mispredPenalty;
        drainPipeline();
        curCycle += mispredPenalty;
    }
    /* A direct branch (taken jcc, call rel) whose target the BTB did not have:
     * the decoder computes the target and redirects fetch -- the DECODE-depth
     * resteer bubble (the resteerPenalty of R2313 (b)). */
    if (directResteerPend) {
        directResteerPend = false;
        mispredStallCycles += resteerPenalty;
        drainPipeline();
        curCycle += resteerPenalty;
    }

    loads = stores = 0;
    if (l1d && l1d->getSourceId() < MAX_THREADS) g_coreFlushBuf[l1d->getSourceId()].clear();

    // Fetch the current BBL's instructions (models L1I traffic + stalls).
    ifetch(bblAddr, bblInfo);
}


void InOrderCore::heldPhase() {   /* (1.12.216), see core.h */
    cutHoldWait(phaseEndCycle + 1);
    phaseEndCycle = pimidDevClock ? pimidDevNext(phaseEndCycle) : phaseEndCycle + zinfo->phaseLength;   // (1.12.288): core.h; (1.14.0): exact
}

InstrFuncPtrs InOrderCore::GetFuncPtrs() {
    return {LoadAndRecordFunc, StoreAndRecordFunc, BblAndRecordFunc, BranchFunc, PredLoadAndRecordFunc, PredStoreAndRecordFunc, FPTR_ANALYSIS, FlushFunc};
}

void InOrderCore::LoadAndRecordFunc(THREADID tid, ADDRINT addr) {
    static_cast<InOrderCore*>(cores[tid])->loadAndRecord(addr);
}

void InOrderCore::StoreAndRecordFunc(THREADID tid, ADDRINT addr) {
    static_cast<InOrderCore*>(cores[tid])->storeAndRecord(addr);
}

void InOrderCore::FlushFunc(THREADID tid, ADDRINT addr, uint8_t kind) {
    if (kind == kSwPrefetchKind) return;
    if ((kind & 0xF0) == 0x60) return;   // (1.14.27): a store's size (OOOCore, store_read_skip)
    if (kind & 0x80) return;   // (1.14.27): a streaming store's mark (OOOCore): priced as an ordinary store here
    InOrderCore* core = static_cast<InOrderCore*>(cores[tid]);
    uint32_t sid = core->l1d ? core->l1d->getSourceId() : 0;
    if (sid < MAX_THREADS) g_coreFlushBuf[sid].push(addr, kind);
}

void InOrderCore::BblAndRecordFunc(THREADID tid, ADDRINT bblAddr, BblInfo* bblInfo) {
    InOrderCore* core = static_cast<InOrderCore*>(cores[tid]);
    core->bblAndRecord(bblAddr, bblInfo);

    while (core->curCycle > core->phaseEndCycle) {
        core->phaseEndCycle = core->pimidDevClock ? pimidDevNext(core->phaseEndCycle) : core->phaseEndCycle + zinfo->phaseLength;   // (1.12.288): core.h; (1.14.0): exact
        uint32_t cid = getCid(tid);
        uint32_t newCid = TakeBarrier(tid, cid);
        if (newCid != cid) break; /*context-switch*/
        /* (1.12.188): held by the cut hold (core.h): the next barrier without running, the clock frozen */
        while (cid < MAX_THREADS && g_peCutHold[cid].load(std::memory_order_acquire)) {
            core->cutHoldWait(core->phaseEndCycle + 1);   // the held phase (past its end, as the loop above), booked as waiting (core.h)
            core->phaseEndCycle = core->pimidDevClock ? pimidDevNext(core->phaseEndCycle) : core->phaseEndCycle + zinfo->phaseLength;   // (1.12.288): core.h; (1.14.0): exact
            newCid = TakeBarrier(tid, cid);
            if (newCid != cid) break;
        }
        if (newCid != cid) break; /*context-switch*/
    }
}

void InOrderCore::PredLoadAndRecordFunc(THREADID tid, ADDRINT addr, BOOL pred) {
    if (pred) static_cast<InOrderCore*>(cores[tid])->loadAndRecord(addr);
}

void InOrderCore::PredStoreAndRecordFunc(THREADID tid, ADDRINT addr, BOOL pred) {
    if (pred) static_cast<InOrderCore*>(cores[tid])->storeAndRecord(addr);
}

/* ---- Branch feed (plugin calls this right before bblPtr; see plugin gate) ---- */

void InOrderCore::branch(Address pc, bool taken, Address takenTarget) {
    branchPc = pc;
    branchTaken = taken;
    branchTarget = takenTarget;   // 1.11.98: the BTB lookup for a taken direct branch
}

/* Indirect control-flow resolution (kind >= CF_IND_JMP, see CtrlFlowKind in
 * ooo_core.h). target = resolved actual target (next TB start); retAddr = the
 * call's fall-through (calls only). Wrong prediction arms the resteerPenalty
 * bubble (decode depth, 1.11.97; was mispredPenalty) consumed after the
 * terminator's BBL is simulated. */
void InOrderCore::ctrlFlow(uint32_t kind, Address pc, Address target, Address retAddr) {
    if (staticNotTaken) {
        /* 1.12.1: branchPredictor none -- no BTB and no RAS,
         * so nothing is looked up, trained, pushed or popped. A direct call
         * or jmp has its target computed by the decoder: the DECODE-depth
         * resteer (resteerPenalty), counted in directBranches. An indirect
         * jmp/call or a return is known only at EXECUTE: the execute-depth
         * bubble (mispredPenalty), counted as a mispredict of its kind. */
        switch (kind) {
            case CF_DIR_CALL:
            case CF_DIR_JMP:
                directBranches++;
                directResteerPend = true;
                break;
            case CF_IND_CALL:
            case CF_IND_JMP:
                indirBranches++;
                indirMispreds++;
                indirMispredPend = true;
                break;
            case CF_RET:
                rasReturns++;
                rasMispreds++;
                indirMispredPend = true;
                break;
            default: break;
        }
        return;
    }
    switch (kind) {
        case CF_DIR_CALL:
            /* 1.11.98: a direct call's target is in the
             * instruction, computed at decode -- fetch needs the BTB to follow
             * it earlier; a BTB miss resteers at decode depth. */
            directBranches++;
            if (!indirPred.indirect(pc, target)) { btbMisses++; directResteerPend = true; }
            indirPred.push(retAddr);
            break;
        case CF_IND_CALL:
            indirBranches++;
            if (!indirPred.indirect(pc, target)) { indirMispreds++; indirMispredPend = true; }
            indirPred.push(retAddr);
            break;
        case CF_IND_JMP:
            indirBranches++;
            if (!indirPred.indirect(pc, target)) { indirMispreds++; indirMispredPend = true; }
            break;
        case CF_RET:
            rasReturns++;
            if (!indirPred.ret(target)) { rasMispreds++; indirMispredPend = true; }
            break;
        case CF_DIR_JMP:
            /* 1.12.1: fed since 1.12.1 for the predictor-less mode; under pag
             * a direct jmp stays free, as it has always been (no BTB lookup,
             * no resteer -- adjacent finding F1 of the plan). */
            break;
        default: break;
    }
}

void InOrderCore::BranchFunc(THREADID tid, ADDRINT pc, BOOL taken, ADDRINT takenNpc, ADDRINT notTakenNpc) {
    InOrderCore* core = static_cast<InOrderCore*>(cores[tid]);
    // taken <= 1: conditional direction feed (wrong-path fetches not modeled).
    // taken >= 2: CtrlFlowKind for indirect jmp/call/ret and direct-call RAS
    // pushes (takenNpc = resolved target, notTakenNpc = call fall-through).
    if (taken <= CF_COND_T) core->branch(pc, taken != 0, takenNpc);   // 1.11.98: + the taken target
    else core->ctrlFlow((uint32_t)taken, pc, takenNpc, notTakenNpc);
}

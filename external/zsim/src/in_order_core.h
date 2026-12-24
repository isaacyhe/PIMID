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

#ifndef IN_ORDER_CORE_H_
#define IN_ORDER_CORE_H_

#include "core.h"
#include "core_recorder.h"
#include "event_recorder.h"
#include "memory_hierarchy.h"
#include "ooo_core.h"  /* BranchPredictorPAg -- same predictor structure as OOOCore */
#include "pad.h"
#include "isa_profile.h"

class FilterCache;

/* Genuine in-order pipeline PE core.
 *
 * Historically this core modeled IPC=1 (curCycle += bblInstrs) plus blocking
 * memory latency and a CoreRecorder weave for cross-PE contention -- which made
 * it numerically identical to SimpleCore whenever there was no contention
 * ("in-order in name only"). This version consumes the same x86-decoded DynUop
 * stream the OOO core uses (BblInfo->oooBbl, populated by the plugin's
 * x86_decoder.h when an in-order OR out-of-order core is present) and runs a
 * real in-order scoreboard:
 *
 *   - uops issue in STRICT PROGRAM ORDER (the defining in-order property);
 *   - a per-physical-register ready-cycle scoreboard stalls issue on RAW
 *     hazards (a uop cannot issue until its source registers are ready);
 *   - up to issueWidth INDEPENDENT uops may issue in one cycle, but the
 *     front-end STOPS at the first uop that cannot issue (no reordering);
 *   - functional-unit port contention is modeled from the decoder port masks;
 *   - loads/stores go through the l1d cache path; a load's destination-register
 *     readiness is gated on the returned latency (load-use stall), and memory
 *     accesses are serialized (blocking L1) which also preserves the
 *     CoreRecorder weave invariant;
 *   - scoreboard state (register ready cycles, port free cycles, issue slot
 *     cursor) CARRIES ACROSS BBL boundaries: a trailing load's completion only
 *     stalls uops that actually depend on it, so independent work in the next
 *     basic block overlaps with it (an in-order front-end flows across basic
 *     blocks; only true dependencies and issue/port limits stall). The pipeline
 *     IS drained (curCycle advanced to the newest outstanding completion) at
 *     points where the overlap is not architecturally meaningful: a branch
 *     MISPREDICT (the flush empties the front-end; correctly-predicted and
 *     fall-through boundaries do NOT drain), and scheduler boundaries --
 *     join/leave, the bound->weave transitions (cSimStart/cSimEnd, so the
 *     CoreRecorder taper covers all outstanding latency), and contextSwitch.
 *
 * The CoreRecorder cross-PE contention weave is layered on top unchanged.
 *
 * NOTE on hit-under-miss (non-blocking L1): intentionally NOT modeled. The
 * CoreRecorder event chain requires each recorded access to start at or after
 * the previous response (CoreRecorder::recordAccess asserts
 * startCycle >= prevRespCycle and links events serially), and FilterCache has
 * no side-effect-free probe to know whether an access hits before issuing it,
 * so a second access cannot be safely started under an outstanding miss.
 * Supporting it would need an OOOCoreRecorder-style multi-outstanding weave
 * recorder. Memory therefore stays serialized via memRespCycle.
 *
 * (1.11.44: the PIMID_INORDER_NODECODE legacy IPC=1 escape hatch is DELETED
 * -- its A/B purpose ended with the 1.4.x validation and it bred audit
 * findings. The line below is retained for history only.)
 * Historical: PIMID_INORDER_NODECODE=1 restored the exact legacy IPC=1
 * immediate-processing path (byte-identical A/B baseline). A BBL with no decoded
 * uops falls back to a per-BBL synthetic 1-CPI path that still drains buffered
 * loads/stores through the cache so memory/NoC traffic never desyncs.
 *
 * Branch mispredictions: the plugin resolves each TB-terminating conditional
 * branch's real direction (from the next TB's address) and feeds it via
 * BranchFunc, exactly as for the OOO core. The in-order core runs the SAME
 * BranchPredictorPAg<11,18,14> predictor as OOOCore; on a mispredict it charges
 * a fixed front-end flush/refill bubble. 1.11.97: two bubbles,
 * both from the core record (params/core/default.yaml, derivations there):
 * a conditional direction mispredict charges the EXECUTE-depth
 * mispredPenalty (record 7 = ISSUE_STAGE, the fetch-to-issue refill); a
 * BTB/RAS target resteer charges the DECODE-depth resteerPenalty (record
 * 4 = DECODE_STAGE). Overridable via PIMID_INORDER_MISPRED_PENALTY and
 * PIMID_INORDER_RESTEER_PENALTY; disable the whole feed with
 * PIMID_INORDER_NOBRANCH=1 (mirrors PIMID_OOO_NOBRANCH).
 *
 * PIMID 1.12.1: TWO predictor modes, zsim key branchPredictor
 * (required, emitted by PIMID from pim.pe.branch_predictor or the core
 * record's in_order.branch_predictor):
 *   pag   (staticNotTaken = false) the predictor path above, unchanged.
 *   none  (staticNotTaken = true) NO prediction structure: fetch always
 *         continues at the fall-through, nothing is predicted, read or
 *         trained (branchPred / indirPred are never called, so the
 *         predictor-write counters stay 0). A redirect pays the bubble of
 *         the stage that first KNOWS its target, through the same drain +
 *         penalty mechanics: a TAKEN conditional branch (direction known at
 *         execute) and an indirect jmp/call or a return (target known at
 *         execute) pay mispredPenalty and are counted as mispredicts
 *         (mispredBranches == takenBranches, indirMispreds == indirBranches,
 *         rasMispreds == rasReturns by construction); a direct call or jmp
 *         (target computed by the decoder) pays resteerPenalty and counts in
 *         directBranches (btbMisses stays 0: there is no BTB); a not-taken
 *         branch is free. With issueWidth 1 this is the scalar single-issue
 *         in-order PE that replaces the retired SimpleCore. The mode changes
 *         WHICH events cost a bubble, never HOW one is charged.
 *         PIMID_INORDER_NOBRANCH removes the feed in this mode too (then
 *         every branch is free).
 */
class InOrderCore : public Core {
    private:
        /* 1.11.43: per-core FPU capability. Was the GLOBAL
         * zinfo->hierarchy.peHasFpu/fpEmulCycles, which applied the device
         * PE's soft-float penalty to every core in the simulation -- a co-sim
         * host with a real FPU included. Set per group by init.cpp. */
        bool coreHasFpu_ = true;
        uint32_t coreFpEmulCycles_ = 0;
    public:
        void setFpuCapability(bool hasFpu, uint32_t emulCycles) {
            coreHasFpu_ = hasFpu; coreFpEmulCycles_ = emulCycles;
        }

    private:
        FilterCache* l1i;
        FilterCache* l1d;

        uint64_t instrs;
        uint64_t uops;
        uint64_t bbls;
        /* PIMID (1.12.71): instruction-cache reads at the fetch width. The front
         * end reads the instruction cache one fetch-width chunk at a time;
         * ifetchChunks counts the aligned chunks each fetched basic block
         * spans. fetchChunkBytes is the required zsim key fetchBytesPerCycle
         * (the core record's in_order.fetch_width_bytes). Counting only: the
         * cache is still accessed, and its latency charged, once per line. */
        uint64_t ifetchChunks = 0;
        uint32_t fetchChunkBytes = 0;

        uint64_t curCycle; //phase 1 clock (in-order issue/commit cursor)
        uint64_t phaseEndCycle; //phase 1 end clock

        CoreRecorder cRec;

        // ---- In-order scoreboard state (decoded path) ----
        uint32_t issueWidth; // independent uops issuable per cycle (default 2)

        BblInfo* prevBbl;    // deferred: simulate prev BBL once its mem addrs arrive

        // Buffered memory addresses for the BBL currently executing (decode path)
        Address loadAddrs[256];
        Address storeAddrs[256];
        uint32_t loads;
        uint32_t stores;

        // Per-physical-register ready cycle (timestamp a reg's value is available)
        uint64_t regScoreboard[MAX_REGISTERS];
        /* (1.14.16) Profile class of each register's last producer; the
         * accumulator late-forwarding path needs a producer with acc > 0. */
        uint8_t regProducerClass[MAX_REGISTERS];
        // Per functional-unit port: earliest cycle the port is free (1 uop/cyc;
        // a profile micro-op also holds its port for its occupancy).
        // (1.14.16) The Cortex-A520 (p0..p7) and SpacemiT X60 (p0..p4)
        // layouts fit in eight ports.
        // (1.14.17) The x86-64 in-order profile (Skymont) names 31 ports:
        // eight integer ALU, four shift, two multiply, two branch, four FP,
        // two FP multiply, one FP divide, a second FP divide pipe (p30), three
        // load and four store-address ports. rv64 and aarch64 masks stay in
        // the low eight and their results are unchanged.
        static const uint32_t NUM_PORTS = 31;
        uint64_t portFreeCycle[NUM_PORTS];
        // Serialization cursor for the blocking L1 / cRec weave invariant: the
        // response cycle of the last memory access threaded through the cache.
        uint64_t memRespCycle;
        uint32_t slotsUsed;  // uops already issued at cycle slotCycle
        uint64_t slotCycle;  // the issue cycle slotsUsed refers to (carries across BBLs)
        // Newest completion time of any issued uop (or drained access). Cross-BBL
        // overlap means curCycle (the ISSUE cursor) may trail this; drainPipeline
        // advances curCycle to it at flush/scheduler boundaries.
        uint64_t maxOutstanding;

        // Diagnostics (analogous to the OOO core)
        uint64_t decodedBbls;    // BBLs run through the decoded in-order scoreboard
        uint64_t syntheticBbls;  // BBLs run through the 1-CPI synthetic fallback
        uint64_t depStalls;      // cycles lost to RAW dependency stalls
        uint64_t issueStalls;    // cycles lost to issue-width/port stalls
        uint64_t memMismatchLoads;   // decoded/runtime load-count divergences drained
        uint64_t memMismatchStores;  // decoded/runtime store-count divergences drained
        // Expected rep-string (movs/stos) accesses drained through the
        // block-copy cost model (DynBbl.repInstrs > 0) -- NOT divergences.
        uint64_t repDrainedLoads;
        uint64_t repDrainedStores;

        // ---- Branch prediction (decode path only) ----
        // Same predictor structure as OOOCore (2-level PAg).
        BranchPredictorPAg<11, 18, 14> branchPred;
        Address branchPc;        // 0 if the BBL being simulated did not end in a jcc
        bool branchTaken;
        Address branchTarget;    // 1.11.98: the taken target (for the direct-branch BTB lookup)
        /* 1.11.97: TWO penalties (core record params/core/
         * default.yaml, in_order.*; zsim keys mispredPenalty / resteerPenalty,
         * required). 1.11.98 (refining R2313):
         * mispredPenalty is charged for everything resolved at EXECUTE -- a
         * conditional direction mispredict AND an indirect jmp/call or return
         * target miss (their target is known only when they execute);
         * resteerPenalty, the DECODE-depth bubble, is charged only for a
         * DIRECT branch whose target the BTB did not have: the decoder
         * computes the target and redirects fetch behind it. */
        uint32_t mispredPenalty; // execute-depth flush/refill bubble (cycles)
        uint32_t resteerPenalty; // decode-depth resteer bubble (cycles)
        uint64_t branches;           // resolved conditional branches fed to the predictor
        uint64_t takenBranches;      // 1.12.1: of those, taken (both modes; diagnostic, ROI-windowed stat)
        bool staticNotTaken;         // 1.12.1: branchPredictor "none" -- no prediction structure
        uint64_t mispredBranches;    // mispredicted branches
        uint64_t mispredStallCycles; // total cycles charged for mispredict bubbles

        // Indirect control-flow prediction: same minimal structures as OOOCore
        // (direct-mapped PC-tagged 512-entry BTB + 16-entry RAS). A wrong
        // target charges the decode-depth resteerPenalty bubble (1.11.97;
        // through 1.11.96 it charged the conditional mispredPenalty).
        // Gated by PIMID_INORDER_NOBRANCH like all branch modeling.
        IndirectPredictor<9, 16> indirPred;
        bool indirMispredPend;      // an indirect/RAS target miss: execute-depth bubble (1.11.98)
        bool directResteerPend;     // 1.11.98: a direct-branch BTB miss: decode-depth resteer
        uint64_t directBranches;    // 1.11.98: taken direct branches (jcc taken, call rel) looked up in the BTB
        uint64_t btbMisses;         // 1.11.98: of those, BTB misses (decode-depth resteer unless the direction already mispredicted)
        uint64_t indirBranches;
        uint64_t indirMispreds;
        uint64_t rasReturns;
        uint64_t rasMispreds;

        // ROI baselines: snapshot at roi_begin so reported cycles/instrs reflect
        // ONLY the region of interest. roiBaseCycle snapshots the unhalted-cycle
        // metric (cRec.getUnhaltedCycles(curCycle)). 0 until roi_begin fires.
        uint64_t roiBaseInstrs = 0;
        /* 1.9.33: activity counters share the ROI baseline with instrs. See the
         * matching note in ooo_core.h -- reporting an ROI-windowed instruction
         * count next to whole-run activity totals made every derived ratio
         * meaningless. */
        uint64_t roiBaseUops     = 0;
        uint64_t roiBaseBbls     = 0;
        uint64_t roiBaseIfetchChunks = 0;   // PIMID (1.12.71)
        uint64_t roiBaseBranches = 0;
        uint64_t roiBaseTaken    = 0;   // 1.12.1: takenBranches
        uint64_t roiBaseMispred  = 0;
        /* 1.11.93 (F6): the BTB and RAS counters on the ROI window too. The
         * power model now prices the BTB and the RAS this core runs, from
         * these counts; the raw indirBranches/rasReturns stay whole-run
         * diagnostics, and an ROI-priced structure fed a whole-run count is
         * the 1.9.28 base-mismatch defect. */
        uint64_t roiBaseIndir    = 0;
        uint64_t roiBaseRas      = 0;
        uint64_t roiBaseBtbMiss  = 0;   // 1.11.98: direct-branch BTB misses
        uint64_t roiBaseDirect   = 0;   // PIMID (1.12.32): taken direct branches looked up in the BTB
        uint64_t roiBaseBpHist   = 0;   // 1.11.97: predictor table writes
        uint64_t roiBaseBpPht    = 0;
        uint64_t roiBaseCycle  = 0;
        uint64_t roiBaseCCycles = 0;   // 1.11.17: contention-cycle ROI base (parity with OOO 1.11.9)

    public:
        // _issueWidth: in-order superscalar issue width (YAML pim.pe.issue_width,
        // plumbed via the ZSim config key issueWidth; default 2). Precedence:
        // PIMID_INORDER_WIDTH env var (if set) > YAML/ctor value > default 2.
        // _mispredPenalty / _resteerPenalty (1.11.97): the core record's
        // in_order.mispredict_penalty_cycles / resteer_penalty_cycles (zsim
        // keys mispredPenalty / resteerPenalty, required; no default here).
        // _staticNotTaken (1.12.1): zsim key branchPredictor = "none"
        // (required): no prediction structure, static not-taken.
        InOrderCore(FilterCache* _l1i, FilterCache* _l1d, uint32_t domain, g_string& _name,
                    uint32_t _issueWidth, uint32_t _mispredPenalty, uint32_t _resteerPenalty,
                    bool _staticNotTaken, const char* _isaProfile);
        void initStats(AggregateStat* parentStat);
        void setFetchChunkBytes(uint32_t b) { fetchChunkBytes = b; }   // PIMID (1.12.71)

        uint64_t getInstrs() const {return instrs;}
        uint64_t getPhaseCycles() const;
        // 1.6.1 frozen-clock MPI waits for weave cores: rewinding the bound
        // clock under scheduled weave events is unsafe, so the wait's raw
        // growth accumulates here and is SUBTRACTED at every reporting point
        // (getCycles + the ROI cycles stat) instead. One accumulator, two
        // read sites -- stamps, rendezvous math, and zsim.out all see the
        // same wall-free clock.
        uint64_t pimidPhantomWait = 0;
        void pimidRewindCycles(uint64_t delta) override { pimidPhantomWait += delta; }
        uint64_t pimidRawCycle() const override { return curCycle; }   // 1.12.18
        uint64_t getCycles() const {
            uint64_t c = pimidElapsed ? cRec.getElapsedCycles(curCycle) : cRec.getUnhaltedCycles(curCycle);
            return (c > pimidPhantomWait) ? (c - pimidPhantomWait) : 0;
        }
        /* OS mode (the plugin sets it on the guest CPUs' cores): the core's clock is its elapsed time, as on the
         * out-of-order core (ooo_core.h, pimidElapsed): a halted CPU keeps its time, and the join that ends a halt
         * moves it to the time of the interrupt that woke it. The "cycles" statistic stays the unhalted count. */
        bool pimidElapsed = false;
        void pimidSetElapsedClock() override { pimidElapsed = true; }
        bool pimidElapsedClock() const override { return pimidElapsed; }

        void contextSwitch(int32_t gid);
        virtual void join();
        virtual void leave();
        /* 1.11.97: an MPI message charge stalls the issue cursor.
         * Core::addDelay() was the empty default here, so every MPI_CONTEND /
         * MPI_ADVANCE charge on an in-order element was dropped; the ALU and
         * (since retired) simple cores had always advanced. memRespCycle is untouched: a
         * response already in flight still arrives when it arrives. */
        void addDelay(uint32_t cycles) override { curCycle += cycles; }
        /* 1.12.18 (model the lock word), see core.h:
         * the issue cursor (global phase axis), advanced like addDelay. */
        uint32_t lockClockDomain() const override { return 1; }
        uint64_t lockClock() const override { return pimidClkOut(curCycle); }   // (1.12.288): the global axis (core.h, pimidDevClock)
        uint64_t pimidClkIn(uint64_t t) const override;    // (1.12.288): in_order_core.cpp
        uint64_t pimidClkOut(uint64_t c) const override;   // (1.12.288)
        void pimidSetDevClock() override { pimidDevClock = true; cRec.pimidSetOwnClock(); }   // (1.12.288)
        bool pimidDeviceGrid() const override { return pimidDevClock; }   // (1.12.288): core.h
        uint64_t syncToLock(uint64_t t) override {
            if (t <= curCycle) return 0;
            const uint64_t skip = t - curCycle;
            curCycle = t; lockSyncCycles += skip; lockSyncs++;
            cRec.pimidAddWait(skip);   // 1.12.21: waiting, not unhalted (as the ALU PE)
            return skip;
        }
        /* 1.12.21: the waker's release, as syncToLock
         * (the issue cursor; the pipeline was drained at join). */
        void cutHoldWait(uint64_t t) override { if (t > curCycle) { cRec.pimidAddWait(t - curCycle); curCycle = t; } }   // (1.12.188), see core.h
        void heldPhase() override;   // (1.12.216), in_order_core.cpp
        bool behindPhase() const override { return curCycle > phaseEndCycle; }   // (1.12.216), see core.h
        uint64_t pimidPhaseEnd() const override { return phaseEndCycle; }
        uint64_t syncToWaker(uint64_t t) override {
            if (t <= curCycle) return 0;
            const uint64_t skip = t - curCycle;
            curCycle = t; clkWakeSyncCycles += skip; clkWakeSyncs++;
            cRec.pimidAddWait(skip);   // waiting, not unhalted
            return skip;
        }

        InstrFuncPtrs GetFuncPtrs();

        // Snapshot current counters as the ROI baseline (called on roi_begin).
        void markRoiBegin() override {
            roiBaseInstrs = instrs;   // the unhalted clock (the "cycles" statistic's base), pre-ROI phantom excluded
            { const uint64_t u = cRec.getUnhaltedCycles(curCycle); roiBaseCycle = (u > pimidPhantomWait) ? (u - pimidPhantomWait) : 0; }
            roiBaseUops = uops; roiBaseBbls = bbls;              // 1.9.33
            roiBaseIfetchChunks = ifetchChunks;                  // PIMID (1.12.71)
            roiBaseBranches = branches; roiBaseMispred = mispredBranches;
            roiBaseTaken = takenBranches;                        // 1.12.1
            roiBaseIndir = indirBranches; roiBaseRas = rasReturns; roiBaseBtbMiss = btbMisses;   // 1.11.93 (F6)
            roiBaseDirect = directBranches;                      // PIMID (1.12.32)
            roiBaseBpHist = branchPred.histWrites; roiBaseBpPht = branchPred.phtWrites;   // 1.11.97
            roiBaseCCycles = cRec.getContentionCycles();         // 1.11.17: like OOO (1.11.9)
            mixMarkRoi();   // 1.11.10
        }
        /* (1.12.287): a co-simulation MPI rank's window-close marker (1.12.181): the core's own activity counters leave the
         * post-ROI tail together with its instruction mix, as an ALU's do (the mix alone did, and an in-order device
         * element's census then fell short of its instruction count by the tail) */
        void markActivity(CoreActivityMark& m) const override {
            mixMark(m);
            const uint64_t v[13] = {instrs, uops, bbls, ifetchChunks, branches, mispredBranches, takenBranches,
                                    indirBranches, rasReturns, btbMisses, directBranches,
                                    branchPred.histWrites, branchPred.phtWrites};
            for (int k = 0; k < 13; k++) m.own[k] = v[k];
        }
        void restoreActivity(const CoreActivityMark& m) override {
            mixRestore(m);
            uint64_t* v[13] = {&instrs, &uops, &bbls, &ifetchChunks, &branches, &mispredBranches, &takenBranches,
                               &indirBranches, &rasReturns, &btbMisses, &directBranches,
                               &branchPred.histWrites, &branchPred.phtWrites};
            for (int k = 0; k < 13; k++) *v[k] = m.own[k];
        }

        // Virtual type check for use without RTTI (Pin 4.x requires -fno-rtti)
        InOrderCore* asInOrderCore() override { return this; }
        /* Core::coldReset, the region's cold start: the predictors as built, and (1.14.20) the pipeline empty at the core's
         * current cycle, as an OS-mode core, which has not run before the region, starts. coldReset only asks; the core's
         * own thread empties the pipeline at the start of its next block (coldEmpty, called from bblAndRecord), as
         * another core's thread may be running (thread-MPI ranks). */
        void coldReset() override {
            branchPred.coldReset(); indirPred.coldReset();
            coldEmptyPending_.store(true, std::memory_order_relaxed);
        }
        std::atomic<bool> coldEmptyPending_{false};
        /* (1.14.20) The instructions in flight at the region's start are squashed untimed: every result's ready cycle, the
         * execution ports' booking, the issue slots, the newest completion and the held block (with its loads, stores and
         * pending branch) are cleared to what a core that has not run holds. The clock does not move, and nothing of it is
         * charged to the region by a later scheduler-boundary drain. memRespCycle stays: it is the weave recorder's serial
         * cursor, the response cycle of the last access the recorder holds, and the next recorded access cannot start
         * before it (CoreRecorder::recordAccess); maxOutstanding keeps covering it. */
        void coldEmpty() {
            coldEmptyPending_.store(false, std::memory_order_relaxed);
            const uint64_t now = curCycle;
            uint32_t nReg = 0, nPort = 0;
            uint64_t last = maxOutstanding;
            for (uint32_t i = 1; i < MAX_REGISTERS; i++) if (regScoreboard[i] > now) { nReg++; if (regScoreboard[i] > last) last = regScoreboard[i]; }
            for (uint32_t i = 0; i < NUM_PORTS; i++) if (portFreeCycle[i] > now) nPort++;
            const bool held = (prevBbl != nullptr);
            if (nReg || nPort || last > now || held)
                info("[roi] cold start (simulation.roi_start: cold): %s's pipeline emptied at cycle %lu, the clock unchanged: %u results in flight and "
                     "%u execution ports busy%s, the last completion due %lu cycles ahead, squashed untimed; its last memory response, %lu cycles "
                     "ahead, stays with the memory system [1.14.20]",
                     name.c_str(), (unsigned long)now, nReg, nPort, held ? ", its last block held" : "",
                     (unsigned long)(last > now ? last - now : 0), (unsigned long)(memRespCycle > now ? memRespCycle - now : 0));
            for (uint32_t i = 0; i < MAX_REGISTERS; i++) { regScoreboard[i] = 0; regProducerClass[i] = 0; }
            for (uint32_t i = 0; i < NUM_PORTS; i++) portFreeCycle[i] = 0;
            slotsUsed = 0;
            slotCycle = 0;
            maxOutstanding = memRespCycle > now ? memRespCycle : 0;
            prevBbl = nullptr;
            loads = stores = 0;
            branchPc = 0;
            branchTarget = 0;
            indirMispredPend = false;
            directResteerPend = false;
        }
        /* Core::warmBranch: the predictors' updates of branch() and ctrlFlow(), nothing counted or charged */
        void warmBranch(uint32_t kind, uint64_t pc, uint64_t target, uint64_t retAddr) override {
            if (staticNotTaken) return;   // branchPredictor none: no prediction structure
            switch (kind) {
                case CF_COND_NT: case CF_COND_T:
                    branchPred.predict(pc, kind == CF_COND_T);
                    if (kind == CF_COND_T && target) indirPred.indirect(pc, target);
                    break;
                case CF_DIR_CALL: indirPred.indirect(pc, target); indirPred.push(retAddr); break;
                case CF_IND_CALL: indirPred.indirect(pc, target); indirPred.push(retAddr); break;
                case CF_IND_JMP: indirPred.indirect(pc, target); break;
                case CF_RET: indirPred.ret(target); break;
                default: break;
            }
        }
        FilterCache* warmL1(bool insn) override { return insn ? l1i : l1d; }

        // Contention simulation interface. The bound->weave transitions drain
        // the pipeline first so the CoreRecorder taper covers all outstanding
        // (cross-BBL overlapped) completions -- see drainPipeline().
        bool hasContentionSim() const override { return true; }
        EventRecorder* getEventRecorder() override {return cRec.getEventRecorder();}
        void cSimStart() override {drainPipeline(); curCycle = cRec.cSimStart(curCycle);}
        void cSimEnd() override {
            drainPipeline();
            uint64_t pre = curCycle;
            curCycle = cRec.cSimEnd(curCycle);
            // cSimEnd may fold a contention SKEW into the phase-1 clock: it
            // advances BOTH curCycle and the CoreRecorder's prevRespCycle by the
            // same `skew` (curCycle - pre). memRespCycle is this core's private
            // phase-1-clock serialization cursor -- the response cycle of the
            // last cache access threaded through the weave -- and it gates the
            // start cycle of the NEXT recorded access (startCycle =
            // MAX(issueCursor, memRespCycle)). It lives outside the recorder, so
            // the skew never reached it. When memRespCycle runs AHEAD of the
            // issue cursor (an ifetch/load miss whose response outran the
            // front-end -- the intended cross-BBL/separate-front-end overlap),
            // an un-skewed memRespCycle leaves the next access starting BEFORE
            // the skew-bumped prevRespCycle, tripping CoreRecorder::recordAccess'
            // startCycle>=prevRespCycle assert (seen with an in-order co-sim
            // HOST: its L1/L2/DRAM miss latencies routinely push memRespCycle
            // past the issue cursor at a skewed phase boundary). Advance the
            // cursor by the same skew so it stays in the recorder's clock. This
            // only changes an access start when memRespCycle is the binding
            // term (memRespCycle > issue cursor) -- exactly the crash case;
            // otherwise the issue cursor dominates the MAX and the shift is
            // unobservable, so contention-free / cache-less (wired-MI device PE)
            // runs are bit-identical.
            if (curCycle > pre) {
                // Diagnostic (PIMID_DEBUG_JOINQ): a "binding" firing is one where
                // memRespCycle was AHEAD of the issue cursor (the crash case) and
                // so the skew shift is observable. 0 binding firings on a run =>
                // the fix is inert for that run (byte-identical). Non-binding
                // firings do not change any recorded access start.
                if (getenv("PIMID_DEBUG_JOINQ"))
                    fprintf(stderr, "[JOINQ %s] cSimEnd-skewfix delta=%lu memRespCycle=%lu curCycle=%lu binding=%d\n",
                        name.c_str(), (unsigned long)(curCycle - pre), (unsigned long)memRespCycle, (unsigned long)curCycle, (int)(memRespCycle > curCycle));
                memRespCycle += (curCycle - pre);
            }
        }

    private:
        // Drain the in-order pipeline: advance the issue cursor to the newest
        // outstanding completion. Called at branch-mispredict flushes and at
        // scheduler boundaries (join/leave/cSim*/contextSwitch), where cross-BBL
        // overlap is not architecturally meaningful.
        inline void drainPipeline() { if (maxOutstanding > curCycle) curCycle = maxOutstanding; }

        inline void loadAndRecord(Address addr);
        inline void storeAndRecord(Address addr);
        inline void bblAndRecord(Address bblAddr, BblInfo* bblInstrs);
        inline void record(uint64_t startCycle);

        // Decoded in-order scoreboard simulation of one (previous) BBL.
        inline void simulateDecodedBbl(BblInfo* bblInfo);
        // Synthetic 1-CPI fallback for a BBL without decoded uops.
        inline void simulateSyntheticBbl(BblInfo* bblInfo);
        // Instruction fetch of the current BBL (serialized through the L1I).
        inline void ifetch(Address bblAddr, BblInfo* bblInfo);

        // Records the resolved direction of the branch terminating the BBL that
        // is about to be simulated (the plugin calls this right before bblPtr).
        inline void branch(Address pc, bool taken, Address takenTarget);   // 1.11.98: + the taken target for the BTB

        // Indirect control-flow resolution (kind >= CF_IND_JMP, CtrlFlowKind in
        // ooo_core.h): BTB/RAS query+update; arms the mispredict bubble.
        // 1.12.1: under staticNotTaken no structure is touched; the kind alone
        // arms the bubble (CF_DIR_CALL / CF_DIR_JMP resteer, others execute).
        inline void ctrlFlow(uint32_t kind, Address pc, Address target, Address retAddr);

        static void LoadAndRecordFunc(THREADID tid, ADDRINT addr);
        static void StoreAndRecordFunc(THREADID tid, ADDRINT addr);
        static void FlushFunc(THREADID tid, ADDRINT addr, uint8_t kind);
        static void BblAndRecordFunc(THREADID tid, ADDRINT bblAddr, BblInfo* bblInfo);
        static void PredLoadAndRecordFunc(THREADID tid, ADDRINT addr, BOOL pred);
        static void PredStoreAndRecordFunc(THREADID tid, ADDRINT addr, BOOL pred);

        static void BranchFunc(THREADID tid, ADDRINT pc, BOOL taken, ADDRINT takenNpc, ADDRINT notTakenNpc);
} ATTR_LINE_ALIGNED;

#endif  // IN_ORDER_CORE_H_

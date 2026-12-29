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

#ifndef CORE_H_
#define CORE_H_

#include <stdint.h>
#include <atomic>
#include "zsim_types.h"
#include "decoder_simple.h"
#include "g_std/g_string.h"
#include "stats.h"

/* 1.11.10: STATIC instruction-class census of this basic block,
 * filled once at decode from the class the decoder already assigns to every
 * instruction (x86_decoder.h OpClass) and then thrown away. Cores add these
 * to their own dynamic accumulators at retirement, so the mix McPAT is fed
 * is COUNTED, not the documented fractions it fell back to. uint16_t: a
 * basic block that holds 65k instructions of one class does not exist, and
 * the saturating adds below say so rather than wrapping silently.
 * Synthetic timing BBLs (createSimpleBblInfo) leave these zero -- they are
 * charges, not code, and must not enter the mix. */
struct BblInfo {
    uint32_t instrs;
    uint32_t bytes;
    uint16_t nInt;     // ALU/MOV/LEA/NOP/GENERIC (1.11.16: matches the classifier -- IDIV is in nMul)
    uint16_t nMul;     // IMUL + IDIV (integer multiply/divide unit)
    uint16_t nFp;      // FADD/FMUL/FDIV/FMA/VECALU/VECMOV
    uint16_t nBr;      // BRANCH
    uint16_t nLoad;
    uint16_t nStore;
    /* 1.11.16 (verification audit): explicit marker for INJECTED timing
     * charges (barrier latency, PCIe launch/transfer, drain trailers). Their
     * "instrs" are cycles, not executed code, and every core type must be
     * able to subtract them from its retired-instruction base -- before this
     * flag only OOOCore inferred it (from oooBbl absence, which also
     * misclassified real >1024-insn fallback TBs), so on alu/simple/null
     * PEs the injected cycles inflated the base the mix census is compared
     * against and could push the deficit guard into full rejection. Both
     * allocation sites gm_calloc, so decoded/real BBLs carry 0. Field packs
     * into existing padding: sizeof(BblInfo) stays 24, heap layout untouched. */
    uint8_t  synth;    // 1 = injected timing charge, 0 = real code
    /* 1.12.18: (bug 1b) the block's PURE vector moves by form (register
     * copy, load, store), a subset of nFp. Packed with synth (which needs
     * one byte) into the same two bytes plus the former padding, so
     * sizeof(BblInfo) stays 24 and the heap layout is untouched. Saturating
     * at 255 per block: a clamp is visible in the ratios, a wrap is not. */
    uint8_t  nVmovReg, nVmovLd, nVmovSt;
    DynBbl oooBbl[0]; //0 bytes, but will be 1-sized when we have an element (and that element has variable size as well)
};

/* Analysis function pointer struct
 * As an artifact of having a shared code cache, we need these to be the same for different core types.
 */
static_assert(sizeof(BblInfo) == 24, "1.12.18: BblInfo must keep its 24-byte layout (bug 1b packing)");

/* (1.14.20) The decoded cores record the addresses of a block's loads and stores in two arrays of 256 entries and
 * count every access past them (OOOCore::load, InOrderCore::loadAndRecord, ...). The census counts the accesses that
 * did not fit and the block executions that had any (process-wide plain counts, one definition for the library;
 * printed under PIMID_DEBUG_CHECKS only). [0] loads, [1] stores. */
inline uint64_t g_accessOverflow[2];
inline uint64_t g_accessOverflowBlocks[2];
static inline void accessOverflow(int kind, uint32_t idx) {
    __atomic_fetch_add(&g_accessOverflow[kind], 1, __ATOMIC_RELAXED);
    if (idx == 256) __atomic_fetch_add(&g_accessOverflowBlocks[kind], 1, __ATOMIC_RELAXED);
}

struct InstrFuncPtrs {  // NOLINT(whitespace)
    void (*loadPtr)(THREADID, ADDRINT);
    void (*storePtr)(THREADID, ADDRINT);
    void (*bblPtr)(THREADID, ADDRINT, BblInfo*);
    void (*branchPtr)(THREADID, ADDRINT, BOOL, ADDRINT, ADDRINT);
    // Same as load/store functions, but last arg indicated whether op is executing
    void (*predLoadPtr)(THREADID, ADDRINT, BOOL);
    void (*predStorePtr)(THREADID, ADDRINT, BOOL);
    uint64_t type;
    void (*flushPtr)(THREADID, ADDRINT, uint8_t);
    //NOTE: By having the struct be a power of 2 bytes, indirect calls are simpler (w/ gcc 4.4 -O3, 6->5 instructions, and those instructions are simpler)
};


//TODO: Switch type to an enum by using sizeof macros...
#define FPTR_ANALYSIS (0L)
#define FPTR_JOIN (1L)
#define FPTR_NOP (2L)
#define FPTR_RETRY (3L)

// Forward declarations for type checking without RTTI
class InOrderCore;
class OOOCore;
class EventRecorder;
class FilterCache;

/* 1.8.7 co-sim MPI post-ROI protocol-tail RECEIPT, indexed by GLOBAL CORE INDEX
 * (== ALUCore::srcId_ == the plugin's cid). Kept in a FIXED file-scope array
 * rather than a Core member: adding a field to Core changes every core object's
 * size and shifts heap layout, which perturbs the contention sim's
 * address-ordered tie-breaking. Written by the plugin's
 * recordProtocolTailStats() (co-sim MPI only; stays 0 otherwise) and read by the
 * per-PE 'protocolTail' LambdaStat in ALUCore::initStats. Never alters 'cycles'.
 *
 * 1.11.20 -- THE GUARANTEE THIS BUYS, STATED HONESTLY.
 * The original comment claimed the BSS array preserved bit-identity "vs the
 * 1.6/1.8.6 baseline", i.e. ACROSS versions. It does not, and 1.11.10 proved
 * it: adding pgAct/mix members to Core for power gating changed the layout
 * anyway. What we actually provide, and what every gate actually asserts:
 *
 *   SAME BINARY + same config          -> bit-identical, always.
 *   DIFFERENT BUILD of the same source -> may drift a few cycles.
 *
 * Measured: identical 1.11.15 source built in two trees gave 10164688 vs
 * 10164694 cycles on the deterministic 1-PE cell -- a 6-cycle cross-binary
 * drift with no source difference at all. Gates therefore always compare a
 * within-build NEW/REF pair, which is existing practice, now written down.
 *
 * Restoring the strict no-Core-members rule was considered and rejected: by
 * the measurement above it would NOT deliver cross-version bit-identity, and
 * it would churn all five core types to buy nothing. The array stays because
 * it is still the right place for a receipt; the overclaim is what changed. */
extern uint64_t g_mpiProtocolTailCyc[];
/* 1.12.3: the companion receipt -- the PE's cycle count at its
 * closing-barrier marker, i.e. its KERNEL-WINDOW cycles (cycles - protocolTail).
 * 0 for a rank that was never marked (no closing barrier: bfs), whose window is
 * the whole run. Same fixed-array rule as the tail, for the same reason. */
extern uint64_t g_mpiRoiCyc[];
/* (1.12.181): set at a co-sim message-passing rank's window-close marker, indexed like the receipts above: the PE now
 * runs the post-ROI tail (pe_memory_interface.h keeps its accesses out of the ROI counters). */
extern bool g_peTailRun[];
/* (1.12.188): a message-passing rank's PE held at the phase barrier with its clock frozen, because it ran an epoch ahead of
 * the DRAM replay's consistent cut (the cut hold, mpiCutHold in qemu_zsim_plugin.cpp). Set at the phase barrier, read
 * by the cores' phase loops right after it; 0 everywhere else. */
extern std::atomic<uint8_t> g_peCutHold[];
/* (1.12.181): a core's activity counters at an instant (the rank's marker), kept outside the core like the receipts
 * above. mix: the instruction mix in core.h order (int, mul, fp, ld, st, br, vmovReg, vmovLd, vmovSt, synthetic);
 * own: the core type's own counters (ALUCore: instrs, scratchpad, DMA, stack). */
struct CoreActivityMark {
    uint64_t mix[10];
    uint64_t fpcIns[FP_CENSUS_CATS], fpcLanes[FP_CENSUS_CATS], intOps[INT_CENSUS_CATS];
    uint64_t pgActive;
    uint64_t own[16];   // the core type's own counters ((1.12.287): 16, an in-order core marks 13)
};

/* (1.13.3) the pre-ROI fast phase (simulation.pre_roi: fast, SE mode; qemu_zsim_plugin.cpp sets it at start and clears
 * it at the ROI baseline, roiRegionStart). While it is set a core's block function counts the block's instructions and
 * advances the core's clock by g_ffCpi cycles each (on the core's own clock, as addDelay does) and runs nothing else of
 * the core model; the block function's phase-barrier loop, joins and leaves are unchanged, so the fixed thread order and
 * the phases work as in a detailed run. The plugin times no access in the phase (mem_cb). Nothing counted in it reaches
 * the statistics: the ROI baseline discards everything before it. */
inline bool g_ffPreRoi = false;
/* (1.13.3) the fast phase's cycles per instruction, simulation.pre_roi_cpi (default 2, PIMID_PRE_ROI_CPI). It sets the
 * pace at which the threads interleave before the region, which a message-passing program's region depends on (the
 * order its ranks reach their setup's barriers and first touches): a detailed run's pace before the region is 1.5 to
 * 2.4 cycles per instruction on the mode comparison's cells, and at 1 an MPI STREAM triad's region ran 5.2 % longer
 * than the detailed run's, at 2 1.3 % (docs/changelog.md, 1.13.3) */
inline uint32_t g_ffCpi = 2;

//Generic core class

class PEMemoryInterface;

namespace pimid { struct PimidPumParams; }   // (1.14.19) the PuM parameter block

class Core : public GlobAlloc {
    private:
        uint64_t lastUpdateCycles;
        uint64_t lastUpdateInstrs;

    protected:
        g_string name;

    public:
        /* 1.11.8: per-core active-phase tracker for power-gating
         * residency. Touched on the instruction-retirement path in each
         * core type's .cpp (which see zinfo); also marks the global
         * anyCore tracker there, from which all-idle overlap derives. */
        PhaseActivity pgAct;

        /* 1.11.10: dynamic instruction-mix accumulators, added from
         * each retired BBL's static census. Held in the base class so every
         * core type reports the same five stats and the parser needs one
         * rule. ROI-rebased alongside instrs (see markRoiBegin overrides). */
        uint64_t mixInt = 0, mixMul = 0, mixFp = 0, mixLd = 0, mixSt = 0;
        uint64_t mixBr = 0;   // 1.11.15: decoder-classified control transfers
        /* 1.12.18: (bug 1b) pure vector moves by form, a subset of mixFp. */
        uint64_t mixVmR = 0, mixVmL = 0, mixVmS = 0;
        uint64_t roiBaseMixVmR = 0, roiBaseMixVmL = 0, roiBaseMixVmS = 0;
        /* 1.12.18: FP operations by type and
         * precision (FpOpCensus, decoder_simple.h), instructions and scalar
         * lane operations, a subset of mixFp. */
        uint64_t fpcIns[FP_CENSUS_CATS] = {}, fpcLanes[FP_CENSUS_CATS] = {};
        uint64_t roiBaseFpcIns[FP_CENSUS_CATS] = {}, roiBaseFpcLanes[FP_CENSUS_CATS] = {};
        /* PIMID 1.12.18: scalar GPR integer
         * operations by class and width, a subset of mixInt / mixMul. */
        uint64_t intOps[INT_CENSUS_CATS] = {}, roiBaseIntOps[INT_CENSUS_CATS] = {};
        /* 1.11.16: injected timing charges (BblInfo::synth) counted HERE so
         * every core type reports syntheticInstrs, not just OOOCore -- on
         * alu/simple/null PEs the barrier/PCIe charges were inflating the
         * retired base with no way to subtract them. */
        uint64_t mixSyn = 0;
        uint64_t roiBaseMixInt = 0, roiBaseMixMul = 0, roiBaseMixFp = 0,
                 roiBaseMixLd = 0, roiBaseMixSt = 0, roiBaseMixBr = 0,
                 roiBaseMixSyn = 0;
        inline void mixAdd(const BblInfo* b) {
            mixInt += b->nInt; mixMul += b->nMul; mixFp += b->nFp;
            mixLd  += b->nLoad; mixSt += b->nStore; mixBr += b->nBr;
            mixVmR += b->nVmovReg; mixVmL += b->nVmovLd; mixVmS += b->nVmovSt;   // 1.12.18
            if (const uint32_t fi = b->oooBbl[0].fpCensusIdx) {   // 1.12.18
                const FpOpCensus& c = fpCensusAt(fi);
                for (int k = 0; k < FP_CENSUS_CATS; k++) { fpcIns[k] += c.ins[k]; fpcLanes[k] += c.lanes[k]; }
                for (int k = 0; k < INT_CENSUS_CATS; k++) intOps[k] += c.iops[k];   // PIMID 1.12.18
            }
            if (b->synth) mixSyn += b->instrs;   // injected cycles-as-instrs
        }
        inline void mixMarkRoi() {
            roiBaseMixInt = mixInt; roiBaseMixMul = mixMul; roiBaseMixFp = mixFp;
            roiBaseMixLd  = mixLd;  roiBaseMixSt  = mixSt;  roiBaseMixBr = mixBr;
            roiBaseMixSyn = mixSyn;
            roiBaseMixVmR = mixVmR; roiBaseMixVmL = mixVmL; roiBaseMixVmS = mixVmS;   // 1.12.18
            for (int k = 0; k < FP_CENSUS_CATS; k++) { roiBaseFpcIns[k] = fpcIns[k]; roiBaseFpcLanes[k] = fpcLanes[k]; }   // 1.12.18
            for (int k = 0; k < INT_CENSUS_CATS; k++) roiBaseIntOps[k] = intOps[k];   // PIMID 1.12.18
            /* 1.11.18: the PG residency counter rebases
             * WITH the rest. It was whole-run while every activity counter
             * it is weighed against is ROI-relative, so a pre-ROI warm-up
             * moved the residency without moving the work it prices. */
            roiBasePgActive = pgAct.activePhases;
            roiBaseLockSyncs = lockSyncs; roiBaseLockSyncCycles = lockSyncCycles;   // 1.12.18 (model the lock word)
            roiBaseClkWakeSyncs = clkWakeSyncs; roiBaseClkWakeSyncCycles = clkWakeSyncCycles;   // 1.12.19
        }
        uint64_t roiBasePgActive = 0;
        /* (1.12.181): the counters above at an instant, and back (a co-sim MPI rank's window-close marker) */
        inline void mixMark(CoreActivityMark& m) const {
            const uint64_t v[10] = {mixInt, mixMul, mixFp, mixLd, mixSt, mixBr, mixVmR, mixVmL, mixVmS, mixSyn};
            for (int k = 0; k < 10; k++) m.mix[k] = v[k];
            for (int k = 0; k < FP_CENSUS_CATS; k++) { m.fpcIns[k] = fpcIns[k]; m.fpcLanes[k] = fpcLanes[k]; }
            for (int k = 0; k < INT_CENSUS_CATS; k++) m.intOps[k] = intOps[k];
            m.pgActive = pgAct.activePhases;
        }
        inline void mixRestore(const CoreActivityMark& m) {
            uint64_t* v[10] = {&mixInt, &mixMul, &mixFp, &mixLd, &mixSt, &mixBr, &mixVmR, &mixVmL, &mixVmS, &mixSyn};
            for (int k = 0; k < 10; k++) *v[k] = m.mix[k];
            for (int k = 0; k < FP_CENSUS_CATS; k++) { fpcIns[k] = m.fpcIns[k]; fpcLanes[k] = m.fpcLanes[k]; }
            for (int k = 0; k < INT_CENSUS_CATS; k++) intOps[k] = m.intOps[k];
            pgAct.activePhases = m.pgActive;
        }
        inline void mixInitStats(AggregateStat* coreStat) {
            struct M { const char* n; const char* d; uint64_t* v; };
            /* ROI-relative like instrs: the deltas are what the power model
             * consumes, and mixing bases is the defect 1.11.9 root-caused. */
            /* 1.11.57 (latent F030): a `static thread_local uint64_t dummy;`
             * followed by `(void)dummy;` used to sit here. It was read by
             * nothing, written by nothing and named after nothing -- the
             * residue of an earlier shape of this function -- and a
             * deliberately-unused variable in a stats emitter reads as a
             * layout pin someone must not touch. It is not one: it is TLS,
             * not heap, so it cannot influence the stats-object addresses the
             * contention sim's tie-breaking is sensitive to. Deleted. */
            auto add = [&](const char* n, const char* d, uint64_t* cur, uint64_t* base) {
                auto fn = [cur, base]() -> uint64_t {
                    return (*cur > *base) ? (*cur - *base) : 0;
                };
                auto* st = new LambdaStat<decltype(fn)>(fn);
                st->init(n, d);
                coreStat->append(st);
            };
            add("mixInt", "Integer-class instructions (measured)", &mixInt, &roiBaseMixInt);
            add("mixMul", "Multiply/divide-class instructions (measured)", &mixMul, &roiBaseMixMul);
            add("mixFp",  "FP/vector-class instructions (measured)", &mixFp, &roiBaseMixFp);
            add("mixLd",  "Load uops (measured)", &mixLd, &roiBaseMixLd);
            add("mixSt",  "Store uops (measured)", &mixSt, &roiBaseMixSt);
            add("mixBr",  "Branch-class instructions (measured)", &mixBr, &roiBaseMixBr);
            /* 1.12.18: (bug 1b) the pure vector moves inside mixFp, by form. */
            add("mixVmovReg", "Pure vector register moves, of mixFp (measured)", &mixVmR, &roiBaseMixVmR);
            add("mixVmovLd",  "Pure vector loads, of mixFp (measured)", &mixVmL, &roiBaseMixVmL);
            add("mixVmovSt",  "Pure vector stores, of mixFp (measured)", &mixVmS, &roiBaseMixVmS);
            /* 1.12.18: FP operations by type/precision, of mixFp. */
            static const char* const kIn[FP_CENSUS_CATS] = {"fpInsAddS", "fpInsMulS", "fpInsAddD", "fpInsMulD",
                "fpInsFmaS", "fpInsFmaD", "fpInsDivS", "fpInsDivD", "fpInsX87"};
            static const char* const kLn[FP_CENSUS_CATS] = {"fpLanesAddS", "fpLanesMulS", "fpLanesAddD", "fpLanesMulD",
                "fpLanesFmaS", "fpLanesFmaD", "fpLanesDivS", "fpLanesDivD", "fpLanesX87"};
            for (int k = 0; k < FP_CENSUS_CATS; k++) {
                add(kIn[k], "FP instructions of this type/precision, of mixFp (measured, decoder)", &fpcIns[k], &roiBaseFpcIns[k]);
                add(kLn[k], "Scalar FP operations (lanes) of those instructions (measured, decoder)", &fpcLanes[k], &roiBaseFpcLanes[k]);
            }
            /* PIMID 1.12.18: integer operations by class/width. */
            static const char* const kIo[INT_CENSUS_CATS] = {"intOpsAlu8", "intOpsAlu16", "intOpsAlu32", "intOpsAlu64",
                "intOpsMul8", "intOpsMul16", "intOpsMul32", "intOpsMul64", "intOpsDiv"};
            for (int k = 0; k < INT_CENSUS_CATS; k++)
                add(kIo[k], "Scalar GPR integer operations of this class/width, of mixInt/mixMul (measured, decoder)", &intOps[k], &roiBaseIntOps[k]);
            /* 1.11.18: PG residency, ROI-relative and emitted HERE so all
             * five core types share one definition (the five per-core
             * ProxyStat copies were whole-run). */
            /* 1.11.57 (latent F030): the cast STRIPS volatile from a counter
             * that PhaseActivity::touch advances with __sync_fetch_and_add
             * under a CAS. That is safe here and only here: the pointer is
             * dereferenced exclusively by the LambdaStat above, which runs at
             * stats-dump time on one thread with the simulation quiesced, so
             * there is no concurrent writer for the compiler to have cached
             * around. Said out loud because a volatile-stripping cast in a
             * multi-threaded counter path is otherwise exactly the shape of a
             * defect. */
            add("pgActivePhases", "Phases with retirement (PG residency)",
                (uint64_t*)&pgAct.activePhases, &roiBasePgActive);
            /* 1.11.16: flag-based, all core types. OOOCore's own oooBbl-null
             * inference (which also misclassified real >1024-insn fallback
             * TBs as synthetic) no longer emits a stat -- ONE producer, or
             * the parser would sum both and subtract twice. */
            add("syntheticInstrs", "Of instrs, injected timing charges (not executed code)", &mixSyn, &roiBaseMixSyn);
            /* 1.12.18 (model the lock word): see lockClockDomain above. */
            add("lockSyncs", "Lock handoffs that moved this core's clock to the releaser's release (ROI)", &lockSyncs, &roiBaseLockSyncs);
            add("lockSyncCycles", "Cycles this core's clock jumped forward to a lock releaser's release (ROI; waiting)", &lockSyncCycles, &roiBaseLockSyncCycles);
            /* 1.12.21: sync to waker on the in-order /
             * OOO cores (the ALU PE keeps its own wakeSyncs / wakeSyncCycles). */
            if (!wakeStampable() && lockClockDomain() == 1) {
                add("wakeSyncs", "Futex wakes that moved this core's clock to its waker's release (ROI)", &clkWakeSyncs, &roiBaseClkWakeSyncs);
                add("wakeSyncCycles", "Cycles this core's clock jumped forward to its waker's release on futex wakes (ROI; waiting, counted with the halted cycles)", &clkWakeSyncCycles, &roiBaseClkWakeSyncCycles);
            }
        }

        explicit Core(g_string& _name) : lastUpdateCycles(0), lastUpdateInstrs(0), name(_name) {}

        virtual uint64_t getInstrs() const = 0; // typically used to find out termination conditions or dumps
        virtual uint64_t getPhaseCycles() const = 0; // used by RDTSC faking --- we need to know how far along we are in the phase, but not the total number of phases
        virtual uint64_t getCycles() const = 0;

        /* 1.6 thread-MPI frozen-clock waits: rewind the cycle counter by the
         * raw growth a transport wait injected (park-rejoin fast-forward is
         * wall-dependent; the rendezvous ADVANCE re-places the clock from
         * deterministic arithmetic right after). No-op for cores with weave
         * event state (rewinding under scheduled events is unsafe) -- those
         * get frozen-clock support in 1.6.1. */
        virtual void pimidRewindCycles(uint64_t delta) { (void)delta; }

        /* 1.6.1 thread-MPI: set while the guest is parked in a transport wait
         * (COMM window). OOOCore::join consults it: a parked core's pipeline
         * is empty, so the post-wake join JUMPS to the phase clock instead of
         * simulating the pipeline across a wall-dependent gap (advance() there
         * converted wake luck into unhalted cycles -- the +-1-phase ooo
         * nondeterminism signature). */
        volatile bool pimidCommParked = false;

        virtual void initStats(AggregateStat* parentStat) = 0;
        virtual void contextSwitch(int32_t gid) = 0; //gid == -1 means descheduled, otherwise this is the new gid

        //Called by scheduler on every leave and join action, before barrier methods are called
        virtual void leave() {}
        virtual void join() {}

        /* 1.12.18 (sync to waker): a thread woken
         * from a futex wait resumes no earlier than its waker's release.
         * wakeStampable(): this core's clock may stamp a release and be
         * synced to one (the device PEs, ALUCore, whose clocks are their
         * own timelines). syncToWaker(t): clock := max(own, t), the phase
         * budget re-based from there; returns the cycles skipped. Default:
         * not stampable, no-op -- the in-order/OOO host cores already
         * re-base their clock to the global phase clock on every join
         * (cRec.notifyJoin: curCycle := globPhaseCycles), so they never
         * carry the stale own clock this rule fixes. 1.12.21: they still
         * sync to a release later than that phase start (InOrderCore /
         * OOOCore::syncToWaker; the plugin keeps their stamps apart, and
         * wakeStampable stays the ALU PE's own-timeline flag). */
        virtual bool wakeStampable() const { return false; }
        /* (1.12.283): this core runs on the device's phase grid (zsim.h, pimidPlDev): the device elements a co-simulation
         * runs as device elements, the ALU and the Null elements. Its clock joins the device's axis as it is, a host
         * core's scaled (pimidHostToDev). */
        virtual bool pimidDeviceGrid() const { return false; }
        /* (1.12.287): an in-order / out-of-order core of a co-simulation's device node: a device element whose clock keeps the
         * host rule (join re-bases it, the wall-free clock is apart). Its records' axis starts at the doorbell, as a compute
         * unit's (PEMemoryInterface::cutRoiRel). Set once at start-up; false for every other core. */
        bool pimidCacheDevice = false;
        /* (1.12.288): such an element in a co-simulation with per-clock-domain phases (zsim.h, pimidPlDev) counts its cycles on the
         * device's clock and advances the device's phase per phase, as a compute unit does; its join re-bases to the phase
         * start on that clock, and its recorder keeps no weave events (core_recorder.h). lockClock stays on the global axis
         * of the clock tables shared with the host cores; pimidClkIn takes a value of that axis to this core's clock (the
         * syncs' argument is on this core's clock, as a compute unit's). Set once at start-up; false for every other core. */
        bool pimidDevClock = false;
        virtual void pimidSetDevClock() {}
        virtual uint64_t pimidClkIn(uint64_t t) const { return t; }
        virtual uint64_t pimidClkOut(uint64_t c) const { return c; }
        virtual uint64_t syncToWaker(uint64_t t) { (void)t; return 0; }
        /* OS mode: the guest CPUs' cores keep elapsed time (a halted CPU keeps its time; ooo_core.h, in_order_core.h);
         * a core model without the mode keeps its own clock */
        virtual void pimidSetElapsedClock() {}
        virtual bool pimidElapsedClock() const { return false; }
        /* (1.12.188): a PE held by the cut hold (g_peCutHold) for one phase. An in-order / OOO core moves its clock to t,
         * the end of the held phase, booked as waiting (out of the unhalted clock, as syncToWaker): the weave's core
         * recorder needs a running core's clock at the phase end, and the ROI-relative clock (getCycles) does not
         * move. The ALU PE keeps its clock where it is (default). */
        virtual void cutHoldWait(uint64_t t) { (void)t; }
        /* (1.12.216): the rank on this PE waits at a rendezvous for its settlement (the plugin's settle at the rendezvous)
         * and takes the next phase barrier without running: an in-order / OOO PE books the rest of its phase as
         * waiting, as under the cut hold; the ALU PE keeps its clock where it is (default). */
        virtual void heldPhase() {}
        /* (1.12.216): the clock is past the phase's end (a delay, a rendezvous moved it): the core takes the phase barriers
         * without running until the phases reach it */
        virtual bool behindPhase() const { return false; }
        virtual uint64_t pimidPhaseEnd() const { return 0; }   // (1.14.27): the end of its phase on its raw clock; 0: not kept

        /* 1.12.18 (model the lock word): a lock
         * handed from one thread to another carries the releaser's clock --
         * the acquirer's clock := max(own, release time), whether the waiter
         * slept in a futex (sync to waker, above) or spun in user space (the
         * plugin's lock-word table, qemu_zsim_plugin.cpp lockRmw/lockStore).
         * lockClockDomain(): 0 = this core neither stamps nor syncs; 1 = a
         * host core (in-order/OOO: curCycle is on the global phase axis,
         * join re-bases it to globPhaseCycles, but two such cores running in
         * the same phase still need the handoff); 2 = a device PE (ALUCore:
         * curCycle is its own timeline). A handoff syncs only within one
         * domain (the two axes are not comparable). lockClock(): the clock a
         * release stamps. syncToLock(t): clock := max(own, t); returns the
         * cycles skipped (counted in lockSyncs / lockSyncCycles below). */
        virtual uint32_t lockClockDomain() const { return 0; }
        virtual uint64_t lockClock() const { return 0; }
        virtual uint64_t syncToLock(uint64_t t) { (void)t; return 0; }
        uint64_t lockSyncs = 0, lockSyncCycles = 0;                 // 1.12.18 (model the lock word)
        uint64_t roiBaseLockSyncs = 0, roiBaseLockSyncCycles = 0;
        /* 1.12.21: an in-order / OOO core (lock clock
         * domain 1, the global phase axis) takes its waker's clock too:
         * syncToWaker(t) advances its clock to t like syncToLock (the
         * whole pipeline moves; a jump past the phase end takes the barrier at
         * the next block). A core that rejoins from HALTED starts at the phase
         * start (CoreRecorder::notifyJoin), so only a wake inside that phase
         * moves it. The jump (and a lock handoff's) is waiting: it is added
         * to the halted cycles (pimidAddWait), so the unhalted clock -- the
         * busy cycles and the wall-free clock the records and the run time
         * use -- carries only activity, as on the ALU PE; the axes meet
         * through the origin the core takes with the clock. Counted here,
         * not in the ALU PE's counters. */
        uint64_t clkWakeSyncs = 0, clkWakeSyncCycles = 0;
        uint64_t roiBaseClkWakeSyncs = 0, roiBaseClkWakeSyncCycles = 0;

        virtual InstrFuncPtrs GetFuncPtrs() = 0;

        // Virtual type checks for use without RTTI (Pin 4.x requires -fno-rtti)
        virtual InOrderCore* asInOrderCore() { return nullptr; }
        virtual OOOCore* asOOOCore() { return nullptr; }
        /* (1.12.189): the DRAM line requests the core can have in flight (the closed-loop DRAM replay holds the core's
         * next request until one completes): 1 for a core that waits for each access (ALU, in-order); an
         * out-of-order core overrides it with its core record's value */
        virtual uint32_t memMissCapacity() const { return 1; }

        // Virtual contention simulation interface (returns false if not supported)
        virtual bool hasContentionSim() const { return false; }
        virtual EventRecorder* getEventRecorder() { return nullptr; }
        virtual void cSimStart() {}
        virtual void cSimEnd() {}

        // Inject a delay (in cycles) into the core's cycle counter.
        // Used by MPI timing handlers and PE-MC remote access modeling.
        // Default: no-op (overridden by ALUCore, InOrderCore, OOOCore)
        virtual void addDelay(uint32_t /*cycles*/) {}
        /* (1.14.59) a delay a settlement found: the core's accesses ended that much later than they were charged, so what waits for them moves too */
        virtual void settleDelay(uint32_t cycles) { addDelay(cycles); }

        /* The region's cold start (simulation.roi_start: cold): the core's predictors as built (conditional-branch
         * history and counters, branch target buffer, return stack). Its caches are memory objects (MemObject::
         * coldReset). The default: a core without predictors. */
        virtual void coldReset() {}
        /* Functional warming (OS mode, simulation.roi_start: warm): a conditional branch's outcome (kind 0/1) or an
         * indirect control flow (CtrlFlowKind >= 2) updates the predictors only; nothing is timed or counted. */
        virtual void warmBranch(uint32_t /*kind*/, uint64_t /*pc*/, uint64_t /*target*/, uint64_t /*retAddr*/) {}
        /* the core's first-level caches for functional warming (nullptr: none) */
        virtual FilterCache* warmL1(bool /*insn*/) { return nullptr; }

        // Snapshot the ROI baseline so per-core cycle/instr stats report only
        // the region of interest (roi_begin..roi_end). Default no-op.
        virtual void markRoiBegin() {}
        /* (1.12.181): the activity counters the ROI stats report, taken at an instant and put back (the clock and its
         * receipts are not touched). Used for a co-sim MPI rank's post-ROI tail. */
        virtual void markActivity(CoreActivityMark& m) const { mixMark(m); }
        virtual void restoreActivity(const CoreActivityMark& m) { mixRestore(m); }

        // 1.9.0 deterministic thread-MPI epoch pricing: the ROI baseline cycle
        // (set at markRoiBegin) and this core's global MemReq.srcId index. The
        // per-core roiRel axis (curCycle - roiBaseCycle) is the DETERMINISTIC,
        // cross-core-comparable stamp the epoch cut uses (the global numPhases is
        // wall-decoupled from a core's own curCycle at COMM-window parks). Default
        // 0 (non-ALU cores; only ALUCore overrides for the validated device path).
        virtual uint64_t getRoiBaseCycle() const { return 0; }
        /* 1.12.18: the raw clock a memory request is stamped with
         * (curCycle; getCycles() is the wall-free clock, halted and phantom
         * wait cycles removed). */
        virtual uint64_t pimidRawCycle() const { return getCycles(); }
        virtual uint32_t getSrcId() const { return 0; }

        // Address-routed pricing DMA window (v1.1.1): while paused, loads and
        // stores are NOT priced by the serving memory -- used to bracket an
        // explicit staging memcpy whose transfer cost is already charged as a
        // sized M/D/1 link transfer (otherwise the copy loop would pay the
        // attach toll per element AND the link charge: double counting).
        // Default no-op (only ALUCore consults address-routed pricing).
        virtual void setMemPricingPaused(bool /*paused*/) {}

        /* 1.12.18: the compute-unit PE's scratchpad (pim.pe.spm_bytes). A core
         * without one answers capacity 0, refuses a binding and performs no
         * DMA; the kernel then runs on DRAM (benchmarks/include/pimid_spm.h). */
        virtual void spmQuery(uint64_t* cap, uint64_t* mode) const { *cap = 0; *mode = 0; }
        /* (1.12.165): the memory interface whose first-touch table places this element's data (none: not a compute unit) */
        virtual PEMemoryInterface* firstTouchMI() const { return nullptr; }
        /* (1.13.3) the pre-ROI fast phase: an access's untimed side effects in an element with its own memory interface
         * (the page's first-touch claim, the stack's ownership and span), made as its load and store functions make
         * them, with no cycle charged; false: not such an element (a cache-based element claims at its home interface,
         * qemu_zsim_plugin.cpp ffPlace) */
        virtual bool ffAccess(uint64_t /*addr*/) { return false; }
        virtual bool spmBind(uint64_t /*lo*/, uint64_t /*bytes*/, uint64_t /*cmd*/) { return false; }
        virtual bool spmDma(uint64_t /*dst*/, uint64_t /*src*/, uint64_t /*bytes*/, bool /*toDram*/) { return false; }
        virtual void spmOwnStack(uint64_t /*sp*/) {}
        /* (1.13.2) OS mode: the PE's own stack for this run of the PE, [lo, hi), as libpimid declares it at the PE's entry */
        virtual void spmClaimStack(uint64_t /*lo*/, uint64_t /*hi*/) {}
        virtual bool spmStackInSpm() const { return false; }   // (1.13.2): the PE's own stack lives in its scratchpad
        /* (1.14.19) one PuM bulk operation: the core prices it on its own
         * clock and returns 0, or -ENOTSUP / -EINVAL. */
        virtual int pumOp(pimid::PimidPumParams* /*params*/) { return -2; }
        /* (1.13.2): how this element copies a message (pimid_mpi.cpp's transport, pim.pe.mpi_copy): 1 its message engine,
         * 2 its own copy loop (an element without an engine) */
        virtual uint32_t mpiCopyMode() const { return 2; }
        /* (1.13.2): one command of the element's message engine (ALUCore::mpiEngine); false: no engine here */
        virtual bool mpiEngine(uint32_t /*kind*/, uint64_t /*dst*/, uint64_t /*src*/, uint64_t /*bytes*/, uint64_t /*desc*/,
                               const PEMemoryInterface* /*srcOwner*/, uint64_t (* /*xl*/)(uint64_t) = nullptr) { return false; }
};

#endif  // CORE_H_


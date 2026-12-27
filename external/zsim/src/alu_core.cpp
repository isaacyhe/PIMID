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

#include "alu_core.h"
#include "pe_memory_interface.h"
#include "dram_epoch_replay.h"   // (1.12.189): DMA transfers in the closed-loop replay
#include "pum_model.h"           // (1.14.19): the PuM command model
#include "pum_infer.h"           // (1.14.21): the PuM inference detector
#include "zsim.h"
#include "constants.h"
#include <algorithm>
#include <cerrno>
#include <vector>

// 1.8.7 post-ROI protocol-tail receipt, indexed by global core index (srcId_).
// Fixed BSS storage (see core.h) -- deliberately NOT a Core member, so Core's
// object size stays byte-identical and device-scope runs stay bit-identical.
uint64_t g_mpiProtocolTailCyc[MAX_THREADS] = {0};
uint64_t g_mpiRoiCyc[MAX_THREADS] = {0};   // 1.12.3: the kernel-window receipt
bool g_peTailRun[MAX_THREADS] = {false};   // (1.12.181): the PE runs a co-sim MPI rank's post-ROI tail
std::atomic<uint8_t> g_peCutHold[MAX_THREADS];   // (1.12.188): the cut hold (core.h); static zero-init: nothing held

// ALU Core: Pure computational core with optional PE memory interface

/* (1.14.20) The class-aware compute cost. One state per core of a group that asks for it; the
 * core carries a pointer only, so a core of the default (uniform) cost is the object it was. */
static const uint32_t kCuEnts = 512;     /* direct-mapped cache of priced blocks, by block address */
struct ALUCuEnt {
    const BblInfo* b;                    /* nullptr: empty */
    double cost;                         /* the block's cycles before compute_factor / throughput_factor */
    uint32_t extra;                      /* passes beyond one that the block's vector operations take */
    uint32_t unc;                        /* instructions priced without a class (see cuBlockCost) */
    uint16_t ins[cuclass::NCLASS];       /* the block's instructions by class */
};
struct ALUCuState {
    cuclass::Model model;
    uint64_t ins[cuclass::NCLASS];       /* retired instructions by class, whole run */
    uint64_t extra, unc;
    uint64_t roiIns[cuclass::NCLASS];    /* the totals at roi_begin */
    uint64_t roiExtra, roiUnc;
    ALUCuEnt ent[kCuEnts];
};

void ALUCore::setComputeUnit(const char* spec, uint32_t widthBits) {
    ALUCuState* s = gm_calloc<ALUCuState>();
    char err[160];
    if (bitSerial) panic("%s: the class compute-unit model and a bit-serial datapath are two ways to scale an operation with its width; use one", name.c_str());
    if (!s->model.parse(spec, widthBits, err, sizeof(err))) panic("%s: computeUnit: %s", name.c_str(), err);
    cu_ = s;
    info("ALU Core '%s': compute unit class model, %u-bit unit", name.c_str(), widthBits);
}

void ALUCore::cuMarkRoi() {
    ALUCuState* s = cu_;
    for (int k = 0; k < cuclass::NCLASS; k++) s->roiIns[k] = s->ins[k];
    s->roiExtra = s->extra; s->roiUnc = s->unc;
}

/* Price block `b` (once per core and block; the result is cached). A block that carries a class
 * census (a decoded x86-64 block) costs the sum over its instructions of passes x cycles per pass
 * (compute_unit.h). A block without one -- an injected timing charge, whose "instructions" are
 * cycles, or a block the decoder did not take (more than 1024 instructions) -- costs one cycle per
 * instruction, as the uniform cost does, and is counted in cuUncounted. */
double ALUCore::cuBlockCost(const BblInfo* b) {
    ALUCuState* s = cu_;
    ALUCuEnt& e = s->ent[((uintptr_t)b >> 4) & (kCuEnts - 1)];
    if (unlikely(e.b != b)) {
        const cuclass::Census* c = b->synth ? nullptr : cuCensusFind(b);
        memset(&e, 0, sizeof(e));
        e.b = b;
        if (c) {
            e.cost = s->model.blockCost(*c, e.ins, &e.extra);
        } else {
            e.cost = (double)b->instrs;
            e.unc = b->instrs;
        }
    }
    for (int k = 0; k < cuclass::NCLASS; k++) s->ins[k] += e.ins[k];
    s->extra += e.extra; s->unc += e.unc;
    return e.cost;
}

ALUCore::ALUCore(g_string& _name, double _computeFactor, double _accessFactor,
                 double _throughputFactor, int _operandWidth, double _energyFactor,
                 PEMemoryInterface* mi, uint32_t srcId, bool _bitSerial)
    : Core(_name), computeFactor(_computeFactor), accessFactor(_accessFactor),
      throughputFactor(std::max(_throughputFactor, 1e-9)),
      operandWidth(_operandWidth), energyFactor(_energyFactor), bitSerial(_bitSerial),
      mi_(mi), srcId_(srcId) {
    instrs = 0;
    curCycle = 0;
    phaseEndCycle = 0;

    info("ALU Core '%s': compute=%.2f, access=%.2f, throughput=%.2f, width=%d, serial=%s, energy=%.2f, mi=%s",
         name.c_str(), computeFactor, accessFactor, throughputFactor, operandWidth,
         bitSerial ? "yes" : "no", energyFactor, mi_ ? "wired" : "none");
}

uint64_t ALUCore::getPhaseCycles() const {
    return pimidDevPhaseCycles(curCycle);   // (1.12.277): the device's phase (zsim.h); (1.14.0): its exact boundaries
}

void ALUCore::initStats(AggregateStat* parentStat) {
    AggregateStat* coreStat = new AggregateStat();
    coreStat->init(name.c_str(), "Core stats");
    // 1.11.18: pgActivePhases now emitted (ROI-relative) by mixInitStats.
    mixInitStats(coreStat);   // 1.11.10 measured instruction mix

    // Report cycles/instrs RELATIVE to the ROI baseline (roi_begin), so serial
    // pre-ROI init/setup on the launcher PE is excluded from the kernel metric.
    // (roiBase* are 0 until roi_begin, so non-ROI workloads are unaffected.)
    /* 1.12.18 (sync to waker): 'cycles' is BUSY,
     * the PE's own ROI activity without the clock jumps a futex wake synced
     * it by (those are waiting; wakeSyncCycles below). */
    auto x = [this]() -> uint64_t { return roiBusyCycles(); };
    auto cyclesStat = makeLambdaStat(x);
    cyclesStat->init("cycles", "Simulated cycles (busy: this PE's own ROI activity, without wake/lock sync jumps; the run time is roiWallCycles, 1.12.18)");
    coreStat->append(cyclesStat);
    auto xs = [this]() -> uint64_t { return syncSkip_ - roiSyncSkip_; };
    auto skipStat = makeLambdaStat(xs);
    skipStat->init("wakeSyncCycles", "Cycles this PE's clock jumped forward to its waker's release on futex wakes (ROI; waiting, not in cycles)");
    coreStat->append(skipStat);
    auto xn = [this]() -> uint64_t { return wakeSyncs_ - roiWakeSyncs_; };
    auto nStat = makeLambdaStat(xn);
    nStat->init("wakeSyncs", "Futex wakes that moved this PE's clock to its waker's release (ROI)");
    coreStat->append(nStat);

    auto xi = [this]() -> uint64_t { return instrs - roiBaseInstrs; };
    auto instrsStat = makeLambdaStat(xi);
    instrsStat->init("instrs", "Simulated instructions");
    coreStat->append(instrsStat);

    if (xl_) xlInitStats(coreStat);   // (1.14.21) address translation: lookups, walks, page-table traffic

    /* (1.14.20) the class compute-unit model: instructions by class, the extra passes wide
     * operations took on this unit, and the instructions priced without a class. */
    if (cu_) {
        static const char* const kCuIns[cuclass::NCLASS] = {
            "cuInstrsIntAlu", "cuInstrsIntMul", "cuInstrsIntDiv", "cuInstrsFpAdd", "cuInstrsFpMul",
            "cuInstrsFpFma", "cuInstrsFpDiv", "cuInstrsShuffle", "cuInstrsConvert", "cuInstrsMove",
            "cuInstrsBranch", "cuInstrsOther"};
        for (int k = 0; k < cuclass::NCLASS; k++) {
            auto fk = [this, k]() -> uint64_t { return cu_->ins[k] - cu_->roiIns[k]; };
            auto sk = makeLambdaStat(fk);
            sk->init(kCuIns[k], "Instructions of this compute-unit class (ROI; class model)");
            coreStat->append(sk);
        }
        auto fe = [this]() -> uint64_t { return cu_->extra - cu_->roiExtra; };
        auto se = makeLambdaStat(fe);
        se->init("cuExtraPasses", "Passes beyond one that vector operations took on this unit's width (ROI; class model)");
        coreStat->append(se);
        auto fu = [this]() -> uint64_t { return cu_->unc - cu_->roiUnc; };
        auto su = makeLambdaStat(fu);
        su->init("cuUncounted", "Instructions priced at one cycle without a class: injected charges and blocks the decoder did not take (ROI; class model)");
        coreStat->append(su);
    }

    /* 1.12.18: the scratchpad's ROI activity (zero on a PE without one). */
    if (spmCap_) {
        auto sr = [this]() -> uint64_t { return spmReads_ - roiSpmReads_; };
        auto srS = makeLambdaStat(sr); srS->init("spmReads", "Scratchpad word reads (ROI)"); coreStat->append(srS);
        auto sw = [this]() -> uint64_t { return spmWrites_ - roiSpmWrites_; };
        auto swS = makeLambdaStat(sw); swS->init("spmWrites", "Scratchpad word writes (ROI)"); coreStat->append(swS);
        auto dO = [this]() -> uint64_t { return dmaOps_ - roiDmaOps_; };
        auto dOS = makeLambdaStat(dO); dOS->init("dmaOps", "DMA block transfers (ROI)"); coreStat->append(dOS);
        auto dL = [this]() -> uint64_t { return dmaLines_ - roiDmaLines_; };
        auto dLS = makeLambdaStat(dL); dLS->init("dmaLines", "DMA lines moved (ROI)"); coreStat->append(dLS);
        auto dC = [this]() -> uint64_t { return dmaCycles_ - roiDmaCycles_; };
        auto dCS = makeLambdaStat(dC); dCS->init("dmaCycles", "Cycles the PE waited on DMA transfers (ROI)"); coreStat->append(dCS);
        auto cR = [this]() -> uint64_t { return cmdReads_ - roiCmdReads_; };
        auto cRS = makeLambdaStat(cR); cRS->init("dmaCmdReads", "DMA command-register reads (ROI)"); coreStat->append(cRS);
        auto cW = [this]() -> uint64_t { return cmdWrites_ - roiCmdWrites_; };
        auto cWS = makeLambdaStat(cW); cWS->init("dmaCmdWrites", "DMA command-register writes (ROI)"); coreStat->append(cWS);
        if (stkInSpm_) {
        auto kR = [this]() -> uint64_t { return stkReads_ - roiStkReads_; };
        auto kRS = makeLambdaStat(kR); kRS->init("spmStackReads", "Stack word reads in the scratchpad (ROI, in spmReads)"); coreStat->append(kRS);
        auto kW = [this]() -> uint64_t { return stkWrites_ - roiStkWrites_; };
        auto kWS = makeLambdaStat(kW); kWS->init("spmStackWrites", "Stack word writes in the scratchpad (ROI, in spmWrites)"); coreStat->append(kWS);
        }
        auto kB = [this]() -> uint64_t { return std::max<uint64_t>(stkSpanPrev_, stkMaxT_ >= stkMinT_ ? stkMaxT_ + 8 - stkMinT_ : 0); };   // (1.13.2): over the PE's stacks
        if (mpiCopy_ == 1) {   // (1.13.2): the message engine
        auto eO = [this]() -> uint64_t { return engOps_ - roiEngOps_; };
        auto eOS = makeLambdaStat(eO); eOS->init("mpiEngOps", "Message-engine commands (ROI)"); coreStat->append(eOS);
        auto eL = [this]() -> uint64_t { return engLines_ - roiEngLines_; };
        auto eLS = makeLambdaStat(eL); eLS->init("mpiEngLines", "Lines through the message engine's line buffer (ROI)"); coreStat->append(eLS);
        auto eC = [this]() -> uint64_t { return engCycles_ - roiEngCycles_; };
        auto eCS = makeLambdaStat(eC); eCS->init("mpiEngCycles", "Cycles the PE waited on its message engine (ROI)"); coreStat->append(eCS);
        }
        auto kBS = makeLambdaStat(kB); kBS->init("stackSpanBytes", "Own stack span the PE touched (ROI, bytes): what pim.pe.spm_stack_bytes must hold"); coreStat->append(kBS);
    }

    // 1.8.7: explicit post-ROI protocol-tail RECEIPT for co-sim MPI (device PEs
    // are the MPI ranks; the collective tail is device-resident work that stays
    // in 'cycles' -- this line only exposes its magnitude). Read from the fixed
    // global array (indexed by this PE's global core index srcId_), NOT a Core
    // member, to keep Core's object layout byte-identical.
    //
    // Emitted ONLY in a co-sim run (host + device cores coexist). In a
    // device-scope run every core is an ALU PE, protocolTail is always 0, and
    // appending an extra LambdaStat here would shift heap layout and perturb the
    // contention sim's address-ordered tie-breaking.
    /* 1.11.57 (latent F031): what that perturbation is and is NOT. This note
     * used to finish "-- breaking device-scope bit-identity vs the 1.6/1.8.6
     * baseline", a guarantee D14 withdrew. core.h states the honest form: SAME
     * BINARY plus same config reproduces bit-identically, always; a DIFFERENT
     * BUILD of the same source may drift a few cycles (6 cycles measured on
     * identical 1.11.15 source). So the reason to keep the stat conditional is
     * that it perturbs a cross-build comparison that is already only
     * approximately stable -- not that it breaks an exact guarantee the
     * project no longer makes. */
    // zinfo->cores is fully populated
    // before this initStats pass (init.cpp), so the host-core probe is safe.
    bool cosimRun = false;
    for (uint32_t c = 0; c < zinfo->numCores; c++)
        if (zinfo->cores[c] &&
            (zinfo->cores[c]->asInOrderCore() || zinfo->cores[c]->asOOOCore())) {
            cosimRun = true; break;
        }
    if (cosimRun) {
        uint32_t sid = srcId_;
        auto xt = [sid]() -> uint64_t { return g_mpiProtocolTailCyc[sid]; };
        auto protocolTailStat = makeLambdaStat(xt);
        protocolTailStat->init("protocolTail", "Post-ROI MPI inter-PE collective tail cycles (device-resident)");
        coreStat->append(protocolTailStat);
        /* 1.12.3: the kernel-window receipt beside the tail,
         * in the SAME basis as 'cycles' (ROI-relative: the opener's pre-ROI
         * cycles are rebased out of its 'cycles' line, so the receipt is
         * derived from that line, not from the raw marker). For a marked
         * rank roiCycles + protocolTail == cycles exactly; 0 for an unmarked
         * rank. The consumer (src/main.cpp) prices the device over cycles
         * minus the tail; this line lets a reader of the dump see the window. */
        auto xr = [this, sid]() -> uint64_t {
            if (g_mpiRoiCyc[sid] == 0) return 0;   // never marked
            uint64_t c = roiBusyCycles(), t = g_mpiProtocolTailCyc[sid];   // 1.12.18: same basis as 'cycles' (busy)
            return (c > t) ? (c - t) : 0;
        };
        auto roiCyclesStat = makeLambdaStat(xr);
        roiCyclesStat->init("roiCycles", "Kernel-window cycles: PE cycles at its closing-barrier marker (= cycles - protocolTail; 0 = unmarked rank, window is the whole run)");
        coreStat->append(roiCyclesStat);
    }

    parentStat->append(coreStat);
}

void ALUCore::contextSwitch(int32_t gid) {
    if (gid == -1) {
        // No gid switch, just sync
    }
}

void ALUCore::join() {
    /* 1.12.18 (sync to waker): re-base the phase
     * budget on the clock, do not grant one. This was phaseEndCycle +=
     * phaseLength on every join: a PE that left mid-phase came back with
     * its unused remainder PLUS a fresh full phase, so each wait handed it
     * up to 2 x phaseLength of its own cycles in one global phase and the
     * ROI elapsed time on the phase clock depended on phaseLength. Now the
     * core runs to the end of the grid phase its clock is in (the phase it
     * left in, or -- after syncToWaker -- its waker's). With the futex
     * syscall blacklisted (scheduler.cpp: the synthetic PC 0x1000+202 makes
     * EVERY futex a real leave/join, wakes and EAGAIN returns included),
     * such a non-blocking leave/join now costs zero simulated time. */
    phaseEndCycle = gridPhaseEnd(curCycle);
}

uint64_t ALUCore::gridPhaseEnd(uint64_t c) {   // 1.12.18 (sync to waker), see alu_core.h
    return pimidDevEnd(pimidDevPhaseOf(c) + 1);   // (1.12.277): the device's phase (zsim.h); (1.14.0): its exact boundaries
}

/* 1.12.18 (model the lock word), see core.h: the
 * same re-base as syncToWaker -- the clock moves to the releaser's release
 * and the PE runs to the end of the grid phase that clock is in. The jump is
 * waiting, not activity: it is kept out of 'cycles' (roiBusyCycles). */
uint64_t ALUCore::syncToLock(uint64_t t) {
    if (t <= curCycle) return 0;
    const uint64_t skip = t - curCycle;
    lockSyncCycles += skip; lockSyncs++;
    curCycle = t;
    phaseEndCycle = gridPhaseEnd(curCycle);
    return skip;
}

uint64_t ALUCore::syncToWaker(uint64_t t) {   // 1.12.18, see core.h
    uint64_t skip = 0;
    if (t > curCycle) {
        skip = t - curCycle;
        syncSkip_ += skip; wakeSyncs_++;
        curCycle = t;
        phaseEndCycle = gridPhaseEnd(curCycle);
    }
    return skip;
}

// Basic block execution - only ALU operations, NO memory
inline void ALUCore::bbl(BblInfo* bblInfo) {
    /* (1.14.19) the PuM fallback window is untimed. */
    if (unlikely(pimid::pumEngine().emuActive())) return;   /* neither charged nor counted */
    if (unlikely(g_ffPreRoi)) {   // (1.13.3) the pre-ROI fast phase (core.h): g_ffCpi cycles per instruction, nothing simulated
        instrs += bblInfo->instrs;
        curCycle += (uint64_t)bblInfo->instrs * g_ffCpi;   // the PE's own clock, as addDelay
        return;
    }
    instrs += bblInfo->instrs;
        { /* 1.11.8 PG residency. 1.11.18: an INJECTED timing charge is a
           * WAIT (barrier/flush/launch), not retirement -- marking it
           * active credited the very windows power gating exists for as
           * busy, so a co-sim PE could never show idle residency. */
          if (!bblInfo->synth) { uint64_t _ph = zinfo->numPhases;
              pgAct.touch(_ph); zinfo->pgres.anyCore.touch(_ph); zinfo->pgres.hostUnion.touch(_ph); } }
        mixAdd(bblInfo);  // 1.11.10 measured instruction mix
        if (!coreHasFpu_ && coreFpEmulCycles_ &&
            bblInfo->nFp) {   // 1.11.11: soft-float on an FPU-less element
            curCycle += (uint64_t)bblInfo->nFp * coreFpEmulCycles_;
        }

    // Datapath mode: bit-serial charges ~W bit-steps per op (cost proportional to
    // operand width, W-bit op = W single-bit steps); bit-parallel (default) charges
    // one step regardless of width, like a full-width ALU. So bit_serial = false
    // leaves compute cost independent of operand_width (backward-compatible).
    if (unlikely(cu_ != nullptr)) {   // (1.14.20) the class-aware cost replaces the uniform one below
        curCycle += chargeCompute(cuBlockCost(bblInfo) * computeFactor / throughputFactor);
        return;
    }
    uint64_t steps = bitSerial ? (uint64_t)std::max(operandWidth, 1) : 1ull;
    /* 1.11.94: carry the fraction across blocks
     * (chargeCompute in alu_core.h) instead of truncating per block. On the
     * defaults (computeFactor 1.0, throughputFactor 1.0, steps 1 or the
     * integer operandWidth) the product is an exact integer in double, the
     * carry stays exactly 0.0, floor() returns the product itself, and the
     * charged cycles are the same integer as the old truncation. */
    curCycle += chargeCompute(bblInfo->instrs * computeFactor * steps / throughputFactor);
}

// Static callback functions for Pin instrumentation
void ALUCore::BblFunc(THREADID tid, ADDRINT bblAddr, BblInfo* bblInfo) {
    ALUCore* core = static_cast<ALUCore*>(cores[tid]);
    core->bbl(bblInfo);

    // Timing simulation only within phases
    while (core->curCycle > core->phaseEndCycle) {
        core->phaseEndCycle = pimidDevNext(core->phaseEndCycle);   // (1.12.277): the device's phase (zsim.h); (1.14.0): exact
        uint32_t cid = getCid(tid);

        // NOTE: TakeBarrier may take ownership of the core, and so it will be used by some other thread.
        // If TakeBarrier context-switches us, the *only* safe option is to return immediately after we
        // detect this, or we can race and corrupt core state.
        uint32_t newCid = TakeBarrier(tid, cid);
        if (newCid != cid) break; /*context-switch*/
        /* (1.12.188): held by the cut hold: take the next barrier without running, the clock frozen */
        while (cid < MAX_THREADS && g_peCutHold[cid].load(std::memory_order_acquire)) {
            newCid = TakeBarrier(tid, cid);
            if (newCid != cid) break;
        }
        if (newCid != cid) break; /*context-switch*/
    }
}

// Load -- local: accessFactor cycles; remote: accessFactor + MI hierarchy
// traversal. ONE rule everywhere: a device PE's accesses go through ITS OWN
// device model (the PE-MI), in device scope and co-sim alike. The only
// exception is a DMA window (dmaWindow_): the staging copy's bulk cost is
// already charged on the host-device link, so the loop charges flat cost.
void ALUCore::LoadFunc(THREADID tid, ADDRINT addr) {
    ALUCore* core = static_cast<ALUCore*>(cores[tid]);
    if (unlikely(pimid::pumEngine().emuActive())) return;   // (1.14.19) untimed fallback
    if (core->spmCap_ && !core->stkInSpm_) core->peekStack(addr);   // 1.12.18: stack: dram, measured only
    if (core->inSpm(addr)) {   // 1.12.18: the scratchpad, never the memory interface
        core->curCycle += core->chargeAccess() + core->chargeSpm();
        core->spmReads_++;
        return;
    }
    if (core->inCmd(addr)) {   // 1.12.18: the DMA engine's command registers
        core->curCycle += core->chargeAccess();
        core->cmdReads_++;
        return;
    }
    if (core->stkInSpm_ && core->inStack(addr)) {   // 1.12.18: the PE's own stack, in the scratchpad (stack: spm)
        core->curCycle += core->chargeAccess() + core->chargeSpm();
        core->spmReads_++; core->stkReads_++;
        return;
    }
    if (unlikely(core->xl_ != nullptr)) core->xlTranslate(addr, false);   // (1.14.21) PE-side address translation (translation.h)
    Address lineAddr = addr >> lineBits;
    if (!core->mi_ || core->dmaWindow_ || core->mi_->isLocalAddress(lineAddr)) {
        // No MI, DMA window, or local address: direct array access cost
        core->curCycle += core->chargeAccess();  // 1.11.94: carried fraction
    } else {
        // Remote: PE overhead + hierarchy traversal via MI
        core->curCycle += core->chargeAccess();  // 1.11.94: carried fraction
        MESIState state = I;
        MemReq req = {lineAddr, GETS, 0, &state, core->curCycle, nullptr, state, core->srcId_, 0};
        core->curCycle = core->mi_->access(req);
    }
}

void ALUCore::StoreFunc(THREADID tid, ADDRINT addr) {
    ALUCore* core = static_cast<ALUCore*>(cores[tid]);
    if (unlikely(pimid::pumEngine().emuActive())) return;   // (1.14.19) untimed fallback
    if (core->spmCap_ && !core->stkInSpm_) core->peekStack(addr);   // 1.12.18: stack: dram, measured only
    if (core->inSpm(addr)) {   // 1.12.18: the scratchpad, never the memory interface
        core->curCycle += core->chargeAccess() + core->chargeSpm();
        core->spmWrites_++;
        return;
    }
    if (core->inCmd(addr)) {   // 1.12.18: the DMA engine's command registers
        core->curCycle += core->chargeAccess();
        core->cmdWrites_++;
        return;
    }
    if (core->stkInSpm_ && core->inStack(addr)) {   // 1.12.18: the PE's own stack, in the scratchpad (stack: spm)
        core->curCycle += core->chargeAccess() + core->chargeSpm();
        core->spmWrites_++; core->stkWrites_++;
        return;
    }
    if (unlikely(core->xl_ != nullptr)) core->xlTranslate(addr, true);   // (1.14.21) PE-side address translation (translation.h)
    Address lineAddr = addr >> lineBits;
    if (!core->mi_ || core->dmaWindow_ || core->mi_->isLocalAddress(lineAddr)) {
        core->curCycle += core->chargeAccess();  // 1.11.94: carried fraction
    } else {
        core->curCycle += core->chargeAccess();  // 1.11.94: carried fraction
        MESIState state = I;
        MemReq req = {lineAddr, GETX, 0, &state, core->curCycle, nullptr, state, core->srcId_, 0};
        core->curCycle = core->mi_->access(req);
    }
}

void ALUCore::PredLoadFunc(THREADID tid, ADDRINT addr, BOOL pred) {
    if (pred) {
        ALUCore* core = static_cast<ALUCore*>(cores[tid]);
        if (core->spmCap_ && !core->stkInSpm_) core->peekStack(addr);   // 1.12.18: stack: dram, measured only
        if (core->inSpm(addr)) {   // 1.12.18: the scratchpad, never the memory interface
            core->curCycle += core->chargeAccess() + core->chargeSpm();
            core->spmReads_++;
            return;
        }
        if (core->inCmd(addr)) {   // 1.12.18: the DMA engine's command registers
            core->curCycle += core->chargeAccess();
            core->cmdReads_++;
            return;
        }
        if (core->stkInSpm_ && core->inStack(addr)) {   // 1.12.18: the PE's own stack, in the scratchpad (stack: spm)
            core->curCycle += core->chargeAccess() + core->chargeSpm();
            core->spmReads_++; core->stkReads_++;
            return;
        }
        if (unlikely(core->xl_ != nullptr)) core->xlTranslate(addr, false);   // (1.14.21) PE-side address translation (translation.h)
        Address lineAddr = addr >> lineBits;
        if (!core->mi_ || core->dmaWindow_ || core->mi_->isLocalAddress(lineAddr)) {
            core->curCycle += core->chargeAccess();  // 1.11.94: carried fraction
        } else {
            core->curCycle += core->chargeAccess();  // 1.11.94: carried fraction
            MESIState state = I;
            MemReq req = {lineAddr, GETS, 0, &state, core->curCycle, nullptr, state, core->srcId_, 0};
            core->curCycle = core->mi_->access(req);
        }
    }
}

void ALUCore::PredStoreFunc(THREADID tid, ADDRINT addr, BOOL pred) {
    if (pred) {
        ALUCore* core = static_cast<ALUCore*>(cores[tid]);
        if (core->spmCap_ && !core->stkInSpm_) core->peekStack(addr);   // 1.12.18: stack: dram, measured only
        if (core->inSpm(addr)) {   // 1.12.18: the scratchpad, never the memory interface
            core->curCycle += core->chargeAccess() + core->chargeSpm();
            core->spmWrites_++;
            return;
        }
        if (core->inCmd(addr)) {   // 1.12.18: the DMA engine's command registers
            core->curCycle += core->chargeAccess();
            core->cmdWrites_++;
            return;
        }
        if (core->stkInSpm_ && core->inStack(addr)) {   // 1.12.18: the PE's own stack, in the scratchpad (stack: spm)
            core->curCycle += core->chargeAccess() + core->chargeSpm();
            core->spmWrites_++; core->stkWrites_++;
            return;
        }
        if (unlikely(core->xl_ != nullptr)) core->xlTranslate(addr, true);   // (1.14.21) PE-side address translation (translation.h)
        Address lineAddr = addr >> lineBits;
        if (!core->mi_ || core->dmaWindow_ || core->mi_->isLocalAddress(lineAddr)) {
            core->curCycle += core->chargeAccess();  // 1.11.94: carried fraction
        } else {
            core->curCycle += core->chargeAccess();  // 1.11.94: carried fraction
            MESIState state = I;
            MemReq req = {lineAddr, GETX, 0, &state, core->curCycle, nullptr, state, core->srcId_, 0};
            core->curCycle = core->mi_->access(req);
        }
    }
}

/* (1.13.3) the pre-ROI fast phase (core.h ffAccess): the side effects LoadFunc and StoreFunc have besides the time --
 * the stack's span (stack: dram), the stack's ownership (stack: spm, inStack), and the page's first-touch claim in the
 * memory interface (addrToUnit, which isLocalAddress and access both reach) -- in the same order, with no cycle charged
 * and nothing counted. An access the detailed path keeps off the memory interface (the scratchpad, the command block,
 * the stack in the scratchpad, a DMA window) claims nothing here either. */
bool ALUCore::ffAccess(uint64_t addr) {
    if (spmCap_ && !stkInSpm_) peekStack(addr);
    if (inSpm(addr) || inCmd(addr)) return true;
    if (stkInSpm_ && inStack(addr)) return true;
    if (xl_) xlTouchFf(addr);   // (1.14.21) the page's entry as the earlier accesses leave it
    if (mi_ && !dmaWindow_) (void)mi_->unitOfLine((Address)(addr >> lineBits));
    return true;
}

/* 1.12.18: the kernel binds (or with bytes 0 releases) the RAM it allocated
 * for this PE's scratchpad, and the 64-byte block that holds its DMA engine's
 * command registers (0 = none, core staging). Refused on a PE without a
 * scratchpad, and refused when the RAM is larger than the configured capacity
 * or the command block overlaps it. */
bool ALUCore::inStack(ADDRINT a) {
    const uint64_t x = (uint64_t)a;
    if (stkHi_ == 0) {
        if (!mi_ || !mi_->ownsStack(x, &stkLo_, &stkHi_)) return false;
        info("%s: stack [0x%lx, 0x%lx) is this PE's: priced in its scratchpad", name.c_str(),
             (unsigned long)stkLo_, (unsigned long)stkHi_);
    }
    if (x - stkLo_ >= stkHi_ - stkLo_) return false;
    /* (1.12.205): a co-simulation rank's post-ROI tail (g_peTailRun) is outside the ROI: its stack is neither in the
     * span the PE reports (put back at the window-close marker, restoreActivity) nor checked against the reserve.
     * It was checked, so a collective of the tail (gemv's closing MPI_Reduce) stopped the run. */
    if (srcId_ < MAX_THREADS && g_peTailRun[srcId_]) return true;
    if (x < stkMinT_) stkMinT_ = x;
    if (x > stkMaxT_) stkMaxT_ = x;
    if (stkMaxT_ + 8 - stkMinT_ > stkReserve_ && roiBegun_ && !zinfo->terminationConditionMet)   // (1.12.199): see roiBegun_
        panic("%s: the stack spans %lu bytes in the ROI, more than its scratchpad reserve "
              "pim.pe.spm_stack_bytes = %lu (the stack in the scratchpad: pim.pe.stack auto or spm): raise "
              "spm_stack_bytes, and spm_bytes with it, or keep the stack in DRAM (pim.pe.stack: dram)",
              name.c_str(), (unsigned long)(stkMaxT_ + 8 - stkMinT_), (unsigned long)stkReserve_);
    return true;
}

/* stack: dram -- the access goes to the memory interface, which claims the
 * stack (1.12.17); the PE only records the span it touches. */
void ALUCore::peekStack(ADDRINT a) {
    const uint64_t x = (uint64_t)a;
    if (stkHi_ == 0 && (!mi_ || !mi_->stackOwned(x, &stkLo_, &stkHi_))) return;
    if (x - stkLo_ >= stkHi_ - stkLo_) return;
    if (srcId_ < MAX_THREADS && g_peTailRun[srcId_]) return;   // (1.12.205): see inStack
    if (x < stkMinT_) stkMinT_ = x;
    if (x > stkMaxT_) stkMaxT_ = x;
}

/* 1.12.18: at roi_begin the PE running the thread claims the stack under its
 * stack pointer (the 1.12.17 first-touch claim, made at that point): a thread
 * that only touches its own frame above that pointer (a serial main) owns it
 * all the same. */
void ALUCore::spmOwnStack(uint64_t sp) {
    if (!spmCap_ || stkHi_ || !mi_ || sp < 8) return;
    if (!stkInSpm_) {   // stack: dram -- measured only; ownership and placement stay as in 1.12.17
        PEMemoryInterface::stackRange(sp - 8, &stkLo_, &stkHi_);
        return;
    }
    if (mi_->ownsStack(sp - 8, &stkLo_, &stkHi_))
        info("%s: stack [0x%lx, 0x%lx) is this PE's: priced in its scratchpad", name.c_str(),
             (unsigned long)stkLo_, (unsigned long)stkHi_);
}

/* (1.13.2) OS mode: libpimid declares the PE's own stack at the PE's entry (an OpenMP PE's block, a continuation's
 * thread stack); a guest's processes have no stack registry here, where user mode claims the stack mapping under the
 * stack pointer (spmOwnStack). A PE runs many stacks over a run: each one's span is checked against the reserve on its
 * own, and the report gives the largest. With the stack in DRAM the span is only measured. */
void ALUCore::spmClaimStack(uint64_t lo, uint64_t hi) {
    if (!spmCap_ || hi <= lo) return;
    if (stkMaxT_ >= stkMinT_ && stkMaxT_ + 8 - stkMinT_ > stkSpanPrev_) stkSpanPrev_ = stkMaxT_ + 8 - stkMinT_;
    stkMinT_ = ~0ull; stkMaxT_ = 0;
    if (stkLo_ != lo || stkHi_ != hi) {
        stkLo_ = lo; stkHi_ = hi;
        if (stkInSpm_)
            info("%s: stack [0x%lx, 0x%lx) is this PE's: priced in its scratchpad", name.c_str(),
                 (unsigned long)stkLo_, (unsigned long)stkHi_);
    }
}

bool ALUCore::spmBind(uint64_t lo, uint64_t bytes, uint64_t cmd) {
    if (bytes == 0) { spmLo_ = spmHi_ = cmdLo_ = cmdHi_ = 0; return true; }
    if (spmCap_ == 0 || bytes > spmBufferCap()) return false;
    if (cmd && cmd < lo + bytes && cmd + 64 > lo) return false;
    spmLo_ = lo; spmHi_ = lo + bytes;
    cmdLo_ = cmd; cmdHi_ = cmd ? cmd + 64 : 0;
    return true;
}

/* 1.12.18: one DMA block transfer between DRAM and the scratchpad. The engine
 * issues the block's lines through this PE's memory interface in address
 * order at the interface's service rate (its bandwidth at the PE clock), and the
 * PE waits for the last one: the transfer costs the DRAM and network time the
 * memory model measures, and no PE instructions. The caller (the plugin) then
 * moves the bytes. false = no DMA engine here (core staging, or none). */
bool ALUCore::spmDma(uint64_t dst, uint64_t src, uint64_t bytes, bool toDram) {
    if (spmMode_ != 1 || spmCap_ == 0 || spmHi_ == spmLo_) return false;
    const uint64_t spmSide = toDram ? src : dst, dramSide = toDram ? dst : src;
    if (spmSide < spmLo_ || spmSide + bytes > spmHi_)
        panic("%s: DMA block [0x%lx, +%lu) is not inside the bound scratchpad [0x%lx, 0x%lx)",
              name.c_str(), (unsigned long)spmSide, (unsigned long)bytes,
              (unsigned long)spmLo_, (unsigned long)spmHi_);
    if (dramSide < spmHi_ && dramSide + bytes > spmLo_)
        panic("%s: DMA memory side [0x%lx, +%lu) overlaps the scratchpad", name.c_str(),
              (unsigned long)dramSide, (unsigned long)bytes);
    if (!mi_)
        panic("%s: a scratchpad DMA needs the PE memory interface (no device memory hierarchy is wired)", name.c_str());
    if (bytes == 0) return true;
    const double gap = mi_->lineIssueGapCycles();
    if (gap <= 0.0)
        panic("%s: a scratchpad DMA needs the memory interface's bandwidth, and none is configured", name.c_str());
    if (xl_) xlDma(dramSide, bytes, toDram);   // (1.14.21) the memory side's pages, translated once each
    const uint64_t start = curCycle + chargeAccess();   // the DMA command is one access instruction
    const Address first = dramSide >> lineBits, last = (dramSide + bytes - 1) >> lineBits;
    uint64_t done = start;
    uint64_t i = 0;
    /* (1.12.111): an SRAM/NVM line waits for its bank in the memory interface's bank model
     * (reads and writes, at the bank's own access and write time); the engine issues at
     * the interface's rate. 1.12.90 spaced writes to a unit here, at the previous
     * write's return time (bank time plus the network). */
    DramEpochReplay::dmaBurst(true);   // (1.12.189): the lines below are one transfer
    for (Address l = first; l <= last; l++, i++) {
        MESIState state = I;
        uint64_t issue = start + (uint64_t)std::floor((double)i * gap);
        MemReq req = {l, toDram ? GETX : GETS, 0, &state, issue, nullptr, state, srcId_, 0};
        PEMemoryInterface::dmaLine() = i ? 2 : 1;   // (1.14.38): the block's first line, a later one
        uint64_t t = mi_->access(req);
        if (t > done) done = t;
    }
    PEMemoryInterface::dmaLine() = 0;
    DramEpochReplay::dmaBurst(false);
    const uint64_t words = (bytes + 7) / 8;   // the RAM side: one access per 8-byte word
    if (toDram) spmReads_ += words; else spmWrites_ += words;
    dmaOps_++;
    dmaLines_ += i;
    dmaCycles_ += done - curCycle;
    curCycle = done;
    return true;
}

/* (1.14.19) one PuM operation: the command-level model prices the call on this
 * PE's clock. The address block is in the guest's memory (user mode shares the
 * address space). -ENOTSUP: there is no command model for this cell (factor
 * model selected); -EINVAL: malformed block, an operand outside the arena
 * when the arena is required, or an unsupported width. */
int ALUCore::pumOp(pimid::PimidPumParams* p) {
    if (!p || p->magic != pimid::kPumMagic || p->version != 1) return -EINVAL;
    if (!zinfo->hierarchy.pumCommand) return -ENOTSUP;
    if (!mi_) return -ENOTSUP;
    if (!pimid::pumEngine().configured() || !pimid::pumEngine().tech().valid) return -ENOTSUP;
    if (!p->dst || !p->bytes) return -EINVAL;
    if (zinfo->hierarchy.pumRequireAlloc) {
        if (!pimid::pumEngine().inArena(p->dst, p->bytes)) return -EINVAL;
        if (p->src_a && !pimid::pumEngine().inArena(p->src_a, p->bytes)) return -EINVAL;
        if (p->src_b && !pimid::pumEngine().inArena(p->src_b, p->bytes)) return -EINVAL;
    }
    pimid::PumRequest r;
    r.op = p->op;
    r.dst = p->dst; r.srcA = p->src_a; r.srcB = p->src_b;
    r.bytes = p->bytes; r.width = p->width; r.flags = p->flags;
    const uint32_t du = mi_->unitOfLine((Address)(p->dst >> lineBits));
    r.unit = du;
    const uint32_t au = p->src_a ? mi_->unitOfLine((Address)(p->src_a >> lineBits)) : du;
    const uint32_t bu = p->src_b ? mi_->unitOfLine((Address)(p->src_b >> lineBits)) : du;
    uint32_t dsub = 0;
    mi_->pumUnitPosition(du, r.bank, r.channel, &dsub);

    const auto& pt = pimid::pumEngine().tech();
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

    uint32_t dslot = 0, aslot = 0, bslot = 0;
    uint64_t drow = 0, arow = 0, brow = 0;
    uint32_t dupos = du;
    mi_->pumTrafficPosition(p->dst, dupos, dslot, drow);
    r.slot = dslot; r.row = drow;
    const uint32_t dSub = subOfPos(du, drow);
    r.subarray = dSub;

    uint32_t duEnd = du, dslotEnd = 0; uint64_t drowEnd = drow;
    mi_->pumTrafficPosition(p->dst + p->bytes - 1, duEnd, dslotEnd, drowEnd);
    const uint32_t dSubEnd = subOfPos(duEnd, drowEnd);
    const bool dstSameBank = sameBankOf(du, dslot, duEnd, dslotEnd);
    const bool dstSingleSub = dstSameBank && (pl == 0 ? (duEnd == du) : true) && (dSub == dSubEnd);

    bool aSameBank = true, aSingleSub = true, aSameSub = true;
    uint32_t aSub = dSub, aSubEnd = dSubEnd;
    if (p->src_a) {
        uint32_t au2 = au;
        mi_->pumTrafficPosition(p->src_a, au2, aslot, arow);
        r.srcUnit = au; r.srcSlot = aslot; r.srcRow = arow; r.srcRowKnown = true;
        uint32_t auEnd = au, aslotEnd = 0; uint64_t arowEnd = arow;
        mi_->pumTrafficPosition(p->src_a + p->bytes - 1, auEnd, aslotEnd, arowEnd);
        aSub = subOfPos(au, arow); aSubEnd = subOfPos(auEnd, arowEnd);
        aSameBank = sameBankOf(du, dslot, au, aslot) && sameBankOf(du, dslot, auEnd, aslotEnd);
        aSingleSub = sameBankOf(au, aslot, auEnd, aslotEnd) && (pl == 0 ? (auEnd == au) : true) && (aSub == aSubEnd);
        aSameSub = aSameBank && aSingleSub && (aSub == dSub);
    } else {
        arow = drow;
        r.srcUnit = du; r.srcSlot = dslot; r.srcRow = drow;
    }

    bool bSameBank = true, bSingleSub = true, bSameSub = true;
    uint32_t bSub = dSub, bSubEnd = dSubEnd;
    if (p->src_b) {
        uint32_t bu2 = bu;
        mi_->pumTrafficPosition(p->src_b, bu2, bslot, brow);
        r.srcBUnit = bu; r.srcBSlot = bslot; r.srcBRow = brow; r.srcBRowKnown = true;
        const uint64_t bBytes = (p->flags & pimid::PUM_F_BROADCAST)
            ? std::max<uint64_t>(1, p->width / 8) : p->bytes;
        uint32_t buEnd = bu, bslotEnd = 0; uint64_t browEnd = brow;
        mi_->pumTrafficPosition(p->src_b + bBytes - 1, buEnd, bslotEnd, browEnd);
        bSub = subOfPos(bu, brow); bSubEnd = subOfPos(buEnd, browEnd);
        bSameBank = sameBankOf(du, dslot, bu, bslot) && sameBankOf(du, dslot, buEnd, bslotEnd);
        bSingleSub = sameBankOf(bu, bslot, buEnd, bslotEnd) && (pl == 0 ? (buEnd == bu) : true) && (bSub == bSubEnd);
        bSameSub = bSameBank && bSingleSub && (bSub == dSub);
    } else {
        brow = drow;
        r.srcBUnit = du; r.srcBSlot = dslot; r.srcBRow = drow;
    }

    /* (1.14.19) Operands are co-located only if every operand (first and last
     * byte) shares dst's subarray, at any placement level; sameBank tracks
     * whether all operands share dst's bank (for LISA vs controller copy). */
    r.sameBank = dstSameBank && aSameBank && bSameBank;
    r.localOperands = dstSingleSub && aSameSub && bSameSub;
    if (r.sameBank) {
        uint32_t lo = std::min(dSub, dSubEnd), hi = std::max(dSub, dSubEnd);
        if (p->src_a) {
            lo = std::min(lo, std::min(aSub, aSubEnd));
            hi = std::max(hi, std::max(aSub, aSubEnd));
        }
        if (p->src_b) {
            lo = std::min(lo, std::min(bSub, bSubEnd));
            hi = std::max(hi, std::max(bSub, bSubEnd));
        }
        r.subLo = lo; r.subHi = hi; r.spanSet = true;
    }

    if (pimid::debugChecks() && zinfo->dramReplay && (pl == 0 || pl == 1)) {
        if (!dstSingleSub || !aSingleSub || !bSingleSub)
            zinfo->dramReplay->notePumOperandSpan();
    }
    /* (1.14.19) the ROI-relative stamp and epoch put the record on the replay's
     * axes; the copy traffic's lines are recorded at the same stamp.  The
     * engine charges the call and records one PuM record; nothing here ticks
     * the replay. */
    PEMemoryInterface::pumStampAndEpoch(srcId_, curCycle, r.epoch, r.stampCycles);
    r.core = srcId_;
    r.mi = mi_->mcIdOf();
    r.traffic = [this, epoch = r.epoch, stamp = r.stampCycles](uint64_t addr, uint64_t bytes, bool write) -> uint32_t {
        uint32_t cyc = 0;
        for (uint64_t off = 0; off < bytes; off += 64) {
            const uint64_t a = addr + off;
            uint32_t unit = 0, slot = 0; uint64_t row = 0;
            mi_->pumTrafficPosition(a, unit, slot, row);
            const uint32_t v = zinfo->dramReplay->serviceLatency(mi_->mcIdOf(), epoch, write);
            zinfo->dramReplay->record(epoch, stamp, unit, slot, row, a >> lineBits, write,
                                      mi_->mcIdOf(), v, false, srcId_, true);
            zinfo->dramReplay->notePumTraffic(write);   // (1.14.20): the PE-MI check's PuM part
            zinfo->dramReplay->notePriced(v > 0);
            cyc += v ? v : 1;
        }
        return cyc;
    };
    const pimid::PumResult res = pimid::pumEngine().submit(r, curCycle, (double)zinfo->freqMHz, zinfo->dramReplay);
    if (res.status) return res.status;
    curCycle += res.cycles;
    p->cycles = res.cycles;
    p->bytes_moved = res.copyBytes;
    if (unlikely(pimid::pumInferActive())) pimid::pumInferServed(srcId_, mi_, *p, r.localOperands, r.sameBank);   // (1.14.21)
    return 0;
}

/* (1.13.2): one command of the message engine (pim.pe.mpi_copy: engine), for pimid_mpi.cpp's one-copy transport. The
 * engine is the scratchpad's DMA engine moving memory to memory: its lines issue through this PE's memory interface at
 * the interface's service rate, each priced as a PE access (a line in another PE's memory is a request and a response
 * over the network, every line its bank's work in the DRAM replay), and the PE waits for the last one. kind 1: one line
 * write at dst (a message header or a FIN line, in a peer's endpoint); 2: a pull of bytes from src (another PE's buffer,
 * placed by srcOwner's mapping where that matters: workload.mpi_image_data per_rank) to dst (this PE's), after a read of
 * its descriptor line desc (the message header in the PE's own endpoint); 3: a copy of bytes within the PE's memory.
 * A line's write issues when its read returns; the reads issue at the service rate. One command is one access
 * instruction, as a DMA command. The caller (the plugin) moves the bytes. xl (OS mode): a line's guest-physical address
 * from its guest-virtual one, every page present. false: no engine here. */
bool ALUCore::mpiEngine(uint32_t kind, uint64_t dst, uint64_t src, uint64_t bytes, uint64_t desc,
                        const PEMemoryInterface* srcOwner, uint64_t (*xl)(uint64_t)) {
    auto lineOf = [xl](uint64_t a) -> Address { return (xl ? xl(a) : a) >> lineBits; };
    if (mpiCopy_ != 1 || !mi_ || kind < 1 || kind > 3) return false;
    const double gap = mi_->lineIssueGapCycles();
    if (gap <= 0.0)
        panic("%s: the message engine needs the memory interface's bandwidth, and none is configured", name.c_str());
    uint64_t start = curCycle + chargeAccess();   // the command is one access instruction
    uint64_t done = start, n = 0;
    DramEpochReplay::dmaBurst(true);   // (1.12.189): the lines below are one transfer
    if (desc) {   // a line read before the command: a pull's descriptor (the header), an inline header's payload
        MESIState st = I;
        MemReq rq = {lineOf(desc), GETS, 0, &st, start, nullptr, st, srcId_, 0};
        start = done = std::max(start, mi_->access(rq));
        n++;
    }
    if (kind == 1) {
        MESIState st = I;
        MemReq wq = {lineOf(dst), GETX, 0, &st, start, nullptr, st, srcId_, 0};
        done = std::max(done, mi_->access(wq));
        n++;
    } else if (bytes) {   // n: lines through the engine's line buffer (a read and its write are one)
        const Address s0 = src >> lineBits, s1 = (src + bytes - 1) >> lineBits;
        const Address d0 = dst >> lineBits, d1 = (dst + bytes - 1) >> lineBits;
        const uint64_t nS = s1 - s0 + 1, nD = d1 - d0 + 1, nL = std::max(nS, nD);
        uint64_t got = start;
        PEMemoryInterface::ImgOwner& io = PEMemoryInterface::imgOwner();
        const PEMemoryInterface::ImgOwner saved = io;
        if (kind == 2) io = PEMemoryInterface::ImgOwner{srcOwner, src, src + bytes};   // a pulled buffer is its owner's copy
        for (uint64_t i = 0; i < nL; i++) {
            const uint64_t issue = start + (uint64_t)std::floor((double)i * gap);
            if (i < nS) {
                MESIState st = I;
                MemReq rq = {lineOf((s0 + i) << lineBits), GETS, 0, &st, issue, nullptr, st, srcId_, 0};
                got = std::max(issue, mi_->access(rq));
            }
            if (i < nD) {
                MESIState st = I;
                MemReq wq = {lineOf((d0 + i) << lineBits), GETX, 0, &st, std::max(issue, got), nullptr, st, srcId_, 0};
                done = std::max(done, mi_->access(wq));
            }
            n++;
        }
        io = saved;
    }
    DramEpochReplay::dmaBurst(false);
    engOps_++;
    engLines_ += n;
    engCycles_ += done - curCycle;
    curCycle = done;
    return true;
}

// Return function pointers for Pin instrumentation
InstrFuncPtrs ALUCore::GetFuncPtrs() {
    InstrFuncPtrs f = {LoadFunc, StoreFunc, BblFunc, BranchFunc, PredLoadFunc, PredStoreFunc, FPTR_ANALYSIS, FlushFunc};
    /* (1.14.21) pim.pe.pum.infer: warn puts an observing wrapper in front of the calls; off leaves the table as it was */
    if (unlikely(pimid::pumInferActive())) pimid::pumInferWrap(f, srcId_, mi_);
    return f;
}

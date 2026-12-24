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

#include "mem_ctrls.h"
#include "dram_epoch_replay.h"   // 1.12.18
#include "store_skip.h"   // (1.14.27)
#include "zsim.h"

static SimpleMemory* s_loadMem = nullptr;   // (1.14.27): the host memory whose load store_read_skip asks for

SimpleMemory::SimpleMemory(uint32_t requestSize, uint32_t megacyclesPerSecond, uint32_t megabytesPerSecond, uint32_t _zeroLoadLatency, g_string& _name)
    : zeroLoadLatency(_zeroLoadLatency), name(_name)
{
    lastPhase = 0;

    double bytesPerCycle = ((double)megabytesPerSecond)/((double)megacyclesPerSecond);
    maxRequestsPerCycle = bytesPerCycle/requestSize;
    assert(maxRequestsPerCycle > 0.0);

    zeroLoadLatency = _zeroLoadLatency;

    smoothedPhaseAccesses = 0.0;
    curPhaseAccesses = 0;
    curLatency = zeroLoadLatency;

    futex_init(&updateLock);
}

void SimpleMemory::updateLatency() {
    uint32_t phaseCycles = (zinfo->numPhases - lastPhase)*(zinfo->phaseLength);
    if (phaseCycles < 10000) return; //Skip with short phases

    if (g_storeSkip) {   // (1.14.27)
        phaseLoad = ((double)curPhaseAccesses / (double)phaseCycles) / maxRequestsPerCycle;
        loadSum += phaseLoad; loadN++; if (phaseLoad > loadMax) loadMax = phaseLoad;
        s_loadMem = this;
    }
    smoothedPhaseAccesses =  (curPhaseAccesses*0.5) + (smoothedPhaseAccesses*0.5);
    double requestsPerCycle = smoothedPhaseAccesses/((double)phaseCycles);
    double load = requestsPerCycle/maxRequestsPerCycle;

    //Clamp load
    if (load > 0.95) {
        load = 0.95;
        profClampedLoads.inc();
    }

    double latMultiplier = 1.0 + 0.5*load/(1.0 - load); //See Pollancek-Khinchine formula
    curLatency = (uint32_t)(latMultiplier*zeroLoadLatency);

    uint32_t intLoad = (uint32_t)(load*100.0);
    profLoad.inc(intLoad);
    profUpdates.inc();

    curPhaseAccesses = 0;
    __sync_synchronize();
    lastPhase = zinfo->numPhases;
}

void SimpleMemory::flushWriteback(Address lineAddr, uint64_t cycle, uint32_t srcId) {   // 1.12.18 (bug 7)
    const Address gLine = globalLine(lineAddr);   // (1.12.147): the line's own address under a split
    if (hostReplay) (void)hostReplay->hostAccess(hostReplayMi, gLine, cycle, srcId, true, true);   // 1.12.18: the flush passes the wall-free clock
    profWrites.atomicInc();
    dqStats.count(gLine, lineBits, true);
    zinfo->pgres.hostMC.touch(zinfo->numPhases); zinfo->pgres.hostUnion.touch(zinfo->numPhases);
}

uint64_t SimpleMemory::coldReset() {
    futex_lock(&updateLock);
    lastPhase = 0; smoothedPhaseAccesses = 0.0; curPhaseAccesses = 0; curLatency = zeroLoadLatency;
    futex_unlock(&updateLock);
    return 0;
}

uint64_t SimpleMemory::access(MemReq& req) {
    return accessPriced(req, nullptr);
}

uint64_t SimpleMemory::lateRead(Address lineAddr, uint64_t cycle, uint32_t srcId) {   // (1.14.27)
    MESIState st = I;
    MemReq req = {lineAddr, GETS, 0, &st, cycle, nullptr, I, srcId, (uint32_t)MemReq::PF_TRAFFIC};
    return accessPriced(req, nullptr);
}

void SimpleMemory::dumpLoad() {   // (1.14.27)
    if (s_loadMem && s_loadMem->loadN) info("Host memory traffic over its peak, by phase: mean %.3f, largest %.3f, over %llu measured phases (what store_read_skip.from_load is compared with)",
                                            s_loadMem->loadSum / (double)s_loadMem->loadN, s_loadMem->loadMax, (unsigned long long)s_loadMem->loadN);
}

uint64_t SimpleMemory::accessPriced(MemReq& req, bool* byReplay) {
    if (byReplay) *byReplay = false;
    if (zinfo->numPhases > lastPhase) {
        futex_lock(&updateLock);
        //Recheck, someone may have updated already
        if (zinfo->numPhases > lastPhase) {
            updateLatency();
        }
        futex_unlock(&updateLock);
    }

    /* 1.12.18: the replayed controller's measured service
     * latency of this interface (host cycles: bank, row hit / miss / conflict,
     * queueing at the bank, refresh, turnaround, the burst) plus the host-path
     * adder replaces tRCD + tCAS + adder + the M/D/1 wait; the zero-load DRAM
     * time is not added again. A clean writeback (PUTS) is not an access. */
    uint32_t lat = curLatency;
    /* (1.12.147): behind an address split req.lineAddr is
     * the compacted controller-local line; the replayed controller (its own
     * address mapper over all channels) and the measured data statistics (a
     * read of the guest line) need the line's own address. Identical when the
     * controller is not split. */
    const Address gLine = globalLine(req.lineAddr);
    if (unlikely(StoreSkip::cur() != nullptr) && (req.type == GETX || (req.type == GETS && req.is(MemReq::PF_TRAFFIC)))) {   // (1.14.27): store_skip.h
        if (StoreSkip::cur()->take(gLine, req.lineAddr, req.type == GETX, phaseLoad, this)) {
            *req.state = (req.type == GETX) ? M : (req.is(MemReq::NOEXCL) ? S : E);
            if (byReplay) *byReplay = true;   // nothing to add in the weave phase
            return req.cycle;
        }
    }
    if (hostReplay && req.type != PUTS) {
        DramEpochReplay::setHostPrefetch(req.is(MemReq::PF_TRAFFIC));   // the record is a prefetch: no core waits for it
        const uint32_t v = hostReplay->hostAccess(hostReplayMi, gLine, req.cycle, req.srcId, req.type == PUTX);
        DramEpochReplay::setHostPrefetch(false);
        if (v > 0) {
            lat = hostPathCycles + hostReplay->chargeLast(v, false);   // (1.12.189): a refund lowers it
            if (byReplay) *byReplay = true;
        } else {
            /* (1.12.189): the analytical bootstrap's DRAM part (beyond the host-path adder) is recorded as the access's
             * charge, so it is reconciled like a replay-priced one */
            const uint32_t d = (lat > hostPathCycles) ? lat - hostPathCycles : 0;
            const uint32_t base = lat - d;
            lat = base + hostReplay->chargeLast(d, true, (refundFloor > base) ? refundFloor - base : 0);
        }
    }

    switch (req.type) {
        case PUTX:
            //Dirty wback
            profWrites.atomicInc();
            dqStats.count(gLine, lineBits, true);
            profTotalWrLat.atomicInc(lat);   // 1.12.18: the latency charged
            __sync_fetch_and_add(&curPhaseAccesses, 1);
            /* 1.11.18: a dirty writeback IS memory traffic
             * -- the controller is busy. 1.11.8 marked only GETS/GETX, so a
             * write-heavy phase could be credited as idle and power-gated.
             * (PUTS falls through below without marking: a clean writeback is
             * explicitly not a real access here.) */
            zinfo->pgres.hostMC.touch(zinfo->numPhases); zinfo->pgres.hostUnion.touch(zinfo->numPhases);
            //Note no break
        case PUTS:
            //Not a real access -- memory must treat clean wbacks as if they never happened.
            *req.state = I;
            break;
        case GETS:
            profReads.atomicInc();
            dqStats.count(gLine, lineBits, false);
            profTotalRdLat.atomicInc(lat);   // 1.12.18: the latency charged
            if (req.is(MemReq::PF_TRAFFIC)) { profPfReads.atomicInc(); profTotalPfLat.atomicInc(lat); }
            __sync_fetch_and_add(&curPhaseAccesses, 1);
            zinfo->pgres.hostMC.touch(zinfo->numPhases); zinfo->pgres.hostUnion.touch(zinfo->numPhases);  // 1.11.8 PG residency
            *req.state = req.is(MemReq::NOEXCL)? S : E;
            break;
        case GETX:
            profReads.atomicInc();
            dqStats.count(gLine, lineBits, false);
            profTotalRdLat.atomicInc(lat);   // 1.12.18: the latency charged
            __sync_fetch_and_add(&curPhaseAccesses, 1);
            zinfo->pgres.hostMC.touch(zinfo->numPhases); zinfo->pgres.hostUnion.touch(zinfo->numPhases);  // 1.11.8 PG residency
            *req.state = M;
            break;

        default: panic("!?");
    }
    return req.cycle + ((req.type == PUTS)? 0 /*PUTS is not a real access*/ : lat);
}

/* System mode: the host's memory request goes to the node its guest-physical line lands in (mem_ctrls.h) */
uint64_t GuestNodeRouter::access(MemReq& req) {
    auto& g = zinfo->guestMem;
    const int node = guestNodeOf((uint64_t)req.lineAddr << lineBits, nullptr);
    if (node < 0) {
        profOutside.atomicInc();
        const uint64_t n = __sync_fetch_and_add(&g.outside, 1);
        static const bool dbg = getenv("PIMID_DEBUG_GUESTMEM") != nullptr;   // the first requests outside both nodes
        if (dbg && n < 16) info("[guest-mem] request outside both nodes: line address 0x%lx (byte 0x%lx), type %d, source %u",
                                (unsigned long)req.lineAddr, (unsigned long)((uint64_t)req.lineAddr << lineBits), (int)req.type, req.srcId);
    }
    const int k = (node == 1) ? 1 : 0;
    const uint64_t resp = (k == 1 ? node1 : node0)->access(req);
    if (req.type == PUTX) { profWr[k].atomicInc(); __sync_fetch_and_add(&g.wr[k], 1); }
    else if (req.type == GETS || req.type == GETX) {
        const uint64_t lat = resp - req.cycle;
        profRd[k].atomicInc(); profRdLat[k].atomicInc(lat);
        __sync_fetch_and_add(&g.rd[k], 1); __sync_fetch_and_add(&g.rdLat[k], lat);
    }
    return resp;
}

/**
 * pe_memory_interface.h -- PE Memory Interface
 *
 * Each PE-MI is bound to a group of PEs and covers a defined set of memory
 * units (banks, subarrays, etc.).  Accesses within coverage are served locally;
 * accesses outside trigger hierarchy traversal to the authoritative PE-MI.
 *
 * M/D/1 queuing is always active for bandwidth contention modeling.
 * (The old SimplePEMemoryController and MD1PEMemoryController are merged.)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef PE_MEMORY_INTERFACE_H_
#define PE_MEMORY_INTERFACE_H_

#include <atomic>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <deque>
#include <unordered_set>
#include <unordered_map>
#include <mutex>
#include <cstring>   // (1.14.0) strcmp (mapCountOn)
#include "g_std/g_string.h"
#include "garnet_network.h"
#include "common/debug_checks.h"   // (1.12.264): the shared bank wait's counters
#include "noc_wire_data.h"   // (measured wire activity)
#include "memory_hierarchy.h"
#include "hierarchy_util.h"
#include "sparse_htree.h"
#include "dram_epoch_replay.h"   // 1.11.98
#include "one_line.h"
#include "pimid_noc_shm.h"
#include <cstdlib>
#include "pad.h"
#include "stats.h"
#include "zsim.h"
#include "dq_data_stats.h"   // (measured termination duty)
#include "translation.h"     // (1.14.21): PE-side address translation: the page-table region
#include "bus_calendar.h"    // (1.14.21): the DRAM's shared buses, analytical calendars

/**
 * PE Memory Interface: coverage routing + hierarchy traversal + M/D/1 queuing.
 * Supports both contiguous [start, end) and non-contiguous coverage sets.
 */
class PEMemoryInterface : public MemObject {
protected:
    g_string name_;
    uint32_t mcId_;
    uint32_t coverageStart_;  // [start, end) unit range (contiguous fast path)
    uint32_t coverageEnd_;
    uint32_t totalUnits_;     // total units at placement level

    // Non-contiguous coverage support
    bool nonContiguous_ = false;
    std::vector<uint32_t> coverageSet_;  // sorted for binary search

    // Connection mode link latency
    uint32_t localLinkLat_ = 0;  // additional PE<->mem hop for SEPARATE_ENDPOINTS
    std::map<uint64_t, uint64_t> busBusy_;   // (1.12.257): the element's local bus, its booked slots (start -> end)
    /* (1.12.266): memory.write_buffer_entries -- posted writes, with read priority and read forwarding. The element's
     * controller acknowledges a write inside its slot when it has taken the write into its write buffer. The write
     * crosses the path to its bank and waits there, booked after the work already at the bank. The bank serves reads
     * first: a read that arrives while posted writes wait for its bank (booked, not yet started) is served ahead of
     * them, and they start after it; a write that has started is not interrupted. While more than 80% of the entries
     * are taken, the oldest writes keep their place (a read waits for them) until at most 80% would remain (PreSET's
     * baseline controller, Qureshi et al., ISCA 2012, Table 1: read priority while the write queue is under 80% full).
     * A read of a line a buffered write holds is answered by the controller from the buffer (ibid., Sec. 4.1: a read
     * of a line pending in the write queue is serviced by the write queue), with no path or bank access. A write that
     * finds every entry taken waits for the earliest to complete; an entry completes when its write's blocking
     * acknowledgement would have reached the element. All of it is this interface's own state, under bankLock_, taken
     * in its accesses' order. */
    struct WbEntry { uint64_t line; uint32_t unit; double start, end; uint64_t done; bool fixed; };
    std::map<uint64_t, WbEntry> wb_;                      // the buffer's entries, by age (id)
    std::set<std::pair<uint64_t, uint64_t>> wbByDone_;    // (completion, id)
    std::unordered_map<uint64_t, uint32_t> wbLines_;      // line -> entries holding it
    struct WbBank { double fixedEnd = 0.0; std::deque<uint64_t> q; };   // the end of a bank's committed work; its waiting writes
    std::unordered_map<uint32_t, WbBank> wbBank_;
    uint64_t wbNext_ = 0, wbLast_ = ~0ull;                // the next id; the entry the current write's booking made
    bool wbPostThis_ = false;                             // the access being priced is a write the controller posts
    Counter profWbPosted_, profWbFull_, profWbFullCycles_;
    Counter profWbFwd_, profWbPrio_, profWbPrioCycles_, profWbKept_;   // (1.12.266): under PIMID_DEBUG_CHECKS
    bool wbDbg_ = false;
    void wbSetDone(uint64_t id, WbEntry& e, uint64_t done) {
        wbByDone_.erase(std::make_pair(e.done, id));
        e.done = done;
        wbByDone_.insert(std::make_pair(e.done, id));
    }
    /* (1.12.266): the waiting writes of bank b that have started by t are committed: no read goes ahead of them any more */
    void wbCommit(WbBank& b, double t) {
        while (!b.q.empty()) {
            auto it = wb_.find(b.q.front());
            if (it != wb_.end()) {
                if (it->second.start > t) break;
                it->second.fixed = true;
                if (it->second.end > b.fixedEnd) b.fixedEnd = it->second.end;
            }
            b.q.pop_front();
        }
    }
    /* (1.12.266): the entries complete by t leave the buffer */
    void wbFree(uint64_t t) {
        while (!wbByDone_.empty() && wbByDone_.begin()->first <= t) {
            const uint64_t id = wbByDone_.begin()->second;
            auto it = wb_.find(id);
            if (it != wb_.end()) {
                WbEntry& e = it->second;
                if (!e.fixed) wbCommit(wbBank_[e.unit], e.start);
                auto l = wbLines_.find(e.line);
                if (l != wbLines_.end() && --l->second == 0) wbLines_.erase(l);
                wb_.erase(it);
            }
            wbByDone_.erase(wbByDone_.begin());
        }
    }
    /* (1.12.266): the write issued at `issue`, whose blocking acknowledgement would reach the element at `done`, takes its
     * entry; returns the cycles from its issue to its acknowledgement at the controller: its wait for a free entry,
     * plus one cycle to take it */
    uint32_t postWrite(const MemReq& req, uint64_t issue, uint64_t done) {
        const uint32_t D = zinfo->hierarchy.writeBufferEntries;
        futex_lock(&bankLock_);
        uint64_t id = wbLast_;
        wbLast_ = ~0ull;
        auto me = wb_.find(id);
        if (me == wb_.end()) {   // no bank booking made it (no bank model): an entry committed at once
            id = wbNext_++;
            me = wb_.emplace(id, WbEntry{req.lineAddr, addrToUnit(req.lineAddr), (double)issue, (double)done, done, true}).first;
            wbByDone_.insert(std::make_pair(done, id));
            wbLines_[req.lineAddr]++;
        }
        wbFree(issue);
        uint64_t accept = issue;
        const size_t N = wb_.size();
        if (N > D) {   // beyond the buffer: the (N - D)th earliest completion of the other entries frees its entry
            size_t k = N - D;
            for (const auto& c : wbByDone_) {
                if (c.second == id) continue;
                if (--k == 0) { accept = (c.first > issue) ? c.first : issue; break; }
            }
            if (accept > issue) { roiInc(profWbFull_); roiInc(profWbFullCycles_, accept - issue); }
        }
        wbSetDone(id, me->second, (done < accept) ? accept : done);
        /* while more than 80% of the entries are taken, the oldest writes keep their place until at most 80% remain */
        const size_t H = (size_t)D * 4 / 5;
        if (N > H) {
            size_t kept = 0;
            for (const auto& kv : wb_) if (kv.second.fixed || kv.second.start <= (double)issue) kept++;
            for (auto it = wb_.begin(); it != wb_.end() && kept < N - H; ++it) {
                WbEntry& e = it->second;
                if (e.fixed || e.start <= (double)issue) continue;
                WbBank& b = wbBank_[e.unit];
                wbCommit(b, (double)issue);
                for (auto q = b.q.begin(); q != b.q.end(); ++q) if (*q == it->first) { b.q.erase(q); break; }
                e.fixed = true;
                if (e.end > b.fixedEnd) b.fixedEnd = e.end;
                kept++;
                if (wbDbg_) roiInc(profWbKept_);
            }
        }
        roiInc(profWbPosted_);
        futex_unlock(&bankLock_);
        return (uint32_t)(accept - issue) + 1;
    }
    std::map<uint64_t, uint64_t> pathIn_, pathOut_;   // (1.12.258): local_path garnet, analytical: the element's port, both ways

    /* (1.12.258): the first free slot of f cycles at or after t on a booked medium (a local bus, a router port), booked.
     * Slots that ended long before t (4096 cycles; no access of this interface reaches that far back) are dropped. */
    uint64_t busBook(std::map<uint64_t, uint64_t>& busy, uint64_t t, uint32_t f) {
        while (!busy.empty() && busy.begin()->second + 4096 < t) busy.erase(busy.begin());
        uint64_t s = t;
        auto it = busy.upper_bound(s);
        if (it != busy.begin() && std::prev(it)->second > s) s = std::prev(it)->second;
        for (it = busy.lower_bound(s); it != busy.end() && it->first < s + f; ++it) s = std::max(s, it->second);
        busy[s] = s + f;
        return s;
    }

    /* (1.12.257): an access inside the element's slot over its local bus, the bus and the bank composed. The request
     * takes the first free bus slot from its issue and crosses in localBusCycles plus its flits beyond the first at
     * the bus width; the bank starts when the request has arrived (and is free); the reply takes the first free bus
     * slot from the bank's answer and crosses the same way. The element's controller books the slots, so a transfer
     * waits only for the bus time booked before it, and a long array access holds no bus. Both crossings are a link
     * at the group tier (2). Returns the latency from the issue, the device's time included. */
    uint32_t localBusAccess(MemReq& req, bool* byReplay) {
        const bool wr = (req.type == PUTX) || (req.type == GETX && getxIsStore_);
        GarnetNetwork* gn = zinfo->garnetNetwork;
        const uint32_t dataB = gn ? gn->dataMsgBits() : 576u, ctrlB = gn ? gn->controlMsgBits() : 64u;
        const uint32_t w = std::max(1u, zinfo->hierarchy.localBusWidthBits);
        const uint32_t fReq = std::max(1u, ((wr ? dataB : ctrlB) + w - 1) / w);
        const uint32_t fRsp = std::max(1u, ((wr ? ctrlB : dataB) + w - 1) / w);
        const uint32_t L = zinfo->hierarchy.localBusCycles;
        const uint64_t rq = busBook(busBusy_, req.cycle, fReq);
        const uint64_t at = rq + L + (fReq - 1);                       // the request is at the bank
        const uint64_t ready = at + localAccessLatency(req, byReplay, at);
        const uint64_t rs = busBook(busBusy_, ready, fRsp);
        if (gn) { gn->recordLocalBus(mcId_, 2, !wr); gn->recordLocalBus(mcId_, 2, wr); }
        return (uint32_t)(rs + L + (fRsp - 1) - req.cycle);
    }

    /* (1.12.258): memory.local_path garnet, the analytical model: an access inside the element's group takes the path
     * the detailed fabric's packets take, with the same messages (a read: a control request and a data reply; a
     * write: a data request and a control ack) in flits of the element's port width. The element's port into its
     * group's router carries the requests and the router's port back to it the replies, one flit per cycle each,
     * booked as the bus slots are; the bank starts when the request arrives (and is free). Each message costs the
     * network interfaces (the element's and the bank's links included), a router stage per router it crosses and a
     * link per link between two routers (the walk over the built tree), and its flits beyond the first. The traversal is counted on the tiers it crosses, as a routed access's is. Returns the
     * latency from the issue, the device's time and the element's local link at both ends included, as the
     * detailed path charges them. */
    uint32_t localRouterAccess(MemReq& req, bool* byReplay, uint32_t targetUnit) {
        const bool wr = (req.type == PUTX) || (req.type == GETX && getxIsStore_);
        GarnetNetwork* gn = zinfo->garnetNetwork;
        const uint32_t dataB = gn ? gn->dataMsgBits() : 576u, ctrlB = gn ? gn->controlMsgBits() : 64u;
        const uint32_t w = std::max(1u, zinfo->hierarchy.localPathPortBits);
        const uint32_t fReq = std::max(1u, ((wr ? dataB : ctrlB) + w - 1) / w);
        const uint32_t fRsp = std::max(1u, ((wr ? ctrlB : dataB) + w - 1) / w);
        uint32_t perLevel[8] = {0,0,0,0,0,0,0,0}, perLevelLink[8] = {0,0,0,0,0,0,0,0};
        uint32_t links = 0, tsvDies = 0, gridEdges = 0; uint64_t wc = 0;
        uint32_t routers = 1, between = 0;   // the group's router, no link between two routers
        if (treeWalk((int)mcId_, unitToEndpoint(targetUnit), perLevel, &links, &wc, &tsvDies, &gridEdges, perLevelLink)) {
            routers = 0;
            uint32_t asLinks = 0;   // nodes built as links: their link is the bank's own, in the interfaces' cost
            for (int i = 0; i < 8; i++) { routers += perLevel[i]; asLinks += perLevelLink[i]; }
            between = (links > asLinks) ? links - asLinks : 0;
            if (gn && !zinfo->terminationConditionMet) {
                gn->recordTierWalk(perLevel, links, false, tsvDies, false, gridEdges, (int)zinfo->hierarchy.placementLevel, perLevelLink);
                gn->recordTierWalk(perLevel, links, true, tsvDies, false, gridEdges, (int)zinfo->hierarchy.placementLevel, perLevelLink);
            }
        }
        if (!inTail()) { zinfo->pgres.noc.touch(zinfo->numPhases); zinfo->pgres.nocGaps.event(req.cycle); }
        const uint64_t leg = zinfo->hierarchy.localPathNiCycles + (uint64_t)routers * zinfo->hierarchy.localPathRouterCycles
                           + (uint64_t)between * zinfo->hierarchy.localPathLinkCycles;
        const uint64_t rq = busBook(pathIn_, req.cycle, fReq);
        const uint64_t at = rq + leg + (fReq - 1);                     // the request is at the bank
        const uint64_t ready = at + localAccessLatency(req, byReplay, at);
        /* (1.12.259): garnet_bus: the group's shared bus carries one transfer per cycle in either direction, so the
         * replies book the medium the requests book */
        const uint64_t rs = busBook(zinfo->hierarchy.localPathShared ? pathIn_ : pathOut_, ready, fRsp);
        return (uint32_t)(rs + leg + (fRsp - 1) - req.cycle) + localLinkLat_;
    }

    // Phase tracking for Garnet batch processing
    uint64_t batchLastPhase_ = 0;

    // M/D/1 queuing (always active)
    double maxRequestsPerCycle_;
    // TEMP (pre-arXiv): parallel server count for M/D/c queuing -- the number of
    // DRAM channels serving requests concurrently (HBM3=16, HBM2=8, others=1).
    // Effective queuing load is divided by this so high-channel technologies stay
    // unsaturated under contention. A proper N-parallel-network model is future
    // work; this is a stop-gap. 1 = ordinary M/D/1.
    uint32_t numChannels_ = 1;
    uint32_t localLatency_;
    uint32_t curLatency_;
    /* (1.12.90): the array write's service time beyond a read, in cycles at this
     * interface's clock (SRAM/NVM arrays: the array model's write latency minus
     * its read latency; 0 on DRAM, whose writes are timed by the replayed
     * controller). Charged to a write on the analytical path. */
    uint32_t localWriteExtra_ = 0;
    /* (1.12.111): one bank's access time in cycles at this interface's clock (SRAM/NVM; 0 = no
     * bank model, DRAM). Each bank the interface reaches is busy for that time per access
     * (plus localWriteExtra_ on a write); a request to a busy bank waits until it is free. */
    double bankSvcCycles_ = 0.0;
    /* (1.12.114): memory.nvm_write_budget. With the cap on, this interface may start a write only
     * every writeSlotCycles_ (its equal share of the device's write-power budget: M interfaces x
     * one write's energy / the budget); 0 = no cap. */
    double writeSlotCycles_ = 0.0;
    double writeSlotFree_ = 0.0;
    Counter profBudgetWaits_, profBudgetWaitCycles_;
    std::unordered_map<uint32_t, double> bankFree_;   // unit -> cycle its bank is next free
    lock_t bankLock_ = {0};
    /* (1.12.242): this interface's own use of each bank, per epoch: unit -> (occupancy in
     * thousandths of a cycle, accesses). Under bankLock_. See sharedBankWait(). */
    std::map<uint64_t, std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>>> bankOwn_;
    std::map<uint64_t, std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>>> bankOwnR_;   // (1.12.266): its reads (posted writes)
    Counter profBankWaits_, profBankWaitCycles_;
    Counter profShWaits_, profShWaitCycles_, profShBounded_;   // (1.12.264): under PIMID_DEBUG_CHECKS, SRAM/NVM banks only
    bool shStats_ = false;
    uint64_t lastPhase_;
    double smoothedPhaseAccesses_;
    uint32_t curPhaseAccesses_;
    lock_t updateLock_;

    // -- 1.9.0 deterministic epoch-frozen scalar (E2 fix) --------------------
    // Accumulate an integer access COUNT per epoch (on the per-core roiRel axis);
    // an epoch is FINAL when the in-process consistent cut has cleared its end
    // (all ACTIVE cores passed it), at which point a frozen value is computed from
    // its total count. An access reads the PREVIOUS epoch's frozen value. All state
    // under one lock, so the value is a pure function of the (order-free integer)
    // per-epoch count -- independent of intra-epoch cross-thread arrival order.
    // Removes the read-instant nondeterminism (E2) for the per-channel BW wait and
    // the per-MI M/D/1 device time, on the SAME cut the NoC epoch pricing uses.
    struct EpochFrozenScalar {
        lock_t lk = {0};
        std::map<uint64_t, uint64_t> acc;     // epoch -> accumulating count
        std::map<uint64_t, uint32_t> frozen;  // epoch -> frozen value
    };
    EpochFrozenScalar md1Epoch_;   // per-MI M/D/1 epoch-frozen device time
    EpochFrozenScalar md1CutEpoch_;   // (1.12.188): the same on the cut axis (devCutAxis)

    PAD();

    // Stats
    Counter profLocalAccesses_;
    Counter profRemoteAccesses_;
    Counter profLocalLatency_;
    Counter profRemoteLatency_;
    Counter profReplayPriced_, profReplayLat_;   // (1.12.148): accesses priced by the DRAM epoch replay and the replayed service latency they were charged (charged vs measured check)
    NocWireData::Stream wireStream_;   // this source port's last flit per width (measured wire activity)
    /* The access's line, read ONCE per access and shared by the measured DQ statistics and the
     * measured wire activity: the DQ count reads it (localAccessLatency, which every
     * access calls first); the fabric packet of the same access reuses it. Per thread: PEs that
     * share this interface run on their own threads. */
    struct AccessLine { uint64_t lineAddr = ~0ull; bool ok = false; uint32_t n = 0; uint8_t b[256]; };
    static AccessLine& accessLine() { static thread_local AccessLine al; return al; }
    static const AccessLine& readAccessLine(uint64_t lineAddr) {
        AccessLine& al = accessLine();
        al.lineAddr = lineAddr; al.n = 1u << lineBits;
        if (__builtin_expect(pimid_xlate::g_ptMode != 0, 0) && pimid_xlate::inPtRegion(lineAddr << lineBits)) {
            /* (1.14.21) a page-table line is read from the walk's synthetic region, not from the guest's memory: its bytes are
             * the x86-64 entries (translation.h) */
            al.ok = dqDataReadable && al.n <= sizeof(al.b) && pimid_xlate::ptLineBytes(lineAddr << lineBits, al.b, al.n);
            return al;
        }
        al.ok = dqDataReadable && al.n <= sizeof(al.b) && pimidReadGuestBytes(lineAddr << lineBits, al.b, al.n);
        return al;
    }
    Counter profReads_;
    Counter profWrites_;
    DqDataStats dqStats_;   // the data of every line this interface reads or writes (measured termination duty)
    /* 1.11.52: MEASURED row-buffer behaviour. The array energy
     * model weighted its activate/precharge term by a hardcoded
     * ROW_MISS_FRAC = 0.5 -- the dominant term in DRAM access energy set by
     * a coin flip. The interface already sees every access address and the
     * unit it belongs to, so the open-row state is observable here: one
     * last-row register per unit, exactly what a closed-page-vs-open-page
     * controller would track. Hits/misses are exported and the energy model
     * uses the measured fraction (and refuses to invent one when this was
     * never armed, i.e. dramRowBytes == 0). */
    Counter profRowHits_;
    Counter profPairSampled_, profPairFallback_;   // 1.11.97
    mutable Counter profFtPages_;                  // 1.12.18: pages placed here by first touch
    /* (1.14.21) PE-side address translation: the requests of a page walker (MemReq::PAGEWALK), counted apart from the data
     * accesses. nullptr = none: the counters exist, and are registered, only in a run that translates (initStats). */
    struct XlateStats { Counter rd, wr, remote, replayed; };
    XlateStats* xlc_ = nullptr;
    mutable std::atomic<uint64_t> ftSeq_{0};       // 1.12.18: this PE's first-touched pages, in order
    Counter profRowMisses_;
    /* 1.11.57: one open-row register per BANK, sized
     * ONCE at construction, indexed by a row number computed on the RANK's
     * address stripe rather than on one device's page. See noteRowAccess()
     * for what each of those three corrections was fixing. ~0ull = no open
     * row yet. */
    std::vector<uint64_t> lastRow_;
    uint64_t rowStrideBytes_ = 0;     // system bytes one ACT makes resident
    uint32_t rowSlotsPerUnit_ = 1;    // independent open rows inside one unit
    uint64_t rowsPerBank_ = 0;        // (1.12.268): rows one bank holds; a row number folds onto them (0 = no fold)
    Counter profRowFoldHits_;         // (1.12.268): row hits that exist only because two rows folded onto one
    std::atomic<bool> rowFoldSaid_{false};
    bool getxIsStore_ = false;        // 1.11.97: the cacheless ALU element issues GETX for stores
  public:
    void setGetxIsStore(bool v) { getxIsStore_ = v; }
  private:

public:
    // Contiguous coverage
    PEMemoryInterface(uint32_t id, uint32_t start, uint32_t end,
                      uint32_t totalUnits, uint32_t localLatency,
                      uint32_t linkLat, uint64_t bandwidthMBs,
                      uint32_t lineSize, uint32_t freqMHz, g_string& name,
                      uint32_t numChannels = 1)
        : name_(name), mcId_(id),
          coverageStart_(start), coverageEnd_(end),
          totalUnits_(totalUnits),
          localLinkLat_(linkLat),
          numChannels_(numChannels >= 1 ? numChannels : 1),
          localLatency_(localLatency),
          curLatency_(localLatency),
          lastPhase_(0), smoothedPhaseAccesses_(0.0), curPhaseAccesses_(0)
    {
        futex_init(&updateLock_);
        double bytesPerCycle = (bandwidthMBs > 0) ? (bandwidthMBs * 1e6) / (freqMHz * 1e6) : 0.0;
        maxRequestsPerCycle_ = (bytesPerCycle > 0.0) ? bytesPerCycle / lineSize : 0.0;
        initRowModel_();   // 1.11.57 (D007): size the open-row table off the access path
    }

    // Non-contiguous coverage
    PEMemoryInterface(uint32_t id, const std::vector<uint32_t>& coverage,
                      uint32_t totalUnits, uint32_t localLatency,
                      uint32_t linkLat, uint64_t bandwidthMBs,
                      uint32_t lineSize, uint32_t freqMHz, g_string& name,
                      uint32_t numChannels = 1)
        : name_(name), mcId_(id),
          coverageStart_(0), coverageEnd_(0),
          totalUnits_(totalUnits),
          nonContiguous_(true), coverageSet_(coverage),
          localLinkLat_(linkLat),
          numChannels_(numChannels >= 1 ? numChannels : 1),
          localLatency_(localLatency),
          curLatency_(localLatency),
          lastPhase_(0), smoothedPhaseAccesses_(0.0), curPhaseAccesses_(0)
    {
        std::sort(coverageSet_.begin(), coverageSet_.end());
        if (!coverageSet_.empty()) {
            coverageStart_ = coverageSet_.front();
            coverageEnd_ = coverageSet_.back() + 1;
        }
        futex_init(&updateLock_);
        double bytesPerCycle = (bandwidthMBs > 0) ? (bandwidthMBs * 1e6) / (freqMHz * 1e6) : 0.0;
        maxRequestsPerCycle_ = (bytesPerCycle > 0.0) ? bytesPerCycle / lineSize : 0.0;
        initRowModel_();   // 1.11.57 (D007): size the open-row table off the access path
    }

    /* 1.12.18: PE cycles per line at this interface's service rate (its
     * bandwidth at the PE clock): the issue interval of a scratchpad DMA
     * transfer. 0 = no bandwidth configured. */
    double lineIssueGapCycles() const { return (maxRequestsPerCycle_ > 0.0) ? 1.0 / maxRequestsPerCycle_ : 0.0; }
    /* (1.13.2): this interface's coverage [*lo, *lo + *n) when it is contiguous; false: none, or not contiguous */
    bool contiguousCoverage(uint32_t* lo, uint32_t* n) const {
        if (nonContiguous_ || coverageEnd_ <= coverageStart_) return false;
        *lo = coverageStart_;
        *n = coverageEnd_ - coverageStart_;
        return true;
    }
    /* (1.13.2): while set, the calling thread's accesses in [lo, hi) read element mi's copy of the program's own data
     * (workload.mpi_image_data per_rank): a message engine pulling another rank's buffer, or a PE copying from it
     * (pimid_mpi.cpp, op MPI_OWNER). mi nullptr: every access reads the accessing element's own copy. */
    struct ImgOwner { const PEMemoryInterface* mi = nullptr; uint64_t lo = 0, hi = 0; };
    static ImgOwner& imgOwner() { static thread_local ImgOwner o; return o; }
    /* (1.12.90): the array write's extra service time (see localWriteExtra_), and
     * the unit a line lives in, for the DMA engine's per-unit write spacing. */
    void setWriteExtraCycles(uint32_t c) { localWriteExtra_ = c; }
    uint32_t writeExtraCycles() const { return localWriteExtra_; }
    void setBankServiceCycles(double c) { bankSvcCycles_ = (c > 0.0) ? c : 0.0; }   // (1.12.111)
    void setWriteSlotCycles(double c) { writeSlotCycles_ = (c > 0.0) ? c : 0.0; }   // (1.12.114)
    uint32_t unitOfLine(Address lineAddr) const { return addrToUnit(lineAddr); }
    /* (1.14.19) the bank and channel of a placement unit, and whether a byte
     * address is in this element's own unit.  The PuM scheduler keys its
     * bank reservation and tFAW window on these. */
    void pumUnitPosition(uint32_t unit, uint32_t& bank, uint32_t& channel, uint32_t* subarray = nullptr) const {
        const auto& h = zinfo->hierarchy;
        const HierPos pos = unitToHierPos(unit, h.placementLevel, h.subarraysPerBank,
                                          h.banksPerBG, h.bgPerChip, h.chipsPerRank,
                                          h.ranksPerChannel);
        bank = (uint32_t)pos.bank_group * std::max<uint32_t>(1u, h.banksPerBG) + (uint32_t)pos.bank;
        channel = (uint32_t)pos.channel;
        if (subarray) *subarray = (uint32_t)pos.subarray;
    }
    /* (1.14.19) the replay stamp and epoch of a PuM call, on the same axes the
     * interface's ordinary records use: the ROI-relative stamp in cut mode, the
     * device phase grid otherwise. */
    static void pumStampAndEpoch(uint32_t srcId, uint64_t cycle, uint64_t& epoch, uint64_t& stamp) {
        const uint32_t E = DramEpochReplay::epochPhases();
        const bool replayCut = zinfo->dramReplay && zinfo->dramReplay->cutMode();
        if (replayCut) {
            const uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;
            stamp = cutRoiRel(srcId, cycle);
            epoch = stamp / ((uint64_t)pl * E);
        } else {
            const uint64_t bp = zinfo->hierarchy.mpiNocRoiBasePhase;
            const uint64_t rel = (zinfo->numPhases >= bp) ? zinfo->numPhases - bp : 0;
            epoch = rel / E;
            stamp = phaseStampDev(cycle);
        }
    }
    /* (1.14.19) the placement unit, bank slot and row of a byte address of the
     * copy/transposition traffic, through the same one row rule the interface's
     * own records use. */
    void pumTrafficPosition(uint64_t byteAddr, uint32_t& unit, uint32_t& slot, uint64_t& row) const {
        const uint64_t line = byteAddr >> lineBits;
        unit = unitOfLine((Address)line);
        uint64_t whole = 0;
        rowOf(rowByteAddr((Address)line), slot, row, whole);
    }
    uint32_t mcIdOf() const { return mcId_; }   // (1.14.19) the interface's replay id
    bool pumLocalByte(uint64_t byteAddr) const {
        return isLocal(addrToUnit(byteAddr >> lineBits));
    }
    /* (1.14.21) PE-side address translation, faults: replay: some element has already touched the 4 KiB page (the
     * first-touch table holds it); reads the table, claims nothing. */
    bool pageTouched(uint64_t page) const { uint32_t u; return ftRecordedUnit(page, &u); }
    /* (1.14.21) whether an access to this line takes the remote path of access() (the page walk counts its reads and writes
     * by it): the rule of access() for wantLocal, which is the element's own unit on the analytical network and its
     * coverage on the detailed one. */
    bool pathIsRemote(Address lineAddr) const {
        const uint32_t u = addrToUnit(lineAddr);
        const bool caNet = zinfo->garnetNetwork && zinfo->garnetNetwork->isCycleAccurate();
        bool wantLocal = (caNet && (zinfo->hierarchy.routeAllAccesses || !zinfo->hierarchy.localBusCycles)) ? false : isLocal(u);
        if (!caNet && !zinfo->hierarchy.localBusCycles && !zinfo->hierarchy.routeAllAccesses) wantLocal = (u == representativeUnit());
        return !wantLocal;
    }

    /* 1.12.18: the registered guest stack holding byteAddr, if this PE owns
     * it. (1.14): ownership is set by the plugin from the PE that
     * runs the stack's thread (claimStack); addrToUnit records the page's
     * per-unit stack frame under touch_order as for any stack access.
     * (1.13.2): [*lo, *hi) are the stack's frames (zsim.h stackTop). */
    bool ownsStack(uint64_t byteAddr, uint64_t* lo, uint64_t* hi) {
        if (!zinfo->stackRanges || byteAddr < zinfo->stackMin || byteAddr >= zinfo->stackMax) return false;
        (void)addrToUnit((Address)(byteAddr >> 6));
        return stackOwned(byteAddr, lo, hi);
    }
    /* (1.14): set registered stack slot i's owner to this interface (the PE of the thread that runs on
     * that stack). Accesses by other threads never decide the owner. */
    void claimStack(uint32_t i, const char* how = nullptr) const {
        if (!zinfo || i >= GlobSimInfo::kMaxStackRanges) return;
        if (nonContiguous_ || coverageEnd_ <= coverageStart_)
            panic("[%s] stack ownership needs a contiguous PE coverage", name_.c_str());
        if (!__sync_bool_compare_and_swap(&zinfo->stackOwner[i], 0, -1)) return;
        zinfo->stackCovLo[i] = coverageStart_;
        zinfo->stackCovN[i] = coverageEnd_ - coverageStart_;
        __sync_synchronize();
        zinfo->stackOwner[i] = (int32_t)mcId_ + 1;
        if (mapCountOn()) {
            if (how && *how) {
                info("[stack] stack [0x%lx, 0x%lx) owned by %s (%s)",
                     (unsigned long)zinfo->stackLo[i], (unsigned long)zinfo->stackHi[i], name_.c_str(), how);
            } else {
                info("[stack] stack [0x%lx, 0x%lx) owned by %s",
                     (unsigned long)zinfo->stackLo[i], (unsigned long)zinfo->stackHi[i], name_.c_str());
            }
        }
        const uint32_t ppu = (zinfo->hierarchy.pagesPerUnit > 0) ? zinfo->hierarchy.pagesPerUnit : 1;
        if (((mapCountOn() && pageRowsMode() == 0) || pageRowsMode() == 2) && zinfo->hierarchy.slotRowBytes == 0)
            for (uint64_t a = zinfo->stackLo[i] & ~4095ull; a < zinfo->stackHi[i]; a += 4096)   // (1.14): the stack's VA frames (DRAM)
                mapClaim(stackUnitOf(i, a, ppu), a >> 12, ppu,
                         totalUnits_, true);
        moveStackPages(i, ppu);   // (1.14): its pages first touched before ownership
    }
    /* the registered stack holding byteAddr, whoever owns it */
    static bool stackRange(uint64_t byteAddr, uint64_t* lo, uint64_t* hi) {
        if (!zinfo->stackRanges || byteAddr < zinfo->stackMin || byteAddr >= zinfo->stackMax) return false;
        const uint32_t n = zinfo->stackRanges;
        for (uint32_t i = 0; i < n; i++)
            if (byteAddr >= zinfo->stackLo[i] && byteAddr < zinfo->stackHi[i]) {
                *lo = zinfo->stackLo[i]; *hi = zinfo->stackTop[i] ? zinfo->stackTop[i] : zinfo->stackHi[i];   // (1.13.2): its frames
                return true;
            }
        return false;
    }
    /* the same lookup without recording a frame (stack in DRAM: the PE only measures its stack). */
    bool stackOwned(uint64_t byteAddr, uint64_t* lo, uint64_t* hi) const {
        if (!zinfo->stackRanges || byteAddr < zinfo->stackMin || byteAddr >= zinfo->stackMax) return false;
        const uint32_t n = zinfo->stackRanges;
        for (uint32_t i = 0; i < n; i++) {
            if (byteAddr < zinfo->stackLo[i] || byteAddr >= zinfo->stackHi[i]) continue;
            if (zinfo->stackOwner[i] != (int32_t)mcId_ + 1) return false;
            *lo = zinfo->stackLo[i]; *hi = zinfo->stackTop[i] ? zinfo->stackTop[i] : zinfo->stackHi[i];   // (1.13.2): its frames
            return true;
        }
        return false;
    }
    bool isLocalAddress(Address lineAddr) const {
        // Device-only near-data (option 1): route ALL of a PE's accesses through
        // the PE-MI (the placement-aware local path), not the ALU core's flat
        // direct path -- so every access shares one comparable cost model and the
        // in-coverage / out-of-coverage split does not confound placement levels.
        if (zinfo->hierarchy.assumeLocal) return false;
        uint32_t unit = addrToUnit(lineAddr);
        return isLocal(unit);
    }

    // The SHARED sparse placement-driven H-tree -- the SINGLE SOURCE OF TRUTH it
    // co-owns with the topology emitter in src/main.cpp (invariant #2). Built once
    // from the SAME inputs the emitter used (PE home units, placement level, dims,
    // channel count), via the SAME buildSparseHTree(), so the endpoint ids used to
    // route at runtime can never drift from the emitted Garnet topology. The link
    // layer widths/latencies are irrelevant here (routing needs only the STRUCTURE:
    // routerOf / abstractOf / peOfLeaf), so dummy layer arrays are passed.
    static const pimid_htree::SparseHTree& tree() {
        static pimid_htree::SparseHTree t;
        static std::once_flag onceFlag;
        std::call_once(onceFlag, []() {
            std::vector<uint64_t> peHomes;
            uint32_t numPEs = zinfo->hierarchy.peMemMapSize;
            for (uint32_t p = 0; p < numPEs; p++) {
                uint32_t off = zinfo->hierarchy.peMemMapOffsets[p];
                peHomes.push_back(off < 4096
                    ? (uint64_t)zinfo->hierarchy.peMemMapData[off] : (uint64_t)p);
            }
            const uint32_t div = std::max(1u, zinfo->hierarchy.treeUnitDiv);   // (1.12.247): an SRAM/NVM group
            if (div > 1) for (auto& h : peHomes) h /= div;
            const int W[4] = {1, 1, 1, 1}, Lt[4] = {1, 1, 1, 1};  // structure only
            pimid_htree::InDieFabric fab;   // 1.11.103: the grid the simulator's census built
            fab.kind = (int)zinfo->hierarchy.indieFabric;
            fab.gridW = (int)zinfo->hierarchy.indieGridW;
            fab.gridH = (int)zinfo->hierarchy.indieGridH;
            t = pimid_htree::buildSparseHTree(
                peHomes, zinfo->hierarchy.treeLeafLevel >= 0 ? (int)zinfo->hierarchy.treeLeafLevel : (int)zinfo->hierarchy.placementLevel,
                (int)zinfo->hierarchy.dramChannels,
                (int)zinfo->hierarchy.subarraysPerBank, (int)zinfo->hierarchy.banksPerBG,
                (int)zinfo->hierarchy.bgPerChip, (int)zinfo->hierarchy.chipsPerRank,
                (int)zinfo->hierarchy.ranksPerChannel, W, Lt, fab.kind > 0 ? &fab : nullptr,
                (int)zinfo->hierarchy.treeTopLevel, zinfo->hierarchy.treeFullLeaves != 0,
                zinfo->hierarchy.channelsFolded ? 1 : 0);
            t.unitDiv = div;
            /* 1.12.18: the stated stack layout, as main.cpp placed it */
            pimid_htree::assignStackDies(t, (int)zinfo->hierarchy.stackChannelsPerDie);
            /* (1.12.234): the nodes main.cpp's plan builds as links */
            if (zinfo->hierarchy.linkNodeCount > 0) {
                t.walkLink.assign((size_t)t.numRouters, 0);
                for (int r = 0; r < t.numRouters && r < (int)sizeof(zinfo->hierarchy.linkNode); ++r)
                    t.walkLink[(size_t)r] = (char)zinfo->hierarchy.linkNode[r];
            }
        });
        return t;
    }

    // Garnet endpoint a target unit routes to: a PE endpoint if the unit hosts a
    // PE, else the abstract endpoint of its deepest LIVE region (invariant #4). -1
    // only if the tree has no PEs at all. Delegates to the shared tree so both
    // sides agree.
    static int unitToEndpoint(uint32_t unit) { return tree().endpointForUnit(unit); }

    /* 1.11.97: the per-access walk over the BUILT
     * tree -- see pimid_htree::TreeWalker. The walker is built once from the
     * shared tree (same call_once discipline as tree()). Returns false when the
     * tree cannot place the pair (no PEs, HOST_MC placement, unknown endpoint):
     * the caller keeps the arithmetic walk of hierarchy_util.h. */
    static const pimid_htree::TreeWalker& walker() {
        static pimid_htree::TreeWalker w;
        static std::once_flag once;
        std::call_once(once, [] { w.build(tree()); });
        return w;
    }
    static bool treeWalk(int srcEp, int dstEp, uint32_t perLevel[8], uint32_t* links, uint64_t* cost,
                         uint32_t* tsvDies = nullptr,     // 1.12.18: die boundaries crossed
                         uint32_t* gridEdges = nullptr,   // (1.12.143): in-die node links crossed
                         uint32_t* perLevelLink = nullptr) {   // (1.12.234): the nodes built as links, per tier (not in perLevel)
        if (zinfo->hierarchy.placementLevel >= 7) return false;   // HOST_MC: no tree below the element
        const pimid_htree::SparseHTree& t = tree();
        if (t.numPEs <= 0 || srcEp < 0 || dstEp < 0) return false;
        const pimid_htree::TreeWalker& w = walker();
        if (!w.built) return false;
        uint64_t c = 0;
        uint32_t l = w.walk(t, srcEp, dstEp, perLevel, zinfo->hierarchy.levelLatency,
                            zinfo->hierarchy.bridgeLatency, &c, tsvDies, gridEdges,
                            t.walkLink.empty() ? nullptr : zinfo->hierarchy.levelLinkLatency,   // (1.12.234)
                            perLevelLink);
        bool visited = false;
        for (int i = 0; i < 7; i++) if (perLevel[i] || (perLevelLink && perLevelLink[i])) { visited = true; break; }
        if (!visited) return false;
        if (links) *links = l;
        if (cost) *cost = c;
        return true;
    }

    /* (1.14.21): the DRAM's shared buses. The index of the unit's ancestor at tree level `level` (1 bank .. 5 channel)
     * inside its parent, or -1 when the placement tier is above that level. */
    static long busUnitComp(uint32_t unit, int level) {
        const pimid_htree::SparseHTree& t = tree();
        uint64_t u = unit;
        if (t.unitDiv > 1) u /= (uint64_t)t.unitDiv;
        const std::vector<long> p = pimid_htree::decompose(u, t.peLevel, t.SA, t.BpBG, t.BGpC, t.CpR, t.RpCh);
        const int pos = 5 - level;
        if (level < t.peLevel || level > 5 || pos < 0 || (size_t)pos >= p.size()) return -1;
        return p[(size_t)pos];
    }
    /* the first bus level whose bus has independent lanes (pseudo-channels), or -1 */
    static int busLaneLevel() {
        for (int lv = 0; lv < 7; lv++)
            if ((zinfo->hierarchy.busMask >> lv & 1u) && zinfo->hierarchy.busLanes[lv] > 1) return lv;
        return -1;
    }
    /* the lane of a unit on the bus at `lv`: its child's index among the bus node's children, spread over the lanes */
    static uint32_t busLaneOf(uint32_t unit, int lv) {
        const uint32_t lanes = zinfo->hierarchy.busLanes[lv];
        if (lanes <= 1 || lv < 1 || lv > 5) return 0;
        const pimid_htree::SparseHTree& t = tree();
        const long fan[5] = {t.SA, t.BpBG, t.BGpC, t.CpR, t.RpCh};
        const long c = busUnitComp(unit, lv - 1), n = fan[lv - 1] > 0 ? fan[lv - 1] : 1;
        if (c < 0) return 0;
        const long l = c * (long)lanes / n;
        return (uint32_t)(l < (long)lanes ? l : (long)lanes - 1);
    }
    /* the tag a data message carries for the buses (SimpleMessage::setBusTag): dir 1 read data, 2 write data; the rank
     * of the unit it reads or writes (when the channel has several), and its lane */
    static uint32_t busTagOf(int dir, uint32_t unit) {
        uint32_t grp = 0, lane = 0;
        if (tree().RpCh > 1) { const long r = busUnitComp(unit, 4); if (r >= 0) grp = (uint32_t)(r + 1); }
        const int ll = busLaneLevel();
        if (ll >= 0) lane = busLaneOf(unit, ll);
        return (uint32_t)dir | (grp << 8) | (lane << 16);
    }
    /* (1.14.21): books the data bursts of a finished phase into the buses' calendars, in time order, and rebuilds the table
     * of waits the next phase's accesses are charged (see BusBook). Caller holds the book's lock. */
    /* (1.14.21): simulation.dram_trace_out: the access just recorded, noted with the latency the PE is charged when the access returns */
    static inline thread_local uint32_t trCore_ = 0;
    static inline thread_local uint64_t trSeq_ = 0;
    static inline thread_local bool trSet_ = false;
    void traceNote(uint64_t lat) { if (trSet_) { trSet_ = false; if (zinfo->dramReplay) zinfo->dramReplay->tracePe(trCore_, trSeq_, lat); } }
    static inline std::atomic<uint64_t> dbgN_{0}, dbgMd1_{0}, dbgBus_{0}, dbgNet_{0}, dbgRem_{0};   // debug trace: the terms of the access latency
    /* (1.14.24) the ROI's accesses priced through the network (analytical, detailed), the analytical legs' unloaded round
     * trip and the PE's local link both ways, summed (device cycles): the unloaded network round trip the [noc] line reports */
    static inline std::atomic<uint64_t> l0AnaN_{0}, l0DetN_{0}, l0AnaNet_{0}, l0Loc_{0};
    static inline std::atomic<uint64_t> dbgQAsk_{0}, dbgQGot_{0}, dbgQN_{0};
    static inline std::atomic<uint64_t> dbgDN_{0}, dbgDNet_{0}, dbgDRem_{0}, dbgDTot_{0};   // debug trace: the detailed model's access latency terms (ROI)   // debug trace: the queueing above the price the tables asked and the accesses were charged (ROI)
    static bool l0InRoi() { return zinfo->garnetNetwork && zinfo->garnetNetwork->roiRebased() && !zinfo->terminationConditionMet && !inTail(); }
    static void busFoldLocked(BusBook& bb, uint64_t ph) {   // ph: the phase the table is renewed for
        GarnetNetwork* gn = zinfo->garnetNetwork;
        const bool dbg = pimid::debugChecks();
        const uint64_t F = std::max(1u, zinfo->hierarchy.busFine);   // (1.14.21): the calendar's time unit, 1/F device cycle
        static std::atomic<uint64_t> shown[8];
        std::sort(bb.recs.begin(), bb.recs.end(), [](const BusRec& x, const BusRec& y) {
            if (x.arrive != y.arrive) return x.arrive < y.arrive;
            if (x.core != y.core) return x.core < y.core;
            return x.seq < y.seq;
        });
        std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> acc;   // table key -> (sum of waits, bursts)
        std::unordered_map<uint64_t, std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>>> accC;   // (1.14.24) the same by element
        std::unordered_map<uint64_t, std::pair<double, double>> accK;   // (1.14.24) key -> (queueing the table asked, queueing charged)
        /* (bus load pricing, simulation: noc.bus_load_pricing, default on) per bus node and lane: the phase's bursts, the column
         * slots they asked for, the waits they were charged and the PEs that issued them */
        struct NodeLoad { uint64_t n = 0, ask = 0, charged = 0; std::set<uint32_t> cores;
                          uint64_t lastArrive = 0, lastOwn = 0, pend = 0; BusCalendar* cal = nullptr; BusRulesCk rules; };   // (1.14.24): the last arrival, its own slot, its calendar
        std::unordered_map<uint64_t, NodeLoad> load;
        static const bool loadPricing = []{ const char* d = getenv("PIMID_BUS_LOAD_PRICING"); return !(d && atoi(d) == 0); }();
        /* (1.14.24) noc.bus_wait_lagged (default off): the table of 1.14.23 -- the previous phase's measured mean wait (priced
         * above capacity), half-weighted. That mean holds the backlog earlier phases left, which the next phase's own lower
         * demand drains: the bus idles while its accesses are charged the old queue (the calendar then rings: full, idle). */
        static const bool lagged = []{ const char* d = getenv("PIMID_BUS_WAIT_LAGGED"); return d && atoi(d) != 0; }();
        for (const BusRec& r : bb.recs) {
            BusRulesCk rules;
            for (int a = 0; a < 2; a++) for (int b = 0; b < 2; b++) {
                rules.gap[a][b] = zinfo->hierarchy.busGap[r.level][a][b];
                rules.swgap[a][b] = zinfo->hierarchy.busSwGap[r.level][a][b];
            }
            rules.lanes = std::max(1u, zinfo->hierarchy.busLanes[r.level]);
            rules.fine = (uint32_t)F;
            rules.refi = zinfo->hierarchy.busRefi[r.level]; rules.rfc = zinfo->hierarchy.busRfc[r.level];   // (1.14.24)
            std::vector<BusCalendar>& cals = bb.nodes[r.node];
            if (cals.size() < rules.lanes) cals.resize(rules.lanes);
            uint64_t slot = 0, tRw = 0, tWr = 0, tRk = 0;
            const uint64_t start = cals[r.lane < rules.lanes ? r.lane : 0].book(rules, r.arrive * F, r.dir, r.grp, r.dur, &slot, &tRw, &tWr, &tRk, r.nb, r.org * (int64_t)F);
            const uint64_t wait = start - r.arrive * F;
            /* (1.14.24): the wait the table measures is the booking's on a copy of the calendar with no refresh windows. The
             * windows take the bus's capacity (its backlog, which the price follows); the latency refresh adds to an access
             * is the DRAM replay's, which the access is charged already: measured here too, a lightly loaded bus charged it
             * once per bus level on the path, and a cell bound by latency ran at 0.66 of its refresh bound. */
            uint64_t waitT = wait;
            if (rules.rfc > 0) {
                std::vector<BusCalendar>& c0 = bb.nodesNoRf[r.node];
                if (c0.size() < rules.lanes) c0.resize(rules.lanes);
                BusRulesCk r0 = rules; r0.rfc = 0; r0.refi = 0;
                uint64_t s0 = 0, a0 = 0, b0 = 0, k0 = 0;
                waitT = c0[r.lane < rules.lanes ? r.lane : 0].book(r0, r.arrive * F, r.dir, r.grp, r.dur, &s0, &a0, &b0, &k0, r.nb) - r.arrive * F;
            }
            if (dbg && shown[r.level & 7].fetch_add(1) < 600000)   // (1.14.21): debug-only: where the calendar put every burst
                fprintf(stderr, "BUSTRACE ana L%d n%d lane%d t%.3f a%llu d%c g%d dur%.3f ch%.2f ph%llu c%u\n", (int)r.level, r.node, (int)r.lane,
                        (double)start / (double)F, (unsigned long long)r.arrive, r.dir ? 'W' : 'R', (int)r.grp, (double)r.dur / (double)F, (double)r.charged / (double)F,
                        (unsigned long long)bb.phase, r.core);
            std::pair<uint64_t, uint64_t>& q = acc[((uint64_t)(uint32_t)r.node << 8) | ((uint64_t)r.lane << 2) | r.dir];
            q.first += waitT; q.second++;
            {
                const uint64_t kk = ((uint64_t)(uint32_t)r.node << 8) | ((uint64_t)r.lane << 2) | r.dir;
                auto& qc = accC[kk][r.core]; qc.first += waitT; qc.second++;
                const auto wt = bb.wait.find(kk);   // the table this phase's accesses read (replaced after this loop)
                if (wt != bb.wait.end()) {
                    const auto pt = bb.price.find(kk);
                    const double P0 = pt == bb.price.end() ? 0.0 : (double)pt->second;
                    if ((double)wt->second > P0) {
                        auto& k2 = accK[kk]; k2.first += (double)wt->second - P0; k2.second += std::max(0.0, (double)r.charged - P0);
                        if (dbg && r.roi) { dbgQAsk_ += (uint64_t)((double)wt->second - P0); dbgQGot_ += (uint64_t)std::max(0.0, (double)r.charged - P0); dbgQN_++; }   // debug: mean preservation
                    }
                }
            }
            if (loadPricing) {
                NodeLoad& nl = load[(((uint64_t)(uint32_t)r.node << 8) | ((uint64_t)r.lane << 2)) >> 2];   // the table's key without the direction
                nl.n++; nl.ask += std::max<uint64_t>(slot, r.dur); nl.charged += r.charged; nl.cores.insert(r.core);
                const uint64_t seen = busWaitPhases() ? std::min(r.arrive, r.pend) : r.arrive;   // (1.14.27): an arrival past the phase's end measures the backlog at the end
                if (seen * F >= nl.lastArrive) { nl.lastArrive = seen * F; nl.lastOwn = std::max<uint64_t>(slot, r.dur); }   // (1.14.24)
                nl.cal = &cals[r.lane < rules.lanes ? r.lane : 0]; nl.rules = rules;
                if (busWaitPhases()) {   // (1.14.28): see BusBook::reachedEnd
                    const uint64_t nlk = (((uint64_t)(uint32_t)r.node << 8) | ((uint64_t)r.lane << 2)) >> 2, e = nl.cal->endOf(rules, start);
                    nl.pend = std::max(nl.pend, r.pend * F);
                    if (r.arrive <= r.pend) { uint64_t& m = bb.reachedEnd[nlk]; m = std::max(m, e); }
                    else bb.onWay[nlk].emplace_back(r.arrive * F, e);
                }
            }
            if (r.roi && gn) gn->noteBusBurst(r.level, r.node, r.dur, slot, tRw, tWr, tRk, wait);
        }
        /* the wait at which the phase's offered load equals the bus's capacity: the price actually charged plus the step that
         * moves the PEs' access cycle (T x PEs / bursts) by the overload (u / u* - 1). A phase the bus kept up with
         * (u <= 1) keeps its measured mean wait; an overloaded one's measured wait is a flood's backlog and is replaced
         * by that price. */
        auto priceOf = [&](uint64_t key, uint32_t measured) -> uint32_t {
            if (!loadPricing) return measured;
            auto f = load.find(key >> 2);
            if (f == load.end() || f->second.n == 0) return measured;
            const NodeLoad& nl = f->second;
            const double T = (double)pimidPlDev() * (double)F;
            const double u = (double)nl.ask / T;
            if (u <= 1.0) return measured;
            const double wch = (double)nl.charged / (double)nl.n;
            const double c = T * (double)nl.cores.size() / (double)nl.n;
            double pi = wch + 1.0 * c * (u / 0.97 - 1.0);
            if (pi < 0.0) pi = 0.0;
            if (pi > T) pi = T;
            if (dbg && shown[7].fetch_add(1) < 20000)
                fprintf(stderr, "BUSTRACE ana price node %llu lane %llu util %.2f cycle %.0f cores %zu charged %.0f pi %.0f measured %.0f (fine units /%llu)\n",
                        (unsigned long long)(key >> 8), (unsigned long long)((key >> 2) & 0x3f), u, c, nl.cores.size(), wch, pi, (double)measured, (unsigned long long)F);
            return (uint32_t)std::min<double>((double)measured, pi);
        };
        if (lagged || !loadPricing) {   // the table of 1.14.23 (noc.bus_wait_lagged), or the plain mean (noc.bus_load_pricing off)
            for (auto& kv : bb.wait) {   // each entry on its own: the order of the visits does not matter
                auto f = acc.find(kv.first);
                const uint32_t nw = (f == acc.end()) ? 0u : priceOf(kv.first, (uint32_t)(f->second.first / f->second.second));
                kv.second = (kv.second + nw) / 2;
            }
            for (auto& kv : acc)
                if (!bb.wait.count(kv.first)) bb.wait[kv.first] = priceOf(kv.first, (uint32_t)(kv.second.first / kv.second.second)) / 2;
            bb.recs.clear();
            return;
        }
        /* (1.14.24): the wait the next phase's accesses are charged on a bus: the larger of
         * (Q) the queueing the phase's arrivals met beyond the backlog the bus carried into it (the measured mean wait less
         *     the mean of that backlog's fluid drain, max(0, S_in + (u - 1) t)), half-weighted into the table as before, and
         * (P) the price at which the next phase leaves on the bus the backlog it charges: a saturated bus's arrivals meet a
         *     queue as long as their wait (Little's law), so the next phase's offered load, s x sum over the elements of
         *     lines / (base + P) (s the mean slot of a burst, an element's base its cycle between its blocks of accesses to this
         *     bus less the wait it was charged, from its own arrivals; a block: the accesses it issued before the one ahead had
         *     waited its charge, in flight together; lines: its mean accesses per block), must move the backlog S the calendar carries past the phase
         *     to P: s x sum lines / (base + P) = 1 + (P - S) / T. One root (the left side falls, the right rises in P); 0 when
         *     the bus keeps up at no wait. The price holds the bus at its capacity with no ringing: the next phase's own
         *     lower demand is in it, so it does not charge a backlog that demand drains (the cause of 1.14.23's idle bus).
         * With no backlog in and a bus that keeps up at no wait the table is the half-weighted measured mean of 1.14.21. */
        const double T = (double)pimidPlDev() * (double)F;
        auto meanB = [&](double S, double u) -> double {   // mean of max(0, S + (u - 1) t) over t in [0, T]
            if (u >= 1.0) return S + (u - 1.0) * T / 2.0;
            const double ts = S / (1.0 - u);
            return ts >= T ? S - (1.0 - u) * T / 2.0 : S * ts / (2.0 * T);
        };
        auto priceOn = [&](uint64_t nlKey, double S, const std::vector<double>& bases, const std::vector<double>& lns) -> double {
            auto sl = bb.slotOf.find(nlKey);
            if (sl == bb.slotOf.end() || bases.empty()) return 0.0;
            const double s = sl->second;
            auto f = [&](double p) { double r = 0.0; for (size_t i = 0; i < bases.size(); i++) r += lns[i] / std::max(1.0, bases[i] + p); return s * r - 1.0 - (p - S) / T; };
            if (f(0.0) <= 0.0) return 0.0;
            double lo = 0.0, hi = std::max(8.0 * T, S + 2.0 * T);
            if (f(hi) > 0.0) return hi;
            for (int it = 0; it < 64; it++) { const double mid = 0.5 * (lo + hi); if (f(mid) > 0.0) lo = mid; else hi = mid; }
            return hi;
        };
        /* the elements' bases from this phase's arrivals (records in time order; an element's earlier arrival on the bus and
         * its charge are kept from phase to phase) */
        std::unordered_map<uint64_t, std::map<uint32_t, std::pair<double, double>>> est;   // node-lane -> element -> (sum, count)
        std::unordered_map<uint64_t, std::map<uint32_t, double>> estL;   // node-lane -> element -> lines summed over its blocks
        for (const BusRec& r : bb.recs) {   /* an access issued sooner after its element's previous one than that one's charged
                                             * wait did not wait for it: the two are in flight together (one block; an element with
                                             * one access outstanding has every access a block of its own) */
            const uint64_t nlk = (((uint64_t)(uint32_t)r.node << 8) | ((uint64_t)r.lane << 2)) >> 2;
            auto& bk = bb.blk[nlk];
            auto p = bk.find(r.core);
            const uint64_t a = r.arrive * F;
            if (p != bk.end()) {
                BusBook::BlkSt& k = p->second;
                if (a >= k.last && a - k.last < k.lastCharge) { k.lines++; k.last = a; k.lastCharge = r.charged; k.charge = std::max<uint64_t>(k.charge, r.charged); continue; }
                const double e = (double)a - (double)k.start - (double)k.charge;   // block start to block start, less the wait it was charged
                auto& q = est[nlk][r.core]; q.first += std::max(0.0, e); q.second += 1.0;
                estL[nlk][r.core] += (double)k.lines;
            }
            BusBook::BlkSt& k = bk[r.core]; k.start = a; k.last = a; k.charge = r.charged; k.lastCharge = r.charged; k.lines = 1;
        }
        for (auto& kv : est)
            for (auto& ce : kv.second) {
                bb.base[kv.first][ce.first] = std::make_pair(ce.second.first / ce.second.second, ph);
                bb.lines[kv.first][ce.first] = estL[kv.first][ce.first] / ce.second.second;
            }
        auto linesOf = [&](uint64_t nlk, uint32_t core) -> double {   // an element's mean lines per block (1: one access outstanding)
            auto li = bb.lines.find(nlk); if (li == bb.lines.end()) return 1.0;
            auto e = li->second.find(core); return e == li->second.end() ? 1.0 : std::max(1.0, e->second);
        };
        struct NodeNext { double sIn = 0, sOut = 0, u = 0, price = 0; bool have = false; };
        std::unordered_map<uint64_t, NodeNext> nx;
        for (auto& kv : load) {
            const NodeLoad& nl = kv.second;
            if (nl.n == 0) continue;
            NodeNext& q = nx[kv.first];
            q.have = true;
            auto li = bb.lag.find(kv.first);
            q.sIn = li == bb.lag.end() ? 0.0 : (double)li->second;
            uint64_t until = nl.cal ? nl.cal->busyUntil(nl.rules) : 0;
            const uint64_t end = nl.lastArrive + nl.lastOwn;
            /* (1.14.28): the backlog at the phase's end is the work of the accesses that have reached the bus by then. One on its
             * way is booked at its later arrival; the empty time before it was counted as backlog, became the next phase's
             * price, sent the next accesses further out, and the wait grew without bound (to the table's 2^22 cycles). */
            auto ow = bb.onWay.find(kv.first);
            if (ow != bb.onWay.end()) {
                uint64_t& m = bb.reachedEnd[kv.first];
                auto& v = ow->second;
                size_t n = 0;
                for (const auto& p : v) { if (p.first <= nl.pend) m = std::max(m, p.second); else v[n++] = p; }
                v.resize(n);
                until = m;
                if (v.empty()) bb.onWay.erase(ow);
            }
            q.sOut = until > end ? (double)(until - end) : 0.0;
            q.u = (double)nl.ask / T;
            bb.slotOf[kv.first] = (double)nl.ask / (double)nl.n;
            const double c = T * (double)nl.cores.size() / (double)nl.n, cb = std::max(1.0, c - (double)nl.charged / (double)nl.n);
            std::vector<double> bases, lns;
            const auto bi = bb.base.find(kv.first);
            for (uint32_t core : nl.cores) {   // std::set: in element order
                const auto e = bi == bb.base.end() ? decltype(bi->second.end()){} : bi->second.find(core);
                bases.push_back((bi != bb.base.end() && e != bi->second.end()) ? e->second.first : cb);   // an element with no earlier arrival: the phase's mean
                lns.push_back(linesOf(kv.first, core));
            }
            q.price = priceOn(kv.first, q.sOut, bases, lns);
            bb.lag[kv.first] = (uint64_t)q.sOut;
        }
        /* a bus no access crossed this phase: its backlog drains a phase's worth, its price follows (the elements seen on it
         * in the last 16 phases), its queueing part halves */
        for (auto it = bb.lag.begin(); it != bb.lag.end(); ) {
            if (nx.count(it->first)) { ++it; continue; }
            NodeNext& q = nx[it->first];
            q.sIn = (double)it->second;
            q.sOut = q.sIn > T ? q.sIn - T : 0.0;
            std::vector<double> bases, lns;
            auto bi = bb.base.find(it->first);
            if (bi != bb.base.end()) {
                for (auto e = bi->second.begin(); e != bi->second.end(); ) {
                    if (ph > e->second.second + 16) { e = bi->second.erase(e); continue; }
                    bases.push_back(e->second.first); lns.push_back(linesOf(it->first, e->first)); ++e;
                }
            }
            q.price = priceOn(it->first, q.sOut, bases, lns);
            if (q.sOut > 0.0) { it->second = (uint64_t)q.sOut; ++it; } else it = bb.lag.erase(it);
        }
        auto setKey = [&](uint64_t key, uint32_t prevQ) {
            auto f = acc.find(key);
            auto q = nx.find(key >> 2);
            uint32_t g = 0;
            if (f != acc.end() && f->second.second) {
                const uint32_t m = (uint32_t)(f->second.first / f->second.second);
                const double fl = (q != nx.end() && q->second.have) ? meanB(q->second.sIn, q->second.u) : 0.0;
                g = (uint32_t)std::max(0.0, (double)m - fl);
                if (fl <= 0.0) g = m;   // no backlog in: the measured mean itself (1.14.21)
            }
            const uint32_t Q = (prevQ + g) / 2;
            const double P = q != nx.end() ? q->second.price : 0.0;
            bb.queue[key] = Q;
            bb.wait[key] = (uint32_t)std::min(4294967295.0, std::max((double)Q, P));
            /* (1.14.24): each element's place in this phase's queue (its mean booked wait over the bus's), for the queueing
             * beyond the price its accesses pay next phase */
            bb.price[key] = (uint32_t)std::min(4294967295.0, P);
            double& kap = bb.kappa.emplace(key, 1.0).first->second;
            {   // the correction: the queueing asked over the queueing charged, in this phase (a step at most x2 either way)
                const auto kq = accK.find(key);
                if (kq != accK.end() && kq->second.first > 0.0 && kq->second.second > 0.0)
                    kap = std::min(4.0, std::max(0.25, kap * std::min(2.0, std::max(0.5, kq->second.first / kq->second.second))));
            }
            auto& shk = bb.share[key];
            shk.clear();
            auto ac = accC.find(key);
            if (f != acc.end() && f->second.second && (double)f->second.first >= (double)F * (double)f->second.second && ac != accC.end() &&
                f->second.second >= 2 * ac->second.size()) {   // a mean of a cycle or more, and two bursts an element: else every access the table's
                const double mAll = (double)f->second.first / (double)f->second.second;
                double nw = 0.0, nn = 0.0;
                for (auto& ce : ac->second)
                    if (ce.second.second) {
                        const double sh = std::min(8.0, ((double)ce.second.first / (double)ce.second.second) / mAll);
                        shk[ce.first] = (float)sh; nw += sh * (double)ce.second.second; nn += (double)ce.second.second;
                    }
                const double norm = nw > 0.0 ? nn / nw : 1.0;   // the clamp undone: a count-weighted mean of 1
                for (auto& sv : shk) sv.second = (float)((double)sv.second * norm * kap);
            }
            if (dbg && shown[7].fetch_add(1) < 40000)
                fprintf(stderr, "BUSTRACE ana table node %llu lane %llu dir %llu util %.3f backlog in %.0f out %.0f queueing %u price %.0f wait %u (fine units /%llu)\n",
                        (unsigned long long)(key >> 8), (unsigned long long)((key >> 2) & 0x3f), (unsigned long long)(key & 3),
                        q != nx.end() ? q->second.u : 0.0, q != nx.end() ? q->second.sIn : 0.0, q != nx.end() ? q->second.sOut : 0.0,
                        Q, P, bb.wait[key], (unsigned long long)F);
        };
        std::vector<std::pair<uint64_t, uint32_t>> keys;
        for (auto& kv : bb.wait) { auto qi = bb.queue.find(kv.first); keys.emplace_back(kv.first, qi == bb.queue.end() ? kv.second : qi->second); }
        for (auto& kv : acc) if (!bb.wait.count(kv.first)) keys.emplace_back(kv.first, 0u);
        for (auto& k : keys) setKey(k.first, k.second);
        bb.recs.clear();
    }

    /* (1.14.27) noc.bus_wait_update. traffic (default): the wait table is renewed when an access crosses a bus in a new phase,
     * once, however many phases had no access. phase: every phase since the last renewal is applied in order. Without it, a
     * pause in which every element waits leaves the backlog as it was before the pause; the accesses after it pay that
     * backlog again, and the bus idles. The phases without traffic end early once no backlog and no wait is left: the
     * table is then empty and stays so.
     * phase also places a backlog in time: the table holds for the phase it was made for, and an access whose earlier waits
     * bring it to a bus after that phase's end finds the bus's backlog drained by the time since (busWalk); the backlog a
     * phase leaves is measured at the phase's end, not at such a late arrival (busFoldLocked). */
    static bool busWaitPhases() { static const bool on = []{ const char* d = getenv("PIMID_BUS_WAIT_PHASES"); return !(d && atoi(d) == 0); }(); return on; }   // on by default
    static void busFold(BusBook& bb) {
        const bool every = busWaitPhases();
        const uint64_t now = zinfo->numPhases;
        if (every && bb.phase != ~0ull) {
            for (uint64_t p = bb.phase + 1; p < now; p++) {
                busFoldLocked(bb, p);
                bool live = !bb.lag.empty();
                for (auto it = bb.wait.begin(); !live && it != bb.wait.end(); ++it) live = it->second != 0;
                if (!live) break;
            }
        }
        busFoldLocked(bb, now);
    }
    /* (1.14.21): books what the last phase left, before the report */
    static void busFlush() {
        if (!zinfo->hierarchy.busMask) return;
        BusBook& bb = BusBook::get();
        futex_lock(&bb.lock);
        busFold(bb);
        bb.phase = zinfo->numPhases;
        if (pimid::debugChecks()) {   // debug-only: the calendar's search bound, the latency terms, the elements' first and last arrivals
            fprintf(stderr, "BUSTRACE ana summary exhausted %llu maxIter %llu\n", (unsigned long long)BusCalendar::exhausted.load(), (unsigned long long)BusCalendar::maxIter.load());
            if (dbgQN_.load()) fprintf(stderr, "BUSTRACE ana mean queueing over the price: bookings %llu asked %.3f charged %.3f cycles each (charged / asked %.4f)\n",
                                       (unsigned long long)dbgQN_.load(), (double)dbgQAsk_.load() / dbgQN_.load() / (double)std::max(1u, zinfo->hierarchy.busFine),
                                       (double)dbgQGot_.load() / dbgQN_.load() / (double)std::max(1u, zinfo->hierarchy.busFine), (double)dbgQGot_.load() / std::max<uint64_t>(1, dbgQAsk_.load()));
            if (dbgDN_.load()) fprintf(stderr, "BUSTRACE det terms accesses %llu mean: network round trip %.2f, DRAM %.2f, sum with the local link %.2f cycles\n",
                                       (unsigned long long)dbgDN_.load(), (double)dbgDNet_.load() / dbgDN_.load(), (double)dbgDRem_.load() / dbgDN_.load(), (double)dbgDTot_.load() / dbgDN_.load());
            const uint64_t n = dbgN_.load();
            if (n) fprintf(stderr, "BUSTRACE ana terms accesses %llu mean: M/D/1 %.2f, bus wait charged %.2f, network round trip %.2f, DRAM %.2f cycles\n", (unsigned long long)n,
                           (double)dbgMd1_.load() / n, (double)dbgBus_.load() / n, (double)dbgNet_.load() / n, (double)dbgRem_.load() / n);
            for (const auto& kv : bb.firstLast)
                fprintf(stderr, "BUSTRACE ana core %u first %llu last %llu\n", kv.first, (unsigned long long)kv.second.first, (unsigned long long)kv.second.second);
        }
        futex_unlock(&bb.lock);
        {   // (1.14.24) the unloaded network round trip of the ROI's accesses, as the pricing has it
            const uint64_t nD = l0DetN_.load(), nA = l0AnaN_.load(), n = nD ? nD : nA;
            const double ns = zinfo->freqMHz ? 1000.0 / (double)zinfo->freqMHz : 1.0;
            if (n) {
                const double net = nD ? zinfo->garnetNetwork->roiUnloadedSum() / (double)nD : (double)l0AnaNet_.load() / (double)nA;
                const double loc = (double)l0Loc_.load() / (double)n;
                printf("[noc] unloaded network round trip: %.2f ns mean over %llu ROI accesses (%s; the PE's local link both ways %.2f ns of it) [(1.14.24)]\n",
                       (net + loc) * ns, (unsigned long long)n,
                       nD ? "detailed: each of an access's two messages at the lowest latency its path group measured in the run, an idle pair's floor"
                          : zinfo->hierarchy.privPathLine ? "analytical: noc.private_paths, a line's time on the element's own path"
                          : "analytical: the tier walk's two legs, the unloaded network latency of the pricing", loc * ns);
                fflush(stdout);
            }
        }
    }

    /* (1.14.21): the access's messages cross the routers of the path to the unit. Counts them per level, for the report
     * (both models); with `book`, the analytical model charges the access the wait of each bus of the path from the table
     * of the previous phase (BusBook), in the order the message crosses them, records the data burst for the end of the
     * phase, and returns the cycles waited in all (added to the access's contention term). A write's data travels with
     * its request (PE to unit), a read's with its reply (unit to PE), starting when the unit's access is done. The arrival
     * at the k-th node is spread along the walk's own cost. A burst occupies a bus for the record's burst time. */
    /* (1.14.27) noc.private_paths: the element's own path: a line takes its bytes over the path's rate, after the element's earlier
     * lines; a read's line leaves when the bank has answered. Returns the access's latency, the memory's time included. */
    static uint32_t privatePath(const MemReq& req, bool isWr, uint32_t remoteLat) {
        static std::vector<uint64_t> freeAt(1u << 16, 0);   // per element, on its own clock; only its own thread writes it
        const uint64_t F = std::max(1u, zinfo->hierarchy.busFine), line = zinfo->hierarchy.privPathLine;
        uint64_t& f = freeAt[req.srcId & 0xffffu];
        const uint64_t at = (req.cycle + (isWr ? 0 : remoteLat)) * F;
        if (f > at + 4096 * line) f = 0;   // the element's clock was set back: not a queue
        const uint64_t done = std::max(at, f) + line;
        f = done;
        return (uint32_t)((done + F - 1) / F - req.cycle) + (isWr ? remoteLat : 0);
    }

    uint32_t busWalk(const MemReq& req, uint32_t targetUnit, bool isWr, uint32_t hierLat, uint32_t remoteLat, bool book) {
        GarnetNetwork* gn = zinfo->garnetNetwork;
        if (!zinfo->hierarchy.busMask || !gn) return 0;
        std::vector<int> path;
        const pimid_htree::SparseHTree& t = tree();
        if (!walker().built || !walker().path(t, (int)mcId_, unitToEndpoint(targetUnit), path) || path.empty()) return 0;
        const bool inRoi = !zinfo->terminationConditionMet && !inTail();
        const uint32_t fb = std::max(8u, zinfo->hierarchy.busFlitBits);
        const uint64_t F = std::max(1u, zinfo->hierarchy.busFine);   // (1.14.21): the wait table is in 1/F cycle
        const uint32_t fData = std::max(1u, (gn->dataMsgBits() + fb - 1) / fb), fCtrl = std::max(1u, (gn->controlMsgBits() + fb - 1) / fb);
        std::vector<int> dpath = path;
        if (!isWr) std::reverse(dpath.begin(), dpath.end());
        const uint64_t t0 = isWr ? req.cycle : req.cycle + hierLat + remoteLat;
        const uint32_t grp = busTagOf(isWr ? 2 : 1, targetUnit) >> 8 & 0xffu;
        const bool roi = gn->roiRebased();
        uint64_t delay = 0;
        const size_t n = dpath.size();
        BusBook& bb = BusBook::get();
        const uint64_t pend = req.cycle + (pimidDevNext(req.cycle) - req.cycle) - pimidDevPhaseCycles(req.cycle);   // (1.14.27): the end of the access's phase
        bool locked = false;
        for (size_t k = 0; k < n; ++k) {
            const int r = dpath[k];
            const int lv = (r >= 0 && (size_t)r < t.levelOfRouter.size()) ? t.levelOfRouter[(size_t)r] : -1;
            if (lv < 0 || lv > 6) continue;
            if (!t.walkLink.empty() && (size_t)r < t.walkLink.size() && t.walkLink[(size_t)r]) continue;   // a link, not a node
            if (inRoi) { gn->noteBusMessage(lv, isWr ? 2 : 1, fData); gn->noteBusMessage(lv, 0, fCtrl); }
            if (!book || !((zinfo->hierarchy.busMask >> lv) & 1u)) continue;
            if (!locked) {
                futex_lock(&bb.lock);
                locked = true;
                if (bb.phase != zinfo->numPhases) { busFold(bb); bb.phase = zinfo->numPhases; }
            }
            const uint32_t lane = busLaneOf(targetUnit, lv);
            const uint64_t arrive = t0 + delay + (uint64_t)((double)hierLat * (double)(k + 1) / (double)(n + 1));
            const uint32_t lanes = std::max(1u, zinfo->hierarchy.busLanes[lv]);
            const uint8_t ln = (uint8_t)(lane < lanes ? lane : 0);
            const uint8_t dir = isWr ? 1 : 0;
            const uint64_t wkey = ((uint64_t)(uint32_t)r << 8) | ((uint64_t)ln << 2) | dir;
            const auto w = bb.wait.find(wkey);
            /* (1.14.24): the access pays the bus's price as every access does, and the queueing beyond it by its element's
             * place in the queue of the phase the table comes from (an access at the head of a burst waits less than one at
             * its tail): elements that arrive together leave apart, as in the detailed model, where an access's latency
             * follows its place in the queue. noc.bus_wait_uniform: every access the bus's one wait, as 1.14.23. */
            static const bool uniformWait = []{ const char* d = getenv("PIMID_BUS_WAIT_UNIFORM"); return d && atoi(d) != 0; }();
            uint32_t wv = w != bb.wait.end() ? w->second : 0u;
            if (!uniformWait && w != bb.wait.end()) {
                const auto sh = bb.share.find(wkey);
                if (sh != bb.share.end()) {
                    const auto c = sh->second.find((uint32_t)req.srcId);
                    if (c != sh->second.end()) {
                        const auto pp = bb.price.find(wkey);
                        const uint32_t P = pp == bb.price.end() ? 0u : pp->second;
                        if (wv > P) wv = P + (uint32_t)std::lround((double)(wv - P) * (double)c->second);
                    }
                }
            }
            if (busWaitPhases() && arrive > pend && w != bb.wait.end()) {
                /* (1.14.27): its earlier waits took it past the table's phase. The backlog part of the wait (the price) has
                 * drained since, at the rate the price itself expects: the phase after the table starts with the backlog S and
                 * ends with P, so (S - P) / T of the bus's time is free of new load (all of it when every element waits, none on
                 * a bus its load keeps full). The queueing beyond the price is met anew by every arrival and stays. */
                const auto lg = bb.lag.find(wkey >> 2);
                const auto pq = bb.price.find(wkey);
                const double P0 = pq == bb.price.end() ? 0.0 : std::min<double>(wv, pq->second), S0 = lg == bb.lag.end() ? 0.0 : (double)lg->second;
                const double rate = std::min(1.0, std::max(0.0, (S0 - P0) / ((double)std::max(1u, pimidPlDev()) * (double)F)));
                wv -= (uint32_t)std::min(P0, rate * (double)(arrive - pend) * (double)F);
            }
            const uint32_t nbursts = std::min(255u, std::max(1u, zinfo->hierarchy.busBursts[lv]));   // (1.14.23)
            if (!zinfo->terminationConditionMet)
                bb.recs.push_back(BusRec{arrive, bb.seq[req.srcId]++, r, (uint32_t)req.srcId, std::max(1u, zinfo->hierarchy.busOcc[lv]),
                                         (uint8_t)lv, ln, dir, (uint8_t)grp, roi && inRoi, wv, (uint8_t)nbursts,
                                         busReplayOrigin((uint32_t)req.srcId, req.cycle), pend});
            if (pimid::debugChecks()) {
                auto& fl = bb.firstLast[(uint32_t)req.srcId];
                if (!fl.first || arrive < fl.first) fl.first = arrive;
                if (arrive > fl.second) fl.second = arrive;
            }
            if (w != bb.wait.end()) delay += (wv + F / 2) / F;
            /* (1.14.23): the line's own later bursts are not charged here: each crosses the bus while the bank reads the next
             * column, and the DRAM replay already times the line's column reads; they occupy the bus (the calendar's spacing) */
        }
        if (locked) futex_unlock(&bb.lock);
        return (uint32_t)delay;
    }

    // Replay timestamp for the SINGLE-PROCESS (OMP/device) batch: per-core
    // curCycle values are PRIVATE work clocks with no cross-thread sync (an
    // init-heavy thread sits hundreds of millions of cycles ahead of a fresh
    // worker), so they are NOT one timeline. Stamping records with them makes
    // a batch span the whole skew window: the replay ticks through billions of
    // empty cycles (4h wall for one cell) AND same-phase packets almost never
    // coexist -- OMP contention systematically understated. The honest shared
    // axis inside a process is the GLOBAL phase clock; the core's intra-phase
    // offset spreads injections deterministically within the phase.
    // 1.6 thread-MPI deterministic pricing: the batch-smoothed EWMA read is
    // wall-order-dependent (which drains completed before this access is a
    // host race), and making it causal across parked ranks is a conservative-
    // synchronization (PDES) problem. In thread mode we therefore price from
    // the STATIC analytic NoC latency -- topology-pure, load-independent,
    // bit-deterministic. The Garnet batch replay still runs and reports
    // measured contention in stats; it just does not feed back into per-access
    // latency. Documented model boundary (HANDOFF_16_THREAD_MPI.md).
    static bool mpiThreadDetPricing() {
        // Thread-based rank emulation is the only exec-method MPI model
        // (1.8.3): active whenever the launcher requested >1 rank and this
        // is not a per-rank trace-gen process. MUST match the plugin's
        // g_mpi_thread_mode resolution -- pricing and scheduling semantics
        // have to flip together. OS mode (PIMID_SYSTEM_MODE, set by the plugin
        // under a guest kernel) runs an MPI program as one process (the plugin's
        // g_mpi_thread_mode is off there), so it is priced as one: the
        // single-process cut, folded and reconciled at every phase barrier.
        // Before, its ranks were priced for thread-MPI while no barrier folded
        // or reconciled them: their accesses kept the replay's first prices and
        // took no reconciliation.
        static int v = -1;
        if (v < 0) {
            const char* r = getenv("PIMID_MPI_RANKS");
            v = (r && atoi(r) > 1 && !getenv("PIMID_MPI_RANK") && !getenv("PIMID_SYSTEM_MODE")) ? 1 : 0;
        }
        return v == 1;
    }

    /* 1.12.18 (OMP: the full thread-MPI mechanism):
     * a single-process exec run (shared memory: OpenMP, serial, co-sim OMP; the
     * QEMU plugin sets PIMID_EXEC_CUT before SimInit, the trace driver does not)
     * prices like thread-MPI: NoC records and DRAM replay keys on the core's
     * ROI-relative clock (cutRoiRel), folded at the consistent cut at the phase
     * barrier, NoC read from the epoch-frozen per-pair table, DRAM replay in
     * cut mode. Process-MPI ranks (PIMID_MPI_RANK) are untouched. */
    static bool singleProcCut() {
        static int v = -1;
        if (v < 0) v = (getenv("PIMID_EXEC_CUT") && !getenv("PIMID_MPI_RANK") && !mpiThreadDetPricing()) ? 1 : 0;
        return v == 1;
    }
    static bool cutPricing() { return (mpiThreadDetPricing() && !sharedNoc()) || singleProcCut(); }
    /* 1.12.18: the ROI-relative clock of the cut (single-process runs).
     * A device PE (Core::wakeStampable: its clock is its own timeline): its
     * clock minus ITS ROI origin (spOrigin). The origin starts as the PE's own
     * baseline at roi_begin and travels with the clock: a PE whose clock is
     * moved to a waker's (sync to waker) or a lock releaser's (lock handoff)
     * takes that core's origin, so PEs joined by a sync share one axis (a
     * parked worker woken by the opener is on the opener's origin; with its
     * own baseline it trailed it by the serial code before roi_begin, 31.5k
     * cycles on gemv_omp, and 3819 DRAM requests fell past the ROI end). A PE
     * never synced keeps its own baseline (the 1.12.17 kernels' workers: no
     * wake sync; one device origin for all put their whole ROI before it,
     * stamped 0, and the run time lost them). A host core (no wake sync; it
     * re-bases to the phase clock on join) keeps the host rule: its own clock
     * minus its clock at the ROI baseline snapshot (hierarchy.mpiRoiBaseCyc).
     * Co-sim offload: the device's ROI starts where the host's offload
     * doorbell is on the host's ROI-relative clock (after the flush and launch
     * charges), so the PEs' axis is shifted by that point (spDevShift): device
     * records then follow the host's flush writebacks, and the host core,
     * cut-active until it vacates, does not put the first device records
     * behind the cut. Thread-MPI keeps perCoreRoiRel. */
    static const uint32_t kSpOrigins = 4096;
    static std::atomic<uint64_t>* spOrigins() { static std::atomic<uint64_t> o[kSpOrigins]; return o; }
    static uint64_t spOriginOf(uint32_t c) {
        if (c < kSpOrigins) return spOrigins()[c].load(std::memory_order_relaxed);
        return (c < zinfo->numCores && zinfo->cores[c]) ? zinfo->cores[c]->getRoiBaseCycle() : 0;
    }
    static void spSetOrigin(uint32_t c, uint64_t o) { if (c < kSpOrigins) spOrigins()[c].store(o, std::memory_order_relaxed); }
    static uint64_t& spDevShift() { static uint64_t s = 0; return s; }
    /* 1.12.18 (W9): an OOO or in-order core (a host core, or a device PE of
     * an ooo_core / in_order_core model) keeps no exported roiBaseCycle and a
     * memory request carries its RAW clock (curCycle: halted and phantom-wait
     * cycles included), while its ROI end is read on the wall-free clock
     * (Core::getCycles()). wallFreeCycle moves a raw request cycle onto the
     * wall-free clock by the core's present offset between the two (0 for an
     * ALU core, whose clocks are one); roiOriginOf is the core's ROI origin
     * on that clock: its own roiBaseCycle when it exports one (ALU), else its
     * clock at the ROI baseline snapshot (hierarchy.mpiRoiBaseCyc) -- 0 for a
     * core that had not run yet, which is then its origin. coremodel_*_ooo_core
     * stamped absolute raw cycles (thread-MPI: replay 166x the window) or raw
     * cycles against a wall-free origin (OpenMP: 6688 ROI requests outside). */
    static uint64_t wallFreeCycle(uint32_t c, uint64_t raw) {
        Core* co = (c < zinfo->numCores) ? zinfo->cores[c] : nullptr;
        if (!co) return raw;
        const uint64_t r = co->pimidRawCycle(), a = co->getCycles();
        const uint64_t off = (r > a) ? r - a : 0;
        return (raw > off) ? raw - off : 0;
    }
    /* 1.12.21: an in-order / OOO core synced to a
     * waker or a lock releaser takes that core's origin: the origin that puts
     * it at the releaser's ROI-relative clock at the sync (its wall-free clock
     * then, minus the releaser's ROI-relative clock at the release). Cleared
     * at roi_begin; until set the snapshot origin below applies. */
    static std::atomic<uint64_t>* clkOrigins() { static std::atomic<uint64_t> o[kSpOrigins]; return o; }
    static std::atomic<uint8_t>* clkOriginSet() { static std::atomic<uint8_t> f[kSpOrigins]; return f; }
    static void clkClearOrigins() {
        for (uint32_t c = 0; c < kSpOrigins; c++) { clkOriginSet()[c].store(0, std::memory_order_relaxed); clkLastRec()[c].store(0, std::memory_order_relaxed); }
    }
    /* 1.12.21: the latest ROI-relative stamp an in-order / OOO core put on a
     * DRAM replay record: such a core issues a request at its dispatch cycle,
     * which can lie past its clock at the ROI end, so its ROI end (the run
     * time, source 3) is the later of the two -- no request of the ROI falls
     * outside the window. Not used for the ALU PE (a request returns before
     * its clock moves on). */
    static std::atomic<uint64_t>* clkLastRec() { static std::atomic<uint64_t> l[kSpOrigins]; return l; }
    static void clkNoteRec(uint32_t c, uint64_t stamp) {
        if (c >= kSpOrigins) return;
        uint64_t o = clkLastRec()[c].load(std::memory_order_relaxed);
        while (stamp > o && !clkLastRec()[c].compare_exchange_weak(o, stamp, std::memory_order_relaxed)) {}
    }
    static void clkAdoptRel(uint32_t c, uint64_t rel) {
        if (c >= kSpOrigins || c >= zinfo->numCores || !zinfo->cores[c]) return;
        const uint64_t wf = zinfo->cores[c]->getCycles();
        /* (1.12.287): a release's ROI-relative clock (cutRoiRel) is on the records' axis, so a device element's origin leaves the
         * doorbell's shift out: cutRoiRel adds it back */
        if (zinfo->cores[c]->pimidCacheDevice) rel = (rel > spDevShift()) ? rel - spDevShift() : 0;
        /* (1.12.288): and a host core takes it back to its own clock, which the origin is on; taken as it was, at two clocks its
         * records were scaled to the device's axis twice from this sync on */
        else rel = pimidDevToHost(rel);
        /* (1.12.189): signed (stored as its two's complement): a core that waited longer than the releaser has a
         * wall-free clock behind the releaser's ROI-relative clock, and its origin lies past its own clock */
        clkOrigins()[c].store((uint64_t)((int64_t)wf - (int64_t)rel), std::memory_order_relaxed);
        clkOriginSet()[c].store(1, std::memory_order_release);
    }
    static int64_t roiOriginOf(uint32_t c) {   // (1.12.189): signed, see clkAdoptRel
        if (c < kSpOrigins && clkOriginSet()[c].load(std::memory_order_acquire)) return (int64_t)clkOrigins()[c].load(std::memory_order_relaxed);   // 1.12.19
        Core* co = (c < zinfo->numCores) ? zinfo->cores[c] : nullptr;
        uint64_t base = co ? co->getRoiBaseCycle() : 0;
        if (base == 0 && zinfo->hierarchy.mpiRoiBaseCyc && c < zinfo->hierarchy.mpiRoiBaseCycN)
            base = zinfo->hierarchy.mpiRoiBaseCyc[c];
        return (int64_t)base;
    }
    /* (1.12.189): core c's ROI-relative clock at its wall-free cycle `cyc` (0 before its origin) */
    static uint64_t roiRelOf(uint32_t c, uint64_t cyc) {
        const int64_t v = (int64_t)cyc - roiOriginOf(c);
        return v > 0 ? (uint64_t)v : 0;
    }
    /* (1.12.270): a device PE's ROI-relative clock on its own origin, without a co-simulation's doorbell shift: 0 while the
     * PE has not run since its ROI origin (the consistent cut skips it, as it skips any core with no ROI traffic yet) */
    static uint64_t cutRoiRelOwn(uint32_t srcId, uint64_t cycle) {
        if (srcId < zinfo->numCores && zinfo->cores[srcId] && zinfo->cores[srcId]->pimidCacheDevice)   // (1.12.287): the host rule's origin
            return roiRelOf(srcId, wallFreeCycle(srcId, cycle));
        const uint64_t o = spOriginOf(srcId);
        return (cycle > o) ? cycle - o : 0;
    }
    static uint64_t cutRoiRel(uint32_t srcId, uint64_t cycle) {
        if (!singleProcCut()) return perCoreRoiRel(srcId, cycle);
        Core* co = (srcId < zinfo->numCores) ? zinfo->cores[srcId] : nullptr;
        if (co && co->wakeStampable()) {
            const uint64_t c = cycle + spDevShift(), o = spOriginOf(srcId);
            return (c > o) ? c - o : 0;
        }
        const uint64_t rel = roiRelOf(srcId, wallFreeCycle(srcId, cycle));   // 1.12.18 (W9)
        /* (1.12.287): a device element's axis starts at the doorbell (spDevShift above): without it, its records started from 0,
         * behind the cut the host had already moved through the flush and the launch, and the run time left those out */
        if (co && co->pimidCacheDevice) return rel + spDevShift();
        return (co && co->pimidDeviceGrid()) ? rel : pimidHostToDev(rel);   // (1.12.277): a host core on the device's axis; (1.12.283): a device element as it is
    }

    // 1.9.0 escape hatch (A/B only). Default thread-MPI pricing is now the
    // deterministic epoch-frozen MEASURED Garnet feedback (latencyForEpoch);
    // PIMID_MPI_ANALYTICAL_PRICING=1 restores the pre-1.9.0 analytical override
    // (static topology-pure one-way latency, load-independent) so the two models
    // can be compared on one binary. NOT for production sweeps.
    static bool forceAnalyticalPricing() {
        static int v = -1;
        if (v < 0) v = getenv("PIMID_MPI_ANALYTICAL_PRICING") ? 1 : 0;
        return v == 1;
    }

    /* (1.12.181): a co-sim message-passing rank past its window-close marker runs its post-ROI tail on its PE
     * (g_peTailRun, core.h). The tail is outside the priced window; its requests are still
     * timed and replayed, and the DRAM replay classes them outside the ROI (it nets rd/wr and replayPriced/
     * replayLat itself, applyOutside), but they are in none of the interface's other ROI counters, the DQ
     * data statistics, the residency markers and gap histograms, or the measured wire activity. The flag is
     * set for the access being served (this thread) and read where those are counted. */
    static bool& inTail() { static thread_local bool t = false; return t; }
    struct TailScope {
        bool prev;
        explicit TailScope(bool t) : prev(inTail()) { inTail() = t; }
        ~TailScope() { inTail() = prev; }
    };
    static void roiInc(Counter& c, uint64_t d = 1) { if (!inTail()) c.atomicInc(d); }

    /* System mode: the region's element accesses by the guest memory node of their line (0: the host's memory, or no
     * node; 1: the device's) and by their path: in the element's own unit, with no network hop (the routed path's
     * source and destination the same node, or a local path), or through the in-memory network. For the [pe] summary
     * line; the statistics are the counters above, in both modes. Zeroed at the region's start. */
    struct SysPathCount { std::atomic<uint64_t> n[2][2]; };
    static SysPathCount& sysPathCount() { static SysPathCount c; return c; }
    static void sysPathNote(Address lineAddr, bool own) {
        if (!zinfo->guestMem.on || inTail() || zinfo->terminationConditionMet) return;
        const int node = guestNodeOf((uint64_t)lineAddr << 6, nullptr);
        sysPathCount().n[node == 1 ? 1 : 0][own ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
    }
    static void sysPathReset() {
        for (int i = 0; i < 2; i++)
            for (int j = 0; j < 2; j++) sysPathCount().n[i][j].store(0, std::memory_order_relaxed);
    }
    /* the summary line, empty when no element access was counted */
    static std::string sysPathLine() {
        const SysPathCount& c = sysPathCount();
        uint64_t v[2][2];
        for (int i = 0; i < 2; i++)
            for (int j = 0; j < 2; j++) v[i][j] = c.n[i][j].load(std::memory_order_relaxed);
        const uint64_t own = v[0][0] + v[1][0], net = v[0][1] + v[1][1];
        if (own + net == 0) return std::string();
        char b[400];
        snprintf(b, sizeof(b), "[pe] PE memory accesses: %lu in the PE's own unit (no network hop), %lu through the in-memory"
                 " network; in the device's memory node %lu own unit / %lu network, in the host's memory node %lu own unit /"
                 " %lu network (ROI)", (unsigned long)own, (unsigned long)net, (unsigned long)v[1][0], (unsigned long)v[1][1],
                 (unsigned long)v[0][0], (unsigned long)v[0][1]);
        return std::string(b);
    }

    /* 1.12.17 (M1): see access(). */
    static bool mpiCommWindowAccess(const MemReq& req) {
        return req.srcId < zinfo->numCores && zinfo->cores[req.srcId] && zinfo->cores[req.srcId]->pimidCommParked;
    }

    /* (1.12.283): a device record's phase-mode stamp on the device's grid: phases x the device's phase plus the core's offset
     * in it (the DRAM replay places it on the device clock); phaseStamp itself stays the network's phase grid */
    static uint64_t phaseStampDev(uint64_t coreCycle) {
        if (pimidClkScaled()) return pimidDevEnd(zinfo->numPhases) + pimidDevPhaseCycles(coreCycle);   // (1.14.0): the exact boundaries
        const uint64_t pl = pimidPlDev() > 0 ? pimidPlDev() : 10000;
        return (uint64_t)zinfo->numPhases * pl + (coreCycle % pl);
    }
    /* (1.14.24): the access's cycle less the stamp its DRAM replay record takes (the axis the replay's refresh runs on): the
     * analytical bus calendars put the part's refresh windows where the replay has them. 0 with no replay. */
    static int64_t busReplayOrigin(uint32_t src, uint64_t cycle) {
        if (!zinfo->dramReplay || !zinfo->hierarchy.dramEpochReplay) return 0;
        const bool cut = zinfo->dramReplay->cutMode();
        if (cut && !zinfo->hierarchy.mpiNocBaselined) return 0;
        const uint64_t st = cut ? cutRoiRel(src, cycle) : phaseStampDev(cycle);
        return (int64_t)cycle - (int64_t)st;
    }
    static uint64_t phaseStamp(uint64_t coreCycle) {
        uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;
        // Stamp on numPhases -- THE SAME counter that gates batch claims -- not
        // on globPhaseCycles. glob freezes whenever the scheduler stops ticking
        // (thread leave/park at OMP region boundaries, termination tail) while
        // numPhases keeps advancing; stamping on the frozen clock while claiming
        // on the live one mixes eras inside a batch and the replay crawls
        // through the divergence window. Tying stamp and claim to ONE counter
        // makes a batch's span <= ~1 phase BY CONSTRUCTION.
        return (uint64_t)zinfo->numPhases * pl + (coreCycle % pl);
    }

    // -- Shared detailed-MPI NoC: ONE logical Garnet driven by ALL ranks ------
    // When the launcher exports PIMID_NOC_SHM (MPI + detailed), every rank
    // publishes its network-traversing accesses {src,dst,cycle} to its ring in
    // the shared log and, at its own phase drain, replays the IDENTICAL merged
    // multi-rank stream (up to the min-watermark consistent cut) through its
    // local Garnet replica. processBatch resets Garnet per drain, so a drain is
    // a pure function of the record window: N deterministic replicas of one
    // logical network, all seeing all ranks' packets. No barriers, no async
    // coordinator; quiescent (guest blocked in MPI) and exited ranks are exempt
    // from the cut, so no rank ever waits on another.
    struct SharedNoc {
        PimidNocHdr* h = nullptr;
        uint32_t rank = 0;
        uint32_t nranks = 1;
        std::vector<uint64_t> cursor;   // per-ring read position (this process)
        std::vector<uint64_t> lost;     // per-ring overwritten-before-read count
        uint64_t pressureDrains = 0;    // past-the-cut consumptions (valve hits)
        // Records consumed from the rings but not yet replayed. Replay happens
        // strictly in per-phase buckets up to the consistent cut; stamps beyond
        // the cut wait here. This makes the replayed windows a pure function of
        // SIMULATED time: host-scheduling skew between rank processes changes
        // only when buckets get replayed, never their contents. (Before this,
        // a drain replayed whatever had accumulated -- on a loaded host that
        // was thousands of phases lumped into one window, and simulated cycle
        // counts varied up to 9x with the execution venue.)
        std::vector<GarnetNetwork::BatchAccess> pending;
        lock_t lock;
    };
    static SharedNoc* sharedNoc() {
        static SharedNoc ctx;
        static std::once_flag onceFlag;
        std::call_once(onceFlag, []() {
            const char* nm = getenv("PIMID_NOC_SHM");
            const char* rk = getenv("PIMID_MPI_RANK");
            if (!rk) return;               // not an MPI rank: single-process Garnet
            if (!nm) {
                // MPI rank in detailed mode without the shared log = someone
                // bypassed the launcher. There is NO isolated multi-Garnet
                // mode to fall back to -- refuse rather than silently run N
                // blind networks.
                panic("[SharedNoC] detailed-MPI rank without PIMID_NOC_SHM: "
                      "the shared Garnet stream is the only MPI NoC model; "
                      "launch through pimid --mpi-ranks");
            }
            PimidNocHdr* h = pimid_noc_shm_attach(nm);
            if (!h) {
                panic("[SharedNoC] PIMID_NOC_SHM=%s attach failed: cannot run "
                      "detailed-MPI without the shared Garnet stream (no "
                      "isolated-Garnet fallback exists)", nm);
            }
            ctx.h = h;
            ctx.rank = (uint32_t)atoi(rk);
            ctx.nranks = h->nranks;
            ctx.cursor.assign(h->nranks, 0);
            ctx.lost.assign(h->nranks, 0);
            futex_init(&ctx.lock);
            pimid_noc_set_state(h, ctx.rank, PIMID_NOC_ACTIVE);
            info("[SharedNoC] rank %u/%u attached %s (ringSlots=%u nodes=%u "
                 "nodesPerRank=%u): ONE logical Garnet across all ranks",
                 ctx.rank, ctx.nranks, nm, h->ringSlots, h->numNodes,
                 h->nodesPerRank);
        });
        return ctx.h ? &ctx : nullptr;
    }

    // Collect the merged multi-rank stream and replay it through the local
    // Garnet replica in PER-PHASE BUCKETS up to the consistent cut. Never
    // blocks on peers: the cut is min-watermark over ACTIVE ranks;
    // quiescent/exited/not-yet-publishing ranks are exempt.
    //
    // VENUE INDEPENDENCE (defect #9): rings are always consumed fully into a
    // persistent pending buffer, but replay happens ONLY in complete
    // phase-sized buckets whose stamps are <= the cut. A drain that finds ten
    // thousand accumulated phases (host-loaded venue: rank processes skewed by
    // the OS scheduler) replays them as ten thousand single-phase windows --
    // byte-for-byte the same sequence a fast host produces by draining every
    // phase. Replayed contention is a pure function of the simulated-time
    // record stream; the host changes only when the arithmetic runs.
    // The old design replayed each drain's accumulation as ONE window, so
    // same-phase packets from skewed ranks landed in different windows
    // (contention undercounted up to 9x) and multi-phase lumps hit the replay
    // as synthetic bursts. The pressure valve no longer forces early replay
    // either -- backlogged records just wait in pending (memory, not skew).
    static void sharedNocDrain(GarnetNetwork* gn, SharedNoc* sn, uint64_t phaseNum) {
        futex_lock(&sn->lock);
        uint64_t cut = pimid_noc_cut(sn->h);
        // 1) Consume the rings fully into pending (never leave records exposed
        //    to overrun; the ring is the only lossy structure here).
        for (uint32_t r = 0; r < sn->nranks; r++) {
            PimidNocRank* rk = pimid_noc_rank(sn->h, r);
            PimidNocRec* ring = pimid_noc_ring(sn->h, r);
            uint64_t seq = __atomic_load_n(&rk->seq, __ATOMIC_ACQUIRE);
            uint64_t& cur = sn->cursor[r];
            if (seq > (uint64_t)sn->h->ringSlots &&
                cur < seq - sn->h->ringSlots) {
                // Producer lapped us: entries [cur, seq-ringSlots) are gone.
                uint64_t dropped = (seq - sn->h->ringSlots) - cur;
                sn->lost[r] += dropped;
                cur = seq - sn->h->ringSlots;
                warn("[SharedNoC] rank %u ring overran reader by %lu recs "
                     "(total lost from rank %u: %lu)",
                     r, dropped, r, sn->lost[r]);
            }
            while (cur < seq) {
                PimidNocRec rec = ring[cur & (sn->h->ringSlots - 1)];
                // Tear check: if the producer lapped us mid-copy, discard+resync.
                uint64_t seq2 = __atomic_load_n(&rk->seq, __ATOMIC_ACQUIRE);
                if (seq2 > (uint64_t)sn->h->ringSlots &&
                    cur < seq2 - sn->h->ringSlots) {
                    break;  // next drain's overrun branch resyncs + counts
                }
                sn->pending.push_back({rec.src, rec.dst, rec.cycle});
                cur++;
            }
        }
        // 2) Partition pending: stamps <= cut are FINAL (no rank can publish
        //    below its watermark) and get bucketed by phase; the rest wait.
        uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;
        std::map<uint64_t, std::vector<GarnetNetwork::BatchAccess>> buckets;
        std::vector<GarnetNetwork::BatchAccess> keep;
        keep.reserve(sn->pending.size());
        for (auto& a : sn->pending) {
            if (a.cycle <= cut) buckets[a.cycle / pl].push_back(a);
            else                keep.push_back(a);
        }
        sn->pending.swap(keep);
        if (sn->pending.size() > (size_t)sn->h->ringSlots * 4) {
            sn->pressureDrains++;
            if ((sn->pressureDrains & (sn->pressureDrains - 1)) == 0)  // 1,2,4,8...
                warn("[SharedNoC] pending backlog %zu recs beyond the cut "
                     "(a rank is far behind in host time; replay waits -- "
                     "correctness unaffected, memory grows; warnings: %lu)",
                     sn->pending.size(), sn->pressureDrains);
        }
        futex_unlock(&sn->lock);
        // 3) Replay each complete phase bucket in order, one reset per bucket:
        //    identical windows on every host, loaded or idle. (phaseNum tag is
        //    display-only in the replay; use each bucket's own phase.)
        for (auto& kv : buckets)
            gn->processBatchRecords(std::move(kv.second), kv.first);
        (void)phaseNum;
    }

    // -- 1.9.0 in-process thread-MPI NoC cut (deterministic epoch membership) ----
    // Per-core roiRel = curCycle - THIS core's own roiBaseCycle: a DETERMINISTIC,
    // cross-core-comparable stamp (unlike the wall-decoupled global numPhases).
    // Epoch index for an access on the epoch axis. Thread-MPI / OMP (sn == null)
    // key on the GLOBAL phase clock numPhases: it is advanced ONLY at the phase
    // barrier (all cores synced), so an access in numPhases-epoch k structurally
    // GATES on epoch k-1 being complete -- the barrier fold has already replayed it
    // (no blocking read needed). Shared/process MPI (sn != null) keys on roiRel.
    // Per-core deterministic roiRel: curCycle - THIS core's own roiBaseCycle. This
    // removes the cross-core startup SKEW (rank 0 did init, others spawned fresh),
    // so contemporaneous ROI accesses from different cores align on ONE axis.
    static uint64_t perCoreRoiRel(uint32_t srcId, uint64_t cycle) {
        /* 1.12.18 (W9): on the wall-free clock against the core's ROI origin
         * (wallFreeCycle / roiOriginOf); an ALU core is unchanged */
        return roiRelOf(srcId, wallFreeCycle(srcId, cycle));
    }

    // NoC read-lag in EPOCHS. The barrier cut folds roiRel up to min-active-roiRel;
    // with the cores kept within ~1 phase by the weave, a 2-epoch lag guarantees the
    // read epoch is already folded (the cut has cleared it) => no read/fold race.
    static const uint64_t kNocReadLagEpochs = 2;

    static uint64_t epochOfAccess(GarnetNetwork* gn, SharedNoc* sn,
                                  uint64_t reqCycle, uint32_t srcId) {
        uint32_t E = gn->detEpochPhases();
        uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;
        uint64_t epochLen = (uint64_t)pl * E;
        if (sn) {
            uint64_t base = zinfo->hierarchy.mpiNocRoiBase;
            uint64_t rel = (reqCycle > base) ? reqCycle - base : 0;
            return epochLen ? rel / epochLen : 0;
        }
        if (!zinfo->hierarchy.mpiNocBaselined) return 0;   // pre-ROI: bootstrap
        return epochLen ? perCoreRoiRel(srcId, reqCycle) / epochLen : 0;
    }

    // Epoch-frozen one-way NoC latency: read epoch (k - lag)'s frozen sample. The
    // barrier cut guarantees it is folded (complete) by construction; the lag
    // absorbs the small cross-core roiRel spread. 0 (bootstrap epochs) -> analytical.
    static uint32_t epochFrozenNocLat(GarnetNetwork* gn, SharedNoc* sn,
                                      uint64_t reqCycle, uint32_t srcId) {
        uint64_t k = epochOfAccess(gn, sn, reqCycle, srcId);
        uint64_t lag = sn ? 1 : kNocReadLagEpochs;
        return (k >= lag) ? gn->latencyForEpoch(k - lag) : 0;
    }

    /* 1.10.6: direction mix of the traffic offered to the channel DQ bus.
     * Aggregate, not per-channel: elements round-robin across channels, so
     * every channel sees statistically the same mix, and one pair of counters
     * keeps the deterministic (epoch-frozen) MPI path free of per-channel
     * ordering state. The RATIO is quantized to 1/64 before use, so the
     * rounding of the final wait is insensitive to the last few accesses. */
    struct DqMix {
        static inline std::atomic<uint64_t> reads{0};
        static inline std::atomic<uint64_t> writes{0};
    };

    /* MemObject::coldReset (simulation.roi_start: cold): the interface's queues and measured load as built -- the local
     * bus's bookings, the write buffer (its posted writes complete, untimed), the banks' busy times and this
     * interface's measured use of them, the write-power slot, the M/D/1 load estimate and the open-row registers. */
    uint64_t coldReset() override {
        futex_lock(&bankLock_);
        busBusy_.clear();
        if (zinfo->hierarchy.busMask) {   // (1.14.21): the DRAM buses' calendars
            BusBook& bb = BusBook::get();
            futex_lock(&bb.lock);
            for (auto& kv : bb.nodes) for (auto& c : kv.second) c.clear();
            for (auto& kv : bb.nodesNoRf) for (auto& c : kv.second) c.clear();
            bb.recs.clear(); bb.wait.clear(); bb.share.clear(); bb.price.clear(); bb.kappa.clear();
            bb.lag.clear(); bb.queue.clear(); bb.base.clear(); bb.lines.clear(); bb.blk.clear(); bb.slotOf.clear();   // (1.14.28): the backlog and
            bb.reachedEnd.clear(); bb.onWay.clear();                                                                  // the elements' cycles too
            futex_unlock(&bb.lock);
        }
        wb_.clear(); wbByDone_.clear(); wbLines_.clear(); wbBank_.clear();
        wbLast_ = ~0ull; wbPostThis_ = false;
        bankFree_.clear(); bankOwn_.clear(); bankOwnR_.clear();
        writeSlotFree_ = 0.0;
        futex_unlock(&bankLock_);
        futex_lock(&updateLock_);
        lastPhase_ = 0; smoothedPhaseAccesses_ = 0.0; curPhaseAccesses_ = 0; curLatency_ = localLatency_;
        futex_unlock(&updateLock_);
        for (uint64_t& r : lastRow_) __atomic_store_n(&r, ~0ull, __ATOMIC_RELAXED);
        DqMix::reads.store(0); DqMix::writes.store(0);
        return 0;
    }

    uint64_t access(MemReq& req) override {
        /* 1.11.97: a CLEAN eviction (PUTS) moves no data to the
         * array and is not an access: it returns at once, uncounted. For a
         * cache-based element a GETX is a read (the line is fetched for
         * ownership; the write to the array is the later PUTX); the cacheless
         * ALU element issues GETX for its stores (getxIsStore_, set by the
         * element wiring in init.cpp), where it IS the write. Until now every
         * PUTS was an access and every GETX a write, so a cached element's
         * read stream was priced with the row-miss and energy of writes. */
        if (req.type == PUTS) { *req.state = I; return req.cycle; }
        /* 1.12.17: an access made while the core is parked in an MPI comm window (a wait for a peer, its time rewound at
         * COMM_END) is not PE memory traffic: it returns at once, unpriced and uncounted. (1.13.2): the emulation
         * transport's registered memory is gone with that transport; a message's lines are its message engine's or the
         * PE's own accesses, priced as any. */
        if (mpiCommWindowAccess(req)) {
            switch (req.type) {
                case PUTX: *req.state = I; break;
                case GETS: *req.state = req.is(MemReq::NOEXCL) ? S : E; break;
                case GETX: *req.state = M; break;
                default: break;
            }
            return req.cycle + 1;
        }
        TailScope tailScope(req.srcId < MAX_THREADS && g_peTailRun[req.srcId]);   // (1.12.181)
        const bool isWrite = (req.type == PUTX) || (req.type == GETX && getxIsStore_);
        if (isWrite) DqMix::writes.fetch_add(1, std::memory_order_relaxed);
        else         DqMix::reads.fetch_add(1, std::memory_order_relaxed);
        if (__builtin_expect((req.flags & MemReq::PAGEWALK) != 0, 0) && xlc_ && !inTail()) {   // (1.14.21) a page walker's request
            (isWrite ? xlc_->wr : xlc_->rd).atomicInc();
            if (pathIsRemote(req.lineAddr)) xlc_->remote.atomicInc();
        }
        /* 1.11.8 PG residency: every device memory access rides the device MC
         * path, so devMC[0] is marked here, unconditionally, and that is
         * correct -- there is no path out of access() that skips the memory
         * controller. devMC[0] carries the aggregate device-MC activity
         * (per-channel split is a refinement once channel ids are surfaced
         * here -- stated, not hidden).
         *
         * 1.11.38: the NoC marker used to sit HERE too, on the
         * claim that every access "injects into the tree fabric". That is
         * true under detailed Garnet, which forces wantLocal false below and
         * routes everything -- but NOT under the analytical NoC, where a
         * local-region access takes the fast path and returns without a
         * packet, and not on the degenerate no-PE path, which says in its own
         * comment that it performs no traversal. Marking the fabric busy for
         * those accesses drove its idle residency to zero and cost it gating
         * credit it had earned. The NoC is now marked at the three sites that
         * actually generate fabric traffic; search pgres.noc.touch. */
        if (!inTail()) { uint64_t _ph = zinfo->numPhases;   // (1.12.181): not the tail
          zinfo->pgres.devMC[0].touch(_ph);
          zinfo->pgres.devMCGaps.event(req.cycle); }   // E17 measurement
        // Update coherence state
        switch (req.type) {
            case PUTS: case PUTX: *req.state = I; break;
            case GETS: *req.state = req.is(MemReq::NOEXCL) ? S : E; break;
            case GETX: *req.state = M; break;
        }

        uint32_t targetUnit = addrToUnit(req.lineAddr);

        // Memory behind a network. The simulator prices an access ONLY by WHERE
        // the data is: the PE's own placement region (isLocal, via the device-local
        // contiguous addrToUnit map) is CLOSE -> local fast path below; anywhere
        // else is FAR -> crosses the network (remote path below), real hop cost.
        // Nothing is moved or cached automatically -- keeping data close, reuse,
        // and any host/device staging are the USER's job (their code, or a
        // cache-based PE which ZSim already models). The ALU has no cache, so it
        // simply pays the distance.
        // DETAILED Garnet: there is NO computed / uniform-local shortcut. EVERY
        // access is a packet that travels the H-tree from the PE's home node to the
        // target node; Garnet returns the latency it actually took. Own subarray =
        // same node = 0 network hops; a nearer unit = fewer hops; a farther one =
        // more -- the tiering is whatever the real tree yields, at the placement
        // level's resolution. So do not special-case "local"; route all traffic
        // through the network path below. (isLocal is kept only for the analytical
        // NoC, which has no packets and must fall back to a distance model.)
        /* (1.12.247): on an SRAM/NVM die an access inside the element's slot crosses the element's local bus, in both
         * network models; only an access to another element's slot travels the fabric. */
        /* (1.12.258): memory.local_path garnet: on the detailed fabric every access is a packet; the analytical model
         * prices an access inside the element's group by the same router path (localRouterAccess). */
        /* (1.12.266): memory.write_buffer_entries -- a read of a line a buffered write holds is answered by the element's
         * controller from its write buffer, with no path or bank access */
        if (!isWrite && zinfo->hierarchy.writeBufferEntries && isLocal(targetUnit)) {
            futex_lock(&bankLock_);
            wbFree(req.cycle);
            const bool fwd = wbLines_.count(req.lineAddr) > 0;
            futex_unlock(&bankLock_);
            if (fwd) {
                uint32_t lat = 1 + localLinkLat_;
                if (zinfo->hierarchy.mcStandalone) {
                    lat += mcHopLatency(targetUnit, req.cycle, req.srcId, false);
                    if (!inTail()) { zinfo->pgres.noc.touch(zinfo->numPhases); zinfo->pgres.nocGaps.event(req.cycle); }
                }
                if (wbDbg_) roiInc(profWbFwd_);
                roiInc(profLocalAccesses_);
                roiInc(profLocalLatency_, lat);
                sysPathNote(req.lineAddr, true);
                traceNote(lat);   // (1.14.21)
                return req.cycle + lat;
            }
        }
        /* (1.14.72) simulation.ooo_replay: core: the access gets its number at its element (one_line.h) */
        const uint64_t tag = one_line::Table::get().open(req.srcId) && !inTail() && !zinfo->terminationConditionMet && req.type != PUTX && !req.is(MemReq::PF_TRAFFIC) &&
                             !DramEpochReplay::inDmaBurst() && dmaLine() == 0 ? one_line::Table::get().begin(req.srcId, req.cycle) + 1 : 0;
        struct LineTag { explicit LineTag(uint64_t t) { DramEpochReplay::setLineTag(t); } ~LineTag() { DramEpochReplay::setLineTag(0); } };   // for the record of its bank access
        wbPostThis_ = isWrite && zinfo->hierarchy.writeBufferEntries && isLocal(targetUnit);   // (1.12.266): booked as a posted write
        const bool caNet = zinfo->garnetNetwork && zinfo->garnetNetwork->isCycleAccurate();
        bool wantLocal = (caNet && (zinfo->hierarchy.routeAllAccesses || !zinfo->hierarchy.localBusCycles))
                         ? false : isLocal(targetUnit);
        /* (1.14): one definition of local in both models. On a DRAM device under the analytical
         * model only the unit the element is attached to is local; the other units of its slot (owned, extended) take
         * the analytical remote path, the tree walk the detailed fabric routes them on. SRAM/NVM (their local bus) and
         * the garnet local paths are unchanged. (ORG3's prototype, measured: detailed 33/33 identical.) */
        if (!caNet && !zinfo->hierarchy.localBusCycles && !zinfo->hierarchy.routeAllAccesses)
            wantLocal = (targetUnit == representativeUnit());
        /* A unit whose memory hangs at another point of the built tree than the element's interface (one interface for a whole
         * rank or channel) is reached over the tree, as on the detailed network. */
        if (wantLocal && !caNet && zinfo->garnetNetwork && !zinfo->hierarchy.localBusCycles && !zinfo->hierarchy.routeAllAccesses &&
            !zinfo->hierarchy.indieFabric && !mpiThreadDetPricing()) {
            const int ep = unitToEndpoint(targetUnit);
            if (ep >= 0 && (uint32_t)ep != (uint32_t)mcId_ && zinfo->garnetNetwork->tripMessage((uint32_t)mcId_, (uint32_t)ep, true)) wantLocal = false;
        }
        if (wantLocal) {
            bool byReplay = false;
            LineTag lt(tag);
            uint32_t lat = (zinfo->hierarchy.routeAllAccesses ? localRouterAccess(req, &byReplay, targetUnit)   // (1.12.258)
                            : zinfo->hierarchy.localBusCycles ? localBusAccess(req, &byReplay)   // (1.12.258): bus and bank composed
                                                            : localAccessLatency(req, &byReplay)) + localLinkLat_;

            // DRAM channel bandwidth bottleneck (accuracy fix): even a "local"
            // bank access consumes the shared DRAM channel's DQ bandwidth. In
            // detailed (cycle-accurate) mode, charge the shared M/D/c channel-BW
            // queueing wait so the aggregate effective DRAM BW is capped at the
            // datasheet value across ALL bank-MIs.
            {
                GarnetNetwork* gnLocal = zinfo->garnetNetwork;
                if (gnLocal && gnLocal->isCycleAccurate() &&
                    zinfo->hierarchy.nocAggBandwidthMBs > 0) {
                    if (!byReplay && !channelInReplay_()) lat += channelBandwidthWait(req.srcId, req.cycle);
                }
            }

            // Standalone MC: the MC fronting this memory is a SEPARATE NoC
            // endpoint (one per memory org), so even a local PE access must
            // cross the NoC to reach the MC (core -> MC node -> memory). Charge an
            // extra one-RTT NoC hop to the MC node on top of the local access.
            // Standalone MC: each memory org fronts a separate NoC endpoint, so a
            // PE access crosses the NoC to its MC node. This hop is the near-data
            // LATENCY differentiator: finer placement co-locates the PE with its
            // own MC (fewest hops -> fastest), coarser placement reaches a distant
            // shared MC (more hops). Keep it for device-only AND co-sim.
            uint32_t mcHop = 0;   // (1.12.266): a standalone controller's hop, in a posted write's acknowledgement too
            if (zinfo->hierarchy.mcStandalone) {
                mcHop = mcHopLatency(targetUnit, req.cycle, req.srcId, (req.type == PUTX) || (req.type == GETX && getxIsStore_));
                lat += mcHop;
                // E16 site 1: the ONLY fabric traffic a local access makes.
                if (!inTail()) { zinfo->pgres.noc.touch(zinfo->numPhases);   // (1.12.181): not the tail
                zinfo->pgres.nocGaps.event(req.cycle); }   // E17 measurement
            }

            /* (1.12.266): memory.write_buffer_entries -- a write the element's controller posts is acknowledged when the
             * controller has taken it; the blocking latency above is when it completes (pushed back by reads served
         * ahead of it, as postWrite records) */
            const uint32_t blocking = lat;
            if (isWrite && zinfo->hierarchy.writeBufferEntries)
                lat = postWrite(req, req.cycle, req.cycle + lat) + localLinkLat_ + mcHop;
            recordOwnBank_(req, blocking, lat, mcHop, tag);
            roiInc(profLocalAccesses_);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
            roiInc(profLocalLatency_, lat);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
            noteRowAccess(targetUnit, req.lineAddr);   // 1.11.52 (D003)
            sysPathNote(req.lineAddr, true);
            traceNote(lat);   // (1.14.21)
            return req.cycle + lat;
        } else {
            // Remote: route through network to destination MI
            uint32_t myUnit = representativeUnit();
            bool byReplay = false;
            /* (1.12.258): memory.local_path garnet on the detailed fabric: the bank starts when the request has
             * arrived, priced below once the request's leg is known */
            const bool deferBank = zinfo->garnetNetwork && zinfo->garnetNetwork->isCycleAccurate() &&
                                   (zinfo->hierarchy.routeAllAccesses || zinfo->garnetNetwork->closedLoop());   // (1.14.27): the closed loop: always
            auto bank = [&](uint64_t at = ~0ull) { LineTag lt(tag); return localAccessLatency(req, &byReplay, at); };
            uint32_t remoteLat = deferBank ? 0 : bank();

            GarnetNetwork* gn = zinfo->garnetNetwork;
            if (gn && gn->isCycleAccurate()) {
                // EVERY access TRAVELS the sparse H-tree. endpointForUnit maps the
                // target unit to its Garnet endpoint: the PE index if the unit hosts
                // a PE, else the abstract endpoint of its DEEPEST LIVE region -- a
                // non-PE unit routes to that region's terminus (invariant #4), so its
                // network distance is the real tier (same bank as a PE < other
                // bank-group < other channel) and the DRAM device time is still
                // charged via remoteLat below. src = THIS PE (endpoint == mcId_);
                // dst==src (own unit) = 0 network hops = near-data; nearer = fewer
                // hops; farther = more.
                int dstEp = unitToEndpoint(targetUnit);
                if (dstEp < 0 && deferBank) remoteLat = bank();
                if (dstEp < 0) {
                    // Degenerate: the tree has no PEs (no placement) -> nothing to
                    // route to. Price as plain Ramulator DRAM (no Garnet traversal).
                    uint32_t lat = remoteLat + 2 * localLinkLat_;
                    if (zinfo->hierarchy.nocAggBandwidthMBs > 0) if (!byReplay && !channelInReplay_()) lat += channelBandwidthWait(req.srcId, req.cycle);
                    // E16: no traversal happens here (see the comment above), so
                    // the fabric is marked only for the MC hop, as in the local
                    // path -- not by falling through to the routed-path marker.
                    if (zinfo->hierarchy.mcStandalone) {
                        lat += mcHopLatency(targetUnit, req.cycle, req.srcId, (req.type == PUTX) || (req.type == GETX && getxIsStore_));
                        if (!inTail()) { zinfo->pgres.noc.touch(zinfo->numPhases);   // (1.12.181): not the tail
                zinfo->pgres.nocGaps.event(req.cycle); }   // E17 measurement
                    }
                    noteRowAccess(targetUnit, req.lineAddr);   // 1.11.52 (D003)
            roiInc(profRemoteAccesses_);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
                    roiInc(profRemoteLatency_, lat);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
                    sysPathNote(req.lineAddr, true);
                    traceNote(lat);   // (1.14.21)
                    return req.cycle + lat;
                }
                // E16 site 2: past the degenerate check, every access here is a
                // real packet on the H-tree. dst==src is 0 HOPS but still an
                // injection at the node, so it counts as fabric activity.
                if (!inTail()) { zinfo->pgres.noc.touch(zinfo->numPhases);   // (1.12.181): not the tail
                zinfo->pgres.nocGaps.event(req.cycle); }   // E17 measurement
                /* (1.12.246): a flat fabric's nodes are the device's units (shared I/O): the element sits at its home
                 * unit's node and an access goes to the node of the unit it reads; the tree's endpoint ids are the
                 * tree's, not the flat fabric's. */
                const bool flatNodes = gn->isFlatTopology() && zinfo->hierarchy.connectionMode == 0;
                uint32_t srcNode = (flatNodes ? representativeUnit() : (uint32_t)mcId_) % gn->getNumNodes();
                uint32_t dstNode = (flatNodes ? targetUnit : (uint32_t)dstEp) % gn->getNumNodes();
                /* (control messages): the access is two messages on Garnet's
                 * own classes -- a read: a CONTROL request (the 64-bit header word,
                 * src -> dst) + a DATA response (header + line, dst -> src); a write: a
                 * DATA request + a CONTROL ack. Both are replayed (contention, flits) and
                 * the access pays request leg + response leg, each at its class's
                 * measured pair latency. The response leaves the target when the
                 * request has arrived and the target's access is done (request stamp +
                 * request leg + remoteLat). The shared multi-rank log (PIMID_NOC_SHM)
                 * carries no message class: there the access stays one data message
                 * (RTT = 2 x its one-way latency), as before. */
                const bool isWr = (req.type == PUTX) || (req.type == GETX && getxIsStore_);
                const bool loopSt = req.type == GETX && getxIsStore_ && zinfo->dramReplay && gn->closedLoop();   // (1.14.53): the DRAM controller takes a store into its write queue; a cache's writeback (PUTX) holds nobody
                const bool ctrlMsgs = (sharedNoc() == nullptr);
                const bool reqCtrl = ctrlMsgs && !isWr;
                /* (1.14.21): a data message carries what the DRAM's buses gate it on (0 where there are none) */
                const uint32_t tagReq = (zinfo->hierarchy.busMask && !reqCtrl && ctrlMsgs) ? busTagOf(2, targetUnit) : 0u;
                const uint32_t tagResp = (zinfo->hierarchy.busMask && ctrlMsgs && !isWr) ? busTagOf(1, targetUnit) : 0u;
                uint64_t respStamp = 0; bool respRec = false;
                uint32_t legReq = 0, legResp = 0;
                /* (measured wire activity) the data message this access
                 * puts on the tree -- PIMID's own header with its real field values (PIMID's own packet header)
                 * (destination, source, type, tag; the line address on a write request) + the line
                 * this access already read (localAccessLatency above; no second read) -- counted on
                 * this source port's stream. Only a traversing packet (src != dst), only before the
                 * ROI end (as the fabric replay). */
                auto countWire = [&]() {   // (1.12.258): after the line's read (the bank's access)
                    countWireData_(req, srcNode, dstNode, ctrlMsgs);
                };
                if (!deferBank) countWire();
                uint32_t networkLat;
                // Synchronous shared-Garnet accounting (the ONLY detailed NoC):
                // record this access and drain the batch on the critical path at
                // each phase boundary. The drain flag keeps the watchdog from
                // misreading the frozen phase clock as a fake-leave stall.
                //   Single process (OMP/device): record on the in-process Garnet.
                //   MPI shared mode (PIMID_NOC_SHM): publish to the cross-rank
                //   shared log instead, and drain the MERGED multi-rank stream --
                //   one logical Garnet driven by all ranks' traffic.
                SharedNoc* sn = sharedNoc();
                // Thread-MPI (one process, N core-threads, one Garnet): NOT the shm
                // path (sn==null). Uses the in-process per-core roiRel cut.
                bool threadDet = mpiThreadDetPricing() && !sn;
                // POST-ROI GUARD: at ROI end the plugin requests termination and
                // the scheduler -- the only writer of globPhaseCycles -- stops
                // advancing it, while instrumentation keeps running until the
                // watchdog ends the sim. Records stamped in that regime carry a
                // FROZEN phase clock and mix eras inside one batch: the replay
                // then ticks through a fake multi-billion-cycle span (hours of
                // wall for a post-ROI checksum loop nobody measures). Nothing
                // reported lives outside the ROI, so the post-ROI tail keeps
                // paying the last measured latencies but feeds the replay
                // NOTHING.
                bool postRoi = zinfo->terminationConditionMet;
                bool loopRec = false, stage = false; int32_t loopMem = 0;   // (1.14.27): loopMem: the memory time the closed loop measured (0: none yet)
                if (!postRoi) {
                if (sn) {
                    // ROI-RELATIVE clock: per-rank absolute cycles carry huge
                    // startup skew (QEMU boot staggering) and are NOT comparable
                    // across ranks -- publishing on them pins the merged-replay
                    // cut at the slowest-starting rank and overruns the rings.
                    // roiRel (cycle - this rank's ROI baseline) is the
                    // established floor-free cross-rank axis (1.3.x rendezvous).
                    // Pre-baseline (startup/warmup) traffic is not published.
                    if (zinfo->hierarchy.mpiNocBaselined) {
                        uint64_t base = zinfo->hierarchy.mpiNocRoiBase;
                        uint64_t rel = (req.cycle > base) ? req.cycle - base : 0;
                        if (srcNode != dstNode)   // src==dst never traverses
                            pimid_noc_publish(sn->h, sn->rank, srcNode, dstNode, rel);
                        else
                            pimid_noc_touch(sn->h, sn->rank, rel);
                    }
                } else if (threadDet) {
                    // Thread-MPI: record ONLY post-ROI-baseline. The pre-ROI init /
                    // data-prep runs on rank 0 SOLO for thousands of phases while the
                    // other ranks spawn (wall-dependent), and its traffic would
                    // otherwise pollute the epoch table and make the ROI pricing
                    // wall-dependent (the FIRST-DIVERGENCE was exactly a pre-ROI
                    // rank-0 access). The record is stamped on the per-core roiRel
                    // axis (skew-free); the replay/fold is NOT done here on the access
                    // path -- it is done at the phase barrier by the single-threaded
                    // barrier cut (foldByCut from EndOfPhaseActions).
                    if (zinfo->hierarchy.mpiNocBaselined) {
                        respStamp = perCoreRoiRel(req.srcId, req.cycle);
                        if (gn->stageMode()) stage = srcNode != dstNode; else if (!gn->closedLoop()) gn->recordBatchAccess(srcNode, dstNode, respStamp, reqCtrl, tagReq, true); else loopRec = true;   // (1.14.27): as one round trip, below
                        respRec = ctrlMsgs;
                    }
                } else {
                    // OMP / non-MPI: record on the global phase clock. 1.12.18
                    // (epoch-frozen): no inline drain by the
                    // first access thread of a phase; the records are folded at
                    // the phase barrier (EndOfPhaseActions) and the pair table
                    // read below changes only there (GarnetNetwork::frozenPublish_).
                    // 1.12.18 (full mechanism): after the ROI
                    // baseline on the core's ROI-relative clock, folded at the
                    // consistent cut (as thread-MPI); before it on the phase grid.
                    respStamp = (singleProcCut() && zinfo->hierarchy.mpiNocBaselined)
                              ? cutRoiRel(req.srcId, req.cycle) : phaseStamp(req.cycle);
                    if (gn->stageMode()) stage = srcNode != dstNode; else if (!gn->closedLoop()) gn->recordBatchAccess(srcNode, dstNode, respStamp, reqCtrl, tagReq, true); else loopRec = true;   // (1.14.27): as one round trip, below; (1.14.72): stage
                    respRec = ctrlMsgs;
                }
                if (sn && zinfo->numPhases > batchLastPhase_) {
                    __sync_fetch_and_add(&zinfo->hierarchy.nocInlineDrain, 1);
                    sharedNocDrain(gn, sn, zinfo->numPhases);
                    __sync_fetch_and_sub(&zinfo->hierarchy.nocInlineDrain, 1);
                    batchLastPhase_ = zinfo->numPhases;
                }
                }  // !postRoi
                if (zinfo->hierarchy.busMask && srcNode != dstNode && !flatNodes) busWalk(req, targetUnit, isWr, 0, 0, false);   // (1.14.21): the report's counts

                // Own unit (src == dst): the packet does not traverse the tree
                // -- 0 network hops, the near-data case the placement model
                // exists to express. The replay itself already treats src==dst
                // as non-traversing (it never enters Garnet); the CHARGE must
                // match, or near-data pays the batch average of everyone
                // else's deep-tree traffic and the placement tiers collapse.
                // Cross-tree accesses use the Garnet-measured RTT (bootstrap
                // with analytical until the first drain publishes).
                if (srcNode == dstNode) {
                    networkLat = 0;
                } else {
                    // 1.9.0 pricing:
                    //  - thread-MPI DEFAULT: epoch-frozen MEASURED Garnet feedback
                    //    (deterministic keyed lookup of the prior epoch's sample);
                    //  - PIMID_MPI_ANALYTICAL_PRICING=1: static analytical override;
                    //  - OMP/non-MPI: live rolling EWMA (unchanged).
                    uint32_t garnetLat;
                    /* A pair without a measurement pays what its two messages take on the idle tree, each with its own length on the
                     * narrowest link of the way: what the network measures without load. The tier walk below charges a line's length at every
                     * level, both ways; it stays where no built tree is known. */
                    auto idleLegs = [&]() {
                        const auto idle = [&](uint32_t s, uint32_t d, bool c) { return flatNodes ? gn->flatIdle(s, d, c) : gn->tripMessage(s, d, c); };   // a flat fabric (elements at mats): its own way
                        const uint32_t q = legReq ? legReq : idle(srcNode, dstNode, reqCtrl);
                        const uint32_t p = legResp ? legResp : ctrlMsgs ? idle(dstNode, srcNode, isWr) : q;
                        if (q && p) { legReq = q; legResp = p; }
                    };
                    if (mpiThreadDetPricing()) {
                        if (forceAnalyticalPricing() || sn) {
                            garnetLat = forceAnalyticalPricing()
                                ? 0
                                : epochFrozenNocLat(gn, sn, req.cycle, req.srcId);
                            legReq = legResp = garnetLat;   /* the shared multi-process NoC keeps the epoch mean */
                        } else {
                            /* (1.12.237): THIS pair's epoch-frozen measured latency, each leg at its own class
                             * (as the shared-memory path prices a pair since 1.11.97). The epoch-wide mean priced a near
                             * and a far pair alike and gave every rank the same cost per access, so ranks
                             * running the same code could lock into step and inject in bursts, and the
                             * lagged mean fed that back: the same cell landed in a fast or a slow state
                             * depending on its memory layout. The pair's value is its mean over the last
                             * W folded epochs; a pair with no sample there takes the ladder cost of its
                             * distance; the bootstrap epochs keep the static average. */
                            const uint64_t kE = epochOfAccess(gn, sn, req.cycle, req.srcId);
                            legReq = legResp = 0;
                            const uint64_t nF = gn->tmFoldedEpochs();
                            if (kE >= kNocReadLagEpochs && nF > 0) {
                                /* the newest epoch that is wholly folded: a rank far ahead of the
                                 * slowest one reads the latest measurement, never an unfolded epoch */
                                const uint64_t eR = std::min<uint64_t>(kE - kNocReadLagEpochs, nF - 1);
                                legReq = gn->tmFrozenPairLatency(eR, srcNode, dstNode, reqCtrl);   // (1.14.27): in the closed loop the pair's smallest latency; the rest in loopMem
                                legResp = ctrlMsgs ? gn->tmFrozenPairLatency(eR, dstNode, srcNode, ctrlMsgs && isWr) : legReq;
                                const bool sampled = legReq && legResp;
                                idleLegs();
                                if (!legReq || !legResp) {
                                    uint32_t lad = 0; uint32_t pl[8]; uint64_t wc = 0;
                                    if (treeWalk((int)mcId_, dstEp, pl, nullptr, &wc)) lad = (uint32_t)wc;
                                    else lad = (uint32_t)computeHierTraversal(
                                        myUnit, targetUnit,
                                        zinfo->hierarchy.levelLatency, zinfo->hierarchy.bridgeLatency,
                                        zinfo->hierarchy.placementLevel, zinfo->hierarchy.subarraysPerBank,
                                        zinfo->hierarchy.banksPerBG, zinfo->hierarchy.bgPerChip,
                                        zinfo->hierarchy.chipsPerRank, zinfo->hierarchy.ranksPerChannel);
                                    if (!legReq) legReq = lad;
                                    if (!legResp) legResp = lad;
                                }
                                if (sampled) roiInc(profPairSampled_); else roiInc(profPairFallback_);
                            }
                            if (gn->closedLoop() && !gn->stageMode() && kE >= kNocReadLagEpochs && nF > 0)   // (1.14.27)
                                loopMem = gn->frozenWait((int64_t)std::min<uint64_t>(kE - kNocReadLagEpochs, nF - 1), srcNode, loopSt);
                            garnetLat = legReq;
                        }
                    } else {
                        /* 1.11.97: THIS PAIR's measured latency,
                         * not the batch-wide mean -- a near unit and a far one used
                         * to cost the same. A pair with no sample yet takes the
                         * ladder cost of its tree distance (the analytical tier
                         * walk), never the global average. */
                        int64_t fe = -2;   // -2: the live table
                        if (singleProcCut() && zinfo->hierarchy.mpiNocBaselined) {
                            /* 1.12.18: the frozen per-pair table
                             * of epoch k - lag, k the epoch of this access on its
                             * core's ROI-relative clock (lag as thread-MPI's). */
                            const uint32_t E = gn->detEpochPhases();
                            const uint64_t eL = (uint64_t)(pimidEpochPl() > 0 ? pimidEpochPl() : 10000) * (E > 0 ? E : 1);
                            const uint64_t k = cutRoiRel(req.srcId, req.cycle) / eL;
                            fe = (k >= kNocReadLagEpochs) ? (int64_t)(k - kNocReadLagEpochs) : -1;
                            /* (1.14.24) the region's first epochs: an access of epoch 1 reads epoch 0 once that is
                             * published (published at the phase barriers only: the same for every thread order), so one
                             * epoch, not two, runs at the latencies the region began with before the price reaches
                             * it. noc.det_unpriced_start: both, as 1.14.23. */
                            static const bool oldStart = []{ const char* d = getenv("PIMID_DET_UNPRICED_START"); return d && atoi(d) != 0; }();
                            if (!oldStart && k >= 1 && k < kNocReadLagEpochs) fe = (int64_t)(k - 1);
                        }
                        /* (control messages): each leg at its own class's pair latency
                         * (the request src -> dst, the response dst -> src) */
                        auto pairOf = [&](uint32_t s, uint32_t d, bool c) -> uint32_t {
                            return (fe != -2) ? gn->frozenPairLatency(fe, s, d, c) : gn->getPairLatency(s, d, c);
                        };
                        legReq = pairOf(srcNode, dstNode, reqCtrl);   // (1.14.27): in the closed loop the pair's smallest latency; the rest in loopMem
                        legResp = ctrlMsgs ? pairOf(dstNode, srcNode, ctrlMsgs && isWr) : legReq;
                        if (!legReq || !legResp) roiInc(profPairFallback_);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
                        else roiInc(profPairSampled_);
                        idleLegs();
                        garnetLat = (legReq && legResp) ? legReq : 0;
                        if (garnetLat == 0) {
                            /* 1.11.97 (+): the unsampled pair's ladder
                             * cost is its distance on the BUILT tree. */
                            {
                                uint32_t pl[8]; uint64_t wc = 0;
                                if (treeWalk((int)mcId_, dstEp, pl, nullptr, &wc)) garnetLat = (uint32_t)wc;
                                else garnetLat = (uint32_t)computeHierTraversal(
                                    myUnit, targetUnit,
                                    zinfo->hierarchy.levelLatency, zinfo->hierarchy.bridgeLatency,
                                    zinfo->hierarchy.placementLevel, zinfo->hierarchy.subarraysPerBank,
                                    zinfo->hierarchy.banksPerBG, zinfo->hierarchy.bgPerChip,
                                    zinfo->hierarchy.chipsPerRank, zinfo->hierarchy.ranksPerChannel);
                            }
                            /* a leg with no sample yet takes the ladder cost (control messages) */
                            if (!legReq) legReq = garnetLat;
                            if (!legResp) legResp = garnetLat;
                        }
                        if (gn->closedLoop() && !gn->stageMode()) loopMem = (singleProcCut() && zinfo->hierarchy.mpiNocBaselined) ? gn->latestWait(srcNode, loopSt) : gn->frozenWait(fe, srcNode, loopSt);   // (1.14.27)
                    }
                    if (!legReq) legReq = zinfo->hierarchy.nocAvgOneWayLatency;
                    if (!legResp) legResp = zinfo->hierarchy.nocAvgOneWayLatency;
                    if (loopRec) loopMem = gn->loopCharge(loopMem, targetUnit, loopSt);   // (1.14.27): half of the wait beyond the memory's own time; the rest is settled at the barrier
                    if (loopMem > 1) loopMem -= (int32_t)gn->loopTake(req.srcId, (uint32_t)loopMem - 1);   // (1.14.27): what it was charged too much before
                    if (loopMem < 0) { legResp = (uint32_t)std::max<int64_t>(1, (int64_t)legResp + loopMem - 1); loopMem = 1; }   // (1.14.27): a first price (the tier walk) above what the path takes
                    networkLat = legReq + legResp;   // request leg + response leg (control messages)
                }
                if (l0InRoi()) { l0DetN_++; l0Loc_ += 2 * localLinkLat_; gn->countRoiLegs(srcNode, dstNode, reqCtrl, ctrlMsgs && isWr, ctrlMsgs); }   // (1.14.24)
                uint64_t loopSeq = 0;   // (1.14.27): the access's record in the DRAM controller's replay
                if (deferBank) {   // (1.12.258): the bank at the request's arrival
                    DramEpochReplay::setNet(false);
                    loopMem_() = (loopRec && srcNode != dstNode) ? (loopMem > 0 ? loopMem : -1) : 0;   // (1.14.27): -1: the loop's, not measured yet (the memory replay's price, not its settlement)
                    DramEpochReplay::NetLeg leg;   // (1.14.27): the network stage
                    if (stage) { leg.src = srcNode; leg.dst = dstNode; leg.tagReq = tagReq; leg.tagResp = tagResp; leg.lq = legReq; leg.lr = legResp;
                                 leg.ctrl = reqCtrl ? 1 : 0; leg.rctrl = (ctrlMsgs && isWr) ? 1 : 0; leg.rmsg = respRec ? 1 : 0; DramEpochReplay::setStage(&leg); }
                    remoteLat = bank(req.cycle + legReq);
                    if (stage && DramEpochReplay::stageTaken()) { stage = false; respRec = false; }   // the replay sends both legs
                    DramEpochReplay::setStage(nullptr);
                    loopMem_() = 0; loopSeq = DramEpochReplay::joinSeq(); DramEpochReplay::setNet(false);
                    countWire();
                }
                /* the response message (control messages): from the target back to the
                 * requester, injected when the request has arrived (its leg) and the
                 * target's access is done (remoteLat), on the request's clock axis */
                if (stage && !postRoi) gn->recordBatchAccess(srcNode, dstNode, respStamp, reqCtrl, tagReq, true);   // (1.14.27): no DRAM record took it: at its time, as its reply below
                if (loopRec) {   // (1.14.27) simulation.det_closed_loop
                    const uint32_t own = remoteLat;
                    if (srcNode != dstNode && !byReplay && loopMem > 0) remoteLat = (uint32_t)loopMem;   // a memory without a DRAM replay: the measured wait holds its time too (less the refund, as booked)
                    if (srcNode != dstNode) gn->recordRoundTrip(req.srcId, srcNode, dstNode, respStamp, reqCtrl, tagReq, legReq, remoteLat, own, legResp, respRec, ctrlMsgs && isWr, tagResp, targetUnit, isWr && byReplay, loopSeq, bankOther_(targetUnit), loopSt, ~0u, tag);
                    if (bankSvcCycles_ > 0.0 && srcNode != dstNode) bankNote().on = false;
                } else if (respRec && !postRoi && srcNode != dstNode)
                    gn->recordBatchAccess(dstNode, srcNode, respStamp + legReq + remoteLat, ctrlMsgs && isWr, tagResp);

                uint32_t totalLat = networkLat + remoteLat + 2 * localLinkLat_;
                if (pimid::debugChecks() && l0InRoi()) { dbgDN_++; dbgDNet_ += networkLat; dbgDRem_ += remoteLat; dbgDTot_ += totalLat; }   // debug trace
                // DRAM channel bandwidth bottleneck (accuracy fix): the H-tree
                // Garnet replays accesses at their original (load-spread) cycles
                // and resets per drain, so it never models the SHARED DRAM
                // channel saturating -- detailed otherwise permits ~num_banks x
                // per-MI BW. Add a shared M/D/c channel-BW queueing wait so
                // effective aggregate DRAM BW is capped at the datasheet value.
                if (zinfo->hierarchy.nocAggBandwidthMBs > 0) {
                    if (!byReplay && !channelInReplay_()) totalLat += channelBandwidthWait(req.srcId, req.cycle);
                }
                // Standalone MC: extra core -> MC node hop on top of routing.
                uint32_t mcHopR = 0;   // (1.12.266)
                if (zinfo->hierarchy.mcStandalone) {
                    mcHopR = mcHopLatency(targetUnit, req.cycle, req.srcId, (req.type == PUTX) || (req.type == GETX && getxIsStore_));
                    totalLat += mcHopR;
                }
                /* (1.12.266): memory.write_buffer_entries -- a write inside the element's group (memory.local_path garnet /
                 * garnet_bus) is posted at the element's controller, as on the analytical path; its request and its
                 * ack still travel the network and the bank is booked at the request's arrival */
                const uint32_t blocking = totalLat;
                if (deferBank && isWrite && zinfo->hierarchy.writeBufferEntries && isLocal(targetUnit))
                    totalLat = postWrite(req, req.cycle, req.cycle + totalLat) + localLinkLat_ + mcHopR;
                recordOwnBank_(req, blocking, totalLat, mcHopR, tag);   // its own bank on a named fabric
                noteRowAccess(targetUnit, req.lineAddr);   // 1.11.52 (D003)
            roiInc(profRemoteAccesses_);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
                roiInc(profRemoteLatency_, totalLat);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
                sysPathNote(req.lineAddr, srcNode == dstNode);
                traceNote(totalLat);   // (1.14.21)
                return req.cycle + totalLat;
            }

            // -- Simple model: hierarchy traversal + serialization + contention --
            // E16 site 3: the analytical NoC's remote path. This is the branch
            // the finding was about -- it traverses (computeHierTraversal walks
            // the LCA path and charges hops), so it marks; its LOCAL sibling
            // above does not, and used to.
            if (!inTail()) { zinfo->pgres.noc.touch(zinfo->numPhases);   // (1.12.181): not the tail
                zinfo->pgres.nocGaps.event(req.cycle); }   // E17 measurement
            /* 1.11.92 (F1): COUNT the traversal the analytical model charges.
             * This path priced latency from the tier walk below and recorded
             * nothing, so the run exported zero NoC traffic and the power
             * model reported every level at 0 W dynamic -- a number presented
             * as measured, for a fabric that carried every one of these
             * accesses. The same walk, counted per tier, into the same
             * network statistics the detailed path fills. Post-ROI accesses
             * are not counted, as on the detailed path. */
            /* 1.11.97: the walk is over the BUILT
             * tree -- source = this element's endpoint (mcId_, as on the
             * detailed path), destination = the endpoint the target unit routes
             * to (endpointForUnit, the same map Garnet's packets follow). The
             * routers it visits per tier are what the power model prices and
             * its tier+bridge cost is the latency charged. The arithmetic walk
             * of hierarchy_util.h placed element i at unit i, which is not where
             * the tree builder put it, so on HBM3 at BANK it sent every remote
             * access through a chip-level LCA and none through the rank router
             * Garnet measured one crossing per packet on. It stays only as the
             * fallback for a run with no tree (HOST_MC placement, no PEs). */
            uint32_t perLevel[8];   // 1.11.94: one more rung (HOST_MC)
            uint32_t links = 0; uint64_t walkCost = 0;
            uint32_t tsvDies = 0;   // 1.12.18
            uint32_t gridEdges = 0;   // (1.12.143): in-die node links this walk crossed
            uint32_t perLevelLink[8] = {0,0,0,0,0,0,0,0};   // (1.12.234): nodes built as links: link traversals, not router accesses
            const bool fromTree = treeWalk((int)mcId_, unitToEndpoint(targetUnit), perLevel, &links, &walkCost, &tsvDies, &gridEdges, perLevelLink);
            if (!fromTree)
                links = hierTraversalLevels(
                    myUnit, targetUnit, perLevel,
                    zinfo->hierarchy.placementLevel, zinfo->hierarchy.subarraysPerBank,
                    zinfo->hierarchy.banksPerBG, zinfo->hierarchy.bgPerChip,
                    zinfo->hierarchy.chipsPerRank, zinfo->hierarchy.ranksPerChannel);
            if (zinfo->garnetNetwork && !zinfo->terminationConditionMet) {
                GarnetNetwork* const fn = zinfo->garnetNetwork;   // elements at mats, analytical, OpenMP: counted on the flat fabric it is priced on (below)
                const bool onFlat = !fn->isCycleAccurate() && fn->isFlatTopology() && !zinfo->hierarchy.indieFabric && !mpiThreadDetPricing() &&
                                    zinfo->hierarchy.connectionMode == 0 && zinfo->hierarchy.placementLevel == 0;
                if (onFlat) {
                    fn->countFlatAccess(myUnit % fn->getNumNodes(), targetUnit % fn->getNumNodes(), (req.type == PUTX) || (req.type == GETX && getxIsStore_));
                    countWireData_(req, myUnit % fn->getNumNodes(), targetUnit % fn->getNumNodes(), true);
                } else if (myUnit != targetUnit) {
                    zinfo->garnetNetwork->recordTierWalk(perLevel, links, false, tsvDies,
                        fromTree && zinfo->hierarchy.stackChannelsPerDie > 0,   // 1.12.18
                        gridEdges, (int)zinfo->hierarchy.placementLevel,   // (1.12.143)
                        perLevelLink);   // (1.12.234)
                    /* the access's control message (a read's request, a write's ack) over
                     * the same tiers (control messages); the analytical ladder
                     * charges the round trip as before */
                    zinfo->garnetNetwork->recordTierWalk(perLevel, links, true, tsvDies,
                        fromTree && zinfo->hierarchy.stackChannelsPerDie > 0,
                        gridEdges, (int)zinfo->hierarchy.placementLevel,   // (1.12.143)
                        perLevelLink);   // (1.12.234)
                }
            }
            // hierLat = per-tier hop-based latency through the LCA path (no double-counting)
            uint32_t hierLat = fromTree ? (uint32_t)walkCost : (uint32_t)computeHierTraversal(
                myUnit, targetUnit,
                zinfo->hierarchy.levelLatency, zinfo->hierarchy.bridgeLatency,
                zinfo->hierarchy.placementLevel, zinfo->hierarchy.subarraysPerBank,
                zinfo->hierarchy.banksPerBG, zinfo->hierarchy.bgPerChip,
                zinfo->hierarchy.chipsPerRank, zinfo->hierarchy.ranksPerChannel);

            /* 1.11.57: THE 64 B LINE IS SERIALISED ONCE, BY THE
             * LADDER. This site used to add a wormhole term on top --
             * (nocFlitsPerPacket - 1) cycles each way, with flits_per_packet =
             * ceil(576/128) = 5 from a hardcoded 128-bit link width in
             * src/main.cpp -- so every remote access carried 2 * 4 = 8 PE
             * cycles of serialisation beyond whatever the tiers charged.
             *
             * That was not a double charge until 1.11.56. Before it, B041
             * flattened the whole seven-tier ladder to one scalar on any
             * analytical DRAM run, so this WAS the only serialisation term.
             * B041 stopped flattening (the flattening made an analytical run
             * compare a different hierarchy model against detailed, not a
             * different network model), and since then computeHierTraversal
             * sums per-tier latencies that each already contain
             * ceil(64*8 / tier_width) at the tier's SOURCED width --
             * InternalDRAMNetwork::getTransferLatencyNs over the D064 ladder,
             * converted once at the PE clock. The tiers know the DDR4 chip-DQ
             * tier is 8 bits wide and the rank tier 64; the literal 128 here
             * contradicted both, and it was invisible because each half looks
             * correct in its own file and the release that made them overlap
             * changed neither.
             *
             * Removing THIS one rather than the ladder's: the ladder's width
             * came from the DRAM oracle per tier, the 128 is a Garnet flit
             * size that the fork otherwise never reads (nocLinkWidthBits is
             * parsed into zinfo->hierarchy at init.cpp and consumed nowhere),
             * and it survives only through flits_per_packet.
             * nocFlitsPerPacket still sets the M/M/1 service time below, which
             * is a different quantity (packets per service, not latency), and
             * is left alone. */
            // One-way = hierarchy traversal (serialisation included per tier); RTT = 2x
            uint32_t networkLat = 2 * hierLat;
            /* On the built tree of a DRAM the access is the two messages the detailed network carries, a line one way and a short message
             * the other: each pays its length once, on the narrowest link of its way, and every link and router it crosses. The ladder
             * above pays a line's length at every level, both ways; it stays where no built tree is known, and for a mesh, ring or
             * crossbar inside the die: the detailed network refuses the first two there, and the crossbar came out further from it.
             * MPI runs keep the ladder too: short ones came out further from the detailed network, long ones move by about 1 %. */
            GarnetNetwork* const gt = (zinfo->hierarchy.indieFabric || mpiThreadDetPricing()) ? nullptr : zinfo->garnetNetwork;
            if (gt) {
                const uint32_t s = (uint32_t)mcId_, d = (uint32_t)unitToEndpoint(targetUnit);
                const bool wr = (req.type == PUTX) || (req.type == GETX && getxIsStore_);
                const uint32_t go = gt->tripMessage(s, d, !wr), back = gt->tripMessage(d, s, wr);
                if (go && back) { networkLat = s == d ? 0 : go + back; hierLat = networkLat / 2; }
                /* On a flat fabric (elements at the mats of an SRAM or non-volatile memory) the nodes are the memory's units, as in the
                 * detailed network: the two messages cross that fabric, not the tree of banks. */
                else if (!gt->isCycleAccurate() && gt->isFlatTopology() && zinfo->hierarchy.connectionMode == 0 && zinfo->hierarchy.placementLevel == 0) {
                    const uint32_t a = myUnit % gt->getNumNodes(), b = targetUnit % gt->getNumNodes();
                    networkLat = a == b ? 0 : gt->flatMessage(a, b, !wr) + gt->flatMessage(b, a, wr); hierLat = networkLat / 2;
                }
            }
            if (zinfo->hierarchy.busMask && l0InRoi()) {   // (1.14.24); (1.14.27) with noc.private_paths a line's time on the element's own path
                const uint64_t F = std::max(1u, zinfo->hierarchy.busFine), pl = zinfo->hierarchy.privPathLine;
                l0AnaN_++; l0AnaNet_ += pl ? (pl + F - 1) / F : networkLat; l0Loc_ += pl ? 0 : 2 * localLinkLat_;
            }
            uint32_t nocContentionLat = networkContentionLatency();
            if (zinfo->hierarchy.busMask) {   // (1.14.21): the DRAM's shared buses, one calendar each (their waiting, like the M/D/1 term, is overlapped by the MLP)
                const uint32_t md1 = nocContentionLat;
                const uint32_t bw = busWalk(req, targetUnit, (req.type == PUTX) || (req.type == GETX && getxIsStore_), hierLat, remoteLat, !zinfo->hierarchy.privPathLine);
                nocContentionLat += bw;
                if (pimid::debugChecks()) { dbgN_++; dbgMd1_ += md1; dbgBus_ += bw; dbgNet_ += networkLat; dbgRem_ += remoteLat; }
            }

            uint32_t totalLat;
            if (zinfo->hierarchy.nocMlpModel) {
                // -- Unified analytical model: hop-count + M/D/1 + MLP ----------
                //   t_eff = max( (L + W_q) / M ,  P*D/c )
                //   L   = unloaded per-access latency (network RTT + DRAM + links)
                //         = networkLat + remoteLat + 2*localLinkLat_   [hop-count]
                //   W_q = M/D/1 contention wait (= nocContentionLat)   [M/D/1]
                //   M   = PE outstanding-access window (MLP); M=1 == 'simple'.
                //   P*D/c = aggregate-bandwidth floor: P PEs share c channels of
                //         deterministic service time D = line/perChanBW; per-PE
                //         floor = P / (aggregate lines-per-cycle). Prevents the
                //         /M overlap from exceeding the physical channel rate.
                // M=1, low load -> L+W_q (today's simple). M large -> bandwidth.
                uint32_t L = networkLat + remoteLat + 2 * localLinkLat_;
                /* (1.14): the overlap is the element's structural window (1 for alu / in-order, the L1D
                 * fill buffers for ooo; noc.mlp when given), not 10 for every core on DRAM */
                uint32_t M = zinfo->hierarchy.nocMlpAnaDegree ? zinfo->hierarchy.nocMlpAnaDegree : zinfo->hierarchy.nocMlpDegree;
                if (M < 1) M = 1;
                double overlapped = (double)(L + nocContentionLat) / (double)M;
                double bwFloor = 0.0;
                if (zinfo->hierarchy.nocAggBandwidthMBs > 0) {
                    /* 1.11.97: the floor is the physical rate the P
                     * elements can draw: the channel aggregate, capped by P x the
                     * placement tier's rung bandwidth (width x clock) -- no
                     * placement gradient literal. */
                    double aggBps = (double)zinfo->hierarchy.nocAggBandwidthMBs * 1e6;
                    if (zinfo->hierarchy.tierBandwidthMBs > 0) {
                        double P_ = (double)((zinfo->numCores > 0) ? zinfo->numCores : 1);
                        double tierBps = (double)zinfo->hierarchy.tierBandwidthMBs * 1e6 * P_;
                        if (tierBps < aggBps) aggBps = tierBps;
                    }
                    // Convert at the DEVICE clock, not the global (host) clock:
                    // in system-scope co-sim sys.frequency = max = host, so using
                    // zinfo->freqMHz here would scale the device's bandwidth floor
                    // with the host clock (the host-clock leak). 0 => not system
                    // scope -> freqMHz already IS the device clock.
                    double bwFreqMHz = (zinfo->hierarchy.nocBandwidthFreqMHz > 0)
                        ? (double)zinfo->hierarchy.nocBandwidthFreqMHz
                        : (double)zinfo->freqMHz;
                    double freqHz = bwFreqMHz * 1e6;
                    double lsz    = (zinfo->lineSize > 0) ? (double)zinfo->lineSize : 64.0;
                    double aggLinesPerCyc =
                        (freqHz > 0.0) ? (aggBps / freqHz) / lsz : 0.0;
                    double P = (double)((zinfo->numCores > 0) ? zinfo->numCores : 1);
                    if (aggLinesPerCyc > 1e-12) bwFloor = P / aggLinesPerCyc;
                }
                double te = (overlapped > bwFloor) ? overlapped : bwFloor;
                totalLat = (te >= 1.0) ? (uint32_t)(te + 0.5) : 1;
                // Env-gated term dump (PIMID_MLP_DIAG=1): aggregated means so
                // per-tech cross-checks against detailed are one grep away.
                if (mlpDiagEnabled()) {
                    static std::atomic<uint64_t> dN(0), dL(0), dNet(0), dRem(0),
                                                 dWq(0), dHier(0);
                    dN.fetch_add(1, std::memory_order_relaxed);
                    dL.fetch_add(L, std::memory_order_relaxed);
                    dNet.fetch_add(networkLat, std::memory_order_relaxed);
                    dRem.fetch_add(remoteLat, std::memory_order_relaxed);
                    dWq.fetch_add(nocContentionLat, std::memory_order_relaxed);
                    dHier.fetch_add(hierLat, std::memory_order_relaxed);
                    uint64_t n = dN.load(std::memory_order_relaxed);
                    if ((n & 0xFFFF) == 0) {
                        fprintf(stderr, "[MLPDIAG] n=%lu avgL=%.1f avgNet=%.1f "
                                "avgHier=%.1f avgRem=%.1f avgWq=%.1f M=%u "
                                "bwFloor=%.2f te=%.1f\n",
                                (unsigned long)n, (double)dL/n, (double)dNet/n,
                                (double)dHier/n, (double)dRem/n, (double)dWq/n,
                                M, bwFloor, te);
                    }
                }
            } else if (zinfo->hierarchy.nocCurveModel && zinfo->hierarchy.nocCurveN > 0) {
                // Curve model (2b): estimate the offered per-node load and
                // interpolate the latency-vs-load curve probed at init. Unlike
                // calibrated (zero-load only), this captures CONTENTION from the
                // measured curve. O(1) lookup.
                uint32_t curveLat = curveNetworkLatency();   // one-way network lat
                // Fix 1: stop double-counting the memory path on non-grid.
                // On non-grid topologies (H-tree/DRAM) the synthetic probe
                // traffic already traverses the network to the memory-org node,
                // so the probed curveLat already embeds that path; adding the
                // destination memory remoteLat on top inflates DRAM (calibrated
                // wins there precisely because it drops remoteLat). Keep
                // remoteLat only for grid (MESH/TORUS), where detailed is HIGHER
                // than analytical and the memory term helps close the gap.
                if (zinfo->hierarchy.nocCurveIsGrid) {
                    totalLat = curveLat + remoteLat + 2 * localLinkLat_;
                } else {
                    totalLat = curveLat + 2 * localLinkLat_;
                }
            } else if (zinfo->hierarchy.nocCalQueue && zinfo->hierarchy.nocCurveBaseLat > 0) {
                // Fix 1 (calqueue): use the probe-measured zero-load base L0
                // (accurate base, wins H-tree) but ADD BACK simple's M/D/1
                // contention + memory terms (wins MESH). i.e. simple's full
                // formula with L0 replacing the hop-count networkLat.
                totalLat = zinfo->hierarchy.nocCurveBaseLat + nocContentionLat
                         + remoteLat + 2 * localLinkLat_;
            } else if (zinfo->hierarchy.nocCurveBaseLat > 0) {
                // Calibrated model: the injector-measured per-access traversal
                // latency L0 (from a cycle-accurate probe of this topology)
                // replaces the analytical network estimate. Profiling shows L0 ~=
                // the detailed per-access remote latency, so this tracks detailed
                // far better than the analytical hop count, at simple-mode speed.
                //
                // Fix B (topology-aware): on GRID topologies (MESH/TORUS) the
                // detailed ground truth is HIGHER than this stripped base because
                // of real network contention; the stripped form under-shoots
                // MESH by ~50%. So for grids ADD BACK the M/D/1 contention and
                // memory terms (i.e. simple's full formula, with L0 as the base
                // when it is a usable positive value, else the analytical hop
                // networkLat). Non-grid (H-tree) is LEFT UNTOUCHED: detailed is
                // low there and the stripped base already fits (~25%). Guarded by
                // PIMID_CAL_GRIDQ (default ON) for in-binary A/B validation.
                if (calGridQueueEnabled() && zinfo->hierarchy.nocCurveIsGrid) {
                    // Use the probed L0 as the base if it is a real positive
                    // value; otherwise fall back to the analytical hop networkLat
                    // (so grid degenerates to simple's formula, the ~22% floor).
                    uint32_t gridBase = (zinfo->hierarchy.nocCurveBaseLat > 0)
                        ? zinfo->hierarchy.nocCurveBaseLat : networkLat;
                    totalLat = gridBase + nocContentionLat + remoteLat
                             + 2 * localLinkLat_;
                } else {
                    totalLat = zinfo->hierarchy.nocCurveBaseLat + 2 * localLinkLat_;
                }
            } else {
                totalLat = networkLat + nocContentionLat + remoteLat + 2 * localLinkLat_;
            }
            if (zinfo->hierarchy.privPathLine) totalLat = privatePath(req, (req.type == PUTX) || (req.type == GETX && getxIsStore_), remoteLat);   // (1.14.27)
            // Standalone MC: extra core -> MC node hop on top of routing.
            if (zinfo->hierarchy.mcStandalone) {
                totalLat += mcHopLatency(targetUnit, req.cycle, req.srcId, (req.type == PUTX) || (req.type == GETX && getxIsStore_));
            }
            noteRowAccess(targetUnit, req.lineAddr);   // 1.11.52 (D003)
            if (const GarnetNetwork::BankUse* bk = zinfo->garnetNetwork && zinfo->garnetNetwork->bankLoop() ? bankOther_(targetUnit) : nullptr) {   // (1.14.45): the bank is served in the replay (runLoop_)
                GarnetNetwork* gn = zinfo->garnetNetwork; bankNote().on = false;
                if (!inTail() && totalLat >= remoteLat) {
                    const uint32_t path = totalLat - remoteLat, lq = path / 2, lr = path - lq, own = remoteLat;
                    const bool flat = gn->isFlatTopology() && zinfo->hierarchy.connectionMode == 0 && zinfo->hierarchy.placementLevel == 0 && !zinfo->hierarchy.indieFabric;   // its messages meet at the unit's node
                    const bool flatWr = (req.type == PUTX) || (req.type == GETX && getxIsStore_);
                    int32_t mem = gn->loopCharge(gn->latestWait((uint32_t)mcId_), targetUnit);   // charged as on the detailed network: half of the measured wait, the rest at the phase barrier
                    if (mem > 1) mem -= (int32_t)gn->loopTake(req.srcId, (uint32_t)mem - 1);
                    if (mem > 0) { remoteLat = (uint32_t)mem; totalLat = path + remoteLat; }
                    gn->recordRoundTrip(req.srcId, (uint32_t)mcId_, (uint32_t)unitToEndpoint(targetUnit), cutRoiRel(req.srcId, req.cycle), flat && !flatWr, 0, lq, remoteLat, own, lr, flat, flat && flatWr, 0, targetUnit, false, 0, bk, false, flat ? myUnit % gn->getNumNodes() : ~0u, tag);
                }
            }
            roiInc(profRemoteAccesses_);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
            roiInc(profRemoteLatency_, totalLat);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
            sysPathNote(req.lineAddr, false);
            traceNote(totalLat);   // (1.14.21)
            return req.cycle + totalLat;
        }
    }

    // Analytical-model term dump toggle (PIMID_MLP_DIAG=1). Diagnostic only.
    static bool mlpDiagEnabled() {
        static const bool en = []() {
            const char* e = getenv("PIMID_MLP_DIAG");
            return (e != nullptr) && (e[0] == '1');
        }();
        return en;
    }

    // detailed mode always drains the shared Garnet synchronously per phase
    // (see processBatch/runBatchDrain_); use noc.model=analytical when speed
    // matters more than cycle accounting.

    // Topology-aware calibrated toggle (Fix B). Default ON: on GRID topologies
    // the calibrated model ADDS the M/D/1 contention + memory terms back onto
    // the probed base L0 so it tracks MESH contention (old stripped form
    // under-shoots MESH ~50%). Set PIMID_CAL_GRIDQ=0 to restore the old
    // stripped calibrated behavior (for in-binary A/B validation).
    static bool calGridQueueEnabled() {
        static const bool en = []() {
            const char* e = getenv("PIMID_CAL_GRIDQ");
            return (e == nullptr) || (e[0] != '0');
        }();
        return en;
    }

    const char* getName() override { return name_.c_str(); }

    Counter* rdCounter() { return &profReads_; }    // 1.12.18: bound to the replay
    Counter* wrCounter() { return &profWrites_; }
    Counter* replayPricedCounter() { return &profReplayPriced_; }   // (1.12.153): bound to the replay (outside-ROI requests leave them)
    Counter* replayLatCounter() { return &profReplayLat_; }
    DqDataStats& dqData() { return dqStats_; }
    uint32_t replayMi() const { return mcId_; }
    uint32_t homeUnit() const { return representativeUnit(); }   // the element's own memory unit
    uint32_t localLatency() const { return localLatency_; }   // the PE's local access (a barrier flag's poll)
    void initStats(AggregateStat* parentStat) override {
        AggregateStat* s = new AggregateStat();
        s->init(name_.c_str(), "PE memory interface stats");
        /* 1.11.57: "the unit's open row" was the claim a single
         * register per placement unit could support; the model now holds one
         * per BANK inside the unit, which is what the part does. */
        profRowHits_.init("rowHits", "Accesses hitting the bank's open row (measured)");
        profPairSampled_.init("pairSampled", "Detailed-fabric accesses priced at their own source-destination pair's measured latency (1.11.97)");
        profPairFallback_.init("pairFallback", "Detailed-fabric accesses priced at the ladder cost of their tree distance (no pair sample yet)");
        s->append(&profPairSampled_); s->append(&profPairFallback_);   /* same aggregate as the row counters: the mem group must stay regular for the HDF5 backend */
        s->append(&profRowHits_);
        profRowMisses_.init("rowMisses", "Accesses opening a different row (measured)");
        s->append(&profRowMisses_);
        profRowFoldHits_.init("rowFoldHits", "Row hits on a row two address ranges share: their row numbers are a bank's row count apart and fold onto one row, as in the timing replay (counted in rowHits too)");
        s->append(&profRowFoldHits_);
        profFtPages_.init("ftPages", "4 KB pages first touched by this PE in the ROI, placed in its memory (1.12.18; pre-ROI initialisation claims are not counted)");
        s->append(&profFtPages_);
        if (pimid_xlate::g_ptMode != 0) {   // (1.14.21) a run that translates: the page walker's requests, apart from the data accesses
            xlc_ = new XlateStats();
            xlc_->rd.init("pageWalkRd", "Page-table reads of the PEs' walks that reached this interface (ROI; PE-side address translation)");
            s->append(&xlc_->rd);
            xlc_->wr.init("pageWalkWr", "Page-table writes (accessed and dirty bits) that reached this interface (ROI)");
            s->append(&xlc_->wr);
            xlc_->remote.init("pageWalkRemote", "Of those, the requests whose entry is outside the issuing element's own unit on the path access() takes (ROI)");
            s->append(&xlc_->remote);
            xlc_->replayed.init("pageWalkReplayed", "Of those, the requests recorded in the DRAM epoch replay and priced by it (ROI)");
            s->append(&xlc_->replayed);
        }
        profLocalAccesses_.init("localAcc", "Local accesses (within coverage)");
        s->append(&profLocalAccesses_);
        profRemoteAccesses_.init("remoteAcc", "Remote accesses (hierarchy traversal)");
        s->append(&profRemoteAccesses_);
        profLocalLatency_.init("localLat", "Total local access latency cycles");
        s->append(&profLocalLatency_);
        profRemoteLatency_.init("remoteLat", "Total remote access latency cycles");
        s->append(&profRemoteLatency_);
        profReplayPriced_.init("replayPriced", "Accesses priced at the DRAM epoch replay's measured service latency (the dramReplay priced count, per interface)");
        s->append(&profReplayPriced_);
        profReplayLat_.init("replayLat", "Replayed DRAM service latency charged to those accesses (core cycles; compare with dramReplay latencySum / ctrlRequests)");
        s->append(&profReplayLat_);
        profReads_.init("rd", "Read requests");
        s->append(&profReads_);
        profWrites_.init("wr", "Write requests");
        s->append(&profWrites_);
        profBankWaits_.init("bankWaits", "Accesses that found their bank busy (SRAM/NVM bank model, 1.12.111)");
        s->append(&profBankWaits_);
        profBankWaitCycles_.init("bankWaitCycles", "Cycles waited for a busy bank (SRAM/NVM bank model)");
        s->append(&profBankWaitCycles_);
        if (pimid::debugChecks() && bankSvcCycles_ > 0.0) {   // (1.12.264): the other elements' share of the bank wait
            shStats_ = true;
            profShWaits_.init("bankShareWaits", "Accesses that waited for the other elements' use of their bank"); s->append(&profShWaits_);
            profShWaitCycles_.init("bankShareWaitCycles", "Cycles of that wait"); s->append(&profShWaitCycles_);
            profShBounded_.init("bankShareBounded", "Accesses whose wait was the closed-population bound (N_o x M x S)"); s->append(&profShBounded_);
        }
        profBudgetWaits_.init("budgetWaits", "Writes held by the device write-power budget (memory.nvm_write_budget on)");
        s->append(&profBudgetWaits_);
        profBudgetWaitCycles_.init("budgetWaitCycles", "Cycles writes were held by the device write-power budget");
        s->append(&profBudgetWaitCycles_);
        if (zinfo->hierarchy.writeBufferEntries) {   // (1.12.266): posted writes (memory.write_buffer_entries)
            profWbPosted_.init("wbPosted", "Writes acknowledged from the element controller's write buffer");
            s->append(&profWbPosted_);
            profWbFull_.init("wbFull", "Posted writes that found the write buffer full");
            s->append(&profWbFull_);
            profWbFullCycles_.init("wbFullCycles", "Cycles posted writes waited for a free write-buffer entry");
            s->append(&profWbFullCycles_);
        }
        if (zinfo->hierarchy.writeBufferEntries && pimid::debugChecks()) {   // (1.12.266): read forwarding and read priority
            wbDbg_ = true;
            profWbFwd_.init("wbFwdReads", "Reads answered from the write buffer (a buffered write held the line)"); s->append(&profWbFwd_);
            profWbPrio_.init("wbPrioReads", "Reads served ahead of posted writes waiting for their bank"); s->append(&profWbPrio_);
            profWbPrioCycles_.init("wbPrioPushCycles", "Cycles those posted writes were pushed back"); s->append(&profWbPrioCycles_);
            profWbKept_.init("wbKept", "Posted writes that kept their place at the 80% mark"); s->append(&profWbKept_);
        }
        dqStats_.initStats(s);
        parentStat->append(s);
    }

protected:
    // Count this access into curEpoch (= numPhases/E), FREEZE every epoch strictly
    // below curEpoch via Compute(count), and return the PREVIOUS epoch's frozen
    // value. curEpoch keys on the GLOBAL phase clock, advanced ONLY at the phase
    // barrier, so an epoch below curEpoch is COMPLETE (every core finished all its
    // phases) => its integer count is order-free and its frozen value is
    // deterministic. Frozen epochs are erased from acc (they take no more accesses).
    template <typename Compute>
    static uint32_t epochFrozenScalar(EpochFrozenScalar& s, uint64_t curEpoch,
                                      Compute compute) {
        futex_lock(&s.lk);
        s.acc[curEpoch] += 1;
        while (!s.acc.empty() && s.acc.begin()->first < curEpoch) {
            auto it = s.acc.begin();
            if (!s.frozen.count(it->first))
                s.frozen[it->first] = compute(it->second);
            s.acc.erase(it);
        }
        uint32_t v = 0;
        if (curEpoch > 0) {
            auto it = s.frozen.find(curEpoch - 1);
            if (it != s.frozen.end()) v = it->second;
        }
        futex_unlock(&s.lk);
        return v;
    }

    /* (1.12.188): under message passing on the device (thread-MPI, the cut hold active) the epoch-frozen device-time
     * scalars -- the shared channel's bandwidth wait and an interface's M/D/1 wait, which price the accesses the DRAM
     * replay does not -- are keyed on the access's own ROI-relative epoch (cutRoiRel), as the NoC records and the
     * DRAM replay are, final once the consistent cut has passed the epoch (EndOfPhaseActions publishes the cut,
     * publishDeviceCut), and read kNocReadLagEpochs back; the cut hold keeps that epoch final. They were keyed on the
     * global phase count, i.e. on the phase in which the simulator ran the access: a rank held, or started a phase
     * later, in one run than in another counted its accesses into another epoch, and the wait followed the order in
     * which the ranks were simulated (placement_HBM3_mpi_stream_triad_pe16_CHANNEL: 133 128 to 151 792 cycles
     * under three program paths with one-phase NoC epochs). Before the first publication the global key stays. */
    static inline std::atomic<uint64_t> s_devCut{0};
    static inline std::atomic<bool> s_devCutOn{false};
public:
    static void publishDeviceCut(uint64_t cut) {
        if (cut != ~0ull) s_devCut.store(cut, std::memory_order_release);
        s_devCutOn.store(true, std::memory_order_release);
    }
protected:
    static bool devCutAxis() { return s_devCutOn.load(std::memory_order_acquire) && !singleProcCut(); }
    template <typename Compute>
    static uint32_t cutFrozenScalar(EpochFrozenScalar& s, uint64_t k, uint64_t epochLen, Compute compute) {
        const uint64_t done = epochLen ? s_devCut.load(std::memory_order_acquire) / epochLen : 0;   // epochs below are final
        futex_lock(&s.lk);
        s.acc[k] += 1;
        while (!s.acc.empty() && s.acc.begin()->first < done) {
            auto it = s.acc.begin();
            if (!s.frozen.count(it->first)) s.frozen[it->first] = compute(it->second);
            s.acc.erase(it);
        }
        uint32_t v = 0;
        if (k >= kNocReadLagEpochs) {
            const uint64_t r = k - kNocReadLagEpochs;
            auto it = s.frozen.find(r);
            if (it != s.frozen.end()) v = it->second;
            else if (r < done) v = compute(0);   // final, no access
            else {   // not final (a liveness release of the cut hold): the latest final epoch before it
                auto lo = s.frozen.upper_bound(r);
                v = (lo == s.frozen.begin()) ? 0 : std::prev(lo)->second;
            }
        }
        futex_unlock(&s.lk);
        return v;
    }

    /* (1.12.242): the SRAM/NVM bank is the DEVICE's, not the interface's. Each interface's bank table
     * (bankFree_) is exact for its own requests, but an element reaching a bank another element
     * also uses never saw that use: cross-slot traffic (bfs, histogram) never waited for a bank
     * busy with another element's access, a PCM or ReRAM write included. The other elements' use
     * is priced here the way the device-time waits above are, order-free:
     *  - every access adds its bank occupancy (array access time, a write's extra time included)
     *    to a device-wide per-bank count of its epoch (thousandths of a cycle, integer);
     *  - an epoch is final once the consistent cut (or, without the cut, the phase barrier) has
     *    passed it; an access reads the epoch kNocReadLagEpochs back on the cut axis, the previous
     *    epoch otherwise (the md1 wait's keys), and the latest final epoch before it when that
     *    one is not final yet;
     *  - from that epoch the OTHER elements' use of the bank is the device total minus this
     *    interface's own (bankOwn_), as occupancy O over n accesses; the wait is the M/D/1 wait
     *    of a server busy O / epochLen of the time with service O / n: rho S / (2 (1 - rho));
     *  - (1.12.264) the bank has a closed population: at most N_o other elements (those that used it in that
     *    epoch), each with at most M accesses in flight (the PE's window, hierarchy.nocMlpDegree), can be
     *    ahead of this access, so the wait is at most N_o x M x S. The wait is the smaller of the two, with
     *    no cap on rho (rho >= 1 takes the bound).
     * Without cut pricing, or before the ROI baseline, the term is 0 (the bank table alone, as
     * before). One device per simulator process, as the channel wait's shared state. */
    struct BankShare {
        lock_t lk = {0};
        std::map<uint64_t, std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>>> acc;
        std::map<uint64_t, std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>>> frozen;
        std::map<uint64_t, std::unordered_map<uint32_t, uint64_t>> srcAcc, srcFrozen;   // (1.12.264): which elements used the bank
        std::map<uint64_t, std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>>> accR, frozenR;   // (1.12.266): the reads among them (posted writes)
    };
    static BankShare& bankShare() { static BankShare s; return s; }
    /* Called under bankLock_. Returns the wait (cycles) for the other elements' use of bank u. cls (1.12.266): -1 one class
     * (first come, first served); with posted writes (memory.write_buffer_entries) 0 for a read, 1 for a write: the
     * bank serves reads first, so the wait is the non-preemptive two-class priority queue's, a read's
     * R / (1 - rho_r) and a write's R / ((1 - rho_r)(1 - rho)), R = sum over the classes of rho_i S_i / 2. */
    /* (1.14.38): the closed-loop network replay serves the banks of this SRAM/NVM device itself, in the order of arrival over all elements: an access is charged
     * by this interface's own table, and what the others' use of the bank adds is settled at the phase barrier. Not with the write-power budget,
     * whose slots only this table knows. */
    bool bankInLoop() const {
        return bankSvcCycles_ > 0.0 && writeSlotCycles_ <= 0.0 && singleProcCut() && zinfo->hierarchy.mpiNocBaselined && !zinfo->terminationConditionMet &&
               zinfo->garnetNetwork && (zinfo->garnetNetwork->isCycleAccurate() ? zinfo->garnetNetwork->closedLoop() && !zinfo->garnetNetwork->stageMode()
                                                                                : zinfo->garnetNetwork->bankLoop());   // (1.14.45): the analytical network too
    }
    const GarnetNetwork::BankUse* bankOther_(uint32_t unit) const {   // a bank of another element's slot: its controller's table
        if (bankSvcCycles_ <= 0.0 || !bankNote().on) return nullptr;
        bankNote().use.ctl = (uint32_t)unitToEndpoint(unit); return &bankNote().use;   // posted only inside the element's own slot
    }
    /* the element's own access to a bank of its slot, on whatever path: no message of its own, `blocking` cycles to a blocking end, charged `lat` */
    void recordOwnBank_(const MemReq& req, uint32_t blocking, uint32_t lat, uint32_t mcHop, uint64_t tag) {
        if (bankSvcCycles_ <= 0.0 || !bankNote().on) return;
        BankNote& n = bankNote(); n.on = false;
        if (inTail() || n.at < (double)req.cycle) return;
        GarnetNetwork* gn = zinfo->garnetNetwork;
        n.use.ctl = mcId_; n.use.toBank = (uint32_t)(n.at - (double)req.cycle); n.use.ack = 1 + localLinkLat_ + mcHop;
        n.use.after = blocking > n.use.toBank + n.mem ? blocking - n.use.toBank - n.mem : 0;
        const uint32_t node = gn->bankLoop() ? (uint32_t)mcId_ : ((gn->isFlatTopology() && zinfo->hierarchy.connectionMode == 0) ? representativeUnit() : (uint32_t)mcId_) % gn->getNumNodes();
        gn->recordBankLocal(req.srcId, node, cutRoiRel(req.srcId, req.cycle), lat, n.use, tag);
    }
public:
    static uint8_t& dmaLine() { static thread_local uint8_t d = 0; return d; }   // (1.14.38): the access this thread makes is of a scratchpad DMA block: 1 its first line, 2 a later one
protected:
    struct BankNote { bool on = false; double at = 0.0; uint32_t mem = 0; GarnetNetwork::BankUse use; };   // the bank access this thread priced last
    static BankNote& bankNote() { static thread_local BankNote n; return n; }
    double sharedBankWait(uint32_t u, double occ, const MemReq& req, int cls = -1) {
        if (!cutPricing() || !zinfo->hierarchy.mpiNocBaselined) return 0.0;
        const uint32_t E = zinfo->garnetNetwork
            ? zinfo->garnetNetwork->detEpochPhases() : GarnetNetwork::kDefaultDetEpochPhases;
        const uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;
        const uint64_t epochLen = (uint64_t)pl * (E > 0 ? E : 1);
        uint64_t k, done, lag;
        if (devCutAxis()) {
            k = cutRoiRel(req.srcId, req.cycle) / epochLen;
            done = s_devCut.load(std::memory_order_acquire) / epochLen;
            lag = kNocReadLagEpochs;
        } else {
            const uint64_t bp = zinfo->hierarchy.mpiNocRoiBasePhase;
            const uint64_t rel = (zinfo->numPhases >= bp) ? zinfo->numPhases - bp : 0;
            k = rel / (E > 0 ? E : 1);
            done = k;   // every epoch below the current one is complete (phase barrier)
            lag = 1;
        }
        const uint64_t om = (uint64_t)(occ * 1000.0 + 0.5);
        uint64_t to = 0, tn = 0;
        bool have = false;
        uint64_t r = 0;
        BankShare& sh = bankShare();
        futex_lock(&sh.lk);
        { auto& a = sh.acc[k][u]; a.first += om; a.second += 1; }
        if (cls == 0) { auto& a = sh.accR[k][u]; a.first += om; a.second += 1; }   // (1.12.266)
        sh.srcAcc[k][u] |= (1ull << (req.srcId % 64));
        while (!sh.acc.empty() && sh.acc.begin()->first < done) {
            auto it = sh.acc.begin();
            if (!sh.frozen.count(it->first)) sh.frozen[it->first] = std::move(it->second);
            auto im = sh.srcAcc.find(it->first);
            if (im != sh.srcAcc.end()) {
                if (!sh.srcFrozen.count(it->first)) sh.srcFrozen[it->first] = std::move(im->second);
                sh.srcAcc.erase(im);
            }
            sh.acc.erase(it);
        }
        while (!sh.accR.empty() && sh.accR.begin()->first < done) {   // (1.12.266)
            auto it = sh.accR.begin();
            if (!sh.frozenR.count(it->first)) sh.frozenR[it->first] = std::move(it->second);
            sh.accR.erase(it);
        }
        if (k >= lag) {
            const uint64_t want = k - lag;
            if (want < done) {   // final: its count, or no use at all
                r = want; have = true;
                auto it = sh.frozen.find(want);
                if (it != sh.frozen.end()) {
                    auto f = it->second.find(u);
                    if (f != it->second.end()) { to = f->second.first; tn = f->second.second; }
                }
            } else {   // not final yet (a liveness release of the cut hold): the latest final epoch before it
                auto it = sh.frozen.upper_bound(want);
                if (it != sh.frozen.begin()) {
                    --it; r = it->first; have = true;
                    auto f = it->second.find(u);
                    if (f != it->second.end()) { to = f->second.first; tn = f->second.second; }
                }
            }
        }
        uint64_t tro = 0, trn = 0;   // (1.12.266): the device's reads of bank u in that epoch
        if (have && cls >= 0) {
            auto it = sh.frozenR.find(r);
            if (it != sh.frozenR.end()) { auto f = it->second.find(u); if (f != it->second.end()) { tro = f->second.first; trn = f->second.second; } }
        }
        while (sh.frozenR.size() > 64) sh.frozenR.erase(sh.frozenR.begin());
        uint64_t src = 0;
        if (have) {
            auto im = sh.srcFrozen.find(r);
            if (im != sh.srcFrozen.end()) { auto f = im->second.find(u); if (f != im->second.end()) src = f->second; }
        }
        while (sh.frozen.size() > 64) sh.frozen.erase(sh.frozen.begin());
        while (sh.srcFrozen.size() > 64) sh.srcFrozen.erase(sh.srcFrozen.begin());
        futex_unlock(&sh.lk);
        uint64_t oo = 0, on = 0;
        { auto& b = bankOwn_[k][u]; b.first += om; b.second += 1; }
        if (have) {
            auto e = bankOwn_.find(r);
            if (e != bankOwn_.end()) {
                auto f = e->second.find(u);
                if (f != e->second.end()) { oo = f->second.first; on = f->second.second; }
            }
        }
        while (bankOwn_.size() > 72) bankOwn_.erase(bankOwn_.begin());
        uint64_t oro = 0, orn = 0;   // (1.12.266): this interface's own reads of bank u in that epoch
        if (cls == 0) { auto& b = bankOwnR_[k][u]; b.first += om; b.second += 1; }
        if (have && cls >= 0) {
            auto e = bankOwnR_.find(r);
            if (e != bankOwnR_.end()) { auto f = e->second.find(u); if (f != e->second.end()) { oro = f->second.first; orn = f->second.second; } }
        }
        while (bankOwnR_.size() > 72) bankOwnR_.erase(bankOwnR_.begin());
        if (!have || tn <= on || to <= oo) return 0.0;
        const double O = (double)(to - oo) / 1000.0;
        const double n = (double)(tn - on);
        const double rho = O / (double)epochLen;
        const double S = O / n;
        uint32_t M = zinfo->hierarchy.nocMlpDegree;
        if (M < 1) M = 1;
        const double No = (double)__builtin_popcountll(src & ~(1ull << (req.srcId % 64)));
        const double bound = No * (double)M * S;
        double md1 = (rho < 1.0) ? rho * S / (2.0 * (1.0 - rho)) : bound;
        if (cls >= 0) {   // (1.12.266): reads first (posted writes)
            const double Or = (tro > oro) ? (double)(tro - oro) / 1000.0 : 0.0;
            const double nr = (trn > orn) ? (double)(trn - orn) : 0.0;
            const double Ow = (O > Or) ? O - Or : 0.0, nw = (n > nr) ? n - nr : 0.0;
            const double rr = Or / (double)epochLen;
            const double R = ((nr > 0.0 ? Or * Or / nr : 0.0) + (nw > 0.0 ? Ow * Ow / nw : 0.0)) / (2.0 * (double)epochLen);
            if (cls == 0) md1 = (rr < 1.0) ? R / (1.0 - rr) : bound;
            else md1 = (rho < 1.0 && rr < 1.0) ? R / ((1.0 - rr) * (1.0 - rho)) : bound;
        }
        const double w = (md1 < bound) ? md1 : bound;
        if (shStats_ && w > 0.0) {
            roiInc(profShWaits_); roiInc(profShWaitCycles_, (uint64_t)(w + 0.5));
            if (bound <= md1) roiInc(profShBounded_);
        }
        return w;
    }

    // Shared M/D/c channel-BW queueing wait (cycles) for an aggregate offered rate
    // (lines/cycle across the whole device). Extracted verbatim from the original
    // channelBandwidthWait phase-update so the rolling-EWMA (OMP) path and the
    // epoch-frozen (thread-MPI) path use one identical formula.
    static uint32_t channelWaitFromRate(double aggArrivalRate) {
        uint64_t aggMBs = zinfo->hierarchy.nocAggBandwidthMBs;
        /* 1.11.97: the service rate the shared-channel
         * queue sees is the physical rate the P elements can draw -- the channel
         * aggregate, capped by P x the placement tier's rung bandwidth (width x
         * clock from the ladder), the same rule as the bandwidth floor. This
         * site still multiplied the aggregate by a placement gradient (x4 at
         * subarray, x2 at bank / bank-group, x1 above), the literal
         * retired from init.cpp and the floor; it survived here because the
         * formula was extracted verbatim before the rule. */
        if (zinfo->hierarchy.tierBandwidthMBs > 0) {
            uint64_t P = (zinfo->numCores > 0) ? zinfo->numCores : 1;
            uint64_t tierAgg = (uint64_t)zinfo->hierarchy.tierBandwidthMBs * P;
            if (tierAgg < aggMBs) aggMBs = tierAgg;
        }
        {
            const char* e = getenv("PIMID_NOC_AGGBW_MBS");
            if (e && e[0]) { long long v = atoll(e); if (v > 0) aggMBs = (uint64_t)v; }
        }
        double aggBytesPerSec = (double)aggMBs * 1e6;
        double bwFreqMHz = (zinfo->hierarchy.nocBandwidthFreqMHz > 0)
            ? (double)zinfo->hierarchy.nocBandwidthFreqMHz
            : (double)zinfo->freqMHz;
        double freqHz = bwFreqMHz * 1e6;
        double lineSize = (double)zinfo->lineSize;
        if (lineSize < 1.0) lineSize = 64.0;
        double aggLinesPerCycle = (freqHz > 0.0)
            ? (aggBytesPerSec / freqHz) / lineSize : 0.0;
        uint32_t c = zinfo->hierarchy.dramChannels;
        if (c < 1) c = 1;
        double perChanSvcRate = aggLinesPerCycle / (double)c;
        double wait = 0.0;
        if (perChanSvcRate > 1e-9) {
            double svcTime = 1.0 / perChanSvcRate;
            /* 1.10.6: the DQ bus pays to reverse direction, and a pure
             * bandwidth limit does not know that. Expected turnaround per
             * access for a mixed stream = 2 * P(read) * P(write) * t_turn
             * (a direction change happens when consecutive accesses differ).
             * All-read or all-write streams pay nothing, exactly as the bus
             * would. t_turn is the technology's own tWTR from its Ramulator2
             * preset, converted here at the SAME clock as svcTime. */
            /* Turnaround is SERVICE, not queueing: the access itself holds
             * the bus for the reversal whether or not anyone is waiting
             * behind it. The first version of this charge lived only inside
             * the queueing term, where rho ~ 0.02 on every measured
             * configuration multiplied it to zero -- the gate caught the
             * penalty never engaging. So the expected turnaround is charged
             * per access directly, AND lengthens the service time the queue
             * sees, so waiting traffic queues behind the reversal too. */
            double turnExp = 0.0;
            if (zinfo->hierarchy.dqTurnNsX100 > 0) {
                uint64_t rd = DqMix::reads.load(std::memory_order_relaxed);
                uint64_t wr = DqMix::writes.load(std::memory_order_relaxed);
                uint64_t tot = rd + wr;
                if (tot > 0) {
                    uint32_t prQ = (uint32_t)((rd * 64) / tot);   // P(read) in 64ths
                    double pr = (double)prQ / 64.0;
                    double turnCyc = ((double)zinfo->hierarchy.dqTurnNsX100 / 100.0)
                                     * bwFreqMHz / 1000.0;
                    turnExp = 2.0 * pr * (1.0 - pr) * turnCyc;
                    svcTime += turnExp;
                }
            }
            double rho = (aggArrivalRate / (double)c) * svcTime;
            if (rho > 0.98) rho = 0.98;
            if (rho > 0.01)
                wait = (rho * svcTime) / (2.0 * (1.0 - rho));
            wait += turnExp;   // the access's own reversal, paid regardless of load
        }
        return (uint32_t)(wait + 0.5);
    }

    /* 1.11.98: the device time of an access. With the epoch
     * replay armed every access is recorded for the controller and priced at
     * the previous epoch's replayed service latency of THIS interface (device
     * time including the controller's queueing, row behaviour, refresh and
     * turnaround); the analytical service below serves only the bootstrap
     * (no replayed epoch yet). byReplay tells the caller to skip the
     * analytical channel wait, which the controller already contains. */
    /* arriveAt (1.12.257): the cycle the request reaches the bank, when a local bus carries it there; the bank waits from
     * then (default: the request's own cycle). */
    static int32_t& loopMem_() { static thread_local int32_t v = 0; return v; }   // (1.14.27): see access(): the next access's memory time from the closed loop
    uint32_t localAccessLatency(MemReq& req, bool* byReplay = nullptr, uint64_t arriveAt = ~0ull) {
        uint32_t result;
        if (byReplay) *byReplay = false;
        /* 1.11.97: the rd/wr stats follow the same rule as the
         * access classification -- a cached element's GETX is a read
         * (ownership fetch; the array write is its later PUTX), the cacheless
         * element's GETX is its store (getxIsStore_). PUTS never reaches this
         * point. 1.11.100: counted HERE, before the epoch replay
         * hook below returns -- 1.11.98/1.11.99 counted at the end of this
         * function, which a replay-priced access never reached, so every
         * device cell priced by the replay under-reported its DRAM reads and
         * writes (and the energy model's rd/wr with them: 1,259 reads for
         * 8,297 L2 misses on the gemv probe). */
        if ((req.type == PUTX) || (req.type == GETX && getxIsStore_)) {
            profWrites_.atomicInc();   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
            { const AccessLine& al = readAccessLine(req.lineAddr);   // the one read of this access (measured wire activity)
              if (!inTail()) { if (al.ok) dqStats_.countBytes(al.b, al.n, true); else dqStats_.unread[1].atomicInc(); } }   // the line's data on the DQ pins (measured termination duty); (1.12.181): not the tail
        } else {
            profReads_.atomicInc();   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
            { const AccessLine& al = readAccessLine(req.lineAddr);   // the one read of this access (measured wire activity)
              if (!inTail()) { if (al.ok) dqStats_.countBytes(al.b, al.n, false); else dqStats_.unread[0].atomicInc(); } }   // (1.12.181): not the tail
        }
        /* 1.12.17: under exec-method message passing (thread-MPI) the replay runs
         * in cut mode -- stamped on this core's ROI-relative cycle (the axis the
         * thread-MPI NoC pricing uses), keyed by that stamp's epoch, replayed
         * only at the phase barrier once the consistent cut has passed the
         * epoch, and read kNocReadLagEpochs back, as the NoC reads. Before the
         * ROI baseline nothing is recorded (as for the NoC) and the access keeps
         * the analytical service below. Shared memory is unchanged. */
        const bool replayCut = zinfo->dramReplay && zinfo->dramReplay->cutMode();
        bool bootRec = false;   // (1.12.189): recorded at the replay and priced by the analytical service below
        if (zinfo->dramReplay && replayCut != cutPricing())   // 1.12.18: thread-MPI or single-process cut
            panic("DRAM epoch replay: cut mode %d disagrees with the pricing mode %d",
                  (int)replayCut, (int)cutPricing());
        if (zinfo->dramReplay && zinfo->hierarchy.dramEpochReplay &&
            (!replayCut || zinfo->hierarchy.mpiNocBaselined)) {
            const uint32_t E = DramEpochReplay::epochPhases();   // (1.12.145): the replay's own epoch
            uint64_t curEpoch, stamp;
            if (replayCut) {
                const uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;
                stamp = cutRoiRel(req.srcId, req.cycle);   // 1.12.18: perCoreRoiRel under thread-MPI
                if (singleProcCut() && req.srcId < zinfo->numCores && zinfo->cores[req.srcId] && !zinfo->cores[req.srcId]->wakeStampable())
                    clkNoteRec(req.srcId, stamp);   // 1.12.19
                curEpoch = stamp / ((uint64_t)pl * E);
            } else {
                uint64_t bp = zinfo->hierarchy.mpiNocRoiBasePhase;
                uint64_t rel = (zinfo->numPhases >= bp) ? zinfo->numPhases - bp : 0;
                curEpoch = rel / E;
                stamp = phaseStampDev(req.cycle);   // (1.12.283): the device's grid
            }
            const bool isWrite = (req.type == PUTX) || (req.type == GETX && getxIsStore_);
            /* 1.11.98: the TARGET bank -- the unit the address
             * belongs to, and the bank slot and row the interface's own row
             * model gives it (the same stripe arithmetic as noteRowAccess). */
            const uint32_t unit = addrToUnit(req.lineAddr);
            uint32_t slot = 0; uint64_t row;
            if (rowStrideBytes_ > 0) {
                uint64_t whole;
                rowOf(rowByteAddr(req.lineAddr), slot, row, whole);   // (1.12.268): the one row rule
            } else {
                row = rowByteAddr(req.lineAddr) / 1024;   // no row model armed: 1 KB rows, stated
            }
            /* (1.12.153): priced first, so the record carries its charge (the record joins epoch curEpoch, which no read
             * of this access looks at) */
            uint32_t v = replayCut ? zinfo->dramReplay->serviceLatencyCut(mcId_, curEpoch, DramEpochReplay::kDramReadLagEpochs, isWrite)
                                   : zinfo->dramReplay->serviceLatency(mcId_, curEpoch, isWrite);   // (1.12.189): a store at the writes' price
            const bool byLoop = loopMem_() != 0;   // (1.14.27): simulation.det_closed_loop
            if (byLoop) { if (loopMem_() > 0) v = (uint32_t)loopMem_(); DramEpochReplay::setNet(true, singleProcCut()); }
            /* (1.12.189): the record carries its core and whether the access holds it (a writeback does not); a refund of
             * the core's over-charges lowers the charge */
            zinfo->dramReplay->record(curEpoch, stamp, unit, slot, row, req.lineAddr, isWrite, mcId_, v, inTail(), req.srcId, req.type != PUTX);   // (1.12.181): tail
            if (byLoop) DramEpochReplay::endNet();   // (1.14.27): the number of the record stays for the caller
            zinfo->dramReplay->notePriced(v > 0);
            if (__builtin_expect((req.flags & MemReq::PAGEWALK) != 0, 0) && xlc_ && !inTail()) xlc_->replayed.atomicInc();   // (1.14.21) a page-walk request the replay took
            if (zinfo->dramReplay->tracing() && zinfo->dramReplay->lastRecorded()) { trCore_ = req.srcId; trSeq_ = zinfo->dramReplay->lastSeq(); trSet_ = true; }   // (1.14.21)
            bootRec = (v == 0) && zinfo->dramReplay->lastRecorded();
            if (v > 0) {
                v = zinfo->dramReplay->chargeLast(v, false);
                profReplayPriced_.atomicInc();   // (1.12.148): the charged side of the charged vs measured latency check
                profReplayLat_.atomicInc(v);
                if (byReplay) *byReplay = true;
                return v;
            }
        }
        if (cutPricing() && maxRequestsPerCycle_ > 0.0 &&   // 1.12.18: single-process cut too
            zinfo->hierarchy.mpiNocBaselined) {
            // 1.9.0 thread-MPI: DETERMINISTIC epoch-frozen M/D/1 device time (E2).
            // Count this MI's accesses per ROI-relative epoch; price from the
            // PREVIOUS (barrier-final) epoch's frozen wait -- independent of
            // intra-epoch cross-thread arrival order. The epoch key advances ONLY at
            // the phase barrier, so epoch k-1's count is complete before any epoch-k
            // access reads it. Pre-ROI (not baselined) falls to the base path below.
            uint32_t E = zinfo->garnetNetwork
                ? zinfo->garnetNetwork->detEpochPhases() : GarnetNetwork::kDefaultDetEpochPhases;
            uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;
            uint64_t epochLen = (uint64_t)pl * (E > 0 ? E : 1);
            uint64_t bp = zinfo->hierarchy.mpiNocRoiBasePhase;
            uint64_t rel = (zinfo->numPhases >= bp) ? zinfo->numPhases - bp : 0;
            uint64_t curEpoch = rel / (E > 0 ? E : 1);
            double mrpc = maxRequestsPerCycle_;
            uint32_t nch = numChannels_;
            auto md1 = [epochLen, mrpc, nch](uint64_t cnt) -> uint32_t {
                    double load = ((double)cnt / (double)epochLen) / mrpc;
                    if (nch > 1) load /= (double)nch;
                    if (load > 0.95) load = 0.95;
                    double svcTime = 1.0 / mrpc;
                    double waitTime = (load > 0.01)
                        ? (load * svcTime) / (2.0 * (1.0 - load))
                        : 0.0;
                    return (uint32_t)(waitTime + 0.5);
                };
            uint32_t wait = devCutAxis()   // (1.12.188): the cut axis (see cutFrozenScalar)
                ? cutFrozenScalar(md1CutEpoch_, cutRoiRel(req.srcId, req.cycle) / epochLen, epochLen, md1)
                : epochFrozenScalar(md1Epoch_, curEpoch, md1);
            /* (1.14.38): an SRAM or NVM bank's own requests wait in the bank table below, exactly; the estimate from an earlier step's load stood for the
             * same waits and, in a step that a burst just fills, for up to 9.5 service times */
            if (bankSvcCycles_ > 0.0) wait = 0;
            result = localLatency_ + wait;
        } else {
            // OMP / non-MPI (or no BW model): original rolling-EWMA path, kept
            // byte-identical so the live-feedback single-process behavior is
            // unchanged.
            // M/D/1 update on phase boundary (when bandwidth is configured)
            if (maxRequestsPerCycle_ > 0.0 && zinfo->numPhases > lastPhase_) {
                futex_lock(&updateLock_);
                if (zinfo->numPhases > lastPhase_) {
                    double alpha = 0.5;
                    smoothedPhaseAccesses_ = (1.0 - alpha) * smoothedPhaseAccesses_
                                             + alpha * (double)curPhaseAccesses_;
                    curPhaseAccesses_ = 0;

                    double load = smoothedPhaseAccesses_ /
                                  (pimidPlDevMean() * maxRequestsPerCycle_)   /* (1.12.277): the device's phase; (1.14.0): its mean */;

                    // TEMP (pre-arXiv) M/D/c stop-gap: numChannels_ independent DRAM
                    // channels serve requests in parallel, so the offered load is
                    // spread across c servers -- effective per-server utilization is
                    // load / c. High-channel technologies (HBM) therefore stay
                    // unsaturated where a single-channel part (DDR) would queue.
                    // Approximated by reducing the utilization that drives the
                    // standard M/D/1 wait formula (a true M/D/c is future work).
                    if (numChannels_ > 1) load /= (double)numChannels_;
                    if (load > 0.95) load = 0.95;

                    // M/D/1: E[T] = S + (rho * S) / (2 * (1 - rho))
                    double svcTime = 1.0 / maxRequestsPerCycle_;
                    double waitTime = (load > 0.01)
                        ? (load * svcTime) / (2.0 * (1.0 - load))
                        : 0.0;
                    if (bankSvcCycles_ > 0.0) waitTime = 0.0;   // as above
                    curLatency_ = localLatency_ + (uint32_t)(waitTime + 0.5);
                    lastPhase_ = zinfo->numPhases;
                }
                futex_unlock(&updateLock_);
            }

            curPhaseAccesses_++;
            result = curLatency_;
        }
        /* (1.12.111): the bank. An SRAM/NVM bank serves one access at a time: it is busy for
         * one array access time (a write: plus the write time beyond it), and a request
         * to a busy bank waits until it is free. The interface's queue above runs at the
         * banks' aggregate rate, so it cannot see several requests at ONE bank; the bank
         * wait replaces the queue wait when it is the larger. Exact for one requester per
         * interface (its own back-to-back requests and DMA bursts to one bank); the other
         * elements' use of the same bank adds sharedBankWait() (1.12.242). */
        if (bankSvcCycles_ > 0.0) bankNote().on = false;
        const bool inLoop = bankInLoop();
        if (bankSvcCycles_ > 0.0) {
            const bool wr = (req.type == PUTX) || (req.type == GETX && getxIsStore_);
            const double occ = bankSvcCycles_ + (wr ? (double)localWriteExtra_ : zinfo->hierarchy.localReadHold);   // (1.14.43): a FeRAM read holds its bank for the write-back
            const uint32_t u = addrToUnit(req.lineAddr);
            const double arrive = (arriveAt != ~0ull) ? (double)arriveAt : (double)req.cycle;   // (1.12.257)
            futex_lock(&bankLock_);
            double& fr = bankFree_[u];
            /* (1.12.266): memory.write_buffer_entries -- a posted write is booked after everything at its bank and waits; a
             * read (or a write the controller does not post) is booked after the bank's committed work only, ahead of
             * the waiting writes, which start after it */
            const bool wbOn = zinfo->hierarchy.writeBufferEntries > 0;
            WbBank* wbb = nullptr;
            if (wbOn) { wbb = &wbBank_[u]; wbCommit(*wbb, arrive); }
            const bool post = wbOn && wr && wbPostThis_;
            wbPostThis_ = false;
            const double from = (wbOn && !post) ? wbb->fixedEnd : fr;
            double start = (from > arrive) ? from : arrive;
            if (!inLoop) start += sharedBankWait(u, occ, req, wbOn ? (wr ? 1 : 0) : -1);   // (1.12.242): the other elements' use of the bank
            else {
                BankNote& n = bankNote(); n.on = true; n.at = arrive; n.use = GarnetNetwork::BankUse();
                n.use.occ = occ; n.use.unit = u; n.use.entries = zinfo->hierarchy.writeBufferEntries; n.use.post = post; n.use.dma = dmaLine();
                n.use.lat = localLatency_ + (wr ? localWriteExtra_ : 0); n.use.least = result + (wr ? localWriteExtra_ : 0);
            }
            if (wr && writeSlotCycles_ > 0.0) {   // (1.12.114): the write-power budget's slot
                const double held = (writeSlotFree_ > start) ? writeSlotFree_ - start : 0.0;
                if (held > 0.0) { start += held; roiInc(profBudgetWaits_); roiInc(profBudgetWaitCycles_, (uint64_t)(held + 0.5)); }
                writeSlotFree_ = start + writeSlotCycles_;
            }
            if (!wbOn) fr = start + occ;
            else if (post) {   // (1.12.266): the posted write waits for its bank
                fr = start + occ;
                const uint64_t id = wbNext_++;
                const uint64_t d0 = (uint64_t)(start + occ + 0.5);   // until postWrite gives its completion
                wb_.emplace(id, WbEntry{req.lineAddr, u, start, start + occ, d0, false});
                wbByDone_.insert(std::make_pair(d0, id));
                wbLines_[req.lineAddr]++;
                wbb->q.push_back(id);
                wbLast_ = id;
            } else {   // (1.12.266): ahead of the waiting writes; each starts no earlier than the work before it ends
                const bool ahead = !wbb->q.empty() && start < fr;   // it would have started behind them
                double prev = start + occ, pushed = 0.0;
                wbb->fixedEnd = prev;
                for (uint64_t id : wbb->q) {
                    auto it = wb_.find(id);
                    if (it == wb_.end()) continue;
                    WbEntry& e = it->second;
                    if (e.start < prev) {
                        const double d = prev - e.start;
                        e.start += d; e.end += d; pushed += d;
                        wbSetDone(id, e, e.done + (uint64_t)(d + 0.5));
                    }
                    prev = e.end;
                }
                fr = prev;
                if (ahead && wbDbg_) { roiInc(profWbPrio_); if (pushed > 0.0) roiInc(profWbPrioCycles_, (uint64_t)(pushed + 0.5)); }
            }
            futex_unlock(&bankLock_);
            const uint32_t bw = (uint32_t)(start - arrive + 0.5);
            if (bw > 0) { roiInc(profBankWaits_); roiInc(profBankWaitCycles_, bw); }
            if (localLatency_ + bw > result) result = localLatency_ + bw;
        }
        /* (1.12.90): an SRAM/NVM array write takes the array's write time, not its
         * read time (PCM: the SET pulse). A replay-priced access returned above. */
        if (localWriteExtra_ && ((req.type == PUTX) || (req.type == GETX && getxIsStore_)))
            result += localWriteExtra_;
        if (inLoop) bankNote().mem = result;

        if (bootRec) result = zinfo->dramReplay->chargeLast(result, true);   // (1.12.189): the bootstrap charge, reconciled
        return result;
    }

    // Standalone-MC extra hop: the MC fronting memory org `targetUnit` is a
    // distinct NoC endpoint (one per memory org), so reaching it costs one NoC
    // RTT (core -> MC node -> and back) charged on top of the access. In
    // cycle-accurate mode this routes real packets through Garnet so the MC
    // traffic shows up in network contention; otherwise it is analytical.
    /* The data of an access's messages on the wires of the network (measured wire activity): from the line this access has read. */
    void countWireData_(const MemReq& req, uint32_t srcNode, uint32_t dstNode, bool ctrlMsgs) {
        if (zinfo->nocWire && srcNode != dstNode && !zinfo->terminationConditionMet && !inTail()) {   // (1.12.181): not the tail
            const AccessLine& al = accessLine();
            const bool wr = (req.type == PUTX) || (req.type == GETX && getxIsStore_);
            /* the line's offset in its window (PIMID's own packet header): a declared device window
             * holding the address (system scope), else the device's own address map,
             * whose contiguous unit blocks repeat every units x pagesPerUnit pages */
            uint64_t off = req.lineAddr % ((uint64_t)std::max(1u, totalUnits_)
                                           * std::max(1u, zinfo->hierarchy.pagesPerUnit) * 64ull);
            const uint64_t ba = (uint64_t)req.lineAddr << lineBits;
            for (uint32_t ni = 0; ni < zinfo->nodeMap.numNodes && ni < 16; ni++)
                if (zinfo->nodeMap.nodes[ni].role == 1 && zinfo->nodeMap.nodes[ni].addrEnd > zinfo->nodeMap.nodes[ni].addrStart &&
                    ba >= zinfo->nodeMap.nodes[ni].addrStart && ba < zinfo->nodeMap.nodes[ni].addrEnd) {
                    off = (ba - zinfo->nodeMap.nodes[ni].addrStart) >> lineBits;
                    break;
                }
            const uint32_t slot = req.srcId % std::max(1u, zinfo->hierarchy.pesPerMC);   // the PE's slot at this port
            zinfo->nocWire->countAccess(wireStream_, dstNode, srcNode, wr, off, slot,
                                        (al.ok && al.lineAddr == req.lineAddr) ? al.b : nullptr, al.n,
                                        ctrlMsgs);   // + its control message (control messages)
        }
    }
    uint32_t mcHopLatency(uint32_t targetUnit, uint64_t cycle, uint32_t srcId = 0, bool isWr = false) {
        (void)srcId;
        GarnetNetwork* gn = zinfo->garnetNetwork;
        if (gn && gn->isCycleAccurate()) {
            uint32_t srcNode = representativeUnit() % gn->getNumNodes();
            // MC node for memory org `targetUnit` is modeled as node `targetUnit`.
            uint32_t mcNode = targetUnit % gn->getNumNodes();
            // Post-ROI: charge, but never record (POST-ROI GUARD in access()).
            /* (control messages): the hop is the access's two messages, a
             * read's control request + data response, a write's data request + control
             * ack; the response is stamped one mean one-way latency after the request. */
            uint64_t hopStamp = 0;
            if (!zinfo->terminationConditionMet) {
                // Global-phase-clock stamp; thread-MPI folds at the barrier, OMP
                // drains inline (single process).
                // 1.12.18: folded at the phase barrier, no inline drain;
                // single-process runs after the ROI baseline on the ROI-relative clock.
                hopStamp = (singleProcCut() && zinfo->hierarchy.mpiNocBaselined)
                         ? cutRoiRel(srcId, cycle) : phaseStamp(cycle);
                gn->recordBatchAccess(srcNode, mcNode, hopStamp, !isWr, 0, true);
            }
            uint32_t garnetLat;
            if (mpiThreadDetPricing()) {
                garnetLat = forceAnalyticalPricing()
                    ? 0
                    : epochFrozenNocLat(gn, nullptr, cycle, srcId);
            } else if (singleProcCut() && zinfo->hierarchy.mpiNocBaselined) {   // 1.12.18
                const uint32_t E = gn->detEpochPhases();
                const uint64_t eL = (uint64_t)(pimidEpochPl() > 0 ? pimidEpochPl() : 10000) * (E > 0 ? E : 1);
                const uint64_t k = cutRoiRel(srcId, cycle) / eL;
                garnetLat = gn->frozenAvgLatency((k >= kNocReadLagEpochs) ? (int64_t)(k - kNocReadLagEpochs) : -1);
            } else {
                garnetLat = gn->getBatchAvgLatency();
            }
            const uint32_t oneWay = (garnetLat > 0) ? garnetLat : zinfo->hierarchy.nocAvgOneWayLatency;
            if (!zinfo->terminationConditionMet)
                gn->recordBatchAccess(mcNode, srcNode, hopStamp + oneWay, isWr);
            /* the mean over both classes' messages: 2 x it = control leg + data leg */
            return (garnetLat > 0)
                ? 2 * garnetLat
                : 2 * zinfo->hierarchy.nocAvgOneWayLatency;
        }
        // Simple model: one analytical NoC RTT to the MC node.
        return 2 * zinfo->hierarchy.nocAvgOneWayLatency;
    }

    /* 1.11.52 (D003): a last-open-row register. A row hit is an access to a row
     * already open in that unit; anything else is a miss that pays
     * activate+precharge. Armed only when the row size is known
     * (zinfo->hierarchy.dramRowBytes > 0), so nothing is claimed for a
     * configuration where the row geometry was never established.
     *
     * 1.11.57: THE ROW NUMBER IS COMPUTED ON THE RANK'S ADDRESS
     * SPACE, NOT ON ONE DEVICE'S PAGE. `lineAddr << 6` is a SYSTEM byte
     * address, but dramRowBytes is the PER-DEVICE page (1 KB for DDR3/4/5),
     * and on a DDR-class 64-bit rank a single 64 B access engages every chip
     * in the rank at once -- which the energy layer this measurement feeds
     * already knows and prices (pimid_energy.h devicesPerAccess(): "a 64 B
     * access on a DDR-class 64-bit rank engages EVERY chip in the rank
     * simultaneously"). One ACT therefore opens chipsPerRank chip-rows that
     * together span chipsPerRank KB of system address space, while the old
     * `addr / 1024` declared a NEW row every 1 KB. The two PIMID additions
     * contradicted each other about the same access, and the disagreement was
     * invisible because each looks self-consistent in its own file: the miss
     * fraction is printed as MEASURED, so nobody re-derived it. For a pure
     * 64 B sequential stream at x8 it reported 0.0625 where the part delivers
     * 0.0078 -- 8x -- and on DDR4 (e_actpre ~1.42 nJ against e_rd ~0.39 nJ)
     * that is roughly +19% on per-access read energy.
     *
     * 1.11.57: ONE OPEN ROW PER BANK, NOT PER PLACEMENT UNIT.
     * `unit` is addrToUnit()'s index at the CONFIGURED PLACEMENT LEVEL. At
     * BANK placement a unit is a bank and a single register is right; at CHIP,
     * RANK or CHANNEL placement a unit contains 4-16 banks, each holding its
     * own open row in the part being priced, and one register reported a miss
     * every time the stream alternated banks -- biasing the fraction toward
     * 1.0 at exactly the coarse placements the corpus uses. The bank index is
     * taken from the standard JEDEC field order (column low, bank/bank-group
     * next, row high), i.e. bank = stripe_index % banks_in_unit and
     * row = stripe_index / banks_in_unit.
     *
     * 1.11.57: NO RESIZE ON THE ACCESS PATH. lastRow_ was grown
     * with resize() from access(), which several PE threads enter concurrently
     * whenever pesPerMC > 1 (init.cpp maps miIdx = aluCoreIdx / pesPerMC), and
     * `unit` ranges over ALL units because remote call sites pass their target
     * -- so the vector reallocated while other threads dereferenced
     * lastRow_[unit]: a read of freed storage, not merely a lost count. The
     * table is now sized once, at construction, from the unit count the
     * interface is built with, and the per-slot update uses relaxed atomics.
     * A concurrent update can still cost one classification (two PEs racing on
     * the same bank slot), which is a counter question, not a memory-safety
     * one, and the two Counters on this path are already incremented without a
     * lock. 1.12.18: they are atomic now (atomicInc), as every
     * PE-MI counter: shared interfaces lost counts under parallel bound phases. */
    /* (1.12.268): THE ONE ROW RULE. The bank slot and row of a byte address, for the row count (noteRowAccess), the
     * timing replay's records and the host's accesses to the device array (hostTarget, which hands the replay the
     * unfolded number `whole`: the replay folds a host row after splitting it over a rank's lock-step chips). The stripe is the
     * system bytes one ACT makes resident; a unit coarser than a bank spreads consecutive stripes over its
     * banks; the row number folds onto the bank's rows, as the replay's address composition does
     * (DramEpochReplay::composeAddr takes it modulo the organisation's rows per bank). Two places used to
     * decide the row: the replay folded the number and this count did not, so two addresses in one bank a
     * bank's worth of rows apart (64 MB on the default DDR5 part, 65 536 rows of 1 KB) were one row to the
     * timing and two to the count: one access was timed as a row hit and counted as an activation. `whole`
     * is the unfolded number, kept to recognise a hit that only the fold gives. */
    inline void rowOf(uint64_t byteAddr, uint32_t& slot, uint64_t& row, uint64_t& whole) const {
        const uint64_t stripe = byteAddr / rowStrideBytes_;
        slot = (uint32_t)(stripe % rowSlotsPerUnit_);
        whole = stripe / rowSlotsPerUnit_;
        row = rowsPerBank_ ? whole % rowsPerBank_ : whole;
    }

    inline void noteRowAccess(uint32_t unit, Address lineAddr) {
        if (rowStrideBytes_ == 0 || lastRow_.empty()) return;
        uint32_t bank; uint64_t row, whole;
        rowOf(rowByteAddr(lineAddr), bank, row, whole);
        const size_t slot = (size_t)unit * rowSlotsPerUnit_ + bank;
        if (slot >= lastRow_.size()) return;   // out-of-range unit: claim nothing
        /* the register holds the whole number of the open row (~0ull = none yet); a hit compares the folded rows */
        const uint64_t last = __atomic_load_n(&lastRow_[slot], __ATOMIC_RELAXED);
        if (last != ~0ull && (rowsPerBank_ ? last % rowsPerBank_ : last) == row) {
            roiInc(profRowHits_);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
            if (last != whole) {   // (1.12.268): a hit only the fold gives
                roiInc(profRowFoldHits_);
                __atomic_store_n(&lastRow_[slot], whole, __ATOMIC_RELAXED);
                if (!rowFoldSaid_.exchange(true, std::memory_order_relaxed))
                    info("[%s] row model: rows %lu and %lu of one bank fold onto its row %lu of %lu: the layout "
                         "laps the processing elements' memory (the footprint is larger than it), so ranges a bank's "
                         "row count apart share a row; the timing replay folds them the same way (rowFoldHits counts "
                         "these hits)", name_.c_str(), (unsigned long)last, (unsigned long)whole, (unsigned long)row,
                         (unsigned long)rowsPerBank_);
            }
        } else {
            roiInc(profRowMisses_);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
            __atomic_store_n(&lastRow_[slot], whole, __ATOMIC_RELAXED);
        }
    }

    /* 1.11.57: the row model's geometry, resolved once
     * at construction so nothing on the access path has to allocate.
     *
     * rowStrideBytes_ -- system bytes made resident by one ACT: the
     * per-device page times the number of devices one access engages.
     * 1.11.91: SENT BY THE EMITTER as
     * sys.hierarchy.dramRowStrideBytes (src/main.cpp, from
     * RamulatorWrapper::getDevicesPerAccess() -- the rule the array energy
     * uses), which is the "durable form" the 1.11.57 note here called for.
     * DDR3/DDR4 x8: 8 x page; DDR5 x8 (32-bit sub-channel): 4 x page;
     * LPDDR5/GDDR6: one channel's page; HBM2/HBM3: one pseudo-channel's
     * page. The old reconstruction keyed on "the DDR classes are the ones
     * with a 1 KB page", which stopped being true in 1.11.66.
     *
     * rowSlotsPerUnit_ -- how many independent open rows a placement unit
     * holds, i.e. the banks below the placement level. Level codes follow the
     * emitter: 0 subarray, 1 bank, 2 bank group, 3 chip, 4 rank, 5 channel,
     * 6 logic die.
     * At and below BANK a unit is one row buffer. Above it, the banks
     * multiply; the chip level does NOT multiply on a striped rank, because
     * the chips of a rank operate in lock step and their same-numbered banks
     * are one logical bank as far as the address stream is concerned.
     *
     * 1.11.60: THE ENUMERATION ABOVE USED TO STOP AT 5,
     * and so did the switch. The emitter has SEVEN levels -- src/main.cpp maps
     * "LOGIC_DIE" to pe_hierarchy_level = 6 -- so LOGIC_DIE fell into the
     * `default` arm and was handed the CHANNEL tier's register count, i.e. the
     * channel dimension was dropped. That is the same defect D008 removed from
     * CHIP/RANK/CHANNEL one release ago, surviving at the one tier D008 did
     * not enumerate. A logic-die unit fronts every channel of the stack, so it
     * is the channel tier times dramChannels; hierarchy.dramChannels was
     * parsed all along (init.cpp) and this function simply never read it.
     * Invisible because `default` is a legal-looking arm: nothing warns, the
     * count it produces is a plausible number, and the only symptom is that
     * ROW_MISS_FRAC -- reported as MEASURED -- is driven toward 1.0 at exactly
     * this placement, which reads as "the logic die has poor locality" rather
     * than as a missing switch case. On HBM3 the table held bpg*bgc*rpc = 32
     * registers for a die with 16 channels x 32 banks = 512, so 16 physically
     * independent banks shared one register and every alternation between them
     * was recorded as a row miss.
     *
     * Note that hierarchy_util.h's decodeUnitPosition() calls level 6 SYSTEM
     * while the emitter calls it LOGIC_DIE; they are the same code and the
     * same tier (the top of the in-stack tree), and only the name differs. */
    void initRowModel_() {
        const uint32_t rowBytes = zinfo ? zinfo->hierarchy.dramRowBytes : 0;
        if (rowBytes == 0) { rowStrideBytes_ = 0; return; }
        /* 1.11.91: the stride is the EMITTER'S, explicitly. The
         * `(rowBytes == 1024) ? chipsPerRank : 1` reconstruction that stood
         * here keyed on a page size that stopped identifying the DDR classes
         * when 1.11.66 made the page preset-derived (HBM2/HBM3 = 1 KB per
         * pseudo-channel, DDR3 x8 = 2 KB): it multiplied HBM's page by the
         * channels per stack and left DDR3's at one device. A config that
         * carries a page but no stride (written before 1.11.91) gets NO row
         * measurement rather than a reconstructed one, and says so; the
         * energy consumer then states its own fallback. */
        const uint32_t stride = zinfo->hierarchy.dramRowStrideBytes;
        if (stride == 0) {
            info("[%s] row-buffer model: sys.hierarchy.dramRowBytes = %u but no "
                 "dramRowStrideBytes (config written before 1.11.91); the "
                 "row-miss fraction is NOT measured.",
                 name_.c_str(), rowBytes);
            rowStrideBytes_ = 0;
            return;
        }
        rowStrideBytes_ = (uint64_t)stride;
        rowsPerBank_ = zinfo->hierarchy.dramRowsPerBank;   // (1.12.268): 0 (not sent) keeps the whole row number

        const uint32_t bpg = (zinfo->hierarchy.banksPerBG > 0)
                             ? zinfo->hierarchy.banksPerBG : 1u;
        const uint32_t bgc = (zinfo->hierarchy.bgPerChip > 0)
                             ? zinfo->hierarchy.bgPerChip : 1u;
        const uint32_t rpc = (zinfo->hierarchy.ranksPerChannel > 0)
                             ? zinfo->hierarchy.ranksPerChannel : 1u;
        /* 1.11.60: the channel count, for level 6. */
        const uint32_t chn = (zinfo->hierarchy.dramChannels > 0)
                             ? zinfo->hierarchy.dramChannels : 1u;
        uint32_t slots = 1;
        switch (zinfo->hierarchy.placementLevel) {
            case 0: case 1: slots = 1; break;              // subarray, bank
            case 2: slots = bpg; break;                    // bank group
            case 3: slots = bpg * bgc; break;              // chip
            case 4: slots = bpg * bgc; break;              // rank (chips lock-step)
            case 5: slots = bpg * bgc * rpc; break;        // channel
            /* 1.11.97: at LOGIC_DIE a unit is one
             * channel-sized region when the tree carries one unit per channel
             * (totalUnits_ == channels): its open-row registers are one
             * channel's banks, not every channel's. A single all-channel unit
             * keeps the whole stack's banks (D005). */
            case 6: slots = (totalUnits_ >= chn && chn > 1) ? bpg * bgc * rpc : bpg * bgc * rpc * chn; break;
            default: slots = bpg * bgc * rpc; break;       // unknown: channel tier
        }
        if (slots == 0) slots = 1;
        /* Bound the table: the product is the number of row buffers the whole
         * placement level holds, which is a physical count, but a hand-written
         * config could make it absurd. 1 Mi slots is 8 MB and far past any
         * real part; beyond that, fall back to one register per unit and say
         * so rather than allocating without limit. */
        uint64_t total = (uint64_t)totalUnits_ * slots;
        if (total > (1ull << 20)) {
            info("[%s] row-buffer model: %llu open-row registers exceeds the "
                 "1Mi bound; falling back to one per unit (the measured "
                 "row-miss fraction will be biased high at this placement).",
                 name_.c_str(), (unsigned long long)total);
            slots = 1;
            total = totalUnits_;
        }
        rowSlotsPerUnit_ = slots;
        lastRow_.assign((size_t)total, ~0ull);
    }

  public:
    /* (1.14): the address map's report (PIMID_MAP_COUNT=1), from the plugin's end of the run (it ends with
     * _exit, so no exit handler runs) */
    static void addressMapReport() { if (mapCountOn() && mapOcc().bits) mapReport(); }
  public:
    /* 1.12.18: the bank a HOST access to the shared array
     * lands on, for the DRAM epoch replay -- the device's own placement of the
     * line, read WITHOUT claiming anything: a stack page is read at its recorded
     * place, or at its owner's first unit (its PE's own unit, where its frames
     * start) while it has none; a page a PE has first-touched lives in that
     * PE's unit, any other page at the address map (addrToUnit's rules, minus
     * the claims, which belong to the PEs). Bank slot and row from the same
     * stripe arithmetic as localAccessLatency. Any interface answers the same
     * (totalUnits_ and the row model are the device's). */
    /* (1.12.165): system.page_placement: standalone. Claim the page of byteAddr for this interface, as the first
     * access of this interface's element would; a registered stack keeps its own rule. */
    void claimForPlacement(uint64_t byteAddr) const {
        if (zinfo->mpiPlaceSlice && byteAddr >= zinfo->mpiPlaceLo && byteAddr < zinfo->mpiPlaceHi) return;   // (1.13.2): placed by its rank
        if (zinfo->stackRanges && byteAddr >= zinfo->stackMin && byteAddr < zinfo->stackMax) {
            for (uint32_t i = 0; i < zinfo->stackRanges; i++)
                if (byteAddr >= zinfo->stackLo[i] && byteAddr < zinfo->stackHi[i]) return;
        }
        const uint32_t ppu = (zinfo->hierarchy.pagesPerUnit > 0) ? zinfo->hierarchy.pagesPerUnit : 1;
        uint32_t u;
        (void)firstTouchUnit(byteAddr >> 12, ppu, &u);
    }

    void hostTarget(Address lineAddr, uint32_t& unit, uint32_t& slot, uint64_t& row, uint64_t& colLine) const {
        if (zinfo->guestMem.on) { guestTarget(lineAddr, unit, slot, row, colLine); return; }   // system mode: the guest's NUMA layout
        colLine = lineAddr;   // (1.12.282): the column's line address (moved below when a host page is interleaved)
        uint64_t rowAddr = (uint64_t)lineAddr << 6;   // (1.12.282): the byte address the row rule reads
        const uint32_t ppu = (zinfo->hierarchy.pagesPerUnit > 0) ? zinfo->hierarchy.pagesPerUnit : 1;
        const uint32_t page = (uint32_t)(lineAddr >> 6);
        unit = (totalUnits_ > 0) ? blockUnitOf(page, ppu, totalUnits_) : 0;
        const uint64_t byteAddr = (uint64_t)lineAddr << 6;
        bool placed = mpiPlaceUnit(byteAddr, &unit);   // (1.13.2): a message-passing endpoint
        if (!placed && zinfo->stackRanges && byteAddr >= zinfo->stackMin && byteAddr < zinfo->stackMax) {
            for (uint32_t i = 0; i < zinfo->stackRanges; i++) {
                const uint64_t lo = zinfo->stackLo[i];
                if (byteAddr < lo || byteAddr >= zinfo->stackHi[i]) continue;
                if (zinfo->stackOwner[i] > 0 && zinfo->stackCovN[i] > 0) {
                    unit = stackUnitOf(i, byteAddr, ppu);   // its owner's first unit, where its frames start
                    if (zinfo->hierarchy.slotRowBytes == 0 && pageRowsMode() == 1) {
                        uint32_t rec;
                        if (ftRecordedUnit(byteAddr >> 12, &rec)) unit = rec;   // its recorded place
                    }
                    placed = true;
                }
                break;
            }
        }
        if (!placed) {
            FirstTouchTable& t = ftTable();
            const uint64_t pg = byteAddr >> 12;
            const uint64_t mask = FirstTouchTable::kSlots - 1;
            uint64_t h = (pg * 0x9E3779B97F4A7C15ull) >> (64 - FirstTouchTable::kBits);
            for (uint64_t n = 0; n < FirstTouchTable::kSlots; n++, h = (h + 1) & mask) {
                const uint64_t k = t.key[h].load(std::memory_order_acquire);
                if (k == 0) break;                       // never touched by a PE
                if (k != pg + 1) continue;
                const uint32_t u = t.unit[h].load(std::memory_order_acquire);
                if (u != 0) { unit = u - 1; placed = true; }   // 0 = being placed right now: the address map
                if (u != 0 && t.seq) {   // (1.12.256): the SRAM/NVM row layout
                    const uint32_t sq = t.seq[h].load(std::memory_order_acquire), cv = t.cov[h].load(std::memory_order_acquire);
                    if (sq > 0 && cv != 0) unit = (cv >> 12) + rowUnitOf((uint64_t)(sq - 1) * 4096ull + (byteAddr & 4095ull), cv & 4095u);
                }
                break;
            }
        }
        /* (1.12.146, the multi-core host latency gap) a page no PE has placed is
         * the host's own: it is spread over all units page by page, as a host memory controller interleaves
         * its pages over channels and banks. It used to take the PIM block map (pages_per_unit contiguous
         * pages per unit), which put a host baseline's whole working set on one channel and a few banks
         * (ctrlMaxChannelPermille 1000 on every DDR5 and HBM3 host baseline): a 16-core pointer chase on
         * DDR5 measured 12 705 host cycles per request in the replayed controller, 160 with the pages spread. */
        if (!placed && totalUnits_ > 0) hostSpread(byteAddr, unit, rowAddr, colLine);
        slot = 0;
        if (rowStrideBytes_ > 0) {
            uint64_t whole;
            rowOf(placed ? seRowAddr(byteAddr) : rowAddr, slot, row, whole);   // (1.12.268): the one row rule; (1.12.282): an interleaved page's place in its unit; (1.14): a placed page's frame
            /* The host's row leaves here unfolded. Where the replay splits a host row over a rank's lock-step chips
             * (DramEpochReplay::hostAccess, chipSplit_), one host row spans chips_ per-chip stripes: the replay divides
             * the number by the chips first, and composeAddr then folds the host row onto the bank's rows, the one
             * fold of a host access. Folded here, before that division, a host reached only 1 / chips of each bank's
             * rows, and host addresses aliased at 1 / chips of the fold's period (the interleaved host pages of a
             * 16 GiB DDR5 x8 device, 4 chips per rank: 4 GiB apart instead of 16 GiB). Without a split, composeAddr's
             * fold gives the row rowOf gives (one rows-per-bank count). */
            row = whole;
        } else {
            row = (placed ? seRowAddr(byteAddr) : rowAddr) / 1024;   // no row model armed: 1 KB rows, as localAccessLatency states
        }
    }
    /* The host's own page of byte address byteAddr on the device's units (hostTarget, a page no element placed; system
     * mode: node 0 of the guest's memory): its unit, and with the interleave its place in that unit (rowAddr, colLine;
     * left as they are page by page). */
    void hostSpread(uint64_t byteAddr, uint32_t& unit, uint64_t& rowAddr, uint64_t& colLine) const {
        const auto& hh = zinfo->hierarchy;
        const uint64_t g = hh.hostInterleaveBytes;
        if (g >= 64 && g < 4096 && hh.placementLevel <= 2) {
            /* (1.12.282): memory.controller.host_interleave_bytes -- a host controller spreads consecutive lines over the
             * bank groups (consecutive column commands then pay tCCD_S, not tCCD_L, and a write drain is not one bank
             * group's), then the banks, then the ranks and channels. Chunk c of g bytes goes to bank group c mod BG,
             * bank (c / BG) mod B, then rank and channel; on a DDR rank chip 0 (a host access drives every chip of
             * a lock-step rank, so the chips name no banks of their own), on HBM every chip (a channel) right after
             * the bank groups; at SUBARRAY placement subarray 0 of that bank. The
             * unit keeps the chunks it receives in order (chunk k of the unit at byte k x g), so a row of a bank
             * holds consecutive chunks of that bank and the row-buffer locality of a stream is kept. */
            const uint64_t nsa = std::max<uint32_t>(1, hh.subarraysPerBank), nb = std::max<uint32_t>(1, hh.banksPerBG),
                           nbg = std::max<uint32_t>(1, hh.bgPerChip), nchip = std::max<uint32_t>(1, hh.chipsPerRank),
                           nrk = std::max<uint32_t>(1, hh.ranksPerChannel);
            const uint64_t lv = hh.placementLevel;   // 0 subarray, 1 bank, 2 bank group
            const uint64_t perChip = (lv == 0) ? nsa * nb * nbg : (lv == 1) ? nb * nbg : nbg;
            const uint64_t perCh = perChip * nchip * nrk;
            const uint64_t nch = std::max<uint64_t>(1, (uint64_t)totalUnits_ / perCh);
            /* HBM folds its channels into the chips (the chip IS the channel, no lock step): the chips are spread over
             * too, right after the bank groups; the chips of a DDR rank work in lock step: chip 0 */
            const bool folded = hh.channelsFolded;   // (1.14.26)
            const uint64_t nc = folded ? nchip : 1;
            const uint64_t spread = ((lv == 2) ? nbg : nbg * nb) * nc * nrk * nch;   // the host-visible banks
            const uint64_t c = byteAddr / g;
            uint64_t x = c % spread;
            const uint64_t bg = x % nbg; x /= nbg;
            const uint64_t chip = x % nc; x /= nc;
            const uint64_t b = (lv == 2) ? 0 : x % nb; if (lv != 2) x /= nb;
            const uint64_t rk = x % nrk; x /= nrk;
            const uint64_t chn = x % nch;
            const uint64_t inChip = (lv == 0) ? (bg * nb + b) * nsa : (lv == 1) ? bg * nb + b : bg;
            unit = (uint32_t)((((chn * nrk + rk) * nchip + chip) * perChip + inChip) % (uint64_t)totalUnits_);
            rowAddr = (c / spread) * g + (byteAddr % g);
            colLine = rowAddr >> 6;
        } else if (hh.placementLevel <= 2) {
            /* (1.14.27): page by page (a page on one unit, at its own address there), the channels first: page p goes to
             * channel-like group p mod G -- the channels, times the chips on a part whose chips are channels (HBM) -- and
             * within a group to the units in their order (inside a chip, the chips of a lock-step rank, the ranks).
             * Before, consecutive pages filled channel 0's units before channel 1's (1 MB of a DDR4 host stream on one
             * channel), so threads that moved together waited on one channel while the other idled. G = 1: as before. */
            const uint64_t nsa = std::max<uint32_t>(1, hh.subarraysPerBank), nb = std::max<uint32_t>(1, hh.banksPerBG),
                           nbg = std::max<uint32_t>(1, hh.bgPerChip), nchip = std::max<uint32_t>(1, hh.chipsPerRank),
                           nrk = std::max<uint32_t>(1, hh.ranksPerChannel);
            const uint64_t lv = hh.placementLevel;
            const uint64_t perChip = (lv == 0) ? nsa * nb * nbg : (lv == 1) ? nb * nbg : nbg;
            const uint64_t perCh = perChip * nchip * nrk;
            const uint64_t nch = std::max<uint64_t>(1, (uint64_t)totalUnits_ / perCh);
            const bool folded = hh.channelsFolded;
            const uint64_t nc = folded ? nchip : 1;
            const uint64_t G = nch * nc, pg = byteAddr >> 12;
            if (G <= 1 || nch * perCh != (uint64_t)totalUnits_) {
                unit = (uint32_t)(pg % totalUnits_);
            } else {
                const uint64_t grp = pg % G, chn = grp / nc;
                uint64_t j = (pg / G) % (perCh / nc);
                const uint64_t inChip = j % perChip; j /= perChip;
                uint64_t chip = grp % nc, rk;
                if (folded) rk = j % nrk; else { chip = j % nchip; j /= nchip; rk = j % nrk; }
                unit = (uint32_t)((((chn * nrk + rk) * nchip + chip) * perChip + inChip) % (uint64_t)totalUnits_);
            }
        } else unit = (uint32_t)(byteAddr >> 12) % totalUnits_;
    }

    /* System mode (os: linux): hostTarget for a guest-physical line, by the NUMA node it lands in (zsim.h,
     * GlobSimInfo::guestMem). The guest kernel placed the page; nothing is claimed. Node 0, the host's own memory: the
     * host's pages, spread over the units by the host's interleave (hostSpread) at their offset in the node. Node 1, the
     * device's memory: the device's address map (guestNode1Place). A line outside both nodes takes node 0's rule at its
     * own address. The row is left unfolded, as hostTarget leaves it. */
    void guestTarget(Address lineAddr, uint32_t& unit, uint32_t& slot, uint64_t& row, uint64_t& colLine) const {
        const uint64_t a = (uint64_t)lineAddr << 6;
        uint64_t off = a, rowAddr;
        unit = 0;
        if (guestNodeOf(a, &off) == 1) {
            rowAddr = guestNode1Place(off, &unit);
            colLine = rowAddr >> 6;
        } else {
            rowAddr = off; colLine = off >> 6;
            if (totalUnits_ > 0) hostSpread(off, unit, rowAddr, colLine);
        }
        slot = 0;
        if (rowStrideBytes_ > 0) {
            uint64_t whole;
            rowOf(rowAddr, slot, row, whole);
            row = whole;
        } else {
            row = rowAddr / 1024;   // no row model armed: 1 KB rows, as localAccessLatency states
        }
    }

    /* System mode: the device's address map of node 1. Frame f of the node (byte offset off) lives in unit
     * (f / node1PagesPerUnit) mod units, at page hostPagesPerUnit + f mod node1PagesPerUnit of that unit: each unit holds a
     * contiguous block of the node's frames, above the host's share of the unit (shared array; none with a declared host
     * memory), as the device's address map lays a unit's capacity out in one block. Returns the byte's address in its
     * unit, the address the one row rule reads. */
    uint64_t guestNode1Place(uint64_t off, uint32_t* unit) const {
        const auto& gm = zinfo->guestMem;
        const uint64_t f = off >> 12, p1 = std::max<uint32_t>(1, gm.node1PagesPerUnit);
        *unit = (totalUnits_ > 0) ? (uint32_t)((f / p1) % totalUnits_) : 0;
        return ((uint64_t)gm.hostPagesPerUnit + f % p1) * 4096ull + (off & 4095ull);
    }

    /* The byte address the row rule reads for an element's access to line lineAddr: the line's own address, and in system
     * mode its address in its unit by the guest's NUMA layout (the same place a host access to it reaches). */
    uint64_t rowByteAddr(Address lineAddr) const {
        const uint64_t a = (uint64_t)lineAddr << 6;
        if (!zinfo->guestMem.on) return seRowAddr(a);
        uint64_t off = a, rowAddr, colLine;
        uint32_t unit = 0;
        if (guestNodeOf(a, &off) == 1) return guestNode1Place(off, &unit);
        rowAddr = off; colLine = off >> 6;
        if (totalUnits_ > 0) hostSpread(off, unit, rowAddr, colLine);
        return rowAddr;
    }

    /* (1.14): the address the SE row rule reads for byte address a: under memory.page_rows
     * touch_order / address_free a placed page's place in its unit (its frame x 4 KiB + the offset), so two pages of a
     * unit never share rows; a message-passing buffer, a per-rank image copy, an unplaced page and address mode keep
     * the VA. A registered stack fills the top of its PE's own unit, the one it is attached to, top-down (touch_order);
     * when a unit's data (from the bottom) and stacks (from the top) meet, both continue in the PE's next unit, and a
     * run stops only when the PE's whole memory is full. */
    uint64_t seRowAddr(uint64_t a) const {
        if (pageRowsMode() == 0 || zinfo->hierarchy.slotRowBytes > 0) return a;
        if (zinfo->mpiPlaceSlice && a >= zinfo->mpiPlaceLo && a < zinfo->mpiPlaceHi) return a;
        if (zinfo->imgRanges) { uint64_t off; if (imageOffset(a, &off)) return a; }
        if (zinfo->stackRanges && a >= zinfo->stackMin && a < zinfo->stackMax) {
            for (uint32_t i = 0; i < zinfo->stackRanges; i++) {
                const uint64_t lo = zinfo->stackLo[i];
                if (a < lo || a >= zinfo->stackHi[i]) continue;
                if (zinfo->stackOwner[i] <= 0 || pageRowsMode() != 1) return a;   // address_free: the stack keeps the VA
                break;   // touch_order: the frame its first access recorded (stackFrame), read from the table below
            }
        }
        FirstTouchTable& t = ftTable();
        if (!t.frame) return a;
        const uint64_t pg = a >> 12, mask = FirstTouchTable::kSlots - 1;
        uint64_t h = (pg * 0x9E3779B97F4A7C15ull) >> (64 - FirstTouchTable::kBits);
        for (uint64_t n = 0; n < FirstTouchTable::kSlots; n++, h = (h + 1) & mask) {
            const uint64_t k = t.key[h].load(std::memory_order_acquire);
            if (k == 0) return a;                       // not placed by first touch
            if (k != pg + 1) continue;
            if (t.unit[h].load(std::memory_order_acquire) == 0) (void)ftWait(t.unit[h]);
            const uint32_t f = t.frame[h].load(std::memory_order_relaxed);
            return f ? (uint64_t)(f - 1) * 4096ull + (a & 4095ull) : a;
        }
        return a;
    }
    /* System mode: the unit of an element's access to line lineAddr by the guest's NUMA layout (addrToUnit; no first
     * touch: the guest kernel placed the page) */
    uint32_t guestUnitOf(Address lineAddr) const {
        const uint64_t a = (uint64_t)lineAddr << 6;
        uint64_t off = a, rowAddr, colLine;
        uint32_t unit = 0;
        if (guestNodeOf(a, &off) == 1) { (void)guestNode1Place(off, &unit); return unit; }
        rowAddr = off; colLine = off >> 6;
        if (totalUnits_ > 0) hostSpread(off, unit, rowAddr, colLine);
        return unit;
    }
  protected:

    /* (1.12.247): THE rule that puts pages on the device's units, in one place. The k-th page of a region (an element's
     * pages in the order it first touches them, or the address map's pages) goes to the region's unit (k / ppu) mod n:
     * ppu pages (one unit's capacity) to a unit, then the next unit -- contiguous blocks of pages per unit, not lines
     * interleaved over the units. (1.14): a registered stack fills the top of its PE's own unit under
     * touch_order (stackPlaceFrame). */
    static uint32_t blockUnitOf(uint64_t k, uint32_t ppu, uint32_t n) { return (uint32_t)((k / ppu) % n); }
    /* (1.12.256): the SRAM/NVM rule. An element there owns several banks (fig2: 16 of 64 KB), and its region is
     * laid over them one mat row at a time: byte offset o of the region (an element's first-touched pages in
     * touch order, or a registered stack) is in row o / slotRowBytes, and consecutive rows go to consecutive
     * units -- the column low, bank next, row high order of a JEDEC map. slotRowBytes is the bank's mat row
     * (NVSim / CACTI); 0 (DRAM, or a row the array model cannot source) keeps blockUnitOf. */
    static uint32_t rowUnitOf(uint64_t o, uint32_t n) {
        return (uint32_t)((o / zinfo->hierarchy.slotRowBytes) % (n ? n : 1));
    }
    /* (1.14): the unit of registered stack i's page at byteAddr. Under touch_order (DRAM) a stack lives at
     * the top of its PE's own unit, the one it is attached to: that is the first unit of the owner's coverage, where
     * its frames start and where a page with no recorded place is read (stackFrame records the place; when a unit's
     * data, from the bottom, and stacks, from the top, meet, both continue in the PE's next unit, and a run stops only
     * when the PE's whole memory is full). The row layout (SRAM/NVM) and address / address_free keep the stack in the
     * coverage from its first unit, upward, as before. */
    static uint32_t stackUnitOf(uint32_t i, uint64_t byteAddr, uint32_t ppu) {
        const uint32_t n = zinfo->stackCovN[i];
        if (zinfo->hierarchy.slotRowBytes > 0)
            return zinfo->stackCovLo[i] + rowUnitOf(byteAddr - zinfo->stackLo[i], n);
        if (pageRowsMode() != 1)
            return zinfo->stackCovLo[i] + blockUnitOf((byteAddr - zinfo->stackLo[i]) >> 12, ppu, n);
        return zinfo->stackCovLo[i];   // touch_order: the PE's own unit, where its frames start
    }
    /* (1.13.2): the unit of byte address a in a placed message-passing endpoint (zsim.h mpiPlaceLo): slice r in the
     * coverage of rank r's PE, laid out as a registered stack is; false: not in one, or the slice is not placed */
    static bool mpiPlaceUnit(uint64_t a, uint32_t* u) {
        const uint64_t slice = zinfo->mpiPlaceSlice, lo = zinfo->mpiPlaceLo;
        if (!slice || a < lo || a >= zinfo->mpiPlaceHi) return false;
        const uint64_t r = (a - lo) / slice;
        if (r >= GlobSimInfo::kMaxMpiPlaceRanks) return false;
        const uint32_t n = zinfo->mpiPlaceCovN[r];
        if (!n) return false;
        const uint64_t o = a - lo - r * slice;
        const uint32_t ppu = (zinfo->hierarchy.pagesPerUnit > 0) ? zinfo->hierarchy.pagesPerUnit : 1;
        *u = zinfo->mpiPlaceCovLo[r] + (zinfo->hierarchy.slotRowBytes > 0 ? rowUnitOf(o, n) : blockUnitOf(o >> 12, ppu, n));
        return true;
    }

    /* (1.14.21) PE-side address translation: the unit of a line of the synthetic page-table region (translation.h), by the
     * run's placement (pim.pe.translation.page_table). interleaved: the table pages spread page by page over all units, as a
     * kernel that allocates tables without locality would; central: every table page in one configured unit; local: each
     * element's walks read tables in the unit it is attached to. All three are a function of the address and the accessing
     * element only (no first-touch claim: which element walked a shared table page first would depend on host thread order,
     * and a table page claimed here would count as a data page of its element). */
    uint32_t ptUnit(Address lineAddr) const {
        const uint32_t n = std::max<uint32_t>(1u, totalUnits_);
        switch (pimid_xlate::g_ptMode) {
            case pimid_xlate::kPtInterleaved: return (uint32_t)(((((uint64_t)lineAddr << 6) - pimid_xlate::kPtBase) >> 12) % n);
            case pimid_xlate::kPtCentral: return pimid_xlate::g_ptCentralUnit % n;
            default: return representativeUnit();
        }
    }

    uint32_t addrToUnit(Address lineAddr) const {
        if (zinfo->guestMem.on) return guestUnitOf(lineAddr);   // system mode: the guest kernel placed the page (its NUMA node)
        if (__builtin_expect(pimid_xlate::g_ptMode != 0, 0) && pimid_xlate::inPtRegion((uint64_t)lineAddr << 6))
            return ptUnit(lineAddr);   // (1.14.21) a page-table line (translation.h)
        // Device-local CONTIGUOUS block mapping (point-1 fix): each unit owns a
        // contiguous address range (pagesPerUnit 4KB-pages, sized by subarray
        // capacity x subarrays-per-unit), so a PE's contiguous working set lands
        // in its contiguous coverage and is served locally -- instead of the
        // host's page-interleaved layout (page % totalUnits) that scattered every
        // PE's data across all units (the flat-placement bug).
        {   // (1.13.2): a message-passing endpoint's line is in the memory of its rank's PE
            uint32_t pu;
            if (mpiPlaceUnit((uint64_t)lineAddr << 6, &pu)) return pu;
        }
        uint32_t page = (uint32_t)(lineAddr >> 6);
        uint32_t ppu = (zinfo->hierarchy.pagesPerUnit > 0)
                       ? zinfo->hierarchy.pagesPerUnit : 1;
        uint32_t unit = blockUnitOf(page, ppu, totalUnits_);
        /* (1.12.281): workload.mpi_image_data per_rank. A thread-MPI rank's access to the program's own data (an image
         * range, or the argument area for any element but the main stack's owner) is placed in this element's own
         * memory, at its offset in the range: each rank reads its own copy, as each process of a multi-process
         * program does. Set only with more than one rank (GlobSimInfo::imgRanges). */
        if (zinfo->imgRanges) {
            uint64_t off;
            const ImgOwner& io = imgOwner();   // (1.13.2): another rank's copy, read by a message
            const uint64_t ba = (uint64_t)lineAddr << 6;
            const PEMemoryInterface* own = (io.mi && ba >= io.lo && ba < io.hi) ? io.mi : this;
            if (own->imageOffset((uint64_t)lineAddr << 6, &off)) {
                const uint32_t covN = own->nonContiguous_ ? (uint32_t)own->coverageSet_.size()
                                                          : (own->coverageEnd_ > own->coverageStart_ ? own->coverageEnd_ - own->coverageStart_ : 0);
                if (covN > 0) {
                    const uint32_t i = (zinfo->hierarchy.slotRowBytes > 0) ? rowUnitOf(off, covN) : blockUnitOf(off >> 12, ppu, covN);
                    return own->nonContiguous_ ? own->coverageSet_[i] : own->coverageStart_ + i;
                }
            }
        }
        // 1.12.17 / (1.14): a thread's stack lives in its PE's own memory,
        // at the top of its PE's own unit, the one it is attached to (stackUnitOf). A
        // registered stack (zsim.h stackLo) maps into that coverage; its owner is the
        // plugin's PE of the thread that runs on it, so other threads never decide it.
        const uint64_t byteAddr = (uint64_t)lineAddr << 6;
        if (zinfo->stackRanges && byteAddr >= zinfo->stackMin && byteAddr < zinfo->stackMax) {
            const uint32_t n = zinfo->stackRanges;
            for (uint32_t i = 0; i < n; i++) {
                const uint64_t lo = zinfo->stackLo[i];
                if (byteAddr < lo || byteAddr >= zinfo->stackHi[i]) continue;
                if (zinfo->stackOwner[i] > 0) {
                    const uint32_t su = stackUnitOf(i, byteAddr, ppu);
                    if (zinfo->hierarchy.slotRowBytes == 0 && pageRowsMode() == 1)
                        return stackFrame(byteAddr >> 12, su, ppu, i);   // its place in the owner's memory
                    return su;
                }
                break;
            }
        }
        /* 1.12.18 (c-1 and A): first-touch placement,
         * in every mode. A data page lives in the memory of the first PE that
         * accesses it, as Linux places a page on the node of the thread that
         * first touches it, and as real PIM keeps a PE's data in its own bank
         * (UPMEM MRAM, HBM-PIM / AiM banks). The PE's pages fill its coverage
         * in the order it touches them, pagesPerUnit to a unit, as the address
         * map fills units. Stacks keep their own rule (above). Capacity is not
         * enforced, as the address map's wrap-around never enforced it. Every
         * PE access claims, so the address map and the rank offset below are
         * left for an interface with no coverage. */
        {
            uint32_t ftu, sq = 0, cv = 0;
            if (firstTouchUnit(byteAddr >> 12, ppu, &ftu, &sq, &cv)) {
                if (sq > 0 && cv != 0)   // (1.12.256): the SRAM/NVM row layout
                    return (cv >> 12) + rowUnitOf((uint64_t)(sq - 1) * 4096ull + (byteAddr & 4095ull), cv & 4095u);
                return ftu;
            }
        }
        // MPI: each rank is a SEPARATE guest process with its own (identical-
        // looking) VA space. Without an offset, every rank's pages would map to
        // the SAME units -- N processes falsely stacked on one region. Offset
        // rank r's mapping into r's own slice (first-touch by the local PE): the
        // honest emulation of per-rank physical placement, and what makes the
        // shared multi-rank Garnet stream meaningful (rank r sources from AND
        // homes in its own region).
        uint32_t rr = mpiRank_(), rn = mpiRanks_();
        if (rn > 1) {
            uint64_t upr = totalUnits_ / rn;      // units per rank (>=0)
            if (upr == 0) upr = 1;
            unit = (uint32_t)((unit + (uint64_t)rr * upr) % totalUnits_);
        }
        return unit;
    }

    /* (1.12.281): the offset of byte address a in the program's own data (see addrToUnit); false: not in it, or in the
     * argument area and this element owns the main stack (its own accesses keep the stack rule) */
    bool imageOffset(uint64_t a, uint64_t* off) const {
        if (zinfo->imgArgLo && a >= zinfo->imgArgLo && a < zinfo->imgArgHi) {
            const int32_t s = zinfo->imgArgStack;
            if (s >= 0 && zinfo->stackOwner[s] == (int32_t)mcId_ + 1) return false;
            *off = a - zinfo->imgArgLo;
            return true;
        }
        if (a < zinfo->imgMin || a >= zinfo->imgMax) return false;
        uint32_t lo = 0, hi = zinfo->imgRanges;
        while (lo < hi) {
            const uint32_t m = (lo + hi) / 2;
            if (a < zinfo->imgLo[m]) hi = m;
            else if (a >= zinfo->imgHi[m]) lo = m + 1;
            else { *off = a - zinfo->imgLo[m]; return true; }
        }
        return false;
    }

    static uint32_t mpiRank_() {
        static const uint32_t r = []() {
            const char* e = getenv("PIMID_MPI_RANK");
            return e ? (uint32_t)atoi(e) : 0u;
        }();
        return r;
    }
    /* 1.12.18: the first-touch page table -- process-local (each guest
     * process has its own address space), lock-free open addressing. key =
     * page + 1 (0 = free), unit = unit + 1 (0 = being placed). */
    struct FirstTouchTable {
        static const uint64_t kBits = 22, kSlots = 1ull << kBits;   // 4 M pages = 16 GB of data
        std::atomic<uint64_t>* key;
        std::atomic<uint32_t>* unit;
        /* (1.12.256): the SRAM/NVM row layout needs a page's place in its owner's slot: the owner's touch
         * index + 1 and the owner's coverage (start << 12 | count). Allocated only for that layout. */
        std::atomic<uint32_t>* seq;
        std::atomic<uint32_t>* cov;
        /* (1.14): the DRAM layout's frame (the page's place in its unit) + 1; 0 = not placed by first
         * touch. Allocated unless memory.page_rows is address (1.13: the row from the VA). */
        std::atomic<uint32_t>* frame;
        /* (1.14): 1 = the record was placed by the stack rule (stackFrame, or the move when the stack is
         * owned); 0 = placed as data, so before its stack was owned. Allocated for the touch_order move. */
        std::atomic<uint8_t>* stk;
        /* (1.14): touch_order's per-unit frame usage: high 32 bits = bottom-up data frames used (max(f + 1)),
         * low 32 bits = top-down stack pages placed, shared by every stack and PE on the unit. */
        std::atomic<uint64_t>* unitUse;
        uint32_t nUnits;
        std::once_flag unitOnce;
        FirstTouchTable()
            : key((std::atomic<uint64_t>*)calloc(kSlots, sizeof(std::atomic<uint64_t>))),
              unit((std::atomic<uint32_t>*)calloc(kSlots, sizeof(std::atomic<uint32_t>))),
              seq(nullptr), cov(nullptr), frame(nullptr), stk(nullptr), unitUse(nullptr), nUnits(0) {
            if (!key || !unit) panic("[first touch] page table allocation failed");
            if (zinfo && zinfo->hierarchy.slotRowBytes == 0 && pageRowsMode() != 0) {
                frame = (std::atomic<uint32_t>*)calloc(kSlots, sizeof(std::atomic<uint32_t>));
                if (!frame) panic("[first touch] frame table allocation failed");
                if (pageRowsMode() == 1) {
                    stk = (std::atomic<uint8_t>*)calloc(kSlots, sizeof(std::atomic<uint8_t>));
                    if (!stk) panic("[first touch] stack place table allocation failed");
                }
            }
            if (zinfo && zinfo->hierarchy.slotRowBytes > 0) {
                seq = (std::atomic<uint32_t>*)calloc(kSlots, sizeof(std::atomic<uint32_t>));
                cov = (std::atomic<uint32_t>*)calloc(kSlots, sizeof(std::atomic<uint32_t>));
                if (!seq || !cov) panic("[first touch] layout table allocation failed");
            }
        }
        void ensureUnits(uint32_t totalUnits) {
            std::call_once(unitOnce, [&]() {
                nUnits = std::max<uint32_t>(1, std::max(totalUnits, zinfo ? zinfo->hierarchy.totalUnits : 0u));
                unitUse = (std::atomic<uint64_t>*)calloc(nUnits, sizeof(std::atomic<uint64_t>));
                if (!unitUse) panic("[first touch] unit frame table allocation failed");
            });
        }
    };
    static FirstTouchTable& ftTable() { static FirstTouchTable t; return t; }
    /* (1.14), PIMID_MAP_COUNT=1 (a diagnostic; nothing placed differently): the SE-mode device address
     * map's occupancy. A placed page's row comes from its VA, so its place in its unit is the slot (VA page mod
     * pagesPerUnit); one bit per (unit, slot) over the device. A page placed on a held bit shares another page's rows
     * (the map is not a bijection there: two data as one row). Claimed at first-touch placement and, for a registered
     * stack, for its whole range when its owner is known; counted by rule, reported once at exit. */
    struct MapOcc {
        std::atomic<uint64_t>* bits = nullptr;
        uint64_t nbits = 0;
        std::atomic<uint64_t> claims{0}, collFt{0}, collStack{0}, outOfRange{0};
    };
    /* (1.14): the SE-mode DRAM address map is one-to-one. memory.page_rows
     * (PIMID_PAGE_ROWS, from the configuration): 1 touch_order (default): a page's frame in its unit follows the order
     * its owner touches its pages (first touch: the owner's next bottom-up frame, in the owner's units from the one it
     * is attached to; a registered stack's pages fill the top of the PE's own unit, the one it is attached to, top-down;
     * when a unit's data (from the bottom) and stacks (from the top) meet, both continue in the PE's next unit, and a
     * run stops only when the PE's whole memory is full); 2 address_free: the row from the VA where no other page holds
     * that frame, else the next free frame of the unit; 0 address: the row from the VA (1.13; two pages may share rows).
     * Message-passing buffers and per-rank image copies keep the VA's row.
     * memory.capacity_overflow (PIMID_CAPACITY_OVERFLOW): refuse (default): a PE whose pages outgrow its units stops
     * the run, naming need and capacity; wrap: the pages wrap onto its units (1.13). */
    static int pageRowsMode() {
        static const int m = []() {
            const char* e = getenv("PIMID_PAGE_ROWS");
            if (!e || !e[0] || !strcmp(e, "touch_order")) return 1;
            if (!strcmp(e, "address_free")) return 2;
            if (!strcmp(e, "address")) return 0;
            panic("PIMID_PAGE_ROWS '%s': touch_order, address_free or address", e);
        }();
        return m;
    }
    static bool capacityWrap() {
        static const bool w = []() { const char* e = getenv("PIMID_CAPACITY_OVERFLOW"); return e && !strcmp(e, "wrap"); }();
        return w;
    }
    static bool mapCountOn() {
        static const bool on = []() { const char* e = getenv("PIMID_MAP_COUNT"); return e && !strcmp(e, "1"); }();
        return on;
    }
    static MapOcc& mapOcc() { static MapOcc m; return m; }
    /* (1.14), PIMID_MAP_COUNT=1: pages moved when their stack was owned (the report's count) */
    static std::atomic<uint64_t>& stackMovedPages() { static std::atomic<uint64_t> n{0}; return n; }
    static void mapReport() {
        MapOcc& m = mapOcc();
        info("[mem] address map (PIMID_MAP_COUNT): %lu page(s) placed by first touch or a stack; %lu share a unit and row slot"
             " with another page (first touch %lu, stack %lu); %lu out of the map's range; %lu stack page(s) placed"
             " before their stack was registered (moved into the owner's memory at registration)",
             (unsigned long)m.claims.load(), (unsigned long)(m.collFt.load() + m.collStack.load()),
             (unsigned long)m.collFt.load(), (unsigned long)m.collStack.load(), (unsigned long)m.outOfRange.load(),
             (unsigned long)stackMovedPages().load());
    }
    static void mapBits(uint32_t ppu, uint32_t totalUnits) {   // the one allocation of the occupancy bitmap
        MapOcc& m = mapOcc();
        static std::once_flag once;
        std::call_once(once, [&]() {
            m.nbits = (uint64_t)totalUnits * ppu;
            m.bits = (std::atomic<uint64_t>*)calloc((m.nbits + 63) / 64, sizeof(std::atomic<uint64_t>));
            if (!m.bits) panic("[address map] occupancy bitmap allocation failed");
        });
    }
    static void mapClaim(uint32_t unit, uint64_t page, uint32_t ppu, uint32_t totalUnits, bool stack) {
        MapOcc& m = mapOcc();
        mapBits(ppu, totalUnits);
        const uint64_t b = (uint64_t)unit * ppu + page % ppu;
        if (b >= m.nbits) { m.outOfRange.fetch_add(1, std::memory_order_relaxed); return; }
        const uint64_t mask = 1ull << (b & 63);
        const uint64_t old = m.bits[b >> 6].fetch_or(mask, std::memory_order_relaxed);
        m.claims.fetch_add(1, std::memory_order_relaxed);
        if (old & mask) (stack ? m.collStack : m.collFt).fetch_add(1, std::memory_order_relaxed);
    }
    /* (1.14): release frame f of unit, the data place a page held before its stack was owned (the move at
     * registration); the page is counted once, at its final place. */
    static void mapRelease(uint32_t unit, uint32_t f, uint32_t ppu) {
        MapOcc& m = mapOcc();
        if (!m.bits) return;
        const uint64_t b = (uint64_t)unit * ppu + f;
        if (b >= m.nbits) return;
        const uint64_t mask = 1ull << (b & 63);
        if (m.bits[b >> 6].fetch_and(~mask, std::memory_order_relaxed) & mask)
            m.claims.fetch_sub(1, std::memory_order_relaxed);
    }
    /* (1.14.0) address_free: claim frame `want` of `unit`, else the next free frame of the unit (wrapping inside it);
     * a full unit returns want (shared rows, counted). */
    static uint32_t mapClaimFree(uint32_t unit, uint32_t want, uint32_t ppu, uint32_t totalUnits) {
        MapOcc& m = mapOcc();
        mapBits(ppu, totalUnits);
        for (uint32_t k = 0; k < ppu; k++) {
            const uint32_t f = (want + k) % ppu;
            const uint64_t b = (uint64_t)unit * ppu + f;
            if (b >= m.nbits) break;
            const uint64_t mask = 1ull << (b & 63);
            if (!(m.bits[b >> 6].fetch_or(mask, std::memory_order_relaxed) & mask)) return f;
        }
        m.collFt.fetch_add(1, std::memory_order_relaxed);
        return want;
    }
    /* (1.14), touch_order: no unit of the coverage has room any more: under refuse (the default), stop the
     * run naming what the coverage needs and holds. A PE's coverage may be a set of units; a stack's is contiguous. */
    void panicFull(uint32_t covLo, uint32_t covN, uint32_t ppu, bool nonContig, bool dataPage) const {
        FirstTouchTable& t = ftTable();
        uint64_t dataPages = 0, stackPages = 0;
        for (uint32_t k = 0; k < covN; k++) {
            const uint32_t uk = nonContig ? coverageSet_[k] : covLo + k;
            if (uk >= t.nUnits) break;
            const uint64_t v = t.unitUse[uk].load(std::memory_order_relaxed);
            dataPages += (uint32_t)(v >> 32);
            stackPages += (uint32_t)v;
        }
        if (dataPage) dataPages++; else stackPages++;   // the page with no room
        panic("[%s] needs %lu data page(s) + %lu stack page(s) = %lu page(s), its coverage holds %u x %u = %lu"
              " pages. Use fewer data per PE, more units per PE, or memory.capacity_overflow: wrap (1.13: the"
              " pages wrap onto the units, sharing rows).", name_.c_str(), (unsigned long)dataPages,
              (unsigned long)stackPages, (unsigned long)(dataPages + stackPages), covN, ppu,
              (unsigned long)((uint64_t)covN * ppu));
    }
    /* (1.14), touch_order: the place of registered stack si's next page: the first unit of its owner's
     * coverage with room, its next frame from the top down. The walk starts in the PE's own unit (the owner coverage's
     * first unit); when a unit's data (from the bottom) and stacks (from the top) meet, both continue in the PE's next
     * unit. The stack frames of a unit are shared by every stack and PE on it. Sets u to the unit it chose and returns
     * the frame. One CAS (d, s) -> (d, s + 1) claims the place; a failed CAS means another claim changed the counts,
     * so the walk re-reads the same unit and retries it, moving on only when it reads no room. A full coverage stops
     * the run under refuse; under wrap the page takes the first unit's next row (1.13, shared rows). */
    uint32_t stackPlaceFrame(uint32_t& u, uint32_t ppu, uint32_t si) const {
        FirstTouchTable& t = ftTable();
        t.ensureUnits(totalUnits_);
        const uint32_t covLo = zinfo->stackCovLo[si], covN = zinfo->stackCovN[si];
        if (covLo >= t.nUnits) panic("[first touch] unit %u out of range (%u units)", covLo, t.nUnits);
        for (uint32_t k = 0; k < covN; k++) {
            const uint32_t uk = covLo + k;
            if (uk >= t.nUnits) break;
            uint64_t cur = t.unitUse[uk].load(std::memory_order_relaxed);
            for (;;) {
                const uint32_t d = (uint32_t)(cur >> 32), s = (uint32_t)cur;
                if ((uint64_t)d + s >= ppu) break;   // full: the next unit
                if (t.unitUse[uk].compare_exchange_weak(cur, ((uint64_t)d << 32) | (s + 1),
                                                        std::memory_order_relaxed)) {
                    u = uk;
                    return ppu - 1 - s;
                }
            }
        }
        if (!capacityWrap()) panicFull(covLo, covN, ppu, false, false);
        const uint64_t prev = t.unitUse[covLo].fetch_add(1, std::memory_order_relaxed);
        u = covLo;
        return ppu - 1 - (uint32_t)prev % ppu;
    }
    /* (1.14), touch_order: a registered stack's page gets its frame on its first access: the next top-down
     * stack frame of the first unit of the owner's coverage with room (stackPlaceFrame; the walk starts in the PE's own
     * unit, and when a unit's data (from the bottom) and stacks (from the top) meet, both continue in the PE's next
     * unit), recorded in the first-touch table under the page. Returns the page's unit: a page the table already holds
     * is at its recorded place (a page first touched before ownership is moved there when the stack is owned); a page
     * with no record takes that walked unit, u on entry is only the fallback (where its frames start). */
    uint32_t stackFrame(uint64_t page, uint32_t u, uint32_t ppu, uint32_t si) const {
        FirstTouchTable& t = ftTable();
        if (!t.frame) return u;
        const uint64_t mask = FirstTouchTable::kSlots - 1;
        uint64_t h = (page * 0x9E3779B97F4A7C15ull) >> (64 - FirstTouchTable::kBits);
        for (uint64_t n = 0; n < FirstTouchTable::kSlots; n++, h = (h + 1) & mask) {
            uint64_t k = t.key[h].load(std::memory_order_acquire);
            if (k == page + 1) {
                uint32_t ru = t.unit[h].load(std::memory_order_acquire);
                if (ru == 0) return ftWait(t.unit[h]);
                return ru - 1;   // its place in the owner's memory
            }
            if (k != 0) continue;
            if (!t.key[h].compare_exchange_strong(k, page + 1, std::memory_order_acq_rel)) {
                if (k == page + 1) {
                    uint32_t ru = t.unit[h].load(std::memory_order_acquire);
                    if (ru == 0) return ftWait(t.unit[h]);
                    return ru - 1;   // its place in the owner's memory
                }
                continue;
            }
            uint32_t pu = u;
            const uint32_t f = stackPlaceFrame(pu, ppu, si);
            t.frame[h].store(f + 1, std::memory_order_relaxed);
            if (t.stk) t.stk[h].store(1, std::memory_order_release);   // placed by the stack rule
            t.unit[h].store(pu + 1, std::memory_order_release);
            if (mapCountOn()) mapClaim(pu, f, ppu, totalUnits_, true);
            return pu;
        }
        panic("[first touch] page table full (%lu pages)", (unsigned long)FirstTouchTable::kSlots);
    }
    static uint32_t ftWait(std::atomic<uint32_t>& u) {
        uint32_t v;
        while ((v = u.load(std::memory_order_acquire)) == 0) {}
        return v - 1;
    }
    /* (1.14): when stack si is owned, move each of its pages the first-touch table already holds (first
     * touched before the stack was owned, as the creating thread's store into a child's stack) to the place a stack
     * page gets after registration: the first unit of the owner's coverage with room, its next top-down stack frame
     * (the walk starts in the PE's own unit; when a unit's data (from the bottom) and stacks (from the top) meet, both
     * continue in the PE's next unit). The data frame the page held stays unused (its index is not reused); the page
     * is counted once, at its final place. */
    void moveStackPages(uint32_t si, uint32_t ppu) const {
        if (pageRowsMode() != 1 || zinfo->hierarchy.slotRowBytes != 0) return;
        FirstTouchTable& t = ftTable();
        if (!t.frame) return;
        const uint64_t mask = FirstTouchTable::kSlots - 1;
        const uint64_t hi = zinfo->stackHi[si];
        for (uint64_t a = zinfo->stackLo[si] & ~4095ull; a < hi; a += 4096) {
            const uint64_t page = a >> 12;
            uint64_t h = (page * 0x9E3779B97F4A7C15ull) >> (64 - FirstTouchTable::kBits);
            for (uint64_t n = 0; n < FirstTouchTable::kSlots; n++, h = (h + 1) & mask) {
                const uint64_t k = t.key[h].load(std::memory_order_acquire);
                if (k == 0) break;                    // no record: a stack access places it
                if (k != page + 1) continue;
                uint32_t u = t.unit[h].load(std::memory_order_acquire);
                if (u == 0) u = ftWait(t.unit[h]) + 1;
                if (t.stk && t.stk[h].load(std::memory_order_acquire) != 0) break;   // already a stack page
                const uint32_t uOld = u - 1, fOld = t.frame[h].load(std::memory_order_relaxed);
                uint32_t uNew = stackUnitOf(si, a, ppu);   // where the walk starts
                const uint32_t fNew = stackPlaceFrame(uNew, ppu, si);
                if (fOld) mapRelease(uOld, fOld - 1, ppu);
                t.frame[h].store(fNew + 1, std::memory_order_relaxed);
                if (t.stk) t.stk[h].store(1, std::memory_order_release);
                t.unit[h].store(uNew + 1, std::memory_order_release);
                if (mapCountOn()) mapClaim(uNew, fNew, ppu, totalUnits_, true);
                stackMovedPages().fetch_add(1, std::memory_order_relaxed);
                break;
            }
        }
    }
    /* (1.14), touch_order: the unit the first-touch table records for page, if it holds the page; false: no
     * record. Reads the table only (a host access claims no frame), waiting as seRowAddr does for a place another
     * thread is publishing. */
    static bool ftRecordedUnit(uint64_t page, uint32_t* out) {
        FirstTouchTable& t = ftTable();
        const uint64_t mask = FirstTouchTable::kSlots - 1;
        uint64_t h = (page * 0x9E3779B97F4A7C15ull) >> (64 - FirstTouchTable::kBits);
        for (uint64_t n = 0; n < FirstTouchTable::kSlots; n++, h = (h + 1) & mask) {
            const uint64_t k = t.key[h].load(std::memory_order_acquire);
            if (k == 0) return false;
            if (k != page + 1) continue;
            uint32_t u = t.unit[h].load(std::memory_order_acquire);
            *out = (u == 0) ? ftWait(t.unit[h]) : u - 1;
            return true;
        }
        return false;
    }
    /* the unit of `page`: its first toucher's, claiming it for this PE if no
     * PE has touched it yet. false = this interface has no coverage. */
    bool firstTouchUnit(uint64_t page, uint32_t ppu, uint32_t* out, uint32_t* outSeq = nullptr, uint32_t* outCov = nullptr) const {
        const uint32_t covN = nonContiguous_ ? (uint32_t)coverageSet_.size()
                                             : (coverageEnd_ > coverageStart_ ? coverageEnd_ - coverageStart_ : 0);
        FirstTouchTable& t = ftTable();
        const uint64_t mask = FirstTouchTable::kSlots - 1;
        uint64_t h = (page * 0x9E3779B97F4A7C15ull) >> (64 - FirstTouchTable::kBits);
        for (uint64_t n = 0; n < FirstTouchTable::kSlots; n++, h = (h + 1) & mask) {
            uint64_t k = t.key[h].load(std::memory_order_acquire);
            if (k == page + 1) {
                *out = ftWait(t.unit[h]);
                if (outSeq && t.seq) { *outSeq = t.seq[h].load(std::memory_order_acquire); *outCov = t.cov[h].load(std::memory_order_acquire); }
                return true;
            }
            if (k != 0) continue;
            if (covN == 0) return false;
            if (!t.key[h].compare_exchange_strong(k, page + 1, std::memory_order_acq_rel)) {
                if (k == page + 1) {
                    *out = ftWait(t.unit[h]);
                    if (outSeq && t.seq) { *outSeq = t.seq[h].load(std::memory_order_acquire); *outCov = t.cov[h].load(std::memory_order_acquire); }
                    return true;
                }
                continue;
            }
            const uint64_t idx = ftSeq_.fetch_add(1, std::memory_order_relaxed);
            if (t.frame && idx >= (uint64_t)ppu * covN && !capacityWrap())   // (1.14): capacity
                panic("[%s] this PE's data outgrows its memory: page %lu placed by first touch, %u unit(s) x %u pages = %lu"
                      " pages. Use fewer data per PE, more units per PE, or memory.capacity_overflow: wrap (1.13: the pages"
                      " wrap onto the units, sharing rows).", name_.c_str(), (unsigned long)idx + 1, covN, ppu,
                      (unsigned long)ppu * covN);
            uint64_t i = blockUnitOf(idx, ppu, covN);
            uint32_t u = nonContiguous_ ? coverageSet_[i] : coverageStart_ + (uint32_t)i;
            if (t.seq && !nonContiguous_ && coverageStart_ < (1u << 20) && covN < 4096 && idx < 0xFFFFFFFFull) {
                /* (1.12.256): the SRAM/NVM row layout: the page is its owner's idx-th, and its first row names
                 * the page's unit */
                t.seq[h].store((uint32_t)idx + 1, std::memory_order_relaxed);
                t.cov[h].store((coverageStart_ << 12) | covN, std::memory_order_relaxed);
                u = coverageStart_ + rowUnitOf(idx * 4096ull, covN);
                if (outSeq) { *outSeq = (uint32_t)idx + 1; *outCov = (coverageStart_ << 12) | covN; }
            }
            if (t.frame) {   // (1.14): the page's frame, stored before the unit publishes it
                uint32_t f;
                if (pageRowsMode() == 2) {
                    f = mapClaimFree(u, (uint32_t)(page % ppu), ppu, totalUnits_);
                } else {
                    /* (1.14), touch_order: a data page takes the next free frame from the bottom of the
                     * first unit of the PE's coverage that has room, the walk starting at the unit the PE is attached
                     * to (coverageStart_, coverageSet_[0]); the units are the PE's coverage in its order. One CAS
                     * (d, s) -> (d + 1, s) claims the place; a failed CAS means another claim changed that unit's
                     * counts, so the walk re-reads the unit and retries it, and moves on only when it reads no room.
                     * A coverage with no room stops the run under refuse; under wrap the page takes its 1.13 place
                     * (blockUnitOf, frame idx % ppu) and shares rows. */
                    t.ensureUnits(totalUnits_);
                    const uint32_t nCov = nonContiguous_ ? (uint32_t)coverageSet_.size() : covN;
                    bool placed = false;
                    for (uint32_t k = 0; k < nCov && !placed; k++) {
                        const uint32_t uk = nonContiguous_ ? coverageSet_[k] : coverageStart_ + k;
                        if (uk >= t.nUnits) break;
                        uint64_t cur = t.unitUse[uk].load(std::memory_order_relaxed);
                        for (;;) {
                            const uint32_t d = (uint32_t)(cur >> 32), s = (uint32_t)cur;
                            if ((uint64_t)d + s >= ppu) break;   // full: the next unit
                            if (t.unitUse[uk].compare_exchange_weak(cur, ((uint64_t)(d + 1) << 32) | s,
                                                                    std::memory_order_relaxed)) {
                                u = uk; f = d; placed = true;
                                break;
                            }
                        }
                    }
                    if (!placed) {
                        if (!capacityWrap()) panicFull(coverageStart_, nCov, ppu, nonContiguous_, true);
                        i = blockUnitOf(idx, ppu, covN);
                        u = nonContiguous_ ? coverageSet_[i] : coverageStart_ + (uint32_t)i;
                        f = (uint32_t)(idx % ppu);
                    }
                }
                t.frame[h].store(f + 1, std::memory_order_relaxed);
                if (mapCountOn() && pageRowsMode() == 1) mapClaim(u, f, ppu, totalUnits_, false);
            }
            t.unit[h].store(u + 1, std::memory_order_release);
            if (mapCountOn() && !t.seq && !t.frame) mapClaim(u, page, ppu, totalUnits_, false);   // (1.14) (DRAM)
            roiInc(profFtPages_);   // 1.12.18: atomic: PEs sharing one PE-MI (8:1 at RANK/CHANNEL) race in parallel bound phases; inc() lost updates
            *out = u;
            return true;
        }
        panic("[first touch] page table full (%lu pages)", (unsigned long)FirstTouchTable::kSlots);
    }

    static uint32_t mpiRanks_() {
        static const uint32_t n = []() {
            const char* e = getenv("PIMID_MPI_RANKS");
            return e ? (uint32_t)atoi(e) : 1u;
        }();
        return n;
    }

    bool isLocal(uint32_t unit_id) const {
        if (!nonContiguous_) {
            return unit_id >= coverageStart_ && unit_id < coverageEnd_;
        }
        // Binary search for non-contiguous sets
        return std::binary_search(coverageSet_.begin(), coverageSet_.end(), unit_id);
    }

    uint32_t representativeUnit() const {
        return coverageStart_;
    }

    // -- Topology-aware network contention (shared across all PE-MIs) --
    //
    // Three regimes matching cross-validated Garnet results:
    //  A) BUS: shared medium, M/M/1 with (1-rho)^1.5 divergence
    //  B) CROSSBAR: per-output M/M/1 with HOL factor 1.58
    //  C) Multi-hop: per-channel M/M/1 x avgHops, hotspot-adjusted
    //
    // M/M/1 chosen over M/D/1 because wormhole blocking and backpressure
    // cascades create higher service time variance than deterministic.
    uint32_t networkContentionLatency() {
        static volatile uint32_t nocRemoteAccesses = 0;
        static volatile double   nocSmoothedRate = 0.0;
        static volatile uint64_t nocLastPhase = 0;
        static volatile uint32_t nocCurContentionLat = 0;
        static lock_t            nocLock = {0};

        __sync_fetch_and_add(&nocRemoteAccesses, 1);

        // Update on phase boundary
        if (zinfo->numPhases > nocLastPhase) {
            futex_lock(&nocLock);
            if (zinfo->numPhases > nocLastPhase) {
                double alpha = 0.5;
                double accesses = (double)nocRemoteAccesses;
                nocSmoothedRate = (1.0 - alpha) * nocSmoothedRate + alpha * accesses;
                nocRemoteAccesses = 0;

                uint32_t flitsPerPkt = zinfo->hierarchy.nocFlitsPerPacket;
                if (flitsPerPkt < 1) flitsPerPkt = 1;
                double svcTime = (double)flitsPerPkt;
                double N = (double)zinfo->hierarchy.nocNumNodes;
                if (N < 2.0) N = 2.0;
                double arrivalRate = nocSmoothedRate / pimidPlDevMean()   /* (1.12.277); (1.14.0): the mean phase */;

                // VC HOL-blocking reduction: 1/sqrt(VCs) factor (Dally & Towles)
                uint32_t vcs = zinfo->hierarchy.nocVcsPerVnet;
                double vcFactor = (vcs > 1) ? 1.0 / std::sqrt((double)vcs) : 1.0;

                double baseLatency = (double)zinfo->hierarchy.nocAvgOneWayLatency;
                if (baseLatency < 1.0) baseLatency = 1.0;

                uint32_t topoClass = zinfo->hierarchy.nocTopologyClass;
                double waitCycles = 0.0;

                // RATE-SEMANTICS FIX: arrivalRate above is the AGGREGATE
                // injection rate (total remote accesses/cycle across ALL
                // injecting PEs), NOT a per-node rate. The old code multiplied
                // it by N (total network endpoints, mostly passive memory
                // banks) as if it were per-node, inflating offered load by
                // N/P. Harmless when P ~= N (the calibrated mesh cells), but
                // on deep DRAM trees (4 PEs on a 256-endpoint HBM3 tree) it
                // overstated load ~64x and pinned W_q at the saturation clamp,
                // inverting the cross-tech ordering. All three branches now
                // use the aggregate rate directly.
                if (topoClass == 0) {
                    // BUS: every access crosses the single shared medium.
                    // Offered load = aggregate rate x service time.
                    // Steeper divergence: (1-rho)^1.5 for round-robin + HOL.
                    double rho = arrivalRate * svcTime;
                    if (rho >= 0.90) {
                        waitCycles = 10.0 * baseLatency;
                    } else if (rho > 0.01) {
                        double denom = std::pow(1.0 - rho, 1.5);
                        waitCycles = rho * svcTime / denom;
                    }
                } else if (topoClass == 1) {
                    // CROSSBAR: aggregate load spreads uniformly over N output
                    // ports; per-output M/M/1 with HOL factor 1.58.
                    double rhoPerOutput = (arrivalRate / N) * svcTime;
                    double rhoEff = std::min(rhoPerOutput * 1.58, 0.95);
                    if (rhoEff > 0.01) {
                        waitCycles = rhoEff * svcTime / (1.0 - rhoEff);
                    }
                } else {
                    // Multi-hop: per-channel M/M/1 x avgHops
                    double avgHops = (double)zinfo->hierarchy.nocAvgHopsTimes100 / 100.0;
                    if (avgHops < 0.01) avgHops = 0.01;
                    int channels = (int)zinfo->hierarchy.nocTotalChannels;
                    if (channels < 1) channels = 1;
                    double hotspot = (double)zinfo->hierarchy.nocHotspotFactor100 / 100.0;

                    // Aggregate flit-hops per cycle spread over all channels
                    double totalFlitHops = arrivalRate * svcTime * avgHops;
                    double rhoAvg = totalFlitHops / (double)channels;

                    // Bottleneck channel (hotspot-adjusted)
                    double rhoMax = rhoAvg * hotspot;

                    if (rhoMax >= 0.75) {
                        waitCycles = 10.0 * baseLatency;
                    } else if (rhoMax > 0.01) {
                        // M/M/1 per channel: E[W] = rhoxS/(1-rho), with VC factor
                        double waitPerHop = vcFactor * rhoMax * svcTime / (1.0 - rhoMax);
                        waitCycles = waitPerHop * avgHops;
                    }
                }

                nocCurContentionLat = (uint32_t)(waitCycles + 0.5);
                nocLastPhase = zinfo->numPhases;
            }
            futex_unlock(&nocLock);
        }

        return nocCurContentionLat;
    }

    // -- Detailed-mode DRAM channel bandwidth bottleneck (accuracy fix) --
    //
    // PROBLEM: in detailed mode each bank-MI runs an INDEPENDENT M/D/1 server at
    // its own per-MI bandwidth (defaultBandwidthMBs). With num_banks MIs (16),
    // the model permits ~num_banks x per-MI-BW aggregate (e.g. DDR4: 16x12.8 =
    // 204.8 GB/s) -- ~10x the real DDR4-2400 single-channel 19.2 GB/s. The DRAM
    // CHANNEL (the shared 64-bit DQ bus) is the true bandwidth bottleneck and was
    // never modeled, so detailed under-contends and reports unrealistically high
    // effective DRAM bandwidth ("too optimistic").
    //
    // FIX: model the channel as a SHARED resource. All bank-MIs of a memory
    // technology share `c` channels (DDR4=1, HBM2=8, HBM3=16), each serving at
    // perChannelBW = aggBW / c. We keep a process-wide EWMA of the AGGREGATE
    // remote-access rate across ALL MIs and compute an M/D/c queueing wait that
    // diverges as the aggregate offered load approaches the aggregate channel
    // bandwidth. Added to every DRAM access in detailed mode, this caps the
    // effective aggregate DRAM bandwidth at the datasheet sustainable value.
    //
    // Only active when nocAggBandwidthMBs > 0 (DRAM techs) AND detailed cycle-
    // accurate mode (gated by the caller). Returns the queueing wait in cycles.
    /* (1.14.55) In the closed loop the DRAM replay serves every access on the channel, also those it had no price for yet (the region's first two epochs).
     * The estimate below stood for the same queue. It was not part of the charge the replay is told, so the replay took it for the element's own work
     * between two accesses and never gave it back: up to about 150 cycles for every read of the second epoch. */
    static bool channelInReplay_() {
        const GarnetNetwork* gn = zinfo->garnetNetwork;
        return zinfo->dramReplay && zinfo->hierarchy.dramEpochReplay && gn && gn->isCycleAccurate() && gn->closedLoop();
    }
    uint32_t channelBandwidthWait(uint32_t srcId = 0, uint64_t reqCycle = 0) {
        static volatile uint64_t cbwAccesses = 0;     // aggregate accesses this phase
        static volatile double   cbwSmoothedRate = 0.0;  // EWMA accesses/phase
        static volatile uint64_t cbwLastPhase = 0;
        static volatile uint32_t cbwWait = 0;         // published wait cycles
        static lock_t            cbwLock = {0};

        // DEBUG: PIMID_NOC_CBW_FORCE=N forces a constant N-cycle wait per access
        // (bypasses the EWMA) to verify the wait actually reaches curCycle.
        {
            static const long forceW = []() {
                const char* e = getenv("PIMID_NOC_CBW_FORCE");
                return e && e[0] ? atol(e) : -1L;
            }();
            if (forceW >= 0) return (uint32_t)forceW;
        }

        // 1.9.0 thread-MPI: DETERMINISTIC epoch-frozen channel-BW wait (E2). The
        // rolling process-wide EWMA below is closed at a wall-timed phase boundary
        // and baked a +-1 phase into COMPUTE-COMPLETE. Instead, count the aggregate
        // accesses per numPhases-epoch and price from the PREVIOUS (barrier-final)
        // epoch's frozen M/D/c wait -- a keyed lookup of an order-free integer count.
        if (cutPricing()) {   // 1.12.18: single-process cut too
            if (!zinfo->hierarchy.mpiNocBaselined) return 0;  // pre-ROI: no wait
            static EpochFrozenScalar cbwEpoch;
            static EpochFrozenScalar cbwCutEpoch;   // (1.12.188): on the cut axis (see cutFrozenScalar)
            uint32_t E = zinfo->garnetNetwork
                ? zinfo->garnetNetwork->detEpochPhases() : GarnetNetwork::kDefaultDetEpochPhases;
            uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;
            uint64_t epochLen = (uint64_t)pl * (E > 0 ? E : 1);
            uint64_t bp = zinfo->hierarchy.mpiNocRoiBasePhase;
            uint64_t rel = (zinfo->numPhases >= bp) ? zinfo->numPhases - bp : 0;
            uint64_t curEpoch = rel / (E > 0 ? E : 1);
            auto cbw = [epochLen](uint64_t cnt) -> uint32_t {
                    double rate = (double)cnt / (double)epochLen;
                    return channelWaitFromRate(rate);
                };
            return devCutAxis() ? cutFrozenScalar(cbwCutEpoch, cutRoiRel(srcId, reqCycle) / epochLen, epochLen, cbw)
                                : epochFrozenScalar(cbwEpoch, curEpoch, cbw);
        }

        __sync_fetch_and_add(&cbwAccesses, 1);

        if (zinfo->numPhases > cbwLastPhase) {
            futex_lock(&cbwLock);
            if (zinfo->numPhases > cbwLastPhase) {
                double alpha = 0.5;
                double acc = (double)cbwAccesses;
                cbwSmoothedRate = (1.0 - alpha) * cbwSmoothedRate + alpha * acc;
                cbwAccesses = 0;

                // Aggregate offered rate (lines/cycle across the whole device).
                double aggArrivalRate = cbwSmoothedRate / pimidPlDevMean()   /* (1.12.277); (1.14.0): the mean phase */;

                // Channel service rate (lines/cycle per channel).
                //   aggBW [B/s] -> bytes/cycle = aggBW / freqHz ; lines = /lineSize
                // Datasheet aggregate BW (MB/s); overridable via PIMID_NOC_AGGBW_MBS
                // for validation A/B (force-saturate to prove the cap engages).
                /* 1.10.6: ONE formula. This block was the original the
                 * epoch-frozen MPI path's channelWaitFromRate() was extracted
                 * from -- extracted, but this copy was never rerouted, so the
                 * two paths could drift. They did: the DQ-turnaround charge
                 * landed only in the helper, and every OpenMP run sailed past
                 * it -- the gate showed on == off to the cycle. The duplicate
                 * dies here; both runtimes now price from the same function. */
                cbwWait = channelWaitFromRate(aggArrivalRate);
                cbwLastPhase = zinfo->numPhases;
                if (zinfo->numPhases <= 4 || zinfo->numPhases % 50 == 0)
                    info("[ChanBW] phase=%lu offRate=%.5f wait=%u",
                         zinfo->numPhases, aggArrivalRate, cbwWait);
            }
            futex_unlock(&cbwLock);
        }
        return cbwWait;
    }

    // -- Curve model (2b): load-dependent network latency by interpolation --
    //
    // The init-time probe injected synthetic UNIFORM traffic at several
    // per-node injection rates and recorded (rate -> avg one-way latency).
    // Here we estimate the current offered per-node load and linearly
    // interpolate that curve.
    //
    // Offered-load estimate: like networkContentionLatency(), we keep a shared
    // EWMA of remote accesses per phase across all PE-MIs. The probe's
    // injectionRate is PER-NODE packets/cycle, so:
    //     perNodeRate = (smoothedRemoteAccesses / phaseLength) / numNodes
    // which is directly comparable to the probed rate axis.
    uint32_t curveNetworkLatency() {
        static volatile uint32_t curveRemoteAccesses = 0;
        static volatile double   curveSmoothedRate = 0.0;
        static volatile uint64_t curveLastPhase = 0;
        static volatile uint32_t curvePublishedLat = 0;
        static lock_t            curveLock = {0};

        __sync_fetch_and_add(&curveRemoteAccesses, 1);

        if (zinfo->numPhases > curveLastPhase) {
            futex_lock(&curveLock);
            if (zinfo->numPhases > curveLastPhase) {
                double alpha = 0.5;
                double accesses = (double)curveRemoteAccesses;
                curveSmoothedRate = (1.0 - alpha) * curveSmoothedRate + alpha * accesses;
                curveRemoteAccesses = 0;

                double N = (double)zinfo->hierarchy.nocNumNodes;
                if (N < 1.0) N = 1.0;
                double aggRate = curveSmoothedRate / pimidPlDevMean()   /* (1.12.277); (1.14.0): the mean phase */;
                double perNodeRate = aggRate / N;

                curvePublishedLat = (uint32_t)(interpCurve(perNodeRate) + 0.5);
                curveLastPhase = zinfo->numPhases;
            }
            futex_unlock(&curveLock);
        }

        // Bootstrap (phase 0, before any update): use zero-load point.
        if (curvePublishedLat == 0)
            return (uint32_t)(zinfo->hierarchy.nocCurveLat[0] + 0.5);
        return curvePublishedLat;
    }

    // Linear interpolation of the probed latency-vs-load curve. Clamps below the
    // lowest probed rate to L0 and above the highest probed rate to the last
    // (saturated) point -- the curve is intentionally bounded at probe time.
    double interpCurve(double rate) const {
        uint32_t n = zinfo->hierarchy.nocCurveN;
        const double* R = zinfo->hierarchy.nocCurveRates;
        const double* L = zinfo->hierarchy.nocCurveLat;
        if (n == 0) return 0.0;
        if (n == 1 || rate <= R[0]) return L[0];
        if (rate >= R[n - 1]) return L[n - 1];
        for (uint32_t i = 1; i < n; ++i) {
            if (rate <= R[i]) {
                double t = (rate - R[i - 1]) / (R[i] - R[i - 1]);
                return L[i - 1] + t * (L[i] - L[i - 1]);
            }
        }
        return L[n - 1];
    }
};

#endif  // PE_MEMORY_INTERFACE_H_

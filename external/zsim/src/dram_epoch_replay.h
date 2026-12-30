/* dram_epoch_replay.h -- 1.11.98:
 * the live DRAM controller serves EVERY element type by EPOCH REPLAY.
 *
 * The weave cores (in-order, out-of-order) reach a RamulatorMemory through
 * their event recorders; the bound-only ALU and simple elements have no weave
 * phase, so a weave controller can never time their accesses, and their
 * memory side was served by the PE memory interface's analytical service
 * (zero-load latency + M/D/1 + a private open-row register per unit). Under
 * every device DRAM request of an epoch -- (stamp, address,
 * read/write, interface) -- is replayed through ONE Ramulator2 instance per
 * device at the epoch boundary, in stamp order. The per-interface mean service
 * latency Ramulator measures (row hit / miss / conflict, queueing at the
 * target bank, refresh, write-to-read turnaround: the controller owns the
 * banks) prices the NEXT epoch's accesses of that interface, exactly as the
 * deterministic-epoch M/D/1 did (one-epoch lag, epochFrozenScalar discipline).
 *
 * Deterministic: the replay input is sorted by (stamp, interface, address,
 * type) so the thread arrival order inside an epoch cannot change it; the
 * Ramulator instance persists across epochs, so bank state and the refresh
 * schedule carry over. The DRAM clock advances monotonically on the stamp
 * axis (phaseStamp: the global phase clock plus the core's intra-phase
 * offset, the same axis the NoC batch replay uses).
 *
 * Measured, exported: requests replayed, epochs, mean latency, and the
 * controller's own row hit / miss / conflict totals (parsed from Ramulator's
 * statistics at the end of the run). The private open-row register of the
 * interface stays for its own statistic; it no longer prices anything when
 * the replay is on.
 *
 * 1.12.18: the HOST
 * memory is replayed the same way. The host memory controller (SimpleMemory /
 * WeaveSimpleMemory) records every host access through hostAccess() and
 * prices it at the replay's measured service latency of its own interface
 * (plus the calibrated host-path adder, which holds no DRAM timing); the
 * M/D/1 queue and the tRCD+tCAS zero-load latency serve only the bootstrap.
 * Coupled systems (the device IS the host's memory): the host interfaces join
 * the DEVICE instance, numbered after the device interfaces, so one controller
 * sees all traffic on the shared array; their requests carry Ramulator
 * source_id 1, and the controller's row hits / misses / conflicts and
 * activates are split by origin (pimid_src_totals). A host access lands on the
 * bank the device's own placement gives that line (setHostTarget). Decoupled
 * systems: a host-only instance (hostOnly) of the host memory's technology,
 * with that memory's channel count, one rank, and Ramulator's own address
 * mapper from the YAML. */
#ifndef DRAM_EPOCH_REPLAY_H_
#define DRAM_EPOCH_REPLAY_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>
#include "one_line.h"

/* (1.14.26): stack union of [start, end] intervals in completion order.
 * Keeps at most cap segments, dropping the oldest while keeping their length in total; if a
 * later interval starts before a dropped segment's end, total may be too long but never too
 * short, so the settlement bound stays a safe upper bound. */
struct DramOutUnion {
    static constexpr size_t kMaxSegs = 8192;
    struct Seg { double s, e; };
    std::vector<Seg> segs;
    size_t head = 0;
    double total = 0.0;

    void add(double s, double e, size_t cap = kMaxSegs) {
        if (!(e > s)) return;
        while (segs.size() > head && segs.back().e >= s) {
            if (segs.back().s < s) s = segs.back().s;
            if (segs.back().e > e) e = segs.back().e;
            total -= segs.back().e - segs.back().s;
            segs.pop_back();
        }
        if (head > 0 && head == segs.size()) {
            segs.clear();
            head = 0;
        }
        segs.push_back({s, e});
        total += e - s;
        if (segs.size() - head > cap) {
            head++;
            if (head >= cap) {
                segs.erase(segs.begin(), segs.begin() + (std::ptrdiff_t)head);
                head = 0;
            }
        }
    }

    void clear() { segs.clear(); head = 0; total = 0.0; }
};

#ifndef PIMID_UNION_TEST_ONLY
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <atomic>
#include <deque>
#include <mutex>
namespace pimid_hostmap { struct Layout; }   // (1.14.26) external/ramulator/src/addr_mapper/impl/pimid_host_map.h
#include <unordered_map>
#include <memory>
#include <mutex>
#include "locks.h"
#include "stats.h"
#include "pum_commands.h"   /* (1.14.19): the PuM command plan (PumPhase) */

namespace Ramulator { class IFrontEnd; class IMemorySystem; class IDRAM; }

uint64_t pimidReplayProgress();   // (1.14.26): the OS-mode stall watchdog's count of replay work (dram_epoch_replay.cpp)

class DramEpochReplay {
  public:
    DramEpochReplay(const std::string& configFile, uint64_t coreFreqHz,
                    uint32_t numInterfaces, uint32_t burstsPerLine, uint32_t lineBits,
                    const char* name, bool hostOnly = false, uint32_t hostChannels = 0);   // 1.12.18: hostOnly = the decoupled host memory

    /* 1.12.18: add one HOST memory interface (a host
     * memory controller) clocked at hostFreqHz; returns its interface number,
     * after every device interface. Called at construction time, before any
     * access. Its service latency is returned in HOST cycles. */
    uint32_t addHostInterface(uint64_t hostFreqHz);
    /* (1.14.27) system.hosts[].memory.idle_reference: service -- what the measured service latency of a read on an idle memory holds beyond
     * tRCD + tCAS, in cycles of hz: the line's data burst(s) and the mean wait for an all-bank refresh in progress, tRFC^2 / (2 tREFI) */
    uint32_t idleServiceCycles(uint64_t hz, double* burstNs, double* refreshNs) const;
    /* 1.12.18: the bank a host access lands on in a coupled system -- the
     * device's own placement of that line (unit, bank slot, row), so the host
     * and the device see one array. Not used by a hostOnly instance. The row
     * is the unfolded stripe number of the row model: hostAccess splits it
     * over lock-step chips first, then composeAddr folds it onto the bank's rows. */
    /* (1.12.282): colLine -- the line address the column is taken from (the line itself, or its place in the unit's own
     * address space when memory.controller.host_interleave_bytes spreads a page over the units) */
    void setHostTarget(std::function<void(uint64_t lineAddr, uint32_t& unit, uint32_t& slot, uint64_t& row, uint64_t& colLine)> f) { hostTarget_ = f; }
    /* 1.12.18: record one host access (host-clock cycle `cycle`, core srcId)
     * on interface `mi` and return its service latency in host cycles: the
     * previous epoch's measured mean of that interface; 0 = not yet measured
     * (the caller keeps its analytical bootstrap). Same epoch, stamp and cut
     * discipline as the device interfaces (PEMemoryInterface). */
    /* 1.12.18: adjustedClock = `cycle` is the core's wall-free clock
     * (Core::getCycles(), as the coherence flush passes it), not the raw
     * curCycle a memory request carries. */
    uint32_t hostAccess(uint32_t mi, uint64_t lineAddr, uint64_t cycle, uint32_t srcId, bool isWrite,
                        bool adjustedClock = false);
    /* (1.13.2) the coherence-flush fence: a PE reads its DRAM banks directly, not
     * through the host controller's queues, so the PEs a flush precedes start once its writebacks are in their banks.
     * fenceTag(id): the writebacks recorded next on this thread belong to fence id (0: none). fenceSeal(id): the flush
     * has recorded all of them. fenceCore(id, core) holds that core's next accesses at the closed-loop gate until the
     * fence's writes are done; fenceDevice(id) does so for every device core's next access; fenceNextDeviceCore(id)
     * for the core of this thread's next device access (a thread-MPI rank's PE). The wait goes into the core's balance,
     * as an access it waited for, so the reconciliation delays its clock by it. The drain is the replay's own. */
    static void fenceTag(uint32_t id);
    static void fenceNextDeviceCore(uint32_t id);
    void fenceSeal(uint32_t id);
    void fenceCore(uint32_t id, uint32_t core);
    void fenceDevice(uint32_t id);
    /* (1.13.2) a thread-MPI rank's PE: its records are stamped on its own clock, which starts at its launch's completion,
     * devCycles on the region's clock (the cycles its start waited, outside its stamps); a flush fence it waits for is
     * compared on that clock (fenceDone's ticks less devCycles). */
    void fenceCoreStart(uint32_t core, uint64_t devCycles);
    /* A host core's L2 prefetcher. setHostPrefetch: the host access recorded next (this thread) is a prefetch -- no
     * core waits for it (not a hold, never reconciled to a core); in the closed loop it holds one of its core's L2
     * superqueue entries (L2StreamPrefetcher::superqueueOf) until it completes. setPrefetchTag: its reconciliation tag
     * (unique per core; 0 clears). prefetchConsumed: a request of `core` found the prefetched line (issued at
     * `issueCycle`) and waited from `waitStart` until its estimated arrival `estArrival` (host cycles; no wait when
     * it had arrived); once the prefetch's replayed completion is known, the core's balance takes the change of its
     * stall on prefetches (see pfDrain). prefetchDropped: the line left the prefetcher unconsumed. */
    static void setHostPrefetch(bool on);
    /* (1.14.27) the host write recorded next (this thread) is a streaming store's: its core's write-combining buffer
     * waits until the controller accepts it */
    static void setHostStream(bool on);
    static void setPrefetchTag(uint32_t tag);
    static void prefetchConsumed(uint32_t tag, uint32_t core, uint64_t waitStart, uint64_t estArrival, uint64_t issueCycle);
    static void prefetchDropped(uint32_t tag, uint32_t core);
    /* 1.12.18: the request counters of interface
     * `mi` (a PE memory interface's rd/wr, a host memory controller's rd/wr).
     * A request the replay finds stamped after the ROI end is still replayed
     * (the controller state stays correct) but is taken out of these
     * counters, as out of every replayed ROI total, and reported apart. */
    /* (1.12.153, the message-passing and device latency gap): a device interface also binds
     * its charged-latency counters (replayPriced / replayLat); an access priced at the replay and found outside the
     * ROI leaves them as it leaves rd/wr, so the charged view and the replay's measured view (latencySum /
     * ctrlRequests, ROI only) count the same requests. */
    void bindCounters(uint32_t mi, Counter* rd, Counter* wr, Counter* priced = nullptr, Counter* chargedLat = nullptr);
    /* (1.12.147): the requesters of this instance's host
     * interfaces are the DEVICE's elements (a memory of type Ramulator in
     * device scope: HOST_MC placement, the elements share the host memory
     * controller). Under the single-process cut their records are stamped on
     * the axis the cut folds on and the device interfaces stamp on
     * (PEMemoryInterface::cutRoiRel), and an in-order / OOO element's latest
     * stamp joins its ROI end (clkNoteRec), as at a device interface. Off
     * (every host memory before the rule): unchanged. */
    void setDeviceRequesters(bool on) { devRequesters_ = on; }
    bool hostOnly() const { return hostOnly_; }
    bool hasHost() const { return hostMis_ > 0; }
    ~DramEpochReplay();

    /* Record one device DRAM access of epoch `epoch` (stamp on the phase axis)
     * at its TARGET bank: `unit` is the PIMID memory organisation the address
     * belongs to, `slot` the bank slot inside that unit and `row` the row, both
     * from the interface's own row model (PEMemoryInterface::rowOf_). */
    /* (1.12.189): a PE's scratchpad DMA transfer starts (true) / ends (false) on the calling thread: the lines it records
     * in between are one transfer's */
    static void dmaBurst(bool on);
    static bool inDmaBurst();
    static void setLineTag(uint64_t tag);   // (1.14.72): the number of the access being recorded at its element + 1
    /* System mode, the REP-string throttle. setRepThrottle: on for the run (set by the plugin under qemu-system; off in
     * user mode). repStringLine: the out-of-order core sets it on the calling thread around a REP string's line access
     * (OOOCore::repLineAccess), so the records that access makes are marked. A marked access of an out-of-order core
     * that leaves the closed loop's gate (the core's fill buffers, its L2 superqueue) later than it was ready shows
     * where the memory would have had the core: the core could not have issued it before then. In the cumulative
     * delays the core receives that is need = its unapplied balance + the gate wait + the delays it had received when
     * it issued the access (Rec::repDlyAt; its stamp contains them). At each phase barrier a core with such a need gets
     * max(its balance owed, max need - the delays received): two lower bounds on the same clock, never their sum
     * (reconcileAtBarrier, owedEnd). A core with none (1.13.2) takes its balance alone, its over-charge refunded. The
     * release timeline is not changed: the replay serves the core's accesses as before; only the core's clock follows
     * the gate, at barrier granularity. Not covered: blocking cores (their
     * late releases are charged at the access, clRelease), DMA lines, accesses outside the ROI, and the
     * message-passing entry (reconcileCore). */
    static void setRepThrottle(bool on);
    static void repStringLine(bool on);
    void noteSync(uint32_t core);   // (1.12.189): a message-passing wait just placed the core's clock
    void notePumTraffic(bool write);   // (1.14.20): one PuM copy/transposition line through this replay (counted in the statistics window)
    void recTotals(uint64_t (&v)[4]);   // (1.14.26): host reads, host writes, PE reads, PE writes recorded so far
    void record(uint64_t epoch, uint64_t stamp, uint32_t unit, uint32_t slot, uint64_t row,
                uint64_t lineAddr, bool isWrite, uint32_t mi, uint32_t charged = 0, bool tail = false, uint32_t core = ~0u, bool holds = true);   // (1.12.153): charged = the latency the access was priced at (0: bootstrap); (1.12.181): tail = issued in a co-sim MPI rank's post-ROI tail; (1.12.189): core = the core that issued it, holds = it waits for the access (not a writeback)

    /* The service latency (core cycles, device time including queueing) that
     * interface `mi` charges in epoch `curEpoch`: the mean measured by
     * replaying epoch curEpoch-1 (replayed on demand, once). 0 = not yet
     * measurable (first epoch, or the interface had no access in the previous
     * epoch): the caller keeps its analytical service. */
    uint32_t serviceLatency(uint32_t mi, uint64_t curEpoch, bool write = false, bool pf = false, bool pum = false);   // (1.12.189): write = a store's price (its interface's writes); (1.14.19): pum = the PuM wait price

    /* 1.12.17: the exec-method message-passing mode (thread-MPI: every rank a
     * thread of one process). The global phase clock keeps advancing while
     * ranks sit parked in their MPI waits, so stamping on it replayed mostly
     * dead time (317 M DRAM cycles inside a ~6 M ROI). In this
     * mode a record is stamped on the recording core's ROI-relative cycle --
     * the axis the thread-MPI NoC pricing uses -- and keyed by that stamp's
     * epoch; an epoch is replayed only by foldByCut, at the phase barrier, once
     * the consistent cut (the minimum ROI-relative cycle over the active cores)
     * has passed its end; never on an access path. Set at construction from
     * the same environment test as PEMemoryInterface::mpiThreadDetPricing(). */
    bool cutMode() const { return cutMode_; }
    void foldByCut(uint64_t cut, uint64_t epochLen);
    /* The service latency interface `mi` charges for an access in epoch
     * `epoch` (cut mode): the value folded for epoch - lag, carried over the
     * epochs in which `mi` had no access; 0 = nothing folded yet (the caller
     * keeps its analytical service). */
    /* (1.14.27) simulation.det_closed_loop: what one unit's bank does, in device cycles: serve = the spacing of its completions while the next
     * request was already there, idle = the latency of a request that found nothing before it, both over the requests no all-bank refresh
     * touched; rfc, refi = that refresh (0: none). False: nothing measured yet. */
    bool serveOf(uint32_t unit, double& serve, double& idle, double& rfc, double& refi);
    /* the same for the unit's writes: serve = the spacing of two writes served one behind the other; the unit's channel, the controller's write queue
     * per channel and the marks at which writes start and stop going ahead of reads (requests). False: this memory has no such queue. */
    bool serveWr(uint32_t unit, double& serve, uint32_t& ch, double& cap, double& hi, double& lo);
    /* (1.14.27) simulation.det_closed_loop, a single-process run: this controller runs inside the network's closed loop. An access of the loop (setNet with
     * join) has no release time of its own: it waits here until the loop has delivered its request (joinArrive), and its end (a read) or its acceptance into
     * the write queue (a store) goes back to the loop (joinRun). Times are device cycles on the records' axis. The loop moves the clock; the records of the
     * other accesses are fed before it runs, and the clock follows them only up to the loop's time (joinAdvance). */
    struct JoinDone { uint32_t core; uint64_t seq; double at; };
    static uint64_t joinSeq();                                             // the thread's last record: its number if it waits for the loop, else 0
    bool joinOn() const { return joinSeen_; }
    bool joinArrive(uint32_t core, uint64_t seq, double at);                // false: no such record
    void joinRun(double until, std::vector<JoinDone>& out);                 // to `until`, or to the first access of the loop that ends before it
    void joinAdvance(double until);
    void joinFeedAll();                                                    // the end of the run: every record that waits for its epoch is fed
    static void endNet();
    /* (1.14.27) simulation.det_closed_loop, MPI ranks as threads: the network is a stage of this replay's closed loop. A remote access leaves its core
     * as any other (clRelease); its request then crosses the network, the controller gets it when it is delivered, and the access is done when its reply
     * is. What it took, both legs included, less what it was charged, both legs included, goes to its core's balance like every other access. */
    struct NetLeg { uint32_t src = 0, dst = 0, tagReq = 0, tagResp = 0, lq = 0, lr = 0; uint8_t ctrl = 0, rctrl = 0, rmsg = 0; };   // lq, lr: the legs as charged; rmsg: the reply is a packet
    struct NetEnd { uint64_t id; bool reply; double at; };
    static void setStage(const NetLeg* l);   // the thread's next record crosses the network; nullptr: none does
    static bool stageTaken();                // the thread's last record does
    void setNetwork(std::function<void(uint64_t, bool, uint32_t, uint32_t, bool, uint32_t, double)> send,
                    std::function<double(double, std::vector<NetEnd>&)> run) { netSend_ = std::move(send); netRun_ = std::move(run); }
    bool closedLoopOn() const { return clOn(); }
    static void setNet(bool on, bool join = false);   // (1.14.27): the thread's next records are charged by the closed-loop network replay: not reconciled here
    uint32_t cutPrice(uint32_t sl, uint64_t epoch, uint64_t lag);
    uint32_t serviceLatencyCut(uint32_t mi, uint64_t epoch, uint64_t lag, bool write = false, bool pf = false);   // (1.12.189): write = a store's price

    /* (1.12.145, the multi-core latency gap) the replay's own epoch length in phases,
     * simulation.dram_epoch_cycles turned into whole phases, or simulation.dram_epoch_phases when set
     * (handed over as PIMID_DRAM_EPOCH_PHASES; default kDramEpochPhases),
     * separate from the NoC's det_epoch_phases. It was det_epoch_phases (4 phases = 40 000 cycles): a
     * price two such epochs old let the cores of a loaded controller issue in bursts the controller took
     * several epochs to serve. The read lag stays two epochs (kDramReadLagEpochs). */
    static constexpr uint32_t kDramEpochPhases = 1;
    static constexpr uint64_t kDramReadLagEpochs = 2;
    /* (1.12.153, the message-passing and device latency gap) the price is the request-weighted
     * mean latency over the epoch read (final, or in flight with its unfinished requests at their age) and the
     * kDramPriceWindow - 1 finalized epochs before it, simulation.dram_price_window (handed over as
     * PIMID_DRAM_PRICE_WINDOW; 1 = the epoch read alone, as before). A price read two epochs back from a single
     * epoch let a bursty load lock into a limit cycle of period two lags: a burst epoch priced at the quiet one
     * before it, the quiet epoch after it at the burst (device spmv_csr OpenMP: charged / measured 0.32). */
    static constexpr uint32_t kDramPriceWindow = 8;
    static uint32_t priceWindow() {
        static const uint32_t w = [] {
            const char* v = getenv("PIMID_DRAM_PRICE_WINDOW");
            const int n = v ? atoi(v) : 0;
            return n > 0 ? (uint32_t)n : kDramPriceWindow;
        }();
        return w;
    }
    /* 1.12.189: each epoch of the price window weighs its mean latency by its request count, and
     * a read and a write are priced apart, each from its interface's requests of its own kind (a slot per interface
     * and kind, priceSlot). The reconciliation corrects what the price misses; of the windows measured against what
     * the closed-loop replay then measured (count^2 over every request, count over every request, count over the
     * reads), the reads alone by count erred least on reads (host 269 / 314 / 324 cycles mean |measured - charged|,
     * device 11.4 / 12.6 / 12.4), and a store priced at the read window was over-charged 6x (29.5 vs 5.1 cycles). */
    /* A read that is a line of a block transfer (scratchpad DMA, message engine) queues behind the lines before it, a single read does not: a
     * price for each. At one price for both, an element beside its own data paid for its single reads the transfers' queueing, and got it back
     * only from later charges. */
    static constexpr uint32_t kPriceKinds = 5;   // (1.12.189): a read a core waits for, a write, a prefetch's read; (1.14.19): a PuM operation's extra wait; a block transfer's read
    static uint32_t priceSlot(uint32_t mi, bool write, bool pf = false, bool pum = false, bool line = false) { return kPriceKinds * mi + (pum ? 3 : (pf ? 2 : (write ? 1 : (line ? 4 : 0)))); }
    static uint32_t epochPhases() {
        static const uint32_t e = [] {
            const char* v = getenv("PIMID_DRAM_EPOCH_PHASES");
            const int n = v ? atoi(v) : 0;
            return n > 0 ? (uint32_t)n : kDramEpochPhases;
        }();
        return e;
    }
    void initStats(AggregateStat* parentStat);
    /* 1.11.98: open the statistics window at roi_begin, where the
     * traffic counters are rebased (1.11.90). Everything recorded so far is
     * pre-ROI and is replayed now (the bank state carries on); every exported
     * counter then reports the ROI only, like every other counter in the dump.
     * Called at each rebase; the last one opens the window. */
    void markRoi();
    /* (1.14.27) pim.relay: one transfer of the relay in a rank's buffer chip: bursts column accesses of one bank of every chip of
     * the rank, in lock step, from column col of row on; or (state) bursts that read no bank and take the rank's data wires only.
     * at, first, end: memory clocks after the region's begin: the earliest start, the first request sent to the controller, the last
     * data on the rank's wires. done runs under the replay's lock. */
    struct RelayTrain {
        uint64_t at = 0;
        uint32_t ch = 0, rank = 0, bank = 0;   // bank: the bank's place in its chip (bank group x banks per group + bank)
        uint64_t row = 0;
        uint32_t col = 0, bursts = 0;
        bool wr = false, state = false;
        uint32_t lane = ~0u;                   // transfers of one lane go one after the other: each starts when the last one has ended
        std::function<void(uint64_t, uint64_t)> done;
    };
    bool relayOn() const { return relayOn_; }
    void relayPush(const RelayTrain& t);
    uint64_t relayNow() const { return curTick_ > roiTick0_ ? curTick_ - roiTick0_ : 0; }   // the replay's clock, in memory clocks after the region's begin
    /* what the relay plans with: the part's column timing in memory clocks, the bytes one column access of one chip moves, the column
     * accesses and rows of a bank, and the memory clocks per element cycle */
    struct RelayPart { uint32_t rcd, cl, cwl, bl, ccdl, ccds, ccdlw, colBytes, rowCols; uint64_t rows; double perCycle, nsPerClock; };
    bool relayPart(RelayPart& p);
    /* the region's cold start (simulation.roi_start: cold): the next markRoi closes every bank (untimed precharge-all
     * commands) once the requests made before the region are served */
    void setColdStart(bool on) { coldStart_ = on; }
    /* Write the ROI-window counters (current totals minus the roi_begin
     * snapshot); called before every statistics dump. */
    void finalize();
    /* (1.12.189) the closed-loop replay and the reconciliation. The bound phase charges each access an estimate (the price
     * window below; before the first replayed epoch the analytical service). The replay then times the access as the
     * core issues it: a core's accesses reach the controller in the core's order, at the core's stamp plus its
     * unapplied shift (the sum of measured - charged of its completed accesses, less what was applied to its clock),
     * and no sooner than the core can issue them: a core that waits for each access (ALU, in-order) has one in
     * flight, an out-of-order core as many as its record's miss-handling capacity (Core::memMissCapacity). Each
     * completed access the core waited for (a read, a store that holds the core; not a writeback) adds measured -
     * charged to the core's balance, divided by the core's overlap in that epoch for an out-of-order core (the sum of
     * the charges over the length of the union of the charged intervals). At the phase barrier, after the folds,
     * reconcileAtBarrier applies the whole cycles of a positive balance to every core canTake(core) accepts
     * (Core::addDelay); a negative balance (charged more than measured) is refunded: it lowers the core's next
     * charges (chargeLast), never below zero. */
    void reconcileAtBarrier(const std::function<bool(uint32_t)>& canTake, bool whole = false);   // whole (1.14.59): an element's delay moves all it waits for (Core::settleDelay)
    /* (1.14.72) simulation.ooo_replay: core: see one_line.h */
    bool lineRun() const;                                                                      // this run can use it, and nothing has stopped it
    bool lineActive(uint32_t core);
    bool lineEnd(uint32_t core, double& move);
    void lineNetDone(uint32_t core, uint64_t tag, double meas, double chg);
    void lineDelayed(uint32_t core, uint32_t d, uint64_t now, bool whole);
    /* 1.12.189: the core enters a message-passing operation: its balance is applied now, from its
     * own thread, so the clock its partners see carries it -- a positive balance as a delay, an over-charge (a
     * negative balance) as a rewind of at most maxRewind cycles (the caller bounds it by the core's last
     * synchronisation and the replay's cut). Returns the cycles applied (negative: rewound). */
    int64_t reconcileCore(uint32_t core, uint64_t maxRewind);
    /* 1.12.189: the run's end: markRunEnd when the run time is taken (what was applied to each
     * core so far is in it); settleFinal replays what is pending and drains the controller (finalize's first steps);
     * owedEnd(core) is then the core's balance the run time did not see, which extends its end. finalize re-arms the
     * replay's close when the run time was raised (the drain keeps its periodic snapshots for that). */
    void markRunEnd();
    void settleFinal();
    double owedEnd(uint32_t core, bool both = false);
    void noteWait(uint32_t core, uint64_t cycles) { if (waitTot_ && core < kRecCores) waitTot_[core].fetch_add(cycles, std::memory_order_relaxed); }   // the core waited that long for another
    bool heldEnd(uint32_t core, uint64_t end, double& out);   // (1.12.189): a core's end by its last ROI access it waited for
    /* (1.12.189) the charge of the access this thread recorded last: `lat` (the replay's price, or with boot the
     * analytical service's, which the record then carries), less the refund the core has available; unchanged when
     * the access was not recorded; a refund leaves at least `floor`. lastRecorded: the access was recorded. */
    uint32_t chargeLast(uint32_t lat, bool boot, uint32_t floor = 0);
    bool lastRecorded() const;
    /* 1.12.216 AT THE RENDEZVOUS (thread-MPI ranks on device PEs; the plugin decides every settlement at a phase
     * barrier, see its "settle at the rendezvous" section). A rank at a rendezvous (a barrier arrival, a send, a
     * receive) takes a mark (settleMark): its place in its own program order -- a core's records, the delays and rewinds
     * applied to it and its marks are numbered in one sequence -- and the latest stamp it has recorded in the ROI, at
     * least its clock. balanceAt is the core's balance from everything before a mark: its accesses' measured -
     * charged, the refunds its charges took, less the delays and rewinds applied to it (both signs); openBefore: one of
     * its accesses before the mark has not completed. settleApply books the whole cycles applied to the core's clock at
     * the rendezvous (a delay; a rewind when negative); what it leaves of an over-charge is refunded from the core's next
     * charges, as at a phase barrier. settlePrune folds the entries before `below` once no mark before it is still to
     * be settled. settles: the core's accesses are timed by this closed loop (from then on, see setRealTime).
     * THE CONTROLLER'S CLOCK ON THE RANKS' REAL TIME (setRealTime): every record is fed to its core's queue as soon as
     * it exists (an epoch is still folded, for the prices, when the cut passes it), and the controller runs only as
     * far as the plugin lets it: settleNext runs it, no further than `until` (on the stamps' axis), until one of the
     * sets (cores and their marks) has no access open before its marks, or one more of their cores has none, and returns
     * the sets complete then (ran: it ran; step: a core of a set has no access open before its mark any more); runTo runs it to `until`. A settling core's access released behind the controller's clock all the same
     * makes the core wait: the wait is added to what the access measured for the core's balance (not to the prices).
     * shiftOf: the shift the core's next access is released at past its stamp (its balance not applied yet). */
    struct SetMark { uint64_t seq = 0, maxS = 0; };
    SetMark settleMark(uint32_t core, uint64_t clock);
    void settleOrigin(uint32_t core);   // the core's ROI starts on its own clock: the stamps it recorded before are not ROI stamps
    void noteCloseCandidate(uint64_t roiRelCycles);   // (1.12.225): a co-sim rank reached its closing barrier at this ROI-relative device cycle (a lower bound of the ROI end)
    bool settles(uint32_t core);
    void setRealTime(bool on);
    std::vector<size_t> settleNext(const std::vector<std::vector<std::pair<uint32_t, uint64_t>>>& sets, uint64_t until, bool& ran, bool& step);
    void runTo(uint64_t until);
    /* (1.14.27) the network stage (simulation.det_closed_loop, ranks as threads): the blocking PEs whose bound on the controller's clock follows their
     * balance while it runs (core, its clock on the stamps' axis). Taken once, before the stretch, the bound stood while the stretch's completions gave a
     * rank back what it had been charged too much; its next access then came thousands of cycles behind the controller's clock and waited for it. A PE
     * with an access open bounds nothing: its next one goes after that one ends. Empty: the caller's bound alone. */
    void setClocks(const std::vector<std::pair<uint32_t, uint64_t>>& v);
    bool followsBalance() const;
    double balanceAt(uint32_t core, uint64_t seq);
    void delaysPaid(const std::function<void(uint32_t, int64_t)>& f);   // per core: the delays applied so far
    /* (1.14.0) the settlement diagnostic (PIMID_SETTLE_DIAG): the measured latency of the accesses the core waited for,
     * before sequence number seq, since the ROI (the replay's cycles, as balanceAt's) */
    double measuredBefore(uint32_t core, uint64_t seq);
    void setMeasuredLedger(bool on) { ledMOn_ = on; }
    bool openBefore(uint32_t core, uint64_t seq);
    double shiftOf(uint32_t core);
    uint64_t clockCycles();   // the controller's clock on the stamps' axis
    void settleApply(uint32_t core, int64_t adj);
    void settlePrune(uint32_t core, uint64_t below);
    void settleStats(uint64_t& calls, uint64_t& ticks, double& delayed, double& rewound, uint64_t& lateN, double& late) const;

    bool available() const { return sys_ != nullptr; }
    double dramTicksPerCoreCycle() const { return ticksPerCycle_; }

    /* (1.14.19) The PuM command model's side of the replay.  A PuM operation
     * is one replay record: recordPum queues it at the caller's stamp and
     * epoch next to the ordinary records, and replayEpoch releases it in stamp
     * order.  (1.14.19) A record whose epoch the cut has already folded is fed
     * alone at the controller's clock instead, its charge and interval counted
     * in the epoch it is moved to.  The record then waits in a per-bank PuM
     * queue, never in a channel door: the bank's earlier accepted requests
     * complete first, later requests to that bank are held in a per-bank queue
     * (not at the door, so other banks of the channel proceed), and the
     * primitive itself raises the bank node's command-ready clocks in the
     * replayed Ramulator controller (pimid_pum_try).  The activation window and
     * tRRD live in that controller (see generic_dram_controller.cpp), so no
     * second timeline is kept here.  Nothing in the calling PE's phase
     * ticks this replay. */
    void pumConfigure(uint32_t nFAW, uint32_t nRRD, double tckNs);
    void recordPum(uint64_t epoch, uint64_t stamp, uint32_t unit, uint32_t slot, uint64_t row,
                   uint64_t lineAddr, uint32_t srcUnit, uint32_t srcSlot, uint64_t srcRow, uint64_t srcLine,
                   uint32_t srcBUnit, uint32_t srcBSlot, uint64_t srcBRow, uint64_t srcBLine,
                   uint32_t mi, uint32_t core, uint32_t chg, int mode,
                   const std::vector<pimid::PumPhase>& phases,
                   bool spanSet = false, uint32_t spanLo = 0, uint32_t spanHi = 0);
    /* (1.14.19) a debug check: the subarray a row falls in, and a count of
     * operations whose operands did not all fall in one subarray. */
    uint32_t pumSubarrayOfRow(uint64_t row) const;
    void notePumOperandSpan();
    /* the interface's measured PuM wait of the epoch below `epoch`: the mean
     * of (completion - charged) over its PuM records (core cycles, 0 before
     * the first).  The calling PE adds it to the operation's uncontended
     * command time, as an ordinary access is priced from the previous epoch. */
    uint32_t pumWaitPrice(uint32_t mi, uint64_t epoch);
    double pumTckNs() const { return pumTckNs_; }
    uint64_t pumClock();
    std::string pumWindowName();
    /* the per-run PuM totals (all under the replay's lock) */
    void pumStats(uint64_t& ops, uint64_t& tokens, uint64_t& tfawWaits, uint64_t& bankWaits,
                  uint64_t& trrdWaits, uint64_t& refreshWaits, uint64_t& pdWaits, uint64_t& preWaits,
                  double& tfawWaitNs, double& bankWaitNs, double& trrdWaitNs,
                  double& refreshWaitNs, double& pdWaitNs, double& preWaitNs, uint64_t& measCycles,
                  uint64_t& chgCycles, uint64_t& lateN, uint64_t& lateT,
                  uint64_t& pdEntries, uint64_t& pdExits, uint64_t& spanCycles);
    /* (1.14.19) the late-record counts alone, for a run without a PuM record
     * (a debug-checks line; the ordinary replay's lateN_/lateT_) */
    void pumLateStats(uint64_t& lateN, uint64_t& lateT) const {
        lateN = lateN_; lateT = lateT_;
    }
    bool pumCheckFailed() const { return pumCheckFailed_; }

  private:
    struct Rec { uint64_t stamp; uint64_t addr; uint32_t mi; uint8_t wr; uint32_t ch; uint8_t shadow = 0; uint32_t grp = 0;
                 uint32_t src = ~0u, chg = 0; uint8_t tail = 0; uint32_t core = ~0u, ref = 0; int32_t dly = 0; uint8_t hold = 0, boot = 0; float refT = 0.0f; int64_t ref1024 = 0; uint64_t tag = 0; /* (1.14.72): its number at its element + 1 */ uint8_t ife = 0; /* an instruction fetch */ uint32_t dmab = 0; uint8_t line = 0; /* a block transfer's line, also where dmab is cleared (join) */ uint8_t pf = 0; uint32_t pfTag = 0;   /* pf: issued by a host core's L2 prefetcher (no core waits for it); pfTag: its reconciliation tag (0: none) */ uint8_t sync = 0; uint64_t seq = 0; uint8_t rep = 0; int64_t repDlyAt = 0; uint32_t fence = 0; uint32_t pum = 0; uint32_t unit = ~0u; uint8_t net = 0, join = 0; uint64_t ns = 0; /* (1.14.27) the access's number in the network stage (0: none) */ uint8_t depOn = 0; uint64_t dep = 0; float depGap = -1.0f, depSlack = 0.0f; /* (1.14.27) see loadNeeds: the miss its address came from (0: none), the time from that miss's reply to this access, the part of the charged time between them that is no work on the address */ };   /* (1.14.27) join: see joinArrive; unit: the target bank's unit (a PE record); pum: the PuM record's id (0: an ordinary access), see recordPum */   // rep: a REP string's line access, repDlyAt: the delays its core had received when it was recorded (REP throttle only; see setRepThrottle)   // (1.12.216): seq = its place in its core's sequence (settleMark)   // (1.12.189): sync = the core's first record after a synchronization   // (1.12.189): dmab = the DMA transfer the line belongs to (0: none)   // (1.12.189): core = the core that issued it, ref = the refund its charge took (refT: in the core's time, ref / its overlap), dly = the delay applied to the core before it, hold = the core waits for it, boot = charged by the analytical service; (1.12.181): tail = issued in a co-sim MPI rank's post-ROI tail (outside)   // (1.12.153): src = the host core of a thread-MPI host record (~0u otherwise); chg = the latency charged   // 1.12.18 (drain the lag): ch = the controller channel; shadow = a host lock-step copy past chip 0, grp = its host request
    struct Inflight { uint32_t remaining; uint64_t issueTick; uint32_t mi; bool wr; bool out; uint64_t epoch; uint32_t grp = 0; uint32_t chg = 0; uint32_t core = ~0u; bool hold = false, boot = false, gated = false; uint32_t ref = 0; bool posted = false; uint32_t dmab = 0; bool line = false; bool pfg = false; uint32_t pfTag = 0; uint64_t bank = ~0ull;   /* pfg: a prefetch counted in its core's superqueue */ bool accp = false; bool pfr = false; uint64_t seq = 0, late = 0; uint32_t fence = 0; uint32_t unit = ~0u; bool net = false, join = false; uint64_t ns = 0; bool own = false, ife = false; uint64_t tag = 0; int64_t ref1024 = 0; /* (1.14.72): own: its element's record holds it */ };   // (1.14.27): unit, net; (1.12.216): seq, late, as its record's   // (1.12.189): pfr = a prefetch's request; accp = priced at its acceptance   // (1.12.189): core, hold, boot, ref, posted (its latency noted at acceptance); gated = counted in its core's in-flight accesses; (1.12.153): chg   // (1.12.145): issueTick = the tick the request reached the controller's door   // 1.12.18: out = stamped after the ROI end; grp
    /* 1.12.18 (drain the lag): a record that finds
     * its controller queue full waits at that queue's door (FIFO per channel
     * and direction) and enters the instant the controller can take it; an
     * epoch's requests stay in flight across the epoch boundary, and its
     * measured service latency is final when its last request completes. */
    struct Waiting { Rec r; uint64_t epoch; uint64_t target; bool out; uint32_t b; uint64_t id; uint64_t feed = 0; bool gated = false; bool pfg = false; uint64_t late = 0; uint64_t queued = 0; uint64_t doorAt = 0; bool behindHost = false;
        bool line = false, ife = false; double cyc = 0.0; };   // (1.14.72): line: its element's record holds it; cyc: its arrival, in cycles of the region
      // doorAt, behindHost: (1.14.26) joined a door with a host request ahead, at this tick   // queued: the tick it reached its core's queue (REP throttle only)   // (1.12.216): late = released behind the controller's clock by (ticks; see clRelease)   // (1.12.145): feed = the tick the record reached the door
    /* (1.12.189): per core, an epoch's accesses it waits for: the sum of their charges and the length of the union of their
     * charged intervals [stamp, stamp + charge] on the core's clock (their overlap) */
    struct RecAcc { double chg = 0.0, uni = 0.0; bool host = false; double rs = 0.0, re = 0.0; bool ropen = false; };   // (1.12.216): rs, re = the interval still open (an epoch fed in parts)
    static double uniOf(const RecAcc& a) { return a.uni + (a.ropen ? a.re - a.rs : 0.0); }
    struct EpochAcc { std::vector<uint64_t> sum, cnt; uint64_t pend = 0; bool fed = false; std::map<uint32_t, RecAcc> rec; };
    /* (1.14.27) the network stage: the accesses that cross the network, from their record to their end */
    struct NetAcc { NetLeg l; Waiting w; uint64_t rel = 0; bool posted = false; };
    std::unordered_map<uint64_t, NetAcc> netAcc_; std::multimap<uint64_t, uint64_t> netFix_;   // netFix_: ends without a reply packet, at their tick
    uint64_t netId_ = 0, netOut_ = 0, netNext_ = ~0ull, netN_ = 0; double netReqT_ = 0.0, netRepT_ = 0.0;   // in a leg now; the network's next event (tick)
    std::vector<NetEnd> netEnds_;
    std::function<void(uint64_t, bool, uint32_t, uint32_t, bool, uint32_t, double)> netSend_;
    std::function<double(double, std::vector<NetEnd>&)> netRun_;
    double devOf(uint64_t tick) const { return (double)(tick - std::min(tick, roiTick0_)) / ticksPerCycle_; }
    void netRequest(const Waiting& w);
    void netReply(uint64_t ns, uint64_t tick, bool posted);
    void netDone(uint64_t ns);
    void netStep();
    std::map<uint32_t, std::deque<Waiting>> doors_;
    std::map<uint32_t, uint64_t> doorHost_;                 // (1.14.26): host requests waiting at each door (a count for the report, no timing)
    uint64_t peBehindHost_ = 0, peBehindHostClk_ = 0;       // (1.14.26): PE requests that joined a door behind a host request, and their ticks there
    uint64_t waitingN_ = 0, nextId_ = 0;
    std::map<uint64_t, EpochAcc> acc_;
    std::set<uint64_t> fedEp_;   // the epochs of acc_ whose fed is set (the newest fed epoch at or before r: one lookup)
    /* (1.12.189): the closed-loop replay and the reconciliation, see reconcileAtBarrier */
    struct CoreCL {
        bool on = false, ooo = false, host = false;
        bool dev = false;                     // (1.14.66): a device element: marked as one, or its waited-for accesses come from the device's interface
        bool spread() const { return ooo && dev && ovC > 1.0; }   // (1.14.66): refSetShare
        bool net = false;                     // (1.14.27): its clock is settled by the closed-loop network replay
        bool dmaNet = false;                  // (1.14.27): the open transfer is charged by the closed-loop network replay
        uint32_t cap = 1, out = 0;            // miss-handling capacity; its accesses in flight (holding)
        uint32_t id = ~0u;                    // the core
        uint32_t sqCap = 0, pfOut = 0;        // its L2 superqueue (0: no L2 prefetcher); its prefetches in flight
        std::deque<Waiting> fifo;             // its records not released yet, in its order
        double diff = 0.0;                    // sum of (measured - charged) / overlap of its completed accesses
        double refSeen = 0.0, dlySeen = 0.0;  // refunds / delays carried by its records released so far
        int64_t dlyTot = 0, pendDly = 0;      // delays applied (rewinds negative); applied and not carried by a record yet
        int64_t dlyAtEnd = 0, usedAtEnd = 0;  // (1.12.189): delays and refunds (1/1024 cycles) applied when the run time was taken
        double ovC = 1.0;                     // its latest overlap (an out-of-order core; 1 otherwise): a refund's charge cycles per cycle of its time
        uint32_t dmaOpen = 0;                 // (1.12.189): the DMA transfer whose lines are in flight (0: none)
        uint64_t dmaComp = 0;                 //   its latest line completion (DRAM tick)
        double dmaChgEnd = 0.0, dmaTpc = 1.0; //   the latest charged end of its lines (tick), ticks per cycle of its interface
        uint64_t lastDoneT = 0;               // (1.12.189) a blocking core: the tick its last access (or DMA transfer) completed,
        double lastChgEndS = 0.0, pendChgEndS = 0.0;   // that access's charged end on its own clock, and the one in flight's
        double dmaT0 = 0.0; uint64_t dmaS0 = 0;        // (1.12.189) the DMA transfer's first line: its release tick, its stamp
        uint64_t roiDoneT = 0; double roiChgEndS = 0.0; int64_t pendAtEnd = 0;   // (1.12.189) the same for its last ROI access; delays not carried at the run end
        std::multiset<uint64_t> live;         // (1.12.216) the sequence numbers of its accesses it waits for, fed and not completed
        std::map<uint64_t, double> led;       // (1.12.216) its balance by sequence number (settleMark): what each event added
        double ledBase = 0.0; uint64_t ledCut = 0;   //   the entries folded (before ledCut)
        std::map<uint64_t, double> ledM;      // (1.14.0) the settlement diagnostic (measuredBefore): each waited-for access's
        double ledMBase = 0.0;                //   measured latency by sequence number, the folded entries in ledMBase
        uint64_t dmaSeq = 0;                  // (1.12.216) the open DMA transfer's latest line (its sequence number)
        bool rt = false;                      // (1.12.216) a settling core: an access released behind the clock makes it wait
        double repNeed = 0.0;                 // the delays it must have received, by the gate (REP throttle, clRelease)
        /* (1.14.27) load_order: dependence. depHeld: its loads that wait for the reply of an earlier miss, by that miss's
         * sequence number; depCe: the charged end (stamp axis) of its misses not completed; depEnd: of the latest completed
         * ones the tick and the charged end */
        bool depOn = false; std::multimap<uint64_t, Waiting> depHeld;
        std::map<uint64_t, double> depCe; std::map<uint64_t, std::pair<uint64_t, double>> depEnd;
        uint32_t fence = 0; double fenceT = 0.0;   // (1.13.2): a flush fence it waits for; the tick its writes were done
        DramOutUnion outUni;                  // (1.14.26): union of [completion - measured, completion] inside the ROI
        double capDropped = 0.0;              // (1.14.26): cycles dropped by the outstanding-time cap
        uint64_t capDropN = 0;                // (1.14.26): cap events on this core
        one_line::Line line;                                       // (1.14.72)
        uint32_t outI = 0, ifeQ = 0;                               // (1.14.72): of out, instruction fetches: they take no fill buffer; those in its queue
        uint64_t shut0 = 0;                                        // (1.14.72): every fill buffer has been taken since this tick (+ 1); looked at when its queue was, so one that is taken again in the tick it comes free counts as taken
        uint64_t toldWi = ~0ull, toldRuns = 0;                     // how far its record had been worked off when its queue was last looked at
        double lineOff = 0.0; bool lineAt = false;                 // the region's clock less the core's, for its accesses; known
    };
    std::map<uint32_t, CoreCL> cl_;
    std::vector<std::pair<uint32_t, uint64_t>> dynClk_; bool dynDirty_ = true; uint64_t dynAt_ = ~0ull;   // (1.14.27): see setClocks
    uint64_t dynBound_();
    /* (1.14.19) the PuM records' state.  PumJob is one operation's plan and
     * its place on the controller's timeline; pumRecs_ holds the plans the
     * records name, pumJobs_ the per-bank queues (ordered by bank, then by the
     * records' stamp order), pumAfter_ the later ordinary records held off a
     * bank that a PuM operation owns.  pumOut_ counts each bank's accepted
     * ordinary requests that have not completed: a primitive waits for them.
     * All three are PIMID-side structures because Ramulator has no state for
     * a PuM command or for a request held behind one. */
    /* (1.14.19) the wait causes, in the controller's PumWaitCause order; the
     * replay books each waiting tick to the cause that ends last.  A
     * power-down exit is its own cause, separate from a refresh. */
    enum : uint32_t {
        kPumWaitNone = 0, kPumWaitRefresh = 1, kPumWaitPd = 2, kPumWaitPre = 3,
        kPumWaitBank = 4, kPumWaitTrrd = 5, kPumWaitWindow = 6, kPumWaitCauses = 7
    };
    struct PumJob {
        uint64_t id = 0, stamp = 0, target = 0, epoch = 0, key = 0, addr = 0;
        uint64_t bankKey = 0;       // (1.14.19) bank key for span checks under parallel
        uint32_t sub = 0, srcSub = 0;
        uint32_t subLo = 0, subHi = 0;   // (1.14.19) inclusive subarray span on bankKey
        bool hasLisa = false;
        bool active = false;        // (1.14.19) true once this job has started its first primitive
        uint64_t enqOrder = 0;      // (1.14.19) enqueue sequence for overlapping-span turn order
        uint32_t mi = 0, core = ~0u, chg = 0, mode = 0, unit = 0;
        bool out = false, hold = true;
        uint64_t seq = 0, late = 0;   // (1.14.19) released behind the clock, DRAM ticks
        std::vector<pimid::PumPhase> phases;
        size_t ph = 0;
        uint64_t left = 0;
        bool inPrim = false;
        uint64_t primStart = 0, primEnd = 0, dur = 0, headFrom = 0;
        uint64_t prim0 = 0;   // (1.14.19) the first primitive's start tick
        bool prim0Set = false;
        uint64_t waitTicks[kPumWaitCauses] = {};
        uint32_t waitN[kPumWaitCauses] = {};
        uint32_t waitMask = 0;   // (1.14.19) causes this primitive has already counted; bits 7/8: the bank-wait and no-start debug prints
    };
    bool pumCell_ = false;
    bool pumCfg_ = false;
    double pumTckNs_ = 0.0;
    /* (1.14.19) pim.pe.pum.subarrays: false = the bank is the unit of PuM
     * occupancy (occupancy key = pumKeyOf), true = the subarray is (the bank
     * key combined with the subarray index; a part with per-subarray
     * row-address latches). */
    bool pumParallel_ = false;
    uint32_t pumSubarrays_ = 1;
    uint32_t pumRowsPerSub_ = 1;
    uint64_t pumNextId_ = 1;
    uint64_t pumEnqSeq_ = 0;
    std::map<uint64_t, PumJob> pumRecs_;                    // record id -> plan
    std::map<uint64_t, std::deque<PumJob>> pumJobs_;        // occupancy key -> operations waiting for it
    std::map<uint64_t, uint32_t> pumSpanCnt_;               // (1.14.19) parallel: occupancy key -> active/queued span count
    std::map<uint64_t, std::deque<Waiting>> pumAfter_;      // occupancy key -> ordinary records that arrived after a PuM operation
    std::map<uint64_t, uint32_t> pumOut_;                   // occupancy key -> ordinary requests accepted, not complete
    uint64_t pumOps_ = 0, pumTokens_ = 0, pumTfawWaits_ = 0, pumBankWaits_ = 0;
    uint64_t pumTrrdWaits_ = 0, pumRefreshWaits_ = 0, pumPdWaits_ = 0, pumPreWaits_ = 0;
    double pumTfawWaitTicks_ = 0.0, pumBankWaitTicks_ = 0.0, pumTrrdWaitTicks_ = 0.0;
    double pumRefreshWaitTicks_ = 0.0, pumPdWaitTicks_ = 0.0, pumPreWaitTicks_ = 0.0;
    uint64_t pumMeasCycles_ = 0, pumChgCycles_ = 0;
    uint64_t pumFirstRel_ = 0, pumLastDone_ = 0;   // (1.14.19) the PuM span's ends, DRAM ticks
    bool pumSpanSet_ = false;
    bool pumFinalSaid_ = false;
    /* (1.14.19) the debug checks' one-replay/one-finalize assertion: every
     * epoch the cut replays and every epoch whose price is finalized, once */
    std::set<uint64_t> dbgReplayed_, dbgFinalized_;
    uint64_t dbgReplayTwice_ = 0, dbgFinalTwice_ = 0;
    uint64_t pumOperandSpan_ = 0;   // (1.14.19) debug check: operands outside one subarray
    std::atomic<uint64_t> subRowWrap_{0}, subRowWrapRoi_{0};   // (1.14.19) debug check: unit-local rows >= rows per subarray wrapped by SUBARRAY fold
    bool pumCheckFailed_ = false;
    bool pumCheckFailSaid_ = false;
    uint64_t pumKeyOf(uint64_t addr) const;
    uint64_t pumOccOf(uint64_t addr) const;
    uint64_t pumOccKey(uint64_t bankKey, uint32_t sub) const;
    uint32_t pumRowOf(uint64_t addr) const;
    uint32_t pumSubarrayOf(uint64_t addr) const;
    void feedWaiting(Waiting& w);
    void pumEnqueue(const Waiting& w);
    void pumTick();
    void pumDone(std::map<uint64_t, std::deque<PumJob>>::iterator it);
    void pumFlush(uint64_t key);
    uint64_t pumHeldCount() const;

    std::multimap<std::pair<uint64_t, uint64_t>, Waiting> rel_;   // (tick, order) -> a released record, fed at that tick
    uint64_t relSeq_ = 0, clHeld_ = 0;
    static constexpr uint32_t kRecCores = 4096;
    std::unique_ptr<std::atomic<int64_t>[]> pool_, used_;   // per core: refund available (charge cycles); refunds taken (its time, 1/1024 cycles)
    /* (1.14.66) A refund must shorten the time of a core that waits for several accesses at once, so it lowers all of them alike:
     * each charge gives the share (what is owed) / (what the step before charged). Taking the whole charge of the next access,
     * then of the one after, saves such a core nothing while the others keep theirs. In-order cores and ALUs wait for one
     * access at a time: the whole charge, as before; the host's cores and message-passing runs (settled inside a step too) as well. A step without a charge keeps the last known sum. Under lock_. */
    struct RefSh { double share = 1.0, offer = 0.0, last = 0.0, rem = 0.0; };
    std::unique_ptr<RefSh[]> refSh_;
    void refSetShare(uint32_t c, bool spread) {   // at the barrier
        RefSh& r = refSh_[c];
        if (r.offer > 0.0) r.last = r.offer;
        r.offer = 0.0;
        r.share = (spread && r.last > 0.0) ? std::min(1.0, (double)pool_[c].load(std::memory_order_relaxed) / r.last) : 1.0;
    }
    uint32_t refTake(uint32_t c, int64_t most) {   // most: the charge that can be lowered
        const int64_t av = pool_[c].load(std::memory_order_relaxed);
        RefSh& r = refSh_[c]; r.offer += (double)most;
        if (r.share >= 1.0) return (uint32_t)std::min<int64_t>(av, most);
        const double w = (double)most * r.share + r.rem; const int64_t t = (int64_t)w; r.rem = w - (double)t;
        return (uint32_t)std::min<int64_t>(std::min<int64_t>(av, most), t);
    }
    std::unique_ptr<std::atomic<double>[]> ovA_;              // per core: ovC, for the refund at the access
    /* (1.14.37) per core: the cycles it waited for others so far (moved forward to a waker's or a lock's release), and that count at its last access of
     * the region it waited for: a wait after the access takes up its lateness (heldEnd) */
    std::unique_ptr<std::atomic<uint64_t>[]> waitTot_, waitAtRec_;
    std::unique_ptr<std::atomic<uint8_t>[]> syncP_;           // (1.12.189) per core: synchronized since its last record
    bool clOn() const;
    enum class LineFence { Open, Shut, Late };
    void lineOff(const char* why);
    LineFence lineFence(CoreCL& k, bool isHost);
    bool lineFull(const CoreCL& k) const;
    one_line::Release lineSend(CoreCL& k, uint64_t seq, uint64_t disp0, uint64_t stamp, one_line::Due* due);
    bool lineAdvance(CoreCL& k, uint64_t upTo, bool stopAtDram);
    void lineRelease(CoreCL& k);
    void linePoll();
    void serveLineWake();
    void lineFlushNet();
    void lineFlushWaiting();
    void lineHanded(const Rec& r);
    void lineTickTo(uint64_t tick, uint64_t epoch);
    void lineWorkOff();
  public:
    void lineFresh();   // the region's records begin
  private:
    std::set<std::pair<uint64_t, uint32_t>> lineWake_;         // an access of this core goes at this tick
    uint64_t epochLen_ = 0, lineCut_ = 0, lineEv_ = 0, lineSent_ = 0;        // the cut's epoch length; releases so far; accesses sent before it stopped
    double lineLeg_ = 0.0; bool linePolling_ = false, lineGone_ = false;   // the longest way to a memory
    CoreCL* clCore(uint32_t core);
    void clRelease(CoreCL& k);
    void clQueue(const Waiting& w, uint64_t tick);
    void serveRel();
    void recFeed(EpochAcc& acc, const std::vector<Rec>& recs);
    void recDone(std::map<uint64_t, EpochAcc>::iterator a, uint32_t core, uint32_t mi, bool wr, bool hold, bool out, bool boot,
                 uint64_t meas, uint32_t chg, uint64_t doneTick = 0, uint32_t dmab = 0, uint64_t seq = 0, bool net = false);   // (1.12.216): seq, the record's
    void ledAdd(CoreCL& k, uint64_t key, double v) { if (key < k.ledCut) k.ledBase += v; else k.led[key] += v; }   // (1.12.216)
    void ledMAdd(CoreCL& k, uint64_t key, double v) {   // (1.14.0) the settlement diagnostic's measured ledger
        if (!ledMOn_) return;
        if (key < k.ledCut) k.ledMBase += v; else k.ledM[key] += v;
    }
    void liveDone(uint32_t core, uint64_t seq);   // (1.12.216): an access its core waited for completed
    void feedAll(uint64_t below = ~0ull);         // (1.12.216): every pending record to its core's queue (setRealTime); (1.14.29): those stamped before `below` only
    std::unique_ptr<uint64_t[]> seqA_, maxS_;     // (1.12.216) per core: its sequence (settleMark), its latest ROI stamp recorded
    bool realTime_ = false;                       // (1.12.216): see setRealTime
    bool ledMOn_ = false;                         // (1.14.0): the measured ledger (setMeasuredLedger), off by default
    uint64_t setCalls_ = 0, setTicks_ = 0, lateN_ = 0, lateT_ = 0;   // (1.12.216): settleNext / runTo; ROI accesses a core issued behind the clock
    double setDelayed_ = 0.0, setRewound_ = 0.0;
    void recDmaClose(CoreCL& k);   // (1.12.189)
    uint64_t depHeldN_ = 0;        // (1.14.27): loads that waited for an earlier miss's reply
    void pfApply(uint32_t core, int64_t corr);   // consumed prefetches' settled waits into the consumer's balance (under lock_)
    double recDma_ = 0.0; uint64_t recDmaN_ = 0;
    struct RepThr {   // the REP throttle's report counters (under lock_)
        uint64_t late = 0, bars = 0, backlogMax = 0, backlogCore = 0, extraN = 0;
        double waitSum = 0.0, waitMax = 0.0, backlogSum = 0.0, extra = 0.0;
    } repThr_;
    void recSettle(EpochAcc& acc);
    void recReport();
    static constexpr uint64_t kRecHist = 65536;
    struct RecStat { uint64_t n = 0, absSum = 0, chg = 0, meas = 0; int64_t sum = 0; std::vector<uint64_t> hist; };
    RecStat recSt_[3][2];   // [device read, host read, device store that holds its PE][replay-priced, bootstrap] (since roi_begin)
    double recCredit_[3] = {0.0, 0.0, 0.0}, recOvChg_[2] = {0.0, 0.0}, recOvUni_[2] = {0.0, 0.0};
    uint64_t recApplied_ = 0, recDelays_ = 0, recBarriers_ = 0, recRefund_ = 0, recAppliedCls_[2] = {0, 0};
    uint64_t recCommDelay_ = 0, recCommRewind_ = 0, recComms_ = 0;   // (1.12.189): applied at message-passing entry
    bool capOn_ = false;                      // (1.14.26): simulation.dram_settlement_cap (none | outstanding)
    double capDropCycles_ = 0.0;              // (1.14.26): cycles dropped by the outstanding-time cap
    uint64_t capDropN_ = 0;                   // (1.14.26): cap events across all cores
    void capCore(uint32_t core, CoreCL& k);   // (1.14.26): bound an OOO core's balance by its outstanding union
    bool runEndMarked_ = false, keepHist_ = false, settled_ = false; uint64_t settleRun_ = 0;
    double clShiftSum_ = 0.0; uint64_t clShiftN_ = 0;
    /* the closed loop holds a core's records until it can issue them, so an epoch is final only when its last held
     * record completes: per interface, the mean of the requests that completed in the latest whole epoch of the
     * replay's own clock, the price when the epochs the window reads have no measured request of it yet */
    struct CompBin { uint64_t bin = ~0ull, sum = 0, cnt = 0; uint32_t last = 0; };
    std::vector<CompBin> compBin_;
    void compNote(uint32_t slot, uint64_t latCyc);
    Counter profRecReads_, profRecCycles_, profRecRefund_, profRecPending_;
    Counter profRecCharged_, profRecPendingMax_, profRoiTail_, profRoiDrain_;   // (1.12.189): for the checker
    uint64_t recChgSum_ = 0, lastRoiDone_ = 0, lastHeldDone_ = 0;   // (1.12.189): the ROI's last completion; of an access a core waited for
    bool acceptOne(Waiting& w);
    void serveDoors();
    void finalizeEpoch(uint64_t epoch);
    uint32_t partialMean(uint64_t e, uint32_t slot, uint64_t* nOut = nullptr);   // 1.12.18; (1.12.189): a price slot (priceSlot); nOut: the requests the mean is over
    /* (1.12.145): the partial mean of an epoch still in flight counts its unfinished
     * requests (in the controller or waiting at its door) at their age so far; cached per controller tick. */
    struct PartialCache { uint64_t tick = ~0ull; std::vector<uint64_t> sum, cnt; };
    std::map<uint64_t, PartialCache> pcache_;
    uint64_t partialAged_ = 0;                       // reads whose partial mean included unfinished requests

    uint64_t partial_ = 0;                           // 1.12.18: reads served a partial mean
    void drainAll();
    struct RelayRun { RelayTrain t; uint32_t sent = 0, left = 0; uint64_t first = 0, end = 0; };   // (1.14.27)
    bool relayOn_ = false;
    std::multimap<uint64_t, std::shared_ptr<RelayRun>> rlQ_;   // by the clock (of curTick_) it may start at
    uint64_t rlHeld_ = 0, rlTrains_ = 0, rlBursts_ = 0, rlLate_ = 0, rlUnserved_ = 0;
    uint32_t rlRdTail_ = 0, rlWrTail_ = 0;                     // the last data of a READ and of a WRITE, after the command
    bool rlReported_ = false;
    struct RelayLane { std::deque<std::shared_ptr<RelayRun>> q; bool busy = false; uint64_t free = 0; };
    std::vector<RelayLane> rlLane_;
    void relayTick();
    void relayEnd(const std::shared_ptr<RelayRun>& r, uint64_t tick);
    void relayProbe();
    uint64_t relayAddr(const RelayTrain& t, uint32_t burst) const;
    uint64_t doorRecs_ = 0, doorTicks_ = 0, doorMax_ = 0; bool doorReported_ = false;
    /* 1.12.18: one record at a composed Ramulator address */
    void recordAddr(uint64_t epoch, uint64_t stamp, uint64_t addr, uint32_t ch, bool isWrite, uint32_t mi, uint8_t shadow = 0, uint32_t grp = 0);
    uint64_t recTot_[4] = {0, 0, 0, 0};   // (1.14.26): requests recorded so far: host reads, host writes, PE reads, PE writes
    /* mpiHost_: the replay of a thread-MPI run (cut mode). Its host records are stamped on the ROI-relative phase
     * grid (hostAccess), so they never fall behind the replay clock, and a host read takes epoch k - lag like every
     * cut-mode read. */
    bool mpiHost_ = false;
    std::map<uint64_t, std::vector<uint64_t>> winSum_, winCnt_;   // (1.12.153): finalized epochs' sums and counts (cut mode) for the price window
    std::vector<Counter*> miPriced_, miChgLat_;                     // (1.12.153): bound charged-latency counters
    std::vector<uint64_t> outPriced_, outChgLat_, outPricedApplied_, outChgLatApplied_;
    bool isHostMi(uint32_t mi) const { return mi >= hostMi0_ && mi < hostMi0_ + hostMis_; }
    bool hostOnly_ = false;
    bool devRequesters_ = false;   // (1.12.147): see setDeviceRequesters
    uint32_t hostMi0_ = ~0u, hostMis_ = 0;     // host interfaces [hostMi0_, hostMi0_ + hostMis_)
    std::vector<double> miTicksPerCycle_;     // DRAM ticks per cycle of each interface's own clock
    std::function<void(uint64_t, uint32_t&, uint32_t&, uint64_t&, uint64_t&)> hostTarget_;
    std::shared_ptr<pimid_hostmap::Layout> hostMap_;   // (1.14.26) hostOnly with a PimidHost* map: its layout (a record's channel)
    bool hostRoBaRaCoCh_ = false;             // hostOnly: the YAML maps RoBaRaCoCh (channel = low bits above the column access)

    void replayEpoch(uint64_t epoch);
    /* 1.11.98 (queueing at the target bank): the Ramulator2
     * address whose ChRaBaRoCo decode is exactly (channel, the levels between
     * channel and row, row, column) of the request's target bank. */
    uint64_t composeAddr(uint32_t unit, uint32_t slot, uint64_t row, uint64_t lineAddr, uint32_t* chOut, int chipSel = -1, bool peCol = false);   // (1.14.22): peCol = a PE record's column (one chip's column granule)
    /* 1.12.18: PE placement at or below the CHIP tier on a rank-level DRAM whose
     * chips are not folded into channels: every chip is its own Ramulator rank (own banks, rows, tRRD/tFAW);
     * a host request is replayed once per chip (lock step). */
    bool chipSplit_ = false;
    uint32_t chips_ = 1, hostRowSlots_ = 1, nextGrp_ = 0;
    /* (1.14.22): ONE CHIP'S COLUMN ACCESS. At a chip split a PE request goes to one chip's bank, and a chip's column access moves
     * device width x burst length (DDR4 x8 BL8 = 8 B; DDR5 x8 BL16 = 16 B, x4 8 B), not the rank's 64 B the replayed
     * organisation's column holds: a PE line costs peBursts_ column commands (burstsOf), each peStep_ apart in the replayed
     * address (one chip column); a host request stays rank-wide (burstsPerLine_). Outside a chip split peBursts_ =
     * burstsPerLine_ (HBM, GDDR6 and LPDDR5 have one chip per replayed channel: their column already is the chip's). */
    uint32_t chipColBytes_ = 0;      // bytes one column access of one chip moves (0: no chip split)
    uint32_t chipNaturalBytes_ = 0;  // the same at the chip's own width (device width x burst length)
    const char* chipColSrc_ = "";    // where chipColBytes_ came from, for the run's report
    uint32_t peBursts_ = 1;          // column commands one PE line costs
    uint64_t peStep_ = 0;            // replayed-address step between the column commands of one PE line
    uint32_t peColBits_ = 0;         // log2(bytes one PE column command moves)
    uint64_t peRowCols_ = 1;         // PE column commands in one row of a chip
    uint32_t burstsOf(uint32_t mi) const { return (chipSplit_ && !isHostMi(mi)) ? peBursts_ : burstsPerLine_; }
    bool colProbe_ = false; int64_t probeLast_ = -1;   // (1.14.22): the column-spacing probe and the command count of its last report line
    bool chipReported_ = false;
    bool winReported_ = false;
    bool winOff_ = false;   // (1.12.276): the activation window removed by configuration (activation_window: off)   // (1.12.273): the activation-window (tFAW) report line
    bool hostDataBus_ = false, hdbReported_ = false;   // (1.12.169): the host data bus (bank-parallel DDR5) and its report line
    uint32_t hostWriteQueue_ = 0, hostDrainWrites_ = 0, hostDrainReads_ = 0;   // (1.14.26): host/PE arbitration
    int32_t hostBypassLimit_ = -1;
    uint32_t doorKey(const Rec& r) const {   // (1.14.26): separate host/PE doors when hostWriteQueue_ > 0
      if (hostDataBus_ && hostWriteQueue_ > 0)
        return r.ch * 4u + (isHostMi(r.mi) ? 2u : 0u) + (r.wr ? 1u : 0u);
      return r.ch * 2u + (r.wr ? 1u : 0u);
    }
    std::map<uint32_t, std::pair<uint32_t, uint64_t>> grpLat_;   // host request -> (copies outstanding, slowest latency)
    std::vector<int> counts_;     // Ramulator level counts (channel first, column last)
    int rowIdx_ = -1, colIdx_ = -1, bankIdx_ = -1;
    uint64_t pumLowCount_ = 1;    // (1.14.19) levels below the bank: the key's divisor
    uint64_t colCount_ = 1;       // column addresses per row at the transfer granularity
    uint32_t txBits_ = 0;         // log2(bytes per column access)
    uint64_t banksPerChannel_ = 1;
    bool foldedChannels_ = false; // HBM: channels folded into chips_per_rank
    std::vector<uint64_t> perChan_;
    void tickTo(uint64_t tick);
    void tickOnce();

    /* (1.12.144): host speed -- the per-channel replay. A device whose replay organisation has exactly two channels
     * (ChRaBaRoCo: the channel is the top address field) is replayed in cut mode as two one-channel Ramulator2
     * instances, one per channel, ticked on two host threads (the calling thread and one helper) through every
     * replay call; the two-channel instance above keeps the organisation (composeAddr, tCK, counts) and is never
     * ticked. The channels of one Ramulator2 memory system share nothing that times a command (each controller
     * drives its own channel's nodes; the DRAM's future actions and bank-open sums are per channel), so each
     * one-channel instance goes through the states its channel went through, cycle for cycle. What the replay
     * itself shares between the channels is merged after each call in the order the single instance produced it:
     *  - request completions (epoch accounting, epoch finalisation, latency sums), by (DRAM tick, channel, order
     *    inside the channel): the single instance ticked channel 0's controller before channel 1's;
     *  - the idle-tick count (no request in flight on ANY channel), from each channel's idle state per tick;
     *  - the periodic and the ROI-end snapshots (the two channels' sums at the same tick, the merged idle count);
     *  - the request and door counters (sums; the door wait maximum).
     * Request ids are given in record order before the records are split. PIMID_REPLAY_SERIAL=1 keeps the single
     * instance. */
    struct ChanEv { uint64_t tick; uint32_t seq; uint64_t epoch; uint32_t mi; uint64_t latCyc; bool account, out, host; uint32_t chg; bool wr, hold, boot; uint32_t core, ref; uint32_t unit = ~0u; uint64_t issue = 0; };   // (1.14.27): unit, issue; (1.12.153): chg; (1.12.189): wr, hold, boot, core, ref
    struct ChanSnap { uint64_t tick = 0, refreshes = 0, bankW = 0, bankO = 0, pdC = 0, pdX = 0; };
    struct ChanWork { uint64_t target; Waiting w; };
    struct Chan {
        Ramulator::IFrontEnd* fe = nullptr;
        Ramulator::IMemorySystem* sys = nullptr;
        uint64_t addrOffset = 0;      // the channel's base in the two-channel address
        std::map<uint32_t, std::deque<Waiting>> doors;
        uint64_t waitingN = 0, outstanding = 0, curTick = 0;
        std::unordered_map<uint64_t, Inflight> inflight;
        std::map<uint32_t, std::pair<uint32_t, uint64_t>> grpLat;
        // per call
        std::vector<ChanEv> evs; uint32_t seq = 0; uint64_t evTick = ~0ull;
        std::vector<uint64_t> idleFlips;   // ticks at which this channel's idle state changes
        bool idleAtStart = true, idleNow = true;
        std::vector<ChanSnap> snaps; bool closeTaken = false; ChanSnap closeSnap;
        bool closeSnappedIn = false;
        std::vector<ChanSnap> ring;   // (1.12.212): this channel's counters per tick, kRing deep (merged into ring_)
        std::vector<uint64_t> pinD;   // (1.12.225): this channel's per-tick increments from pinStart_ (pinPack), and the channel's idle bit
        uint64_t pinHi = 0; bool pinBad = false;
        struct Cnt { uint64_t req = 0, rd = 0, wr = 0, hreq = 0, hrd = 0, hwr = 0, oreq = 0, ord = 0, owr = 0, ohreq = 0, ohrd = 0, ohwr = 0; };
        Cnt d;                        // request counters of this call
        uint64_t doorRecs = 0, doorTicks = 0, doorMax = 0;
        uint64_t drained = 0;         // drainAll: ticks this channel needed
        std::vector<uint64_t> outRd, outWr;   // outside requests per interface, this call
    };
    std::vector<Chan> chans_;         // empty = the single-instance path
    std::function<void(Ramulator::IDRAM*)> stripCons_;   // the bank-parallel constraint filter, for the channel instances
    struct Serve { uint64_t last = 0; bool lastW = false; double sS = 0.0, nS = 0.0, sL = 0.0, nL = 0.0, sW = 0.0, nW = 0.0; };   // (1.14.27): see serveOf, serveWr
    std::map<std::pair<uint32_t, uint64_t>, std::pair<Rec, uint64_t>> joinRec_;   // the loop's records (core, number) that have not arrived, with their epoch
    std::vector<JoinDone> joinDone_; bool joinSeen_ = false; uint64_t fedEnd_ = 0, joinLate_ = 0, joinN_ = 0;
    double wrCap_ = 0.0, wrHi_ = 0.0, wrLo_ = 0.0; bool wrRead_ = false;   // the controller's write queue per channel and its drain marks, in requests
    std::vector<Serve> serve_; Serve serveAll_;
    uint64_t partRfc_ = 0, partRefi_ = 0;     // (1.14.27) the same for every memory, a host-only one too (idleServiceCycles)
    uint64_t serveRfc_ = 0, serveRefi_ = 0;   // the part's tRFC and tREFI (at the run's temperature), ticks
    uint64_t serveRefresh_(uint64_t a, uint64_t b) const {   // the ticks of [a, b) inside a refresh
        if (!serveRfc_ || !serveRefi_ || b <= a) return 0;
        uint64_t v = 0;
        for (uint64_t k = a / serveRefi_; k * serveRefi_ < b; ++k) {
            if (!k) continue;
            const uint64_t x = std::max(a, k * serveRefi_), y = std::min(b, k * serveRefi_ + serveRfc_);
            if (y > x) v += y - x;
        }
        return v;
    }
    void serveNote(uint32_t unit, uint64_t issue, uint64_t done, bool wr);
    bool par() const { return chans_.size() == 2; }
    bool coldStart_ = false;      // the region's cold start: markRoi closes every bank (setColdStart)
    uint64_t coldPrecharges_ = 0; // the precharge-all commands it issued
    void chanTotals(uint64_t& h, uint64_t& m, uint64_t& c, uint64_t& r) const;
    bool chanAccept(Chan& C, Waiting& w);
    void chanServeDoors(Chan& C);
    void chanTickOnce(Chan& C);
    void chanTickTo(Chan& C, uint64_t tick);
    void chanTakeSnap(Chan& C, ChanSnap& s) const;
    void chanBegin();
    void chanMerge(uint64_t startTick, uint64_t endTick);
    void parRun(const std::function<void(Chan&)>& f);
    void replayEpochPar(uint64_t epoch);
    void tickToPar(uint64_t tick);
    void drainAllPar();
    struct ParHelper;
    ParHelper* helper_ = nullptr;

    std::string name_;
    Ramulator::IFrontEnd*     fe_  = nullptr;
    Ramulator::IMemorySystem* sys_ = nullptr;
    void hostLineAddr(uint64_t lineAddr, uint64_t& addr, uint32_t& ch);   // (1.13.2): hostAccess's address rule
    /* (1.13.2) the coherence-flush fences (fenceSeal and below): each one's writes recorded and done, and the cores it
     * holds at the gate; a core's fence to take at its next release (fencePend_, fenceAll_). Under lock_. */
    struct Fence { uint64_t n = 0, done = 0; bool sealed = false; uint64_t lastDone = 0; std::set<uint32_t> held; };
    std::map<uint32_t, Fence> fences_;
    std::map<uint32_t, uint32_t> fencePend_;
    std::map<uint32_t, uint64_t> fenceStart_;   // (1.13.2): see fenceCoreStart
    uint32_t fenceAll_ = 0;
    std::set<uint32_t> fenceAllSeen_;
    uint64_t fenceN_ = 0, fenceHeldN_ = 0;
    double fenceWait_ = 0.0;
    void fenceDone(uint32_t id, uint64_t tick);
    void fenceRelease(Fence& F);
    double   ticksPerCycle_ = 0.0;
    double   tickAcc_ = 0.0;
    uint64_t curTick_ = 0;
    uint32_t numMIs_ = 0;
    uint32_t burstsPerLine_ = 1;
    uint32_t lineBits_ = 6;

    lock_t lock_;
    std::set<uint64_t> pendNe_;   // the epochs of pending_ holding records to feed (feedAll visits only these)
    std::map<uint64_t, std::vector<Rec>> pending_;           // epoch -> records
    std::map<uint64_t, std::vector<uint32_t>> frozen_;      // epoch -> per-MI mean latency (core cycles)
    uint64_t lastReplayed_ = 0; bool anyReplayed_ = false;
    // 1.12.17 cut mode (message passing): see cutMode()
    bool cutMode_ = false;
    uint64_t roiTick0_ = 0;                                  // DRAM tick of the ROI-relative origin (set at markRoi)
    uint64_t lastFolded_ = 0; bool anyFolded_ = false;
    std::map<uint64_t, std::vector<uint32_t>> carried_;     // epoch -> per-MI latency, idle interfaces carried
    uint64_t late_ = 0, stale_ = 0;
                          // records re-keyed past the cut; reads ahead of the cut

    // replay scratch
    std::unordered_map<uint64_t, Inflight> inflight_;   // 1.12.18 (drain the lag): by request id, across epochs
    /* (1.14.21) simulation.dram_trace_out: one CSV row per device request, from the controller's door to its completion, with the
     * coordinates the controller decodes (default off: traceF_ stays null) */
    struct TraceRow { uint64_t seq = 0, tick = 0, addr = 0, injTick = 0, pseq = 0; uint32_t src = 0, core = 0, mi = 0; bool host = false, wr = false, roi = false, have = false; int32_t c[6] = {-1, -1, -1, -1, -1, -1}; };
    std::mutex tracePeMx_;
    std::unordered_map<uint64_t, uint64_t> tracePe_;   // (core, its sequence) -> the latency the PE was charged for the access, in its cycles
    FILE* traceF_ = nullptr;
    bool traceGz_ = false;
    void* traceGzCookie_ = nullptr;
    void traceFlush();
    static const uint64_t kTraceRowMax = 20000000;   // (1.14.26): requests the trace takes; its last lines say when it stopped there
    uint64_t traceSeq_ = 0, traceRows_ = 0, traceRoiRows_ = 0, traceNext_ = 0;
    std::map<uint64_t, std::string> traceDoneRows_;   // finished rows waiting for the earlier ones (written in entry order)
    double traceTckNs_ = 0.0;
    int trLv_[6] = {-1, -1, -1, -1, -1, -1};
    std::unordered_map<uint64_t, TraceRow> traceOpen_;
    void traceDone(uint64_t id, uint64_t doneTick);
  public:
    bool tracing() const { return traceF_ != nullptr; }
    /* (1.14.27) system.hosts[].memory.load_order: dependence. loadNeeds: the calling core's next load takes its address from
     * the miss `seq` of the replay `inst` (nullptr: from none) and left `slack` of its cycles later than that miss and the
     * work on the address since allow (a place in a queue, an earlier instruction); what the load causes, a prefetch or a
     * victim's writeback, goes with it. loadMissed: the miss that load became, if it did. */
    static void loadNeeds(const void* inst, uint64_t seq, uint64_t slack);
    static bool loadMissed(const void*& inst, uint64_t& seq);
    uint64_t lastSeq() const;   // the sequence number the last record of this thread got in its core's order
    void tracePe(uint32_t core, uint64_t seq, uint64_t latCycles);   // the PE-observed latency of that access (the data back at the PE)
  private:
    std::vector<uint64_t> sumLat_, cntLat_;                  // per-MI accumulators of one epoch
    std::vector<uint32_t> lastValue_;                        // per-MI last replayed service latency (carried across idle epochs)
    uint64_t outstanding_ = 0;

    // raw cumulative accumulators (under lock_; the priced/bootstrap pair is
    // atomic: notePriced is on every access) and their roi_begin snapshot
    struct Raw { uint64_t req = 0, rd = 0, wr = 0, lat = 0, epochs = 0, unserved = 0, ticks = 0, idle = 0,
                 hits = 0, misses = 0, conflicts = 0, refreshes = 0,
                 bankW = 0, bankO = 0, acts = 0,     // 1.12.18: bank-open unit cycles (window, open)
                 pdC = 0, pdU = 0, pdX = 0,          // 1.12.20: power-down unit-cycles, units, exits
                 hreq = 0, hrd = 0, hwr = 0, hlat = 0, hrlat = 0,            // 1.12.18: the host interfaces' share; (1.12.189): hrlat = the reads'
                 hhits = 0, hmisses = 0, hconflicts = 0, hacts = 0,         //   (source_id 1 in the controller)
                 /* 1.12.18: requests stamped after
                  * the ROI end -- replayed, never priced (source_id 2 device,
                  * 3 host in the controller) */
                 oreq = 0, ord = 0, owr = 0, olat = 0, ohreq = 0, ohrd = 0, ohwr = 0,
                 ohits = 0, omisses = 0, oconflicts = 0, oacts = 0, ohacts = 0; };
    Raw raw_, base_;
    std::atomic<uint64_t> rawPriced_{0}, rawBoot_{0};
    uint64_t basePriced_ = 0, baseBoot_ = 0;
    std::atomic<uint64_t> rawHPriced_{0}, rawHBoot_{0};   // 1.12.18: host accesses priced by the replay / by the bootstrap
    uint64_t baseHPriced_ = 0, baseHBoot_ = 0;
    uint64_t hLatMin_ = ~0ull, hLatMax_ = 0;   // 1.12.18: the window's shortest / longest host request (host cycles), PIMID_DEBUG_REPLAY only
    bool roiMarked_ = false;
    bool closeReported_ = false;   // 1.12.18: the ROI-end close is reported once
    /* 1.12.18 (shift by lag): the window's time-based counters every
     * kSnapEvery DRAM cycles until the close is armed, so a close the clock
     * has already passed takes its counters at the close, not at "now". */
    struct Snap { uint64_t tick = 0, ticks = 0, idle = 0, refreshes = 0, bankW = 0, bankO = 0, pdC = 0, pdX = 0; };   // pd*: 1.12.19
    static constexpr uint64_t kSnapEvery = 1024;
    std::vector<Snap> hist_;
    /* (1.12.212): the same counters at every DRAM tick of the last kRing ticks (a ring indexed by tick), filled while
     * hist_ is; a close the clock has already passed takes the counters of its own tick from it. */
    static constexpr uint64_t kRing = 1ull << 17;
    std::vector<Snap> ring_;
    bool closeFromSnap_ = false;   // (1.12.212): the close fell beyond the ring: its counters are the last periodic snapshot's
    /* (1.12.225): co-sim message passing -- the ROI end is the latest rank's closing-barrier arrival, raised by the
     * busiest-link floor and by the DRAM balance no barrier applied; it is known only when the last rank leaves its
     * window, after the other ranks' post-ROI tails have run the clock far past it. Every arrival is a lower bound of
     * the end. From the highest one the replay can still cover (pinStart_, a kSnapEvery multiple at or below it),
     * the increments of the window counters are kept per tick, packed into 8 bytes (pinPack), for kPin ticks: the
     * single instance in pinD_, each channel of the two-channel replay in its own Chan::pinD (with its idle bit; the
     * array is idle when both channels are). A close behind the clock reads its own tick as the last periodic
     * snapshot at or before it plus the increments since (pinRead). */
    static constexpr uint64_t kPin = 1ull << 22;
    std::vector<uint64_t> pinD_;
    uint64_t pinStart_ = 0, pinHi_ = 0;
    bool pinSet_ = false, pinBad_ = false, closeFromPin_ = false;
    static bool pinPack(uint64_t& v, uint64_t idle, uint64_t ref, uint64_t bw, uint64_t bo, uint64_t pc, uint64_t px);
    void pinFillSingle();
    void pinFillChan(Chan& K);
    void pinFree();
    bool pinRead(uint64_t tick, Snap& s) const;
    bool pinSum(const Snap& base, uint64_t tick, Snap& s) const;
    void takeSnap(Snap& s);
    void applySnap(const Snap& s);
    /* 1.12.18: cut mode (message passing) -- the window's time-based counters
     * (DRAM ticks, idle ticks, refreshes, bank-open time) are frozen when the
     * replay clock reaches the ROI end (roiTick0_ + the run time's mpiEnd).
     * Records stamped past it (a co-sim rank's post-kernel tail on its device
     * PE) are still replayed and counted as requests, reads, writes and row
     * events, but the DRAM time they extend the replay by is outside the
     * priced window, as it is outside the run time. */
    /* 1.12.18: every mode. Cut mode closes at roiTick0_ + mpiEnd
     * (the run time's clock); phase mode at the pricing window's end -- the
     * roi_begin stamp plus the run time raised to the busy max as the power
     * model raises it (phaseWindowCycles) -- armed in finalize, when the busy
     * counts are final. Requests stamped past the close are "outside". */
    void armClose(bool fromFinalize);
    void snapClose();
    uint64_t phaseWindowCycles(std::string* why, bool withRunTime = true);   // withRunTime false = the busy max alone
    double runTicksPerCycle() const;   // DRAM ticks per cycle of the clock roiWall.mpiEnd is counted in
    uint64_t coreFreqHz_ = 0;
    double tckNs_ = 0.0;
    bool ttHold_ = false;   // (1.14.27): memory.dram.timetable policy == hold
    uint64_t ttArmedTick_ = 0, ttStartTick_ = 0, ttEndTick_ = 0;
    uint32_t ttHoldAdd(uint32_t mi, uint32_t core, uint64_t stamp);
    uint64_t ttPriceLat(uint32_t mi, uint64_t issueTick, uint64_t doneTick, uint64_t latCyc) const;
    std::vector<Counter*> miRd_, miWr_;                       // bound request counters, per interface
    std::vector<uint64_t> outRd_, outWr_, outRdApplied_, outWrApplied_;   // outside requests per interface; already taken out
    void applyOutside();
    bool closeArmed_ = false, closeSnapped_ = false;
    uint64_t closeTick_ = 0;        // DRAM tick of the ROI end (cut mode)
    uint64_t closeLate_ = 0;        // ticks the clock already stood past the end when the end became known
    uint64_t closeHeldH_ = 0, closeHeldP_ = 0, closeInCtl_ = 0;   // (1.14.26): host and PE requests waiting, and requests in the controller, at the ROI end
    uint64_t pastEndRecs_ = 0;      // records issued at a stamp past the ROI end (counted as requests)
    uint64_t snapTicks_ = 0, snapIdle_ = 0, snapRefreshes_ = 0, snapBankW_ = 0, snapBankO_ = 0;
    uint64_t snapPdC_ = 0, snapPdX_ = 0;   // 1.12.19
    bool pdOn_ = false;
    Counter profPdCycles_, profPdUnits_, profPdExits_;
    std::atomic<uint64_t> hostCoreStamps_{0};    // 1.12.18: host records stamped on the host core's own ROI-relative clock
    std::atomic<uint64_t> hostPhaseStamps_{0};   // 1.12.18: host records stamped on the ROI-relative phase grid (no core ROI baseline)
    void ctrlTotals(uint64_t& h, uint64_t& m, uint64_t& c, uint64_t& r);
    /* 1.12.18 (b / 4 c): the replayed device's bank-open time,
     * kept by Ramulator2 (dram/pimid_bank_open.h); exported only when the
     * device tracks it, so an untracked device never reads as measured 0. */
    bool bankTracked_ = false;
    void bankTotals();
    Counter profBankOpenCycles_, profBankOpenWindow_;
    Counter profActivates_;   // 1.12.18: ACT commands the replayed controller issued (ROI)
    // exported (ROI window)
    Counter profRequests_, profEpochs_, profReads_, profWrites_;
    Counter profPumReads_, profPumWrites_;   // (1.14.20) the PuM traffic lines in the window
    Counter profRoiWin_;   // (1.14.20) 1 = the statistics window opened at roi_begin
    std::atomic<uint64_t> pumRd_{0}, pumWr_{0};   // (1.14.20)
    Counter profLatSum_;                 // sum of measured latencies (core cycles)
    Counter profUnserved_;               // requests still in flight at the drain bound
    Counter profRowHits_, profRowMisses_, profRowConflicts_, profRefreshes_;
    Counter profTicks_, profIdleTicks_;   // DRAM cycles replayed, and those with no request in flight (row 28: idle cycles)
    Counter profChannelsUsed_, profMaxChanPermille_;   // channels that received requests; the busiest channel's share (per mille)
    Counter profPriced_, profBootstrap_;  // accesses priced by a replay value / by the analytical fallback
    /* 1.12.18: the host interfaces' share, exported when
     * the instance serves a host memory controller */
    Counter profHRequests_, profHReads_, profHWrites_, profHLatSum_, profHRLatSum_, profHRowHits_, profHRowMisses_,
            profHRowConflicts_, profHActivates_, profHPriced_, profHBootstrap_;
    /* 1.12.18: outside the ROI, not priced */
    Counter profORequests_, profOReads_, profOWrites_, profORowHits_, profORowMisses_, profORowConflicts_,
            profOActivates_, profOHostReads_, profOHostWrites_, profOHostActivates_;
  public:
    void notePriced(bool byReplay) { if (byReplay) rawPriced_.fetch_add(1, std::memory_order_relaxed); else rawBoot_.fetch_add(1, std::memory_order_relaxed); }
};
#endif  // !PIMID_UNION_TEST_ONLY

#endif  // DRAM_EPOCH_REPLAY_H_

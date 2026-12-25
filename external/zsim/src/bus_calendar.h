/* bus_calendar.h -- (1.14.21) the analytical model's booking of a shared DRAM bus.
 *
 * A bus of the in-memory network (a bank group's local I/O, a chip's global I/O, a channel's DQ) carries data bursts one
 * after another under the standard's column rules: a burst starts at least gap[a][b] cycles after the previous burst on
 * the same bus (a, b: 0 read, 1 write: the same-kind spacing is the column-to-column delay, the mixed spacing the
 * read/write turnaround), at least swgap[a][b] when the two bursts come from different ranks. One calendar per bus
 * node (and per lane: independent pseudo-channels); a burst books the first start at or after its arrival that keeps
 * the rule to its neighbours on both sides, so a request that reaches the bus out of time order is placed where it fits,
 * as the SRAM/NVM group's bus does (PEMemoryInterface::busBook). The rule values are the detailed model's: the part's
 * timing table, in cycles of this model's clock. (1.14.24) The part's all-bank refresh leaves every bus idle for tRFC
 * each tREFI, on the clock the DRAM replay refreshes on (noc.bus_refresh: false: none, as 1.14.23). The windows
 * take the bus's capacity; the waits the wait tables measure come from a copy of the calendar without them, since the
 * replay already charges an access the latency refresh adds.
 */
#ifndef PIMID_BUS_CALENDAR_H_
#define PIMID_BUS_CALENDAR_H_

#include <atomic>
#include <cstdint>
#include <iterator>
#include <map>
#include <unordered_map>
#include <vector>
#include "locks.h"

struct BusRulesCk {
    uint32_t gap[2][2] = {{0, 0}, {0, 0}};
    uint32_t swgap[2][2] = {{0, 0}, {0, 0}};
    uint32_t lanes = 1;
    uint32_t fine = 1;   // the calendar's time unit: 1/fine of a device cycle (gap, swgap, the bursts and every time booked are in it)
    uint64_t refi = 0, rfc = 0;   // (1.14.24) the part's all-bank refresh: no burst in [k refi, k refi + rfc) (0: none)
};

class BusCalendar {
    struct Slot { uint32_t dur; uint8_t dir; uint8_t grp; uint8_t nb = 1; };   // nb (1.14.23): the line's bursts, back to back
    std::map<uint64_t, Slot> s_;   // booked bursts by start cycle
  public:
    static inline std::atomic<uint64_t> exhausted{0};   // bookings that hit the iteration bound (should be 0)
    static inline std::atomic<uint64_t> maxIter{0};     // the longest search for a slot
  private:

    static uint64_t spacing(const BusRulesCk& r, const Slot& a, int bdir, int bgrp, uint32_t bdur) {
        uint64_t n = r.gap[a.dir][bdir];
        if (a.dur > n) n = a.dur;                        // the bus is still carrying the earlier burst
        if (a.grp && bgrp && a.grp != (uint8_t)bgrp && r.swgap[a.dir][bdir] > n) n = r.swgap[a.dir][bdir];
        (void)bdur;
        if (n < 1) n = 1;
        if (a.nb > 1) n += (uint64_t)(a.nb - 1) * std::max<uint64_t>(1, std::max<uint64_t>(r.gap[a.dir][a.dir], a.dur));   // (1.14.23): from its last burst
        return n;
    }

  public:
    /* Books a burst of `dur` cycles of kind dir (0 read, 1 write) from rank grp (0 = unknown) that reaches the bus at t.
     * Returns its start. slot: the cycles its own column spacing reserves; turnRw / turnWr / turnRank: the cycles a
     * read-to-write, write-to-read or rank switch from the burst before it added to the stream. */
    uint64_t book(const BusRulesCk& r, uint64_t t, int dir, int grp, uint32_t dur,
                  uint64_t* slot, uint64_t* turnRw, uint64_t* turnWr, uint64_t* turnRank, uint32_t nb = 1, int64_t org = 0) {
        if (nb < 1) nb = 1;
        if (nb > 255) nb = 255;
        while (!s_.empty() && s_.begin()->first + 8192ull * r.fine < t) s_.erase(s_.begin());
        if (dur < 1) dur = 1;
        uint64_t s = t;
        uint64_t guard = 0;
        for (;; ++guard) {
            if (guard > (1ull << 24)) { exhausted.fetch_add(1); break; }
            auto nx = s_.upper_bound(s);
            if (nx != s_.begin()) {
                auto pv = std::prev(nx);
                const uint64_t e = pv->first + spacing(r, pv->second, dir, grp, dur);
                if (e > s) { s = e; continue; }
            }
            if (nx != s_.end()) {
                const Slot me = {dur, (uint8_t)dir, (uint8_t)grp, (uint8_t)nb};
                const uint64_t e = s + spacing(r, me, nx->second.dir, nx->second.grp, nx->second.dur);
                if (e > nx->first) { s = nx->first; continue; }
            }
            if (r.rfc > 0 && r.refi > r.rfc && (int64_t)s >= org) {   /* (1.14.24): the refresh windows, on the replay's clock (org: the
                                                                        * access's cycle less its replay stamp): the line starts after one
                                                                        * and ends before the next; the first at one tREFI */
                const uint64_t rel = (uint64_t)((int64_t)s - org), w = (rel / r.refi) * r.refi;
                if (w > 0 && rel < w + r.rfc) { s += w + r.rfc - rel; continue; }
                const uint64_t occ = (uint64_t)dur + (uint64_t)(nb - 1) * std::max<uint64_t>(1, std::max<uint64_t>(r.gap[dir][dir], dur));
                if (rel + occ > w + r.refi) { s += w + r.refi + r.rfc - rel; continue; }
            }
            break;
        }
        if (guard > maxIter.load(std::memory_order_relaxed)) maxIter.store(guard, std::memory_order_relaxed);
        const uint64_t own = r.gap[dir][dir];
        if (slot) *slot = own * nb;   // (1.14.23): every burst of the line
        auto nx = s_.upper_bound(s);
        if (nx != s_.begin()) {
            auto pv = std::prev(nx);
            const uint64_t dirNeed = r.gap[pv->second.dir][dir];
            if (pv->second.dir != dir) {
                const uint64_t extra = dirNeed > own ? dirNeed - own : 0;
                if (pv->second.dir == 0) { if (turnRw) *turnRw = extra; }
                else { if (turnWr) *turnWr = extra; }
            }
            if (pv->second.grp && grp && pv->second.grp != (uint8_t)grp) {
                const uint64_t sw = r.swgap[pv->second.dir][dir];
                const uint64_t base = dirNeed > own ? dirNeed : own;
                if (turnRank && sw > base) *turnRank = sw - base;
            }
        }
        s_[s] = Slot{dur, (uint8_t)dir, (uint8_t)grp, (uint8_t)nb};
        return s;
    }
    void clear() { s_.clear(); }
    /* (1.14.24): the first cycle a burst of the last-booked kind could start after everything booked (0: nothing booked) */
    uint64_t busyUntil(const BusRulesCk& r) const {
        if (s_.empty()) return 0;
        auto l = std::prev(s_.end());
        return l->first + spacing(r, l->second, l->second.dir, l->second.grp, l->second.dur);
    }
    /* (1.14.28): the same for the burst booked at one start */
    uint64_t endOf(const BusRulesCk& r, uint64_t start) const {
        const auto l = s_.find(start);
        return l == s_.end() ? start : l->first + spacing(r, l->second, l->second.dir, l->second.grp, l->second.dur);
    }
};

/* one data burst an element's access put on a bus, recorded when the access is priced and booked at the phase's end */
struct BusRec {
    uint64_t arrive;    // the cycle it reaches the bus node (the element's clock, plus the waits already charged on its way)
    uint64_t seq;       // the element's own count of its records: the tie-break
    int node;           // the bus node (tree router id)
    uint32_t core;
    uint32_t dur;       // device cycles it occupies the bus (the record's burst time)
    uint8_t level, lane, dir, grp;
    bool roi;           // after roi_begin: counted in the report
    uint32_t charged;   // the wait the access was charged for this bus (the table's), for the debug trace
    uint8_t nb = 1;     // (1.14.23): the data bursts the line books on this bus
    int64_t org = 0;    // (1.14.24): the access's cycle less the stamp its DRAM replay record takes (the refresh windows' origin)
    uint64_t pend;      // (1.14.27): the end of the phase the access was made in, on the same clock as arrive
};

/* The calendars of every bus node of the run, by tree router id, shared by the elements' interfaces under one lock.
 * Deterministic whatever the host's thread order: an access reads the wait of the bus it crosses from a table that changes
 * only when a phase ends (1.14.24: the larger of the half-weighted queueing the phase met beyond its backlog and the price
 * at which the next phase leaves the backlog it charges; noc.bus_wait_lagged: the previous phase's mean wait), and
 * puts its burst in the phase's record list. The first access of the next phase books the list, sorted by (arrival, element,
 * count), into the calendars in time order and rebuilds the table -- all accesses of the phase are done by then: the
 * phase barrier. */
class BusBook {
  public:
    lock_t lock;
    std::unordered_map<int, std::vector<BusCalendar>> nodes;
    std::unordered_map<int, std::vector<BusCalendar>> nodesNoRf;   /* (1.14.24) the same bookings with no refresh windows: the waits the
                                                                     * tables measure (the replay charges refresh's latency) */
    std::vector<BusRec> recs;
    std::unordered_map<uint64_t, uint32_t> wait;   // (node, lane, direction) -> the wait an access is charged
    /* (1.14.24): what the table's price needs, per bus node and lane: the backlog its calendar carried past the last folded
     * phase; per element, the element's own cycle between its accesses to the bus less the wait it was charged (its base:
     * from its arrivals, with the phase it was last seen) and its last arrival and charge; the mean slot of a burst. Per
     * table entry the queueing part of the wait (the half-weighted measured wait beyond the backlog). */
    std::unordered_map<uint64_t, uint64_t> lag;
    /* (1.14.28) noc.bus_wait_update: phase: per bus node and lane, the end of the bookings of all accesses that had reached the
     * bus by the last folded phase's end, and the (arrival, booked end) of those still on their way (their earlier waits
     * bring them to the bus in a later phase). */
    std::unordered_map<uint64_t, uint64_t> reachedEnd;
    std::unordered_map<uint64_t, std::vector<std::pair<uint64_t, uint64_t>>> onWay;
    std::unordered_map<uint64_t, std::map<uint32_t, std::pair<double, uint64_t>>> base;
    std::unordered_map<uint64_t, double> slotOf;
    /* (1.14.24) per element its current block (accesses each issued before the one ahead of it had waited its charge: in
     * flight together) and its mean lines per block */
    struct BlkSt { uint64_t start = 0, last = 0, charge = 0, lastCharge = 0; uint32_t lines = 0; };
    std::unordered_map<uint64_t, std::map<uint32_t, BlkSt>> blk;
    std::unordered_map<uint64_t, std::map<uint32_t, double>> lines;
    std::unordered_map<uint64_t, uint32_t> queue;
    /* (1.14.24) an element's place in the bus's queue: its mean booked wait on the bus over the bus's mean, in the phase the
     * table comes from (key -> element -> share; an element not seen there: 1), and the part of the wait every access pays
     * alike (the price) */
    std::unordered_map<uint64_t, std::unordered_map<uint32_t, float>> share;
    std::unordered_map<uint64_t, uint32_t> price;
    /* (1.14.24) the bus's correction of the shares: the queueing the phase's accesses were to pay over what they paid (an
     * element with a small share issues more accesses, so the mean charge per access falls below the table's); the next
     * phase's shares are scaled by it, so the queueing charged per access is the table's in the mean */
    std::unordered_map<uint64_t, double> kappa;
    std::unordered_map<uint32_t, uint64_t> seq;    // element -> records so far
    std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>> firstLast;   // debug trace: element -> first and last arrival booked
    uint64_t phase = ~0ull;
    BusBook() { futex_init(&lock); }
    static BusBook& get() { static BusBook b; return b; }
};

#endif  // PIMID_BUS_CALENDAR_H_

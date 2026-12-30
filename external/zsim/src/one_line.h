/* one_line.h (1.14.72): an out-of-order element's one timeline in the DRAM replay. The replay sends an access when the element's own micro-ops, run again with the latencies
 * measured so far (uop_line.h), start it; before, it sent it at its charged time moved by the element's balance. Here: what is kept per access (Table) and per element (Line),
 * and the steps the replay takes with them. Times are cycles of the element. */
#pragma once
#include <stdint.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include "uop_line.h"

namespace one_line {

static constexpr double kNone = -1e30;   // no such time
inline bool is(double t) { return t > -1e29; }

enum Route : uint8_t { R_NONE = 0 /* no replay saw it */, R_DRAM, R_NET /* the network's own loop measures it */ };

struct Access {
    uint64_t disp = 0, comp = 0;     // start and end at the core; what was settled since has moved them
    uint64_t disp0 = 0, comp0 = 0;   // as charged
    uint64_t stamp = 0;              // its arrival at the memory, on the region's clock
    int64_t ref1024 = 0, dly = 0;    // the refund it was charged with; the delays its core had been given by then
    uint8_t route = R_NONE;
    bool known = false;              // the core recorded it
    bool waits = false;              // the core cannot retire it before its data is there: a load, or a store without a store buffer
};

/* The access that goes out of a first-level cache tells the core its number */
struct Capture { bool active = false, hit = false; uint32_t core = 0; uint64_t seq = 0; };
inline Capture& capture() { static thread_local Capture c; return c; }

/* the delay this thread gives a core now is the replay's payment (what its accesses took beyond their charge), not time of the core's own */
inline bool& paying() { static thread_local bool v = false; return v; }

/* The accesses of the region, per core, from the first one the replay still needs */
class Table {
    struct PerCore { std::mutex mx; std::deque<Access> a; uint64_t base = 0, open = 0, next = 0; int64_t dly = 0; bool on = false; };
    std::unique_ptr<PerCore[]> c_; uint32_t n_ = 0; std::atomic<bool> roi_{false};
    Access* at(PerCore& p, uint64_t seq) { return seq >= p.base && seq - p.base < p.a.size() ? &p.a[(size_t)(seq - p.base)] : nullptr; }
  public:
    static Table& get() { static Table t; return t; }
    bool keeps(uint32_t core) const { return core < n_ && c_[core].on; }                        // the core has a record of this region, also when the region has ended
    bool open(uint32_t core) const { return roi_.load(std::memory_order_acquire) && keeps(core); }
    void roiBegin(const std::vector<bool>& on) {   // the cores that keep a record
        if (n_ != on.size()) { c_.reset(new PerCore[on.size()]); n_ = (uint32_t)on.size(); }
        for (uint32_t c = 0; c < n_; c++) { PerCore& p = c_[c]; std::lock_guard<std::mutex> g(p.mx); p.a.clear(); p.base = p.open = p.next = 0; p.dly = 0; p.on = on[c]; }
        roi_.store(true, std::memory_order_release);
    }
    void roiEnd() { roi_.store(false, std::memory_order_release); }
    uint64_t begin(uint32_t core, uint64_t cycle) {   // the core's thread, before the access is charged
        PerCore& p = c_[core]; std::lock_guard<std::mutex> g(p.mx);
        Access a; a.disp = a.comp = a.disp0 = a.comp0 = cycle; a.dly = p.dly; p.a.push_back(a);
        Capture& cp = capture(); if (cp.active) { cp.hit = true; cp.core = core; cp.seq = p.next; }
        return p.next++;
    }
    void record(uint32_t core, uint64_t seq, uint64_t disp, uint64_t comp, bool waits) {   // the core, once it has the answer
        if (core >= n_) return;
        PerCore& p = c_[core]; std::lock_guard<std::mutex> g(p.mx);
        if (Access* a = at(p, seq)) { a->disp = a->disp0 = disp; a->comp = a->comp0 = comp; a->waits = waits; a->known = true; }
    }
    void route(uint32_t core, uint64_t seq, Route r, int64_t ref1024, uint64_t stamp) {   // the network goes before the memory
        if (core >= n_) return;
        PerCore& p = c_[core]; std::lock_guard<std::mutex> g(p.mx);
        Access* a = at(p, seq); if (!a) return;
        if (r == R_NET || a->route == R_NONE) a->route = r;
        if (ref1024) a->ref1024 = ref1024;
        if (stamp) a->stamp = stamp;
    }
    bool read(uint32_t core, uint64_t seq, Access& out) {
        if (core >= n_) return false;
        PerCore& p = c_[core]; std::lock_guard<std::mutex> g(p.mx);
        const Access* a = at(p, seq); if (!a) return false;
        out = *a; return true;
    }
    void delayed(uint32_t core, int64_t d) { if (core < n_) { PerCore& p = c_[core]; std::lock_guard<std::mutex> g(p.mx); p.dly += d; } }   // OOOCore::addDelay: nothing under way moves
    void settled(uint32_t core, uint64_t now, uint64_t d) {   // OOOCore::settleDelay: what lies ahead of the clock moves with it
        if (!d || core >= n_) return;
        PerCore& p = c_[core]; std::lock_guard<std::mutex> g(p.mx);
        const uint64_t end = p.base + p.a.size(); if (p.open < p.base) p.open = p.base;
        while (p.open < end) { const Access& a = p.a[(size_t)(p.open - p.base)]; if (a.disp > now || a.comp > now) break; p.open++; }
        for (uint64_t i = p.open; i < end; i++) { Access& a = p.a[(size_t)(i - p.base)]; if (a.disp > now) a.disp += d; if (a.comp > now) a.comp += d; }
        p.dly += (int64_t)d;
    }
    void prune(uint32_t core, uint64_t upTo, uint64_t now) {
        if (core >= n_) return;
        PerCore& p = c_[core]; std::lock_guard<std::mutex> g(p.mx);
        while (!p.a.empty() && p.base < upTo && p.a.front().disp <= now && p.a.front().comp <= now) { p.a.pop_front(); p.base++; }
    }
};

/* The replay's clock: an access goes when its tick has come, not before (what is still to end can move its start) */
struct Due { double tpc = 1.0, t0 = 0.0, off = 0.0; uint64_t cur = 0, at = 0; uint64_t tick(double t) const { const double x = (t + off) * tpc + t0; return x > 0.0 ? (uint64_t)x : 0; } };

/* an instruction fetch is on its way through the caches: its line has a miss buffer of the L1I, none of the L1D's */
inline bool& fetching() { static thread_local bool v = false; return v; }

/* What the replay asks for one access */
struct Release {
    bool go = false;
    bool full = false;       // no room: the core's outstanding accesses, the L2's queue, or the accesses kept here
    bool data = false;       // it waits for data: a younger one may go before it
    double t = 0.0;          // its start
    double shift = 0.0;      // that start less the charged one
    double lift = 0.0;       // what a fence at the region's start held it
};

/* One element: its accesses from the first one still under way */
class Line {
  public:
    static constexpr uint64_t kKept = 256;
    std::shared_ptr<uop_line::Online> eng;                       // its micro-ops
    bool on = false, started = false;                            // started: its first access went
    int64_t refDone1024 = 0, dly = 0, dlyAtEnd = 0;              // refunds of the accesses that ended; delays it was given, and at the region's end
    struct Wait { uint64_t seq; bool net; int64_t ref1024; uint64_t disp0, stamp; };
    std::deque<Wait> waiting;                                    // entered, not sent, and not in the replay's queue
    std::map<uint64_t, double> netEarly;                         // the network measured it before it was sent: measured less charged
    std::map<uint64_t, int64_t> netOut;                          // under way in the network's own loop: its refund
    uint64_t nAll = 0, nNet = 0, nUnseen = 0;                    // sent so far

    void reset() { *this = Line(); }
    double shift() const { return shift_; }                      // that of the last access sent
    bool room() const { return next_ - base_ < kKept || at_(base_).done; }
    bool entered(uint64_t seq) const { return in_.has(seq); }
    bool sent(uint64_t seq) const { return out_.has(seq); }
    uint64_t enterSeq() const { return in_.next; }
    void pass(uint64_t seq) { in_.add(seq); out_.add(seq); started = true; }   // not one of the core's
    uint64_t keepFrom() const { return out_.next > kKept ? out_.next - kKept : 0; }

    /* how far the core is behind its charged clock */
    double behind() const {
        if (eng && eng->R.clk && eng->over()) return (double)eng->base.cur - (double)*eng->R.clk;
        return is(cWait_) ? eWait_ - cWait_ : is(cAll_) ? eAll_ - cAll_ : 0.0;
    }
    void enter(uint64_t seq, const Access& a) {                  // in program order
        if (next_ - base_ >= kKept) { pos_.erase(at_(base_).seq); base_++; if (first_ < base_) first_ = base_; }
        Entry& e = at_(next_); e = Entry(); const int64_t since = dly - a.dly;
        e.seq = seq; e.waits = a.waits; e.disp = (double)a.disp; e.comp = (double)a.comp;
        e.uDisp = (double)(since - (int64_t)(a.disp - a.disp0)); e.uComp = (double)(since - (int64_t)(a.comp - a.comp0));
        e.end0 = e.comp + e.uComp; e.dur = e.end0 - (e.disp + e.uDisp);
        pos_[seq] = next_++; in_.add(seq);
    }
    /* minT: no earlier than this. due: the replay's clock; without it the access goes as soon as its start is known. */
    Release release(uint64_t seq, double minT, Due* due) {
        Release r; Entry& e = at_(pos_.at(seq)); uint64_t D = 0;
        int st = eng->start((int64_t)seq, D);
        if (st < 0) { D = (uint64_t)std::max(0.0, e.disp + e.uDisp + shift_); st = 1; }   // not in its record: as far behind as the one before
        if (st != 1) { r.data = st == 0; return r; }             // else nothing younger can be known either
        double t = (double)D; e.lift = minT > t ? minT - t : 0.0; t += e.lift;
        if (due) { const uint64_t k = due->tick(t); if (k > due->cur) { due->at = k; r.data = true; return r; } }
        eng->send((int64_t)seq, D); out_.add(seq); started = true; nAll++;
        e.sent = true; e.t = t; shift_ = (t - e.disp) - e.uDisp;
        while (first_ < next_ && at_(first_).sent) first_++;
        r.go = true; r.t = t; r.shift = shift_; r.lift = e.lift; return r;
    }
    void ended(uint64_t seq, double extra, int64_t ref1024) {    // the core has its data; extra: measured less charged
        refDone1024 += ref1024;
        const auto p = pos_.find(seq); if (p == pos_.end()) return;
        Entry& e = at_(p->second); const double t = e.t + e.dur + extra; eng->done((int64_t)seq, extra + e.lift);
        e.done = true; eAll_ = std::max(eAll_, t); cAll_ = std::max(cAll_, e.end0);
        if (e.waits) { eWait_ = std::max(eWait_, t); cWait_ = std::max(cWait_, e.end0); }
    }
    /* the core was given d cycles at its cycle now (kNone: addDelay, nothing under way moved) */
    void delayed(uint32_t d, double now) {
        if (!d) return;
        const bool all = !is(now); dly += (int64_t)d; shift_ -= d;
        for (uint64_t p = base_; p < next_; p++) {
            Entry& e = at_(p); e.end0 += d;
            if (!all && e.disp > now) e.disp += d; else if (!e.sent) e.uDisp += d;
            if (!all && e.comp > now) e.comp += d; else if (!e.sent) e.uComp += d;
        }
        if (is(cWait_)) cWait_ += d;
        if (is(cAll_)) cAll_ += d;
    }
    double owed(int64_t used1024, int64_t dlyAfter = 0) const { return behind() + (double)(used1024 - refDone1024) / 1024.0 + (double)dlyAfter; }   // refunds taken by accesses still under way included
    double handOver(int64_t dlyTot) const { return behind() - (double)refDone1024 / 1024.0 + (double)dlyTot; }   // the balance rule's own ledger, going on from here

    /* the network's own loop. False: it measured the access before the access was sent */
    bool netDone(uint64_t seq, double extra) {
        const auto p = netOut.find(seq); if (p == netOut.end()) { if (!out_.has(seq)) netEarly[seq] = extra; return false; }
        const int64_t ref = p->second; netOut.erase(p); ended(seq, extra, ref); return true;
    }
    bool netSent(uint64_t seq, int64_t ref1024) {                // true: under way
        nNet++; const auto p = netEarly.find(seq);
        if (p == netEarly.end()) { netOut[seq] = ref1024; return true; }
        const double x = p->second; netEarly.erase(p); ended(seq, x, ref1024); return false;
    }
    size_t netFlush() {                                          // those the region's end cut off: as charged
        const auto v = std::move(netOut); netOut.clear(); for (const auto& n : v) ended(n.first, 0.0, n.second); return v.size();
    }

  private:
    struct Entry { uint64_t seq = 0; bool waits = false, sent = false, done = false; double disp = 0, comp = 0, uDisp = 0, uComp = 0 /* delays not in disp, comp */, end0 = 0, dur = 0, lift = 0, t = 0; };
    struct Seen { uint64_t next = 0; std::set<uint64_t> more; bool has(uint64_t s) const { return s < next || more.count(s); }
                  void add(uint64_t s) { if (s == next) { next++; while (!more.empty() && *more.begin() == next) { more.erase(more.begin()); next++; } } else if (s > next) more.insert(s); } };
    std::vector<Entry> ring_ = std::vector<Entry>(kKept); std::unordered_map<uint64_t, uint64_t> pos_; uint64_t base_ = 0, next_ = 0, first_ = 0; Seen in_, out_;
    double shift_ = 0.0, eWait_ = kNone, cWait_ = kNone, eAll_ = kNone, cAll_ = kNone;
    Entry& at_(uint64_t p) { return ring_[p % kKept]; }
    const Entry& at_(uint64_t p) const { return ring_[p % kKept]; }
};

}  // namespace one_line

/* uop_line.h (1.14.72): the out-of-order core's own rules (ooo_core.cpp, OOOCore::bbl), run again on a record of its micro-ops with other latencies.
 * The core model computes every time in program order from known latencies. Inside the DRAM replay the latencies of the accesses under way are not known yet: they are
 * kFar ("later than anything known"), what hangs on them is kFar too, and the rest goes on as far as the rules allow. Nothing here is fitted: the same latencies give the
 * same times as the core, to the cycle. simulation.ooo_replay: core uses it (one_line.h). */
#pragma once
#include <stdint.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace uop_line {

static constexpr uint64_t kFar = 1ull << 60;
static constexpr uint32_t kOld = 0xffff;   // a register nothing on the record wrote, or so far back that it is long over
inline bool far_(uint64_t t) { return t >= kFar; }

enum Op : uint8_t { OP_UOP = 0, OP_BEND, OP_IFETCH, OP_FEND, OP_WPATH, OP_IDLE, OP_SHIFT, OP_DRAIN0, OP_DRAIN, OP_SYN0, OP_SYN, OP_SYN1, OP_MARK /* another core can wait for this point */, OP_WAIT /* until core src[0] was at its mark, record rel */ };
enum Type : uint8_t { T_GEN = 0, T_LOAD, T_STORE, T_STADDR, T_FENCE };
enum Kind : uint8_t { K_LFENCE = 1, K_MFENCE, K_SFENCE, K_STATE /* XSAVE, XRSTOR */, K_FLUSH, K_PREFETCH };
enum Flag : uint8_t { F_FUSED = 1, F_FILL = 2, F_ADDR = 4, F_COND = 8, F_IND = 16, F_KIND = 32 /* an explicit fence, a flush or a prefetch: av says which, x its residual cost */, F_LINE = 64 /* sets the line's arrival */, F_DISS = 128 /* a store's data half takes an issue slot of its own */ };

struct Rec {   // 32 bytes: another thread writes them, and every one is read from its cache
    uint8_t op = OP_UOP, type = T_GEN, slots = 0, flags = 0;
    uint16_t lat = 0, dec = 0;       // latency; cycles the decoder adds before it
    uint32_t ports = 0;              // port mask; OP_IDLE, OP_SHIFT, OP_SYN1: cycles
    uint32_t data = 0;               // a store's data half: its port mask
    uint16_t src[3] = {0, 0, 0};     // how many records back its sources were made (0: none, kOld: too far to matter)
    uint16_t av = 0, fw = 0;         // how many records back the fill of its line / the store it forwards from is
    uint8_t early = 0;               // cycles the third source is forwarded early (accumulator)
    uint8_t out = 0;                 // 1: an access that went out, x is its number in the recorder's table
    uint32_t x = 0;                  // a fill that did not go out: response minus start, as charged
    void mark(uint64_t m) { data = (uint32_t)m; x = (uint32_t)(m >> 32); }   // OP_WAIT: the record of core src[0] it waits for
    uint64_t mark() const { return ((uint64_t)x << 32) | data; }
};
static_assert(sizeof(Rec) == 32, "a record is half a cache line");

/* What an access that went out has besides */
struct Acc {
    int64_t seq; uint64_t i;         // its number; its record
    uint64_t rel;                    // the start it was sent with (0: not sent)
    uint32_t clat, mlat;             // response minus start, as charged; as measured, ~0: not known yet
};

struct Cfg {
    uint32_t rob = 128, lq = 32, sq = 32, win = 36, fb = 0, hit = 0, gap = 8;
    uint32_t drain = 0;              // stores leave the reorder buffer before their line is written
    uint64_t cur = 0, dec = 0;       // the clock and the decode cursor at the start
};

template <uint32_t SZ, uint32_t W> struct Retire {   // ReorderBuffer
    uint64_t buf[SZ]; uint64_t last; uint32_t cnt, idx, sz;
    void init(uint32_t n) { memset(buf, 0, sizeof(buf)); last = 0; cnt = 1; idx = 0; sz = n; }
    uint64_t min() const { return buf[idx]; }
    void put(uint64_t t) {
        if (t <= last) { if (cnt == W) { last++; cnt = 0; } else cnt++; } else { last = t; cnt = 1; }
        buf[idx++] = last; if (idx == sz) idx = 0;
    }
    void hold(uint64_t c) { for (uint32_t i = 0; i < sz; i++) if (buf[i] < c) buf[i] = c; }   // no entry is free before c
    void copy(const Retire& o) { memcpy(buf, o.buf, o.sz * sizeof(uint64_t)); last = o.last; cnt = o.cnt; idx = o.idx; sz = o.sz; }
};
template <uint32_t SZ> struct Queue {   // CycleQueue
    uint64_t buf[SZ]; uint32_t idx, sz;
    void init(uint32_t n) { memset(buf, 0, sizeof(buf)); idx = 0; sz = n ? n : 1; }
    uint64_t min() const { return buf[idx]; }
    void put(uint64_t t) { buf[idx++] = t; if (idx == sz) idx = 0; }
    void copy(const Queue& o) { memcpy(buf, o.buf, o.sz * sizeof(uint64_t)); idx = o.idx; sz = o.sz; }
};

struct Window {   // WindowStructure: the micro-ops scheduled in the cycles still ahead, and the ports they take
    struct Cyc { uint64_t t; uint32_t occ, count; };
    std::vector<Cyc> q; uint32_t head = 0, n = 0, nFar = 0, size = 36;
    void init(uint32_t s) { q.clear(); head = 0; n = nFar = 0; size = s; }
    void copy(const Window& o) { q.assign(o.q.begin() + o.head, o.q.end()); head = 0; n = o.n; nFar = o.nFar; size = o.size; }
    void to(uint64_t cur) {   // the clock is at cur: what was scheduled before has left
        while (head < q.size() && q[head].t < cur) { n -= q[head].count; head++; }
        if (head > 64 && head * 2 > q.size()) { q.erase(q.begin(), q.begin() + head); head = 0; }
    }
    void shift(uint64_t d) { for (size_t i = head; i < q.size(); i++) q[i].t += d; }
    /* wait for a free place; false: only an access under way can free one */
    bool room(uint64_t& cur, bool& guess) {
        while (n + nFar >= size) {
            if (head >= q.size()) return false;
            if (nFar) guess = true;   // one of those that wait may leave earlier
            cur = q[head].t + 1; to(cur);
        }
        return true;
    }
    uint32_t place(uint64_t& t, uint32_t mask, bool counts) {
        size_t i = head;
        { size_t lo = head, hi = q.size(); while (lo < hi) { const size_t m = (lo + hi) / 2; if (q[m].t < t) lo = m + 1; else hi = m; } i = lo; }
        for (;; i++, t++) {
            if (i >= q.size() || q[i].t != t) { q.insert(q.begin() + i, Cyc{t, 0, 0}); }
            const uint32_t a = ~q[i].occ & mask;
            if (counts) { if (a) { const uint32_t p = (uint32_t)__builtin_ffs((int)a) - 1; q[i].occ |= 1u << p; q[i].count++; n++; return p; } }
            else { q[i].occ |= mask; if (a) return 0; }
        }
    }
};

struct State {
    uint64_t cur, dec, fetch, lastCommit, lastStAddr, lastStCommit, side; uint32_t issued, reads; bool guess;
    Retire<512, 4> rob; Retire<256, 4> lq, sq; Queue<28> uq; Queue<64> fb; Window w;
    void init(const Cfg& c) {
        cur = c.cur; dec = c.dec; fetch = lastCommit = lastStAddr = lastStCommit = side = 0; issued = reads = 0; guess = false;
        rob.init(c.rob); lq.init(c.lq); sq.init(c.sq); uq.init(28); fb.init(c.fb); w.init(c.win);
    }
    void copy(const State& o) {
        cur = o.cur; dec = o.dec; fetch = o.fetch; lastCommit = o.lastCommit; lastStAddr = o.lastStAddr; lastStCommit = o.lastStCommit; side = o.side;
        issued = o.issued; reads = o.reads; guess = o.guess; rob.copy(o.rob); lq.copy(o.lq); sq.copy(o.sq); uq.copy(o.uq); fb.copy(o.fb); w.copy(o.w);
    }
};

/* What a record gave: D start, C ready, L arrival of its line, V time a store's bytes are there */
struct Out { uint64_t D = 0, C = 0, L = 0, V = 0; };

/* Record i of the program, applied to s. out(k): the result of record k (all zero when it is long over); lat(rec): response minus start of a fill, kFar if not known yet.
 * False: the front end stands until an access under way ends; s is then not usable any more. */
template <typename OutFn, typename LatFn>
inline bool step(State& s, const Cfg& c, uint64_t i, const Rec& r, OutFn&& out, LatFn&& lat, Out& o) {
    auto back = [&](uint32_t d) -> const Out* { return d && d != kOld ? out(i - d) : nullptr; };
    auto touch = [&](uint64_t D) -> uint64_t {   // the L1 and what is behind it: the response
        if (r.flags & F_FILL) { const uint64_t l = lat(r); const uint64_t R = far_(l) || far_(D) ? kFar : D + l; o.L = R; return R; }
        const Out* f = back(r.av); return f ? std::max(D, f->L) : D;
    };
    auto buffer = [&](uint64_t D, uint64_t R) -> uint64_t {   // the L1D's fill buffers
        if (c.fb && (r.flags & F_FILL) && R > D + c.hit) { const uint64_t f = s.fb.min(); if (f > D) R = far_(f) || far_(R) ? kFar : R + (f - D); s.fb.put(R); }
        return R;
    };
    auto fwd = [&](uint64_t t) -> uint64_t { const Out* f = back(r.fw); return f ? std::max(t, f->V) : t; };
    o = Out();
    switch (r.op) {
    case OP_UOP: {
        s.dec = std::max(s.dec + r.dec, s.uq.min());
        if (s.dec > s.cur) { if (far_(s.dec)) return false; s.cur = s.dec; s.w.to(s.cur); s.issued = 0; s.reads = 0; }
        s.uq.put(s.cur);
        if (!(r.flags & F_FUSED)) { if (s.issued >= 4) { s.issued = 0; s.reads = 0; s.cur++; s.w.to(s.cur); } s.issued++; }
        uint64_t in[3]; for (int k = 0; k < 3; k++) { const Out* p = r.src[k] == kOld ? nullptr : back(r.src[k]); in[k] = p ? p->C : r.src[k] ? 0 : s.cur; }
        s.reads += (in[0] < s.cur) + (in[1] < s.cur) + (in[2] < s.cur);
        if (s.reads > 3) { s.reads -= 3; s.issued = 0; s.cur++; s.w.to(s.cur); }
        const uint64_t c3 = s.cur;
        if (r.early && !far_(in[2])) in[2] = in[2] > r.early ? in[2] - r.early : 0;
        uint64_t D = std::max(std::max(in[0], std::max(in[1], in[2])), std::max(s.rob.min(), c3) + 6);
        if (!s.w.room(s.cur, s.guess)) return false;
        if (far_(D)) s.w.nFar++;
        else {
            if (D < s.cur) D = s.cur;
            const uint32_t p = s.w.place(D, r.ports, true);
            uint64_t e = D + 1; for (uint32_t k = 0; k < r.slots; k++, e++) s.w.place(e, 1u << p, false);
        }
        if (r.data) {
            if (!s.w.room(s.cur, s.guess)) return false;
            if (far_(D)) s.w.nFar++; else { uint64_t t = std::max(D, s.cur); s.w.place(t, r.data, true); D = std::max(D, t); }
            if (r.flags & F_DISS) s.issued++;
        }
        if (s.cur > c3) { s.issued = 0; s.reads = 0; }
        uint64_t C;
        if (r.type == T_LOAD) {
            D = std::max(std::max(D, s.lq.min()), s.lastStAddr + 1);
            C = r.flags & F_KIND ? D + 1 : D;
            if (r.flags & F_ADDR) C = fwd(buffer(D, touch(D)) + c.hit);
            s.lq.put(C);
        } else if (r.type == T_STORE) {
            D = std::max(std::max(D, s.sq.min()), s.lastStAddr + 1);
            uint64_t V = r.flags & F_KIND ? D + r.lat + r.x : D;
            if (r.flags & F_ADDR) V = buffer(D, touch(D)) + c.hit;
            o.V = V; s.lastStCommit = std::max(s.lastStCommit, V); s.sq.put(V);
            C = c.drain ? D + 1 : V;
        } else if (r.type == T_STADDR) {
            C = D + r.lat; s.lastStAddr = std::max(s.lastStAddr, C);
        } else {
            C = D + r.lat;
            if (r.type == T_FENCE && !(r.flags & F_KIND)) s.lastStAddr = std::max(C, std::max(s.lastStAddr, s.lastStCommit + r.lat));
            else if (r.type == T_FENCE) switch (r.av) {   // as the core's (OOOCore::bbl, UOP_FENCE)
                case K_LFENCE: C = std::max(C, s.rob.last) + r.x; s.dec = far_(C) ? kFar : std::max(s.dec, C > 6 ? C - 6 : 0); break;
                case K_MFENCE: C = std::max(C, std::max(std::max(s.lq.last, s.sq.last), s.lastStCommit)) + r.x; s.lastStAddr = std::max(s.lastStAddr, C); break;
                case K_SFENCE: C = std::max(C, std::max(s.sq.last, s.lastStCommit)) + r.x; s.sq.hold(C); break;
                default: if (r.x) s.dec = std::max(s.dec, s.cur + r.x); break;
            }
        }
        s.rob.put(C); s.lastCommit = C; o.D = D; o.C = C;
        return true; }
    case OP_BEND:
        s.fetch = r.flags & F_COND ? s.lastCommit + c.gap : s.dec - 3;
        if (r.flags & F_IND) s.fetch = std::max(s.fetch, s.lastCommit + c.gap);
        return true;
    case OP_IFETCH: { o.D = s.cur; const uint64_t R = touch(s.cur); o.C = R; s.fetch = far_(R) ? kFar : s.fetch + (R - s.cur); return true; }
    case OP_WPATH: o.D = s.cur; o.C = touch(s.cur); return true;
    case OP_FEND: s.dec++; if (s.fetch + 3 > s.dec) s.dec = s.fetch + 3; s.lastCommit = 0; return true;
    case OP_IDLE: s.cur += r.ports; s.dec += r.ports; s.w.to(s.cur); if (!(r.flags & F_FUSED)) { s.issued = 0; s.reads = 0; } return true;   // F_FUSED: a parked rank's (its counts stay)
    case OP_MARK: o.D = s.cur; return true;
    case OP_WAIT: {
        uint64_t t = lat(r); if (far_(t)) return false;
        if (r.src[1]) { const Out* own = back(r.src[1]); t = own && own->D ? t + s.side - own->D : 0; }   // a barrier's release: as if it had waited for that arrival at the counter (OP_SYN0 before the first keeps the clock)
        if (t > s.cur) { s.dec += t - s.cur; s.cur = t; s.w.to(s.cur); s.issued = 0; s.reads = 0; }
        o.D = s.cur; return true; }
    case OP_SHIFT: s.cur += r.ports; s.dec += r.ports; s.w.shift(r.ports); return true;
    case OP_DRAIN0: s.side = std::max(s.lastCommit, s.cur); return true;
    case OP_DRAIN: {
        const bool held = r.type != T_GEN;   // a REP string's line (OOOCore::repHeldAccess): it holds what any other access holds
        const uint64_t D = held ? std::max(s.side, std::max(r.type == T_STORE ? s.sq.min() : s.lq.min(), s.rob.min())) : s.side;
        o.D = D; o.C = (held ? buffer(D, touch(D)) : touch(D)) + c.hit;
        if (r.type == T_STORE) { o.V = o.C; s.sq.put(o.C); s.rob.put(c.drain ? D + 1 : o.C); s.lastStCommit = std::max(s.lastStCommit, o.C); }
        else if (held) { s.lq.put(o.C); s.rob.put(o.C); }
        s.lastCommit = std::max(s.lastCommit, o.C); return true; }
    case OP_SYN0: s.side = s.cur; return true;
    case OP_SYN: o.D = s.side; o.C = touch(s.side) + c.hit; if (r.type == T_STORE) o.V = o.C; s.side = std::max(s.side, o.C); return true;
    case OP_SYN1: {
        const uint64_t e = std::max(s.side, s.cur + r.ports); if (far_(e)) return false;
        s.w.shift(e - s.cur); s.dec += e - s.cur; s.cur = e; s.lastCommit = e; return true; }
    }
    return true;
}

/* The record a core keeps while it runs */
struct Recorder {
    std::atomic<bool> on{false}, want{false};                    // it is kept; it starts with the core's next block
    uint32_t gen = 0;                                            // which recording this is: a mark of an earlier one is over
    std::atomic<bool> odd{false};                                // it holds something this file has no rule for
    uint64_t tagged(uint64_t i) const { return ((uint64_t)gen << 48) | i; }
    Cfg cfg; std::vector<Rec> v; uint64_t base = 0;
    const uint64_t* clk = nullptr;                               // the core's clock
    uint64_t endI = ~0ull, endClk = 0;                           // the region's end: the records before it, the clock there
    bool wOn = false, mute = false; uint32_t wCore = 0; uint64_t wMark = 0;   // the wait that comes next
    std::vector<Acc> acc; uint32_t accBase = 0;                  // its accesses that went out; the number of the first one kept
    uint64_t reg[1024], fwd[32]; std::vector<uint64_t> dl, il;   // number + 1 of the record that made it
    uint64_t next() const { return base + v.size(); }
    uint32_t back(uint64_t k1) const { if (!k1) return 0; const uint64_t d = next() - (k1 - 1); return d < kOld ? (uint32_t)d : kOld; }
    Rec& at(uint64_t i) { return v[i - base]; }
    Acc& acc_(const Rec& r) { return acc[(uint32_t)(r.x - accBase)]; }
    uint64_t flat(const Rec& r) { if (!r.out) return r.x; const uint32_t m = acc_(r).mlat; return m == ~0u ? kFar : m; }   // a fill's response minus start, kFar: not known yet
    /* A thread that sleeps leaves its core, and the core joins again at the beginning of the phase it is woken in: its clock moves by whole phases of the run, not by the time it slept. A release of
     * another core that follows says how long it slept (wait); without one the clock's move is all there is, and it becomes idle time with the next record. */
    uint64_t slept = 0;
    void woke() { const uint64_t n = slept; slept = 0; if (n) op(OP_IDLE, n); }
    void add(const Rec& r) { v.push_back(r); }
    Acc* find(int64_t seq) {
        auto p = std::lower_bound(acc.begin(), acc.end(), seq, [](const Acc& a, int64_t q) { return a.seq < q; }); return p == acc.end() || p->seq != seq ? nullptr : &*p;
    }
    void drop(uint64_t upTo) {   // records before upTo are over
        if (upTo < base + 8192) return;
        v.erase(v.begin(), v.begin() + (upTo - base)); base = upTo;
        size_t k = 0; while (k < acc.size() && acc[k].i + 65536 < upTo) k++;
        if (k >= 1024) { acc.erase(acc.begin(), acc.begin() + k); accBase += (uint32_t)k; }
    }
    void start(const Cfg& c) { cfg = c; v.clear(); acc.clear(); accBase = 0; base = 0; memset(reg, 0, sizeof(reg)); memset(fwd, 0, sizeof(fwd)); std::fill(dl.begin(), dl.end(), 0); std::fill(il.begin(), il.end(), 0); wOn = mute = false; slept = 0; endI = ~0ull; endClk = 0; gen = (gen + 1) & 0x7fff; odd = false; on = true; }
    void stop() { on = false; want = false; }
    uint64_t& line(std::vector<uint64_t>& t, uint32_t set) { if (set >= t.size()) t.resize(set + 1, 0); return t[set]; }
    uint64_t mark(uint64_t now) { (void)now; if (slept) woke(); Rec r; r.op = OP_MARK; v.push_back(r); return tagged(next() - 1); }
    void wait(uint64_t now, uint64_t to) { slept = 0; Rec r; r.op = OP_WAIT; r.src[0] = (uint16_t)wCore; r.mark(wMark); r.ports = to > now ? (uint32_t)(to - now) : 0; v.push_back(r); wOn = false; }
    void join(uint32_t core, uint64_t mark, uint64_t own) { Rec r; r.op = OP_WAIT; r.src[0] = (uint16_t)core; r.mark(mark); if (own >> 48 != gen) return; r.src[1] = (uint16_t)back((own & ((1ull << 48) - 1)) + 1); if (r.src[1]) v.push_back(r); }
    void op(uint8_t k, uint64_t n = 0, uint8_t fl = 0) { if (slept) woke(); Rec r; r.op = k; r.flags = fl; for (; n > 0xffffffffull; n -= 0xffffffffull) { r.ports = 0xffffffffu; v.push_back(r); } r.ports = (uint32_t)n; v.push_back(r); }
    /* an access of the micro-op being recorded: fill: it went past the filter; same: the filter held the line already (a store's upgrade does not move its arrival) */
    void access(Rec& r, std::vector<uint64_t>& t, uint32_t set, bool fill, bool same, uint64_t clat, int64_t seq) {
        r.flags |= F_ADDR; uint64_t& a = line(t, set);
        if (fill) { r.flags |= F_FILL; r.x = (uint32_t)clat; if (seq >= 0) { r.out = 1; r.x = accBase + (uint32_t)acc.size(); acc.push_back(Acc{seq, next(), 0, (uint32_t)std::min<uint64_t>(clat, 0xfffffffeu), ~0u}); } if (!same) { r.flags |= F_LINE; a = next() + 1; } }
        else r.av = (uint16_t)back(a);
    }
};

inline std::vector<Recorder*>& all() { static std::vector<Recorder*>* v = new std::vector<Recorder*>(); return *v; }   // per core; nullptr: none

/* The engine beside the replay: the latencies come one by one. Up to `bi` everything is final; from there on the front end is run again whenever a latency becomes known.
 * A core that waits for another one takes the time of that one's mark: the final part only a final one, the front what is known as things stand (`prov`: what it took; if that
 * moves, the front is run again). One thread at a time (the replay's lock, at the barriers). */
struct Online {
    static constexpr uint64_t kOut = 8192, kOutMax = 1ull << 18;   // results kept: at first, at most
    static constexpr uint64_t kFront = kOut / 2;   // the front goes no further ahead of the final part than this, unless the memory's clock cannot go on without (grow)
    uint64_t cap = kOut, front = kFront;           // now; what is further back than cap / 2 is over, or in `late`
    std::map<uint64_t, Out> late;                  // a line or a store that is still on its way when its result leaves the ring
    struct Prov { uint32_t core; uint64_t mark, t; };
    Recorder& R; State base, work; uint64_t bi = 0, wi = 0; bool begun = false, dirty = true, stands = false, limit = false, same = false /* work is still to be copied from base */; std::vector<Out> outs; Out none;
    bool busy = false, baseWaits = false, workWaits = false, endSet = false; uint64_t endCur = 0, seen = 0, fresh = 0; std::vector<Prov> prov; std::vector<std::pair<uint64_t, uint64_t>> marks;
    uint64_t runs = 0, steps = 0, moved = 0, sent = 0; int64_t movedBy = 0; int64_t movedMax = 0;   // sent with another start than the final one
    explicit Online(Recorder& r) : R(r), outs(kOut) {}
    static uint64_t& gen() { static uint64_t g = 1; return g; }      // something became known
    static bool& loop() { static bool h = false; return h; }         // a core was asked while it was itself asking
    static std::vector<std::shared_ptr<Online>>& line() { static auto* v = new std::vector<std::shared_ptr<Online>>(); return *v; }
    static std::shared_ptr<Online> of(uint32_t c) {
        auto& l = line(); if (c >= all().size() || !all()[c] || !all()[c]->on) return nullptr;
        if (c >= l.size()) l.resize(all().size());
        if (!l[c]) l[c] = std::make_shared<Online>(*all()[c]);
        return l[c];
    }
    /* the clock of core c at its mark m, kFar: not known yet */
    static uint64_t when(const Rec& r, bool fin) { auto o = of(r.src[0]); return o ? o->at(r.mark(), fin) : 0; }   // no record any more, or not yet in this region: the mark is of an earlier one
    uint64_t at(uint64_t m, bool fin) {
        if (m >> 48 != R.gen) return 0;   // of an earlier region: over
        m &= (1ull << 48) - 1; refresh();
        if (m < bi) { auto p = std::lower_bound(marks.begin(), marks.end(), std::make_pair(m, (uint64_t)0)); return p != marks.end() && p->first == m ? p->second : 0; }
        return !fin && m < wi ? outs[m & (cap - 1)].D : kFar;
    }
    bool one(State& s, uint64_t i, bool fin) {
        auto out = [this, i](uint64_t k) -> const Out* {
            if (!late.empty()) { const auto l = late.find(k); if (l != late.end()) return &l->second; }
            return i - k < cap / 2 ? &outs[k & (cap - 1)] : &none; };
        auto lat = [this, fin](const Rec& r) -> uint64_t {
            if (r.op != OP_WAIT) return R.flat(r);
            const uint64_t t = when(r, fin); if (!fin) { if (far_(t)) workWaits = true; else prov.push_back(Prov{r.src[0], r.mark(), t}); } return t; };
        const Rec& rec = R.at(i); __builtin_prefetch(&rec + 24); steps++; return step(s, R.cfg, i, rec, out, lat, outs[i & (cap - 1)]);
    }
    void refresh() {
        if (busy) { loop() = true; return; }
        if (begun && !dirty && fresh == gen() && seen == R.next()) return;
        const bool h = loop(); loop() = false; busy = true; run(); busy = false;
        if (!loop()) { fresh = gen(); seen = R.next(); }
        loop() = loop() || h;
    }
    void run() {
        const uint64_t end = R.next();
        if (!begun) { base.init(R.cfg); begun = true; bi = R.base; dirty = true; }
        if (!dirty && baseWaits && !far_(when(R.at(bi), true))) dirty = true;
        if (!dirty && wi == bi && bi < end && !baseWaits) { const Rec& r = R.at(bi); if (!(r.flags & F_FILL) || r.op == OP_WAIT || R.flat(r) != kFar) dirty = true; }   // nothing is open before the new records: they are final at once
        if (!dirty) for (const Prov& p : prov) { auto o = of(p.core); if (!o || o->at(p.mark, false) != p.t) { dirty = true; break; } }
        const uint64_t b0 = bi, w0 = wi; const bool d0 = dirty;
        if (dirty) {
            runs++; wi = bi; baseWaits = false;
            while (bi < end) {
                if (bi == R.endI) { endCur = base.cur; endSet = true; }
                const Rec& r = R.at(bi); if ((r.flags & F_FILL) && r.op != OP_WAIT && R.flat(r) == kFar) break;
                if (r.op == OP_WAIT && far_(when(r, true))) { baseWaits = true; break; }
                if (bi >= cap / 2) {   // the oldest result leaves
                    const Out& old = outs[(bi - cap / 2) & (cap - 1)];
                    if (std::max(old.L, old.V) > base.cur) {
                        if (late.size() >= 4096) for (auto l = late.begin(); l != late.end();) l = std::max(l->second.L, l->second.V) <= base.cur ? late.erase(l) : std::next(l);
                        late[bi - cap / 2] = old;
                    }
                }
                one(base, bi, true); base.guess = false; if (r.out && R.acc_(r).rel) { const int64_t d = (int64_t)(outs[bi & (cap - 1)].D - R.acc_(r).rel); if (d) { moved++; movedBy += d < 0 ? -d : d; movedMax = std::max(movedMax, d < 0 ? -d : d); } }
                if (r.op == OP_MARK) { if (marks.size() > 2000000) marks.erase(marks.begin(), marks.begin() + 1000000); marks.emplace_back(bi, base.cur); }
                bi++; wi = bi;
            }
            if (bi == R.endI) { endCur = base.cur; endSet = true; }
            if (bi != b0) front = kFront;
            same = true; wi = bi; dirty = false; stands = limit = workWaits = false; prov.clear();
            R.drop(bi);
        }
        if (workWaits) { workWaits = false; stands = false; }   // it stood at a wait: the clock did not move there
        while (!stands && wi < end) { if (same) { work.copy(base); same = false; } if (wi - bi >= front) { stands = limit = true; break; } if (one(work, wi, false)) wi++; else stands = true; }
        if (d0 || bi != b0 || wi != w0) gen()++;
    }
    /* -1: not one of its accesses; 2: the front end is not there yet; 0: it waits for an access under way; 1: known as things stand: a latency still to come can move it (an older micro-op takes its port) until the clock is there */
    int start(int64_t seq, uint64_t& D) {
        const Acc* a = R.find(seq); if (!a) return -1; const uint64_t i = a->i;
        refresh();
        if (i >= wi) return 2;
        D = outs[i & (cap - 1)].D; return far_(D) ? 0 : 1;
    }
    bool over() { refresh(); return bi == R.next(); }   // all it has recorded is known
    bool ended() { refresh(); if (!endSet && begun && bi == R.endI) { endCur = base.cur; endSet = true; } return endSet; }   // all up to the region's end
    /* the memory's clock stands at the front's, and what the final part waits for ends later: the front has to look further. False: far enough, the clock goes on */
    bool grow() {
        if (!limit || cap >= kOutMax) return false;
        std::vector<Out> n(cap * 2); for (uint64_t k = wi > cap ? wi - cap : 0; k < wi; k++) n[k & (cap * 2 - 1)] = outs[k & (cap - 1)];
        outs.swap(n); cap *= 2; front = cap / 2; stands = limit = false; fresh = 0; gen()++; return true;
    }
    bool widen() { if (!limit) return false; if (front < cap / 2) { front = cap / 2; stands = limit = false; fresh = 0; gen()++; return true; } return grow(); }
    /* does the front end count this access's wait for a fill buffer itself (step: buffer)? */
    bool buffered(int64_t seq) const { if (!R.cfg.fb) return false; const Acc* a = R.find(seq); if (!a || a->i < R.base || a->i >= R.next()) return false; const Rec& r = R.at(a->i); return r.op == OP_UOP || (r.op == OP_DRAIN && r.type != T_GEN); }
    bool inRegion(int64_t seq) const { const Acc* a = R.find(seq); return a && a->i < R.endI; }
    void send(int64_t seq, uint64_t D) { if (Acc* a = R.find(seq)) { a->rel = D; sent++; } }
    void done(int64_t seq, double extra) {   // extra: measured minus charged
        Acc* a = R.find(seq); if (!a || a->mlat != ~0u) return;
        const double l = (double)a->clat + extra; a->mlat = l > 0 ? (uint32_t)std::min(l + 0.5, 4294967294.0) : 0; dirty = true; gen()++;
    }
    /* accesses the core has recorded and the replay has not been handed yet: the earliest start of one of them, as things stand */
    std::set<int64_t> owed; uint64_t owedVer = 0, owedKey[3] = {~0ull, 0, 0}; double owedAt = 1e18;
    void owe(int64_t seq) { owed.insert(seq); owedVer++; }
    void handed(int64_t seq) { if (owed.erase(seq)) owedVer++; }
    double nextOwed() {
        refresh();
        if (owed.empty()) return 1e18;
        if (owedKey[0] == runs && owedKey[1] == wi && owedKey[2] == owedVer) return owedAt;
        double t = 1e18; uint64_t i0 = ~0ull;
        for (const int64_t q : owed) {
            const Acc* a = R.find(q); if (!a) continue; const uint64_t i = a->i;
            if (i >= wi || (i0 != ~0ull && i > i0 + 1024)) break;   // the front end is not there; or further on than a core looks past one that waits
            if (i0 == ~0ull) i0 = i;
            const uint64_t D = outs[i & (cap - 1)].D; if (!far_(D)) t = std::min(t, (double)D);
        }
        owedKey[0] = runs; owedKey[1] = wi; owedKey[2] = owedVer; return owedAt = t;
    }
    /* the earliest start of an access the core has not recorded yet; chgEnd: the core's clock is known up to here */
    double floor(double chgEnd) {
        refresh();
        if (stands && (!limit || front >= kOutMax / 2)) return 1e18;
        const double cc = R.clk ? (double)*R.clk : chgEnd; return (double)(same ? base.cur : work.cur) + std::max(0.0, chgEnd - cc);
    }
};

/* simulation.ooo_replay: core (default) | balance */
inline bool lineOn() { static const bool on = []{ const char* e = std::getenv("PIMID_OOO_REPLAY"); return !(e && e[0] == 'b'); }(); return on; }

}  // namespace uop_line

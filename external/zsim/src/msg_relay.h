/* msg_relay.h (1.14.27): pim.relay -- a message relay in the buffer chip of each memory rank.
 *
 * Elements inside the memory (one per bank of every chip) hand messages to their own controller, which keeps them in a mailbox region
 * of the element's bank. The relay of the rank reads the elements' state on a fixed grid, gathers messages from the banks over the
 * rank's data wires (one bank of every chip at a time, a fixed granule per chip), routes them, and scatters them to their destinations'
 * banks. Messages to another rank stay in the relay's own mailbox, from where the host takes them.
 *
 * Time. All times are memory clocks after the region's begin. plan(t0, t1) runs at the end of a phase and decides what the relays do in
 * the next one, [t0, t1): a gather takes what its element had written before it starts and before t0. Each transfer is then replayed by
 * the memory controller (DramEpochReplay::relayPush), and its measured end comes back through measured(): the relay's wires are busy
 * until that moment, deliveries that nobody has taken move there, and the planned length of the next transfers follows the mean of the
 * measured ones. No configuration value has a default here: every one is the run's. */
#ifndef MSG_RELAY_H_
#define MSG_RELAY_H_
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class MsgRelay {
  public:
    static const uint32_t kMax = 64;          // the largest message, header included
    struct Cfg {
        uint32_t ranks = 0, ranksPerChannel = 1, chips = 1, banks = 1, banksPerGroup = 1;   // ranks: of the whole memory; banks: of a chip
        uint32_t granule = 0, colBytes = 0;   // bytes a transfer moves per chip; bytes one column access of one chip moves
        uint32_t stateBits = 0;
        double stateInterval = 0, minInterval = 0;                    // memory clocks; minInterval 0: auto
        double routerBytes = 0, routerDelay = 0;                      // per memory clock; memory clocks
        uint32_t bankBuffer = 0, backup = 0, rankMailbox = 0, peMailbox = 0, parallel = 1;
        bool host = false;                                            // no relay: host threads take every message from the elements' mailboxes and hand it on
        double wake = 0;                                              // memory clocks
        uint32_t rcd = 0, cl = 0, cwl = 0, bl = 0, ccdl = 0, ccds = 0, ccdlw = 0;   // ccdlw: between writes of a bank group where it differs (DDR5); 0: ccdl
        uint64_t rows = 1, outRow = 0, inRow = 0, rowCols = 1;        // where the mailboxes lie in a bank, in rows; column accesses per row
    };
    struct Loc { uint32_t rank, chip, bank; };
    struct Msg { uint32_t src = 0, dst = 0, bytes = 0; double tw = 0; uint8_t d[kMax]; };
    struct Xfer { double planned = 0, start = 0, base = 0; bool measured = false; double at = 0, told = -1; bool state = false, wr = false; };   // t = planned until measured   // at: sent with this earliest start; told: its end as the elements of a phase saw it
    struct Train { double at; uint32_t rank, bank; uint64_t row; uint32_t col, bursts; bool wr, state; uint32_t wire; std::function<void(double, double)> done; };   // wire: it starts when the last one of its rank and wire has ended; done(first, end)
    struct Stats {
        uint64_t sent = 0, delivered = 0, taken = 0, gathers = 0, scatters = 0, states = 0, pauses = 0, refused = 0, toRanks = 0, rounds = 0;
        uint64_t gBytes = 0, sBytes = 0, peakPe = 0, peakIn = 0, overIn = 0, peakBank = 0, peakBackup = 0, peakMailbox = 0;
        double late = 0, lateMax = 0, baseSum = 0, wait = 0, latency = 0; uint64_t lateN = 0;
    };

    MsgRelay(const Cfg& c, const std::vector<Loc>& loc, std::function<void(const Train&)> push) : c_(c), loc_(loc), push_(push) {
        pe_.resize(loc.size());
        rk_.resize(c.ranks);
        at_.assign((size_t)c.ranks * c.chips * c.banks, ~0u);
        for (uint32_t i = 0; i < loc.size(); i++) at_[slot(loc[i].rank, loc[i].chip, loc[i].bank)] = i;
        for (Rank& r : rk_) { r.box.resize((size_t)c.chips * c.banks); r.wires.assign(std::max(1u, c.parallel), Wire()); r.nextState = c.stateInterval; }
        bursts_ = (c.granule + c.colBytes - 1) / c.colBytes;
        const uint32_t sb = (c.stateBits + 8 * c.colBytes - 1) / (8 * c.colBytes);
        stateBursts_ = sb * c.banks;
        base_[0] = c.rcd + (double)(bursts_ - 1) * c.ccdl + c.cl + c.bl;
        if (!c_.ccdlw) c_.ccdlw = c_.ccdl;
        base_[1] = c.rcd + (double)(bursts_ - 1) * c_.ccdlw + c.cwl + c.bl;
        imin_ = c.minInterval > 0 ? c.minInterval : c.banks * (base_[0] + base_[1]);
    }
    double interval() const { return imin_; }
    double base(bool wr) const { return base_[wr]; }
    uint32_t stateBursts() const { return stateBursts_; }
    void open(uint32_t n) { open_ = std::min<uint32_t>(n, (uint32_t)pe_.size()); }
    uint32_t opened() const { return open_; }

    /* An element's side: called by its own thread during a phase. t: its clock. */
    bool send(uint32_t pe, uint32_t dst, const void* p, uint32_t bytes, double t) {
        Pe& e = pe_[pe];
        if (!bytes || bytes > kMax || dst >= pe_.size() || e.outBytes + bytes > c_.peMailbox) { e.refused++; return false; }
        Msg m; m.src = pe; m.dst = dst; m.bytes = bytes; m.tw = t; memcpy(m.d, p, bytes);
        e.out.push_back(m); e.outBytes += bytes; e.sent++;
        e.peak = std::max(e.peak, e.outBytes);
        e.waiting = false;
        return true;
    }
    /* look: 1 = messages that are there at the clock t, 0 = none. No time passes, and the element does not count as waiting */
    int look(uint32_t pe, double t, std::vector<Msg>& got, uint32_t maxBytes) {
        Pe& e = pe_[pe];
        got.clear();
        for (uint32_t n = 0; !e.in.empty() && e.in.front().x->planned + c_.wake <= t && n + e.in.front().m.bytes <= maxBytes; ) {
            n += e.in.front().m.bytes; e.latency += e.in.front().x->planned - e.in.front().m.tw;
            got.push_back(e.in.front().m); e.inBytes -= e.in.front().m.bytes; e.in.pop_front(); e.taken++;
        }
        if (got.empty()) return 0;
        e.waiting = false;
        return 1;
    }
    /* take: 1 = messages that were there at the clock t (t is moved to the delivery when it comes before end); 0 = none until end;
     * 2 = the round is over. */
    int take(uint32_t pe, double& t, double end, std::vector<Msg>& got, uint32_t maxBytes) {
        Pe& e = pe_[pe];
        got.clear();
        const double t0 = t;
        if (!e.in.empty()) {
            const double d = e.in.front().x->planned + c_.wake;
            if (d <= std::max(t, end)) {
                if (d > t) t = d;
                uint32_t n = 0;
                while (!e.in.empty() && e.in.front().x->planned + c_.wake <= t && n + e.in.front().m.bytes <= maxBytes) {
                    n += e.in.front().m.bytes; e.latency += e.in.front().x->planned - e.in.front().m.tw;
                    got.push_back(e.in.front().m); e.inBytes -= e.in.front().m.bytes; e.in.pop_front(); e.taken++;
                }
                e.wait += t - t0; e.waiting = false;
                return 1;
            }
        }
        if (e.round < round_ && e.in.empty() && roundAt_ + c_.wake <= std::max(t, end)) {
            t = std::max(t, roundAt_ + c_.wake); e.round = round_; e.wait += t - t0; e.waiting = false;
            return 2;
        }
        if (!e.waiting) { e.waiting = true; e.since = t; }
        if (end > t) t = end;
        e.wait += t - t0;
        return 0;
    }
    /* The host's side: the messages to other ranks a relay holds, and those handed to a relay. Called with the caller's lock held. */
    uint32_t pull(uint32_t rank, double t, uint32_t maxBytes, std::vector<Msg>& got) {
        Rank& r = rk_[rank]; uint32_t n = 0; got.clear();
        while (!r.mail.empty() && r.mail.front().avail <= t && n + r.mail.front().m.bytes <= maxBytes) {
            n += r.mail.front().m.bytes; got.push_back(r.mail.front().m); r.mailBytes -= r.mail.front().m.bytes; r.mail.pop_front();
        }
        hostHeld_ += got.size();
        return n;
    }
    bool push(uint32_t rank, const Msg& m, double t) {   // it enters the relay when the next phase is planned
        Rank& r = rk_[rank];
        if (m.dst >= loc_.size() || loc_[m.dst].rank != rank || r.backBytes + r.pushBytes + m.bytes > c_.backup) { st_.refused++; return false; }
        r.pushed.push_back(Held{m, t}); r.pushBytes += m.bytes;
        return true;
    }

    void note(uint32_t pe, uint64_t n) { pe_[pe].note += n; }
    uint64_t tally() const { return tally_; }                        // of the round that ended last
    /* cfg.host: one host thread per element takes the messages that were in its mailbox when the phase began (at: their place in the
     * mailbox, in bytes since the begin), and hands them to the elements they are for. give is called with the caller's lock held. */
    uint32_t outPull(uint32_t pe, uint32_t maxBytes, std::vector<Msg>& got, uint64_t& at) {
        Pe& e = pe_[pe]; uint32_t n = 0; got.clear(); at = e.pulledPos;
        while (!e.ready.empty() && n + e.ready.front().bytes <= maxBytes) { n += e.ready.front().bytes; got.push_back(e.ready.front()); e.ready.pop_front(); }
        e.pulled += n; e.pulledPos += n; e.pulledN += got.size();
        return n;
    }
    bool give(const Msg& m, double t) { if (m.dst >= pe_.size()) return false; pe_[m.dst].given.push_back(Held{m, t}); return true; }
    void hostPhase(double t0) {
        for (Pe& e : pe_) {
            e.outBytes -= e.pulled; hostHeld_ += e.pulledN; e.pulled = e.pulledN = 0;
            while (!e.out.empty() && e.out.front().tw <= t0) { e.ready.push_back(e.out.front()); e.out.pop_front(); }
        }
        for (Pe& e : pe_) {
            std::stable_sort(e.given.begin(), e.given.end(), [](const Held& a, const Held& b) { return a.avail != b.avail ? a.avail < b.avail : a.m.src < b.m.src; });
            for (const Held& h : e.given) {
                auto x = std::make_shared<Xfer>(); x->planned = std::max(h.avail, t0); x->measured = true;
                arrive(e, h.m, x); if (hostHeld_) hostHeld_--; st_.delivered++;
            }
            e.given.clear();
        }
    }

    /* Between two phases, one thread: what the relays do in [t0, t1). */
    void plan(double t0, double t1) {
        if (c_.host) { hostPhase(t0); planRound(t0, t1); planned_ = t1; return; }
        for (uint32_t k = 0; k < rk_.size(); k++) planRank(k, t0, t1);
        planRound(t0, t1);
        for (Rank& r : rk_) for (Wire& w : r.wires) for (const std::shared_ptr<Xfer>& x : w.chain) if (x->told < 0 && x->planned <= t1) x->told = x->planned;
        planned_ = t1;
    }
    Stats stats() const {
        Stats s = st_;
        for (const Pe& e : pe_) { s.sent += e.sent; s.taken += e.taken; s.refused += e.refused; s.wait += e.wait; s.latency += e.latency; s.peakPe = std::max(s.peakPe, (uint64_t)e.peak); }
        return s;
    }
    void look(uint32_t k, double& real, double& opt, double& exp, size_t& n, double (&more)[2]) const { const Wire& w = rk_[k].wires[0]; real = w.real; opt = w.opt; exp = w.free; n = w.chain.size(); more[0] = more_[0]; more[1] = more_[1]; }
    double waited(uint32_t pe) const { return pe_[pe].wait; }
    bool waiting(uint32_t pe) const { return pe_[pe].waiting; }
    uint64_t held() const {   // messages not taken yet, wherever they are
        uint64_t n = hostHeld_;
        for (const Pe& e : pe_) n += e.out.size() + e.in.size() + e.ready.size() + e.given.size();
        for (const Rank& r : rk_) { n += r.mail.size(); for (const Box& b : r.box) n += b.q.size() + b.back.size(); }
        return n;
    }

  private:
    struct Del { Msg m; std::shared_ptr<Xfer> x; };
    struct Held { Msg m; double avail; };
    struct Pe {
        std::deque<Msg> out; uint64_t outBytes = 0, inBytes = 0, known = 0, peak = 0, sent = 0, taken = 0, refused = 0, outPos = 0, inPos = 0;
        std::deque<Del> in;
        bool waiting = false; double since = 0, wait = 0, latency = 0; uint64_t round = 0;
        uint64_t note = 0;                                           // work it has noted for the next round
        std::deque<Msg> ready; uint64_t pulled = 0, pulledN = 0, pulledPos = 0;   // host: what it may take in this phase; bytes and messages it took; where it is in the mailbox
        std::vector<Held> given;                                     // host: handed to this element in this phase
    };
    struct Box { std::deque<Held> q, back; uint32_t bytes = 0; };   // one bank's scatter buffer, and what waits for it in the backup buffer
    struct Wire { double free = 0, opt = 0, real = 0; std::deque<std::shared_ptr<Xfer>> chain; std::shared_ptr<Xfer> last;   // chain: sent, end not measured yet; real: the last measured end
        uint32_t bank = ~0u; };
    struct Rank {
        std::vector<Box> box; std::vector<Wire> wires; std::deque<Held> mail;
        std::vector<Held> pushed; uint64_t pushBytes = 0;
        double nextState = 0, gRound = -1e300, sRound = -1e300, router = 0;
        uint64_t gPend = 0, sPend = 0; uint32_t gPtr = 0, sPtr = 0; uint64_t backBytes = 0, mailBytes = 0; bool paused = false;
    };
    size_t slot(uint32_t rank, uint32_t chip, uint32_t bank) const { return ((size_t)rank * c_.chips + chip) * c_.banks + bank; }
    uint32_t peAt(uint32_t rank, uint32_t chip, uint32_t bank) const { return at_[slot(rank, chip, bank)]; }
    Box& box(Rank& r, uint32_t chip, uint32_t bank) { return r.box[(size_t)chip * c_.banks + bank]; }

    void place(Rank& r, const Msg& m, double avail) {   // a message for this rank: its bank's buffer, else the backup buffer
        const Loc& l = loc_[m.dst];
        Box& b = box(r, l.chip, l.bank);
        if (b.back.empty() && b.bytes + m.bytes <= c_.bankBuffer) { b.q.push_back(Held{m, avail}); b.bytes += m.bytes; st_.peakBank = std::max(st_.peakBank, (uint64_t)b.bytes); }
        else { b.back.push_back(Held{m, avail}); r.backBytes += m.bytes; st_.peakBackup = std::max(st_.peakBackup, r.backBytes); }
    }
    uint32_t ready(const Box& b, double t) const {   // bytes a scatter at t finds, up to a granule
        uint32_t n = 0;
        for (const Held& h : b.q) { if (h.avail > t || n + h.m.bytes > c_.granule) break; n += h.m.bytes; }
        return n;
    }
    bool full(const Box& b, double t) const {   // a whole granule of messages waits (no further one fits)
        uint32_t n = 0;
        for (const Held& h : b.q) { if (h.avail > t) return false; if (n + h.m.bytes > c_.granule) return true; n += h.m.bytes; if (n == c_.granule) return true; }
        return false;
    }
    /* the bytes of whole messages a gather at t takes from an element */
    uint32_t takes(const Pe& e, double t) const {
        uint32_t n = 0; uint64_t known = e.known;
        for (const Msg& m : e.out) { if (m.tw > t || n + m.bytes > c_.granule || m.bytes > known) break; n += m.bytes; known -= m.bytes; }
        return n;
    }
    bool sameGroup(uint32_t a, uint32_t b) const { return a / c_.banksPerGroup == b / c_.banksPerGroup; }
    /* is the bank free to move beside the transfers still on the wires */
    bool apart(const Rank& r, uint32_t bank, const Wire& w, double t) const {
        for (const Wire& o : r.wires) if (&o != &w && o.free > t && (o.bank == ~0u || sameGroup(o.bank, bank))) return false;
        return true;
    }
    double transfer(uint32_t k, Wire& w, double t, uint32_t bank, uint64_t row, uint32_t col, uint32_t bursts, bool wr, bool state, std::shared_ptr<Xfer>& x) {
        Rank& r = rk_[k];
        x = std::make_shared<Xfer>();
        bool beside = false;
        for (const Wire& o : r.wires) if (&o != &w && o.free > t) beside = true;
        const double b = state ? (double)(bursts - 1) * c_.ccds + c_.cl + c_.bl
                       : beside ? c_.rcd + (bursts - 1.0) * (wr ? std::max(2 * c_.ccds, c_.ccdlw) : 2 * c_.ccds) + c_.ccds + (wr ? c_.cwl : c_.cl) + c_.bl : base_[wr];
        x->start = t; x->base = b;
        x->planned = t + b + (state ? 0 : more_[wr]);
        /* one that waited for the wires starts when they are really free: it is sent with the earliest clock that can be, and the
         * replay holds it until the one before has ended (else what is added for the usual delay would leave the wires idle) */
        const double at = c_.parallel == 1 && w.last && t == w.free ? w.opt : t;
        x->at = std::ceil(at); x->state = state; x->wr = wr;
        w.opt = std::max(x->at, w.opt) + b;
        w.free = x->planned; w.chain.push_back(x); w.last = x; w.bank = state ? ~0u : bank;
        std::shared_ptr<Xfer> y = x; const bool st = state, wrt = wr;
        push_(Train{std::ceil(at), k, bank, row % c_.rows, col, bursts, wr, state, (uint32_t)(&w - r.wires.data()), [this, y, st, wrt](double first, double end) { measured(y, first, end, st, wrt); }});
        return x->planned;
    }
    void measured(const std::shared_ptr<Xfer>& x, double first, double end, bool state, bool wr) {
        const double late = end - (x->told >= 0 ? x->told : x->planned);
        st_.late += late; st_.lateMax = std::max(st_.lateMax, late); st_.lateN++; st_.baseSum += x->base;
        if (!state) more_[wr] = std::max(0.0, more_[wr] + ((end - first - x->base) - more_[wr]) / 8.0);
        x->planned = end; x->measured = true;
        for (Rank& r : rk_) for (Wire& w : r.wires) {
            if (w.chain.empty()) continue;
            const auto it = std::find(w.chain.begin(), w.chain.end(), x);
            if (it == w.chain.end()) continue;
            w.chain.erase(it); w.real = std::max(w.real, end);
            double opt = w.real, exp = w.real;   // what is queued behind it moves with it
            for (const std::shared_ptr<Xfer>& y : w.chain) {
                opt = std::max(opt, y->at) + y->base;
                exp = y->planned = std::max(exp, y->at) + y->base + (y->state ? 0 : more_[y->wr]);
            }
            w.opt = opt; w.free = exp;
            return;
        }
    }
    void state(uint32_t k, Wire& w, double t) {
        std::shared_ptr<Xfer> x;
        transfer(k, w, t, 0, 0, 0, stateBursts_, false, true, x);
        for (uint32_t i = 0; i < c_.chips * c_.banks; i++) {
            const uint32_t p = at_[(size_t)k * c_.chips * c_.banks + i];
            if (p == ~0u) continue;
            Pe& e = pe_[p]; uint64_t n = 0;
            for (const Msg& m : e.out) { if (m.tw > t) break; n += m.bytes; }
            e.known = n;
        }
        st_.states++;
        rk_[k].nextState += c_.stateInterval;
        while (rk_[k].nextState <= t) rk_[k].nextState += c_.stateInterval;   // a grid point the relay was too late for is left out
    }
    bool scatter(uint32_t k, Wire& w, double t) {
        Rank& r = rk_[k];
        int pick = -1;
        for (uint32_t i = 0; i < c_.banks && pick < 0; i++) {   // a full granule first
            const uint32_t b = (r.sPtr + i) % c_.banks;
            if (!apart(r, b, w, t)) continue;
            for (uint32_t c = 0; c < c_.chips; c++) if (full(box(r, c, b), t)) { pick = (int)b; break; }
        }
        if (pick < 0) {
            if (!r.sPend && t >= r.sRound + imin_) {
                for (uint32_t b = 0; b < c_.banks; b++) for (uint32_t c = 0; c < c_.chips; c++) if (ready(box(r, c, b), t)) { r.sPend |= 1ull << b; break; }
                if (r.sPend) r.sRound = t;
            }
            for (uint32_t i = 0; i < c_.banks && pick < 0; i++) {
                const uint32_t b = (r.sPtr + i) % c_.banks;
                if (!(r.sPend >> b & 1) || !apart(r, b, w, t)) continue;
                bool any = false;
                for (uint32_t c = 0; c < c_.chips; c++) any = any || ready(box(r, c, b), t);
                if (any) pick = (int)b; else r.sPend &= ~(1ull << b);
            }
        }
        if (pick < 0) return false;
        const uint32_t b = (uint32_t)pick;
        r.sPtr = (b + 1) % c_.banks; r.sPend &= ~(1ull << b);
        uint64_t pos = 0;
        for (uint32_t c = 0; c < c_.chips; c++) { const uint32_t p = peAt(k, c, b); if (p != ~0u) { pos = std::max(pos, pe_[p].inPos); } }
        std::shared_ptr<Xfer> x;
        const uint64_t col = pos * bursts_;
        const double end = transfer(k, w, t, b, c_.inRow + col / c_.rowCols % ringRows(), (uint32_t)(col % c_.rowCols), bursts_, true, false, x);
        (void)end;
        for (uint32_t c = 0; c < c_.chips; c++) {
            Box& q = box(r, c, b); uint32_t n = 0;
            const uint32_t p = peAt(k, c, b);
            if (p != ~0u) pe_[p].inPos = pos + 1;
            while (!q.q.empty() && q.q.front().avail <= t && n + q.q.front().m.bytes <= c_.granule) {
                n += q.q.front().m.bytes; q.bytes -= q.q.front().m.bytes;
                arrive(pe_[p], q.q.front().m, x); q.q.pop_front(); st_.delivered++;
            }
            st_.sBytes += n;
            while (!q.back.empty() && q.bytes + q.back.front().m.bytes <= c_.bankBuffer) {   // the room goes to the oldest in the backup buffer
                Held h = q.back.front(); q.back.pop_front(); r.backBytes -= h.m.bytes; q.bytes += h.m.bytes;
                h.avail = std::max(h.avail, t); q.q.push_back(h);
            }
            st_.peakBank = std::max(st_.peakBank, (uint64_t)q.bytes);
        }
        st_.scatters++;
        return true;
    }
    bool gather(uint32_t k, Wire& w, double t) {
        Rank& r = rk_[k];
        int pick = -1;
        auto bankHas = [&](uint32_t b, uint64_t least) {
            for (uint32_t c = 0; c < c_.chips; c++) { const uint32_t p = peAt(k, c, b); if (p != ~0u && pe_[p].known >= least && takes(pe_[p], t)) return true; }
            return false;
        };
        for (uint32_t i = 0; i < c_.banks && pick < 0; i++) { const uint32_t b = (r.gPtr + i) % c_.banks; if (apart(r, b, w, t) && bankHas(b, c_.granule + 1)) pick = (int)b; }
        if (pick < 0) {
            if (!r.gPend && t >= r.gRound + imin_) {
                bool idle = false;
                for (uint32_t i = 0; i < c_.chips * c_.banks && !idle; i++) { const uint32_t p = at_[(size_t)k * c_.chips * c_.banks + i]; idle = p != ~0u && p < open_ && pe_[p].waiting && pe_[p].since <= t; }
                if (idle) for (uint32_t b = 0; b < c_.banks; b++) if (bankHas(b, 1)) r.gPend |= 1ull << b;
                if (r.gPend) r.gRound = t;
            }
            for (uint32_t i = 0; i < c_.banks && pick < 0; i++) {
                const uint32_t b = (r.gPtr + i) % c_.banks;
                if (!(r.gPend >> b & 1) || !apart(r, b, w, t)) continue;
                if (bankHas(b, 1)) pick = (int)b; else r.gPend &= ~(1ull << b);
            }
        }
        if (pick < 0) return false;
        const uint32_t b = (uint32_t)pick;
        uint64_t in = 0, out = 0;   // room: were every message for this rank to go to the backup buffer, and every other one to the mailbox
        for (uint32_t c = 0; c < c_.chips; c++) {
            const uint32_t p = peAt(k, c, b); if (p == ~0u) continue;
            uint32_t n = takes(pe_[p], t);
            for (const Msg& m : pe_[p].out) { if (n < m.bytes) break; n -= m.bytes; (loc_[m.dst].rank == k ? in : out) += m.bytes; if (!n) break; }
        }
        if (r.backBytes + in > c_.backup || r.mailBytes + out > c_.rankMailbox) { if (!r.paused) st_.pauses++; r.paused = true; return false; }
        r.paused = false;
        r.gPtr = (b + 1) % c_.banks; r.gPend &= ~(1ull << b);
        uint64_t pos = 0;
        for (uint32_t c = 0; c < c_.chips; c++) { const uint32_t p = peAt(k, c, b); if (p != ~0u) pos = std::max(pos, pe_[p].outPos); }
        std::shared_ptr<Xfer> x;
        const uint64_t col = pos * bursts_;
        const double end = transfer(k, w, t, b, c_.outRow + col / c_.rowCols % ringRows(), (uint32_t)(col % c_.rowCols), bursts_, false, false, x);
        /* each message enters the router when its last bytes are off the wires; those of one moment in the chips' order */
        std::vector<std::pair<double, Msg>> in_;
        for (uint32_t c = 0; c < c_.chips; c++) {
            const uint32_t p = peAt(k, c, b); if (p == ~0u) continue;
            Pe& e = pe_[p]; e.outPos = pos + 1;
            uint32_t n = takes(e, t), cum = 0;
            st_.gBytes += n;
            while (n) {
                const Msg m = e.out.front(); e.out.pop_front();
                n -= m.bytes; e.outBytes -= m.bytes; e.known -= m.bytes; cum += m.bytes;
                const uint32_t left = bursts_ - std::min(bursts_, (cum + c_.colBytes - 1) / c_.colBytes);   // column accesses still to come after its last
                in_.emplace_back(end - left * (double)(x->base > base_[0] ? 2 * c_.ccds : c_.ccdl), m);
            }
        }
        std::stable_sort(in_.begin(), in_.end(), [](const std::pair<double, Msg>& a, const std::pair<double, Msg>& b) { return a.first < b.first; });
        {
            for (const auto& im : in_) {
                const Msg& m = im.second;
                r.router = std::max(r.router, im.first) + m.bytes / c_.routerBytes;
                if (loc_[m.dst].rank == k) place(r, m, r.router + c_.routerDelay);
                else { r.mail.push_back(Held{m, r.router + c_.routerDelay}); r.mailBytes += m.bytes; st_.toRanks++; st_.peakMailbox = std::max(st_.peakMailbox, r.mailBytes); }
            }
        }
        st_.gathers++;
        return true;
    }
    double next(uint32_t k, double t, double t1) const {   // the next moment something may start
        const Rank& r = rk_[k];
        double n = r.nextState > t ? std::min(t1, r.nextState) : t1;   // one that is due waits for the wires
        for (const Wire& w : r.wires) if (w.free > t) n = std::min(n, w.free);
        bool any = false;
        for (const Box& b : r.box) for (const Held& h : b.q) { any = true; if (h.avail > t) { n = std::min(n, h.avail); break; } }
        if (any && r.sRound + imin_ > t) n = std::min(n, r.sRound + imin_);
        if (r.gRound + imin_ > t) n = std::min(n, r.gRound + imin_);
        return n;
    }
    void planRank(uint32_t k, double t0, double t1) {
        Rank& r = rk_[k];
        if (!open_) { while (r.nextState < t1) r.nextState += c_.stateInterval; return; }   // not begun
        if (!r.pushed.empty()) {
            std::stable_sort(r.pushed.begin(), r.pushed.end(), [](const Held& a, const Held& b) { return a.avail != b.avail ? a.avail < b.avail : a.m.src < b.m.src; });
            for (const Held& h : r.pushed) { place(r, h.m, std::max(h.avail, t0)); if (hostHeld_) hostHeld_--; }
            r.pushed.clear(); r.pushBytes = 0;
        }
        double t = t0;
        for (;;) {
            if (t >= t1) {   // the wires are expected beyond the phase's end but may be free before it: what would go next is planned too
                const Wire& o = r.wires[0];
                if (c_.parallel != 1 || !o.last || o.free < t1 || o.opt >= t1) break;
                t = o.free;
            }
            Wire* w = nullptr;
            for (Wire& o : r.wires) if (o.free <= t) { w = &o; break; }
            bool did = false;
            if (w) {
                if (t >= r.nextState) { state(k, *w, t); did = true; }
                else did = scatter(k, *w, t) || gather(k, *w, t);
            }
            if (!did && t >= t1) break;
            if (!did) { const double n = next(k, t, t1); t = n > t ? n : t1; }
        }
    }
    void planRound(double t0, double t1) {
        if (!open_ || roundAt_ >= t0) return;
        double last = 0;
        for (uint32_t i = 0; i < open_; i++) { const Pe& e = pe_[i]; if (!e.waiting || !e.in.empty() || e.round != round_) return; last = std::max(last, e.since); }
        if (held()) return;
        const double g = std::max(t0, std::ceil(last / c_.stateInterval) * c_.stateInterval);
        if (g >= t1) return;
        round_++; roundAt_ = g; st_.rounds++;
        tally_ = 0; for (Pe& e : pe_) { tally_ += e.note; e.note = 0; }
    }

    void arrive(Pe& e, const Msg& m, const std::shared_ptr<Xfer>& x) {   // into the element's own mailbox: no rule of the relay holds a message back for its room, so what goes over is counted
        e.in.push_back(Del{m, x}); e.inBytes += m.bytes;
        st_.peakIn = std::max(st_.peakIn, e.inBytes); if (e.inBytes > c_.peMailbox) st_.overIn++;
    }
    Cfg c_;
    std::vector<Loc> loc_;
    std::function<void(const Train&)> push_;
    std::vector<Pe> pe_;
    std::vector<Rank> rk_;
    std::vector<uint32_t> at_;
    uint32_t bursts_ = 0, stateBursts_ = 0, open_ = 0;
    double base_[2] = {0, 0}, more_[2] = {0, 0}, imin_ = 0, planned_ = 0, roundAt_ = -1;
    uint64_t round_ = 0, hostHeld_ = 0, tally_ = 0;
    Stats st_;
    uint64_t ringRows() const { return std::max<uint64_t>(1, c_.peMailbox / std::max<uint64_t>(1, c_.rowCols * c_.colBytes)); }
};
#endif

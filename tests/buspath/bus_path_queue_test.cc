/* bus_path_queue_test.cc -- host-side test of the schedule behind noc.det_bus_lane_state: path (1.14.34).
 *
 * It builds against external/garnet/src/BusPath.hh, BusPathQueue.hh and LaneCalendar.hh alone (no simulator) and checks the
 * bookings with its own code, written from the rules, not with the headers' legality functions:
 *   T1  every line comes out once, in order within its group, never before it is due
 *   T2  spacing, turns, rank switches, refresh and the order of the buses along a line's way hold for every burst
 *   T3  the longest wait: at most the work a line found in front of it, a refresh and the bound, then the times already
 *       booked, one refresh, one bus turn and one line (60 closed loops on DDR4, DDR5 and HBM3 rule tables); the queue
 *       counts the same work in front of a line as the test does
 *   T4  with noc.bus_starve_clocks: 0 neither limit acts
 *   T5  visiting every tick and jumping to the queue's next tick give the same bookings
 *   T6  a cleared queue starts like a new one, and resetting the statistics changes no booking
 *
 *   g++ -std=c++17 -O2 -I external/garnet/src tests/buspath/bus_path_queue_test.cc -o bus_path_queue_test
 *   ./bus_path_queue_test [--t3-table]
 * Prints BUS_PATH_QUEUE PASS (exit 0) or FAIL (exit 1), and one line per test. */
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <queue>
#include <random>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "BusPath.hh"
#include "BusPathQueue.hh"

using gem5::ruby::garnet::BusPath;
using gem5::ruby::garnet::BusPathQueue;

namespace {

// ============================================================================
// Independent helpers (do NOT call BusPath/LaneCalendar legality functions)
// ============================================================================

int ownBurstsStarted(int f, int F, int b) {
    if (b <= 1) return (f == 0) ? 1 : 0;
    const long n = (F > 1) ? (long)F : 1L;
    const long k = (f < 0) ? 0L : ((f >= n) ? n - 1 : (long)f);
    return (int)(((k + 1) * (long)b) / n - (k * (long)b) / n);
}

int ownEffLane(const BusPath::BusSpec& bs, int hopLane, int laneOverride) {
    int l = (laneOverride >= 0) ? laneOverride : hopLane;
    if (l < 0) l = 0;
    if (l >= bs.lanes) l = bs.lanes - 1;
    return l;
}

int ownSpacing(int dirA, int grpA, int dirB, int grpB, const BusPath::BusSpec& bs) {
    const int a = dirA - 1;
    const int b = dirB - 1;
    int need = std::max(bs.rules.gap[a][b], bs.rules.occ);
    if (grpA != grpB && grpA != 0 && grpB != 0 && bs.rules.swgap[a][b] > need) {
        need = bs.rules.swgap[a][b];
    }
    return need;
}

double ownAbsOf(uint64_t base, double ratio, int64_t tk) {
    return (double)base + (double)tk * ratio;
}

struct LineReq {
    uint64_t cookie = 0;
    int routeIdx = 0;
    uint64_t routeKey = 0;
    int64_t due = 0;
    int flits = 1;
    int dir = 1;
    int grp = 0;
    int lane = -1;
};

struct DispatchRec {
    int64_t tick = 0;
    uint64_t cookie = 0;
    bool booked = false;
    int64_t enq = 0;
    std::vector<std::vector<uint64_t>> ticks;

    bool operator==(const DispatchRec& o) const {
        return tick == o.tick && cookie == o.cookie && booked == o.booked &&
               enq == o.enq && ticks == o.ticks;
    }
};

// ============================================================================
// Independent Legality Checker (T2)
// ============================================================================

struct LegalErrors {
    uint64_t spacingErr = 0;
    uint64_t refreshErrNb1 = 0;
    uint64_t refreshErrNbGt1 = 0;
    uint64_t hopErr = 0;
    uint64_t storeErr = 0;
    uint64_t burstsChecked = 0;
    std::string firstMsg;

    uint64_t total() const {
        return spacingErr + refreshErrNb1 + refreshErrNbGt1 + hopErr + storeErr;
    }
    void note(const std::string& msg) {
        if (firstMsg.empty()) firstMsg = msg;
    }
};

void checkBookingsLegal(const std::vector<BusPath::BusSpec>& busSpecs,
                        const std::vector<int>& storeCaps,
                        uint64_t base,
                        double ratio,
                        const std::vector<BusPath::Route>& routes,
                        const std::vector<LineReq>& reqs,
                        const std::vector<DispatchRec>& log,
                        LegalErrors& err) {
    struct BurstEv {
        double start = 0.0;
        int dir = 0;
        int grp = 0;
        uint64_t cookie = 0;
    };

    const size_t NB = busSpecs.size();
    std::vector<std::vector<std::vector<BurstEv>>> laneBursts(NB);
    for (size_t b = 0; b < NB; ++b) {
        laneBursts[b].resize((size_t)std::max(1, busSpecs[b].lanes));
    }

    const double eps = 1e-6 * std::min(1.0, ratio);
    std::vector<std::map<double, int>> storePts(storeCaps.size());
    auto addStoreInterval = [&](int sidx, double a, double b, int delta) {
        auto& pts = storePts[(size_t)sidx];
        auto snap = [&](double x) {
            auto it = pts.lower_bound(x - eps);
            if (it != pts.end() && std::abs(it->first - x) <= eps) return it->first;
            return x;
        };
        a = snap(a);
        b = snap(b);
        if (!(b > a)) return;
        auto split = [&](double x) {
            auto it = pts.lower_bound(x);
            if (it != pts.end() && it->first == x) return it;
            int v = (it == pts.begin()) ? 0 : std::prev(it)->second;
            return pts.emplace_hint(it, x, v);
        };
        auto itA = split(a);
        auto itB = split(b);
        for (auto it = itA; it != itB; ++it) it->second += delta;
    };

    std::map<uint64_t, const LineReq*> reqByCookie;
    for (const auto& r : reqs) reqByCookie[r.cookie] = &r;

    for (const auto& rec : log) {
        if (!rec.booked) continue;
        auto rit = reqByCookie.find(rec.cookie);
        if (rit == reqByCookie.end()) {
            err.hopErr++;
            err.note("unknown cookie in log");
            continue;
        }
        const LineReq& lr = *rit->second;
        const auto& rt = routes[(size_t)lr.routeIdx];
        const int K = (int)rt.hops.size();
        const int F = lr.flits;

        if ((int)rec.ticks.size() != K) {
            err.hopErr++;
            err.note("ticks hop count mismatch");
            continue;
        }
        if ((int)rec.ticks[0].size() != F) {
            err.hopErr++;
            err.note("ticks flit count mismatch on hop 0");
            continue;
        }
        const int64_t firstBusTick = (int64_t)rec.ticks[0][0];
        if (firstBusTick < lr.due + rt.injToBus0 || rec.enq != firstBusTick - rt.injToBus0) {
            err.hopErr++;
            err.note("hop 0 entered before due + injToBus0");
        }

        for (int k = 0; k < K; ++k) {
            if ((int)rec.ticks[(size_t)k].size() != F) {
                err.hopErr++;
                err.note("ticks flit count mismatch");
                continue;
            }
            const auto& hop = rt.hops[(size_t)k];
            const auto& bs = busSpecs[(size_t)hop.busIdx];
            const int l = ownEffLane(bs, hop.lane, lr.lane);
            const int d = lr.dir - 1;
            const double own = (double)std::max(bs.rules.gap[d][d], bs.rules.occ) * ratio;
            const bool hasRef = (bs.rfc > 0 && bs.refi > bs.rfc);
            const double R = (double)bs.refi * ratio;
            const double C = (double)bs.rfc * ratio;
            const double occAbs = (double)bs.rules.occ * ratio;

            std::vector<int64_t> a((size_t)F), x((size_t)F);
            bool seenFirstBurst = false;
            for (int f = 0; f < F; ++f) {
                x[(size_t)f] = (int64_t)rec.ticks[(size_t)k][(size_t)f];
                a[(size_t)f] = (k == 0) ? (x[0] + (int64_t)f)
                                        : ((int64_t)rec.ticks[(size_t)k - 1][(size_t)f] + hop.off);
                if (x[(size_t)f] < a[(size_t)f]) {
                    err.hopErr++;
                    err.note("flit reached bus earlier than prev + off");
                }
                if (f > 0 && x[(size_t)f] < x[(size_t)f - 1] + 1) {
                    err.hopErr++;
                    err.note("flits not strictly increasing on bus");
                }
                const int nb = ownBurstsStarted(f, F, bs.bursts);
                if (nb > 0) {
                    const bool isFirst = !seenFirstBurst;
                    seenFirstBurst = true;
                    const double baseAbs = ownAbsOf(base, ratio, x[(size_t)f]);
                    for (int bi = 0; bi < nb; ++bi) {
                        const double tAbs = baseAbs + (double)bi * own;
                        laneBursts[(size_t)hop.busIdx][(size_t)l].push_back(
                            BurstEv{tAbs, lr.dir, lr.grp, lr.cookie});
                        err.burstsChecked++;

                        if (hasRef) {
                            const double kk = std::floor((tAbs + 1e-6) / R);
                            const double w = kk * R;
                            const bool inWin = (kk >= 1.0 && tAbs + 1e-6 < w + C);
                            const bool runsInto = (tAbs + occAbs > w + R + 1e-6);
                            if (inWin || runsInto) {
                                if (!isFirst && bi > 0) {
                                    err.refreshErrNbGt1++;
                                    err.note("non-first flit nb>1 burst in/into refresh at t=" +
                                             std::to_string(tAbs));
                                } else {
                                    err.refreshErrNb1++;
                                    err.note("burst in/into refresh at t=" + std::to_string(tAbs));
                                }
                            }
                        }
                    }
                }
            }

            // Replay store occupancy (nearest-first)
            if (!hop.stores.empty()) {
                std::vector<int64_t> pts;
                for (int f = 0; f < F; ++f) {
                    if (x[(size_t)f] > a[(size_t)f]) {
                        pts.push_back(a[(size_t)f]);
                        pts.push_back(x[(size_t)f]);
                    }
                }
                std::sort(pts.begin(), pts.end());
                pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
                for (size_t pi = 0; pi + 1 < pts.size(); ++pi) {
                    int need = 0;
                    for (int f = 0; f < F; ++f) {
                        if (a[(size_t)f] <= pts[pi] && pts[pi + 1] <= x[(size_t)f]) need++;
                    }
                    if (need == 0) continue;
                    double cur = ownAbsOf(base, ratio, pts[pi]);
                    double end = ownAbsOf(base, ratio, pts[pi + 1]);
                    while (cur + eps < end) {
                        double nxt = end;
                        for (int sidx : hop.stores) {
                            auto it = storePts[(size_t)sidx].upper_bound(cur + eps);
                            if (it != storePts[(size_t)sidx].end() && it->first < nxt) nxt = it->first;
                        }
                        int rem = need;
                        for (int sidx : hop.stores) {
                            auto& sp = storePts[(size_t)sidx];
                            auto it = sp.upper_bound(cur + eps);
                            int occ = (it == sp.begin()) ? 0 : std::prev(it)->second;
                            int cap = storeCaps[(size_t)sidx];
                            int take = std::min(rem, std::max(0, cap - occ));
                            if (take > 0) {
                                addStoreInterval(sidx, cur, nxt, take);
                                rem -= take;
                            }
                        }
                        if (rem != 0) {
                            err.storeErr++;
                            err.note("store capacity exceeded");
                        }
                        cur = nxt;
                    }
                }
            }
        }
    }

    // Per-lane spacing check over all individual bursts across the entire run
    for (size_t b = 0; b < NB; ++b) {
        const auto& bs = busSpecs[b];
        for (size_t l = 0; l < laneBursts[b].size(); ++l) {
            auto& vec = laneBursts[b][l];
            std::sort(vec.begin(), vec.end(), [](const BurstEv& x, const BurstEv& y) {
                return x.start < y.start;
            });
            for (size_t i = 1; i < vec.size(); ++i) {
                const auto& p = vec[i - 1];
                const auto& q = vec[i];
                const int need = ownSpacing(p.dir, p.grp, q.dir, q.grp, bs);
                if (!(q.start > p.start) || !(q.start + 1e-6 >= p.start + (double)need * ratio)) {
                    err.spacingErr++;
                    err.note("spacing violation on bus " + std::to_string(b) +
                             " gap=" + std::to_string(q.start - p.start) +
                             " need=" + std::to_string((double)need * ratio));
                }
            }
        }
    }
}

// ============================================================================
// Rule tables of three memories (DDR4, DDR5, HBM3), in device clocks
// ============================================================================

enum class MemType { DDR4, DDR5, HBM3 };

const char* memName(MemType mt) {
    switch (mt) {
        case MemType::DDR4: return "DDR4";
        case MemType::DDR5: return "DDR5";
        case MemType::HBM3: return "HBM3";
    }
    return "?";
}

struct MemSetup {
    BusPath bp;
    std::vector<BusPath::BusSpec> specs;
    std::vector<int> storeCaps;
    std::vector<BusPath::Route> routes;
    int F = 2;
    long rfc = 0;
    int numElems = 16;
    int numTargets = 1;
};

void buildMemSetup(MemType mt, int numElems, int numTargets, long starve, int runLines,
                   bool varyInj, MemSetup& ms) {
    ms = MemSetup{};
    ms.numElems = numElems;
    ms.numTargets = numTargets;
    ms.bp.setAxis(0, 1.0);

    if (mt == MemType::DDR4) {
        ms.F = 8;
        ms.rfc = 421;
        BusPath::BusSpec b0;
        b0.routerId = 0; b0.level = 1; b0.bursts = 8; b0.lanes = numTargets;
        b0.rules.occ = 4;
        b0.rules.gap[0][0] = 6; b0.rules.gap[0][1] = 0;
        b0.rules.gap[1][0] = 29; b0.rules.gap[1][1] = 6;
        b0.refi = 9363; b0.rfc = 421; b0.starve = starve; b0.runLines = runLines;
        ms.bp.addBus(b0);
        ms.specs.push_back(b0);

        BusPath::BusSpec b1;
        b1.routerId = 1; b1.level = 2; b1.bursts = 8; b1.lanes = std::max(1, numTargets / 2);
        b1.rules.occ = 4;
        b1.rules.gap[0][0] = 4; b1.rules.gap[0][1] = 6;
        b1.rules.gap[1][0] = 23; b1.rules.gap[1][1] = 4;
        b1.refi = 9363; b1.rfc = 421; b1.starve = starve; b1.runLines = runLines;
        ms.bp.addBus(b1);
        ms.specs.push_back(b1);

        BusPath::BusSpec b2;
        b2.routerId = 2; b2.level = 3; b2.bursts = 1; b2.lanes = 1;
        b2.rules.occ = 4;
        b2.rules.gap[0][0] = 4; b2.rules.gap[0][1] = 4;
        b2.rules.gap[1][0] = 4; b2.rules.gap[1][1] = 4;
        b2.rules.swgap[0][0] = 6; b2.rules.swgap[0][1] = 6;
        b2.rules.swgap[1][0] = 6; b2.rules.swgap[1][1] = 4;
        b2.refi = 9363; b2.rfc = 421; b2.starve = starve; b2.runLines = runLines;
        ms.bp.addBus(b2);
        ms.specs.push_back(b2);
    } else if (mt == MemType::DDR5) {
        ms.F = 4;
        ms.rfc = 708;
        BusPath::BusSpec b0;
        b0.routerId = 0; b0.level = 1; b0.bursts = 4; b0.lanes = numTargets;
        b0.rules.occ = 8;
        b0.rules.gap[0][0] = 12; b0.rules.gap[0][1] = 0;
        b0.rules.gap[1][0] = 72; b0.rules.gap[1][1] = 24;
        b0.refi = 9375; b0.rfc = 708; b0.starve = starve; b0.runLines = runLines;
        ms.bp.addBus(b0);
        ms.specs.push_back(b0);

        BusPath::BusSpec b1;
        b1.routerId = 1; b1.level = 2; b1.bursts = 4; b1.lanes = 1;
        b1.rules.occ = 8;
        b1.rules.gap[0][0] = 8; b1.rules.gap[0][1] = 12;
        b1.rules.gap[1][0] = 54; b1.rules.gap[1][1] = 8;
        b1.refi = 9375; b1.rfc = 708; b1.starve = starve; b1.runLines = runLines;
        ms.bp.addBus(b1);
        ms.specs.push_back(b1);
    } else {
        ms.F = 2;
        ms.rfc = 560;
        BusPath::BusSpec b0;
        b0.routerId = 0; b0.level = 1; b0.bursts = 2; b0.lanes = numTargets;
        b0.rules.occ = 2;
        b0.rules.gap[0][0] = 4; b0.rules.gap[0][1] = 0;
        b0.rules.gap[1][0] = 41; b0.rules.gap[1][1] = 4;
        b0.refi = 6240; b0.rfc = 560; b0.starve = starve; b0.runLines = runLines;
        ms.bp.addBus(b0);
        ms.specs.push_back(b0);

        BusPath::BusSpec b1;
        b1.routerId = 1; b1.level = 2; b1.bursts = 2; b1.lanes = 1;
        b1.rules.occ = 2;
        b1.rules.gap[0][0] = 2; b1.rules.gap[0][1] = 7;
        b1.rules.gap[1][0] = 35; b1.rules.gap[1][1] = 2;
        b1.refi = 6240; b1.rfc = 560; b1.starve = starve; b1.runLines = runLines;
        ms.bp.addBus(b1);
        ms.specs.push_back(b1);
    }

    const int K = (int)ms.specs.size();
    std::vector<int> stores((size_t)K);
    for (int k = 0; k < K; ++k) {
        stores[(size_t)k] = ms.bp.addStore(k, 0, 0, 64);
        ms.storeCaps.push_back(64);
    }

    ms.routes.resize((size_t)(numElems * numTargets));
    for (int e = 0; e < numElems; ++e) {
        for (int t = 0; t < numTargets; ++t) {
            auto& rt = ms.routes[(size_t)(e * numTargets + t)];
            rt.injToBus0 = varyInj ? (2 + (e % 4)) : 4;
            for (int k = 0; k < K; ++k) {
                BusPath::RouteHop h;
                h.busIdx = k;
                h.lane = t % ms.specs[(size_t)k].lanes;
                h.off = (k == 0) ? 0 : 4;
                h.stores.push_back(stores[(size_t)k]);
                rt.hops.push_back(h);
            }
        }
    }
}

// ============================================================================
// Independent Work & Furthest-Ahead Bookkeeping (T3)
// ============================================================================

struct OwnWorkTracker {
    struct BurstSpan {
        double start = 0.0;
        double end = 0.0; // start + own
        double own = 0.0;
    };
    struct WaitInfo {
        const BusPath::Route* rt = nullptr;
        int dir = 1;
        int laneOv = -1;
        int64_t due = 0;
    };

    std::vector<BusPath::BusSpec> specs;
    std::vector<std::vector<std::vector<BurstSpan>>> booked;
    std::vector<std::vector<double>> maxBookedEnd;
    std::vector<WaitInfo> waiting;
    std::vector<uint8_t> isWaiting;
    std::vector<uint64_t> activeWaiting; // compact list of waiting cookies

    void init(const std::vector<BusPath::BusSpec>& bs) {
        specs = bs;
        const size_t NB = specs.size();
        booked.assign(NB, {});
        maxBookedEnd.assign(NB, {});
        for (size_t b = 0; b < NB; ++b) {
            const size_t nl = (size_t)std::max(1, specs[b].lanes);
            booked[b].resize(nl);
            maxBookedEnd[b].assign(nl, 0.0);
        }
        waiting.clear();
        isWaiting.clear();
        activeWaiting.clear();
    }

    double workOnLane(int b, int l, double t) const {
        double calW = 0.0;
        const auto& vec = booked[(size_t)b][(size_t)l];
        // Iterate backward; recent bookings are at the back
        for (size_t i = vec.size(); i > 0; --i) {
            const auto& sp = vec[i - 1];
            if (sp.end > t) {
                calW += (sp.start >= t) ? sp.own : (sp.end - t);
            }
        }
        const auto& spec = specs[(size_t)b];
        double waitW = 0.0;
        for (uint64_t c : activeWaiting) {
            if (!isWaiting[(size_t)c]) continue;
            const auto& wi = waiting[(size_t)c];
            int mult = 0;
            for (const auto& h : wi.rt->hops) {
                if (h.busIdx == b && ownEffLane(spec, h.lane, wi.laneOv) == l) mult++;
            }
            if (mult > 0) {
                const int d = wi.dir - 1;
                const double own = (double)std::max(spec.rules.gap[d][d], spec.rules.occ);
                waitW += (double)mult * (double)spec.bursts * own;
            }
        }
        return calW + waitW;
    }

    double workInFront(const BusPath::Route& rt, int laneOv, double t) const {
        double w = 0.0;
        for (const auto& h : rt.hops) {
            const int l = ownEffLane(specs[(size_t)h.busIdx], h.lane, laneOv);
            w = std::max(w, workOnLane(h.busIdx, l, t));
        }
        return w;
    }

    double maxAhead(double t) const {
        double L = 0.0;
        for (size_t b = 0; b < specs.size(); ++b) {
            for (size_t l = 0; l < maxBookedEnd[b].size(); ++l) {
                const double a = maxBookedEnd[b][l] - t;
                if (a > L) L = a;
            }
        }
        return L;
    }

    void onOffer(uint64_t c, const BusPath::Route* rt, int dir, int laneOv, int64_t due) {
        if (c >= waiting.size()) {
            waiting.resize((size_t)c + 1);
            isWaiting.resize((size_t)c + 1, 0);
        }
        waiting[(size_t)c] = WaitInfo{rt, dir, laneOv, due};
        isWaiting[(size_t)c] = 1;
        activeWaiting.push_back(c);
    }

    void onBook(uint64_t c, int F, const std::vector<std::vector<uint64_t>>& ticks) {
        isWaiting[(size_t)c] = 0;
        if (activeWaiting.size() > 512) {
            activeWaiting.erase(
                std::remove_if(activeWaiting.begin(), activeWaiting.end(),
                               [&](uint64_t id) { return !isWaiting[(size_t)id]; }),
                activeWaiting.end());
        }
        const auto& wi = waiting[(size_t)c];
        for (size_t k = 0; k < wi.rt->hops.size(); ++k) {
            const auto& h = wi.rt->hops[k];
            const auto& spec = specs[(size_t)h.busIdx];
            const int l = ownEffLane(spec, h.lane, wi.laneOv);
            const int d = wi.dir - 1;
            const double own = (double)std::max(spec.rules.gap[d][d], spec.rules.occ);
            for (int f = 0; f < F; ++f) {
                const int nb = ownBurstsStarted(f, F, spec.bursts);
                for (int bi = 0; bi < nb; ++bi) {
                    const double s = (double)ticks[k][(size_t)f] + (double)bi * own;
                    const double e = s + own;
                    booked[(size_t)h.busIdx][(size_t)l].push_back(BurstSpan{s, e, own});
                    if (e > maxBookedEnd[(size_t)h.busIdx][(size_t)l]) {
                        maxBookedEnd[(size_t)h.busIdx][(size_t)l] = e;
                    }
                }
            }
        }
    }
};

// ============================================================================
// T1: Delivery, Group FIFO, Candidate Oldest-First, size()==0, due, refusals
// ============================================================================

bool runT1() {
    uint64_t deliveryErr = 0;
    uint64_t fifoErr = 0;
    uint64_t orderErr = 0;
    uint64_t dueErr = 0;
    uint64_t sizeErr = 0;
    uint64_t refusedStatErr = 0;
    uint64_t totalLines = 0;

    std::mt19937_64 rng(2026122601ULL);

    // 1. Randomized multi-group cases (valid + refused lines)
    for (int tc = 0; tc < 30; ++tc) {
        BusPath bp;
        bp.setAxis(0, (tc % 2 == 0) ? 1.0 : 0.75);
        const int numBuses = 1 + (int)(rng() % 3);
        for (int b = 0; b < numBuses; ++b) {
            BusPath::BusSpec bs;
            bs.routerId = b; bs.level = b + 1;
            bs.bursts = 1 + (int)(rng() % 4);
            bs.lanes = 1 + (int)(rng() % 2);
            bs.rules.occ = 2;
            bs.rules.gap[0][0] = 4; bs.rules.gap[0][1] = 2;
            bs.rules.gap[1][0] = 20; bs.rules.gap[1][1] = 4;
            bs.rules.swgap[0][0] = 6; bs.rules.swgap[0][1] = 6;
            bs.rules.swgap[1][0] = 22; bs.rules.swgap[1][1] = 6;
            if (tc % 3 == 0) { bs.refi = 80; bs.rfc = 16; }
            bs.starve = (tc % 2 == 0) ? 0 : 40;
            bs.runLines = 4;
            bp.addBus(bs);
        }
        const int s0 = bp.addStore(0, 0, 0, 16);
        const int numRoutes = 3;
        std::vector<BusPath::Route> routes((size_t)numRoutes);
        for (int r = 0; r < numRoutes; ++r) {
            routes[(size_t)r].injToBus0 = 1 + r;
            const int K = 1 + (r % numBuses);
            for (int k = 0; k < K; ++k) {
                routes[(size_t)r].hops.push_back(
                    BusPath::RouteHop{(r + k) % numBuses, 0, (k == 0) ? 0 : 3, {s0}});
            }
        }

        const int N = 40;
        std::vector<LineReq> reqs;
        reqs.reserve((size_t)N);
        for (int i = 0; i < N; ++i) {
            LineReq lr;
            lr.cookie = (uint64_t)(i + 1);
            lr.routeIdx = (int)(rng() % (size_t)numRoutes);
            lr.routeKey = (uint64_t)lr.routeIdx;
            lr.due = (int64_t)(rng() % 40);
            lr.flits = (i == N - 1 && tc % 5 == 0) ? 0 : (1 + (int)(rng() % 4)); // inject occasional invalid flits=0
            lr.dir = (rng() & 1) ? 1 : 2;
            lr.grp = 1 + (int)(rng() % 2);
            lr.lane = -1;
            reqs.push_back(lr);
        }
        std::sort(reqs.begin(), reqs.end(), [](const LineReq& a, const LineReq& b) {
            return a.due != b.due ? a.due < b.due : a.cookie < b.cookie;
        });

        using GKey = std::tuple<uint64_t, int, int, int, int>;
        std::map<GKey, std::vector<uint64_t>> offeredOrder;
        std::map<GKey, std::vector<uint64_t>> outOrder;
        std::map<uint64_t, LineReq> reqByCookie;
        std::map<uint64_t, int> seenCount;

        BusPathQueue q(&bp);
        size_t idx = 0;
        int64_t now = 0;
        uint64_t refusedCnt = 0;
        std::vector<BusPathQueue::Out> out;

        while (idx < reqs.size() || q.size() > 0) {
            while (idx < reqs.size() && reqs[idx].due <= now) {
                const auto& r = reqs[idx++];
                reqByCookie[r.cookie] = r;
                offeredOrder[GKey{r.routeKey, r.dir, r.grp, r.lane, r.flits}].push_back(r.cookie);
                q.offer(r.cookie, &routes[(size_t)r.routeIdx], r.routeKey,
                        r.due, r.flits, r.dir, r.grp, r.lane);
            }
            q.dispatch(now, out);
            for (const auto& o : out) {
                seenCount[o.cookie]++;
                const auto& r = reqByCookie[o.cookie];
                outOrder[GKey{r.routeKey, r.dir, r.grp, r.lane, r.flits}].push_back(o.cookie);
                if (o.booked) {
                    if (o.enq < r.due) dueErr++;
                    if (o.ticks.empty() || o.ticks[0].empty() ||
                        (int64_t)o.ticks[0][0] < r.due + routes[(size_t)r.routeIdx].injToBus0) {
                        dueErr++;
                    }
                } else {
                    refusedCnt++;
                    if (!o.ticks.empty()) deliveryErr++;
                }
            }
            int64_t nxt = BusPathQueue::INF_TICK;
            if (idx < reqs.size()) nxt = std::min(nxt, reqs[idx].due);
            nxt = std::min(nxt, q.nextTick());
            if (nxt == BusPathQueue::INF_TICK) break;
            now = nxt;
        }

        if (q.size() != 0 || q.nextTick() != BusPathQueue::INF_TICK) sizeErr++;
        for (const auto& r : reqs) {
            if (seenCount[r.cookie] != 1) deliveryErr++;
        }
        if (seenCount.size() != reqs.size()) deliveryErr++;
        for (const auto& kv : offeredOrder) {
            if (outOrder[kv.first] != kv.second) fifoErr++;
        }
        if (bp.stats().refused != refusedCnt) refusedStatErr++;
        totalLines += reqs.size();
    }

    // 2. Candidate oldest-first order across distinct groups competing for a slot (catches Mutant e)
    for (int mode = 0; mode < 2; ++mode) {
        BusPath bp;
        bp.setAxis(0, 1.0);
        BusPath::BusSpec bs;
        bs.routerId = 0; bs.bursts = 2; bs.lanes = 1;
        bs.rules.occ = 2;
        bs.rules.gap[0][0] = 4; bs.rules.gap[0][1] = 0;
        bs.rules.gap[1][0] = 40; bs.rules.gap[1][1] = 4;
        bs.starve = 0;
        bp.addBus(bs);

        BusPath::Route rt;
        rt.injToBus0 = 0;
        rt.hops.push_back(BusPath::RouteHop{0, 0, 0, {}});

        BusPathQueue q(&bp);
        // Blocker at due=0 takes [0, 8)
        q.offer(100, &rt, 100, 0, 2, 2, 1, 0);
        // 4 distinct groups waiting for bus at t=8:
        // mode 0: strictly increasing due (1, 2, 3, 4); mode 1: equal due=1, distinct seq (1, 2, 3, 4)
        std::vector<uint64_t> expected = {1, 2, 3, 4};
        std::vector<uint64_t> actual;
        std::vector<BusPathQueue::Out> out;

        int64_t now = 0;
        q.dispatch(0, out); // books cookie 100 at [0, 8)
        if (out.size() != 1 || out[0].cookie != 100 || !out[0].booked) deliveryErr++;

        for (int i = 0; i < 4; ++i) {
            const int64_t d = (mode == 0) ? (int64_t)(i + 1) : 1;
            q.offer((uint64_t)(i + 1), &rt, (uint64_t)(i + 1), d, 2, 2, 1, 0);
        }
        now = 1;
        while (q.size() > 0) {
            q.dispatch(now, out);
            for (const auto& o : out) {
                if (o.booked) actual.push_back(o.cookie);
            }
            int64_t nxt = q.nextTick();
            if (nxt == BusPathQueue::INF_TICK) break;
            now = nxt;
        }
        if (actual != expected) orderErr++;
        totalLines += 5;
    }

    // 3. A line that fits nowhere and is past its deadline is refused, and counted, once
    {
        BusPath bp;
        bp.setAxis(0, 1.0);
        BusPath::BusSpec bs;
        bs.routerId = 0; bs.bursts = 8; bs.lanes = 1;
        bs.rules.occ = 4;
        bs.rules.gap[0][0] = 6; bs.rules.gap[0][1] = 0;
        bs.rules.gap[1][0] = 29; bs.rules.gap[1][1] = 6;
        bs.refi = 60; bs.rfc = 40; // available window 20 < lineAbs 48
        bs.starve = 10; bs.runLines = 5;
        bp.addBus(bs);

        BusPath::Route rt;
        rt.injToBus0 = 0;
        rt.hops.push_back(BusPath::RouteHop{0, 0, 0, {}});

        BusPathQueue q(&bp);
        q.offer(1, &rt, 1, 20, 4, 1, 1, 0); // unbookable, deadline = 20 + 0 + 50 = 70
        std::vector<BusPathQueue::Out> out;
        q.dispatch(100, out); // now = 100 >= deadline = 70
        if (out.size() != 1 || out[0].booked || q.size() != 0) deliveryErr++;
        if (bp.stats().refused != 1) refusedStatErr++;
        totalLines += 1;
    }

    const bool pass = (deliveryErr == 0 && fifoErr == 0 && orderErr == 0 &&
                       dueErr == 0 && sizeErr == 0 && refusedStatErr == 0);
    std::printf("T1 %s: lines=%llu delivery_err=%llu fifo_err=%llu order_err=%llu due_err=%llu size_err=%llu refused_stat_err=%llu\n",
                pass ? "PASS" : "FAIL",
                (unsigned long long)totalLines,
                (unsigned long long)deliveryErr,
                (unsigned long long)fifoErr,
                (unsigned long long)orderErr,
                (unsigned long long)dueErr,
                (unsigned long long)sizeErr,
                (unsigned long long)refusedStatErr);
    return pass;
}

// ============================================================================
// T2: Independent Legality Checker (spacing, refresh, hop offsets, stores)
// ============================================================================

bool runT2() {
    LegalErrors err;
    std::mt19937_64 rng(2026122602ULL);

    // 1. DDR4, DDR5, HBM3 with mixed directions, rank-group switches, refreshes, starve=254
    for (MemType mt : {MemType::DDR4, MemType::DDR5, MemType::HBM3}) {
        MemSetup ms;
        buildMemSetup(mt, 8, 4, 254, 15, /*varyInj=*/true, ms);
        BusPathQueue q(&ms.bp);

        std::vector<LineReq> reqs;
        for (int i = 0; i < 200; ++i) {
            LineReq lr;
            lr.cookie = (uint64_t)(i + 1);
            int e = i % ms.numElems;
            int t = (int)(rng() % (size_t)ms.numTargets);
            lr.routeIdx = e * ms.numTargets + t;
            lr.routeKey = (uint64_t)lr.routeIdx;
            // Cluster arrivals around first refresh window too!
            lr.due = (i < 100) ? (int64_t)(i * 3) : (int64_t)(ms.specs[0].refi - 300 + (i - 100) * 8);
            lr.flits = ms.F;
            lr.dir = (rng() & 1) ? 1 : 2;
            lr.grp = 1 + t;
            lr.lane = -1;
            reqs.push_back(lr);
        }
        std::sort(reqs.begin(), reqs.end(), [](const LineReq& a, const LineReq& b) {
            return a.due != b.due ? a.due < b.due : a.cookie < b.cookie;
        });

        std::vector<DispatchRec> log;
        std::vector<BusPathQueue::Out> out;
        size_t idx = 0;
        int64_t now = 0;
        while (idx < reqs.size() || q.size() > 0) {
            while (idx < reqs.size() && reqs[idx].due <= now) {
                const auto& r = reqs[idx++];
                q.offer(r.cookie, &ms.routes[(size_t)r.routeIdx], r.routeKey,
                        r.due, r.flits, r.dir, r.grp, r.lane);
            }
            q.dispatch(now, out);
            for (auto& o : out) {
                log.push_back(DispatchRec{now, o.cookie, o.booked, o.enq, std::move(o.ticks)});
            }
            int64_t nxt = BusPathQueue::INF_TICK;
            if (idx < reqs.size()) nxt = std::min(nxt, reqs[idx].due);
            nxt = std::min(nxt, q.nextTick());
            if (nxt == BusPathQueue::INF_TICK) break;
            now = nxt;
        }
        checkBookingsLegal(ms.specs, ms.storeCaps, 0, 1.0, ms.routes, reqs, log, err);
    }

    // 2. 40 randomized multi-bus, multi-ratio, store-constrained, refresh-enabled cases
    const double ratios[3] = {1.0, 5.0 / 12.0, 0.8};
    for (int tc = 0; tc < 40; ++tc) {
        const double ratio = ratios[tc % 3];
        const uint64_t base = (tc % 2 == 0) ? 0 : (uint64_t)(rng() % 300);
        BusPath bp;
        bp.setAxis(base, ratio);

        std::vector<BusPath::BusSpec> specs;
        const int numBuses = 1 + (int)(rng() % 3);
        for (int b = 0; b < numBuses; ++b) {
            BusPath::BusSpec bs;
            bs.routerId = b; bs.level = b + 1;
            bs.bursts = 1 + (int)(rng() % 4);
            bs.lanes = 1 + (int)(rng() % 2);
            bs.rules.occ = 1 + (int)(rng() % 3);
            for (int i = 0; i < 2; ++i) {
                for (int j = 0; j < 2; ++j) {
                    bs.rules.gap[i][j] = (i == j) ? (bs.rules.occ + (int)(rng() % 3))
                                                  : (2 + (int)(rng() % 25));
                    bs.rules.swgap[i][j] = bs.rules.gap[i][j] + (int)(rng() % 5);
                }
            }
            if (tc % 2 == 0) {
                bs.refi = 80 + (long)(rng() % 120);
                bs.rfc = 10 + (long)(rng() % 20);
            }
            bs.starve = (tc % 3 == 0) ? 0 : 30;
            bs.runLines = 5;
            bp.addBus(bs);
            specs.push_back(bs);
        }
        std::vector<int> storeCaps;
        const int numStores = numBuses;
        for (int s = 0; s < numStores; ++s) {
            int cap = 4 + (int)(rng() % 12);
            bp.addStore(s, 0, 0, cap);
            storeCaps.push_back(cap);
        }
        const int numRoutes = 3;
        std::vector<BusPath::Route> routes((size_t)numRoutes);
        for (int r = 0; r < numRoutes; ++r) {
            routes[(size_t)r].injToBus0 = 1 + (int64_t)(rng() % 5);
            const int K = 1 + (int)(rng() % numBuses);
            for (int k = 0; k < K; ++k) {
                BusPath::RouteHop h;
                h.busIdx = (r + k) % numBuses;
                h.lane = (int)(rng() % (size_t)specs[(size_t)h.busIdx].lanes);
                h.off = (k == 0) ? 0 : (1 + (int64_t)(rng() % 4));
                h.stores.push_back(h.busIdx);
                routes[(size_t)r].hops.push_back(h);
            }
        }
        std::vector<LineReq> reqs;
        for (int i = 0; i < 30; ++i) {
            LineReq lr;
            lr.cookie = (uint64_t)(i + 1);
            lr.routeIdx = (int)(rng() % (size_t)numRoutes);
            lr.routeKey = (uint64_t)lr.routeIdx;
            lr.due = (int64_t)(rng() % 120);
            // Force F >= max bursts in first 30 cases to keep nb=1 separate from nb>1 check
            lr.flits = (tc < 30) ? 4 : (1 + (int)(rng() % 4));
            lr.dir = (rng() & 1) ? 1 : 2;
            lr.grp = (int)(rng() % 3);
            lr.lane = -1;
            reqs.push_back(lr);
        }
        std::sort(reqs.begin(), reqs.end(), [](const LineReq& a, const LineReq& b) {
            return a.due != b.due ? a.due < b.due : a.cookie < b.cookie;
        });

        BusPathQueue q(&bp);
        std::vector<DispatchRec> log;
        std::vector<BusPathQueue::Out> out;
        size_t idx = 0;
        int64_t now = 0;
        while (idx < reqs.size() || q.size() > 0) {
            while (idx < reqs.size() && reqs[idx].due <= now) {
                const auto& r = reqs[idx++];
                q.offer(r.cookie, &routes[(size_t)r.routeIdx], r.routeKey,
                        r.due, r.flits, r.dir, r.grp, r.lane);
            }
            q.dispatch(now, out);
            for (auto& o : out) {
                log.push_back(DispatchRec{now, o.cookie, o.booked, o.enq, std::move(o.ticks)});
            }
            int64_t nxt = BusPathQueue::INF_TICK;
            if (idx < reqs.size()) nxt = std::min(nxt, reqs[idx].due);
            nxt = std::min(nxt, q.nextTick());
            if (nxt == BusPathQueue::INF_TICK) break;
            now = nxt;
        }
        checkBookingsLegal(specs, storeCaps, base, ratio, routes, reqs, log, err);
    }

    // 3. A later flit that starts several bursts keeps all of them out of a refresh
    {
        BusPath bp;
        bp.setAxis(0, 1.0);
        BusPath::BusSpec bs;
        bs.routerId = 0; bs.bursts = 4; bs.lanes = 1;
        bs.rules.occ = 4;
        bs.rules.gap[0][0] = 4; bs.rules.gap[0][1] = 4;
        bs.rules.gap[1][0] = 4; bs.rules.gap[1][1] = 4;
        bs.refi = 100; bs.rfc = 20;
        bp.addBus(bs);

        std::vector<BusPath::Route> routes(2);
        routes[0].injToBus0 = 8; routes[0].hops.push_back(BusPath::RouteHop{0, 0, 0, {}});
        routes[1].injToBus0 = 0; routes[1].hops.push_back(BusPath::RouteHop{0, 0, 0, {}});

        std::vector<LineReq> reqs = {
            LineReq{1, 0, 0, 72, 2, 1, 1, 0},
            LineReq{2, 1, 1, 72, 2, 1, 1, 0},
        };
        BusPathQueue q(&bp);
        q.offer(1, &routes[0], 0, 72, 2, 1, 1, 0);
        q.offer(2, &routes[1], 1, 72, 2, 1, 1, 0);
        std::vector<BusPathQueue::Out> out;
        std::vector<DispatchRec> log;
        int64_t now = 72;
        while (q.size() > 0) {
            q.dispatch(now, out);
            for (auto& o : out) log.push_back(DispatchRec{now, o.cookie, o.booked, o.enq, std::move(o.ticks)});
            int64_t nxt = q.nextTick();
            if (nxt == BusPathQueue::INF_TICK) break;
            now = nxt;
        }
        checkBookingsLegal({bs}, {}, 0, 1.0, routes, reqs, log, err);
    }

    const bool pass = (err.total() == 0);
    std::printf("T2 %s: bursts=%llu spacing_err=%llu ref_nb1_err=%llu ref_nbgt1_err=%llu hop_err=%llu store_err=%llu\n",
                pass ? "PASS" : "FAIL",
                (unsigned long long)err.burstsChecked,
                (unsigned long long)err.spacingErr,
                (unsigned long long)err.refreshErrNb1,
                (unsigned long long)err.refreshErrNbGt1,
                (unsigned long long)err.hopErr,
                (unsigned long long)err.storeErr);
    return pass;
}

// ============================================================================
// T3 & T4: Closed-loop wait bound (starve=254) and starve=0 stats check
// ============================================================================

struct ClosedCaseResult {
    MemType mt = MemType::DDR4;
    bool shared = true;
    int inflight = 1;
    double rdShare = 0.0;
    uint64_t lines = 0;
    int64_t maxWait = 0;
    double maxRatio = 0.0;
    uint64_t boundViol = 0;
    uint64_t workErr = 0;
    uint64_t aged = 0;
    uint64_t boundRuns = 0;
    bool turnBoundMissing = false;
};

struct ClosedEv {
    int64_t tick = 0;
    int elem = 0;
    int slot = 0;
    bool operator>(const ClosedEv& o) const {
        if (tick != o.tick) return tick > o.tick;
        if (elem != o.elem) return elem > o.elem;
        return slot > o.slot;
    }
};

ClosedCaseResult runClosedCase(MemType mt, bool shared, int inflight, double rdShare,
                               long starve, int runLines, uint64_t seed) {
    constexpr int NUM_ELEMS = 16;
    constexpr int64_t LIMIT = 25000;
    const int numTargets = shared ? 1 : 4;

    MemSetup ms;
    buildMemSetup(mt, NUM_ELEMS, numTargets, starve, runLines, /*varyInj=*/true, ms);
    BusPathQueue q(&ms.bp);
    OwnWorkTracker tracker;
    if (starve > 0) tracker.init(ms.specs);

    std::mt19937_64 rng(seed);
    std::priority_queue<ClosedEv, std::vector<ClosedEv>, std::greater<ClosedEv>> evq;
    for (int e = 0; e < NUM_ELEMS; ++e) {
        for (int s = 0; s < inflight; ++s) {
            evq.push(ClosedEv{(int64_t)(e + s * 2), e, s});
        }
    }

    struct Meta {
        int elem = 0;
        int slot = 0;
        int64_t due = 0;
        double workArr = 0.0;
    };
    std::vector<Meta> metas;
    metas.reserve(4096);
    std::vector<BusPathQueue::Out> out;

    ClosedCaseResult res;
    res.mt = mt;
    res.shared = shared;
    res.inflight = inflight;
    res.rdShare = rdShare;

    int64_t now = 0;
    while ((!evq.empty() && evq.top().tick <= LIMIT) || q.size() > 0) {
        while (!evq.empty() && evq.top().tick <= now && evq.top().tick <= LIMIT) {
            const ClosedEv ev = evq.top();
            evq.pop();
            const int tgt = shared ? 0 : (int)(rng() % (uint64_t)numTargets);
            const double u = (double)(rng() % 1000000ULL) / 1000000.0;
            const int dir = (u < rdShare) ? 1 : 2;
            const int grp = shared ? (1 + (ev.elem % 4)) : (1 + tgt);
            const int ridx = ev.elem * numTargets + tgt;
            const BusPath::Route* rt = &ms.routes[(size_t)ridx];
            const double wArr = (starve > 0) ? tracker.workInFront(*rt, -1, (double)ev.tick) : 0.0;
            if (starve > 0) {   // the queue must count the same work in front of the line
                double qw = 0.0;
                for (const auto& h : rt->hops) qw = std::max(qw, q.laneWork(h.busIdx, ownEffLane(ms.specs[(size_t)h.busIdx], h.lane, -1), (double)ev.tick));
                if (std::fabs(qw - wArr) > 0.5) res.workErr++;
            }
            const uint64_t cookie = (uint64_t)metas.size();
            metas.push_back(Meta{ev.elem, ev.slot, ev.tick, wArr});
            if (starve > 0) tracker.onOffer(cookie, rt, dir, -1, ev.tick);
            q.offer(cookie, rt, (uint64_t)ridx, ev.tick, ms.F, dir, grp, -1);
        }
        q.dispatch(now, out);
        for (const auto& o : out) {
            assert(o.booked);
            const Meta& m = metas[(size_t)o.cookie];
            const int64_t wait = o.enq - m.due;
            if (wait > res.maxWait) res.maxWait = wait;
            if (starve > 0) {
                const double L = tracker.maxAhead((double)now);
                tracker.onBook(o.cookie, ms.F, o.ticks);
                /* a due line books its next possible times: behind the furthest booking (L), and on the way there it can still meet
                 * one bus turn (the largest gap of the rule table) and one refresh, before which the bus stays empty for less than
                 * one line when the line does not fit any more */
                double turn = 0, line = 0;
                for (const auto& bb : ms.specs) for (int x = 0; x < 2; ++x) {
                    line = std::max(line, (double)bb.bursts * std::max(bb.rules.gap[x][x], bb.rules.occ));
                    for (int y = 0; y < 2; ++y) turn = std::max(turn, (double)bb.rules.gap[x][y]);
                }
                const double bound = m.workArr + (double)ms.rfc + (double)starve + L + (double)ms.rfc + turn + line;
                const double ratio = (bound > 0.0) ? ((double)wait / bound) : 0.0;
                if (ratio > res.maxRatio) res.maxRatio = ratio;
                if ((double)wait > bound + 1e-6) res.boundViol++;
            }
            res.lines++;
            const int64_t deliv = (int64_t)o.ticks.back().back();
            const int64_t think = 10 + (int64_t)(rng() % 80);
            if (deliv + think <= LIMIT) {
                evq.push(ClosedEv{deliv + think, m.elem, m.slot});
            }
        }
        int64_t nxt = BusPathQueue::INF_TICK;
        if (!evq.empty() && evq.top().tick <= LIMIT) nxt = std::min(nxt, evq.top().tick);
        nxt = std::min(nxt, q.nextTick());
        if (nxt == BusPathQueue::INF_TICK) break;
        now = nxt;
    }

    assert(q.size() == 0);
    const auto qs = q.stats();
    res.aged = qs.aged;
    res.boundRuns = qs.boundRuns;
    if (starve > 0 && shared && rdShare > 0.0 && rdShare < 1.0 && res.boundRuns == 0) {
        res.turnBoundMissing = true;
    }
    return res;
}

bool runT3(bool printTable) {
    const MemType mts[3] = {MemType::DDR4, MemType::DDR5, MemType::HBM3};
    const double rdShares[5] = {0.0, 1.0 / 32.0, 0.25, 0.5, 1.0};
    const int inflights[2] = {1, 8};

    std::vector<ClosedCaseResult> results;
    results.reserve(60);

    uint64_t seed = 2026122603ULL;
    uint64_t totalViol = 0;
    uint64_t violCases = 0;
    uint64_t workErr = 0;
    uint64_t turnMissing = 0;
    uint64_t totalAged = 0;
    uint64_t totalBr = 0;
    int64_t worstWait = 0;
    double worstRatio = 0.0;

    for (MemType mt : mts) {
        for (int sh = 1; sh >= 0; --sh) {
            for (int infl : inflights) {
                for (double rs : rdShares) {
                    ClosedCaseResult r = runClosedCase(mt, sh != 0, infl, rs, 254, 15, seed++);
                    totalViol += r.boundViol;
                    workErr += r.workErr;
                    if (r.boundViol > 0) violCases++;
                    if (r.turnBoundMissing) turnMissing++;
                    totalAged += r.aged;
                    totalBr += r.boundRuns;
                    if (r.maxWait > worstWait) worstWait = r.maxWait;
                    if (r.maxRatio > worstRatio) worstRatio = r.maxRatio;
                    results.push_back(r);
                }
            }
        }
    }

    const bool pass = (totalViol == 0 && workErr == 0 && turnMissing == 0);
    std::printf("T3 %s: cases=60 viol_cases=%llu total_viol=%llu work_err=%llu turn_missing=%llu worst_wait=%lld worst_ratio=%.3f aged=%llu boundRuns=%llu\n",
                pass ? "PASS" : "FAIL",
                (unsigned long long)violCases,
                (unsigned long long)totalViol,
                (unsigned long long)workErr,
                (unsigned long long)turnMissing,
                (long long)worstWait,
                worstRatio,
                (unsigned long long)totalAged,
                (unsigned long long)totalBr);

    if (printTable) {
        std::printf("T3_TABLE: mem target infl rdShare lines maxWait maxRatio viol aged boundRuns\n");
        for (const auto& r : results) {
            std::printf("  %-4s %-6s %d %.4f %5llu %6lld %.4f %4llu %4llu %4llu\n",
                        memName(r.mt), r.shared ? "shared" : "random", r.inflight, r.rdShare,
                        (unsigned long long)r.lines, (long long)r.maxWait, r.maxRatio,
                        (unsigned long long)r.boundViol, (unsigned long long)r.aged,
                        (unsigned long long)r.boundRuns);
        }
    }
    return pass;
}

bool runT4() {
    const MemType mts[3] = {MemType::DDR4, MemType::DDR5, MemType::HBM3};
    const double rdShares[5] = {0.0, 1.0 / 32.0, 0.25, 0.5, 1.0};
    const int inflights[2] = {1, 8};

    uint64_t seed = 2026122603ULL;
    uint64_t totalLines = 0;
    uint64_t totalAged = 0;
    uint64_t totalBr = 0;

    for (MemType mt : mts) {
        for (int sh = 1; sh >= 0; --sh) {
            for (int infl : inflights) {
                for (double rs : rdShares) {
                    ClosedCaseResult r = runClosedCase(mt, sh != 0, infl, rs, 0, 15, seed++);
                    totalLines += r.lines;
                    totalAged += r.aged;
                    totalBr += r.boundRuns;
                }
            }
        }
    }

    const bool pass = (totalAged == 0 && totalBr == 0);
    std::printf("T4 %s: cases=60 lines=%llu aged=%llu boundRuns=%llu\n",
                pass ? "PASS" : "FAIL",
                (unsigned long long)totalLines,
                (unsigned long long)totalAged,
                (unsigned long long)totalBr);
    return pass;
}

// ============================================================================
// T5: nextTick() > now while waiting; tick-by-tick == nextTick()-jumping
// ============================================================================

bool runT5() {
    std::mt19937_64 rng(2026122605ULL);
    const double ratios[5] = {1.0, 5.0 / 12.0, 0.8, 1.7, 0.33};
    const long starves[5] = {0, 1, 10, 40, 254};

    uint64_t badNextTick = 0;
    uint64_t mismatches = 0;
    uint64_t totalAged = 0;
    uint64_t totalBr = 0;

    for (int tc = 0; tc < 100; ++tc) {
        const double ratio = ratios[tc % 5];
        const uint64_t base = (tc % 3 == 0) ? 0 : (uint64_t)(rng() % 400);
        const long starve = starves[(tc / 5) % 5];

        BusPath bpJ, bpT;
        bpJ.setAxis(base, ratio);
        bpT.setAxis(base, ratio);

        const int nb = 1 + (int)(rng() % 3);
        for (int b = 0; b < nb; ++b) {
            BusPath::BusSpec bs;
            bs.routerId = b; bs.level = b + 1;
            bs.bursts = (b == 0 && tc % 4 == 0) ? 1 : (1 + (int)(rng() % 4));
            bs.lanes = 1 + (int)(rng() % 2);
            bs.rules.occ = 1 + (int)(rng() % 3);
            for (int i = 0; i < 2; ++i) {
                for (int j = 0; j < 2; ++j) {
                    bs.rules.gap[i][j] = (i == j) ? (bs.rules.occ + (int)(rng() % 3))
                                                  : (1 + (int)(rng() % 24));
                    bs.rules.swgap[i][j] = bs.rules.gap[i][j] + (int)(rng() % 4);
                }
            }
            if (tc % 2 == 0 && !(b == 0 && tc % 4 == 0)) {
                bs.refi = 60 + (long)(rng() % 100);
                bs.rfc = 10 + (long)(rng() % 18);
            }
            bs.starve = starve;
            bs.runLines = 1 + (int)(rng() % 6);
            bpJ.addBus(bs);
            bpT.addBus(bs);
        }

        const int ns = 1 + (int)(rng() % 3);
        for (int s = 0; s < ns; ++s) {
            const int cap = 3 + (int)(rng() % 10);
            bpJ.addStore(s, 0, 0, cap);
            bpT.addStore(s, 0, 0, cap);
        }

        const int nr = 2 + (int)(rng() % 4);
        std::vector<BusPath::Route> routes((size_t)nr);
        for (int r = 0; r < nr; ++r) {
            routes[(size_t)r].injToBus0 = 1 + (r % 4);
            const int K = 1 + (int)(rng() % nb);
            for (int k = 0; k < K; ++k) {
                BusPath::RouteHop h;
                h.busIdx = (r + k) % nb;
                h.lane = (int)(rng() % (size_t)bpJ.buses()[(size_t)h.busIdx].lanes);
                h.off = (k == 0) ? 0 : (1 + (int64_t)(rng() % 4));
                if (rng() % 2 == 0) h.stores.push_back((int)(rng() % ns));
                routes[(size_t)r].hops.push_back(h);
            }
        }

        const int nl = 20 + (int)(rng() % 30);
        std::vector<LineReq> reqs((size_t)nl);
        for (int i = 0; i < nl; ++i) {
            reqs[(size_t)i].cookie = (uint64_t)(i + 1);
            reqs[(size_t)i].routeIdx = (int)(rng() % nr);
            reqs[(size_t)i].routeKey = (uint64_t)reqs[(size_t)i].routeIdx;
            reqs[(size_t)i].due = (int64_t)(rng() % 50);
            reqs[(size_t)i].flits = 1 + (int)(rng() % 4);
            reqs[(size_t)i].dir = (rng() & 1) ? 1 : 2;
            reqs[(size_t)i].grp = (int)(rng() % 3);
            reqs[(size_t)i].lane = (rng() % 3 == 0) ? -1 : (int)(rng() % 2);
        }
        std::sort(reqs.begin(), reqs.end(), [](const LineReq& a, const LineReq& b) {
            return a.due != b.due ? a.due < b.due : a.cookie < b.cookie;
        });

        // 1. Jumping to nextTick()
        BusPathQueue qJ(&bpJ);
        std::vector<DispatchRec> logJ;
        {
            size_t idx = 0;
            int64_t now = 0;
            std::vector<BusPathQueue::Out> out;
            while (idx < reqs.size() || qJ.size() > 0) {
                while (idx < reqs.size() && reqs[idx].due <= now) {
                    const auto& r = reqs[idx++];
                    qJ.offer(r.cookie, &routes[(size_t)r.routeIdx], r.routeKey,
                             r.due, r.flits, r.dir, r.grp, r.lane);
                }
                qJ.dispatch(now, out);
                for (auto& o : out) {
                    logJ.push_back(DispatchRec{now, o.cookie, o.booked, o.enq, std::move(o.ticks)});
                }
                if (qJ.size() > 0) {
                    if (!(qJ.nextTick() > now)) {
                        badNextTick++;
                        break;
                    }
                } else if (qJ.nextTick() != BusPathQueue::INF_TICK) {
                    badNextTick++;
                    break;
                }
                int64_t nxt = BusPathQueue::INF_TICK;
                if (idx < reqs.size()) nxt = std::min(nxt, reqs[idx].due);
                nxt = std::min(nxt, qJ.nextTick());
                if (nxt == BusPathQueue::INF_TICK) break;
                now = nxt;
            }
            totalAged += qJ.stats().aged;
            totalBr += qJ.stats().boundRuns;
        }

        // 2. Visiting every tick
        BusPathQueue qT(&bpT);
        std::vector<DispatchRec> logT;
        {
            size_t idx = 0;
            int64_t now = 0;
            std::vector<BusPathQueue::Out> out;
            while (idx < reqs.size() || qT.size() > 0) {
                while (idx < reqs.size() && reqs[idx].due <= now) {
                    const auto& r = reqs[idx++];
                    qT.offer(r.cookie, &routes[(size_t)r.routeIdx], r.routeKey,
                             r.due, r.flits, r.dir, r.grp, r.lane);
                }
                qT.dispatch(now, out);
                for (auto& o : out) {
                    logT.push_back(DispatchRec{now, o.cookie, o.booked, o.enq, std::move(o.ticks)});
                }
                now++;
                if (now > 200000) break;
            }
        }

        if (logJ != logT) mismatches++;
    }

    const bool pass = (badNextTick == 0 && mismatches == 0);
    std::printf("T5 %s: cases=100 bad_nextTick=%llu mismatches=%llu aged=%llu boundRuns=%llu\n",
                pass ? "PASS" : "FAIL",
                (unsigned long long)badNextTick,
                (unsigned long long)mismatches,
                (unsigned long long)totalAged,
                (unsigned long long)totalBr);
    return pass;
}

// ============================================================================
// T6: clear(), resetStats(), rebaseStats()
// ============================================================================

bool runT6() {
    uint64_t clearSameBpErr = 0;
    uint64_t clearAttachErr = 0;
    uint64_t clearFreshBpErr = 0;
    uint64_t midClearErr = 0;
    uint64_t statsErr = 0;

    auto makeBusPath = [](bool callSetAxis) {
        BusPath bp;
        if (callSetAxis) bp.setAxis(0, 1.0);
        BusPath::BusSpec b0;
        b0.routerId = 0; b0.level = 1; b0.bursts = 2; b0.lanes = 1;
        b0.rules.occ = 2;
        b0.rules.gap[0][0] = 4; b0.rules.gap[0][1] = 0;
        b0.rules.gap[1][0] = 41; b0.rules.gap[1][1] = 4;
        b0.refi = 6240; b0.rfc = 560; b0.starve = 60; b0.runLines = 4;
        bp.addBus(b0);

        BusPath::BusSpec b1;
        b1.routerId = 1; b1.level = 2; b1.bursts = 2; b1.lanes = 1;
        b1.rules.occ = 2;
        b1.rules.gap[0][0] = 2; b1.rules.gap[0][1] = 7;
        b1.rules.gap[1][0] = 35; b1.rules.gap[1][1] = 2;
        b1.refi = 6240; b1.rfc = 560; b1.starve = 60; b1.runLines = 4;
        bp.addBus(b1);

        bp.addStore(0, 0, 0, 24);
        bp.addStore(1, 0, 0, 24);
        return bp;
    };

    std::vector<BusPath::Route> routes(4);
    for (int r = 0; r < 4; ++r) {
        routes[(size_t)r].injToBus0 = 2 + r;
        routes[(size_t)r].hops.push_back(BusPath::RouteHop{0, 0, 0, {0}});
        routes[(size_t)r].hops.push_back(BusPath::RouteHop{1, 0, 4, {1}});
    }

    std::mt19937_64 rng(2026122606ULL);
    std::vector<LineReq> reqs;
    for (int i = 0; i < 60; ++i) {
        LineReq lr;
        lr.cookie = (uint64_t)(i + 1);
        lr.routeIdx = i % 4;
        lr.routeKey = (uint64_t)lr.routeIdx;
        lr.due = (int64_t)(i * 2);
        lr.flits = 2;
        lr.dir = (i % 5 == 4) ? 1 : 2;   // the first read comes after writes: it needs the bound on the turn
        lr.grp = 1;
        lr.lane = 0;
        reqs.push_back(lr);
    }

    auto runWorkload = [&](BusPathQueue& q, std::vector<DispatchRec>& log) {
        log.clear();
        size_t idx = 0;
        int64_t now = 0;
        std::vector<BusPathQueue::Out> out;
        while (idx < reqs.size() || q.size() > 0) {
            while (idx < reqs.size() && reqs[idx].due <= now) {
                const auto& r = reqs[idx++];
                q.offer(r.cookie, &routes[(size_t)r.routeIdx], r.routeKey,
                        r.due, r.flits, r.dir, r.grp, r.lane);
            }
            q.dispatch(now, out);
            for (auto& o : out) {
                log.push_back(DispatchRec{now, o.cookie, o.booked, o.enq, std::move(o.ticks)});
            }
            int64_t nxt = BusPathQueue::INF_TICK;
            if (idx < reqs.size()) nxt = std::min(nxt, reqs[idx].due);
            nxt = std::min(nxt, q.nextTick());
            if (nxt == BusPathQueue::INF_TICK) break;
            now = nxt;
        }
    };

    // 6a: bp.clear() + q.clear() + resetStats()
    BusPath bp = makeBusPath(/*callSetAxis=*/true);
    BusPathQueue q(&bp);
    std::vector<DispatchRec> log1, log2;
    runWorkload(q, log1);
    const auto s1 = q.stats();

    bp.clear();
    q.clear();
    q.resetStats();
    {
        const auto sz = q.stats();
        if (sz.peakWaiting != 0 || sz.trials != 0 || sz.turnHolds != 0 ||
            sz.boundRuns != 0 || sz.aged != 0 || sz.waitSum != 0 || sz.waitMax != 0) {
            statsErr++;
        }
    }
    runWorkload(q, log2);
    const auto s2 = q.stats();
    if (log1 != log2) clearSameBpErr++;
    if (s1.peakWaiting != s2.peakWaiting || s1.trials != s2.trials ||
        s1.turnHolds != s2.turnHolds || s1.boundRuns != s2.boundRuns || s1.aged != s2.aged ||
        s1.waitSum != s2.waitSum || s1.waitMax != s2.waitMax) {
        statsErr++;
    }

    // 6b: fresh BusPath + q.attach(&bp2)
    {
        BusPath bp2 = makeBusPath(/*callSetAxis=*/false);
        q.attach(&bp2);
        std::vector<DispatchRec> logAttach;
        runWorkload(q, logAttach);
        if (log1 != logAttach) clearAttachErr++;
    }

    // 6c: clear() in the middle of a run, at many moments (lines waiting, directions waiting for the turn), then the same run again
    for (int64_t stop = 1; stop < 400; stop += 3) {
        BusPath bpMid = makeBusPath(/*callSetAxis=*/true);
        BusPathQueue qMid(&bpMid);
        std::vector<BusPathQueue::Out> out;
        size_t idx = 0;
        for (int64_t now = 0; now < stop;) {
            for (; idx < reqs.size() && reqs[idx].due <= now; ++idx) {
                const auto& r = reqs[idx];
                qMid.offer(r.cookie, &routes[(size_t)r.routeIdx], r.routeKey, r.due, r.flits, r.dir, r.grp, r.lane);
            }
            qMid.dispatch(now, out);
            int64_t nxt = qMid.nextTick();
            if (idx < reqs.size()) nxt = std::min(nxt, reqs[idx].due);
            if (nxt == BusPathQueue::INF_TICK) break;
            now = nxt;
        }
        bpMid.clear();
        qMid.clear();
        if (qMid.size() != 0 || qMid.nextTick() != BusPathQueue::INF_TICK) midClearErr++;
        std::vector<DispatchRec> logAfterMid;
        runWorkload(qMid, logAfterMid);
        if (log1 != logAfterMid) midClearErr++;
    }

    // 6d: rebaseStats() mid-run
    {
        BusPath bpReb = makeBusPath(/*callSetAxis=*/true);
        BusPathQueue qReb(&bpReb);
        std::vector<BusPathQueue::Out> out;
        size_t idx = 0;
        int64_t now = 0;
        bool rebased = false;
        size_t sizeAtRebase = 0;
        while (idx < reqs.size() || qReb.size() > 0) {
            while (idx < reqs.size() && reqs[idx].due <= now) {
                const auto& r = reqs[idx++];
                qReb.offer(r.cookie, &routes[(size_t)r.routeIdx], r.routeKey,
                           r.due, r.flits, r.dir, r.grp, r.lane);
            }
            qReb.dispatch(now, out);
            if (!rebased && idx >= 30 && qReb.size() > 0) {
                rebased = true;
                sizeAtRebase = qReb.size();
                qReb.rebaseStats();
                const auto sr = qReb.stats();
                if (sr.peakWaiting != sizeAtRebase || sr.trials != 0 ||
                    sr.turnHolds != 0 || sr.boundRuns != 0 || sr.aged != 0 ||
                    sr.waitSum != 0 || sr.waitMax != 0) {
                    statsErr++;
                }
            }
            int64_t nxt = BusPathQueue::INF_TICK;
            if (idx < reqs.size()) nxt = std::min(nxt, reqs[idx].due);
            nxt = std::min(nxt, qReb.nextTick());
            if (nxt == BusPathQueue::INF_TICK) break;
            now = nxt;
        }
        const auto sEnd = qReb.stats();
        if (!rebased || sEnd.trials == 0 || sEnd.peakWaiting < sizeAtRebase ||
            sEnd.trials >= s1.trials) {
            statsErr++;
        }
    }

    // 6e: a cleared queue on a new BusPath, whose booking count starts at 0 again
    {
        auto makeSimpleBP = []() {
            BusPath b;
            BusPath::BusSpec bs;
            bs.routerId = 0; bs.bursts = 2; bs.lanes = 1;
            bs.rules.occ = 2;
            bs.rules.gap[0][0] = 4; bs.rules.gap[0][1] = 0;
            bs.rules.gap[1][0] = 40; bs.rules.gap[1][1] = 4;
            b.addBus(bs);
            return b;
        };
        BusPath::Route rt0;
        rt0.injToBus0 = 0;
        rt0.hops.push_back(BusPath::RouteHop{0, 0, 0, {}});

        BusPath bpFresh = makeSimpleBP();
        BusPathQueue qFresh(&bpFresh);
        auto runTwo = [&](std::vector<DispatchRec>& log) {
            log.clear();
            qFresh.offer(1, &rt0, 1, 0, 2, 2, 1, 0);
            qFresh.offer(2, &rt0, 1, 0, 2, 2, 1, 0);
            std::vector<BusPathQueue::Out> out;
            int64_t now = 0;
            while (qFresh.size() > 0) {
                qFresh.dispatch(now, out);
                for (auto& o : out) {
                    log.push_back(DispatchRec{now, o.cookie, o.booked, o.enq, std::move(o.ticks)});
                }
                int64_t nxt = qFresh.nextTick();
                if (nxt == BusPathQueue::INF_TICK) break;
                now = nxt;
            }
        };
        std::vector<DispatchRec> logF1, logF2;
        runTwo(logF1);
        bpFresh = makeSimpleBP(); // fresh BusPath, bookGen()==0
        qFresh.clear();
        runTwo(logF2);
        if (logF1 != logF2) clearFreshBpErr++;
    }

    const bool pass = (clearSameBpErr == 0 && clearAttachErr == 0 && clearFreshBpErr == 0 &&
                       midClearErr == 0 && statsErr == 0);
    std::printf("T6 %s: clear_same_err=%llu attach_err=%llu clear_fresh_err=%llu mid_clear_err=%llu stats_err=%llu\n",
                pass ? "PASS" : "FAIL",
                (unsigned long long)clearSameBpErr,
                (unsigned long long)clearAttachErr,
                (unsigned long long)clearFreshBpErr,
                (unsigned long long)midClearErr,
                (unsigned long long)statsErr);
    return pass;
}

} // namespace

int main(int argc, char** argv) {
    bool printT3Table = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--t3-table") == 0) printT3Table = true;
    }

    bool allOk = true;
    allOk &= runT1();
    allOk &= runT2();
    allOk &= runT3(printT3Table);
    allOk &= runT4();
    allOk &= runT5();
    allOk &= runT6();
    std::printf("BUS_PATH_QUEUE %s\n", allOk ? "PASS" : "FAIL");
    return allOk ? 0 : 1;
}

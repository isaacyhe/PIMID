/*
 * BusPath -- end-to-end DRAM bus path reservation on the simulated axis.
 *
 * (1.14.27): a data line reserves every bus on its route in one step when its
 * record is taken, keeping column/turnaround/rank-switch spacing, all-bank
 * refresh windows, and configured intermediate store capacities (filling the
 * store nearest to each bus first). Bookings persist across batches on the
 * absolute axis (abs = base + tick * ratio) and are pruned as batches advance.
 *
 * No gem5 includes; unit-testable standalone.
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_0_BUSPATH_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_BUSPATH_HH__

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <utility>
#include <vector>

#include "LaneCalendar.hh"

namespace gem5 {
namespace ruby {
namespace garnet {

class BusPath {
  public:
    struct BusSpec {
        int routerId = -1;
        int level = 0;
        int bursts = 1;
        int lanes = 1;
        LaneCalendar::Rules rules;
        long refi = 0;
        long rfc = 0;
        long starve = 0;    // (1.14.34): network cycles before turn starvation bound fires (0: off)
        int runLines = 15;  // (1.14.34): lines booked ahead when bound fires
        std::vector<LaneCalendar> cal;
    };

    struct Store {
        int routerId = -1;
        int inport = -1;
        int dirClass = 0;
        int capacity = 0;
        int peak = 0;
        std::map<double, int> pts;

        void clear() {
            pts.clear();
            peak = 0;
        }

        void prune(double base) {
            auto it = pts.upper_bound(base);
            if (it == pts.begin()) return;
            auto keep = std::prev(it);
            if (keep != pts.begin()) pts.erase(pts.begin(), keep);
            if (!pts.empty() && pts.begin()->second == 0) pts.erase(pts.begin());
        }

        void addInterval(double a, double b, int delta, double eps) {
            if (!(b - a > eps) || delta == 0) return;
            auto snap = [&](double x) -> double {
                auto it = pts.lower_bound(x - eps);
                if (it != pts.end() && std::abs(it->first - x) <= eps) return it->first;
                return x;
            };
            a = snap(a);
            b = snap(b);
            if (!(b > a)) return;
            auto splitAt = [&](double x) {
                auto it = pts.lower_bound(x);
                if (it != pts.end() && it->first == x) return it;
                int v = (it == pts.begin()) ? 0 : std::prev(it)->second;
                return pts.emplace_hint(it, x, v);
            };
            auto itA = splitAt(a);
            auto itB = splitAt(b);
            for (auto it = itA; it != itB; ++it) {
                it->second += delta;
                if (it->second > peak) peak = it->second;
            }
            auto coalesce = [&](std::map<double, int>::iterator it) {
                if (it == pts.end()) return;
                if (it != pts.begin()) {
                    auto prev = std::prev(it);
                    if (prev->second == it->second) {
                        pts.erase(it);
                        return;
                    }
                } else if (it->second == 0) {
                    pts.erase(it);
                    return;
                }
            };
            coalesce(itB);
            coalesce(itA);
            if (!pts.empty() && pts.begin()->second == 0) pts.erase(pts.begin());
        }
    };

    struct RouteHop {
        int busIdx = -1;
        int lane = 0;
        int64_t off = 0;
        std::vector<int> stores; // indices into m_stores, nearest to this bus first
    };

    struct PortStep {
        int portIdx = -1;
        int startBus = -1; // -1 = enqTick + startOff; >= 0 = x[startBus][0] + startOff
        int64_t startOff = 0;
        int endBus = -1;   // -1 = enqTick + F + endOff; >= 0 = x[endBus][F - 1] + endOff
        int64_t endOff = 0;
    };

    struct Route {
        int64_t injToBus0 = 0;
        std::vector<RouteHop> hops;
        std::vector<PortStep> ports;
    };

    struct Stats {
        uint64_t lines = 0;
        uint64_t bursts = 0;
        uint64_t refused = 0;
        int peakStore = 0;
        int peakStoreCap = 0;
        int peakPortOpen = 0;
        int peakPortVcs = 0;
        uint64_t portVcWarnings = 0;
    };

    // (1.14.34): read-only trial result for BusPathQueue
    struct Trial {
        int64_t enq = 0;
        int64_t turnWait = 0;
        int firstTurnHop = -1;      // first hop (k >= 0) waiting for a turn
    };

    static int burstsStarted(int f, int F, int b) {
        if (b <= 1) return (f == 0) ? 1 : 0;
        const long n = (F > 1) ? (long)F : 1L;
        const long k = (f < 0) ? 0L : ((f >= n) ? n - 1 : (long)f);
        return (int)(((k + 1) * (long)b) / n - (k * (long)b) / n);
    }

    int addBus(const BusSpec& spec) {
        BusSpec b = spec;
        if (b.lanes < 1) b.lanes = 1;
        if (b.bursts < 1) b.bursts = 1;
        if (b.runLines < 1) b.runLines = 1;
        b.cal.assign((size_t)b.lanes, LaneCalendar());
        {
            const bool hasRef = (b.rfc > 0 && b.refi > b.rfc);
            const double R = hasRef ? (double)b.refi * m_ratio : 0.0;
            const double C = hasRef ? (double)b.rfc * m_ratio : 0.0;
            for (auto& c : b.cal) c.setSpec(b.rules, m_ratio, R, C);
        }
        const int idx = (int)m_buses.size();
        if (b.routerId >= 0) {
            if ((size_t)b.routerId >= m_routerToBus.size()) {
                m_routerToBus.resize((size_t)b.routerId + 1, -1);
            }
            m_routerToBus[(size_t)b.routerId] = idx;
        }
        m_buses.push_back(std::move(b));
        return idx;
    }

    int busIndexForRouter(int routerId) const {
        if (routerId < 0 || (size_t)routerId >= m_routerToBus.size()) return -1;
        return m_routerToBus[(size_t)routerId];
    }

    int addStore(int routerId, int inport, int dirClass, int capacity) {
        Store s;
        s.routerId = routerId;
        s.inport = inport;
        s.dirClass = dirClass;
        s.capacity = std::max(0, capacity);
        const int idx = (int)m_stores.size();
        m_stores.push_back(std::move(s));
        return idx;
    }

    int addPort(int routerId, int inport, int dirClass, int vcs) {
        Store p;
        p.routerId = routerId;
        p.inport = inport;
        p.dirClass = dirClass;
        p.capacity = std::max(0, vcs);
        const int idx = (int)m_ports.size();
        m_ports.push_back(std::move(p));
        return idx;
    }

    void setAxis(uint64_t base, double ratio) {
        m_base = base;
        m_ratio = ratio > 0.0 ? ratio : 1.0;
        m_eps = 1e-6 * std::min(1.0, m_ratio);
        for (auto& b : m_buses) {
            const bool hasRef = (b.rfc > 0 && b.refi > b.rfc);
            const double R = hasRef ? (double)b.refi * m_ratio : 0.0;
            const double C = hasRef ? (double)b.rfc * m_ratio : 0.0;
            for (auto& c : b.cal) c.setSpec(b.rules, m_ratio, R, C);
        }
    }

    void prune(uint64_t base) {
        for (auto& b : m_buses) {
            for (auto& c : b.cal) c.prune((double)base);
        }
        for (auto& s : m_stores) {
            s.prune((double)base);
        }
        for (auto& p : m_ports) {
            p.prune((double)base);
        }
    }

    void clear() {
        for (auto& b : m_buses) {
            for (auto& c : b.cal) c.clear();
        }
        for (auto& s : m_stores) s.clear();
        for (auto& p : m_ports) p.clear();
        m_warnedVc = false;
        m_stats = Stats{};
    }

    void rebaseStats() {
        m_baseLines = m_stats.lines;
        m_baseBursts = m_stats.bursts;
        m_baseRefused = m_stats.refused;
        for (auto& s : m_stores) s.peak = 0;
        for (auto& p : m_ports) p.peak = 0;
        m_stats.peakStore = 0;
        m_stats.peakStoreCap = 0;
        m_stats.peakPortOpen = 0;
        m_stats.peakPortVcs = 0;
        for (const auto& s : m_stores) {
            if (s.capacity > m_stats.peakStoreCap) m_stats.peakStoreCap = s.capacity;
        }
    }

    Stats stats() const {
        Stats out = m_stats;
        out.lines -= m_baseLines;
        out.bursts -= m_baseBursts;
        out.refused -= m_baseRefused;
        int p = 0, q = 0;
        for (const auto& s : m_stores) {
            if (s.peak > p || (s.peak == p && s.capacity > q)) {
                p = s.peak;
                q = s.capacity;
            }
        }
        out.peakStore = p;
        out.peakStoreCap = q;
        int po = 0, pv = 0;
        for (const auto& pt : m_ports) {
            if (pt.peak > po || (pt.peak == po && pt.capacity > pv)) {
                po = pt.peak;
                pv = pt.capacity;
            }
        }
        out.peakPortOpen = po;
        out.peakPortVcs = pv;
        return out;
    }

    const std::vector<BusSpec>& buses() const { return m_buses; }
    const std::vector<Store>& stores() const { return m_stores; }
    const std::vector<Store>& ports() const { return m_ports; }
    uint64_t base() const { return m_base; }
    double ratio() const { return m_ratio; }
    double absOf(int64_t tk) const { return (double)m_base + (double)tk * m_ratio; }
    int effLane(int busIdx, int hopLane, int laneOverride) const {
        const auto& b = m_buses[(size_t)busIdx];
        return clampLane(b, laneOverride >= 0 ? laneOverride : hopLane);
    }
    void recordRefused() { m_stats.refused++; }


    /* (1.14.34): read-only trial returning the plan reserve() would commit without
     * booking anything or changing any statistic. */
    bool trial(const Route& route, int64_t dueTick, int F, int dir, int grp,
               int lane, Trial& out) const {
        out = Trial{};
        if (!plan(route, dueTick, F, dir, grp, lane, m_plan)) return false;
        fillTrial(route, dueTick, F, dir, grp, lane, m_plan, out);
        return true;
    }

    /* (1.14.34): commit the plan populated by an immediately preceding successful trial(). */
    void commitLastPlan(const Route& route, int F, int dir, int grp, int lane,
                        std::vector<std::vector<uint64_t>>& outTicks) {
        commit(route, F, dir, grp, lane, m_plan, outTicks);
    }

    /* Reserve all buses on `route` for one line of F flits, due at `dueTick`,
     * direction `dir` (1 read, 2 write), group tag `grp`.
     * Returns true and populates `outTicks[k][f]` (size K x F) on success;
     * returns false and increments refused counter if impossible. */
    bool reserve(const Route& route, int64_t dueTick, int F, int dir, int grp,
                 std::vector<std::vector<uint64_t>>& outTicks, int laneOverride = -1) {
        if (!plan(route, dueTick, F, dir, grp, laneOverride, m_plan)) {
            m_stats.refused++;
            return false;
        }
        commit(route, F, dir, grp, laneOverride, m_plan, outTicks);
        return true;
    }

  private:
    struct Overflow {
        int flitStar = 0;
        int64_t reqPrevTick = 0;
    };

    struct Plan {
        int K = 0;
        int F = 0;
        int64_t s0 = 0;
        std::vector<int> nb;
        std::vector<int> prevBurstFlit;
        std::vector<int> firstBurstFlit;
        std::vector<int64_t> ownTicks;
        std::vector<int64_t> x;
        std::vector<int64_t> a;
        std::vector<Overflow> overflows;
        std::vector<int64_t> req;
    };

    static constexpr int64_t INF_TICK = std::numeric_limits<int64_t>::max() / 4;

    bool plan(const Route& route, int64_t dueTick, int F, int dir, int grp,
              int laneOverride, Plan& p) const {
        const int K = (int)route.hops.size();
        if (K <= 0 || F <= 0 || (dir != 1 && dir != 2)) return false;

        const size_t KF = (size_t)K * (size_t)F;
        p.K = K;
        p.F = F;
        p.nb.assign(KF, 0);
        p.prevBurstFlit.assign(KF, -1);
        p.firstBurstFlit.assign((size_t)K, -1);
        p.ownTicks.assign((size_t)K, 0);
        p.x.assign(KF, 0);
        p.a.assign(KF, 0);

        long maxRefi = 0;
        double maxBookedAbs = (double)m_base + (double)(dueTick + route.injToBus0) * m_ratio;

        for (int k = 0; k < K; ++k) {
            const BusSpec& b = m_buses[(size_t)route.hops[(size_t)k].busIdx];
            const int lane = clampLane(b, laneOverride >= 0 ? laneOverride : route.hops[(size_t)k].lane);
            p.ownTicks[(size_t)k] = (int64_t)std::max(b.rules.gap[dir - 1][dir - 1], b.rules.occ);
            int lastB = -1;
            const size_t row = (size_t)k * (size_t)F;
            for (int f = 0; f < F; ++f) {
                const int nbf = burstsStarted(f, F, b.bursts);
                p.nb[row + (size_t)f] = nbf;
                if (nbf > 0) {
                    p.prevBurstFlit[row + (size_t)f] = lastB;
                    lastB = f;
                    if (p.firstBurstFlit[(size_t)k] < 0) p.firstBurstFlit[(size_t)k] = f;
                }
            }
            if (b.rfc > 0 && b.refi > b.rfc) {
                if (b.refi > maxRefi) maxRefi = b.refi;
                const int d = dir - 1;
                const double lineAbs = (double)b.bursts * (double)std::max(b.rules.gap[d][d], b.rules.occ) * m_ratio;
                const double R = (double)b.refi * m_ratio;
                const double C = (double)b.rfc * m_ratio;
                if (lineAbs > (R - C) + 1e-6) {
                    if ((double)m_base + (double)(dueTick + route.injToBus0) * m_ratio + lineAbs > R + 1e-6) {
                        return false;
                    }
                }
            }
            const auto& cal = b.cal[(size_t)lane];
            if (!cal.empty()) {
                const auto& lastE = cal.lastEntry();
                const int d = dir - 1;
                const int maxNeed = std::max(b.rules.occ, std::max(b.rules.gap[0][d], std::max(b.rules.gap[1][d],
                                    std::max(b.rules.swgap[0][d], b.rules.swgap[1][d]))));
                maxBookedAbs = std::max(maxBookedAbs, lastE.last + (double)maxNeed * m_ratio);
            }
            for (int sidx : route.hops[(size_t)k].stores) {
                const auto& st = m_stores[(size_t)sidx];
                if (!st.pts.empty()) {
                    maxBookedAbs = std::max(maxBookedAbs, st.pts.rbegin()->first);
                }
            }
        }

        const int64_t horizonTick = (int64_t)std::ceil((maxBookedAbs - (double)m_base) / m_ratio)
                                    + (int64_t)maxRefi * 2 + 100000;

        int64_t s = dueTick + route.injToBus0;
        bool firstIter = true;
        for (;;) {
            if (s > horizonTick) return false;
            {
                const BusSpec& b0 = m_buses[(size_t)route.hops[0].busIdx];
                const int l0 = clampLane(b0, laneOverride >= 0 ? laneOverride : route.hops[0].lane);
                if (p.nb[0] > 0) {
                    const int64_t ns = nextFitBus(b0, l0, s, p.nb[0], dir, grp, p.firstBurstFlit[0] == 0);
                    if (ns < 0 || ns > horizonTick) return false;
                    s = ns;
                }
            }
            if (firstIter) {
                p.s0 = s;
                firstIter = false;
            }

            bool ok = true;
            int failBus = -1;
            p.overflows.clear();

            p.x[0] = s;
            p.a[0] = s;
            {
                const BusSpec& b0 = m_buses[(size_t)route.hops[0].busIdx];
                const int l0 = clampLane(b0, laneOverride >= 0 ? laneOverride : route.hops[0].lane);
                for (int f = 1; f < F; ++f) {
                    p.a[(size_t)f] = s + (int64_t)f;
                    int64_t lb = p.x[(size_t)f - 1] + 1;
                    if (p.nb[(size_t)f] > 0) {
                        const int fp = p.prevBurstFlit[(size_t)f];
                        if (fp >= 0) {
                            lb = std::max(lb, p.x[(size_t)fp] + (int64_t)p.nb[(size_t)fp] * p.ownTicks[0]);
                        }
                        const int64_t xf = nextFitBus(b0, l0, lb, p.nb[(size_t)f], dir, grp,
                                                      p.firstBurstFlit[0] == f);
                        if (xf < 0) return false;
                        p.x[(size_t)f] = xf;
                    } else {
                        p.x[(size_t)f] = lb;
                    }
                }
                if (!route.hops[0].stores.empty() &&
                    !checkStores(route.hops[0], F, p.a.data(), p.x.data(), p.overflows)) {
                    ok = false;
                    failBus = 0;
                }
            }

            for (int k = 1; k < K && ok; ++k) {
                const auto& hop = route.hops[(size_t)k];
                const BusSpec& bk = m_buses[(size_t)hop.busIdx];
                const int lk = clampLane(bk, laneOverride >= 0 ? laneOverride : hop.lane);
                const size_t row = (size_t)k * (size_t)F;
                const size_t prevRow = (size_t)(k - 1) * (size_t)F;
                for (int f = 0; f < F; ++f) {
                    const int64_t akf = p.x[prevRow + (size_t)f] + hop.off;
                    p.a[row + (size_t)f] = akf;
                    int64_t lb = (f == 0) ? akf : std::max(akf, p.x[row + (size_t)f - 1] + 1);
                    if (p.nb[row + (size_t)f] > 0) {
                        const int fp = p.prevBurstFlit[row + (size_t)f];
                        if (fp >= 0) {
                            lb = std::max(lb, p.x[row + (size_t)fp] + (int64_t)p.nb[row + (size_t)fp] * p.ownTicks[(size_t)k]);
                        }
                        const int64_t xkf = nextFitBus(bk, lk, lb, p.nb[row + (size_t)f], dir, grp,
                                                       p.firstBurstFlit[(size_t)k] == f);
                        if (xkf < 0) return false;
                        p.x[row + (size_t)f] = xkf;
                    } else {
                        p.x[row + (size_t)f] = lb;
                    }
                }
                if (!hop.stores.empty() && !checkStores(hop, F, p.a.data() + row, p.x.data() + row, p.overflows)) {
                    ok = false;
                    failBus = k;
                    break;
                }
            }

            if (ok) return true;

            int64_t nextS = s + 1;
            for (const auto& ov : p.overflows) {
                const int64_t lbS = (failBus == 0)
                    ? (ov.reqPrevTick - ov.flitStar)
                    : computeShiftLB(route, failBus, F, dir, grp, p, ov, laneOverride);
                if (lbS > nextS) nextS = lbS;
            }
            assert(nextS > s);
            s = nextS;
        }
    }

    void fillTrial(const Route& route, int64_t dueTick, int F, int dir, int grp,
                   int laneOverride, const Plan& p, Trial& out) const {
        const int K = p.K;
        out.enq = p.x[0] - route.injToBus0;
        out.turnWait = 0;
        out.firstTurnHop = -1;

        auto isTurnAt = [&](int k, int64_t arrTick) -> bool {
            const int f0 = p.firstBurstFlit[(size_t)k];
            if (f0 < 0) return false;
            const int64_t tTick = p.x[(size_t)k * (size_t)F + (size_t)f0];
            if (tTick <= arrTick) return false;
            const auto& hop = route.hops[(size_t)k];
            const BusSpec& bk = m_buses[(size_t)hop.busIdx];
            const int lk = clampLane(bk, laneOverride >= 0 ? laneOverride : hop.lane);
            const auto* pred = bk.cal[(size_t)lk].predecessor(absOf(tTick));
            if (!pred || pred->dir == dir) return false;
            const int need = LaneCalendar::spacing(pred->dir, pred->grp, dir, grp, bk.rules);
            const double req = pred->last + (double)need * m_ratio;
            int64_t firstAllow = (int64_t)std::ceil((req - 1e-6 - (double)m_base) / m_ratio);
            while (!(absOf(firstAllow) + 1e-6 >= req)) firstAllow++;
            while (absOf(firstAllow - 1) + 1e-6 >= req) firstAllow--;
            return tTick <= firstAllow + 1;
        };

        int64_t bestWait = INF_TICK;
        for (int k = 0; k < K; ++k) {
            const int f0 = p.firstBurstFlit[(size_t)k];
            if (f0 < 0) continue;
            const size_t idx = (size_t)k * (size_t)F + (size_t)f0;
            const int64_t tTick = p.x[idx];
            const int64_t arrEnq = p.a[idx];
            const int64_t arrDue = (k == 0) ? (dueTick + route.injToBus0 + (int64_t)f0) : arrEnq;
            if (isTurnAt(k, arrEnq)) {
                const int64_t w = tTick - arrEnq;
                if (w < bestWait) {
                    bestWait = w;
                    out.turnWait = w;
                }
            }
            if (out.firstTurnHop < 0 && isTurnAt(k, arrDue)) {
                out.firstTurnHop = k;
            }
        }
        // (1.14.34): if store overflow shifted x[0][0] past s0, detect a later hop's turn wait for the bound
        if (out.firstTurnHop < 0 && p.x[0] > p.s0) {
            int64_t offSum = 0;
            for (int k = 1; k < K; ++k) {
                offSum += route.hops[(size_t)k].off;
                const int f0 = p.firstBurstFlit[(size_t)k];
                if (f0 < 0) continue;
                const int64_t minArr = dueTick + route.injToBus0 + offSum + (int64_t)f0;
                if (isTurnAt(k, minArr)) {
                    out.firstTurnHop = k;
                    break;
                }
            }
        }
    }

    void commit(const Route& route, int F, int dir, int grp, int laneOverride,
                const Plan& p, std::vector<std::vector<uint64_t>>& outTicks) {
        const int K = p.K;
        outTicks.resize((size_t)K);
        uint64_t totalBursts = 0;
        for (int k = 0; k < K; ++k) {
            const auto& hop = route.hops[(size_t)k];
            BusSpec& bk = m_buses[(size_t)hop.busIdx];
            const int lk = clampLane(bk, laneOverride >= 0 ? laneOverride : hop.lane);
            const int d = dir - 1;
            const double own = (double)std::max(bk.rules.gap[d][d], bk.rules.occ) * m_ratio;
            const size_t row = (size_t)k * (size_t)F;
            outTicks[(size_t)k].resize((size_t)F);
            for (int f = 0; f < F; ++f) {
                outTicks[(size_t)k][(size_t)f] = (uint64_t)p.x[row + (size_t)f];
                const int nbf = p.nb[row + (size_t)f];
                if (nbf > 0) {
                    const double absT = absOf(p.x[row + (size_t)f]);
                    bk.cal[(size_t)lk].book(absT, nbf, own, dir, grp);
                    totalBursts += (uint64_t)nbf;
                }
            }
            if (!hop.stores.empty()) {
                commitStores(hop, F, p.a.data() + row, p.x.data() + row);
            }
        }
        const int64_t enqTick = p.x[0] - route.injToBus0;
        for (const auto& ps : route.ports) {
            if (ps.portIdx < 0 || (size_t)ps.portIdx >= m_ports.size()) continue;
            const int64_t tStart = (ps.startBus < 0)
                ? (enqTick + ps.startOff)
                : (p.x[(size_t)ps.startBus * (size_t)F] + ps.startOff);
            const int64_t tEnd = (ps.endBus < 0)
                ? (enqTick + (int64_t)F + ps.endOff)
                : (p.x[(size_t)ps.endBus * (size_t)F + (size_t)F - 1] + ps.endOff);
            if (tEnd > tStart) {
                Store& pt = m_ports[(size_t)ps.portIdx];
                pt.addInterval(absOf(tStart), absOf(tEnd), 1, m_eps);
                if (pt.capacity > 0 && pt.peak > pt.capacity) {
                    m_stats.portVcWarnings++;
                    if (!m_warnedVc) {
                        m_warnedVc = true;
                        std::fprintf(stderr, "[noc] WARNING: bus path reservation: %d lines open at a port with %d virtual channels\n",
                                     pt.peak, pt.capacity);
                    }
                }
            }
        }
        m_stats.lines++;
        m_stats.bursts += totalBursts;
    }

    int64_t ceilTickAbs(double targetAbs, int64_t minTk) const {
        const double dBase = (double)m_base;
        int64_t tk = (int64_t)std::ceil((targetAbs - dBase) / m_ratio);
        if (tk < minTk) tk = minTk;
        while (absOf(tk) < targetAbs) tk++;
        while (tk > minTk && absOf(tk - 1) >= targetAbs) tk--;
        return tk;
    }

    int64_t floorTickLtAbs(double targetAbs, int64_t maxTk, int64_t minTk) const {
        const double dBase = (double)m_base;
        int64_t tk = (int64_t)std::ceil((targetAbs - dBase) / m_ratio) - 1;
        if (tk > maxTk) tk = maxTk;
        while (tk >= minTk && absOf(tk) >= targetAbs) tk--;
        while (tk < maxTk && absOf(tk + 1) < targetAbs) tk++;
        return tk;
    }

    static int clampLane(const BusSpec& b, int lane) {
        if (lane < 0) return 0;
        if (lane >= (int)b.cal.size()) return (int)b.cal.size() - 1;
        return lane;
    }

    /* what must end before a refresh: the whole line from its first burst on; for a later flit, all the bursts it starts (own: the
     * distance between bursts of one line). (1.14.34: before, only the first burst of a later flit) */
    static double refreshSpan(const BusSpec& b, double ratio, double own, int nb, bool isFirstBurst) {
        return isFirstBurst ? (double)b.bursts * own : (double)(std::max(nb, 1) - 1) * own + (double)b.rules.occ * ratio;
    }

    static bool refreshOk(double nowAbs, double ratio, const BusSpec& b, int nb,
                          int dir, bool isFirstBurst) {
        if (b.rfc <= 0 || b.refi <= b.rfc) return true;
        const double R = (double)b.refi * ratio;
        const double C = (double)b.rfc * ratio;
        const double k = std::floor((nowAbs + 1e-6) / R);
        const double w = k * R;
        if (k >= 1.0 && nowAbs + 1e-6 < w + C) return false;
        const int d = dir - 1;
        const double span = refreshSpan(b, ratio, (double)std::max(b.rules.gap[d][d], b.rules.occ) * ratio, nb, isFirstBurst);
        return nowAbs + span <= w + R + 1e-6;
    }

    int64_t nextFitBus(const BusSpec& b, int lane, int64_t startTick, int nb,
                       int dir, int grp, bool isFirstBurst) const {
        const int d = dir - 1;
        const double own = (double)std::max(b.rules.gap[d][d], b.rules.occ) * m_ratio;
        const bool hasRef = (b.rfc > 0 && b.refi > b.rfc);
        const double R = (double)b.refi * m_ratio;
        const double C = (double)b.rfc * m_ratio;
        const double line = (double)b.bursts * own;
        const double span = refreshSpan(b, m_ratio, own, nb, isFirstBurst);
        const double dBase = (double)m_base;

        int64_t tk = startTick;
        for (;;) {
            if (hasRef) {
                const double nowAbs = absOf(tk);
                const double k = std::floor((nowAbs + 1e-6) / R);
                const double w = k * R;
                if (k >= 1.0 && nowAbs + 1e-6 < w + C) {
                    const double req = w + C;
                    int64_t nxt = (int64_t)std::ceil((req - 1e-6 - dBase) / m_ratio);
                    if (nxt <= tk) nxt = tk + 1;
                    while (!(absOf(nxt) + 1e-6 >= req)) nxt++;
                    while (nxt - 1 > tk && (absOf(nxt - 1) + 1e-6 >= req)) nxt--;
                    tk = nxt;
                    continue;
                }
                if (nowAbs + span > w + R + 1e-6) {
                    if (span > (R - C) + 1e-6) return -1;
                    const double req = w + R + C;
                    int64_t nxt = (int64_t)std::ceil((req - 1e-6 - dBase) / m_ratio);
                    if (nxt <= tk) nxt = tk + 1;
                    while (!(absOf(nxt) + 1e-6 >= req)) nxt++;
                    while (nxt - 1 > tk && (absOf(nxt - 1) + 1e-6 >= req)) nxt--;
                    tk = nxt;
                    continue;
                }
            }
            const int64_t calTk = b.cal[(size_t)lane].nextFit(
                tk, m_base, m_ratio, nb, own, dir, grp, b.rules, isFirstBurst ? line : 0.0);
            if (calTk == tk) return tk;
            tk = calTk;
        }
    }

    int64_t prevFitBus(const BusSpec& b, int lane, int64_t hiTick, int64_t loTick, int nb,
                       int dir, int grp, bool isFirstBurst) const {
        if (hiTick < loTick) return loTick - 1;
        const int d = dir - 1;
        const double own = (double)std::max(b.rules.gap[d][d], b.rules.occ) * m_ratio;
        const bool hasRef = (b.rfc > 0 && b.refi > b.rfc);
        const double R = (double)b.refi * m_ratio;
        const double C = (double)b.rfc * m_ratio;
        const double span = refreshSpan(b, m_ratio, own, nb, isFirstBurst);
        const double dBase = (double)m_base;

        int64_t tk = hiTick;
        while (tk >= loTick) {
            const int64_t cTk = b.cal[(size_t)lane].prevFit(tk, loTick, m_base, m_ratio, nb, own, dir, grp, b.rules);
            if (cTk < loTick) return loTick - 1;
            if (!hasRef) return cTk;

            const double nowAbs = absOf(cTk);
            const double k = std::floor((nowAbs + 1e-6) / R);
            const double w = k * R;
            if (k >= 1.0 && nowAbs + 1e-6 < w + C) {
                // Jump below k*R: the burst, or the first burst's line, ends by w
                const double target = w - span + 1e-6;
                int64_t nxt = (int64_t)std::floor((target - dBase) / m_ratio);
                if (nxt >= cTk) nxt = cTk - 1;
                while (nxt >= loTick && !refreshOk(absOf(nxt), m_ratio, b, nb, dir, isFirstBurst) &&
                       absOf(nxt) + 1e-6 >= w) {
                    nxt--;
                }
                tk = nxt;
                continue;
            }
            if (nowAbs + span > w + R + 1e-6) {
                const double maxAbs = w + R + 1e-6 - span;
                int64_t nxt = (int64_t)std::floor((maxAbs - dBase) / m_ratio);
                if (nxt >= cTk) nxt = cTk - 1;
                while (nxt >= loTick && absOf(nxt) + span > w + R + 1e-6) nxt--;
                while (nxt + 1 < cTk && absOf(nxt + 1) + span <= w + R + 1e-6) nxt++;
                tk = nxt;
                continue;
            }
            return cTk;
        }
        return loTick - 1;
    }

    struct WaitSeg {
        int64_t tLo = 0;
        int64_t tHi = 0;
        uint32_t flitOff = 0;
        uint32_t flitCnt = 0;
    };

    static void buildWaitSegments(int F, const int64_t* a, const int64_t* x,
                                  std::vector<WaitSeg>& segs, std::vector<int>& flitBuf) {
        segs.clear();
        flitBuf.clear();
        bool any = false;
        for (int f = 0; f < F; ++f) {
            if (x[f] > a[f]) { any = true; break; }
        }
        if (!any) return;

        thread_local std::vector<int64_t> pts;
        pts.clear();
        pts.reserve((size_t)F * 2);
        for (int f = 0; f < F; ++f) {
            if (x[f] > a[f]) {
                pts.push_back(a[f]);
                pts.push_back(x[f]);
            }
        }
        std::sort(pts.begin(), pts.end());
        pts.erase(std::unique(pts.begin(), pts.end()), pts.end());

        for (size_t i = 0; i + 1 < pts.size(); ++i) {
            const int64_t t0 = pts[i], t1 = pts[i + 1];
            const uint32_t off = (uint32_t)flitBuf.size();
            for (int f = 0; f < F; ++f) {
                if (a[f] <= t0 && t1 <= x[f]) {
                    flitBuf.push_back(f);
                }
            }
            const uint32_t cnt = (uint32_t)flitBuf.size() - off;
            if (cnt > 0) segs.push_back(WaitSeg{t0, t1, off, cnt});
        }
    }

    bool checkStores(const RouteHop& hop, int F, const int64_t* a,
                     const int64_t* x, std::vector<Overflow>& overflows) const {
        thread_local std::vector<WaitSeg> segs;
        thread_local std::vector<int> flitBuf;
        buildWaitSegments(F, a, x, segs, flitBuf);
        if (segs.empty()) return true;

        const int C = (int)hop.stores.size();
        int sumCap = 0;
        for (int sidx : hop.stores) sumCap += m_stores[(size_t)sidx].capacity;

        bool ok = true;
        thread_local std::vector<int> occ;
        thread_local std::vector<double> prevPt;
        thread_local std::vector<std::map<double, int>::const_iterator> curIt;
        thread_local std::vector<uint8_t> atBegin;
        occ.assign((size_t)C, 0);
        prevPt.assign((size_t)C, 0.0);
        curIt.resize((size_t)C);
        atBegin.assign((size_t)C, 0);

        thread_local std::vector<int64_t> bestReq;
        bestReq.assign((size_t)F, std::numeric_limits<int64_t>::min());

        for (int si = (int)segs.size() - 1; si >= 0; --si) {
            const auto& ws = segs[(size_t)si];
            const int need = (int)ws.flitCnt;
            if (sumCap < need) {
                ok = false;
                const int fs = flitBuf[ws.flitOff + (size_t)sumCap];
                const int64_t rp = (ws.tHi - 1) + 1 - hop.off;
                if (rp > bestReq[(size_t)fs]) bestReq[(size_t)fs] = rp;
            }
        }
        if (!ok) {
            for (int f = 0; f < F; ++f) {
                if (bestReq[(size_t)f] != std::numeric_limits<int64_t>::min()) {
                    overflows.push_back(Overflow{f, bestReq[(size_t)f]});
                }
            }
            return false;
        }

        // Order segments by largest `need` first (tie-broken by latest tHi) so
        // bottlenecks are hit on the very first interval without scanning wide low-need segs.
        thread_local std::vector<int> segOrder;
        segOrder.resize(segs.size());
        for (size_t i = 0; i < segs.size(); ++i) segOrder[i] = (int)i;
        std::sort(segOrder.begin(), segOrder.end(), [&](int aIdx, int bIdx) {
            const auto& sa = segs[(size_t)aIdx];
            const auto& sb = segs[(size_t)bIdx];
            if (sa.flitCnt != sb.flitCnt) return sa.flitCnt > sb.flitCnt;
            return sa.tHi > sb.tHi;
        });

        for (int si : segOrder) {
            const auto& ws = segs[(size_t)si];
            const int need = (int)ws.flitCnt;
            const double startX = absOf(ws.tLo);
            const double endX = absOf(ws.tHi);
            double hiX = endX;

            for (int c = 0; c < C; ++c) {
                const auto& st = m_stores[(size_t)hop.stores[(size_t)c]];
                auto it = st.pts.upper_bound(hiX - m_eps);
                if (it == st.pts.begin()) {
                    atBegin[(size_t)c] = 1;
                    occ[(size_t)c] = 0;
                    curIt[(size_t)c] = st.pts.begin();
                    prevPt[(size_t)c] = startX;
                } else {
                    auto pit = std::prev(it);
                    atBegin[(size_t)c] = 0;
                    occ[(size_t)c] = pit->second;
                    curIt[(size_t)c] = pit;
                    prevPt[(size_t)c] = std::max(startX, pit->first);
                }
            }

            while (hiX - m_eps > startX) {
                double loX = startX;
                for (int c = 0; c < C; ++c) {
                    if (prevPt[(size_t)c] > loX) loX = prevPt[(size_t)c];
                }
                if (hiX - loX > m_eps) {
                    int avail = 0;
                    for (int c = 0; c < C; ++c) {
                        const int cap = m_stores[(size_t)hop.stores[(size_t)c]].capacity;
                        if (cap > occ[(size_t)c]) avail += (cap - occ[(size_t)c]);
                    }
                    if (avail < need) {
                        int64_t tLast = (hiX >= endX - m_eps)
                                            ? (ws.tHi - 1)
                                            : floorTickLtAbs(hiX - m_eps, ws.tHi - 1, ws.tLo);
                        if (tLast >= ws.tLo && absOf(tLast) + m_eps >= loX && absOf(tLast) + m_eps < hiX) {
                            overflows.push_back(Overflow{flitBuf[ws.flitOff + (size_t)avail], tLast + 1 - hop.off});
                            return false;
                        }
                    }
                }
                hiX = loX;
                if (hiX - m_eps <= startX) break;
                for (int c = 0; c < C; ++c) {
                    const auto& st = m_stores[(size_t)hop.stores[(size_t)c]];
                    if (!atBegin[(size_t)c] && prevPt[(size_t)c] >= hiX - m_eps) {
                        if (curIt[(size_t)c] == st.pts.begin()) {
                            atBegin[(size_t)c] = 1;
                            occ[(size_t)c] = 0;
                            prevPt[(size_t)c] = startX;
                        } else {
                            --curIt[(size_t)c];
                            occ[(size_t)c] = curIt[(size_t)c]->second;
                            prevPt[(size_t)c] = std::max(startX, curIt[(size_t)c]->first);
                        }
                    }
                }
            }
        }
        return true;
    }

    void commitStores(const RouteHop& hop, int F, const int64_t* a,
                      const int64_t* x) {
        thread_local std::vector<WaitSeg> segs;
        thread_local std::vector<int> flitBuf;
        buildWaitSegments(F, a, x, segs, flitBuf);
        if (segs.empty()) return;

        const int C = (int)hop.stores.size();
        struct AddOp { int sidx; double a, b; int take; };
        thread_local std::vector<AddOp> ops;
        thread_local std::vector<int> occ;
        thread_local std::vector<double> nxt;
        thread_local std::vector<std::map<double, int>::const_iterator> itNext;
        occ.assign((size_t)C, 0);
        nxt.assign((size_t)C, 0.0);
        itNext.resize((size_t)C);

        for (const auto& ws : segs) {
            const int need = (int)ws.flitCnt;
            const double startX = absOf(ws.tLo);
            const double endX = absOf(ws.tHi);
            double curX = startX;
            ops.clear();

            for (int c = 0; c < C; ++c) {
                const auto& st = m_stores[(size_t)hop.stores[(size_t)c]];
                auto it = st.pts.upper_bound(curX + m_eps);
                occ[(size_t)c] = (it == st.pts.begin()) ? 0 : std::prev(it)->second;
                itNext[(size_t)c] = it;
                nxt[(size_t)c] = (it == st.pts.end()) ? endX : std::min(endX, it->first);
            }

            while (curX + m_eps < endX) {
                double nextX = endX;
                for (int c = 0; c < C; ++c) {
                    if (nxt[(size_t)c] < nextX) nextX = nxt[(size_t)c];
                }
                if (nextX - curX > m_eps) {
                    int rem = need;
                    for (int c = 0; c < C && rem > 0; ++c) {
                        const int sidx = hop.stores[(size_t)c];
                        const int cap = m_stores[(size_t)sidx].capacity;
                        const int avail = std::max(0, cap - occ[(size_t)c]);
                        const int take = std::min(rem, avail);
                        if (take > 0) {
                            ops.push_back(AddOp{sidx, curX, nextX, take});
                            rem -= take;
                        }
                    }
                }
                curX = nextX;
                for (int c = 0; c < C; ++c) {
                    const auto& st = m_stores[(size_t)hop.stores[(size_t)c]];
                    if (itNext[(size_t)c] != st.pts.end() && std::abs(itNext[(size_t)c]->first - curX) <= m_eps) {
                        occ[(size_t)c] = itNext[(size_t)c]->second;
                        ++itNext[(size_t)c];
                    }
                    nxt[(size_t)c] = (itNext[(size_t)c] == st.pts.end()) ? endX : std::min(endX, itNext[(size_t)c]->first);
                }
            }

            for (const auto& op : ops) {
                m_stores[(size_t)op.sidx].addInterval(op.a, op.b, op.take, m_eps);
            }
        }
    }

    int64_t computeShiftLB(const Route& route, int failBus, int F, int dir, int grp,
                           Plan& p, const Overflow& ov, int laneOverride = -1) const {
        p.req.assign((size_t)failBus * (size_t)F, INF_TICK);
        p.req[(size_t)(failBus - 1) * (size_t)F + (size_t)ov.flitStar] = ov.reqPrevTick;

        for (int m = failBus - 1; m >= 0; --m) {
            const auto& hop = route.hops[(size_t)m];
            const BusSpec& bm = m_buses[(size_t)hop.busIdx];
            const int lm = clampLane(bm, laneOverride >= 0 ? laneOverride : hop.lane);
            const size_t row = (size_t)m * (size_t)F;
            const size_t prevRow = (m > 0) ? (size_t)(m - 1) * (size_t)F : 0;
            for (int f = F - 1; f >= 0; --f) {
                const int64_t T = p.req[row + (size_t)f];
                if (T >= INF_TICK) continue;
                int64_t u = T;
                const int nbf = p.nb[row + (size_t)f];
                if (nbf > 0) {
                    const int64_t v = prevFitBus(bm, lm, T - 1, p.x[row + (size_t)f],
                                                 nbf, dir, grp,
                                                 p.firstBurstFlit[(size_t)m] == f);
                    u = v + 1;
                }
                if (m == 0 && f == 0) {
                    p.req[0] = u;
                    continue;
                }
                if (m > 0) {
                    const int64_t pr = u - hop.off;
                    if (pr < p.req[prevRow + (size_t)f]) p.req[prevRow + (size_t)f] = pr;
                }
                if (f > 0) {
                    const int64_t pr = u - 1;
                    if (pr < p.req[row + (size_t)f - 1]) p.req[row + (size_t)f - 1] = pr;
                }
                const int fp = p.prevBurstFlit[row + (size_t)f];
                if (fp >= 0) {
                    const int64_t pr = u - (int64_t)p.nb[row + (size_t)fp] * p.ownTicks[(size_t)m];
                    if (pr < p.req[row + (size_t)fp]) p.req[row + (size_t)fp] = pr;
                }
            }
        }
        return p.req[0];
    }

    std::vector<BusSpec> m_buses;
    std::vector<int> m_routerToBus;
    std::vector<Store> m_stores;
    std::vector<Store> m_ports;
    bool m_warnedVc = false;
    uint64_t m_base = 0;
    double m_ratio = 1.0;
    double m_eps = 1e-6;
    Stats m_stats;
    uint64_t m_baseLines = 0;
    uint64_t m_baseBursts = 0;
    uint64_t m_baseRefused = 0;
    mutable Plan m_plan;       // (1.14.34)
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_BUSPATH_HH__

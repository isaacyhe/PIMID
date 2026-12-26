/*
 * BusPathQueue -- entry-time reservation queue for BusPath (1.14.34).
 *
 * Lines wait unbooked at their source, grouped FIFO by (routeKey, dir, grp,
 * lane, flits). A group's head is tried only when its trial tick arrives;
 * lines that would stand for a bus turn are deferred rather than booked, so
 * lines of the same direction can run together. An optional per-lane turn
 * starvation bound books up to runLines waiting lines ahead once a direction
 * has waited starve ticks for a turn.
 *
 * No gem5 includes; unit-testable with BusPath.hh and LaneCalendar.hh only.
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_0_BUSPATHQUEUE_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_BUSPATHQUEUE_HH__

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <utility>
#include <vector>

#include "BusPath.hh"

namespace gem5 {
namespace ruby {
namespace garnet {

class BusPathQueue {
  public:
    static constexpr int64_t INF_TICK = std::numeric_limits<int64_t>::max();

    struct Out {
        uint64_t cookie = 0;
        bool booked = false;
        int64_t enq = 0;
        std::vector<std::vector<uint64_t>> ticks;
    };

    struct Stats {
        size_t peakWaiting = 0;
        uint64_t trials = 0;
        uint64_t turnHolds = 0;
        uint64_t boundRuns = 0;
        uint64_t aged = 0;      // lines booked because they had waited for all the work they found in front of them
        uint64_t waitSum = 0;   // ticks between a line's arrival and its entry
        uint64_t waitMax = 0;
    };

    BusPathQueue() = default;
    explicit BusPathQueue(BusPath* bp) { attach(bp); }

    void attach(BusPath* bp) {
        m_bp = bp;
        clear();
        m_groups.clear();
        m_groupByKey.clear();
        rebuildLaneIndex();
    }

    size_t size() const { return m_size; }

    void clear() {
        for (auto& g : m_groups) {
            g.q.clear();
            g.trialTick = INF_TICK;
            g.heapPos = -1;
            g.active = false;
        }
        m_trialHeap.clear();
        for (auto& perDir : m_activeOnLane) {
            perDir[0].clear();
            perDir[1].clear();
        }
        for (auto& g : m_groups) {
            std::fill(g.laneSlotPos.begin(), g.laneSlotPos.end(), -1);
        }
        for (auto& cpair : m_claims) {
            cpair[0].active = false;
            cpair[1].active = false;
        }
        m_activeClaims.clear();
        std::fill(m_claimPos.begin(), m_claimPos.end(), -1);
        m_size = 0;
        m_seq = 0;
    }

    void resetStats() {
        m_peakWaiting = m_size;
        m_trials = 0;
        m_turnHolds = 0;
        m_boundRuns = 0;
        m_aged = 0;
        m_waitSum = 0;
        m_waitMax = 0;
        m_baseTrials = 0;
        m_baseTurnHolds = 0;
        m_baseBoundRuns = 0;
    }

    void rebaseStats() {
        m_peakWaiting = m_size;
        m_baseTrials = m_trials;
        m_baseTurnHolds = m_turnHolds;
        m_baseBoundRuns = m_boundRuns;
        m_aged = 0;
        m_waitSum = 0;
        m_waitMax = 0;
    }

    Stats stats() const {
        Stats s;
        s.peakWaiting = m_peakWaiting;
        s.trials = m_trials - m_baseTrials;
        s.turnHolds = m_turnHolds - m_baseTurnHolds;
        s.boundRuns = m_boundRuns - m_baseBoundRuns;
        s.aged = m_aged;
        s.waitSum = m_waitSum;
        s.waitMax = m_waitMax;
        return s;
    }

    void offer(uint64_t cookie, const BusPath::Route* route, uint64_t routeKey,
               int64_t due, int flits, int dir, int grp, int lane) {
        assert(m_bp != nullptr);
        syncBuses();
        const int gid = getOrCreateGroup(route, routeKey, dir, grp, lane, flits);
        Group& g = m_groups[(size_t)gid];
        const bool wasEmpty = g.q.empty();
        const int64_t deadline = deadlineOf(g, due);
        g.q.push_back(Item{cookie, due, ++m_seq, deadline});
        m_size++;
        if (m_size > m_peakWaiting) m_peakWaiting = m_size;
        if (wasEmpty) {
            g.trialTick = due;
            activateGroup(gid);
            heapPush(gid);
        }
    }

    int64_t nextTick() const {
        if (m_size == 0) return INF_TICK;
        int64_t ans = m_trialHeap.empty() ? INF_TICK : m_groups[(size_t)m_trialHeap[0]].trialTick;
        if (!m_activeClaims.empty() && m_bp) {
            for (int cid : m_activeClaims) {
                const int bl = cid >> 1;
                const int d = cid & 1;
                if (m_activeOnLane[(size_t)bl][(size_t)d].empty()) continue;
                const Claim& c = m_claims[(size_t)bl][(size_t)d];
                const int64_t ct = claimDueTick(c.busIdx, c);
                if (ct < ans) ans = ct;
            }
        }
        return ans;
    }

    /* (1.14.34): dispatch all lines ready to enter (or forced by a mature turn-starvation claim) at `now`.
     * Termination:
     * 1. Bound phase: each mature claim fires at most once (firing clears it; any new claim matures at
     *    now + starve > now since starve > 0), and books at most runLines items.
     * 2. Candidate loop: each iteration pops one group from `cand` and either removes a line permanently
     *    (booked or refused, strictly decreasing finite m_size) or defers the group to a trialTick > now
     *    (enq > now, or now + turnWait > now since turnWait > 0), moving it out of `cand` without
     *    changing m_size. Hence (m_size, |cand|) strictly decreases lexicographically on every step. */
    void dispatch(int64_t now, std::vector<Out>& out) {
        out.clear();
        if (!m_bp || m_size == 0) return;
        syncBuses();

        // 1. Fire any mature turn-starvation claims in deterministic order (sinceAbs, bl, dir).
        if (!m_activeClaims.empty()) {
            m_matureClaims.clear();
            for (int cid : m_activeClaims) {
                const int bl = cid >> 1;
                const int d = cid & 1;
                const Claim& c = m_claims[(size_t)bl][(size_t)d];
                if (claimDueTick(c.busIdx, c) <= now) {
                    m_matureClaims.push_back(MatureClaim{c.sinceAbs, bl, d});
                }
            }
            if (!m_matureClaims.empty()) {
                std::sort(m_matureClaims.begin(), m_matureClaims.end(),
                          [](const MatureClaim& a, const MatureClaim& b) {
                              if (a.sinceAbs != b.sinceAbs) return a.sinceAbs < b.sinceAbs;
                              if (a.bl != b.bl) return a.bl < b.bl;
                              return a.d < b.d;
                          });
                for (const auto& mc : m_matureClaims) {
                    if (!m_claims[(size_t)mc.bl][(size_t)mc.d].active) continue;
                    runBound(now, mc.bl, mc.d, out);
                }
            }
        }

        // 2. Collect all groups with trialTick <= now into candidate min-heap (oldest head first).
        m_candHeap.clear();
        while (!m_trialHeap.empty() && m_groups[(size_t)m_trialHeap[0]].trialTick <= now) {
            const int gid = heapPop();
            candPush(gid);
        }

        while (!m_candHeap.empty()) {
            const int gid = candPop();
            Group& g = m_groups[(size_t)gid];
            assert(!g.q.empty());
            const Item head = g.q.front();
            const int64_t due = std::max(now, head.due);

            /* (1.14.34): a bus slot goes to the line that can book it earliest, and a line whose way there is short or whose buffer
             * is full can lose it to later lines again and again. Once a line has waited for all the work it found in front of it
             * plus the bound, it books the next plan it can have, now. */
            if (now >= head.deadline && g.route != nullptr) {
                std::vector<std::vector<uint64_t>> at;
                if (m_bp->reserve(*g.route, due, g.key.flits, g.key.dir, g.key.grp, at, g.key.lane)) {
                    const int64_t enq = (int64_t)at[0][0] - g.route->injToBus0;
                    clearClaimsForGroup(g);
                    noteWait(enq - head.due);
                    m_aged++;
                    out.push_back(Out{head.cookie, true, enq, std::move(at)});
                    popHeadAfterRemove(gid, now, /*fromCand=*/true, /*wasBooked=*/true);
                    continue;
                }
                out.push_back(Out{head.cookie, false, due, {}});   // reserve() has counted it as refused
                popHeadAfterRemove(gid, now, /*fromCand=*/true, /*wasBooked=*/false);
                continue;
            }

            BusPath::Trial tr;
            m_trials++;
            const bool ok = g.route != nullptr &&
                            m_bp->trial(*g.route, due, g.key.flits, g.key.dir, g.key.grp, g.key.lane, tr);

            if (!ok) {
                m_bp->recordRefused();
                out.push_back(Out{head.cookie, false, due, {}});
                popHeadAfterRemove(gid, now, /*fromCand=*/true, /*wasBooked=*/false);
                continue;
            }

            if (tr.enq > now) {
                noteTurnClaim(g, tr.firstTurnHop, now);
                g.trialTick = std::min(tr.enq, std::max(now + 1, head.deadline));
                heapPush(gid);
                continue;
            }

            if (tr.turnWait > 0) {
                noteTurnClaim(g, tr.firstTurnHop, now);
                m_turnHolds++;
                g.trialTick = std::min(now + tr.turnWait, std::max(now + 1, head.deadline));
                heapPush(gid);
                continue;
            }

            // Ready to enter now without waiting for a turn: book and hand out.
            std::vector<std::vector<uint64_t>> ticks;
            m_bp->commitLastPlan(*g.route, g.key.flits, g.key.dir, g.key.grp, g.key.lane, ticks);
            const int64_t enq = (int64_t)ticks[0][0] - g.route->injToBus0;
            clearClaimsForGroup(g);
            noteWait(enq - head.due);
            out.push_back(Out{head.cookie, true, enq, std::move(ticks)});
            popHeadAfterRemove(gid, now, /*fromCand=*/true, /*wasBooked=*/true);
        }
    }

    /* (1.14.34): bus time on (busIdx, lane) that is still to come at `at`: the booked bursts, and all bursts of the waiting lines that
     * cross it. Turns, rank switches and refreshes are not counted */
    double laneWork(int busIdx, int lane, double at) const {
        if (!m_bp) return 0.0;
        const auto& buses = m_bp->buses();
        if (busIdx < 0 || (size_t)busIdx >= buses.size()) return 0.0;
        const auto& b = buses[(size_t)busIdx];
        if (lane < 0 || (size_t)lane >= b.cal.size()) return 0.0;
        const double calWork = b.cal[(size_t)lane].work(at);
        if (m_size == 0 || (size_t)busIdx >= m_busLaneOffset.size()) return calWork;

        const int bl = m_busLaneOffset[(size_t)busIdx] + lane;
        if (bl < 0 || (size_t)bl >= m_activeOnLane.size()) return calWork;

        const double ratio = m_bp->ratio();
        double waitWork = 0.0;
        for (int d = 0; d < 2; ++d) {
            const auto& gids = m_activeOnLane[(size_t)bl][(size_t)d];
            if (gids.empty()) continue;
            const double lineWork = (double)b.bursts * (double)std::max(b.rules.gap[d][d], b.rules.occ) * ratio;
            for (int gid : gids) {
                const Group& g = m_groups[(size_t)gid];
                if (g.q.empty()) continue;
                int mult = 0;
                for (int hbl : g.hopFlatLanes) {
                    if (hbl == bl) mult++;
                }
                if (mult > 0) {
                    waitWork += (double)g.q.size() * (double)mult * lineWork;
                }
            }
        }
        return calWork + waitWork;
    }

  private:
    void noteWait(int64_t w) {
        if (w <= 0) return;
        m_waitSum += (uint64_t)w;
        if ((uint64_t)w > m_waitMax) m_waitMax = (uint64_t)w;
    }

    struct GroupKey {
        uint64_t routeKey = 0;
        int dir = 0;
        int grp = 0;
        int lane = -1;
        int flits = 0;

        bool operator<(const GroupKey& o) const {
            if (routeKey != o.routeKey) return routeKey < o.routeKey;
            if (dir != o.dir) return dir < o.dir;
            if (grp != o.grp) return grp < o.grp;
            if (lane != o.lane) return lane < o.lane;
            return flits < o.flits;
        }
    };

    struct Item {
        uint64_t cookie = 0;
        int64_t due = 0;
        uint64_t seq = 0;
        int64_t deadline = INF_TICK;   // (1.14.34)
    };

    struct Group {
        GroupKey key;
        const BusPath::Route* route = nullptr;
        std::deque<Item> q;
        int64_t trialTick = INF_TICK;
        int heapPos = -1;
        bool active = false;

        // Precomputed route topology indices
        std::vector<std::pair<int, int>> hopLanes; // (busIdx, effLane) per hop
        std::vector<int> hopFlatLanes;             // flat lane id per hop
        std::vector<int> uniqueFlatLanes;          // distinct flat lane ids
        std::vector<int> laneSlotPos;              // position in m_activeOnLane[uniqueFlatLanes[i]][dir-1]
    };

    struct Claim {
        bool active = false;
        double sinceAbs = 0.0;
        int busIdx = -1;
        int lane = 0;
    };

    struct MatureClaim {
        double sinceAbs = 0.0;
        int bl = 0;
        int d = 0;
    };

    void rebuildLaneIndex() {
        m_busLaneOffset.clear();
        m_claims.clear();
        m_activeOnLane.clear();
        m_activeClaims.clear();
        m_claimPos.clear();
        m_numBuses = 0;
        m_totalLanes = 0;
        if (!m_bp) return;
        const auto& buses = m_bp->buses();
        m_numBuses = buses.size();
        m_busLaneOffset.resize(m_numBuses, 0);
        for (size_t i = 0; i < m_numBuses; ++i) {
            m_busLaneOffset[i] = m_totalLanes;
            const int nl = (int)buses[i].cal.size();
            for (int l = 0; l < nl; ++l) {
                Claim c0, c1;
                c0.busIdx = (int)i; c0.lane = l;
                c1.busIdx = (int)i; c1.lane = l;
                m_claims.push_back(std::array<Claim, 2>{{c0, c1}});
                m_activeOnLane.emplace_back();
            }
            m_totalLanes += nl;
        }
        m_claimPos.assign((size_t)m_totalLanes * 2, -1);
    }

    void syncBuses() {
        if (!m_bp) return;
        const auto& buses = m_bp->buses();
        if (buses.size() == m_numBuses) return;
        const size_t oldN = m_numBuses;
        m_numBuses = buses.size();
        m_busLaneOffset.resize(m_numBuses, 0);
        for (size_t i = oldN; i < m_numBuses; ++i) {
            m_busLaneOffset[i] = m_totalLanes;
            const int nl = (int)buses[i].cal.size();
            for (int l = 0; l < nl; ++l) {
                Claim c0, c1;
                c0.busIdx = (int)i; c0.lane = l;
                c1.busIdx = (int)i; c1.lane = l;
                m_claims.push_back(std::array<Claim, 2>{{c0, c1}});
                m_activeOnLane.emplace_back();
            }
            m_totalLanes += nl;
        }
        m_claimPos.resize((size_t)m_totalLanes * 2, -1);
    }

    int getOrCreateGroup(const BusPath::Route* route, uint64_t routeKey,
                         int dir, int grp, int lane, int flits) {
        GroupKey k{routeKey, dir, grp, lane, flits};
        auto it = m_groupByKey.find(k);
        if (it != m_groupByKey.end()) {
            m_groups[(size_t)it->second].route = route;
            return it->second;
        }
        const int gid = (int)m_groups.size();
        Group g;
        g.key = k;
        g.route = route;
        if (route && m_bp) {
            const size_t K = route->hops.size();
            g.hopLanes.reserve(K);
            g.hopFlatLanes.reserve(K);
            for (size_t h = 0; h < K; ++h) {
                const auto& hop = route->hops[h];
                const int el = m_bp->effLane(hop.busIdx, hop.lane, lane);
                g.hopLanes.emplace_back(hop.busIdx, el);
                const int bl = m_busLaneOffset[(size_t)hop.busIdx] + el;
                g.hopFlatLanes.push_back(bl);
                g.uniqueFlatLanes.push_back(bl);
            }
            std::sort(g.uniqueFlatLanes.begin(), g.uniqueFlatLanes.end());
            g.uniqueFlatLanes.erase(std::unique(g.uniqueFlatLanes.begin(), g.uniqueFlatLanes.end()),
                                    g.uniqueFlatLanes.end());
            g.laneSlotPos.assign(g.uniqueFlatLanes.size(), -1);
        }
        m_groups.push_back(std::move(g));
        m_groupByKey.emplace(k, gid);
        return gid;
    }

    void activateGroup(int gid) {
        Group& g = m_groups[(size_t)gid];
        if (g.active) return;
        g.active = true;
        if (g.key.dir != 1 && g.key.dir != 2) return;
        const size_t d = (size_t)(g.key.dir - 1);
        for (size_t i = 0; i < g.uniqueFlatLanes.size(); ++i) {
            auto& vec = m_activeOnLane[(size_t)g.uniqueFlatLanes[i]][d];
            g.laneSlotPos[i] = (int)vec.size();
            vec.push_back(gid);
        }
    }

    void deactivateGroup(int gid, bool clearEmptyClaims) {
        Group& g = m_groups[(size_t)gid];
        if (!g.active) return;
        g.active = false;
        if (g.key.dir != 1 && g.key.dir != 2) return;
        const size_t d = (size_t)(g.key.dir - 1);
        for (size_t i = 0; i < g.uniqueFlatLanes.size(); ++i) {
            const int bl = g.uniqueFlatLanes[i];
            const int pos = g.laneSlotPos[i];
            if (pos < 0) continue;
            auto& vec = m_activeOnLane[(size_t)bl][d];
            const int lastGid = vec.back();
            vec[(size_t)pos] = lastGid;
            vec.pop_back();
            g.laneSlotPos[i] = -1;
            if (lastGid != gid) {
                Group& lg = m_groups[(size_t)lastGid];
                for (size_t j = 0; j < lg.uniqueFlatLanes.size(); ++j) {
                    if (lg.uniqueFlatLanes[j] == bl) {
                        lg.laneSlotPos[j] = pos;
                        break;
                    }
                }
            }
            if (clearEmptyClaims && vec.empty()) {
                clearClaim(bl, (int)d);
            }
        }
    }

    int64_t claimDueTick(int busIdx, const Claim& c) const {
        const double ratio = m_bp->ratio();
        const double req = c.sinceAbs + (double)m_bp->buses()[(size_t)busIdx].starve * ratio;
        const double dBase = (double)m_bp->base();
        int64_t tk = (int64_t)std::ceil((req - 1e-6 - dBase) / ratio);
        while (!(m_bp->absOf(tk) + 1e-6 >= req)) tk++;
        while (m_bp->absOf(tk - 1) + 1e-6 >= req) tk--;
        return tk;
    }

    void setClaim(int bl, int d, int64_t now) {
        Claim& c = m_claims[(size_t)bl][(size_t)d];
        if (c.active) return;
        if (m_bp->buses()[(size_t)c.busIdx].starve <= 0) return;
        c.active = true;
        c.sinceAbs = m_bp->absOf(now);
        const int cid = bl * 2 + d;
        m_claimPos[(size_t)cid] = (int)m_activeClaims.size();
        m_activeClaims.push_back(cid);
    }

    void clearClaim(int bl, int d) {
        Claim& c = m_claims[(size_t)bl][(size_t)d];
        if (!c.active) return;
        c.active = false;
        const int cid = bl * 2 + d;
        const int pos = m_claimPos[(size_t)cid];
        if (pos >= 0) {
            const int lastCid = m_activeClaims.back();
            m_activeClaims[(size_t)pos] = lastCid;
            m_activeClaims.pop_back();
            m_claimPos[(size_t)cid] = -1;
            if (lastCid != cid) m_claimPos[(size_t)lastCid] = pos;
        }
    }

    /* (1.14.34): how long a line that arrives at `due` may be overtaken: as long as the work it finds booked and waiting on the busiest
     * bus of its way takes, one refresh, and the bound */
    int64_t deadlineOf(const Group& g, int64_t due) const {
        double w = 0.0; int64_t extra = 0;
        const auto& buses = m_bp->buses();
        for (const auto& hl : g.hopLanes) {
            const auto& b = buses[(size_t)hl.first];
            if (b.starve <= 0) return INF_TICK;   // no bound asked for
            w = std::max(w, laneWork(hl.first, hl.second, m_bp->absOf(due)));
            extra = std::max(extra, (int64_t)b.starve + (int64_t)b.rfc);
        }
        if (g.hopLanes.empty()) return INF_TICK;
        return due + (int64_t)std::ceil(w / m_bp->ratio()) + extra;
    }

    void noteTurnClaim(const Group& g, int firstTurnHop, int64_t now) {
        if (firstTurnHop < 0 || (size_t)firstTurnHop >= g.hopFlatLanes.size()) return;
        if (g.key.dir != 1 && g.key.dir != 2) return;
        setClaim(g.hopFlatLanes[(size_t)firstTurnHop], g.key.dir - 1, now);
    }

    void clearClaimsForGroup(const Group& g) {
        if (g.key.dir != 1 && g.key.dir != 2) return;
        const int d = g.key.dir - 1;
        for (int bl : g.uniqueFlatLanes) clearClaim(bl, d);
    }

    void popHeadAfterRemove(int gid, int64_t now, bool fromCand, bool wasBooked) {
        Group& g = m_groups[(size_t)gid];
        g.q.pop_front();
        m_size--;
        if (g.q.empty()) {
            if (!fromCand && g.heapPos >= 0) heapErase(gid);
            g.trialTick = INF_TICK;
            deactivateGroup(gid, /*clearEmptyClaims=*/!wasBooked);
        } else {
            g.trialTick = g.q.front().due;
            if (fromCand) {
                if (g.trialTick <= now) candPush(gid);
                else heapPush(gid);
            } else {
                if (g.heapPos >= 0) heapUpdate(gid);
                else heapPush(gid);
            }
        }
    }

    void runBound(int64_t now, int bl, int d, std::vector<Out>& out) {
        const Claim& c = m_claims[(size_t)bl][(size_t)d];
        const int runLim = std::max(1, m_bp->buses()[(size_t)c.busIdx].runLines);

        // Local min-heap of active groups crossing (bl, d) ordered by oldest head (due, seq).
        m_boundHeap.clear();
        for (int gid : m_activeOnLane[(size_t)bl][(size_t)d]) {
            const Group& g = m_groups[(size_t)gid];
            if (!g.q.empty() && g.q.front().due <= now) {
                boundPush(gid);
            }
        }

        int booked = 0;
        while (booked < runLim && !m_boundHeap.empty()) {
            const int gid = boundPop();
            Group& g = m_groups[(size_t)gid];
            if (g.q.empty()) continue;
            const Item head = g.q.front();
            const int64_t due = std::max(now, head.due);

            std::vector<std::vector<uint64_t>> ticks;
            const bool ok = (g.route != nullptr) &&
                            m_bp->reserve(*g.route, due, g.key.flits, g.key.dir, g.key.grp, ticks, g.key.lane);
            if (!ok) {
                out.push_back(Out{head.cookie, false, due, {}});
                popHeadAfterRemove(gid, now, /*fromCand=*/false, /*wasBooked=*/false);
            } else {
                const int64_t enq = (int64_t)ticks[0][0] - g.route->injToBus0;
                clearClaimsForGroup(g);
                noteWait(enq - head.due);
            out.push_back(Out{head.cookie, true, enq, std::move(ticks)});
                booked++;
                popHeadAfterRemove(gid, now, /*fromCand=*/false, /*wasBooked=*/true);
            }
            if (!g.q.empty() && g.q.front().due <= now) {
                boundPush(gid);
            }
        }
        clearClaim(bl, d);
        if (booked > 0) m_boundRuns++;
    }

    // ---- Indexed min-heap by (trialTick, gid) ----
    bool trialLess(int aGid, int bGid) const {
        const int64_t ta = m_groups[(size_t)aGid].trialTick;
        const int64_t tb = m_groups[(size_t)bGid].trialTick;
        if (ta != tb) return ta < tb;
        return aGid < bGid;
    }

    void heapSwap(size_t i, size_t j) {
        std::swap(m_trialHeap[i], m_trialHeap[j]);
        m_groups[(size_t)m_trialHeap[i]].heapPos = (int)i;
        m_groups[(size_t)m_trialHeap[j]].heapPos = (int)j;
    }

    void heapSiftUp(size_t i) {
        while (i > 0) {
            const size_t p = (i - 1) >> 1;
            if (!trialLess(m_trialHeap[i], m_trialHeap[p])) break;
            heapSwap(i, p);
            i = p;
        }
    }

    void heapSiftDown(size_t i) {
        const size_t n = m_trialHeap.size();
        for (;;) {
            const size_t l = i * 2 + 1;
            const size_t r = l + 1;
            size_t best = i;
            if (l < n && trialLess(m_trialHeap[l], m_trialHeap[best])) best = l;
            if (r < n && trialLess(m_trialHeap[r], m_trialHeap[best])) best = r;
            if (best == i) break;
            heapSwap(i, best);
            i = best;
        }
    }

    void heapPush(int gid) {
        Group& g = m_groups[(size_t)gid];
        assert(g.heapPos < 0);
        g.heapPos = (int)m_trialHeap.size();
        m_trialHeap.push_back(gid);
        heapSiftUp((size_t)g.heapPos);
    }

    int heapPop() {
        const int top = m_trialHeap[0];
        const size_t last = m_trialHeap.size() - 1;
        if (last > 0) heapSwap(0, last);
        m_trialHeap.pop_back();
        m_groups[(size_t)top].heapPos = -1;
        if (!m_trialHeap.empty()) heapSiftDown(0);
        return top;
    }

    void heapErase(int gid) {
        const int pos = m_groups[(size_t)gid].heapPos;
        if (pos < 0) return;
        const size_t last = m_trialHeap.size() - 1;
        if ((size_t)pos != last) {
            heapSwap((size_t)pos, last);
            m_trialHeap.pop_back();
            m_groups[(size_t)gid].heapPos = -1;
            heapSiftUp((size_t)pos);
            heapSiftDown((size_t)pos);
        } else {
            m_trialHeap.pop_back();
            m_groups[(size_t)gid].heapPos = -1;
        }
    }

    void heapUpdate(int gid) {
        const int pos = m_groups[(size_t)gid].heapPos;
        assert(pos >= 0);
        heapSiftUp((size_t)pos);
        heapSiftDown((size_t)m_groups[(size_t)gid].heapPos);
    }

    // ---- Min-heaps by oldest head (due, seq) for candidates and bound runs ----
    bool headOlder(int aGid, int bGid) const {
        const Item& a = m_groups[(size_t)aGid].q.front();
        const Item& b = m_groups[(size_t)bGid].q.front();
        if (a.due != b.due) return a.due < b.due;
        return a.seq < b.seq;
    }

    void headHeapPush(std::vector<int>& h, int gid) {
        size_t i = h.size();
        h.push_back(gid);
        while (i > 0) {
            const size_t p = (i - 1) >> 1;
            if (!headOlder(h[i], h[p])) break;
            std::swap(h[i], h[p]);
            i = p;
        }
    }

    int headHeapPop(std::vector<int>& h) {
        const int top = h[0];
        h[0] = h.back();
        h.pop_back();
        const size_t n = h.size();
        size_t i = 0;
        for (;;) {
            const size_t l = i * 2 + 1;
            const size_t r = l + 1;
            size_t best = i;
            if (l < n && headOlder(h[l], h[best])) best = l;
            if (r < n && headOlder(h[r], h[best])) best = r;
            if (best == i) break;
            std::swap(h[i], h[best]);
            i = best;
        }
        return top;
    }

    void candPush(int gid) { headHeapPush(m_candHeap, gid); }
    int candPop() { return headHeapPop(m_candHeap); }
    void boundPush(int gid) { headHeapPush(m_boundHeap, gid); }
    int boundPop() { return headHeapPop(m_boundHeap); }

    BusPath* m_bp = nullptr;
    size_t m_numBuses = 0;
    int m_totalLanes = 0;
    std::vector<int> m_busLaneOffset;
    std::vector<Group> m_groups;
    std::map<GroupKey, int> m_groupByKey;
    std::vector<int> m_trialHeap;
    std::vector<int> m_candHeap;
    std::vector<int> m_boundHeap;
    std::vector<std::array<std::vector<int>, 2>> m_activeOnLane;
    std::vector<std::array<Claim, 2>> m_claims;
    std::vector<int> m_activeClaims;
    std::vector<int> m_claimPos;
    std::vector<MatureClaim> m_matureClaims;

    size_t m_size = 0;
    uint64_t m_seq = 0;
    size_t m_peakWaiting = 0;
    uint64_t m_trials = 0;
    uint64_t m_turnHolds = 0;
    uint64_t m_boundRuns = 0;
    uint64_t m_aged = 0;
    uint64_t m_waitSum = 0;
    uint64_t m_waitMax = 0;
    uint64_t m_baseTrials = 0;
    uint64_t m_baseTurnHolds = 0;
    uint64_t m_baseBoundRuns = 0;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_BUSPATHQUEUE_HH__

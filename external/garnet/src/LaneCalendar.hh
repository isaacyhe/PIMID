/*
 * LaneCalendar -- per-lane burst calendar on the simulated axis for BusArbiter.
 *
 * (1.14.27): keeps a lane's granted data bursts ordered by absolute start time
 * in a max-gap-augmented treap so an overlapping replay batch whose base is
 * earlier than the lane's last burst can use idle slots before later booked
 * bursts while keeping column, turnaround and rank-switch spacing to both
 * neighbours, and `nextFit` skips contiguous packed blocks in O(log N).
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_0_LANECALENDAR_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_LANECALENDAR_HH__

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gem5 {
namespace ruby {
namespace garnet {

class LaneCalendar {
  public:
    struct Entry {
        double first = 0.0;   // absolute start of its first burst
        double last = 0.0;    // absolute start of its last burst
        int dir = 0;          // 1 = read, 2 = write
        int grp = 0;          // rank / bank-group tag (0 = none)
        int nb = 1;           // number of contiguous bursts in this grant
        double own = 0.0;     // one burst's own spacing in absolute units
    };

    struct Rules {
        int gap[2][2] = {{0, 0}, {0, 0}};
        int swgap[2][2] = {{0, 0}, {0, 0}};
        int occ = 0;
    };

    void clear() {
        m_nodes.clear();
        m_free.clear();
        m_root = -1;
        m_hasFloor = false;
        m_floor = 0.0;
    }

    void setRefresh(double R, double C) {
        if (R == m_refR && C == m_refC) return;
        m_refR = R;
        m_refC = C;
        if (m_root >= 0) rebuildSubtree(m_root);
    }

    template <typename RulesT>
    void setSpec(const RulesT& rules, double ratio, double R, double C) {
        bool same = m_hasSpec && m_specRatio == ratio && m_refR == R && m_refC == C &&
                    m_specRules.occ == rules.occ;
        if (same) {
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j)
                    if (m_specRules.gap[i][j] != rules.gap[i][j] ||
                        m_specRules.swgap[i][j] != rules.swgap[i][j])
                        same = false;
        }
        if (same) return;
        m_hasSpec = true;
        m_specRatio = ratio;
        m_refR = R;
        m_refC = C;
        m_specRules.occ = rules.occ;
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) {
                m_specRules.gap[i][j] = rules.gap[i][j];
                m_specRules.swgap[i][j] = rules.swgap[i][j];
            }
        if (m_root >= 0) rebuildSubtree(m_root);
    }

    bool empty() const { return m_root < 0; }
    size_t size() const { return (m_root < 0) ? 0 : m_nodes[(size_t)m_root].sz; }
    bool hasFloor() const { return m_hasFloor; }
    double floor() const { return m_floor; }
    const Entry& lastEntry() const { return m_nodes[(size_t)rightmostNode(m_root)].e; }

    template <typename RulesT>
    static int spacing(int dirA, int grpA, int dirB, int grpB, const RulesT& rules) {
        const int a = dirA - 1;
        const int b = dirB - 1;
        int need = std::max(rules.gap[a][b], rules.occ);
        if (grpA != grpB && grpA != 0 && grpB != 0 && rules.swgap[a][b] > need) {
            need = rules.swgap[a][b];
        }
        return need;
    }

    template <typename RulesT>
    bool fits(double t, int nb, double own, int dir, int grp,
              const RulesT& rules, double ratio) const {
        if (m_hasFloor && t < m_floor) return false;
        const int q = lowerBoundNode(t);
        if (q >= 0 && m_nodes[(size_t)q].e.first == t) return false;
        const int p = (q >= 0) ? prevNodeByKey(m_nodes[(size_t)q].e.first) : rightmostNode(m_root);
        if (p >= 0) {
            const Entry& pe = m_nodes[(size_t)p].e;
            const int need = spacing(pe.dir, pe.grp, dir, grp, rules);
            if (!(t + 1e-6 >= pe.last + (double)need * ratio)) return false;
        }
        if (q >= 0) {
            const Entry& qe = m_nodes[(size_t)q].e;
            const int n = nb > 0 ? nb : 1;
            const double newLast = t + (double)(n - 1) * own;
            const int need = spacing(dir, grp, qe.dir, qe.grp, rules);
            if (!(qe.first + 1e-6 >= newLast + (double)need * ratio)) return false;
        }
        return true;
    }

    // Conservative lower-bound tick >= curTick + 1 when fits(t, ...) returned false.
    template <typename RulesT>
    uint64_t nextBlockedUntilTick(uint64_t curTk, double t, uint64_t base, int dir, int grp,
                                  const RulesT& rules, double ratio) const {
        auto lbTick = [&](double targetAbs) -> uint64_t {
            if (!(ratio > 0.0)) return curTk + 1;
            double dt = std::floor((targetAbs - (double)base) / ratio);
            if (dt <= (double)curTk) return curTk + 1;
            return (uint64_t)dt;
        };
        if (m_hasFloor && t < m_floor) return lbTick(m_floor);
        const int q = lowerBoundNode(t);
        if (q < 0 && m_root >= 0) {
            const Entry& pe = lastEntry();
            const int need = spacing(pe.dir, pe.grp, dir, grp, rules);
            const double target = pe.last + (double)need * ratio - 1e-6;
            if (t < target) return lbTick(target);
        }
        return curTk + 1;
    }

    /* (1.14.27): earliest integer tick >= startTick whose absolute time (base + tick * ratio) fits on this calendar.
     * Walks entries instead of stepping tick by tick, skipping contiguous packed spans via maxGap in O(log N). */
    template <typename RulesT>
    int64_t nextFit(int64_t startTick, uint64_t base, double ratio, int nb, double own,
                    int dir, int grp, const RulesT& rules, double lineAbs = 0.0) const {
        const int n = nb > 0 ? nb : 1;
        const double dBase = (double)base;
        auto absOf = [&](int64_t tk) -> double { return dBase + (double)tk * ratio; };
        auto ceilTick = [&](double targetAbs, int64_t minTk) -> int64_t {
            int64_t tk = (int64_t)std::ceil((targetAbs - dBase) / ratio);
            if (tk < minTk) tk = minTk;
            while (absOf(tk) < targetAbs) tk++;
            while (tk > minTk && absOf(tk - 1) >= targetAbs) tk--;
            return tk;
        };
        auto gtTick = [&](double targetAbs, int64_t minTk) -> int64_t {
            int64_t tk = (int64_t)std::floor((targetAbs - dBase) / ratio) + 1;
            if (tk < minTk) tk = minTk;
            while (absOf(tk) <= targetAbs) tk++;
            while (tk > minTk && absOf(tk - 1) > targetAbs) tk--;
            return tk;
        };

        int64_t tk = startTick;
        if (m_hasFloor && absOf(tk) < m_floor) {
            tk = ceilTick(m_floor, startTick);
        }
        if (m_root < 0) return tk;

        const int d = dir - 1;
        bool useSpec = m_hasSpec && m_specRatio == ratio && m_specRules.occ == rules.occ && grp != 0;
        if (useSpec) {
            for (int i = 0; i < 2 && useSpec; ++i)
                for (int j = 0; j < 2; ++j)
                    if (m_specRules.gap[i][j] != rules.gap[i][j] ||
                        m_specRules.swgap[i][j] != rules.swgap[i][j])
                        useSpec = false;
        }
        const double needTail = (double)(n - 1) * own - 3e-6;
        const double needPre = lineAbs - 3e-6;
        const int minLeft = std::min(std::max(rules.gap[0][d], rules.occ), std::max(rules.gap[1][d], rules.occ));
        const int minRight = std::min(std::max(rules.gap[d][0], rules.occ), std::max(rules.gap[d][1], rules.occ));
        const double minSpan = (double)(n - 1) * own + (double)(minLeft + minRight) * ratio - 3e-6;
        const double minPre = (double)minLeft * ratio + lineAbs - 3e-6;
        const double minPost = (double)(n - 1) * own + (double)minRight * ratio - 3e-6;

        int q = lowerBoundNode(absOf(tk));
        int p = (q >= 0) ? prevNodeByKey(m_nodes[(size_t)q].e.first) : rightmostNode(m_root);
        int steps = 0;

        auto jumpForward = [&]() {
            if (++steps > 2 && q >= 0 && (useSpec || minSpan > 0.0)) {
                const int j = useSpec
                    ? findGapSpec(m_root, absOf(tk), d, needTail, needPre, -1, 0, -1e300)
                    : findGap(m_root, absOf(tk), minSpan, minPre, minPost, -1e300);
                if (j < 0) {
                    const int lastN = rightmostNode(m_root);
                    tk = std::max(tk, gtTick(m_nodes[(size_t)lastN].e.first, tk));
                    p = lastN;
                    q = -1;
                } else if (j != q) {
                    const int pj = prevNodeByKey(m_nodes[(size_t)j].e.first);
                    if (pj >= 0 && m_nodes[(size_t)pj].e.first >= absOf(tk)) {
                        tk = std::max(tk, gtTick(m_nodes[(size_t)pj].e.first, tk));
                    }
                    p = pj;
                    q = j;
                }
            }
        };

        for (;;) {
            const double t = absOf(tk);
            while (q >= 0 && m_nodes[(size_t)q].e.first < t) {
                p = q;
                q = nextNode(q);
            }
            if (q >= 0 && m_nodes[(size_t)q].e.first == t) {
                tk++;
                continue;
            }
            if (p >= 0) {
                const Entry& pe = m_nodes[(size_t)p].e;
                const int need = spacing(pe.dir, pe.grp, dir, grp, rules);
                const double req = pe.last + (double)need * ratio;
                if (!(t + 1e-6 >= req)) {
                    int64_t nxt = (int64_t)std::ceil((req - 1e-6 - dBase) / ratio);
                    if (nxt <= tk) nxt = tk + 1;
                    while (!(absOf(nxt) + 1e-6 >= req)) nxt++;
                    while (nxt - 1 > tk && (absOf(nxt - 1) + 1e-6 >= req)) nxt--;
                    if (q >= 0 && absOf(nxt) > m_nodes[(size_t)q].e.first) {
                        nxt = gtTick(m_nodes[(size_t)q].e.first, tk + 1);
                        p = q;
                        q = nextNode(q);
                    }
                    tk = nxt;
                    jumpForward();
                    continue;
                }
            }
            if (q >= 0) {
                const Entry& qe = m_nodes[(size_t)q].e;
                const double newLast = t + (double)(n - 1) * own;
                const int need = spacing(dir, grp, qe.dir, qe.grp, rules);
                if (!(qe.first + 1e-6 >= newLast + (double)need * ratio)) {
                    tk = gtTick(qe.first, tk + 1);
                    p = q;
                    q = nextNode(q);
                    if (q >= 0 && absOf(tk) > m_nodes[(size_t)q].e.first) {
                        q = lowerBoundNode(absOf(tk));
                        p = (q >= 0) ? prevNodeByKey(m_nodes[(size_t)q].e.first) : rightmostNode(m_root);
                    }
                    jumpForward();
                    continue;
                }
            }
            return tk;
        }
    }

    /* (1.14.27): largest integer tick in [loTick, hiTick] whose absolute time fits on this calendar,
     * or loTick - 1 if none. Walks entries instead of stepping tick by tick. */
    template <typename RulesT>
    int64_t prevFit(int64_t hiTick, int64_t loTick, uint64_t base, double ratio, int nb, double own,
                    int dir, int grp, const RulesT& rules) const {
        if (hiTick < loTick) return loTick - 1;
        const int n = nb > 0 ? nb : 1;
        const double dBase = (double)base;
        auto absOf = [&](int64_t tk) -> double { return dBase + (double)tk * ratio; };
        auto ltTick = [&](double targetAbs, int64_t maxTk) -> int64_t {
            int64_t tk = (int64_t)std::ceil((targetAbs - dBase) / ratio) - 1;
            if (tk > maxTk) tk = maxTk;
            while (tk >= loTick && absOf(tk) >= targetAbs) tk--;
            while (tk < maxTk && absOf(tk + 1) < targetAbs) tk++;
            return tk;
        };

        int64_t tk = hiTick;
        if (m_root < 0) {
            return (m_hasFloor && absOf(tk) < m_floor) ? (loTick - 1) : tk;
        }
        int q = lowerBoundNode(absOf(tk));
        int p = (q >= 0) ? prevNodeByKey(m_nodes[(size_t)q].e.first) : rightmostNode(m_root);

        while (tk >= loTick) {
            const double t = absOf(tk);
            if (m_hasFloor && t < m_floor) return loTick - 1;
            while (p >= 0 && m_nodes[(size_t)p].e.first >= t) {
                q = p;
                p = prevNodeByKey(m_nodes[(size_t)p].e.first);
            }
            while (q >= 0 && m_nodes[(size_t)q].e.first < t) {
                p = q;
                q = nextNode(q);
            }
            if (q >= 0 && m_nodes[(size_t)q].e.first == t) {
                tk--;
                continue;
            }
            if (p >= 0) {
                const Entry& pe = m_nodes[(size_t)p].e;
                const int need = spacing(pe.dir, pe.grp, dir, grp, rules);
                if (!(t + 1e-6 >= pe.last + (double)need * ratio)) {
                    tk = ltTick(pe.first, tk - 1);
                    q = p;
                    p = prevNodeByKey(pe.first);
                    continue;
                }
            }
            if (q >= 0) {
                const Entry& qe = m_nodes[(size_t)q].e;
                const double newLast = t + (double)(n - 1) * own;
                const int need = spacing(dir, grp, qe.dir, qe.grp, rules);
                if (!(qe.first + 1e-6 >= newLast + (double)need * ratio)) {
                    const double maxAbs = qe.first + 1e-6 - (double)(n - 1) * own - (double)need * ratio;
                    int64_t nxt = (int64_t)std::floor((maxAbs - dBase) / ratio);
                    if (nxt >= tk) nxt = tk - 1;
                    while (nxt >= loTick && !(qe.first + 1e-6 >= absOf(nxt) + (double)(n - 1) * own + (double)need * ratio)) nxt--;
                    while (nxt + 1 < tk && (qe.first + 1e-6 >= absOf(nxt + 1) + (double)(n - 1) * own + (double)need * ratio)) nxt++;
                    if (p >= 0 && absOf(nxt) <= m_nodes[(size_t)p].e.first) {
                        nxt = ltTick(m_nodes[(size_t)p].e.first, tk - 1);
                        q = p;
                        p = prevNodeByKey(m_nodes[(size_t)p].e.first);
                    }
                    tk = nxt;
                    continue;
                }
            }
            return tk;
        }
        return loTick - 1;
    }

    bool book(double t, int nb, double own, int dir, int grp) {
        if (m_hasFloor && t < m_floor) return false;
        if (findExact(t) >= 0) return false;
        const int n = nb > 0 ? nb : 1;
        Entry e;
        e.first = t;
        e.last = t + (double)(n - 1) * own;
        e.dir = dir;
        e.grp = grp;
        e.nb = n;
        e.own = own;
        insertNode(e);
        return true;
    }

    template <typename RulesT>
    bool book(double t, int nb, double own, int dir, int grp,
              const RulesT& rules, double ratio) {
        if (!fits(t, nb, own, dir, grp, rules, ratio)) return false;
        return book(t, nb, own, dir, grp);
    }

    /* Drop entries that can no longer constrain a burst at or after `base`,
     * keeping the latest entry whose first <= base. Once anything is pruned,
     * enforce the earliest kept entry as a floor. */
    void prune(double base) {
        if (m_root < 0) return;
        const int keep = leNode(base);
        if (keep < 0) return;
        const double keepKey = m_nodes[(size_t)keep].e.first;
        if (keep == leftmostNode(m_root)) return;
        int L = -1, R = -1;
        splitLt(m_root, keepKey, L, R);
        freeSubtree(L);
        m_root = R;
        if (m_root >= 0) {
            m_hasFloor = true;
            m_floor = m_nodes[(size_t)leftmostNode(m_root)].e.first;
        }
    }

    const Entry* predecessor(double t) const {
        const int n = leNode(t);
        return (n >= 0) ? &m_nodes[(size_t)n].e : nullptr;
    }

    double work(double last) const {
        return workSub(m_root, last);
    }

  private:
    struct Node {
        Entry e;
        uint32_t prio = 0;
        int l = -1;
        int r = -1;
        size_t sz = 1;
        double minFirst = 0.0;
        double maxFirst = 0.0;
        double rightLast = 0.0;
        int leftDir = 1;
        int leftGrp = 0;
        int rightDir = 1;
        int rightGrp = 0;
        double maxGap = -1.0;
        double maxPreRef = -1.0;
        double maxPostRef = -1.0;
        double maxAvail[2] = {-1e300, -1e300};
        double maxSpecPre[2] = {-1e300, -1e300};
        double maxSpecPost[2] = {-1e300, -1e300};
        double maxEnd = 0.0;
    };

    std::vector<Node> m_nodes;
    std::vector<int> m_free;
    int m_root = -1;
    uint32_t m_rng = 0x9e3779b9u;
    bool m_hasFloor = false;
    double m_floor = 0.0;
    double m_refR = 0.0;
    double m_refC = 0.0;
    bool m_hasSpec = false;
    double m_specRatio = 1.0;
    Rules m_specRules{};

    uint32_t nextPrio() {
        uint32_t x = m_rng;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        m_rng = x;
        return x;
    }

    int allocNode(const Entry& e) {
        Node nd;
        nd.e = e;
        nd.prio = nextPrio();
        nd.minFirst = e.first;
        nd.maxFirst = e.first;
        nd.rightLast = e.last;
        nd.rightDir = e.dir;
        nd.rightGrp = e.grp;
        nd.leftDir = e.dir;
        nd.leftGrp = e.grp;
        nd.maxGap = -1.0;
        nd.maxEnd = e.last + e.own;
        if (!m_free.empty()) {
            const int id = m_free.back();
            m_free.pop_back();
            m_nodes[(size_t)id] = nd;
            return id;
        }
        const int id = (int)m_nodes.size();
        m_nodes.push_back(nd);
        return id;
    }

    void freeSubtree(int u) {
        if (u < 0) return;
        std::vector<int> stk;
        stk.push_back(u);
        while (!stk.empty()) {
            const int cur = stk.back();
            stk.pop_back();
            if (m_nodes[(size_t)cur].l >= 0) stk.push_back(m_nodes[(size_t)cur].l);
            if (m_nodes[(size_t)cur].r >= 0) stk.push_back(m_nodes[(size_t)cur].r);
            m_free.push_back(cur);
        }
    }

    void classifyGap(double aLast, double bFirst, double& gNoRef, double& gPre, double& gPost) const {
        if (m_refR <= 0.0 || m_refC <= 0.0 || m_refR <= m_refC) {
            gNoRef = std::max(gNoRef, bFirst - aLast);
            return;
        }
        const double k = std::floor((std::max(0.0, aLast) + 1e-6) / m_refR) + 1.0;
        const double w = k * m_refR;
        if (bFirst + 1e-6 < w + m_refC || bFirst + 1e-6 >= w + m_refR + m_refC) {
            gNoRef = std::max(gNoRef, bFirst - aLast);
        } else {
            gPre = std::max(gPre, w - aLast);
            gPost = std::max(gPost, bFirst - (w + m_refC));
        }
    }

    bool edgeFits(double aLast, double bFirst, double minSpan, double minPre, double minPost) const {
        if (aLast < -1e100) return true;
        double gN = -1.0, gPre = -1.0, gPost = -1.0;
        classifyGap(aLast, bFirst, gN, gPre, gPost);
        return gN >= minSpan || gPre >= minPre || gPost >= minPost;
    }

    void rebuildSubtree(int u) {
        if (u < 0) return;
        rebuildSubtree(m_nodes[(size_t)u].l);
        rebuildSubtree(m_nodes[(size_t)u].r);
        pull(u);
    }

    void classifySpecEdge(int aDir, int aGrp, double aLast, int bDir, int bGrp, double bFirst,
                          double av[2], double spPre[2], double spPost[2]) const {
        if (!m_hasSpec || aDir < 1 || aDir > 2 || bDir < 1 || bDir > 2) return;
        const int a = aDir - 1, b = bDir - 1;
        const bool diffGrp = (aGrp != 0 && bGrp != 0 && aGrp != bGrp);
        bool singleRef = false;
        double w = 0.0;
        if (m_refR > 0.0 && m_refC > 0.0 && m_refR > m_refC) {
            const double k = std::floor((std::max(0.0, aLast) + 1e-6) / m_refR) + 1.0;
            w = k * m_refR;
            singleRef = !(bFirst + 1e-6 < w + m_refC || bFirst + 1e-6 >= w + m_refR + m_refC);
        }
        for (int d = 0; d < 2; ++d) {
            const double gL = (double)std::max(m_specRules.gap[a][d], m_specRules.occ) * m_specRatio;
            const double gR = (double)std::max(m_specRules.gap[d][b], m_specRules.occ) * m_specRatio;
            double pairNeed = gL + gR;
            if (diffGrp) {
                const double sL = (double)std::max(m_specRules.swgap[a][d], std::max(m_specRules.gap[a][d], m_specRules.occ)) * m_specRatio;
                const double sR = (double)std::max(m_specRules.swgap[d][b], std::max(m_specRules.gap[d][b], m_specRules.occ)) * m_specRatio;
                pairNeed = std::min(sL + gR, gL + sR);
            }
            if (!singleRef) {
                av[d] = std::max(av[d], bFirst - aLast - pairNeed);
            } else {
                spPre[d] = std::max(spPre[d], (w - aLast) - gL);
                spPost[d] = std::max(spPost[d], (bFirst - (w + m_refC)) - gR);
            }
        }
    }

    bool edgeFitsSpec(int aDir, int aGrp, double aLast, int bDir, int bGrp, double bFirst,
                      int d, double needTail, double needPre) const {
        if (aLast < -1e100) return true;
        double av[2] = {-1e300, -1e300};
        double spPre[2] = {-1e300, -1e300};
        double spPost[2] = {-1e300, -1e300};
        classifySpecEdge(aDir, aGrp, aLast, bDir, bGrp, bFirst, av, spPre, spPost);
        return av[d] >= needTail || spPre[d] >= needPre || spPost[d] >= needTail;
    }

    void pull(int u) {
        if (u < 0) return;
        Node& n = m_nodes[(size_t)u];
        const int L = n.l, R = n.r;
        n.sz = 1 + (L >= 0 ? m_nodes[(size_t)L].sz : 0) + (R >= 0 ? m_nodes[(size_t)R].sz : 0);
        n.minFirst = (L >= 0) ? m_nodes[(size_t)L].minFirst : n.e.first;
        n.maxFirst = (R >= 0) ? m_nodes[(size_t)R].maxFirst : n.e.first;
        n.rightLast = (R >= 0) ? m_nodes[(size_t)R].rightLast : n.e.last;
        n.leftDir = (L >= 0) ? m_nodes[(size_t)L].leftDir : n.e.dir;
        n.leftGrp = (L >= 0) ? m_nodes[(size_t)L].leftGrp : n.e.grp;
        n.rightDir = (R >= 0) ? m_nodes[(size_t)R].rightDir : n.e.dir;
        n.rightGrp = (R >= 0) ? m_nodes[(size_t)R].rightGrp : n.e.grp;
        double gN = -1.0, gPre = -1.0, gPost = -1.0;
        double av[2] = {-1e300, -1e300};
        double spPre[2] = {-1e300, -1e300};
        double spPost[2] = {-1e300, -1e300};
        if (L >= 0) {
            const Node& ln = m_nodes[(size_t)L];
            gN = std::max(gN, ln.maxGap);
            gPre = std::max(gPre, ln.maxPreRef);
            gPost = std::max(gPost, ln.maxPostRef);
            classifyGap(ln.rightLast, n.e.first, gN, gPre, gPost);
            if (m_hasSpec) {
                for (int d = 0; d < 2; ++d) {
                    av[d] = std::max(av[d], ln.maxAvail[d]);
                    spPre[d] = std::max(spPre[d], ln.maxSpecPre[d]);
                    spPost[d] = std::max(spPost[d], ln.maxSpecPost[d]);
                }
                classifySpecEdge(ln.rightDir, ln.rightGrp, ln.rightLast, n.e.dir, n.e.grp, n.e.first, av, spPre, spPost);
            }
        }
        if (R >= 0) {
            const Node& rn = m_nodes[(size_t)R];
            gN = std::max(gN, rn.maxGap);
            gPre = std::max(gPre, rn.maxPreRef);
            gPost = std::max(gPost, rn.maxPostRef);
            classifyGap(n.e.last, rn.minFirst, gN, gPre, gPost);
            if (m_hasSpec) {
                for (int d = 0; d < 2; ++d) {
                    av[d] = std::max(av[d], rn.maxAvail[d]);
                    spPre[d] = std::max(spPre[d], rn.maxSpecPre[d]);
                    spPost[d] = std::max(spPost[d], rn.maxSpecPost[d]);
                }
                classifySpecEdge(n.e.dir, n.e.grp, n.e.last, rn.leftDir, rn.leftGrp, rn.minFirst, av, spPre, spPost);
            }
        }
        n.maxGap = gN;
        n.maxPreRef = gPre;
        n.maxPostRef = gPost;
        for (int d = 0; d < 2; ++d) {
            n.maxAvail[d] = av[d];
            n.maxSpecPre[d] = spPre[d];
            n.maxSpecPost[d] = spPost[d];
        }
        double me = n.e.last + n.e.own;
        if (L >= 0) me = std::max(me, m_nodes[(size_t)L].maxEnd);
        if (R >= 0) me = std::max(me, m_nodes[(size_t)R].maxEnd);
        n.maxEnd = me;
    }

    int findGapSpec(int u, double tMin, int d, double needTail, double needPre,
                    int leftDir, int leftGrp, double leftBoundLast) const {
        if (u < 0) return -1;
        const Node& nd = m_nodes[(size_t)u];
        if (nd.maxFirst < tMin) return -1;
        if (nd.maxAvail[d] < needTail && nd.maxSpecPre[d] < needPre && nd.maxSpecPost[d] < needTail &&
            !edgeFitsSpec(leftDir, leftGrp, leftBoundLast, nd.leftDir, nd.leftGrp, nd.minFirst, d, needTail, needPre)) {
            return -1;
        }
        if (nd.l >= 0 && m_nodes[(size_t)nd.l].maxFirst >= tMin) {
            const int res = findGapSpec(nd.l, tMin, d, needTail, needPre, leftDir, leftGrp, leftBoundLast);
            if (res >= 0) return res;
        }
        const double pLast = (nd.l >= 0) ? m_nodes[(size_t)nd.l].rightLast : leftBoundLast;
        const int pDir = (nd.l >= 0) ? m_nodes[(size_t)nd.l].rightDir : leftDir;
        const int pGrp = (nd.l >= 0) ? m_nodes[(size_t)nd.l].rightGrp : leftGrp;
        if (nd.e.first >= tMin && edgeFitsSpec(pDir, pGrp, pLast, nd.e.dir, nd.e.grp, nd.e.first, d, needTail, needPre)) {
            return u;
        }
        return findGapSpec(nd.r, tMin, d, needTail, needPre, nd.e.dir, nd.e.grp, nd.e.last);
    }

    void splitLt(int u, double key, int& L, int& R) {
        if (u < 0) { L = R = -1; return; }
        if (m_nodes[(size_t)u].e.first < key) {
            splitLt(m_nodes[(size_t)u].r, key, m_nodes[(size_t)u].r, R);
            L = u;
        } else {
            splitLt(m_nodes[(size_t)u].l, key, L, m_nodes[(size_t)u].l);
            R = u;
        }
        pull(u);
    }

    int merge(int L, int R) {
        if (L < 0) return R;
        if (R < 0) return L;
        if (m_nodes[(size_t)L].prio > m_nodes[(size_t)R].prio) {
            m_nodes[(size_t)L].r = merge(m_nodes[(size_t)L].r, R);
            pull(L);
            return L;
        } else {
            m_nodes[(size_t)R].l = merge(L, m_nodes[(size_t)R].l);
            pull(R);
            return R;
        }
    }

    void insertNode(const Entry& e) {
        const int nn = allocNode(e);
        if (m_root < 0) { m_root = nn; return; }
        // Fast path: append at right spine when monotonically increasing
        if (e.first > m_nodes[(size_t)m_root].maxFirst) {
            m_root = merge(m_root, nn);
            return;
        }
        int L = -1, R = -1;
        splitLt(m_root, e.first, L, R);
        m_root = merge(merge(L, nn), R);
    }

    int findExact(double key) const {
        int u = m_root;
        while (u >= 0) {
            const double k = m_nodes[(size_t)u].e.first;
            if (key == k) return u;
            u = (key < k) ? m_nodes[(size_t)u].l : m_nodes[(size_t)u].r;
        }
        return -1;
    }

    int leftmostNode(int u) const {
        while (u >= 0 && m_nodes[(size_t)u].l >= 0) u = m_nodes[(size_t)u].l;
        return u;
    }

    int rightmostNode(int u) const {
        while (u >= 0 && m_nodes[(size_t)u].r >= 0) u = m_nodes[(size_t)u].r;
        return u;
    }

    int lowerBoundNode(double key) const {
        int u = m_root, ans = -1;
        while (u >= 0) {
            if (m_nodes[(size_t)u].e.first >= key) {
                ans = u;
                u = m_nodes[(size_t)u].l;
            } else {
                u = m_nodes[(size_t)u].r;
            }
        }
        return ans;
    }

    int leNode(double key) const {
        int u = m_root, ans = -1;
        while (u >= 0) {
            if (m_nodes[(size_t)u].e.first <= key) {
                ans = u;
                u = m_nodes[(size_t)u].r;
            } else {
                u = m_nodes[(size_t)u].l;
            }
        }
        return ans;
    }

    int prevNodeByKey(double key) const {
        int u = m_root, ans = -1;
        while (u >= 0) {
            if (m_nodes[(size_t)u].e.first < key) {
                ans = u;
                u = m_nodes[(size_t)u].r;
            } else {
                u = m_nodes[(size_t)u].l;
            }
        }
        return ans;
    }

    int nextNode(int node) const {
        if (node < 0) return -1;
        if (m_nodes[(size_t)node].r >= 0) return leftmostNode(m_nodes[(size_t)node].r);
        const double key = m_nodes[(size_t)node].e.first;
        int u = m_root, ans = -1;
        while (u >= 0) {
            if (m_nodes[(size_t)u].e.first > key) {
                ans = u;
                u = m_nodes[(size_t)u].l;
            } else {
                u = m_nodes[(size_t)u].r;
            }
        }
        return ans;
    }

    /* Earliest node `v` with v.first >= tMin whose gap from its predecessor `prev(v)`
     * can possibly accept a burst under refresh/spacing bounds, or -1 if none. O(log N) worst case. */
    int findGap(int u, double tMin, double minSpan, double minPre, double minPost, double leftBoundLast) const {
        if (u < 0) return -1;
        const Node& nd = m_nodes[(size_t)u];
        if (nd.maxFirst < tMin) return -1;
        if (nd.maxGap < minSpan && nd.maxPreRef < minPre && nd.maxPostRef < minPost &&
            !edgeFits(leftBoundLast, nd.minFirst, minSpan, minPre, minPost)) {
            return -1;
        }
        if (nd.l >= 0 && m_nodes[(size_t)nd.l].maxFirst >= tMin) {
            const int res = findGap(nd.l, tMin, minSpan, minPre, minPost, leftBoundLast);
            if (res >= 0) return res;
        }
        const double pLast = (nd.l >= 0) ? m_nodes[(size_t)nd.l].rightLast : leftBoundLast;
        if (nd.e.first >= tMin && edgeFits(pLast, nd.e.first, minSpan, minPre, minPost)) {
            return u;
        }
        return findGap(nd.r, tMin, minSpan, minPre, minPost, nd.e.last);
    }

    double workSub(int u, double last) const {
        if (u < 0) return 0.0;
        const Node& nd = m_nodes[(size_t)u];
        if (nd.maxEnd <= last) return 0.0;
        double sum = workSub(nd.l, last) + workSub(nd.r, last);
        const Entry& e = nd.e;
        if (e.own > 0.0 && e.last + e.own > last) {
            if (e.first >= last) {
                sum += (double)e.nb * e.own;
            } else {
                for (int i = 0; i < e.nb; ++i) {
                    const double rem = e.first + (double)(i + 1) * e.own - last;
                    if (rem > 0.0) sum += (rem < e.own ? rem : e.own);
                }
            }
        }
        return sum;
    }
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_LANECALENDAR_HH__

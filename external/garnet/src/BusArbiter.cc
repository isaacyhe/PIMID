/*
 * BusArbiter -- shared-bus arbiter for Garnet BUS topology.
 *
 * Models a real shared bus: one flit crosses the switch per cycle.
 * Uses round-robin arbitration among all input ports for fairness.
 */

#include "BusArbiter.hh"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "gem5_compat/debug/RubyNetwork.hh"
#include "InputUnit.hh"
#include "OutputUnit.hh"

namespace gem5 {
namespace ruby {
namespace garnet {

BusArbiter::BusArbiter(const Params &p)
    : Router(p),
      m_bus_rr(0),
      m_num_inports(0),
      m_num_outports(0),
      m_num_vcs(p.vcs_per_vnet * p.virt_nets),
      m_vc_per_vnet(p.vcs_per_vnet),
      m_arbiter_activity(0)
{
}

void
BusArbiter::init()
{
    Router::init();

    m_num_inports = get_num_inports();
    m_num_outports = get_num_outports();

    m_round_robin_invc.resize(m_num_inports, 0);
    m_port_requests.resize(m_num_inports, -1);
    m_vc_winners.resize(m_num_inports, -1);
}

void
BusArbiter::wakeup()
{
    DPRINTF(RubyNetwork, "BusArbiter %d woke up\n", get_id());
    assert(clockEdge() == curTick());
    if (m_rules.on) {   // (1.14.21): the network's clock restarts at each replay; the bursts of the last one are over
        if (curTick() < m_lastWake && s_batch == m_lastBatch) for (auto& l : m_lane) l = Lane();   // a restart inside one batch (a probe): the bursts of the last are over
        m_lastWake = curTick();
        m_lastBatch = s_batch;
    }

    // 1. Process incoming flits at input units
    for (int i = 0; i < m_num_inports; i++) {
        getInputUnit(i)->wakeup();
    }

    // 2. Process incoming credits at output units
    for (int o = 0; o < m_num_outports; o++) {
        getOutputUnit(o)->wakeup();
    }

    // 3. Bus arbitration (replaces crossbar SwitchAllocator)
    arbitrate_inports();    // SA-I: each input picks a VC
    arbitrate_bus();        // SA-II: single global grant

    // Clear request state for next cycle
    std::fill(m_port_requests.begin(), m_port_requests.end(), -1);
    std::fill(m_vc_winners.begin(), m_vc_winners.end(), -1);

    // 4. Switch traversal (move granted flit to output)
    crossbarSwitch.wakeup();

    // 5. Reschedule if more flits are pending
    check_for_wakeup();
}

/*
 * SA-I: For each input port, select one ready VC via round-robin.
 * Same logic as the standard SwitchAllocator -- we just collect
 * per-input requests here.
 */
static int burstsStarted(flit* f, int b);

void
BusArbiter::arbitrate_inports()
{
    for (int inport = 0; inport < m_num_inports; inport++) {
        int invc = m_round_robin_invc[inport];
        if (m_rules.on && m_rules.dataFirst) {   /* (1.14.25): in a port, a data burst that may start goes before a flit that starts
                                                  * none (a read's request, a line's head flit): the port's turn of a cycle is not
                                                  * spent on a flit the bus does not carry while a burst waits behind it */
            bool got = false;
            auto iu = getInputUnit(inport);
            for (int iter = 0; iter < m_num_vcs && !got; iter++) {
                const int v = (invc + iter) % m_num_vcs;
                if (!iu->need_stage(v, SA_, curTick())) continue;
                flit* pf = iu->peekTopFlit(v);
                int d_, g_, l_;
                if (!dramTag(pf, d_, g_, l_) || burstsStarted(pf, m_rules.bursts) == 0) continue;
                const int op = iu->get_outport(v), ov = iu->get_outvc(v);
                if (send_allowed(inport, v, op, ov)) { m_port_requests[inport] = op; m_vc_winners[inport] = v; got = true; }
            }
            if (got) continue;
        }

        for (int iter = 0; iter < m_num_vcs; iter++) {
            auto input_unit = getInputUnit(inport);

            if (input_unit->need_stage(invc, SA_, curTick())) {
                int outport = input_unit->get_outport(invc);
                int outvc = input_unit->get_outvc(invc);

                if (send_allowed(inport, invc, outport, outvc)) {
                    m_port_requests[inport] = outport;
                    m_vc_winners[inport] = invc;
                    break;
                }
            }

            invc = (invc + 1) % m_num_vcs;
        }
    }
}

/*
 * SA-II: Bus arbitration -- grant exactly ONE input port per cycle.
 *
 * Round-robin across all input ports. The first port (starting from
 * m_bus_rr) that has a pending request wins the bus for this cycle.
 * All other requesters must wait.
 */
void
BusArbiter::arbitrate_bus()
{
    int winner = -1;
    /* (1.14.25, noc.det_bus_data_first) a flit that starts no data burst (a control message, a line's head flit before its
     * bursts) does not take the bus's cycle: one burst-starting flit per cycle, the other flits on outports still free.
     * false: one flit of any kind per cycle, as 1.14.24 */
    const bool multi = m_rules.on && m_rules.dataFirst;
    bool busUsed = false;
    thread_local std::vector<char> outUsed;
    if (multi) outUsed.assign((size_t)m_num_outports, 0);

    for (int iter = 0; iter < m_num_inports; iter++) {
        int inport = (m_bus_rr + iter) % m_num_inports;

        if (m_port_requests[inport] < 0)
            continue;  // no request from this input

        int outport = m_port_requests[inport];
        int invc = m_vc_winners[inport];
        bool onBus = true;
        if (multi) {
            flit* pf = getInputUnit(inport)->peekTopFlit(invc);
            int d_, g_, l_;
            const bool data = dramTag(pf, d_, g_, l_);
            const bool hd = pf && (pf->get_type() == HEAD_ || pf->get_type() == HEAD_TAIL_);
            onBus = data && (burstsStarted(pf, m_rules.bursts) > 0 || !hd);
            if ((onBus && busUsed) || outUsed[(size_t)outport]) continue;
        }

        auto output_unit = getOutputUnit(outport);
        auto input_unit = getInputUnit(inport);

        int outvc = input_unit->get_outvc(invc);
        if (outvc == -1) {
            outvc = vc_allocate(outport, inport, invc);
        }

        if (m_updown) m_round_robin_invc[inport] = (invc + 1) % m_num_vcs;   // (1.12.259): as the tree's routers
        // Remove flit from input VC
        flit *t_flit = input_unit->getTopFlit(invc);

        DPRINTF(RubyNetwork, "BusArbiter %d granted bus to inport %d "
                             "(invc %d) -> outport %d (outvc %d) flit %s "
                             "at cycle %lld\n",
                get_id(), inport, invc, outport, outvc,
                *t_flit, curCycle());

        if (m_rules.on) dramGrant(t_flit);   // (1.14.21)
        t_flit->set_outport(outport);
        t_flit->set_vc(outvc);

        // Decrement credit in output VC
        output_unit->decrement_credit(outvc);

        // Advance flit to switch traversal stage
        t_flit->advance_stage(ST_, curTick());
        grant_switch(inport, t_flit);
        m_arbiter_activity++;

        if (t_flit->get_type() == TAIL_ ||
            t_flit->get_type() == HEAD_TAIL_) {
            assert(!(input_unit->isReady(invc, curTick())));
            input_unit->set_vc_idle(invc, curTick());
            input_unit->increment_credit(invc, true, curTick());
        } else {
            input_unit->increment_credit(invc, false, curTick());
        }

        if (multi) { outUsed[(size_t)outport] = 1; if (onBus) { busUsed = true; winner = inport; } continue; }
        winner = inport;
        break;  // BUS: only one grant per cycle
    }

    // Advance round-robin pointer past the winner
    if (winner >= 0) {
        m_bus_rr = (winner + 1) % m_num_inports;
    }
}

/* (1.14.23): the data bursts of its line message a flit starts on a bus whose burst is narrower than the line: the
 * message's b bursts spread evenly over its n flits on this link (flit k starts floor((k + 1) b / n) - floor(k b / n)).
 * One burst per message (b = 1): the first flit only, as before. */
static int
burstsStarted(flit* f, int b)
{
    const bool head = (f->get_type() == HEAD_ || f->get_type() == HEAD_TAIL_);
    if (b <= 1) return head ? 1 : 0;
    const long n = std::max(1, f->get_size());
    const long k = std::min<long>(std::max(0, f->get_id()), n - 1);
    return (int)(((k + 1) * (long)b) / n - (k * (long)b) / n);
}

/* (1.14.21): the bus tag of a flit's message; false when the flit carries none (a message no rule applies to) */
bool
BusArbiter::dramTag(flit* f, int& dir, int& grp, int& lane) const
{
    dir = 0; grp = 0; lane = 0;
    if (!f) return false;
    auto sm = std::dynamic_pointer_cast<SimpleMessage>(f->get_msg_ptr());
    if (!sm) return false;
    const uint32_t tag = sm->getBusTag();
    dir = (int)(tag & 3u);
    grp = (int)((tag >> 8) & 0xffu);
    lane = (int)((tag >> 16) & 0xffu);
    if (lane >= (int)m_lane.size()) lane = (int)m_lane.size() - 1;
    if (lane < 0) lane = 0;
    return dir == 1 || dir == 2;
}

/* (1.14.21): may the flit at the head of (inport, invc) go this cycle? Only the first flit of a data burst is held. */
bool
BusArbiter::dramGate(int inport, int invc)
{
    flit* f = getInputUnit(inport)->peekTopFlit(invc);
    if (!f) return true;
    int dir, grp, lane;
    if (!dramTag(f, dir, grp, lane)) return true;
    if (burstsStarted(f, m_rules.bursts) == 0) return true;   // (1.14.23): a flit inside a burst is not held
    const double nowAbs = (double)s_base + (double)curTick() * s_ratio;
    const int b = dir - 1;
    if (m_rules.rfc > 0 && m_rules.refi > m_rules.rfc) {   /* (1.14.24): the part's all-bank refresh, on the replay's clock (the
                                                            * batch's axis): no burst starts in a window, and a line's first
                                                            * burst waits when the line would run into the next one */
        const double R = (double)m_rules.refi * s_ratio, C = (double)m_rules.rfc * s_ratio;
        const double k = std::floor((nowAbs + 1e-6) / R), w = k * R;
        if (k >= 1.0 && nowAbs + 1e-6 < w + C) return false;
        const bool head = (f->get_type() == HEAD_ || f->get_type() == HEAD_TAIL_);
        const double line = (double)m_rules.bursts * (double)std::max(m_rules.gap[b][b], m_rules.occ) * s_ratio;
        if (head && nowAbs + line > w + R + 1e-6) return false;
    }
    const Lane& L = m_lane[(size_t)lane];
    if (!L.valid) return true;
    const int a = L.dir - 1;
    int need = std::max(m_rules.gap[a][b], m_rules.occ);   // (1.14.21): never inside the previous burst
    if (grp != L.grp && grp != 0 && L.grp != 0 && m_rules.swgap[a][b] > need) need = m_rules.swgap[a][b];
    return nowAbs + 1e-6 >= L.abs + (double)need * s_ratio;
}

/* (1.14.21): the flit is granted: the bus's counters, and for the first flit of a data burst its place in the lane */
void
BusArbiter::dramGrant(flit* f)
{
    m_cnt.flits++;
    int dir, grp, lane;
    const bool data = dramTag(f, dir, grp, lane);
    if (data) m_cnt.dataFlits++;
    const bool head = (f->get_type() == HEAD_ || f->get_type() == HEAD_TAIL_);
    if (!data) { if (head) m_cnt.reqCtrl++; return; }
    const int nb = burstsStarted(f, m_rules.bursts);   // (1.14.23): the line's bursts this flit starts (0: inside a burst)
    if (nb == 0) return;
    const Tick now = curTick();
    const int b = dir - 1;
    Lane& L = m_lane[(size_t)lane];
    const int own = std::max(m_rules.gap[b][b], m_rules.occ);
    m_cnt.slot += (uint64_t)own * (uint64_t)nb;
    m_laneSlot[lane & 7] += (uint64_t)own * (uint64_t)nb;
    if (L.valid) {
        const int a = L.dir - 1;
        const int dirNeed = std::max(m_rules.gap[a][b], m_rules.occ);
        if (a != b) {
            const uint64_t extra = dirNeed > own ? (uint64_t)(dirNeed - own) : 0;
            if (a == 0) m_cnt.turnRw += extra; else m_cnt.turnWr += extra;
        }
        if (grp != L.grp && grp != 0 && L.grp != 0) {
            const int sw = m_rules.swgap[a][b];
            const int base = dirNeed > own ? dirNeed : own;
            if (sw > base) m_cnt.turnRank += (uint64_t)(sw - base);
        }
    }
    if (head) { if (dir == 1) m_cnt.reqRd++; else m_cnt.reqWr++; }   // messages; the bursts are in slot
    static const bool trace = (std::getenv("PIMID_DEBUG_CHECKS") != nullptr);   // (1.14.21): debug-only: every data burst's grant
    if (trace) {
        static std::atomic<uint64_t> shown[8];
        if (shown[m_rules.level & 7].fetch_add(1) < 600000)
            std::fprintf(stderr, "BUSTRACE det L%d r%d lane%d gb%llu t%llu d%c g%d\n", m_rules.level, (int)get_id(), lane,
                         (unsigned long long)s_batch, (unsigned long long)now, dir == 1 ? 'R' : 'W', grp);
    }
    const auto st = f->get_stage();
    const uint64_t w = (now > st.second) ? (uint64_t)(now - st.second) : 0;
    m_cnt.wait += w; m_cnt.waitN++;
    if (w > m_cnt.maxWait) m_cnt.maxWait = w;
    L.valid = true; L.dir = dir; L.grp = grp; L.start = now;
    L.abs = (double)s_base + (double)now * s_ratio + (double)((nb - 1) * own) * s_ratio;   // (1.14.23): the last burst this flit starts
}

bool
BusArbiter::send_allowed(int inport, int invc, int outport, int outvc)
{
    if (m_rules.on && !dramGate(inport, invc)) return false;   // (1.14.21)
    int vnet = get_vnet(invc);
    bool has_outvc = (outvc != -1);
    bool has_credit = false;

    auto output_unit = getOutputUnit(outport);
    if (!has_outvc) {
        if (m_updown) {   // (1.12.259): a free VC of the class the hop needs
            int lo, hi;
            getClassRange(vnet, targetClass(inport, invc, outport), lo, hi);
            if (output_unit->has_free_vc_in_range(lo, hi)) {
                has_outvc = true;
                has_credit = true;
            }
        } else if (output_unit->has_free_vc(vnet)) {
            has_outvc = true;
            has_credit = true;
        }
    } else {
        has_credit = output_unit->has_credit(outvc);
    }

    if (!has_outvc || !has_credit)
        return false;

    // Protocol ordering check
    if (get_net_ptr()->isVNetOrdered(vnet)) {
        auto input_unit = getInputUnit(inport);
        Tick t_enqueue_time = input_unit->get_enqueue_time(invc);
        int vc_base = vnet * m_vc_per_vnet;
        for (int vc_offset = 0; vc_offset < m_vc_per_vnet; vc_offset++) {
            int temp_vc = vc_base + vc_offset;
            if (input_unit->need_stage(temp_vc, SA_, curTick()) &&
                (input_unit->get_outport(temp_vc) == outport) &&
                (input_unit->get_enqueue_time(temp_vc) < t_enqueue_time)) {
                return false;
            }
        }
    }

    return true;
}

int
BusArbiter::vc_allocate(int outport, int inport, int invc)
{
    int outvc;
    if (m_updown) {   // (1.12.259): from the class the hop needs (send_allowed found one free)
        int lo, hi;
        getClassRange(get_vnet(invc), targetClass(inport, invc, outport), lo, hi);
        outvc = getOutputUnit(outport)->select_free_vc_in_range(lo, hi);
    } else
        outvc = getOutputUnit(outport)->select_free_vc(get_vnet(invc));
    assert(outvc != -1);
    getInputUnit(inport)->grant_outvc(invc, outvc);
    return outvc;
}

int
BusArbiter::get_vnet(int invc)
{
    int vnet = invc / m_vc_per_vnet;
    assert(vnet < (int)get_num_vnets());
    return vnet;
}

void
BusArbiter::check_for_wakeup()
{
    Tick nextCycle = clockEdge(Cycles(1));

    if (alreadyScheduled(nextCycle))
        return;

    for (int i = 0; i < m_num_inports; i++) {
        for (int j = 0; j < m_num_vcs; j++) {
            if (getInputUnit(i)->need_stage(j, SA_, nextCycle)) {
                schedule_wakeup(Cycles(1));
                return;
            }
        }
    }
}

/* (1.12.259): the tree's up/down VC classes, as TreeRouter's: within a vnet the lower half of the VCs is the UP
 * class, the upper half the DOWN class (one shared class with one VC per vnet). */
bool
BusArbiter::isDownOutport(int outport) const
{
    PortDirection d = const_cast<BusArbiter*>(this)->getOutportDirection(outport);
    return d == "Down";
}

int
BusArbiter::vcClassOf(int vc) const
{
    int offset = vc % m_vc_per_vnet;
    int half = m_vc_per_vnet / 2;
    if (half <= 0) half = 1;
    return (offset < half) ? 0 : 1;
}

void
BusArbiter::getClassRange(int vnet, int vc_class, int &lo, int &hi) const
{
    int base = vnet * m_vc_per_vnet;
    int half = m_vc_per_vnet / 2;
    if (half <= 0) half = 1;
    if (m_vc_per_vnet <= 1) {
        lo = base;
        hi = base + m_vc_per_vnet;
        return;
    }
    if (vc_class == 0) {
        lo = base;
        hi = base + half;
    } else {
        lo = base + half;
        hi = base + m_vc_per_vnet;
    }
}

int
BusArbiter::targetClass(int inport, int invc, int outport) const
{
    if (isDownOutport(outport)) return 1;
    auto input_unit = const_cast<BusArbiter*>(this)->getInputUnit(inport);
    if (input_unit->get_direction() == "Local") return 0;
    return vcClassOf(invc);
}

void
BusArbiter::resetStats()
{
    Router::resetStats();
    m_arbiter_activity = 0;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5

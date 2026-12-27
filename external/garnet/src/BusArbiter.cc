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

    m_in_cap.assign(m_num_inports, 1);
    m_out_cap.assign(m_num_outports, 1);
    m_in_used.assign(m_num_inports, 0);
    m_out_used.assign(m_num_outports, 0);
    m_in_failed.assign(m_num_inports, 0);
    m_outport_is_down.assign(m_num_outports, 0);
    m_stalled_until.assign(m_num_inports, 0);
    m_wait_free_mask.assign(m_num_inports, ~0ULL);
    m_wait_credit_mask.assign(m_num_inports, ~0ULL);
    const size_t nwords = (size_t)((m_num_vcs + 63) / 64);
    m_blk_free_words.assign(m_num_inports, std::vector<uint64_t>(nwords, 0ULL));
    m_blk_cred_words.assign(m_num_inports, std::vector<uint64_t>(nwords, 0ULL));
    m_blk_dram_words[0].assign(m_num_inports, std::vector<uint64_t>(nwords, 0ULL));
    m_blk_dram_words[1].assign(m_num_inports, std::vector<uint64_t>(nwords, 0ULL));
    m_blk_dram_until[0].assign(m_num_inports, MaxTick);
    m_blk_dram_until[1].assign(m_num_inports, MaxTick);
    m_any_wide = false;
    m_all_wide = (m_num_inports > 0 && m_num_outports > 0);
    for (int i = 0; i < m_num_inports; i++) {
        m_in_cap[i] = getInputUnit(i)->inLink()->flitsPerCycle();
        if (m_in_cap[i] > 1) m_any_wide = true;
        else m_all_wide = false;
    }
    for (int o = 0; o < m_num_outports; o++) {
        m_out_cap[o] = getOutputUnit(o)->outLink()->flitsPerCycle();
        m_outport_is_down[o] = (getOutportDirection(o) == "Down") ? 1 : 0;
        if (m_out_cap[o] > 1) m_any_wide = true;
        else m_all_wide = false;
    }
}

void
BusArbiter::wakeup()
{
    DPRINTF(RubyNetwork, "BusArbiter %d woke up\n", get_id());
    assert(clockEdge() == curTick());
    m_gate_tested = 0;
    auto clearAllBlocks = [&]() {
        std::fill(m_stalled_until.begin(), m_stalled_until.end(), 0);
        for (int i = 0; i < m_num_inports; i++) {
            getInputUnit(i)->clearAllBlockedVcs();
            std::fill(m_blk_free_words[i].begin(), m_blk_free_words[i].end(), 0ULL);
            std::fill(m_blk_cred_words[i].begin(), m_blk_cred_words[i].end(), 0ULL);
            std::fill(m_blk_dram_words[0][i].begin(), m_blk_dram_words[0][i].end(), 0ULL);
            std::fill(m_blk_dram_words[1][i].begin(), m_blk_dram_words[1][i].end(), 0ULL);
            m_wait_free_mask[i] = 0;
            m_wait_credit_mask[i] = 0;
            m_blk_dram_until[0][i] = MaxTick;
            m_blk_dram_until[1][i] = MaxTick;
        }
    };
    if (m_rules.on) {   // (1.14.21): the network's clock restarts at each replay; the bursts of the last one are over
        if (curTick() < m_lastWake && s_batch == m_lastBatch) {
            for (auto& l : m_lane) l = Lane();   // a restart inside one batch (a probe): the bursts of the last are over
            if (m_rules.calendar || m_rules.path) for (auto& c : m_cal) c.clear();   // (1.14.27)
            clearAllBlocks();
        } else if ((m_rules.calendar || m_rules.path) && s_batch != m_lastBatch) {
            for (auto& c : m_cal) c.prune((double)s_base);   // (1.14.27): prune once per lane when the batch changes
            clearAllBlocks();
        }
        m_lastWake = curTick();
        m_lastBatch = s_batch;
    } else if (curTick() < m_lastWake) {
        clearAllBlocks();
        m_lastWake = curTick();
    } else {
        m_lastWake = curTick();
    }

    // 1. Process incoming flits at input units
    for (int i = 0; i < m_num_inports; i++) {
        auto iu = getInputUnit(i);
        if (iu->inLink()->isReady(curTick())) m_stalled_until[i] = 0;
        iu->wakeup();
    }

    // 2. Process incoming credits at output units
    uint64_t creditMask = 0;
    uint64_t freeMask = 0;
    const Tick wakeTick = curTick();
    for (int o = 0; o < m_num_outports; o++) {
        auto ou = getOutputUnit(o);
        ou->wakeup();
        const int bit = std::min(o, 63);
        if (ou->lastCreditTick() == wakeTick) creditMask |= (1ULL << bit);
        if (ou->takeFreed(wakeTick)) freeMask |= (1ULL << bit);
    }
    for (int i = 0; i < m_num_inports; i++) {
        auto iu = getInputUnit(i);
        if (!iu->hasBufferedFlits() &&
            (m_wait_free_mask[i] || m_wait_credit_mask[i] ||
             m_blk_dram_until[0][i] != MaxTick || m_blk_dram_until[1][i] != MaxTick)) {
            m_stalled_until[i] = 0;
            std::fill(m_blk_free_words[i].begin(), m_blk_free_words[i].end(), 0ULL);
            std::fill(m_blk_cred_words[i].begin(), m_blk_cred_words[i].end(), 0ULL);
            std::fill(m_blk_dram_words[0][i].begin(), m_blk_dram_words[0][i].end(), 0ULL);
            std::fill(m_blk_dram_words[1][i].begin(), m_blk_dram_words[1][i].end(), 0ULL);
            m_wait_free_mask[i] = 0;
            m_wait_credit_mask[i] = 0;
            m_blk_dram_until[0][i] = MaxTick;
            m_blk_dram_until[1][i] = MaxTick;
            continue;
        }
        if (freeMask & m_wait_free_mask[i]) {
            m_stalled_until[i] = 0;
            iu->unblockWords(m_blk_free_words[i]);
            std::fill(m_blk_free_words[i].begin(), m_blk_free_words[i].end(), 0ULL);
            m_wait_free_mask[i] = 0;
        }
        if (creditMask & m_wait_credit_mask[i]) {
            m_stalled_until[i] = 0;
            iu->unblockWords(m_blk_cred_words[i]);
            std::fill(m_blk_cred_words[i].begin(), m_blk_cred_words[i].end(), 0ULL);
            m_wait_credit_mask[i] = 0;
        }
        for (int b = 0; b < 2; ++b) {
            if (wakeTick >= m_blk_dram_until[b][i]) {
                m_stalled_until[i] = 0;
                iu->unblockWords(m_blk_dram_words[b][i]);
                std::fill(m_blk_dram_words[b][i].begin(), m_blk_dram_words[b][i].end(), 0ULL);
                m_blk_dram_until[b][i] = MaxTick;
            }
        }
    }

    // 3. Bus arbitration (replaces crossbar SwitchAllocator)
    const bool wideActive = m_rules.on ? m_any_wide : m_all_wide;
    if (!wideActive) {
        m_in_round1 = true;
        arbitrate_inports();    // SA-I: each input picks a VC
        arbitrate_bus();        // SA-II: single global grant

        // Clear request state for next cycle
        std::fill(m_port_requests.begin(), m_port_requests.end(), -1);
        std::fill(m_vc_winners.begin(), m_vc_winners.end(), -1);
    } else {
        std::fill(m_in_used.begin(), m_in_used.end(), 0);
        std::fill(m_out_used.begin(), m_out_used.end(), 0);
        std::fill(m_in_failed.begin(), m_in_failed.end(), 0);
        m_burst_used = false;
        m_bus_used = 0;
        m_in_round1 = true;
        for (;;) {
            m_round_granted = false;
            arbitrate_inports();
            arbitrate_bus();
            std::fill(m_port_requests.begin(), m_port_requests.end(), -1);
            std::fill(m_vc_winners.begin(), m_vc_winners.end(), -1);
            m_in_round1 = false;   // under the DRAM rules the first round is the arbitration without wide ports; the others add only what a wide port passes beyond it
            if (!m_round_granted) break;
        }
    }

    static const bool s_idle = (std::getenv("PIMID_DEBUG_CHECKS") != nullptr);   // debug only: what the bus's cycles went to
    if (s_idle && m_rules.on) {
        const Tick now = curTick();
        if (m_idleLast && now > m_idleLast) m_cnt.idle[m_idleState] += (uint64_t)(now - m_idleLast - 1);
        int st = 6;
        if (m_idleSent) st = 0;
        else {
            bool fr = false, cr = false, rule = false, any = false;
            for (int i = 0; i < m_num_inports; i++) {
                if (!getInputUnit(i)->hasBufferedFlits()) continue;
                any = true; fr = fr || m_wait_free_mask[i] != 0; cr = cr || m_wait_credit_mask[i] != 0;
                rule = rule || m_blk_dram_until[0][i] != MaxTick || m_blk_dram_until[1][i] != MaxTick;
            }
            st = rule ? ((fr || cr) ? 2 : 1) : fr ? 3 : cr ? 4 : any ? 5 : 6;
        }
        m_cnt.idle[st]++; m_idleState = (st == 0) ? 6 : st; m_idleLast = now; m_idleSent = false;
    }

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

bool
BusArbiter::startsBurst(flit* f) const
{
    int d_, g_, l_;
    return dramTag(f, d_, g_, l_) && burstsStarted(f, m_rules.bursts) > 0;
}

void
BusArbiter::arbitrate_inports()
{
    const bool wideActive = m_rules.on ? m_any_wide : m_all_wide;
    const Tick now = curTick();
    for (int inport = 0; inport < m_num_inports; inport++) {
        if (wideActive && (m_in_failed[inport] || m_in_used[inport] >= m_in_cap[inport])) continue;
        if (now < m_stalled_until[inport]) {
            if (wideActive) m_in_failed[inport] = 1;
            continue;
        }
        auto input_unit = getInputUnit(inport);
        if (!input_unit->hasBufferedFlits()) {
            if (wideActive) m_in_failed[inport] = 1;
            continue;
        }
        const int rr_invc = m_round_robin_invc[inport];
        const bool ranDataFirst = m_rules.on && m_rules.dataFirst && (!wideActive || !m_burst_used);
        int firstOtherOp = -1;
        int firstOtherVc = -1;
        bool won = false;
        uint64_t wonTick = 0;   // (1.14.34)
        Tick minFuture = MaxTick;
        m_dram_until = std::min(m_blk_dram_until[0][inport], m_blk_dram_until[1][inport]);
        m_cur_wait_free = m_wait_free_mask[inport];
        m_cur_wait_credit = m_wait_credit_mask[inport];

        input_unit->forEachNonEmptyVcFrom(rr_invc, [&](int invc) -> bool {
            if (!input_unit->need_stage(invc, SA_, now)) {
                if (m_in_round1) {
                    flit* pf = input_unit->peekTopFlit(invc);
                    if (pf) {
                        Tick ft = std::max(pf->get_time(), pf->get_stage().second);
                        if (ft > now && ft < minFuture) minFuture = ft;
                    }
                }
                return false;
            }
            const int outport = input_unit->get_outport(invc);
            if (wideActive) {
                if (m_out_used[outport] >= m_out_cap[outport]) return false;
                if (m_rules.on && !m_in_round1 && m_in_cap[inport] <= 1 && m_out_cap[outport] <= 1) return false;
                if (!m_rules.on && m_bus_used >= std::min(m_in_cap[inport], m_out_cap[outport])) return false;
                if (m_rules.on && m_burst_used && startsBurst(input_unit->peekTopFlit(invc))) return false;
            }
            const int outvc = input_unit->get_outvc(invc);
            m_cur_fail_reason = 0;
            if (!send_allowed(inport, invc, outport, outvc)) {
                if (m_in_round1 && m_cur_fail_reason != 0) {
                    const uint64_t bit = 1ULL << (invc & 63);
                    const size_t w = (size_t)(invc >> 6);
                    input_unit->blockVc(invc);
                    if (m_cur_fail_reason == 1) m_blk_free_words[inport][w] |= bit;
                    else if (m_cur_fail_reason == 2) m_blk_cred_words[inport][w] |= bit;
                    else if (m_cur_fail_reason == 3) {
                        const int db = m_last_gate_dir & 1;
                        m_blk_dram_words[db][inport][w] |= bit;
                        if (m_last_gate_until < m_blk_dram_until[db][inport]) {
                            m_blk_dram_until[db][inport] = m_last_gate_until;
                        }
                    }
                }
                return false;
            }

            if (m_rules.path) {
                /* (1.14.34): booked flits that are due go in the order of the latest tick they can take: a line's head flit is
                 * as urgent as the data behind it. Served in turn, a head whose data was due next waited for the heads of lines
                 * booked much later, and its data crossed the bus out of plan. */
                uint64_t u = 0;
                if (bookedUrgency(input_unit->peekTopFlit(invc), u) && u <= (uint64_t)now) {
                    if (!won || u < wonTick) {
                        m_port_requests[inport] = outport;
                        m_vc_winners[inport] = invc;
                        wonTick = u;
                        won = true;
                    }
                    return false;
                }
                if (won) return false;
            }
            if (ranDataFirst) {
                if (startsBurst(input_unit->peekTopFlit(invc))) {
                    m_port_requests[inport] = outport;
                    m_vc_winners[inport] = invc;
                    won = true;
                    wonTick = UINT64_MAX;   // path: a booked flit that is due replaces it
                    return !m_rules.path;
                }
                if (firstOtherVc == -1) {
                    firstOtherOp = outport;
                    firstOtherVc = invc;
                }
                return false;
            } else {
                m_port_requests[inport] = outport;
                m_vc_winners[inport] = invc;
                won = true;
                wonTick = UINT64_MAX;
                return !m_rules.path;
            }
        }, true);

        if (!won) {
            if (firstOtherVc != -1) {
                m_port_requests[inport] = firstOtherOp;
                m_vc_winners[inport] = firstOtherVc;
                if (m_in_round1) {
                    m_wait_free_mask[inport] = m_cur_wait_free;
                    m_wait_credit_mask[inport] = m_cur_wait_credit;
                }
            } else {
                if (wideActive) m_in_failed[inport] = 1;
                if (m_in_round1) {
                    m_stalled_until[inport] = std::min(minFuture, m_dram_until);
                    m_wait_free_mask[inport] = m_cur_wait_free;
                    m_wait_credit_mask[inport] = m_cur_wait_credit;
                }
            }
        } else if (m_in_round1) {
            m_wait_free_mask[inport] = m_cur_wait_free;
            m_wait_credit_mask[inport] = m_cur_wait_credit;
        }
    }
}

static thread_local int s_dbgIn = 0, s_dbgVc = 0;   // the granted port and VC, for the debug trace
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
    const bool wideActive = m_rules.on ? m_any_wide : m_all_wide;
    const bool more = wideActive && !(m_rules.on && m_in_round1);
    int winner = -1;
    const bool byAge = g_busLeastRecent;   // (1.14.27)
    if (byAge && (int)m_bus_order.size() != m_num_inports) { m_bus_order.resize((size_t)m_num_inports); for (int i = 0; i < m_num_inports; i++) m_bus_order[(size_t)i] = i; }
    /* (1.14.25, noc.det_bus_data_first) a flit that starts no data burst (a control message, a line's head flit before its
     * bursts) does not take the bus's cycle: one burst-starting flit per cycle, the other flits on outports still free.
     * false: one flit of any kind per cycle, as 1.14.24 */
    const bool multi = m_rules.on && m_rules.dataFirst && !more;
    bool busUsed = false;
    thread_local std::vector<char> outUsed;
    if (multi) outUsed.assign((size_t)m_num_outports, 0);

    m_urgent.clear();   // (1.14.34): path: the requests that are due first, the most urgent before the others; then the rest in turn
    if (m_rules.path) {
        for (int iter = 0; iter < m_num_inports; iter++) {
            const int ip = byAge ? m_bus_order[(size_t)iter] : (m_bus_rr + iter) % m_num_inports;
            uint64_t u = 0;
            if (m_port_requests[ip] >= 0 && bookedUrgency(getInputUnit(ip)->peekTopFlit(m_vc_winners[ip]), u) && u <= (uint64_t)curTick())
                m_urgent.emplace_back(u, ip);
        }
        std::stable_sort(m_urgent.begin(), m_urgent.end(),
                         [](const std::pair<uint64_t, int>& a, const std::pair<uint64_t, int>& b) { return a.first < b.first; });
    }
    const int nUrgent = (int)m_urgent.size();

    for (int iter = 0; iter < nUrgent + m_num_inports; iter++) {
        int inport = iter < nUrgent ? m_urgent[(size_t)iter].second
                   : byAge ? m_bus_order[(size_t)(iter - nUrgent)] : (m_bus_rr + iter - nUrgent) % m_num_inports;
        if (iter >= nUrgent && nUrgent > 0) {
            bool seen = false;
            for (const auto& x : m_urgent) seen = seen || x.second == inport;
            if (seen) continue;
        }

        if (m_port_requests[inport] < 0)
            continue;  // no request from this input

        int outport = m_port_requests[inport];
        int invc = m_vc_winners[inport];
        bool onBus = true;
        const bool sb = wideActive && m_rules.on && startsBurst(getInputUnit(inport)->peekTopFlit(invc));
        if (more) {
            if (m_in_used[inport] >= m_in_cap[inport] || m_out_used[outport] >= m_out_cap[outport]) continue;
            if (m_rules.on) {
                if (sb && m_burst_used) continue;
            } else {
                if (m_bus_used >= std::min(m_in_cap[inport], m_out_cap[outport])) continue;
            }
        } else if (multi) {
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
            if (more) {
                if (m_updown) {
                    int lo, hi;
                    getClassRange(get_vnet(invc), targetClass(inport, invc, outport), lo, hi);
                    outvc = output_unit->select_free_vc_in_range(lo, hi);
                } else {
                    outvc = output_unit->select_free_vc(get_vnet(invc));
                }
                if (outvc == -1) continue;
                input_unit->grant_outvc(invc, outvc);
            } else {
                outvc = vc_allocate(outport, inport, invc);
            }
        }

        if (m_updown || more) m_round_robin_invc[inport] = (invc + 1) % m_num_vcs;   // (1.12.259): as the tree's routers
        // Remove flit from input VC
        flit *t_flit = input_unit->getTopFlit(invc);

        DPRINTF(RubyNetwork, "BusArbiter %d granted bus to inport %d "
                             "(invc %d) -> outport %d (outvc %d) flit %s "
                             "at cycle %lld\n",
                get_id(), inport, invc, outport, outvc,
                *t_flit, curCycle());

        s_dbgIn = inport; s_dbgVc = invc;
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
            input_unit->packetLeft(invc, curTick());
            output_unit->tailSent(outvc);
            input_unit->increment_credit(invc, true, curTick());
        } else {
            input_unit->increment_credit(invc, false, curTick());
        }

        if (wideActive) {
            m_in_used[inport]++;
            m_out_used[outport]++;
            m_round_granted = true;
            m_port_requests[inport] = -1;
            if (sb) m_burst_used = true;
        }
        if (more) {
            if (!m_rules.on) m_bus_used++;
            if (sb || !m_rules.on) winner = inport;
            continue;
        }
        if (multi) { outUsed[(size_t)outport] = 1; if (onBus) { busUsed = true; winner = inport; } continue; }
        winner = inport;
        break;  // BUS: only one grant per cycle
    }

    // Advance round-robin pointer past the winner
    if (winner >= 0) {
        m_bus_rr = (winner + 1) % m_num_inports;
    }
    if (byAge) {   // (1.14.27): the port just served goes to the end; the others keep their order
        if (winner >= 0) { auto it = std::find(m_bus_order.begin(), m_bus_order.end(), winner); std::rotate(it, it + 1, m_bus_order.end()); }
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

/* (1.14.27): the flit starts the first burst of its line */
static bool
startsLine(flit* f, int b)
{
    if (burstsStarted(f, b) == 0) return false;
    if (b <= 1) return true;
    const long n = std::max(1, f->get_size());
    const long k = std::min<long>(std::max(0, f->get_id()), n - 1);
    return (k * (long)b) / n == 0;
}

/* (1.14.27): the flit starts the last burst of its line */
static bool
endsLine(flit* f, int b)
{
    if (burstsStarted(f, b) == 0) return false;
    if (b <= 1) return true;
    const long n = std::max(1, f->get_size());
    const long k = std::min<long>(std::max(0, f->get_id()), n - 1);
    return ((k + 1) * (long)b) / n == (long)b;
}

/* (1.14.27, noc.bus_starve_clocks): is a line of this direction held back for the other, which is critical? at: when to look again.
 * The rule is a DDR controller's (docs/network.md, "Turns"): a queue that has waited so long goes critical and is then served for a run of lines. */
bool
BusArbiter::turnHold(int dir, int lane, double nowAbs, double& at)
{
    Turn& t = m_turn[(size_t)lane];
    if (t.dir == 0) return false;
    if (t.dir == dir) {   // its own direction: the run has its lines; those under way go first
        if (!t.crit || t.run < m_rules.runLines) return false;
        if (nowAbs > t.at + 1.5 * s_ratio) { t = Turn(); return false; }
        at = std::max(t.at, nowAbs);
        return true;
    }
    if (!t.crit) {
        if (nowAbs + 1e-6 < t.since + (double)m_rules.starve * s_ratio) return false;
        t.crit = true; t.run = 0; t.at = std::max(t.at, nowAbs);
        m_cnt.turnCrit++;
    }
    if (nowAbs > t.at + 1.5 * s_ratio) { t = Turn(); m_cnt.turnDry++; return false; }   // the bus was free for it and none of its lines went
    at = std::max(t.at, nowAbs);
    return true;
}

/* a line of this direction could go but for the bus's last burst, which was of the other */
void
BusArbiter::turnWait(int dir, int lane, double nowAbs)
{
    const Lane& L = m_lane[(size_t)lane];
    if (!L.valid || L.dir == dir) return;
    Turn& t = m_turn[(size_t)lane];
    if (t.dir != 0 && t.dir != dir) return;   // the first claim stands until its direction is served
    if (t.dir == 0) { t = Turn(); t.dir = dir; t.since = nowAbs; }
    t.at = std::max(nowAbs, L.abs + (double)std::max(m_rules.gap[L.dir - 1][dir - 1], m_rules.occ) * s_ratio);
}

/* (1.14.21): the bus tag of a flit's message; false when the flit carries none (a message no rule applies to) */
bool
BusArbiter::dramTag(flit* f, int& dir, int& grp, int& lane) const
{
    dir = 0; grp = 0; lane = 0;
    if (!f) return false;
    const MsgPtr& mp = f->get_msg_ptr();
    if (!mp) return false;
    const uint32_t tag = mp->getBusTag();
    dir = (int)(tag & 3u);
    grp = (int)((tag >> 8) & 0xffu);
    lane = (int)((tag >> 16) & 0xffu);
    if (lane >= (int)m_lane.size()) lane = (int)m_lane.size() - 1;
    if (lane < 0) lane = 0;
    return dir == 1 || dir == 2;
}

/* (1.14.27): the booked crossing tick for this flit on this bus in path mode; false if unbooked */
bool
BusArbiter::dramBookedTick(flit* f, uint64_t& booked) const
{
    booked = 0;
    if (!m_rules.path || !f) return false;
    const MsgPtr& mp = f->get_msg_ptr();
    if (!mp || !mp->hasBusSchedule()) return false;
    const auto* sm = dynamic_cast<const SimpleMessage*>(mp.get());
    if (!sm) return false;
    const auto& sched = sm->getBusSchedule();
    if (!sched) return false;
    const auto* ticks = sched->forRouter(m_id);
    if (!ticks) return false;
    const int fid = f->get_id();
    if (fid < 0 || (size_t)fid >= ticks->size()) return false;
    booked = (*ticks)[(size_t)fid];
    return true;
}

bool
BusArbiter::bookedUrgency(flit* f, uint64_t& tick) const
{
    if (!f) return false;
    const MsgPtr& mp = f->get_msg_ptr();
    if (!mp || !mp->hasBusSchedule()) return false;
    const auto* sm = dynamic_cast<const SimpleMessage*>(mp.get());
    const auto* h = sm && sm->getBusSchedule() ? sm->getBusSchedule()->hopAt(m_id) : nullptr;
    const int fid = f->get_id();
    if (!h || fid < 0 || (size_t)fid >= h->latest.size()) return false;
    tick = h->latest[(size_t)fid];
    return true;
}

/* (1.14.21): may the flit at the head of (inport, invc) go this cycle? Only the first flit of a data burst is held. */
bool
BusArbiter::dramGate(int inport, int invc)
{
    flit* f = getInputUnit(inport)->peekTopFlit(invc);
    if (!f) return true;
    int dir, grp, lane;
    if (!dramTag(f, dir, grp, lane)) return true;
    m_last_gate_until = MaxTick;
    m_last_gate_dir = dir - 1;
    uint64_t booked = 0;
    if (m_rules.path && dramBookedTick(f, booked)) {   // (1.14.27): booked flit crosses at or after its booked tick; does not consult the calendar
        if ((uint64_t)curTick() >= booked) return true;
        m_last_gate_until = (Tick)booked;
        if ((Tick)booked < m_dram_until) m_dram_until = (Tick)booked;
        return false;
    }
    const int nb = burstsStarted(f, m_rules.bursts);
    if (nb == 0) return true;   // (1.14.23): a flit inside a burst is not held
    /* (1.14.27): every burst of a line can wait for the turn (one of the other direction may go between two of them); only the start of a line is held back for it */
    const bool bound = m_rules.starve > 0;
    if (bound) {
        const double t = (double)s_base + (double)curTick() * s_ratio; double at = t;
        Turn& c = m_turn[(size_t)lane];
        if (c.crit && m_rules.rfc > 0 && m_rules.refi > m_rules.rfc) {   // a refresh is not a free bus: the critical direction's time starts after it
            const double R = (double)m_rules.refi * s_ratio, C = (double)m_rules.rfc * s_ratio, k = std::floor((t + 1e-6) / R);
            const double line = (double)m_rules.bursts * (double)std::max(std::max(m_rules.gap[0][0], m_rules.gap[1][1]), m_rules.occ) * s_ratio;
            if (k >= 1.0 && t + 1e-6 < k * R + C) c.at = std::max(c.at, k * R + C);
            else if (t + line > (k + 1.0) * R + 1e-6) c.at = std::max(c.at, (k + 1.0) * R + C);
        }
        if ((c.dir != dir || startsLine(f, m_rules.bursts)) && turnHold(dir, lane, t, at)) {
            Tick ut = curTick() + 1;
            if (s_ratio > 0.0) { const double dt = std::floor((at - 1e-6 - (double)s_base) / s_ratio); if (dt > (double)ut) ut = (Tick)dt; }
            m_last_gate_until = ut;
            if (ut < m_dram_until) m_dram_until = ut;
            return false;
        }
    }
    const bool head = (f->get_type() == HEAD_ || f->get_type() == HEAD_TAIL_);
    const bool canCache = (nb == 1 && grp >= 0 && grp < 4 && lane < 4);
    int ckey = 0;
    if (canCache) {
        ckey = ((dir - 1) << 5) | (grp << 3) | (lane << 1) | (head ? 1 : 0);
        if ((m_gate_tested >> ckey) & 1ULL) {
            bool ok = ((m_gate_allow >> ckey) & 1ULL) != 0;
            if (!ok && bound) turnWait(dir, lane, (double)s_base + (double)curTick() * s_ratio);
            if (!ok) {
                m_last_gate_until = m_gate_until[ckey];
                if (m_gate_until[ckey] < m_dram_until) m_dram_until = m_gate_until[ckey];
            }
            return ok;
        }
    }
    auto storeGate = [&](bool res, Tick untilTick) -> bool {
        if (!res) {
            m_last_gate_until = untilTick;
            if (untilTick < m_dram_until) m_dram_until = untilTick;
        }
        if (canCache) {
            m_gate_tested |= (1ULL << ckey);
            if (res) m_gate_allow |= (1ULL << ckey);
            else {
                m_gate_allow &= ~(1ULL << ckey);
                m_gate_until[ckey] = untilTick;
            }
        }
        return res;
    };
    const double nowAbs = (double)s_base + (double)curTick() * s_ratio;
    const int b = dir - 1;
    const Tick curPlus1 = curTick() + 1;
    if (m_rules.rfc > 0 && m_rules.refi > m_rules.rfc) {   /* (1.14.24): the part's all-bank refresh, on the replay's clock (the
                                                            * batch's axis): no burst starts in a window, and a line's first
                                                            * burst waits when the line would run into the next one.
                                                            * (1.14.27) So does each later burst when it would itself: one that
                                                            * started just before the window ran into it, one burst per interval
                                                            * more than the bus can carry */
        const double R = (double)m_rules.refi * s_ratio, C = (double)m_rules.rfc * s_ratio;
        const double k = std::floor((nowAbs + 1e-6) / R), w = k * R;
        if (k >= 1.0 && nowAbs + 1e-6 < w + C) return storeGate(false, curPlus1);
        const double span = head ? (double)m_rules.bursts * (double)std::max(m_rules.gap[b][b], m_rules.occ) * s_ratio : (double)m_rules.occ * s_ratio;
        if (nowAbs + span > w + R + 1e-6) return storeGate(false, curPlus1);
    }
    if (m_rules.calendar || m_rules.path) {   // (1.14.27): lane calendar on the simulated axis (unbooked data in path mode uses calendar)
        const double own = (double)std::max(m_rules.gap[b][b], m_rules.occ) * s_ratio;
        bool ok = m_cal[(size_t)lane].fits(nowAbs, nb, own, dir, grp, m_rules, s_ratio);
        if (!ok && bound) turnWait(dir, lane, nowAbs);
        Tick ut = ok ? MaxTick : (Tick)m_cal[(size_t)lane].nextBlockedUntilTick(curTick(), nowAbs, s_base, dir, grp, m_rules, s_ratio);
        return storeGate(ok, ut);
    }
    const Lane& L = m_lane[(size_t)lane];
    if (!L.valid) return storeGate(true, MaxTick);
    const int a = L.dir - 1;
    int need = std::max(m_rules.gap[a][b], m_rules.occ);   // (1.14.21): never inside the previous burst
    if (grp != L.grp && grp != 0 && L.grp != 0 && m_rules.swgap[a][b] > need) need = m_rules.swgap[a][b];
    const double target = L.abs + (double)need * s_ratio;
    if (nowAbs + 1e-6 >= target) return storeGate(true, MaxTick);
    if (bound) turnWait(dir, lane, nowAbs);
    Tick ut = curPlus1;
    if (s_ratio > 0.0) {
        double dt = std::floor((target - 1e-6 - (double)s_base) / s_ratio);
        if (dt > (double)curTick()) ut = (Tick)dt;
    }
    return storeGate(false, ut);
}

/* (1.14.21): the flit is granted: the bus's counters, and for the first flit of a data burst its place in the lane */
void
BusArbiter::dramGrant(flit* f)
{
    m_cnt.flits++;
    int dir, grp, lane;
    const bool data = dramTag(f, dir, grp, lane);
    if (data) { m_cnt.dataFlits++; m_idleSent = true; }
    const bool head = (f->get_type() == HEAD_ || f->get_type() == HEAD_TAIL_);
    if (!data) { if (head) m_cnt.reqCtrl++; return; }
    uint64_t booked = 0;
    const bool hasBooked = m_rules.path && dramBookedTick(f, booked);
    const Tick now = curTick();
    const int nb = burstsStarted(f, m_rules.bursts);   // (1.14.23): the line's bursts this flit starts (0: inside a burst)
    if (nb == 0) return;
    if (hasBooked) {   // (1.14.27): lateness histogram (fabric ticks), (1.14.34) of the flits that start a data burst only: a head flit without one holds no slot
        const uint64_t late = ((uint64_t)now > booked) ? ((uint64_t)now - booked) : 0;
        if (late == 0) m_cnt.late0++;
        else if (late == 1) m_cnt.late1++;
        else if (late == 2) m_cnt.late2++;
        else if (late <= 8) m_cnt.late3_8++;
        else m_cnt.lateGt8++;
        if (late > m_cnt.maxLate) m_cnt.maxLate = late;
    }
    m_gate_tested = 0;
    if (m_rules.starve > 0) {   // (1.14.27): a claim is served once a line of its direction has gone whole; a critical one keeps the bus for its run
        Turn& t = m_turn[(size_t)lane];
        if (t.dir == dir) {
            const double at = (double)s_base + (double)now * s_ratio;
            if (startsLine(f, m_rules.bursts)) {
                if (t.run == 0 && s_ratio > 0.0) m_cnt.turnWaited = std::max(m_cnt.turnWaited, (uint64_t)std::max(0.0, (at - t.since) / s_ratio));
                t.run++; t.open++;
                if (t.crit && (uint64_t)t.run > m_cnt.turnRun) m_cnt.turnRun = (uint64_t)t.run;
            }
            t.at = at + (double)std::max(m_rules.gap[dir - 1][dir - 1], m_rules.occ) * s_ratio;
            if (endsLine(f, m_rules.bursts)) { if (t.open > 0) t.open--; if (!t.crit || (t.run >= m_rules.runLines && t.open == 0)) t = Turn(); }
        }
    }
    const double nowAbs = (double)s_base + (double)now * s_ratio;
    const int b = dir - 1;
    Lane& L = m_lane[(size_t)lane];
    const int own = std::max(m_rules.gap[b][b], m_rules.occ);
    m_cnt.slot += (uint64_t)own * (uint64_t)nb;
    m_laneSlot[lane & 7] += (uint64_t)own * (uint64_t)nb;
    bool prevValid = L.valid;
    int prevDir = L.dir, prevGrp = L.grp;
    if (!hasBooked && (m_rules.calendar || m_rules.path)) {   // (1.14.27): turnaround counters use the calendar predecessor
        const auto* p = m_cal[(size_t)lane].predecessor(nowAbs);
        prevValid = (p != nullptr);
        if (p) { prevDir = p->dir; prevGrp = p->grp; }
    }
    if (prevValid) {
        const int a = prevDir - 1;
        const int dirNeed = std::max(m_rules.gap[a][b], m_rules.occ);
        if (a != b) {
            const uint64_t extra = dirNeed > own ? (uint64_t)(dirNeed - own) : 0;
            if (a == 0) m_cnt.turnRw += extra; else m_cnt.turnWr += extra;
        }
        if (grp != prevGrp && grp != 0 && prevGrp != 0) {
            const int sw = m_rules.swgap[a][b];
            const int base = dirNeed > own ? dirNeed : own;
            if (sw > base) m_cnt.turnRank += (uint64_t)(sw - base);
        }
    }
    if (head) { if (dir == 1) m_cnt.reqRd++; else m_cnt.reqWr++; }   // messages; the bursts are in slot
    static const bool trace = (std::getenv("PIMID_DEBUG_CHECKS") != nullptr);   // (1.14.21): debug-only: every data burst's grant
    if (trace) {
        static std::atomic<uint64_t> shown[8];
        if (shown[m_rules.level & 7].fetch_add(1) < 600000) {
            if (hasBooked) {
                std::fprintf(stderr, "BUSTRACE det L%d r%d lane%d gb%llu t%llu d%c g%d b%llu\n", m_rules.level, (int)get_id(), lane,
                             (unsigned long long)s_batch, (unsigned long long)now, dir == 1 ? 'R' : 'W', grp,
                             (unsigned long long)booked);
            } else {
                std::fprintf(stderr, "BUSTRACE det L%d r%d lane%d gb%llu t%llu d%c g%d in%d vc%d w%llu k%d S%d D%d c%d,%d,%d n%d a%.1f\n", m_rules.level, (int)get_id(), lane,
                             (unsigned long long)s_batch, (unsigned long long)now, dir == 1 ? 'R' : 'W', grp, s_dbgIn, s_dbgVc,
                             (unsigned long long)((now > f->get_stage().second) ? now - f->get_stage().second : 0), f->get_id(), (int)f->get_route().src_ni, (int)f->get_route().dest_ni,
                             m_turn[(size_t)lane].dir, (int)m_turn[(size_t)lane].crit, m_turn[(size_t)lane].run, nb, s_ratio > 0.0 ? nowAbs / s_ratio : nowAbs);
            }
        }
    }
    const auto st = f->get_stage();
    const uint64_t w = (now > st.second) ? (uint64_t)(now - st.second) : 0;
    m_cnt.wait += w; m_cnt.waitN++;
    if (w > m_cnt.maxWait) m_cnt.maxWait = w;
    if (!hasBooked && (m_rules.calendar || m_rules.path) && !m_cal[(size_t)lane].book(nowAbs, nb, (double)own * s_ratio, dir, grp)) {   // (1.14.27): never refused after dramGate; say so if it is
        static std::atomic<uint64_t> lost{0};
        if (lost.fetch_add(1) < 10)
            std::fprintf(stderr, "[noc] WARNING: bus lane calendar refused a granted burst (L%d r%d lane%d at %.3f)\n", m_rules.level, (int)get_id(), lane, nowAbs);
    }
    L.valid = true; L.dir = dir; L.grp = grp; L.start = now;
    L.abs = nowAbs + (double)((nb - 1) * own) * s_ratio;   // (1.14.23): the last burst this flit starts
}

bool
BusArbiter::send_allowed(int inport, int invc, int outport, int outvc)
{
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

    if (!has_outvc || !has_credit) {
        const uint64_t bit = 1ULL << std::min(outport, 63);
        if (!has_outvc) { m_cur_wait_free |= bit; m_cur_fail_reason = 1; }
        else { m_cur_wait_credit |= bit; m_cur_fail_reason = 2; }
        return false;
    }

    if (m_rules.on && !dramGate(inport, invc)) {
        m_cur_fail_reason = 3;
        return false;   // (1.14.21)
    }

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
        auto iu = getInputUnit(i);
        if (!iu->hasBufferedFlits()) continue;
        bool wakeupNeeded = false;
        iu->forEachNonEmptyVcFrom(0, [&](int j) -> bool {
            if (iu->need_stage(j, SA_, nextCycle)) {
                wakeupNeeded = true;
                return true;
            }
            return false;
        });
        if (wakeupNeeded) {
            schedule_wakeup(Cycles(1));
            return;
        }
    }
}

/* (1.12.259): the tree's up/down VC classes, as TreeRouter's: within a vnet the lower half of the VCs is the UP
 * class, the upper half the DOWN class (one shared class with one VC per vnet). */
bool
BusArbiter::isDownOutport(int outport) const
{
    if ((size_t)outport < m_outport_is_down.size())
        return m_outport_is_down[outport] != 0;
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

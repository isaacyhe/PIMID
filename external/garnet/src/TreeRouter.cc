/*
 * TreeRouter -- up/down deadlock-free router for a CUSTOM DRAM tree.
 * See TreeRouter.hh for the full rationale.
 */

#include "TreeRouter.hh"

#include <algorithm>
#include <utility>

#include "gem5_compat/debug/RubyNetwork.hh"
#include "InputUnit.hh"
#include "gem5_compat/mem/ruby/slicc_interface/Message.hh"
#include "OutputUnit.hh"

namespace gem5 {
namespace ruby {
namespace garnet {

TreeRouter::TreeRouter(const Params &p)
    : Router(p),
      m_num_inports(0),
      m_num_outports(0),
      m_num_vcs(p.vcs_per_vnet * p.virt_nets),
      m_vc_per_vnet(p.vcs_per_vnet),
      m_input_arbiter_activity(0),
      m_output_arbiter_activity(0)
{
}

void
TreeRouter::init()
{
    Router::init();

    m_num_inports = get_num_inports();
    m_num_outports = get_num_outports();

    m_round_robin_invc.resize(m_num_inports, 0);
    m_round_robin_inport.resize(m_num_outports, 0);
    m_port_requests.resize(m_num_inports, -1);
    m_vc_winners.resize(m_num_inports, -1);

    m_in_cap.assign(m_num_inports, 1);
    m_out_cap.assign(m_num_outports, 1);
    m_in_used.assign(m_num_inports, 0);
    m_out_used.assign(m_num_outports, 0);
    m_in_failed.assign(m_num_inports, 0);
    m_outport_is_down.assign(m_num_outports, 0);
    const size_t nwords = (size_t)((m_num_vcs + 63) / 64);
    m_wait_free_mask.assign(m_num_inports, 0);
    m_wait_credit_mask.assign(m_num_inports, 0);
    m_blk_free_words.assign(m_num_inports, std::vector<uint64_t>(nwords, 0ULL));
    m_blk_cred_words.assign(m_num_inports, std::vector<uint64_t>(nwords, 0ULL));
    m_any_wide = false;
    for (int i = 0; i < m_num_inports; i++) {
        m_in_cap[i] = getInputUnit(i)->inLink()->flitsPerCycle();
        if (m_in_cap[i] > 1) m_any_wide = true;
    }
    for (int o = 0; o < m_num_outports; o++) {
        m_out_cap[o] = getOutputUnit(o)->outLink()->flitsPerCycle();
        m_outport_is_down[o] = (getOutportDirection(o) == "Down") ? 1 : 0;
        if (m_out_cap[o] > 1) m_any_wide = true;
    }
}

void
TreeRouter::wakeup()
{
    DPRINTF(RubyNetwork, "TreeRouter %d woke up\n", get_id());
    assert(clockEdge() == curTick());

    /* On-demand wakeup body. A router blocked on credits or on a free VC wakes every cycle (check_for_wakeup) and
     * repeats the same cycle: nothing arrives, the same requests fail, its input arbiter counts the same number of
     * requests, and it reschedules itself. When the previous wakeup was such a cycle (it consumed no flit or credit,
     * granted nothing, left the crossbar empty), was the previous cycle, nothing has scheduled this router since
     * (poked: a link delivering a flit or a credit, a reset), and no flit it holds or will receive becomes eligible
     * by time alone, this wakeup is that same cycle, and does only what that one did. The event itself still runs in
     * its place, so every event keeps its tick, priority and sequence number: the same order, the same results.
     * PIMID_NOC_SKIP_CHECK=1 runs the whole wakeup as well and stops at the first difference. */
    static const bool check = getenv("PIMID_NOC_SKIP_CHECK") && getenv("PIMID_NOC_SKIP_CHECK")[0] == '1';
    const Tick now = curTick();
    if (sameAsLast_ && !poked() && now == sameNext_ && now < sameUntil_) {
        if (!check) {
            m_input_arbiter_activity += sameInputArb_;
            if (sameRescheduled_) schedule_wakeup(Cycles(1));
            sameNext_ = clockEdge(Cycles(1));
            return;
        }
    } else if (check) {
        sameAsLast_ = false;   // the check compares only the wakeups the body would have skipped
    }
    const bool predicted = sameAsLast_ && !poked() && now == sameNext_ && now < sameUntil_;
    const double predictedArb = sameInputArb_;
    const bool predictedResched = sameRescheduled_;
    clearPoked();
    bool arrived = false;
    for (int i = 0; i < m_num_inports && !arrived; i++)
        arrived = getInputUnit(i)->inLink()->isReady(now);
    for (int o = 0; o < m_num_outports && !arrived; o++)
        arrived = getOutputUnit(o)->creditLink()->isReady(now);
    const double inArb0 = m_input_arbiter_activity, outArb0 = m_output_arbiter_activity;
    const double xbar0 = crossbarSwitch.get_crossbar_activity();

    // 1. Process incoming flits at input units
    for (int i = 0; i < m_num_inports; i++) {
        auto iu = getInputUnit(i);
        iu->wakeup();
        if (!iu->hasBufferedFlits() && (m_wait_free_mask[i] || m_wait_credit_mask[i])) {
            std::fill(m_blk_free_words[i].begin(), m_blk_free_words[i].end(), 0ULL);
            std::fill(m_blk_cred_words[i].begin(), m_blk_cred_words[i].end(), 0ULL);
            m_wait_free_mask[i] = 0;
            m_wait_credit_mask[i] = 0;
        }
    }

    // 2. Process incoming credits at output units
    uint64_t creditMask = 0;
    uint64_t freeMask = 0;
    for (int o = 0; o < m_num_outports; o++) {
        auto ou = getOutputUnit(o);
        ou->wakeup();
        const int bit = std::min(o, 63);
        if (ou->lastCreditTick() == now) creditMask |= (1ULL << bit);
        if (ou->takeFreed(now)) freeMask |= (1ULL << bit);
    }
    for (int i = 0; i < m_num_inports; i++) {
        if (freeMask & m_wait_free_mask[i]) {
            getInputUnit(i)->unblockWords(m_blk_free_words[i]);
            std::fill(m_blk_free_words[i].begin(), m_blk_free_words[i].end(), 0ULL);
            m_wait_free_mask[i] = 0;
        }
        if (creditMask & m_wait_credit_mask[i]) {
            getInputUnit(i)->unblockWords(m_blk_cred_words[i]);
            std::fill(m_blk_cred_words[i].begin(), m_blk_cred_words[i].end(), 0ULL);
            m_wait_credit_mask[i] = 0;
        }
    }

    // 3. Switch Allocation with up/down-aware VC allocation
    if (!m_any_wide) {
        m_in_round1 = true;
        arbitrate_inports();   // SA-I: per-input VC selection
        arbitrate_outports();  // SA-II: per-output port arbitration

        // Clear request state for next cycle
        clear_request_vector();
    } else {
        std::fill(m_in_used.begin(), m_in_used.end(), 0);
        std::fill(m_out_used.begin(), m_out_used.end(), 0);
        std::fill(m_in_failed.begin(), m_in_failed.end(), 0);
        m_in_round1 = true;
        for (;;) {
            m_round_granted = false;
            arbitrate_inports();
            arbitrate_outports();
            clear_request_vector();
            m_in_round1 = false;   // the first round is a router's without wide ports; the others add only what a wide port passes beyond it
            if (!m_round_granted) break;
        }
    }

    // 4. Switch traversal (standard crossbar -- N flits/cycle)
    crossbarSwitch.wakeup();

    // 5. Reschedule if more flits pending
    check_for_wakeup();

    const bool changed = arrived || m_output_arbiter_activity != outArb0 ||
                         crossbarSwitch.get_crossbar_activity() != xbar0 || !crossbarSwitch.allEmpty();
    if (predicted && (changed || m_input_arbiter_activity - inArb0 != predictedArb ||
                      alreadyScheduled(clockEdge(Cycles(1))) != predictedResched)) {
        fprintf(stderr, "[garnet] FATAL: TreeRouter %d at tick %lu: a wakeup the on-demand body would skip changed "
                "something (changed %d, input-arbiter count %g against %g, rescheduled %d against %d)\n", get_id(),
                (unsigned long)now, (int)changed, m_input_arbiter_activity - inArb0, predictedArb,
                (int)alreadyScheduled(clockEdge(Cycles(1))), (int)predictedResched);
        abort();
    }
    if (changed) { sameAsLast_ = false; return; }
    noteNoChange(m_input_arbiter_activity - inArb0);
}

/* the wakeup changed nothing: the next one repeats it while nothing it reads changes. The earliest change by time
 * alone: a buffered flit that becomes eligible for switch allocation (its time and its stage's time), or a flit or
 * a credit on an incoming link that becomes ready. */
void
TreeRouter::noteNoChange(double inputArb)
{
    const Tick now = curTick();
    Tick until = MaxTick;
    for (int i = 0; i < m_num_inports; i++) {
        auto iu = getInputUnit(i);
        if (iu->hasBufferedFlits()) {
            iu->forEachNonEmptyVcFrom(0, [&](int vc) -> bool {
                flit* f = iu->peekHead(vc);
                if (f) {
                    const Tick t = std::max(f->get_time(), f->get_stage().second);
                    if (t > now && t < until) until = t;
                }
                return false;
            });
        }
        const Tick l = iu->inLink()->nextReady();
        if (l > now && l < until) until = l;
    }
    for (int o = 0; o < m_num_outports; o++) {
        const Tick c = getOutputUnit(o)->creditLink()->nextReady();
        if (c > now && c < until) until = c;
    }
    sameAsLast_ = true;
    sameUntil_ = until;
    sameNext_ = clockEdge(Cycles(1));
    sameInputArb_ = inputArb;
    sameRescheduled_ = alreadyScheduled(sameNext_);
}

// --- Up/Down helpers -----------------------------------------

bool
TreeRouter::isDownOutport(int outport) const
{
    if ((size_t)outport < m_outport_is_down.size())
        return m_outport_is_down[outport] != 0;
    // const_cast: getOutportDirection is a non-const accessor in the base
    // class but performs no mutation.
    PortDirection d =
        const_cast<TreeRouter*>(this)->getOutportDirection(outport);
    return d == "Down";
}

int
TreeRouter::vcClassOf(int vc) const
{
    // Within each vnet: lower half = class 0 (UP), upper half = class 1 (DOWN).
    int offset = vc % m_vc_per_vnet;
    int half = m_vc_per_vnet / 2;
    if (half <= 0) half = 1;  // degenerate (1 VC/vnet): single shared class
    return (offset < half) ? 0 : 1;
}

void
TreeRouter::getClassRange(int vnet, int vc_class, int &lo, int &hi) const
{
    int base = vnet * m_vc_per_vnet;
    int half = m_vc_per_vnet / 2;
    if (half <= 0) half = 1;

    if (m_vc_per_vnet <= 1) {
        // Degenerate: only one VC per vnet -- both classes share it.
        // (A 1-VC tree is not deadlock-free in general; provision >= 2.)
        lo = base;
        hi = base + m_vc_per_vnet;
        return;
    }

    if (vc_class == 0) {        // UP phase: lower half
        lo = base;
        hi = base + half;
    } else {                    // DOWN phase: upper half
        lo = base + half;
        hi = base + m_vc_per_vnet;
    }
}

// Required VC class for a flit leaving via `outport`.
//   - DOWN outport  -> class 1 (DOWN phase); promote and stay.
//   - UP outport, NI-injected (Local inport) -> class 0 (start UP phase).
//   - UP outport, otherwise -> keep current class. Shortest-path tree
//     routing only sends a packet UP while it is still in the UP phase
//     (class 0), so this preserves class 0; it can never demote class 1.
int
TreeRouter::targetClass(int inport, int invc, int outport) const
{
    if (isDownOutport(outport)) {
        return 1;  // DOWN phase
    }
    // UP outport (or Local -- Local is only used for terminal delivery, which
    // the routing layer resolves before reaching here; treat as class 0).
    auto input_unit =
        const_cast<TreeRouter*>(this)->getInputUnit(inport);
    if (input_unit->get_direction() == "Local") {
        return 0;  // freshly injected: start in the UP phase
    }
    return vcClassOf(invc);  // stay in current phase (must be 0 for an UP hop)
}

/* (1.14.34): the latest tick at which the VC's first flit can leave so that its line keeps its slots on the next bus; false for a
 * flit without booked slots. A router without a bus that served round robin let a line pass one whose slot came earlier, and the
 * late one then crossed its bus out of plan; a request without a slot that waited for its turn held up the data behind it. */
bool
TreeRouter::bookedSlot(int inport, int invc, uint64_t& tick) const
{
    flit* f = const_cast<TreeRouter*>(this)->getInputUnit(inport)->peekTopFlit(invc);
    if (!f) return false;
    const MsgPtr& mp = f->get_msg_ptr();
    if (!mp || !mp->hasBusSchedule()) return false;
    const auto* sm = dynamic_cast<const SimpleMessage*>(mp.get());
    return sm && sm->getBusSchedule() && sm->getBusSchedule()->nextTick(m_id, f->get_id(), tick);
}

// --- SA-I: per-input VC selection (standard round-robin) -----

void
TreeRouter::arbitrate_inports()
{
    const bool path = get_net_ptr()->busPathOn();   // (1.14.34)
    for (int inport = 0; inport < m_num_inports; inport++) {
        if (m_any_wide && (m_in_failed[inport] || m_in_used[inport] >= m_in_cap[inport]))
            continue;
        auto input_unit = getInputUnit(inport);
        if (!input_unit->hasBufferedFlits()) {
            if (m_any_wide) m_in_failed[inport] = 1;
            continue;
        }
        int rr_invc = m_round_robin_invc[inport];
        bool won = false;
        uint64_t wonSlot = 0;   // (1.14.34)
        bool wonBooked = false;
        const uint64_t now = (uint64_t)curTick();
        m_cur_wait_free = m_wait_free_mask[inport];
        m_cur_wait_credit = m_wait_credit_mask[inport];

        input_unit->forEachNonEmptyVcFrom(rr_invc, [&](int invc) -> bool {
            if (input_unit->need_stage(invc, SA_, curTick())) {
                int outport = input_unit->get_outport(invc);
                int outvc = input_unit->get_outvc(invc);

                if (m_any_wide && (m_out_used[outport] >= m_out_cap[outport] ||
                                   (!m_in_round1 && m_in_cap[inport] <= 1 && m_out_cap[outport] <= 1)))
                    return false;
                m_cur_fail_reason = 0;
                uint64_t slot = 0;
                const bool booked = path && bookedSlot(inport, invc, slot);
                /* (1.14.34): an earlier slot replaces a winner with a slot; a flit that is due also replaces one without */
                if (won && !(booked && (wonBooked ? slot < wonSlot : slot <= now))) return false;
                if (send_allowed(inport, invc, outport, outvc)) {
                    if (!won) m_input_arbiter_activity++;
                    m_port_requests[inport] = outport;
                    m_vc_winners[inport] = invc;
                    won = true; wonBooked = booked; wonSlot = slot;
                    return !path;
                }
                if (m_in_round1 && m_cur_fail_reason != 0) {
                    const uint64_t bit = 1ULL << (invc & 63);
                    const size_t w = (size_t)(invc >> 6);
                    input_unit->blockVc(invc);
                    if (m_cur_fail_reason == 1) m_blk_free_words[inport][w] |= bit;
                    else if (m_cur_fail_reason == 2) m_blk_cred_words[inport][w] |= bit;
                }
            }
            return false;
        }, true);
        if (m_in_round1) {
            m_wait_free_mask[inport] = m_cur_wait_free;
            m_wait_credit_mask[inport] = m_cur_wait_credit;
        }
        if (!won && m_any_wide) m_in_failed[inport] = 1;
    }
}

// --- SA-II: per-output port arbitration with up/down VC ------

void
TreeRouter::arbitrate_outports()
{
    const bool path = get_net_ptr()->busPathOn();   // (1.14.34)
    for (int outport = 0; outport < m_num_outports; outport++) {
        if (m_any_wide && m_out_used[outport] >= m_out_cap[outport])
            continue;
        int inport = m_round_robin_inport[outport];
        /* (1.14.34): the requests in round-robin order; those with a slot swap places among themselves so that the earliest goes first */
        m_order.clear();
        for (int k = 0; k < m_num_inports; k++) m_order.push_back((inport + k) % m_num_inports);
        if (path) {
            int nb = 0, nd = 0, at[64]; std::pair<uint64_t, int> by[64];
            for (int k = 0; k < m_num_inports && nb < 64; k++) {
                const int ip = m_order[(size_t)k]; uint64_t t = 0;
                if (m_port_requests[ip] == outport && bookedSlot(ip, m_vc_winners[ip], t)) { at[nb] = k; by[nb++] = {t, ip}; }
            }
            if (nb > 1) {
                std::stable_sort(by, by + nb, [](const std::pair<uint64_t, int>& a, const std::pair<uint64_t, int>& b) { return a.first < b.first; });
                for (int k = 0; k < nb; k++) m_order[(size_t)at[k]] = by[k].second;
            }
            while (nd < nb && by[nd].first <= (uint64_t)curTick()) nd++;
            for (int k = nd - 1; k >= 0; k--) {   // those that are due go before the requests without a slot
                m_order.erase(std::find(m_order.begin(), m_order.end(), by[k].second));
                m_order.insert(m_order.begin(), by[k].second);
            }
        }

        for (int iter = 0; iter < m_num_inports; iter++) {
            inport = m_order[(size_t)iter];
            if (m_port_requests[inport] == outport) {
                auto output_unit = getOutputUnit(outport);
                auto input_unit = getInputUnit(inport);

                int invc = m_vc_winners[inport];
                int outvc = input_unit->get_outvc(invc);

                if (outvc == -1) {
                    // VC Allocation -- up/down-aware
                    outvc = vc_allocate(outport, inport, invc);
                    if (outvc == -1) {
                        // No free VC in the required class -- skip this inport
                        continue;
                    }
                }

                // Remove flit from input VC
                flit *t_flit = input_unit->getTopFlit(invc);

                DPRINTF(RubyNetwork, "TreeRouter %d SA-II: inport %d "
                        "(invc %d) -> outport %d (outvc %d) flit %s "
                        "at cycle %lld\n",
                        get_id(), inport, invc, outport, outvc,
                        *t_flit, curCycle());

                t_flit->set_outport(outport);
                t_flit->set_vc(outvc);

                output_unit->decrement_credit(outvc);

                t_flit->advance_stage(ST_, curTick());
                grant_switch(inport, t_flit);
                m_output_arbiter_activity++;

                if (t_flit->get_type() == TAIL_ ||
                    t_flit->get_type() == HEAD_TAIL_) {
                    input_unit->packetLeft(invc, curTick());
                    output_unit->tailSent(outvc);
                    input_unit->increment_credit(invc, true, curTick());
                } else {
                    input_unit->increment_credit(invc, false, curTick());
                }

                // Clear this request
                m_port_requests[inport] = -1;

                // Advance round-robin pointers
                m_round_robin_inport[outport] = (inport + 1) % m_num_inports;
                m_round_robin_invc[inport] = (invc + 1) % m_num_vcs;

                if (!m_any_wide)
                    break;  // one winner per output port

                m_in_used[inport]++;
                m_out_used[outport]++;
                m_round_granted = true;
                if (m_out_used[outport] >= m_out_cap[outport])
                    break;
            }
        }
    }
}

// --- Up/Down-aware VC allocation -----------------------------
//
// For HEAD/HEAD_TAIL flits: allocate a free VC from the required class
// (UP=class 0, DOWN=class 1) on the chosen outport.
// For BODY/TAIL flits: outvc was already allocated by HEAD, reuse it.

int
TreeRouter::vc_allocate(int outport, int inport, int invc)
{
    int vnet = get_vnet(invc);
    auto output_unit = getOutputUnit(outport);
    auto input_unit = getInputUnit(inport);

    int target = targetClass(inport, invc, outport);

    int lo, hi;
    getClassRange(vnet, target, lo, hi);
    if (const int u = (int)getOutputUnit(outport)->classUse()) hi = std::min(hi, lo + u);   // (1.14.27)
    int outvc = output_unit->select_free_vc_in_range(lo, hi);
    if (outvc != -1) {
        input_unit->grant_outvc(invc, outvc);
    }
    return outvc;
}

bool
TreeRouter::send_allowed(int inport, int invc, int outport, int outvc)
{
    int vnet = get_vnet(invc);
    bool has_outvc = (outvc != -1);
    bool has_credit = false;

    auto output_unit = getOutputUnit(outport);
    auto input_unit = getInputUnit(inport);

    if (!has_outvc) {
        // HEAD flit needs a new VC -- restrict to the required class
        int target = targetClass(inport, invc, outport);
        int lo, hi;
        getClassRange(vnet, target, lo, hi);
    if (const int u = (int)getOutputUnit(outport)->classUse()) hi = std::min(hi, lo + u);   // (1.14.27)
        if (output_unit->has_free_vc_in_range(lo, hi)) {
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

    // Protocol ordering check
    if (get_net_ptr()->isVNetOrdered(vnet)) {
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
TreeRouter::get_vnet(int invc)
{
    int vnet = invc / m_vc_per_vnet;
    assert(vnet < (int)get_num_vnets());
    return vnet;
}

void
TreeRouter::clear_request_vector()
{
    std::fill(m_port_requests.begin(), m_port_requests.end(), -1);
    std::fill(m_vc_winners.begin(), m_vc_winners.end(), -1);
}

void
TreeRouter::check_for_wakeup()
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

void
TreeRouter::resetStats()
{
    Router::resetStats();
    m_input_arbiter_activity = 0;
    m_output_arbiter_activity = 0;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5

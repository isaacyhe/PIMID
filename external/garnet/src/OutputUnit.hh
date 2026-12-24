/*
 * Copyright (c) 2020 Inria
 * Copyright (c) 2016 Georgia Institute of Technology
 * Copyright (c) 2008 Princeton University
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */


#ifndef __MEM_RUBY_NETWORK_GARNET_0_OUTPUTUNIT_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_OUTPUTUNIT_HH__

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <vector>

#include "gem5_compat/base/compiler.hh"
#include "gem5_compat/mem/ruby/common/Consumer.hh"
#include "CommonTypes.hh"
#include "NetworkLink.hh"
#include "OutVcState.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

class CreditLink;
class Router;

class OutputUnit : public Consumer
{
  public:
    OutputUnit(int id, PortDirection direction, Router *router,
               uint32_t consumerVcs);
    ~OutputUnit() = default;
    void set_out_link(NetworkLink *link);
    void set_credit_link(CreditLink *credit_link);
    void wakeup();
    flitBuffer* getOutQueue();
    void print(std::ostream& out) const {};
    void decrement_credit(int out_vc);
    void increment_credit(int out_vc);
    bool has_credit(int out_vc);
    bool has_free_vc(int vnet);
    int select_free_vc(int vnet);
    // Dateline support: restrict VC selection to [vc_lo, vc_hi) within a vnet
    bool has_free_vc_in_range(int vc_lo, int vc_hi);
    int select_free_vc_in_range(int vc_lo, int vc_hi);

    inline PortDirection get_direction() { return m_direction; }

    int
    get_credit_count(int vc)
    {
        return outVcState[vc].get_credit_count();
    }

    inline int
    get_outlink_id()
    {
        return m_out_link->get_id();
    }
    uint32_t classUse() const { return m_out_link ? m_out_link->classUse() : 0u; }   // (1.14.27)


    inline void
    set_vc_state(VC_state_type state, int vc, Tick curTime)
    {
      outVcState[vc].setState(state, curTime);
      const uint64_t bit = 1ULL << (vc & 63);
      if (state == IDLE_) m_idle_words[vc >> 6] |= bit;
      else m_idle_words[vc >> 6] &= ~bit;
    }

    inline bool
    is_vc_idle(int vc, Tick curTime)
    {
        return (outVcState[vc].isInState(IDLE_, curTime));
    }

    void insert_flit(flit *t_flit);

    inline int
    getVcsPerVnet()
    {
        return m_vc_per_vnet;
    }

    bool functionalRead(Packet *pkt, WriteMask &mask);
    uint32_t functionalWrite(Packet *pkt);

    // Reset all OutVcStates and output buffer to initial state.
    // Used during network state reset between phases.
    void resetState()
    {
        clearSchedule();
        for (auto& vc : outVcState) {
            vc.resetState();
        }
        initIdleMask();
        outBuffer.clearAndDelete();
        m_last_credit_tick = MaxTick;
        m_last_free_tick = MaxTick;
        m_freed = false;
    }

    inline Tick lastCreditTick() const { return m_last_credit_tick; }
    inline Tick lastFreeTick() const { return m_last_free_tick; }
    /* (g_vcQueue) the tail of the packet in this output VC has been sent: the VC may take the next packet */
    inline void tailSent(int vc)
    {
        if (!g_vcQueue) return;
        set_vc_state(IDLE_, vc, curTick());
        m_tail_at[(size_t)vc] = curTick();
        m_freed = true;
    }
    /* true once after an output VC has become usable: a tail's free signal at this tick or, with g_vcQueue, a sent tail or a credit for an idle VC */
    inline bool takeFreed(Tick now)
    {
        const bool r = m_freed || m_last_free_tick == now;
        m_freed = false;
        return r;
    }

  private:
    Router *m_router;
    GEM5_CLASS_VAR_USED int m_id;
    PortDirection m_direction;
    int m_vc_per_vnet;
    NetworkLink *m_out_link;
    CreditLink *m_credit_link;
  public:
    inline CreditLink* creditLink() { return m_credit_link; }
    inline NetworkLink* outLink() { return m_out_link; }
  private:

    // This is for the network link to consume
    flitBuffer outBuffer;
    // vc state of downstream router
    std::vector<OutVcState> outVcState;
    std::vector<uint64_t> m_idle_words;
    std::vector<Tick> m_tail_at;   // (1.14.27, noc.vc_reuse: queue): when the last tail left for the VC
    Tick m_last_credit_tick = MaxTick;
    Tick m_last_free_tick = MaxTick;
    bool m_freed = false;
    void initIdleMask()
    {
        const int nv = (int)outVcState.size();
        m_tail_at.assign((size_t)nv, MaxTick);
        m_idle_words.assign((size_t)((nv + 63) / 64), ~0ULL);
        if (nv > 0 && (nv & 63) != 0) {
            m_idle_words.back() = (1ULL << (nv & 63)) - 1;
        }
    }
    int findFirstIdleInRange(int vc_lo, int vc_hi)
    {
        if (vc_lo >= vc_hi) return -1;
        const Tick now = curTick();
        const int w_lo = vc_lo >> 6;
        const int w_hi = (vc_hi - 1) >> 6;
        if (g_vcQueue) {   // the idle VC with the most room behind its last packet
            int best = -1, room = 0;
            const bool wide = m_out_link && m_out_link->flitsPerCycle() > 1;
            for (int vc = vc_lo; vc < vc_hi; ++vc)
                if (is_vc_idle(vc, now) && !(wide && m_tail_at[(size_t)vc] == now) && outVcState[vc].get_credit_count() > room)   // a wide router could else put a head beside the tail that left this cycle, and the crossbar keeps no order between ports
                    { best = vc; room = outVcState[vc].get_credit_count(); }
            return best;
        }
        for (int w = w_lo; w <= w_hi; ++w) {
            uint64_t mask = ~0ULL;
            if (w == w_lo) mask &= (~0ULL) << (vc_lo & 63);
            if (w == w_hi && (vc_hi & 63) != 0) mask &= (1ULL << (vc_hi & 63)) - 1;
            uint64_t bits = m_idle_words[(size_t)w] & mask;
            while (bits) {
                const int b = __builtin_ctzll(bits);
                bits &= bits - 1;
                const int vc = (w << 6) | b;
                if (is_vc_idle(vc, now)) return vc;
            }
        }
        return -1;
    }
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_OUTPUTUNIT_HH__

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


#ifndef __MEM_RUBY_NETWORK_GARNET_0_INPUTUNIT_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_INPUTUNIT_HH__

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <vector>

#include "gem5_compat/mem/ruby/common/Consumer.hh"
#include "CommonTypes.hh"
#include "CreditLink.hh"
#include "NetworkLink.hh"
#include "Router.hh"
#include "VirtualChannel.hh"
#include "flitBuffer.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

class InputUnit : public Consumer
{
  public:
    InputUnit(int id, PortDirection direction, Router *router);
    ~InputUnit() = default;

    void wakeup();
    void print(std::ostream& out) const {};

    inline PortDirection get_direction() { return m_direction; }

    inline void
    set_vc_idle(int vc, Tick curTime)
    {
        virtualChannels[vc].set_idle(curTime);
    }

    /* the tail of the packet at the front of this VC has left: the VC is empty, or (g_vcQueue) the next packet is at its front */
    void packetLeft(int vc, Tick curTime);

    inline void
    set_vc_active(int vc, Tick curTime)
    {
        virtualChannels[vc].set_active(curTime);
    }

    inline void
    grant_outport(int vc, int outport)
    {
        virtualChannels[vc].set_outport(outport);
    }

    inline void
    grant_outvc(int vc, int outvc)
    {
        virtualChannels[vc].set_outvc(outvc);
    }

    inline int
    get_outport(int invc)
    {
        return virtualChannels[invc].get_outport();
    }

    inline int
    get_outvc(int invc)
    {
        return virtualChannels[invc].get_outvc();
    }

    inline Tick
    get_enqueue_time(int invc)
    {
        return virtualChannels[invc].get_enqueue_time();
    }

    void increment_credit(int in_vc, bool free_signal, Tick curTime);

    inline flit*
    peekTopFlit(int vc)
    {
        return virtualChannels[vc].peekTopFlit();
    }

    inline flit*
    getTopFlit(int vc)
    {
        flit *f = virtualChannels[vc].getTopFlit();
        if (f) {
            --m_buffered_flits;
            const uint64_t bit = 1ULL << (vc & 63);
            m_blocked_words[vc >> 6] &= ~bit;
            if (!virtualChannels[vc].peekHead()) {
                m_nonempty_words[vc >> 6] &= ~bit;
            }
        }
        return f;
    }

    inline bool
    need_stage(int vc, flit_stage stage, Tick time)
    {
        return virtualChannels[vc].need_stage(stage, time);
    }

    inline flit*
    peekHead(int invc) { return virtualChannels[invc].peekHead(); }
    inline bool is_vc_idle(int vc) { return virtualChannels[vc].get_state() == IDLE_; }
    inline int numVcs() const { return (int)virtualChannels.size(); }
    inline NetworkLink* inLink() { return m_in_link; }

    inline bool hasBufferedFlits() const { return m_buffered_flits > 0; }

    inline void blockVc(int vc) { m_blocked_words[(size_t)(vc >> 6)] |= (1ULL << (vc & 63)); }
    inline void clearAllBlockedVcs() { std::fill(m_blocked_words.begin(), m_blocked_words.end(), 0ULL); }
    inline void unblockWords(const std::vector<uint64_t>& mask)
    {
        const size_t n = std::min(m_blocked_words.size(), mask.size());
        for (size_t i = 0; i < n; ++i) m_blocked_words[i] &= ~mask[i];
    }

    template <typename Fn>
    inline void forEachNonEmptyVcFrom(int start, Fn&& fn, bool skipBlocked = false) const
    {
        const int nv = (int)virtualChannels.size();
        if (nv <= 0 || m_buffered_flits == 0) return;
        const int nw = (int)m_nonempty_words.size();
        const int w0 = start >> 6;
        const int b0 = start & 63;

        auto scanWord = [&](int w, uint64_t mask) -> bool {
            uint64_t avail = m_nonempty_words[(size_t)w];
            if (skipBlocked) avail &= ~m_blocked_words[(size_t)w];
            uint64_t bits = avail & mask;
            while (bits) {
                const int bit = __builtin_ctzll(bits);
                bits &= bits - 1;
                const int vc = (w << 6) | bit;
                if (vc < nv && fn(vc)) return true;
            }
            return false;
        };

        if (scanWord(w0, (~0ULL) << b0)) return;
        for (int w = w0 + 1; w < nw; ++w) {
            if (scanWord(w, ~0ULL)) return;
        }
        for (int w = 0; w < w0; ++w) {
            if (scanWord(w, ~0ULL)) return;
        }
        if (b0 > 0) {
            scanWord(w0, (1ULL << b0) - 1);
        }
    }

    inline bool
    isReady(int invc, Tick curTime)
    {
        return virtualChannels[invc].isReady(curTime);
    }

    flitBuffer* getCreditQueue() { return &creditQueue; }

    inline void
    set_in_link(NetworkLink *link)
    {
        m_in_link = link;
    }

    inline int get_inlink_id() { return m_in_link->get_id(); }

    inline void
    set_credit_link(CreditLink *credit_link)
    {
        m_credit_link = credit_link;
    }

    double get_buf_read_activity(unsigned int vnet) const
    { return m_num_buffer_reads[vnet]; }
    double get_buf_write_activity(unsigned int vnet) const
    { return m_num_buffer_writes[vnet]; }

    bool functionalRead(Packet *pkt, WriteMask &mask);
    uint32_t functionalWrite(Packet *pkt);

    void resetStats();

    // Reset all VCs and credit queue to initial state.
    // Used during network state reset between phases.
    void resetState()
    {
        clearSchedule();
        for (auto& vc : virtualChannels) {
            vc.resetState();
        }
        std::fill(m_nonempty_words.begin(), m_nonempty_words.end(), 0ULL);
        std::fill(m_blocked_words.begin(), m_blocked_words.end(), 0ULL);
        m_buffered_flits = 0;
        creditQueue.clearAndDelete();
    }

  private:
    Router *m_router;
    int m_id;
    PortDirection m_direction;
    int m_vc_per_vnet;
    NetworkLink *m_in_link;
    CreditLink *m_credit_link;
    flitBuffer creditQueue;

    // Input Virtual channels
    std::vector<VirtualChannel> virtualChannels;
    std::vector<uint64_t> m_nonempty_words;
    std::vector<char> m_packet_open;   // (1.14.27): a packet of this VC has begun to arrive and not ended
    std::vector<uint64_t> m_blocked_words;
    int m_buffered_flits = 0;

    // Statistical variables
    std::vector<double> m_num_buffer_writes;
    std::vector<double> m_num_buffer_reads;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_INPUTUNIT_HH__

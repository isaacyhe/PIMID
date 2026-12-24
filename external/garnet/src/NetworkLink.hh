/*
 * Copyright (c) 2020 Advanced Micro Devices, Inc.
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


#ifndef __MEM_RUBY_NETWORK_GARNET_0_NETWORKLINK_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_NETWORKLINK_HH__

#include <iostream>
#include <vector>

#include "gem5_compat/mem/ruby/common/Consumer.hh"
#include "CommonTypes.hh"
#include "flitBuffer.hh"
#include "gem5_compat/params/NetworkLink.hh"
#include "gem5_compat/sim/clocked_object.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

class GarnetNetwork;

class NetworkLink : public ClockedObject, public Consumer
{
  public:
    typedef NetworkLinkParams Params;
    NetworkLink(const Params &p);
    ~NetworkLink() = default;

    void setLinkConsumer(Consumer *consumer);
    void setSourceQueue(flitBuffer *src_queue, ClockedObject *srcClockObject);
    virtual void setVcsPerVnet(uint32_t consumerVcs);
    void setType(link_type type) { m_type = type; }
    link_type getType() { return m_type; }
    void print(std::ostream& out) const {}
    int get_id() const { return m_id; }
    Cycles get_latency() const { return m_latency; }
    uint32_t get_bit_width() const { return bitWidth; }
    uint32_t flitsPerCycle() const { return m_flits_per_cycle; }
    uint32_t flitBitWidth() const { return m_flit_width > 0 ? m_flit_width : bitWidth; }
    flitBuffer *getBuffer() { return &linkBuffer;}
    virtual void wakeup();

    unsigned int getLinkUtilization() const { return m_link_utilized; }
    // (1.12.233): credits per VC of the buffer this link feeds; 0 = the network's
    uint32_t vcDepth() const { return m_vc_depth; }
    bool vcDepthExact() const { return m_vc_depth_exact; }   // (1.12.233): an explicit depth
    uint32_t cfgVcDepth() const { return m_cfg_vc_depth; }   // (1.14.27): configured depth before path expansion
    void setCfgVcDepth(uint32_t d) { m_cfg_vc_depth = d; }
    uint32_t classUse() const { return m_class_use; }   // (1.14.27, noc.bus_channels): the VCs of an up or down class the sender may take (0: all)
    void setClassUse(uint32_t u) { m_class_use = u; }
    const std::vector<unsigned int> & getVcLoad() const { return m_vc_load; }

    inline bool isReady(Tick curTime)
    {
        return linkBuffer.isReady(curTime);
    }

    inline flit* peekLink() { return linkBuffer.peekTopFlit(); }
    // the time its next flit is ready, MaxTick when it holds none (TreeRouter's on-demand wakeups)
    inline Tick nextReady() { return linkBuffer.isEmpty() ? MaxTick : linkBuffer.peekTopFlit()->get_time(); }
    inline flit* consumeLink() { return linkBuffer.getTopFlit(); }

    bool functionalRead(Packet *pkt, WriteMask &mask);
    uint32_t functionalWrite(Packet *);
    void resetStats();

    // Reset link buffers to initial state.
    // Used during network state reset between phases.
    void resetState()
    {
        clearSchedule();
        linkBuffer.clearAndDelete();
        m_free_at = 0;
        // Note: link_srcQueue is a pointer to another object's buffer
        // (e.g., NI's outFlitQueue or InputUnit's creditQueue).
        // It is reset by its owner -- we only clear our own linkBuffer.
    }

    std::vector<int> mVnets;
    uint32_t bitWidth;
    uint32_t m_flits_per_cycle = 1;
    uint32_t m_flit_width = 0;
    uint32_t m_vc_depth = 0;   // (1.12.233)
    bool m_vc_depth_exact = false;   // (1.12.233)
    uint32_t m_class_use = 0;
    double m_rate = 0;               // (1.14.27): bits per cycle of a rated link (a topology file's "rate"), 0: none
    double m_free_at = 0;            // (1.14.27): the cycle, with its fraction, at which a rated link has passed its last flit
    uint32_t m_cfg_vc_depth = 0;     // (1.14.27)

  private:
    const int m_id;
    link_type m_type;
    const Cycles m_latency;

    ClockedObject *src_object;

    // Statistical variables
    unsigned int m_link_utilized;
    std::vector<unsigned int> m_vc_load;

  protected:
    uint32_t m_virt_nets;
    flitBuffer linkBuffer;
    Consumer *link_consumer;
    flitBuffer *link_srcQueue;

};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_NETWORKLINK_HH__

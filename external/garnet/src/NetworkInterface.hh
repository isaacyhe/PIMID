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


#ifndef __MEM_RUBY_NETWORK_GARNET_0_NETWORKINTERFACE_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_NETWORKINTERFACE_HH__

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <sstream>
#include <vector>

#include "gem5_compat/mem/ruby/common/Consumer.hh"
#include "CommonTypes.hh"
#include "Credit.hh"
#include "CreditLink.hh"
#include "GarnetNetwork.hh"
#include "NetworkLink.hh"
#include "OutVcState.hh"
#include "gem5_compat/mem/ruby/slicc_interface/Message.hh"
#include "gem5_compat/params/GarnetNetworkInterface.hh"

namespace gem5
{

namespace ruby
{

class MessageBuffer;

namespace garnet
{

class flitBuffer;

class NetworkInterface : public ClockedObject, public Consumer
{
  public:
    typedef GarnetNetworkInterfaceParams Params;
    NetworkInterface(const Params &p);
    ~NetworkInterface() = default;

    void addInPort(NetworkLink *in_link, CreditLink *credit_link);
    void addOutPort(NetworkLink *out_link, CreditLink *credit_link,
        SwitchID router_id, uint32_t consumerVcs);

    void dequeueCallback();
    void wakeup();
    void addNode(std::vector<MessageBuffer *> &inNode,
                 std::vector<MessageBuffer *> &outNode);

    void print(std::ostream& out) const;
    int get_vnet(int vc);
    void init_net_ptr(GarnetNetwork *net_ptr) { m_net_ptr = net_ptr; }

    bool functionalRead(Packet *pkt, WriteMask &mask);
    uint32_t functionalWrite(Packet *);

    void scheduleFlit(flit *t_flit);

    int get_router_id(int vnet)
    {
        OutputPort *oPort = getOutportForVnet(vnet);
        assert(oPort);
        return oPort->routerID();
    }
    NetworkLink* getOutNetLink(int vnet)
    {
        OutputPort *oPort = getOutportForVnet(vnet);
        return oPort ? oPort->outNetLink() : nullptr;
    }

    // Diagnostic: print this NI's live flow-control state (stall queue, inbound
    // link readiness, outgoing credit queue, injection queue, inbound credit
    // readiness) to expose why a destination sink stops returning credit.
    void dumpState();

    class OutputPort
    {
      public:
          OutputPort(NetworkLink *outLink, CreditLink *creditLink,
              int routerID)
          {
              _vnets = outLink->mVnets;
              _outFlitQueue = new flitBuffer();

              _outNetLink = outLink;
              _inCreditLink = creditLink;

              _routerID = routerID;
              _bitWidth = outLink->bitWidth;
              _flitBitWidth = outLink->flitBitWidth();
              _flitsPerCycle = outLink->flitsPerCycle();
              _vcRoundRobin = 0;

          }

          flitBuffer *
          outFlitQueue()
          {
              return _outFlitQueue;
          }

          NetworkLink *
          outNetLink()
          {
              return _outNetLink;
          }

          CreditLink *
          inCreditLink()
          {
              return _inCreditLink;
          }

          int
          routerID()
          {
              return _routerID;
          }

          uint32_t bitWidth()
          {
              return _bitWidth;
          }

          uint32_t flitBitWidth() const
          {
              return _flitBitWidth;
          }

          uint32_t flitsPerCycle() const
          {
              return _flitsPerCycle;
          }

          bool isVnetSupported(int pVnet)
          {
              if (!_vnets.size()) {
                  return true;
              }

              for (auto &it : _vnets) {
                  if (it == pVnet) {
                      return true;
                  }
              }
              return false;

          }

          std::string
          printVnets()
          {
              std::stringstream ss;
              for (auto &it : _vnets) {
                  ss << it;
                  ss << " ";
              }
              return ss.str();
          }

          int vcRoundRobin()
          {
              return _vcRoundRobin;
          }

          void vcRoundRobin(int vc)
          {
              _vcRoundRobin = vc;
          }


      private:
          std::vector<int> _vnets;
          flitBuffer *_outFlitQueue;

          NetworkLink *_outNetLink;
          CreditLink *_inCreditLink;

          int _vcRoundRobin; // For round robin scheduling

          int _routerID;
          uint32_t _bitWidth;
          uint32_t _flitBitWidth;
          uint32_t _flitsPerCycle;
    };

    class InputPort
    {
      public:
          InputPort(NetworkLink *inLink, CreditLink *creditLink)
          {
              _vnets = inLink->mVnets;
              _outCreditQueue = new flitBuffer();

              _inNetLink = inLink;
              _outCreditLink = creditLink;
              _bitWidth = inLink->bitWidth;
              _flitBitWidth = inLink->flitBitWidth();
              _flitsPerCycle = inLink->flitsPerCycle();
          }

          flitBuffer *
          outCreditQueue()
          {
              return _outCreditQueue;
          }

          NetworkLink *
          inNetLink()
          {
              return _inNetLink;
          }

          CreditLink *
          outCreditLink()
          {
              return _outCreditLink;
          }

          bool isVnetSupported(int pVnet)
          {
              if (!_vnets.size()) {
                  return true;
              }

              for (auto &it : _vnets) {
                  if (it == pVnet) {
                      return true;
                  }
              }
              return false;

          }

          void sendCredit(Credit *cFlit)
          {
              _outCreditQueue->insert(cFlit);
          }

          uint32_t bitWidth()
          {
              return _bitWidth;
          }

          uint32_t flitBitWidth() const
          {
              return _flitBitWidth;
          }

          uint32_t flitsPerCycle() const
          {
              return _flitsPerCycle;
          }

          std::string
          printVnets()
          {
              std::stringstream ss;
              for (auto &it : _vnets) {
                  ss << it;
                  ss << " ";
              }
              return ss.str();
          }

          // Queue for stalled flits
          std::deque<flit *> m_stall_queue;
          bool messageEnqueuedThisCycle;
      private:
          std::vector<int> _vnets;
          flitBuffer *_outCreditQueue;

          NetworkLink *_inNetLink;
          CreditLink *_outCreditLink;
          uint32_t _bitWidth;
          uint32_t _flitBitWidth;
          uint32_t _flitsPerCycle;
    };


    bool allVcsIdleAndCreditsFull(Tick curTime)
    {
        for (auto& vc : outVcState) {
            if (!vc.isInState(IDLE_, curTime)) return false;
            if (vc.get_credit_count() != vc.get_max_credit_count()) return false;
        }
        for (auto& buf : niOutVcs) {
            if (!buf.isEmpty()) return false;
        }
        for (auto* oPort : outPorts) {
            if (!oPort->outFlitQueue()->isEmpty()) return false;
        }
        for (auto* iPort : inPorts) {
            if (!iPort->m_stall_queue.empty()) return false;
            if (!iPort->outCreditQueue()->isEmpty()) return false;
        }
        return true;
    }

    // Reset all NI state (VCs, credits, buffers, counters) to initial values.
    // Used during network state reset between phases.
    void resetState()
    {
        clearSchedule();

        // Reset output VC states (credits + state)
        for (auto& vc : outVcState) {
            vc.resetState();
        }

        // Clear niOutVcs (flit buffers for each VC)
        for (auto& buf : niOutVcs) {
            buf.clearAndDelete();
        }
        initNiBitmasks();

        // Reset enqueue times
        for (auto& t : m_ni_out_vcs_enqueue_time) {
            t = Tick(INFINITE_);
        }

        // Reset VC allocators
        for (auto& a : m_vc_allocator) {
            a = 0;
        }

        // Reset deadlock counters
        for (auto& c : vc_busy_counter) {
            c = 0;
        }

        // Reset stall counts
        for (auto& s : m_stall_count) {
            s = 0;
        }

        // Clear output port flit queues and reset vcRoundRobin
        for (auto* oPort : outPorts) {
            oPort->outFlitQueue()->clearAndDelete();
            oPort->vcRoundRobin(0);
        }

        // Clear input port stall queues and credit queues
        for (auto* iPort : inPorts) {
            for (auto* f : iPort->m_stall_queue) {
                delete f;
            }
            iPort->m_stall_queue.clear();
            iPort->messageEnqueuedThisCycle = false;
            iPort->outCreditQueue()->clearAndDelete();
        }
    }

  private:
    GarnetNetwork *m_net_ptr;
    const NodeID m_id;
    const int m_virtual_networks;
    int m_vc_per_vnet;
    int m_vc_use = 0;   // (1.14.27): the VCs of a virtual network it may take (0: all)
    std::vector<int> m_vc_allocator;
    std::vector<OutputPort *> outPorts;
    std::vector<InputPort *> inPorts;
    int m_deadlock_threshold;
    std::vector<OutVcState> outVcState;

    std::vector<int> m_stall_count;

    // Input Flit Buffers
    // The flit buffers which will serve the Consumer
    std::vector<flitBuffer>  niOutVcs;
    std::vector<int> m_ni_idle_count;
    std::vector<uint64_t> m_ni_nonempty_words;
    std::vector<uint64_t> m_ni_credit_words;
    void initNiBitmasks()
    {
        const int nv = (int)niOutVcs.size();
        m_ni_idle_count.assign(m_virtual_networks, m_vc_per_vnet);
        m_ni_nonempty_words.assign((size_t)((nv + 63) / 64), 0ULL);
        m_ni_credit_words.assign((size_t)((nv + 63) / 64), ~0ULL);
        if (nv > 0 && (nv & 63) != 0) {
            m_ni_credit_words.back() = (1ULL << (nv & 63)) - 1;
        }
    }
    /* On-demand wakeup bodies (see NetworkInterface::wakeup): the previous wakeup changed nothing */
    uint64_t m_sends = 0;           // flits handed to an output link (scheduleFlit)
    bool sameAsLast_ = false;
    Tick sameUntil_ = 0, sameNext_ = 0;
    bool sameRescheduled_ = false;
    void noteNoChange();
    std::vector<Tick> m_ni_out_vcs_enqueue_time;

    // The Message buffers that takes messages from the protocol
    std::vector<MessageBuffer *> inNode_ptr;
    // The Message buffers that provides messages to the protocol
    std::vector<MessageBuffer *> outNode_ptr;
    // When a vc stays busy for a long time, it indicates a deadlock
    std::vector<int> vc_busy_counter;

    void checkStallQueue();
    bool flitisizeMessage(MsgPtr msg_ptr, int vnet);
    int calculateVC(int vnet);


    void scheduleOutputPort(OutputPort *oPort);
    int mostUrgentBooked(OutputPort *oPort);   // (1.14.34)
    void scheduleOutputLink();
    void checkReschedule();

    void incrementStats(flit *t_flit);

    InputPort *getInportForVnet(int vnet);
    OutputPort *getOutportForVnet(int vnet);

    int MachineType_base_number(const MachineType& obj);
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_NETWORKINTERFACE_HH__

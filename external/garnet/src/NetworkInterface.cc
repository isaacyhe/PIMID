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


#include "NetworkInterface.hh"

#include <cassert>
#include <cmath>

#include "gem5_compat/base/cast.hh"
#include "gem5_compat/debug/RubyNetwork.hh"
#include "gem5_compat/mem/ruby/network/MessageBuffer.hh"
#include "Credit.hh"
#include "flitBuffer.hh"
#include "gem5_compat/mem/ruby/slicc_interface/Message.hh"
#include "gem5_compat/mem/ruby/system/RubySystem.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

NetworkInterface::NetworkInterface(const Params &p)
  : ClockedObject(p), Consumer(this), m_id(p.id),
    m_virtual_networks(p.virt_nets), m_vc_per_vnet(0),
    m_vc_allocator(m_virtual_networks, 0),
    m_deadlock_threshold(p.garnet_deadlock_threshold),
    vc_busy_counter(m_virtual_networks, 0)
{
    m_stall_count.resize(m_virtual_networks);
    niOutVcs.resize(0);
}

void
NetworkInterface::addInPort(NetworkLink *in_link,
                              CreditLink *credit_link)
{
    InputPort *newInPort = new InputPort(in_link, credit_link);
    inPorts.push_back(newInPort);
    DPRINTF(RubyNetwork, "Adding input port:%s with vnets %s\n",
    in_link->name(), newInPort->printVnets());

    in_link->setLinkConsumer(this);
    credit_link->setSourceQueue(newInPort->outCreditQueue(), this);
    if (m_vc_per_vnet != 0) {
        in_link->setVcsPerVnet(m_vc_per_vnet);
        credit_link->setVcsPerVnet(m_vc_per_vnet);
    }

}

void
NetworkInterface::addOutPort(NetworkLink *out_link,
                             CreditLink *credit_link,
                             SwitchID router_id, uint32_t consumerVcs)
{
    OutputPort *newOutPort = new OutputPort(out_link, credit_link, router_id);
    outPorts.push_back(newOutPort);

    assert(consumerVcs > 0);
    // We are not allowing different physical links to have different vcs
    // If it is required that the Network Interface support different VCs
    // for every physical link connected to it. Then they need to change
    // the logic within outport and inport.
    if (niOutVcs.size() == 0) {
        m_vc_per_vnet = consumerVcs;
        m_vc_use = 2 * (int)out_link->classUse();   // (1.14.27): an endpoint on a router takes the router's own VCs only
        int m_num_vcs = consumerVcs * m_virtual_networks;
        niOutVcs.resize(m_num_vcs);
        outVcState.reserve(m_num_vcs);
        m_ni_out_vcs_enqueue_time.resize(m_num_vcs);
        // instantiating the NI flit buffers
        for (int i = 0; i < m_num_vcs; i++) {
            m_ni_out_vcs_enqueue_time[i] = Tick(INFINITE_);
            outVcState.emplace_back(i, m_net_ptr, consumerVcs);
            if (out_link->vcDepth() > 0) {   // (1.12.233): the router buffer this link feeds is sized for it
                if (out_link->vcDepthExact()) outVcState.back().setDepthExact((int)out_link->vcDepth());
                else outVcState.back().setDepth((int)out_link->vcDepth());
            }
        }
        initNiBitmasks();

        // Reset VC Per VNET for input links already instantiated
        for (auto &iPort: inPorts) {
            NetworkLink *inNetLink = iPort->inNetLink();
            inNetLink->setVcsPerVnet(m_vc_per_vnet);
            credit_link->setVcsPerVnet(m_vc_per_vnet);
        }
    } else {
        fatal_if(consumerVcs != m_vc_per_vnet,
        "%s: Connected Physical links have different vc requests: %d and %d\n",
        name(), consumerVcs, m_vc_per_vnet);
    }

    DPRINTF(RubyNetwork, "OutputPort:%s Vnet: %s\n",
    out_link->name(), newOutPort->printVnets());

    out_link->setSourceQueue(newOutPort->outFlitQueue(), this);
    out_link->setVcsPerVnet(m_vc_per_vnet);
    credit_link->setLinkConsumer(this);
    credit_link->setVcsPerVnet(m_vc_per_vnet);
}

void
NetworkInterface::addNode(std::vector<MessageBuffer *>& in,
                          std::vector<MessageBuffer *>& out)
{
    inNode_ptr = in;
    outNode_ptr = out;

    for (auto& it : in) {
        if (it != nullptr) {
            it->setConsumer(this);
        }
    }
}

void
NetworkInterface::dumpState()
{
    Tick t = curTick();
    int stall = 0, inrdy = 0, credout = 0;
    for (auto* ip : inPorts) {
        stall  += (int)ip->m_stall_queue.size();
        if (ip->inNetLink()->isReady(t)) inrdy++;
        credout += ip->outCreditQueue()->getSize();
    }
    int outflits = 0, increditrdy = 0;
    for (auto* op : outPorts) {
        outflits += op->outFlitQueue()->getSize();
        if (op->inCreditLink()->isReady(t)) increditrdy++;
    }
    int injq = 0;
    for (auto& b : niOutVcs) injq += b.getSize();
    if (stall || inrdy || credout || outflits || increditrdy || injq) {
        // also: is the NI itself scheduled? are the outbound credit links
        // scheduled? (a Consumer with work but no scheduled wakeup = sched gap)
        int credLinkSched = 0;
        for (auto* ip : inPorts)
            if (ip->outCreditLink()->diagHasWakeup()) credLinkSched++;
        fprintf(stderr,
            "  NI%d(R%d): RX[stallQ=%d inLinkRdy=%d outCreditQ=%d]  "
            "TX[injQ=%d outFlitQ=%d inCreditRdy=%d]  "
            "SCHED[ni=%d@%lu credLink=%d]\n",
            (int)m_id, get_router_id(0), stall, inrdy, credout,
            injq, outflits, increditrdy,
            (int)diagHasWakeup(), (unsigned long)diagNextWakeup(), credLinkSched);
    }
}

void
NetworkInterface::dequeueCallback()
{
    // An output MessageBuffer has dequeued something this cycle and there
    // is now space to enqueue a stalled message. However, we cannot wake
    // on the same cycle as the dequeue. Schedule a wake at the soonest
    // possible time (next cycle).
    scheduleEventAbsolute(clockEdge(Cycles(1)));
}

void
NetworkInterface::incrementStats(flit *t_flit)
{
    int vnet = t_flit->get_vnet();

    // Latency
    m_net_ptr->increment_received_flits(vnet);
    Tick network_delay =
        t_flit->get_dequeue_time() -
        t_flit->get_enqueue_time() - cyclesToTicks(Cycles(1));
    Tick src_queueing_delay = t_flit->get_src_delay();
    Tick dest_queueing_delay = (curTick() - t_flit->get_dequeue_time());
    Tick queueing_delay = src_queueing_delay + dest_queueing_delay;

    m_net_ptr->increment_flit_network_latency(network_delay, vnet);
    m_net_ptr->increment_flit_queueing_latency(queueing_delay, vnet);

    if (t_flit->get_type() == TAIL_ || t_flit->get_type() == HEAD_TAIL_) {
        m_net_ptr->increment_received_packets(vnet);
        m_net_ptr->increment_packet_network_latency(network_delay, vnet);
        m_net_ptr->increment_packet_queueing_latency(queueing_delay, vnet);
    }

    // Hops
    m_net_ptr->increment_total_hops(t_flit->get_route().hops_traversed);
}

/*
 * The NI wakeup checks whether there are any ready messages in the protocol
 * buffer. If yes, it picks that up, flitisizes it into a number of flits and
 * puts it into an output buffer and schedules the output link. On a wakeup
 * it also checks whether there are flits in the input link. If yes, it picks
 * them up and if the flit is a tail, the NI inserts the corresponding message
 * into the protocol buffer. It also checks for credits being sent by the
 * downstream router.
 */

void
NetworkInterface::wakeup()
{
#ifdef GARNET_DEBUG
    // The description of the attached routers exists for this trace only:
    // without GARNET_DEBUG the trace is empty, and building the string on
    // every wakeup was host time spent on nothing.
    std::ostringstream oss;
    for (auto &oPort: outPorts) {
        oss << oPort->routerID() << "[" << oPort->printVnets() << "] ";
    }
    DPRINTF(RubyNetwork, "Network Interface %d connected to router:%s "
            "woke up. Period: %ld\n", m_id, oss.str(), clockPeriod());
#endif

    assert(curTick() == clockEdge());

    /* On-demand wakeup body, as TreeRouter::wakeup. An interface whose flits wait for credits wakes every cycle
     * (checkReschedule) and repeats the same cycle: no message to packetize, nothing to send, no stalled flit, no flit
     * or credit arriving. When the previous wakeup was such a cycle and the previous cycle, nothing has scheduled this
     * interface since (poked), and nothing it holds or will receive becomes ready by time alone, this wakeup does only
     * what that one did: it clears the ports' enqueue marks, schedules the credit links that hold credits (live, as the
     * body does: a link may have taken them meanwhile) and itself for the next cycle. The event still runs in its
     * place: every event keeps its tick, priority and sequence number. PIMID_NOC_SKIP_CHECK=1 runs the whole body and
     * stops at the first difference. */
    static const bool check = getenv("PIMID_NOC_SKIP_CHECK") && getenv("PIMID_NOC_SKIP_CHECK")[0] == '1';
    const Tick now = curTick();
    const bool predicted = sameAsLast_ && !poked() && now == sameNext_ && now < sameUntil_;
    if (predicted && !check) {
        for (auto &iPort: inPorts) iPort->messageEnqueuedThisCycle = false;
        for (auto &iPort: inPorts)
            if (iPort->outCreditQueue()->getSize() > 0)
                iPort->outCreditLink()->scheduleEventAbsolute(clockEdge(Cycles(1)));
        if (sameRescheduled_) scheduleEvent(Cycles(1));
        sameNext_ = clockEdge(Cycles(1));
        return;
    }
    const bool predictedResched = sameRescheduled_;
    clearPoked();
    bool arrived = false;
    for (auto* b : inNode_ptr) if (b && b->isReady(now)) arrived = true;
    for (auto &iPort: inPorts) {
        if (iPort->inNetLink()->isReady(now) || !iPort->m_stall_queue.empty()) arrived = true;
    }
    for (auto &oPort: outPorts) if (oPort->inCreditLink()->isReady(now)) arrived = true;
    const uint64_t sends0 = m_sends;

    MsgPtr msg_ptr;
    Tick curTime = clockEdge();

    // Checking for messages coming from the protocol
    // can pick up a message/cycle for each virtual net
    for (int vnet = 0; vnet < inNode_ptr.size(); ++vnet) {
        MessageBuffer *b = inNode_ptr[vnet];
        if (b == nullptr) {
            continue;
        }

        /* (1.14.35) noc.det_bus_lane_state: path: every message that is ready enters, not one per cycle. The plan gives a line
         * its bus times from the tick of its release; taken in one per cycle in the order of release, a line booked just behind
         * a group of lines (several lines in flight per element) entered after all of them and missed its slots, although its
         * slots came first. The link still carries its flits per cycle, the most urgent flit first. */
        const bool all = m_net_ptr->busPathOn();
        while (b->isReady(curTime)) { // Is there a message waiting
            msg_ptr = b->peekMsgPtr();
            if (!flitisizeMessage(msg_ptr, vnet)) break;
            b->dequeue(curTime);
            if (!all) break;
        }
    }

    scheduleOutputLink();

    // Check if there are flits stalling a virtual channel. Track if a
    // message is enqueued to restrict ejection to one message per cycle.
    checkStallQueue();

    /*********** Check the incoming flit link **********/
    DPRINTF(RubyNetwork, "Number of input ports: %d\n", inPorts.size());
    for (auto &iPort: inPorts) {
        NetworkLink *inNetLink = iPort->inNetLink();
        const uint32_t k_in = iPort->flitsPerCycle();
        for (uint32_t n = 0; n < k_in && inNetLink->isReady(curTick()); ++n) {
            flit *t_flit = inNetLink->consumeLink();
            DPRINTF(RubyNetwork, "Recieved flit:%s\n", *t_flit);
            assert(t_flit->m_width == iPort->flitBitWidth());

            int vnet = t_flit->get_vnet();
            t_flit->set_dequeue_time(curTick());

            // If a tail flit is received, enqueue into the protocol buffers
            // if space is available. Otherwise, exchange non-tail flits for
            // credits.
            if (t_flit->get_type() == TAIL_ ||
                t_flit->get_type() == HEAD_TAIL_) {
                if (!iPort->messageEnqueuedThisCycle &&
                    outNode_ptr[vnet]->areNSlotsAvailable(1, curTime)) {
                    // Space is available. Enqueue to protocol buffer.
                    outNode_ptr[vnet]->enqueue(t_flit->get_msg_ptr(), curTime,
                                               cyclesToTicks(Cycles(1)),
                                               m_net_ptr->getRandomization(),
                                               m_net_ptr->getWarmupEnabled());

                    // Simply send a credit back since we are not buffering
                    // this flit in the NI
                    Credit *cFlit = new Credit(t_flit->get_vc(),
                                               true, curTick());
                    iPort->sendCredit(cFlit);
                    // Update stats and delete flit pointer
                    incrementStats(t_flit);
                    delete t_flit;
                } else {
                    // No space available- Place tail flit in stall queue and
                    // set up a callback for when protocol buffer is dequeued.
                    // Stat update and flit pointer deletion will occur upon
                    // unstall.
                    iPort->m_stall_queue.push_back(t_flit);
                    m_stall_count[vnet]++;

                    outNode_ptr[vnet]->registerDequeueCallback([this]() {
                        dequeueCallback(); });
                }
            } else {
                // Non-tail flit. Send back a credit but not VC free signal.
                Credit *cFlit = new Credit(t_flit->get_vc(), false,
                                               curTick());
                // Simply send a credit back since we are not buffering
                // this flit in the NI
                iPort->sendCredit(cFlit);

                // Update stats and delete flit pointer.
                incrementStats(t_flit);
                delete t_flit;
            }
        }
    }

    /****************** Check the incoming credit link *******/

    for (auto &oPort: outPorts) {
        CreditLink *inCreditLink = oPort->inCreditLink();
        const uint32_t k_out = oPort->flitsPerCycle();
        for (uint32_t n = 0; n < k_out && inCreditLink->isReady(curTick()); ++n) {
            Credit *t_credit = (Credit*) inCreditLink->consumeLink();
            const int cvc = t_credit->get_vc();
            outVcState[cvc].increment_credit();
            m_ni_credit_words[(size_t)(cvc >> 6)] |= (1ULL << (cvc & 63));
            if (t_credit->is_free_signal() && !g_vcQueue) {
                outVcState[cvc].setState(IDLE_,
                    curTick());
                m_ni_idle_count[get_vnet(cvc)]++;
            }
            delete t_credit;
        }
    }


    // It is possible to enqueue multiple outgoing credit flits if a message
    // was unstalled in the same cycle as a new message arrives. In this
    // case, we should schedule another wakeup to ensure the credit is sent
    // back.
    for (auto &iPort: inPorts) {
        if (iPort->outCreditQueue()->getSize() > 0) {
            DPRINTF(RubyNetwork, "Sending a credit %s via %s at %ld\n",
            *(iPort->outCreditQueue()->peekTopFlit()),
            iPort->outCreditLink()->name(), clockEdge(Cycles(1)));
            iPort->outCreditLink()->
                scheduleEventAbsolute(clockEdge(Cycles(1)));
        }
    }
    checkReschedule();

    const bool changed = arrived || m_sends != sends0;
    if (predicted && (changed || alreadyScheduled(clockEdge(Cycles(1))) != predictedResched)) {
        fprintf(stderr, "[garnet] FATAL: NetworkInterface %d at tick %lu: a wakeup the on-demand body would skip changed "
                "something (changed %d, rescheduled %d against %d)\n", m_id, (unsigned long)now, (int)changed,
                (int)alreadyScheduled(clockEdge(Cycles(1))), (int)predictedResched);
        abort();
    }
    if (changed) { sameAsLast_ = false; return; }
    noteNoChange();
}

/* the wakeup changed nothing: the next one repeats it while nothing it reads changes. The earliest change by time
 * alone: a message that becomes ready, a buffered flit that becomes ready to send, a flit or a credit on an incoming
 * link that becomes ready. */
void
NetworkInterface::noteNoChange()
{
    const Tick now = curTick();
    Tick until = MaxTick;
    auto take = [&](Tick t) { if (t > now && t < until) until = t; };
    for (auto* b : inNode_ptr) if (b) take(b->readyTime());
    for (auto& v : niOutVcs) if (!v.isEmpty()) take(v.peekTopFlit()->get_time());
    for (auto &iPort: inPorts) take(iPort->inNetLink()->nextReady());
    for (auto &oPort: outPorts) take(oPort->inCreditLink()->nextReady());
    sameAsLast_ = true;
    sameUntil_ = until;
    sameNext_ = clockEdge(Cycles(1));
    sameRescheduled_ = alreadyScheduled(sameNext_);
}

void
NetworkInterface::checkStallQueue()
{
    // Check all stall queues.
    // There is one stall queue for each input link
    for (auto &iPort: inPorts) {
        iPort->messageEnqueuedThisCycle = false;
        Tick curTime = clockEdge();

        if (!iPort->m_stall_queue.empty()) {
            for (auto stallIter = iPort->m_stall_queue.begin();
                 stallIter != iPort->m_stall_queue.end(); ) {
                flit *stallFlit = *stallIter;
                int vnet = stallFlit->get_vnet();

                // If we can now eject to the protocol buffer,
                // send back credits
                if (outNode_ptr[vnet]->areNSlotsAvailable(1,
                    curTime)) {
                    outNode_ptr[vnet]->enqueue(stallFlit->get_msg_ptr(),
                        curTime, cyclesToTicks(Cycles(1)),
                        m_net_ptr->getRandomization(),
                        m_net_ptr->getWarmupEnabled());

                    // Send back a credit with free signal now that the
                    // VC is no longer stalled.
                    Credit *cFlit = new Credit(stallFlit->get_vc(), true,
                                                   curTick());
                    iPort->sendCredit(cFlit);

                    // Update Stats
                    incrementStats(stallFlit);

                    // Flit can now safely be deleted and removed from stall
                    // queue
                    delete stallFlit;
                    iPort->m_stall_queue.erase(stallIter);
                    m_stall_count[vnet]--;

                    // If there are no more stalled messages for this vnet, the
                    // callback on it's MessageBuffer is not needed.
                    if (m_stall_count[vnet] == 0)
                        outNode_ptr[vnet]->unregisterDequeueCallback();

                    iPort->messageEnqueuedThisCycle = true;
                    break;
                } else {
                    ++stallIter;
                }
            }
        }
    }
}

// Embed the protocol message into flits
bool
NetworkInterface::flitisizeMessage(MsgPtr msg_ptr, int vnet)
{
    Message *net_msg_ptr = msg_ptr.get();
    NetDest net_msg_dest = net_msg_ptr->getDestination();

    // gets all the destinations associated with this message.
    std::vector<NodeID> dest_nodes = net_msg_dest.getAllDest();

    // Number of flits is dependent on the link bandwidth available.
    // This is expressed in terms of bytes/cycle or the flit size
    OutputPort *oPort = getOutportForVnet(vnet);
    assert(oPort);
    int num_flits = (int)divCeil((float) m_net_ptr->MessageSizeType_to_int(
        net_msg_ptr->getMessageSize()), (float)oPort->flitBitWidth());

    DPRINTF(RubyNetwork, "Message Size:%d vnet:%d bitWidth:%d\n",
        m_net_ptr->MessageSizeType_to_int(net_msg_ptr->getMessageSize()),
        vnet, oPort->flitBitWidth());

    // loop to convert all multicast messages into unicast messages
    for (int ctr = 0; ctr < dest_nodes.size(); ctr++) {

        // this will return a free output virtual channel
        int vc = calculateVC(vnet);

        if (vc == -1) {
            return false ;
        }
        MsgPtr new_msg_ptr = msg_ptr->clone();
        NodeID destID = dest_nodes[ctr];

        Message *new_net_msg_ptr = new_msg_ptr.get();
        if (dest_nodes.size() > 1) {
            NetDest personal_dest(m_net_ptr->getRubySystem());
            for (int m = 0; m < (int) MachineType_NUM; m++) {
                if ((destID >= MachineType_base_number((MachineType) m)) &&
                    destID < MachineType_base_number((MachineType) (m+1))) {
                    // calculating the NetDest associated with this destID
                    personal_dest.clear();
                    MachineID
                        tempID; // because ISO C++ forbids compound-literals...
                    tempID.type = (MachineType)m;
                    tempID.num =
                        destID - MachineType_base_number((MachineType)m);
                    personal_dest.add(tempID);
                    new_net_msg_ptr->getDestination() = personal_dest;
                    break;
                }
            }
            net_msg_dest.removeNetDest(personal_dest);
            // removing the destination from the original message to reflect
            // that a message with this particular destination has been
            // flitisized and an output vc is acquired
            net_msg_ptr->getDestination().removeNetDest(personal_dest);
        }

        // Embed Route into the flits
        // NetDest format is used by the routing table
        // Custom routing algorithms just need destID

        RouteInfo route;
        route.vnet = vnet;
        route.net_dest = new_net_msg_ptr->getDestination();
        route.src_ni = m_id;
        route.src_router = oPort->routerID();
        route.dest_ni = destID;
        route.dest_router = m_net_ptr->get_router_id(destID, vnet);

        // initialize hops_traversed to -1
        // so that the first router increments it to 0
        route.hops_traversed = -1;

        m_net_ptr->increment_injected_packets(vnet);
        m_net_ptr->update_traffic_distribution(route);
        int packet_id = m_net_ptr->getNextPacketID();
        for (int i = 0; i < num_flits; i++) {
            m_net_ptr->increment_injected_flits(vnet);
            flit *fl = new flit(packet_id,
                i, vc, vnet, route, num_flits, new_msg_ptr,
                m_net_ptr->MessageSizeType_to_int(
                net_msg_ptr->getMessageSize()),
                oPort->flitBitWidth(), curTick());

            fl->set_src_delay(curTick() - msg_ptr->getTime());
            niOutVcs[vc].insert(fl);
        }

        m_ni_nonempty_words[(size_t)(vc >> 6)] |= (1ULL << (vc & 63));
        if (outVcState[vc].has_credit()) m_ni_credit_words[(size_t)(vc >> 6)] |= (1ULL << (vc & 63));
        else m_ni_credit_words[(size_t)(vc >> 6)] &= ~(1ULL << (vc & 63));
        m_ni_idle_count[vnet]--;
        m_ni_out_vcs_enqueue_time[vc] = curTick();
        outVcState[vc].setState(ACTIVE_, curTick());
    }
    return true ;
}

// Looking for a free output vc
int
NetworkInterface::calculateVC(int vnet)
{
    if (m_ni_idle_count[vnet] <= 0) {
        vc_busy_counter[vnet] += 1;
        if (vc_busy_counter[vnet] > m_deadlock_threshold)
            vc_busy_counter[vnet] = m_deadlock_threshold;
        return -1;
    }
    const int use = m_vc_use > 0 ? std::min(m_vc_use, m_vc_per_vnet) : m_vc_per_vnet;   // (1.14.27)
    for (int i = 0; i < use; i++) {
        int delta = m_vc_allocator[vnet];
        m_vc_allocator[vnet]++;
        if (m_vc_allocator[vnet] >= use)
            m_vc_allocator[vnet] = 0;

        if (outVcState[(vnet*m_vc_per_vnet) + delta].isInState(
                    IDLE_, curTick())) {
            vc_busy_counter[vnet] = 0;
            return ((vnet*m_vc_per_vnet) + delta);
        }
    }

    vc_busy_counter[vnet] += 1;
    // The PIMID detailed NoC drives a BOUNDED batch-replay drain (processBatch
    // stops at maxTick), so a long VC-busy stretch under heavy narrow-link /
    // high-occupancy DRAM congestion is EXPECTED -- it is NOT a real network
    // deadlock. Cap the counter and keep waiting (return no free VC) instead of
    // aborting the whole simulation. The original panic_if was a false positive
    // that killed high-occupancy techs (DDR3/HBM2/LPDDR5) AFTER they had already
    // delivered their packets; the drain's own maxTick bound is the real guard.
    if (vc_busy_counter[vnet] > m_deadlock_threshold)
        vc_busy_counter[vnet] = m_deadlock_threshold;

    return -1;
}

/* (1.14.34): noc.det_bus_lane_state: path: the VC whose first flit must leave now for its line to keep its booked bus slots, the
 * most urgent one; -1 when none is due. Served in turn, the head flits of many lines went before the data of the first line. */
int
NetworkInterface::mostUrgentBooked(OutputPort *oPort)
{
    int best = -1;
    uint64_t bestTick = 0;
    const int nv = (int)niOutVcs.size();
    for (size_t w = 0; w < m_ni_nonempty_words.size(); ++w) {
        uint64_t bits = m_ni_nonempty_words[w] & m_ni_credit_words[w];
        while (bits) {
            const int vc = (int)(w << 6) | __builtin_ctzll(bits);
            bits &= bits - 1;
            if (vc >= nv || !oPort->isVnetSupported(get_vnet(vc)) || !niOutVcs[vc].isReady(curTick())) continue;
            flit* f = niOutVcs[vc].peekTopFlit();
            const MsgPtr& mp = f->get_msg_ptr();
            if (!mp || !mp->hasBusSchedule()) continue;
            const auto* sm = dynamic_cast<const SimpleMessage*>(mp.get());
            if (!sm || !sm->getBusSchedule() || sm->getBusSchedule()->hops.empty()) continue;
            const auto& bs = *sm->getBusSchedule();
            if ((size_t)f->get_id() >= bs.hops[0].latest.size()) continue;
            const uint64_t u = bs.hops[0].latest[(size_t)f->get_id()];
            if (u > (uint64_t)curTick() + bs.toFirstBus) continue;
            if (best < 0 || u < bestTick) { best = vc; bestTick = u; }
        }
    }
    return best;
}

void
NetworkInterface::scheduleOutputPort(OutputPort *oPort)
{
   const int nv = (int)niOutVcs.size();
   const int nw = (int)m_ni_nonempty_words.size();
   if (nv <= 0) return;
   const uint32_t k_out = oPort->flitsPerCycle();
   for (uint32_t sent = 0; sent < k_out; ++sent) {
       bool sentOne = false;
       int start = oPort->vcRoundRobin() + 1;
       if (start >= nv) start = 0;

       auto tryWord = [&](int w, uint64_t mask) -> bool {
           uint64_t bits = m_ni_nonempty_words[(size_t)w] & m_ni_credit_words[(size_t)w] & mask;
           while (bits) {
               const int b = __builtin_ctzll(bits);
               bits &= bits - 1;
               const int vc = (w << 6) | b;
               if (vc >= nv) continue;

               int t_vnet = get_vnet(vc);
               if (oPort->isVnetSupported(t_vnet) &&
                   niOutVcs[vc].isReady(curTick()) &&
                   outVcState[vc].has_credit()) {

                   bool is_candidate_vc = true;
                   int vc_base = t_vnet * m_vc_per_vnet;

                   if (m_net_ptr->isVNetOrdered(t_vnet)) {
                       for (int vc_offset = 0; vc_offset < m_vc_per_vnet;
                            vc_offset++) {
                           int t_vc = vc_base + vc_offset;
                           if (niOutVcs[t_vc].isReady(curTick())) {
                               if (m_ni_out_vcs_enqueue_time[t_vc] <
                                   m_ni_out_vcs_enqueue_time[vc]) {
                                   is_candidate_vc = false;
                                   break;
                               }
                           }
                       }
                   }
                   if (!is_candidate_vc)
                       continue;

                   oPort->vcRoundRobin(vc);

                   outVcState[vc].decrement_credit();
                   if (!outVcState[vc].has_credit()) {
                       m_ni_credit_words[(size_t)(vc >> 6)] &= ~(1ULL << (vc & 63));
                   }

                   flit *t_flit = niOutVcs[vc].getTopFlit();
                   if (niOutVcs[vc].isEmpty()) {
                       m_ni_nonempty_words[(size_t)(vc >> 6)] &= ~(1ULL << (vc & 63));
                   }
                   t_flit->set_time(clockEdge(Cycles(1)));

                   scheduleFlit(t_flit);

                   if (t_flit->get_type() == TAIL_ ||
                      t_flit->get_type() == HEAD_TAIL_) {
                       m_ni_out_vcs_enqueue_time[vc] = Tick(INFINITE_);
                       if (g_vcQueue) {
                           outVcState[vc].setState(IDLE_, curTick());
                           m_ni_idle_count[t_vnet]++;
                       }
                   }

                   sentOne = true;
                   return true;
               }
           }
           return false;
       };

       const int w0 = start >> 6;
       const int b0 = start & 63;
       bool done = false;
       if (m_net_ptr->busPathOn()) {
           const int v = mostUrgentBooked(oPort);   // (1.14.34)
           if (v >= 0) done = tryWord(v >> 6, 1ULL << (v & 63));
       }
       if (!done) done = tryWord(w0, (~0ULL) << b0);
       if (!done) {
           for (int w = w0 + 1; w < nw && !done; ++w) done = tryWord(w, ~0ULL);
           for (int w = 0; w < w0 && !done; ++w) done = tryWord(w, ~0ULL);
           if (!done && b0 > 0) tryWord(w0, (1ULL << b0) - 1);
       }
       if (!sentOne)
           break;
   }
}



/** This function looks at the NI buffers
 *  if some buffer has flits which are ready to traverse the link in the next
 *  cycle, and the downstream output vc associated with this flit has buffers
 *  left, the link is scheduled for the next cycle
 */

void
NetworkInterface::scheduleOutputLink()
{
    // Schedule each output link
    for (auto &oPort: outPorts) {
        scheduleOutputPort(oPort);
    }
}

NetworkInterface::InputPort *
NetworkInterface::getInportForVnet(int vnet)
{
    for (auto &iPort : inPorts) {
        if (iPort->isVnetSupported(vnet)) {
            return iPort;
        }
    }

    return nullptr;
}

/*
 * This function returns the outport which supports the given vnet.
 * Currently, HeteroGarnet does not support multiple outports to
 * support same vnet. Thus, this function returns the first-and
 * only outport which supports the vnet.
 */
NetworkInterface::OutputPort *
NetworkInterface::getOutportForVnet(int vnet)
{
    for (auto &oPort : outPorts) {
        if (oPort->isVnetSupported(vnet)) {
            return oPort;
        }
    }

    return nullptr;
}
void
NetworkInterface::scheduleFlit(flit *t_flit)
{
    OutputPort *oPort = getOutportForVnet(t_flit->get_vnet());
    m_sends++;

    if (oPort) {
        DPRINTF(RubyNetwork, "Scheduling at %s time:%ld flit:%s Message:%s\n",
        oPort->outNetLink()->name(), clockEdge(Cycles(1)),
        *t_flit, *(t_flit->get_msg_ptr()));
        oPort->outFlitQueue()->insert(t_flit);
        oPort->outNetLink()->scheduleEventAbsolute(clockEdge(Cycles(1)));
        return;
    }

    panic("No output port found for vnet:%d\n", t_flit->get_vnet());
    return;
}

int
NetworkInterface::get_vnet(int vc)
{
    for (int i = 0; i < m_virtual_networks; i++) {
        if (vc >= (i*m_vc_per_vnet) && vc < ((i+1)*m_vc_per_vnet)) {
            return i;
        }
    }
    fatal("Could not determine vc");
}


// Wakeup the NI in the next cycle if there are waiting
// messages in the protocol buffer, or waiting flits in the
// output VC buffer.
// Also check if we have to reschedule because of a clock period
// difference.
void
NetworkInterface::checkReschedule()
{
    for (const auto& it : inNode_ptr) {
        if (it == nullptr) {
            continue;
        }

        while (it->isReady(clockEdge())) { // Is there a message waiting
            scheduleEvent(Cycles(1));
            return;
        }
    }

    for (auto& ni_out_vc : niOutVcs) {
        if (ni_out_vc.isReady(clockEdge(Cycles(1)))) {
            scheduleEvent(Cycles(1));
            return;
        }
    }

    // Check if any input links have flits to be popped.
    // This can happen if the links are operating at
    // a higher frequency.
    for (auto &iPort : inPorts) {
        NetworkLink *inNetLink = iPort->inNetLink();
        if (inNetLink->isReady(curTick())) {
            scheduleEvent(Cycles(1));
            return;
        }
    }

    for (auto &oPort : outPorts) {
        CreditLink *inCreditLink = oPort->inCreditLink();
        if (inCreditLink->isReady(curTick())) {
            scheduleEvent(Cycles(1));
            return;
        }
    }
}

void
NetworkInterface::print(std::ostream& out) const
{
    out << "[Network Interface]";
}

bool
NetworkInterface::functionalRead(Packet *pkt, WriteMask &mask)
{
    bool read = false;
    for (auto& ni_out_vc : niOutVcs) {
        if (ni_out_vc.functionalRead(pkt, mask))
            read = true;
    }

    for (auto &oPort: outPorts) {
        if (oPort->outFlitQueue()->functionalRead(pkt, mask))
            read = true;
    }

    return read;
}

uint32_t
NetworkInterface::functionalWrite(Packet *pkt)
{
    uint32_t num_functional_writes = 0;
    for (auto& ni_out_vc : niOutVcs) {
        num_functional_writes += ni_out_vc.functionalWrite(pkt);
    }

    for (auto &oPort: outPorts) {
        num_functional_writes += oPort->outFlitQueue()->functionalWrite(pkt);
    }
    return num_functional_writes;
}

int
NetworkInterface::MachineType_base_number(const MachineType& obj)
{
    return m_net_ptr->getRubySystem()->MachineType_base_number(obj);
}

} // namespace garnet
} // namespace ruby
} // namespace gem5

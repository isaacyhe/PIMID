/*
 * Copyright (c) 2020 Advanced Micro Devices, Inc.
 * Copyright (c) 2008 Princeton University
 * Copyright (c) 2016 Georgia Institute of Technology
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


#ifndef __MEM_RUBY_NETWORK_GARNET_0_GARNETNETWORK_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_GARNETNETWORK_HH__

#include <cassert>
#include <cstdint>
#include <iostream>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "gem5_compat/base/statistics.hh"
#include "gem5_compat/mem/ruby/network/Network.hh"
#include "gem5_compat/mem/ruby/network/fault_model/FaultModel.hh"
#include "gem5_compat/mem/ruby/slicc_interface/Message.hh"
#include "BusPath.hh"
#include "BusPathQueue.hh"
#include "CommonTypes.hh"
#include "gem5_compat/params/GarnetNetwork.hh"

namespace gem5
{

namespace ruby
{

class FaultModel;
class NetDest;

namespace garnet
{

class NetworkInterface;
class Router;
class NetworkLink;
class NetworkBridge;
class CreditLink;

class GarnetNetwork : public Network
{
  public:
    bool busPathOn() const { return m_busPathOn; }   // (1.14.34)
    typedef GarnetNetworkParams Params;
    GarnetNetwork(const Params &p);
    ~GarnetNetwork() = default;

    void init();

    const char *garnetVersion = "3.0";

    // Configuration (set externally)

    // for 2D topology
    int getNumRows() const { return m_num_rows; }
    int getNumCols() { return m_num_cols; }

    // for network
    uint32_t getNiFlitSize() const { return m_ni_flit_size; }
    uint32_t getBuffersPerDataVC() { return m_buffers_per_data_vc; }
    uint32_t getBuffersPerCtrlVC() { return m_buffers_per_ctrl_vc; }
    int getRoutingAlgorithm() const { return m_routing_algorithm; }

    // 1.11.94: the builder's topology name (for
    // refusals), and whether the ring has clockwise ports only (no router
    // has a "West" outport; set in init(), read by SHORTEST).
    std::string getTopologyName() const {
        return m_topology_ptr ? m_topology_ptr->name() : std::string("unknown");
    }
    bool isRingClockwiseOnly() const { return m_ring_cw_only; }

    bool isFaultModelEnabled() const { return m_enable_fault_model; }
    FaultModel* fault_model;


    // Internal configuration
    bool isVNetOrdered(int vnet) const { return m_ordered[vnet]; }
    VNET_type
    get_vnet_type(int vnet)
    {
        return m_vnet_type[vnet];
    }
    int getNumRouters();
    // PIMID 1.11.92 (F4): per-router access for the activity counters.
    Router* getRouterAt(int i) { return m_routers[i]; }
    int get_router_id(int ni, int vnet);

    // Diagnostic: dump every blocked (SA-requesting) input VC and what it is
    // waiting for, to expose a deadlock cycle. See GarnetNetwork.cc.
    void dumpDeadlockState(Tick curTime, const char* tag);

    // Diagnostic: force a next-cycle wakeup on every NI (and router). Used to
    // decide LOST-WAKEUP vs STRUCTURAL deadlock: if poking clears the wedge, a
    // component was asleep with work to do; if not, it is a real resource cycle.
    void pokeAllConsumers();

    // Methods used by Topology to setup the network
    void makeExtOutLink(SwitchID src, NodeID dest, BasicLink* link,
                     std::vector<NetDest>& routing_table_entry);
    void makeExtInLink(NodeID src, SwitchID dest, BasicLink* link,
                    std::vector<NetDest>& routing_table_entry);
    void makeInternalLink(SwitchID src, SwitchID dest, BasicLink* link,
                          std::vector<NetDest>& routing_table_entry,
                          PortDirection src_outport_dirn,
                          PortDirection dest_inport_dirn);

    bool functionalRead(Packet *pkt, WriteMask &mask);
    //! Function for performing a functional write. The return value
    //! indicates the number of messages that were written.
    uint32_t functionalWrite(Packet *pkt);

    // Stats
    void collateStats();
    void regStats();
    void resetStats();
    void print(std::ostream& out) const;

    // Reset entire network to a pristine state (VCs, credits, buffers,
    // event schedules) so it can be reused for a new batch of packets.
    // Does NOT change topology or routing tables.
    void resetNetworkState();

    // increment counters
    void increment_injected_packets(int vnet) { m_packets_injected[vnet]++; }
    void increment_received_packets(int vnet) { m_packets_received[vnet]++; }

    void
    increment_packet_network_latency(Tick latency, int vnet)
    {
        m_packet_network_latency[vnet] += latency;
    }

    void
    increment_packet_queueing_latency(Tick latency, int vnet)
    {
        m_packet_queueing_latency[vnet] += latency;
    }

    void increment_injected_flits(int vnet) { m_flits_injected[vnet]++; }
    void increment_received_flits(int vnet) { m_flits_received[vnet]++; }

    void
    increment_flit_network_latency(Tick latency, int vnet)
    {
        m_flit_network_latency[vnet] += latency;
    }

    void
    increment_flit_queueing_latency(Tick latency, int vnet)
    {
        m_flit_queueing_latency[vnet] += latency;
    }

    void
    increment_total_hops(int hops)
    {
        m_total_hops += hops;
    }

    void update_traffic_distribution(RouteInfo route);
    int getNextPacketID() { return m_next_packet_id++; }

    // (1.14.27, 1.14.34): end-to-end DRAM bus path reservation (path mode)
    struct BusPathOut {
        uint64_t cookie = 0;
        bool booked = false;
        uint64_t enqTick = 0;
        std::shared_ptr<const SimpleMessage::BusSchedule> sched;
    };
    bool initBusPath(uint32_t cfgVcsPerVnet, uint32_t cfgBuffersPerVc);
    bool hasBusPath() const { return m_busPathOn; }
    size_t busPathWaiting() const { return m_busPathOn ? m_busPathQueue.size() : 0; }
    void setBusPathBatch(uint64_t base, double ratio) {
        assert(!m_busPathOn || m_busPathQueue.size() == 0); // (1.14.34): axis must not change while lines wait
        m_busPath.setAxis(base, ratio);
    }
    void pruneBusPath(uint64_t base) { m_busPath.prune(base); }
    void clearBusPath() {
        m_busPathQueue.clear();
        m_busPathQueue.resetStats();
        m_cookieEntry.clear();
        m_busPath.clear();
    }
    void clearBusPathQueue() {
        if (m_busPathOn) {
            m_busPathQueue.clear();
            m_cookieEntry.clear();
        }
    }
    void rebaseBusPathStats() {
        m_busPath.rebaseStats();
        m_busPathQueue.rebaseStats();
    }
    BusPath::Stats busPathStats() const { return m_busPath.stats(); }
    BusPathQueue::Stats busPathQueueStats() const { return m_busPathQueue.stats(); }
    double busPathLaneWork(int routerId, int lane, double last) const {
        return m_busPathQueue.laneWork(m_busPath.busIndexForRouter(routerId), lane, last);
    }
    bool offerBusPath(uint64_t cookie, uint32_t srcEp, uint32_t dstEp, uint64_t dueTick,
                      int dir, int grp, int lane, int flits);
    uint64_t nextBusPathTick() const;
    void dispatchBusPath(uint64_t now, std::vector<BusPathOut>& out);

  protected:
    // Configuration
    int m_num_rows;
    int m_num_cols;
    uint32_t m_ni_flit_size;
    uint32_t m_max_vcs_per_vnet;
    uint32_t m_buffers_per_ctrl_vc;
    uint32_t m_buffers_per_data_vc;
    int m_routing_algorithm;
    bool m_enable_fault_model;
    bool m_ring_cw_only = false;

    // 1.11.94: refuse XY/DOR/SHORTEST on a topology where some hop
    // would need a port the router does not have. Called from init().
    void validateDirectionRouting();

    // Statistical variables
    statistics::Vector m_packets_received;
    statistics::Vector m_packets_injected;
    statistics::Vector m_packet_network_latency;
    statistics::Vector m_packet_queueing_latency;

    statistics::Formula m_avg_packet_vnet_latency;
    statistics::Formula m_avg_packet_vqueue_latency;
    statistics::Formula m_avg_packet_network_latency;
    statistics::Formula m_avg_packet_queueing_latency;
    statistics::Formula m_avg_packet_latency;

    statistics::Vector m_flits_received;
    statistics::Vector m_flits_injected;
    statistics::Vector m_flit_network_latency;
    statistics::Vector m_flit_queueing_latency;

    statistics::Formula m_avg_flit_vnet_latency;
    statistics::Formula m_avg_flit_vqueue_latency;
    statistics::Formula m_avg_flit_network_latency;
    statistics::Formula m_avg_flit_queueing_latency;
    statistics::Formula m_avg_flit_latency;

    statistics::Scalar m_total_ext_in_link_utilization;
    statistics::Scalar m_total_ext_out_link_utilization;
    statistics::Scalar m_total_int_link_utilization;
    statistics::Scalar m_average_link_utilization;
    statistics::Vector m_average_vc_load;

    statistics::Scalar  m_total_hops;
    statistics::Formula m_avg_hops;

    std::vector<std::vector<statistics::Scalar *>> m_data_traffic_distribution;
    std::vector<std::vector<statistics::Scalar *>> m_ctrl_traffic_distribution;

  private:
    GarnetNetwork(const GarnetNetwork& obj);
    GarnetNetwork& operator=(const GarnetNetwork& obj);

    std::vector<VNET_type > m_vnet_type;
    std::vector<Router *> m_routers;   // All Routers in Network
    std::vector<NetworkLink *> m_networklinks; // All flit links in the network
    std::vector<NetworkBridge *> m_networkbridges; // All network bridges
    std::vector<CreditLink *> m_creditlinks; // All credit links in the network
    std::vector<NetworkInterface *> m_nis;   // All NI's in Network
    int m_next_packet_id; // static vairable for packet id allocation

    struct BusPathCacheEntry {
        bool hasBus = false;
        BusPath::Route route;
        std::vector<int> routerIds;
        std::vector<int> reserve;   // (1.14.34): ticks added to the way to each bus behind a router without a bus
        std::shared_ptr<const std::vector<SimpleMessage::BusSchedule::Between>> between; // (1.14.34): routers without a bus -> next hop
    };
    bool m_busPathOn = false;
    BusPath m_busPath;
    BusPathQueue m_busPathQueue; // (1.14.34)
    std::unordered_map<uint64_t, const BusPathCacheEntry*> m_cookieEntry;
    std::vector<BusPathQueue::Out> m_dispatchTmp;
    std::vector<std::vector<std::pair<int, int>>> m_storeIdx; // [router][inport] -> {upStore, dnStore}
    std::vector<std::vector<std::pair<int, int>>> m_portIdx;  // [router][inport] -> {upPort, dnPort}
    std::vector<int> m_niPortIdx;
    std::unordered_map<const NetworkLink*, std::pair<int, int>> m_linkDst;
    std::unordered_map<uint64_t, BusPathCacheEntry> m_busPathCache;
    const BusPathCacheEntry& getOrBuildBusPath_(uint32_t srcEp, uint32_t dstEp);
};

inline std::ostream&
operator<<(std::ostream& out, const GarnetNetwork& obj)
{
    obj.print(out);
    out << std::flush;
    return out;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif //__MEM_RUBY_NETWORK_GARNET_0_GARNETNETWORK_HH__

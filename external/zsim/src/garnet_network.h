/**
 * @file garnet_network.h
 * @brief Multi-topology Garnet-based network model for ZSim
 *
 * Supports 7 built-in topologies (MESH_2D, TORUS_2D, RING, CROSSBAR,
 * FAT_TREE, BUS, H_TREE) plus CUSTOM from file.  Two modes:
 *   - Simple: topology-aware hop counts + M/D/1 queuing contention
 *   - Detailed: cycle-level simulation via libgarnet.a
 */

#ifndef GARNET_NETWORK_H_
#define GARNET_NETWORK_H_

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <set>
#include <chrono>
#include <cmath>
#include <fstream>
#include <deque>
#include <map>
#include <queue>
#include <sched.h>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <functional>
#include <limits>
#include "bank_table.h"
#include "one_line.h"
#include "locks.h"
#include "log.h"
#include "network.h"

#ifdef HAVE_GARNET
#include "TopologyBuilders.hh"
#include "GarnetNetwork.hh"
#include "NetworkInterface.hh"
#include "Router.hh"
#include "BusArbiter.hh"   // (1.14.21): the DRAM buses' counters
#include "CommonTypes.hh"
#include "gem5_compat/mem/ruby/network/MessageBuffer.hh"
#include "gem5_compat/mem/ruby/slicc_interface/Message.hh"
#include "gem5_compat/mem/ruby/system/RubySystem.hh"
#include "gem5_compat/sim/clocked_object.hh"
#endif

// -- Topology and routing enumerations ------------------------

enum class NoCTopology {
    MESH_2D, TORUS_2D, RING, CROSSBAR, FAT_TREE, BUS, H_TREE, CUSTOM
};

enum class NoCRouting {
    XY, DOR, SHORTEST, DIRECT, NCA, TABLE, CUSTOM
};

// -- String <-> enum helpers ------------------------------------

inline NoCTopology parseNoCTopology(const std::string& s) {
    if (s == "MESH_2D")   return NoCTopology::MESH_2D;
    if (s == "TORUS_2D")  return NoCTopology::TORUS_2D;
    if (s == "RING")      return NoCTopology::RING;
    if (s == "CROSSBAR")  return NoCTopology::CROSSBAR;
    if (s == "FAT_TREE")  return NoCTopology::FAT_TREE;
    if (s == "BUS")       return NoCTopology::BUS;
    if (s == "H_TREE")    return NoCTopology::H_TREE;
    if (s == "CUSTOM")    return NoCTopology::CUSTOM;
    warn("[GarnetNetwork] Unknown topology '%s', defaulting to MESH_2D", s.c_str());
    return NoCTopology::MESH_2D;
}

inline std::string nocTopologyStr(NoCTopology t) {
    switch (t) {
        case NoCTopology::MESH_2D:  return "MESH_2D";
        case NoCTopology::TORUS_2D: return "TORUS_2D";
        case NoCTopology::RING:     return "RING";
        case NoCTopology::CROSSBAR: return "CROSSBAR";
        case NoCTopology::FAT_TREE: return "FAT_TREE";
        case NoCTopology::BUS:      return "BUS";
        case NoCTopology::H_TREE:   return "H_TREE";
        case NoCTopology::CUSTOM:   return "CUSTOM";
    }
    return "UNKNOWN";
}

inline NoCRouting parseNoCRouting(const std::string& s) {
    if (s == "XY")       return NoCRouting::XY;
    if (s == "DOR")      return NoCRouting::DOR;
    if (s == "SHORTEST") return NoCRouting::SHORTEST;
    if (s == "DIRECT")   return NoCRouting::DIRECT;
    if (s == "NCA")      return NoCRouting::NCA;
    if (s == "TABLE")    return NoCRouting::TABLE;
    if (s == "CUSTOM")   return NoCRouting::CUSTOM;
    warn("[GarnetNetwork] Unknown routing '%s', defaulting to TABLE", s.c_str());
    return NoCRouting::TABLE;
}

inline std::string nocRoutingStr(NoCRouting r) {
    switch (r) {
        case NoCRouting::XY:       return "XY";
        case NoCRouting::DOR:      return "DOR";
        case NoCRouting::SHORTEST: return "SHORTEST";
        case NoCRouting::DIRECT:   return "DIRECT";
        case NoCRouting::NCA:      return "NCA";
        case NoCRouting::TABLE:    return "TABLE";
        case NoCRouting::CUSTOM:   return "CUSTOM";
    }
    return "UNKNOWN";
}

inline NoCRouting getDefaultRouting(NoCTopology topo) {
    switch (topo) {
        case NoCTopology::MESH_2D:  return NoCRouting::XY;
        case NoCTopology::TORUS_2D: return NoCRouting::DOR;
        case NoCTopology::RING:     return NoCRouting::SHORTEST;
        case NoCTopology::CROSSBAR: return NoCRouting::DIRECT;
        case NoCTopology::FAT_TREE: return NoCRouting::NCA;
        case NoCTopology::BUS:      return NoCRouting::DIRECT;
        case NoCTopology::H_TREE:   return NoCRouting::NCA;
        case NoCTopology::CUSTOM:   return NoCRouting::TABLE;
    }
    return NoCRouting::TABLE;
}

/**
 * NoC activity statistics for McPAT power modeling
 */
struct GarnetStats {
    // Traffic statistics
    uint64_t total_packets = 0;
    /* 1.11.92 (F2): TRUE flits -- ceil(message bits / source port width) per
     * packet, the count Garnet's NetworkInterface actually flitises into. It
     * was "+= 1 per packet", so a 576-bit data message over a 128-bit port
     * (5 flits) was counted as one, and every energy built on it was 5x
     * short. */
    uint64_t total_flits = 0;
    /* Router-to-router LINK hops, per packet (BFS link distance on CUSTOM).
     * Kept as the latency / M/D/1 input it has always been. NOT an energy
     * count: a packet between two endpoints on one router is 0 links but
     * crosses 1 router. */
    uint64_t total_hops = 0;
    /* 1.11.92 (F2): what McPAT charges per access -- one flit through one
     * router. Per packet: (routers crossed) x flits, routers crossed =
     * links + 1 (1 on a BUS/CROSSBAR). */
    uint64_t total_router_traversals = 0;
    uint64_t data_packets = 0;      // injected as MessageSizeType::Data
    uint64_t control_packets = 0;   // injected as MessageSizeType::Control

    // Router activity
    uint64_t buffer_reads = 0;
    uint64_t buffer_writes = 0;
    uint64_t crossbar_traversals = 0;
    uint64_t arbiter_events = 0;

    // Link activity
    uint64_t link_traversals = 0;

    // Timing
    uint64_t total_cycles = 0;
    uint64_t total_latency = 0;

    // Configuration (for power model)
    uint32_t num_routers = 0;
    uint32_t num_rows = 0;
    uint32_t num_cols = 0;
    uint32_t flit_size_bits = 128;
    uint32_t vcs_per_vnet = 4;
    double clock_mhz = 1000.0;

    // Topology / routing info
    std::string topology_name;
    std::string routing_name;

    /* 1.11.92 (F4/F1): per-HIERARCHY-LEVEL traversals (index = tree level,
     * 0 = subarray ... 6 = system root), ROI only.
     *   level_flit_traversals: flits through a router of that level.
     *     Detailed: MEASURED -- the routers' own crossbar counters, summed
     *     by the level the tree builder assigned each router. Analytical:
     *     the tier walk's router visits x flits per packet.
     *   level_passthrough_flit_traversals: the subset through pass-through
     *     routers (< 2 router children), kept apart for the F3 wire pricing.
     *   level_packet_traversals: packets crossing a router of that level,
     *     from the path walk (detailed) or the tier walk (analytical); the
     *     detailed value is a cross-check on the measured flits.
     * level_source says which ("measured_crossbar", "tier_walk" or "" when
     * the run has no per-level attribution). */
    uint64_t level_flit_traversals[7] = {0,0,0,0,0,0,0};
    uint64_t level_passthrough_flit_traversals[7] = {0,0,0,0,0,0,0};
    uint64_t level_packet_traversals[7] = {0,0,0,0,0,0,0};
    uint64_t level_buffer_reads[7] = {0,0,0,0,0,0,0};
    uint64_t level_buffer_writes[7] = {0,0,0,0,0,0,0};
    uint32_t level_routers[7] = {0,0,0,0,0,0,0};
    uint32_t level_branch_routers[7] = {0,0,0,0,0,0,0};
    /* 1.12.18: per-level LINK flit traversals, for the link-wire pricing.
     * A router-to-router edge of the tree belongs to its CHILD router's
     * level (the edge is that router's up-link), so the level of an edge is
     * the level of its deeper end. Detailed: from the per-packet path walk;
     * analytical: from the tier walk. link_traversals_unattributed is what
     * the global link_traversals counted but no tree level could take (a
     * non-tree topology, a router with no level, the off-die HOST_MC rung);
     * link_traversals_overattributed is the opposite mismatch (more path
     * edges than the hop count said). On a well-formed tree both are 0 and
     * the per-level sum equals link_traversals exactly. */
    uint64_t level_link_flit_traversals[7] = {0,0,0,0,0,0,0};
    /* (1.12.232): the measured router flits of each level by the routers' port
     * count (input ports: parent, router children, endpoint interfaces), and
     * the flits through the network interfaces of each level ("elevel"),
     * injected + ejected -- the per-class activity the power model prices. */
    static constexpr uint32_t kClassPortsMax = 256;   // (1.12.262): every port count (the power model's bound)
    uint64_t level_class_flits[7][kClassPortsMax + 1] = {};
    uint64_t level_ni_flits[7] = {0,0,0,0,0,0,0};
    /* (1.12.143): flit traversals of the in-die fabric's node links (MESH_2D / RING
     * node <-> node, CROSSBAR node <-> hub), counted by the analytical tier
     * walk apart from the tree up-links above. */
    uint64_t indie_grid_link_flit_traversals = 0;
    uint64_t link_traversals_unattributed = 0;
    uint64_t link_traversals_overattributed = 0;
    /* 1.12.18 (HBM TSV layout): flit x DIE-BOUNDARY crossings
     * per level (the edge's child level, as above): a transfer from a PE on
     * core die a to the hub and up to core die b crosses a + b boundaries,
     * under the stated channel-to-die layout. tsv_dies_hist[n] = packets
     * that crossed n boundaries (n >= 64 in the last bucket), counted only
     * when the layout is known (stack_layout). */
    uint64_t level_tsv_die_crossings[7] = {0,0,0,0,0,0,0};
    uint64_t tsv_dies_hist[65] = {};
    bool stack_layout = false;
    std::string level_source;
    // Measured whole-network totals from the Garnet routers (detailed only).
    uint64_t measured_crossbar_flits = 0;
    uint64_t measured_buffer_reads = 0;
    uint64_t measured_buffer_writes = 0;
    uint32_t data_msg_bits = 576;
    uint32_t control_msg_bits = 64;
};


/**
 * Garnet-based network for ZSim (inherits from Network)
 *
 * Supports 7 built-in topologies + CUSTOM.  Two modes:
 *   1. Simple: pre-computed hop counts + M/D/1 queuing (fast)
 *   2. Detailed: cycle-level simulation via Garnet library
 */
class GarnetNetwork : public Network {
private:
    // -- Topology configuration -------------------------------
    NoCTopology topology_;
    NoCRouting routing_;
    uint32_t numRows_;
    uint32_t numCols_;
    uint32_t numNodes_;

    // -- Latency parameters -----------------------------------
    uint32_t routerLatency_;
    uint32_t linkLatency_;
    uint32_t injectionLatency_;
    uint32_t flitSizeBits_;
    uint32_t deadlockThreshold_ = 500000;  // VC-busy cycles before deadlock panic
    double clockMhz_;

    // -- Garnet detailed-mode parameters ----------------------
    uint32_t vcsPerVnet_;
    uint32_t buffersPerVc_;

    // -- Message sizes (bits) --------------------------------
    // Control = request/command messages; Data = response/payload messages.
    // 0 = use defaults (control=64, data=576 for cacheline networks).
    uint32_t controlMsgBits_;
    uint32_t dataMsgBits_;

    // -- Node name -> ID mapping -------------------------------
    std::unordered_map<std::string, uint32_t> nodeMap_;
    bool (*msgTierWalk_)(uint32_t, uint32_t, uint32_t*, uint32_t*, uint32_t*, uint32_t*, bool*, uint32_t*, int*) = nullptr;   // (1.12.234)

    // -- Latency cache (simple mode only) ---------------------
    std::unordered_map<std::string, uint32_t> latencyCache_;

    // -- Mode selection ---------------------------------------
    bool cycleAccurate_;

    // -- Ring directionality ---------------------------------
    bool ringUnidirectional_;

    // -- File paths -------------------------------------------
    std::string customTopoFile_;
    std::string routingTableFile_;

    // -- Custom topology adjacency list (for BFS hop counts) --
    std::vector<std::vector<uint32_t>> customAdj_;
    std::vector<uint32_t> epToRouter_;  // 1.9.36: endpoint id -> attached router id
    uint32_t customRouterCount_ = 0;
    /* 1.11.92 (F2/F4): per-endpoint port width (the "ext" line's width field,
     * the width Garnet's NI flitises at), and per-router tree level / branch
     * flag from the "rlevel" lines main.cpp writes. Parent/depth are the
     * rooted-tree view (ROOT = router 0) used by the per-packet path walk. */
    std::vector<uint32_t> epWidth_;
    std::vector<int> routerLevel_;
    std::vector<uint8_t> routerBranch_;
    /* (1.12.231): the links a node built as part of a link replaced ("lseg"
     * lines), on a router's up-link (segOfRouter_) or on an endpoint's link
     * (segOfEp_), in order from the lower end: the level each belongs to, its
     * width (0 = unbounded), its stack die and its parent's level. Each has a
     * service slot of its own in segBusy_ (rebased with edgeBusy_), so the
     * per-level link counts, the link service and the die crossings are those
     * of the links the tree describes. */
    struct LinkSeg { int lv; double bits; int die; int plv; uint32_t slot; };
    std::vector<std::vector<LinkSeg>> segOfRouter_, segOfEp_;
    std::vector<uint64_t> segBusy_;
    uint32_t segCount_ = 0;
    /* (1.12.233): with "buffers rtt", per level the mean credits per VC of the
     * input buffers of the routers built there (-1 = the network's depth) */
    double levelVcDepth_[7] = {-1, -1, -1, -1, -1, -1, -1};
    std::vector<std::vector<uint32_t>> inDepth_;
    /* (1.12.233): the depth policy this network builds with (setDepthPolicy), and the mean credits per VC of the
     * router input buffers the build sized (-1 = every buffer at the network's depth) */
    bool buffersRtt_ = false;
    bool policySet_ = false;   // (1.12.233): setDepthPolicy was called (else the 1.12.229 depth rule, max(buffers, one packet))
    int levelInDepth_[7] = {-1, -1, -1, -1, -1, -1, -1};
    int levelOutDepth_[7] = {-1, -1, -1, -1, -1, -1, -1};
    double meanVcDepth_ = -1;
    std::vector<int> epLevel_;        // (1.12.232): "elevel" lines, -1 = none
    std::vector<uint32_t> rtrPorts_;  // (1.12.232): input ports of each router as built
    std::vector<uint32_t> rtrPortsPriced_;   // (1.12.262): "rports" lines, the port count each router is priced at
    bool segDieKnown_ = false;   // a replaced link carries a stack die: the layout is known
    std::vector<int> routerParent_;
    /* (1.12.171): "rlinkw <router> <bits>": the width of the router's up-link to its parent (0 / absent = unbounded).
     * The link serves one flit of this width per network cycle, both directions together: the capacity the
     * reported link duty is measured against. edgeBusy_[r] is the cycles of service the packets counted so far
     * have put on the up-link of router r (rebased at roi_begin with the other counters). */
    std::vector<double> routerUpBits_;   // bits per network cycle; a fraction where the link's rate is one
    /* The service counters (edgeBusy_, segBusy_, their directions, an epoch's edge and seg loads) count 1/svcUnit_ cycles: 1, or 1024
     * where a link of the file has a fractional rate. */
    uint64_t svcUnit_ = 1;
    std::atomic<uint64_t> roiEndCycle_{UINT64_MAX};   // (1.12.171): UINT64_MAX = no window end yet
    std::vector<uint64_t> edgeBusy_;
    /* (1.14.27) the same per direction (0 up, 1 down): the network gives each direction of a link its own channel, so a link's service time is the larger of
     * the two, not their sum. Kept and used with simulation.det_closed_loop; without it the run time's lower bound takes the sum, as since 1.12.171. */
    std::vector<uint64_t> edgeDirBusy_[2], segDirBusy_[2];
    static void dirAdd_(std::vector<uint64_t>& v, size_t i, uint64_t c) { if (v.size() <= i) v.resize(i + 1, 0); v[i] += c; }
    std::vector<int> routerStackDie_;   // 1.12.18: core die of a chip-slot router ("rdie" lines); -1 / empty = none
    std::vector<int> routerDepth_;
    bool customIsTree_ = false;

    /* (1.12.236): the network's own clock domain. Garnet ticks fabric cycles; the records it replays, the latencies
     * it returns and publishes, and the link service are device cycles. fabNum_ / fabDen_ = fabric clock /
     * device clock, reduced. An injection time goes to the first fabric edge at or after it, and a latency
     * (a duration) back to device cycles rounded up; both conversions are exact integers, made per record and
     * per packet, so nothing accumulates across phases. 1/1 = one clock: no conversion. */
    uint64_t fabNum_ = 1, fabDen_ = 1;
    uint64_t devToFab_(uint64_t c) const {
        return fabNum_ == fabDen_ ? c : (uint64_t)(((unsigned __int128)c * fabNum_ + fabDen_ - 1) / fabDen_);
    }
    uint64_t fabToDev_(uint64_t t) const {
        return fabNum_ == fabDen_ ? t : (uint64_t)(((unsigned __int128)t * fabDen_ + fabNum_ - 1) / fabNum_);
    }

    // -- Statistics -------------------------------------------
    GarnetStats stats_;
    bool roi_rebased_ = false;   // 1.11.90
    uint64_t roiDroppedPackets_ = 0;   // 1.11.92: packets behind the dropped flits
    bool tierWalkUsed_ = false;        // 1.11.92 (F1): analytical counts recorded

#ifdef HAVE_GARNET
    // -- Cycle-accurate Garnet bridge --------------------------
    gem5::ruby::garnet::GarnetNetwork* garnetNet_ = nullptr;
    gem5::ruby::RubySystem* rubySys_ = nullptr;
    std::vector<gem5::ruby::MessageBuffer*> allMsgBufs_;
    std::vector<std::vector<gem5::ruby::MessageBuffer*>> toNetBufs_;
    std::vector<std::vector<gem5::ruby::MessageBuffer*>> fromNetBufs_;
    bool garnetInitialized_ = false;
    gem5::Tick garnetTick_ = 0;

    // -- Concurrent packet tracking for contention modeling ----
    uint64_t nextTag_ = 1;
    // tag -> (dst, injectTime) for packets still in-flight
    std::unordered_map<uint64_t, std::pair<uint32_t, uint64_t>> pendingInfo_;
    // tag -> measured latency for packets that arrived while another thread was waiting
    std::unordered_map<uint64_t, uint32_t> completedPackets_;
    // set of destinations with at least one pending packet (avoids scanning all nodes)
    std::unordered_set<uint32_t> activeDsts_;

    /* 1.11.92 (F4): per-router activity, harvested from the Garnet routers'
     * own counters. *Seen_ is the last raw value read (the counters are
     * cumulative -- see Router.hh); *Tot_ is the ROI-window total. */
    std::vector<double> rtrXbarSeen_, rtrBufRdSeen_, rtrBufWrSeen_;
    std::vector<uint64_t> rtrXbarTot_, rtrBufRdTot_, rtrBufWrTot_;
    std::vector<gem5::ruby::garnet::BusArbiter::DramCounters> busBase_;   // (1.14.21): the DRAM buses' counters at roi_begin
    /* (1.14.21): read the buses' counters at roi_begin; the report is the difference. Caller holds garnetLock_. */
    void snapBusArbitersLocked_() {
        busBase_.clear();
        if (!garnetInitialized_ || !garnetNet_) return;
        const int n = garnetNet_->getNumRouters();
        busBase_.assign((size_t)n, gem5::ruby::garnet::BusArbiter::DramCounters());
        for (int i = 0; i < n; i++) {
            auto* b = dynamic_cast<gem5::ruby::garnet::BusArbiter*>(garnetNet_->getRouterAt(i));
            if (b && b->hasDramRules()) {
                b->resetMaxLate();
                busBase_[(size_t)i] = b->dramCounters();
            }
        }
    }
#endif
    /* (1.14.21): per-level counters of the DRAM's shared buses, and of the routers around them, for both network models
     * (written only when the run has buses: noc.levels_from_part / noc.levels.<level>.kind). Messages by kind that crossed
     * a node of the level are counted at the access (both models); the detailed model's bus time (flits, column slots,
     * turnaround, waiting) is read from the bus arbiters, the analytical model's from its calendars (noteBusBurst). */
    struct BusLvStats {
        std::atomic<uint64_t> reqRd{0}, reqWr{0}, reqCtrl{0};   // read-data, write-data and control messages that crossed a node of the level
        std::atomic<uint64_t> flits{0}, dataFlits{0};           // flits they made there (analytical model; the detailed buses count their own)
        std::atomic<uint64_t> slot{0}, turnRw{0}, turnWr{0}, turnRank{0}, wait{0}, waitN{0}, maxWait{0};   // analytical calendars, device cycles
    };
    BusLvStats busLv_[7];
    uint32_t busFine_ = 1;   // (1.14.21): the analytical calendars count in 1/busFine_ device cycle (slot, turnaround, wait, burst time)
    std::map<int, uint64_t> busNodes_[7];   // the analytical calendars' nodes that carried a burst, per level: node -> data flit cycles
    std::mutex busNodesMx_;
    uint32_t busMask_ = 0;
    uint64_t (*busElapsedFn_)() = nullptr;   // the ROI's elapsed device cycles, for the buses' utilisation
    void (*busFlushFn_)() = nullptr;         // books the last phase's data bursts before the report

    // Lock for thread-safe direct Garnet access from multiple PE-MIs
    lock_t garnetLock_;

public:
    /**
     * Full constructor with all topology parameters
     */
    GarnetNetwork(NoCTopology topology, uint32_t rows, uint32_t cols,
                  uint32_t routerLat, uint32_t linkLat,
                  bool cycleAccurate, NoCRouting routing,
                  uint32_t vcsPerVnet, uint32_t buffersPerVc,
                  double clockMhz, uint32_t flitSizeBits,
                  const std::string& customTopoFile = "",
                  const std::string& routingTableFile = "",
                  uint32_t controlMsgBits = 0,
                  uint32_t dataMsgBits = 0,
                  bool ringUnidirectional = false)
        : topology_(topology),
          routing_(routing),
          numRows_(rows), numCols_(cols),
          numNodes_(rows * cols),
          routerLatency_(routerLat), linkLatency_(linkLat),
          injectionLatency_(2),
          flitSizeBits_(flitSizeBits), clockMhz_(clockMhz),
          vcsPerVnet_(vcsPerVnet), buffersPerVc_(buffersPerVc),
          controlMsgBits_(controlMsgBits), dataMsgBits_(dataMsgBits),
          cycleAccurate_(cycleAccurate),
          ringUnidirectional_(ringUnidirectional),
          customTopoFile_(customTopoFile),
          routingTableFile_(routingTableFile)
    {
        // For non-grid topologies, numNodes_ is just num_pes
        // (rows*cols still set for grid topologies)

        // Compute effective num_routers based on topology
        uint32_t num_routers = numNodes_;
        if (topology_ == NoCTopology::BUS) {
            num_routers = 1;
        } else if (topology_ == NoCTopology::FAT_TREE) {
            // k-ary tree: more routers than endpoints
            uint32_t arity = 2;
            uint32_t levels = 1, cap = arity;
            while (cap < numNodes_) { cap *= arity; levels++; }
            num_routers = 0;
            uint32_t lr = (numNodes_ + arity - 1) / arity;
            for (uint32_t l = 0; l < levels; l++) {
                num_routers += lr;
                lr = (lr + arity - 1) / arity;
            }
        } else if (topology_ == NoCTopology::H_TREE) {
            uint32_t levels = 1, cap = 2;
            while (cap < numNodes_) { cap *= 2; levels++; }
            num_routers = (1u << levels) - 1;
        }

        // Initialize stats
        stats_.num_routers = num_routers;
        stats_.num_rows = rows;
        stats_.num_cols = cols;
        stats_.flit_size_bits = flitSizeBits;
        stats_.vcs_per_vnet = vcsPerVnet;
        stats_.clock_mhz = clockMhz;
        stats_.topology_name = nocTopologyStr(topology_);
        stats_.routing_name = nocRoutingStr(routing_);
        // 1.11.92 (F2): the message sizes Garnet flitises (same defaults as
        // gem5_compat Network::m_*_msg_size: control 64 b, data 576 b).
        stats_.data_msg_bits = dataMsgBits_ > 0 ? dataMsgBits_ : 576;
        stats_.control_msg_bits = controlMsgBits_ > 0 ? controlMsgBits_ : 64;

        // Parse custom topology file if needed
        if (topology_ == NoCTopology::CUSTOM && !customTopoFile_.empty()) {
            parseCustomTopologyFile();
#ifdef HAVE_GARNET
            /* (1.12.230): a malformed line (a pipe line for a level no router sits at, ...) is refused here, at
             * construction, with the file and line -- not when the network is first built mid-run. */
            if (cycleAccurate_) {
                try {
                    gem5::ruby::garnet::TopologyBuilders::validateFile(customTopoFile_);
                } catch (const std::exception& e) {
                    fprintf(stderr, "[GarnetNetwork] FATAL: %s\n", e.what());
                    exit(2);
                }
            }
#endif
        }

        info("[GarnetNetwork] Topology: %s, Routing: %s",
             nocTopologyStr(topology_).c_str(),
             nocRoutingStr(routing_).c_str());
        if (topology_ == NoCTopology::MESH_2D || topology_ == NoCTopology::TORUS_2D) {
            info("  Dimensions: %dx%d", rows, cols);
        }
        info("  Router latency: %d cycles, Link latency: %d cycles", routerLat, linkLat);
        info("  VCs/vnet: %d, Buffers/VC: %d", vcsPerVnet, buffersPerVc);
        info("  Clock: %.1f MHz, Flit size: %d bits", clockMhz, flitSizeBits);
        if (controlMsgBits_ > 0 || dataMsgBits_ > 0)
            info("  Message sizes: control=%db, data=%db",
                 controlMsgBits_ > 0 ? controlMsgBits_ : 64,
                 dataMsgBits_ > 0 ? dataMsgBits_ : 576);
        info("  Mode: %s", cycleAccurate ? "detailed" : "simple");
        futex_init(&garnetLock_);
        futex_init(&batchLock_);
        // 1.9.0 deterministic epoch-frozen feedback (thread-MPI). E_phases is the
        // epoch length in phases; larger = looser barrier / more lag, 1 = per-phase.
        futex_init(&epochLock_);
        {
            const char* e = getenv("PIMID_DET_EPOCH_PHASES");
            if (e && atoi(e) > 0) detEpochPhases_ = (uint32_t)atoi(e);
        }
        info("[EpochFeedback] det-epoch-frozen NoC pricing table init: "
             "E_phases=%u (thread-MPI deterministic measured feedback; "
             "PIMID_MPI_ANALYTICAL_PRICING=1 restores the analytical override)",
             detEpochPhases_);
    }

    /**
     * Legacy constructor (MESH_2D only, backward-compatible)
     */
    GarnetNetwork(uint32_t rows, uint32_t cols,
                  uint32_t routerLat = 1, uint32_t linkLat = 1,
                  bool cycleAccurate = false,
                  double clockMhz = 1000.0, uint32_t flitSizeBits = 128)
        : GarnetNetwork(NoCTopology::MESH_2D, rows, cols,
                        routerLat, linkLat, cycleAccurate,
                        NoCRouting::XY, 4, 4, clockMhz, flitSizeBits)
    {}

    // -- Accessors --------------------------------------------

    NoCTopology getTopology() const { return topology_; }
    NoCRouting  getRouting()  const { return routing_; }
    void setDeadlockThreshold(uint32_t t) { deadlockThreshold_ = t; }
    /* (1.12.236): run the network at its own clock (kHz) against the device clock the records are stamped in. */
    void setFabricClock(uint64_t fabKHz, uint64_t devKHz) {
        if (fabKHz == 0 || devKHz == 0 || fabKHz == devKHz) return;
        uint64_t a = fabKHz, b = devKHz;
        while (b) { const uint64_t t = a % b; a = b; b = t; }
        fabNum_ = fabKHz / a; fabDen_ = devKHz / a;
        stats_.clock_mhz = static_cast<double>(fabKHz) / 1000.0;
        info("  Fabric clock: %.3f MHz against the %.3f MHz device clock (Garnet ticks fabric cycles; %lu:%lu)",
             fabKHz / 1000.0, devKHz / 1000.0, (unsigned long)fabNum_, (unsigned long)fabDen_);
    }
    uint32_t getVcsPerVnet()  const { return vcsPerVnet_; }
    uint32_t getBuffersPerVc() const { return buffersPerVc_; }
    uint32_t getNumNodes()    const { return numNodes_; }
    bool isRingUnidirectional() const { return ringUnidirectional_; }
    bool isCycleAccurate()    const { return cycleAccurate_; }
    /* (1.12.246): a flat fabric (MESH_2D, TORUS_2D, RING, CROSSBAR, FAT_TREE, BUS): not the tree */
    bool isFlatTopology()     const { return topology_ != NoCTopology::H_TREE && topology_ != NoCTopology::CUSTOM; }

#ifdef HAVE_GARNET
    /**
     * Save the global gem5 tick and set it to this network's Garnet tick.
     * Returns the saved tick so it can be restored with restoreTick().
     * Used when multiple GarnetNetwork instances share the gem5 singleton.
     */
    uint64_t saveAndSetTick() {
        uint64_t saved = gem5::curTickRef();
        gem5::curTickRef() = garnetTick_;
        return saved;
    }

    /**
     * Restore the global gem5 tick to a previously saved value.
     * Must be called after saveAndSetTick() when done with this network.
     */
    void restoreTick(uint64_t savedTick) {
        garnetTick_ = gem5::curTickRef();
        gem5::curTickRef() = savedTick;
    }
#endif

    // -- Node registration ------------------------------------

    // Lowest node id not yet bound to any endpoint (for collision-free
    // assignment of non-numeric / auto-named endpoints). Co-located numeric
    // endpoints (l1d-3, l1i-3, l2-3 all at core 3) intentionally share a node,
    // so a "taken" id is fine for numeric names -- we only need a free slot for
    // the hash-free fallback below.
    uint32_t nextFreeNodeId() const {
        uint32_t cap = (numNodes_ > 0) ? numNodes_ : ((uint32_t)nodeMap_.size() + 1);
        std::unordered_set<uint32_t> used;
        for (const auto& kv : nodeMap_) used.insert(kv.second);
        for (uint32_t i = 0; i < cap; i++)
            if (!used.count(i)) return i;
        return cap > 0 ? cap - 1 : 0;   // all slots taken (shouldn't happen)
    }

    void registerNode(const char* name, uint32_t nodeId) {
        if (nodeMap_.find(name) != nodeMap_.end()) return;  // idempotent
        if (numNodes_ > 0 && nodeId >= numNodes_) {
            // Out of range: a real wiring/sizing error. Do NOT silently wrap
            // (that would alias this endpoint onto an unrelated node). Warn
            // loudly and bind to a free slot so the mis-wire is visible.
            uint32_t fixed = nextFreeNodeId();
            warn("[GarnetNetwork] endpoint '%s' node id %u out of range "
                 "(numNodes=%u) -- NoC undersized; bound to free node %u",
                 name, nodeId, numNodes_, fixed);
            nodeId = fixed;
        }
        nodeMap_[name] = nodeId;
    }

    /* 1.11.94: strict endpoint naming,
     * selected by PIMID_NOC_STRICT_NODE_NAMES=1 (default OFF = the 1.11.93
     * binding, because the strict binding moves numbers -- see below).
     *
     * The plugin prices every MPI message with getRTT(to_string(src_pe),
     * to_string(dst_pe)). A purely numeric name ("3") has no '-'/'_' and fell
     * to nextFreeNodeId(), so PE ids were bound to nodes in the order ranks
     * first communicated (getRTT("3","0") on an empty map bound 3 -> node 0
     * and 0 -> node 1). Strict mode binds a numeric name to its own id
     * (refusing an id outside the network) and REFUSES an unknown name with
     * no numeric index instead of handing it an arbitrary free node.
     *
     * Why it is OFF by default (results stay as they were): the corpus' thread-MPI cells
     * (165 MPI configs with noc.model detailed, 20 analytical) price every
     * message through these numeric names, so binding them to their own ids
     * changes the probed RTT whenever first-contact order differed from PE
     * order; and co-sim host caches resolve non-numeric parents ("host-xbar",
     * "mem-splitter") on the device network, which strict mode refuses until
     * the host caches are detached from it (main.cpp/init.cpp). */
    static bool strictNodeNames() {
        static const bool on = [] {
            const char* e = getenv("PIMID_NOC_STRICT_NODE_NAMES");
            return e && e[0] && e[0] != '0';
        }();
        return on;
    }

    void autoRegisterNode(const char* name) {
        std::string s(name);
        if (strictNodeNames()) {
            bool allDigits = !s.empty() &&
                s.find_first_not_of("0123456789") == std::string::npos;
            if (allDigits) {
                unsigned long id = std::stoul(s);
                if (numNodes_ > 0 && id >= numNodes_)
                    panic("[GarnetNetwork] endpoint '%s' names node %lu but the "
                          "network has %u nodes; size the NoC to cover every PE "
                          "id that communicates", name, id, numNodes_);
                registerNode(name, (uint32_t)id);   // a PE id IS its node
                return;
            }
        }
        // Accept '-' or '_' before a numeric node index (e.g. "l1d-3", "mem_12").
        size_t pos = s.find_last_of("-_");
        if (pos != std::string::npos) {
            try {
                uint32_t id = std::stoul(s.substr(pos + 1));
                registerNode(name, id);   // numeric suffix names the intended node
                return;
            } catch (const std::exception&) { /* non-numeric -> fall through */ }
        }
        if (strictNodeNames())
            panic("[GarnetNetwork] endpoint '%s' is not registered and carries "
                  "no node index; it would have been bound to an arbitrary free "
                  "node. Register it at its node (registerNode) or keep it off "
                  "this network", name);
        // Non-numeric name (e.g. "pe-mc-splitter"): assign the next FREE node id.
        // The old hash%%N could silently alias two distinct endpoints onto one
        // node; sequential free assignment guarantees a unique, valid mapping.
        registerNode(name, nextFreeNodeId());
    }

    // -- Main interface ---------------------------------------

    /* 1.12.22: getRTT runs under garnetLock_. A cycle-accurate query resets the
     * whole network and drives the process-global gem5 EventQueue
     * (getCycleAccurateLatency -> resetGarnetState, whose contract is "caller
     * holds garnetLock_"), and an unknown name inserts into nodeMap_. The
     * thread-MPI sender's pricing probe (getRTTProbe in its counted default)
     * came here from its own vcpu thread with no lock, concurrently with the
     * phase-barrier batch drain, the barrier's accessNetwork and the
     * receivers' locked probes: the event queue and the message buffers were
     * mutated by two threads at once (cosim_DDR5_mpi_bfs: "malloc(): unaligned
     * tcache chunk detected", "double free or corruption", QEMU internal
     * SIGSEGV, preceded by "[GarnetNetwork] Drain timeout"; 6 of 6 runs). */
    uint32_t getRTT(const char* src, const char* dst) override {
        futex_lock(&garnetLock_);
        const uint32_t rtt = getRTTLocked_(src, dst);
        futex_unlock(&garnetLock_);
        return rtt;
    }
    /* A cache request's round trip: the request is a control message (noc.control_msg_bits), the line a data message, as an
     * element's own memory access is priced. getRTT prices both ways as a line. */
    uint32_t getLineRTT(const char* src, const char* dst) override {
        futex_lock(&garnetLock_);
        const uint32_t both = getRTTLocked_(src, dst);
        const uint32_t s = nodeMap_[src], d = nodeMap_[dst];
        uint32_t req;
        if (cycleAccurate_) {
            req = getCycleAccurateLatency(s, d, false, true);
#ifdef HAVE_GARNET
            resnapRouterCountersLocked_();
#endif
        } else {
            req = getAnalyticalLatency(s, d, false, true);
        }
        futex_unlock(&garnetLock_);
        return both - both / 2 + req;
    }
    /* (1.12.234): getRTT for an analytical MPI message of `packets` cache-line
     * packets: the same RTT from the same latency cache (the timing is
     * getRTT's), and every message's packets counted -- getRTT alone counts
     * one packet, at the first message of a pair (the cache miss). A
     * cycle-accurate network: getRTT. */
    uint32_t getRTTMessage(const char* src, const char* dst, uint32_t packets) {
        if (cycleAccurate_) return getRTT(src, dst);
        futex_lock(&garnetLock_);
        const size_t cached = latencyCache_.size();
        const uint32_t rtt = getRTTLocked_(src, dst);
        const bool counted = latencyCache_.size() > cached;   // the miss counted the message's first packet
        const uint64_t more = (uint64_t)std::max(1u, packets) - (counted ? 1u : 0u);
        if (more && topology_ != NoCTopology::CUSTOM) {
            const uint32_t s = nodeMap_[src], d = nodeMap_[dst];
            countMessagePackets_(s, d, getHopCount(s, d), more);
        }
        futex_unlock(&garnetLock_);
        return rtt;
    }
    uint32_t getRTTLocked_(const char* src, const char* dst) {
        if (nodeMap_.find(src) == nodeMap_.end()) autoRegisterNode(src);
        if (nodeMap_.find(dst) == nodeMap_.end()) autoRegisterNode(dst);

        std::string key = std::string(src) + " " + dst;
        auto it = latencyCache_.find(key);
        if (it != latencyCache_.end()) {
            return it->second;
        }

        uint32_t srcId = nodeMap_[src];
        uint32_t dstId = nodeMap_[dst];

        uint32_t latency;
        if (cycleAccurate_) {
            latency = getCycleAccurateLatency(srcId, dstId);
        } else {
            latency = getAnalyticalLatency(srcId, dstId);
        }

        uint32_t rtt = 2 * latency;

        // Don't cache cycle-accurate results (they depend on dynamic state)
        if (!cycleAccurate_) {
            latencyCache_[key] = rtt;
        }

        stats_.total_packets++;
        return rtt;
    }

    /* 1.11.94: an RTT PROBE for traffic that
     * is already recorded elsewhere. The thread-MPI detailed path puts each
     * message's packets into the batch replay (recordBatchAccess) and then
     * asks getRTT for the latency; on a cycle-accurate network that query
     * injects one more packet, after a full reset, and counts it through
     * countPacket_, stats_.total_packets/total_latency and the routers'
     * measured crossbar/buffer counters -- so each message was counted once
     * by the replay and once more per send AND per receive probe.
     *
     * With PIMID_NOC_PROBE_UNCOUNTED=1 the probe returns the same zero-load
     * latency (same reset, same injection, same drain) but counts nothing:
     * no countPacket_, no total_packets/total_latency, and the routers'
     * counters are re-snapped after the probe so its traversals are not
     * harvested. Default OFF = the 1.11.93 behaviour: removing the phantom
     * packets moves the NoC counters and NoC energy of every corpus MPI cell
     * with noc.model detailed (165 configs), which needs a default change of its own. */
    static bool probeUncounted() {
        static const bool on = [] {
            const char* e = getenv("PIMID_NOC_PROBE_UNCOUNTED");
            return e && e[0] && e[0] != '0';
        }();
        return on;
    }

    /* 1.11.97: `uncounted` forces the uncounted
     * probe regardless of PIMID_NOC_PROBE_UNCOUNTED. The MPI receiver passes
     * it: its message is injected by the sender alone, so its pricing probe
     * must add no packet in either knob setting (same latency either way). */
    uint32_t getRTTProbe(const char* src, const char* dst, bool uncounted = false) {
        if ((!probeUncounted() && !uncounted) || !cycleAccurate_) return getRTT(src, dst);
        futex_lock(&garnetLock_);   // 1.12.22: nodeMap_ is shared (see getRTT)
        if (nodeMap_.find(src) == nodeMap_.end()) autoRegisterNode(src);
        if (nodeMap_.find(dst) == nodeMap_.end()) autoRegisterNode(dst);
        uint32_t srcId = nodeMap_[src];
        uint32_t dstId = nodeMap_[dst];
        futex_unlock(&garnetLock_);
#ifdef HAVE_GARNET
        /* Serialised with the batch replay: the probe resets the network and
         * re-snaps the router counters, which must not interleave with a
         * drain that is accumulating real traffic. */
        futex_lock(&garnetLock_);
        uint32_t latency = getCycleAccurateLatency(srcId, dstId, false);
        resnapRouterCountersLocked_();
        futex_unlock(&garnetLock_);
#else
        uint32_t latency = getAnalyticalLatency(srcId, dstId, false);
#endif
        return 2 * latency;
    }

    /* 1.11.97: the analytic-model RTT for a message
     * whose packets are counted elsewhere (by its sender), counting nothing.
     * Same endpoint binding and same latency cache as getRTT, so the MPI
     * receiver sees exactly the RTT its sender's getRTT priced and cached
     * (the send op always precedes the matching receive op), without the
     * total_packets++ / countPacket_ that getRTT adds. Analytic network only;
     * a cycle-accurate network has getRTTProbe for this. */
    uint32_t getRTTAnalyticUncounted(const char* src, const char* dst) {
        futex_lock(&garnetLock_);   // 1.12.22: nodeMap_ / latencyCache_ are shared with getRTT
        if (nodeMap_.find(src) == nodeMap_.end()) autoRegisterNode(src);
        if (nodeMap_.find(dst) == nodeMap_.end()) autoRegisterNode(dst);
        std::string key = std::string(src) + " " + dst;
        auto it = latencyCache_.find(key);
        const uint32_t v = (it != latencyCache_.end()) ? it->second
                                                       : 2 * getAnalyticalLatency(nodeMap_[src], nodeMap_[dst], false);
        futex_unlock(&garnetLock_);
        return v;
    }

    // -- Phase-sync injection/dequeue interface -----------------

#ifdef HAVE_GARNET
    /**
     * Ensure Garnet is fully initialized (routers, links, buffers).
     * Must be called before injectMessage/checkMessageReady/dequeueMessage.
     * Safe to call multiple times (no-op if already initialized).
     */
    void ensureInitialized() {
        if (!garnetInitialized_) {
            initGarnetNetwork();
        }
    }

    void injectMessage(uint32_t srcNode, uint32_t vnet,
                        std::shared_ptr<gem5::ruby::Message> msg,
                        uint64_t tick) {
        if (srcNode < toNetBufs_.size() && vnet < toNetBufs_[srcNode].size()) {
            toNetBufs_[srcNode][vnet]->enqueue(msg, tick, uint64_t(1));
        }
    }

    bool checkMessageReady(uint32_t dstNode, uint32_t vnet, uint64_t tick) {
        if (dstNode < fromNetBufs_.size() && vnet < fromNetBufs_[dstNode].size()) {
            return fromNetBufs_[dstNode][vnet]->isReady(tick);
        }
        return false;
    }

    void dequeueMessage(uint32_t dstNode, uint32_t vnet, uint64_t tick) {
        if (dstNode < fromNetBufs_.size() && vnet < fromNetBufs_[dstNode].size()) {
            fromNetBufs_[dstNode][vnet]->dequeue(tick);
        }
    }

    gem5::ruby::MessageBuffer* getFromNetBuf(uint32_t dstNode, uint32_t vnet) {
        if (dstNode < fromNetBufs_.size() && vnet < fromNetBufs_[dstNode].size())
            return fromNetBufs_[dstNode][vnet];
        return nullptr;
    }

    /**
     * Direct per-access Garnet injection from PE-MIs.
     *
     * Thread-safe: acquires garnetLock_.  Does NOT reset network state
     * between calls -- residual buffer/credit state from prior in-flight
     * packets carries over, so back-to-back injections see real network
     * state.  One real, tag-matched packet is injected per call; the
     * tag identifies it for dequeue.  Cross-rank contention (the only
     * concurrency MPI's sequential per-rank sends actually have) is
     * modeled by the shared occupancy table in libpimid_mpi, NOT by any
     * within-rank background traffic.
     *
     * Returns one-way latency in Garnet cycles (caller doubles for RTT).
     */
    uint32_t accessNetwork(uint32_t src, uint32_t dst, uint64_t issueTime) {
        if (src == dst) return 0;
        if (src >= numNodes_ || dst >= numNodes_) {
            return getAnalyticalLatency(src, dst);
        }

        futex_lock(&garnetLock_);

        if (!garnetInitialized_) {
            initGarnetNetwork();
        }

        gem5::curTickRef() = garnetTick_;
        uint64_t injectTime = std::max(devToFab_(issueTime), garnetTick_);   // (1.12.236): fabric cycles

        // Advance to injection time (processes events for in-flight packets)
        while (gem5::curTickRef() < injectTime) {
            if (!gem5::EventQueue::instance().processOneEvent()) {
                gem5::curTickRef() = injectTime;
                break;
            }
        }

        // -- Inject real packet with unique tag -------------------
        uint64_t tag = nextTag_++;
        auto msg = std::make_shared<gem5::ruby::SimpleMessage>(
            src, dst, gem5::ruby::MessageSizeType::Data, gem5::curTickRef());
        msg->setTag(tag);
        toNetBufs_[src][0]->enqueue(msg, gem5::curTickRef(), uint64_t(1));

        // -- Tick until our tagged packet arrives -----------------
        uint64_t maxTick = gem5::curTickRef() + devToFab_(100000);
        uint32_t latCycles = 0;

        while (gem5::curTickRef() < maxTick) {
            // Check if any message is ready at our destination
            if (fromNetBufs_[dst][0]->isReady(gem5::curTickRef())) {
                auto peekMsg = std::dynamic_pointer_cast<
                    gem5::ruby::SimpleMessage>(
                    fromNetBufs_[dst][0]->peekMsgPtr());
                uint64_t pktTag = peekMsg ? peekMsg->getTag() : 0;
                fromNetBufs_[dst][0]->dequeue(gem5::curTickRef());

                if (pktTag == tag) {
                    // Our packet arrived
                    latCycles = static_cast<uint32_t>(
                        fabToDev_(gem5::curTickRef() - injectTime));   // (1.12.236): device cycles
                    break;
                }
                // Older real packet still draining -- discard and keep ticking
                continue;
            }

            if (!gem5::EventQueue::instance().processOneEvent()) {
                gem5::curTickRef()++;
            }
        }

        if (latCycles == 0) {
            // Timeout -- use simple model fallback
            latCycles = getAnalyticalLatency(src, dst);
        }

        // Save garnet time
        garnetTick_ = gem5::curTickRef();

        // Update stats (1.11.92 F2: true flits and router traversals)
        uint32_t hops = getHopCount(src, dst);
        stats_.total_packets++;
        stats_.total_latency += latCycles;
        countPacket_(src, dst, hops, false);

        futex_unlock(&garnetLock_);

        return latCycles;
    }

public:
    /* 1.11.97: the one-way latency of a src->dst
     * packet priced by the hop + M/D/1 analytic model, counting NOTHING
     * (no countPacket_, no total_packets/total_latency) and touching no
     * Garnet state (no reset, no injection, no event processing). The
     * process-mode MPI receiver uses it to price its rendezvous arrival
     * without putting the message on the network a second time: the
     * sender's injection is the message's only traffic. getRTTProbe is not
     * usable there because a cycle-accurate probe resets the network, which
     * would discard the in-flight state of the live accessNetwork path. */
    uint32_t analyticalOneWayUncounted(uint32_t src, uint32_t dst) {
        return getAnalyticalLatency(src, dst, false);
    }

    // -- Phase-level batch: record all PE remote accesses with their
    //    real ZSim cycle timestamps, then replay through Garnet.
    /* 1.11.92 (F2): `ctrl` selects MessageSizeType::Control (control_msg_bits)
     * over Data (data_msg_bits) for the injection. (control messages): a
     * remote PE access records its two messages -- a read: a control request
     * (src -> dst) + a data response (dst -> src); a write: a data request +
     * a control ack -- each flitised and counted at its own size. The MPI
     * message packets stay data. */
    /* (1.14.38) an access to a bank of an SRAM/NVM device: how long it keeps the bank busy, the memory's time without a wait for the bank (lat; least: with the
     * interface's own queue estimate), the bank and its controller; an element's own access: cycles from its issue to the bank and from the bank
     * back, and for a posted write the acknowledgement's */
    struct BankUse { double occ = 0.0; uint32_t lat = 0, least = 0, unit = 0, ctl = 0, entries = 0, toBank = 0, after = 0, ack = 0; bool post = false; uint8_t dma = 0; };
    struct BatchAccess { uint32_t src, dst; uint64_t cycle; uint8_t ctrl = 0; uint32_t busTag = 0; uint8_t req = 0;
        /* (1.14.27) the closed-loop replay: rt 1 = a whole access (request src -> dst, reply back), 2 = one whose reply is not a message of its own;
         * the reply's class and bus tag, the issuing PE, the legs it was charged and the memory's time between them */
        uint8_t rt = 0, rctrl = 0; uint32_t rtag = 0, pe = 0, lq = 0, lr = 0, rem = 0, own = 0, unit = ~0u;   // rem: charged for the memory, its queues included; own: the memory's time alone
        uint64_t dly = 0, ref = 0, mdly = 0; uint32_t take = 0; uint8_t wr = 0; uint64_t mseq = 0; uint8_t local = 0, st = 0; BankUse bk; uint32_t home = ~0u; uint64_t tag = 0; };   // local: an element's own access to an SRAM/NVM bank, no message; (1.14.27): mseq: its record in the DRAM controller's replay (0: none); wr: a store into a memory with a write queue;: what its PE had been delayed and refunded before it, and refunded on it (loopSettle)
   // req: the issuing PE's own message (load pricing)   // (1.14.21): busTag, see SimpleMessage::setBusTag
private:
    std::vector<BatchAccess> phaseBatch_;
    // Published rolling one-way avg latency (lock-free read by all PE threads).
    std::atomic<uint32_t> batchAvgLatency_{0};
    /* 1.11.97: per source-destination pair smoothed one-way
     * latency (numNodes_ x numNodes_, 0 = no sample yet), published per batch
     * the same way batchAvgLatency_ is; read lock-free by the PE interfaces. */
    std::unique_ptr<std::atomic<uint32_t>[]> pairLat_;
    uint32_t pairLatN_ = 0;
    /* (control messages): one plane per message class -- data (cells
     * 0 .. N^2-1, the table it always was) and control (N^2 .. 2 N^2-1) --
     * so a control message and a data message of one pair are priced at their
     * own measured latencies. Keys of the per-pair accumulators carry the
     * class in bit 63 (src << 32 | dst otherwise, as before). */
    static constexpr uint64_t kPairCtrlKey = 1ull << 63;
    size_t pairCells_() const { return 2 * (size_t)pairLatN_ * pairLatN_; }
    size_t pairIdx_(uint32_t src, uint32_t dst, bool ctrl) const { return (ctrl ? (size_t)pairLatN_ * pairLatN_ : 0) + (size_t)src * pairLatN_ + dst; }
    void ensurePairTable_() { if (!pairLat_ && numNodes_ > 0) { pairLatN_ = numNodes_; pairLat_.reset(new std::atomic<uint32_t>[pairCells_()]); for (size_t i = 0; i < pairCells_(); ++i) pairLat_[i].store(0, std::memory_order_relaxed);
        roiLegCnt_.reset(new std::atomic<uint32_t>[pairCells_()]); for (size_t i = 0; i < pairCells_(); ++i) roiLegCnt_[i].store(0, std::memory_order_relaxed); } }
    volatile uint64_t batchLastPhase_ = 0;
    lock_t batchLock_;

    // -- 1.9.0 deterministic epoch-frozen feedback (thread-MPI) --------------
    // Per-epoch FROZEN one-way NoC latency, keyed by epoch = phaseNum / E_phases.
    // Filled by runBatchDrain_ with an INTEGER sum/count reducer over the SET of
    // phase buckets whose phase maps to the epoch (order-free => deterministic,
    // independent of which thread drained which bucket first). Read by PE-MIs via
    // latencyForEpoch(epochOf(access)-1): a keyed table lookup, NOT a rolling-EWMA
    // snapshot -- this is what removes the read-instant nondeterminism (E1).
    struct EpochLatAcc { uint64_t sumLat = 0; uint64_t cnt = 0; };
    std::map<uint64_t, EpochLatAcc> epochAvgLat_;
    /* (1.12.237): thread-MPI per-pair frozen latencies. Per epoch, each sampled pair's integer
     * sum/count (order-free, like epochAvgLat_), and per-epoch snapshots in which each pair
     * holds its mean over the folded epochs (e - W, e], W = noc.mpi_pair_window_epochs (8):
     * a burst's latency stops pricing a pair once it leaves the window. Built on first read;
     * the reader only asks for wholly folded epochs (tmFoldedEpochs). */
    std::map<uint64_t, std::map<uint64_t, std::pair<uint64_t, uint64_t>>> tmPairAcc_;
    std::map<uint64_t, std::vector<uint32_t>> tmSnaps_;
    std::atomic<uint64_t> tmFoldedEpochs_{0};   // epochs [0, n) wholly folded (set at the barrier fold)
    lock_t epochLock_;
    uint32_t detEpochPhases_ = kDefaultDetEpochPhases;   // E_phases (env PIMID_DET_EPOCH_PHASES)
    // Records accumulated but not yet <= the consistent cut. Drained ONLY by
    // the single-threaded barrier fold (foldCompletePhases), never by racing access
    // threads -- so a phase's whole record set is replayed exactly once, together,
    // giving a deterministic per-epoch sample.
    // Kept ALREADY BUCKETED by roiRel-phase. A fold then touches only the
    // leading buckets (those wholly below the cut) and never walks or copies
    // the retained ones: the retained set is the roiRel spread across ranks,
    // which is a workload property and stays large (order 1e6 records for
    // rendezvous-heavy message-passing kernels), so re-scanning it every phase
    // made each barrier callback cost O(backlog) instead of O(new + folded).
    std::map<uint64_t, std::vector<BatchAccess>> pendingByPhase_;

    /* 1.12.18 (OMP NoC: epoch-frozen): shared-memory
     * (single-process) runs price NoC accesses from a table that changes ONLY at
     * the phase barrier. Their records are folded there (foldByCut, the barrier
     * fold thread-MPI uses), each drained phase accumulates into its epoch
     * (epoch = phase / E_phases, integer sum/count per source-destination pair
     * and in total), and when an epoch is complete its means are published
     * (publishCompletedEpochs): a sampled pair takes the epoch's mean, an
     * unsampled pair keeps its last published value, the batch average takes
     * the epoch's mean. An access in epoch k therefore reads epoch k-1's
     * measured latencies (lag one epoch). It used to read a live EWMA updated
     * by whichever access thread drained first, over a batch whose membership
     * depended on host order (run-to-run spread, bfs_omp bimodal). */
    bool frozenPublish_ = false;
    /* 1.12.18 (full mechanism): after the ROI baseline the
     * records carry the core's ROI-relative clock and are folded at the
     * consistent cut; each published epoch keeps a SNAPSHOT of the pair table
     * (cumulative: an unsampled pair keeps its last value), read by epoch key
     * (frozenPairLatency). bootPair_ is the table at the baseline (epochs
     * before the first published one). A record that arrives after its epoch
     * was published joins the next unpublished epoch (counted). */
    struct FrozenSnap { std::vector<uint32_t> pair; uint32_t avg = 0; };
    bool cutAxis_ = false;
    std::map<uint64_t, FrozenSnap> snaps_;
    FrozenSnap bootSnap_;
    bool anyPublished_ = false;
    uint64_t lastPublishedEpoch_ = 0;
    uint64_t lastFoldCut_ = 0;
    uint64_t lateRecs_ = 0, lateEpochPkts_ = 0, staleReads_ = 0, keyedReads_ = 0;
    std::map<uint64_t, std::map<uint64_t, std::pair<uint64_t, uint64_t>>> epochPairAcc_;
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> prevPairAcc_;   // (1.14.21) the previous epoch's per-pair sums, for the damped variant 2
    /* ---- load pricing (the default; simulation.det_load_pricing: false restores the epoch-lagged mean-latency pricing).
     * The measured mean latency of an epoch whose accesses were priced too cheap is a flood's backlog, not the latency
     * of a closed loop (a PE has one access out): charged to the accesses two epochs later it throttles them, the
     * network empties, the next epoch measures an idle network and the cycle repeats. From the epoch's measured load
     * (the busiest link's or bus's service over the epoch, the PEs' own access cycle) a closed-loop price is computed
     * per epoch: the wait at which the offered load equals the capacity (an integral step on the price actually
     * charged), and an overloaded epoch's latencies are published at the pair's unloaded latency plus that wait.
     * An epoch within capacity publishes its measured means unchanged. */
    bool loadPricing_ = []{ const char* d = getenv("PIMID_DET_LOAD_PRICING"); const char* c = getenv("PIMID_DET_CLOSED_LOOP"); return !(d && atoi(d) == 0) && !(c && atoi(c) != 0); }();   // (1.14.27): the closed loop measures what it would estimate
    bool loadDbg_ = (getenv("PIMID_DEBUG_CHECKS") != nullptr);   // the measurement runs (and prints) with the old feedback too
    struct EpochLoad { std::vector<uint64_t> edge, seg, bus; std::map<uint32_t, uint64_t> req; };
    std::map<uint64_t, EpochLoad> epochLoad_;
    std::unordered_map<uint64_t, uint32_t> l0_;     // pair -> the lowest mean any epoch measured for it: its unloaded latency
    /* (1.14.24) pair cell (pairIdx_) -> the ROI accesses' messages on it, counted where an access is charged its network legs
     * (the round trip's report: each access's two messages, not the other traffic a pair carries) */
    std::unique_ptr<std::atomic<uint32_t>[]> roiLegCnt_;
    /* (1.14.24) a pair's unloaded latency: the lowest latency a message of its path group measured on the built network. A group
     * is the pairs of one message class with the same zero-load formula value (the hops' router and link cycles) and the same
     * number of DRAM buses on the path, both directions (a write's data request and a read's data response): the pairs of a group
     * measure one minimum when sampled at all (the bus checks: every well-sampled pair of a group the same cycle count, at a low
     * load and at saturation). Pooled, a pair whose few messages all met a queue (a thread's first or last accesses) does
     * not own an unloaded latency of thousands of cycles. l0_ (the pricing's) is the lower of the pair's own minimum and the
     * formula, which leaves out the routers' pipe stages, the bridges and a message's flits. The idle-pair rule keeps a pair at
     * no less than its group's minimum: at the formula, an idle pair of a lightly loaded network was published below what its
     * messages meet there, and an access's network legs cost next to nothing. (Dev: PIMID_DEV_L0FORMULA=1: the rule at l0_,
     * as the 1.14.24 drafts.) */
    std::unordered_map<uint64_t, uint64_t> pairGrp_;   // pair -> its path group (under epochLock_)
    std::unordered_map<uint64_t, uint32_t> l0obs_;     // path group -> its lowest measured latency (under epochLock_)
    static bool devL0Formula_() { static const bool f = []{ const char* d = getenv("PIMID_DEV_L0FORMULA"); return d && atoi(d) != 0; }(); return f; }
    uint64_t grpOf_(uint64_t key) {   // under epochLock_
        const auto g = pairGrp_.find(key);
        if (g != pairGrp_.end()) return g->second;
        const uint32_t ps = (uint32_t)((key >> 32) & 0x7fffffffu), pd = (uint32_t)(key & 0xffffffffu);
        uint64_t nb = 0;
        thread_local std::vector<uint32_t> path;
        if (garnetNet_ && pathRouters_(ps, pd, path))
            for (uint32_t r : path) {
                auto* b = dynamic_cast<gem5::ruby::garnet::BusArbiter*>(garnetNet_->getRouterAt((int)r));
                if (b && b->hasDramRules()) nb++;
            }
        const uint64_t gk = (key & kPairCtrlKey) | (std::min<uint64_t>(nb, 255) << 40) | (uint64_t)zeroLoad_(key);
        pairGrp_.emplace(key, gk);
        return gk;
    }
    uint32_t measuredL0_(uint64_t key) {   // under epochLock_: the pair's group's lowest measured latency (the formula for a group not measured)
        const auto o = l0obs_.find(grpOf_(key)); if (o != l0obs_.end()) return o->second;
        return zeroLoad_(key);
    }
    uint32_t idleFloor_(uint64_t key) {   // under epochLock_
        if (!devL0Formula_()) { const auto o = l0obs_.find(grpOf_(key)); if (o != l0obs_.end()) return o->second; }
        const auto l = l0_.find(key);
        return l != l0_.end() ? l->second : zeroLoad_(key);
    }
    std::map<uint64_t, double> chargedWait_;        // epoch -> record-weighted mean excess over the unloaded latency the published price carries
    std::vector<uint64_t> loadLastEdge_, loadLastSeg_, loadLastBus_;
    uint64_t epochDevCycles_ = 0, tmPricedUpTo_ = 0;
    std::set<uint64_t> floodEpochs_;   // the epochs priced from the model (overloaded, or still carrying a backlog); epochLock_
    double loadBacklog_ = 0.0;   // the bottleneck's unserved work (network cycles) an overloaded epoch left behind: the replay carries it into the next epochs' latencies
    /* (1.14.24, load pricing) the buses' real backlog: after each drained batch, how far the busiest bus lane's next free cycle
     * lies past the batch's last record (device cycles; the lanes keep their state on the simulated axis); -1 = no bus lane */
    double busLag_ = -1.0;
    /* (1.14.24) the issuing PEs' own cycles without their charged network wait (each from the gap to its previous request less
     * the excess the table charged then), kept across epochs: a PE a long wait has parked still offers its load when it returns */
    struct SrcBase { uint64_t lastCycle = 0; int64_t lastEp = -1; double sum = 0.0; uint32_t n = 0; int64_t sumEp = -1; double base = -1.0; int64_t seen = -1; uint32_t dst = 0;
                     std::deque<std::pair<int64_t, double>> ep; };   // ep: the per-epoch estimates of the last 16 epochs; base: their lower quartile
                     /* (a gap after a parked or flooded epoch also carries the DRAM replay's lagged wait and a pair's excess above the
                      * epoch's mean, so the estimates scatter above the PE's own cycle; the least of the noisy means lies below it) */
    std::map<uint32_t, SrcBase> srcBase_;
    double dbgLive_ = 0.0, dbgBase_ = 0.0, dbgDem0_ = 0.0;   // (1.14.24) debug trace only
    std::map<uint64_t, std::unordered_map<uint64_t, uint32_t>> busData_;   // (1.14.24) epoch -> pair -> its messages that were data bursts
    std::unordered_set<uint64_t> heldPairs_;   // (1.14.24) pairs published above their unloaded latency
    double sEff_ = 0.0;              // (1.14.24) the busiest bus's column cycles per request, the last epoch it was the bottleneck
    int64_t busRouter_ = -1, busEpoch_ = -1;   // (1.14.24) that bus (router index) and epoch
    uint64_t lateBatches_ = 0;   // (1.14.24) drained batches whose epoch was already priced (their load: the backlog)
    /* (1.14.24) the old behaviour of each fix, by its key (default off): noc.det_price_integrated_backlog (a: the bottleneck's
     * backlog integrated from the epochs' loads and the price of 1.14.23), noc.det_late_load_next_epoch (d: a batch drained
     * after its epoch was priced adds its load to the next epoch) */
    static bool oldBacklog_() { static const bool v = []{ const char* d = getenv("PIMID_DET_PRICE_INTEGRATED_BACKLOG"); return d && atoi(d) != 0; }(); return v; }
    static bool oldStart_() { static const bool v = []{ const char* d = getenv("PIMID_DET_UNPRICED_START"); return d && atoi(d) != 0; }(); return v; }
    static bool oldLateLoad_() { static const bool v = []{ const char* d = getenv("PIMID_DET_LATE_LOAD_NEXT_EPOCH"); return d && atoi(d) != 0; }(); return v; }
    uint64_t frozenEpochsPublished_ = 0;

    // PIMID_INJ_DUMP census: per-source totals, accumulated under batchLock_ so
    // the sums are order-independent and comparable across runs.
    struct InjCensus { uint64_t n = 0, dstSum = 0, cycSum = 0; };
    std::vector<InjCensus> injCensus_ = std::vector<InjCensus>(1024);

public:

    /**
     * Reset the entire Garnet network to a pristine state for a new batch.
     * Clears EventQueue, all Consumer schedules, all VC states/credits,
     * all flit/credit buffers, and all MessageBuffers.  Resets global tick
     * and garnetTick_ to 0.  Topology and routing tables are preserved.
     */
    void resetGarnetState() {
        if (!garnetInitialized_ || !garnetNet_) return;

        /* 1.11.92 (F4): fold the routers' per-flit counters into the
         * per-router totals BEFORE the reset, and re-read them after it.
         * resetNetworkState() does not zero them today (only resetStats()
         * does, and nothing calls it), so they are cumulative and the harvest
         * takes deltas; the re-read keeps that correct if a future reset
         * does zero them. Caller holds garnetLock_. */
        harvestRouterCountersLocked_();

        // 1. Reset the gem5 Garnet network (routers, NIs, links, EventQueue)
        garnetNet_->resetNetworkState();
        resnapRouterCountersLocked_();

        // 2. Clear all MessageBuffers (toNet and fromNet queues)
        for (auto* mb : allMsgBufs_) {
            mb->clear();
        }

        // 3. Reset garnet tick tracking
        garnetTick_ = 0;
    }

    /**
     * Record a remote access for batch processing.
     * Called from PE-MI on every remote access when Garnet is cycle-accurate.
     * Thread-safe (uses batchLock_).
     */
    void recordBatchAccess(uint32_t src, uint32_t dst, uint64_t cycle,
                           bool ctrl = false, uint32_t busTag = 0, bool req = false) {
        futex_lock(&batchLock_);
        phaseBatch_.push_back({src, dst, cycle, (uint8_t)(ctrl ? 1 : 0), busTag, (uint8_t)(req ? 1 : 0)});
        // PIMID_INJ_DUMP=<path>: order-independent census of everything injected,
        // to separate "the runs execute different accesses" from "the runs bin the
        // same accesses into different phases". Per source node: count, and sums
        // of dst and cycle. Two runs with identical censuses but divergent
        // per-phase membership are a BINNING problem (the phase a record lands in
        // depends on when a thread happened to record it); differing censuses mean
        // the simulated execution itself diverged.
        static const bool injDbg = (getenv("PIMID_INJ_DUMP") != nullptr);
        if (injDbg && src < injCensus_.size()) {
            injCensus_[src].n++;
            injCensus_[src].dstSum += dst;
            injCensus_[src].cycSum += cycle;
        }
        futex_unlock(&batchLock_);
    }

    /** Write the injection census (PIMID_INJ_DUMP). Called at teardown. */
    void dumpInjectionCensus() {
        const char* p = getenv("PIMID_INJ_DUMP");
        if (!p || !p[0]) return;
        FILE* f = fopen(p, "w");
        if (!f) return;
        uint64_t tn = 0, td = 0, tc = 0;
        for (size_t s = 0; s < injCensus_.size(); s++) {
            if (!injCensus_[s].n) continue;
            fprintf(f, "src=%zu n=%lu dstSum=%lu cycSum=%lu\n", s,
                    (unsigned long)injCensus_[s].n,
                    (unsigned long)injCensus_[s].dstSum,
                    (unsigned long)injCensus_[s].cycSum);
            tn += injCensus_[s].n; td += injCensus_[s].dstSum; tc += injCensus_[s].cycSum;
        }
        fprintf(f, "TOTAL n=%lu dstSum=%lu cycSum=%lu\n",
                (unsigned long)tn, (unsigned long)td, (unsigned long)tc);
        fclose(f);
    }

    /** Returns the smoothed average one-way latency from last Garnet batch.
     *  Lock-free read (atomic); safe to call from any PE thread every access. */
    uint32_t getBatchAvgLatency() const {
        return batchAvgLatency_.load(std::memory_order_relaxed);
    }
    /* 1.11.97: this pair's smoothed latency; 0 when no packet of this pair has been replayed yet. */
    uint32_t getPairLatency(uint32_t src, uint32_t dst, bool ctrl = false) const {   // ctrl: the control-message plane (control messages)
        if (!pairLat_ || src >= pairLatN_ || dst >= pairLatN_) return 0;
        return pairLat_[pairIdx_(src, dst, ctrl)].load(std::memory_order_relaxed);
    }

    // -- 1.9.0 epoch-frozen feedback API -------------------------------------
    /* (1.12.187): the default epoch is one phase (it was 4). A burst on a few shared lines, measured in one epoch, was
     * charged to every access of the next one; with 40 000-cycle epochs the charge swung between two states
     * (device OpenMP gemv on HBM3: the 15 workers' reads of two shared lines at 433 or 73 cycles, a run time of
     * 88 066 or 53 660 cycles for the same kernel after a different number of start-up instructions). One-phase
     * epochs follow the load as the DRAM replay's one-phase epochs do (simulation.dram_epoch_cycles). */
    static constexpr uint32_t kDefaultDetEpochPhases = 1;
    uint32_t detEpochPhases() const {
        return detEpochPhases_ > 0 ? detEpochPhases_ : 1;
    }

    /** Single-threaded BARRIER fold on the per-core roiRel axis (called from
     *  EndOfPhaseActions / atSyncFunc while all cores wait at the phase barrier).
     *  Records are stamped on each core's OWN roiRel (curCycle - its roiBaseCycle),
     *  removing the cross-core startup SKEW (rank 0 did init, others spawned fresh)
     *  that the global-numPhases stamp could not align. The caller computes the
     *  CONSISTENT CUT = min roiRel over cores still making progress (finished/parked
     *  cores excluded), read atomically at the barrier -> no blocking spin, no
     *  deadlock. Every pending record with roiRel <= cut is FINAL (no active core
     *  will inject below it), bucketed by roiRel-phase, replayed EXACTLY ONCE
     *  through runBatchDrain_. ONE folder + roiRel axis => deterministic membership.
     */
    void foldByCut(uint64_t cut, uint32_t pl) {
        futex_lock(&batchLock_);
        if (pl > 0) epochDevCycles_ = (uint64_t)pl * (detEpochPhases_ > 0 ? detEpochPhases_ : 1);   // (load pricing)
        uint64_t tmStepTo = ~0ull;
        size_t dbgIn = phaseBatch_.size();
        for (auto& a : phaseBatch_) {
            uint64_t p = (pl > 0) ? a.cycle / pl : 0;
            if (cutAxis_ && (p + 1) * (uint64_t)pl <= lastFoldCut_) lateRecs_++;   // 1.12.18: behind a cut already taken
            pendingByPhase_[p].push_back(a);
        }
        if (cutAxis_ && cut != ~0ull && cut > lastFoldCut_) lastFoldCut_ = cut;
        if (!frozenPublish_ && !bankLoop()) {   // (1.12.237): thread-MPI: epochs whose every phase is below the cut are folded below
            const uint64_t ePl = (uint64_t)(pl > 0 ? pl : 1) * (detEpochPhases_ > 0 ? detEpochPhases_ : 1);
            const uint64_t nE = (cut == ~0ull) ? ~0ull : cut / ePl;
            if (nE > tmFoldedEpochs_.load(std::memory_order_relaxed)) tmFoldedEpochs_.store(nE, std::memory_order_release);
            tmStepTo = nE;
        }
        phaseBatch_.clear();
        // PIMID_FOLD_DEBUG=1: per-fold trace of the consistent cut and the pending
        // backlog, to detect a pinned cut (backlog grows without bound => each fold
        // becomes O(backlog) and the run degrades quadratically).
        static const bool foldDbg = (getenv("PIMID_FOLD_DEBUG") != nullptr);
        static uint64_t foldCalls = 0;
        bool dbgNow = foldDbg && ((foldCalls++ % 100) == 0);
        // Fold a bucket ONLY when its WHOLE roiRel-phase is below the cut
        // (cut >= (p+1)*pl): every active core has passed it, so no more records
        // will land in it. Folding at roiRel <= cut alone would fold a bucket
        // PARTIALLY when the cut lands mid-bucket, splitting a phase's records
        // across two fold-barriers -> each partial replay measures a different
        // contention -> nondeterminism (the phase-3 first-divergence).
        // (p+1)*pl increases with p, so the foldable buckets are exactly the
        // leading ones: stop at the first bucket that is not yet final.
        std::map<uint64_t, std::vector<BatchAccess>> buckets;
        while (!pendingByPhase_.empty()) {
            auto it = pendingByPhase_.begin();
            if ((it->first + 1) * (uint64_t)pl > cut) break;
            buckets.emplace(it->first, std::move(it->second));
            pendingByPhase_.erase(it);
        }
        size_t dbgPend = 0, dbgBuckets = buckets.size();
        futex_unlock(&batchLock_);
        if (dbgNow) {
            for (auto& kv : pendingByPhase_) dbgPend += kv.second.size();
            uint64_t oldestKept = pendingByPhase_.empty()
                                ? 0ull : pendingByPhase_.begin()->second.front().cycle;
            info("[FoldDbg] cut=%lu in=%zu pending=%zu keptBuckets=%zu foldedBuckets=%zu oldestKept=%lu",
                 cut, dbgIn, dbgPend, pendingByPhase_.size(), dbgBuckets,
                 (unsigned long)oldestKept);
        }
        for (auto& kv : buckets) {
            loopEnd_ = pl > 0 ? (kv.first + 1) * (uint64_t)pl : 0;   // (1.14.27): no later record lies before it
            runBatchDrain_(std::move(kv.second), kv.first);
        }
        if (joinUsed_ && buckets.empty() && cut != ~0ull && pl > 0) {   // no record in these phases: the loop, and the memory that waits for it, go on
            futex_lock(&garnetLock_);
            if (loopOn_) { loopEnd_ = cut / pl * pl; std::vector<BatchAccess> none; runLoop_(none, loopEnd_ / pl, false); }
            futex_unlock(&garnetLock_);
        }
        loopEnd_ = 0;
        if (stageMode_ && pl > 0 && cut != ~0ull && cut >= pl) stagePublish_(cut / pl - 1);   // (1.14.27): under the newest phase wholly below the cut
        if (!bankLoop()) tmPriceEpochs_(tmStepTo);   // (load pricing) the thread-MPI epochs the drain just completed
    }

    /* The region's cold start (simulation.roi_start: cold), after the records made before the region were replayed:
     * the measured latencies (per pair, the average, the epochs' accumulators and snapshots) as built, so the region's
     * first epoch is priced at the zero-load latencies, as a network nothing had crossed. The routers themselves start
     * every replay batch empty (resetGarnetState). */
    /* (1.14.27) the closed-loop replay to its end: the records on this clock are complete */
    void loopFlush_(uint64_t phaseNum) {
        if (stageMode_) {   // the packets left (messages of the last phases): to their end, at most 10 M cycles past the last one's time
            std::vector<StageEnd> e;
            futex_lock(&garnetLock_);
            gem5::Tick last = std::max(gem5::curTickRef(), stageDue_.empty() ? gem5::Tick(0) : stageDue_.rbegin()->first.first);
            if (garnetNet_ && garnetNet_->hasBusPath() && garnetNet_->busPathWaiting() > 0) {
                const gem5::Tick bp = (gem5::Tick)garnetNet_->nextBusPathTick();
                if (bp != gem5::MaxTick && bp > last) last = bp;
            }
            const double to = loopBase_ + loopDev_(last) + 1e7; const bool on = stageOn_;
            futex_unlock(&garnetLock_);
            if (on) stageRun(to, e);
            stagePublish_(phaseNum);
            if (on) info("[GarnetNetwork] network stage: %lu legs entered behind the network's clock, %zu packets left; %lu legs after the timed region's end kept out [(1.14.27)]", (unsigned long)stageLate_, stageHeld(), (unsigned long)stagePast_);
            return;
        }
        if ((!closedLoop_ && !bankLoop()) || !loopOn_) return;
        futex_lock(&garnetLock_);
        std::vector<BatchAccess> none;
        runLoop_(none, phaseNum, true);
        futex_unlock(&garnetLock_);
    }
    void coldReset() {
        futex_lock(&garnetLock_); loopClear_(); futex_unlock(&garnetLock_);
        futex_lock(&epochLock_);
        loopWait_.clear(); loopWaitNow_.clear(); loopWaitRaw_.clear();
        if (pairLat_) for (size_t i = 0; i < pairCells_(); ++i) pairLat_[i].store(0, std::memory_order_relaxed);
        batchAvgLatency_.store(0, std::memory_order_relaxed);
        epochAvgLat_.clear(); tmPairAcc_.clear(); tmSnaps_.clear(); epochPairAcc_.clear(); snaps_.clear();
        epochLoad_.clear(); l0_.clear(); l0obs_.clear(); chargedWait_.clear(); tmPricedUpTo_ = 0; loadBacklog_ = 0.0; floodEpochs_.clear(); busLag_ = -1.0; srcBase_.clear(); busData_.clear(); heldPairs_.clear(); sEff_ = 0.0; busRouter_ = busEpoch_ = -1;   // (load pricing)
        bootSnap_ = FrozenSnap();
        anyPublished_ = false; lastPublishedEpoch_ = 0;
        futex_unlock(&epochLock_);
    }
    /* 1.12.18: see frozenPublish_. Set once by the plugin
     * for single-process runs (no thread-MPI, no shared NoC). */
    void setEpochFrozenPublish(bool on) { frozenPublish_ = on; }
    /* 1.12.18: switch to the ROI-relative axis at the
     * first barrier after the ROI baseline (before its fold). */
    bool cutAxis() const { return cutAxis_; }
    void enterCutAxis() {
        futex_lock(&garnetLock_); loopClear_(); futex_unlock(&garnetLock_);   // (1.14.27): another clock
        futex_lock(&epochLock_);
        loopWait_.clear(); loopWaitNow_.clear(); loopWaitRaw_.clear();
        if (bankLoop()) { cutAxis_ = true; futex_unlock(&epochLock_); return; }   // (1.14.45): no pair latencies
        ensurePairTable_();
        bootSnap_.pair.assign(pairCells_(), 0);
        for (size_t i = 0; pairLat_ && i < bootSnap_.pair.size(); ++i) bootSnap_.pair[i] = pairLat_[i].load(std::memory_order_relaxed);
        bootSnap_.avg = batchAvgLatency_.load(std::memory_order_relaxed);
        epochPairAcc_.clear(); epochAvgLat_.clear(); snaps_.clear();
        epochLoad_.clear(); l0_.clear(); l0obs_.clear(); chargedWait_.clear(); loadBacklog_ = 0.0; floodEpochs_.clear(); busLag_ = -1.0; srcBase_.clear(); busData_.clear(); heldPairs_.clear(); sEff_ = 0.0; busRouter_ = busEpoch_ = -1;   // (load pricing)
        anyPublished_ = false; lastPublishedEpoch_ = 0;
        cutAxis_ = true;
        futex_unlock(&epochLock_);
    }
    /* keyed read: the snapshot of epoch e (e < 0: the baseline table). An epoch
     * past the last published one (the cut has not passed it: should not happen
     * at the read lag) reads the last one and is counted (staleReads_). */
    const FrozenSnap* snapFor_(int64_t e) {
        keyedReads_++;
        if (e < 0 || snaps_.empty() || (uint64_t)e < snaps_.begin()->first) return &bootSnap_;
        auto it = snaps_.find((uint64_t)e);
        if (it != snaps_.end()) return &it->second;
        it = snaps_.upper_bound((uint64_t)e);
        if (it == snaps_.end()) staleReads_++;
        --it;
        return &it->second;
    }
    /* (1.12.237): thread-MPI: the pair's frozen one-way latency as of epoch e (its mean over the
     * folded epochs (e - W, e]); 0 = no sample in the window (the caller takes the ladder cost). */
    uint64_t tmFoldedEpochs() const { return tmFoldedEpochs_.load(std::memory_order_acquire); }
    uint32_t tmFrozenPairLatency(uint64_t e, uint32_t src, uint32_t dst, bool ctrl) {
        futex_lock(&epochLock_);
        ensurePairTable_();
        uint32_t v = 0;
        if (pairLatN_ > 0 && src < pairLatN_ && dst < pairLatN_) {
            auto it = tmSnaps_.find(e);
            if (it == tmSnaps_.end()) {
                static const uint64_t W = []{ const char* w = getenv("PIMID_MPI_PAIR_WINDOW"); return (uint64_t)((w && atoi(w) > 0) ? atoi(w) : 8); }();   // noc.mpi_pair_window_epochs
                std::vector<uint32_t> s(pairCells_(), 0);
                std::map<uint64_t, std::pair<uint64_t, uint64_t>> win;
                const uint64_t from = (e + 1 > W) ? e + 1 - W : 0;
                for (auto a = tmPairAcc_.lower_bound(from); a != tmPairAcc_.end() && a->first <= e; ++a)
                    for (const auto& kv : a->second) { auto& w2 = win[kv.first]; w2.first += kv.second.first; w2.second += kv.second.second; }
                for (const auto& kv : win) {
                    const uint32_t ps = (uint32_t)((kv.first >> 32) & 0x7fffffffu), pd = (uint32_t)(kv.first & 0xffffffffu);
                    if (ps >= pairLatN_ || pd >= pairLatN_ || kv.second.second == 0) continue;
                    s[pairIdx_(ps, pd, (kv.first & kPairCtrlKey) != 0)] = (uint32_t)(kv.second.first / kv.second.second);
                }
                it = tmSnaps_.emplace(e, std::move(s)).first;
                while (tmSnaps_.size() > 64) tmSnaps_.erase(tmSnaps_.begin());
            }
            v = it->second[pairIdx_(src, dst, ctrl)];
        }
        futex_unlock(&epochLock_);
        return v;
    }
    uint32_t frozenPairLatency(int64_t e, uint32_t src, uint32_t dst, bool ctrl = false) {   // ctrl: the control plane (control messages)
        futex_lock(&epochLock_);
        const FrozenSnap* s = snapFor_(e);
        uint32_t v = 0;
        if (src < pairLatN_ && dst < pairLatN_ && pairIdx_(src, dst, ctrl) < s->pair.size()) v = s->pair[pairIdx_(src, dst, ctrl)];
        futex_unlock(&epochLock_);
        return v;
    }
    uint32_t frozenAvgLatency(int64_t e) {
        futex_lock(&epochLock_);
        const uint32_t v = snapFor_(e)->avg;
        futex_unlock(&epochLock_);
        return v;
    }
    void frozenCounters(uint64_t& late, uint64_t& lateEp, uint64_t& stale, uint64_t& reads) const {
        late = lateRecs_; lateEp = lateEpochPkts_; stale = staleReads_; reads = keyedReads_;
    }
    bool epochFrozenPublish() const { return frozenPublish_; }
    uint64_t frozenEpochsPublished() const { return frozenEpochsPublished_; }
    /* 1.12.18: publish every epoch whose phases are all
     * <= lastCompletePhase (called single-threaded at the phase barrier, after
     * foldByCut). Order-free integer means => deterministic. */
    void publishCompletedEpochs(uint64_t lastCompletePhase) {
        const uint64_t E = detEpochPhases_ > 0 ? detEpochPhases_ : 1;
        if (lastCompletePhase + 1 < E) return;
        const uint64_t lastEpoch = (lastCompletePhase + 1) / E - 1;   // epochs 0..lastEpoch are complete
        futex_lock(&epochLock_);
        ensurePairTable_();
        /* (1.14.21): simulation.det_feedback_damping, an experiment (default 0 = off = the epoch's own pair means): 1 = a
         * pair's published latency is the mean of its previous published value and this epoch's mean (half-weight
         * update); 2 = the count-weighted mean of this epoch and the one before. */
        static const int damp = []{ const char* d = getenv("PIMID_DET_FEEDBACK_DAMP"); return d ? atoi(d) : 0; }();
        static const bool dbgE = getenv("PIMID_DEBUG_CHECKS") != nullptr;
        while (!epochPairAcc_.empty() && epochPairAcc_.begin()->first <= lastEpoch) {
            auto it = epochPairAcc_.begin();
            priceStep_(it->first, it->second, 2, 2, 0.7, true);   // (load pricing) priced from the epoch two back (pub: the table it publishes)
            uint64_t sum = 0, cnt = 0, pubSum = 0, pubN = 0;
            for (const auto& kv : it->second) {
                sum += kv.second.first; cnt += kv.second.second;
                if (!pairLat_ || kv.second.second == 0) continue;
                const uint32_t ps = (uint32_t)((kv.first >> 32) & 0x7fffffffu), pd = (uint32_t)(kv.first & 0xffffffffu);
                if (ps >= pairLatN_ || pd >= pairLatN_) continue;
                auto& cell = pairLat_[pairIdx_(ps, pd, (kv.first & kPairCtrlKey) != 0)];
                uint32_t nv = (uint32_t)(kv.second.first / kv.second.second);
                if (closedLoop_) { const uint32_t ov = cell.load(std::memory_order_relaxed); if (ov) nv = std::min(ov, nv); }   // (1.14.27): the smallest so far
                if (damp == 1) { const uint32_t ov = cell.load(std::memory_order_relaxed); if (ov) nv = (ov + nv) / 2; }
                else if (damp == 2) {
                    auto pv = prevPairAcc_.find(kv.first);
                    if (pv != prevPairAcc_.end() && pv->second.second)
                        nv = (uint32_t)((kv.second.first + pv->second.first) / (kv.second.second + pv->second.second));
                }
                cell.store(nv, std::memory_order_relaxed);
                pubSum += nv; pubN++;
            }
            if (damp == 2) prevPairAcc_ = it->second;
            if (dbgE) fprintf(stderr, "EPOCHLAT epoch %llu records %llu mean %.1f published pairs %llu pair-mean %.1f damp %d\n", (unsigned long long)it->first,
                              (unsigned long long)cnt, cnt ? (double)sum / (double)cnt : 0.0, (unsigned long long)pubN, pubN ? (double)pubSum / (double)pubN : 0.0, damp);
            if (cnt) batchAvgLatency_.store((uint32_t)(sum / cnt), std::memory_order_relaxed);
            frozenEpochsPublished_++;
            if (cutAxis_) {   // 1.12.18: the epoch's snapshot, read by key
                FrozenSnap& sn = snaps_[it->first];
                sn.pair.resize(pairCells_());
                for (size_t i = 0; i < sn.pair.size(); ++i) sn.pair[i] = pairLat_[i].load(std::memory_order_relaxed);
                sn.avg = batchAvgLatency_.load(std::memory_order_relaxed);
                anyPublished_ = true; lastPublishedEpoch_ = it->first;
                while (snaps_.size() > 16) snaps_.erase(snaps_.begin());
            }
            epochAvgLat_.erase(epochAvgLat_.begin(), epochAvgLat_.upper_bound(it->first));   // not read in this mode
            epochPairAcc_.erase(it);
        }
        futex_unlock(&epochLock_);
    }

    /** Frozen one-way latency for a COMPLETED epoch: the integer mean over the
     *  SET of phase buckets that mapped to it (order-free). 0 => no bucket yet,
     *  caller bootstraps with the static analytical latency (as today). */
    uint32_t latencyForEpoch(uint64_t epoch) {
        futex_lock(&epochLock_);
        uint32_t v = 0;
        auto it = epochAvgLat_.find(epoch);
        if (it != epochAvgLat_.end() && it->second.cnt > 0)
            v = (uint32_t)(it->second.sumLat / it->second.cnt);
        futex_unlock(&epochLock_);
        return v;
    }

private:
    /* (1.12.237): fold one drained phase bucket's per-pair latency totals into its epoch. */
    void foldEpochPairs_(uint64_t phaseNum, const std::map<uint64_t, std::pair<uint64_t, uint32_t>>& pp) {
        if (pp.empty()) return;
        const uint64_t epoch = phaseNum / (detEpochPhases_ > 0 ? detEpochPhases_ : 1);
        futex_lock(&epochLock_);
        auto& acc = tmPairAcc_[epoch];
        for (const auto& kv : pp) { auto& a = acc[kv.first]; a.first += kv.second.first; a.second += kv.second.second; }
        futex_unlock(&epochLock_);
    }
    /* (load pricing) a pair's zero-load latency, device cycles: injection + hops x (router + link) + ejection */
    uint32_t zeroLoad_(uint64_t key) const {
        const uint32_t s = (uint32_t)((key >> 32) & 0x7fffffffu), d = (uint32_t)(key & 0xffffffffu);
        if (s == d || s >= numNodes_ || d >= numNodes_) return 0;
        const uint64_t cyc = (uint64_t)injectionLatency_ * 2 + (uint64_t)getHopCount(s, d) * (routerLatency_ + linkLatency_);
        return (uint32_t)fabToDev_(cyc);
    }
    uint32_t& l0Of_(uint64_t key, uint32_t observed) {
        { const uint64_t gk = grpOf_(key); auto o = l0obs_.find(gk); if (o == l0obs_.end()) l0obs_.emplace(gk, observed); else if (observed < o->second) o->second = observed; }   // (1.14.24)
        auto it = l0_.find(key);
        if (it == l0_.end()) { const uint32_t z = zeroLoad_(key); it = l0_.emplace(key, (z > 0 && z < observed) ? z : observed).first; }
        else if (observed < it->second) it->second = observed;
        return it->second;
    }
    /* (load pricing) the load the batch just drained put on the links and buses, and the PEs that issued it: added to its epoch. */
    void loadAccumulate_(uint64_t phaseNum, const std::vector<BatchAccess>& batch, const std::map<uint64_t, uint32_t>& pairMin) {
        if (closedLoop_ || (!loadPricing_ && !loadDbg_)) return;
        const uint64_t E = detEpochPhases_ > 0 ? detEpochPhases_ : 1;
        futex_lock(&epochLock_);
        for (const auto& kv : pairMin) l0Of_(kv.first, kv.second);
        uint64_t ep = phaseNum / E;
        /* (1.14.24) a batch drained after its epoch was priced: its load is the bottleneck's backlog, not the next epoch's
         * offered load (booked there it made one epoch's load many and the next ones' near none: the price swung with it);
         * noc.det_late_load_next_epoch: as 1.14.23 */
        const bool late = cutAxis_ && anyPublished_ && ep <= lastPublishedEpoch_;
        if (late && oldLateLoad_()) ep = lastPublishedEpoch_ + 1;
        EpochLoad lateL;
        EpochLoad& L = (late && !oldLateLoad_()) ? lateL : epochLoad_[ep];
        for (const auto& a : batch) if (a.req && a.src != a.dst) L.req[a.src]++;
        if (!oldBacklog_()) {   // (1.14.24) each pair's data bursts, in the epoch its latencies are folded into
            uint64_t epB = phaseNum / E;
            if (cutAxis_ && anyPublished_ && epB <= lastPublishedEpoch_) epB = lastPublishedEpoch_ + 1;
            auto& bd = busData_[epB];
            for (const auto& a : batch)
                if (a.busTag && a.src != a.dst) bd[(a.ctrl ? kPairCtrlKey : 0) | ((uint64_t)a.src << 32) | a.dst]++;
        }
        if (!oldBacklog_()) {   // (1.14.24) each PE's own cycle without the wait it was charged (the batch's epoch: the table of two back)
            std::vector<std::pair<uint32_t, uint64_t>> rq; rq.reserve(batch.size());
            std::map<uint32_t, uint32_t> lastDst;
            for (const auto& a : batch) if (a.req && a.src != a.dst) { rq.emplace_back(a.src, a.cycle); lastDst[a.src] = a.dst; }
            std::sort(rq.begin(), rq.end());
            const int64_t be = (int64_t)(phaseNum / E);
            for (const auto& r : rq) {
                SrcBase& sb = srcBase_[r.first];
                if (sb.lastEp >= 0 && r.second >= sb.lastCycle) {
                    double ch = 0.0;   // the excess the previous request was charged: its epoch's table of two back (one back for the region's second epoch, none for its first)
                    const int64_t pe = sb.lastEp, fe = pe >= 2 ? pe - 2 : (pe == 1 && !oldStart_() ? 0 : -1);
                    if (fe >= 0) { auto w = chargedWait_.find((uint64_t)fe); if (w != chargedWait_.end()) ch = w->second; }
                    const double g = std::max(0.0, (double)(r.second - sb.lastCycle) - ch);
                    if (sb.sumEp != be) { sb.sum = 0.0; sb.n = 0; sb.sumEp = be; }
                    sb.sum += g; sb.n++; sb.seen = be;
                    if (sb.ep.empty() || sb.ep.back().first != be) sb.ep.emplace_back(be, sb.sum / sb.n); else sb.ep.back().second = sb.sum / sb.n;
                    while (!sb.ep.empty() && be - sb.ep.front().first >= 16) sb.ep.pop_front();
                    {   // the lower quartile of the per-epoch estimates
                        std::vector<double> v; v.reserve(sb.ep.size());
                        for (const auto& q : sb.ep) v.push_back(q.second);
                        std::sort(v.begin(), v.end()); sb.base = v[v.size() / 4];
                    }
                }
                sb.lastCycle = r.second; sb.lastEp = be;
            }
            for (const auto& kv : lastDst) srcBase_[kv.first].dst = kv.second;
        }
        auto diff = [](const std::vector<uint64_t>& cur, std::vector<uint64_t>& last, std::vector<uint64_t>& acc) {
            if (last.size() < cur.size()) last.resize(cur.size(), 0);
            if (acc.size() < cur.size()) acc.resize(cur.size(), 0);
            for (size_t i = 0; i < cur.size(); ++i) { acc[i] += (cur[i] >= last[i]) ? cur[i] - last[i] : cur[i]; last[i] = cur[i]; }
        };
        for (const auto& a : batch)
            if (a.src != a.dst && a.src < numNodes_ && a.dst < numNodes_) addPathService_(a.src, a.dst, a.ctrl != 0, L.edge, L.seg);
#ifdef HAVE_GARNET
        if (busMask_ && garnetNet_ && garnetInitialized_) {   // the buses' column-rate slots, per lane
            const int n = garnetNet_->getNumRouters();
            std::vector<uint64_t> cur((size_t)n * 8, 0);
            for (int i = 0; i < n; ++i) {
                auto* b = dynamic_cast<gem5::ruby::garnet::BusArbiter*>(garnetNet_->getRouterAt(i));
                if (b && b->hasDramRules()) for (int l = 0; l < 8; ++l) cur[(size_t)i * 8 + (size_t)l] = b->dramLaneSlot(l);
            }
            diff(cur, loadLastBus_, L.bus);
            /* (1.14.24) the buses' real backlog after this batch: the busiest lane's next free cycle past its last record */
            if (!batch.empty()) {
                uint64_t last = 0;
                for (const auto& a : batch) last = std::max<uint64_t>(last, a.cycle);
                double lag = -1.0;
                for (int i = 0; i < n; ++i) {
                    auto* b = dynamic_cast<gem5::ruby::garnet::BusArbiter*>(garnetNet_->getRouterAt(i));
                    if (!b || !b->hasDramRules()) continue;
                    for (int l = 0; l < b->dramLanes(); ++l) {
                        const double w = b->dramPath()
                            ? std::max(garnetNet_->busPathLaneWork(b->get_id(), l, (double)last), b->dramLaneWork(l, (double)last))
                            : b->dramCalendar()
                            ? b->dramLaneWork(l, (double)last)
                            : std::max(0.0, b->dramLaneFree(l) - (double)last);
                        lag = std::max(lag, w);
                    }
                }
                if (lag >= 0.0) busLag_ = std::max(0.0, lag);
            }
        }
#endif
        if (late && !oldLateLoad_()) {   // (1.14.24): the late load's busiest link or segment service joins the modelled backlog
            uint64_t m = 0;
            for (uint64_t v : lateL.edge) m = std::max(m, v);
            for (uint64_t v : lateL.seg) m = std::max(m, v);
            loadBacklog_ += (double)fabToDev_(m / svcUnit_);
            lateBatches_++;
        }
        futex_unlock(&epochLock_);
    }
    /* (load pricing) one epoch's controller step; epochLock_ held. acc: pair -> (sum of latencies, count) of the epoch, rewritten
     * to the published price when the epoch was overloaded. chargedFrom..chargedTo: the epochs back whose published prices
     * this epoch's accesses were charged. gain: the step's share of the distance to the equilibrium price. */
    void priceStep_(uint64_t e, std::map<uint64_t, std::pair<uint64_t, uint64_t>>& acc, int chargedFrom, int chargedTo, double gain, bool pub = false) {
        if (!loadPricing_ && !loadDbg_) return;
        static const bool dbg = (getenv("PIMID_DEBUG_CHECKS") != nullptr);
        const double T = (double)(epochDevCycles_ > 0 ? epochDevCycles_ : 1);   // device cycles
        double u = 0.0, c = T;
        uint64_t nreq = 0, nsrc = 0, mEdge = 0, mSeg = 0, mBus = 0;
        auto it = epochLoad_.find(e);
        if (it != epochLoad_.end()) {
            const EpochLoad& L = it->second;
            for (uint64_t v : L.edge) mEdge = std::max(mEdge, v);
            for (uint64_t v : L.seg) mSeg = std::max(mSeg, v);
            mEdge /= svcUnit_; mSeg /= svcUnit_;
            for (uint64_t v : L.bus) mBus = std::max(mBus, v);
            const uint64_t m = fabToDev_(std::max(mEdge, std::max(mSeg, mBus)));   // the counters count network cycles
            u = (double)m / T;
            nsrc = L.req.size();
            for (const auto& kv : L.req) nreq += kv.second;
            if (nreq) c = T * (double)nsrc / (double)nreq;   // the PEs' own mean access cycle in this epoch
        }
        double wch = 0.0; int nch = 0;
        for (int d = chargedFrom; d <= chargedTo; ++d) {
            if ((int64_t)e - d < 0) continue;
            auto w = chargedWait_.find(e - (uint64_t)d);
            if (w != chargedWait_.end()) { wch += w->second; ++nch; }
        }
        if (nch) wch /= nch;
        static const double kUStar = 0.97, kUCap = 1.0;
        double pi = wch + gain * c * (u / kUStar - 1.0);
        if (pi < 0.0) pi = 0.0;
        if (pi > T) pi = T;
        /* the replay carries the bottleneck's backlog from an overloaded epoch into the following ones: their measured latencies
         * include it although their own load is within capacity. An epoch is priced from the model while the backlog lasts. */
        const double backlogIn = loadBacklog_;
        loadBacklog_ = std::max(0.0, loadBacklog_ + u * T - T);
        bool cap = loadPricing_ && (u > kUCap || backlogIn > 0.05 * T);
        /* (1.14.24) a bus the bottleneck: priced at the wait the accesses of the epoch that reads this table (two on) meet on it.
         * A saturated bus's arrivals meet a queue as long as their wait (Little's law), so the price P leaves the bus the backlog
         * it charges: the PEs' offered load sum_i s / (base_i + P) (s: the bus's column cycles per request; base_i: PE i's own
         * cycle without its network wait, the lower quartile of its per-epoch estimates, every PE seen in the last 16 epochs:
         * a PE a wait has parked offers its load again when it returns) moves the backlog the epoch begins with (S, the lanes' next free cycle past the drained records,
         * carried through the epoch in between at the table it is charged) to P: sum_i s / (base_i + P) = 1 + (P - S) / T, one
         * root, 0 when the bus keeps up at no wait. P is at most one epoch (a longer wait is charged by the next epochs' tables).
         * A pair through that bus is published at its zero-load latency plus P times the share of its messages that are data
         * bursts (the bus holds those only: a control message -- a read's request, a write's acknowledgement -- crosses its
         * router but not its lanes, so the access pays the price once). A pair with no traffic in the epoch is published at no
         * more than the epoch's price (a data pair through the priced bus at L0 + P): the wait an empty pair kept from an
         * earlier epoch -- a flood's, a price since dropped -- is not the wait its next access meets. The backlog integrated from the
         * epochs' loads (1.14.23) drifted from the lanes and its price, from the epoch's own utilisation, left the PEs 0.97 of
         * the bus with a backlog that never drained. noc.det_price_integrated_backlog: as 1.14.23. */
        double S = -1.0, Sp = -1.0;
        bool busPriced = false;
        int64_t bR = -1;
        if (loadPricing_ && !oldBacklog_() && busLag_ >= 0.0) {
            if (it != epochLoad_.end() && mBus > 0 && mBus >= mEdge && mBus >= mSeg && nreq > 0) {
                const auto& bv = it->second.bus;
                uint64_t bm = 0; size_t bi = 0;
                for (size_t i = 0; i < bv.size(); ++i) if (bv[i] > bm) { bm = bv[i]; bi = i; }
                busRouter_ = (int64_t)(bi / 8); busEpoch_ = (int64_t)e;
                sEff_ = (double)fabToDev_(mBus) / (double)nreq;
            }
            if (busRouter_ >= 0 && (int64_t)e - busEpoch_ < 16 && sEff_ > 0.0) {
                bR = busRouter_;
                std::vector<double> bs;
                for (const auto& kv : srcBase_) {
                    const SrcBase& sb = kv.second;
                    if (sb.base < 0.0 || sb.seen < 0 || (int64_t)e - sb.seen >= 16) continue;
                    thread_local std::vector<uint32_t> path;
                    if (!pathRouters_(kv.first, sb.dst, path) || std::find(path.begin(), path.end(), (uint32_t)bR) == path.end()) continue;
                    bs.push_back(std::max(1.0, sb.base));
                }
                dbgLive_ = (double)bs.size(); dbgBase_ = 0.0; for (double b : bs) dbgBase_ += b; if (!bs.empty()) dbgBase_ /= (double)bs.size();
                if (!bs.empty()) {
                    auto dem = [&](double w) { double d = 0.0; for (double b : bs) d += sEff_ / (b + w); return d; };
                    dbgDem0_ = dem(0.0);
                    S = busLag_;
                    double wNext = wch;   // the epoch in between (e + 1) is charged the table of e - 1
                    if (e >= 1) { auto w1 = chargedWait_.find(e - 1); if (w1 != chargedWait_.end()) wNext = w1->second; }
                    Sp = std::max(0.0, S + (dem(wNext) - 1.0) * T);
                    auto f = [&](double p) { return dem(p) - 1.0 - (p - Sp) / T; };
                    double P = 0.0;
                    if (f(0.0) > 0.0) {
                        if (f(T) > 0.0) P = T;
                        else { double lo = 0.0, hi = T; for (int k = 0; k < 60; k++) { const double mid = 0.5 * (lo + hi); if (f(mid) > 0.0) lo = mid; else hi = mid; } P = hi; }
                    }
                    pi = P; cap = P > 0.0; busPriced = true;
                }
            }
        }
        if (cap) { floodEpochs_.insert(e); while (floodEpochs_.size() > 256) floodEpochs_.erase(floodEpochs_.begin()); }
        double wsum = 0.0, wcnt = 0.0;
        const std::unordered_map<uint64_t, uint32_t>* bdE = nullptr;
        { auto q = busData_.find(e); if (q != busData_.end()) bdE = &q->second; }
        for (auto& kv : acc) {
            const uint64_t cn = kv.second.second;
            if (cn == 0) continue;
            const double mean = (double)kv.second.first / (double)cn;
            const double L0 = (double)l0Of_(kv.first, (uint32_t)mean);   // (a pair with no batch minimum yet: its mean, or its zero-load cost when lower)
            double price = mean;
            bool onBus = false;
            if (busPriced) {   // (1.14.24) a pair through the priced bus: each of its data bursts waits the price, its other messages do not
                thread_local std::vector<uint32_t> path;
                const uint32_t ps = (uint32_t)((kv.first >> 32) & 0x7fffffffu), pd = (uint32_t)(kv.first & 0xffffffffu);
                onBus = pathRouters_(ps, pd, path) && std::find(path.begin(), path.end(), (uint32_t)bR) != path.end();
                if (onBus) {
                    double f = 0.0;
                    if (bdE) { auto q = bdE->find(kv.first); if (q != bdE->end()) f = std::min(1.0, (double)q->second / (double)cn); }
                    if (cap) { price = L0 + pi * f; kv.second.first = (uint64_t)(price * (double)cn); }
                }
            }
            if (!onBus && cap && mean > L0 + pi) { price = L0 + pi; kv.second.first = (uint64_t)(price * (double)cn); }
            wsum += (price - L0) * (double)cn; wcnt += (double)cn;
            if (pub && busLag_ >= 0.0 && !oldBacklog_()) { if (price > (double)idleFloor_(kv.first) + 0.5) heldPairs_.insert(kv.first); else heldPairs_.erase(kv.first); }
        }
        if (pub && busLag_ >= 0.0 && !oldBacklog_() && pairLat_) {   // (1.14.24) the held pairs with no traffic: at most the epoch's price
            for (auto h = heldPairs_.begin(); h != heldPairs_.end(); ) {
                if (acc.count(*h)) { ++h; continue; }
                const uint32_t ps = (uint32_t)((*h >> 32) & 0x7fffffffu), pd = (uint32_t)(*h & 0xffffffffu);
                const bool pc = (*h & kPairCtrlKey) != 0;
                if (ps >= pairLatN_ || pd >= pairLatN_) { h = heldPairs_.erase(h); continue; }
                auto& cell = pairLat_[pairIdx_(ps, pd, pc)];
                const double cur = (double)cell.load(std::memory_order_relaxed);
                const double L0 = (double)idleFloor_(*h);   // (1.14.24) the pair's lowest measured latency
                double nv = std::min(cur, L0 + (cap ? pi : 0.0));
                if (dbg) { static std::atomic<int> nIdle{0}; if (nIdle.fetch_add(1) < 400)
                    fprintf(stderr, "IDLEPAIR epoch %llu pair %u->%u ctrl %d cur %.0f L0 %.0f formula %u cap %d pi %.0f nv %.0f\n", (unsigned long long)e, ps, pd, (int)pc, cur, L0,
                            zeroLoad_(*h), (int)cap, pi, nv); }
                if (busPriced && cap) {
                    thread_local std::vector<uint32_t> pathH;
                    if (pathRouters_(ps, pd, pathH) && std::find(pathH.begin(), pathH.end(), (uint32_t)bR) != pathH.end()) nv = pc ? L0 : L0 + pi;
                }
                cell.store((uint32_t)std::max(0.0, nv), std::memory_order_relaxed);
                if (nv <= L0 + 0.5) h = heldPairs_.erase(h); else ++h;
            }
        }
        chargedWait_[e] = nreq > 0 ? wsum / (double)nreq : (wcnt > 0.0 ? 2.0 * wsum / wcnt : 0.0);   // per access: summed over its messages, over the epoch's requests
        while (chargedWait_.size() > 64) chargedWait_.erase(chargedWait_.begin());
        if (dbg) fprintf(stderr, "PRICE epoch %llu util %.2f cycle %.0f srcs %llu requests %llu charged %.0f pi %.0f %s published-excess %.0f cycles backlog %.2f epochs (link %.2f seg %.2f bus %.2f) bus-lag %.2f projected %.2f epochs late-batches %llu bus-router %lld live %.0f base %.0f slot %.1f demand0 %.2f\n", (unsigned long long)e, u, c,
                         (unsigned long long)nsrc, (unsigned long long)nreq, wch, pi, cap ? "CAPPED" : (u > kUCap ? "overloaded-not-priced" : "within-capacity"), chargedWait_[e],
                         loadBacklog_ / T, (double)fabToDev_(mEdge) / T, (double)fabToDev_(mSeg) / T, (double)fabToDev_(mBus) / T, S >= 0.0 ? S / T : -1.0, Sp >= 0.0 ? Sp / T : -1.0, (unsigned long long)lateBatches_, (long long)bR, dbgLive_, dbgBase_, sEff_, dbgDem0_);
        if (it != epochLoad_.end()) epochLoad_.erase(it);
        busData_.erase(busData_.begin(), busData_.upper_bound(e));
    }
    /* (load pricing) true when epoch e's measured latencies are a flood's backlog (its load exceeded the bottleneck's capacity, or the
     * replay still carried the backlog of one): the DRAM replay does not price from such an epoch either. */
public:
    bool epochOverloaded(uint64_t e) {
        if (!loadPricing_) return false;
        futex_lock(&epochLock_);
        const bool f = floodEpochs_.count(e) != 0;
        futex_unlock(&epochLock_);
        return f;
    }
private:
    /* (load pricing) thread-MPI: the epochs below the cut whose every phase was drained, in order */
    void tmPriceEpochs_(uint64_t nE) {
        if ((!loadPricing_ && !loadDbg_) || frozenPublish_ || nE == ~0ull) return;
        futex_lock(&epochLock_);
        for (auto it = tmPairAcc_.lower_bound(tmPricedUpTo_); it != tmPairAcc_.end() && it->first < nE; ++it)
            priceStep_(it->first, it->second, 2, 9, 0.25);   // priced from the mean of the 8 epochs ending two back
        if (nE > tmPricedUpTo_) tmPricedUpTo_ = nE;
        futex_unlock(&epochLock_);
    }
    /** Fold one drained phase bucket's delivered-latency total into its epoch
     *  (epoch = phaseNum / E_phases) with an integer sum/count reducer. */
    void foldEpochLat_(uint64_t phaseNum, uint64_t totalLat, uint32_t delivered) {
        if (delivered == 0) return;
        // phaseNum is already the roiRel-phase (records carry per-core roiRel).
        uint64_t epoch = phaseNum / (detEpochPhases_ > 0 ? detEpochPhases_ : 1);
        futex_lock(&epochLock_);
        auto& e = epochAvgLat_[epoch];
        e.sumLat += totalLat;
        e.cnt    += delivered;
        futex_unlock(&epochLock_);
    }
public:

    /**
     * Process accumulated remote accesses through Garnet as a concurrent batch.
     * All packets are injected with staggered timing (spread over phaseLength)
     * and routed simultaneously, so contention is physically modeled:
     *   - BUS: 1 link -> packets serialize, high latency
     *   - CROSSBAR: N/2 concurrent -> low latency
     *   - MESH/TORUS: multi-hop contention at intermediate routers
     *
     * Called at phase boundary from PE-MI.  Idempotent per phase.
     */
    void processBatch(uint64_t phaseNum, uint32_t /*phaseLength*/) {
        futex_lock(&batchLock_);
        if (batchLastPhase_ >= phaseNum || phaseBatch_.empty()) {
            futex_unlock(&batchLock_);
            return;
        }
        batchLastPhase_ = phaseNum;

        auto batch = std::move(phaseBatch_);
        phaseBatch_.clear();
        phaseBatch_.reserve(batch.size());
        futex_unlock(&batchLock_);

        runBatchDrain_(std::move(batch), phaseNum);
    }

    /**
     * Drain an EXPLICIT record set through Garnet (shared detailed-MPI mode:
     * the caller collected the merged multi-rank stream from the shared NoC
     * log up to a consistent cut). Bypasses phaseBatch_ entirely -- in shared
     * mode records live in the shm rings, never in phaseBatch_. Same replay
     * engine as processBatch (reset per drain => a drain is a pure function
     * of the record window, so every rank replaying the identical merged
     * stream IS one logical network). Idempotence is the caller's job (ring
     * cursors advance exactly once per consumed record).
     */
    void processBatchRecords(std::vector<BatchAccess>&& records, uint64_t phaseNum) {
        if (records.empty()) return;
        runBatchDrain_(std::move(records), phaseNum);
    }

    bool closedLoop() const { return closedLoop_; }
    bool bankLoop() const { return bankLoop_ && !cycleAccurate_; }   // (1.14.45)
    typedef std::function<bool(uint32_t, double&, uint32_t&, double&, double&, double&)> ServeWrFn;
    struct JoinEnd { uint32_t pe; uint64_t seq; double at; };   // an access the DRAM controller is done with, and when
    void setJoinFn(std::function<bool(uint32_t, uint64_t, double)> arrive, std::function<void(double, std::vector<JoinEnd>&)> run) { joinArrive_ = std::move(arrive); joinRun_ = std::move(run); }
    void setNetDoneFn(std::function<void(uint32_t, uint64_t, double, double)> fn) { netDoneFn_ = std::move(fn); }
    /* how far the closed loop has come, on the records' axis: nothing it still has to deliver reaches the memory before it. At a phase barrier, after foldByCut */
    double joinNow() { futex_lock(&garnetLock_); const double v = loopOn_ ? joinNow_ : std::numeric_limits<double>::infinity(); futex_unlock(&garnetLock_); return v; }
    void setServeFn(std::function<bool(uint32_t, double&, double&, double&, double&)> f, ServeWrFn w) { serveFn_ = std::move(f); serveWrFn_ = std::move(w); }
    /* (1.14.27) the closed loop: the memory time of an access of this PE node, from epoch e or the last one before it with a value; 0: none yet */
    /* the same from the last replay (the last phase barrier): for a single-process run, where every PE is at that barrier and the value changes nowhere else */
    /* A wait of more than half a phase is charged in full only when the measurement before it was as long: one starved message is no price. Too little is
     * settled at the next barrier, too much cannot be given back once a PE is more than half a phase ahead of the others (runLoop_). epochLock_ held */
    int32_t loopPrice_(double w, double before) const {
        const double half = 0.5 * (double)(epochDevCycles_ > 0 ? epochDevCycles_ / (detEpochPhases_ > 0 ? detEpochPhases_ : 1) : 10000);
        return (int32_t)std::lround(std::min(w, std::max(before, half)));
    }
    /* What an access is charged of the measured wait w: the memory's own time and half of the rest. The wait is measured a phase before it is charged. Charged
     * in full it makes the PEs late when the load falls, which nothing gives back once a barrier of the program has passed it on to the others; what was
     * charged too little is settled at the next phase barrier (loopSettle). Not charged at all, the PEs' clocks run far ahead of the replay. The half is a
     * chosen value (docs/network.md), not a derived one. */
    static constexpr double kLoopWaitPart = 0.5;
    /* (1.14.53) a store holds its PE until the controller has taken it (one cycle, longer only when the write queue is full), a read until its line is there:
     * the waits of the two are measured and charged apart. No store measured yet: that one cycle. */
    static uint32_t loopWaitKey_(uint32_t node, bool st) { return st ? node | 0x80000000u : node; }
    int32_t loopCharge(int32_t w, uint32_t unit, bool st = false) {
        static const double part = []{ const char* d = getenv("PIMID_DEV_LOOP_PART"); return d ? atof(d) : kLoopWaitPart; }();   // dev: another share
        if (part >= 1.0 || w <= 0) return w;
        double s = 0.0, l = -1.0, a = 0.0, b = 0.0;
        if (st || !serveFn_ || !serveFn_(unit, s, l, a, b) || l < 0.0) l = 1.0;
        return (double)w <= l ? w : std::max<int32_t>(1, (int32_t)std::lround(l + part * ((double)w - l)));
    }
    int32_t latestWait(uint32_t node, bool st = false) {
        if (!closedLoop_ && !bankLoop()) return 0;
        futex_lock(&epochLock_);
        auto n = loopWaitNow_.find(loopWaitKey_(node, st)); const int32_t v = n == loopWaitNow_.end() ? (st ? 1 : 0) : (st ? std::max(1, n->second) : n->second);
        futex_unlock(&epochLock_);
        return v;
    }
    int32_t frozenWait(int64_t e, uint32_t node, bool st = false) {
        if (!closedLoop_) return 0;
        if (e < 0) return st ? 1 : 0;
        futex_lock(&epochLock_);
        int32_t v = 0;
        auto n = loopWait_.find(loopWaitKey_(node, st));
        if (n != loopWait_.end()) {
            auto it = n->second.upper_bound((uint64_t)e);
            if (it != n->second.begin()) {
                --it;
                if (it->second.second) {
                    double before = 0.0;
                    if (it != n->second.begin()) { auto b = std::prev(it); if (b->second.second) before = b->second.first / (double)b->second.second; }
                    v = loopPrice_(it->second.first / (double)it->second.second, before);
                }
            }
        }
        futex_unlock(&epochLock_);
        return st ? std::max(1, v) : v;
    }
    /* (1.14.27) the settlement: a price is a mean measured before, so a PE's clock and its accesses in the replay drift apart (the region's first
     * epochs most of all, which no measurement prices yet). At the phase barrier each PE's clock is set right by what the replay says it owes: the actual
     * minus the recorded time of its last access issued there, or the time now minus the recorded time of its oldest access still waiting if that is more, less what it was delayed and plus what it was refunded since. A PE that is behind is delayed
     * (apply: false = not now, it stays owed); one that was charged too much gets it back from its next charges (loopTake). A delay is recorded with
     * every later access and is no time of the PE's own (loopAdd_), so the replay does not depend on what was paid. */
    void loopMemPaid(uint32_t pe, int64_t t) { if (pe < kLoopPes) loopClk_[pe].mem.store(t > 0 ? (uint64_t)t : 0, std::memory_order_relaxed); }   // at the barrier: all the memory's settlement has delayed this PE
    void loopSettle(const std::function<bool(uint32_t, uint32_t)>& apply, const std::function<bool(uint32_t)>& outOfOrder,
                    const std::function<bool(uint32_t)>& lineOwns = nullptr) {
        if ((!closedLoop_ && !bankLoop()) || roiEndCycle_.load(std::memory_order_acquire) != UINT64_MAX) return;
        futex_lock(&garnetLock_);
        for (auto& kv : loopPe_) {
            LoopPe& P = kv.second;
            if (kv.first >= kLoopPes) continue;
            LoopClk& c = loopClk_[kv.first];
            const double of = c.offer.load(std::memory_order_relaxed);   // (1.14.66): what its charges offered in this step; a step without one keeps the last sum
            if (of > 0.0) { c.last.store(of, std::memory_order_relaxed); c.offer.store(0.0, std::memory_order_relaxed); }
            if (!P.last) continue;
            double sl = P.slip, rf = P.iref; bool any = P.issued;
            if (!P.known && !P.out) {
                double mc = -1.0, md = -1.0; for (const auto& j : P.grp) { mc = std::max(mc, j->c); md = std::max(md, j->da); }
                if (md >= 0.0) { sl = md - mc; rf = (double)P.last->a.ref + (double)P.last->a.take; }
            }
            if (!P.wait.empty()) {   // its oldest access not issued yet cannot be issued before now: at least that much behind, also when none was issued since the last barrier
                const LoopAcc& f = *P.wait.front(); const double least = loopDev_(garnetTick_) - f.s;
                if (any ? least > sl : least > 0.0) { sl = least; rf = (double)f.a.ref + (double)f.a.take; any = true; }
            }
            if (!any && (P.known || P.out)) continue;
            const double ov = P.nGrp ? std::min(32.0, std::max(1.0, (double)P.nAcc / (double)P.nGrp)) : 1.0;   // accesses the PE waits for at once: a refund on each is one
            double owed = sl - (double)c.dly.load(std::memory_order_relaxed) + ((double)c.ref.load(std::memory_order_relaxed) - rf) / ov;
            /* (1.14.57) an access recorded behind the replay's clock was issued at that clock: that part of the delay is forced, not the network's. What the
             * memory's settlement has paid this PE since the access was recorded (its accesses to its own bank) is the same stretch of time and counts as paid. */
            if (P.forced >= 1.0) {
                const uint64_t m = c.mem.load(std::memory_order_relaxed), from = std::max(P.fMem, P.used); const double both = std::min({owed, P.forced, m > from ? (double)(m - from) : 0.0});   // used: what counted already for an earlier access
                if (both >= 1.0) { const uint64_t cr = (uint64_t)both; P.used = from + cr; c.dly.store(c.dly.load(std::memory_order_relaxed) + cr, std::memory_order_relaxed); owed -= (double)cr; }
                P.forced = P.inh = 0.0;
            }
            if (lineOwns && lineOwns(kv.first)) {
                c.lineBase = owed;
                c.pool.store(0, std::memory_order_relaxed);
                c.share.store(1.0, std::memory_order_relaxed);
                continue;
            }
            owed -= c.lineBase;
            if (owed >= 1.0) {
                const uint32_t d = (uint32_t)std::min(owed, 4294967295.0);
                if (apply(kv.first, d)) { c.dly.store(c.dly.load(std::memory_order_relaxed) + d, std::memory_order_relaxed); loopPaid_ += d; owed -= (double)d; }
            }
            c.pool.store(owed < 0.0 ? (int64_t)(-owed * ov) : 0, std::memory_order_relaxed);
            const double due = c.last.load(std::memory_order_relaxed);
            c.share.store((ov > 1.0 && due > 0.0 && outOfOrder(kv.first)) ? std::min(1.0, (double)c.pool.load(std::memory_order_relaxed) / due) : 1.0, std::memory_order_relaxed);   // (1.14.66)
        }
        futex_unlock(&garnetLock_);
    }
    /* what a PE owed (> 0) or was owed (< 0) when the records ended: its accesses in the last replay against its clock. False: it has none. */
    bool loopOwedEnd(uint32_t pe, double& owed) {
        if (!closedLoop_ && !bankLoop()) return false;
        futex_lock(&garnetLock_);
        auto it = loopOwed_.find(pe); const bool ok = it != loopOwed_.end(); if (ok) owed = it->second;
        futex_unlock(&garnetLock_);
        return ok;
    }
    /* (1.14.58) of what a PE owes at the end, the part the replay's clock forced and nothing settled yet, and the memory's payments to it when that access was recorded */
    double loopForcedEnd(uint32_t pe, uint64_t& fMem) {
        futex_lock(&garnetLock_);
        auto it = loopForced_.find(pe); const double f = it == loopForced_.end() ? 0.0 : it->second.first; fMem = it == loopForced_.end() ? 0 : it->second.second;
        futex_unlock(&garnetLock_);
        return f;
    }
    uint32_t loopTake(uint32_t pe, uint32_t most) {   // by the PE's own thread, between barriers
        if ((!closedLoop_ && !bankLoop()) || pe >= kLoopPes) return 0;
        LoopClk& c = loopClk_[pe];
        const int64_t p = c.pool.load(std::memory_order_relaxed);
        c.offer.store(c.offer.load(std::memory_order_relaxed) + (double)most, std::memory_order_relaxed);
        if (p <= 0 || !most) return 0;
        uint32_t t = (uint32_t)std::min<int64_t>(p, most);
        const double sh = c.share.load(std::memory_order_relaxed);
        if (sh < 1.0) { const double w = (double)most * sh + c.rem; const uint32_t q = (uint32_t)w; c.rem = w - (double)q; t = std::min(t, q); if (!t) return 0; }   // (1.14.66)
        c.pool.store(p - t, std::memory_order_relaxed); c.ref.store(c.ref.load(std::memory_order_relaxed) + t, std::memory_order_relaxed); c.take = t;
        return t;
    }
    /* (1.14.38) a PE's own access to a bank of its SRAM/NVM slot: no message, but the bank serves it in the order of arrival with the other PEs' */
    void recordBankLocal(uint32_t pe, uint32_t node, uint64_t cycle, uint32_t charged, const BankUse& bk, uint64_t tag = 0) {
        if (tag) one_line::Table::get().route(pe, tag - 1, one_line::R_NET, 0, cycle);
        BatchAccess a{node, node, cycle, 0, 0, 1};
        a.rt = 2; a.local = 1; a.pe = pe; a.rem = charged; a.own = charged; a.bk = bk; a.tag = tag;
        if (pe < kLoopPes) { const LoopClk& c = loopClk_[pe]; a.dly = c.dly.load(std::memory_order_relaxed); a.mdly = c.mem.load(std::memory_order_relaxed); a.ref = c.ref.load(std::memory_order_relaxed); }
        futex_lock(&batchLock_);
        phaseBatch_.push_back(a);
        futex_unlock(&batchLock_);
    }
    /* (1.14.27) one access of a PE, for the closed-loop replay: recorded once, when its charges are known */
    void recordRoundTrip(uint32_t pe, uint32_t src, uint32_t dst, uint64_t cycle, bool ctrl, uint32_t busTag,
                         uint32_t legReq, uint32_t mem, uint32_t own, uint32_t legResp, bool replyMsg, bool replyCtrl, uint32_t replyTag, uint32_t unit, bool wr, uint64_t mseq, const BankUse* bk = nullptr, bool st = false, uint32_t home = ~0u, uint64_t tag = 0) {   // st: (1.14.53) a store that holds its PE
        if (tag) one_line::Table::get().route(pe, tag - 1, one_line::R_NET, 0, cycle);
        BatchAccess a{src, dst, cycle, (uint8_t)(ctrl ? 1 : 0), busTag, 1};
        if (bk) a.bk = *bk;
        a.rt = replyMsg ? 1 : 2; a.rctrl = replyCtrl ? 1 : 0; a.rtag = replyTag; a.pe = pe; a.lq = legReq; a.lr = legResp; a.rem = mem; a.own = own; a.unit = unit; a.wr = wr ? 1 : 0; a.mseq = mseq; a.st = st ? 1 : 0; a.home = home; a.tag = tag;   // home: the element's node on an analytical run's flat fabric
        if (pe < kLoopPes) { const LoopClk& c = loopClk_[pe]; a.dly = c.dly.load(std::memory_order_relaxed); a.mdly = c.mem.load(std::memory_order_relaxed); a.take = c.take; a.ref = c.ref.load(std::memory_order_relaxed) - c.take; loopClk_[pe].take = 0; }
        futex_lock(&batchLock_);
        phaseBatch_.push_back(a);
        futex_unlock(&batchLock_);
    }
private:
    /* ---- the closed-loop replay (1.14.27; simulation.det_closed_loop) ----
     * The replay above injects a phase's packets at their recorded times. Those times carry the latencies the PEs were charged, measured
     * an epoch or two before, and nothing ties a PE's next request to its previous reply: the measured latency follows the charged one
     * with a lag, overshoots under load and collapses. Here an access is one round trip with the legs its PE was charged, and the
     * recording is read as what it is, a closed loop: an access waited for the completion (or the issue) that came before it, and then for the
     * PE's own time. In the replay it is issued at the ACTUAL time of that completion plus the recorded gap; its reply enters when the request has
     * arrived and the memory's recorded time has passed. The network keeps running from phase to phase (no reset, the packets in
     * flight stay), up to the time at which the first PE's next, still unrecorded access could be issued.
     *   issued with none of the PE's accesses outstanding: it waited for all of the group before (the last to complete);
     *   some outstanding, one completed since the PE's previous issue: it waited for that one (the latest);
     *   some outstanding, none completed since: it followed the previous issue.
     * An access is never issued before the PE's previous one. Times are device cycles on the replay's own axis; "slip" = actual - recorded. */
    std::map<uint32_t, int32_t> loopWaitNow_; std::map<uint32_t, double> loopWaitRaw_, loopOwed_; std::map<uint32_t, std::pair<double, uint64_t>> loopForced_;   // the price in use; the last mean wait measured, as it is
    static constexpr uint32_t kLoopPes = 16384;
    struct LoopClk { std::atomic<uint64_t> dly{0}, ref{0}, mem{0}; std::atomic<int64_t> pool{0}; uint32_t take = 0; std::atomic<double> share{1.0}, offer{0.0}, last{0.0}; double rem = 0.0, lineBase = 0.0; };   // per PE: see loopSettle; share to rem (1.14.66): as DramEpochReplay::RefSh, but no lock: the PE's own thread between barriers (loopTake), loopSettle at the barrier
    std::unique_ptr<LoopClk[]> loopClk_{new LoopClk[kLoopPes]}; uint64_t loopPaid_ = 0;
    struct LoopAcc {
        BatchAccess a; double s = 0.0, c = 0.0;          // recorded issue and completion, without the delays paid at the barriers
        double prevC = 0.0, ia = -1.0, da = -1.0, t0 = 0.0, mem = 0.0;           // actual issue and completion; the latest of what it waits for, so far
        uint32_t need = 0; uint64_t id = 0;
        std::vector<std::pair<std::shared_ptr<LoopAcc>, double>> onDone, onIssue;   // who waits for this one, and the gap
    };
    typedef std::shared_ptr<LoopAcc> LoopRef;
    struct LoopPe {
        std::vector<LoopRef> grp;                        // accesses since the PE last had none outstanding (the recording), not yet passed over
        LoopRef last; uint32_t known = 0, out = 0;       // last recorded access; recorded but not issued; issued but not completed
        bool overlaps = false; double slip = 0.0;
        bool bank = false;                               // it has accesses to the banks of its own SRAM/NVM slot (loopBound_)
        uint32_t pe = 0; double iref = 0.0; bool issued = false; uint64_t nAcc = 0, nGrp = 0;   // see loopSettle
        std::deque<LoopRef> wait;                        // recorded, not issued yet, oldest first
        double forced = 0.0, inh = 0.0; uint64_t used = 0, fMem = 0;   // the most an access was issued late because the replay's clock had passed its time, or by the others' delay it took over (inh: with its first access); the memory's payments when it was recorded
    };
    struct LoopPkt { LoopRef acc; uint8_t reply = 0; gem5::Tick t = 0; uint32_t src = 0, dst = 0; uint8_t ctrl = 0; };
    typedef std::pair<gem5::Tick, std::pair<uint64_t, uint8_t>> LoopKey;   // (tick, (access, 0 request / 1 reply)): a total order
    bool closedLoop_ = []{ const char* d = getenv("PIMID_DET_CLOSED_LOOP"); return d && atoi(d) != 0; }();
    /* (1.14.45) the analytical network with the banks of an SRAM/NVM device replayed: the same loop, settlement and bank tables, but no network runs. A message
     * arrives after the time the analytical model charged for its path (BatchAccess::lq, lr). */
    bool bankLoop_ = []{ const char* d = getenv("PIMID_BANK_LOOP"); return d && atoi(d) != 0; }();
    std::map<std::pair<gem5::Tick, std::pair<uint64_t, uint8_t>>, LoopRef> loopArr_;   // on their way: (arrival, (access, 1 reply))
    std::map<uint32_t, LoopPe> loopPe_;
    std::map<LoopKey, LoopRef> loopReady_;
    std::unordered_map<uint64_t, LoopPkt> loopFly_;
    std::map<uint64_t, std::vector<std::pair<uint32_t, gem5::ruby::MsgPtr>>> loopStaged_;
    std::unordered_map<uint64_t, std::pair<uint32_t, std::shared_ptr<gem5::ruby::SimpleMessage>>> loopQueued_;   // (1.14.34): lines waiting in BusPathQueue
    uint64_t loopId_ = 0, loopTag_ = 1, loopLate_ = 0, loopIssued_ = 0, loopEnd_ = 0;
    double loopBase_ = 0.0, loopSlip_ = 0.0; bool loopOn_ = false;
    struct LoopSum { uint64_t n = 0; double charged = 0.0, met = 0.0, mem = 0.0, rem = 0.0, gap = 0.0; } loopSum_;   // the phase's completed accesses, per access in the log line
    /* the banks: the memory's recorded time is an epoch's mean, so replies of one bank could leave it at once. In the replay a bank serves one
     * request after the other, at the service and the idle latency the memory's own replay measured (DramEpochReplay::serveOf). */
    std::function<bool(uint32_t, double&, double&, double&, double&)> serveFn_;
    double loopRfc_ = 0.0, loopRefi_ = 0.0;   // all banks refresh together: no service starts in [k tREFI, k tREFI + tRFC), k >= 1
    ServeWrFn serveWrFn_;
    std::function<bool(uint32_t, uint64_t, double)> joinArrive_; std::function<void(double, std::vector<JoinEnd>&)> joinRun_;
    std::function<void(uint32_t, uint64_t, double, double)> netDoneFn_;
    std::map<std::pair<uint32_t, uint64_t>, std::shared_ptr<LoopAcc>> loopAtMem_; std::vector<JoinEnd> joinEnds_; bool joinUsed_ = false; double joinNow_ = 0.0;   // the accesses the controller has
    /* A store holds its PE until the controller has taken it into its write queue (one cycle, longer only when the channel's queue is full). Its bank serves
     * the reads that wait first and the writes in the time left; above the controller's high mark the writes go first, down to the low one. */
    struct LoopServe { double s = 0.0, l = -1.0, w = 0.0, cap = 0.0, hi = 0.0, lo = 0.0; uint32_t ch = 0; };   // service and idle latency of a read, service of a write, the channel's write queue
    struct LoopBank { double f = 0.0; uint32_t w = 0; bool known = false; };   // free from f on; writes waiting
    struct LoopQueue { double n = 0.0; bool drain = false; std::vector<uint32_t> units; };   // one channel's waiting writes
    std::map<uint32_t, LoopBank> loopBank_; std::map<uint32_t, LoopServe> loopServe_; std::map<uint32_t, LoopQueue> loopQueue_;
    const LoopServe& loopServeOf_(uint32_t unit) {
        auto it = loopServe_.find(unit); if (it != loopServe_.end()) return it->second;
        LoopServe v; if (!serveFn_(unit, v.s, v.l, loopRfc_, loopRefi_)) v.l = -1.0;
        else if (!serveWrFn_ || !serveWrFn_(unit, v.w, v.ch, v.cap, v.hi, v.lo)) v.cap = 0.0;
        return loopServe_.emplace(unit, v).first->second;
    }
    double loopStart_(double t) const {   // the first time from t on at which a bank may start
        if (loopRefi_ > 0.0) { const double k = std::floor(t / loopRefi_); if (k >= 1.0 && t < k * loopRefi_ + loopRfc_) return k * loopRefi_ + loopRfc_; }
        return t;
    }
    void loopIdle_(LoopBank& b, const LoopServe& v, LoopQueue& q, double t) { while (b.w && loopStart_(b.f) < t) { b.f = loopStart_(b.f) + v.w; b.w--; q.n -= 1.0; } }   // the writes it starts before t
    void loopIdleAll_(LoopQueue& q, double t) { for (uint32_t u : q.units) loopIdle_(loopBank_[u], loopServeOf_(u), q, t); }
    /* the price: an access is charged its fixed path latency (the smallest its pair of nodes ever measured, both ways) and, as its memory time, what its PE node's accesses
     * took beyond that: per PE node and epoch the mean, over the groups of accesses the PE waited for, of the group's actual end minus its end at the
     * path latencies alone. It holds the queues of links and banks, the bank's service and the wait for a group's LAST access. A PE then runs at the
     * rate its accesses had in the replay. A price per pair of nodes did not do that: most pairs have no access in a given epoch, and a price
     * measured many epochs before stood in for them. The memory's replay neither prices nor reconciles these accesses. */
    struct LoopRound { std::vector<LoopRef> m; uint32_t node; };   // node: loopWaitKey_
    std::vector<LoopRound> loopRounds_;
    std::map<uint32_t, std::map<uint64_t, std::pair<double, uint64_t>>> loopWait_;   // node, epoch (under epochLock_)
    std::map<uint32_t, BankTable> loopTables_;   // (1.14.38): per controller of an SRAM/NVM device
    BankTable& loopTable_(const BatchAccess& a) { auto it = loopTables_.find(a.bk.ctl); if (it == loopTables_.end()) it = loopTables_.emplace(a.bk.ctl, BankTable(a.bk.entries)).first; return it->second; }
    double loopBankTime_(const BatchAccess& a, double arr) {   // the memory's time of an access that reaches its bank at arr, the wait for the bank included
        const double st = loopTable_(a).book(a.bk.unit, arr, a.bk.occ, a.bk.post);
        return std::max((double)a.bk.least, (double)a.bk.lat + std::floor(st - arr + 0.5));
    }
    double loopOwnEnd_(const LoopRef& k) {   // a PE's own access, issued at k->ia: when it is over
        const BatchAccess& a = k->a; const double at = k->ia + (double)a.bk.toBank; k->mem = loopBankTime_(a, at);
        const double end = at + k->mem + (double)a.bk.after;
        return a.bk.post ? k->ia + std::floor(loopTable_(a).take(k->ia, end) - k->ia + 1e-6) + (double)a.bk.ack : end;
    }
    /* An analytical run on a flat fabric (BatchAccess::home given): a node, of an element or of a memory unit, takes in and sends out one flit per
     * cycle, so messages of one node wait for each other there, however short the array's own time is. */
    std::map<uint32_t, double> portIn_, portOut_;   // node -> free from
    static double portBook_(std::map<uint32_t, double>& p, uint32_t node, double t, double flits) { double& f = p[node]; const double s = std::max(t, f); f = s + flits; return s; }
    /* The links between the routers of a mesh: a message books each link of its XY way (columns first, as the detailed network), one flit per cycle, from the
     * time its head gets there; it may use a gap other messages left. Returns how long the head waited on the way. t: the message leaves its node. */
    std::map<uint64_t, std::map<double, double>> linkUse_;   // router and direction -> start, end of the bookings not over yet
    double loopLinks_(uint32_t src, uint32_t dst, double t, double flits) {
        if (topology_ != NoCTopology::MESH_2D || numCols_ == 0 || src == dst) return 0.0;
        const double now = loopDev_(gem5::curTickRef()); double wait = 0.0, at = t + (double)injectionLatency_ + (double)linkLatency_;
        uint32_t r = src / numCols_, c = src % numCols_; const uint32_t r1 = dst / numCols_, c1 = dst % numCols_;
        while (r != r1 || c != c1) {
            const uint32_t dir = c < c1 ? 0u : c > c1 ? 1u : r < r1 ? 2u : 3u;
            auto& use = linkUse_[(uint64_t)(r * numCols_ + c) * 4 + dir];
            while (!use.empty() && use.begin()->second <= now) use.erase(use.begin());
            at += (double)routerLatency_; double s = at;
            auto it = use.upper_bound(s);
            if (it != use.begin()) { auto pv = std::prev(it); if (pv->second > s) s = pv->second; }
            while (it != use.end() && it->first < s + flits) { s = std::max(s, it->second); ++it; }
            use[s] = s + flits; wait += s - at; at = s + (double)linkLatency_;
            if (dir == 0) c++; else if (dir == 1) c--; else if (dir == 2) r++; else r--;
        }
        return wait;
    }
    double loopPort_(const BatchAccess& a, bool reply, bool arrival, double t) {   // the message's port wait at its sender (t: ready to leave) or its receiver (t: its last flit is in)
        const uint32_t unit = a.unit % numNodes_, node = reply != arrival ? unit : a.home; const double n = flitsFor_(node, reply ? a.rctrl != 0 : a.ctrl != 0);
        return arrival ? portBook_(portIn_, node, t - n, n) + n - t : portBook_(portOut_, node, t, n) - t;
    }
    double loopMemTime_(const BatchAccess& a, double arr) {   // the reply leaves the memory
        if (a.bk.occ > 0.0) {
            const double t = arr + loopBankTime_(a, arr);
            if (a.bk.post) loopTable_(a).take(arr, t);   // a posted write to another bank of the element's slot, over the network: its place in the buffer
            return t;
        }
        if (a.unit == ~0u || !serveFn_) return arr + (double)a.own;
        const LoopServe v = loopServeOf_(a.unit);
        if (v.l < 0.0) return arr + (double)a.own;
        LoopBank& b = loopBank_[a.unit]; LoopQueue& q = loopQueue_[v.ch];
        if (!b.known) { b.known = true; q.units.push_back(a.unit); }
        loopIdle_(b, v, q, arr);
        if (a.wr && v.cap > 0.0) {
            if (!b.w && b.f < arr) b.f = arr;
            b.w++; q.n += 1.0;
            if (q.n > v.cap) loopIdleAll_(q, arr);
            if (q.n <= v.cap) return arr + 1.0;
            uint32_t busy = 0; for (uint32_t u : q.units) busy += loopBank_[u].w ? 1 : 0;
            return arr + std::max(1.0, (q.n - v.cap) * v.w / (double)std::max(1u, busy));   // at the queue's door until as many have left
        }
        if (q.drain || (v.cap > 0.0 && q.n > v.hi)) { loopIdleAll_(q, arr); q.drain = q.n > (q.drain ? v.lo : v.hi); }
        if (q.drain && b.w) {   // this bank's share of the writes above the low mark goes first
            const uint32_t k = std::min<uint32_t>(b.w, (uint32_t)std::ceil((q.n - v.lo) * (double)b.w / q.n));
            for (uint32_t i = 0; i < k; i++) b.f = loopStart_(b.f) + v.w;
            b.w -= k; q.n -= (double)k;
        }
        const double st = loopStart_(std::max(arr, b.f));
        b.f = st + v.s;
        return st + v.l;
    }
    void loopWaits_(uint64_t ep) {   // under epochLock_
        size_t keep = 0; std::map<uint32_t, std::pair<double, uint64_t>> fresh;
        for (auto& R : loopRounds_) {
            bool done = true; for (const auto& j : R.m) done = done && j->da >= 0.0;
            if (!done) { if (&loopRounds_[keep] != &R) loopRounds_[keep] = std::move(R); keep++; continue; }
            double A = 0.0, E = 0.0;
            for (const auto& j : R.m) {
                A = std::max(A, j->da); E = std::max(E, j->ia + (double)j->a.lq + (double)j->a.lr);
            }
            auto& w = loopWait_[R.node][ep]; w.first += A - E; w.second++;
            auto& f = fresh[R.node]; f.first += A - E; f.second++;
        }
        loopRounds_.resize(keep);
        for (const auto& kv : fresh) {
            const double w = kv.second.first / (double)kv.second.second; double& before = loopWaitRaw_[kv.first];
            loopWaitNow_[kv.first] = loopPrice_(w, before); before = w;
        }
        for (auto& kv : loopWait_) while (kv.second.size() > 32) kv.second.erase(kv.second.begin());
    }
    double loopDev_(gem5::Tick t) const { return (double)t * (double)fabDen_ / (double)fabNum_; }
    gem5::Tick loopTick_(double d) const { return d <= 0.0 ? 0 : (gem5::Tick)std::ceil(d * (double)fabNum_ / (double)fabDen_ - 1e-6); }
    void loopClear_() {   // garnetLock_ held
        loopPe_.clear(); loopReady_.clear(); loopFly_.clear(); loopStaged_.clear(); loopQueued_.clear(); loopOn_ = false; loopSlip_ = 0.0;
        if (garnetNet_ && garnetNet_->hasBusPath()) garnetNet_->clearBusPathQueue();   // (1.14.34)
        loopBank_.clear(); loopQueue_.clear(); loopRounds_.clear(); loopAtMem_.clear(); joinUsed_ = false; loopTables_.clear(); loopArr_.clear(); portIn_.clear(); portOut_.clear(); linkUse_.clear();
        for (uint32_t i = 0; i < kLoopPes; ++i) { loopClk_[i].dly.store(0, std::memory_order_relaxed); loopClk_[i].ref.store(0, std::memory_order_relaxed); loopClk_[i].pool.store(0, std::memory_order_relaxed); loopClk_[i].mem.store(0, std::memory_order_relaxed);
            loopClk_[i].share.store(1.0, std::memory_order_relaxed); loopClk_[i].offer.store(0.0, std::memory_order_relaxed); loopClk_[i].last.store(0.0, std::memory_order_relaxed); loopClk_[i].lineBase = 0.0; }
    }
    void loopWake_(const LoopRef& w, double t) {
        w->t0 = std::max(w->t0, t);
        if (--w->need == 0) loopReady_.emplace(LoopKey(loopTick_(w->t0), std::make_pair(w->id, (uint8_t)0)), w);
    }
    /* one recorded access: what it waited for */
    void loopAdd_(const BatchAccess& a) {
        auto k = std::make_shared<LoopAcc>();
        k->a = a; k->id = ++loopId_; k->s = (double)a.cycle - loopBase_ - (double)a.dly;
        k->c = k->s + (a.rt ? (double)a.lq + (double)a.rem + (double)a.lr : 0.0);
        if (!a.rt) {   // a message of no PE access (the PEs' messages to each other, a standalone controller's hop): at its recorded time, shifted as the PEs are
            k->need = 1; loopWake_(k, k->s + loopSlip_);
            return;
        }
        auto ins = loopPe_.emplace(a.pe, LoopPe());
        LoopPe& P = ins.first->second;
        if (ins.second) { P.pe = a.pe; P.slip = loopSlip_ + (double)a.dly; if (loopSlip_ >= 1.0) { P.forced = P.inh = loopSlip_; P.fMem = a.mdly; } }   // (1.14.58): forced
        P.known++; P.nAcc++;
        if (a.local) P.bank = true;
        k->need = 1;   // held until every dependence is in place
        double t = k->s + P.slip;
        auto waitDone = [&](const LoopRef& j, double gap) {
            if (j->da >= 0.0) t = std::max(t, j->da + gap); else { j->onDone.emplace_back(k, gap); k->need++; }
        };
        if (P.last) {
            t = 0.0;
            double maxC = -1.0; for (const auto& j : P.grp) maxC = std::max(maxC, j->c);
            /* (1.14.38): a later line of a scratchpad DMA block follows the line before it at the engine's rate, whatever the lines before
             * it still do, and the PE's next access waits for the whole block. The times alone do not show that: a line charged a mean
             * less than its own time ended, in the recording, just before the next one, which then waited for its real end */
            const bool line = a.bk.dma == 2;
            if (maxC <= k->s && !line) {
                for (const auto& j : P.grp) waitDone(j, k->s - maxC);
                bool own = false; for (const auto& j : P.grp) own = own || j->a.local;
                if (own) P.grp.erase(std::remove_if(P.grp.begin(), P.grp.end(), [](const LoopRef& j) { return j->a.local != 0; }), P.grp.end());   // the price is the remote accesses'
                if (!P.grp.empty()) {
                    bool st = closedLoop_; for (const auto& j : P.grp) st = st && j->a.st;   // (1.14.53)
                    loopRounds_.push_back(LoopRound{std::move(P.grp), loopWaitKey_(a.src, st)});
                }
                P.nGrp++;
                P.grp.clear();
            } else {
                P.overlaps = true;
                LoopRef j; if (!line) for (const auto& g : P.grp) if (g->c <= k->s && g->c >= P.last->s && (!j || g->c > j->c)) j = g;
                if (j) waitDone(j, k->s - j->c);
                else if (P.last->ia >= 0.0) t = std::max(t, P.last->ia + (k->s - P.last->s));
                else { P.last->onIssue.emplace_back(k, k->s - P.last->s); k->need++; }
                const double ls = P.last->s;
                if (!line) P.grp.erase(std::remove_if(P.grp.begin(), P.grp.end(), [ls](const LoopRef& g) { return g->c < ls; }), P.grp.end());
            }
            if (P.last->ia >= 0.0) t = std::max(t, P.last->ia); else { P.last->onIssue.emplace_back(k, 0.0); k->need++; }
        }
        k->prevC = k->s; if (P.last && P.last->c <= k->s) k->prevC = P.last->c;
        P.grp.push_back(k); P.last = k; P.wait.push_back(k);
        loopWake_(k, t);
    }
    void loopEnqueue_(uint32_t src, uint32_t dst, bool ctrl, uint32_t busTag, const LoopRef& acc, uint8_t reply, gem5::Tick& maxTick) {
        if (bankLoop()) {
            double q = 0.0;
            if (acc->a.home != ~0u) {
                const double t0 = loopDev_(gem5::curTickRef()); const uint32_t unit = acc->a.unit % numNodes_, from = reply ? unit : acc->a.home, to = reply ? acc->a.home : unit;
                q = loopPort_(acc->a, reply != 0, false, t0); q += loopLinks_(from, to, t0 + q, (double)flitsFor_(from, reply ? acc->a.rctrl != 0 : acc->a.ctrl != 0));
            }
            loopArr_.emplace(std::make_pair(gem5::curTickRef() + loopTick_(q + (double)(reply ? acc->a.lr : acc->a.lq)), std::make_pair(acc->id, reply)), acc); return; }   // (1.14.45)
        const uint64_t tag = loopInject_(src, dst, ctrl, busTag, maxTick);
        LoopPkt p; p.acc = acc; p.reply = reply; p.t = gem5::curTickRef(); p.src = src; p.dst = dst; p.ctrl = ctrl ? 1 : 0;
        loopFly_.emplace(tag, std::move(p));
    }
    uint64_t loopInject_(uint32_t src, uint32_t dst, bool ctrl, uint32_t busTag, gem5::Tick& maxTick) {
        (void)maxTick;
        const gem5::Tick now = gem5::curTickRef();
        auto msg = std::make_shared<gem5::ruby::SimpleMessage>(src, dst, ctrl ? gem5::ruby::MessageSizeType::Control : gem5::ruby::MessageSizeType::Data, now);
        const uint64_t tag = loopTag_++;
        msg->setTag(tag); msg->setBusTag(busTag);
        const uint32_t dir = busTag & 3u;
        if (garnetNet_->hasBusPath() && !ctrl && (dir == 1u || dir == 2u)) {   // (1.14.34): offer instead of booking on arrival
            if (garnetNet_->offerBusPath(tag, src, dst, now, (int)dir, (int)((busTag >> 8) & 0xffu),
                                         (int)((busTag >> 16) & 0xffu), (int)flitsFor_(src, false))) {
                loopQueued_.emplace(tag, std::make_pair(src, std::move(msg)));
                countPacket_(src, dst, getHopCount(src, dst), ctrl);
                return tag;
            }
        }
        toNetBufs_[src][0]->enqueue(msg, now, uint64_t(1));
        countPacket_(src, dst, getHopCount(src, dst), ctrl);
        return tag;
    }
    void loopDispatch_(gem5::Tick now, gem5::Tick& maxTick) {   // (1.14.34): book lines ready at now (or bound-run ahead)
        if (!garnetNet_->hasBusPath()) return;
        std::vector<gem5::ruby::garnet::GarnetNetwork::BusPathOut> ready;
        garnetNet_->dispatchBusPath(now, ready);
        for (auto& bo : ready) {
            auto it = loopQueued_.find(bo.cookie);
            if (it == loopQueued_.end()) continue;
            const uint32_t src = it->second.first;
            auto msg = std::move(it->second.second);
            loopQueued_.erase(it);
            if (bo.booked && bo.sched) {
                msg->setBusSchedule(bo.sched);
                const gem5::Tick enq = std::max<gem5::Tick>(now, (gem5::Tick)bo.enqTick);
                if (maxTick != gem5::MaxTick && enq + 1000000 > maxTick) maxTick = enq + 1000000;
                if (enq <= now) toNetBufs_[src][0]->enqueue(msg, now, uint64_t(1));
                else loopStaged_[enq].push_back({src, std::move(msg)});
            } else {
                if (maxTick != gem5::MaxTick && now + 1000000 > maxTick) maxTick = now + 1000000;
                toNetBufs_[src][0]->enqueue(msg, now, uint64_t(1));
            }
        }
    }
    /* ---- the network as a stage of the DRAM replay (1.14.27; simulation.det_closed_loop, MPI ranks as threads) ----
     * There the DRAM replay runs the clock, on the ranks' real time, and settles every rank's clock. It hands each leg of a remote access to the
     * network (stageSend) and moves the network along with its own clock (stageRun): the request enters when the core issues it, the controller
     * gets it when it is delivered, and the access ends when its reply is. Times are device cycles on the records' axis. garnetLock_ held by the
     * public functions; the caller holds the replay's lock, which nothing takes under garnetLock_ in these runs. */
    struct StagePkt { uint64_t id = 0; uint8_t reply = 0; gem5::Tick t = 0; uint32_t src = 0, dst = 0; uint8_t ctrl = 0; uint32_t busTag = 0; };
    std::map<std::pair<gem5::Tick, uint64_t>, StagePkt> stageDue_;   // not injected yet: (tick, order)
    std::unordered_map<uint64_t, StagePkt> stageFly_;
    std::map<uint64_t, uint32_t> stageMin_;                          // per pair: the smallest latency since the last publication
    bool stageMode_ = false, stageOn_ = false; gem5::Tick stageReady_ = gem5::MaxTick; uint64_t stageOrd_ = 0, stageLate_ = 0, stageLat_ = 0; uint32_t stageDel_ = 0;
    void stageStart_() {
        resetGarnetState(); gem5::curTickRef() = 0;
        loopBase_ = 0.0; stageOn_ = true; stageReady_ = gem5::MaxTick;
        loopStaged_.clear(); loopQueued_.clear();
        if (busMask_) gem5::ruby::garnet::BusArbiter::setBatch(1, (uint64_t)loopBase_, (double)fabDen_ / (double)fabNum_);
        if (garnetNet_->hasBusPath()) {
            garnetNet_->clearBusPathQueue();
            garnetNet_->setBusPathBatch((uint64_t)loopBase_, (double)fabDen_ / (double)fabNum_);
        }
        for (uint32_t d = 0; d < numNodes_; ++d) fromNetBufs_[d][0]->setReadyHook(&stageReady_);
    }
    void stagePut_(uint64_t id, bool reply, uint32_t src, uint32_t dst, bool ctrl, uint32_t busTag, double at) {
        if (!garnetInitialized_) initGarnetNetwork();
        if (!stageOn_) stageStart_();
        gem5::Tick t = loopTick_(at - loopBase_);
        if (t < gem5::curTickRef()) { t = gem5::curTickRef(); stageLate_++; }
        StagePkt p; p.id = id; p.reply = reply ? 1 : 0; p.src = src; p.dst = dst; p.ctrl = ctrl ? 1 : 0; p.busTag = busTag;
        stageDue_.emplace(std::make_pair(t, stageOrd_++), p);
    }
    /* a phase's recorded packets (messages between ranks, a hop without a DRAM record): into the same network, at their times */
    void stageFold_(const std::vector<BatchAccess>& batch) {   // garnetLock_ held
        for (const auto& a : batch)
            if (a.src != a.dst && a.src < numNodes_ && a.dst < numNodes_) stagePut_(0, false, a.src, a.dst, a.ctrl != 0, a.busTag, (double)a.cycle);
    }
    /* what the legs measured since the last barrier: each pair at the smallest latency of its path group, which is what an access is charged
     * for its legs; the time beyond it is settled with the access (DramEpochReplay) */
    void stagePublish_(uint64_t phaseNum) {
        futex_lock(&garnetLock_);
        std::map<uint64_t, std::pair<uint64_t, uint32_t>> pp;
        if (!stageMin_.empty()) {
            futex_lock(&epochLock_);
            for (const auto& kv : stageMin_) l0Of_(kv.first, kv.second);
            for (const auto& kv : stageMin_) pp[kv.first] = std::make_pair((uint64_t)measuredL0_(kv.first), 1u);
            if (frozenPublish_) {   // a single-process run: published with the epoch at the barrier, as runLoop_ does
                uint64_t ep = phaseNum / (detEpochPhases_ > 0 ? detEpochPhases_ : 1);
                if (cutAxis_ && anyPublished_ && ep <= lastPublishedEpoch_) ep = lastPublishedEpoch_ + 1;
                auto& acc = epochPairAcc_[ep];
                for (const auto& kv : pp) { auto& q = acc[kv.first]; q.first += kv.second.first; q.second++; }
            }
            futex_unlock(&epochLock_);
            if (!frozenPublish_) foldEpochPairs_(phaseNum, pp);
            stageMin_.clear();
        }
        if (stageDel_) {
            foldEpochLat_(phaseNum, stageLat_, stageDel_);
            stats_.total_packets += stageDel_; stats_.total_latency += stageLat_;
            stageDel_ = 0; stageLat_ = 0;
        }
        futex_unlock(&garnetLock_);
    }
    gem5::Tick stageNeed_() const {   // the next tick at which the stage itself has something to do
        gem5::Tick n = gem5::MaxTick;
        if (!stageDue_.empty()) n = std::min(n, stageDue_.begin()->first.first);
        if (!loopStaged_.empty()) n = std::min(n, (gem5::Tick)loopStaged_.begin()->first);
        if (garnetNet_ && garnetNet_->hasBusPath()) n = std::min(n, (gem5::Tick)garnetNet_->nextBusPathTick());   // (1.14.34)
        if (stageReady_ != gem5::MaxTick) n = std::min(n, std::max(stageReady_, gem5::curTickRef() + 1));
        return n;
    }
public:
    struct StageEnd { uint64_t id; bool reply; double at; };   // a leg that was delivered, and when
    std::multimap<double, StageEnd> stageAfter_; uint64_t stagePast_ = 0;   // legs after the timed region's end, by their arrival; garnetLock_
    /* one leg; id 0: nobody waits for it (a message between ranks) */
    void stageSend(uint64_t id, bool reply, uint32_t src, uint32_t dst, bool ctrl, uint32_t busTag, double at) {
        futex_lock(&garnetLock_);
        /* a leg after the end of the timed region (the ranks' tail runs on the PEs) is outside what the run prices, as in runBatchDrain_: it takes its
         * path's unloaded latency and neither enters the network nor its counters */
        const uint64_t endC = roiEndCycle_.load(std::memory_order_acquire);
        if (endC != UINT64_MAX && at > (double)endC) {
            stagePast_++;
            if (id) {
                futex_lock(&epochLock_); const uint32_t l0 = measuredL0_((ctrl ? kPairCtrlKey : 0) | ((uint64_t)src << 32) | dst); futex_unlock(&epochLock_);
                stageAfter_.emplace(at + (double)l0, StageEnd{id, reply, at + (double)l0});
            }
        } else stagePut_(id, reply, src, dst, ctrl, busTag, at);
        futex_unlock(&garnetLock_);
    }
    /* runs the network up to time `until`; the legs delivered on the way, in order. Returns the time of its next event (infinity: it is empty) */
    double stageRun(double until, std::vector<StageEnd>& out) {
        futex_lock(&garnetLock_);
        double nextAt = std::numeric_limits<double>::infinity();
        if (stageOn_) {
            const double rel = (until - loopBase_) * (double)fabNum_ / (double)fabDen_;
            const gem5::Tick lim = rel <= 0.0 ? 0 : (gem5::Tick)std::floor(rel + 1e-6);
            if (garnetNet_->hasBusPath()) garnetNet_->pruneBusPath((uint64_t)(loopBase_ + loopDev_(gem5::curTickRef())));
            for (;;) {
                const gem5::Tick now = gem5::curTickRef();
                while (!loopStaged_.empty() && loopStaged_.begin()->first <= now) {
                    for (auto& sm : loopStaged_.begin()->second) toNetBufs_[sm.first][0]->enqueue(sm.second, now, uint64_t(1));
                    loopStaged_.erase(loopStaged_.begin());
                }
                while (!stageDue_.empty() && stageDue_.begin()->first.first <= now) {
                    StagePkt p = stageDue_.begin()->second; stageDue_.erase(stageDue_.begin());
                    gem5::Tick unused = gem5::MaxTick; p.t = now;
                    const uint64_t tag = loopInject_(p.src, p.dst, p.ctrl != 0, p.busTag, unused);
                    stageFly_.emplace(tag, p);
                }
                if (garnetNet_->hasBusPath()) {   // (1.14.34)
                    gem5::Tick unused = gem5::MaxTick;
                    loopDispatch_(now, unused);
                }
                if (now >= stageReady_) {
                    stageReady_ = gem5::MaxTick;
                    for (uint32_t d = 0; d < numNodes_; ++d) {
                        auto* buf = fromNetBufs_[d][0];
                        while (buf->isReady(now)) {
                            auto m = std::dynamic_pointer_cast<gem5::ruby::SimpleMessage>(buf->peekMsgPtr());
                            const uint64_t tag = m ? m->getTag() : 0;
                            buf->dequeue(now);
                            auto it = stageFly_.find(tag);
                            if (it == stageFly_.end()) continue;
                            const StagePkt p = it->second; stageFly_.erase(it);
                            const uint32_t lat = (uint32_t)fabToDev_(now - p.t);
                            stageLat_ += lat; stageDel_++;
                            auto& pm = stageMin_[(p.ctrl ? kPairCtrlKey : 0) | ((uint64_t)p.src << 32) | p.dst];
                            if (pm == 0 || lat < pm) pm = lat;
                            if (p.id) out.push_back(StageEnd{p.id, p.reply != 0, loopBase_ + loopDev_(now)});
                        }
                        if (buf->readyTime() < stageReady_) stageReady_ = buf->readyTime();
                    }
                    continue;
                }
                const gem5::Tick need = stageNeed_(), ev = gem5::EventQueue::instance().nextEventTime(), next = std::min(need, ev);
                if (next == gem5::MaxTick) break;
                if (next > lim) { nextAt = loopBase_ + loopDev_(next); break; }
                if (need < ev) gem5::curTickRef() = need;
                else if (!gem5::EventQueue::instance().processOneEvent()) gem5::curTickRef()++;
            }
            garnetTick_ = gem5::curTickRef();
        }
        if (!stageAfter_.empty()) {   // the legs after the region's end, in time order with the others
            const size_t n0 = out.size();
            while (!stageAfter_.empty() && stageAfter_.begin()->first <= until + 1e-6) { out.push_back(stageAfter_.begin()->second); stageAfter_.erase(stageAfter_.begin()); }
            if (out.size() > n0 && n0) std::stable_sort(out.begin(), out.end(), [](const StageEnd& a, const StageEnd& b) { return a.at < b.at; });
            if (!stageAfter_.empty()) nextAt = std::min(nextAt, stageAfter_.begin()->first);
        }
        futex_unlock(&garnetLock_);
        return nextAt;
    }
    /* set with DramEpochReplay::setRealTime: the DRAM replay runs this network (simulation.det_closed_loop, ranks as threads) */
    void setStageMode(bool on) { stageMode_ = on && closedLoop_; }
    bool stageMode() const { return stageMode_; }
    void stageRestart() {   // (1.14.72): the network is empty; the next leg starts it at time 0 of its axis
        futex_lock(&garnetLock_); stageDue_.clear(); stageFly_.clear(); stageAfter_.clear(); stageOn_ = false; futex_unlock(&garnetLock_);
    }
    size_t stageHeld() { futex_lock(&garnetLock_); const size_t n = stageDue_.size() + stageFly_.size(); futex_unlock(&garnetLock_); return n; }
private:
    static FILE* loopDump_() {   // debug only: every access of the closed loop: pe, src, dst, recorded issue, charged request / memory / reply, actual issue, memory, completion
        static FILE* f = []() -> FILE* { const char* n = getenv("PIMID_LOOP_DUMP"); return n ? fopen(n, "w") : nullptr; }();
        return f;
    }
    void loopDone_(const LoopRef& k, double t) {
        k->da = t;
        if (k->a.tag && netDoneFn_) netDoneFn_(k->a.pe, k->a.tag, k->da - k->ia, (double)k->a.lq + (double)k->a.rem + (double)k->a.lr);   // (1.14.72)
        if (FILE* f = loopDump_()) fprintf(f, "%u,%u,%u,%.0f,%u,%u,%u,%.1f,%.1f,%.1f\n", k->a.pe, k->a.src, k->a.dst, k->s + (double)k->a.dly, k->a.lq, k->a.rem, k->a.lr, k->ia, k->mem, k->da);
        loopSum_.n++; loopSum_.charged += (double)k->a.lq + (double)k->a.lr; loopSum_.met += k->da - k->ia - k->mem; loopSum_.mem += k->mem; loopSum_.rem += (double)k->a.rem;
        loopSum_.gap += k->s - k->prevC;
        for (auto& w : k->onDone) loopWake_(w.first, t + w.second);
        k->onDone.clear();
    }
    /* the earliest actual time of the PE's next access, not recorded yet (recorded at E or later); < 0: not known before something completes */
    double loopBehind_(const LoopPe& P) const {   // the slip of the last access issued, or what the oldest one waiting is behind by now if that is more
        return P.wait.empty() ? P.slip : std::max(P.slip, loopDev_(garnetTick_) - P.wait.front()->s);
    }
    double loopPaidOf_(const LoopPe& P) const { return P.pe < kLoopPes ? (double)loopClk_[P.pe].dly.load(std::memory_order_relaxed) : 0.0; }
    double loopBound_(const LoopPe& P, double E) const {
        if (P.known || !P.last) return -1.0;
        if (P.bank) {   // its next access waits for all of them, or for the one that ended last before it, or follows the last issue: the earliest of these
            double mc = -1.0, md = -1.0; bool open = false; for (const auto& j : P.grp) { mc = std::max(mc, j->c); md = std::max(md, j->da); open = open || j->da < 0.0; }
            const double follow = P.last->ia + std::max(0.0, E - P.last->s);   // it follows the last one
            if (P.last->a.bk.dma)   // another line of the block, or it waits for the whole block, which can be over before the time it was charged
                return open ? follow : std::max(P.last->ia, std::min(follow, md + std::max(0.0, E - mc)));
            if (!open && mc <= E) return md + (E - mc);
            double b = follow;
            for (const auto& j : P.grp) if (j->da >= 0.0 && j->c >= P.last->s) b = std::min(b, j->da + std::max(0.0, E - j->c));
            return std::max(b, P.last->ia);
        }
        if (P.out) return P.overlaps ? P.last->ia + std::max(0.0, E - P.last->s) : -1.0;
        double mc = -1.0, md = -1.0; for (const auto& j : P.grp) { mc = std::max(mc, j->c); md = std::max(md, j->da); }
        return md + std::max(0.0, E - mc);
    }
    /* the closed-loop replay of one phase's records; flush: run until nothing is left (the end of the records on this clock) */
    void runLoop_(std::vector<BatchAccess>& batch, uint64_t phaseNum, bool flush) {   // garnetLock_ held
        const bool fixed = bankLoop(), busPath = !fixed && garnetNet_->hasBusPath(); const uint32_t nets = fixed ? 0 : numNodes_;   // (1.14.45): fixed: no network behind it
        std::sort(batch.begin(), batch.end(), [](const BatchAccess& a, const BatchAccess& b) {
            if (a.cycle != b.cycle) return a.cycle < b.cycle;
            if (a.pe != b.pe) return a.pe < b.pe;
            if (a.src != b.src) return a.src < b.src;
            return a.dst < b.dst; });
        if (!loopOn_) {
            if (batch.empty()) return;
            if (!fixed) resetGarnetState();
            gem5::curTickRef() = 0;
            loopBase_ = (double)batch.front().cycle; loopOn_ = true;
            if (!fixed && busMask_) gem5::ruby::garnet::BusArbiter::setBatch(1, batch.front().cycle, (double)fabDen_ / (double)fabNum_);
            if (busPath) garnetNet_->setBusPathBatch(batch.front().cycle, (double)fabDen_ / (double)fabNum_);
        }
        if (busPath) garnetNet_->pruneBusPath((uint64_t)(loopBase_ + loopDev_(gem5::curTickRef())));
        const double pl = (double)(epochDevCycles_ > 0 ? epochDevCycles_ / (detEpochPhases_ > 0 ? detEpochPhases_ : 1) : 10000);
        {   // the PEs' slips: their median is the replay's. (1.14.40): a PE far ahead of it is not held back: with slow writes PEs are thousands of cycles apart for good reasons
            std::vector<double> v;
            for (auto& kv : loopPe_) {
                LoopPe& P = kv.second;
                const double paid = loopPaidOf_(P);
                if (P.known || P.out || !P.last) { if (P.last) v.push_back(loopBehind_(P) - paid); continue; }
                double mc = -1.0, md = -1.0; for (const auto& j : P.grp) { mc = std::max(mc, j->c); md = std::max(md, j->da); }
                P.slip = md - mc; v.push_back(P.slip - paid);
            }
            if (!v.empty()) { std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end()); loopSlip_ = v[v.size() / 2]; }
        }
        loopSum_ = LoopSum(); loopServe_.clear();
        uint32_t valid = 0;
        for (const auto& a : batch) if ((a.src != a.dst || a.local) && (fixed ? a.rt != 0 : a.src < numNodes_ && a.dst < numNodes_)) { loopAdd_(a); valid += a.rt == 1 ? 2 : 1; }
        const double E = loopEnd_ ? (double)loopEnd_ - loopBase_ : (batch.empty() ? 0.0 : (double)batch.back().cycle + 1.0 - loopBase_);
        double horizon = std::numeric_limits<double>::infinity();
        auto bound = [&](const LoopPe& P) { if (flush) return; const double b = loopBound_(P, E - loopPaidOf_(P)); if (b >= 0.0) horizon = std::min(horizon, b); };
        for (const auto& kv : loopPe_) bound(kv.second);

        std::map<uint64_t, std::pair<uint64_t,uint32_t>> perPairLat;
        std::map<uint64_t, uint32_t> perPairMin;
        uint64_t totalLat = 0; uint32_t delivered = 0;
        gem5::Tick minReady = gem5::MaxTick;
        for (uint32_t d = 0; d < nets; ++d) { auto* b = fromNetBufs_[d][0]; b->setReadyHook(&minReady); if (b->readyTime() < minReady) minReady = b->readyTime(); }
        /* the limit counts from the end of these records, not from now: ranks that wait for each other leave the network idle for many phases */
        gem5::Tick maxTick = std::max(gem5::curTickRef(), loopTick_(E + std::max(0.0, loopSlip_))) + devToFab_((uint64_t)(valid + loopFly_.size() + loopArr_.size() + loopReady_.size()) * 256 + 1000000 + (uint64_t)(4.0 * pl));
        if (busPath && garnetNet_->busPathWaiting() > 0) {   // (1.14.34)
            const gem5::Tick bpNext = (gem5::Tick)garnetNet_->nextBusPathTick();
            if (bpNext != gem5::MaxTick && bpNext + 1000000 > maxTick) maxTick = bpNext + 1000000;
        }
        auto arrived = [&](const LoopRef& k, bool reply, double arr) {   // a message is where it goes: the request at the memory, the reply at its PE
            const BatchAccess& a = k->a;
            if (!reply && a.mseq && joinArrive_ && joinArrive_(a.pe, a.mseq, loopBase_ + arr)) {
                k->mem = arr; loopAtMem_[std::make_pair(a.pe, a.mseq)] = k; joinUsed_ = true; return;
            }
            if (!reply) {
                const double rel = loopMemTime_(a, arr); k->mem = rel - arr;
                if (a.rt == 1) { loopReady_.emplace(LoopKey(loopTick_(rel), std::make_pair(k->id, (uint8_t)1)), k); return; }
                loopDone_(k, rel + (double)a.lr);
            } else loopDone_(k, arr);
            LoopPe& P = loopPe_[a.pe]; P.out--;
            if (!P.known && (!P.out || P.bank)) bound(P);
        };
        while (gem5::curTickRef() < maxTick) {
            const gem5::Tick now = gem5::curTickRef();
            while (!loopStaged_.empty() && loopStaged_.begin()->first <= now) {
                for (auto& sm : loopStaged_.begin()->second) toNetBufs_[sm.first][0]->enqueue(sm.second, now, uint64_t(1));
                loopStaged_.erase(loopStaged_.begin());
            }
            while (!loopReady_.empty() && loopReady_.begin()->first.first <= now) {
                const bool reply = loopReady_.begin()->first.second.second == 1, atBank = loopReady_.begin()->first.second.second == 2;
                if (loopReady_.begin()->first.first < now) {
                    loopLate_++;
                    const LoopRef& k = loopReady_.begin()->second;
                    if (k->a.rt && loopReady_.begin()->first.second.second == 0) {
                        auto p = loopPe_.find(k->a.pe); const double f = loopDev_(now) - loopDev_(loopReady_.begin()->first.first) + (p != loopPe_.end() ? p->second.inh : 0.0);
                        if (p != loopPe_.end() && f > p->second.forced) { p->second.forced = f; p->second.fMem = k->a.mdly; }
                    }
                }
                LoopRef k = loopReady_.begin()->second; loopReady_.erase(loopReady_.begin());
                const BatchAccess& a = k->a;
                if (reply) { loopEnqueue_(a.dst, a.src, a.rctrl != 0, a.rtag, k, 1, maxTick); continue; }
                if (atBank) {   // a PE's own access has reached its bank
                    loopDone_(k, loopOwnEnd_(k));
                    LoopPe& P = loopPe_[a.pe]; P.out--;
                    if (!P.known) bound(P);
                    continue;
                }
                if (!a.local) loopEnqueue_(a.src, a.dst, a.ctrl != 0, a.busTag, k, 0, maxTick);
                loopIssued_++;
                if (!a.rt) continue;
                k->ia = a.local ? k->t0 : loopDev_(now);
                if (a.local && !a.bk.post) loopReady_.emplace(LoopKey(loopTick_(k->ia + (double)a.bk.toBank), std::make_pair(k->id, (uint8_t)2)), k);
                LoopPe& P = loopPe_[a.pe];
                { auto w = std::find(P.wait.begin(), P.wait.end(), k); if (w != P.wait.end()) P.wait.erase(w); }   // the first one: a PE's accesses are issued in order
                P.known--; P.out++; P.slip = k->ia - k->s; P.iref = (double)a.ref; P.issued = true;
                for (auto& w : k->onIssue) loopWake_(w.first, k->ia + w.second);
                k->onIssue.clear();
                if (a.local && a.bk.post) { loopDone_(k, loopOwnEnd_(k)); P.out--; if (!P.known) bound(P); }   // acknowledged before it reaches its bank: booked and answered at its issue
                else if (!P.known) bound(P);
            }
            if (busPath) {   // (1.14.34)
                loopDispatch_(now, maxTick);
                if (garnetNet_->busPathWaiting() > 0) {
                    const gem5::Tick bpNext = (gem5::Tick)garnetNet_->nextBusPathTick();
                    const gem5::Tick want = (bpNext != gem5::MaxTick) ? (bpNext + 1000000) : (now + 1000000);
                    if (want > maxTick) maxTick = want;
                }
            }
            if (!loopArr_.empty() && loopArr_.begin()->first.first <= now) {   // (1.14.45)
                const bool reply = loopArr_.begin()->first.second.second != 0; const LoopRef k = loopArr_.begin()->second; loopArr_.erase(loopArr_.begin());
                double at = loopDev_(now); if (k->a.home != ~0u) at += loopPort_(k->a, reply, true, at);
                arrived(k, reply, at); continue;
            }
            if (now >= minReady) {
                minReady = gem5::MaxTick;
                for (uint32_t d = 0; d < nets; ++d) {
                    auto* buf = fromNetBufs_[d][0];
                    while (buf->isReady(now)) {
                        auto m = std::dynamic_pointer_cast<gem5::ruby::SimpleMessage>(buf->peekMsgPtr());
                        const uint64_t tag = m ? m->getTag() : 0;
                        buf->dequeue(now);
                        auto it = loopFly_.find(tag);
                        if (it == loopFly_.end()) continue;
                        LoopPkt p = std::move(it->second); loopFly_.erase(it);
                        const uint32_t lat = (uint32_t)fabToDev_(now - p.t);
                        totalLat += lat; delivered++;
                        const uint64_t key = (p.ctrl ? kPairCtrlKey : 0) | ((uint64_t)p.src << 32) | p.dst;
                        auto& pp = perPairLat[key]; pp.first += lat; pp.second++;
                        auto& pm = perPairMin[key]; if (pm == 0 || lat < pm) pm = lat;
                        if (p.acc->a.rt) arrived(p.acc, p.reply != 0, loopDev_(now));
                    }
                    if (buf->readyTime() < minReady) minReady = buf->readyTime();
                }
                continue;   // what the arrivals released may be due now
            }
            gem5::Tick need = gem5::MaxTick;
            if (!loopReady_.empty()) need = std::min(need, loopReady_.begin()->first.first);
            if (!loopStaged_.empty()) need = std::min(need, (gem5::Tick)loopStaged_.begin()->first);
            if (!loopArr_.empty()) need = std::min(need, loopArr_.begin()->first.first);
            if (busPath) need = std::min(need, (gem5::Tick)garnetNet_->nextBusPathTick());   // (1.14.34)
            if (minReady != gem5::MaxTick) need = std::min(need, std::max(minReady, now + 1));
            const gem5::Tick ev = fixed ? gem5::MaxTick : gem5::EventQueue::instance().nextEventTime();
            const gem5::Tick next = std::min(need, ev);
            if (!loopAtMem_.empty()) {   // the memory first: up to the network's next event, or to its own
                const double lim = next == gem5::MaxTick ? horizon : std::min(horizon, loopDev_(next));
                joinEnds_.clear(); joinRun_(loopBase_ + lim, joinEnds_);
                for (const auto& d : joinEnds_) {
                    auto m = loopAtMem_.find(std::make_pair(d.pe, d.seq));
                    if (m == loopAtMem_.end()) continue;
                    const LoopRef k = m->second; loopAtMem_.erase(m);
                    const double at = std::max(d.at - loopBase_, loopDev_(now)); k->mem = at - k->mem;
                    if (k->a.rt == 1) { loopReady_.emplace(LoopKey(std::max(loopTick_(at), now), std::make_pair(k->id, (uint8_t)1)), k); continue; }
                    loopDone_(k, at + (double)k->a.lr);
                    LoopPe& P = loopPe_[k->a.pe]; P.out--;
                    if (!P.known && !P.out) bound(P);
                }
                if (!joinEnds_.empty()) continue;
                if (next == gem5::MaxTick && !(horizon < 1e17)) { warn("[GarnetNetwork] closed-loop replay: phase %lu: %zu access(es) without an end in the DRAM controller", phaseNum, loopAtMem_.size()); break; }
            }
            if (next == gem5::MaxTick) break;                                    // nothing left
            if (loopDev_(next) >= horizon) break;                                // the next phase's records are needed
            if (need < ev) gem5::curTickRef() = need;
            else if (!gem5::EventQueue::instance().processOneEvent()) gem5::curTickRef()++;
        }
        for (uint32_t d = 0; d < nets; ++d) fromNetBufs_[d][0]->setReadyHook(nullptr);
        joinNow_ = loopBase_ + ((loopReady_.empty() && loopFly_.empty() && loopArr_.empty() && loopAtMem_.empty()) ? horizon : std::min(horizon, std::max(loopDev_(gem5::curTickRef()), 0.0)));
        if (gem5::curTickRef() >= maxTick)
            warn("[GarnetNetwork] closed-loop replay: phase %lu stopped at the safety limit with %zu packets in flight", phaseNum, loopFly_.size() + loopArr_.size());

        if (fixed) { futex_lock(&epochLock_); loopWaits_(phaseNum / (detEpochPhases_ > 0 ? detEpochPhases_ : 1)); futex_unlock(&epochLock_); }   // (1.14.45)
        if (delivered > 0) {
            const uint32_t newAvg = (uint32_t)(totalLat / delivered), oldAvg = batchAvgLatency_.load(std::memory_order_relaxed);
            uint32_t next = (oldAvg == 0) ? newAvg : (oldAvg + newAvg) / 2;
            if (frozenPublish_) {
                next = oldAvg;
                uint64_t ep = phaseNum / (detEpochPhases_ > 0 ? detEpochPhases_ : 1);
                futex_lock(&epochLock_);
                if (cutAxis_ && anyPublished_ && ep <= lastPublishedEpoch_) { ep = lastPublishedEpoch_ + 1; lateEpochPkts_ += delivered; }
                auto& acc = epochPairAcc_[ep];
                /* a pair's unloaded latency: the smallest of its path group (l0obs_); a pair whose only message met a long queue has none of its own. See frozenWait */
                for (const auto& kv : perPairMin) l0Of_(kv.first, kv.second);
                for (const auto& kv : perPairMin) { auto& q = acc[kv.first]; q.first += measuredL0_(kv.first); q.second++; }
                loopWaits_(ep);
                futex_unlock(&epochLock_);
            } else {
                batchAvgLatency_.store(next, std::memory_order_relaxed);
                ensurePairTable_();
                for (const auto& kv : perPairLat) {
                    const uint32_t ps = (uint32_t)((kv.first >> 32) & 0x7fffffffu), pd = (uint32_t)(kv.first & 0xffffffffu);
                    if (!pairLat_ || ps >= pairLatN_ || pd >= pairLatN_) continue;
                    const uint32_t nv = (uint32_t)(kv.second.first / kv.second.second);
                    auto& cell = pairLat_[pairIdx_(ps, pd, (kv.first & kPairCtrlKey) != 0)];
                    const uint32_t ov = cell.load(std::memory_order_relaxed);
                    cell.store(ov == 0 ? nv : (ov + nv) / 2, std::memory_order_relaxed);
                }
            }
            if (phaseNum <= 5 || phaseNum % 100 == 0 || loadDbg_)
                info("[GarnetBatch] phase=%lu batch=%u delivered=%u avgLat=%u smooth=%u->%u ticks=%lu loop: slip %.0f cycles (paid %lu), in flight %zu, waiting %zu, late %lu of %lu; per access: charged %.1f met %.1f memory %.1f own %.1f (%lu), memory charged %.1f",
                     phaseNum, valid, delivered, newAvg, oldAvg, next, (unsigned long)gem5::curTickRef(), loopSlip_, (unsigned long)loopPaid_, loopFly_.size(), loopReady_.size(),
                     (unsigned long)loopLate_, (unsigned long)loopIssued_, loopSum_.n ? loopSum_.charged / loopSum_.n : 0.0, loopSum_.n ? loopSum_.met / loopSum_.n : 0.0,
                     loopSum_.n ? loopSum_.mem / loopSum_.n : 0.0, loopSum_.n ? loopSum_.gap / loopSum_.n : 0.0, (unsigned long)loopSum_.n, loopSum_.n ? loopSum_.rem / loopSum_.n : 0.0);
        }
        foldEpochLat_(phaseNum, totalLat, delivered);
        if (!frozenPublish_ && !fixed) foldEpochPairs_(phaseNum, perPairLat);
        stats_.total_packets += delivered;
        stats_.total_latency += totalLat;
        garnetTick_ = gem5::curTickRef();
        if (flush) {
            loopOwed_.clear(); loopForced_.clear();
            for (const auto& kv : loopPe_) {
                const LoopPe& P = kv.second; double mc = -1.0, md = -1.0;
                for (const auto& j : P.grp) { mc = std::max(mc, j->c); md = std::max(md, j->da); }
                if (md >= 0.0) { const double lb = kv.first < kLoopPes ? loopClk_[kv.first].lineBase : 0.0; loopOwed_[kv.first] = md - mc - loopPaidOf_(P) - lb; if (P.forced >= 1.0) loopForced_[kv.first] = std::make_pair(P.forced, std::max(P.fMem, P.used)); }
            }
            loopClear_();
        }
    }
    /**
     * Core Garnet drain over an already-claimed batch. Holds garnetLock_ for the
     * duration (the shared gem5 Garnet network is single cycle-accurate engine).
     * Publishes the rolling EWMA into batchAvgLatency_ (atomic) on completion.
     * Callable from any thread (uses thread_local gem5 tick/EventQueue).
     */
    void runBatchDrain_(std::vector<BatchAccess> batch, uint64_t phaseNum) {
        /* (1.12.171): a record stamped after the ROI window closed (the message-passing tail that runs on the device
         * PEs once the kernel window is over) is outside what the run prices: it is neither replayed nor counted,
         * so the counters of the link duty and the router duty cover the window they are spread over. */
        {
            const uint64_t endC = roiEndCycle_.load(std::memory_order_acquire);
            if (endC != UINT64_MAX) {
                batch.erase(std::remove_if(batch.begin(), batch.end(),
                                           [endC](const BatchAccess& a) { return a.cycle > endC; }), batch.end());
                if (batch.empty()) return;
            }
        }
        futex_lock(&garnetLock_);

        if (bankLoop()) { runLoop_(batch, phaseNum, false); futex_unlock(&garnetLock_); return; }   // (1.14.45)
        if (!garnetInitialized_) {
            initGarnetNetwork();
        }

        if (stageMode_) { stageFold_(batch); futex_unlock(&garnetLock_); return; }   // (1.14.27)
        if (closedLoop_) {   // (1.14.27)
            runLoop_(batch, phaseNum, false);
            futex_unlock(&garnetLock_);
            return;
        }

        // Reset Garnet for each phase -- clean slate
        resetGarnetState();

        // -- Sort by ZSim cycle timestamp so packets enter Garnet in the order
        //    they'd naturally occur in real hardware. TOTAL order (cycle, src,
        //    dst): equal-cycle ties resolve identically everywhere, so the N
        //    per-rank replicas replaying the same merged multi-rank stream
        //    stay deterministic (equal records are interchangeable). --
        std::sort(batch.begin(), batch.end(),
                  [](const BatchAccess& a, const BatchAccess& b) {
                      if (a.cycle != b.cycle) return a.cycle < b.cycle;
                      if (a.src != b.src) return a.src < b.src;
                      return a.dst < b.dst;
                  });

        // Normalize timestamps: offset so the first packet is at tick 0
        uint64_t baseTime = batch.empty() ? 0 : batch[0].cycle;
        const bool busPathOn = (garnetNet_ && garnetNet_->hasBusPath());
        if (busMask_) {   // (1.14.21): the buses keep their state across batches on the simulated axis; debug: which batch the grants belong to
            static const bool trc = (getenv("PIMID_DEBUG_CHECKS") != nullptr);
            static uint64_t seq = 0;
            gem5::ruby::garnet::BusArbiter::setBatch(++seq, baseTime, (double)fabDen_ / (double)fabNum_);
            if (trc) {
                fprintf(stderr, "BUSTRACE batch %llu base %llu fab %llu/%llu records %zu\n", (unsigned long long)seq, (unsigned long long)baseTime,
                        (unsigned long long)fabNum_, (unsigned long long)fabDen_, batch.size());
            }
        }
        if (busPathOn) {   // (1.14.27): path bookings persist across batches on the absolute axis; prune as batches advance
            garnetNet_->pruneBusPath(baseTime);
            garnetNet_->setBusPathBatch(baseTime, (double)fabDen_ / (double)fabNum_);
        }
        gem5::curTickRef() = 0;

        // DIAG (PIMID_NOC_DIAG_SPAN=1): a drain's wall cost is dominated by the
        // batch's CYCLE SPAN (the replay ticks through the whole injection
        // window). A span of ~1 phase is healthy; a span of ~the whole run
        // means some records carry stale clocks. Print span + the stale
        // records' sources so the bad clock domain can be identified.
        static const bool diagSpan = (getenv("PIMID_NOC_DIAG_SPAN") != nullptr);
        if (diagSpan && !batch.empty()) {
            uint64_t minC = batch.front().cycle, maxC = batch.back().cycle;
            info("[SpanDiag] phase=%lu n=%zu minCyc=%lu maxCyc=%lu span=%lu",
                 phaseNum, batch.size(), minC, maxC, maxC - minC);
            if (maxC - minC > 1000000) {   // >100 phases: list the stragglers
                uint32_t shown = 0;
                for (auto& a : batch) {
                    if (maxC - a.cycle > 1000000 && shown < 8) {
                        info("[SpanDiag]   stale rec: src=%u dst=%u cyc=%lu "
                             "(%lu behind max)", a.src, a.dst, a.cycle,
                             maxC - a.cycle);
                        shown++;
                    }
                }
            }
        }

        // -- Natural inject-and-drain: inject each packet at its
        //    actual ZSim timestamp, let Garnet route them all
        //    concurrently. The network physically models contention. --
        uint64_t tag = 1;
        std::unordered_map<uint64_t, uint64_t> tagToInjectTick;
        std::unordered_map<uint64_t, uint32_t> tagToSrc;  // epoch-dump attribution
        std::unordered_map<uint64_t, uint32_t> tagToDst;  // 1.11.97: per-pair attribution
        std::unordered_map<uint64_t, uint8_t> tagToCtrl;  // the message class (control messages)
        std::map<uint64_t, std::pair<uint64_t,uint32_t>> perPairLat;   // (src<<32|dst) -> {latSum, cnt}
        std::map<uint64_t, uint32_t> perPairMin;   // (load pricing) the same key -> the lowest single-packet latency of this batch
        std::map<uint32_t, std::pair<uint64_t,uint32_t>> perSrcLat;  // src->{latSum,cnt}
        std::unordered_set<uint32_t> dstSet;
        uint32_t validCount = 0;
        size_t nextInjectIdx = 0;

        // Pre-scan to count valid and build dest set
        for (auto& acc : batch) {
            if (acc.src != acc.dst && acc.src < numNodes_ && acc.dst < numNodes_) {
                validCount++;
                dstSet.insert(acc.dst);
            }
        }

        if (validCount == 0) {
            futex_unlock(&garnetLock_);
            return;
        }

        uint64_t totalLat = 0;
        uint32_t delivered = 0;
        uint64_t lastInjectTime = devToFab_(batch.back().cycle - baseTime);   // (1.12.236): fabric cycles
        // Drain window scaled to the batch: with the in-flight cap below, the
        // network drains gracefully even for slow/narrow-link techs, but a large
        // batch needs proportionally more ticks to fully clear. Generous + safety.
        uint64_t maxTick = lastInjectTime + devToFab_((uint64_t)validCount * 256 + 1000000);

        // The destinations' arrival buffers, in the order the drain visits
        // them (the iteration order of dstSet, which no longer changes).
        // minReady is a lower bound on the ready time of every buffer's front
        // message: each enqueue lowers it through the buffer's ready hook, and
        // each visit recomputes it. While the current tick is below it no
        // buffer holds a ready message, so the visit, which would dequeue
        // nothing, is skipped. A visit that can dequeue runs as before, over
        // the same buffers in the same order: the deliveries, their ticks and
        // their order are unchanged. (A visit after every event was about a
        // third of the drain's host time with 48 destinations.)
        std::vector<gem5::ruby::MessageBuffer*> dstBufs;
        dstBufs.reserve(dstSet.size());
        for (uint32_t d : dstSet) dstBufs.push_back(fromNetBufs_[d][0]);
        gem5::Tick minReady = gem5::MaxTick;
        for (auto* b : dstBufs) {
            b->setReadyHook(&minReady);
            if (b->readyTime() < minReady) minReady = b->readyTime();
        }

        // NO artificial in-flight cap. The network's OWN flow control -- bounded
        // VC buffers + credit backpressure -- is the physical limiter on
        // outstanding packets. Under heavy offered load the channel saturates
        // and queues build (bandwidth-bound: the real DRAM regime), and the
        // up/down TreeRouter guarantees forward progress so this no longer
        // collapses into deadlock (the only reason a cap ever existed). Inject
        // every packet whose recorded time has come and let credits throttle it.
        std::map<uint64_t, std::vector<std::pair<uint32_t, gem5::ruby::MsgPtr>>> stagedMsgs;
        std::unordered_map<uint64_t, std::pair<uint32_t, std::shared_ptr<gem5::ruby::SimpleMessage>>> queuedMsgs;   // (1.14.34)
        while (delivered < validCount && gem5::curTickRef() < maxTick) {
            if (busPathOn) {
                while (!stagedMsgs.empty() && stagedMsgs.begin()->first <= gem5::curTickRef()) {
                    for (auto& sm : stagedMsgs.begin()->second) {
                        toNetBufs_[sm.first][0]->enqueue(sm.second, gem5::curTickRef(), uint64_t(1));
                    }
                    stagedMsgs.erase(stagedMsgs.begin());
                }
            }
            // -- Inject: enqueue packets whose recorded time has come --
            while (nextInjectIdx < batch.size()) {
                auto& acc = batch[nextInjectIdx];
                uint64_t injectTick = devToFab_(acc.cycle - baseTime);   // (1.12.236): the first fabric edge at or after it
                if (injectTick > gem5::curTickRef()) break;  // not yet

                if (acc.src != acc.dst && acc.src < numNodes_ &&
                    acc.dst < numNodes_) {
                    const uint64_t dueTick = busPathOn ? injectTick : gem5::curTickRef();
                    auto msg = std::make_shared<gem5::ruby::SimpleMessage>(
                        acc.src, acc.dst,
                        acc.ctrl ? gem5::ruby::MessageSizeType::Control
                                 : gem5::ruby::MessageSizeType::Data,
                        dueTick);
                    msg->setTag(tag);
                    msg->setBusTag(acc.busTag);   // (1.14.21): what a DRAM bus gates the message on (0 = nothing)
                    const uint32_t bDir = acc.busTag & 3u;
                    if (busPathOn && !acc.ctrl && (bDir == 1u || bDir == 2u)) {   // (1.14.34): offer instead of booking on arrival
                        const int bGrp = (int)((acc.busTag >> 8) & 0xffu);
                        const int bLane = (int)((acc.busTag >> 16) & 0xffu);
                        if (garnetNet_->offerBusPath(tag, acc.src, acc.dst, dueTick, (int)bDir, bGrp, bLane,
                                                     (int)flitsFor_(acc.src, false))) {
                            queuedMsgs.emplace(tag, std::make_pair(acc.src, std::move(msg)));
                        } else {
                            toNetBufs_[acc.src][0]->enqueue(msg, gem5::curTickRef(), uint64_t(1));
                        }
                    } else {
                        toNetBufs_[acc.src][0]->enqueue(msg, gem5::curTickRef(), uint64_t(1));
                    }
                    tagToInjectTick[tag] = dueTick;
                    tagToSrc[tag] = acc.src;
                    tagToDst[tag] = acc.dst;   // 1.11.97
                    if (acc.ctrl) tagToCtrl[tag] = 1;
                    tag++;
                }
                nextInjectIdx++;
            }
            if (busPathOn) {   // (1.14.34): dispatch once after everything due at now has been offered
                const gem5::Tick now = gem5::curTickRef();
                std::vector<gem5::ruby::garnet::GarnetNetwork::BusPathOut> ready;
                garnetNet_->dispatchBusPath(now, ready);
                for (auto& bo : ready) {
                    auto it = queuedMsgs.find(bo.cookie);
                    if (it == queuedMsgs.end()) continue;
                    const uint32_t src = it->second.first;
                    auto msg = std::move(it->second.second);
                    queuedMsgs.erase(it);
                    if (bo.booked && bo.sched) {
                        msg->setBusSchedule(bo.sched);
                        const uint64_t enqTick = std::max<uint64_t>(now, bo.enqTick);
                        if (enqTick + 1000000 > maxTick) maxTick = enqTick + 1000000;
                        if (enqTick <= now) {
                            toNetBufs_[src][0]->enqueue(msg, now, uint64_t(1));
                        } else {
                            stagedMsgs[enqTick].push_back({src, std::move(msg)});
                        }
                    } else {
                        if (now + 1000000 > maxTick) maxTick = now + 1000000;
                        toNetBufs_[src][0]->enqueue(msg, now, uint64_t(1));
                    }
                }
                if (garnetNet_->busPathWaiting() > 0) {
                    const uint64_t bpNext = garnetNet_->nextBusPathTick();
                    const uint64_t want = (bpNext != gem5::MaxTick) ? (bpNext + 1000000) : ((uint64_t)now + 1000000);
                    if (want > maxTick) maxTick = want;
                }
            }

            // -- Drain: check destinations for arrivals (only when one can be ready) --
            if (gem5::curTickRef() >= minReady) {
              minReady = gem5::MaxTick;
              for (gem5::ruby::MessageBuffer* buf : dstBufs) {
                while (buf->isReady(gem5::curTickRef())) {
                    auto peekMsg = std::dynamic_pointer_cast<
                        gem5::ruby::SimpleMessage>(
                        buf->peekMsgPtr());
                    uint64_t pktTag = peekMsg ? peekMsg->getTag() : 0;
                    buf->dequeue(gem5::curTickRef());

                    auto it = tagToInjectTick.find(pktTag);
                    if (it != tagToInjectTick.end()) {
                        uint64_t lat = fabToDev_(gem5::curTickRef() - it->second);   // (1.12.236): device cycles
                        totalLat += lat;
                        tagToInjectTick.erase(it);
                        delivered++;
                        auto st = tagToSrc.find(pktTag);
                        if (st != tagToSrc.end()) {
                            auto& ps = perSrcLat[st->second];
                            ps.first += lat; ps.second += 1;
                            auto dt = tagToDst.find(pktTag);   // 1.11.97
                            if (dt != tagToDst.end()) {
                                const uint64_t ck = tagToCtrl.count(pktTag) ? kPairCtrlKey : 0;   // the class plane (control messages)
                                auto& pp = perPairLat[ck | ((uint64_t)st->second << 32) | dt->second];
                                pp.first += lat; pp.second += 1;
                                auto& pm = perPairMin[ck | ((uint64_t)st->second << 32) | dt->second];
                                if (pm == 0 || lat < pm) pm = (uint32_t)lat;
                            }
                        }
                    }
                }
                if (buf->readyTime() < minReady) minReady = buf->readyTime();
              }
            }

            if (delivered >= validCount) break;

            // -- Advance Garnet simulation --
            if (busPathOn) {
                gem5::Tick nextEv = gem5::EventQueue::instance().nextEventTime();
                gem5::Tick nextNeed = gem5::MaxTick;
                if (nextInjectIdx < batch.size()) {
                    nextNeed = std::min(nextNeed, (gem5::Tick)devToFab_(batch[nextInjectIdx].cycle - baseTime));
                }
                if (!stagedMsgs.empty()) {
                    nextNeed = std::min(nextNeed, (gem5::Tick)stagedMsgs.begin()->first);
                }
                nextNeed = std::min(nextNeed, (gem5::Tick)garnetNet_->nextBusPathTick());   // (1.14.34)
                if (nextNeed < nextEv && nextNeed < maxTick) {
                    gem5::curTickRef() = nextNeed;
                } else if (!gem5::EventQueue::instance().processOneEvent()) {
                    gem5::curTickRef()++;
                }
            } else if (!gem5::EventQueue::instance().processOneEvent()) {
                gem5::curTickRef()++;
            }
        }
        if (busPathOn) garnetNet_->clearBusPathQueue();   // (1.14.34)
        for (auto* b : dstBufs) b->setReadyHook(nullptr);

        // Update smoothed average latency (atomic publish: PE threads read it
        // lock-free via getBatchAvgLatency()).
        if (delivered > 0) {
            uint32_t newAvg = (uint32_t)(totalLat / delivered);
            uint32_t oldAvg = batchAvgLatency_.load(std::memory_order_relaxed);
            uint32_t next = (oldAvg == 0) ? newAvg : (oldAvg + newAvg) / 2;
            if (frozenPublish_) {   // 1.12.18: accumulate into the epoch; published at the barrier
                next = oldAvg;
                uint64_t ep = phaseNum / (detEpochPhases_ > 0 ? detEpochPhases_ : 1);
                futex_lock(&epochLock_);
                if (cutAxis_ && anyPublished_ && ep <= lastPublishedEpoch_) { ep = lastPublishedEpoch_ + 1; lateEpochPkts_ += delivered; }
                auto& acc = epochPairAcc_[ep];
                for (const auto& kv : perPairLat) {
                    auto& a = acc[kv.first];
                    a.first += kv.second.first; a.second += kv.second.second;
                }
                futex_unlock(&epochLock_);
            } else
            batchAvgLatency_.store(next, std::memory_order_relaxed);
            /* 1.11.97: publish every sampled pair the same way. */
            ensurePairTable_();
            if (pairLat_ && !frozenPublish_) {
                for (const auto& kv : perPairLat) {
                    uint32_t ps = (uint32_t)((kv.first >> 32) & 0x7fffffffu), pd = (uint32_t)(kv.first & 0xffffffffu);
                    if (ps >= pairLatN_ || pd >= pairLatN_ || kv.second.second == 0) continue;
                    uint32_t nv = (uint32_t)(kv.second.first / kv.second.second);
                    auto& cell = pairLat_[pairIdx_(ps, pd, (kv.first & kPairCtrlKey) != 0)];
                    uint32_t ov = cell.load(std::memory_order_relaxed);
                    cell.store((ov == 0) ? nv : (ov + nv) / 2, std::memory_order_relaxed);
                }
            }
            if (phaseNum <= 5 || phaseNum % 100 == 0) {
                info("[GarnetBatch] phase=%lu batch=%u delivered=%u "
                     "avgLat=%u smooth=%u->%u ticks=%lu",
                     phaseNum, validCount, delivered, newAvg,
                     oldAvg, next,
                     gem5::curTickRef());
            }
        }

        // 1.9.0: fold this phase bucket into its epoch's FROZEN sample (integer
        // sum/count). The EWMA above stays for the OMP/non-MPI live-feedback path;
        // thread-MPI reads latencyForEpoch() instead. Order-free => deterministic.
        foldEpochLat_(phaseNum, totalLat, delivered);
        loadAccumulate_(phaseNum, batch, perPairMin);   // (load pricing)
        if (!frozenPublish_) foldEpochPairs_(phaseNum, perPairLat);   // (1.12.237): thread-MPI per-pair epoch table

        // Epoch-fold DUMP (PIMID_DET_EPOCH_DUMP=<path>): per fold, append phase,
        // epoch, delivered/total latency, an order-independent INPUT-record checksum
        // (to separate membership divergence from measured-latency divergence), and
        // per-source-node subtotals. Diff across reps to find the FIRST divergent
        // epoch and which source diverged. Serialized by garnetLock_ (held here).
        {
            static const char* dumpPath = getenv("PIMID_DET_EPOCH_DUMP");
            if (dumpPath && dumpPath[0]) {
                static FILE* df = fopen(dumpPath, "w");
                if (df) {
                    uint32_t Ed = detEpochPhases_ > 0 ? detEpochPhases_ : 1;
                    uint64_t epoch = phaseNum / Ed;
                    uint64_t inChk = 0, inCnt = 0;
                    for (auto& a : batch)
                        if (a.src != a.dst && a.src < numNodes_ &&
                            a.dst < numNodes_) {
                            inChk += (uint64_t)a.src * 1000003ull +
                                     (uint64_t)a.dst * 10007ull + a.cycle;
                            inCnt++;
                        }
                    fprintf(df, "phase=%lu epoch=%lu valid=%u delivered=%u "
                                "totalLat=%lu inCnt=%lu inChk=%lu |",
                            (unsigned long)phaseNum, (unsigned long)epoch,
                            validCount, delivered, (unsigned long)totalLat,
                            (unsigned long)inCnt, (unsigned long)inChk);
                    for (auto& kv : perSrcLat)
                        fprintf(df, " s%u:%u/%lu", kv.first, kv.second.second,
                                (unsigned long)kv.second.first);
                    fprintf(df, "\n");
                    fflush(df);
                }
            }
        }

        if (delivered < validCount) {
            warn("[GarnetNetwork] Batch: %u/%u delivered, %u timed out (phase %lu)",
                 delivered, validCount, validCount - delivered, phaseNum);
        }

        // Update stats (1.11.92 F2: true flits and router traversals per
        // packet; the routers' own counters are harvested at the reset)
        stats_.total_packets += delivered;
        stats_.total_latency += totalLat;
        for (auto& acc : batch) {
            if (acc.src == acc.dst || acc.src >= numNodes_ || acc.dst >= numNodes_)
                continue;
            uint32_t hops = getHopCount(acc.src, acc.dst);
            countPacket_(acc.src, acc.dst, hops, acc.ctrl != 0);
        }

        garnetTick_ = gem5::curTickRef();
        futex_unlock(&garnetLock_);
    }

public:
#endif

    // -- Statistics -------------------------------------------

    /* (1.12.234): the tree walk of an analytical message between two PEs (by the
     * numeric endpoint names the MPI path binds), set by the runtime. */
    typedef bool (*MsgTierWalkFn)(uint32_t srcPe, uint32_t dstPe, uint32_t perLevel[8], uint32_t perLevelLink[8],
                                  uint32_t* links, uint32_t* tsvDies, bool* stackLayout, uint32_t* gridEdges,
                                  int* gridLevel);
    void setMsgTierWalk(MsgTierWalkFn f) { msgTierWalk_ = f; }

    void getStats(uint64_t& packets, uint64_t& hops, uint64_t& avgLat) const {
        packets = stats_.total_packets;
        hops = stats_.total_hops;
        avgLat = (stats_.total_packets > 0) ? stats_.total_latency / stats_.total_packets : 0;
    }

    const GarnetStats& getGarnetStats() const { return stats_; }

    /* (1.12.233): size each link's receiving buffer per VC at its credit round trip unless an explicit depth applies
     * (rtt false = every buffer at the network's depth, as configured); per-level explicit depths (-1 = none) for
     * CUSTOM files with rlevel lines. Call before the network is built. */
    void setDepthPolicy(bool rtt, const int levelIn[7], const int levelOut[7]) {
        policySet_ = true;
        buffersRtt_ = rtt;
        for (int l = 0; l < 7; l++) {
            levelInDepth_[l] = levelIn ? levelIn[l] : -1;
            levelOutDepth_[l] = levelOut ? levelOut[l] : -1;
        }
    }

    /* (1.12.171): the service the busiest tree up-link has had in the ROI, in network cycles (the counted packets). */
    /* (1.12.171): the ROI window closed at `cycle` (ROI-relative, the records' axis): later records are not priced. */
    void setRoiEnd(uint64_t cycle) { roiEndCycle_.store(cycle, std::memory_order_release); }
    uint64_t linkBusyMaxCycles() const {
        uint64_t m = 0;
        if (dirFloor_()) {   // (1.14.27): see edgeDirBusy_
            for (int d = 0; d < 2; d++) { for (uint64_t v : edgeDirBusy_[d]) m = std::max(m, v); for (uint64_t v : segDirBusy_[d]) m = std::max(m, v); }
            return m / svcUnit_;
        }
        for (uint64_t v : edgeBusy_) m = std::max(m, v);
        for (uint64_t v : segBusy_) m = std::max(m, v);   // (1.12.231)
        return m / svcUnit_;
    }
    /* (1.12.171): the same, with the records still waiting for their drain (read only, nothing is counted): the
     * floor the run time takes when it closes, before the last phase is drained; in device cycles. */
    uint64_t linkBusyMaxCyclesProjected() {
        if (routerUpBits_.empty() && !segCount_) return 0;
        std::vector<uint64_t> busy = edgeBusy_;
        std::vector<uint64_t> sbusy = segBusy_;   // (1.12.231)
        std::vector<uint64_t> db[2] = {edgeDirBusy_[0], edgeDirBusy_[1]}, ds[2] = {segDirBusy_[0], segDirBusy_[1]};   // (1.14.27)
        std::vector<uint64_t> *const pb = closedLoop_ ? db : nullptr, *const ps = closedLoop_ ? ds : nullptr;
#ifdef HAVE_GARNET
        futex_lock(&batchLock_);
        const uint64_t endC = roiEndCycle_.load(std::memory_order_acquire);
        for (const auto& a : phaseBatch_)
            if (a.src != a.dst && a.src < numNodes_ && a.dst < numNodes_ && a.cycle <= endC) addPathService_(a.src, a.dst, a.ctrl != 0, busy, sbusy, pb, ps);
        for (const auto& kv : pendingByPhase_)
            for (const auto& a : kv.second)
                if (a.src != a.dst && a.src < numNodes_ && a.dst < numNodes_ && a.cycle <= endC) addPathService_(a.src, a.dst, a.ctrl != 0, busy, sbusy, pb, ps);
        futex_unlock(&batchLock_);
#endif
        uint64_t m = 0;
        if (dirFloor_()) {   // (1.14.27): see edgeDirBusy_
            for (int d = 0; d < 2; d++) { for (uint64_t v : db[d]) m = std::max(m, v); for (uint64_t v : ds[d]) m = std::max(m, v); }
            return fabToDev_(m / svcUnit_);
        }
        for (uint64_t v : busy) m = std::max(m, v);
        for (uint64_t v : sbusy) m = std::max(m, v);   // (1.12.231)
        return fabToDev_(m / svcUnit_);   // (1.12.236): network cycles to the device cycles the run time is counted in
    }

    /* 1.11.90: drop the pre-ROI traffic. The network is driven by the memory
     * hierarchy from process start (the plugin records by default), so the
     * serial array-init traffic reached these counters and was then priced
     * over the ROI wall clock. Called from the plugin at roi_begin, once per
     * network. Returns the number of flits dropped so the caller can say so.
     *
     * 1.11.92 (F2/F4/F11): the returned count is TRUE flits now (it was
     * packets under the name "flits"), the per-router counters and the
     * per-level arrays are rebased with the rest, and the caller drains the
     * pending pre-ROI records FIRST (drainPendingRecords) so they are
     * replayed and dropped here instead of leaking into the first ROI
     * drain. */
    uint64_t markRoiBegin() {
        { std::lock_guard<std::mutex> g(busNodesMx_); for (auto& n : busNodes_) n.clear(); }
        for (auto& s : busLv_) {   // (1.14.21)
            s.reqRd = 0; s.reqWr = 0; s.reqCtrl = 0; s.flits = 0; s.dataFlits = 0; s.slot = 0; s.turnRw = 0;
            s.turnWr = 0; s.turnRank = 0; s.wait = 0; s.waitN = 0; s.maxWait = 0;
        }
#ifdef HAVE_GARNET
        futex_lock(&garnetLock_);
        snapBusArbitersLocked_();   // (1.14.21)
        if (garnetNet_ && garnetNet_->hasBusPath()) garnetNet_->rebaseBusPathStats();   // (1.14.27)
        harvestRouterCountersLocked_();
        std::fill(rtrXbarTot_.begin(), rtrXbarTot_.end(), 0);
        std::fill(rtrBufRdTot_.begin(), rtrBufRdTot_.end(), 0);
        std::fill(rtrBufWrTot_.begin(), rtrBufWrTot_.end(), 0);
        futex_unlock(&garnetLock_);
#endif
        const uint64_t dropped = stats_.total_flits;
        roiDroppedPackets_ = stats_.total_packets;
        stats_.total_packets = 0; stats_.total_flits = 0; stats_.total_hops = 0;
        stats_.total_router_traversals = 0;
        stats_.data_packets = 0; stats_.control_packets = 0;
        stats_.buffer_reads = 0; stats_.buffer_writes = 0;
        stats_.crossbar_traversals = 0; stats_.arbiter_events = 0;
        stats_.link_traversals = 0; stats_.total_latency = 0;
        for (int l = 0; l < 7; l++) {
            stats_.level_flit_traversals[l] = 0;
            stats_.level_passthrough_flit_traversals[l] = 0;
            stats_.level_packet_traversals[l] = 0;
            stats_.level_buffer_reads[l] = 0;
            stats_.level_buffer_writes[l] = 0;
            stats_.level_link_flit_traversals[l] = 0;   // 1.12.18
            stats_.level_ni_flits[l] = 0;               // (1.12.232)
        }
        stats_.link_traversals_unattributed = 0;     // 1.12.18
        stats_.link_traversals_overattributed = 0;   // 1.12.18
        stats_.indie_grid_link_flit_traversals = 0;  // (1.12.143)
        for (int l = 0; l < 7; l++) stats_.level_tsv_die_crossings[l] = 0;   // 1.12.18
        for (int b = 0; b < 65; b++) stats_.tsv_dies_hist[b] = 0;
        std::fill(edgeBusy_.begin(), edgeBusy_.end(), 0);   // (1.12.171)
        for (int d = 0; d < 2; d++) { edgeDirBusy_[d].clear(); segDirBusy_[d].clear(); }   // (1.14.27)
        std::fill(segBusy_.begin(), segBusy_.end(), 0);     // (1.12.231)
        roiEndCycle_.store(UINT64_MAX, std::memory_order_release);   // (1.12.171)
        stats_.measured_crossbar_flits = 0;
        stats_.measured_buffer_reads = 0;
        stats_.measured_buffer_writes = 0;
        roi_rebased_ = true;
        return dropped;
    }
    bool roiRebased() const { return roi_rebased_; }
    /* (1.14.24) an ROI access's two messages, for the round trip's report: the request src -> dst on its class, the response
     * dst -> src on its class (two = false: one data message both ways, the shared multi-rank log) */
    void countRoiLegs(uint32_t s, uint32_t d, bool reqCtrl, bool respCtrl, bool two) {
        if (!roiLegCnt_ || s >= pairLatN_ || d >= pairLatN_) return;
        roiLegCnt_[pairIdx_(s, d, reqCtrl)].fetch_add(1, std::memory_order_relaxed);
        if (two) roiLegCnt_[pairIdx_(d, s, respCtrl)].fetch_add(1, std::memory_order_relaxed);
        else roiLegCnt_[pairIdx_(s, d, reqCtrl)].fetch_add(1, std::memory_order_relaxed);
    }
    /* (1.14.24) the ROI accesses' messages at their pairs' unloaded latencies, summed (device cycles): each message at its
     * pair's group's lowest measured latency, the formula for a group never measured; a message within one node costs 0 */
    double roiUnloadedSum() {
        if (!roiLegCnt_) return 0.0;
        const size_t NN = (size_t)pairLatN_ * pairLatN_;
        double s = 0.0;
        futex_lock(&epochLock_);
        for (size_t i = 0; i < pairCells_(); ++i) {
            const uint32_t n = roiLegCnt_[i].load(std::memory_order_relaxed);
            if (!n) continue;
            const bool c = i >= NN;
            const size_t r = i % NN;
            const uint32_t ps = (uint32_t)(r / pairLatN_), pd = (uint32_t)(r % pairLatN_);
            if (ps == pd) continue;
            s += (double)n * (double)measuredL0_((c ? kPairCtrlKey : 0) | ((uint64_t)ps << 32) | pd);
        }
        futex_unlock(&epochLock_);
        return s;
    }

    /* (1.14.21): the PE interface's side of the bus counters, both models: one message of kind dir (0 control, 1 read
     * data, 2 write data) crossed a node of `level`, making `flits` flits there. */
    void setBusMask(uint32_t mask) { busMask_ = mask; }
    void setBusFine(uint32_t f) { busFine_ = f ? f : 1; }   // (1.14.21): the analytical calendars' time unit, 1/f device cycle
    void setBusElapsedFn(uint64_t (*f)()) { busElapsedFn_ = f; }
    void setBusFlushFn(void (*f)()) { busFlushFn_ = f; }
    uint32_t busMask() const { return busMask_; }
    void noteBusMessage(int level, int dir, uint32_t flits) {
        if (level < 0 || level > 6) return;
        BusLvStats& s = busLv_[level];
        if (dir == 1) { s.reqRd.fetch_add(1, std::memory_order_relaxed); s.dataFlits.fetch_add(flits, std::memory_order_relaxed); }
        else if (dir == 2) { s.reqWr.fetch_add(1, std::memory_order_relaxed); s.dataFlits.fetch_add(flits, std::memory_order_relaxed); }
        else s.reqCtrl.fetch_add(1, std::memory_order_relaxed);
        s.flits.fetch_add(flits, std::memory_order_relaxed);
    }
    /* (1.14.21): the analytical calendar of a bus node booked one data burst: the column slot it reserves, the cycles a
     * read/write or rank switch added before it, and the cycles it waited for the bus. */
    void noteBusBurst(int level, int node, uint64_t flits, uint64_t slot, uint64_t turnRw, uint64_t turnWr, uint64_t turnRank, uint64_t wait) {
        if (level < 0 || level > 6) return;
        { std::lock_guard<std::mutex> g(busNodesMx_); busNodes_[level][node] += flits; }
        BusLvStats& s = busLv_[level];
        s.slot.fetch_add(slot, std::memory_order_relaxed);
        s.turnRw.fetch_add(turnRw, std::memory_order_relaxed);
        s.turnWr.fetch_add(turnWr, std::memory_order_relaxed);
        s.turnRank.fetch_add(turnRank, std::memory_order_relaxed);
        s.wait.fetch_add(wait, std::memory_order_relaxed);
        s.waitN.fetch_add(1, std::memory_order_relaxed);
        uint64_t m = s.maxWait.load(std::memory_order_relaxed);
        while (wait > m && !s.maxWait.compare_exchange_weak(m, wait, std::memory_order_relaxed)) {}
    }
    uint64_t roiDroppedPackets() const { return roiDroppedPackets_; }

    void setTotalCycles(uint64_t cycles) { stats_.total_cycles = cycles; }

    /* 1.11.92 (F11): replay the records still waiting for a drain.
     *
     * Two edges of the ROI window lost or mis-filed traffic. At roi_begin the
     * counters were zeroed but phaseBatch_ was not, so the pre-ROI records of
     * the current phase were replayed by the first ROI drain and counted as
     * ROI traffic. At the end, the records of the phase after the last drain
     * were never replayed at all, so the final phase was missing from the
     * report. The plugin calls this at roi_begin (before markRoiBegin, OMP /
     * single-process only: under thread-MPI nothing is recorded before the
     * ROI baseline, so phaseBatch_ then holds ROI records) and once more
     * before the final stats write (both modes; thread-MPI folds every
     * pending bucket through the same cut logic, with an unbounded cut).
     * The shared-memory MPI path keeps its records in the shm rings, not
     * here, and is not touched. Returns the number of records replayed. */
    uint64_t drainPendingRecords(bool threadMpi, uint32_t phaseLength,
                                 uint64_t phaseNum) {
#ifdef HAVE_GARNET
        if (!cycleAccurate_ && !bankLoop()) return 0;
        if (threadMpi) {
            futex_lock(&batchLock_);
            uint64_t n = phaseBatch_.size();
            for (auto& kv : pendingByPhase_) n += kv.second.size();
            futex_unlock(&batchLock_);
            if (n) foldByCut(~0ull, phaseLength);
            loopFlush_(phaseNum);
            return n;
        }
        futex_lock(&batchLock_);
        std::vector<BatchAccess> batch = std::move(phaseBatch_);
        phaseBatch_.clear();
        futex_unlock(&batchLock_);
        uint64_t n = batch.size();
        if (n) runBatchDrain_(std::move(batch), phaseNum);
        loopFlush_(phaseNum);
        return n;
#else
        (void)threadMpi; (void)phaseLength; (void)phaseNum;
        return 0;
#endif
    }

    /* 1.11.92 (F1): the ANALYTICAL NoC's traversal count. The analytical
     * path charges latency from the hierarchy tier walk and never touched
     * these counters, so every analytical run exported zero traffic and the
     * power model printed "accesses 0 ... 0W dynamic" at every level as if
     * that had been measured. perLevel[l] = routers of tier l the walk
     * visits (up to the LCA and back down: 2 per tier below the LCA, 1 at
     * it -- the same links + 1 as the detailed path). Flits per packet are
     * the message at this network's flit width, as on the detailed path.
     * Lock-free: PE-MI threads call it concurrently. */
    /* (1.12.247): one message on an SRAM/NVM element's local bus: a link crossing at `level`, no router, no packet */
    uint32_t dataMsgBits() const { return stats_.data_msg_bits; }
    uint32_t controlMsgBits() const { return stats_.control_msg_bits; }
    void recordLocalBus(uint32_t srcEp, int level, bool ctrl) {
        const uint64_t flits = flitsFor_(srcEp, ctrl);
        __atomic_fetch_add(&stats_.link_traversals, flits, __ATOMIC_RELAXED);
        if (level >= 0 && level < 7)
            __atomic_fetch_add(&stats_.level_link_flit_traversals[level], flits, __ATOMIC_RELAXED);
    }

    void recordTierWalk(const uint32_t perLevel[8], uint32_t links,   // 1.11.94: rung 7 = HOST_MC, no on-die router (not counted below)
                        bool ctrl = false,
                        uint32_t tsvDies = 0, bool stackLayout = false,   // 1.12.18: die boundaries this walk crossed
                        uint32_t gridEdges = 0, int gridLevel = -1,   // (1.12.143): in-die node links crossed, and the tier the grid sits at
                        const uint32_t* perLevelLink = nullptr) {   // (1.12.234): the nodes built as links the walk crossed, per tier
        const uint32_t fb = flitSizeBits_ > 0 ? flitSizeBits_ : 128;
        const uint32_t bits = ctrl ? stats_.control_msg_bits : stats_.data_msg_bits;
        const uint64_t flits = std::max(1u, (bits + fb - 1) / fb);
        uint64_t routers = 0;
        for (int l = 0; l < 7; l++) {
            if (!perLevel[l]) continue;
            __atomic_fetch_add(&stats_.level_packet_traversals[l],
                               (uint64_t)perLevel[l], __ATOMIC_RELAXED);
            __atomic_fetch_add(&stats_.level_flit_traversals[l],
                               (uint64_t)perLevel[l] * flits, __ATOMIC_RELAXED);
            routers += perLevel[l];
        }
        __atomic_fetch_add(&stats_.total_packets, (uint64_t)1, __ATOMIC_RELAXED);
        __atomic_fetch_add(ctrl ? &stats_.control_packets : &stats_.data_packets,
                           (uint64_t)1, __ATOMIC_RELAXED);
        /* (1.12.234): a node built as a link is no hop: the two links beside it are one */
        uint64_t linkNodes = 0;
        if (perLevelLink) for (int l = 0; l < 7; l++) linkNodes += perLevelLink[l];
        __atomic_fetch_add(&stats_.total_hops, (uint64_t)links - std::min<uint64_t>(linkNodes, links), __ATOMIC_RELAXED);
        __atomic_fetch_add(&stats_.total_flits, flits, __ATOMIC_RELAXED);
        __atomic_fetch_add(&stats_.total_router_traversals, routers * flits,
                           __ATOMIC_RELAXED);
        __atomic_fetch_add(&stats_.link_traversals, (uint64_t)links * flits,
                           __ATOMIC_RELAXED);
        /* 1.12.18: the same links per level. Every router the walk visits
         * except the top one (the LCA) leaves by its up-link, so tier l owns
         * perLevel[l] edges, minus one at the top tier. Rung 7 (HOST_MC) has
         * no on-die router: its edges stay unattributed and say so. */
        {
            /* (1.12.234): a node built as a link leaves by its up-link too: its
             * tier owns that link, as it did when the node was a router */
            auto visits = [&](int l) -> uint64_t { return (uint64_t)perLevel[l] + ((perLevelLink && l < 7) ? perLevelLink[l] : 0u); };
            int top = -1;
            for (int l = 0; l < 8; l++) if (visits(l)) top = l;
            uint64_t attributed = 0;
            /* (1.12.143): on an in-die fabric the grid tier's routers are visited
             * along the grid, so only the walk's exits leave them by an
             * up-link; its node <-> node (node <-> hub) edges are the die's
             * own node links, recorded apart and priced as those links. */
            uint64_t grid = 0;
            for (int l = 0; l < 7; l++) {
                if (!visits(l)) continue;
                uint64_t e = visits(l) - (l == top ? 1u : 0u);
                if (gridEdges && l == gridLevel) { grid = std::min<uint64_t>(e, gridEdges); e -= grid; }
                if (!e) continue;
                __atomic_fetch_add(&stats_.level_link_flit_traversals[l], e * flits,
                                   __ATOMIC_RELAXED);
                attributed += e;
            }
            if (grid) {
                __atomic_fetch_add(&stats_.indie_grid_link_flit_traversals, grid * flits, __ATOMIC_RELAXED);
                attributed += grid;
            }
            if ((uint64_t)links >= attributed)
                __atomic_fetch_add(&stats_.link_traversals_unattributed,
                                   ((uint64_t)links - attributed) * flits, __ATOMIC_RELAXED);
            else
                __atomic_fetch_add(&stats_.link_traversals_overattributed,
                                   (attributed - (uint64_t)links) * flits, __ATOMIC_RELAXED);
        }
        /* 1.12.18: the die boundaries the walk crossed (TreeWalker::walk under
         * the stated layout); every crossing is an L3 up-link (stackDieCrossing). */
        if (stackLayout) {
            stats_.stack_layout = true;
            if (tsvDies)
                __atomic_fetch_add(&stats_.level_tsv_die_crossings[3], (uint64_t)tsvDies * flits,
                                   __ATOMIC_RELAXED);
            __atomic_fetch_add(&stats_.tsv_dies_hist[tsvDies < 64 ? tsvDies : 64], (uint64_t)1,
                               __ATOMIC_RELAXED);
        }
        tierWalkUsed_ = true;
    }

    /* 1.11.92 (F4): fold the routers' measured counters into the per-level
     * arrays (detailed) and name the source. Called before the stats are
     * written; takes garnetLock_. */
    void finalizeStats() {
        /* (1.12.150): the stack layout is a property of the TOPOLOGY ("rdie" lines),
         * not of the traffic. It was flagged only when a packet was counted, so a
         * run whose fabric carried nothing (one PE reading its own bank) exported
         * stack_layout 0, and the power model left the stack's TSV segments
         * unpriced (their leakage, area and clock) as if no layout were known. */
        if (!routerStackDie_.empty() || segDieKnown_) stats_.stack_layout = true;
#ifdef HAVE_GARNET
        /* (1.14.27) the closed loop records only the accesses that cross the network, so a run whose PEs stayed in their own banks never
         * built it, and the idle power of its parts was left out. It is there all the same: built now, with nothing sent through it */
        if (cycleAccurate_ && closedLoop_ && !garnetInitialized_ && !routerLevel_.empty()) {
            futex_lock(&garnetLock_);
            if (!garnetInitialized_) initGarnetNetwork();
            futex_unlock(&garnetLock_);
        }
        /* A detailed tree whose Garnet was never built (every access went to
         * the PE's own unit, which does not enter the network) measured zero
         * at every router: that is a measurement, and says so. */
        if (cycleAccurate_ && !routerLevel_.empty() && !(garnetInitialized_ && garnetNet_)) {
            for (size_t r = 0; r < routerLevel_.size(); r++) {
                int lv = routerLevel_[r];
                if (lv < 0 || lv > 6) continue;
                stats_.level_routers[lv]++;
                if (r < routerBranch_.size() && routerBranch_[r])
                    stats_.level_branch_routers[lv]++;
            }
            stats_.level_source = "measured_crossbar";
            return;
        }
        if (cycleAccurate_ && garnetInitialized_ && garnetNet_) {
            futex_lock(&garnetLock_);
            harvestRouterCountersLocked_();
            stats_.measured_crossbar_flits = 0;
            stats_.measured_buffer_reads = 0;
            stats_.measured_buffer_writes = 0;
            for (int l = 0; l < 7; l++) {
                stats_.level_flit_traversals[l] = 0;
                stats_.level_passthrough_flit_traversals[l] = 0;
                stats_.level_buffer_reads[l] = 0;
                stats_.level_buffer_writes[l] = 0;
                stats_.level_routers[l] = 0;
                stats_.level_branch_routers[l] = 0;
            }
            for (int l = 0; l < 7; l++) for (uint32_t pp = 0; pp <= GarnetStats::kClassPortsMax; pp++) stats_.level_class_flits[l][pp] = 0;   // (1.12.232); (1.12.262): every port count
            for (size_t r = 0; r < rtrXbarTot_.size(); r++) {
                stats_.measured_crossbar_flits += rtrXbarTot_[r];
                {   // (1.12.232): by level and port count
                    const int lvc = (r < routerLevel_.size()) ? routerLevel_[r] : -1;
                    const uint32_t pp = (r < rtrPorts_.size()) ? rtrPorts_[r] : 0;
                    if (lvc >= 0 && lvc <= 6 && pp > 0) stats_.level_class_flits[lvc][std::min<uint32_t>(GarnetStats::kClassPortsMax, pp)] += rtrXbarTot_[r];   // (1.12.262)
                }
                stats_.measured_buffer_reads   += rtrBufRdTot_[r];
                stats_.measured_buffer_writes  += rtrBufWrTot_[r];
                int lv = (r < routerLevel_.size()) ? routerLevel_[r] : -1;
                if (lv < 0 || lv > 6) continue;
                bool br = (r < routerBranch_.size()) && routerBranch_[r];
                stats_.level_flit_traversals[lv] += rtrXbarTot_[r];
                if (!br) stats_.level_passthrough_flit_traversals[lv] += rtrXbarTot_[r];
                stats_.level_buffer_reads[lv]  += rtrBufRdTot_[r];
                stats_.level_buffer_writes[lv] += rtrBufWrTot_[r];
                stats_.level_routers[lv]++;
                if (br) stats_.level_branch_routers[lv]++;
            }
            stats_.level_source = routerLevel_.empty() ? "" : "measured_crossbar";
            futex_unlock(&garnetLock_);
            return;
        }
#endif
        stats_.level_source = tierWalkUsed_ ? "tier_walk" : "";
    }

    /* (1.14.21): one line per level, for a run with shared buses: the messages by direction, the flits (busy cycles), the
     * column-rate slots, the cycles read/write and rank switches added, and the waiting. A bus level's time is the
     * arbiters' (detailed model) or the calendars' (analytical); a router level's busy time is its flit traversals; waiting
     * at a router is not measured. Times in device cycles; utilisation = busy / the ROI's cycles. */
    void printBusStats() const {
        if (!busMask_) return;
        if (busFlushFn_) busFlushFn_();
        static const char* kLvl[7] = { "subarray", "bank", "bankgroup", "chip", "rank", "channel", "system" };
        const double el = (double)(busElapsedFn_ ? busElapsedFn_() : stats_.total_cycles);
        info("  Shared buses (%s model): per level, messages by direction (read data / write data / control), busy = flit "
             "cycles carrying data, util = busy / %lu ROI cycles, of the busiest bus and the mean of the active ones, slot = cycles the column rate reserves, turnaround = cycles "
             "read-to-write, write-to-read and rank switches added, wait = cycles data bursts waited for the bus (total, "
             "mean per burst, max); device cycles", cycleAccurate_ ? "detailed" : "analytical", (unsigned long)(busElapsedFn_ ? busElapsedFn_() : stats_.total_cycles));
        uint64_t totLate0 = 0, totLate1 = 0, totLate2 = 0, totLate3_8 = 0, totLateGt8 = 0, totMaxLate = 0;
        bool hasPathStats = false;
#ifdef HAVE_GARNET
        hasPathStats = (cycleAccurate_ && garnetInitialized_ && garnetNet_ && garnetNet_->hasBusPath());
#endif
        for (int l = 0; l < 7; l++) {
            const BusLvStats& s = busLv_[l];
            const bool bus = (busMask_ >> l) & 1u;
            const uint64_t rd = s.reqRd.load(), wr = s.reqWr.load(), ct = s.reqCtrl.load();
            if (!bus && !rd && !wr && !ct) continue;
            uint64_t busy = s.dataFlits.load(), slot = s.slot.load(), tRw = s.turnRw.load(), tWr = s.turnWr.load(),
                     tRk = s.turnRank.load(), wait = s.wait.load(), waitN = s.waitN.load(), mx = s.maxWait.load();
            uint64_t late0 = 0, late1 = 0, late2 = 0, late3_8 = 0, lateGt8 = 0, maxLate = 0;
            uint64_t nodes = busNodes_[l].size(), busiest = 0;
            for (const auto& kv : busNodes_[l]) if (kv.second > busiest) busiest = kv.second;
            if (!cycleAccurate_ && busFine_ > 1) {   // (1.14.21): the calendars' totals are in 1/busFine_ cycle
                const uint64_t F = busFine_;
                slot /= F; tRw /= F; tWr /= F; tRk /= F; wait /= F; mx /= F; busiest /= F;
            }
#ifdef HAVE_GARNET
            if (bus && cycleAccurate_ && garnetInitialized_ && garnetNet_) {
                busy = slot = tRw = tWr = tRk = wait = waitN = mx = 0;
                nodes = 0; busiest = 0;
                uint64_t f = 0;
                const int n = garnetNet_->getNumRouters();
                for (int i = 0; i < n && (size_t)i < routerLevel_.size(); i++) {
                    if (routerLevel_[(size_t)i] != l) continue;
                    auto* b = dynamic_cast<gem5::ruby::garnet::BusArbiter*>(garnetNet_->getRouterAt(i));
                    if (!b || !b->hasDramRules()) continue;
                    gem5::ruby::garnet::BusArbiter::DramCounters c = b->dramCounters();
                    if ((size_t)i < busBase_.size()) {
                        const auto& z = busBase_[(size_t)i];
                        c.dataFlits -= z.dataFlits; c.flits -= z.flits; c.slot -= z.slot; c.turnRw -= z.turnRw; c.turnWr -= z.turnWr;
                        c.turnRank -= z.turnRank; c.wait -= z.wait; c.waitN -= z.waitN;
                        c.late0 -= z.late0; c.late1 -= z.late1; c.late2 -= z.late2; c.late3_8 -= z.late3_8; c.lateGt8 -= z.lateGt8;
                    }
                    f += c.flits;
                    if (c.flits) nodes++;
                    if (c.dataFlits > busiest) busiest = c.dataFlits;
                    busy += c.dataFlits; slot += c.slot; tRw += c.turnRw; tWr += c.turnWr; tRk += c.turnRank;
                    wait += c.wait; waitN += c.waitN; if (c.maxWait > mx) mx = c.maxWait;
                    late0 += c.late0; late1 += c.late1; late2 += c.late2; late3_8 += c.late3_8; lateGt8 += c.lateGt8;
                    if (c.maxLate > maxLate) maxLate = c.maxLate;
                }
                busiest = fabToDev_(busiest);
                busy = fabToDev_(busy); slot = fabToDev_(slot); tRw = fabToDev_(tRw); tWr = fabToDev_(tWr); tRk = fabToDev_(tRk);
                wait = fabToDev_(wait); mx = fabToDev_(mx);
                totLate0 += late0; totLate1 += late1; totLate2 += late2; totLate3_8 += late3_8; totLateGt8 += lateGt8;
                if (maxLate > totMaxLate) totMaxLate = maxLate;
                (void)f;
            }
#endif
            if (!bus) busy = stats_.level_flit_traversals[l];
            if (bus) {
                if (hasPathStats) {
                    info("  Level %d (%s) BUS: reads %lu, writes %lu, control %lu; busy %lu cyc over %lu active bus(es) (util %.2f%% of the busiest, %.2f%% mean); slot %lu; turnaround rd->wr %lu, "
                         "wr->rd %lu, rank %lu; wait %lu total, %.2f mean, %lu max over %lu bursts; late 0: %lu, 1: %lu, 2: %lu, 3-8: %lu, >8: %lu, max %lu fab",
                         l, kLvl[l], (unsigned long)rd, (unsigned long)wr, (unsigned long)ct, (unsigned long)busy, (unsigned long)nodes,
                         el > 0.0 ? 100.0 * (double)busiest / el : 0.0, (el > 0.0 && nodes) ? 100.0 * (double)busy / (el * (double)nodes) : 0.0, (unsigned long)slot, (unsigned long)tRw, (unsigned long)tWr,
                         (unsigned long)tRk, (unsigned long)wait, waitN ? (double)wait / (double)waitN : 0.0, (unsigned long)mx,
                         (unsigned long)waitN, (unsigned long)late0, (unsigned long)late1, (unsigned long)late2, (unsigned long)late3_8, (unsigned long)lateGt8, (unsigned long)maxLate);
                } else {
                    info("  Level %d (%s) BUS: reads %lu, writes %lu, control %lu; busy %lu cyc over %lu active bus(es) (util %.2f%% of the busiest, %.2f%% mean); slot %lu; turnaround rd->wr %lu, "
                         "wr->rd %lu, rank %lu; wait %lu total, %.2f mean, %lu max over %lu bursts",
                         l, kLvl[l], (unsigned long)rd, (unsigned long)wr, (unsigned long)ct, (unsigned long)busy, (unsigned long)nodes,
                         el > 0.0 ? 100.0 * (double)busiest / el : 0.0, (el > 0.0 && nodes) ? 100.0 * (double)busy / (el * (double)nodes) : 0.0, (unsigned long)slot, (unsigned long)tRw, (unsigned long)tWr,
                         (unsigned long)tRk, (unsigned long)wait, waitN ? (double)wait / (double)waitN : 0.0, (unsigned long)mx,
                         (unsigned long)waitN);
                }
            } else {
                info("  Level %d (%s) ROUTER: reads %lu, writes %lu, control %lu; busy %lu cyc (flit traversals; util %.2f%%); "
                     "waiting not measured", l, kLvl[l], (unsigned long)rd, (unsigned long)wr, (unsigned long)ct,
                     (unsigned long)busy, el > 0.0 ? 100.0 * (double)busy / el : 0.0);
            }
        }
#ifdef HAVE_GARNET
        if (garnetNet_ && std::getenv("PIMID_DEBUG_CHECKS")) {   // debug only: what each bus's cycles went to
            for (int i = 0; i < garnetNet_->getNumRouters(); i++) {
                auto* b = dynamic_cast<gem5::ruby::garnet::BusArbiter*>(garnetNet_->getRouterAt(i));
                if (!b || !b->hasDramRules()) continue;
                const auto& c = b->dramCounters();
                info("BUSIDLE L%d r%d flits %lu slot %lu turn %lu rank %lu sent %lu rule %lu rule+chan %lu novc %lu nocred %lu pipe %lu empty %lu", b->dramRules().level, i, (unsigned long)c.dataFlits,
                     (unsigned long)c.slot, (unsigned long)(c.turnRw + c.turnWr), (unsigned long)c.turnRank, (unsigned long)c.idle[0], (unsigned long)c.idle[1], (unsigned long)c.idle[2],
                     (unsigned long)c.idle[3], (unsigned long)c.idle[4], (unsigned long)c.idle[5], (unsigned long)c.idle[6]);
            }
        }
        if (garnetNet_) {   // (1.14.27): noc.bus_starve_clocks (no detailed network: analytical, or a run that ended before its first access)
            uint64_t crit = 0, run = 0, dry = 0, waited = 0; long lim = 0; int rl = 0;
            for (int i = 0; i < garnetNet_->getNumRouters(); i++) {
                auto* b = dynamic_cast<gem5::ruby::garnet::BusArbiter*>(garnetNet_->getRouterAt(i));
                if (!b || !b->hasDramRules() || b->dramRules().starve <= 0) continue;
                const auto& c = b->dramCounters(); lim = std::max(lim, b->dramRules().starve); rl = b->dramRules().runLines;
                crit += c.turnCrit; dry += c.turnDry; run = std::max(run, c.turnRun); waited = std::max(waited, c.turnWaited);
            }
            if (lim > 0) info("[noc] bus turns: the longest wait for the turn %lu network cycles (critical after %ld), %lu critical runs, the longest %lu lines (limit %d), %lu ended with no line left",
                              (unsigned long)waited, lim, (unsigned long)crit, (unsigned long)run, rl, (unsigned long)dry);
        }
        if (hasPathStats) {
            const auto ps = garnetNet_->busPathStats();
            const auto qs = garnetNet_->busPathQueueStats();
            info("[noc] bus path reservation: lines %lu, bursts %lu, late 0: %lu, 1: %lu, 2: %lu, 3-8: %lu, >8: %lu, max %lu; peak store %d of %d flits; refused %lu; waiting lines peak %zu, trials %lu, turn holds %lu, bound runs %lu, overtaken lines served %lu; wait at the source mean %.1f, max %.0f device cycles",
                 (unsigned long)ps.lines, (unsigned long)ps.bursts,
                 (unsigned long)totLate0, (unsigned long)totLate1, (unsigned long)totLate2,
                 (unsigned long)totLate3_8, (unsigned long)totLateGt8, (unsigned long)totMaxLate,
                 ps.peakStore, ps.peakStoreCap, (unsigned long)ps.refused,
                 qs.peakWaiting, (unsigned long)qs.trials,
                 (unsigned long)qs.turnHolds, (unsigned long)qs.boundRuns, (unsigned long)qs.aged,
                 loopDev_(qs.waitSum) / (double)std::max<uint64_t>(1, ps.lines), loopDev_(qs.waitMax));
        }
#endif
    }

    void printStats() const {
        static const char* kLvl[7] = { "subarray", "bank", "bankgroup", "chip",
                                       "rank", "channel", "system" };
        info("[GarnetNetwork] Statistics (%s, %s)%s:",
             stats_.topology_name.c_str(), stats_.routing_name.c_str(),
             roi_rebased_ ? " [ROI only: counters rebased at roi_begin, 1.11.90]"
                          : " [whole run: no roi_begin was seen]");
        info("  Total packets: %lu (data %lu, control %lu)", stats_.total_packets,
             stats_.data_packets, stats_.control_packets);
        info("  Total flits: %lu (ceil(message bits / %s) per packet; "
             "data %u b, control %u b)", stats_.total_flits, cutFlitBits_ > 0 ? "narrowest link width" : "source port width",
             stats_.data_msg_bits, stats_.control_msg_bits);
        info("  Total hops: %lu (router-to-router links per packet; the latency input)",
             stats_.total_hops);
        for (const auto& kv : edgeDir_)   // debug only
            info("[linkdir] router %u level %d width %g bits: up %lu cycles %lu flits %lu packets, down %lu cycles %lu flits %lu packets", kv.first,
                 kv.first < routerLevel_.size() ? routerLevel_[kv.first] : -1, routerUpBits_[kv.first], (unsigned long)(kv.second.c[0] / svcUnit_), (unsigned long)kv.second.f[0],
                 (unsigned long)kv.second.n[0], (unsigned long)(kv.second.c[1] / svcUnit_), (unsigned long)kv.second.f[1], (unsigned long)kv.second.n[1]);
        if (!routerUpBits_.empty())
            info("  Busiest tree link: %lu cycle(s) of service in the ROI (each link serves one flit of its width per cycle, both directions together)",
                 (unsigned long)linkBusyMaxCycles());
        info("  Router traversals: %lu (flits x routers crossed, the routers as built)",
             stats_.total_router_traversals);
        info("  Link traversals: %lu (flits x router-to-router links)",
             stats_.link_traversals);
        if (!stats_.level_source.empty() && stats_.level_source == "measured_crossbar") {
            info("  Measured by the Garnet routers: crossbar %lu flits, buffer reads %lu, "
                 "buffer writes %lu", stats_.measured_crossbar_flits,
                 stats_.measured_buffer_reads, stats_.measured_buffer_writes);
        }
        for (int l = 0; l < 7; l++) {
            if (!stats_.level_flit_traversals[l] && !stats_.level_packet_traversals[l] &&
                !stats_.level_routers[l])
                continue;
            if (stats_.level_source == "measured_crossbar") {
                info("  Level %d (%s): %lu flit traversals MEASURED at %u router(s) "
                     "(%u branch; %lu of the flits through routers with fewer than two "
                     "router children); %lu packet crossings by path walk",
                     l, kLvl[l],
                     stats_.level_flit_traversals[l], stats_.level_routers[l],
                     stats_.level_branch_routers[l],
                     stats_.level_passthrough_flit_traversals[l],
                     stats_.level_packet_traversals[l]);
            } else {
                info("  Level %d (%s): %lu flit traversals, %lu packet crossings "
                     "(analytical tier walk)", l, kLvl[l],
                     stats_.level_flit_traversals[l], stats_.level_packet_traversals[l]);
            }
        }
        printBusStats();   // (1.14.21): only a run with buses prints it
        {   // 1.12.18: per-level link traversals and their sum check
            uint64_t sum = 0;
            for (int l = 0; l < 7; l++) sum += stats_.level_link_flit_traversals[l];
            if (sum || stats_.link_traversals_unattributed || stats_.link_traversals_overattributed) {
                for (int l = 0; l < 7; l++)
                    if (stats_.level_link_flit_traversals[l])
                        info("  Level %d (%s): %lu link flit traversals (edges owned by the "
                             "child router's level)", l, kLvl[l], stats_.level_link_flit_traversals[l]);
                info("  Link traversals by level: sum %lu + unattributed %lu - overattributed %lu "
                     "vs global %lu (%s)", sum, stats_.link_traversals_unattributed,
                     stats_.link_traversals_overattributed, stats_.link_traversals,
                     (sum == stats_.link_traversals && !stats_.link_traversals_unattributed &&
                      !stats_.link_traversals_overattributed) ? "per-level sum EQUALS the global"
                                                               : "per-level sum DIFFERS from the global");
            }
        }
        if (stats_.total_packets > 0) {
            info("  Avg latency: %lu cycles", stats_.total_latency / stats_.total_packets);
            if (pairLat_) {   /* 1.11.97: the per-pair table the pricing used */
                uint32_t mn = 0, mx = 0; uint64_t sum = 0, n = 0;
                for (size_t i = 0; i < (size_t)pairLatN_ * pairLatN_; ++i) { uint32_t v = pairLat_[i].load(std::memory_order_relaxed); if (!v) continue; if (!n || v < mn) mn = v; if (v > mx) mx = v; sum += v; n++; }
                info("  Per-pair latency: %lu source-destination pairs sampled; min %u, max %u, mean %.1f cycles (unsampled pairs take the ladder cost of their distance)", (unsigned long)n, mn, mx, n ? (double)sum / n : 0.0);
                mn = mx = 0; sum = n = 0;   // the control-message plane (control messages)
                for (size_t i = (size_t)pairLatN_ * pairLatN_; i < pairCells_(); ++i) { uint32_t v = pairLat_[i].load(std::memory_order_relaxed); if (!v) continue; if (!n || v < mn) mn = v; if (v > mx) mx = v; sum += v; n++; }
                if (n) info("  Per-pair latency, control messages: %lu pairs sampled; min %u, max %u, mean %.1f cycles", (unsigned long)n, mn, mx, (double)sum / n);
            }
        }
    }

    void writeStatsFile(const char* filename) {
        finalizeStats();
        FILE* f = fopen(filename, "w");
        if (!f) {
            warn("[GarnetNetwork] Failed to write stats to %s", filename);
            return;
        }
        fprintf(f, "# GarnetNetwork Statistics for McPAT\n");
        fprintf(f, "garnet.topology = %s\n", stats_.topology_name.c_str());
        fprintf(f, "garnet.routing = %s\n", stats_.routing_name.c_str());
        fprintf(f, "garnet.total_packets = %lu\n", stats_.total_packets);
        fprintf(f, "garnet.data_packets = %lu\n", stats_.data_packets);
        fprintf(f, "garnet.control_packets = %lu\n", stats_.control_packets);
        fprintf(f, "garnet.total_flits = %lu\n", stats_.total_flits);
        fprintf(f, "garnet.total_hops = %lu\n", stats_.total_hops);
        fprintf(f, "garnet.total_router_traversals = %lu\n", stats_.total_router_traversals);
        fprintf(f, "garnet.buffer_reads = %lu\n", stats_.buffer_reads);
        fprintf(f, "garnet.buffer_writes = %lu\n", stats_.buffer_writes);
        fprintf(f, "garnet.crossbar_traversals = %lu\n", stats_.crossbar_traversals);
        fprintf(f, "garnet.arbiter_events = %lu\n", stats_.arbiter_events);
        fprintf(f, "garnet.link_traversals = %lu\n", stats_.link_traversals);
        fprintf(f, "garnet.total_cycles = %lu\n", stats_.total_cycles);
        fprintf(f, "garnet.total_latency = %lu\n", stats_.total_latency);
        fprintf(f, "garnet.num_routers = %u\n", stats_.num_routers);
        fprintf(f, "garnet.num_rows = %u\n", stats_.num_rows);
        fprintf(f, "garnet.num_cols = %u\n", stats_.num_cols);
        fprintf(f, "garnet.flit_size_bits = %u\n", stats_.flit_size_bits);
        fprintf(f, "garnet.vcs_per_vnet = %u\n", stats_.vcs_per_vnet);
        fprintf(f, "garnet.buffers_per_vc = %u\n", buffersPerVc_);
        {
            // What initGarnetNetwork builds: a VC must hold one data packet.
            uint32_t fb = flitSizeBits_ > 0 ? flitSizeBits_ : 128;
            uint32_t df = (stats_.data_msg_bits + fb - 1) / fb;
            /* (1.12.233): with sized buffers and no per-level depths (a flat topology), the mean of the router input
             * buffers as built; the per-level means are written below */
            bool lvl = false;
            for (int l = 0; l < 7; l++) if (levelVcDepth_[l] > 0) lvl = true;
            if (meanVcDepth_ > 0 && !lvl)
                fprintf(f, "garnet.effective_buffers_per_vc = %u\n", (uint32_t)std::lround(meanVcDepth_));
            else if (policySet_ && !buffersRtt_)   // (1.12.233): a configured depth, as given
                fprintf(f, "garnet.effective_buffers_per_vc = %u\n", std::max(buffersPerVc_, 1u));
            else
                fprintf(f, "garnet.effective_buffers_per_vc = %u\n",
                        std::max(buffersPerVc_, std::max(df, 1u)));
            if (meanVcDepth_ > 0) fprintf(f, "garnet.buffers_sized = 1\n");   // (1.12.233)
            if (cutFlitBits_ > 0) fprintf(f, "garnet.cut_flit_bits = %u\n", (uint32_t)cutFlitBits_);   // the flit the depths below are counted in (the narrowest link's width)
        }
        fprintf(f, "garnet.data_msg_bits = %u\n", stats_.data_msg_bits);
        fprintf(f, "garnet.control_msg_bits = %u\n", stats_.control_msg_bits);
        fprintf(f, "garnet.clock_mhz = %.1f\n", stats_.clock_mhz);
        fprintf(f, "garnet.link_busy_max_cycles = %lu\n", (unsigned long)linkBusyMaxCycles());   // (1.12.171)
        fprintf(f, "garnet.level_source = %s\n",
                stats_.level_source.empty() ? "none" : stats_.level_source.c_str());
        fprintf(f, "garnet.measured_crossbar_flits = %lu\n", stats_.measured_crossbar_flits);
        fprintf(f, "garnet.measured_buffer_reads = %lu\n", stats_.measured_buffer_reads);
        fprintf(f, "garnet.measured_buffer_writes = %lu\n", stats_.measured_buffer_writes);
        if (!stats_.level_source.empty()) {
            for (int l = 0; l < 7; l++) {
                fprintf(f, "garnet.level%d.router_traversals = %lu\n", l,
                        stats_.level_flit_traversals[l]);
                fprintf(f, "garnet.level%d.passthrough_traversals = %lu\n", l,
                        stats_.level_passthrough_flit_traversals[l]);
                if (levelVcDepth_[l] > 0)   // (1.12.233)
                    fprintf(f, "garnet.level%d.vc_depth = %.4f\n", l, levelVcDepth_[l]);
                if (stats_.level_source == "measured_crossbar") {   // (1.12.232)
                    for (uint32_t pp = 1; pp <= GarnetStats::kClassPortsMax; pp++)   // (1.12.262)
                        if (stats_.level_class_flits[l][pp])
                            fprintf(f, "garnet.level%d.class_flits_%d = %lu\n", l, pp, stats_.level_class_flits[l][pp]);
                    if (!epLevel_.empty())
                        fprintf(f, "garnet.level%d.ni_flits = %lu\n", l, stats_.level_ni_flits[l]);
                }
                fprintf(f, "garnet.level%d.packet_traversals = %lu\n", l,
                        stats_.level_packet_traversals[l]);
                fprintf(f, "garnet.level%d.buffer_reads = %lu\n", l,
                        stats_.level_buffer_reads[l]);
                fprintf(f, "garnet.level%d.buffer_writes = %lu\n", l,
                        stats_.level_buffer_writes[l]);
                fprintf(f, "garnet.level%d.routers = %u\n", l, stats_.level_routers[l]);
                fprintf(f, "garnet.level%d.branch_routers = %u\n", l,
                        stats_.level_branch_routers[l]);
                fprintf(f, "garnet.level%d.link_traversals = %lu\n", l,   // 1.12.18
                        stats_.level_link_flit_traversals[l]);
                fprintf(f, "garnet.level%d.tsv_die_crossings = %lu\n", l,  // 1.12.18
                        stats_.level_tsv_die_crossings[l]);
            }
            fprintf(f, "garnet.stack_layout = %d\n", stats_.stack_layout ? 1 : 0);   // 1.12.18
            for (int b = 0; b < 65; b++)
                if (stats_.tsv_dies_hist[b])
                    fprintf(f, "garnet.tsv_dies_hist.%d = %lu\n", b, stats_.tsv_dies_hist[b]);
            fprintf(f, "garnet.link_traversals_unattributed = %lu\n",      // 1.12.18
                    stats_.link_traversals_unattributed);
            fprintf(f, "garnet.link_traversals_overattributed = %lu\n",
                    stats_.link_traversals_overattributed);
            if (stats_.indie_grid_link_flit_traversals)   // (1.12.143)
                fprintf(f, "garnet.indie_grid_link_traversals = %lu\n",
                        stats_.indie_grid_link_flit_traversals);
        }
        fclose(f);
    }

    // -- Synthetic traffic injection -------------------------
    // Traffic patterns (from gem5 Ruby Tester):
    //   0 = Uniform Random, 1 = Bit-Complement, 2 = Tornado,
    //   3 = Neighbor, 4 = Transpose, 5 = Bit-Reverse,
    //   6 = Bit-Rotation, 7 = Shuffle

    struct SyntheticResult {
        uint64_t totalPackets = 0;
        uint64_t totalLatency = 0;
        double avgLatency = 0.0;
        double throughput = 0.0;  // packets/cycle/node
        uint64_t minLatency = UINT64_MAX;
        uint64_t maxLatency = 0;
        uint64_t totalCycles = 0;

        // Network config (for power modeling)
        uint32_t numNodes = 0;
        uint32_t numRouters = 0;
        uint32_t numRows = 0;
        uint32_t numCols = 0;
        uint32_t flitSizeBits = 128;
        double clockMhz = 1000.0;
        double injectionRate = 0.0;

        /* 1.11.94: router flit traversals MEASURED over the
         * post-warmup window -- the sum over every router of the change in
         * its crossbar activity count (Router::getCrossbarActivityCount, one
         * per flit through the switch), the same per-router counter the exec
         * path harvests into measured_crossbar_flits / level_flit_traversals
         * since 1.11.92 (F4). totalPackets counts delivered PACKETS; a packet
         * of k flits crossing h routers is k*h traversals, so this is the
         * quantity a router energy model is driven by. The window opens when
         * the last warmup packet is delivered (at the start when there is no
         * warmup) and closes when the drain loop exits; flits of packets in
         * flight at the opening are counted from that point on. 0 when the
         * network was not built. */
        uint64_t routerFlitTraversals = 0;
    };

    /* (1.14.27): synthetic.pattern: schedule. All transfers of a phase start together, cut into data messages; a source with several
     * transfers sends their messages in turn. The next phase starts when the last message has arrived. */
    struct ScheduleSend { uint32_t src, dst; uint64_t bytes; };
    struct SchedulePhase { std::string name; double fixedNs = 0; std::vector<ScheduleSend> sends; uint64_t cycles = 0, bytes = 0; };
    struct ScheduleResult { bool done = false; uint64_t messages = 0, bytes = 0, pairs = 0, wrongPairs = 0, left = 0; };

#ifdef HAVE_GARNET
    ScheduleResult runSchedule(std::vector<SchedulePhase>& phases, uint32_t endpointsPerRank) {
        ScheduleResult r;
        ensureInitialized();
        resetGarnetState();
        gem5::curTickRef() = 0;
        const uint64_t msgBytes = stats_.data_msg_bits / 8;
        gem5::Tick next = gem5::MaxTick;   // no message is ready at a destination before this
        for (uint32_t d = 0; d < numNodes_; d++) fromNetBufs_[d][0]->setReadyHook(&next);
        std::unordered_map<uint64_t, uint64_t> want, got;   // bytes per source and destination
        auto poll = [&](gem5::Tick& last) -> uint64_t {
            uint64_t n = 0;
            next = gem5::MaxTick;
            for (uint32_t d = 0; d < numNodes_; d++) {
                auto* b = fromNetBufs_[d][0];
                while (b->isReady(gem5::curTickRef())) {
                    last = std::max(last, b->readyTime());
                    auto m = std::dynamic_pointer_cast<gem5::ruby::SimpleMessage>(b->dequeue(gem5::curTickRef()));
                    got[((uint64_t)(m ? m->getSource() : UINT32_MAX) << 32) | d] += msgBytes;
                    n++;
                }
                if (b->hasMessages()) next = std::min(next, b->readyTime());
            }
            return n;
        };
        auto step = [&]() { if (!gem5::EventQueue::instance().processOneEvent()) gem5::curTickRef()++; };
        const uint64_t kStall = 10000000;   // cycles without an arrival: the network does not move
        for (auto& p : phases) {
            const gem5::Tick t0 = gem5::curTickRef();
            uint64_t open = 0;
            std::vector<std::vector<ScheduleSend>> bySrc(numNodes_);
            for (const auto& s : p.sends) { bySrc[s.src].push_back(s); want[((uint64_t)s.src << 32) | s.dst] += s.bytes; p.bytes += s.bytes; }
            for (auto& v : bySrc)
                for (bool any = true; any;) {
                    any = false;
                    for (auto& s : v) {
                        if (s.bytes == 0) continue;
                        auto msg = std::make_shared<gem5::ruby::SimpleMessage>(s.src, s.dst, gem5::ruby::MessageSizeType::Data, t0);
                        if (endpointsPerRank) msg->setBusTag(1u | ((s.src / endpointsPerRank + 1u) << 8));   // read data of the source's rank
                        toNetBufs_[s.src][0]->enqueue(msg, t0, uint64_t(1));
                        s.bytes -= msgBytes; open++; any = true;
                    }
                }
            r.messages += open; r.bytes += p.bytes;
            gem5::Tick last = t0, seen = t0;
            while (open > 0) {
                if (gem5::curTickRef() >= next) { const uint64_t n = poll(last); open -= std::min(open, n); if (n) seen = gem5::curTickRef(); continue; }
                if (gem5::curTickRef() > seen + kStall) break;
                step();
            }
            p.cycles = last - t0;
            if (open > 0) { r.left = open; break; }
        }
        gem5::Tick last = 0;
        if (!r.left) {   // what still moves once all have arrived (credits only; a message here would be one too many)
            for (const gem5::Tick t1 = gem5::curTickRef() + 10000; gem5::curTickRef() < t1;) { if (gem5::curTickRef() >= next) r.left += poll(last); else step(); }
            for (uint32_t d = 0; d < numNodes_; d++) r.left += toNetBufs_[d][0]->getSize() + fromNetBufs_[d][0]->getSize();
        }
        for (uint32_t d = 0; d < numNodes_; d++) fromNetBufs_[d][0]->setReadyHook(nullptr);
        r.pairs = want.size();
        for (const auto& kv : want) { auto it = got.find(kv.first); if (it == got.end() || it->second != kv.second) r.wrongPairs++; }
        for (const auto& kv : got) if (!want.count(kv.first)) r.wrongPairs++;
        r.done = r.left == 0 && r.wrongPairs == 0;
        return r;
    }

    SyntheticResult runSyntheticTraffic(int trafficPattern, double injectionRate,
                                        uint64_t numPackets, int warmupPackets = 0) {
        if (!cycleAccurate_) {
            warn("[SyntheticTraffic] Requires detailed (cycle-accurate) mode");
            return {};
        }

        ensureInitialized();
        resetGarnetState();

        uint32_t N = numNodes_;
        // Lay the N endpoints out on a RECTANGULAR rows x cols grid with
        // rows*cols == N exactly (rows = largest divisor <= sqrt(N)). For the
        // detailed Garnet's N=128 this is 8 x 16 -- every node is ON-GRID, so
        // the gem5 mesh-coordinate patterns (bit-complement/tornado/neighbor)
        // map cleanly with no off-grid nodes. (The old square radix=sqrt(128)=11
        // left 7 nodes off-grid -> the OOB clamp.) gem5's generatePkt() uses a
        // single square radix; this is its faithful rectangular generalization
        // (rows==cols recovers the square case). Only TRANSPOSE is inherently
        // square-only and still relies on the final safe-modulo for N=128.
        uint32_t gridRows = 1, gridCols = N;
        for (uint32_t r = (uint32_t)std::sqrt((double)N); r >= 1; r--) {
            if (N % r == 0) { gridRows = r; gridCols = N / r; break; }
        }

        // Per-node injection timing
        std::vector<double> nextArrival(N, 1.0);

        // Track ALL in-flight packets (multiple per source)
        struct InFlightPkt {
            uint64_t tag;
            uint32_t src;
            uint32_t dst;
            uint64_t injectTick;
        };
        // Map from tag -> in-flight info
        std::unordered_map<uint64_t, InFlightPkt> inFlight;
        // Per-destination set of pending tags (for efficient drain)
        std::vector<std::vector<uint64_t>> dstPending(N);
        // Destination-coverage tracking (diagnostic): which of the N nodes get
        // hit as a destination -- proves the pattern maps across the full grid.
        std::vector<char> dstHit(N, 0);

        uint64_t tag = 1;
        uint64_t injected = 0, delivered = 0;
        uint64_t totalLat = 0, minLat = UINT64_MAX, maxLat = 0;
        uint64_t warmupDelivered = 0;

        double avgInterval = 1.0 / injectionRate;
        double uniformRange = avgInterval * 2.0;  // uniform [0, 2*mean] for mean=avgInterval

        /* 1.11.94: crossbar-traversal baseline for the
         * post-warmup window (see SyntheticResult::routerFlitTraversals). */
        double xbarAtWindowOpen = (warmupPackets <= 0) ? sumRouterXbar_() : -1.0;

        gem5::curTickRef() = 0;

        static const char* patternNames[] = {
            "uniform", "bit-complement", "tornado", "neighbor",
            "transpose", "bit-reverse", "bit-rotation", "shuffle",
            "memory-directed"
        };
        const char* patName = (trafficPattern >= 0 && trafficPattern <= 8)
                              ? patternNames[trafficPattern] : "unknown";
        info("[SyntheticTraffic] Pattern=%s, Rate=%.3f, Packets=%lu, Nodes=%u",
             patName, injectionRate, numPackets, N);

        // Bounded drain window: injection span + a capped drain. A SATURATED
        // network (cannot deliver all packets) then finishes quickly and reports
        // a correctly-LOW throughput, instead of spinning to a ~20M-tick maxTick.
        uint64_t injectSpan = numPackets * (uint64_t)avgInterval;
        uint64_t maxTick = injectSpan + 2000000;
        if (maxTick > 10000000) maxTick = 10000000;
        // Stall guard: only fire on a GENUINE wedge (no delivery for a long
        // stretch). A slow single-channel (low-bandwidth) network drains with
        // deliveries spaced far apart -- a tight guard wrongly cut it off at 1
        // packet -- so keep this generous; maxTick still bounds the wall-clock.
        const uint64_t kStallTicks = 2000000;
        uint64_t lastDelivered = 0, lastProgressTick = 0;

        // CLASSIFICATION mode (env PIMID_SYNTH_NOGUARD=1): disable the stall
        // guard and raise the tick ceiling enormously, so a stalled run is given
        // every chance to drain. If `delivered` keeps climbing -> slow-drain (the
        // guard was just too aggressive); if it FREEZES early while curTick marches
        // to the ceiling -> true deadlock. Read lastProgressTick in the exit diag.
        const bool noGuard = getenv("PIMID_SYNTH_NOGUARD") != nullptr;
        // 30M-tick ceiling: decisive but bounded. Earlier data shows slow-drain
        // delivers ~38 pkt / Mtick on DDR3, so a genuine slow-drain finishes all
        // 512 by ~15M ticks; anything still stuck at 30M is a true deadlock.
        if (noGuard) maxTick = injectSpan + 30000000ULL;
        // Periodic progress trace (classification mode): stream delivered/inFlight
        // every kProbeTicks so the drain TRAJECTORY is visible live -- a steadily
        // climbing `delivered` is slow-drain, a frozen one is deadlock. No need to
        // wait for the run to finish (or be killed by the wall-clock timeout).
        const uint64_t kProbeTicks = 1000000;   // 1M
        uint64_t nextProbe = kProbeTicks;

        // Diagnostic (env PIMID_SYNTH_POKE=1): force-wake every NI+router each
        // iteration. If this clears the wedge -> LOST WAKEUP (a Consumer asleep
        // with returnable credit). If the wedge persists -> STRUCTURAL cycle.
        const bool pokeAll = getenv("PIMID_SYNTH_POKE") != nullptr;
        const bool noSameBank = getenv("PIMID_SYNTH_NOSAMEBANK") != nullptr;
        uint64_t pokeIter = 0;        // throttle: poke every N iterations, not
        const uint64_t kPokeEvery = 2000;  // every cycle (poking all links each
                                           // cycle is an event storm). A static
                                           // wedge only needs occasional pokes.

        while (delivered < numPackets && gem5::curTickRef() < maxTick) {
            if (pokeAll && garnetNet_ && (pokeIter++ % kPokeEvery == 0))
                garnetNet_->pokeAllConsumers();
            if (noGuard && gem5::curTickRef() >= nextProbe) {
                fprintf(stderr, "[SynthProbe] pat=%d rate=%.4f curTick=%lu "
                        "delivered=%lu inFlight=%zu lastDelivTick=%lu\n",
                        trafficPattern, injectionRate,
                        (unsigned long)gem5::curTickRef(),
                        (unsigned long)delivered, inFlight.size(),
                        (unsigned long)lastProgressTick);
                nextProbe = gem5::curTickRef() + kProbeTicks;
            }
            if (delivered > lastDelivered) {
                lastDelivered = delivered; lastProgressTick = gem5::curTickRef();
            } else if (!noGuard && gem5::curTickRef() > lastProgressTick &&
                       gem5::curTickRef() - lastProgressTick > kStallTicks) {
                // NB: curTick is NOT strictly monotonic here -- when the event
                // queue is empty we bump it by hand, and processOneEvent() can
                // then snap it to a clock-aligned event a tick or two EARLIER.
                // The `curTick > lastProgressTick` guard is mandatory: without
                // it the unsigned subtraction underflows to ~2^64 on a backward
                // blip and spuriously trips the stall guard, killing the drain
                // with hundreds of packets still in flight (the DDR3 dropout).
                break;  // stalled (saturated) -- report partial
            }
            // -- Inject phase: try each source node --
            for (uint32_t src = 0; src < N; src++) {
                if (nextArrival[src] > (double)gem5::curTickRef()) continue;
                if (injected >= numPackets + (uint64_t)warmupPackets) continue;

                // Schedule next arrival (Poisson-like uniform)
                nextArrival[src] += ((double)rand() / RAND_MAX) * uniformRange;

                // Pick destination by traffic pattern. The pattern MATH is the
                // canonical gem5 GarnetSyntheticTraffic::generatePkt() (gem5
                // src/cpu/testers/garnet_synthetic_traffic/), reused VERBATIM --
                // not re-derived -- so our patterns match gem5's definitions
                // exactly. 'radix' is gem5's radix = (int)sqrt(num_destinations).
                // PIMID keeps its own pattern IDs (0..8); each maps to the gem5
                // formula of the same name. Pattern 8 (memory-directed) is a
                // PIMID-specific hotspot, NOT a gem5 pattern (see note below).
                const int cols     = (int)gridCols;  // x-dim (16 for N=128)
                const int rows     = (int)gridRows;  // y-dim ( 8 for N=128)
                const int source   = (int)src;
                const int src_x    = source % cols;
                const int src_y    = source / cols;
                int destination    = source;
                if (trafficPattern == 0) {            // UNIFORM_RANDOM_
                    destination = (int)(rand() % N);
                } else if (trafficPattern == 1) {     // BIT_COMPLEMENT_
                    int dest_x = cols - src_x - 1;
                    int dest_y = rows - src_y - 1;
                    destination = dest_y * cols + dest_x;
                } else if (trafficPattern == 2) {     // TORNADO_
                    int dest_x =
                        (src_x + (int)std::ceil((double)cols / 2) - 1) % cols;
                    int dest_y = src_y;
                    destination = dest_y * cols + dest_x;
                } else if (trafficPattern == 3) {     // NEIGHBOR_
                    int dest_x = (src_x + 1) % cols;
                    int dest_y = src_y;
                    destination = dest_y * cols + dest_x;
                } else if (trafficPattern == 4) {     // TRANSPOSE_
                    // Coordinate transpose. On a rectangular cols x rows grid the
                    // transposed (rows x cols) grid re-flattened onto the same N
                    // nodes is a TRUE bijection: dest = src_x*rows + src_y
                    // (src_x in [0,cols), src_y in [0,rows) -> dest in [0,N),
                    // distinct). For a square grid rows==cols this is exactly
                    // gem5's dest_y*radix+dest_x. Full 128/128 coverage, no clamp.
                    destination = src_x * rows + src_y;
                } else if (trafficPattern == 5) {     // BIT_REVERSE_
                    unsigned int straight = source;
                    unsigned int reverse  = source & 1;          // LSB
                    int num_bits = (int)std::log2((double)N);
                    for (int i = 1; i < num_bits; i++) {
                        reverse  <<= 1;
                        straight >>= 1;
                        reverse  |= (straight & 1);              // LSB
                    }
                    destination = (int)reverse;
                } else if (trafficPattern == 6) {     // BIT_ROTATION_
                    if (source % 2 == 0)
                        destination = source / 2;
                    else
                        destination = (source / 2) + ((int)N / 2);
                } else if (trafficPattern == 7) {     // SHUFFLE_
                    if (source < (int)N / 2)
                        destination = source * 2;
                    else
                        destination = source * 2 - (int)N + 1;
                } else if (trafficPattern == 8) {     // memory-directed (PIMID)
                    // NOT a gem5 pattern. Curve fix 2: the PIM workload is
                    // many-PE -> few-memory-org (a hotspot), not uniform. Direct
                    // all sources at a small mem-node set (nodes 0..kMemNodes-1)
                    // so the probed curve reflects the real contention hotspot.
                    int kMemNodes = (N >= 8) ? 2 : 1;
                    destination = source % kMemNodes;
                } else {                              // unknown -> uniform
                    destination = (int)(rand() % N);
                }

                // Safe-modulo into [0,N) + off the diagonal. With the rectangular
                // rows x cols == N layout above, the coordinate patterns are all
                // on-grid; only TRANSPOSE on a non-square grid (here 8 x 16) can
                // still produce an out-of-range destination. This guard maps that
                // back into range so it can never index dstPending[dst] / the
                // delivery buffers OUT OF BOUNDS (and keeps src != dst).
                uint32_t dst = (uint32_t)(((destination % (int)N) + (int)N)
                                          % (int)N);
                if (dst == src) dst = (dst + 1) % N;

                // Diagnostic (env PIMID_SYNTH_NOSAMEBANK=1): redirect a dst on the
                // SAME bank as src to a different bank. Endpoint k maps to bank
                // router 2+(k % nBanks), so same-bank <=> (src % nBanks) ==
                // (dst % nBanks). Tests whether INTRA-BANK Local->Local traffic
                // (which gets up/down class 0 on the bank's Local outport, mixing
                // with class-1 deliveries) is the structural deadlock cause: if
                // excluding it cures the wedge, that hypothesis holds.
                if (noSameBank) {
                    uint32_t nBanks = (N >= 8) ? (N / 8u) : 1u;  // 8 NIs/bank
                    while ((dst % nBanks) == (src % nBanks)) {
                        dst = (dst + 1) % N;
                        if (dst == src) dst = (dst + 1) % N;
                    }
                }

                // Inject
                auto msg = std::make_shared<gem5::ruby::SimpleMessage>(
                    src, dst, gem5::ruby::MessageSizeType::Data,
                    gem5::curTickRef());
                msg->setTag(tag);
                toNetBufs_[src][0]->enqueue(msg, gem5::curTickRef(), uint64_t(1));

                InFlightPkt pkt{tag, src, dst, gem5::curTickRef()};
                inFlight[tag] = pkt;
                dstPending[dst].push_back(tag);
                dstHit[dst] = 1;
                tag++;
                injected++;
            }

            // -- Drain phase: check ALL destinations for arrivals --
            for (uint32_t dst = 0; dst < N; dst++) {
                while (fromNetBufs_[dst][0]->isReady(gem5::curTickRef())) {
                    auto peekMsg = std::dynamic_pointer_cast<
                        gem5::ruby::SimpleMessage>(
                        fromNetBufs_[dst][0]->peekMsgPtr());
                    uint64_t pktTag = peekMsg ? peekMsg->getTag() : 0;

                    fromNetBufs_[dst][0]->dequeue(gem5::curTickRef());

                    auto it = inFlight.find(pktTag);
                    if (it != inFlight.end()) {
                        uint64_t lat = gem5::curTickRef() - it->second.injectTick;
                        inFlight.erase(it);

                        if (warmupDelivered < (uint64_t)warmupPackets) {
                            warmupDelivered++;
                            if (warmupDelivered == (uint64_t)warmupPackets)
                                xbarAtWindowOpen = sumRouterXbar_();   // 1.11.94
                        } else {
                            delivered++;
                            totalLat += lat;
                            if (lat < minLat) minLat = lat;
                            if (lat > maxLat) maxLat = lat;
                        }
                    }
                }
            }

            // -- Advance simulation --
            if (!gem5::EventQueue::instance().processOneEvent()) {
                gem5::curTickRef()++;
            }
        }

        // Optional exit diagnostic (env PIMID_SYNTH_DIAG=1): why the drain loop
        // stopped, plus in-flight/injected counts -- for chasing dropouts.
        if (getenv("PIMID_SYNTH_DIAG")) {
            const char* why =
                (delivered >= numPackets) ? "ALL_DELIVERED" :
                (gem5::curTickRef() >= maxTick) ? "MAXTICK" : "STALL_GUARD";
            uint32_t distinctDst = 0;
            for (uint32_t i = 0; i < N; i++) distinctDst += dstHit[i] ? 1 : 0;
            fprintf(stderr,
                "[SynthDiag] pat=%d rate=%.4f grid=%ux%u exit=%s curTick=%lu "
                "maxTick=%lu lastDelivTick=%lu injected=%lu delivered=%lu "
                "inFlight=%zu distinctDst=%u/%u\n",
                trafficPattern, injectionRate, gridRows, gridCols, why,
                (unsigned long)gem5::curTickRef(), (unsigned long)maxTick,
                (unsigned long)lastProgressTick,
                (unsigned long)injected, (unsigned long)delivered,
                inFlight.size(), distinctDst, N);
        }

        // Deadlock-state dump (env PIMID_SYNTH_DUMP=1): if the run wedged
        // (didn't deliver everything), dump every blocked input VC and what it
        // waits for, exposing the cyclic dependency. Requires the gem5 net.
        if (getenv("PIMID_SYNTH_DUMP") && delivered < numPackets && garnetNet_) {
            garnetNet_->dumpDeadlockState(gem5::curTickRef(), "wedge");
        }

        SyntheticResult result;
        result.totalPackets = delivered;
        result.totalLatency = totalLat;
        result.avgLatency = delivered > 0 ? (double)totalLat / delivered : 0.0;
        result.throughput = gem5::curTickRef() > 0 ?
            (double)delivered / ((double)gem5::curTickRef() * N) : 0.0;
        result.minLatency = delivered > 0 ? minLat : 0;
        result.maxLatency = maxLat;
        result.totalCycles = gem5::curTickRef();
        result.numNodes = N;
        result.numRouters = N;
        result.numRows = gridRows;
        result.numCols = gridCols;
        result.flitSizeBits = flitSizeBits_;
        result.clockMhz = clockMhz_;
        result.injectionRate = injectionRate;
        if (xbarAtWindowOpen >= 0.0) {   // 1.11.94: window opened
            double d = sumRouterXbar_() - xbarAtWindowOpen;
            result.routerFlitTraversals = d > 0.0 ? (uint64_t)(d + 0.5) : 0;
        }

        info("[SyntheticTraffic] Results:");
        info("  Delivered:  %lu / %lu packets", delivered, numPackets);
        info("  Cycles:     %lu", gem5::curTickRef());
        info("  Avg lat:    %.1f cycles", result.avgLatency);
        info("  Min lat:    %lu cycles", result.minLatency);
        info("  Max lat:    %lu cycles", result.maxLatency);
        info("  Throughput: %.6f packets/cycle/node", result.throughput);

        return result;
    }
#endif

private:
    /* 1.11.92 (F2): flits for one message from endpoint `srcEp`. Garnet's
     * NetworkInterface cuts a message into ceil(message bits / port width)
     * flits, at the width of the source endpoint's link (NetworkInterface::
     * flitisizeMessage, oPort->bitWidth()); there is no SerDes on these
     * links, so the count is fixed at injection. With noc.link_flits_per_cycle: auto every message is cut at the
     * width of the network's narrowest link (cutFlitBits_). */
    uint32_t cutFlitBits_ = 0;
    uint32_t portWidthOf_(uint32_t ep) const {
        if (cutFlitBits_ > 0) return cutFlitBits_;
        if (ep < epWidth_.size() && epWidth_[ep] > 0) return epWidth_[ep];
        return flitSizeBits_ > 0 ? flitSizeBits_ : 128;
    }
    uint32_t flitsFor_(uint32_t srcEp, bool ctrl) const {
        const uint32_t w = portWidthOf_(srcEp);
        const uint32_t b = ctrl ? stats_.control_msg_bits : stats_.data_msg_bits;
        return std::max(1u, (b + w - 1) / w);
    }

    /* 1.11.92 (F2/F4): the routers a packet crosses on the CUSTOM tree, in
     * order: up from the source's router to the lowest common ancestor and
     * down to the destination's (the only shortest path on a tree, which is
     * what TABLE routing takes). false when the topology is not a rooted
     * tree or an endpoint is unattached. */
    bool pathRouters_(uint32_t srcEp, uint32_t dstEp,
                      std::vector<uint32_t>& out) const {
        out.clear();
        if (!customIsTree_) return false;
        if (srcEp >= epToRouter_.size() || dstEp >= epToRouter_.size()) return false;
        uint32_t a = epToRouter_[srcEp], b = epToRouter_[dstEp];
        if (a == UINT32_MAX || b == UINT32_MAX) return false;
        if (a >= routerDepth_.size() || b >= routerDepth_.size()) return false;
        std::vector<uint32_t> down;
        while (routerDepth_[a] > routerDepth_[b]) {
            out.push_back(a);
            if (routerParent_[a] < 0) return false;
            a = (uint32_t)routerParent_[a];
        }
        while (routerDepth_[b] > routerDepth_[a]) {
            down.push_back(b);
            if (routerParent_[b] < 0) return false;
            b = (uint32_t)routerParent_[b];
        }
        while (a != b) {
            out.push_back(a); down.push_back(b);
            if (routerParent_[a] < 0 || routerParent_[b] < 0) return false;
            a = (uint32_t)routerParent_[a]; b = (uint32_t)routerParent_[b];
        }
        out.push_back(a);
        out.insert(out.end(), down.rbegin(), down.rend());
        return true;
    }

    /* (1.12.171): cycles a packet occupies the up-link of router `child`: ceil(message bits / link width), in 1/svcUnit_ cycles; a link
     * whose rate is a fraction passes the message's flits at that rate, without a rounding per message. */
    uint64_t linkServiceCycles_(uint32_t child, bool ctrl) const {
        return segServiceCycles_(child < routerUpBits_.size() ? routerUpBits_[child] : 0.0, ctrl);
    }
    /* (1.12.231): cycles a packet occupies a replaced link of `bits` width. */
    uint64_t segServiceCycles_(double bits, bool ctrl) const {
        if (!(bits > 0)) return 0;
        const uint32_t b = ctrl ? stats_.control_msg_bits : stats_.data_msg_bits;
        if (bits == std::floor(bits)) { const uint64_t w = (uint64_t)bits; return svcUnit_ * std::max<uint64_t>(1, (b + w - 1) / w); }
        const uint32_t f = cutFlitBits_ > 0 ? cutFlitBits_ : 1;
        return std::max<uint64_t>(1, (uint64_t)std::llround((double)((b + f - 1) / f * f) / bits * (double)svcUnit_));
    }
    const std::vector<LinkSeg>* segsOf_(const std::vector<std::vector<LinkSeg>>& v, uint32_t id) const {
        return (id < v.size() && !v[id].empty()) ? &v[id] : nullptr;
    }
    void addPathService_(uint32_t src, uint32_t dst, bool ctrl, std::vector<uint64_t>& busy,
                         std::vector<uint64_t>& sbusy, std::vector<uint64_t>* dbusy = nullptr, std::vector<uint64_t>* dsbusy = nullptr) const {
        if ((routerUpBits_.empty() && !segCount_) || topology_ != NoCTopology::CUSTOM) return;
        thread_local std::vector<uint32_t> path;
        if (!pathRouters_(src, dst, path)) return;
        auto segService = [&](const std::vector<LinkSeg>* sv, int dir) {   // (1.12.231)
            if (!sv) return;
            for (const auto& g : *sv) {
                const uint64_t c = segServiceCycles_(g.bits, ctrl);
                if (!c) continue;
                if (sbusy.size() <= g.slot) sbusy.resize(segCount_, 0);
                sbusy[g.slot] += c;
                if (dsbusy) dirAdd_(dsbusy[dir], g.slot, c);
            }
        };
        segService(segsOf_(segOfEp_, src), 0);
        segService(segsOf_(segOfEp_, dst), 1);
        for (size_t i = 0; i + 1 < path.size(); i++) {
            const uint32_t a = path[i], b = path[i + 1];
            const uint32_t child = (routerDepth_[a] > routerDepth_[b]) ? a : b;
            segService(segsOf_(segOfRouter_, child), child == a ? 0 : 1);
            const uint64_t sv = linkServiceCycles_(child, ctrl);
            if (!sv) continue;
            if (busy.size() <= child) busy.resize(routerUpBits_.size(), 0);
            busy[child] += sv;
            if (dbusy) dirAdd_(dbusy[child == a ? 0 : 1], child, sv);
        }
    }

    /* 1.11.92 (F2): ONE place that counts a packet. Replaces five copies of
     * "total_flits += 1; buffer_reads += hops; ...", which counted a packet
     * as one flit and a router traversal as a link hop. */
    /* (1.12.234): the PE a node is bound for (its numeric endpoint name). */
    bool numericNameOf_(uint32_t node, uint32_t* out) const {
        for (const auto& kv : nodeMap_) {
            if (kv.second != node || kv.first.empty() || kv.first.size() > 9) continue;
            bool num = true;
            for (char ch : kv.first) if (ch < '0' || ch > '9') { num = false; break; }
            if (num) { *out = (uint32_t)std::stoul(kv.first); return true; }
        }
        return false;
    }
    /* (1.12.234): an analytical message priced at the tree levels it crosses, as
     * recordTierWalk prices a memory access's tier walk: router visits by level
     * (a node built as a link is a link), each visited node's up-link on its
     * level, the die boundaries under the stated layout. *routers = routers
     * crossed, *links = tree links crossed, *attributed = links given to a level. */
    bool msgWalk_(uint32_t src, uint32_t dst, uint64_t flits, uint64_t* routers, uint64_t* links, uint64_t* attributed,
                  uint64_t mult = 1) {   // (1.12.234): mult = packets priced at once
        if (!msgTierWalk_) return false;
        uint32_t sp = 0, dp = 0;
        if (!numericNameOf_(src, &sp) || !numericNameOf_(dst, &dp)) return false;
        uint32_t pl[8] = {0,0,0,0,0,0,0,0}, plk[8] = {0,0,0,0,0,0,0,0}, nl = 0, tsv = 0, grid = 0;
        bool stack = false; int gridLevel = -1;
        if (!msgTierWalk_(sp, dp, pl, plk, &nl, &tsv, &stack, &grid, &gridLevel)) return false;
        uint64_t r = 0;
        for (int l = 0; l < 7; l++) {
            if (!pl[l]) continue;
            __atomic_fetch_add(&stats_.level_packet_traversals[l], (uint64_t)pl[l] * mult, __ATOMIC_RELAXED);
            __atomic_fetch_add(&stats_.level_flit_traversals[l], (uint64_t)pl[l] * flits * mult, __ATOMIC_RELAXED);
            r += pl[l];
        }
        auto visits = [&](int l) -> uint64_t { return (uint64_t)pl[l] + (l < 7 ? plk[l] : 0u); };
        int top = -1;
        for (int l = 0; l < 8; l++) if (visits(l)) top = l;
        uint64_t att = 0, g = 0;
        for (int l = 0; l < 7; l++) {
            if (!visits(l)) continue;
            uint64_t e = visits(l) - (l == top ? 1u : 0u);
            if (grid && l == gridLevel) { g = std::min<uint64_t>(e, grid); e -= g; }
            if (!e) continue;
            __atomic_fetch_add(&stats_.level_link_flit_traversals[l], e * flits * mult, __ATOMIC_RELAXED);
            att += e;
        }
        if (g) { __atomic_fetch_add(&stats_.indie_grid_link_flit_traversals, g * flits * mult, __ATOMIC_RELAXED); att += g; }
        if (stack) {
            stats_.stack_layout = true;
            if (tsv) __atomic_fetch_add(&stats_.level_tsv_die_crossings[3], (uint64_t)tsv * flits * mult, __ATOMIC_RELAXED);
            __atomic_fetch_add(&stats_.tsv_dies_hist[tsv < 64 ? tsv : 64], mult, __ATOMIC_RELAXED);
        }
        *routers = r; *links = nl; *attributed = att;
        return true;
    }

    /* (1.12.234): `packets` data packets of an analytical message, counted as
     * countPacket_ counts one, at once. The latency inputs (total_packets,
     * total_hops, the latency cache) and the link service are left as getRTT
     * keeps them, so the timing is unchanged. */
    void countMessagePackets_(uint32_t src, uint32_t dst, uint32_t hops, uint64_t packets) {
        if (!packets || src == dst) return;
        const uint64_t flits = flitsFor_(src, false);
        uint64_t routers = 0, links = 0, attributed = 0;
        if (!msgWalk_(src, dst, flits, &routers, &links, &attributed, packets)) {
            routers = (topology_ == NoCTopology::BUS || topology_ == NoCTopology::CROSSBAR) ? 1 : (uint64_t)hops + 1;
            links = hops; attributed = 0;
        }
        const uint64_t f = flits * packets;
        stats_.total_flits += f;
        stats_.total_router_traversals += routers * f;
        stats_.data_packets += packets;
        stats_.buffer_reads += routers * f;
        stats_.buffer_writes += routers * f;
        stats_.crossbar_traversals += routers * f;
        stats_.arbiter_events += routers * packets;
        stats_.link_traversals += links * f;
        if (links >= attributed) stats_.link_traversals_unattributed += (links - attributed) * f;
        else stats_.link_traversals_overattributed += (attributed - links) * f;
    }

    struct EdgeDir { uint64_t c[2] = {0, 0}, f[2] = {0, 0}, n[2] = {0, 0}; };
    std::map<uint32_t, EdgeDir> edgeDir_;   // debug only (PIMID_DEV_LINKDIR): an up-link's service, flits and packets, up and down apart
    bool dirFloor_() const { static const bool on = getenv("PIMID_DEV_LINKFLOOR_DIR") != nullptr; return closedLoop_ || on; }   // the run time's bound from the links: per direction (debug switch: without the closed loop too)
    static bool linkDirDbg_() { static const bool on = getenv("PIMID_DEV_LINKDIR") != nullptr; return on; }
    void countPacket_(uint32_t src, uint32_t dst, uint32_t hops, bool ctrl) {
        const uint64_t flits = flitsFor_(src, ctrl);
        uint64_t routers;
        uint64_t linkAttributed = 0;   // 1.12.18: edges given to a tree level
        uint64_t segCrossed = 0;       // (1.12.231): replaced links crossed (inside the links built for them)
        uint64_t walkLinks = 0; bool walked = false;   // (1.12.234): an analytical message's tree walk
        thread_local std::vector<uint32_t> path;
        if (topology_ == NoCTopology::CUSTOM && pathRouters_(src, dst, path)) {
            routers = path.size();
            for (uint32_t r : path) {
                int lv = (r < routerLevel_.size()) ? routerLevel_[r] : -1;
                if (lv >= 0 && lv <= 6) stats_.level_packet_traversals[lv]++;
            }
            /* 1.12.18: each consecutive pair is one tree edge; it belongs to
             * the deeper router's level (that router's up-link). */
            uint32_t pktDies = 0;   // 1.12.18 (TSV layout): die boundaries this packet crossed
            /* (1.12.231): a replaced link counts as the link it was: its level's
             * link traversals, its own service, and its die boundary. */
            auto addSegs = [&](const std::vector<LinkSeg>* sv, int dir) {
                if (!sv) return;
                for (const auto& g : *sv) {
                    segCrossed++;
                    if (g.lv < 0 || g.lv > 6) continue;
                    stats_.level_link_flit_traversals[g.lv] += flits;
                    linkAttributed++;
                    if (g.bits > 0) {
                        if (segBusy_.size() < segCount_) segBusy_.resize(segCount_, 0);
                        segBusy_[g.slot] += segServiceCycles_(g.bits, ctrl);
                        if (dirFloor_()) dirAdd_(segDirBusy_[dir], g.slot, segServiceCycles_(g.bits, ctrl));   // (1.14.27)
                    }
                    if (g.lv == 3 && g.plv >= 4 && g.die > 0) {
                        stats_.level_tsv_die_crossings[3] += (uint64_t)g.die * flits;
                        pktDies += (uint32_t)g.die;
                    }
                }
            };
            addSegs(segsOf_(segOfEp_, src), 0);
            addSegs(segsOf_(segOfEp_, dst), 1);
            for (uint32_t ep : {src, dst}) {   // (1.12.232): the flits through each end's network interface
                const int el = (ep < epLevel_.size()) ? epLevel_[ep] : -1;
                if (el >= 0 && el <= 6) stats_.level_ni_flits[el] += flits;
            }
            for (size_t i = 0; i + 1 < path.size(); i++) {
                const uint32_t a = path[i], b = path[i + 1];
                const uint32_t child = (routerDepth_[a] > routerDepth_[b]) ? a : b;
                const uint32_t other = (child == a) ? b : a;
                addSegs(segsOf_(segOfRouter_, child), child == a ? 0 : 1);
                const int lv = (child < routerLevel_.size()) ? routerLevel_[child] : -1;
                if (lv < 0 || lv > 6) continue;
                stats_.level_link_flit_traversals[lv] += flits;
                linkAttributed++;
                if (child < routerUpBits_.size() && routerUpBits_[child] > 0) {   // (1.12.171): service on this up-link
                    if (edgeBusy_.size() < routerUpBits_.size()) edgeBusy_.resize(routerUpBits_.size(), 0);
                    edgeBusy_[child] += linkServiceCycles_(child, ctrl);
                    if (dirFloor_()) dirAdd_(edgeDirBusy_[child == a ? 0 : 1], child, linkServiceCycles_(child, ctrl));   // (1.14.27)
                    if (linkDirDbg_()) { auto& e = edgeDir_[child]; const int up = (child == a) ? 0 : 1; e.c[up] += linkServiceCycles_(child, ctrl); e.f[up] += flits; e.n[up]++; }   // debug only
                }
                /* an L3 router's up-link to the hub crosses its die index */
                const int plv = (other < routerLevel_.size()) ? routerLevel_[other] : -1;
                if (lv == 3 && plv >= 4 && child < routerStackDie_.size() && routerStackDie_[child] > 0) {
                    stats_.level_tsv_die_crossings[3] += (uint64_t)routerStackDie_[child] * flits;
                    pktDies += (uint32_t)routerStackDie_[child];
                }
            }
            if (!routerStackDie_.empty() || segDieKnown_) {
                stats_.stack_layout = true;
                stats_.tsv_dies_hist[pktDies < 64 ? pktDies : 64]++;
            }
        } else if (!cycleAccurate_ && !flatCount_ && msgWalk_(src, dst, flits, &routers, &walkLinks, &linkAttributed)) {
            walked = true;    // (1.12.234): priced at the tree levels it crosses; hops stays the latency input
        } else if (topology_ == NoCTopology::BUS || topology_ == NoCTopology::CROSSBAR) {
            routers = 1;      // one arbiter / one crossbar, hop count is 1
        } else {
            routers = (uint64_t)hops + 1;
        }
        stats_.total_hops += hops;
        stats_.total_flits += flits;
        stats_.total_router_traversals += routers * flits;
        if (ctrl) stats_.control_packets++; else stats_.data_packets++;
        stats_.buffer_reads += routers * flits;
        stats_.buffer_writes += routers * flits;
        stats_.crossbar_traversals += routers * flits;
        stats_.arbiter_events += routers;          // one allocation per packet per router
        /* (1.12.231): the links counted are the tree's: a link built for nodes that
         * are not routers counts each link it replaced */
        const uint64_t treeLinks = (walked ? walkLinks : (uint64_t)hops) + segCrossed;
        stats_.link_traversals += treeLinks * flits;
        // 1.12.18: what no level took (or the reverse), so the sum can be checked
        if (treeLinks >= linkAttributed)
            stats_.link_traversals_unattributed += (treeLinks - linkAttributed) * flits;
        else
            stats_.link_traversals_overattributed += (linkAttributed - treeLinks) * flits;
    }

#ifdef HAVE_GARNET
    /* 1.11.92 (F4): fold each router's cumulative counters into its ROI
     * total. Caller holds garnetLock_. A counter that went DOWN was reset
     * underneath us: count from zero. */
    static void harvestOne_(double now, double& seen, uint64_t& tot) {
        double d = now - seen;
        if (d < 0.0) d = now;
        tot += (uint64_t)(d + 0.5);
        seen = now;
    }
    void harvestRouterCountersLocked_() {
        if (!garnetInitialized_ || !garnetNet_) return;
        const int n = garnetNet_->getNumRouters();
        if ((int)rtrXbarSeen_.size() != n) {
            rtrXbarSeen_.assign(n, 0.0); rtrBufRdSeen_.assign(n, 0.0);
            rtrBufWrSeen_.assign(n, 0.0);
            rtrXbarTot_.assign(n, 0); rtrBufRdTot_.assign(n, 0);
            rtrBufWrTot_.assign(n, 0);
        }
        for (int i = 0; i < n; i++) {
            gem5::ruby::garnet::Router* r = garnetNet_->getRouterAt(i);
            if (!r) continue;
            harvestOne_(r->getCrossbarActivityCount(), rtrXbarSeen_[i], rtrXbarTot_[i]);
            harvestOne_(r->getBufferReadCount(),  rtrBufRdSeen_[i], rtrBufRdTot_[i]);
            harvestOne_(r->getBufferWriteCount(), rtrBufWrSeen_[i], rtrBufWrTot_[i]);
            if ((int)rtrPorts_.size() != n) rtrPorts_.assign(n, 0);   // (1.12.232)
            rtrPorts_[i] = ((size_t)i < rtrPortsPriced_.size() && rtrPortsPriced_[i] > 0)   // (1.12.262): the priced count when the writer gives it
                         ? rtrPortsPriced_[i] : (uint32_t)r->get_num_inports();
        }
    }
    /* 1.11.94: the routers' cumulative crossbar activity
     * (flits switched), summed -- the counter harvestRouterCountersLocked_
     * folds into rtrXbarTot_. Read-only. */
    double sumRouterXbar_() const {
        if (!garnetInitialized_ || !garnetNet_) return 0.0;
        double s = 0.0;
        const int n = garnetNet_->getNumRouters();
        for (int i = 0; i < n; i++) {
            gem5::ruby::garnet::Router* r = garnetNet_->getRouterAt(i);
            if (r) s += r->getCrossbarActivityCount();
        }
        return s;
    }
    void resnapRouterCountersLocked_() {
        if (!garnetInitialized_ || !garnetNet_) return;
        const int n = garnetNet_->getNumRouters();
        if ((int)rtrXbarSeen_.size() != n) return;
        for (int i = 0; i < n; i++) {
            gem5::ruby::garnet::Router* r = garnetNet_->getRouterAt(i);
            if (!r) continue;
            rtrXbarSeen_[i]  = r->getCrossbarActivityCount();
            rtrBufRdSeen_[i] = r->getBufferReadCount();
            rtrBufWrSeen_[i] = r->getBufferWriteCount();
        }
    }
#endif

    // -- Topology-specific hop count functions ----------------

    uint32_t getHopCount(uint32_t src, uint32_t dst) const {
        if (src == dst) return 0;
        switch (topology_) {
            case NoCTopology::MESH_2D:  return getMeshHops(src, dst);
            case NoCTopology::TORUS_2D: return getTorusHops(src, dst);
            case NoCTopology::RING:     return getRingHops(src, dst);
            case NoCTopology::CROSSBAR: return 1;
            case NoCTopology::FAT_TREE: return getFatTreeHops(src, dst);
            case NoCTopology::BUS:      return 1;
            case NoCTopology::H_TREE:   return getHTreeHops(src, dst);
            case NoCTopology::CUSTOM:   return getCustomHops(src, dst);
        }
        return getMeshHops(src, dst);  // fallback
    }

    // Manhattan distance in mesh
    uint32_t getMeshHops(uint32_t src, uint32_t dst) const {
        if (numCols_ == 0) return 1;
        uint32_t srcRow = src / numCols_, srcCol = src % numCols_;
        uint32_t dstRow = dst / numCols_, dstCol = dst % numCols_;
        uint32_t rowDist = (srcRow > dstRow) ? (srcRow - dstRow) : (dstRow - srcRow);
        uint32_t colDist = (srcCol > dstCol) ? (srcCol - dstCol) : (dstCol - srcCol);
        return rowDist + colDist;
    }

    // Wrapped Manhattan for torus: min(d, N-d) per dimension
    uint32_t getTorusHops(uint32_t src, uint32_t dst) const {
        if (numCols_ == 0 || numRows_ == 0) return 1;
        uint32_t srcRow = src / numCols_, srcCol = src % numCols_;
        uint32_t dstRow = dst / numCols_, dstCol = dst % numCols_;

        uint32_t dx = (srcCol > dstCol) ? (srcCol - dstCol) : (dstCol - srcCol);
        uint32_t dy = (srcRow > dstRow) ? (srcRow - dstRow) : (dstRow - srcRow);

        dx = std::min(dx, numCols_ - dx);
        dy = std::min(dy, numRows_ - dy);
        return dx + dy;
    }

    // Ring: bidirectional = min(|s-d|, N-|s-d|); unidirectional = (dst-src+N)%N
    uint32_t getRingHops(uint32_t src, uint32_t dst) const {
        uint32_t N = numNodes_;
        if (N == 0) return 1;
        if (ringUnidirectional_) {
            return (dst - src + N) % N;
        }
        uint32_t d = (src > dst) ? (src - dst) : (dst - src);
        return std::min(d, N - d);
    }

    // Fat tree: 2 * level_of_LCA(src, dst)
    uint32_t getFatTreeHops(uint32_t src, uint32_t dst) const {
        uint32_t arity = 2;
        uint32_t s = src, d = dst;
        uint32_t level = 0;
        while (s != d) {
            s /= arity;
            d /= arity;
            level++;
        }
        return 2 * level;
    }

    // H-tree: LCA-based hop count in a binary tree.
    // Endpoints are distributed round-robin across leaf routers.
    // Hops = depth(srcLeaf) + depth(dstLeaf) - 2*depth(LCA).
    uint32_t getHTreeHops(uint32_t src, uint32_t dst) const {
        if (src == dst) return 0;
        // Compute tree depth (same formula as TopologyBuilders::buildHTree)
        uint32_t levels = 1, cap = 2;
        while (cap < numNodes_) { cap *= 2; levels++; }
        uint32_t num_leaves = (1u << (levels - 1));
        // Map endpoints to leaf indices (round-robin)
        uint32_t srcLeaf = src % num_leaves;
        uint32_t dstLeaf = dst % num_leaves;
        if (srcLeaf == dstLeaf) return 0;  // same leaf router
        // Walk up from both leaves to their LCA in the binary tree
        uint32_t a = srcLeaf + num_leaves;  // 1-indexed leaf position
        uint32_t b = dstLeaf + num_leaves;
        uint32_t hops = 0;
        while (a != b) {
            if (a > b) { a >>= 1; hops++; }
            else       { b >>= 1; hops++; }
        }
        return hops;
    }

    // Custom: BFS shortest path on adjacency list
    uint32_t getCustomHops(uint32_t src, uint32_t dst) const {
        /* 1.9.36: src and dst arrive as ENDPOINT ids, but customAdj_ is indexed
         * by ROUTER id and holds only router-to-router links. Translating was
         * impossible until now because the topology parser discarded the "ext"
         * lines that carry the attachment; it keeps them as epToRouter_.
         *
         * The absence of that translation was not caught by the bounds guard
         * below, and could not have been: in the sparse tree the endpoints are
         * FEWER than the routers (for the swept 16-PE HBM3 case, 49 against
         * 51), so every endpoint id satisfies "< customAdj_.size()" and the
         * search ran happily between two unrelated routers, returning a
         * plausible wrong hop count rather than falling back. Hop counts feed
         * the interconnect power model, so the error was silent in exactly the
         * way the rest of this release train has been. */
        uint32_t s = (src < epToRouter_.size() && epToRouter_[src] != UINT32_MAX)
                   ? epToRouter_[src] : src;
        uint32_t d = (dst < epToRouter_.size() && epToRouter_[dst] != UINT32_MAX)
                   ? epToRouter_[dst] : dst;
        src = s; dst = d;
        if (customAdj_.empty() || src >= customAdj_.size() || dst >= customAdj_.size()) {
            return 1;  // fallback
        }

        // BFS
        std::vector<int> dist(customAdj_.size(), -1);
        std::queue<uint32_t> q;
        dist[src] = 0;
        q.push(src);
        while (!q.empty()) {
            uint32_t u = q.front(); q.pop();
            if (u == dst) return static_cast<uint32_t>(dist[u]);
            for (uint32_t v : customAdj_[u]) {
                if (dist[v] == -1) {
                    dist[v] = dist[u] + 1;
                    q.push(v);
                }
            }
        }
        return customRouterCount_;  // unreachable -> worst case
    }

    // -- Parse custom topology file ---------------------------

    /* (1.14.27): a link's rate exists in the detailed network only; the analytical one must not drop it silently */
    void refuseRateWithoutGarnet_(const std::string& line) const {
        if (cycleAccurate_ || line.find(" rate ") == std::string::npos) return;
        fprintf(stderr, "[GarnetNetwork] FATAL: topology file %s: '%s': a link's rate needs the detailed network\n", customTopoFile_.c_str(), line.c_str());
        exit(2);
    }

    void parseCustomTopologyFile() {
        std::ifstream infile(customTopoFile_);
        if (!infile.is_open()) {
            warn("[GarnetNetwork] Cannot open topology file: %s", customTopoFile_.c_str());
            return;
        }

        std::string line;
        while (std::getline(infile, line)) {
            auto hash = line.find('#');
            if (hash != std::string::npos) line = line.substr(0, hash);

            std::istringstream iss(line);
            std::string token;
            if (!(iss >> token)) continue;

            if (token == "routers") {
                iss >> customRouterCount_;
                customAdj_.resize(customRouterCount_);
                stats_.num_routers = customRouterCount_;
            } else if (token == "endpoints") {
                uint32_t ep;
                iss >> ep;
                numNodes_ = ep;
            } else if (token == "int") {
                uint32_t s, d;
                iss >> s >> d;
                if (s < customAdj_.size() && d < customAdj_.size()) {
                    customAdj_[s].push_back(d);
                }
                refuseRateWithoutGarnet_(line);
            } else if (token == "ext") {
                /* 1.9.36: endpoint-to-router attachment, "ext <endpoint>
                 * <router> <lat> <width>". These lines were READ AND DISCARDED,
                 * so no endpoint->router mapping existed and getCustomHops()
                 * below indexed endpoint ids straight into the ROUTER adjacency
                 * -- see the note there. */
                uint32_t ep, rt;
                iss >> ep >> rt;
                if (epToRouter_.size() <= ep) epToRouter_.resize(ep + 1, UINT32_MAX);
                epToRouter_[ep] = rt;
                /* 1.11.92 (F2): the port width Garnet flitises at (0 = the
                 * global flit width, as in TopologyBuilders::buildFromFile). */
                long lat; uint32_t w = 0;
                if (iss >> lat) { if (!(iss >> w)) w = 0; }
                refuseRateWithoutGarnet_(line);
                if (epWidth_.size() <= ep) epWidth_.resize(ep + 1, 0);
                epWidth_[ep] = w;
            } else if (token == "rlinkw") {
                uint32_t r = 0; double bits = 0;
                iss >> r >> bits;
                if (routerUpBits_.size() <= r) routerUpBits_.resize(r + 1, 0);
                routerUpBits_[r] = bits;
                if (bits != std::floor(bits)) svcUnit_ = 1024;
            } else if (token == "rdie") {
                /* 1.12.18 (TSV layout): "rdie <router> <core die>", the stack
                 * die main.cpp placed a chip-slot router on. */
                uint32_t r; int d = -1;
                iss >> r >> d;
                if (routerStackDie_.size() <= r) routerStackDie_.resize(r + 1, -1);
                routerStackDie_[r] = d;
            } else if (token == "rlevel") {
                // 1.11.92 (F4): "rlevel <router> <level> <branch 1|0>"
                uint32_t r; int lv = -1, br = 0;
                iss >> r >> lv >> br;
                if (routerLevel_.size() <= r) {
                    routerLevel_.resize(r + 1, -1);
                    routerBranch_.resize(r + 1, 0);
                }
                routerLevel_[r] = lv;
                routerBranch_[r] = (uint8_t)(br ? 1 : 0);
            } else if (token == "rports") {   // (1.12.262): "rports <router> <ports>", the port count it is priced at
                uint32_t r = 0, pp = 0;
                if (iss >> r >> pp) {
                    if (rtrPortsPriced_.size() <= r) rtrPortsPriced_.resize(r + 1, 0);
                    rtrPortsPriced_[r] = pp;
                }
            } else if (token == "elevel") {   // (1.12.232): "elevel <endpoint> <level>"
                uint32_t e = 0; int lv = -1;
                if (iss >> e >> lv) {
                    if (epLevel_.size() <= e) epLevel_.resize(e + 1, -1);
                    epLevel_[e] = lv;
                }
            } else if (token == "lseg") {
                /* (1.12.231): "lseg r|e <id> <level> <bits> <die> <parent level>",
                 * one link a node built as part of a link replaced. */
                std::string kind; uint32_t id = 0; LinkSeg g{ -1, 0, 0, -1, 0 };
                if (iss >> kind >> id >> g.lv >> g.bits >> g.die >> g.plv && (kind == "r" || kind == "e")) {
                    g.slot = segCount_++;
                    if (g.bits != std::floor(g.bits)) svcUnit_ = 1024;
                    auto& v = (kind == "r") ? segOfRouter_ : segOfEp_;
                    if (v.size() <= id) v.resize(id + 1);
                    v[id].push_back(g);
                    if (g.die > 0) segDieKnown_ = true;
                    segBusy_.resize(segCount_, 0);
                }
            }
        }

        /* 1.11.92 (F2/F4): the rooted-tree view for the per-packet path walk.
         * Same test as TopologyBuilders::buildFromFile's tree detection: every
         * router reachable from ROOT (0) and exactly routers-1 undirected
         * edges (each "int" line is one direction). */
        const size_t R = customAdj_.size();
        routerParent_.assign(R, -1);
        routerDepth_.assign(R, -1);
        customIsTree_ = false;
        if (R > 0) {
            size_t directed = 0;
            for (const auto& v : customAdj_) directed += v.size();
            std::vector<uint32_t> q; q.push_back(0);
            routerDepth_[0] = 0;
            size_t head = 0, visited = 1;
            while (head < q.size()) {
                uint32_t u = q[head++];
                for (uint32_t v : customAdj_[u]) {
                    if (routerDepth_[v] != -1) continue;
                    routerDepth_[v] = routerDepth_[u] + 1;
                    routerParent_[v] = (int)u;
                    visited++;
                    q.push_back(v);
                }
            }
            customIsTree_ = (visited == R) && (directed == (R - 1) * 2);
        }
    }

    // -- M/D/1 queuing contention model -----------------------

    double estimateUtilization() const {
        // rho = (total_packets x avg_hops) / (num_links x total_cycles)
        if (stats_.total_cycles == 0 || stats_.num_routers == 0) {
            // Before any cycles are recorded, estimate based on packet count
            // Use a conservative model: scale utilization with packet rate
            double pkt_rate = static_cast<double>(stats_.total_packets);
            double capacity = static_cast<double>(stats_.num_routers * 4);  // ~4 links per router
            if (capacity == 0) return 0.0;
            double rho = pkt_rate / (capacity * 1000.0);  // normalize
            return std::min(rho, 0.95);  // cap below 1 for stability
        }

        double avg_hops = (stats_.total_packets > 0) ?
            static_cast<double>(stats_.total_hops) / stats_.total_packets : 1.0;
        double num_links = stats_.num_routers * 4.0;  // approximate
        double rho = (stats_.total_packets * avg_hops) /
                     (num_links * stats_.total_cycles);
        return std::min(rho, 0.95);
    }

    // -- The built die tree of an analytical run ----------------

    struct TripEdge { uint32_t to, lat; double bits; };
    struct TripTree {
        std::vector<uint32_t> epRouter, epLat;           // each end's router and its link's cycles
        std::vector<double> epBits;                      // and the bits it moves per cycle
        std::vector<std::vector<TripEdge>> adj;          // router-to-router links
        std::vector<int> level; std::map<int, uint32_t> stage;   // a router's level; cycles of a router at a level (absent: 1)
        uint64_t num = 0, den = 1;                       // tree clock / device clock, in kHz
    } trip_;
    mutable std::unique_ptr<std::atomic<uint32_t>[]> tripMemo_;   // per ends' pair and message class: tripOneWay_ + 1; 0 = not asked yet

    /* One way of a message (bits = 0: a cache line) from src to dst on an idle tree, in device cycles: 2 cycles at the two ends, every link and
     * router on the way, and the message's flits over the narrowest link; counted in the tree's clock and rounded up. This is
     * what the detailed network measures. 0 = not known (the caller keeps its own price). */
    uint32_t tripOneWay_(uint32_t src, uint32_t dst, uint32_t bits = 0) const {
        const TripTree& t = trip_;
        if (t.num == 0 || src >= t.epRouter.size() || dst >= t.epRouter.size()) return 0;
        const uint32_t a = t.epRouter[src], b = t.epRouter[dst];
        if (a >= t.adj.size() || b >= t.adj.size()) return 0;
        std::vector<int> from(t.adj.size(), -1); std::vector<const TripEdge*> by(t.adj.size(), nullptr);
        std::vector<uint32_t> q{a}; from[a] = (int)a;
        for (size_t i = 0; i < q.size() && from[b] < 0; i++)
            for (const TripEdge& e : t.adj[q[i]]) if (from[e.to] < 0) { from[e.to] = (int)q[i]; by[e.to] = &e; q.push_back(e.to); }
        if (from[b] < 0) return 0;
        double narrow = std::min(t.epBits[src], t.epBits[dst]);
        uint64_t c = injectionLatency_ + (uint64_t)t.epLat[src] + t.epLat[dst];
        for (uint32_t r = b;; r = (uint32_t)from[r]) {
            auto s = t.stage.find(t.level[r]); c += s != t.stage.end() ? s->second : 1u;
            if (r == a) break;
            c += by[r]->lat; narrow = std::min(narrow, by[r]->bits);
        }
        c += (uint64_t)std::ceil((bits ? bits : stats_.data_msg_bits) / narrow - 1e-9);
        return (uint32_t)((c * t.den + t.num - 1) / t.num);
    }

public:
    /* One way of an access's message between two ends of the built tree (ctrl: the short message of the pair). 0 = not known. */
    uint32_t tripMessage(uint32_t src, uint32_t dst, bool ctrl) const {
        const size_t ends = trip_.epRouter.size();
        if (trip_.num == 0 || src >= ends || dst >= ends) return 0;
        const uint32_t bits = ctrl ? stats_.control_msg_bits : stats_.data_msg_bits;
        if (!tripMemo_) return tripOneWay_(src, dst, bits);
        std::atomic<uint32_t>& m = tripMemo_[2 * ((size_t)src * ends + dst) + (ctrl ? 1 : 0)];
        uint32_t v = m.load(std::memory_order_relaxed);
        if (v == 0) { v = tripOneWay_(src, dst, bits) + 1; m.store(v, std::memory_order_relaxed); }
        return v - 1;
    }

    void loadTripTree(const char* path, uint64_t treeKHz, uint64_t devKHz) {
        std::ifstream f(path);
        if (!f.is_open() || treeKHz == 0 || devKHz == 0) { warn("[GarnetNetwork] cannot read the die tree %s: cache trips are priced on a binary tree", path); return; }
        TripTree t; std::string line; bool bad = false;
        auto width = [this, &line](uint32_t w) {   // the bits a link moves per cycle: its rate, or its width
            const size_t k = line.find(" rate "); const double r = k == std::string::npos ? 0.0 : std::atof(line.c_str() + k + 6);
            return r > 0.0 ? r : (double)(w > 0 ? w : flitSizeBits_); };
        while (std::getline(f, line)) {
            std::istringstream is(line.substr(0, line.find('#'))); std::string k; if (!(is >> k)) continue;
            if (k == "routers") { size_t n = 0; is >> n; t.adj.resize(n); t.level.resize(n, -1); }
            else if (k == "endpoints") { size_t n = 0; is >> n; t.epRouter.resize(n, UINT32_MAX); t.epLat.resize(n, 1); t.epBits.resize(n, flitSizeBits_); }
            else if (k == "ext") { uint32_t e, r; long lat = -1; uint32_t w = 0;
                if (!(is >> e >> r) || e >= t.epRouter.size() || r >= t.adj.size()) { bad = true; break; }
                if (is >> lat) { if (!(is >> w)) w = 0; }
                t.epRouter[e] = r; t.epLat[e] = lat >= 0 ? (uint32_t)lat : linkLatency_; t.epBits[e] = width(w); }
            else if (k == "int") { uint32_t s, d, weight; long lat = -1; uint32_t w = 0;
                if (!(is >> s >> d >> weight) || s >= t.adj.size() || d >= t.adj.size()) { bad = true; break; }
                if (is >> lat) { if (!(is >> w)) w = 0; }
                t.adj[s].push_back(TripEdge{ d, lat >= 0 ? (uint32_t)lat : linkLatency_, width(w) }); }
            else if (k == "rlevel") { uint32_t r; int lv; if ((is >> r >> lv) && r < t.level.size()) t.level[r] = lv; }
            else if (k == "pipe") { int lv; uint32_t c; if (is >> lv >> c) t.stage[lv] = c; }
        }
        if (bad || t.adj.empty() || t.epRouter.empty()) { warn("[GarnetNetwork] the die tree %s cannot be read: cache trips are priced on a binary tree", path); return; }
        t.num = treeKHz; t.den = devKHz; trip_ = std::move(t);
        const size_t ends = trip_.epRouter.size();
        tripMemo_.reset(ends <= 2048 ? new std::atomic<uint32_t>[2 * ends * ends]() : nullptr);
        info("[GarnetNetwork] %s: priced on the built die tree (%zu routers, %zu ends, %.2f MHz)", cycleAccurate_ ? "pairs not measured yet" : "cache trips", trip_.adj.size(), trip_.epRouter.size(), treeKHz / 1000.0);
    }
private:

    /* One way of a message over `hops` of an idle flat fabric (see getAnalyticalLatency). */
    uint32_t flatOneWay_(uint32_t src, uint32_t hops, bool ctrl) const {
        const uint32_t held = topology_ == NoCTopology::FAT_TREE ? 2u
                            : (topology_ == NoCTopology::CROSSBAR || topology_ == NoCTopology::BUS) ? 1u : 0u;
        const uint32_t between = hops > held ? hops - held : 0u;   // links between routers
        return injectionLatency_ + (between + 1) * routerLatency_ + (between + 2) * linkLatency_ + flitsFor_(src, ctrl);
    }

public:
    /* One way of an access's message between two nodes of an analytical run's flat fabric, idle. 0 = not a flat fabric, or the same node. */
    uint32_t flatMessage(uint32_t src, uint32_t dst, bool ctrl) const {
        if (cycleAccurate_ || !isFlatTopology() || src == dst || src >= numNodes_ || dst >= numNodes_) return 0;
        return flatOneWay_(src, getHopCount(src, dst), ctrl);
    }
    /* The same way for a detailed run's access that has no measurement yet. 0 = not a flat fabric, or the same node. */
    uint32_t flatIdle(uint32_t src, uint32_t dst, bool ctrl) const {
        if (!isFlatTopology() || src == dst || src >= numNodes_ || dst >= numNodes_) return 0;
        return flatOneWay_(src, getHopCount(src, dst), ctrl);
    }
    /* The two messages of such an access, counted on the fabric's routers and links (the power model then prices that fabric, as in a detailed run). */
    bool countFlatAccess(uint32_t a, uint32_t b, bool wr) {
        if (cycleAccurate_ || !isFlatTopology() || a == b || a >= numNodes_ || b >= numNodes_) return false;
        futex_lock(&garnetLock_);
        flatCount_ = true;
        stats_.total_packets += 2;
        countPacket_(a, b, getHopCount(a, b), !wr);
        countPacket_(b, a, getHopCount(b, a), wr);
        flatCount_ = false;
        futex_unlock(&garnetLock_);
        return true;
    }
private:
    bool flatCount_ = false;   // countFlatAccess is counting: no tree walk for its messages

    // -- Simple model latency (hop count + M/D/1 queuing) -----

    uint32_t getAnalyticalLatency(uint32_t src, uint32_t dst, bool count = true, bool ctrl = false) {
        if (src == dst) return 0;

        uint32_t hops = getHopCount(src, dst);

        // Base latency: injection + hops * (router + link) + ejection
        uint32_t baseLat = injectionLatency_ +
                           hops * (routerLatency_ + linkLatency_) +
                           injectionLatency_;
        /* An analytical run prices an idle network as the detailed one measures it: 2 cycles at the two ends, one router more
         * than links between routers, one link more at each end, and the packet's flits one after another. The hop count of
         * CROSSBAR and BUS holds one of these links already, FAT_TREE's both. The die tree (H_TREE, CUSTOM) keeps the line above,
         * and so does a detailed run (after a time-out, and for a receiving rank in process mode). */
        if (!cycleAccurate_ && topology_ != NoCTopology::H_TREE && topology_ != NoCTopology::CUSTOM) {
            baseLat = flatOneWay_(src, hops, ctrl);
        }

        if (!cycleAccurate_) { const uint32_t w = tripOneWay_(src, dst, ctrl ? stats_.control_msg_bits : 0); if (w > 0) baseLat = w; }   // the built die tree

        // M/D/1 queuing: W_q = rho / (2u(1-rho))
        double rho = estimateUtilization();
        double contention = 0.0;
        if (rho > 0.0 && rho < 1.0) {
            contention = rho / (2.0 * (1.0 - rho));
        }
        uint32_t contentionCycles = static_cast<uint32_t>(baseLat * contention);

        uint32_t latency = baseLat + contentionCycles;

        // Update stats (1.11.92 F2: true flits and router traversals).
        // 1.11.94 (htree-9): an uncounted probe skips them.
        if (count) {
            stats_.total_latency += latency;
            countPacket_(src, dst, hops, false);
        }

        return latency;
    }

    // -- Cycle-accurate latency (Garnet bridge) -------------

    uint32_t getCycleAccurateLatency(uint32_t src, uint32_t dst, bool count = true, bool ctrl = false) {
#ifdef HAVE_GARNET
        if (!garnetInitialized_) {
            initGarnetNetwork();
        }

        if (src == dst) return 0;
        if (src >= numNodes_ || dst >= numNodes_) {
            return getAnalyticalLatency(src, dst, count, ctrl);
        }

        // Full network reset before each packet injection.
        // This clears all VC states, credits, buffers, Consumer schedules,
        // and the EventQueue.  Ensures a pristine network for each query.
        resetGarnetState();

        uint64_t injectTime = 0;
        gem5::curTickRef() = injectTime;

        // Create a data message from src to dst
        auto msg = std::make_shared<gem5::ruby::SimpleMessage>(
            static_cast<uint32_t>(src),
            static_cast<uint32_t>(dst),
            ctrl ? gem5::ruby::MessageSizeType::Control : gem5::ruby::MessageSizeType::Data,
            injectTime);

        // Inject into source node's toNet queue (vnet 0, 1 cycle delay)
        toNetBufs_[src][0]->enqueue(msg, injectTime, uint64_t(1));

        // Process events until message arrives at destination
        uint64_t maxTime = injectTime + devToFab_(100000);  // Safety: 100k device cycles max
        while (gem5::curTickRef() < maxTime) {
            if (fromNetBufs_[dst][0]->isReady(gem5::curTickRef())) {
                break;
            }
            if (!gem5::EventQueue::instance().processOneEvent()) {
                gem5::curTickRef()++;
            }
        }

        uint32_t latCycles;
        if (fromNetBufs_[dst][0]->isReady(gem5::curTickRef())) {
            fromNetBufs_[dst][0]->dequeue(gem5::curTickRef());
            latCycles = static_cast<uint32_t>(fabToDev_(gem5::curTickRef() - injectTime));   // (1.12.236): device cycles
        } else {
            warn("[GarnetNetwork] Drain timeout src=%d dst=%d",
                 src, dst);
            latCycles = getAnalyticalLatency(src, dst, count, ctrl);
        }

        // Update stats (1.11.92 F2: true flits and router traversals).
        // 1.11.94 (htree-9): an uncounted probe skips them.
        if (count) {
            uint32_t hops = getHopCount(src, dst);
            stats_.total_latency += latCycles;
            countPacket_(src, dst, hops, false);
        }

        return latCycles;
#else
        return getAnalyticalLatency(src, dst, count, ctrl);
#endif
    }

#ifdef HAVE_GARNET
    // -- Garnet initialization --------------------------------

    uint32_t mapRoutingAlgorithm(NoCRouting r) const {
        switch (r) {
            case NoCRouting::TABLE:    return 0;  // TABLE_
            case NoCRouting::XY:       return 1;  // XY_
            case NoCRouting::CUSTOM:   return 2;  // CUSTOM_
            case NoCRouting::DOR:      return 3;  // DOR_
            case NoCRouting::SHORTEST: return 4;  // SHORTEST_
            case NoCRouting::DIRECT:   return 5;  // DIRECT_
            case NoCRouting::NCA:      return 6;  // NCA_
        }
        return 0;  // TABLE_ fallback
    }

    void initGarnetNetwork() {
        namespace g = gem5;
        namespace gr = gem5::ruby;
        namespace gg = gem5::ruby::garnet;

        info("[GarnetNetwork] Initializing Garnet detailed network...");

        // Reset global tick and clear EventQueue.
        // Previous Garnet instances (e.g. H-tree DRAM hierarchy networks)
        // may have left stale events in the shared singleton EventQueue.
        g::setCurTick(0);
        g::EventQueue::instance().clear();
        garnetTick_ = 0;
        g::EventQueue::instance().clear();

        // Create RubySystem
        gr::RubySystem::Params rsp;
        rsp.name = "ruby_system";
        rubySys_ = new gr::RubySystem(rsp);

        // Build topology
        uint32_t vnet_count = 3;
        g::Cycles linkLat(linkLatency_);
        g::Cycles routerLat(routerLatency_);
        {   /* (1.12.233): the depth policy for this build (see TopologyBuilders::DepthPolicy); the floor is the network's
             * depth set below: a VC holds one data packet */
            gg::TopologyBuilders::DepthPolicy dp;
            const uint32_t edb = dataMsgBits_ > 0 ? dataMsgBits_ : 576;
            const uint32_t df = std::max(1u, (edb + flitSizeBits_ - 1) / flitSizeBits_);
            dp.rtt = buffersRtt_;
            dp.fixed = policySet_ && !buffersRtt_;   // an explicit depth: every buffer takes it
            dp.floor = df;   // the round trip is never below one data packet
            dp.packet = df;
            dp.data_bits = edb;
            dp.cfg_buffers_per_vc = buffersRtt_ ? std::max(df, 1u)
                                                : (policySet_ ? std::max(buffersPerVc_, 1u)
                                                              : std::max(buffersPerVc_, std::max(df, 1u)));
            dp.stages = routerLat;
            for (int l = 0; l < 7; l++) { dp.level_in[l] = levelInDepth_[l]; dp.level_out[l] = levelOutDepth_[l]; }
            gg::TopologyBuilders::setDepthPolicy(dp);
        }

        gg::TopologyResult result;
        switch (topology_) {
            case NoCTopology::MESH_2D:
                result = gg::TopologyBuilders::buildMesh(
                    numRows_, numCols_, numNodes_,
                    vcsPerVnet_, vnet_count, linkLat, routerLat, flitSizeBits_);
                break;
            case NoCTopology::TORUS_2D:
                result = gg::TopologyBuilders::buildTorus(
                    numRows_, numCols_, numNodes_,
                    vcsPerVnet_, vnet_count, linkLat, routerLat, flitSizeBits_);
                break;
            case NoCTopology::RING:
                result = gg::TopologyBuilders::buildRing(
                    numNodes_, numNodes_,
                    vcsPerVnet_, vnet_count, linkLat, routerLat, flitSizeBits_,
                    ringUnidirectional_);
                break;
            case NoCTopology::CROSSBAR:
                result = gg::TopologyBuilders::buildCrossbar(
                    numNodes_,
                    vcsPerVnet_, vnet_count, linkLat, routerLat, flitSizeBits_);
                break;
            case NoCTopology::FAT_TREE:
                result = gg::TopologyBuilders::buildFatTree(
                    numNodes_, 2,
                    vcsPerVnet_, vnet_count, linkLat, routerLat, flitSizeBits_);
                break;
            case NoCTopology::BUS:
                result = gg::TopologyBuilders::buildBus(
                    numNodes_,
                    vcsPerVnet_, vnet_count, linkLat, routerLat, flitSizeBits_);
                break;
            case NoCTopology::H_TREE:
                result = gg::TopologyBuilders::buildHTree(
                    numNodes_,
                    vcsPerVnet_, vnet_count, linkLat, routerLat, flitSizeBits_);
                break;
            case NoCTopology::CUSTOM:
                if (!customTopoFile_.empty()) {
                    try {
                        result = gg::TopologyBuilders::buildFromFile(
                            customTopoFile_,
                            vcsPerVnet_, vnet_count, linkLat, routerLat, flitSizeBits_);
                    } catch (const std::exception& e) {   // (1.14.27): a refusal, not an abort
                        fprintf(stderr, "[GarnetNetwork] FATAL: %s\n", e.what());
                        exit(2);
                    }
                    inDepth_ = result.in_depth;   // (1.12.233): the buffers as sized (priced below, after the floor is known)
                } else {
                    warn("[GarnetNetwork] CUSTOM topology requires topology_file; "
                         "falling back to MESH_2D");
                    result = gg::TopologyBuilders::buildMesh(
                        numRows_, numCols_, numNodes_,
                        vcsPerVnet_, vnet_count, linkLat, routerLat, flitSizeBits_);
                }
                break;
        }

        {   // (1.12.233): what the build sized, then clear the policy so no other network inherits it
            uint64_t n = 0, sum = 0;
            gg::TopologyBuilders::sizedInputs(n, sum);
            meanVcDepth_ = n ? (double)sum / (double)n : -1;
            gg::TopologyBuilders::setDepthPolicy(gg::TopologyBuilders::DepthPolicy());
        }

        // Create MessageBuffers for each node/vnet
        toNetBufs_.resize(numNodes_);
        fromNetBufs_.resize(numNodes_);
        for (uint32_t i = 0; i < numNodes_; i++) {
            toNetBufs_[i].resize(vnet_count);
            fromNetBufs_[i].resize(vnet_count);
            for (uint32_t v = 0; v < vnet_count; v++) {
                gr::MessageBuffer::Params mbp;
                mbp.name = "toNet_" + std::to_string(i) + "_v" + std::to_string(v);
                auto* toNet = new gr::MessageBuffer(mbp);
                toNet->setVnet(v);
                toNetBufs_[i][v] = toNet;
                allMsgBufs_.push_back(toNet);

                gr::MessageBuffer::Params mbp2;
                mbp2.name = "fromNet_" + std::to_string(i) + "_v" + std::to_string(v);
                auto* fromNet = new gr::MessageBuffer(mbp2);
                fromNet->setVnet(v);
                fromNetBufs_[i][v] = fromNet;
                allMsgBufs_.push_back(fromNet);
            }
        }

        // Populate GarnetNetworkParams
        gr::GarnetNetworkParams gnp;
        gnp.name = "garnet_net";
        gnp.num_nodes = numNodes_;
        gnp.vnet_type_names = {"request", "response", "data"};
        gnp.topology = result.topology;
        gnp.ruby_system = rubySys_;

        if (topology_ == NoCTopology::MESH_2D || topology_ == NoCTopology::TORUS_2D) {
            gnp.num_rows = numRows_;
            gnp.num_cols = numCols_;
        } else {
            gnp.num_rows = 0;
            gnp.num_cols = 0;
        }

        cutFlitBits_ = result.flit_bits;
        gnp.vcs_per_vnet = vcsPerVnet_;
        // VC buffers must hold at least one full packet
        uint32_t effectiveDataBits = dataMsgBits_ > 0 ? dataMsgBits_ : 576;
        uint32_t dataFlits = (effectiveDataBits + flitSizeBits_ - 1) / flitSizeBits_;
        uint32_t minBuf = std::max(buffersPerVc_, std::max(dataFlits, 1u));
        /* (1.12.233): with sized buffers no depth was configured: the base is one data packet, and every link's
         * buffer is raised to its round trip. A configured depth is used as given (wormhole flow control needs no
         * whole packet per VC). */
        if (buffersRtt_) minBuf = std::max(dataFlits, 1u);
        else if (policySet_) minBuf = std::max(buffersPerVc_, 1u);
        gnp.buffers_per_data_vc = result.bus_path_mode ? std::max(minBuf, dataFlits) : minBuf;
        gnp.buffers_per_ctrl_vc = result.bus_path_mode ? std::max(minBuf, dataFlits) : minBuf;
        if (!inDepth_.empty()) {   // (1.12.233): each input buffer as built -- its round trip, never below this floor
            double sum[7] = {0}; uint64_t n[7] = {0};
            for (size_t r = 0; r < inDepth_.size(); r++) {
                const int lv = (r < routerLevel_.size()) ? routerLevel_[r] : -1;
                if (lv < 0 || lv > 6) continue;
                for (uint32_t d : inDepth_[r]) { sum[lv] += d; n[lv]++; }   // (1.12.233): floored (or explicit) by the build
            }
            for (int l = 0; l < 7; l++) levelVcDepth_[l] = n[l] ? sum[l] / (double)n[l] : -1;
        }
        gnp.ni_flit_size = flitSizeBits_ / 8;
        gnp.routing_algorithm = mapRoutingAlgorithm(routing_);
        gnp.garnet_deadlock_threshold = deadlockThreshold_;  // configurable (default 500k)
        gnp.control_msg_size_bits = controlMsgBits_;
        gnp.data_msg_size_bits = dataMsgBits_;
        gnp.routers = result.routers;
        gnp.netifs = result.nis;

        // Create GarnetNetwork
        garnetNet_ = new gg::GarnetNetwork(gnp);

        // Set message buffers on the network
        for (uint32_t i = 0; i < numNodes_; i++) {
            for (uint32_t v = 0; v < vnet_count; v++) {
                garnetNet_->setToNetQueue(i, false, v, "request", toNetBufs_[i][v]);
                garnetNet_->setFromNetQueue(i, false, v, "response", fromNetBufs_[i][v]);
            }
        }

        // Initialize: wires links, connects NIs to message buffers
        garnetNet_->init();
        garnetNet_->regStats();
        if (result.bus_path_mode) {
            garnetNet_->initBusPath(result.cfg_vcs_per_vnet, result.cfg_buffers_per_vc);
        }

        garnetInitialized_ = true;
        info("[GarnetNetwork] Garnet detailed initialized: %d nodes, %zu routers, routing=%s",
             numNodes_, result.routers.size(), nocRoutingStr(routing_).c_str());
    }
#endif
};


#endif  // GARNET_NETWORK_H_

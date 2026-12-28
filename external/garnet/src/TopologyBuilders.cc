/*
 * TopologyBuilders.cc
 *
 * Implementations for all 7 built-in topologies plus custom file parser.
 * Each builder creates Garnet Router, NI, IntLink, and ExtLink objects
 * and assembles them into a TopologyResult.
 *
 * All links record their src/dst endpoints and port directions so that
 * Topology::createLinks() can wire the GarnetNetwork correctly.
 */

#include "TopologyBuilders.hh"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

#include "gem5_compat/base/trace.hh"
#include "BusArbiter.hh"
#include "RingRouter.hh"
#include "TreeRouter.hh"
#include "CreditLink.hh"
#include "GarnetLink.hh"
#include "NetworkInterface.hh"
#include "NetworkLink.hh"
#include "Router.hh"

namespace gem5 {
namespace ruby {
namespace garnet {

// -- Helper: create a Router ----------------------------------

Router*
TopologyBuilders::makeRouter(uint32_t id, uint32_t vcs_per_vnet,
                             uint32_t virt_nets, Cycles latency,
                             uint32_t width)
{
    GarnetRouterParams rp;
    rp.name = "router" + std::to_string(id);
    rp.router_id = id;
    rp.vcs_per_vnet = vcs_per_vnet;
    rp.virt_nets = virt_nets;
    rp.latency = latency;
    rp.width = width;
    return new Router(rp);
}

// -- Helper: create a NetworkInterface ------------------------

NetworkInterface*
TopologyBuilders::makeNI(uint32_t id, uint32_t vcs_per_vnet,
                         uint32_t virt_nets)
{
    GarnetNetworkInterfaceParams nip;
    nip.name = "ni" + std::to_string(id);
    nip.id = id;
    nip.vcs_per_vnet = vcs_per_vnet;
    nip.virt_nets = virt_nets;
    // High threshold: under heavy halo-exchange congestion (stencil MPI on
    // high-latency DRAM like DDR5/HBM2) a VC can stay busy past 500k cycles and
    // trip a FALSE "Possible network deadlock" panic while packets are still
    // draining. processBatch bounds itself via maxTick, so this only suppresses
    // the false positive. This is the NetworkInterface threshold the panic
    // (NetworkInterface.cc) actually reads.
    nip.garnet_deadlock_threshold = 100000000;
    return new NetworkInterface(nip);
}

// (1.12.233): the depth policy of the build in progress, and the router input buffers it sized
static TopologyBuilders::DepthPolicy s_depth;
static uint64_t s_sized_n = 0, s_sized_sum = 0;

void
TopologyBuilders::setDepthPolicy(const DepthPolicy& p)
{
    s_depth = p;
    s_sized_n = 0;
    s_sized_sum = 0;
}

void
TopologyBuilders::sizedInputs(uint64_t& n, uint64_t& sum)
{
    n = s_sized_n;
    sum = s_sized_sum;
}

// (1.12.233): a link's credit round trip under the policy (see DepthPolicy), never below its floor
static uint32_t policyRtt(Cycles L, Cycles Lc, Cycles p, uint32_t extra)
{
    const uint32_t d = (uint32_t)(uint64_t(L) + uint64_t(Lc) + uint64_t(p) + 1 + extra);
    return std::max(d, s_depth.floor);
}

// -- Helper: create an internal (Router->Router) link ----------

GarnetIntLink*
TopologyBuilders::makeIntLink(uint32_t id,
                              uint32_t src_node, uint32_t dst_node,
                              const std::string& src_outport,
                              const std::string& dst_inport,
                              Cycles latency,
                              uint32_t vcs_per_vnet, uint32_t virt_nets,
                              uint32_t width, long credit_latency,
                              uint32_t vc_depth, bool vc_depth_exact,
                              uint32_t cfg_vc_depth,
                              uint32_t flits_per_cycle,
                              uint32_t flit_width, uint32_t class_use, double rate)
{
    const Cycles cred_lat = (credit_latency >= 0) ? Cycles(credit_latency) : latency;   // (1.12.231)
    // (1.12.233): no depth given: with the policy's rtt, the round trip into a router of the policy's stages
    if (vc_depth == 0 && s_depth.rtt) vc_depth = policyRtt(latency, cred_lat, s_depth.stages, 0);
    if (vc_depth > 0) { s_sized_n++; s_sized_sum += vc_depth; }
    NetworkLinkParams nlp;
    nlp.vc_depth = vc_depth;   // (1.12.233)
    nlp.vc_depth_exact = vc_depth_exact;   // (1.12.233)
    nlp.flits_per_cycle = flits_per_cycle;
    nlp.rate = rate;   // (1.14.27)
    nlp.flit_width = flit_width;
    nlp.name = "int_net_link" + std::to_string(id);
    nlp.link_id = id * 2;
    nlp.link_latency = latency;
    nlp.vcs_per_vnet = vcs_per_vnet;
    nlp.virt_nets = virt_nets;
    nlp.width = width;

    CreditLinkParams clp;
    clp.flits_per_cycle = flits_per_cycle;
    clp.flit_width = flit_width;
    clp.name = "int_cred_link" + std::to_string(id);
    clp.link_id = id * 2 + 1;
    clp.link_latency = cred_lat;
    clp.vcs_per_vnet = vcs_per_vnet;
    clp.virt_nets = virt_nets;
    clp.width = width;

    GarnetIntLinkParams gilp;
    gilp.name = "int_link" + std::to_string(id);
    gilp.link_id = id;
    gilp.link_latency = latency;
    gilp.vcs_per_vnet = vcs_per_vnet;
    gilp.virt_nets = virt_nets;
    gilp.channel_width = width;
    gilp.src_node = src_node;
    gilp.dst_node = dst_node;
    gilp.src_outport = src_outport;
    gilp.dst_inport = dst_inport;
    gilp.network_link = new NetworkLink(nlp);
    if (cfg_vc_depth > 0) gilp.network_link->setCfgVcDepth(cfg_vc_depth);
    gilp.network_link->setClassUse(class_use);   // (1.14.27)
    gilp.credit_link = new CreditLink(clp);

    return new GarnetIntLink(gilp);
}

// -- Helper: create an external (NI<->Router) link -------------

GarnetExtLink*
TopologyBuilders::makeExtLink(uint32_t id,
                              NodeID ext_node, uint32_t int_node,
                              Cycles latency,
                              uint32_t vcs_per_vnet, uint32_t virt_nets,
                              uint32_t width, long credit_latency,
                              uint32_t depth_in, uint32_t depth_out,
                              bool in_exact, bool out_exact,
                              uint32_t cfg_depth_in, uint32_t cfg_depth_out,
                              uint32_t flits_per_cycle,
                              uint32_t flit_width, uint32_t class_use, double rate)
{
    const Cycles cred_lat = (credit_latency >= 0) ? Cycles(credit_latency) : latency;   // (1.12.231)
    // (1.12.233): no depth given: with the policy's rtt, the round trips (the NI sends one cycle late; it receives in 1 stage)
    if (depth_in == 0 && s_depth.rtt) depth_in = policyRtt(latency, cred_lat, s_depth.stages, 1);
    if (depth_out == 0 && s_depth.rtt) depth_out = policyRtt(latency, cred_lat, Cycles(1), 0);
    if (depth_in > 0) { s_sized_n++; s_sized_sum += depth_in; }
    // External links are bidirectional: index 0 = In (NI->Router),
    //                                   index 1 = Out (Router->NI)
    NetworkLinkParams nlp_in;
    nlp_in.name = "ext_net_link_in" + std::to_string(id);
    nlp_in.link_id = 10000 + id * 4;
    nlp_in.link_latency = latency;
    nlp_in.vc_depth = depth_in;     // (1.12.233)
    nlp_in.vc_depth_exact = in_exact;   // (1.12.233)
    nlp_in.flits_per_cycle = flits_per_cycle;
    nlp_in.rate = rate;   // (1.14.27)
    nlp_in.flit_width = flit_width;
    nlp_in.vcs_per_vnet = vcs_per_vnet;
    nlp_in.virt_nets = virt_nets;
    nlp_in.width = width;

    CreditLinkParams clp_in;
    clp_in.name = "ext_cred_link_in" + std::to_string(id);
    clp_in.link_id = 10000 + id * 4 + 1;
    clp_in.link_latency = cred_lat;
    clp_in.flits_per_cycle = flits_per_cycle;
    clp_in.flit_width = flit_width;
    clp_in.vcs_per_vnet = vcs_per_vnet;
    clp_in.virt_nets = virt_nets;
    clp_in.width = width;

    NetworkLinkParams nlp_out;
    nlp_out.name = "ext_net_link_out" + std::to_string(id);
    nlp_out.link_id = 10000 + id * 4 + 2;
    nlp_out.link_latency = latency;
    nlp_out.vc_depth = depth_out;   // (1.12.233)
    nlp_out.vc_depth_exact = out_exact;   // (1.12.233)
    nlp_out.flits_per_cycle = flits_per_cycle;
    nlp_out.rate = rate;   // (1.14.27)
    nlp_out.flit_width = flit_width;
    nlp_out.vcs_per_vnet = vcs_per_vnet;
    nlp_out.virt_nets = virt_nets;
    nlp_out.width = width;

    CreditLinkParams clp_out;
    clp_out.name = "ext_cred_link_out" + std::to_string(id);
    clp_out.link_id = 10000 + id * 4 + 3;
    clp_out.link_latency = cred_lat;
    clp_out.flits_per_cycle = flits_per_cycle;
    clp_out.flit_width = flit_width;
    clp_out.vcs_per_vnet = vcs_per_vnet;
    clp_out.virt_nets = virt_nets;
    clp_out.width = width;

    GarnetExtLinkParams gelp;
    gelp.name = "ext_link" + std::to_string(id);
    gelp.link_id = id;
    gelp.link_latency = latency;
    gelp.vcs_per_vnet = vcs_per_vnet;
    gelp.virt_nets = virt_nets;
    gelp.channel_width = width;
    gelp.ext_node = ext_node;
    gelp.int_node = int_node;
    auto* nl_in = new NetworkLink(nlp_in);
    auto* nl_out = new NetworkLink(nlp_out);
    nl_in->setClassUse(class_use);   // (1.14.27)
    nl_out->setClassUse(class_use);
    if (cfg_depth_in > 0) nl_in->setCfgVcDepth(cfg_depth_in);
    if (cfg_depth_out > 0) nl_out->setCfgVcDepth(cfg_depth_out);
    gelp.network_links = { nl_in, nl_out };
    gelp.credit_links  = { new CreditLink(clp_in),  new CreditLink(clp_out)  };

    return new GarnetExtLink(gelp);
}


// ===============================================================
// MESH_2D: rows x cols grid, N/S/E/W + Local ports
// ===============================================================

TopologyResult
TopologyBuilders::buildMesh(uint32_t rows, uint32_t cols,
                            uint32_t num_endpoints,
                            uint32_t vcs_per_vnet, uint32_t virt_nets,
                            Cycles link_latency, Cycles router_latency,
                            uint32_t width)
{
    return buildMeshImpl(rows, cols, num_endpoints, vcs_per_vnet, virt_nets,
                         link_latency, router_latency, width, false);
}

TopologyResult
TopologyBuilders::buildMeshImpl(uint32_t rows, uint32_t cols,
                                uint32_t num_endpoints,
                                uint32_t vcs_per_vnet, uint32_t virt_nets,
                                Cycles link_latency, Cycles router_latency,
                                uint32_t width, bool torus_routers)
{
    uint32_t num_routers = rows * cols;
    TopologyResult result;
    result.topology = new Topology(num_routers);
    result.topology->setName(torus_routers ? "TORUS_2D" : "MESH_2D");

    for (uint32_t i = 0; i < num_routers; i++) {
        if (!torus_routers) {
            result.routers.push_back(
                makeRouter(i, vcs_per_vnet, virt_nets, router_latency, width));
            continue;
        }
        // 1.11.94: torus router = RingRouter with one dateline per
        // dimension on its wrap link (the link buildTorus adds from the last
        // column/row back to the first) and a class reset on the X->Y turn.
        GarnetRouterParams rp;
        rp.name = "torus_router" + std::to_string(i);
        rp.router_id = i;
        rp.vcs_per_vnet = vcs_per_vnet;
        rp.virt_nets = virt_nets;
        rp.latency = router_latency;
        rp.width = width;
        RingRouter* rr = new RingRouter(rp);
        uint32_t r = i / cols, c = i % cols;
        if (c == cols - 1) rr->addDatelineDirection("East");
        if (c == 0)        rr->addDatelineDirection("West");
        if (r == rows - 1) rr->addDatelineDirection("North");
        if (r == 0)        rr->addDatelineDirection("South");
        rr->setDimensionReset(true);
        result.routers.push_back(rr);
    }

    uint32_t ext_id = 0;
    for (uint32_t i = 0; i < num_endpoints; i++) {
        result.nis.push_back(makeNI(i, vcs_per_vnet, virt_nets));
        uint32_t router_id = i % num_routers;
        GarnetExtLink* elink = makeExtLink(ext_id++, i, router_id,
                                           link_latency,
                                           vcs_per_vnet, virt_nets, width);
        result.ext_links.push_back(elink);
        result.topology->addExternalLink(elink);
    }

    // Internal links: East<->West, North<->South
    uint32_t int_id = 0;
    for (uint32_t r = 0; r < rows; r++) {
        for (uint32_t c = 0; c < cols; c++) {
            uint32_t src = r * cols + c;

            // East link: (r,c) -> (r,c+1)
            if (c + 1 < cols) {
                uint32_t dst = r * cols + (c + 1);
                GarnetIntLink* link_e = makeIntLink(int_id++,
                    src, dst, "East", "West",
                    link_latency, vcs_per_vnet, virt_nets, width);
                result.int_links.push_back(link_e);
                result.topology->addInternalLink(link_e);

                GarnetIntLink* link_w = makeIntLink(int_id++,
                    dst, src, "West", "East",
                    link_latency, vcs_per_vnet, virt_nets, width);
                result.int_links.push_back(link_w);
                result.topology->addInternalLink(link_w);
            }

            // North link: (r,c) -> (r+1,c) -- increasing row = increasing y = North
            if (r + 1 < rows) {
                uint32_t dst = (r + 1) * cols + c;
                GarnetIntLink* link_n = makeIntLink(int_id++,
                    src, dst, "North", "South",
                    link_latency, vcs_per_vnet, virt_nets, width);
                result.int_links.push_back(link_n);
                result.topology->addInternalLink(link_n);

                GarnetIntLink* link_s = makeIntLink(int_id++,
                    dst, src, "South", "North",
                    link_latency, vcs_per_vnet, virt_nets, width);
                result.int_links.push_back(link_s);
                result.topology->addInternalLink(link_s);
            }
        }
    }

    return result;
}


// ===============================================================
// TORUS_2D: mesh + wrap-around links
// ===============================================================

TopologyResult
TopologyBuilders::buildTorus(uint32_t rows, uint32_t cols,
                             uint32_t num_endpoints,
                             uint32_t vcs_per_vnet, uint32_t virt_nets,
                             Cycles link_latency, Cycles router_latency,
                             uint32_t width)
{
    // 1.11.94: the torus used to be the
    // plain-router mesh plus wrap links, so DOR over the wrap links closed a
    // cyclic channel dependency on every row and column ring with nothing to
    // break it (an 8x8 tornado with 4 packets per node delivered 0/256). The
    // routers are now dateline-aware (RingRouter, see buildMeshImpl), which
    // needs two VC classes per vnet, i.e. at least 2 VCs per vnet.
    if (vcs_per_vnet < 2) {
        fatal("TORUS_2D needs vcs_per_vnet >= 2 (one VC per dateline class "
              "on each wrap ring); got %u. Set noc.vcs_per_vnet to 2 or more.",
              (unsigned)vcs_per_vnet);
    }
    TopologyResult result = buildMeshImpl(rows, cols, num_endpoints,
        vcs_per_vnet, virt_nets, link_latency, router_latency, width, true);

    uint32_t int_id = result.int_links.size();

    // Wrap-around for columns (east edge -> west edge)
    for (uint32_t r = 0; r < rows; r++) {
        uint32_t left = r * cols;
        uint32_t right = r * cols + (cols - 1);

        GarnetIntLink* wrap_e = makeIntLink(int_id++,
            right, left, "East", "West",
            link_latency, vcs_per_vnet, virt_nets, width);
        result.int_links.push_back(wrap_e);
        result.topology->addInternalLink(wrap_e);

        GarnetIntLink* wrap_w = makeIntLink(int_id++,
            left, right, "West", "East",
            link_latency, vcs_per_vnet, virt_nets, width);
        result.int_links.push_back(wrap_w);
        result.topology->addInternalLink(wrap_w);
    }

    // Wrap-around for rows: continuing North/South through wrap
    // North wrap: last_row -> first_row (continuing North past edge)
    // South wrap: first_row -> last_row (continuing South past edge)
    for (uint32_t c = 0; c < cols; c++) {
        uint32_t top = c;                          // row 0 (lowest y)
        uint32_t bottom = (rows - 1) * cols + c;   // last row (highest y)

        GarnetIntLink* wrap_n = makeIntLink(int_id++,
            bottom, top, "North", "South",
            link_latency, vcs_per_vnet, virt_nets, width);
        result.int_links.push_back(wrap_n);
        result.topology->addInternalLink(wrap_n);

        GarnetIntLink* wrap_s = makeIntLink(int_id++,
            top, bottom, "South", "North",
            link_latency, vcs_per_vnet, virt_nets, width);
        result.int_links.push_back(wrap_s);
        result.topology->addInternalLink(wrap_s);
    }

    return result;
}


// ===============================================================
// RING: N routers in a bidirectional ring
// ===============================================================

TopologyResult
TopologyBuilders::buildRing(uint32_t ring_size, uint32_t num_endpoints,
                            uint32_t vcs_per_vnet, uint32_t virt_nets,
                            Cycles link_latency, Cycles router_latency,
                            uint32_t width, bool unidirectional)
{
    TopologyResult result;
    result.topology = new Topology(ring_size);
    result.topology->setName(unidirectional ? "RING (unidirectional)" : "RING");

    if (unidirectional) {
        // -- Unidirectional ring: standard routers, CW links only --
        // Acyclic channel dependency -> deadlock-free with 1 VC.
        for (uint32_t i = 0; i < ring_size; i++) {
            result.routers.push_back(
                makeRouter(i, vcs_per_vnet, virt_nets, router_latency, width));
        }

        uint32_t ext_id = 0;
        for (uint32_t i = 0; i < num_endpoints; i++) {
            result.nis.push_back(makeNI(i, vcs_per_vnet, virt_nets));
            uint32_t router_id = i % ring_size;
            GarnetExtLink* elink = makeExtLink(ext_id++, i, router_id,
                                               link_latency,
                                               vcs_per_vnet, virt_nets, width);
            result.ext_links.push_back(elink);
            result.topology->addExternalLink(elink);
        }

        // CW only: router i -> router (i+1) % N
        uint32_t int_id = 0;
        for (uint32_t i = 0; i < ring_size; i++) {
            uint32_t next = (i + 1) % ring_size;
            GarnetIntLink* link_cw = makeIntLink(int_id++,
                i, next, "East", "West",
                link_latency, vcs_per_vnet, virt_nets, width);
            result.int_links.push_back(link_cw);
            result.topology->addInternalLink(link_cw);
        }
    } else {
        // -- Bidirectional ring: RingRouters with dateline-aware VC allocation --
        for (uint32_t i = 0; i < ring_size; i++) {
            GarnetRouterParams rp;
            rp.name = "ring_router" + std::to_string(i);
            rp.router_id = i;
            rp.vcs_per_vnet = vcs_per_vnet;
            rp.virt_nets = virt_nets;
            rp.latency = router_latency;
            rp.width = width;
            result.routers.push_back(new RingRouter(rp));
        }

        uint32_t ext_id = 0;
        for (uint32_t i = 0; i < num_endpoints; i++) {
            result.nis.push_back(makeNI(i, vcs_per_vnet, virt_nets));
            uint32_t router_id = i % ring_size;
            GarnetExtLink* elink = makeExtLink(ext_id++, i, router_id,
                                               link_latency,
                                               vcs_per_vnet, virt_nets, width);
            result.ext_links.push_back(elink);
            result.topology->addExternalLink(elink);
        }

        // Bidirectional: CW + CCW links with dateline tracking
        std::vector<int> ext_outport_count(ring_size, 0);
        for (uint32_t i = 0; i < num_endpoints; i++) {
            uint32_t router_id = i % ring_size;
            ext_outport_count[router_id]++;
        }

        std::vector<int> int_outport_idx(ring_size);
        for (uint32_t i = 0; i < ring_size; i++) {
            int_outport_idx[i] = ext_outport_count[i];
        }

        uint32_t int_id = 0;
        for (uint32_t i = 0; i < ring_size; i++) {
            uint32_t next = (i + 1) % ring_size;

            // CW link: router i -> router next
            GarnetIntLink* link_cw = makeIntLink(int_id++,
                i, next, "East", "West",
                link_latency, vcs_per_vnet, virt_nets, width);
            result.int_links.push_back(link_cw);
            result.topology->addInternalLink(link_cw);

            if (i == ring_size - 1 && next == 0) {
                static_cast<RingRouter*>(result.routers[i])
                    ->addDatelineOutport(int_outport_idx[i]);
            }
            int_outport_idx[i]++;

            // CCW link: router next -> router i
            GarnetIntLink* link_ccw = makeIntLink(int_id++,
                next, i, "West", "East",
                link_latency, vcs_per_vnet, virt_nets, width);
            result.int_links.push_back(link_ccw);
            result.topology->addInternalLink(link_ccw);

            if (next == 0 && i == ring_size - 1) {
                static_cast<RingRouter*>(result.routers[next])
                    ->addDatelineOutport(int_outport_idx[next]);
            }
            int_outport_idx[next]++;
        }
    }

    return result;
}


// ===============================================================
// CROSSBAR: every router connected to every other router
// ===============================================================

TopologyResult
TopologyBuilders::buildCrossbar(uint32_t num_endpoints,
                                uint32_t vcs_per_vnet, uint32_t virt_nets,
                                Cycles link_latency, Cycles router_latency,
                                uint32_t width)
{
    TopologyResult result;
    // Single central non-blocking switch -- 1 router, all NIs directly connected.
    // Unlike the BusArbiter (1 grant/cycle), the standard Router crossbar switch
    // allows multiple non-conflicting transfers per cycle.
    result.topology = new Topology(1);
    result.topology->setName("CROSSBAR");

    result.routers.push_back(
        makeRouter(0, vcs_per_vnet, virt_nets, router_latency, width));

    for (uint32_t i = 0; i < num_endpoints; i++) {
        result.nis.push_back(makeNI(i, vcs_per_vnet, virt_nets));
        GarnetExtLink* elink = makeExtLink(i, i, 0, link_latency,
                                           vcs_per_vnet, virt_nets, width);
        result.ext_links.push_back(elink);
        result.topology->addExternalLink(elink);
    }

    return result;
}


// ===============================================================
// FAT_TREE: k-ary fat tree
// ===============================================================

TopologyResult
TopologyBuilders::buildFatTree(uint32_t num_endpoints, uint32_t arity,
                               uint32_t vcs_per_vnet, uint32_t virt_nets,
                               Cycles link_latency, Cycles router_latency,
                               uint32_t width)
{
    uint32_t levels = 1;
    uint32_t cap = arity;
    while (cap < num_endpoints) {
        cap *= arity;
        levels++;
    }

    std::vector<uint32_t> routers_per_level;
    uint32_t level_routers = (num_endpoints + arity - 1) / arity;
    for (uint32_t l = 0; l < levels; l++) {
        routers_per_level.push_back(level_routers);
        level_routers = (level_routers + arity - 1) / arity;
    }

    uint32_t total_routers = 0;
    for (auto r : routers_per_level) total_routers += r;

    TopologyResult result;
    result.topology = new Topology(total_routers);
    result.topology->setName("FAT_TREE");

    for (uint32_t i = 0; i < total_routers; i++) {
        result.routers.push_back(
            makeRouter(i, vcs_per_vnet, virt_nets, router_latency, width));
    }

    // NIs connect to leaf routers
    for (uint32_t i = 0; i < num_endpoints; i++) {
        result.nis.push_back(makeNI(i, vcs_per_vnet, virt_nets));
        uint32_t leaf_router = i / arity;  // map endpoint to leaf router
        GarnetExtLink* elink = makeExtLink(i, i, leaf_router, link_latency,
                                           vcs_per_vnet, virt_nets, width);
        result.ext_links.push_back(elink);
        result.topology->addExternalLink(elink);
    }

    // Internal links between levels
    uint32_t int_id = 0;
    uint32_t base_offset = 0;
    for (uint32_t l = 0; l + 1 < levels; l++) {
        uint32_t next_offset = base_offset + routers_per_level[l];
        for (uint32_t r = 0; r < routers_per_level[l]; r++) {
            uint32_t parent = next_offset + r / arity;
            uint32_t child  = base_offset + r;

            GarnetIntLink* up = makeIntLink(int_id++,
                child, parent, "Up", "Down",
                link_latency, vcs_per_vnet, virt_nets, width);
            result.int_links.push_back(up);
            result.topology->addInternalLink(up);

            GarnetIntLink* down = makeIntLink(int_id++,
                parent, child, "Down", "Up",
                link_latency, vcs_per_vnet, virt_nets, width);
            result.int_links.push_back(down);
            result.topology->addInternalLink(down);
        }
        base_offset = next_offset;
    }

    return result;
}


// ===============================================================
// BUS: 1 central BusArbiter, all NIs directly connected.
// Unlike a crossbar router, the BusArbiter enforces shared-bus
// semantics: only ONE flit traverses the switch per cycle.
// ===============================================================

TopologyResult
TopologyBuilders::buildBus(uint32_t num_endpoints,
                           uint32_t vcs_per_vnet, uint32_t virt_nets,
                           Cycles link_latency, Cycles router_latency,
                           uint32_t width)
{
    TopologyResult result;
    result.topology = new Topology(1);
    result.topology->setName("BUS");

    // Central arbiter -- shared bus, not a crossbar
    GarnetRouterParams rp;
    rp.name = "bus_arbiter0";
    rp.router_id = 0;
    rp.vcs_per_vnet = vcs_per_vnet;
    rp.virt_nets = virt_nets;
    rp.latency = router_latency;
    rp.width = width;
    result.routers.push_back(new BusArbiter(rp));

    for (uint32_t i = 0; i < num_endpoints; i++) {
        result.nis.push_back(makeNI(i, vcs_per_vnet, virt_nets));
        GarnetExtLink* elink = makeExtLink(i, i, 0, link_latency,
                                           vcs_per_vnet, virt_nets, width);
        result.ext_links.push_back(elink);
        result.topology->addExternalLink(elink);
    }

    return result;
}


// ===============================================================
// H_TREE: binary tree with H-pattern branching
// ===============================================================

TopologyResult
TopologyBuilders::buildHTree(uint32_t num_endpoints,
                             uint32_t vcs_per_vnet, uint32_t virt_nets,
                             Cycles link_latency, Cycles router_latency,
                             uint32_t width)
{
    uint32_t levels = 1;
    uint32_t cap = 2;
    while (cap < num_endpoints) {
        cap *= 2;
        levels++;
    }

    uint32_t total_routers = (1u << levels) - 1;

    TopologyResult result;
    result.topology = new Topology(total_routers);
    result.topology->setName("H_TREE");

    for (uint32_t i = 0; i < total_routers; i++) {
        result.routers.push_back(
            makeRouter(i, vcs_per_vnet, virt_nets, router_latency, width));
    }

    uint32_t leaf_start = (1u << (levels - 1)) - 1;
    uint32_t num_leaves = total_routers - leaf_start;
    for (uint32_t i = 0; i < num_endpoints; i++) {
        result.nis.push_back(makeNI(i, vcs_per_vnet, virt_nets));
        // Distribute endpoints evenly across leaf routers (round-robin)
        uint32_t leaf_router = leaf_start + (i % num_leaves);
        GarnetExtLink* elink = makeExtLink(i, i, leaf_router, link_latency,
                                           vcs_per_vnet, virt_nets, width);
        result.ext_links.push_back(elink);
        result.topology->addExternalLink(elink);
    }

    // Binary tree: parent i -> left child 2i+1, right child 2i+2
    uint32_t int_id = 0;
    for (uint32_t i = 0; i < total_routers; i++) {
        uint32_t left = 2 * i + 1;
        uint32_t right = 2 * i + 2;

        if (left < total_routers) {
            GarnetIntLink* link_down = makeIntLink(int_id++,
                i, left, "Left", "Up",
                link_latency, vcs_per_vnet, virt_nets, width);
            result.int_links.push_back(link_down);
            result.topology->addInternalLink(link_down);

            GarnetIntLink* link_up = makeIntLink(int_id++,
                left, i, "Up", "Left",
                link_latency, vcs_per_vnet, virt_nets, width);
            result.int_links.push_back(link_up);
            result.topology->addInternalLink(link_up);
        }

        if (right < total_routers) {
            GarnetIntLink* link_down = makeIntLink(int_id++,
                i, right, "Right", "Up",
                link_latency, vcs_per_vnet, virt_nets, width);
            result.int_links.push_back(link_down);
            result.topology->addInternalLink(link_down);

            GarnetIntLink* link_up = makeIntLink(int_id++,
                right, i, "Up", "Right",
                link_latency, vcs_per_vnet, virt_nets, width);
            result.int_links.push_back(link_up);
            result.topology->addInternalLink(link_up);
        }
    }

    return result;
}


// ===============================================================
// CUSTOM: parse topology from file
// ===============================================================

/* (1.12.230): the lines this builder reads ('#' starts a comment; the full grammar is in docs/network.md):
 *   routers <N>                                  router count (ids 0..N-1)
 *   endpoints <M>                                endpoint count
 *   ext <ep> <router> [latency] [width]          an endpoint's link to its router
 *   int <src> <dst> [weight] [latency] [width]   one direction of a router-to-router link
 *   ... rate <bits per network cycle>            at the end of an ext line (both directions) or an int line (1.14.27)
 *   rlevel <router> <level> [branch]             the hierarchy level of a router (0 subarray .. 6 system)
 *   pipe <level> <stages>                        pipeline stages of every router at that level
 * A router's stages are its pipeline depth in cycles (Garnet's router latency); a router without a pipe line takes
 * the network's router_pipe_stages. Other tokens (rlinkw, rdie) are read by the network wrapper and skipped here. */

namespace {

[[noreturn]] void topoFail(const std::string& file, int line, const std::string& msg)
{
    std::ostringstream os;
    os << "topology file " << file;
    if (line > 0) os << " line " << line;
    os << ": " << msg;
    throw std::runtime_error(os.str());
}

/* (1.14.27): take "rate <number>" off the end of an ext or int line; 0 = the line gives none */
double topoRate(const std::string& file, int lineno, std::string& line)
{
    std::istringstream ws(line);
    std::vector<std::string> tok;
    for (std::string w; ws >> w;) tok.push_back(w);
    size_t k = 0;
    while (k < tok.size() && tok[k] != "rate") k++;
    if (k == tok.size()) return 0;
    char* end = nullptr;
    const double v = (k + 2 == tok.size()) ? std::strtod(tok[k + 1].c_str(), &end) : 0;
    if (k + 2 != tok.size() || !end || *end != '\0' || !std::isfinite(v) || v <= 0)
        topoFail(file, lineno, "expected 'rate <bits per network cycle>', a number above 0, at the end of the line, got '" + line + "'");
    line.clear();
    for (size_t i = 0; i < k; i++) line += tok[i] + " ";
    return v;
}

bool topoInt(const std::string& s, long& v)
{
    if (s.empty()) return false;
    char* end = nullptr;
    v = std::strtol(s.c_str(), &end, 10);
    return end && *end == '\0';
}

/* (1.12.231): a trailing "span" word marks a link the DRAM-tree writer built
 * in place of nodes that are not routers: its credits return in one
 * cycle (a link has no buffer of its own to free along the way). */
struct TopoExtEntry { uint32_t endpoint; uint32_t router; long latency; uint32_t width; bool span = false; double rate = 0; };
struct TopoIntEntry { uint32_t src; uint32_t dst; int weight; long latency; uint32_t width; bool span = false; double rate = 0; };
struct TopoParsed {
    uint32_t num_routers = 0, num_endpoints = 0;
    std::vector<TopoExtEntry> ext_entries;
    std::vector<TopoIntEntry> int_entries;
    /* (1.12.233): "buffers rtt" -- every link's receiving VC buffer holds the
     * link's credit round trip (written by the DRAM-tree writer unless the
     * user gave noc.buffers_per_vc), so an uncontended link carries one flit
     * per cycle. A file without it keeps the network's depth. */
    bool rtt_buffers = false;
    bool linkrate_auto = false;
    int rate_line = 0;           // (1.14.27): the first line that gives a rate (0: none)
    uint32_t bus_channels = 0;   // (1.14.27): VCs per virtual network of every link with a DRAM bus at one end (0: as the routers)
    std::map<uint32_t, int> router_level;                  // (1.12.230): rlevel lines
    std::map<int, std::pair<long, int>> pipe_of_level;     // (1.12.230): pipe lines: level -> (stages, line)
    std::set<int> bus_levels;                              // (1.12.259): bus lines: the levels whose routers are shared buses
    std::map<int, BusArbiter::DramRules> bus_rules;        // (1.14.21): the standard's column rules of a bus level, from its bus line
};

/* (1.12.230): read and check a CUSTOM file; refuses a malformed pipe line, and a pipe line for a level no router sits
 * at, with the file and line. */
void topoParse(const std::string& filename, TopoParsed& t)
{
    std::ifstream infile(filename);
    if (!infile.is_open()) {
        throw std::runtime_error("Cannot open topology file: " + filename);
    }
    uint32_t& num_routers = t.num_routers;
    uint32_t& num_endpoints = t.num_endpoints;
    std::vector<TopoExtEntry>& ext_entries = t.ext_entries;
    std::vector<TopoIntEntry>& int_entries = t.int_entries;
    std::map<uint32_t, int>& router_level = t.router_level;
    std::map<int, std::pair<long, int>>& pipe_of_level = t.pipe_of_level;
    bool& rtt_buffers = t.rtt_buffers;
    std::string line;
    int lineno = 0;
    while (std::getline(infile, line)) {
        lineno++;
        auto hash_pos = line.find('#');
        if (hash_pos != std::string::npos) line = line.substr(0, hash_pos);

        std::istringstream iss(line);
        std::string token;
        if (!(iss >> token)) continue;

        if (token == "routers") {
            iss >> num_routers;
        } else if (token == "endpoints") {
            iss >> num_endpoints;
        } else if (token == "buffers") {   // (1.12.233)
            std::string kw; if (iss >> kw && kw == "rtt") rtt_buffers = true;
        } else if (token == "buschannels") {   // (1.14.27): noc.bus_channels
            std::string sv; long v = 0;
            if (!(iss >> sv) || !topoInt(sv, v) || v < 1) topoFail(filename, lineno, "expected 'buschannels N', got '" + line + "'");
            t.bus_channels = (uint32_t)v;
        } else if (token == "linkrate") {
            std::string kw, extra;
            if (!(iss >> kw) || (kw != "auto" && kw != "1") || (iss >> extra))
                topoFail(filename, lineno, "expected 'linkrate auto|1', got '" + line + "'");
            t.linkrate_auto = (kw == "auto");
        } else if (token == "ext") {
            TopoExtEntry e; e.latency = -1; e.width = 0;
            e.rate = topoRate(filename, lineno, line);   // (1.14.27)
            if (e.rate > 0) { if (!t.rate_line) t.rate_line = lineno; iss.clear(); iss.str(line); iss >> token; }
            iss >> e.endpoint >> e.router;
            // optional per-link latency / width; guarded so an absent field
            // inherits the global (C++11 >> zeroes the target on failure).
            long lat; uint32_t w;
            if (iss >> lat) e.latency = lat;
            if (iss >> w)   e.width = w;
            { std::string kw; if (iss >> kw && kw == "span") e.span = true; }   // (1.12.231)
            ext_entries.push_back(e);
        } else if (token == "int") {
            TopoIntEntry e;
            e.weight = 1; e.latency = -1; e.width = 0;
            e.rate = topoRate(filename, lineno, line);   // (1.14.27)
            if (e.rate > 0) { if (!t.rate_line) t.rate_line = lineno; iss.clear(); iss.str(line); iss >> token; }
            iss >> e.src >> e.dst;
            int wt; long lat; uint32_t w;
            if (iss >> wt)  e.weight = wt;
            if (iss >> lat) e.latency = lat;
            if (iss >> w)   e.width = w;
            { std::string kw; if (iss >> kw && kw == "span") e.span = true; }   // (1.12.231)
            int_entries.push_back(e);
        } else if (token == "rlevel") {
            uint32_t r; int lv;
            if (iss >> r >> lv) router_level[r] = lv;
        } else if (token == "bus") {   // (1.12.259): "bus <level>": the level's routers are shared buses
            std::string slv;
            long lv = -1;
            if (!(iss >> slv) || !topoInt(slv, lv) || lv < 0 || lv > 6)
                topoFail(filename, lineno, "expected 'bus <level>' with a hierarchy level 0 .. 6, got '" + line + "'");
            t.bus_levels.insert((int)lv);
            /* (1.14.21): "bus <level> rr N rw N wr N ww N srr N srw N swr N sww N lanes N": the DRAM bus's column
             * rules in network cycles (rr: read then read ... sww: a write after a write from another rank) */
            std::string k, sv;
            while (iss >> k >> sv) {
                long v = 0;
                if (!topoInt(sv, v) || v < 0)
                    topoFail(filename, lineno, "bus " + slv + ": '" + k + "' needs a count of cycles, got '" + sv + "'");
                BusArbiter::DramRules& r = t.bus_rules[(int)lv];
                r.on = true;
                r.level = (int)lv;
                if (k == "occ") r.occ = (int)v; else
                if (k == "rr") r.gap[0][0] = (int)v; else if (k == "rw") r.gap[0][1] = (int)v;
                else if (k == "wr") r.gap[1][0] = (int)v; else if (k == "ww") r.gap[1][1] = (int)v;
                else if (k == "srr") r.swgap[0][0] = (int)v; else if (k == "srw") r.swgap[0][1] = (int)v;
                else if (k == "swr") r.swgap[1][0] = (int)v; else if (k == "sww") r.swgap[1][1] = (int)v;
                else if (k == "lanes") r.lanes = (int)(v > 0 ? v : 1);
                else if (k == "bursts") r.bursts = (int)(v > 0 ? v : 1);   // (1.14.23)
                else if (k == "refi") r.refi = v; else if (k == "rfc") r.rfc = v;   // (1.14.24): the part's all-bank refresh
                else if (k == "datafirst") r.dataFirst = v != 0;   // (1.14.25): noc.det_bus_data_first
                else if (k == "starve") r.starve = v;                 // (1.14.27): noc.bus_starve_clocks
                else if (k == "runlines") r.runLines = (int)(v > 0 ? v : 1);   // (1.14.27): noc.bus_run_lines
                else if (k == "calendar") r.calendar = v != 0;     // (1.14.27): noc.det_bus_lane_state
                else if (k == "path") r.path = v != 0;             // (1.14.27): noc.det_bus_lane_state: path
                else topoFail(filename, lineno, "bus " + slv + ": unknown field '" + k + "'");
            }
        } else if (token == "pipe") {
            std::string slv, sst, extra;
            iss >> slv >> sst;
            long lv = -1, st = 0;
            if (!topoInt(slv, lv) || !topoInt(sst, st))
                topoFail(filename, lineno, "expected 'pipe <level> <stages>', got '" + line + "'");
            if (lv < 0 || lv > 6)
                topoFail(filename, lineno, "pipe level " + slv + " is not a hierarchy level (0 subarray .. 6 system)");
            if (st < 1)
                topoFail(filename, lineno, "pipe " + slv + ": " + sst + " stage(s); a router has at least 1");
            if (iss >> extra)
                topoFail(filename, lineno, "pipe " + slv + ": unexpected field '" + extra + "' (pipe <level> <stages>)");
            if (pipe_of_level.count((int)lv))
                topoFail(filename, lineno, "pipe " + slv + " is given twice (first on line " +
                         std::to_string(pipe_of_level[(int)lv].second) + ")");
            pipe_of_level[(int)lv] = std::make_pair(st, lineno);
        }
    }

    if (num_routers == 0) {
        throw std::runtime_error("Topology file missing 'routers' count");
    }
    for (const auto& br : t.bus_rules)
        if (t.rate_line && (br.second.calendar || br.second.path))
            topoFail(filename, t.rate_line, "a link's rate and a bus that books its bursts ahead (calendar, path) exclude each other (it books by the links' widths)");
    /* (1.12.230): a pipe line sets the stages of every router the rlevel lines put at its level; a level no router
     * sits at is refused (the line would set nothing). */
    for (const auto& kv : pipe_of_level) {
        bool any = false;
        for (const auto& rl : router_level)
            if (rl.second == kv.first && rl.first < num_routers) { any = true; break; }
        if (!any)
            topoFail(filename, kv.second.second, "pipe " + std::to_string(kv.first) +
                     ": no router is at that level (the rlevel lines place none there)");
    }

}

} // namespace

void
TopologyBuilders::validateFile(const std::string& filename)
{
    TopoParsed t;
    topoParse(filename, t);
}

TopologyResult
TopologyBuilders::buildFromFile(const std::string& filename,
                                uint32_t vcs_per_vnet, uint32_t virt_nets,
                                Cycles link_latency, Cycles router_latency,
                                uint32_t width)
{
    // Optional per-link latency (cycles) and width (bits): -1 / 0 mean
    // "inherit the global link_latency / width". This lets a CUSTOM topology
    // file encode a real DRAM hierarchy where each layer's link carries its
    // own per-layer latency and channel width (the per-link latency+bw target).
    TopoParsed t;
    topoParse(filename, t);
    uint32_t num_routers = t.num_routers, num_endpoints = t.num_endpoints;
    std::vector<TopoExtEntry>& ext_entries = t.ext_entries;
    std::vector<TopoIntEntry>& int_entries = t.int_entries;
    const std::map<uint32_t, int>& router_level = t.router_level;
    const std::map<int, std::pair<long, int>>& pipe_of_level = t.pipe_of_level;
    const bool rtt_buffers = t.rtt_buffers;
    if (num_endpoints == 0) num_endpoints = num_routers;

    // -- Tree detection for up*/down* deadlock-free routing ------------------
    // The detailed DRAM topology is a rooted tree (ROOT = router 0; each edge
    // emitted in BOTH directions). On a tree, shortest-path routing is
    // up-to-LCA-then-down, which is deadlock-free PROVIDED the up- and
    // down-phases use disjoint VC classes. We detect a clean rooted tree here
    // and, if found, (a) instantiate TreeRouters that enforce up/down VC-class
    // separation and (b) name each internal outport "Up"/"Down" so the router
    // can classify it. Any non-tree CUSTOM graph falls back to plain Routers
    // with generic "Port<i>" names + table routing (unchanged behavior).
    //
    // depth[r] = BFS hop distance from ROOT(0) over the undirected adjacency.
    // is_tree = every router reachable from 0 AND undirected edge count
    //           (== int_entries/2, since each edge is emitted both ways)
    //           equals num_routers-1 (the defining property of a tree).
    std::vector<int> depth(num_routers, -1);
    bool is_tree = false;
    {
        std::vector<std::vector<uint32_t>> undirected_adj(num_routers);
        size_t directed_edges = 0;
        bool in_range = true;
        for (auto& e : int_entries) {
            if (e.src >= num_routers || e.dst >= num_routers) {
                in_range = false; break;
            }
            undirected_adj[e.src].push_back(e.dst);
            directed_edges++;
        }
        if (in_range) {
            // BFS from ROOT(0)
            std::vector<uint32_t> q;
            q.push_back(0);
            depth[0] = 0;
            size_t head = 0;
            uint32_t visited = 1;
            while (head < q.size()) {
                uint32_t u = q[head++];
                for (uint32_t v : undirected_adj[u]) {
                    if (depth[v] == -1) {
                        depth[v] = depth[u] + 1;
                        visited++;
                        q.push_back(v);
                    }
                }
            }
            // Clean rooted tree: all routers reached AND exactly
            // (num_routers - 1) undirected edges (each emitted twice).
            is_tree = (visited == num_routers) &&
                      (directed_edges == (size_t)(num_routers - 1) * 2);
        }
        if (!is_tree) {
            std::fill(depth.begin(), depth.end(), -1);
        }
    }

    TopologyResult result;
    result.topology = new Topology(num_routers);
    // 1.11.94: name used in routing refusals only.
    /* (1.12.233): each router's pipe stages (rp.latency), the receiving end of the
     * credit round trip below: its level's pipe line, else the network's. */
    std::vector<Cycles> router_stages(num_routers, router_latency);
    for (const auto& rl : router_level) {
        if (rl.first >= num_routers) continue;
        auto pl = pipe_of_level.find(rl.second);
        if (pl != pipe_of_level.end()) router_stages[rl.first] = Cycles(pl->second.first);
    }
    /* (1.12.233): the credit round trip of a link, in cycles -- the credits a VC
     * needs so that the link never waits for one. A flit the sender's crossbar
     * puts out at cycle t is on the link at t+1, reaches the receiver at
     * t+1+L, is switched out after the receiver's pipe stages at t+L+p and
     * frees its credit, which is on the credit link at t+L+p+1, back at
     * t+L+p+1+Lc and usable by the sender's switch allocation in that cycle:
     * L + p + Lc + 1. A network interface acts as a 1-stage receiver, and as
     * a sender it reads its credits after it has sent in a cycle (one more). */
    auto rtt = [](Cycles L, Cycles Lc, Cycles p, uint32_t extra) -> uint32_t {
        return policyRtt(L, Lc, p, extra);   // (1.12.233): never below the network's depth
    };
    /* (1.12.233): every CUSTOM file follows the network's rule (a hand-written one too); explicit per-level depths,
     * by the routers' rlevel levels, win over it. */
    const bool any_rtt = !s_depth.fixed && (rtt_buffers || s_depth.rtt);
    auto lvlOf = [&](uint32_t r) -> int { auto it = router_level.find(r); return (it != router_level.end() && it->second >= 0 && it->second <= 6) ? it->second : -1; };
    auto explicitIn = [&](uint32_t r) -> int { const int l = lvlOf(r); return (l >= 0 && s_depth.level_in[l] > 0) ? s_depth.level_in[l] : 0; };
    auto explicitOut = [&](uint32_t r) -> int { const int l = lvlOf(r); return (l >= 0 && s_depth.level_out[l] > 0) ? s_depth.level_out[l] : 0; };
    if (any_rtt) result.in_depth.assign(num_routers, {});

    result.topology->setName("CUSTOM (" + filename + ")");

    if (!is_tree)   // (1.14.27): a bus in another graph has no up and down classes; its booking modes were built for the tree
        for (const auto& br : t.bus_rules)
            if (br.second.calendar || br.second.path)
                throw std::runtime_error("Topology file " + filename + ": a bus that books its bursts ahead (calendar, path) needs a rooted tree");

    /* (1.14.27): in path mode, give each VC class enough VCs so a booked line never blocks for lack of a VC
     * (lines that can stream through a port at once + lines the store chain can hold) and a depth of at least
     * one line's flits, while preserving the configured VCs/depths for store capacity calculation. */
    bool is_path = false;
    for (const auto& kv : t.bus_rules) {
        if (kv.second.on && kv.second.path) { is_path = true; break; }
    }
    const uint32_t data_flits = std::max(1u, s_depth.packet);   // path mode
    /* linkrate auto: a flit is as wide as the narrowest link of the file, for every message, so no link is faster than its
     * width; a wider one passes floor(width / flit) flits per tick. (`width` is the network's own figure, the widest level's
     * in a DRAM network.) Without it a message is cut by the width of its source's own link. A link with a rate counts with
     * the largest power of two not above it, and passes the flits its rate gives, paced to the fraction (NetworkLink). */
    auto flitOf = [&](uint32_t w, double rate) -> uint32_t {
        if (!(rate > 0)) return w > 0 ? w : width;
        uint32_t p = 1; while (p < (1u << 30) && 2.0 * p <= rate) p *= 2;
        return p;
    };
    uint32_t flit_w = 0;
    if (t.linkrate_auto) {
        flit_w = UINT32_MAX;
        for (const auto& e : ext_entries) flit_w = std::min(flit_w, flitOf(e.width, e.rate));
        for (const auto& e : int_entries) flit_w = std::min(flit_w, flitOf(e.width, e.rate));
        if (flit_w == 0 || flit_w == UINT32_MAX) flit_w = std::max(1u, width);
    }
    auto linkRate = [&](uint32_t eff_w, double rate = 0) -> uint32_t {
        if (flit_w && rate > 0) return std::max(1u, (uint32_t)std::ceil(rate / flit_w - 1e-9));
        return flit_w ? std::max(1u, eff_w / flit_w) : 1u;
    };
    const uint32_t line_flits = flit_w ? (std::max(1u, s_depth.data_bits) + flit_w - 1) / flit_w : data_flits;
    auto wideMinDepth = [&](uint32_t k, Cycles L, Cycles Lc, Cycles p, uint32_t extra) -> uint32_t {
        const uint32_t rt = (uint32_t)(uint64_t(L) + uint64_t(Lc) + uint64_t(p) + 1 + extra);
        return std::min(k * rt, line_flits);
    };
    const uint32_t fallback_cfg_d = s_depth.cfg_buffers_per_vc > 0
        ? s_depth.cfg_buffers_per_vc
        : (s_depth.floor > 0 ? s_depth.floor : 2u);
    uint32_t eff_vcs_per_vnet = vcs_per_vnet;
    result.bus_path_mode = is_path;
    result.flit_bits = flit_w;
    result.cfg_vcs_per_vnet = vcs_per_vnet;
    result.cfg_buffers_per_vc = fallback_cfg_d;
    if (is_path) {
        const uint32_t cfg_up = (vcs_per_vnet <= 1) ? vcs_per_vnet : vcs_per_vnet / 2;
        const uint32_t cfg_dn = (vcs_per_vnet <= 1) ? vcs_per_vnet : vcs_per_vnet - cfg_up;
        const uint32_t cfg_class_vcs = std::max(cfg_up, cfg_dn);
        uint32_t max_cfg_d = fallback_cfg_d;
        for (const auto& e : ext_entries) {
            Cycles eff_lat = (e.latency >= 0) ? Cycles(e.latency) : link_latency;
            uint32_t eff_w = (e.width > 0) ? e.width : width;
            const uint32_t k = linkRate(eff_w);
            const Cycles cred = e.span ? Cycles(1) : eff_lat;
            const int x_in = (e.router < num_routers) ? explicitIn(e.router) : 0;
            uint32_t d_in = x_in ? (uint32_t)x_in : (any_rtt && e.router < num_routers
                                 ? rtt(eff_lat, cred, router_stages[e.router], 1) : 0);
            if (k > 1 && !s_depth.fixed && x_in == 0 && e.router < num_routers)
                d_in = std::max(d_in, wideMinDepth(k, eff_lat, cred, router_stages[e.router], 1));
            const uint32_t cfg_d = d_in > 0 ? d_in : fallback_cfg_d;
            if (cfg_d > max_cfg_d) max_cfg_d = cfg_d;
        }
        for (const auto& e : int_entries) {
            Cycles eff_lat = (e.latency >= 0) ? Cycles(e.latency) : link_latency;
            uint32_t eff_w = (e.width > 0) ? e.width : width;
            const uint32_t k = linkRate(eff_w);
            const Cycles cred = e.span ? Cycles(1) : eff_lat;
            int x = (e.dst < num_routers) ? explicitIn(e.dst) : 0;
            if (!x && e.src < num_routers) x = explicitOut(e.src);
            uint32_t d = x ? (uint32_t)x : (any_rtt && e.dst < num_routers ? rtt(eff_lat, cred, router_stages[e.dst], 0) : 0);
            if (k > 1 && !s_depth.fixed && x == 0 && e.dst < num_routers)
                d = std::max(d, wideMinDepth(k, eff_lat, cred, router_stages[e.dst], 0));
            const uint32_t cfg_d = d > 0 ? d : fallback_cfg_d;
            if (cfg_d > max_cfg_d) max_cfg_d = cfg_d;
        }
        uint32_t max_pipe = 1;
        for (uint32_t i = 0; i < num_routers; ++i) {
            if ((uint32_t)router_stages[i] > max_pipe) max_pipe = (uint32_t)router_stages[i];
        }
        // Longest non-bus chain in the tree + 1 = max routers in one store chain
        std::vector<char> has_rules(num_routers, 0);
        std::vector<std::vector<uint32_t>> adj(num_routers);
        for (uint32_t i = 0; i < num_routers; ++i) {
            auto br = t.bus_rules.find(lvlOf(i));
            if (br != t.bus_rules.end() && br->second.on) has_rules[i] = 1;
        }
        std::vector<uint32_t> in_deg(num_routers, 0);
        for (const auto& e : ext_entries) {
            if (e.router < num_routers) in_deg[e.router]++;
        }
        for (const auto& e : int_entries) {
            if (e.src < num_routers && e.dst < num_routers) {
                adj[e.src].push_back(e.dst);
                in_deg[e.dst]++;
            }
        }
        uint32_t max_bus_fanin = 1;
        for (uint32_t i = 0; i < num_routers; ++i) {
            if (has_rules[i] && in_deg[i] > max_bus_fanin) max_bus_fanin = in_deg[i];
        }
        int max_nonbus_path = 0;
        std::vector<char> vis(num_routers, 0);
        for (uint32_t i = 0; i < num_routers; ++i) {
            if (has_rules[i] || vis[i]) continue;
            auto bfsFar = [&](uint32_t start) -> std::pair<uint32_t, int> {
                std::vector<int> dist(num_routers, -1);
                std::vector<uint32_t> q;
                q.push_back(start); dist[start] = 0;
                uint32_t best = start; int bestd = 0;
                for (size_t h = 0; h < q.size(); ++h) {
                    uint32_t u = q[h]; vis[u] = 1;
                    for (uint32_t v : adj[u]) {
                        if (!has_rules[v] && dist[v] == -1) {
                            dist[v] = dist[u] + 1;
                            q.push_back(v);
                            if (dist[v] > bestd) { bestd = dist[v]; best = v; }
                        }
                    }
                }
                return {best, bestd};
            };
            auto p1 = bfsFar(i);
            auto p2 = bfsFar(p1.first);
            if (p2.second + 1 > max_nonbus_path) max_nonbus_path = p2.second + 1;
        }
        const uint32_t max_seg_hops = (uint32_t)(1 + max_nonbus_path);
        const uint32_t store_lines = (max_bus_fanin + max_seg_hops) * cfg_class_vcs * max_cfg_d;
        const uint32_t stream_lines = max_pipe + data_flits + cfg_class_vcs;
        const uint32_t v_class = store_lines + stream_lines;
        eff_vcs_per_vnet = 2u * v_class;
    }
    /* (1.14.27, noc.bus_channels): a DRAM bus is scheduled and has no virtual channels; the lines that wait for a later bus must not keep
     * another line from a free one. Every link with a bus at one end gets bus_channels VCs, in the simulation only (the configured count
     * stays in area and power); a link between two routers lets its sender take no more than the configured VCs of a class. */
    const bool more_vcs = !is_path && is_tree && t.bus_channels > vcs_per_vnet && vcs_per_vnet >= 2;
    if (more_vcs) eff_vcs_per_vnet = t.bus_channels + (t.bus_channels & 1u);
    auto onBus = [&](uint32_t r) { if (r >= num_routers) return false; auto br = t.bus_rules.find(lvlOf(r)); return br != t.bus_rules.end() && br->second.on; };
    auto classUse = [&](bool bus) -> uint32_t { return (more_vcs && !bus) ? vcs_per_vnet / 2 : 0u; };

    for (uint32_t i = 0; i < num_routers; i++) {
        if (t.bus_levels.count(lvlOf(i))) {
            /* (1.12.259): a router of a bus level is a shared bus: one transfer per cycle over all its ports
             * (BusArbiter), in the tree's up/down VC classes, its pipe and buffers as the level's routers'. */
            GarnetRouterParams rp;
            rp.name = "tree_bus" + std::to_string(i);
            rp.router_id = i;
            rp.vcs_per_vnet = eff_vcs_per_vnet;
            rp.virt_nets = virt_nets;
            rp.latency = router_stages[i];
            rp.width = flit_w ? flit_w : width;
            BusArbiter* bus = new BusArbiter(rp);
            bus->setUpDown(is_tree);
            { auto br = t.bus_rules.find(lvlOf(i)); if (br != t.bus_rules.end()) bus->setDramRules(br->second); }   // (1.14.21)
            result.routers.push_back(bus);
        } else if (is_tree) {
            // up*/down* deadlock-free router (VC-class separation).
            GarnetRouterParams rp;
            rp.name = "tree_router" + std::to_string(i);
            rp.router_id = i;
            rp.vcs_per_vnet = eff_vcs_per_vnet;
            rp.virt_nets = virt_nets;
            rp.latency = router_stages[i];   // (1.12.233)
            rp.width = flit_w ? flit_w : width;
            result.routers.push_back(new TreeRouter(rp));
        } else {
            result.routers.push_back(
                makeRouter(i, eff_vcs_per_vnet, virt_nets, router_stages[i], flit_w ? flit_w : width));   // (1.12.233)
        }
    }

    for (uint32_t i = 0; i < num_endpoints; i++) {
        result.nis.push_back(makeNI(i, eff_vcs_per_vnet, virt_nets));
    }

    // External links
    if (ext_entries.empty()) {
        for (uint32_t i = 0; i < num_endpoints; i++) {
            uint32_t router_id = i % num_routers;
            const uint32_t eff_d = is_path ? std::max(fallback_cfg_d, data_flits) : 0;
            GarnetExtLink* elink = makeExtLink(i, i, router_id,
                                               link_latency,
                                               eff_vcs_per_vnet, virt_nets, width,
                                               -1, eff_d, eff_d, is_path, is_path,
                                               fallback_cfg_d, fallback_cfg_d,
                                               1, flit_w, classUse(onBus(router_id)));
            result.ext_links.push_back(elink);
            result.topology->addExternalLink(elink);
        }
    } else {
        uint32_t ext_id = 0;
        for (auto& e : ext_entries) {
            Cycles  eff_lat = (e.latency >= 0) ? Cycles(e.latency) : link_latency;
            uint32_t eff_w  = (e.width   >  0) ? e.width           : width;
            const uint32_t k = linkRate(eff_w, e.rate);
            const Cycles cred = e.span ? Cycles(1) : eff_lat;   // (1.12.233)
            const int x_in = (e.router < num_routers) ? explicitIn(e.router) : 0;    // (1.12.233): explicit, by level
            const int x_out = (e.router < num_routers) ? explicitOut(e.router) : 0;
            uint32_t d_in  = x_in ? (uint32_t)x_in : (any_rtt && e.router < num_routers
                                 ? rtt(eff_lat, cred, router_stages[e.router], 1) : 0);   // NI sends, the router receives
            uint32_t d_out = x_out ? (uint32_t)x_out : (any_rtt ? rtt(eff_lat, cred, Cycles(1), 0) : 0);   // the router sends, the NI receives
            if (k > 1 && !s_depth.fixed) {
                if (x_in == 0 && e.router < num_routers)
                    d_in = std::max(d_in, wideMinDepth(k, eff_lat, cred, router_stages[e.router], 1));
                if (x_out == 0)
                    d_out = std::max(d_out, wideMinDepth(k, eff_lat, cred, Cycles(1), 0));
            }
            if (d_in && !result.in_depth.empty()) result.in_depth[e.router].push_back(d_in);
            const uint32_t cfg_d_in = d_in > 0 ? d_in : fallback_cfg_d;
            const uint32_t cfg_d_out = d_out > 0 ? d_out : fallback_cfg_d;
            const uint32_t eff_d_in = is_path ? std::max(cfg_d_in, data_flits) : d_in;
            const uint32_t eff_d_out = is_path ? std::max(cfg_d_out, data_flits) : d_out;
            GarnetExtLink* elink = makeExtLink(ext_id++, e.endpoint, e.router,
                                               eff_lat,
                                               eff_vcs_per_vnet, virt_nets, eff_w,
                                               e.span ? 1 : -1, eff_d_in, eff_d_out,
                                               is_path ? true : (x_in > 0),
                                               is_path ? true : (x_out > 0),
                                               cfg_d_in, cfg_d_out,
                                               k, flit_w, classUse(onBus(e.router)), e.rate);   // (1.12.233)
            result.ext_links.push_back(elink);
            result.topology->addExternalLink(elink);
        }
    }

    // Internal links
    uint32_t int_id = 0;
    for (auto& e : int_entries) {
        // For a rooted tree, name the SRC outport by its direction so the
        // TreeRouter can apply up/down VC-class separation: an edge toward
        // lower depth (toward ROOT) is "Up"; toward higher depth (toward
        // leaves) is "Down". The DST inport name is the opposite. Non-tree
        // CUSTOM graphs keep the generic, direction-agnostic "Port<i>" names.
        std::string src_port, dst_port;
        if (is_tree && depth[e.src] >= 0 && depth[e.dst] >= 0 &&
            depth[e.src] != depth[e.dst]) {
            bool down = depth[e.dst] > depth[e.src];  // src -> dst goes deeper
            src_port = down ? "Down" : "Up";
            dst_port = down ? "Up"   : "Down";
        } else {
            src_port = "Port" + std::to_string(int_id);
            dst_port = src_port;
        }
        Cycles  eff_lat = (e.latency >= 0) ? Cycles(e.latency) : link_latency;
        uint32_t eff_w  = (e.width   >  0) ? e.width           : width;
        const uint32_t k = linkRate(eff_w, e.rate);
        const Cycles cred = e.span ? Cycles(1) : eff_lat;   // (1.12.233)
        int x = (e.dst < num_routers) ? explicitIn(e.dst) : 0;       // (1.12.233): the receiver's level first,
        if (!x && e.src < num_routers) x = explicitOut(e.src);       // then the sender's
        uint32_t d = x ? (uint32_t)x : (any_rtt && e.dst < num_routers ? rtt(eff_lat, cred, router_stages[e.dst], 0) : 0);
        if (k > 1 && !s_depth.fixed && x == 0 && e.dst < num_routers)
            d = std::max(d, wideMinDepth(k, eff_lat, cred, router_stages[e.dst], 0));
        if (d && !result.in_depth.empty() && e.dst < num_routers) result.in_depth[e.dst].push_back(d);
        const uint32_t cfg_d = d > 0 ? d : fallback_cfg_d;
        const uint32_t eff_d = is_path ? std::max(cfg_d, data_flits) : d;
        GarnetIntLink* link = makeIntLink(int_id++,
            e.src, e.dst, src_port, dst_port,
            eff_lat, eff_vcs_per_vnet, virt_nets, eff_w,
            e.span ? 1 : -1, eff_d, is_path ? true : (x > 0), cfg_d,
            k, flit_w, classUse(onBus(e.src) || onBus(e.dst)), e.rate);   // (1.12.233)
        result.int_links.push_back(link);
        result.topology->addInternalLink(link);
    }

    return result;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5

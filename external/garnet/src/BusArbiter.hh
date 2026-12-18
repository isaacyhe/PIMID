/*
 * BusArbiter -- shared-bus arbiter for Garnet BUS topology.
 *
 * Replaces the crossbar-style router at the center of a BUS topology.
 * A real shared bus allows only ONE transfer per cycle across all ports.
 * This arbiter enforces that constraint via single-grant round-robin
 * switch allocation: each cycle, at most one input port wins the bus
 * and its flit traverses the switch.
 *
 * Inherits from Router so it plugs directly into Garnet's topology
 * infrastructure (NIs, Links, routing tables all work unchanged).
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_0_BUSARBITER_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_BUSARBITER_HH__

#include <vector>

#include "Router.hh"

namespace gem5 {
namespace ruby {
namespace garnet {

class BusArbiter : public Router {
  public:
    using Params = GarnetRouterParams;
    BusArbiter(const Params &p);
    ~BusArbiter() = default;

    void wakeup() override;
    void init() override;
    void resetStats();
    /* (1.12.259): a bus inside a CUSTOM tree takes the tree's up/down VC classes (see TreeRouter): a packet
     * injected here starts in the UP class, a DOWN outport promotes it to the DOWN class, and an output VC
     * is drawn only from its class. Off (the BUS topology) = one shared VC pool, as before. */
    void setUpDown(bool on) { m_updown = on; }

    /* (1.14.21): a bus of the DRAM's in-memory network follows the standard's column rules. Data bursts (a read's
     * reply, a write's request: SimpleMessage bus tag, direction 1 or 2) start at least gap[a][b] cycles after the
     * previous burst of the bus (a, b: 0 read, 1 write), at least swgap[a][b] when the two come from different ranks;
     * a half-duplex bus pays the turnaround between a read and a write there. lanes: independent copies of the rule
     * (pseudo-channels). Control messages and the later flits of a burst are not held; (1.14.23) a line message whose burst
     * is narrower than the line books `bursts` bursts, spread over its flits on the link. Off (the default) = as before. */
    struct DramRules {
        bool on = false;
        int gap[2][2] = {{0, 0}, {0, 0}};
        int swgap[2][2] = {{0, 0}, {0, 0}};
        int lanes = 1;
        int occ = 0;     // the burst's own time on the bus: no burst starts sooner than this after the previous one
        int level = 0;   // the tree level of the bus (the debug trace's label)
        int bursts = 1;  // (1.14.23): the data bursts one line message books on the bus (ceil(line bits / the bits of one burst))
        long refi = 0, rfc = 0;   // (1.14.24): the part's all-bank refresh, in network cycles: no burst in [k refi, k refi + rfc), k >= 1 (0: none)
        bool dataFirst = false;   // (1.14.25): data bursts first: a flit that starts none does not take the bus's cycle (noc.det_bus_data_first)
    };
    /* debug trace (PIMID_DEBUG_CHECKS): the replay batch the grants belong to, and its base cycle in the device's clock */
    /* (1.14.21): each replay batch restarts the network's clock at 0, but the batches' spans overlap on the simulated axis (a
     * batch drains past its phase). A lane's last grant is kept on the simulated axis (device cycles: the batch's base cycle plus
     * the tick times s_ratio, device cycles per tick), so the next batch finds the bus as busy as it was: one bus cannot start two
     * bursts closer than their spacing whichever batch they belong to. */
    static void setBatch(uint64_t seq, uint64_t base, double ratio) { s_batch = seq; s_base = base; s_ratio = ratio; }
    static inline uint64_t s_batch = 0, s_base = 0;
    static inline double s_ratio = 1.0;
    struct DramCounters {
        uint64_t reqRd = 0, reqWr = 0, reqCtrl = 0;   // messages granted their first flit, by direction
        uint64_t flits = 0, dataFlits = 0;            // flits carried; of them, flits of read or write data
        uint64_t slot = 0;                            // cycles the column rate reserves (sum of the bursts' own spacing)
        uint64_t turnRw = 0, turnWr = 0, turnRank = 0;   // cycles a read-to-write, write-to-read or rank switch adds to the stream
        uint64_t wait = 0, waitN = 0, maxWait = 0;    // cycles data bursts waited for the bus beyond the router pipe, and how many
    };
    void setDramRules(const DramRules& r) { m_rules = r; m_lane.assign((size_t)(r.lanes > 0 ? r.lanes : 1), Lane()); }
    bool hasDramRules() const { return m_rules.on; }
    const DramCounters& dramCounters() const { return m_cnt; }
    uint64_t dramLaneSlot(int lane) const { return m_laneSlot[lane & 7]; }   // (load pricing) the column-rate cycles one lane has reserved, cumulative
    /* (1.14.24, load pricing): the first device cycle a burst of the lane's last kind could start (its last burst plus its own
     * spacing, on the simulated axis); 0 = no burst yet */
    int dramLanes() const { return (int)m_lane.size(); }
    double dramLaneFree(int lane) const {
        if (lane < 0 || (size_t)lane >= m_lane.size() || !m_lane[(size_t)lane].valid) return 0.0;
        const Lane& L = m_lane[(size_t)lane];
        const int d = L.dir - 1;
        return L.abs + (double)std::max(m_rules.gap[d][d], m_rules.occ) * s_ratio;
    }
  private:
    struct Lane { bool valid = false; int dir = 0; int grp = 0; Tick start = 0; double abs = 0.0; };
    uint64_t m_lastBatch = 0;
    DramRules m_rules;
    std::vector<Lane> m_lane;
    DramCounters m_cnt;
    uint64_t m_laneSlot[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    Tick m_lastWake = 0;
    bool dramTag(flit* f, int& dir, int& grp, int& lane) const;
    bool dramGate(int inport, int invc);
    void dramGrant(flit* f);
    bool m_updown = false;
    bool isDownOutport(int outport) const;
    int vcClassOf(int vc) const;
    void getClassRange(int vnet, int vc_class, int &lo, int &hi) const;
    int targetClass(int inport, int invc, int outport) const;
    // SA-I: per-input VC selection (same as crossbar SA-I)
    void arbitrate_inports();

    // SA-II: single-grant bus arbitration (replaces crossbar SA-II)
    void arbitrate_bus();

    // Check if a flit from (inport, invc) can send to (outport, outvc)
    bool send_allowed(int inport, int invc, int outport, int outvc);

    // Allocate a free VC on the output port
    int vc_allocate(int outport, int inport, int invc);

    // Which vnet does this VC belong to?
    int get_vnet(int invc);

    // Reschedule if flits are ready next cycle
    void check_for_wakeup();

    // Per-input request state (populated by SA-I, consumed by SA-II)
    std::vector<int> m_port_requests;   // inport -> requested outport (-1 = none)
    std::vector<int> m_vc_winners;      // inport -> winning VC

    // Per-input round-robin for VC selection
    std::vector<int> m_round_robin_invc;

    // Global round-robin pointer for bus grant
    int m_bus_rr;

    int m_num_inports;
    int m_num_outports;
    int m_num_vcs;
    int m_vc_per_vnet;

    double m_arbiter_activity;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_BUSARBITER_HH__

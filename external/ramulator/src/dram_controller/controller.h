#ifndef RAMULATOR_CONTROLLER_CONTROLLER_H
#define RAMULATOR_CONTROLLER_CONTROLLER_H

#include <functional>
#include <vector>
#include <deque>
#include <array>
#include <map>
#include <string>

#include <spdlog/spdlog.h>
#include <yaml-cpp/yaml.h>

#include "base/base.h"
#include "dram/dram.h"
#include "dram_controller/scheduler.h"
#include "dram_controller/plugin.h"
#include "dram_controller/refresh.h"
#include "dram_controller/rowpolicy.h"


namespace Ramulator {

class IDRAMController : public Clocked<IDRAMController> {
  RAMULATOR_REGISTER_INTERFACE(IDRAMController, "Controller", "Memory Controller Interface");

  public:
    IDRAM*  m_dram = nullptr;          
    IScheduler*   m_scheduler = nullptr;
    IRefreshManager*   m_refresh = nullptr;
    IRowPolicy*   m_rowpolicy = nullptr;
    std::vector<IControllerPlugin*> m_plugins;

    int m_channel_id = -1;
    /* PIMID 1.12.18 (row policy): set by PimidSourceRowPolicy when the HOST policy is
     * closed page with auto-precharge: a host column command (source_id 1/3, lock-step shadows 4/6) is issued as
     * RDA/WRA when no other queued request hits its row (chosen at issue; PE requests: open page). */
    bool m_pimid_host_autoprecharge = false;
    /* PIMID (1.12.151): chips per rank one host request drives in lock step (the chip split; 1 = none). Set from the
     * controller's pimid_lockstep_chips; the row policy closes a host row on every chip of the rank. */
    int m_pimid_lockstep_chips = 1;
    Clk_t pimid_clk() const { return m_clk; }   // PIMID 1.12.18 (row policy): the controller clock, for a row-policy timer
  public:
    /**
     * @brief       Send a request to the memory controller.
     * 
     * @param    req        The request to be enqueued.
     * @return   true       Successful.
     * @return   false      Failed (e.g., buffer full).
     */
    virtual bool send(Request& req) = 0;

    /**
     * @brief       Send a high-priority request to the memory controller.
     * 
     */
    virtual bool priority_send(Request& req) = 0;
    virtual void pimid_maintenance_state(std::ostream&) {}   // PIMID (1.14.27): what waits, for the message when a refresh finds no room

    /* PIMID 1.11.98: this controller's cumulative row
     * hits, misses (bank closed) and conflicts (another row open) and the
     * refresh commands its refresh manager issued. Added to the totals; a
     * controller that does not keep them adds nothing. */
    virtual void pimid_ctrl_totals(uint64_t& /*hits*/, uint64_t& /*misses*/,
                                   uint64_t& /*conflicts*/, uint64_t& /*refreshes*/) const {}
    /* PIMID (1.14.21): the controller's live queue sizes, write-drain thresholds and scheduler cap, as text, for the DRAM
     * trace header (the values the run's controller really runs with, not the defaults of the source). */
    virtual std::string pimid_describe() const { return ""; }
    /* PIMID 1.12.18: activate commands this controller ISSUED (every command
     * whose meta is_opening), cumulative; refresh-forced re-opens included. */
    virtual void pimid_cmd_totals(uint64_t& /*activates*/) const {}
    /* PIMID (1.12.273): the activation window at the ACTs this controller issued (generic_dram_controller.cpp
     * pimid_win_count): probed, under a kept window, waited for it, the DRAM cycles it added, the largest (maxd takes the
     * larger; the others add), breaches */
    virtual void pimid_win_totals(uint64_t& /*probed*/, uint64_t& /*kept*/, uint64_t& /*acts*/, uint64_t& /*cycles*/,
                                  uint64_t& /*maxd*/, uint64_t& /*brk*/) const {}
    /* PIMID (1.12.286): the same by window unit (the node the window sits at), named "channel0.rank1": ACTs under the window,
     * waited for it, the DRAM cycles it added, the largest (the largest of two entries is kept; the others add), breaches */
    virtual void pimid_win_units(std::map<std::string, std::array<uint64_t, 5>>& /*units*/) const {}
    /* PIMID 1.12.18: chip ACTs of the host lock-step requests beyond chip 0 and the
     * candidate-cycles a host command waited for the DIMM CA bus; (1.12.151): the host commands that took a CA-bus
     * slot (one per rank-wide command) and the ACTs among them */
    virtual void pimid_chip_totals(uint64_t& /*shadowActs*/, uint64_t& /*caWaits*/, uint64_t& /*caCmds*/, uint64_t& /*caActs*/) const {}
    /* PIMID (1.12.169): the host data bus at bank-parallel placements -- the host column commands that took it and the
     * burst clocks it carried */
    virtual void pimid_hdb_totals(uint64_t& /*cmds*/, uint64_t& /*burstClocks*/) const {}
    /* PIMID (1.14.26): host/PE arbitration counters: [0,1] PE rd/wr refused, [2] host wr refused by Q,
     * [3,4] read drain turns/cmds, [5,6] write drain turns/cmds, [7,8] bypass holds/lapses,
     * [9,10] max wait in clocks of host reads/writes (arrive to column command), [11] the clock the longest read wait ended */
    virtual void pimid_hdb_arb_totals(std::array<uint64_t, 12>& /*v*/) const {}
    virtual void pimid_refresh_totals(std::array<uint64_t, 10>& /*v*/) const {}   // PIMID (1.14.27): refreshes against requests
    /* PIMID (1.14.27): a timetable of another user of the channel's wires (memory.dram.timetable): phases of (clocks, unit clocks),
     * policy 1 observe, 2 hold, 3 yield, start in clocks from now. false: this controller has none. Totals: [0] start asked,
     * [1] begun, [2] done (clocks from the arming, -1 = not yet), [3] clocks it ran, [4] stopped, [5] stops, [6] ran while a host
     * request was in service, [7] waited for requests in service before it began, [8] clocks of [1]..[2] with a host request in
     * service, [9], [10] the same since [0] (all, in service), [11] host requests served between [1] and [2], [12] phases done */
    virtual bool pimid_timetable(const std::vector<std::array<double, 2>>& /*phases*/, int /*policy*/, int64_t /*startClocks*/) { return false; }
    virtual bool pimid_timetable_totals(std::array<int64_t, 13>& /*v*/) const { return false; }
    /* PIMID (1.14.27): bursts of a rank's relay that read no bank (state registers): they take the rank's wires only; cb at the last.
     * Totals: column reads, writes, chip activates, state bursts, clocks a relay request yielded to the host */
    virtual bool pimid_relay_state(const AddrVec_t& /*a*/, int /*bursts*/, std::function<void()> /*cb*/) { return false; }
    virtual void pimid_relay_totals(std::array<uint64_t, 5>& /*v*/) const {}
    /* PIMID (1.14.22): the column-command spacing probe (generic_dram_controller.cpp pimid_col_probe), merged over controllers */
    virtual void pimid_col_probe(std::array<int64_t, 8>& /*v*/) const {}
    /* PIMID 1.12.20: precharge power-down -- unit-cycles spent in power-down (an open interval counted to now),
     * the power-down units this controller holds, and the power-down exits (each cost tXP) */
    virtual void pimid_pd_totals(uint64_t& /*pdUnitCycles*/, uint64_t& /*units*/, uint64_t& /*exits*/) const {}
    /* PIMID 1.12.18: the row hits / misses / conflicts and
     * activates of the requests sent with source_id 1 (the host's), cumulative. */
    virtual void pimid_src_totals(uint64_t& /*hits*/, uint64_t& /*misses*/,
                                  uint64_t& /*conflicts*/, uint64_t& /*activates*/) const {}
    /* PIMID 1.12.18: the requests sent with source_id 2 or 3 (outside the ROI). */
    virtual void pimid_out_totals(uint64_t& /*hits*/, uint64_t& /*misses*/, uint64_t& /*conflicts*/,
                                  uint64_t& /*activates*/, uint64_t& /*hostActs*/) const {}

    /* PIMID (1.14.19): one PuM primitive on this controller's clock.  Called by
     * the replay when the bank's earlier requests are done.  The controller
     * closes an open row (one PRE at the part's tRP, obeying tRAS/tWR/tRTP as
     * Ramulator does) and then, when the part's own ACT constraint, the
     * controller's activation ledger weighted tokens and tRRD allow it, starts
     * the primitive: its activation enters the node's timing history
     * (pimid_pum_timing) and its bank is held for durTicks.  Returns true when
     * the primitive started, with end = its completion tick; false when the
     * caller must try again at a later tick (the controller may have issued a
     * PRE and returned false).  sub_lo/sub_hi bound the subarrays the
     * primitive occupies (a LISA copy spans its source to its destination
     * inclusive); -1 lets the controller derive the subarray from the
     * address.  A controller without the overlay returns false. */
    virtual bool pimid_pum_try(const AddrVec_t& a, uint32_t tokens_milli, int mode,
                               Clk_t dur_ticks, Clk_t& end, int& cause, Clk_t& cause_at,
                               int sub_lo, int sub_hi) { return false; }
    /* (1.14.19) the per-subarray debug checks (parallel occupancy): primitive
     * pairs that overlapped in one subarray, refresh commands issued while a
     * held subarray they cover was busy, ordinary commands issued to a held
     * subarray, the PREs a primitive issued to close an open row, and
     * parallel PuM ACTs that violated a subarray's own nRC or nRP. */
    virtual void pimid_pum_checks(uint64_t& /*primOverlap*/, uint64_t& /*refOverlap*/,
                                  uint64_t& /*ordOverlap*/, uint64_t& /*preClosed*/,
                                  uint64_t& /*subTimingViol*/) const {}
    /* the level the activation window sits at (see IDRAM::pimid_window_level) */
    virtual int pimid_pum_window_level() { return -1; }
    /* (1.14.19) the refresh commands issued while the run had a PuM cell and
     * how many of them overlapped a primitive's bank hold (a debug check:
     * must be 0), and the ordinary ACTs the PuM gate held by cause. */
    virtual void pimid_pum_refresh(uint64_t& /*cmds*/, uint64_t& /*overlaps*/) const {}
    virtual void pimid_pum_gate(uint64_t& /*window*/, uint64_t& /*trrd*/) const {}
    /* (1.14.19) the power-down entries a PuM primitive caused and the exits a
     * primitive took (its tXP wait). */
    virtual void pimid_pum_pd(uint64_t& /*entries*/, uint64_t& /*exits*/) const {}

    /**
     * @brief       Ticks the memory controller.
     * 
     */
    virtual void tick() = 0;
   
};

}       // namespace Ramulator

#endif  // RAMULATOR_CONTROLLER_CONTROLLER_H
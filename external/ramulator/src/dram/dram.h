#ifndef RAMULATOR_DRAM_DRAM_H
#define RAMULATOR_DRAM_DRAM_H

#include <string>
#include <vector>
#include <map>
#include <functional>

#include "base/base.h"
#include "dram/spec.h"
#include "dram/node.h"

namespace Ramulator {

class IDRAM : public Clocked<IDRAM> {
  RAMULATOR_REGISTER_INTERFACE(IDRAM, "DRAM", "DRAM Device Model Interface")

  /************************************************
   *                Organization
   ***********************************************/   
  public:
    int m_internal_prefetch_size = -1;  // Internal prefetch (xn) size: How many columns are fetched into the I/O? e.g., DDR4 has 8n prefetch.
    SpecDef m_levels;                   // Definition (i.e., names and ids) of the levels in the hierarchy
    Organization m_organization;        // The organization of the device (density, dq, levels)
    int m_channel_width = -1;           // Channel width (should be set by the implementation's config)


  /************************************************
   *             Requests & Commands
   ***********************************************/
  public:
    SpecDef m_commands;                                   // The definition of all DRAM commands
    SpecLUT<Level_t> m_command_scopes{m_commands};        // A LUT of the scopes (i.e., at which organization level) of the DRAM commands
    SpecLUT<DRAMCommandMeta> m_command_meta{m_commands};  // A LUT to check which DRAM command opens a row 

    SpecDef m_requests;                                     // The definition of all requests supported
    SpecLUT<Command_t> m_request_translations{m_requests};  // A LUT of the final DRAM commands needed by every request

    // TODO: make this a priority queue
    std::vector<FutureAction> m_future_actions;  // A vector of requests that requires future state changes

  /************************************************
   *                Node States
   ***********************************************/
  public:
    SpecDef m_states;
    SpecLUT<State_t> m_init_states{m_states};


  /************************************************
   *                   Timing
   ***********************************************/
  public:
    SpecDef m_timings;                      // The names of the timing constraints
    SpecLUT<int> m_timing_vals{m_timings};  // The LUT of the values for each timing constraints

    TimingCons m_timing_cons;           // The actual timing constraints used by Ramulator's DRAM model

    Clk_t m_read_latency = -1;          // Number of cycles needed between issuing RD command and receiving data.

  /***********************************************
   *                   Power
   ***********************************************/
  public:
    bool m_drampower_enable = false;             // Whether to enable DRAM power model

    std::vector<PowerStats> m_power_stats;      // The power stats and counters PER channel PER rank (ch0rank0, ch0rank1... ch1rank0,...)
    SpecDef m_voltages;                         // The names of the voltage constraints
    SpecLUT<double> m_voltage_vals{m_voltages}; // The LUT of the values for each voltage constraints
    SpecDef m_currents;                         // The names of the current constraints
    SpecLUT<double> m_current_vals{m_currents}; // The LUT of the values for each current constraints
    SpecDef m_cmds_counted;

    bool m_power_debug = false;

    /* PIMID 1.11.91: the measured bank-open fraction
     * (dram/pimid_bank_open.h). Implementations that keep the tracker set
     * m_pimid_bank_open_tracked and accumulate the two sums once per tick;
     * the others leave the flag false and the zsim side exports nothing. */
    bool     m_pimid_bank_open_tracked = false;
    uint64_t m_pimid_unit_cycles = 0;        // sum over ticks of units sampled
    uint64_t m_pimid_open_unit_cycles = 0;   // sum over ticks of units with >= 1 bank open

    double s_total_background_energy = 0; // Total background energy consumed by the device
    double s_total_cmd_energy = 0;        // Total command energy consumed by the device
    double s_total_energy = 0;            // Total energy consumed by the device

  /************************************************
   *          Device Behavior Interface
   ***********************************************/   
  public:
    /**
     * @brief   Issues a command with its address to the device.
     * @details
     * Issues the given command with its address to the device. This function should then update
     * the states of involved nodes in the device hierarchy and their timing information.
     * 
     */
    virtual void issue_command(int command, const AddrVec_t& addr_vec) = 0;

    /**
     * @brief    Returns the prequisite command of the given command and address
     * @details  
     * Given a command and its address, this function should return the prequisite 
     * command based on the current state of the device.
     * 
     */
    virtual int get_preq_command(int command, const AddrVec_t& addr_vec) = 0;

    /**
     * @brief     Checks whether the device is ready to accept the given command.
     * @details
     * Given a command, its address, and the current clock cycle, this function should return 
     * whether the current state of the device allows execution of the command.
     * 
     */
    virtual bool check_ready(int command, const AddrVec_t& addr_vec) = 0;

    /* PIMID (1.12.127): the earliest clock at which check_ready(command, addr_vec) can pass while no further command is
     * issued (-1: no timing constraint); -2: the standard does not provide it. */
    virtual Clk_t pimid_ready_at(int command, const AddrVec_t& addr_vec) { return -2; }
    /* PIMID (1.12.229): the update count of a channel's nodes (DRAMNodeBase::m_pimid_ver); nullptr: the standard does not
     * provide it (it is provided with pimid_ready_at) */
    virtual const uint64_t* pimid_chan_ver(int channel) { return nullptr; }
    /* PIMID (1.12.273): the activation-window probe (DRAMNodeBase::pimid_window_probe) at this clock: win / oth take the
     * larger, has / brk are set when found; (1.12.286): wlv takes the level of the window's unit (start it at -1); false: the
     * standard does not provide it */
    virtual bool pimid_window_probe(int command, const AddrVec_t& addr_vec, Clk_t& win, Clk_t& oth, bool& has, bool& brk, int& wlv) { return false; }
    Clk_t pimid_dram_clk() const { return m_clk; }   // PIMID (1.12.229): the clock check_ready compares with

    /**
     * @brief     Checks whether the command will result in a rowbuffer hit
     * @details
     * Given a command and its address, this function should return whether it will
     * hit in an opened rowbuffer.
     * 
     */
    virtual bool check_rowbuffer_hit(int command, const AddrVec_t& addr_vec) = 0;

    /**
     * @brief     
     * @details
     */
    virtual bool check_node_open(int command, const AddrVec_t& addr_vec) = 0;

    /**
     * @brief     An universal interface for the host to change DRAM configurations on the fly
     * @details
     * Provide a universal interface to let the host change the DRAM configurations on the fly (e.g., set refresh mode),
     * given that the host knows what it can configure with the DRAM. This is slow so should NOT be called too often
     * TODO: Alternatively, we can keep adding new functionalities to this DRAM interface...
     * 
     */
    virtual void notify(std::string_view key, uint64_t value) {};

    /**
     * @brief     
    */
    virtual void finalize() {};

    /* PIMID: the region's cold start (simulation.roi_start: cold). Every bank is closed, untimed: a precharge-all
     * command is issued to every node at that command's scope (a rank, a channel or a pseudo channel, as the standard
     * places it) that has a bank open, at the current clock, without waiting for its timing; a node whose banks are all
     * closed gets none (it is already as built). The requests queued before were served first (the caller drains the
     * controller). Returns the number of commands issued; 0 when the standard has no precharge-all command. */
    int pimid_precharge_all() {
      if (!m_commands.contains("PREA") || !m_levels.contains("bank")) return 0;
      const int cmd = m_commands("PREA");
      const int rd = m_commands.contains("RD") ? m_commands("RD") : (m_commands.contains("RD16") ? m_commands("RD16") : -1);
      const int scope = m_command_scopes(cmd), bank = m_levels("bank");
      if (rd < 0 || scope < 0 || scope >= bank || bank >= (int)m_organization.count.size()) return 0;
      AddrVec_t a(m_levels.size(), -1);
      int issued = 0;
      // a bank under the scope node a[0..scope] has a row open (a[lv..] is -1 again on return)
      std::function<bool(int)> anyOpen = [&](int lv) -> bool {
        for (int i = 0; i < m_organization.count[lv]; i++) {
          a[lv] = i;
          const bool open = (lv == bank) ? check_node_open(rd, a) : anyOpen(lv + 1);
          if (open) { a[lv] = -1; return true; }
        }
        a[lv] = -1;
        return false;
      };
      std::function<void(int)> walk = [&](int lv) {
        for (int i = 0; i < m_organization.count[lv]; i++) {
          a[lv] = i;
          if (lv == scope) { if (anyOpen(scope + 1)) { issue_command(cmd, a); issued++; } }
          else walk(lv + 1);
        }
        a[lv] = -1;
      };
      walk(0);
      return issued;
    }

  /************************************************
   *        Interface to Query Device Spec
   ***********************************************/   
  public:
    int get_level_size(std::string name) {
      try {
        int level_idx = m_levels(name);
        return m_organization.count[level_idx];
      } catch (const std::out_of_range& e) {
        return -1;
      }
    }

    /* PIMID (1.14.19): the PuM bank occupancy's handles on the device.  The
     * channel roots registered by DRAMNodeBase let the replay insert a PuM
     * primitive's activation into Ramulator's own timing history and raise a
     * bank's command-ready clocks; both are the state the scheduler reads, so
     * no separate bank timeline is kept.  A technology whose nodes do not
     * register (none in this tree) simply has no PuM occupancy. */
    std::vector<IDRAMNode*> m_pimid_roots;
    void pimid_add_root(IDRAMNode* n) { m_pimid_roots.push_back(n); }
    int pimid_level(const char* name) { return m_levels.contains(name) ? m_levels(name) : -1; }
    int pimid_command(const char* name) { return m_commands.contains(name) ? m_commands(name) : -1; }
    int pimid_timing(const char* name) { return m_timings.contains(name) ? m_timing_vals(name) : -1; }
    /* the deepest level that keeps the four-activation window (window > 1) at
     * an opening command: the node the part's spec places nFAW at (rank on
     * DDR4/DDR5/LPDDR5, pseudochannel on HBM2/HBM3, channel where the channel
     * is the device).  -1: the standard has no window. */
    int pimid_window_level() {
      int best = -1;
      for (int l = 0; l < (int)m_timing_cons.size(); l++) {
        for (int pc = 0; pc < (int)m_timing_cons[l].size(); pc++) {
          for (const auto& t : m_timing_cons[l][pc]) {
            if (t.window <= 1 || t.cmd < 0 || t.cmd >= (int)m_commands.size()) continue;
            if (!m_command_meta(t.cmd).is_opening) continue;
            if (l > best) best = l;
          }
        }
      }
      return best;
    }
    int pimid_act_command() { return pimid_command("ACT") >= 0 ? pimid_command("ACT") : pimid_command("ACT-1"); }
    /* the timing-history update of one PuM activation at the channel of a[0];
     * (1.14.19) window = false skips the part's four-activate constraints,
     * which the PuM token ledger replaces for a primitive */
    bool pimid_pum_timing(int command, const AddrVec_t& a, Clk_t clk, bool window = true) {
      if (a.empty() || a[0] < 0 || a[0] >= (int)m_pimid_roots.size()) return false;
      if (window) m_pimid_roots[(size_t)a[0]]->pimid_update_timing(command, a, clk);
      else m_pimid_roots[(size_t)a[0]]->pimid_update_timing_nowin(command, a, clk);
      return true;
    }
    /* (1.14.19) the same activation in the rank and bank-group history only:
     * the bank level is skipped, so its tRC does not hold ordinary ACTs in
     * other subarrays of the same bank. */
    bool pimid_pum_timing_above(int command, const AddrVec_t& a, Clk_t clk, int skip_level) {
      if (a.empty() || a[0] < 0 || a[0] >= (int)m_pimid_roots.size()) return false;
      m_pimid_roots[(size_t)a[0]]->pimid_update_timing_nowin_above(command, a, clk, skip_level);
      return true;
    }
    /* (1.14.19) the bank node's own ACT ready clock (only its constraints,
     * not the rank's or bank group's), and the row it has open. */
    Clk_t pimid_bank_ready_at(int command, const AddrVec_t& a) {
      if (a.empty() || a[0] < 0 || a[0] >= (int)m_pimid_roots.size()) return -1;
      const int bank = pimid_level("bank");
      if (bank < 0) return -1;
      IDRAMNode* n = m_pimid_roots[(size_t)a[0]];
      for (int l = 1; l <= bank; l++) {
        if (l >= (int)a.size() || !n) return -1;
        n = n->pimid_child(a[l]);
      }
      return n ? n->pimid_ready_at_other(command, a) : -1;
    }
    int pimid_open_row(const AddrVec_t& a) {
      if (a.empty() || a[0] < 0 || a[0] >= (int)m_pimid_roots.size()) return -1;
      const int bank = pimid_level("bank");
      if (bank < 0) return -1;
      IDRAMNode* n = m_pimid_roots[(size_t)a[0]];
      for (int l = 1; l <= bank; l++) {
        if (l >= (int)a.size() || !n) return -1;
        n = n->pimid_child(a[l]);
      }
      return n ? n->pimid_open_row() : -1;
    }
    /* (1.14.19) the earliest clock the non-window constraints allow the
     * command at a: the PuM primitive's own readiness (the ledger carries its
     * window).  -2: the standard does not provide it. */
    Clk_t pimid_ready_at_other(int command, const AddrVec_t& a) {
      if (a.empty() || a[0] < 0 || a[0] >= (int)m_pimid_roots.size()) return -1;
      return m_pimid_roots[(size_t)a[0]]->pimid_ready_at_other(command, a);
    }
    /* (1.14.19) ready clocks broken down by constraining rule: all levels
     * (serial), levels strictly above bank (parallel), or bank node only. */
    void pimid_ready_causes_other(int command, const AddrVec_t& a, PimidReadyCauses& out) {
      if (a.empty() || a[0] < 0 || a[0] >= (int)m_pimid_roots.size()) return;
      m_pimid_roots[(size_t)a[0]]->pimid_ready_causes(command, a, -1, out);
    }
    void pimid_ready_causes_above(int command, const AddrVec_t& a, int bank_level, PimidReadyCauses& out) {
      if (a.empty() || a[0] < 0 || a[0] >= (int)m_pimid_roots.size()) return;
      m_pimid_roots[(size_t)a[0]]->pimid_ready_causes(command, a, bank_level, out);
    }
    void pimid_bank_ready_causes(int command, const AddrVec_t& a, PimidReadyCauses& out) {
      if (a.empty() || a[0] < 0 || a[0] >= (int)m_pimid_roots.size()) return;
      const int bank = pimid_level("bank");
      if (bank < 0) return;
      IDRAMNode* n = m_pimid_roots[(size_t)a[0]];
      for (int l = 1; l <= bank; l++) {
        if (l >= (int)a.size() || a[l] < 0 || !n) return;
        n = n->pimid_child(a[l]);
      }
      if (n) n->pimid_ready_causes(command, a, bank + 1, out);
    }
    /* raise the bank node's ready clocks: every command to the bank is held to
     * all_until, an activation further to act_until (the part's tRC) */
    bool pimid_pum_hold(const AddrVec_t& a, Clk_t all_until, Clk_t act_until, int act_cmd) {
      const int bank = pimid_level("bank");
      if (bank < 0 || a.empty() || a[0] < 0 || a[0] >= (int)m_pimid_roots.size()) return false;
      IDRAMNode* n = m_pimid_roots[(size_t)a[0]];
      for (int l = 1; l <= bank; l++) {
        if (l >= (int)a.size() || !n) return false;
        n = n->pimid_child(a[l]);
      }
      if (!n) return false;
      n->pimid_hold(all_until, act_until, act_cmd);
      return true;
    }
};

#define RAMULATOR_DECLARE_SPECS() \
  IDRAM::m_internal_prefetch_size = m_internal_prefetch_size; \
  IDRAM::m_levels = m_levels; \
  IDRAM::m_commands = m_commands; \
  IDRAM::m_command_scopes = m_command_scopes; \
  IDRAM::m_command_meta = m_command_meta; \
  IDRAM::m_requests = m_requests; \
  IDRAM::m_request_translations = m_request_translations; \
  IDRAM::m_states = m_states; \
  IDRAM::m_init_states = m_init_states; \
  IDRAM::m_timings = m_timings; \
  IDRAM::m_voltages = m_voltages; \
  IDRAM::m_currents = m_currents; \

}        // namespace Ramulator

#endif   // RAMULATOR_DRAM_DRAM_H


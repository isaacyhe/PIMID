#ifndef     RAMULATOR_MEMORYSYSTEM_MEMORY_H
#define     RAMULATOR_MEMORYSYSTEM_MEMORY_H

#include <array>
#include <map>
#include <vector>
#include <string>
#include <functional>

#include "base/base.h"
#include "frontend/frontend.h"

namespace Ramulator {

class IMemorySystem : public TopLevel<IMemorySystem> {
  RAMULATOR_REGISTER_INTERFACE(IMemorySystem, "MemorySystem", "Memory system interface (e.g., communicates between processor and memory controller).")

  friend class Factory;

  protected:
    IFrontEnd* m_frontend;
    uint m_clock_ratio = 1;

  public:
    virtual void connect_frontend(IFrontEnd* frontend) { 
      m_frontend = frontend; 
      m_impl->setup(frontend, this);
      for (auto component : m_components) {
        component->setup(frontend, this);
      }
    };

    virtual void finalize() { 
      for (auto component : m_components) {
        component->finalize();
      }

      YAML::Emitter emitter;
      emitter << YAML::BeginMap;
      m_impl->print_stats(emitter);
      emitter << YAML::EndMap;
      std::cout << emitter.c_str() << std::endl;
    };

    /**
     * @brief         Tries to send the request to the memory system
     * 
     * @param    req      The request
     * @return   true     Request is accepted by the memory system.
     * @return   false    Request is rejected by the memory system, maybe the memory controller is full?
     */
    virtual bool send(Request req) = 0;

    /**
     * @brief         Ticks the memory system
     * 
     */
    virtual void tick() = 0;

    /**
     * @brief    Returns 
     * 
     * @return   int 
     */
    int get_clock_ratio() { return m_clock_ratio; };

    // /**
    //  * @brief    Get the integer id of the request type from the memory spec
    //  * 
    //  */
    // virtual const SpecDef& get_supported_requests() = 0;

    virtual float get_tCK() { return -1.0f; };

    /* PIMID: the region's cold start: every bank closed, untimed (IDRAM::pimid_precharge_all); returns the commands
     * issued, 0 when the memory system cannot */
    virtual int pimid_close_all_banks() { return 0; }
    /* PIMID (1.14.21): the first controller's live queue sizes, write-drain thresholds and scheduler cap, as text (the DRAM trace header) */
    virtual std::string pimid_controller_info() const { return ""; }

    /* PIMID 1.11.91: the cumulative bank-open sums of the DRAM
     * device (dram/pimid_bank_open.h). false when the device does not keep
     * them; the caller then exports nothing. */
    virtual bool pimid_bank_open_totals(uint64_t& /*unit_cycles*/,
                                        uint64_t& /*open_unit_cycles*/) { return false; };

    /* PIMID 1.11.98: row hits / misses / conflicts and
     * refresh commands summed over every controller, cumulative. false when
     * the memory system does not keep them. */
    virtual bool pimid_ctrl_totals(uint64_t& /*hits*/, uint64_t& /*misses*/,
                                   uint64_t& /*conflicts*/, uint64_t& /*refreshes*/) { return false; };
    /* PIMID 1.12.18: activate commands issued, summed over every controller. */
    virtual bool pimid_cmd_totals(uint64_t& /*activates*/) { return false; };
    virtual bool pimid_chip_totals(uint64_t& /*shadowActs*/, uint64_t& /*caWaits*/, uint64_t& /*caCmds*/, uint64_t& /*caActs*/) { return false; };
    virtual bool pimid_hdb_totals(uint64_t& /*cmds*/, uint64_t& /*burstClocks*/) { return false; };   // PIMID (1.12.169): host data bus
    virtual bool pimid_refresh_totals(std::array<uint64_t, 10>& /*v*/) { return false; };   // PIMID (1.14.27): refreshes against requests
    virtual bool pimid_hdb_arb_totals(std::array<uint64_t, 12>& /*v*/) { return false; };   // PIMID (1.14.26): host/PE arbitration counters
    virtual bool pimid_timetable(const std::vector<std::array<double, 2>>& /*phases*/, int /*policy*/, int64_t /*startClocks*/) { return false; }   // PIMID (1.14.27): see IDRAMController
    virtual bool pimid_timetable_totals(std::vector<std::array<int64_t, 13>>& /*perChannel*/) { return false; }
    virtual bool pimid_relay_state(uint64_t /*addr*/, int /*bursts*/, std::function<void()> /*cb*/) { return false; }   // PIMID (1.14.27): see IDRAMController
    virtual bool pimid_relay_totals(std::array<uint64_t, 5>& /*v*/) { return false; }
    virtual bool pimid_col_probe(std::array<int64_t, 8>& /*v*/) { return false; };   // PIMID (1.14.22): the column-command probe
    virtual bool pimid_win_totals(uint64_t& /*probed*/, uint64_t& /*kept*/, uint64_t& /*acts*/, uint64_t& /*cycles*/,
                                  uint64_t& /*maxd*/, uint64_t& /*brk*/) { return false; };   // PIMID (1.12.273): the activation window
    virtual bool pimid_win_units(std::map<std::string, std::array<uint64_t, 5>>& /*units*/) { return false; };   // PIMID (1.12.286): by window unit
    virtual bool pimid_pd_totals(uint64_t& /*pdUnitCycles*/, uint64_t& /*units*/, uint64_t& /*exits*/) { return false; };   // PIMID 1.12.20   // PIMID 1.12.18
    /* PIMID 1.12.18: the share of the row hits / misses /
     * conflicts and activates that belongs to requests sent with source_id 1
     * (the HOST's accesses on a replayed controller that also serves the
     * device), summed over every controller, cumulative. */
    virtual bool pimid_src_totals(uint64_t& /*hits*/, uint64_t& /*misses*/,
                                  uint64_t& /*conflicts*/, uint64_t& /*activates*/) { return false; };
    /* PIMID 1.12.18: the share of requests sent with source_id 2 / 3
     * (stamped after the ROI end), summed over every controller, cumulative. */
    virtual bool pimid_out_totals(uint64_t& /*hits*/, uint64_t& /*misses*/, uint64_t& /*conflicts*/,
                                  uint64_t& /*activates*/, uint64_t& /*hostActs*/) { return false; };
    /* PIMID (1.14.19): the PuM primitive's entry into the replayed array.  The
     * address is the replay's composed Ramulator address; the memory system
     * decodes it with its own address mapper and hands it to the channel's
     * controller (see IDRAMController::pimid_pum_try).
     * (1.14.19) a failed try returns the cause that ends last (see
     * PumWaitCause) and the tick it clears at; the replay books each waiting
     * tick to it. */
    virtual bool pimid_pum_try(uint64_t /*addr*/, uint32_t /*tokens_milli*/, int /*mode*/,
                               uint64_t /*dur_ticks*/, uint64_t& /*end*/, int& /*cause*/, uint64_t& /*cause_at*/,
                               int /*sub_lo*/, int /*sub_hi*/) { return false; }
    virtual int pimid_pum_window_level() { return -1; }
    virtual std::string pimid_pum_window_name() { return std::string(); }
    /* (1.14.19) the refresh commands issued while a PuM cell ran and the ones
     * that overlapped a primitive's bank hold (a debug check: must be 0), and
     * the ordinary ACTs the PuM gate held, by cause (1 window, 2 tRRD). */
    virtual bool pimid_pum_refresh(uint64_t& /*cmds*/, uint64_t& /*overlaps*/) { return false; }
    virtual bool pimid_pum_gate(uint64_t& /*window*/, uint64_t& /*trrd*/) { return false; }
    /* (1.14.19) the per-subarray debug checks of the replayed controllers. */
    virtual bool pimid_pum_checks(uint64_t& /*primOverlap*/, uint64_t& /*refOverlap*/,
                                  uint64_t& /*ordOverlap*/, uint64_t& /*preClosed*/,
                                  uint64_t& /*subTimingViol*/) { return false; }
    /* (1.14.19) the power-down entries a PuM primitive caused and the exits a
     * primitive took (its tXP wait), summed over the controllers. */
    virtual bool pimid_pum_pd(uint64_t& /*entries*/, uint64_t& /*exits*/) { return false; }
};

}        // namespace Ramulator


#endif   // RAMULATOR_MEMORYSYSTEM_MEMORY_H
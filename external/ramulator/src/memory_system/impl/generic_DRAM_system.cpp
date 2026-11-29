#include "memory_system/memory_system.h"
#include "translation/translation.h"
#include "dram_controller/controller.h"
#include "addr_mapper/addr_mapper.h"
#include "dram/dram.h"

namespace Ramulator {

class GenericDRAMSystem final : public IMemorySystem, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IMemorySystem, GenericDRAMSystem, "GenericDRAM", "A generic DRAM-based memory system.");

  protected:
    Clk_t m_clk = 0;
    IDRAM*  m_dram;
    IAddrMapper*  m_addr_mapper;
    std::vector<IDRAMController*> m_controllers;

  public:
    int s_num_read_requests = 0;
    int s_num_write_requests = 0;
    int s_num_other_requests = 0;


  public:
    void init() override { 
      // Create device (a top-level node wrapping all channel nodes)
      m_dram = create_child_ifce<IDRAM>();
      m_addr_mapper = create_child_ifce<IAddrMapper>();

      int num_channels = m_dram->get_level_size("channel");   

      // Create memory controllers
      for (int i = 0; i < num_channels; i++) {
        IDRAMController* controller = create_child_ifce<IDRAMController>();
        controller->m_impl->set_id(fmt::format("Channel {}", i));
        controller->m_channel_id = i;
        m_controllers.push_back(controller);
      }

      m_clock_ratio = param<uint>("clock_ratio").required();

      register_stat(m_clk).name("memory_system_cycles");
      register_stat(s_num_read_requests).name("total_num_read_requests");
      register_stat(s_num_write_requests).name("total_num_write_requests");
      register_stat(s_num_other_requests).name("total_num_other_requests");
    };

    void setup(IFrontEnd* frontend, IMemorySystem* memory_system) override { }

    bool send(Request req) override {
      m_addr_mapper->apply(req);
      int channel_id = req.addr_vec[0];
      bool is_success = m_controllers[channel_id]->send(req);

      if (is_success) {
        switch (req.type_id) {
          case Request::Type::Read: {
            s_num_read_requests++;
            break;
          }
          case Request::Type::Write: {
            s_num_write_requests++;
            break;
          }
          default: {
            s_num_other_requests++;
            break;
          }
        }
      }

      return is_success;
    };
    
    void tick() override {
      m_clk++;
      m_dram->tick();
      for (auto controller : m_controllers) {
        controller->tick();
      }
    };

    bool pimid_bank_open_totals(uint64_t& unit_cycles,
                                uint64_t& open_unit_cycles) override {   // PIMID 1.11.91
      if (!m_dram || !m_dram->m_pimid_bank_open_tracked) return false;
      unit_cycles = m_dram->m_pimid_unit_cycles;
      open_unit_cycles = m_dram->m_pimid_open_unit_cycles;
      return true;
    }

    bool pimid_ctrl_totals(uint64_t& hits, uint64_t& misses, uint64_t& conflicts, uint64_t& refreshes) override {   // PIMID 1.11.98
      hits = misses = conflicts = refreshes = 0;
      for (auto controller : m_controllers) controller->pimid_ctrl_totals(hits, misses, conflicts, refreshes);
      return true;
    }

    bool pimid_chip_totals(uint64_t& shadowActs, uint64_t& caWaits, uint64_t& caCmds, uint64_t& caActs) override {   // PIMID 1.12.18
      shadowActs = caWaits = caCmds = caActs = 0;
      for (auto controller : m_controllers) controller->pimid_chip_totals(shadowActs, caWaits, caCmds, caActs);
      return true;
    }
    bool pimid_win_totals(uint64_t& probed, uint64_t& kept, uint64_t& acts, uint64_t& cycles, uint64_t& maxd, uint64_t& brk) override {   // PIMID (1.12.273)
      probed = kept = acts = cycles = maxd = brk = 0;
      for (auto controller : m_controllers) controller->pimid_win_totals(probed, kept, acts, cycles, maxd, brk);
      return true;
    }
    bool pimid_win_units(std::map<std::string, std::array<uint64_t, 5>>& units) override {   // PIMID (1.12.286)
      for (auto controller : m_controllers) controller->pimid_win_units(units);
      return true;
    }
    bool pimid_hdb_totals(uint64_t& cmds, uint64_t& burstClocks) override {   // PIMID (1.12.169): the host data bus
      cmds = burstClocks = 0;
      for (auto controller : m_controllers) controller->pimid_hdb_totals(cmds, burstClocks);
      return true;
    }
    bool pimid_pd_totals(uint64_t& pdUnitCycles, uint64_t& units, uint64_t& exits) override {   // PIMID 1.12.19
      pdUnitCycles = units = exits = 0;
      for (auto controller : m_controllers) controller->pimid_pd_totals(pdUnitCycles, units, exits);
      return true;
    }
    bool pimid_cmd_totals(uint64_t& activates) override {   // PIMID 1.12.18
      activates = 0;
      for (auto controller : m_controllers) controller->pimid_cmd_totals(activates);
      return true;
    }

    bool pimid_src_totals(uint64_t& hits, uint64_t& misses, uint64_t& conflicts, uint64_t& activates) override {   // PIMID 1.12.18
      hits = misses = conflicts = activates = 0;
      for (auto controller : m_controllers) controller->pimid_src_totals(hits, misses, conflicts, activates);
      return true;
    }

    bool pimid_out_totals(uint64_t& hits, uint64_t& misses, uint64_t& conflicts, uint64_t& activates, uint64_t& hostActs) override {   // PIMID 1.12.18
      hits = misses = conflicts = activates = hostActs = 0;
      for (auto controller : m_controllers) controller->pimid_out_totals(hits, misses, conflicts, activates, hostActs);
      return true;
    }

    int pimid_close_all_banks() override { return m_dram ? m_dram->pimid_precharge_all() : 0; }   // PIMID: the region's cold start

    float get_tCK() override {
      return m_dram->m_timing_vals("tCK_ps") / 1000.0f;
    }

    // const SpecDef& get_supported_requests() override {
    //   return m_dram->m_requests;
    // };
};
  
}   // namespace 


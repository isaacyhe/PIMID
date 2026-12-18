/* PIMID 1.14.26: the host memory's address maps as Ramulator2 mappers (rules and sources: pimid_host_map.h). The
 * host-only replayed controller takes one of them from its YAML (system.hosts[].memory.address_map); RoBaRaCoCh stays
 * the bitslice map of a power-of-two channel count, bit for bit as before. */
#include <stdexcept>
#include <string>
#include <vector>

#include "base/base.h"
#include "dram/dram.h"
#include "addr_mapper/addr_mapper.h"
#include "memory_system/memory_system.h"
#include "addr_mapper/impl/pimid_host_map.h"

namespace Ramulator {

class PimidHostMapperBase : public IAddrMapper {
  protected:
    IDRAM* m_dram = nullptr;
    pimid_hostmap::Layout m_L;
    int m_num_levels = -1, m_row_idx = -1, m_col_idx = -1;

    void setup_layout(IMemorySystem* memory_system, int kind, const char* name) {
      m_dram = memory_system->get_ifce<IDRAM>();
      m_num_levels = (int)m_dram->m_organization.count.size();
      try { m_row_idx = m_dram->m_levels("row"); }
      catch (const std::out_of_range&) { throw std::runtime_error(std::string(name) + ": the DRAM organisation has no \"row\" level"); }
      m_col_idx = m_num_levels - 1;
      m_L = pimid_hostmap::layoutFrom(m_dram, m_row_idx, kind);
    }

  public:
    void apply(Request& req) override {
      const pimid_hostmap::Decoded d = pimid_hostmap::decode(m_L, (uint64_t)req.addr);
      req.addr_vec.resize(m_num_levels, -1);
      req.addr_vec[0] = (int)d.ch;
      for (size_t i = 0; i < d.lv.size(); i++) req.addr_vec[1 + i] = d.lv[i];
      req.addr_vec[m_row_idx] = (int)d.row;
      req.addr_vec[m_col_idx] = (int)d.col;
    }
};

class PimidHostBitslice final : public PimidHostMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, PimidHostBitslice, "PimidHostBitslice",
                                    "PIMID: RoBaRaCoCh for any channel count (channel = line mod N).");
  public:
    void init() override { };
    void setup(IFrontEnd* frontend, IMemorySystem* memory_system) override {
      setup_layout(memory_system, pimid_hostmap::BITSLICE, "PimidHostBitslice");
    }
};

class PimidHostFold5 final : public PimidHostMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, PimidHostFold5, "PimidHostFold5",
                                    "PIMID: bitslice with the channel and bank bits XOR'd with strided row bits.");
  public:
    void init() override { };
    void setup(IFrontEnd* frontend, IMemorySystem* memory_system) override {
      setup_layout(memory_system, pimid_hostmap::FOLD5, "PimidHostFold5");
    }
};

class PimidHostIntel4 final : public PimidHostMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, PimidHostIntel4, "PimidHostIntel4",
                                    "PIMID: bitslice with the bank bits and the upper bank-group bits XOR'd with row bits at the stride of their count.");
  public:
    void init() override { };
    void setup(IFrontEnd* frontend, IMemorySystem* memory_system) override {
      setup_layout(memory_system, pimid_hostmap::INTEL4, "PimidHostIntel4");
      if (m_L.bgLv < 0 || m_L.baLv < 0 || m_L.lvBits[m_L.baLv] + m_L.lvBits[m_L.bgLv] < 2)
        throw std::runtime_error("PimidHostIntel4: needs a DRAM with a bank-group and a bank level and at least two of their bits (DDR4, DDR5)");
    }
};

class PimidHostAmdDf4 final : public PimidHostMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, PimidHostAmdDf4, "PimidHostAmdDf4",
                                    "PIMID: AMD Data Fabric 4 hashed channel interleave, then the bank fold.");
  public:
    void init() override { };
    void setup(IFrontEnd* frontend, IMemorySystem* memory_system) override {
      setup_layout(memory_system, pimid_hostmap::AMD_DF4, "PimidHostAmdDf4");
      /* the same keys and defaults as the replay's bookkeeping (dram_epoch_replay.cpp) */
      m_L.sub  = param<int>("umc_subchannels").default_val(1);
      m_L.e64k = param<bool>("hash_64k").default_val(true);
      m_L.e2m  = param<bool>("hash_2m").default_val(true);
      m_L.e1g  = param<bool>("hash_1g").default_val(true);
      if (!pimid_hostmap::amdDf4Supported(m_L.nch, m_L.sub))
        throw std::runtime_error("PimidHostAmdDf4: " + std::to_string(m_L.nch) + " channel(s) of " + std::to_string(m_L.sub) +
                                 " per memory controller: the AMD decoder has one-socket modes for 1, 2, 3, 4, 5, 6, 8, 10 and 12 controllers only");
      if (m_L.sub == 2 && m_L.tx != 6)
        throw std::runtime_error("PimidHostAmdDf4: two sub-channels need a 64 B column access (this part's is " +
                                 std::to_string(1 << m_L.tx) + " B)");
    }
};

}   // namespace Ramulator

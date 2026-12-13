#include "dram/pimid_org_probe.h"
#include "dram/dram.h"
#include "memory_system/memory_system.h"
#include "base/base.h"

namespace Ramulator { namespace pimid_probe {

LiveOrganization liveOrganization(IMemorySystem* sys) {
    LiveOrganization o;
    if (!sys) return o;
    try {
        IDRAM* dram = sys->get_ifce<IDRAM>();
        if (!dram) return o;
        long long v;
        v = dram->get_level_size("channel");       if (v > 0) o.channels = v;
        v = dram->get_level_size("pseudochannel"); if (v > 0) o.pseudochannels = v;
        v = dram->get_level_size("bankgroup");     if (v > 0) o.bankgroups = v;
        o.banks   = dram->get_level_size("bank");
        o.rows    = dram->get_level_size("row");
        o.columns = dram->get_level_size("column");
        o.channel_width = dram->m_channel_width;          // 1.11.91
        o.dq            = dram->m_organization.dq;        // 1.11.91
        o.valid   = (o.banks > 0 && o.rows > 0 && o.columns > 0);
    } catch (...) {
        o.valid = false;
    }
    return o;
}

int columnGap(IMemorySystem* sys, const char* level, const char* prec, const char* foll, bool sibling) {   // (1.14.21)
    if (!sys) return -1;
    try {
        IDRAM* dram = sys->get_ifce<IDRAM>();
        if (!dram) return -1;
        const int lv = dram->pimid_level(level), pc = dram->pimid_command(prec), fc = dram->pimid_command(foll);
        if (lv < 0 || pc < 0 || fc < 0) return -1;
        if (lv >= (int)dram->m_timing_cons.size() || pc >= (int)dram->m_timing_cons[(size_t)lv].size()) return -1;
        int best = 0;
        for (const auto& t : dram->m_timing_cons[(size_t)lv][(size_t)pc]) {
            if (t.cmd != fc || t.sibling != sibling || t.window > 1) continue;
            if (t.val > best) best = t.val;
        }
        return best;
    } catch (...) {
        return -1;
    }
}

int levelCount(IMemorySystem* sys, const char* level) {   // (1.14.21)
    if (!sys) return 1;
    try {
        IDRAM* dram = sys->get_ifce<IDRAM>();
        if (!dram) return 1;
        const long long v = dram->get_level_size(level);
        return v > 0 ? (int)v : 1;
    } catch (...) {
        return 1;
    }
}

int liveTiming(IMemorySystem* sys, const char* name) {
    if (!sys) return -1;
    try {
        IDRAM* dram = sys->get_ifce<IDRAM>();
        if (!dram) return -1;
        if (!dram->m_timings.contains(name)) return -1;
        return dram->m_timing_vals(name);
    } catch (...) {
        return -1;
    }
}

}}

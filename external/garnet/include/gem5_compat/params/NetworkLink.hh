/**
 * @file NetworkLink.hh
 * @brief Parameters for NetworkLink
 */

#ifndef __GARNET_COMPAT_PARAMS_NETWORKLINK_HH__
#define __GARNET_COMPAT_PARAMS_NETWORKLINK_HH__

#include <vector>
#include "sim/clocked_object.hh"

namespace gem5 {
namespace ruby {

struct NetworkLinkParams : public ClockedObject::Params {
    uint32_t link_id = 0;
    Cycles link_latency = Cycles(1);
    uint32_t vcs_per_vnet = 4;
    uint32_t virt_nets = 3;
    uint32_t channel_width = 128;  // bits
    uint32_t width = 128;  // bits (link width)
    uint32_t vc_depth = 0;  // (1.12.233): credits per VC of the buffer this link feeds (0 = the network's)
    bool vc_depth_exact = false;  // (1.12.233): vc_depth is an explicit setting: used as given, even below the network's
    uint32_t flits_per_cycle = 1; // flits (or credits) passed per tick: max(1, floor(link_width / flit_width))
    uint32_t flit_width = 0;      // network flit width in bits (0 = use width)
    double rate = 0;              // (1.14.27): bits per network cycle the link moves (0 = one flit per cycle, or flits_per_cycle)
    std::vector<int> supported_vnets = {0, 1, 2};  // Supported virtual networks
};

} // namespace ruby
} // namespace gem5

#endif // __GARNET_COMPAT_PARAMS_NETWORKLINK_HH__

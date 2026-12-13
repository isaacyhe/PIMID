#ifndef RAMULATOR_PIMID_ORG_PROBE_H
#define RAMULATOR_PIMID_ORG_PROBE_H
/* 1.11.66 (PIMID): a C++17-safe window onto the organization of
 * the device Ramulator actually instantiated. dram/dram.h is C++20 (concepts,
 * consteval) and cannot be included from PIMID's C++17 translation units, so
 * the shape cross-check in RamulatorWrapper::createRamulatorInstance() reads
 * the live level sizes through this plain function instead. Implemented in
 * pimid_org_probe.cpp, compiled inside the ramulator-dram object library. */
namespace Ramulator { class IMemorySystem; }
namespace Ramulator { namespace pimid_probe {
struct LiveOrganization {
    long long channels       = 1;   // 1 where the level does not exist
    long long pseudochannels = 1;   // 1 where the level does not exist
    long long bankgroups     = 1;   // 1 where the level does not exist
    long long banks          = -1;  // banks per (bankgroup or pseudochannel or device)
    long long rows           = -1;
    long long columns        = -1;
    /* 1.11.91: the instantiated channel's width and DQ, so the
     * wrapper can bind pimid_energy::accessPathFor() to the device Ramulator
     * actually simulates (DDR3/4/5). -1 where unreadable. */
    long long channel_width  = -1;
    long long dq             = -1;
    bool      valid          = false;
};
/* Returns valid=false if no IDRAM interface is reachable. Never throws. */
LiveOrganization liveOrganization(IMemorySystem* sys);
/* (1.14.19): one timing parameter of the instantiated part in DRAM clocks, or
 * -1 when the part does not define it. Never throws. */
int liveTiming(IMemorySystem* sys, const char* name);
/* (1.14.21): the largest start-to-start spacing, in DRAM clocks, that the standard's timing table imposes at one
 * level between a command `prec` and a following command `foll` (sibling = the constraint that reaches the other
 * nodes of that level, as the rank-to-rank switch does). 0 when the level holds no such constraint, -1 when the
 * level or a command is not the standard's. Never throws. */
int columnGap(IMemorySystem* sys, const char* level, const char* prec, const char* foll, bool sibling);
/* (1.14.21): how many nodes the standard's organisation puts in one parent at a level (1 where the level does not
 * exist or holds one). Never throws. */
int levelCount(IMemorySystem* sys, const char* level);
}}
#endif

/* hostmap_dump: decode byte addresses with the host memory's address maps (external/ramulator/src/addr_mapper/impl/
 * pimid_host_map.h, the code the host-only replayed controller runs) for the map tests (tests/hostmap/README).
 *
 *   hostmap_dump KIND NCH RANKS BANKGROUPS BANKS ROWS COLUMNS PREFETCH CHANNEL_WIDTH [UMC_SUBCHANNELS] < ADDRS > OUT
 *
 * KIND: bitslice | fold5 | intel4 | amd_df4. The organisation is a Ramulator2 DDR4/DDR5 one (levels channel, rank,
 * bankgroup, bank, row, column). ADDRS: little-endian uint64 byte addresses. OUT: one line per address,
 * "addr ch col rank bankgroup bank row" in hex, and for amd_df4 also "umc norm" (the memory controller and its
 * normalised address, before the sub-channel split). */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "addr_mapper/impl/pimid_host_map.h"

struct Levels {
    std::vector<std::string> names{"channel", "rank", "bankgroup", "bank", "row", "column"};
    bool contains(const std::string& s) const { for (auto& n : names) if (n == s) return true; return false; }
    int operator()(const std::string& s) const { for (size_t i = 0; i < names.size(); i++) if (names[i] == s) return (int)i; return -1; }
};
struct Org { std::vector<int> count; };
struct FakeDram { Org m_organization; int m_internal_prefetch_size = 1; int m_channel_width = 64; Levels m_levels; };

int main(int argc, char** argv) {
    if (argc < 10) { std::fprintf(stderr, "usage: %s KIND NCH RANKS BANKGROUPS BANKS ROWS COLUMNS PREFETCH CHANNEL_WIDTH [SUB]\n", argv[0]); return 2; }
    const std::string kind = argv[1];
    int k = -1;
    if (kind == "bitslice") k = pimid_hostmap::BITSLICE;
    else if (kind == "fold5") k = pimid_hostmap::FOLD5;
    else if (kind == "intel4") k = pimid_hostmap::INTEL4;
    else if (kind == "amd_df4") k = pimid_hostmap::AMD_DF4;
    else { std::fprintf(stderr, "unknown kind %s\n", argv[1]); return 2; }
    FakeDram d;
    for (int i = 2; i <= 7; i++) d.m_organization.count.push_back(std::atoi(argv[i]));
    d.m_internal_prefetch_size = std::atoi(argv[8]);
    d.m_channel_width = std::atoi(argv[9]);
    pimid_hostmap::Layout L = pimid_hostmap::layoutFrom(&d, 4, k);
    if (argc > 10) L.sub = std::atoi(argv[10]);
    if (k == pimid_hostmap::AMD_DF4 && !pimid_hostmap::amdDf4Supported(L.nch, L.sub)) { std::fprintf(stderr, "amd_df4: unsupported channel count\n"); return 2; }
    uint64_t a;
    while (std::fread(&a, sizeof a, 1, stdin) == 1) {
        const pimid_hostmap::Decoded r = pimid_hostmap::decode(L, a);
        std::printf("%llx %llx %llx %x %x %x %llx", (unsigned long long)a, (unsigned long long)r.ch, (unsigned long long)r.col,
                    r.lv[0], r.lv[1], r.lv[2], (unsigned long long)r.row);
        if (k == pimid_hostmap::AMD_DF4) {
            uint64_t umc = 0, norm = 0;
            pimid_hostmap::amdDf4Umc(L, a, umc, norm);
            std::printf(" %llx %llx", (unsigned long long)umc, (unsigned long long)norm);
        }
        std::printf("\n");
    }
    return 0;
}

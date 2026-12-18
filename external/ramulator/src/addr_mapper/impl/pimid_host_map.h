/* PIMID 1.14.26: the host memory's address maps (the host-only replayed controller). Pure functions, shared by the
 * Ramulator2 mappers (pimid_host_mappers.cpp) and the replay's channel bookkeeping (zsim dram_epoch_replay.cpp
 * hostLineAddr), so both decode an address the same way. No XOR or division touches the bits of one column access: a
 * 64 B line stays in one channel and one column burst.
 *
 *   bitslice  RoBaRaCoCh (from the column access up: channel, column, rank, bank group, bank, row). A channel count that
 *             is not a power of two takes channel = line mod N and the rest = line div N (Ramulator's linear mappers take
 *             floor(log2 N) channel bits, which never reach channels 2^floor(log2 N) .. N-1).
 *   fold5     bitslice, then each rank / bank-group / bank bit k XOR the row bits j with j mod K = k (K = the number of
 *             those bits: 5 for one rank of 8 bank groups x 4 banks), and each channel bit k XOR the row bits j >= 1 with
 *             (j - 1) mod C = k (C = the channel bits; a count that is not a power of two adds the C-bit fold word mod
 *             N). The form of the published client functions in which every bank function is one low address bit XOR
 *             row bits at a stride (Jattke et al., "ZenHammer", USENIX Security 2024, Table 11: Zen 4, five bank
 *             functions, stride 5 for 32 banks; Pessl et al., "DRAMA", USENIX Security 2016).
 *   intel4    bitslice, then the bank bits and the bank-group bits above the lowest one -- in that order, BA0, BA1, ...,
 *             BG1, BG2, ... (K of them: the bank and bank-group bits less one) -- each XOR the row bits j with
 *             j mod K = k; the lowest bank-group bit and the channel bits keep their bitslice values. The form of the
 *             published Intel DDR5 client functions (Wi et al., "Sudoku", DRAMSec 2025, Table 2: 12th-14th generation),
 *             in which BA0, BA1, BG1 and BG2 each XOR row bits at a stride of 4, BG0 takes no row bit and the channel
 *             function uses low address bits only. DDR4 (4 bank-group and bank bits): K = 3.
 *             No server function of either vendor is published; the positions are this map's bitslice positions.
 *   amd_df4   the memory-channel (UMC) select of AMD's Data Fabric 4 (Zen 4 server) hashed interleave, as the Linux
 *             kernel's AMD address translation library decodes it (drivers/ras/amd/atl: dehash.c df4_dehash_addr for
 *             2/4/8 channels, denormalize.c denorm_addr_df4_np2 for 3/5/6/10/12), here in the forward direction for
 *             one socket (16 controllers are refused: the decoder's 16-channel mode is a two-socket one); the 64K/2M/1G hash enables are parameters (on by default: BIOS-set register bits whose defaults
 *             are not published). With DDR5 (two 32-bit sub-channels per UMC) the sub-channel is the channel-local
 *             address bit just above one column access -- an assumption: AMD publishes the form of its sub-channel hash
 *             register (UMC AddrHashPC, atl/umc.c) but not its Zen 4 values. Inside the sub-channel: the fold of the
 *             bank bits (the UMC bank hash, AddrHashBank, is published in form, not in value). */
#pragma once
#include <cstdint>
#include <vector>

namespace pimid_hostmap {

enum Kind { RO_BA_RA_CO_CH = 0, BITSLICE = 1, FOLD5 = 2, AMD_DF4 = 3, INTEL4 = 4 };

struct Layout {
    int kind = RO_BA_RA_CO_CH;
    int64_t nch = 1;           // the controller's channels (DDR5: 32-bit sub-channels)
    int tx = 6;                // log2 of the bytes of one column access
    int colBits = 0;           // column bits above one access
    std::vector<int> lvBits;   // bits of the levels between channel and row (rank, bank group, bank), lowest first
    int bgLv = -1, baLv = -1;  // intel4: the places of the bank-group and bank levels in lvBits (-1: none)
    int rowBits = 0;
    int sub = 1;               // amd_df4: channels per UMC (DDR5 2, DDR4 1)
    bool e64k = true, e2m = true, e1g = true;   // amd_df4 hash enables
};

struct Decoded { int64_t ch = 0; int64_t col = 0; std::vector<int> lv; int64_t row = 0; };

inline bool pow2(int64_t n) { return n > 0 && (n & (n - 1)) == 0; }
inline int floorLog2(int64_t n) { int b = 0; while (n > 1) { n >>= 1; b++; } return b; }
inline int ceilLog2(int64_t n) { int b = 0; while ((int64_t(1) << b) < n) b++; return b; }
inline uint64_t bitOf(uint64_t a, int i) { return (a >> i) & 1u; }
inline uint64_t lowMask(int b) { return b >= 64 ? ~0ull : ((1ull << b) - 1); }

/* the K-bit fold word of v: bit k = XOR of the bits j of v with j mod K = k */
inline uint64_t foldWord(uint64_t v, int K) {
    if (K <= 0) return 0;
    uint64_t w = 0;
    for (int j = 0; v; j++, v >>= 1) if (v & 1u) w ^= 1ull << (j % K);
    return w;
}

/* intel4: the row's word over the bank levels' bits -- row bit j XORs folded bit j mod K, the folded bits being the
 * bank bits, then the bank-group bits above the lowest one (0: no bank-group or bank level) */
inline uint64_t intel4Word(const Layout& L, uint64_t row) {
    if (L.bgLv < 0 || L.baLv < 0) return 0;
    int pos[64], K = 0, s = 0, offBg = 0, offBa = 0;
    for (int i = 0; i < (int)L.lvBits.size(); i++) { if (i == L.bgLv) offBg = s; if (i == L.baLv) offBa = s; s += L.lvBits[i]; }
    for (int b = 0; b < L.lvBits[L.baLv] && K < 64; b++) pos[K++] = offBa + b;
    for (int b = 1; b < L.lvBits[L.bgLv] && K < 64; b++) pos[K++] = offBg + b;
    if (K == 0) return 0;
    uint64_t w = 0;
    for (int j = 0; row; j++, row >>= 1) if (row & 1u) w ^= 1ull << pos[j % K];
    return w;
}

/* below the channel: column, the bank levels and the row of a channel-local line index; hash FOLD5 XORs the bank-level
 * bits with the row's fold word, INTEL4 with its intel4 word, anything else leaves them */
inline void decodeLocal(const Layout& L, uint64_t line, int hash, Decoded& d) {
    d.col = (int64_t)(line & lowMask(L.colBits));
    line >>= L.colBits;
    d.lv.assign(L.lvBits.size(), 0);
    int K = 0;
    uint64_t word = 0;
    for (size_t i = 0; i < L.lvBits.size(); i++) {
        word |= (line & lowMask(L.lvBits[i])) << K;
        line >>= L.lvBits[i];
        K += L.lvBits[i];
    }
    const uint64_t row = line & lowMask(L.rowBits);
    d.row = (int64_t)row;
    if (hash == FOLD5) word ^= foldWord(row, K);
    else if (hash == INTEL4) word ^= intel4Word(L, row);
    int s = 0;
    for (size_t i = 0; i < L.lvBits.size(); i++) { d.lv[i] = (int)((word >> s) & lowMask(L.lvBits[i])); s += L.lvBits[i]; }
}

/* remove the listed address bits (ascending) and close the gaps */
inline uint64_t squeeze(uint64_t a, const int* pos, int n) {
    for (int i = n - 1; i >= 0; i--) a = (a & lowMask(pos[i])) | ((a >> (pos[i] + 1)) << pos[i]);
    return a;
}

/* the UMC of a byte address and its channel-local (normalised) address, amd_df4 */
inline void amdDf4Umc(const Layout& L, uint64_t a, uint64_t& umc, uint64_t& norm) {
    const uint64_t e64 = L.e64k, e2 = L.e2m, e1 = L.e1g;
    const int64_t nU = L.nch / L.sub;
    if (pow2(nU)) {   // dehash.c df4_dehash_addr (one socket: bit 14 joins the first select bit)
        static const int pos[4] = {8, 12, 13, 14};
        const uint64_t c[4] = {
            bitOf(a, 8) ^ (bitOf(a, 16) & e64) ^ (bitOf(a, 21) & e2) ^ (bitOf(a, 30) & e1) ^ bitOf(a, 14),
            bitOf(a, 12) ^ (bitOf(a, 17) & e64) ^ (bitOf(a, 22) & e2) ^ (bitOf(a, 31) & e1),
            bitOf(a, 13) ^ (bitOf(a, 18) & e64) ^ (bitOf(a, 23) & e2) ^ (bitOf(a, 32) & e1),
            bitOf(a, 14) ^ (bitOf(a, 19) & e64) ^ (bitOf(a, 24) & e2) ^ (bitOf(a, 33) & e1)};
        const int nb = floorLog2(nU);
        umc = 0;
        for (int k = 0; k < nb; k++) umc |= c[k] << k;
        norm = squeeze(a, pos, nb);
        return;
    }
    /* denormalize.c denorm_addr_df4_np2: 3 or 5 channels per group, 1, 2 or 4 groups; the group bits at 13 (and 12),
     * the hashed bit 8 (one socket: ^ bit 14) rotates the channel inside its group, the high part from bit 14 is
     * divided by the group size */
    const int m = (nU % 3 == 0) ? 3 : 5;
    const int64_t G = nU / m;
    const uint64_t h8 = bitOf(a, 8) ^ bitOf(a, 14) ^ (bitOf(a, 16) & e64) ^ (bitOf(a, 21) & e2) ^ (bitOf(a, 30) & e1);
    uint64_t group = 0;
    int pos[3] = {8, 0, 0}, np = 1;
    if (G == 4) {
        group = (bitOf(a, 12) ^ (bitOf(a, 17) & e64) ^ (bitOf(a, 22) & e2) ^ (bitOf(a, 31) & e1)) |
                ((bitOf(a, 13) ^ (bitOf(a, 18) & e64) ^ (bitOf(a, 23) & e2) ^ (bitOf(a, 32) & e1)) << 1);
        pos[1] = 12; pos[2] = 13; np = 3;
    } else if (G == 2) {
        group = bitOf(a, 13) ^ (bitOf(a, 18) & e64) ^ (bitOf(a, 23) & e2) ^ (bitOf(a, 32) & e1);
        pos[1] = 13; np = 2;
    }
    const uint64_t hi = a >> 14;
    umc = (uint64_t)m * group + ((hi % m) + h8) % m;
    const int nlow = 14 - np;
    norm = (squeeze(a, pos, np) & lowMask(nlow)) | (h8 << nlow) | ((hi / m) << (nlow + 1));
}

/* the channel counts amd_df4 decodes (the modes of the Linux decoder) */
inline bool amdDf4Supported(int64_t nch, int sub) {
    if (sub < 1 || nch % sub) return false;
    const int64_t n = nch / sub;
    return n == 1 || n == 2 || n == 4 || n == 8 || n == 3 || n == 5 || n == 6 || n == 10 || n == 12;   // no one-socket 16
}

inline Decoded decode(const Layout& L, uint64_t a) {
    Decoded d;
    if (L.kind == AMD_DF4) {
        uint64_t umc = 0, norm = 0;
        amdDf4Umc(L, a, umc, norm);
        uint64_t sc = 0;
        if (L.sub == 2) { sc = (norm >> L.tx) & 1u; norm = ((norm >> (L.tx + 1)) << L.tx) | (norm & lowMask(L.tx)); }
        d.ch = (int64_t)(umc * (uint64_t)L.sub + sc);
        decodeLocal(L, norm >> L.tx, FOLD5, d);
        return d;
    }
    uint64_t line = a >> L.tx, ch = 0;
    if (pow2(L.nch)) { ch = line & (uint64_t)(L.nch - 1); line >>= floorLog2(L.nch); }
    else { ch = line % (uint64_t)L.nch; line /= (uint64_t)L.nch; }
    decodeLocal(L, line, L.kind, d);
    if (L.kind == FOLD5 && L.nch > 1) {
        const uint64_t f = foldWord((uint64_t)d.row >> 1, ceilLog2(L.nch));
        ch = pow2(L.nch) ? (ch ^ f) : ((ch + f) % (uint64_t)L.nch);
    }
    d.ch = (int64_t)ch;
    return d;
}

/* the layout of a Ramulator2 DRAM (levels: channel, the bank levels, row, column) */
template <class D>
Layout layoutFrom(const D* d, int rowIdx, int kind) {
    Layout L;
    L.kind = kind;
    const auto& count = d->m_organization.count;
    const int n = (int)count.size();
    const int pf = d->m_internal_prefetch_size > 0 ? d->m_internal_prefetch_size : 1;
    L.nch = count[0];
    L.tx = floorLog2((int64_t)pf * d->m_channel_width / 8);
    L.colBits = floorLog2(count[n - 1]) - floorLog2(pf);
    for (int i = 1; i < rowIdx; i++) L.lvBits.push_back(floorLog2(count[i]));
    if (d->m_levels.contains("bankgroup") && d->m_levels("bankgroup") < rowIdx) L.bgLv = d->m_levels("bankgroup") - 1;
    if (d->m_levels.contains("bank") && d->m_levels("bank") < rowIdx) L.baLv = d->m_levels("bank") - 1;
    L.rowBits = floorLog2(count[rowIdx]);
    return L;
}

inline int kindOf(const char* impl) {
    const char* names[5] = {"RoBaRaCoCh", "PimidHostBitslice", "PimidHostFold5", "PimidHostAmdDf4", "PimidHostIntel4"};
    for (int k = 0; k < 5; k++) {
        const char* p = impl; const char* q = names[k];
        while (*p && *p == *q) { p++; q++; }
        if (!*p && !*q) return k;
    }
    return -1;
}

}  // namespace pimid_hostmap

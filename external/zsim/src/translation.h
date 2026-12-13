/**
 * translation.h -- PE-side address translation in SE mode (1.14.21).
 *
 * A processing element (an ALU core) may translate the address of every load and store through its own
 * data TLB (one or two levels) and, on a miss, an x86-64 4-level page walk whose entries are read through the
 * element's own memory interface: a walk is a chain of dependent reads, priced by the device's memory and network
 * models, and it shows up in the memory traffic counters like any other access.  The data access itself keeps its
 * guest address: translation is a timing and traffic layer, not a renaming of the address space (the scratchpad
 * and stack windows, per-rank image data and the measured data statistics all key on the guest address).
 *
 * The page-table entries are at synthetic addresses in a region above the guest's address space; the address of
 * the entry that maps a page at any level is a function of the page number alone (no allocator), so the layout is
 * the same in every run.  Every state a walk reads or changes is per element (TLB, walk caches, the element's
 * knowledge of the accessed and dirty bits): no structure is shared between elements, and the result does not
 * depend on the order host threads run in.
 *
 * Off by default: an element built without translation carries one null pointer and runs the code it ran before.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TRANSLATION_H_
#define TRANSLATION_H_

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <map>
#include <string>
#include <vector>

namespace pimid_xlate {

/* ---- the synthetic page-table region -------------------------------------------------------------------------
 * The guest's address space is [64 KiB, 512 GiB) (docs/architecture.md, Reproducibility), so a virtual page number
 * is below 2^27, and the tables of the x86-64 format are laid out level by level, each level an array of 8-byte
 * entries indexed by the page number shifted down by 9 bits per level above the leaf:
 *   level 1 (PTE)    entry for page v at kPtBase + kLvl1 + 8 * v           (a table page maps 2 MiB of address space)
 *   level 2 (PDE)    entry at           kPtBase + kLvl2 + 8 * (v >> 9)     (a table page maps 1 GiB)
 *   level 3 (PDPTE)  entry at           kPtBase + kLvl3 + 8 * (v >> 18)    (a table page maps 512 GiB)
 *   level 4 (PML4E)  entry at           kPtBase + kLvl4 + 8 * (v >> 27)    (one entry is in use)
 * so neighbouring pages' entries share 64-byte lines exactly as they do in a radix table.  The region starts at 1 TiB:
 * above the guest's reservation, and above the simulator's shared heap, which starts at 0xABBA000000 (about 687 GiB). */
constexpr uint64_t kPtBase = 1ull << 40;
constexpr uint64_t kLvl1 = 0,                      kLvl1Span = 1ull << 30;   // 2^27 entries
constexpr uint64_t kLvl2 = kLvl1 + kLvl1Span,      kLvl2Span = 1ull << 21;   // 2^18 entries
constexpr uint64_t kLvl3 = kLvl2 + kLvl2Span,      kLvl3Span = 1ull << 12;   // 2^9 entries
constexpr uint64_t kLvl4 = kLvl3 + kLvl3Span,      kLvl4Span = 1ull << 12;
constexpr uint64_t kPtSpan = kLvl4 + kLvl4Span;
constexpr uint64_t kMaxVpn = 1ull << 27;                                    // a page number the tables map

inline bool inPtRegion(uint64_t byteAddr) { return byteAddr - kPtBase < kPtSpan; }

/* the byte address of the entry of `level` (1 = PTE ... 4 = PML4E) that maps page `vpn` */
inline uint64_t entryAddr(int level, uint64_t vpn) {
    static const uint64_t off[5] = {0, kLvl1, kLvl2, kLvl3, kLvl4};
    return kPtBase + off[level] + 8ull * (vpn >> (9 * (level - 1)));
}

/* The page-table placement the device's memory interfaces apply to the region (SE mode): 0 = no translation in the
 * run (the region is not claimed), else one of the modes below.  One value per run (a run's devices that translate
 * must agree: ALUCore::setTranslation refuses a mix). */
enum PtMode : uint32_t { kPtOff = 0, kPtInterleaved = 1, kPtLocal = 2, kPtCentral = 3 };
inline uint32_t g_ptMode = kPtOff;
inline uint32_t g_ptCentralUnit = 0;

/* The 64 bytes (n <= 256) of the line at byte address lineByteAddr as the x86-64 entries would hold them, for the
 * data statistics that read a line's bytes (a leaf entry maps its page onto the frame of the same number, with the
 * present, writable, user, accessed and dirty bits set; a non-leaf entry points at its table page, with the present,
 * writable, user and accessed bits set).  false: the address is not in the region. */
inline bool ptLineBytes(uint64_t lineByteAddr, uint8_t* out, uint32_t n) {
    if (!inPtRegion(lineByteAddr)) return false;
    const uint64_t base = lineByteAddr & ~63ull;
    for (uint32_t i = 0; i + 8 <= n; i += 8) {
        const uint64_t a = base + i;
        const uint64_t off = a - kPtBase;
        uint64_t v = 0;
        if (off < kLvl2) {                                   // a leaf entry: page number -> the frame of that number
            v = (((off - kLvl1) / 8) << 12) | 0x67;           // present | writable | user | accessed | dirty
        } else if (off < kLvl3) {                            // a PDE: points at its level-1 table page
            v = (kPtBase + kLvl1 + 4096ull * ((off - kLvl2) / 8)) | 0x27;
        } else if (off < kLvl4) {                            // a PDPTE: points at its level-2 table page
            v = (kPtBase + kLvl2 + 4096ull * ((off - kLvl3) / 8)) | 0x27;
        } else if (off < kPtSpan) {                          // a PML4E: points at its level-3 table page
            v = (kPtBase + kLvl3 + 4096ull * ((off - kLvl4) / 8)) | 0x27;
        }
        memcpy(out + i, &v, 8);
    }
    if (n & 7) memset(out + (n & ~7u), 0, n & 7);
    return true;
}

/* ---- configuration ---------------------------------------------------------------------------------------- */
struct Params {
    uint32_t l1Sets = 0, l1Ways = 0, l1HitCycles = 0;      // the first-level data TLB
    uint32_t l2Sets = 0, l2Ways = 0, l2HitCycles = 0;      // the second level (sets x ways == 0: none)
    uint32_t pwcPml4 = 0, pwcPdpt = 0, pwcPd = 0;          // walk-cache entries per upper level (0: none)
    uint32_t pwcHitCycles = 0;                              // a walk's lookup of its walk caches
    bool adWrites = false;                                  // the accessed / dirty bits are written to the entry
    uint32_t ptMode = kPtOff;                               // PtMode
    uint32_t ptCentralUnit = 0;                             // the unit that holds the tables (kPtCentral)
    bool faultReplay = false;                               // a first touch of a page no element has touched faults
    uint64_t reportCycles = 0, serviceCycles = 0, replayCycles = 0;   // a fault's three parts, in PE cycles
};
/* The wire form main.cpp writes into the zsim configuration: "key=value" pairs separated by ';' (every key is given;
 * the values come from the part record params/translation/<preset>.yaml and the run's own keys). */
/* ---- the configuration record ----------------------------------------------------------------------------- */
inline bool isPow2(uint64_t v) { return v && !(v & (v - 1)); }

inline bool parseParams(const char* spec, Params& p, std::string& err) {
    std::map<std::string, std::string> kv;
    std::string s(spec ? spec : "");
    size_t pos = 0;
    while (pos < s.size()) {
        size_t e = s.find(';', pos);
        if (e == std::string::npos) e = s.size();
        const std::string item = s.substr(pos, e - pos);
        pos = e + 1;
        if (item.empty()) continue;
        const size_t q = item.find('=');
        if (q == std::string::npos || q == 0) { err = "malformed item '" + item + "'"; return false; }
        kv[item.substr(0, q)] = item.substr(q + 1);
    }
    static const char* const kNames[] = {"l1_sets", "l1_ways", "l1_hit", "l2_sets", "l2_ways", "l2_hit",
                                         "pwc_pml4", "pwc_pdpt", "pwc_pd", "pwc_hit", "ad", "pt", "central",
                                         "faults", "report_ns", "service_ns", "replay_ns", "mhz"};
    for (const char* k : kNames)
        if (!kv.count(k)) { err = std::string("key '") + k + "' is missing"; return false; }
    for (const auto& e : kv) {
        bool known = false;
        for (const char* k : kNames) if (e.first == k) known = true;
        if (!known) { err = "unknown key '" + e.first + "'"; return false; }
    }
    auto num = [&](const char* k, uint64_t lo, uint64_t hi, uint64_t* out) -> bool {
        const std::string& v = kv[k];
        char* end = nullptr;
        errno = 0;
        const unsigned long long x = strtoull(v.c_str(), &end, 10);
        if (v.empty() || *end || errno || x < lo || x > hi) {
            err = std::string(k) + " = '" + v + "' is not an integer in " + std::to_string(lo) + ".." + std::to_string(hi);
            return false;
        }
        *out = x;
        return true;
    };
    uint64_t v = 0;
    if (!num("l1_sets", 1, 65536, &v)) return false;
    if (!isPow2(v)) { err = "l1_sets " + std::to_string(v) + " is not a power of two"; return false; }
    p.l1Sets = (uint32_t)v;
    if (!num("l1_ways", 1, 128, &v)) return false;
    p.l1Ways = (uint32_t)v;
    if (!num("l1_hit", 0, 1000, &v)) return false;
    p.l1HitCycles = (uint32_t)v;
    uint64_t s2 = 0, w2 = 0, h2 = 0;
    if (!num("l2_sets", 0, 65536, &s2) || !num("l2_ways", 0, 128, &w2) || !num("l2_hit", 0, 1000, &h2)) return false;
    if ((s2 == 0) != (w2 == 0)) { err = "l2_sets and l2_ways are both zero (no second level) or both set"; return false; }
    if (s2 && !isPow2(s2)) { err = "l2_sets " + std::to_string(s2) + " is not a power of two"; return false; }
    p.l2Sets = (uint32_t)s2; p.l2Ways = (uint32_t)w2; p.l2HitCycles = (uint32_t)h2;
    if (!num("pwc_pml4", 0, 1024, &v)) return false;
    p.pwcPml4 = (uint32_t)v;
    if (!num("pwc_pdpt", 0, 1024, &v)) return false;
    p.pwcPdpt = (uint32_t)v;
    if (!num("pwc_pd", 0, 1024, &v)) return false;
    p.pwcPd = (uint32_t)v;
    if (!num("pwc_hit", 0, 1000, &v)) return false;
    p.pwcHitCycles = (uint32_t)v;
    if (!num("ad", 0, 1, &v)) return false;
    p.adWrites = v != 0;
    const std::string& pt = kv["pt"];
    if (pt == "interleaved") p.ptMode = kPtInterleaved;
    else if (pt == "local") p.ptMode = kPtLocal;
    else if (pt == "central") p.ptMode = kPtCentral;
    else { err = "pt '" + pt + "' is not interleaved, local or central"; return false; }
    if (!num("central", 0, 1u << 24, &v)) return false;
    p.ptCentralUnit = (uint32_t)v;
    const std::string& f = kv["faults"];
    if (f == "pin") p.faultReplay = false;
    else if (f == "replay") p.faultReplay = true;
    else { err = "faults '" + f + "' is not pin or replay"; return false; }
    /* a fault's three parts are given in ns and priced in PE cycles at the PE's clock (mhz) */
    double mhz = 0.0;
    auto ns = [&](const char* k, uint64_t* out) -> bool {
        const std::string& t = kv[k];
        char* end = nullptr;
        errno = 0;
        const double x = strtod(t.c_str(), &end);
        if (t.empty() || *end || errno || !(x >= 0.0 && x <= 1.0e7)) {
            err = std::string(k) + " = '" + t + "' is not a number of ns in 0..10000000";
            return false;
        }
        *out = (uint64_t)(x * mhz / 1000.0 + 0.5);
        return true;
    };
    {
        char* end = nullptr;
        mhz = strtod(kv["mhz"].c_str(), &end);
        if (kv["mhz"].empty() || *end || !(mhz > 0.0 && mhz <= 1.0e6)) { err = "mhz = '" + kv["mhz"] + "' is not a clock in MHz"; return false; }
    }
    if (!ns("report_ns", &p.reportCycles) || !ns("service_ns", &p.serviceCycles) || !ns("replay_ns", &p.replayCycles))
        return false;
    return true;
}

/* ---- the structures -------------------------------------------------------------------------------------- */
/* A set-associative TLB level: sets x ways, set = page number mod sets, least-recently-used replacement stamped by
 * the level's own counter.  An invalid way is filled before any is replaced (lowest way first). */
class TlbLevel {
  public:
    void init(uint32_t sets, uint32_t ways) {
        sets_ = sets; ways_ = ways; mask_ = sets ? sets - 1 : 0; clock_ = 0;
        tag_.assign((size_t)sets * ways, 0); stamp_.assign((size_t)sets * ways, 0); dirty_.assign((size_t)sets * ways, 0);
    }
    bool present() const { return sets_ != 0 && ways_ != 0; }
    bool lookup(uint64_t vpn, bool* dirty) {
        const size_t b = (size_t)(vpn & mask_) * ways_;
        for (uint32_t w = 0; w < ways_; w++)
            if (tag_[b + w] == vpn + 1) { stamp_[b + w] = ++clock_; *dirty = dirty_[b + w] != 0; return true; }
        return false;
    }
    void fill(uint64_t vpn, bool dirty) {
        const size_t b = (size_t)(vpn & mask_) * ways_;
        size_t v = b;
        bool found = false;
        for (uint32_t w = 0; w < ways_; w++) {
            if (tag_[b + w] == vpn + 1) { v = b + w; found = true; break; }
        }
        if (!found) {
            for (uint32_t w = 0; w < ways_; w++) if (tag_[b + w] == 0) { v = b + w; found = true; break; }
        }
        if (!found) {
            v = b;
            for (uint32_t w = 1; w < ways_; w++) if (stamp_[b + w] < stamp_[v]) v = b + w;
        }
        tag_[v] = vpn + 1; stamp_[v] = ++clock_; dirty_[v] = dirty ? 1 : 0;
    }
    void markDirty(uint64_t vpn) {
        const size_t b = (size_t)(vpn & mask_) * ways_;
        for (uint32_t w = 0; w < ways_; w++) if (tag_[b + w] == vpn + 1) dirty_[b + w] = 1;
    }
    void flush() { tag_.assign(tag_.size(), 0); stamp_.assign(stamp_.size(), 0); dirty_.assign(dirty_.size(), 0); clock_ = 0; }
  private:
    uint32_t sets_ = 0, ways_ = 0, mask_ = 0;
    uint64_t clock_ = 0;
    std::vector<uint64_t> tag_, stamp_;
    std::vector<uint8_t> dirty_;
};

/* A small fully associative cache of the upper levels' entries (a walk cache), least-recently-used replacement. */
class WalkCache {
  public:
    void init(uint32_t n) { n_ = n; clock_ = 0; tag_.assign(n, 0); stamp_.assign(n, 0); }
    bool present() const { return n_ != 0; }
    bool lookup(uint64_t key) {
        for (uint32_t i = 0; i < n_; i++) if (tag_[i] == key + 1) { stamp_[i] = ++clock_; return true; }
        return false;
    }
    void insert(uint64_t key) {
        if (!n_) return;
        size_t v = 0;
        bool found = false;
        for (uint32_t i = 0; i < n_; i++) if (tag_[i] == key + 1) { v = i; found = true; break; }
        if (!found) {
            for (uint32_t i = 0; i < n_; i++) if (tag_[i] == 0) { v = i; found = true; break; }
        }
        if (!found) {
            v = 0;
            for (uint32_t i = 1; i < n_; i++) if (stamp_[i] < stamp_[v]) v = i;
        }
        tag_[v] = key + 1; stamp_[v] = ++clock_;
    }
    void flush() { tag_.assign(tag_.size(), 0); stamp_.assign(stamp_.size(), 0); clock_ = 0; }
  private:
    uint32_t n_ = 0;
    uint64_t clock_ = 0;
    std::vector<uint64_t> tag_, stamp_;
};

/* What this element knows of each page's entry: the accessed and dirty bits it has set, and that the page is present
 * (open addressing, grows at half load; touched by the element's own thread only). */
class PageBits {
  public:
    enum : uint8_t { A = 1, D = 2, P = 4 };
    uint8_t get(uint64_t vpn) const {
        if (!cap_) return 0;
        for (size_t h = slot(vpn);; h = (h + 1) & (cap_ - 1)) {
            if (key_[h] == vpn + 1) return val_[h];
            if (key_[h] == 0) return 0;
        }
    }
    void set(uint64_t vpn, uint8_t bits) {
        if (2 * (n_ + 1) > cap_) grow();
        size_t h = slot(vpn);
        for (;; h = (h + 1) & (cap_ - 1)) {
            if (key_[h] == vpn + 1) { val_[h] |= bits; return; }
            if (key_[h] == 0) break;
        }
        key_[h] = vpn + 1; val_[h] = bits; n_++;
    }
    size_t size() const { return n_; }
  private:
    size_t slot(uint64_t vpn) const { return (size_t)((vpn * 0x9E3779B97F4A7C15ull) >> 20) & (cap_ - 1); }
    void grow() {
        std::vector<uint64_t> ok; std::vector<uint8_t> ov;
        ok.swap(key_); ov.swap(val_);
        cap_ = cap_ ? cap_ * 2 : 1024;
        key_.assign(cap_, 0); val_.assign(cap_, 0); n_ = 0;
        for (size_t i = 0; i < ok.size(); i++) if (ok[i]) set(ok[i] - 1, ov[i]);
    }
    size_t cap_ = 0, n_ = 0;
    std::vector<uint64_t> key_;
    std::vector<uint8_t> val_;
};

/* The counters of one element (whole run; the ROI's are the difference from the snapshot taken at roi_begin). */
struct Counters {
    uint64_t lookups = 0, l1Hits = 0, l2Hits = 0, misses = 0, walks = 0, bypass = 0;
    uint64_t pwcHitPd = 0, pwcHitPdpt = 0, pwcHitPml4 = 0;
    uint64_t pteRd[4] = {0, 0, 0, 0};                      // reads by level (index level - 1)
    uint64_t pteRdRemote = 0, pteWr = 0, pteWrRemote = 0;  // reads and writes that left the element's own unit
    uint64_t faults = 0;
    uint64_t tlbCycles = 0, walkCycles = 0, adCycles = 0, faultCycles = 0, cycles = 0;
};

/* One element's translation state. */
struct PeXlate {
    Params p;
    TlbLevel l1, l2;
    WalkCache pwc[3];          // [0] PML4E (keyed by page >> 27), [1] PDPTE (page >> 18), [2] PDE (page >> 9)
    bool hasL2 = false, hasPwc = false;
    PageBits pages;
    Counters c, base;
    uint64_t lastFfVpn = ~0ull;
};

/* The lookup of page `vpn` in the TLB levels: 0 = a hit in the first level, 1 = a hit in the second (the first level takes
 * the entry), 2 = a miss in every level.  *dirty is the entry's dirty bit on a hit. */
inline int tlbLookup(PeXlate& x, uint64_t vpn, bool* dirty) {
    if (x.l1.lookup(vpn, dirty)) return 0;
    if (x.hasL2 && x.l2.lookup(vpn, dirty)) { x.l1.fill(vpn, *dirty); return 1; }
    return 2;
}

/* The plan of a walk for page `vpn`: the topmost level it reads, 4 (PML4E) down to 1 (the leaf alone), by the longest
 * prefix the walk caches hold (the page directory entry first); the walk caches then take the entries the walk reads, and
 * the hit of the one that decided it is counted.  The walk reads that level and every level below it, top down. */
inline int walkPlan(PeXlate& x, uint64_t vpn) {
    int first = 4;
    if (x.pwc[2].present() && x.pwc[2].lookup(vpn >> 9)) { first = 1; x.c.pwcHitPd++; }
    else if (x.pwc[1].present() && x.pwc[1].lookup(vpn >> 18)) { first = 2; x.c.pwcHitPdpt++; }
    else if (x.pwc[0].present() && x.pwc[0].lookup(vpn >> 27)) { first = 3; x.c.pwcHitPml4++; }
    if (first >= 4) x.pwc[0].insert(vpn >> 27);
    if (first >= 3) x.pwc[1].insert(vpn >> 18);
    if (first >= 2) x.pwc[2].insert(vpn >> 9);
    return first;
}

}  // namespace pimid_xlate

#endif  // TRANSLATION_H_

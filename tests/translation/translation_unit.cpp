/* translation_unit.cpp -- host-side test of PE-side address translation's arithmetic (1.14.21).
 *
 * It builds against external/zsim/src/translation.h alone (no simulator): the page-table entry addresses and the bytes of
 * their lines, the TLB level (set index, least-recently-used replacement, dirty bit, flush), the walk cache, the page-bit
 * table, the two-level lookup, the walk plan (which levels a walk reads), and the configuration reader. The page sequences
 * of the last group are those of the probe cells whose counters the simulator's runs are checked against (docs/translation.md).
 *
 *   g++ -std=c++17 -O2 -I external/zsim/src tests/translation/translation_unit.cpp -o translation_unit
 *   ./translation_unit
 * Prints TRANSLATION_UNIT PASS (exit 0) or FAIL (exit 1), and each failed check.
 */
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include "translation.h"

using namespace pimid_xlate;

static int g_fail = 0, g_checks = 0;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { g_checks++; const unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); \
    if (_a != _b) { g_fail++; printf("FAILED %s:%d: %s = %llu, expected %s = %llu\n", __FILE__, __LINE__, #a, _a, #b, _b); } } while (0)

static PeXlate make(uint32_t l1s, uint32_t l1w, uint32_t l2s, uint32_t l2w, uint32_t pml4, uint32_t pdpt, uint32_t pd) {
    PeXlate x;
    x.l1.init(l1s, l1w);
    x.hasL2 = l2s && l2w;
    if (x.hasL2) x.l2.init(l2s, l2w);
    x.pwc[0].init(pml4); x.pwc[1].init(pdpt); x.pwc[2].init(pd);
    x.hasPwc = pml4 || pdpt || pd;
    return x;
}

/* what a run of the translator does with a page sequence: the TLB levels, then the walk's plan and the fills */
struct Tally { uint64_t lookups = 0, l1 = 0, l2 = 0, miss = 0, reads = 0, rdL[5] = {0, 0, 0, 0, 0}; };
static Tally run(PeXlate& x, const uint64_t* vpn, size_t n) {
    Tally t;
    for (size_t i = 0; i < n; i++) {
        t.lookups++;
        bool dirty = false;
        const int lv = tlbLookup(x, vpn[i], &dirty);
        if (lv == 0) { t.l1++; continue; }
        if (lv == 1) { t.l2++; continue; }
        t.miss++;
        const int first = walkPlan(x, vpn[i]);
        for (int l = first; l >= 1; l--) { t.reads++; t.rdL[l]++; }
        x.l1.fill(vpn[i], true);
        if (x.hasL2) x.l2.fill(vpn[i], true);
    }
    return t;
}
static void seq(uint64_t* out, uint64_t base, long K, long S, long R) {
    size_t n = 0;
    for (long r = 0; r < R; r++) for (long p = 0; p < K; p++) out[n++] = base + (uint64_t)(p * S);
}

int main() {
    /* ---- the entry addresses: x86-64's radix layout, 8-byte entries */
    CHECK_EQ(entryAddr(1, 0), kPtBase + kLvl1);
    CHECK_EQ(entryAddr(1, 7), kPtBase + kLvl1 + 56);
    CHECK_EQ(entryAddr(1, 8) >> 6, (entryAddr(1, 0) >> 6) + 1);        // 8 neighbouring pages share a 64-byte line
    CHECK_EQ(entryAddr(1, 5) >> 6, entryAddr(1, 0) >> 6);
    CHECK_EQ(entryAddr(2, 511), entryAddr(2, 0));                       // a leaf table maps 512 pages: one PDE
    CHECK_EQ(entryAddr(2, 512), entryAddr(2, 0) + 8);
    CHECK_EQ(entryAddr(3, (1ull << 18) - 1), entryAddr(3, 0));
    CHECK_EQ(entryAddr(3, 1ull << 18), entryAddr(3, 0) + 8);
    CHECK_EQ(entryAddr(4, kMaxVpn - 1), entryAddr(4, 0));                // one PML4 entry maps the 512 GiB the guest has
    CHECK(inPtRegion(entryAddr(1, kMaxVpn - 1)) && inPtRegion(entryAddr(4, 0)) && !inPtRegion(kPtBase - 1) && !inPtRegion(kPtBase + kPtSpan));
    CHECK(entryAddr(1, kMaxVpn - 1) + 8 <= kPtBase + kLvl2);            // the levels' arrays do not overlap
    CHECK(entryAddr(2, kMaxVpn - 1) + 8 <= kPtBase + kLvl3);
    CHECK(entryAddr(3, kMaxVpn - 1) + 8 <= kPtBase + kLvl4);
    for (int lv = 1; lv <= 4; lv++) CHECK(entryAddr(lv, 12345) % 8 == 0);

    /* ---- the bytes of a table line (the data statistics read them): a leaf entry maps its page onto the frame of that number */
    {
        uint8_t b[64];
        CHECK(ptLineBytes(entryAddr(1, 21), b, 64));
        uint64_t e; memcpy(&e, b + 8 * (21 % 8), 8);
        CHECK_EQ(e, (21ull << 12) | 0x67);
        CHECK(ptLineBytes(entryAddr(2, 5 * 512), b, 64));
        memcpy(&e, b + 8 * 5, 8);                                        // entry 5 of its line
        CHECK_EQ(e, (kPtBase + kLvl1 + 4096ull * 5) | 0x27);            // a PDE points at its leaf table page
        CHECK(!ptLineBytes(0x1000, b, 64));
    }

    /* ---- the TLB level: 4 sets x 2 ways, set = page mod 4, least recently used replaced */
    {
        TlbLevel t; t.init(4, 2);
        bool d = false;
        CHECK(!t.lookup(0, &d));
        t.fill(0, false); t.fill(4, true);                               // both in set 0
        CHECK(t.lookup(0, &d) && !d);
        CHECK(t.lookup(4, &d) && d);                                     // the dirty bit is the entry's
        CHECK(t.lookup(0, &d));                                          // 0 is now more recent than 4
        t.fill(8, false);                                                // set 0 is full: 4 (least recent) goes
        CHECK(t.lookup(0, &d)); CHECK(!t.lookup(4, &d)); CHECK(t.lookup(8, &d));
        t.fill(1, false);                                                // another set is not disturbed
        CHECK(t.lookup(0, &d) && t.lookup(8, &d) && t.lookup(1, &d));
        t.markDirty(8); CHECK(t.lookup(8, &d) && d);
        t.fill(8, false); CHECK(t.lookup(8, &d) && !d);                  // a fill of a present page replaces its entry in place
        t.flush();
        CHECK(!t.lookup(0, &d) && !t.lookup(8, &d) && !t.lookup(1, &d));
        TlbLevel one; one.init(1, 4);                                    // fully associative: any page in any way
        for (uint64_t v = 100; v < 104; v++) one.fill(v, false);
        for (uint64_t v = 100; v < 104; v++) CHECK(one.lookup(v, &d));
        one.fill(104, false);                                            // 100 was the least recent
        CHECK(!one.lookup(100, &d) && one.lookup(104, &d));
    }

    /* ---- the walk cache: fully associative, least recently used */
    {
        WalkCache w; w.init(2);
        CHECK(!w.lookup(7));
        w.insert(7); w.insert(9);
        CHECK(w.lookup(7));
        w.insert(11);                                                    // 9 is the least recent
        CHECK(w.lookup(7) && !w.lookup(9) && w.lookup(11));
        WalkCache none; none.init(0); none.insert(1);
        CHECK(!none.present() && !none.lookup(1));
    }

    /* ---- what a PE knows of each page's entry */
    {
        PageBits pb;
        CHECK_EQ(pb.get(5), 0);
        pb.set(5, PageBits::A); pb.set(5, PageBits::D);
        CHECK_EQ(pb.get(5), PageBits::A | PageBits::D);
        for (uint64_t v = 1000; v < 6000; v++) pb.set(v, PageBits::P);   // the table grows
        CHECK_EQ(pb.size(), 5001);
        CHECK_EQ(pb.get(5), PageBits::A | PageBits::D);
        CHECK_EQ(pb.get(5999), PageBits::P);
        CHECK_EQ(pb.get(6000), 0);
    }

    /* ---- the plan of a walk: the walk caches' longest prefix (PML4E 2, PDPTE 4, PDE 32 entries) */
    {
        PeXlate x = make(16, 4, 0, 0, 2, 4, 32);
        const uint64_t base = 0x2aab501;                                 // a page of the guest's address space
        CHECK_EQ(walkPlan(x, base), 4);                                  // cold: PML4E, PDPTE, PDE, PTE
        CHECK_EQ(walkPlan(x, base + 1), 1);                              // the same 2 MiB: the leaf alone
        CHECK_EQ(walkPlan(x, base + 512), 2);                            // the next PDE, the same PDPTE: PDE and PTE
        CHECK_EQ(walkPlan(x, base + (1ull << 18)), 3);                   // another PDPTE, the same PML4E: PDPTE, PDE, PTE
        CHECK_EQ(x.c.pwcHitPd, 1); CHECK_EQ(x.c.pwcHitPdpt, 1); CHECK_EQ(x.c.pwcHitPml4, 1);
        /* 33 distinct 2 MiB regions overflow the 32-entry PDE cache: the first is gone, its PDPTE is not */
        PeXlate y = make(16, 4, 0, 0, 2, 4, 32);
        for (uint64_t r = 0; r < 33; r++) walkPlan(y, base + 512 * r);
        CHECK_EQ(walkPlan(y, base), 2);
        PeXlate off = make(16, 4, 0, 0, 0, 0, 0);                        // no walk caches: every walk reads all four levels
        CHECK_EQ(walkPlan(off, base), 4); CHECK_EQ(walkPlan(off, base), 4);
    }

    /* ---- the probe cells' page sequences (base page 0x2aab501): the counters the simulator's runs report */
    static uint64_t v[4096];
    {
        PeXlate x = make(16, 4, 0, 0, 2, 4, 32);                         // p48: 3 pages per set, resident after the first pass
        seq(v, 0x2aab501, 48, 1, 4);
        Tally t = run(x, v, 192);
        CHECK_EQ(t.lookups, 192); CHECK_EQ(t.l1, 144); CHECK_EQ(t.miss, 48); CHECK_EQ(t.reads, 51);
    }
    {
        PeXlate x = make(16, 4, 0, 0, 2, 4, 32);                         // p64: 4 pages per set, exactly the capacity
        seq(v, 0x2aab501, 64, 1, 4);
        Tally t = run(x, v, 256);
        CHECK_EQ(t.l1, 192); CHECK_EQ(t.miss, 64); CHECK_EQ(t.reads, 67);
    }
    {
        PeXlate x = make(16, 4, 0, 0, 2, 4, 32);                         // p128: 8 pages per set, cyclic: every access misses
        seq(v, 0x2aab501, 128, 1, 4);
        Tally t = run(x, v, 512);
        CHECK_EQ(t.l1, 0); CHECK_EQ(t.miss, 512); CHECK_EQ(t.reads, 515);
    }
    {
        PeXlate x = make(16, 4, 0, 0, 2, 4, 32);                         // p64s16: 64 pages 64 KiB apart, all in one set; spans 3 PDEs
        seq(v, 0x2aab501, 64, 16, 4);
        Tally t = run(x, v, 256);
        CHECK_EQ(t.l1, 0); CHECK_EQ(t.miss, 256); CHECK_EQ(t.reads, 261); CHECK_EQ(t.rdL[2], 3);
    }
    {
        PeXlate x = make(16, 4, 128, 8, 2, 4, 32);                       // p128 with a second level (128 x 8): it holds all 128 pages
        seq(v, 0x2aab501, 128, 1, 4);
        Tally t = run(x, v, 512);
        CHECK_EQ(t.l1, 0); CHECK_EQ(t.l2, 384); CHECK_EQ(t.miss, 128); CHECK_EQ(t.reads, 131);
    }
    {
        PeXlate x = make(16, 4, 0, 0, 0, 0, 0);                          // p64 without walk caches: 4 reads a walk
        seq(v, 0x2aab501, 64, 1, 2);
        Tally t = run(x, v, 128);
        CHECK_EQ(t.miss, 64); CHECK_EQ(t.reads, 256);
    }

    /* ---- the configuration reader */
    {
        const std::string good = "l1_sets=16;l1_ways=4;l1_hit=1;l2_sets=0;l2_ways=0;l2_hit=0;pwc_pml4=2;pwc_pdpt=4;pwc_pd=32;pwc_hit=1;"
                                 "ad=1;pt=interleaved;central=0;faults=pin;report_ns=0;service_ns=0;replay_ns=0;mhz=1000";
        Params p; std::string err;
        CHECK(parseParams(good.c_str(), p, err));
        CHECK_EQ(p.l1Sets, 16); CHECK_EQ(p.l1Ways, 4); CHECK_EQ(p.l1HitCycles, 1); CHECK_EQ(p.l2Sets, 0);
        CHECK_EQ(p.pwcPml4, 2); CHECK_EQ(p.pwcPdpt, 4); CHECK_EQ(p.pwcPd, 32); CHECK(p.adWrites);
        CHECK_EQ(p.ptMode, kPtInterleaved); CHECK(!p.faultReplay);
        auto with = [&](const std::string& from, const std::string& to) {
            std::string s = good; const size_t i = s.find(from); s.replace(i, from.size(), to); return s; };
        Params q;
        CHECK(parseParams(with("pt=interleaved", "pt=local").c_str(), q, err) && q.ptMode == kPtLocal);
        CHECK(parseParams(with("pt=interleaved", "pt=central").c_str(), q, err) && q.ptMode == kPtCentral);
        CHECK(parseParams(with("l2_sets=0;l2_ways=0;l2_hit=0", "l2_sets=128;l2_ways=8;l2_hit=10").c_str(), q, err) && q.l2Sets == 128 && q.l2Ways == 8);
        /* a fault's three parts are given in ns and become PE cycles at the PE's clock */
        const std::string rep = with("faults=pin;report_ns=0;service_ns=0;replay_ns=0", "faults=replay;report_ns=500;service_ns=2000;replay_ns=300");
        CHECK(parseParams(rep.c_str(), q, err) && q.faultReplay);
        CHECK_EQ(q.reportCycles, 500); CHECK_EQ(q.serviceCycles, 2000); CHECK_EQ(q.replayCycles, 300);
        const std::string half = with("mhz=1000", "mhz=500");
        std::string r2 = rep; r2.replace(r2.find("mhz=1000"), 8, "mhz=500");
        CHECK(parseParams(r2.c_str(), q, err)); CHECK_EQ(q.serviceCycles, 1000);
        /* refusals */
        CHECK(!parseParams(with("l1_sets=16", "l1_sets=12").c_str(), q, err));          // not a power of two
        CHECK(!parseParams(with("l1_sets=16;", "").c_str(), q, err));                    // a key missing
        CHECK(!parseParams((good + ";extra=1").c_str(), q, err));                        // an unknown key
        CHECK(!parseParams(with("pt=interleaved", "pt=scattered").c_str(), q, err));
        CHECK(!parseParams(with("faults=pin", "faults=migrate").c_str(), q, err));
        CHECK(!parseParams(with("l2_sets=0", "l2_sets=64").c_str(), q, err));            // a second level of sets and no ways
        CHECK(!parseParams(with("l1_ways=4", "l1_ways=0").c_str(), q, err));
        CHECK(!parseParams(with("mhz=1000", "mhz=0").c_str(), q, err));
        CHECK(!parseParams("", q, err));
    }

    printf("TRANSLATION_UNIT %s (%d checks, %d failed)\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}

/**
 * translation.cpp -- PE-side address translation in SE mode (1.14.21); see translation.h.
 *
 * The configuration record's reader, the page-table region's bytes, and the ALUCore methods that translate an
 * access: the TLB lookup, the page walk through the element's memory interface, the accessed / dirty bit writes
 * and the replayable fault.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "translation.h"
#include "alu_core.h"
#include "pe_memory_interface.h"
#include "zsim.h"
#include "log.h"
#include "stats.h"
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <map>

using namespace pimid_xlate;

/* ---- ALUCore: the translation of one access ---------------------------------------------------------------- */
void ALUCore::setTranslation(const char* spec) {
    PeXlate* x = new PeXlate();
    std::string err;
    if (!parseParams(spec, x->p, err)) panic("%s: translation: %s", name.c_str(), err.c_str());
    if (!mi_)
        panic("%s: translation walks the page tables through the PE's memory interface, and this PE has none "
              "(no device memory hierarchy is wired)", name.c_str());
    const Params& p = x->p;
    x->l1.init(p.l1Sets, p.l1Ways);
    x->hasL2 = p.l2Sets != 0 && p.l2Ways != 0;
    if (x->hasL2) x->l2.init(p.l2Sets, p.l2Ways);
    x->pwc[0].init(p.pwcPml4); x->pwc[1].init(p.pwcPdpt); x->pwc[2].init(p.pwcPd);
    x->hasPwc = p.pwcPml4 || p.pwcPdpt || p.pwcPd;
    if (g_ptMode == kPtOff) {
        g_ptMode = p.ptMode; g_ptCentralUnit = p.ptCentralUnit;
    } else if (g_ptMode != p.ptMode || (p.ptMode == kPtCentral && g_ptCentralUnit != p.ptCentralUnit)) {
        panic("%s: translation: the page-table placement is one per run, and another group of PEs states a different one",
              name.c_str());
    }
    xl_ = x;
    info("ALU Core '%s': address translation on: L1 TLB %ux%u (%u cycles), L2 TLB %ux%u (%u cycles), walk caches %u/%u/%u "
         "(%u cycles), accessed/dirty writes %s, page tables %s, faults %s",
         name.c_str(), p.l1Sets, p.l1Ways, p.l1HitCycles, p.l2Sets, p.l2Ways, p.l2HitCycles, p.pwcPml4, p.pwcPdpt, p.pwcPd,
         p.pwcHitCycles, p.adWrites ? "on" : "off",
         p.ptMode == kPtInterleaved ? "interleaved" : p.ptMode == kPtLocal ? "local" : "central",
         p.faultReplay ? "replay" : "pin");
}

/* one access to a page-table entry, priced as a data access of this PE: the PE's own access charge, then the
 * memory interface (the walk's reads are dependent: each one starts when the one before returned) */
void ALUCore::xlPteAccess(uint64_t byteAddr, bool write, int level) {
    PeXlate* x = xl_;
    const Address line = byteAddr >> lineBits;
    curCycle += chargeAccess();
    if (!dmaWindow_ && !mi_->isLocalAddress(line)) {
        MESIState state = I;
        MemReq req = {line, write ? GETX : GETS, 0, &state, curCycle, nullptr, state, srcId_, MemReq::PAGEWALK};
        curCycle = mi_->access(req);
    }
    const bool remote = mi_->pathIsRemote(line);
    if (write) { x->c.pteWr++; if (remote) x->c.pteWrRemote++; }
    else { x->c.pteRd[level - 1]++; if (remote) x->c.pteRdRemote++; }
}

/* the accessed bit (and, for a store, the dirty bit) of the page's leaf entry, written when this element has not set it */
void ALUCore::xlAdUpdate(uint64_t vpn, bool store) {
    PeXlate* x = xl_;
    const uint8_t want = (uint8_t)(PageBits::A | (store ? PageBits::D : 0));
    if (!x->p.adWrites) { x->pages.set(vpn, (uint8_t)(want | PageBits::P)); return; }
    if ((x->pages.get(vpn) & want) == want) return;
    const uint64_t a0 = curCycle;
    xlPteAccess(entryAddr(1, vpn), true, 1);
    x->pages.set(vpn, (uint8_t)(want | PageBits::P));
    x->c.adCycles += curCycle - a0;
}

/* a walk: the walk caches say which upper levels to skip, the others are read top down (each read waits for the one
 * before), the walk caches take what was read.  With faults: replay, a page no element has touched is not present:
 * the walk ends there, the fault is reported, serviced and replayed, and the access walks again. */
void ALUCore::xlWalk(uint64_t vpn, bool store) {
    PeXlate* x = xl_;
    Counters& c = x->c;
    const Params& p = x->p;
    for (;;) {
        c.walks++;
        const uint64_t w0 = curCycle;
        if (x->hasPwc) curCycle += p.pwcHitCycles;
        const int first = walkPlan(*x, vpn);   // the topmost level this walk reads; the walk caches take what it reads
        for (int lv = first; lv >= 1; lv--) xlPteAccess(entryAddr(lv, vpn), false, lv);
        c.walkCycles += curCycle - w0;
        if (p.faultReplay && !(x->pages.get(vpn) & PageBits::P) && !mi_->pageTouched(vpn)) {
            c.faults++;
            const uint64_t f0 = curCycle;
            curCycle += p.reportCycles + p.serviceCycles + p.replayCycles;
            c.faultCycles += curCycle - f0;
            x->pages.set(vpn, PageBits::P);
            continue;
        }
        break;
    }
    xlAdUpdate(vpn, store);
    const bool dirty = !p.adWrites || (x->pages.get(vpn) & PageBits::D);
    x->l1.fill(vpn, dirty);
    if (x->hasL2) x->l2.fill(vpn, dirty);
}

/* the translation of one load or store: the first-level TLB, the second, the walk */
void ALUCore::xlTranslate(uint64_t addr, bool store) {
    PeXlate* x = xl_;
    if (dmaWindow_) return;   // a staging copy is charged in bulk on the link
    if (pimidCommParked) return;   // parked in an MPI communication window: the memory interface prices and counts nothing there
    const uint64_t vpn = addr >> 12;
    Counters& c = x->c;
    if (vpn >= kMaxVpn) { c.bypass++; return; }   // outside the guest's reservation: nothing maps it
    const Params& p = x->p;
    const uint64_t t0 = curCycle;
    c.lookups++;
    curCycle += p.l1HitCycles;
    c.tlbCycles += p.l1HitCycles;
    bool dirty = false;
    const int lv = tlbLookup(*x, vpn, &dirty);   // 0 first level, 1 second level, 2 miss
    if (lv != 0 && x->hasL2) {
        curCycle += p.l2HitCycles;
        c.tlbCycles += p.l2HitCycles;
    }
    if (lv == 2) {
        c.misses++;
        xlWalk(vpn, store);
    } else {
        if (lv == 0) c.l1Hits++; else c.l2Hits++;
        if (store && !dirty) {   // the entry is clean: the first store sets the dirty bit in the leaf entry
            xlAdUpdate(vpn, true);
            x->l1.markDirty(vpn);
            if (x->hasL2) x->l2.markDirty(vpn);
        }
    }
    c.cycles += curCycle - t0;
}

/* the DMA engine translates the memory side of a transfer once per 4 KiB page */
void ALUCore::xlDma(uint64_t dramSide, uint64_t bytes, bool toDram) {
    const uint64_t first = dramSide >> 12, last = (dramSide + bytes - 1) >> 12;
    for (uint64_t pg = first; pg <= last; pg++) xlTranslate(pg << 12, toDram);
}

/* the pre-ROI fast phase runs no translation: the page's entry is as the earlier accesses left it (accessed, dirty,
 * present), and the TLB is empty at the region's start */
void ALUCore::xlTouchFf(uint64_t addr) {
    PeXlate* x = xl_;
    const uint64_t vpn = addr >> 12;
    if (vpn == x->lastFfVpn || vpn >= kMaxVpn) return;
    x->lastFfVpn = vpn;
    x->pages.set(vpn, (uint8_t)(PageBits::A | PageBits::D | PageBits::P));
}

void ALUCore::xlColdReset() {
    PeXlate* x = xl_;
    x->l1.flush();
    if (x->hasL2) x->l2.flush();
    for (auto& w : x->pwc) w.flush();
    x->lastFfVpn = ~0ull;
}

void ALUCore::xlMarkRoi() { xl_->base = xl_->c; }

namespace {
template <typename F>
void addXlStat(AggregateStat* s, const char* name, const char* desc, F f) {
    auto st = makeLambdaStat(f);
    st->init(name, desc);
    s->append(st);
}
}  // namespace

void ALUCore::xlInitStats(AggregateStat* s) {
    PeXlate* x = xl_;
#define XL_STAT(NAME, DESC, FIELD) addXlStat(s, NAME, DESC, [x]() -> uint64_t { return x->c.FIELD - x->base.FIELD; })
    XL_STAT("xlLookups", "Loads and stores this PE translated (ROI)", lookups);
    XL_STAT("xlL1Hits", "Translations that hit the first-level TLB (ROI)", l1Hits);
    if (x->hasL2) XL_STAT("xlL2Hits", "Translations that missed the first level and hit the second (ROI)", l2Hits);
    XL_STAT("xlMisses", "Translations that missed every TLB level and walked (ROI)", misses);
    XL_STAT("xlWalks", "Page walks (ROI; a replayed fault walks again)", walks);
    XL_STAT("xlBypass", "Accesses outside the guest's address reservation, not translated (ROI)", bypass);
    XL_STAT("xlPwcHitPd", "Walks that found the page directory entry in the walk cache and read the leaf entry only (ROI)", pwcHitPd);
    XL_STAT("xlPwcHitPdpt", "Walks that found the PDPT entry in the walk cache (ROI)", pwcHitPdpt);
    XL_STAT("xlPwcHitPml4", "Walks that found the PML4 entry in the walk cache (ROI)", pwcHitPml4);
    addXlStat(s, "xlPteRdL1", "Leaf (level-1) page-table entries read by walks (ROI)", [x]() -> uint64_t { return x->c.pteRd[0] - x->base.pteRd[0]; });
    addXlStat(s, "xlPteRdL2", "Level-2 (PDE) entries read by walks (ROI)", [x]() -> uint64_t { return x->c.pteRd[1] - x->base.pteRd[1]; });
    addXlStat(s, "xlPteRdL3", "Level-3 (PDPTE) entries read by walks (ROI)", [x]() -> uint64_t { return x->c.pteRd[2] - x->base.pteRd[2]; });
    addXlStat(s, "xlPteRdL4", "Level-4 (PML4E) entries read by walks (ROI)", [x]() -> uint64_t { return x->c.pteRd[3] - x->base.pteRd[3]; });
    XL_STAT("xlPteRdRemote", "Page-table reads whose entry is in another unit than this PE's (ROI)", pteRdRemote);
    XL_STAT("xlPteWr", "Page-table writes: accessed and dirty bits set in the leaf entry (ROI)", pteWr);
    XL_STAT("xlPteWrRemote", "Page-table writes to another unit than this PE's (ROI)", pteWrRemote);
    XL_STAT("xlFaults", "Page faults serviced (ROI; faults: replay)", faults);
    XL_STAT("xlTlbCycles", "Cycles of TLB lookups (ROI)", tlbCycles);
    XL_STAT("xlWalkCycles", "Cycles of page walks, from the walk caches' lookup to the last entry read (ROI)", walkCycles);
    XL_STAT("xlAdCycles", "Cycles of accessed/dirty bit writes (ROI)", adCycles);
    XL_STAT("xlFaultCycles", "Cycles of fault report, service and replay (ROI)", faultCycles);
    XL_STAT("xlCycles", "Cycles this PE spent translating: lookups, walks, bit writes, faults (ROI)", cycles);
#undef XL_STAT
}

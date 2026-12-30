/** $lic$
 * Copyright (C) 2012-2015 by Massachusetts Institute of Technology
 * Copyright (C) 2010-2013 by The Board of Trustees of Stanford University
 *
 * This file is part of zsim.
 *
 * zsim is free software; you can redistribute it and/or modify it under the
 * terms of the GNU General Public License as published by the Free Software
 * Foundation, version 2.
 *
 * zsim is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "ninc_cache.h"
#include <algorithm>
#include "galloc.h"
#include "network.h"
#include "zsim.h"

NonInclusiveCache::NonInclusiveCache(uint32_t _numLines, uint32_t _ways, uint32_t _accLat, uint32_t _invLat, const g_string& _name,
                                     uint32_t _groups, uint32_t _groupChildren, uint32_t _otherLat)
    : Cache(_numLines, nullptr, nullptr, nullptr, _accLat, _invLat, _name), dWays(_ways),
      dGroups(_groups), groupChildren(_groupChildren), otherLat(_otherLat), dClock(0),
      sfTab(nullptr), sfBits(nullptr), sfWords(1), sfShift(64), sfCap(0), sfUsed(0), selfId(0) {
    if (dWays == 0 || numLines % dWays != 0) panic("[%s] %u lines are not a whole number of %u-way sets", name.c_str(), numLines, dWays);
    dSets = numLines / dWays;
    if (dSets & (dSets - 1)) panic("[%s] the number of sets (%u) must be a power of two", name.c_str(), dSets);
    if (dGroups == 0 || dGroups > 32 || (dGroups > 1 && groupChildren == 0)) panic("[%s] %u groups of %u children: 1 to 32 groups", name.c_str(), dGroups, groupChildren);
    if ((uint64_t)numLines * dGroups > INT32_MAX) panic("[%s] %u arrays of %u lines are too many lines", name.c_str(), dGroups, numLines);
    dTag = gm_calloc<Address>((size_t)numLines * dGroups);
    dState = gm_calloc<uint8_t>((size_t)numLines * dGroups);
    dStamp = gm_calloc<uint64_t>((size_t)numLines * dGroups);
    for (uint32_t i = 0; i < numLines * dGroups; i++) dDrop(i);
    futex_init(&ccLock);
}

/* The address hash a MESI bottom controller uses to choose among several parents. */
uint32_t NonInclusiveCache::getParentId(Address lineAddr) const {
    uint32_t res = 0;
    uint64_t tmp = lineAddr;
    for (uint32_t i = 0; i < 4; i++) {
        res ^= (uint32_t) (((uint64_t)0xffff) & tmp);
        tmp = tmp >> 16;
    }
    return (res % parents.size());
}

void NonInclusiveCache::setParents(uint32_t _childId, const g_vector<MemObject*>& _parents, Network* network) {
    selfId = _childId;
    parents.resize(_parents.size());
    parentRTTs.resize(_parents.size());
    for (uint32_t p = 0; p < parents.size(); p++) {
        parents[p] = _parents[p];
        parentRTTs[p] = (network) ? network->getLineRTT(name.c_str(), parents[p]->getName()) : 0;
    }
}

void NonInclusiveCache::setChildren(const g_vector<BaseCache*>& _children, Network* network) {
    if (_children.size() > MAX_CACHE_CHILDREN) {
        panic("[%s] Children size (%d) > MAX_CACHE_CHILDREN (%d)", name.c_str(), (uint32_t)_children.size(), MAX_CACHE_CHILDREN);
    }
    if (dGroups > 1 && (_children.size() + groupChildren - 1) / groupChildren != dGroups)
        panic("[%s] %u children in groups of %u are not %u groups", name.c_str(), (uint32_t)_children.size(), groupChildren, dGroups);
    children.resize(_children.size());
    childrenRTTs.resize(_children.size());
    for (uint32_t c = 0; c < children.size(); c++) {
        children[c] = _children[c];
        childrenRTTs[c] = (network) ? network->getLineRTT(name.c_str(), children[c]->getName()) : 0;
    }
    sfWords = std::max<uint32_t>(1, (children.size() + 63) / 64);
    // the children hold about as many lines as this cache: start at twice its lines (the table grows if they hold more)
    uint64_t cap = 1024;
    while (cap < (dGroups > 1 ? (4ull * dGroups * numLines + 2) / 3 : 2ull * numLines)) cap *= 2;   // split: the arrays' lines are in it, so full size at once
    sfAlloc(cap);
    sfCap0 = cap;
}

/* the region's cold start (MemObject::coldReset): every data-array line dropped (a dirty one is written back
 * untimed), the LRU clock and the snoop filter as built; returns the lines dirty with respect to memory */
uint64_t NonInclusiveCache::coldReset() {
    futex_lock(&ccLock);
    uint64_t dirty = 0;
    for (uint32_t i = 0; i < numLines * dGroups; i++) { if (dState[i] == M) dirty++; dDrop(i); }
    if (dGroups > 1) for (uint64_t s = 0; s < sfCap; s++) if (sfTab[s].groups && sfTab[s].mem == M) dirty++;   // the state is the snoop filter's
    dClock = 0;
    gm_free(sfTab); gm_free(sfBits);
    sfTab = nullptr; sfBits = nullptr; sfCap = 0;
    if (sfCap0) sfAlloc(sfCap0);
    futex_unlock(&ccLock);
    return dirty;
}

void NonInclusiveCache::initStats(AggregateStat* parentStat) {
    AggregateStat* cacheStat = new AggregateStat();
    cacheStat->init(name.c_str(), "Cache stats");
    profGETSHit.init("hGETS", "GETS hits (served on chip: by this cache or by another child)");
    profGETXHit.init("hGETX", "GETX hits (served on chip)");
    profGETSMiss.init("mGETS", "GETS misses");
    profGETXMissIM.init("mGETXIM", "GETX I->M misses");
    profGETXMissSM.init("mGETXSM", "GETX S->M misses (upgrade misses)");
    profPUTS.init("PUTS", "Clean evictions (from lower level)");
    profPUTX.init("PUTX", "Dirty evictions (from lower level)");
    profDataHit.init("dHit", "GET hits on this cache's data array");
    profPeerHit.init("cHit", "GET hits on a line only another child holds");
    profFill.init("fill", "Lines written into the data array (children's evictions and copies of shared lines)");
    profFillDirty.init("fillM", "Of those, dirty lines");
    profSharedCopy.init("shCopy", "Copies of lines shared across children");
    profDataEvict.init("dEvict", "Data-array evictions");
    profDataWB.init("dWB", "Data-array evictions written back to memory");
    profRace.init("race", "Child requests that raced with an invalidation");
    profGETNextLevelLat.init("latGETnl", "GET request latency on next level");
    profGETNetLat.init("latGETnet", "GET request latency on network to next level");
    profSFLookup.init("sfLookup", "Snoop-filter lookups (every request that reached it)");
    profSFUpdate.init("sfUpdate", "Snoop-filter entry writes (a request that added or removed a holder, or changed a line's state)");
    Counter* all[] = {&profGETSHit, &profGETXHit, &profGETSMiss, &profGETXMissIM, &profGETXMissSM, &profPUTS, &profPUTX,
                      &profDataHit, &profPeerHit, &profFill, &profFillDirty, &profSharedCopy, &profDataEvict, &profDataWB,
                      &profRace, &profGETNextLevelLat, &profGETNetLat, &profSFLookup, &profSFUpdate};
    for (Counter* c : all) cacheStat->append(c);
    if (dGroups > 1) {
        profOtherHit.init("oHit", "GET hits on a line only other groups hold (the split L3)");
        profOtherClean.init("oClean", "Of those, lines clean with respect to memory");
        profOtherInv.init("oInv", "Other GETX hits that invalidated another group's copy");
        cacheStat->append(&profOtherHit);
        cacheStat->append(&profOtherClean);
        cacheStat->append(&profOtherInv);
        profOtherLat.init("oLat", "Cycles from request to answer of the GET hits on a line only other groups hold (mean: oLat / oHit)");
        profOtherHitBy.init("oHitBy", "GET hits on a line only other groups hold, by requesting child", children.size());
        cacheStat->append(&profOtherLat);
        cacheStat->append(&profOtherHitBy);
    }
    parentStat->append(cacheStat);
}

/* ---- data array ---- */

int32_t NonInclusiveCache::dLookup(Address lineAddr, uint32_t group) const {
    const uint32_t first = group * numLines + dSet(lineAddr) * dWays;
    for (uint32_t id = first; id < first + dWays; id++) {
        if (dState[id] != I && dTag[id] == lineAddr) return (int32_t)id;
    }
    return -1;
}

void NonInclusiveCache::dFill(Address lineAddr, MESIState st, uint64_t cycle, uint32_t srcId) {
    assert(st != I);
    profFill.inc();
    if (st == M) profFillDirty.inc();
    const int32_t hit = dLookup(lineAddr);
    if (hit >= 0) {
        dState[hit] = st;
        dTouch(hit);
        return;
    }
    const uint32_t first = dSet(lineAddr) * dWays;
    uint32_t victim = first;
    for (uint32_t id = first; id < first + dWays; id++) {   // a free way, else the least recently used
        if (dState[id] == I) { victim = id; break; }
        if (dStamp[id] < dStamp[victim]) victim = id;
    }
    if (dState[victim] != I) {
        profDataEvict.inc();
        const Address vAddr = dTag[victim];
        /* A victim a child still holds keeps its state in the snoop filter, so dropping the copy loses nothing. A dirty
         * victim no child holds is written back (not on the critical path, as every eviction); a clean one is dropped. */
        if (dState[victim] == M && sfFind(vAddr) < 0) {
            profDataWB.inc();
            MESIState wbState = M;
            MemReq wb = {vAddr, PUTX, selfId, &wbState, cycle, &ccLock, wbState, srcId, 0 /*no flags*/};
            pimidParentAccess(parents[getParentId(vAddr)], wb);
        }
        dDrop(victim);
    }
    dTag[victim] = lineAddr;
    dState[victim] = st;
    dTouch(victim);
}

/* ---- snoop filter ---- */

void NonInclusiveCache::sfAlloc(uint64_t cap) {
    SFEntry* oldTab = sfTab;
    uint64_t* oldBits = sfBits;
    const uint64_t oldCap = sfCap;
    sfCap = cap;
    sfShift = 64 - __builtin_ctzll(cap);
    sfTab = gm_calloc<SFEntry>(sfCap);
    sfBits = gm_calloc<uint64_t>(sfCap * sfWords);
    sfUsed = 0;
    for (uint64_t s = 0; s < oldCap; s++) {
        if (!oldTab[s].live()) continue;
        uint64_t t = sfHome(oldTab[s].tag);
        while (sfTab[t].live()) t = (t + 1) & (sfCap - 1);
        sfTab[t] = oldTab[s];
        std::copy(&oldBits[s * sfWords], &oldBits[(s + 1) * sfWords], &sfBits[t * sfWords]);
        sfUsed++;
    }
    if (oldTab) { gm_free(oldTab); gm_free(oldBits); }
}

int64_t NonInclusiveCache::sfFind(Address a) const {
    for (uint64_t s = sfHome(a); sfTab[s].live(); s = (s + 1) & (sfCap - 1)) {
        if (sfTab[s].tag == a) return (int64_t)s;
    }
    return -1;
}

uint64_t NonInclusiveCache::sfAdd(Address a, MESIState mem) {
    if (4 * (sfUsed + 1) > 3 * sfCap) sfAlloc(2 * sfCap);   // load factor at most 3/4
    uint64_t s = sfHome(a);
    while (sfTab[s].live()) s = (s + 1) & (sfCap - 1);
    sfTab[s].tag = a;
    sfTab[s].numSharers = 0;   // the caller adds the first sharer
    sfTab[s].groups = 0;
    sfTab[s].exclusive = 0;
    sfTab[s].mem = mem;
    std::fill(&sfBits[s * sfWords], &sfBits[(s + 1) * sfWords], 0);
    sfUsed++;
    return s;
}

void NonInclusiveCache::sfErase(uint64_t i) {
    const uint64_t mask = sfCap - 1;
    uint64_t j = i;
    while (true) {
        j = (j + 1) & mask;
        if (!sfTab[j].live()) break;
        const uint64_t k = sfHome(sfTab[j].tag);
        // the entry at j may move back to i unless its home lies cyclically in (i, j]
        const bool stays = (i <= j) ? (i < k && k <= j) : (i < k || k <= j);
        if (stays) continue;
        sfTab[i] = sfTab[j];
        std::copy(&sfBits[j * sfWords], &sfBits[(j + 1) * sfWords], &sfBits[i * sfWords]);
        i = j;
    }
    sfTab[i].numSharers = 0;
    sfTab[i].groups = 0;
    sfTab[i].tag = 0;
    std::fill(&sfBits[i * sfWords], &sfBits[(i + 1) * sfWords], 0);
    sfUsed--;
}

uint64_t NonInclusiveCache::sendInvalidates(Address lineAddr, uint64_t slot, InvType type, bool* reqWriteback, uint64_t cycle, uint32_t srcId) {
    SFEntry* e = &sfTab[slot];
    if (type == INVX && !e->isExclusive()) return cycle;   // only an exclusive holder is downgraded
    uint64_t maxCycle = cycle;   // sent in parallel
    for (uint32_t c = 0; c < children.size(); c++) {
        if (!sfHas(slot, c)) continue;
        InvReq ir = {lineAddr, type, reqWriteback, cycle, srcId};
        const uint64_t respCycle = children[c]->invalidate(ir) + childrenRTTs[c];
        maxCycle = MAX(respCycle, maxCycle);
        if (type == INV) sfClr(slot, c);
    }
    if (type == INV) e->numSharers = 0;
    e->exclusive = 0;
    return maxCycle;
}

/* ---- the split L3 (dGroups > 1) ---- */

/* Write a line into a group's array; its snoop-filter entry already names the group. The victim leaves the array, and the chip
 * if nothing else holds it. Erasing the victim's entry moves others: no slot number is held across this call. */
void NonInclusiveCache::splitFill(Address lineAddr, uint32_t group, bool dirty, uint64_t cycle, uint32_t srcId) {
    profFill.inc();
    if (dirty) profFillDirty.inc();
    const int32_t hit = dLookup(lineAddr, group);
    if (hit >= 0) { dTouch(hit); return; }
    const uint32_t first = group * numLines + dSet(lineAddr) * dWays;
    uint32_t victim = first;
    for (uint32_t id = first; id < first + dWays; id++) {   // a free way, else the least recently used
        if (dState[id] == I) { victim = id; break; }
        if (dStamp[id] < dStamp[victim]) victim = id;
    }
    if (dState[victim] != I) {
        profDataEvict.inc();
        const Address vAddr = dTag[victim];
        const int64_t v = sfFind(vAddr);
        assert(v >= 0 && (sfTab[v].groups >> group & 1));
        sfTab[v].groups &= ~(1u << group);
        if (!sfTab[v].live()) {   // the last holder: a dirty line is written back (not on the critical path), a clean one is dropped
            if (sfTab[v].mem == M) {
                profDataWB.inc();
                MESIState wbState = M;
                MemReq wb = {vAddr, PUTX, selfId, &wbState, cycle, &ccLock, wbState, srcId, 0 /*no flags*/};
                pimidParentAccess(parents[getParentId(vAddr)], wb);
            }
            sfErase(v);
        }
    }
    dTag[victim] = lineAddr;
    dState[victim] = E;   // valid; the line's state is the snoop filter's
    dTouch(victim);
}

/* access() for the split L3, under the lock and after the race check: returns the response cycle */
uint64_t NonInclusiveCache::splitAccess(MemReq& req) {
    const Address addr = req.lineAddr;
    const uint32_t c = req.childId, g = c / groupChildren, gBit = 1u << g;
    uint64_t respCycle = req.cycle + accLat;
    profSFLookup.inc();
    int64_t s = sfFind(addr);

    if (req.type == PUTS || req.type == PUTX) {
        if (s < 0 || !sfHas(s, c)) {   // the child's copy was invalidated while its eviction was on the way
            profRace.inc();
            *req.state = I;
            return respCycle;
        }
        SFEntry* e = &sfTab[s];
        profSFUpdate.inc();
        if (req.type == PUTX) { profPUTX.inc(); e->mem = M; } else { profPUTS.inc(); }
        if (req.type == PUTX && (req.flags & MemReq::PUTX_KEEPEXCL)) {
            assert(*req.state == M);
            *req.state = E;
        } else {
            sfClr(s, c);
            e->numSharers--;
            if (!e->numSharers) e->exclusive = 0;
            *req.state = I;
        }
        e->groups |= gBit;
        splitFill(addr, g, e->mem == M, respCycle, req.srcId);
        return respCycle;
    }

    if (req.flags & MemReq::PREFETCH) panic("[%s] prefetch request 0x%lx: a prefetch into a non-inclusive last-level cache is not modelled", name.c_str(), addr);
    profSFUpdate.inc();
    const bool mine = (s >= 0) && sfHas(s, c);
    bool peer = false, far = false;   // another child of this group holds it; a child or the array of another group does
    if (s >= 0) {
        for (uint32_t o = 0; o < children.size(); o++) if (o != c && sfHas(s, o)) { if (o / groupChildren == g) peer = true; else far = true; }
        if (sfTab[s].groups & ~gBit) far = true;
    }
    const bool here = (s >= 0) && (sfTab[s].groups & gBit);
    MESIState mem = (s >= 0) ? (MESIState)sfTab[s].mem : I;
    const bool write = (req.type == GETX);
    bool otherHit = false;   // counted in oHit: its answer's cycles go to oLat
    if (mem == I || (write && mem == S)) {   // not on chip, or held shared with respect to memory for a write
        const MESIState before = mem;
        const uint32_t p = getParentId(addr);
        MemReq mreq = {addr, req.type, selfId, &mem, respCycle, &ccLock, mem, req.srcId, req.flags};
        const uint64_t nextLevelResp = pimidParentAccess(parents[p], mreq);
        profGETNextLevelLat.inc(nextLevelResp - respCycle);
        profGETNetLat.inc(parentRTTs[p]);
        respCycle = nextLevelResp + parentRTTs[p];
        if (!write) profGETSMiss.inc(); else if (before == I) profGETXMissIM.inc(); else profGETXMissSM.inc();
    } else {
        if (write) profGETXHit.inc(); else profGETSHit.inc();
        if (here) profDataHit.inc();
        else if (peer || mine || !far) profPeerHit.inc();
        else { profOtherHit.inc(); if (mem != M) profOtherClean.inc(); otherHit = true; }
        if (write && far && (here || peer || mine)) profOtherInv.inc();
    }
    if (s < 0) s = (int64_t)sfAdd(addr, mem);
    SFEntry* e = &sfTab[s];
    e->mem = mem;
    // another group's line or copies: its answer takes otherLat more, whichever of its caches holds the line
    const uint64_t farCycle = req.cycle + accLat + otherLat;

    if (!write) {
        if (!e->numSharers && !(e->groups & ~gBit) && (mem == E || mem == M) && !(req.flags & MemReq::NOEXCL)) {
            e->exclusive = 1;   // the requester holds it alone, and a copy in its group's array moves to it
            sfSet(s, c);
            e->numSharers = 1;
            *req.state = E;
            if (here) { e->groups = 0; dDrop(dLookup(addr, g)); }
            return respCycle;
        }
        if (e->isExclusive() && !mine) {   // a child holds it exclusively: downgrade it, its dirty data comes back with the line
            bool wb = false;
            const uint64_t r = sendInvalidates(addr, s, INVX, &wb, respCycle, req.srcId);
            if (peer) respCycle = r;
            if (wb) e->mem = M;
        } else if (peer && !here) {   // a child of this group sends the line
            for (uint32_t o = g * groupChildren; o < children.size() && o < (g + 1) * groupChildren; o++) {
                if (o == c || !sfHas(s, o)) continue;
                bool fwb = false;
                InvReq fr = {addr, FWD, &fwb, respCycle, req.srcId};
                respCycle = children[o]->invalidate(fr) + childrenRTTs[o];
                break;
            }
        }
        if (far && !here && !peer && !mine) respCycle = MAX(respCycle, farCycle);
        if (otherHit) { profOtherLat.inc(respCycle - req.cycle); profOtherHitBy.inc(c); }
        if (!mine) { sfSet(s, c); e->numSharers++; }
        e->exclusive = 0;
        *req.state = S;
        if (peer) {   // a line shared within the group is copied into the group's array
            if (!here) profSharedCopy.inc();
            e->groups |= gBit;
            splitFill(addr, g, e->mem == M, respCycle, req.srcId);
        } else if (here) {
            dTouch(dLookup(addr, g));
        }
        return respCycle;
    }

    if (mine) {
        assert_msg(!e->isExclusive(), "[%s] spurious GETX, childId %u numSharers %u", name.c_str(), c, e->numSharers);
        sfClr(s, c);
        e->numSharers--;
    }
    uint64_t maxCycle = respCycle;   // every other copy is invalidated, in parallel
    for (uint32_t o = 0; o < children.size(); o++) {
        if (!sfHas(s, o)) continue;
        bool wb = false;
        InvReq ir = {addr, INV, &wb, respCycle, req.srcId};
        const uint64_t r = children[o]->invalidate(ir) + childrenRTTs[o];
        if (o / groupChildren == g) maxCycle = MAX(maxCycle, r);
        sfClr(s, o);
    }
    if (far) maxCycle = MAX(maxCycle, farCycle);
    if (otherHit) { profOtherLat.inc(maxCycle - req.cycle); profOtherHitBy.inc(c); }
    for (uint32_t k = 0; k < dGroups; k++) if (e->groups >> k & 1) dDrop(dLookup(addr, k));
    e->groups = 0;
    sfSet(s, c);
    e->numSharers = 1;
    e->exclusive = 1;
    e->mem = M;
    *req.state = M;
    return maxCycle;
}

/* ---- accesses ---- */

uint64_t NonInclusiveCache::access(MemReq& req) {
    assert((req.type == GETS) || (req.type == GETX) || (req.type == PUTS) || (req.type == PUTX));
    {   // the shared-cache residency marker, as Cache::access
        size_t p = name.rfind('_');
        const char* base = (p != g_string::npos && p + 2 < name.size()) ? name.c_str() + p + 1 : name.c_str();
        const bool shared = (base[0] == 'l') && (base[1] == '2' || base[1] == '3' || (base[1] == 'l' && base[2] == 'c'));
        if (shared && !t_pimidWarm) zinfo->pgres.sharedCache.touch(zinfo->numPhases);   // functional warming is not activity
    }
    // hand-over-hand locking, as the MESI controllers: release the child, then take this cache
    if (req.childLock) futex_unlock(req.childLock);
    futex_lock(&ccLock);

    uint64_t respCycle = req.cycle;
    const bool skipAccess = CheckForMESIRace(req.type /*may change*/, req.state, req.initialState);
    const Address addr = req.lineAddr;
    const uint32_t c = req.childId;
    assert(c < children.size());
    if (unlikely(skipAccess)) {
        profRace.inc();
    } else if (dGroups > 1) {
        respCycle = splitAccess(req);
    } else if (req.type == PUTS || req.type == PUTX) {
        respCycle += accLat;
        profSFLookup.inc();
        const int64_t s = sfFind(addr);
        if (s < 0 || !sfHas(s, c)) {
            // the child's copy was invalidated while its eviction was on the way: nothing to keep
            profRace.inc();
            *req.state = I;
        } else {
            SFEntry* e = &sfTab[s];
            profSFUpdate.inc();
            if (req.type == PUTX) { profPUTX.inc(); e->mem = M; } else { profPUTS.inc(); }
            if (req.type == PUTX && (req.flags & MemReq::PUTX_KEEPEXCL)) {
                assert(*req.state == M);
                *req.state = E;   // a pure write-back: the child keeps the line, clean
            } else {
                sfClr(s, c);
                e->numSharers--;
                if (!e->numSharers) e->exclusive = 0;
                *req.state = I;
            }
            // 2. the child's line, modified or unmodified, is written into this cache
            const MESIState st = (MESIState)e->mem;
            const bool last = (e->numSharers == 0);
            if (last) sfErase(s);   // the line now lives here alone, with its state
            dFill(addr, st, respCycle, req.srcId);
        }
    } else {   // GETS or GETX
        /* A prefetch into this cache alone (no requester taking the line) is not modelled: the children here are MESI
         * caches, which take the prefetch flag off before a request leaves them. */
        if (req.flags & MemReq::PREFETCH) panic("[%s] prefetch request 0x%lx: a prefetch into a non-inclusive last-level cache is not modelled", name.c_str(), addr);
        respCycle += accLat;
        profSFLookup.inc();
        profSFUpdate.inc();   // a GET always writes its entry (a holder added, exclusivity or the memory state changed)
        int64_t s = sfFind(addr);
        int32_t did = dLookup(addr);
        const bool mine = (s >= 0) && sfHas(s, c);
        const uint32_t others = (s >= 0) ? sfTab[s].numSharers - (mine ? 1 : 0) : 0;
        MESIState mem = (s >= 0) ? (MESIState)sfTab[s].mem : ((did >= 0) ? (MESIState)dState[did] : I);
        const bool fromMem = (req.type == GETS) ? (mem == I) : (mem == I || mem == S);
        if (fromMem) {
            // 1. not on chip, or held shared for a write: read it from memory; it fills the requester only
            const MESIState before = mem;
            MESIState ns = mem;
            const uint32_t p = getParentId(addr);
            MemReq mreq = {addr, req.type, selfId, &ns, respCycle, &ccLock, ns, req.srcId, req.flags};
            const uint64_t nextLevelResp = pimidParentAccess(parents[p], mreq);
            const uint32_t nextLevelLat = nextLevelResp - respCycle;
            const uint32_t netLat = parentRTTs[p];
            profGETNextLevelLat.inc(nextLevelLat);
            profGETNetLat.inc(netLat);
            respCycle = nextLevelResp + netLat;
            mem = ns;
            if (req.type == GETS) profGETSMiss.inc();
            else if (before == I) profGETXMissIM.inc();
            else profGETXMissSM.inc();
        } else {
            if (req.type == GETS) profGETSHit.inc(); else profGETXHit.inc();
            if (did >= 0) profDataHit.inc(); else profPeerHit.inc();
        }
        if (s < 0) s = (int64_t)sfAdd(addr, mem);   // no other slot number is held across this call
        SFEntry* e = &sfTab[s];
        e->mem = mem;

        if (req.type == GETS) {
            if (!e->numSharers && (mem == E || mem == M) && !(req.flags & MemReq::NOEXCL)) {
                // the requester holds it alone: exclusive, and a copy found here moves to it
                e->exclusive = 1;
                sfSet(s, c);
                e->numSharers = 1;
                *req.state = E;
                if (did >= 0) dDrop(did);
            } else {
                if (e->isExclusive() && !mine) {
                    // another child holds it exclusively: downgrade it (its dirty data, if any, comes back with the line)
                    bool wb = false;
                    respCycle = sendInvalidates(addr, s, INVX, &wb, respCycle, req.srcId);
                    if (wb) { mem = M; e->mem = M; }
                } else if (others && did < 0) {
                    // other children hold it shared and this cache has no copy: one of them sends the line
                    for (uint32_t o = 0; o < children.size(); o++) {
                        if (o == c || !sfHas(s, o)) continue;
                        bool fwb = false;
                        InvReq fr = {addr, FWD, &fwb, respCycle, req.srcId};
                        respCycle = children[o]->invalidate(fr) + childrenRTTs[o];
                        break;
                    }
                }
                if (!mine) { sfSet(s, c); e->numSharers++; }
                e->exclusive = 0;
                *req.state = S;
                if (others) {
                    // 3. a line shared across cores is copied into this cache
                    if (did < 0) profSharedCopy.inc();
                    dFill(addr, mem, respCycle, req.srcId);
                } else if (did >= 0) {
                    dState[did] = mem;   // a line held shared by its only reader (no exclusivity asked) keeps its copy
                    dTouch(did);
                }
            }
        } else {   // GETX
            if (mine) {
                assert_msg(!e->isExclusive(), "[%s] spurious GETX, childId %u numSharers %u", name.c_str(), c, e->numSharers);
                sfClr(s, c);
                e->numSharers--;
            }
            bool wb = false;
            respCycle = sendInvalidates(addr, s, INV, &wb, respCycle, req.srcId);   // every other copy
            sfSet(s, c);
            e->numSharers = 1;
            e->exclusive = 1;
            e->mem = M;
            *req.state = M;
            if (did >= 0) dDrop(did);   // a line to be written leaves this cache
        }
    }

    // relock the child before releasing this cache (hand-over-hand)
    if (req.childLock) futex_lock(req.childLock);
    futex_unlock(&ccLock);
    assert_msg(respCycle >= req.cycle, "[%s] resp < req? 0x%lx type %s, respCycle %ld reqCycle %ld",
               name.c_str(), req.lineAddr, AccessTypeName(req.type), respCycle, req.cycle);
    return respCycle;
}

uint64_t NonInclusiveCache::invalidate(const InvReq& req) {
    panic("[%s] invalidation 0x%lx %s from a parent: a last-level cache has none", name.c_str(), req.lineAddr, InvTypeName(req.type));
    return req.cycle;
}

/* The flush walk: the data array in line-id (set-major) order, then the lines only children hold that this level knows dirty,
 * in the same set-major order (set index, then address), so the walk does not depend on the snoop filter's layout. */
uint64_t NonInclusiveCache::flushDirtyLines(std::unordered_set<Address>& distinctDirty, std::vector<Address>* order) {
    futex_lock(&ccLock);
    uint64_t n = 0;
    for (uint32_t id = 0; dGroups > 1 && id < numLines * dGroups; id++) {   // split: the state is the snoop filter's
        if (dState[id] == I) continue;
        const int64_t s = sfFind(dTag[id]);
        if (sfTab[s].mem != M) continue;
        sfTab[s].mem = E;
        n++;
        if (distinctDirty.insert(dTag[id]).second && order) order->push_back(dTag[id]);
    }
    for (uint32_t id = 0; dGroups == 1 && id < numLines; id++) {
        if (dState[id] != M) continue;
        dState[id] = E;
        const int64_t s = sfFind(dTag[id]);
        if (s >= 0) sfTab[s].mem = E;   // a line here and in a child has one state
        n++;
        if (distinctDirty.insert(dTag[id]).second && order) order->push_back(dTag[id]);
    }
    std::vector<uint64_t> held;
    for (uint64_t s = 0; s < sfCap; s++) {
        if (sfTab[s].numSharers && sfTab[s].mem == M) held.push_back(s);
    }
    std::sort(held.begin(), held.end(), [&](uint64_t x, uint64_t y) {
        const Address ax = sfTab[x].tag, ay = sfTab[y].tag;
        return (dSet(ax) != dSet(ay)) ? (dSet(ax) < dSet(ay)) : (ax < ay);
    });
    for (uint64_t s : held) {
        sfTab[s].mem = E;
        n++;
        if (distinctDirty.insert(sfTab[s].tag).second && order) order->push_back(sfTab[s].tag);
    }
    futex_unlock(&ccLock);
    return n;
}

uint64_t NonInclusiveCache::writeAround(MemReq& up) {   // (1.14.27)
    MESIState st = M;
    const uint32_t p = getParentId(up.lineAddr);
    MemReq req = {up.lineAddr, PUTX, selfId, &st, up.cycle + accLat, &ccLock, M, up.srcId, 0 /*no flags*/};
    return parents[p]->writeAround(req) + parentRTTs[p];
}

bool NonInclusiveCache::flushLine(Address lineAddr, bool invalidate, uint64_t cycle, uint32_t srcId,
                                  bool* found, bool* modified, bool suppressWriteback) {
    futex_lock(&ccLock);
    const int32_t did = dLookup(lineAddr);
    const int64_t s = sfFind(lineAddr);
    const bool hit = (did >= 0) || (s >= 0 && sfTab[s].numSharers > 0);
    if (found) *found = hit;
    if (!hit) {
        if (modified) *modified = false;
        futex_unlock(&ccLock);
        return false;
    }
    bool dirty = (did >= 0 && dState[did] == M);
    if (invalidate) {
        if (s >= 0) {
            if (sfTab[s].mem == M) dirty = true;
            bool childWb = false;
            sendInvalidates(lineAddr, (uint64_t)s, INV, &childWb, cycle, srcId);
            if (childWb) dirty = true;
            sfErase((uint64_t)s);
        }
        if (did >= 0) dDrop((uint32_t)did);
    } else {
        if (did >= 0 && dState[did] == M) dState[did] = E;
        if (s >= 0) {
            if (sfTab[s].mem == M) {
                dirty = true;
                sfTab[s].mem = E;
            }
            for (uint32_t c = 0; c < children.size(); c++) {
                if (!sfHas((uint64_t)s, c)) continue;
                bool cDirty = false;
                children[c]->cleanLine(lineAddr, &cDirty);
                if (cDirty) dirty = true;
            }
        }
    }
    if (dirty && !suppressWriteback) {
        MESIState wbState = M;
        MemReq wb = {lineAddr, PUTX, selfId, &wbState, cycle, &ccLock, M, srcId, 0 /*no flags*/};
        pimidParentAccess(parents[getParentId(lineAddr)], wb);
    }
    if (modified) *modified = dirty;
    futex_unlock(&ccLock);
    return true;
}

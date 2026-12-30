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
 * If you use this software in your research, we request that you reference
 * the zsim paper ("ZSim: Fast and Accurate Microarchitectural Simulation of
 * Thousand-Core Systems", Sanchez and Kozyrakis, ISCA-40, June 2013) as the
 * source of the simulator in any publications that use this software, and that
 * you send us a citation of your work.
 *
 * zsim is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef OOO_CORE_H_
#define OOO_CORE_H_

#include <algorithm>
#include <atomic>
#include <queue>
#include <string>
#include "ltage.h"
#include "core.h"
#include "g_std/g_multimap.h"
#include "uop_line.h"
#include "memory_hierarchy.h"
#include "ooo_core_recorder.h"
#include "pad.h"
#include "isa_profile.h"

// Uncomment to enable stall stats
// #define OOO_STALL_STATS

class FilterCache;

/* 2-level branch predictor:
 *  - L1: Branch history shift registers (bshr): 2^NB entries, HB bits of history/entry, indexed by XOR'd PC
 *  - L2: Pattern history table (pht): 2^LB entries, 2-bit sat counters, indexed by XOR'd bshr contents
 *  NOTE: Assumes LB is in [NB, HB] range for XORing (e.g., HB = 18 and NB = 10, LB = 13 is OK)
 */
template<uint32_t NB, uint32_t HB, uint32_t LB>
class BranchPredictorPAg {
    private:
        uint32_t bhsr[1 << NB];
        uint8_t pht[1 << LB];

    public:
        /* PIMID 1.11.97 / 1.11.98: table
         * WRITES, one per update to each table, whole run (the cores rebase
         * them at roi_begin, like every activity count). */
        uint64_t histWrites = 0;   // level-1 history table (bhsr)
        uint64_t phtWrites = 0;    // level-2 2-bit counter table (pht)

        BranchPredictorPAg() {
            uint32_t numBhsrs = 1 << NB;
            uint32_t phtSize = 1 << LB;

            for (uint32_t i = 0; i < numBhsrs; i++) {
                bhsr[i] = 0;
            }
            for (uint32_t i = 0; i < phtSize; i++) {
                pht[i] = 1;  // weak non-taken
            }

            static_assert(LB <= HB, "Too many PHT entries");
            static_assert(LB >= NB, "Too few PHT entries (you'll need more XOR'ing)");
        }

        /* the region's cold start: the tables as built (the write counts are activity, rebased at roi_begin) */
        void coldReset() {
            for (uint32_t i = 0; i < (1u << NB); i++) bhsr[i] = 0;
            for (uint32_t i = 0; i < (1u << LB); i++) pht[i] = 1;
        }

        // Predicts and updates; returns false if mispredicted
        inline bool predict(Address branchPc, bool taken) {
            uint32_t bhsrMask = (1 << NB) - 1;
            uint32_t histMask = (1 << HB) - 1;
            uint32_t phtMask  = (1 << LB) - 1;

            // Predict
            // uint32_t bhsrIdx = ((uint32_t)( branchPc ^ (branchPc >> NB) ^ (branchPc >> 2*NB) )) & bhsrMask;
            uint32_t bhsrIdx = ((uint32_t)( branchPc >> 1)) & bhsrMask;
            uint32_t phtIdx = bhsr[bhsrIdx];

            // Shift-XOR-mask to fit in PHT
            phtIdx ^= (phtIdx & ~phtMask) >> (HB - LB); // take the [HB-1, LB] bits of bshr, XOR with [LB-1, ...] bits
            phtIdx &= phtMask;

            // If uncommented, behaves like a global history predictor
            // bhsrIdx = 0;
            // phtIdx = (bhsr[bhsrIdx] ^ ((uint32_t)branchPc)) & phtMask;

            bool pred = pht[phtIdx] > 1;

            // info("BP Pred: 0x%lx bshr[%d]=%x taken=%d pht=%d pred=%d", branchPc, bhsrIdx, phtIdx, taken, pht[phtIdx], pred);

            // Update
            /* PIMID 1.11.97: count the table WRITES McPAT prices
             * (its estimate was mispredicts + "10% of BR will flip internal
             * bits", mcpat core.cc). 1.11.98:
             * EVERY update is a write to each table -- McPAT prices the
             * history and counter tables as arrays with an energy per write
             * access, and the write enable is asserted on every update
             * whether or not the stored value changes (1.11.97 counted only
             * value-changing updates, which undercounted saturated counters
             * and repeating histories). Level 1 = the history table (bhsr),
             * level 2 = the 2-bit counter table (pht). The prediction and
             * the update are unchanged. */
            const uint8_t newPht = taken? (pred? 3 : (pht[phtIdx]+1)) : (pred? (pht[phtIdx]-1) : 0); //2-bit saturating counter
            const uint32_t newBhsr = ((bhsr[bhsrIdx] << 1) & histMask ) | (taken? 1: 0); //we apply phtMask here, dependence is further away
            phtWrites++;
            histWrites++;
            pht[phtIdx] = newPht;
            bhsr[bhsrIdx] = newBhsr;

            // info("BP Update: newPht=%d newBshr=%x", pht[phtIdx], bhsr[bhsrIdx]);
            return (taken == pred);
        }
};

/* Control-flow kinds fed through the branchPtr callback. Values 0/1 are the
 * classic conditional-branch direction (not-taken/taken); >= 2 are indirect
 * control-flow resolutions handled by IndirectPredictor (BTB + RAS).
 * PIMID 1.12.1: CF_DIR_JMP, a direct jmp, is fed so the
 * predictor-less in-order mode (branchPredictor none) can charge its decode
 * resteer; the OOO core and the PAg in-order core ignore it (default: break),
 * as they ignored the unfed jmp before. */
enum CtrlFlowKind : uint32_t {
    CF_COND_NT = 0, CF_COND_T = 1,
    CF_IND_JMP = 2,   /* jmp r/m   (FF /4,/5)             */
    CF_IND_CALL = 3,  /* call r/m  (FF /2,/3): BTB + push */
    CF_RET = 4,       /* ret       (C3/C2): RAS pop       */
    CF_DIR_CALL = 5,  /* call rel  (E8): RAS push only    */
    CF_DIR_JMP = 6    /* jmp rel   (E9/EB): decoder-computed target (1.12.1) */
};

/* Minimal indirect-branch predictor: a direct-mapped, PC-tagged BTB predicting
 * "same target as last time" for indirect jmp/call, plus a circular
 * return-address stack for call/ret pairs. Standard minimal structures:
 *  - BTB: 2^BTB_BITS entries (default 512), full-PC tag, single target.
 *  - RAS: RAS_SZ entries (default 16); push on call, pop+compare on ret;
 *    pop on empty and capacity wrap-around behave like real hardware
 *    (mispredict / silent overwrite of oldest).
 */
template<uint32_t BTB_BITS, uint32_t RAS_SZ>
class IndirectPredictor {
    private:
        struct BtbEntry { Address pc; Address target; };
        BtbEntry btb[1 << BTB_BITS];
        Address ras[RAS_SZ];
        uint32_t rasTop;
        uint32_t rasCount;

    public:
        IndirectPredictor() {
            for (uint32_t i = 0; i < (1u << BTB_BITS); i++) btb[i] = {0, 0};
            for (uint32_t i = 0; i < RAS_SZ; i++) ras[i] = 0;
            rasTop = 0; rasCount = 0;
        }
        void coldReset() {   // the region's cold start: as built
            for (uint32_t i = 0; i < (1u << BTB_BITS); i++) btb[i] = {0, 0};
            for (uint32_t i = 0; i < RAS_SZ; i++) ras[i] = 0;
            rasTop = 0; rasCount = 0;
        }

        /* Predict+update for an indirect jmp/call; returns true if the BTB had
         * this PC's actual target (correct prediction). */
        inline bool indirect(Address pc, Address target) {
            uint32_t idx = ((uint32_t)(pc >> 1)) & ((1u << BTB_BITS) - 1);
            bool hit = (btb[idx].pc == pc && btb[idx].target == target);
            btb[idx].pc = pc; btb[idx].target = target;
            return hit;
        }

        inline void push(Address retAddr) {
            ras[rasTop] = retAddr;
            rasTop = (rasTop + 1) % RAS_SZ;
            if (rasCount < RAS_SZ) rasCount++;
        }

        /* Pop+compare for ret; returns true if predicted correctly. */
        inline bool ret(Address target) {
            if (rasCount == 0) return false;  /* empty RAS -> mispredict */
            rasTop = (rasTop + RAS_SZ - 1) % RAS_SZ;
            rasCount--;
            return ras[rasTop] == target;
        }
};


template<uint32_t H, uint32_t WSZ>
class WindowStructure {
    private:
        // NOTE: Nehalem has POPCNT, but we want this to run reasonably fast on Core2's, so let's keep track of both count and mask.
        struct WinCycle {
            uint32_t occUnits;
            uint8_t count;
            inline void set(uint32_t o, uint8_t c) {occUnits = o; count = c;}
        };

        WinCycle* curWin;
        WinCycle* nextWin;
        typedef g_map<uint64_t, WinCycle> UBWin;
        typedef typename UBWin::iterator UBWinIterator;
        UBWin ubWin;
        uint32_t occupancy;  // elements scheduled in the future

        uint32_t curPos;

        uint32_t lastPort;
        uint32_t wsz = WSZ;   // entries in use (<= WSZ)

    public:
        void setSize(uint32_t n) { wsz = n; }
        uint32_t size() const { return wsz; }
        WindowStructure() {
            curWin = gm_calloc<WinCycle>(H);
            nextWin = gm_calloc<WinCycle>(H);
            curPos = 0;
            occupancy = 0;
        }

        /* (1.14.20) The cold start's empty window: no micro-op is scheduled in any cycle, as built. The clock is the
         * caller's and does not move. */
        void clear() {
            for (uint32_t i = 0; i < H; i++) { curWin[i].set(0, 0); nextWin[i].set(0, 0); }
            ubWin.clear();
            occupancy = 0;
            curPos = 0;
        }
        uint32_t occupied() const { return occupancy; }   // (1.14.20) micro-ops scheduled in the cycles still ahead


        void schedule(uint64_t& curCycle, uint64_t& schedCycle, uint32_t portMask, uint32_t extraSlots = 0) {
            if (!extraSlots) {
                scheduleInternal<true, false>(curCycle, schedCycle, portMask);
            } else {
                scheduleInternal<true, true>(curCycle, schedCycle, portMask);
                uint64_t extraSlotCycle = schedCycle+1;
                uint32_t extraSlotPortMask = 1u << lastPort;
                // This is not entirely accurate, as an instruction may have been scheduled already
                // on this port and we'll have a non-contiguous allocation. In practice, this is rare.
                for (uint32_t i = 0; i < extraSlots; i++) {
                    scheduleInternal<false, false>(curCycle, extraSlotCycle, extraSlotPortMask);
                    // info("extra slot %d allocated on cycle %ld", i, extraSlotCycle);
                    extraSlotCycle++;
                }
            }
            assert(occupancy <= wsz);
        }

        inline void advancePos(uint64_t& curCycle) {
            occupancy -= curWin[curPos].count;
            curWin[curPos].set(0, 0);
            curPos++;
            curCycle++;

            if (curPos == H) {  // rebase
                // info("[%ld] Rebasing, curCycle=%ld", curCycle/H, curCycle);
                std::swap(curWin, nextWin);
                curPos = 0;
                uint64_t nextWinHorizon = curCycle + 2*H;  // first cycle out of range

                if (!ubWin.empty()) {
                    UBWinIterator it = ubWin.begin();
                    while (it != ubWin.end() && it->first < nextWinHorizon) {
                        uint32_t nextWinPos = it->first - H - curCycle;
                        assert_msg(nextWinPos < H, "WindowStructure: ubWin elem exceeds limit cycle=%ld curCycle=%ld nextWinPos=%d", it->first, curCycle, nextWinPos);
                        nextWin[nextWinPos] = it->second;
                        // info("Moved %d events from unbounded window, cycle %ld (%d cycles away)", it->second, it->first, it->first - curCycle);
                        it++;
                    }
                    ubWin.erase(ubWin.begin(), it);
                }
            }
        }

        void longAdvance(uint64_t& curCycle, uint64_t targetCycle) {
            assert(curCycle <= targetCycle);

            // Drain IW
            while (occupancy && curCycle < targetCycle) {
                advancePos(curCycle);
            }

            if (occupancy) {
                // info("advance: window not drained at %ld, %d uops left", curCycle, occupancy);
                assert(curCycle == targetCycle);
            } else {
                // info("advance: window drained at %ld, jumping to %ld", curCycle, targetCycle);
                assert(curCycle <= targetCycle);
                curCycle = targetCycle;  // with zero occupancy, we can just jump to it
            }
        }

        /* (1.14.59) the clock moves by d and everything scheduled with it: the window's places count from the clock, only the far ones are kept by cycle */
        void shift(uint64_t& curCycle, uint64_t d) {
            curCycle += d;
            if (!ubWin.empty()) { UBWin m; for (UBWinIterator it = ubWin.begin(); it != ubWin.end(); ++it) m[it->first + d] = it->second; ubWin.swap(m); }
        }

        // Poisons a range of cycles; used by the LSU to apply backpressure to the IW
        void poisonRange(uint64_t curCycle, uint64_t targetCycle, uint32_t portMask) {
            uint64_t startCycle = curCycle;  // curCycle should not be modified...
            uint64_t poisonCycle = curCycle;
            while (poisonCycle < targetCycle) {
                scheduleInternal<false, false>(curCycle, poisonCycle, portMask);
            }
            // info("Poisoned port mask %x from %ld to %ld (tgt %ld)", portMask, curCycle, poisonCycle, targetCycle);
            assert(startCycle == curCycle);
        }

    private:
        template <bool touchOccupancy, bool recordPort>
        void scheduleInternal(uint64_t& curCycle, uint64_t& schedCycle, uint32_t portMask) {
            // If the window is full, advance curPos until it's not
            while (touchOccupancy && occupancy >= wsz) {
                advancePos(curCycle);
            }

            uint32_t delay = (schedCycle > curCycle)? (schedCycle - curCycle) : 0;

            // Schedule, progressively increasing delay if we cannot find a slot
            uint32_t curWinPos = curPos + delay;
            while (curWinPos < H) {
                if (trySchedule<touchOccupancy, recordPort>(curWin[curWinPos], portMask)) {
                    schedCycle = curCycle + (curWinPos - curPos);
                    break;
                } else {
                    curWinPos++;
                }
            }
            if (curWinPos >= H) {
                uint32_t nextWinPos = curWinPos - H;
                while (nextWinPos < H) {
                    if (trySchedule<touchOccupancy, recordPort>(nextWin[nextWinPos], portMask)) {
                        schedCycle = curCycle + (nextWinPos + H - curPos);
                        break;
                    } else {
                        nextWinPos++;
                    }
                }
                if (nextWinPos >= H) {
                    schedCycle = curCycle + (nextWinPos + H - curPos);
                    UBWinIterator it = ubWin.lower_bound(schedCycle);
                    while (true) {
                        if (it == ubWin.end()) {
                            WinCycle wc = {0, 0};
                            bool success = trySchedule<touchOccupancy, recordPort>(wc, portMask);
                            assert(success);
                            ubWin.insert(std::pair<uint64_t, WinCycle>(schedCycle, wc));
                        } else if (it->first != schedCycle) {
                            WinCycle wc = {0, 0};
                            bool success = trySchedule<touchOccupancy, recordPort>(wc, portMask);
                            assert(success);
                            ubWin.insert(it /*hint, makes insert faster*/, std::pair<uint64_t, WinCycle>(schedCycle, wc));
                        } else {
                            if (!trySchedule<touchOccupancy, recordPort>(it->second, portMask)) {
                                // Try next cycle
                                it++;
                                schedCycle++;
                                continue;
                            }  // else scheduled correctly
                        }
                        break;
                    }
                    // info("Scheduled event in unbounded window, cycle %ld", schedCycle);
                }
            }
            if (touchOccupancy) occupancy++;
        }

        template <bool touchOccupancy, bool recordPort>
        inline uint32_t trySchedule(WinCycle& wc, uint32_t portMask) {
            static_assert(!(recordPort && !touchOccupancy), "Can't have recordPort and !touchOccupancy");
            if (touchOccupancy) {
                uint32_t availMask = (~wc.occUnits) & portMask;
                if (availMask) {
                    // info("PRE: occUnits=%x portMask=%x availMask=%x", wc.occUnits, portMask, availMask);
                    uint32_t firstAvail = __builtin_ffs(availMask) - 1;
                    // NOTE: This is not fair across ports. I tried round-robin scheduling, and there is no measurable difference
                    // (in our case, fairness comes from following program order)
                    if (recordPort) lastPort = firstAvail;
                    wc.occUnits |= 1 << firstAvail;
                    wc.count++;
                    // info("POST: occUnits=%x count=%x firstAvail=%d", wc.occUnits, wc.count, firstAvail);
                }
                return availMask;
            } else {
                // This is a shadow req, port has only 1 bit set
                uint32_t availMask = (~wc.occUnits) & portMask;
                wc.occUnits |= portMask;  // or anyway, no conditionals
                return availMask;
            }
        }
};

template<uint32_t SZ, uint32_t W>
class ReorderBuffer {
    private:
        uint64_t buf[SZ];
        uint64_t curRetireCycle;
        uint32_t curCycleRetires;
        uint32_t idx;
        uint32_t sz;   // entries in use (<= SZ)

    public:
        void setSize(uint32_t n) { sz = n; idx = 0; for (uint32_t i = 0; i < SZ; i++) buf[i] = 0; }
        ReorderBuffer() {
            sz = SZ;
            for (uint32_t i = 0; i < SZ; i++) buf[i] = 0;
            idx = 0;
            curRetireCycle = 0;
            curCycleRetires = 1;
        }

        inline uint64_t minAllocCycle() {
            return buf[idx];
        }
        inline uint32_t size() const { return sz; }

        /* (1.14.20) The retirement cycle of the entry allocated last. Entries retire in order, so every earlier
         * entry has retired by then (a fence waits for it). */
        inline uint64_t lastRetireCycle() const { return curRetireCycle; }

        /* (1.14.20) No entry is freed before cycle c: the next allocation of any slot waits for c (a store fence:
         * a later store takes a store-queue entry only after the fence). */
        inline void holdUntil(uint64_t c) {
            for (uint32_t i = 0; i < sz; i++) if (buf[i] < c) buf[i] = c;
        }

        /* (1.14.20) The cold start's empty buffer: no entry holds a retirement and the retire cursor is as built.
         * entriesAfter / latest report what it held (the entries retiring after a cycle, the latest retirement). */
        void clear() {
            for (uint32_t i = 0; i < SZ; i++) buf[i] = 0;
            idx = 0;
            curRetireCycle = 0;
            curCycleRetires = 1;
        }
        uint32_t entriesAfter(uint64_t now) const { uint32_t n = 0; for (uint32_t i = 0; i < sz; i++) if (buf[i] > now) n++; return n; }
        void shift(uint64_t now, uint64_t d) { for (uint32_t i = 0; i < sz; i++) if (buf[i] > now) buf[i] += d; if (curRetireCycle > now) curRetireCycle += d; }   // (1.14.59)
        uint64_t latest() const { uint64_t m = curRetireCycle; for (uint32_t i = 0; i < sz; i++) if (buf[i] > m) m = buf[i]; return m; }

        inline void markRetire(uint64_t minRetireCycle) {
            if (minRetireCycle <= curRetireCycle) {  // retire with bundle
                if (curCycleRetires == W) {
                    curRetireCycle++;
                    curCycleRetires = 0;
                } else {
                    curCycleRetires++;
                }

                /* No branches version (careful, width should be power of 2...)
                 * curRetireCycle += curCycleRetires/W;
                 * curCycleRetires = (curCycleRetires + 1) % W;
                 *  NOTE: After profiling, version with branch seems faster
                 */
            } else {  // advance
                curRetireCycle = minRetireCycle;
                curCycleRetires = 1;
            }

            buf[idx++] = curRetireCycle;
            if (idx == sz) idx = 0;
        }
};

// Similar to ReorderBuffer, but must have in-order allocations and retires (--> faster)
template<uint32_t SZ>
class CycleQueue {
    private:
        uint64_t buf[SZ];
        uint32_t idx;
        uint32_t sz;   // entries in use (<= SZ)

    public:
        void setSize(uint32_t n) { sz = n; idx = 0; for (uint32_t i = 0; i < SZ; i++) buf[i] = 0; }
        CycleQueue() {
            sz = SZ;
            for (uint32_t i = 0; i < SZ; i++) buf[i] = 0;
            idx = 0;
        }

        inline uint64_t minAllocCycle() {
            return buf[idx];
        }
        uint64_t allocCycleAhead(uint32_t k) const { return buf[(idx + k) % sz]; }   // (1.14.27): with k entries already taken and not yet left
        uint32_t size() const { return sz; }

        /* (1.14.20) The cold start's empty queue (see ReorderBuffer::clear) */
        void clear() { for (uint32_t i = 0; i < SZ; i++) buf[i] = 0; idx = 0; }
        uint32_t entriesAfter(uint64_t now) const { uint32_t n = 0; for (uint32_t i = 0; i < sz; i++) if (buf[i] > now) n++; return n; }
        void shift(uint64_t now, uint64_t d) { for (uint32_t i = 0; i < sz; i++) if (buf[i] > now) buf[i] += d; }   // (1.14.59)
        uint64_t latest() const { uint64_t m = 0; for (uint32_t i = 0; i < sz; i++) if (buf[i] > m) m = buf[i]; return m; }

        inline void markLeave(uint64_t leaveCycle) {
            //assert(buf[idx] <= leaveCycle);
            buf[idx++] = leaveCycle;
            if (idx == sz) idx = 0;
        }
};

struct BblInfo;

/* (1.14.27) Streaming (non-temporal) stores of a host core (system.hosts[].nt_stores: model). Intel 64 and IA-32
 * Architectures Software Developer's Manual, volume 1, 10.4.6.2, and volume 3, 11.3.1: the stores of one line gather in a
 * write-combining buffer -- one of the L1D's fill buffers -- and go to memory without the line being read; a buffer that
 * holds a whole line leaves at once, another one when its buffer is needed, when the core touches the line otherwise, or at
 * a fence or a locked instruction. Cached copies of the line are dropped. The buffer is free again once the memory
 * controller has accepted the write, and a fence waits for that. */
struct NtStores {
    struct Buf { Address line; uint64_t mask; uint64_t start; uint64_t last; };
    Buf open[64];
    uint32_t openN = 0;
    uint8_t code[256];          // of the block's recorded stores: 0, or 0x80 | 0x10 (the instruction has more) | log2 of the bytes
    uint64_t lastDone = 0;      // every streaming write sent so far has been accepted by then
    CycleQueue<64> own;         // the buffers of a core whose record gives no L1D fill buffers
    uint64_t nStores = 0, nFull = 0, nPartial = 0, nDropped = 0, nPartialWhy[3] = {0, 0, 0};   // why a partial line left: room, a fence or lock, touched
    NtStores() { memset(code, 0, sizeof(code)); own.setSize(10); }
};
void pimidDumpNtStoreSummary();
struct StoreSkip;   // (1.14.27): store_skip.h
/* (1.14.27) Software prefetches of a host core (system.hosts[].sw_prefetch: model): a load that retires at once. It takes a load port, a
 * load-queue entry while it is dispatched and, when its line is not in the L1D, a fill buffer until the line arrives. A later access to
 * the line waits for the rest of the way. */
struct SwPrefetch {
    struct Ent { Address line; uint64_t resp, iss; uint32_t tag; };
    Address addr[256];          // of the block's prefetches; -1: not mapped, or an operand that is not followed
    uint32_t n = 0, idx = 0;
    Ent fly[64];                // prefetched lines no access has used yet
    uint32_t flyN = 0, seq = 0;
    uint64_t nExec = 0, nNoAddr = 0, nHere = 0, nMiss = 0, nUsed = 0, nLate = 0, nEvicted = 0;
};
void pimidDumpSwPrefetchSummary();

/* (1.14.20) The ooo table as this translation unit's core code reads it (the debug check compares it with the
 * decoder's). */
const isaprofile::Model& oooCoreProfile();

class OOOCore : public Core {
    private:
        /* 1.11.47 (FIX-PRE-FLEET L203): per-core FPU capability, the E23
         * pattern. OOOCore and NullCore were the two selectable PE types the
         * 1.11.11 soft-float charge never reached -- an FPU-less OOO element
         * silently kept hardware-float timing. */
        bool coreHasFpu_ = true;
        uint32_t coreFpEmulCycles_ = 0;
    public:
        void setFpuCapability(bool hasFpu, uint32_t emulCycles) {
            coreHasFpu_ = hasFpu; coreFpEmulCycles_ = emulCycles;
        }

    private:
        FilterCache* l1i;
        FilterCache* l1d;

        uint64_t phaseEndCycle; //next stopping point

        uint64_t curCycle; //this model is issue-centric; curCycle refers to the current issue cycle
        uint64_t regScoreboard[MAX_REGISTERS]; //contains timestamp of next issue cycles where each reg can be sourced
        /* (1.14.16) Profile class of each register's last producer: the
         * accumulator late-forwarding path applies only when that producer
         * is a class with a documented accumulate latency (acc > 0). */
        uint8_t regProducerClass[MAX_REGISTERS];

        BblInfo* prevBbl;

        /* (1.14.20) The region's cold start asked for an empty pipeline (coldReset): the core's own thread empties it at
         * the start of its next block (drainPipeline), so no other thread writes the pipeline's structures. */
        std::atomic<bool> drainPending_{false};
        void drainPipeline();
        void uopStart();

        //Record load and store addresses
        Address loadAddrs[256];
        Address storeAddrs[256];
        uint32_t loads;
        uint32_t stores;
        /* System mode (the plugin under qemu-system; never set in user mode). A TLB miss the plugin noted for an access
         * of the current block, by kind ([0] loads, [1] stores, [2] software prefetches) and position: the access starts tlbLat cycles late; a
         * page walk (tlbIsWalk) waits for one of tlbWalkers page walkers and reads its leaf page-table entry's line
         * (tlbPte, a guest-physical address; 0 = not read) through the cache hierarchy. */
        uint32_t tlbLat[3][256];
        uint64_t tlbPte[3][256];
        uint8_t tlbIsWalk[3][256];
        uint32_t tlbNotes;             // notes in the current block
        uint32_t tlbWalkers;           // page walks in flight at most (0 = no limit)
        uint64_t tlbWalkerFree[8];
        uint64_t tlbMissStart(uint32_t kind, uint32_t i, uint64_t t);
        uint64_t repLineAccess(Address a, uint64_t dc, bool store);
        uint64_t ntStore(Address a, uint8_t code, uint64_t dc);   // (1.14.27): see NtStores
        uint64_t skipStore(Address a, uint8_t code, uint64_t cycle);   // (1.14.27): an ordinary store under store_read_skip; as l1d->store
        uint64_t skipLoad(Address a, uint64_t cycle, uint64_t resp);   // (1.14.27): a load may need a claimed line's bytes
        uint64_t skipLate(uint64_t line, uint64_t cycle, uint32_t why);
        inline uint64_t storeL1(Address a, uint32_t i, uint64_t cycle);
        inline uint64_t loadL1(Address a, uint64_t cycle);
        void ntClose(uint32_t b, uint64_t cycle, uint32_t why);   // why a partial line leaves: 0 room, 1 fence or lock, 2 touched
        void ntDrain(uint64_t cycle) { while (nt->openN) ntClose(0, cycle, 1); }
        inline void ntTouch(Address a, uint64_t cycle);
        void swPrefetch(Address a, uint64_t cycle);              // (1.14.27): see SwPrefetch
        uint64_t swPfUse(Address a, uint64_t cycle, uint64_t resp, bool missed, bool load);
        /* System mode: the line accesses of a REP string (drained after the decoded uops) each hold a load- or
         * store-queue entry and a ROB entry until the line arrives; at most repFillsMax of their line fills are in flight,
         * and a missing line arrives at most repPace cycles after the previous one (repCursor). repFillsMax 0: they hold
         * nothing (user mode). repThrottleMark: their records in the DRAM replay are marked (DramEpochReplay REP throttle). */
        uint32_t repFillsMax;
        CycleQueue<64> repFills;
        uint32_t repPace;
        uint64_t repCursor;
        bool repThrottleMark;
        /* (1.14.71) user mode: the same without the pacing: a line that is fetched holds one of the L1D's fill buffers, as any other
         * access's does. false: they hold nothing, as before. */
        bool repHeld;
        inline uint64_t repHeldAccess(Address a, uint32_t i, uint64_t dc, bool store, uop_line::Recorder* ue);

        uint64_t lastStoreCommitCycle;
        uint64_t lastStoreAddrCommitCycle; //tracks last store addr uop, all loads queue behind it

        //LSU queues are modeled like the ROB. Surprising? Entries are grabbed in dataflow order,
        //and for ordering purposes should leave in program order. In reality they are associative
        //buffers, but we split the associative component from the limited-size modeling.
        //NOTE: We do not model the 10-entry fill buffer here; the weave model should take care
        //to not overlap more than 10 misses.
        ReorderBuffer<256, 4> loadQueue;    // 32 entries unless the core is sized otherwise (Sizes)
        ReorderBuffer<256, 4> storeQueue;   // 32 entries unless the core is sized otherwise (Sizes)
        /* the L1D fill buffers: a load or store that sends a line request to the next level holds one until the line
         * arrives; with none configured (0) the core overlaps as many misses as its other queues allow */
        CycleQueue<64> fillBuffers;
        uint32_t fillBufferN;
        uint32_t lqEntries_ = 0, sqEntries_ = 0;   // (1.12.189): the load / store queue sizes (memMissCapacity)
        bool storesDrainAfterRetire;   // a store leaves the ROB at commit and the line is written from the store queue

        uint32_t curCycleRFReads; //for RF read stalls
        uint32_t curCycleIssuedUops; //for uop issue limits

        //This would be something like the Atom... (but careful, the iw probably does not allow 2-wide when configured with 1 slot)
        //WindowStructure<1024, 1 /*size*/, 2 /*width*/> insWindow; //this would be something like an Atom, except all the instruction pairing business...

        //Nehalem
        WindowStructure<1024, 255 /*size, at most*/> insWindow;   // 36 entries unless the core is sized otherwise (Sizes) //NOTE: IW width is implicitly determined by the decoder, which sets the port masks according to uop type
        ReorderBuffer<512, 4> rob;   // 128 entries unless the core is sized otherwise (Sizes)

        // Agner's guide says it's a 2-level pred and BHSR is 18 bits, so this is the config that makes sense;
        // in practice, this is probably closer to the Pentium M's branch predictor, (see Uzelac and Milenkovic,
        // ISPASS 2009), which get the 18 bits of history through a hybrid predictor (2-level + bimodal + loop)
        // where a few of the 2-level history bits are in the tag.
        // Since this is close enough, we'll leave it as is for now. Feel free to reverse-engineer the real thing...
        // UPDATE: Now pht index is XOR-folded BSHR. This has 6656 bytes total -- not negligible, but not ridiculous.
        BranchPredictorPAg<11, 18, 14> branchPred;
        LTage* ltage = nullptr;   // (1.14.27) branchPredictor = "ltage": it predicts in place of branchPred, whose write counts it keeps
        inline bool predictCond(Address pc, bool taken) {
            return likely(!ltage) ? branchPred.predict(pc, taken) : ltage->predict(pc, taken, branchPred.histWrites, branchPred.phtWrites);
        }

        /* PIMID 1.11.97: wrong-path fetch depth derived from the
         * core record (params/core/default.yaml, ooo.*), emitted by PIMID as
         * the required zsim keys mispredPenalty / fetchBytesPerCycle:
         * wrongPathBytes = mispredict penalty (cycles) x fetch width (bytes
         * per cycle); the line count is ceil(wrongPathBytes / lineSize). It
         * replaces the literal 5*64/lineSize (5 lines at 64 B, equal at the
         * record defaults 17 x 16 B). fetchBytesPerCycle also replaces the
         * FETCH_BYTES_PER_CYCLE throughput step of that loop. */
        uint32_t fetchBytesPerCycle;
        uint32_t wrongPathBytes;
        /* 1.12.0: the same penalty is the
         * TOTAL cost of a mispredict counted from the branch's resolution.
         * The fetch restart is placed redirectGap = penalty - R cycles after
         * resolution, R = the 9-cycle refill the stage model charges after
         * any restart (REDIRECT_REFILL_CYCLES, ooo_core.cpp): 17 - 9 = 8 at
         * the record default. The ctor refuses a penalty below R. */
        uint32_t redirectGap;
        struct MissRef { const void* inst = nullptr; uint64_t seq = 0, done = 0, work = 0; };   // done: its value's cycle; work: the latencies of the uops on the way since
        MissRef* regMiss = nullptr;   // (1.14.27) load_order: dependence: per register the miss its value came from last; nullptr otherwise
        uop_line::Recorder* urec = nullptr;   // the one timeline: the micro-ops as they were run (uop_line.h); nullptr: not kept
        SwPrefetch* swpf = nullptr;   // (1.14.27): nullptr unless the core models software prefetches
        StoreSkip* sk = nullptr;   // (1.14.27): nullptr unless the core's stores may skip their line's read
        NtStores* nt = nullptr;   // (1.14.27): nullptr unless the core models streaming stores

    public:
        /* system mode: the guest-physical address of a wrong-path fetch. The branch targets the plugin feeds are
         * guest-virtual (the block's own fetch uses the guest-physical address found at translation), so under
         * qemu-system the plugin sets this; null (user mode, the trace driver): the address is fetched as it is.
         * false: the target has no translation, and the wrong path stops there (its fetch would miss the TLB and be
         * squashed before it reached memory). */
        static bool (*wrongPathXlate)(Address vaddr, Address* paddr);

    private:
        Address branchPc;  //0 if last bbl was not a conditional branch
        bool branchTaken;
        Address branchTakenNpc;
        Address branchNotTakenNpc;

        uint64_t decodeCycle;
        CycleQueue<28> uopQueue;  // models issue queue

        /* 1.9.33: `branches` added. The OOO core ran a predictor but only ever
         * counted its MISSES, so no total branch count existed and the power
         * model was left inferring one from the basic-block count. That proxy
         * assumes a BBL is a multi-instruction block ending in a control
         * transfer; on this QEMU-fed decode path a BBL averages ~1.09
         * instructions, so the proxy reported nearly every instruction as a
         * branch. The predictor already knows when it is looking at a branch --
         * count it. The in-order core has reported this all along. */
        uint64_t instrs, uops, bbls, approxInstrs, branches, mispredBranches;

        // QEMU-decoded OOO path instrumentation (option B). decodedBbls counts
        // BBLs that ran the real dataflow pipeline (decoded DynUops present);
        // syntheticBbls counts the 1-CPI fallback. memMismatch* count decoded
        // vs runtime load/store count divergences handled by the tolerant
        // drain. These prove the OOO improvement is decode-driven, not constant.
        uint64_t decodedBbls = 0, syntheticBbls = 0;
        /* 1.9.33: instructions attributable to SYNTHETIC timing-injection BBLs.
         *
         * The plugin charges coherence flush, kernel-launch and barrier latency
         * by manufacturing a BblInfo whose `instrs` field carries a CYCLE COUNT
         * (createSimpleBblInfo(cycles, ...)), because the 1-CPI fallback advances
         * curCycle by bblInstrs. Those cycles then land in `instrs` and are
         * indistinguishable from executed instructions.
         *
         * It is not a rounding error. In a co-simulation ROI the host executes
         * NO real code -- it prepared its data before roi_begin and then waits
         * for the device -- so all 32 of its ROI BBLs were synthetic and its
         * reported instrs of 781,398 was entirely injected cycles, about 24,400
         * per charge. The power model consumed that as an instruction count.
         *
         * Tracked separately rather than removed from `instrs`, because `instrs`
         * also feeds the reported IPC and the cycle-based gates; changing its
         * meaning would move published numbers.
         *
         * 1.11.57 (latent F014): THIS COUNTER IS DEAD, AND THE SENTENCE THAT
         * USED TO CLOSE THE PARAGRAPH -- "the power path subtracts this to
         * recover the real count" -- NAMED A DIFFERENT COUNTER. 1.11.16
         * removed the stat that exported this member (it inferred synthetic
         * blocks from oooBbl == 0, which also misclassified real >1024-insn
         * fallback TBs) and moved the job to the flag-based Core::mixSyn,
         * which counts BblInfo::synth and is emitted for every core type by
         * Core::mixInitStats. So what the power path subtracts is mixSyn;
         * this member is incremented at retire, rebased at roi_begin, and
         * read by nothing. It is kept only because the OOO retire path uses
         * it as a local running total in the same expression that advances
         * the 1-CPI fallback -- deleting it would be a behavioural edit to
         * the retire path for a documentation defect. What is corrected is
         * the claim: no consumer reads this. */
        uint64_t syntheticInstrs = 0;
        uint64_t roiBaseSyntheticInstrs = 0;
        uint64_t memMismatchLoads = 0, memMismatchStores = 0;
        // Expected rep-string (movs/stos) accesses drained through the
        // block-copy cost model (DynBbl.repInstrs > 0) -- NOT divergences.
        uint64_t repDrainedLoads = 0, repDrainedStores = 0;

        // Indirect control-flow prediction (BTB 512 entries + RAS 16 entries).
        // Fed by the plugin with resolved targets (kind codes >= 2 through the
        // branchPtr callback); a wrong target sets indirMispredPending, consumed
        // in bbl() as the same front-end redirect a conditional mispredict pays
        // (1.12.0, #50 (b): fetchCycle = lastCommitCycle + redirectGap, a
        // resolution-bound redirect whose total cost is the core record's
        // penalty; wrong-path ifetches NOT simulated for indirects). An
        // indirect call's last uop is its return-address push store, so its
        // redirect counts from that store's completion, not its branch uop's.
        // Gated by PIMID_OOO_NOBRANCH like all branch modeling.
        IndirectPredictor<9, 16> indirPred;
        bool indirMispredPending = false;
        uint64_t indirBranches = 0, indirMispreds = 0;
        uint64_t rasReturns = 0, rasMispreds = 0;
        bool oooDebug = false;       // PIMID_OOO_DEBUG=1 -> per-BBL uop trace
        uint32_t oooDebugBbls = 0;

        // ROI baselines: snapshot at roi_begin so reported cycles/instrs reflect
        // ONLY the region of interest. roiBaseCycle snapshots the unhalted-cycle
        // metric (cRec.getUnhaltedCycles(curCycle)). 0 until roi_begin fires.
        uint64_t roiBaseInstrs = 0;
        uint64_t roiBaseCycle  = 0;
        /* 1.9.33: the ACTIVITY counters need the same ROI baseline that instrs
         * and cycles already had. Before this they were reported as raw
         * whole-run totals while instrs was reported ROI-windowed, so any ratio
         * taken between them divided a region-of-interest numerator by a
         * whole-run denominator. That is what made the measured instruction mix
         * nonsensical -- on one co-simulation dump, instrs 52,093 against bbls
         * 649,332 and uops 4,247,062, implying more basic blocks than
         * instructions. Same base, same window, or the ratio means nothing. */
        uint64_t roiBaseUops     = 0;
        uint64_t roiBaseCCycles  = 0;  // 1.11.9
        uint64_t roiBaseBbls     = 0;
        /* PIMID (1.12.71): instruction-cache reads at the fetch width
         * (fetchBytesPerCycle): the aligned chunks each fetched basic block
         * spans, plus every chunk of a wrong-path line. Counting only: the
         * cache is still accessed, and its latency charged, once per line. */
        uint64_t ifetchChunks = 0;
        uint64_t roiBaseIfetchChunks = 0;
        uint64_t roiBaseBranches = 0;
        uint64_t roiBaseMispred  = 0;
        uint64_t roiBaseIndir    = 0;   // 1.11.93 (F6): see in_order_core.h
        uint64_t roiBaseRas      = 0;
        uint64_t roiBaseBpHist   = 0;   // 1.11.97: predictor table writes
        uint64_t roiBaseBpPht    = 0;

#ifdef OOO_STALL_STATS
        Counter profFetchStalls, profDecodeStalls, profIssueStalls;
#endif

        // Load-store forwarding
        // Just a direct-mapped array of last store cycles to 4B-wide blocks
        // (i.e., indexed by (addr >> 2) & (FWD_ENTRIES-1))
        struct FwdEntry {
            Address addr;
            uint64_t storeCycle;
            void set(Address a, uint64_t c) {addr = a; storeCycle = c;}
        };

        #define FWD_ENTRIES 32  // 2 lines, 16 4B entries/line
        FwdEntry fwdArray[FWD_ENTRIES];

        OOOCoreRecorder cRec;

    public:
        /* 1.11.97: _mispredPenalty / _fetchBytesPerCycle = the core record's
         * ooo.mispredict_penalty_cycles / ooo.fetch_width_bytes (zsim keys
         * mispredPenalty / fetchBytesPerCycle, required; no default here).
         * 1.12.0 (#50 (b)): _mispredPenalty is also the TOTAL mispredict
         * redirect cost (redirectGap); a value below the 9-cycle stage refill
         * is refused. */
        /* The out-of-order window of the core (zsim keys robEntries, loadQueueEntries, storeQueueEntries, windowEntries,
         * fillBuffers, storeBuffer): the defaults are the Westmere-class core this model began with (128 / 32 / 32 / 36,
         * no fill-buffer limit, a store held in the ROB until its line is written); a host core is sized from the core
         * record (ooo_host). */
        struct Sizes { uint32_t rob = 128, lq = 32, sq = 32, window = 36, fillBuffers = 0; bool storeBuffer = false; bool repHeld = false; bool ntStores = false; bool ltage = false; bool depLoads = false; bool swPrefetch = false; double skipFrom = -1.0, skipShare = -1.0; };
        OOOCore(FilterCache* _l1i, FilterCache* _l1d, g_string& _name,
                uint32_t _mispredPenalty, uint32_t _fetchBytesPerCycle, const Sizes& sizes,
                const char* _isaProfile);

        void initStats(AggregateStat* parentStat);

        uint64_t getInstrs() const;
        uint64_t getPhaseCycles() const;
        // 1.6.1 frozen-clock MPI waits for weave cores: rewinding the bound
        // clock under scheduled weave events is unsafe, so the wait's raw
        // growth accumulates here and is SUBTRACTED at every reporting point
        // (getCycles + the ROI cycles stat) instead. One accumulator, two
        // read sites -- stamps, rendezvous math, and zsim.out all see the
        // same wall-free clock.
        uint64_t pimidPhantomWait = 0;
        void pimidRewindCycles(uint64_t delta) override { pimidPhantomWait += delta; }
        uint64_t getCycles() const {
            uint64_t c = pimidElapsed ? cRec.getElapsedCycles(curCycle) : cRec.getUnhaltedCycles(curCycle);
            return (c > pimidPhantomWait) ? (c - pimidPhantomWait) : 0;
        }
        /* System mode (the plugin sets it on the guest CPUs' cores): the core's clock -- getCycles(), on which its
         * records, its ROI-relative clock and the run time are read -- is its elapsed time. A guest CPU that halts
         * keeps its time, as a real core's time stamp counter does: its clock keeps up with the phase clock while it
         * is out, and the join that ends the halt moves it to the time of the interrupt that woke it (syncToWaker).
         * Without it the clock was the unhalted one: a CPU's halts were missing from its clock, and the run time of
         * a program whose CPUs halt (blocking, several processes) fell short of the elapsed time. The "cycles"
         * statistic stays the unhalted count (the power model's activity). */
        bool pimidElapsed = false;
        void pimidSetElapsedClock() override { pimidElapsed = true; }
        bool pimidElapsedClock() const override { return pimidElapsed; }

        uint64_t pimidRawCycle() const override { return curCycle; }   // 1.12.18
        void contextSwitch(int32_t gid);

        virtual void join();
        virtual void leave();
        /* 1.11.97: an MPI message charge stalls dispatch -- the
         * same rebase the weave end performs (advance), so the window and
         * decode cursor move together. Was the empty default. */
        void addDelay(uint32_t cycles) override;
        void settleDelay(uint32_t cycles) override;   // (1.14.59)
        /* system mode: a TLB miss for the access the plugin hands over next (see tlbLat) */
        void tlbMissNote(uint32_t store, uint32_t lat, bool walk, uint64_t pte, uint32_t walkers) {   // 0 a load, 1 a store, 2 a software prefetch
            if (store == 2 && !swpf) return;
            const uint32_t i = store == 2 ? swpf->n : store ? stores : loads;
            if (i >= 256 || !lat) return;
            tlbLat[store][i] = lat; tlbIsWalk[store][i] = walk ? 1 : 0; tlbPte[store][i] = pte;
            tlbWalkers = walkers > 8 ? 8 : walkers;
            tlbNotes++;
        }
        /* system mode: the REP-string line model (see repFillsMax) */
        void setRepStringModel(uint32_t fills, uint32_t pace, bool throttleMark) {
            repFillsMax = fills > 64 ? 64 : fills;
            repFills.setSize(repFillsMax ? repFillsMax : 1);
            repPace = pace;
            repThrottleMark = throttleMark;
        }
        /* (1.12.189): the record's L1D fill buffers, a line request holding one until the line arrives (host: Golden
         * Cove 16; a processing element: Westmere 10); a core configured without a limit overlaps as many misses as
         * its load and store queues hold */
        uint32_t memMissCapacity() const override { return fillBufferN ? fillBufferN : lqEntries_ + sqEntries_; }
        /* 1.12.18 (model the lock word), see core.h:
         * the raw clock (global phase axis), advanced like addDelay. */
        uint32_t lockClockDomain() const override { return 1; }
        uint64_t lockClock() const override { return pimidClkOut(curCycle); }   // (1.12.288): the global axis (core.h, pimidDevClock)
        uint64_t pimidClkIn(uint64_t t) const override;    // (1.12.288): ooo_core.cpp
        uint64_t pimidClkOut(uint64_t c) const override;   // (1.12.288)
        void pimidSetDevClock() override { pimidDevClock = true; cRec.pimidSetOwnClock(); }   // (1.12.288)
        bool pimidDeviceGrid() const override { return pimidDevClock; }   // (1.12.288): core.h
        uint64_t syncToLock(uint64_t t) override;   // ooo_core.cpp
        void uopJoin(const std::vector<std::pair<uint32_t, uint64_t>>& who, uint64_t own);   // a barrier's release waits for these arrivals
        void uopJoined();
        uop_line::Recorder* uopRecord();                                      // (1.14.72): its micro-ops of the region are kept
        void uopEnd();                                                        // the region ends here
        uint64_t uopMark();                                                   // this point of the record, ~0: none is kept
        void uopWait(uint32_t core, uint64_t mark);                           // what comes next waits for that core's mark
        uint64_t syncToWaker(uint64_t t) override;  // 1.12.19, ooo_core.cpp
        void cutHoldWait(uint64_t t) override;   // (1.12.188), ooo_core.cpp
        void heldPhase() override;               // (1.12.216), ooo_core.cpp
        bool behindPhase() const override { return curCycle > phaseEndCycle; }   // (1.12.216), see core.h
        uint64_t pimidPhaseEnd() const override { return phaseEndCycle; }

        InstrFuncPtrs GetFuncPtrs();

        // Virtual type check for use without RTTI (Pin 4.x requires -fno-rtti)
        OOOCore* asOOOCore() override { return this; }
        /* The region's cold start: the predictors as built, and (1.14.20) the pipeline empty at the core's current cycle --
         * what an OS-mode core, which has not run before the region, starts with (drainPipeline, ooo_core.cpp). */
        void coldReset() override {
            branchPred.coldReset(); indirPred.coldReset();
            if (ltage) ltage->coldReset();
            drainPending_.store(true, std::memory_order_relaxed);
        }
        void warmBranch(uint32_t kind, uint64_t pc, uint64_t target, uint64_t retAddr) override {
            if (ltage && kind > CF_COND_T) ltage->other(pc);
            switch (kind) {
                case CF_COND_NT: case CF_COND_T: predictCond(pc, kind == CF_COND_T); break;
                case CF_DIR_CALL: indirPred.push(retAddr); break;
                case CF_IND_CALL: indirPred.indirect(pc, target); indirPred.push(retAddr); break;
                case CF_IND_JMP: indirPred.indirect(pc, target); break;
                case CF_RET: indirPred.ret(target); break;
                default: break;
            }
        }
        FilterCache* warmL1(bool insn) override { return insn ? l1i : l1d; }

        // Contention simulation interface
        bool hasContentionSim() const override { return true; }
        EventRecorder* getEventRecorder() override {return cRec.getEventRecorder();}
        void cSimStart() override;
        void cSimEnd() override;

        // Snapshot current counters as the ROI baseline (called on roi_begin).
        void markRoiBegin() override {
            roiBaseInstrs = instrs;   // the unhalted clock (the "cycles" statistic's base), pre-ROI phantom excluded
            { const uint64_t u = cRec.getUnhaltedCycles(curCycle); roiBaseCycle = (u > pimidPhantomWait) ? (u - pimidPhantomWait) : 0; }
            // 1.9.33: rebase the activity counters on the same window as instrs.
            roiBaseUops = uops; roiBaseBbls = bbls;
            roiBaseIfetchChunks = ifetchChunks;   // PIMID (1.12.71)
            roiBaseBranches = branches; roiBaseMispred = mispredBranches;
            roiBaseIndir = indirBranches; roiBaseRas = rasReturns;   // 1.11.93 (F6)
            roiBaseBpHist = branchPred.histWrites; roiBaseBpPht = branchPred.phtWrites;   // 1.11.97
            roiBaseSyntheticInstrs = syntheticInstrs;  // 1.9.33
            /* 1.11.9 (audit): cCycles was "left absolute as diagnostic", but
             * the parser SUMS it with ROI-windowed cycles for
             * host_wall_cycles -- mixing bases. Rebase it like the rest. */
            roiBaseCCycles = cRec.getContentionCycles();
            mixMarkRoi();   // 1.11.10
        }
        /* (1.12.287): a co-simulation MPI rank's window-close marker (1.12.181): the core's own activity counters leave the
         * post-ROI tail together with its instruction mix, as an ALU's do */
        void markActivity(CoreActivityMark& m) const override {
            mixMark(m);
            const uint64_t v[11] = {instrs, uops, bbls, ifetchChunks, branches, mispredBranches, indirBranches,
                                    rasReturns, branchPred.histWrites, branchPred.phtWrites, syntheticInstrs};
            for (int k = 0; k < 11; k++) m.own[k] = v[k];
        }
        void restoreActivity(const CoreActivityMark& m) override {
            mixRestore(m);
            uint64_t* v[11] = {&instrs, &uops, &bbls, &ifetchChunks, &branches, &mispredBranches, &indirBranches,
                               &rasReturns, &branchPred.histWrites, &branchPred.phtWrites, &syntheticInstrs};
            for (int k = 0; k < 11; k++) *v[k] = m.own[k];
        }

    private:
        inline void load(Address addr);
        inline void store(Address addr);

        /* NOTE: Analysis routines cannot touch curCycle directly, must use
         * advance() for long jumps or insWindow.advancePos() for 1-cycle
         * jumps.
         *
         * UPDATE: With decodeCycle, this difference is more serious. ONLY
         * cSimStart and cSimEnd should call advance(). advance() is now meant
         * to advance the cycle counters in the whole core in lockstep.
         */
        inline void advance(uint64_t targetCycle);

        // Predicated loads and stores call this function, gets recorded as a 0-cycle op.
        // Predication is rare enough that we don't need to model it perfectly to be accurate (i.e. the uops still execute, retire, etc), but this is needed for correctness.
        inline void predFalseLoad();
        inline void predFalseStore();

        inline void branch(Address pc, bool taken, Address takenNpc, Address notTakenNpc);

        // Indirect control-flow resolution (kind >= CF_IND_JMP): BTB/RAS
        // query+update; sets indirMispredPending on a wrong target.
        inline void ctrlFlow(uint32_t kind, Address pc, Address target, Address retAddr);

        inline void bbl(Address bblAddr, BblInfo* bblInfo);

        static void LoadFunc(THREADID tid, ADDRINT addr);
        static void StoreFunc(THREADID tid, ADDRINT addr);
        static void FlushFunc(THREADID tid, ADDRINT addr, uint8_t kind);
        static void PredLoadFunc(THREADID tid, ADDRINT addr, BOOL pred);
        static void PredStoreFunc(THREADID tid, ADDRINT addr, BOOL pred);
        static void BblFunc(THREADID tid, ADDRINT bblAddr, BblInfo* bblInfo);
        static void BranchFunc(THREADID tid, ADDRINT pc, BOOL taken, ADDRINT takenNpc, ADDRINT notTakenNpc);
} ATTR_LINE_ALIGNED;  // Take up an int number of cache lines

#endif  // OOO_CORE_H_

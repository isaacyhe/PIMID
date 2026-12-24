/* (1.14.27) Ordinary stores that skip the read of their line (system.hosts[].store_read_skip). A store that misses the
 * caches normally reads its line from memory before it writes it. Processors leave the read out for lines they expect to be
 * written in full, when the memory is busy; the conditions are not published, so the two numbers come from the
 * configuration and have no defaults. A read is left out when
 *   - the store continues a run: the line below or above was written in full by this core's ordinary stores,
 *   - the memory's traffic in the last phase was at least `from` of its peak,
 *   - the share says so: `share` of the reads that pass the first two, evenly spaced.
 * The L2 prefetches that such a store starts follow the same rule. A claimed line that is read, or given up, before it was
 * written in full is read from memory after all (a late read). One object per core, used by the core's own thread only. */
#ifndef STORE_SKIP_H_
#define STORE_SKIP_H_

#include <deque>
#include <stdint.h>
#include <string.h>
#include <unordered_map>

class SimpleMemory;

extern uint32_t g_storeSkip;                 // set before any translation: the plugin reports the size of every store
static const uint8_t kStoreSizeKind = 0x60;  // FlushFunc kind of an ordinary store's size: 0x60 | log2 of its bytes

struct StoreSkip {
    static const uint32_t kOpen = 32;        // lines followed at a time (as many as the L2 streamer's streams)
    static const size_t kClaimed = 256;      // claimed lines not yet written in full that are followed
    struct Ent { uint64_t line; uint64_t mask; uint64_t ts; };
    struct Claim { SimpleMemory* mem; uint64_t local; uint64_t seq; };
    double from, share, acc = 0.0;
    uint32_t lineSize;
    uint64_t whole, clock = 0, claimSeq = 0;
    Ent open[kOpen];
    uint32_t openN = 0;
    uint8_t code[256];                       // of the block's recorded stores: 0, or 1 + log2 of the bytes
    std::unordered_map<uint64_t, Claim> claimed;
    std::deque<std::pair<uint64_t, uint64_t>> order;   // (line, seq), oldest first
    uint64_t curLine = 0;                    // the line of the store that is in the caches now
    bool armed = false;
    uint64_t nRun = 0, nBusy = 0, nSkip = 0, nSkipPf = 0, nElse = 0, nLate[3] = {0, 0, 0};   // late: room, given up, read

    StoreSkip(double f, double s, uint32_t lsz) : from(f), share(s), lineSize(lsz), whole(lsz >= 64 ? ~0ull : ((1ull << lsz) - 1)) { memset(code, 0, sizeof(code)); }

    static StoreSkip*& cur() { static thread_local StoreSkip* c = nullptr; return c; }   // set while such a store is in the caches

    Ent* find(uint64_t line) { for (uint32_t i = 0; i < openN; i++) if (open[i].line == line) return &open[i]; return nullptr; }
    bool full(uint64_t line) { const Ent* e = find(line); return e && e->mask == whole; }

    /* The memory's question: is this read (a store's, or a prefetch a store started) left out? load: the last phase's. */
    bool take(uint64_t line, uint64_t local, bool demand, double load, SimpleMemory* mem) {
        const uint64_t d = line > curLine ? line - curLine : curLine - line;
        if (demand ? d != 0 : d > 64) { nElse++; return false; }   // not the store's own stream
        nRun++;
        if (load < from) return false;
        nBusy++;
        acc += share;
        if (acc < 1.0 - 1e-9) return false;
        acc -= 1.0;
        nSkip++; if (!demand) nSkipPf++;
        claimed[line] = Claim{mem, local, ++claimSeq};
        order.emplace_back(line, claimSeq);
        return true;
    }
};

void pimidDumpStoreSkipSummary();

#endif

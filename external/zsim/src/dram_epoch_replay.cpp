/* dram_epoch_replay.cpp -- 1.11.98: see the header. */
#ifdef _WITH_RAMULATOR_
#include "base/base.h"
#include "base/request.h"
#include "base/factory.h"
#include "addr_mapper/impl/pimid_host_map.h"   // (1.14.26)
#include "frontend/frontend.h"
#include "memory_system/memory_system.h"
#include "dram/dram.h"
#include <fstream>
#include <yaml-cpp/yaml.h>
#endif
#include "dram_epoch_replay.h"
#include "hierarchy_util.h"
#include "core.h"
#include "pe_memory_interface.h"   // 1.12.18: the interfaces' stamp, epoch and cut helpers, reused for the host
#include <algorithm>
#include <cstdio>
#include <sstream>   // (1.14.0): the part record's command lists
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <thread>
#include <mutex>
#include <condition_variable>
#include "log.h"
#include "fixed_wait.h"
#include "common/debug_checks.h"   // (1.12.225): the exact-close check lines
#include "zsim.h"
#include "prefetcher.h"
#include <cstdint>
#include <array>
#include <deque>
#include <map>
#include <unordered_map>
#if defined(__has_include)
#if __has_include(<zlib.h>)
#include <zlib.h>   // (1.14.21): simulation.dram_trace_out ending in .gz is written compressed (libz comes with the HDF5 link)
#define PIMID_TRACE_GZ 1
#endif
#endif

/* (1.12.153): the host core of the host access being recorded, and the charge of the device access being recorded */
static thread_local uint32_t t_recSrc = ~0u;
static thread_local uint32_t t_recChg = 0;
/* (1.12.189): the core of the access being recorded and whether it waits for it; the record this thread made last (its
 * epoch, index, core and the refund its charge took), for chargeLast */
static thread_local uint32_t t_recCore = ~0u;
static thread_local uint32_t t_recFence = 0, t_fenceNext = 0;   // (1.13.2): see fenceTag, fenceNextDeviceCore
static thread_local uint8_t t_recHold = 0;
static std::atomic<bool> g_lineSeen{false};   // a block transfer has been recorded
static thread_local uint32_t t_recDma = 0;   // (1.12.189): the DMA transfer being recorded on this thread (0: none)
static thread_local bool t_lastOk = false;
static thread_local uint64_t t_lastEp = 0, t_lastStamp = 0;
static thread_local size_t t_lastIdx = 0;
static thread_local uint32_t t_lastCore = ~0u, t_lastRef = 0;
static thread_local uint64_t t_recTag = 0;   // (1.14.72): the access's number at its element + 1 (one_line::Table), 0: none
bool DramEpochReplay::inDmaBurst() { return t_recDma != 0; }
void DramEpochReplay::setLineTag(uint64_t tag) { t_recTag = tag; }

/* (1.14.72): an access took this much longer than its core was charged (chg before its refund) */
static inline double lineExtra(double meas, uint32_t chg, uint32_t ref) { return meas - (double)(chg - std::min(chg, ref)); }

/* (1.14.27): see loadNeeds */
static thread_local bool t_depOn = false, t_depGot = false;
static thread_local const void* t_depInst = nullptr; static thread_local const void* t_gotInst = nullptr;
static thread_local uint64_t t_depSeq = 0, t_gotSeq = 0, t_depSlack = 0;
void DramEpochReplay::loadNeeds(const void* inst, uint64_t seq, uint64_t slack) { t_depSlack = slack; t_depOn = true; t_depInst = inst; t_depSeq = seq; t_depGot = false; }
bool DramEpochReplay::loadMissed(const void*& inst, uint64_t& seq) {
    t_depOn = false;
    if (!t_depGot) return false;
    inst = t_gotInst; seq = t_gotSeq; t_depGot = false;
    return true;
}
static thread_local bool t_recNt = false;     // (1.14.27): the host write being recorded is a streaming store's
static thread_local bool t_recPf = false;     // the host access being recorded was issued by an L2 prefetcher
static thread_local uint32_t t_pfTag = 0;     // its reconciliation tag (0: none)
/* a recorded prefetch, until its replayed completion and its consumer (or that it has none) are both known */
struct PfEnt { bool done = false, cons = false, dropped = false; int64_t delta = 0; uint64_t waitStart = 0, estArr = 0, iss = 0; };
/* per core (its L2 prefetcher's requests are only its own): its recorded prefetches by tag; its consumed ones in the
 * order of their wait start, settled from the front once their arrival is known; the state of the settlement */
struct PfShard {
    std::mutex m;
    DramEpochReplay* inst = nullptr;
    std::unordered_map<uint32_t, PfEnt> ent;
    std::map<std::pair<uint64_t, uint64_t>, uint32_t> ord; uint64_t ordSeq = 0;
    int64_t estEnd = 0, trueEnd = 0;   // the latest end of the waits it was charged; of the settled waits (+ C)
    int64_t C = 0, C0 = 0;             // the corrections settled so far; before the oldest kept in hist
    std::deque<std::pair<uint64_t, int64_t>> hist;   // (wait start, C after it) of the latest settled waits
    uint64_t n = 0, late = 0; int64_t corr = 0;      // for the report
};
static const uint32_t kPfCores = 4096;
static PfShard g_pfSh[kPfCores];
/* settle core k's consumed prefetches from the front while their arrival is known (under k.m). The core's stall on
 * prefetches is the union of its waits; each settles the growth of the union of the waits the measured arrivals give
 * less the growth of the union of the waits it was charged. A measured arrival is placed on the consumer's
 * timeline: the prefetch was issued at its own time, so the corrections settled for the core's waits that started
 * between its issue and this wait (the core moved by them, the prefetch did not) come off it; a delay ahead of the
 * issue moved both. Returns the sum, for the core's balance. */
static int64_t pfDrain(PfShard& k) {
    int64_t corr = 0;
    while (!k.ord.empty()) {
        auto f = k.ord.begin(); auto pe = k.ent.find(f->second);
        if (pe != k.ent.end() && !pe->second.done) break;
        if (pe != k.ent.end()) {
            const PfEnt& e = pe->second; const int64_t w0 = (int64_t)e.waitStart;
            int64_t Ci = k.C0;   // the corrections settled up to the prefetch's issue
            if (!k.hist.empty()) {
                auto it = std::upper_bound(k.hist.begin(), k.hist.end(), std::make_pair(e.iss, INT64_MAX));
                if (it != k.hist.begin()) Ci = std::prev(it)->second;
            }
            const int64_t eEnd = std::max<int64_t>(w0, (int64_t)e.estArr);
            const int64_t tEnd = std::max<int64_t>(w0, (int64_t)e.estArr + e.delta - (k.C - Ci));
            const int64_t de = std::max<int64_t>(0, eEnd - std::max(w0, k.estEnd));
            const int64_t dt = std::max<int64_t>(0, tEnd - std::max(w0, k.trueEnd - k.C));
            k.estEnd = std::max(k.estEnd, eEnd); k.trueEnd = std::max(k.trueEnd, tEnd + k.C);
            const int64_t c = dt - de;
            k.C += c; corr += c; k.n++; if (c > 0) k.late++;
            k.hist.emplace_back(e.waitStart, k.C);
            while (k.hist.size() > 4096) { k.C0 = k.hist.front().second; k.hist.pop_front(); }
            k.ent.erase(pe);
        }
        k.ord.erase(f);
    }
    k.corr += corr;
    return corr;
}
static thread_local bool t_recTail = false;   // (1.12.181): the device access being recorded is in a rank's post-ROI tail
/* system mode, the REP-string throttle (see setRepThrottle in the header): on for the run, and the mark of the line
 * access being recorded on this thread */
static bool g_repThrottle = false;
static thread_local bool t_recRepLine = false;
void DramEpochReplay::setRepThrottle(bool on) { g_repThrottle = on; }
void DramEpochReplay::repStringLine(bool on) { t_recRepLine = on; }
/* (1.14.26) the OS-mode stall watchdog's view of the replays: one step per 65536 DRAM ticks (and per parallel advance).
 * Only the watchdog reads it (a long post-ROI drain or window close is progress, not a deadlock). */
static std::atomic<uint64_t> g_replayProgress{0};
uint64_t pimidReplayProgress() { return g_replayProgress.load(std::memory_order_relaxed); }

#ifdef _WITH_RAMULATOR_

#ifdef PIMID_TRACE_GZ
namespace {
/* (1.14.21): a stdio stream over a gzip file, so the trace's fprintf calls stay as they are. The text is collected and written as
 * whole gzip members (RFC 1952: members concatenate; zcat, gzip -dc and python's gzip read them as one stream) every 4 MB and at
 * every statistics dump, so the file is complete and valid whenever the process ends -- zsim exits without running destructors. */
struct TraceGz {
    std::string path, buf;
    void flushBlock() {
        if (buf.empty()) return;
        gzFile f = gzopen(path.c_str(), "ab6");
        if (f) { gzwrite(f, buf.data(), (unsigned)buf.size()); gzclose(f); }
        buf.clear();
    }
};
ssize_t traceGzWrite(void* c, const char* b, size_t n) {
    TraceGz* g = (TraceGz*)c;
    g->buf.append(b, n);
    if (g->buf.size() >= (4u << 20)) g->flushBlock();
    return (ssize_t)n;
}
int traceGzClose(void* c) { TraceGz* g = (TraceGz*)c; g->flushBlock(); delete g; return 0; }
FILE* openTraceGz(const char* path, void** cookie) {
    FILE* t = fopen(path, "wb");   // created empty; the members are appended
    if (!t) return nullptr;
    fclose(t);
    TraceGz* g = new TraceGz();
    g->path = path;
    *cookie = g;
    cookie_io_functions_t io = {nullptr, traceGzWrite, nullptr, traceGzClose};
    return fopencookie(g, "w", io);
}
}  // namespace
#endif

DramEpochReplay::DramEpochReplay(const std::string& configFile, uint64_t coreFreqHz,
                                 uint32_t numInterfaces, uint32_t burstsPerLine, uint32_t lineBits,
                                 const char* name, bool hostOnly, uint32_t hostChannels)
    : name_(name), numMIs_(numInterfaces), burstsPerLine_(burstsPerLine < 1 ? 1 : burstsPerLine),
      lineBits_(lineBits) {
    futex_init(&lock_);
    pool_.reset(new std::atomic<int64_t>[kRecCores]()); used_.reset(new std::atomic<int64_t>[kRecCores]());   // (1.12.189)
    refSh_.reset(new RefSh[kRecCores]);
    ovA_.reset(new std::atomic<double>[kRecCores]); for (uint32_t k = 0; k < kRecCores; k++) ovA_[k].store(1.0);
    waitTot_.reset(new std::atomic<uint64_t>[kRecCores]); waitAtRec_.reset(new std::atomic<uint64_t>[kRecCores]); for (uint32_t k = 0; k < kRecCores; k++) { waitTot_[k].store(0); waitAtRec_[k].store(0); }
    syncP_.reset(new std::atomic<uint8_t>[kRecCores]); for (uint32_t k = 0; k < kRecCores; k++) syncP_[k].store(0);   // (1.12.189)
    seqA_.reset(new uint64_t[kRecCores]()); maxS_.reset(new uint64_t[kRecCores]());   // (1.12.216): see settleMark
    hostOnly_ = hostOnly;   // 1.12.18
    {   /* (1.14.26): simulation.dram_settlement_cap: none (default) or outstanding */
        const char* v = getenv("PIMID_DRAM_SETTLEMENT_CAP");
        if (v && v[0]) {
            std::string s(v);
            for (char& ch : s) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
            if (s == "outstanding") capOn_ = true;
            else if (s == "none") capOn_ = false;
            else panic("DramEpochReplay %s: simulation.dram_settlement_cap (PIMID_DRAM_SETTLEMENT_CAP) must be outstanding or none (got %s)", name, v);
        }
    }
    pumCell_ = !hostOnly_ && zinfo && zinfo->hierarchy.pumCommand;   // (1.14.19): a command-model cell counts its banks' accepted requests from the start
    /* (1.14.19) pim.pe.pum.subarrays: parallel replaces the bank with the
     * subarray as the unit of PuM occupancy.  The subarray count is the part's
     * structural L0 count (rows per bank / rows per subarray), the same one
     * the emitter sends as pumSubarraysPerBank and pimid_pum_alloc uses for
     * its alignment. */
    pumParallel_ = pumCell_ && zinfo->hierarchy.pumSubarrayParallel;
    pumSubarrays_ = std::max<uint32_t>(1, zinfo->hierarchy.pumSubarraysPerBank);
    {   /* 1.12.17: message passing (thread-MPI) replays in cut mode */
        const char* r = getenv("PIMID_MPI_RANKS");
        cutMode_ = (r && atoi(r) > 1 && !getenv("PIMID_MPI_RANK") && !getenv("PIMID_SYSTEM_MODE"));   // OS mode: one process
        if (PEMemoryInterface::singleProcCut()) cutMode_ = true;   // 1.12.18: single-process runs too
        mpiHost_ = cutMode_ && PEMemoryInterface::mpiThreadDetPricing();   // (1.12.153): see mpiHost_
    }
    YAML::Node config = YAML::LoadFile(configFile);
    /* 1.11.98: ONE instance for the whole DEVICE. The device's
     * Ramulator YAML (written for one controller per channel) declares one
     * channel; the replay sets the device's channel count and the hierarchy's
     * ranks per channel, and a linear mapper it can invert exactly
     * (ChRaBaRoCo: the address is a mixed-radix number in level order), so
     * every request lands on its target bank (composeAddr). Replaying the raw
     * line address against the one-channel organisation put the whole
     * device's traffic on channel 0, on banks chosen by address bits. */
    const std::string dimpl = config["MemorySystem"]["DRAM"]["impl"].as<std::string>("");
    /* 1.12.18: a hostOnly instance is the decoupled host
     * memory: its own channel count, one rank (the population the host array's
     * energy is priced at, decoupledHostChannels / 1 rank), and the YAML's own
     * address mapper; no device hierarchy, no PE placement. */
    const uint32_t nch = hostOnly_ ? std::max(1u, hostChannels)
                                   : ((zinfo->hierarchy.dramChannels > 0) ? zinfo->hierarchy.dramChannels : 1);
    const bool hasRankLevel = (dimpl == "DDR3" || dimpl == "DDR4" || dimpl == "DDR5" || dimpl == "LPDDR5");
    {   /* 1.12.18: per-chip bank state for chip-level PE placement */
        const uint32_t cpr0 = zinfo->hierarchy.chipsPerRank, plv0 = zinfo->hierarchy.placementLevel;
        chipSplit_ = !hostOnly_ && hasRankLevel && cpr0 > 1 && plv0 <= 3 && !zinfo->hierarchy.channelsFolded;   // (1.14.26): stacked parts only, not "chips = channels"
        chips_ = chipSplit_ ? cpr0 : 1;
        const uint32_t bpg0 = std::max(1u, zinfo->hierarchy.banksPerBG), bgc0 = std::max(1u, zinfo->hierarchy.bgPerChip);
        hostRowSlots_ = (plv0 == 2) ? bpg0 : (plv0 == 3) ? bpg0 * bgc0 : 1u;   // the PE row model's slots per unit
        if (chipSplit_) config["MemorySystem"]["Controller"]["pimid_host_ca_bus"] = true;
        /* (1.12.151): a host request is sent once and driven on the rank's chips in lock step by the controller */
        if (chipSplit_) config["MemorySystem"]["Controller"]["pimid_lockstep_chips"] = (int)chips_;
    }
    config["MemorySystem"]["DRAM"]["org"]["channel"] = (int)nch;
    if (hasRankLevel)
        config["MemorySystem"]["DRAM"]["org"]["rank"] = hostOnly_ ? config["MemorySystem"]["DRAM"]["org"]["rank"].as<int>(1) /* (1.14.27): the key's */ : (int)(((zinfo->hierarchy.ranksPerChannel > 0) ? zinfo->hierarchy.ranksPerChannel : 1) * chips_);   // 1.12.18: x chips when split
    if (hostOnly_) hostRoBaRaCoCh_ = (config["MemorySystem"]["AddrMapper"]["impl"].as<std::string>("") == "RoBaRaCoCh");
    else config["MemorySystem"]["AddrMapper"]["impl"] = "ChRaBaRoCo";
    /* 1.12.17: a PE placed below the channel tier (0 SUBARRAY, 1 BANK,
     * 2 BANK_GROUP) drives its own bank: the controller serves it bank-parallel
     * (no shared command or data bus); see the constraint filter below. */
    const uint32_t plv = zinfo->hierarchy.placementLevel;
    const bool bankPar = !hostOnly_ && (plv <= 2);   // 1.12.18: never for the host memory
    /* (1.14.21): the boundary rule at CHIP, RANK and CHANNEL, with the in-memory network's buses on: the controller keeps
     * the level the element owns (the part record's network.attachment) and below, and the column rules of the levels
     * above it, and the rank-to-rank switch at its own level, are the buses' (a controller that is not bank-parallel
     * otherwise: its scheduling is unchanged). */
    const bool busStrip = !hostOnly_ && plv > 2 && plv <= 5 && zinfo->hierarchy.busMask != 0 && zinfo->hierarchy.dramBusAttachLevel[0] != 0;
    if (zinfo->hierarchy.dramPowerDown) {   /* 1.12.20: precharge power-down in the controller (every instance) */
        config["MemorySystem"]["Controller"]["pimid_power_down"] = true;
        config["MemorySystem"]["Controller"]["pimid_pd_idle_clocks"] = (int)zinfo->hierarchy.dramPdIdleClocks;
        config["MemorySystem"]["Controller"]["pimid_pd_txp_ns"] = zinfo->hierarchy.dramPdTxpNs;
        config["MemorySystem"]["Controller"]["pimid_pd_txp_nck"] = (int)zinfo->hierarchy.dramPdTxpNck;
        pdOn_ = true;
    }
    if (bankPar) config["MemorySystem"]["Controller"]["pimid_bank_parallel"] = true;
    /* (1.14.19) a command-model cell fills the PuM activation ledger from its
     * first ordinary ACT, so the first primitive joins the window those ACTs
     * already occupy; any other cell never touches the ledger.  Under
     * pim.pe.pum.subarrays: parallel the controller also keys the primitive's
     * occupancy by subarray and needs the part's subarray count. */
    if (!hostOnly_ && zinfo && zinfo->hierarchy.pumCommand) {
        config["MemorySystem"]["Controller"]["pimid_pum_cell"] = true;
        if (zinfo->hierarchy.pumSubarrayParallel) {
            config["MemorySystem"]["Controller"]["pimid_pum_parallel"] = true;
            config["MemorySystem"]["Controller"]["pimid_pum_subarrays"] =
                (int)std::max<uint32_t>(1, zinfo->hierarchy.pumSubarraysPerBank);
        }
    }
    /* (1.12.169): a host column command crosses the DIMM data bus, which the bank-parallel controller does not model for the PEs
     * (their data stays in the chip). DDR5 only: the standard whose DIMM sub-channel bus the host baselines and co-sim hosts share. */
    /* (1.14.22): EVERY STANDARD, not DDR5 only. A host column command at a bank-parallel placement crosses the same bus on every
     * standard (a DIMM channel, a GDDR6 channel, an HBM pseudo-channel), and the bank-parallel controller lifts the column rules
     * above the PE's tier from the timing table the host's commands go through too: without this the host had no data bus,
     * turnaround or rank switch on DDR3, DDR4, GDDR6, HBM2 and HBM3 (the changelog's "the other standards keep their timing" was
     * wrong). The part record's column commands name what the bus carries; a standard whose record lifts none (LPDDR5: its
     * PEs keep the whole table, so the host does too) needs nothing. pim.mc.host_data_bus: ddr5 restores DDR5 only. */
    {
        const std::string hostCols = zinfo->hierarchy.dramBpColumnCmds;
        hostDataBus_ = bankPar && (zinfo->hierarchy.dramHostBusDdr5Only ? dimpl == "DDR5" : !hostCols.empty());
        if (hostDataBus_) {
            hostWriteQueue_ = zinfo->hierarchy.dramHostWriteQueue;   // (1.14.26)
            hostDrainWrites_ = zinfo->hierarchy.dramHostDrainWrites;
            hostDrainReads_ = zinfo->hierarchy.dramHostDrainReads;
            hostBypassLimit_ = zinfo->hierarchy.dramHostBypassLimit;
            config["MemorySystem"]["Controller"]["pimid_host_data_bus"] = true;
            config["MemorySystem"]["Controller"]["pimid_host_data_bus_cmds"] = hostCols;
            config["MemorySystem"]["Controller"]["pimid_host_data_bus_burst"] = std::string(zinfo->hierarchy.dramBurstTiming);
            config["MemorySystem"]["Controller"]["pimid_host_write_queue"] = (int)hostWriteQueue_;
            config["MemorySystem"]["Controller"]["pimid_host_drain_writes"] = (int)hostDrainWrites_;
            config["MemorySystem"]["Controller"]["pimid_host_drain_reads"] = (int)hostDrainReads_;
            config["MemorySystem"]["Controller"]["pimid_host_bypass_limit"] = (int)hostBypassLimit_;
        }
        if (!hostOnly_ && zinfo->hierarchy.relay.on) {   // (1.14.27): pim.relay
            if (!hostDataBus_ || !chipSplit_)
                panic("DramEpochReplay %s: pim.relay needs a SUBARRAY, BANK or BANK_GROUP placement on a memory whose ranks hold several chips "
                      "and a host data bus (pim.mc.host_data_bus)", name);
            relayOn_ = true;
            config["MemorySystem"]["Controller"]["pimid_rank_relay"] = true;
        }
        /* the bound probe (a record of the column commands' spacing; no timing change) for a PE placement below the rank tier */
        colProbe_ = !hostOnly_ && plv <= 3 && !hostCols.empty();
        if (colProbe_) {
            config["MemorySystem"]["Controller"]["pimid_col_probe"] = true;
            config["MemorySystem"]["Controller"]["pimid_host_data_bus_cmds"] = hostCols;
        }
    }
    fe_  = Ramulator::Factory::create_frontend(config);
    sys_ = Ramulator::Factory::create_memory_system(config);
    fe_->connect_memory_system(sys_);
    sys_->connect_frontend(fe_);
    {
        Ramulator::IDRAM* d = sys_->get_ifce<Ramulator::IDRAM>();
        counts_.assign(d->m_organization.count.begin(), d->m_organization.count.end());
        rowIdx_ = d->m_levels("row");
        bankIdx_ = d->m_levels.contains("bank") ? d->m_levels("bank") : -1;   // (1.14.19) the PuM occupancy's unit
        /* (1.12.268): the PE row count folds a row number onto the rows per bank the emitter sent; the composition
         * below folds it onto this organisation's. One row rule needs one count. */
        if (!hostOnly_ && zinfo->hierarchy.dramRowsPerBank > 0 &&
            (uint64_t)std::max(1, counts_[rowIdx_]) != (uint64_t)zinfo->hierarchy.dramRowsPerBank)
            panic("DramEpochReplay %s: the replayed organisation has %d rows per bank, the PE row model %u "
                  "(sys.hierarchy.dramRowsPerBank): the two must name one part", name, counts_[rowIdx_],
                  zinfo->hierarchy.dramRowsPerBank);
        colIdx_ = (int)counts_.size() - 1;
        const int prefetch = (d->m_internal_prefetch_size > 0) ? d->m_internal_prefetch_size : 1;
        colCount_ = (uint64_t)std::max(1, counts_[colIdx_] / prefetch);
        const uint32_t txBytes = (uint32_t)std::max(1, prefetch * d->m_channel_width / 8);
        while ((1u << txBits_) < txBytes) txBits_++;
        if (hostOnly_) {   /* (1.14.26): a PimidHost* map (pimid_host_map.h): its layout, so a record's channel is the map's */
            const YAML::Node am = config["MemorySystem"]["AddrMapper"];
            const int kind = pimid_hostmap::kindOf(am["impl"].as<std::string>("").c_str());
            if (kind > pimid_hostmap::RO_BA_RA_CO_CH) {
                hostMap_ = std::make_shared<pimid_hostmap::Layout>(pimid_hostmap::layoutFrom(d, rowIdx_, kind));
                hostMap_->sub  = am["umc_subchannels"].as<int>(1);   // the mapper's keys and defaults (pimid_host_mappers.cpp)
                hostMap_->e64k = am["hash_64k"].as<bool>(true);
                hostMap_->e2m  = am["hash_2m"].as<bool>(true);
                hostMap_->e1g  = am["hash_1g"].as<bool>(true);
            }
        }
        /* (1.14.22): ONE CHIP'S COLUMN ACCESS. The replayed column is the rank's (txBytes: the chips of a rank in lock step); a
         * PE at a chip split reaches one chip, whose column access moves device width x burst length (JESD79-4C 4.x: x8, BL8 =
         * 64 bits = 8 B; JESD79-5B: x8, BL16 = 16 B, x4 = 8 B), read here from the replayed organisation (dq, the standard's
         * burst length), never a literal. pim.mc.chip_internal_width_bits widens it for a design with a wider internal datapath. A
         * PE line then costs ceil(line / column) column commands to that chip's bank (peBursts_). */
        peBursts_ = burstsPerLine_;
        if (chipSplit_) {
            const auto& H = zinfo->hierarchy;
            const uint32_t dq = (uint32_t)std::max(1, d->m_organization.dq);
            const uint32_t natural = (uint32_t)std::max(1, d->m_internal_prefetch_size) * dq / 8;   // device width x burst length, in bytes
            if (natural == 0 || natural * chips_ != txBytes)
                panic("DramEpochReplay %s: one chip's column access (%u DQ x burst length %d = %u B) times the %u chips of a rank is not the replayed rank's "
                      "column of %u B: the chip split cannot size a PE's column commands", name, dq, d->m_internal_prefetch_size, natural, chips_, txBytes);
            uint32_t colB = natural;
            chipColSrc_ = "the chip's organisation: device width x burst length";
            if (H.dramChipInternalBits > 0) {
                if (H.dramChipInternalBits < natural * 8)
                    panic("DramEpochReplay %s: pim.mc.chip_internal_width_bits = %u is narrower than one column access of this chip (%u DQ x burst length %d = %u bits): "
                          "a chip cannot deliver less per column access", name, H.dramChipInternalBits, dq, d->m_internal_prefetch_size, natural * 8);
                colB = H.dramChipInternalBits / 8;
                chipColSrc_ = "pim.mc.chip_internal_width_bits (a wider internal datapath than the chip's own)";
            }
            chipNaturalBytes_ = natural;
            chipColBytes_ = colB;
            const uint32_t lineBytes = 1u << lineBits_;
            peBursts_ = std::max(1u, (lineBytes + colB - 1) / colB);
            while ((1u << peColBits_) < colB) peColBits_++;
            peStep_ = (uint64_t)std::max(1u, colB / natural) << txBits_;
            peRowCols_ = std::max<uint64_t>(1, colCount_ * natural / colB);
        }
        pumLowCount_ = 1;
        for (int l = bankIdx_ + 1; l < colIdx_; l++) pumLowCount_ *= (uint64_t)std::max(1, counts_[l]);
        pumLowCount_ *= colCount_;
        /* (1.14.19) rows of one subarray: the part's rows per bank divided by
         * its subarray count.  pimid_pum_alloc aligns a block to this many rows
         * times the part's page, so an operation's operands share a subarray
         * when they come from one allocation. */
        pumRowsPerSub_ = std::max<uint32_t>(1, (uint32_t)((uint64_t)std::max(1, counts_[rowIdx_]) /
                                                         (uint64_t)std::max<uint32_t>(1, pumSubarrays_)));
        banksPerChannel_ = 1;
        for (int i = 1; i < rowIdx_; i++) banksPerChannel_ *= (uint64_t)std::max(1, counts_[i]);
        if (bankPar || busStrip) {
            /* 1.12.17: remove the bus constraints a PE below the channel tier does
             * not cross. Above the PE's tier (the bank for SUBARRAY/BANK, the bank
             * group for BANK_GROUP): every column-to-column constraint (data bus
             * nBL, nCCDS/nCCDL, read/write turnaround, rank switching); at the
             * channel level also the command-bus occupancy after ACT and column
             * commands. Kept: ACT-to-ACT (tRRD, tFAW), bank timing, precharge-all
             * and refresh. */
            /* (1.14.0): the level and command names come from the technology's part record (bank_parallel.bank_level,
             * bank_group_level, column_commands, activate_commands; zsim.h), no longer from the standard's names here. A
             * configuration that sets none (no DRAM part record) keeps the names every DDR, GDDR6 and HBM record gives. */
            const auto& H = zinfo->hierarchy;
            const bool bpSet = H.dramBpBankLevel[0] != 0;
            const std::string bankName = bpSet ? H.dramBpBankLevel : "bank", bgName = bpSet ? H.dramBpBankGroupLevel : "bankgroup";
            const std::string colList = bpSet ? H.dramBpColumnCmds : "RD,WR,RDA,WRA", actList = bpSet ? H.dramBpActivateCmds : "ACT";
            auto levelId = [&](const std::string& n, const char* field) -> int {
                for (int l = 0; l < (int)counts_.size(); l++) if (std::string(d->m_levels(l)) == n) return l;
                panic("DramEpochReplay %s: the part record's bank_parallel.%s names the level '%s', which the %s standard does not "
                      "have", name, field, n.c_str(), dimpl.c_str());
                return -1;
            };
            const int bankLv = levelId(bankName, "bank_level");
            /* the record's bank-group level is checked at every placement (a wrong name stops a BANK run too); without a
             * record, only where a BANK_GROUP placement uses it */
            const int bgLv = (bgName != "none" && (bpSet || plv == 2)) ? levelId(bgName, "bank_group_level") : -1;
            int keepLv = bankLv;
            if (plv == 2 && bgLv >= 0 && bgLv < bankLv) keepLv = bgLv;
            if (busStrip) keepLv = levelId(zinfo->hierarchy.dramBusAttachLevel, "network.attachment");   // (1.14.21)
            /* (1.12.274): the channel-level rule below lifts the channel's shared command bus. Where the channel is the
             * device (GDDR6: channel, bank group, bank) the device's own timing (ACT-to-ACT, precharge-all, refresh) sits
             * at the channel level, so there only the column-to-column (data bus) constraints are lifted, as at every
             * level above the PE's tier. (1.12.276): which case a part is comes from configuration -- its part record's
             * bank_parallel.channel_is_device, or the run's pim.mc.bank_parallel.channel_is_device (src/main.cpp) --
             * not from the standard's level names. */
            const bool chanBus = !zinfo->hierarchy.dramChannelIsDevice;
            auto cmdId = [d](const char* n) -> int {
                for (int c = 0; c < (int)d->m_commands.size(); c++) if (std::string(d->m_commands(c)) == n) return c;
                return -1;
            };
            auto cmdIds = [&](const std::string& list, const char* field) {   // (1.14.0): the record's comma-joined names
                std::vector<int> ids;
                std::stringstream ss(list); std::string n;
                while (std::getline(ss, n, ',')) {
                    if (n.empty()) continue;
                    const int c = cmdId(n.c_str());
                    if (c < 0) panic("DramEpochReplay %s: the part record's bank_parallel.%s names the command '%s', which the %s standard "
                                     "does not have", name, field, n.c_str(), dimpl.c_str());
                    ids.push_back(c);
                }
                return ids;
            };
            const std::vector<int> col = cmdIds(colList, "column_commands"), acts = cmdIds(actList, "activate_commands");
            auto isCol = [&col](int c) { return std::find(col.begin(), col.end(), c) != col.end(); };
            auto isAct = [&acts](int c) { return std::find(acts.begin(), acts.end(), c) != acts.end(); };
            /* (1.14.22): THE COLUMN CYCLE OF ONE BANK. An element that owns a bank (placement SUBARRAY or BANK) bypasses the shared
             * bank-group I/O between different banks, the chip I/O and the channel bus -- not the column cycle of its own bank: the
             * same-bank-group rules of the standard (read-read and write-write tCCD_L, write-to-read tWTR_L; JESD79-4C, JESD79-5B,
             * JESD238B.01, JESD250D) space two column commands of ONE bank. The part record lists them
             * (bank_parallel.own_column_cycle: level, from, to); each is moved from the level above the bank, where the table
             * holds it for the whole group and the lift below removes it, to the bank's own node, which it constrains alone.
             * pim.mc.bank_parallel.bank_column_cycle: lift keeps the earlier lift of all of them. */
            struct OwnCyc { int lv; std::vector<int> from, to; };
            std::vector<OwnCyc> own;
            if (plv <= 1 && !H.dramBankColCycleLift && H.dramBpOwnCycle[0] != 0) {
                std::stringstream es(H.dramBpOwnCycle); std::string ent;
                while (std::getline(es, ent, ';')) {
                    if (ent.empty()) continue;
                    const size_t c1 = ent.find(':'), g1 = ent.find('>');
                    if (c1 == std::string::npos || g1 == std::string::npos || g1 < c1)
                        panic("DramEpochReplay %s: sys.hierarchy.dramBankParOwnCycle entry '%s' is not level:from,from>to,to", name, ent.c_str());
                    OwnCyc o;
                    o.lv = levelId(ent.substr(0, c1), "own_column_cycle.ramulator_level");
                    o.from = cmdIds(ent.substr(c1 + 1, g1 - c1 - 1), "own_column_cycle.from");
                    o.to = cmdIds(ent.substr(g1 + 1), "own_column_cycle.to");
                    own.push_back(o);
                }
            }
            auto addOwn = [own, bankLv](Ramulator::IDRAM* dd) -> uint64_t {
                uint64_t n = 0;
                for (const OwnCyc& o : own) {
                    if (o.lv >= bankLv) continue;   // the bank's own level and below stay as the table has them
                    for (int pc : o.from) {
                        const std::vector<Ramulator::TimingConsEntry> src = dd->m_timing_cons[o.lv][pc];   // a copy: the bank's list grows below
                        for (const auto& t : src) {
                            if (t.sibling || t.window > 1 || std::find(o.to.begin(), o.to.end(), t.cmd) == o.to.end()) continue;
                            auto& dst = dd->m_timing_cons[bankLv][pc];
                            /* the nodes' issue history is sized at construction from the rules each command had then: a command
                             * with none at the bank's level has no history to hold the rule */
                            if (dst.empty())
                                panic("DramEpochReplay: the bank's node keeps no issue history for command %d (no rule of the standard's table starts at it "
                                      "there), so the own column cycle cannot be moved to it", pc);
                            bool dup = false;
                            for (const auto& e : dst) if (e.cmd == t.cmd && e.val == t.val && !e.sibling && e.window == 1) dup = true;
                            if (!dup) { dst.push_back(Ramulator::TimingConsEntry(t.cmd, t.val, 1, false)); n++; }
                        }
                    }
                }
                return n;
            };
            uint64_t removed = 0, kept = 0;
            stripCons_ = [keepLv, acts, col, chanBus, busStrip, addOwn](Ramulator::IDRAM* dd) {   // (1.12.144): the same filter for the channel instances
                auto isC = [&col](int c) { return std::find(col.begin(), col.end(), c) != col.end(); };
                auto isA = [&acts](int c) { return std::find(acts.begin(), acts.end(), c) != acts.end(); };
                addOwn(dd);   // (1.14.22): before the lift below removes the levels above the bank
                for (int l = 0; l < keepLv; l++)
                    for (int pc = 0; pc < (int)dd->m_timing_cons[l].size(); pc++) {
                        auto& v = dd->m_timing_cons[l][pc];
                        v.erase(std::remove_if(v.begin(), v.end(), [&](const Ramulator::TimingConsEntry& t) {
                            if (isC(pc) && isC(t.cmd)) return true;
                            if (chanBus && l == 0 && (isA(pc) || isC(pc))) return true;   // (1.12.274): not where the channel is the device
                            return false;
                        }), v.end());
                    }
                if (busStrip)   // (1.14.21): the switch between the element's own units is on no bus
                    for (int pc = 0; pc < (int)dd->m_timing_cons[keepLv].size(); pc++) {
                        auto& v = dd->m_timing_cons[keepLv][pc];
                        v.erase(std::remove_if(v.begin(), v.end(), [&](const Ramulator::TimingConsEntry& t) { return t.sibling && isC(pc) && isC(t.cmd); }), v.end());
                    }
            };
            const uint64_t ownMoved = addOwn(d);   // (1.14.22): before the lift below removes the levels above the bank
            for (int l = 0; l < keepLv; l++) {
                for (int pc = 0; pc < (int)d->m_timing_cons[l].size(); pc++) {
                    auto& v = d->m_timing_cons[l][pc];
                    const size_t before = v.size();
                    v.erase(std::remove_if(v.begin(), v.end(), [&](const Ramulator::TimingConsEntry& t) {
                        if (isCol(pc) && isCol(t.cmd)) return true;                 // data bus / CCD / turnaround
                        if (chanBus && l == 0 && (isAct(pc) || isCol(pc))) return true;       // channel command bus ((1.12.274): not where the channel is the device)
                        return false;
                    }), v.end());
                    removed += before - v.size();
                    kept += v.size();
                }
            }
            if (busStrip)   // (1.14.21): the rank-to-rank switch at the element's own level goes too
                for (int pc = 0; pc < (int)d->m_timing_cons[keepLv].size(); pc++) {
                    auto& v = d->m_timing_cons[keepLv][pc];
                    const size_t before = v.size();
                    v.erase(std::remove_if(v.begin(), v.end(), [&](const Ramulator::TimingConsEntry& t) { return t.sibling && isCol(pc) && isCol(t.cmd); }), v.end());
                    removed += before - v.size();
                }
            info("[mem] %s: PE placement tier %u is below the channel: bank-parallel controller, %lu bus constraint(s) above the %s tier removed, %lu kept (activation limits, refresh, precharge-all) [1.12.17]",
                 name, plv, (unsigned long)removed, busStrip ? zinfo->hierarchy.dramBusAttachLevel : (plv == 2 ? "bank-group" : "bank"), (unsigned long)kept);
            if (!own.empty()) {   // (1.14.22): what each bank keeps of its own column cycle, from the table (the bank-level copies; clocks)
                std::string kept1;
                for (const OwnCyc& o : own) {
                    if (o.lv >= bankLv) continue;
                    for (int pc : o.from) {
                        int lastCmd = -1, lastVal = -1;
                        for (const auto& t : d->m_timing_cons[bankLv][pc])
                            if (!t.sibling && std::find(o.to.begin(), o.to.end(), t.cmd) != o.to.end() && !(t.cmd == lastCmd && t.val == lastVal)) {
                                kept1 += (kept1.empty() ? "" : ", ") + std::string(d->m_commands(pc)) + ">" + std::string(d->m_commands(t.cmd)) + "=" + std::to_string(t.val);
                                lastCmd = t.cmd; lastVal = t.val;
                            }
                    }
                }
                info("[mem] %s: the column cycle of one bank is kept (pim.mc.bank_parallel.bank_column_cycle, the part record's bank_parallel.own_column_cycle): "
                     "%lu rule(s) of the standard's same-group column spacing moved from the tier above the bank to each bank's own node (%s DRAM clocks); "
                     "between different banks they are lifted with the rest [(1.14.22)]", name, (unsigned long)ownMoved, kept1.c_str());
            }
            if (!chanBus)
                info("[mem] %s: the channel is the device (bank_parallel.channel_is_device: true, %s), so the bank-parallel controller "
                     "keeps its ACT-to-ACT (tRRD, tFAW), precharge-all and refresh timing at the channel level and lifts only the "
                     "column-to-column constraints there [(1.12.274), (1.12.276)]", name,
                     zinfo->hierarchy.dramChannelIsDeviceFromYaml ? "the run's YAML, pim.mc.bank_parallel.channel_is_device"
                                                                  : "the technology's part record");
        }
        /* (1.14.22): CHIP PLACEMENT. Each chip of a DIMM rank is its own Ramulator rank here (the chip split), so the table's
         * rank-to-rank switch (the DQS preamble and turnaround, tRTRS / nCS: JESD79-4C, JESD79-5B) and the channel's data-bus
         * occupancy (one burst of nBL clocks) bind two PE requests that go to two chips of ONE physical rank, which share no bus
         * for PE-local traffic: each PE drives its own chip's banks through the chip's own I/O, and the DQ pins carry
         * nothing. Both are lifted between chips of one rank (the sibling rule skips a group of chips_ ranks:
         * TimingConsEntry::pimid_group) and kept between ranks: the channel-level burst rule becomes a rank-level sibling
         * rule, which the group skip leaves binding across ranks. A chip's own rules (tCCD_S/L, turnaround, tFAW) stay. The host's
         * lock-step accesses are one rank on the bus, so the same skip takes the switch off them inside their rank, and
         * their burst occupancy is held by the rank-level spacing (tCCD_S = the burst) and the burst rule across ranks.
         * Not under the in-memory network's buses (busStrip: its boundary rule does this) and not with
         * pim.mc.chip_bus_timing: full. The DDR5 channel's two-cycle command bus is left as it is. */
        const bool chipStrip = !hostOnly_ && chipSplit_ && plv == 3 && !busStrip && !zinfo->hierarchy.dramChipBusFull;
        if (chipStrip) {
            const char* bt = zinfo->hierarchy.dramBurstTiming;   // (1.14.22): the part record's network.burst_timing (was fixed to nBL)
            if (!d->m_levels.contains("rank") || !d->m_timings.contains(bt))
                panic("DramEpochReplay %s: CHIP placement with a chip split needs a rank level and the burst timing %s in the %s standard", name, bt, dimpl.c_str());
            const int rankLv = d->m_levels("rank"), burst = d->m_timing_vals(bt);
            std::vector<int> colv;
            {
                std::stringstream ss(zinfo->hierarchy.dramBpColumnCmds); std::string n;
                while (std::getline(ss, n, ',')) {
                    if (n.empty()) continue;
                    if (!d->m_commands.contains(n)) panic("DramEpochReplay %s: the part record's bank_parallel.column_commands names '%s', which the %s standard does not have", name, n.c_str(), dimpl.c_str());
                    colv.push_back(d->m_commands(n));
                }
            }
            const int grp = (int)chips_;
            auto chipFn = [colv, rankLv, burst, grp](Ramulator::IDRAM* dd) -> std::pair<uint64_t, uint64_t> {
                auto isC = [&colv](int c) { return std::find(colv.begin(), colv.end(), c) != colv.end(); };
                uint64_t bus = 0, sw = 0;
                for (int pc = 0; pc < (int)dd->m_timing_cons[rankLv].size(); pc++)   // the rank switch: skipped inside one rank's chips
                    if (isC(pc))
                        for (auto& t : dd->m_timing_cons[rankLv][pc])
                            if (t.sibling && isC(t.cmd) && t.pimid_group == 0) { t.pimid_group = grp; sw++; }
                for (int pc = 0; pc < (int)dd->m_timing_cons[0].size(); pc++) {   // the channel's burst occupancy: now a rank-to-rank rule
                    if (!isC(pc)) continue;
                    auto& v = dd->m_timing_cons[0][pc];
                    std::vector<Ramulator::TimingConsEntry> moved;
                    v.erase(std::remove_if(v.begin(), v.end(), [&](const Ramulator::TimingConsEntry& t) {
                        if (!t.sibling && t.window <= 1 && isC(t.cmd) && t.val == burst) { moved.push_back(t); return true; }
                        return false;
                    }), v.end());
                    for (const auto& t : moved) {
                        Ramulator::TimingConsEntry e(t.cmd, t.val, 1, true);
                        e.pimid_group = grp;
                        dd->m_timing_cons[rankLv][pc].push_back(e);
                        bus++;
                    }
                }
                return std::make_pair(bus, sw);
            };
            const auto cnt = chipFn(d);
            auto prevCs = stripCons_;
            stripCons_ = [prevCs, chipFn](Ramulator::IDRAM* dd) { if (prevCs) prevCs(dd); chipFn(dd); };
            info("[mem] %s: CHIP placement: PE traffic between the %u chips of one rank pays no rank switch (%lu rule(s) skip a chip's own rank) and no channel data-bus "
                 "occupancy (%lu rule(s) moved to the rank-to-rank spacing, which keeps binding between ranks); a chip's own rules stay "
                 "(pim.mc.chip_bus_timing: full restores the whole table) [(1.14.22)]", name, chips_, (unsigned long)cnt.second, (unsigned long)cnt.first);
        }
        /* (1.12.276): the four-activate window off by configuration (the part record's activation_window, or the run's
         * pim.mc.activation_window: off): every window constraint (window > 1: nFAW) is removed, here and in the channel
         * instances, so activations are held by tRRD and the bank timing only. The device's replay only: a decoupled
         * host memory's replay keeps its standard's window. */
        if (!hostOnly_ && !zinfo->hierarchy.dramActivationWindow) {
            auto stripWin = [](Ramulator::IDRAM* dd) -> uint64_t {
                uint64_t n = 0;
                for (size_t l = 0; l < dd->m_timing_cons.size(); l++)
                    for (size_t pc = 0; pc < dd->m_timing_cons[l].size(); pc++) {
                        auto& v = dd->m_timing_cons[l][pc];
                        const size_t before = v.size();
                        v.erase(std::remove_if(v.begin(), v.end(), [](const Ramulator::TimingConsEntry& t) { return t.window > 1; }), v.end());
                        n += before - v.size();
                    }
                return n;
            };
            const uint64_t nw = stripWin(d);
            auto prev = stripCons_;
            stripCons_ = [prev, stripWin](Ramulator::IDRAM* dd) { if (prev) prev(dd); stripWin(dd); };
            winOff_ = true;
            info("[mem] %s: activation window (tFAW) OFF by configuration (activation_window: off, %s): %lu window constraint(s) removed; "
                 "activations are held by tRRD and the bank timing only [(1.12.276)]", name,
                 zinfo->hierarchy.dramActivationWindowFromYaml ? "the run's YAML, pim.mc.activation_window" : "the technology's part record",
                 (unsigned long)nw);
        }
        const uint32_t cpr = zinfo->hierarchy.chipsPerRank;
        foldedChannels_ = !hostOnly_ && zinfo->hierarchy.channelsFolded;   // (1.14.26)
        (void)cpr;
        perChan_.assign((size_t)std::max(1, counts_[0]), 0);
        if (hostOnly_) {   // 1.12.18
            info("[mem] %s: host memory replay organisation %s, %d channel(s), %lu banks per channel, address mapper %s (the YAML's own), %u B per column access [1.12.18]",
                 name, dimpl.c_str(), counts_[0], (unsigned long)banksPerChannel_,
                 config["MemorySystem"]["AddrMapper"]["impl"].as<std::string>("").c_str(), 1u << txBits_);
            if (hasRankLevel && counts_[1] > 1)
                info("[mem] %s: %d ranks per channel; their refreshes are spread, one every tREFI / %d, and a rank that waits for its refresh holds its own requests only [(1.14.27)]", name, counts_[1], counts_[1]);
        } else {
        /* 1.12.18: the chips count too -- at a chip-level placement every chip's banks are their own state
         * (with the old lock-step keying this check would have printed 32 vs 128 for DDR5 x8) */
        const uint64_t pimidBanks = (uint64_t)std::max(1u, zinfo->hierarchy.bgPerChip) * (uint64_t)std::max(1u, zinfo->hierarchy.banksPerBG)
                                  * (foldedChannels_ ? 1ull : (uint64_t)std::max(1u, zinfo->hierarchy.ranksPerChannel))
                                  * ((!foldedChannels_ && zinfo->hierarchy.placementLevel <= 3) ? (uint64_t)std::max(1u, zinfo->hierarchy.chipsPerRank) : 1ull);
        /* (1.14.22): at a chip split the column access a PE sees is one chip's (chipColBytes_), and the line says so; the rank's own
         * column (the host's, in lock step) follows */
        char chipNote[512] = "";
        if (chipSplit_)
            snprintf(chipNote, sizeof(chipNote), " per chip (one chip's column access, %s; a host request moves the rank's %u B across its %u chips in lock step; "
                     "a %u-B PE line costs %u column command(s) to its chip's bank) [(1.14.22)]", chipColSrc_, 1u << txBits_, chips_, 1u << lineBits_, peBursts_);
        const bool bankMismatch = (pimidBanks != banksPerChannel_);
        info("[mem] %s: replay organisation %s, %d channel(s), %lu banks per channel (PIMID hierarchy: %lu), ChRaBaRoCo, %u B per column access%s%s",
             name, dimpl.c_str(), counts_[0], (unsigned long)banksPerChannel_, (unsigned long)pimidBanks, chipSplit_ ? chipColBytes_ : (1u << txBits_), chipNote,
             bankMismatch ? " -- MISMATCH: bank indices wrap modulo the Ramulator count" : "");
        if (bankMismatch && zinfo->hierarchy.orgOverridden) {   // (1.14.26)
            panic("DramEpochReplay %s: bank count mismatch after memory.organization override "
                  "(PIMID hierarchy %lu != Ramulator %lu per channel)",
                  name, (unsigned long)pimidBanks, (unsigned long)banksPerChannel_);
        }
        if (Ramulator::IDRAM* rd = sys_->get_ifce<Ramulator::IDRAM>()) {   // (1.14.27): see serveOf
            auto tv = [&](const char* n) { return rd->m_timings.contains(n) ? (int)rd->m_timing_vals(n) : -1; };
            const int rfc = std::max(tv("nRFC"), tv("nRFC1")), refi = tv("nREFI");
            double tf = 1.0;
            try { const YAML::Node rm = config["MemorySystem"]["DRAMController"]["RefreshManager"]; if (rm && rm["trefi_factor"]) tf = rm["trefi_factor"].as<double>(); } catch (const std::exception&) { tf = 1.0; }
            if (rfc > 0 && refi > 0 && tf > 0.0 && tf <= 1.0) { serveRfc_ = (uint64_t)rfc; serveRefi_ = std::max<uint64_t>(1, (uint64_t)((double)refi * tf)); }
        }
        if (chipSplit_)
            info("[mem] %s: 1.12.18: PE placement at the chip tier or below -- each of the %u chips of a rank is its own Ramulator rank "
                 "(own bank state, rows, tRRD/tFAW; PE commands from the in-chip controller, no DIMM CA bus); a host request is replayed on all %u chips in "
                 "lock step (copy 0 counted, the others timed and state-changing), completes with its slowest copy, and obeys the channel's CA bus",
                 name, chips_, chips_);
        }
        if (Ramulator::IDRAM* rd = sys_->get_ifce<Ramulator::IDRAM>()) {   // (1.14.27): see idleServiceCycles
            auto tv = [&](const char* n) { return rd->m_timings.contains(n) ? (int)rd->m_timing_vals(n) : -1; };
            const int rfc = std::max(std::max(tv("nRFC"), tv("nRFC1")), tv("nRFCab")), refi = tv("nREFI");
            double tf = 1.0;
            try { const YAML::Node rm = config["MemorySystem"]["DRAMController"]["RefreshManager"]; if (rm && rm["trefi_factor"]) tf = rm["trefi_factor"].as<double>(); } catch (const std::exception&) { tf = 1.0; }
            if (rfc > 0 && refi > 0 && tf > 0.0 && tf <= 1.0) { partRfc_ = (uint64_t)rfc; partRefi_ = std::max<uint64_t>(1, (uint64_t)((double)refi * tf)); }
        }
        {   /* (1.14.21): simulation.dram_trace_out; (1.14.27): a host memory of its own too, beside a device under <name>.host<extension> */
            const char* tp = getenv("PIMID_DRAM_TRACE_OUT");
            std::string hostTp;
            if (tp && tp[0] && hostOnly_ && zinfo->dramReplay) {
                hostTp = tp; const size_t sl = hostTp.find_last_of('/'), d0 = hostTp.find('.', sl == std::string::npos ? 0 : sl + 1);
                hostTp.insert(d0 == std::string::npos ? hostTp.size() : d0, strcmp(name, "hostDramReplay") == 0 ? ".host" : std::string(".") + name); tp = hostTp.c_str();
            }
            Ramulator::IDRAM* td = sys_->get_ifce<Ramulator::IDRAM>();
            if (tp && tp[0] && td) {
                const size_t tpl = strlen(tp);
                const bool gz = tpl > 3 && strcmp(tp + tpl - 3, ".gz") == 0;
                traceGz_ = gz;
#ifdef PIMID_TRACE_GZ
                traceF_ = gz ? openTraceGz(tp, &traceGzCookie_) : fopen(tp, "w");
#else
                if (gz) panic("DramEpochReplay %s: simulation.dram_trace_out %s ends in .gz but the build has no zlib", name, tp);
                traceF_ = fopen(tp, "w");
#endif
                if (!traceF_) panic("DramEpochReplay %s: cannot open simulation.dram_trace_out %s", name, tp);
                if (hostOnly_) info("[mem] %s: simulation.dram_trace_out: the host memory's requests go to %s [(1.14.27)]", name, tp);
                const int tckps = td->m_timing_vals("tCK_ps");
                traceTckNs_ = tckps / 1000.0;
                static const char* nm[6] = {"channel", "rank", "bankgroup", "bank", "row", "column"};
                for (int k = 0; k < 6; ++k) trLv_[k] = td->m_levels.contains(nm[k]) ? (int)td->m_levels(nm[k]) : -1;
                if (trLv_[1] < 0 && td->m_levels.contains("pseudochannel")) trLv_[1] = (int)td->m_levels("pseudochannel");
                const char* cm = getenv("PIMID_DRAM_TRACE_COMMIT");
                fprintf(traceF_, "# pimid DRAM request trace: one row per request as it enters the memory controller (after the network)\n");
                fprintf(traceF_, "# part: %s\n", (zinfo->hierarchy.dramTraceInfo[0] && !hostOnly_) ? zinfo->hierarchy.dramTraceInfo : dimpl.c_str());
                fprintf(traceF_, "# standard: %s; timing preset and speed grade: see the part line; tCK = %d ps\n", dimpl.c_str(), tckps);
                fprintf(traceF_, "# address mapping: %s (the controller's decode of the physical address)\n", config["MemorySystem"]["AddrMapper"]["impl"].as<std::string>("").c_str());
                fprintf(traceF_, "# t_ck: ticks of the replayed memory system's command clock (tCK), counted from the start of the replay; t_ns = t_ck x tCK\n");
                fprintf(traceF_, "# refresh: all-bank (the controller's REFab, per rank)\n");
                fprintf(traceF_, "# coordinates: ch, rank (HBM: pseudo-channel), bg, bank, row, col as the controller decodes them; -1: the standard has no such level; "
                                 "at a placement at or below the chip the rank column counts one entity per chip of every physical rank (see part.json, physical.rank_coordinate); "
                                 "col is a burst index (the device column divided by the prefetch size)\n");
                fprintf(traceF_, "# src: the issuing PE (core id), or h<core> for a host request; seq: order of entry into the controller; roi: 1 inside the ROI\n");
#ifdef PIMID_VERSION
                fprintf(traceF_, "# pimid version %s", PIMID_VERSION);
#else
                fprintf(traceF_, "# pimid version unrecorded");
#endif
                fprintf(traceF_, "; commit %s\n", (cm && cm[0]) ? cm : "unrecorded (simulation.dram_trace_commit)");
                {   // the controller and the buses, as the run has them
                    const YAML::Node ctl = config["MemorySystem"]["Controller"];
                    fprintf(traceF_, "# controller: %s; scheduler %s; row policy %s; refresh manager %s\n", ctl["impl"].as<std::string>("?").c_str(),
                            ctl["Scheduler"]["impl"].as<std::string>("?").c_str(), ctl["RowPolicy"]["impl"].as<std::string>("none").c_str(),
                            ctl["RefreshManager"]["impl"].as<std::string>("?").c_str());
                    {   /* the controller's own numbers (the live object), not the defaults of its source */
                        const std::string ci = sys_->pimid_controller_info();
                        fprintf(traceF_, "# controller (live): %s\n", ci.empty() ? "this controller does not report its sizes" : ci.c_str());
                    }
                    fprintf(traceF_, "# queues: a request that finds its read or write buffer full waits at the door, in arrival order per channel and direction (the buffer sizes are on the controller line above)\n");
                    fprintf(traceF_, "# write drain: write mode starts when the write buffer holds more than high x its size, or when no read waits, and ends below low x its size while a read waits (the thresholds are on the controller line above)\n");
                    fprintf(traceF_, "# times: t_inject_ns = the request's stamp on the PE side, t_ctrl_ns = the tick it entered the controller (after the door queue), "
                                     "t_done_ns = the controller completed it, t_done_pe_ns = the data back at the PE (stamp + the latency the PE was charged, network and bus waits included; -1 = not noted); "
                                     "PIMID prices the network legs outside the controller replay, so t_ctrl - t_inject is the door-queue wait only\n");
                    if (zinfo->hierarchy.busMask)
                        fprintf(traceF_, "# buses: a bus level does NOT serve strictly first-come-first-served, in either model. Detailed: BusArbiter grants one flit that starts a data "
                                         "burst per cycle, round-robin over its input ports; the first flit of a burst is held until the column, turnaround and "
                                         "rank-switch spacing allows it, and another port's burst that is allowed goes first; a flit that starts no burst (a request, a line's head flit) "
                                         "does not take the bus's cycle and in a port goes after a burst that may start (noc.det_bus_data_first: false: one flit of any kind per cycle, "
                                         "round-robin over the ports and a port's virtual channels, as 1.14.24); by default each lane keeps only its last burst (noc.det_bus_lane_state: last_burst, as 1.14.26); "
                                         "calendar keeps every burst on the simulated axis so an earlier-base batch can fill an idle hole before a later burst; path reserves every bus on a data line's "
                                         "route in one step at injection (within configured intermediate buffer capacity) and releases its flits at their booked ticks. Analytical: the calendar books each burst in the earliest slot "
                                         "at or after its arrival that keeps the spacing to both neighbours, so a burst can fill a hole before one booked earlier; one phase's bursts are "
                                         "booked in the order (arrival, element, count). Every bus has one lane, except the HBM pseudo-channel lanes (one per pseudo-channel). "
                                         "The memory controller itself (see scheduler above) also reorders\n");
                    else fprintf(traceF_, "# buses: off (every level a router)\n");
                }
                {   /* part.json beside the trace: the organisation and every timing of the part this run replays, read from the live part */
                    std::string dir(tp);
                    const size_t sl = dir.rfind('/');
                    dir = (sl == std::string::npos) ? std::string(".") : dir.substr(0, sl);
                    FILE* pj = fopen((dir + "/part.json").c_str(), "w");
                    if (pj) {
                        fprintf(pj, "{\n  \"standard\": \"%s\",\n  \"part\": \"%s\",\n  \"tCK_ps\": %d,\n", dimpl.c_str(),
                                zinfo->hierarchy.dramTraceInfo[0] ? zinfo->hierarchy.dramTraceInfo : "", tckps);
                        fprintf(pj, "  \"address_mapping\": \"%s\",\n", config["MemorySystem"]["AddrMapper"]["impl"].as<std::string>("").c_str());
                        fprintf(pj, "  \"org\": {\n    \"levels\": {");
                        for (int i = 0; i < (int)counts_.size(); ++i)
                            fprintf(pj, "%s\"%s\": %d", i ? ", " : "", std::string(td->m_levels(i)).c_str(), counts_[i]);
                        fprintf(pj, "},\n    \"device_width_bits\": %d,\n    \"channel_width_bits\": %d,\n    \"devices_per_rank\": %d,\n    \"burst_length_beats\": %d,\n    \"bytes_per_column_access\": %u\n  },\n",
                                (int)td->m_organization.dq, (int)td->m_channel_width, (td->m_organization.dq > 0) ? (int)td->m_channel_width / (int)td->m_organization.dq : 0,
                                (int)td->m_internal_prefetch_size, 1u << txBits_);
                        fprintf(pj, "  \"physical\": {\"ranks_per_channel\": %u, \"chips_per_rank\": %u, \"placement_level\": %d, "
                                    "\"rank_coordinate\": \"%s\"},\n",
                                (unsigned)zinfo->hierarchy.ranksPerChannel, (unsigned)zinfo->hierarchy.chipsPerRank, (int)zinfo->hierarchy.placementLevel,
                                (!foldedChannels_ && zinfo->hierarchy.placementLevel <= 3)
                                    ? "the replay keeps every chip's banks as their own state (1.12.18): the rank coordinate and org.levels.rank count one entity per chip of every physical rank (ranks_per_channel x chips_per_rank), not the JEDEC ranks"
                                    : "the physical rank");
                        fprintf(pj, "  \"col\": {\"is\": \"burst index (device column / prefetch size): one value per column access\", \"device_columns\": %d, \"burst_columns\": %llu},\n",
                                counts_[colIdx_], (unsigned long long)colCount_);
                        fprintf(pj, "  \"timings_ck\": {");
                        for (int i = 0; i < (int)td->m_timings.size(); ++i) {
                            const std::string tn = std::string(td->m_timings(i));
                            fprintf(pj, "%s\"%s\": %d", i ? ", " : "", tn.c_str(), (int)td->m_timing_vals(tn.c_str()));
                        }
                        fprintf(pj, "},\n  \"refresh\": \"all-bank\"\n}\n");
                        fclose(pj);
                    }
                }
                fprintf(traceF_, "t_inject_ns,t_ctrl_ns,t_ck,op,addr,ch,rank,bg,bank,row,col,src,seq,t_done_ns,t_done_pe_ns,roi\n");
                fflush(traceF_);
            }
        }
    }
    if (relayOn_) {   // (1.14.27): the data of a column command, after it
        Ramulator::IDRAM* rd = sys_->get_ifce<Ramulator::IDRAM>();
        const int cl = rd->pimid_timing("nCL"), wl = rd->pimid_timing("nCWL"), bl = rd->pimid_timing("nBL");
        if (cl < 0 || wl < 0 || bl < 0) panic("DramEpochReplay %s: pim.relay: the part names no nCL, nCWL or nBL", name);
        rlRdTail_ = (uint32_t)(cl + bl); rlWrTail_ = (uint32_t)(wl + bl);
    }
    const double tck = sys_->get_tCK();   // ns
    const double corePeriodNs = (coreFreqHz > 0) ? 1e9 / (double)coreFreqHz : 0.0;
    if (!(tck > 0.0) || !(corePeriodNs > 0.0))
        panic("DramEpochReplay %s: no DRAM clock (tCK %.3f ns, core %.3f ns)", name, tck, corePeriodNs);
    ticksPerCycle_ = corePeriodNs / tck;
    coreFreqHz_ = coreFreqHz; tckNs_ = tck;   // 1.12.18: the run time's clock may be another node's
    pumTckNs_ = tck;                          // (1.14.19) the DRAM clock's ns, for a part record without one
    miRd_.assign(numMIs_, nullptr); miWr_.assign(numMIs_, nullptr);   // 1.12.18
    miPriced_.assign(numMIs_, nullptr); miChgLat_.assign(numMIs_, nullptr);   // (1.12.153)
    outPriced_.assign(numMIs_, 0); outChgLat_.assign(numMIs_, 0); outPricedApplied_.assign(numMIs_, 0); outChgLatApplied_.assign(numMIs_, 0);
    outRd_.assign(numMIs_, 0); outWr_.assign(numMIs_, 0); outRdApplied_.assign(numMIs_, 0); outWrApplied_.assign(numMIs_, 0);
    sumLat_.assign(numMIs_, 0); cntLat_.assign(numMIs_, 0);
    lastValue_.assign(kPriceKinds * (size_t)numMIs_, 0);   // (1.12.189): a price slot per interface and kind
    miTicksPerCycle_.assign(numMIs_, ticksPerCycle_);   // 1.12.18: host interfaces carry their own clock
    /* (1.12.144): the per-channel replay (see Chan in the header). Only for DDR5, the organisation it was validated on: a
     * DDR5 channel is a separate DIMM sub-channel with its own chips, so a one-channel instance keeps every chip's
     * density and organisation. A GDDR6 device holds both channels on one die (its density counts them), and other
     * standards are not validated: they keep the single instance. */
    /* (1.12.189): the closed-loop replay holds a core's next access until an earlier one completes, which can be on the
     * other channel: it runs the single instance */
    if (cutMode_ && !hostOnly_ && dimpl == "DDR5" && counts_.size() > 1 && counts_[0] == 2 && !(getenv("PIMID_REPLAY_SERIAL") && atoi(getenv("PIMID_REPLAY_SERIAL"))) && !clOn() && !relayOn_ && !zinfo->hierarchy.pumCommand) {
        YAML::Node one = YAML::Clone(config);
        one["MemorySystem"]["DRAM"]["org"]["channel"] = 1;
        uint64_t stride = 1;
        for (int i = 1; i <= rowIdx_; i++) stride *= (uint64_t)std::max(1, counts_[i]);
        stride = (stride * colCount_) << txBits_;
        chans_.resize(2);
        for (int c = 0; c < 2; c++) {
            Chan& K = chans_[c];
            K.fe = Ramulator::Factory::create_frontend(one);
            K.sys = Ramulator::Factory::create_memory_system(one);
            K.fe->connect_memory_system(K.sys);
            K.sys->connect_frontend(K.fe);
            if (stripCons_) stripCons_(K.sys->get_ifce<Ramulator::IDRAM>());
            K.addrOffset = (uint64_t)c * stride;
            if (K.sys->get_tCK() != tck) panic("DramEpochReplay %s: channel instance tCK %.4f != %.4f", name, K.sys->get_tCK(), tck);
        }
        info("[mem] %s: the two channels are replayed on two host threads, one Ramulator2 instance each [(1.12.144): host speed]", name);
    }
    {   /* (1.14.22): at a chip split a PE line costs the chip's column commands (the rank's count is the host's) */
        char peNote[96] = "";
        if (chipSplit_) snprintf(peNote, sizeof(peNote), " (the host's; a PE line costs %u at its chip)", peBursts_);
        info("[mem] %s: DRAM epoch replay armed: Ramulator2 from %s, tCK %.4f ns = %.4f DRAM cycles per core cycle, %u interfaces, %u column commands per line%s [1.11.98]",
             name, configFile.c_str(), tck, ticksPerCycle_, numMIs_, burstsPerLine_, peNote);
    }
}

/* (1.14.21): the request is done: its row, with the coordinates the controller decoded and the tick it completed */
void DramEpochReplay::traceDone(uint64_t id, uint64_t doneTick) {
    auto ti = traceOpen_.find(id);
    if (ti == traceOpen_.end()) return;
    const TraceRow& t = ti->second;
    char who[24];
    if (t.host) snprintf(who, sizeof(who), "h%u", t.src); else snprintf(who, sizeof(who), "%u", t.src);
    /* the PE-observed latency of this access (its cycles), when the PE interface has noted it: the data is back at the PE at the
     * request's stamp plus that; -1 when it was not noted (it is noted when the access returns, before the controller completes) */
    double peNs = -1.0;
    {
        std::lock_guard<std::mutex> g(tracePeMx_);
        auto pe = tracePe_.find(((uint64_t)t.core << 40) | (t.pseq & ((1ull << 40) - 1)));
        if (pe != tracePe_.end() && t.pseq) {
            const double tpc = (t.mi < miTicksPerCycle_.size()) ? miTicksPerCycle_[t.mi] : ticksPerCycle_;
            peNs = ((double)t.injTick + (double)pe->second * tpc) * traceTckNs_;
            tracePe_.erase(pe);
        }
    }
    char line[384];
    snprintf(line, sizeof(line), "%.3f,%.3f,%llu,%c,0x%llx,%d,%d,%d,%d,%d,%d,%s,%llu,%.3f,%.3f,%d\n", t.injTick * traceTckNs_, t.tick * traceTckNs_, (unsigned long long)t.tick,
            t.wr ? 'W' : 'R', (unsigned long long)t.addr, t.c[0], t.c[1], t.c[2], t.c[3], t.c[4], t.c[5], who, (unsigned long long)t.seq,
            doneTick * traceTckNs_, peNs, t.roi ? 1 : 0);
    /* the rows are written in the order the requests entered the controller (seq): a row waits here for the ones before it */
    traceDoneRows_[t.seq] = line;
    while (!traceDoneRows_.empty() && traceDoneRows_.begin()->first == traceNext_) {
        fputs(traceDoneRows_.begin()->second.c_str(), traceF_);
        traceDoneRows_.erase(traceDoneRows_.begin());
        ++traceNext_;
    }
    if (!traceGz_) fflush(traceF_);   // plain file: every row is on disk at once; compressed: at the dump
    traceRows_++; if (t.roi) traceRoiRows_++;
    traceOpen_.erase(ti);
}

/* (1.14.21): the trace's rows so far reach the file: at every statistics dump, after the controller drained */
void DramEpochReplay::traceFlush() {
    if (!traceF_) return;
    for (auto& kv : traceDoneRows_) { fputs(kv.second.c_str(), traceF_); traceNext_ = kv.first + 1; }   // rows behind a request still in flight
    traceDoneRows_.clear();
    fprintf(traceF_, "# rows %llu, inside the ROI %llu, still in flight %zu (written at a statistics dump; the last such line is the total)\n",
            (unsigned long long)traceRows_, (unsigned long long)traceRoiRows_, traceOpen_.size());
    if (traceRows_ >= kTraceRowMax) fprintf(traceF_, "# the trace stopped at its limit of %llu requests: later requests are missing\n", (unsigned long long)kTraceRowMax);
    fflush(traceF_);
#ifdef PIMID_TRACE_GZ
    if (traceGzCookie_) ((TraceGz*)traceGzCookie_)->flushBlock();
#endif
}

DramEpochReplay::~DramEpochReplay() { if (traceF_) { fprintf(traceF_, "# rows %llu, inside the ROI %llu, still in flight %zu\n", (unsigned long long)traceRows_, (unsigned long long)traceRoiRows_, traceOpen_.size()); fclose(traceF_); } }

uint32_t DramEpochReplay::idleServiceCycles(uint64_t hz, double* burstNs, double* refreshNs) const {
    Ramulator::IDRAM* rd = sys_->get_ifce<Ramulator::IDRAM>();
    if (!rd || !rd->m_timings.contains("nBL") || !rd->m_timings.contains("tCK_ps")) panic("DramEpochReplay %s: memory.idle_reference: service: the part names no nBL or tCK_ps", name_.c_str());
    const double tck = rd->m_timing_vals("tCK_ps") / 1000.0;
    *burstNs = (double)burstsPerLine_ * rd->m_timing_vals("nBL") * tck;
    *refreshNs = (partRfc_ && partRefi_) ? (double)partRfc_ * (double)partRfc_ / (2.0 * (double)partRefi_) * tck : 0.0;
    return (uint32_t)std::lround((*burstNs + *refreshNs) * (double)hz / 1e9);
}
uint32_t DramEpochReplay::addHostInterface(uint64_t hostFreqHz) {
    /* 1.12.18: see the header. The interface's latency is
     * measured in DRAM ticks and returned in its own (host) cycles. */
    const double tck = sys_->get_tCK();
    const double tpc = (hostFreqHz > 0 && tck > 0.0) ? (1e9 / (double)hostFreqHz) / tck : 0.0;
    if (!(tpc > 0.0)) panic("DramEpochReplay %s: no host clock for the host interface (%lu Hz)", name_.c_str(), (unsigned long)hostFreqHz);
    futex_lock(&lock_);
    if (hostMis_ == 0) hostMi0_ = numMIs_;
    else if (hostMi0_ + hostMis_ != numMIs_) panic("DramEpochReplay %s: host interfaces must be numbered contiguously", name_.c_str());
    const uint32_t mi = numMIs_++;
    hostMis_++;
    sumLat_.push_back(0); cntLat_.push_back(0); for (uint32_t k = 0; k < kPriceKinds; k++) lastValue_.push_back(0);   // (1.12.189): its price slots
    miTicksPerCycle_.push_back(tpc);
    miRd_.push_back(nullptr); miWr_.push_back(nullptr);   // 1.12.18
    miPriced_.push_back(nullptr); miChgLat_.push_back(nullptr);   // (1.12.153)
    outPriced_.push_back(0); outChgLat_.push_back(0); outPricedApplied_.push_back(0); outChgLatApplied_.push_back(0);
    outRd_.push_back(0); outWr_.push_back(0); outRdApplied_.push_back(0); outWrApplied_.push_back(0);
    futex_unlock(&lock_);
    info("[mem] %s: host memory interface %u joined the replay (%s): host clock %.1f MHz = %.4f DRAM cycles per host cycle; its requests carry source_id 1 and the controller splits their row hits/misses/conflicts and activates [1.12.18]",
         name_.c_str(), mi, hostOnly_ ? "host-only instance" : "the device's instance: the shared array, interfaces after the device's",
         (double)hostFreqHz / 1e6, tpc);
    if (!hostOnly_ && hostFreqHz != coreFreqHz_ && pimidClkScaled()) {   // (1.12.277): per-clock-domain phases (zsim.h)
        info("[mem] %s: the host clock (%.1f MHz) differs from this replay's clock (%.1f MHz, the device elements'): the two advance one "
             "stretch of time per phase (%u device and %u host cycles), and a host record joins the device's axis scaled by the "
             "clocks' ratio, so host and device requests reach the shared array at their own times [(1.12.277)]",
             name_.c_str(), (double)hostFreqHz / 1e6, (double)coreFreqHz_ / 1e6, pimidPlDev(), zinfo->phaseLength);
    }
    /* (1.12.272): see init.cpp (a no-offload run is replayed on the host clock). (1.14.0): a panic, earlier a note: an offload
     * co-simulation with two clocks has per-clock-domain phases (init.cpp) and a no-offload run replays on the host's, so no
     * configuration reaches this; a host record placed unscaled on another clock's replay would misplace the host's requests */
    if (!hostOnly_ && hostFreqHz != coreFreqHz_ && !pimidClkScaled())
        panic("[mem] %s: the host clock (%.1f MHz) differs from this replay's clock (%.1f MHz, the device elements') without per-clock-domain "
              "phases: no configuration should reach this (an offload co-simulation with two clocks sets them; a run without an offload "
              "replays on the host clock); please report it with the run's YAML [(1.14.0)]",
              name_.c_str(), (double)hostFreqHz / 1e6, (double)coreFreqHz_ / 1e6);
    return mi;
}

void DramEpochReplay::bindCounters(uint32_t mi, Counter* rd, Counter* wr, Counter* priced, Counter* chargedLat) {   // 1.12.18
    futex_lock(&lock_);
    if (mi < numMIs_) { miRd_[mi] = rd; miWr_[mi] = wr; miPriced_[mi] = priced; miChgLat_[mi] = chargedLat; }
    futex_unlock(&lock_);
}

/* 1.12.18: take the requests found outside the
 * ROI out of the bound interface counters (the rd/wr the power model and
 * McPAT read), once each; finalize runs at every statistics dump. */
void DramEpochReplay::applyOutside() {
    for (uint32_t m = 0; m < numMIs_; m++) {
        const uint64_t dr = outRd_[m] - outRdApplied_[m], dw = outWr_[m] - outWrApplied_[m];
        if (dr && miRd_[m]) { miRd_[m]->atomicInc((uint64_t)0 - dr); outRdApplied_[m] += dr; }
        if (dw && miWr_[m]) { miWr_[m]->atomicInc((uint64_t)0 - dw); outWrApplied_[m] += dw; }
        /* (1.12.153): the charged view of the same requests (a device interface's replayPriced / replayLat) */
        const uint64_t dp = outPriced_[m] - outPricedApplied_[m], dl = outChgLat_[m] - outChgLatApplied_[m];
        if (dp && miPriced_[m]) { miPriced_[m]->atomicInc((uint64_t)0 - dp); outPricedApplied_[m] += dp; }
        if (dl && miChgLat_[m]) { miChgLat_[m]->atomicInc((uint64_t)0 - dl); outChgLatApplied_[m] += dl; }
    }
}

void DramEpochReplay::initStats(AggregateStat* parentStat) {
    AggregateStat* s = new AggregateStat();
    s->init(name_.c_str(), hostOnly_ ? "DRAM epoch replay (1.12.18): the decoupled host memory's controller replayed per epoch"
                                     : "DRAM epoch replay: the device controller replayed per epoch");
    profRequests_.init("ctrlRequests", "Device DRAM requests replayed through the controller"); s->append(&profRequests_);
    profEpochs_.init("epochs", "Epochs replayed"); s->append(&profEpochs_);
    profReads_.init("reads", "Replayed reads"); s->append(&profReads_);
    profWrites_.init("writes", "Replayed writes"); s->append(&profWrites_);
    /* (1.14.20) the PuM traffic counters are dumped only by a command-model PuM cell, so a non-PuM run's dump is unchanged */
    if (pumCell_) {
        profPumReads_.init("pumReads", "PuM copy/transposition lines replayed in the statistics window (not PE-MI requests; 1.14.20)"); s->append(&profPumReads_);
        profPumWrites_.init("pumWrites", "PuM copy/transposition writes replayed in the statistics window (1.14.20)"); s->append(&profPumWrites_);
        profRoiWin_.init("roiWindow", "1 = the statistics window opened at roi_begin, 0 = no ROI (the counters above are not a window; 1.14.20)"); s->append(&profRoiWin_);
    }
    profLatSum_.init("latencySum", "Sum of measured request latencies (core cycles; mean = latencySum / requests)"); s->append(&profLatSum_);
    profUnserved_.init("unserved", "Requests still in flight at the drain bound (should be 0)"); s->append(&profUnserved_);
    profRowHits_.init("ctrlRowHits", "Controller row hits (Ramulator2 totals over the replayed run; 1.12.18: the device interfaces only when host interfaces joined, see hostRow*)"); s->append(&profRowHits_);
    profRowMisses_.init("ctrlRowMisses", "Controller row misses (a closed bank)"); s->append(&profRowMisses_);
    profRowConflicts_.init("ctrlRowConflicts", "Controller row conflicts (another row open: precharge + activate)"); s->append(&profRowConflicts_);
    profRefreshes_.init("ctrlRefreshes", "Refresh commands the controller issued over the replayed run (measured background)"); s->append(&profRefreshes_);
    if (pdOn_) {   // 1.12.19
        profPdCycles_.init("ctrlPdUnitCycles", "Replayed DRAM cycles x power-down units spent in precharge power-down (ROI window)"); s->append(&profPdCycles_);
        profPdUnits_.init("ctrlPdUnits", "Power-down units (ranks, or channels without a rank level) of the replayed controller"); s->append(&profPdUnits_);
        profPdExits_.init("ctrlPdExits", "Power-down exits in the ROI window (each delays the next command by tXP)"); s->append(&profPdExits_);
    }
    profTicks_.init("ctrlTicks", "DRAM clock cycles the controller was replayed for"); s->append(&profTicks_);
    profIdleTicks_.init("ctrlIdleTicks", "Replayed DRAM cycles with no request in flight (measured idle)"); s->append(&profIdleTicks_);
    profChannelsUsed_.init("ctrlChannelsUsed", "Channels of the device that received replayed requests"); s->append(&profChannelsUsed_);
    profMaxChanPermille_.init("ctrlMaxChannelPermille", "The busiest channel's share of the replayed requests (per mille)"); s->append(&profMaxChanPermille_);
    profPriced_.init("priced", "Interface accesses priced at the previous epoch's replayed service latency"); s->append(&profPriced_);
    profBootstrap_.init("bootstrap", "Interface accesses priced by the analytical service (no replayed epoch yet)"); s->append(&profBootstrap_);
    profRecReads_.init("reconciledAccesses", "Accesses a core waited for (reads, blocking stores; replay- or bootstrap-priced) whose measured - charged latency went to the core's balance (ROI)"); s->append(&profRecReads_);   // (1.12.189)
    profRecCycles_.init("reconciledCycles", "Cycles the reconciliation added to the cores as delays at the phase barrier (ROI)"); s->append(&profRecCycles_);
    profRecRefund_.init("reconcileRefunds", "Cycles of over-charge refunded: taken off the cores' later charges (ROI)"); s->append(&profRecRefund_);
    profRecPending_.init("reconcilePending", "Positive balance not applied at the dump (cycles)"); s->append(&profRecPending_);
    profRecPendingMax_.init("reconcilePendingMax", "The largest one core's positive balance not applied at the dump (cycles; the run time includes it)"); s->append(&profRecPendingMax_);
    profRecCharged_.init("reconciledCharged", "Sum of the charges of the reconciled accesses before any refund (cycles; reconcileRefunds cannot exceed it)"); s->append(&profRecCharged_);
    profRoiTail_.init("ctrlRoiTailTicks", "DRAM cycles past the window's close at which the ROI's last access a core waited for completed (0: within the window)"); s->append(&profRoiTail_);
    profRoiDrain_.init("ctrlRoiDrainTicks", "DRAM cycles past the window's close at which the ROI's last request completed (writebacks and posted stores drain after the cores; 0: within the window)"); s->append(&profRoiDrain_);
    profActivates_.init("ctrlActivates", "ACT commands the replayed controller issued (ROI; refresh-forced re-opens included; 1.12.18: the device interfaces only, see hostActivates)"); s->append(&profActivates_);   // 1.12.18
    if (sys_) { uint64_t w = 0, o = 0; bankTracked_ = sys_->pimid_bank_open_totals(w, o); }   // 1.12.18
    if (bankTracked_) {
        profBankOpenCycles_.init("bankOpenCycles", "Replayed DRAM cycles x units with a bank open (ROI; b / 4 c)"); s->append(&profBankOpenCycles_);
        profBankOpenWindow_.init("bankOpenWindow", "Replayed DRAM cycles x units sampled (the window bankOpenCycles is a fraction of)"); s->append(&profBankOpenWindow_);
    }
    /* 1.12.18 */
    profORequests_.init("outsideRequests", "Device requests stamped after the ROI end: replayed (controller state), NOT priced, not in any count above"); s->append(&profORequests_);
    profOReads_.init("outsideReads", "Device reads stamped after the ROI end (not priced)"); s->append(&profOReads_);
    profOWrites_.init("outsideWrites", "Device writes stamped after the ROI end (not priced)"); s->append(&profOWrites_);
    profORowHits_.init("outsideRowHits", "Row hits of the requests outside the ROI (device and host)"); s->append(&profORowHits_);
    profORowMisses_.init("outsideRowMisses", "Row misses of the requests outside the ROI"); s->append(&profORowMisses_);
    profORowConflicts_.init("outsideRowConflicts", "Row conflicts of the requests outside the ROI"); s->append(&profORowConflicts_);
    profOActivates_.init("outsideActivates", "ACT commands issued for device requests outside the ROI (not priced)"); s->append(&profOActivates_);
    profOHostReads_.init("outsideHostReads", "Host reads stamped after the ROI end (not priced)"); s->append(&profOHostReads_);
    profOHostWrites_.init("outsideHostWrites", "Host writes stamped after the ROI end (not priced)"); s->append(&profOHostWrites_);
    profOHostActivates_.init("outsideHostActivates", "ACT commands issued for host requests outside the ROI (not priced)"); s->append(&profOHostActivates_);
    if (hostMis_ > 0) {   // 1.12.18
        profHRequests_.init("hostRequests", "Host DRAM requests replayed through the controller (the ctrl* request/row/activate counters above exclude them)"); s->append(&profHRequests_);
        profHReads_.init("hostReads", "Replayed host reads"); s->append(&profHReads_);
        profHWrites_.init("hostWrites", "Replayed host writes (dirty writebacks)"); s->append(&profHWrites_);
        profHLatSum_.init("hostLatencySum", "Sum of measured host request latencies (HOST cycles; mean = hostLatencySum / hostRequests)"); s->append(&profHLatSum_);
        profHRLatSum_.init("hostReadLatencySum", "Sum of measured host READ latencies (HOST cycles; mean = hostReadLatencySum / hostReads; a writeback holds no core)"); s->append(&profHRLatSum_);   // (1.12.189)
        profHRowHits_.init("hostRowHits", "Controller row hits of the host requests"); s->append(&profHRowHits_);
        profHRowMisses_.init("hostRowMisses", "Controller row misses of the host requests (a closed bank)"); s->append(&profHRowMisses_);
        profHRowConflicts_.init("hostRowConflicts", "Controller row conflicts of the host requests (another row open)"); s->append(&profHRowConflicts_);
        profHActivates_.init("hostActivates", "ACT commands issued for host requests (ROI; refresh-forced re-opens included)"); s->append(&profHActivates_);
        profHPriced_.init("hostPriced", "Host accesses priced at the previous epoch's replayed service latency"); s->append(&profHPriced_);
        profHBootstrap_.init("hostBootstrap", "Host accesses priced by the analytical bootstrap (no replayed epoch yet)"); s->append(&profHBootstrap_);
    }
    parentStat->append(s);
    if (clOn() && zinfo && zinfo->cores) {   // (1.14.26): one banner line when closed-loop replay has an out-of-order core
        static bool capBannerSaid = false;
        if (!capBannerSaid) {
            bool hasOoo = false;
            for (uint32_t i = 0; i < zinfo->numCores; i++)
                if (zinfo->cores[i] && zinfo->cores[i]->asOOOCore() != nullptr) { hasOoo = true; break; }
            if (hasOoo) {
                capBannerSaid = true;
                info("[mem] DRAM settlement cap: %s (simulation.dram_settlement_cap: %s) [(1.14.26)]",
                     capOn_ ? "out-of-order cores' balance bounded by their outstanding request union"
                            : "none (unbounded, as 1.14.25)",
                     capOn_ ? "outstanding" : "none");
            }
        }
    }
}

uint64_t DramEpochReplay::composeAddr(uint32_t unit, uint32_t slot, uint64_t row, uint64_t lineAddr, uint32_t* chOut, int chipSel, bool peCol) {
    const auto& h = zinfo->hierarchy;
    const HierPos pos = unitToHierPos(unit, h.placementLevel, h.subarraysPerBank, h.banksPerBG,
                                      h.bgPerChip, h.chipsPerRank, h.ranksPerChannel);
    const uint64_t nch = (uint64_t)std::max(1, counts_[0]);
    /* Channel: HBM folds its channels into chips_per_rank (the chip IS the
     * channel); the DDR/LPDDR/GDDR classes carry the channel above the rank.
     * (1.12.254): at the CHANNEL and LOGIC_DIE placements the unit IS a channel
     * (one placement unit per channel; the base-die elements front the
     * stack's channels), and unitToHierPos decodes it into the channel or
     * system field, not the chip. Reading the chip there gave 0 for every
     * unit, so every replayed request of those placements went to channel 0. */
    const uint64_t chSel = (h.placementLevel == 6) ? (uint64_t)pos.system
                         : (h.placementLevel == 5) ? (uint64_t)pos.channel
                         : (uint64_t)(foldedChannels_ ? pos.chip : pos.channel);
    const uint64_t ch = chSel % nch;
    /* Bank index inside the channel: (rank, bank group, bank) of the unit plus
     * the interface's slot inside it (a unit coarser than a bank spans
     * rowSlotsPerUnit banks). Chips of a DDR rank work in lock step, so the
     * chip index names no separate Ramulator bank. */
    const uint64_t bpg = std::max(1u, h.banksPerBG), bgc = std::max(1u, h.bgPerChip);
    /* 1.12.18: at a chip split the chip names its own Ramulator rank (chips_ = 1 otherwise: unchanged) */
    const uint64_t chip = chipSplit_ ? (uint64_t)((chipSel >= 0) ? (uint32_t)chipSel : pos.chip) % chips_ : 0;
    uint64_t flat = (((uint64_t)(foldedChannels_ ? 0 : pos.rank) * chips_ + chip) * bgc + (uint64_t)pos.bank_group) * bpg + (uint64_t)pos.bank + slot;
    flat %= banksPerChannel_;
    /* Mixed radix in ChRaBaRoCo order: channel, levels 1..row-1, row, column. */
    uint64_t addr = ch;
    std::vector<uint64_t> lv((size_t)rowIdx_, 0);
    for (int i = rowIdx_ - 1; i >= 1; i--) { const uint64_t c = (uint64_t)std::max(1, counts_[i]); lv[i] = flat % c; flat /= c; }
    for (int i = 1; i < rowIdx_; i++) addr = addr * (uint64_t)std::max(1, counts_[i]) + lv[i];
    uint64_t compRow = row;
    static const bool unitLocalRows = []() {
        const char* e = std::getenv("PIMID_PAGE_ROWS");
        return !e || !e[0] || std::strcmp(e, "address") != 0;
    }();
    const uint32_t subCnt = std::max<uint32_t>(1, h.subarraysPerBank);
    const uint64_t rps = std::max<uint64_t>(1, (uint64_t)std::max(1, counts_[rowIdx_]) / (uint64_t)subCnt);
    if (!hostOnly_ && h.placementLevel == 0 && subCnt > 1 && unitLocalRows) {
        /* (1.14.19) At SUBARRAY placement under touch_order/address_free, each
         * unit is one subarray and row is that unit's local row; place it in
         * the unit's own subarray of the bank in both serial and parallel so
         * units of one bank do not alias onto subarray 0 and conflict on the
         * bank's row buffer. */
        const uint64_t sub = (uint64_t)std::max(0, pos.subarray) % (uint64_t)subCnt;
        if (row >= rps && pimid::debugChecks()) {
            subRowWrap_.fetch_add(1, std::memory_order_relaxed);
            if (roiMarked_) subRowWrapRoi_.fetch_add(1, std::memory_order_relaxed);
        }
        compRow = sub * rps + (row % rps);
    }
    addr = addr * (uint64_t)std::max(1, counts_[rowIdx_]) + (compRow % (uint64_t)std::max(1, counts_[rowIdx_]));
    /* (1.14.22): a PE line at a chip split is peBursts_ column commands of ONE chip, each peColBits_ wide: its first column is the
     * line's place in the chip's row (the row holds peRowCols_ of them, the line starting on a multiple of peBursts_), and the
     * replayed column index is that times the chip columns one PE column command spans (peStep_ >> txBits_). With one command
     * per line (peBursts_ 1: outside a chip split, or an internal path as wide as the line) the column is the rank's, as before. */
    const bool peChipCol = peCol && chipSplit_ && peBursts_ > 1;
    const uint64_t col = peChipCol ? ((((lineAddr << lineBits_) >> peColBits_) % peRowCols_) * (peStep_ >> txBits_))
                                   : (((lineAddr << lineBits_) >> txBits_) % colCount_);
    addr = addr * colCount_ + col;
    if (chOut) *chOut = (uint32_t)ch;
    return addr << txBits_;
}

static thread_local uint32_t t_recUnit = ~0u;   // (1.14.27): the PE record's target unit
static const uint64_t kDrainIdleBound = 50000000ull;
static thread_local bool t_recNet = false, t_recJoin = false; static thread_local uint64_t t_joinSeq = 0;
void DramEpochReplay::setNet(bool on, bool join) { t_recNet = on; t_recJoin = on && join; t_joinSeq = 0; }
void DramEpochReplay::endNet() { t_recNet = false; t_recJoin = false; }
static thread_local const DramEpochReplay::NetLeg* t_stage = nullptr; static thread_local bool t_stageTaken = false;
void DramEpochReplay::setStage(const NetLeg* l) { t_stage = l; t_stageTaken = false; }
bool DramEpochReplay::stageTaken() { return t_stageTaken; }
/* a released access enters the network. All under lock_ */
void DramEpochReplay::netRequest(const Waiting& w) {
    auto it = netAcc_.find(w.r.ns);
    it->second.w = w; it->second.rel = curTick_; netOut_++; netN_++;
    const NetLeg& l = it->second.l;
    netSend_(w.r.ns, false, l.src, l.dst, l.ctrl != 0, l.tagReq, devOf(curTick_));
    netNext_ = std::min(netNext_, curTick_ + 1);
}
/* the controller is done with it at `tick` (a store: has taken it): its reply goes back */
void DramEpochReplay::netReply(uint64_t ns, uint64_t tick, bool posted) {
    auto it = netAcc_.find(ns);
    if (it == netAcc_.end()) return;
    it->second.posted = posted; netOut_++;
    const NetLeg& l = it->second.l;
    if (l.rmsg) { netSend_(ns, true, l.dst, l.src, l.rctrl != 0, l.tagResp, devOf(tick)); netNext_ = std::min(netNext_, tick); }
    else { const uint64_t e = tick + (uint64_t)std::ceil((double)l.lr * ticksPerCycle_); netFix_.emplace(e, ns); netNext_ = std::min(netNext_, e); }
}
/* its reply is there: the core goes on, and the access is settled */
void DramEpochReplay::netDone(uint64_t ns) {
    auto it = netAcc_.find(ns);
    if (it == netAcc_.end()) return;
    const NetAcc n = it->second; netAcc_.erase(it);
    const Rec& r = n.w.r;
    const double tpc = (r.mi < miTicksPerCycle_.size()) ? miTicksPerCycle_[r.mi] : ticksPerCycle_;
    const uint64_t ticks = std::max<uint64_t>(1, curTick_ - std::min(curTick_, n.rel)) + n.w.late;
    auto a = acc_.find(n.w.epoch);
    recDone(a, r.core, r.mi, r.wr != 0, r.hold != 0, n.w.out, r.boot != 0, (uint64_t)((double)ticks / tpc + 0.5), r.chg + n.l.lq + n.l.lr, curTick_, r.dmab, r.seq, false);
    const bool roi = !n.w.out && roiMarked_;
    if (roi && curTick_ > lastHeldDone_) lastHeldDone_ = curTick_;
    auto k = cl_.find(r.core);
    if (k != cl_.end()) {
        if (k->second.out) k->second.out--;
        if (n.w.ife && k->second.outI) k->second.outI--;
        liveDone(r.core, r.seq);
        if (!r.dmab) { k->second.lastDoneT = curTick_; k->second.lastChgEndS = k->second.pendChgEndS;
                       if (roi) { k->second.roiDoneT = curTick_; k->second.roiChgEndS = k->second.pendChgEndS; } }
        if (n.w.line && k->second.line.on) k->second.line.ended(r.tag - 1, lineExtra((double)ticks / tpc, r.chg + n.l.lq + n.l.lr, r.ref), r.ref1024);
        clRelease(k->second);
    }
    if (!n.posted && a != acc_.end() && a->second.pend > 0 && --a->second.pend == 0 && a->second.fed) finalizeEpoch(n.w.epoch);
}
/* the network up to the controller's clock */
void DramEpochReplay::netStep() {
    netEnds_.clear();
    const double at = netRun_(devOf(curTick_), netEnds_);
    netNext_ = at < 1e17 ? std::max(curTick_ + 1, roiTick0_ + (uint64_t)std::ceil(at * ticksPerCycle_ - 1e-6)) : ~0ull;
    for (const NetEnd& e : netEnds_) {
        if (netOut_) netOut_--;
        if (e.reply) { netDone(e.id); continue; }
        auto it = netAcc_.find(e.id);
        if (it == netAcc_.end()) continue;
        Waiting w = it->second.w;
        w.id = nextId_++; w.feed = curTick_; w.target = curTick_;
        feedWaiting(w);
    }
    while (!netFix_.empty() && netFix_.begin()->first <= curTick_) { const uint64_t ns = netFix_.begin()->second; netFix_.erase(netFix_.begin()); if (netOut_) netOut_--; netDone(ns); }
    if (!netFix_.empty()) netNext_ = std::min(netNext_, netFix_.begin()->first);
}
uint64_t DramEpochReplay::joinSeq() { return t_joinSeq; }
bool DramEpochReplay::joinArrive(uint32_t core, uint64_t seq, double at) {
    futex_lock(&lock_);
    auto it = joinRec_.find(std::make_pair(core, seq));
    if (it == joinRec_.end()) { futex_unlock(&lock_); return false; }
    const Rec r = it->second.first; const uint64_t ep = it->second.second; joinRec_.erase(it);
    const uint64_t target = roiTick0_ + (uint64_t)std::ceil(std::max(0.0, at * ticksPerCycle_ - 1e-6));
    if (target < curTick_) joinLate_++;
    tickTo(target);
    const bool out = (closeArmed_ && roiTick0_ + (uint64_t)((double)r.stamp * ticksPerCycle_) > closeTick_) || r.tail;   // by its own stamp, as every record
    if (out) pastEndRecs_++;
    auto a = acc_.find(ep); if (a != acc_.end()) a->second.pend++;   // its epoch, while that is open, ends with it too; a closed one takes no more
    Waiting w{r, a != acc_.end() ? ep : ~0ull, std::max(target, curTick_), out, 0, nextId_++, curTick_};
    joinN_++;
    feedWaiting(w);
    futex_unlock(&lock_);
    return true;
}
void DramEpochReplay::joinRun(double until, std::vector<JoinDone>& out) {
    futex_lock(&lock_);
    const bool open = !(until < 1e17);   // no limit but the next end: the drain's bound on ticks without progress
    const uint64_t to = open ? curTick_ + kDrainIdleBound : roiTick0_ + (uint64_t)std::max(0.0, until * ticksPerCycle_);
    while (joinDone_.empty() && curTick_ < to) tickOnce();
    out.insert(out.end(), joinDone_.begin(), joinDone_.end()); joinDone_.clear();
    futex_unlock(&lock_);
}
void DramEpochReplay::joinAdvance(double until) {
    if (!joinSeen_) return;
    futex_lock(&lock_);
    const uint64_t to = (until < 1e17) ? std::min(fedEnd_, roiTick0_ + (uint64_t)std::max(0.0, until * ticksPerCycle_)) : fedEnd_;
    while (joinDone_.empty() && curTick_ < to) tickOnce();   // an access of the loop that ends on the way is the loop's next event
    futex_unlock(&lock_);
}
void DramEpochReplay::joinFeedAll() {
    if (!sys_ || !clOn() || !roiMarked_ || settled_) return;
    futex_lock(&lock_);
    keepHist_ = true; armClose(true);
    while (!pending_.empty()) { const uint64_t ep = pending_.begin()->first; replayEpoch(ep); pending_.erase(ep); pendNe_.erase(ep); }
    futex_unlock(&lock_);
}
void DramEpochReplay::serveNote(uint32_t unit, uint64_t issue, uint64_t done, bool wr) {   // under lock_
    if (unit >= (1u << 20)) return;
    if (serve_.size() <= unit) serve_.resize(unit + 1);
    Serve& q = serve_[unit];
    Serve* t[2] = {&q, &serveAll_};
    if (wr) {   // a write waits in the controller's queue while reads are served: only two in a row show its service
        if (issue < q.last && q.lastW && done > q.last && !serveRefresh_(q.last, done))
            for (Serve* s : t) { s->sW += (double)(done - q.last); s->nW += 1.0; if (s->nW > 4096.0) { s->sW *= 0.5; s->nW *= 0.5; } }
    } else for (Serve* s : t) {
        if (issue >= q.last) { if (serveRefresh_(issue, done)) continue; s->sL += (double)(done - issue); s->nL += 1.0; if (s->nL > 4096.0) { s->sL *= 0.5; s->nL *= 0.5; } }
        else if (done >= q.last) { if (serveRefresh_(q.last, done)) continue; s->sS += (double)(done - q.last); s->nS += 1.0; if (s->nS > 4096.0) { s->sS *= 0.5; s->nS *= 0.5; } }
    }
    if (done >= q.last) { q.last = done; q.lastW = wr; }
}
bool DramEpochReplay::serveWr(uint32_t unit, double& serve, uint32_t& ch, double& cap, double& hi, double& lo) {
    double rs = 0.0, l = 0.0, a = 0.0, b = 0.0;
    if (!sys_ || !serveOf(unit, rs, l, a, b)) return false;
    futex_lock(&lock_);
    if (!wrRead_) {   // the controller's own report of its live sizes
        wrRead_ = true; const std::string ci = sys_->pimid_controller_info(); unsigned n = 0; float h = 0.0f, w = 0.0f;
        const size_t i = ci.find("write buffer "), j = ci.find("high watermark ");
        if (i != std::string::npos && j != std::string::npos && sscanf(ci.c_str() + i, "write buffer %u", &n) == 1
            && sscanf(ci.c_str() + j, "high watermark %f, low watermark %f", &h, &w) == 2) { wrCap_ = n; wrHi_ = h * n; wrLo_ = w * n; }
    }
    const Serve none; const Serve& q = unit < serve_.size() ? serve_[unit] : none;
    const Serve& s = q.nW >= 16.0 ? q : serveAll_;
    serve = s.nW >= 16.0 ? s.sW / s.nW / ticksPerCycle_ : rs;
    composeAddr(unit, 0, 0, 0, &ch);
    cap = wrCap_; hi = wrHi_; lo = wrLo_;
    futex_unlock(&lock_);
    return cap > 0.0;
}
bool DramEpochReplay::serveOf(uint32_t unit, double& serve, double& idle, double& rfc, double& refi) {
    futex_lock(&lock_);
    const Serve none; const Serve& q = unit < serve_.size() ? serve_[unit] : none;
    const Serve& s = q.nS >= 16.0 ? q : serveAll_; const Serve& l = q.nL >= 4.0 ? q : serveAll_;
    const bool ok = s.nS >= 16.0 && l.nL >= 4.0 && ticksPerCycle_ > 0.0;
    if (ok) { serve = s.sS / s.nS / ticksPerCycle_; idle = l.sL / l.nL / ticksPerCycle_; rfc = (double)serveRfc_ / ticksPerCycle_; refi = (double)serveRefi_ / ticksPerCycle_; }
    futex_unlock(&lock_);
    return ok;
}
void DramEpochReplay::record(uint64_t epoch, uint64_t stamp, uint32_t unit, uint32_t slot, uint64_t row,
                             uint64_t lineAddr, bool isWrite, uint32_t mi, uint32_t charged, bool tail, uint32_t core, bool holds) {
    /* 1.11.98: the window closes with the ROI, as every other counter does
     * (post-termination accesses are not counted anywhere). */
    t_lastOk = false;   // (1.12.189)
    if (zinfo->terminationConditionMet) return;
    uint32_t ch = 0;
    const uint64_t addr = composeAddr(unit, slot, row, lineAddr, &ch, -1, true);   // (1.14.22): a PE record: the chip's column granule
    t_recChg = charged;   // (1.12.153)
    t_recTail = tail;     // (1.12.181)
    t_recCore = core; t_recHold = holds ? 1 : 0;   // (1.12.189): the core, whether it waits for the access
    t_recUnit = unit;   // (1.14.27)
    recordAddr(epoch, stamp, addr, ch, isWrite, mi);
    t_recChg = 0;
    t_recTail = false;
    t_recCore = ~0u; t_recHold = 0;
    t_recUnit = ~0u;
}

static thread_local uint64_t t_lastSeqV = 0;   // (1.14.21): the sequence the thread's last record got (the request trace's key)
uint64_t DramEpochReplay::lastSeq() const { return t_lastSeqV; }
void DramEpochReplay::tracePe(uint32_t core, uint64_t seq, uint64_t latCycles) {
    std::lock_guard<std::mutex> g(tracePeMx_);
    if (tracePe_.size() < 4000000) tracePe_[((uint64_t)core << 40) | (seq & ((1ull << 40) - 1))] = latCycles;
}

/* (1.14.26) The requests each side has sent to this memory so far: a guest mark (zsim_sys_mark) prints them, so the
 * difference of two marks is a timing window's own traffic. A lock-step host request counts once. */
void DramEpochReplay::recTotals(uint64_t (&v)[4]) {
    futex_lock(&lock_);
    for (int i = 0; i < 4; i++) v[i] = recTot_[i];
    futex_unlock(&lock_);
}

void DramEpochReplay::recordAddr(uint64_t epoch, uint64_t stamp, uint64_t addr, uint32_t ch, bool isWrite, uint32_t mi, uint8_t shadow, uint32_t grp) {
    futex_lock(&lock_);
    if (!shadow) recTot_[(isHostMi(mi) ? 0 : 2) + (isWrite ? 1 : 0)]++;   // (1.14.26): see recTotals
    /* 1.12.17 cut mode: a record for an epoch the cut has already folded (a
     * core that was exempt from the cut while parked in an MPI wait) joins
     * the next unfolded epoch -- its stamp is behind the replay clock, so it
     * issues at the clock, as the shared-memory replay does with a late
     * stamp; a folded epoch is never replayed twice. */
    if (cutMode_ && anyFolded_ && epoch <= lastFolded_) { epoch = lastFolded_ + 1; late_++; }
    Rec rc{stamp, addr, mi, (uint8_t)(isWrite ? 1 : 0), ch, shadow, grp,
           (mpiHost_ && isHostMi(mi)) ? t_recSrc : ~0u, t_recChg, (uint8_t)(t_recTail ? 1 : 0)};   // (1.12.153): source, charge; (1.12.181): tail
    rc.core = t_recCore; rc.hold = t_recHold; rc.dmab = t_recDma; rc.line = t_recDma ? 1 : 0;   // (1.12.189)
    rc.unit = t_recUnit; rc.net = (t_recNet && t_recUnit != ~0u) ? 1 : 0; rc.tag = t_recTag; rc.ife = (rc.tag && one_line::fetching()) ? 1 : 0;   // (1.14.27); (1.14.72)
    /* (1.13.2): a flush's writeback. The caches issue it at the walk, and the walking core pays the flush's time: it is
     * no access a core waits for, so it reaches the controller at its own stamp, outside every core's closed loop (on a
     * core's timeline it moved with that core's unapplied balance: a continuation's flush, recorded on the first host
     * core, left that much later and held the fenced PE as long) */
    if (t_recFence) { rc.fence = t_recFence; fences_[t_recFence].n++; rc.core = ~0u; rc.hold = 0; }
    if (t_fenceNext && !isHostMi(mi) && rc.core != ~0u) { fencePend_[rc.core] = t_fenceNext; t_fenceNext = 0; }   // (1.13.2)
    if (g_repThrottle && t_recRepLine) rc.rep = 1;   // system mode: a REP string's line access (REP throttle)
    if (t_recPf && isHostMi(mi)) {
        rc.pf = 1;
        if (t_pfTag && clOn() && roiMarked_ && rc.core < kPfCores) {
            rc.pfTag = t_pfTag;
            PfShard& k = g_pfSh[rc.core];
            std::lock_guard<std::mutex> g(k.m);
            k.inst = this; k.ent[t_pfTag] = PfEnt();
        }
    }
    if (rc.hold && rc.core < kRecCores && waitTot_ && roiMarked_ && !runEndMarked_) waitAtRec_[rc.core].store(waitTot_[rc.core].load(std::memory_order_relaxed), std::memory_order_relaxed);
    if (rc.core < kRecCores && syncP_ && syncP_[rc.core].exchange(0, std::memory_order_relaxed)) rc.sync = 1;   // (1.12.189)
    if (rc.core < kRecCores && seqA_) {   // (1.12.216): see settleMark
        rc.seq = ++seqA_[rc.core]; t_lastSeqV = rc.seq;
        if (roiMarked_ && stamp > maxS_[rc.core]) maxS_[rc.core] = stamp;
        if (t_depOn && !shadow && !rc.fence) {   // (1.14.27): see loadNeeds
            rc.depOn = 1; rc.depSlack = (float)t_depSlack;
            if (t_depInst == this) rc.dep = t_depSeq;
            if (rc.hold && !rc.pf && !isWrite) { t_gotInst = this; t_gotSeq = rc.seq; t_depGot = true; }
        }
    }
    if (clOn() && roiMarked_ && rc.core != ~0u && rc.core < kRecCores) {
        /* (1.12.189): the delay applied to the core since its last record (its records from here on carry it), and a
         * refund of the core's over-charges, which lowers this access's charge */
        auto k = cl_.find(rc.core);
        if (k != cl_.end() && k->second.pendDly) { rc.dly = (int32_t)std::max<int64_t>(INT32_MIN, std::min<int64_t>(k->second.pendDly, INT32_MAX)); k->second.pendDly -= rc.dly; }
        if (rc.rep && k != cl_.end()) rc.repDlyAt = k->second.dlyTot;   // REP throttle: the delays its stamp contains
        if (rc.hold && rc.chg) {
            const uint32_t take = refTake(rc.core, (int64_t)rc.chg);
            if (take) {
                const double tu = (double)take / ovA_[rc.core].load(std::memory_order_relaxed);
                const int64_t tu1024 = (int64_t)std::llround(tu * 1024.0);
                pool_[rc.core].fetch_sub(take, std::memory_order_relaxed); used_[rc.core].fetch_add(tu1024, std::memory_order_relaxed);
                rc.ref = take; rc.refT = (float)tu; rc.ref1024 = tu1024; recRefund_ += take;
                if (k != cl_.end()) ledAdd(k->second, rc.seq, (double)tu1024 / 1024.0);   // (1.12.216)
            }
        }
    }
    if (t_recJoin && rc.net && clOn() && roiMarked_ && rc.core < kRecCores && rc.seq && !rc.fence && !settled_) {   // (1.14.27): see joinArrive
        rc.join = 1; rc.dmab = 0; joinSeen_ = true; t_joinSeq = rc.seq;
        if (CoreCL* k = clCore(rc.core)) k->net = true;
        if (rc.tag) one_line::Table::get().route(rc.core, rc.tag - 1, one_line::R_NET, rc.ref1024, stamp);
        joinRec_.emplace(std::make_pair(rc.core, rc.seq), std::make_pair(rc, epoch));
        t_lastOk = true; t_lastEp = ~0ull; t_lastIdx = 0; t_lastCore = rc.core; t_lastRef = rc.ref; t_lastStamp = stamp;
        if (ch < perChan_.size()) perChan_[ch]++;
        futex_unlock(&lock_);
        return;
    }
    if (t_stage && netSend_ && clOn() && roiMarked_ && !settled_ && !shadow && !rc.fence && rc.core < kRecCores) {   // (1.14.27): see setStage
        rc.ns = ++netId_; t_stageTaken = true;
        NetAcc n; n.l = *t_stage; netAcc_.emplace(rc.ns, n);
    }
    if (rc.tag && rc.hold && rc.core != ~0u) {   // (1.14.72): one_line.h
        one_line::Table::get().route(rc.core, rc.tag - 1, (rc.net && !rc.ns) ? one_line::R_NET : one_line::R_DRAM, rc.ref1024, stamp);
        if (roiMarked_) if (auto e = uop_line::Online::of(rc.core)) e->owe((int64_t)rc.tag - 1);
    }
    std::vector<Rec>& pv = pending_[epoch];
    pv.push_back(rc);
    if (pv.size() == 1) pendNe_.insert(epoch);
    t_lastOk = true; t_lastEp = epoch; t_lastIdx = pv.size() - 1; t_lastCore = rc.core; t_lastRef = rc.ref; t_lastStamp = stamp;   // (1.12.189)
    if (ch < perChan_.size()) perChan_[ch]++;
    futex_unlock(&lock_);
}

void DramEpochReplay::setHostPrefetch(bool on) { t_recPf = on; }
void DramEpochReplay::setHostStream(bool on) { t_recNt = on; }
void DramEpochReplay::setPrefetchTag(uint32_t tag) { t_pfTag = tag; }

void DramEpochReplay::prefetchConsumed(uint32_t tag, uint32_t core, uint64_t waitStart, uint64_t estArrival, uint64_t issueCycle) {
    if (!tag || core >= kPfCores) return;
    PfShard& k = g_pfSh[core];
    DramEpochReplay* inst = nullptr; int64_t corr = 0;
    {
        std::lock_guard<std::mutex> g(k.m);
        auto pe = k.ent.find(tag);
        if (pe == k.ent.end() || pe->second.cons) return;   // the prefetch made no replayed request (an LLC hit), or it was outside the ROI
        pe->second.cons = true; pe->second.waitStart = waitStart; pe->second.estArr = estArrival; pe->second.iss = issueCycle;
        k.ord.emplace(std::make_pair(waitStart, k.ordSeq++), tag);
        inst = k.inst;
        corr = pfDrain(k);
    }
    if (corr && inst) { futex_lock(&inst->lock_); inst->pfApply(core, corr); futex_unlock(&inst->lock_); }
}

void DramEpochReplay::prefetchDropped(uint32_t tag, uint32_t core) {
    if (!tag || core >= kPfCores) return;
    PfShard& k = g_pfSh[core];
    std::lock_guard<std::mutex> g(k.m);
    auto pe = k.ent.find(tag);
    if (pe == k.ent.end() || pe->second.cons) return;
    if (pe->second.done) k.ent.erase(pe); else pe->second.dropped = true;
}

/* the settled change of a core's stall on prefetches into its balance (the union already counts overlapping waits
 * once). Under lock_. */
void DramEpochReplay::pfApply(uint32_t core, int64_t corr) {
    if (!clOn() || !roiMarked_) return;
    auto k = cl_.find(core);
    if (k == cl_.end() || !k->second.on) return;
    k->second.diff += (double)corr;
    k->second.ledBase += (double)corr;   // (1.12.216): a host core's prefetch; counted in every balance (see settleMark)
}

/* (1.13.2): the controller address of a host line (hostAccess records it there) */
void DramEpochReplay::hostLineAddr(uint64_t lineAddr, uint64_t& addr, uint32_t& ch) {
    addr = 0; ch = 0;
    if (hostOnly_) {
        /* the host memory's own controller: the line's physical address,
         * decoded by Ramulator's address mapper from the YAML */
        addr = lineAddr << lineBits_;
        if (hostMap_) ch = (uint32_t)pimid_hostmap::decode(*hostMap_, addr).ch;   // (1.14.26): the PimidHost* map's channel
        if (hostRoBaRaCoCh_ && !counts_.empty()) ch = (uint32_t)((addr >> txBits_) % (uint64_t)std::max(1, counts_[0]));
    } else {
        if (!hostTarget_) panic("DramEpochReplay %s: a host interface on the shared array needs the device placement (setHostTarget)", name_.c_str());
        uint32_t unit = 0, slot = 0; uint64_t row = 0, colLine = lineAddr;
        hostTarget_(lineAddr, unit, slot, row, colLine);
        /* System mode: a line of the guest's node 1 sits at its own row of its unit's bank (the device's address map,
         * PEMemoryInterface::guestNode1Place): the host's access opens that row in every chip of the rank, so its row
         * is a chip's row already and is not divided by the chips; it is sent once at chip 0's address, as below. */
        const bool node1Row = zinfo->guestMem.on && guestNodeOf((uint64_t)lineAddr << lineBits_, nullptr) == 1;
        if (chipSplit_ && node1Row) {
            addr = composeAddr(unit, slot, row, colLine, &ch, 0);
        } else if (chipSplit_) {
            /* 1.12.18: a host access drives every chip of the rank in lock step:
             * its row is chips_ x the per-chip row (the PE row model's stripe is one chip's page), the same
             * bank and row in every chip. (1.12.151): sent ONCE, at chip 0's address; the controller
             * (pimid_lockstep_chips) drives the rank's chips with it -- one queue entry, one rank-wide command
             * per step on the CA bus, one burst. Before, each chip was a request of its own (copy 0 counted,
             * the others source_id 4/6 shadows), so the queue held 4 entries per host request.
             * hostTarget gives the unfolded row: the division by the chips comes first, and composeAddr folds the
             * host row onto the bank's rows after it, so every row of a bank is reachable and host addresses alias
             * only at the period of that fold, not at 1 / chips of it. */
            const uint64_t s = hostRowSlots_ ? hostRowSlots_ : 1;
            const uint64_t stripe = (row * s + slot) / chips_;
            slot = (uint32_t)(stripe % s); row = stripe / s;
            addr = composeAddr(unit, slot, row, colLine, &ch, 0);
        } else {
            addr = composeAddr(unit, slot, row, colLine, &ch);   // folds the unfolded host row as rowOf folds a PE's
        }
    }
}

/* (1.13.2): see the header */
void DramEpochReplay::fenceTag(uint32_t id) { t_recFence = id; }
void DramEpochReplay::fenceNextDeviceCore(uint32_t id) { t_fenceNext = id; }

void DramEpochReplay::fenceSeal(uint32_t id) {
    if (!id) return;
    futex_lock(&lock_);
    Fence& F = fences_[id];
    F.sealed = true;
    fenceN_++;
    if (F.done >= F.n) fenceRelease(F);
    futex_unlock(&lock_);
}

void DramEpochReplay::fenceCore(uint32_t id, uint32_t core) {
    if (!id || core == ~0u) return;
    futex_lock(&lock_);
    fencePend_[core] = id;
    futex_unlock(&lock_);
}

void DramEpochReplay::fenceCoreStart(uint32_t core, uint64_t devCycles) {
    if (core == ~0u) return;
    futex_lock(&lock_);
    fenceStart_[core] = devCycles;
    futex_unlock(&lock_);
}

void DramEpochReplay::fenceDevice(uint32_t id) {
    if (!id) return;
    futex_lock(&lock_);
    fenceAll_ = id;
    fenceAllSeen_.clear();
    futex_unlock(&lock_);
}

/* one of the fence's writes is done (its data in its bank). Under lock_. */
void DramEpochReplay::fenceDone(uint32_t id, uint64_t tick) {
    auto fi = fences_.find(id);
    if (fi == fences_.end()) return;
    Fence& F = fi->second;
    F.done++;
    if (tick > F.lastDone) F.lastDone = tick;
    if (F.sealed && F.done >= F.n) fenceRelease(F);
}

/* the fence is done: the cores it held go on. Under lock_. */
void DramEpochReplay::fenceRelease(Fence& F) {
    std::set<uint32_t> held;
    held.swap(F.held);
    for (uint32_t core : held) {
        auto k = cl_.find(core);
        if (k != cl_.end()) clRelease(k->second);
    }
}

uint32_t DramEpochReplay::hostAccess(uint32_t mi, uint64_t lineAddr, uint64_t cycle, uint32_t srcId, bool isWrite, bool adjustedClock) {
    /* 1.12.18: the host twin of the interface hook in
     * PEMemoryInterface::localAccessLatency -- the same epoch key, stamp axis,
     * cut discipline and read lag, so a host record and a device record of
     * one phase sit on one axis. The stamp is the zsim phase grid, the one
     * axis every core shares (each core advances phaseLength of its own
     * cycles per phase); the DRAM clock reads it at the instance's clock, and
     * the latency is converted to host cycles per interface. */
    if (!sys_ || !isHostMi(mi)) return 0;
    t_recSrc = srcId;   // (1.12.153): the source of the records below
    t_lastOk = false;   // (1.12.189)
    const bool detMpi = PEMemoryInterface::cutPricing();   // 1.12.18: thread-MPI or single-process cut
    if (cutMode_ != detMpi)
        panic("DramEpochReplay %s: cut mode %d disagrees with the pricing mode %d (host interface)",
              name_.c_str(), (int)cutMode_, (int)detMpi);
    if (cutMode_ && !zinfo->hierarchy.mpiNocBaselined) { rawHBoot_.fetch_add(1, std::memory_order_relaxed); return 0; }
    const uint32_t E = epochPhases();   // (1.12.145): the replay's own epoch
    uint64_t epoch, stamp;
    if (cutMode_) {
        const uint32_t pl = zinfo->phaseLength > 0 ? zinfo->phaseLength : 10000;
        /* 1.12.18: the ROI-relative stamp needs the source core's ROI
         * baseline. A co-sim host core that never took one (thread-MPI
         * re-baselines only rank 0's own core, by then its device PE; the
         * host core keeps roiBaseCycle 0) gave its ABSOLUTE cycle here: the
         * roi_begin flush writebacks of cosim_HBM3_mpi_gemv were stamped at
         * 15.3 M cycles, the replay clock ran to 49.3 M DRAM cycles for a
         * 0.29 M-cycle ROI, and refresh and the bank-open fraction were
         * measured over that span. Such a core is stamped on the ROI-relative
         * phase grid instead (phases since the ROI baseline phase, plus the
         * core's intra-phase offset): the axis the shared-memory replay puts
         * host records on, here shifted to the ROI origin. */
        const bool based = srcId < zinfo->numCores && zinfo->cores[srcId] && zinfo->cores[srcId]->getRoiBaseCycle() > 0;
        /* 1.12.18: a host core keeps no roiBaseCycle of its own
         * (OOOCore/InOrderCore do not export it), but the ROI baseline
         * snapshot (the first ROI barrier) recorded its wall-free clock
         * (Core::getCycles()); the stamp is that clock relative to it (a
         * single-process cut; a thread-MPI host core is stamped on the phase
         * grid below). A memory request carries the RAW clock (curCycle, halted and
         * phantom-wait cycles included): it is moved to the wall-free clock
         * by the core's present offset between the two. */
        /* 1.12.18 (W9): with the ROI baseline snapshot taken, every core
         * has an origin on its wall-free clock (PEMemoryInterface::
         * roiOriginOf; 0 for a core that had not run yet -- it used to fall to
         * the phase grid here while the run time skipped it); the request's
         * raw cycle is moved to that clock (wallFreeCycle; the flush passes
         * the wall-free clock already). */
        const uint64_t* hb = zinfo->hierarchy.mpiRoiBaseCyc;
        const bool hostBased = !based && hb && srcId < zinfo->numCores && srcId < zinfo->hierarchy.mpiRoiBaseCycN && zinfo->cores[srcId];
        if (devRequesters_) {
            /* (1.12.147): a device element at the host
             * memory controller (HOST_MC): the device interfaces' stamp and
             * ROI-end note (PEMemoryInterface::localAccessLatency) */
            stamp = PEMemoryInterface::cutRoiRel(srcId, cycle);
            if (PEMemoryInterface::singleProcCut() && srcId < zinfo->numCores && zinfo->cores[srcId] && !zinfo->cores[srcId]->wakeStampable())
                PEMemoryInterface::clkNoteRec(srcId, stamp);
        } else if (based) {
            stamp = PEMemoryInterface::perCoreRoiRel(srcId, cycle);
        } else if (hostBased && !mpiHost_) {
            const uint64_t c = adjustedClock ? cycle : PEMemoryInterface::wallFreeCycle(srcId, cycle);
            stamp = PEMemoryInterface::roiRelOf(srcId, c);   // (1.12.189): a signed origin
            hostCoreStamps_.fetch_add(1, std::memory_order_relaxed);
            /* (1.12.208): a host core issues a request at its dispatch cycle, which can lie past its clock at the ROI
             * end (an out-of-order core reaches roi_end with its last reads still in flight). Its latest stamp joins
             * its ROI end, the run time of a no-offload single-process run (source 3), as at a device interface
             * (1.12.21); the run time already read it for a host core, but no host record wrote it. A read the core
             * waits for, issued before roi_end and stamped 53 cycles past its clock there, fell outside the window
             * (baseline_DDR5_omp_gemv_16core). */
            if (PEMemoryInterface::singleProcCut()) PEMemoryInterface::clkNoteRec(srcId, stamp);
            if (!hostOnly_) stamp = pimidHostToDev(stamp);   // (1.12.277): the shared array's axis is the device's (zsim.h)
        } else {
            /* The ROI-relative phase grid: phases since the ROI baseline, plus the core's offset in its phase -- the
             * axis the shared-memory replay stamps host records on. A thread-MPI host core is stamped here: its own
             * clock stops while its rank waits, so on that clock a rank that had waited trailed the others and its
             * records fell behind the replay clock; on the grid every host record lands in the epoch of the phase it
             * was issued in, and the run time of a host-rank run is counted on the same grid. A coherence-flush
             * writeback of such a core passes the flushing core's clock plus its offset into the flush
             * (adjustedClock): it keeps that pacing from the flush's place on the grid. */
            const uint64_t bp = zinfo->hierarchy.mpiNocRoiBasePhase;
            const uint64_t rel = (zinfo->numPhases >= bp) ? zinfo->numPhases - bp : 0;
            uint64_t off = cycle % pl;
            if (adjustedClock && mpiHost_ && srcId < zinfo->numCores && zinfo->cores[srcId]) {
                const uint64_t now = zinfo->cores[srcId]->getCycles();
                off = (now % pl) + (cycle > now ? cycle - now : 0);
            }
            stamp = rel * pl + off;
            if (!hostOnly_) stamp = pimidHostToDev(stamp);   // (1.12.277): the shared array's axis is the device's (zsim.h)
            hostPhaseStamps_.fetch_add(1, std::memory_order_relaxed);
        }
        epoch = stamp / ((uint64_t)(hostOnly_ ? pl : (pimidEpochPl() > 0 ? pimidEpochPl() : 10000)) * E);   // (1.12.283): the device's epoch
    } else {
        const uint64_t bp = zinfo->hierarchy.mpiNocRoiBasePhase;
        const uint64_t rel = (zinfo->numPhases >= bp) ? zinfo->numPhases - bp : 0;
        epoch = rel / E;
        {   // (1.12.283): the host's phase-mode stamp, on its own phase grid, then on the device's axis
            const uint64_t hpl = zinfo->phaseLength > 0 ? zinfo->phaseLength : 10000;
            stamp = (uint64_t)zinfo->numPhases * hpl + (cycle % hpl);
        }
        if (!hostOnly_) stamp = pimidHostToDev(stamp);
    }
    /* (1.12.189): priced first, so the record carries its charge, its core and whether the core waits for it, as at a
     * device interface; the price reads epochs before `epoch`, which this record does not join */
    const uint32_t v = cutMode_ ? serviceLatencyCut(mi, epoch, kDramReadLagEpochs, isWrite, t_recPf && !isWrite)
                                : serviceLatency(mi, epoch, isWrite, t_recPf && !isWrite);   // (1.12.189): a prefetch's read at the prefetches' price
    const uint32_t ttAdd = (ttHold_ && roiMarked_) ? ttHoldAdd(mi, srcId, stamp) : 0;   // (1.14.27): the rest of the hold window; not part of the settled charge
    t_recChg = v; t_recCore = srcId; t_recHold = ((isWrite && !t_recNt) || t_recPf) ? 0 : 1;   // a prefetch: no core waits for it
    if (!zinfo->terminationConditionMet) {
        uint64_t addr = 0; uint32_t ch = 0;
        hostLineAddr(lineAddr, addr, ch);   // (1.13.2): the address rule, factored out
        recordAddr(epoch, stamp, addr, ch, isWrite, mi);
    }
    t_recChg = 0; t_recCore = ~0u; t_recHold = 0;
    if (v > 0) rawHPriced_.fetch_add(1, std::memory_order_relaxed); else rawHBoot_.fetch_add(1, std::memory_order_relaxed);
    if (!isWrite) FixedWait::cyc = ttAdd;   // the window ends when it ends, however late the core starts the request
    return v + ttAdd;
}

uint32_t DramEpochReplay::ttHoldAdd(uint32_t mi, uint32_t core, uint64_t stamp) {
    if (!ttHold_ || !roiMarked_ || ttEndTick_ <= ttStartTick_) return 0;
    futex_lock(&lock_);
    double off = 0.0;
    if (clOn() && core < kRecCores) {
        auto it = cl_.find(core);
        if (it != cl_.end() && it->second.on) {
            const CoreCL& k = it->second;
            const double bal = k.line.on ? k.line.shift() : (k.diff + k.refSeen - k.dlySeen - (double)k.pendDly);
            off = k.ooo ? std::max(0.0, bal) : bal;
        }
    }
    const double tpcMi = (mi < miTicksPerCycle_.size() && miTicksPerCycle_[mi] > 0.0) ? miTicksPerCycle_[mi] : ticksPerCycle_;
    double t = (tpcMi == ticksPerCycle_) ? ((double)stamp + off) * ticksPerCycle_
                                         : (double)stamp * ticksPerCycle_ + off * tpcMi;
    if (cutMode_) t += (double)roiTick0_;
    futex_unlock(&lock_);
    if (t < (double)ttStartTick_ || t >= (double)ttEndTick_) return 0;
    const double holdTicks = (double)ttEndTick_ - t;
    return (uint32_t)(holdTicks / tpcMi + 0.5);
}

/* (1.14.27): a request's latency without the part that lies in the hold window. The wait for the window is charged once, to
 * an access that arrives inside it (ttHoldAdd), so it belongs neither to the price of later accesses nor to the settlement
 * of charged against measured latency: a line queued before the window was charged without the wait, and its core pays the
 * wait on its next access. (A core that issues nothing in the window is not charged.) */
uint64_t DramEpochReplay::ttPriceLat(uint32_t mi, uint64_t issueTick, uint64_t doneTick, uint64_t latCyc) const {
    if (!ttHold_ || !isHostMi(mi) || issueTick >= ttEndTick_ || doneTick <= ttEndTick_) return latCyc;
    const uint64_t lo = std::max(issueTick, ttStartTick_);
    const uint64_t heldTicks = (ttEndTick_ > lo) ? (ttEndTick_ - lo) : 0;
    if (!heldTicks) return latCyc;
    const double tpc = (mi < miTicksPerCycle_.size() && miTicksPerCycle_[mi] > 0.0) ? miTicksPerCycle_[mi] : ticksPerCycle_;
    const uint64_t heldCyc = (uint64_t)((double)heldTicks / tpc + 0.5);
    return (latCyc > heldCyc) ? (latCyc - heldCyc) : 1;
}

uint32_t DramEpochReplay::serviceLatency(uint32_t mi, uint64_t curEpoch, bool write, bool pf, bool pum) {
    if (curEpoch == 0 || mi >= numMIs_) return 0;
    const bool rd = !write && !pf && !pum;
    uint32_t sl = priceSlot(mi, write, pf, pum, rd && t_recDma);   // (1.12.189); (1.14.19): the PuM wait slot
    futex_lock(&lock_);
    /* every epoch below curEpoch is complete (the phase barrier that ended it
     * has passed for every core): replay the ones not replayed yet, in order. */
    while (!pending_.empty() && pending_.begin()->first < curEpoch) {
        uint64_t ep = pending_.begin()->first;
        replayEpoch(ep);
        pending_.erase(ep); pendNe_.erase(ep);
    }
    uint32_t v = 0;
    for (int kind = 0; kind < 2 && v == 0; kind++) {
        if (kind) { if (!rd || !g_lineSeen.load(std::memory_order_relaxed)) break; sl = priceSlot(mi, false, false, false, !t_recDma); }   // nothing measured of its kind yet: the other reads'
        auto it = frozen_.find(curEpoch - 1);
        if (it != frozen_.end() && sl < it->second.size()) v = it->second[sl];
        else if (it == frozen_.end()) v = partialMean(curEpoch - 1, sl);   // 1.12.18: still in flight
        /* 1.11.98: an interface with no access in the previous epoch
         * keeps the last service latency the replay measured for it (bursty
         * interfaces otherwise fell back to the analytical service every other
         * epoch); the analytical bootstrap only before its first replayed value. */
        if (v == 0 && sl < lastValue_.size()) v = lastValue_[sl];
    }
    /* keep the frozen epochs near the current one. Pruning the SMALLEST keys
     * (1208B) evicted every new ROI epoch: the ROI snapshot restarts epoch
     * numbering at 0 while stale pre-ROI keys were larger. */
    while (!frozen_.empty() && frozen_.begin()->first + 8 < curEpoch) frozen_.erase(frozen_.begin());
    futex_unlock(&lock_);
    return v;
}

void DramEpochReplay::foldByCut(uint64_t cut, uint64_t epochLen) {
    if (!cutMode_ || epochLen == 0) return;
    futex_lock(&lock_);
    epochLen_ = epochLen; lineCut_ = cut == ~0ull ? 0 : cut / epochLen;
    /* every epoch whose whole span is at or below the cut is final: no active
     * core can record into it any more. Replay them in order. */
    while (!pending_.empty()) {
        const uint64_t ep = pending_.begin()->first;
        if (cut != ~0ull && (ep + 1) * epochLen > cut) break;
        replayEpoch(ep);
        pending_.erase(ep); pendNe_.erase(ep);
    }
    /* (1.14.29) an epoch of several phases, the memory joined to the closed-loop network: the network's replay runs this
     * controller's clock to every phase's end, so the accesses that do not cross the network go to it every phase too.
     * Handed over at their epoch's end they came up to an epoch behind the clock and were served all at once. */
    if (joinSeen_ && cut != ~0ull && epochPhases() > 1 && clOn() && roiMarked_ && !settled_ && !par()) feedAll(cut);
    if (relayOn_ && roiMarked_ && cut != ~0ull && rlHeld_)   // (1.14.27): the relays' transfers go on without records
        tickTo(roiTick0_ + (uint64_t)((double)(cut / epochLen * epochLen) * ticksPerCycle_));
    futex_unlock(&lock_);
}

uint32_t DramEpochReplay::serviceLatencyCut(uint32_t mi, uint64_t epoch, uint64_t lag, bool write, bool pf) {
    if (!cutMode_ || mi >= numMIs_) return 0;
    const bool rd = !write && !pf;
    uint32_t v = cutPrice(priceSlot(mi, write, pf, false, rd && t_recDma), epoch, lag);   // (1.12.189): the access's own kind
    if (v == 0 && rd && g_lineSeen.load(std::memory_order_relaxed)) v = cutPrice(priceSlot(mi, false, false, false, !t_recDma), epoch, lag);   // nothing measured of its kind yet: the other reads'
    return v;
}

uint32_t DramEpochReplay::cutPrice(uint32_t sl, uint64_t epoch, uint64_t lag) {   // sl: a price slot (priceSlot)
    /* an access of epoch 1 (before the first epoch the lag can name exists) reads epoch 0 once it has been fed, as
     * an access of epoch k reads k-2; an access of epoch 0 keeps the bootstrap */
    if (epoch == 0) return 0;
    const uint64_t r = epoch < lag ? epoch - 1 : epoch - lag;
    futex_lock(&lock_);
    uint32_t v = 0;
    /* the latest folded epoch at or before r: r itself once the cut has
     * passed it (the lag is chosen so it has, as for the NoC); an earlier one
     * when the cut trails further (counted: stale_) */
    auto it = carried_.upper_bound(r);
    /* 1.12.18: epoch r fed but still in flight (drain the lag: its last
     * requests have not completed): the mean of its requests completed so
     * far, not an older final epoch's value */
    /* (1.12.145): the newest epoch at or before r the controller has been fed, final or
     * not. When the cut trails (r not fed yet) and the newest fed epoch is still in flight, its aged partial
     * mean is newer than any final value; such a read used to fall back to an older final epoch or, when
     * none had finished, to the analytical bootstrap (16-core DDR5 pointer chase: 84 022 of 87 893 priced
     * reads), so the cores issued far faster than the controller served. */
    uint64_t fedE = ~0ull;
    { auto f = fedEp_.upper_bound(r); if (f != fedEp_.begin()) fedE = *std::prev(f); }   // the newest fed epoch at or before r
    const bool newerFed = fedE != ~0ull && (it == carried_.begin() || std::prev(it)->first < fedE);
    uint64_t e0 = ~0ull, n0 = 0;   // (1.12.153): the epoch read and its request count, for the price window
    uint64_t nPart = 0;
    GarnetNetwork* gnf = zinfo->garnetNetwork;   // (load pricing) an epoch the network found overloaded is not priced from: its queueing is the flood's backlog
    auto flooded = [&](uint64_t ee) { return gnf && gnf->epochOverloaded(ee); };
    if (newerFed && !flooded(fedE) && (v = partialMean(fedE, sl, &nPart)) > 0) {
        partial_++;
        if (fedE != r) stale_++;
        e0 = fedE;
        n0 = nPart;   // the requests the partial mean is over (its completed and its aged ones)
    } else if (it != carried_.begin()) {
        --it;
        while (flooded(it->first) && it != carried_.begin()) --it;   // the newest epoch within capacity
        if (!flooded(it->first)) {
            if (it->first != r) stale_++;
            if (sl < it->second.size()) v = it->second[sl];
            e0 = it->first;
            auto w = winCnt_.find(e0);
            n0 = (w != winCnt_.end() && sl < w->second.size()) ? w->second[sl] : 0;
        }
    }
    /* (1.12.153): the price window -- the request-weighted mean over the epoch read and the
     * priceWindow() - 1 finalized epochs before it (an interface idle in the epoch read weighs its carried value
     * once) */
    const uint32_t W = priceWindow();
    if (W > 1 && v > 0 && e0 != ~0ull) {
        /* (1.12.189): each epoch weighs its mean by its request count of this kind (see priceSlot) */
        double s = (double)v * (double)(n0 ? n0 : 1), c = (double)(n0 ? n0 : 1);
        uint32_t k = 1;
        for (auto w = winSum_.lower_bound(e0); w != winSum_.begin() && k < W; k++) {
            --w;
            if (flooded(w->first)) continue;
            auto wc = winCnt_.find(w->first);
            if (sl < w->second.size() && wc != winCnt_.end()) {
                s += (double)w->second[sl]; c += (double)wc->second[sl];
            }
        }
        v = std::max<uint32_t>(1, (uint32_t)(s / c + 0.5));   // (1.12.189): see partialMean
    }
    /* (1.12.189): the closed loop -- see compBin_ */
    const uint32_t vBeforeCl = v;
    if (v == 0 && clOn() && roiMarked_ && sl < compBin_.size()) v = compBin_[sl].last;
    {   // debug-only (PIMID_DEBUG_CHECKS): the first priced reads of each early epoch, the source of their price
        static const bool dbgP = (getenv("PIMID_DEBUG_CHECKS") != nullptr);
        static std::map<uint64_t, int> shownP;
        if (dbgP && epoch <= 60 && shownP[epoch]++ < 2)
            fprintf(stderr, "DRAMPRICE epoch %llu read r %llu e0 %lld price %u (%s) slot %u\n", (unsigned long long)epoch, (unsigned long long)r,
                    e0 == ~0ull ? -1ll : (long long)e0, v, vBeforeCl ? "epoch mean" : (v ? "closed-loop last completion" : "none: the analytical bootstrap"), sl);
    }
    while (carried_.size() > 1 && carried_.begin()->first + 16 < r && std::next(carried_.begin())->first <= r)
            carried_.erase(carried_.begin());
    futex_unlock(&lock_);
    return v;
}

void DramEpochReplay::bankTotals() {
    if (par()) {   // (1.12.144): the sums over the channel instances
        Raw t;
        for (Chan& K : chans_) {
            uint64_t w = 0, o = 0, a = 0;
            if (bankTracked_ && K.sys->pimid_bank_open_totals(w, o)) { t.bankW += w; t.bankO += o; }
            if (K.sys->pimid_cmd_totals(a)) t.acts += a;
            if (pdOn_) { uint64_t pc = 0, pu = 0, px = 0; K.sys->pimid_pd_totals(pc, pu, px); t.pdC += pc; t.pdU += pu; t.pdX += px; }
            uint64_t sh = 0, sm = 0, sc = 0, sa = 0;
            if (hostMis_ > 0 && K.sys->pimid_src_totals(sh, sm, sc, sa)) { t.hhits += sh; t.hmisses += sm; t.hconflicts += sc; t.hacts += sa; }
            uint64_t oh = 0, om = 0, oc = 0, oa = 0, oha = 0;
            if (K.sys->pimid_out_totals(oh, om, oc, oa, oha)) { t.ohits += oh; t.omisses += om; t.oconflicts += oc; t.oacts += oa; t.ohacts += oha; }
        }
        if (bankTracked_) { raw_.bankW = t.bankW; raw_.bankO = t.bankO; }
        raw_.acts = t.acts;
        if (pdOn_) { raw_.pdC = t.pdC; raw_.pdU = t.pdU; raw_.pdX = t.pdX; }
        if (hostMis_ > 0) { raw_.hhits = t.hhits; raw_.hmisses = t.hmisses; raw_.hconflicts = t.hconflicts; raw_.hacts = t.hacts; }
        raw_.ohits = t.ohits; raw_.omisses = t.omisses; raw_.oconflicts = t.oconflicts; raw_.oacts = t.oacts; raw_.ohacts = t.ohacts;
        return;
    }
    uint64_t w = 0, o = 0, a = 0;
    if (sys_ && bankTracked_ && sys_->pimid_bank_open_totals(w, o)) { raw_.bankW = w; raw_.bankO = o; }
    if (sys_ && sys_->pimid_cmd_totals(a)) raw_.acts = a;   // 1.12.18
    if (pdOn_ && sys_) sys_->pimid_pd_totals(raw_.pdC, raw_.pdU, raw_.pdX);   // 1.12.19
    uint64_t sh = 0, sm = 0, sc = 0, sa = 0;   // 1.12.18: the host requests' share (source_id 1)
    if (sys_ && hostMis_ > 0 && sys_->pimid_src_totals(sh, sm, sc, sa)) {
        raw_.hhits = sh; raw_.hmisses = sm; raw_.hconflicts = sc; raw_.hacts = sa;
    }
    uint64_t oh = 0, om = 0, oc = 0, oa = 0, oha = 0;   // 1.12.18: source_id 2/3, outside the ROI
    if (sys_ && sys_->pimid_out_totals(oh, om, oc, oa, oha)) {
        raw_.ohits = oh; raw_.omisses = om; raw_.oconflicts = oc; raw_.oacts = oa; raw_.ohacts = oha;
    }
}

/* (1.14.27) pim.relay: see RelayTrain. Under lock_. */
uint64_t DramEpochReplay::relayAddr(const RelayTrain& t, uint32_t burst) const {   // chip 0 of the rank: the controller drives the others with it
    const auto& h = zinfo->hierarchy;
    const uint64_t perChip = (uint64_t)std::max(1u, h.banksPerBG) * (uint64_t)std::max(1u, h.bgPerChip);
    uint64_t flat = (((uint64_t)t.rank * chips_) * perChip + t.bank % perChip) % banksPerChannel_;
    uint64_t addr = t.ch % (uint32_t)std::max(1, counts_[0]);
    std::vector<uint64_t> lv((size_t)rowIdx_, 0);
    for (int i = rowIdx_ - 1; i >= 1; i--) { const uint64_t c = (uint64_t)std::max(1, counts_[i]); lv[i] = flat % c; flat /= c; }
    for (int i = 1; i < rowIdx_; i++) addr = addr * (uint64_t)std::max(1, counts_[i]) + lv[i];
    const uint64_t col = (uint64_t)t.col + burst;   // past the row's end it goes on in the next row
    addr = addr * (uint64_t)std::max(1, counts_[rowIdx_]) + (t.row + col / colCount_) % (uint64_t)std::max(1, counts_[rowIdx_]);
    return (addr * colCount_ + col % colCount_) << txBits_;
}
bool DramEpochReplay::relayPart(RelayPart& p) {
    Ramulator::IDRAM* rd = sys_ && relayOn_ ? sys_->get_ifce<Ramulator::IDRAM>() : nullptr;
    if (!rd) return false;
    auto tv = [&](const char* n) { const int v = rd->pimid_timing(n); if (v < 0) panic("DramEpochReplay %s: pim.relay: the part names no %s", name_.c_str(), n); return (uint32_t)v; };
    p = RelayPart{tv("nRCD"), tv("nCL"), tv("nCWL"), tv("nBL"), tv("nCCDL"), tv("nCCDS"), (uint32_t)std::max(0, rd->pimid_timing("nCCDL_WR")), chipColBytes_, (uint32_t)colCount_, (uint64_t)std::max(1, counts_[rowIdx_]), ticksPerCycle_, tckNs_};
    return true;
}
void DramEpochReplay::relayPush(const RelayTrain& t) {
    if (!relayOn_) panic("DramEpochReplay %s: a relay transfer without pim.relay", name_.c_str());
    if (!t.bursts) { if (t.done) t.done(t.at, t.at); return; }
    auto r = std::make_shared<RelayRun>();
    r->t = t; r->left = t.bursts;
    const uint64_t due = roiTick0_ + t.at;
    RelayLane* l = nullptr;
    if (t.lane != ~0u) { if (t.lane >= rlLane_.size()) rlLane_.resize(t.lane + 1); l = &rlLane_[t.lane]; }
    if (l && l->busy) l->q.push_back(r);
    else {
        const uint64_t from = std::max(due, l ? l->free : 0);
        if (from < curTick_) rlLate_++;
        if (l) l->busy = true;
        rlQ_.emplace(std::max(from, curTick_), r);
    }
    rlHeld_++; rlTrains_++; rlBursts_ += t.bursts;
}
void DramEpochReplay::relayEnd(const std::shared_ptr<RelayRun>& r, uint64_t tick) {
    if (tick > r->end) r->end = tick;
    if (--r->left) return;
    if (rlHeld_) rlHeld_--;
    if (r->t.lane < rlLane_.size()) {   // the next one of its lane
        RelayLane& l = rlLane_[r->t.lane];
        l.free = r->end; l.busy = !l.q.empty();
        if (l.busy) { const std::shared_ptr<RelayRun> n = l.q.front(); l.q.pop_front(); rlQ_.emplace(std::max(std::max(roiTick0_ + n->t.at, l.free), curTick_), n); }
    }
    if (r->t.done) r->t.done(r->first - roiTick0_, r->end - roiTick0_);
}
void DramEpochReplay::relayTick() {   // before the controller's clock: what is due goes to it
    for (auto it = rlQ_.begin(); it != rlQ_.end() && it->first <= curTick_; ) {
        const std::shared_ptr<RelayRun> r = it->second;
        if (!r->sent) r->first = curTick_;
        if (r->t.state) {
            if (!sys_->pimid_relay_state(relayAddr(r->t, 0), (int)r->t.bursts, [this, r]() {
                    r->left = 1; relayEnd(r, curTick_ + 1 + (uint64_t)rlRdTail_); }))
                panic("DramEpochReplay %s: the controller takes no relay", name_.c_str());
            r->sent = r->t.bursts;
        }
        bool full = false;
        while (r->sent < r->t.bursts) {
            const bool wr = r->t.wr;
            auto cb = [this, r, wr](Ramulator::Request&) { relayEnd(r, curTick_ + 1 + (wr ? rlWrTail_ : 0)); };   // a write's callback comes with its command
            if (!fe_->receive_external_requests(wr ? Ramulator::Request::Type::Write : Ramulator::Request::Type::Read,
                                                (int64_t)relayAddr(r->t, r->sent), 8, cb)) { full = true; break; }
            r->sent++;
        }
        if (full) { ++it; continue; }
        it = rlQ_.erase(it);
    }
}
/* diagnosis: PIMID_RELAY_PROBE="ch:rank:bank:R|W|S:bursts:start,..." (start in memory clocks after the region's begin) */
void DramEpochReplay::relayProbe() {
    const char* e = getenv("PIMID_RELAY_PROBE");
    if (!e || !relayOn_) return;
    std::istringstream in(e);
    std::string w;
    int n = 0;
    while (std::getline(in, w, ',')) {
        unsigned c = 0, k = 0, b = 0, nb = 0; unsigned long at = 0; char d = 'R';
        if (sscanf(w.c_str(), "%u:%u:%u:%c:%u:%lu", &c, &k, &b, &d, &nb, &at) != 6) panic("PIMID_RELAY_PROBE: cannot read '%s'", w.c_str());
        RelayTrain t;
        t.at = at; t.ch = c; t.rank = k; t.bank = b; t.bursts = nb; t.wr = d == 'W'; t.state = d == 'S';
        t.row = (uint64_t)std::max(1, counts_[rowIdx_]) / 2 + (uint64_t)n;
        const int id = n++;
        t.done = [this, id, t, d](uint64_t first, uint64_t end) {
            info("[relay] probe %d: channel %u rank %u bank %u %c bursts %u start %lu first %lu end %lu: %lu clocks", id, t.ch, t.rank, t.bank, d, t.bursts,
                 (unsigned long)t.at, (unsigned long)first, (unsigned long)end, (unsigned long)(end - t.at));
        };
        relayPush(t);
    }
}

void DramEpochReplay::tickOnce() {
    if (!rlQ_.empty()) relayTick();   // (1.14.27)
    sys_->tick();
    curTick_++;
    raw_.ticks++;
    if ((curTick_ & 0xFFFFull) == 0) g_replayProgress.fetch_add(1, std::memory_order_relaxed);   // (1.14.26): the watchdog's
    if (!pumJobs_.empty()) pumTick();   // (1.14.19): the per-bank PuM queues, on the controller's clock
    if (outstanding_ == 0 && waitingN_ == 0) raw_.idle++;   // row 28: a controller cycle with nothing in flight
    if (waitingN_ > 0) serveDoors();   // 1.12.18 (drain the lag)
    if (netOut_ && curTick_ >= netNext_) netStep();   // (1.14.27): the network stage
    if (!lineWake_.empty()) serveLineWake();
    if (!rel_.empty()) serveRel();     // (1.12.189): the closed-loop replay's released records
    if (closeArmed_ && !closeSnapped_ && curTick_ >= closeTick_) snapClose();   // 1.12.18: the ROI end
    else if (roiMarked_ && (!closeArmed_ || keepHist_ || clOn()) && (curTick_ % kSnapEvery) == 0) { Snap s; takeSnap(s); hist_.push_back(s); }   // 1.12.18 (shift by lag); (1.12.189): and past the close under the closed loop (the run time can be raised after the final drain)
    if (roiMarked_ && (!closeArmed_ || keepHist_ || clOn()) && !ring_.empty()) {   // (1.12.212): the per-tick ring; (1.12.225): and its increments
        takeSnap(ring_[curTick_ & (kRing - 1)]);
        if (pinSet_) pinFillSingle();
    }
}

/* 1.12.18: DRAM ticks per cycle of the clock roiWall.mpiEnd is counted
 * in -- the rank cores' (the device PEs', or the host cores' of a no-offload
 * baseline). */
double DramEpochReplay::runTicksPerCycle() const {
    const uint32_t f = zinfo->roiWall.mpiEndFreqMHz;
    if (f == 0 || (uint64_t)f * 1000000ull == coreFreqHz_ || !(tckNs_ > 0.0)) return ticksPerCycle_;
    return (1e3 / (double)f) / tckNs_;
}

/* 1.12.18 (B4): the phase-mode pricing window, in this instance's core
 * cycles: the power model prices a stamped ROI over max(run time, busy max)
 * per node at that node's clock (runWindowCycles / the system-scope run-time
 * window), so the replay closes there too. Read from the same per-core stats
 * the dump writes (the "cycles" lines), evaluated now -- finalize runs right
 * before every dump. A host core's cCycles is not added: the parser stopped
 * adding it in 1.12.75 (the unhalted cycles already hold the contention
 * stalls), and adding it here closed the replay past the priced window. */
uint64_t DramEpochReplay::phaseWindowCycles(std::string* why, bool withRunTime) {
    const uint64_t roi = withRunTime ? zinfo->roiWall.cycles() : 0;
    const uint32_t nn = std::min<uint32_t>(zinfo->nodeMap.numNodes, 16);
    std::vector<uint64_t> wall(nn ? nn : 1, 0);
    uint32_t k = 0;
    AggregateStat* root = zinfo->rootStat;
    for (uint32_t g = 0; root && g < root->size(); g++) {
        AggregateStat* grp = root->get(g)->asAggregate();
        if (!grp || std::string(grp->desc()) != "Core stats") continue;
        for (uint32_t c = 0; c < grp->size(); c++, k++) {
            AggregateStat* cs = grp->get(c)->asAggregate();
            if (!cs) continue;
            uint64_t cyc = 0, cc = 0;
            for (uint32_t i = 0; i < cs->size(); i++) {
                Stat* st = cs->get(i);
                ScalarStat* sc = st->asScalar();
                if (!sc) continue;
                if (std::string(st->name()) == "cycles" && std::string(st->desc()).rfind("Simulated", 0) == 0) cyc = sc->get();
                else if (std::string(st->name()) == "cCycles") cc = sc->get();
            }
            uint32_t node = 0;
            bool host = false;
            for (uint32_t n = 0; n < nn; n++)
                if (k >= zinfo->nodeMap.nodes[n].coreStart && k < zinfo->nodeMap.nodes[n].coreEnd) { node = n; host = zinfo->nodeMap.nodes[n].role == 0; break; }
            (void)cc; (void)host;
            const uint64_t w = cyc;
            if (w > wall[node]) wall[node] = w;
        }
    }
    /* (1.14.26) the run time is on the global clock (the host's in a co-simulation); the shared array's axis is the
     * device's (pimidHostToDev, as the window's start b0 in armClose). Each node's busy count goes to this instance's
     * clock on its own, and is compared with the run time there: max(busy, run time) was taken in the node's cycles,
     * so a node on another clock than the instance's scaled the run time by f_inst / f_node (the shared array of a
     * 2.2 GHz host and a 500 MHz device closed its window at 4.4 x the run time). */
    const double roiAx = (!hostOnly_ && pimidClkScaled()) ? (double)pimidHostToDev(roi) : (double)roi;
    double best = roiAx;
    std::string src = "run time";
    for (uint32_t n = 0; n < wall.size(); n++) {
        if (wall[n] == 0) continue;
        const double f = nn ? (double)zinfo->nodeMap.nodes[n].freqMHz * 1e6 : (double)coreFreqHz_;
        if (!(f > 0.0)) continue;
        const double v = (f == (double)coreFreqHz_ && roiAx == (double)roi)
                             ? (double)std::max(wall[n], roi) * (double)coreFreqHz_ / f
                             : (double)wall[n] * (double)coreFreqHz_ / f;
        if (v > best + 0.5) { best = v; src = "busy max"; }
    }
    if (why) *why = src;
    return (uint64_t)(best + 0.5);
}

/* 1.12.18: see closeArmed_ in the header. Called under lock_. */
void DramEpochReplay::armClose(bool fromFinalize) {
    if (!roiMarked_ || closeArmed_ || !zinfo->roiWall.ended) return;
    if (cutMode_ && zinfo->roiWall.source == 3) {
        /* A single-process run in cut mode closes at its run time, raised to the busy max as the power model
         * prices it (as source 1 below). The latest device PE ROI end is read on the PE clock, which for an
         * out-of-order or in-order core excludes wall waits and can lie below its busy cycles; the run time printed
         * and priced is then the busy max, and a replay closed at the lower ROI end would cover only part of the
         * priced window (refresh and background energy short by the same fraction). Armed at the dump, where the
         * busy counts are final. */
        if (!fromFinalize) return;
        const uint64_t run = (uint64_t)((double)zinfo->roiWall.mpiEnd * runTicksPerCycle());
        std::string why;
        const uint64_t busyCyc = phaseWindowCycles(&why, false);
        const uint64_t busy = (uint64_t)((double)busyCyc * ticksPerCycle_);
        closeTick_ = roiTick0_ + std::max(run, busy);
        if (busy > run)
            info("[mem] %s: replay window = the pricing window: run time %lu cycles raised to the busy max %lu (core clock of this replay)",
                 name_.c_str(), (unsigned long)zinfo->roiWall.mpiEnd, (unsigned long)busyCyc);
    } else if (cutMode_ && zinfo->roiWall.source == 1) {
        /* 1.12.18: a single-process run in cut mode closes
         * at the pricing window (run time raised to the busy max, B4), counted
         * from the ROI's DRAM tick on the ROI-relative axis; armed at the dump
         * like phase mode (the busy counts are final there). */
        if (!fromFinalize) return;
        std::string why;
        const uint64_t w = phaseWindowCycles(&why);
        closeTick_ = roiTick0_ + (uint64_t)((double)w * ticksPerCycle_);
        if (w != zinfo->roiWall.cycles())
            info("[mem] %s: 1.12.18: replay window = the pricing window: run time %lu cycles raised to the busy max %lu (core clock of this replay) [B4]",
                 name_.c_str(), (unsigned long)zinfo->roiWall.cycles(), (unsigned long)w);
    } else if (cutMode_) {
        if (zinfo->roiWall.source != 2) return;
        closeTick_ = roiTick0_ + (uint64_t)((double)zinfo->roiWall.mpiEnd * runTicksPerCycle());
    } else {
        if (!fromFinalize) return;   // phase mode: the busy counts are final at the dump
        if (zinfo->roiWall.source == 1) {
            std::string why;
            const uint64_t w = phaseWindowCycles(&why);
            const uint64_t b0 = hostOnly_ ? zinfo->roiWall.beginStamp : pimidHostToDev(zinfo->roiWall.beginStamp);   // (1.12.283): the phase clock on this axis
            closeTick_ = (uint64_t)((double)(b0 + w) * ticksPerCycle_);
            if (w != zinfo->roiWall.cycles())
                info("[mem] %s: 1.12.18: replay window = the pricing window: run time %lu cycles raised to the busy max %lu (core clock of this replay) [B4]",
                     name_.c_str(), (unsigned long)zinfo->roiWall.cycles(), (unsigned long)w);
        } else if (zinfo->pgres.kernelClosed) {
            const uint64_t pl = (hostOnly_ ? zinfo->phaseLength : pimidPlDev()) > 0 ? (hostOnly_ ? zinfo->phaseLength : pimidPlDev()) : 10000;   // (1.12.283)
            const uint64_t cl = (!hostOnly_ && pimidClkScaled()) ? pimidDevEnd(zinfo->pgres.closePhase)   // (1.14.0): the exact boundary
                                                                 : zinfo->pgres.closePhase * pl;
            closeTick_ = (uint64_t)((double)cl * ticksPerCycle_);
        } else {
            return;
        }
    }
    closeArmed_ = true;
    if (realTime_) {   // (1.12.216): a record fed before the close was known (setRealTime) and stamped past it is outside
        auto past = [&](Waiting& w) {
            if (w.out) return;
            uint64_t t = (uint64_t)((double)w.r.stamp * ticksPerCycle_);
            if (cutMode_) t += roiTick0_;
            if (t > closeTick_) { w.out = true; pastEndRecs_++; }
        };
        for (auto& kv : cl_) for (Waiting& w : kv.second.fifo) past(w);
        for (auto& kv : rel_) past(kv.second);
        for (auto& kv : doors_) for (Waiting& w : kv.second) past(w);
    }
    if (curTick_ >= closeTick_) {
        /* 1.12.18 (shift by lag): the clock can stand well past the close when
         * it becomes known (a shifted epoch runs late). The window counters
         * come from the last periodic snapshot at or before the close (every
         * kSnapEvery DRAM cycles), not from now. */
        closeLate_ = curTick_ - closeTick_;
        /* (1.12.212): exact -- the clock standing at the close reads its counters now; one past it reads the close
         * tick's own from the per-tick ring. Only a close more than kRing ticks behind falls back to the last
         * periodic snapshot at or before it, and says so. */
        const uint64_t ri = closeTick_ & (kRing - 1);
        closeFromSnap_ = false; closeFromPin_ = false;
        if (closeLate_ == 0) snapClose();
        else if (!ring_.empty() && closeLate_ < kRing && ring_[ri].tick == closeTick_) applySnap(ring_[ri]);
        else if (Snap ps; pinRead(closeTick_, ps)) {   // (1.12.225): the close tick's own, from the increments kept since a rank's closing-barrier arrival
            applySnap(ps);
            closeFromPin_ = true;
            if (pimid::debugChecks()) {
                const Snap* nx = nullptr;
                for (const Snap& h : hist_) if (h.tick > closeTick_) { nx = &h; break; }
                Snap q; const bool have = nx && pinSum(ps, nx->tick, q);
                const bool same = have && q.ticks == nx->ticks && q.idle == nx->idle && q.refreshes == nx->refreshes && q.bankW == nx->bankW &&
                                  q.bankO == nx->bankO && q.pdC == nx->pdC && q.pdX == nx->pdX;
                info("[mem] %s: [check] the ROI end (DRAM tick %lu, %lu DRAM cycles behind the clock) read from the increments kept from DRAM tick %lu: window short by 0 DRAM cycles; carried on to the next periodic snapshot (DRAM tick %lu): %s",
                     name_.c_str(), (unsigned long)closeTick_, (unsigned long)closeLate_, (unsigned long)pinStart_, (unsigned long)(nx ? nx->tick : 0),
                     !have ? "not covered" : (same ? "agrees" : "DIFFERS"));
            }
        }
        else {
            const Snap* best = nullptr;
            for (const Snap& s : hist_) { if (s.tick <= closeTick_) best = &s; else break; }
            if (best) applySnap(*best); else snapClose();
            closeFromSnap_ = true;
            if (pimid::debugChecks())
                info("[mem] %s: [check] no exact history for the ROI end (DRAM tick %lu): increments %s from DRAM tick %lu to %lu%s", name_.c_str(), (unsigned long)closeTick_,
                     pinSet_ ? "kept" : "not kept", (unsigned long)pinStart_, (unsigned long)pinHi_, pinBad_ ? " (broken)" : "");
            if (best) {
                info("[mem] %s: the ROI end (DRAM tick %lu) became known %lu DRAM cycles after the clock passed it, beyond the per-tick history (%lu): its time-based counters are the last periodic snapshot's, %lu DRAM cycles before it (the window is that much short)",
                     name_.c_str(), (unsigned long)closeTick_, (unsigned long)closeLate_, (unsigned long)kRing, (unsigned long)(closeTick_ - best->tick));
            } else {
                info("[mem] %s: the ROI end (DRAM tick %lu) became known %lu DRAM cycles after the clock passed it, beyond the per-tick history (%lu), with no snapshot at or before it: its time-based counters are the current ones",
                     name_.c_str(), (unsigned long)closeTick_, (unsigned long)closeLate_, (unsigned long)kRing);
            }
        }
    }
    if (!keepHist_ && !clOn()) { hist_.clear(); hist_.shrink_to_fit(); }   // (1.12.189): kept under the closed loop
}

/* 1.12.18: cut mode -- see closeArmed_ in the header. Called under lock_. */

void DramEpochReplay::takeSnap(Snap& s) {
    if (par()) {   // (1.12.144): between calls: the channel sums
        s.tick = curTick_; s.ticks = raw_.ticks; s.idle = raw_.idle; s.refreshes = 0;
        s.bankW = raw_.bankW; s.bankO = raw_.bankO; s.pdC = 0; s.pdX = 0;
        uint64_t bw = 0, bo = 0;
        for (Chan& K : chans_) { ChanSnap p; chanTakeSnap(K, p); s.refreshes += p.refreshes; bw += p.bankW; bo += p.bankO; s.pdC += p.pdC; s.pdX += p.pdX; }
        if (bankTracked_) { s.bankW = bw; s.bankO = bo; }
        return;
    }
    uint64_t h = 0, m = 0, c = 0, r = 0;
    ctrlTotals(h, m, c, r);
    s.tick = curTick_; s.ticks = raw_.ticks; s.idle = raw_.idle; s.refreshes = r;
    s.bankW = raw_.bankW; s.bankO = raw_.bankO;
    uint64_t w = 0, o = 0;
    if (sys_ && bankTracked_ && sys_->pimid_bank_open_totals(w, o)) { s.bankW = w; s.bankO = o; }
    if (pdOn_ && sys_) { uint64_t u = 0; sys_->pimid_pd_totals(s.pdC, u, s.pdX); }   // 1.12.19
}

void DramEpochReplay::applySnap(const Snap& s) {
    snapTicks_ = s.ticks; snapIdle_ = s.idle; snapRefreshes_ = s.refreshes;
    snapBankW_ = s.bankW; snapBankO_ = s.bankO;
    snapPdC_ = s.pdC; snapPdX_ = s.pdX;   // 1.12.19
    closeSnapped_ = true;
}

void DramEpochReplay::snapClose() {
    Snap s; takeSnap(s); applySnap(s);
    closeHeldH_ = closeHeldP_ = 0; closeInCtl_ = outstanding_;   // (1.14.26): what the run end left unserved (a count, no timing)
    auto held = [&](const Waiting& w) { (isHostMi(w.r.mi) ? closeHeldH_ : closeHeldP_)++; };
    for (const auto& kv : cl_) for (const Waiting& w : kv.second.fifo) held(w);
    for (const auto& kv : rel_) held(kv.second);
    for (const auto& kv : doors_) for (const Waiting& w : kv.second) held(w);
}

void DramEpochReplay::tickTo(uint64_t tick) {
    if (par()) { tickToPar(tick); return; }   // (1.12.144)
    while (curTick_ < tick) tickOnce();
}
/* (1.14.72) simulation.ooo_replay: core: a record goes to its core's queue, so the clock no longer waits for it to be handed over */
void DramEpochReplay::lineHanded(const Rec& r) {
    if (r.tag && r.hold && r.core != ~0u) if (auto e = uop_line::Online::of(r.core)) e->handed((int64_t)r.tag - 1);
}
/* tickTo, but no further than a core may still send an access that is not in its queue: one of the next step's records, or one it has not run into yet */
void DramEpochReplay::lineTickTo(uint64_t tick, uint64_t epoch) {
    if (!epochLen_ || par() || !lineRun()) { tickTo(tick); return; }
    const double end = (double)((epoch + 1) * epochLen_) - lineLeg_;   // every record stamped before the epoch's end is here; a stamp is the arrival, the core sent it a leg earlier
    linePoll();
    uint64_t lim = 0, ev = ~0ull; uop_line::Online* at = nullptr;   // at: the element whose front end stands at its limit there
    while (curTick_ < tick) {
        if (ev != lineEv_) {
            ev = lineEv_; lim = tick; at = nullptr;
            auto upTo = [&](double cyc) { const double t = (double)roiTick0_ + cyc * ticksPerCycle_; lim = std::min(lim, t > 0.0 ? (uint64_t)t : 0); };
            for (const auto& kv : cl_) { const CoreCL& k = kv.second; if (k.line.on && k.line.eng && k.lineAt) { const uint64_t l0 = lim; upTo(k.line.eng->floor(end - k.lineOff) + k.lineOff); if (lim < l0) at = k.line.eng->limit ? k.line.eng.get() : nullptr; } }
            const auto& on = uop_line::Online::line();
            for (uint32_t c = 0; c < on.size(); c++) {
                uop_line::Online* const e = on[c].get(); if (!e || e->owed.empty()) continue;
                const double d = e->nextOwed(); if (!(d < 1e17)) continue;
                const uint64_t l0 = lim;
                const auto it = cl_.find(c); one_line::Access a;
                if (it != cl_.end() && it->second.lineAt) upTo(d + it->second.lineOff);
                else if (one_line::Table::get().read(c, (uint64_t)*e->owed.begin(), a) && a.stamp) upTo(d + (double)a.stamp - lineLeg_ - (double)a.disp0);
                if (lim < l0) at = nullptr;
            }
        }
        if (curTick_ >= lim) {
            if (!at || !at->widen()) return;
            lineEv_++; linePoll(); continue;
        }
        tickOnce();
    }
}

/* (1.14.72) a core with few accesses is asked for nothing: its record goes on being worked off here. The clock follows the records' stamps, so without new ones an access
 * under way would not end and hold its core's record for as long as the cores only compute: then the clock goes on to where every record is known. Under lock_. */
void DramEpochReplay::lineWorkOff() {
    if (!lineRun()) return;
    auto longest = []() { size_t m = 0; for (uint32_t c = 0; c < uop_line::all().size(); c++) {
        uop_line::Recorder* const r = uop_line::all()[c]; if (!r || !r->on || r->v.size() <= 65536) continue;
        if (auto e = uop_line::Online::of(c)) e->refresh();
        m = std::max(m, r->v.size()); } return m; };
    const size_t n = longest(); if (n <= 65536 || !lineCut_) return;
    const uint64_t t0 = curTick_; lineTickTo(roiTick0_ + (uint64_t)((double)(lineCut_ * epochLen_) * ticksPerCycle_), lineCut_ - 1);
    if (curTick_ == t0) return;
    linePoll(); const size_t m = longest();
    if (pimid::debugChecks()) { static uint32_t said = 0; if (said++ < 8) info("[uop_line] no new accesses: the memory's clock went on by %lu ticks, the longest record from %zu to %zu", (unsigned long)(curTick_ - t0), n, m); }
}

/* 1.12.18 (drain the lag): each record issues at
 * max(its own stamp, the instant its controller queue can take it). A full
 * queue holds the record at that queue's door -- FIFO per channel and
 * direction, so a read never waits behind a full write queue -- and the
 * backlog drains as the controller frees entries; the lag goes back to zero
 * whenever the controller has idle time. Epochs are no longer drained to
 * completion before the next epoch issues: that forced drain was what pushed
 * a late epoch's records onto one instant (the 1.12.17 collapse) or, under
 * the earlier shift-by-lag rule, kept a stale lag for the rest of the run (cosim_DDR5_mpi_gemv:
 * 3k-23k ROI requests shifted past the close). An epoch's measured service
 * latency is final when its last request completes (finalizeEpoch); until
 * then a reader gets the latest final value, as for an idle interface. */
/* (1.14.19) The PuM command model's side of the replay.  A bank key packs the
 * channel and the levels between the channel and the row: it is the composed
 * address with the row and column fields divided out, so two requests with the
 * same key target the same Ramulator bank (rank, bank group, bank). */
uint64_t DramEpochReplay::pumKeyOf(uint64_t addr) const {
    /* (1.14.19) the bank key: the composed address with every level below the
     * bank (row, column and any level between) divided out.  A subarray is not
     * in the composed address, so two units that are subarrays of one bank
     * share this key. */
    return (addr >> txBits_) / std::max<uint64_t>(1, pumLowCount_);
}

uint32_t DramEpochReplay::pumRowOf(uint64_t addr) const {
    const uint64_t rows = (uint64_t)std::max(1, counts_[rowIdx_]);
    const uint64_t cols = (uint64_t)std::max<uint64_t>(1, colCount_);
    return (uint32_t)(((addr >> txBits_) / cols) % rows);
}

uint32_t DramEpochReplay::pumSubarrayOf(uint64_t addr) const {
    /* (1.14.19) the subarray of a composed address: its row divided by the
     * part's rows per subarray.  The boundary is pimid_pum_alloc's alignment
     * (rows per subarray x the part's page), so one allocation's operands fall
     * in one subarray. */
    const uint32_t n = std::max<uint32_t>(1, pumSubarrays_);
    const uint32_t s = (uint32_t)(pumRowOf(addr) / std::max<uint32_t>(1, pumRowsPerSub_));
    return std::min<uint32_t>(s, n - 1);
}

uint32_t DramEpochReplay::pumSubarrayOfRow(uint64_t row) const {
    const uint32_t n = std::max<uint32_t>(1, pumSubarrays_);
    const uint32_t s = (uint32_t)(row / std::max<uint32_t>(1, pumRowsPerSub_));
    return std::min<uint32_t>(s, n - 1);
}

void DramEpochReplay::notePumOperandSpan() {
    futex_lock(&lock_);
    pumOperandSpan_++;
    futex_unlock(&lock_);
}

/* (1.14.19) The unit of PuM occupancy.  Serial: exactly the bank key, so every
 * key in the replay is byte-for-byte what it was before this setting existed
 * (pumJobs_, pumAfter_, pumOut_, Inflight::bank).  Parallel: the bank key
 * combined with the subarray index, so operations and ordinary requests in
 * different subarrays of one bank do not contend. */
uint64_t DramEpochReplay::pumOccKey(uint64_t bankKey, uint32_t sub) const {
    if (!pumParallel_) return bankKey;
    return bankKey * (uint64_t)std::max<uint32_t>(1, pumSubarrays_) + sub;
}

uint64_t DramEpochReplay::pumOccOf(uint64_t addr) const {
    if (!pumParallel_) return pumKeyOf(addr);
    return pumOccKey(pumKeyOf(addr), pumSubarrayOf(addr));
}

void DramEpochReplay::pumConfigure(uint32_t /*nFAW*/, uint32_t /*nRRD*/, double tckNs) {
    futex_lock(&lock_);
    /* The activation window and tRRD live in the replayed controller, which
     * reads them from the part record; the replay keeps only the DRAM clock
     * for converting its waits to nanoseconds. */
    pumTckNs_ = (tckNs > 0.0) ? tckNs : tckNs_;
    pumCfg_ = true;
    futex_unlock(&lock_);
}

uint64_t DramEpochReplay::pumClock() {
    futex_lock(&lock_);
    const uint64_t t = curTick_;
    futex_unlock(&lock_);
    return t;
}

std::string DramEpochReplay::pumWindowName() {
    futex_lock(&lock_);
    std::string s = sys_ ? sys_->pimid_pum_window_name() : std::string();
    futex_unlock(&lock_);
    return s;
}

/* (1.14.19) One PuM operation is one replay record.  The record carries the
 * calling core and interface, its charge (the operation's uncontended command
 * time plus the interface's measured PuM wait and any copy traffic), its
 * stamp and epoch, and the primitive list with each primitive's DRAM-tick
 * duration and weighted window tokens.  Nothing here advances the replay
 * clock: the record joins pending_ like an ordinary record, and replayEpoch
 * releases it in stamp order. */
void DramEpochReplay::recordPum(uint64_t epoch, uint64_t stamp, uint32_t unit, uint32_t slot, uint64_t row,
                                uint64_t lineAddr, uint32_t srcUnit, uint32_t srcSlot, uint64_t srcRow, uint64_t srcLine,
                                uint32_t srcBUnit, uint32_t srcBSlot, uint64_t srcBRow, uint64_t srcBLine,
                                uint32_t mi, uint32_t core, uint32_t chg, int mode,
                                const std::vector<pimid::PumPhase>& phases,
                                bool spanSet, uint32_t spanLo, uint32_t spanHi) {
    futex_lock(&lock_);
    /* (1.14.19) A PuM record whose epoch the cut has already folded is fed
     * alone, now: its plan joins its bank's queue at the controller's clock
     * while the operations still in flight are there, and no other record
     * moves.  It is not an epoch replay: replaying the moved-to epoch fed the
     * records other cores had already put there a second time, finalized its
     * price from a partial set and counted its epochs twice.  The record's
     * accounting still belongs to the epoch it is moved to, so it is added to
     * that epoch's pend and to recFeed at once, exactly as a late ordinary
     * record is counted when its epoch folds; the cut folds the epoch once and
     * finalizes it once.  Nothing on this path ticks the controller: the
     * record waits in its core's queue (clRelease) and is served by serveRel,
     * or is fed at the current clock (feedWaiting) and, if its release is
     * still ahead, queued for that tick (clQueue). */
    bool feed_now = false;
    if (cutMode_ && anyFolded_ && epoch <= lastFolded_) { epoch = lastFolded_ + 1; feed_now = true; late_++; }
    uint32_t ch = 0;
    /* (1.14.19) Under serial, compose the record address exactly as before
     * subarray-parallel support so replayEpoch tie-breaking stays invariant. */
    const uint64_t addr = pumParallel_
        ? composeAddr(unit, slot, row, lineAddr >> lineBits_, &ch)
        : composeAddr(unit, 0, 0, lineAddr, &ch);
    uint32_t sch = ch, sbch = ch;
    const uint64_t srcAddr = (pumParallel_ && srcLine)
        ? composeAddr(srcUnit, srcSlot, srcRow, srcLine >> lineBits_, &sch) : 0;
    const uint64_t srcBAddr = (pumParallel_ && srcBLine)
        ? composeAddr(srcBUnit, srcBSlot, srcBRow, srcBLine >> lineBits_, &sbch) : 0;
    PumJob j;
    j.id = pumNextId_++;
    j.stamp = stamp;
    j.target = (uint64_t)((double)stamp * ticksPerCycle_);
    if (cutMode_) j.target += roiTick0_;
    j.epoch = epoch;
    j.bankKey = pumKeyOf(addr);
    j.key = pumOccOf(addr);
    j.addr = addr;
    j.sub = pumSubarrayOf(addr);
    j.srcSub = (pumParallel_ && srcAddr) ? pumSubarrayOf(srcAddr) : j.sub;
    bool hasLisa = false;
    for (const auto& ph : phases) if (ph.kind == pimid::PUM_PRIM_LISA) { hasLisa = true; break; }
    j.hasLisa = hasLisa;
    j.subLo = j.subHi = j.sub;
    if (pumParallel_ && hasLisa) {
        if (spanSet) {
            const uint32_t maxSub = std::max<uint32_t>(1, pumSubarrays_) - 1;
            j.subLo = std::min(spanLo, maxSub);
            j.subHi = std::max(j.subLo, std::min(spanHi, maxSub));
        } else {
            if (srcAddr && pumKeyOf(srcAddr) == j.bankKey) {
                const uint32_t sa = pumSubarrayOf(srcAddr);
                j.subLo = std::min(j.subLo, sa);
                j.subHi = std::max(j.subHi, sa);
            }
            if (srcBAddr && pumKeyOf(srcBAddr) == j.bankKey) {
                const uint32_t sb = pumSubarrayOf(srcBAddr);
                j.subLo = std::min(j.subLo, sb);
                j.subHi = std::max(j.subHi, sb);
            }
        }
    }
    j.mi = mi;
    j.core = core;
    j.chg = chg;
    j.mode = mode;
    j.unit = unit;
    j.phases = phases;
    Rec rc{};
    rc.stamp = stamp; rc.addr = addr; rc.mi = mi; rc.wr = 0; rc.ch = ch;
    rc.chg = chg; rc.core = core; rc.hold = 1; rc.pum = (uint32_t)j.id;
    if (core < kRecCores && waitTot_ && roiMarked_ && !runEndMarked_) waitAtRec_[core].store(waitTot_[core].load(std::memory_order_relaxed), std::memory_order_relaxed);   // (1.14.38): as an ordinary held record (heldEnd)
    if (core < kRecCores && syncP_ && syncP_[core].exchange(0, std::memory_order_relaxed)) rc.sync = 1;
    if (core < kRecCores && seqA_) {
        rc.seq = ++seqA_[core];
        if (roiMarked_ && stamp > maxS_[core]) maxS_[core] = stamp;
    }
    if (clOn() && roiMarked_ && core != ~0u && core < kRecCores) {
        /* the same delay and refund bookkeeping an ordinary held record gets */
        auto k = cl_.find(core);
        if (k != cl_.end() && k->second.pendDly) {
            rc.dly = (int32_t)std::max<int64_t>(INT32_MIN, std::min<int64_t>(k->second.pendDly, INT32_MAX));
            k->second.pendDly -= rc.dly;
        }
        if (rc.hold && rc.chg) {
            const uint32_t take = refTake(core, (int64_t)rc.chg);
            if (take) {
                const double tu = (double)take / ovA_[core].load(std::memory_order_relaxed);
                pool_[core].fetch_sub(take, std::memory_order_relaxed);
                used_[core].fetch_add((int64_t)std::llround(tu * 1024.0), std::memory_order_relaxed);
                rc.ref = take; rc.refT = (float)tu; recRefund_ += take;
                if (k != cl_.end()) ledAdd(k->second, rc.seq, (double)std::llround(tu * 1024.0) / 1024.0);
            }
        }
    }
    pumRecs_[j.id] = std::move(j);
    pumCell_ = true;
    if (!feed_now) {
        std::vector<Rec>& pv = pending_[epoch];
        pv.push_back(rc);
        if (pv.size() == 1) pendNe_.insert(epoch);
    } else {
        /* keep the moved-to epoch in the cut's path even when no other
         * record lands in it, so its price is folded once at the cut */
        if (pending_.find(epoch) == pending_.end()) pending_[epoch] = std::vector<Rec>();
        EpochAcc& acc = acc_[epoch];
        if (acc.sum.empty()) { acc.sum.assign(kPriceKinds * (size_t)numMIs_, 0); acc.cnt.assign(kPriceKinds * (size_t)numMIs_, 0); }
        acc.pend += 1;
        std::vector<Rec> one(1, rc);
        recFeed(acc, one);
        uint64_t target = (uint64_t)((double)rc.stamp * ticksPerCycle_);
        if (cutMode_) target += roiTick0_;
        const bool out = (closeArmed_ && target > closeTick_) || rc.tail;   // as replayEpoch
        if (out) pastEndRecs_++;
        Waiting w{rc, epoch, target, out, 0, 0, 0};
        CoreCL* k = clCore(rc.core);
        if (k) {   // closed loop: its core's queue, released as the core can issue it
            if (rc.ife) k->ifeQ++;
            k->fifo.push_back(w); clHeld_++;
            if (rc.hold) k->live.insert(rc.seq);
            clRelease(*k);
            serveRel();
        } else if (target <= curTick_) {   // open loop: released at the controller's clock, lateness carried
            if (target < curTick_) { w.late = curTick_ - target; w.target = curTick_; }
            w.id = nextId_++; w.feed = curTick_;
            feedWaiting(w);
        } else {
            clQueue(w, target);   // its tick is still ahead: the clock serves it there
        }
    }
    futex_unlock(&lock_);
}

uint32_t DramEpochReplay::pumWaitPrice(uint32_t mi, uint64_t epoch) {
    /* (1.14.19) The same per-interface, per-kind one-epoch-lag price an
     * ordinary access is charged by (serviceLatency), for the PuM wait slot;
     * it reads the previous epoch, never this operation's own record. */
    return serviceLatency(mi, epoch, false, false, true);
}

void DramEpochReplay::pumStats(uint64_t& ops, uint64_t& tokens, uint64_t& tfawWaits, uint64_t& bankWaits,
                               uint64_t& trrdWaits, uint64_t& refreshWaits, uint64_t& pdWaits, uint64_t& preWaits,
                               double& tfawWaitNs, double& bankWaitNs, double& trrdWaitNs,
                               double& refreshWaitNs, double& pdWaitNs, double& preWaitNs, uint64_t& measCycles,
                               uint64_t& chgCycles, uint64_t& lateN, uint64_t& lateT,
                               uint64_t& pdEntries, uint64_t& pdExits, uint64_t& spanCycles) {
    futex_lock(&lock_);
    ops = pumOps_; tokens = pumTokens_; tfawWaits = pumTfawWaits_; bankWaits = pumBankWaits_;
    trrdWaits = pumTrrdWaits_; refreshWaits = pumRefreshWaits_; pdWaits = pumPdWaits_; preWaits = pumPreWaits_;
    const double tck = (pumTckNs_ > 0.0) ? pumTckNs_ : 1.0;
    tfawWaitNs = pumTfawWaitTicks_ * tck; bankWaitNs = pumBankWaitTicks_ * tck;
    trrdWaitNs = pumTrrdWaitTicks_ * tck; refreshWaitNs = pumRefreshWaitTicks_ * tck;
    pdWaitNs = pumPdWaitTicks_ * tck;
    preWaitNs = pumPreWaitTicks_ * tck;
    measCycles = pumMeasCycles_; chgCycles = pumChgCycles_;
    lateN = lateN_; lateT = lateT_;
    pdEntries = pdExits = 0;
    if (sys_) sys_->pimid_pum_pd(pdEntries, pdExits);
    const double tpc = (ticksPerCycle_ > 0.0) ? ticksPerCycle_ : 1.0;
    spanCycles = (pumSpanSet_ && pumLastDone_ > pumFirstRel_)
                     ? (uint64_t)std::llround((double)(pumLastDone_ - pumFirstRel_) / tpc) : 0;
    futex_unlock(&lock_);
}

/* (1.14.19) Release an ordinary record at its tick: a record to a bank a PuM
 * operation owns waits in that bank's own queue, not in the channel door, so
 * the other banks of the channel keep being served.  Its feed tick is kept, so
 * its measured latency still starts when it first reached the replay. */
void DramEpochReplay::feedWaiting(Waiting& w) {
    if (w.r.pum) { pumEnqueue(w); return; }
    if (pumCell_ && !par()) {
        const uint64_t key = pumOccOf(w.r.addr);
        const bool held = pumParallel_ ? (pumSpanCnt_.find(key) != pumSpanCnt_.end())
                                       : (pumJobs_.find(key) != pumJobs_.end());
        if (held) {
            if (!w.feed) w.feed = curTick_;
            pumAfter_[key].push_back(w);
            return;
        }
    }
    const uint32_t key = doorKey(w.r);
    std::deque<Waiting>& q = doors_[key];
    if (!q.empty() || !acceptOne(w)) {
        if (isHostMi(w.r.mi)) doorHost_[key]++;
        else if (hostMis_ > 0) {
            const auto h = doorHost_.find(key);
            if (h != doorHost_.end() && h->second > 0) { w.behindHost = true; w.doorAt = curTick_; peBehindHost_++; }
        }
        q.push_back(w); waitingN_++;
    }
}

/* (1.14.19) A PuM record reached its tick: move its plan to its bank's PuM
 * queue.  The queue is served by pumTick as the controller advances. */
void DramEpochReplay::pumEnqueue(const Waiting& w) {
    auto ri = pumRecs_.find(w.r.pum);
    if (ri == pumRecs_.end()) return;
    PumJob j = std::move(ri->second);
    pumRecs_.erase(ri);
    j.target = w.target;   /* its release tick (the core's shift included) */
    j.out = w.out;
    j.seq = w.r.seq;
    j.late = w.late;       /* (1.14.19) settle its lateness as an ordinary record does */
    j.headFrom = curTick_;
    j.enqOrder = ++pumEnqSeq_;
    /* (1.14.19) the PuM span starts at the first release tick. */
    if (!pumSpanSet_ || j.target < pumFirstRel_) { pumFirstRel_ = j.target; pumSpanSet_ = true; }
    if (pimid::debugChecks()) {
        /* (1.14.19) records of one occupancy unit serialize: name the ones
         * that overlap and are about to queue behind an earlier operation (the
         * bank, or under pim.pe.pum.subarrays: parallel the subarray). */
        auto q = pumJobs_.find(j.key);
        if (q != pumJobs_.end() && !q->second.empty())
            info("[pum] overlap id=%lu key=%lu release=%lu behind=%lu",
                 (unsigned long)j.id, (unsigned long)j.key, (unsigned long)j.target,
                 (unsigned long)q->second.back().id);
        info("[pum] enqueue id=%lu key=%lu tick=%lu late=%lu",
             (unsigned long)j.id, (unsigned long)j.key, (unsigned long)curTick_, (unsigned long)j.late);
    }
    if (pumParallel_) {
        for (uint32_t v = j.subLo; v <= j.subHi; v++) pumSpanCnt_[pumOccKey(j.bankKey, v)]++;
    }
    pumJobs_[j.key].push_back(std::move(j));
}

/* (1.14.19) Run the per-bank PuM queues.  The head of a bank starts only when
 * the bank's earlier accepted ordinary requests have completed; the primitive
 * then enters the replayed controller through pimid_pum_try, which closes an
 * open row and raises the bank node's ready clocks for the primitive's end.
 * One primitive per visit; back-to-back primitives of one operation continue
 * at the next tick (or at once when the previous end has passed). */
void DramEpochReplay::pumTick() {
    /* (1.14.19) each waiting tick is booked to the constraint that ends last
     * (the controller's PumWaitCause); a primitive counts a cause once, its
     * wait ticks every tick.  A job behind another on its bank is waiting for
     * that bank every tick, so its queue wait is booked too, not only the
     * front job's. */
    auto book = [this](PumJob& j, uint32_t c) {
        if (c == 0 || c >= kPumWaitCauses) return;
        j.waitTicks[c]++;
        const bool first = !(j.waitMask & (1u << c));
        if (first) { j.waitMask |= (1u << c); j.waitN[c]++; }
        /* the run totals are booked as they happen, so a job that a drain
         * bound leaves unfinished still reports its cause */
        switch (c) {
            case kPumWaitWindow: pumTfawWaitTicks_++; if (first) pumTfawWaits_++; break;
            case kPumWaitBank: pumBankWaitTicks_++; if (first) pumBankWaits_++; break;
            case kPumWaitTrrd: pumTrrdWaitTicks_++; if (first) pumTrrdWaits_++; break;
            case kPumWaitRefresh: pumRefreshWaitTicks_++; if (first) pumRefreshWaits_++; break;
            case kPumWaitPd: pumPdWaitTicks_++; if (first) pumPdWaits_++; break;
            case kPumWaitPre: pumPreWaitTicks_++; if (first) pumPreWaits_++; break;
            default: break;
        }
    };
    std::vector<uint64_t> keys;
    keys.reserve(pumJobs_.size());
    for (const auto& kv : pumJobs_) keys.push_back(kv.first);
    if (pumParallel_ && keys.size() > 1) {
        std::sort(keys.begin(), keys.end(), [this](uint64_t a, uint64_t b) {
            const auto ia = pumJobs_.find(a), ib = pumJobs_.find(b);
            const uint64_t oa = (ia != pumJobs_.end() && !ia->second.empty()) ? ia->second.front().enqOrder : ~0ull;
            const uint64_t ob = (ib != pumJobs_.end() && !ib->second.empty()) ? ib->second.front().enqOrder : ~0ull;
            return oa < ob;
        });
    }
    for (uint64_t key : keys) {
        auto fit = pumJobs_.find(key);
        if (fit == pumJobs_.end()) continue;
        for (size_t qi = 1; qi < fit->second.size(); qi++)   // (1.14.19) queued behind the head: a bank wait
            book(fit->second[qi], kPumWaitBank);
        bool again = true;
        while (again && !fit->second.empty()) {
            again = false;
            PumJob& j = fit->second.front();
            if (j.ph >= j.phases.size()) { pumDone(fit); break; }
            if (j.left == 0) {
                j.left = j.phases[j.ph].count;
                j.dur = j.phases[j.ph].durTicks;
                if (j.left == 0) { j.ph++; again = true; continue; }
            }
            if (j.inPrim) {
                if (curTick_ >= j.primEnd) {
                    j.inPrim = false;
                    if (--j.left == 0) j.ph++;
                    again = true;
                }
                continue;
            }
            if (pumParallel_ && !j.active) {
                bool overlapAhead = false;
                for (const auto& okv : pumJobs_) {
                    for (const PumJob& oj : okv.second) {
                        if (oj.id == j.id || oj.bankKey != j.bankKey) continue;
                        if (oj.subHi < j.subLo || oj.subLo > j.subHi) continue;
                        if (oj.active || oj.enqOrder < j.enqOrder) { overlapAhead = true; break; }
                    }
                    if (overlapAhead) break;
                }
                if (overlapAhead) {
                    book(j, kPumWaitBank);
                    continue;
                }
            }
            uint32_t outCount = 0;
            if (pumParallel_) {
                for (uint32_t v = j.subLo; v <= j.subHi; v++) {
                    auto po = pumOut_.find(pumOccKey(j.bankKey, v));
                    if (po != pumOut_.end()) outCount += po->second;
                }
            } else {
                auto po = pumOut_.find(key);
                if (po != pumOut_.end()) outCount = po->second;
            }
            if (outCount > 0) {
                if (pimid::debugChecks() && !(j.waitMask & (1u << 7))) {
                    j.waitMask |= (1u << 7);
                    info("[pum] bank wait id=%lu key=%lu out=%u tick=%lu",
                         (unsigned long)j.id, (unsigned long)key, outCount, (unsigned long)curTick_);
                    for (const auto& iv : inflight_) {
                        bool match = (iv.second.bank == key);
                        if (!match && pumParallel_) {
                            for (uint32_t v = j.subLo; v <= j.subHi; v++)
                                if (iv.second.bank == pumOccKey(j.bankKey, v)) { match = true; break; }
                        }
                        if (match)
                            info("[pum] bank inflight id=%lu core=%u wr=%u remaining=%u issue=%lu",
                                 (unsigned long)iv.first, iv.second.core, (unsigned)iv.second.wr,
                                 iv.second.remaining, (unsigned long)iv.second.issueTick);
                    }
                }
                book(j, kPumWaitBank);
                continue;   /* the span's earlier requests first */
            }
            const pimid::PumPhase& ph = j.phases[j.ph];
            const uint64_t tokens = (j.mode == 3) ? 0 : ph.tokensMilli;
            uint64_t end = 0;
            int cause = 0;
            uint64_t cause_at = 0;
            /* (1.14.19) a job whose primitives include LISA occupies every
             * subarray of its span (covering dst, src_a and src_b) in the
             * controller as well as in the replay. */
            int subLo = -1, subHi = -1;
            if (pumParallel_ && j.hasLisa) {
                subLo = (int)j.subLo;
                subHi = (int)j.subHi;
            }
            if (!sys_->pimid_pum_try(j.addr, (uint32_t)tokens, j.mode, j.dur, end, cause, cause_at, subLo, subHi)) {
                if (cause == 0 && pimid::debugChecks() && !(j.waitMask & (1u << 8))) {
                    j.waitMask |= (1u << 8);
                    info("[pum] no-start id=%lu tick=%lu dur=%lu ph=%zu left=%lu phases=%zu",
                         (unsigned long)j.id, (unsigned long)curTick_, (unsigned long)j.dur,
                         j.ph, (unsigned long)j.left, j.phases.size());
                }
                book(j, (uint32_t)cause);
                continue;
            }
            j.active = true;
            if (pimid::debugChecks() && j.ph == 0 && j.primStart == 0)
                info("[pum] start id=%lu key=%lu ph=%zu/%zu start=%lu end=%lu",
                     (unsigned long)j.id, (unsigned long)key, j.ph, j.phases.size(),
                     (unsigned long)curTick_, (unsigned long)end);
            j.inPrim = true;
            j.primStart = curTick_;
            if (!j.prim0Set) { j.prim0 = curTick_; j.prim0Set = true; }   // (1.14.19) the first primitive's start, kept for the record line
            j.primEnd = (uint64_t)end;
            j.headFrom = (uint64_t)end;
            j.waitMask = 0;   // the next primitive counts its own causes
            pumTokens_ += tokens;
            again = true;
        }
    }
}

/* (1.14.19) A PuM operation completed: its measured latency is the completion
 * tick less the tick it was released, converted to its interface's cycles;
 * measured - charged settles through recDone and the core's closed loop, as the
 * PE's ordinary blocking accesses do.  The interface's PuM wait slot takes the
 * part above the charge for the next epoch's price. */
void DramEpochReplay::pumDone(std::map<uint64_t, std::deque<PumJob>>::iterator it) {
    const uint64_t key = it->first;
    PumJob j = std::move(it->second.front());
    it->second.pop_front();
    if (it->second.empty()) pumJobs_.erase(it);
    if (pumParallel_) {
        for (uint32_t v = j.subLo; v <= j.subHi; v++) {
            const uint64_t sk = pumOccKey(j.bankKey, v);
            auto si = pumSpanCnt_.find(sk);
            if (si != pumSpanCnt_.end() && --si->second == 0) pumSpanCnt_.erase(si);
        }
    }
    if (pimid::debugChecks()) info("[pum] done id=%lu key=%lu tick=%lu ops=%lu",
                                   (unsigned long)j.id, (unsigned long)key, (unsigned long)curTick_, (unsigned long)pumOps_);
    const double tpc = (j.mi < miTicksPerCycle_.size()) ? miTicksPerCycle_[j.mi] : ticksPerCycle_;
    const uint64_t done = curTick_ + 1;
    uint64_t meas = (done > j.target) ? (uint64_t)std::llround((double)(done - j.target) / tpc) : 1;
    if (!meas) meas = 1;
    if (done > pumLastDone_) pumLastDone_ = done;   // (1.14.19) the PuM span's end
    if (pimid::debugChecks()) {
        /* (1.14.19) one line per record gives its timeline and the bank it
         * occupied: stamp on the core's clock, the release tick the replay
         * gave it, the first primitive's start, its completion, and the
         * charged and measured cycles. */
        uint64_t k = pumKeyOf(j.addr);
        int v[16] = {0};
        for (int l = std::min(bankIdx_, 15); l >= 0; l--) {
            const uint64_t c = (uint64_t)std::max(1, counts_[l]);
            v[l] = (int)(k % c); k /= c;
        }
        int wl = sys_ ? sys_->pimid_pum_window_level() : -1;
        uint64_t wu = pumKeyOf(j.addr), wdiv = 1;
        for (int l = wl + 1; l <= bankIdx_; l++) wdiv *= (uint64_t)std::max(1, counts_[l]);
        wu /= std::max<uint64_t>(1, wdiv);
        if (pumParallel_ && j.hasLisa) {
            info("[pum] record core=%u unit=%u stamp=%lu release=%lu first=%lu done=%lu chg=%u meas=%lu "
                 "key=%lu channel=%d rank=%d bankgroup=%d bank=%d sub=%u span=%u..%u window_unit=%d",
                 j.core, j.unit, (unsigned long)j.stamp, (unsigned long)j.target,
                 (unsigned long)j.prim0, (unsigned long)done, j.chg, (unsigned long)meas,
                 (unsigned long)j.key, v[0], (bankIdx_ >= 1) ? v[1] : 0,
                 (bankIdx_ >= 2) ? v[2] : 0, (bankIdx_ >= 3) ? v[3] : 0, j.sub,
                 j.subLo, j.subHi, (int)wu);
        } else {
            info("[pum] record core=%u unit=%u stamp=%lu release=%lu first=%lu done=%lu chg=%u meas=%lu "
                 "key=%lu channel=%d rank=%d bankgroup=%d bank=%d sub=%u window_unit=%d",
                 j.core, j.unit, (unsigned long)j.stamp, (unsigned long)j.target,
                 (unsigned long)j.prim0, (unsigned long)done, j.chg, (unsigned long)meas,
                 (unsigned long)j.key, v[0], (bankIdx_ >= 1) ? v[1] : 0,
                 (bankIdx_ >= 2) ? v[2] : 0, (bankIdx_ >= 3) ? v[3] : 0, j.sub, (int)wu);
        }
    }
    auto a = acc_.find(j.epoch);
    if (a != acc_.end() && !j.out) {
        const uint32_t slot = priceSlot(j.mi, false, false, true);
        const uint32_t w = (meas > j.chg) ? (uint32_t)(meas - j.chg) : 0;
        if (slot < a->second.sum.size()) { a->second.sum[slot] += w; a->second.cnt[slot] += 1; }
        compNote(slot, w);
    }
    pumOps_++;
    pumMeasCycles_ += meas;
    pumChgCycles_ += j.chg;
    /* the wait totals were booked by pumTick as each tick happened */
    /* (1.14.19) a record released behind the clock settles its lateness as an
     * ordinary blocking record does: measured + late/tpc, through recDone. */
    const uint64_t lateCyc = (j.late && tpc > 0.0) ? (uint64_t)((double)j.late / tpc + 0.5) : 0;
    recDone(a, j.core, j.mi, false, true, j.out, false, meas + lateCyc, j.chg, done, 0, j.seq);
    if (clOn() && j.core != ~0u) {
        auto k = cl_.find(j.core);
        if (k != cl_.end()) {
            if (k->second.out) k->second.out--;
            liveDone(j.core, j.seq);
            k->second.lastDoneT = done;
            k->second.lastChgEndS = k->second.pendChgEndS;
            if (!j.out && roiMarked_) { k->second.roiDoneT = done; k->second.roiChgEndS = k->second.pendChgEndS; }
            clRelease(k->second);
        }
    }
    if (a != acc_.end() && a->second.pend > 0 && --a->second.pend == 0 && a->second.fed) finalizeEpoch(j.epoch);
    if (pumParallel_) {
        for (uint32_t v = j.subLo; v <= j.subHi; v++) pumFlush(pumOccKey(j.bankKey, v));
    } else {
        pumFlush(key);
    }
}

/* (1.14.19) The bank is free: release the ordinary records that arrived after
 * its PuM operation, in their order, through the normal door path.  Their feed
 * ticks are unchanged, so their measured latency includes the wait for the
 * operation.  Another PuM operation queued for the same bank takes them again. */
void DramEpochReplay::pumFlush(uint64_t key) {
    auto pit = pumAfter_.find(key);
    if (pit == pumAfter_.end()) return;
    std::deque<Waiting> q = std::move(pit->second);
    pumAfter_.erase(pit);
    for (auto& w : q) feedWaiting(w);
}

uint64_t DramEpochReplay::pumHeldCount() const {
    /* (1.14.19) count the primitives still to run, not only the jobs: a
     * primitive's completion must show the drain progress, or a whole
     * operation in flight looks idle for kDrainIdleBound ticks. */
    uint64_t n = 0;
    for (const auto& kv : pumJobs_) {
        for (const PumJob& j : kv.second) {
            uint64_t rem = 0;
            if (j.ph < j.phases.size()) {
                rem = j.left ? j.left : j.phases[j.ph].count;
                for (size_t k = j.ph + 1; k < j.phases.size(); k++) rem += j.phases[k].count;
            }
            n += std::max<uint64_t>(1, rem);
        }
    }
    for (const auto& kv : pumAfter_) n += kv.second.size();
    return n;
}

bool DramEpochReplay::acceptOne(Waiting& w) {
    const Rec& r = w.r;
    /* (1.14.19) the bank key of this record, so its completion releases the
     * PuM operation waiting for the bank's earlier requests. */
    uint64_t pKey = ~0ull;
    if (pumCell_ && !par()) pKey = pumOccOf(r.addr);
    const uint64_t lineBytes = 1ull << lineBits_;
    const uint32_t nb = burstsOf(r.mi);   // (1.14.22): a PE line at a chip split costs the chip's column commands, a host line the rank's
    const uint64_t step = (chipSplit_ && !isHostMi(r.mi)) ? peStep_ : lineBytes / burstsPerLine_;
    const int typeId = r.wr ? Ramulator::Request::Type::Write : Ramulator::Request::Type::Read;
    for (; w.b < nb; ++w.b) {
        const uint64_t id = w.id;
        auto cb = [this, id](Ramulator::Request& rq) {
            auto it = inflight_.find(id);
            if (it == inflight_.end()) return;
            Inflight& f = it->second;
            if (traceF_) {   // (1.14.21): the coordinates of the request's first burst
                auto ti = traceOpen_.find(id);
                if (ti != traceOpen_.end() && !ti->second.have) {
                    ti->second.have = true;
                    for (int k = 0; k < 6; ++k) if (trLv_[k] >= 0 && trLv_[k] < (int)rq.addr_vec.size()) ti->second.c[k] = rq.addr_vec[(size_t)trLv_[k]];
                }
            }
            if (f.remaining > 1) { f.remaining--; return; }
            if (traceF_) traceDone(id, curTick_ + 1);   // (1.14.21)
            if (f.unit != ~0u) serveNote(f.unit, f.issueTick, curTick_ + 1, f.wr);   // (1.14.27)
            const uint64_t lat = (curTick_ + 1 > f.issueTick) ? (curTick_ + 1 - f.issueTick) : 1;
            /* 1.12.18: in the interface's own cycles (a host interface: host cycles) */
            const double tpc = (f.mi < miTicksPerCycle_.size()) ? miTicksPerCycle_[f.mi] : ticksPerCycle_;
            uint64_t latCyc = (uint64_t)((double)lat / tpc + 0.5);
            const uint64_t ep = f.epoch;
            auto a = acc_.find(ep);
            bool account = true;
            if (f.grp) {   /* 1.12.18: a lock-step host request completes with its slowest chip copy */
                auto& g = grpLat_[f.grp];
                if (g.first == 0) g.first = chips_;
                if (latCyc > g.second) g.second = latCyc;
                if (--g.first > 0) account = false; else { latCyc = g.second; grpLat_.erase(f.grp); }
            }
            double lineMeas = 0.0;
            if (account) {
            const uint64_t priceLat = ttPriceLat(f.mi, f.issueTick, curTick_ + 1, latCyc);   // (1.14.27): take hold wait out of the rolling price
            if (!f.posted && !f.accp) { const uint32_t sl = priceSlot(f.mi, f.wr, f.pfr, false, f.line);   // (1.12.189): the request's kind (a write with posted stores: noted at acceptance)
              if (a != acc_.end() && sl < a->second.sum.size()) { a->second.sum[sl] += priceLat; a->second.cnt[sl] += 1; } }
            if (!f.ns || !f.gated) {
                const uint64_t meas = priceLat + (uint64_t)((double)f.late / tpc + 0.5);
                lineMeas = (double)meas;
                recDone(a, f.core, f.mi, f.wr, f.hold, f.out, f.boot, meas, f.chg, curTick_ + 1,   // (1.14.27): with its reply (netDone)
                        f.gated ? f.dmab : 0, f.seq, f.net);   // (1.12.189); (1.12.216): seq, and the wait behind the clock (late)
            }
            if (!f.out && !f.posted && !f.accp) compNote(priceSlot(f.mi, f.wr, f.pfr, false, f.line), priceLat);   // (1.12.189)
            if (f.out && f.chg && !f.boot && f.mi < outPriced_.size()) { outPriced_[f.mi]++; outChgLat_[f.mi] += f.chg - std::min(f.chg, f.ref); }   // (1.12.153); (1.12.189): not a bootstrap charge; the charge after its refund
            if (f.out) raw_.olat += latCyc;   // 1.12.18
            else if (isHostMi(f.mi)) {
                raw_.hlat += latCyc;
                if (!f.wr) raw_.hrlat += latCyc;   // (1.12.189)
                if (latCyc < hLatMin_) hLatMin_ = latCyc;
                if (latCyc > hLatMax_) hLatMax_ = latCyc;
            } else raw_.lat += latCyc;
            }
            if (pumCell_ && f.bank != ~0ull) {   // (1.14.19): the bank's ordinary request completed
                auto po = pumOut_.find(f.bank);
                if (po != pumOut_.end() && po->second) po->second--;
            }
            outstanding_--;
            if (!f.out && roiMarked_) lastRoiDone_ = curTick_;   // (1.12.189)
            if (!f.out && f.hold && roiMarked_ && curTick_ + 1 > lastHeldDone_) { lastHeldDone_ = curTick_ + 1; }   // (1.12.189): a core waited for it
            const bool gated = f.gated; const uint32_t fcore = f.core; const bool fdma = f.dmab != 0, fhold = f.hold, fout = f.out;   // (1.12.189)
            const bool fpfg = f.pfg; const uint32_t fpfTag = f.pfTag; const uint64_t fseq = f.seq;   // (1.12.216): fseq
            const uint32_t ffence = f.fence;   // (1.13.2)
            const uint64_t fns = f.ns;         // (1.14.27)
            const uint64_t fline = f.own ? f.tag : 0; const bool fife = f.ife; const uint32_t fchg = f.chg, fref = f.ref; const int64_t fref1024 = f.ref1024;   // (1.14.72)
            if (f.join && !f.posted) joinDone_.push_back(JoinDone{f.core, f.seq, (double)(curTick_ + 1 - roiTick0_) / ticksPerCycle_});   // (1.14.27)
            if (fpfTag && fcore < kPfCores) {   // a prefetch's replayed completion: its consumer's wait settles once the earlier ones have
                const int64_t delta = (int64_t)ttPriceLat(f.mi, f.issueTick, curTick_ + 1, latCyc) - (int64_t)f.chg;   // (1.14.27): without the hold window, as the settlement above
                int64_t corr = 0;
                {
                    PfShard& k = g_pfSh[fcore];
                    std::lock_guard<std::mutex> g(k.m);
                    auto pe = k.ent.find(fpfTag);
                    if (pe != k.ent.end()) {
                        if (pe->second.dropped) k.ent.erase(pe);   // no request will wait for it
                        else {
                            pe->second.delta = f.out ? 0 : delta; pe->second.done = true;
                            if (pe->second.cons) corr = pfDrain(k);
                        }
                    }
                }
                if (corr) pfApply(fcore, corr);
            }
            inflight_.erase(it);
            if (ffence) fenceDone(ffence, curTick_ + 1);   // (1.13.2): one of a flush's writebacks is in its bank
            if (fpfg) {   // the prefetch frees its core's superqueue entry
                auto k = cl_.find(fcore);
                if (k != cl_.end()) { if (k->second.pfOut) k->second.pfOut--; if (!gated) clRelease(k->second); }
            }
            if (fns && gated) { netReply(fns, curTick_ + 1, false); return; }   // (1.14.27): the rest with its reply
            if (fns) {   // a writeback: no core waits for it; its acknowledgement loads the network
                auto n = netAcc_.find(fns);
                if (n != netAcc_.end()) { const NetLeg& l = n->second.l; if (l.rmsg) netSend_(0, true, l.dst, l.src, l.rctrl != 0, l.tagResp, devOf(curTick_ + 1)); netAcc_.erase(n); }
            }
            if (gated) {   // (1.12.189): the core can issue its next access
                auto k = cl_.find(fcore);
                if (k != cl_.end()) {
                    if (k->second.out) k->second.out--;
                    if (fife && k->second.outI) k->second.outI--;
                    if (fhold) liveDone(fcore, fseq);   // (1.12.216)
                    if (fhold && !fdma) { k->second.lastDoneT = curTick_ + 1; k->second.lastChgEndS = k->second.pendChgEndS;
                                          if (!fout && roiMarked_) { k->second.roiDoneT = curTick_ + 1; k->second.roiChgEndS = k->second.pendChgEndS; } }
                    if (fline && k->second.line.on) k->second.line.ended(fline - 1, lineExtra(lineMeas, fchg, fref), fref1024);
                    clRelease(k->second);
                }
            }
            if (a != acc_.end() && a->second.pend > 0 && --a->second.pend == 0 && a->second.fed) finalizeEpoch(ep);
        };
        if (!fe_->receive_external_requests(typeId, (Ramulator::Addr_t)(r.addr + w.b * step),
                                            (isHostMi(r.mi) ? 1 : 0) + (w.out ? 2 : 0) + (r.shadow ? 3 : 0), cb))   /* 1.12.18: +3 = a lock-step shadow copy */   // 1.12.18: +2 = outside the ROI; source_id 1 = host
            return false;   // the queue is full: the record waits at the door
        if (w.b == 0) {   // the request has entered the controller: in flight from now
            /* (1.12.145): the latency is counted from the tick the record reached the
             * door (its stamp, or later when the replay clock already stood past it). A request that waited
             * at a full queue's door was waiting for this controller; its latency used to start only when it
             * entered the queue, so the wait was charged to no core. */
            inflight_[w.id] = Inflight{nb, std::min<uint64_t>(w.feed, curTick_), r.mi, r.wr != 0, w.out, w.epoch, r.grp, r.chg, r.core, r.hold != 0, r.boot != 0, w.gated, r.ref};
            inflight_[w.id].fence = r.fence;   // (1.13.2)
            inflight_[w.id].unit = r.unit; inflight_[w.id].net = r.net != 0; inflight_[w.id].join = r.join != 0; inflight_[w.id].ns = r.ns;   // (1.14.27)
            inflight_[w.id].dmab = r.dmab; inflight_[w.id].line = r.line != 0;   // (1.12.189)
            inflight_[w.id].seq = r.seq; inflight_[w.id].late = w.late;   // (1.12.216)
            inflight_[w.id].own = w.line; inflight_[w.id].ife = w.ife; inflight_[w.id].tag = r.tag; inflight_[w.id].ref1024 = r.ref1024;   // (1.14.72)
            inflight_[w.id].pfg = w.pfg; inflight_[w.id].pfTag = r.pfTag; inflight_[w.id].pfr = r.pf != 0;
            if (traceF_ && !r.shadow && traceRows_ < kTraceRowMax) {   // (1.14.21): the request has entered the controller
                TraceRow t;
                t.seq = traceSeq_++; t.tick = curTick_; t.addr = r.addr; t.src = r.core; t.host = isHostMi(r.mi); t.wr = r.wr != 0;
                t.injTick = w.target; t.core = r.core; t.pseq = r.seq; t.mi = r.mi;
                t.roi = roiMarked_ && !w.out;
                traceOpen_[w.id] = t;
            }
            if (pumCell_ && !par()) {
                inflight_[w.id].bank = pKey;
                pumOut_[pKey]++;
            }
            if ((w.gated || r.join) && r.wr) {   // (1.14.27): so does one of the network's closed loop; (1.12.189): a store holds its core until the controller takes it into its write queue (posted)
                Inflight& f = inflight_[w.id];
                const double tpc = (r.mi < miTicksPerCycle_.size()) ? miTicksPerCycle_[r.mi] : ticksPerCycle_;
                const uint64_t lat = (curTick_ + 1 > f.issueTick) ? (curTick_ + 1 - f.issueTick) : 1;
                const uint64_t latCyc = (uint64_t)((double)lat / tpc + 0.5);
                auto a = acc_.find(w.epoch);
                const uint64_t wrMeas = latCyc + (uint64_t)((double)w.late / tpc + 0.5);
                if (!r.ns) recDone(a, r.core, r.mi, true, true, w.out, r.boot != 0, wrMeas, r.chg, curTick_ + 1,
                        r.dmab, r.seq, r.net != 0);   // (1.12.216): seq, late
                if (!w.out && roiMarked_ && curTick_ + 1 > lastHeldDone_) { lastHeldDone_ = curTick_ + 1; }   // (1.12.189): its core goes on now
                /* the price of the interface's writes is what a store holds its core for, as for the reconciliation */
                if (!w.out) {
                    const uint32_t sl = priceSlot(r.mi, true);
                    const uint64_t priceLat = ttPriceLat(r.mi, f.issueTick, curTick_ + 1, latCyc);
                    if (a != acc_.end() && sl < a->second.sum.size()) { a->second.sum[sl] += priceLat; a->second.cnt[sl] += 1; }
                    compNote(sl, priceLat);
                }
                if (r.join) joinDone_.push_back(JoinDone{r.core, r.seq, (double)(curTick_ + 1 - roiTick0_) / ticksPerCycle_});   // (1.14.27): the loop's PE goes on now
                f.gated = false; f.hold = false; f.posted = true; f.own = false;   // its completion is neither noted nor releases the core again; pumOut_ stays until DRAM WR issue (WR-3)
                if (r.ns) { f.ns = 0; netReply(r.ns, curTick_ + 1, true); }   // (1.14.27): the core goes on with the acknowledgement
                auto k = (w.gated && !r.ns) ? cl_.find(r.core) : cl_.end();
                if (k != cl_.end()) {
                    if (k->second.out) k->second.out--;
                    liveDone(r.core, r.seq);   // (1.12.216)
                    if (!r.dmab) { k->second.lastDoneT = curTick_ + 1; k->second.lastChgEndS = k->second.pendChgEndS;   // (1.12.189)
                                   if (!w.out && roiMarked_) { k->second.roiDoneT = curTick_ + 1; k->second.roiChgEndS = k->second.pendChgEndS; } }
                    if (w.line && k->second.line.on) k->second.line.ended(r.tag - 1, lineExtra((double)wrMeas, r.chg, r.ref), r.ref1024);
                    clRelease(k->second);
                }
            }
            if (r.wr && !w.out && !inflight_[w.id].posted) {   // (1.12.189): a write no core waits for, priced as a store is
                Inflight& f = inflight_[w.id];
                const double tpc = (r.mi < miTicksPerCycle_.size()) ? miTicksPerCycle_[r.mi] : ticksPerCycle_;
                const uint64_t lat = (curTick_ + 1 > f.issueTick) ? (curTick_ + 1 - f.issueTick) : 1;
                const uint64_t latCyc = (uint64_t)((double)lat / tpc + 0.5);
                auto a = acc_.find(w.epoch);
                const uint32_t sl = priceSlot(r.mi, true);
                const uint64_t priceLat = ttPriceLat(r.mi, f.issueTick, curTick_ + 1, latCyc);
                if (a != acc_.end() && sl < a->second.sum.size()) { a->second.sum[sl] += priceLat; a->second.cnt[sl] += 1; }
                compNote(sl, priceLat);
                f.accp = true;
            }
            outstanding_++;
            if (curTick_ > w.target) {
                const uint64_t d = curTick_ - w.target;
                doorRecs_++; doorTicks_ += d; if (d > doorMax_) doorMax_ = d;
            }
            if (r.shadow) { /* 1.12.18: a shadow copy is not a request of its own */ }
            else if (w.out) {   // 1.12.18
                if (isHostMi(r.mi)) { raw_.ohreq++; if (r.wr) raw_.ohwr++; else raw_.ohrd++; }
                else { raw_.oreq++; if (r.wr) raw_.owr++; else raw_.ord++; }
                if (r.mi < outRd_.size()) { if (r.wr) outWr_[r.mi]++; else outRd_[r.mi]++; }
            }
            else if (isHostMi(r.mi)) { raw_.hreq++; if (r.wr) raw_.hwr++; else raw_.hrd++; }   // 1.12.18
            else { raw_.req++; if (r.wr) raw_.wr++; else raw_.rd++; }
        }
    }
    return true;
}

void DramEpochReplay::serveDoors() {
    for (auto& kv : doors_) {
        std::deque<Waiting>& q = kv.second;
        while (!q.empty() && q.front().target <= curTick_ && acceptOne(q.front())) {
            const Waiting& f = q.front();
            if (isHostMi(f.r.mi)) { uint64_t& h = doorHost_[kv.first]; if (h > 0) h--; }
            else if (f.behindHost) peBehindHostClk_ += curTick_ - f.doorAt;
            q.pop_front(); waitingN_--;
        }
    }
}

/* 1.12.18: the mean service latency of interface mi over epoch e's
 * requests completed so far; 0 = e is not in flight or mi has none yet.
 * Called under lock_. */
uint32_t DramEpochReplay::partialMean(uint64_t e, uint32_t mi, uint64_t* nOut) {   // (1.12.189): mi = a price slot (priceSlot)
    if (nOut) *nOut = 0;
    auto a = acc_.find(e);
    if (a == acc_.end() || !a->second.fed || mi >= a->second.cnt.size()) return 0;
    /* (1.12.145): the finished requests of an epoch in flight are its fast ones; the
     * slow ones are still queued. Each unfinished request now counts at its age so far (a lower bound on
     * its latency): in the controller since it reached the door, or still waiting at the door. */
    PartialCache& pc = pcache_[e];
    bool fresh = false;
    if (pc.tick != curTick_) {
        fresh = true;
        pc.tick = curTick_;
        pc.sum.assign(kPriceKinds * (size_t)numMIs_, 0); pc.cnt.assign(kPriceKinds * (size_t)numMIs_, 0);   // (1.12.189): price slots
        std::unordered_map<uint32_t, std::pair<uint64_t, uint32_t>> grpAge;   // a lock-step host request counts once, as its oldest copy
        auto add = [&](uint32_t m, uint64_t from, uint32_t grp) {
            if (m >= kPriceKinds * numMIs_) return;   // (1.12.189): m = a price slot
            const uint64_t t = (curTick_ + 1 > from) ? (curTick_ + 1 - from) : 1;
            const double tpc = (m / kPriceKinds < miTicksPerCycle_.size()) ? miTicksPerCycle_[m / kPriceKinds] : ticksPerCycle_;
            const uint64_t c = (uint64_t)((double)t / tpc + 0.5);
            if (grp) { auto& g = grpAge[grp]; if (c > g.first) g.first = c; g.second = m; return; }
            pc.sum[m] += c; pc.cnt[m] += 1;
        };
        for (const auto& kv : inflight_)
            if (kv.second.epoch == e && !kv.second.posted && !kv.second.accp) add(priceSlot(kv.second.mi, kv.second.wr, kv.second.pfr, false, kv.second.line), kv.second.issueTick, kv.second.grp);
        for (const auto& q : doors_) for (const Waiting& w : q.second)
            if (w.epoch == e && !w.r.shadow) add(priceSlot(w.r.mi, w.r.wr != 0, w.r.pf != 0, false, w.r.line != 0), w.feed, 0);
        for (const Chan& K : chans_) {   // (1.12.144) the per-channel replay keeps its own in-flight requests and doors
            for (const auto& kv : K.inflight) if (kv.second.epoch == e) add(priceSlot(kv.second.mi, kv.second.wr), kv.second.issueTick, kv.second.grp);
            for (const auto& q : K.doors) for (const Waiting& w : q.second)
                if (w.epoch == e && !w.r.shadow) add(priceSlot(w.r.mi, w.r.wr != 0), w.feed, 0);
        }
        for (const auto& kv : grpAge) { pc.sum[kv.second.second] += kv.second.first; pc.cnt[kv.second.second] += 1; }
    }
    /* this epoch's aged counts, read before the cache is trimmed to its 4 newest epochs: the trim can drop this very
     * entry (the oldest epoch), and the counts were then read from freed memory, a value that changed from run to run */
    const uint64_t pcn = (mi < pc.cnt.size()) ? pc.cnt[mi] : 0, pcs = (mi < pc.sum.size()) ? pc.sum[mi] : 0;
    if (fresh) while (pcache_.size() > 4) pcache_.erase(pcache_.begin());
    const uint64_t n = a->second.cnt[mi] + pcn;
    if (nOut) *nOut = n;
    if (n == 0) return 0;
    const uint64_t s = a->second.sum[mi] + pcs;
    if (pcn > 0) partialAged_++;
    if (!cutMode_) partial_++;
    return std::max<uint32_t>(1, (uint32_t)((s + n / 2) / n));   // (1.12.189): measured, if below a cycle (0 = none measured)
}

/* ---- (1.12.189): the closed-loop replay and the reconciliation (see reconcileAtBarrier in the header) ---- */

bool DramEpochReplay::clOn() const { return cutMode_; }

/* ---- (1.14.72) simulation.ooo_replay: core: the device's out-of-order elements send their accesses when their own micro-ops start them (one_line.h) ---- */
bool DramEpochReplay::lineRun() const {
    static const bool sys = std::getenv("PIMID_SYSTEM_MODE") != nullptr;   // TLB misses and the guest kernel's switches have no rule there
    return !sys && uop_line::lineOn() && !lineGone_ && sys_ && clOn() && !hostOnly_ && cutMode_ && !mpiHost_ && !realTime_ && PEMemoryInterface::singleProcCut();
}
/* Something the elements' own rules do not cover: the region goes on by the balance rule, for all of them (they wait for each other). Under lock_. */
void DramEpochReplay::lineOff(const char* why) {
    if (lineGone_) return;
    lineGone_ = true;
    one_line::Table::get().roiEnd();
    for (auto& kv : cl_) {
        CoreCL& k = kv.second; if (!k.line.on) continue;
        k.out -= std::min(k.out, (uint32_t)k.line.netOut.size());
        k.diff = k.line.handOver(k.dlyTot); k.ledBase = k.diff; k.led.clear();
        lineSent_ += k.line.nAll; k.line.reset();
    }
    for (auto* r : uop_line::all()) if (r) r->on.store(false, std::memory_order_relaxed);
    uop_line::Online::line().clear();
    warn("[mem] %s: simulation.ooo_replay: the out-of-order elements go on by the balance rule from cycle %lu of the region on: %s", name_.c_str(),
         (unsigned long)((double)(curTick_ - std::min(curTick_, roiTick0_)) / ticksPerCycle_), why);
    for (auto& kv : cl_) if (kv.second.on) clRelease(kv.second);
}
void DramEpochReplay::lineFresh() {
    if (!sys_ || !clOn()) return;
    futex_lock(&lock_);
    if (!epochLen_ && !hostOnly_) epochLen_ = (uint64_t)(pimidEpochPl() > 0 ? pimidEpochPl() : 10000) * epochPhases();
    for (auto& kv : cl_) { CoreCL& k = kv.second; k.line.reset(); k.line.on = k.ooo && lineRun() && one_line::Table::get().keeps(kv.first); k.toldWi = ~0ull; k.toldRuns = 0; k.shut0 = 0; k.ifeQ = 0; for (const Waiting& w : k.fifo) k.ifeQ += w.r.ife; }
    futex_unlock(&lock_);
}
bool DramEpochReplay::lineActive(uint32_t core) {
    if (!lineRun()) return false;
    futex_lock(&lock_);
    auto it = cl_.find(core); const bool on = it != cl_.end() && it->second.on && it->second.line.on;
    futex_unlock(&lock_);
    return on;
}
/* how far the region's end moves on this core's clock, by its own record; false: that is not known */
bool DramEpochReplay::lineEnd(uint32_t core, double& move) {
    if (!lineRun()) return false;
    futex_lock(&lock_);
    auto it = cl_.find(core); bool ok = it != cl_.end() && it->second.on && it->second.line.on && it->second.line.eng;
    if (ok) { uop_line::Online& e = *it->second.line.eng; ok = e.ended(); if (ok) move = (double)e.endCur - (double)e.R.endClk; }
    futex_unlock(&lock_);
    return ok;
}
void DramEpochReplay::lineNetDone(uint32_t core, uint64_t tag, double meas, double chg) {   // the network's own loop measured this access
    if (!tag || !lineRun()) return;
    futex_lock(&lock_);
    CoreCL* k = roiMarked_ ? clCore(core) : nullptr;
    if (k && k->line.on) { if (k->line.netDone(tag - 1, meas - chg) && k->out) k->out--; clRelease(*k); }
    futex_unlock(&lock_);
}
void DramEpochReplay::lineDelayed(uint32_t core, uint32_t d, uint64_t now, bool whole) {   // a delay the network's settlement gave it
    if (!d || !lineRun()) return;
    futex_lock(&lock_);
    auto it = cl_.find(core);
    if (it != cl_.end() && it->second.on && it->second.line.on) {
        it->second.line.delayed(d, whole ? (double)now : one_line::kNone);
        if (!whole) one_line::Table::get().delayed(core, d);
    }
    futex_unlock(&lock_);
}
/* a flush fence or the region's start fence (see clRelease): its time goes into k.fenceT */
DramEpochReplay::LineFence DramEpochReplay::lineFence(CoreCL& k, bool isHost) {
    if (!k.fence && fencePend_.find(k.id) == fencePend_.end() && !(fenceAll_ && !isHost && !fenceAllSeen_.count(k.id))) return LineFence::Open;
    if (k.line.started) return LineFence::Late;
    if (!k.fence) {
        auto fp = fencePend_.find(k.id);
        if (fp != fencePend_.end()) { k.fence = fp->second; fencePend_.erase(fp); }
        else if (fenceAll_ && !isHost && fenceAllSeen_.insert(k.id).second) k.fence = fenceAll_;
    }
    if (k.fence) {
        auto fi = fences_.find(k.fence);
        if (fi != fences_.end() && !(fi->second.sealed && fi->second.done >= fi->second.n)) { fi->second.held.insert(k.id); return LineFence::Shut; }
        k.fenceT = (fi != fences_.end()) ? (double)fi->second.lastDone : 0.0;
        auto fs = fenceStart_.find(k.id);
        if (k.fenceT > 0.0 && fs != fenceStart_.end()) k.fenceT = std::max(0.0, k.fenceT - (double)fs->second * ticksPerCycle_);
        k.fence = 0;
    }
    return LineFence::Open;
}
bool DramEpochReplay::lineFull(const CoreCL& k) const { return k.out - std::min(k.out, k.outI) >= k.cap || (k.sqCap && k.out + k.pfOut >= k.sqCap); }
/* one access of the core, if it can go. It was charged to start at disp0 and to arrive at `stamp`; a fence holds the first one. */
one_line::Release DramEpochReplay::lineSend(CoreCL& k, uint64_t seq, uint64_t disp0, uint64_t stamp, one_line::Due* due) {
    double minT = one_line::kNone;
    if (k.fenceT > 0.0 && ticksPerCycle_ > 0.0) minT = (double)disp0 + ((cutMode_ ? k.fenceT - (double)roiTick0_ : k.fenceT) / ticksPerCycle_ - (double)stamp);
    const one_line::Release r = k.line.release(seq, minT, due);
    if (r.go && k.fenceT > 0.0) { if (r.lift > 0.0) { fenceWait_ += r.lift; fenceHeldN_++; } k.fenceT = 0.0; }
    return r;
}
/* the accesses before number upTo that never come to this queue: the network's own loop measures them, or nothing does (they end as charged). False: one of them holds the
 * younger ones. */
bool DramEpochReplay::lineAdvance(CoreCL& k, uint64_t upTo, bool stopAtDram) {
    one_line::Line& l = k.line;
    auto send = [&](const one_line::Line::Wait& w) {
        const one_line::Release r = lineSend(k, w.seq, w.disp0, w.stamp, nullptr); if (!r.go) return r;
        if (w.net) { if (l.netSent(w.seq, w.ref1024)) k.out++; } else { l.nUnseen++; l.ended(w.seq, 0.0, w.ref1024); }
        return r; };
    for (size_t i = 0; i < l.waiting.size();) {
        const one_line::Line::Wait w = l.waiting[i]; if (w.seq >= upTo) { i++; continue; }
        if (w.net && lineFull(k)) return false;
        const one_line::Release r = send(w);
        if (r.go) l.waiting.erase(l.waiting.begin() + (std::ptrdiff_t)i); else if (r.data) i++; else return false;
    }
    for (uint64_t q = l.enterSeq(); q < upTo; q++) {
        one_line::Access a; if (l.entered(q)) continue;
        if (!one_line::Table::get().read(k.id, q, a)) { l.pass(q); continue; }
        if (a.route == one_line::R_DRAM) { if (stopAtDram) break; continue; }
        if (!a.known) { l.pass(q); continue; }
        const one_line::Line::Wait w{q, a.route == one_line::R_NET, a.ref1024, a.disp0, a.stamp};
        if ((w.net && lineFull(k)) || !l.room()) return false;
        l.enter(q, a);
        const one_line::Release r = send(w);
        if (!r.go) { l.waiting.push_back(w); if (!r.data) return false; }
    }
    return true;
}
/* the core's queue: every access that its micro-ops start now goes, also from behind one that still waits for data. Under lock_. */
void DramEpochReplay::lineRelease(CoreCL& k) {
    one_line::Line& l = k.line;
    lineEv_++;
    if (!l.eng) l.eng = uop_line::Online::of(k.id);
    if (l.eng) { l.eng->refresh(); k.toldWi = l.eng->wi; k.toldRuns = l.eng->runs; }
    if (!k.sqCap && k.id != ~0u) k.sqCap = L2StreamPrefetcher::superqueueOf(k.id);
    one_line::Due due; due.tpc = ticksPerCycle_; due.t0 = cutMode_ ? (double)roiTick0_ : 0.0; due.cur = curTick_;
    bool held = false; double shift = l.shift();   // of the access before: a line written back goes after it, and moves as far
    for (size_t i = 0; i < k.fifo.size();) {
        Waiting& h = k.fifo[i];
        const LineFence f = lineFence(k, isHostMi(h.r.mi)); if (f == LineFence::Shut) break;
        const bool own = h.r.hold && (!h.out || (h.r.tag && l.eng && l.eng->inRegion((int64_t)h.r.tag - 1))); one_line::Access a;   // also one that arrives after the region's end, if its micro-op lies before it
        const char* why = f == LineFence::Late ? "a flush after its first access" : isHostMi(h.r.mi) ? "an access to the host's memory" : h.r.dmab || k.dmaOpen ? "a block transfer" :
                          h.r.pf ? "a prefetch" : h.r.pum ? "an operation in the memory" : !own ? nullptr : !l.eng ? "no record of the micro-ops" : l.eng->R.odd ? "a core setting without a rule there" :
                          !h.r.tag || !one_line::Table::get().read(k.id, h.r.tag - 1, a) || !a.known ? "an access its record does not hold" : nullptr;
        if (why) { if (i) break; lineOff(why); return; }
        if (!h.r.hold && held) { i++; continue; }
        const uint64_t seq = own ? h.r.tag - 1 : 0;
        if (own && !lineAdvance(k, seq, false)) break;
        const bool sends = own && !l.sent(seq);
        if (sends && !l.entered(seq)) { if (!l.room()) break; l.enter(seq, a); }
        if (h.r.hold && (sends || h.out) && !h.r.ife && lineFull(k)) { if (!k.ifeQ) break; held = true; i++; continue; }   // an instruction fetch behind it can go
        uint32_t nq = 0; if (h.r.ns) { auto n = netAcc_.find(h.r.ns); if (n != netAcc_.end()) nq = n->second.l.lq; }
        const uint64_t s0 = h.r.stamp > nq ? h.r.stamp - nq : 0;   // the start of its way
        double cyc;                                                // the same on the region's clock now
        if (sends) {
            due.off = (double)((int64_t)s0 - (int64_t)a.disp0);
            const one_line::Release r = lineSend(k, seq, a.disp0, s0, &due);
            if (due.at) { lineWake_.emplace(due.at, k.id); due.at = 0; }
            if (!r.go) { if (!r.data) break; held = true; i++; continue; }
            cyc = r.t + due.off; shift = r.shift; k.lineOff = due.off; k.lineAt = true; lineLeg_ = std::max(lineLeg_, (double)nq);
        } else {
            if (h.r.hold) shift = l.shift();
            cyc = (double)s0 + std::max(0.0, shift);
        }
        const bool alone = sends && h.r.net && !h.r.ns;            // the network's own loop measures it
        if (alone && l.netSent(seq, h.r.ref1024)) k.out++;
        h.line = sends && !alone; h.cyc = cyc;
        double t = cyc * ticksPerCycle_; if (cutMode_) t += (double)roiTick0_;
        k.dlySeen += (double)h.r.dly;
        uint64_t tgt = (t > 0.0) ? (uint64_t)t : 0;
        if (tgt < curTick_) {
            if (roiMarked_ && !h.out) { lateN_++; lateT_ += curTick_ - tgt; }
            if (roiMarked_ && h.r.hold && !alone && (own || !h.out)) {
                h.late = curTick_ - tgt;
                /* the time it stood because every fill buffer was taken is the front end's own: it adds that wait to the answer (uop_line.h, buffer) */
                if (sends && k.shut0 && l.eng->buffered((int64_t)seq)) h.late = std::max(tgt, k.shut0 - 1) - tgt;
            }
            tgt = curTick_;
        }
        clShiftSum_ += (double)tgt - (double)h.target; clShiftN_++;
        h.target = tgt; k.refSeen += (double)h.r.refT;
        if (h.r.hold && !alone) { k.out++; h.gated = true; if (h.r.ife) { k.outI++; h.ife = true; } }
        if (h.r.ife && k.ifeQ) k.ifeQ--;
        if (h.r.hold) held = false;
        clQueue(h, tgt);
        k.fifo.erase(k.fifo.begin() + (std::ptrdiff_t)i); clHeld_--;
    }
    if (k.out - std::min(k.out, k.outI) < k.cap) k.shut0 = 0; else if (!k.shut0) k.shut0 = curTick_ + 1;
    if (!l.waiting.empty() || (k.fifo.empty() && !l.netEarly.empty())) {
        const LineFence f = lineFence(k, false);
        if (f == LineFence::Late && k.fifo.empty()) { lineOff("a flush after its first access"); return; }
        if (f == LineFence::Open) lineAdvance(k, k.fifo.empty() && !l.netEarly.empty() ? std::max(l.enterSeq(), l.netEarly.rbegin()->first + 1) : l.enterSeq(), true);
    }
    linePoll();
}
/* a core that stood at a wait goes on once the core it waits for is known to be at its release. Under lock_. */
void DramEpochReplay::linePoll() {
    if (linePolling_) return;
    linePolling_ = true;
    for (bool any = true; any && !lineGone_;) {
        any = false;
        for (auto& kv : cl_) {
            CoreCL& q = kv.second; if (!q.line.on || !q.line.eng || q.fifo.empty()) continue;
            q.line.eng->refresh();   // its front end may have moved on before, when another core asked for its time
            if (q.line.eng->wi != q.toldWi || q.line.eng->runs != q.toldRuns) { clRelease(q); any = true; }
            if (lineGone_) break;
        }
    }
    linePolling_ = false;
}
void DramEpochReplay::serveLineWake() {
    while (!lineWake_.empty() && lineWake_.begin()->first <= curTick_) {
        const uint32_t c = lineWake_.begin()->second; lineWake_.erase(lineWake_.begin());
        auto it = cl_.find(c); if (it != cl_.end() && it->second.on && it->second.line.on) clRelease(it->second);
    }
}
/* what the network's own loop still holds at the end ends as charged; then what waited behind it. Under lock_. */
void DramEpochReplay::lineFlushNet() {
    for (auto& kv : cl_) while (kv.second.line.on && !kv.second.line.netOut.empty()) { kv.second.out -= std::min(kv.second.out, (uint32_t)kv.second.line.netFlush()); clRelease(kv.second); }
}
void DramEpochReplay::lineFlushWaiting() {
    for (auto& kv : cl_) if (kv.second.line.on && (!kv.second.line.netEarly.empty() || !kv.second.line.waiting.empty())) clRelease(kv.second);
}

/* (1.14.20) a PuM copy or transposition line, counted in the window the replay's reads and writes are counted in */
void DramEpochReplay::notePumTraffic(bool write) {
    if (!roiMarked_ || zinfo->terminationConditionMet) return;
    (write ? pumWr_ : pumRd_).fetch_add(1, std::memory_order_relaxed);
}

void DramEpochReplay::noteSync(uint32_t core) {
    if (core < kRecCores && syncP_) syncP_[core].store(1, std::memory_order_relaxed);
}

void DramEpochReplay::dmaBurst(bool on) {
    static std::atomic<uint32_t> seq{0};
    t_recDma = on ? seq.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
    if (on && !g_lineSeen.load(std::memory_order_relaxed)) g_lineSeen.store(true, std::memory_order_relaxed);
}

/* (1.12.189): a DMA transfer whose lines have all completed: the core waited for its last line; the balance takes that
 * line's completion - the latest charged end of the transfer's lines, once. Under lock_. */
void DramEpochReplay::recDmaClose(CoreCL& k) {
    if (k.dmaOpen && k.dmaComp && roiMarked_ && !k.dmaNet) {
        const double d = ((double)k.dmaComp - k.dmaChgEnd) / k.dmaTpc;
        k.diff += d; recDma_ += d; recDmaN_++;
        ledAdd(k, k.dmaSeq, d);   // (1.12.216): at the transfer's latest line
        if (k.dmaComp > k.dmaT0) ledMAdd(k, k.dmaSeq, ((double)k.dmaComp - k.dmaT0) / k.dmaTpc);   // (1.14.0): the transfer's measured time
    }
    if (k.dmaComp) { k.lastDoneT = k.dmaComp; k.lastChgEndS = k.pendChgEndS; k.roiDoneT = k.dmaComp; k.roiChgEndS = k.pendChgEndS; }   // (1.12.189): the core goes on after its last line (dmaComp: ROI lines only)
    k.dmaOpen = 0; k.dmaComp = 0; k.dmaChgEnd = 0.0;
}

bool DramEpochReplay::lastRecorded() const { return t_lastOk; }

/* the core's queue in the closed-loop replay; nullptr: the record is replayed at its stamp (no core). Called under
 * lock_. */
DramEpochReplay::CoreCL* DramEpochReplay::clCore(uint32_t core) {
    if (core == ~0u || core >= kRecCores || core >= zinfo->numCores || !zinfo->cores[core]) return nullptr;
    auto it = cl_.find(core);
    if (it == cl_.end()) {
        CoreCL k;
        Core* co = zinfo->cores[core];
        k.ooo = co->asOOOCore() != nullptr;
        k.dev = co->pimidCacheDevice;
        k.on = true;
        k.cap = std::max<uint32_t>(1, co->memMissCapacity());
        k.id = core;
        k.line.on = k.ooo && lineRun() && one_line::Table::get().keeps(core);   // (1.14.72)
        it = cl_.emplace(core, std::move(k)).first;
    }
    return it->second.on ? &it->second : nullptr;
}

void DramEpochReplay::clQueue(const Waiting& w, uint64_t tick) {
    rel_.emplace(std::make_pair(tick, relSeq_++), w);
}

/* the core issues what it can: its next records in its order, an access it waits for only while it has fewer than
 * its capacity in flight; each at its stamp plus the core's unapplied shift (its completed accesses' measured -
 * charged, plus the refunds and less the delays its earlier records carry; not below 0), never before now. Under
 * lock_. */
void DramEpochReplay::clRelease(CoreCL& k) {
    dynDirty_ = true;
    if (k.line.on) { lineRelease(k); return; }   // (1.14.72)
    while (!k.fifo.empty()) {
        /* (1.13.2): a flush fence: the core's accesses wait at the gate until the flush's writebacks are in their banks */
        if (!k.fence) {
            auto fp = fencePend_.find(k.id);
            if (fp != fencePend_.end()) { k.fence = fp->second; fencePend_.erase(fp); }
            else if (fenceAll_ && !isHostMi(k.fifo.front().r.mi) && fenceAllSeen_.insert(k.id).second) k.fence = fenceAll_;
        }
        if (k.fence) {
            auto fi = fences_.find(k.fence);
            if (fi != fences_.end() && !(fi->second.sealed && fi->second.done >= fi->second.n)) { fi->second.held.insert(k.id); break; }
            k.fenceT = (fi != fences_.end()) ? (double)fi->second.lastDone : 0.0;
            /* (1.13.2) a thread-MPI rank's PE (fenceCoreStart): its stamps are on its own clock, which starts at its
             * launch's completion; the fence's writes are on the region's clock. Compared as they were, a rank whose
             * flush was done before it started waited for its own start a second time (rank k of 8 on HBM3 about k x
             * 2.8 k PE cycles; 72 k cycles over the 8 ranks of STREAM triad). */
            auto fs = fenceStart_.find(k.id);
            if (k.fenceT > 0.0 && fs != fenceStart_.end()) k.fenceT = std::max(0.0, k.fenceT - (double)fs->second * ticksPerCycle_);
            k.fence = 0;
        }
        Waiting& h = k.fifo.front();
        if (h.r.depOn && k.ooo) {   // (1.14.27): see loadNeeds
            k.depOn = true;
            const double sc = (h.r.mi < miTicksPerCycle_.size() && ticksPerCycle_ > 0.0) ? miTicksPerCycle_[h.r.mi] / ticksPerCycle_ : 1.0;   // its own cycles on the stamps' axis
            if (h.r.depGap < 0.0f) {   // the first time it is at the front: what follows it in the core's order counts what it carries
                if (h.r.hold) k.depCe[h.r.seq] = (double)h.r.stamp + (double)(h.r.chg - std::min(h.r.chg, h.r.ref)) * sc;
                h.r.depGap = 0.0f;
                if (h.r.dep) {
                    auto c = k.depCe.find(h.r.dep); auto e = k.depEnd.find(h.r.dep);
                    if (c == k.depCe.end() && e == k.depEnd.end()) h.r.dep = 0;   // out of sight: long done, or before the region
                    else h.r.depGap = (float)std::max(0.0, (double)h.r.stamp - (c != k.depCe.end() ? c->second : e->second.second) - (double)h.r.depSlack * sc);   // the delays applied in between are in both
                }
            }
            if (h.r.dep && k.live.count(h.r.dep)) {
                k.dlySeen += (double)h.r.dly; h.r.dly = 0;
                k.refSeen += (double)h.r.refT; h.r.refT = 0.0f;
                if (h.r.hold) depHeldN_++;
                k.depHeld.emplace(h.r.dep, h);   // it stays in clHeld_; liveDone puts it back
                k.fifo.pop_front();
                continue;
            }
        }
        /* (1.14.27) an access that crosses the network: its stamp is its request's arrival; it leaves the core a request leg earlier and is charged to the end
         * of its reply leg */
        uint32_t nq = 0, nr = 0;
        if (h.r.ns) { auto n = netAcc_.find(h.r.ns); if (n != netAcc_.end()) { nq = n->second.l.lq; nr = n->second.l.lr; } }
        const uint64_t s0 = h.r.stamp > nq ? h.r.stamp - nq : 0;
        /* (1.12.189): a line of the DMA transfer the core has started goes at its own stamp (the engine's pace); anything
         * else the core waits for goes only when every access it has in flight, a whole transfer included, is done */
        const bool inDma = h.r.dmab && h.r.dmab == k.dmaOpen;
        /* a host core with an L2 prefetcher: its L2 misses in flight (the accesses it waits for and its prefetches)
         * hold its superqueue entries; a prefetch, and an access it waits for, goes only while one is free */
        if (!k.sqCap && k.id != ~0u) k.sqCap = L2StreamPrefetcher::superqueueOf(k.id);
        const bool sqFull = k.sqCap && k.out + k.pfOut >= k.sqCap;
        if (h.r.pf && sqFull) break;
        if (h.r.hold && !inDma && !(h.r.sync && !k.ooo) && (k.out >= k.cap || sqFull || (k.dmaOpen && k.out > 0))) break;
        const bool dmaWasOpen = k.dmaOpen != 0;   // REP throttle: the gate also waited for an open DMA transfer
        if (h.r.hold && !inDma && k.dmaOpen) recDmaClose(k);
        k.dlySeen += (double)h.r.dly;
        /* the core's timeline: its stamp + its balance not applied yet. An out-of-order core charged more than measured
         * (a negative balance) is timed at its stamps: released behind the clock, its records would bunch there up to
         * its capacity; its refunds bring its own clock back. (1.12.189) A blocking core is timed at its balance either
         * way, and no earlier than its previous access's completion plus its own time between the two: at its stamps,
         * its replayed accesses trailed its timeline by the over-charge and each access it was under-charged for held
         * the next one at the gate. */
        const double bal = k.diff + k.refSeen - k.dlySeen;
        const double off = k.ooo ? std::max(0.0, bal) : bal;
        /* (1.14.26) the balance is in the interface's own cycles (a host interface of the shared array: host cycles), the
         * stamp on this replay's axis (the device's, pimidHostToDev since 1.12.277): each goes to ticks at its own clock.
         * They used to be added as one unit, which put a host core's records behind its timeline by its balance times
         * f_host / f_dev, so a host on a faster clock than the device fell ever further behind the controller. */
        const double tpcMi = (h.r.mi < miTicksPerCycle_.size()) ? miTicksPerCycle_[h.r.mi] : ticksPerCycle_;
        double t = (tpcMi == ticksPerCycle_) ? ((double)s0 + off) * ticksPerCycle_
                                             : (double)s0 * ticksPerCycle_ + off * tpcMi;
        if (cutMode_) t += (double)roiTick0_;
        /* (1.14.27) a PE whose accesses the closed-loop network replay settles is on its timeline at its stamps: the delays paid for them are in
         * the stamps and unknown here, so the time since this replay's own last completion is not the PE's */
        if (h.r.net) k.net = true;
        if (!k.ooo && !k.net && h.r.hold && !inDma && !h.r.sync && k.lastDoneT) {
            const double gap = (tpcMi == ticksPerCycle_)   // (1.14.26): the delay in the core's cycles, taken to the axis
                                   ? std::max(0.0, (double)s0 - k.lastChgEndS - (double)h.r.dly)
                                   : std::max(0.0, (double)s0 - k.lastChgEndS - (double)h.r.dly * tpcMi / ticksPerCycle_);
            t = std::max(t, (double)k.lastDoneT + gap * ticksPerCycle_);
        }
        if (h.r.dep && h.r.depOn && k.ooo) {   // (1.14.27): not before the reply it waited for, plus the core's own time since
            auto e = k.depEnd.find(h.r.dep);
            if (e != k.depEnd.end()) t = std::max(t, (double)e->second.first + (double)h.r.depGap * ticksPerCycle_);
        }
        if (inDma && h.r.hold)   // a later line of the transfer: the engine's pace from the transfer's start
            t = k.dmaT0 + (double)(s0 > k.dmaS0 ? s0 - k.dmaS0 : 0) * ticksPerCycle_;
        if (k.fenceT > 0.0) {   // (1.13.2): the core starts once the flush's writes are done; the wait is its own time
            if (t < k.fenceT) {
                const double w = (k.fenceT - t) / tpcMi;   // (1.14.26): in the interface's own cycles, as the balance
                if (capOn_ && k.ooo && roiMarked_) k.outUni.add(t / tpcMi, k.fenceT / tpcMi);   // (1.14.26): the flush's writes carry no core: its wait for them counts as outstanding time
                k.diff += w;
                ledAdd(k, h.r.seq, w);
                ledMAdd(k, h.r.seq, w);   // (1.14.0): a wait the core took
                fenceWait_ += w;
                fenceHeldN_++;
                t = k.fenceT;
            }
            k.fenceT = 0.0;
        }
        uint64_t tgt = (t > 0.0) ? (uint64_t)t : 0;
        /* system mode, the REP throttle (see setRepThrottle): a REP-string access an out-of-order core waits for leaves
         * the gate now, later than it was ready (its place on the core's timeline, t, or the tick it reached the core's
         * queue, if later). By now the core must have received its unapplied balance (off) and the gate wait on top of
         * the delays it had received when it issued the access. The rule only raises a lower bound the barriers apply
         * (repNeed); this access's release, its measured latency and the core's balance are as without it. It acts on
         * out-of-order cores, which the late-hold charge below leaves out (1.12.291), so the two never charge the same
         * wait: a blocking core's late release is charged at the access, an out-of-order core's REP lines at barriers. */
        if (g_repThrottle && h.r.rep && k.ooo && h.r.hold && !inDma && !dmaWasOpen && !h.r.dmab && roiMarked_ && !h.out) {
            const double ready = std::max(t, (double)h.queued);
            if ((double)curTick_ > ready) {
                const double w = ((double)curTick_ - ready) / tpcMi;   // (1.14.26): in the core's own cycles, as off and the delays
                const double need = off + w + (double)h.r.repDlyAt;
                if (need > k.repNeed) k.repNeed = need;
                repThr_.late++; repThr_.waitSum += w; if (w > repThr_.waitMax) repThr_.waitMax = w;
            }
        }
        if (tgt < curTick_) {   // (1.12.216): behind the controller's clock; a settling core waits for it (setRealTime)
            /* (1.12.291): the wait is added to what the access measured only for a blocking core, which is timed at its
             * balance, so that the wait holds it to the controller's clock. An out-of-order core is timed at its stamps
             * (above) and its refunds bring its clock back: charged the wait as well, it paid the same time twice, the
             * senders' balances carried the charge to the receivers' arrivals, and their next accesses fell further
             * behind the clock. */
            if (roiMarked_ && !h.out) {
                lateN_++; lateT_ += curTick_ - tgt;
                if (k.rt && h.r.hold && !k.ooo) h.late = curTick_ - tgt;
                if (pimid::debugChecks()) {
                    const uint64_t raw = (h.r.core < zinfo->numCores && zinfo->cores[h.r.core])
                                             ? zinfo->cores[h.r.core]->getCycles() : 0;
                    info("[mem] late record: core=%u pum=%u wr=%u hold=%u stamp=%lu target=%lu now=%lu late=%lu "
                         "raw=%lu shift=%.1f",
                         h.r.core, (unsigned)h.r.pum, (unsigned)h.r.wr, (unsigned)h.r.hold,
                         (unsigned long)h.r.stamp, (unsigned long)tgt, (unsigned long)curTick_,
                         (unsigned long)(curTick_ - tgt), (unsigned long)raw, k.diff + k.refSeen - k.dlySeen);
                }
            }
            tgt = curTick_;
        }
        clShiftSum_ += (double)tgt - (double)h.target; clShiftN_++;
        h.target = tgt;
        k.refSeen += (double)h.r.refT;
        if (h.r.hold) { k.out++; h.gated = true; }
        if (h.r.pf) { k.pfOut++; h.pfg = true; }
        if (h.r.hold && !k.ooo) {   // (1.12.189): its charged end on its own clock (a DMA transfer: its lines' latest)
            const double ce = (tpcMi == ticksPerCycle_)   // (1.14.26): the charge in the core's cycles, taken to the axis
                                  ? (double)h.r.stamp + (double)(h.r.chg - std::min(h.r.chg, h.r.ref) + nr)
                                  : (double)h.r.stamp + (double)(h.r.chg - std::min(h.r.chg, h.r.ref) + nr) * tpcMi / ticksPerCycle_;
            k.pendChgEndS = (h.r.dmab && inDma) ? std::max(k.pendChgEndS, ce) : ce;
        }
        if (h.r.hold && h.r.dmab) {   // (1.12.189): a DMA transfer's line; in the ROI, the transfer's charged end on the shifted stamps
            const double tpc = (h.r.mi < miTicksPerCycle_.size()) ? miTicksPerCycle_[h.r.mi] : ticksPerCycle_;
            if (!inDma) { k.dmaNet = h.r.net != 0; k.dmaOpen = h.r.dmab; k.dmaComp = 0; k.dmaChgEnd = 0.0; k.dmaT0 = (double)tgt; k.dmaS0 = s0; }
            k.dmaTpc = tpc;
            k.dmaSeq = inDma ? std::max(k.dmaSeq, h.r.seq) : h.r.seq;   // (1.12.216)
            if (!h.out && roiMarked_) k.dmaChgEnd = std::max(k.dmaChgEnd, t + (double)(h.r.chg - std::min(h.r.chg, h.r.ref) + nq + nr) * tpc);
        }
        clQueue(h, tgt);
        k.fifo.pop_front(); clHeld_--;
    }
}

/* the released records whose tick has come reach their controller queue's door (as a stamped record does in the
 * open-loop replay). Under lock_. */
void DramEpochReplay::serveRel() {
    if (rel_.size() > 1 && lineRun()) {   // (1.14.72): those of one tick by their own times, not in the order the cores were asked
        auto e = rel_.begin(); size_t n = 0; while (e != rel_.end() && e->first.first <= curTick_) { ++e; n++; }
        if (n > 1) {
            std::vector<Waiting> q; q.reserve(n); for (auto i = rel_.begin(); i != e; ++i) q.push_back(i->second);
            rel_.erase(rel_.begin(), e);
            for (Waiting& w : q) if (!w.line) w.cyc = ((double)w.target - (cutMode_ ? (double)roiTick0_ : 0.0)) / ticksPerCycle_;   // a host's, an in-order or an ALU element's: at its tick, in the order it was released
            std::stable_sort(q.begin(), q.end(), [](const Waiting& a, const Waiting& b) {
                if (a.cyc != b.cyc) return a.cyc < b.cyc;
                if (a.line != b.line) return b.line;
                if (!a.line) return false;
                if (a.r.mi != b.r.mi) return a.r.mi < b.r.mi;
                if (a.r.addr != b.r.addr) return a.r.addr < b.r.addr;
                return a.r.wr < b.r.wr; });
            for (Waiting& w : q) { if (w.r.ns) { netRequest(w); continue; } w.id = nextId_++; w.feed = curTick_; feedWaiting(w); }
        }
    }
    while (!rel_.empty() && rel_.begin()->first.first <= curTick_) {
        Waiting w = rel_.begin()->second;
        rel_.erase(rel_.begin());
        if (w.r.ns) { netRequest(w); continue; }   // (1.14.27)
        w.id = nextId_++; w.feed = curTick_;
        feedWaiting(w);
    }
}

/* at the feed, each core's accesses it waits for in the epoch (in the ROI; stamps in order): the sum of their charges
 * and the length of the union of [stamp, stamp + charge] on the core's clock. Under lock_. */
void DramEpochReplay::recFeed(EpochAcc& acc, const std::vector<Rec>& recs) {
    for (const Rec& r : recs) {
        if (!r.hold || !r.chg || r.core == ~0u || r.shadow) continue;
        uint64_t target = (uint64_t)((double)r.stamp * ticksPerCycle_);
        if (cutMode_) target += roiTick0_;
        if ((closeArmed_ && target > closeTick_) || r.tail) continue;   // outside the ROI
        RecAcc& a = acc.rec[r.core];
        uint32_t nq = 0, nr = 0;   // (1.14.27): the legs of an access that crosses the network
        if (r.ns) { auto n = netAcc_.find(r.ns); if (n != netAcc_.end()) { nq = n->second.l.lq; nr = n->second.l.lr; } }
        a.chg += (double)r.chg + (double)(nq + nr); a.host = isHostMi(r.mi);
        /* (1.12.216): the interval still open is kept with the epoch (uniOf), so an epoch fed in parts unites as one */
        /* (1.14.26) the union on the core's own clock: a host record of the shared array has its stamp on the device's
         * axis and its charge in host cycles; the stamp is taken to host cycles first */
        const double own = (r.mi < miTicksPerCycle_.size() && miTicksPerCycle_[r.mi] != ticksPerCycle_ && miTicksPerCycle_[r.mi] > 0.0)
                               ? ticksPerCycle_ / miTicksPerCycle_[r.mi] : 1.0;
        const uint64_t s0 = r.stamp > nq ? r.stamp - nq : 0;
        const double s = (own == 1.0) ? (double)s0 : (double)s0 * own;
        const double e = (own == 1.0) ? (double)(r.stamp + r.chg + nr) : s + (double)(r.chg + nq + nr);
        if (!a.ropen || s > a.re) { if (a.ropen) a.uni += a.re - a.rs; a.rs = s; a.re = e; a.ropen = true; }
        else if (e > a.re) a.re = e;
    }
}

/* an access completed (measured `meas`, charged `chg`, in its interface's cycles): the error statistics, and for an
 * access a closed-loop core waited for, measured - charged (divided by the core's overlap in the epoch, an
 * out-of-order core) into the core's balance. Under lock_. */
void DramEpochReplay::recDone(std::map<uint64_t, EpochAcc>::iterator a, uint32_t core, uint32_t mi, bool wr, bool hold, bool out,
                              bool boot, uint64_t meas, uint32_t chg, uint64_t doneTick, uint32_t dmab, uint64_t seq, bool net) {
    if (capOn_ && clOn() && roiMarked_ && !out && core != ~0u && doneTick > 0) {   // (1.14.26): core's outstanding request union
        auto ku = cl_.find(core);
        if (ku != cl_.end() && ku->second.on && ku->second.ooo) {
            const double tpc = (mi < miTicksPerCycle_.size() && miTicksPerCycle_[mi] > 0.0) ? miTicksPerCycle_[mi] : ticksPerCycle_;
            const double e = (double)doneTick / tpc;
            ku->second.outUni.add(e - (double)meas, e);
        }
    }
    if (dmab && hold && !out && core != ~0u && clOn() && roiMarked_) {   // (1.12.189): a DMA line: its transfer reconciles once, at its last line (recDmaClose)
        auto kd = cl_.find(core);
        if (kd != cl_.end() && dmab == kd->second.dmaOpen && doneTick > kd->second.dmaComp) kd->second.dmaComp = doneTick;
    }
    if (!hold || out || !chg || core == ~0u) return;
    const bool host = isHostMi(mi);
    const int cls = host ? 1 : (wr ? 2 : 0);
    dynDirty_ = true;
    const int64_t d = (int64_t)meas - (int64_t)chg;
    RecStat& s = recSt_[cls][boot ? 1 : 0];
    const uint64_t ad = (d < 0) ? (uint64_t)(-d) : (uint64_t)d;
    s.n++; s.absSum += ad; s.sum += d; s.chg += chg; s.meas += meas;
    recChgSum_ += chg;   // (1.12.189)
    if (s.hist.empty()) s.hist.assign(kRecHist + 1, 0);
    s.hist[std::min<uint64_t>(ad, kRecHist)]++;
    if (!clOn() || !roiMarked_) return;
    auto k = cl_.find(core);
    if (k == cl_.end() || !k->second.on) return;
    if (dmab) return;   // (1.12.189): a DMA line (above)
    if (net) return;    // (1.14.27): the closed-loop network replay measured and charged it
    double ov = 1.0;
    if (k->second.ooo && a != acc_.end()) {
        auto ra = a->second.rec.find(core);
        if (ra != a->second.rec.end() && uniOf(ra->second) > 0.0) ov = std::max(1.0, ra->second.chg / uniOf(ra->second));   // (1.12.216): uniOf
    }
    if (!k->second.line.on) {
        k->second.diff += (double)d / ov;
        ledAdd(k->second, seq, (double)d / ov);   // (1.12.216)
        ledMAdd(k->second, seq, (double)meas / ov);   // (1.14.0): the settlement diagnostic's measured ledger
    }
    k->second.host = host;
    k->second.dev = !host || zinfo->cores[core]->pimidCacheDevice;   // (1.14.66)
    recCredit_[cls] += (double)d / ov;
}

/* a request of interface mi completed now (closed loop): its completion-time bin of the replay's clock. Under lock_. */
void DramEpochReplay::compNote(uint32_t mi, uint64_t latCyc) {   // mi = a price slot
    if (!clOn() || !roiMarked_) return;
    if (compBin_.size() < kPriceKinds * (size_t)numMIs_) compBin_.resize(kPriceKinds * (size_t)numMIs_);
    if (mi >= compBin_.size()) return;
    const uint32_t plAx = hostOnly_ ? zinfo->phaseLength : pimidEpochPl();   // (1.12.283): this instance's epoch
    const double eTicks = (double)epochPhases() * (double)(plAx > 0 ? plAx : 10000) * ticksPerCycle_;
    const uint64_t bin = (curTick_ > roiTick0_ && eTicks > 0.0) ? (uint64_t)((double)(curTick_ - roiTick0_) / eTicks) : 0;
    CompBin& b = compBin_[mi];
    if (bin != b.bin) {
        if (b.cnt) b.last = std::max<uint32_t>(1, (uint32_t)((b.sum + b.cnt / 2) / b.cnt));   // (1.12.189): see partialMean
        b.bin = bin; b.sum = 0; b.cnt = 0;
    }
    b.sum += latCyc; b.cnt++;
}

/* the epoch is final: its cores' overlap, for the report. Under lock_. */
void DramEpochReplay::recSettle(EpochAcc& acc) {
    for (const auto& kv : acc.rec) {
        const int h = kv.second.host ? 1 : 0;
        recOvChg_[h] += kv.second.chg; recOvUni_[h] += uniOf(kv.second);   // (1.12.216): uniOf
        auto k = cl_.find(kv.first);
        if (k != cl_.end() && k->second.ooo && uniOf(kv.second) > 0.0) k->second.ovC = std::max(1.0, kv.second.chg / uniOf(kv.second));
    }
}

/* (1.14.26): bound an out-of-order core's cumulative settlement claim (diff + refunds taken) by the union of
 * [completion - measured, completion] over its requests completed in the ROI. Excess is deducted from diff
 * and booked in ledBase so every ledger query (balanceAt) and diff + used/1024 - dlyTot agree. */
void DramEpochReplay::capCore(uint32_t core, CoreCL& k) {
    if (!capOn_ || !k.ooo || k.line.on || core >= kRecCores) return;
    const int64_t usedRaw = runEndMarked_ ? k.usedAtEnd : used_[core].load(std::memory_order_relaxed);
    const double claim = k.diff + (double)usedRaw / 1024.0;
    const double ulen = k.outUni.total;
    if (claim > ulen) {
        const double ex = claim - ulen;
        k.diff -= ex;
        k.ledBase -= ex;
        k.capDropped += ex;
        k.capDropN++;
        capDropCycles_ += ex;
        capDropN_++;
    }
}

void DramEpochReplay::reconcileAtBarrier(const std::function<bool(uint32_t)>& canTake, bool whole) {
    if (!sys_ || !clOn()) return;
    futex_lock(&lock_);
    if (roiMarked_) {
        recBarriers_++;
        for (auto& kv : cl_) {
            CoreCL& k = kv.second;
            const uint32_t c = kv.first;
            if (!k.on || c >= kRecCores) continue;
            if (k.dmaOpen && k.out == 0) recDmaClose(k);   // (1.12.189): a transfer done before the barrier
            if (k.line.on && (!k.line.netEarly.empty() || !k.line.waiting.empty())) clRelease(k);
            capCore(c, k);
            const int64_t usedRaw = used_[c].load(std::memory_order_relaxed);
            double owed = k.line.on ? k.line.owed(usedRaw) : (k.diff + (double)usedRaw / 1024.0 - (double)k.dlyTot);
            const double balOwed = owed;
            if (g_repThrottle) {   // the REP throttle: the larger of the balance and what the gate still requires
                /* (1.13.2): only for a core the gate has required delays of (a REP need). A core with none has no such
                 * bound; taking its need as 0 held its negative balance at minus the delays it had received, so a core
                 * never delayed (every PE, a blocking core) had no over-charge refunded at all. */
                const double g = k.repNeed - (double)k.dlyTot;
                if (k.repNeed > 0.0 && g > owed) owed = g;
                const uint64_t backlog = k.fifo.size() + k.out;
                repThr_.bars++; repThr_.backlogSum += (double)backlog;
                if (backlog > repThr_.backlogMax) { repThr_.backlogMax = backlog; repThr_.backlogCore = c; }
            }
            if (owed >= 1.0 && c < zinfo->numCores && zinfo->cores[c] && canTake(c)) {
                const uint32_t d = (uint32_t)std::min(owed, 4294967295.0);   // whole cycles; the fraction stays
                const bool all = whole && !k.host; const uint64_t now = zinfo->cores[c]->pimidRawCycle();
                if (all) zinfo->cores[c]->settleDelay(d); else { one_line::paying() = true; zinfo->cores[c]->addDelay(d); one_line::paying() = false; }   // (1.14.59)
                if (k.line.on) { k.line.delayed(d, all ? (double)now : one_line::kNone); if (!all) one_line::Table::get().delayed(c, d); }
                k.dlyTot += d; k.pendDly += d;
                ledAdd(k, ++seqA_[c], -(double)d);   // (1.12.216): in the core's sequence (settleMark)
                recApplied_ += d; recDelays_++; recAppliedCls_[k.host ? 1 : 0] += d;
                if (g_repThrottle && owed > balOwed) { repThr_.extra += std::min((double)d, owed - std::max(balOwed, 0.0)); repThr_.extraN++; }
                owed -= (double)d;
            }
            /* an over-charge (a negative balance) is refunded from the core's next charges */
            ovA_[c].store(k.ovC, std::memory_order_relaxed);
            pool_[c].store(owed < 0.0 ? (int64_t)(-owed * k.ovC) : 0, std::memory_order_relaxed);
            refSetShare(c, k.spread() && !mpiHost_);
            if (k.line.on) one_line::Table::get().prune(c, k.line.keepFrom(), zinfo->cores[c]->pimidRawCycle());
        }
        lineWorkOff();
    }
    futex_unlock(&lock_);
}

void DramEpochReplay::delaysPaid(const std::function<void(uint32_t, int64_t)>& f) {
    futex_lock(&lock_);
    for (auto& kv : cl_) f(kv.first, kv.second.dlyTot);
    futex_unlock(&lock_);
}

int64_t DramEpochReplay::reconcileCore(uint32_t core, uint64_t maxRewind) {
    if (!sys_ || !clOn() || core >= kRecCores || core >= zinfo->numCores || !zinfo->cores[core]) return 0;
    int64_t applied = 0;
    futex_lock(&lock_);
    auto it = cl_.find(core);
    if (roiMarked_ && !runEndMarked_ && it != cl_.end() && it->second.on) {
        CoreCL& k = it->second;
        Core* co = zinfo->cores[core];
        if (k.line.on) lineOff("a settlement at a communication");
        if (k.dmaOpen && k.out == 0) recDmaClose(k);   // (1.12.189)
        capCore(core, k);
        double owed = k.diff + (double)used_[core].load(std::memory_order_relaxed) / 1024.0 - (double)k.dlyTot;
        recComms_++;
        if (owed >= 1.0) {
            const uint32_t d = (uint32_t)std::min(owed, 4294967295.0);
            co->addDelay(d);
            k.dlyTot += d; k.pendDly += d; recApplied_ += d; recDelays_++; recAppliedCls_[k.host ? 1 : 0] += d; recCommDelay_ += d;
            ledAdd(k, ++seqA_[core], -(double)d);   // (1.12.216)
            applied = d; owed -= (double)d;
        } else if (owed <= -1.0 && maxRewind > 0) {
            /* the core's clock moves back by the over-charge (Core::pimidRewindCycles: the ALU element's clock, an
             * in-order / out-of-order core's wall-free clock), as far as it went */
            const uint64_t want = (uint64_t)std::min<double>(-owed, (double)maxRewind);
            const uint64_t c0 = co->getCycles();
            co->pimidRewindCycles(want);
            const uint64_t c1 = co->getCycles();
            const int64_t r = (c0 > c1) ? (int64_t)(c0 - c1) : 0;
            k.dlyTot -= r; k.pendDly -= r; recCommRewind_ += (uint64_t)r;
            ledAdd(k, ++seqA_[core], (double)r);   // (1.12.216)
            applied = -r; owed += (double)r;
        }
        pool_[core].store(owed < 0.0 ? (int64_t)(-owed * k.ovC) : 0, std::memory_order_relaxed);
    }
    futex_unlock(&lock_);
    return applied;
}

/* (1.12.216) settle at the rendezvous; the controller's clock on the ranks' real time (see the header) */
void DramEpochReplay::liveDone(uint32_t core, uint64_t seq) {   // under lock_
    auto k = cl_.find(core);
    if (k == cl_.end()) return;
    auto lv = k->second.live.find(seq);
    if (lv != k->second.live.end()) k->second.live.erase(lv);
    if (k->second.depOn) {   // (1.14.27): the loads that waited for it go back to the front, in their order
        CoreCL& c = k->second;
        auto ce = c.depCe.find(seq);
        if (ce != c.depCe.end()) {
            c.depEnd[seq] = std::make_pair(curTick_ + 1, ce->second); c.depCe.erase(ce);
            while (c.depEnd.size() > 4096) c.depEnd.erase(c.depEnd.begin());
        }
        auto r = c.depHeld.equal_range(seq);
        for (auto i = r.second; i != r.first;) { --i; c.fifo.push_front(i->second); }
        c.depHeld.erase(r.first, r.second);
    }
    dynDirty_ = true;
}

DramEpochReplay::SetMark DramEpochReplay::settleMark(uint32_t core, uint64_t clock) {
    SetMark m;
    if (!sys_ || core >= kRecCores || !seqA_) return m;
    futex_lock(&lock_);
    m.seq = ++seqA_[core]; m.maxS = std::max(maxS_[core], clock);
    futex_unlock(&lock_);
    return m;
}

/* (1.12.225): the per-tick increments of the window counters, 8 bytes: idle (1 bit), refresh commands (7), bank-open
 * sampled and open unit-cycles (16 + 16), power-down unit-cycles (16) and exits (8). An increment that does not fit
 * (or a counter that went back) marks the record broken; the close then takes the periodic snapshot and says so. */
bool DramEpochReplay::pinPack(uint64_t& v, uint64_t idle, uint64_t ref, uint64_t bw, uint64_t bo, uint64_t pc, uint64_t px) {
    if (idle > 1 || ref > 0x7f || bw > 0xffff || bo > 0xffff || pc > 0xffff || px > 0xff) return false;
    v = idle | (ref << 1) | (bw << 8) | (bo << 24) | (pc << 40) | (px << 56);
    return true;
}

void DramEpochReplay::pinFree() {
    pinD_.clear(); pinD_.shrink_to_fit();
    for (Chan& K : chans_) { K.pinD.clear(); K.pinD.shrink_to_fit(); K.pinHi = 0; K.pinBad = false; }
    pinSet_ = pinBad_ = false; pinStart_ = pinHi_ = 0;
}

/* single instance, after the per-tick ring entry of curTick_ was taken */
void DramEpochReplay::pinFillSingle() {
    if (pinBad_ || pinD_.empty() || curTick_ <= pinStart_ || curTick_ - pinStart_ >= kPin) return;
    if (curTick_ != pinHi_ + 1) { pinBad_ = true; return; }
    const Snap& a = ring_[(curTick_ - 1) & (kRing - 1)];
    const Snap& b = ring_[curTick_ & (kRing - 1)];
    uint64_t v = 0;
    if (a.tick != curTick_ - 1 || b.tick != curTick_ || b.ticks != a.ticks + 1 || b.idle < a.idle || b.refreshes < a.refreshes ||
        b.bankW < a.bankW || b.bankO < a.bankO || b.pdC < a.pdC || b.pdX < a.pdX ||
        !pinPack(v, b.idle - a.idle, b.refreshes - a.refreshes, b.bankW - a.bankW, b.bankO - a.bankO, b.pdC - a.pdC, b.pdX - a.pdX)) { pinBad_ = true; return; }
    pinD_[curTick_ - pinStart_] = v; pinHi_ = curTick_;
}

/* a channel of the two-channel replay, after its per-tick ring entry was taken (runs on the channel's helper; only
 * this channel's fields are written) */
void DramEpochReplay::pinFillChan(Chan& K) {
    if (K.pinBad || K.pinD.empty() || K.curTick <= pinStart_ || K.curTick - pinStart_ >= kPin) return;
    if (K.curTick != K.pinHi + 1) { K.pinBad = true; return; }
    const ChanSnap& a = K.ring[(K.curTick - 1) & (kRing - 1)];
    const ChanSnap& b = K.ring[K.curTick & (kRing - 1)];
    uint64_t v = 0;
    if (a.tick != K.curTick - 1 || b.tick != K.curTick || b.refreshes < a.refreshes || b.bankW < a.bankW || b.bankO < a.bankO ||
        b.pdC < a.pdC || b.pdX < a.pdX ||
        !pinPack(v, K.idleNow ? 1 : 0, b.refreshes - a.refreshes, b.bankW - a.bankW, b.bankO - a.bankO, b.pdC - a.pdC, b.pdX - a.pdX)) { K.pinBad = true; return; }
    K.pinD[K.curTick - pinStart_] = v; K.pinHi = K.curTick;
}

/* the window counters at `tick` from the kept increments: the last periodic snapshot at or before it, plus every
 * tick's increments since */
bool DramEpochReplay::pinRead(uint64_t tick, Snap& s) const {
    const Snap* best = nullptr;
    for (const Snap& h : hist_) { if (h.tick <= tick) best = &h; else break; }
    return best && pinSum(*best, tick, s);
}

/* `base` (a snapshot at a tick the increments cover) plus the increments of the ticks after it up to `tick` (the
 * two-channel replay: both channels' sums, idle when both channels are) */
bool DramEpochReplay::pinSum(const Snap& base, uint64_t tick, Snap& s) const {
    if (!pinSet_ || pinBad_ || base.tick < pinStart_ || tick < base.tick || tick - pinStart_ >= kPin) return false;
    if (par()) { for (const Chan& K : chans_) if (K.pinBad || K.pinD.empty() || K.pinHi < tick) return false; }
    else if (pinD_.empty() || pinHi_ < tick) return false;
    s = base;
    auto add = [&](uint64_t v) {
        s.refreshes += (v >> 1) & 0x7f;
        if (bankTracked_) { s.bankW += (v >> 8) & 0xffff; s.bankO += (v >> 24) & 0xffff; }
        s.pdC += (v >> 40) & 0xffff; s.pdX += (v >> 56) & 0xff;
    };
    for (uint64_t u = base.tick + 1; u <= tick; u++) {
        const uint64_t i = u - pinStart_;
        s.ticks++;
        if (par()) {
            const uint64_t v0 = chans_[0].pinD[i], v1 = chans_[1].pinD[i];
            if ((v0 & 1) && (v1 & 1)) s.idle++;
            add(v0); add(v1);
        } else {
            const uint64_t v = pinD_[i];
            s.idle += v & 1;
            add(v);
        }
    }
    s.tick = tick;
    return true;
}

/* (1.12.225): a co-sim message-passing rank reached its closing barrier at ROI-relative device cycle v, a lower bound of
 * the ROI end. The kept increments move to the highest bound they can still cover from the kSnapEvery multiple at
 * or below it: filled from the per-tick records when the clock has already passed it (they must still hold every
 * tick since), otherwise tick by tick as the clock crosses them. A higher bound they no longer cover keeps the
 * earlier record, which may still hold the end. Under lock_, between replay calls. */
void DramEpochReplay::noteCloseCandidate(uint64_t v) {
    if (!sys_) return;
    futex_lock(&lock_);
    if (roiMarked_ && !closeArmed_ && !ring_.empty()) {
        const uint64_t t = roiTick0_ + (uint64_t)((double)v * runTicksPerCycle());
        const uint64_t st = t - (t % kSnapEvery);
        if (!pinSet_ || st > pinStart_) {
            bool ok = curTick_ < st + kRing - 1;   // every tick (st, curTick_] still in the per-tick records
            if (ok && curTick_ > st) {
                for (uint64_t u = st; u <= curTick_ && ok; u++) {
                    if (ring_[u & (kRing - 1)].tick != u) ok = false;
                    if (par()) for (const Chan& K : chans_) if (K.ring.empty() || K.ring[u & (kRing - 1)].tick != u) ok = false;
                }
            }
            if (ok) {
                pinFree();
                pinSet_ = true; pinStart_ = st;
                if (par()) for (Chan& K : chans_) { K.pinD.assign(kPin, 0); K.pinHi = st; }
                else { pinD_.assign(kPin, 0); pinHi_ = st; }
                /* the ticks the clock has already passed, from the per-tick records (the two-channel replay: the
                 * merged idle increment goes with channel 0, channel 1 marked idle, so both read as the array) */
                for (uint64_t u = st + 1; u <= curTick_ && !pinBad_; u++) {
                    const Snap& a = ring_[(u - 1) & (kRing - 1)]; const Snap& b = ring_[u & (kRing - 1)];
                    if (b.idle < a.idle) { pinBad_ = true; break; }
                    if (!par()) {
                        uint64_t w = 0;
                        if (b.ticks != a.ticks + 1 || b.refreshes < a.refreshes || b.bankW < a.bankW || b.bankO < a.bankO || b.pdC < a.pdC || b.pdX < a.pdX ||
                            !pinPack(w, b.idle - a.idle, b.refreshes - a.refreshes, b.bankW - a.bankW, b.bankO - a.bankO, b.pdC - a.pdC, b.pdX - a.pdX)) { pinBad_ = true; break; }
                        pinD_[u - st] = w; pinHi_ = u;
                    } else {
                        for (size_t c = 0; c < chans_.size(); c++) {
                            Chan& K = chans_[c];
                            const ChanSnap& x = K.ring[(u - 1) & (kRing - 1)]; const ChanSnap& y = K.ring[u & (kRing - 1)];
                            uint64_t w = 0;
                            const uint64_t ib = (c == 0) ? (b.idle - a.idle) : 1;
                            if (y.refreshes < x.refreshes || y.bankW < x.bankW || y.bankO < x.bankO || y.pdC < x.pdC || y.pdX < x.pdX ||
                                !pinPack(w, ib, y.refreshes - x.refreshes, y.bankW - x.bankW, y.bankO - x.bankO, y.pdC - x.pdC, y.pdX - x.pdX)) { pinBad_ = true; break; }
                            K.pinD[u - st] = w; K.pinHi = u;
                        }
                    }
                }
            }
            if (pimid::debugChecks())
                info("[mem] %s: [check] closing-barrier arrival at DRAM tick %lu, clock %lu: %s", name_.c_str(), (unsigned long)t, (unsigned long)curTick_,
                     ok ? (pinBad_ ? "increments kept from it are broken" : "increments kept from it") : "the per-tick records no longer hold it; the earlier record is kept");
        }
    }
    futex_unlock(&lock_);
}

void DramEpochReplay::settleOrigin(uint32_t core) {
    if (!sys_ || core >= kRecCores || !maxS_) return;
    futex_lock(&lock_);
    maxS_[core] = 0;
    futex_unlock(&lock_);
}

bool DramEpochReplay::settles(uint32_t core) {
    if (!sys_ || !clOn() || core >= kRecCores) return false;
    futex_lock(&lock_);
    CoreCL* k = (roiMarked_ && !runEndMarked_ && !settled_) ? clCore(core) : nullptr;
    if (k) k->rt = true;
    futex_unlock(&lock_);
    return k != nullptr;
}

void DramEpochReplay::setRealTime(bool on) {
    if (!sys_ || !clOn()) return;
    futex_lock(&lock_);
    realTime_ = on;
    futex_unlock(&lock_);
}

/* under lock_: every pending record goes to its core's queue (as replayEpoch feeds an epoch; the epoch stays open, and
 * is folded when the cut passes it) */
void DramEpochReplay::feedAll(uint64_t below) {
    armClose(false);
    std::vector<uint64_t> left;   // (1.14.29): epochs that keep records
    for (const uint64_t ep : pendNe_) {   // in epoch order, as the map; the epochs without records are skipped there too
        auto pk = pending_.find(ep);
        if (pk == pending_.end()) continue;
        auto& kv = *pk;
        std::vector<Rec> part;
        if (below != ~0ull) {   // (1.14.29): the rest of the epoch stays pending
            auto cutAt = std::stable_partition(kv.second.begin(), kv.second.end(), [below](const Rec& r) { return r.stamp >= below; });
            part.assign(cutAt, kv.second.end()); kv.second.erase(cutAt, kv.second.end());
            if (!kv.second.empty()) left.push_back(ep);
        }
        std::vector<Rec>& now = (below != ~0ull) ? part : kv.second;
        if (now.empty()) continue;
        std::sort(now.begin(), now.end(), [](const Rec& a, const Rec& b) {   // as replayEpoch
            if (a.stamp != b.stamp) return a.stamp < b.stamp;
            if (a.mi != b.mi) return a.mi < b.mi;
            if (a.addr != b.addr) return a.addr < b.addr;
            return a.wr < b.wr;
        });
        const uint64_t epoch = kv.first;
        EpochAcc& acc = acc_[epoch];
        if (acc.sum.empty()) { acc.sum.assign(kPriceKinds * (size_t)numMIs_, 0); acc.cnt.assign(kPriceKinds * (size_t)numMIs_, 0); }
        acc.pend += now.size();
        recFeed(acc, now);
        for (const Rec& r : now) {
            uint64_t target = (uint64_t)((double)r.stamp * ticksPerCycle_);
            if (cutMode_) target += roiTick0_;
            const bool out = (closeArmed_ && target > closeTick_) || r.tail;
            if (out) pastEndRecs_++;
            if (below != ~0ull && target > fedEnd_) fedEnd_ = target;   // (1.14.29): how far joinAdvance may run the clock
            Waiting w{r, epoch, target, out, 0, 0, 0};
            if (g_repThrottle) w.queued = curTick_;   // REP throttle: the tick it reaches its core's queue
            CoreCL* k = clCore(r.core);
            lineHanded(r);
            if (k) { if (r.ife) k->ifeQ++; k->fifo.push_back(w); clHeld_++; if (r.hold) k->live.insert(r.seq); clRelease(*k); }
            else clQueue(w, target);
        }
        now.clear();
    }
    pendNe_.clear();
    pendNe_.insert(left.begin(), left.end());
    serveRel();
}

std::vector<size_t> DramEpochReplay::settleNext(const std::vector<std::vector<std::pair<uint32_t, uint64_t>>>& sets, uint64_t until, bool& ran,
                                                bool& step) {
    std::vector<size_t> out;
    ran = false; step = false;
    if (!sys_ || !clOn()) { for (size_t i = 0; i < sets.size(); i++) out.push_back(i); return out; }
    futex_lock(&lock_);
    if (roiMarked_ && !settled_) {
        setCalls_++;
        const uint64_t t0 = curTick_;
        feedAll();
        auto openOf = [&](const std::pair<uint32_t, uint64_t>& u) {
            auto it = cl_.find(u.first);
            if (it == cl_.end()) return false;
            if (!it->second.live.empty() && *it->second.live.begin() < u.second) return true;
            return it->second.dmaOpen && it->second.dmaSeq < u.second && it->second.out > 0;
        };
        auto openIn = [&](size_t i) { for (const auto& u : sets[i]) if (openOf(u)) return true; return false; };
        size_t nOpen0 = 0;   // the cores of the sets with an access still open, at the start
        for (const auto& s : sets) for (const auto& u : s) if (openOf(u)) nOpen0++;
        auto scan = [&]() {
            out.clear();
            size_t nOpen = 0;
            for (size_t i = 0; i < sets.size(); i++) {
                size_t o = 0;
                for (const auto& u : sets[i]) if (openOf(u)) o++;
                if (!o) out.push_back(i);
                nOpen += o;
            }
            if (nOpen < nOpen0) step = true;
            return !out.empty() || step;
        };
        const double ut = (double)roiTick0_ + (double)until * ticksPerCycle_;
        const uint64_t uTick = (until == ~0ull || ut >= 1.8e19) ? ~0ull : (uint64_t)ut;
        uint64_t guard = 0;
        dynDirty_ = true;
        while (!scan() && curTick_ < uTick && (dynClk_.empty() || curTick_ < dynBound_()) && (outstanding_ > 0 || waitingN_ > 0 || !rel_.empty() || clHeld_ > 0 || netOut_ > 0) && guard < 50000000ull) { tickOnce(); guard++; }
        for (size_t i : out)
            for (const auto& u : sets[i]) {
                auto it = cl_.find(u.first);
                if (it != cl_.end() && it->second.dmaOpen && it->second.out == 0) recDmaClose(it->second);
            }
        ran = curTick_ > t0;
        setTicks_ += curTick_ - t0;
    } else for (size_t i = 0; i < sets.size(); i++) out.push_back(i);
    futex_unlock(&lock_);
    return out;
}

bool DramEpochReplay::followsBalance() const { return netSend_ && clOn() && roiMarked_ && !settled_ && !const_cast<DramEpochReplay*>(this)->par(); }

void DramEpochReplay::setClocks(const std::vector<std::pair<uint32_t, uint64_t>>& v) {
    futex_lock(&lock_);
    dynClk_ = v; dynDirty_ = true; dynAt_ = ~0ull;
    futex_unlock(&lock_);
}

/* the earliest tick one of these PEs can still release an access at that it has not recorded yet. Under lock_. */
uint64_t DramEpochReplay::dynBound_() {
    if (!dynDirty_) return dynAt_;
    dynDirty_ = false; dynAt_ = ~0ull;
    for (const auto& u : dynClk_) {
        auto it = cl_.find(u.first);
        double s = 0.0;
        if (it != cl_.end()) {
            const CoreCL& k = it->second;
            if (k.out || !k.fifo.empty() || !k.live.empty()) continue;
            s = k.diff + k.refSeen - k.dlySeen - (double)k.pendDly;   // as its next record is released (clRelease)
        }
        const double t = (double)roiTick0_ + std::max(0.0, (double)u.second + s) * ticksPerCycle_;
        if (t < (double)dynAt_) dynAt_ = (uint64_t)t;
    }
    return dynAt_;
}

void DramEpochReplay::runTo(uint64_t until) {
    if (!sys_ || !clOn() || (until == ~0ull && dynClk_.empty())) return;
    futex_lock(&lock_);
    if (roiMarked_ && !settled_ && realTime_) {
        feedAll();
        const double ut = (double)roiTick0_ + (double)until * ticksPerCycle_;
        if (!dynClk_.empty()) {   // (1.14.27): see setClocks
            const uint64_t to = (until == ~0ull || ut >= 1.8e19) ? ~0ull : (uint64_t)ut;
            if (pimid::debugChecks()) info("[mem] runTo: until=%lu ticks, following %zu PEs, from %lu", (unsigned long)(until == ~0ull ? 0 : until), dynClk_.size(), (unsigned long)curTick_);
            dynDirty_ = true;
            uint64_t guard = 0;
            while (guard++ < 50000000ull && curTick_ < std::min(to, dynBound_()) && (to != ~0ull || dynAt_ != ~0ull || outstanding_ > 0 || waitingN_ > 0 || !rel_.empty() || clHeld_ > 0 || netOut_ > 0)) tickOnce();
        } else if (ut < 1.8e19) {
            if (pimid::debugChecks())
                info("[mem] runTo: until=%lu ticks (%lu DRAM ticks), from %lu", (unsigned long)until,
                     (unsigned long)(uint64_t)ut, (unsigned long)curTick_);
            tickTo((uint64_t)ut);
        }
    }
    futex_unlock(&lock_);
}

double DramEpochReplay::balanceAt(uint32_t core, uint64_t seq) {
    if (!sys_ || !clOn()) return 0.0;
    futex_lock(&lock_);
    double b = 0.0;
    auto it = cl_.find(core);
    if (it != cl_.end()) {
        capCore(core, it->second);
        b = it->second.ledBase;
        for (auto e = it->second.led.begin(); e != it->second.led.end() && e->first < seq; ++e) b += e->second;
    }
    futex_unlock(&lock_);
    return b;
}

double DramEpochReplay::measuredBefore(uint32_t core, uint64_t seq) {   // (1.14.0)
    if (!sys_ || !clOn() || !ledMOn_) return 0.0;
    futex_lock(&lock_);
    double m = 0.0;
    auto it = cl_.find(core);
    if (it != cl_.end()) {
        m = it->second.ledMBase;
        for (auto e = it->second.ledM.begin(); e != it->second.ledM.end() && e->first < seq; ++e) m += e->second;
    }
    futex_unlock(&lock_);
    return m;
}

bool DramEpochReplay::openBefore(uint32_t core, uint64_t seq) {
    if (!sys_ || !clOn()) return false;
    futex_lock(&lock_);
    auto it = cl_.find(core);
    bool o = false;
    if (it != cl_.end()) {
        CoreCL& k = it->second;
        o = !k.live.empty() && *k.live.begin() < seq;
        if (!o && k.dmaOpen && k.dmaSeq < seq && k.out == 0) recDmaClose(k);   // a DMA transfer done before the mark: its balance
    }
    futex_unlock(&lock_);
    return o;
}

double DramEpochReplay::shiftOf(uint32_t core) {
    if (!sys_ || !clOn()) return 0.0;
    futex_lock(&lock_);
    double s = 0.0;
    auto it = cl_.find(core);
    if (it != cl_.end()) {
        const CoreCL& k = it->second;
        s = k.diff + k.refSeen - (double)k.dlyTot;   // as clRelease for the next access it records: its clock holds every delay it was given, dlySeen only those its released records carried
        if (k.ooo && s < 0.0) s = 0.0;
    }
    futex_unlock(&lock_);
    return s;
}

uint64_t DramEpochReplay::clockCycles() {
    if (!sys_ || !cutMode_ || ticksPerCycle_ <= 0.0) return 0;
    futex_lock(&lock_);
    const uint64_t c = (curTick_ > roiTick0_) ? (uint64_t)((double)(curTick_ - roiTick0_) / ticksPerCycle_) : 0;
    futex_unlock(&lock_);
    return c;
}

void DramEpochReplay::settleApply(uint32_t core, int64_t adj) {
    if (!sys_ || !clOn() || core >= kRecCores) return;
    futex_lock(&lock_);
    auto it = cl_.find(core);
    if (it != cl_.end()) {
        CoreCL& k = it->second;
        if (k.line.on) lineOff("a settlement of ranks");
        capCore(core, k);
        if (adj) {
            k.dlyTot += adj; k.pendDly += adj;
            ledAdd(k, ++seqA_[core], -(double)adj);
            if (adj > 0) { recApplied_ += (uint64_t)adj; recDelays_++; recAppliedCls_[k.host ? 1 : 0] += (uint64_t)adj; setDelayed_ += (double)adj; }
            else setRewound_ += (double)(-adj);
        }
        const double owed = k.diff + (double)used_[core].load(std::memory_order_relaxed) / 1024.0 - (double)k.dlyTot;
        pool_[core].store(owed < 0.0 ? (int64_t)(-owed * k.ovC) : 0, std::memory_order_relaxed);   // as at a phase barrier
    }
    futex_unlock(&lock_);
}

void DramEpochReplay::settlePrune(uint32_t core, uint64_t below) {
    if (!sys_ || !clOn() || core >= kRecCores) return;
    futex_lock(&lock_);
    if (seqA_) below = std::min<uint64_t>(below, seqA_[core] + 1);   // nothing past the core's latest event
    auto it = cl_.find(core);
    if (it != cl_.end() && below > it->second.ledCut) {
        CoreCL& k = it->second;
        auto e = k.led.begin();
        for (; e != k.led.end() && e->first < below; ++e) k.ledBase += e->second;
        k.led.erase(k.led.begin(), e);
        auto em = k.ledM.begin();   // (1.14.0)
        for (; em != k.ledM.end() && em->first < below; ++em) k.ledMBase += em->second;
        k.ledM.erase(k.ledM.begin(), em);
        k.ledCut = below;
    }
    futex_unlock(&lock_);
}

void DramEpochReplay::settleStats(uint64_t& calls, uint64_t& ticks, double& delayed, double& rewound, uint64_t& lateN, double& late) const {
    const double tpc = ticksPerCycle_ > 0.0 ? ticksPerCycle_ : 1.0;
    calls = setCalls_; ticks = (uint64_t)((double)setTicks_ / tpc);
    delayed = setDelayed_; rewound = setRewound_; lateN = lateN_; late = (double)lateT_ / tpc;
}

void DramEpochReplay::markRunEnd() {
    if (!sys_ || !clOn()) return;
    futex_lock(&lock_);
    if (!runEndMarked_) {
        runEndMarked_ = true;
        for (auto& kv : cl_) {
            kv.second.dlyAtEnd = kv.second.dlyTot;
            kv.second.usedAtEnd = (kv.first < kRecCores) ? used_[kv.first].load(std::memory_order_relaxed) : 0;
            kv.second.pendAtEnd = kv.second.pendDly;   // (1.12.189)
            kv.second.line.dlyAtEnd = kv.second.line.dly;
        }
    }
    futex_unlock(&lock_);
}

void DramEpochReplay::settleFinal() {
    if (!sys_ || !clOn() || !roiMarked_ || settled_) return;
    futex_lock(&lock_);
    if (joinSeen_) {
        for (auto& kv : joinRec_) { Rec r = kv.second.first; r.join = 0; pending_[std::max(kv.second.second, anyReplayed_ ? lastReplayed_ + 1 : 0)].push_back(r); }   // the loop did not deliver them: at their stamps
        info("[mem] %s: closed loop with the network: %lu accesses entered the controller when the network delivered them (%lu behind its clock); %zu were not delivered [(1.14.27)]",
             name_.c_str(), (unsigned long)joinN_, (unsigned long)joinLate_, joinRec_.size());
        joinRec_.clear(); joinSeen_ = false;
    }
    keepHist_ = true;
    armClose(true);
    while (!pending_.empty()) { uint64_t ep = pending_.begin()->first; replayEpoch(ep); pending_.erase(ep); pendNe_.erase(ep); }
    lineFlushNet();
    drainAll();
    lineFlushWaiting();
    for (auto& kv : cl_) if (kv.second.dmaOpen && kv.second.out == 0) recDmaClose(kv.second);   // (1.12.189)
    keepHist_ = false;
    settled_ = true;
    settleRun_ = zinfo->roiWall.cycles();
    futex_unlock(&lock_);
}

bool DramEpochReplay::heldEnd(uint32_t core, uint64_t end, double& out) {
    if (!sys_ || !clOn()) return false;
    futex_lock(&lock_);
    bool ok = false;
    auto it = cl_.find(core);
    if (it != cl_.end() && it->second.on && it->second.roiDoneT && roiMarked_) {
        const CoreCL& k = it->second;
        const double tpr = runTicksPerCycle(), t0 = cutMode_ ? (double)roiTick0_ : 0.0;
        const bool waited = core < kRecCores && syncP_ && syncP_[core].load(std::memory_order_relaxed);
        const double pend = runEndMarked_ ? (double)k.pendAtEnd : (double)k.pendDly;
        out = ((double)k.roiDoneT - t0) / tpr + ((waited || k.ooo) ? 0.0 : std::max(0.0, (double)end - k.roiChgEndS - pend));
        /* (1.14.37): the time since that access is the core's own only where it did not wait for others: a barrier or a lock reached too early
         * by the access's lateness was only waited at for less long */
        if (out > (double)end && core < kRecCores && waitTot_) {
            const uint64_t w0 = waitAtRec_[core].load(std::memory_order_relaxed), w1 = waitTot_[core].load(std::memory_order_relaxed);
            if (w1 > w0) out = (double)end + std::max(0.0, out - (double)end - (double)(w1 - w0));
        }
        ok = true;
    }
    futex_unlock(&lock_);
    return ok;
}

double DramEpochReplay::owedEnd(uint32_t core, bool both) {   // both: (1.14.27) also what the core was charged too much (< 0)
    if (!sys_ || !clOn()) return 0.0;
    futex_lock(&lock_);
    double o = 0.0;
    auto it = cl_.find(core);
    if (it != cl_.end() && it->second.on && core < kRecCores) {
        CoreCL& k = it->second;
        capCore(core, k);
        const int64_t used = runEndMarked_ ? k.usedAtEnd : used_[core].load(std::memory_order_relaxed);
        const int64_t dly = runEndMarked_ ? k.dlyAtEnd : k.dlyTot;
        o = k.line.on ? k.line.owed(used, runEndMarked_ ? k.line.dly - k.line.dlyAtEnd : 0) : (k.diff + (double)used / 1024.0 - (double)dly);
        if (g_repThrottle && k.repNeed > 0.0 && k.repNeed - (double)dly > o) o = k.repNeed - (double)dly;   // the REP throttle (reconcileAtBarrier)
    }
    futex_unlock(&lock_);
    return (both || o > 0.0) ? o : 0.0;
}

uint32_t DramEpochReplay::chargeLast(uint32_t lat, bool boot, uint32_t floor) {
    if (!t_lastOk) return lat;
    t_lastOk = false;
    if (!boot) return (t_lastRef < lat) ? lat - t_lastRef : 0;   // the refund was taken at the record
    futex_lock(&lock_);
    auto it = pending_.find(t_lastEp);
    if (it != pending_.end() && t_lastIdx < it->second.size() && it->second[t_lastIdx].core == t_lastCore &&
        it->second[t_lastIdx].stamp == t_lastStamp) {
        Rec& r = it->second[t_lastIdx];
        r.chg = lat; r.boot = 1;
        if (clOn() && roiMarked_ && r.hold && r.core < kRecCores) {
            const uint32_t take = refTake(r.core, (lat > floor) ? (int64_t)(lat - floor) : 0);
            if (take) {
                const double tu = (double)take / ovA_[r.core].load(std::memory_order_relaxed);
                const int64_t tu1024 = (int64_t)std::llround(tu * 1024.0);
                pool_[r.core].fetch_sub(take, std::memory_order_relaxed); used_[r.core].fetch_add(tu1024, std::memory_order_relaxed);
                r.ref = take; r.refT = (float)tu; r.ref1024 = tu1024; recRefund_ += take; lat -= take;
                { auto kc = cl_.find(r.core); if (kc != cl_.end()) ledAdd(kc->second, r.seq, (double)tu1024 / 1024.0); }   // (1.12.216)
            }
        }
    }
    futex_unlock(&lock_);
    return lat;
}

/* the dump's reconciliation counters and report. Under lock_. */
void DramEpochReplay::recReport() {
    if (depHeldN_) info("[mem] %s: load_order: dependence: %lu loads waited for the reply of the miss their address came from (whole run) [(1.14.27)]", name_.c_str(), (unsigned long)depHeldN_);
    double pend = 0.0, neg = 0.0, pmax = 0.0; uint32_t pn = 0, nc = 0, nl = 0; int pcore = -1;
    uint64_t ls = lineSent_, ln = 0, lu = 0;   // (1.14.72)
    for (const auto& kv : cl_) {
        if (!kv.second.on || kv.first >= kRecCores) continue;
        nc++;
        const int64_t usedRaw = used_[kv.first].load(std::memory_order_relaxed);
        const double owed = kv.second.line.on ? kv.second.line.owed(usedRaw) : (kv.second.diff + (double)usedRaw / 1024.0 - (double)kv.second.dlyTot);
        if (kv.second.line.on) { nl++; ls += kv.second.line.nAll; ln += kv.second.line.nNet; lu += kv.second.line.nUnseen; }
        if (owed >= 1.0) { pend += owed; pn++; if (owed > pmax) { pmax = owed; pcore = (int)kv.first; } }
        else if (owed < 0.0) neg += owed;
    }
    if (ls) info("[mem] %s: simulation.ooo_replay: core: %lu accesses were sent when their element's own micro-ops started them (%lu measured in the network's loop, %lu by nothing); %u of %u cores to the end",
                 name_.c_str(), (unsigned long)ls, (unsigned long)ln, (unsigned long)lu, nl, nc);
    if (pimid::debugChecks()) {
        uint64_t n = 0, mv = 0, runs = 0, steps = 0, recs = 0, open = 0; int64_t by = 0, mx = 0;
        for (auto& kv : cl_) if (auto& e = kv.second.line.eng) { if (!e->over()) open++; n += e->sent; mv += e->moved; by += e->movedBy; mx = std::max(mx, e->movedMax); runs += e->runs; steps += e->steps; recs += e->R.next(); }
        if (recs) info("[uop_line] accesses sent %lu, final start differs from the one sent %lu (%ld cycles, largest %ld); runs %lu, %.1f steps a record; cores with something open %lu",
                       (unsigned long)n, (unsigned long)mv, (long)by, (long)mx, (unsigned long)runs, (double)steps / (double)recs, (unsigned long)open);
    }
    uint64_t n = 0;
    for (const auto& ar : recSt_) for (const RecStat& s : ar) n += s.n;
    profRecReads_.set(n); profRecCycles_.set(recApplied_); profRecRefund_.set(recRefund_); profRecPending_.set((uint64_t)pend);
    profRecPendingMax_.set((uint64_t)pmax); profRecCharged_.set(recChgSum_);
    profRoiTail_.set((closeArmed_ && lastHeldDone_ > closeTick_) ? lastHeldDone_ - closeTick_ : 0);
    profRoiDrain_.set((closeArmed_ && lastRoiDone_ > closeTick_) ? lastRoiDone_ - closeTick_ : 0);
    static const char* cn[3] = {"device", "host", "devstore"};
    for (int k = 0; k < 3; k++) for (int b = 0; b < 2; b++) {
        const RecStat& s = recSt_[k][b];
        if (s.n == 0) continue;
        uint64_t p95 = 0, cum = 0;
        const uint64_t lim = (s.n * 95 + 99) / 100;
        for (uint64_t i = 0; i < s.hist.size(); i++) { cum += s.hist[i]; if (cum >= lim) { p95 = i; break; } }
        info("[rec] %s %s%s: n=%lu charged=%.2f measured=%.2f absErr=%.2f p95=%lu%s bias=%+.2f",
             name_.c_str(), cn[k], b ? "/boot" : "", (unsigned long)s.n,
             (double)s.chg / (double)s.n, (double)s.meas / (double)s.n, (double)s.absSum / (double)s.n,
             (unsigned long)p95, p95 >= kRecHist ? "+" : "", (double)s.sum / (double)s.n);
    }
    if (n == 0) return;
    info("[rec] %s: closed loop %s, %u core(s); release shift mean %.1f cycles over %lu records; credit device %.0f host %.0f devstore %.0f; overlap device %.3f host %.3f",
         name_.c_str(), clOn() ? "on" : "off", nc, clShiftN_ ? clShiftSum_ / (double)clShiftN_ / ticksPerCycle_ : 0.0, (unsigned long)clShiftN_,
         recCredit_[0], recCredit_[1], recCredit_[2], recOvUni_[0] > 0.0 ? recOvChg_[0] / recOvUni_[0] : 1.0, recOvUni_[1] > 0.0 ? recOvChg_[1] / recOvUni_[1] : 1.0);
    if (recDmaN_) info("[rec] %s: DMA transfers reconciled %lu, their balance %.0f cycles", name_.c_str(), (unsigned long)recDmaN_, recDma_);
    if (g_repThrottle) {
        double gEnd = 0.0; int gCore = -1;
        for (const auto& kv : cl_) { const double g = kv.second.repNeed - (double)kv.second.dlyTot; if (g > gEnd) { gEnd = g; gCore = (int)kv.first; } }
        info("[rec] %s: REP throttle: %lu REP-string accesses left their core's gate after they were ready (waits %.0f cycles, largest %.0f); "
             "delay given beyond the balance %.0f cycles at %lu barriers; backlog at a barrier mean %.1f, largest %lu (core %lu) over %lu "
             "core-barriers; still required at the report %.0f cycles (core %d)",
             name_.c_str(), (unsigned long)repThr_.late, repThr_.waitSum, repThr_.waitMax, repThr_.extra, (unsigned long)repThr_.extraN,
             repThr_.bars ? repThr_.backlogSum / (double)repThr_.bars : 0.0, (unsigned long)repThr_.backlogMax, (unsigned long)repThr_.backlogCore,
             (unsigned long)repThr_.bars, gEnd, gCore);
    }
    info("[rec] %s: applied=%lu cycles in %lu delays over %lu barriers; refunded=%lu; pending=%.0f on %u core(s) (max %.0f, core %d); negative=%.0f; applied device %lu host %lu",
         name_.c_str(), (unsigned long)recApplied_, (unsigned long)recDelays_, (unsigned long)recBarriers_, (unsigned long)recRefund_, pend, pn, pmax, pcore, neg,
         (unsigned long)recAppliedCls_[0], (unsigned long)recAppliedCls_[1]);
    if (capOn_ && capDropCycles_ >= 0.5) {   // (1.14.26): cycles dropped by the outstanding-time cap
        double uSum = 0.0;
        uint32_t cN = 0;
        for (const auto& kv : cl_) {
            if (kv.second.capDropped > 0.0) { cN++; uSum += kv.second.outUni.total; }
        }
        info("[rec] %s: outstanding-time cap: dropped %.0f cycles in %lu cap(s) on %u core(s) (their outstanding unions %.0f cycles)",
             name_.c_str(), capDropCycles_, (unsigned long)capDropN_, cN, uSum);
    }
    if (fenceN_)   // (1.13.2): the coherence-flush fences (fenceSeal) and the core starts they held
        info("[rec] %s: coherence-flush fences %lu; core starts held behind one %lu, waiting %.0f cycles in all (in the cores' "
             "balances, applied with them)", name_.c_str(), (unsigned long)fenceN_, (unsigned long)fenceHeldN_, fenceWait_);
    {   // the host cores' prefetched lines their requests found (their shards hold only this replay's records)
        uint64_t pn = 0, pl = 0; int64_t pc = 0;
        for (uint32_t c = 0; c < kPfCores; c++) {
            PfShard& k = g_pfSh[c];
            std::lock_guard<std::mutex> g(k.m);
            if (k.inst != this) continue;
            pn += k.n; pl += k.late; pc += k.corr;
        }
        if (pn)
            info("[rec] %s: requests that found a line an L2 prefetcher fetched: %lu settled against its replayed arrival (%lu waited "
                 "longer than charged), correction %+ld cycles", name_.c_str(), (unsigned long)pn, (unsigned long)pl, (long)pc);
    }
    if (recComms_)
        info("[rec] %s: at message-passing entry (%lu): delayed %lu cycles, rewound %lu cycles", name_.c_str(), (unsigned long)recComms_,
             (unsigned long)recCommDelay_, (unsigned long)recCommRewind_);
}

void DramEpochReplay::finalizeEpoch(uint64_t epoch) {
    /* (1.14.19) the debug checks' assertion: an epoch's price is finalized once */
    if (pimid::debugChecks() && !dbgFinalized_.insert(epoch).second) {
        dbgFinalTwice_++;
        info("[pum] checks: epoch %lu finalized twice", (unsigned long)epoch);
    }
    auto a = acc_.find(epoch);
    if (a == acc_.end()) return;
    recSettle(a->second);   // (1.12.189)
    std::vector<uint32_t> perMi(kPriceKinds * (size_t)numMIs_, 0);   // (1.12.189): per price slot
    for (uint32_t m = 0; m < kPriceKinds * numMIs_ && m < a->second.cnt.size(); ++m)
        if (a->second.cnt[m] > 0) perMi[m] = std::max<uint32_t>(1, (uint32_t)((a->second.sum[m] + a->second.cnt[m] / 2) / a->second.cnt[m]));   // (1.12.189): see partialMean
    if (cutMode_ && priceWindow() > 1) {   // (1.12.153): the price window's finalized epochs
        winSum_[epoch] = a->second.sum; winCnt_[epoch] = a->second.cnt;
        while (winSum_.size() > 4 * (size_t)priceWindow() + 8) { winSum_.erase(winSum_.begin()); winCnt_.erase(winCnt_.begin()); }
    }
    fedEp_.erase(epoch);
    acc_.erase(a);
    frozen_[epoch] = perMi;
    if (cutMode_) {   // 1.12.17: an interface idle in this epoch keeps its last measured value
        std::vector<uint32_t> c = perMi;
        for (uint32_t m = 0; m < kPriceKinds * numMIs_ && m < lastValue_.size(); ++m) if (c[m] == 0) c[m] = lastValue_[m];
        carried_[epoch] = c;
    }
    for (uint32_t m = 0; m < kPriceKinds * numMIs_ && m < lastValue_.size(); ++m) if (perMi[m] > 0) lastValue_[m] = perMi[m];
}

/* everything fed is served (pre-ROI before the window opens; the tail before
 * the counters are read). Bounded so a lost request cannot hang the run.
 * (1.12.278): bounded by PROGRESS, not by a fixed total. The drain used to stop after 50,000,000 DRAM cycles whatever was
 * left; a run whose controller ended the ROI far behind its requests (one element on one bank, a random-access kernel:
 * 1.9 M requests behind) wrote the rest off as unserved: issued and priced, never served, their waits never
 * reconciled into the run time. It now stops only when 50,000,000 DRAM cycles pass with no request served (a lost
 * request), or at a hard cap far beyond any real backlog (4096 cycles per request still held at the drain's start). */
void DramEpochReplay::drainAll() {
    if (par()) { drainAllPar(); return; }   // (1.12.144)
    auto held = [this]() { return (uint64_t)outstanding_ + (uint64_t)waitingN_ + (uint64_t)rel_.size() + (uint64_t)clHeld_ + netOut_ + pumHeldCount() + rlHeld_; };
    const uint64_t held0 = held(), cap = std::max<uint64_t>(kDrainIdleBound, 4096ull * held0);
    uint64_t guard = 0, idle = 0, last = held0;
    while (held() > 0 && idle < kDrainIdleBound && guard < cap) {   // (1.12.189): + released / held; (1.12.278): progress bound
        tickOnce(); guard++;
        const uint64_t h = held();
        if (h < last) { last = h; idle = 0; } else idle++;
    }
    if (rlHeld_ > 0) { rlUnserved_ += rlHeld_; rlHeld_ = 0; rlQ_.clear(); rlLane_.clear(); }   // (1.14.27)
    if (guard > kDrainIdleBound)
        info("[mem] %s: the drain served a backlog of %lu request(s) over %lu DRAM cycles, past the former fixed bound of %lu "
             "(their waits are reconciled as any other) [(1.12.278)]", name_.c_str(), (unsigned long)held0, (unsigned long)guard,
             (unsigned long)kDrainIdleBound);
    if (outstanding_ > 0 || waitingN_ > 0 || !rel_.empty() || clHeld_ > 0 || netOut_ > 0) {
        if (roiMarked_ && lineRun()) lineOff("accesses that never ended");
        raw_.unserved += outstanding_ + waitingN_ + rel_.size() + clHeld_ + netOut_;
        netOut_ = 0; netAcc_.clear(); netFix_.clear();
        outstanding_ = 0; waitingN_ = 0; doors_.clear(); doorHost_.clear(); inflight_.clear();
        rel_.clear(); clHeld_ = 0; for (auto& kv : cl_) { kv.second.fifo.clear(); kv.second.out = 0; kv.second.outI = kv.second.ifeQ = 0; kv.second.live.clear(); kv.second.depHeld.clear(); kv.second.depCe.clear(); kv.second.line.reset(); }   // (1.12.216): live
    }
    while (!acc_.empty()) finalizeEpoch(acc_.begin()->first);
}

void DramEpochReplay::replayEpoch(uint64_t epoch) {
    if (par()) { replayEpochPar(epoch); return; }   // (1.12.144)
    /* (1.14.19) the debug checks' assertion: an epoch is replayed once */
    if (pimid::debugChecks() && !dbgReplayed_.insert(epoch).second) {
        dbgReplayTwice_++;
        info("[pum] checks: epoch %lu replayed twice", (unsigned long)epoch);
    }
    armClose(false);   // 1.12.18: cut mode, once the run time's ROI end is known
    std::vector<Rec>& recs = pending_[epoch];
    std::sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) {
        if (a.stamp != b.stamp) return a.stamp < b.stamp;
        if (a.mi != b.mi) return a.mi < b.mi;
        if (a.addr != b.addr) return a.addr < b.addr;
        return a.wr < b.wr;
    });
    EpochAcc& acc = acc_[epoch];
    if (acc.sum.empty()) { acc.sum.assign(kPriceKinds * (size_t)numMIs_, 0); acc.cnt.assign(kPriceKinds * (size_t)numMIs_, 0); }   // (1.12.189): price slots
    acc.pend += recs.size(); acc.fed = false; fedEp_.erase(epoch);
    recFeed(acc, recs);   // (1.12.189)
    if (clOn() && roiMarked_) {
        /* (1.12.189): the closed-loop replay (see reconcileAtBarrier). Each record goes to its core's queue and reaches
         * the controller when the core can issue it (clRelease), or, without a core, at its stamp; the clock runs
         * to the epoch's last stamp, as below. */
        uint64_t endT = curTick_;
        std::map<uint32_t, size_t> fresh;   // (1.14.72): the cores with new records and where these begin; they are put in the core's order
        for (size_t i = 0; i < recs.size(); ++i) {
            const Rec& r = recs[i];
            uint64_t target = (uint64_t)((double)r.stamp * ticksPerCycle_);
            if (cutMode_) target += roiTick0_;
            const bool out = (closeArmed_ && target > closeTick_) || r.tail;   // as below
            if (out) pastEndRecs_++;
            if (target > endT) endT = target;
            Waiting w{r, epoch, target, out, 0, 0, 0};
            if (g_repThrottle) w.queued = curTick_;   // REP throttle: the tick it reaches its core's queue
            CoreCL* k = clCore(r.core);
            lineHanded(r);
            if (k) { if (k->line.on) fresh.emplace(r.core, k->fifo.size()); if (r.ife) k->ifeQ++; k->fifo.push_back(w); clHeld_++; if (r.hold) k->live.insert(r.seq); if (!k->line.on) clRelease(*k); }   // (1.12.216): live
            else clQueue(w, target);
        }
        for (auto& kv : fresh) {
            CoreCL& k = cl_.find(kv.first)->second;
            if (k.line.on) std::stable_sort(k.fifo.begin() + (std::ptrdiff_t)kv.second, k.fifo.end(), [](const Waiting& a, const Waiting& b) { return a.r.seq < b.r.seq; });
        }
        for (auto& kv : fresh) { const auto k = cl_.find(kv.first); if (k != cl_.end()) clRelease(k->second); }
        acc.fed = true; fedEp_.insert(epoch);
        serveRel();
        fedEnd_ = std::max(fedEnd_, endT);
        if (!realTime_ && !joinSeen_) lineTickTo(endT, epoch);   // (1.14.27): in the network's closed loop the loop moves the clock (joinAdvance); (1.12.216): on the ranks' real time the plugin runs the clock (setRealTime)
        auto ai = acc_.find(epoch);
        if (ai != acc_.end() && ai->second.fed && ai->second.pend == 0) finalizeEpoch(epoch);
        if (cutMode_) { lastFolded_ = epoch; anyFolded_ = true; }
        lastReplayed_ = epoch; anyReplayed_ = true;
        raw_.epochs++;
        return;
    }
    for (size_t i = 0; i < recs.size(); ++i) {
        const Rec& r = recs[i];
        uint64_t target = (uint64_t)((double)r.stamp * ticksPerCycle_);
        if (cutMode_) target += roiTick0_;   // 1.12.17: ROI-relative stamps start at the ROI's DRAM tick
        /* 1.12.18: a request stamped after the
         * ROI end is replayed (the controller's state stays correct) but is
         * outside: source_id 2 (device) / 3 (host) in the controller, and in
         * none of the ROI counts, latencies or row/ACT totals. Judged on its
         * own stamp: a wait at the door never pushes it outside. (1.12.181): a
         * request a co-sim MPI rank issued after its window-close marker is its
         * post-ROI tail and outside whatever its stamp (a rank whose ROI origin
         * is later than another's stamps the start of its tail before the end). */
        const bool out = (closeArmed_ && target > closeTick_) || r.tail;
        if (out) pastEndRecs_++;
        tickTo(target);   // monotone: a stamp behind the clock arrives now
        Waiting w{r, epoch, target, out, 0, nextId_++, curTick_};   // (1.12.145): feed = now
        feedWaiting(w);
    }
    acc.fed = true; fedEp_.insert(epoch);
    if (acc.pend == 0) finalizeEpoch(epoch);
    if (cutMode_) { lastFolded_ = epoch; anyFolded_ = true; }
    lastReplayed_ = epoch; anyReplayed_ = true;
    raw_.epochs++;
}


/* ---- (1.12.144): the per-channel replay (see Chan in the header) ---- */

struct DramEpochReplay::ParHelper {
    std::mutex mu;
    std::condition_variable cv;
    const std::function<void(Chan&)>* job = nullptr;
    Chan* chan = nullptr;
    uint64_t gen = 0, done = 0;
};

void DramEpochReplay::parRun(const std::function<void(Chan&)>& f) {
    if (!helper_) {
        helper_ = new ParHelper();
        ParHelper* h = helper_;
        std::thread th([h]() {
            uint64_t seen = 0;
            while (true) {
                const std::function<void(Chan&)>* j; Chan* c;
                {
                    std::unique_lock<std::mutex> lk(h->mu);
                    h->cv.wait(lk, [&]() { return h->gen != seen; });
                    seen = h->gen; j = h->job; c = h->chan;
                }
                (*j)(*c);
                { std::lock_guard<std::mutex> lk(h->mu); h->done = seen; }
                h->cv.notify_all();
            }
        });
        th.detach();
    }
    ParHelper* h = helper_;
    uint64_t g;
    { std::lock_guard<std::mutex> lk(h->mu); h->job = &f; h->chan = &chans_[1]; g = ++h->gen; }
    h->cv.notify_all();
    f(chans_[0]);
    std::unique_lock<std::mutex> lk(h->mu);
    h->cv.wait(lk, [&]() { return h->done == g; });
}

void DramEpochReplay::chanTotals(uint64_t& h, uint64_t& m, uint64_t& c, uint64_t& r) const {
    h = m = c = r = 0;
    for (const Chan& K : chans_) { uint64_t a = 0, b = 0, x = 0, y = 0; K.sys->pimid_ctrl_totals(a, b, x, y); h += a; m += b; c += x; r += y; }
}

void DramEpochReplay::chanTakeSnap(Chan& K, ChanSnap& s) const {
    s.tick = K.curTick;
    uint64_t a = 0, b = 0, x = 0, y = 0;
    K.sys->pimid_ctrl_totals(a, b, x, y); s.refreshes = y;
    uint64_t w = 0, o = 0;
    if (bankTracked_ && K.sys->pimid_bank_open_totals(w, o)) { s.bankW = w; s.bankO = o; }
    if (pdOn_) { uint64_t u = 0; K.sys->pimid_pd_totals(s.pdC, u, s.pdX); }
}

/* acceptOne on one channel: its own door, in-flight table and counters; the completion is logged, not applied */
bool DramEpochReplay::chanAccept(Chan& K, Waiting& w) {
    const Rec& r = w.r;
    const uint64_t lineBytes = 1ull << lineBits_;
    const uint32_t nb = burstsOf(r.mi);   // (1.14.22): as acceptOne
    const uint64_t step = (chipSplit_ && !isHostMi(r.mi)) ? peStep_ : lineBytes / burstsPerLine_;
    const int typeId = r.wr ? Ramulator::Request::Type::Write : Ramulator::Request::Type::Read;
    for (; w.b < nb; ++w.b) {
        const uint64_t id = w.id;
        Chan* Kp = &K;
        auto cb = [this, Kp, id](Ramulator::Request&) {
            Chan& Q = *Kp;
            auto it = Q.inflight.find(id);
            if (it == Q.inflight.end()) return;
            Inflight& f = it->second;
            if (f.remaining > 1) { f.remaining--; return; }
            const uint64_t lat = (Q.curTick + 1 > f.issueTick) ? (Q.curTick + 1 - f.issueTick) : 1;
            const double tpc = (f.mi < miTicksPerCycle_.size()) ? miTicksPerCycle_[f.mi] : ticksPerCycle_;
            uint64_t latCyc = (uint64_t)((double)lat / tpc + 0.5);
            bool account = true;
            if (f.grp) {
                auto& g = Q.grpLat[f.grp];
                if (g.first == 0) g.first = chips_;
                if (latCyc > g.second) g.second = latCyc;
                if (--g.first > 0) account = false; else { latCyc = g.second; Q.grpLat.erase(f.grp); }
            }
            if (Q.evTick != Q.curTick) { Q.evTick = Q.curTick; Q.seq = 0; }
            Q.evs.push_back(ChanEv{Q.curTick, Q.seq++, f.epoch, f.mi, latCyc, account, f.out, isHostMi(f.mi), f.chg, f.wr, f.hold, f.boot, f.core, f.ref, f.unit, f.issueTick});
            Q.outstanding--;
            Q.inflight.erase(it);
        };
        if (!K.fe->receive_external_requests(typeId, (Ramulator::Addr_t)(r.addr - K.addrOffset + w.b * step),
                                             (isHostMi(r.mi) ? 1 : 0) + (w.out ? 2 : 0) + (r.shadow ? 3 : 0), cb))
            return false;
        if (w.b == 0) {
            K.inflight[w.id] = Inflight{nb, std::min<uint64_t>(w.feed, K.curTick), r.mi, r.wr != 0, w.out, w.epoch, r.grp, r.chg, r.core, r.hold != 0, r.boot != 0, false, r.ref};   // (1.12.145): from the door
            K.inflight[w.id].unit = r.unit;   // (1.14.27)
            K.outstanding++;
            if (K.curTick > w.target) {
                const uint64_t dd = K.curTick - w.target;
                K.doorRecs++; K.doorTicks += dd; if (dd > K.doorMax) K.doorMax = dd;
            }
            if (r.shadow) { }
            else if (w.out) {
                if (isHostMi(r.mi)) { K.d.ohreq++; if (r.wr) K.d.ohwr++; else K.d.ohrd++; }
                else { K.d.oreq++; if (r.wr) K.d.owr++; else K.d.ord++; }
                if (r.mi < outRd_.size()) { if (r.wr) K.outWr[r.mi]++; else K.outRd[r.mi]++; }
            }
            else if (isHostMi(r.mi)) { K.d.hreq++; if (r.wr) K.d.hwr++; else K.d.hrd++; }
            else { K.d.req++; if (r.wr) K.d.wr++; else K.d.rd++; }
        }
    }
    return true;
}

void DramEpochReplay::chanServeDoors(Chan& K) {
    for (auto& kv : K.doors) {
        std::deque<Waiting>& q = kv.second;
        while (!q.empty() && q.front().target <= K.curTick && chanAccept(K, q.front())) { q.pop_front(); K.waitingN--; }
    }
}

/* tickOnce on one channel: the controller tick, its idle state, its door, the snapshots */
void DramEpochReplay::chanTickOnce(Chan& K) {
    K.sys->tick();
    K.curTick++;
    const bool idle = (K.outstanding == 0 && K.waitingN == 0);
    if (idle != K.idleNow) { K.idleFlips.push_back(K.curTick); K.idleNow = idle; }
    if (K.waitingN > 0) chanServeDoors(K);
    if (closeArmed_ && !K.closeSnappedIn && K.curTick >= closeTick_) { chanTakeSnap(K, K.closeSnap); K.closeTaken = true; K.closeSnappedIn = true; }
    else if (roiMarked_ && !closeArmed_ && (K.curTick % kSnapEvery) == 0) { ChanSnap s; chanTakeSnap(K, s); K.snaps.push_back(s); }
    if (roiMarked_ && (!closeArmed_ || keepHist_ || clOn()) && !K.ring.empty()) {   // (1.12.212); (1.12.225): and its increments
        chanTakeSnap(K, K.ring[K.curTick & (kRing - 1)]);
        if (pinSet_) pinFillChan(K);
    }
}

void DramEpochReplay::chanTickTo(Chan& K, uint64_t tick) {
    while (K.curTick < tick) chanTickOnce(K);
}

void DramEpochReplay::chanBegin() {
    for (Chan& K : chans_) {
        K.evs.clear(); K.seq = 0; K.evTick = ~0ull;
        K.idleFlips.clear(); K.idleAtStart = K.idleNow = (K.outstanding == 0 && K.waitingN == 0);
        K.snaps.clear(); K.closeTaken = false; K.closeSnappedIn = closeSnapped_;
        K.d = Chan::Cnt(); K.doorRecs = K.doorTicks = K.doorMax = 0; K.drained = 0;
        K.outRd.assign(outRd_.size(), 0); K.outWr.assign(outWr_.size(), 0);
        if (K.curTick != curTick_) panic("DramEpochReplay %s: channel clock %lu != %lu", name_.c_str(), (unsigned long)K.curTick, (unsigned long)curTick_);
    }
}

/* the shared state after a parallel call over (startTick, endTick], in the single instance's order */
void DramEpochReplay::chanMerge(uint64_t startTick, uint64_t endTick) {
    /* idle ticks in (startTick, upTo]: both channels idle after the tick (a flip at t holds from t on) */
    auto idleCount = [&](uint64_t upTo) -> uint64_t {
        uint64_t n = 0;
        size_t i0 = 0, i1 = 0;
        bool s0 = chans_[0].idleAtStart, s1 = chans_[1].idleAtStart;
        const auto& F0 = chans_[0].idleFlips; const auto& F1 = chans_[1].idleFlips;
        uint64_t t = startTick;   // ticks <= t are counted
        while (t < upTo) {
            uint64_t nx = upTo + 1;
            if (i0 < F0.size() && F0[i0] < nx) nx = F0[i0];
            if (i1 < F1.size() && F1[i1] < nx) nx = F1[i1];
            const uint64_t last = std::min(nx - 1, upTo);   // ticks t+1 .. last keep the states
            if (last > t && s0 && s1) n += last - t;
            if (nx > upTo) break;
            while (i0 < F0.size() && F0[i0] == nx) { s0 = !s0; i0++; }
            while (i1 < F1.size() && F1[i1] == nx) { s1 = !s1; i1++; }
            if (s0 && s1) n++;   // tick nx
            t = nx;
        }
        return n;
    };
    const uint64_t idle0 = raw_.idle, ticks0 = raw_.ticks;
    const auto& A = chans_[0].snaps; const auto& B = chans_[1].snaps;
    if (A.size() != B.size()) panic("DramEpochReplay %s: channel snapshots differ (%lu vs %lu)", name_.c_str(), (unsigned long)A.size(), (unsigned long)B.size());
    for (size_t i = 0; i < A.size(); i++) {
        Snap s; s.tick = A[i].tick; s.ticks = ticks0 + (A[i].tick - startTick); s.idle = idle0 + idleCount(A[i].tick);
        s.refreshes = A[i].refreshes + B[i].refreshes;
        s.bankW = raw_.bankW; s.bankO = raw_.bankO;
        if (bankTracked_) { s.bankW = A[i].bankW + B[i].bankW; s.bankO = A[i].bankO + B[i].bankO; }
        s.pdC = A[i].pdC + B[i].pdC; s.pdX = A[i].pdX + B[i].pdX;
        hist_.push_back(s);
    }
    /* (1.12.212): the merged per-tick ring over (startTick, endTick] (its last kRing ticks): the channels' counters at
     * each tick, the merged idle count as idleCount gives it (both channels idle after the tick) */
    if (!ring_.empty() && roiMarked_ && (!closeArmed_ || keepHist_ || clOn()) && endTick > startTick && !chans_[0].ring.empty() && !chans_[1].ring.empty()) {
        const uint64_t first = (endTick - startTick > kRing) ? endTick - kRing + 1 : startTick + 1;
        uint64_t n = idleCount(first - 1);
        bool s0 = chans_[0].idleAtStart, s1 = chans_[1].idleAtStart;
        const auto& F0 = chans_[0].idleFlips; const auto& F1 = chans_[1].idleFlips;
        size_t i0 = 0, i1 = 0;
        while (i0 < F0.size() && F0[i0] <= first - 1) { s0 = !s0; i0++; }
        while (i1 < F1.size() && F1[i1] <= first - 1) { s1 = !s1; i1++; }
        for (uint64_t t = first; t <= endTick; t++) {
            while (i0 < F0.size() && F0[i0] == t) { s0 = !s0; i0++; }
            while (i1 < F1.size() && F1[i1] == t) { s1 = !s1; i1++; }
            if (s0 && s1) n++;
            const ChanSnap& a = chans_[0].ring[t & (kRing - 1)]; const ChanSnap& b = chans_[1].ring[t & (kRing - 1)];
            if (a.tick != t || b.tick != t) continue;
            Snap& s = ring_[t & (kRing - 1)];
            s.tick = t; s.ticks = ticks0 + (t - startTick); s.idle = idle0 + n;
            s.refreshes = a.refreshes + b.refreshes;
            s.bankW = raw_.bankW; s.bankO = raw_.bankO;
            if (bankTracked_) { s.bankW = a.bankW + b.bankW; s.bankO = a.bankO + b.bankO; }
            s.pdC = a.pdC + b.pdC; s.pdX = a.pdX + b.pdX;
        }
    }
    if (chans_[0].closeTaken != chans_[1].closeTaken) panic("DramEpochReplay %s: channel close snapshots differ", name_.c_str());
    if (chans_[0].closeTaken) {
        const ChanSnap& a = chans_[0].closeSnap; const ChanSnap& b = chans_[1].closeSnap;
        Snap s; s.tick = a.tick; s.ticks = ticks0 + (a.tick - startTick); s.idle = idle0 + idleCount(a.tick);
        s.refreshes = a.refreshes + b.refreshes;
        s.bankW = raw_.bankW; s.bankO = raw_.bankO;
        if (bankTracked_) { s.bankW = a.bankW + b.bankW; s.bankO = a.bankO + b.bankO; }
        s.pdC = a.pdC + b.pdC; s.pdX = a.pdX + b.pdX;
        applySnap(s);
    }
    raw_.ticks += endTick - startTick;
    raw_.idle += idleCount(endTick);
    curTick_ = endTick;
    g_replayProgress.fetch_add(1, std::memory_order_relaxed);   // (1.14.26): the watchdog's
    for (Chan& K : chans_) {
        raw_.req += K.d.req; raw_.rd += K.d.rd; raw_.wr += K.d.wr;
        raw_.hreq += K.d.hreq; raw_.hrd += K.d.hrd; raw_.hwr += K.d.hwr;
        raw_.oreq += K.d.oreq; raw_.ord += K.d.ord; raw_.owr += K.d.owr;
        raw_.ohreq += K.d.ohreq; raw_.ohrd += K.d.ohrd; raw_.ohwr += K.d.ohwr;
        for (size_t m = 0; m < outRd_.size() && m < K.outRd.size(); m++) { outRd_[m] += K.outRd[m]; outWr_[m] += K.outWr[m]; }
        doorRecs_ += K.doorRecs; doorTicks_ += K.doorTicks; if (K.doorMax > doorMax_) doorMax_ = K.doorMax;
    }
    outstanding_ = chans_[0].outstanding + chans_[1].outstanding;
    waitingN_ = chans_[0].waitingN + chans_[1].waitingN;
    // completions: tick, then channel 0 before channel 1, then the channel's own order
    const auto& E0 = chans_[0].evs; const auto& E1 = chans_[1].evs;
    size_t i = 0, j = 0;
    while (i < E0.size() || j < E1.size()) {
        const bool take0 = (j >= E1.size()) || (i < E0.size() && E0[i].tick <= E1[j].tick);
        const ChanEv& e = take0 ? E0[i++] : E1[j++];
        auto a = acc_.find(e.epoch);
        if (!e.out && roiMarked_) lastRoiDone_ = e.tick;   // (1.12.189)
        if (e.unit != ~0u) serveNote(e.unit, e.issue, e.tick + 1, e.wr);   // (1.14.27)
        if (!e.out && e.hold && roiMarked_ && e.tick > lastHeldDone_) { lastHeldDone_ = e.tick; }   // (1.12.189)
        if (e.account) {
            { const uint32_t sl = priceSlot(e.mi, e.wr);   // (1.12.189): the request's kind
              const uint64_t priceLat = ttPriceLat(e.mi, e.issue, e.tick + 1, e.latCyc);   // (1.14.27)
              if (a != acc_.end() && sl < a->second.sum.size()) { a->second.sum[sl] += priceLat; a->second.cnt[sl] += 1; } }
            recDone(a, e.core, e.mi, e.wr, e.hold, e.out, e.boot, ttPriceLat(e.mi, e.issue, e.tick + 1, e.latCyc), e.chg);   // (1.12.189): statistics (open loop)
            if (e.out && e.chg && !e.boot && e.mi < outPriced_.size()) { outPriced_[e.mi]++; outChgLat_[e.mi] += e.chg - std::min(e.chg, e.ref); }   // (1.12.153); (1.12.189): not a bootstrap charge; the charge after its refund
            if (e.out) raw_.olat += e.latCyc;
            else if (e.host) {
                raw_.hlat += e.latCyc;
                if (!e.wr) raw_.hrlat += e.latCyc;   // (1.12.189)
                if (e.latCyc < hLatMin_) hLatMin_ = e.latCyc;
                if (e.latCyc > hLatMax_) hLatMax_ = e.latCyc;
            } else raw_.lat += e.latCyc;
        }
        if (a != acc_.end() && a->second.pend > 0 && --a->second.pend == 0 && a->second.fed) finalizeEpoch(e.epoch);
    }
}

void DramEpochReplay::tickToPar(uint64_t tick) {
    if (curTick_ >= tick) return;
    const uint64_t t0 = curTick_;
    chanBegin();
    std::function<void(Chan&)> f = [this, tick](Chan& K) { chanTickTo(K, tick); };
    parRun(f);
    chanMerge(t0, tick);
}

void DramEpochReplay::drainAllPar() {
    const uint64_t t0 = curTick_;
    chanBegin();
    std::function<void(Chan&)> f1 = [this, t0](Chan& K) {
        auto held = [&K]() { return (uint64_t)K.outstanding + (uint64_t)K.waitingN; };
        const uint64_t held0 = held(), cap = std::max<uint64_t>(kDrainIdleBound, 4096ull * held0);   // (1.12.278): progress bound, as drainAll
        uint64_t guard = 0, idle = 0, last = held0;
        while (held() > 0 && idle < kDrainIdleBound && guard < cap) {
            chanTickOnce(K); guard++;
            const uint64_t h = held();
            if (h < last) { last = h; idle = 0; } else idle++;
        }
        K.drained = K.curTick - t0;
    };
    parRun(f1);
    const uint64_t end = t0 + std::max(chans_[0].drained, chans_[1].drained);
    std::function<void(Chan&)> f2 = [this, end](Chan& K) { chanTickTo(K, end); };
    parRun(f2);
    chanMerge(t0, end);
    if (outstanding_ > 0 || waitingN_ > 0) {
        raw_.unserved += outstanding_ + waitingN_;
        outstanding_ = 0; waitingN_ = 0;
        for (Chan& K : chans_) { K.outstanding = 0; K.waitingN = 0; K.doors.clear(); K.inflight.clear(); }
    }
    while (!acc_.empty()) finalizeEpoch(acc_.begin()->first);
}

void DramEpochReplay::replayEpochPar(uint64_t epoch) {
    /* (1.14.19) the debug checks' assertion: an epoch is replayed once */
    if (pimid::debugChecks() && !dbgReplayed_.insert(epoch).second) {
        dbgReplayTwice_++;
        info("[pum] checks: epoch %lu replayed twice", (unsigned long)epoch);
    }
    armClose(false);
    std::vector<Rec>& recs = pending_[epoch];
    std::sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) {
        if (a.stamp != b.stamp) return a.stamp < b.stamp;
        if (a.mi != b.mi) return a.mi < b.mi;
        if (a.addr != b.addr) return a.addr < b.addr;
        return a.wr < b.wr;
    });
    EpochAcc& acc = acc_[epoch];
    if (acc.sum.empty()) { acc.sum.assign(kPriceKinds * (size_t)numMIs_, 0); acc.cnt.assign(kPriceKinds * (size_t)numMIs_, 0); }   // (1.12.189): price slots
    acc.pend += recs.size(); acc.fed = false; fedEp_.erase(epoch);
    recFeed(acc, recs);   // (1.12.189)
    std::vector<ChanWork> work[2];
    uint64_t end = curTick_;
    for (size_t i = 0; i < recs.size(); ++i) {
        const Rec& r = recs[i];
        uint64_t target = (uint64_t)((double)r.stamp * ticksPerCycle_);
        if (cutMode_) target += roiTick0_;
        const bool out = (closeArmed_ && target > closeTick_) || r.tail;   // (1.12.181): or the tail (see replayEpoch)
        if (out) pastEndRecs_++;
        if (target > end) end = target;
        if (r.ch > 1) panic("DramEpochReplay %s: record on channel %u of a two-channel replay", name_.c_str(), r.ch);
        work[r.ch].push_back(ChanWork{target, Waiting{r, epoch, target, out, 0, nextId_++}});
    }
    const uint64_t t0 = curTick_;
    chanBegin();
    std::function<void(Chan&)> f = [this, &work, end](Chan& K) {
        const int c = (&K == &chans_[0]) ? 0 : 1;
        for (ChanWork& cw : work[c]) {
            chanTickTo(K, cw.target);
            cw.w.feed = K.curTick;   // (1.12.145): the tick the record reached the door
            const uint32_t key = doorKey(cw.w.r);
            std::deque<Waiting>& q = K.doors[key];
            if (!q.empty() || !chanAccept(K, cw.w)) { q.push_back(cw.w); K.waitingN++; }
        }
        chanTickTo(K, end);
    };
    parRun(f);
    chanMerge(t0, end);
    acc.fed = true; fedEp_.insert(epoch);
    if (acc.pend == 0) finalizeEpoch(epoch);
    if (cutMode_) { lastFolded_ = epoch; anyFolded_ = true; }
    lastReplayed_ = epoch; anyReplayed_ = true;
    raw_.epochs++;
}

void DramEpochReplay::ctrlTotals(uint64_t& h, uint64_t& m, uint64_t& c, uint64_t& r) {
    h = m = c = r = 0;
    if (par()) { chanTotals(h, m, c, r); return; }   // (1.12.144)
    if (!sys_->pimid_ctrl_totals(h, m, c, r))
        warn("[mem] %s: the memory system keeps no controller totals; row and refresh counters stay 0", name_.c_str());
}

void DramEpochReplay::markRoi() {
    if (!sys_) return;
    futex_lock(&lock_);
    /* everything recorded so far is pre-ROI: replay it now so the bank state
     * carries into the ROI, then snapshot */
    while (!pending_.empty()) { uint64_t ep = pending_.begin()->first; replayEpoch(ep); pending_.erase(ep); pendNe_.erase(ep); }
    if (roiMarked_ && lineRun()) lineFlushNet();
    drainAll();   // 1.12.18 (drain the lag): the pre-ROI requests are served before the window opens
    if (coldStart_ && !roiMarked_) {   // the region's cold start: every bank closed, untimed, before the counters are taken
        int n = 0;
        if (par()) { for (Chan& K : chans_) if (K.sys) n += K.sys->pimid_close_all_banks(); }
        else n = sys_->pimid_close_all_banks();
        coldPrecharges_ = (uint64_t)n;
    }
    /* the ROI snapshot restarts epoch numbering (mpiNocRoiBasePhase): the
     * frozen pre-ROI epochs are on the old axis and must not be found, or
     * pruned instead of the new ones */
    frozen_.clear();
    dbgReplayed_.clear();
    dbgFinalized_.clear();
    if (maxS_) for (uint32_t k = 0; k < kRecCores; k++) maxS_[k] = 0;   // (1.12.216): ROI stamps only (settleMark)
    pcache_.clear();   // (1.12.145)
    winSum_.clear(); winCnt_.clear();   // (1.12.153)
    if (cutMode_) {   // 1.12.17: the ROI-relative axis starts here
        roiTick0_ = curTick_;
        carried_.clear();
        anyFolded_ = false; lastFolded_ = 0;
    } else {
        /* 1.12.17: open the window AT the ROI start. Records are stamped on the
         * phase clock (numPhases x phase length + the core's offset), so the
         * first ROI record is at or after numPhases x phase length now. The
         * DRAM clock sat at the last pre-ROI request (0 when the device had no
         * pre-ROI traffic, as in co-simulation), and the first ROI replay then
         * ticked through the whole pre-ROI span INSIDE the window: co-sim
         * cosim_HBM3_omp_gemv counted 9.49e9 DRAM ticks (2.96e9 core cycles)
         * against a 3.53e8-cycle ROI, with its idle ticks and refreshes. The
         * same ticks are run either way (bank and refresh state are unchanged);
         * only the window boundary moves. */
        const uint64_t pl = zinfo->phaseLength > 0 ? zinfo->phaseLength : 10000;
        /* 1.12.18: open at the run time's roi_begin
         * stamp, the phase clock plus the opening core's offset. */
        const uint64_t open = (zinfo->roiWall.source == 1 && !zinfo->roiWall.ended && zinfo->roiWall.beginStamp > 0)
                            ? zinfo->roiWall.beginStamp : (uint64_t)zinfo->numPhases * pl;
        tickTo((uint64_t)((double)(hostOnly_ ? open : pimidHostToDev(open)) * ticksPerCycle_));   // (1.12.283): the phase clock on this axis
    }
    closeArmed_ = closeSnapped_ = false; closeTick_ = closeLate_ = pastEndRecs_ = 0;   // 1.12.18: every mode
    hist_.clear();   // 1.12.18 (shift by lag)
    ring_.assign(kRing, Snap()); for (Snap& s : ring_) s.tick = ~0ull; closeFromSnap_ = false;   // (1.12.212): the per-tick ring
    pinFree(); closeFromPin_ = false;   // (1.12.225)
    if (par()) for (Chan& K : chans_) { K.ring.assign(kRing, ChanSnap()); for (ChanSnap& x : K.ring) x.tick = ~0ull; }
    ctrlTotals(raw_.hits, raw_.misses, raw_.conflicts, raw_.refreshes);
    bankTotals();   // 1.12.18
    base_ = raw_;
    basePriced_ = rawPriced_.load(); baseBoot_ = rawBoot_.load();
    baseHPriced_ = rawHPriced_.load(); baseHBoot_ = rawHBoot_.load();   // 1.12.18
    hLatMin_ = ~0ull; hLatMax_ = 0;
    subRowWrapRoi_.store(0, std::memory_order_relaxed);
    /* (1.12.189): the reconciliation counts the ROI's accesses only; the replay is drained, no record is held */
    for (auto& ar : recSt_) for (RecStat& s : ar) s = RecStat();
    for (double& x : recCredit_) x = 0.0;
    recOvChg_[0] = recOvChg_[1] = recOvUni_[0] = recOvUni_[1] = 0.0;
    recApplied_ = recDelays_ = recBarriers_ = recRefund_ = 0; recAppliedCls_[0] = recAppliedCls_[1] = 0; recChgSum_ = 0; lastRoiDone_ = lastHeldDone_ = 0; recDma_ = 0.0; recDmaN_ = 0;
    recCommDelay_ = recCommRewind_ = recComms_ = 0; runEndMarked_ = settled_ = false;
    capDropCycles_ = 0.0; capDropN_ = 0;
    clShiftSum_ = 0.0; clShiftN_ = 0; cl_.clear(); compBin_.clear(); lineWake_.clear(); lineGone_ = false; lineSent_ = 0; lineLeg_ = 0.0;
    for (uint32_t k = 0; k < kRecCores; k++) { pool_[k].store(0, std::memory_order_relaxed); used_[k].store(0, std::memory_order_relaxed); ovA_[k].store(1.0, std::memory_order_relaxed); refSh_[k] = RefSh(); }
    std::fill(perChan_.begin(), perChan_.end(), 0);
    const bool again = roiMarked_;
    roiMarked_ = true;
    if (!again && !hostOnly_ && zinfo->hierarchy.dramTimetable[0]) {   // (1.14.27): memory.dram.timetable starts with the region
        std::vector<std::array<double, 2>> ph;
        std::ifstream in(zinfo->hierarchy.dramTimetable);
        std::string line;
        double sum = 0.0;
        while (std::getline(in, line)) {
            const size_t h = line.find('#');
            if (h != std::string::npos) line.resize(h);
            std::istringstream ls(line);
            double d = 0, u = 0;
            if (!(ls >> d >> u)) continue;
            ph.push_back({{d / tckNs_, u / tckNs_}});
            sum += d;
        }
        const int64_t st = (int64_t)std::ceil(zinfo->hierarchy.dramTimetableStartUs * 1e3 / tckNs_);
        bool ok = !ph.empty();
        if (par()) { for (Chan& K : chans_) ok = ok && K.sys->pimid_timetable(ph, (int)zinfo->hierarchy.dramTimetablePolicy, st); }
        else ok = ok && sys_->pimid_timetable(ph, (int)zinfo->hierarchy.dramTimetablePolicy, st);
        if (!ok) panic("DramEpochReplay %s: memory.dram.timetable: %s has no phase, or this controller does not take a timetable "
                       "(it needs a bank-level placement whose host requests use the channel's data bus)", name_.c_str(), zinfo->hierarchy.dramTimetable);
        ttArmedTick_ = par() ? chans_[0].curTick : curTick_;
        ttHold_ = (zinfo->hierarchy.dramTimetablePolicy == 2);
        ttStartTick_ = ttArmedTick_ + (uint64_t)st;
        ttEndTick_ = ttStartTick_ + (uint64_t)std::ceil(sum / tckNs_);
        info("[mem] %s: memory.dram.timetable armed: %lu phases, %.3f ns in all, policy %s, start %.3f us after the region's begin [(1.14.27)]", name_.c_str(),
             (unsigned long)ph.size(), sum, zinfo->hierarchy.dramTimetablePolicy == 1 ? "observe" : zinfo->hierarchy.dramTimetablePolicy == 2 ? "hold" : "yield",
             zinfo->hierarchy.dramTimetableStartUs);
    }
    if (!again) relayProbe();   // (1.14.27)
    futex_unlock(&lock_);
    info("[mem] %s: statistics window %s at roi_begin (%lu pre-ROI requests replayed; counters report the ROI only) [1.11.98]",
         name_.c_str(), again ? "re-opened" : "opened", (unsigned long)base_.req);
    if (coldStart_ && !again)
        info("[mem] %s: cold start: every bank closed before the region (%lu precharge-all commands, untimed)", name_.c_str(),
             (unsigned long)coldPrecharges_);
}

void DramEpochReplay::finalize() {
    if (!sys_) return;
    /* 1.11.98: never block here. finalize() runs inside the
     * statistics dump, which zsim also runs from its exit handler; if the
     * model exits in the middle of a replay (Ramulator calls std::exit on an
     * invalid state) the exiting thread already holds the lock and a plain
     * lock deadlocks the process instead of letting it exit. */
    if (!futex_trylock_nospin_timeout(&lock_, 2000000000ull)) {
        warn("[mem] %s: the replay lock is held (exit during a replay?); the counters keep their last window", name_.c_str());
        return;
    }
    armClose(true);   // 1.12.18: before the pending epochs cross the ROI end (phase mode: armed here)
    if (settled_ && closeArmed_ && zinfo->roiWall.cycles() != settleRun_) {   // (1.12.189): the run time was raised (settleFinal)
        closeArmed_ = closeSnapped_ = false; closeLate_ = 0; settleRun_ = zinfo->roiWall.cycles();
        armClose(true);
    }
    pinFree();   // (1.12.225): the close is final
    /* replay whatever is still pending so the controller totals cover the window */
    while (!pending_.empty()) { uint64_t ep = pending_.begin()->first; replayEpoch(ep); pending_.erase(ep); pendNe_.erase(ep); }
    lineFlushNet();
    drainAll();   // 1.12.18 (drain the lag): every fed request served before the counters are read
    lineFlushWaiting();
    /* (1.14.19) The PuM records complete here, after the ROI end: the per-run
     * line with their charged and measured time and the replay's late-record
     * count is printed now, once the drain has made them final. */
    /* (1.14.19) the late-record counts of every run under the debug checks:
     * the ordinary-only baselines and the non-PuM cells report the same
     * quantity the PuM line does, without changing a normal run's output. */
    if (pimid::debugChecks()) {
        const double tck = (tckNs_ > 0.0) ? tckNs_ : 0.0;
        info("[mem] %s: late records=%lu late_ticks=%lu late_ns=%.1f", name_.c_str(),
             (unsigned long)lateN_, (unsigned long)lateT_, (double)lateT_ * tck);
        info("[mem] %s: subarray row wraps=%lu (roi=%lu)", name_.c_str(),
             (unsigned long)subRowWrap_.load(std::memory_order_relaxed),
             (unsigned long)subRowWrapRoi_.load(std::memory_order_relaxed));
        /* (1.14.19) the fix-1 assertion: no epoch replayed or finalized twice */
        info("[pum] checks: epochs replayed twice=%lu finalized twice=%lu operands outside one subarray=%lu",
             (unsigned long)dbgReplayTwice_, (unsigned long)dbgFinalTwice_, (unsigned long)pumOperandSpan_);
        /* (1.14.19) the controller's checks: no two primitives overlap in one
         * subarray, no refresh issues while a subarray it covers is held, no
         * ordinary command reaches a held subarray; and the PREs a primitive
         * issued to close an open row. */
        uint64_t po = 0, ro = 0, oo = 0, pc = 0, stv = 0;
        if (sys_ && sys_->pimid_pum_checks(po, ro, oo, pc, stv))
            info("[pum] checks: subarray primitive overlaps=%lu refresh held=%lu ordinary held=%lu pum pres=%lu subarray timing violations=%lu",
                 (unsigned long)po, (unsigned long)ro, (unsigned long)oo, (unsigned long)pc, (unsigned long)stv);
        if (dbgReplayTwice_ || dbgFinalTwice_ || pumOperandSpan_ || po || ro || oo || stv) {
            pumCheckFailed_ = true;
            if (!pumCheckFailSaid_) {
                pumCheckFailSaid_ = true;
                info("[pum] CHECK FAILED (%s): epochs_replayed_twice=%lu finalized_twice=%lu "
                     "operands_outside_one_subarray=%lu subarray_primitive_overlaps=%lu "
                     "refresh_held=%lu ordinary_held=%lu subarray_timing_violations=%lu",
                     name_.c_str(), (unsigned long)dbgReplayTwice_, (unsigned long)dbgFinalTwice_,
                     (unsigned long)pumOperandSpan_, (unsigned long)po, (unsigned long)ro,
                     (unsigned long)oo, (unsigned long)stv);
            }
        }
    }
    if (pumCell_ && !pumFinalSaid_ && (pumOps_ || !pumJobs_.empty() || !pumRecs_.empty())) {
        pumFinalSaid_ = true;
        const std::string wu = sys_ ? sys_->pimid_pum_window_name() : std::string();
        uint64_t pend = 0, outs = 0;
        for (const auto& kv : pumJobs_) pend += kv.second.size();
        for (const auto& kv : pumOut_) outs += kv.second;
        uint64_t refc = 0, refov = 0, gwin = 0, gtrrd = 0, pde = 0, pdx = 0;
        if (sys_) { sys_->pimid_pum_refresh(refc, refov); sys_->pimid_pum_gate(gwin, gtrrd); sys_->pimid_pum_pd(pde, pdx); }
        const double tck = (pumTckNs_ > 0.0) ? pumTckNs_ : 0.0;
        const double tpc = (ticksPerCycle_ > 0.0) ? ticksPerCycle_ : 1.0;
        const uint64_t span = (pumSpanSet_ && pumLastDone_ > pumFirstRel_)
                                  ? (uint64_t)std::llround((double)(pumLastDone_ - pumFirstRel_) / tpc) : 0;
        info("[pum] final ops=%lu tfaw_tokens=%.2f tfaw_waits=%lu tfaw_wait_ns=%.1f bank_waits=%lu bank_wait_ns=%.1f "
             "trrd_waits=%lu trrd_wait_ns=%.1f refresh_waits=%lu refresh_wait_ns=%.1f pd_waits=%lu pd_wait_ns=%.1f "
             "pre_waits=%lu pre_wait_ns=%.1f "
             "refresh_cmds=%lu refresh_overlaps=%lu ord_act_win=%lu ord_act_trrd=%lu "
             "charged_cycles=%lu measured_cycles=%lu pd_entries=%lu pd_exits=%lu pum_span=%lu "
             "late_records=%lu late_ticks=%lu window_unit=%s pending_jobs=%lu bank_requests=%lu",
             (unsigned long)pumOps_, (double)pumTokens_ / 1000.0, (unsigned long)pumTfawWaits_, pumTfawWaitTicks_ * tck,
             (unsigned long)pumBankWaits_, pumBankWaitTicks_ * tck,
             (unsigned long)pumTrrdWaits_, pumTrrdWaitTicks_ * tck,
             (unsigned long)pumRefreshWaits_, pumRefreshWaitTicks_ * tck,
             (unsigned long)pumPdWaits_, pumPdWaitTicks_ * tck,
             (unsigned long)pumPreWaits_, pumPreWaitTicks_ * tck,
             (unsigned long)refc, (unsigned long)refov, (unsigned long)gwin, (unsigned long)gtrrd,
             (unsigned long)pumChgCycles_, (unsigned long)pumMeasCycles_,
             (unsigned long)pde, (unsigned long)pdx, (unsigned long)span,
             (unsigned long)lateN_, (unsigned long)lateT_, wu.empty() ? "-" : wu.c_str(),
             (unsigned long)pend, (unsigned long)outs);
    }
    /* 1.12.18: a host-only instance closes its window at
     * the current phase clock, as markRoi opens it there: a decoupled host
     * memory sits idle through a co-simulated kernel, and its replayed DRAM
     * time (and the refresh commands counted in it) would otherwise end at
     * the host's last request. Monotone; bank and refresh state carry on. */
    /* 1.12.18 (run time = elapsed wall clock):
     * every instance closes its window at the ROI END, the run time's one
     * owner (zinfo->roiWall), not at its last request's drain: the DRAM
     * refreshes and idles through the rest of the ROI, and its background
     * and refresh are priced over the same window as everything else.
     * Monotone (a drain past the end stays); bank and refresh state carry on.
     * Phase-clock stamps in phase mode; the ROI-relative end in cut mode. */
    bool closedAtEnd = false;
    if (roiMarked_ && zinfo->roiWall.ended && closeArmed_) {
        /* 1.12.18: the close armed above -- cut mode at the
         * ROI-relative end on the rank cores' clock, phase mode at the
         * pricing window's end (the run time raised to the busy max). */
        const uint64_t t0 = curTick_;
        tickTo(closeTick_);
        closedAtEnd = true;
        if (!closeReported_) {
            closeReported_ = true;
            info("[mem] %s: replay window closed at the ROI end (run time %lu cycles, source %u): %lu DRAM cycles ticked past the last request's drain; window %lu DRAM cycles [1.12.18]",
                 name_.c_str(), (unsigned long)zinfo->roiWall.cycles(), (unsigned)zinfo->roiWall.source,
                 (unsigned long)(curTick_ - t0), (unsigned long)((closeSnapped_ ? snapTicks_ : raw_.ticks) - base_.ticks));
            if (closeSnapped_ && clOn() && !par())
                info("[mem] %s: not served at the ROI end: %lu host and %lu PE requests waiting, %lu in the controller; served in the ROI: %lu host, %lu PE [(1.14.26)]",
                     name_.c_str(), (unsigned long)closeHeldH_, (unsigned long)closeHeldP_, (unsigned long)closeInCtl_,
                     (unsigned long)(raw_.hreq - base_.hreq), (unsigned long)(raw_.req - base_.req));
            if (closeSnapped_ && (cutMode_ || pastEndRecs_ > 0 || closeLate_ > 0))
                info("[mem] %s: 1.12.18: window frozen at the ROI end (DRAM tick %lu%s): ticks, idle ticks, refreshes and bank-open time are counted to it; "
                     "%lu record(s) stamped past it or issued in a rank's post-ROI tail replayed OUTSIDE the ROI (not priced, see outside*), %lu DRAM cycles replayed past it; "
                     "host records stamped on the host core's own clock %lu, on the ROI-relative phase grid %lu",
                     name_.c_str(), (unsigned long)closeTick_, closeLate_ ? " -- reached late, the clock stood past it" : "",
                     (unsigned long)pastEndRecs_, (unsigned long)(curTick_ > closeTick_ ? curTick_ - closeTick_ : 0),
                     (unsigned long)hostCoreStamps_.load(), (unsigned long)hostPhaseStamps_.load());
            if (closeLate_ > 0 && closeFromPin_) {
                info("[mem] %s: the ROI end became known %lu DRAM cycles after the clock passed it; its time-based counters are the close tick's own (kept from a rank's closing-barrier arrival on)",
                     name_.c_str(), (unsigned long)closeLate_);
            }
            if (closeLate_ > 0 && !closeFromSnap_ && !closeFromPin_)
                info("[mem] %s: the ROI end became known %lu DRAM cycles after the clock passed it; its time-based counters are the close tick's own (per-tick history of %lu DRAM cycles) [(1.12.212)]",
                     name_.c_str(), (unsigned long)closeLate_, (unsigned long)kRing);
        }
    }
    if (!closedAtEnd && hostOnly_ && !cutMode_ && roiMarked_) {
        const uint64_t pl = zinfo->phaseLength > 0 ? zinfo->phaseLength : 10000;
        tickTo((uint64_t)((double)((uint64_t)zinfo->numPhases * pl) * ticksPerCycle_));
    }
    if (relayOn_ && !rlReported_ && sys_) {   // (1.14.27)
        rlReported_ = true;
        std::array<uint64_t, 5> v = {};
        sys_->pimid_relay_totals(v);
        info("[relay] %s: transfers %lu, bursts asked %lu, column reads %lu, column writes %lu, chip activates %lu, state bursts %lu, clocks a transfer gave way to the host %lu, "
             "started late %lu, unserved %lu (cumulative)", name_.c_str(), (unsigned long)rlTrains_, (unsigned long)rlBursts_, (unsigned long)v[0], (unsigned long)v[1],
             (unsigned long)v[2], (unsigned long)v[3], (unsigned long)v[4], (unsigned long)rlLate_, (unsigned long)rlUnserved_);
    }
    if (hostDataBus_ && !hdbReported_) {   /* (1.12.169): the host data bus at bank-parallel placements */
        uint64_t hc = 0, hb = 0;
        bool got = false;
        if (par()) {
            for (Chan& K : chans_) { uint64_t a = 0, b = 0; if (K.sys->pimid_hdb_totals(a, b)) { hc += a; hb += b; got = true; } }
        } else got = sys_ && sys_->pimid_hdb_totals(hc, hb);
        if (got && zinfo->hierarchy.dramTimetable[0]) {   // (1.14.27)
            std::vector<std::array<int64_t, 13>> tv;
            if (par()) { for (Chan& K : chans_) K.sys->pimid_timetable_totals(tv); } else sys_->pimid_timetable_totals(tv);
            for (size_t c = 0; c < tv.size(); c++) {
                const auto& t = tv[c];
                const auto ns = [&](int64_t k) { return k < 0 ? -1.0 : (double)k * tckNs_; };
                info("[mem] %s: timetable channel %lu: armed_ns %.3f start_ns %.3f begin_ns %.3f end_ns %.3f ran_ns %.3f stopped_ns %.3f stops %ld overlap_ck %ld drain_ck %ld "
                     "window_host_service_ns %.3f since_start_ns %.3f since_start_host_service_ns %.3f window_host_requests %ld phases_done %ld [(1.14.27)]",
                     name_.c_str(), (unsigned long)c, (double)ttArmedTick_ * tckNs_, ns(t[0]), ns(t[1]), ns(t[2]), ns(t[3]), ns(t[4]), (long)t[5], (long)t[6], (long)t[7], ns(t[8]), ns(t[9]), ns(t[10]),
                     (long)t[11], (long)t[12]);
            }
        }
        if (got) {
            hdbReported_ = true;
            info("[mem] %s: host data bus (bank-parallel placement; the standard's burst occupancy, nBL clocks per column access of a channel "
                 "(an HBM pseudo-channel: its own bus), either direction, with its same-group spacing, turnaround and rank switch; PE data stays in the chip "
                 "and does not use it): host column commands %lu, burst clocks %lu (cumulative, every window)",
                 name_.c_str(), (unsigned long)hc, (unsigned long)hb);
            if (hostWriteQueue_ > 0 || hostDrainWrites_ > 0 || hostDrainReads_ > 0 || hostBypassLimit_ >= 0) {   // (1.14.26)
                std::array<uint64_t, 12> a = {};
                bool ag = false;
                if (par()) {
                    for (Chan& K : chans_) {
                        std::array<uint64_t, 12> w = {};
                        if (!K.sys->pimid_hdb_arb_totals(w)) continue;
                        for (int i = 0; i < 9; i++) a[i] += w[i];
                        if (w[9] > a[9]) { a[9] = w[9]; a[11] = w[11]; }
                        if (w[10] > a[10]) a[10] = w[10];
                        ag = true;
                    }
                } else ag = sys_ && sys_->pimid_hdb_arb_totals(a);
                if (ag) {
                    const double rdMean = a[3] ? (double)a[4] / (double)a[3] : 0.0;
                    const double wrMean = a[5] ? (double)a[6] / (double)a[5] : 0.0;
                    info("[mem] %s: host/PE arbitration: PE refused rd %lu wr %lu, host writes refused by Q %lu; "
                         "drain turns rd %lu (mean %.2f) wr %lu (mean %.2f); bypass holds %lu lapses %lu; "
                         "host max wait rd %lu (ended at clock %lu) wr %lu clocks [(1.14.26)]",
                         name_.c_str(), (unsigned long)a[0], (unsigned long)a[1], (unsigned long)a[2],
                         (unsigned long)a[3], rdMean, (unsigned long)a[5], wrMean,
                         (unsigned long)a[7], (unsigned long)a[8],
                         (unsigned long)a[9], (unsigned long)a[11], (unsigned long)a[10]);
                }
                if (clOn() && hostMis_ > 0 && !par())
                    info("[mem] %s: PE requests that waited at a door behind a host request: %lu (mean %.1f clocks) [(1.14.26)]",
                         name_.c_str(), (unsigned long)peBehindHost_, peBehindHost_ ? (double)peBehindHostClk_ / (double)peBehindHost_ : 0.0);
            }
        }
    }
    if (chipSplit_ && !chipReported_) {   /* 1.12.18 */
        uint64_t sa = 0, cw = 0, cc = 0, ca = 0;
        bool got = false;
        if (par()) {   // (1.12.144)
            for (Chan& K : chans_) { uint64_t a = 0, b = 0, x = 0, y = 0; if (K.sys->pimid_chip_totals(a, b, x, y)) { sa += a; cw += b; cc += x; ca += y; got = true; } }
        } else got = sys_ && sys_->pimid_chip_totals(sa, cw, cc, ca);
        if (got) {
            chipReported_ = true;
            info("[mem] %s: chip split x%u, host requests in lock step: host commands on the DIMM CA bus %lu, of them ACTs %lu (TIMING: one rank-wide ACT each); "
                 "host chip ACTs beyond chip 0 %lu (ENERGY: every chip's ACT is in hostActivates); host candidate-cycles held by the DIMM CA bus %lu (cumulative, every window)",
                 name_.c_str(), chips_, (unsigned long)cc, (unsigned long)ca, (unsigned long)sa, (unsigned long)cw);
        }
    }
    if (colProbe_) {   /* (1.14.22): the bound probe: the spacing of the PE column commands of each bank and each chip */
        std::array<int64_t, 8> v = {0, 0, 0, INT64_MAX, INT64_MAX, INT64_MAX, INT64_MAX, 0};
        bool got = false;
        if (par()) {
            for (Chan& K : chans_) {
                std::array<int64_t, 8> w = {0, 0, 0, INT64_MAX, INT64_MAX, INT64_MAX, INT64_MAX, 0};
                if (!K.sys->pimid_col_probe(w)) continue;
                v[0] += w[0]; v[1] += w[1]; v[2] = std::max(v[2], w[2]); v[7] += w[7];
                for (int i = 3; i <= 6; i++) v[i] = std::min(v[i], w[i]);
                got = true;
            }
        } else got = sys_ && sys_->pimid_col_probe(v);
        if (got && v[0] > 0 && v[0] != probeLast_) {
            probeLast_ = v[0];
            const double colB = (double)(chipSplit_ ? chipColBytes_ : (1u << txBits_));
            auto gbs = [&](int64_t clocks, int64_t cmds) { return (clocks > 0 && clocks < INT64_MAX) ? colB * (double)cmds / ((double)clocks * tckNs_) : 0.0; };
            info("[mem] %s: PE column commands (the physical-bound probe, cumulative over the replay, inside and outside the ROI): %ld on %ld bank(s), at most %ld on one bank; "
                 "one bank: smallest gap between two column commands %ld DRAM clocks, smallest span of 16 consecutive ones %ld clocks; one %s unit (%ld in use): smallest gap %ld, "
                 "span of 16 %ld clocks; one column command moves %.0f B => peak sustained of one bank %.3f GB/s, of one %s unit %.3f GB/s (tCK %.4f ns) [(1.14.22)]",
                 name_.c_str(), (long)v[0], (long)v[1], (long)v[2], (long)(v[3] == INT64_MAX ? 0 : v[3]), (long)(v[4] == INT64_MAX ? 0 : v[4]),
                 chipSplit_ ? "chip" : "rank/pseudo-channel/channel", (long)v[7], (long)(v[5] == INT64_MAX ? 0 : v[5]), (long)(v[6] == INT64_MAX ? 0 : v[6]),
                 colB, gbs(v[4], 15), chipSplit_ ? "chip" : "rank/pseudo-channel/channel", gbs(v[6], 15), tckNs_);
        }
    }
    if (!winReported_) {   /* (1.12.273): the activation window (tFAW) at the replayed ACTs */
        uint64_t pr = 0, kp = 0, wa = 0, wc = 0, wm = 0, br = 0;
        bool got = false;
        if (par()) {
            for (Chan& K : chans_) {
                uint64_t a = 0, b = 0, c = 0, d = 0, e = 0, f = 0;
                if (K.sys->pimid_win_totals(a, b, c, d, e, f)) { pr += a; kp += b; wa += c; wc += d; wm = std::max(wm, e); br += f; got = true; }
            }
        } else got = sys_ && sys_->pimid_win_totals(pr, kp, wa, wc, wm, br);
        if (got && pr > 0) {
            winReported_ = true;
            info("[mem] %s: activation window (tFAW, at most four ACTs per window, at the level the standard places it): %lu ACTs issued, "
                 "%lu under a kept window; %lu of them waited for the window (it was their last constraint to clear and later than "
                 "their request's arrival), %lu DRAM cycles in all, at most %lu for one ACT; ACTs issued inside a full window %lu "
                 "(cumulative over the replay, inside and outside the ROI) [(1.12.273)]",
                 name_.c_str(), (unsigned long)pr, (unsigned long)kp, (unsigned long)wa, (unsigned long)wc, (unsigned long)wm,
                 (unsigned long)br);
            /* (1.12.286): by window unit, the node the window sits at. Reporting only. */
            std::map<std::string, std::array<uint64_t, 5>> units;   // ACTs, waited, DRAM cycles, largest, breaches
            if (par()) {
                for (size_t i = 0; i < chans_.size(); i++) {
                    std::map<std::string, std::array<uint64_t, 5>> one;
                    if (!chans_[i].sys->pimid_win_units(one)) continue;
                    for (const auto& kv : one) {   // a channel instance is its own channel 0
                        const std::string n = kv.first.rfind("channel0", 0) == 0 ? "channel" + std::to_string(i) + kv.first.substr(8) : kv.first;
                        auto& e = units[n];
                        for (int k = 0; k < 5; k++) { if (k == 3) e[k] = std::max(e[k], kv.second[k]); else e[k] += kv.second[k]; }
                    }
                }
            } else if (sys_) sys_->pimid_win_units(units);
            if (!units.empty()) {
                uint64_t sa = 0, sw = 0, sc = 0, sm = 0, sb = 0, amin = ~0ull, amax = 0, nb = 0;
                std::vector<std::pair<std::string, std::array<uint64_t, 5>>> waits;
                for (const auto& kv : units) {
                    const auto& e = kv.second;
                    sa += e[0]; sw += e[1]; sc += e[2]; sm = std::max(sm, e[3]); sb += e[4];
                    amin = std::min(amin, e[0]); amax = std::max(amax, e[0]);
                    if (e[4]) nb++;
                    if (e[1]) waits.push_back(kv);
                }
                std::stable_sort(waits.begin(), waits.end(), [](const std::pair<std::string, std::array<uint64_t, 5>>& a, const std::pair<std::string, std::array<uint64_t, 5>>& b) { return a.second[2] > b.second[2]; });
                info("[mem] %s: activation window by unit (the node the window sits at; with the chip split a rank is one chip): %lu units, %lu to %lu ACTs each; "
                     "%lu units had ACTs that waited for it; units with an ACT issued inside a full window: %lu [(1.12.286)]",
                     name_.c_str(), (unsigned long)units.size(), (unsigned long)amin, (unsigned long)amax, (unsigned long)waits.size(), (unsigned long)nb);
                if (!waits.empty()) {
                    std::string t;
                    const size_t show = std::min(waits.size(), (size_t)16);
                    for (size_t i = 0; i < show; i++) {
                        const auto& e = waits[i].second;
                        t += " " + waits[i].first + ":" + std::to_string(e[1]) + "/" + std::to_string(e[0]) + "/" + std::to_string(e[2]) + "/" + std::to_string(e[3]);
                    }
                    if (waits.size() > show) t += " (and " + std::to_string(waits.size() - show) + " more)";
                    info("[mem] %s: activation-window waits by unit, most DRAM cycles first (unit:waited/ACTs/DRAM cycles/largest):%s [(1.12.286)]", name_.c_str(), t.c_str());
                }
                if (sa != kp || sw != wa || sc != wc || sm != wm || sb != br)
                    info("[mem] %s: the activation-window units do not add up to the totals (ACTs %lu/%lu, waited %lu/%lu, DRAM cycles %lu/%lu, largest %lu/%lu, inside a full window %lu/%lu) [(1.12.286)]",
                         name_.c_str(), (unsigned long)sa, (unsigned long)kp, (unsigned long)sw, (unsigned long)wa, (unsigned long)sc, (unsigned long)wc, (unsigned long)sm, (unsigned long)wm, (unsigned long)sb, (unsigned long)br);
            }
            if (kp < pr)
                info("[mem] %s: %lu of the %lu ACTs had no activation window on their path, so this run does NOT enforce tFAW for them%s "
                     "[(1.12.273), (1.12.274), (1.12.276)]",
                     name_.c_str(), (unsigned long)(pr - kp), (unsigned long)pr,
                     winOff_ ? " (the window is off by configuration: activation_window: off)" : "");
        }
    }
    ctrlTotals(raw_.hits, raw_.misses, raw_.conflicts, raw_.refreshes);
    bankTotals();   // 1.12.18
    /* 1.12.18: the ctrl* row and activate counters are the DEVICE
     * interfaces' share (the controller's totals minus the host requests'),
     * the host* counters the host's; refreshes, ticks, idle ticks and the
     * bank-open time are the array's, whoever caused them. */
    /* 1.12.18: and minus the requests outside the ROI (source_id 2/3) */
    profActivates_.set((raw_.acts - raw_.hacts - raw_.oacts) - (base_.acts - base_.hacts - base_.oacts));   // 1.12.18
    if (hostMis_ > 0) {
        profHRequests_.set(raw_.hreq - base_.hreq);
        profHReads_.set(raw_.hrd - base_.hrd);
        profHWrites_.set(raw_.hwr - base_.hwr);
        profHLatSum_.set(raw_.hlat - base_.hlat);
        profHRLatSum_.set(raw_.hrlat - base_.hrlat);   // (1.12.189)
        profHRowHits_.set(raw_.hhits - base_.hhits);
        profHRowMisses_.set(raw_.hmisses - base_.hmisses);
        profHRowConflicts_.set(raw_.hconflicts - base_.hconflicts);
        profHActivates_.set(raw_.hacts - base_.hacts);
        profHPriced_.set(rawHPriced_.load() - baseHPriced_);
        profHBootstrap_.set(rawHBoot_.load() - baseHBoot_);
    }
    /* 1.12.18: cut mode -- the time-based counters end at the ROI end */
    const bool snap = closeSnapped_;
    if (bankTracked_) {
        profBankOpenCycles_.set((snap ? snapBankO_ : raw_.bankO) - base_.bankO);
        profBankOpenWindow_.set((snap ? snapBankW_ : raw_.bankW) - base_.bankW);
    }
    /* SET, not add: finalize() runs at every statistics dump and the totals
     * are cumulative (adding them counted every request ~4x). */
    profRequests_.set(raw_.req - base_.req);
    profReads_.set(raw_.rd - base_.rd);
    profWrites_.set(raw_.wr - base_.wr);
    profPumReads_.set(pumRd_.load()); profPumWrites_.set(pumWr_.load());   // (1.14.20)
    profRoiWin_.set(roiMarked_ ? 1 : 0);   // (1.14.20)
    profLatSum_.set(raw_.lat - base_.lat);
    profEpochs_.set(raw_.epochs - base_.epochs);
    profUnserved_.set(raw_.unserved - base_.unserved);
    profTicks_.set((snap ? snapTicks_ : raw_.ticks) - base_.ticks);
    profIdleTicks_.set((snap ? snapIdle_ : raw_.idle) - base_.idle);
    profRowHits_.set((raw_.hits - raw_.hhits - raw_.ohits) - (base_.hits - base_.hhits - base_.ohits));   // 1.12.18: the device's share; ROI only
    profRowMisses_.set((raw_.misses - raw_.hmisses - raw_.omisses) - (base_.misses - base_.hmisses - base_.omisses));
    profRowConflicts_.set((raw_.conflicts - raw_.hconflicts - raw_.oconflicts) - (base_.conflicts - base_.hconflicts - base_.oconflicts));
    /* 1.12.18: outside the ROI, not priced */
    profORequests_.set(raw_.oreq - base_.oreq);
    profOReads_.set(raw_.ord - base_.ord);
    profOWrites_.set(raw_.owr - base_.owr);
    profORowHits_.set(raw_.ohits - base_.ohits);
    profORowMisses_.set(raw_.omisses - base_.omisses);
    profORowConflicts_.set(raw_.oconflicts - base_.oconflicts);
    profOActivates_.set((raw_.oacts - raw_.ohacts) - (base_.oacts - base_.ohacts));
    profOHostReads_.set(raw_.ohrd - base_.ohrd);
    profOHostWrites_.set(raw_.ohwr - base_.ohwr);
    profOHostActivates_.set(raw_.ohacts - base_.ohacts);
    applyOutside();
    profRefreshes_.set((snap ? snapRefreshes_ : raw_.refreshes) - base_.refreshes);
    if (pdOn_) {   // 1.12.20: the power-down unit-cycles over the same window as ctrlTicks
        profPdCycles_.set((snap ? snapPdC_ : raw_.pdC) - base_.pdC);
        profPdUnits_.set(raw_.pdU);
        profPdExits_.set((snap ? snapPdX_ : raw_.pdX) - base_.pdX);
    }
    profPriced_.set(rawPriced_.load() - basePriced_);
    profBootstrap_.set(rawBoot_.load() - baseBoot_);
    uint64_t used = 0, mx = 0, tot = 0;
    for (uint64_t v : perChan_) { if (v) used++; if (v > mx) mx = v; tot += v; }
    profChannelsUsed_.set(used);
    profMaxChanPermille_.set(tot ? (mx * 1000 + tot / 2) / tot : 0);
    recReport();   // (1.12.189)
    const uint64_t late = late_, stale = stale_;
    /* a check of the cold start's bank close (simulation.roi_start): PIMID_DEBUG_CLOSE_ALL_AT_END issues the same
     * untimed precharge-all after the statistics are taken, when the region has left banks open, and counts the banks
     * still open after it (must be 0) */
    static const bool dbgClose = getenv("PIMID_DEBUG_CLOSE_ALL_AT_END") != nullptr;
    int dbgN = -1, dbgOpen = -1;
    if (dbgClose) {
        dbgN = 0;
        if (par()) { for (Chan& K : chans_) if (K.sys) dbgN += K.sys->pimid_close_all_banks(); }
        else dbgN = sys_->pimid_close_all_banks();
        dbgOpen = 0;
        if (par()) { for (Chan& K : chans_) if (K.sys) dbgOpen += K.sys->pimid_close_all_banks(); }
        else dbgOpen = sys_->pimid_close_all_banks();
    }
    futex_unlock(&lock_);
    {   /* (1.14.27): the whole run, set-up included */
        std::array<uint64_t, 10> r = {}; bool got = false;
        if (par()) { for (Chan& K : chans_) if (K.sys && K.sys->pimid_refresh_totals(r)) got = true; }
        else got = sys_ && sys_->pimid_refresh_totals(r);
        if (got) info("[mem] %s: refreshes %lu (wait mean %.1f, longest %lu memory clocks; precharge-all held back %lu times); rows a refresh closed under a request that "
                      "still needed them: lock-step host requests %lu (%lu clocks lost), other host requests %lu (%lu), PE requests %lu (%lu) [(1.14.27)]",
                      name_.c_str(), (unsigned long)r[0], r[0] ? (double)r[1] / (double)r[0] : 0.0, (unsigned long)r[2], (unsigned long)r[3], (unsigned long)r[4], (unsigned long)r[5],
                      (unsigned long)r[6], (unsigned long)r[7], (unsigned long)r[8], (unsigned long)r[9]);
    }
    traceFlush();   // (1.14.21)
    if (dbgClose) info("[mem] %s: (debug) precharge-all at the end: %d command(s); a second pass found %d rank(s) with a bank open", name_.c_str(), dbgN, dbgOpen);
    if (doorRecs_ > 0 && !doorReported_) {   // 1.12.18 (drain the lag)
        doorReported_ = true;
        info("[mem] %s: 1.12.18 drain the lag: %lu request(s) found their controller queue full and entered when it could take them, mean wait %.0f, max %lu DRAM cycles; %lu read(s) of an epoch still in flight took its partial mean (%lu with unfinished requests at their age)",
             name_.c_str(), (unsigned long)doorRecs_, (double)doorTicks_ / (double)doorRecs_, (unsigned long)doorMax_, (unsigned long)partial_, (unsigned long)partialAged_);
    }
    {   // (1.12.145): once per dump
        info("[mem] %s: (1.12.145) epoch %u phase(s), read %lu epochs back; %lu partial mean(s) counted unfinished requests at their age",
             name_.c_str(), epochPhases(), (unsigned long)kDramReadLagEpochs, (unsigned long)partialAged_);
    }
    info("[mem] %s: (1.12.153) price window %u epoch(s), each epoch weighted by its request count, a read and a write priced apart (1.12.189)", name_.c_str(), priceWindow());
    if (cutMode_)
        info("[mem] %s: message-passing epoch replay (1.12.17): ROI-relative stamps, epochs folded at the consistent cut; "
             "%lu record(s) joined a later epoch, %lu read(s) took an epoch before the lag", name_.c_str(),
             (unsigned long)late, (unsigned long)stale);
    if (getenv("PIMID_DEBUG_REPLAY"))
        info("[replaydbg] window%s: requests=%lu hits=%lu misses=%lu conflicts=%lu refreshes=%lu ticks=%lu idle=%lu channels=%lu max=%lu permille",
             roiMarked_ ? " (ROI)" : " (whole run: no roi_begin seen)",
             (unsigned long)(raw_.req - base_.req), (unsigned long)(raw_.hits - base_.hits), (unsigned long)(raw_.misses - base_.misses),
             (unsigned long)(raw_.conflicts - base_.conflicts), (unsigned long)(raw_.refreshes - base_.refreshes),
             (unsigned long)(raw_.ticks - base_.ticks), (unsigned long)(raw_.idle - base_.idle), (unsigned long)used,
             (unsigned long)(tot ? (mx * 1000 + tot / 2) / tot : 0));
    if (getenv("PIMID_DEBUG_REPLAY") && hostMis_ > 0)   // 1.12.18
        info("[replaydbg] %s host share%s: requests=%lu hits=%lu misses=%lu conflicts=%lu activates=%lu meanLatency=%.1f host cycles (min %lu max %lu) priced=%lu bootstrap=%lu",
             name_.c_str(), roiMarked_ ? " (ROI)" : " (whole run)",
             (unsigned long)(raw_.hreq - base_.hreq), (unsigned long)(raw_.hhits - base_.hhits),
             (unsigned long)(raw_.hmisses - base_.hmisses), (unsigned long)(raw_.hconflicts - base_.hconflicts),
             (unsigned long)(raw_.hacts - base_.hacts),
             (raw_.hreq > base_.hreq) ? (double)(raw_.hlat - base_.hlat) / (double)(raw_.hreq - base_.hreq) : 0.0,
             (unsigned long)(hLatMin_ == ~0ull ? 0 : hLatMin_), (unsigned long)hLatMax_,
             (unsigned long)(rawHPriced_.load() - baseHPriced_), (unsigned long)(rawHBoot_.load() - baseHBoot_));
}

#else
DramEpochReplay::DramEpochReplay(const std::string&, uint64_t, uint32_t, uint32_t, uint32_t, const char* name, bool, uint32_t) { panic("DramEpochReplay %s: built without Ramulator", name); }
uint32_t DramEpochReplay::addHostInterface(uint64_t) { return 0; }
uint32_t DramEpochReplay::idleServiceCycles(uint64_t, double* b, double* r) const { *b = *r = 0.0; return 0; }
uint32_t DramEpochReplay::hostAccess(uint32_t, uint64_t, uint64_t, uint32_t, bool, bool) { return 0; }
void DramEpochReplay::fenceTag(uint32_t) {}
void DramEpochReplay::fenceNextDeviceCore(uint32_t) {}
void DramEpochReplay::fenceSeal(uint32_t) {}
void DramEpochReplay::fenceCore(uint32_t, uint32_t) {}
void DramEpochReplay::fenceDevice(uint32_t) {}
void DramEpochReplay::fenceCoreStart(uint32_t, uint64_t) {}
void DramEpochReplay::hostLineAddr(uint64_t, uint64_t& a, uint32_t& c) { a = 0; c = 0; }
void DramEpochReplay::setHostPrefetch(bool) {}
void DramEpochReplay::setHostStream(bool) {}
void DramEpochReplay::setPrefetchTag(uint32_t) {}
void DramEpochReplay::prefetchConsumed(uint32_t, uint32_t, uint64_t, uint64_t, uint64_t) {}
void DramEpochReplay::prefetchDropped(uint32_t, uint32_t) {}
void DramEpochReplay::bindCounters(uint32_t, Counter*, Counter*, Counter*, Counter*) {}
void DramEpochReplay::recordAddr(uint64_t, uint64_t, uint64_t, uint32_t, bool, uint32_t, uint8_t, uint32_t) {}
void DramEpochReplay::recTotals(uint64_t (&v)[4]) { for (int i = 0; i < 4; i++) v[i] = 0; }
DramEpochReplay::~DramEpochReplay() {}
void DramEpochReplay::record(uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint64_t, bool, uint32_t, uint32_t, bool, uint32_t, bool) {}
void DramEpochReplay::reconcileAtBarrier(const std::function<bool(uint32_t)>&, bool) {}
bool DramEpochReplay::lineRun() const { return false; }
bool DramEpochReplay::lineActive(uint32_t) { return false; }
bool DramEpochReplay::lineEnd(uint32_t, double&) { return false; }
void DramEpochReplay::lineNetDone(uint32_t, uint64_t, double, double) {}
void DramEpochReplay::lineDelayed(uint32_t, uint32_t, uint64_t, bool) {}
void DramEpochReplay::dmaBurst(bool) {}
void DramEpochReplay::noteSync(uint32_t) {}
void DramEpochReplay::notePumTraffic(bool) {}
int64_t DramEpochReplay::reconcileCore(uint32_t, uint64_t) { return 0; }
void DramEpochReplay::delaysPaid(const std::function<void(uint32_t, int64_t)>&) {}
DramEpochReplay::SetMark DramEpochReplay::settleMark(uint32_t, uint64_t) { return SetMark(); }   // (1.12.216)
void DramEpochReplay::settleOrigin(uint32_t) {}
void DramEpochReplay::noteCloseCandidate(uint64_t) {}
bool DramEpochReplay::settles(uint32_t) { return false; }
void DramEpochReplay::setRealTime(bool) {}
std::vector<size_t> DramEpochReplay::settleNext(const std::vector<std::vector<std::pair<uint32_t, uint64_t>>>& s, uint64_t, bool& ran, bool& step) {
    ran = false; step = false; std::vector<size_t> o; for (size_t i = 0; i < s.size(); i++) o.push_back(i); return o;
}
void DramEpochReplay::runTo(uint64_t) {}
void DramEpochReplay::setClocks(const std::vector<std::pair<uint32_t, uint64_t>>&) {}
bool DramEpochReplay::followsBalance() const { return false; }
uint64_t DramEpochReplay::dynBound_() { return ~0ull; }
double DramEpochReplay::balanceAt(uint32_t, uint64_t) { return 0.0; }
double DramEpochReplay::measuredBefore(uint32_t, uint64_t) { return 0.0; }
bool DramEpochReplay::openBefore(uint32_t, uint64_t) { return false; }
double DramEpochReplay::shiftOf(uint32_t) { return 0.0; }
uint64_t DramEpochReplay::clockCycles() { return 0; }
void DramEpochReplay::settleApply(uint32_t, int64_t) {}
void DramEpochReplay::settlePrune(uint32_t, uint64_t) {}
void DramEpochReplay::settleStats(uint64_t& calls, uint64_t& ticks, double& delayed, double& rewound, uint64_t& lateN, double& late) const {
    calls = ticks = lateN = 0; delayed = rewound = late = 0.0;
}
void DramEpochReplay::markRunEnd() {}
void DramEpochReplay::settleFinal() {}
double DramEpochReplay::owedEnd(uint32_t, bool) { return 0.0; }
bool DramEpochReplay::heldEnd(uint32_t, uint64_t, double&) { return false; }
uint32_t DramEpochReplay::chargeLast(uint32_t lat, bool, uint32_t) { return lat; }
bool DramEpochReplay::lastRecorded() const { return false; }
void DramEpochReplay::markRoi() {}
void DramEpochReplay::ctrlTotals(uint64_t&, uint64_t&, uint64_t&, uint64_t&) {}
uint64_t DramEpochReplay::composeAddr(uint32_t, uint32_t, uint64_t, uint64_t, uint32_t*, int, bool) { return 0; }
uint32_t DramEpochReplay::serviceLatency(uint32_t, uint64_t, bool, bool, bool) { return 0; }
void DramEpochReplay::pumConfigure(uint32_t, uint32_t, double) {}
void DramEpochReplay::recordPum(uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, int, const std::vector<pimid::PumPhase>&, bool, uint32_t, uint32_t) {}
uint32_t DramEpochReplay::pumWaitPrice(uint32_t, uint64_t) { return 0; }
uint64_t DramEpochReplay::pumClock() { return 0; }
std::string DramEpochReplay::pumWindowName() { return std::string(); }
void DramEpochReplay::pumStats(uint64_t& ops, uint64_t& tokens, uint64_t& tfawWaits, uint64_t& bankWaits,
                               uint64_t& trrdWaits, uint64_t& refreshWaits, uint64_t& pdWaits, uint64_t& preWaits,
                               double& tfawWaitNs, double& bankWaitNs, double& trrdWaitNs,
                               double& refreshWaitNs, double& pdWaitNs, double& preWaitNs, uint64_t& measCycles,
                               uint64_t& chgCycles, uint64_t& lateN, uint64_t& lateT,
                               uint64_t& pdEntries, uint64_t& pdExits, uint64_t& spanCycles) {
    ops = tokens = tfawWaits = bankWaits = trrdWaits = refreshWaits = pdWaits = preWaits = measCycles = chgCycles = lateN = lateT = 0;
    tfawWaitNs = bankWaitNs = trrdWaitNs = refreshWaitNs = pdWaitNs = preWaitNs = 0.0;
    pdEntries = pdExits = spanCycles = 0;
}
uint64_t DramEpochReplay::pumKeyOf(uint64_t) const { return 0; }
uint64_t DramEpochReplay::pumOccOf(uint64_t) const { return 0; }
uint64_t DramEpochReplay::pumOccKey(uint64_t, uint32_t) const { return 0; }
uint32_t DramEpochReplay::pumSubarrayOf(uint64_t) const { return 0; }
uint32_t DramEpochReplay::pumSubarrayOfRow(uint64_t) const { return 0; }
void DramEpochReplay::notePumOperandSpan() {}
uint32_t DramEpochReplay::pumRowOf(uint64_t) const { return 0; }
void DramEpochReplay::feedWaiting(Waiting&) {}
void DramEpochReplay::pumEnqueue(const Waiting&) {}
void DramEpochReplay::pumTick() {}
void DramEpochReplay::pumDone(std::map<uint64_t, std::deque<PumJob>>::iterator) {}
void DramEpochReplay::pumFlush(uint64_t) {}
uint64_t DramEpochReplay::pumHeldCount() const { return 0; }
void DramEpochReplay::initStats(AggregateStat*) {}
void DramEpochReplay::finalize() {}
void DramEpochReplay::relayPush(const RelayTrain&) {}
bool DramEpochReplay::relayPart(RelayPart&) { return false; }
bool DramEpochReplay::serveOf(uint32_t, double&, double&, double&, double&) { return false; }
void DramEpochReplay::setNet(bool, bool) {}
void DramEpochReplay::serveNote(uint32_t, uint64_t, uint64_t, bool) {}
void DramEpochReplay::endNet() {}
uint64_t DramEpochReplay::joinSeq() { return 0; }
bool DramEpochReplay::joinArrive(uint32_t, uint64_t, double) { return false; }
void DramEpochReplay::joinRun(double, std::vector<JoinDone>&) {}
void DramEpochReplay::joinAdvance(double) {}
void DramEpochReplay::joinFeedAll() {}
bool DramEpochReplay::serveWr(uint32_t, double&, uint32_t&, double&, double&, double&) { return false; }
void DramEpochReplay::replayEpoch(uint64_t) {}
void DramEpochReplay::tickTo(uint64_t) {}
void DramEpochReplay::tickOnce() {}
void DramEpochReplay::foldByCut(uint64_t, uint64_t) {}
uint32_t DramEpochReplay::serviceLatencyCut(uint32_t, uint64_t, uint64_t, bool, bool) { return 0; }
void DramEpochReplay::bankTotals() {}
#endif

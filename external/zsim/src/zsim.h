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

#ifndef ZSIM_H_
#define ZSIM_H_

#include <stdint.h>
#include <stdlib.h>
#include <sys/time.h>
#include "constants.h"
#include "debug.h"
#include "locks.h"
#include "pad.h"
#include "zsim_types.h"   // 1.11.8: PhaseActivity

class Core;
class Scheduler;
class AggregateStat;
class StatsBackend;
class ProcessTreeNode;
class GarnetNetwork;
class ProcessStats;
class ProcStats;
class EventQueue;
class ContentionSim;
class EventRecorder;
class PortVirtualizer;
class VectorCounter;
class AccessTraceWriter;
class TraceDriver;
template <typename T> class g_vector;

struct ClockDomainInfo {
    uint64_t realtimeOffsetNs;
    uint64_t monotonicOffsetNs;
    uint64_t processOffsetNs;
    uint64_t rdtscOffset;
    lock_t lock;
};

class TimeBreakdownStat;
enum ProfileStates {
    PROF_INIT = 0,
    PROF_BOUND = 1,
    PROF_WEAVE = 2,
    PROF_FF = 3,
};

enum ProcExitStatus {
    PROC_RUNNING = 0,
    PROC_EXITED = 1,
    PROC_RESTARTME  = 2
};

struct GlobSimInfo {
    //System configuration values, all read-only, set at initialization
    uint32_t numCores;
    uint32_t lineSize;

    //Cores
    Core** cores;

    PAD();

    EventQueue* eventQueue;
    Scheduler* sched;

    //Contention simulation
    uint32_t numDomains;
    ContentionSim* contentionSim;
    EventRecorder** eventRecorders; //CID->EventRecorder* array

    PAD();

    //World-readable
    uint32_t phaseLength;
    uint32_t phaseLengthDev;   // (1.12.277): the device elements' phase length; 0 = phaseLength (pimidPlDev below)
    uint32_t clkNum, clkDen;   // (1.14.0): f_dev / f_host in lowest terms with two clocks (init.cpp), else equal (pimidDevEnd below)
    uint32_t statsPhaseInterval;
    uint32_t freqMHz;

    //Maxima/termination conditions
    uint64_t maxPhases; //terminate when this many phases have been reached
    uint64_t maxMinInstrs; //terminate when all threads have reached this many instructions
    uint64_t maxTotalInstrs; //terminate when the aggregate number of instructions reaches this number
    uint64_t maxSimTimeNs; //terminate when the simulation time (bound+weave) exceeds this many ns
    uint64_t maxProcEventualDumps; //term if the number of heartbeat-triggered process dumps reached this (MP/MT)

    bool ignoreHooks;
    bool blockingSyscalls;
    bool perProcessCpuEnum; //if true, cpus are enumerated according to per-process masks (e.g., a 16-core mask in a 64-core sim sees 16 cores)
    bool oooDecode; //if true, Decoder does OOO (instr->uop) decoding
    uint32_t simdWidth; //SIMD vector width in bits (128, 256, 512), default 128 (SSE)

    PAD();

    //Writable, rarely read, unshared in a single phase
    uint64_t numPhases;
    uint64_t globPhaseCycles; //just numPhases*phaseCycles. It behooves us to precompute it, since it is very frequently used in tracing code.

    uint64_t procEventualDumps;

    PAD();

    ClockDomainInfo clockDomainInfo[MAX_CLOCK_DOMAINS];
    PortVirtualizer* portVirt[MAX_PORT_DOMAINS];

    lock_t ffLock; //global, grabbed in all ff entry/exit ops.

    volatile uint32_t globalActiveProcs; //used for termination
    //Counters below are used for deadlock detection
    volatile uint32_t globalSyncedFFProcs; //count of processes that are in synced FF
    volatile uint32_t globalFFProcs; //count of processes that are in either synced or unsynced FF

    volatile bool terminationConditionMet;

    const char* outputDir; //all the output files mst be dumped here. Stored because complex workloads often change dir, then spawn...

    AggregateStat* rootStat;
    g_vector<StatsBackend*>* statsBackends; // used for termination dumps
    StatsBackend* periodicStatsBackend;
    StatsBackend* eventualStatsBackend;
    ProcessStats* processStats;
    ProcStats* procStats;

    TimeBreakdownStat* profSimTime;
    VectorCounter* profHeartbeats; //global b/c number of processes cannot be inferred at init time; we just size to max

    uint64_t trigger; //code with what triggered the current stats dump

    ProcessTreeNode* procTree;
    ProcessTreeNode** procArray; //a flat view of the process tree, where each process is indexed by procIdx
    ProcExitStatus* procExited; //starts with all set to PROC_RUNNING, each process sets to PROC_EXITED or PROC_RESTARTME on exit. Used to detect untimely deaths (that don;t go thropugh SimEnd) in the harness and abort.
    uint32_t numProcs;
    uint32_t numProcGroups;

    // If true, threads start as shadow and have no effect on simulation until they call the register magic op
    bool registerThreads;

    //If true, do not output vectors in stats -- they're bulky and we barely need them
    bool skipStatsVectors;

    //If true, all the regular aggregate stats are summed before dumped, e.g. getting one thread record with instrs&cycles for all the threads
    bool compactPeriodicStats;

    bool attachDebugger;
    int harnessPid; //used for debugging purposes

    struct LibInfo libzsimAddrs;

    bool ffReinstrument; //true if we should reinstrument on ffwd, works fine with ST apps and it's faster since we run with basically no instrumentation, but it's not precise with MT apps

    //fftoggle stuff
    lock_t ffToggleLocks[256]; //f*ing Pin and its f*ing inability to handle external signals...
    lock_t pauseLocks[256]; //per-process pauses
    volatile bool globalPauseFlag; //if set, pauses simulation on phase end
    volatile bool externalTermPending;

    // Trace writers (stored globally because they need to be deleted when the simulation ends)
    g_vector<AccessTraceWriter*>* traceWriters;

    // Trace-driven simulation (no cores)
    bool traceDriven;
    TraceDriver* traceDriver;

    // Garnet network for device NoC simulation (PIMID integration)
    GarnetNetwork* garnetNetwork;
    class NocWireData* nocWire;   // measured device-fabric wire activity (measured wire activity)
    class DramEpochReplay* dramReplay;   // 1.11.98: the device DRAM controller, replayed per epoch (nullptr = off)
    class DramEpochReplay* hostDramReplay;   // 1.12.18: the decoupled host memory's own replay (nullptr = none, or the host shares dramReplay)
    /* 1.12.18: (bug 7) the host memory controllers the coherence flush's
     * writebacks are sent to (sys.mem.flushWritebacksToMC); nullptr = not
     * routed (the array-side charge in the power report stands). */
    g_vector<class SimpleMemory*>* flushHostMems = nullptr;

    /* 1.11.90: the stat subtrees whose counters are TRAFFIC and must be
     * rebased at roi_begin (cache groups, "mem", "pe_mem"). Core groups are
     * not here: cores rebase their own instrs/cycles in markRoiBegin. */
    g_vector<AggregateStat*>* roiRebaseStats = nullptr;

    // Garnet network for system-level inter-node network (separate instance)
    GarnetNetwork* systemGarnetNetwork = nullptr;

    // PIMID internal DRAM hierarchy (pre-computed latencies from config)
    struct {
        bool enabled = false;
        uint32_t placementLevel = 1;
        uint32_t subarraysPerBank = 4;
        uint32_t banksPerBG = 4;
        uint32_t bgPerChip = 4;
        uint32_t chipsPerRank = 8;
        uint32_t ranksPerChannel = 1;    // >1 for multi-rank (L5)
        bool orgOverridden = false;      // (1.14.26): memory.organization.{bank_groups, banks_per_group} override active
        uint32_t treeTopLevel = 6;       // (1.12.247): the tree root's tier (3: the die of an SRAM/NVM device)
        int32_t  treeLeafLevel = -1;     // (1.12.247): the tree's leaf tier when not the placement (2: SRAM/NVM groups)
        uint32_t treeUnitDiv = 1;        // (1.12.247): placement units per tree leaf
        uint32_t localBusCycles = 0;     // (1.12.247): one crossing of an SRAM/NVM element's local bus (0 = none)
        uint32_t localBusWidthBits = 0;  // (1.12.247): that bus's width
        uint32_t writeBufferEntries = 0; // (1.12.266): memory.write_buffer_entries, an SRAM/NVM element controller's posted writes (0 = blocking)
        uint32_t treeFullLeaves = 0;     // (1.12.258): every placement unit its own tree leaf and endpoint
        uint32_t routeAllAccesses = 0;   // (1.12.258): every access travels the fabric, in both network models
        uint32_t localPathPortBits = 0;  // (1.12.258): the width of an element's port on its group's router (flit-clamped)
        uint32_t localPathNiCycles = 6;  // (1.12.258): a message's network interfaces on that path (the analytical model)
        uint32_t localPathRouterCycles = 1;   // (1.12.258): a router stage on that path
        uint32_t localPathLinkCycles = 1;     // (1.12.258): a link between two routers on that path
        uint32_t localPathShared = 0;    // (1.12.259): garnet_bus: the group's bus carries requests and replies on one medium
        /* (1.14.21): the DRAM's shared buses (noc.levels_from_part / noc.levels.<level>.kind), the analytical model's
         * calendars: busMask bit l = the tree's level l is a bus; busGap / busSwGap [level][previous kind][next kind]
         * (0 read, 1 write): the start-to-start spacing of two bursts on the bus, and when they come from different
         * ranks, in device cycles; busLanes: independent copies of the bus (pseudo-channels). 0 = no buses (the default). */
        uint32_t busMask = 0;
        uint64_t privPathLine = 0;   // (1.14.27) noc.private_paths: a line's time on an element's own path, in 1/busFine device cycles; 0 = the shared network
        uint32_t busFlitBits = 128;
        uint32_t busGap[7][2][2] = {};
        uint32_t busSwGap[7][2][2] = {};
        uint32_t busLanes[7] = {1, 1, 1, 1, 1, 1, 1};
        uint32_t busBursts[7] = {1, 1, 1, 1, 1, 1, 1};   // (1.14.23) the data bursts one line message books on the level's bus
        uint32_t busRefi[7] = {}, busRfc[7] = {};   // (1.14.24) the part's all-bank refresh: every bus idle busRfc each busRefi, in 1/busFine device cycle (0: none)
        uint32_t busOcc[7] = {1, 1, 1, 1, 1, 1, 1};   // one data burst's time on the bus (the record's nBL x tCK), in 1/busFine device cycle
        uint32_t busFine = 1;   // (1.14.21) the calendar's time unit: busGap, busSwGap and busOcc are in 1/busFine of a device cycle, so a spacing of 2.5 cycles stays 2.5
        uint32_t channelsPerSystem = 1;  // >1 for multi-device (L6)
        // TEMP (pre-arXiv): number of independent DRAM channels that serve memory
        // requests in PARALLEL (HBM3=16, HBM2=8, DDR/LPDDR/GDDR=1). Used as the
        // server count `c` in the per-PE-MI M/D/c queuing model so high-channel
        // technologies stay unsaturated under load. A proper N-parallel-Garnet-
        // trees model is future work; this scalar is a stop-gap. 1 = no effect.
        uint32_t dramChannels = 1;
        /* 1.12.18 (HBM TSV layout): channels per stack core die
         * under the stated layout (0 = not a stacked part); places the
         * chip-slot routers on dies for the TSV die-crossing count. */
        uint32_t stackChannelsPerDie = 0;
        bool channelsFolded = false;   // (1.14.26): stacked parts fold channels into chipsPerRank
        // Shared detailed-MPI Garnet: this rank's ROI baseline, exported by the
        // plugin (snapshotRoiBaseCyc) so the PE-MI publishes shared-NoC records
        // on the ROI-RELATIVE clock -- the established floor-free cross-rank
        // axis (1.3.x rendezvous fix). Absolute per-rank cycles are NOT
        // comparable across ranks (startup skew pins the merged-replay cut and
        // overruns the rings). 0/unset = not yet baselined: publish nothing.
        volatile uint32_t mpiNocBaselined = 0;
        volatile uint64_t mpiNocRoiBase = 0;
        // 1.9.0 thread-MPI: global phase index (numPhases) at the ROI baseline.
        // Epochs are keyed ROI-RELATIVE ((numPhases - this) / E_phases) so the
        // wall-dependent PRE-ROI length (rank spawning, init) cannot shift the
        // ROI's epoch boundaries run-to-run. Pre-ROI traffic is not recorded.
        volatile uint64_t mpiNocRoiBasePhase = 0;
        // 1.12.18: every core's wall-free clock (Core::getCycles())
        // at the ROI baseline snapshot (the first ROI barrier in thread-MPI),
        // indexed by core id; host cores keep no roiBaseCycle of their own.
        uint64_t* mpiRoiBaseCyc = nullptr;
        uint32_t mpiRoiBaseCycN = 0;
        // Real datasheet AGGREGATE sustainable DRAM bandwidth (MB/s) =
        // per-channel x channels (from Ramulator getBandwidth()). The detailed
        // NoC model uses this to cap effective DRAM bandwidth at the channel
        // bottleneck via a shared M/D/c queue across all bank-MIs, so detailed
        // is an accurate DRAM ground truth (without it, num_banks independent
        // per-MI M/D/1 servers permit ~10x the real DDR4 channel BW). 0 = no
        // cap (pre-fix behavior / non-DRAM).
        uint64_t nocAggBandwidthMBs = 0;
        // 1.10.6: time to reverse the shared channel DQ bus, ns x100 (0 = off)
        uint32_t dqTurnNsX100 = 0;
        /* 1.11.11: extra cycles charged per FP-class instruction when
         * the element has NO floating-point unit (pim.pe.floating_point:
         * false). Until 1.11.10 the timing model could not see an opcode, so
         * an integer-only element ran floating-point code at full speed --
         * the config described a machine that could not execute the workload
         * and nothing said so. The decoder's class census (BblInfo::nFp) now
         * makes the emulation chargeable. 0 = charge nothing (the pre-1.11.11
         * behaviour, kept as the default so no existing run moves). */
        uint32_t fpEmulCycles = 0;
        bool     peHasFpu = true;
        // Frequency (MHz) used to convert DEVICE memory bandwidth (bytes/s) into
        // bytes/cycle for the M/D/1 + bandwidth-floor contention terms. In a
        // standalone device-scope run this equals sys.frequency (the single
        // node IS the device). In a coupled system-scope co-sim sys.frequency =
        // max(all node freqs) = the HOST clock, so converting the device's
        // bandwidth with sys.frequency leaks the host clock into the device's
        // cycle count (a faster host shrinks bytes/cycle -> longer device
        // contention waits). This field carries the DEVICE's own clock so the
        // device memory timing is clocked at the device frequency, matching the
        // standalone device-scope result. 0 => fall back to zinfo->freqMHz
        // (legacy / non-system paths where freqMHz already IS the device clock).
        uint32_t nocBandwidthFreqMHz = 0;
        /* 1.11.94:
         * HOST_MC is the TOP RUNG, index 7 -- the PE beside the host memory
         * controller reaches the DRAM through the channel the way the host does.
         * levelLatency[7] carries the host-path split (fabric + coherence +
         * controller pipeline + PHY); bridgeLatency[6] joins rung 6 to it. The
         * old -1 sentinel, read as 0xFFFFFFFF and then used as a signed index,
         * is gone: zsim refuses a placement above 7. */
        uint32_t levelLatency[8] = {};
        uint32_t indieFabric = 0, indieGridW = 0, indieGridH = 0;   // 1.11.103: the in-die fabric below the chip router (0 = the tree)
        uint32_t bridgeLatency[7] = {};
        /* (1.12.234): the tree nodes built as links (linkNode[r] = 1) and the level
         * latency the walk charges at them (no router stages). */
        uint32_t levelLinkLatency[8] = {};
        uint8_t linkNode[8192] = {};
        uint32_t linkNodeCount = 0;
        // Bridge model strings: "auto", "simple", "md1", "detailed"
        // Stored as uint32_t enum: 0=auto, 1=simple, 2=md1, 3=detailed
        uint32_t bridgeModel[7] = {};  // 0=auto (default); 1.11.94: 7 boundaries incl. system->HOST_MC

        // Distributed PE-MI fields
        uint32_t totalUnits = 128;        // total units at placement level
        uint32_t pagesPerUnit = 32;       // contiguous block (4KB-pages) per unit (device-local addressing)
        uint32_t slotRowBytes = 0;        // (1.12.256): SRAM/NVM row-interleaved element layout (0 = whole-unit blocks)
        /* 1.11.52: the DRAM ROW (page) size in bytes, so the
         * memory interface can MEASURE the row-buffer hit rate instead of
         * the energy model assuming one. 0 = unknown -> no measurement is
         * claimed and the consumer says so. */
        uint32_t dramRowBytes = 0;
        /* 1.11.91: system bytes one ACT makes resident -- the
         * per-device page x the devices that open a row together -- computed
         * by the emitter from the same rule the array energy uses. 0 = not
         * sent -> the row model claims no measurement. */
        uint32_t dramRowStrideBytes = 0;
        /* (1.12.268): the rows one DRAM bank holds (the preset organisation's row count, the one the timing replay
         * instantiates). The PE row count folds a row number onto them as the replay does. 0 = not sent: the
         * row count keeps the whole row number. */
        uint32_t dramRowsPerBank = 0;
        /* (1.14.19) the PuM command model's part facts and the run's PuM keys
         * (pim.pe.pum.*): whether the cell uses the command model, the tFAW
         * accounting mode and k, the LISA option, and the timing and energy
         * values the command scheduler prices from. 0/false until the emitter
         * sends them; the engine then stays off. */
        bool pumCommand = false, pumCell = false, pumRequireAlloc = true, pumLisa = false, pumSubarrayParallel = false;
        uint32_t pumTfawMode = 0;
        double pumTfawK = 0.22, pumAapOverheadNs = 4.0;
        double pumTckNs = 0.0, pumActPrechargeNJ = 0.0, pumArrayReadNJ = 0.0, pumArrayWriteNJ = 0.0;
        int pumNRAS = 0, pumNRP = 0, pumNRRD = 0, pumNFAW = 0;
        uint32_t pumRowBytes = 0, pumRowStrideBytes = 0, pumRowsPerBank = 0;
        uint32_t pumSubarraysPerBank = 0, pumBanksPerDevice = 0, pumReservedRows = 16;
        uint32_t hostInterleaveBytes = 4096;   // (1.12.282): memory.controller.host_interleave_bytes (pe_memory_interface.h hostTarget)
        /* (1.12.276): the memory technology's timing rules (src/main.cpp resolves them from the part record or the run's
         * YAML, pim.mc.*): the channel level is the device, so the bank-parallel controller keeps its timing there; the
         * four-activate window (tFAW) is held. *FromYaml: the run's YAML set it (else the part record). */
        bool dramChannelIsDevice = false, dramChannelIsDeviceFromYaml = false;
        bool dramActivationWindow = true, dramActivationWindowFromYaml = false;
        /* (1.14.0): the bank-parallel controller's names in the replayed standard, from the part record (bank_parallel.*:
         * bank_level, bank_group_level, column_commands and activate_commands, the lists comma-joined; init.cpp) */
        char dramBpBankLevel[32], dramBpBankGroupLevel[32], dramBpColumnCmds[256], dramBpActivateCmds[128];
        char dramTraceInfo[384] = {};       // (1.14.21): simulation.dram_trace_out: the part, organisation and timing preset for the trace's header
        char dramBurstTiming[32] = {};      // (1.14.22): the part record's network.burst_timing, the timing of one data burst (nBL; LPDDR5 nBL16)
        char dramBusAttachLevel[32] = {};   // (1.14.21): with buses, the level a CHIP / RANK / CHANNEL element owns ("" = none)
        /* (1.14.22): what one PE request costs at a chip and which timing rules the PEs and the host keep (src/main.cpp
         * memTechRules, pim.mc.*). dramChipInternalBits: the bits one column access moves between a bank and its element
         * (0 = the chip's own, device width x burst length); dramBpOwnCycle: the part record's bank_parallel.own_column_cycle,
         * "level:from,from>to,to" entries joined by ';' (empty: none); the Lift / Full / Ddr5Only flags restore the earlier
         * behaviour of each rule (pim.mc.bank_parallel.bank_column_cycle: lift, pim.mc.chip_bus_timing: full,
         * pim.mc.host_data_bus: ddr5). */
        char dramBpOwnCycle[512] = {};
        bool dramBankColCycleLift = false, dramChipBusFull = false, dramHostBusDdr5Only = false;
        uint32_t dramChipInternalBits = 0;
        uint32_t dramHostWriteQueue = 48, dramHostDrainWrites = 16, dramHostDrainReads = 16;   // (1.14.26): host/PE arbitration
        char dramTimetable[512] = {};       // (1.14.27): memory.dram.timetable: the file ("" = none), the policy (1 observe, 2 hold, 3 yield) and the start after the region's begin
        uint32_t dramTimetablePolicy = 0;
        double dramTimetableStartUs = 0.0;
        int32_t dramHostBypassLimit = -1;
        struct {
            bool on = false, host = false;   // host: pim.relay.carrier
            double clockMhz = 0, routerBytes = 0, routerDelay = 0, minIntervalNs = 0;
            uint32_t granule = 0, stateInterval = 0, stateBits = 0, bankBuffer = 0, backup = 0, rankMailbox = 0, peMailbox = 0, parallel = 0, wake = 0;
        } relay;   // (1.14.27): pim.relay
        /* (1.12.281): workload.mpi_image_data per_rank (message-passing runs): a thread-MPI rank's accesses to the program's
         * own data go to its own element's memory (GlobSimInfo::imgLo, PEMemoryInterface::addrToUnit) */
        bool mpiImageDataPerRank = false;
        /* 1.12.20: DRAM precharge power-down in the replayed controller (src/main.cpp resolves the per-technology
         * default and the cited idle timer / tXP): entry after dramPdIdleClocks memory clocks idle, exit tXP =
         * max(dramPdTxpNck, dramPdTxpNs). */
        bool dramPowerDown = false;
        uint32_t dramPdIdleClocks = 64, dramPdTxpNck = 0;
        double dramPdTxpNs = 0.0;
        bool assumeLocal = false;         // perfect data prep: device computes on its local working set
        bool chargePrep = false;          // co-sim: first touch of a line pays reorg (cross-unit) + transfer
        uint32_t hostLinkXferCycles = 0;  // per first-touch host->device link transfer (0 = internal/on-package)
        uint32_t totalMCs = 0;            // 0 = no PE-MIs (host MC mode)
        uint32_t pesPerMC = 1;            // PEs sharing each MI
        uint32_t localLatency = 10;       // default PE-MI local access latency
        double localReadHold = 0.0;       // (1.14.43): a read's bank time beyond its latency, cycles (0 = none)
        uint32_t localWriteExtra = 0;     // (1.12.90): SRAM/NVM array write time beyond a read, cycles (0 = none)
        double writeSlotCycles = 0.0;     // (1.12.114): memory.nvm_write_budget, per-interface write slot (0 = off)
        double bankServiceCycles = 0.0;   // (1.12.111): SRAM/NVM one bank's access time, cycles (0 = no bank model)
        uint64_t defaultBandwidthMBs = 0; // default M/D/1 bandwidth (0 = auto)
        uint64_t tierBandwidthMBs = 0;    // 1.11.97: the placement tier's rung bandwidth (width x clock); 0 = none

        // M:N PE-to-memory-org mapping
        uint32_t connectionMode = 0;     // 0=SHARED_IO, 1=SEPARATE_ENDPOINTS
        uint32_t localLinkLatency = 0;   // cycles for PE<->local-mem hop
        // MC placement: false = with_core (MC co-located with core/cache cluster),
        // true = standalone (MC is its own NoC endpoint, one per memory org). When
        // true, even a local PE access incurs an extra NoC hop to reach the MC.
        bool mcStandalone = false;
        uint32_t totalMemOrgs = 0;       // total mem orgs at placement level
        uint32_t totalNetworkEndpoints = 0;

        // NoC topology-aware average one-way latency (cycles)
        // = ceil(avgHops * perHop) + (flitsPerPacket - 1)  [includes serialization]
        uint32_t nocAvgOneWayLatency = 0;

        // NoC bisection bandwidth (in links) -- kept for backward compat
        uint32_t nocBisectionLinks = 1;

        // NoC physical parameters for topology-aware simple model
        uint32_t nocFlitsPerPacket = 5;    // ceil(data_msg_bits / link_width_bits)
        uint32_t nocPerHopCycles = 2;      // router_lat + link_lat
        uint32_t nocLinkWidthBits = 128;   // link width = flit size in bits
        uint32_t nocVcsPerVnet = 4;        // VCs per virtual network
        uint32_t nocAvgHopsTimes100 = 100; // avgHops x 100 (fixed-point, avoids float in shm)
        uint32_t nocNumNodes = 16;         // total network nodes

        // Topology-aware contention model parameters
        // nocTopologyClass: 0=BUS, 1=CROSSBAR, 2=MULTI_HOP (ring/mesh/torus/tree)
        uint32_t nocTopologyClass = 2;
        uint32_t nocTotalChannels = 32;     // total unidirectional channels in network
        uint32_t nocHotspotFactor100 = 100; // hotspot factor x 100 (fixed-point)

        // -- "calibrated" NoC model (noc.model: calibrated) ------------------
        // nocInjectorCalib: 1 => at startup, probe the network at zero load with
        //   the cycle-accurate injector to measure the true per-access traversal
        //   latency L0, then the simple remote path uses L0 instead of the
        //   analytical estimate. 0 => plain analytical (simple) or detailed.
        // nocCurveBaseLat: the measured L0 (cycles, one-way). 0 => not calibrated;
        //   the remote path keeps its analytical latency. Gating everything on
        //   (nocCurveBaseLat > 0) keeps simple/detailed byte-identical.
        uint32_t nocInjectorCalib = 0;
        uint32_t nocCurveBaseLat = 0;

        // nocCalQueue: 1 => "calqueue" model (Fix 1). Probes L0 exactly like
        //   calibrated (gated on nocInjectorCalib), but at runtime uses
        //   L0 + M/D/1 contention + memory remoteLat (simple's full formula with
        //   L0 replacing the hop-count networkLat). 0 => not calqueue.
        uint32_t nocCalQueue = 0;

        // -- "mlp" NoC model (noc.model: mlp, noc.mlp: M) --------------------
        // Unified analytical model: hop-count latency L + M/D/1 contention W_q +
        // memory-level parallelism. Per-access effective latency:
        //   t_eff = max( (L + W_q) / M , P*D/c )
        // where M = PE outstanding-access window (MLP). M=1 reproduces 'simple'
        // (L + W_q); large M -> bandwidth floor P*D/c. NEW model, kept SEPARATE
        // from 'simple' for A/B validation against detailed before replacing it.
        uint32_t nocMlpModel  = 0;   // 1 => use the unified hop+M/D/1+MLP model
        uint32_t nocMlpDegree = 1;   // M, the outstanding-access window (>=1)
        uint32_t nocMlpAnaDegree = 0;   // (1.14.0) the analytical overlap's M: the PE's structural window (0 = nocMlpDegree)

        // Set (via __sync) while an inline Garnet batch drain runs on a PE
        // thread (detailed mode's only accounting path). The phase clock
        // legitimately stands still during the drain; the scheduler watchdog
        // must not count those wall-clock ticks toward its fake-leave stall
        // heuristic, or it blacklists hot futex sites mid-drain and every
        // later wait pays a full leave/join (the "performance cliff").
        volatile uint32_t nocInlineDrain = 0;

        // -- "curve" NoC model (noc.model: curve) ----------------------------
        // nocCurveModel: 1 => at startup, probe the network at SEVERAL increasing
        //   injection rates (a latency-vs-load curve), store the (rate->avgLatency)
        //   points below, and at runtime estimate the offered per-node load and
        //   LINEARLY INTERPOLATE the curve for a load-dependent network latency.
        //   Unlike calibrated (zero-load only), curve keeps the memory remoteLat
        //   and captures contention via the measured curve. 0 => not curve.
        // nocCurveRates[i]/nocCurveLat[i]: the probed points (per-node injection
        //   rate -> measured round-trip-able one-way avg latency, cycles).
        // nocCurveN: number of valid points (after clamping/dropping garbage).
        enum { NOC_CURVE_MAX = 8 };
        uint32_t nocCurveModel = 0;
        uint32_t nocCurveN = 0;
        double   nocCurveRates[NOC_CURVE_MAX] = {};
        double   nocCurveLat[NOC_CURVE_MAX] = {};
        // nocCurveIsGrid: 1 if the probed topology is a grid (MESH_2D/TORUS_2D),
        //   0 for non-grid (H_TREE/RING/BUS/FAT_TREE/CROSSBAR/CUSTOM). Set at
        //   probe time (init.cpp). Curve fix-1: on non-grid the synthetic probe
        //   traffic already traverses to the memory-org node, so adding the
        //   destination memory remoteLat on top double-counts the memory path
        //   (inflates DRAM/H-tree). Drop remoteLat for non-grid; keep it for
        //   grid (where detailed > analytical and the memory term helps).
        uint32_t nocCurveIsGrid = 1;
        /* 1.11.98: 1 = the device's DRAM requests are replayed
         * through Ramulator2 per epoch and the interfaces price the previous
         * epoch's measured service latency (see dram_epoch_replay.h). */
        uint32_t dramEpochReplay = 0;

        // Flattened mapping (shared-memory safe, no pointers)
        // peMemMapOffsets[pe] = start index in peMemMapData for PE pe
        // peMemMapOffsets[pe+1] - peMemMapOffsets[pe] = count of mem orgs for PE pe
        uint32_t peMemMapOffsets[MAX_THREADS + 1] = {};
        uint32_t peMemMapData[4096] = {};
        uint32_t peMemMapSize = 0;  // number of PEs in the map
    } hierarchy;

    // PCIe/CXL/NVLink host-device interconnect timing model
    struct {
        bool enabled = false;
        uint32_t baseLatencyCycles = 0;
        double bytesPerCycle = 0.0;
        uint32_t model = 0;              // 0=SIMPLE (includes M/D/1 queuing)
        uint32_t headerBytes = 20;       // protocol overhead per transaction
        uint32_t coherenceExtraCycles = 0; // average extra coherence latency
        // M/D/1 contention state (phase-based smoothing)
        volatile uint32_t curPhaseAccesses = 0;
        double smoothedPhaseRate = 0.0;
        volatile uint64_t lastPhase = 0;
        lock_t updateLock;
    } pcie;

    // Host<->device TWO-LAYER BRIDGE (1.7.1). Supersedes the flat pcie charge
    // in system-scope co-sim: phy layer = wire + command-interface/MC pipeline
    // latency (for HBM the low-clocked CA bus + pseudo-channel arbitration + MC
    // queueing -- NOT a SerDes/PHY); protocol layer = per-transaction overhead.
    // Deterministic charge (no phase M/D/1) so boundary costs reproduce exactly.
    struct {
        bool enabled = false;
        uint32_t phyLatencyCycles = 0;        // wire + command-interface/MC pipeline
        uint32_t protocolOverheadCycles = 0;  // per-transaction protocol handshake
        double   bytesPerCycle = 0.0;         // AGGREGATE bandwidth (per-ch x channels)
        uint32_t channels = 1;
        uint32_t uncachedCycles = 0;          // pure serialized cross-bridge access
        /* (serial links calibrated): the host-device link's framing per
         * transaction and its ASPM L1 timers (0 = the link class has no ASPM L1:
         * a DRAM channel, a UCIe link) */
        uint32_t headerBytes = 0;
        uint32_t l1EntryCycles = 0;           // idle time after which the link is in L1
        uint32_t l1ExitCycles = 0;            // charged to a transfer that finds it in L1
    } bridge;

    // Case-1 COHERENCE flush accounting (1.7.2, HANDOFF ISSUE 3). In a unified
    // address space the PEs dereference host pointers, so at roi_begin (offload
    // start) the host must write back dirty INPUT lines (so the device sees
    // current data) and invalidate OUTPUT lines (so the host re-reads device
    // results). Analytic upper-bound charge on the HOST core before the device
    // clock starts: cycles = measuredDeltaBytes/writebackBytesPerCycle +
    // flushFixed (1.11.59, audit F021: this said footprintBytes, the config
    // override 1.11.40 replaced with a measurement and init.cpp now refuses;
    // 1.11.62: it then said measuredSliceBytes, and the slices are
    // gone -- the numerator is now the DELTA this arrival's own walk measured,
    // i.e. what has been dirtied since the previous walk, and flushFixed is
    // charged per arriving rank because each core runs its own flush).
    // mode: 0 = unified (Case 1, flush) ; 1 = separate (Case 2, cache bypass, no
    // flush). NO_OFFLOAD baselines never enter the co-sim ROI block, so they are
    // never charged (self-zeroing).
    struct {
        bool enabled = false;
        uint32_t mode = 0;                    // 0=unified(flush), 1=separate(bypass)
        /* 1.11.40: the flush footprint is MEASURED at roi_begin by
         * walking the host caches' MESI state for lines in M -- the bytes a
         * writeback would actually move.
         *
         * What it replaces: a fixed 16 MiB config default that never looked at
         * the workload. On the reference co-sim cell that constant consumed
         * 1748027 of the host's 1758987 simulated cycles -- 99.4% of the host
         * timeline -- for a kernel of 4096 elements. It is also 56.9x the whole
         * host cache hierarchy (32 KB L1D + 256 KB L2), so it was not merely
         * unmeasured but physically impossible: a flush writes back dirty lines
         * FROM cache and cannot exceed what the cache holds.
         *
         * 1.11.59: the `footprintBytes` field that carried the
         * old override is GONE. It was written once from the config and read
         * only by the panic that refuses a non-zero value, but it sat in the
         * global state beside the real measurement, was printed at startup as
         * "footprint=0 B" as though a configured footprint governed the
         * flush, and gave a reader a second, always-zero candidate for the
         * quantity in the formula above. The key is still consumed and still
         * refused (init.cpp); nothing keeps its value afterwards. */
        /* 1.11.40: what the caches held. 1.11.57: DIAGNOSTIC
         * ONLY -- no stat exports it and no consumer reads it, and it used to
         * be written TWICE per flush from two independent measurements, so
         * even as a diagnostic it only ever held the second one.
         * 1.11.62: the epoch and its slices are gone. Every rank's
         * arrival WALKS the caches itself and charges the delta that walk
         * finds, so this field is written once per WALK and holds the
         * CUMULATIVE distinct-dirty bytes measured so far -- the sum of every
         * walk's delta, which is the same running total that lands in
         * xing.flushBytes. Anyone promoting it to a stat must say it is a
         * cumulative measurement, not a per-walk charge. */
        volatile uint64_t footprintMeasured = 0;
        double   writebackBytesPerCycle = 0.0;// host cache writeback BW @ ref clock
        uint32_t flushFixedCycles = 0;        // fixed flush/wbinvd latency
        // Stats (accumulated at each charged roi_begin flush)
        volatile uint64_t flushCount = 0;
        volatile uint64_t flushCyclesCharged = 0;
    } coherence;
    bool pagePlacementStandalone = false;   // (1.12.165): system.page_placement: standalone

    /* 1.11.7: host<->device crossing counters. The QEMU plugin is the
     * only layer that sees each crossing WITH its byte size, so it counts
     * them here; ProxyStats in init.cpp export them to zsim.out; the power
     * path prices them inside the McPAT fork (per-link-type table). Every
     * crossing type flows through the same counters -- launch/ack packets,
     * coherence-flush footprint, explicit DMA payloads -- so zero traffic
     * of a kind simply contributes zero (no residency assumption). */
    struct {
        volatile uint64_t h2dBytes = 0;    // host->device payload bytes
        volatile uint64_t d2hBytes = 0;    // device->host payload bytes
        volatile uint64_t count = 0;       // discrete crossings (all types)
        volatile uint64_t flushBytes = 0;  // coherence-flush footprint bytes
        volatile uint64_t flushMcLines = 0;   // 1.12.18 (bug 7): of those, the line writebacks sent to the host memory controllers
        volatile uint64_t l1Exits = 0;        // (serial links calibrated): transfers that found the link in L1
        volatile uint64_t l0IdleNs = 0;       // idle time the link spent in L0 before entering L1 (the entry timer), ns
    } xing;

    /* 1.11.8: per-object ACTIVE-PHASE marking for power-gating
     * residency. Each object touches its tracker on its own event path
     * (cores at BBL retire, shared caches at access, NoC at injection,
     * MCs at request); idle residency = 1 - activePhases/numPhases at
     * dump. One compare+branch per event; CAS keeps shared trackers
     * race-safe (a lost race undercounts one phase, negligible). */
    struct {
        PhaseActivity anyCore;   // any core active -> all-idle overlap derives
        PhaseActivity sharedCache;
        PhaseActivity noc;
        PhaseActivity hostMC;
        PhaseActivity hostUnion;   // 1.11.106: any core retiring OR a host-MC access -- the host gating domain as ONE piece
        /* 1.11.57 (latent F024): the "[64]" and the words "per-channel"
         * promise a resolution nothing produces. Only devMC[0] is ever
         * touched (RamulatorMemory::access and the PE memory interface) and
         * only devMC[0] is ever exported (init.cpp's pgDevMCActivePhases);
         * the other 63 entries are inert storage, and the PE-MI states
         * honestly at its own touch site that it aggregates all channels
         * into one. The array is left at its declared size rather than cut to
         * [1] because zinfo's layout feeds the contention sim's
         * address-ordered tie-breaking (see core.h) and no reported number
         * depends on the extra slots; what is corrected is the claim. A real
         * per-channel view needs a channel index at the touch site, which
         * neither caller has. */
        PhaseActivity devMC[64];  // ONLY [0] is written or read; see above
        /* 1.11.18: ROI baselines. The residency is a
         * FRACTION of the priced window, and every activity counter it is
         * weighed against is ROI-relative -- these snapshots (taken at
         * roi_begin, with the phase index) make the numerator and its
         * denominator the same window. All zero without an ROI, which
         * reproduces the whole-run behavior exactly. */
        /* 1.11.40: cycle-resolved companions to the two
         * device-side trackers above, carrying the event CYCLE instead of the
         * phase index.
         *
         * 1.11.54 corrects two claims that were made here:
         * (1) "Instrumented at the SAME sites ... one event stream". Not
         *     quite: the PE memory interface records both views on the same
         *     line, but RamulatorMemory::access touches devMC/hostMC WITHOUT
         *     a matching gap event (ramulator_mem_ctrl.cpp). Today nothing
         *     diverges, because a device path reaches the PE-MI rather than a
         *     RamulatorMemory with setPGDevice(true) -- so this is a trap
         *     rather than a live error, and it becomes live the moment a
         *     device topology terminates at the grand MC.
         *     (1.12.147): RamulatorMemory is removed and a
         *     router device of type Ramulator is refused, so no controller
         *     touches devMC without the PE-MI's gap event; the trap is gone.
         * (2) "Nothing reads these back into the model". FALSE since 1.11.51:
         *     gapPowerDownResidency() reads the devMC histogram to weight
         *     DRAM background power. These are load-bearing now, which is
         *     exactly why (1) matters.
         *
         * They were introduced to decide whether a cycle-resolved
         * residency model can report anything, before one is written.
         * Scope is deliberate: noc and devMC are the components the device-side
         * gating model targets. anyCore is a different gating domain (core
         * clock gating) and is not instrumented here. */
        GapHist nocGaps;
        GapHist devMCGaps;
        uint64_t roiPhase = 0;
        uint64_t roiAnyCore = 0, roiSharedCache = 0, roiNoc = 0;
        uint64_t roiHostMC = 0, roiDevMC0 = 0;
        uint64_t roiHostUnion = 0;   // 1.11.106
        /* 1.12.3 (co-sim MPI): the priced window CLOSES at the
         * last rank's closing-barrier marker, where the device kernel ends.
         * The post-kernel collective tail (closing barrier, reduce, finalize)
         * is outside it. markKernelClose() snapshots the phase index and the
         * active-phase counters at that instant; once taken, the exported pg
         * stats read the snapshot, so numerator and denominator stay one
         * window. Never taken outside co-sim MPI with offload: every other
         * run reproduces the 1.11.18 whole-window values exactly. */
        volatile bool kernelClosed = false;
        uint64_t closePhase = 0;
        uint64_t closeAnyCore = 0, closeSharedCache = 0, closeNoc = 0;
        uint64_t closeHostMC = 0, closeDevMC0 = 0, closeHostUnion = 0;
        inline void markKernelClose(uint64_t phase) {
            closePhase       = phase;
            closeAnyCore     = anyCore.activePhases;
            closeSharedCache = sharedCache.activePhases;
            closeNoc         = noc.activePhases;
            closeHostMC      = hostMC.activePhases;
            closeHostUnion   = hostUnion.activePhases;
            closeDevMC0      = devMC[0].activePhases;
            kernelClosed     = true;
        }
        /* 1.11.40 (E17): the gap histograms arm HERE, not at the call sites --
         * there are four of them and a measurement that silently misses one
         * would report a window it did not measure. Same instant, same window
         * as the residency counters it exists to inform. */
        inline void markRoi(uint64_t phase, uint64_t cycle) {
            nocGaps.arm(cycle);
            devMCGaps.arm(cycle);
            roiPhase = phase;
            roiAnyCore     = anyCore.activePhases;
            roiSharedCache = sharedCache.activePhases;
            roiNoc         = noc.activePhases;
            roiHostMC      = hostMC.activePhases;
            roiHostUnion   = hostUnion.activePhases;   // 1.11.106
            roiDevMC0      = devMC[0].activePhases;
        }
    } pgres;

    /* 1.12.18 (run time = elapsed wall clock): a
     * run's time is the ROI's elapsed time on the GLOBAL clock, not the max
     * over cores of their own (busy) cycle counts. A PE whose thread blocks
     * (an OpenMP thread waiting at a barrier or a lock) stops advancing its
     * own clock while the phase clock runs on with the other cores, so the
     * busy max under-states the ROI whenever shared-memory threads block.
     * Stamps are on the phase clock the DRAM replay already stamps on
     * (numPhases x phaseLength + the stamping core's offset in its phase;
     * each core advances phaseLength of its own cycles per phase).
     *   source 1: roi_begin..roi_end stamps (serial, OpenMP, co-sim OpenMP)
     *   source 2: thread-MPI. Ranks on device PEs run on per-core
     *             ROI-relative clocks (frozen-clock waits; the phase clock
     *             runs on wall-coupled parks there): the max over ranks of
     *             the ROI-relative end at the cut (co-sim: the closing-barrier
     *             markers). Ranks on the host cores (a no-offload baseline):
     *             the phase clock from the first ROI barrier to the last
     *             rank's arrival at the closing barrier, the axis their DRAM
     *             records are stamped on.
     * One owner: the plugin sets it, the stats export it (roiWallCycles,
     * roiWallSource), the DRAM replay closes its window at its end. */
    struct {
        volatile uint32_t source = 0;   // 0 = no ROI seen
        volatile bool ended = false;
        uint64_t beginStamp = 0, endStamp = 0;   // source 1, phase-clock cycles
        uint64_t mpiEnd = 0;                     // source 2 and 3, ROI-relative cycles
        uint32_t mpiEndFreqMHz = 0;              // 1.12.18: the clock mpiEnd is counted in (the rank cores'); 0 = the device's
        uint64_t balance = 0;                    // (1.12.189): cycles the DRAM balance no barrier applied added to mpiEnd
        uint64_t given = 0;                      // (1.14.42): cycles the closed-loop replay gave back: mpiEnd lies this far before the cores' recorded end
        uint64_t cycles() const {
            if (!ended) return 0;
            if (source == 2 || source == 3) return mpiEnd;   // 1.12.18: 3 = single-process cut
            return (endStamp > beginStamp) ? endStamp - beginStamp : 0;
        }
    } roiWall;

    // Kernel LAUNCH cost tree (1.7.3, HANDOFF ISSUE 2). The host launches a
    // device kernel at the offload doorbell (co-sim roi_begin / WORK_BEGIN).
    // Real launch overhead = a user-mode doorbell write + cmd-packet formation
    // (NO syscall) + a HIP/CUDA-runtime dispatch software cost + a small cmd
    // packet crossing the bridge + a small ack packet returning. Charged on the
    // HOST core BEFORE the device migration, so it lands on the host inside the
    // task-region window. Deterministic (fixed cycle counts + deterministic
    // bridge crossings) so the boundary cost reproduces exactly.
    //   total = doorbellCycles + dispatchCycles
    //           + getBridgeLatency(cmdBytes) + getBridgeLatency(ackBytes)
    // Real GPU kernel-launch latency is famously ~5-20us (driver + dispatch);
    // the decomposed defaults (~300ns doorbell + ~5us dispatch + ~tens of ns of
    // bridge) sit at the low end of that band. NO_OFFLOAD baselines never enter
    // the co-sim offload block, so they are never charged (self-zeroing).
    struct {
        bool enabled = false;
        uint32_t doorbellCycles = 0;   // doorbell write + cmd-packet formation (user-mode, no syscall)
        uint32_t dispatchCycles = 0;   // HIP/CUDA-launch-analog runtime dispatch software cost
        uint32_t cmdBytes = 64;        // cmd packet size (host->device, crosses bridge)
        uint32_t ackBytes = 64;        // ack packet size (device->host, crosses bridge)
        // Stats (accumulated at each charged offload doorbell)
        volatile uint64_t launchCount = 0;
        volatile uint64_t launchCyclesCharged = 0;
    } launch;

    // The PE device's replayable page faults (OS mode, system.devices[].faults: replay; QEMU patch 0013).
    // A fault's record and interrupt reach the host after reportCycles, a replay reaches the PE after
    // replayCycles; -1 = from the bridge model (qemu_zsim_plugin.cpp, sysPeReportCycles / sysPeReplayCycles).
    // Absent (pin mode): replay false, nothing read.
    struct {
        bool replay = false;
        int64_t reportCycles = -1;
        int64_t replayCycles = -1;
    } peFault;

    // Multi-host/multi-device node map
    struct {
        uint32_t numNodes = 0;
        struct NodeInfo {
            char name[64] = {};
            uint32_t role = 0;        // 0=host, 1=device
            uint32_t coreStart = 0;
            uint32_t coreEnd = 0;
            uint32_t freqMHz = 0;
            uint32_t networkNodeId = 0;
            uint64_t addrStart = 0;
            uint64_t addrEnd = 0;
        } nodes[16];
    } nodeMap;

    // System-level network (inter-node, for multi-host/device)
    struct {
        bool enabled = false;
        uint32_t numNodes = 0;
        uint32_t model = 0;          // 0=SIMPLE (includes M/D/1), 2=DETAILED
        uint32_t linkWidthBits = 512; // link width for serialization computation
        // Pre-computed inter-node latency matrix (in reference cycles)
        uint32_t linkLatency[256] = {};  // up to 16x16
        // Core-to-node mapping (which system network node is this core at)
        uint32_t coreToNode[2048] = {};
    } systemNetwork;

    // MPI timing statistics (unified in-process MPI)
    struct {
        volatile uint64_t messages = 0;
        volatile uint64_t totalLatency = 0;
        volatile uint64_t barrierCount = 0;
    } mpiStats;

    // Per-thread MPI parameter block addresses (registered via magic op)
    uint64_t mpiParamsAddr[MAX_THREADS] = {};
    /* (1.13.2): the message-passing endpoints of pimid_mpi.cpp's thread mode (its one-copy transport): one region
     * [mpiPlaceLo, mpiPlaceHi) of mpiPlaceSlice bytes per rank, slice r rank r's (the message headers the other ranks
     * write to it, its FIN lines). A line of slice r is in the memory of the PE that runs rank r: mpiPlaceCovLo[r] and
     * mpiPlaceCovN[r] are that PE's coverage (0: not placed; a host rank's endpoint is host memory). The emulation
     * transport's registered ranges (1.12.17, op 2060) are retired with that transport. */
    static const uint32_t kMaxMpiPlaceRanks = 1024;
    volatile uint64_t mpiPlaceLo = 0, mpiPlaceHi = 0, mpiPlaceSlice = 0;
    uint32_t mpiPlaceCovLo[kMaxMpiPlaceRanks] = {};
    volatile uint32_t mpiPlaceCovN[kMaxMpiPlaceRanks] = {};
    /* (1.13.2): the device's PE memory interfaces (PEMemoryInterface*), in their order: a cache-based element's home
     * interface is (element / PEs per interface) mod their number (HomeRoutedMemory, init.cpp) */
    void** peMiList = nullptr;
    uint32_t peMiN = 0;

    /* 1.12.17: guest thread stacks [stackLo, stackHi), registered by the plugin
     * (thread stacks at clone, the main stack at roi_begin). (1.14):
     * stackOwner (= MI id + 1; 0 = not owned by a PE, -1 = being claimed) and
     * stackCovLo/stackCovN are set by the plugin from the PE of the thread that
     * runs on the stack; accesses by other threads never decide the owner.
     * addrToUnit maps the stack's pages into that coverage, so a PE's stack is
     * in its own memory. */
    static const uint32_t kMaxStackRanges = MAX_THREADS;   // one per simulated thread (1024 through 1.14.26)
    uint64_t stackLo[kMaxStackRanges] = {};
    uint64_t stackHi[kMaxStackRanges] = {};
    uint64_t stackSp[kMaxStackRanges] = {};
    uint32_t stackCovLo[kMaxStackRanges] = {};
    uint32_t stackCovN[kMaxStackRanges] = {};
    volatile int32_t stackOwner[kMaxStackRanges] = {};
    /* (1.13.2): the top of a stack's frames, for the PE's own stack (its span, and pim.pe.stack in the scratchpad): a
     * thread's initial stack pointer, above which glibc keeps the thread's TLS block and control block, which are not
     * stack (a rank's thread-local data stays in its memory); 0: the range's end (the main stack, registered at its
     * roi_begin with main's frames above that stack pointer) */
    uint64_t stackTop[kMaxStackRanges] = {};
    volatile uint32_t stackRanges = 0;
    volatile uint64_t stackMin = ~0ull, stackMax = 0;

    /* (1.12.281): workload.mpi_image_data per_rank, with more than one thread-MPI rank. The program's own data: every loaded
     * ELF object's PT_LOAD segments (code, read-only data, data, bss), sorted and disjoint, read from /proc/self/maps at
     * the first roi_begin; and the argument area [imgArgLo, imgArgHi): the main stack from the main thread's stack pointer
     * at its roi_begin to the stack's top (argv, envp, auxv, their strings, the start-up frames), whose owner (stack
     * imgArgStack) keeps the stack rule. A PE access inside either is placed in the accessing element's own memory, at its
     * offset in the range, as each process of a multi-process program holds its own copy. */
    static const uint32_t kMaxImageRanges = 512;
    uint64_t imgLo[kMaxImageRanges] = {};
    uint64_t imgHi[kMaxImageRanges] = {};
    volatile uint32_t imgRanges = 0;
    volatile uint64_t imgMin = ~0ull, imgMax = 0;
    volatile uint64_t imgArgLo = 0, imgArgHi = 0;
    volatile int32_t imgArgStack = -1;

    /* System mode (os: linux): the guest's physical memory, two NUMA nodes laid out by the guest runner (QEMU's pc
     * machine, max-ram-below-4g = node0Low) and given to zsim as sys.guestMemory; absent (on = false) in every user-mode
     * run. Node 0 is the host's memory and holds the guest CPUs: [0, node0Low) and, when the node is larger than its part
     * below 4 GiB, [4 GiB, 4 GiB + node0Size - node0Low). Node 1 is the device's memory, without CPUs:
     * [node1Base, node1Base + node1Size). The guest kernel places pages on either node (first touch, mbind, numactl); a
     * host access is priced by the node its guest-physical address lands in (guestNodeOf):
     *  - shared (the device is the host's memory: no system.memories[] entry): both nodes are the one device array behind
     *    the host's memory controller. Node 0 is the host's share of every unit, its lowest hostPagesPerUnit pages, laid
     *    out by the host's interleave (PEMemoryInterface::hostTarget); node 1 is the rest, by the device's address map:
     *    frame f of the node is page hostPagesPerUnit + f mod node1PagesPerUnit of unit f / node1PagesPerUnit.
     *  - decoupled (a system.memories[] entry is the host's memory): node 0 is that memory; node 1 is the whole device
     *    (hostPagesPerUnit 0), reached over the host-device link (devicePathCycles) on the device's own controller.
     * The counters count the host's memory requests by node (reads, writes, read latency in host cycles) and the
     * requests at no address of either node (firmware ROM and the rest of the hole below 4 GiB; they go to node 0's
     * controller). Every fetch the core makes, a wrong-path one included, is at a guest-physical address. */
    struct GuestMemory {
        bool on = false;
        bool shared = true;
        uint64_t node0Low = 0, node0Size = 0;
        uint64_t node1Base = 0, node1Size = 0;
        uint32_t hostPagesPerUnit = 0, node1PagesPerUnit = 0;
        uint32_t devicePathCycles = 0;   // decoupled: the host's path to node 1 (host path + the link's load/store latency), host cycles
        volatile uint64_t rd[2] = {}, wr[2] = {}, rdLat[2] = {};
        volatile uint64_t outside = 0;
    } guestMem;
};


//Process-wide global variables, defined in zsim.cpp
extern Core* cores[MAX_THREADS]; //tid->core array
extern uint32_t procIdx;
extern uint32_t lineBits; //process-local for performance, but logically global
extern uint64_t procMask;
extern bool dqDataReadable;   // line addresses are this process's guest addresses (dq_data_stats.h)

extern GlobSimInfo* zinfo;

/* (1.12.277) PER-CLOCK-DOMAIN PHASES. Every core advances a phase's worth of its own cycles per phase. With one clock that
 * is phaseLength everywhere, and a phase covers the same time on every core. In an offload co-simulation whose device
 * elements run on another clock than the host cores (sys.frequency, the global clock), phaseLength device cycles last
 * f_host / f_dev times as long as phaseLength host cycles, so each phase took the device that much further in time
 * than the host: a host program ran f_dev / f_host as fast as the device kernel beside it, and its requests reached
 * the shared DRAM that much farther apart. The device elements now advance phaseLengthDev = phaseLength x f_dev / f_host
 * of their own cycles per phase (init.cpp), so a phase is one stretch of time on both sides. (1.12.283): a faster device
 * too (phaseLengthDev > phaseLength); the global clock is the host's (init.cpp sets freqMHz to it when sys.frequency is
 * a faster device's), and the device's grid covers every device element model that runs in a co-simulation (the ALU
 * and the Null elements, Core::pimidDeviceGrid). The device's axis is its
 * elements' own clock: their records' stamps, the consistent cut and the shared DRAM replay (on the device clock in an
 * offload run); the replay's and the device network's epochs keep their length in device cycles (the phase length x
 * their phases), as in a device run. A host stamp, and a host core's clock in the cut, join that axis scaled by
 * f_dev / f_host (pimidHostToDev; (1.14.0): the ratio itself, no longer phaseLengthDev / phaseLength), exact at every
 * phase boundary; a device element's per-phase rates divide by phaseLengthDev. Every run with one clock keeps phaseLengthDev 0: every helper below is then the identity and
 * every result is unchanged. */
static inline uint32_t pimidPlDev() { return zinfo->phaseLengthDev ? zinfo->phaseLengthDev : zinfo->phaseLength; }
/* (1.14.0): the device's phase boundaries carry the clocks' ratio exactly. Device phase k ends at
 * E(k) = floor(k x phaseLength x f_dev / f_host) device cycles (pimidDevEnd), so each phase is phaseLengthDev or one
 * cycle off it (phaseLengthDev rounds the ratio and stays the device's nominal phase: its per-phase rates divide by
 * it) and the device's phases never drift in time from the host's. A host stamp c joins the device's axis as
 * floor(c x f_dev / f_host), E(k) at every boundary, and a device stamp the host's as floor(c x f_host / f_dev). With
 * an exact pair (phaseLength x f_dev / f_host whole: E(k) = k x phaseLengthDev) every helper is the earlier one, bit
 * for bit; earlier, an inexact pair's device phases were the rounded length throughout and drifted from the host's. */
static inline bool pimidClkScaled() { return zinfo->clkNum != zinfo->clkDen; }
static inline uint64_t pimidHostToDev(uint64_t c) {
    if (!pimidClkScaled()) return c;
    return (uint64_t)((unsigned __int128)c * zinfo->clkNum / zinfo->clkDen);
}
static inline uint64_t pimidDevToHost(uint64_t c) {
    if (!pimidClkScaled()) return c;
    return (uint64_t)((unsigned __int128)c * zinfo->clkDen / zinfo->clkNum);
}
/* (1.14.0): the device phase's mean length, phaseLength x f_dev / f_host (phaseLengthDev when whole): a per-phase rate's
 * divisor */
static inline double pimidPlDevMean() {
    return pimidClkScaled() ? (double)((uint64_t)zinfo->phaseLength * zinfo->clkNum) / (double)zinfo->clkDen : (double)pimidPlDev();
}
/* (1.14.0): E(k), the end of device phase k-1 and the start of phase k on the device's grid (k x phaseLength with one
 * clock) */
static inline uint64_t pimidDevEnd(uint64_t k) { return pimidHostToDev(k * (uint64_t)zinfo->phaseLength); }
/* (1.14.0): the device phase that holds device cycle c, the k with E(k) <= c < E(k+1) */
static inline uint64_t pimidDevPhaseOf(uint64_t c) {
    if (!pimidClkScaled()) { const uint64_t pl = pimidPlDev() ? pimidPlDev() : 1; return c / pl; }
    const unsigned __int128 q = (unsigned __int128)zinfo->phaseLength * zinfo->clkNum;
    return (uint64_t)((((unsigned __int128)c + 1) * zinfo->clkDen + q - 1) / q - 1);
}
/* (1.14.0): the first device phase boundary at or after device cycle c, the smallest k with E(k) >= c (c may exceed 64
 * bits: a timeout's deadline) */
static inline unsigned __int128 pimidDevPhaseCeil(unsigned __int128 c) {
    if (!pimidClkScaled()) { const uint64_t pl = pimidPlDev() ? pimidPlDev() : 1; return (c + pl - 1) / pl; }
    const unsigned __int128 q = (unsigned __int128)zinfo->phaseLength * zinfo->clkNum;
    return (c * zinfo->clkDen + q - 1) / q;
}
/* (1.14.0): device cycle c's offset in its phase, and c moved one device phase on (by the length of the phase that holds
 * it: a boundary goes to the next boundary) */
static inline uint64_t pimidDevPhaseCycles(uint64_t c) {
    if (!pimidClkScaled()) { const uint64_t pl = pimidPlDev() ? pimidPlDev() : 1; return c % pl; }
    return c - pimidDevEnd(pimidDevPhaseOf(c));
}
static inline uint64_t pimidDevNext(uint64_t c) {
    if (!pimidClkScaled()) return c + pimidPlDev();
    const uint64_t k = pimidDevPhaseOf(c);
    return c + (pimidDevEnd(k + 1) - pimidDevEnd(k));
}
/* System mode: the guest NUMA node of guest-physical byte address a (GlobSimInfo::guestMem): 0 or 1, with the byte's
 * offset in the node's memory in *off (node 0's part above 4 GiB follows its part below); -1 outside both nodes (the
 * hole below 4 GiB, firmware ROM, beyond the last node). Only meaningful when guestMem.on. */
static inline int guestNodeOf(uint64_t a, uint64_t* off) {
    const auto& g = zinfo->guestMem;
    if (a >= g.node1Base && a - g.node1Base < g.node1Size) { if (off) *off = a - g.node1Base; return 1; }
    if (a < g.node0Low) { if (off) *off = a; return 0; }
    const uint64_t hi = 1ull << 32;
    if (a >= hi && a - hi < g.node0Size - g.node0Low) { if (off) *off = g.node0Low + (a - hi); return 0; }
    return -1;
}

/* (1.12.283): the phase clock on the device's grid (globPhaseCycles is phases x phaseLength: (1.14.0) E(phases)) */
static inline uint64_t pimidDevGlob() { return pimidHostToDev(zinfo->globPhaseCycles); }
/* (1.12.283): the device's epoch unit (the DRAM replay's and the device network's epochs, and the network's phase-grid
 * stamps): phaseLength device cycles, as in a device run, but never less than the device's phase -- the folds run at
 * the phase barriers, so an epoch shorter than a phase (a faster device's) was folded with the next ones and a read two
 * epochs back found it unfolded.
 * (1.14.27) simulation.cosim_epoch: phase takes the device's phase itself. On a slow device phaseLength device cycles are many host phases
 * (350 MHz under a 4 GHz host: 28.6 us, 11 phases): the host's accesses were priced from epochs up to 57 us old and the memory's clock moved once in 11 phases. */
static inline uint32_t pimidEpochPl() {
    static const bool byPhase = []() { const char* v = getenv("PIMID_COSIM_EPOCH"); return !(v && v[0] == 'c'); }();   // phase is the default
    /* (1.14.0): a faster device's longest phase, the ratio rounded up (phaseLengthDev may round it down) */
    const uint32_t d = pimidClkScaled()
        ? (uint32_t)(((uint64_t)zinfo->phaseLength * zinfo->clkNum + zinfo->clkDen - 1) / zinfo->clkDen) : pimidPlDev();
    if (byPhase && d) return d;
    return d > zinfo->phaseLength ? d : zinfo->phaseLength;
}

//Process-wide functions, defined in zsim.cpp
uint32_t getCid(uint32_t tid);
uint32_t TakeBarrier(uint32_t tid, uint32_t cid);
void SimEnd(); //only call point out of zsim.cpp should be watchdog threads


/* (1.12.287): a core of a DEVICE node of the co-simulation's node map (sys.nodeMap: role != 0), whatever its core model;
 * false without a node map (device scope, host-only runs). Returns the node's first core in *first when given. */
static inline bool pimidDeviceNodeCore(uint32_t cid, uint32_t* first = nullptr) {
    if (!zinfo) return false;
    for (uint32_t n = 0; n < zinfo->nodeMap.numNodes && n < 16; n++)
        if (zinfo->nodeMap.nodes[n].role != 0 && cid >= zinfo->nodeMap.nodes[n].coreStart && cid < zinfo->nodeMap.nodes[n].coreEnd) {
            if (first) *first = zinfo->nodeMap.nodes[n].coreStart;
            return true;
        }
    return false;
}

#endif  // ZSIM_H_

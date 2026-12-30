/**
 * QEMU TCG Plugin for ZSim In-Process Simulation
 *
 * Replaces zsim.cpp's Pin-based instrumentation with QEMU user-mode
 * emulation callbacks. Drives the full ZSim core/cache/memory hierarchy.
 *
 * This plugin is loaded by QEMU via:
 *   qemu-x86_64 -plugin libzsim_qemu.so,shmid=N,cfg=<path>,out=<dir> -- workload
 *
 * Architecture:
 *   - qemu_plugin_install() attaches shared memory, calls SimInit()
 *   - tb_trans_cb() creates BblInfo per translation block
 *   - mem_cb() calls Core::load/store via function pointers
 *   - insn_exec_cb() calls Core::bbl, triggers phase barriers
 *   - vcpu_init_cb() registers threads with scheduler
 *   - atexit_cb() calls SimEnd() and dumps stats
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "common/debug_checks.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <algorithm>
#include <sys/syscall.h>
#include <sys/mman.h>   // (1.12.107): MFD_CLOEXEC
#include <fcntl.h>      // (1.12.107): O_ACCMODE, O_CLOEXEC
#include <errno.h>
#include <linux/futex.h>   // (1.12.172): FUTEX_WAKE
#include <climits>
#include <dlfcn.h>     // (1.12.157): dlsym of QEMU's pid_g2h (patch 0003)
#include <sys/stat.h>   // (1.12.157): struct stat / statx answers given fixed host-identity fields
#include <dirent.h>    // (1.12.285): DT_UNKNOWN, IFTODT
#include <map>
#include <atomic>
#include <unordered_map>
#include <map>   // 1.11.97: barrier-generation table
#include <mutex>
#include <deque>
#include <set>
#include <elf.h>      // 1.12.18: libgomp .dynsym (PIM runtime primitives)
#include <string>
#include <vector>
#include <thread>   // the OS-mode stall watchdog (sysWatchdogStart)
#include <chrono>

/* QEMU plugin API (C interface) */
extern "C" {
#include "qemu/qemu-plugin.h"
QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
}

/* ZSim headers (compiled with ZSIM_USE_QEMU, no Pin dependency) */
#include "alu_core.h"
#include "null_core.h"
#include "constants.h"
#include "contention_sim.h"
#include "core.h"
#include "decoder_simple.h"
#include "event_queue.h"
#include "galloc.h"
#include "garnet_network.h"
#include "hierarchy_util.h"
#include "init.h"
#include "log.h"
#include "pad.h"
#include "pimid_noc_shm.h"
#include "process_tree.h"
#include "profile_stats.h"
#include "scheduler.h"
#include "stats.h"
#include "cache.h"   // 1.11.40 (N7): zsimAllCaches; 1.11.57 (D001-D003): flushDirtyLines
#include "zsim.h"
#include "store_skip.h"
#include "mem_ctrls.h"
#include "dram_epoch_replay.h"   // 1.11.98
#include "one_line.h"
#include "pum_model.h"           // (1.14.19): the PuM command model
#include "pe_memory_interface.h"  // 1.12.18: singleProcCut / cutRoiRel
#include "mem_ctrls.h"           // 1.12.18 (bug 7): SimpleMemory::flushWriteback
#include "ooo_core.h"     // CtrlFlowKind codes for the branch/indirect feed
#include "filter_cache.h"   // the region's start (simulation.roi_start): functional warming, the filter's settle
#include "x86_decoder.h"  // minimal x86-64 decoder -> DynUops for the real OOO path
#include "riscv_decoder.h"   // (1.14.14) rv64 decoder -> the same DynUops and class census
#include "aarch64_decoder.h" // (1.14.15) AArch64 decoder -> the same DynUops and class census
#include "x86_cu_class.h"   // (1.14.20) x86-64 instruction classes of the compute unit class model
#include "pe_isa.h"          // (1.14.14) per-ISA register names and guest syscall numbers
#include "sys_mode.h"     // system mode: a guest kernel runs under qemu-system
#include "det_sched.h"    // system mode: the deterministic schedule of the untimed phase
#include "debug_jitter.h"   // debug only: PIMID_DEBUG_JITTER, random host sleeps at the sync points

/* ---- Globals (equivalent to zsim.cpp globals) ---- */

GlobSimInfo* zinfo;
uint32_t procIdx;
uint32_t lineBits;
uint64_t procMask;
bool dqDataReadable = false;   // measured DQ data: set at init (measured termination duty)
/* (1.12.137): guest line reads for the measured data statistics through QEMU's guest page table
 * (dq_data_stats.h), on vCPU threads (QEMU's read needs the calling thread's vCPU); elsewhere process_vm_readv. */
static thread_local bool t_pimidVcpu = false;
static thread_local int t_sysVcpu = -1;   // system mode: the guest CPU this thread runs (the raiser of a wake)
static int pimidPluginGuestRead(uint64_t addr, uint8_t* dst, uint32_t n) {
    if (!t_pimidVcpu) return -1;
    static thread_local GByteArray* buf = nullptr;
    if (!buf) buf = g_byte_array_sized_new(256);
    if (!qemu_plugin_read_memory_vaddr(addr, buf, n) || buf->len != n) return 0;
    memcpy(dst, buf->data, n);
    return 1;
}
int (*pimidGuestReadHook)(uint64_t, uint8_t*, uint32_t) = nullptr;
Core* cores[MAX_THREADS];

/* 1.9.0 thread-MPI epoch cut: per-core ROI state (0=ACTIVE, 1=QUIESCENT parked in
 * MPI, 2=EXITED, 3=VACATED by a co-sim migration, 4=WAITING: QUIESCENT and
 * blocked on a peer, i.e. a receive waiting for its message or a barrier
 * waiting for its last arrival; see EndOfPhaseActions). Marked at DETERMINISTIC sim
 * events (roi_end / thread-fini / MPI comm brackets / host-device migration),
 * NOT by a wall-dependent advancement heuristic. Read by
 * EndOfPhaseActions to build the consistent cut = min roiRel over ACTIVE cores.
 * Static zero-init => all ACTIVE at start.
 * QUIESCENT, WAITING and VACATED are re-armed to ACTIVE when the core runs again (MPI
 * wait resumed / a thread attaches); EXITED is sticky, since a finished ROI
 * never resumes. */
static std::atomic<uint32_t> g_coreRoiState[MAX_THREADS];
/* (1.14.27) user-mode co-simulation, several offloads in one region (WORK_BEGIN / WORK_END). The thread's work is serial over the cores
 * it moves between, so the next core goes on where the last one stopped, on the records' axis (PEMemoryInterface::cutRoiRel):
 *  - g_spAxisAt[t]: where thread t's next core starts (0: none);  - g_spDoorbellAt: the axis' place of the latest doorbell;
 *  - g_spHostLast: the host core that went on after the latest offload (~0u: the region's last work is the device's);
 *  - g_spPeLeft: the PE the thread came back from. */
static uint64_t g_spAxisAt[MAX_THREADS];
static uint64_t g_spDoorbellAt = 0;
static uint32_t g_spHostLast = ~0u, g_spPeLeft = ~0u;
InstrFuncPtrs fPtrs[MAX_THREADS] ATTR_LINE_ALIGNED;

/* tid->cid mapping */
#define INVALID_CID ((uint32_t)-1)
#define UNINITIALIZED_CID ((uint32_t)-2)
static uint32_t cids[MAX_THREADS];

static volatile uint32_t perProcessEndFlag;

/* BblInfo cache: translation block vaddr -> BblInfo* */
static std::unordered_map<uint64_t, BblInfo*> bblCache;
static std::mutex bblCacheMutex;

/* True if any OOO core exists in this config. Only then do we run the x86
 * decoder to populate BblInfo->oooBbl with real DynUops (which ONLY the OOO
 * core reads). When no OOO core is present we keep the byte-identical synthetic
 * BblInfo path, so alu/simple/in_order/null behavior and sim speed are
 * unchanged. Set once in qemu_plugin_install after cores are constructed. */
static bool g_ooo_present = false;
static bool g_ooo_decode_disabled = false;  /* PIMID_OOO_NODECODE=1 escape hatch */

/* ---- Shared detailed-MPI Garnet: rank state in the shared NoC log ----
 * A guest blocked in MPI (comm window open) injects nothing, so it is marked
 * QUIESCENT and exempted from the merged-replay consistent cut; EXITED at
 * plugin teardown. Peers therefore never wait on this rank (deadlock-free).
 * No-op unless the launcher exported PIMID_NOC_SHM (MPI + detailed). */
static void pimid_noc_mark_state(uint32_t st) {
    static PimidNocHdr* h = nullptr;
    static int rank = -1;
    static bool tried = false;
    if (!tried) {
        tried = true;
        const char* nm = getenv("PIMID_NOC_SHM");
        const char* rk = getenv("PIMID_MPI_RANK");
        if (nm && rk) {
            h = pimid_noc_shm_attach(nm);
            rank = atoi(rk);
        }
    }
    if (h && rank >= 0) pimid_noc_set_state(h, (uint32_t)rank, st);
}

/* True if any genuine in-order core exists. The in-order pipeline (in_order_core)
 * consumes the SAME x86-decoded DynUop stream as the OOO core (its oooBbl), so we
 * must also run the decoder when an in-order core is present. (Historical:
 * PIMID_INORDER_NODECODE
 * disables that decode (in-order falls back to the legacy IPC=1 path), mirroring
 * PIMID_OOO_NODECODE. Only OOOCore and InOrderCore read oooBbl; since 1.11.15
 * decode runs for EVERY core type (the class census needs it), and alu/null
 * (1.12.1: SimpleCore retired) consume instrs/bytes/census -- their nFp feeds the 1.11.11 soft-float
 * charge when pim.pe.floating_point=false, so decode is timing-visible on
 * those cores ONLY under that non-default config. */
static bool g_inorder_present = false;
static bool g_inorder_nobranch = false;  /* PIMID_INORDER_NOBRANCH=1: skip branch feed */
/* Combined gate: decode TBs into DynUops when EITHER a (non-disabled) OOO or a
 * (non-disabled) in-order core is present. Set once in qemu_plugin_install. */
static bool g_decode_enabled = false;

/* PIMID_OOO_DUMP=1: profile which opcodes fall to the generic/approx uop path,
 * weighted by DYNAMIC execution count, to prioritize decoder coverage. The
 * per-TB approx-key list is stored in the TbUserdata (set at decode, read at
 * execution -> no lock), and dynamic hits accumulate into a lock-free atomic
 * array indexed by the packed decode signature. Printed at plugin exit. Zero
 * overhead when unset. */
static bool g_ooo_dump = false;
static bool g_ooo_nobranch = false;  /* PIMID_OOO_NOBRANCH=1: skip branch-pred feed */
#define OOO_DUMP_SLOTS (4 * 256 * 8)   /* [mapIdx:2][op:8][reg:3] */
static std::atomic<uint64_t> g_dumpDyn[OOO_DUMP_SLOTS];
static std::atomic<uint64_t> g_dumpTotalInsns{0};
static std::atomic<uint64_t> g_dumpApproxInsns{0};
/* Per-TB cache of approx-key arrays for the dump profiler (keyed by tbAddr).
 * Guarded by bblCacheMutex. Declared here so getOrCreateBblInfo can populate it. */
static std::unordered_map<uint64_t, std::pair<uint16_t*, uint32_t>> g_tbApproxCache;

/* Branch-predictor diagnostics: total dynamic conditional branches fed to the
 * OOO predictor (per-core mispredicts live in the OOO stats / zsim.out). */
static std::atomic<uint64_t> g_brDynCount{0};

/* Per-vcpu -> ZSim THREADID mapping. The per-vCPU tables have one slot per ZSim thread (a vCPU's tid is its index).
 * A vCPU past them stops the run (getOrAssignTid). (Through 1.14.26 user mode checked 256 and left later threads out of
 * the simulation: the run hung.) */
#define MAX_VCPU_SLOTS MAX_THREADS
#define MAX_VCPUS ((uint32_t)MAX_VCPU_SLOTS)
static uint32_t vcpuToTid[MAX_VCPU_SLOTS];

/* ---- system mode (sys_mode.h): the plugin is loaded by qemu-system and a guest kernel runs in the simulation ----
 * Every system-mode path below tests g_sysMode; a user-mode run (qemu-x86_64) executes none of them. A guest CPU is a
 * vCPU (tid = its index), each on one simulated core. */
static bool g_sysMode = false;                // qemu_info_t.system_emulation, set at install
/* (1.14.14) the guest instruction set, from the plugin install info's target
 * name. x86_64 is the default and keeps every path below exactly as it was;
 * rv64 and aarch64 add a decoder, a magic-op marker and the asm-generic
 * syscall table. (1.14.15) aarch64 is accepted in SE mode only. */
static peisa::Isa g_peIsa = peisa::ISA_X86_64;
static bool peIsX86() { return g_peIsa == peisa::ISA_X86_64; }
/* (1.14.15) the aarch64 memory-access histogram: only PIMID_DEBUG_CHECKS=1 */
static bool peIsA64MemDiag() {
    static const bool on = (g_peIsa == peisa::ISA_AARCH64) && a64dec::diag::init();
    return on;
}
/* (1.14.14) guest syscall number lookups (pe_isa.h; the x86 values are the
 * ones the plugin compared directly before). */
static inline bool gsys(int64_t num, peisa::SysKind k) { return peisa::sysIs(num, k, g_peIsa); }
static inline peisa::SysKind gsysKind(int64_t num) { return peisa::sysKind(num, g_peIsa); }
static SysParams g_sys;                       // the os record, read at install in system mode only
static std::atomic<bool> g_sysTimed{true};    // false while the guest is untimed (before its first ROI begin)
static inline bool sysUntimed() { return g_sysMode && !g_sysTimed.load(std::memory_order_relaxed); }
/* Pending cycles: host cycles charged to a thread outside its instruction stream (kernel events, a TLB miss the core
 * does not take on an access), applied to its core as idle time (Core::addDelay) before its next block. Each entry
 * is written and drained only on its own vCPU's thread. */
static uint64_t g_sysPendCycles[MAX_THREADS];
static inline void sysCharge(uint32_t tid, uint64_t c) { if (c && tid < MAX_THREADS) g_sysPendCycles[tid] += c; }
/* The PE device (QEMU patch 0011, pimid-pe): its PE CPUs are vCPUs the guest never sees. A launch starts them on the
 * launching process's page table; each runs on a device core (its home: device core PE % device cores), the guest
 * CPUs on host cores. The ROI markers move no thread in system mode: the guest's driver launches the PEs. */
static int (*g_sysPeIndexFn)(unsigned int) = nullptr;   // qemu_plugin_pimid_pe_index
static std::atomic<int> g_sysPeN{0};                     // PE CPUs seen (highest PE index + 1)
static int g_sysPeOfVcpu[MAX_VCPU_SLOTS];                     // PE index + 1 of a vCPU, 0 for a guest CPU
static uint32_t g_sysPeVcpu[MAX_VCPU_SLOTS];                  // the vCPU of a PE
static int g_sysPeHome[MAX_VCPU_SLOTS];                       // the device core a PE runs on (for the report)
/* the guest's registers the system-mode callbacks read (handles found with rcx's, resolveRcxHandle) */
static std::atomic<struct qemu_plugin_register*> g_sysGpr[16];   // general registers, in x86 encoding order
static std::atomic<struct qemu_plugin_register*> g_sysCr3Reg{nullptr}, g_sysCr4Reg{nullptr}, g_sysRipReg{nullptr};
static std::atomic<struct qemu_plugin_register*> g_sysFsBaseReg{nullptr};
static void sysRegNote(const char* name, struct qemu_plugin_register* h) {
    static const char* const n[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                      "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    for (int i = 0; i < 16; i++) if (!strcmp(name, n[i])) g_sysGpr[i].store(h, std::memory_order_release);
    if (!strcmp(name, "cr3")) g_sysCr3Reg.store(h, std::memory_order_release);
    if (!strcmp(name, "cr4")) g_sysCr4Reg.store(h, std::memory_order_release);
    if (!strcmp(name, "rip")) g_sysRipReg.store(h, std::memory_order_release);
    if (!strcmp(name, "fs_base")) g_sysFsBaseReg.store(h, std::memory_order_release);
}
/* a halted CPU that left the consistent cut (per thread): its next join re-bases its clock (Join) */
static std::atomic<uint8_t> g_sysHaltLeft[MAX_THREADS];
static uint64_t g_sysRoiGpc = ~0ull;                      // (1.14.27): the phase clock at the region's begin
static std::atomic<uint64_t> g_sysAxisN{0}, g_sysAxisCyc{0};   // elements placed on it at a join; cycles they were behind
static std::atomic<uint64_t> g_sysHaltCutN{0}, g_sysHaltJoinN{0}, g_sysRebaseN{0}, g_sysRebaseCyc{0};
/* system mode: a halted guest CPU's clock catches up on its wake. g_sysWakeAt[tid]: the time of the latest interrupt that
 * woke the CPU (the waker's clock when a guest CPU raised it, else the phase clock: a timer, or the skip while every
 * CPU was halted), applied at its join (syncToWaker); 0 = none pending */
static std::atomic<uint64_t> g_sysWakeAt[MAX_THREADS];
static std::atomic<uint64_t> g_sysWakeCatchN{0}, g_sysWakeCatchCyc{0};
/* the wake class (os record wake): g_sysHaltWake[tid] = the CPU halted in the timed phase (sysIdle) and its next join
 * ends that halt; sysWakeExit counts the wake and returns its cost, added to the wake time as waiting */
static std::atomic<uint8_t> g_sysHaltWake[MAX_THREADS];
static uint64_t g_sysHaltStart[MAX_THREADS];   // (1.14.0) wake.by_halt: the CPU's clock when it halted (sysIdle, its thread)
static uint64_t sysWakeExit(uint32_t tid, uint64_t haltCycles);
static std::atomic<uint64_t> g_sysWakeByHaltN{0}, g_sysWakeByHaltCyc{0};   // (1.14.0) wake.by_halt: wakes charged, extra cycles
static void sysClockPush();
static void sysClockRelease();
/* 1.9.26: detect whether ANOTHER thread used this core during a comm window.
 * A plain bind COUNT is wrong: a rank parks at a barrier and rebinds to its OWN
 * core on wake, which bumps the count and makes every rank look like it shares.
 * Track the current owner instead and count only binds by a DIFFERENT thread. */
static uint32_t g_coreOwner[MAX_THREADS];
static uint64_t g_coreForeignBinds[MAX_THREADS] = {};
static uint32_t nextTid = 0;
static const uint64_t kFutexWaitSynthPc = 0x2000 + 202;   // (1.12.76): futex WAIT-class ops (see syscall_cb)
static const uint64_t kTimedWaitSynthPc = 0x3000;         // (1.12.284): the other timed waits on simulated time (see twArm)
/* (1.12.76): a new thread's domain is read by its parent at the clone (the guest's
 * own order), not by the new thread when QEMU first runs it. */
static int g_cloneDomPending[MAX_VCPU_SLOTS];
static std::mutex g_cloneMu;
static std::map<int, int> g_cloneDom;   // child OS tid -> domain read at the parent's clone
/* (1.12.172): each thread's exit-clear word (CLONE_CHILD_CLEARTID at its clone, or its set_tid_address), by OS tid */
static std::map<int, uint64_t> g_clearTidByHost;
static uint64_t g_cloneClearPending[MAX_VCPU_SLOTS];
/* (1.14): child stack pointer at clone, registered on the child's vCPU before its creator continues */
struct CloneStackRec { uint64_t sp = 0; int32_t tid = -1; int32_t slot = -1; };
static uint64_t g_cloneStackPending[MAX_VCPU_SLOTS];
static std::map<int, CloneStackRec> g_cloneStack;
static std::mutex tidMutex;

/* 1.9.20 (defect #15): deterministic device-PE homes.
 *
 * The PE index -> Garnet node map is fixed at init (mems[i] carries mcId_ = i;
 * PEMemoryInterface computes srcNode = mcId_ % numNodes). The thread -> core map
 * was NOT: Scheduler::schedThread first tries the last-used context if it is
 * still IDLE, else takes freeList.front(), and the free list is ordered by the
 * wall-clock sequence in which cores were released. Ranks cross that path on
 * every host->device migration, so each run drew a different rank -> PE
 * permutation. Same work, different placement => different hop distances =>
 * different latencies (measured: 1.31% sd / 2.85% range on device cycles, n=5).
 *
 * The key MUST be vcpu_index, not tid: tid is handed out as nextTid++ on first
 * callback, i.e. in arrival order, so it is raced itself and pinning by it would
 * only relabel the same nondeterminism. vcpu_index is QEMU's cpu index, fixed by
 * guest thread-creation order.
 *
 * Giving a rank a single-core affinity mask leaves schedThread's selection
 * algorithm untouched -- it simply has no other candidate to race for. */
static uint32_t tidToVcpu[MAX_THREADS];
static g_vector<uint32_t> device_core_list;   // device cids, ascending
static g_vector<uint32_t> device_home_owner;  // device_core_list idx -> owning vcpu
static g_vector<g_vector<bool>> device_home_mask;  // per-tid single-core mask
static bool g_pin_device_homes = true;        // PIMID_NO_PE_PIN=1 disables
static bool g_pin_fallback_warned = false;
/* Ranks migrate concurrently, so the claim below must be atomic: two ranks
 * racing the same free slot would both read it unowned and both pin to it,
 * which is exactly the collision the guard exists to prevent. */
static std::mutex pinMutex;

/* Plugin state */
static qemu_plugin_id_t pluginId;
static char* cfgPath = nullptr;
static char* outputDir = nullptr;
static uint32_t shmId = 0;
static bool useSharedMem = false;

/* Internal thread filtering -- vCPUs created during SimInit() are ZSim's
 * own threads (watchdog, contention sim) and must NOT be instrumented. */
static std::atomic<bool> sim_initialized{false};
static bool vcpu_is_internal[MAX_VCPU_SLOTS];  // initialized to false in qemu_plugin_install

/* Guard flag: true while executing ZSim code (bblPtr/loadPtr/storePtr).
 * Prevents reentrant syscall_cb from corrupting scheduler/barrier state
 * if QEMU ever delivers a callback during ZSim function pointer dispatch. */
static bool in_zsim[MAX_VCPU_SLOTS];

/* ROI state -- set by mov $op, %rcx + xchg %rcx, %rcx (zsim_hooks.h magic ops) */
static std::atomic<bool> in_roi{true};              /* true = record; default on for non-ROI workloads */
static std::atomic<bool> g_roi_begin_seen{false};   // (1.12.115): a ROI_BEGIN marker executed (any mode)
static void roiRebaseTrafficCounters(const char* where);   // 1.11.90, defined below
static void rtRoiSnapshot();   // 1.12.18: PIM runtime primitives, defined below
static void rtPrintStats();
static bool threadMpiMode();   // 1.11.92: g_mpi_thread_mode, which is declared below
// 1.6 thread-MPI: N rank-threads each bracket their own ROI in ONE process.
// Baselines snapshot at the FIRST begin; termination fires at the LAST end.
static std::atomic<int> g_roiRefCount{0};
static std::atomic<uint64_t> roi_transition_count{0};

/* ZSim magic op codes (must match zsim_hooks.h) */
#define ZSIM_MAGIC_OP_ROI_BEGIN     1025
#define ZSIM_MAGIC_OP_ROI_END       1026
#define ZSIM_MAGIC_OP_WORK_BEGIN    1029
#define ZSIM_MAGIC_OP_WORK_END      1030
#define ZSIM_MAGIC_OP_MPI_REGISTER  2048
#define ZSIM_MAGIC_OP_MPI_TRANSPORT_RANGE 2060   /* 1.12.17 (M1): %rdx -> {base, bytes} of transport memory */
#define ZSIM_MAGIC_OP_SPM_QUERY     2061  /* 1.12.18: %rdx -> pimid_spm_msg_t; returns capacity, staging mode */
#define ZSIM_MAGIC_OP_SPM_BIND      2062  /* 1.12.18: {base, bytes, cmd} of this thread's scratchpad RAM and DMA command block; {0,0} releases */
#define ZSIM_MAGIC_OP_SPM_DMA       2063  /* 1.12.18: {dst, src, bytes, dir}: one DMA block transfer */
/* (1.14.19) PuM: one operation (the parameter block's address in %rdx), the untimed fallback window,
 * the arena registration and the geometry query. */
#define ZSIM_MAGIC_OP_PUM_OP        3100
#define ZSIM_MAGIC_OP_PUM_EMU_BEGIN 3101
#define ZSIM_MAGIC_OP_PUM_EMU_END   3102
#define ZSIM_MAGIC_OP_PUM_ALLOC     3103
#define ZSIM_MAGIC_OP_PUM_INFO      3104
#define ZSIM_MAGIC_OP_MPI_SEND      2049
#define ZSIM_MAGIC_OP_MPI_RECV      2050
#define ZSIM_MAGIC_OP_MPI_BARRIER   2051
#define ZSIM_MAGIC_OP_REG_DEVBUF    2052  /* register a device-owned buffer range (v1.1.1) */
#define ZSIM_MAGIC_OP_PRICE_PAUSE   2053  /* suspend address-routed pricing (DMA window) */
#define ZSIM_MAGIC_OP_PRICE_RESUME  2054  /* resume address-routed pricing */
#define ZSIM_MAGIC_OP_MPI_COMM_BEGIN 2055 /* open MPI comm window (keep core attached) */
#define ZSIM_MAGIC_OP_MPI_COMM_END   2056 /* close MPI comm window */
#define ZSIM_MAGIC_OP_MPI_CONTEND    2057
/* 1.6 thread-MPI determinism ops: TIME publishes the calling core's ROI-
 * relative sim clock into params.sim_now; ADVANCE snaps the calling core
 * forward to params.sim_send_time (never backward). Together they let the
 * guest barrier compute a max-arrival rendezvous so every rank exits a
 * barrier at the SAME deterministic cycle regardless of futex wake order. */
#define ZSIM_MAGIC_OP_MPI_TIME       2058
#define ZSIM_MAGIC_OP_MPI_ADVANCE    2059 /* charge sender cross-rank contention wait (Phase 2) */
/* A thread-MPI rank inside a comm bracket is about to block on a peer (a
 * receive whose message has not been posted, a barrier whose last rank has not
 * arrived): its core becomes WAITING (state 4) until COMM_END. */
#define ZSIM_MAGIC_OP_MPI_WAIT_PEER  2068
/* (1.13.2) the one-copy message transport (pimid_mpi.cpp, thread mode; see mpiTransportOp). %rdx points to the op's
 * block, except where noted. */
#define ZSIM_MAGIC_OP_MPI_PLACE      2070   /* {base, slice, nranks, rank}: the endpoints, and the rank this thread runs */
#define ZSIM_MAGIC_OP_MPI_ENGINE     2071   /* {kind, peer, dst, src, bytes, desc, ret}: one message-engine command */
#define ZSIM_MAGIC_OP_MPI_OWNER      2072   /* {rank + 1, lo, hi}: [lo, hi) is that rank's copy of the program's data (0: off) */
#define ZSIM_MAGIC_OP_MPI_QUERY      2074   /* {onPe, copy}: where the rank runs, how it copies a message */
#define ZSIM_MAGIC_OP_MPI_ANYSRC     2075   /* {rank, ret}: the source a receive from any source takes, -1: not decided yet */
static void mpiTxReport();
/* system mode: a guest marker, op | id << 32; the plugin prints the running kernel-event totals (sysMark) */
#define ZSIM_MAGIC_OP_SYS_MARK       3099
#define ZSIM_MAGIC_OP_SYS_SNAPSHOT   3098   // the guest's snapshot point (a deterministic snapshot boot stops there)
#define ZSIM_MAGIC_OP_SYS_ROI_CLOSE  3097   // the guest runner, at the program's exit: closes a region the program left open
#define ZSIM_MAGIC_OP_SYS_PE_STACK   3095   // (1.13.2) libpimid at a PE's entry: %rdx -> {lo, hi} of the PE's own stack

/* Per-thread MPI comm-window flag. While set (bracketed by COMM_BEGIN/END from
 * libpimid_mpi), the rank's blocking transport sleeps do NOT trigger a
 * syscallLeave (the core stays attached, so post-comm compute is counted) and
 * the transport's own instructions are NOT counted (so the wall-clock poll is
 * invisible and per-rank counts stay deterministic). Set only by the MPI
 * transport; OMP and co-sim paths never touch it, so their behavior is
 * byte-for-byte unchanged. */
static std::atomic<bool> mpi_comm_window[MAX_THREADS];
/* 1.6 frozen-clock waits: raw core cycles at COMM_BEGIN (~0 = idle). */
static uint64_t mpi_comm_saved[MAX_THREADS] = {};
static uint32_t mpi_comm_saved_cid[MAX_THREADS];
static uint64_t mpi_comm_saved_fb[MAX_THREADS] = {};

/* Per-rank ROI baseline synthesis (see handleMpiMagicOp): the MPI benchmarks
 * call zsim_roi_begin() ONLY on rank 0, so ranks 1..N-1 never snapshot an ROI
 * baseline and would report whole-program (init-dominated, non-scaling) cycles/
 * instrs. This flag lets the plugin synthesize a per-rank baseline at the first
 * communication op (~kernel entry) for any rank that never saw roi_begin. Each
 * MPI rank is its own process, so a process-global flag is per-rank. */
static bool mpi_roi_baselined = false;

/* Per-core simulated cycle captured at the ROI baseline (markRoiBegin instant).
 * The sim-time rendezvous stamps/compares send-times RELATIVE to this baseline
 * so cross-rank timing is a function of real post-baseline work only -- NOT of
 * the wall-clock-coupled globPhaseCycles floor each rank happens to carry when
 * it reaches its baseline (that floor differs per rank by scheduling jitter, and
 * leaking it into the rendezvous made the cross-rank critical path nondet). */
static uint64_t mpi_roi_base_cyc[MAX_THREADS] = {0};

/* Co-sim mode: a real host and a real device coexist; ROI = offload region.
 * Defined HERE (moved up from its 1.6 site) so roiRelCycles() below can scope
 * the 1.8.7 tid/cid baseline correction to co-sim only. */
static bool g_cosim_mode = false;

/* 1.11.97 (MPI barrier rendezvous): the GENERATION of the ROI
 * clock baseline. Every snapshotRoiBaseCyc() moves roiRelCycles() to a new
 * origin; a barrier release published on the previous origin must not be
 * charged on the new one (see the MPI_ADVANCE handler). */
static std::atomic<uint64_t> g_roiBaseGen{0};
/* Per barrier generation k (the k-th MPI_TIME of every rank is the same
 * barrier: the shim issues MPI_TIME only in MPI_Barrier's thread-mode path),
 * the baseline generation in force at its FIRST arrival; and each rank's own
 * count of MPI_TIME calls, i.e. the barrier generation it is in. */
static std::map<uint64_t, uint64_t> g_barFirstBaseGen;
static lock_t g_barGenLock = 0;
static uint64_t g_rankBarGen[MAX_THREADS] = {0};
/* (1.12.181): the generation of the co-sim message-passing kernel's CLOSING barrier: the opener's next barrier after
 * its roi_end (every rank passes the same barriers in the same order). A rank whose entry barrier comes after the
 * opener's roi_end reaches it with the window already closing; that barrier is where its kernel starts, not ends. */
static std::atomic<uint64_t> g_closeBarGen{0};

/* simulation.roi_start: true = cold (the default), false = warm; see roiRegionStart below */
static bool g_roiCold = true;
/* (1.13.3) simulation.pre_roi: fast (PIMID_PRE_ROI), SE mode: the pre-ROI fast phase (g_ffPreRoi, core.h) runs from the
 * program's start to the ROI baseline (roiRegionStart, ffEnd). Its blocks, instructions and fed accesses: */
static std::atomic<uint64_t> g_ffBlocks{0}, g_ffInsns{0}, g_ffData{0}, g_ffBr{0};
static void ffEnd();   // defined with the warming (system mode's, below)
/* 1.12.18 (bug B3): coherence-flush writebacks issued before the thread-MPI
 * ROI baseline existed (see chargeCoherenceFlush), sent when it is taken.
 * (1.13.2) With a cold start they are written back untimed, as the cold start writes
 * the setup's dirty lines back everywhere else (OS mode, and SE mode's serial and OpenMP regions, whose flush comes
 * after the cold baseline and finds them clean): the flush cleaned them before the baseline, so they were the only
 * setup writebacks a cold region still held, and since the fence its ranks waited for their drain. Their fences are
 * sealed empty, so the PEs they precede start at once. Warm keeps them inside the ROI, as before. */
static std::mutex g_heldFlushMutex;
/* (1.13.2) the coherence-flush fence: a PE reads its DRAM banks directly, not through
 * the host controller's queues, so the PEs a flush precedes start once its writebacks are in their banks. The writebacks
 * are tagged with the flush's fence while they are recorded; every replayed controller that received them holds those
 * PEs' accesses at its closed-loop gate until they are done, and each PE's wait goes into its balance (the
 * reconciliation delays its clock by it). The drain is the DRAM model's own (DramEpochReplay::fenceSeal and below). */
static std::atomic<uint32_t> g_flushFenceId{0};
static void flushReplays(std::vector<DramEpochReplay*>& out) {
    out.clear();
    if (!zinfo || !zinfo->flushHostMems) return;
    for (SimpleMemory* m : *zinfo->flushHostMems)
        if (m && m->replayOf() && std::find(out.begin(), out.end(), m->replayOf()) == out.end()) out.push_back(m->replayOf());
}
static void flushFenceSeal(uint32_t fid) { std::vector<DramEpochReplay*> r; flushReplays(r); for (auto* q : r) q->fenceSeal(fid); }
static void flushFenceCore(uint32_t fid, uint32_t core) { if (!fid) return; std::vector<DramEpochReplay*> r; flushReplays(r); for (auto* q : r) q->fenceCore(fid, core); }
static void flushFenceDevice(uint32_t fid) { if (!fid) return; std::vector<DramEpochReplay*> r; flushReplays(r); for (auto* q : r) q->fenceDevice(fid); }
struct HeldFlushLine { uint64_t line; uint32_t src; uint64_t offset; uint32_t fence; };   // 1.12.18: offset into the flush; (1.13.2) its fence
static std::vector<HeldFlushLine> g_heldFlush;
static void flushHeldWritebacks() {
    std::vector<HeldFlushLine> h;
    { std::lock_guard<std::mutex> g(g_heldFlushMutex); h.swap(g_heldFlush); }
    if (h.empty()) return;
    if (g_roiCold) {   // (1.13.2): written back untimed; the fences sealed empty
        std::vector<uint32_t> fences;
        for (const auto& e : h)
            if (e.fence && std::find(fences.begin(), fences.end(), e.fence) == fences.end()) fences.push_back(e.fence);
        for (uint32_t f : fences) flushFenceSeal(f);
        info("[roi] cold start: %lu coherence-flush writeback(s) of the kernel-entry flush that preceded the ROI baseline written "
             "back untimed, as the setup's dirty lines (simulation.roi_start: cold; warm sends them inside the ROI) [1.13.2]",
             (unsigned long)h.size());
        return;
    }
    if (!zinfo->flushHostMems || zinfo->flushHostMems->empty()) return;
    const g_vector<SimpleMemory*>& hm = *zinfo->flushHostMems;
    const uint64_t n = hm.size();
    std::vector<uint32_t> fences;   // (1.13.2)
    for (const auto& e : h) {
        const uint32_t src = e.src;
        const uint64_t cyc = (src < zinfo->numCores && zinfo->cores[src]) ? zinfo->cores[src]->getCycles() : 0;
        DramEpochReplay::fenceTag(e.fence);
        hm[e.line % n]->flushWriteback(e.line / n, cyc + e.offset, src);   // 1.12.18: paced over the flush
        if (e.fence && std::find(fences.begin(), fences.end(), e.fence) == fences.end()) fences.push_back(e.fence);
    }
    DramEpochReplay::fenceTag(0);
    for (uint32_t f : fences) flushFenceSeal(f);   // (1.13.2): the held flushes are recorded now
    info("[roi] %lu coherence-flush writeback(s) of the kernel-entry flush that preceded the ROI baseline sent to the host memory controller at the baseline (inside the ROI) [1.12.18 B3]",
         (unsigned long)h.size());
}
/* the network as a stage of the DRAM replay (1.14.27): the replay sends both legs of a remote access and moves the network with its own clock */
static void netIntoReplay() {
    zinfo->dramReplay->setNetwork(
        [](uint64_t id, bool reply, uint32_t s, uint32_t d, bool ctrl, uint32_t tag, double at) { zinfo->garnetNetwork->stageSend(id, reply, s, d, ctrl, tag, at); },
        [](double until, std::vector<DramEpochReplay::NetEnd>& out) -> double {
            static std::vector<GarnetNetwork::StageEnd> v; v.clear();   // one caller at a time: the replay's lock is held
            const double next = zinfo->garnetNetwork->stageRun(until, v);
            for (const auto& e : v) out.push_back(DramEpochReplay::NetEnd{e.id, e.reply, e.at});
            return next;
        });
    zinfo->garnetNetwork->setStageMode(true);
}
static OOOCore* lineCore(uint32_t c) { Core* const co = zinfo->cores[c]; return co && (co->pimidCacheDevice || zinfo->nodeMap.numNodes == 0) ? co->asOOOCore() : nullptr; }   // (1.14.72)
/* (1.14.72) simulation.ooo_replay: core: a network access leaves when its element's micro-ops start it, as every other access; so the network runs behind the same gate. At
 * the region's start, once what was recorded before it has been replayed: the network is empty then, and its clock starts with the region's */
static void lineStageStart() {
    GarnetNetwork* const g = zinfo->garnetNetwork;
    if (!g || !g->isCycleAccurate() || !g->closedLoop() || !zinfo->dramReplay || !zinfo->hierarchy.dramEpochReplay || !zinfo->dramReplay->lineRun()) return;
    bool any = false; for (uint32_t c = 0; c < zinfo->numCores && !any; c++) any = lineCore(c);
    if (!any) return;
    if (g->stageMode()) { g->stageRestart(); return; }   // another region
    netIntoReplay();
    info("[mem] simulation.ooo_replay: core: the network runs inside the memory replay's closed loop");
}
/* the region starts: accesses and micro-ops of the device's out-of-order elements are recorded from here on */
static void lineRecordStart() {
    auto& a = uop_line::all(); for (auto* r : a) if (r) r->stop();
    a.assign(zinfo->numCores, nullptr); uop_line::Online::line().clear(); one_line::Table::get().roiEnd();
    if (!zinfo->dramReplay || !zinfo->hierarchy.dramEpochReplay || !zinfo->dramReplay->lineRun()) return;
    std::vector<bool> on(zinfo->numCores, false); uint32_t n = 0;
    for (uint32_t c = 0; c < zinfo->numCores; c++) if (OOOCore* o = lineCore(c)) { a[c] = o->uopRecord(); on[c] = true; n++; }
    if (n) one_line::Table::get().roiBegin(on);
    zinfo->dramReplay->lineFresh();
}

/* Snapshot every core's ROI baseline cycle (call right after markRoiBegin). */
static inline void snapshotRoiBaseCyc() {
    g_roiBaseGen.fetch_add(1);   // 1.11.97: a new origin for roiRelCycles()
    uint64_t maxBase = 0;
    for (uint32_t c = 0; c < zinfo->numCores && c < MAX_THREADS; c++)
        if (zinfo->cores[c]) {
            mpi_roi_base_cyc[c] = zinfo->cores[c]->getCycles();
            if (mpi_roi_base_cyc[c] > maxBase) maxBase = mpi_roi_base_cyc[c];
        }
    /* Export for the PE-MI's shared-NoC publishing: records go on the ROI-
     * relative clock (the floor-free cross-rank axis). The max across cores is
     * the running core's baseline (idle cores sit near 0 in a 1-thread rank). */
    zinfo->hierarchy.mpiNocRoiBase = maxBase;
    if (g_sysMode) g_sysRoiGpc = maxBase;   // (1.14.27)
    // 1.9.0 thread-MPI: capture the ROI-baseline global phase so epochs key
    // ROI-relative -- the wall-dependent pre-ROI phase count cannot then shift the
    // ROI epoch boundaries. Set BEFORE mpiNocBaselined so the flag gates cleanly.
    zinfo->hierarchy.mpiNocRoiBasePhase = zinfo->numPhases;
    zinfo->hierarchy.mpiRoiBaseCyc = mpi_roi_base_cyc;   // 1.12.18: host cores' ROI origin
    zinfo->hierarchy.mpiRoiBaseCycN = MAX_THREADS;
    __sync_synchronize();
    zinfo->hierarchy.mpiNocBaselined = 1;
}

/* 1.11.90: ROI-rebase the TRAFFIC counters. Cores rebase their own instrs
 * and cycles in markRoiBegin (1.x), the PG residency window is opened by
 * pgres.markRoi (1.11.18), but the cache, memory-controller and PE
 * memory-interface counters, and Garnet's flit counters, kept counting from
 * process start -- the plugin records by default -- so the serial pre-ROI
 * array-init traffic was priced over the kernel's wall clock. Idempotent
 * like markRoiBegin (re-snapshots the current instant). Prints what it
 * dropped, once per call, so a log shows the window it reports. */
/* ---- the region's start: cold or warm (simulation.roi_start, PIMID_ROI_START) ----
 * cold (the default, both modes): at the ROI baseline (the first roi_begin, or the first MPI barrier's synthesized
 * baseline) the timing models' state is as if nothing had run before the region: every cache empties (dirty lines
 * written back untimed; the memory's contents are the program's and do not change), the L2 prefetchers forget their
 * streams, the cores' branch predictors (history, counters, target buffer, return stack) and the TLBs (OS mode) are as
 * built, the memory controllers serve the requests made before the region first and then close every bank, and the
 * controllers, the PE memory interfaces, the host fabric and the NoC forget their queues and measured latencies.
 * Not reset: memory and scratchpad contents (the program's data), page placement and page tables, the clocks and the
 * DRAM refresh schedule (time, not state the program left), the activity counters (rebased at roi_begin as always).
 * warm: SE mode simulates the program from its first instruction (the state at roi_begin is what that left); OS mode
 * feeds the untimed phase's instruction fetches, data accesses and branches into the caches, TLBs and predictors
 * functionally (sysWarm*), optionally only its last simulation.warm_instructions instructions. g_roiCold is defined
 * above, with the held kernel-entry flush (1.13.2). */
static uint64_t g_warmInsns = 0;      // warm (OS mode; SE mode's pre-ROI fast phase): 0 = the whole phase, else its last N instructions
static bool g_roiStartDone = false;   // applied at the first ROI baseline
static void sysColdTlbs();            // system mode: defined with the TLBs
static void sysWarmFinish();          // system mode, warm: defined with the warming
static void roiRegionStart() {
    if (g_roiStartDone || !zinfo) return;
    g_roiStartDone = true;
    if (g_ffPreRoi) ffEnd();   // (1.13.3): the fast phase ends here; everything from now on is detailed
    if (!g_roiCold) { if (g_sysMode) sysWarmFinish(); return; }   // SE mode, warm: nothing changes (as before)
    uint64_t objs = 0, dirty = 0;
    for (MemObject* m : zsimAllMemObjects()) { dirty += m->coldReset(); objs++; }
    uint32_t nc = 0;
    for (uint32_t c = 0; c < zinfo->numCores; c++) if (zinfo->cores[c]) { zinfo->cores[c]->coldReset(); nc++; }
    if (g_sysMode) sysColdTlbs();
    if (zinfo->dramReplay) zinfo->dramReplay->setColdStart(true);
    if (zinfo->hostDramReplay) zinfo->hostDramReplay->setColdStart(true);
    info("[roi] cold start (simulation.roi_start: cold): at the ROI baseline %lu memory objects are as built (caches empty, "
         "%lu dirty lines written back untimed, summed over the levels; prefetchers, controllers' queues and measured load "
         "cleared), the branch predictors of %u cores reset%s; the DRAM banks are closed and the NoC's measured latencies "
         "cleared once the requests made before the region are served",
         (unsigned long)objs, (unsigned long)dirty, nc, g_sysMode ? ", every TLB emptied" : "");
}

static void relayCreate();   // (1.14.27): pim.relay
static void roiRebaseTrafficCounters(const char* where) {
    const bool regionStart = !g_roiStartDone;
    roiRegionStart();   // simulation.roi_start: before anything of the region is counted or priced
    rtRoiSnapshot();   // 1.12.18: the PIM runtime statistics window opens with the traffic counters'
    if (zinfo && zinfo->dramReplay) zinfo->dramReplay->markRoi();   // 1.11.98: the replay's statistics window opens with the traffic counters'
    relayCreate();   // (1.14.27)
    if (zinfo && zinfo->hostDramReplay) zinfo->hostDramReplay->markRoi();   // 1.12.18: the host memory's replay, same window
    if (!zinfo) return;
    if (zinfo->guestMem.on) PEMemoryInterface::sysPathReset();   // system mode: the [pe] path counts start with the region
    uint64_t pre_mem = 0;
    uint32_t groups = 0;
    if (zinfo->roiRebaseStats) {
        for (AggregateStat* g : *zinfo->roiRebaseStats) {
            if (!g) continue;
            /* what the "mem" group counted so far, for the log line */
            if (g->name() && strcmp(g->name(), "mem") == 0) {
                for (uint32_t i = 0; i < g->curSize(); i++) {
                    AggregateStat* mc = g->get(i)->asAggregate();
                    if (!mc) continue;
                    for (uint32_t j = 0; j < mc->curSize(); j++) {
                        Counter* c = mc->get(j)->asCounter();
                        if (c && c->name() && (strcmp(c->name(), "rd") == 0 || strcmp(c->name(), "wr") == 0))
                            pre_mem += c->get();
                    }
                }
            }
            g->roiRebase();
            groups++;
        }
    }
    /* 1.11.92 (F11): replay the pre-ROI records still waiting for a drain
     * BEFORE the counters are zeroed, so they are dropped with the rest of
     * the pre-ROI traffic instead of being replayed -- and counted -- by the
     * first ROI drain. Not under thread-MPI: nothing is recorded there
     * before the ROI baseline, which is set just before this call, so what
     * is pending is ROI traffic. */
    uint64_t pre_replayed = 0;
    if (zinfo->garnetNetwork && !threadMpiMode())
        pre_replayed = zinfo->garnetNetwork->drainPendingRecords(
            false, pimidEpochPl(), zinfo->numPhases);   // (1.12.283): the device's epoch
    uint64_t pre_flits = 0, pre_pkts = 0;
    if (zinfo->garnetNetwork) {
        pre_flits += zinfo->garnetNetwork->markRoiBegin();
        pre_pkts  += zinfo->garnetNetwork->roiDroppedPackets();
    }
    if (zinfo->systemGarnetNetwork) {
        pre_flits += zinfo->systemGarnetNetwork->markRoiBegin();
        pre_pkts  += zinfo->systemGarnetNetwork->roiDroppedPackets();
    }
    if (regionStart && g_roiCold) {   // the region's cold start: the NoC's measured latencies, once the records before it are replayed
        if (zinfo->garnetNetwork) zinfo->garnetNetwork->coldReset();
        if (zinfo->systemGarnetNetwork) zinfo->systemGarnetNetwork->coldReset();
    }
    lineStageStart(); lineRecordStart();   // (1.14.72)
    info("[roi] traffic counters rebased at roi_begin (%s): %u stat groups, "
         "pre-ROI memory-controller accesses dropped: %lu, pre-ROI NoC flits dropped: %lu "
         "(%lu packets; %lu pending pre-ROI records replayed first)",
         where, groups, (unsigned long)pre_mem, (unsigned long)pre_flits,
         (unsigned long)pre_pkts, (unsigned long)pre_replayed);
}
/* This rank's simulated cycle measured from its ROI baseline (floor-free).
 *
 * 1.8.7 tid/cid baseline-aliasing fix (SCOPED to co-sim). snapshotRoiBaseCyc()
 * stores mpi_roi_base_cyc[] indexed by CORE INDEX (mpi_roi_base_cyc[c] =
 * cores[c]->getCycles()). roiRel needs the baseline of the core the RANK is on.
 *
 * In SYSTEM-scope co-sim the two disagree catastrophically: a rank (tid) runs on
 * a DEVICE PE whose cid != tid, and the old read mpi_roi_base_cyc[tid] aliased
 * HOST cores 0..3 -- carrying their ~16.5M pre-ROI (MPI_Init-era) clock -- so
 * roiRel clamped to 0 for tid 0..3. That collapsed the SEND/RECV rendezvous: the
 * receiver's `cur` read 0, so each recv advanced by the FULL send_time and the
 * reduce ROOT ACCUMULATED the senders' stamps (~2.6M) instead of advancing to
 * their max. Reading the baseline of the rank's ACTUAL core (cids[tid]) puts
 * getCycles() and the baseline on the same clock axis and fixes it.
 *
 * That correction is CONFINED to g_cosim_mode. The catastrophic aliasing exists
 * ONLY where host and device cids coexist (system scope). In DEVICE scope every
 * core is a device PE, the old [tid] indexing is already correct, AND it is
 * DETERMINISTIC -- whereas [cids[tid]] would couple roiRel to the run-to-run
 * PE assignment (cids[tid] is not stable across runs, per-PE baselines differ),
 * making device-scope MPI nondeterministic and NOT bit-identical to prior data.
 * So device scope keeps [tid] verbatim (bit-identical to the 1.8.6 baseline).
 *
 * Documented residual (both scopes): mpi_roi_base_cyc is a shared per-CORE-slot
 * table, so a rank's stamp still carries a small per-rank baseline skew from the
 * slot it reads. It is DETERMINISTIC and present in all prior co-sim MPI data; a
 * proper per-RANK baseline table is a 1.9.x redesign candidate. */
/* Per-rank cache of the last baseline read with a VALID cid (co-sim). A rank's
 * cids[tid] is momentarily invalid (INVALID/UNINITIALIZED_CID) during migrate-in
 * and other detached windows; without this cache the co-sim branch would fall
 * back to mpi_roi_base_cyc[tid], which for tid 0..3 is the aliased HOST-core
 * baseline (~16.5M) -- flipping roiRel between the correct value and 0 mid-run.
 * That inconsistency made a rank publish alternating send-time stamps and, rarely
 * (~4%), drove a downstream rendezvous cycle past 2^32 -> contention_sim "event
 * too far into the future". Caching the last valid device baseline keeps roiRel
 * consistent across transient cid-invalid windows. */
static uint64_t g_rankRoiBaseCache[MAX_THREADS] = {0};
/* (1.12.202) co-simulation launch causality: a thread-MPI rank's kernel launch completes on its host core at the
 * host's ROI-relative clock after its coherence flush and launch charges; its device kernel starts no earlier,
 * on the same time axis in its PE's cycles. Ranks that share a host core launch one after another, so the last
 * of them starts last. Noted at the doorbell (host clock, pending until the rank runs on its PE), then applied
 * once; g_cosimLaunchDevRel keeps the start (PE cycles on the ROI axis). */
static uint64_t g_cosimLaunchPendHost[MAX_THREADS] = {0};
static uint32_t g_cosimLaunchPendMHz[MAX_THREADS] = {0};
static uint64_t g_cosimLaunchDevRel[MAX_THREADS] = {0};

static inline uint64_t roiRelCycles(uint32_t tid) {
    uint64_t now = cores[tid] ? cores[tid]->getCycles() : 0;
    uint64_t base;
    if (g_cosim_mode) {
        uint32_t cid = (tid < MAX_THREADS) ? cids[tid] : tid;
        if (cid < zinfo->numCores) {
            base = mpi_roi_base_cyc[cid];
            if (tid < MAX_THREADS) g_rankRoiBaseCache[tid] = base;   // remember last valid
        } else if (tid < MAX_THREADS && g_rankRoiBaseCache[tid] != 0) {
            base = g_rankRoiBaseCache[tid];                          // reuse across invalid window
        } else {
            base = mpi_roi_base_cyc[tid];                            // pre-first-valid fallback
        }
    } else {
        base = mpi_roi_base_cyc[tid];   // device scope: unchanged, deterministic, bit-identical
    }
    return (now > base) ? (now - base) : 0;
}

/* Co-simulation: per-thread domain tracking and core-type masks */
enum SimDomain { DOMAIN_HOST = 0, DOMAIN_DEVICE = 1 };
static std::atomic<int> thread_domain[MAX_THREADS];    // default HOST

/* 1.9.27: the clock rate (MHz) of the core this thread is running on. Cycle
 * counts are only comparable between ranks whose clocks tick at the same rate,
 * so a timestamp published for another rank must carry its rate. In a coupled
 * system-scope run zinfo->freqMHz is max(all node freqs) -- the HOST clock --
 * while the device carries its own; a rank on a device PE must therefore not be
 * stamped with the global value. */
static inline uint32_t coreFreqMHzFor(uint32_t tid) {
    bool onDevice = (tid < MAX_THREADS &&
                     thread_domain[tid].load() == DOMAIN_DEVICE);
    if (onDevice && zinfo->hierarchy.nocBandwidthFreqMHz > 0)
        return zinfo->hierarchy.nocBandwidthFreqMHz;
    return zinfo->freqMHz;
}

/* Convert a cycle count from a source clock domain into this core's domain.
 * Same rate (or unknown source) is an exact no-op, which is every configuration
 * where host and device clocks coincide -- so this cannot move existing
 * results. */
static inline uint64_t cyclesFromDomain(uint64_t cycles, uint32_t srcFreqMHz,
                                        uint32_t dstFreqMHz) {
    if (srcFreqMHz == 0 || dstFreqMHz == 0 || srcFreqMHz == dstFreqMHz)
        return cycles;
    return (uint64_t)((double)cycles * (double)dstFreqMHz / (double)srcFreqMHz);
}

static bool thread_initialized[MAX_THREADS];            // false until ensureThreadInit

/* Thread-based MPI rank emulation active in THIS process (the only
 * exec-method MPI model since 1.8.3). Resolved ONCE at plugin init from the
 * internal launcher channel (PIMID_MPI_RANKS > 1) so hot paths never call
 * getenv; false in per-rank trace-gen processes (PIMID_MPI_RANK set), which
 * keep process-mode semantics. */
static bool g_mpi_thread_mode = false;
/* 1.12.18: single-process run priced with the thread-MPI
 * cut mechanism (PEMemoryInterface::singleProcCut); set at install. */
static bool g_spCut = false;
static bool threadMpiMode() { return g_mpi_thread_mode; }
/* 1.11.19 (D4): emulated MPI rank count, resolved once at install.
 * 1.11.62: the coherence flush no longer DIVIDES by this. Every
 * rank's arrival walks the caches itself and charges the delta it finds, so
 * D4's "the TOTAL is the working set once, independent of rank count" now
 * holds because every walk cleans, not because a footprint is cut into slices.
 * The flush path reads this only to say how many walks a reader should expect
 * (flushWalkersExpected). */
static uint32_t g_mpi_rank_count = 1;

/* 1.8.4 co-sim ROI window (defect #14): population of device workers in the
 * CURRENT window, and whether the window has been closed by the opener's
 * roi_end. The opener (rank 0 / OMP master) counts 1 at ROI_BEGIN; every
 * MPI rank that lazily migrates in counts 1; each migrate-out decrements.
 * Stats freeze when the population drains to ZERO after the close -- the
 * opener's roi_end alone must not truncate the other ranks' compute tails.
 * OMP workers born inside the window are NOT counted: the master's own
 * out-migration drains the population exactly as before (OMP unchanged). */
static std::atomic<int> g_deviceWorkers{0};
static std::atomic<bool> g_roiClosing{false};
/* (1.12.170): co-simulation thread-MPI ranks that have entered the device window. Rank 0's roi_end closes the window
 * (g_roiClosing) but a rank that has not yet run its kernel still enters it, at its next block or barrier; the
 * window drains only when every rank has entered and left. Until then a rank whose turn came after rank 0's
 * roi_end ran its kernel on its host core (its own scratchpad DMA then had no device PE to run on). */
static bool g_rankEntered[MAX_THREADS] = {false};
static std::atomic<uint32_t> g_ranksEnteredN{0};
static inline void markRankEntered(uint32_t tid) {
    if (tid < MAX_THREADS && !g_rankEntered[tid]) { g_rankEntered[tid] = true; g_ranksEnteredN.fetch_add(1); }
}

/* 1.11.97: the DEVICE-scope thread-MPI ROI
 * ends at the LAST rank's roi_end, not the opener's.
 *
 * What it did before: every MPI kernel calls zsim_roi_begin/zsim_roi_end on
 * rank 0 only (benchmarks/pim_kernels/x/x_mpi.c, benchmarks/host/x/
 * x_message_passing.c), so g_roiRefCount is 1 and, outside co-sim, the
 * opener's roi_end froze the stats and requested termination on the spot
 * while ranks 1..N-1 were still in their compute (the serial weave keeps
 * them within about a phase of rank 0, and unbalanced kernels -- bfs,
 * spmv_csr -- much further). Co-sim with offload already waited: its
 * window drains on g_deviceWorkers at the closing barrier (above).
 *
 * The workloads do not mark ranks 1..N-1's ends; the closing MPI_Barrier
 * that follows rank 0's roi_end in 12 of the 14 MPI kernels is where every
 * rank's kernel ends in its own program order. In thread mode the barrier
 * first issues MPI_TIME at the rank's ARRIVAL (before it parks in the
 * frozen-clock wait), so arrivals are counted there: when the N-th arrival
 * of a barrier generation lands and the opener's roi_end has already
 * happened (it precedes the opener's own arrival in program order, so it
 * cannot be missed), every rank has finished its kernel and every core
 * still shows its own arrival clock. That instant is the end of the device
 * ROI: the span is the last rank's end, and no rank's cycles include the
 * barrier wait. A barrier generation cannot start counting before the
 * previous one completes (a rank re-enters only after the release), so the
 * counter is reset at each N-th arrival.
 *
 * Kernels with no barrier after roi_end (bfs_mpi.c, bfs_message_passing.c)
 * never complete a closing generation; they fall back to the guest-exit dump
 * (plugin_exit), the same documented fallback the co-sim window uses, and
 * their stats then include the post-ROI tail. Ranks between their MPI_TIME
 * op and their COMM_BEGIN park at the freeze retire a few transport
 * instructions inside the window (mutex lock), a wall-order residue of tens
 * of instructions. */
static std::atomic<bool>     g_devRoiClosing{false};
static std::atomic<uint32_t> g_devBarArrivals{0};
static std::atomic<bool>     g_devRoiFrozen{false};
static inline bool devScopeLastRankRule() {
    return g_mpi_thread_mode && !g_cosim_mode && g_mpi_rank_count > 1;
}

/* 1.8.7 fully device-resident co-sim MPI ranks (ZERO migrations).
 *
 * Finalized model: the MPI ranks ARE the device PEs. The post-ROI inter-PE
 * collective (closing barrier + Reduce + Finalize) is device work executed ON
 * THE PE -- rank 0 collects on its PE; the host is only involved at final
 * readback. So NO rank ever migrates at window close (the 1.8.6/1.8.4 residual
 * device->host legs are all removed), and the tail cycles correctly STAY in the
 * PE's reported cycles. Zero migrations = zero race, by construction.
 *
 * The only added machinery is a RECEIPT: each rank records, IN ITS OWN THREAD
 * CONTEXT (plain per-tid array writes, no locks, no scheduler calls), a TAIL
 * MARKER = its PE cycle count at its closing-barrier op (uniform for all ranks,
 * INCLUDING rank 0 -- see below), plus the PE cid. At the termination dump,
 * recordProtocolTailStats() sets g_mpiProtocolTailCyc[cid] = final PE cycles -
 * surfaced as the per-PE 'protocolTail' visibility stat. No ledger move. */
static uint64_t g_tailMarker[MAX_THREADS]   = {0};   // PE cycles at close (post-ADVANCE)
static uint32_t g_tailDeviceCid[MAX_THREADS];         // PE cid at close
static bool     g_tailMarked[MAX_THREADS]   = {false};
static CoreActivityMark g_tailAct[MAX_THREADS];      // (1.12.181): the PE's activity counters at the marker
/* (1.12.288): a cache-based device element's traffic in the tail is outside the priced window too: what its misses send on is
 * in no interface counter from the marker on, and the private levels' counters are taken at the marker and reported as
 * they stood, as its activity is. A level one bank per element of the node holds this element's own; a shared level (fewer
 * banks) sums the node's elements, and its counters stay as they ran. Counters only: the cache contents are not rewound. */
static g_vector<uint64_t> g_tailCacheMark[MAX_THREADS];
static g_vector<Stat*> pimidPrivateCacheStats(uint32_t cid) {
    g_vector<Stat*> out;
    for (uint32_t nd = 0; nd < zinfo->nodeMap.numNodes && nd < 16; nd++) {
        const auto& n = zinfo->nodeMap.nodes[nd];
        if (n.role == 0 || cid < n.coreStart || cid >= n.coreEnd) continue;
        const size_t nl = strlen(n.name);
        for (uint32_t i = 0; i < zinfo->rootStat->size(); i++) {
            AggregateStat* g = zinfo->rootStat->get(i)->asAggregate();
            if (!g || strncmp(g->name(), n.name, nl) || g->name()[nl] != '_' || g->size() != n.coreEnd - n.coreStart) continue;
            AggregateStat* b = g->get(cid - n.coreStart)->asAggregate();
            if (b && strstr(b->desc(), "ache stats")) out.push_back(b);   // "Cache stats", "Filter cache stats"
        }
    }
    return out;
}

/* Record a rank's post-ROI tail marker in its own thread context: the device
 * PE cycle count at the instant the window closes for this rank. No locks, no
 * scheduler calls -- just per-tid array writes. */
static inline void recordTailMarker(uint32_t tid) {
    if (tid >= MAX_THREADS || !thread_initialized[tid]) return;
    uint32_t cid = cids[tid];
    if (cid < zinfo->numCores && zinfo->cores[cid]) {
        g_tailMarker[tid]    = zinfo->cores[cid]->getCycles();
        g_tailDeviceCid[tid] = cid;
        g_tailMarked[tid]    = true;
        /* (1.12.181): the tail is outside the priced window. Its cycles leave through the protocolTail
         * receipt; its activity now leaves too: the PE's counters are taken here and reported as they stood
         * (recordProtocolTailStats), and its memory accesses from here on are in none of the interface's ROI
         * counters (pe_memory_interface.h, g_peTailRun). */
        zinfo->cores[cid]->markActivity(g_tailAct[tid]);
        if (zinfo->cores[cid]->pimidCacheDevice) {   // (1.12.288)
            g_tailCacheMark[tid].clear();
            for (Stat* s : pimidPrivateCacheStats(cid)) s->tailMark(g_tailCacheMark[tid]);
        }
        if (g_cosim_mode) {   // (1.12.225): the arrival is a lower bound of the ROI end; the replays keep the window counters' increments from it
            const uint64_t b = zinfo->cores[cid]->getRoiBaseCycle();
            const uint64_t v = zinfo->cores[cid]->pimidCacheDevice ? PEMemoryInterface::roiRelOf(cid, g_tailMarker[tid])   // (1.12.287): see the cut's rr
                                                                   : ((g_tailMarker[tid] > b) ? g_tailMarker[tid] - b : 0);
            if (zinfo->dramReplay) zinfo->dramReplay->noteCloseCandidate(v);
            if (zinfo->hostDramReplay) zinfo->hostDramReplay->noteCloseCandidate(v);
        }
        g_peTailRun[cid]     = true;
    }
}

/* Defined below (cost model helpers); used by the kernel-entry migration in
 * handleMpiMagicOp, which precedes them in this file. */
static void chargeCoherenceFlush(uint32_t tid);
static void chargeLaunchCost(uint32_t tid);
static void drainHostCharges(uint32_t tid);

/* Serializes the 1.8.4 window migrations. A barrier release wakes ALL ranks
 * at once and every earlier caller of the charge+leave/finish+re-init
 * sequence (roi_begin/roi_end/WORK markers) was a single thread -- the
 * concurrent stampede corrupted the process heap (glibc unaligned-tcache
 * abort, v184 rounds 3-4). Two events per rank per run: serializing is
 * free. */
static std::mutex g_migrateMutex;
static g_vector<bool> host_mask;     // true for OOO cores
static g_vector<bool> device_mask;   // true for ALU cores
/* (1.12.287): an in-order / out-of-order core of a device node (cache-based device element) in a co-simulation; such a core
 * runs on the global axis like a host core, but it is a device core: the offload window, the run time, the network's
 * element list and its memory interface are the device's */
static g_vector<bool> g_cacheDevice;
static std::atomic<uint64_t> offload_count{0};
/* (g_cosim_mode is defined earlier, near mpi_roi_base_cyc, so roiRelCycles can
 * scope the tid/cid baseline correction to co-sim.) */
/* NO_OFFLOAD baseline knob (PIMID_COSIM_NO_OFFLOAD=1, read once at init). In a
 * co-sim (system-scope) run the ROI/WORK magic ops become STAT-ONLY: threads
 * never migrate to the device domain, no bridge/PCIe transfer latency is
 * charged, and no offload_count-driven device pricing happens. The workload
 * runs on the host cores end to end; ROI begin/end still delimit the measured
 * region (baseline stat snapshot + termination) exactly as when the knob is
 * OFF. This yields the host-only baseline cells (1/4/16 OOO host cores running
 * the unmodified OMP/MPI kernels) from the SAME binary. */
static bool g_cosim_no_offload = false;
/* A thread-MPI run whose ranks all run on the host cores (a no-offload baseline) ends its ROI the way a device-scope
 * run does (devScopeLastRankRule): rank 0's roi_end marks the ROI as closing, and the last rank's arrival at the
 * next barrier ends it, so every rank's kernel is inside. The kernels call roi_end on rank 0 just before their
 * closing barrier; ending the ROI there left out whatever the other ranks still had to do (a 16-rank stream_triad
 * baseline: ranks 1-15 had executed 86 % to 100 % of their kernel instructions). */
static inline bool hostRankLastRankRule() {
    return g_mpi_thread_mode && g_cosim_mode && g_cosim_no_offload && g_mpi_rank_count > 1;
}
/* System mode: the guest kernel runs the ranks, and the message-passing runtime's ops are not handled under it, so the
 * last rank's barrier arrival that ends the ROI under these rules is never seen; the ROI then ran on to the dump at the
 * guest's power-off, whose instruction count follows the host's timing of the shutdown. There the ROI ends at rank 0's
 * roi_end, the program's own marker (the kernels call it after their last collective). */
static inline bool lastRankRule() { return !g_sysMode && (devScopeLastRankRule() || hostRankLastRankRule()); }

/* 1.12.18 (run time = elapsed wall clock): the
 * ROI's elapsed time on the global clock (zinfo->roiWall, see zsim.h). A
 * stamp is the phase clock plus the stamping core's offset in its phase --
 * PEMemoryInterface::phaseStamp, the axis the DRAM replay records on -- so
 * a serial run's elapsed time equals its core's cycles exactly and a
 * blocked shared-memory thread's wait is inside it. */
static inline uint64_t roiWallStamp(uint32_t tid) {
    const uint64_t pl = zinfo->phaseLength > 0 ? zinfo->phaseLength : 10000;
    /* system mode: the stamping CPU's own clock, its elapsed time (OOOCore::pimidElapsed), which never lies before the
     * phase clock and may run past the phase's end */
    if (g_sysMode && tid < MAX_THREADS && thread_initialized[tid] && cids[tid] < zinfo->numCores && zinfo->cores[cids[tid]])
        return std::max<uint64_t>((uint64_t)zinfo->numPhases * pl, zinfo->cores[cids[tid]]->getCycles());
    uint64_t off = 0;
    if (tid < MAX_THREADS && thread_initialized[tid]) {
        uint32_t cid = cids[tid];
        if (cid < zinfo->numCores && zinfo->cores[cid]) {
            Core* co = zinfo->cores[cid];
            /* (1.12.277): a device element's offset in its phase, on the phase clock (zsim.h) */
            if (pimidClkScaled() && co->pimidDeviceGrid()) off = pimidDevToHost(pimidDevPhaseCycles(co->getCycles()));   // (1.12.283): every device-grid core; (1.14.0): exact
            else off = co->getCycles() % pl;
        }
    }
    return (uint64_t)zinfo->numPhases * pl + off;
}
/* 1.12.18 (sync to waker): a release stamp per
 * futex word. FUTEX_WAKE-class ops stamp the word(s) with the waker's clock
 * at the syscall; a FUTEX_WAIT-class op that returns 0 (woken) syncs the
 * waiter's clock to the stamp of the word it waited on, at its next Join.
 * Only device PEs stamp and sync (Core::wakeStampable): their clocks are
 * their own timelines; the host cores re-base to the global phase clock on
 * join already. 1.12.21: the in-order / OOO cores
 * stamp and sync as well, in their own table (clkStampPut below): a waiter
 * that rejoins inside the phase of its wake still resumes no earlier than
 * the release. A requeued waiter (FUTEX_CMP_REQUEUE / WAKE_OP) syncs to
 * the requeue/wake-op stamp on its original word -- a lower bound on the
 * release it was finally woken by. futex_waitv (449) is not tracked (its
 * words live in a guest array); none of the shipped kernels' runtimes use
 * it under the guest glibc (the diagnosis saw only nr 202). Thread-MPI
 * (g_mpi_thread_mode) is left out: its ranks' waits are modelled by the
 * transport (frozen-clock waits, the rendezvous re-places the clock from
 * deterministic arithmetic, roiWall source 2 = the ranks' own clocks); a
 * futex-driven jump there would make rank time wall-dependent. */
static const uint32_t kWakeSlots = 8192;   // power of two
struct WakeStampSlot { uint64_t addr; uint64_t cyc; uint64_t org; uint32_t cid; uint32_t gen; };   // 1.12.18: org = the waker's ROI origin (single-process cut); (1.12.206): cid, gen
/* (1.12.206) the single-process cut's origin generation: bumped at every roi_begin that sets the PEs' origins. A release
 * stamped in an older generation carries its releaser's origin on the axis before that ROI; the waiter that applies
 * it takes the releaser core's present origin instead (the clock is the releaser's, so is its origin -- on this
 * ROI's axis). Before, a release stamped just before roi_begin (origin 0) and applied after it put the waiter's
 * ROI-relative clock at its absolute clock. */
static std::atomic<uint32_t> g_spOrgGen{0};
static WakeStampSlot g_wakeStamp[kWakeSlots];
static std::mutex g_wakeMu;
static uint64_t g_waitWord[MAX_THREADS];          // armed FUTEX_WAIT word, 0 = none
static uint64_t g_wakeSyncTo[MAX_THREADS];        // pending sync target, 0 = none
static uint64_t g_wakeSyncOrg[MAX_THREADS];       // 1.12.18: the ROI origin of that target's clock
static uint32_t g_wakeSyncCid[MAX_THREADS], g_wakeSyncGen[MAX_THREADS];   // (1.12.206): the releaser's core and the stamp's generation
static std::atomic<uint64_t> g_wakeSyncN{0}, g_wakeSyncSkip{0}, g_wakeStampN{0}, g_wakeMissN{0};
static uint64_t g_roiWakeSyncN = 0, g_roiWakeSyncSkip = 0, g_roiWakeStampN = 0, g_roiWakeMissN = 0;
static inline uint32_t wakeSlotOf(uint64_t a) { return (uint32_t)((a >> 2) * 0x9E3779B97F4A7C15ull >> 51) & (kWakeSlots - 1); }
static void wakeStampPut(uint64_t addr, uint64_t cyc, uint64_t org = 0, uint32_t cid = ~0u) {
    if (!addr) return;
    std::lock_guard<std::mutex> g(g_wakeMu);
    WakeStampSlot& s = g_wakeStamp[wakeSlotOf(addr)];
    s.addr = addr; s.cyc = cyc; s.org = org;   // the latest release on this word (a collision evicts: no sync, never a wrong one)
    s.cid = cid; s.gen = g_spOrgGen.load(std::memory_order_relaxed);   // (1.12.206)
    g_wakeStampN.fetch_add(1, std::memory_order_relaxed);
}
/* 1.12.21: the in-order / OOO cores (lock clock
 * domain 1: host cores, and device PEs of those models) stamp and sync too,
 * in their OWN table (their raw clock is on the global phase axis, not
 * comparable with an ALU PE's own timeline; a separate table also leaves the
 * ALU PEs' stamps and collisions exactly as they were). rel = the waker's
 * ROI-relative clock at the release (single-process cut), the origin the
 * waiter takes with the clock. */
struct ClkStampSlot { uint64_t addr; uint64_t cyc; uint64_t rel; uint32_t cid; uint32_t gen; uint64_t mk; };   // (1.12.206): cid, gen; (1.14.72): mk
static ClkStampSlot g_clkStamp[kWakeSlots];
/* (1.14.72) simulation.ooo_replay: core: a release and an arrival at a barrier are marks in the cores' records (uop_line.h), so that a wait takes the time the other core has in the
 * replay, not the one it was charged. ~0: no record is kept */
static OOOCore* uopCore(uint32_t cid) { const auto& a = uop_line::all(); return cid < a.size() && a[cid] ? zinfo->cores[cid]->asOOOCore() : nullptr; }
static uint64_t uopMarkOf(uint32_t cid) { OOOCore* o = uopCore(cid); return o ? o->uopMark() : ~0ull; }
static uint64_t g_clkSyncMk[MAX_THREADS];
static uint32_t g_waitDom[MAX_THREADS];           // the waiter's clock domain (2 = ALU PE table, 1 = clk table)
static uint64_t g_clkSyncTo[MAX_THREADS], g_clkSyncRel[MAX_THREADS];
static uint32_t g_clkSyncCid[MAX_THREADS], g_clkSyncGen[MAX_THREADS];   // (1.12.206): the releaser's core and the stamp's generation
static void clkStampPut(uint64_t addr, uint64_t cyc, uint64_t rel, uint32_t cid = ~0u, uint64_t mk = ~0ull) {
    if (!addr) return;
    std::lock_guard<std::mutex> g(g_wakeMu);
    ClkStampSlot& s = g_clkStamp[wakeSlotOf(addr)];
    s.addr = addr; s.cyc = cyc; s.rel = rel; s.mk = mk;
    s.cid = cid; s.gen = g_spOrgGen.load(std::memory_order_relaxed);   // (1.12.206)
    g_wakeStampN.fetch_add(1, std::memory_order_relaxed);
}
static bool clkStampGet(uint64_t addr, uint64_t& cyc, uint64_t& rel, uint32_t* cid = nullptr, uint32_t* gen = nullptr, uint64_t* mk = nullptr) {
    std::lock_guard<std::mutex> g(g_wakeMu);
    const ClkStampSlot& s = g_clkStamp[wakeSlotOf(addr)];
    if (s.addr != addr) return false;
    cyc = s.cyc; rel = s.rel; if (mk) *mk = s.mk;
    if (cid) *cid = s.cid;
    if (gen) *gen = s.gen;   // (1.12.206)
    return true;
}
static inline uint64_t clkRelOf(uint32_t cid, uint64_t raw) {   // the ROI-relative clock a domain-1 release carries
    if (cid < zinfo->numCores && zinfo->cores[cid]) raw = zinfo->cores[cid]->pimidClkIn(raw);   // (1.12.288): lockClock is on the global axis (core.h)
    return (g_spCut && zinfo->hierarchy.mpiNocBaselined) ? PEMemoryInterface::cutRoiRel(cid, raw) : 0;
}
static bool wakeStampGet(uint64_t addr, uint64_t& cyc, uint64_t* org = nullptr, uint32_t* cid = nullptr, uint32_t* gen = nullptr) {
    std::lock_guard<std::mutex> g(g_wakeMu);
    const WakeStampSlot& s = g_wakeStamp[wakeSlotOf(addr)];
    if (s.addr != addr) return false;
    cyc = s.cyc; if (org) *org = s.org;
    if (cid) *cid = s.cid;
    if (gen) *gen = s.gen;   // (1.12.206)
    return true;
}
/* (1.14.70) A barrier opens when the last core has arrived in simulated time. The cores' clocks run apart within a phase: the core that
 * arrives last on the host, and wakes the others, need not be the one with the latest clock. Stamped with its clock, the release let the
 * others go on before a sleeper had reached the barrier on its own clock (an OpenMP worker left the pool's barrier, and began the next
 * parallel loop, before the master handed it out).
 *   arrival: a thread's last change of a word by an atomic instruction (the barrier's counter), kept when it goes to sleep on another
 *     word;
 *   release: a wake of all sleepers by a thread whose own last such change was of the same counter: its clock moves on by what the latest
 *     arrival lies behind its own arrival (as if it had waited at the counter), before it stamps the word.
 * Arrivals are compared on the region's clock (clkRelOf): the raw clock of an in-order / out-of-order core also holds the jump to the
 * phase's start at a join. Such a core books the wait as waiting, which its region clock leaves out, so it takes the later region time
 * over (clkAdoptRel), as a woken core does; an ALU element's region clock moves with its own.
 * A lock's hand-over (wakes one), a condition's broadcast and a lazy initialization (no common counter) are left alone. The atomic
 * instructions have a callback of their own (barAtomicCb): it also sees the OpenMP library's code where that is priced as runtime
 * primitives and not run on the element (simulation.pim_runtime). */
struct BarArrival { uint32_t cid, dom; uint64_t word, clk, rel; uint32_t gen; uint64_t mk; };
static std::unordered_map<uint64_t, std::vector<BarArrival>> g_barArr;   // futex word -> who sleeps on it (g_wakeMu)
static uint64_t g_rmwWord[MAX_THREADS], g_rmwClk[MAX_THREADS], g_rmwRel[MAX_THREADS]; static uint32_t g_rmwGen[MAX_THREADS];   // the thread's last atomic change: the word, its core's clock, that on the region's axis, the axis (g_spOrgGen)
static uint64_t g_rmwMk[MAX_THREADS]; static uint32_t g_rmwCid[MAX_THREADS];   // (1.14.72): that point of the core's record; the core
static inline uint64_t rmwMkOn(uint32_t tid, uint32_t cid) { return g_rmwCid[tid] == cid ? g_rmwMk[tid] : ~0ull; }   // the thread has moved since: no mark
static inline uint64_t barRelOf(uint32_t cid, uint64_t raw) { return (g_spCut && zinfo->hierarchy.mpiNocBaselined) ? clkRelOf(cid, raw) : raw; }
static std::atomic<uint64_t> g_barN{0}, g_barCyc{0}; static uint64_t g_roiBarN = 0, g_roiBarCyc = 0;
static bool barLast() { static const bool on = []{ const char* e = getenv("PIMID_BARRIER_LAST"); return !e || atoi(e) != 0; }(); return on; }
static void noteCoreWait(uint32_t cid, uint64_t sk);
static void barArrive(uint32_t tid, uint32_t cid, uint64_t word) {
    if (!barLast() || !g_rmwWord[tid] || g_rmwWord[tid] == word) return;
    std::lock_guard<std::mutex> g(g_wakeMu);
    auto& v = g_barArr[word];
    for (BarArrival& a : v) if (a.cid == cid) { a = BarArrival{cid, zinfo->cores[cid]->lockClockDomain(), g_rmwWord[tid], g_rmwClk[tid], g_rmwRel[tid], g_rmwGen[tid], rmwMkOn(tid, cid)}; return; }
    v.push_back(BarArrival{cid, zinfo->cores[cid]->lockClockDomain(), g_rmwWord[tid], g_rmwClk[tid], g_rmwRel[tid], g_rmwGen[tid], rmwMkOn(tid, cid)});
}
static void barRelease(uint32_t tid, uint32_t cid, uint64_t word, uint64_t val) {
    if (!barLast()) return;
    std::vector<BarArrival> v;
    { std::lock_guard<std::mutex> g(g_wakeMu); auto p = g_barArr.find(word); if (p == g_barArr.end()) return; v.swap(p->second); g_barArr.erase(p); }
    const uint64_t ctr = g_rmwWord[tid];
    if ((uint32_t)val <= 1 || !ctr || ctr == word) return;
    Core* co = zinfo->cores[cid]; const uint32_t dom = co->lockClockDomain(), gen = g_rmwGen[tid];
    uint64_t lastRaw = 0, lastRel = 0;   // an arrival before this region began (another axis) is not later than one in it
    for (const BarArrival& a : v) if (a.cid != cid && a.word == ctr && a.dom == dom && a.gen == gen) { lastRaw = std::max(lastRaw, a.clk); lastRel = std::max(lastRel, a.rel); }
    OOOCore* const o = uopCore(cid);   // (1.14.72): in the replay another arrival may be the latest, so its record takes them all
    if (lastRel <= g_rmwRel[tid] && !o) return;
    const uint64_t need = lastRel > g_rmwRel[tid] ? lastRel - g_rmwRel[tid] : 0, raw = co->lockClock(), rel = barRelOf(cid, raw) + need;
    const uint64_t step = !need ? 0 : dom == 1 ? std::max(pimidDevToHost(need), lastRaw > g_rmwClk[tid] ? lastRaw - g_rmwClk[tid] : 0) : need;   // on the clock's own axis; the sleepers' raw clocks do not lie behind the release
    const uint64_t to = raw + step;
    if (o) { std::vector<std::pair<uint32_t, uint64_t>> who; for (const BarArrival& a : v) if (a.cid != cid && a.word == ctr && a.dom == dom && a.gen == gen) who.emplace_back(a.cid, a.mk); if (!who.empty()) o->uopJoin(who, rmwMkOn(tid, cid)); }
    const uint64_t sk = need ? co->syncToWaker(dom == 1 ? co->pimidClkIn(to) : to) : 0;
    if (o) o->uopJoined();
    if (!need) return;
    const bool cut = g_spCut && zinfo->hierarchy.mpiNocBaselined;
    if (dom == 1 && cut) PEMemoryInterface::clkAdoptRel(cid, rel);
    noteCoreWait(cid, sk);
    if (sk) { g_barN.fetch_add(1, std::memory_order_relaxed); g_barCyc.fetch_add(need, std::memory_order_relaxed); }
}
/* futex op classes (cmd = op & 0x7f: FUTEX_PRIVATE_FLAG 128 and
 * FUTEX_CLOCK_REALTIME 256 masked off) */
static void wakeSyncOnFutexEntry(uint32_t tid, uint32_t cid, uint64_t uaddr, uint64_t op, uint64_t uaddr2, uint64_t val) {
    if (g_mpi_thread_mode) return;   // the transport models thread-MPI waits (see above)
    if (tid < MAX_THREADS && cid < zinfo->numCores && zinfo->cores[cid] && zinfo->cores[cid]->lockClockDomain()) {   // (1.14.70)
        const uint32_t c7 = (uint32_t)(op & 0x7f);
        if (c7 == 1 || c7 == 10) barRelease(tid, cid, uaddr, val); else if (c7 == 0 || c7 == 9) barArrive(tid, cid, uaddr);
    }
    /* 1.12.18: a single-process thread entering a futex
     * WAIT is SLEEPING: its core is QUIESCENT (exempt from the consistent cut)
     * until the thread joins again (Join). */
    if (g_spCut && cid < MAX_THREADS) {
        const uint32_t c7 = (uint32_t)(op & 0x7f);
        if (c7 == 0 || c7 == 9 || c7 == 6 || c7 == 11 || c7 == 13) {
            uint32_t a = 0;
            g_coreRoiState[cid].compare_exchange_strong(a, 1);
        }
    }
    if (tid < MAX_THREADS && cid < zinfo->numCores && zinfo->cores[cid] && !zinfo->cores[cid]->wakeStampable() &&
        zinfo->cores[cid]->lockClockDomain() == 1) {   // 1.12.21: in-order / OOO core
        Core* co = zinfo->cores[cid];
        const uint64_t raw = co->lockClock();
        switch ((uint32_t)(op & 0x7f)) {
            case 1: case 10: case 7:
                clkStampPut(uaddr, raw, clkRelOf(cid, raw), cid, uopMarkOf(cid)); break;
            case 3: case 4: case 5: case 12:
                { const uint64_t mk = uopMarkOf(cid); clkStampPut(uaddr, raw, clkRelOf(cid, raw), cid, mk);
                clkStampPut(uaddr2, raw, clkRelOf(cid, raw), cid, mk); } break;
            case 0: case 9: case 6: case 11: case 13:
                g_waitWord[tid] = uaddr; g_waitDom[tid] = 1; break;
            default: break;
        }
        return;
    }
    if (tid >= MAX_THREADS || cid >= zinfo->numCores || !zinfo->cores[cid] || !zinfo->cores[cid]->wakeStampable()) return;
    if (tid < MAX_THREADS) g_waitDom[tid] = 2;   // 1.12.19
    const uint32_t cmd = (uint32_t)(op & 0x7f);
    switch (cmd) {
        case 1: case 10: case 7:          // WAKE, WAKE_BITSET, UNLOCK_PI
            wakeStampPut(uaddr, zinfo->cores[cid]->getCycles(), PEMemoryInterface::spOriginOf(cid), cid); break;
        case 3: case 4: case 5: case 12:  // REQUEUE, CMP_REQUEUE, WAKE_OP, CMP_REQUEUE_PI
            wakeStampPut(uaddr, zinfo->cores[cid]->getCycles(), PEMemoryInterface::spOriginOf(cid), cid);
            wakeStampPut(uaddr2, zinfo->cores[cid]->getCycles(), PEMemoryInterface::spOriginOf(cid), cid); break;
        case 0: case 9: case 6: case 11: case 13:   // WAIT, WAIT_BITSET, LOCK_PI, WAIT_REQUEUE_PI, LOCK_PI2
            g_waitWord[tid] = uaddr; break;
        default: break;
    }
}
static void wakeSyncOnFutexReturn(uint32_t tid, int64_t ret) {
    if (tid >= MAX_THREADS) return;
    const uint64_t w = g_waitWord[tid];
    if (!w) return;
    g_waitWord[tid] = 0;
    if (ret != 0) return;   // EAGAIN/ETIMEDOUT/EINTR: not woken, nothing to sync to
    if (g_waitDom[tid] == 1) {   // 1.12.21: an in-order / OOO waiter
        uint64_t c = 0, rel = 0, mk = ~0ull; uint32_t rc = ~0u, rg = 0;
        if (clkStampGet(w, c, rel, &rc, &rg, &mk)) { if (c > g_clkSyncTo[tid]) { g_clkSyncTo[tid] = c; g_clkSyncMk[tid] = mk; g_clkSyncRel[tid] = rel; g_clkSyncCid[tid] = rc; g_clkSyncGen[tid] = rg; } }
        else g_wakeMissN.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint64_t c = 0, org = 0; uint32_t rc = ~0u, rg = 0;
    if (wakeStampGet(w, c, &org, &rc, &rg)) { if (c > g_wakeSyncTo[tid]) { g_wakeSyncTo[tid] = c; g_wakeSyncOrg[tid] = org; g_wakeSyncCid[tid] = rc; g_wakeSyncGen[tid] = rg; } }
    else g_wakeMissN.fetch_add(1, std::memory_order_relaxed);
}
/* (1.14.37) a core moved forward to another's release: the replays note the wait (DramEpochReplay::heldEnd) */
static void noteCoreWait(uint32_t cid, uint64_t sk) {
    if (!sk) return;
    if (zinfo->dramReplay) zinfo->dramReplay->noteWait(cid, sk);
    if (zinfo->hostDramReplay && zinfo->hostDramReplay != zinfo->dramReplay) zinfo->hostDramReplay->noteWait(cid, sk);
}

static void wakeSyncApply(uint32_t tid, uint32_t cid) {
    if (tid < MAX_THREADS && g_clkSyncTo[tid]) {   // 1.12.21: an in-order / OOO waiter takes its waker's clock and origin
        const uint64_t t = g_clkSyncTo[tid];
        uint64_t rel = g_clkSyncRel[tid];
        if (g_clkSyncGen[tid] != g_spOrgGen.load(std::memory_order_relaxed) && g_clkSyncCid[tid] < zinfo->numCores)
            rel = clkRelOf(g_clkSyncCid[tid], t);   // (1.12.206): released before this ROI: on its axis now
        g_clkSyncTo[tid] = 0;
        if (cid < zinfo->numCores && zinfo->cores[cid] && !zinfo->cores[cid]->wakeStampable() && zinfo->cores[cid]->lockClockDomain() == 1) {
            if (OOOCore* o = uopCore(cid)) o->uopWait(g_clkSyncCid[tid], g_clkSyncMk[tid]);   // (1.14.72)
            const uint64_t sk = zinfo->cores[cid]->syncToWaker(zinfo->cores[cid]->pimidClkIn(t));   // (1.12.288): a global-axis release (core.h)
            noteCoreWait(cid, sk);
            if (sk) { g_wakeSyncN.fetch_add(1, std::memory_order_relaxed); g_wakeSyncSkip.fetch_add(sk, std::memory_order_relaxed); }
            if (sk && g_spCut && zinfo->hierarchy.mpiNocBaselined) PEMemoryInterface::clkAdoptRel(cid, rel);
        }
    }
    if (tid >= MAX_THREADS || !g_wakeSyncTo[tid]) return;
    const uint64_t t = g_wakeSyncTo[tid];
    g_wakeSyncTo[tid] = 0;
    if (cid >= zinfo->numCores || !zinfo->cores[cid] || !zinfo->cores[cid]->wakeStampable()) return;
    const uint64_t sk = zinfo->cores[cid]->syncToWaker(t);
    noteCoreWait(cid, sk);
    if (sk) { g_wakeSyncN.fetch_add(1, std::memory_order_relaxed); g_wakeSyncSkip.fetch_add(sk, std::memory_order_relaxed); }
    uint64_t org = g_wakeSyncOrg[tid];
    if (g_wakeSyncGen[tid] != g_spOrgGen.load(std::memory_order_relaxed) && g_wakeSyncCid[tid] < zinfo->numCores)
        org = PEMemoryInterface::spOriginOf(g_wakeSyncCid[tid]);   // (1.12.206): woken before this ROI's baseline: the waker's present origin
    if (sk && g_spCut && zinfo->hierarchy.mpiNocBaselined) PEMemoryInterface::spSetOrigin(cid, org);   // 1.12.18: the clock is the waker's, so is its origin
}
/* 1.12.18 (model the lock word): lock handoffs.
 * Sync to waker (above) carries a release only through a futex wake; on a
 * lightly loaded host a contended lock is taken by spinning (CAS/XCHG in user
 * space) without any futex sleep, no handoff was seen, and critical sections
 * overlapped in simulated time (host-load dependent run times). The lock word
 * is now modelled. Atomic read-modify-writes are found at translation time
 * (isAtomicRmw: a LOCK prefix, or XCHG with a memory operand) and tagged
 * (lock_rmw_tag); their mem callbacks deliver the value read and the value
 * written (QEMU reports both halves of an atomic, R then W). Per word (a
 * small hash table holding only words an atomic RMW has CHANGED):
 *   acquire: an atomic RMW that changes the word from its free value while
 *     no thread holds it -> holder := this thread; if the last release was
 *     by ANOTHER thread on the same clock domain (Core::lockClockDomain) and
 *     wrote the value this RMW read, the acquirer's clock := max(own,
 *     release time) (Core::syncToLock: re-based like syncToWaker). The free
 *     value is learned from the first changing RMW (its old value).
 *   release: the holder writes the free value back, by an atomic RMW (XCHG,
 *     LOCK DEC/ADD, CMPXCHG) or a plain store (a spin unlock 'movl $1') ->
 *     stamp (thread, domain, clock, value); holder := none.
 *   anything else (contention marks like libgomp's -1, counter updates, a
 *     failed CAS) changes nothing. An atomic counter therefore never syncs:
 *     its first update makes the first updater the holder and it never
 *     returns to the free value by the holder. A thread re-taking its own
 *     lock never syncs (serial runs are untouched).
 * Conservative and cheap: a table miss or collision (evict) loses a sync,
 * never makes a wrong one; a plain store costs one relaxed load (g_lockKey
 * filter) unless an atomic RMW has touched a word with that address. If an
 * acquirer's callback runs before its releaser's (the two atomics raced on
 * the host) the acquire is taken without a sync and counted (races).
 * Thread-MPI is left out (as for sync to waker): its ranks' clocks are placed
 * by the transport from deterministic arithmetic (frozen-clock waits,
 * rendezvous), and the MPI shim's own atomics are host-schedule driven, so a
 * lock-word jump there would make rank time wall-dependent. Switch:
 * simulation.lock_sync (PIMID_LOCK_SYNC), default on. */
static bool g_lockSync = true;
static int lock_rmw_tag;   // mem-cb userdata of an atomic read-modify-write instruction
static const uint32_t kLockSlots = 4096;   // power of two
static const uint32_t kNoHolder = ~0u;
struct LockWord { uint64_t addr, freeVal, relVal, relClk, relOrg, relRel, relMk; uint32_t holder, relTid, relDom, relCid, relGen; bool relValid; };   // (1.12.206): relCid, relGen   // 1.12.21: relRel = a domain-1 releaser's ROI-relative clock   // 1.12.18: relOrg = the releaser's ROI origin
static LockWord g_lockWord[kLockSlots];
static std::atomic<uint64_t> g_lockKey[kLockSlots];   // lock-free filter for the plain-store path
static std::atomic<bool> g_lockAny{false};
static std::mutex g_lockMu;
static uint64_t g_rmwOld[MAX_THREADS];   // the R half of this thread's atomic RMW
static bool g_rmwHaveOld[MAX_THREADS];
static std::atomic<uint64_t> g_lockSyncN{0}, g_lockSyncSkip{0}, g_lockRelN{0}, g_lockAcqN{0}, g_lockRaceN{0};
static uint64_t g_roiLockSyncN = 0, g_roiLockSyncSkip = 0, g_roiLockRelN = 0, g_roiLockAcqN = 0, g_roiLockRaceN = 0;
static inline uint32_t lockSlotOf(uint64_t a) { return (uint32_t)((a >> 2) * 0x9E3779B97F4A7C15ull >> 52) & (kLockSlots - 1); }
static bool isAtomicRmw(const uint8_t* b, size_t n) {
    bool lock = false;
    size_t i = 0;
    for (; i < n; i++) {
        const uint8_t c = b[i];
        if (c == 0xf0) { lock = true; continue; }
        if (c == 0x66 || c == 0x67 || c == 0xf2 || c == 0xf3 || c == 0x26 || c == 0x2e ||
            c == 0x36 || c == 0x3e || c == 0x64 || c == 0x65) continue;
        break;
    }
    if (lock) return true;   // LOCK is only legal on a memory-destination RMW
    if (i < n && b[i] >= 0x40 && b[i] <= 0x4f) i++;   // REX
    return (i + 1 < n) && (b[i] == 0x86 || b[i] == 0x87) && ((b[i + 1] >> 6) != 3);   // XCHG r, m (always locked)
}
static inline uint64_t lockMemVal(qemu_plugin_meminfo_t info) {
    const qemu_plugin_mem_value v = qemu_plugin_mem_get_value(info);
    switch (v.type) {
        case QEMU_PLUGIN_MEM_VALUE_U8:  return v.data.u8;
        case QEMU_PLUGIN_MEM_VALUE_U16: return v.data.u16;
        case QEMU_PLUGIN_MEM_VALUE_U32: return v.data.u32;
        case QEMU_PLUGIN_MEM_VALUE_U64: return v.data.u64;
        default: return v.data.u128.low ^ (v.data.u128.high * 0x9E3779B97F4A7C15ull);   // CMPXCHG16B: equality only
    }
}
static inline Core* lockCoreOf(uint32_t tid) {
    if (tid >= MAX_THREADS || !thread_initialized[tid]) return nullptr;
    const uint32_t cid = cids[tid];
    if (cid >= zinfo->numCores || !zinfo->cores[cid] || !zinfo->cores[cid]->lockClockDomain()) return nullptr;
    return zinfo->cores[cid];
}
static void lockSyncApply(Core* c, uint64_t t, uint32_t cid = ~0u, uint64_t org = 0, uint64_t rel = 0) {
    const uint64_t sk = c->syncToLock(c->pimidClkIn(t)); noteCoreWait(cid, sk);   // (1.12.288): a global-axis release (core.h)
    if (sk) { g_lockSyncN.fetch_add(1, std::memory_order_relaxed); g_lockSyncSkip.fetch_add(sk, std::memory_order_relaxed); }
    if (sk && g_spCut && cid != ~0u && zinfo->hierarchy.mpiNocBaselined) {
        if (c->lockClockDomain() == 1) PEMemoryInterface::clkAdoptRel(cid, rel);   // 1.12.21: an in-order / OOO acquirer
        else PEMemoryInterface::spSetOrigin(cid, org);   // 1.12.18: the releaser's origin
    }
}
/* (1.14.70) the atomic instructions, for the barriers (barRelease). 2: one instruction reads and writes (QEMU reports both halves: a write that
 * changes nothing, a fence, does not count); 1: a store-exclusive; 0: none */
static int barAtomicKind(const uint8_t* b, size_t n) {
    if (peIsX86()) return isAtomicRmw(b, n) ? 2 : 0;
    if (n < 4) return 0;
    uint32_t w; memcpy(&w, b, 4);
    if (g_peIsa == peisa::ISA_RV64) { if ((w & 0x7f) != 0x2f) return 0; const uint32_t f = w >> 27; return f == 2 ? 0 : f == 3 ? 1 : 2; }   // LR; SC; AMO
    if (g_peIsa == peisa::ISA_AARCH64) {
        if ((w & 0x3FE00000) == 0x08000000 || (w & 0xBFE00000) == 0x88200000) return 1;   // STXR, STLXR; STXP, STLXP
        if ((w & 0x3FA07C00) == 0x08A07C00 || ((w & 0x3B200C00) == 0x38200000 && ((w >> 12) & 0xF) != 0xC)) return 2;   // CAS; LDADD .. SWP (not LDAPR, a load)
    }
    return 0;
}
static uint32_t getOrAssignTid(unsigned int vcpu_index);
static uint64_t g_barOld[MAX_THREADS]; static bool g_barHave[MAX_THREADS];
static void barAtomicCb(unsigned int vcpu_index, qemu_plugin_meminfo_t info, uint64_t vaddr, void* both) {
    if (!in_roi || g_sysMode || g_mpi_thread_mode || vcpu_index >= MAX_VCPUS || vcpu_is_internal[vcpu_index]) return;
    const uint32_t tid = getOrAssignTid(vcpu_index);
    if (tid >= MAX_THREADS) return;
    const bool st = qemu_plugin_mem_is_store(info);
    if (both) {
        if (!st) { g_barOld[tid] = lockMemVal(info); g_barHave[tid] = true; return; }
        if (!g_barHave[tid]) return;
        g_barHave[tid] = false;
        if (lockMemVal(info) == g_barOld[tid]) return;
    } else if (!st) return;
    if (Core* c = lockCoreOf(tid)) { g_rmwWord[tid] = vaddr; g_rmwClk[tid] = c->lockClock(); g_rmwRel[tid] = barRelOf(cids[tid], g_rmwClk[tid]); g_rmwGen[tid] = g_spOrgGen.load(std::memory_order_relaxed); g_rmwMk[tid] = uopMarkOf(cids[tid]); g_rmwCid[tid] = cids[tid]; }
}
/* the R and W halves of a tagged atomic RMW (after the access is timed) */
static void lockRmw(uint32_t tid, uint64_t addr, qemu_plugin_meminfo_t info) {
    if (!qemu_plugin_mem_is_store(info)) { g_rmwOld[tid] = lockMemVal(info); g_rmwHaveOld[tid] = true; return; }
    if (!g_rmwHaveOld[tid]) return;
    g_rmwHaveOld[tid] = false;
    const uint64_t oldv = g_rmwOld[tid], newv = lockMemVal(info);
    if (newv == oldv) return;   // no change (a fence 'lock or $0', a failed CAS on the locked value)
    Core* c = lockCoreOf(tid);
    if (!c) return;
    const uint32_t dom = c->lockClockDomain();
    uint64_t syncTo = 0, syncOrg = 0, syncRel = 0, syncMk = ~0ull; uint32_t syncCid = ~0u;
    {
        std::lock_guard<std::mutex> g(g_lockMu);
        const uint32_t s = lockSlotOf(addr);
        LockWord& w = g_lockWord[s];
        if (w.addr != addr) {   // first change seen (or a collision: evict) -- an acquire from oldv, nothing to sync to
            w.addr = addr; w.freeVal = oldv; w.holder = tid; w.relValid = false;
            g_lockKey[s].store(addr, std::memory_order_relaxed);
            g_lockAny.store(true, std::memory_order_relaxed);
            g_lockAcqN.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (w.holder == tid && newv == w.freeVal) {   // release by the holder
            w.relValid = true; w.relTid = tid; w.relDom = dom; w.relClk = c->lockClock(); w.relVal = newv;
            w.relOrg = PEMemoryInterface::spOriginOf(cids[tid]);
            w.relRel = (dom == 1) ? clkRelOf(cids[tid], w.relClk) : 0;   // 1.12.19
            w.relCid = cids[tid]; w.relGen = g_spOrgGen.load(std::memory_order_relaxed);   // (1.12.206)
            w.relMk = uopMarkOf(cids[tid]);
            w.holder = kNoHolder;
            g_lockRelN.fetch_add(1, std::memory_order_relaxed);
        } else if (oldv == w.freeVal && w.holder != tid) {   // acquire: took the word from its free value
            if (w.holder != kNoHolder) g_lockRaceN.fetch_add(1, std::memory_order_relaxed);   // its release callback is late
            else if (w.relValid && w.relTid != tid && w.relDom == dom && oldv == w.relVal) {
                syncTo = w.relClk; syncOrg = w.relOrg; syncRel = w.relRel; syncMk = w.relMk; syncCid = w.relCid;
                if (w.relGen != g_spOrgGen.load(std::memory_order_relaxed) && w.relCid < zinfo->numCores) {   // (1.12.206): released before this ROI
                    syncOrg = PEMemoryInterface::spOriginOf(w.relCid);
                    syncRel = (dom == 1) ? clkRelOf(w.relCid, w.relClk) : 0;
                }
            }
            w.holder = tid;
            g_lockAcqN.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (syncTo) { if (OOOCore* o = uopCore(cids[tid])) o->uopWait(syncCid, syncMk); lockSyncApply(c, syncTo, cids[tid], syncOrg, syncRel); }
}
/* a plain store: a release if it writes the free value of a word this thread holds */
static void lockStore(uint32_t tid, uint64_t addr, qemu_plugin_meminfo_t info) {
    const uint32_t s = lockSlotOf(addr);
    if (g_lockKey[s].load(std::memory_order_relaxed) != addr) return;   // the cheap filter
    Core* c = lockCoreOf(tid);
    if (!c) return;
    const uint64_t v = lockMemVal(info);
    std::lock_guard<std::mutex> g(g_lockMu);
    LockWord& w = g_lockWord[s];
    if (w.addr != addr || w.holder != tid || v != w.freeVal) return;
    w.relValid = true; w.relTid = tid; w.relDom = c->lockClockDomain(); w.relClk = c->lockClock(); w.relVal = v;
    w.relOrg = PEMemoryInterface::spOriginOf(cids[tid]);   // 1.12.18
    w.relRel = (w.relDom == 1) ? clkRelOf(cids[tid], w.relClk) : 0;   // 1.12.19
    w.relCid = cids[tid]; w.relGen = g_spOrgGen.load(std::memory_order_relaxed);   // (1.12.206)
    w.relMk = uopMarkOf(cids[tid]);
    w.holder = kNoHolder;
    g_lockRelN.fetch_add(1, std::memory_order_relaxed);
}

/* the ROI's elapsed time on the roi_begin core's own timeline (diagnostic
 * beside the phase-clock stamps: with the clocks synced to their wakers this
 * is the critical path the wakes carried) */
static uint32_t g_roiTlCid = ~0u;
static uint64_t g_roiTlBegin = 0;

/* (1.12.171): a link serves one flit of its width per cycle, so the ROI cannot be shorter than the service the
 * busiest tree link has had to give the traffic it carried (the network counts it per up-link, at the width the
 * power model prices the link at). The run time closes at that service time when the PEs' own ends lie below it:
 * the link was the bottleneck, and the link duty the report prints stays within 1. The records of the phase not
 * yet drained are included (read only). The service is counted in network cycles and returned in device cycles
 * (the same cycles unless the network runs in a clock domain of its own, noc.fabric_clock_mhz). */
static uint64_t roiWallLinkFloor(uint64_t cur, const char* what) {
    uint64_t fl = 0;
    if (zinfo->garnetNetwork) fl = std::max(fl, zinfo->garnetNetwork->linkBusyMaxCyclesProjected());
    if (zinfo->systemGarnetNetwork) fl = std::max(fl, zinfo->systemGarnetNetwork->linkBusyMaxCyclesProjected());
    if (fl > cur) {
        info("[roi] run time raised from %lu to %lu cycles: the busiest tree link needs that long to carry the ROI's traffic (%s)",
             (unsigned long)cur, (unsigned long)fl, what);
        return fl;
    }
    return cur;
}

/* system mode: the guest clock's skips while every CPU was halted (ns, whole run; QEMU patch 0009), and their total
 * at the ROI begin */
static int64_t sysIdleSkipNs();
static int64_t g_sysRoiSkipNs = 0;
static void roiWallBegin(uint32_t tid) {   // non-thread-MPI roi_begin (re-opens on a repeat)
    if (g_sysMode) g_sysRoiSkipNs = sysIdleSkipNs();
    if (tid < MAX_THREADS && thread_initialized[tid] && cids[tid] < zinfo->numCores && zinfo->cores[cids[tid]]) {
        g_roiTlCid = cids[tid]; g_roiTlBegin = zinfo->cores[cids[tid]]->getCycles();
    } else g_roiTlCid = ~0u;
    g_roiBarN = g_barN.load(std::memory_order_relaxed); g_roiBarCyc = g_barCyc.load(std::memory_order_relaxed); g_roiWakeSyncN = g_wakeSyncN.load(); g_roiWakeSyncSkip = g_wakeSyncSkip.load();
    g_roiWakeStampN = g_wakeStampN.load(); g_roiWakeMissN = g_wakeMissN.load();
    g_roiLockSyncN = g_lockSyncN.load(); g_roiLockSyncSkip = g_lockSyncSkip.load();   // 1.12.18 (model the lock word)
    g_roiLockRelN = g_lockRelN.load(); g_roiLockAcqN = g_lockAcqN.load(); g_roiLockRaceN = g_lockRaceN.load();
    zinfo->roiWall.ended = false;
    zinfo->roiWall.endStamp = 0;
    zinfo->roiWall.beginStamp = roiWallStamp(tid);
    zinfo->roiWall.source = 1;
}
/* 1.12.189: the DRAM reconciliation at the end of the run and at message passing:
 *  - g_rtEnd[c]: core c's end on the run time's axis when the run time is taken (g_rtEndKnown: the core is one of the
 *    cores the run time is the latest end of); the run time is raised to max(end + the balance no barrier applied)
 *    before the statistics are written (recExtendRunTime);
 *  - g_recLastCut: the DRAM cut of the last fold; g_recSyncClk[c]: core c's clock after its last rendezvous (a
 *    message-passing release or a receive). A rank entering an operation takes its balance first (recCommEntry); an
 *    over-charge is rewound no further back than either. */
static uint64_t g_rtEnd[MAX_THREADS];
static bool g_rtEndKnown[MAX_THREADS];
static uint64_t g_recLastCut = 0;
static uint64_t g_cutDramFolded = 0, g_cutDramHeld = 0, g_cutDramHeldMax = 0;   // (1.12.189): the latest DRAM fold point; drops held at it
static uint64_t g_recSyncClk[MAX_THREADS];
static void recMarkRunEnd() {
    if (zinfo->dramReplay) zinfo->dramReplay->markRunEnd();
    if (zinfo->hostDramReplay && zinfo->hostDramReplay != zinfo->dramReplay) zinfo->hostDramReplay->markRunEnd();
}
static std::atomic<uint64_t> g_repLinePriced{0}, g_repLineHeld{0};   // (1.12.279): REP string accesses recorded (mem_cb)
/* (1.12.289): the counts above cover every recorded access, before and after the region of interest included (an OpenMP
 * kernel's data preparation fills its arrays with rep stosb before roi_begin). They are taken at the first roi_begin and
 * at the close of the region (roiWallEnd, roiWallCloseMpi; a repeated region: its last close), so the report splits them.
 * A run without roi_begin records everything as its region. */
static uint64_t g_repAtRoi[2][2];   // [0] at the first roi_begin, [1] at the region's close: {priced, held}
static bool g_repRoiSeen[2] = {false, false};
/* (1.14.27) instructions that are timed as something else, counted where they run and named at the end of the run: [0] streaming stores,
 * [1] software prefetches, [2] PREFETCH/PREFETCHW, [3] AArch64 PRFM. The counts at the region's begin and end are kept (repRoiMark). */
static struct qemu_plugin_scoreboard* g_silentSb = nullptr;
struct SilentCnt { uint64_t n[4]; };
static uint64_t g_silentAt[2][4];
static bool g_silentSeen[2] = {false, false};
static qemu_plugin_u64 silentCtr(int k) { qemu_plugin_u64 c; c.score = g_silentSb; c.offset = offsetof(SilentCnt, n) + 8 * (size_t)k; return c; }
static void silentMark(int which) {
    if (!g_silentSb) return;
    for (int k = 0; k < 4; k++) g_silentAt[which][k] = qemu_plugin_u64_sum(silentCtr(k));
    g_silentSeen[which] = true;
}
static int silentKindOf(const uint8_t* b, uint32_t len) {   // -1: none
    if (g_peIsa == peisa::ISA_AARCH64) {
        if (len != 4) return -1;
        const uint32_t w = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
        return ((w & 0xFFC00000u) == 0xF9800000u || (w & 0xFF000000u) == 0xD8000000u || (w & 0xFFE00C00u) == 0xF8A00800u || (w & 0xFFE00C00u) == 0xF8800000u) ? 3 : -1;
    }
    if (g_peIsa == peisa::ISA_RV64) return -1;
    const uint8_t k = x86dec::silentKind(b, len);
    return (k == 1 && g_x86NtStores) || (k == 2 && g_x86SwPrefetch) ? -1 : (int)k - 1;   // a key models it on the host's cores
}
static void silentReport() {
    static std::atomic<bool> done{false};
    if (!g_silentSb || done.exchange(true)) return;
    if (!g_silentSeen[1]) silentMark(1);
    static const char* const what[4] = {
        "streaming store(s) were timed as ordinary stores (system.hosts[].nt_stores: model times them on an out-of-order host)",
        "software prefetch(es) had no effect (system.hosts[].sw_prefetch: model gives them one on an out-of-order host)",
        "PREFETCH/PREFETCHW instruction(s) had no effect (no setting models them)",
        "PRFM prefetch(es) had no effect (no setting models them)" };
    for (int k = 0; k < 4; k++) {
        const uint64_t n = g_silentAt[1][k] - (g_silentSeen[0] ? g_silentAt[0][k] : 0);
        if (n) info("[isa] WARNING: in the region of interest %lu %s", (unsigned long)n, what[k]);
    }
}
static void repRoiMark(int which) {
    if (which == 1 || !g_silentSeen[0]) silentMark(which);
    if (which == 0 && g_repRoiSeen[0]) return;
    g_repAtRoi[which][0] = g_repLinePriced.load(); g_repAtRoi[which][1] = g_repLineHeld.load(); g_repRoiSeen[which] = true;
}
static void roiWallEnd(uint32_t tid, const char* how) {
    if (zinfo->roiWall.source != 1 || zinfo->roiWall.ended) return;
    const uint64_t e = (tid < MAX_THREADS) ? roiWallStamp(tid)
                     : (uint64_t)zinfo->numPhases * (zinfo->phaseLength > 0 ? zinfo->phaseLength : 10000);
    zinfo->roiWall.endStamp = (e > zinfo->roiWall.beginStamp) ? e : zinfo->roiWall.beginStamp;
    if (!g_spCut) zinfo->roiWall.endStamp = zinfo->roiWall.beginStamp + roiWallLinkFloor(zinfo->roiWall.endStamp - zinfo->roiWall.beginStamp, how);   // (1.12.171)
    /* system mode: the time the guest clock skipped while every guest CPU was halted (nothing ran, so no core's clock
     * moved) is elapsed time too */
    uint64_t skipCyc = 0;
    if (g_sysMode && zinfo->freqMHz) {
        const int64_t w = sysIdleSkipNs() - g_sysRoiSkipNs;
        if (w > 0) skipCyc = (uint64_t)((unsigned __int128)w * zinfo->freqMHz / 1000u);
        zinfo->roiWall.endStamp += skipCyc;
    }
    zinfo->roiWall.ended = true;
    one_line::Table::get().roiEnd();   // (1.14.72)
    repRoiMark(1);   // (1.12.289)
    info("[roi] run time: ROI elapsed %lu cycles on the global phase clock (stamps %lu -> %lu, %s) [1.12.18]",
         (unsigned long)zinfo->roiWall.cycles(), (unsigned long)zinfo->roiWall.beginStamp,
         (unsigned long)zinfo->roiWall.endStamp, how);
    if (g_sysMode)
        info("[roi] OS mode: the run time is the simulated time from roi_begin to roi_end on the global clock, halted"
             " guest CPUs included (%lu cycles of it while every guest CPU was halted and the guest clock skipped to its"
             " next timer)", (unsigned long)skipCyc);
    {   /* 1.12.18 (sync to waker): the wake syncs of the ROI */
        uint64_t tl = 0; bool tlOk = false;
        if (tid < MAX_THREADS && thread_initialized[tid] && cids[tid] == g_roiTlCid && g_roiTlCid < zinfo->numCores) {
            const uint64_t e = zinfo->cores[g_roiTlCid]->getCycles();
            tl = (e > g_roiTlBegin) ? e - g_roiTlBegin : 0; tlOk = true;
        }
        info("[wake-sync] ROI: %lu futex wakes synced a PE clock to its waker (%lu cycles skipped), %lu release stamps, %lu woken waits without a stamp; roi_begin core's own timeline elapsed %s%lu cycles [1.12.18]",
             (unsigned long)(g_wakeSyncN.load() - g_roiWakeSyncN), (unsigned long)(g_wakeSyncSkip.load() - g_roiWakeSyncSkip),
             (unsigned long)(g_wakeStampN.load() - g_roiWakeStampN), (unsigned long)(g_wakeMissN.load() - g_roiWakeMissN),
             tlOk ? "" : "(n/a: roi_end on another core) ", (unsigned long)tl);
        if (g_barN.load() != g_roiBarN) info("[wake-sync] ROI: %lu barrier releases moved to the latest arrival (%lu cycles in all) [1.14.70]", (unsigned long)(g_barN.load() - g_roiBarN), (unsigned long)(g_barCyc.load() - g_roiBarCyc));
        /* 1.12.18 (model the lock word) */
        info("[lock-sync] ROI: %lu lock handoffs synced a core clock to the releaser (%lu cycles skipped), %lu releases, %lu acquires, %lu acquire/release races (%s) [1.12.18]",
             (unsigned long)(g_lockSyncN.load() - g_roiLockSyncN), (unsigned long)(g_lockSyncSkip.load() - g_roiLockSyncSkip),
             (unsigned long)(g_lockRelN.load() - g_roiLockRelN), (unsigned long)(g_lockAcqN.load() - g_roiLockAcqN),
             (unsigned long)(g_lockRaceN.load() - g_roiLockRaceN), g_lockSync ? "simulation.lock_sync on" : "off");
    }
    /* 1.12.18: a single-process cut run's run time
     * is the latest device PE's ROI end on its own clock -- the axis its NoC
     * and DRAM records carry (PEMemoryInterface::cutRoiRel; co-sim: the device
     * axis from the host doorbell) -- the same rule as thread-MPI source 2.
     * The phase-clock stamps above stay printed (diagnostic). A run where no
     * device PE ran (a no-offload baseline) takes its host cores, on the host
     * clock. */
    if (g_spCut) {
        uint64_t mx = 0, n = 0; uint32_t endCore = ~0u;
        for (int pass = 0; pass < 2 && n == 0; pass++) {
            for (uint32_t c = 0; c < zinfo->numCores; c++) {
                Core* co = zinfo->cores[c];
                const bool devc = co && (co->wakeStampable() || (c < g_cacheDevice.size() && g_cacheDevice[c]) || c == g_spHostLast);   // (1.12.287): a cache-based device element too
                if (!co || (pass == 0) != devc) continue;
                /* 1.12.18 (W9): a core that had not run at the ROI baseline
                 * (snapshot 0: OpenMP workers spawned in the ROI) has origin 0
                 * and is counted; it used to be skipped while its records
                 * were stamped (baseline_DDR5_omp_gemv_16core: 1 of 16 host
                 * cores read, 676 ROI records outside). A core that ran
                 * nothing in the ROI reads 0 below. */
                if (pass == 1 && c >= MAX_THREADS) continue;
                uint64_t v = PEMemoryInterface::cutRoiRel(c, co->pimidRawCycle());   // 1.12.18: the raw clock, as a request carries it (cutRoiRel moves it to the wall-free clock)
                if (pass == 1 && c < PEMemoryInterface::kSpOrigins)   // 1.12.21: or its latest request, if that lies later
                    v = std::max<uint64_t>(v, PEMemoryInterface::clkLastRec()[c].load(std::memory_order_relaxed));
                else if (c == g_spHostLast && c < PEMemoryInterface::kSpOrigins)   // (1.14.27): the same, from its own clock to the device's
                    v = std::max<uint64_t>(v, pimidHostToDev(PEMemoryInterface::clkLastRec()[c].load(std::memory_order_relaxed)));
                if (v == 0) continue;   // ran nothing in the ROI
                if (endCore == ~0u || v > mx) { mx = v; endCore = c; }
                n++;
                if (c < MAX_THREADS) { g_rtEnd[c] = v; g_rtEndKnown[c] = true; }   // (1.12.189)
                if (OOOCore* o = uopCore(c)) o->uopEnd();   // (1.14.72)
            }
        }
        uint32_t f = 0;
        if (endCore != ~0u && endCore != g_spHostLast && !zinfo->cores[endCore]->wakeStampable() && !zinfo->cores[endCore]->pimidCacheDevice)   // (1.12.287): a device element is on the device's clock
            for (uint32_t nd = 0; nd < zinfo->nodeMap.numNodes && nd < 16; nd++)
                if (endCore >= zinfo->nodeMap.nodes[nd].coreStart && endCore < zinfo->nodeMap.nodes[nd].coreEnd) f = zinfo->nodeMap.nodes[nd].freqMHz;
        if (g_sysMode) {   /* the run time stays the global clock's (above); the DRAM settles at the cores' ends */
            recMarkRunEnd();
            info("[roi] OS mode: the latest core's ROI end on its own clock: %lu cycles (core %d of %lu)",
                 (unsigned long)mx, (int)endCore, (unsigned long)n);
            return;
        }
        zinfo->roiWall.mpiEndFreqMHz = f;   // 0 = the device PEs' (the replay's own) clock
        if (f == 0) mx = roiWallLinkFloor(mx, how);   // (1.12.171)
        zinfo->roiWall.mpiEnd = mx;
        zinfo->roiWall.source = 3;
        recMarkRunEnd();   // (1.12.189)
        info("[roi] run time: ROI elapsed %lu cycles = the latest %s ROI end on its own clock (%lu core(s), core %d; single-process cut, %s) [1.12.18]",
             (unsigned long)mx, (f == 0 && endCore != g_spHostLast) ? "device PE's" : "host core's", (unsigned long)n, (int)endCore, how);
    }
}
/* The thread that ran the ROI's roi_end (the opener) when it ends a thread-MPI ROI and writes the stats;
 * MAX_THREADS = none (the run time then ends at the phase of the dump). */
static uint32_t g_mpiRoiEndTid = MAX_THREADS;
/* Thread-MPI: the max over ranks of the ROI-relative end. Co-sim with
 * offload: each rank's closing-barrier marker (the kernel window the
 * 1.12.3 trim prices); otherwise every device core's clock at the cut.
 * A no-offload host-rank run: the global phase clock (below). */
static void roiWallCloseMpi(const char* how) {
    if (zinfo->roiWall.ended) return;
    uint64_t mx = 0, n = 0;
    bool fromMarkers = false;
    if (g_cosim_mode && !g_cosim_no_offload) {
        for (uint32_t t = 0; t < MAX_THREADS; t++) {
            if (!g_tailMarked[t]) continue;
            uint32_t c = g_tailDeviceCid[t];
            if (c >= zinfo->numCores || !zinfo->cores[c]) continue;
            uint64_t b = zinfo->cores[c]->getRoiBaseCycle();
            uint64_t v = zinfo->cores[c]->pimidCacheDevice ? PEMemoryInterface::roiRelOf(c, g_tailMarker[t])   // (1.12.287): no exported base (core.h)
                                                           : ((g_tailMarker[t] > b) ? g_tailMarker[t] - b : 0);
            if (v > mx) mx = v;
            n++;
            if (c < MAX_THREADS) { g_rtEnd[c] = v; g_rtEndKnown[c] = true; }   // (1.12.189)
        }
        fromMarkers = (n > 0);
    }
    /* 1.12.18: the ranks run on whichever cores
     * the run gives them -- the device PEs, or, in a no-offload baseline, the
     * HOST cores. The run time is the same rule on either: the first ROI
     * barrier (the baseline snapshot) to the latest rank's ROI end. A host
     * core keeps no roiBaseCycle of its own; its origin is the snapshot's
     * clock (mpi_roi_base_cyc). The device PEs of a no-offload baseline never
     * run (0 cycles) and were the only cores read here: run time 0. */
    const bool hostRanks = g_cosim_mode && g_cosim_no_offload;
    uint32_t endCore = ~0u;
    if (!fromMarkers) {
        for (uint32_t c = 0; c < zinfo->numCores; c++) {
            Core* co = zinfo->cores[c];
            if (!co) continue;
            const bool isHost = (co->asInOrderCore() || co->asOOOCore()) && !co->pimidCacheDevice;   // (1.12.287): a device element is a rank core
            if (g_cosim_mode && isHost != hostRanks) continue;   // the rank cores only
            const uint64_t cy = co->getCycles();
            uint64_t v = PEMemoryInterface::roiRelOf(c, cy);   // 1.12.18 (W9): an ooo/in-order PE's origin
            if (hostRanks) {
                if (c >= MAX_THREADS || mpi_roi_base_cyc[c] == 0) continue;   // never baselined: ran no rank
                v = (cy > mpi_roi_base_cyc[c]) ? cy - mpi_roi_base_cyc[c] : 0;
            }
            if (v > mx || endCore == ~0u) { mx = std::max(mx, v); endCore = c; }
            n++;
            if (c < MAX_THREADS) { g_rtEnd[c] = v; g_rtEndKnown[c] = true; }   // (1.12.189): host ranks: replaced by the grid end below
        }
    }
    {   /* 1.12.18: the clock mpiEnd is counted in (the DRAM replay converts it) */
        uint32_t f = 0;
        const uint32_t probe = endCore;
        for (uint32_t nd = 0; probe != ~0u && nd < zinfo->nodeMap.numNodes && nd < 16; nd++)
            if (probe >= zinfo->nodeMap.nodes[nd].coreStart && probe < zinfo->nodeMap.nodes[nd].coreEnd) f = zinfo->nodeMap.nodes[nd].freqMHz;
        zinfo->roiWall.mpiEndFreqMHz = hostRanks ? f : 0;   // device PEs: the replay's own clock
    }
    if (!hostRanks && fromMarkers) {   // (1.12.171): traffic after the kernel window is outside what is priced
        if (zinfo->garnetNetwork) zinfo->garnetNetwork->setRoiEnd(mx);
        if (zinfo->systemGarnetNetwork) zinfo->systemGarnetNetwork->setRoiEnd(mx);
    }
    if (!hostRanks) mx = roiWallLinkFloor(mx, how);   // (1.12.171)
    if (hostRanks) {
        /* A no-offload host-rank run: the run time is the global phase clock from the first ROI barrier (the
         * baseline phase) to the last rank's arrival at the closing barrier -- the axis the host records are stamped on and replayed on
         * (DramEpochReplay::hostAccess), and the definition of a shared-memory run's run time (roiWallEnd). The
         * latest rank end on its own clock is printed for comparison. */
        const uint64_t ownMax = mx;
        const uint64_t pl = zinfo->phaseLength > 0 ? zinfo->phaseLength : 10000;
        const uint64_t b = (uint64_t)zinfo->hierarchy.mpiNocRoiBasePhase * pl;
        const uint64_t e = roiWallStamp(g_mpiRoiEndTid);
        mx = (e > b) ? e - b : 0;
        zinfo->roiWall.mpiEnd = mx;
        zinfo->roiWall.source = 2;
        zinfo->roiWall.ended = true;
        repRoiMark(1);   // (1.12.289)
        /* (1.12.189): the ranks' ends on the grid are not kept; each rank core counts as ending at the grid end */
        for (uint32_t c = 0; c < MAX_THREADS; c++) if (g_rtEndKnown[c]) g_rtEnd[c] = mx;
        recMarkRunEnd();
        info("[roi] run time: thread-MPI ROI elapsed %lu cycles on the global phase clock, the first ROI barrier to the last rank's arrival at the closing barrier "
             "(no-offload baseline: %lu host rank core(s), %s; the latest rank end on its own clock: %lu cycles)",
             (unsigned long)mx, (unsigned long)n, how, (unsigned long)ownMax);
        return;
    }
    zinfo->roiWall.mpiEnd = mx;
    zinfo->roiWall.source = 2;
    zinfo->roiWall.ended = true;
    repRoiMark(1);   // (1.12.289)
    recMarkRunEnd();   // (1.12.189)
    info("[roi] run time: thread-MPI ROI elapsed %lu cycles = max over %lu rank core(s) of the ROI-relative end (%s, %s) [1.12.18]",
         (unsigned long)mx, (unsigned long)n, fromMarkers ? "closing-barrier markers" : "core clocks at the cut", how);
}
/* Env-gated thread-lifecycle trace for the in-image startup-hang hunt
 * (PIMID_COSIM_TRACE=1): timestamps around scheduler start/join at thread
 * birth and offload migration. Zero overhead when unset. */
static bool g_cosim_trace = false;
#define COSIMTRACE(fmt, ...) do { if (g_cosim_trace) { \
    struct timespec _ts; clock_gettime(CLOCK_MONOTONIC, &_ts); \
    fprintf(stderr, "[cosim-trace %ld.%03ld] " fmt "\n", \
            (long)_ts.tv_sec, _ts.tv_nsec/1000000, ##__VA_ARGS__); } } while (0)
/* True while the process is inside a host->device offload region (between
 * WORK_BEGIN and WORK_END on the launching thread). Threads spawned during
 * this window are device workers and must be born DOMAIN_DEVICE so they map
 * to device PEs rather than host cores. */
static std::atomic<bool> g_in_device_region{false};

/* 1.11.94: true between a non-thread-MPI co-sim
 * ROI_BEGIN offload (cosimRoiBeginOffload) and its ROI_END. A thread's domain
 * was fixed at birth from g_in_device_region, and ROI_BEGIN moved only the
 * caller, so OpenMP pool workers created by a parallel region BEFORE
 * zsim_roi_begin() (babelstream init, NPB cg/mg/ft, streamcluster) kept the
 * host mask and ran the offloaded kernel on host cores. While this flag is
 * set, every thread of the process that is still DOMAIN_HOST migrates itself
 * to the device domain at its next BBL (insn_exec_cb). The migration has to
 * be performed by the thread itself: sched->leave/finish detach the CALLING
 * thread's core, and another thread may be mid-BBL on that core, so the
 * opener cannot detach its peers. Scoped to the ROI window (not WORK
 * regions), matching the rule. */
static std::atomic<bool> g_roi_offload_window{false};

/* Per-vCPU pending magic op from mov $imm, %rcx -- persists across TB
 * boundaries.  This handles the rare case where mov and xchg are in different
 * TBs (e.g., page boundary between them).  Per-vCPU to avoid races when
 * multiple vCPUs translate TBs concurrently under MTTCG. */
static std::atomic<uint64_t> pending_magic_op[MAX_THREADS];

/* ---- Runtime %rcx readback for magic ops ----
 *
 * The translation-time instruction decoder only recognizes mov-immediate
 * forms of the %rcx setup.  When zsim_work_begin_sized(size) is called with a
 * RUNTIME size, the compiler builds %rcx by arithmetic (salq/orq) instead of a
 * mov-immediate, so the decoder sees nothing and payload_size is lost.
 *
 * The general, correct source for the magic op value is the ACTUAL %rcx
 * register at the moment the xchg %rcx,%rcx executes.  We read it via
 * qemu_plugin_read_register(), which requires the exec callback to be
 * registered with QEMU_PLUGIN_CB_R_REGS.  The register handle is resolved once
 * (per-vCPU context) and cached; a reusable GByteArray avoids per-op alloc.
 *
 * 1.12.16: the vendored qemu-plugin.h is QEMU 11.1.2's (plugin API 7), which declares the register API and
 * includes <glib.h>; the local glib / register shim this file carried for the API-2 header is gone. The names
 * below alias the real types so the code that follows is unchanged. */
typedef GArray PimidGArray;
typedef GByteArray PimidGByteArray;
typedef qemu_plugin_reg_descriptor pimid_qemu_plugin_reg_descriptor;

#define PIMID_GARRAY_INDEX(a, t, i) \
    (((t*)(void*)(a)->data)[(i)])

static std::atomic<struct qemu_plugin_register*> rcx_handle{nullptr};
static std::atomic<struct qemu_plugin_register*> rdx_handle{nullptr};
static std::atomic<struct qemu_plugin_register*> rsp_handle{nullptr};
static std::atomic<struct qemu_plugin_register*> rdi_handle{nullptr};   /* 1.12.18: omp_set_num_threads(n) */   /* 1.12.17: main stack at roi_begin */
/* (1.14.14) the third integer argument of a runtime entry point (GOMP_parallel's num_threads; %rdx / a2) and the
 * return-address register of an ISA that keeps it in one (RISC-V x1; x86-64 reads it at the stack pointer). */
static std::atomic<struct qemu_plugin_register*> carg2_handle{nullptr};
static std::atomic<struct qemu_plugin_register*> ra_handle{nullptr};
static void stackAtRoiBegin(uint32_t tid);   /* 1.12.17: defined with the stack registry below */
/* (1.13.2) the stack pointer a co-simulation's opener had at its roi_begin, which it reached on its host core: the PE
 * the thread then moves to claims the stack under it when the thread binds to that PE (setCid). 0: none pending. */
static uint64_t g_stackClaimSp[MAX_THREADS];
/* (1.14): registered stack slot + 1 of each thread (0: none), claimed for its PE when known or on setCid */
static std::atomic<uint32_t> g_threadStackSlot[MAX_THREADS];
static PEMemoryInterface* mpiHomeMi(uint32_t cid);
static int32_t stackAtRoiBeginReg(uint32_t tid);
static std::atomic<bool> rcx_lookup_done{false};
static __thread PimidGByteArray* rcx_buf = nullptr;  /* per-host-thread reusable buf */

/* Resolve and cache the marker registers.  Must run in vCPU context (i.e.
 * from within an exec callback registered with QEMU_PLUGIN_CB_R_REGS).  Safe to
 * call repeatedly; only the first successful lookup populates the cache.
 * The names are per-ISA (pe_isa.h): rcx/rdx/rsp/rdi on x86-64, t0/t1/sp/a0 on
 * RISC-V. */
static void resolveRcxHandle() {
    if (rcx_lookup_done.load(std::memory_order_acquire)) return;
    const peisa::RegMap& rm = peisa::regMap(g_peIsa);
    PimidGArray* regs = qemu_plugin_get_registers();
    if (regs) {
        for (unsigned int i = 0; i < regs->len; i++) {
            pimid_qemu_plugin_reg_descriptor* d =
                &PIMID_GARRAY_INDEX(regs, pimid_qemu_plugin_reg_descriptor, i);
            if ((g_sysMode || g_x86SwPrefetch) && d->name) sysRegNote(d->name, d->handle);
            if (d->name && strcmp(d->name, rm.op) == 0) {
                rcx_handle.store(d->handle, std::memory_order_release);
            }
            if (d->name && strcmp(d->name, rm.arg) == 0) {
                rdx_handle.store(d->handle, std::memory_order_release);
            }
            if (d->name && strcmp(d->name, rm.sp) == 0) {
                rsp_handle.store(d->handle, std::memory_order_release);
            }
            if (d->name && strcmp(d->name, rm.arg0) == 0) {
                rdi_handle.store(d->handle, std::memory_order_release);
            }
            if (d->name && rm.arg2[0] && strcmp(d->name, rm.arg2) == 0) {   // (1.14.14)
                carg2_handle.store(d->handle, std::memory_order_release);
            }
            if (d->name && rm.ra[0] && strcmp(d->name, rm.ra) == 0) {   // (1.14.14)
                ra_handle.store(d->handle, std::memory_order_release);
            }
        }
        g_array_free(regs, 1 /* TRUE */);
    }
    rcx_lookup_done.store(true, std::memory_order_release);
}

/* Read the current vCPU's marker register (the op code register) as a
 * uint64_t.  Returns true and writes *out on success; false if the handle is
 * unavailable or the read fails.  x86-64 and RISC-V Linux are little-endian
 * and qemu_plugin_read_register returns target byte order, so the low byte is
 * first in the buffer. */
static bool readGuestReg(struct qemu_plugin_register* h, uint64_t* out) {
    if (!h) return false;
    if (!rcx_buf) rcx_buf = g_byte_array_sized_new(16);
    g_byte_array_set_size(rcx_buf, 0);
    if (!qemu_plugin_read_register(h, rcx_buf)) return false;  /* API 7: bool; the size is the buffer length */
    int n = (int)rcx_buf->len;
    if (n <= 0) return false;
    uint64_t v = 0;
    int bytes = (n < 8) ? n : 8;
    for (int i = 0; i < bytes; i++) {
        v |= ((uint64_t)rcx_buf->data[i]) << (8 * i);
    }
    *out = v;
    return true;
}

/* The op code register (rcx / t0). */
static bool readRcx(uint64_t* out) {
    return readGuestReg(rcx_handle.load(std::memory_order_acquire), out);
}

/* The second argument register (rdx / t1) -- used to convey the MPI
 * params-block address at MPI_REGISTER and the SPM message address. */
static bool readRdx(uint64_t* out) {
    return readGuestReg(rdx_handle.load(std::memory_order_acquire), out);
}

/* NOP function pointers for unscheduled threads */
static void NopLoad(THREADID, ADDRINT) {}
static void NopStore(THREADID, ADDRINT) {}
static void NopBbl(THREADID, ADDRINT, BblInfo*) {}
static void NopBranch(THREADID, ADDRINT, BOOL, ADDRINT, ADDRINT) {}
static void NopPredLoad(THREADID, ADDRINT, BOOL) {}
static void NopPredStore(THREADID, ADDRINT, BOOL) {}
static void NopFlush(THREADID, ADDRINT, uint8_t) {}

static InstrFuncPtrs nopPtrs = {NopLoad, NopStore, NopBbl, NopBranch,
                                 NopPredLoad, NopPredStore, FPTR_NOP, NopFlush};

/* Join function pointers -- used when a thread is waiting to be scheduled */
static void JoinLoad(THREADID tid, ADDRINT addr);
static void JoinStore(THREADID tid, ADDRINT addr);
static void JoinFlush(THREADID tid, ADDRINT addr, uint8_t kind);
static void JoinBbl(THREADID tid, ADDRINT addr, BblInfo* bbl);

static InstrFuncPtrs joinPtrs = {JoinLoad, JoinStore, JoinBbl, NopBranch,
                                  NopPredLoad, NopPredStore, FPTR_JOIN, JoinFlush};

/* ---- CID/Core management (mirrors zsim.cpp) ---- */

static inline void clearCid(uint32_t tid) {
    cids[tid] = INVALID_CID;
    cores[tid] = nullptr;
}

/* (1.12.164) co-simulation: a device kernel's scratchpad opened before the offload.
 * A kernel opens its scratchpad (benchmarks/include/pimid_spm.h) once per thread BEFORE its ROI, and in a
 * co-simulation everything before the ROI runs on the HOST core: the host has no scratchpad, so the query
 * answered 0 and the kernel ran its DRAM path on the device, while a standalone device run of the same
 * program binds the PE's scratchpad (HBM3 histogram, 8 PEs: 206612 vs 37255 PE cycles). The query of a
 * host-side thread in an offloading co-simulation is now answered by the device's PE (the PE the thread
 * will run on has the same scratchpad), the bind is kept, and it is applied to the device PE the thread
 * joins after its migrate-in, so the offloaded kernel runs the code path the standalone run runs. */
struct SpmPending { uint64_t lo, bytes, cmd; };
static SpmPending g_spmPend[MAX_THREADS];
static bool g_spmPendSet[MAX_THREADS];
static Core* g_spmPendOn[MAX_THREADS];
static std::atomic<bool> g_spmPendAny{false};
static Core* spmDeviceTemplate();
static void spmApplyPending(uint32_t tid);

static inline void setCid(uint32_t tid, uint32_t cid) {
    cids[tid] = cid;
    cores[tid] = zinfo->cores[cid];
    if (!g_sysMode && !(g_cosim_mode && (g_cosim_no_offload || thread_domain[tid].load() != DOMAIN_DEVICE)) &&
        tid < MAX_THREADS) {   // (1.14)
        const uint32_t s1 = g_threadStackSlot[tid].load(std::memory_order_acquire);
        if (s1 > 0 && s1 - 1 < GlobSimInfo::kMaxStackRanges && zinfo->stackOwner[s1 - 1] == 0) {
            if (PEMemoryInterface* mi = mpiHomeMi(cid)) mi->claimStack(s1 - 1, "at bind");
        }
    }
    if (tid < MAX_THREADS && g_stackClaimSp[tid] && cores[tid] && cores[tid]->pimidDeviceGrid()) {   // (1.13.2)
        const uint64_t sp = g_stackClaimSp[tid];
        g_stackClaimSp[tid] = 0;
        cores[tid]->spmOwnStack(sp);
    }
    if (cid < MAX_THREADS && g_coreOwner[cid] != tid) {
        g_coreForeignBinds[cid]++;      // 1.9.26: a DIFFERENT thread took this core
        g_coreOwner[cid] = tid;
    }
    // A core marked VACATED by an earlier migration is running again: re-arm it
    // ACTIVE so it re-enters the consistent cut. Only VACATED is lifted here --
    // EXITED (finished ROI) must stay exempt even though its thread keeps
    // executing post-ROI code, and QUIESCENT is lifted by the MPI resume path.
    if (cid < MAX_THREADS) {
        uint32_t vacated = 3;
        g_coreRoiState[cid].compare_exchange_strong(vacated, 0);
    }
}

uint32_t getCid(uint32_t tid) {
    return cids[tid];
}

static std::atomic<bool> g_maxInstrsReached{false};   // (1.14.27): simulation.max_instructions ended the run
static std::atomic<uint64_t> g_maxInstrsLimit{0};     // and the limit it reached

/* ---- Termination checking (mirrors zsim.cpp) ---- */

static void CheckForTermination() {
    if (zinfo->terminationConditionMet) return;

    if (zinfo->maxPhases && zinfo->numPhases >= zinfo->maxPhases) {
        zinfo->terminationConditionMet = true;
        info("Max phases reached (%ld)", zinfo->numPhases);
        return;
    }

    if (zinfo->maxTotalInstrs) {
        uint64_t totalInstrs = 0;
        for (uint32_t i = 0; i < zinfo->numCores; i++) {
            totalInstrs += zinfo->cores[i]->getInstrs();
        }
        if (totalInstrs >= zinfo->maxTotalInstrs) {
            zinfo->terminationConditionMet = true;
            g_maxInstrsReached.store(true);
            g_maxInstrsLimit.store(zinfo->maxTotalInstrs);
            if (getenv("PIMID_ROI_EXPECTED") && !g_roi_begin_seen.load()) {
                info("Max total instructions reached before the ROI (%llu executed; simulation.max_instructions = %llu); "
                     "raise simulation.max_instructions so the workload reaches its ROI",
                     (unsigned long long)totalInstrs, (unsigned long long)zinfo->maxTotalInstrs);
            } else {
                info("Max total instructions reached (%ld)", totalInstrs);
            }
            return;
        }
    }

    if (zinfo->maxMinInstrs) {
        uint64_t minInstrs = zinfo->cores[0]->getInstrs();
        for (uint32_t i = 1; i < zinfo->numCores; i++) {
            uint64_t ci = zinfo->cores[i]->getInstrs();
            if (ci < minInstrs && ci > 0) minInstrs = ci;
        }
        if (minInstrs >= zinfo->maxMinInstrs) {
            zinfo->terminationConditionMet = true;
            info("Max min instructions reached (%ld)", minInstrs);
            return;
        }
    }

    if (zinfo->externalTermPending) {
        zinfo->terminationConditionMet = true;
        info("Terminating due to external notification");
    }
}

/* ---- The DRAM replay cut's wake floor (thread-MPI) ----
 * A WAITING rank (state 4) resumes no earlier than the event that releases it:
 * a message already posted to it (no earlier than its sender's clock at the
 * send), a barrier already released (its latest arrival), or an action a rank
 * that is not waiting has yet to take (no earlier than that rank's clock now).
 * These tables hold the posted ones, on the cut's ROI-relative axis: one entry
 * per message from its SEND to its RECV (per source/destination pair, in
 * order), one per released barrier until its last rank has advanced. An entry
 * made before the last ROI re-baseline is on an older origin; while one is
 * outstanding the floor is 0 (the cut holds at every waiting rank, as before). */
static std::mutex g_cutWakeMu;
struct CutWakeEntry { uint64_t t; uint64_t gen; };
static std::map<std::pair<uint32_t, uint32_t>, std::deque<CutWakeEntry>> g_cutWakeMsgs;
struct CutWakeBar { uint32_t arr = 0, adv = 0; uint64_t maxArr = 0, gen = 0; };
static std::map<uint64_t, CutWakeBar> g_cutWakeBars;
static std::multiset<uint64_t> g_cutWakeFloor;   // the posted entries of the current origin
static uint64_t g_cutWakeGen = 0, g_cutWakeStale = 0;
/* (1.12.178): what each waiting thread waits for (set by MPI_WAIT_PEER: kind 1 = a receive from
 * one source or any, 2 = a barrier; its own rank) and which thread runs each rank */
static uint64_t g_cutWakeInfo[MAX_THREADS];
static uint32_t g_cutWakeRankTid[MAX_THREADS];
static uint32_t g_cutWakeCoreTid[MAX_THREADS];   // the thread that made the core WAITING (a waiting thread has left its core)
/* (1.12.178): a core's cut-axis clock at its COMM_BEGIN. Inside a comm bracket the core's clock can run ahead
 * of where the rank resumes: a thread that rejoins its core is moved to the current phase, and COMM_END
 * rewinds that growth. The cut and the wake bounds read a bracketed core at this clock, not the grown one. */
static uint64_t g_cutFrozenRr[MAX_THREADS];
static std::atomic<uint8_t> g_setFrozen[MAX_THREADS];   // (1.12.216): the core's rank waits at a rendezvous for its settlement
static uint64_t g_setFloor = 0;   // (1.12.216): the DRAM replay's clock (stamps' axis) at this phase barrier: such a rank goes on no earlier
static bool g_setPinned = false;  // (1.12.216): the cut hold's pin is on (mpiCutHold): the controller does not run on the ranks' real time yet
/* (1.12.178): the ROI opener's roi_begin has run. Under thread-MPI the opener (rank 0, the line after the entry
 * barrier) re-baselined its own core there, so until then its clock origin was not final. Nothing is folded before
 * it. (1.12.199): no clock origin moves at roi_begin any more (see g_rankRoiStart); the pin is kept. */
static std::atomic<bool> g_cutOpenerBegun{false};
/* (1.12.199): a thread-MPI ROI starts, for each rank, where the rank leaves the kernel-entry barrier (the barrier that
 * took the ROI baseline, generation g_entryBarGen): after the barrier's own cost, its latency and its primitive, so
 * the startup skew before the barrier and the barrier itself are outside every rank's ROI, as an MPI program times a
 * region (a barrier, then the timer). Per thread, g_rankRoiStart is 0 before the rank's last operation in that
 * barrier, 1 while it waits for the barrier primitive's charge (an RT event follows the barrier op when the runtime
 * model applies), 2 while its core has still to time the barrier's charge (an in-order or OOO core times a block at
 * the next one), 3 once its ROI has started (rankRoiStart). */
static bool g_entryBarSet = false;
static uint64_t g_entryBarGen = 0;
static uint8_t g_rankRoiStart[MAX_THREADS];
static bool g_coreRoiStarted[MAX_THREADS];
static bool g_rtOn[MAX_THREADS];   // (1.12.199): the runtime model applied at this thread's last RT_QUERY (the shim's tl_rt_on)
static std::atomic<uint32_t> g_rankRoiStartedN{0};
static inline bool ranksRoiStarted() { return !g_entryBarSet || g_rankRoiStartedN.load() >= g_mpi_rank_count; }
static inline uint64_t cutAxisClock(uint32_t c);
static inline uint64_t cutCoreClock(uint32_t c, uint32_t st) {
    const uint64_t r = cutAxisClock(c);
    const uint64_t v = ((st == 1 || st == 4) && c < MAX_THREADS && g_cutFrozenRr[c] < r) ? g_cutFrozenRr[c] : r;
    return (c < MAX_THREADS && g_setFrozen[c].load(std::memory_order_acquire) && g_setFloor > v) ? g_setFloor : v;   // (1.12.216)
}
static std::once_flag g_cutWakeRankInit;
static inline void cutWakeNoteRank(uint32_t rank, uint32_t tid) {
    std::call_once(g_cutWakeRankInit, []() { for (uint32_t i = 0; i < MAX_THREADS; i++) g_cutWakeRankTid[i] = ~0u; });
    if (rank < MAX_THREADS && tid < MAX_THREADS) g_cutWakeRankTid[rank] = tid;
}
static inline uint64_t cutAxisClock(uint32_t c) {   // the cut's ROI-relative clock of core c (EndOfPhaseActions)
    Core* co = (c < zinfo->numCores) ? zinfo->cores[c] : nullptr;
    if (!co) return 0;
    const uint64_t cyc = co->getCycles();
    if (!g_cosim_mode || co->pimidCacheDevice) return PEMemoryInterface::roiRelOf(c, cyc);   // (1.12.287): a device element: no exported base (core.h)
    const uint64_t base = co->getRoiBaseCycle();
    return (cyc > base) ? cyc - base : 0;
}
/* (1.12.178): the rendezvous axis. Send stamps, barrier arrivals and a receive's arrival are on each rank's
 * ROI-relative clock (roiRelCycles: the core's clock minus mpi_roi_base_cyc); the cut is on the clock its
 * records carry (cutAxisClock). The two differ where a core's record origin is not its baseline snapshot
 * (PEMemoryInterface::roiOriginOf); until (1.12.199) they also differed for the ROI opener, by its own re-baseline at
 * roi_begin (each rank's start now sets both, rankRoiStart). The wake tables hold rendezvous-axis clocks; a bound
 * is moved to a core's record axis by relToCut. */
static inline int64_t cutRelDelta(uint32_t c) {   // rendezvous clock = cut clock + delta
    Core* co = (c < zinfo->numCores) ? zinfo->cores[c] : nullptr;
    if (!co || c >= MAX_THREADS) return 0;
    const int64_t cutBase = (g_cosim_mode && !co->pimidCacheDevice) ? (int64_t)co->getRoiBaseCycle() : PEMemoryInterface::roiOriginOf(c);   // (1.12.287): core.h
    return cutBase - (int64_t)mpi_roi_base_cyc[c];
}
static inline uint64_t relAxisClock(uint32_t c) {   // the core's rendezvous-axis clock (as roiRelCycles)
    const int64_t v = (int64_t)cutAxisClock(c) + cutRelDelta(c);
    return v > 0 ? (uint64_t)v : 0;
}
static void cutWakeRebase() {   // under g_cutWakeMu: entries of an older origin become stale
    const uint64_t g = g_roiBaseGen.load();
    if (g == g_cutWakeGen) return;
    g_cutWakeStale += g_cutWakeFloor.size();
    g_cutWakeFloor.clear();
    g_cutWakeGen = g;
}
static void cutWakeDrop(const CutWakeEntry& e) {   // under g_cutWakeMu
    if (e.gen != g_cutWakeGen) { if (g_cutWakeStale) g_cutWakeStale--; return; }
    auto it = g_cutWakeFloor.find(e.t);
    if (it != g_cutWakeFloor.end()) g_cutWakeFloor.erase(it);
}
static void cutWakeMessage(uint32_t tid, bool recv, uint32_t src, uint32_t dst, uint32_t key) {   // (1.13.2): key, its queue (src; a FIN's own)
    std::lock_guard<std::mutex> g(g_cutWakeMu);
    cutWakeRebase();
    auto& q = g_cutWakeMsgs[std::make_pair(key, dst)];
    if (!recv) {
        const uint64_t t = (tid < MAX_THREADS && cids[tid] < MAX_THREADS) ? relAxisClock(cids[tid]) : 0;   // (1.12.178): rendezvous axis
        cutWakeNoteRank(src, tid);   // (1.12.178): the sender runs rank src
        q.push_back(CutWakeEntry{t, g_cutWakeGen});
        g_cutWakeFloor.insert(t);
    } else if (!q.empty()) {
        cutWakeDrop(q.front());
        q.pop_front();
    }
}
static void cutWakeBarrier(uint32_t tid, uint64_t k, bool arrival) {
    std::lock_guard<std::mutex> g(g_cutWakeMu);
    cutWakeRebase();
    CutWakeBar& b = g_cutWakeBars[k];
    if (arrival) {
        const uint64_t t = (tid < MAX_THREADS && cids[tid] < MAX_THREADS) ? relAxisClock(cids[tid]) : 0;   // (1.12.178): rendezvous axis
        if (b.arr == 0) b.gen = g_cutWakeGen;
        if (t > b.maxArr) b.maxArr = t;
        if (++b.arr == g_mpi_rank_count) {   // released
            if (b.gen == g_cutWakeGen) g_cutWakeFloor.insert(b.maxArr); else g_cutWakeStale++;
        }
    } else if (++b.adv >= g_mpi_rank_count) {   // its last rank has advanced
        if (b.arr >= g_mpi_rank_count) cutWakeDrop(CutWakeEntry{b.maxArr, b.gen});
        g_cutWakeBars.erase(k);
    }
}
/* (1.12.178): the earliest clock at which any WAITING core can record again, ~0 when none waits.
 * Each waiting core c gets a bound L[c] no earlier than its own clock: a receive from source s
 * resumes no earlier than the oldest message from s already posted to it, or, with none posted,
 * than s's own bound (s sends it later); a receive from any source no earlier than the earliest
 * of the messages posted to it and the other ranks' bounds; a barrier no earlier than its latest
 * arrival so far and, until it is released, the bounds of the ranks that have not arrived. A core
 * that is not waiting is bounded by its clock, an exited one never acts. The bounds are solved
 * together (they only fall, at most one pass per core). A wait whose release cannot be bounded
 * (no information, or a cycle of waits with nothing posted) falls back to the core's own clock,
 * as before. 1.12.176 bounded every waiting rank by the earliest message posted anywhere, so one
 * message waiting for a receiver that was busy elsewhere held the whole replay at a waiting
 * rank's clock (smoke 16-rank bfs, CHANNEL placement: the replay stood still for most of the run). */
static uint64_t g_cutWakeRec[MAX_THREADS];   // (1.12.188): each waiting core's bound on its record axis (the cut hold)
static uint64_t g_cutWakePhase = ~0ull;      // the phase whose barrier computed them
/* (1.12.216) with lift (per core, cycles, signed): each core's clock is taken that much later (the shift its accesses are
 * released at: the release axis, setProcess) and ex (per core) marks a core that bounds nothing (a rank waiting for its
 * settlement, as an exited one); the waiting cores' bounds then go to out (record axis; ~0: none) and the cut's own
 * (g_cutWakeRec) are left as they are */
/* (1.13.2) anyMe >= 0: the receive from any source that rank anyMe makes takes, deterministically, the message posted to
 * it with the earliest stamp (ties: the lowest source rank), once no rank can still post it an earlier one: each other
 * source whose next message to anyMe is not posted yet must be bounded (L, above) later than that stamp, or at it with a
 * higher rank. *anyOut gets the source, or -1 (not decided yet; the receiver asks again). anyTimed false (outside the
 * timed region): the earliest posted one, at once. The cut's own bounds are left as they are (out is required). */
static uint64_t cutWakeBound(const int64_t* lift = nullptr, const uint8_t* ex = nullptr, uint64_t* out = nullptr,
                             int32_t anyMe = -1, int32_t* anyOut = nullptr, bool anyTimed = false) {
    const uint32_t nC = std::min<uint32_t>(zinfo->numCores, MAX_THREADS);
    std::lock_guard<std::mutex> g(g_cutWakeMu);
    cutWakeRebase();
    std::call_once(g_cutWakeRankInit, []() { for (uint32_t i = 0; i < MAX_THREADS; i++) g_cutWakeRankTid[i] = ~0u; });
    static uint32_t tidOf[MAX_THREADS]; static uint64_t L[MAX_THREADS], rr[MAX_THREADS]; static uint32_t st[MAX_THREADS];
    static int64_t dl[MAX_THREADS];   // (1.12.178): rendezvous axis = record axis + dl; L and rr below are on the rendezvous axis
    for (uint32_t c = 0; c < nC; c++) tidOf[c] = ~0u;
    for (uint32_t t = 0; t < MAX_THREADS; t++) if (cids[t] < nC) tidOf[cids[t]] = t;
    for (uint32_t c = 0; c < nC; c++)
        if (g_coreRoiState[c].load(std::memory_order_acquire) == 4 && g_cutWakeCoreTid[c] < MAX_THREADS) tidOf[c] = g_cutWakeCoreTid[c];
    bool anyWait = false;
    for (uint32_t c = 0; c < nC; c++) {
        st[c] = zinfo->cores[c] ? g_coreRoiState[c].load(std::memory_order_acquire) : 2;
        dl[c] = cutRelDelta(c);
        { const int64_t v = (int64_t)cutCoreClock(c, st[c]) + dl[c]; rr[c] = v > 0 ? (uint64_t)v : 0; }
        L[c] = (st[c] == 0 || st[c] == 1) ? rr[c] : ~0ull;
        if (lift && L[c] != ~0ull) { const int64_t v = (int64_t)rr[c] + lift[c]; L[c] = (ex && ex[c]) ? ~0ull : (v > 0 ? (uint64_t)v : 0); }   // (1.12.216)
        if (st[c] == 4) anyWait = true;
    }
    if (!anyWait && !anyOut) return ~0ull;
    const uint32_t N = std::min<uint32_t>(g_mpi_rank_count, MAX_THREADS);
    auto coreOfRank = [&](uint32_t r) -> int {   // the core the rank's thread runs on, or waits on
        const uint32_t t = (r < MAX_THREADS) ? g_cutWakeRankTid[r] : ~0u;
        if (t >= MAX_THREADS) return -1;
        if (cids[t] < nC) return (int)cids[t];
        for (uint32_t c = 0; c < nC; c++) if (st[c] == 4 && tidOf[c] == t) return (int)c;
        return -1;
    };
    auto Lrank = [&](uint32_t r) -> uint64_t { const int c = coreOfRank(r); return c < 0 ? 0 : L[c]; };   // unknown: no bound
    for (uint32_t pass = 0; pass <= nC + 1; pass++) {
        bool changed = false;
        for (uint32_t c = 0; c < nC; c++) {
            if (st[c] != 4) continue;
            const uint32_t t = tidOf[c];
            const uint64_t v = (t < MAX_THREADS) ? g_cutWakeInfo[t] : 0;
            const uint32_t kind = (uint32_t)(v >> 48), me = (uint32_t)v;
            const int32_t src = (int32_t)((v >> 32) & 0xffff) - 1;
            uint64_t cand = 0;   // no information: the core's own clock
            if (g_cutWakeStale == 0 && kind == 1 && me < N) {
                if (src >= 0) {
                    auto it = g_cutWakeMsgs.find(std::make_pair((uint32_t)src, me));
                    cand = (it != g_cutWakeMsgs.end() && !it->second.empty()) ? it->second.front().t : Lrank((uint32_t)src);
                } else {
                    cand = ~0ull;
                    for (auto& m : g_cutWakeMsgs) if (m.first.second == me && !m.second.empty()) cand = std::min(cand, m.second.front().t);
                    for (uint32_t r = 0; r < N; r++) if (r != me) cand = std::min(cand, Lrank(r));
                }
            } else if (g_cutWakeStale == 0 && kind == 2 && me < N && t < MAX_THREADS) {
                const uint64_t k = g_rankBarGen[t];
                auto b = g_cutWakeBars.find(k);
                const uint64_t sofar = (b != g_cutWakeBars.end() && b->second.gen == g_cutWakeGen) ? b->second.maxArr : 0;
                if (b != g_cutWakeBars.end() && b->second.arr >= g_mpi_rank_count) cand = sofar;   // released
                else {
                    uint64_t late = ~0ull;
                    for (uint32_t r = 0; r < N; r++) {
                        if (r == me) continue;
                        const uint32_t tr = g_cutWakeRankTid[r];
                        if (tr >= MAX_THREADS) { late = 0; break; }   // a rank not seen yet: no bound
                        if (g_rankBarGen[tr] < k) late = std::min(late, Lrank(r));
                    }
                    cand = (late == ~0ull) ? sofar : std::max(sofar, late);
                }
            }
            if (ex && ex[c]) continue;   // (1.12.216)
            const int64_t own = lift ? std::max<int64_t>((int64_t)rr[c] + lift[c], 0) : (int64_t)rr[c];   // (1.12.216): lift
            const uint64_t nl = (cand == ~0ull) ? ~0ull : std::max((uint64_t)own, cand);
            if (nl < L[c]) { L[c] = nl; changed = true; }
        }
        if (!changed) break;
    }
    if (anyOut) {   // (1.13.2): see above
        const uint32_t me = (uint32_t)anyMe;
        uint64_t T = ~0ull;
        int32_t pick = -1;
        for (uint32_t r = 0; r < N; r++) {
            if (r == me) continue;
            auto it = g_cutWakeMsgs.find(std::make_pair(r, me));
            if (it == g_cutWakeMsgs.end() || it->second.empty()) continue;
            const CutWakeEntry& e = it->second.front();
            const uint64_t t = (e.gen == g_cutWakeGen) ? e.t : 0;   // posted before the last re-baseline: before every later one
            if (t < T) { T = t; pick = (int32_t)r; }
        }
        for (uint32_t r = 0; anyTimed && pick >= 0 && r < N; r++) {
            if (r == me) continue;
            auto it = g_cutWakeMsgs.find(std::make_pair(r, me));
            if (it != g_cutWakeMsgs.end() && !it->second.empty()) continue;   // its next message to me is posted (above)
            const uint64_t lb = Lrank(r);   // the earliest it can post one (0: not known)
            if (lb < T || (lb == T && (int32_t)r < pick)) pick = -1;
        }
        *anyOut = pick;
        return ~0ull;
    }
    uint64_t b = ~0ull;   // on the record axis: each waiting core's bound moved back by its own dl
    for (uint32_t c = 0; c < nC; c++) {
        if (st[c] != 4 || rr[c] == 0) continue;
        if (out) { const int64_t w = (int64_t)L[c] - dl[c]; out[c] = (L[c] == ~0ull) ? ~0ull : (w > 0 ? (uint64_t)w : 0); continue; }   // (1.12.216)
        const int64_t v = (int64_t)(L[c] == ~0ull ? rr[c] : L[c]) - dl[c];
        b = std::min(b, v > 0 ? (uint64_t)v : 0);
        g_cutWakeRec[c] = v > 0 ? (uint64_t)v : 0;
    }
    if (!out) g_cutWakePhase = zinfo->numPhases;
    return b;
}
static uint64_t cutWakeFloor() {   // the earliest posted wake; ~0 when none
    std::lock_guard<std::mutex> g(g_cutWakeMu);
    cutWakeRebase();
    if (g_cutWakeStale) return 0;
    return g_cutWakeFloor.empty() ? ~0ull : *g_cutWakeFloor.begin();
}

/* 1.12.216 AT THE RENDEZVOUS (thread-MPI ranks on device PEs, inside the ROI, under the DRAM replay's closed loop).
 * The closed loop times a rank's accesses as the rank issues them and reconciles the rank's clock with what they
 * measured. The reconciliation trailed the rank: an access was replayed once the cut had folded its epoch, and it
 * completed later still. At a rendezvous that trail decided the timing: a barrier released at the latest arrival as the
 * ranks' clocks stood, a receive advanced to the send time as the sender's clock stood, and an over-charge not replayed
 * yet could not be given back (the rewind at message-passing entry went no further back than the last fold's cut), so
 * the rank that arrived last with the most over-charge still unreplayed set every rank's release, once per step of
 * every collective. Now:
 *  - THE CONTROLLER'S CLOCK FOLLOWS THE RANKS' REAL TIME (DramEpochReplay::setRealTime; setProcess). A rank's real
 *    time is its clock plus its balance not applied yet: the shift its accesses are released at. Every record goes to
 *    its core's queue as soon as it exists, and the controller runs to the earliest time any PE can still release an
 *    access at -- a running PE's clock plus its shift; a rank waiting on a peer by its wake bound on that axis
 *    (cutWakeBound); a rank waiting for its settlement as below -- so no access is released behind the controller's
 *    clock. One that is all the same (its core's balance shrank after it was recorded, a rewind) makes its rank wait
 *    for the clock, charged to that rank. The epochs are still folded at the cut, for the prices. While the cut hold
 *    pins the cut at 0 (a rank still to enter or run, the ROI opener before its roi_begin) the controller does not run.
 *  - A BARRIER: once its last rank has arrived, every rank is frozen at its arrival and nothing stamped before the
 *    arrivals is still to be recorded. The controller runs until each rank's accesses before its arrival have
 *    completed; each rank's balance then moves its arrival in both directions (an over-charge no further back than the
 *    rank's last rendezvous -- a receive or a release, g_setSyncClk), and the release is the latest settled arrival.
 *    The ranks wait for it at MPI_ADVANCE.
 *  - A MESSAGE: the receiver waits at MPI_RECV until the controller has completed the sender's accesses before its
 *    send and the receiver's before its receive. The arrival is the send time plus the sender's balance before its
 *    send (both ways, bounded by the sender's last rendezvous before it) plus the contention wait and the latency; the
 *    receiver's own balance moves its clock both ways, and it goes on at the later of the two.
 *  A settled rank goes on no earlier than the controller's clock at its settlement: it waits for it.
 *  The controller runs, no further than its bound, until the next waiting rendezvous completes; that one is settled,
 *  and so on. A rank waiting for its settlement goes on no earlier than the accesses its settlement waits for (its own
 *  before its rendezvous, the sender's before its send, the other ranks' before a barrier) complete, after the
 *  controller's clock, so until it is settled it bounds nothing; once settled, it bounds it at the clock it goes on at.
 *  When no PE's clock moved in the phase that ended, none is still to move (held by the cut hold, whose liveness release
 *  no longer counts a rank waiting for its settlement as one that moves, or behind the phases, Core::behindPhase), and
 *  the controller could not run, it runs without the bound to the next completion of a waiting rendezvous' accesses
 *  (counted). A rank waiting for its settlement is not counted as moving, nor as still to move: it moves only once the
 *  controller has run for it; nor is a rank parked in message passing still to move by its phase state (an ALU PE
 *  parked or frozen behind the phases stays so until it runs again).
 * A waiting rank takes the phase barriers without running (Core::heldPhase), its clock frozen; for the cut it stands
 * no earlier than the controller's clock. Its balance waits for the settlement: the phase barriers apply none to it,
 * and its message-passing entries leave it to its next rendezvous. A rank on a host core, and any rendezvous outside
 * the ROI, keeps the reconciliation at message-passing entry (recCommEntry). */
bool pimidPostRoiFree();
struct SetArr { uint32_t tid = 0, core = 0; uint64_t arr = 0, room = 0; DramEpochReplay::SetMark m; int64_t adj = 0; bool advanced = false; };
struct SetBar { std::vector<SetArr> a; bool ok = true, done = false; uint64_t rel = 0; uint32_t advanced = 0; };
struct SetSend { uint64_t t = 0; uint32_t core = ~0u; uint64_t room = 0; DramEpochReplay::SetMark m; bool ok = false; };
struct SetMsg { uint64_t id = 0, room = 0, sRoom = 0, lim = 0, arr = 0, cur = 0, floor = 0; uint32_t tid = 0, core = 0, sCore = ~0u, sFreq = 0; DramEpochReplay::SetMark m, sm;
                bool hasS = false, done = false; double balS = 0.0, balR = 0.0; };
static std::mutex g_setMu;                                       // the tables below
static std::map<uint64_t, SetBar> g_setBars;                    // barrier generation -> its arrivals
static std::map<std::pair<uint32_t, uint32_t>, std::deque<SetSend>> g_setSends;   // (source, destination rank) -> its sends
static std::map<uint64_t, SetMsg> g_setMsgs;                    // the receives waiting for their settlement, in their order
static std::multiset<uint64_t> g_setOpenSends[MAX_THREADS];     // per core: the marks of its sends not received yet
static uint64_t g_setMsgSeq = 0;
static bool g_setSkipped[MAX_THREADS];                          // the rank left its entry reconciliation to its next rendezvous
static uint64_t g_setSyncClk[MAX_THREADS];                      // the core's clock as its last rendezvous placed it (a receive, a release)
static uint64_t g_setBarN = 0, g_setMsgN = 0, g_setForced = 0, g_setUnsettled = 0;
static std::atomic<uint64_t> g_setHeldN{0};
static double g_setMoveLater = 0.0, g_setMoveEarlier = 0.0;
static bool g_setUsed = false;
/* (1.14.0) THE SETTLEMENT DIAGNOSTIC (PIMID_SETTLE_DIAG=1; no timing change, off by default): each positive move a
 * rank takes at a rendezvous (its barrier exit, a receive; settleApply), against the latency its core measured for the
 * accesses it waited for since its previous such rendezvous (the replay's measured ledger), in the rank's own program
 * order. A positive balance is the sum of measured - charged over those accesses (plus the replay's other entries:
 * refund accounting, a flush's wait, a DMA transfer), so a ratio above 1 moves the rank later than its accesses took:
 * a wait counted twice, the class of the out-of-order case of 1.12.291. A sender's balance moves its message's arrival
 * and stays with the sender until its own next such rendezvous. */
static bool g_setDiag = false;
static uint64_t g_setDiagN = 0, g_setDiagOver = 0;
static double g_setDiagMax = 0.0;
static uint32_t g_setDiagMaxCore = 0;
static double g_setDiagCum[MAX_THREADS];
static std::mutex g_setDiagMu;
static void setDiagNote(DramEpochReplay* r, uint32_t core, uint64_t seq, int64_t adj) {   // on the rank's thread
    if (!g_setDiag || !r || core >= MAX_THREADS || !seq) return;
    const double cum = r->measuredBefore(core, seq);
    std::lock_guard<std::mutex> g(g_setDiagMu);
    const double win = cum - g_setDiagCum[core];
    g_setDiagCum[core] = cum;
    if (adj <= 0) return;
    const double ratio = (double)adj / std::max(win, 1.0);
    g_setDiagN++;
    if (ratio > 1.0) g_setDiagOver++;
    if (ratio > g_setDiagMax) { g_setDiagMax = ratio; g_setDiagMaxCore = core; }
}
static inline bool setPe(uint32_t c) {   // a device PE (device scope: every core)
    return c < zinfo->numCores && zinfo->cores[c] && (!g_cosim_mode || (c < device_mask.size() && device_mask[c]));
}
static bool setEligible(uint32_t tid) {   // the rank's rendezvous here is settled
    if (!g_mpi_thread_mode || tid >= MAX_THREADS || !cores[tid]) return false;
    const uint32_t c = cids[tid];
    if (c >= MAX_THREADS || !setPe(c) || cores[tid] != zinfo->cores[c]) return false;
    if (zinfo->terminationConditionMet || pimidPostRoiFree() || !in_roi.load() || !mpi_roi_baselined) return false;
    DramEpochReplay* r = zinfo->dramReplay;
    if (!r || !zinfo->hierarchy.dramEpochReplay || !r->cutMode()) return false;
    if (g_cosim_mode ? (g_cosim_no_offload || g_ranksEnteredN.load() < g_mpi_rank_count) : !g_cutOpenerBegun.load()) return false;
    return r->settles(c);
}
static inline int64_t setAdj(double bal, uint64_t room) {   // whole cycles; an over-charge no further back than `room`
    if (bal >= 1.0) return (int64_t)std::min(bal, 4294967295.0);
    if (bal <= -1.0) return -(int64_t)std::min(-bal, (double)room);
    return 0;
}
static inline uint64_t setRoom(uint32_t tid) {   // the core's clock since its last rendezvous (g_setSyncClk; at most the ROI's)
    const uint32_t c = cids[tid];
    const uint64_t clk = cores[tid]->getCycles();
    const uint64_t r = (c < MAX_THREADS && clk > g_setSyncClk[c]) ? clk - g_setSyncClk[c] : 0;
    return (c < MAX_THREADS) ? std::min(r, cutAxisClock(c)) : 0;
}
static inline void setSyncNote(uint32_t tid) {   // a rendezvous placed the rank's clock
    if (tid < MAX_THREADS && cores[tid] && cids[tid] < MAX_THREADS) g_setSyncClk[cids[tid]] = cores[tid]->getCycles();
}
static void setArrive(uint32_t tid, uint64_t k) {   // MPI_TIME: a barrier arrival
    SetArr a; a.tid = tid;
    const bool ok = setEligible(tid);
    if (ok) {
        a.core = cids[tid]; a.arr = roiRelCycles(tid); a.room = setRoom(tid);
        a.m = zinfo->dramReplay->settleMark(a.core, cutAxisClock(a.core));
        g_setFrozen[a.core].store(1, std::memory_order_release);
    }
    std::lock_guard<std::mutex> g(g_setMu);
    SetBar& b = g_setBars[k];
    if (!ok) b.ok = false;
    b.a.push_back(a);
}
static void setSend(uint32_t tid, uint32_t src, uint32_t dst, uint64_t t) {   // MPI_SEND: the sender's mark
    SetSend s; s.t = t;
    if (setEligible(tid)) {
        s.ok = true; s.core = cids[tid]; s.room = setRoom(tid);
        s.m = zinfo->dramReplay->settleMark(s.core, cutAxisClock(s.core));
    }
    std::lock_guard<std::mutex> g(g_setMu);
    g_setSends[std::make_pair(src, dst)].push_back(s);
    if (s.ok) g_setOpenSends[s.core].insert(s.m.seq);
}
/* a settled receive: the sender's and the receiver's adjustments, and the clock the receiver goes on at (rendezvous axis) */
static int64_t setRecvAt(const SetMsg& x, int64_t& adjS, int64_t& adjR) {
    adjS = x.hasS ? setAdj(x.balS, x.sRoom) : 0;
    const uint32_t rf = coreFreqMHzFor(x.tid);
    if (adjS && x.sFreq && rf && x.sFreq != rf) adjS = (int64_t)std::llround((double)adjS * (double)rf / (double)x.sFreq);   // as the send time
    adjR = setAdj(x.balR, x.room);
    return std::max(std::max((int64_t)x.arr + adjS, (int64_t)x.cur + adjR), (int64_t)x.floor);   // no earlier than the controller's clock
}
static void setCloseSend(uint32_t core, uint64_t seq) {   // under g_setMu: the send's receive is settled (or not settled)
    if (core >= MAX_THREADS) return;
    auto e = g_setOpenSends[core].find(seq);
    if (e != g_setOpenSends[core].end()) g_setOpenSends[core].erase(e);
}
static void setReport() {
    if (!g_setUsed) return;
    g_setUsed = false;
    uint64_t calls = 0, ticks = 0, lateN = 0; double dl = 0.0, rw = 0.0, late = 0.0;
    if (zinfo->dramReplay) zinfo->dramReplay->settleStats(calls, ticks, dl, rw, lateN, late);
    info("[settle] rendezvous settled on the DRAM replay: %lu barrier(s), %lu message(s) (%lu with no PE moving), %lu "
         "rendezvous not settled; %lu held PE-phase(s); %lu replay(s) to a rendezvous (%lu cycles of controller time); "
         "applied at the rendezvous: delayed %.0f, rewound %.0f cycles; arrivals moved by the senders' balances: later "
         "%.0f, earlier %.0f cycles; ROI accesses a core issued behind the controller's clock: %lu (%.0f cycles)",
         (unsigned long)g_setBarN, (unsigned long)g_setMsgN, (unsigned long)g_setForced, (unsigned long)g_setUnsettled,
         (unsigned long)g_setHeldN.load(), (unsigned long)calls, (unsigned long)ticks, dl, rw, g_setMoveLater, g_setMoveEarlier,
         (unsigned long)lateN, late);
    if (g_setDiag)   // (1.14.0)
        info("[settle] diagnostic (PIMID_SETTLE_DIAG): %lu positive move(s) taken at a barrier exit or a receive; the largest"
             " against the latency its core measured since its previous one %.3f (core %u); %lu above 1 (a wait counted twice)",
             (unsigned long)g_setDiagN, g_setDiagMax, g_setDiagMaxCore, (unsigned long)g_setDiagOver);
}

/* ---- Phase actions (called by scheduler at end of phase) ---- */

/* (1.12.188) MESSAGE PASSING ON DEVICE PEs: THE CUT HOLD.
 * Each thread-MPI rank on a device PE stamps its DRAM and NoC records on its own ROI-relative clock. Both replays fold
 * an epoch once the consistent cut (EndOfPhaseActions) has passed it, and an access of epoch k is priced from epoch k-2
 * (DramEpochReplay::kDramReadLagEpochs, PEMemoryInterface::kNocReadLagEpochs), which must be folded by then: the
 * documented premise is that the ranks stay within about a phase of each other. Nothing kept them there. A rank that
 * waited, or (co-simulation) had not entered its PE yet -- the ranks enter one at a time through the host core, a
 * phase or more apart -- fell behind; the cut skipped a rank that had not entered (its clock was still 0), so its
 * records later reached the replay behind its clock and issued as a burst, and a rank running ahead read whichever
 * partial or stale epoch had been fed last. The prices, and the run time, followed the order in which the ranks
 * happened to run (the length of the program's path, a launch's timing). With one-phase NoC epochs the lag is two
 * phases for both.
 * Invariants kept here, at every phase barrier while the window is open (co-simulation: from the first rank's entry
 * while a rank is still to enter or still in its kernel; device scope: from the ROI baseline at the entry barrier to
 * the ROI's end):
 *  (1) PIN: until every rank has entered its PE and run (co-simulation), every rank has left the entry barrier (its
 *      ROI starts there, on its own clock from 0: g_rankRoiStart) and the ROI opener has run its roi_begin, both
 *      cuts stay at 0, so nothing may be folded past them. Neither the opener's PE before its roi_begin nor a rank
 *      still leaving the entry barrier is held.
 *  (2) HOLD: a running PE (ACTIVE, not in a co-simulation rank's post-ROI tail) whose clock is in an epoch past the
 *      DRAM cut's epoch takes the next phase barrier without running (g_peCutHold, the phase loops of every PE core
 *      type); its ROI-relative clock does not move (an in-order or OOO PE books the phase as waiting,
 *      Core::cutHoldWait). An unheld PE is at most in the cut's epoch and advances about one phase per phase, so an
 *      access of epoch k (k <= the cut's epoch + 1) reads epoch k-2, which the cut has passed. The DRAM epoch is one
 *      phase; the NoC epoch is a whole number of phases (one by default) and its cut (the ACTIVE cores only) is never
 *      below the DRAM cut, so its read epoch has been folded too, as has that of the device-time scalars keyed on the
 *      same axis (PEMemoryInterface::cutFrozenScalar; the cut is published to them below).
 *  (3) THE CUT ADVANCES: the PE that pins the cut is never held (it is the minimum). When the cut is pinned by a rank
 *      waiting in a communication bracket on a receive from a known source or on a barrier, the ranks it waits for are
 *      not held either: they may run past the cut's epoch until it resumes (their reads then take the newest folded
 *      epoch, counted by the DRAM replay as reads before the lag).
 *  (4) LIVENESS: a held rank may be one another rank waits for outside what the cut sees (a lock, a futex wait
 *      outside a communication bracket, a receive from any source). A phase with a held PE made progress if the cut
 *      advanced, a rank entered, a free PE (or, while a co-simulation rank is still to enter, the host core) advanced
 *      or holds a running thread, or a thread is in transit (between its host core and its PE, or in a system call
 *      that does not wait on another thread). Otherwise the holds are lifted until the cut advances or a rank enters.
 *      Counted and printed ("liveness release"). Ranks are taken to wait for one another by blocking, as the MPI
 *      library does: a rank that has not entered and spins on the host on a rank that has would keep the host core
 *      advancing and the holds in place.
 * Outside the window nothing is held. A held phase is simulated time of no core: the held clocks stamp nothing, so
 * the ranks' timing is that of ranks started together on their ROI-relative clocks, the axis their records use. */
static std::atomic<uint8_t> g_cutHoldAny{0};
/* a thread that left its core for a system call that can wait on another thread (a futex wait that sleeps,
 * futex_waitv, a read, poll or select): set at the call (syscall_cb), cleared at its return (syscall_ret_cb) */
static std::atomic<uint8_t> g_cutInWait[MAX_THREADS];
static uint64_t g_cutHoldPhases = 0, g_cutHoldPePhases = 0, g_cutHoldLifts = 0, g_cutHoldPinPhases = 0;
static bool g_cutHoldUsed = false;
static void cutHoldReport() {
    setReport();   // (1.12.216)
    if (!g_cutHoldUsed) return;
    g_cutHoldUsed = false;
    info("[cut-hold] message passing on device PEs: %lu phase(s) with a held PE (%lu PE-phases), %lu phase(s) "
         "pinned at 0 until every rank ran, %lu liveness release(s)", (unsigned long)g_cutHoldPhases,
         (unsigned long)g_cutHoldPePhases, (unsigned long)g_cutHoldPinPhases, (unsigned long)g_cutHoldLifts);
}
static void mpiCutHold(uint64_t& cut, uint64_t& cutDram) {
    static bool lifted = false; static uint64_t liftCut = 0; static uint32_t liftEnt = 0;
    static uint64_t lastCyc[MAX_THREADS]; static uint64_t lastCutDram = 0; static uint32_t lastEnt = 0;
    const uint32_t n = std::min<uint32_t>(zinfo->numCores, MAX_THREADS);
    const uint32_t ent = g_cosim_mode ? g_ranksEnteredN.load() : 0;
    /* the window. Co-simulation: a rank has entered, and a rank is still to enter or still in its kernel (rank 0's
     * roi_end clears g_in_device_region while the other ranks are still in theirs, so that flag does not tell).
     * Device scope: from the ROI baseline (the entry barrier) to the ROI's end (the last rank's closing-barrier
     * arrival). */
    const bool opened = g_cutOpenerBegun.load() && ranksRoiStarted();   // (1.12.199): and every rank's ROI has started
    const bool win = g_cosim_mode ? (ent > 0 && (g_deviceWorkers.load() > 0 || ent < g_mpi_rank_count))
                                  : (!zinfo->terminationConditionMet && (!opened || in_roi.load()));
    if (!win) {
        if (g_cutHoldAny.load()) for (uint32_t c = 0; c < n; c++) g_peCutHold[c].store(0, std::memory_order_release);
        g_cutHoldAny.store(0); lifted = false;
        g_setPinned = false;   // (1.12.216)
        cutHoldReport();
        return;
    }
    g_cutHoldUsed = true;
    /* device scope: every core is a PE; the clock axis is the one the cut uses (EndOfPhaseActions) */
    auto isPe = [&](uint32_t c) { return zinfo->cores[c] && (!g_cosim_mode || (c < device_mask.size() && device_mask[c])); };
    auto rrOf = [&](uint32_t c) {
        const uint64_t cyc = zinfo->cores[c]->getCycles();
        if (!g_cosim_mode || zinfo->cores[c]->pimidCacheDevice) return PEMemoryInterface::roiRelOf(c, cyc);   // (1.12.189): a signed origin; (1.12.287): core.h
        const uint64_t base = zinfo->cores[c]->getRoiBaseCycle();
        return (cyc > base) ? cyc - base : 0;
    };
    /* (1) the pin: a PE that an entered rank runs on has a clock past its ROI baseline once it has run; until as many
     * PEs have run as ranks have entered (at most one rank per PE), one of them has not */
    uint32_t nPe = 0, started = 0;
    for (uint32_t c = 0; c < n; c++) {
        if (!isPe(c)) continue;
        nPe++;
        if (g_peTailRun[c] || rrOf(c) > 0) started++;
    }
    /* the ROI opener (rank 0, which runs on the process's main thread, thread 0) runs its roi_begin the line after
     * the entry barrier: until then its PE is not held and the pin stays */
    const uint32_t oc = (!opened && thread_initialized[0]) ? cids[0] : ~0u;
    /* (1.12.199): a rank still leaving the entry barrier is not held either (it has to run to start its ROI) */
    static uint8_t entryPend[MAX_THREADS];
    for (uint32_t c = 0; c < n; c++) entryPend[c] = 0;
    if (!ranksRoiStarted())
        for (uint32_t t = 0; t < MAX_THREADS; t++)
            if (g_rankRoiStart[t] != 3 && g_rankBarGen[t] == g_entryBarGen && cids[t] < n) entryPend[cids[t]] = 1;
    const bool pin = !opened || (g_cosim_mode && (ent < g_mpi_rank_count || started < std::min(ent, nPe)));
    if (pin) { cut = 0; cutDram = 0; g_cutHoldPinPhases++; }
    g_setPinned = pin;   // (1.12.216): see setProcess
    /* (4) liveness, judged on the phase that just ended */
    bool progress = (cutDram != ~0ull && cutDram > lastCutDram) || ent > lastEnt;
    for (uint32_t c = 0; c < n; c++) {
        Core* co = zinfo->cores[c];
        if (!co) continue;
        const uint64_t cy = co->getCycles();
        /* a free core that advanced, or that holds a running thread (its clock is past the phase that ended: it runs
         * once the phase grid reaches it); the host core counts while a co-simulation rank is still to enter */
        if (!g_peCutHold[c].load(std::memory_order_acquire) && !g_setFrozen[c].load(std::memory_order_acquire) && (isPe(c) || pin) &&   // (1.12.216): g_setFrozen
            (cy != lastCyc[c] || zinfo->sched->coreRunsThread(c))) progress = true;
        lastCyc[c] = cy;
    }
    /* a thread in transit (between its host core and its PE, or in a system call that does not wait on another
     * thread) comes back by itself */
    if (!progress && g_cutHoldAny.load() &&
        zinfo->sched->anyThreadInTransit([](uint32_t t) { return t >= MAX_THREADS || g_cutInWait[t].load(std::memory_order_acquire) != 0; }))
        progress = true;
    if (g_cutHoldAny.load() && !progress && !lifted) { lifted = true; liftCut = cutDram; liftEnt = ent; g_cutHoldLifts++; }
    else if (lifted && ((cutDram != ~0ull && cutDram > liftCut) || ent > liftEnt)) lifted = false;
    if (cutDram != ~0ull) lastCutDram = cutDram;
    lastEnt = ent;
    /* (2) the hold */
    const uint64_t Ed = (uint64_t)(pimidEpochPl() > 0 ? pimidEpochPl() : 10000) * DramEpochReplay::epochPhases();   // (1.12.283): the device's epoch
    const uint64_t cutE = (cutDram == ~0ull) ? ~0ull : cutDram / Ed;
    /* (3) the cut can advance: the core that pins it is never held (it is the minimum), and when it is a rank waiting
     * on others -- a receive from a known source, a barrier -- the ranks it waits for are not held either */
    static uint8_t needed[MAX_THREADS];
    for (uint32_t c = 0; c < n; c++) needed[c] = 0;
    if (!pin && cutDram != ~0ull && g_cutWakePhase == zinfo->numPhases) {
        std::lock_guard<std::mutex> g(g_cutWakeMu);
        for (uint32_t c = 0; c < n; c++) {
            if (g_coreRoiState[c].load(std::memory_order_acquire) != 4 || g_cutWakeRec[c] != cutDram) continue;
            const uint32_t t = g_cutWakeCoreTid[c];
            const uint64_t v = (t < MAX_THREADS) ? g_cutWakeInfo[t] : 0;
            const uint32_t kind = (uint32_t)(v >> 48), me = (uint32_t)v;
            const int32_t src = (int32_t)((v >> 32) & 0xffff) - 1;
            if (kind == 1 && src >= 0 && (uint32_t)src < MAX_THREADS) {   // a receive from src
                const uint32_t ts = g_cutWakeRankTid[src];
                if (ts < MAX_THREADS && cids[ts] < n) needed[cids[ts]] = 1;
            } else if (kind == 2 && t < MAX_THREADS) {   // a barrier: the ranks that have not arrived
                const uint64_t k = g_rankBarGen[t];
                for (uint32_t r = 0; r < g_mpi_rank_count && r < MAX_THREADS; r++) {
                    const uint32_t tr = g_cutWakeRankTid[r];
                    if (r != me && tr < MAX_THREADS && g_rankBarGen[tr] < k && cids[tr] < n) needed[cids[tr]] = 1;
                }
            }   // a receive from any source, or no information: left to the liveness release below
        }
    }
    uint32_t held = 0;
    for (uint32_t c = 0; c < n; c++) {
        bool h = false;
        if (!lifted && cutE != ~0ull && isPe(c) && !g_peTailRun[c] && c != oc && !needed[c] && !entryPend[c] &&
            g_coreRoiState[c].load(std::memory_order_acquire) == 0) {
            const uint64_t rr = rrOf(c);
            h = rr > 0 && rr / Ed >= cutE + 1;
        }
        g_peCutHold[c].store(h ? 1 : 0, std::memory_order_release);
        held += h ? 1 : 0;
    }
    g_cutHoldAny.store(held > 0 ? 1 : 0);
    if (held) { g_cutHoldPhases++; g_cutHoldPePhases += held; }
}

/* (1.12.216) at the phase barrier, after the folds: the controller runs on the ranks' real time, and settles the rendezvous
 * whose accesses complete on the way (see "settle at the rendezvous" above) */
static void setProcess() {
    DramEpochReplay* r = zinfo->dramReplay;
    if (!r || zinfo->terminationConditionMet) return;
    const bool rt = !(g_cosim_mode && g_cosim_no_offload);   // a no-offload run's records are on the phase grid
    r->setRealTime(rt);
    {   // (1.14.0) the settlement diagnostic: its measured ledger from the first phase on
        static bool diagRead = false;
        if (!diagRead) {
            diagRead = true;
            const char* e = getenv("PIMID_SETTLE_DIAG");
            g_setDiag = e && !strcmp(e, "1");
            if (g_setDiag) r->setMeasuredLedger(true);
        }
    }
    if (!rt || g_setPinned) return;   // until every rank has entered and run (the cut hold's pin), as the cut stays at 0
    std::lock_guard<std::mutex> g(g_setMu);
    const uint32_t n = std::min<uint32_t>(zinfo->numCores, MAX_THREADS);
    static int64_t lift[MAX_THREADS]; static uint8_t ex[MAX_THREADS]; static uint64_t wout[MAX_THREADS], lastClk[MAX_THREADS];
    std::vector<uint64_t> goes(n, ~0ull), bnd(n, ~0ull);   // a rank settled here goes on at; each PE's bound (stamps' axis)
    auto clockOf = [&](uint32_t c) -> uint64_t {   // the clock the PE records from (as the cut)
        const uint32_t st = g_coreRoiState[c].load(std::memory_order_acquire);
        const uint64_t rr = cutAxisClock(c);
        return ((st == 1 || st == 4) && g_cutFrozenRr[c] < rr) ? g_cutFrozenRr[c] : rr;
    };
    /* a PE runs, or is still to (held by the cut hold, or active and behind the phases), or its clock moved. A rank
     * waiting for its settlement counts as none of these: it moves only once the controller has completed what its
     * settlement waits for (that the controller ran is `ran` below); its clock is the controller's while it waits
     * (cutAxisClock). A rank parked in message passing (quiescent, waiting or vacated) is not still to move by its
     * phase state either: it takes no phase barrier and moves when its wait ends. An ALU PE keeps its clock through the
     * phases it does not run in, so one parked or frozen past its phase end stays behind the phases until it runs again
     * (Core::heldPhase): counted, such a rank kept the unbounded run below from ever starting. */
    bool moved = false;
    for (uint32_t c = 0; c < n; c++) {
        if (!setPe(c)) continue;
        const uint64_t v = clockOf(c);
        const uint32_t st = g_coreRoiState[c].load(std::memory_order_acquire);
        const bool frz = g_setFrozen[c].load(std::memory_order_acquire);
        if (!frz && (v != lastClk[c] || g_peCutHold[c].load(std::memory_order_acquire) ||
                     (st == 0 && (zinfo->cores[c]->behindPhase() || zinfo->sched->coreRunsThread(c))))) moved = true;
        lastClk[c] = v;
    }
    /* per PE, the earliest controller time (stamps' axis) its next access can be released at: its clock plus the shift
     * its accesses are released at (signed: an over-charged blocking core's go early); a rank waiting on a peer by its
     * wake bound on that axis (cutWakeBound). A rank waiting for its settlement bounds nothing until it is settled: it
     * goes on no earlier than the accesses its settlement waits for complete (its own before its rendezvous, the
     * sender's before its send: the arrival carries the sender's balance; the other ranks' at a barrier: the release
     * is the latest settled arrival), which is after the controller's clock; once settled, it bounds the controller
     * at the clock it goes on at. An exited PE, or one that has not run in the ROI, bounds nothing. */
    const bool follow = r->followsBalance();   // (1.14.27): see DramEpochReplay::setClocks
    std::vector<std::pair<uint32_t, uint64_t>> dyn;
    auto bounds = [&]() {
        dyn.clear();
        for (uint32_t c = 0; c < n; c++) {
            lift[c] = 0; ex[c] = 0; wout[c] = ~0ull;
            if (!setPe(c)) continue;
            lift[c] = (int64_t)std::llround(r->shiftOf(c));
            if (g_setFrozen[c].load(std::memory_order_acquire) && goes[c] == ~0ull) ex[c] = 1;
        }
        cutWakeBound(lift, ex, wout);
        for (uint32_t c = 0; c < n; c++) {
            bnd[c] = ~0ull;
            if (!setPe(c)) continue;
            if (goes[c] != ~0ull) { bnd[c] = goes[c]; continue; }
            const uint32_t st = g_coreRoiState[c].load(std::memory_order_acquire);
            const uint64_t ck = clockOf(c);
            if (st == 2 || st == 3 || ck == 0 || ex[c]) continue;
            if (st == 4) { bnd[c] = wout[c]; continue; }
            if (follow && !zinfo->cores[c]->asOOOCore()) { dyn.push_back(std::make_pair(c, ck)); continue; }
            const int64_t v = (int64_t)ck + lift[c];
            bnd[c] = v > 0 ? (uint64_t)v : 0;
        }
        if (follow) r->setClocks(dyn);
    };
    /* the rendezvous waiting for their settlement: a barrier whose last rank has arrived, then the receives by the
     * latest stamp their two ranks had recorded (then by core) */
    struct Item { SetBar* b; SetMsg* m; std::vector<std::pair<uint32_t, uint64_t>> set; uint64_t lim; uint32_t core; };
    auto items = [&]() {
        std::vector<Item> v, ms;
        for (auto& kv : g_setBars) {
            SetBar& b = kv.second;
            if (b.done || !b.ok || b.a.size() < g_mpi_rank_count) continue;
            Item it{&b, nullptr, {}, 0, 0};
            for (const SetArr& a : b.a) it.set.push_back(std::make_pair(a.core, a.m.seq));
            v.push_back(it);
        }
        for (auto& kv : g_setMsgs) {
            SetMsg& m = kv.second;
            if (m.done) continue;
            Item it{nullptr, &m, {std::make_pair(m.core, m.m.seq)}, m.lim, m.core};
            if (m.hasS) it.set.push_back(std::make_pair(m.sCore, m.sm.seq));
            ms.push_back(it);
        }
        std::sort(ms.begin(), ms.end(), [](const Item& a, const Item& b) { return a.lim != b.lim ? a.lim < b.lim : a.core < b.core; });
        v.insert(v.end(), ms.begin(), ms.end());
        return v;
    };
    auto finish = [&](Item& it) {
        if (it.b) {   // the release: the latest settled arrival
            SetBar& b = *it.b;
            uint64_t rel = 0;
            for (SetArr& a : b.a) {
                a.adj = setAdj(r->balanceAt(a.core, a.m.seq), a.room);
                const int64_t s = (int64_t)a.arr + a.adj;
                if (s > 0 && (uint64_t)s > rel) rel = (uint64_t)s;
            }
            const uint64_t now = r->clockCycles();   // no rank goes on before the controller's clock: it waits for it
            for (const SetArr& a : b.a) { const int64_t f = (int64_t)now + cutRelDelta(a.core); if (f > 0 && (uint64_t)f > rel) rel = (uint64_t)f; }
            b.rel = rel; b.done = true; g_setBarN++; g_setUsed = true;
            for (const SetArr& a : b.a)
                if (a.core < n) { const int64_t v = (int64_t)rel - cutRelDelta(a.core); goes[a.core] = v > 0 ? (uint64_t)v : 0; }
            return;
        }
        SetMsg& m = *it.m;
        m.balR = r->balanceAt(m.core, m.m.seq);
        m.balS = m.hasS ? r->balanceAt(m.sCore, m.sm.seq) : 0.0;
        m.done = true; g_setMsgN++; g_setUsed = true;
        { const int64_t f = (int64_t)r->clockCycles() + cutRelDelta(m.core); m.floor = f > 0 ? (uint64_t)f : 0; }   // see setRecvAt
        if (m.core < n) {   // it goes on at its settled clock
            int64_t aS = 0, aR = 0;
            const int64_t v = (m.arr ? setRecvAt(m, aS, aR) : (int64_t)relAxisClock(m.core)) - cutRelDelta(m.core);
            goes[m.core] = v > 0 ? (uint64_t)v : 0;
        }
    };
    /* the controller runs, no further than any PE's next access, until the next rendezvous whose ranks' accesses before
     * their marks have all completed (it is settled, and its ranks bound the next ones by the clocks they go on at), or
     * until one more of those ranks has none open (it bounds the controller from then on) */
    bool ran = false, any = false;
    for (;;) {
        std::vector<Item> v = items();
        if (v.empty()) break;
        bounds();
        uint64_t until = ~0ull;
        for (uint32_t c = 0; c < n; c++) until = std::min(until, bnd[c]);
        std::vector<std::vector<std::pair<uint32_t, uint64_t>>> sets;
        for (const Item& it : v) sets.push_back(it.set);
        bool rn = false, st = false;
        const std::vector<size_t> done = r->settleNext(sets, until, rn, st);
        if (rn) ran = true;
        if (done.empty() && !st) break;
        for (size_t k : done) finish(v[k]);
        if (!done.empty()) any = true;
    }
    if (!any && !ran && !moved) {   // nothing moved and the controller could not run: it runs to the next completion unbounded
        std::vector<Item> v = items();
        if (!v.empty()) {
            std::vector<std::vector<std::pair<uint32_t, uint64_t>>> sets;
            for (const Item& it : v) sets.push_back(it.set);
            bool rn = false, st = false;
            if (follow) r->setClocks({});
            const std::vector<size_t> done = r->settleNext(sets, ~0ull, rn, st);
            for (size_t k : done) finish(v[k]);
            g_setForced++;
        }
    }
    /* the controller's clock to the ranks' real time: the earliest time any PE can still release an access at */
    bounds();
    {
        uint64_t until = ~0ull;
        for (uint32_t c = 0; c < n; c++) until = std::min(until, bnd[c]);
        r->runTo(until);
        if (follow) r->setClocks({});
    }
    /* each PE's balance entries before its earliest mark still to be settled are folded */
    std::vector<uint64_t> below(n, ~0ull);
    for (uint32_t c = 0; c < n; c++) if (!g_setOpenSends[c].empty()) below[c] = *g_setOpenSends[c].begin();
    for (const auto& kv : g_setBars)
        if (!kv.second.done) for (const SetArr& a : kv.second.a) if (a.m.seq && a.core < n) below[a.core] = std::min(below[a.core], a.m.seq);
    for (const auto& kv : g_setMsgs) if (!kv.second.done && kv.second.core < n) below[kv.second.core] = std::min(below[kv.second.core], kv.second.m.seq);
    for (uint32_t c = 0; c < n; c++) if (setPe(c)) r->settlePrune(c, below[c]);
}

/* (1.14.27) pim.relay: the message relay of each rank (msg_relay.h), its guest operations (misc/hooks/pimid_msg.h) and its replay */
#include "msg_relay.h"
#include <sys/prctl.h>
#define ZSIM_MAGIC_OP_MSG 2080
static MsgRelay* g_relay = nullptr;
static double g_relayPer = 1.0, g_relayPlanned = 0.0, g_relayNs = 1.0;   // memory clocks per element cycle; planned until; ns per memory clock
static uint32_t g_relayPes = 0;
static double g_relayGap = 0.0; static uint64_t g_relayGaps = 0, g_relayCalls = 0; static int g_relayDbg = 0;
static std::vector<uint32_t> g_relayUnit;                    // each element's bank, as a placement unit
static std::vector<uint64_t> g_relayOut;                     // bytes each element's controller has written to its mailbox
static uint64_t g_relayOutRow = 0, g_relayRowLines = 1, g_relayRing = 1;
static std::mutex g_relayMu;
static void relayCreate() {
    if (!zinfo || !zinfo->hierarchy.relay.on || !zinfo->dramReplay) return;
    if (g_relay) panic("pim.relay: the program opens a second region; the relays work in one");
    if (!zinfo->dramReplay->cutMode() || (zinfo->garnetNetwork && zinfo->garnetNetwork->closedLoop())) panic("pim.relay needs the memory replayed at the phase's end (it does not work with simulation.det_closed_loop, nor with the memory model of separate processes)");
    if (getenv("PIMID_DEBUG_PTRACE")) prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);   // a debugger may attach
    const auto& h = zinfo->hierarchy; const auto& y = h.relay;
    DramEpochReplay::RelayPart p;
    if (!zinfo->dramReplay->relayPart(p)) panic("pim.relay: this memory has no controller that carries a relay");
    if (h.placementLevel != 1 || h.pesPerMC > 1) panic("pim.relay needs one element per bank (pim.placement.level: BANK)");
    MsgRelay::Cfg c;
    c.ranksPerChannel = std::max(1u, h.ranksPerChannel); c.ranks = std::max(1u, h.dramChannels) * c.ranksPerChannel;
    c.chips = std::max(1u, h.chipsPerRank); c.banksPerGroup = std::max(1u, h.banksPerBG); c.banks = c.banksPerGroup * std::max(1u, h.bgPerChip);
    if (c.banks > 64) panic("pim.relay: at most 64 banks per chip (%u)", c.banks);
    c.granule = y.granule; c.colBytes = p.colBytes; c.stateBits = y.stateBits; c.stateInterval = y.stateInterval * p.perCycle;
    c.host = y.host;
    const double rc = c.host ? 1.0 : 1e3 / y.clockMhz / p.nsPerClock;       // memory clocks per relay clock
    c.minInterval = y.minIntervalNs / p.nsPerClock; c.routerBytes = y.routerBytes / rc; c.routerDelay = y.routerDelay * rc;
    c.bankBuffer = y.bankBuffer; c.backup = y.backup; c.rankMailbox = y.rankMailbox; c.peMailbox = y.peMailbox; c.parallel = y.parallel; c.wake = y.wake * p.perCycle;
    c.rcd = p.rcd; c.cl = p.cl; c.cwl = p.cwl; c.bl = p.bl; c.ccdl = p.ccdl; c.ccds = p.ccds; c.ccdlw = p.ccdlw; c.rows = p.rows; c.rowCols = p.rowCols;
    if (!c.host && (c.granule > c.bankBuffer || c.granule < MsgRelay::kMax)) panic("pim.relay: the granule (%u B) must hold a message (64 B) and fit a bank's buffer (%u B)", c.granule, c.bankBuffer);
    const uint64_t ep = (uint64_t)pimidPlDev() * (c.host ? 1 : DramEpochReplay::epochPhases());   // the relays plan from what the memory has done; the end of a round needs the phases only
    if (ep * 4 > y.stateInterval)
        panic("pim.relay: the memory is replayed every %lu element cycles, and the relays plan from what it has done: set simulation.dram_epoch_cycles (and the simulated phase, %lu cycles) to at most "
              "a quarter of pim.relay.state_interval_cycles (%u)", (unsigned long)ep, (unsigned long)pimidPlDev(), y.stateInterval);
    const uint32_t whole = c.chips * c.granule;              // a transfer brings one granule of every chip, and goes only when it has room
    if (!c.host && (c.backup < whole || c.rankMailbox < whole))
        panic("pim.relay.%s is %u B: a transfer brings %u chips x %u B = %u B and could never go; it must be %u or more", c.backup < whole ? "backup_buffer_bytes" : "rank_mailbox_bytes",
              c.backup < whole ? c.backup : c.rankMailbox, c.chips, c.granule, whole, whole);
    const uint64_t ring = std::max<uint64_t>(1, c.peMailbox / std::max<uint64_t>(1, c.rowCols * c.colBytes));
    if (2 * ring >= c.rows) panic("pim.relay: the mailboxes (2 x %u B) do not fit a bank", c.peMailbox);
    c.outRow = c.rows - 2 * ring; c.inRow = c.rows - ring;   // the last rows of each bank
    g_relayOutRow = c.outRow; g_relayRing = ring; g_relayRowLines = std::max<uint64_t>(1, (uint64_t)c.rowCols * c.colBytes >> lineBits);
    g_relayPes = std::min<uint32_t>(zinfo->peMiN, c.ranks * c.chips * c.banks);
    std::vector<MsgRelay::Loc> loc;
    for (uint32_t i = 0; i < g_relayPes; i++) {
        uint32_t u = 0, un = 0;   // the element's own bank
        if (!((PEMemoryInterface*)zinfo->peMiList[i])->contiguousCoverage(&u, &un)) panic("pim.relay: element %u has no bank of its own (pim.mapping)", i);
        g_relayUnit.push_back(u);
        const HierPos q = unitToHierPos(u, h.placementLevel, h.subarraysPerBank, h.banksPerBG, h.bgPerChip, h.chipsPerRank, h.ranksPerChannel);
        for (uint32_t j = 0; j + 1 < g_relayUnit.size(); j++) if (g_relayUnit[j] == u) panic("pim.relay: elements %u and %u share a bank: one element per bank (pim.mapping)", j, i);
        loc.push_back(MsgRelay::Loc{(uint32_t)q.channel * c.ranksPerChannel + (uint32_t)q.rank, (uint32_t)q.chip, (uint32_t)q.bank_group * c.banksPerGroup + (uint32_t)q.bank});
    }
    g_relayPer = p.perCycle; g_relayNs = p.nsPerClock; g_relayOut.assign(g_relayPes, 0);
    const uint32_t rpc = c.ranksPerChannel, lanes = std::max(1u, c.parallel);
    g_relay = new MsgRelay(c, loc, [rpc, lanes](const MsgRelay::Train& t) {
        DramEpochReplay::RelayTrain r;
        r.at = (uint64_t)t.at; r.ch = t.rank / rpc; r.rank = t.rank % rpc; r.bank = t.bank; r.row = t.row; r.col = t.col; r.bursts = t.bursts; r.wr = t.wr; r.state = t.state; r.lane = t.rank * lanes + t.wire;
        auto done = t.done;
        r.done = [done](uint64_t first, uint64_t end) { done((double)first, (double)end); };
        zinfo->dramReplay->relayPush(r);
    });
    if (c.host) { info("[relay] no relay: host threads carry the messages of %u element(s); mailboxes of %u B, the end of a round is seen every %.0f clocks [(1.14.27)]", g_relayPes, c.peMailbox, c.stateInterval); return; }
    info("[relay] a message relay in each of %u rank(s): %u chips x %u banks, %u element(s); a transfer moves %u B per chip (%.0f clocks read, %.0f written, planned), state every %.0f clocks "
         "(%u bursts), part-filled transfers every %.0f clocks at the most, %u transfer(s) at once [(1.14.27)]", c.ranks, c.chips, c.banks, g_relayPes, c.granule, g_relay->base(false),
         g_relay->base(true), c.stateInterval, g_relay->stateBursts(), g_relay->interval(), c.parallel);
}
static double relayClock(uint32_t cid, uint64_t raw) { return (double)PEMemoryInterface::cutRoiRel(cid, raw) * g_relayPer; }
/* at a phase's end: what the relays do in the next phase */
static void relayPhase() {
    if (!g_relay || !zinfo->hierarchy.mpiNocBaselined) return;
    uint64_t m = 0;
    for (uint32_t c = 0; c < zinfo->numCores && c < MAX_THREADS; c++) {
        Core* co = zinfo->cores[c];
        if (!co || g_coreRoiState[c].load(std::memory_order_acquire) != 0) continue;
        const uint64_t e = co->pimidPhaseEnd();
        if (!e || ((co->wakeStampable() || co->pimidCacheDevice) && PEMemoryInterface::cutRoiRelOwn(c, co->pimidRawCycle()) == 0)) continue;
        m = std::max(m, PEMemoryInterface::cutRoiRel(c, e));
    }
    const double t1 = (double)m * g_relayPer;
    if (t1 <= g_relayPlanned) return;
    const uint64_t pl = pimidPlDev();
    const double t0 = std::max(g_relayPlanned, (double)(m > pl ? m - pl : 0) * g_relayPer);
    g_relayCalls++; if (t0 > g_relayPlanned + 1e-6) { g_relayGap += t0 - g_relayPlanned; g_relayGaps++; }
    static const char* dbg = getenv("PIMID_RELAY_PHASES");
    if (dbg && g_relay->opened() && g_relayDbg < atoi(dbg)) {
        g_relayDbg++; uint64_t lo = ~0ull; for (uint32_t c = 0; c < zinfo->numCores && c < MAX_THREADS; c++) if (zinfo->cores[c] && zinfo->cores[c]->pimidPhaseEnd()) lo = std::min(lo, PEMemoryInterface::cutRoiRel(c, zinfo->cores[c]->pimidPhaseEnd()));
        info("[relay] phase %lu: planned until %.0f, now %.0f to %.0f clocks; phase ends of the cores %lu to %lu cycles, pl %lu", (unsigned long)zinfo->numPhases, g_relayPlanned, t0, t1, (unsigned long)lo, (unsigned long)m, (unsigned long)pl);
    }
    static int shown = 0;
    if (dbg && g_relay->opened() && shown < atoi(dbg)) {
        shown++; double re, o, e, mo[2]; size_t n; g_relay->look(0, re, o, e, n, mo);
        info("[relay] plan %.0f to %.0f, the memory is at %lu: last measured end %.0f (%.0f before), %zu not measured, free %.0f at the earliest, %.0f expected; usual delay %.1f %.1f", t0, t1, (unsigned long)zinfo->dramReplay->relayNow(), re, t0 - re, n, o, e, mo[0], mo[1]);
    }
    g_relay->plan(t0, t1);
    g_relayPlanned = t1;
}
static bool relayRead(uint64_t va, void* d, uint32_t n);
static bool relayWrite(uint64_t va, const void* d, uint32_t n);
static void relayOp(uint32_t vcpu, uint32_t tid) {
    uint64_t a = 0, m[8] = {};
    if (!zinfo || tid >= MAX_THREADS || !readRdx(&a) || !a || !relayRead(a, m, sizeof(m))) return;
    uint64_t ans[4] = {0, 0, 0, 0};
    const uint32_t cid = cids[tid];
    Core* co = cid < zinfo->numCores ? zinfo->cores[cid] : nullptr;
    if (!g_relay || !co) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) warn("[relay] a message operation %s: it answers 0", zinfo->hierarchy.relay.on ? "before the region" : "without pim.relay");
        relayWrite(a + 32, ans, sizeof(ans));
        return;
    }
    const uint64_t pend = !g_sysMode ? 0 : co->pimidDeviceGrid() ? pimidHostToDev(g_sysPendCycles[tid]) : g_sysPendCycles[tid];   // pending costs are host cycles
    double t = relayClock(cid, co->pimidRawCycle() + pend);
    const double t0 = t;
    uint32_t first = 0;
    const bool dev = pimidDeviceNodeCore(cid, &first);
    const uint32_t pe = dev && cid >= first ? cid - first : !g_cosim_mode && !zinfo->nodeMap.numNodes ? cid : ~0u;   // a device run: every core is an element
    switch (m[0]) {
        case 1: g_relay->open((uint32_t)m[1]); ans[0] = 1; break;
        case 2: {
            uint8_t b[MsgRelay::kMax];
            if (pe >= g_relayPes || !m[3] || m[3] > sizeof(b)) panic("[relay] a send of %lu B by core %u: elements send, at most 64 B", (unsigned long)m[3], cid);
            if (!relayRead(m[2], b, (uint32_t)m[3])) break;
            ans[0] = g_relay->send(pe, (uint32_t)m[1], b, (uint32_t)m[3], t);
            if (ans[0]) {   // the controller writes it behind the last one: a line's write when the line is begun; nobody waits for it
                const uint64_t from = g_relayOut[pe], to = from + m[3];
                g_relayOut[pe] = to;
                for (uint64_t l = (from + (1u << lineBits) - 1) >> lineBits; l << lineBits < to; l++) {
                    const uint64_t stamp = PEMemoryInterface::cutRoiRel(cid, co->pimidRawCycle() + pend);
                    const uint64_t el = (uint64_t)(pimidEpochPl() > 0 ? pimidEpochPl() : 10000) * DramEpochReplay::epochPhases();
                    zinfo->dramReplay->record(stamp / el, stamp, g_relayUnit[pe], 0, g_relayOutRow + l / g_relayRowLines % g_relayRing, l, true, pe, 0, false, ~0u, false);
                }
            }
            break;
        }
        case 3: case 10: {   // 3: an element waits; 10: it looks
            if (pe >= g_relayPes) panic("[relay] a take by core %u, which is no element", cid);
            if (m[2] < MsgRelay::kMax) panic("[relay] a take with room for %lu B: a message may have %u", (unsigned long)m[2], MsgRelay::kMax);
            static thread_local std::vector<MsgRelay::Msg> got;
            static thread_local std::vector<uint8_t> buf;
            const double end = relayClock(cid, co->pimidPhaseEnd());
            ans[0] = (uint64_t)(m[0] == 10 ? g_relay->look(pe, t, got, (uint32_t)m[2]) : g_relay->take(pe, t, end, got, (uint32_t)m[2]));
            ans[3] = (uint64_t)t;
            if (ans[0] == 1) {
                buf.clear();
                for (const MsgRelay::Msg& g : got) buf.insert(buf.end(), g.d, g.d + g.bytes);
                if (!relayWrite(m[1], buf.data(), (uint32_t)buf.size())) panic("[relay] the buffer of element %u at 0x%lx is not in memory: write to it before", pe, (unsigned long)m[1]);
                ans[1] = buf.size(); ans[2] = got.size();
            } else if (ans[0] == 2) ans[2] = g_relay->tally();
            uint64_t cyc = t > t0 ? (uint64_t)std::ceil((t - t0) / g_relayPer - 1e-6) : 0;
            if (!ans[0] && m[0] == 3) cyc++;   // past the phase's end: the barrier comes next
            if (cyc) { if (g_sysMode && !co->pimidDeviceGrid()) sysCharge(tid, cyc); else co->addDelay((uint32_t)std::min<uint64_t>(cyc, 1u << 30)); }
            break;
        }
        case 7: if (pe >= g_relayPes) panic("[relay] a note by core %u, which is no element", cid); g_relay->note(pe, m[1]); ans[0] = 1; break;
        case 8: case 9: {   // pim.relay.carrier: host
            std::lock_guard<std::mutex> g(g_relayMu);
            struct Wire { uint32_t bytes, dst, src, pad; };
            if (!zinfo->hierarchy.relay.host) panic("[relay] a host thread takes from an element's mailbox, or hands to one: pim.relay.carrier is chip");
            if (m[0] == 8) {
                if (m[1] >= g_relayPes) break;
                if (m[3] < MsgRelay::kMax) panic("[relay] a host thread takes with room for %lu B: a message may have %u", (unsigned long)m[3], MsgRelay::kMax);
                std::vector<MsgRelay::Msg> got; std::vector<uint8_t> b;
                ans[0] = g_relay->outPull((uint32_t)m[1], (uint32_t)m[3], got, ans[3]);
                for (const MsgRelay::Msg& x : got) { const Wire w{x.bytes, x.dst, x.src, 0}; b.insert(b.end(), (const uint8_t*)&w, (const uint8_t*)(&w + 1)); b.insert(b.end(), x.d, x.d + x.bytes); }
                if (!b.empty() && !relayWrite(m[2], b.data(), (uint32_t)b.size())) panic("[relay] the host's buffer at 0x%lx is not in memory", (unsigned long)m[2]);
                ans[1] = b.size(); ans[2] = got.size();
            } else {
                uint64_t at = m[2];
                for (uint64_t i = 0; i < m[3]; i++) {
                    Wire w; MsgRelay::Msg x;
                    if (!relayRead(at, &w, sizeof(w)) || !w.bytes || w.bytes > MsgRelay::kMax || !relayRead(at + sizeof(w), x.d, w.bytes)) break;
                    x.bytes = w.bytes; x.dst = w.dst; x.src = w.src; x.tw = t;
                    if (!g_relay->give(x, t)) break;
                    at += sizeof(w) + w.bytes; ans[0]++;
                }
            }
            break;
        }
        case 4: case 5: {
            std::lock_guard<std::mutex> g(g_relayMu);
            struct Wire { uint32_t bytes, dst, src, pad; };
            if (zinfo->hierarchy.relay.host) panic("[relay] a host thread takes from a rank's relay, or hands to one: pim.relay.carrier is host");
            const uint32_t rank = (uint32_t)m[1];
            if (rank >= std::max(1u, zinfo->hierarchy.dramChannels) * std::max(1u, zinfo->hierarchy.ranksPerChannel)) break;
            if (m[0] == 4) {
                if (m[3] < MsgRelay::kMax) panic("[relay] a host thread takes with room for %lu B: a message may have %u", (unsigned long)m[3], MsgRelay::kMax);
                std::vector<MsgRelay::Msg> got; std::vector<uint8_t> b;
                ans[0] = g_relay->pull(rank, t, (uint32_t)m[3], got);
                for (const MsgRelay::Msg& x : got) { const Wire w{x.bytes, x.dst, x.src, 0}; b.insert(b.end(), (const uint8_t*)&w, (const uint8_t*)(&w + 1)); b.insert(b.end(), x.d, x.d + x.bytes); }
                if (!b.empty() && !relayWrite(m[2], b.data(), (uint32_t)b.size())) panic("[relay] the host's buffer at 0x%lx is not in memory", (unsigned long)m[2]);
                ans[1] = b.size(); ans[2] = got.size();
            } else {
                uint64_t at = m[2];
                for (uint64_t i = 0; i < m[3]; i++) {
                    Wire w; MsgRelay::Msg x;
                    if (!relayRead(at, &w, sizeof(w)) || !w.bytes || w.bytes > MsgRelay::kMax || !relayRead(at + sizeof(w), x.d, w.bytes)) break;
                    x.bytes = w.bytes; x.dst = w.dst; x.src = w.src; x.tw = t;
                    if (!g_relay->push(rank, x, t)) break;
                    at += sizeof(w) + w.bytes; ans[0]++;
                }
            }
            break;
        }
        case 6: ans[0] = (uint64_t)t; ans[2] = pe; if (pe < g_relayPes) ans[1] = (uint64_t)(g_relay->waited(pe) / g_relayPer); break;
        default: break;
    }
    relayWrite(a + 32, ans, sizeof(ans));
    (void)vcpu;
}
static void relayReport() {
    if (!g_relay) return;
    const MsgRelay::Stats s = g_relay->stats();
    static uint64_t said = ~0ull;   // a dump without anything new repeats nothing
    if (said == s.taken + s.states + s.rounds) return;
    said = s.taken + s.states + s.rounds;
    info("[relay] messages sent %lu, taken %lu, held %lu, to other ranks %lu, refused %lu; gathers %lu (%lu B), scatters %lu (%lu B), state gathers %lu, pauses %lu, rounds %lu",
         (unsigned long)s.sent, (unsigned long)s.taken, (unsigned long)g_relay->held(), (unsigned long)s.toRanks, (unsigned long)s.refused, (unsigned long)s.gathers, (unsigned long)s.gBytes,
         (unsigned long)s.scatters, (unsigned long)s.sBytes, (unsigned long)s.states, (unsigned long)s.pauses, (unsigned long)s.rounds);
    info("[relay] planned in %lu phases until clock %.0f; time passed over %.0f clocks in %lu of them", (unsigned long)g_relayCalls, g_relayPlanned, g_relayGap, (unsigned long)g_relayGaps);
    info("[relay] peaks: element mailbox %lu B, its messages not taken yet %lu B (%lu arrived beyond pe_mailbox_bytes), bank buffer %lu B, backup buffer %lu B, rank mailbox %lu B; latency %.1f ns per message, element wait %.3f us in all; transfers end %.2f clocks after "
         "their plan (mean of %lu, %.2f %% of a transfer; largest %.0f)", (unsigned long)s.peakPe, (unsigned long)s.peakIn, (unsigned long)s.overIn, (unsigned long)s.peakBank, (unsigned long)s.peakBackup, (unsigned long)s.peakMailbox,
         s.taken ? s.latency / (double)s.taken * g_relayNs : 0.0, s.wait * g_relayNs / 1e3, s.lateN ? s.late / (double)s.lateN : 0.0, (unsigned long)s.lateN,
         s.baseSum > 0 ? 100.0 * s.late / s.baseSum : 0.0, s.lateMax);
}

void EndOfPhaseActions() {
    zinfo->profSimTime->transition(PROF_WEAVE);

    if (zinfo->globalPauseFlag) {
        info("Simulation entering global pause");
        zinfo->profSimTime->transition(PROF_FF);
        while (zinfo->globalPauseFlag) usleep(20 * 1000);
        zinfo->profSimTime->transition(PROF_WEAVE);
    }

    /* 1.9.0 thread-MPI deterministic NoC feedback: fold every COMPLETE phase's
     * Garnet records into the per-epoch frozen table HERE -- this is the scheduler
     * sync callback (atSyncFunc), run SINGLE-THREADED at the phase barrier while all
     * cores wait, with numPhases = the phase that just finished (all its accesses
     * recorded). Doing the fold at one deterministic point means a phase's whole
     * record set is replayed together, not split across the drains of whichever
     * access threads raced first -- the root of the 1.8.x epoch-membership
     * nondeterminism. No-op for OMP/process-MPI (they drain inline / via the shm
     * cut). */
    /* 1.12.17: the same cut also folds the device DRAM epoch replay under
     * message passing (DramEpochReplay cut mode). */
    /* 1.12.18: single-process runs (g_spCut) fold at the
     * same consistent cut after the ROI baseline, on cutRoiRel. */
    const bool foldNoc = (g_mpi_thread_mode || g_spCut) && zinfo->garnetNetwork &&
                         (zinfo->garnetNetwork->isCycleAccurate() || (g_spCut && zinfo->garnetNetwork->bankLoop()));   // (1.14.45)
    const bool foldDram = (g_mpi_thread_mode || g_spCut) && zinfo->dramReplay &&
                          zinfo->hierarchy.dramEpochReplay && zinfo->dramReplay->cutMode();
    /* 1.12.18: the decoupled host memory's replay folds at
     * the same cut (a host sharing the device's instance folds with it). */
    const bool foldHostDram = (g_mpi_thread_mode || g_spCut) && zinfo->hostDramReplay && zinfo->hostDramReplay->cutMode();
    uint64_t spNocCut = 0; bool spNocFolded = false;   // 1.12.18: for the epoch publish below
    if (g_mpi_thread_mode && foldNoc && foldDram && !zinfo->hierarchy.mpiNocBaselined && zinfo->garnetNetwork->closedLoop() && !zinfo->garnetNetwork->stageMode() &&
        zinfo->dramReplay->closedLoopOn()) {   // (1.14.27): the network as a stage of the DRAM replay, before the first record of the region
        netIntoReplay();
        info("[mem] simulation.det_closed_loop: the network runs inside the memory replay's closed loop (MPI ranks as threads) [(1.14.27)]");
    }
    if ((foldNoc || foldDram || foldHostDram) && zinfo->hierarchy.mpiNocBaselined) {
        // Consistent cut = min per-core roiRel over ACTIVE cores. All cores are
        // synced at this barrier, so their roiRel snapshots are a pure function of
        // simulated state. A core that has EXITED (finished its ROI) or is QUIESCENT
        // (parked in a frozen-clock MPI wait) injects nothing more and is EXEMPT --
        // its state is set at DETERMINISTIC sim events (roi_end / thread-fini / comm
        // brackets), not a wall-dependent advancement test (which glitched at the
        // pre->post ROI-baseline transition where roiRel drops). Records whose whole
        // roiRel-phase bucket is <= cut are final and get folded (foldByCut). No
        // blocking spin -> deadlock-free.
        uint64_t cut = ~0ull;
        /* 1.12.17: the DRAM replay cut also holds at a QUIESCENT core (parked in
         * an MPI wait). Its clock is frozen there, and the accesses it issues when
         * it resumes are stamped from that point on; exempting it, as the NoC cut
         * does, let the cut run past it, and its later records then belonged to
         * epochs already replayed (smoke t1217a: 4.17 M of 8.09 M stencil records,
         * which then issued as one burst). Only EXITED and VACATED cores are
         * exempt here, so no record can arrive behind this cut. */
        /* (1.12.176): a WAITING core (blocked on a peer) does not hold the DRAM cut at
         * its own clock but at the earliest clock it can resume: no earlier than
         * W = min(the cores that are not waiting, the posted wakes; see
         * cutWakeFloor). So the cut no longer stops for the whole wait of a rank
         * that finished its part early (an MPI reduce's root, a barrier's first
         * arrival), which left the running ranks' records unfolded and their
         * accesses priced by the bootstrap. min over waiting q of max(rr_q, W) is
         * max(min rr_q, W). With no posted wake and no running core the cut holds
         * at the waiting cores, as before. */
        uint64_t cutDram = ~0ull, minWait = ~0ull;
        if (foldDram && g_mpi_thread_mode) g_setFloor = zinfo->dramReplay->clockCycles();   // (1.12.216): see g_setFrozen
        int dbgCutCore = -1, dbgActive = 0;
        for (uint32_t c = 0; c < zinfo->numCores && c < MAX_THREADS; c++) {
            Core* co = zinfo->cores[c];
            if (!co) continue;
            const uint32_t st = g_coreRoiState[c].load(std::memory_order_acquire);
            if (st != 0 && st != 1 && st != 4) continue;   // EXITED / VACATED: exempt from both cuts
            /* 1.12.18 (W9): device scope (every core a PE): an ooo/in-order PE's
             * ROI origin (PEMemoryInterface::roiOriginOf), the origin its records
             * are stamped against; co-sim keeps the host cores out of the cut
             * as before (roiBaseCycle 0: their clock never pins it). */
            const uint64_t cyc = co->getCycles();
            /* (1.12.287): a cache-based device element's clock pins the cut as in a device run: it exports no ROI base cycle, and
             * on the base's rule its clock read its whole past and never held the cut back, so its records fell behind it */
            uint64_t rr = (g_cosim_mode && !co->pimidCacheDevice) ? ((cyc > co->getRoiBaseCycle()) ? cyc - co->getRoiBaseCycle() : 0) : PEMemoryInterface::roiRelOf(c, cyc);
            if (g_spCut) rr = PEMemoryInterface::cutRoiRel(c, co->pimidRawCycle());   // 1.12.18: the records' axis (W9: the raw clock a request carries)
            else if (g_cosim_mode && !co->pimidDeviceGrid()) rr = pimidHostToDev(rr);   // (1.12.277): a host core on the device's axis; (1.12.283): a device-grid core as it is
            /* (1.12.270): a device PE that has not run since its ROI origin bounds nothing. In a co-simulation its axis
             * starts at the doorbell (spDevShift), so its stopped clock reads the doorbell, not 0, and a PE no thread
             * runs on (a serial kernel's other PEs) held the cut there for the whole ROI. A device run has no shift:
             * there this is the rr == 0 test below. */
            if (g_spCut && (co->wakeStampable() || co->pimidCacheDevice) && PEMemoryInterface::cutRoiRelOwn(c, co->pimidRawCycle()) == 0) continue;
            else if (g_mpi_thread_mode && (st == 1 || st == 4) && g_cutFrozenRr[c] < rr) rr = g_cutFrozenRr[c];   // (1.12.178): the clock it resumes at
            if (g_mpi_thread_mode && g_setFrozen[c].load(std::memory_order_acquire) && g_setFloor > rr) rr = g_setFloor;   // (1.12.216): it waits for its settlement
            if (rr == 0) continue;       // baselined but no ROI traffic yet
            /* 1.12.18: a SLEEPING single-process core (futex
             * wait, QUIESCENT) is exempt from BOTH cuts: it resumes at its waker's
             * clock (sync to waker), not at its own frozen one, so holding the DRAM
             * cut there would stall the replay for the whole sleep. */
            if (g_spCut && st != 0) continue;
            if (st == 4) { if (rr < minWait) minWait = rr; continue; }   // WAITING: bounded below, exempt from the NoC cut
            if (rr < cutDram) cutDram = rr;
            if (st != 0) continue;       // QUIESCENT: exempt from the NoC cut only
            if (rr < cut) { cut = rr; dbgCutCore = (int)c; }
            dbgActive++;
        }
        uint64_t wakeW = ~0ull;
        if (minWait != ~0ull) {   // (1.12.178): each waiting core by its own release bound (cutWakeBound)
            wakeW = cutWakeBound();
            cutDram = std::min(cutDram, wakeW);
        }
        if (foldDram && g_mpi_thread_mode && !(g_cosim_mode && g_cosim_no_offload)) {   // (1.12.188): the cut hold
            mpiCutHold(cut, cutDram);
            PEMemoryInterface::publishDeviceCut(cutDram);   // the device-time scalars' cut (pe_memory_interface.h)
        }
        {   // PIMID_FOLD_DEBUG=1: which core pins the cut, and is it advancing?
            static const bool foldDbg = (getenv("PIMID_FOLD_DEBUG") != nullptr);
            static uint64_t dbgCalls = 0; static uint64_t lastCut = 0; static int lastCore = -1;
            if (foldDbg && ((dbgCalls++ % 100) == 0)) {
                info("[CutDbg] phase=%lu cut=%lu pinnedBy=core%d active=%d cutAdvance=%ld cutDram=%lu minWait=%lu wakeFloor=%lu",
                     (unsigned long)zinfo->numPhases, (unsigned long)cut, dbgCutCore,
                     dbgActive, (long)((cut == ~0ull || lastCut == 0) ? 0 : (int64_t)cut - (int64_t)lastCut),
                     (unsigned long)cutDram, (unsigned long)minWait, (unsigned long)wakeW);
                lastCut = (cut == ~0ull) ? lastCut : cut; lastCore = dbgCutCore;
            }
        }
        if (foldNoc && g_spCut && !zinfo->garnetNetwork->cutAxis()) {   // 1.12.18
            zinfo->garnetNetwork->enterCutAxis();
        }
        /* (1.14.27) simulation.det_closed_loop with the DRAM controller in the loop: the controller gets its records first, the loop then moves both clocks */
        const bool joined = foldNoc && foldDram && g_spCut && !g_mpi_thread_mode && zinfo->garnetNetwork->closedLoop() && zinfo->dramReplay->joinOn();
        if (foldNoc && !joined) zinfo->garnetNetwork->foldByCut(cut, pimidEpochPl());   // (1.12.283): the device's epoch
        if (foldNoc) { spNocCut = cut; spNocFolded = true; }
        if (g_mpi_thread_mode && !g_cosim_mode && (!g_cutOpenerBegun.load() || !ranksRoiStarted())) cutDram = 0;   // (1.12.199): see g_rankRoiStart
        if (g_mpi_thread_mode && g_cosim_mode && g_cosim_no_offload) {
            /* A no-offload host-rank run records only host records, stamped on the ROI-relative phase grid
             * (DramEpochReplay::hostAccess), and its host cores keep no ROI base cycle, so their clocks give no cut
             * on that axis. Its DRAM cut is the grid: the phase that just ended (numPhases here) is the last one
             * complete, so every epoch up to its end folds and no later one does. */
            const uint64_t pl = zinfo->phaseLength > 0 ? zinfo->phaseLength : 10000;
            const uint64_t bp = zinfo->hierarchy.mpiNocRoiBasePhase;
            cutDram = (zinfo->numPhases >= bp) ? ((uint64_t)zinfo->numPhases - bp + 1) * pl : 0;
        }   // (1.12.178): see g_cutOpenerBegun (device scope: in co-sim the device records only from the offload at roi_begin)
        if ((foldDram || foldHostDram) && cutDram != ~0ull) {   // (1.12.189): monotone -- never below what has been folded
            if (cutDram < g_cutDramFolded) { g_cutDramHeld++; g_cutDramHeldMax = std::max(g_cutDramHeldMax, g_cutDramFolded - cutDram); cutDram = g_cutDramFolded; }
            g_cutDramFolded = cutDram;
        }
        if ((foldDram || foldHostDram) && cutDram != ~0ull) g_recLastCut = cutDram;   // (1.12.189): see g_recSyncClk
        if (foldDram) {   // the epoch length the access hook keys on (PEMemoryInterface::localAccessLatency)
            const uint32_t E = DramEpochReplay::epochPhases();   // (1.12.145)
            const uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;   // (1.12.283): the device's epoch
            zinfo->dramReplay->foldByCut(cutDram, (uint64_t)pl * E);
            if (joined) { zinfo->garnetNetwork->foldByCut(cut, pimidEpochPl()); zinfo->dramReplay->joinAdvance(zinfo->garnetNetwork->joinNow()); }
        }
        if (foldHostDram) {   // 1.12.18: as above, the host interfaces' epoch length is the same
            const uint32_t E = DramEpochReplay::epochPhases();   // (1.12.145)
            /* (1.12.277): a host memory replayed on its own (a decoupled host memory) is on the host's axis; one sharing
             * the device's instance is on the device's */
            const bool own = zinfo->hostDramReplay != zinfo->dramReplay;
            const uint32_t pl = own ? (zinfo->phaseLength > 0 ? zinfo->phaseLength : 10000) : (pimidEpochPl() > 0 ? pimidEpochPl() : 10000);   // (1.12.283)
            zinfo->hostDramReplay->foldByCut((own && cutDram != ~0ull) ? pimidDevToHost(cutDram) : cutDram, (uint64_t)pl * E);
        }
        /* (1.12.189): the accesses the folds settled are reconciled now, while every core is synced
         * (DramEpochReplay::reconcileAtBarrier). An active core takes its balance; so does a sleeping single-process
         * core (its wake moves its clock to max(own, waker's)). A core parked in a thread-MPI wait keeps it until it
         * runs again (the wait's end re-places its clock from the clock it entered with); an exited or vacated core
         * keeps it. */
        if (foldDram && g_mpi_thread_mode) setProcess();   // (1.12.216): settle at the rendezvous
        if (foldDram || foldHostDram) {
            auto canTake = [](uint32_t c) -> bool {
                if (c >= MAX_THREADS) return false;
                if (g_setFrozen[c].load(std::memory_order_acquire)) return false;   // (1.12.216): its rendezvous settles it
                const uint32_t st = g_coreRoiState[c].load(std::memory_order_acquire);
                return st == 0 || (st == 1 && g_spCut);
            };
            if (foldDram) zinfo->dramReplay->reconcileAtBarrier(canTake, g_spCut && !g_mpi_thread_mode);   // (1.14.59): message-passing ranks also settle at each communication, by the clock alone
            if (foldHostDram && (!foldDram || zinfo->hostDramReplay != zinfo->dramReplay)) zinfo->hostDramReplay->reconcileAtBarrier(canTake);
        }
        if (foldNoc && foldDram && zinfo->garnetNetwork->closedLoop()) zinfo->dramReplay->delaysPaid([](uint32_t c, int64_t t) { zinfo->garnetNetwork->loopMemPaid(c, t); });
        if (foldNoc && (zinfo->garnetNetwork->closedLoop() || zinfo->garnetNetwork->bankLoop()))   // (1.14.27) simulation.det_closed_loop: what the closed-loop network replay says each PE owes
            zinfo->garnetNetwork->loopSettle([](uint32_t c, uint32_t d) -> bool {
                if (c >= MAX_THREADS || c >= zinfo->numCores || !zinfo->cores[c] || g_setFrozen[c].load(std::memory_order_acquire)) return false;
                const uint32_t st = g_coreRoiState[c].load(std::memory_order_acquire);
                if (st != 0 && !(st == 1 && g_spCut)) return false;
                const uint64_t now = zinfo->cores[c]->pimidRawCycle();
                if (g_mpi_thread_mode) zinfo->cores[c]->addDelay(d); else zinfo->cores[c]->settleDelay(d);   // (1.14.59): as reconcileAtBarrier above
                if (zinfo->dramReplay) zinfo->dramReplay->lineDelayed(c, d, now, !g_mpi_thread_mode);   // (1.14.72)
                return true;
            }, [](uint32_t c) -> bool { return !g_mpi_thread_mode && c < zinfo->numCores && zinfo->cores[c] && zinfo->cores[c]->asOOOCore() != nullptr && (!g_cosim_mode || zinfo->cores[c]->pimidCacheDevice); },   // (1.14.66): a device element of a single-process run
               [](uint32_t c) -> bool { return zinfo->dramReplay && zinfo->dramReplay->lineActive(c); });   // (1.14.72): the DRAM replay settles all of its accesses
    }

    /* 1.12.18 (OMP NoC: epoch-frozen): single-process
     * runs (no thread-MPI, no shared detailed-MPI NoC) fold the phase that just
     * ended HERE, single-threaded, and publish each completed epoch's measured
     * pair latencies; accesses read that table, which changes only here. */
    {
        static const bool sharedNocRun = (getenv("PIMID_NOC_SHM") != nullptr);
        GarnetNetwork* gn = zinfo->garnetNetwork;
        if (!g_mpi_thread_mode && !sharedNocRun && gn && gn->isCycleAccurate()) {   // single process (g_spCut)
            if (!gn->epochFrozenPublish()) {
                gn->setEpochFrozenPublish(true);
                info("[EpochFeedback] shared-memory run: NoC accesses priced from the epoch-frozen measured pair latencies "
                     "(folded at the phase barrier; an access in epoch k reads epoch k-1; E_phases=%u x %u cycles) [1.12.18]",
                     gn->detEpochPhases(), (unsigned)zinfo->phaseLength);
            }
            const uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;   // (1.12.283): the device's epoch
            if (!g_spCut || !gn->cutAxis()) {   // before the ROI baseline: the phase grid
                gn->foldByCut(((uint64_t)zinfo->numPhases + 1) * pl, pl);
                gn->publishCompletedEpochs(zinfo->numPhases);
            } else if (spNocFolded) {   // 1.12.18 (full mechanism): epochs wholly below the consistent cut
                if (spNocCut == ~0ull) gn->publishCompletedEpochs(~0ull - 1);
                else if (spNocCut >= pl) gn->publishCompletedEpochs(spNocCut / pl - 1);
            }
        }
    }

    relayPhase();   // (1.14.27)
    CheckForTermination();
    zinfo->contentionSim->simulatePhase(zinfo->globPhaseCycles + zinfo->phaseLength);

    zinfo->eventQueue->tick();
    zinfo->profSimTime->transition(PROF_BOUND);
}

/* ---- Barrier (phase synchronization) ---- */

bool pimidPostRoiFree();   // 1.12.18: defined with g_termStatsDumped below

/* (1.12.123) fixed thread order: a thread that leaves its core for a futex wait
 * stays pending until the kernel has queued it on the futex word (or the call
 * has returned), so the next turn cannot touch the word before the kernel
 * compares it. The thread's state is read from /proc (sleeping, in that call,
 * on that address). */
/* (1.12.161): the fixed order holds for the whole simulated run -- from the program's start until the
 * statistics are written -- not only inside the ROI: after a co-sim window closes, the ranks' post-ROI
 * collective (reported as the protocol tail) and the replay's last records still ran in the host's order */
static inline bool detActive();
static std::atomic<uint8_t> g_detSleepWatch[MAX_THREADS];
static int g_detSleepHtid[MAX_THREADS];
static uint64_t g_detSleepNr[MAX_THREADS], g_detSleepArg[MAX_THREADS];
static std::atomic<uint32_t> g_detSleepers{0};
static std::atomic<uint32_t> g_detSleepTop{0};
static bool detReadProc(int htid, const char* what, char* b, size_t sz) {
    char p[64];
    snprintf(p, sizeof p, "/proc/self/task/%d/%s", htid, what);
    const int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const ssize_t n = read(fd, b, sz - 1);
    close(fd);
    if (n <= 0) return false;
    b[n] = 0;
    return true;
}
static bool detAsleep(uint32_t t) {
    char b[512];
    if (!detReadProc(g_detSleepHtid[t], "stat", b, sizeof b)) return false;
    const char* r = strrchr(b, ')');
    if (!r || r[1] != ' ' || r[2] != 'S') return false;
    if (!detReadProc(g_detSleepHtid[t], "syscall", b, sizeof b)) return false;
    char* e = nullptr;
    const unsigned long nr = strtoul(b, &e, 10);
    if (e == b || nr != g_detSleepNr[t]) return false;
    return strtoull(e, nullptr, 16) == g_detSleepArg[t];
}
static void detSettle(int64_t own = 0) {   // wait until every thread this turn woke, created, moved or put to sleep is settled
    /* own: the caller's own re-join, counted already (it cannot settle before the caller leaves) */
    PIMID_JITTER(SETTLE);
    for (int64_t i = 0; g_detPending.load() > own; i++) {
        if (g_detSleepers.load() > 0) {
            const uint32_t top = std::min<uint32_t>(g_detSleepTop.load(), MAX_THREADS);
            for (uint32_t t = 0; t < top; t++)
                if (g_detSleepWatch[t].load() && detAsleep(t) && g_detSleepWatch[t].exchange(0)) {
                    g_detSleepers.fetch_sub(1);
                    if (g_detCredit[t].exchange(0)) g_detPending.fetch_sub(1);
                }
            if (g_detPending.load() <= own) break;
        }
        if (!detActive()) break;   // the statistics are written: nothing is ordered any more
        usleep(5);
        if (i == 4000000 && g_sysMode) {
            /* OS mode: the order is kept. A guest CPU's join always comes (a woken CPU resumes; a loaded host only
             * delays it), and giving up on it left its wake credit behind, so a later wake gate waited for that CPU
             * forever (two host-alone cells on a loaded node). A run that stops for good ends at the stall watchdog
             * (sysWatchdogStart). */
            warn("[system] fixed thread order: %ld joins did not register in 20 s of wall time; waiting for them (a run that makes "
                 "no progress ends at the stall watchdog, PIMID_SYS_WATCHDOG_S)", (long)g_detPending.load());
        } else if (i == 4000000) {
            warn("[zsim] fixed thread order: %ld joins did not register in 20 s of wall time; continuing", (long)g_detPending.load());
            for (uint32_t t = 0; t < MAX_THREADS; t++) if (g_detSleepWatch[t].exchange(0)) g_detSleepers.fetch_sub(1);
            g_detPending.store(0);
        }
    }
    if (zinfo && zinfo->sched) zinfo->sched->detFlushJoins();   // (1.12.179): the threads that joined during this turn take their places, in core order
    if (g_detPending.load() <= 0 && zinfo && zinfo->sched) zinfo->sched->detDispatch();   // (1.12.158): the queued rejoins get their cores, in queue order
}

/* (1.12.123) fixed thread order: a turn lasts at most kDetTurnCycles of the core's own
 * clock (then the core with the earliest clock runs), not the rest of the phase:
 * a thread no longer runs up to a whole phase ahead of the threads it woke */
static const uint64_t kDetTurnCycles = 1000;
static uint64_t g_detQ = 0;   // kDetTurnCycles once the fixed order is on
static uint64_t g_detTurnEnd[MAX_THREADS];
/* (1.12.277): a device element's turn is the same stretch of time as a host core's (per-clock-domain phases, zsim.h) */
static inline uint64_t detQFor(const Core* c) {
    if (!pimidClkScaled() || !c->pimidDeviceGrid() || c->pimidDevClock) return g_detQ;   // (1.12.283): every device-grid core
    return std::max<uint64_t>(1, pimidHostToDev(g_detQ));   // (1.14.0): the clocks' ratio itself
}
static inline void detTurnBegin(uint32_t tid, uint32_t cid) {
    if (g_detQ && tid < MAX_THREADS && cid < zinfo->numCores && zinfo->cores[cid])
        g_detTurnEnd[tid] = zinfo->cores[cid]->lockClock() + detQFor(zinfo->cores[cid]);
}

/* ---- system mode: the guest clock ----
 * QEMU patch 0009 exports three functions to the plugin. The guest's virtual clock (and its TSC, with
 * PIMID_SYS_VCLOCK set for QEMU) then advances only when the plugin hands it simulated time: at each phase end the simulated ns
 * elapsed since the last hand-over (the global phase clock at the host frequency). When every guest CPU is idle,
 * QEMU moves the clock to the next timer deadline itself. After the ROI the guest runs unsimulated and its clock goes
 * back to host time, continuous with the simulated time it reached. Without the patch the guest clock stays on host
 * time (reported at install). */
static void (*g_sysClockAdvance)(int64_t) = nullptr;
static void (*g_sysClockRelease)() = nullptr;
static int64_t (*g_sysClockStat)(int) = nullptr;   // 0: ns skipped while every CPU was idle, 1: ns advanced, else the clock
static int64_t sysIdleSkipNs() { return g_sysClockStat ? std::max<int64_t>(0, g_sysClockStat(0)) : 0; }
static std::atomic<uint64_t> g_sysClockNs{0};      // simulated ns already handed to the guest clock
static std::atomic<uint64_t> g_sysClockPushes{0};
static std::atomic<int> g_sysClockReleased{0};

/* ---- system mode: repeatable runs (QEMU patch 0010) ----
 * The plugin owns the guest clock from the VM start (seeded with the snapshot's value), so no guest instruction sees
 * host time. Before the timed phase, the untimed phase runs under det_sched.h's schedule: one vCPU at a time, turns
 * of a fixed number of instructions, the guest clock advanced by instruction count. In the timed phase the fixed
 * thread order schedules the cores; QEMU's wake hook tells it, at the waker's instruction, which halted guest CPU an
 * interrupt woke: that CPU's next join is awaited like that of a thread a futex call woke (g_detCredit), so the
 * waking turn ends only after the woken CPU took its place, and CPUs woken while no turn is held join one at a time,
 * lowest index first (sysDetGate). A vCPU inside a plugin callback is parked: work QEMU must do with every vCPU out
 * of guest code (a translation-cache flush, an atomic instruction executed alone) runs meanwhile, and a block whose
 * code such a flush removed is left before it runs and looked up again (its callback is not repeated). */
static bool g_sysDet = false;                         // QEMU has patch 0010: the plugin owns the clock from the VM start
static void (*g_sysClockOwn)() = nullptr;
static void (*g_sysWakeHook)(void (*)(unsigned int)) = nullptr;
static int (*g_sysPark)(int) = nullptr;
static void (*g_sysRestart)(int) = nullptr;   // the instructions of the block left (patch 0010)
static int (*g_sysStopping)() = nullptr;
static int (*g_sysExclusive)() = nullptr;
static int64_t (*g_sysDetStat)(int) = nullptr;
static void (*g_sysTimeSource)(int64_t (*)(unsigned int)) = nullptr;
static std::atomic<uint8_t> g_sysOut[MAX_THREADS];    // a guest CPU off its core (halted, or not joined yet)
static std::atomic<uint8_t> g_sysGateHere[MAX_THREADS];
static uint8_t g_sysReplayTb[MAX_VCPU_SLOTS];              // a block left before it ran, its callback done: skip the next one
static uint8_t g_sysStartLine[MAX_THREADS];           // a thread's start line, printed at its first join
static std::atomic<uint64_t> g_sysWakeCredits{0}, g_sysWakeReturned{0}, g_sysGatePasses{0}, g_sysReplaySkips{0},
    g_sysRestartsEarly{0}, g_sysExclSkips{0}, g_sysHandoverCpus{0}, g_sysSnapshotOps{0};
static std::atomic<int> g_sysDetInit{0};
static std::atomic<int64_t> g_sysHandoverNs{-1};
static void sysWatchdogStart();
/* the untimed phase's schedule starts at the first callback: by then QEMU knows every vCPU */
static void sysDetLazyInit() {
    if (!g_sysDet || g_sysDetInit.load(std::memory_order_acquire) == 2) return;
    int z = 0;
    if (g_sysDetInit.compare_exchange_strong(z, 1)) {
        detsched::Hooks h{};
        h.clockAdvance = g_sysClockAdvance;
        h.clockNow = []() -> int64_t { return g_sysClockStat ? g_sysClockStat(2) : 0; };
        h.park = g_sysPark;        // a vCPU waiting for its turn does not count as running
        h.stopping = g_sysStopping;
        h.warn = [](const char* m) { char b[1200]; snprintf(b, sizeof(b), "[system] WARNING: untimed phase: %s\n", m); qemu_plugin_outs(b); };
        const unsigned n = (unsigned)std::max<int64_t>(1, g_sysDetStat(7));
        /* adaptive turns (run.untimed_turn_insns 0, the default): the long boot turn (untimed_turn_boot) until the guest's
         * ready point, then the short one (untimed_turn_run); a run that resumes a snapshot starts after that point (the
         * guest runner says so: PIMID_GUEST_RESUMED), so it takes the short turn at once. A number N > 0: turns of N
         * instructions for the whole run. */
        const bool adaptive = g_sys.untimedTurnInsns == 0;
        const bool resumed = getenv("PIMID_GUEST_RESUMED") != nullptr;
        const uint64_t turn = !adaptive ? g_sys.untimedTurnInsns : resumed ? g_sys.untimedTurnRun : g_sys.untimedTurnBoot;
        detsched::init(n, turn, g_sys.untimedPsPerInsn, h);
        if (adaptive && resumed) {
            char m[256];
            snprintf(m, sizeof(m), "[system] untimed turns of %lu instructions from the start: the run resumes a snapshot taken at "
                     "the guest's ready point (adaptive turns)\n", (unsigned long)turn);
            qemu_plugin_outs(m);
        }
        g_sysDetInit.store(2, std::memory_order_release);
        sysWatchdogStart();
    } else {
        while (g_sysDetInit.load(std::memory_order_acquire) != 2) usleep(1);
    }
}
/* the PE device's replay mode (QEMU patch 0013): set by a PE's fault, in its thread, for the wake its interrupt gives:
 * the fault's time on the host's axis plus the device's report latency */
static thread_local uint64_t t_sysPeFaultWake = 0;
/* QEMU's wake hook: an interrupt gave work to a halted guest CPU (the BQL is held; in the waker's thread) */
static void sysWake(unsigned int vcpu) {
    if (vcpu >= MAX_VCPUS) return;
    PIMID_JITTER(WAKE);
    sysDetLazyInit();
    if (detsched::active()) { detsched::wake(vcpu); return; }
    if (!g_detOrder || !detActive() || pimidPostRoiFree()) return;
    const uint32_t tid = vcpuToTid[vcpu];
    if (tid == UNINITIALIZED_CID || tid >= MAX_THREADS || !g_sysOut[tid].load()) return;   // on its core: no join to await
    if (!g_sysPeOfVcpu[vcpu]) {   /* the time of this wake: the raising CPU's clock (an inter-processor interrupt, a timer it
         * ran, a PE's end interrupt), else the phase clock (a timer due at a phase boundary or at the skip while every CPU
         * was halted: the raiser is out). A PE's start is the launch's (sysPeLaunch), not a wake time; a PE's clock runs
         * on the device's grid and is taken to the host's axis. */
        uint64_t at = zinfo->globPhaseCycles;
        if (t_sysVcpu >= 0 && t_sysVcpu < (int)MAX_VCPUS) {
            const uint32_t rt = vcpuToTid[t_sysVcpu];
            if (rt < MAX_THREADS && cores[rt]) {
                const uint64_t rc = cores[rt]->getCycles();
                at = std::max<uint64_t>(at, cores[rt]->pimidDeviceGrid() ? pimidDevToHost(rc) : rc);
            }
        }
        if (t_sysPeFaultWake) at = std::max<uint64_t>(at, t_sysPeFaultWake);   // a PE's fault: after the report latency
        uint64_t o = g_sysWakeAt[tid].load(std::memory_order_relaxed);
        while (at > o && !g_sysWakeAt[tid].compare_exchange_weak(o, at, std::memory_order_relaxed)) {}
    }
    PIMID_JITTER(WAKE);
    if (!g_detCredit[tid].exchange(1)) { g_detPending.fetch_add(1); g_sysWakeCredits.fetch_add(1, std::memory_order_relaxed); }
}
/* a credited (woken) guest CPU joins once every credited CPU has reached its join, lowest index first */
static void sysDetGate(uint32_t tid) {
    if (!g_sysDet || !g_detOrder || tid >= MAX_THREADS || !g_detCredit[tid].load()) return;
    PIMID_JITTER(GATE);
    g_sysGateHere[tid].store(1);
    g_sysGatePasses.fetch_add(1, std::memory_order_relaxed);
    for (uint64_t i = 0;; i++) {
        uint32_t cred = 0, here = 0, first = MAX_THREADS;
        for (uint32_t t = 0; t < MAX_VCPUS && t < MAX_THREADS; t++) {
            if (!g_detCredit[t].load()) continue;
            cred++;
            if (g_sysGateHere[t].load()) { here++; if (first == MAX_THREADS) first = t; }
        }
        if ((cred == here && first == tid) || !detActive() || pimidPostRoiFree()) break;
        usleep(2);
        if (i == 10000000) warn("[system] wake gate: thread %u waited 20 s of wall time (%u credited, %u here, first %u)", tid, cred, here, first);
    }
    g_sysGateHere[tid].store(0);
}
/* the timed phase begins on the turn holder me: every guest CPU that runs gets a join credit (all of them join in
 * index order, then the fixed thread order takes over) */
static uint8_t g_sysHandoverTook[MAX_VCPU_SLOTS];   // credited by the hand-over (for its line)
/* a guest CPU the hand-over lists: its join credit, given before the untimed schedule lets it go (det_sched.h) */
static void sysHandoverTake(unsigned v) {
    if (v >= MAX_VCPUS) return;
    const uint32_t tid = vcpuToTid[v];
    if (tid == UNINITIALIZED_CID || tid >= MAX_THREADS || !g_sysOut[tid].load()) return;   // on its core already
    if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1);
    g_sysHandoverTook[v] = 1;
}
static void sysDetHandover(unsigned me) {
    static unsigned list[MAX_VCPU_SLOTS];
    const unsigned k = detsched::handover(me, list, MAX_VCPUS, sysHandoverTake);
    unsigned credited = 0;
    std::string who;
    for (unsigned i = 0; i < k; i++) {
        if (list[i] >= MAX_VCPUS || !g_sysHandoverTook[list[i]]) continue;
        credited++;
        who += (who.empty() ? "" : " ") + std::to_string(list[i]);
    }
    g_sysHandoverCpus.store(credited);
    g_sysHandoverNs.store(g_sysClockStat ? g_sysClockStat(2) : -1);
    char m[512];
    snprintf(m, sizeof(m), "[system] the timed phase begins on CPU %u at guest time %ld ns; CPUs taking their first turns in"
             " index order: %s\n", me, (long)g_sysHandoverNs.load(), who.empty() ? "none" : who.c_str());
    qemu_plugin_outs(m);
}
/* the guest's time stamp counter at an instruction (QEMU's time source, on the reading vCPU's thread): its own time.
 * Untimed: its instruction count. Timed: the guest clock of the last hand-over plus how far the CPU's core has run
 * past the phase it handed over (cycles at the host's clock). QEMU keeps the counter from moving back. */
static std::atomic<uint64_t> g_sysPushGpc{0};      // global phase cycles at the last hand-over of simulated time
static std::atomic<int64_t> g_sysPushClock{-1};    // the guest clock that hand-over set (ns)
static int64_t sysOwnNs(unsigned int vcpu) {
    if (vcpu >= MAX_VCPUS || g_sysDetInit.load(std::memory_order_acquire) != 2) return 0;
    if (detsched::active()) return detsched::ownNs(vcpu);
    if (pimidPostRoiFree() || sysUntimed() || !in_roi.load(std::memory_order_relaxed)) return 0;
    const int64_t base = g_sysPushClock.load(std::memory_order_acquire);
    if (base < 0 || !zinfo || !zinfo->freqMHz) return 0;
    const uint32_t tid = vcpuToTid[vcpu];
    if (tid == UNINITIALIZED_CID || tid >= MAX_THREADS || !thread_initialized[tid]) return 0;
    const uint32_t cid = cids[tid];
    if (cid >= zinfo->numCores || !zinfo->cores[cid]) return 0;
    /* the counter is one, shared and invariant: a core on the device's clock (a PE) reads it on the host's axis */
    const uint64_t raw = zinfo->cores[cid]->pimidRawCycle();
    const uint64_t cyc = zinfo->cores[cid]->pimidDeviceGrid() ? pimidDevToHost(raw) : raw, gpc = g_sysPushGpc.load(std::memory_order_acquire);
    if (cyc <= gpc) return base;
    return base + (int64_t)((unsigned __int128)(cyc - gpc) * 1000u / zinfo->freqMHz);
}
/* a wrong-path instruction fetch of the out-of-order core (OOOCore::wrongPathXlate): the target's guest-physical
 * address under the running CPU's page tables, as the block's own fetch uses; none (an unmapped target): not fetched */
static std::atomic<uint64_t> g_sysWpLines{0}, g_sysWpDropped{0};
static bool sysWrongPathXlate(Address va, Address* pa) {
    uint64_t p = 0;
    if (!qemu_plugin_translate_vaddr(va, &p)) { g_sysWpDropped.fetch_add(1, std::memory_order_relaxed); return false; }
    *pa = p;
    g_sysWpLines.fetch_add(1, std::memory_order_relaxed);
    return true;
}
/* PAUSE, the spin-wait hint: in the untimed phase the CPU's turn ends there, counted in full (det_sched.h) */
static void sysPauseCb(unsigned int vcpu_index, void*) {
    if (detsched::active()) detsched::pause(vcpu_index);
}
/* the untimed phase's schedule at a block's start; true: leave the block before it runs (the VM is stopping) */
static bool sysDetBlock(unsigned vcpu, uint32_t n) {
    sysDetLazyInit();
    if (!detsched::active()) return false;
    if (in_roi.load(std::memory_order_relaxed) && !sysUntimed()) { sysDetHandover(vcpu); return false; }
    return detsched::block(vcpu, n);
}
static void sysClockPush() {
    if (!g_sysClockAdvance || g_sysClockReleased.load(std::memory_order_relaxed)) return;
    const uint64_t ns = (uint64_t)((unsigned __int128)zinfo->globPhaseCycles * 1000u / zinfo->freqMHz);
    uint64_t last = g_sysClockNs.load(std::memory_order_relaxed);
    while (ns > last) {   // monotone: the first thread past a phase end hands the step over
        if (g_sysClockNs.compare_exchange_weak(last, ns)) {
            g_sysClockAdvance((int64_t)(ns - last));
            g_sysClockPushes.fetch_add(1, std::memory_order_relaxed);
            if (g_sysDet && g_sysClockStat) {   // the guest clock now stands at the phase handed over (patch 0010: at once)
                g_sysPushGpc.store(zinfo->globPhaseCycles, std::memory_order_release);
                g_sysPushClock.store(g_sysClockStat(2), std::memory_order_release);
            }
            break;
        }
    }
}
static void sysClockRelease() {
    if (g_sysDet) return;   // QEMU patch 0010: the clock stays the simulation's to the end (sysPostRoiBegin)
    if (g_sysClockRelease && !g_sysClockReleased.exchange(1)) g_sysClockRelease();
}
/* a guest CPU is halted (between its idle and its resume callbacks), for the schedule after the ROI */
static std::atomic<uint8_t> g_sysHaltedV[MAX_VCPU_SLOTS];
/* OS mode: the stall watchdog. The run's progress is the timed phase's phase count and the untimed schedule's counts
 * (instructions, turns, idles, wakes, resumes). When it stands still for PIMID_SYS_WATCHDOG_S seconds of wall time
 * (default 1800; 0: none), the run ends with an error that names what each guest CPU is waiting for, instead of
 * hanging: in a deadlock QEMU itself cannot stop either (a signal's shutdown waits for guest CPUs that never leave the
 * simulator's waits). It only reads counters: no simulated value depends on it. */
static std::atomic<int> g_sysWdStop{0};
/* where each guest CPU's thread is in the plugin, for the stall watchdog's report: 1 a block's callback, 2 past the
 * untimed schedule, 3 in the timed body, 4 past it, 5 in Join, 6 past the wake gate, 7 joined, 8 resume callback,
 * 9 past the untimed resume, 10 idle callback, 11 settling the fixed order */
static std::atomic<uint8_t> g_sysWhere[MAX_VCPU_SLOTS];
static inline void sysAt(unsigned v, int w) { if (v < MAX_VCPU_SLOTS) g_sysWhere[v].store((uint8_t)w, std::memory_order_relaxed); }
static void sysWatchdogFire(long secs) {
    static char m[16384];
    const bool roi = in_roi.load(std::memory_order_relaxed);
    int k = snprintf(m, sizeof(m), "[system] FATAL: the simulation made no progress for %ld s of wall time (no phase ended, no guest "
                     "instruction ran under the untimed schedule and no DRAM replay ticked): a deadlock. Phase %lu, %s, fixed-thread-order joins "
                     "pending %ld. Guest CPUs (vCPU:thread/credited wake/at the wake gate/off its core/halted):", secs,
                     (unsigned long)(zinfo ? zinfo->numPhases : 0), roi ? (sysUntimed() ? "untimed ROI" : "timed ROI") : "before the ROI",
                     (long)g_detPending.load());
    for (unsigned v = 0; v < MAX_VCPUS && v < 64 && k > 0 && (size_t)k < sizeof(m) - 256; v++) {
        const uint32_t t = vcpuToTid[v];
        if (t == UNINITIALIZED_CID || t >= MAX_THREADS) continue;
        k += snprintf(m + k, sizeof(m) - k, " %u:%u/%d/%d/%d/%d", v, t, (int)g_detCredit[t].load(), (int)g_sysGateHere[t].load(),
                      (int)g_sysOut[t].load(), (int)g_sysHaltedV[v].load());
    }
    if (k > 0 && (size_t)k < sizeof(m) - 256) k += snprintf(m + k, sizeof(m) - k, ". Where (vCPU:plugin/schedule):");
    for (unsigned v = 0; v < MAX_VCPUS && v < 64 && k > 0 && (size_t)k < sizeof(m) - 256; v++) {
        if (vcpuToTid[v] == UNINITIALIZED_CID || vcpuToTid[v] >= MAX_THREADS) continue;
        k += snprintf(m + k, sizeof(m) - k, " %u:%d/%d", v, (int)g_sysWhere[v].load(), detsched::where(v));
    }
    if (detsched::active() && k > 0 && (size_t)k < sizeof(m) - 256) {
        k += snprintf(m + k, sizeof(m) - k, ". Untimed schedule: ");
        detsched::dumpState(m + k, sizeof(m) - k);
    }
    panic("%s. (PIMID_SYS_WATCHDOG_S sets the bound in seconds; 0: no watchdog)", m);
}
static void sysWatchdogStart() {
    static std::atomic<int> started{0};
    if (started.exchange(1)) return;
    const char* e = getenv("PIMID_SYS_WATCHDOG_S");
    const long bound = e ? atol(e) : 1800;
    if (bound <= 0) return;
    std::thread([bound]() {
        uint64_t last = ~0ull;
        auto t0 = std::chrono::steady_clock::now();
        while (!g_sysWdStop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            const uint64_t p = detsched::progress() + (zinfo ? zinfo->numPhases : 0) + pimidReplayProgress();   // (1.14.26): + replay ticks
            const auto now = std::chrono::steady_clock::now();
            if (p != last) { last = p; t0 = now; continue; }
            const long s = (long)std::chrono::duration_cast<std::chrono::seconds>(now - t0).count();
            if (s >= bound && !g_sysWdStop.load()) sysWatchdogFire(s);
        }
    }).detach();
}
static std::atomic<int> g_sysPostRoiDet{0};
/* system mode, the ROI has ended on `me` (its thread holds the order's turn; every other CPU waits in the simulator or is
 * halted): the guest runs on unsimulated to its power-off. With QEMU patch 0010 it does so under the untimed schedule
 * again (one CPU at a time, the clock by instruction count: det_sched.h), so the run repeats to its end; without it,
 * free on host time. */
static void sysDetLazyInit();
static void sysPostRoiBegin(unsigned me) {
    if (!g_sysDet) { sysClockRelease(); return; }
    sysDetLazyInit();
    static bool halted[MAX_VCPU_SLOTS];
    for (unsigned v = 0; v < MAX_VCPUS; v++) halted[v] = g_sysHaltedV[v].load() != 0;
    detsched::rearm(me, halted);
    g_sysPostRoiDet.store(1);
}

uint32_t TakeBarrier(uint32_t tid, uint32_t cid) {
    if (g_sysMode && pimidPostRoiFree()) sysClockRelease();
    if (pimidPostRoiFree()) {   // 1.12.18: after the ROI, leave and run free
        zinfo->sched->leave(procIdx, tid, cid);
        clearCid(tid);
        fPtrs[tid] = nopPtrs;
        return INVALID_CID;
    }
    if (g_detOrder && detActive()) detSettle();   // (1.12.123): every thread this turn woke, created, moved or put to sleep is settled
    uint32_t newCid = zinfo->sched->sync(procIdx, tid, cid);
    clearCid(tid);
    setCid(tid, newCid);
    detTurnBegin(tid, newCid);

    /* (1.12.180): the termination flag is read once. It is set after the post-ROI free flag; read twice, a thread
     * could miss it in the first test and see it in the second, and end the process while the program still had
     * its output after the ROI to write (now and then, a thread released when the statistics had been written) */
    const bool term = zinfo->terminationConditionMet;
    if (term && pimidPostRoiFree()) {
        zinfo->sched->leave(procIdx, tid, newCid);
        clearCid(tid);
        fPtrs[tid] = nopPtrs;
        return INVALID_CID;
    }
    if (term) {
        info("Termination condition met, exiting");
        zinfo->sched->leave(procIdx, tid, newCid);
        clearCid(tid);
        SimEnd();
        /* SimEnd calls _exit(0), so we normally never reach here.
         * Return INVALID_CID as safety net for callers' break logic. */
        return INVALID_CID;
    } else {
        fPtrs[tid] = cores[tid]->GetFuncPtrs();
    }
    if (g_sysMode) sysClockPush();

    return newCid;
}

/* (1.14.20) PIMID_DEBUG_CHECKS only: the census of the explicit x86-64 fences and flushes of the 0F AE group:
 * instructions decoded (once per translated block) and micro-ops a core model executed, per kind, and the
 * lock-prefixed or atomic fences decoded (the path of the earlier releases, not a kind). A run with none prints
 * zeros; a normal run prints nothing. */
static void dumpFenceCensus() {
    if (!pimid::debugChecks() || !peIsX86()) return;
    const isaprofile::FenceCensus& c = isaprofile::g_fenceCensus;
    std::string dec, exe;
    for (int k = 1; k < isaprofile::FK_COUNT; k++) {
        dec += std::string(k > 1 ? " " : "") + isaprofile::kFenceNames[k] + " " + std::to_string(c.decoded[k]);
        if (k < isaprofile::FK_PRICED) exe += std::string(k > 1 ? " " : "") + isaprofile::kFenceNames[k] + " " + std::to_string(c.executed[k]);
    }
    info("[fence census] decoded: %s; executed by a core model: %s; lock-prefixed or atomic fences decoded: %lu",
         dec.c_str(), exe.c_str(), (unsigned long)c.locked);
}

/* (1.14.20) PIMID_DEBUG_CHECKS only. (1) x86-64: the out-of-order table the decoder reads (its decode-width compression
 * rests on the table's micro_fusion and macro_fusion) against the one the out-of-order core parsed: one table, or two. (2)
 * the accesses of a block that did not fit the 256 entries a decoded core records, per kind; for an x86-64 run the line
 * is always printed. */
static void dumpProfileChecks() {
    if (!pimid::debugChecks()) return;
    if (peIsX86()) {
        const isaprofile::Model& d = isaprofile::oooModel();
        const isaprofile::Model& c = oooCoreProfile();
        info("[isa profile] the decoder reads the ooo table at %p: micro_fusion %d macro_fusion %d; the ooo core's table is at %p: "
             "micro_fusion %d macro_fusion %d; %s", (const void*)&d, (int)d.microFusion, (int)d.macroFusion, (const void*)&c,
             (int)c.microFusion, (int)c.macroFusion, (&d == &c) ? "one table" : "two tables");
    }
    if (peIsX86() || g_accessOverflow[0] || g_accessOverflow[1])
        info("[access bound] accesses past the 256 recorded per block: loads %lu in %lu block executions, stores %lu in %lu",
             (unsigned long)g_accessOverflow[0], (unsigned long)g_accessOverflowBlocks[0],
             (unsigned long)g_accessOverflow[1], (unsigned long)g_accessOverflowBlocks[1]);
}

/* Dump the dynamic opcode profile for instructions that fell to the generic/
 * approx uop path (PIMID_OOO_DUMP). Prints the top signatures by execution
 * count so decoder coverage can be prioritized empirically. */
static void dumpApproxProfile() {
    if (!g_ooo_dump) return;
    uint64_t tot = g_dumpTotalInsns.load();
    uint64_t apx = g_dumpApproxInsns.load();
    static const char* mapName[4] = {"1B ", "0F ", "0F38", "0F3A"};
    // Collect nonzero slots
    std::vector<std::pair<uint64_t,uint16_t>> v;
    for (uint32_t s = 0; s < OOO_DUMP_SLOTS; s++) {
        uint64_t c = g_dumpDyn[s].load();
        if (c) v.push_back(std::make_pair(c, (uint16_t)s));
    }
    std::sort(v.begin(), v.end(), [](const std::pair<uint64_t,uint16_t>&a,
                                     const std::pair<uint64_t,uint16_t>&b){return a.first>b.first;});
    info("==== OOO DECODE DUMP: %lu dynamic instrs, %lu approx (%.1f%%), %zu distinct approx opcodes ====",
         (unsigned long)tot, (unsigned long)apx,
         tot ? (100.0*apx/tot) : 0.0, v.size());
    uint32_t lim = v.size() < 80 ? (uint32_t)v.size() : 80;
    for (uint32_t k = 0; k < lim; k++) {
        int mi, op, reg; x86dec::dbgUnpack(v[k].second, mi, op, reg);
        info("  APPROX map=%s op=0x%02x /%d  dyn=%lu (%.2f%%)",
             mapName[mi & 3], op, reg, (unsigned long)v[k].first,
             tot ? (100.0*v[k].first/tot) : 0.0);
    }
    info("==== END OOO DECODE DUMP ====");
}

/* ---- SimEnd ---- */

/* 1.8.7 protocol-tail RECEIPT, computed ONCE just before the stats dump
 * (single-threaded guest-exit path). For each marked co-sim MPI rank (== PE):
 *   tail = final PE cycles - the PE's closing-barrier marker
 * and record it in g_mpiProtocolTailCyc[] for the explicit 'protocolTail' stat.
 * NO ledger move: the tail is device-resident inter-PE collective work and
 * correctly stays in the PE's 'cycles'. This only exposes its magnitude. */
static void recordProtocolTailStats() {
    if (!(g_mpi_thread_mode && g_cosim_mode && !g_cosim_no_offload)) return;
    for (uint32_t tid = 0; tid < MAX_THREADS; tid++) {
        if (!g_tailMarked[tid]) continue;
        uint32_t dcid = g_tailDeviceCid[tid];
        if (dcid >= zinfo->numCores || !zinfo->cores[dcid]) continue;
        uint64_t finalDev = zinfo->cores[dcid]->getCycles();
        uint64_t tail = (finalDev > g_tailMarker[tid]) ? (finalDev - g_tailMarker[tid]) : 0;
        g_mpiProtocolTailCyc[dcid] = tail;   // receipt only (fixed global array), no ledger move
        g_mpiRoiCyc[dcid] = g_tailMarker[tid];   // 1.12.3: the kernel-window receipt = the marker
        zinfo->cores[dcid]->restoreActivity(g_tailAct[tid]);   // (1.12.181): the activity as it stood at the marker
        if (zinfo->cores[dcid]->pimidCacheDevice) {   // (1.12.288): its private caches' counters too
            g_vector<uint64_t> now;
            g_vector<Stat*> st = pimidPrivateCacheStats(dcid);
            for (Stat* s : st) s->tailMark(now);
            uint64_t back = 0;
            for (size_t i = 0; i < now.size() && i < g_tailCacheMark[tid].size(); i++) back += now[i] - g_tailCacheMark[tid][i];
            size_t at = 0;
            for (Stat* s : st) s->tailRestore(g_tailCacheMark[tid], at);
            info("Protocol tail: rank %u PE(cid %u) private-cache counters as at the window close: %lu counted in the tail taken "
                 "out of them", tid, dcid, (unsigned long)back);
        }
        info("Protocol tail: rank %u PE(cid %u) post-ROI inter-PE collective tail %lu cyc "
             "(device-resident); kernel window %lu cyc", tid, dcid, (unsigned long)tail,
             (unsigned long)g_tailMarker[tid]);
    }
}

/* Dump the termination stats exactly once. Split out of SimEnd so an MPI
 * rank can freeze its ROI-scoped stats at ROI END deterministically while the
 * process lives on to finish its MPI protocol (closing barrier, serving
 * reduces as root). The later real SimEnd (natural guest exit) skips the
 * re-dump. */
/* 1.11.40: dump the inter-event gap histograms. They answer the
 * question E17 raised before any residency redesign is attempted: does idle
 * time at a gating-relevant scale actually EXIST in these workloads, and how
 * much of it?
 *
 * 1.11.57 (residual on F006): "MEASUREMENT ONLY -- nothing in
 * the power model reads these" is FALSE of the devMC half and has been since
 * 1.11.51, which reads the devMC buckets back to weight DRAM power-down
 * residency (init.cpp exports them; src/main.cpp replaces mc_r_idle from
 * them). 1.11.55 corrected the PRINTED claim below and left this comment
 * standing, so the file still opened with the retracted sentence. The claim
 * survives only for the NoC half, where no sourced wake penalty exists.
 *
 * The reported thresholds are the wake penalties a real scheme would pay:
 *   tXP    DRAM precharge power-down exit, ~10 ns. At the device clock that is
 *          a handful of cycles; printed in cycles at the run's own frequency
 *          so the reader is not converting in their head.
 *   100 ns / 1 us  reference points either side of it, so the shape of the
 *          distribution is visible rather than a single number.
 * "usable" subtracts the wake penalty from every qualifying gap, which is what
 * the gap actually yields -- entry and exit are paid out of the idle window. */
static void dumpGapHistograms() {
    if (!pimid::debugChecks()) return;   // internal diagnostic lines
    struct Item { const char* name; GapHist* h; };
    Item items[2] = { {"noc", &zinfo->pgres.nocGaps},
                      {"devMC", &zinfo->pgres.devMCGaps} };
    double mhz = (zinfo->freqMHz > 0) ? (double)zinfo->freqMHz : 1000.0;
    /* Denominator is the ROI span each histogram actually covers, NOT
     * globPhaseCycles. globPhaseCycles is phases x phaseLength over the WHOLE
     * run -- 7086 phases on the detailed cell where the priced window is 1016 --
     * so dividing by it mixed a whole-run denominator with ROI-gated events and
     * reported percentages above 100%. See GapHist's comment. */
    info("[E17 gap histogram] clock %.0f MHz, whole run %lu cyc "
         "(%lu phases); percentages below are against each component's own "
         "ROI span. Since 1.11.51 the devMC buckets ARE read back: they "
         "weight the DRAM power-down residency (audit F006 -- the previous "
         "'no model reads this' is stale). NoC buckets remain "
         "measurement-only: no sourced wake penalty exists for a logic "
         "fabric and none is invented.",
         mhz, (unsigned long)zinfo->globPhaseCycles,
         (unsigned long)zinfo->numPhases);
    for (Item& it : items) {
        GapHist* h = it.h;
        if (h->events == 0) { info("[E17 %s] no events", it.name); continue; }
        uint64_t total = h->spanCycles();
        if (total == 0) { info("[E17 %s] zero span", it.name); continue; }
        info("[E17 %s] ROI span %lu cyc (%.1f%% of the whole run)", it.name,
             (unsigned long)total,
             zinfo->globPhaseCycles ? 100.0 * total / zinfo->globPhaseCycles : 0.0);
        info("[E17 %s] events=%lu samples=%lu (dropped=%lu)", it.name,
             (unsigned long)h->events, (unsigned long)h->samples,
             (unsigned long)(h->events - h->samples));
        uint64_t inGaps = 0;
        for (int b = 0; b < GapHist::kBuckets; b++) {
            if (h->count[b] == 0) continue;
            inGaps += h->cycles[b];
            info("[E17 %s] gap 2^%-2d (%10.1f ns) count=%-10lu cycles=%-12lu",
                 it.name, b, (double)(1ull << b) * 1000.0 / mhz,
                 (unsigned long)h->count[b], (unsigned long)h->cycles[b]);
        }
        /* 1.11.57 (residual on F007): "% of run" against an
         * ROI-SPAN divisor. `total` is spanCycles(), the window the samples
         * cover -- on the detailed cell the surrounding comment cites, that
         * is 1016 phases of 7086, so a reader who took the label at face
         * value was off by ~7x in the reassuring direction. 1.11.55 listed
         * this among its truth-in-comment corrections and fixed only the
         * sibling line fourteen lines above; this one kept the wrong word,
         * which is worse than either -- two lines in one block using "of run"
         * and "of span" for the same divisor. */
        info("[E17 %s] cycles in gaps total=%lu (%.2f%% of span)", it.name,
             (unsigned long)inGaps, total ? 100.0 * inGaps / total : 0.0);
        const double ns_thresh[3] = {10.0, 100.0, 1000.0};
        const char*  ns_name[3]   = {"tXP~10ns", "100ns", "1us"};
        for (int i = 0; i < 3; i++) {
            uint64_t th = (uint64_t)(ns_thresh[i] * mhz / 1000.0);
            if (th < 1) th = 1;
            uint64_t u = h->cyclesInGapsOver(th);
            info("[E17 %s] usable idle above %-9s (%4lu cyc): %-12lu = %.2f%% of span",
                 it.name, ns_name[i], (unsigned long)th, (unsigned long)u,
                 total ? 100.0 * u / total : 0.0);
        }
    }
}

static volatile uint32_t g_termStatsDumped = 0;
/* (1.12.180): the fixed order holds until the statistics are written, not only until their writing starts. The
 * thread that ends the ROI may already have left its core (the master of a co-sim shared-memory run returns
 * to the host first), so the turn has passed on; with the order released at the start of the dump, the
 * threads that turn woke ran during it, and their wake syncs moved device PE clocks under the dump's
 * per-process cycle count (procCycles), which took a host-dependent value. */
static volatile uint32_t g_termStatsWritten = 0;
static inline bool detActive() { return !g_termStatsWritten; }   // (1.12.161): see the fixed-order section
/* (1.12.180): a thread whose exit call ends the simulation leaves its core before the statistics are written, so
 * the turn passes on; no other thread starts a turn until they are written (the other ranks of a run whose
 * rank 0 aborted kept running during the write, and the whole-run phase count it reports followed the host) */
static volatile uint32_t g_termHold = 0;
/* 1.12.18: after a non-MPI ROI end the stats are written at once and the
 * program runs to its own exit, unsimulated (g_postRoiFree): a thread that
 * reaches a phase barrier or rejoins leaves the scheduler instead of ending
 * the process, and the watchdog waits for the exit. Until now the watchdog
 * (or the first thread at a barrier) ended the process within microseconds
 * of the ROI end, racing the program's own output: shared-memory runs lost
 * their BENCH_CHECKSUM line now and then. A program that has not exited
 * kPostRoiWaitSec after the dump is ended as before. */
static volatile uint32_t g_postRoiFree = 0;
static volatile uint64_t g_postRoiSince = 0;
static const uint64_t kPostRoiWaitSec = 600;
static uint64_t postRoiWallSec() {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec;
}
bool pimidPostRoiFree() {
    const uint64_t wait = g_sysMode ? g_sys.postRoiWaitSec : kPostRoiWaitSec;   // system mode: os record run.post_roi_wait_s
    return g_postRoiFree && g_termStatsDumped && postRoiWallSec() < g_postRoiSince + wait;
}
/* 1.12.189: the balance no barrier could apply (reads settled after a core's last barrier, or a
 * core parked or exited when they settled) extends that core's end: the replays are settled (what is pending replayed,
 * the controllers drained) and the run time raised to the latest end + balance of the cores it is taken over. The
 * replays' windows close at the raised run time (finalize). Cut mode only (the closed-loop replay). */
/* (1.12.220) single-process co-simulation: the host core that rang the latest doorbell, whose ROI-relative clock at the
 * doorbell is the device's axis origin (PEMemoryInterface::spDevShift); ~0u = none */
static uint32_t g_spDoorbellCore = ~0u;
static void recExtendRunTime() {
    if (g_cutDramHeld)   // (1.12.189): see g_cutDramFolded
        info("[roi] DRAM fold point held at the latest point folded %lu time(s) (largest drop %lu cycles): a core's clock fell behind it",
             (unsigned long)g_cutDramHeld, (unsigned long)g_cutDramHeldMax);
    DramEpochReplay* reps[2] = { zinfo->dramReplay, (zinfo->hostDramReplay != zinfo->dramReplay) ? zinfo->hostDramReplay : nullptr };
    bool any = false;
    GarnetNetwork* const loop = (zinfo->garnetNetwork && ((zinfo->garnetNetwork->isCycleAccurate() && zinfo->garnetNetwork->closedLoop()) || zinfo->garnetNetwork->bankLoop())) ? zinfo->garnetNetwork : nullptr;   // (1.14.27)
    if (zinfo->dramReplay && zinfo->dramReplay->joinOn() && zinfo->garnetNetwork && zinfo->garnetNetwork->closedLoop()) {   // (1.14.27): the loop to its end before the controller is drained
        zinfo->dramReplay->joinFeedAll();
        zinfo->garnetNetwork->drainPendingRecords(true, pimidEpochPl() > 0 ? pimidEpochPl() : 10000, zinfo->numPhases);
    } else if (loop && !loop->stageMode() && zinfo->dramReplay && zinfo->dramReplay->lineRun())   // (1.14.72): the elements' records need what the network measured
        loop->drainPendingRecords(g_mpi_thread_mode || loop->cutAxis(), pimidEpochPl() > 0 ? pimidEpochPl() : 10000, zinfo->numPhases);
    for (DramEpochReplay* r : reps) if (r && r->cutMode()) { r->settleFinal(); any = true; }
    if (loop) loop->drainPendingRecords(g_mpi_thread_mode || loop->cutAxis(), pimidEpochPl() > 0 ? pimidEpochPl() : 10000, zinfo->numPhases);   // to its end: what each PE still owes
    if ((!any && !loop) || !zinfo->roiWall.ended || (zinfo->roiWall.source != 2 && zinfo->roiWall.source != 3)) return;
    const uint64_t run = zinfo->roiWall.mpiEnd;
    uint64_t best = 0; int bestCore = -1; double bestOwed = 0.0; uint32_t n = 0, lineOpen = 0; bool signedEnd = false;
    /* (1.12.220) single-process co-simulation: the device's axis starts at the doorbell, on the clock of the host core
     * that rang it, after its flush and launch. That core waited for its accesses before ringing; their balance,
     * or a waited access completing past the doorbell, delays the doorbell, and so the start and the end of every
     * device PE by the same amount (the core does no ROI work after it: its thread runs on the device). */
    double devStart = 0.0, hostOwed = 0.0, hostPast = 0.0;
    const uint32_t dc = g_spDoorbellCore;
    if (g_spCut && !g_mpi_thread_mode && g_spHostLast == ~0u && zinfo->roiWall.source == 3 && zinfo->roiWall.mpiEndFreqMHz == 0 && dc < MAX_THREADS && dc < zinfo->numCores) {
        uint32_t hMHz = 0, dMHz = zinfo->hierarchy.nocBandwidthFreqMHz;
        for (uint32_t nd = 0; nd < zinfo->nodeMap.numNodes && nd < 16; nd++)
            if (dc >= zinfo->nodeMap.nodes[nd].coreStart && dc < zinfo->nodeMap.nodes[nd].coreEnd) hMHz = zinfo->nodeMap.nodes[nd].freqMHz;
        if (hMHz == 0) hMHz = zinfo->freqMHz;
        double held = 0.0;
        for (DramEpochReplay* r : reps) if (r) { hostOwed += r->owedEnd(dc); double hE = 0.0; if (r->heldEnd(dc, 0, hE) && hE > held) held = hE; }
        const double owedRun = (dMHz && hMHz) ? hostOwed * (double)dMHz / (double)hMHz : hostOwed;   // host cycles -> the run time's clock
        hostPast = std::max(0.0, held - (double)g_spDoorbellAt);   // (1.14.27): the latest doorbell
        devStart = std::max(owedRun, hostPast);
        if (devStart < 1.0) devStart = 0.0;
    }
    /* (1.14.58) the network's balance nt of a PE without the wait the memory's settlement has charged it for already or charges it now (bal), as at a barrier (GarnetNetwork::loopSettle) */
    std::map<uint32_t, int64_t> memPaid; if (loop && !loop->stageMode() && loop->closedLoop() && zinfo->dramReplay) zinfo->dramReplay->delaysPaid([&memPaid](uint32_t c, int64_t t) { memPaid[c] = t; });
    std::map<uint32_t, double> onceOff;
    auto once = [&](uint32_t c, double nt, double bal) -> double {
        auto m = memPaid.find(c); if (m == memPaid.end() || nt < 1.0) return nt;
        uint64_t fm = 0; const double f = loop->loopForcedEnd(c, fm); if (f < 1.0) return nt;
        const double both = std::min({nt, f, std::max(0.0, (double)m->second + std::max(0.0, bal) - (double)fm)});
        onceOff[c] = both; return nt - both;
    };
    /* (1.14.72) simulation.ooo_replay: core: a core's end moves as its record says; its balance if the record does not reach the end */
    auto lineOwns = [&](uint32_t c) { return zinfo->dramReplay && zinfo->dramReplay->lineActive(c); };
    auto lineMove = [&](uint32_t c) -> double {
        double m = 0.0; if (!zinfo->dramReplay->lineEnd(c, m)) { m = 0.0; for (DramEpochReplay* r : reps) if (r) m += r->owedEnd(c, true); lineOpen++; }
        return std::max(m, -(double)g_rtEnd[c]);
    };
    for (uint32_t c = 0; c < zinfo->numCores && c < MAX_THREADS; c++) {
        if (!g_rtEndKnown[c]) continue;
        double owed = 0.0, held = 0.0;
        for (DramEpochReplay* r : reps) if (r) { owed += r->owedEnd(c); double hE = 0.0; if (r->heldEnd(c, g_rtEnd[c], hE) && hE > held) held = hE; }
        /* (1.12.189) a core also ends no earlier than its last access it waited for completed (heldEnd) */
        double peOwed = 0.0;
        if (c == g_spHostLast) {   // (1.14.27) the region ends on the host, after its last offload: in the run time's clock, and what the PE it came back from still owes
            uint32_t hMHz = 0; const uint32_t dMHz = zinfo->hierarchy.nocBandwidthFreqMHz, pe = g_spPeLeft;
            for (uint32_t nd = 0; nd < zinfo->nodeMap.numNodes && nd < 16; nd++)
                if (c >= zinfo->nodeMap.nodes[nd].coreStart && c < zinfo->nodeMap.nodes[nd].coreEnd) hMHz = zinfo->nodeMap.nodes[nd].freqMHz;
            if (hMHz == 0) hMHz = zinfo->freqMHz;
            if (dMHz && hMHz) owed = owed * (double)dMHz / (double)hMHz;
            if (pe < MAX_THREADS && g_rtEndKnown[pe]) {
                double o = 0.0, h = 0.0, nt = 0.0;
                for (DramEpochReplay* r : reps) if (r) { o += r->owedEnd(pe); double hE = 0.0; if (r->heldEnd(pe, g_rtEnd[pe], hE) && hE > h) h = hE; }
                peOwed = lineOwns(pe) ? lineMove(pe) : (loop && loop->loopOwedEnd(pe, nt)) ? std::max(0.0, o) + std::max(once(pe, nt, o), -(double)g_rtEnd[pe]) : std::max(0.0, std::max(o, h - (double)g_rtEnd[pe]));
            }
        }
        double add = std::max(0.0, std::max(owed, held - (double)g_rtEnd[c])) + devStart + peOwed;   // (1.12.220): + the move of the device start
        /* (1.14.27) the closed-loop network replay holds this PE's accesses: its end moves by what it still owes there, or is owed (the
         * memory's replay then settles its other accesses only; the times it keeps are not this PE's) */
        double net = 0.0;
        if (lineOwns(c)) {   // (1.14.72)
            add = devStart + peOwed + lineMove(c); signedEnd = true;
        } else if (loop && loop->stageMode()) {   // (1.14.27) the network stage: the replay settles all of the rank's accesses; its end moves by its balance either way, not before its last access ended
            double bal = 0.0, at = -1.0;
            for (DramEpochReplay* r : reps) if (r) { bal += r->owedEnd(c, true); double hE = 0.0; if (r->heldEnd(c, g_rtEnd[c], hE)) at = std::max(at, hE); }
            add = at >= 0.0 ? std::max(bal, at - (double)g_rtEnd[c]) : bal; signedEnd = true;
            if (pimid::debugChecks()) info("[roi] rank core %u: clock at its end %lu, balance %.0f, last access over at %.0f: settled end %.0f", c, (unsigned long)g_rtEnd[c], bal, at, (double)g_rtEnd[c] + add);
        } else if (loop && loop->loopOwedEnd(c, net)) { add = std::max(0.0, owed) + devStart + std::max(once(c, net, owed), -(double)g_rtEnd[c]); signedEnd = true; }
        else if (add < 1.0 && !loop) continue;
        if (add >= 1.0 || add <= -1.0) n++;
        const uint64_t e = (uint64_t)std::max<int64_t>(0, (int64_t)g_rtEnd[c] + (int64_t)add);
        if (e > best) { best = e; bestCore = (int)c; bestOwed = add; }
    }
    {
        if (lineOpen && pimid::debugChecks()) info("[roi] simulation.ooo_replay: the record of %u element(s) does not reach the region's end; their balance moves it", lineOpen);
        uint32_t oc = 0; double ox = 0.0; for (const auto& kv : onceOff) if (kv.second > ox) { ox = kv.second; oc = kv.first; }
        if (ox >= 1.0) info("[roi] %zu PE(s) ended with a wait that both the memory's and the network's settlement held; it is charged once (largest: PE %u, %.0f cycles) [1.14.58]", onceOff.size(), oc, ox);
    }
    if (devStart > 0.0)
        info("[roi] the DRAM balance of doorbell host core %u moves the device's start by %.0f cycles (its balance %.0f host cycles; its last waited access completes %.0f cycles past the doorbell)",
             dc, devStart, hostOwed, hostPast);
    if (signedEnd && best && best < run) {   // (1.14.27)
        zinfo->roiWall.mpiEnd = best;
        zinfo->roiWall.given = run - best;   // (1.14.42)
        info("[roi] run time lowered by what the closed-loop replay gives back: %lu -> %lu cycles (core %d: its end %lu %+.0f; %u core(s) with a balance)",
             (unsigned long)run, (unsigned long)best, bestCore, (unsigned long)g_rtEnd[bestCore], bestOwed, n);
    } else if (best > run) {
        zinfo->roiWall.mpiEnd = best;
        zinfo->roiWall.balance = best - run;
        info("[roi] run time raised by the DRAM balance no barrier applied: %lu -> %lu cycles (core %d: its end %lu + %.0f; %u core(s) with a balance)",
             (unsigned long)run, (unsigned long)best, bestCore, (unsigned long)g_rtEnd[bestCore], bestOwed, n);
    } else if (n) {
        info("[roi] DRAM balance no barrier applied on %u core(s); none ends past the run time %lu (latest: core %d, its end %lu + %.0f = %lu cycles)",
             n, (unsigned long)run, bestCore, (unsigned long)g_rtEnd[bestCore], bestOwed, (unsigned long)best);
    }
}

/* 1.12.189: a rank enters a message-passing operation: its DRAM balance first (see g_recSyncClk) */
static void recCommEntry(uint32_t tid) {
    if (tid >= MAX_THREADS || !cores[tid]) return;
    const uint32_t c = cids[tid];
    if (c >= MAX_THREADS) return;
    DramEpochReplay* reps[2] = { zinfo->dramReplay, (zinfo->hostDramReplay != zinfo->dramReplay) ? zinfo->hostDramReplay : nullptr };
    for (DramEpochReplay* r : reps) {
        if (!r || !r->cutMode()) continue;
        const uint64_t clk = cores[tid]->getCycles(), rr = cutAxisClock(c);
        uint64_t room = (clk > g_recSyncClk[c]) ? clk - g_recSyncClk[c] : 0;
        room = std::min<uint64_t>(room, (rr > g_recLastCut) ? rr - g_recLastCut : 0);
        r->reconcileCore(c, room);
    }
}
static inline void recSyncNote(uint32_t tid) {
    if (tid < MAX_THREADS && cores[tid] && cids[tid] < MAX_THREADS) {
        g_recSyncClk[cids[tid]] = cores[tid]->getCycles();
        if (zinfo->dramReplay) zinfo->dramReplay->noteSync(cids[tid]);   // (1.12.189): see DramEpochReplay::noteSync
        if (zinfo->hostDramReplay && zinfo->hostDramReplay != zinfo->dramReplay) zinfo->hostDramReplay->noteSync(cids[tid]);
    }
}

/* (1.12.202) launch causality, at the doorbell: the rank is still on its host core, its flush and launch charges are
 * retired (drainHostCharges); its launch completes at the host's ROI-relative clock now (a launch before the ROI
 * baseline is pre-ROI: nothing to wait for). */
static inline void cosimLaunchNote(uint32_t tid) {
    if (tid >= MAX_THREADS || !g_mpi_thread_mode || !mpi_roi_baselined) return;
    g_cosimLaunchPendHost[tid] = roiRelCycles(tid);
    g_cosimLaunchPendMHz[tid] = coreFreqMHzFor(tid);
}
/* (1.12.202) launch causality, on the device PE, once the rank's ROI has started (rankRoiStart: at its exit from the
 * entry barrier, which maps to the release): the kernel starts no earlier than the launch completed, so the PE's
 * ROI-relative clock is moved to the launch's completion. The entry barrier's own device-side charges lie before
 * the start and stay out; the launch train is in. The PE waits (syncToWaker: waiting, not activity) and the wait
 * is a sync point of the closed-loop DRAM replay. */
static void cosimLaunchApply(uint32_t tid) {
    if (tid >= MAX_THREADS || !g_cosimLaunchPendHost[tid] || thread_domain[tid].load() != DOMAIN_DEVICE) return;
    if (g_rankRoiStart[tid] != 3) return;   // its ROI has not started yet: at its start
    if (!thread_initialized[tid] || !cores[tid] || cids[tid] >= zinfo->numCores) return;
    const uint64_t host = g_cosimLaunchPendHost[tid];
    const uint32_t hMHz = g_cosimLaunchPendMHz[tid], pMHz = coreFreqMHzFor(tid);
    g_cosimLaunchPendHost[tid] = 0;
    const uint64_t devRel = cyclesFromDomain(host, hMHz, pMHz), cur = roiRelCycles(tid);
    uint64_t skip = 0;
    if (devRel > cur) skip = cores[tid]->syncToWaker(cores[tid]->pimidRawCycle() + (devRel - cur));
    g_cosimLaunchDevRel[tid] = devRel;
    if (skip) { recSyncNote(tid); setSyncNote(tid); }   // (1.12.216): setSyncNote, the launch's completion placed its clock
    /* (1.13.2): the flush fence this rank's PE waits for is compared on its clock, which starts here (fenceCoreStart) */
    if (zinfo->dramReplay) zinfo->dramReplay->fenceCoreStart(cids[tid], devRel);
    if (zinfo->hostDramReplay && zinfo->hostDramReplay != zinfo->dramReplay) zinfo->hostDramReplay->fenceCoreStart(cids[tid], devRel);
    info("Thread %d: device kernel starts at its launch's completion: host ROI-relative %lu cycles at %u MHz = %lu PE "
         "cycles at %u MHz; the PE waited %lu cycles", tid, (unsigned long)host, hMHz, (unsigned long)devRel, pMHz,
         (unsigned long)skip);
}
/* (1.12.199): see g_rankRoiStart. The ROI of the rank on thread tid starts now, on its core's clock: the core is
 * re-baselined (Core::markRoiBegin: its ROI statistics and the origin of the clock its NoC and DRAM records, its cut
 * clock and its end in the run time are on; mpi_roi_base_cyc: its rendezvous clock's, and the record origin of an
 * in-order or OOO core). A core more than one rank shares (host ranks of a no-offload run with more ranks than host
 * cores) keeps its first rank's start, so the clock of a rank already running on it never moves. The start is a
 * rendezvous for the reconciliation (recSyncNote): nothing before it is rewound. */
static void rankRoiStart(uint32_t tid) {
    if (tid >= MAX_THREADS || g_rankRoiStart[tid] == 3) return;
    const uint32_t c = cids[tid];
    if (!cores[tid] || c >= zinfo->numCores || c >= MAX_THREADS || !zinfo->cores[c]) { g_rankRoiStart[tid] = 2; return; }   // not on its core: at its next block
    g_rankRoiStart[tid] = 3;
    if (!g_coreRoiStarted[c]) {
        g_coreRoiStarted[c] = true;
        zinfo->cores[c]->markRoiBegin();
        mpi_roi_base_cyc[c] = zinfo->cores[c]->getCycles();
        g_rankRoiBaseCache[tid] = mpi_roi_base_cyc[c];
        recSyncNote(tid);
        if (zinfo->dramReplay) zinfo->dramReplay->settleOrigin(c);   // (1.12.216): see settleMark
    }
    g_rankRoiStartedN.fetch_add(1);
    cosimLaunchApply(tid);   // (1.12.202): a co-sim rank's kernel starts at its launch's completion
}
/* the rank on thread tid has made its last operation in the entry barrier: an ALU PE has timed its charges as they
 * were made; an in-order or OOO core times the barrier's block at its next one */
static inline void rankRoiAtExit(uint32_t tid) {
    if (tid < MAX_THREADS && cores[tid] && cores[tid]->wakeStampable()) rankRoiStart(tid);
    else if (tid < MAX_THREADS) g_rankRoiStart[tid] = 2;
}
/* a later operation of the rank: its ROI has started by then */
static inline void rankRoiFallback(uint32_t tid) {
    if (tid < MAX_THREADS && (g_rankRoiStart[tid] == 1 || g_rankRoiStart[tid] == 2)) rankRoiStart(tid);
}

/* (1.14.27) A region shorter than one phase ends before the cores and the memory replay have met once: waits between cores and
 * the memory's load are settled at phase ends, so such a run time can be far off. Said, not changed. */
static void shortRegionNote() {
    if (!zinfo->roiWall.ended) return;
    const uint64_t c = zinfo->roiWall.cycles();
    const uint64_t pl = (zinfo->roiWall.source != 1 && zinfo->roiWall.mpiEndFreqMHz == 0) ? pimidPlDev() : zinfo->phaseLength;   // the run time's own clock
    if (c > 0 && c < pl)
        info("[roi] WARNING: the region of interest took %lu cycles, less than one simulation step (%lu cycles, simulation.phase_length). Waits between "
             "cores and the load of the memory are settled between steps, so this run time can be far off: use a larger input, or compare with a "
             "shorter simulation.phase_length", (unsigned long)c, (unsigned long)pl);
    /* (1.14.56) The detailed network prices a step with what it measured in the step before; until about 20 steps have passed the
     * start and the end of the run weigh enough to show (docs/changelog.md, 1.14.56, has the test: DRAM devices, the closed loop). Said, not changed. */
    if (c >= pl && pl > 1000 && c < 20 * pl && zinfo->dramReplay && zinfo->garnetNetwork && zinfo->garnetNetwork->isCycleAccurate() && zinfo->garnetNetwork->closedLoop())
        info("[roi] NOTE: a short run: %lu cycles are %.1f simulation steps of %lu (simulation.phase_length). The detailed network prices each step with "
             "what it measured in the step before; with fewer than 20 steps the run time can differ by more than 10 %% from the same run with shorter "
             "steps. Compare with simulation.phase_length: 1000 and simulation.dram_epoch_cycles: 1000 (both), or use a larger input", (unsigned long)c, (double)c / pl, (unsigned long)pl);
}

static void dumpTerminationStats() {
    if (!__sync_bool_compare_and_swap(&g_termStatsDumped, 0, 1)) return;

    recordProtocolTailStats();   // 1.8.7: fill the protocolTail receipt BEFORE the dump
    /* 1.12.18: the run time is closed before the stats
     * and the DRAM replay's window read it. */
    cutHoldReport();   // (1.12.188): the cut hold's counters (device scope: the window ends here)
    if (g_mpi_thread_mode) roiWallCloseMpi("termination dump");
    else roiWallEnd(MAX_THREADS, "no roi_end before the stats write: closed at the dump's phase");
    recExtendRunTime();   // 1.12.189
    shortRegionNote();
    info("Dumping termination stats");
    rtPrintStats();   // 1.12.18: PIM runtime primitives, per core
    if (g_repLinePriced.load() + g_repLineHeld.load() > 0) {   // (1.12.279); (1.12.289): split at the region of interest
        const uint64_t tp = g_repLinePriced.load(), th = g_repLineHeld.load();
        const uint64_t bp = g_repRoiSeen[0] ? g_repAtRoi[0][0] : 0, bh = g_repRoiSeen[0] ? g_repAtRoi[0][1] : 0;
        const uint64_t ep = g_repRoiSeen[1] ? std::max(g_repAtRoi[1][0], bp) : tp, eh = g_repRoiSeen[1] ? std::max(g_repAtRoi[1][1], bh) : th;
        info("[core] REP string accesses in the ROI: %lu priced (the first to each line), %lu within a line the same "
             "instruction had already priced, not priced again (block copy, one access per line); before the ROI: "
             "%lu priced, %lu not priced again; after it: %lu priced, %lu not priced again [(1.12.279), (1.12.289)]",
             (unsigned long)(ep - bp), (unsigned long)(eh - bh), (unsigned long)bp, (unsigned long)bh,
             (unsigned long)(tp - ep), (unsigned long)(th - eh));
    }
    PEMemoryInterface::addressMapReport();   // (1.14), PIMID_MAP_COUNT=1 only
    zinfo->trigger = 20000;
    for (StatsBackend* backend : *(zinfo->statsBackends)) {
        if (zinfo->dramReplay) zinfo->dramReplay->finalize();   // 1.11.98: replay the tail, fold the controller totals
        relayReport();   // (1.14.27)
        if (zinfo->hostDramReplay) zinfo->hostDramReplay->finalize();   // 1.12.18
        backend->dump(false);
    }

    dumpGapHistograms();   // 1.11.40: measurement only
    dumpFenceCensus();     // (1.14.20) PIMID_DEBUG_CHECKS only
    dumpProfileChecks();   // (1.14.20) PIMID_DEBUG_CHECKS only

    if (zinfo->garnetNetwork) {
        /* 1.11.92 (F11): the records of the phase after the last drain were
         * never replayed, so the final phase was missing from every count.
         * Replay what is pending (thread-MPI: every bucket still held back
         * by the cut) before the stats are written. */
        uint64_t tail = zinfo->garnetNetwork->drainPendingRecords(
            threadMpiMode(), pimidEpochPl(), zinfo->numPhases + 1);   // (1.12.283): the device's epoch
        if (tail)
            info("[roi] %lu pending NoC records replayed before the final stats write",
                 (unsigned long)tail);
        if (g_spCut && zinfo->garnetNetwork->cutAxis()) {   // 1.12.18
            uint64_t late = 0, lateEp = 0, stale = 0, reads = 0;
            zinfo->garnetNetwork->frozenCounters(late, lateEp, stale, reads);
            info("[EpochFeedback] single-process cut: %lu NoC record(s) behind a cut already taken, %lu packet(s) joined a later epoch, "
                 "%lu of %lu keyed read(s) took an epoch before the lag [1.12.18]",
                 (unsigned long)late, (unsigned long)lateEp, (unsigned long)stale, (unsigned long)reads);
        }
        zinfo->garnetNetwork->setTotalCycles(pimidHostToDev(zinfo->globPhaseCycles));   // (1.12.277): in device cycles
        std::string garnetStatsPath = std::string(zinfo->outputDir) + "/garnet_stats.txt";
        zinfo->garnetNetwork->writeStatsFile(garnetStatsPath.c_str());
        zinfo->garnetNetwork->printStats();
    }
    __sync_synchronize();
    g_termStatsWritten = 1;   // (1.12.180): the statistics are written; from here nothing is ordered any more
}

/* 1.11.94: the guest's exit status. The exit/exit_group syscall hook below
 * stores the status the workload exited with; SimEnd() hands it to the host
 * as QEMU's own exit code. It was always 0, so a workload that REFUSED at
 * data preparation (pimid_devorg: PREP REFUSED, exit 1) or failed an
 * assertion came back to the simulator as a completed run, which then parsed
 * and priced the whole run as a measurement. */
static int g_guest_exit_status = 0;
/* (1.12.115): the guest reached exit/exit_group. QEMU also leaves through the
 * plugin's exit when it fails to start the guest (a launch error: "mmap stack",
 * "Cannot allocate vsyscall page", a reserved range too small, a bad image);
 * SimEnd's exit code then said 0 and the launcher read an all-zero run. */
static bool g_guest_exit_seen = false;
/* (1.12.115): the guest executed a block. A run that ends without the guest's own
 * exit (the termination condition: simulation.max_instructions, the end of a
 * message-passing ROI) did run; only a QEMU that never started the guest did not */
static std::atomic<bool> g_guest_ran{false};
static const int kExitGuestNotStarted = 125;   // the guest QEMU failed before the workload exited
static bool g_guest_signalled = false;         // (1.14.27): a signal ended the guest (plugin_exit)
static const int kExitGuestSignal = 123;       // (1.14.27): the same, as the run's status
static const int kExitRoiNeverOpened = 124;    // the workload has ROI markers, the ROI never opened

void SimEnd() {
    dumpApproxProfile();
    if (zinfo && zinfo->garnetNetwork) zinfo->garnetNetwork->dumpInjectionCensus();
    if (g_ooo_present) {
        uint64_t mispred = 0;
        for (uint32_t c = 0; c < zinfo->numCores; c++)
            if (zinfo->cores[c] && zinfo->cores[c]->asOOOCore()) {
                // mispredBranches is a private OOO counter surfaced via stats;
                // aggregate from the stats tree is complex here, so report the
                // fed-branch total and let zsim.out carry per-core mispredicts.
            }
        (void)mispred;
        uint64_t br = g_brDynCount.load();
        info("==== OOO BRANCH PREDICTOR: %lu dynamic conditional branches resolved "
             "and fed to the predictor (per-core mispredBranches in zsim.out) ====",
             (unsigned long)br);
    }
    if (__sync_bool_compare_and_swap(&perProcessEndFlag, 0, 1) == false) {
        while (true) {
            struct timespec tm;
            tm.tv_sec = 1;
            tm.tv_nsec = 0;
            nanosleep(&tm, nullptr);
        }
    }

    dumpTerminationStats();

    if (zinfo->mpiStats.messages > 0) {
        info("MPI Stats: %lu messages, %lu total latency cycles, %lu barriers",
             zinfo->mpiStats.messages, zinfo->mpiStats.totalLatency,
             zinfo->mpiStats.barrierCount);
    }
    mpiTxReport();   // (1.13.2)

    if (zinfo->coherence.enabled) {
        info("Coherence Stats: %s mode, %lu roi_begin flushes, %lu total flush cycles charged",
             zinfo->coherence.mode == 0 ? "unified" : "separate",
             (unsigned long)zinfo->coherence.flushCount,
             (unsigned long)zinfo->coherence.flushCyclesCharged);
    }

    if (zinfo->sched) zinfo->sched->notifyTermination();
    pimidDumpFlushSummary();
    pimidDumpNtStoreSummary();   // (1.14.27)
    pimidDumpStoreSkipSummary();   // (1.14.27)
    if (g_storeSkip) SimpleMemory::dumpLoad();
    pimidDumpSwPrefetchSummary();

    /* (1.12.115): a run that did not happen is not reported as one */
    if (!g_guest_exit_seen && !g_guest_ran.load()) {   // (1.12.115): and it never ran
        fprintf(stderr, "[guest] FATAL: the guest QEMU exited before the workload ran (a launch error is printed above); "
                        "nothing was simulated (exit %d)\n", kExitGuestNotStarted);
        g_guest_exit_status = kExitGuestNotStarted;
    } else if (g_guest_signalled) {   // (1.14.27): status 0 and a full set of results before
        fprintf(stderr, "[guest] FATAL: the workload was ended by a signal (an abort or a memory fault; QEMU names it above), not by its own "
                        "exit: its counts are those of an unfinished run (exit %d)\n", kExitGuestSignal);
        g_guest_exit_status = kExitGuestSignal;
    } else if (g_guest_exit_status == 0 && g_ffPreRoi) {   // (1.13.3)
        if (g_maxInstrsReached.load())
            fprintf(stderr, "[guest] FATAL: the run ended in the pre-ROI fast phase (simulation.pre_roi: fast) before its ROI baseline "
                            "because simulation.max_instructions (%llu) was reached; nothing was measured; raise "
                            "simulation.max_instructions (exit %d)\n",
                    (unsigned long long)g_maxInstrsLimit.load(), kExitRoiNeverOpened);
        else
            fprintf(stderr, "[guest] FATAL: the run ended in the pre-ROI fast phase (simulation.pre_roi: fast): its ROI baseline was never "
                            "taken, so nothing was measured; run it with simulation.pre_roi: detailed (exit %d)\n", kExitRoiNeverOpened);
        g_guest_exit_status = kExitRoiNeverOpened;
    } else if (g_guest_exit_status == 0 && getenv("PIMID_ROI_EXPECTED") && !g_roi_begin_seen.load()) {
        if (g_maxInstrsReached.load())
            fprintf(stderr, "[guest] FATAL: the workload carries ROI markers but its ROI never opened: the run ended before the ROI "
                            "because simulation.max_instructions (%llu) was reached; nothing was measured; raise "
                            "simulation.max_instructions (exit %d)\n",
                    (unsigned long long)g_maxInstrsLimit.load(), kExitRoiNeverOpened);
        else
            fprintf(stderr, "[guest] FATAL: the workload carries ROI markers but its ROI never opened; "
                            "nothing was measured (exit %d)\n", kExitRoiNeverOpened);
        g_guest_exit_status = kExitRoiNeverOpened;
    }
    if (pimid::debugChecks() &&
        ((zinfo->dramReplay && zinfo->dramReplay->pumCheckFailed()) ||
         (zinfo->hostDramReplay && zinfo->hostDramReplay->pumCheckFailed()))) {
        if (g_guest_exit_status == 0) g_guest_exit_status = 1;
    }

    silentReport();   // (1.14.27)
    if (g_peIsa == peisa::ISA_RV64) riscvdec::report();          // (1.14.14) rv64 coverage and unknowns
    else if (g_peIsa == peisa::ISA_AARCH64) { a64dec::report(); a64dec::diag::report(); }    // (1.14.15) aarch64 coverage and unknowns

    /* Terminate the process.  Background threads (contention sim, scheduler
     * watchdog) won't exit on their own, same as the original ZSim behaviour.
     * Use _exit() rather than exit() to avoid re-entering atexit/plugin_exit. */
    _exit(g_guest_exit_status & 0xff);
}

/* ---- Thread management ---- */

/* 1.12.18 (2026-10-24, MPI checksums): SimThreadFini once per SimThreadStart.
 * After a thread-MPI ROI the ranks run to their exit; each rank thread is
 * finished by vcpu_exit_cb, and plugin_exit finished it again (Scheduler::
 * finish assertion, scheduler.h gidMap, then a QEMU-internal SIGSEGV). */
static bool g_simThreadFinished[MAX_THREADS + 1];
static void SimThreadStart(uint32_t tid) {
    info("Thread %d starting", tid);
    if (tid > MAX_THREADS) {
        panic("tid > MAX_THREADS");
    }
    g_simThreadFinished[tid] = false;
    ProcessTreeNode* procTree = zinfo->procArray[procIdx];
    zinfo->sched->start(procIdx, tid, procTree->getMask());

    fPtrs[tid] = joinPtrs;
    clearCid(tid);
}

static void SimThreadFini(uint32_t tid) {
    if (tid <= MAX_THREADS && g_simThreadFinished[tid]) return;   // 1.12.18: finished already (see SimThreadStart)
    if (tid <= MAX_THREADS) g_simThreadFinished[tid] = true;
    // Thread left permanently -> EXITED (exempt from the epoch cut).
    if ((g_mpi_thread_mode || g_spCut) && tid < MAX_THREADS && cids[tid] < MAX_THREADS)   // 1.12.18: single-process cut too
        g_coreRoiState[cids[tid]].store(2, std::memory_order_release);
    zinfo->sched->finish(procIdx, tid);
    cids[tid] = UNINITIALIZED_CID;
}

/**
 * Deferred thread initialization -- called on first execution callback.
 * Uses the thread's domain to select the appropriate core-type mask.
 */
/* 1.9.20: the device-side mask for this thread -- a single-PE home mask when
 * pinning is on and this rank can own a home outright, else the full device
 * mask (old behaviour). Ownership is permanent for the life of the run: a rank
 * that migrates back to the host and returns later reclaims the same PE, so the
 * placement is stable end-to-end and not just per-migration. */
static const g_vector<bool>& deviceMaskFor(uint32_t tid) {
    if (!g_pin_device_homes) return device_mask;   // (1.12.76): every mode, not thread-MPI only
    if (tid >= MAX_THREADS || device_core_list.empty()) return device_mask;

    uint32_t vcpu = tidToVcpu[tid];
    if (vcpu == UNINITIALIZED_CID) return device_mask;

    std::lock_guard<std::mutex> lock(pinMutex);
    uint32_t idx = vcpu % (uint32_t)device_core_list.size();
    if (g_sysMode && vcpu < MAX_VCPUS && g_sysPeOfVcpu[vcpu]) idx = (uint32_t)(g_sysPeOfVcpu[vcpu] - 1) % (uint32_t)device_core_list.size();
    /* Collision guard: a non-bijective vcpu set (more device threads than PEs,
     * or non-contiguous vcpu indices aliasing under the modulo) would pin two
     * ranks to one PE, and two ranks that must run concurrently -- across an MPI
     * barrier, say -- would then deadlock against each other. Fall back to the
     * unpinned mask for the loser rather than risk that; the run stays correct
     * and merely keeps the old nondeterminism. */
    if (device_home_owner[idx] != UNINITIALIZED_CID &&
        device_home_owner[idx] != vcpu) {
        if (!g_pin_fallback_warned) {
            g_pin_fallback_warned = true;
            warn("[ZSim] 1.9.20 PE pinning: vcpu %u collides with vcpu %u on "
                 "device PE %u (%lu PEs); falling back to the unpinned device "
                 "mask for colliding ranks -- run-to-run placement will NOT be "
                 "deterministic. Set PIMID_NO_PE_PIN=1 to disable pinning.",
                 vcpu, device_home_owner[idx], device_core_list[idx],
                 (unsigned long)device_core_list.size());
        }
        return device_mask;
    }
    device_home_owner[idx] = vcpu;

    g_vector<bool>& m = device_home_mask[tid];
    if (m.size() != zinfo->numCores) m.resize(zinfo->numCores, false);
    for (uint32_t i = 0; i < zinfo->numCores; i++) m[i] = false;
    m[device_core_list[idx]] = true;
    return m;
}

/* (1.12.76): host homes, as the device homes above: thread vcpu -> host core
 * host_core_list[vcpu % n], one owner per core; a thread that collides keeps the
 * whole host mask. With OMP_PROC_BIND=true / OMP_PLACES=cores (set by PIMID)
 * libgomp binds thread i to place i: this is that placement. */
static g_vector<uint32_t> host_core_list;
static g_vector<uint32_t> host_home_owner;
static g_vector<g_vector<bool>> host_home_mask;
static bool g_host_pin_warned = false;
static const g_vector<bool>& hostMaskFor(uint32_t tid) {
    if (!g_pin_device_homes || tid >= MAX_THREADS || host_core_list.empty()) return host_mask;
    const uint32_t vcpu = tidToVcpu[tid];
    if (vcpu == UNINITIALIZED_CID) return host_mask;
    std::lock_guard<std::mutex> lock(pinMutex);
    const uint32_t idx = vcpu % (uint32_t)host_core_list.size();
    if (host_home_owner[idx] != UNINITIALIZED_CID && host_home_owner[idx] != vcpu) {
        if (!g_host_pin_warned) {
            g_host_pin_warned = true;
            warn("[ZSim] host pinning: vcpu %u and vcpu %u share host core %u (%lu host cores); the later thread "
                 "keeps the whole host mask", vcpu, host_home_owner[idx], host_core_list[idx],
                 (unsigned long)host_core_list.size());
        }
        return host_mask;
    }
    host_home_owner[idx] = vcpu;
    g_vector<bool>& m = host_home_mask[tid];
    if (m.size() != zinfo->numCores) m.resize(zinfo->numCores, false);
    for (uint32_t i = 0; i < zinfo->numCores; i++) m[i] = false;
    m[host_core_list[idx]] = true;
    return m;
}
static inline const g_vector<bool>& schedMaskFor(uint32_t tid) {
    return (thread_domain[tid].load() == DOMAIN_DEVICE) ? deviceMaskFor(tid)
                                                        : hostMaskFor(tid);   // (1.12.76): pinned host home
}
static void ensureThreadInit(uint32_t tid) {
    if (thread_initialized[tid]) return;
    thread_initialized[tid] = true;

    const g_vector<bool>& mask = schedMaskFor(tid);

    if (g_sysDet && tid < MAX_THREADS) g_sysStartLine[tid] = 1;   // system mode: printed at its first join, in turn order
    else info("Thread %d starting (domain=%s)", tid,
              thread_domain[tid].load() == DOMAIN_DEVICE ? "DEVICE" : "HOST");

    if (tid >= MAX_THREADS) {
        panic("tid >= MAX_THREADS");
    }
    COSIMTRACE("tid=%u sched->start enter (domain=%s)", tid,
               thread_domain[tid].load() == DOMAIN_DEVICE ? "DEV" : "HOST");
    zinfo->sched->start(procIdx, tid, mask);
    COSIMTRACE("tid=%u sched->start done", tid);
    fPtrs[tid] = joinPtrs;
    clearCid(tid);
}

/* ---- Join functions (thread waits for scheduler) ---- */

static std::atomic<uint32_t> trace_join_count[MAX_THREADS];

static void twSyncApply(uint32_t tid, uint32_t cid);   // (1.12.284): see "a timed wait expires on simulated time"
static void sysElemAxis(uint32_t cid) {   // (1.14.27): an element's region clock takes its place on the phase clock
    if (g_sysMode && g_spCut && cid < zinfo->numCores && zinfo->cores[cid] && zinfo->cores[cid]->pimidCacheDevice && zinfo->hierarchy.mpiNocBaselined && g_sysRoiGpc != ~0ull) {
        const uint64_t raw = zinfo->cores[cid]->pimidRawCycle(), b = pimidHostToDev(g_sysRoiGpc), cur = PEMemoryInterface::cutRoiRel(cid, raw);
        if (raw > b && raw - b > cur) {
            PEMemoryInterface::clkAdoptRel(cid, raw - b);
            g_sysAxisN.fetch_add(1, std::memory_order_relaxed);
            g_sysAxisCyc.fetch_add(raw - b - cur, std::memory_order_relaxed);
        }
    }
}
static void spAxisNote(uint32_t tid, uint32_t cid, bool toHost) {   // (1.14.27): after the thread left core cid
    if (!g_spCut || g_mpi_thread_mode || g_sysMode || tid >= MAX_THREADS || cid >= zinfo->numCores || !zinfo->cores[cid] || !zinfo->hierarchy.mpiNocBaselined) return;
    Core* const co = zinfo->cores[cid];
    const bool pe = co->wakeStampable() || co->pimidCacheDevice;
    g_spAxisAt[tid] = PEMemoryInterface::cutRoiRel(cid, co->pimidRawCycle());
    if (toHost) { if (pe) g_spPeLeft = cid; }
    else { g_spHostLast = ~0u; if (!pe) { g_spDoorbellCore = cid; g_spDoorbellAt = g_spAxisAt[tid]; } }
}
static void spAxisApply(uint32_t tid, uint32_t cid) {   // (1.14.27): at its join on the next core
    if (tid >= MAX_THREADS || !g_spAxisAt[tid] || cid >= zinfo->numCores || !zinfo->cores[cid]) return;
    const uint64_t at = g_spAxisAt[tid];
    g_spAxisAt[tid] = 0;
    Core* const co = zinfo->cores[cid];
    const uint64_t cur = PEMemoryInterface::cutRoiRel(cid, co->pimidRawCycle());
    if (at > cur) {   // never back
        if (co->wakeStampable()) co->syncToWaker(co->pimidRawCycle() + (at - cur));
        else PEMemoryInterface::clkAdoptRel(cid, at);
    }
    if (!co->wakeStampable() && !co->pimidCacheDevice) g_spHostLast = cid;
}
static void Join(uint32_t tid) {
    if (g_sysMode && pimidPostRoiFree()) sysClockRelease();
    if (pimidPostRoiFree()) { fPtrs[tid] = nopPtrs; return; }   // 1.12.18: after the ROI, run free
    /* trace only each thread's first few joins -- the startup hang window */
    bool tr = g_cosim_trace && tid < MAX_THREADS && trace_join_count[tid]++ < 6;
    if (tr) COSIMTRACE("tid=%u sched->join enter", tid);
    const int jv = (tid < MAX_THREADS) ? (int)tidToVcpu[tid] : -1;
    if (jv >= 0) sysAt((unsigned)jv, 5);
    if (g_sysDet) sysDetGate(tid);   // system mode: woken CPUs join in index order
    if (jv >= 0) sysAt((unsigned)jv, 6);
    PIMID_JITTER(JOIN);
    uint32_t cid = zinfo->sched->join(procIdx, tid);
    if (jv >= 0) sysAt((unsigned)jv, 7);
    PIMID_JITTER(JOINED);
    if (g_sysDet && tid < MAX_THREADS) {
        g_sysOut[tid].store(0);
        if (g_sysStartLine[tid]) {   // the guest CPUs' threads start together: their lines follow the turn order
            g_sysStartLine[tid] = 0;
            info("Thread %d starting (domain=%s)", tid, thread_domain[tid].load() == DOMAIN_DEVICE ? "DEVICE" : "HOST");
        }
    }
    if (tr) COSIMTRACE("tid=%u sched->join done cid=%u", tid, cid);
    setCid(tid, cid);
    if (unlikely(g_spmPendAny.load(std::memory_order_relaxed))) spmApplyPending(tid);   // (1.12.164)
    /* system mode: the join that ends a halt resumes the CPU's clock at its wake (g_sysWakeAt), not at the start of the
     * phase or where it left: the time it was halted is in its clock and in the time stamp counter it reads, and it
     * takes the interrupt no earlier than it was raised */
    if (g_sysMode && tid < MAX_THREADS && cores[tid]) {
        const uint64_t at = g_sysWakeAt[tid].exchange(0, std::memory_order_relaxed);
        const bool halted = g_sysHaltWake[tid].exchange(0, std::memory_order_relaxed);
        if (at) {   // the wake class: a CPU that halted runs again after its idle state's exit
            uint64_t w = 0;
            if (halted && g_sys.wakeOn) {   // the halt's length: from the CPU's clock when it halted to its wake
                const uint64_t hs = g_sysHaltStart[tid];
                w = sysWakeExit(tid, at > hs ? at - hs : 0);
            }
            const uint64_t sk = cores[tid]->syncToWaker(at + w);
            if (sk) { g_sysWakeCatchN.fetch_add(1, std::memory_order_relaxed); g_sysWakeCatchCyc.fetch_add(sk, std::memory_order_relaxed); }
        }
    }
    wakeSyncApply(tid, cid);   // 1.12.18 (sync to waker)
    twSyncApply(tid, cid);     // (1.12.284): a timed wait that expired resumes at its deadline
    spAxisApply(tid, cid);     // (1.14.27): a thread that moved between host and device goes on where it stopped
    detTurnBegin(tid, cid);
    /* system mode: the join that ends a halt during which the CPU left the cut (sysIdle). Its clock did not advance
     * while it was halted, so records stamped on it would fall behind the DRAM cut folded meanwhile and hold the cut
     * (it never moves back) until the core caught up: its record axis is re-based to that cut, the rule a woken
     * futex sleeper of a user-mode run takes from its waker. */
    if (g_sysMode && g_spCut && tid < MAX_THREADS && cid < zinfo->numCores && zinfo->cores[cid] && g_sysHaltLeft[tid].exchange(0)) {
        g_sysHaltJoinN.fetch_add(1, std::memory_order_relaxed);
        const uint64_t cur = PEMemoryInterface::cutRoiRel(cid, zinfo->cores[cid]->pimidRawCycle());
        if (g_cutDramFolded > cur) {
            PEMemoryInterface::clkAdoptRel(cid, g_cutDramFolded);
            g_sysRebaseN.fetch_add(1, std::memory_order_relaxed);
            g_sysRebaseCyc.fetch_add(g_cutDramFolded - cur, std::memory_order_relaxed);
        }
    }
    /* (1.14.27): an element's region clock leaves out the cycles it was halted (Core::getCycles), and no doorbell shifts it here:
     * after its launch it ran behind the host's by all the time before it, and its memory records with it. At a join its raw
     * clock is the phase's (InOrderCore::join), so that is its place. */
    sysElemAxis(cid);
    if (g_spCut && cid < MAX_THREADS) {   // 1.12.18: awake again -> ACTIVE (after the wake sync)
        uint32_t q = 1;
        g_coreRoiState[cid].compare_exchange_strong(q, 0);
    }

    const bool term = zinfo->terminationConditionMet;   // (1.12.180): read once (see TakeBarrier)
    if (unlikely(term) && pimidPostRoiFree()) {
        zinfo->sched->leave(procIdx, tid, cid);
        clearCid(tid);
        fPtrs[tid] = nopPtrs;
        return;
    }
    if (unlikely(term)) {
        info("Caught termination on join, exiting");
        zinfo->sched->leave(procIdx, tid, cid);
        SimEnd();
    }

    fPtrs[tid] = cores[tid]->GetFuncPtrs();
}

static void JoinLoad(THREADID tid, ADDRINT addr) {
    Join(tid);
    fPtrs[tid].loadPtr(tid, addr);
}

static void JoinStore(THREADID tid, ADDRINT addr) {
    Join(tid);
    fPtrs[tid].storePtr(tid, addr);
}

static void JoinBbl(THREADID tid, ADDRINT addr, BblInfo* bbl) {
    Join(tid);
    fPtrs[tid].bblPtr(tid, addr, bbl);
}

static void JoinFlush(THREADID tid, ADDRINT addr, uint8_t kind) {
    Join(tid);
    if (fPtrs[tid].flushPtr) fPtrs[tid].flushPtr(tid, addr, kind);
}

/* ---- BblInfo cache ---- */

/* system mode: the decoded-block cache key. Under a kernel one virtual address holds different code in different
 * processes, and kernel text is patched at run time, so a block is keyed by its guest-physical address, an FNV-1a hash
 * of its code bytes and its instruction count. */
static uint64_t sysBblKey(uint64_t tbAddr, uint32_t numInsns, struct qemu_plugin_tb* tb) {
    uint64_t pa = tbAddr, h = 1469598103934665603ull;
    (void)qemu_plugin_translate_vaddr(tbAddr, &pa);
    for (uint32_t k = 0; k < numInsns; k++) {
        uint8_t b[16];
        struct qemu_plugin_insn* insn = qemu_plugin_tb_get_insn(tb, k);
        size_t sz = qemu_plugin_insn_size(insn);
        if (sz > 16) sz = 16;
        qemu_plugin_insn_data(insn, b, 16);
        for (size_t j = 0; j < sz; j++) { h ^= b[j]; h *= 1099511628211ull; }
    }
    return (pa * 0x9E3779B97F4A7C15ull) ^ h ^ ((uint64_t)numInsns << 48);
}

static BblInfo* getOrCreateBblInfo(uint64_t tbAddr, uint32_t numInsns, uint32_t tbBytes,
                                   struct qemu_plugin_tb* tb) {
    const uint64_t bblKey = (g_sysMode && tb) ? sysBblKey(tbAddr, numInsns, tb) : tbAddr;
    std::lock_guard<std::mutex> lock(bblCacheMutex);

    auto it = bblCache.find(bblKey);
    if (it != bblCache.end()) {
        return it->second;
    }

    BblInfo* bbl = nullptr;
    /* Decode into DynUops + class census (since 1.11.15: for every core
     * type, not just OOO). Cap TB size to keep the transient decode buffers
     * bounded; oversized TBs fall back to the simple path with a ZERO census
     * (they are rare and typically not hot compute loops) -- the wrapper's
     * deficit guard sees that under-coverage and falls back to fractions if
     * it exceeds 5%. */
    if (g_decode_enabled && tb && numInsns > 0 &&
            numInsns <= 1024) {
        static const uint32_t MAXI = 1024;
        // Local per-call buffers (each thread translates independently; this is
        // on the stack, ~17KB, acceptable). Gather bytes+lengths for the decoder.
        static thread_local uint8_t bytesBuf[MAXI][16];
        static thread_local uint8_t lenBuf[MAXI];
        uint32_t n = numInsns;
        for (uint32_t k = 0; k < n; k++) {
            struct qemu_plugin_insn* insn = qemu_plugin_tb_get_insn(tb, k);
            size_t sz = qemu_plugin_insn_size(insn);
            if (sz > 16) sz = 16;
            lenBuf[k] = (uint8_t)sz;
            qemu_plugin_insn_data(insn, bytesBuf[k], 16);
        }
        if (g_peIsa == peisa::ISA_RV64 || g_peIsa == peisa::ISA_AARCH64) {
            /* (1.14.14) rv64, (1.14.15) aarch64: the same DynUop stream and
             * class census from the ISA's decoder; the x86 opcode-profile dump
             * is not decoded here (the decoder's own exit report lists the
             * unknowns). */
            bbl = (g_peIsa == peisa::ISA_RV64)
                      ? riscvdec::createDecodedBblInfo(tbAddr, bytesBuf, lenBuf, n, tbBytes)
                      : a64dec::createDecodedBblInfo(tbAddr, bytesBuf, lenBuf, n, tbBytes);
        } else if (g_ooo_dump) {
            std::vector<uint16_t> keys;
            bbl = x86dec::createDecodedBblInfo(tbAddr, bytesBuf, lenBuf, n, tbBytes, &keys);
            uint16_t* arr = nullptr;
            if (!keys.empty()) {
                arr = (uint16_t*)malloc(keys.size() * sizeof(uint16_t));
                memcpy(arr, keys.data(), keys.size() * sizeof(uint16_t));
            }
            g_tbApproxCache[tbAddr] = std::make_pair(arr, (uint32_t)keys.size());
        } else {
            bbl = x86dec::createDecodedBblInfo(tbAddr, bytesBuf, lenBuf, n, tbBytes);
        }
        /* (1.14.20) the compute unit class model: when a core group asks for it, count the
         * block's instructions by class and operand width (x86_cu_class.h) for the cores to price. */
        if (cuDecodeEnabled() && g_peIsa == peisa::ISA_X86_64) {
            cuclass::Census cen;
            x86cu::classifyBlock(bytesBuf, lenBuf, n, cen);
            cuCensusAdd(bbl, cen);
        }
    } else {
        bbl = createSimpleBblInfo(numInsns, tbBytes);
    }
    bblCache[bblKey] = bbl;
    return bbl;
}

/* ---- QEMU vcpu -> ZSim tid mapping ---- */

static uint32_t getOrAssignTid(unsigned int vcpu_index) {
    if (vcpu_index < MAX_VCPUS && vcpuToTid[vcpu_index] != UNINITIALIZED_CID) {
        return vcpuToTid[vcpu_index];
    }

    std::lock_guard<std::mutex> lock(tidMutex);
    /* Double-check under lock */
    if (vcpu_index < MAX_VCPUS && vcpuToTid[vcpu_index] != UNINITIALIZED_CID) {
        return vcpuToTid[vcpu_index];
    }

    /* (1.12.76): a thread's tid is its vCPU index, QEMU's cpu index, which the
     * parent assigns at the clone (cpu_get_free_index: one past the highest in
     * use), in the guest's own thread-creation order. Through 1.12.61 the tid was
     * nextTid++ in the order QEMU ran the plugin's vCPU-init callbacks, which QEMU
     * runs asynchronously on each new thread when it first executes, so the
     * host scheduler numbered the threads. */
    if (vcpu_index >= MAX_THREADS)
        panic("the program runs more than %d threads at once; the simulator holds %d (elements, host threads and the "
              "program's helper threads together)", MAX_THREADS, MAX_THREADS);
    uint32_t tid = vcpu_index;
    if (tid >= nextTid) nextTid = tid + 1;
    if (vcpu_index < MAX_VCPUS) {
        vcpuToTid[vcpu_index] = tid;
    }
    /* Remember the stable identity behind this (raced) tid so the device-home
     * assignment below can key on vcpu_index instead. */
    if (tid < MAX_THREADS) tidToVcpu[tid] = vcpu_index;
    return tid;
}

/* ---- Userdata struct passed from tb_trans to callbacks ---- */

struct TbUserdata {
    BblInfo* bblInfo;
    uint64_t tbAddr;
    /* PIMID_OOO_DUMP only: packed signatures of this TB's approx instructions,
     * plus its total instruction count, for dynamic opcode profiling. */
    uint16_t* approxKeys;
    uint32_t  numApproxKeys;
    uint32_t  numInsns;
    /* Branch-predictor wiring (OOO only): if this TB ends in a conditional
     * jcc, its PC and the two successor addresses, so the real taken/not-taken
     * direction can be resolved from the actual next TB and fed to the OOO
     * core's branch predictor. endsInCondBranch=false otherwise. */
    bool      endsInCondBranch;
    uint64_t  brPc;
    uint64_t  brTakenTarget;
    uint64_t  brFallthrough;
    /* Indirect control-flow wiring: if this TB's last instruction is a direct
     * call (E8), indirect call (FF /2,/3), indirect jmp (FF /4,/5), ret
     * (C3/C2) or (1.12.1) direct jmp (E9/EB), termKind holds the CtrlFlowKind
     * code (2..6, see ooo_core.h) and
     * termPc/termRetAddr its PC and (for calls) fall-through return address.
     * The actual target is resolved from the NEXT TB's start address, exactly
     * like the conditional-direction wiring above. termKind=0 otherwise.
     * Mutually exclusive with endsInCondBranch (one terminator per TB). */
    uint8_t   termKind;
    uint64_t  termPc;
    uint64_t  termRetAddr;
    /* 1.12.18 (PIM runtime primitives): RtRegion of this block, and at a
     * libgomp entry point its event (bit 15 set; kind | arg << 8). */
    uint8_t   rtRegion;
    uint16_t  rtSym;
    /* system mode (filled at translation only when g_sysMode) */
    uint64_t  tbPhys;      // the block's guest-physical address (its instruction fetch); else tbAddr
    uint8_t   sysKernel;   // the block is at a kernel-half address
    uint8_t   sysRep;      // the block is one REP string instruction (one iteration per execution, QEMU patch 0001)
    uint8_t   sysEvAny;    // any counted instruction below
    uint8_t   sysEv[SYS_EV_N];   // instructions of each kernel-event class in the block (exceptions / interrupts: 0)
    uint32_t  sysCost;     // host cycles its priced instructions add per execution
};

/* Per-thread pending conditional branch awaiting direction resolution (set when
 * a jcc-terminated TB executes, resolved by the NEXT TB's address). OOO only. */
static bool     g_brPending[MAX_THREADS];
static uint64_t g_brPc[MAX_THREADS];
static uint64_t g_brTaken[MAX_THREADS];
static uint64_t g_brFall[MAX_THREADS];

/* Per-thread pending indirect/call/ret terminator awaiting target resolution
 * (same next-TB mechanism; fed to the core as a CtrlFlowKind code >= 2 through
 * the branchPtr callback). 0 = none pending. */
static uint8_t  g_ctrlPending[MAX_THREADS];
static uint64_t g_ctrlPc[MAX_THREADS];
static uint64_t g_ctrlRet[MAX_THREADS];

/* ==== 1.12.18: PIM runtime primitives ===========
 *
 * "The PIM way, not as full SW overhead": a PE is NOT charged for executing
 * the parallel runtime's own code. Each runtime EVENT is charged the cost of
 * the corresponding PIM runtime primitive instead, as idle cycles (addDelay)
 * on the PE's own clock, in program order -- deterministic. The kernel's own
 * work stays simulated: user code inside a critical section, the reduce
 * arithmetic on user buffers, and every byte a message moves (the sender's
 * buffer read, the Garnet transfer, the receiver's write).
 *
 * Runtime code is "not executed on the PE": its blocks and memory accesses
 * are not fed to the core (no instructions, no cycles, no traffic, no
 * energy), exactly like the process-mode MPI comm window. The thread stays
 * ATTACHED to its core while it runs that code (an eager Join at each
 * dropped block), so the futex leave/join and the wake-sync stamps keep
 * working: a waiter still cannot run ahead of its releaser, and the primitive
 * cost is ADDED to that ordering (release, barrier and launch are charged
 * before the release stamp; an acquire is charged after the acquisition).
 *
 * Two sources of runtime code:
 *  1. libgomp (OpenMP). Recognised by ADDRESS RANGE: the executable mappings
 *     of libgomp.so in /proc/self/maps (guest_base 0). A thread enters the
 *     runtime when it jumps from the workload binary into libgomp; it leaves
 *     when control reaches the workload binary again (the outlined region
 *     body, or the return from the GOMP_* / omp_* call). Code in other
 *     libraries (libc: malloc, futex, pthread_create) is attributed to
 *     whichever side called it. The EVENT is the exported libgomp symbol the
 *     jump lands on (libgomp's .dynsym, read from the mapped file); a return
 *     from a region body into libgomp is the implicit barrier at the end of
 *     the region. No interposer library is needed and every GOMP_* entry
 *     point of any libgomp version is covered by construction; an entry
 *     point without a PIM primitive (tasks, target, teams, cancel) REFUSES.
 *  2. libpimid_mpi (thread-MPI shim). The shim brackets its bookkeeping with
 *     RT_BEGIN / RT_END and announces each protocol event with RT_EVENT.
 *
 * PEs only by default (apply_to: pe): a host CPU really runs libgomp, so
 * host cores keep executing it (apply_to: all extends the model to them).
 *
 * Costs (all overridable, simulation.pim_runtime.*; docs/yaml_reference.md):
 * UPMEM's measured on-chip primitives, the device's PEs treated as one sync
 * domain for locks and handshakes ("DPU-style atomics across the device's
 * PEs"); a barrier or launch among participants on separate PEs is priced over
 * the NoC instead (rtNetCost, after rtApplies):
 *  - lock acquire / release: 1 instruction each (UPMEM SDK syslib/mutex.h:
 *    acquire / release), latency 11 cycles per op (revolver pipeline: "same
 *    thread dispatched 11 cycles apart", Gomez-Luna et al., PrIM, IEEE Access
 *    2022, arXiv 2105.03814 Sec. 2.2; uPIMulator Table I).
 *  - barrier among participants sharing one PE: from PrIM Appendix
 *    Fig. 21 (reduction final step, 1 DPU, int64): (BARRIER tree - HANDS tree) / log2 T = 224 / 504 / 1201 /
 *    2777 cycles at T = 2 / 4 / 8 / 16, interpolated linearly in the
 *    participant count P, extrapolated linearly above 16 (printed).
 *  - OpenMP parallel launch: one barrier (tasklets are resident; a fork/join
 *    is a barrier_wait) -- the barrier table.
 *  - OpenMP reduction combine: PrIM Fig. 21 HANDS tree 304 / 768 / 1392 /
 *    2654 cycles at T = 2 / 4 / 8 / 16 (measured, includes the adds).
 *  - MPI point-to-point protocol: one handshake notify/wait pair (UPMEM SDK
 *    handshake.c, ~10 instructions x 11 cycles = 110), derived.
 *  - MPI collective step: one point-to-point handshake (110); MPI barrier:
 *    the barrier table.
 * Cycles are used as published (UPMEM DPU pipeline cycles, PrIM's DPU at
 * 350 MHz; the alu_core PE is the analogous pipeline); cycle_basis: time
 * converts them through time to the PE clock instead. */
enum RtKind { RTK_OMP_LAUNCH = 0, RTK_OMP_BARRIER, RTK_OMP_ACQUIRE, RTK_OMP_RELEASE, RTK_OMP_DISPATCH,
              RTK_OMP_REDUCTION, RTK_OMP_QUERY, RTK_MPI_P2P, RTK_MPI_COLL_STEP, RTK_MPI_RED_STEP,
              RTK_MPI_BARRIER, RTK_N };
static const char* const kRtKey[RTK_N] = {
    "omp_launch", "omp_barrier", "omp_lock_acquire", "omp_lock_release", "omp_loop_dispatch",
    "omp_reduction", "omp_query", "mpi_p2p_protocol", "mpi_collective_step", "mpi_reduction_step",
    "mpi_barrier" };
enum RtScale { RTS_CONSTANT = 0, RTS_LINEAR, RTS_LOG2 };
enum RtTable { RTT_NONE = 0, RTT_BARRIER, RTT_REDUCTION };
static const uint16_t RT_SYM_UNMAPPED = 0xff;   /* a libgomp entry point with no PIM primitive */
static const uint8_t RT_ARG_NONE = 0, RT_ARG_TEAM_RDX = 1, RT_ARG_ICV_RDI = 2;
enum RtRegion { RTR_OTHER = 0, RTR_USER = 1, RTR_GOMP = 2 };
enum RtState { RTS_UNSET = 0, RTS_KERNEL = 1, RTS_RUNTIME = 2 };

struct RtParams {
    bool enabled = true;
    bool allCores = false;          /* apply_to: all */
    bool timeBasis = false;         /* cycle_basis: time */
    double srcMHz = 350.0;          /* clock the published cycles were measured at (PrIM: 350 MHz DPU) */
    std::vector<std::pair<uint32_t, double>> barTab = { {2, 224}, {4, 504}, {8, 1201}, {16, 2777} };
    std::vector<std::pair<uint32_t, double>> redTab = { {2, 304}, {4, 768}, {8, 1392}, {16, 2654} };
    double cyc[RTK_N]   = { 0, 0, 11, 11, 22, 0, 1, 110, 110, 0, 0 };
    int    scale[RTK_N] = { 0 };
    int    table[RTK_N] = { RTT_BARRIER, RTT_BARRIER, RTT_NONE, RTT_NONE, RTT_NONE,
                            RTT_REDUCTION, RTT_NONE, RTT_NONE, RTT_NONE, RTT_NONE, RTT_BARRIER };
};
static RtParams g_rt;
static uint8_t  g_rtState[MAX_THREADS];          /* RtState per thread */
static bool     g_rtShim[MAX_THREADS];           /* inside a shim RT_BEGIN/RT_END window */
static uint64_t g_rtPend[MAX_THREADS];           /* acquire cycles charged at the runtime exit */
static std::atomic<uint32_t> g_rtTeam{1};        /* team size of the current OpenMP region */
static std::atomic<uint32_t> g_rtIcv{1};         /* nthreads-var (OMP_NUM_THREADS / omp_set_num_threads) */
static std::atomic<bool> g_rtGompLoaded{false};
static std::atomic<bool> g_rtExtrapWarned{false};
/* per core (cid) statistics; *Roi = snapshot at the last roi_begin */
static uint64_t g_rtCnt[MAX_THREADS][RTK_N], g_rtCyc[MAX_THREADS][RTK_N], g_rtDropI[MAX_THREADS], g_rtDropM[MAX_THREADS];
static uint64_t g_rtCntRoi[MAX_THREADS][RTK_N], g_rtCycRoi[MAX_THREADS][RTK_N], g_rtDropIRoi[MAX_THREADS], g_rtDropMRoi[MAX_THREADS];

static double rtInterp(const std::vector<std::pair<uint32_t, double>>& t, uint32_t P, bool* extrap) {
    if (P <= 1 || t.empty()) return 0.0;   /* one participant: nothing to synchronise */
    if (P <= t[0].first) return t[0].second * (double)(P - 1) / (double)(t[0].first > 1 ? t[0].first - 1 : 1);
    for (size_t i = 1; i < t.size(); i++)
        if (P <= t[i].first) {
            const double f = (double)(P - t[i - 1].first) / (double)(t[i].first - t[i - 1].first);
            return t[i - 1].second + f * (t[i].second - t[i - 1].second);
        }
    *extrap = true;
    if (t.size() < 2) return t.back().second;
    const auto& a = t[t.size() - 2]; const auto& b = t.back();
    return b.second + (double)(P - b.first) * (b.second - a.second) / (double)(b.first - a.first);
}
static uint32_t rtPeMHz() {
    return zinfo->hierarchy.nocBandwidthFreqMHz > 0 ? zinfo->hierarchy.nocBandwidthFreqMHz : zinfo->freqMHz;
}
static uint64_t rtCost(int kind, uint32_t P) {
    double c = 0.0;
    bool ex = false;
    if (g_rt.table[kind] == RTT_BARRIER) c = rtInterp(g_rt.barTab, P, &ex);
    else if (g_rt.table[kind] == RTT_REDUCTION) c = rtInterp(g_rt.redTab, P, &ex);
    else {
        double f = 1.0;
        if (g_rt.scale[kind] == RTS_LINEAR) f = (double)P;
        else if (g_rt.scale[kind] == RTS_LOG2) { f = 0.0; for (uint32_t s = 1; s < P; s <<= 1) f += 1.0; }
        c = g_rt.cyc[kind] * f;
    }
    if (ex && !g_rtExtrapWarned.exchange(true))
        info("[pim-runtime] NOTE: a %s event with P=%u participants is beyond PrIM Fig. 21's T <= 16: its cost is "
             "EXTRAPOLATED linearly in P from the last two table points (%.0f cycles)", kRtKey[kind], P, c);
    if (g_rt.timeBasis && g_rt.srcMHz > 0) c = c * (double)rtPeMHz() / g_rt.srcMHz;
    return (uint64_t)(c + 0.5);
}

/* PEs only, unless apply_to: all. A host CPU really runs its runtime. */
static inline bool rtApplies(uint32_t tid) {
    if (!g_rt.enabled || tid >= MAX_THREADS) return false;
    if (g_rt.allCores || !g_cosim_mode) return true;
    return thread_domain[tid].load() == DOMAIN_DEVICE;
}
/* Barriers and launches among participants on SEPARATE PEs are priced over the
 * device NoC. barrier_table is PrIM's barrier of tasklets that share ONE DPU
 * pipeline (Fig. 21): its growth with the participant count is serialisation on
 * one core, so it prices the participants that share one PE. Among PEs, a
 * barrier is a dissemination barrier (Hensgen, Finkel and Manber, IJPP 17(1),
 * 1988; Mellor-Crummey and Scott, ACM TOCS 9(1), 1991): ceil(log2 D) rounds; in
 * round k participant i writes a one-flit flag to participant (i + 2^k) mod D and
 * spins locally on its own flag for the one from (i - 2^k) mod D. A round costs
 * that flag's one-way NoC latency between the two PEs (the zero-load walk over
 * the built network, the cost an unsampled remote access is priced at; 0 between
 * PEs behind one network interface) and the local read that observes it (the
 * PE's local access latency); the barrier ends when the last participant has
 * seen its last flag. A launch is a binomial broadcast of the region from the
 * master: in round k each participant i < 2^k that has it writes participant
 * i + 2^k. Participants (an OpenMP team's threads, the MPI ranks) occupy the
 * device's PEs in home order: participant i on PE i mod n of the n PEs, so
 * D = min(P, n) distinct PEs; when P > n, up to ceil(P / n) participants share a
 * PE and that group's part is barrier_table(ceil(P / n)). Static topology only:
 * deterministic; the flags are priced, not injected. */
struct RtNetPe { uint32_t ep, poll, unit; };   // unit: the element's own memory unit, its node on a flat fabric
static std::vector<RtNetPe> g_rtNetPes;
static std::once_flag g_rtNetOnce;
static std::mutex g_rtNetMu;
static std::map<uint64_t, uint64_t> g_rtNetCache;   /* (launch << 32 | D) -> cycles */
static void rtNetBuild() {
    std::call_once(g_rtNetOnce, [] {
        if (!zinfo) return;
        std::vector<uint32_t> pes;
        for (uint32_t c = 0; c < zinfo->numCores; c++)
            if (zinfo->cores[c] && (dynamic_cast<ALUCore*>(zinfo->cores[c]) || (c < g_cacheDevice.size() && g_cacheDevice[c]))) pes.push_back(c);   // (1.12.287): cache-based device elements
        /* a device run of in-order / out-of-order PEs: every core is a PE of the placement */
        if (pes.empty() && !g_cosim_mode && zinfo->hierarchy.peMemMapSize > 0 && zinfo->hierarchy.placementLevel < 7)
            for (uint32_t c = 0; c < zinfo->numCores; c++) if (zinfo->cores[c]) pes.push_back(c);
        const uint32_t ppm = std::max(zinfo->hierarchy.pesPerMC, 1u);
        for (uint32_t i = 0; i < pes.size(); i++) {
            PEMemoryInterface* mi = zinfo->cores[pes[i]]->firstTouchMI(); const PEMemoryInterface* const home = mpiHomeMi(pes[i]);
            g_rtNetPes.push_back({ mi ? mi->replayMi() : i / ppm, mi ? mi->localLatency() : zinfo->hierarchy.localLatency, home ? home->homeUnit() : i });
        }
    });
}
static uint32_t rtNetOneWay(const RtNetPe& p, const RtNetPe& q) {
    const uint32_t a = p.ep, b = q.ep;
    if (a == b) return 0;   /* two PEs behind one network interface: no NoC traversal */
    /* elements at mats: the network is the flat fabric, one router per memory unit, and the flag takes its way there */
    if (const GarnetNetwork* gn = zinfo->garnetNetwork)
        if (gn->isFlatTopology() && zinfo->hierarchy.connectionMode == 0 && zinfo->hierarchy.placementLevel == 0 && !zinfo->hierarchy.indieFabric &&
            (gn->isCycleAccurate() || !g_mpi_thread_mode) && gn->getNumNodes())   // as its accesses: message passing on the analytical network stays on the tree
            return gn->flatIdle(p.unit % gn->getNumNodes(), q.unit % gn->getNumNodes(), true);
    uint32_t pl[8] = {0}; uint64_t c = 0;
    if (PEMemoryInterface::treeWalk((int)a, (int)b, pl, nullptr, &c)) return (uint32_t)c;
    return zinfo->hierarchy.nocAvgOneWayLatency;   /* no tree below the element (HOST_MC placement) */
}
/* (1.12.234): the tree walk of an MPI message between PE ranks on the analytical network: the same
 * network interfaces and walk as the runtime's PE-to-PE costs above. GarnetNetwork prices the
 * message's packets at the levels it crosses (false = no tree: priced as before). */
static bool msgTierWalk(uint32_t srcPe, uint32_t dstPe, uint32_t perLevel[8], uint32_t perLevelLink[8],
                        uint32_t* links, uint32_t* tsvDies, bool* stackLayout, uint32_t* gridEdges, int* gridLevel) {
    rtNetBuild();
    const uint32_t n = (uint32_t)g_rtNetPes.size();
    if (!n) return false;
    const uint32_t a = g_rtNetPes[srcPe % n].ep, b = g_rtNetPes[dstPe % n].ep;
    for (int l = 0; l < 8; l++) { perLevel[l] = 0; perLevelLink[l] = 0; }
    *links = 0; *tsvDies = 0; *gridEdges = 0; *stackLayout = false;
    *gridLevel = (int)zinfo->hierarchy.placementLevel;
    if (a == b) return true;   /* two PEs behind one network interface: no NoC traversal */
    uint64_t c = 0;
    if (!PEMemoryInterface::treeWalk((int)a, (int)b, perLevel, links, &c, tsvDies, gridEdges, perLevelLink)) return false;
    *stackLayout = zinfo->hierarchy.stackChannelsPerDie > 0;
    return true;
}
/* The NoC part of a barrier (launch = false) or a launch (true) among P participants, in PE
 * cycles; *T = the most participants on one PE. False when the run has no PEs to place them on. */
static bool rtNetCost(bool launch, uint32_t P, uint64_t* cyc, uint32_t* T) {
    rtNetBuild();
    const uint32_t n = (uint32_t)g_rtNetPes.size();
    *cyc = 0; *T = 1;
    if (!n) return false;
    if (P < 2) return true;
    const uint32_t D = std::min(P, n);
    *T = (P + n - 1) / n;
    const uint64_t key = ((uint64_t)launch << 32) | D;
    {
        std::lock_guard<std::mutex> g(g_rtNetMu);
        auto it = g_rtNetCache.find(key);
        if (it != g_rtNetCache.end()) { *cyc = it->second; return true; }
    }
    std::vector<uint64_t> t(D, 0), nt(D, 0);
    if (!launch) {
        for (uint32_t s = 1; s < D; s <<= 1) {
            for (uint32_t i = 0; i < D; i++) {
                const uint32_t j = (i + D - s) % D;
                nt[i] = std::max(t[i], t[j] + rtNetOneWay(g_rtNetPes[j], g_rtNetPes[i])) + g_rtNetPes[i].poll;
            }
            t.swap(nt);
        }
    } else {
        for (uint32_t s = 1; s < D; s <<= 1)
            for (uint32_t i = 0; i < s && i + s < D; i++)
                t[i + s] = t[i] + rtNetOneWay(g_rtNetPes[i], g_rtNetPes[i + s]) + g_rtNetPes[i + s].poll;
    }
    uint64_t m = 0;
    for (uint64_t v : t) m = std::max(m, v);
    {
        std::lock_guard<std::mutex> g(g_rtNetMu);
        g_rtNetCache[key] = m;
    }
    *cyc = m;
    return true;
}
/* A thread on a device PE (a device run: every core; co-sim: the device domain). */
static inline bool rtOnPe(uint32_t tid) {
    return tid < MAX_THREADS && (!g_cosim_mode || thread_domain[tid].load() == DOMAIN_DEVICE);
}
/* A barrier or launch on a PE (the table default): barrier_table for the participants sharing one PE plus the
 * NoC part among the PEs. An MPI barrier's NoC part is charged by the MPI BARRIER op (handleMpiMagicOp). */
static uint64_t rtCostAt(uint32_t tid, int kind, uint32_t P) {
    if (g_rt.table[kind] != RTT_BARRIER || P < 2 || !rtOnPe(tid)) return rtCost(kind, P);
    uint64_t net = 0; uint32_t T = 1;
    if (!rtNetCost(kind == RTK_OMP_LAUNCH, P, &net, &T)) return rtCost(kind, P);
    const uint64_t local = rtCost(kind, T);   /* T = 1: 0 */
    return (kind == RTK_MPI_BARRIER) ? local : local + net;
}
/* The thread must be on its core to be charged: a dropped block does not go
 * through JoinBbl, so join here (the wake sync is applied by Join). */
static inline bool rtEnsureAttached(uint32_t tid) {
    if (fPtrs[tid].type == FPTR_JOIN) Join(tid);
    return cores[tid] != nullptr && cids[tid] < zinfo->numCores && cids[tid] < MAX_THREADS;
}
static void rtCharge(uint32_t tid, int kind, uint32_t P, bool deferred) {
    const uint64_t c = rtCostAt(tid, kind, P);
    if (!rtEnsureAttached(tid)) { g_rtPend[tid] += c; return; }
    const uint32_t cid = cids[tid];
    g_rtCnt[cid][kind]++;
    if (deferred) { g_rtPend[tid] += c; return; }
    g_rtCyc[cid][kind] += c;
    if (c) cores[tid]->addDelay((uint32_t)std::min<uint64_t>(c, 0xFFFFFFFFull));
}
static void rtApplyPending(uint32_t tid) {
    if (!g_rtPend[tid] || !rtEnsureAttached(tid)) return;
    const uint64_t c = g_rtPend[tid];
    g_rtPend[tid] = 0;
    g_rtCyc[cids[tid]][RTK_OMP_ACQUIRE] += c;
    cores[tid]->addDelay((uint32_t)std::min<uint64_t>(c, 0xFFFFFFFFull));
}

/* ---- libgomp recognition ---- */
struct RtMap { uint64_t lo, hi; uint8_t region; };
static std::vector<RtMap> g_rtMaps;
static std::unordered_map<uint64_t, uint16_t> g_rtSyms;        /* entry address -> kind | arg << 8 */
static std::unordered_map<uint64_t, std::string> g_rtSymName;
static std::string g_rtExe;
static std::mutex g_rtMu;
static uint32_t g_rtReloads = 0;

static uint16_t rtKindForName(const char* n) {
    auto in = [n](std::initializer_list<const char*> l) { for (const char* s : l) if (!strcmp(n, s)) return true; return false; };
    if (!strcmp(n, "GOMP_parallel_end")) return RTK_OMP_BARRIER;
    if (!strncmp(n, "GOMP_parallel", 13)) return RTK_OMP_LAUNCH | (RT_ARG_TEAM_RDX << 8);   /* (fn, data, num_threads, ...) */
    if (in({"GOMP_barrier", "GOMP_barrier_cancel", "GOMP_loop_end", "GOMP_loop_end_cancel",
            "GOMP_sections_end", "GOMP_sections_end_cancel"})) return RTK_OMP_BARRIER;
    if (in({"GOMP_critical_start", "GOMP_critical_name_start", "GOMP_atomic_start", "GOMP_ordered_start",
            "GOMP_doacross_wait", "GOMP_doacross_ull_wait", "omp_set_lock", "omp_set_nest_lock", "omp_test_lock",
            "omp_test_nest_lock", "omp_set_lock_", "omp_set_nest_lock_", "omp_test_lock_", "omp_test_nest_lock_"}))
        return RTK_OMP_ACQUIRE;
    if (in({"GOMP_critical_end", "GOMP_critical_name_end", "GOMP_atomic_end", "GOMP_ordered_end",
            "GOMP_doacross_post", "GOMP_doacross_ull_post", "omp_unset_lock", "omp_unset_nest_lock",
            "omp_unset_lock_", "omp_unset_nest_lock_"})) return RTK_OMP_RELEASE;
    if (in({"GOMP_taskgroup_reduction_register", "GOMP_taskgroup_reduction_unregister",
            "GOMP_task_reduction_remap", "GOMP_workshare_task_reduction_unregister"})) return RTK_OMP_REDUCTION;
    if (!strncmp(n, "GOMP_loop_", 10) ||
        in({"GOMP_sections_start", "GOMP_sections2_start", "GOMP_sections_next", "GOMP_sections_end_nowait",
            "GOMP_single_start", "GOMP_single_copy_start", "GOMP_single_copy_end"})) return RTK_OMP_DISPATCH;
    if (!strcmp(n, "omp_set_num_threads")) return RTK_OMP_QUERY | (RT_ARG_ICV_RDI << 8);
    if (!strncmp(n, "omp_", 4)) return RTK_OMP_QUERY;
    return RT_SYM_UNMAPPED;   /* GOMP_task*, GOMP_target*, GOMP_teams*, GOMP_cancel*, GOACC_*, ... */
}

/* libgomp's exported functions, from the .dynsym of the mapped file. */
static void rtLoadGompSyms(const std::string& path, uint64_t bias) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) panic("[pim-runtime] cannot read %s to find libgomp's entry points", path.c_str());
    std::vector<uint8_t> d;
    uint8_t buf[65536]; size_t r;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + r);
    fclose(f);
    if (d.size() < sizeof(Elf64_Ehdr) || memcmp(d.data(), ELFMAG, SELFMAG) || d[EI_CLASS] != ELFCLASS64)
        panic("[pim-runtime] %s is not a 64-bit ELF file", path.c_str());
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)d.data();
    if (eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > d.size())
        panic("[pim-runtime] %s: section headers out of range", path.c_str());
    const Elf64_Shdr* sh = (const Elf64_Shdr*)(d.data() + eh->e_shoff);
    uint32_t n = 0;
    for (uint32_t i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_DYNSYM || sh[i].sh_link >= eh->e_shnum) continue;
        const Elf64_Shdr& st = sh[sh[i].sh_link];
        const Elf64_Sym* sy = (const Elf64_Sym*)(d.data() + sh[i].sh_offset);
        const uint64_t ns = sh[i].sh_size / sizeof(Elf64_Sym);
        for (uint64_t k = 0; k < ns; k++) {
            const int ty = ELF64_ST_TYPE(sy[k].st_info);
            if ((ty != STT_FUNC && ty != STT_GNU_IFUNC) || sy[k].st_shndx == SHN_UNDEF || !sy[k].st_value) continue;
            if (sy[k].st_name >= st.sh_size) continue;
            const char* nm = (const char*)(d.data() + st.sh_offset + sy[k].st_name);
            const uint64_t a = bias + sy[k].st_value;
            const uint16_t kd = rtKindForName(nm);
            auto it = g_rtSyms.find(a);
            if (it == g_rtSyms.end() || (it->second & 0xff) == RT_SYM_UNMAPPED) { g_rtSyms[a] = kd; g_rtSymName[a] = nm; }
            n++;
        }
    }
    info("[pim-runtime] libgomp recognised: %s at bias 0x%lx, %u exported functions mapped to PIM runtime events",
         path.c_str(), (unsigned long)bias, n);
}

static std::string rtRealpath(const std::string& p) {
    char b[4096];
    return realpath(p.c_str(), b) ? std::string(b) : p;
}
/* The workload binary: the argument after "--" on QEMU's command line (src/main.cpp launches qemu ... -- binary). */
static void rtFindExe() {
    FILE* f = fopen("/proc/self/cmdline", "rb");
    if (!f) return;
    std::string all; char buf[4096]; size_t r;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) all.append(buf, r);
    fclose(f);
    std::vector<std::string> av;
    for (size_t p = 0; p < all.size(); ) { size_t e = all.find('\0', p); if (e == std::string::npos) e = all.size(); av.push_back(all.substr(p, e - p)); p = e + 1; }
    for (size_t i = 0; i + 1 < av.size(); i++) if (av[i] == "--") { g_rtExe = rtRealpath(av[i + 1]); return; }
}
/* Caller holds g_rtMu. QEMU linux-user maps the guest's segments without host
 * PROT_EXEC (it translates guest code, it never runs it), so the guest's text
 * is an r--p mapping; mappings are classified by range regardless of their
 * permissions (a translated block's address can only lie in a guest mapping).
 * The simulator's own process may map a libgomp too (r-xp, a host library):
 * every libgomp instance's symbols are loaded, keyed by its own load bias, so
 * the guest's is covered whichever it is. */
static std::vector<uint64_t> g_rtGompBiases;
static void rtReloadMaps() {
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return;
    std::vector<RtMap> m;
    char line[1024];
    std::vector<std::pair<std::string, uint64_t>> gomps;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo = 0, hi = 0, off = 0; char perm[8] = {0}; int pos = 0;
        if (sscanf(line, "%lx-%lx %7s %lx %*s %*s%n", &lo, &hi, perm, &off, &pos) < 4) continue;
        const char* p = line + pos; while (*p == ' ' || *p == '\t') p++;
        std::string path(p); while (!path.empty() && (path.back() == '\n' || path.back() == ' ')) path.pop_back();
        if (getenv("PIMID_RT_DEBUG")) info("[pim-runtime] debug map %s", line);
        if (path.empty() || path[0] != '/') continue;   /* anonymous, [heap], [stack], [vdso]: OTHER */
        const size_t sl = path.rfind('/');
        const bool isGomp = path.compare(sl + 1, 7, "libgomp") == 0;
        if (isGomp) {
            bool seen = false;
            for (auto& g : gomps) if (g.second == lo - off) seen = true;
            if (!seen) gomps.push_back({path, lo - off});
        }
        m.push_back({lo, hi, (uint8_t)(isGomp ? RTR_GOMP : (path == g_rtExe ? RTR_USER : RTR_OTHER))});
    }
    fclose(f);
    g_rtMaps.swap(m);
    for (auto& g : gomps) {
        bool loaded = false;
        for (uint64_t b : g_rtGompBiases) if (b == g.second) loaded = true;
        if (loaded) continue;
        g_rtGompBiases.push_back(g.second);
        rtLoadGompSyms(g.first, g.second);
    }
}
/* Translation time: the region of a block and, at a libgomp entry point, its event. */
static void rtClassifyTb(uint64_t va, uint8_t* region, uint16_t* sym) {
    *region = RTR_OTHER; *sym = 0;
    if (getenv("PIMID_RT_DEBUG")) { static std::atomic<int> nd{0}; if (nd.fetch_add(1) < 50) info("[pim-runtime] debug tb 0x%lx", (unsigned long)va); }
    std::lock_guard<std::mutex> g(g_rtMu);
    for (int pass = 0; pass < 2; pass++) {
        for (const RtMap& m : g_rtMaps)
            if (va >= m.lo && va < m.hi) {
                *region = m.region;
                if (m.region == RTR_GOMP && !g_rtGompLoaded.exchange(true)) {   /* the guest's libgomp runs */
                    if (g_rtExe.empty())
                        panic("[pim-runtime] the guest runs libgomp but the workload binary could not be identified from "
                              "QEMU's command line: the runtime cannot be told from the kernel. Set simulation.pim_runtime.enabled: false");
                    {   /* (1.12.186): the workload's address ranges, adjacent mappings merged. Whether the host kernel
                         * keeps the binary's adjacent mappings apart or merges them follows the file system the
                         * binary is on (one range on some, two on others), so the line printed the host's layout;
                         * the classification uses the union either way. */
                        std::vector<std::pair<uint64_t, uint64_t>> u;
                        for (const RtMap& x : g_rtMaps)
                            if (x.region == RTR_USER) {
                                if (!u.empty() && x.lo <= u.back().second) { if (x.hi > u.back().second) u.back().second = x.hi; }
                                else u.push_back({x.lo, x.hi});
                            }
                        for (const auto& r : u)
                            info("[pim-runtime] workload (kernel) mapping [0x%lx, 0x%lx)", (unsigned long)r.first, (unsigned long)r.second);
                    }
                    info("[pim-runtime] guest libgomp code at 0x%lx: OpenMP runtime events are recognised", (unsigned long)va);
                }
                if (m.region == RTR_GOMP) {
                    auto it = g_rtSyms.find(va);
                    if (it != g_rtSyms.end()) *sym = (uint16_t)(it->second | 0x8000);   /* bit 15: an entry point */
                }
                return;
            }
        if (pass == 0 && g_rtReloads < 100000) { g_rtReloads++; rtReloadMaps(); }
    }
}
static uint8_t rtRegionOf(uint64_t a) {
    std::lock_guard<std::mutex> g(g_rtMu);
    for (const RtMap& m : g_rtMaps) if (a >= m.lo && a < m.hi) return m.region;
    return RTR_OTHER;
}
static void rtOmpEntry(uint32_t tid, uint16_t sym, uint64_t va) {
    const int kind = sym & 0xff;
    const uint8_t arg = (uint8_t)((sym >> 8) & 0x7f);
    if (kind == RT_SYM_UNMAPPED) {
        std::string nm;
        { std::lock_guard<std::mutex> g(g_rtMu); auto it = g_rtSymName.find(va); if (it != g_rtSymName.end()) nm = it->second; }
        panic("[pim-runtime] FATAL: the workload calls libgomp's %s on a PE; it has no PIM runtime primitive (tasks, "
              "target, teams and cancellation are not modelled). Run with simulation.pim_runtime.enabled: false.",
              nm.empty() ? "<unnamed>" : nm.c_str());
    }
    uint64_t v = 0;
    if (arg == RT_ARG_TEAM_RDX) {
        /* (1.14.14) the team size is the third C argument of GOMP_parallel, not the marker's second argument: %rdx on
         * x86-64, a2 on RISC-V (t1 is a scratch register of the hook there). The parameter is an unsigned int, so
         * only the low 32 bits are the team size on either ISA. */
        resolveRcxHandle();
        const peisa::RegMap& rm = peisa::regMap(g_peIsa);
        uint64_t nt = 0;
        if (!rm.arg2[0] || !readGuestReg(carg2_handle.load(std::memory_order_acquire), &nt)) nt = 0;
        const uint32_t P = (uint32_t)(nt ? nt : g_rtIcv.load());
        g_rtTeam.store(P ? P : 1);
    } else if (arg == RT_ARG_ICV_RDI) {
        resolveRcxHandle();
        if (readGuestReg(rdi_handle.load(std::memory_order_acquire), &v) && (int32_t)v > 0) g_rtIcv.store((uint32_t)v);
    }
    const uint32_t P = (kind == RTK_OMP_LAUNCH || kind == RTK_OMP_BARRIER || kind == RTK_OMP_REDUCTION) ? g_rtTeam.load() : 1;
    rtCharge(tid, kind, P, kind == RTK_OMP_ACQUIRE);
    /* A TAIL call from a region body (GOMP_critical_end, omp_unset_lock or
     * GOMP_barrier as the body's last statement, compiled to a jmp) returns
     * straight into libgomp: the body ends with this call, so its implicit
     * barrier is charged here (the return address is in libgomp: at the stack
     * pointer on x86-64, in ra on RISC-V). */
    uint64_t sp = 0, ret = 0;
    bool haveRet = false;
    resolveRcxHandle();
    if (peIsX86()) {
        if (readGuestReg(rsp_handle.load(std::memory_order_acquire), &sp) && sp) {
            ret = *(const uint64_t*)(uintptr_t)sp;   /* guest_base 0: guest memory is host memory */
            haveRet = true;
        }
    } else {   /* (1.14.14) RISC-V returns through x1, not through a word at the stack pointer */
        const peisa::RegMap& rm = peisa::regMap(g_peIsa);
        haveRet = rm.ra[0] && readGuestReg(ra_handle.load(std::memory_order_acquire), &ret);
    }
    if (haveRet && rtRegionOf(ret) == RTR_GOMP) rtCharge(tid, RTK_OMP_BARRIER, g_rtTeam.load(), false);
}
/* Per executed block: the runtime state machine. Returns true when the block
 * is runtime code to be dropped (not fed to the core). */
static bool rtOnTb(uint32_t tid, uint8_t region, uint16_t sym, uint64_t va) {
    const bool app = rtApplies(tid);
    const uint8_t st = g_rtState[tid];
    if (region == RTR_GOMP) {
        if (st != RTS_RUNTIME) {
            if (app && st == RTS_KERNEL) {
                if (sym & 0x8000) rtOmpEntry(tid, (uint16_t)(sym & 0x7fff), va);
                else rtCharge(tid, RTK_OMP_BARRIER, g_rtTeam.load(), false);   /* a region body returned: implicit barrier */
            }
            g_rtState[tid] = RTS_RUNTIME;   /* from UNSET: a new thread starting in the runtime, no event */
        }
    } else if (region == RTR_USER) {
        g_rtState[tid] = RTS_KERNEL;
    }
    const uint8_t now = g_rtState[tid];
    const bool drop = app && (g_rtShim[tid] || now == RTS_RUNTIME ||
                              (now == RTS_UNSET && tid != 0 && g_rtGompLoaded.load(std::memory_order_relaxed)));
    /* leaving the runtime: a deferred acquire is charged after the
     * acquisition (Join has applied the wake sync to the releaser first) */
    if (!drop && g_rtPend[tid]) rtApplyPending(tid);
    return drop;
}
static inline bool rtDropNow(uint32_t tid) {
    if (!g_rt.enabled || !rtApplies(tid)) return false;
    const uint8_t s = g_rtState[tid];
    return g_rtShim[tid] || s == RTS_RUNTIME || (s == RTS_UNSET && tid != 0 && g_rtGompLoaded.load(std::memory_order_relaxed));
}
/* (1.14.15) the PIMID_DEBUG_CHECKS aarch64 histogram counts an instruction
 * execution only when the block was fed to the core (runtime code dropped by
 * rtOnTb is charged, not simulated) and only while the run records. */
static void a64diagExecCb(unsigned int vcpu_index, void* userdata) {
    if (!in_roi.load(std::memory_order_relaxed)) return;
    const uint32_t tid = getOrAssignTid(vcpu_index);
    if (g_rt.enabled && rtDropNow(tid)) return;
    a64dec::diag::exec(static_cast<a64dec::diag::Rec*>(userdata));
}
static void rtRoiSnapshot() {
    memcpy(g_rtCntRoi, g_rtCnt, sizeof g_rtCnt); memcpy(g_rtCycRoi, g_rtCyc, sizeof g_rtCyc);
    memcpy(g_rtDropIRoi, g_rtDropI, sizeof g_rtDropI); memcpy(g_rtDropMRoi, g_rtDropM, sizeof g_rtDropM);
}
static void rtPrintStats() {
    if (!g_rt.enabled || !zinfo) return;
    uint64_t tc[RTK_N] = {0}, ty[RTK_N] = {0}, tI = 0, tM = 0;
    for (uint32_t c = 0; c < zinfo->numCores && c < MAX_THREADS; c++) {
        std::string s; uint64_t cy = 0, ev = 0;
        for (int k = 0; k < RTK_N; k++) {
            const uint64_t n = g_rtCnt[c][k] - g_rtCntRoi[c][k], y = g_rtCyc[c][k] - g_rtCycRoi[c][k];
            tc[k] += n; ty[k] += y; cy += y; ev += n;
            if (n) { char b[96]; snprintf(b, sizeof b, " %s=%lu/%lu", kRtKey[k], (unsigned long)n, (unsigned long)y); s += b; }
        }
        const uint64_t dI = g_rtDropI[c] - g_rtDropIRoi[c], dM = g_rtDropM[c] - g_rtDropMRoi[c];
        tI += dI; tM += dM;
        if (ev || dI || dM)
            info("[pim-runtime] ROI core %u: events (count/cycles):%s | primitive cycles charged %lu | runtime code not executed on the PE: %lu instrs, %lu memory accesses",
                 c, s.empty() ? " none" : s.c_str(), (unsigned long)cy, (unsigned long)dI, (unsigned long)dM);
    }
    std::string s; uint64_t E = 0, Y = 0;
    for (int k = 0; k < RTK_N; k++) {
        E += tc[k]; Y += ty[k];
        if (tc[k]) { char b[96]; snprintf(b, sizeof b, " %s=%lu/%lu", kRtKey[k], (unsigned long)tc[k], (unsigned long)ty[k]); s += b; }
    }
    info("[pim-runtime] ROI total: events=%lu charged=%lu cycles removedInstrs=%lu removedMemAccesses=%lu |%s [1.12.18; locks and handshakes: DPU-style atomics across the device's PEs; barriers and launches among PEs: over the NoC]",
         (unsigned long)E, (unsigned long)Y, (unsigned long)tI, (unsigned long)tM, s.empty() ? " no events" : s.c_str());
}
static std::vector<std::pair<uint32_t, double>> rtParseTable(const std::string& v, const char* key) {
    std::vector<std::pair<uint32_t, double>> t;
    size_t p = 0;
    while (p < v.size()) {
        size_t e = v.find(',', p); if (e == std::string::npos) e = v.size();
        const std::string it = v.substr(p, e - p);
        const size_t c = it.find(':');
        if (c == std::string::npos) panic("[pim-runtime] %s: entry '%s' is not P:cycles", key, it.c_str());
        t.push_back({(uint32_t)strtoul(it.substr(0, c).c_str(), nullptr, 10), strtod(it.substr(c + 1).c_str(), nullptr)});
        p = e + 1;
    }
    std::sort(t.begin(), t.end());
    if (t.empty() || t[0].first < 2) panic("[pim-runtime] %s needs participant counts >= 2", key);
    return t;
}
/* PIMID_PIM_RUNTIME (src/main.cpp, simulation.pim_runtime): "key=value;..."; only the keys the user set. */
static void rtInit() {
    const char* e = getenv("PIMID_PIM_RUNTIME");
    const std::string env = e ? e : "";
    size_t p = 0;
    while (p < env.size()) {
        size_t q = env.find(';', p); if (q == std::string::npos) q = env.size();
        const std::string kv = env.substr(p, q - p); p = q + 1;
        const size_t eq = kv.find('='); if (eq == std::string::npos) continue;
        const std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
        if (k == "enabled") g_rt.enabled = (v == "1");
        else if (k == "apply_to") g_rt.allCores = (v == "all");
        else if (k == "cycle_basis") g_rt.timeBasis = (v == "time");
        else if (k == "source_clock_mhz") g_rt.srcMHz = strtod(v.c_str(), nullptr);
        else if (k == "barrier_table") g_rt.barTab = rtParseTable(v, "barrier_table");
        else if (k == "reduction_table") g_rt.redTab = rtParseTable(v, "reduction_table");
        else {
            bool hit = false;
            for (int i = 0; i < RTK_N && !hit; i++) {
                if (k == std::string(kRtKey[i]) + "_cycles") { g_rt.cyc[i] = strtod(v.c_str(), nullptr); g_rt.table[i] = RTT_NONE; hit = true; }
                else if (k == std::string(kRtKey[i]) + "_scaling") {
                    g_rt.scale[i] = (v == "linear") ? RTS_LINEAR : (v == "log2") ? RTS_LOG2 : RTS_CONSTANT; hit = true;
                }
            }
            if (!hit) panic("[pim-runtime] unknown PIMID_PIM_RUNTIME key '%s'", k.c_str());
        }
    }
    {
        const char* nt = getenv("OMP_NUM_THREADS");
        const uint32_t v = nt ? (uint32_t)atoi(nt) : 0;
        g_rtIcv.store(v ? v : (zinfo ? zinfo->numCores : 1));
    }
    {
        uint64_t b = 0, l = 0; uint32_t t = 1;
        rtNetBuild();
        const uint32_t n = (uint32_t)g_rtNetPes.size();
        if (n > 1 && rtNetCost(false, n, &b, &t) && rtNetCost(true, n, &l, &t)) {
            uint32_t r = 0, owLo = UINT32_MAX, owHi = 0, pLo = UINT32_MAX, pHi = 0;
            for (uint32_t s = 1; s < n; s <<= 1) {
                r++;
                for (uint32_t i = 0; i < n; i++) {
                    const uint32_t ow = rtNetOneWay(g_rtNetPes[(i + n - s) % n], g_rtNetPes[i]);
                    owLo = std::min(owLo, ow); owHi = std::max(owHi, ow);
                }
            }
            for (const RtNetPe& q : g_rtNetPes) { pLo = std::min(pLo, q.poll); pHi = std::max(pHi, q.poll); }
            info("[pim-runtime] barrier among PEs: dissemination barrier over the NoC (Hensgen, Finkel and Manber 1988; "
                 "Mellor-Crummey and Scott 1991); launch: binomial broadcast. All %u PEs: barrier %lu, launch %lu PE cycles "
                 "(%u rounds; a round: a one-way flag of %u-%u and a local poll of %u-%u PE cycles)",
                 n, (unsigned long)b, (unsigned long)l, r, owLo, owHi, pLo, pHi);
        }
    }
    if (!g_rt.enabled) { info("[pim-runtime] disabled (simulation.pim_runtime.enabled: false): runtime code is executed and priced like kernel code"); return; }
    rtFindExe();
    std::string s;
    for (int i = 0; i < RTK_N; i++) {
        char b[128];
        if (i == RTK_MPI_P2P || i == RTK_MPI_COLL_STEP) continue;   // (1.13.2): removed with the one-copy transport
        if (g_rt.table[i] == RTT_BARRIER) snprintf(b, sizeof b, " %s=barrier_table(P)", kRtKey[i]);
        else if (g_rt.table[i] == RTT_REDUCTION) snprintf(b, sizeof b, " %s=reduction_table(P)", kRtKey[i]);
        else snprintf(b, sizeof b, " %s=%g%s", kRtKey[i], g_rt.cyc[i],
                      g_rt.scale[i] == RTS_LINEAR ? "*P" : g_rt.scale[i] == RTS_LOG2 ? "*ceil(log2 P)" : "");
        s += b;
    }
    std::string bt, rt;
    for (auto& x : g_rt.barTab) { char b[48]; snprintf(b, sizeof b, " %u:%g", x.first, x.second); bt += b; }
    for (auto& x : g_rt.redTab) { char b[48]; snprintf(b, sizeof b, " %u:%g", x.first, x.second); rt += b; }
    info("[pim-runtime] enabled (apply_to=%s): runtime code is not executed on the PE; each runtime event is charged its PIM primitive. "
         "Locks and handshakes assume DPU-style atomics across the device's PEs (UPMEM measured primitives); barriers and launches "
         "among PEs are a dissemination barrier and a binomial broadcast over the NoC, barrier_table only among participants on one PE.",
         g_rt.allCores ? "all" : "pe");
    info("[pim-runtime] costs (cycles):%s; barrier_table{%s } (%sfrom PrIM Fig. 21), reduction_table{%s } (PrIM Fig. 21 HANDS); "
         "cycle_basis=%s (%s)", s.c_str(), bt.c_str(), pimid::provLabel("DERIVED "), rt.c_str(), g_rt.timeBasis ? "time" : "pe_cycles",
         g_rt.timeBasis ? "published DPU cycles at source_clock_mhz converted through time to the PE clock"
                        : "published UPMEM DPU pipeline cycles used as PE cycles");
    info("[pim-runtime] workload binary for the runtime/kernel split: %s", g_rtExe.empty() ? "<not found>" : g_rtExe.c_str());
}
/* Shim ops (src/parallel_abstraction/pimid_mpi.cpp). */
#define ZSIM_MAGIC_OP_RT_BEGIN  2064   /* 1.12.18: runtime bookkeeping follows: not executed on the PE */
#define ZSIM_MAGIC_OP_RT_END    2065
#define ZSIM_MAGIC_OP_RT_EVENT  2066   /* %rdx = kind | participants << 32: charge one primitive */
#define ZSIM_MAGIC_OP_RT_QUERY  2067   /* %rdx -> uint64: 1 if the PIM runtime applies to this thread */
static inline bool isRtMagicOp(uint64_t op) { return op >= ZSIM_MAGIC_OP_RT_BEGIN && op <= ZSIM_MAGIC_OP_RT_QUERY; }
static void handleRtMagicOp(uint64_t op, uint32_t tid) {
    if (tid >= MAX_THREADS || !zinfo) return;
    uint64_t a = 0;
    if (op == ZSIM_MAGIC_OP_RT_QUERY) {
        g_rtOn[tid] = rtApplies(tid);   // (1.12.199): see g_rankRoiStart
        if (readRdx(&a) && a) *(volatile uint64_t*)a = g_rtOn[tid] ? 1 : 0;
        return;
    }
    if (!g_rt.enabled) return;
    if (pimidPostRoiFree()) return;   // 1.12.18 (2026-10-24): no runtime charges after the ROI (see handleMpiMagicOp)
    if (op == ZSIM_MAGIC_OP_RT_BEGIN) { rankRoiFallback(tid); g_rtShim[tid] = true; return; }   // (1.12.199): rankRoiFallback
    if (op == ZSIM_MAGIC_OP_RT_END)   { g_rtShim[tid] = false; return; }
    if (!readRdx(&a) || !rtApplies(tid)) return;
    const int kind = (int)(a & 0xffffffffu);
    if (kind < RTK_MPI_P2P || kind > RTK_MPI_BARRIER) panic("[pim-runtime] RT_EVENT kind %d is not an MPI event", kind);
    rtCharge(tid, kind, (uint32_t)(a >> 32), false);
    if (kind == RTK_MPI_BARRIER && g_rankRoiStart[tid] == 1) rankRoiAtExit(tid);   // (1.12.199): the entry barrier's primitive (g_rankRoiStart)
}
/* ==== end 1.12.18 PIM runtime primitives ==== */

/* ---- QEMU Callbacks ---- */

/**
 * Memory access callback -- dispatches to ZSim's load/store function pointers.
 */
/* PIMID 1.12.16: QEMU 10 and later run a REP string instruction for up to 65535 iterations inside
 * one block execution. ZSim ends a phase only at a block boundary, so a long memset or memcpy then
 * piled its timing events into one phase and overflowed the 256 MB global heap. PIMID builds QEMU
 * with external/qemu-patches/0001-i386-one-rep-iteration-per-block-with-plugins.patch, under which
 * every iteration is its own block execution (as in QEMU 9.2): at most two memory accesses (MOVS,
 * CMPS) between block callbacks. More than that means the patch is missing, and the run stops. */
static int rep_string_tag;
static int flush_tag_clflush;
static int flush_tag_clflushopt;
static int flush_tag_clwb;
static inline uint8_t flushTagKind(void* userdata) {
    if (userdata == &flush_tag_clflush) return isaprofile::FK_CLFLUSH;
    if (userdata == &flush_tag_clflushopt) return isaprofile::FK_CLFLUSHOPT;
    if (userdata == &flush_tag_clwb) return isaprofile::FK_CLWB;
    return 0;
}
/* (1.14.27) a streaming store (system.hosts[].nt_stores: model), by the bytes the instruction writes: 4, 8, 16, 32 */
static int nt_store_tag[4];
static inline uint32_t ntTagLog2(void* userdata) {
    const uintptr_t u = (uintptr_t)userdata, t = (uintptr_t)&nt_store_tag[0];
    return (u >= t && u < t + sizeof(nt_store_tag)) ? (uint32_t)((u - t) / sizeof(int)) + 2 : 0;
}
static uint32_t rep_mem_since_bbl[MAX_VCPU_SLOTS];
/* (1.12.279): A REP STRING INSTRUCTION IS PRICED AS A BLOCK COPY, ONE ACCESS PER LINE.
 * Under patch 0001 every iteration is its own block execution, so a REP MOVS/STOS/LODS/SCAS/CMPS reaches the core
 * models one element (1 to 8 bytes) at a time. Each access was priced on its own: a byte-wise REP MOVSB, which
 * glibc's memcpy and memmove use above their rep_movsb_threshold (2112 B on a processor reporting FSRM) and memset
 * above rep_stosb_threshold, paid a load and a store per byte -- on a processing element without a cache, a priced
 * memory access each (about 18 cycles per byte against about 1 for the vector copy below the threshold), and as
 * many requests in the DRAM replay. A processor runs the string operation as a block copy, a line at a time. Within
 * one REP instruction (its iterations share the block address of the instruction), an access to the line its
 * previous access of the same kind (load or store) touched is now not priced again: the first access to each line
 * is. The iterations still execute and retire as instructions. Counted: g_repLinePriced / g_repLineHeld, split at the
 * region of interest in the report ((1.12.289): repRoiMark). The pricing applies to every recorded access, before the
 * region of interest as well. */
static uint64_t g_repTb[MAX_VCPU_SLOTS];          // the block address whose REP lines are held below (0 = none)
static uint64_t g_repLine[MAX_VCPU_SLOTS][2];     // the line + 1 of the last priced REP load [0] / store [1], 0 = none
static bool isRepString(const uint8_t* b, size_t n) {
    bool rep = false;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = b[i];
        if (c == 0xf2 || c == 0xf3) { rep = true; continue; }
        if (c == 0x66 || c == 0x67 || c == 0x26 || c == 0x2e || c == 0x36 || c == 0x3e ||
            c == 0x64 || c == 0x65 || (c >= 0x40 && c <= 0x4f)) continue;
        return rep && c >= 0xa4 && c <= 0xaf && c != 0xa8 && c != 0xa9;
    }
    return false;
}

/* (1.12.165): system.page_placement: standalone. Before the ROI baseline, every guest access of an offloading
 * co-simulation claims its page for the element the accessing thread will run on (its home: vcpu mod the
 * device's elements, 1.12.76), as a device run's elements claim the pages they touch before the ROI. The host's
 * pre-ROI requests do not reach the device's memory interfaces (the replay opens at the ROI), so the claim is
 * made here, at the access. */
static uint64_t g_ppLastPage[MAX_VCPU_SLOTS];
static void pagePlaceClaim(unsigned int vcpu, uint64_t vaddr) {
    if (!g_cosim_mode || g_cosim_no_offload || vcpu >= MAX_VCPUS || vcpu_is_internal[vcpu] || device_core_list.empty()) return;
    const uint64_t pg = (vaddr >> 12) + 1;
    if (g_ppLastPage[vcpu] == pg) return;
    g_ppLastPage[vcpu] = pg;
    const uint32_t cid = device_core_list[vcpu % (uint32_t)device_core_list.size()];
    PEMemoryInterface* mi = (cid < zinfo->numCores && zinfo->cores[cid]) ? zinfo->cores[cid]->firstTouchMI() : nullptr;
    if (mi) mi->claimForPlacement(vaddr);
}

/* ==== system mode: guest-physical addresses, the TLB, REP strings, kernel events, counters ====
 * State per guest CPU is indexed by vCPU and touched only on that vCPU's thread (QEMU runs a vCPU's callbacks on its
 * own thread), except the end-of-run report, which reads it after the vCPUs stopped. */
enum { SYS_CNT_BLOCKS = SYS_EV_N, SYS_CNT_KINSN, SYS_CNT_UINSN, SYS_CNT_CHARGED, SYS_CNT_N };
struct SysCpu {
    uint64_t n[SYS_CNT_N];      // events (SysEvent), blocks, kernel / user instructions, event cycles charged
    uint64_t repSeen;           // the REP block being iterated (0 = none)
    uint8_t repHeld;            // its last iteration touched no new line
    uint8_t excPending;         // an exception was raised and not delivered yet
    uint8_t la57;               // 0 / 1 = 4- / 5-level paging; 0xff = not known yet
    uint64_t cr3;               // the page-table root (0 = not seen yet)
    uint64_t repRetired, repSkipped;           // REP iterations retired / inside a priced line
    uint64_t pcRead, pcMoved, pcFail;          // user blocks whose instruction pointer was read / ran elsewhere / unread
    uint64_t walkTimed, walkLeaf, walkSerial;  // data-TLB misses delayed on their access (leaf entry read) / charged as idle
    uint64_t leafNoRoot, leafUnmapped;         // walks whose leaf entry was not read: root (CR3 / paging depth) not known yet, not mapped
    uint64_t excDeliveries;                    // deliveries of raised exceptions, not counted as interrupts
    uint64_t phys, untranslated, io;           // timed accesses at guest-physical addresses / not translated / MMIO
    uint64_t idleLeaves;                       // halts that left the core
    uint32_t walkLat; uint8_t walkIs; uint64_t walkPte;   // a data-TLB miss whose access has not reached the core yet
} __attribute__((aligned(64)));
static SysCpu g_sysCpu[MAX_VCPU_SLOTS];
/* inside the measured region: timed, and the ROI has not ended (the counters below count only this) */
static inline bool sysTimedNow() { return in_roi.load(std::memory_order_relaxed) && !sysUntimed() && !g_postRoiFree; }
static SysTlb* g_sysTlb = nullptr;   // [MAX_VCPU_SLOTS] when the TLB is on
static std::atomic<uint64_t> g_sysPreRoiDropped{0}, g_sysPreRoiDropN{0};

static bool sysReadPhys64(uint64_t pa, uint64_t* v) {
    static thread_local GByteArray* b = nullptr;
    if (!b) b = g_byte_array_sized_new(16);
    g_byte_array_set_size(b, 0);
    if (qemu_plugin_read_memory_hwaddr(pa, b, 8) != QEMU_PLUGIN_HWADDR_OPERATION_OK || b->len < 8) return false;
    memcpy(v, b->data, 8);
    return true;
}
/* the guest-physical address of the leaf page-table entry that maps va on this CPU (0: no CR3 seen yet, not mapped); *bits: the address
 * bits of the page it maps (12, 21, 30), asked for by the TLB, which is not counted as a walk that could not be read */
static uint64_t sysPteAddr(unsigned vcpu, uint64_t va, uint32_t* bits = nullptr) {
    SysCpu& C = g_sysCpu[vcpu];
    if (!C.cr3 || C.la57 > 1) { if (!bits) C.leafNoRoot++; return 0; }
    uint64_t tbl = C.cr3 & 0x000ffffffffff000ull;
    for (int lvl = C.la57 ? 5 : 4; lvl >= 1; lvl--) {
        const uint64_t ea = tbl + (((va >> (12 + 9 * (lvl - 1))) & 0x1ff) << 3);
        if (lvl == 1) return ea;
        uint64_t e = 0;
        if (!sysReadPhys64(ea, &e) || !(e & 1)) { if (!bits) C.leafUnmapped++; return 0; }
        if (lvl <= 3 && (e & 0x80)) { if (bits) *bits = 12 + 9 * (lvl - 1); return ea; }   // a 1 GB or 2 MB page: this entry is the leaf
        tbl = e & 0x000ffffffffff000ull;
    }
    return 0;
}
static uint32_t sysLeafBits(unsigned vcpu, uint64_t va) { uint32_t b = 12; sysPteAddr(vcpu, va, &b); return b; }   // (1.14.27) tlb.guest_page_size
/* the measured data statistics read guest lines at the addresses the caches see: guest-physical in system mode */
static int sysPluginGuestRead(uint64_t addr, uint8_t* dst, uint32_t n) {
    if (!t_pimidVcpu) return -1;
    static thread_local GByteArray* buf = nullptr;
    if (!buf) buf = g_byte_array_sized_new(256);
    g_byte_array_set_size(buf, 0);
    if (qemu_plugin_read_memory_hwaddr(addr, buf, n) != QEMU_PLUGIN_HWADDR_OPERATION_OK || buf->len != n) return 0;
    memcpy(dst, buf->data, n);
    return 1;
}
/* the guest-physical address of an access; false: not translated, or a device (MMIO) access */
static bool sysPhysOf(qemu_plugin_meminfo_t info, uint64_t vaddr, uint64_t* pa) {
    struct qemu_plugin_hwaddr* hw = qemu_plugin_get_hwaddr(info, vaddr);
    if (!hw || qemu_plugin_hwaddr_is_io(hw)) return false;
    *pa = qemu_plugin_hwaddr_phys_addr(hw);
    return true;
}
/* A timed memory access: the data TLB on its virtual address, then the address becomes the guest-physical frame the
 * kernel mapped. false: a device (MMIO) access, not timed. A TLB miss is handed to the core with the access
 * (sysWalkHandOff); one whose access never reached a core is charged as idle time at the next access. */
struct SysSpmBind { uint64_t lo, hi, bytes, cmd; uint8_t onCore; };   // a PE's scratchpad (guest-virtual RAM + command
static SysSpmBind g_sysSpmBind[MAX_VCPU_SLOTS];                         // block), and whether its core holds it yet
static const uint64_t kSysSpmWin = 1ull << 50;   // where the core sees a bound scratchpad (no guest-physical memory there)
/* (1.13.2): where the core sees its own stack when it lives in the scratchpad (pim.pe.stack): the PE's declared
 * stack [lo, hi) (libpimid, op 3095) at this window's start; the core prices those accesses as scratchpad accesses */
static const uint64_t kSysStkWin = (1ull << 50) + (1ull << 40);
struct SysPeStkWin { uint64_t lo, hi; };
static SysPeStkWin g_sysPeStkWin[MAX_VCPU_SLOTS];   // the PE's stack in its scratchpad (0, 0: none, or in DRAM)
/* ---- OS mode: PIMID's MPI library on the PEs, priced as in SE mode ----
 * The library (src/parallel_abstraction/pimid_mpi.cpp, its full-system build) runs every rank as a thread of one guest
 * process, each rank on its PE (guest/libpimid). SE mode prices a message as one read of the sender's buffer, its latency
 * over the device's in-memory network (mpiMessageLatency) and one write of the receiver's buffer; the library's own work
 * is not PE traffic. OS mode applies the same rules, per guest process (its page-table root):
 *  - its transport memory (op 2060: the mailboxes and the staging arena) is not priced: a PE's access there goes to the
 *    core at a window outside guest-physical memory (kSysMpiWin), registered as transport memory, where the memory
 *    interface answers it in one cycle, uncounted (PEMemoryInterface::mpiTransportAccess, as in SE mode);
 *  - a comm window (2055/2056) and a runtime window (2064/2065) cost nothing: their memory accesses are not fed to the
 *    core (no data TLB, no memory, no lock clock), the core is parked, and its cycles are rewound at the window's end,
 *    the timing ops' charges inside it kept (SE mode rewinds a comm window and does not feed a runtime window to the
 *    core; a PE that spins keeps feeding its instructions here, so the phases go on, and the rewind takes their cycles
 *    back);
 *  - a runtime event (2066) is charged its PIM primitive, an MPI barrier (2051) its barrier among the ranks' PEs over the
 *    in-memory network, as in SE mode;
 *  - a rank's access to the program's own data (its loaded segments and the argument area, registered by libpimid with
 *    op 3096 when a program runs more than one rank) is placed in the rank's PE's own memory, at its offset in the range:
 *    workload.mpi_image_data per_rank, as in SE mode; and its other accesses to the host's memory node (its data
 *    allocated on the host before the region) go to the same unit, as SE mode's first touch places a rank's pages. */
static const uint32_t kSysMpiProcs = 8, kSysMpiImg = 16;
struct SysMpiProc { uint64_t root; uint32_t ranks, nImg; uint64_t imgLo[kSysMpiImg], imgHi[kSysMpiImg]; };
static SysMpiProc g_sysMpiProc[kSysMpiProcs];   // written under g_sysMpiMu, before the region
static std::atomic<uint32_t> g_sysMpiProcN{0};
static std::mutex g_sysMpiMu;
struct SysMpiCpu {   // a PE's rank
    int32_t proc;                 // its process (g_sysMpiProc index), -1 none
    uint32_t seenN, cid;
    uint64_t root;
    uint8_t win, rt, unpriced, have;
    uint64_t saved, charged;      // the core's cycles where the unpriced stretch began; the timing ops' charges inside it
    uint64_t imgAcc, hostAcc, wins, rtWins, rewound, rtEv, rtCyc, bars, barCyc, opCyc;
    uint64_t waitV;               // (1.13.2): what the rank waits for in its comm window (MPI_WAIT_PEER's value; 0: nothing)
};
static SysMpiCpu g_sysMpiCpu[MAX_VCPU_SLOTS];
static inline uint64_t sysRootOf(uint64_t cr3) { return cr3 & 0x000ffffffffff000ull & ~0x1000ull; }
/* the process a PE runs, if it registered with the MPI library */
static int sysMpiProcOfPe(unsigned vcpu) {
    const uint32_t n = g_sysMpiProcN.load(std::memory_order_acquire);
    if (!n) return -1;
    SysMpiCpu& M = g_sysMpiCpu[vcpu];
    const uint64_t r = sysRootOf(g_sysCpu[vcpu].cr3);
    if (M.root != r || M.seenN != n) {
        M.root = r; M.seenN = n; M.proc = -1;
        for (uint32_t i = 0; i < n; i++) if (g_sysMpiProc[i].root == r) { M.proc = (int32_t)i; break; }
    }
    return M.proc;
}
/* a rank's access to its own data (guest-virtual va, now at guest-physical *pa) goes to its PE's own unit: the program's
 * own data (its loaded segments and the argument area: SE mode's workload.mpi_image_data per_rank), and any other access
 * to the host's memory node (the rank's data allocated on the host before the region; the library's transport memory
 * never comes here), as SE mode's first touch places a rank's pages with its PE. As in SE mode the rule picks the unit
 * and the access's own address its place in the unit. */
/* (1.13.2): the PE copy loop of a rank reads another rank's buffer [lo, hi): placed as that rank's (pe + 1; 0: none) */
struct SysMpiOwner { uint32_t pe1; uint64_t lo, hi; };
static SysMpiOwner g_sysMpiOwner[MAX_VCPU_SLOTS];
static inline void sysMpiImage(unsigned vcpu, uint64_t va, uint64_t* pa, int32_t asPe = -1) {
    if (!g_sysPeOfVcpu[vcpu] || !g_sysMpiProcN.load(std::memory_order_relaxed) || !zinfo || !zinfo->guestMem.on ||
        !zinfo->hierarchy.mpiImageDataPerRank)
        return;
    const int pi = sysMpiProcOfPe(vcpu);
    if (pi < 0) return;
    const SysMpiProc& P = g_sysMpiProc[pi];
    const uint32_t p1 = zinfo->guestMem.node1PagesPerUnit;
    if (P.ranks < 2 || !p1) return;
    uint32_t pe = (uint32_t)(g_sysPeOfVcpu[vcpu] - 1);
    if (asPe >= 0) pe = (uint32_t)asPe;   // (1.13.2): a message engine pulling that rank's buffer
    else if (g_sysMpiOwner[vcpu].pe1 && va - g_sysMpiOwner[vcpu].lo < g_sysMpiOwner[vcpu].hi - g_sysMpiOwner[vcpu].lo)
        pe = g_sysMpiOwner[vcpu].pe1 - 1;
    const uint64_t unitBase = zinfo->guestMem.node1Base +
        (uint64_t)peToHomeUnit(pe, zinfo->hierarchy.peMemMapSize > 0 ? zinfo->hierarchy.peMemMapOffsets : nullptr,
                               zinfo->hierarchy.peMemMapSize > 0 ? zinfo->hierarchy.peMemMapData : nullptr,
                               zinfo->hierarchy.peMemMapSize) * p1 * 4096ull;
    const uint64_t at = unitBase + ((va >> 12) % p1) * 4096ull + (va & 4095ull);
    for (uint32_t i = 0; i < P.nImg; i++)
        if (va - P.imgLo[i] < P.imgHi[i] - P.imgLo[i]) { *pa = at; g_sysMpiCpu[vcpu].imgAcc++; return; }
    if (guestNodeOf(*pa, nullptr) == 0) { *pa = at; g_sysMpiCpu[vcpu].hostAcc++; }
}
static bool sysMemAccess(unsigned vcpu, qemu_plugin_meminfo_t info, uint64_t* addr) {
    SysCpu& C = g_sysCpu[vcpu];
    {   const SysSpmBind& B = g_sysSpmBind[vcpu];   // the PE's scratchpad: its own RAM, not memory
        if (B.onCore && *addr - B.lo < B.hi - B.lo) { *addr = kSysSpmWin + (*addr - B.lo); return true; } }
    if (g_sysPeOfVcpu[vcpu] && g_sysMpiCpu[vcpu].unpriced) return false;   // inside an MPI comm or runtime window: not fed
    {   const SysPeStkWin& W = g_sysPeStkWin[vcpu];   // (1.13.2): the PE's own stack, in its scratchpad
        if (W.hi && *addr - W.lo < W.hi - W.lo) { *addr = kSysStkWin + (*addr - W.lo); return true; } }
    const uint64_t va = *addr;
    if (g_sysTlb) {
        if (C.walkLat) { sysCharge(vcpuToTid[vcpu], C.walkLat); C.walkLat = 0; C.walkSerial++; }
        bool walk = false;
        const uint32_t c = g_sysTlb[vcpu].access(*addr, false, &walk);
        if (c) { C.walkLat = c; C.walkIs = walk ? 1 : 0; C.walkPte = (walk && g_sys.tlbReadLeafEntry) ? sysPteAddr(vcpu, *addr) : 0; }
    }
    struct qemu_plugin_hwaddr* hw = qemu_plugin_get_hwaddr(info, *addr);
    if (hw && qemu_plugin_hwaddr_is_io(hw)) { C.io++; return false; }
    if (hw) { *addr = qemu_plugin_hwaddr_phys_addr(hw); C.phys++; sysMpiImage(vcpu, va, addr); } else C.untranslated++;
    return true;
}
/* The access goes to the core now: an out-of-order core running analysis starts it late by its TLB miss (a walk takes
 * a page walker and reads the leaf entry's line, OOOCore::tlbMissStart); otherwise the miss is core idle time. */
static void sysWalkHandOff(unsigned vcpu, uint32_t tid, qemu_plugin_meminfo_t info) {
    SysCpu& C = g_sysCpu[vcpu];
    if (!C.walkLat) return;
    OOOCore* oc = (cores[tid] && fPtrs[tid].type == FPTR_ANALYSIS) ? cores[tid]->asOOOCore() : nullptr;
    if (oc) {   // the miss in the core's own cycles (host cycles, or the device's for a core on the device's clock)
        const uint32_t lat = oc->pimidDeviceGrid() ? (uint32_t)pimidHostToDev(C.walkLat) : C.walkLat;
        oc->tlbMissNote(qemu_plugin_mem_is_store(info), lat, C.walkIs != 0, C.walkPte, g_sys.tlbWalkers);
        C.walkTimed++;
        if (C.walkPte) C.walkLeaf++;
    } else { sysCharge(tid, C.walkLat); C.walkSerial++; }
    C.walkLat = 0;
}
/* a block about to run: the pending cycles go to the thread's core before it. A thread without a core (back from a
 * halt) joins first, so the charge lands on the core it runs on; after the ROI nothing is charged. */
static void sysApplyPending(uint32_t tid) {
    uint64_t& p = g_sysPendCycles[tid];
    if (!p) return;
    if (!cores[tid] && fPtrs[tid].bblPtr == JoinBbl) Join(tid);
    if (!cores[tid]) return;   // no core (after the ROI): kept until one runs it
    /* the pending costs are host cycles (the launch latency, the kernel event costs, the TLB latencies): a core on the
     * device's clock takes the same time in its own cycles */
    const uint64_t d = cores[tid]->pimidDeviceGrid() ? pimidHostToDev(p) : p;
    cores[tid]->addDelay((uint32_t)std::min<uint64_t>(d, 0xFFFFFFFFull));
    p = 0;
}
/* the first ROI begin ends the untimed phase; cycles left pending while untimed are not charged in the region */
/* OS mode: a host signal inside the timed phase (SIGTERM, SIGINT or SIGHUP: a cell's timeout, a job's time limit,
 * Ctrl-C). QEMU's own handler asks its main loop to shut down, which stops every guest CPU first; but a guest CPU's
 * thread waiting in the simulator (for the next phase, a core or the fixed order's settle) never gets back to QEMU to
 * stop, and the shutdown waited for it forever (a run on a loaded host, killed at its time limit, stayed alive 30 min
 * until the stall watchdog ended it). The plugin chains its handler before QEMU's: the signal ends the simulation at
 * once, without statistics (a run cut short is not a result), lets every waiting thread go (as after the ROI: the
 * guest runs on unsimulated), gives the guest clock back to QEMU, and the exit returns 128 + the signal. A run no
 * signal reaches never takes this path: its results do not change. Before the timed phase the untimed schedule's
 * waits already leave when QEMU stops the CPUs (det_sched.h, Hooks::stopping). */
static volatile sig_atomic_t g_sysTermSig = 0;
static std::atomic<int> g_sysTermStopped{0};
static const int kSysTermSigs[3] = {SIGTERM, SIGINT, SIGHUP};
static struct sigaction g_sysTermPrev[3];
static void sysTermHandler(int sig, siginfo_t* si, void* uc) {
    if (!g_sysTermSig) g_sysTermSig = sig;
    for (int i = 0; i < 3; i++) {
        if (kSysTermSigs[i] != sig) continue;
        const struct sigaction& pv = g_sysTermPrev[i];
        if (pv.sa_flags & SA_SIGINFO) { if (pv.sa_sigaction) pv.sa_sigaction(sig, si, uc); }
        else if (pv.sa_handler == SIG_DFL) { signal(sig, SIG_DFL); raise(sig); }
        else if (pv.sa_handler != SIG_IGN && pv.sa_handler) pv.sa_handler(sig);
    }
}
static void sysTermStop(int sig) {
    if (!sig || g_sysTermStopped.exchange(1)) return;
    if (!in_roi.load() || sysUntimed() || g_termStatsWritten || g_postRoiFree) { g_sysTermStopped.store(0); return; }
    fprintf(stderr, "[system] signal %d inside the timed ROI: the simulation stops here and writes no statistics (a run "
            "cut short is not a result); the guest CPUs are let go so that QEMU can stop them\n", sig);
    fflush(stderr);
    g_sysWdStop.store(1);
    g_termStatsDumped = 1;
    g_termStatsWritten = 1;
    g_postRoiSince = postRoiWallSec();
    __sync_synchronize();
    g_postRoiFree = 1;
    g_simStopping = 1;
    in_roi.store(false);
    if (zinfo) zinfo->terminationConditionMet = true;
    sysClockRelease();
    if (zinfo && zinfo->sched) zinfo->sched->releaseForPostRoi();
}
/* installed at the ROI begin, after QEMU's own handlers; its thread acts on the signal outside the handler */
static void sysTermInstall() {
    static std::atomic<int> done{0};
    if (done.exchange(1)) return;
    for (int i = 0; i < 3; i++) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = sysTermHandler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(kSysTermSigs[i], &sa, &g_sysTermPrev[i]);
    }
    std::thread([]() {
        while (!g_sysWdStop.load(std::memory_order_relaxed)) {
            if (g_sysTermSig) { sysTermStop(g_sysTermSig); if (g_sysTermStopped.load()) return; }
            usleep(20000);
        }
    }).detach();
}

static void sysRoiBegin() {
    if (g_sysTimed.exchange(true)) return;
    sysTermInstall();
    for (uint32_t t = 0; t < MAX_THREADS; t++)
        if (g_sysPendCycles[t]) { g_sysPreRoiDropped.fetch_add(g_sysPendCycles[t]); g_sysPreRoiDropN.fetch_add(1); g_sysPendCycles[t] = 0; }
    qemu_plugin_outs("[system] ROI begin: the guest is timed from here on\n");
}

/* ---- the region's start in system mode (simulation.roi_start) ----
 * cold: every guest CPU's and PE's TLB is emptied at the ROI baseline (roiRegionStart), global entries included.
 * warm: while the guest is untimed, its instruction fetches, data accesses and branches are fed into the models
 * functionally, without timing: a block's fetch to its core's L1I (guest-physical, the addresses the timed phase uses)
 * and its address to the instruction TLB, a data access to the data TLB (a walk also reads the leaf page-table entry's
 * line) and to the L1D, a branch's outcome to the predictors. The caches pass the accesses up to the last level; no
 * memory controller, network or prefetcher sees them (pimidParentAccess). Nothing is counted in the region's
 * statistics. A guest CPU warms the core it runs on in the region (its pinned host core); the PEs are not warmed. With
 * simulation.warm_instructions = N only the untimed phase's last N instructions are fed, at the ROI begin, in the order
 * they ran. */
static bool g_sysWarmOn = false;   // system mode and roi_start: warm (set at install)
struct SysWarmEv { uint64_t a, b, c; uint32_t vcpu; uint8_t kind, sub; int32_t cid = -1; };   // kind 0 block, 1 load, 2 store, 3 branch; (1.13.3) cid >= 0: SE mode's core
static std::deque<SysWarmEv> g_sysWarmQ;   // simulation.warm_instructions: the last N instructions' events
static uint64_t g_sysWarmQInsns = 0;
static std::mutex g_sysWarmMu;
static std::atomic<uint64_t> g_sysWarmBlocks{0}, g_sysWarmInsns{0}, g_sysWarmData{0}, g_sysWarmBr{0};
static uint64_t g_sysWarmBrPc[MAX_VCPU_SLOTS], g_sysWarmBrT[MAX_VCPU_SLOTS], g_sysWarmBrF[MAX_VCPU_SLOTS];
static uint64_t g_sysWarmCfPc[MAX_VCPU_SLOTS], g_sysWarmCfRet[MAX_VCPU_SLOTS];
static uint8_t g_sysWarmBrPend[MAX_VCPU_SLOTS], g_sysWarmCfKind[MAX_VCPU_SLOTS];
/* the core a guest CPU runs on in the region: its pinned host home (hostMaskFor); none for a PE */
static Core* sysWarmCore(unsigned v) {
    if (v >= MAX_VCPUS || g_sysPeOfVcpu[v] || host_core_list.empty()) return nullptr;
    const uint32_t cid = host_core_list[v % (uint32_t)host_core_list.size()];
    return (cid < zinfo->numCores) ? zinfo->cores[cid] : nullptr;
}
static bool sysWarmBranchFed(Core* c) {
    if (c->asOOOCore()) return g_ooo_present && !g_ooo_nobranch && !g_ooo_decode_disabled;
    if (c->asInOrderCore()) return g_inorder_present && !g_inorder_nobranch;
    return false;
}
static inline void sysWarmLine(Core* c, bool insn, uint64_t addr, bool store) {
    FilterCache* l1 = c->warmL1(insn);
    if (!l1) return;
    t_pimidWarm = true;
    if (store) l1->store(addr, 0); else l1->load(addr, 0);
    t_pimidWarm = false;
}
static void sysWarmApply(const SysWarmEv& e) {
    Core* c = e.cid >= 0 ? zinfo->cores[e.cid] : sysWarmCore(e.vcpu);   // (1.13.3): SE mode's fast phase names its core
    if (!c) return;
    switch (e.kind) {
        case 0: {   // a block: a = its address, b = guest-physical, c = bytes
            if (g_sysTlb) { bool walk = false; g_sysTlb[e.vcpu].access(e.a, true, &walk); }
            const uint64_t lineSize = 1ull << lineBits;
            for (uint64_t f = e.b; f < e.b + e.c; f += lineSize) sysWarmLine(c, true, f, false);
            break;
        }
        case 1: case 2: {   // a data access: a = virtual, b = guest-physical (~0: not translated)
            if (g_sysTlb) {
                bool walk = false;
                g_sysTlb[e.vcpu].access(e.a, false, &walk);
                if (walk && g_sys.tlbReadLeafEntry) { const uint64_t pte = sysPteAddr(e.vcpu, e.a); if (pte) sysWarmLine(c, false, pte, false); }
            }
            if (e.b != ~0ull) sysWarmLine(c, false, e.b, e.kind == 2);
            break;
        }
        case 3: c->warmBranch(e.sub, e.a, e.b, e.c); break;   // sub: CtrlFlowKind
        case 4: {   // host cache flush (sub: FK_CLFLUSH / FK_CLFLUSHOPT / FK_CLWB)
            if (g_sysTlb) {
                bool walk = false;
                g_sysTlb[e.vcpu].access(e.a, false, &walk);
                if (walk && g_sys.tlbReadLeafEntry) { const uint64_t pte = sysPteAddr(e.vcpu, e.a); if (pte) sysWarmLine(c, false, pte, false); }
            }
            if (e.b != ~0ull) {
                FilterCache* l1 = c->warmL1(false);
                const Address lineAddr = l1 ? l1->toLineAddr(e.b) : (e.b >> lineBits);
                pimidWarmFlushLine(lineAddr, e.sub);
            }
            break;
        }
        default: break;
    }
}
static void sysWarmFeed(const SysWarmEv& e, uint32_t insns) {
    if (!g_warmInsns) { sysWarmApply(e); return; }
    std::lock_guard<std::mutex> g(g_sysWarmMu);
    g_sysWarmQ.push_back(e);
    g_sysWarmQInsns += insns;
    while (g_sysWarmQInsns > g_warmInsns && !g_sysWarmQ.empty()) {   // keep the last N instructions' events
        const SysWarmEv& f = g_sysWarmQ.front();
        if (f.kind == 0) { if (g_sysWarmQInsns - f.sub < g_warmInsns) break; g_sysWarmQInsns -= f.sub; }
        g_sysWarmQ.pop_front();
    }
}
static void sysWarmMem(unsigned v, qemu_plugin_meminfo_t info, uint64_t vaddr, uint8_t flushKind) {
    if (v >= MAX_VCPUS || vcpu_is_internal[v] || g_roiStartDone || (g_sysDet && g_sysExclusive())) return;
    if (!sysWarmCore(v)) return;
    struct qemu_plugin_hwaddr* hw = qemu_plugin_get_hwaddr(info, vaddr);
    if (hw && qemu_plugin_hwaddr_is_io(hw)) return;   // a device (MMIO) access: never cached
    const uint64_t pa = hw ? qemu_plugin_hwaddr_phys_addr(hw) : ~0ull;
    if (!flushKind) g_sysWarmData.fetch_add(1, std::memory_order_relaxed);
    const uint8_t ek = flushKind ? (uint8_t)4 : (uint8_t)(qemu_plugin_mem_is_store(info) ? 2 : 1);
    sysWarmFeed(SysWarmEv{vaddr, pa, 0, v, ek, flushKind}, 0);
}
static void sysWarmBlock(unsigned v, const TbUserdata* tud) {
    if (v >= MAX_VCPUS || vcpu_is_internal[v] || g_roiStartDone) return;
    Core* c = sysWarmCore(v);
    if (!c) return;
    uint64_t pcD = 0;   // as the timed phase: a user block's addresses move to where it runs (CF_PCREL)
    if (g_sys.runtimePc && !tud->sysKernel) {
        uint64_t rip = 0;
        resolveRcxHandle();
        if (readGuestReg(g_sysRipReg.load(std::memory_order_acquire), &rip)) pcD = (rip - tud->tbAddr) & ~0xfffull;
    }
    const uint64_t tbPc = tud->tbAddr + pcD;
    if (sysWarmBranchFed(c)) {   // the previous block's terminator resolves at this block's address
        if (g_sysWarmBrPend[v]) {
            const bool taken = (tbPc == g_sysWarmBrT[v]);
            sysWarmFeed(SysWarmEv{g_sysWarmBrPc[v], g_sysWarmBrT[v], g_sysWarmBrF[v], v, 3, (uint8_t)(taken ? CF_COND_T : CF_COND_NT)}, 0);
            g_sysWarmBr.fetch_add(1, std::memory_order_relaxed);
        }
        if (g_sysWarmCfKind[v]) {
            sysWarmFeed(SysWarmEv{g_sysWarmCfPc[v], tbPc, g_sysWarmCfRet[v], v, 3, g_sysWarmCfKind[v]}, 0);
            g_sysWarmBr.fetch_add(1, std::memory_order_relaxed);
            g_sysWarmCfKind[v] = 0;
        }
        g_sysWarmBrPend[v] = tud->endsInCondBranch ? 1 : 0;
        if (tud->endsInCondBranch) {
            g_sysWarmBrPc[v] = tud->brPc + pcD; g_sysWarmBrT[v] = tud->brTakenTarget + pcD; g_sysWarmBrF[v] = tud->brFallthrough + pcD;
        }
        if (tud->termKind) { g_sysWarmCfKind[v] = tud->termKind; g_sysWarmCfPc[v] = tud->termPc + pcD; g_sysWarmCfRet[v] = tud->termRetAddr + pcD; }
    }
    const uint32_t n = tud->numInsns;
    g_sysWarmBlocks.fetch_add(1, std::memory_order_relaxed);
    g_sysWarmInsns.fetch_add(n, std::memory_order_relaxed);
    sysWarmFeed(SysWarmEv{tbPc, tud->tbPhys, tud->bblInfo ? tud->bblInfo->bytes : 0, v, 0, (uint8_t)std::min<uint32_t>(n, 255)}, std::min<uint32_t>(n, 255));
}
/* the ROI baseline (roiRegionStart), warm: the last N instructions' events are fed now; the warmed lines are there at
 * the region's first cycle; the TLBs' counts start at the region */
static void sysWarmFinish() {
    if (!g_sysWarmOn) return;
    uint64_t fed = 0;
    {
        std::lock_guard<std::mutex> g(g_sysWarmMu);
        for (const SysWarmEv& e : g_sysWarmQ) { sysWarmApply(e); if (e.kind == 0) fed += e.sub; }
        g_sysWarmQ.clear(); g_sysWarmQ.shrink_to_fit();
    }
    for (uint32_t c = 0; c < zinfo->numCores; c++) {
        if (!zinfo->cores[c]) continue;
        for (bool insn : {true, false}) if (FilterCache* l1 = zinfo->cores[c]->warmL1(insn)) l1->warmSettle();
    }
    if (g_sysTlb) for (uint32_t v = 0; v < MAX_VCPU_SLOTS; v++) { g_sysTlb[v].clearCounts(); g_sysCpu[v].walkLat = 0; }
    char m[640];
    snprintf(m, sizeof(m), "[system] warm start (simulation.roi_start: warm): the untimed phase ran %lu instructions in %lu blocks, "
             "%lu data accesses and %lu branches; %s fed functionally (no timing) into the caches, TLBs and branch predictors\n",
             (unsigned long)g_sysWarmInsns.load(), (unsigned long)g_sysWarmBlocks.load(), (unsigned long)g_sysWarmData.load(),
             (unsigned long)g_sysWarmBr.load(),
             g_warmInsns ? ("its last " + std::to_string(fed) + " instructions (simulation.warm_instructions " + std::to_string(g_warmInsns) + ")").c_str()
                         : "all of them");
    qemu_plugin_outs(m);
}
static void sysColdTlbs() {
    if (!g_sysTlb) return;
    for (uint32_t v = 0; v < MAX_VCPU_SLOTS; v++) { g_sysTlb[v].coldReset(); g_sysCpu[v].walkLat = 0; }
}

/* ---- (1.13.3) the pre-ROI fast phase (simulation.pre_roi: fast, SE mode) ----
 * From the program's start to the ROI baseline a block costs simulation.pre_roi_cpi cycles per instruction (g_ffCpi,
 * default 2) on the core the thread runs on
 * (the cores' block functions, core.h g_ffPreRoi) and no access is timed (mem_cb); the fixed thread order, the phases,
 * joins and leaves, page placement by first touch and the lock-word model run as in a detailed run. With roi_start:
 * warm the phase's fetches, data accesses and branches feed that core's caches and predictors functionally, as OS
 * mode's untimed phase does (sysWarmApply; simulation.warm_instructions keeps the last N instructions). Cold needs
 * nothing: the baseline resets the state. ffEnd, at the baseline (roiRegionStart), ends it. */
static inline int32_t ffWarmCid(uint32_t tid) {   // the core the thread runs on, if it is running on one
    if (tid >= MAX_THREADS || fPtrs[tid].type != FPTR_ANALYSIS) return -1;
    const uint32_t cid = cids[tid];
    return (cid < zinfo->numCores && zinfo->cores[cid]) ? (int32_t)cid : -1;
}
/* page placement by first touch: a detailed run claims a data page in the memory interface its first access reaches
 * (pe_memory_interface.h addrToUnit: the data page, a registered stack's frame), so the fast phase makes the same claim
 * for each access a detailed run would send there, untimed: an element with its own interface (ALU) through its own
 * rules (Core::ffAccess), a cache-based element at its home interface (HomeRoutedMemory: core id / elements per
 * interface). A host core claims nothing, as in a detailed run (an offloading co-simulation's claims are
 * pagePlaceClaim's, at the top of mem_cb). */
static inline void ffPlace(uint32_t tid, uint64_t vaddr) {
    const int32_t cid = ffWarmCid(tid);
    if (cid < 0 || zinfo->cores[cid]->ffAccess(vaddr)) return;
    if (PEMemoryInterface* m = mpiHomeMi((uint32_t)cid)) (void)m->unitOfLine((Address)(vaddr >> lineBits));
}
static void ffWarmBlock(uint32_t tid, const TbUserdata* tud) {
    const int32_t cid = ffWarmCid(tid);
    if (cid < 0 || !tud->bblInfo) return;
    const uint64_t L = 1ull << lineBits, a0 = tud->tbAddr & ~(L - 1), end = tud->tbAddr + tud->bblInfo->bytes;
    const uint32_t n = std::min<uint32_t>(tud->numInsns, 255);
    SysWarmEv e{tud->tbAddr, a0, end > a0 ? end - a0 : 0, 0, 0, (uint8_t)n};   // every line the block's bytes touch
    e.cid = cid;
    sysWarmFeed(e, n);
}
static void ffWarmMem(uint32_t tid, uint64_t vaddr, bool store) {
    const int32_t cid = ffWarmCid(tid);
    if (cid < 0) return;
    g_ffData.fetch_add(1, std::memory_order_relaxed);
    SysWarmEv e{vaddr, vaddr, 0, 0, (uint8_t)(store ? 2 : 1), 0};
    e.cid = cid;
    sysWarmFeed(e, 0);
}
static void ffWarmFlush(uint32_t tid, uint64_t vaddr, uint8_t flushKind) {
    const int32_t cid = ffWarmCid(tid);
    if (cid < 0) return;
    SysWarmEv e{vaddr, vaddr, 0, 0, 4, flushKind};
    e.cid = cid;
    sysWarmFeed(e, 0);
}
static void ffWarmBranch(uint32_t tid, uint32_t kind, uint64_t pc, uint64_t target, uint64_t ret) {
    const int32_t cid = ffWarmCid(tid);
    if (cid < 0) return;
    g_ffBr.fetch_add(1, std::memory_order_relaxed);
    SysWarmEv e{pc, target, ret, 0, 3, (uint8_t)kind};
    e.cid = cid;
    sysWarmFeed(e, 0);
}
static void ffEnd() {
    g_ffPreRoi = false;   // the cores' next blocks are detailed; their pipelines start empty (core.h)
    uint64_t fed = 0;
    if (!g_roiCold) {
        {
            std::lock_guard<std::mutex> g(g_sysWarmMu);
            for (const SysWarmEv& e : g_sysWarmQ) { sysWarmApply(e); if (e.kind == 0) fed += e.sub; }
            g_sysWarmQ.clear(); g_sysWarmQ.shrink_to_fit();
        }
        for (uint32_t c = 0; c < zinfo->numCores; c++) {
            if (!zinfo->cores[c]) continue;
            for (bool insn : {true, false}) if (FilterCache* l1 = zinfo->cores[c]->warmL1(insn)) l1->warmSettle();
        }
    }
    char m[640];
    snprintf(m, sizeof(m), "[roi] pre-ROI fast phase (simulation.pre_roi: fast) ended at the ROI baseline: %lu instructions in %lu "
             "blocks at %u cycle%s each, no access timed%s\n",
             (unsigned long)g_ffInsns.load(), (unsigned long)g_ffBlocks.load(), g_ffCpi, g_ffCpi == 1 ? "" : "s",
             g_roiCold ? "" : ("; warm: " + std::string(g_warmInsns ? "the last " + std::to_string(fed) + " instructions'" : "all its")
                               + " fetches, " + std::to_string(g_ffData.load()) + " data accesses and " + std::to_string(g_ffBr.load())
                               + " branches fed functionally into the caches and predictors").c_str());
    qemu_plugin_outs(m);
}

/* A halted guest CPU (QEMU's idle callback, on its thread) leaves its core: no core is held for a CPU in HLT, and it
 * rejoins at its next block. It also leaves the consistent cut (QUIESCENT, as a futex sleeper of a user-mode run): a
 * halted CPU's frozen clock would otherwise hold the DRAM cut, the closed-loop replay would fold nothing while it
 * sleeps, and the running CPUs' DRAM balance would reach no clock until the end of the region. */
static void sysIdle(unsigned int vcpu_index, void*) {
    if (vcpu_index >= MAX_VCPUS) return;
    sysAt(vcpu_index, 10);
    PIMID_JITTER(HALT);
    g_sysHaltedV[vcpu_index].store(1);
    if (g_sysDet) {
        sysDetLazyInit();
        if (detsched::active()) { detsched::idle(vcpu_index); return; }   // the untimed phase's schedule
    }
    const uint32_t tid = vcpuToTid[vcpu_index];
    if (tid == UNINITIALIZED_CID || tid >= MAX_THREADS) return;
    if (g_sysDet && g_sysOut[tid].load() && g_detCredit[tid].exchange(0)) {   // woken, and idle again without running
        g_detPending.fetch_sub(1);
        g_sysWakeReturned.fetch_add(1, std::memory_order_relaxed);
    }
    if (!thread_initialized[tid]) return;
    if (pimidPostRoiFree()) return;
    const uint32_t cid = cids[tid];
    if (cid == INVALID_CID || cid == UNINITIALIZED_CID) return;
    if (g_sysDet) g_sysOut[tid].store(1);   // before it leaves: a wake from the next turn holder finds it off its core
    g_sysHaltStart[tid] = cores[tid] ? cores[tid]->pimidRawCycle() : 0;   // (1.14.0), before the release below
    g_sysHaltWake[tid].store(1, std::memory_order_relaxed);
    g_sysCpu[vcpu_index].idleLeaves++;
    if (g_sys.haltedCpuLeavesCut && g_spCut && cid < MAX_THREADS) {
        uint32_t active = 0;
        if (g_coreRoiState[cid].compare_exchange_strong(active, 1)) {
            g_sysHaltCutN.fetch_add(1, std::memory_order_relaxed);
            g_sysHaltLeft[tid].store(1, std::memory_order_release);
        }
    }
    zinfo->sched->leave(procIdx, tid, cid);
    clearCid(tid);
    fPtrs[tid] = joinPtrs;
}
/* QEMU's resume callback (patch 0010: the BQL is not held, the vCPU is outside guest code): a guest CPU leaves its
 * idle wait. One that an interrupt woke takes its place in the order here, before it takes the interrupt: until then
 * nothing it does (the interrupt's delivery to its kernel stack, the page walks of the code it then runs) can touch
 * guest memory beside the turn holder. Untimed: it waits for its turn (det_sched.h). Timed: the woken CPU (credited by
 * the wake hook, or by the hand-over) joins its core now, as its next block would. */
static void sysResume(unsigned int vcpu_index, void*) {
    if (vcpu_index >= MAX_VCPUS) return;
    sysAt(vcpu_index, 8);
    PIMID_JITTER(RESUME);
    g_sysHaltedV[vcpu_index].store(0);
    sysDetLazyInit();
    if (detsched::active()) detsched::resume(vcpu_index);   // returns in its turn, or when the timed phase began
    sysAt(vcpu_index, 9);
    if (detsched::active() || !in_roi.load(std::memory_order_relaxed) || sysUntimed() || pimidPostRoiFree() ||
        !g_detOrder || !detActive())
        return;
    const uint32_t tid = getOrAssignTid(vcpu_index);
    if (tid >= MAX_THREADS || !g_detCredit[tid].load() || !g_sysOut[tid].load()) return;   // not announced: no join
    ensureThreadInit(tid);
    if (fPtrs[tid].bblPtr == JoinBbl) Join(tid);
    if (detsched::active()) detsched::resume(vcpu_index);   // the ROI ended while it joined: its turn after the ROI
}
/* ---- the PE device (QEMU patch 0011) ----
 * A launch (the doorbell, in the launching vCPU's thread, BQL held): each of its PEs gets the launching process's
 * page-table root for its TLB and walks, and starts after the launch latency, charged before its first block: the
 * doorbell write, the command packet to the device and its acknowledgement across the host-device bridge (the
 * launch model's doorbell and bridge terms; its dispatch term is not charged: the guest's runtime and driver are
 * the dispatch, and run timed). The launching thread pays the coherence flush at its next block. A PE's end (its
 * thread, BQL held) records its cycles; QEMU then raises the context's interrupt when every PE has ended. */
static uint32_t getBridgeLatency(uint32_t transfer_bytes);
struct SysPeLaunchRec { int vcpu; uint32_t ctx, first, n, ended, faulted; uint64_t minCyc, maxCyc; uint32_t pageFaults; uint64_t stallCyc; };
/* the first launches, for the report (a plain array: the report runs at exit, after the library's static objects with
 * destructors may be gone) */
static const uint32_t kSysPeLaunchRecs = 64;
static SysPeLaunchRec g_sysPeLaunch[kSysPeLaunchRecs];     // under the BQL
static uint32_t g_sysPeLaunchN = 0;
static std::atomic<uint64_t> g_sysPeLaunches{0}, g_sysPeRuns{0}, g_sysPeDone{0}, g_sysPeFault{0}, g_sysPeAbort{0};
static std::atomic<uint64_t> g_sysPeLatCyc{0}, g_sysPeFlushes{0};
static std::atomic<uint64_t> g_sysSpmBinds{0}, g_sysSpmDmas{0}, g_sysSpmDmaBytes{0}, g_sysSpmRefused{0};   // sysSpmOp
static std::atomic<uint64_t> g_sysSpmPageIns{0};   // transfers answered "a page is not present" (the PE brings it in)
static std::atomic<uint64_t> g_sysPeMpiMsgs{0}, g_sysPeMpiRecvs{0}, g_sysPeMpiLat{0}, g_sysPeMpiWait{0}, g_sysPeMpiOps{0};   // sysPeMpiOp
static uint8_t g_sysPeStart[MAX_VCPU_SLOTS];                    // set at the doorbell, cleared by the PE's first block
static uint8_t g_sysPeFlushPend[MAX_THREADS];              // set at a continuation's ROI begin on its PE's thread
static uint64_t g_sysPeFlushCyc[MAX_THREADS];              // the launch's flush, walked at the doorbell, charged at the launching thread's next block
static uint64_t g_sysPeLaunchAt[MAX_VCPU_SLOTS];          // a timed launch's doorbell on the host's axis: the PE's start (0: none)
static std::atomic<uint64_t> g_sysPeStartSyncs{0}, g_sysPeStartSyncCyc{0};
static std::atomic<uint64_t> g_sysPeContFlushes{0};
static uint64_t g_sysPeStartCyc[MAX_VCPU_SLOTS];
static uint32_t g_sysPeLaunchOf[MAX_VCPU_SLOTS];
static uint8_t g_sysPeLive[MAX_VCPU_SLOTS];                     // launched and not ended yet (under the BQL)
static uint64_t g_sysPeStopPhase[MAX_VCPU_SLOTS];  // 0013: stop at the first block once zinfo->numPhases reaches it (0: none)
static std::atomic<uint32_t> g_sysPeStopsPending{0};
static uint64_t sysPeLaunchCycles() {
    if (!zinfo || !zinfo->launch.enabled) return 0;
    return (uint64_t)zinfo->launch.doorbellCycles + getBridgeLatency(zinfo->launch.cmdBytes) + getBridgeLatency(zinfo->launch.ackBytes);
}
static uint64_t sysFlushWalk(uint32_t tid, bool atRoiStart = false, uint32_t* fence = nullptr);
static uint32_t g_sysPeFence[MAX_VCPU_SLOTS];   // (1.13.2): its launch's flush fence, taken by the PE at its start
static std::atomic<uint64_t> g_sysPeFenced{0};
static void sysPeLaunch(int vcpu, unsigned ctx, unsigned first, unsigned n, uint64_t cr3) {
    PIMID_JITTER(PE_LAUNCH);
    const bool timed = sysTimedNow();
    const uint64_t lat = timed ? sysPeLaunchCycles() : 0;
    /* the coherence flush: walked here, at the doorbell, with its writebacks paced from the launching core's clock, as
     * SE mode flushes at the region's start before its PEs run; the PEs start after it (their start latency carries its
     * cycles), and the launching core pays it at its next block */
    uint64_t flushCyc = 0, launchAt = 0;
    uint32_t fence = 0;   // (1.13.2)
    if (timed && vcpu >= 0 && vcpu < MAX_VCPUS) {
        const uint32_t tid = vcpuToTid[vcpu];
        if (tid < MAX_THREADS && cores[tid]) {
            const uint64_t c = cores[tid]->getCycles() + g_sysPendCycles[tid];
            launchAt = std::max<uint64_t>(cores[tid]->pimidDeviceGrid() ? pimidDevToHost(c) : c, 1);
            flushCyc = sysFlushWalk(tid, false, &fence);
            g_sysPeFlushCyc[tid] += flushCyc;
            g_sysPeFlushes.fetch_add(1);
        }
    }
    const uint8_t la57 = (vcpu >= 0 && vcpu < MAX_VCPUS) ? g_sysCpu[vcpu].la57 : 0xff;
    const uint32_t k = g_sysPeLaunchN++;
    if (k < kSysPeLaunchRecs) g_sysPeLaunch[k] = SysPeLaunchRec{vcpu, ctx, first, n, 0, 0, UINT64_MAX, 0};
    g_sysPeLaunches.fetch_add(1);
    for (unsigned i = 0; i < n; i++) {
        const unsigned pe = first + i;
        if (pe >= MAX_VCPUS) continue;
        const uint32_t v = g_sysPeVcpu[pe];
        if (v >= MAX_VCPUS || !g_sysPeOfVcpu[v]) continue;
        g_sysCpu[v].cr3 = cr3;
        g_sysCpu[v].la57 = la57;
        {   SysMpiCpu& M = g_sysMpiCpu[v];   // a new run on the PE: no MPI window open
            M.win = M.rt = M.unpriced = 0;
            const uint32_t t = vcpuToTid[v];
            if (t < MAX_THREADS && cores[t]) cores[t]->pimidCommParked = false; }
        if (g_sysTlb) g_sysTlb[v].flushNonGlobal();
        g_sysPeLaunchOf[v] = k;
        g_sysPeLive[v] = 1;
        if (__atomic_exchange_n(&g_sysPeStopPhase[v], 0, __ATOMIC_ACQ_REL)) g_sysPeStopsPending.fetch_sub(1, std::memory_order_relaxed);
        g_sysPeStartCyc[v] = 0;
        g_sysPeStart[v] = 1;
        if (lat) { sysCharge(v, lat); g_sysPeLatCyc.fetch_add(lat); }
        if (flushCyc) sysCharge(v, flushCyc);
        g_sysPeFence[v] = fence;   // (1.13.2): the PE starts once the flush's writebacks are in their banks (sysPeBlock)
        g_sysPeStkWin[v] = SysPeStkWin{0, 0};   // (1.13.2): the launch's PE declares its own stack at its entry
        g_sysPeLaunchAt[v] = launchAt;
        /* the start reaches the PE as an interrupt: QEMU's wake hook (patch 0010) credits its join, as any woken CPU's */
        g_sysPeRuns.fetch_add(1);
    }
    if (timed && zinfo && zinfo->launch.enabled) {
        __sync_fetch_and_add(&zinfo->xing.h2dBytes, (uint64_t)zinfo->launch.cmdBytes);
        __sync_fetch_and_add(&zinfo->xing.d2hBytes, (uint64_t)zinfo->launch.ackBytes);
        __sync_fetch_and_add(&zinfo->xing.count, 2);
        __sync_fetch_and_add(&zinfo->launch.launchCount, 1);
        __sync_fetch_and_add(&zinfo->launch.launchCyclesCharged, lat);
    }
}
/* a ROI begin on a PE (a continuation: the serial or MPI kernel's region begins on its PE): the coherence flush SE mode
 * makes at the region's start, walked and charged on that PE at its next block, before the region's work */
/* (1.13.2): the PE's own stack (ZSIM_MAGIC_OP_SYS_PE_STACK), held until the PE's thread has its core */
static bool sysGuestRead16(uint64_t va, uint64_t r[2]);   // (1.13.2): defined with the MPI ops below
struct SysPeStack { uint64_t lo, hi; };
static SysPeStack g_sysPeStk[MAX_VCPU_SLOTS];
static std::atomic<uint64_t> g_sysPeStacks{0};
static void sysPeStackApply(unsigned vcpu, uint32_t tid) {
    SysPeStack& S = g_sysPeStk[vcpu];
    if (!S.hi || tid >= MAX_THREADS || !cores[tid]) return;
    /* a stack in the scratchpad: the core sees it at kSysStkWin (sysMemAccess); a stack in DRAM keeps its addresses */
    if (cores[tid]->spmStackInSpm()) {
        g_sysPeStkWin[vcpu] = SysPeStkWin{S.lo, S.hi};
        cores[tid]->spmClaimStack(kSysStkWin, kSysStkWin + (S.hi - S.lo));
    } else {
        g_sysPeStkWin[vcpu] = SysPeStkWin{0, 0};
    }
    S = SysPeStack{0, 0};
    g_sysPeStacks.fetch_add(1, std::memory_order_relaxed);
}
/* libpimid at a PE's entry: [lo, hi) is where this run's frames live (an OpenMP PE's block below its launch record, a
 * continuation's thread stack). A compute unit with a scratchpad keeps its stack there (pim.pe.stack auto or spm), as
 * user mode's PE claims the stack mapping under its stack pointer at roi_begin; otherwise its span is measured. */
static void sysPeStackOp(unsigned vcpu, uint32_t tid) {
    uint64_t a = 0, r[2] = {0, 0};
    if (vcpu >= MAX_VCPUS || !g_sysPeOfVcpu[vcpu] || tid >= MAX_THREADS) return;
    if (!readRdx(&a) || !a || !sysGuestRead16(a, r) || r[1] <= r[0]) return;
    g_sysPeStk[vcpu] = SysPeStack{r[0], r[1]};
    sysPeStackApply(vcpu, tid);
}
static void sysContFlushNote(unsigned int vcpu, uint32_t tid) {
    if (!g_sysMode || vcpu >= MAX_VCPUS || !g_sysPeOfVcpu[vcpu] || tid >= MAX_THREADS) return;
    g_sysPeFlushPend[tid] = 1;
}
/* ---- a fault ends the launch (QEMU patch 0013): its running PEs stop at a point the simulation fixes ----
 * The device stops the launch's halted PEs at once. A running PE is stopped by the plugin instead, in its own thread:
 * at its first block of the phase after the fault's (every thread has passed the phase barrier by then, so the stop
 * falls where the PE's own timing puts it, not where another thread's interrupt happens to catch it). */
static void (*g_sysPeStopFn)(unsigned) = nullptr;   // qemu_plugin_pimid_pe_stop
static std::atomic<uint64_t> g_sysPeStops{0};
static bool sysPeStopHook(unsigned vcpu, unsigned ctx) {
    (void)ctx;
    PIMID_JITTER(PE_STOP);
    if (!g_sysPeStopFn || !sysTimedNow() || vcpu >= MAX_VCPUS || !zinfo) return false;
    const uint32_t k = g_sysPeLaunchOf[vcpu];
    if (k >= kSysPeLaunchRecs || k >= g_sysPeLaunchN) return false;
    const SysPeLaunchRec& L = g_sysPeLaunch[k];
    const uint64_t at = zinfo->numPhases + 1;
    for (uint32_t i = 0; i < L.n; i++) {
        const uint32_t pe = L.first + i;
        if (pe >= MAX_VCPUS) continue;
        const uint32_t v = g_sysPeVcpu[pe];
        if (v >= MAX_VCPUS || v == vcpu || g_sysPeLaunchOf[v] != k || !g_sysPeLive[v]) continue;
        __atomic_store_n(&g_sysPeStopPhase[v], at, __ATOMIC_RELEASE);
        g_sysPeStopsPending.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}
static void sysSpmUnbind(unsigned vcpu, uint32_t tid);
static void sysPeExit(unsigned vcpu, unsigned pe, unsigned status, uint64_t rip) {
    (void)pe; (void)rip;
    PIMID_JITTER(PE_EXIT);
    t_sysPeFaultWake = 0;
    if (vcpu >= MAX_VCPUS) return;
    g_sysPeLive[vcpu] = 0;
    if (__atomic_exchange_n(&g_sysPeStopPhase[vcpu], 0, __ATOMIC_ACQ_REL)) g_sysPeStopsPending.fetch_sub(1, std::memory_order_relaxed);
    sysSpmUnbind(vcpu, vcpuToTid[vcpu]);
    const uint32_t k = g_sysPeLaunchOf[vcpu];
    if (status == 2) g_sysPeDone.fetch_add(1); else if (status == 4) g_sysPeAbort.fetch_add(1); else g_sysPeFault.fetch_add(1);
    if (k >= kSysPeLaunchRecs || k >= g_sysPeLaunchN) return;
    SysPeLaunchRec& L = g_sysPeLaunch[k];
    L.ended++;
    if (status != 2) L.faulted++;
    const uint32_t tid = vcpuToTid[vcpu];
    if (!g_sysPeStart[vcpu] && g_sysPeStartCyc[vcpu] && tid < MAX_THREADS && cores[tid]) {
        const uint64_t c = cores[tid]->getCycles();
        const uint64_t d = c > g_sysPeStartCyc[vcpu] ? c - g_sysPeStartCyc[vcpu] : 0;
        L.minCyc = std::min(L.minCyc, d);
        L.maxCyc = std::max(L.maxCyc, d);
    }
}
/* ---- the PE device's replayable page faults (QEMU patch 0013, faults: replay) ----
 * A PE that faults stalls on the faulting instruction and leaves its core. The device's record and interrupt cross
 * the bridge: a guest CPU the interrupt wakes takes it no earlier than the fault plus the report latency (its wake
 * time). The driver's service runs on the guest CPU as kernel code, timed. Its REPLAY write starts the PE again at the
 * writer's clock plus the replay latency: the stalled PE's time runs on to there. Times are on the host's axis; a PE
 * core on the device's grid converts (pimidHostToDev / pimidDevToHost). The host's exception cost the fault was charged as it was raised is taken
 * back: a PE enters no kernel, and the device's latencies price its fault. Latencies (sys.peFault): given, or from the
 * bridge model: the report is a 32-byte fault record and a 4-byte interrupt message crossing to the host, the replay
 * an 8-byte command crossing to the device. */
static std::atomic<uint64_t> g_sysPeFaults{0}, g_sysPeReplays{0}, g_sysPeStallCyc{0}, g_sysPeReplayWaitCyc{0},
    g_sysPeStalls{0};
static uint64_t g_sysPeFaultCyc[MAX_VCPU_SLOTS];             // a stalled PE's clock at its fault (0: not stalled)
static std::atomic<uint64_t> g_sysPeResumeAt[MAX_VCPU_SLOTS]; // a replayed PE runs again no earlier (0: none pending)
static std::atomic<uint8_t> g_sysPeResumed[MAX_VCPU_SLOTS];   // replayed, its first block not run yet
static uint64_t sysPeReportCycles() {
    if (!zinfo) return 0;
    if (zinfo->peFault.reportCycles >= 0) return (uint64_t)zinfo->peFault.reportCycles;
    return (uint64_t)getBridgeLatency(32) + getBridgeLatency(4);
}
static uint64_t sysPeReplayCycles() {
    if (!zinfo) return 0;
    if (zinfo->peFault.replayCycles >= 0) return (uint64_t)zinfo->peFault.replayCycles;
    return (uint64_t)getBridgeLatency(8);
}
/* QEMU: a PE stalls on a page fault (its thread, BQL held), before the device's interrupt */
static void sysPeFault(unsigned vcpu, unsigned pe, uint64_t addr, uint32_t error) {
    (void)pe; (void)addr; (void)error;
    g_sysPeFaults.fetch_add(1, std::memory_order_relaxed);
    t_sysPeFaultWake = 0;
    if (vcpu >= MAX_VCPUS) return;
    const uint32_t tid = vcpuToTid[vcpu];
    SysCpu& C = g_sysCpu[vcpu];
    if (C.excPending) {   // the exception callback (as the fault was raised) charged a host exception: taken back
        C.excPending = 0;
        if (in_roi.load(std::memory_order_relaxed) && !sysUntimed() && !pimidPostRoiFree() && tid < MAX_THREADS) {
            if (C.n[SYS_EV_EXC]) C.n[SYS_EV_EXC]--;
            const uint64_t c = g_sys.evCycles[SYS_EV_EXC];
            if (c && g_sysPendCycles[tid] >= c) { g_sysPendCycles[tid] -= c; C.n[SYS_CNT_CHARGED] -= c; }
        }
    }
    const uint32_t k = g_sysPeLaunchOf[vcpu];
    if (k < kSysPeLaunchRecs && k < g_sysPeLaunchN) g_sysPeLaunch[k].pageFaults++;
    if (!sysTimedNow() || tid >= MAX_THREADS || !cores[tid]) { g_sysPeFaultCyc[vcpu] = 0; return; }
    const uint64_t c0 = cores[tid]->getCycles() + g_sysPendCycles[tid];   // on the PE core's grid
    const uint64_t t0 = std::max<uint64_t>(cores[tid]->pimidDeviceGrid() ? pimidDevToHost(c0) : c0, 1);   // the host's axis
    g_sysPeFaultCyc[vcpu] = t0;
    t_sysPeFaultWake = t0 + sysPeReportCycles();
}
/* QEMU: REPLAY resumes the stalled PE pe_vcpu (the writer's thread, BQL held) */
static void sysPeReplay(int wvcpu, unsigned pevcpu, unsigned pe) {
    (void)pe;
    g_sysPeReplays.fetch_add(1, std::memory_order_relaxed);
    if (pevcpu >= MAX_VCPUS) return;
    uint64_t now = 0;
    if (sysTimedNow() && wvcpu >= 0 && (unsigned)wvcpu < MAX_VCPUS) {
        const uint32_t wt = vcpuToTid[wvcpu];
        if (wt < MAX_THREADS && cores[wt]) now = cores[wt]->getCycles() + g_sysPendCycles[wt];
    }
    g_sysPeResumeAt[pevcpu].store(now ? now + sysPeReplayCycles() : 0, std::memory_order_relaxed);
    g_sysPeResumed[pevcpu].store(1, std::memory_order_release);
}
/* a block about to run (system mode, a PE device present): a replayed PE joins its core and waits there until the
 * replay reaches it (at, on the host's axis; syncToWaker books the wait as waiting, not activity). A guest CPU woken by
 * a PE fault's interrupt takes it at the fault plus the report latency: the wake time (sysWake, applied at its join). */
static void sysPeFaultBlock(unsigned int vcpu_index, uint32_t tid) {
    if (vcpu_index >= MAX_VCPUS || tid >= MAX_THREADS) return;
    if (g_sysPeResumed[vcpu_index].load(std::memory_order_acquire)) {
        g_sysPeResumed[vcpu_index].store(0, std::memory_order_relaxed);
        t_sysPeFaultWake = 0;
        const uint64_t at = g_sysPeResumeAt[vcpu_index].exchange(0, std::memory_order_relaxed);
        const uint64_t t0 = g_sysPeFaultCyc[vcpu_index];
        g_sysPeFaultCyc[vcpu_index] = 0;
        if (!sysTimedNow()) return;
        if (!cores[tid] && fPtrs[tid].bblPtr == JoinBbl) Join(tid);
        if (!cores[tid]) return;
        const bool dev = cores[tid]->pimidDeviceGrid();
        if (at) {
            const uint64_t atCore = dev ? pimidHostToDev(at) : at,   // (1.14.27): an element's raw clock is the phase's; its wall-free clock leaves out the halt before its launch
                           cyc = dev ? cores[tid]->pimidRawCycle() + pimidHostToDev(g_sysPendCycles[tid]) : cores[tid]->getCycles() + g_sysPendCycles[tid];
            if (atCore > cyc) {
                const uint64_t sk = cores[tid]->syncToWaker(cores[tid]->pimidRawCycle() + (atCore - cyc));
                if (dev) sysElemAxis(getCid(tid));
                g_sysPeReplayWaitCyc.fetch_add(dev ? pimidDevToHost(sk) : sk, std::memory_order_relaxed);
            }
        }
        if (t0) {
            const uint64_t cc = cores[tid]->getCycles() + g_sysPendCycles[tid];
            const uint64_t c = dev ? pimidDevToHost(cc) : cc;
            const uint64_t d = c > t0 ? c - t0 : 0;
            g_sysPeStallCyc.fetch_add(d, std::memory_order_relaxed);
            g_sysPeStalls.fetch_add(1, std::memory_order_relaxed);
            const uint32_t k = g_sysPeLaunchOf[vcpu_index];
            if (k < kSysPeLaunchRecs && k < g_sysPeLaunchN) __sync_fetch_and_add(&g_sysPeLaunch[k].stallCyc, d);
        }
    }
}
/* system mode, before a block's pending cycles go to its core: a PE's first block after a launch records where its
 * run starts (the launch latency follows, pending); a launching thread pays the coherence flush */
static void sysSpmApply(unsigned vcpu, uint32_t tid);
static void sysPeBlock(unsigned int vcpu_index, uint32_t tid) {
    if (unlikely(g_sysPeFaults.load(std::memory_order_relaxed))) sysPeFaultBlock(vcpu_index, tid);
    if (unlikely(g_sysPeStopsPending.load(std::memory_order_relaxed)) && vcpu_index < MAX_VCPUS) {
        const uint64_t at = __atomic_load_n(&g_sysPeStopPhase[vcpu_index], __ATOMIC_ACQUIRE);
        if (at && zinfo->numPhases >= at) {   // the phase after the fault's: stop here (QEMU ends the PE at its next block)
            __atomic_store_n(&g_sysPeStopPhase[vcpu_index], 0, __ATOMIC_RELEASE);
            g_sysPeStopsPending.fetch_sub(1, std::memory_order_relaxed);
            g_sysPeStops.fetch_add(1, std::memory_order_relaxed);
            g_sysPeStopFn(vcpu_index);
        }
    }
    if (unlikely(g_sysSpmBind[vcpu_index].hi && !g_sysSpmBind[vcpu_index].onCore)) sysSpmApply(vcpu_index, tid);
    if (unlikely(g_sysPeStk[vcpu_index].hi)) sysPeStackApply(vcpu_index, tid);   // (1.13.2)
    if (g_sysPeStart[vcpu_index]) {
        g_sysPeStart[vcpu_index] = 0;
        /* a timed launch's PE starts at its doorbell's time on the launching core's clock, as a woken CPU resumes at the
         * time its interrupt was raised (the gap is waiting, not activity): its accesses then sit on the host's axis after
         * the launch, as SE mode's device axis starts at the doorbell; its start latency and the flush follow (pending) */
        const uint64_t at = g_sysPeLaunchAt[vcpu_index];
        g_sysPeLaunchAt[vcpu_index] = 0;
        if (at && tid < MAX_THREADS && sysTimedNow()) {
            if (!cores[tid] && fPtrs[tid].bblPtr == JoinBbl) Join(tid);
            if (cores[tid]) {
                const bool dev = cores[tid]->pimidDeviceGrid();
                const uint64_t atCore = dev ? pimidHostToDev(at) : at, cyc = dev ? cores[tid]->pimidRawCycle() : cores[tid]->getCycles();   // (1.14.27): as above
                if (atCore > cyc) {
                    const uint64_t sk = cores[tid]->syncToWaker(cores[tid]->pimidRawCycle() + (atCore - cyc));
                    if (dev) sysElemAxis(getCid(tid));
                    g_sysPeStartSyncs.fetch_add(1, std::memory_order_relaxed);
                    g_sysPeStartSyncCyc.fetch_add(dev ? pimidDevToHost(sk) : sk, std::memory_order_relaxed);
                }
            }
        }
        if (g_sysPeFence[vcpu_index] && tid < MAX_THREADS && cores[tid]) {   // (1.13.2): its launch's flush fence
            flushFenceCore(g_sysPeFence[vcpu_index], getCid(tid));
            g_sysPeFenced.fetch_add(1, std::memory_order_relaxed);
        }
        g_sysPeFence[vcpu_index] = 0;
        g_sysPeStartCyc[vcpu_index] = (tid < MAX_THREADS && cores[tid]) ? std::max<uint64_t>(cores[tid]->getCycles(), 1) : 0;
    }
    if (tid < MAX_THREADS && g_sysPeFlushCyc[tid]) {   // the launching core pays the flush walked at its doorbell
        const uint64_t fc = g_sysPeFlushCyc[tid];
        g_sysPeFlushCyc[tid] = 0;
        if (cores[tid]) {
            BblInfo* bbl = createSimpleBblInfo((uint32_t)std::min<uint64_t>(fc, 0xFFFFFFFFull), 0, true);   // an injected charge
            fPtrs[tid].bblPtr(tid, 0, bbl);
        }
    }
    if (tid < MAX_THREADS && g_sysPeFlushPend[tid] && sysTimedNow()) {   // a continuation's region begins on this PE: its flush, on the PE
        if (!cores[tid] && fPtrs[tid].bblPtr == JoinBbl) Join(tid);   // (a PE that began untimed takes its core at its first timed block)
        if (cores[tid]) {
            g_sysPeFlushPend[tid] = 0;
            uint32_t fence = 0;
            const uint64_t fc = sysFlushWalk(tid, true, &fence);
            sysCharge(tid, fc);   // host cycles: the PE's core takes the same time in its own (sysApplyPending)
            if (fence) {   // (1.13.2): the region's work waits for the flush's writebacks in their banks
                flushFenceCore(fence, getCid(tid));
                g_sysPeFenced.fetch_add(1, std::memory_order_relaxed);
            }
            g_sysPeFlushes.fetch_add(1);
            g_sysPeContFlushes.fetch_add(1);
        }
    }
}
static void sysPeReport(std::vector<std::string>& L) {
    const int n = g_sysPeN.load();
    if (!n) return;
    char b[640];
    std::string homes;
    for (int pe = 0; pe < n && pe < (int)MAX_VCPUS && pe < 16; pe++) {   // the first 16 homes
        char h[48];   // (the core recorded at the PE's start: the report runs at exit, the core list may be gone)
        snprintf(h, sizeof(h), "%s%d:%d", homes.empty() ? "" : " ", pe, g_sysPeHome[pe]);
        homes += h;
    }
    snprintf(b, sizeof(b), "[pe] PE device: %d PE CPUs (vCPUs %u-%u) on device cores (PE:core %s%s)", n,
             (unsigned)g_sysPeVcpu[0], (unsigned)g_sysPeVcpu[n - 1], homes.c_str(), n > 16 ? " ..." : "");
    L.push_back(b);
    snprintf(b, sizeof(b), "[pe] launches %lu, PE runs %lu: %lu ended at their exit, %lu faulted, %lu aborted; launch latency %lu host"
             " cycles charged on the PEs (%lu cycles of the device's clock), %lu coherence flushes on the launching cores",
             (unsigned long)g_sysPeLaunches.load(), (unsigned long)g_sysPeRuns.load(), (unsigned long)g_sysPeDone.load(),
             (unsigned long)g_sysPeFault.load(), (unsigned long)g_sysPeAbort.load(), (unsigned long)g_sysPeLatCyc.load(),
             (unsigned long)pimidHostToDev(g_sysPeLatCyc.load()), (unsigned long)g_sysPeFlushes.load());
    L.push_back(b);
    for (uint32_t k = 0; k < g_sysPeLaunchN && k < 16; k++) {
        const SysPeLaunchRec& R = g_sysPeLaunch[k];
        snprintf(b, sizeof(b), "[pe] launch %u: context %u, PEs %u-%u, from guest CPU %d; %u ended (%u faulted); PE cycles from the"
                 " first block to the end: %lu-%lu", k, R.ctx, R.first, R.first + R.n - 1, R.vcpu, R.ended, R.faulted,
                 (unsigned long)(R.minCyc == UINT64_MAX ? 0 : R.minCyc), (unsigned long)R.maxCyc);
        L.push_back(b);
    }
    if (g_sysPeLaunchN > 16) L.push_back("[pe] (later launches not listed)");
    if (g_sysPeStartSyncs.load())
        L.push_back("[pe] PE starts at their launch's doorbell time: " + std::to_string(g_sysPeStartSyncs.load()) + " (" +
                    std::to_string(g_sysPeStartSyncCyc.load()) + " host cycles of waiting before them)");
    if (g_sysPeStacks.load())
        L.push_back("[pe] PE stacks declared by libpimid at the PEs' entries: " + std::to_string(g_sysPeStacks.load()) +
                    " (each in its PE's scratchpad where pim.pe.stack puts it there)");
    if (g_sysPeFenced.load())
        L.push_back("[pe] PE starts behind a coherence-flush fence (their accesses wait until the flush's writebacks are in"
                    " their DRAM banks; the waits are in the replay's report): " + std::to_string(g_sysPeFenced.load()));
    if (g_sysPeContFlushes.load())
        L.push_back("[pe] of the coherence flushes, " + std::to_string(g_sysPeContFlushes.load()) + " at a region's start on its"
                    " PE (a continuation), charged on that PE before the region's work");
    if (g_sysPeStops.load()) {
        snprintf(b, sizeof(b), "[pe] %lu running PEs stopped after a fault ended their launch (at their first block of the"
                 " next phase)", (unsigned long)g_sysPeStops.load());
        L.push_back(b);
    }
    if (zinfo && (zinfo->peFault.replay || g_sysPeFaults.load())) {   // replay mode (QEMU patch 0013)
        const uint64_t nf = g_sysPeFaults.load(), ns = g_sysPeStalls.load(), st = g_sysPeStallCyc.load();
        snprintf(b, sizeof(b), "[pe] replayable page faults: %lu (ROI-timed stalls %lu), %lu PE replays; report latency %lu cycles,"
                 " replay latency %lu cycles%s; PE stall %lu cycles in all, %lu per timed stall (host cycles, from the fault"
                 " to the PE's next try); replayed PEs waited %lu cycles for their replay",
                 (unsigned long)nf, (unsigned long)ns, (unsigned long)g_sysPeReplays.load(), (unsigned long)sysPeReportCycles(),
                 (unsigned long)sysPeReplayCycles(),
                 (zinfo->peFault.reportCycles < 0 || zinfo->peFault.replayCycles < 0) ? " (from the bridge model)" : "",
                 (unsigned long)st, (unsigned long)(ns ? st / ns : 0), (unsigned long)g_sysPeReplayWaitCyc.load());
        L.push_back(b);
        for (uint32_t k = 0; k < g_sysPeLaunchN && k < 16; k++) {
            const SysPeLaunchRec& R = g_sysPeLaunch[k];
            if (!R.pageFaults) continue;
            snprintf(b, sizeof(b), "[pe] launch %u: %u page faults replayed or cancelled, PE stall cycles %lu", k, R.pageFaults,
                     (unsigned long)R.stallCyc);
            L.push_back(b);
        }
    }
    if (g_sysSpmBinds.load() || g_sysSpmRefused.load())
        L.push_back("[pe] scratchpads bound to PEs " + std::to_string(g_sysSpmBinds.load()) + " (refused " +
                    std::to_string(g_sysSpmRefused.load()) + "), DMA transfers " + std::to_string(g_sysSpmDmas.load()) + " (" +
                    std::to_string(g_sysSpmDmaBytes.load()) + " bytes)" +
                    (g_sysSpmPageIns.load() ? "; " + std::to_string(g_sysSpmPageIns.load()) +
                     " found a page of memory not present, which the PE brought in" : std::string()));
    {   const std::string pl = PEMemoryInterface::sysPathLine();   // where the PEs' accesses went (own unit / network)
        if (!pl.empty()) L.push_back(pl); }
    {   uint64_t im = 0, ho = 0, w = 0, rw = 0, rtw = 0, ev = 0, evc = 0, br = 0, brc = 0;
        for (unsigned v = 0; v < MAX_VCPUS; v++) {
            const SysMpiCpu& M = g_sysMpiCpu[v];
            im += M.imgAcc; ho += M.hostAcc; w += M.wins; rw += M.rewound; rtw += M.rtWins; ev += M.rtEv; evc += M.rtCyc; br += M.bars; brc += M.barCyc;
        }
        if (im || ho || w || rtw || ev || br) {
            snprintf(b, sizeof(b), "[pe] MPI library on the PEs, priced as in SE mode: %lu comm windows"
                     " and %lu runtime windows, %lu cycles of them rewound; %lu runtime events (%lu cycles); %lu barriers among the"
                     " PEs (%lu cycles); placed in the rank's PE: %lu accesses to the program's own data, %lu to its other data on"
                     " the host's memory node",
                     (unsigned long)w, (unsigned long)rtw, (unsigned long)rw, (unsigned long)ev, (unsigned long)evc,
                     (unsigned long)br, (unsigned long)brc, (unsigned long)im, (unsigned long)ho);
            L.push_back(b);
        }
    }
    if (g_sysPeMpiOps.load()) {
        snprintf(b, sizeof(b), "[pe] MPI on the PEs: %lu library ops, %lu messages sent, %lu received; %lu cycles of arrival and"
                 " barrier waits charged", (unsigned long)g_sysPeMpiOps.load(),
                 (unsigned long)g_sysPeMpiMsgs.load(), (unsigned long)g_sysPeMpiRecvs.load(),
                 (unsigned long)g_sysPeMpiWait.load());
        L.push_back(b);
    }
}

/* an exception or interrupt is delivered. QEMU reports an exception when it is raised (EXCEPTION) and again when it
 * is delivered (INTERRUPT); the delivery that follows a raise on the same CPU is not an interrupt. */
static void sysDiscontinuity(unsigned int vcpu_index, enum qemu_plugin_discon_type type, uint64_t, uint64_t, void*) {
    if (vcpu_index >= MAX_VCPUS) return;
    SysCpu& C = g_sysCpu[vcpu_index];
    const bool irq = (type & QEMU_PLUGIN_DISCON_INTERRUPT) != 0;
    if (!irq) C.excPending = 1;
    else if (C.excPending) { C.excPending = 0; if (sysTimedNow()) C.excDeliveries++; return; }
    if (!in_roi || sysUntimed() || pimidPostRoiFree()) return;
    const uint32_t tid = vcpuToTid[vcpu_index];
    if (tid == UNINITIALIZED_CID || tid >= MAX_THREADS) return;
    const int ev = irq ? SYS_EV_INT : SYS_EV_EXC;
    C.n[ev]++;
    const uint64_t c = g_sys.evCycles[ev];
    if (c) { sysCharge(tid, c); C.n[SYS_CNT_CHARGED] += c; }
}
/* the CPU's page-table root and paging depth (in a callback registered with QEMU_PLUGIN_CB_R_REGS) */
static void sysCrRefresh(unsigned vcpu, bool cr3too) {
    resolveRcxHandle();
    uint64_t v = 0;
    SysCpu& C = g_sysCpu[vcpu];
    if (cr3too && readGuestReg(g_sysCr3Reg.load(std::memory_order_acquire), &v)) C.cr3 = v;
    if (C.la57 > 1 && readGuestReg(g_sysCr4Reg.load(std::memory_order_acquire), &v)) C.la57 = (uint8_t)((v >> 12) & 1);
}
/* SYSCALL / SYSRET / IRET: the CPU's table root, learned once */
static void sysKernelEntry(unsigned int vcpu_index, void*) {
    if (vcpu_index < MAX_VCPUS && (!g_sysCpu[vcpu_index].cr3 || g_sysCpu[vcpu_index].la57 > 1)) sysCrRefresh(vcpu_index, true);
}
/* a context switch (os record context_switch): counted and charged like a delivered event, on the CPU that switches */
static SysCswitch g_sysCswitch[MAX_VCPU_SLOTS];   // per guest CPU, touched only on that CPU's thread
static void sysContextSwitch(unsigned vcpu_index) {
    if (!in_roi || sysUntimed() || pimidPostRoiFree()) return;
    const uint32_t tid = vcpuToTid[vcpu_index];
    if (tid == UNINITIALIZED_CID || tid >= MAX_THREADS) return;
    SysCpu& C = g_sysCpu[vcpu_index];
    C.n[SYS_EV_CSWITCH]++;
    const uint64_t c = g_sys.evCycles[SYS_EV_CSWITCH];
    if (c) { sysCharge(tid, c); C.n[SYS_CNT_CHARGED] += c; }
}
/* a wake-up (os record wake): counted on the woken CPU, its cost (event_cycles.wake; (1.14.0) with wake.by_halt plus
 * the halt-length table's extra for a halt of HALT_CYCLES) returned to the join that ends the halt, which adds it to the
 * wake time as waiting (Core::syncToWaker); runs on that CPU's thread */
static uint64_t sysWakeExit(uint32_t tid, uint64_t haltCycles) {
    if (!in_roi || sysUntimed() || pimidPostRoiFree() || tid >= MAX_THREADS) return 0;
    const uint32_t v = tidToVcpu[tid];
    if (v >= MAX_VCPUS) return 0;
    SysCpu& C = g_sysCpu[v];
    C.n[SYS_EV_WAKE]++;
    uint64_t c = g_sys.evCycles[SYS_EV_WAKE];
    if (g_sys.wakeByHalt) {   // (1.14.0)
        const uint64_t x = sysWakeByHaltCycles(g_sys, haltCycles, zinfo->freqMHz);
        c += x;
        g_sysWakeByHaltN.fetch_add(1, std::memory_order_relaxed); g_sysWakeByHaltCyc.fetch_add(x, std::memory_order_relaxed);
    }
    C.n[SYS_CNT_CHARGED] += c;
    return c;
}
/* MOV to CR3: every non-global TLB entry of the CPU goes (the model has no PCID); ud = the source register + 1, whose
 * value (the new root; the callback runs before the instruction) is read. A new root is a context switch. */
static void sysCr3Write(unsigned int vcpu_index, void* ud) {
    if (vcpu_index >= MAX_VCPUS) return;
    const uintptr_t r = (uintptr_t)ud;
    uint64_t v = 0;
    bool got = false;
    if (r && r <= 16 && ((g_sysTlb && g_sys.tlbReadLeafEntry) || g_sys.cswitchOn)) {
        resolveRcxHandle();
        got = readGuestReg(g_sysGpr[r - 1].load(std::memory_order_acquire), &v);
    }
    if (g_sysTlb) {
        g_sysTlb[vcpu_index].flushNonGlobal();
        if (sysTimedNow()) g_sysTlb[vcpu_index].nCr3++;
        if (r && g_sys.tlbReadLeafEntry) {
            g_sysCpu[vcpu_index].cr3 = got ? v : 0;
            sysCrRefresh(vcpu_index, false);
        }
    }
    if (g_sys.cswitchOn && got && g_sysCswitch[vcpu_index].note(v, g_sys.pti)) sysContextSwitch(vcpu_index);
}
/* INVLPG: one page goes; ud = SysInsn::invlpgOperand (base register | displacement << 8, 0xff: every non-global entry) */
static void sysInvlpg(unsigned int vcpu_index, void* ud) {
    if (!g_sysTlb || vcpu_index >= MAX_VCPUS) return;
    const uintptr_t u = (uintptr_t)ud;
    const unsigned reg = (unsigned)(u & 0xff);
    uint64_t base = 0;
    resolveRcxHandle();
    if (reg < 16 && readGuestReg(g_sysGpr[reg].load(std::memory_order_acquire), &base)) {
        g_sysTlb[vcpu_index].dropPage(base + (uint64_t)(int64_t)(int32_t)(uint32_t)(u >> 8));
        if (sysTimedNow()) g_sysTlb[vcpu_index].nInvlpg++;
    } else {
        g_sysTlb[vcpu_index].flushNonGlobal();
        if (sysTimedNow()) g_sysTlb[vcpu_index].nInvAll++;
    }
}
/* The running totals over the guest's CPUs, one line. */
static std::string sysCountText() {
    uint64_t s[SYS_CNT_N] = {};
    uint64_t l1 = 0, wk = 0;
    for (uint32_t v = 0; v < MAX_VCPUS; v++) {
        for (int k = 0; k < SYS_CNT_N; k++) s[k] += g_sysCpu[v].n[k];
        if (g_sysTlb) { l1 += g_sysTlb[v].nL1Miss; wk += g_sysTlb[v].nWalk; }
    }
    std::string o;
    char b[64];
    for (int k = 0; k < SYS_EV_N; k++) { snprintf(b, sizeof(b), " %s %lu", kSysEventName[k], (unsigned long)s[k]); o += b; }
    snprintf(b, sizeof(b), " blocks %lu", (unsigned long)s[SYS_CNT_BLOCKS]); o += b;
    snprintf(b, sizeof(b), " kernel_insns %lu", (unsigned long)s[SYS_CNT_KINSN]); o += b;
    snprintf(b, sizeof(b), " user_insns %lu", (unsigned long)s[SYS_CNT_UINSN]); o += b;
    snprintf(b, sizeof(b), " tlb_l1_misses %lu", (unsigned long)l1); o += b;
    snprintf(b, sizeof(b), " tlb_walks %lu", (unsigned long)wk); o += b;
    snprintf(b, sizeof(b), " event_cycles %lu", (unsigned long)s[SYS_CNT_CHARGED]); o += b;
    return o;
}
/* the guest's memory requests so far by NUMA node (zsim.h, GlobSimInfo::guestMem; counted at the host's memory side) */
static std::string sysGuestMemoryText() {
    const auto& g = zinfo->guestMem;
    char b[256];
    snprintf(b, sizeof(b), " node0_reads %lu node0_writes %lu node1_reads %lu node1_writes %lu",
             (unsigned long)g.rd[0], (unsigned long)g.wr[0], (unsigned long)g.rd[1], (unsigned long)g.wr[1]);
    return b;
}
/* at install: where the guest's two nodes are and what prices them */
static void sysGuestMemoryLayout() {
    const auto& g = zinfo->guestMem;
    char b[768], n0[96];
    if (g.node0Size > g.node0Low)
        snprintf(n0, sizeof(n0), "[0x0, 0x%lx) and [0x100000000, 0x%lx)", (unsigned long)g.node0Low,
                 (unsigned long)((1ull << 32) + g.node0Size - g.node0Low));
    else
        snprintf(n0, sizeof(n0), "[0x0, 0x%lx)", (unsigned long)g.node0Low);
    snprintf(b, sizeof(b), "[system] guest memory: node 0 at %s (%lu MiB) is the host's memory, with the guest CPUs: %s; node 1 at "
             "[0x%lx, 0x%lx) (%lu MiB) is the device's memory, without CPUs: %s; the guest kernel places the pages\n",
             n0, (unsigned long)(g.node0Size >> 20),
             g.shared ? "the host's share of the device's array (the host's interleave, the lowest pages of every unit)"
                      : "the declared host memory, on its own controller",
             (unsigned long)g.node1Base, (unsigned long)(g.node1Base + g.node1Size), (unsigned long)(g.node1Size >> 20),
             g.shared ? "the rest of the device's array (the device's address map: a block of frames in every unit), behind the host's controller"
                      : "the device's array (the device's address map), over the host-device link on the device's controller");
    qemu_plugin_outs(b);
}
/* the guest marker (magic op ZSIM_MAGIC_OP_SYS_MARK | id << 32): the running totals, to bracket one operation */
/* OS mode: the guest runner's close at the program's exit (ZSIM_MAGIC_OP_SYS_ROI_CLOSE). A program that exits inside its
 * region (it failed, or never reached roi_end) has its region closed there, a point of the guest's own instruction
 * stream, as its roi_end would; otherwise the statistics closed wherever QEMU stopped the guest CPUs at its shutdown, a
 * host-timed point. true: the region was open (the caller handles the op as roi_end). Nothing for a program that closed
 * its region or never opened one. */
static std::atomic<int> g_sysRoiClosedAtExit{0};
/* adaptive turns (run.untimed_turn_insns 0): the guest's ready point (its snapshot point, which /init passes in every
 * boot) ends the boot's long turns; the program's threads then advance in short turns, nearly together, until the ROI */
static void sysTurnAtReady() {
    static std::atomic<int> done{0};
    if (g_sys.untimedTurnInsns || !detsched::active() || done.exchange(1)) return;
    detsched::setTurn(g_sys.untimedTurnRun);
    char m[200];
    snprintf(m, sizeof(m), "[system] untimed turns of %lu instructions from the guest's ready point on (adaptive turns)\n",
             (unsigned long)g_sys.untimedTurnRun);
    qemu_plugin_outs(m);
}
static bool sysRoiCloseAtExit() {
    if (!in_roi.load() || pimidPostRoiFree()) return false;
    g_sysRoiClosedAtExit.store(1);
    qemu_plugin_outs("[system] the program ended inside its region of interest (it exited without roi_end): the region "
                     "closes at the program's exit, where the guest runner closed it\n");
    return true;
}
/* (1.14.26) the DRAM requests of each side so far, as the replayed controllers received them */
static std::string sysRequestText() {
    uint64_t d[4] = {0, 0, 0, 0}, h[4] = {0, 0, 0, 0};
    if (!zinfo->dramReplay) return std::string();
    zinfo->dramReplay->recTotals(d);
    if (zinfo->hostDramReplay && zinfo->hostDramReplay != zinfo->dramReplay) zinfo->hostDramReplay->recTotals(h);
    char b[256];
    snprintf(b, sizeof(b), " dram_host_reads %lu dram_host_writes %lu dram_pe_reads %lu dram_pe_writes %lu",
             (unsigned long)(d[0] + h[0]), (unsigned long)(d[1] + h[1]), (unsigned long)d[2], (unsigned long)d[3]);
    return b;
}
static void sysMark(unsigned vcpu, uint32_t tid, uint32_t id) {
    const uint64_t cyc = (tid < MAX_THREADS && cores[tid]) ? cores[tid]->pimidRawCycle() : 0;
    const std::string m = "[system] mark " + std::to_string(id) + " cpu " + std::to_string(vcpu) + " cycle " + std::to_string(cyc) + ":" + sysCountText()
                        + (zinfo->guestMem.on ? sysGuestMemoryText() : std::string()) + sysRequestText() + "\n";
    qemu_plugin_outs(m.c_str());
}
/* An MPI program whose ranks are processes (MPICH's mpiexec in the guest; the guest runner sets PIMID_SYS_MPI_PROCS):
 * each rank may mark its own region, and the run has one region across them. It begins at the first roi_begin and ends
 * at the roi_end that closes the last open region; the markers in between are counted, not acted on, so a later rank's
 * roi_begin does not restart the region and an earlier rank's roi_end does not end it. A marker after the region ended
 * is ignored. A program whose rank 0 alone marks has rank 0's region, as one process has; the other ranks run inside
 * it on their own CPUs. Other runs never reach this (g_sysMpiProcs 0). */
static uint32_t g_sysMpiProcs = 0;   // PIMID_SYS_MPI_PROCS: the program's processes (0: not a run of MPI processes)
static std::mutex g_sysRoiSpanMu;
static uint32_t g_sysRoiOpen = 0, g_sysRoiBegins = 0, g_sysRoiEnds = 0;
static bool g_sysRoiClosed = false;
static bool sysRoiSpanAbsorbs(unsigned vcpu, uint32_t opcode) {   // true: the marker is counted, not acted on
    if (!g_sysMpiProcs || (opcode != ZSIM_MAGIC_OP_ROI_BEGIN && opcode != ZSIM_MAGIC_OP_ROI_END)) return false;
    std::lock_guard<std::mutex> g(g_sysRoiSpanMu);
    const bool begin = (opcode == ZSIM_MAGIC_OP_ROI_BEGIN);
    char m[320];
    if (g_sysRoiClosed) {
        snprintf(m, sizeof(m), "[system] MPI ranks: roi_%s on CPU %u after the region ended: ignored\n", begin ? "begin" : "end", vcpu);
        qemu_plugin_outs(m);
        return true;
    }
    if (begin) {
        g_sysRoiBegins++;
        if (g_sysRoiOpen++ == 0) return false;   // the first: the region begins here
        snprintf(m, sizeof(m), "[system] MPI ranks: roi_begin on CPU %u inside the region (%u open): counted\n", vcpu, g_sysRoiOpen);
        qemu_plugin_outs(m);
        return true;
    }
    if (g_sysRoiOpen == 0) return false;   // an roi_end with no region open: as in a run of one process
    g_sysRoiEnds++;
    if (--g_sysRoiOpen > 0) {
        snprintf(m, sizeof(m), "[system] MPI ranks: roi_end on CPU %u (%u open): counted\n", vcpu, g_sysRoiOpen);
        qemu_plugin_outs(m);
        return true;
    }
    g_sysRoiClosed = true;
    snprintf(m, sizeof(m), "[system] MPI ranks: the region ends at this roi_end (CPU %u): %u roi_begin and %u roi_end markers"
             " of the program's %u ranks\n", vcpu, g_sysRoiBegins, g_sysRoiEnds, g_sysMpiProcs);
    qemu_plugin_outs(m);
    return false;
}
/* PIMID's in-guest runtime ops (message passing, scratchpad, runtime primitives: magic ops 2048-2068) hand the plugin
 * guest pointers that a user-mode run reads as its own addresses. Under a guest kernel they are not handled: the guest's
 * message keeps the answer it zeroed (no scratchpad, no runtime). Reported once per op. */
static std::atomic<uint64_t> g_sysRtOpsSeen{0};   // bit k: op 2048 + k reported
static inline bool isMpiMagicOp(uint64_t op);
static bool g_sysMpiNotice = false;   // the message-passing line was printed (its ranks are guest threads)
static void sysRuntimeOpIgnored(uint64_t op) {
    if (g_sysMpiNotice && isMpiMagicOp(op)) return;   // said once, at the start ([system] message passing)
    const uint32_t k = (uint32_t)(op & 0xFFFFFFFF) - 2048u;
    if (k < 64 && !(g_sysRtOpsSeen.fetch_or(1ull << k) & (1ull << k))) {
        char m[192];
        snprintf(m, sizeof(m), "[system] magic op %u (PIMID message passing / scratchpad / runtime primitive) is not handled under a guest kernel\n",
                 k + 2048u);
        qemu_plugin_outs(m);
    }
}
/* ==== end system mode (models) ==== */

static void mem_cb(unsigned int vcpu_index,
                   qemu_plugin_meminfo_t info,
                   uint64_t vaddr,
                   void *userdata) {
    if (unlikely(zinfo && zinfo->pagePlacementStandalone) && !zinfo->hierarchy.mpiNocBaselined) {
        uint64_t pa = 0;   // system mode: the page claimed is the guest-physical one
        if (!g_sysMode) pagePlaceClaim(vcpu_index, vaddr);   // (1.12.165)
        else if (!zinfo->guestMem.on && sysPhysOf(info, vaddr, &pa)) pagePlaceClaim(vcpu_index, pa);   // a guest kernel's NUMA layout: it placed the page
    }
    const uint8_t fk = flushTagKind(userdata);
    const uint32_t ntk = ntTagLog2(userdata);   // (1.14.27)
    if (g_sysWarmOn && sysUntimed()) { sysWarmMem(vcpu_index, info, vaddr, ntk ? (uint8_t)isaprofile::FK_CLFLUSHOPT : fk); return; }   // OS mode, roi_start: warm
    if (!in_roi || sysUntimed()) return;
    if (vcpu_index < MAX_VCPUS && vcpu_is_internal[vcpu_index]) return;
    if (g_sysDet && g_sysExclusive()) return;   // system mode: an instruction QEMU runs alone is untimed (see insn_exec_cb)
    if (g_sysMode && vcpu_index < MAX_VCPUS && !sysMemAccess(vcpu_index, info, &vaddr)) return;
    if (userdata == &rep_string_tag && vcpu_index < MAX_VCPUS && ++rep_mem_since_bbl[vcpu_index] > 2)
        panic("QEMU ran a REP string instruction for several iterations inside one block execution: this QEMU "
              "lacks external/qemu-patches/0001-i386-one-rep-iteration-per-block-with-plugins.patch "
              "(docs/build.md), without which a long memset or memcpy overflows the ZSim global heap");

    uint32_t tid = getOrAssignTid(vcpu_index);
    if (tid >= MAX_THREADS) return;
    ensureThreadInit(tid);

    /* (1.14.19) inside the PuM fallback loop's untimed window: place the page
     * (the arena's first touch must land in this PE's unit) but price and
     * record nothing; the PuM marker prices the command list instead. */
    if (pimid::pumEngine().emuActive() && zinfo->hierarchy.pumCommand) {
        if (zinfo->pagePlacementStandalone) pagePlaceClaim(vcpu_index, vaddr);
        return;
    }

    /* Inside an MPI comm window: skip counting the transport's own accesses
     * (keeps the core attached but the wall-clock poll invisible). */
    if (mpi_comm_window[tid].load(std::memory_order_acquire)) return;
    /* 1.12.18: runtime code is not executed on the PE (PIM runtime primitives) */
    if (g_rt.enabled && rtDropNow(tid)) { const uint32_t c = cids[tid]; if (c < MAX_THREADS) g_rtDropM[c]++; return; }
    if (unlikely(g_ffPreRoi)) {   // (1.13.3) the pre-ROI fast phase: no access is timed; warm feeds it functionally
        if (vcpu_index < MAX_VCPUS) in_zsim[vcpu_index] = true;
        if (unlikely(fk)) {
            if (!g_roiCold) ffWarmFlush(tid, vaddr, fk);
            if (vcpu_index < MAX_VCPUS) in_zsim[vcpu_index] = false;
            return;
        }
        const bool st = qemu_plugin_mem_is_store(info);
        ffPlace(tid, vaddr);   // the first-touch claim the access would make in its memory interface
        if (!g_roiCold && unlikely(ntk)) ffWarmFlush(tid, vaddr, isaprofile::FK_CLFLUSHOPT);   // (1.14.27): no cache keeps the line
        else if (!g_roiCold) ffWarmMem(tid, vaddr, st);
        if (g_lockSync) {   // the lock word's hand-off keeps the threads' clocks causal, as in a detailed run
            if (userdata == &lock_rmw_tag) lockRmw(tid, vaddr, info);
            else if (g_lockAny.load(std::memory_order_relaxed) && st) lockStore(tid, vaddr, info);
        }
        if (vcpu_index < MAX_VCPUS) in_zsim[vcpu_index] = false;
        return;
    }
    if (userdata == &rep_string_tag && vcpu_index < MAX_VCPUS) {   // (1.12.279): a REP string access, priced once per line
        const int k = qemu_plugin_mem_is_store(info) ? 1 : 0;
        const uint64_t ln = (vaddr >> lineBits) + 1;
        if (g_repLine[vcpu_index][k] == ln) { g_repLineHeld.fetch_add(1, std::memory_order_relaxed); return; }
        g_repLine[vcpu_index][k] = ln;
        g_repLinePriced.fetch_add(1, std::memory_order_relaxed);
        if (g_sysMode) g_sysCpu[vcpu_index].repHeld = 0;   // system mode: a new line, the next iteration retires
    }

    if (vcpu_index < MAX_VCPUS) in_zsim[vcpu_index] = true;
    if (unlikely(fk)) {
        if (g_sysMode && vcpu_index < MAX_VCPUS) {
            SysCpu& C = g_sysCpu[vcpu_index];
            if (C.walkLat) { sysCharge(tid, C.walkLat); C.walkLat = 0; C.walkSerial++; }
        }
        if (fPtrs[tid].flushPtr) fPtrs[tid].flushPtr(tid, vaddr, fk);
        if (vcpu_index < MAX_VCPUS) in_zsim[vcpu_index] = false;
        return;
    }
    if (g_sysMode && vcpu_index < MAX_VCPUS) sysWalkHandOff(vcpu_index, tid, info);   // the TLB miss of this access
    /* (1.14.15) count this callback for the PIMID_DEBUG_CHECKS aarch64 histogram,
     * at the same point the access reaches the core model. */
    if (unlikely(peIsA64MemDiag()) && userdata)
        a64dec::diag::mem(static_cast<a64dec::diag::Rec*>(userdata), qemu_plugin_mem_is_store(info));
    if (qemu_plugin_mem_is_store(info)) {
        fPtrs[tid].storePtr(tid, vaddr);
        if (unlikely(ntk) && fPtrs[tid].flushPtr) {   // (1.14.27): the store just recorded is a streaming store's
            const uint32_t as = qemu_plugin_mem_size_shift(info);
            const bool more = as < ntk && ((vaddr + (1ull << as)) & ((1ull << ntk) - 1)) != 0;   // the emulator splits a 32-byte store
            fPtrs[tid].flushPtr(tid, vaddr, (uint8_t)(0x80 | (more ? 0x10 : 0) | as));
        } else if (unlikely(g_storeSkip) && userdata != &rep_string_tag && fPtrs[tid].flushPtr) {   // (1.14.27): its size (a string instruction's store stands for its line)
            fPtrs[tid].flushPtr(tid, vaddr, (uint8_t)(kStoreSizeKind | (qemu_plugin_mem_size_shift(info) & 0xF)));
        }
    } else {
        fPtrs[tid].loadPtr(tid, vaddr);
    }
    if (g_lockSync) {   // 1.12.18 (model the lock word): after the access is timed
        if (userdata == &lock_rmw_tag) lockRmw(tid, vaddr, info);
        else if (g_lockAny.load(std::memory_order_relaxed) && qemu_plugin_mem_is_store(info)) lockStore(tid, vaddr, info);
    }
    if (vcpu_index < MAX_VCPUS) in_zsim[vcpu_index] = false;
}

/* (1.14.27) a software prefetch (system.hosts[].sw_prefetch: model): QEMU reports no access for it. Its address is computed from the
 * registers before the instruction runs and handed to the core; a page that is not mapped, and an operand that is not followed
 * (a segment base, a 32-bit address), give -1. In OS mode it looks its page up in the TLB, and walks, like a load. */
struct SwPfOp { x86dec::PfEa ea; uint64_t next; };
static void swPrefetchCb(unsigned int vcpu_index, void* ud) {
    if (!in_roi || sysUntimed() || g_sysWarmOn || unlikely(g_ffPreRoi) || vcpu_index >= MAX_VCPUS || vcpu_is_internal[vcpu_index]) return;
    if (g_sysDet && g_sysExclusive()) return;
    const uint32_t tid = getOrAssignTid(vcpu_index);
    if (tid >= MAX_THREADS) return;
    ensureThreadInit(tid);
    if ((pimid::pumEngine().emuActive() && zinfo->hierarchy.pumCommand) || mpi_comm_window[tid].load(std::memory_order_acquire) || (g_rt.enabled && rtDropNow(tid))) return;
    const SwPfOp* op = (const SwPfOp*)ud;
    uint64_t va = (uint64_t)(int64_t)op->ea.disp, r = 0;
    bool ok = op->ea.known;
    resolveRcxHandle();
    if (op->ea.rip) va += op->next;
    if (ok && op->ea.base >= 0) { ok = readGuestReg(g_sysGpr[op->ea.base].load(std::memory_order_acquire), &r); va += r; }
    if (ok && op->ea.index >= 0) { ok = readGuestReg(g_sysGpr[op->ea.index].load(std::memory_order_acquire), &r); va += r << op->ea.scale; }
    if (ok && g_sysMode) {
        uint64_t pa = 0;
        ok = qemu_plugin_translate_vaddr(va, &pa);
        OOOCore* oc = ok && g_sysTlb && cores[tid] && fPtrs[tid].type == FPTR_ANALYSIS ? cores[tid]->asOOOCore() : nullptr;
        bool walk = false;
        const uint32_t c = oc ? g_sysTlb[vcpu_index].access(va, false, &walk) : 0;
        if (c) oc->tlbMissNote(2, oc->pimidDeviceGrid() ? (uint32_t)pimidHostToDev(c) : c, walk, walk && g_sys.tlbReadLeafEntry ? sysPteAddr(vcpu_index, va) : 0, g_sys.tlbWalkers);
        va = pa;
    }
    else if (ok) {   // user mode: is the page there
        static thread_local GByteArray* b = nullptr;
        if (!b) b = g_byte_array_new();
        ok = qemu_plugin_read_memory_vaddr(va, b, 1);
    }
    in_zsim[vcpu_index] = true;
    if (fPtrs[tid].flushPtr) fPtrs[tid].flushPtr(tid, ok ? va : ~0ull, kSwPrefetchKind);
    in_zsim[vcpu_index] = false;
}

/* Move a thread to the given domain by leaving its current core and
 * re-initializing against the domain's core mask -- the exact sequence the
 * ROI/WORK offload handlers use inline, factored for the 1.8.4 lazy
 * window migration. */
static void migrateThreadToDomain(uint32_t tid, int domain) {
    thread_domain[tid].store(domain);
    if (thread_initialized[tid]) {
        uint32_t cid = cids[tid];
        if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
            /* (1.14.27): the core the thread leaves keeps its clock and no thread runs on it until one binds to it again (setCid): VACATED, as
             * for the other two moves. Left ACTIVE, the PE of an offload that had ended held the DRAM cut at its last clock while the host ran
             * on: no epoch folded and no balance was applied until the region's end (user mode). */
            if ((g_mpi_thread_mode || g_spCut) && cid < MAX_THREADS) g_coreRoiState[cid].store(3, std::memory_order_release);
            if (g_detOrder && detActive() && tid < MAX_THREADS) { if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1); }   // (1.12.123): its re-join is awaited
            zinfo->sched->leave(procIdx, tid, cid);
        }
        zinfo->sched->finish(procIdx, tid);
        thread_initialized[tid] = false;
        clearCid(tid);
    }
    ensureThreadInit(tid);
}

/* 1.8.4 concurrent-safe split of the above. detach runs under
 * g_migrateMutex (non-blocking bookkeeping only); the re-init -- which can
 * BLOCK on the scheduler's phase machinery -- must run OUTSIDE the lock, or
 * a barrier-release stampede deadlocks (one rank blocks in the join while
 * the phase system waits on ranks queued behind the mutex). */
static void detachThreadForMigration(uint32_t tid, int domain) {
    thread_domain[tid].store(domain);
    if (thread_initialized[tid]) {
        uint32_t cid = cids[tid];
        if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
            // The core being vacated keeps its cycle count but will never
            // advance again: no thread runs on it after this migration, so it
            // injects nothing further and its roiRel is final. Mark it EXITED
            // so it drops out of the consistent cut. Without this, a host core
            // that did ROI work before its rank migrated to the device stays
            // ACTIVE at a frozen roiRel and pins the cut forever: no record
            // bucket can then satisfy "whole bucket below the cut", folding
            // stops entirely, and the pending set grows without bound (observed
            // at 64M records and climbing, with the cut unchanged across 71k
            // phases). Set at the migration itself, a deterministic simulation
            // event, not by a wall-dependent advancement test.
            if ((g_mpi_thread_mode || g_spCut) && cid < MAX_THREADS)   // 1.12.18: single-process cut too
                g_coreRoiState[cid].store(3, std::memory_order_release);
            if (g_detOrder && detActive() && tid < MAX_THREADS) { if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1); }   // (1.12.123): its re-join is awaited
            zinfo->sched->leave(procIdx, tid, cid);
        }
        zinfo->sched->finish(procIdx, tid);
        thread_initialized[tid] = false;
        clearCid(tid);
    }
}

/**
 * Instruction execution callback -- called on first instruction of each TB.
 * Drives the BBL function pointer which triggers phase counting.
 */
static void insn_exec_cb_body(unsigned int vcpu_index, void *userdata);
/* system mode with QEMU patch 0010: the block callback parked (see "repeatable runs"), the untimed phase's schedule
 * before it, a block left before it runs when its code was flushed meanwhile (its callback then not repeated) */
static void insn_exec_cb(unsigned int vcpu_index, void *userdata) {
    if (!g_sysDet || vcpu_index >= MAX_VCPUS) { insn_exec_cb_body(vcpu_index, userdata); return; }
    const TbUserdata* tud = (const TbUserdata*)userdata;
    if (g_sysReplayTb[vcpu_index]) {
        /* the block left after a flush runs next (CF_NOIRQ): this callback is its, already done. Not matched by
         * address: a user block translated again may carry another process's virtual address (CF_PCREL) */
        g_sysReplayTb[vcpu_index] = 0;
        g_sysReplaySkips.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (g_sysExclusive()) { g_sysExclSkips.fetch_add(1, std::memory_order_relaxed); return; }   // an instruction QEMU runs alone: untimed
    sysAt(vcpu_index, 1);
    if (sysDetBlock(vcpu_index, tud->numInsns)) {   // the untimed schedule (it parks while the vCPU waits): leave the block
        g_sysRestartsEarly.fetch_add(1, std::memory_order_relaxed);
        g_sysRestart((int)tud->numInsns);
    }
    if (!in_roi.load(std::memory_order_relaxed) || sysUntimed() || pimidPostRoiFree()) {   // nothing simulated: no wait below
        insn_exec_cb_body(vcpu_index, userdata);
        return;
    }
    sysAt(vcpu_index, 2);
    g_sysPark(1);   // the timed phase: the simulator's waits (its turns, joins and phase barriers) are in the body
    sysAt(vcpu_index, 3);
    insn_exec_cb_body(vcpu_index, userdata);
    sysAt(vcpu_index, 4);
    if (g_sysPark(0)) { g_sysReplayTb[vcpu_index] = 1; g_sysRestart((int)tud->numInsns); }
    /* the ROI ended while this CPU waited in the simulator: it runs this block in its turn of the schedule after the
     * ROI (sysPostRoiBegin), not beside the others */
    if (g_sysPostRoiDet.load(std::memory_order_relaxed) && detsched::active() && detsched::block(vcpu_index, tud->numInsns))
        g_sysRestart((int)tud->numInsns);
}
static void insn_exec_cb_body(unsigned int vcpu_index, void *userdata) {
    if (unlikely(!g_guest_ran.load(std::memory_order_relaxed))) g_guest_ran.store(true);   // (1.12.115)
    if (vcpu_index < MAX_VCPUS) rep_mem_since_bbl[vcpu_index] = 0;
    if (vcpu_index < MAX_VCPUS) {   // (1.12.279): another block: the REP lines held for the previous one are released
        const uint64_t tb = ((TbUserdata*)userdata)->tbAddr;
        if (tb != g_repTb[vcpu_index]) { g_repTb[vcpu_index] = tb; g_repLine[vcpu_index][0] = g_repLine[vcpu_index][1] = 0; }
    }
    if (g_sysWarmOn && sysUntimed()) { sysWarmBlock(vcpu_index, (const TbUserdata*)userdata); return; }   // OS mode, roi_start: warm
    if (!in_roi || sysUntimed()) return;
    if (vcpu_index < MAX_VCPUS && vcpu_is_internal[vcpu_index]) return;

    TbUserdata* tud = (TbUserdata*)userdata;
    if (g_sysMode && vcpu_index < MAX_VCPUS && g_sys.repPerLine) {
        /* system mode, fast strings: an iteration of a REP string retires only when the previous one touched a new
         * cache line (mem_cb clears repHeld), one instruction per line; its accesses are still priced as before */
        SysCpu& C = g_sysCpu[vcpu_index];
        if (tud->sysRep) {
            if (C.repSeen == tud->tbAddr && C.repHeld) { C.repSkipped++; return; }
            C.repSeen = tud->tbAddr; C.repHeld = 1; C.repRetired++;
        } else C.repSeen = 0;
    }
    uint32_t tid = getOrAssignTid(vcpu_index);
    if (tid >= MAX_THREADS) return;

    /* 1.8.4 co-sim ROI window (defect #14): an MPI rank alive BEFORE the
     * window opened was born DOMAIN_HOST and cannot inherit the device
     * domain at birth the way OMP workers forked inside the ROI do. It
     * migrates ITSELF here, at its first BBL after the window opens.
     * Deterministic under the serial weave. */
    /* 1.11.94: the lazy migrate-in also runs
     * outside thread-MPI, for any thread alive when the ROI window opened
     * (g_roi_offload_window). An OpenMP worker does not pay its own
     * flush+launch: the offload is one kernel launch, charged once on the
     * opener in cosimRoiBeginOffload; and it is not counted in
     * g_deviceWorkers, which only the thread-MPI tail logic reads (OMP
     * workers born inside the window are not counted either). */
    if (unlikely(!g_mpi_thread_mode && g_roi_offload_window.load(std::memory_order_acquire) &&
                 g_cosim_mode && !g_cosim_no_offload &&
                 g_in_device_region.load(std::memory_order_acquire) &&
                 thread_domain[tid].load() == DOMAIN_HOST)) {
        /* (1.12.123) fixed thread order: a thread back from a syscall takes its turn
         * before it moves, so the move happens in turn order */
        if (g_detOrder && thread_initialized[tid] && fPtrs[tid].bblPtr == JoinBbl) Join(tid);
        {
            std::lock_guard<std::mutex> mig(g_migrateMutex);
            detachThreadForMigration(tid, DOMAIN_DEVICE);
        }
        ensureThreadInit(tid);  // device mask; may block: OUTSIDE the lock
        info("Thread %d: ROI window migrate-in (co-sim thread born before roi_begin)", tid);
    }
    if (unlikely(g_mpi_thread_mode && g_cosim_mode && !g_cosim_no_offload &&
                 (g_in_device_region.load(std::memory_order_acquire) ||
                  (g_roiClosing.load() && tid < MAX_THREADS && !g_rankEntered[tid])) &&   // (1.12.170): a late rank
                 thread_domain[tid].load() == DOMAIN_HOST)) {
        /* 1.8.5: per-rank flush+launch charges reinstated (mirrors the
         * entry-barrier leg). Charge on THIS rank's host core -- still
         * DOMAIN_HOST and scheduled (it has been feeding host BBLs, so it is
         * initialized) -- BEFORE the locked detach and OUTSIDE g_migrateMutex
         * (drainHostCharges can block the phase system, so it
         * must not run under the migrate mutex). */
        if (thread_initialized[tid]) {
            chargeCoherenceFlush(tid);   // PART A (1.7.2): Case-1 coherence flush
            chargeLaunchCost(tid);       // PART B (1.7.3): kernel launch cost
            drainHostCharges(tid);       // retire flush+launch onto the host timeline
            cosimLaunchNote(tid);        // (1.12.202): launch causality
        }
        {
            std::lock_guard<std::mutex> mig(g_migrateMutex);
            detachThreadForMigration(tid, DOMAIN_DEVICE);
            g_deviceWorkers.fetch_add(1);
            markRankEntered(tid);   // (1.12.170)
        }
        ensureThreadInit(tid);  // may block on the scheduler: OUTSIDE the lock
        info("Thread %d: ROI window migrate-in (co-sim MPI rank, flush+launch charged) [1.8.5]", tid);
    }

    ensureThreadInit(tid);
    if (unlikely(tid < MAX_THREADS && g_cosimLaunchPendHost[tid])) cosimLaunchApply(tid);   // (1.12.202): a start not yet applied

    /* Inside an MPI comm window: keep the core attached but do not count the
     * transport's own instructions (the wall-clock poll stays invisible). */
    if (mpi_comm_window[tid].load(std::memory_order_acquire)) return;

    /* 1.12.18: PIM runtime primitives. A block of
     * runtime code is not fed to the core; the thread stays attached. */
    if (g_rt.enabled) {
        if (vcpu_index < MAX_VCPUS) in_zsim[vcpu_index] = true;
        const bool drop = rtOnTb(tid, tud->rtRegion, tud->rtSym, tud->tbAddr);
        if (drop) {
            /* (1.12.161): counted inside the ROI only, as the dropped memory accesses are (mem_cb records nothing
             * outside it): the threads still running after the ROI's end added to the count until the statistics
             * were printed, a host-timed amount (2-16 instructions between two runs of one co-sim cell) */
            if (rtEnsureAttached(tid) && in_roi.load()) g_rtDropI[cids[tid]] += tud->numInsns;
            g_brPending[tid] = false;
            g_ctrlPending[tid] = 0;
        }
        if (vcpu_index < MAX_VCPUS) in_zsim[vcpu_index] = false;
        if (drop) return;
    }

    /* Dynamic opcode profiling (PIMID_OOO_DUMP): tally this TB's approx insns
     * weighted by execution count. Lock-free (per-TB array + atomic slots). */
    if (unlikely(g_ooo_dump)) {
        g_dumpTotalInsns.fetch_add(tud->numInsns, std::memory_order_relaxed);
        g_dumpApproxInsns.fetch_add(tud->numApproxKeys, std::memory_order_relaxed);
        for (uint32_t k = 0; k < tud->numApproxKeys; k++) {
            uint16_t key = tud->approxKeys[k];
            if (key < OOO_DUMP_SLOTS)
                g_dumpDyn[key].fetch_add(1, std::memory_order_relaxed);
        }
    }

    if (vcpu_index < MAX_VCPUS) in_zsim[vcpu_index] = true;
    /* Branch predictor feed: resolve the previous TB's conditional branch using
     * THIS TB's address as the real next-PC, then feed direction+targets to the
     * core BEFORE bbl() (bbl() consumes branchPc when timing the prev BBL). Only
     * OOO and (decode-enabled) in-order cores get branch callbacks, so
     * alu/null stay byte-identical.
     * NOTE: the OOO leg now also checks !g_ooo_decode_disabled -- a no-op today,
     * since endsInCondBranch is only ever set when decode ran for the TB, but it
     * keeps OOO's feed provably unchanged in mixed-core configs where the
     * in-order presence alone enables decode. */
    /* System mode: QEMU translates a user code page once for every virtual mapping of it (CF_PCREL), so tud's
     * addresses are those of the process that translated the block. A user block reads its instruction pointer
     * (exact at a block's start) and the addresses it feeds move by the difference, in whole pages: pcD. */
    uint64_t pcD = 0;
    if (g_sysMode && g_sys.runtimePc && !tud->sysKernel && vcpu_index < MAX_VCPUS) {
        SysCpu& C = g_sysCpu[vcpu_index];
        uint64_t rip = 0;
        resolveRcxHandle();
        if (readGuestReg(g_sysRipReg.load(std::memory_order_acquire), &rip)) {
            pcD = (rip - tud->tbAddr) & ~0xfffull;
            C.pcRead++;
            if (pcD) C.pcMoved++;
        } else C.pcFail++;
    }
    const uint64_t tbPc = tud->tbAddr + pcD;
    bool feedBranch = false;
    if (cores[tid]) {
        if (g_ooo_present && !g_ooo_nobranch && !g_ooo_decode_disabled &&
                cores[tid]->asOOOCore()) feedBranch = true;
        else if (g_inorder_present && !g_inorder_nobranch &&
                cores[tid]->asInOrderCore()) feedBranch = true;
    }
    if (feedBranch) {
        if (g_brPending[tid]) {
            bool taken = (tbPc == g_brTaken[tid]);
            if (unlikely(g_ffPreRoi)) {   // (1.13.3): the fast phase times no branch; warm feeds the predictors
                if (!g_roiCold) ffWarmBranch(tid, taken ? CF_COND_T : CF_COND_NT, g_brPc[tid], g_brTaken[tid], g_brFall[tid]);
            } else
            fPtrs[tid].branchPtr(tid, g_brPc[tid], taken ? 1 : 0,
                                 g_brTaken[tid], g_brFall[tid]);
            g_brDynCount.fetch_add(1, std::memory_order_relaxed);
        }
        /* Indirect/call/ret terminator of the previous TB: THIS TB's start is
         * its actual target. Feed as a CtrlFlowKind code (>= 2) through the
         * same branchPtr callback (BOOL carries the kind; takenNpc = resolved
         * target; notTakenNpc = call fall-through/return address). Routed via
         * fPtrs so unscheduled (nop/join) phases drop it exactly like the
         * conditional feed. */
        if (g_ctrlPending[tid]) {
            if (unlikely(g_ffPreRoi)) {   // (1.13.3), as above
                if (!g_roiCold) ffWarmBranch(tid, g_ctrlPending[tid], g_ctrlPc[tid], tbPc, g_ctrlRet[tid]);
            } else
            fPtrs[tid].branchPtr(tid, g_ctrlPc[tid], g_ctrlPending[tid],
                                 tbPc, g_ctrlRet[tid]);
            g_ctrlPending[tid] = 0;
        }
        if (tud->endsInCondBranch) {
            g_brPending[tid] = true;
            g_brPc[tid] = tud->brPc + pcD;
            g_brTaken[tid] = tud->brTakenTarget + pcD;
            g_brFall[tid] = tud->brFallthrough + pcD;
        } else {
            g_brPending[tid] = false;
        }
        if (tud->termKind) {
            g_ctrlPending[tid] = tud->termKind;
            g_ctrlPc[tid] = tud->termPc + pcD;
            g_ctrlRet[tid] = tud->termRetAddr + pcD;
        }
    }
    const bool roiStartAfter = tid < MAX_THREADS && g_rankRoiStart[tid] == 2 && fPtrs[tid].type != FPTR_NOP;   // (1.12.199): see g_rankRoiStart
    if (g_sysMode && vcpu_index < MAX_VCPUS) {
        /* system mode: the instruction TLB (an iTLB miss stalls the front end: core idle time), the counters, the
         * block's kernel-event cycles, then everything pending goes to the core before the block */
        SysCpu& C = g_sysCpu[vcpu_index];
        if (g_sysTlb) {
            bool walk = false;
            sysCharge(tid, g_sysTlb[vcpu_index].access(tbPc, true, &walk));
        }
        C.n[SYS_CNT_BLOCKS]++;
        C.n[tud->sysKernel ? SYS_CNT_KINSN : SYS_CNT_UINSN] += tud->numInsns;
        if (tud->sysEvAny) for (int k = 0; k < SYS_EV_N; k++) C.n[k] += tud->sysEv[k];
        if (tud->sysCost) { sysCharge(tid, tud->sysCost); C.n[SYS_CNT_CHARGED] += tud->sysCost; }
        if (unlikely(g_sysPeN.load(std::memory_order_relaxed))) sysPeBlock(vcpu_index, tid);
        sysApplyPending(tid);
    }
    if (unlikely(g_ffPreRoi)) {   // (1.13.3) the pre-ROI fast phase: the core counts the block at g_ffCpi cycles per instruction
        g_ffBlocks.fetch_add(1, std::memory_order_relaxed);
        g_ffInsns.fetch_add(tud->numInsns, std::memory_order_relaxed);
        if (!g_roiCold) ffWarmBlock(tid, tud);
    }
    /* (1.14.19) the PuM fallback loop's blocks are not charged when the
     * command model owns the operation: the marker prices the command list. */
    if (!(pimid::pumEngine().emuActive() && zinfo->hierarchy.pumCommand))
        fPtrs[tid].bblPtr(tid, g_sysMode ? tud->tbPhys : tud->tbAddr, tud->bblInfo);   // system mode: the fetch at the guest-physical address
    if (unlikely(roiStartAfter)) rankRoiStart(tid);   // (1.14.20) the rank's ROI starts once its core has timed the entry barrier's charge (see g_rankRoiStart)
    if (g_detQ && g_detOrder && detActive() && tid < MAX_THREADS) {   // (1.12.123): the turn ends after kDetTurnCycles
        const uint32_t cid = cids[tid];
        if (cid < zinfo->numCores && zinfo->cores[cid] && fPtrs[tid].bblPtr != JoinBbl) {
            Core* c = zinfo->cores[cid];
            if (g_detTurnEnd[tid] == 0) g_detTurnEnd[tid] = c->lockClock() + detQFor(c);   // (1.12.277)
            else if (c->lockClock() >= g_detTurnEnd[tid]) {
                detSettle();   // the threads this turn woke, created or moved join first, so they count below
                if (zinfo->sched->detOthersToRun()) zinfo->sched->detYield(procIdx, tid, cid);
                g_detTurnEnd[tid] = c->lockClock() + detQFor(c);   // (1.12.277)
            }
        }
    }
    if (vcpu_index < MAX_VCPUS) in_zsim[vcpu_index] = false;
}

/* (1.12.216) settle at the rendezvous: a rank waits for its settlement, taking the phase barriers without running */
static bool setHold(uint32_t tid, const std::function<bool()>& done) {
    if (done()) return true;
    if (tid >= MAX_THREADS || !thread_initialized[tid]) return false;
    if (fPtrs[tid].bblPtr == JoinBbl) Join(tid);   // back from a system call: on its core first
    const uint32_t cid = cids[tid];
    if (cid >= zinfo->numCores || !zinfo->cores[cid]) return false;
    while (!done()) {
        if (zinfo->terminationConditionMet || pimidPostRoiFree()) return false;
        zinfo->cores[cid]->heldPhase();
        g_setHeldN.fetch_add(1, std::memory_order_relaxed);
        if (TakeBarrier(tid, cid) != cid) return false;
    }
    return true;
}
static void setUnskip(uint32_t tid) {   // a rendezvous not settled: the entry reconciliation the rank left to it
    if (tid < MAX_THREADS && g_setSkipped[tid]) { g_setSkipped[tid] = false; recCommEntry(tid); }
}
/* MPI_ADVANCE of a barrier: 1 = settled (mv: the move to the settled release), 0 = the shim's release, -1 = nothing
 * (drop: the release is not used) */
static int setAdvance(uint32_t tid, int64_t& mv, bool drop) {
    const uint64_t k = g_rankBarGen[tid];
    SetBar* b = nullptr; size_t i = 0;
    {
        std::lock_guard<std::mutex> g(g_setMu);
        auto it = g_setBars.find(k);
        if (it != g_setBars.end())
            for (size_t j = 0; j < it->second.a.size(); j++)
                if (it->second.a[j].tid == tid && !it->second.a[j].advanced) { b = &it->second; i = j; break; }
    }
    auto leave = [&]() {   // this rank is done with the generation (b is not used after)
        std::lock_guard<std::mutex> g(g_setMu);
        SetArr& a = b->a[i];
        a.advanced = true;
        if (a.m.seq) g_setFrozen[a.core].store(0, std::memory_order_release);
        if (++b->advanced >= b->a.size()) g_setBars.erase(k);
    };
    if (!b) { if (!drop) setUnskip(tid); return drop ? -1 : 0; }
    if (drop) { leave(); g_setSkipped[tid] = false; return -1; }
    if (!b->ok) { leave(); setUnskip(tid); g_setUnsettled++; return 0; }
    const bool ok = setHold(tid, [&]() { std::lock_guard<std::mutex> g(g_setMu); return b->done; });
    SetArr a; uint64_t rel = 0;
    { std::lock_guard<std::mutex> g(g_setMu); a = b->a[i]; rel = b->rel; }
    leave();
    if (!ok) return -1;
    setDiagNote(zinfo->dramReplay, a.core, a.m.seq, a.adj);   // (1.14.0)
    zinfo->dramReplay->settleApply(a.core, a.adj);
    g_setSkipped[tid] = false;
    mv = (int64_t)rel - (int64_t)roiRelCycles(tid);
    return 1;
}
/* MPI_RECV: the sender's mark, and the receive's own; nullptr = not settled (the entry reconciliation it left is taken
 * now) */
static SetMsg* setRecvOpen(uint32_t tid, uint32_t src, uint32_t dst, uint64_t sendTime) {
    SetSend s; bool found = false;
    std::unique_lock<std::mutex> g(g_setMu);
    auto it = g_setSends.find(std::make_pair(src, dst));
    if (it != g_setSends.end()) {
        for (auto e = it->second.begin(); e != it->second.end(); ++e)
            if (e->t == sendTime) { s = *e; it->second.erase(e); found = true; break; }
        if (it->second.empty()) g_setSends.erase(it);
    }
    if (!setEligible(tid)) {
        if (found && s.ok) setCloseSend(s.core, s.m.seq);
        g.unlock();
        setUnskip(tid);
        return nullptr;
    }
    const uint32_t c = cids[tid];
    SetMsg& m = g_setMsgs[++g_setMsgSeq];
    m.id = g_setMsgSeq; m.tid = tid; m.core = c; m.room = setRoom(tid);
    m.m = zinfo->dramReplay->settleMark(c, cutAxisClock(c));
    if (found && s.ok) { m.hasS = true; m.sCore = s.core; m.sRoom = s.room; m.sm = s.m; }
    m.lim = std::max(m.m.maxS, m.hasS ? m.sm.maxS : 0);
    g_setFrozen[c].store(1, std::memory_order_release);
    return &m;
}
/* the receive waits for its settlement: 1 = settled (mv: the move to the later of the settled arrival and the rank's
 * own settled clock), -1 = nothing */
static int setRecvWait(uint32_t tid, SetMsg* m, uint64_t arrival, uint64_t cur, uint32_t sFreq, int64_t& mv) {
    { std::lock_guard<std::mutex> g(g_setMu); m->arr = arrival; m->cur = cur; m->sFreq = sFreq; }
    const bool ok = setHold(tid, [&]() { std::lock_guard<std::mutex> g(g_setMu); return m->done; });
    SetMsg x;
    {
        std::lock_guard<std::mutex> g(g_setMu);
        x = *m;
        if (x.hasS) setCloseSend(x.sCore, x.sm.seq);
        g_setFrozen[x.core].store(0, std::memory_order_release);
        g_setMsgs.erase(x.id);
    }
    if (!ok) return -1;
    int64_t adjS = 0, adjR = 0;
    const int64_t res = setRecvAt(x, adjS, adjR);
    setDiagNote(zinfo->dramReplay, x.core, x.m.seq, adjR);   // (1.14.0)
    zinfo->dramReplay->settleApply(x.core, adjR);
    g_setSkipped[tid] = false;
    {
        std::lock_guard<std::mutex> g(g_setMu);
        if (adjS > 0) g_setMoveLater += (double)adjS; else g_setMoveEarlier += (double)(-adjS);
    }
    mv = res - (int64_t)roiRelCycles(tid);
    return 1;
}

/* An MPI message's latency over the device: the PE-to-PE hierarchy path and the NoC (Garnet, when configured). The
 * sender's call injects the message's packets; the receiver's prices the same path (see below). Shared by SE mode
 * (handleMpiMagicOp) and OS mode's ranks on the PEs (sysPeMpiOp). */
struct MpiMsg { uint32_t src_pe, dst_pe; uint64_t msg_size; };
static void mpiMessageLatency(uint32_t tid, const MpiMsg& params, bool isRecv, uint32_t& hierLat, uint32_t& nocLat) {
    if (g_mpi_thread_mode && !g_sysMode)   // (1.13.2): the guard (a host rank of a no-offload run in particular)
        panic("[mpi] thread %u: a thread-mode message priced by the device network's message latency; since 1.13.2 a "
              "message's cost is its lines (the one-copy transport), and a host rank's reaches no device network", tid);
    /* 1. Hierarchy latency (PE-to-PE LCA routing with M:N mapping) */
    hierLat = 0;
    if (zinfo->hierarchy.enabled) {
        hierLat = (uint32_t)computePEtoPELatency(
            params.src_pe, params.dst_pe,
            zinfo->hierarchy.levelLatency, zinfo->hierarchy.bridgeLatency,
            zinfo->hierarchy.placementLevel, zinfo->hierarchy.subarraysPerBank,
            zinfo->hierarchy.banksPerBG, zinfo->hierarchy.bgPerChip,
            zinfo->hierarchy.peMemMapSize > 0 ? zinfo->hierarchy.peMemMapOffsets : nullptr,
            zinfo->hierarchy.peMemMapSize > 0 ? zinfo->hierarchy.peMemMapData : nullptr,
            zinfo->hierarchy.peMemMapSize,
            zinfo->hierarchy.connectionMode,
            zinfo->hierarchy.localLinkLatency,
            zinfo->hierarchy.chipsPerRank,
            zinfo->hierarchy.ranksPerChannel);
    }

    /* 2. NoC latency (if Garnet is available)
     *
     * 1.11.97: ONE MESSAGE IS INJECTED ONCE,
     * BY ITS SENDER. Both libpimid_mpi timing ops reach this point for every
     * message -- MPI_SEND from the sending rank, MPI_RECV from the receiving
     * rank -- and both used to put the message's ceil(size/64) packets on the
     * device NoC (thread mode: recordBatchAccess into the batch replay;
     * process mode: live accessNetwork). Every MPI message was therefore
     * charged twice: twice the packets, flits, router traversals and NoC
     * energy. Physically the bytes cross the fabric once, launched by the
     * sender's NI, so the sender injects; the receiver only PRICES the same
     * path to place its rendezvous arrival (send_time + contend_wait + hier
     * + noc) and injects nothing. The shared shm log below was already
     * sender-only (one publication per message); this makes the device NoC
     * agree with it.
     *   thread mode (detailed): the receiver skips recordBatchAccess and
     *     keeps the deterministic RTT probe, the same pricing the sender
     *     uses, so its arrival time is unchanged. Its probe is forced
     *     uncounted; the SENDER's probe still follows the htree-9 knob
     *     PIMID_NOC_PROBE_UNCOUNTED (counted by default).
     *   analytic NoC: the receiver reads the sender-cached getRTT value
     *     through getRTTAnalyticUncounted (same RTT, no packet counted).
     *   process mode (detailed, live): the receiver prices each packet with
     *     the uncounted analytic one-way latency instead of a live
     *     injection; its rank-local network carries only what that rank
     *     sent. Its arrival is now zero-contention analytic where it used to
     *     be its own (second) live injection. Process mode is the per-rank
     *     trace-gen path only; thread mode is the exec-method MPI model. */
    nocLat = 0;
    if (zinfo->garnetNetwork) {
        GarnetNetwork* gn = zinfo->garnetNetwork;
        /* (1.12.246): on a flat fabric (shared I/O) an element sits at its home unit's node */
        const bool flatNodes = gn->isFlatTopology() && zinfo->hierarchy.connectionMode == 0;
        auto homeNode = [&](uint32_t pe) -> uint32_t {
            if (flatNodes && pe < zinfo->hierarchy.peMemMapSize) {
                const uint32_t off = zinfo->hierarchy.peMemMapOffsets[pe];
                if (off < 4096) return zinfo->hierarchy.peMemMapData[off];
            }
            return pe;
        };
        uint32_t srcNode = homeNode(params.src_pe) % gn->getNumNodes();
        uint32_t dstNode = homeNode(params.dst_pe) % gn->getNumNodes();

        if (gn->isCycleAccurate() && g_mpi_thread_mode) {
            /* 1.6 thread mode: DETERMINISTIC message path. Live accessNetwork
             * injection is order-sensitive (persistent garnetTick_/in-flight
             * state means each RTT depends on the wall interleaving of the 16
             * rank threads). Instead the message's cache-line packets go into
             * the SAME phase-sorted batch replay every memory access uses (so
             * they physically contend, deterministically), and the charged
             * latency comes from the batch-smoothed RTT -- a pure function of
             * the deterministic batch history. Same modeling contract as OMP. */
            uint32_t pl = pimidEpochPl() > 0 ? pimidEpochPl() : 10000;   // (1.12.283): the device's epoch
            uint64_t coreCyc = cores[tid] ? cores[tid]->getCycles() : 0;
            uint64_t stamp = (uint64_t)zinfo->numPhases * pl + (coreCyc % pl);
            uint32_t numPackets = std::max(1u, (uint32_t)((params.msg_size + 63) / 64));
            if (!isRecv)   // 1.11.97 (plugin-6): sender-side injection only
                for (uint32_t p = 0; p < numPackets; p++)
                    gn->recordBatchAccess(srcNode, dstNode, stamp + p);
            /* Deterministic pricing: static analytic RTT only (the EWMA
             * read is wall-order-dependent; see pe_memory_interface).
             * 1.11.94: this is a PROBE -- the
             * message is already counted by the replay above. getRTTProbe
             * counts nothing under PIMID_NOC_PROBE_UNCOUNTED=1 and is
             * getRTT otherwise (the 1.11.93 default). */
            /* 1.11.97 (plugin-6): the receiver's probe is always uncounted. */
            uint32_t rtt = gn->getRTTProbe(
                std::to_string(flatNodes ? srcNode : params.src_pe).c_str(),
                std::to_string(flatNodes ? dstNode : params.dst_pe).c_str(),
                /*uncounted=*/isRecv);
            nocLat = rtt + (uint32_t)((params.msg_size / 64) * 2);
        } else if (gn->isCycleAccurate()) {
            /* One shared cycle-accurate Garnet network for all PEs/ranks. */
            GarnetNetwork* anet = gn;
            /* Direct Garnet injection -- real traffic with real contention.
             * Each packet represents a cache-line (64B) transfer.
             * Large messages inject multiple packets sequentially. */
            uint64_t issueTime = gem5::curTickRef();
            uint32_t numPackets = std::max(1u, (uint32_t)((params.msg_size + 63) / 64));
            uint32_t totalOneWay = 0;
            for (uint32_t p = 0; p < numPackets; p++) {
                /* 1.11.97 (plugin-6): the receiver prices, it does not inject. */
                uint32_t oneWay = isRecv
                    ? anet->analyticalOneWayUncounted(srcNode, dstNode)
                    : anet->accessNetwork(srcNode, dstNode,
                                          issueTime + totalOneWay);
                totalOneWay += oneWay;
            }
            nocLat = 2 * totalOneWay;  /* RTT */
        } else {
            /* Simple mode: analytical RTT with message size scaling.
             * 1.11.97 (plugin-6): getRTT counts one packet per call, so the
             * receiver reads the sender-cached RTT uncounted instead. */
            {   /* (1.12.234): the message's packets are priced at the tree levels they cross */
                static std::once_flag msgWalkOnce;
                std::call_once(msgWalkOnce, [gn] { gn->setMsgTierWalk(&msgTierWalk); });
            }
            nocLat = isRecv
                ? gn->getRTTAnalyticUncounted(
                      std::to_string(params.src_pe).c_str(),
                      std::to_string(params.dst_pe).c_str())
                : gn->getRTTMessage(   /* (1.12.234): every message's packets counted; the RTT is getRTT's */
                      std::to_string(params.src_pe).c_str(),
                      std::to_string(params.dst_pe).c_str(),
                      std::max(1u, (uint32_t)((params.msg_size + 63) / 64)));
            if (params.msg_size > 64) {
                nocLat += (uint32_t)((params.msg_size / 64) * 2);
            }
        }
    }
}

/**
 * Handle an MPI magic op for the given thread.
 * Computes NoC + hierarchy latency and injects it as a synthetic BBL.
 */
/* ==== (1.13.2) the one-copy message transport (pimid_mpi.cpp, thread mode: SE mode; OS mode in sysMpiOp) ====
 * A message moves once, from the sender's memory to the receiver's, over the device's own datapaths. Each rank owns an
 * endpoint in its PE's memory (MPI_PLACE): a ring of header lines per source and a FIN line per peer. A message of at
 * most 32 bytes rides in its header line; a larger one is pulled by the receiver, which then writes a FIN line back to
 * the sender. On a PE whose type has a message engine (pim.pe.mpi_copy: engine, the scratchpad's DMA engine) the engine
 * writes the header and FIN lines and makes the copies (MPI_ENGINE, ALUCore::mpiEngine); on any other PE the library's
 * fixed 8-byte-word copy loop does, executed and priced as the PE's own accesses; a host rank copies a message twice
 * through host memory (its caches) and writes the header with its own stores. SEND and RECV are the rendezvous markers
 * (handleMpiMagicOp): no latency of their own. A receive from any source is decided by the stamps (MPI_ANYSRC). */
static const uint32_t kMpiFinKey = 1u << 20;   // a FIN's channel in the cut's and the settlement's queues: source + this
enum : uint32_t { kMpiFlagFin = 1, kMpiFlagInline = 2, kMpiFlagPull = 4, kMpiFlagHost = 8, kMpiFlagPeLoop = 16 };
static uint32_t g_mpiRankTid[GlobSimInfo::kMaxMpiPlaceRanks];            // rank -> its thread + 1 (0: not placed)
static PEMemoryInterface* g_mpiRankMi[GlobSimInfo::kMaxMpiPlaceRanks];   // rank -> its PE's memory interface (null: a host rank)
static std::mutex g_mpiPlaceMu;
enum { MTX_DATA, MTX_INLINE, MTX_PULL, MTX_ENGINE, MTX_PELOOP, MTX_HOST, MTX_FIN, MTX_ENG_LINE, MTX_ENG_PULL, MTX_ENG_LOCAL,
       MTX_ENG_BYTES, MTX_ENG_UNPRICED, MTX_ANY_PICK, MTX_ANY_WAIT, MTX_N };
static std::atomic<uint64_t> g_mpiTx[MTX_N];
static void mpiTxCount(uint32_t f) {
    if (f & kMpiFlagFin) { g_mpiTx[MTX_FIN]++; return; }
    g_mpiTx[MTX_DATA]++;
    g_mpiTx[(f & kMpiFlagInline) ? MTX_INLINE : MTX_PULL]++;
    g_mpiTx[(f & kMpiFlagHost) ? MTX_HOST : (f & kMpiFlagPeLoop) ? MTX_PELOOP : MTX_ENGINE]++;
}
static void mpiTxReport() {
    if (!g_mpiTx[MTX_DATA].load() && !g_mpiTx[MTX_ENG_LINE].load()) return;
    info("[mpi] one-copy transport: %lu messages (%lu inline, %lu pulled; sent by message engines %lu, PE copy loops %lu, "
         "host ranks %lu), %lu FIN lines; message-engine commands: %lu line writes, %lu pulls, %lu local copies, %lu bytes, "
         "%lu not priced (off a PE or after the ROI); MPI_ANY_SOURCE: %lu receives decided, %lu asks deferred",
         (unsigned long)g_mpiTx[MTX_DATA].load(), (unsigned long)g_mpiTx[MTX_INLINE].load(), (unsigned long)g_mpiTx[MTX_PULL].load(),
         (unsigned long)g_mpiTx[MTX_ENGINE].load(), (unsigned long)g_mpiTx[MTX_PELOOP].load(), (unsigned long)g_mpiTx[MTX_HOST].load(),
         (unsigned long)g_mpiTx[MTX_FIN].load(), (unsigned long)g_mpiTx[MTX_ENG_LINE].load(), (unsigned long)g_mpiTx[MTX_ENG_PULL].load(),
         (unsigned long)g_mpiTx[MTX_ENG_LOCAL].load(), (unsigned long)g_mpiTx[MTX_ENG_BYTES].load(),
         (unsigned long)g_mpiTx[MTX_ENG_UNPRICED].load(), (unsigned long)g_mpiTx[MTX_ANY_PICK].load(),
         (unsigned long)g_mpiTx[MTX_ANY_WAIT].load());
}
/* the memory interface of PE cid: an ALU element's own; a cache-based element's home (HomeRoutedMemory) */
static PEMemoryInterface* mpiHomeMi(uint32_t cid) {
    if (!zinfo || cid >= zinfo->numCores || !zinfo->cores[cid]) return nullptr;
    if (PEMemoryInterface* m = zinfo->cores[cid]->firstTouchMI()) return m;
    if (!zinfo->peMiN || (g_cosim_mode && !zinfo->cores[cid]->pimidCacheDevice)) return nullptr;
    uint32_t first = 0;
    (void)pimidDeviceNodeCore(cid, &first);
    const uint32_t el = cid >= first ? cid - first : cid;
    const uint32_t ppm = std::max(zinfo->hierarchy.pesPerMC, 1u);
    return (PEMemoryInterface*)zinfo->peMiList[(el / ppm) % zinfo->peMiN];
}
/* the PE a rank's thread runs on, or will run on in an offloading co-simulation: its pinned home (vcpu mod the device's
 * PEs, deviceMaskFor); ~0u: none (a host rank of a no-offload run, or homes not pinned) */
static uint32_t mpiRankPe(uint32_t tid) {
    if (tid >= MAX_THREADS || (g_cosim_mode && g_cosim_no_offload)) return ~0u;
    if (g_pin_device_homes && !device_core_list.empty() && tidToVcpu[tid] != UNINITIALIZED_CID)
        return device_core_list[tidToVcpu[tid] % (uint32_t)device_core_list.size()];
    if (!g_cosim_mode && cids[tid] < zinfo->numCores) return cids[tid];
    return ~0u;
}
struct MpiPlaceMsg  { uint64_t base, slice, nranks, rank; };
struct MpiEngineMsg { uint64_t kind, peer, dst, src, bytes, desc, ret, missing; };
struct MpiOwnerMsg  { uint64_t rank1, lo, hi; };
struct MpiQueryMsg  { uint64_t onPe, copy, sim; };
struct MpiAnyMsg    { uint64_t rank; int64_t ret; };
/* MPI_PLACE, each rank's thread before its program starts (pimid_mpi.cpp's harness): the endpoints' region (the same
 * from every rank) and the rank's own slice, placed in the memory of the PE that runs the rank */
static void mpiPlaceOp(uint32_t tid, const MpiPlaceMsg& m) {
    if (m.rank >= GlobSimInfo::kMaxMpiPlaceRanks || m.nranks > GlobSimInfo::kMaxMpiPlaceRanks || m.rank >= m.nranks ||
        !m.slice || (m.slice & 4095) || (m.base & 4095))
        panic("[mpi] MPI_PLACE {0x%lx, %lu, %lu ranks, rank %lu}: not an endpoint region (at most %u ranks, page-aligned)",
              (unsigned long)m.base, (unsigned long)m.slice, (unsigned long)m.nranks, (unsigned long)m.rank,
              GlobSimInfo::kMaxMpiPlaceRanks);
    {
        std::lock_guard<std::mutex> g(g_mpiPlaceMu);
        if (!zinfo->mpiPlaceSlice) {
            zinfo->mpiPlaceLo = m.base;
            zinfo->mpiPlaceHi = m.base + m.slice * m.nranks;
            __sync_synchronize();
            zinfo->mpiPlaceSlice = m.slice;
            info("[mpi] one-copy transport: endpoints [0x%lx, 0x%lx), %lu ranks of %lu bytes", (unsigned long)m.base,
                 (unsigned long)zinfo->mpiPlaceHi, (unsigned long)m.nranks, (unsigned long)m.slice);
        } else if (zinfo->mpiPlaceLo != m.base || zinfo->mpiPlaceSlice != m.slice) {
            panic("[mpi] MPI_PLACE: rank %lu registers endpoints [0x%lx, +%lu per rank), the region is [0x%lx, +%lu per rank)",
                  (unsigned long)m.rank, (unsigned long)m.base, (unsigned long)m.slice, (unsigned long)zinfo->mpiPlaceLo,
                  (unsigned long)zinfo->mpiPlaceSlice);
        }
    }
    cutWakeNoteRank((uint32_t)m.rank, tid);
    g_mpiRankTid[m.rank] = tid + 1;
    const uint32_t pe = mpiRankPe(tid);
    PEMemoryInterface* mi = (pe != ~0u) ? mpiHomeMi(pe) : nullptr;
    g_mpiRankMi[m.rank] = mi;
    uint32_t lo = 0, n = 0;
    if (mi && mi->contiguousCoverage(&lo, &n)) {
        zinfo->mpiPlaceCovLo[m.rank] = lo;
        __sync_synchronize();
        zinfo->mpiPlaceCovN[m.rank] = n;
        info("[mpi] rank %lu (thread %u): its endpoint in PE %u's memory (units %u-%u)", (unsigned long)m.rank, tid, pe, lo, lo + n - 1);
    } else {
        info("[mpi] rank %lu (thread %u): its endpoint in host memory%s", (unsigned long)m.rank, tid,
             (pe == ~0u || !mi) ? "" : " (its PE's coverage is not contiguous)");
    }
}
static void mpiEngineOp(uint32_t tid, MpiEngineMsg* m) {
    Core* c = cores[tid];
    bool priced = false;
    if (m->kind < 1 || m->kind > 3) panic("[mpi] MPI_ENGINE kind %lu (1 line write, 2 pull, 3 local copy)", (unsigned long)m->kind);
    if (c && !pimidPostRoiFree() && rtOnPe(tid)) {
        const PEMemoryInterface* own = (m->kind == 2 && m->peer < GlobSimInfo::kMaxMpiPlaceRanks) ? g_mpiRankMi[m->peer] : nullptr;
        priced = c->mpiEngine((uint32_t)m->kind, m->dst, m->src, m->bytes, m->desc, own);
    }
    if (m->bytes && m->dst != m->src) memmove((void*)(uintptr_t)m->dst, (const void*)(uintptr_t)m->src, m->bytes);
    m->ret = priced ? 1 : 0;
    g_mpiTx[m->kind == 1 ? MTX_ENG_LINE : m->kind == 2 ? MTX_ENG_PULL : MTX_ENG_LOCAL]++;
    g_mpiTx[MTX_ENG_BYTES] += m->bytes;
    if (!priced) g_mpiTx[MTX_ENG_UNPRICED]++;
}
static void mpiTransportOp(uint64_t op, uint32_t tid) {
    uint64_t a = 0;
    if (!zinfo || tid >= MAX_THREADS || !readRdx(&a) || !a) return;
    switch (op) {
        case ZSIM_MAGIC_OP_MPI_PLACE: mpiPlaceOp(tid, *(const MpiPlaceMsg*)a); break;
        case ZSIM_MAGIC_OP_MPI_ENGINE: mpiEngineOp(tid, (MpiEngineMsg*)a); break;
        case ZSIM_MAGIC_OP_MPI_OWNER: {   // the PE copy loop reads another rank's buffer (workload.mpi_image_data per_rank)
            const MpiOwnerMsg* o = (const MpiOwnerMsg*)a;
            PEMemoryInterface::imgOwner() = (o->rank1 && o->rank1 - 1 < GlobSimInfo::kMaxMpiPlaceRanks)
                ? PEMemoryInterface::ImgOwner{g_mpiRankMi[o->rank1 - 1], o->lo, o->hi} : PEMemoryInterface::ImgOwner{};
            break;
        }
        case ZSIM_MAGIC_OP_MPI_QUERY: {
            MpiQueryMsg* q = (MpiQueryMsg*)a;
            const bool pe = rtOnPe(tid) && !(g_cosim_mode && g_cosim_no_offload);
            Core* c = cores[tid];
            if (!c && pe) { const uint32_t p = mpiRankPe(tid); c = (p != ~0u) ? zinfo->cores[p] : nullptr; }
            q->onPe = pe ? 1 : 0;
            q->copy = pe ? (c ? c->mpiCopyMode() : 2) : 0;
            q->sim = 1;   // SE mode: every rank's waits are the simulator's
            break;
        }
        case ZSIM_MAGIC_OP_MPI_ANYSRC: {
            MpiAnyMsg* q = (MpiAnyMsg*)a;
            static thread_local std::vector<uint64_t> scratch;
            scratch.assign(MAX_THREADS, 0);
            int32_t pick = -1;
            const bool timed = in_roi.load() && !pimidPostRoiFree();
            (void)cutWakeBound(nullptr, nullptr, scratch.data(), (int32_t)q->rank, &pick, timed);
            q->ret = pick;
            g_mpiTx[pick >= 0 ? MTX_ANY_PICK : MTX_ANY_WAIT]++;
            break;
        }
        default: break;
    }
}

static void handleMpiMagicOp(uint64_t op, uint32_t tid) {
    if (tid >= MAX_THREADS) return;
    /* (1.14.20) The query of where the rank runs (the barrier's shim asks it between the barrier op and the barrier
     * primitive's event) is no later operation of the rank: it must not start the rank's ROI before the primitive's
     * charge, which g_rankRoiStart keeps outside it. */
    if (op != ZSIM_MAGIC_OP_MPI_QUERY) rankRoiFallback(tid);   // (1.12.199): see g_rankRoiStart
    /* 1.12.18 (2026-10-24, MPI checksums): after the ROI (stats written, the
     * program running to its exit) the MPI timing ops price nothing. The
     * post-ROI checksum reduce of gemv/spmv/stencil/triad/vadd otherwise drove
     * the NoC, contention and clock handlers on finalized state and on cores
     * the rank no longer holds (QEMU SIGSEGV / heap corruption). */
    if (op == ZSIM_MAGIC_OP_MPI_TRANSPORT_RANGE)
        panic("[mpi] magic op 2060 (the emulation transport's memory) is retired since 1.13.2, with that transport: the "
              "guest's MPI library is of an earlier release (scripts/build_guest_shim.sh rebuilds guest-shim/libpimid_mpi.so)");
    if (op >= ZSIM_MAGIC_OP_MPI_PLACE && op <= ZSIM_MAGIC_OP_MPI_ANYSRC) { mpiTransportOp(op, tid); return; }   // (1.13.2): after the ROI too (it moves the bytes)
    if (pimidPostRoiFree() && op != ZSIM_MAGIC_OP_MPI_REGISTER) return;

    if (op == ZSIM_MAGIC_OP_MPI_REGISTER) {
        /* Registration: the caller put the address of its thread-local
         * PimidMpiParams block in %rdx (opcode is in %rcx).  Record it so
         * subsequent MPI_SEND/RECV can read {src_pe, dst_pe, msg_size} and
         * charge the device NoC.  Guest and host share the address space in
         * QEMU user-mode, so the host-side pointer is directly usable. */
        uint64_t addr = 0;
        if (zinfo && readRdx(&addr) && addr != 0) {
            zinfo->mpiParamsAddr[tid] = addr;
            info("Thread %d: MPI_REGISTER (params@%p)", tid, (void*)addr);
        } else {
            info("Thread %d: MPI_REGISTER (no params addr)", tid);
        }
        return;
    }

    if (op == ZSIM_MAGIC_OP_MPI_WAIT_PEER) {
        /* (1.12.176): the rank blocks on a peer inside its comm bracket: QUIESCENT ->
         * WAITING (the DRAM cut bounds it by the wake floor, EndOfPhaseActions) */
        if (g_mpi_thread_mode && cids[tid] < MAX_THREADS) {
            uint64_t v = 0;   // (1.12.178): kind << 48 | (source + 1) << 32 | own rank (the transport's mpi_wait_peer)
            if (!readRdx(&v)) v = 0;
            {   std::lock_guard<std::mutex> g(g_cutWakeMu);
                g_cutWakeInfo[tid] = v;
                g_cutWakeCoreTid[cids[tid]] = tid;
                if (v) cutWakeNoteRank((uint32_t)v, tid); }
            uint32_t q = 1;
            g_coreRoiState[cids[tid]].compare_exchange_strong(q, 4);
        }
        return;
    }

    if (op == ZSIM_MAGIC_OP_MPI_COMM_BEGIN) {
        /* 1.6 thread mode: FROZEN-CLOCK WAIT. Do NOT attach the window (a
         * frozen-attached core deadlocks the multi-core phase barrier); the
         * thread parks detached, phases advance, and COMM_END rewinds the
         * core by the wait's raw cycle growth -- the wall-dependent rejoin
         * fast-forward is erased and the rendezvous ADVANCE re-places the
         * clock from deterministic arithmetic alone. */
        if (g_mpi_thread_mode) {
            if (tid < MAX_THREADS && cores[tid]) {
                if (setEligible(tid)) g_setSkipped[tid] = true;   // (1.12.216): its next rendezvous settles it
                else recCommEntry(tid);   // (1.12.189): the DRAM balance before the clock is saved
                mpi_comm_saved[tid] = cores[tid]->getCycles();
                mpi_comm_saved_cid[tid] = cids[tid];
                mpi_comm_saved_fb[tid] =
                    (cids[tid] < MAX_THREADS) ? g_coreForeignBinds[cids[tid]] : 0;
                cores[tid]->pimidCommParked = true;
                // Parked in a frozen-clock MPI wait -> QUIESCENT (exempt from the
                // epoch cut) so it does not pin the barrier for still-running peers.
                if (cids[tid] < MAX_THREADS) {
                    g_cutFrozenRr[cids[tid]] = cutAxisClock(cids[tid]);   // (1.12.178): before the state, so a reader never sees 1 with a stale clock
                    g_coreRoiState[cids[tid]].store(1, std::memory_order_release);
                }
            }
            /* 1.9.0 epoch-frozen feedback: a rank parked in a frozen-clock MPI
             * wait injects nothing, so it must be QUIESCENT -- exempt from the
             * consistent cut AND the epoch bounded-lag stall -- or its stale
             * watermark would pin the epoch barrier on a parked peer. No-op in
             * pure thread mode (no PIMID_NOC_SHM); load-bearing when a detailed
             * process-MPI rank shares the shm NoC. */
            pimid_noc_mark_state(PIMID_NOC_QUIESCENT);
            return;
        }
        /* Process mode: keep the core attached across transport sleeps and
         * stop counting the transport's own instructions until COMM_END.
         * Shared detailed-MPI Garnet: a blocked guest injects nothing -> mark
         * QUIESCENT so the merged-replay cut never waits on this rank. */
        mpi_comm_window[tid].store(true, std::memory_order_release);
        pimid_noc_mark_state(PIMID_NOC_QUIESCENT);
        return;
    }
    if (op == ZSIM_MAGIC_OP_MPI_COMM_END) {
        if (g_mpi_thread_mode) {
            if (tid < MAX_THREADS && cores[tid] && mpi_comm_saved[tid] != ~0ull) {
                cores[tid]->pimidCommParked = false;
                /* 1.9.26: the revert measures the snap as "clock now minus
                 * clock when I blocked", which is only THIS rank's snap if the
                 * core was its alone. On a device PE it is (1:1 after 1.9.20).
                 * On the shared co-sim host core, other ranks ran on the same
                 * clock meanwhile, so the difference is snap PLUS their work and
                 * reverting it destroys that work. Require exclusive ownership:
                 * same core, and no bind by a different thread in between. */
                uint64_t raw = cores[tid]->getCycles();
                bool sameCid = (mpi_comm_saved_cid[tid] == cids[tid]);
                bool exclusive = sameCid && cids[tid] < MAX_THREADS &&
                                 g_coreForeignBinds[cids[tid]] == mpi_comm_saved_fb[tid];
                if (exclusive && raw > mpi_comm_saved[tid])
                    cores[tid]->pimidRewindCycles(raw - mpi_comm_saved[tid]);
                mpi_comm_saved[tid] = ~0ull;
                recSyncNote(tid);   // (1.12.189)
            }
            // Resumed from the MPI wait -> ACTIVE (re-enters the epoch cut). Do not
            // clobber an EXITED core (roi_end already fired): only ACTIVE<-QUIESCENT.
            if (tid < MAX_THREADS && cids[tid] < MAX_THREADS) {
                uint32_t q = 1;
                if (!g_coreRoiState[cids[tid]].compare_exchange_strong(q, 0) && q == 4)
                    g_coreRoiState[cids[tid]].compare_exchange_strong(q, 0);   // WAITING -> ACTIVE
            }
            /* 1.9.0 epoch-frozen feedback: rank resumes injecting -> ACTIVE, so
             * the cut/epoch barrier accounts for it again. Publishing ACTIVE here
             * (paired with QUIESCENT at COMM_BEGIN) is the single most important
             * interaction with the frozen-clock brackets. The COMM_END rewind and
             * the epoch boundaries share the roiRel axis, so the rewind cannot move
             * a later access across an epoch boundary wall-dependently. No-op in
             * pure thread mode (no PIMID_NOC_SHM). */
            pimid_noc_mark_state(PIMID_NOC_ACTIVE);
            return;
        }
        mpi_comm_window[tid].store(false, std::memory_order_release);
        pimid_noc_mark_state(PIMID_NOC_ACTIVE);
        return;
    }

    if (op == ZSIM_MAGIC_OP_REG_DEVBUF) {
        /* Retired (the device model owns its addresses; nothing to register).
         * Kept as an explicit no-op so old binaries don't fall through to
         * the MPI send/recv params path. */
        return;
    }

    if (op == ZSIM_MAGIC_OP_PRICE_PAUSE || op == ZSIM_MAGIC_OP_PRICE_RESUME) {
        /* DMA window: an explicit staging memcpy is about to run whose
         * transfer cost is charged as a sized link transfer -- suspend
         * per-access pricing so the copy loop is not double-charged. */
        if (zinfo && cores[tid]) {
            cores[tid]->setMemPricingPaused(op == ZSIM_MAGIC_OP_PRICE_PAUSE);
        }
        return;
    }

    if (op == ZSIM_MAGIC_OP_MPI_BARRIER) {
        const bool lateRankPre = g_mpi_thread_mode && tid < MAX_THREADS && !g_rankEntered[tid];   // (1.12.170)
        /* 1.8.4 co-sim ROI window (defect #14), KERNEL-ENTRY migration.
         * Rank 0's roi_begin cannot open the window early enough: a parked
         * rank 0 wakes AFTER the other ranks have already raced through
         * their compute (observed in the v184 first-fed-BBL diagnostic).
         * The entry barrier is the one point every rank passes BEFORE its
         * compute IN ITS OWN PROGRAM ORDER -- the same first-barrier =
         * kernel-entry convention the per-rank ROI baseline below already
         * relies on. Each rank charges its own coherence flush + launch on
         * ITS host core, then migrates ITSELF to its device PE. */
        if (unlikely(g_mpi_thread_mode && g_cosim_mode && !g_cosim_no_offload &&
                     tid < MAX_THREADS && (!g_roiClosing.load() || !g_rankEntered[tid]) &&   // (1.12.170): a late rank enters too
                     thread_domain[tid].load() == DOMAIN_HOST)) {
            /* 1.8.5: per-rank flush+launch charges reinstated. Each rank
             * charges its OWN host core here -- still DOMAIN_HOST, still
             * scheduled -- BEFORE the locked detach and OUTSIDE g_migrateMutex.
             * v184 round 5: drainHostCharges feeds a synthetic BBL through the
             * phase system, which can BLOCK, so the charges must never run while
             * g_migrateMutex is held; running them here (before detach) is also
             * semantically required -- the rank must be on its host core for the
             * cost to land on the host inside the ROI window. Mirrors
             * cosimRoiBeginOffload's PART A/B. */
            if (thread_initialized[tid]) {
                chargeCoherenceFlush(tid);   // PART A (1.7.2): Case-1 coherence flush
                chargeLaunchCost(tid);       // PART B (1.7.3): kernel launch cost
                drainHostCharges(tid);       // retire flush+launch onto the host timeline
                cosimLaunchNote(tid);        // (1.12.202): launch causality
            }
            {
                std::lock_guard<std::mutex> mig(g_migrateMutex);
                detachThreadForMigration(tid, DOMAIN_DEVICE);
                if (g_roiClosing.load()) {
                    g_deviceWorkers.fetch_add(1);   // (1.12.170): a late rank joins the closing window's population
                } else if (!g_in_device_region.exchange(true)) {
                    g_deviceWorkers.store(1);
                } else {
                    g_deviceWorkers.fetch_add(1);
                }
                markRankEntered(tid);   // (1.12.170)
            }
            ensureThreadInit(tid);  // may block on the scheduler: OUTSIDE the lock
            info("Thread %d: ROI window migrate-in at entry barrier (co-sim, flush+launch charged) [1.8.5]", tid);
        }
        /* 1.8.4 co-sim ROI window (defect #14): the post-kernel join. Once
         * the window is closing, each rank leaves the device at ITS OWN
         * barrier arrival -- compute tail fully on-device, MPI protocol
         * work back on the host. The LAST rank out freezes stats exactly
         * where the opener's roi_end used to. (bfs has no closing barrier;
         * it drains via the guest-exit dump path -- documented fallback.) */
        if (unlikely(g_mpi_thread_mode && g_cosim_mode && !g_cosim_no_offload &&
                     g_roiClosing.load() && tid < MAX_THREADS &&
                     thread_domain[tid].load() == DOMAIN_DEVICE &&
                     !(lateRankPre && g_rankEntered[tid]) &&   // (1.12.170): a rank that entered at this very op has not run its kernel
                     g_rankBarGen[tid] >= g_closeBarGen.load() &&   // (1.12.181): its closing barrier, not its entry barrier
                     !g_tailMarked[tid])) {
            /* 1.8.7 guard: skip a rank already tail-marked. The opener (rank 0)
             * marks at its roi_end and -- unlike 1.8.6, where it migrated to the
             * host -- now STAYS DOMAIN_DEVICE, so without this guard it would
             * re-enter here at the closing barrier and double-decrement
             * g_deviceWorkers (and overwrite its roi_end marker). Ranks 1..N-1
             * are unmarked until THIS branch marks them, so they are unaffected. */
            /* 1.8.6 co-sim MPI exit-protocol heap-corruption fix.
             *
             * ROOT CAUSE: the 1.8.4 closing-barrier migrate-out ran the
             * scheduler churn sched->leave()/finish()+re-init (which calls
             * cores[cid]->leave() + deschedule() and re-attaches the rank to a
             * HOST InOrder core) from EVERY drained rank's own vcpu thread, in
             * a barrier-release STAMPEDE. The MPI serial weave runs with
             * sim.parallelism==1, so normally exactly one vcpu thread ever
             * touches simulator state; but a migrate-out FREES the rank's core
             * slot mid-handler (finish) and a peer immediately starts running,
             * so a rank's in-flight leave/re-init overlaps the peer's
             * contention-sim phase pass -- both iterate InOrder-core /
             * event-queue (feMap, glibc-heap) state that is single-threaded by
             * construction. The unsynchronized overlap corrupts the process
             * heap: the endgame "malloc(): unaligned tcache chunk" /
             * "QEMU internal SIGSEGV", the Garnet "No output port for vnet:<garbage>"
             * panic, and (rarely) the contention_sim "event too far into the
             * future" assert -- all firing right after the last rank drains.
             * The symmetric migrate-IN (host->DEVICE ALU cores, no contention
             * sim) never corrupts; only the device->HOST-InOrder leg does.
             * Confirmed by bisection: skipping ONLY this leg makes 12/12 gemv +
             * 6/6 histogram clean; serializing the churn against the phase sim
             * left gemv failing (the re-init Join + guest re-entry stay
             * concurrent), and holding a lock across the Join re-deadlocks the
             * parallelism==1 phase system.
             *
             * FIX: do NOT migrate the drained rank back to a host core. The
             * per-rank ROI window still opens (migrate-IN offloads every rank,
             * defect #14) and its DEVICE compute is measured exactly; the rank
             * simply finishes the post-ROI MPI protocol (Reduce/Finalize/exit)
             * ON ITS DEVICE PE. That protocol is a tiny, untimed tail (a few
             * hundred cycles of an 8-256 B reduce against a ~10^6-cycle
             * kernel), so pricing it on the ALU core instead of the host core
             * is a <1% accounting shift -- vastly preferable to the heap
             * corruption, and it removes the racy leg entirely rather than
             * masking it. */
            /* 1.8.7: NO migration (1.8.6 behavior preserved -- zero race). Just
             * record the tail marker in this rank's OWN thread context; the tail
             * it now runs on the device PE is attributed device->host at dump. */
            recordTailMarker(tid);
            info("Thread %d: ROI window close (co-sim MPI rank, stays on device PE, tail marked) [1.8.7]", tid);
            if (g_deviceWorkers.fetch_sub(1) - 1 == 0 && g_ranksEnteredN.load() >= g_mpi_rank_count) {   // (1.12.170): every rank has entered
                /* Last rank out: window close is a bookkeeping event only --
                 * no migration, no dump (heap abort), no termination
                 * (kill-mid-protocol, rounds 4-6), no in_roi freeze.
                 * The guest runs to natural exit; the exit path dumps. */
                info("Thread %d: ROI window drained (last rank out)", tid);
                /* 1.12.3: the device kernel window closes HERE,
                 * at the last rank's closing-barrier marker. Snapshot the
                 * power-gating residency window (phase index + active phases)
                 * so the priced window ends with the kernel and the tail that
                 * follows stays out of it. Bookkeeping only: no dump, no
                 * termination, no freeze (the 1.8.6 rounds above). */
                zinfo->pgres.markKernelClose(zinfo->numPhases);
                roiWallCloseMpi("co-sim kernel close");   // 1.12.18
                info("Thread %d: device kernel window closed at phase %lu (co-sim MPI, the last rank's marker; the tail is outside the priced window) [1.12.3]",
                     tid, (unsigned long)zinfo->numPhases);
            }
        }
        /* Per-rank ROI baseline (collective-first benchmarks). Some MPI
         * kernels (e.g. bfs) reach their communication ONLY through
         * collectives/barriers -- their frontier exchange is Allgather/
         * Allgatherv (no MPI_Send/Recv), so the SEND/RECV baseline further
         * down never fires and ranks 1..N-1 keep the ~40M MPI_Init wall-clock
         * floor. Synthesize the baseline here too, on the FIRST barrier the
         * plugin observes. Both bfs and stencil place a sync MPI_Barrier at
         * kernel entry, immediately before rank 0's zsim_roi_begin(), so this
         * lands at ~kernel entry (post-init: MPI_Init emits no barrier magic
         * op, only MPI_REGISTER). (1.12.199): this snapshot opens the run's
         * windows (the traffic counters, the host cores' statistics); each
         * rank's own ROI, its clock and its statistics, starts where it
         * leaves this barrier (g_rankRoiStart), and rank 0's roi_begin no
         * longer re-baselines its core. In co-simulation the op that takes it
         * follows the first rank's flush and launch on its host core (the
         * other ranks' come after it); a
         * rank that later also does SEND/RECV skips the block below (flag
         * already set), preserving the 1.3.3 stencil path. */
        if (zinfo && !mpi_roi_baselined) {
            mpi_roi_baselined = true;
            for (uint32_t c = 0; c < zinfo->numCores; c++)
                if (zinfo->cores[c]) zinfo->cores[c]->markRoiBegin();
            zinfo->pgres.markRoi(zinfo->numPhases, zinfo->globPhaseCycles);   // 1.11.18: PG residency window
            snapshotRoiBaseCyc();
            if (g_mpi_thread_mode && tid < MAX_THREADS) { g_entryBarGen = g_rankBarGen[tid]; g_entryBarSet = true; }   // (1.12.199): see g_rankRoiStart
            roiRebaseTrafficCounters("first MPI barrier (synthesized baseline)");   // 1.11.90
            flushHeldWritebacks();   // 1.12.18 (B3)
            if (getenv("PIMID_DEBUG_RDV"))
                info("Thread %d: synthesized per-rank ROI baseline at first "
                     "MPI BARRIER (cyc=%lu)", tid,
                     (unsigned long)roiRelCycles(tid));
        }
        /* Barrier: all ranks synchronize via tree reduction.
         * With Garnet: inject real traffic for log2(N) rounds of exchanges.
         * Without: analytical estimate proportional to rank count. */
        if (zinfo) {
            __sync_fetch_and_add(&zinfo->mpiStats.barrierCount, 1);
            uint32_t barrierLat = 0;
            GarnetNetwork* gn = zinfo->garnetNetwork;
            uint64_t netLat = 0; uint32_t netT = 1;

            if (g_mpi_thread_mode && !rtOnPe(tid)) {
                /* (1.13.2): a host rank's barrier is its own flag stores and loads, executed and priced through the host
                 * caches (pimid_mpi.cpp); it reaches no device network */
                barrierLat = 0;
            } else if (rtOnPe(tid) && rtNetCost(false, g_mpi_rank_count, &netLat, &netT)) {
                /* Ranks on PEs: a dissemination barrier among the ranks' PEs over the NoC
                 * (rtNetCost); the ranks sharing one PE add barrier_table through the shim's
                 * RT_EVENT (rtCostAt). */
                barrierLat = (uint32_t)std::min<uint64_t>(netLat, 0xFFFFFFFFull);
            } else if (gn && gn->isCycleAccurate()) {
                /* One shared cycle-accurate Garnet network for all PEs/ranks. */
                GarnetNetwork* anet = gn;
                /* Tree-reduction barrier: log2(N) rounds.
                 * In each round, half the nodes send to the other half.
                 * Model this PE's perspective: one send per round. */
                uint32_t N = gn->getNumNodes();
                uint32_t myNode = tid % N;
                uint32_t rounds = 0;
                for (uint32_t s = 1; s < N; s <<= 1) rounds++;
                uint64_t issueTime = gem5::curTickRef();
                for (uint32_t r = 0; r < rounds; r++) {
                    uint32_t partner = myNode ^ (1u << r);
                    if (partner < N) {
                        uint32_t oneWay = anet->accessNetwork(myNode, partner,
                                                             issueTime + barrierLat);
                        barrierLat += 2 * oneWay;  /* RTT per round */
                    }
                }
            } else {
                barrierLat = zinfo->numCores * 2;  /* ~2 cycles per rank */
                if (zinfo->hierarchy.enabled) {
                    barrierLat += zinfo->hierarchy.levelLatency[4];
                }
            }

            if (barrierLat > 0) {
                /* 1.11.47 (FIX-PRE-FLEET L183): bytes = 0. 1.11.7 removed the
                 * phantom instruction-fetch traffic from the flush/launch/WORK
                 * synthetic BBLs and MISSED this one -- the MPI barrier, the
                 * dominant synthetic in thread-MPI co-sim, still carried
                 * bytes = barrierLat*4 and manufactured ifetch traffic
                 * proportional to barrier latency. A wait fetches nothing. */
                BblInfo* bbl = createSimpleBblInfo(barrierLat, 0, true);  // 1.11.16: injected charge
                fPtrs[tid].bblPtr(tid, 0, bbl);
            }

            __sync_fetch_and_add(&zinfo->mpiStats.messages, 1);
            __sync_fetch_and_add(&zinfo->mpiStats.totalLatency, barrierLat);
        }
        /* (1.12.199): the rank's last operation in the entry barrier is this one, or the barrier primitive's RT event that
         * follows it when the runtime model applied at the barrier's entry (a thread-MPI barrier of more than one rank; a
         * co-simulation rank enters it on its host core, where the model does not apply): see g_rankRoiStart */
        if (g_mpi_thread_mode && g_entryBarSet && g_rankRoiStart[tid] == 0 && g_rankBarGen[tid] == g_entryBarGen) {
            if (g_rtOn[tid] && g_mpi_rank_count > 1) g_rankRoiStart[tid] = 1;   // the shim's own decision, at the barrier's entry
            else rankRoiAtExit(tid);
        }
        return;
    }

    /* MPI_SEND or MPI_RECV -- read params from registered address */
    if (!zinfo || !zinfo->mpiParamsAddr[tid]) return;

    struct MpiParamsBlock {
        uint32_t src_pe, dst_pe;
        uint64_t msg_size, msg_id;
        uint64_t sim_now;          /* plugin -> guest: current sim-time (SEND) */
        uint64_t sim_send_time;    /* guest -> plugin: message send-time (RECV) */
        uint64_t sim_contend_wait; /* guest -> plugin: cross-rank contention wait */
        uint64_t noc_lat;          /* plugin -> guest: real per-message NoC cost
                                    * (Garnet-computed RTT) = the cross-rank
                                    * occupancy reservation duration (SEND) */
        uint32_t noc_detailed;     /* plugin -> guest: 1 if the NoC model is the
                                    * cycle-accurate (detailed) Garnet, 0 for the
                                    * analytical/simple model -> contention is
                                    * applied ONLY when this is 1 (SEND) */
        /* 1.9.27: clock domain of sim_now, in MHz (former padding word, so the
         * layout is unchanged and the guest struct still matches). Ranks
         * exchange timestamps as CYCLE counts, which are comparable only if
         * both clocks tick at the same rate; carrying the rate lets the
         * consumer convert. 0 = unknown -> assume same domain (prior
         * behaviour). */
        uint32_t sim_now_freq_mhz;
        /* (1.13.2), thread mode: guest -> plugin, what the SEND / RECV marker is: kMpiFlag* */
        uint32_t flags, pad_;
    };
    MpiParamsBlock* gp = (MpiParamsBlock*)zinfo->mpiParamsAddr[tid];
    MpiParamsBlock params;
    /* In QEMU user-mode, guest and host share address space for data */
    memcpy(&params, gp, sizeof(params));

    /* MPI_CONTEND (Phase 2): the sender computed a cross-rank queueing wait
     * against the shared occupancy table; charge it as idle CYCLES on this
     * core (the shared outbound link to the destination was busy). Cycles only
     * via addDelay -- instruction counts stay pure compute. */
    if (op == ZSIM_MAGIC_OP_MPI_CONTEND) {
        uint64_t wait = params.sim_contend_wait;
        Core* cc = cores[tid];
        if (cc && wait > 0) {
            cc->addDelay((uint32_t)std::min<uint64_t>(wait, 0xFFFFFFFFull));
        }
        if (zinfo && wait > 0) {
            __sync_fetch_and_add(&zinfo->mpiStats.totalLatency, wait);
        }
        if (getenv("PIMID_DEBUG_CONTEND")) {
            info("Thread %d: MPI_CONTEND src=%u dst=%u size=%lu wait=%lu",
                 tid, params.src_pe, params.dst_pe,
                 (unsigned long)params.msg_size, (unsigned long)wait);
        }
        return;
    }

    /* NOTE (1.8.7 discovered latent issue -- NOT fixed here): MPI_TIME (2058)
     * and MPI_ADVANCE (2059) fall OUTSIDE isMpiMagicOp()'s [MPI_REGISTER 2048,
     * MPI_CONTEND 2057] window, so these two handlers are DEAD -- never
     * dispatched. The MPI_Barrier max-arrival rendezvous ADVANCE therefore never
     * applies; the closing barrier's exit-time equalization is inert. This is a
     * pre-existing dispatch-bound bug, orthogonal to the tid/cid aliasing fixed
     * in this release. Enabling dead code is its own risk (it would suddenly arm
     * an untested advance across every barrier); deferred to the 1.9.x train to
     * assess deliberately rather than flipped on inside a targeted fix. */
    if (op == ZSIM_MAGIC_OP_MPI_TIME) {
        gp->sim_now = roiRelCycles(tid);
        gp->sim_now_freq_mhz = coreFreqMHzFor(tid);
        /* 1.11.97: record which barrier generation this arrival
         * belongs to and the ROI-clock origin in force at that generation's
         * first arrival (MPI_ADVANCE checks it). */
        if (tid < MAX_THREADS) {
            const uint64_t k = ++g_rankBarGen[tid];
            futex_lock(&g_barGenLock);
            if (g_barFirstBaseGen.find(k) == g_barFirstBaseGen.end())
                g_barFirstBaseGen[k] = g_roiBaseGen.load();
            futex_unlock(&g_barGenLock);
            if (g_mpi_thread_mode) cutWakeBarrier(tid, k, true);   // (1.12.176): the DRAM cut's wake floor
            if (g_mpi_thread_mode) setArrive(tid, k);   // (1.12.216): settle at the rendezvous
        }
        if (getenv("PIMID_DEBUG_RDV")) {   /* diagnostic: the clock axis of a barrier arrival */
            static std::atomic<int> nT{0};
            if (nT.fetch_add(1) < 400) {
                uint32_t cid = (tid < MAX_THREADS) ? cids[tid] : tid;
                uint64_t raw = cores[tid] ? cores[tid]->getCycles() : 0;
                info("[rdvdbg] TIME tid=%u cid=%u raw=%lu base[tid]=%lu base[cid]=%lu roiBase=%lu roiRel=%lu",
                     tid, cid, (unsigned long)raw, (unsigned long)mpi_roi_base_cyc[tid],
                     (unsigned long)((cid < MAX_THREADS) ? mpi_roi_base_cyc[cid] : 0),
                     (unsigned long)zinfo->hierarchy.mpiNocRoiBase, (unsigned long)gp->sim_now);
            }
        }
        /* 1.11.97: MPI_TIME is the thread-mode
         * barrier's ARRIVAL op. Device scope counts arrivals per barrier
         * generation; the N-th arrival of the first generation completed
         * after the opener's roi_end is the last rank's roi_end, and the
         * stats freeze there (see g_devRoiClosing). */
        if (lastRankRule()) {   // device scope, and host ranks of a no-offload baseline
            uint32_t n = g_devBarArrivals.fetch_add(1) + 1;
            if (n >= g_mpi_rank_count) {
                g_devBarArrivals.store(0);   // generation complete
                if (g_devRoiClosing.load() && !g_devRoiFrozen.exchange(true)) {
                    if (hostRankLastRankRule()) {
                        info("Thread %d: host-rank ROI end at the last rank's arrival at the barrier after rank 0's roi_end "
                             "(%u ranks; no-offload baseline)", tid, g_mpi_rank_count);
                        g_mpiRoiEndTid = tid;   // the grid end of a host-rank run is this arrival's core (roiWallCloseMpi)
                    } else {
                        info("Thread %d: device-scope ROI end at the last rank's arrival "
                             "(%u ranks) [1.11.97]", tid, g_mpi_rank_count);
                    }
                    if (tid < MAX_THREADS && cids[tid] < MAX_THREADS)
                        g_coreRoiState[cids[tid]].store(2, std::memory_order_release);
                    in_roi.store(false);
                    dumpTerminationStats();
                    /* 1.12.18 (2026-10-24, MPI checksums): every rank has arrived, the
                     * stats are written; the program now runs to its own exit
                     * unsimulated (pimidPostRoiFree), as after a shared-memory ROI,
                     * so rank 0's BENCH_CHECKSUM is printed. It used to end here at
                     * the next Join (_exit before the print). */
                    g_postRoiSince = postRoiWallSec();
                    __sync_synchronize();
                    g_postRoiFree = 1;
                    if (g_sysMode) sysPostRoiBegin(tid);   // system mode: the guest runs on unsimulated (see there)
                    if (zinfo->sched) zinfo->sched->releaseForPostRoi();   // (1.12.121): no thread is left waiting in the barrier
                    zinfo->terminationConditionMet = true;
                }
            }
        }
        return;
    }
    if (op == ZSIM_MAGIC_OP_MPI_ADVANCE) {
        uint64_t target = cyclesFromDomain(params.sim_send_time,
                                           params.sim_now_freq_mhz,
                                           coreFreqMHzFor(tid));
        uint64_t cur = roiRelCycles(tid);
        Core* cc = cores[tid];
        /* 1.11.97 (root cause of the MPI cycle inflation): the
         * shim publishes every rank's arrival (MPI_TIME = roiRelCycles), takes
         * the max as the release, and each rank then ADVANCEs to it. The ROI
         * clock origin can move in between: the ENTRY barrier synthesizes the
         * ROI baseline in the BARRIER op that follows the first rank's
         * ADVANCE (the entry barrier rebases as designed), and rank 0's
         * roi_begin re-baselines every core right after. A rank whose ADVANCE
         * comes after such a re-baseline compared a release on the OLD origin
         * (rank 0's whole pre-ROI preparation, 105 M cycles on the ALU gate
         * shape) with its clock on the NEW origin, and was charged the
         * preparation inside the ROI -- rank 0 included, advancing to its own
         * arrival; the offset then leaked into every rank (ALU stencil 4-rank:
         * 1.0 M -> 106 M cycles; which rank re-baselined first is schedule-
         * dependent, so the damage varied run to run). A release is therefore
         * charged only when the origin is the one in force at its barrier
         * generation's first arrival; otherwise it is DISCARDED (the wait it
         * describes is pre-ROI, before the new origin). Also discarded: a
         * thread without a valid core, and anything after termination. */
        bool staleAxis = false;
        if (g_mpi_thread_mode && tid < MAX_THREADS) cutWakeBarrier(tid, g_rankBarGen[tid], false);   // (1.12.176)
        if (tid < MAX_THREADS) {
            const uint64_t k = g_rankBarGen[tid];
            futex_lock(&g_barGenLock);
            auto it = g_barFirstBaseGen.find(k);
            staleAxis = (it == g_barFirstBaseGen.end()) || (it->second != g_roiBaseGen.load());
            while (!g_barFirstBaseGen.empty() && g_barFirstBaseGen.begin()->first + 64 < k)
                g_barFirstBaseGen.erase(g_barFirstBaseGen.begin());
            futex_unlock(&g_barGenLock);
        }
        const uint32_t advCid = (tid < MAX_THREADS) ? cids[tid] : tid;
        const bool noCore = (advCid >= zinfo->numCores) || zinfo->terminationConditionMet;
        /* (1.12.176): the barrier whose BARRIER op synthesizes the ROI baseline (the entry barrier,
         * mpi_roi_baselined still false) releases at a clock of the pre-ROI origin: the max
         * arrival includes rank 0's whole data preparation. Every rank whose ADVANCE comes after
         * the synthesis discards it as stale (above); the one rank whose ADVANCE came first (the
         * barrier's last arrival, which does not wait) used to be charged it: its core ran up to
         * the preparation's length ahead of the others' (25 M cycles on a smoke stream_triad), took
         * no turn until global time caught up, and ran its kernel alone after the others had
         * finished theirs, so their accesses were priced by the bootstrap. Discarded for every
         * rank alike. */
        const bool preRoiRelease = g_mpi_thread_mode && !mpi_roi_baselined;
        if (getenv("PIMID_DEBUG_RDV") && (staleAxis || noCore || preRoiRelease)) {
            static std::atomic<int> nD{0};
            if (nD.fetch_add(1) < 64)
                info("[rdvdbg] ADVANCE tid=%u DISCARDED (%s): release=%lu cur=%lu", tid,
                     staleAxis ? "ROI clock re-baselined since the barrier's first arrival"
                               : (noCore ? "no core / terminated" : "entry barrier: its release is on the pre-ROI origin"),
                     (unsigned long)target, (unsigned long)cur);
        }
        if (staleAxis || noCore || preRoiRelease) { int64_t mz = 0; setAdvance(tid, mz, true); return; }   // (1.12.216): nor its settlement
        if (getenv("PIMID_DEBUG_RDV")) {   /* diagnostic: what the barrier release charges */
            static std::atomic<int> nA{0};
            if (nA.fetch_add(1) < 400) {
                uint32_t cid = (tid < MAX_THREADS) ? cids[tid] : tid;
                info("[rdvdbg] ADVANCE tid=%u cid=%u release=%lu cur=%lu delta=%ld",
                     tid, cid, (unsigned long)target, (unsigned long)cur, (long)(target - cur));
            }
        }
        {   // (1.12.216): settle at the rendezvous -- the settled release
            int64_t mv = 0;
            const int st = setAdvance(tid, mv, false);
            if (st != 0) {
                if (st > 0 && cc && mv > 0) cc->addDelay((uint32_t)std::min<int64_t>(mv, 0xFFFFFFFFll));
                else if (st > 0 && cc && mv < 0) cc->pimidRewindCycles((uint64_t)(-mv));
                if (st > 0) { recSyncNote(tid); setSyncNote(tid); }
                return;
            }
            cur = roiRelCycles(tid);   // the entry reconciliation it left may have moved it
        }
        if (cc && target > cur) {
            uint64_t delta = target - cur;
            cc->addDelay((uint32_t)std::min<uint64_t>(delta, 0xFFFFFFFFull));
        }
        recSyncNote(tid);   // (1.12.189): the release
        setSyncNote(tid);   // (1.12.216)
        return;
    }

    /* (1.13.2) thread mode, the one-copy transport (mpiTransportOp): a message's cost is its lines, priced where they are
     * made (the message engine's, the PE's own copy loop, a host rank's two copies and stores). SEND and RECV are its
     * rendezvous markers and charge no latency of their own: SEND stamps the message (the sender's clock once its header
     * line is written), RECV places the receiver no earlier than the stamp. The DRAM cut's wake floor and the
     * rendezvous settlement key on them, as before. A FIN (the receiver of a pulled message telling the sender its
     * buffer is free) is a message of its own channel back to the sender. mpiMessageLatency is not used. */
    if (g_mpi_thread_mode && (op == ZSIM_MAGIC_OP_MPI_SEND || op == ZSIM_MAGIC_OP_MPI_RECV)) {
        const bool recv = (op == ZSIM_MAGIC_OP_MPI_RECV);
        const bool fin = (params.flags & kMpiFlagFin) != 0;
        const uint32_t key = params.src_pe + (fin ? kMpiFinKey : 0u);
        if (!recv) {
            gp->sim_now = roiRelCycles(tid);
            gp->sim_now_freq_mhz = coreFreqMHzFor(tid);
            gp->noc_detailed = 0;
            gp->noc_lat = 0;
        }
        cutWakeMessage(tid, recv, params.src_pe, params.dst_pe, key);
        if (params.src_pe == params.dst_pe) return;
        if (!recv) {
            setSend(tid, key, params.dst_pe, gp->sim_now);
            mpiTxCount(params.flags);
            if (getenv("PIMID_DEBUG_RDV"))
                info("Thread %d: MPI_SEND %s src=%u dst=%u size=%lu stamp=%lu", tid, fin ? "FIN" : "msg", params.src_pe,
                     params.dst_pe, (unsigned long)params.msg_size, (unsigned long)gp->sim_now);
            return;
        }
        SetMsg* setM = setRecvOpen(tid, key, params.dst_pe, params.sim_send_time);
        const uint64_t cur = roiRelCycles(tid);
        const uint64_t arrival = cyclesFromDomain(params.sim_send_time, params.sim_now_freq_mhz, coreFreqMHzFor(tid));
        uint64_t delta = (arrival > cur) ? arrival - cur : 0;
        const uint64_t roiSpan = zinfo->globPhaseCycles;   // the 1.8.7 cross-axis guard: no message advances past the ROI
        if (delta > roiSpan && roiSpan > 0) {
            warn("[1.8.7 cross-axis guard] rank %u MPI_RECV advance delta=%lu exceeds ROI span %lu (stamp=%lu cur=%lu) -- "
                 "clock-axis mismatch; capping to ROI span", tid, (unsigned long)delta, (unsigned long)roiSpan,
                 (unsigned long)params.sim_send_time, (unsigned long)cur);
            delta = roiSpan;
        }
        Core* c = cores[tid];
        int setSt = 0;
        if (setM) {   // (1.12.216): settle at the rendezvous
            int64_t mv = 0;
            setSt = setRecvWait(tid, setM, arrival, cur, params.sim_now_freq_mhz, mv);
            if (setSt > 0) {
                delta = mv > 0 ? (uint64_t)mv : 0;
                if (c && mv > 0) c->addDelay((uint32_t)std::min<int64_t>(mv, 0xFFFFFFFFll));
                else if (c && mv < 0) c->pimidRewindCycles((uint64_t)(-mv));
            }
        }
        if (setSt == 0 && c && delta > 0) c->addDelay((uint32_t)std::min<uint64_t>(delta, 0xFFFFFFFFull));
        if (setSt >= 0) { recSyncNote(tid); setSyncNote(tid); }
        if (!fin) __sync_fetch_and_add(&zinfo->mpiStats.messages, 1);
        __sync_fetch_and_add(&zinfo->mpiStats.totalLatency, delta);
        if (getenv("PIMID_DEBUG_RDV"))
            info("Thread %d: MPI_RECV %s src=%u dst=%u stamp=%lu cur=%lu wait=%lu", tid, fin ? "FIN" : "msg", params.src_pe,
                 params.dst_pe, (unsigned long)params.sim_send_time, (unsigned long)cur, (unsigned long)delta);
        return;
    }

    const bool isRecv = (op == ZSIM_MAGIC_OP_MPI_RECV);

    /* Per-rank ROI baseline (THE MPI cycle-accounting fix). The benchmarks call
     * zsim_roi_begin() only on rank 0, so ranks 1..N-1 never snapshot an ROI
     * baseline: their reported cycles/instrs are whole-program, dominated by the
     * fixed serial init + the wall-clock-pumped globPhaseCycles floor that forms
     * during MPI_Init -- so every rank>0 reads a fixed ~40M regardless of --size
     * or kernel, while only rank 0 scaled. On the FIRST real communication op
     * (SEND/RECV ~= kernel entry, mirroring rank 0's roi_begin at the compute
     * loop) synthesize the baseline for any rank that never saw roi_begin, so
     * ALL ranks report kernel-relative, workload-scaling cycles/instrs. Each MPI
     * rank is its own process, so mpi_roi_baselined is per-rank; rank 0 sets it
     * in the roi_begin handler and is therefore left untouched here. */
    /* 1.11.97: a communication call NEVER baselines the ROI.
     * This block synthesised a per-rank baseline at the first SEND/RECV, so
     * ranks 1..N-1 of gemv_mpi counted their data preparation as ROI work.
     * roi_begin (every rank calls it; in thread mode it sweeps all cores) and
     * the entry barrier's rebase are the two designed baselines. */

    /* SEND: publish the current simulated time so the sender can stamp the
     * outgoing message with its send-time (read back by libpimid_mpi), plus
     * tell the guest whether the NoC model is the cycle-accurate (detailed)
     * Garnet -- cross-rank contention is applied ONLY in detailed mode
     * (analytical/simple is the single intentional approximation, and a native
     * run with no plugin never reaches this and leaves the flag at its default
     * 0). The real per-message NoC cost (noc_lat) is filled in below once
     * computed and used by the guest as the occupancy reservation duration.
     *
     * The send-time stamp is the sender core's ROI-baseline-RELATIVE work clock
     * (roiRelCycles = getCycles() - this rank's baseline), NOT globPhaseCycles
     * and NOT the raw getCycles(). Raw getCycles() carries the per-rank wall-
     * clock floor; subtracting the baseline makes the stamp a function of real
     * post-baseline work only, so the receiver's rendezvous (arrival = send_time
     * + latency) resolves deterministically and floor-free across ranks. */
    if (!isRecv) {
        gp->sim_now = roiRelCycles(tid);
        gp->sim_now_freq_mhz = coreFreqMHzFor(tid);
        gp->noc_detailed =
            (zinfo->garnetNetwork && zinfo->garnetNetwork->isCycleAccurate())
                ? 1u : 0u;
        gp->noc_lat = 0;
    }
    if (g_mpi_thread_mode) cutWakeMessage(tid, isRecv, params.src_pe, params.dst_pe, params.src_pe);   // (1.12.176): the DRAM cut's wake floor

    if (params.src_pe == params.dst_pe) return;
    if (g_mpi_thread_mode && !isRecv) setSend(tid, params.src_pe, params.dst_pe, gp->sim_now);   // (1.12.216): settle at the rendezvous

    uint32_t hierLat = 0, nocLat = 0;
    mpiMessageLatency(tid, MpiMsg{params.src_pe, params.dst_pe, params.msg_size}, isRecv, hierLat, nocLat);

    /* SEND: publish the real per-message NoC cost so the guest can use it as the
     * cross-rank occupancy reservation duration (no magic-number flit constant).
     * In detailed mode this is the Garnet-computed RTT; in analytical mode the
     * guest ignores it (noc_detailed==0 -> contention skipped). */
    if (!isRecv) {
        gp->noc_lat = nocLat;

        /* Shared detailed-MPI Garnet: the message's cache-line packets also go
         * into the cross-rank shared log (sender-side only -- one publication
         * per message), so rank-to-rank MPI traffic physically contends with
         * ALL ranks' memory traffic in every rank's merged Garnet replay. */
        static PimidNocHdr* nocShm = nullptr;
        static int nocRank = -1;
        static bool nocTried = false;
        if (!nocTried) {
            nocTried = true;
            const char* nm = getenv("PIMID_NOC_SHM");
            const char* rk = getenv("PIMID_MPI_RANK");
            if (nm && rk) { nocShm = pimid_noc_shm_attach(nm); nocRank = atoi(rk); }
        }
        if (nocShm && nocRank >= 0 && zinfo->garnetNetwork &&
            zinfo->garnetNetwork->isCycleAccurate()) {
            uint32_t nn = zinfo->garnetNetwork->getNumNodes();
            /* src/dst_pe are RANK ids; rank r's memory traffic sources from
             * node r*nodesPerRank (its own PE-group's MI). Scale so message
             * packets share the same source/dest leaves as the rank's memory
             * stream (exact when ranks == PEs, the sweep norm). */
            uint32_t npr = nocShm->nodesPerRank > 0 ? nocShm->nodesPerRank : 1;
            uint32_t srcN = (params.src_pe * npr) % nn;
            uint32_t dstN = (params.dst_pe * npr) % nn;
            uint32_t nPkts = std::max(1u, (uint32_t)((params.msg_size + 63) / 64));
            if (nPkts > PIMID_NOC_MAX_MSG_RECS) nPkts = PIMID_NOC_MAX_MSG_RECS;
            /* ROI-relative clock: the only cross-rank-comparable axis (same
             * axis the PE-MI publishes memory records on). */
            uint64_t cyc = roiRelCycles(tid);
            for (uint32_t p = 0; p < nPkts; p++)
                pimid_noc_publish(nocShm, (uint32_t)nocRank, srcN, dstN, cyc + p);
        }
    }

    /* 3. Charge timing as CYCLES (not instructions) so instr counts reflect
     *    pure compute and stay deterministic.  Use addDelay(), which advances
     *    the core's clock without inflating its instruction count. */
    uint32_t totalLat = nocLat + hierLat;
    uint64_t chargedCycles = totalLat;
    Core* c = cores[tid];
    if (isRecv) {
        /* Sim-time rendezvous: advance the receiver's clock to the
         * deterministic arrival time = send_time + latency. If the receiver is
         * already past that point in sim-time, the message is already available
         * and we charge nothing. Falls back to plain latency when the message
         * carries no stamp (e.g. legacy path). curCyc is the receiver's ROI-
         * baseline-RELATIVE work clock so it compares like-for-like against the
         * sender's baseline-relative send-time stamp (both floor-free). */
        SetMsg* setM = g_mpi_thread_mode ? setRecvOpen(tid, params.src_pe, params.dst_pe, params.sim_send_time) : nullptr;   // (1.12.216)
        uint64_t curCyc = roiRelCycles(tid);
        /* Phase-2: the receiver's rendezvous arrival includes the cross-rank
         * contention wait stamped by the sender:
         *   arrival = send_time + contend_wait + hierLat + nocLat            */
        uint64_t sendStamp = cyclesFromDomain(params.sim_send_time,
                                              params.sim_now_freq_mhz,
                                              coreFreqMHzFor(tid));
        uint64_t arrival = (params.sim_send_time > 0)
                               ? (sendStamp + params.sim_contend_wait
                                  + (uint64_t)totalLat)
                               : (curCyc + (uint64_t)totalLat);
        uint64_t delta = (arrival > curCyc) ? (arrival - curCyc) : 0;
        /* 1.8.7 cross-axis invariant guard. A single message's rendezvous
         * advance can never exceed the whole ROI simulated so far -- arrival is
         * a floor-free roiRel stamp bounded by the ROI span, and curCyc >= 0. If
         * `delta` blows past that, the sender's send_time and the receiver's
         * curCyc are on MISMATCHED clock axes (the tid/cid baseline aliasing this
         * release fixes): the classic symptom is curCyc collapsing to 0 while the
         * PE's raw clock is well into the ROI, so `delta` degenerates to the full
         * send_time and the ROOT accumulates. Shout LOUDLY and cap rather than
         * advance a PE by a garbage delta. Same defensive-tripwire discipline as
         * the defect-13 thread-MPI cycle-rewind guard and the 1.7.7 co-sim
         * memRespCycle-skew assert. */
        uint64_t roiSpan = zinfo->globPhaseCycles;   // no one message can advance past the whole ROI
        if (delta > roiSpan && roiSpan > 0) {
            uint64_t raw = cores[tid] ? cores[tid]->getCycles() : 0;
            uint32_t bcid = (tid < MAX_THREADS && cids[tid] < zinfo->numCores) ? cids[tid] : tid;
            warn("[1.8.7 cross-axis guard] rank %u MPI_RECV advance delta=%lu exceeds ROI span "
                 "%lu (send_time=%lu cwait=%lu cur=%lu raw=%lu base=%lu) -- clock-axis mismatch; "
                 "capping to ROI span", tid, (unsigned long)delta, (unsigned long)roiSpan,
                 (unsigned long)params.sim_send_time, (unsigned long)params.sim_contend_wait,
                 (unsigned long)curCyc, (unsigned long)raw,
                 (unsigned long)mpi_roi_base_cyc[bcid]);
            delta = roiSpan;
        }
        int setSt = 0;
        if (setM) {   // (1.12.216): settle at the rendezvous
            int64_t mv = 0;
            setSt = setRecvWait(tid, setM, arrival, curCyc, params.sim_now_freq_mhz, mv);
            if (setSt > 0) {
                delta = mv > 0 ? (uint64_t)mv : 0;
                if (c && mv > 0) c->addDelay((uint32_t)std::min<int64_t>(mv, 0xFFFFFFFFll));
                else if (c && mv < 0) c->pimidRewindCycles((uint64_t)(-mv));
            }
        }
        chargedCycles = delta;
        if (setSt == 0 && c && delta > 0) c->addDelay((uint32_t)std::min<uint64_t>(delta, 0xFFFFFFFFull));
        if (setSt >= 0) { recSyncNote(tid); setSyncNote(tid); }   // (1.12.189): the message's arrival; (1.12.216): a rendezvous
        if (getenv("PIMID_DEBUG_RDV")) {
            info("Thread %d: MPI_RECV src=%u dst=%u size=%lu send_time=%lu cwait=%lu "
                 "cur=%lu lat=%u arrival=%lu delta=%lu raw_getCyc=%lu roi_base=%lu",
                 tid, params.src_pe,
                 params.dst_pe, (unsigned long)params.msg_size,
                 (unsigned long)params.sim_send_time,
                 (unsigned long)params.sim_contend_wait,
                 (unsigned long)curCyc, totalLat, (unsigned long)arrival,
                 (unsigned long)delta,
                 (unsigned long)(cores[tid] ? cores[tid]->getCycles() : 0),
                 (unsigned long)mpi_roi_base_cyc[(tid < MAX_THREADS && cids[tid] < zinfo->numCores) ? cids[tid] : tid]);
        }
    } else {
        if (c && totalLat > 0) c->addDelay(totalLat);
        if (getenv("PIMID_DEBUG_RDV")) {
            info("Thread %d: MPI_SEND src=%u dst=%u size=%lu sim_now=%lu lat=%u",
                 tid, params.src_pe, params.dst_pe, (unsigned long)params.msg_size,
                 (unsigned long)roiRelCycles(tid), totalLat);
        }
    }

    /* 4. Stats */
    __sync_fetch_and_add(&zinfo->mpiStats.messages, 1);
    __sync_fetch_and_add(&zinfo->mpiStats.totalLatency, chargedCycles);
}

/**
 * Check if a magic op code is an MPI op.
 */
static inline bool isSpmMagicOp(uint64_t op) {   // 1.12.18
    return op >= ZSIM_MAGIC_OP_SPM_QUERY && op <= ZSIM_MAGIC_OP_SPM_DMA;
}

/* 1.12.18: the scratchpad ops (benchmarks/include/pimid_spm.h). %rdx points to
 * a pimid_spm_msg_t {a, b, c, d, ret0, ret1}; guest and host share the address
 * space in user mode, so it is used directly. A DMA the core accepts is priced
 * by the core (spmDma) and its bytes are moved here, so the transfer executes
 * no guest instructions. */
static void handleSpmMagicOp(uint64_t op, uint32_t tid) {
    uint64_t addr = 0;
    if (!zinfo || tid >= MAX_THREADS || !readRdx(&addr) || addr == 0) return;
    volatile uint64_t* m = (volatile uint64_t*)addr;
    Core* c = cores[tid];
    /* (1.12.164): a host-side thread of an offloading co-simulation opens the device kernel's scratchpad */
    const bool hostSide = g_cosim_mode && !g_cosim_no_offload && thread_domain[tid].load() == DOMAIN_HOST;
    if (op == ZSIM_MAGIC_OP_SPM_QUERY) {
        uint64_t cap = 0, mode = 0;
        if (hostSide) { Core* d = spmDeviceTemplate(); if (d) d->spmQuery(&cap, &mode); }
        else if (c) c->spmQuery(&cap, &mode);
        m[4] = cap; m[5] = mode;
        return;
    }
    if (op == ZSIM_MAGIC_OP_SPM_BIND && hostSide) {
        if (m[1] == 0) {   // close: release the PE it was applied to
            if (g_spmPendOn[tid]) g_spmPendOn[tid]->spmBind(0, 0, 0);
            g_spmPendSet[tid] = false; g_spmPendOn[tid] = nullptr;
            m[4] = 1;
            return;
        }
        uint64_t cap = 0, mode = 0;
        Core* d = spmDeviceTemplate();
        if (d) d->spmQuery(&cap, &mode);
        const bool ok = cap > 0 && m[1] <= cap;
        if (ok) {
            g_spmPend[tid] = SpmPending{m[0], m[1], m[2]};
            g_spmPendSet[tid] = true; g_spmPendOn[tid] = nullptr;
            g_spmPendAny.store(true, std::memory_order_relaxed);
            info("Thread %u: scratchpad [0x%lx, 0x%lx) opened on the host before the offload; bound to the "
                 "device PE the thread joins (co-sim)", tid, (unsigned long)m[0], (unsigned long)(m[0] + m[1]));
        }
        m[4] = ok ? 1 : 0;
        return;
    }
    if (op == ZSIM_MAGIC_OP_SPM_BIND) {
        const bool ok = c && c->spmBind(m[0], m[1], m[2]);
        m[4] = ok ? 1 : 0;
        if (ok && m[1]) info("Thread %u: scratchpad bound [0x%lx, 0x%lx) on core %u", tid,
                             (unsigned long)m[0], (unsigned long)(m[0] + m[1]), c->getSrcId());
        return;
    }
    const uint64_t dst = m[0], src = m[1], bytes = m[2], dir = m[3];
    if (c && c->spmDma(dst, src, bytes, dir == 1)) {
        memmove((void*)dst, (const void*)src, bytes);
        m[4] = 1;
    } else if (hostSide && g_spmPendSet[tid]) {
        /* (1.12.170): a thread that holds a scratchpad opened for the device but stays on the host has no DMA engine
         * to use: the block is moved here and is not priced on a device PE (every thread-MPI rank of an
         * offloading co-simulation moves to its device PE before its kernel, so this is the exceptional path).
         * Answering 0 would abort the guest, which stalls the other ranks in their barriers. */
        memmove((void*)dst, (const void*)src, bytes);
        m[4] = 1;
    } else {
        m[4] = 0;
    }
}

static inline bool isPumMagicOp(uint64_t op) {   // (1.14.19)
    return op >= ZSIM_MAGIC_OP_PUM_OP && op <= ZSIM_MAGIC_OP_PUM_INFO;
}

/* (1.14.19) the PuM ops.  PUM_OP carries a parameter block in %rdx / t1 /
 * x10; PUM_EMU_BEGIN/END bracket the fallback loop that produces the data;
 * PUM_ALLOC registers the arena; PUM_INFO answers the guest's geometry query.
 * Under a guest kernel (os: linux) the call is refused: the PuM operation
 * belongs to a device PE's controller and the OS path has no command ring in
 * this version.  The fallback loop still runs, so the data stays correct. */
static void handlePumMagicOp(uint64_t op, uint32_t tid) {
    if (!zinfo || tid >= MAX_THREADS) return;
    /* (1.14.19) the fallback window carries no argument: its markers must be
     * handled before the parameter register is read.  They used to be dropped
     * here (the register is zero), so the fallback loop stayed in the timed,
     * counted instruction stream and a multi-PE kernel hit max_instructions
     * before roi_end. */
    if (!g_sysMode && op == ZSIM_MAGIC_OP_PUM_EMU_BEGIN) { pimid::pumEngine().emuBegin(); return; }
    if (!g_sysMode && op == ZSIM_MAGIC_OP_PUM_EMU_END) { pimid::pumEngine().emuEnd(); return; }
    uint64_t addr = 0;
    if (!readRdx(&addr) || addr == 0) return;
    if (g_sysMode) {
        static std::atomic<uint8_t> said{0};
        if (!said.exchange(1))
            info("[pum] a PuM API call under a guest kernel (os: linux) is refused: the call returns -ENOTSUP "
                 "and the library's fallback loop still produces the data [(1.14.19)]");
        if (op == ZSIM_MAGIC_OP_PUM_OP) ((volatile pimid::PimidPumParams*)addr)->status = -ENOTSUP;
        return;
    }
    if (op == ZSIM_MAGIC_OP_PUM_OP) {
        pimid::PimidPumParams* p = (pimid::PimidPumParams*)addr;
        Core* c = (tid < MAX_THREADS) ? cores[tid] : nullptr;
        const int st = c ? c->pumOp(p) : -ENOTSUP;
        p->status = st;
        if (st == -ENOTSUP) {
            static std::atomic<uint8_t> said{0};
            if (!said.exchange(1))
                info("[pum] pimid_pum_op on a cell without the command model (pim.pe.pum.model is factor): the call "
                     "returns -ENOTSUP; its fallback loop stays in the timed instruction stream and the factor "
                     "charge applies [(1.14.19)]");
        }
        return;
    }
    if (op == ZSIM_MAGIC_OP_PUM_ALLOC) {
        const uint64_t* b = (const uint64_t*)addr;
        pimid::pumEngine().registerArena(b[0], b[1]);
        return;
    }
    if (op == ZSIM_MAGIC_OP_PUM_INFO) {
        uint64_t* b = (uint64_t*)addr;
        const pimid::PumTech& t = pimid::pumEngine().tech();
        const uint64_t subRows = (t.subarraysPerBank && t.rowsPerBank)
                                     ? t.rowsPerBank / t.subarraysPerBank : 512;
        b[0] = 0x50494D50554D3031ull;
        b[1] = t.rowBytes ? t.rowBytes : (zinfo->hierarchy.dramRowBytes ? zinfo->hierarchy.dramRowBytes : 1024);
        b[2] = t.rowStrideBytes ? t.rowStrideBytes : (zinfo->hierarchy.dramRowStrideBytes ? zinfo->hierarchy.dramRowStrideBytes : 1024);
        b[3] = subRows * b[1];
        b[4] = zinfo->hierarchy.placementLevel;
        b[5] = zinfo->hierarchy.pumCommand ? 1 : 0;
        return;
    }
}

/* (1.12.164): the device's PE answers a host-side scratchpad query (every PE of the device has the same one). */
static Core* spmDeviceTemplate() {    if (!zinfo || device_core_list.empty()) return nullptr;
    return zinfo->cores[device_core_list[0]];
}
/* (1.12.164): a thread that joins a device PE with a scratchpad opened before the offload binds it there. */
static void spmApplyPending(uint32_t tid) {
    if (tid >= MAX_THREADS || !g_spmPendSet[tid]) return;
    Core* c = cores[tid];
    if (!c || c == g_spmPendOn[tid] || thread_domain[tid].load() != DOMAIN_DEVICE) return;
    const SpmPending& p = g_spmPend[tid];
    if (g_spmPendOn[tid]) g_spmPendOn[tid]->spmBind(0, 0, 0);
    if (c->spmBind(p.lo, p.bytes, p.cmd)) {
        g_spmPendOn[tid] = c;
        info("Thread %u: scratchpad bound [0x%lx, 0x%lx) on core %u (co-sim: opened before the offload)", tid,
             (unsigned long)p.lo, (unsigned long)(p.lo + p.bytes), c->getSrcId());
    } else {
        panic("Thread %u: the scratchpad opened before the offload [0x%lx, +%lu) cannot be bound on core %u",
              tid, (unsigned long)p.lo, (unsigned long)p.bytes, c->getSrcId());
    }
}

static inline bool isMpiMagicOp(uint64_t op) {
    return (op >= ZSIM_MAGIC_OP_MPI_REGISTER && op <= ZSIM_MAGIC_OP_MPI_TRANSPORT_RANGE) /* 1.11.97: MPI_TIME 2058 and MPI_ADVANCE 2059 dispatch; the barrier's exit-time equalisation was dead */
           || op == ZSIM_MAGIC_OP_MPI_WAIT_PEER
           || (op >= ZSIM_MAGIC_OP_MPI_PLACE && op <= ZSIM_MAGIC_OP_MPI_ANYSRC && op != 2073);   // (1.13.2)
}

/**
 * Compute PCIe/CXL transfer latency (SIMPLE or M/D/1 contention model).
 *
 * @param transfer_bytes Data payload size in bytes. 0 means default (64B cache line).
 *
 * SIMPLE (model==0): baseLatencyCycles + serialization(transfer_bytes).
 * MD1 (model==1): phase-based M/D/1 queuing model using bytesPerCycle for
 *   service rate. Offload count per phase drives arrival rate.
 *   Service time scales with actual transfer_bytes.
 */
static uint32_t getPCIeLatency(uint32_t transfer_bytes = 0) {
    if (!zinfo || !zinfo->pcie.enabled || zinfo->pcie.baseLatencyCycles == 0) return 0;

    uint32_t base = zinfo->pcie.baseLatencyCycles;
    double data_bytes = (transfer_bytes > 0) ? static_cast<double>(transfer_bytes) : 64.0;

    // Protocol overhead: header bytes reduce effective throughput
    double total_bytes = data_bytes + zinfo->pcie.headerBytes;

    // Serialization: ceil(total_bytes / bytesPerCycle) -- including protocol overhead
    uint32_t serCycles = 0;
    if (zinfo->pcie.bytesPerCycle > 0.0) {
        serCycles = static_cast<uint32_t>(
            std::ceil(total_bytes / zinfo->pcie.bytesPerCycle));
    }

    // Coherence overhead (average extra latency for coherent access)
    base += zinfo->pcie.coherenceExtraCycles;

    // SIMPLE model: hop count base + M/D/1 queuing contention
    // At zero load: rho~0, latMul~1.0 -> result ~ base+serCycles
    futex_lock(&zinfo->pcie.updateLock);

    zinfo->pcie.curPhaseAccesses++;

    // Phase-based smoothing (same approach as ZSim SimpleMemory M/D/1)
    uint64_t curPhase = zinfo->numPhases;
    if (curPhase != zinfo->pcie.lastPhase) {
        double alpha = 0.5;
        uint32_t phaseLen = zinfo->phaseLength;
        double curRate = (phaseLen > 0)
            ? static_cast<double>(zinfo->pcie.curPhaseAccesses) / phaseLen
            : 0.0;
        zinfo->pcie.smoothedPhaseRate =
            alpha * curRate + (1.0 - alpha) * zinfo->pcie.smoothedPhaseRate;
        zinfo->pcie.curPhaseAccesses = 0;
        zinfo->pcie.lastPhase = curPhase;
    }

    // Service time from actual transfer size
    double serviceTime = (zinfo->pcie.bytesPerCycle > 0.0)
        ? data_bytes / zinfo->pcie.bytesPerCycle
        : static_cast<double>(base);
    if (serviceTime < 1.0) serviceTime = 1.0;
    double serviceRate = 1.0 / serviceTime;

    double rho = zinfo->pcie.smoothedPhaseRate / serviceRate;
    if (rho > 0.95) rho = 0.95;
    if (rho < 0.0) rho = 0.0;

    // P-K formula for M/D/1: E[T] = D * (1 + rho / (2*(1-rho)))
    double latMul = 1.0 + 0.5 * rho / (1.0 - rho);
    uint32_t result = static_cast<uint32_t>((base + serCycles) * latMul + 0.5);

    futex_unlock(&zinfo->pcie.updateLock);
    return result;
}

/**
 * Two-layer bridge transfer latency (1.7.1). Deterministic host<->device
 * boundary charge = bridge latency (phy pipeline + protocol overhead) +
 * size/aggregate-bandwidth serialization. The phy latency is wire +
 * command-interface/MC pipeline (interposer HBM has NO SerDes). No phase M/D/1
 * so the boundary cost is reproducible run-to-run. Supersedes the flat
 * getPCIeLatency for system-scope co-sim; the flat model remains the fallback
 * for legacy configs with no sys.bridge block.
 */
/* (serial links calibrated): THE LINK'S ASPM L1. A transfer that finds the
 * host-device link idle for longer than its L1 entry timer finds it in L1 and
 * pays the L1 exit latency first; the idle time up to the timer was spent in L0.
 * One link: the state is global, on the reference (phase) clock the bridge's
 * cycles are in. The counters feed the link's idle energy (xingL1Exits,
 * xingL0IdleNs); the residency in L1 is the rest of the run. */
static std::mutex g_linkStateMutex;
static bool g_linkSeen = false;
static uint64_t g_linkFreeAt = 0;
static uint32_t linkL1ExitCharge(uint32_t xferCycles) {
    if (!zinfo || zinfo->bridge.l1EntryCycles == 0) return 0;
    std::lock_guard<std::mutex> g(g_linkStateMutex);
    const uint64_t now = zinfo->globPhaseCycles;
    uint32_t exitc = 0;
    if (!g_linkSeen || now > g_linkFreeAt + zinfo->bridge.l1EntryCycles) {
        exitc = zinfo->bridge.l1ExitCycles;
        __sync_fetch_and_add(&zinfo->xing.l1Exits, 1);
    }
    if (g_linkSeen && now > g_linkFreeAt) {
        const uint64_t l0 = std::min<uint64_t>(now - g_linkFreeAt, zinfo->bridge.l1EntryCycles);
        __sync_fetch_and_add(&zinfo->xing.l0IdleNs, l0 * 1000ull / std::max<uint32_t>(1, zinfo->freqMHz));
    }
    g_linkSeen = true;
    g_linkFreeAt = std::max(g_linkFreeAt, now) + exitc + xferCycles;
    return exitc;
}

static uint32_t getBridgeLatency(uint32_t transfer_bytes = 0) {
    if (!zinfo || !zinfo->bridge.enabled) return 0;
    uint32_t base = zinfo->bridge.phyLatencyCycles + zinfo->bridge.protocolOverheadCycles;
    uint32_t serCycles = 0;
    /* (serial links calibrated): the link's framing crosses with the payload */
    const uint32_t wire_bytes = transfer_bytes + zinfo->bridge.headerBytes;
    if (zinfo->bridge.bytesPerCycle > 0.0 && wire_bytes > 0) {
        serCycles = static_cast<uint32_t>(
            std::ceil(static_cast<double>(wire_bytes) / zinfo->bridge.bytesPerCycle));
    }
    return base + serCycles + linkL1ExitCharge(base + serCycles);
}

/**
 * Host<->device boundary transfer charge (cycles). Uses the two-layer bridge
 * model when a sys.bridge block is present (1.7.1), else falls back to the flat
 * getPCIeLatency (backward compat with pre-1.7.1 configs). NO_OFFLOAD baselines
 * never reach here (the g_cosim_no_offload guards return before the WORK path).
 */
static uint32_t boundaryTransferCycles(uint32_t transfer_bytes = 0) {
    if (zinfo && zinfo->bridge.enabled) return getBridgeLatency(transfer_bytes);
    return getPCIeLatency(transfer_bytes);
}

/**
 * Case-1 coherence FLUSH cycles charged on the host core at roi_begin (1.7.2).
 *
 * Unified address space (mode==0): the host writes back dirty INPUT lines and
 * invalidates OUTPUT lines before the device reads DRAM. Analytic upper bound
 * (HANDOFF ISSUE 3 F1): the whole input+output footprint is treated as dirty
 * writeback traffic (conservative-against-PIM), so
 *   cycles = flushFixedCycles + ceil(deltaBytes / writebackBytesPerCycle),
 * where deltaBytes is what THIS arrival's own walk found still in M -- the
 * data dirtied since the previous walk (1.11.62, every arrival
 * walks and every walk cleans, so each arrival measures its own delta and
 * nothing is divided), and flushFixedCycles is charged PER RANK because each
 * core issues its own flush instruction and stalls on it (1.11.62).
 * (1.11.59, this line still named `footprintBytes`,
 * the configured override that 1.11.40 stopped using and init.cpp now
 * refuses outright -- a formula naming a config key as its input, five
 * releases after the input became a measurement.)
 * Separate address space (mode==1): cache bypass (Case 2) -> NO flush; the
 * 1.7.1 bridge bulk-DMA path already prices the crossing, so return 0.
 * Deterministic (no phase M/D/1) so the boundary cost reproduces exactly.
 * NO_OFFLOAD baselines never reach the co-sim roi_begin block, so they are
 * never charged.
 */
/* 1.11.40 (the footprint is MEASURED). Walk every cache
 * and sum the lines in M -- exactly the bytes a writeback flush must move.
 *
 * Why this is the right quantity and the constant was not: a flush writes back
 * DIRTY LINES FROM CACHE. It cannot move more than the caches hold. The 16 MiB
 * default was 56.9x the host hierarchy here (32 KB L1D + 256 KB L2), i.e. not
 * an over-estimate but an impossibility, and it consumed 99.4% of the host's
 * simulated cycles on a 4096-element kernel.
 *
 * E (exclusive) lines are deliberately NOT counted: exclusive-but-clean needs
 * no writeback. That distinction is the reason to read MESI state rather than
 * estimate from occupancy or capacity.
 *
 * Registry scope: alu_core PEs carry no cache, so in a co-sim run every
 * registered cache is a host cache. The count is reported so that assumption is
 * visible; a cache-bearing PE type would require making this role-aware. */

/* ------------------------------------------------------------------------
 * 1.11.62: THE COHERENCE FLUSH -- ONE WALK AT EVERY RANK'S
 * ARRIVAL. This replaces the 1.11.57 "one epoch, one walk, N equal slices"
 * design. State the design before the code, because what is GONE (the
 * division, the remainder, the epoch open/close bookkeeping) is exactly what
 * made the previous two revisions wrong in ways that did not cancel.
 *
 * The history in two sentences. 1.11.55 measured at every rank's own arrival
 * and therefore counted one shared working set N times; 1.11.57 measured ONCE
 * at the first arrival, divided the footprint by the rank count and handed
 * every rank an equal slice. Audit round 4 then filed what the second design
 * had bought: the single walk happens at the FIRST arrival, so every line that
 * ranks 2..N dirty in their own pre-kernel prologue is invisible to it and --
 * in a corpus where every workload has exactly ONE offload -- is never charged
 * at all (D002); and a rank that missed the previous offload took a STALE
 * slice, measured before the current working set existed and already cleaned
 * out of the caches (D003).
 *
 * THE DESIGN, in four decisions.
 *
 * 1. EVERY ARRIVAL WALKS. When any participating rank reaches the flush point
 *    it performs its OWN measure-and-clean over the whole cache registry:
 *    measureAndCleanFlushDelta() visits every registered cache, takes each
 *    line that is in M to E under that cache's own bottom-cc lock, and unions
 *    the ADDRESSES of those lines into one set. De-duplicating by address
 *    rather than by cache level keeps the number right whatever the hierarchy
 *    does -- inclusive, non-inclusive, silently upgraded, three levels or one
 *    -- and the L1 write filter's wrAddr is dropped in the same pass
 *    (1.11.60, D004) so that a filtered store after the clean really does
 *    re-dirty the line instead of going missing.
 *
 * 2. THE WALK IS THE DEDUP. Because every walk CLEANS, the walk of arrival k
 *    finds exactly what has been dirtied since walk k-1: its DELTA. Arrival k
 *    charges THAT delta's bytes -- no division, no slice, no remainder. The
 *    sum over arrivals is every line that was dirty at some arrival, charged
 *    exactly once, so D4's invariant ("the working set is priced once,
 *    independent of rank count") now holds BY CONSTRUCTION -- cleaning IS the
 *    de-duplication -- rather than by an arithmetic identity that only held if
 *    all N ranks actually arrived. Data dirtied by a late rank AFTER an
 *    earlier walk is charged by the NEXT walker instead of vanishing with an
 *    epoch that never re-opens (D002 fixed). D003 goes with the slices: a rank
 *    that missed the previous offload just walks and charges its own delta,
 *    and no stale measurement survives anywhere to be re-served.
 *    Precisely: what is charged once is each line's DIRTY EPISODE, not each
 *    line address. A line still in M from before walk k is charged by walk k
 *    and by nobody else; a line the guest WRITES AGAIN between walk k and
 *    walk k+1 is charged twice, and it must be -- it is a second modification
 *    and a real second writeback. What can no longer happen is the same
 *    unmodified dirty line being billed to several ranks, which is exactly
 *    what 1.11.55 did and what the 1.11.57 division existed to undo.
 *
 * 3. THE FIXED COST IS PER RANK, AND THAT IS PHYSICAL (intended,
 *    not a defect). coherence.flushFixedCycles --
 *    emitted from coherence_flush_fixed_ns -- models ONE CORE issuing its own
 *    flush instruction and stalling on it. Every rank runs on its own host
 *    core and executes that instruction itself, so every rank pays that
 *    latency, exactly as N cores each executing a wbinvd each stall for one.
 *    What must not be replicated is the DATA: N cores flushing one shared
 *    coherent hierarchy write each dirty line back to memory once, and
 *    decision 2 is what guarantees it -- the second core's flush finds the
 *    first core's lines already clean and moves only what was re-dirtied since.
 *    So the fixed term is O(N) because N instructions really execute, while
 *    the byte term is O(working set) because the working set is written back
 *    once. Both halves now model the same event; 1.11.57's asymmetry (a fixed
 *    cost for N flushes beside bytes for one) is resolved in favour of the
 *    physics rather than by dividing the instruction latency N ways.
 *
 * 4. WHAT LOCKING THE WALK NEEDS. Two locks, at different scopes. The
 *    plugin-level mutex g_flushWalkMutex serialises WHO IS WALKING (it used to
 *    serialise who opens an epoch): walks by different ranks are strictly
 *    ordered, so two of them can never interleave and split one line's dirty
 *    bit across two deltas or count it into both. INSIDE a walk each cache is
 *    entered under its OWN bottom-cc lock -- the lock MESICC::startAccess
 *    takes -- one cache at a time, never two at once, with the tag read inside
 *    that lock (Cache::flushDirtyLines). An executing rank blocked on that
 *    cache simply waits, and no lock cycle can form with the hand-over-hand
 *    child -> tcc -> bcc order of the access path, because the walk never
 *    holds two cc locks. The blocking charge, fPtrs[tid].bblPtr(), stays
 *    OUTSIDE every lock (the 1.8.5 constraint: it feeds the phase system and
 *    can block there), so the walk mutex is never held across a blocking call.
 *
 * OMP AND SINGLE-RANK RUNS ARE UNCHANGED. With one participant exactly one
 * caller reaches the flush point per offload, so there is exactly one walk and
 * one fixed cost. That walk covers the same registry and charges the same
 * bytes the 1.11.57 opener charged when it divided a footprint by one and
 * added a zero remainder, and the cycle term is the same fixed + ceil(bytes /
 * writebackBytesPerCycle). Identical by inspection, term for term.
 *
 * STATISTICS. xingFlushBytes keeps its accumulation semantics: it sums the
 * deltas, so its total is what the old design called the epoch footprint F,
 * PLUS the late-dirty data F structurally could not see, PLUS anything
 * re-dirtied between two walks -- three quantities the old total was missing
 * for one reason each, and every one of them is real writeback traffic.
 * Expect the co-sim flush bytes to go UP against 1.11.57, never down; a run
 * whose ranks all arrive together and dirty nothing in between reproduces the
 * old number exactly. Every walk logs its
 * rank, its delta and the running cumulative; PIMID_FLUSH_TRACE puts the same
 * triple on stderr in a fixed machine-readable form so a gate can assert that
 * several walks happen with several ranks, that the second walk's delta
 * excludes the first walk's lines, and that a single-rank run walks once.
 * ------------------------------------------------------------------------ */

/* 1.11.62: flush-walk state. g_flushWalkMutex guards all of it AND
 * serialises the walks themselves. What is deliberately absent, versus
 * 1.11.57: the participant count divisor, the per-rank slice, the integer
 * remainder, the epoch id, the per-tid "already took its share" array and the
 * remaining-charges countdown. All six existed only to SHARE one measurement
 * between ranks that were not allowed to make their own; every arrival now
 * makes its own, so there is nothing to share and no epoch to open or close.
 * Nothing outside this file ever read that state (checked: g_flushEpoch* had
 * no reader anywhere in the tree, and zinfo->coherence.footprintMeasured is a
 * diagnostic field that no stat exports and no consumer parses), so no
 * per-offload epoch counter is retained. */
static std::mutex g_flushWalkMutex;
static uint64_t   g_flushWalkBytesTotal = 0;   // cumulative sum of every delta
static uint64_t   g_flushWalkCount      = 0;   // walks performed, for the log

/* Diagnostic only (1.11.62): how many callers are EXPECTED to reach the flush
 * point, so the one-time log line can say how many walks a reader should see.
 * It divides nothing -- that is the whole point of this revision. Only
 * thread-MPI shares a cache registry across ranks; a process-mode rank has its
 * own zsim instance and its own caches, so it is always its own single
 * participant. */
static inline uint32_t flushWalkersExpected() {
    if (!g_mpi_thread_mode) return 1u;
    return (g_mpi_rank_count > 0) ? g_mpi_rank_count : 1u;
}

/* ONE walk: measure and clean in the same locked pass. Caller holds
 * g_flushWalkMutex. Returns the DELTA in bytes -- the distinct line addresses
 * found in M, i.e. everything dirtied since the previous walk, because that
 * walk left the registry clean. *cleanedLines gets the per-level line count,
 * which is legitimately larger (one address held dirty at three levels is one
 * line of charge and three lines of cleaning) and is reported as the different
 * quantity it is (1.11.57, D004). */
static uint64_t measureAndCleanFlushDelta(uint64_t* cleanedLines, std::vector<Address>* linesOut) {
    *cleanedLines = 0;
    if (!zinfo) return 0;
    std::unordered_set<Address> distinct;
    const g_vector<Cache*>& all = zsimAllCaches();
    /* 1.12.18: the writebacks leave in the WALK's order -- caches in
     * registry order, each cache's lines in line-id (set-major) order, a line
     * at its first sighting -- deterministic, and the order a hardware flush
     * emits them. Address order (the 1.12.18 bug-7 sort) sent each 64 MB
     * per-thread malloc arena's lines in one run: with the PIM device's
     * contiguous per-bank layout (pagesPerUnit) every run is ONE bank, so a
     * controller queue full of one bank's writes drained the whole flush one
     * bank at a time (cosim_DDR5_mpi_gemv: 61,002 lines, 2.8 M DRAM cycles,
     * ~46 per write, the kernel then stalled ~12x). Arenas share their set
     * indices, so the walk alternates between them, and across the banks. */
    for (Cache* c : all) {
        if (!c) continue;
        *cleanedLines += c->flushDirtyLines(distinct, linesOut);
    }
    static bool said = false;
    if (!said) {
        said = true;
        info("[flush] every arrival at the flush point walks all %d registered "
             "cache(s) itself: distinct dirty line ADDRESSES measured and "
             "cleaned M -> E in one locked pass, so each walk returns the "
             "DELTA dirtied since the previous walk and the deltas sum to the "
             "working set exactly once (1.11.62). No inclusion assumption: a "
             "line held dirty at several levels is one line, and a line dirty "
             "only in an L1D (zsim upgrades E -> M silently in the child) is "
             "still seen. %u walker(s) expected per offload.",
             (int)all.size(), flushWalkersExpected());
    }
    return (uint64_t)distinct.size() * (uint64_t)zinfo->lineSize;
}

/* Perform THIS arrival's walk and hand back its delta. Returns false if the
 * flush is disabled for this run. The mutex is released before the caller
 * touches fPtrs[].bblPtr() -- see decision 4 above. */
static bool takeFlushWalkDelta(uint32_t tid, uint64_t* deltaBytes,
                               uint64_t* cumulativeBytes,
                               uint64_t* cleanedLines, uint64_t* walkIndex,
                               std::vector<Address>* linesOut) {
    if (!zinfo || !zinfo->coherence.enabled) return false;
    if (zinfo->coherence.mode != 0) return false;  // separate = cache bypass, no flush
    /* 1.11.62: the gate hook. Read once; the fast path is the
     * common case where it is off and this is a predictable load. */
    static const bool flushTrace = (getenv("PIMID_FLUSH_TRACE") != nullptr);
    std::lock_guard<std::mutex> lk(g_flushWalkMutex);
    uint64_t cleaned = 0;
    const uint64_t delta = measureAndCleanFlushDelta(&cleaned, linesOut);
    g_flushWalkBytesTotal += delta;
    g_flushWalkCount++;
    /* 1.11.57, restated for 1.11.62: footprintMeasured is a
     * DIAGNOSTIC field that no stat exports and no consumer reads. It now
     * holds the CUMULATIVE measured dirty bytes -- the sum of every walk's
     * delta, which is the whole working set the flush has written back so far
     * and equals zinfo->xing.flushBytes. Anyone exporting it as a stat must
     * export it beside xing.flushBytes under that name. */
    zinfo->coherence.footprintMeasured = g_flushWalkBytesTotal;
    *deltaBytes      = delta;
    *cumulativeBytes = g_flushWalkBytesTotal;
    *cleanedLines    = cleaned;
    *walkIndex       = g_flushWalkCount;
    if (flushTrace) {
        /* Fixed, machine-readable, one line per walk, emitted under the same
         * mutex as the walk so the ordering on stderr is the walk ordering.
         * `rank` is the zsim tid of the walking thread: one thread per rank
         * reaches this point, and the plugin carries no other rank id. */
        fprintf(stderr, "[flush-walk] rank=%u delta=%llu cumulative=%llu\n",
                (unsigned)tid, (unsigned long long)delta,
                (unsigned long long)g_flushWalkBytesTotal);
        fflush(stderr);
    }
    return true;
}

/**
 * Apply the Case-1 coherence flush charge on the host core running `tid` at
 * roi_begin, BEFORE the device migration (thread still on its host core, so the
 * cost lands on the host and is inside the ROI/task window). Uses the synthetic
 * BblInfo path (like the bridge WORK charge) because the ooo host core does not
 * override addDelay. Accumulates the flush stats.
 */
static void chargeCoherenceFlush(uint32_t tid) {
    uint64_t deltaBytes = 0, cumulativeBytes = 0, cleanedLines = 0, walkIdx = 0;
    std::vector<Address> wbLines;   // 1.12.18 (bug 7)
    if (!takeFlushWalkDelta(tid, &deltaBytes, &cumulativeBytes, &cleanedLines,
                            &walkIdx, zinfo->flushHostMems ? &wbLines : nullptr))
        return;
    /* 1.12.18: (bug 7) THE WRITEBACKS REACH THE HOST MEMORY CONTROLLER. The
     * walk cleaned these lines, i.e. wrote them back to memory; they were
     * priced array-side only (a 0.5 row-miss stand-in) and never reached the
     * host controller or its replay. Each line now goes to its controller
     * (the SplitAddrMemory rule, line % n, controller-local line / n) at the
     * flush instant, in address order (deterministic), outside every walk
     * lock: one write in the controller's count (McPAT MC memory_writes, the
     * host-originated array class) and, with the host replayed, one write
     * request (source_id 1) whose ACTs and row state the controller counts.
     * The flush runs at the co-sim roi_begin offload, after the traffic
     * counters are rebased, so it lands in the ROI window. */
    /* 1.11.62: the FIXED term is charged per rank because each
     * core issues its own flush instruction and stalls on it -- see decision 3
     * of the design block. 1.11.62: the DATA term is this
     * arrival's own delta, which is what this rank's flush actually has to
     * move, because the previous walker already wrote back what it found. */
    uint64_t flushCyc = zinfo->coherence.flushFixedCycles;
    if (zinfo->coherence.writebackBytesPerCycle > 0.0 && deltaBytes > 0) {
        flushCyc += (uint64_t)std::ceil(
            (double)deltaBytes / zinfo->coherence.writebackBytesPerCycle);
    }
    /* (1.13.2): this flush's fence (its writebacks are tagged with it while they are recorded) */
    const uint32_t fid = (zinfo->flushHostMems && !zinfo->flushHostMems->empty() && !wbLines.empty()) ? ++g_flushFenceId : 0;
    if (zinfo->flushHostMems && !zinfo->flushHostMems->empty() && !wbLines.empty()) {
        /* 1.12.18: the writebacks leave in the WALK's order
         * (measureAndCleanFlushDelta), not sorted, and PACED over the flush
         * the core is charged for: line i at cyc + i x flushCyc / lines. All
         * at one instant (the bug-7 form) gave every line one replay stamp,
         * and the replay orders equal stamps by address: each 64 MB
         * per-thread malloc arena became one run of writes to ONE bank (the
         * device's contiguous per-bank layout, pagesPerUnit), the controller
         * queue held ~1.4 banks, and cosim_DDR5_mpi_gemv drained its 61,002
         * flush lines one bank at a time (2.7 M DRAM cycles, 0.035 commands
         * per cycle; the kernel then ran ~12x long). */
        const g_vector<SimpleMemory*>& hm = *zinfo->flushHostMems;
        const uint64_t n = hm.size();
        const uint64_t cyc = cores[tid] ? cores[tid]->getCycles() : 0;
        const uint32_t src = getCid(tid);
        /* 1.12.18 (bug B3): thread-MPI co-sim flushes at the KERNEL-ENTRY
         * barrier, and the first rank there flushes (walk #1: the whole
         * pre-ROI footprint, ~61k lines on the smoke gemv) BEFORE the barrier
         * takes the ROI baseline: its writebacks were rebased out of the host
         * controller's counts and never reached the replay (no record before
         * mpiNocBaselined), while shared-memory co-sim flushes after its
         * roi_begin rebase. They are held here and sent the instant the
         * baseline is taken (flushHeldWritebacks), on the flushing core's
         * clock then: inside the ROI, counted and replayed as in phase mode. */
        if (g_mpi_thread_mode && !mpi_roi_baselined) {
            std::lock_guard<std::mutex> g(g_heldFlushMutex);
            for (size_t i = 0; i < wbLines.size(); i++)
                g_heldFlush.push_back(HeldFlushLine{wbLines[i], src, (uint64_t)i * flushCyc / wbLines.size(), fid});
        } else {
            DramEpochReplay::fenceTag(fid);
            for (size_t i = 0; i < wbLines.size(); i++)
                hm[wbLines[i] % n]->flushWriteback(wbLines[i] / n, cyc + (uint64_t)i * flushCyc / wbLines.size(), src);
            DramEpochReplay::fenceTag(0);
            flushFenceSeal(fid);
        }
        __sync_fetch_and_add(&zinfo->xing.flushMcLines, (uint64_t)wbLines.size());
    }
    /* (1.13.2): the PEs this flush precedes start once its writebacks are in their banks: a thread-MPI rank's own PE (the
     * core of its thread's next device access), otherwise every device core (the region's PEs start at the doorbell) */
    if (fid) {
        if (g_mpi_thread_mode) DramEpochReplay::fenceNextDeviceCore(fid);
        else flushFenceDevice(fid);
    }


    /* 1.11.62: the bytes are booked whether or not there are
     * cycles to inject. The walk has already CLEANED those lines, so if the
     * accounting were skipped here they could never be counted by any later
     * walk -- the D002 loss, re-created at the exit. Only the timeline
     * injection is conditional (a zero-cycle synthetic BBL is not an event).
     * At the shipped defaults flushFixedCycles is 400, so this branch is not
     * taken in any emitted configuration. */
    if (flushCyc > 0) {
        uint32_t fc = (uint32_t)std::min<uint64_t>(flushCyc, 0xFFFFFFFFull);
        BblInfo* bbl = createSimpleBblInfo(fc, 0, true);  // 1.11.7: no phantom fetch; 1.11.16: injected charge
        fPtrs[tid].bblPtr(tid, 0, bbl);                   // OUTSIDE every lock (1.8.5)
    }
    __sync_fetch_and_add(&zinfo->xing.flushBytes, deltaBytes);
    __sync_fetch_and_add(&zinfo->xing.count, 1);
    __sync_fetch_and_add(&zinfo->coherence.flushCount, 1);
    __sync_fetch_and_add(&zinfo->coherence.flushCyclesCharged, flushCyc);
    /* 1.11.62: the log states the three quantities the design
     * rests on -- the rank that walked, the DELTA it charged, and the running
     * cumulative, whose final value is the whole working set priced once.
     * (1.11.57, D004: the per-level cleaned count is a different quantity from
     * the charged bytes and stays under its own name.) */
    info("Thread %d: Case-1 coherence flush, walk #%llu (rank %u delta %llu B "
         "-> %llu cycles, of which %llu fixed; cumulative %llu B over %llu "
         "walk(s), each line charged once because every walk cleans; %llu "
         "cache line(s) taken M -> E across %zu caches at all levels)",
         tid, (unsigned long long)walkIdx, (unsigned)tid,
         (unsigned long long)deltaBytes, (unsigned long long)flushCyc,
         (unsigned long long)zinfo->coherence.flushFixedCycles,
         (unsigned long long)cumulativeBytes, (unsigned long long)walkIdx,
         (unsigned long long)cleanedLines, zsimAllCaches().size());
}

/* OS mode: the same flush as chargeCoherenceFlush (the walk, its writebacks to the host memory controllers paced over
 * the flush from the walking core's clock on the host's axis, the counters), without the charge: it returns the flush's
 * cycles (host cycles), which the caller charges where the flush belongs (at a launch: the launching core and the PEs'
 * start; at a continuation's region start: its PE). 0 when the run makes no flush. */
static uint64_t sysFlushWalk(uint32_t tid, bool atRoiStart, uint32_t* fence) {
    if (fence) *fence = 0;
    uint64_t deltaBytes = 0, cumulativeBytes = 0, cleanedLines = 0, walkIdx = 0;
    std::vector<Address> wbLines;
    if (!takeFlushWalkDelta(tid, &deltaBytes, &cumulativeBytes, &cleanedLines,
                            &walkIdx, zinfo->flushHostMems ? &wbLines : nullptr))
        return 0;
    uint64_t flushCyc = zinfo->coherence.flushFixedCycles;
    if (zinfo->coherence.writebackBytesPerCycle > 0.0 && deltaBytes > 0)
        flushCyc += (uint64_t)std::ceil((double)deltaBytes / zinfo->coherence.writebackBytesPerCycle);
    if (zinfo->flushHostMems && !zinfo->flushHostMems->empty() && !wbLines.empty()) {
        const g_vector<SimpleMemory*>& hm = *zinfo->flushHostMems;
        const uint64_t n = hm.size();
        uint64_t cyc = (tid < MAX_THREADS && cores[tid]) ? cores[tid]->getCycles() : 0;   // the walking core's own clock
        uint32_t src = getCid(tid);
        if (atRoiStart) {
            /* a continuation's flush at its region's start (the walk runs on its PE): the host's lines leave from the
             * host, at the region's start, as SE mode's roi_begin flush does: stamped on the first host core's clock
             * from its ROI origin, so they sit before the PE's accesses, which follow the flush's charge */
            for (uint32_t c = 0; c < zinfo->numCores; c++) {
                if (zinfo->cores[c] && !zinfo->cores[c]->pimidDeviceGrid()) {
                    const int64_t o = PEMemoryInterface::roiOriginOf(c);
                    src = c;
                    cyc = o > 0 ? (uint64_t)o : 0;
                    break;
                }
            }
        }
        const uint32_t fid = ++g_flushFenceId;   // (1.13.2): the flush's fence; the caller fences the PEs it precedes
        DramEpochReplay::fenceTag(fid);
        for (size_t i = 0; i < wbLines.size(); i++)
            hm[wbLines[i] % n]->flushWriteback(wbLines[i] / n, cyc + (uint64_t)i * flushCyc / wbLines.size(), src);
        DramEpochReplay::fenceTag(0);
        flushFenceSeal(fid);
        if (fence) *fence = fid;
        __sync_fetch_and_add(&zinfo->xing.flushMcLines, (uint64_t)wbLines.size());
    }
    __sync_fetch_and_add(&zinfo->xing.flushBytes, deltaBytes);
    __sync_fetch_and_add(&zinfo->xing.count, 1);
    __sync_fetch_and_add(&zinfo->coherence.flushCount, 1);
    __sync_fetch_and_add(&zinfo->coherence.flushCyclesCharged, flushCyc);
    info("Thread %d: Case-1 coherence flush, walk #%llu (rank %u delta %llu B "
         "-> %llu cycles, of which %llu fixed; cumulative %llu B over %llu "
         "walk(s), each line charged once because every walk cleans; %llu "
         "cache line(s) taken M -> E across %zu caches at all levels)",
         tid, (unsigned long long)walkIdx, (unsigned)tid,
         (unsigned long long)deltaBytes, (unsigned long long)flushCyc,
         (unsigned long long)zinfo->coherence.flushFixedCycles,
         (unsigned long long)cumulativeBytes, (unsigned long long)walkIdx,
         (unsigned long long)cleanedLines, zsimAllCaches().size());
    return flushCyc;
}

/**
 * Kernel LAUNCH cost (cycles) charged on the host core at the offload doorbell
 * (1.7.3, HANDOFF ISSUE 2). Composed of documented components:
 *   - doorbellCycles: user-mode doorbell write + cmd-packet formation (no syscall)
 *   - dispatchCycles: the HIP/CUDA-launch-analog runtime/OS software cost
 *   - a small cmd packet crossing the bridge (host->device) via getBridgeLatency
 *   - a small ack packet crossing the bridge back (device->host)
 * Anchor: real GPU kernel-launch latency is ~5-20us; the decomposed defaults
 * (~300ns doorbell + ~5us dispatch + ~tens of ns bridge) sit at that band's low
 * end. Deterministic: the fixed cycle terms plus the deterministic 1.7.1 bridge
 * crossings reproduce exactly run-to-run. DDR5 vs HBM3 differ ONLY in the bridge
 * component (phy pipeline + aggregate bandwidth); doorbell/dispatch are shared.
 * NO_OFFLOAD baselines never reach a co-sim doorbell, so they are never charged.
 */
static uint64_t launchCostCycles() {
    if (!zinfo || !zinfo->launch.enabled) return 0;
    uint64_t cyc = (uint64_t)zinfo->launch.doorbellCycles + zinfo->launch.dispatchCycles;
    // cmd packet crosses the bridge to the device; ack packet returns. Reuse the
    // 1.7.1 two-layer bridge crossing so per-tech phy/bandwidth is priced.
    cyc += getBridgeLatency(zinfo->launch.cmdBytes);
    cyc += getBridgeLatency(zinfo->launch.ackBytes);
    return cyc;
}

/**
 * Apply the kernel launch cost on the host core running `tid` at the offload
 * doorbell, BEFORE the device migration (thread still on its host core, so the
 * cost lands on the host and is inside the ROI/task-region window -- exactly
 * like chargeCoherenceFlush). Uses the synthetic BblInfo path because the ooo
 * host core does not override addDelay. Accumulates the launch stats.
 */
static void chargeLaunchCost(uint32_t tid) {
    uint64_t launchCyc = launchCostCycles();
    if (launchCyc == 0) return;
    uint32_t lc = (uint32_t)std::min<uint64_t>(launchCyc, 0xFFFFFFFFull);
    BblInfo* bbl = createSimpleBblInfo(lc, 0, true);  // 1.11.7: no phantom fetch; 1.11.16: injected charge
    fPtrs[tid].bblPtr(tid, 0, bbl);
    /* 1.11.7: the cmd packet crosses h2d, the ack returns d2h -- both are
     * real crossings and count as such. */
    __sync_fetch_and_add(&zinfo->xing.h2dBytes, (uint64_t)zinfo->launch.cmdBytes);
    __sync_fetch_and_add(&zinfo->xing.d2hBytes, (uint64_t)zinfo->launch.ackBytes);
    __sync_fetch_and_add(&zinfo->xing.count, 2);
    __sync_fetch_and_add(&zinfo->launch.launchCount, 1);
    __sync_fetch_and_add(&zinfo->launch.launchCyclesCharged, launchCyc);
    info("Thread %d: kernel launch cost at offload doorbell (doorbell %u + dispatch %u + bridge cmd/ack -> %llu cycles)",
         tid, zinfo->launch.doorbellCycles, zinfo->launch.dispatchCycles,
         (unsigned long long)launchCyc);
}

/**
 * Drain/commit pending synthetic host charges before the host->device migration.
 *
 * The OOO host core commits a BBL's cycles only when the FOLLOWING BBL is
 * decoded (decodeCycle pipeline lag); sched->leave()/finish() at migration does
 * NOT drain the window, so the LAST synthetic BBL issued before migration would
 * be dropped from the host core's cycle count. Without this drain the coherence
 * flush (1.7.2) landed only because the launch BBL happened to follow it, and
 * the launch BBL itself was lost. Issuing one trailing minimal BBL forces the
 * real flush+launch charges to retire onto the host timeline; this 1-instr
 * trailer becomes the new (negligible, ~1 cycle) orphan. Call AFTER the last
 * pre-migration host charge and BEFORE thread_domain flips to DOMAIN_DEVICE.
 */
static void drainHostCharges(uint32_t tid) {
    if (tid >= MAX_THREADS || !thread_initialized[tid]) return;
    BblInfo* bbl = createSimpleBblInfo(1, 4, true);  // 1.11.16: injected trailer
    fPtrs[tid].bblPtr(tid, 0, bbl);
}

/* Co-sim ROI offload entry for a thread that executes zsim_roi_begin() (the
 * opener). Factored out of the ROI_BEGIN handlers because the thread-MPI
 * branch RETURNS before the legacy inline block -- which meant no thread
 * ever opened the device window in thread-MPI runs (defect #14's deeper
 * layer: 'ROI offload begin' count was 0 while 'end' fired). Both paths and
 * both handler twins now share this one sequence. */
static void cosimRoiBeginOffload(uint32_t tid) {
    if (!(g_cosim_mode && !g_cosim_no_offload && tid < MAX_THREADS)) return;
    if (g_sysMode) return;   // system mode: the thread stays on its host core; the guest's driver launches the PE device
    /* Thread-MPI: this rank already migrated in at the kernel-entry barrier
     * (flush+launch charged there); its roi_begin is just the marker. */
    if (g_mpi_thread_mode && thread_domain[tid].load() == DOMAIN_DEVICE) return;
    // PART A (1.7.2): Case-1 coherence flush charged on the HOST core BEFORE
    // the device migration (thread still on its host core), so the writeback
    // cost lands on the host and inside the ROI/task window.
    chargeCoherenceFlush(tid);
    // PART B (1.7.3): kernel LAUNCH cost charged on the HOST core at the
    // offload doorbell, also before the device migration.
    chargeLaunchCost(tid);
    // Retire the flush+launch synthetic BBLs onto the host timeline before
    // the migration drops the last one.
    drainHostCharges(tid);
    cosimLaunchNote(tid);   // (1.12.202): launch causality (thread-MPI; applied when it runs on its PE)
    if (g_spCut && !g_mpi_thread_mode && tid < MAX_THREADS && cids[tid] < zinfo->numCores && zinfo->cores[cids[tid]]) {
        /* 1.12.18: the device's ROI starts at the doorbell
         * on the host's ROI-relative clock (PEMemoryInterface::spDevShift). */
        const uint32_t hc = cids[tid];
        PEMemoryInterface::spDevShift() = PEMemoryInterface::cutRoiRel(hc, zinfo->cores[hc]->pimidRawCycle());   // 1.12.18 (W9): the raw clock (cutRoiRel converts)
        g_spDoorbellCore = hc;   // (1.12.220): see recExtendRunTime
        g_spDoorbellAt = PEMemoryInterface::spDevShift(); g_spHostLast = ~0u; g_spPeLeft = ~0u;   // (1.14.27)
    }
    thread_domain[tid].store(DOMAIN_DEVICE);
    // 1.8.4 ROI window: first opener initializes the population; any later
    // opener (kernels where every rank calls roi_begin) just joins it.
    if (!g_in_device_region.exchange(true)) {
        g_deviceWorkers.store(1);
    } else {
        g_deviceWorkers.fetch_add(1);
    }
    if (g_mpi_thread_mode) markRankEntered(tid);   // (1.12.170)
    g_roiClosing.store(false);
    if (!g_mpi_thread_mode)
        g_roi_offload_window.store(true, std::memory_order_release);   // 1.11.94
    ++offload_count;
    if (thread_initialized[tid]) {
        uint32_t cid = cids[tid];
        if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
            if (g_detOrder && detActive() && tid < MAX_THREADS) { if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1); }   // (1.12.123): its re-join is awaited
            /* (1.12.270): the host core the doorbell thread leaves keeps the clock it stopped at and no thread runs on it
             * in the window, so it is VACATED (out of the consistent cut until a thread binds to it again, setCid), as
             * detachThreadForMigration marks every other move onto the device. Left ACTIVE it held a single-process
             * cut at the doorbell for the whole ROI: the device records, stamped past the doorbell (spDevShift), were
             * folded only at the end, so every device access kept the bootstrap price and no balance was applied. */
            if (g_spCut && cid < MAX_THREADS) g_coreRoiState[cid].store(3, std::memory_order_release);
            zinfo->sched->leave(procIdx, tid, cid);
        }
        zinfo->sched->finish(procIdx, tid);
        thread_initialized[tid] = false;
        clearCid(tid);
    }
    ensureThreadInit(tid);  // device mask
    info("Thread %d: ROI offload begin (co-sim)", tid);
}

/* ---- OS mode: PIMID's MPI library on the PEs (every rank continues on the PE of its number, guest/libpimid) ----
 * The library's transport lives in guest memory and its waits spin on the PEs, so a waiting rank's time is the
 * time its PE spins; the comm and runtime windows, the registrations and the barrier are sysMpiOp's (above). The timing ops carry the rank's parameter block in %rdx, read and
 * written as guest memory of the PE. A message is priced as in SE mode: SEND stamps the send time (the PE core's
 * clock) and charges the message's latency over the device's in-memory network (mpiMessageLatency) on the sender;
 * RECV advances the receiver to the arrival (send time + contention wait + latency) when its clock is earlier; TIME
 * stamps a barrier arrival, ADVANCE moves the core to the barrier's release, CONTEND charges the sender's link
 * wait. The PIM runtime primitives (RT_*) are not applied: RT_QUERY leaves its answer 0. */
#define ZSIM_MAGIC_OP_SYS_IMAGE_RANGE 3096   // libpimid: %rdx -> {lo, hi} of the program's own data (more than one rank)
/* a charge of a timing op on a rank's PE, in the PE core's own cycles (as SE mode charges them); kept by a rewind */
static void sysMpiCharge(unsigned vcpu, uint32_t tid, uint64_t c) {
    if (!c) return;
    Core* core = tid < MAX_THREADS ? cores[tid] : nullptr;
    if (!core) { sysCharge(tid, pimidDevToHost(c)); return; }   // no core yet: pending, in host cycles (a PE runs on the device clock)
    core->addDelay((uint32_t)std::min<uint64_t>(c, 0xFFFFFFFFull));
    if (vcpu < MAX_VCPUS) { g_sysMpiCpu[vcpu].charged += c; g_sysMpiCpu[vcpu].opCyc += c; }
}
/* the PE's clock now, in its core's cycles (the pending costs are host cycles) */
static uint64_t sysMpiNow(uint32_t tid) {
    Core* c = tid < MAX_THREADS ? cores[tid] : nullptr;
    const uint64_t pend = tid < MAX_THREADS ? g_sysPendCycles[tid] : 0;
    if (!c) return pend;
    return c->getCycles() + (c->pimidDeviceGrid() ? pimidHostToDev(pend) : pend);
}
/* a comm or runtime window opened or closed on a PE: parked while one is open; the cycles rewound when the last closes */
static void sysMpiWindow(unsigned vcpu, uint32_t tid) {
    SysMpiCpu& M = g_sysMpiCpu[vcpu];
    Core* c = tid < MAX_THREADS ? cores[tid] : nullptr;
    const bool unpriced = M.win || M.rt;
    if (c && g_sysPendCycles[tid]) {   // the costs pending so far belong to the side of the boundary they were incurred on
        const uint64_t pnd = g_sysPendCycles[tid];
        c->addDelay((uint32_t)std::min<uint64_t>(c->pimidDeviceGrid() ? pimidHostToDev(pnd) : pnd, 0xFFFFFFFFull));
        g_sysPendCycles[tid] = 0;
    }
    if (c) c->pimidCommParked = unpriced;
    if (unpriced && !M.unpriced) {
        M.unpriced = 1; M.have = c ? 1 : 0; M.saved = c ? c->getCycles() : 0; M.charged = 0; M.cid = tid < MAX_THREADS ? cids[tid] : ~0u;
    } else if (!unpriced && M.unpriced) {
        M.unpriced = 0;
        if (c && M.have && tid < MAX_THREADS && cids[tid] == M.cid && sysTimedNow()) {
            const uint64_t now = c->getCycles();
            const uint64_t g = now > M.saved ? now - M.saved : 0;
            const uint64_t rw = g > M.charged ? g - M.charged : 0;
            if (rw) { c->pimidRewindCycles(rw); M.rewound += rw; }
        }
    }
}
/* a runtime event's primitive on a PE: rtCostAt's, for a thread on a PE */
static uint64_t sysMpiRtCost(int kind, uint32_t P) {
    if (g_rt.table[kind] != RTT_BARRIER || P < 2) return rtCost(kind, P);
    uint64_t net = 0; uint32_t T = 1;
    if (!rtNetCost(kind == RTK_OMP_LAUNCH, P, &net, &T)) return rtCost(kind, P);
    const uint64_t local = rtCost(kind, T);
    return (kind == RTK_MPI_BARRIER) ? local : local + net;
}
static bool sysGuestRead16(uint64_t va, uint64_t r[2]) {
    GByteArray* b = g_byte_array_sized_new(16);
    const bool ok = qemu_plugin_read_memory_vaddr(va, b, 16) && b->len == 16;
    if (ok) memcpy(r, b->data, 16);
    g_byte_array_free(b, TRUE);
    return ok;
}
static uint64_t sysCurRoot() {
    uint64_t v = 0;
    if (!readGuestReg(g_sysCr3Reg.load(std::memory_order_acquire), &v)) return 0;
    return sysRootOf(v);
}
/* the registration ops (any CPU, before the region) and a rank's window, runtime and barrier ops on its PE; true: handled */
static bool sysMpiOp(unsigned vcpu, uint32_t tid, uint64_t op) {
    if (vcpu >= MAX_VCPUS) return false;
    const uint32_t o = (uint32_t)op;
    const bool pe = g_sysPeOfVcpu[vcpu] != 0;
    if (o == ZSIM_MAGIC_OP_MPI_REGISTER || o == ZSIM_MAGIC_OP_MPI_TRANSPORT_RANGE || o == ZSIM_MAGIC_OP_SYS_IMAGE_RANGE) {
        uint64_t a = 0, r[2] = {0, 0};
        if (o != ZSIM_MAGIC_OP_MPI_REGISTER && (!readRdx(&a) || !a || !sysGuestRead16(a, r))) return o != ZSIM_MAGIC_OP_MPI_REGISTER;
        const uint64_t root = pe ? sysRootOf(g_sysCpu[vcpu].cr3) : sysCurRoot();
        if (!root) return o != ZSIM_MAGIC_OP_MPI_REGISTER;
        std::lock_guard<std::mutex> g(g_sysMpiMu);
        uint32_t n = g_sysMpiProcN.load(std::memory_order_relaxed), i = 0;
        while (i < n && g_sysMpiProc[i].root != root) i++;
        if (i == n) {
            if (n == kSysMpiProcs) return o != ZSIM_MAGIC_OP_MPI_REGISTER;
            g_sysMpiProc[n] = SysMpiProc{};
            g_sysMpiProc[n].root = root;
        }
        SysMpiProc& P = g_sysMpiProc[i];
        if (o == ZSIM_MAGIC_OP_MPI_REGISTER) P.ranks++;
        else if (o == ZSIM_MAGIC_OP_MPI_TRANSPORT_RANGE) {
            panic("[mpi] magic op 2060 (the emulation transport's memory) is retired since 1.13.2, with that transport: "
                  "the guest image's MPI library is of an earlier release");
        } else if (o == ZSIM_MAGIC_OP_SYS_IMAGE_RANGE && r[1] > r[0] && P.nImg < kSysMpiImg) {
            P.imgLo[P.nImg] = r[0]; P.imgHi[P.nImg] = r[1]; P.nImg++;
        }
        if (i == n) g_sysMpiProcN.store(n + 1, std::memory_order_release);
        return o != ZSIM_MAGIC_OP_MPI_REGISTER;   // a registration of the parameter block goes on as before
    }
    if (!pe || sysMpiProcOfPe(vcpu) < 0) return false;
    SysMpiCpu& M = g_sysMpiCpu[vcpu];
    const bool timed = sysTimedNow();
    if (o == ZSIM_MAGIC_OP_MPI_COMM_BEGIN || o == ZSIM_MAGIC_OP_MPI_COMM_END) {
        M.win = (o == ZSIM_MAGIC_OP_MPI_COMM_BEGIN) ? 1 : 0;
        M.waitV = 0;   // (1.13.2)
        if (M.win && timed) M.wins++;
        sysMpiWindow(vcpu, tid);
        return true;
    }
    if (o == ZSIM_MAGIC_OP_MPI_BARRIER) {   // the barrier among the ranks' PEs over the in-memory network (as in SE mode)
        const SysMpiProc& P = g_sysMpiProc[M.proc];
        uint64_t net = 0; uint32_t T = 1;
        if (timed && P.ranks > 1 && rtNetCost(false, P.ranks, &net, &T) && net) {
            sysMpiCharge(vcpu, tid, net);
            M.bars++; M.barCyc += net;
            if (zinfo) { __sync_fetch_and_add(&zinfo->mpiStats.barrierCount, 1); __sync_fetch_and_add(&zinfo->mpiStats.totalLatency, net); }
        }
        return true;
    }
    if (!isRtMagicOp(op)) return false;
    uint64_t a = 0;
    if (o == ZSIM_MAGIC_OP_RT_QUERY) {   // the PIM runtime applies to a PE (simulation.pim_runtime.enabled)
        if (readRdx(&a) && a) {
            const uint64_t v = g_rt.enabled ? 1 : 0;
            GByteArray* gb = g_byte_array_new();
            g_byte_array_append(gb, (const guint8*)&v, sizeof(v));
            qemu_plugin_write_memory_vaddr(a, gb);
            g_byte_array_free(gb, TRUE);
        }
        return true;
    }
    if (!g_rt.enabled) return true;
    if (o == ZSIM_MAGIC_OP_RT_BEGIN || o == ZSIM_MAGIC_OP_RT_END) {
        M.rt = (o == ZSIM_MAGIC_OP_RT_BEGIN) ? 1 : 0;
        if (M.rt && timed) M.rtWins++;
        sysMpiWindow(vcpu, tid);
        return true;
    }
    if (o == ZSIM_MAGIC_OP_RT_EVENT && timed && readRdx(&a)) {
        const int kind = (int)(a & 0xffffffffu);
        if (kind < RTK_MPI_P2P || kind > RTK_MPI_BARRIER) panic("[pim-runtime] RT_EVENT kind %d is not an MPI event", kind);
        const uint64_t c = sysMpiRtCost(kind, (uint32_t)(a >> 32));
        if (tid < MAX_THREADS && cids[tid] < MAX_THREADS) { g_rtCnt[cids[tid]][kind]++; g_rtCyc[cids[tid]][kind] += c; }
        M.rtEv++; M.rtCyc += c;
        sysMpiCharge(vcpu, tid, c);
    }
    return true;
}
struct SysMpiParams {   // = PimidMpiParams (zsim_hooks.h, pimid_mpi.cpp)
    uint32_t src_pe, dst_pe;
    uint64_t msg_size, msg_id, sim_now, sim_send_time, sim_contend_wait, noc_lat;
    uint32_t noc_detailed, sim_now_freq_mhz;
    uint32_t flags, pad_;   // (1.13.2): kMpiFlag*
};
static_assert(sizeof(SysMpiParams) == 72, "the guest's MPI parameter block");
/* (1.13.2) OS mode: the one-copy transport's ops of a rank on its PE (SE mode: mpiTransportOp). Rank r runs on PE r. */
static bool sysGuestRead(uint64_t va, void* dst, uint32_t n);
static bool sysGuestWrite(uint64_t va, const void* src, uint32_t n);
static std::mutex g_sysAnyMu;   // the messages posted and not received, per process: (source, destination) -> stamps
static std::map<std::tuple<int32_t, uint32_t, uint32_t>, std::deque<uint64_t>> g_sysAnyPend;
static void sysAnyNote(int32_t proc, uint32_t src, uint32_t dst, uint64_t stamp, bool post) {
    std::lock_guard<std::mutex> g(g_sysAnyMu);
    auto& q = g_sysAnyPend[std::make_tuple(proc, src, dst)];
    if (post) { q.push_back(stamp); return; }
    for (auto it = q.begin(); it != q.end(); ++it) if (*it == stamp) { q.erase(it); return; }
    if (!q.empty()) q.pop_front();
}
/* MPI_ANY_SOURCE (as cutWakeBound's decision in SE mode): the source of the earliest-stamped message posted to rank me,
 * once no rank can still post it an earlier one. A rank's bound: its clock (the clock its comm window started at, while
 * it is in one); a rank waiting for a message from q (MPI_WAIT_PEER) no earlier than the message q posted it, or q's
 * bound; for any source, the earliest of those posted to it and the other ranks' bounds; at a barrier, the other ranks'
 * bounds. -1: not decided yet. */
static int32_t sysAnySource(unsigned vcpu, uint32_t me) {
    const int32_t pi = sysMpiProcOfPe(vcpu);
    if (pi < 0) return -1;
    const uint32_t N = std::min<uint32_t>(g_sysMpiProc[pi].ranks, 1024);
    std::lock_guard<std::mutex> g(g_sysAnyMu);
    auto head = [&](uint32_t s, uint32_t d, uint64_t* t) -> bool {
        auto it = g_sysAnyPend.find(std::make_tuple(pi, s, d));
        if (it == g_sysAnyPend.end() || it->second.empty()) return false;
        *t = it->second.front();
        return true;
    };
    uint64_t T = ~0ull;
    int32_t pick = -1;
    for (uint32_t s = 0; s < N; s++) { uint64_t t; if (s != me && head(s, me, &t) && t < T) { T = t; pick = (int32_t)s; } }
    if (pick < 0 || !sysTimedNow()) return pick;
    std::vector<int32_t> vOf(N, -1);   // rank r's PE's vCPU
    for (unsigned v = 0; v < MAX_VCPUS; v++)
        if (g_sysPeOfVcpu[v] && g_sysPeOfVcpu[v] - 1 < N && sysMpiProcOfPe(v) == pi) vOf[g_sysPeOfVcpu[v] - 1] = (int32_t)v;
    std::vector<uint64_t> clk(N, 0), L(N, 0);
    std::vector<uint8_t> wait(N, 0);
    for (uint32_t r = 0; r < N; r++) {
        if (vOf[r] < 0) continue;   // not on its PE: no bound (0)
        const SysMpiCpu& M = g_sysMpiCpu[vOf[r]];
        const uint32_t t = vcpuToTid[vOf[r]];
        const uint64_t now = (t < MAX_THREADS) ? sysMpiNow(t) : 0;
        clk[r] = (M.unpriced && M.have) ? std::min(now, M.saved) : now;
        wait[r] = (r != me && M.win && M.waitV) ? 1 : 0;
        L[r] = wait[r] ? ~0ull : clk[r];
    }
    L[me] = std::max(clk[me], T);
    for (uint32_t pass = 0; pass <= N + 1; pass++) {
        bool changed = false;
        for (uint32_t r = 0; r < N; r++) {
            if (!wait[r]) continue;
            const uint64_t v = g_sysMpiCpu[vOf[r]].waitV;
            const uint32_t kind = (uint32_t)(v >> 48);
            const int32_t want = (int32_t)((v >> 32) & 0xffff) - 1;
            uint64_t cand = 0, t;
            if (kind == 1 && want >= 0 && (uint32_t)want < N) cand = head((uint32_t)want, r, &t) ? t : L[want];
            else if (kind == 1 || kind == 2) {
                cand = ~0ull;
                for (uint32_t x = 0; x < N; x++) {
                    if (x == r) continue;
                    cand = std::min(cand, L[x]);
                    if (kind == 1 && head(x, r, &t)) cand = std::min(cand, t);
                }
            }
            const uint64_t nl = (cand == ~0ull) ? ~0ull : std::max(clk[r], cand);
            if (nl < L[r]) { L[r] = nl; changed = true; }
        }
        if (!changed) break;
    }
    for (uint32_t s = 0; s < N; s++) {
        uint64_t t;
        if (s == me || head(s, me, &t)) continue;   // its next message to me is posted (above)
        if (L[s] < T || (L[s] == T && (int32_t)s < pick)) return -1;
    }
    return pick;
}
/* the message engine's lines of a PE in OS mode: guest-physical, a pulled buffer placed as its owner's (sysMpiImage) */
static thread_local unsigned t_sysEngVcpu = 0;
static thread_local int32_t t_sysEngOwner = -1;
static thread_local uint64_t t_sysEngLo = 0, t_sysEngHi = 0;
static uint64_t sysEngXlate(uint64_t va) {
    uint64_t pa = 0;
    if (!qemu_plugin_translate_vaddr(va, &pa)) return va;   // every page was found present before the command
    sysMpiImage(t_sysEngVcpu, va, &pa, (t_sysEngOwner >= 0 && va - t_sysEngLo < t_sysEngHi - t_sysEngLo) ? t_sysEngOwner : -1);
    return pa;
}
static uint64_t sysEngMissing(uint64_t va, uint64_t n, bool write) {   // the first page of [va, va + n) not present (| write), 0
    for (uint64_t off = 0; off < n;) {
        const uint64_t a = va + off, k = std::min<uint64_t>(n - off, 4096 - (a & 4095));
        uint64_t pa = 0;
        if (!qemu_plugin_translate_vaddr(a, &pa)) return (a & ~4095ull) | (write ? 1 : 0);
        off += k;
    }
    return 0;
}
static void sysPeTransportOp(unsigned vcpu, uint32_t tid, uint64_t op) {
    uint64_t addr = 0;
    if (!zinfo || tid >= MAX_THREADS || vcpu >= MAX_VCPUS || !readRdx(&addr) || !addr) return;
    SysMpiCpu& M = g_sysMpiCpu[vcpu];
    Core* c = cores[tid];
    if (op == ZSIM_MAGIC_OP_MPI_QUERY) {
        const uint64_t q[3] = {1, c ? c->mpiCopyMode() : 2, 1};
        sysGuestWrite(addr, q, sizeof(q));
    } else if (op == ZSIM_MAGIC_OP_MPI_OWNER) {
        uint64_t o[3];
        if (sysGuestRead(addr, o, sizeof(o))) g_sysMpiOwner[vcpu] = SysMpiOwner{(uint32_t)o[0], o[1], o[2]};
    } else if (op == ZSIM_MAGIC_OP_MPI_ANYSRC) {
        int64_t q[2];
        if (!sysGuestRead(addr, q, sizeof(q))) return;
        q[1] = sysAnySource(vcpu, (uint32_t)q[0]);
        g_mpiTx[q[1] >= 0 ? MTX_ANY_PICK : MTX_ANY_WAIT]++;
        sysGuestWrite(addr + 8, &q[1], sizeof(q[1]));
    } else if (op == ZSIM_MAGIC_OP_MPI_ENGINE) {
        uint64_t m[8];
        if (!sysGuestRead(addr, m, sizeof(m))) return;
        const uint64_t kind = m[0], peer = m[1], dst = m[2], src = m[3], bytes = m[4], desc = m[5];
        if (kind < 1 || kind > 3) panic("[mpi] MPI_ENGINE kind %lu (1 line write, 2 pull, 3 local copy)", (unsigned long)kind);
        uint64_t miss = desc ? sysEngMissing(desc, 1, false) : 0;
        if (!miss) miss = sysEngMissing(dst, bytes ? bytes : 1, true);
        if (!miss && kind != 1) miss = sysEngMissing(src, bytes, false);
        if (miss) { const uint64_t a[2] = {3, miss}; sysGuestWrite(addr + 48, a, sizeof(a)); g_sysSpmPageIns.fetch_add(1); return; }
        bool priced = false;
        if (c && sysTimedNow()) {
            const uint64_t before = c->getCycles();
            t_sysEngVcpu = vcpu; t_sysEngOwner = (kind == 2) ? (int32_t)peer : -1; t_sysEngLo = src; t_sysEngHi = src + bytes;
            priced = c->mpiEngine((uint32_t)kind, dst, src, bytes, desc, nullptr, sysEngXlate);
            t_sysEngOwner = -1;
            const uint64_t d = c->getCycles() - before;   // kept when the runtime window it is in closes (sysMpiWindow)
            M.charged += d; M.opCyc += d;
        }
        bool ok = true;
        std::vector<uint8_t> tmp;
        for (uint64_t off = 0; off < bytes && ok;) {   // the bytes, by guest-virtual address
            const uint32_t k = (uint32_t)std::min<uint64_t>(bytes - off, 1u << 20);
            tmp.resize(k);
            ok = sysGuestRead(src + off, tmp.data(), k) && sysGuestWrite(dst + off, tmp.data(), k);
            off += k;
        }
        if (!ok) panic("[mpi] MPI_ENGINE: the guest memory of a %lu-byte copy could not be read or written", (unsigned long)bytes);
        const uint64_t ret = priced ? 1 : 0;
        sysGuestWrite(addr + 48, &ret, sizeof(ret));
        g_mpiTx[kind == 1 ? MTX_ENG_LINE : kind == 2 ? MTX_ENG_PULL : MTX_ENG_LOCAL]++;
        g_mpiTx[MTX_ENG_BYTES] += bytes;
        if (!priced) g_mpiTx[MTX_ENG_UNPRICED]++;
    }   // MPI_PLACE: nothing (the endpoints are PE-local memory, placed by the driver)
}
static void sysPeMpiOp(unsigned vcpu, uint32_t tid, uint64_t op) {
    g_sysPeMpiOps.fetch_add(1, std::memory_order_relaxed);
    if (op >= ZSIM_MAGIC_OP_MPI_PLACE && op <= ZSIM_MAGIC_OP_MPI_ANYSRC) { sysPeTransportOp(vcpu, tid, op); return; }   // (1.13.2)
    if (op == ZSIM_MAGIC_OP_MPI_WAIT_PEER) {   // (1.13.2): what the rank waits for, until its comm window ends
        uint64_t v = 0;
        if (vcpu < MAX_VCPUS && readRdx(&v)) g_sysMpiCpu[vcpu].waitV = v;
        return;
    }
    if (op != ZSIM_MAGIC_OP_MPI_SEND && op != ZSIM_MAGIC_OP_MPI_RECV && op != ZSIM_MAGIC_OP_MPI_TIME &&
        op != ZSIM_MAGIC_OP_MPI_ADVANCE && op != ZSIM_MAGIC_OP_MPI_CONTEND)
        return;
    uint64_t addr = 0;
    if (!zinfo || tid >= MAX_THREADS || !readRdx(&addr) || !addr) return;
    static thread_local GByteArray* buf = nullptr;
    if (!buf) buf = g_byte_array_sized_new(sizeof(SysMpiParams));
    if (!qemu_plugin_read_memory_vaddr(addr, buf, sizeof(SysMpiParams)) || buf->len != sizeof(SysMpiParams)) return;
    SysMpiParams p;
    memcpy(&p, buf->data, sizeof(p));
    const bool timed = sysTimedNow();
    const uint64_t now = sysMpiNow(tid);   // the PE's own cycles (the pending costs converted)
    const uint32_t mhz = coreFreqMHzFor(tid);
    bool write = false;
    /* (1.13.2) the one-copy transport: SEND and RECV are the rendezvous markers, as in SE mode (handleMpiMagicOp); a
     * message's cost is its lines, priced where they are made. SEND stamps the message with the PE's clock; RECV moves
     * the receiver to the stamp when its clock is earlier. */
    const bool fin = (p.flags & kMpiFlagFin) != 0;
    if (op == ZSIM_MAGIC_OP_MPI_SEND) {
        p.sim_now = now;
        p.sim_now_freq_mhz = mhz;
        p.noc_detailed = 0;
        p.noc_lat = 0;
        write = true;
        if (p.src_pe != p.dst_pe && !fin) sysAnyNote(sysMpiProcOfPe(vcpu), p.src_pe, p.dst_pe, now, true);
        if (p.src_pe != p.dst_pe && timed) {
            mpiTxCount(p.flags);
            if (!fin) {
                g_sysPeMpiMsgs.fetch_add(1, std::memory_order_relaxed);
                __sync_fetch_and_add(&zinfo->mpiStats.messages, 1);
            }
        }
    } else if (op == ZSIM_MAGIC_OP_MPI_RECV) {
        if (p.src_pe != p.dst_pe && !fin) sysAnyNote(sysMpiProcOfPe(vcpu), p.src_pe, p.dst_pe, p.sim_send_time, false);
        if (p.src_pe != p.dst_pe && timed) {
            const uint64_t arrival = cyclesFromDomain(p.sim_send_time, p.sim_now_freq_mhz, mhz);
            const uint64_t d = arrival > now ? arrival - now : 0;
            sysMpiCharge(vcpu, tid, d);
            g_sysPeMpiRecvs.fetch_add(1, std::memory_order_relaxed);
            g_sysPeMpiWait.fetch_add(d, std::memory_order_relaxed);
            __sync_fetch_and_add(&zinfo->mpiStats.totalLatency, d);
        }
    } else if (op == ZSIM_MAGIC_OP_MPI_TIME) {
        p.sim_now = now;
        p.sim_now_freq_mhz = mhz;
        write = true;
    } else if (op == ZSIM_MAGIC_OP_MPI_ADVANCE) {
        const uint64_t target = cyclesFromDomain(p.sim_send_time, p.sim_now_freq_mhz, mhz);
        if (timed && target > now) { sysMpiCharge(vcpu, tid, target - now); g_sysPeMpiWait.fetch_add(target - now, std::memory_order_relaxed); }
    } else if (op == ZSIM_MAGIC_OP_MPI_CONTEND) {
        if (timed && p.sim_contend_wait) { sysMpiCharge(vcpu, tid, p.sim_contend_wait); g_sysPeMpiWait.fetch_add(p.sim_contend_wait, std::memory_order_relaxed); }
    }
    if (write) {
        GByteArray* g = g_byte_array_new();
        g_byte_array_append(g, (const guint8*)&p, sizeof(p));
        qemu_plugin_write_memory_vaddr(addr, g);
        g_byte_array_free(g, TRUE);
    }
}

/* ---- OS mode: the PE scratchpad (pimid_spm.h) ----
 * A kernel opens its scratchpad on the host before its region. There SPM_QUERY answers the device's PE scratchpad,
 * and SPM_BIND records the thread's RAM and DMA command block, keyed by the thread's page-table root and FS base,
 * binding no core. When the thread continues on a PE, libpimid issues SPM_QUERY on the PE, which binds the recorded
 * scratchpad to the PE's core (SPM_BIND on a PE binds directly): the PE's accesses to the RAM and the command block go
 * to the core at a window outside guest-physical memory (kSysSpmWin), where the core prices them as scratchpad
 * accesses. SPM_DMA moves its block in guest memory and the core prices it, the memory side at its guest-physical
 * pages (one transfer per page). The PE's end releases the binding. */
struct SysSpmRec { uint64_t root, fs, lo, bytes, cmd; };
static const uint32_t kSysSpmRecs = 4096;
static SysSpmRec g_sysSpmRec[kSysSpmRecs];     // under g_sysSpmMu; root 0 = free
static std::mutex g_sysSpmMu;
static uint64_t sysSpmRoot() {   // the page-table root of the running user thread (the PCID and PTI bits off)
    uint64_t v = 0;
    if (!readGuestReg(g_sysCr3Reg.load(std::memory_order_acquire), &v)) return 0;
    return v & 0x000ffffffffff000ull & ~0x1000ull;
}
static uint64_t sysSpmFs() {
    uint64_t v = 0;
    return readGuestReg(g_sysFsBaseReg.load(std::memory_order_acquire), &v) ? v : 0;
}
static bool sysGuestRead(uint64_t va, void* dst, uint32_t n) {
    static thread_local GByteArray* b = nullptr;
    if (!b) b = g_byte_array_sized_new(256);
    if (!qemu_plugin_read_memory_vaddr(va, b, n) || b->len != n) return false;
    memcpy(dst, b->data, n);
    return true;
}
static bool sysGuestWrite(uint64_t va, const void* src, uint32_t n) {
    GByteArray* g = g_byte_array_new();
    g_byte_array_append(g, (const guint8*)src, n);
    const bool ok = qemu_plugin_write_memory_vaddr(va, g);
    g_byte_array_free(g, TRUE);
    return ok;
}
static void sysSpmUnbind(unsigned vcpu, uint32_t tid) {
    if (vcpu >= MAX_VCPUS || !g_sysSpmBind[vcpu].hi) return;
    if (g_sysSpmBind[vcpu].onCore && tid < MAX_THREADS && cores[tid]) cores[tid]->spmBind(0, 0, 0);
    g_sysSpmBind[vcpu] = SysSpmBind{0, 0, 0, 0, 0};
}
/* the PE's core takes the scratchpad once the PE holds it (a PE starts before the ROI, untimed and without a core) */
static void sysSpmApply(unsigned vcpu, uint32_t tid) {
    SysSpmBind& B = g_sysSpmBind[vcpu];
    if (!B.hi || B.onCore || tid >= MAX_THREADS || !cores[tid]) return;
    if (cores[tid]->spmBind(kSysSpmWin, B.bytes, B.cmd ? kSysSpmWin + B.bytes : 0)) { B.onCore = 1; g_sysSpmBinds.fetch_add(1); }
    else { g_sysSpmRefused.fetch_add(1); B = SysSpmBind{0, 0, 0, 0, 0}; }
}
static bool sysSpmBindPe(unsigned vcpu, uint32_t tid, uint64_t lo, uint64_t bytes, uint64_t cmd) {
    if (vcpu >= MAX_VCPUS) return false;
    sysSpmUnbind(vcpu, tid);
    if (!bytes) return true;
    uint64_t cap = 0, mode = 0;
    if (Core* d = spmDeviceTemplate()) d->spmQuery(&cap, &mode);
    if (bytes > cap) { g_sysSpmRefused.fetch_add(1); return false; }
    const bool adjacent = cmd && cmd == lo + bytes;   // pimid_spm.h: the command block follows the RAM
    g_sysSpmBind[vcpu] = SysSpmBind{lo, lo + bytes + (adjacent ? 64 : 0), bytes, adjacent ? cmd : 0, 0};
    sysSpmApply(vcpu, tid);
    return true;
}
static bool relayRead(uint64_t va, void* d, uint32_t n) { if (g_sysMode) return sysGuestRead(va, d, n); memcpy(d, (const void*)va, n); return true; }   // (1.14.27)
static bool relayWrite(uint64_t va, const void* d, uint32_t n) { if (g_sysMode) return sysGuestWrite(va, d, n); memcpy((void*)va, d, n); return true; }
static void sysSpmOp(unsigned vcpu, uint32_t tid, uint64_t op, bool onPe) {
    uint64_t addr = 0, m[6];
    if (!zinfo || tid >= MAX_THREADS || !readRdx(&addr) || !addr || !sysGuestRead(addr, m, sizeof(m))) return;
    Core* c = cores[tid];
    if (op == ZSIM_MAGIC_OP_SPM_QUERY) {
        uint64_t cap = 0, mode = 0;
        if (onPe && c) c->spmQuery(&cap, &mode);
        else if (Core* d = spmDeviceTemplate()) d->spmQuery(&cap, &mode);
        if (onPe) {   // the thread's scratchpad, opened on the host, follows it onto its PE
            const uint64_t root = sysSpmRoot(), fs = sysSpmFs();
            SysSpmRec r{0, 0, 0, 0, 0};
            {   std::lock_guard<std::mutex> g(g_sysSpmMu);
                for (uint32_t i = 0; i < kSysSpmRecs; i++)
                    if (g_sysSpmRec[i].root && g_sysSpmRec[i].root == root && g_sysSpmRec[i].fs == fs) { r = g_sysSpmRec[i]; break; } }
            if (r.root) sysSpmBindPe(vcpu, tid, r.lo, r.bytes, r.cmd);
        }
        uint64_t ans[2] = {cap, mode};
        sysGuestWrite(addr + 32, ans, sizeof(ans));
        return;
    }
    if (op == ZSIM_MAGIC_OP_SPM_BIND) {
        uint64_t ok = 0;
        if (onPe) ok = sysSpmBindPe(vcpu, tid, m[0], m[1], m[2]) ? 1 : 0;
        else {   // on the host: recorded for the thread's PE
            uint64_t cap = 0, mode = 0;
            if (Core* d = spmDeviceTemplate()) d->spmQuery(&cap, &mode);
            const uint64_t root = sysSpmRoot(), fs = sysSpmFs();
            std::lock_guard<std::mutex> g(g_sysSpmMu);
            uint32_t at = kSysSpmRecs;
            for (uint32_t i = 0; i < kSysSpmRecs; i++) {
                if (g_sysSpmRec[i].root == root && g_sysSpmRec[i].fs == fs && root) { at = i; break; }
                if (!g_sysSpmRec[i].root && at == kSysSpmRecs) at = i;
            }
            if (!m[1]) {   // release
                if (at < kSysSpmRecs && g_sysSpmRec[at].root == root && g_sysSpmRec[at].fs == fs) g_sysSpmRec[at] = SysSpmRec{0, 0, 0, 0, 0};
                ok = 1;
            } else if (root && at < kSysSpmRecs && cap > 0 && m[1] <= cap) {
                g_sysSpmRec[at] = SysSpmRec{root, fs, m[0], m[1], m[2]};
                ok = 1;
            }
        }
        sysGuestWrite(addr + 32, &ok, sizeof(ok));
        return;
    }
    /* SPM_DMA {dst, src, bytes, dir}: dir 1 = to memory. The answer: 1 moved; 0 refused; 2 (OS mode) not yet: a page of
     * the memory side is not present (its address in the second word), which the PE brings in (libpimid's
     * pimid_page_in) before it issues the transfer again; nothing of the transfer is priced or moved until every page
     * of it is there */
    uint64_t ok = 0, missing = 0;
    const uint64_t dst = m[0], src = m[1], bytes = m[2];
    const bool toDram = m[3] == 1;
    if (onPe && vcpu < MAX_VCPUS && (!g_sysSpmBind[vcpu].hi || g_sysSpmBind[vcpu].cmd != addr)) {
        /* a PE of a launch uses the scratchpad its OpenMP thread opened on the host: found by its command block (the
         * message is the block), bound at its first transfer */
        const uint64_t root = sysSpmRoot();
        SysSpmRec r{0, 0, 0, 0, 0};
        {   std::lock_guard<std::mutex> g(g_sysSpmMu);
            for (uint32_t i = 0; i < kSysSpmRecs; i++)
                if (g_sysSpmRec[i].root && g_sysSpmRec[i].root == root && g_sysSpmRec[i].cmd == addr) { r = g_sysSpmRec[i]; break; } }
        if (r.root) sysSpmBindPe(vcpu, tid, r.lo, r.bytes, r.cmd);
    }
    if (vcpu < MAX_VCPUS) sysSpmApply(vcpu, tid);
    const SysSpmBind B = (vcpu < MAX_VCPUS) ? g_sysSpmBind[vcpu] : SysSpmBind{0, 0, 0, 0, 0};
    const uint64_t spmSide = toDram ? src : dst, memSide = toDram ? dst : src;
    if (onPe && c && B.onCore && spmSide >= B.lo && spmSide + bytes <= B.hi && bytes <= (1u << 26)) {
        ok = 1;
        for (uint64_t off = 0; off < bytes;) {   // every page of the memory side present first
            const uint64_t va = memSide + off, n = std::min<uint64_t>(bytes - off, 4096 - (va & 4095));
            uint64_t pa = 0;
            if (!qemu_plugin_translate_vaddr(va, &pa)) { ok = 2; missing = va & ~4095ull; break; }
            off += n;
        }
        for (uint64_t off = 0; off < bytes && ok == 1;) {   // the memory side page by page, at its guest-physical address
            const uint64_t va = memSide + off, n = std::min<uint64_t>(bytes - off, 4096 - (va & 4095));
            uint64_t pa = 0;
            if (!qemu_plugin_translate_vaddr(va, &pa)) { ok = 0; break; }
            const uint64_t w = kSysSpmWin + (spmSide + off - B.lo);
            if (!c->spmDma(toDram ? pa : w, toDram ? w : pa, n, toDram)) ok = 0;
            off += n;
        }
        if (ok == 1) {
            std::vector<uint8_t> tmp(bytes);
            ok = (bytes == 0 || (sysGuestRead(src, tmp.data(), (uint32_t)bytes) && sysGuestWrite(dst, tmp.data(), (uint32_t)bytes))) ? 1 : 0;
            g_sysSpmDmas.fetch_add(1, std::memory_order_relaxed);
            g_sysSpmDmaBytes.fetch_add(bytes, std::memory_order_relaxed);
        } else if (ok == 2) {
            g_sysSpmPageIns.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (ok == 2) { const uint64_t ans[2] = {ok, missing}; sysGuestWrite(addr + 32, ans, sizeof(ans)); }
    else sysGuestWrite(addr + 32, &ok, sizeof(ok));
}

/**
 * Magic instruction callback -- dispatches ZSim magic ops detected at
 * translation time.  The opcode (from the preceding mov $imm, %rcx) is
 * passed as userdata.
 */
static void magic_insn_exec_cb(unsigned int vcpu_index, void *userdata) {
    if (vcpu_index < MAX_VCPUS && vcpu_is_internal[vcpu_index]) return;
    uint64_t op = (uint64_t)(uintptr_t)userdata;
    uint32_t tid = getOrAssignTid(vcpu_index);

    /* Authoritative source: read the ACTUAL %rcx at the xchg.  This captures
     * runtime-built magic ops (e.g. zsim_work_begin_sized with a runtime size,
     * where %rcx is built by salq/orq and the translation-time decoder sees
     * nothing).  Falls back to the translation-time decoded value if the
     * register read is unavailable.  This callback is registered R_REGS. */
    resolveRcxHandle();
    uint64_t rcx;
    if (readRcx(&rcx) && rcx != 0) {
        op = rcx;
    }
    if (g_sysMode && (uint32_t)(op & 0xFFFFFFFF) == ZSIM_MAGIC_OP_SYS_MARK) { sysMark(vcpu_index, tid, (uint32_t)(op >> 32)); return; }
    if (g_sysMode && sysRoiSpanAbsorbs(vcpu_index, (uint32_t)(op & 0xFFFFFFFF))) return;   // MPI processes: one region across the ranks
    if (g_sysMode && op == ZSIM_MAGIC_OP_SYS_SNAPSHOT) { g_sysSnapshotOps.fetch_add(1); sysTurnAtReady(); return; }   // the snapshot point
    if (g_sysMode && op == ZSIM_MAGIC_OP_SYS_ROI_CLOSE) { if (!sysRoiCloseAtExit()) return; op = ZSIM_MAGIC_OP_ROI_END; }
    if (g_sysMode && op == ZSIM_MAGIC_OP_SYS_PE_STACK) { ensureThreadInit(tid); sysPeStackOp(vcpu_index, tid); return; }   // (1.13.2)
    if (g_sysMode && sysMpiOp(vcpu_index, tid, op)) return;   // PIMID's MPI library: registrations, windows, runtime, barrier
    if (g_sysMode && isMpiMagicOp(op) && vcpu_index < MAX_VCPUS && g_sysPeOfVcpu[vcpu_index]) {   // a rank on its PE
        ensureThreadInit(tid);
        sysPeMpiOp(vcpu_index, tid, op);
        return;
    }
    if (g_sysMode && isRtMagicOp(op) && vcpu_index < MAX_VCPUS && g_sysPeOfVcpu[vcpu_index]) return;   // not a library rank's
    if (op == ZSIM_MAGIC_OP_MSG) { ensureThreadInit(tid); relayOp(vcpu_index, tid); return; }   // (1.14.27)
    if (g_sysMode && isSpmMagicOp(op) && vcpu_index < MAX_VCPUS && g_sysPeN.load() > 0) {   // the PE scratchpad
        ensureThreadInit(tid);
        sysSpmOp(vcpu_index, tid, op, g_sysPeOfVcpu[vcpu_index] != 0);
        return;
    }
    if (g_sysMode && (isMpiMagicOp(op) || isSpmMagicOp(op) || isRtMagicOp(op))) { sysRuntimeOpIgnored(op); return; }

    if (isPumMagicOp(op)) {   // (1.14.19)
        if (tid < MAX_THREADS) { ensureThreadInit(tid); handlePumMagicOp(op, tid); }
        return;
    }
    if (isMpiMagicOp(op)) {
        if (tid < MAX_THREADS) {
            ensureThreadInit(tid);
            handleMpiMagicOp(op, tid);
        }
        return;
    }
    if (isSpmMagicOp(op)) {   // 1.12.18
        if (tid < MAX_THREADS) {
            ensureThreadInit(tid);
            handleSpmMagicOp(op, tid);
        }
        return;
    }
    if (isRtMagicOp(op)) {   // 1.12.18: PIM runtime primitives (thread-MPI shim)
        if (tid < MAX_THREADS) {
            ensureThreadInit(tid);
            handleRtMagicOp(op, tid);
        }
        return;
    }

    // Extract low 32 bits as opcode, high 32 bits as optional payload size
    uint32_t opcode = static_cast<uint32_t>(op & 0xFFFFFFFF);
    uint32_t payload_size = static_cast<uint32_t>(op >> 32);

    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN) g_roi_begin_seen = true;   // (1.12.115): see SimEnd
    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN) repRoiMark(0);   // (1.12.289): the REP counts at the first roi_begin
    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN && g_sysMode) sysRoiBegin();   // system mode: the untimed phase ends
    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN && g_sysMode) sysContFlushNote(vcpu_index, tid);   // a region begun on a PE: its flush
    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN && !g_sysMode) stackAtRoiBegin(tid);   // 1.12.17: the main thread's stack (a process's map: user mode)
    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN) {
        a64dec::diag::roiMark();   /* (1.14.15) the PIMID_DEBUG_CHECKS histogram's phase boundary */
        // 1.6 thread-MPI: every rank-thread baselines ITS OWN core at ITS
        // OWN roi_begin (the process-mode contract, per-rank deterministic).
        // A first-rank-baselines-all sweep would capture the other 15 cores
        // at wall-arbitrary points -- stamps relative to those baselines
        // carried run-to-run jitter into every rendezvous downstream.
        if (g_mpi_thread_mode) {
            int prev = g_roiRefCount.fetch_add(1);
            uint32_t cid = (tid < MAX_THREADS) ? cids[tid] : INVALID_CID;
            /* (1.12.199): not after a baseline (the entry barrier's): every rank's ROI, rank 0's included, starts where it
             * leaves that barrier (g_rankRoiStart). Re-baselined here, rank 0's clock (on an ALU PE also the clock
             * its records, its cut clock and its end are on) restarted at its roi_begin, behind its own rendezvous
             * clock and the other ranks' by the barrier's charges (12.6 k to 19 k cycles in 16-rank smoke cells). */
            rankRoiFallback(tid);
            if (cid != INVALID_CID && cid != UNINITIALIZED_CID &&
                cid < zinfo->numCores && zinfo->cores[cid] && !mpi_roi_baselined)
                zinfo->cores[cid]->markRoiBegin();
            g_cutOpenerBegun.store(true);   // (1.12.178): the DRAM cut may fold from here on
            if (prev == 0) {
                /* 1.11.97 (refined by gate 1207D): did the ENTRY
                 * barrier already rebase every core? In all thirteen MPI
                 * kernels the first MPI_Barrier is the line before rank 0's
                 * zsim_roi_begin(), after the data preparation, so the
                 * barrier's synthesized baseline IS the kernel entry of every
                 * rank (the entry barrier rebases as designed). Sweeping
                 * every core again here caught ranks 1..N-1 at whatever point
                 * of their kernel they had reached when rank 0 got here -- the
                 * 1.6 jitter the comment above warns about -- and dropped those
                 * instructions (gemv_mpi per-rank ROI instructions max/min
                 * 1.015 / 1.087 / 1.199 across three runs; rank 0 exact). The
                 * sweep, the clock snapshot and the traffic rebase therefore
                 * run here only when no barrier has rebased yet (a kernel
                 * with no entry barrier); otherwise rank 0 alone re-baselined
                 * its own core (above; (1.12.199): no longer, g_rankRoiStart). */
                const bool barrierBaselined = mpi_roi_baselined;
                in_roi.store(true);
                mpi_roi_baselined = true;
                if (barrierBaselined) {
                    info("[roi] thread-MPI roi_begin after the entry barrier's baseline: rank %u re-baselines nothing; "
                         "every rank's ROI starts where it leaves that barrier (1.11.97)", tid);
                    cosimRoiBeginOffload(tid);
                    return;
                }
                /* 1.11.97: no barrier has rebased: the first
                 * roi_begin in thread mode baselines EVERY core, not only the
                 * calling rank's: the other ranks are threads of this process
                 * and would otherwise keep their pre-ROI (data preparation)
                 * cycles in the window. */
                for (uint32_t c = 0; c < zinfo->numCores; c++)
                    if (zinfo->cores[c]) zinfo->cores[c]->markRoiBegin();
                snapshotRoiBaseCyc();
                roiRebaseTrafficCounters("thread-MPI first roi_begin");   // 1.11.90
                flushHeldWritebacks();   // 1.12.18 (B3)
                /* 1.11.54: OPEN THE PG/GAP WINDOW HERE TOO. This
                 * branch returns before the legacy path's
                 * pgres.markRoi(), so under thread-MPI the power-gating
                 * residency counters and the devMC gap histogram were either
                 * armed at a LATER event (the first barrier or send/recv,
                 * which carry their own !mpi_roi_baselined guard -- and this
                 * line has just set that flag) or, when roi_begin precedes
                 * any of them, never armed at all: GapHist::armed stayed 0,
                 * every bucket stayed empty, and gapPowerDownResidency
                 * silently fell back to the phase-granular residency. Two
                 * counters that get divided against each other must come
                 * from one window. */
                zinfo->pgres.markRoi(zinfo->numPhases, zinfo->globPhaseCycles);
            }
            // 1.8.4: the opener must open the co-sim device window HERE too
            // -- this branch returns before the legacy block below.
            cosimRoiBeginOffload(tid);
            return;
        }
        in_roi.store(true);
        // Snapshot each core's ROI baseline so the reported cycles/instrs cover
        // ONLY the kernel (roi_begin..roi_end), excluding the serial pre-ROI
        // array-init/setup that otherwise runs on the launcher PE and dominates.
        /* 1.11.57 (latent F010): ONE THREAD SNAPSHOTS EVERY CORE, and the
         * condition that makes that reproducible is stated rather than
         * assumed. Core::markRoiBegin captures instrs, the mix accumulators
         * and pgAct.activePhases; if another guest thread were retiring BBLs
         * on another core at this instant, that core's baseline would land at
         * a schedule-dependent point and the ROI window would differ run to
         * run. It does not happen in the shipped workloads: they call
         * zsim_roi_begin() from the single main thread BEFORE any parallel
         * region, and the shared-memory variants bracket the parallel region
         * rather than opening the ROI inside it. Nothing tears either -- the
         * fields are aligned 64-bit stores -- so the exposure is a shifted
         * baseline, not a corrupt one. The thread-MPI path does not have this
         * shape at all: it baselines only the calling rank's own core. */
        for (uint32_t c = 0; c < zinfo->numCores; c++)
            if (zinfo->cores[c]) zinfo->cores[c]->markRoiBegin();
        zinfo->pgres.markRoi(zinfo->numPhases, zinfo->globPhaseCycles);   // 1.11.18: PG residency window
        roiWallBegin(tid);   // 1.12.18: run time = elapsed wall clock (before the replay window opens)
        // This rank got a real roi_begin -> don't also synthesize a baseline at
        // the first MPI op (see handleMpiMagicOp). rank 0 takes this path.
        mpi_roi_baselined = true;
        snapshotRoiBaseCyc();
        if (g_spCut) {   // 1.12.18: each device PE's ROI origin starts at its own baseline (PEMemoryInterface::cutRoiRel)
            for (uint32_t c = 0; c < zinfo->numCores; c++)
                if (zinfo->cores[c] && zinfo->cores[c]->wakeStampable()) PEMemoryInterface::spSetOrigin(c, zinfo->cores[c]->getRoiBaseCycle());
            PEMemoryInterface::clkClearOrigins();   // 1.12.21: in-order / OOO cores start on their snapshot origin
            g_spOrgGen.fetch_add(1, std::memory_order_relaxed);   // (1.12.206): releases stamped before now are on the old axis
        }
        roiRebaseTrafficCounters("roi_begin");   // 1.11.90
        // Co-sim: the ROI IS the offload region. The launching thread (and
        // every thread spawned inside the region) executes on the DEVICE;
        // out-of-ROI code executes on the host. Ordinary workloads are
        // co-sim workloads -- there is no special kind.
        cosimRoiBeginOffload(tid);
    } else if (opcode == ZSIM_MAGIC_OP_ROI_END) {
        pimid::pumReportRoi();   // (1.14.19): the per-run PuM table, once
        if (!g_mpi_thread_mode) roiWallEnd(tid, "roi_end");   // 1.12.18: on the core that ran the ROI, before any migration
        // Co-sim: return the launching thread to a host core BEFORE the
        // termination flag, so the host core rejoin fast-forwards to the
        // global phase clock and host cycles absorb the device execution.
        if (g_cosim_mode && !g_cosim_no_offload && tid < MAX_THREADS && !g_sysMode) {   // system mode: no thread moved
            g_in_device_region.store(false);
            g_roi_offload_window.store(false, std::memory_order_release);   // 1.11.94
            if (g_mpi_thread_mode) {
                /* 1.8.7: the MPI opener (rank 0) is a PE-resident rank exactly
                 * like the others -- NO migration (removes even 1.8.6's residual
                 * rank-0 device->host leg; now truly ZERO migrations), and NO
                 * tail marker / g_deviceWorkers decrement HERE. It is tail-marked
                 * UNIFORMLY at the closing-barrier op (post-barrier), identical
                 * to ranks 1..N-1, and drains g_deviceWorkers there too, so its
                 * reduce-ROOT tail is measured from the same point as every peer.
                 * roi_end only flips the window to CLOSING. The OMP master (else
                 * branch) is UNTOUCHED: its workers are joined before roi_end, so
                 * its immediate host migration is validated. */
                info("Thread %d: ROI offload end (co-sim MPI opener, PE-resident, marked at barrier) [1.8.7]", tid);
                g_closeBarGen.store(tid < MAX_THREADS ? g_rankBarGen[tid] + 1 : 0);   // (1.12.181): the barrier it closes at
                g_roiClosing.store(true);
            } else {
                thread_domain[tid].store(DOMAIN_HOST);
                // BUSY-WAIT occupancy (1.7.3, HANDOFF ISSUE 2, CUDA-default -- no IRQ,
                // no polling knob): while the device kernel ran, the host core was NOT
                // free to do other useful work -- it spun on the completion fence. In
                // device-only co-sim this is represented BY CONSTRUCTION: the single
                // launcher thread is either on the host (pre-offload flush+launch, and
                // post-offload readback) or on the device PE running the kernel -- it
                // is NEVER two places at once and NEVER races ahead to do other host
                // work during the device compute (there IS no other work in device-
                // only mode). The task-region measurement window (the makespan across
                // all cores) therefore already includes the device-execution duration
                // via the device PE, and the launch/flush costs charged at the doorbell
                // sit inside that window on the host timeline. The host cannot skip
                // ahead free -- it is self-penalized for the wait, exactly as a CUDA
                // busy-wait would be. (A multi-core host that could overlap independent
                // host work during offload would need an explicit spin charge here;
                // deferred with the multi-core-host baseline ladder.)
                if (thread_initialized[tid]) {
                    uint32_t cid = cids[tid];
                    if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
                        if (g_detOrder && detActive() && tid < MAX_THREADS) { if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1); }   // (1.12.123): its re-join is awaited
                        zinfo->sched->leave(procIdx, tid, cid);
                    }
                    zinfo->sched->finish(procIdx, tid);
                    thread_initialized[tid] = false;
                    clearCid(tid);
                }
                ensureThreadInit(tid);  // host mask
                info("Thread %d: ROI offload end (co-sim)", tid);
                // OMP master leaves the device here; window is CLOSING.
                g_deviceWorkers.fetch_sub(1);
                g_roiClosing.store(true);
            }
            // (MPI opener path set g_roiClosing above and defers its
            //  g_deviceWorkers decrement + tail marker to the closing barrier.)
        }
        // 1.6 thread-MPI: only the LAST rank out freezes stats + terminates;
        // earlier enders still owe MPI protocol work (closing barrier,
        // serving collectives) on live cores.
        if (g_mpi_thread_mode) {
            if (g_roiRefCount.fetch_sub(1) - 1 > 0) return;
            if (g_cosim_mode && !g_cosim_no_offload &&
                (g_deviceWorkers.load() > 0 || g_ranksEnteredN.load() < g_mpi_rank_count)) {   // (1.12.170): a rank still owes its kernel
                /* 1.8.4 ROI window: the window is closing but other ranks
                 * are still computing on device PEs. The LAST rank out (at
                 * its barrier arrival, handleMpiMagicOp) freezes stats;
                 * freezing here at the opener's roi_end would truncate
                 * every other rank's compute tail. */
                return;
            }
            if (lastRankRule()) {
                /* 1.11.97: device scope, same
                 * reason. The opener's roi_end only marks the ROI as
                 * closing; the N-th arrival at the next barrier (MPI_TIME
                 * handler) freezes the stats. See g_devRoiClosing. The host
                 * ranks of a no-offload baseline end their ROI the same way
                 * (hostRankLastRankRule). */
                g_devRoiClosing.store(true);
                if (hostRankLastRankRule()) {
                    info("Thread %d: ROI end (host-rank MPI opener, no-offload baseline): closing, "
                         "stats freeze at the last rank's barrier arrival", tid);
                } else {
                    info("Thread %d: ROI end (device-scope MPI opener): closing, "
                         "stats freeze at the last rank's barrier arrival [1.11.97]", tid);
                }
                return;
            }
            // This rank finished its ROI -> EXITED, so the epoch cut advances over
            // the still-running peers instead of pinning on this (now frozen) core.
            if (tid < MAX_THREADS && cids[tid] < MAX_THREADS)
                g_coreRoiState[cids[tid]].store(2, std::memory_order_release);
            in_roi.store(false);
            g_mpiRoiEndTid = tid;   // the run time of a host-rank run ends on this thread's core (roiWallCloseMpi)
            dumpTerminationStats();
            /* 1.12.18 (2026-10-24, MPI checksums): the last rank is out of its ROI, the
             * stats are written; the program now runs to its own exit
             * unsimulated (pimidPostRoiFree), as after a shared-memory ROI,
             * so rank 0's BENCH_CHECKSUM is printed. It used to end here at
             * the next Join (_exit before the print). */
            g_postRoiSince = postRoiWallSec();
            __sync_synchronize();
            g_postRoiFree = 1;
            if (g_sysMode) sysPostRoiBegin(tid);   // system mode: the guest runs on unsimulated (see there)
            if (zinfo->sched) zinfo->sched->releaseForPostRoi();   // (1.12.121): no thread is left waiting in the barrier
            zinfo->terminationConditionMet = true;
            return;
        }
        in_roi.store(false);
        if (getenv("PIMID_MPI_RANK")) {
            /* MPI rank: freeze the ROI-scoped stats NOW (deterministic ROI
             * end) but DO NOT request termination -- this rank still owes MPI
             * protocol work (the closing barrier; serving the reduce as
             * root). The watchdog SimEnd here killed rank 0 mid-protocol at
             * high rank counts: peers then blocked forever on the dead
             * root's full mailbox ring (16 sends succeed, the rest
             * send_WAIT_full -- observed exactly in the 32-rank trace). The
             * process ends naturally at guest exit; SimEnd then skips the
             * already-done dump. At 4/8 ranks the old race was won by
             * timing luck; this makes the semantics deterministic. */
            dumpTerminationStats();
        } else {
            /* 1.12.18: write the stats now; the program then runs to its own
             * exit (pimidPostRoiFree), so its output after the ROI survives. */
            dumpTerminationStats();
            g_postRoiSince = postRoiWallSec();
            __sync_synchronize();
            g_postRoiFree = 1;
            if (g_sysMode) sysPostRoiBegin(tid);   // system mode: the guest runs on unsimulated (see there)
            if (zinfo->sched) zinfo->sched->releaseForPostRoi();   // (1.12.121): no thread is left waiting in the barrier
            zinfo->terminationConditionMet = true;
        }
    } else if (opcode == ZSIM_MAGIC_OP_WORK_BEGIN) {
        if (g_cosim_no_offload) return;  // NO_OFFLOAD baseline: WORK is stat-only (no migrate/charge)
        if (tid < MAX_THREADS) {
            // Kernel LAUNCH cost (1.7.3) charged on the HOST core at the WORK
            // offload doorbell BEFORE the device migration, so it lands on the
            // host inside the task window (the workloads here use ROI markers, but
            // the explicit-work offload path prices the launch identically).
            chargeLaunchCost(tid);
            /* PCIe/CXL offload timing: host -> device transfer latency.
             *
             * 1.11.57 (latent D012): CHARGED ON THE HOST CORE, LIKE ITS
             * MIRROR. This injection used to sit AFTER the detach and the
             * re-attach under device_mask, so the BBL retired on a device PE
             * at the DEVICE clock -- while the cycle count inside it was
             * built by getPCIeLatency from pcie.baseLatencyCycles and
             * pcie.bytesPerCycle, which 1.11.56 (B061) deliberately re-based
             * on the HOST/reference clock, saying in as many words that
             * "these cycles are SPENT by the host cores". At the reference
             * co-sim ratio (host 3000 MHz, device 500 MHz) every h2d transfer
             * was spent 6x longer than the nanoseconds it was converted from.
             * WORK_END already does it correctly -- it restores DOMAIN_HOST
             * and re-attaches before charging -- and that asymmetry between
             * two halves of one transfer is what makes this visible at all.
             * Latent because no shipped guest reaches this opcode: the co-sim
             * message-passing variants that docs/benchmarks.md says call
             * zsim_work_begin_sized do not exist in this tree.
             *
             * 1.11.7: timing-only BBL -- ZERO fetch bytes. The old pcieLat*4
             * manufactured phantom ifetch traffic that landed in the
             * cache/DRAM counters energy is charged from. */
            uint32_t pcieLat = boundaryTransferCycles(payload_size);
            if (pcieLat > 0) {
                BblInfo* bbl = createSimpleBblInfo(pcieLat, 0, true);  // 1.11.16: injected charge
                fPtrs[tid].bblPtr(tid, 0, bbl);
            }
            drainHostCharges(tid);  // retire launch + h2d BBLs before migration drops them
            thread_domain[tid].store(DOMAIN_DEVICE);
            g_in_device_region.store(true);
            uint64_t cnt = ++offload_count;
            /* If thread already running on a host core, leave it and
             * re-initialize with device_mask so it joins a device PE. */
            if (thread_initialized[tid]) {
                uint32_t cid = cids[tid];
                if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
                    if (g_detOrder && detActive() && tid < MAX_THREADS) { if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1); }   // (1.12.123): its re-join is awaited
                    if ((g_mpi_thread_mode || g_spCut) && cid < MAX_THREADS) g_coreRoiState[cid].store(3, std::memory_order_release);   // (1.14.27): VACATED, see migrateThreadToDomain
                    zinfo->sched->leave(procIdx, tid, cid);
                    spAxisNote(tid, cid, false);   // (1.14.27)
                }
                zinfo->sched->finish(procIdx, tid);
                thread_initialized[tid] = false;
                clearCid(tid);
            }
            ensureThreadInit(tid);  // will use device_mask
            __sync_fetch_and_add(&zinfo->xing.h2dBytes, (uint64_t)payload_size);
            __sync_fetch_and_add(&zinfo->xing.count, 1);
            info("Thread %d: WORK_BEGIN (device offload #%lu, %u bytes)", tid,
                 (unsigned long)cnt, payload_size);
        }
        return;
    } else if (opcode == ZSIM_MAGIC_OP_WORK_END) {
        if (g_cosim_no_offload) return;  // NO_OFFLOAD baseline: WORK is stat-only (no migrate/charge)
        g_in_device_region.store(false);
        if (tid < MAX_THREADS) {
            /* Migrate the offloading thread BACK to a host core (mirror of
             * WORK_BEGIN). Without this it stays on a device PE forever, so
             * all post-offload host work (final merge, verification) accrues
             * on device_pes-0 -- and under address-routed pricing is
             * mispriced as device-issued host accesses (host latency plus
             * attach tolls per read). The host-core rejoin also fast-forwards
             * its cycle counter to the global phase clock, so host cycles
             * correctly absorb the device execution it waited for. */
            thread_domain[tid].store(DOMAIN_HOST);
            if (thread_initialized[tid]) {
                uint32_t cid = cids[tid];
                if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
                    if (g_detOrder && detActive() && tid < MAX_THREADS) { if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1); }   // (1.12.123): its re-join is awaited
                    if ((g_mpi_thread_mode || g_spCut) && cid < MAX_THREADS) g_coreRoiState[cid].store(3, std::memory_order_release);   // (1.14.27): VACATED, see migrateThreadToDomain
                    zinfo->sched->leave(procIdx, tid, cid);
                    spAxisNote(tid, cid, true);   // (1.14.27)
                }
                zinfo->sched->finish(procIdx, tid);
                thread_initialized[tid] = false;
                clearCid(tid);
            }
            ensureThreadInit(tid);  // will use host_mask
            /* PCIe/CXL return timing: device->host transfer latency,
             * charged on the host core (it pays for the return DMA wait) */
            uint32_t pcieLat = boundaryTransferCycles(payload_size);
            if (pcieLat > 0) {
                BblInfo* bbl = createSimpleBblInfo(pcieLat, 0, true);  // 1.11.7: no phantom fetch; 1.11.16: injected charge
                fPtrs[tid].bblPtr(tid, 0, bbl);
            }
            __sync_fetch_and_add(&zinfo->xing.d2hBytes, (uint64_t)payload_size);
            __sync_fetch_and_add(&zinfo->xing.count, 1);
            info("Thread %d: WORK_END (%u bytes)", tid, payload_size);
        }
        return;
    } else {
        return;
    }
    uint64_t count = ++roi_transition_count;
    info("ROI %s (transition #%lu)", opcode == ZSIM_MAGIC_OP_ROI_BEGIN ? "BEGIN" : "END",
         (unsigned long)count);
}

/**
 * Execution callback for mov $imm, %rcx at end of a TB -- stores the opcode
 * into the per-vCPU pending slot so the next TB's xchg can consume it.
 */
static void mov_magic_exec_cb(unsigned int vcpu_index, void *userdata) {
    uint64_t op = (uint64_t)(uintptr_t)userdata;
    uint32_t tid = getOrAssignTid(vcpu_index);
    if (tid < MAX_THREADS) {
        pending_magic_op[tid].store(op);
    }
}

/**
 * Execution callback for xchg %rcx, %rcx without a preceding mov in the
 * same TB.  Checks the per-vCPU pending slot for a cross-TB magic op.
 */
static void xchg_pending_exec_cb(unsigned int vcpu_index, void *userdata) {
    (void)userdata;
    if (vcpu_index < MAX_VCPUS && vcpu_is_internal[vcpu_index]) return;
    uint32_t tid = getOrAssignTid(vcpu_index);
    if (tid >= MAX_THREADS) return;
    /* Always drain the pending slot to keep cross-TB mov state consistent. */
    uint64_t op = pending_magic_op[tid].exchange(0);

    /* Authoritative source: read the ACTUAL %rcx at the xchg.  This is the
     * general fix for runtime-built magic ops (the pending slot only ever
     * holds translation-time decoded mov-immediates).  This callback is
     * registered R_REGS. */
    resolveRcxHandle();
    uint64_t rcx;
    if (readRcx(&rcx) && rcx != 0) {
        op = rcx;
    }
    if (g_sysMode && (uint32_t)(op & 0xFFFFFFFF) == ZSIM_MAGIC_OP_SYS_MARK) { sysMark(vcpu_index, tid, (uint32_t)(op >> 32)); return; }
    if (g_sysMode && sysRoiSpanAbsorbs(vcpu_index, (uint32_t)(op & 0xFFFFFFFF))) return;   // MPI processes: one region across the ranks
    if (g_sysMode && op == ZSIM_MAGIC_OP_SYS_SNAPSHOT) { g_sysSnapshotOps.fetch_add(1); sysTurnAtReady(); return; }   // the snapshot point
    if (g_sysMode && op == ZSIM_MAGIC_OP_SYS_ROI_CLOSE) { if (!sysRoiCloseAtExit()) return; op = ZSIM_MAGIC_OP_ROI_END; }
    if (g_sysMode && op == ZSIM_MAGIC_OP_SYS_PE_STACK) { ensureThreadInit(tid); sysPeStackOp(vcpu_index, tid); return; }   // (1.13.2)
    if (g_sysMode && sysMpiOp(vcpu_index, tid, op)) return;   // PIMID's MPI library: registrations, windows, runtime, barrier
    if (g_sysMode && isMpiMagicOp(op) && vcpu_index < MAX_VCPUS && g_sysPeOfVcpu[vcpu_index]) {   // a rank on its PE
        ensureThreadInit(tid);
        sysPeMpiOp(vcpu_index, tid, op);
        return;
    }
    if (g_sysMode && isRtMagicOp(op) && vcpu_index < MAX_VCPUS && g_sysPeOfVcpu[vcpu_index]) return;   // not a library rank's
    if (op == ZSIM_MAGIC_OP_MSG) { ensureThreadInit(tid); relayOp(vcpu_index, tid); return; }   // (1.14.27)
    if (g_sysMode && isSpmMagicOp(op) && vcpu_index < MAX_VCPUS && g_sysPeN.load() > 0) {   // the PE scratchpad
        ensureThreadInit(tid);
        sysSpmOp(vcpu_index, tid, op, g_sysPeOfVcpu[vcpu_index] != 0);
        return;
    }
    if (g_sysMode && (isMpiMagicOp(op) || isSpmMagicOp(op) || isRtMagicOp(op))) { sysRuntimeOpIgnored(op); return; }

    if (isPumMagicOp(op)) {   // (1.14.19)
        if (tid < MAX_THREADS) { ensureThreadInit(tid); handlePumMagicOp(op, tid); }
        return;
    }
    if (isMpiMagicOp(op)) {
        ensureThreadInit(tid);
        handleMpiMagicOp(op, tid);
        return;
    }
    if (isSpmMagicOp(op)) {   // 1.12.18
        ensureThreadInit(tid);
        handleSpmMagicOp(op, tid);
        return;
    }
    if (isRtMagicOp(op)) {   // 1.12.18: PIM runtime primitives (thread-MPI shim)
        ensureThreadInit(tid);
        handleRtMagicOp(op, tid);
        return;
    }
    // Extract low 32 bits as opcode, high 32 bits as optional payload size
    uint32_t opcode = static_cast<uint32_t>(op & 0xFFFFFFFF);
    uint32_t payload_size = static_cast<uint32_t>(op >> 32);

    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN) g_roi_begin_seen = true;   // (1.12.115): see SimEnd
    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN) repRoiMark(0);   // (1.12.289): the REP counts at the first roi_begin
    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN && g_sysMode) sysRoiBegin();   // system mode: the untimed phase ends
    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN && g_sysMode) sysContFlushNote(vcpu_index, tid);   // a region begun on a PE: its flush
    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN && !g_sysMode) stackAtRoiBegin(tid);   // 1.12.17: the main thread's stack (a process's map: user mode)
    if (opcode == ZSIM_MAGIC_OP_ROI_BEGIN) {
        a64dec::diag::roiMark();   /* (1.14.15) the PIMID_DEBUG_CHECKS histogram's phase boundary */
        // 1.6 thread-MPI: every rank-thread baselines ITS OWN core at ITS
        // OWN roi_begin (the process-mode contract, per-rank deterministic).
        // A first-rank-baselines-all sweep would capture the other 15 cores
        // at wall-arbitrary points -- stamps relative to those baselines
        // carried run-to-run jitter into every rendezvous downstream.
        if (g_mpi_thread_mode) {
            int prev = g_roiRefCount.fetch_add(1);
            uint32_t cid = (tid < MAX_THREADS) ? cids[tid] : INVALID_CID;
            rankRoiFallback(tid);   // (1.12.199): see the other entry point
            if (cid != INVALID_CID && cid != UNINITIALIZED_CID &&
                cid < zinfo->numCores && zinfo->cores[cid] && !mpi_roi_baselined)
                zinfo->cores[cid]->markRoiBegin();
            g_cutOpenerBegun.store(true);   // (1.12.178): the DRAM cut may fold from here on
            if (prev == 0) {
                /* 1.11.97: the same rule as the
                 * other magic-op entry point -- when the entry barrier has
                 * already rebased every core at kernel entry, nothing is
                 * re-snapshotted (rank 0's core neither, (1.12.199));
                 * otherwise every core is baselined here. */
                const bool barrierBaselined = mpi_roi_baselined;
                in_roi.store(true);
                mpi_roi_baselined = true;
                if (barrierBaselined) {
                    info("[roi] thread-MPI roi_begin after the entry barrier's baseline: rank %u re-baselines nothing; "
                         "every rank's ROI starts where it leaves that barrier (1.11.97)", tid);
                    cosimRoiBeginOffload(tid);
                    return;
                }
                for (uint32_t c = 0; c < zinfo->numCores; c++)
                    if (zinfo->cores[c]) zinfo->cores[c]->markRoiBegin();   // 1.11.97: no barrier has rebased
                snapshotRoiBaseCyc();
                roiRebaseTrafficCounters("thread-MPI first roi_begin");   // 1.11.90
                flushHeldWritebacks();   // 1.12.18 (B3)
                /* 1.11.54: OPEN THE PG/GAP WINDOW HERE TOO. This
                 * branch returns before the legacy path's
                 * pgres.markRoi(), so under thread-MPI the power-gating
                 * residency counters and the devMC gap histogram were either
                 * armed at a LATER event (the first barrier or send/recv,
                 * which carry their own !mpi_roi_baselined guard -- and this
                 * line has just set that flag) or, when roi_begin precedes
                 * any of them, never armed at all: GapHist::armed stayed 0,
                 * every bucket stayed empty, and gapPowerDownResidency
                 * silently fell back to the phase-granular residency. Two
                 * counters that get divided against each other must come
                 * from one window. */
                zinfo->pgres.markRoi(zinfo->numPhases, zinfo->globPhaseCycles);
            }
            // 1.8.4: the opener must open the co-sim device window HERE too
            // -- this branch returns before the legacy block below.
            cosimRoiBeginOffload(tid);
            return;
        }
        in_roi.store(true);
        // Snapshot each core's ROI baseline so the reported cycles/instrs cover
        // ONLY the kernel (roi_begin..roi_end), excluding the serial pre-ROI
        // array-init/setup that otherwise runs on the launcher PE and dominates.
        /* 1.11.57 (latent F010): ONE THREAD SNAPSHOTS EVERY CORE, and the
         * condition that makes that reproducible is stated rather than
         * assumed. Core::markRoiBegin captures instrs, the mix accumulators
         * and pgAct.activePhases; if another guest thread were retiring BBLs
         * on another core at this instant, that core's baseline would land at
         * a schedule-dependent point and the ROI window would differ run to
         * run. It does not happen in the shipped workloads: they call
         * zsim_roi_begin() from the single main thread BEFORE any parallel
         * region, and the shared-memory variants bracket the parallel region
         * rather than opening the ROI inside it. Nothing tears either -- the
         * fields are aligned 64-bit stores -- so the exposure is a shifted
         * baseline, not a corrupt one. The thread-MPI path does not have this
         * shape at all: it baselines only the calling rank's own core. */
        for (uint32_t c = 0; c < zinfo->numCores; c++)
            if (zinfo->cores[c]) zinfo->cores[c]->markRoiBegin();
        zinfo->pgres.markRoi(zinfo->numPhases, zinfo->globPhaseCycles);   // 1.11.18: PG residency window
        roiWallBegin(tid);   // 1.12.18: run time = elapsed wall clock (before the replay window opens)
        // This rank got a real roi_begin -> don't also synthesize a baseline at
        // the first MPI op (see handleMpiMagicOp). rank 0 takes this path.
        mpi_roi_baselined = true;
        snapshotRoiBaseCyc();
        if (g_spCut) {   // 1.12.18: each device PE's ROI origin starts at its own baseline (PEMemoryInterface::cutRoiRel)
            for (uint32_t c = 0; c < zinfo->numCores; c++)
                if (zinfo->cores[c] && zinfo->cores[c]->wakeStampable()) PEMemoryInterface::spSetOrigin(c, zinfo->cores[c]->getRoiBaseCycle());
            PEMemoryInterface::clkClearOrigins();   // 1.12.21: in-order / OOO cores start on their snapshot origin
            g_spOrgGen.fetch_add(1, std::memory_order_relaxed);   // (1.12.206): releases stamped before now are on the old axis
        }
        roiRebaseTrafficCounters("roi_begin");   // 1.11.90
        // Co-sim: ROI = offload region (see the twin handler above).
        cosimRoiBeginOffload(tid);
    } else if (opcode == ZSIM_MAGIC_OP_ROI_END) {
        pimid::pumReportRoi();   // (1.14.19): the per-run PuM table, once
        if (!g_mpi_thread_mode) roiWallEnd(tid, "roi_end");   // 1.12.18: on the core that ran the ROI, before any migration
        if (g_cosim_mode && !g_cosim_no_offload && tid < MAX_THREADS && !g_sysMode) {   // system mode: no thread moved
            g_in_device_region.store(false);
            g_roi_offload_window.store(false, std::memory_order_release);   // 1.11.94
            if (g_mpi_thread_mode) {
                /* 1.8.7: the MPI opener (rank 0) is a PE-resident rank exactly
                 * like the others -- NO migration (removes even 1.8.6's residual
                 * rank-0 device->host leg; now truly ZERO migrations), and NO
                 * tail marker / g_deviceWorkers decrement HERE. It is tail-marked
                 * UNIFORMLY at the closing-barrier op (post-barrier), identical
                 * to ranks 1..N-1, and drains g_deviceWorkers there too, so its
                 * reduce-ROOT tail is measured from the same point as every peer.
                 * roi_end only flips the window to CLOSING. The OMP master (else
                 * branch) is UNTOUCHED: its workers are joined before roi_end, so
                 * its immediate host migration is validated. */
                info("Thread %d: ROI offload end (co-sim MPI opener, PE-resident, marked at barrier) [1.8.7]", tid);
                g_closeBarGen.store(tid < MAX_THREADS ? g_rankBarGen[tid] + 1 : 0);   // (1.12.181): the barrier it closes at
                g_roiClosing.store(true);
            } else {
                thread_domain[tid].store(DOMAIN_HOST);
                // BUSY-WAIT occupancy (1.7.3, HANDOFF ISSUE 2, CUDA-default -- no IRQ,
                // no polling knob): while the device kernel ran, the host core was NOT
                // free to do other useful work -- it spun on the completion fence. In
                // device-only co-sim this is represented BY CONSTRUCTION: the single
                // launcher thread is either on the host (pre-offload flush+launch, and
                // post-offload readback) or on the device PE running the kernel -- it
                // is NEVER two places at once and NEVER races ahead to do other host
                // work during the device compute (there IS no other work in device-
                // only mode). The task-region measurement window (the makespan across
                // all cores) therefore already includes the device-execution duration
                // via the device PE, and the launch/flush costs charged at the doorbell
                // sit inside that window on the host timeline. The host cannot skip
                // ahead free -- it is self-penalized for the wait, exactly as a CUDA
                // busy-wait would be. (A multi-core host that could overlap independent
                // host work during offload would need an explicit spin charge here;
                // deferred with the multi-core-host baseline ladder.)
                if (thread_initialized[tid]) {
                    uint32_t cid = cids[tid];
                    if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
                        if (g_detOrder && detActive() && tid < MAX_THREADS) { if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1); }   // (1.12.123): its re-join is awaited
                        zinfo->sched->leave(procIdx, tid, cid);
                    }
                    zinfo->sched->finish(procIdx, tid);
                    thread_initialized[tid] = false;
                    clearCid(tid);
                }
                ensureThreadInit(tid);  // host mask
                info("Thread %d: ROI offload end (co-sim)", tid);
                // OMP master leaves the device here; window is CLOSING.
                g_deviceWorkers.fetch_sub(1);
                g_roiClosing.store(true);
            }
            // (MPI opener path set g_roiClosing above and defers its
            //  g_deviceWorkers decrement + tail marker to the closing barrier.)
        }
        // 1.6 thread-MPI: only the LAST rank out freezes stats + terminates;
        // earlier enders still owe MPI protocol work (closing barrier,
        // serving collectives) on live cores.
        if (g_mpi_thread_mode) {
            if (g_roiRefCount.fetch_sub(1) - 1 > 0) return;
            if (g_cosim_mode && !g_cosim_no_offload &&
                (g_deviceWorkers.load() > 0 || g_ranksEnteredN.load() < g_mpi_rank_count)) {   // (1.12.170): a rank still owes its kernel
                /* 1.8.4 ROI window: the window is closing but other ranks
                 * are still computing on device PEs. The LAST rank out (at
                 * its barrier arrival, handleMpiMagicOp) freezes stats;
                 * freezing here at the opener's roi_end would truncate
                 * every other rank's compute tail. */
                return;
            }
            if (lastRankRule()) {
                /* 1.11.97: device scope, same
                 * reason. The opener's roi_end only marks the ROI as
                 * closing; the N-th arrival at the next barrier (MPI_TIME
                 * handler) freezes the stats. See g_devRoiClosing. The host
                 * ranks of a no-offload baseline end their ROI the same way
                 * (hostRankLastRankRule). */
                g_devRoiClosing.store(true);
                if (hostRankLastRankRule()) {
                    info("Thread %d: ROI end (host-rank MPI opener, no-offload baseline): closing, "
                         "stats freeze at the last rank's barrier arrival", tid);
                } else {
                    info("Thread %d: ROI end (device-scope MPI opener): closing, "
                         "stats freeze at the last rank's barrier arrival [1.11.97]", tid);
                }
                return;
            }
            // This rank finished its ROI -> EXITED, so the epoch cut advances over
            // the still-running peers instead of pinning on this (now frozen) core.
            if (tid < MAX_THREADS && cids[tid] < MAX_THREADS)
                g_coreRoiState[cids[tid]].store(2, std::memory_order_release);
            in_roi.store(false);
            g_mpiRoiEndTid = tid;   // the run time of a host-rank run ends on this thread's core (roiWallCloseMpi)
            dumpTerminationStats();
            /* 1.12.18 (2026-10-24, MPI checksums): the last rank is out of its ROI, the
             * stats are written; the program now runs to its own exit
             * unsimulated (pimidPostRoiFree), as after a shared-memory ROI,
             * so rank 0's BENCH_CHECKSUM is printed. It used to end here at
             * the next Join (_exit before the print). */
            g_postRoiSince = postRoiWallSec();
            __sync_synchronize();
            g_postRoiFree = 1;
            if (g_sysMode) sysPostRoiBegin(tid);   // system mode: the guest runs on unsimulated (see there)
            if (zinfo->sched) zinfo->sched->releaseForPostRoi();   // (1.12.121): no thread is left waiting in the barrier
            zinfo->terminationConditionMet = true;
            return;
        }
        in_roi.store(false);
        if (getenv("PIMID_MPI_RANK")) {
            /* MPI rank: freeze the ROI-scoped stats NOW (deterministic ROI
             * end) but DO NOT request termination -- this rank still owes MPI
             * protocol work (the closing barrier; serving the reduce as
             * root). The watchdog SimEnd here killed rank 0 mid-protocol at
             * high rank counts: peers then blocked forever on the dead
             * root's full mailbox ring (16 sends succeed, the rest
             * send_WAIT_full -- observed exactly in the 32-rank trace). The
             * process ends naturally at guest exit; SimEnd then skips the
             * already-done dump. At 4/8 ranks the old race was won by
             * timing luck; this makes the semantics deterministic. */
            dumpTerminationStats();
        } else {
            /* 1.12.18: write the stats now; the program then runs to its own
             * exit (pimidPostRoiFree), so its output after the ROI survives. */
            dumpTerminationStats();
            g_postRoiSince = postRoiWallSec();
            __sync_synchronize();
            g_postRoiFree = 1;
            if (g_sysMode) sysPostRoiBegin(tid);   // system mode: the guest runs on unsimulated (see there)
            if (zinfo->sched) zinfo->sched->releaseForPostRoi();   // (1.12.121): no thread is left waiting in the barrier
            zinfo->terminationConditionMet = true;
        }
    } else if (opcode == ZSIM_MAGIC_OP_WORK_BEGIN) {
        if (g_cosim_no_offload) return;  // NO_OFFLOAD baseline: WORK is stat-only (no migrate/charge)
        // Kernel LAUNCH cost (1.7.3) charged on the HOST core at the WORK offload
        // doorbell BEFORE the device migration (see the twin handler above).
        chargeLaunchCost(tid);
        /* PCIe/CXL offload timing: host -> device transfer latency, charged
         * on the HOST core -- 1.11.57 (latent D012), see the twin handler
         * above for why the post-migration position spent host-clocked cycles
         * at the device clock. */
        uint32_t pcieLat = boundaryTransferCycles(payload_size);
        if (pcieLat > 0) {
            BblInfo* bbl = createSimpleBblInfo(pcieLat, 0, true);  // 1.11.7: no phantom fetch; 1.11.16: injected charge
            fPtrs[tid].bblPtr(tid, 0, bbl);
        }
        drainHostCharges(tid);  // retire launch + h2d BBLs before migration drops them
        thread_domain[tid].store(DOMAIN_DEVICE);
        g_in_device_region.store(true);
        uint64_t cnt = ++offload_count;
        /* If thread already running on a host core, leave it and
         * re-initialize with device_mask so it joins a device PE. */
        if (thread_initialized[tid]) {
            uint32_t cid = cids[tid];
            if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
                if (g_detOrder && detActive() && tid < MAX_THREADS) { if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1); }   // (1.12.123): its re-join is awaited
                if ((g_mpi_thread_mode || g_spCut) && cid < MAX_THREADS) g_coreRoiState[cid].store(3, std::memory_order_release);   // (1.14.27): VACATED, see migrateThreadToDomain
                zinfo->sched->leave(procIdx, tid, cid);
                spAxisNote(tid, cid, false);   // (1.14.27)
            }
            zinfo->sched->finish(procIdx, tid);
            thread_initialized[tid] = false;
            clearCid(tid);
        }
        ensureThreadInit(tid);
        __sync_fetch_and_add(&zinfo->xing.h2dBytes, (uint64_t)payload_size);
        __sync_fetch_and_add(&zinfo->xing.count, 1);
        info("Thread %d: WORK_BEGIN (device offload #%lu, %u bytes)", tid,
             (unsigned long)cnt, payload_size);
        return;
    } else if (opcode == ZSIM_MAGIC_OP_WORK_END) {
        if (g_cosim_no_offload) return;  // NO_OFFLOAD baseline: WORK is stat-only (no migrate/charge)
        g_in_device_region.store(false);
        /* Migrate back to a host core -- see the WORK_END handler above. */
        thread_domain[tid].store(DOMAIN_HOST);
        if (thread_initialized[tid]) {
            uint32_t cid = cids[tid];
            if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
                if (g_detOrder && detActive() && tid < MAX_THREADS) { if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1); }   // (1.12.123): its re-join is awaited
                if ((g_mpi_thread_mode || g_spCut) && cid < MAX_THREADS) g_coreRoiState[cid].store(3, std::memory_order_release);   // (1.14.27): VACATED, see migrateThreadToDomain
                zinfo->sched->leave(procIdx, tid, cid);
                spAxisNote(tid, cid, true);   // (1.14.27)
            }
            zinfo->sched->finish(procIdx, tid);
            thread_initialized[tid] = false;
            clearCid(tid);
        }
        ensureThreadInit(tid);  // will use host_mask
        /* PCIe/CXL return timing: device->host transfer latency */
        uint32_t pcieLat = boundaryTransferCycles(payload_size);
        if (pcieLat > 0) {
            BblInfo* bbl = createSimpleBblInfo(pcieLat, 0, true);  // 1.11.7: no phantom fetch; 1.11.16: injected charge
            fPtrs[tid].bblPtr(tid, 0, bbl);
        }
        __sync_fetch_and_add(&zinfo->xing.d2hBytes, (uint64_t)payload_size);
        __sync_fetch_and_add(&zinfo->xing.count, 1);
        info("Thread %d: WORK_END (%u bytes)", tid, payload_size);
        return;
    } else {
        return;
    }
    uint64_t count = ++roi_transition_count;
    info("ROI %s (transition #%lu)", opcode == ZSIM_MAGIC_OP_ROI_BEGIN ? "BEGIN" : "END",
         (unsigned long)count);
}

/**
 * Translation block callback -- instruments each TB with:
 *   1. A BBL callback on the first instruction
 *   2. Memory callbacks on each instruction
 */
static void tb_trans_cb(struct qemu_plugin_tb *tb, void *userdata) {
    size_t n_insns = qemu_plugin_tb_n_insns(tb);
    uint64_t tb_addr = qemu_plugin_tb_vaddr(tb);

    /* Compute total TB size */
    uint32_t tb_bytes = 0;
    for (size_t i = 0; i < n_insns; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        tb_bytes += (uint32_t)qemu_plugin_insn_size(insn);
    }

    /* Get or create BblInfo for this TB (decodes DynUops when OOO is present) */
    BblInfo* bblInfo = getOrCreateBblInfo(tb_addr, (uint32_t)n_insns, tb_bytes, tb);

    /* Allocate persistent userdata for this TB's callbacks.
     * QEMU may re-translate TBs, so we use the cached BblInfo.
     * The TbUserdata is leaked intentionally -- it persists for the
     * lifetime of the process. */
    TbUserdata* tud = (TbUserdata*)malloc(sizeof(TbUserdata));
    tud->bblInfo = bblInfo;
    tud->tbAddr = tb_addr;
    tud->approxKeys = nullptr;
    tud->numApproxKeys = 0;
    tud->numInsns = (uint32_t)n_insns;
    tud->endsInCondBranch = false;
    tud->brPc = tud->brTakenTarget = tud->brFallthrough = 0;
    tud->termKind = 0;
    tud->termPc = tud->termRetAddr = 0;
    tud->rtRegion = RTR_OTHER;   // 1.12.18: PIM runtime primitives
    tud->rtSym = 0;
    if (g_rt.enabled) rtClassifyTb(tb_addr, &tud->rtRegion, &tud->rtSym);
    tud->tbPhys = tb_addr;   // system mode: the fields below (read only when g_sysMode)
    tud->sysKernel = (uint8_t)((tb_addr >> 47) & 1);
    tud->sysRep = 0; tud->sysEvAny = 0; tud->sysCost = 0;
    memset(tud->sysEv, 0, sizeof(tud->sysEv));
    if (g_sysMode) (void)qemu_plugin_translate_vaddr(tb_addr, &tud->tbPhys);

    /* Branch-predictor wiring (OOO and decode-enabled in-order): classify this
     * TB's TERMINATOR so its outcome can be resolved from the next TB's start
     * address and fed to the core's predictors:
     *  - conditional jcc            -> direction feed (2-level predictor)
     *  - direct call (E8)           -> RAS push (target always predicted)
     *  - indirect call (FF /2,/3)   -> BTB target check + RAS push
     *  - indirect jmp (FF /4,/5)    -> BTB target check
     *  - ret (C3/C2)                -> RAS pop + target check
     *  - direct jmp (E9/EB)         -> CF_DIR_JMP (1.12.1): the
     *    decode resteer of the predictor-less in-order mode (branchPredictor
     *    none); the OOO and the PAg in-order cores ignore it, as they ignored
     *    the unfed jmp before (a fixed target, always predicted).
     * The replay classifier (zsim_trace_driver.cpp classifyTerminator) is a
     * copy of this one and must stay identical (1.11.100).
     * Since 1.11.15 g_decode_enabled defaults to TRUE for every core type
     * (census decode-always); only the PIMID_NODECODE escape restores the
     * old (ooo && !ooo_nodecode) || (inorder && !inorder_nodecode) gate. */
    if (g_decode_enabled && n_insns > 0 && peIsX86()) {
        struct qemu_plugin_insn* last = qemu_plugin_tb_get_insn(tb, n_insns - 1);
        uint64_t lpc = qemu_plugin_insn_vaddr(last);
        size_t lsz = qemu_plugin_insn_size(last);
        uint8_t lb[16];
        qemu_plugin_insn_data(last, lb, sizeof(lb));
        uint32_t p = 0;
        /* Skip legacy prefixes (segment/hint 2E/3E/26/36/64/65, opsize 66,
         * addrsize 67, rep F2/F3 -- e.g. the "rep ret" idiom F3 C3) and REX. */
        while (p < lsz && (lb[p] == 0x2E || lb[p] == 0x3E || lb[p] == 0x26 ||
                           lb[p] == 0x36 || lb[p] == 0x64 || lb[p] == 0x65 ||
                           lb[p] == 0x66 || lb[p] == 0x67 ||
                           lb[p] == 0xF2 || lb[p] == 0xF3)) p++;
        if (p < lsz && lb[p] >= 0x40 && lb[p] <= 0x4F) p++;        /* REX */
        int64_t rel = 0; bool isCond = false;
        if (p < lsz && lb[p] >= 0x70 && lb[p] <= 0x7F && (p + 1) < lsz) {
            rel = (int8_t)lb[p + 1]; isCond = true;                /* jcc rel8 */
        } else if ((p + 5) < lsz + 1 && lb[p] == 0x0F &&
                   lb[p + 1] >= 0x80 && lb[p + 1] <= 0x8F && (p + 5) < lsz) {
            rel = (int32_t)((uint32_t)lb[p + 2] | ((uint32_t)lb[p + 3] << 8) |
                            ((uint32_t)lb[p + 4] << 16) | ((uint32_t)lb[p + 5] << 24));
            isCond = true;                                        /* jcc rel32 */
        }
        if (isCond) {
            tud->endsInCondBranch = true;
            tud->brPc = lpc;
            tud->brFallthrough = lpc + lsz;
            tud->brTakenTarget = lpc + lsz + (uint64_t)rel;
        } else if (p < lsz) {
            uint8_t opb = lb[p];
            if (opb == 0xE8) {                                    /* direct call */
                tud->termKind = CF_DIR_CALL;
                tud->termPc = lpc;
                tud->termRetAddr = lpc + lsz;
            } else if (opb == 0xC3 || opb == 0xC2) {              /* ret */
                tud->termKind = CF_RET;
                tud->termPc = lpc;
            } else if (opb == 0xFF && (p + 1) < lsz) {            /* grp5 */
                uint8_t ext = (lb[p + 1] >> 3) & 7;
                if (ext == 2 || ext == 3) {                       /* call r/m */
                    tud->termKind = CF_IND_CALL;
                    tud->termPc = lpc;
                    tud->termRetAddr = lpc + lsz;
                } else if (ext == 4 || ext == 5) {                /* jmp r/m */
                    tud->termKind = CF_IND_JMP;
                    tud->termPc = lpc;
                }
            } else if (opb == 0xE9 || opb == 0xEB) {              /* direct jmp (1.12.1) */
                tud->termKind = CF_DIR_JMP;
                tud->termPc = lpc;
            }
        }
    } else if (g_decode_enabled && n_insns > 0) {
        /* (1.14.14) rv64, (1.14.15) aarch64: the same control-flow feed from
         * the ISA's terminator (branches, calls, jumps and returns). */
        struct qemu_plugin_insn* last = qemu_plugin_tb_get_insn(tb, n_insns - 1);
        const uint64_t lpc = qemu_plugin_insn_vaddr(last);
        const size_t lsz = qemu_plugin_insn_size(last);
        uint8_t lb[16];
        qemu_plugin_insn_data(last, lb, sizeof(lb));
        uint8_t tk = 0;
        bool cond = false, valid = false;
        uint64_t target = 0, retAddr = 0;
        if (g_peIsa == peisa::ISA_AARCH64) {
            const a64dec::TermInfo ti = a64dec::classify(lb, (uint32_t)lsz, lpc);
            tk = ti.kind; cond = ti.conditional; valid = ti.valid;
            target = ti.target; retAddr = ti.retAddr;
        } else {
            const riscvdec::TermInfo ti = riscvdec::classify(lb, (uint32_t)lsz, lpc);
            tk = ti.kind; cond = ti.conditional; valid = ti.valid;
            target = ti.target; retAddr = ti.retAddr;
        }
        if (valid) {
            if (cond) {
                tud->endsInCondBranch = true;
                tud->brPc = lpc;
                tud->brFallthrough = lpc + lsz;
                tud->brTakenTarget = target;
            } else {
                /* the two decoders' TermKind values are the same */
                switch (tk) {
                    case riscvdec::TERM_DIR_CALL: tud->termKind = CF_DIR_CALL; break;
                    case riscvdec::TERM_IND_CALL: tud->termKind = CF_IND_CALL; break;
                    case riscvdec::TERM_RET:      tud->termKind = CF_RET; break;
                    case riscvdec::TERM_DIR_JMP:  tud->termKind = CF_DIR_JMP; break;
                    case riscvdec::TERM_IND_JMP:  tud->termKind = CF_IND_JMP; break;
                    default: break;
                }
                tud->termPc = lpc;
                tud->termRetAddr = retAddr;
            }
        }
    }

    if (g_ooo_dump) {
        std::lock_guard<std::mutex> lock(bblCacheMutex);
        auto ai = g_tbApproxCache.find(tb_addr);
        if (ai != g_tbApproxCache.end()) {
            tud->approxKeys = ai->second.first;
            tud->numApproxKeys = ai->second.second;
        }
    }

    bool bbl_registered = false;

    /* Track in-TB mov $imm, %rcx -> xchg %rcx, %rcx pairs.
     * prev_magic_op is local (no cross-vCPU race).  Cross-TB communication
     * is deferred to execution time via per-vCPU pending_magic_op[]. */
    uint64_t prev_magic_op = 0;
    struct qemu_plugin_insn *last_magic_mov_insn = NULL;

    for (size_t i = 0; i < n_insns; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        size_t insn_sz = qemu_plugin_insn_size(insn);
        uint8_t insn_buf[16];
        qemu_plugin_insn_data(insn, insn_buf, sizeof(insn_buf));
        const uint8_t *bytes = insn_buf;

        /* system mode (repeatable runs): the block's callback is the first callback of its first instruction, ahead of
         * that instruction's own (PAUSE, a magic operation). A block the schedule leaves before it runs (a vCPU that
         * waited for its turn while the translation cache was flushed) is left in that callback, so it has run none
         * of them, and runs each once when it runs; behind them, a PAUSE that began a block ended the turn only when
         * the cache was flushed while the vCPU waited, so the size of the cache changed the schedule. */
        if (g_sysDet && i == 0) {
            const bool rtRegs = (tud->rtSym & 0x8000) != 0 || (g_sys.runtimePc && !tud->sysKernel);
            qemu_plugin_register_vcpu_insn_exec_cb(
                insn, insn_exec_cb, rtRegs ? QEMU_PLUGIN_CB_R_REGS : QEMU_PLUGIN_CB_NO_REGS, tud);
            bbl_registered = true;
        }
        /* system mode (repeatable runs): PAUSE (f3 90), the spin-wait hint, ends an untimed turn */
        if (g_sysDet && insn_sz == 2 && bytes[0] == 0xf3 && bytes[1] == 0x90)
            qemu_plugin_register_vcpu_insn_exec_cb(insn, sysPauseCb, QEMU_PLUGIN_CB_NO_REGS, NULL);

        /* (1.14.14) rv64 magic-op marker: addi x0, t0, 0; (1.14.15) aarch64:
         * HINT #126 (pe_isa.h). The op code is read from t0/x9 at execution
         * time, as %rcx is on x86-64, so runtime-built op values work the
         * same way. */
        if (!peIsX86()) {
            const bool marker = (g_peIsa == peisa::ISA_AARCH64)
                                    ? peisa::isA64Marker(bytes, insn_sz)
                                    : peisa::isRvMarker(bytes, insn_sz);
            if (marker) {
                qemu_plugin_register_vcpu_insn_exec_cb(
                    insn, magic_insn_exec_cb, QEMU_PLUGIN_CB_R_REGS, NULL);
                prev_magic_op = 0;
                last_magic_mov_insn = NULL;
                continue;
            }
            prev_magic_op = 0;
            last_magic_mov_insn = NULL;
        } else {
        /* Detect xchg %rcx, %rcx (48 87 c9) */
        if (insn_sz == 3 && bytes[0] == 0x48 && bytes[1] == 0x87
                && bytes[2] == 0xc9) {
            uint32_t prev_opcode = static_cast<uint32_t>(prev_magic_op & 0xFFFFFFFF);
            if (prev_opcode == ZSIM_MAGIC_OP_ROI_BEGIN
                    || prev_opcode == ZSIM_MAGIC_OP_ROI_END
                    || prev_opcode == ZSIM_MAGIC_OP_WORK_BEGIN
                    || prev_opcode == ZSIM_MAGIC_OP_WORK_END
                    || isMpiMagicOp(prev_magic_op)
                    || isSpmMagicOp(prev_magic_op)
                    || isRtMagicOp(prev_magic_op)
                    || isPumMagicOp(prev_magic_op)) {   // 1.12.18; (1.14.19) PuM
                /* In-TB case: mov+xchg in same TB -- opcode known at
                 * translation time, passed as fallback via userdata.  The
                 * callback reads the real %rcx at execution time (R_REGS) as
                 * the authoritative value so runtime-built sizes are captured. */
                qemu_plugin_register_vcpu_insn_exec_cb(
                    insn, magic_insn_exec_cb, QEMU_PLUGIN_CB_R_REGS,
                    (void *)(uintptr_t)prev_magic_op);
            } else {
                /* Cross-TB case: no preceding mov in this TB -- read the real
                 * %rcx at execution time (R_REGS); the per-vCPU pending slot
                 * serves only as a fallback. */
                qemu_plugin_register_vcpu_insn_exec_cb(
                    insn, xchg_pending_exec_cb, QEMU_PLUGIN_CB_R_REGS,
                    NULL);
            }
            prev_magic_op = 0;
            last_magic_mov_insn = NULL;
            continue;
        }

        /* Check if this instruction is mov $imm, %rcx/%ecx (magic op setup).
         * Three possible encodings:
         *   b9 xx xx xx xx          -- mov $imm32, %ecx  (5 bytes)
         *   48 c7 c1 xx xx xx xx   -- mov $imm32, %rcx  (7 bytes)
         *   48 b9 xx*8             -- movabs $imm64, %rcx (10 bytes) */
        prev_magic_op = 0;
        last_magic_mov_insn = NULL;
        if (insn_sz == 5 && bytes[0] == 0xb9) {
            prev_magic_op = (uint32_t)bytes[1] | ((uint32_t)bytes[2] << 8)
                          | ((uint32_t)bytes[3] << 16) | ((uint32_t)bytes[4] << 24);
        } else if (insn_sz == 7 && bytes[0] == 0x48 && bytes[1] == 0xc7
                   && bytes[2] == 0xc1) {
            prev_magic_op = (uint32_t)bytes[3] | ((uint32_t)bytes[4] << 8)
                          | ((uint32_t)bytes[5] << 16) | ((uint32_t)bytes[6] << 24);
        } else if (insn_sz == 10 && bytes[0] == 0x48 && bytes[1] == 0xb9) {
            /* movabs $imm64,%rcx -- read the FULL 8-byte immediate. The high 32
             * bits carry the optional WORK_BEGIN payload size; reading only the
             * low 4 bytes (as before) silently dropped it, so sized transfers
             * were charged as 0 bytes. Cast each byte to uint64_t before shifting
             * past bit 31 to avoid 32-bit overflow. */
            prev_magic_op = (uint64_t)bytes[2]        | ((uint64_t)bytes[3] << 8)
                          | ((uint64_t)bytes[4] << 16) | ((uint64_t)bytes[5] << 24)
                          | ((uint64_t)bytes[6] << 32) | ((uint64_t)bytes[7] << 40)
                          | ((uint64_t)bytes[8] << 48) | ((uint64_t)bytes[9] << 56);
        }
        if (prev_magic_op != 0) {
            last_magic_mov_insn = insn;
        }
        }   /* end of the x86-64 marker detection (1.14.14) */

        /* Register BBL callback on first non-magic instruction of TB */
        if (!bbl_registered) {
            /* 1.12.18: a libgomp entry point reads registers (team size, return address); system mode: a user block
             * reads its instruction pointer (insn_exec_cb, pcD) */
            const bool rtRegs = (tud->rtSym & 0x8000) != 0 || (g_sysMode && g_sys.runtimePc && !tud->sysKernel);
            qemu_plugin_register_vcpu_insn_exec_cb(
                insn, insn_exec_cb, rtRegs ? QEMU_PLUGIN_CB_R_REGS : QEMU_PLUGIN_CB_NO_REGS, tud);
            bbl_registered = true;
        }

        if (g_sysMode) {   /* system mode: what the instruction adds to the block's pricing, and the TLB's upkeep */
            const SysInsn si = sysDecode(bytes, insn_sz, (qemu_plugin_insn_vaddr(insn) >> 47) & 1, isAtomicRmw(bytes, insn_sz));
            if (i == 0 && isRepString(bytes, insn_sz)) tud->sysRep = 1;
            for (int ev : {si.ev, si.kev}) {
                if (ev < 0) continue;
                if (tud->sysEv[ev] < 255) tud->sysEv[ev]++;
                tud->sysEvAny = 1;
                if (ev < SYS_EV_PRICED) tud->sysCost += g_sys.evCycles[ev];
            }
            if (si.cr3Src >= 0 && (g_sys.tlbOn || g_sys.cswitchOn))   // the TLB's upkeep, the context-switch detection
                qemu_plugin_register_vcpu_insn_exec_cb(insn, sysCr3Write, QEMU_PLUGIN_CB_R_REGS, (void*)(uintptr_t)(si.cr3Src + 1));
            else if (g_sys.tlbOn) {
                if (si.invlpg)
                    qemu_plugin_register_vcpu_insn_exec_cb(insn, sysInvlpg, QEMU_PLUGIN_CB_R_REGS, (void*)(uintptr_t)si.invlpgOperand);
                else if (si.kernelEntry && g_sys.tlbReadLeafEntry)
                    qemu_plugin_register_vcpu_insn_exec_cb(insn, sysKernelEntry, QEMU_PLUGIN_CB_R_REGS, NULL);
            }
        }

        /* Register memory callback for every instruction (REP strings tagged for the guard above;
         * 1.12.18: atomic read-modify-writes tagged for the lock-word model, "model the lock word").
         * (1.14.14) the x86 byte patterns are not looked for under another ISA. */
        void* memUd = (peIsX86() && isRepString(bytes, insn_sz)) ? (void *)&rep_string_tag
                    : (peIsX86() && g_lockSync && isAtomicRmw(bytes, insn_sz)) ? (void *)&lock_rmw_tag : NULL;
        {   // (1.14.27) instructions timed as something else: counted, see silentReport
            const int sk = silentKindOf(bytes, (uint32_t)insn_sz);
            if (sk >= 0) {
                static struct qemu_plugin_scoreboard* const sb = (g_silentSb = qemu_plugin_scoreboard_new(sizeof(SilentCnt)));   // once, also with two CPUs here
                (void)sb;
                qemu_plugin_register_vcpu_insn_exec_inline_per_vcpu(insn, QEMU_PLUGIN_INLINE_ADD_U64, silentCtr(sk), 1);
            }
        }
        if (g_x86SwPrefetch && peIsX86()) {   // (1.14.27)
            const x86dec::PfEa ea = x86dec::swPrefetchEa(bytes, (uint32_t)insn_sz);
            if (ea.pf) qemu_plugin_register_vcpu_insn_exec_cb(insn, swPrefetchCb, QEMU_PLUGIN_CB_R_REGS, new SwPfOp{ea, qemu_plugin_insn_vaddr(insn) + insn_sz});
        }
        if (!memUd && peIsX86()) {
            const uint8_t fk = x86dec::flushKindOf(bytes, (uint32_t)insn_sz);
            if (fk == isaprofile::FK_CLFLUSH) memUd = (void *)&flush_tag_clflush;
            else if (fk == isaprofile::FK_CLFLUSHOPT) memUd = (void *)&flush_tag_clflushopt;
            else if (fk == isaprofile::FK_CLWB) memUd = (void *)&flush_tag_clwb;
            if (!memUd && g_x86NtStores) {   // (1.14.27)
                const uint32_t nb = x86dec::ntStoreBytesOf(bytes, (uint32_t)insn_sz);
                if (nb) memUd = (void *)&nt_store_tag[nb == 32 ? 3 : nb == 16 ? 2 : nb == 8 ? 1 : 0];
            }
        }
        /* (1.14.15) PIMID_DEBUG_CHECKS=1 under aarch64: pair each instruction's decoded load/store
         * micro-ops with the accesses QEMU reports for it, for the memory-access histogram at exit.
         * No callback is added and no record is kept otherwise. */
        if (unlikely(peIsA64MemDiag())) {
            a64dec::Decoded dd;
            a64dec::decodeInstr(bytes, (uint32_t)insn_sz, dd);
            a64dec::diag::Rec* dr = a64dec::diag::rec(dd, qemu_plugin_insn_vaddr(insn));
            qemu_plugin_register_vcpu_insn_exec_cb(insn, a64diagExecCb, QEMU_PLUGIN_CB_NO_REGS, dr);
            memUd = dr;
        }
        qemu_plugin_register_vcpu_mem_cb(
            insn, mem_cb, QEMU_PLUGIN_CB_NO_REGS,
            QEMU_PLUGIN_MEM_RW, memUd);
        if (const int at = (!g_sysMode && barLast()) ? barAtomicKind(bytes, insn_sz) : 0)   // (1.14.70)
            qemu_plugin_register_vcpu_mem_cb(insn, barAtomicCb, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_RW, at == 2 ? (void*)&g_barHave : nullptr);
    }

    /* If the TB ends with a mov $imm, %rcx that wasn't consumed by an xchg
     * in this TB, register an execution callback to store the opcode into
     * the per-vCPU pending slot for the next TB's xchg to pick up. */
    if (prev_magic_op != 0 && last_magic_mov_insn != NULL) {
        qemu_plugin_register_vcpu_insn_exec_cb(
            last_magic_mov_insn, mov_magic_exec_cb, QEMU_PLUGIN_CB_NO_REGS,
            (void *)(uintptr_t)prev_magic_op);
    }
}

/* ---- 1.12.17: guest thread stacks (zsim.h stackLo) ----
 * glibc maps each thread's stack with mmap(MAP_STACK) and clone()s the thread
 * onto it; the main thread's stack is the mapping holding its stack pointer at
 * roi_begin. Guest and host share the address space (guest_base 0), so that
 * mapping is found in /proc/self/maps. */
static std::mutex g_stackMu;
static uint64_t g_stackMapLen[MAX_VCPU_SLOTS];          /* pending mmap(MAP_STACK) length per vCPU */
static const uint32_t kStackMaps = 256;            /* recent MAP_STACK mappings, a ring */
static uint64_t g_stackMapLo[kStackMaps], g_stackMapHi[kStackMaps];
static uint32_t g_stackMapNext = 0;

/* (1.14): the single core schedMaskFor(tid) allows thread tid to run on, or ~0u when >1 core is allowed */
static uint32_t pinnedPeCoreFor(uint32_t tid) {
    if (tid >= MAX_THREADS || tidToVcpu[tid] == UNINITIALIZED_CID) return ~0u;
    if (g_cosim_mode && (g_cosim_no_offload || thread_domain[tid].load() != DOMAIN_DEVICE)) return ~0u;
    const g_vector<bool>& m = schedMaskFor(tid);
    uint32_t only = ~0u;
    for (uint32_t c = 0; c < m.size(); c++) {
        if (!m[c]) continue;
        if (only != ~0u) return ~0u;
        only = c;
    }
    return only;
}

/* (1.14): claim registered stack slot for the PE that runs thread tid; in an offloading co-simulation
 * while tid is still in DOMAIN_HOST, setCid claims it when tid binds to its device PE. */
static void stackClaimForThread(uint32_t tid, uint32_t slot) {
    if (g_sysMode || !zinfo || !zinfo->peMiN || tid >= MAX_THREADS || slot >= GlobSimInfo::kMaxStackRanges) return;
    if (g_cosim_mode && (g_cosim_no_offload || thread_domain[tid].load() != DOMAIN_DEVICE)) return;
    uint32_t cid = (cids[tid] < zinfo->numCores) ? cids[tid] : ~0u;
    const char* how = (cid != ~0u) ? "running core" : nullptr;
    if (cid == ~0u) { cid = pinnedPeCoreFor(tid); if (cid != ~0u) how = "pin"; }
    if (cid == ~0u && zinfo->sched) { cid = zinfo->sched->scheduledCid(procIdx, tid); if (cid != ~0u) how = "scheduler"; }
    if (PEMemoryInterface* mi = mpiHomeMi(cid)) mi->claimStack(slot, how);
}

/* (1.14): after clone settles in syscall_ret_cb, claim a PE-domain stack whose thread had no single-core
 * mask (PIMID_NO_PE_PIN=1 or modulo collision) once the scheduler has assigned its core; if still queued, setCid
 * claims it when the thread binds. */
static void stackFinishClone(uint32_t tid, uint32_t slot) {
    if (g_sysMode || !zinfo || !zinfo->peMiN || tid >= MAX_THREADS || slot >= GlobSimInfo::kMaxStackRanges) return;
    if (zinfo->stackOwner[slot] > 0) return;
    if (g_cosim_mode && (g_cosim_no_offload || thread_domain[tid].load() != DOMAIN_DEVICE)) return;
    uint32_t cid = (cids[tid] < zinfo->numCores) ? cids[tid] : ~0u;
    const char* how = (cid != ~0u) ? "running core" : nullptr;
    if (cid == ~0u && zinfo->sched) { cid = zinfo->sched->scheduledCid(procIdx, tid); if (cid != ~0u) how = "scheduler"; }
    if (PEMemoryInterface* mi = mpiHomeMi(cid)) mi->claimStack(slot, how);
}

/* Caller holds g_stackMu. A stack glibc reuses for a new thread is re-armed. */
static int32_t stackRangeAdd(uint64_t lo, uint64_t hi, uint64_t sp, const char* what) {
    uint32_t n = zinfo->stackRanges, slot = n;
    const uint64_t top = strcmp(what, "thread") == 0 ? sp : 0;   // (1.13.2): zsim.h stackTop
    for (uint32_t i = 0; i < n; i++) {
        if (zinfo->stackLo[i] == lo && zinfo->stackHi[i] == hi) {
            zinfo->stackSp[i] = sp;
            zinfo->stackTop[i] = top;
            __sync_synchronize();
            zinfo->stackOwner[i] = 0;
            return (int32_t)i;
        }
        if (slot == n && zinfo->stackLo[i] == 0 && zinfo->stackHi[i] == 0) slot = i;
    }
    if (slot == n && n >= GlobSimInfo::kMaxStackRanges)
        panic("[stack] more than %u guest thread stacks registered", GlobSimInfo::kMaxStackRanges);
    zinfo->stackSp[slot] = sp;
    zinfo->stackTop[slot] = top;
    zinfo->stackOwner[slot] = 0;
    zinfo->stackHi[slot] = hi;
    zinfo->stackLo[slot] = lo;
    if (lo < zinfo->stackMin) zinfo->stackMin = lo;
    if (hi > zinfo->stackMax) zinfo->stackMax = hi;
    __sync_synchronize();
    if (slot == n) zinfo->stackRanges = n + 1;
    info("[stack] %s stack [0x%lx, 0x%lx) registered: its pages map into the PE that runs on it (1.12.17)",
         what, (unsigned long)lo, (unsigned long)hi);
    return (int32_t)slot;
}

static int32_t stackOnClone(uint64_t sp, uint32_t tid) {
    int32_t slot = -1;
    {
        std::lock_guard<std::mutex> g(g_stackMu);
        for (uint32_t i = 0; i < kStackMaps && slot < 0; i++)
            if (g_stackMapHi[i] && sp > g_stackMapLo[i] && sp <= g_stackMapHi[i])
                slot = stackRangeAdd(g_stackMapLo[i], g_stackMapHi[i], sp, "thread");
        for (uint32_t i = 0; i < zinfo->stackRanges && slot < 0; i++)
            if (sp > zinfo->stackLo[i] && sp <= zinfo->stackHi[i])
                slot = stackRangeAdd(zinfo->stackLo[i], zinfo->stackHi[i], sp, "thread");
        if (slot >= 0 && tid < MAX_THREADS) {
            const uint32_t s1 = (uint32_t)slot + 1;
            for (uint32_t t = 0; t < MAX_THREADS; t++) {
                uint32_t exp = s1;
                g_threadStackSlot[t].compare_exchange_strong(exp, 0, std::memory_order_acq_rel);
            }
            g_threadStackSlot[tid].store(s1, std::memory_order_release);
        }
    }
    if (slot < 0) {
        info("[stack] WARNING: clone onto stack pointer 0x%lx outside any MAP_STACK mapping: "
             "that thread's stack keeps the global address map", (unsigned long)sp);
        return -1;
    }
    stackClaimForThread(tid, (uint32_t)slot);
    return slot;
}

static void stackOnUnmap(uint64_t addr, uint64_t len) {
    std::lock_guard<std::mutex> g(g_stackMu);
    const uint64_t end = addr + len;
    for (uint32_t i = 0; i < kStackMaps; i++)
        if (g_stackMapHi[i] && g_stackMapLo[i] < end && addr < g_stackMapHi[i])
            g_stackMapLo[i] = g_stackMapHi[i] = 0;
    for (uint32_t i = 0; i < zinfo->stackRanges; i++)
        if (zinfo->stackHi[i] && zinfo->stackLo[i] < end && addr < zinfo->stackHi[i]) {
            zinfo->stackOwner[i] = 0;
            zinfo->stackLo[i] = zinfo->stackHi[i] = 0;
            const uint32_t s1 = i + 1;
            for (uint32_t t = 0; t < MAX_THREADS; t++) {
                uint32_t exp = s1;
                g_threadStackSlot[t].compare_exchange_strong(exp, 0, std::memory_order_acq_rel);
            }
        }
}

/* 1.12.18: register the main stack, then the PE running the thread claims
 * the stack under its stack pointer (spmOwnStack). */
/* ---- (1.12.281): workload.mpi_image_data per_rank: the program's own data (GlobSimInfo::imgLo) ----
 * Read once, at the first roi_begin, when the run asks for per_rank and runs more than one thread-MPI rank: every ELF
 * object mapped from a file (its offset-0 mapping in /proc/self/maps gives the load address; guest and host share the
 * address space, guest_base 0) contributes its PT_LOAD segments, file-backed part and bss alike. Objects of the
 * simulator itself are listed too; the guest never touches them. */
static bool g_imgLoaded = false;
static void imageElfLoads(const char* path, uint64_t mapLo, std::vector<std::pair<uint64_t, uint64_t>>& out) {
    FILE* f = fopen(path, "rb");
    if (!f) return;
    Elf64_Ehdr eh;
    if (fread(&eh, 1, sizeof eh, f) != sizeof eh || memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum == 0 ||
        fseek(f, (long)eh.e_phoff, SEEK_SET) != 0) { fclose(f); return; }
    std::vector<Elf64_Phdr> ph(eh.e_phnum);
    const bool ok = fread(ph.data(), sizeof(Elf64_Phdr), ph.size(), f) == ph.size();
    fclose(f);
    if (!ok) return;
    uint64_t minv = ~0ull;
    for (auto& p : ph) if (p.p_type == PT_LOAD) minv = std::min<uint64_t>(minv, p.p_vaddr & ~0xfffull);
    if (minv == ~0ull) return;
    const uint64_t bias = (eh.e_type == ET_DYN) ? mapLo - minv : 0;
    for (auto& p : ph)
        if (p.p_type == PT_LOAD && p.p_memsz > 0) out.push_back({bias + p.p_vaddr, bias + p.p_vaddr + p.p_memsz});
}
static void imageRangesLoad() {
    if (!zinfo || !zinfo->hierarchy.mpiImageDataPerRank || g_imgLoaded) return;
    const char* n = getenv("PIMID_MPI_RANKS");
    if (!n || atoi(n) < 2) return;
    g_imgLoaded = true;
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) { info("[mpi] WARNING: /proc/self/maps unreadable: workload.mpi_image_data per_rank has no image ranges [(1.12.281)]"); return; }
    std::vector<std::pair<uint64_t, uint64_t>> r;
    char line[1024];
    uint32_t objs = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo = 0, hi = 0, off = 0; char perm[8] = {0}; int pos = 0;
        if (sscanf(line, "%lx-%lx %7s %lx %*s %*s%n", &lo, &hi, perm, &off, &pos) < 4 || off != 0) continue;
        const char* p = line + pos; while (*p == ' ' || *p == '\t') p++;
        std::string path(p); while (!path.empty() && (path.back() == '\n' || path.back() == ' ')) path.pop_back();
        if (path.empty() || path[0] != '/') continue;
        const size_t before = r.size();
        imageElfLoads(path.c_str(), lo, r);
        if (r.size() > before) objs++;
    }
    fclose(f);
    std::sort(r.begin(), r.end());
    std::vector<std::pair<uint64_t, uint64_t>> m;
    for (auto& x : r) {
        if (!m.empty() && x.first <= m.back().second) m.back().second = std::max(m.back().second, x.second);
        else m.push_back(x);
    }
    if (m.size() > GlobSimInfo::kMaxImageRanges)
        panic("[mpi] workload.mpi_image_data per_rank: %zu image ranges, more than %u", m.size(), GlobSimInfo::kMaxImageRanges);
    for (size_t i = 0; i < m.size(); i++) { zinfo->imgLo[i] = m[i].first; zinfo->imgHi[i] = m[i].second; }
    if (!m.empty()) { zinfo->imgMin = m.front().first; zinfo->imgMax = m.back().second; }
    __sync_synchronize();
    zinfo->imgRanges = (uint32_t)m.size();
    info("[mpi] workload.mpi_image_data per_rank: %u mapped ELF object(s), %zu image range(s): a rank's accesses to them are "
         "placed in its own element's memory [(1.12.281)]", objs, m.size());
}
/* Caller holds g_stackMu: the argument area, once the main stack is registered at the main thread's roi_begin */
static void imageArgArea(uint64_t lo, uint64_t hi, uint64_t sp) {
    if (!g_imgLoaded || !zinfo->imgRanges || zinfo->imgArgLo) return;
    for (uint32_t i = 0; i < zinfo->stackRanges; i++)
        if (zinfo->stackLo[i] == lo && zinfo->stackHi[i] == hi) {
            zinfo->imgArgStack = (int32_t)i;
            zinfo->imgArgHi = hi;
            __sync_synchronize();
            zinfo->imgArgLo = sp;
            info("[mpi] workload.mpi_image_data per_rank: argument area [0x%lx, 0x%lx) (argv, envp, auxv, start-up frames) "
                 "placed in each rank's own element's memory but the main thread's [(1.12.281)]", (unsigned long)sp, (unsigned long)hi);
            return;
        }
}

static void stackAtRoiBegin(uint32_t tid) {
    imageRangesLoad();   // (1.12.281)
    const int32_t slot = stackAtRoiBeginReg(tid);
    if (slot >= 0) stackClaimForThread(tid, (uint32_t)slot);   // (1.14)
    uint64_t sp = 0;
    if (zinfo && tid < MAX_THREADS && cores[tid] &&
        readGuestReg(rsp_handle.load(std::memory_order_acquire), &sp) && sp) {
        /* (1.13.2) a co-simulation's opener (a serial kernel's thread, an OpenMP master) reaches roi_begin on its host
         * core and moves to its PE after it (cosimRoiBeginOffload), so the host core's spmOwnStack claimed nothing and
         * the PE never claimed a stack whose frames lie above this pointer: with pim.pe.stack auto or spm its accesses
         * went to DRAM, as with stack: dram. The PE claims it when the thread binds to it (setCid). A thread-MPI rank is
         * on its PE already (it moved at the kernel-entry barrier). */
        if (g_cosim_mode && !g_cosim_no_offload && thread_domain[tid].load() != DOMAIN_DEVICE) g_stackClaimSp[tid] = sp;
        else cores[tid]->spmOwnStack(sp);
    }
}

/* The main thread's stack: the mapping that holds its stack pointer. */
static int32_t stackAtRoiBeginReg(uint32_t tid) {
    uint64_t sp = 0;
    if (!zinfo) return -1;
    if (!readGuestReg(rsp_handle.load(std::memory_order_acquire), &sp) || sp == 0) {
        info("[stack] WARNING: stack pointer unreadable at roi_begin: the main stack keeps the global address map");
        return -1;
    }
    std::lock_guard<std::mutex> g(g_stackMu);
    for (uint32_t i = 0; i < zinfo->stackRanges; i++)
        if (sp > zinfo->stackLo[i] && sp <= zinfo->stackHi[i]) return -1;   /* a registered thread stack */
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) { info("[stack] WARNING: /proc/self/maps unreadable: the main stack keeps the global address map"); return -1; }
    char line[512];
    int32_t slot = -1;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo = 0, hi = 0;
        if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 && sp >= lo && sp < hi) {
            slot = stackRangeAdd(lo, hi, sp, "main");
            if (slot >= 0 && tid < MAX_THREADS) {
                const uint32_t s1 = (uint32_t)slot + 1;
                for (uint32_t t = 0; t < MAX_THREADS; t++) {
                    uint32_t exp = s1;
                    g_threadStackSlot[t].compare_exchange_strong(exp, 0, std::memory_order_acq_rel);
                }
                g_threadStackSlot[tid].store(s1, std::memory_order_release);
            }
            imageArgArea(lo, hi, sp);   // (1.12.281)
            break;
        }
    }
    fclose(f);
    if (slot < 0)
        info("[stack] WARNING: stack pointer 0x%lx at roi_begin is in no mapping: the main stack keeps the global address map",
             (unsigned long)sp);
    return slot;
}

static uint32_t g_detFutexOp[MAX_VCPU_SLOTS];   // (1.12.123): the futex op and nr_wake at entry
static uint64_t g_detFutexNr[MAX_VCPU_SLOTS];
/* (1.12.157): THE GUEST'S FILE STATUS CARRIES NO HOST FILE STATE.
 * stat, fstat, lstat, newfstatat and statx answered with the host file's device, inode, times,
 * block size and block count: the dynamic linker stats every library it opens, glibc's stdio
 * stats a stream at its first use, and the buffers stay in stack lines the measured DQ data
 * statistics read later, so the data-pattern counters followed the host (access times change
 * between two runs; device, inode and change times differ between two copies of a tree). When
 * such a call succeeds, its answer is rewritten in the guest's buffer: device 1 (statx: 0:1),
 * inode = the order in which the guest first saw that host file (1, 2, ...; so two names of one
 * file still compare equal and two files still differ), every time 0, blocks = size / 512 rounded
 * up, statx mount id 0; (1.12.285): a directory's size 4096 and links 2, which follow its file system's history. Type,
 * permissions, links, owner, device number, size and the block size
 * (glibc sizes a stream's buffer by it) stay the host's, except that a status of descriptor 0, 1 or 2 (fstat, or an empty path with
 * AT_EMPTY_PATH) reports size 0: the guest's standard streams are the launcher's log files,
 * whose length follows the log. */
static bool readGuestString(uint64_t addr, std::string* out);   // below
static uint64_t g_statWant[MAX_VCPU_SLOTS];   // the guest buffer of the stat call in flight (0: none)
static int g_statFd[MAX_VCPU_SLOTS];          // its descriptor when it names one (else -1)
static std::mutex g_statMu;
static std::map<std::pair<uint64_t, uint64_t>, uint64_t> g_statIno;
static uint64_t statGuestIno(uint64_t dev, uint64_t ino) {
    std::lock_guard<std::mutex> g(g_statMu);
    auto it = g_statIno.find({dev, ino});
    if (it != g_statIno.end()) return it->second;
    const uint64_t n = g_statIno.size() + 1;
    g_statIno[{dev, ino}] = n;
    return n;
}
/* (1.14.14) rv64's target struct stat (asm-generic LP64, glibc 2.39): the
 * x86_64 guest's layout is the host's and is read directly. (1.14.15) the
 * aarch64 guest uses the same asm-generic LP64 layout (its
 * bits/struct_stat.h), so the same struct is read. */
struct Rv64Stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    int64_t  st_atim[2];
    int64_t  st_mtim[2];
    int64_t  st_ctim[2];
    int32_t  __reserved[2];
};
static_assert(sizeof(Rv64Stat) == 128, "rv64 struct stat must stay 128 bytes");

static void statCallEnter(unsigned int vcpu, int64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    if (vcpu >= MAX_VCPUS) return;
    g_statWant[vcpu] = 0; g_statFd[vcpu] = -1;
    const peisa::SysKind k = gsysKind(num);
    if (k == peisa::SYSC_STAT || k == peisa::SYSC_LSTAT) g_statWant[vcpu] = a2;
    else if (k == peisa::SYSC_FSTAT) { g_statWant[vcpu] = a2; g_statFd[vcpu] = (int)a1; }
    else if (k == peisa::SYSC_NEWFSTATAT || k == peisa::SYSC_STATX) {
        g_statWant[vcpu] = (k == peisa::SYSC_NEWFSTATAT) ? a3 : a5;
        const uint64_t flags = (k == peisa::SYSC_NEWFSTATAT) ? a4 : a3;
        std::string path;
        if ((flags & AT_EMPTY_PATH) && (!a2 || (readGuestString(a2, &path) && path.empty()))) g_statFd[vcpu] = (int)a1;
    }
    if (g_statWant[vcpu]) g_statWant[vcpu] |= (k == peisa::SYSC_STATX) ? (1ull << 63) : 0;
}
static void statCallReturn(unsigned int vcpu, int64_t ret) {
    if (vcpu >= MAX_VCPUS || !g_statWant[vcpu]) return;
    const bool sx = (g_statWant[vcpu] >> 63) & 1;
    const uint64_t buf = g_statWant[vcpu] & ~(1ull << 63);
    const int fd = g_statFd[vcpu];
    g_statWant[vcpu] = 0;
    if (ret != 0) return;
    const bool stream = fd >= 0 && fd <= 2;
    const size_t len = sx ? sizeof(struct statx)
                          : (peIsX86() ? sizeof(struct stat) : sizeof(Rv64Stat));
    GByteArray* b = g_byte_array_new();
    if (qemu_plugin_read_memory_vaddr(buf, b, len) && b->len == len) {
        if (sx) {
            struct statx x; memcpy(&x, b->data, sizeof(x));
            const uint64_t ino = statGuestIno(((uint64_t)x.stx_dev_major << 32) | x.stx_dev_minor, x.stx_ino);
            x.stx_dev_major = 0; x.stx_dev_minor = 1; x.stx_ino = ino;
            if (stream) x.stx_size = 0;
            if (S_ISDIR(x.stx_mode)) { x.stx_size = 4096; x.stx_nlink = 2; }   // (1.12.285): a directory's size and links follow its file system's history
            x.stx_blocks = (x.stx_size + 511) / 512;
            memset(&x.stx_atime, 0, sizeof(x.stx_atime)); memset(&x.stx_btime, 0, sizeof(x.stx_btime));
            memset(&x.stx_ctime, 0, sizeof(x.stx_ctime)); memset(&x.stx_mtime, 0, sizeof(x.stx_mtime));
            x.stx_mnt_id = 0;
            memcpy(b->data, &x, sizeof(x));
        } else if (peIsX86()) {
            struct stat t; memcpy(&t, b->data, sizeof(t));
            const uint64_t ino = statGuestIno((uint64_t)t.st_dev, (uint64_t)t.st_ino);
            t.st_dev = 1; t.st_ino = (ino_t)ino;
            if (stream) t.st_size = 0;
            if (S_ISDIR(t.st_mode)) { t.st_size = 4096; t.st_nlink = 2; }   // (1.12.285): a directory's size and links follow its file system's history
            t.st_blocks = (t.st_size + 511) / 512;
            memset(&t.st_atim, 0, sizeof(t.st_atim)); memset(&t.st_mtim, 0, sizeof(t.st_mtim)); memset(&t.st_ctim, 0, sizeof(t.st_ctim));
            memcpy(b->data, &t, sizeof(t));
        } else {
            /* (1.14.14) rv64, (1.14.15) aarch64: the same fixed identity
             * fields in the guest's target struct stat layout (asm-generic
             * LP64). */
            Rv64Stat t; memcpy(&t, b->data, sizeof(t));
            const uint64_t ino = statGuestIno(t.st_dev, t.st_ino);
            t.st_dev = 1; t.st_ino = ino;
            if (stream) t.st_size = 0;
            if (S_ISDIR(t.st_mode)) { t.st_size = 4096; t.st_nlink = 2; }
            t.st_blocks = (t.st_size + 511) / 512;
            memset(&t.st_atim, 0, sizeof(t.st_atim)); memset(&t.st_mtim, 0, sizeof(t.st_mtim)); memset(&t.st_ctim, 0, sizeof(t.st_ctim));
            memcpy(b->data, &t, sizeof(t));
        }
        qemu_plugin_write_memory_vaddr(buf, b);
    }
    g_byte_array_free(b, TRUE);
}

static void guestDeadlineRestore(unsigned int vcpu);   // (1.12.275): with the guest clock, below
static void guestTimerCreated(unsigned int vcpu, peisa::SysKind sk, int64_t ret);   // (1.12.280): with the guest clock, below
static void syscall_ret_cb(unsigned int vcpu_index, int64_t num, int64_t ret, void* userdata) {
    guestDeadlineRestore(vcpu_index);   // (1.12.275): a deadline moved onto the host's clock for the call is the guest's again
    const peisa::SysKind sk = gsysKind(num);
    if (vcpu_index < MAX_VCPUS && (sk == peisa::SYSC_TIMERFD_CREATE || sk == peisa::SYSC_TIMER_CREATE))   // (1.12.280): the new timer's clock
        guestTimerCreated(vcpu_index, sk, ret);
    statCallReturn(vcpu_index, ret);   // (1.12.157): fixed host-identity fields of a file status
    if (vcpu_index < MAX_VCPUS && vcpuToTid[vcpu_index] < MAX_THREADS)   // (1.12.188): the call has returned (see g_cutInWait)
        g_cutInWait[vcpuToTid[vcpu_index]].store(0, std::memory_order_release);
    if (g_detOrder && vcpu_index < MAX_VCPUS) {   // (1.12.123): a futex wait that returned is no longer watched
        const uint32_t t = vcpuToTid[vcpu_index];
        if (t < MAX_THREADS && g_detSleepWatch[t].exchange(0)) g_detSleepers.fetch_sub(1);
    }
    if (g_detOrder && detActive() && vcpu_index < MAX_VCPUS && !vcpu_is_internal[vcpu_index]) {
        /* (1.12.123) fixed thread order: a turn may not end before the threads it
         * woke (FUTEX_WAKE's count) or created (clone) have joined; a woken
         * waiter's or a new thread's next join settles one of them */
        if (sk == peisa::SYSC_CLONE && ret > 0) g_detPending.fetch_add(1);
        if (sk == peisa::SYSC_FUTEX) {
            const uint32_t c = g_detFutexOp[vcpu_index];
            if ((c == 1 || c == 10 || c == 5) && ret > 0) g_detPending.fetch_add(ret);
            else if ((c == 3 || c == 4) && ret > 0) g_detPending.fetch_add((int64_t)std::min<uint64_t>((uint64_t)ret, g_detFutexNr[vcpu_index]));
            else if ((c == 0 || c == 9 || c == 11) && ret == 0) {
                const uint32_t t = vcpuToTid[vcpu_index];
                if (t < MAX_THREADS) g_detCredit[t].store(1);
            }
        }
    }
    if (sk == peisa::SYSC_CLONE && ret <= 0 && vcpu_index < MAX_VCPUS) g_cloneStackPending[vcpu_index] = 0;
    if (sk == peisa::SYSC_CLONE && ret > 0 && vcpu_index < MAX_VCPUS && !vcpu_is_internal[vcpu_index]) {   // (1.12.76): hand the domain to the child
        const uint64_t sp = g_cloneStackPending[vcpu_index];   // (1.14)
        g_cloneStackPending[vcpu_index] = 0;
        int hostTid = 0;
        int32_t lateTid = -1;
        {
            /* (1.12.124): clone returns the guest's ID of the child; the child looks
             * itself up by its host ID. (1.12.157): QEMU's -tid-base gives IDs in order of
             * first sight (patch 0003), translated back by QEMU's own pid_g2h, which the
             * patch exports to plugins; without it (a QEMU launched without -tid-base,
             * or the patch's first version) the guest's ID is the host's plus the base,
             * and host IDs stay below 4194304. */
            typedef int64_t (*PidG2h)(int64_t);
            static const PidG2h g2h = (PidG2h)dlsym(RTLD_DEFAULT, "pid_g2h");
            static const int64_t kGuestTidBase = 10000000;
            hostTid = (int)(g2h ? g2h(ret) : (ret > kGuestTidBase ? ret - kGuestTidBase : ret));
            std::lock_guard<std::mutex> g(g_cloneMu);
            auto st = g_cloneStack.find(hostTid);
            if (st != g_cloneStack.end() && st->second.tid >= 0 && st->second.sp == 0) {
                lateTid = st->second.tid;
                g_cloneStack.erase(st);
            } else {
                g_cloneDom[hostTid] = g_cloneDomPending[vcpu_index];
                if (sp) g_cloneStack[hostTid] = CloneStackRec{sp, -1, -1};
            }
            if (g_cloneClearPending[vcpu_index]) g_clearTidByHost[hostTid] = g_cloneClearPending[vcpu_index];   // (1.12.172)
        }
        /* (1.12.123) fixed thread order: the new thread joins before its creator goes
         * on, so new threads take their cores in the order they were created */
        if (g_detOrder && detActive()) detSettle();
        if (sp) {   // (1.14): child stack registered and owned before the creator's next block simulates __clone stores
            int32_t childTid = lateTid, slot = -1;
            bool timedOut = false;
            if (childTid >= 0) {
                slot = stackOnClone(sp, (uint32_t)childTid);
            } else {
                for (int spin = 0; spin < 200000; spin++) {
                    {
                        std::lock_guard<std::mutex> g(g_cloneMu);
                        auto st = g_cloneStack.find(hostTid);
                        if (st == g_cloneStack.end()) break;
                        if (st->second.tid >= 0 || pimidPostRoiFree()) {
                            childTid = st->second.tid;
                            slot = st->second.slot;
                            g_cloneStack.erase(st);
                            break;
                        }
                        if (spin == 199999) {
                            g_cloneStack.erase(st);
                            timedOut = true;
                        }
                    }
                    if (timedOut) break;
                    usleep(10);
                }
            }
            if (timedOut) {
                info("[stack] WARNING: child thread (guest tid %ld, host tid %d, sp 0x%lx) did not register its stack "
                     "within 2 s: its stack keeps the global address map", (long)ret, hostTid, (unsigned long)sp);
            }
            if (slot >= 0 && childTid >= 0) stackFinishClone((uint32_t)childTid, (uint32_t)slot);
        }
    }
    if (gsys(num, peisa::SYSC_FUTEX) && vcpu_index < MAX_VCPUS && !vcpu_is_internal[vcpu_index]) {   // 1.12.18 (sync to waker)
        const uint32_t t = vcpuToTid[vcpu_index];
        if (t < MAX_THREADS) wakeSyncOnFutexReturn(t, ret);
        return;
    }
    if (vcpu_index >= MAX_VCPUS || !gsys(num, peisa::SYSC_MMAP)) return;
    const uint64_t len = g_stackMapLen[vcpu_index];
    if (!len) return;
    g_stackMapLen[vcpu_index] = 0;
    if (ret < 0 && ret > -4096) return;   /* the mmap failed */
    std::lock_guard<std::mutex> g(g_stackMu);
    g_stackMapLo[g_stackMapNext] = (uint64_t)ret;
    g_stackMapHi[g_stackMapNext] = (uint64_t)ret + len;
    g_stackMapNext = (g_stackMapNext + 1) % kStackMaps;
}

/**
 * vCPU init callback -- assigns tid but defers SimThreadStart until first
 * execution callback, so we know the thread's domain (HOST vs DEVICE).
 */
static void vcpu_init_cb(unsigned int vcpu_index, void *userdata) {
    t_pimidVcpu = true;   // (1.12.137): this thread runs a vCPU (pimidPluginGuestRead)
    t_sysVcpu = (int)vcpu_index;
    /* vCPUs created during SimInit are ZSim-internal (watchdog, contention sim).
     * They must not participate in the phase barrier. */
    if (!sim_initialized && vcpu_index > 0) {
        if (vcpu_index < MAX_VCPUS) {
            vcpu_is_internal[vcpu_index] = true;
        }
        return;  // don't assign TID
    }

    uint32_t tid = getOrAssignTid(vcpu_index);
    if (tid < MAX_THREADS) {
        thread_initialized[tid] = false;
        /* Inherit DEVICE domain if spawned inside an active offload region,
         * so device-worker threads map to device PEs, not host cores. */
        int dom = g_in_device_region.load() ? DOMAIN_DEVICE : DOMAIN_HOST;
        uint64_t cloneSp = 0;   // (1.14)
        bool haveCloneSp = false;
        bool domTimedOut = false;
        int me = 0;
        if (vcpu_index > 0 && !g_sysMode) {   // (1.12.76): the domain its parent read at the clone (the parent records it as the clone returns); system mode: a guest CPU has no parent
            me = (int)syscall(SYS_gettid);
            bool found = false;
            for (int spin = 0; spin < 200000 && !found; spin++) {   // at most ~2 s
                {
                    std::lock_guard<std::mutex> g(g_cloneMu);
                    auto it = g_cloneDom.find(me);
                    if (it != g_cloneDom.end()) {
                        dom = it->second;
                        g_cloneDom.erase(it);
                        auto st = g_cloneStack.find(me);
                        if (st != g_cloneStack.end()) { cloneSp = st->second.sp; haveCloneSp = true; }
                        found = true;
                    }
                }
                if (!found) usleep(10);
            }
            if (!found) {
                domTimedOut = true;
                warn("[ZSim] thread %d: no clone record from its parent; its domain is read now", tid);
            }
        }
        if (g_sysMode && vcpu_index < MAX_VCPUS && g_sysPeIndexFn) {   // system mode: a PE CPU of the PE device
            const int pe = g_sysPeIndexFn(vcpu_index);
            if (pe >= 0 && pe < MAX_VCPUS) {
                if (device_core_list.empty())
                    panic("[pe] the PE device's CPU %u (vCPU %u) has no device core to run on: the configuration has no "
                          "device cores", (unsigned)pe, vcpu_index);
                g_sysPeOfVcpu[vcpu_index] = pe + 1;
                g_sysPeVcpu[pe] = vcpu_index;
                g_sysPeHome[pe] = (int)device_core_list[(uint32_t)pe % (uint32_t)device_core_list.size()];
                int n = g_sysPeN.load();
                while (pe + 1 > n && !g_sysPeN.compare_exchange_weak(n, pe + 1)) {}
                dom = DOMAIN_DEVICE;
            }
        }
        thread_domain[tid].store(dom);
        if (domTimedOut && me > 0) {
            std::lock_guard<std::mutex> g(g_cloneMu);
            auto it = g_cloneDom.find(me);
            if (it != g_cloneDom.end()) {
                dom = it->second;
                g_cloneDom.erase(it);
                thread_domain[tid].store(dom);
                auto st = g_cloneStack.find(me);
                if (st != g_cloneStack.end()) { cloneSp = st->second.sp; haveCloneSp = true; }
            } else {
                g_cloneStack[me] = CloneStackRec{0, (int32_t)tid, -1};
            }
        }
        if (haveCloneSp) {   // (1.14): register and claim on the child's vCPU once its tid and domain are set
            const int32_t slot = stackOnClone(cloneSp, tid);
            std::lock_guard<std::mutex> g(g_cloneMu);
            auto st = g_cloneStack.find(me);
            if (st != g_cloneStack.end()) { st->second.tid = (int32_t)tid; st->second.slot = slot; }
        }
        if (g_sysDet) g_sysOut[tid].store(1);   // system mode: off its core until its first join (credited by its wake or the hand-over)
        else if (g_detOrder && vcpu_index > 0 && !(g_sysMode && vcpu_index < MAX_VCPUS && g_sysPeOfVcpu[vcpu_index]))
            g_detCredit[tid].store(1);   // (1.12.123): a new thread's first join; a PE CPU joins when a launch starts it
    }
}

/**
 * vCPU exit callback -- thread finish.
 */
static void vcpu_exit_cb(unsigned int vcpu_index, void *userdata) {
    if (vcpu_index < MAX_VCPUS && vcpu_is_internal[vcpu_index]) return;
    if (vcpu_index < MAX_VCPUS) {
        uint32_t tid = vcpuToTid[vcpu_index];
        if (tid != UNINITIALIZED_CID && tid < MAX_THREADS) {
            g_threadStackSlot[tid].store(0, std::memory_order_release);   // (1.14)
            if (!thread_initialized[tid]) return;  // never started
            if (pimidPostRoiFree()) return;   // (1.12.121): after the ROI a thread ends unsimulated (see syscall_cb)
            /* Leave scheduler if still scheduled */
            uint32_t cid = cids[tid];
            if (g_detOrder && cid != INVALID_CID && cid != UNINITIALIZED_CID && !g_simThreadFinished[tid]) {
                /* (1.12.172): leave and finish at once, in the thread's turn (Scheduler::leaveAndFinish) */
                g_simThreadFinished[tid] = true;
                if (g_mpi_thread_mode || g_spCut) g_coreRoiState[cid].store(2, std::memory_order_release);
                zinfo->sched->leaveAndFinish(procIdx, tid, cid);
                cids[tid] = UNINITIALIZED_CID;
                return;
            }
            if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
                zinfo->sched->leave(procIdx, tid, cid);
            }
            SimThreadFini(tid);
        }
    }
}

/**
 * Syscall callback -- scheduler leave/join around blocking syscalls.
 * For thread-creating syscalls (clone/fork), we don't need special
 * handling since QEMU fires vcpu_init for new threads.
 */
/* (1.12.107): THE GUEST SEES THE SIMULATED MACHINE'S PROCESSORS, NOT THE HOST'S.
 * Under qemu-user the guest's processor queries reach the host: its OpenMP
 * runtime (libgomp) and glibc read /sys/devices/system/cpu/possible and
 * online and call sched_getaffinity, and with OMP_PLACES=cores libgomp reads
 * every listed processor's topology files. The host's processor count (88 to
 * 256 on one cluster) therefore sized the runtime's allocations and its
 * startup loops, and a single-core host baseline's results followed the
 * machine it ran on (DDR3 gemv_omp, 1 OOO core: 198950 / 199024 / 198985
 * cycles on three node types). The guest now sees the simulated machine:
 * processors 0..N-1, N = this run's simulated cores (zinfo->numCores):
 *  - sched_getaffinity returns that set (the kernel's rules for the buffer
 *    size: EINVAL when it cannot hold N bits or is not a multiple of 8 bytes);
 *  - sched_setaffinity accepts a set holding one of them and changes nothing
 *    on the host (a guest thread's core is the simulator's: see the fixed home
 *    core of (1.12.76));
 *  - an open of /sys/devices/system/cpu/{possible,online,present,offline},
 *    cpuK/online and cpuK/topology/... (K < N) reads that machine's values
 *    (one thread per core, one package); any other path under
 *    /sys/devices/system/cpu/ is ENOENT, so no host value reaches the guest.
 * Only these queries change; the guest's instructions are still timed by the
 * same models. */
static uint32_t g_guestCpus = 0;   // N, set once in qemu_plugin_install after SimInit
static std::string guestCpuList(uint32_t n) { return n <= 1 ? std::string("0\n") : "0-" + std::to_string(n - 1) + "\n"; }
static bool guestCpuFile(const std::string& path, std::string* content) {
    static const std::string base = "/sys/devices/system/cpu/";
    if (path.compare(0, base.size(), base) != 0) return false;
    const uint32_t n = g_guestCpus;
    std::string r = path.substr(base.size());
    while (!r.empty() && r.back() == '/') r.pop_back();
    if (r == "possible" || r == "online" || r == "present") { *content = guestCpuList(n); return true; }
    if (r == "offline") { *content = "\n"; return true; }
    if (r.compare(0, 3, "cpu") == 0) {
        size_t i = 3; uint64_t k = 0;
        while (i < r.size() && r[i] >= '0' && r[i] <= '9' && i < 13) k = k * 10 + (uint64_t)(r[i++] - '0');
        if (i > 3 && k < n) {
            const std::string f = r.substr(i);
            const std::string ks = std::to_string(k) + "\n";
            if (f == "/online") { *content = "1\n"; return true; }
            if (f == "/topology/thread_siblings_list" || f == "/topology/core_cpus_list") { *content = ks; return true; }
            if (f == "/topology/core_id") { *content = ks; return true; }
            if (f == "/topology/core_siblings_list" || f == "/topology/package_cpus_list" ||
                f == "/topology/die_cpus_list" || f == "/topology/cluster_cpus_list") { *content = guestCpuList(n); return true; }
            if (f == "/topology/physical_package_id" || f == "/topology/die_id" || f == "/topology/cluster_id") { *content = "0\n"; return true; }
        }
    }
    content->clear();
    return true;   // under the processor directory but not one of the above: ENOENT
}
static bool readGuestString(uint64_t addr, std::string* out) {
    out->clear();
    if (!addr) return false;
    GByteArray* b = g_byte_array_new();
    bool ok = false;
    for (size_t i = 0; i < 4096; i++) {   /* byte by byte: an unmapped page ends the read, not the process */
        g_byte_array_set_size(b, 0);
        if (!qemu_plugin_read_memory_vaddr(addr + i, b, 1) || b->len != 1) break;
        const char c = (char)b->data[0];
        if (!c) { ok = true; break; }
        out->push_back(c);
    }
    g_byte_array_free(b, TRUE);
    return ok;
}
/* (1.12.157): THE GUEST NAMES PIMID'S MPI SHIM BY A FIXED PATH.
 * The launcher gave the guest LD_PRELOAD and LD_LIBRARY_PATH with the build directory's own path,
 * and the dynamic linker keeps those strings (the environment on the stack, each library's name in
 * its link map), memory the measured DQ data statistics read: two equal-length copies of a tree
 * gave different counts. The guest now opens the shim as /pimid-shim/libpimid_mpi.so and its MPI
 * library names as /pimid-shim/guest_mpi/...; this plugin opens them from the directory the
 * launcher names in PIMID_GUEST_SHIM_HOST_DIR (the host environment of QEMU, not the guest's). */
static const char kGuestShimPrefix[] = "/pimid-shim/";
static bool guestShimOpen(const std::string& path, uint64_t flags, uint64_t mode, int64_t* sysret) {
    static const char* const hostDir = getenv("PIMID_GUEST_SHIM_HOST_DIR");
    const size_t n = sizeof(kGuestShimPrefix) - 1;
    if (!hostDir || !*hostDir || path.compare(0, n, kGuestShimPrefix) != 0) return false;
    const std::string rest = path.substr(n);
    if (rest.empty() || rest.find("..") != std::string::npos) { *sysret = -ENOENT; return true; }
    const int fd = open((std::string(hostDir) + "/" + rest).c_str(), (int)flags, (mode_t)mode);
    *sysret = fd < 0 ? -errno : fd;
    return true;
}
/* (1.12.275): THE GUEST READS SIMULATED TIME.
 * QEMU passed the guest's clock calls (clock_gettime, gettimeofday, time) to the host, so a program read the host's
 * real time, a value that differs in every run and on every node. A program whose path follows those values ran
 * other instructions: CPython reads CLOCK_MONOTONIC about 400 times while it starts, and the instructions it ran
 * between two reads followed the values, so its ROI began from other cache, row-buffer and replay-controller state
 * and the same no-offload co-simulation gave another run time on every node and, on some nodes, from run to run
 * (0.04 % across nodes, 0.02 % run to run). The guest now reads a clock of the simulation, as it reads a fixed-step
 * time-stamp counter (QEMU patch 0004): a fixed epoch plus the calling thread's core clock (its raw cycles at its
 * own rate), never earlier than that thread's previous read. CLOCK_REALTIME (and gettimeofday, time) count from
 * 2026-01-01T00:00:00Z, CLOCK_TAI 37 s later, the monotonic and boot clocks from a fixed 1000 s, the CPU-time clocks
 * from 0; any other clock is the host's. A wait with an ABSOLUTE deadline on one of these clocks (FUTEX_WAIT_BITSET
 * and the PI waits, futex_waitv, clock_nanosleep with TIMER_ABSTIME) runs on the host's clock, so for the call its
 * deadline is moved to the same distance from the host's clock, and the guest's own value is put back when the call
 * returns ((1.12.284): only the waits that do not expire on simulated time, see below). Programs that do not read the clock
 * run as before. */
static const int64_t kGuestRealtimeEpochSec = 1767225600;   // 2026-01-01T00:00:00Z
static const int64_t kGuestTaiOffsetSec = 37;
static const int64_t kGuestMonoBaseSec = 1000;
static uint64_t g_guestClkLast[MAX_VCPU_SLOTS];                    // per vCPU thread: its latest simulated nanosecond
struct GuestDeadline { uint64_t addr = 0; uint8_t orig[16]; };
static GuestDeadline g_guestDl[MAX_VCPU_SLOTS];                    // a deadline moved for the running call, put back at its return
/* (1.12.280): the clock of each timerfd and POSIX timer the guest created (timerfd_create / timer_create), so an absolute
 * deadline armed on it (timerfd_settime TFD_TIMER_ABSTIME, timer_settime TIMER_ABSTIME) is moved like a wait's: the
 * value is the guest's simulated time, the timer runs on the host's clock. Before, sd-event (systemd's client
 * library, reached by a name-service lookup) armed its timeout at simulated ~1000 s on the host's monotonic clock,
 * long past, so it fired at once and raced the reply it guarded. */
static std::mutex g_tmrMu;
static std::unordered_map<int64_t, int32_t> g_tfdClk, g_ptmClk;   // fd -> clock, timer id -> clock
static int32_t g_tmrNewClk[MAX_VCPU_SLOTS];                            // the clock of the create call in flight
static uint64_t g_tmrNewIdAt[MAX_VCPU_SLOTS];                          // timer_create: where the guest's timer id is written
/* the calling thread's simulated time in ns: its core's raw clock at the core's own rate */
static uint64_t guestSimNs(unsigned int vcpu) {
    uint64_t ns = 0;
    const uint32_t tid = vcpu < MAX_VCPUS ? vcpuToTid[vcpu] : (uint32_t)MAX_THREADS;
    const uint32_t cid = tid < MAX_THREADS ? cids[tid] : (uint32_t)INVALID_CID;
    if (zinfo && cid < zinfo->numCores && zinfo->cores[cid]) {
        const uint32_t f = coreFreqMHzFor(tid);
        if (f) ns = (uint64_t)((unsigned __int128)zinfo->cores[cid]->pimidRawCycle() * 1000u / f);
    }
    if (vcpu < MAX_VCPUS) {
        if (ns < g_guestClkLast[vcpu]) ns = g_guestClkLast[vcpu];
        g_guestClkLast[vcpu] = ns;
    }
    return ns;
}
/* the base of a clock the guest reads simulated (ns); false: the host's clock */
static bool guestClockBase(int64_t clk, int64_t* baseNs) {
    switch (clk) {
        case CLOCK_REALTIME: case CLOCK_REALTIME_COARSE: *baseNs = kGuestRealtimeEpochSec * 1000000000ll; return true;
        case CLOCK_TAI: *baseNs = (kGuestRealtimeEpochSec + kGuestTaiOffsetSec) * 1000000000ll; return true;
        case CLOCK_MONOTONIC: case CLOCK_MONOTONIC_RAW: case CLOCK_MONOTONIC_COARSE: case CLOCK_BOOTTIME:
            *baseNs = kGuestMonoBaseSec * 1000000000ll; return true;
        case CLOCK_PROCESS_CPUTIME_ID: case CLOCK_THREAD_CPUTIME_ID: *baseNs = 0; return true;
        default: return false;
    }
}
static bool guestWrite64x2(uint64_t addr, int64_t a, int64_t b) {
    if (!addr) return false;
    int64_t v[2] = {a, b};
    GByteArray* g = g_byte_array_new();
    g_byte_array_append(g, (const guint8*)v, sizeof(v));
    const bool ok = qemu_plugin_write_memory_vaddr(addr, g);
    g_byte_array_free(g, TRUE);
    return ok;
}
/* an absolute deadline (struct timespec at ts) on guest clock clk: moved to the host's clock for this call */
static void guestDeadlineMove(unsigned int vcpu, uint64_t ts, int64_t clk) {
    int64_t base = 0;
    if (!ts || vcpu >= MAX_VCPUS || !guestClockBase(clk, &base)) return;
    GByteArray* g = g_byte_array_new();
    const bool ok = qemu_plugin_read_memory_vaddr(ts, g, 16) && g->len == 16;
    int64_t v[2] = {0, 0};
    if (ok) memcpy(v, g->data, 16);
    if (ok) memcpy(g_guestDl[vcpu].orig, g->data, 16);
    g_byte_array_free(g, TRUE);
    if (!ok || v[0] < 0 || v[1] < 0 || v[1] >= 1000000000ll) return;   // a malformed deadline: the host answers EINVAL
    struct timespec h;
    if (clock_gettime((clockid_t)clk, &h) != 0) return;
    const int64_t nowG = base + (int64_t)g_guestClkLast[vcpu];        // the thread's latest simulated read
    const int64_t dl = v[0] * 1000000000ll + v[1];
    const int64_t left = dl > nowG ? dl - nowG : 0;
    const int64_t hostDl = (int64_t)h.tv_sec * 1000000000ll + h.tv_nsec + left;
    if (guestWrite64x2(ts, hostDl / 1000000000ll, hostDl % 1000000000ll)) g_guestDl[vcpu].addr = ts;
}
/* (1.12.280) an absolute timer value (struct itimerspec at its) on clock clk: its it_value moved for this call; a zero
 * it_value disarms and is left as it is */
static void guestTimerMove(unsigned int vcpu, uint64_t its, int32_t clk) {
    if (!its || vcpu >= MAX_VCPUS) return;
    GByteArray* g = g_byte_array_new();
    const bool ok = qemu_plugin_read_memory_vaddr(its + 16, g, 16) && g->len == 16;
    int64_t v[2] = {0, 0};
    if (ok) memcpy(v, g->data, 16);
    g_byte_array_free(g, TRUE);
    if (!ok || (v[0] == 0 && v[1] == 0)) return;
    guestDeadlineMove(vcpu, its + 16, clk);
}
/* (1.12.280) a timerfd_create / timer_create returned: record the new timer's clock */
static void guestTimerCreated(unsigned int vcpu, peisa::SysKind sk, int64_t ret) {
    if (vcpu >= MAX_VCPUS || ret < 0) return;
    if (sk == peisa::SYSC_TIMERFD_CREATE) {
        std::lock_guard<std::mutex> lk(g_tmrMu);
        g_tfdClk[ret] = g_tmrNewClk[vcpu];
        return;
    }
    if (ret != 0 || !g_tmrNewIdAt[vcpu]) return;   // timer_create: 0, the id written to the guest's timer_t
    GByteArray* g = g_byte_array_new();
    const bool ok = qemu_plugin_read_memory_vaddr(g_tmrNewIdAt[vcpu], g, 4) && g->len == 4;
    int32_t id = 0;
    if (ok) memcpy(&id, g->data, 4);
    g_byte_array_free(g, TRUE);
    if (ok) { std::lock_guard<std::mutex> lk(g_tmrMu); g_ptmClk[id] = g_tmrNewClk[vcpu]; }
}
/* put back a deadline moved for the call that just returned */
static void guestDeadlineRestore(unsigned int vcpu) {
    if (vcpu >= MAX_VCPUS || !g_guestDl[vcpu].addr) return;
    GByteArray* g = g_byte_array_new();
    g_byte_array_append(g, g_guestDl[vcpu].orig, 16);
    qemu_plugin_write_memory_vaddr(g_guestDl[vcpu].addr, g);
    g_byte_array_free(g, TRUE);
    g_guestDl[vcpu].addr = 0;
}
/* the guest's clock calls; true: answered here (*sysret), false: the host runs the call (a deadline it carries moved) */
/* (1.12.284): A TIMED WAIT EXPIRES ON SIMULATED TIME.
 * The guest reads simulated time (1.12.275), but its timed waits ran on the host's clock: a relative timeout as it stood, an
 * absolute one moved to the same distance from the host's clock. A timed wait between two simulated threads could expire
 * before the simulated signal arrived, or not, by how fast the host ran; and a thread that slept rejoined at a phase of
 * the host's choosing. As zsim's own virtualization did (a sleep queue on the phase clock), the deadline is now kept in
 * phases: the thread's core clock at the call plus the timeout, on its core's phase axis. The thread leaves its core at
 * once (the call cannot be a "fake leave": the phase clock has to move) and the wait ends at the phase end that reaches the
 * deadline (twOnPhase, schedLock held): it is marked expired and its rejoin is counted like that of a woken thread, so the
 * next turn waits for it and it takes its place in that phase; its clock resumes at the deadline (twSyncApply). With
 * every thread out, the scheduler's watchdog moves
 * time to the earliest deadline. The call itself is served here (the syscall filter), by kind:
 *   sleep  nanosleep, clock_nanosleep, and poll or select on nothing: waits on a word of its own
 *   futex  FUTEX_WAIT, FUTEX_WAIT_BITSET: stays queued on the guest's word, without the guest's timeout. A wake finds it
 *          queued as it finds any waiter. An expiry wakes the word's waiters: the others see a spurious wake, which futex
 *          allows, and they count as woken
 *   fd     poll, ppoll, select, pselect6, epoll_wait, epoll_pwait, epoll_pwait2, semtimedop: the host's call, again and again
 *          with a short timeout, until an event or the expiry (a last call without a timeout takes what is ready then)
 * What stays on the host's clock: a call with a signal mask to apply for the wait (ppoll, pselect6, epoll_pwait with one),
 * rt_sigtimedwait, recvmmsg, io_getevents, mq_timed*, futex_waitv and the PI futex waits, and the timers (timerfd,
 * timer_settime). A wait in the message-passing transport's comm window keeps the core, as before, and a wait before a
 * thread has a core or after the ROI is the host's too. What a wait waits for can still follow the host: an event from a
 * host process, or an fd event from another simulated thread, ends the wait when the host delivers it. */
enum { TW_SLEEP = 1, TW_FUTEX = 2, TW_FD = 3 };
static const int64_t kTwFdPollNs = 1000000;     // an fd wait looks for its expiry every 1 ms of host time
static const int64_t kTwFutexBackstopS = 1;     // a queued futex wait comes up for air only as a backstop
struct TimedWait {
    uint8_t run = 0;     // armed by this thread's syscall_cb: its filter call serves the wait
    uint8_t armed = 0;   // under g_twMu: not ended yet
    uint8_t kind = 0;
    uint8_t sk = 0;      // the guest syscall kind (peisa::SysKind) that armed it
    int priv = 0;        // the futex's FUTEX_PRIVATE_FLAG
    int64_t num = 0;
    uint64_t a[6] = {0, 0, 0, 0, 0, 0};
    uint64_t wakePhase = 0, dNs = 0;
    uint32_t pl = 0, mhz = 0;
    uint8_t devAx = 0;   // (1.14.0): wakePhase on the device's exact boundaries (zsim.h, pimidDevPhaseCeil)
    uint64_t dlCyc = 0;  // the deadline on the thread's core clock (its clock at the call + the timeout)
    std::atomic<uint8_t> expired{0};
    std::atomic<uint32_t> word{1};
};
static TimedWait g_tw[MAX_THREADS];
static std::mutex g_twMu;   // a leaf: taken with schedLock held, never the other way
static std::atomic<uint32_t> g_twArmedN{0};
static uint32_t g_twTop = 0;
static bool g_twEnabled = false;
static void twExpireLocked(uint64_t phase, bool all) {
    struct Word { uint64_t a; int priv; int64_t n; };
    std::vector<Word> words;
    const bool count = !all && g_detOrder && detActive();
    for (uint32_t t = 0; t < g_twTop; t++) {
        TimedWait& w = g_tw[t];
        if (!w.armed || (!all && w.wakePhase > phase)) continue;
        w.armed = 0;
        g_twArmedN.fetch_sub(1);
        if (count && !g_detCredit[t].exchange(1)) g_detPending.fetch_add(1);
        w.expired.store(1);
        if (w.kind == TW_SLEEP) {
            w.word.store(0);
            syscall(SYS_futex, (void*)&w.word, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, nullptr, nullptr, 0);
        } else if (w.kind == TW_FUTEX) {
            bool found = false;
            for (auto& x : words) if (x.a == w.a[0] && x.priv == w.priv) { x.n++; found = true; }
            if (!found) words.push_back(Word{w.a[0], w.priv, 1});
        }
    }
    for (const auto& x : words) {   // guest_base 0: the guest's address is the host's
        const long n = syscall(SYS_futex, (void*)(uintptr_t)x.a, FUTEX_WAKE | x.priv, INT_MAX, nullptr, nullptr, 0);
        if (count && n > x.n) g_detPending.fetch_add(n - x.n);   // the other waiters, woken as by a FUTEX_WAKE
    }
}
static void twOnPhase(uint64_t phase) {
    if (g_twArmedN.load(std::memory_order_acquire) == 0) return;
    std::lock_guard<std::mutex> lk(g_twMu);
    twExpireLocked(phase, false);
}
static void twFreeAll() {   // no phase will come (the program runs to its exit after the ROI)
    if (g_twArmedN.load(std::memory_order_acquire) == 0) return;
    std::lock_guard<std::mutex> lk(g_twMu);
    twExpireLocked(0, true);
}
/* with every thread out no turn runs to settle the threads that went to sleep (detSettle): the watchdog does it here */
static void twSettleSleepers() {
    if (g_detSleepers.load() == 0) return;
    const uint32_t top = std::min<uint32_t>(g_detSleepTop.load(), MAX_THREADS);
    for (uint32_t t = 0; t < top; t++)
        if (g_detSleepWatch[t].load() && detAsleep(t) && g_detSleepWatch[t].exchange(0)) {
            g_detSleepers.fetch_sub(1);
            if (g_detCredit[t].exchange(0)) g_detPending.fetch_sub(1);
        }
}
static uint64_t twEarliestPhase() {
    if (g_twArmedN.load(std::memory_order_acquire) == 0) return 0;
    twSettleSleepers();
    std::lock_guard<std::mutex> lk(g_twMu);
    uint64_t e = 0;
    for (uint32_t t = 0; t < g_twTop; t++)
        if (g_tw[t].armed && (e == 0 || g_tw[t].wakePhase < e)) e = g_tw[t].wakePhase;
    return e;
}
static bool twRead64x2(uint64_t p, int64_t* x, int64_t* y) {
    GByteArray* g = g_byte_array_new();
    const bool ok = qemu_plugin_read_memory_vaddr(p, g, 16) && g->len == 16;
    if (ok) { memcpy(x, g->data, 8); memcpy(y, g->data + 8, 8); }
    g_byte_array_free(g, TRUE);
    return ok;
}
static bool twTimespecNs(uint64_t p, int64_t* ns) {   // a valid struct timespec at p; false: the host answers the call
    int64_t s = 0, n = 0;
    if (!p || !twRead64x2(p, &s, &n) || s < 0 || n < 0 || n >= 1000000000ll || s > (INT64_MAX / 1000000000ll - 1)) return false;
    *ns = s * 1000000000ll + n;
    return true;
}
/* syscall_cb, in the thread's turn, before it leaves its core: a timed wait with a timeout still to run is armed here */
static bool twArm(unsigned int vcpu, uint32_t tid, uint32_t cid, int64_t num, uint64_t a1, uint64_t a2, uint64_t a3,
                  uint64_t a4, uint64_t a5, uint64_t a6) {
    if (!g_twEnabled || tid >= MAX_THREADS || cid >= zinfo->numCores || !zinfo->cores[cid]) return false;
    int64_t d = 0;
    uint8_t kind = TW_FD;
    int priv = 0;
    const peisa::SysKind sk = gsysKind(num);
    switch (sk) {
        case peisa::SYSC_NANOSLEEP: kind = TW_SLEEP; if (!twTimespecNs(a1, &d)) return false; break;   // nanosleep(req, rem)
        case peisa::SYSC_CLOCK_NANOSLEEP: {                                                           // clock_nanosleep(clk, flags, req, rem)
            kind = TW_SLEEP;
            if (!twTimespecNs(a3, &d)) return false;
            if (a2 & TIMER_ABSTIME) {
                int64_t base = 0;
                if (!guestClockBase((int64_t)(int32_t)a1, &base)) return false;
                d -= base + (int64_t)guestSimNs(vcpu);
            }
            break;
        }
        case peisa::SYSC_POLL: d = (int64_t)(int32_t)a3 * 1000000ll; if (a2 == 0) kind = TW_SLEEP; break;   // poll(fds, n, ms)
        case peisa::SYSC_PPOLL: if (a4 || !twTimespecNs(a3, &d)) return false; if (a2 == 0) kind = TW_SLEEP; break;   // ppoll(fds, n, ts, sigmask, size)
        case peisa::SYSC_SELECT: {                                                                    // select(n, r, w, e, tv)
            int64_t s = 0, u = 0;
            if (!a5 || !twRead64x2(a5, &s, &u) || s < 0 || u < 0 || u >= 1000000) return false;
            d = s * 1000000000ll + u * 1000;
            if (!a2 && !a3 && !a4) kind = TW_SLEEP;
            break;
        }
        case peisa::SYSC_PSELECT6: {                                                                  // pselect6(n, r, w, e, ts, {sigmask, size})
            if (!twTimespecNs(a5, &d)) return false;
            if (a6) { int64_t m = 0, sz = 0; if (!twRead64x2(a6, &m, &sz) || m) return false; }
            if (!a2 && !a3 && !a4) kind = TW_SLEEP;
            break;
        }
        case peisa::SYSC_EPOLL_WAIT: d = (int64_t)(int32_t)a4 * 1000000ll; break;                     // epoll_wait(ep, ev, max, ms)
        case peisa::SYSC_EPOLL_PWAIT: if (a5) return false; d = (int64_t)(int32_t)a4 * 1000000ll; break;   // epoll_pwait(ep, ev, max, ms, sigmask, size)
        case peisa::SYSC_EPOLL_PWAIT2: if (a5 || !twTimespecNs(a4, &d)) return false; break;          // epoll_pwait2(ep, ev, max, ts, sigmask, size)
        case peisa::SYSC_SEMTIMEDOP: if (!twTimespecNs(a4, &d)) return false; break;                  // semtimedop(id, sops, n, ts)
        case peisa::SYSC_FUTEX: {                                                                     // futex(uaddr, op, val, timeout, uaddr2, bitset)
            const uint32_t c = (uint32_t)(a2 & 0x7f);
            if ((c != FUTEX_WAIT && c != FUTEX_WAIT_BITSET) || !a1 || !twTimespecNs(a4, &d)) return false;
            if (*(volatile uint32_t*)(uintptr_t)a1 != (uint32_t)a3) return false;   // EAGAIN at once (guest_base 0)
            if (c == FUTEX_WAIT_BITSET) {
                int64_t base = 0;
                if (!guestClockBase((a2 & FUTEX_CLOCK_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC, &base)) return false;
                d -= base + (int64_t)guestSimNs(vcpu);
            }
            kind = TW_FUTEX;
            priv = (int)(a2 & FUTEX_PRIVATE_FLAG);
            break;
        }
        default: return false;
    }
    if (d <= 0) return false;   // nothing to wait for (or to wait forever): as before
    Core* co = zinfo->cores[cid];
    const uint32_t mhz = coreFreqMHzFor(tid);
    const bool devAx = pimidClkScaled() && (co->wakeStampable() || co->pimidDevClock);   // (1.12.288): core.h
    const uint32_t pl = devAx ? pimidPlDev() : zinfo->phaseLength;
    if (!mhz || !pl) return false;
    const unsigned __int128 dc = ((unsigned __int128)d * mhz + 999) / 1000;
    const unsigned __int128 p = devAx ? pimidDevPhaseCeil((unsigned __int128)co->pimidRawCycle() + dc)   // (1.14.0): the exact boundaries
                                      : ((unsigned __int128)co->pimidRawCycle() + dc + pl - 1) / pl;
    TimedWait& w = g_tw[tid];
    w.kind = kind; w.sk = (uint8_t)sk; w.priv = priv; w.num = num;
    w.a[0] = a1; w.a[1] = a2; w.a[2] = a3; w.a[3] = a4; w.a[4] = a5; w.a[5] = a6;
    w.wakePhase = std::max<uint64_t>(zinfo->numPhases + 1, p > (unsigned __int128)UINT64_MAX ? UINT64_MAX : (uint64_t)p);
    w.dNs = (uint64_t)d; w.pl = pl; w.mhz = mhz; w.devAx = devAx;
    const unsigned __int128 dl = (unsigned __int128)co->pimidRawCycle() + dc;
    w.dlCyc = dl > (unsigned __int128)UINT64_MAX ? UINT64_MAX : (uint64_t)dl;
    w.expired.store(0); w.word.store(1);
    w.run = 1;
    {
        std::lock_guard<std::mutex> lk(g_twMu);
        w.armed = 1;
        if (tid + 1 > g_twTop) g_twTop = tid + 1;
        g_twArmedN.fetch_add(1);
    }
    static std::atomic<bool> said{false};
    if (!said.exchange(true))
        info("[guest] timed waits expire on simulated time: the first at phase %lu, due at phase %lu [(1.12.284)]",
             (unsigned long)zinfo->numPhases, (unsigned long)w.wakePhase);
    return true;
}
/* what is left of the timeout when a wait ends early, in simulated ns */
static uint64_t twRemainNs(const TimedWait& w, bool expired) {
    if (expired || w.wakePhase <= zinfo->numPhases) return 0;
    const unsigned __int128 r = (w.devAx ? (unsigned __int128)(pimidDevEnd(w.wakePhase) - pimidDevEnd(zinfo->numPhases))   // (1.14.0)
                                         : (unsigned __int128)(w.wakePhase - zinfo->numPhases) * w.pl) * 1000 / w.mhz;
    return r > w.dNs ? w.dNs : (uint64_t)r;
}
/* Join, after the wake sync: a thread whose wait expired resumes at its deadline (Core::syncToWaker, booked as waiting
 * like a wake). A device element's clock is its own timeline and stands still while the thread is out; a host core
 * re-based to the phase clock on its join is past the deadline already */
static uint64_t g_twSyncTo[MAX_THREADS];
static uint32_t g_twSyncMhz[MAX_THREADS];
static void twSyncApply(uint32_t tid, uint32_t cid) {
    if (tid >= MAX_THREADS || !g_twSyncTo[tid]) return;
    const uint64_t t = g_twSyncTo[tid];
    g_twSyncTo[tid] = 0;
    if (cid < zinfo->numCores && zinfo->cores[cid] && coreFreqMHzFor(tid) == g_twSyncMhz[tid]) zinfo->cores[cid]->syncToWaker(t);
}
static int64_t twFdCall(const TimedWait& w, int64_t ns) {
    const int ms = ns > 0 ? std::max<int>(1, (int)(ns / 1000000)) : 0;
    struct timespec ts = {(time_t)(ns / 1000000000ll), (long)(ns % 1000000000ll)};
    struct timeval tv = {(time_t)(ns / 1000000000ll), (suseconds_t)((ns % 1000000000ll) / 1000)};
    const uint64_t* a = w.a;
    long r = -1;
    switch (w.sk) {
        case peisa::SYSC_POLL: r = syscall(SYS_poll, a[0], a[1], ms); break;
        case peisa::SYSC_PPOLL: r = syscall(SYS_ppoll, a[0], a[1], &ts, nullptr, 0); break;
        case peisa::SYSC_SELECT: r = syscall(SYS_select, a[0], a[1], a[2], a[3], &tv); break;
        case peisa::SYSC_PSELECT6: r = syscall(SYS_pselect6, a[0], a[1], a[2], a[3], &ts, nullptr); break;
        case peisa::SYSC_EPOLL_WAIT: r = syscall(SYS_epoll_wait, a[0], a[1], a[2], ms); break;
        case peisa::SYSC_EPOLL_PWAIT: r = syscall(SYS_epoll_pwait, a[0], a[1], a[2], ms, nullptr, 0); break;
        case peisa::SYSC_EPOLL_PWAIT2: r = syscall(441, a[0], a[1], a[2], &ts, nullptr, 0); break;
        case peisa::SYSC_SEMTIMEDOP: r = syscall(SYS_semtimedop, a[0], a[1], a[2], &ts); break;
        default: errno = ENOSYS; break;
    }
    return r < 0 ? -(int64_t)errno : (int64_t)r;
}
/* the filter: serves the wait twArm armed for this thread */
static bool twRun(unsigned int vcpu, int64_t* sysret) {
    const uint32_t t = vcpuToTid[vcpu];
    if (t >= MAX_THREADS || !g_tw[t].run) return false;
    TimedWait& w = g_tw[t];
    w.run = 0;
    int64_t r = 0;
    if (w.kind == TW_SLEEP) {
        while (w.word.load() != 0) {
            if (syscall(SYS_futex, (void*)&w.word, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 1, nullptr, nullptr, 0) < 0 && errno == EINTR) { r = -EINTR; break; }
        }
    } else if (w.kind == TW_FUTEX) {
        const int op = (int)(w.a[1] & ~(uint64_t)FUTEX_CLOCK_REALTIME);   // a backstop on the monotonic clock, relative or absolute by the op
        const bool abs = (uint32_t)(w.a[1] & 0x7f) == FUTEX_WAIT_BITSET;
        r = -ETIMEDOUT;
        while (!w.expired.load()) {
            struct timespec ts = {kTwFutexBackstopS, 0};
            if (abs) { clock_gettime(CLOCK_MONOTONIC, &ts); ts.tv_sec += kTwFutexBackstopS; }
            const long x = syscall(SYS_futex, (void*)(uintptr_t)w.a[0], op, (uint32_t)w.a[2], &ts, nullptr, (uint32_t)w.a[5]);
            if (x >= 0) { r = w.expired.load() ? -ETIMEDOUT : 0; break; }
            if (errno != ETIMEDOUT) { r = -(int64_t)errno; break; }
        }
    } else {
        std::vector<uint8_t> sets[3];
        const bool sel = (w.sk == peisa::SYSC_SELECT || w.sk == peisa::SYSC_PSELECT6);
        const size_t nb = sel ? (size_t)((uint32_t)w.a[0] + 7) / 8 : 0;
        if (sel) for (int i = 0; i < 3; i++) if (w.a[i + 1]) { sets[i].resize(nb); memcpy(sets[i].data(), (void*)(uintptr_t)w.a[i + 1], nb); }
        const int64_t timedOut = (w.sk == peisa::SYSC_SEMTIMEDOP) ? -EAGAIN : 0;
        for (;;) {
            const bool last = w.expired.load();
            r = twFdCall(w, last ? 0 : kTwFdPollNs);
            if (r != timedOut || last) break;
            if (sel) for (int i = 0; i < 3; i++) if (w.a[i + 1]) memcpy((void*)(uintptr_t)w.a[i + 1], sets[i].data(), nb);
        }
    }
    bool expired;
    {
        std::lock_guard<std::mutex> lk(g_twMu);
        if (w.armed) { w.armed = 0; g_twArmedN.fetch_sub(1); }
        expired = w.expired.load() != 0;
    }
    if (expired && r != -EINTR) { g_twSyncTo[t] = w.dlCyc; g_twSyncMhz[t] = w.mhz; }   // its rejoin resumes at the deadline
    const uint64_t rem = twRemainNs(w, expired);
    if (w.sk == peisa::SYSC_NANOSLEEP || w.sk == peisa::SYSC_CLOCK_NANOSLEEP) {   // an interrupted relative sleep reports what is left
        const uint64_t ra = (w.sk == peisa::SYSC_NANOSLEEP) ? w.a[1] : ((w.a[1] & TIMER_ABSTIME) ? 0 : w.a[3]);
        if (r == -EINTR && ra) guestWrite64x2(ra, (int64_t)(rem / 1000000000ull), (int64_t)(rem % 1000000000ull));
    } else if (w.sk == peisa::SYSC_PPOLL && w.a[2]) {   // the raw calls write back what is left
        guestWrite64x2(w.a[2], (int64_t)(rem / 1000000000ull), (int64_t)(rem % 1000000000ull));
    } else if (w.sk == peisa::SYSC_PSELECT6 && w.a[4]) {
        guestWrite64x2(w.a[4], (int64_t)(rem / 1000000000ull), (int64_t)(rem % 1000000000ull));
    } else if (w.sk == peisa::SYSC_SELECT && w.a[4]) {
        guestWrite64x2(w.a[4], (int64_t)(rem / 1000000000ull), (int64_t)((rem % 1000000000ull) / 1000));
    }
    *sysret = r;
    return true;
}
static bool guestClockSyscall(unsigned int vcpu, int64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                              uint64_t a5, int64_t* sysret) {
    if (vcpu < MAX_VCPUS && twRun(vcpu, sysret)) return true;   // (1.12.284): armed by this thread's syscall_cb
    const peisa::SysKind sk = gsysKind(num);
    if (sk == peisa::SYSC_CLOCK_GETTIME) {   // (clockid, tp)
        int64_t base = 0;
        if (!guestClockBase((int64_t)(int32_t)a1, &base)) return false;
        const int64_t t = base + (int64_t)guestSimNs(vcpu);
        *sysret = guestWrite64x2(a2, t / 1000000000ll, t % 1000000000ll) ? 0 : -EFAULT;
        return true;
    }
    if (sk == peisa::SYSC_GETTIMEOFDAY) {   // (tv, tz)
        const int64_t t = kGuestRealtimeEpochSec * 1000000000ll + (int64_t)guestSimNs(vcpu);
        bool ok = !a1 || guestWrite64x2(a1, t / 1000000000ll, (t % 1000000000ll) / 1000);
        if (ok && a2) {   // struct timezone: UTC, no DST
            GByteArray* g = g_byte_array_new(); const int32_t z[2] = {0, 0};
            g_byte_array_append(g, (const guint8*)z, sizeof(z));
            ok = qemu_plugin_write_memory_vaddr(a2, g);
            g_byte_array_free(g, TRUE);
        }
        *sysret = ok ? 0 : -EFAULT;
        return true;
    }
    if (sk == peisa::SYSC_TIME) {   // (tloc)
        const int64_t s = kGuestRealtimeEpochSec + (int64_t)(guestSimNs(vcpu) / 1000000000ull);
        if (a1) {
            GByteArray* g = g_byte_array_new();
            g_byte_array_append(g, (const guint8*)&s, sizeof(s));
            const bool ok = qemu_plugin_write_memory_vaddr(a1, g);
            g_byte_array_free(g, TRUE);
            if (!ok) { *sysret = -EFAULT; return true; }
        }
        *sysret = s;
        return true;
    }
    if (sk == peisa::SYSC_FUTEX && a4) {   // (uaddr, op, val, timeout, ...): the absolute-deadline waits
        const uint32_t c = (uint32_t)(a2 & 0x7f);
        const bool rt = (a2 & FUTEX_CLOCK_REALTIME) != 0;
        if (c == FUTEX_WAIT_BITSET || c == FUTEX_WAIT_REQUEUE_PI || c == 13 /* FUTEX_LOCK_PI2 */)
            guestDeadlineMove(vcpu, a4, rt ? CLOCK_REALTIME : CLOCK_MONOTONIC);
        else if (c == FUTEX_LOCK_PI)
            guestDeadlineMove(vcpu, a4, CLOCK_REALTIME);
        return false;
    }
    if (sk == peisa::SYSC_FUTEX_WAITV && a4) {   // futex_waitv(waiters, nr, flags, timeout, clockid)
        guestDeadlineMove(vcpu, a4, (int64_t)(int32_t)a5);
        return false;
    }
    if (sk == peisa::SYSC_CLOCK_NANOSLEEP && (a2 & TIMER_ABSTIME)) {   // (clockid, flags, request, remain)
        guestDeadlineMove(vcpu, a3, (int64_t)(int32_t)a1);
        return false;
    }
    if ((sk == peisa::SYSC_TIMERFD_CREATE || sk == peisa::SYSC_TIMER_CREATE) && vcpu < MAX_VCPUS) {   // (1.12.280): (clockid, ...)
        g_tmrNewClk[vcpu] = (int32_t)a1;
        g_tmrNewIdAt[vcpu] = (sk == peisa::SYSC_TIMER_CREATE) ? a3 : 0;
        return false;
    }
    if ((sk == peisa::SYSC_TIMERFD_SETTIME || sk == peisa::SYSC_TIMER_SETTIME) && (a2 & 1 /* TFD_TIMER_ABSTIME = TIMER_ABSTIME */) && a3) {
        int32_t clk = -1;   // (1.12.280): (fd or timer id, flags, new value, old value)
        {
            std::lock_guard<std::mutex> lk(g_tmrMu);
            auto& m = (sk == peisa::SYSC_TIMERFD_SETTIME) ? g_tfdClk : g_ptmClk;
            auto it = m.find((int64_t)(int32_t)a1);
            if (it != m.end()) clk = it->second;
        }
        if (clk >= 0) guestTimerMove(vcpu, a3, clk);
        return false;
    }
    return false;
}
/* (1.12.285): THE GUEST READS NO FILE OF THE NODE IT HAPPENS TO RUN ON.
 * A program that follows what it reads ran other instructions on another node, its ROI began from other cache, row-buffer
 * and replay-controller state, and a CPython co-simulation gave another run time on every machine (0.04-0.05 %). These
 * reached the guest (a directory's size in a file status too: statCallReturn):
 *  - lseek on a standard stream answered the launcher's log file's offset, which follows everything written to the log
 *    before it (CPython asks while it starts). The guest is told these streams are pipes (-stdio-notty) of size 0
 *    (1.12.157), so lseek on descriptors 0, 1 and 2 now answers what a pipe answers: ESPIPE.
 *  - a directory listing came in the order of the host's file system, with the host's inode numbers and hash offsets.
 *    getdents64 now reads the whole directory once and serves it sorted by name, with the guest's inode numbers
 *    (statGuestIno, as the status calls answer) and offsets that are the entry's place in the list; an unknown type is
 *    filled from the file's status. A rewind reads the directory again, a seek returns to an offset it answered.
 *  - system files the node may or may not have: with a pinned sysroot (main.cpp), the files below are absent on every
 *    machine, as they are on a plain install, for open, access, status and readlink alike: QEMU's -L falls back to the
 *    host for a file the sysroot lacks, so "absent" cannot be said by the sysroot itself. Without ld.so.cache a library
 *    is looked up in the guest's library path only; without localtime the guest's zone is UTC. */
static bool g_guestPinned = false;   // a pinned guest sysroot is in use (PIMID_GUEST_PINNED_FILES, main.cpp guestSysroot)
static bool guestPinnedAbsent(const std::string& p) {
    static const char* const kAbsent[] = {"/etc/ld.so.preload", "/etc/ld.so.cache", "/etc/localtime",
                                          "/usr/lib/locale/locale-archive", "/usr/share/locale/locale.alias"};
    for (const char* a : kAbsent) if (p == a) return true;
    static const std::string kUnnormalised = "/usr/lib/locale/C.UTF-8/";   // glibc tries this before C.utf8 (the sysroot's)
    return p.compare(0, kUnnormalised.size(), kUnnormalised) == 0;
}
struct GuestDirList { uint64_t dev = 0, ino = 0; std::vector<std::string> recs; size_t pos = 0; };
static std::mutex g_dirMu;
static std::map<int, GuestDirList> g_dirList;   // per open descriptor, while the guest lists it
static int64_t guestDirRead(int fd, const struct stat& ds, GuestDirList* L) {
    struct E { std::string name; uint64_t ino; unsigned char type; };
    std::vector<E> es;
    std::vector<char> tmp(1 << 16);
    for (;;) {
        const long n = syscall(SYS_getdents64, fd, tmp.data(), tmp.size());
        if (n < 0) return -errno;
        if (n == 0) break;
        for (long off = 0; off < n;) {
            const char* r = tmp.data() + off;
            uint64_t ino; uint16_t reclen;
            memcpy(&ino, r, 8); memcpy(&reclen, r + 16, 2);
            unsigned char type = (unsigned char)r[18];
            const char* name = r + 19;
            if (type == DT_UNKNOWN) {
                struct stat s;
                if (fstatat(fd, name, &s, AT_SYMLINK_NOFOLLOW) == 0) type = (unsigned char)IFTODT(s.st_mode);
            }
            es.push_back(E{name, ino, type});
            off += reclen;
        }
    }
    std::sort(es.begin(), es.end(), [](const E& a, const E& b) { return a.name < b.name; });
    L->dev = (uint64_t)ds.st_dev; L->ino = (uint64_t)ds.st_ino; L->pos = 0; L->recs.clear();
    for (size_t i = 0; i < es.size(); i++) {
        const size_t len = (19 + es[i].name.size() + 1 + 7) & ~(size_t)7;
        std::string rec(len, '\0');
        const uint64_t gi = statGuestIno((uint64_t)ds.st_dev, es[i].ino);
        const int64_t dof = (int64_t)i + 1;
        const uint16_t rl = (uint16_t)len;
        memcpy(&rec[0], &gi, 8); memcpy(&rec[8], &dof, 8); memcpy(&rec[16], &rl, 2);
        rec[18] = (char)es[i].type;
        memcpy(&rec[19], es[i].name.data(), es[i].name.size());
        L->recs.push_back(std::move(rec));
    }
    return 0;
}
static int64_t guestGetdents(int fd, uint64_t buf, uint64_t count) {
    struct stat ds;
    if (fstat(fd, &ds) != 0) return -errno;
    if (!S_ISDIR(ds.st_mode)) return -ENOTDIR;
    std::lock_guard<std::mutex> g(g_dirMu);
    auto it = g_dirList.find(fd);
    if (it == g_dirList.end() || it->second.dev != (uint64_t)ds.st_dev || it->second.ino != (uint64_t)ds.st_ino) {
        GuestDirList L;
        const int64_t e = guestDirRead(fd, ds, &L);
        if (e < 0) return e;
        it = g_dirList.insert_or_assign(fd, std::move(L)).first;
    }
    GuestDirList& L = it->second;
    if (L.pos >= L.recs.size()) return 0;
    std::string out;
    size_t p = L.pos;
    while (p < L.recs.size() && out.size() + L.recs[p].size() <= count) out += L.recs[p++];
    if (out.empty()) return -EINVAL;   // as the kernel, for a buffer too small for the next entry
    GByteArray* b = g_byte_array_new();
    g_byte_array_append(b, (const guint8*)out.data(), (guint)out.size());
    const bool ok = buf && qemu_plugin_write_memory_vaddr(buf, b);
    g_byte_array_free(b, TRUE);
    if (!ok) return -EFAULT;
    L.pos = p;
    return (int64_t)out.size();
}
/* true: answered here (*sysret); false: the host runs the call */
static bool guestNodeFileCall(int64_t num, uint64_t a1, uint64_t a2, uint64_t a3, int64_t* sysret) {
    uint64_t pa = 0;
    switch (gsysKind(num)) {
        case peisa::SYSC_LSEEK: {
            const int fd = (int)a1;
            if (fd >= 0 && fd <= 2) { *sysret = -ESPIPE; return true; }
            std::lock_guard<std::mutex> g(g_dirMu);
            auto it = g_dirList.find(fd);
            if (it == g_dirList.end()) return false;
            if (a3 == SEEK_SET && a2 != 0) {
                it->second.pos = std::min((size_t)a2, it->second.recs.size());
                *sysret = (int64_t)a2;
                return true;
            }
            if (a3 == SEEK_CUR && a2 == 0) { *sysret = (int64_t)it->second.pos; return true; }
            g_dirList.erase(it);   // a rewind: the host seeks and the next getdents64 reads the directory again
            return false;
        }
        case peisa::SYSC_GETDENTS64: *sysret = guestGetdents((int)a1, a2, a3); return true;
        case peisa::SYSC_CLOSE: {
            std::lock_guard<std::mutex> g(g_dirMu);
            g_dirList.erase((int)a1);
            return false;
        }
        case peisa::SYSC_OPEN: case peisa::SYSC_ACCESS: case peisa::SYSC_STAT: case peisa::SYSC_LSTAT:
        case peisa::SYSC_READLINK: pa = a1; break;
        case peisa::SYSC_OPENAT: case peisa::SYSC_FACCESSAT: case peisa::SYSC_NEWFSTATAT: case peisa::SYSC_STATX:
        case peisa::SYSC_READLINKAT: case peisa::SYSC_FACCESSAT2: pa = a2; break;
        default: return false;
    }
    if (!g_guestPinned) return false;
    std::string p;
    if (!readGuestString(pa, &p) || p.empty() || p[0] != '/' || !guestPinnedAbsent(p)) return false;
    *sysret = -ENOENT;
    return true;
}
static bool guestCpuSyscallFilter(unsigned int vcpu_index, int64_t num, uint64_t a1, uint64_t a2,
                                  uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                                  uint64_t a8, int64_t* sysret, void* userdata) {
    (void)vcpu_index; (void)a4; (void)a5; (void)a6; (void)a7; (void)a8; (void)userdata;
    if (vcpu_index < MAX_VCPUS && !vcpu_is_internal[vcpu_index] && guestClockSyscall(vcpu_index, num, a1, a2, a3, a4, a5, sysret))
        return true;   // (1.12.275): the guest reads simulated time
    if (vcpu_index < MAX_VCPUS && !vcpu_is_internal[vcpu_index] && guestNodeFileCall(num, a1, a2, a3, sysret))
        return true;   // (1.12.285): no file of this node
    const uint32_t n = g_guestCpus;
    if (!n) return false;
    const uint64_t need = ((uint64_t)n + 63) / 64 * 8;   // the kernel's cpumask size for n processors
    if (gsys(num, peisa::SYSC_SCHED_GETAFFINITY)) {   // (pid, len, mask)
        const uint64_t len = a2;
        if (len < need || (len & 7)) { *sysret = -EINVAL; return true; }
        std::vector<unsigned char> m(need, 0);
        for (uint32_t c = 0; c < n; c++) m[c / 8] |= (unsigned char)(1u << (c % 8));
        GByteArray* b = g_byte_array_new();
        g_byte_array_append(b, m.data(), (guint)need);
        const bool ok = a3 && qemu_plugin_write_memory_vaddr(a3, b);
        g_byte_array_free(b, TRUE);
        *sysret = ok ? (int64_t)need : -EFAULT;
        return true;
    }
    if (gsys(num, peisa::SYSC_SCHED_SETAFFINITY)) {   // (pid, len, mask)
        const uint64_t len = a2;
        const uint64_t rd = len < need ? len : need;
        GByteArray* b = g_byte_array_new();
        const bool ok = a3 && rd && qemu_plugin_read_memory_vaddr(a3, b, rd) && b->len == rd;
        bool any = false;
        for (uint32_t c = 0; ok && c < n && c / 8 < rd; c++) if (b->data[c / 8] & (1u << (c % 8))) { any = true; break; }
        g_byte_array_free(b, TRUE);
        *sysret = !ok ? -EFAULT : (any ? 0 : -EINVAL);
        return true;
    }
    uint64_t pathAddr = 0, flags = 0, mode = 0;
    if (gsys(num, peisa::SYSC_OPENAT)) { pathAddr = a2; flags = a3; mode = a4; }
    else if (gsys(num, peisa::SYSC_OPEN)) { pathAddr = a1; flags = a2; mode = a3; }
    else return false;
    std::string path, content;
    if (!readGuestString(pathAddr, &path) || path.empty() || path[0] != '/') return false;
    if (guestShimOpen(path, flags, mode, sysret)) return true;   // (1.12.157): /pimid-shim/...
    if (!guestCpuFile(path, &content)) return false;
    if (content.empty()) { *sysret = -ENOENT; return true; }
    if ((flags & O_ACCMODE) != O_RDONLY) { *sysret = -EACCES; return true; }
    const int fd = (int)syscall(SYS_memfd_create, "pimid_guest_cpu", (flags & O_CLOEXEC) ? MFD_CLOEXEC : 0u);
    if (fd < 0) { *sysret = -errno; return true; }
    if (write(fd, content.data(), content.size()) != (ssize_t)content.size() || lseek(fd, 0, SEEK_SET) != 0) {
        const int e = errno ? errno : EIO; close(fd); *sysret = -e; return true;
    }
    *sysret = fd;
    return true;
}

static void syscall_cb(unsigned int vcpu_index,
                       int64_t num,
                       uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4,
                       uint64_t a5, uint64_t a6,
                       uint64_t a7, uint64_t a8, void *userdata) {
    if (vcpu_index >= MAX_VCPUS) return;
    if (vcpu_is_internal[vcpu_index]) return;
    statCallEnter(vcpu_index, num, a1, a2, a3, a4, a5);   // (1.12.157): a file status call (its answer is rewritten at return)
    /* Guard: skip if we're already inside ZSim code (e.g., reentrant
     * callback from barrier/scheduler futex operations). */
    if (in_zsim[vcpu_index]) return;
    /* (1.14.14) the guest's number, resolved once to the per-ISA kind */
    const peisa::SysKind sk = gsysKind(num);
    /* 1.12.17 / (1.14): guest thread stacks (MAP_STACK = 0x20000, CLONE_THREAD = 0x10000) */
    if (sk == peisa::SYSC_MMAP && (a4 & 0x20000)) g_stackMapLen[vcpu_index] = a2;
    if (sk == peisa::SYSC_CLONE) g_cloneStackPending[vcpu_index] = ((a1 & 0x10000) && a2 && zinfo) ? a2 : 0;
    if (g_detOrder && sk == peisa::SYSC_FUTEX && vcpu_index < MAX_VCPUS) { g_detFutexOp[vcpu_index] = (uint32_t)(a2 & 0x7f); g_detFutexNr[vcpu_index] = a3; }
    if (sk == peisa::SYSC_CLONE) {   // (1.12.172): CLONE_CHILD_CLEARTID's word
        /* (1.14.14) the raw clone argument order differs: x86-64 (flags, newsp, parent_tid, child_tid, tls) and
         * riscv64 (flags, newsp, parent_tid, tls, child_tid), so the clear-tid word is a4 there and a5 here. Reading
         * a4 on rv64 would clear the thread pointer and wake a futex nobody waits on. (1.14.15) aarch64 is
         * TARGET_CLONE_BACKWARDS too, so its child_tid is a5 as well. */
        const uint64_t childTid = peIsX86() ? a4 : a5;
        g_cloneClearPending[vcpu_index] = (a1 & 0x200000) ? childTid : 0;
    }
    if (sk == peisa::SYSC_SET_TID_ADDRESS) { std::lock_guard<std::mutex> g(g_cloneMu); g_clearTidByHost[(int)syscall(SYS_gettid)] = a1; }   // (1.12.172): set_tid_address
    if (sk == peisa::SYSC_CLONE && (a1 & 0x10000))   // (1.12.76): the child's domain, as its parent sees it at the clone
        g_cloneDomPending[vcpu_index] = g_in_device_region.load() ? DOMAIN_DEVICE : DOMAIN_HOST;
    else if (sk == peisa::SYSC_MUNMAP && zinfo && zinfo->stackRanges) stackOnUnmap(a1, a2);
    if (sk == peisa::SYSC_EXIT_GROUP) { g_guest_exit_seen = true; g_guest_exit_status = (int)(a1 & 0xff); }   // (1.12.115): the guest's own exit, whatever its thread's state
    uint32_t tid = vcpuToTid[vcpu_index];
    /* (1.12.172): a thread that exits marks its core EXITED (exempt from the epoch cut) here, at its exit call, in
     * its own turn of the fixed order. SimThreadFini, which marked it before, runs when QEMU tears the vCPU down,
     * at a host-timed point: whether a phase barrier's cut still waited on the finished core, and so where the
     * NoC and DRAM replays split their phase buckets, followed the host (1 run in 32 of a 4-core co-sim MPI cell
     * folded one barrier earlier, and the published epoch latencies moved the ranks' post-ROI tail). */
    if (sk == peisa::SYSC_EXIT && (g_mpi_thread_mode || g_spCut) && tid < MAX_THREADS && cids[tid] < MAX_THREADS)
        g_coreRoiState[cids[tid]].store(2, std::memory_order_release);
    /* (1.12.172): the exit's clear-and-wake of the thread's ID word (what pthread_join waits on) is done here, in the
     * exiting thread's turn, and the threads it wakes are awaited like those of a FUTEX_WAKE. QEMU did it after the
     * thread had left the fixed order, when the host thread was torn down, so the phase in which a joining thread
     * (rank 0 joining the MPI rank threads) woke followed the host (about 1 run in 70 of a co-sim MPI cell moved its
     * post-ROI tail). QEMU's own clear and wake then find the word cleared and no waiter. */
    if (sk == peisa::SYSC_EXIT && g_detOrder && detActive() && tid < MAX_THREADS) {
        uint64_t w = 0;
        { std::lock_guard<std::mutex> g(g_cloneMu); auto it = g_clearTidByHost.find((int)syscall(SYS_gettid)); if (it != g_clearTidByHost.end()) { w = it->second; g_clearTidByHost.erase(it); } }
        if (w) {
            GByteArray* b = g_byte_array_new(); const uint32_t z = 0;
            g_byte_array_append(b, (const guint8*)&z, 4);
            const bool ok = qemu_plugin_write_memory_vaddr(w, b);
            g_byte_array_free(b, TRUE);
            if (ok) {
                const long n = syscall(SYS_futex, (void*)(uintptr_t)w, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);   // guest_base 0: the guest address is the host's
                if (n > 0) g_detPending.fetch_add(n);
            }
        }
    }
    if (tid == UNINITIALIZED_CID || tid >= MAX_THREADS) return;
    if (!thread_initialized[tid]) return;  // not yet started

    uint32_t cid = cids[tid];
    /* 1.12.18 (2026-10-24, MPI checksums): exit_group after the ROI by a thread
     * that has left the scheduler (post-ROI run to exit): end here with the
     * guest's own status. The return below skipped the exit hook, so QEMU's
     * exit path reached plugin_exit and the guest status was lost. */
    if (sk == peisa::SYSC_EXIT_GROUP && pimidPostRoiFree()) {
        g_guest_exit_seen = true;   // (1.12.115)
        g_guest_exit_status = (int)(a1 & 0xff);
        info("Caught exit syscall (%ld) after the ROI (program ran to its exit unsimulated), terminating simulation, guest status %d", (long)num, g_guest_exit_status);
        if (g_guest_exit_status != 0)
            info("Guest exit status %d: the workload did not complete normally", g_guest_exit_status);
        SimEnd();
    }
    /* (1.12.121): after the ROI the program runs unsimulated; its syscalls no longer
     * enter the scheduler (a leave there could end a phase and run the end-of-phase
     * work for cores that will never move again, holding the thread, and with it
     * the program's exit and its output after the ROI) */
    if (pimidPostRoiFree()) return;
    if (cid == INVALID_CID || cid == UNINITIALIZED_CID) return;

    /* For potentially blocking syscalls, use the scheduler's adaptive
     * syscallLeave mechanism (matching ZSim's Pin-mode behavior):
     * - Short/non-blocking syscalls get a "fake leave" -- the barrier
     *   stays in RUNNING state, avoiding the expensive leave/join cycle.
     * - Truly blocking syscalls are detected by the watchdog thread,
     *   which forces a real leave after a timeout.
     * This prevents barrier state corruption from the real leave/join
     * cycle while still handling blocking syscalls correctly. */
    if (sk == peisa::SYSC_EXIT || sk == peisa::SYSC_EXIT_GROUP) {
        if (sk == peisa::SYSC_EXIT) {   /* exit -- single thread */
            /* A worker (non-main) thread finishing must NOT end the sim and
             * must NOT be torn down here: vcpu_exit_cb already does
             * leave()+SimThreadFini() when the vCPU exits. Ending here
             * truncates the other device PEs; finishing here double-frees
             * the scheduler gid (scheduler.h:234 assert). */
            if (tid != 0) return;
            /* main thread: fall through to terminate the whole simulation */
        }
        /* exit_group -- whole process (and a main thread's exit) */
        info("Caught exit syscall (%ld), terminating simulation", (long)num);
        g_guest_exit_seen = true;   // (1.12.115)
        g_guest_exit_status = (int)(a1 & 0xff);   /* 1.11.94: carried to the host by SimEnd() */
        if (g_guest_exit_status != 0)
            info("Guest exit status %d: the workload did not complete normally", g_guest_exit_status);
        if (g_detOrder && detActive()) { g_termHold = 1; __sync_synchronize(); }   // (1.12.180): no turn starts until the statistics are written
        zinfo->sched->leave(procIdx, tid, cid);
        SimEnd();
        return;  /* not reached */
    } else if (sk == peisa::SYSC_READ || sk == peisa::SYSC_WRITE || sk == peisa::SYSC_POLL ||
               sk == peisa::SYSC_SELECT || sk == peisa::SYSC_NANOSLEEP || sk == peisa::SYSC_ACCEPT ||
               sk == peisa::SYSC_RECVFROM || sk == peisa::SYSC_RECVMSG || sk == peisa::SYSC_FUTEX ||
               sk == peisa::SYSC_CLOCK_NANOSLEEP || sk == peisa::SYSC_EPOLL_WAIT || sk == peisa::SYSC_PSELECT6 ||
               sk == peisa::SYSC_PPOLL || sk == peisa::SYSC_EPOLL_PWAIT || sk == peisa::SYSC_ACCEPT4 ||
               sk == peisa::SYSC_SEMTIMEDOP || sk == peisa::SYSC_EPOLL_PWAIT2 || sk == peisa::SYSC_FUTEX_WAITV) {
        /* read / write / poll / select / nanosleep / accept / recvfrom / recvmsg / futex /
         * clock_nanosleep (glibc >= 2.31 implements ALL sleeps with it, never plain
         * nanosleep) / epoll_wait / pselect6 / ppoll (glibc poll() uses this on modern
         * kernels) / epoll_pwait / accept4 / semtimedop / epoll_pwait2 /
         * futex_waitv (glibc >= 2.35 pthread waits use this on kernels >= 5.16.
         * Without a syscallLeave here a guest thread blocking in it kept its core
         * slot and starved the phase barrier: cosim hung at device-thread startup
         * with image-built (glibc 2.39) workloads on new kernels, while the same
         * run passed natively with glibc-2.34 binaries.) */
            /* MPI comm window: the rank is polling its shm mailbox. Keep the
             * core ATTACHED (no leave) so post-comm compute is counted and
             * cycles do not couple to the wall-clock poll duration. Gated to
             * the bracketed MPI transport only -- OMP/co-sim never set this. */
            if (tid < MAX_THREADS &&
                mpi_comm_window[tid].load(std::memory_order_acquire)) {
                return;
            }
            /* Use syscall number as synthetic PC for the blacklist.
             * Offset by 0x1000 to avoid address 0 (which could confuse
             * the blacklist's unordered_set). */
            uint64_t synth_pc = 0x1000 + (uint64_t)num;
            const bool tw = twArm(vcpu_index, tid, cid, num, a1, a2, a3, a4, a5, a6);   // (1.12.284): the deadline, read on this core's clock
            /* (1.12.76): a futex wait that will sleep has its own synthetic PC, marked
             * blocking at start-up: it leaves the core at once, as the OS takes a
             * sleeping thread off its CPU. WAIT / WAIT_BITSET / WAIT_REQUEUE_PI
             * sleep only while the word holds the expected value (the kernel
             * returns EAGAIN otherwise), so a wait whose word has already changed
             * keeps the core, as do the WAKE-class ops; the PI lock ops (LOCK_PI,
             * LOCK_PI2) take the blocking path. Guest and host addresses coincide
             * (guest_base 0). */
            if (sk == peisa::SYSC_FUTEX) {
                const uint32_t c7 = (uint32_t)(a2 & 0x7f);
                if (c7 == 6 || c7 == 13) synth_pc = kFutexWaitSynthPc;
                else if ((c7 == 0 || c7 == 9 || c7 == 11) && a1 &&
                         *(volatile uint32_t*)(uintptr_t)a1 == (uint32_t)a3) synth_pc = kFutexWaitSynthPc;
            }
            if (tw) synth_pc = (g_tw[tid].kind == TW_FUTEX) ? kFutexWaitSynthPc : kTimedWaitSynthPc;   // (1.12.284): leaves the core at once
            if (sk == peisa::SYSC_FUTEX) wakeSyncOnFutexEntry(tid, cid, a1, a2, a5, a3);   // 1.12.18 (sync to waker)
            if (g_detOrder) {   // (1.12.123): before a leave, every thread this turn woke, created or moved has joined
                if (in_roi.load() || tw) {   // (1.12.284): a timed wait at any time: its expiry finds it queued
                    detSettle();
                    if (tid < MAX_THREADS && (synth_pc == kFutexWaitSynthPc || sk == peisa::SYSC_FUTEX_WAITV)) {
                        /* the wait leaves the core: pending until the kernel has queued it */
                        g_detSleepHtid[tid] = (int)syscall(SYS_gettid);
                        /* the /proc/<tid>/syscall the watchdog reads reports the
                         * HOST's number: x86-64's numbers coincided with the
                         * guest's, but an rv64 futex is 98 while the host's is
                         * 202 (1.14.14). Record the host call the guest's call
                         * becomes, so detAsleep can match it. */
                        g_detSleepNr[tid] = (sk == peisa::SYSC_FUTEX) ? (uint64_t)SYS_futex
                                            : (sk == peisa::SYSC_FUTEX_WAITV) ? 449ULL
                                            : (uint64_t)num;
                        g_detSleepArg[tid] = a1;
                        if (!g_detCredit[tid].exchange(1)) g_detPending.fetch_add(1);
                        uint32_t top = g_detSleepTop.load();
                        while (top < tid + 1 && !g_detSleepTop.compare_exchange_weak(top, tid + 1)) {}
                        g_detSleepers.fetch_add(1);
                        g_detSleepWatch[tid].store(1);
                    }
                }
            }
            /* (1.12.188): for the cut hold's liveness test (mpiCutHold): a wait on another thread, or a call that returns by
             * itself (a futex wake, a write, a timed sleep) */
            if (tid < MAX_THREADS)
                g_cutInWait[tid].store(((synth_pc == kFutexWaitSynthPc || (sk != peisa::SYSC_FUTEX && sk != peisa::SYSC_WRITE &&
                                                                         sk != peisa::SYSC_NANOSLEEP && sk != peisa::SYSC_CLOCK_NANOSLEEP)) &&
                                        !(tw && g_tw[tid].kind == TW_SLEEP)) ? 1 : 0,
                                       std::memory_order_release);
            zinfo->sched->syscallLeave(procIdx, tid, cid, synth_pc,
                                       (int)num, a1, a2);
            PIMID_JITTER(SYSCALL);   // debug only: the call takes long on the host (a fake leave keeps its core meanwhile)
            /* Whether fake or real leave occurred, set joinPtrs so the
             * next execution callback triggers Join(), which handles
             * both cases: fakeLeave fast-path or full bar.join(). */
            clearCid(tid);
            fPtrs[tid] = joinPtrs;
    }
}

/**
 * Plugin exit -- dump stats and clean up.
 */
/* system mode: the end-of-run report, one line per subject */
static void sysReport() {
    std::vector<std::string> L;
    char b[1024];
    uint64_t phys = 0, untr = 0, io = 0, idle = 0, rret = 0, rskip = 0, pcn = 0, pcmov = 0, pcfail = 0, wtim = 0, wleaf = 0, wser = 0, excdup = 0;
    uint64_t lnoroot = 0, lunmapped = 0;
    for (uint32_t v = 0; v < MAX_VCPUS; v++) {
        const SysCpu& C = g_sysCpu[v];
        phys += C.phys; untr += C.untranslated; io += C.io; idle += C.idleLeaves; rret += C.repRetired; rskip += C.repSkipped;
        pcn += C.pcRead; pcmov += C.pcMoved; pcfail += C.pcFail; wtim += C.walkTimed; wleaf += C.walkLeaf; wser += C.walkSerial;
        excdup += C.excDeliveries; lnoroot += C.leafNoRoot; lunmapped += C.leafUnmapped;
    }
    snprintf(b, sizeof(b), "[system] guest clock: %lu ns of simulated time handed over in %lu steps, %ld ns skipped while every CPU was idle%s",
             (unsigned long)g_sysClockNs.load(), (unsigned long)g_sysClockPushes.load(), g_sysClockStat ? (long)g_sysClockStat(0) : -1L,
             g_sysClockReleased.load() ? "; back on host time after the ROI"
                                       : (g_sysPostRoiDet.load() ? "; after the ROI by instruction count (the untimed schedule)" : ""));
    L.push_back(b);
    snprintf(b, sizeof(b), "[system] timed memory accesses: %lu at guest-physical addresses, %lu not translated, %lu device (MMIO, not timed)",
             (unsigned long)phys, (unsigned long)untr, (unsigned long)io);
    L.push_back(b);
    snprintf(b, sizeof(b), "[system] halted CPUs: %lu halts left a core; %lu left the consistent cut, %lu joins after them, %lu re-based to the"
             " folded DRAM cut (%lu cycles); %lu wakes moved a CPU's clock to the time of its wake (%lu cycles past where it"
             " resumed)", (unsigned long)idle, (unsigned long)g_sysHaltCutN.load(), (unsigned long)g_sysHaltJoinN.load(),
             (unsigned long)g_sysRebaseN.load(), (unsigned long)g_sysRebaseCyc.load(), (unsigned long)g_sysWakeCatchN.load(),
             (unsigned long)g_sysWakeCatchCyc.load());
    L.push_back(b);
    if (g_sysAxisN.load()) {   // (1.14.27)
        snprintf(b, sizeof(b), "[system] elements: %lu joins took their place on the phase clock, %lu cycles behind it in all [(1.14.27)]", (unsigned long)g_sysAxisN.load(), (unsigned long)g_sysAxisCyc.load());
        L.push_back(b);
    }
    if (g_sys.wakeOn && g_sys.wakeByHalt) {   // (1.14.0)
        snprintf(b, sizeof(b), "[system] wake-ups by halt length: %lu wakes, %lu cycles of deeper idle states' exit (wake.by_halt)",
                 (unsigned long)g_sysWakeByHaltN.load(), (unsigned long)g_sysWakeByHaltCyc.load());
        L.push_back(b);
    }
    snprintf(b, sizeof(b), "[system] REP strings: %lu iterations retired, %lu inside a priced line", (unsigned long)rret, (unsigned long)rskip);
    L.push_back(b);
    if (g_sysTlb) {
        uint64_t T[6] = {};
        for (uint32_t v = 0; v < MAX_VCPUS; v++) {
            const SysTlb& x = g_sysTlb[v];
            T[0] += x.nL1Miss; T[1] += x.nWalk; T[2] += x.cycles; T[3] += x.nCr3; T[4] += x.nInvlpg; T[5] += x.nInvAll;
        }
        snprintf(b, sizeof(b), "[system] TLB: %lu first-level misses, %lu page walks, %lu cycles; %lu CR3 writes, %lu INVLPG (%lu not decoded:"
                 " every non-global entry); data-TLB misses delayed on their access %lu (leaf entry read %lu; not read: %lu before the"
                 " CPU's page-table root was known, %lu not mapped), charged as idle time %lu",
                 (unsigned long)T[0], (unsigned long)T[1], (unsigned long)T[2], (unsigned long)T[3], (unsigned long)T[4], (unsigned long)T[5],
                 (unsigned long)wtim, (unsigned long)wleaf, (unsigned long)lnoroot, (unsigned long)lunmapped, (unsigned long)wser);
        L.push_back(b);
    }
    L.push_back("[system] kernel events:" + sysCountText());
    if (zinfo->guestMem.on) {
        const auto& g = zinfo->guestMem;
        auto mean = [](uint64_t s, uint64_t n) { return n ? (double)s / (double)n : 0.0; };
        snprintf(b, sizeof(b), "[system] guest memory requests by node: node 0 (the host's memory%s) %lu reads, %lu writes, mean read "
                 "latency %.1f host cycles; node 1 (the device's memory%s) %lu reads, %lu writes, mean read latency %.1f host cycles; "
                 "%lu at no address of either node",
                 g.shared ? ", a share of the device's array" : "", (unsigned long)g.rd[0], (unsigned long)g.wr[0], mean(g.rdLat[0], g.rd[0]),
                 g.shared ? ", the device's array behind the host's controller" : ", over the host-device link", (unsigned long)g.rd[1],
                 (unsigned long)g.wr[1], mean(g.rdLat[1], g.rd[1]), (unsigned long)g.outside);
        L.push_back(b);
    }
    snprintf(b, sizeof(b), "[system] exception deliveries not counted as interrupts %lu; pending cycles dropped at the first ROI begin %lu (%lu threads)",
             (unsigned long)excdup, (unsigned long)g_sysPreRoiDropped.load(), (unsigned long)g_sysPreRoiDropN.load());
    L.push_back(b);
    if (g_sys.runtimePc) {
        snprintf(b, sizeof(b), "[system] user code: %lu blocks read their instruction pointer, %lu ran at another address than translated, %lu reads failed",
                 (unsigned long)pcn, (unsigned long)pcmov, (unsigned long)pcfail);
        L.push_back(b);
    }
    if (g_sysWpLines.load() || g_sysWpDropped.load()) {
        snprintf(b, sizeof(b), "[system] wrong-path instruction fetches: %lu lines at the guest-physical address of their target,"
                 " %lu not fetched (the target had no translation)", (unsigned long)g_sysWpLines.load(),
                 (unsigned long)g_sysWpDropped.load());
        L.push_back(b);
    }
    if (g_sysDet) {
        const detsched::Stats d = detsched::stats();
        snprintf(b, sizeof(b), "[system] repeatable runs: untimed phases (before and after the ROI) %lu instructions in %lu turns (%lu went to another CPU, %lu ended by"
                 " a spin-wait hint), guest clock"
                 " advanced %lu ns by instruction count, timed phase from %ld ns with %lu CPU(s) handed over; wakes announced %ld (in the"
                 " timed phase %lu credited, %lu given back, %lu gate passes); interrupts raised outside a vCPU %ld; work queued by another"
                 " thread %ld; parked callbacks %ld, blocks left before they ran %ld (timed phase %lu, untimed phase %lu), translation-cache"
                 " flushes %ld, instructions run alone (untimed) %lu",
                 (unsigned long)d.insns, (unsigned long)d.turns, (unsigned long)d.switches, (unsigned long)d.pauses, (unsigned long)d.advanced,
                 (long)g_sysHandoverNs.load(), (unsigned long)g_sysHandoverCpus.load(), (long)g_sysDetStat(0),
                 (unsigned long)g_sysWakeCredits.load(), (unsigned long)g_sysWakeReturned.load(), (unsigned long)g_sysGatePasses.load(),
                 (long)g_sysDetStat(1), (long)g_sysDetStat(2), (long)g_sysDetStat(4), (long)g_sysDetStat(5),
                 (unsigned long)g_sysReplaySkips.load(), (unsigned long)g_sysRestartsEarly.load(), (long)g_sysDetStat(6),
                 (unsigned long)g_sysExclSkips.load());
        L.push_back(b);
        if (g_sysDetStat(1) > 0) L.push_back("[system] WARNING: interrupts were raised outside the guest CPUs' threads (a device completing"
                                             " on the host's time): this run is not covered by the repeatability of OS mode");
    }
    for (std::string& l : L) {   // which lines the repeatability claim covers
        const bool whole = l.rfind("[system] guest clock:", 0) == 0 || l.rfind("[system] REP strings:", 0) == 0 ||
                           l.rfind("[system] repeatable runs:", 0) == 0 || l.rfind("[system] exception deliveries", 0) == 0;
        if (l.rfind("[system] WARNING", 0) != 0) l += whole ? " (whole run)" : " (ROI)";
    }
    L.push_back(g_sysPostRoiDet.load()
                ? "[system] the lines marked (ROI) and the statistics (zsim.out) cover the region of interest; the lines marked"
                  " (whole run) also count the unsimulated runs before and after it; all repeat bit for bit, except the count of"
                  " work queued by another thread"
                : "[system] the lines marked (ROI) and the statistics (zsim.out) cover the region of interest and repeat bit for bit;"
                  " the lines marked (whole run) also count the run after the ROI, which runs on host time");
    sysPeReport(L);
    for (const std::string& l : L) qemu_plugin_outs((l + "\n").c_str());
}

static void plugin_exit(void *userdata) {
    (void)userdata;
    g_sysWdStop.store(1);   // the run is ending: the stall watchdog stops (sysWatchdogStart)
    pimid_jitter::debugReport(qemu_plugin_outs);   // debug only: the host jitter's line (nothing without it)
    /* a host signal inside the timed ROI ends it here too when QEMU's shutdown came first (the CPUs stopped before
     * the handler's thread acted): a run cut short writes no statistics either way */
    if (g_sysTermSig) sysTermStop(g_sysTermSig);
    if (g_sysTermStopped.load()) {   // a host signal ended the simulation (sysTermStop): no report, no statistics
        pimid_noc_mark_state(PIMID_NOC_EXITED);
        fprintf(stderr, "[system] the run was stopped by signal %d inside the timed ROI: no statistics\n", (int)g_sysTermSig);
        fflush(stderr);
        _exit(128 + (int)g_sysTermSig);
    }
    /* (1.14.27) user mode: every exit_group of the guest is noted at its call (syscall_cb). QEMU reaches this hook without one when a signal
     * the guest does not handle ended it; the status then was the initial 0, and the unfinished run was priced */
    if (!g_sysMode && !g_guest_exit_seen && g_guest_ran.load()) g_guest_signalled = true;
    if (g_sysMode) sysReport();
    /* Shared detailed-MPI Garnet: mark this rank EXITED first, so peers'
     * merged-replay cuts stop including it immediately (no wait on the dead). */
    pimid_noc_mark_state(PIMID_NOC_EXITED);
    /* Finalize any threads still registered */
    for (uint32_t v = 0; v < MAX_VCPUS; v++) {
        uint32_t tid = vcpuToTid[v];
        if (tid != UNINITIALIZED_CID && tid < MAX_THREADS) {
            if (!thread_initialized[tid]) continue;  // never started
            uint32_t cid = cids[tid];
            if (cid != INVALID_CID && cid != UNINITIALIZED_CID) {
                zinfo->sched->leave(procIdx, tid, cid);
            }
            SimThreadFini(tid);
        }
    }

    SimEnd();

    char msg[256];
    uint64_t totalInstrs = 0;
    for (uint32_t i = 0; i < zinfo->numCores; i++) {
        totalInstrs += zinfo->cores[i]->getInstrs();
    }
    snprintf(msg, sizeof(msg),
             "ZSim+QEMU: simulation complete. %lu total instructions, %lu phases\n",
             (unsigned long)totalInstrs, (unsigned long)zinfo->numPhases);
    qemu_plugin_outs(msg);

    if (roi_transition_count.load() > 0) {
        snprintf(msg, sizeof(msg),
                 "ZSim+QEMU ROI: %lu transitions, final state: %s\n",
                 (unsigned long)roi_transition_count.load(),
                 in_roi.load() ? "recording" : "not recording");
        qemu_plugin_outs(msg);
    }

    uint64_t oc = offload_count.load();
    if (oc > 0) {
        snprintf(msg, sizeof(msg),
                 "ZSim+QEMU co-sim: %lu offload transitions\n",
                 (unsigned long)oc);
        qemu_plugin_outs(msg);
    }
    silentReport();   // (1.14.27)
    if (g_peIsa == peisa::ISA_RV64) riscvdec::report();          // (1.14.14) rv64 coverage and unknowns
    else if (g_peIsa == peisa::ISA_AARCH64) { a64dec::report(); a64dec::diag::report(); }    // (1.14.15) aarch64 coverage and unknowns
}

/* ---- Plugin Install ---- */

extern "C" QEMU_PLUGIN_EXPORT
int qemu_plugin_install(qemu_plugin_id_t id,
                        const qemu_info_t *info,
                        int argc, char **argv) {
    pluginId = id;
    /* (1.14.14) the guest ISA from QEMU's target name. x86_64 keeps every path
     * exactly as it was; rv64 gets the RISC-V decoder, marker and syscall
     * table; (1.14.15) aarch64 gets the AArch64 ones. A target that is neither
     * is refused. */
    {
        const char* tn = info ? info->target_name : nullptr;
        if (tn && strcmp(tn, "x86_64") == 0) g_peIsa = peisa::ISA_X86_64;
        else if (tn && strcmp(tn, "riscv64") == 0) g_peIsa = peisa::ISA_RV64;
        else if (tn && strcmp(tn, "aarch64") == 0) g_peIsa = peisa::ISA_AARCH64;
        else g_peIsa = peisa::ISA_UNKNOWN;
        if (g_peIsa == peisa::ISA_UNKNOWN) {
            char m[256];
            snprintf(m, sizeof(m), "ERROR: the PE ISA this guest needs is not available in this version"
                     " (QEMU target '%s'; x86_64, riscv64 and aarch64 are)\n", tn ? tn : "?");
            qemu_plugin_outs(m);
            return -1;
        }
    }
    /* System mode: loaded by qemu-system, a guest kernel runs in the simulation (sys_mode.h). Its settings are read
     * here and nowhere in a user-mode run. */
    g_sysMode = info && info->system_emulation;
    /* (1.14.14) SE mode only: a guest kernel and the PE ISA key are refused
     * together by the launcher; the plugin refuses the combination too. */
    if (g_sysMode && !peIsX86()) {
        qemu_plugin_outs("ERROR: a guest kernel under qemu-system runs x86-64 only (the PE ISA key is SE mode only)\n");
        return -1;
    }
    if (g_sysMode) {
        std::string err;
        if (!sysLoadParams(g_sys, err)) {
            qemu_plugin_outs(("ERROR: OS mode: " + err + "\n").c_str());
            return -1;
        }
        g_sysTimed.store(!g_sys.untimedUntilRoi);
    }

    /* Parse arguments */
    uint32_t argProcIdx = 0;
    for (int i = 0; i < argc; i++) {
        char *arg = argv[i];
        if (strncmp(arg, "shmid=", 6) == 0) {
            shmId = (uint32_t)atoi(arg + 6);
            useSharedMem = true;
        } else if (strncmp(arg, "cfg=", 4) == 0) {
            cfgPath = strdup(arg + 4);
        } else if (strncmp(arg, "out=", 4) == 0) {
            outputDir = strdup(arg + 4);
        } else if (strncmp(arg, "procIdx=", 8) == 0) {
            argProcIdx = (uint32_t)atoi(arg + 8);
        }
    }

    if (!cfgPath) {
        qemu_plugin_outs("ERROR: zsim_qemu plugin requires cfg=<path> argument\n");
        return -1;
    }

    /* Default output directory */
    if (!outputDir) {
        outputDir = strdup("/tmp/zsim_qemu");
    }

    /* Ensure output directory exists */
    char mkdirCmd[512];
    snprintf(mkdirCmd, sizeof(mkdirCmd), "mkdir -p %s", outputDir);
    (void)system(mkdirCmd);

    /* Initialize vcpu->tid mapping and internal-vCPU tracking */
    for (uint32_t i = 0; i < MAX_VCPU_SLOTS; i++) {
        vcpuToTid[i] = UNINITIALIZED_CID;
        vcpu_is_internal[i] = false;
        in_zsim[i] = false;
    }
    /* 1.9.20: no tid has a known stable identity until getOrAssignTid records it */
    for (uint32_t i = 0; i < MAX_THREADS; i++) tidToVcpu[i] = UNINITIALIZED_CID;
    for (uint32_t i = 0; i < MAX_THREADS; i++) {
        cids[i] = UNINITIALIZED_CID;
    }

    /* Register vcpu init/exit BEFORE SimInit so that internal threads
     * (watchdog, contention sim) created by SimInit() get vcpu_init_cb
     * and are marked as internal vCPUs. */
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init_cb, NULL);
    qemu_plugin_register_vcpu_exit_cb(id, vcpu_exit_cb, NULL);

    /* 1.12.18: an exec-method run; a single-process one
     * (no PIMID_MPI_RANK, no thread-MPI) is priced with the cut mechanism
     * (PEMemoryInterface::singleProcCut, read by SimInit's replay instances). */
    setenv("PIMID_EXEC_CUT", "1", 1);
    /* OS mode: the simulator prices the guest as one process, an MPI program's ranks included (g_mpi_thread_mode is off
     * under a guest kernel; PEMemoryInterface::mpiThreadDetPricing and the DRAM replay read this); never in SE mode */
    if (g_sysMode) setenv("PIMID_SYSTEM_MODE", "1", 1);
    else unsetenv("PIMID_SYSTEM_MODE");
    if (argProcIdx == 0) {
        /* Primary process: create shared memory and run SimInit */
        if (useSharedMem) {
            gm_attach(shmId);
        } else {
            /* 1 GB (was 256 MB): the timing events of the cores in one phase live in this heap; a host core with a
             * 512-entry window and 16 fill buffers records several times more line requests per phase than the
             * Westmere-class window did, and 16 such cores outgrew 256 MB during the guest start-up */
            const char* gmMb = getenv("PIMID_GM_MB");   // a split host L3 (l3_cores_per_group) or more than 16 host cores need more: main.cpp sizes it
            int newShmId = gm_init(gmMb ? (size_t)atol(gmMb) << 20 : (size_t)1 << 30);
            (void)newShmId;
        }

        procIdx = 0;
        SimInit(cfgPath, outputDir, shmId);

        /* Write sentinel file so secondary processes know init is done */
        char sentinelPath[512];
        snprintf(sentinelPath, sizeof(sentinelPath), "%s/.zsim_shmid", outputDir);
        FILE* sf = fopen(sentinelPath, "w");
        if (sf) {
            fprintf(sf, "%d\n", gm_get_shmid());
            fclose(sf);
        }
    } else {
        /* Secondary process: wait for primary's sentinel, then attach */
        char sentinelPath[512];
        snprintf(sentinelPath, sizeof(sentinelPath), "%s/.zsim_shmid", outputDir);
        int attached_shmid = -1;
        for (int attempt = 0; attempt < 6000; attempt++) {  /* 60 sec max wait */
            FILE* sf = fopen(sentinelPath, "r");
            if (sf) {
                if (fscanf(sf, "%d", &attached_shmid) == 1 && attached_shmid >= 0) {
                    fclose(sf);
                    break;
                }
                fclose(sf);
            }
            usleep(10000);  /* 10ms poll */
        }
        if (attached_shmid < 0) {
            qemu_plugin_outs("ERROR: Secondary process timed out waiting for primary init\n");
            return -1;
        }

        gm_attach(attached_shmid);
        zinfo = static_cast<GlobSimInfo*>(gm_get_glob_ptr());
        procIdx = argProcIdx;
    }

    sim_initialized = true;  // mark init complete -- subsequent vCPUs are application threads

    lineBits = __builtin_ctz(zinfo->lineSize);
    procMask = ((uint64_t)procIdx) << 32;
    /* Measured DQ data: a line address is this process's guest address
     * (guest_base 0) only when no other process shares the hierarchy -- with
     * procIdx > 0 the process bits are OR-ed into it, and another process's
     * lines are not in this address space. */
    dqDataReadable = (procIdx == 0 && zinfo->numProcs == 1);
    pimidGuestReadHook = g_sysMode ? sysPluginGuestRead : pimidPluginGuestRead;   // (1.12.137); system mode: guest-physical lines
    /* the guest's NUMA layout (sys.guestMemory) is a guest kernel's: a user-mode run with it would price virtual addresses
     * as guest-physical ones */
    if (zinfo->guestMem.on && !g_sysMode) {
        qemu_plugin_outs("ERROR: the configuration lays out a guest's physical memory (sys.guestMemory, os: linux), and this QEMU "
                         "runs a user-mode program\n");
        return -1;
    }
    if (g_sysMode && zinfo->guestMem.on) sysGuestMemoryLayout();
    perProcessEndFlag = 0;

    /* Compute core-type masks for co-sim domain routing.
     *
     * Valid host cores:   OoO, InOrder  (need cache hierarchy)
     * Invalid for host:   ALU (no cache), Null (no memory modeling)
     * Valid device cores:  ALL four types (ALU, OoO, InOrder, Null)
     *
     * ALU and Null cores are always placed in the device mask.
     * All other core types (OoO, InOrder) go to the host mask.
     * (1.12.1: the Simple core is retired; "Timing" was the in-order core's
     * former name.) */
    /* Detect any OOO core -> enable x86 decode of TBs into DynUops so the OOO
     * engine runs its real dataflow pipeline instead of the synthetic path. */
    g_ooo_decode_disabled = (getenv("PIMID_OOO_NODECODE") != nullptr);
    g_ooo_dump = (getenv("PIMID_OOO_DUMP") != nullptr);
    g_ooo_nobranch = (getenv("PIMID_OOO_NOBRANCH") != nullptr);
    g_inorder_nobranch = (getenv("PIMID_INORDER_NOBRANCH") != nullptr);
    for (uint32_t i = 0; i < zinfo->numCores; i++) {
        if (!zinfo->cores[i]) continue;
        if (zinfo->cores[i]->asOOOCore()) g_ooo_present = true;
        if (zinfo->cores[i]->asInOrderCore()) g_inorder_present = true;
    }
    /* 1.11.15 (audit): decode ALWAYS -- the instruction-class census
     * (1.11.10) needs it, and gating it on OOO/InOrder presence left the
     * census identically zero on alu/simple/null cores, i.e. on the default
     * device element and most of the corpus: the counted mix silently fell
     * back to fractions and the FP-without-FPU report could never fire.
     * ALU/simple-core timing is untouched ON DEFAULTS: they consume instrs
     * and bytes (identical in the decoded BblInfo), plus nFp for the 1.11.11
     * soft-float charge -- which was dead code while the census was zero, so
     * a config with pim.pe.floating_point=false AND fp_emulation_cycles>0
     * reports different (more honest) cycles from 1.11.15 on. With the
     * default fpEmulCycles=0 the charge stays inert and timing is
     * bit-identical. The cost is decode work at translation time, once per
     * basic block. PIMID_NODECODE=1 restores the old gating as an escape
     * hatch (value-checked: PIMID_NODECODE=0 means decode-always). */
    const char* nodecode_env = getenv("PIMID_NODECODE");
    /* 1.11.43 (make the in-order legacy path honest
     * WITH decode). PIMID_INORDER_NODECODE used to control TWO unrelated
     * things: the core's timing model (legacy IPC=1 vs decoded pipeline) AND
     * this decoder gate. The interlock made the legacy path's mix counting
     * and soft-float charge structurally inert -- every BblInfo arrived with
     * zero class counts, so mixAdd() added zeros and the 1.11.11 FP charge
     * (added to that path deliberately) never once executed with nonzero
     * input. The env now selects the TIMING PATH ONLY; classification stays
     * on, so the legacy path counts a real mix and the FP charge is live.
     * With fp_emulation_cycles = 0 (default) legacy timing remains
     * byte-identical: the mix counters do not feed timing.
     * The OOO escape is unchanged -- an OOO core cannot execute without
     * uops, so its decode kill-switch is genuinely about decode. */
    /* 1.11.44: the in-order NODECODE escape hatch is deleted;
     * decode is unconditional for in-order. Only OOO retains a kill-switch,
     * because an OOO core genuinely cannot execute without uops and the
     * switch exists for decoder-fault triage, not as a timing mode. */
    (void)nodecode_env;
    g_decode_enabled = !(g_ooo_present && g_ooo_decode_disabled);
    if (g_ooo_present) {
        info("[ZSim] OOO core present: x86 decode -> DynUops enabled (real out-of-order path)%s",
             g_ooo_decode_disabled ? " [DISABLED via PIMID_OOO_NODECODE]" : "");
    }
    if (g_inorder_present) {
        info("[ZSim] In-order core present: x86 decode -> DynUops enabled (real in-order scoreboard)%s",
             "");
    }

    host_mask.resize(zinfo->numCores, false);
    device_mask.resize(zinfo->numCores, false);
    g_cacheDevice.resize(zinfo->numCores, false);
    for (uint32_t i = 0; i < zinfo->numCores; i++) {
        if (dynamic_cast<ALUCore*>(zinfo->cores[i])) {
            device_mask[i] = true;
        } else if (dynamic_cast<NullCore*>(zinfo->cores[i])) {
            device_mask[i] = true;
        } else if (pimidDeviceNodeCore(i)) {
            /* (1.12.287): an in-order / out-of-order core of a device node is a device element (it used to be counted
             * as a host core, and the co-simulation then ran as a host-only run without an offload) */
            device_mask[i] = true;
            g_cacheDevice[i] = true;
            zinfo->cores[i]->pimidCacheDevice = true;
        } else {
            /* OoO, InOrder -- valid host cores */
            host_mask[i] = true;
        }
    }
    {
        uint32_t nc = 0;
        for (uint32_t i = 0; i < zinfo->numCores; i++) if (g_cacheDevice[i]) nc++;
        if (nc) info("[ZSim] %u in-order / out-of-order core(s) of the device node are device elements: their caches drain to "
                     "the device's memory interfaces and they run the offloaded kernel [(1.12.287)]", nc);
    }

    /* 1.9.20: ascending list of device PEs + per-PE ownership, for the
     * deterministic rank->PE homes assigned in deviceMaskFor(). */
    device_core_list.clear();
    for (uint32_t i = 0; i < zinfo->numCores; i++) {
        if (device_mask[i]) device_core_list.push_back(i);
    }
    device_home_owner.assign(device_core_list.size(), UNINITIALIZED_CID);
    device_home_mask.resize(MAX_THREADS);
    if (getenv("PIMID_NO_PE_PIN") && atoi(getenv("PIMID_NO_PE_PIN")) != 0) {
        g_pin_device_homes = false;
        info("[ZSim] PE and host-core pinning DISABLED via PIMID_NO_PE_PIN "
             "(threads take cores in the scheduler's order)");
    } else if (!device_core_list.empty()) {
        info("[ZSim] 1.9.20 PE pinning active: %lu device PEs, thread home = "
             "vcpu_index %% %lu (fixed placement; every mode since (1.12.76))",
             (unsigned long)device_core_list.size(),
             (unsigned long)device_core_list.size());
    }

    bool has_device = false;
    for (auto b : device_mask) if (b) { has_device = true; break; }
    /* host homes ((1.12.76)): set below, after the ALU/Null-only promotion */
    bool has_host = false;
    for (auto b : host_mask) if (b) { has_host = true; break; }

    if (!has_device) {
        /* Non-cosim mode -- no ALU/Null cores found.
         * Place all cores in host mask (unchanged behavior). */
        for (uint32_t i = 0; i < zinfo->numCores; i++) {
            host_mask[i] = true;
        }
    } else if (!has_host) {
        /* ALU/Null-only config (e.g. PUM/PNM exploration).
         * Promote device cores to host so QEMU can execute on them. */
        for (uint32_t i = 0; i < zinfo->numCores; i++) {
            if (device_mask[i]) host_mask[i] = true;
        }
        info("[ZSim] ALU/Null-only config: all device cores promoted to host for QEMU execution");
    }

    /* (1.12.76): host homes (hostMaskFor), over the final host mask */
    host_core_list.clear();
    for (uint32_t i = 0; i < zinfo->numCores; i++) if (host_mask[i]) host_core_list.push_back(i);
    host_home_owner.assign(host_core_list.size(), UNINITIALIZED_CID);
    host_home_mask.resize(MAX_THREADS);

    /* Initialize co-sim thread state */
    for (uint32_t i = 0; i < MAX_THREADS; i++) {
        thread_initialized[i] = false;
        thread_domain[i].store(DOMAIN_HOST);
    }

    /* Count host vs device cores for reporting */
    uint32_t nHostCores = 0, nDeviceCores = 0;
    for (uint32_t i = 0; i < zinfo->numCores; i++) {
        if (host_mask[i]) nHostCores++;
        if (device_mask[i]) nDeviceCores++;
    }

    /* Co-sim = a real host AND a real device are both present. Then the ROI
     * IS the offload region: any ordinary workload's kernel executes on the
     * device, its out-of-ROI code on the host. No special cosim workloads. */
    g_cosim_mode = (nHostCores > 0 && nDeviceCores > 0 && nDeviceCores < zinfo->numCores);
    if (g_cosim_mode) {
        info("[ZSim] Co-sim mode: ROI = offload region (host runs out-of-ROI code, device runs the kernel)");
    }
    /* (1.12.288): an in-order / out-of-order device element of a co-simulation with two clocks counts its cycles on the device's
     * clock and advances the device's phase per phase (core.h, pimidDevClock), as a compute unit does. */
    if (g_cosim_mode && !getenv("PIMID_COSIM_NO_OFFLOAD")) {
        uint32_t nc = 0;
        for (uint32_t i = 0; i < zinfo->numCores; i++) if (g_cacheDevice[i]) nc++;
        uint32_t fHost = 0, fDev = 0;
        for (uint32_t n = 0; n < zinfo->nodeMap.numNodes && n < 16; n++) {
            if (zinfo->nodeMap.nodes[n].role == 0 && !fHost) fHost = zinfo->nodeMap.nodes[n].freqMHz;
            if (zinfo->nodeMap.nodes[n].role != 0 && !fDev) fDev = zinfo->nodeMap.nodes[n].freqMHz;
        }
        if (nc && pimidClkScaled()) {
            for (uint32_t i = 0; i < zinfo->numCores; i++) if (g_cacheDevice[i]) zinfo->cores[i]->pimidSetDevClock();
            info("[ZSim] %u in-order / out-of-order device element(s) count their cycles on the device's clock (%u MHz; the host's "
                 "is %u MHz): %u of their cycles per phase, no weave events (their caches and memory interfaces produce no timing "
                 "records) [(1.12.288)]", nc, fDev, fHost, pimidPlDev());
        } else if (nc && fHost && fDev && fHost != fDev) {
            panic("[ZSim] co-simulation with in-order / out-of-order device elements at %u MHz and a host at %u MHz without "
                  "per-clock-domain phases: these elements would compute at the host's rate [(1.12.288)]", fDev, fHost);
        }
    }

    /* Thread-based MPI rank emulation: resolved once, before any guest code
     * (and therefore any magic op) can run. See g_mpi_thread_mode decl. */
    {
        const char* mpi_ranks_env = getenv("PIMID_MPI_RANKS");
        /* system mode: PIMID's MPI model applies only inside PE launches; a host-side message-passing program's ranks
         * are ordinary guest threads (or processes) that the guest kernel schedules, so the thread-MPI emulation (its
         * message pricing, rank order, cut rules and last-rank ROI end) is off: the program's own ROI markers start and
         * end the region (rank 0's roi_end), as in a shared-memory run */
        g_mpi_thread_mode = (mpi_ranks_env && atoi(mpi_ranks_env) > 1 &&
                             !getenv("PIMID_MPI_RANK") && !g_sysMode);
        g_spCut = PEMemoryInterface::singleProcCut();   // 1.12.18
        /* 1.11.19: remember the rank count.
         * 1.11.62: the flush no longer slices by it -- each rank
         * walks the caches at its own arrival and charges the delta that walk
         * finds, so the count is now only the expected walker count in the
         * flush log (see chargeCoherenceFlush). */
        int nr = mpi_ranks_env ? atoi(mpi_ranks_env) : 1;
        g_mpi_rank_count = (nr > 0) ? (uint32_t)nr : 1u;
    }
    if (g_mpi_thread_mode) {
        info("[ZSim] MPI: emulated ranks in-process (deterministic serial weave)");
    }
    if (uop_line::lineOn() && zinfo->garnetNetwork && zinfo->dramReplay)   // (1.14.72)
        zinfo->garnetNetwork->setNetDoneFn([](uint32_t pe, uint64_t tag, double meas, double chg) { zinfo->dramReplay->lineNetDone(pe, tag, meas, chg); });
    /* (1.12.76): a futex wait leaves its core at once. ZSim kept a thread in a
     * syscall on its core ("fake leave") and its watchdog turned the leave into a
     * real one after a stall measured in host time; every shared-memory run had
     * futex blacklisted that way after its first stall. Since (1.12.126) thread-MPI
     * runs do the same (their mailbox waits are still timed by the transport);
     * process-mode MPI ranks keep the old path. */
    if (!getenv("PIMID_MPI_RANK")) {
        zinfo->sched->markBlockingSyscall(procIdx, kFutexWaitSynthPc);   // futex WAIT-class ops
        zinfo->sched->markBlockingSyscall(procIdx, 0x1000 + 449);        // futex_waitv
        zinfo->sched->markBlockingSyscall(procIdx, kTimedWaitSynthPc);   // (1.12.284): the other timed waits on simulated time
        info("[ZSim] futex waits leave the core at once (futex WAIT-class ops, futex_waitv) [(1.12.76)]");
        /* (1.12.123): fixed thread order. One core runs at a time; the cores take
         * their turns in the order of their clocks (the global phase axis; the
         * lower id first on a tie), a thread that joins during a turn (woken,
         * created, moved to the device) takes its place in that order within
         * the same phase, a turn ends only when each thread it woke, created,
         * moved or handed a core has joined and each thread it put to sleep is
         * queued in the kernel, and threads waiting for a core are queued by phase
         * and id. Only a futex wait that sleeps gives up the turn early. The
         * simulated time comes from the model as before; the order in which the
         * threads touch shared state no longer comes from the host. */
        zinfo->sched->setFixedOrder();
        g_twOnPhase = twOnPhase; g_twEarliest = twEarliestPhase; g_twFree = twFreeAll; g_twEnabled = true;   // (1.12.284)
        g_detTurnStart = []() {
            while (g_termHold && !g_termStatsWritten) usleep(5);   // (1.12.180): the simulation is ending: the statistics are written first
            if (detActive()) detSettle();
        };
        g_detBeforeLeave = [](uint32_t tid) {
            if (detActive()) detSettle((tid < MAX_THREADS && g_detCredit[tid].load()) ? 1 : 0);
        };
        if (!g_mpi_thread_mode) {
            g_detClockOf = [](uint32_t cid) -> uint64_t {
                return (cid < zinfo->numCores && zinfo->cores[cid]) ? zinfo->cores[cid]->lockClock() : 0;
            };
            info("[ZSim] fixed thread order: one core at a time, turns of at most %lu cycles by clock (shared-memory runs) [(1.12.123)]", (unsigned long)kDetTurnCycles);
            g_detQ = kDetTurnCycles;
        } else {
            /* (1.12.126): thread-MPI ranks keep zsim's own turn order -- one rank at a time,
             * a whole phase each, in the order of the seeded shuffle drawn at every
             * phase end -- made repeatable: a rank that joins mid-phase (woken, its
             * message arrived) takes its place by its position in that shuffle, and
             * a turn passes on only once the ranks it woke have joined and the ranks
             * it put to sleep are queued in the kernel (as above). The ranks' clocks
             * stay where the transport puts them (send stamps, rendezvous arrivals,
             * the frozen-clock comm window), so the timing model is unchanged; the
             * order of the ranks' turns, and with it which message a receive takes
             * first and the order of the contention reservations, no longer comes
             * from the host. Turns by clock are not used here: they change the
             * interleaving the transport was calibrated with (in-order and
             * out-of-order rank cores ran up to 60% longer). */
            g_detClockMode = false;
            for (uint32_t i = 0; i < MAX_THREADS; i++) g_detShufKey[i] = (1ull << 32) + i;
            g_detClockOf = [](uint32_t cid) -> uint64_t { return cid < MAX_THREADS ? g_detShufKey[cid] : cid; };
            g_detQ = 0;
            info("[ZSim] fixed rank order: one rank at a time, a phase each, in the seeded shuffle order (thread-MPI) [(1.12.126)]");
        }
    }
    {   /* 1.12.18 (model the lock word): simulation.lock_sync, default on;
         * never under thread-MPI (see lockRmw) */
        const char* ls = getenv("PIMID_LOCK_SYNC");
        const bool on = !(ls && atoi(ls) == 0);
        g_lockSync = on && !g_mpi_thread_mode;
        info("[ZSim] lock-word sync (simulation.lock_sync): %s", g_lockSync ? "on" : (on ? "off (thread-MPI)" : "off"));
    }
    {   /* simulation.roi_start (PIMID_ROI_START): cold (the default) | warm; simulation.warm_instructions
         * (PIMID_WARM_INSTRUCTIONS): warm, OS mode's untimed phase or SE mode's pre-ROI fast phase (1.13.3): only its last N
         * instructions (0: all). A warm SE-mode
         * run prints nothing here: it is the run as it always was. */
        const char* rs = getenv("PIMID_ROI_START");
        if (rs && strcmp(rs, "cold") && strcmp(rs, "warm")) panic("PIMID_ROI_START must be cold or warm (got %s)", rs);
        g_roiCold = !(rs && !strcmp(rs, "warm"));
        const char* wi = getenv("PIMID_WARM_INSTRUCTIONS");
        g_warmInsns = wi ? strtoull(wi, nullptr, 10) : 0;
        g_sysWarmOn = g_sysMode && !g_roiCold;
        /* (1.13.3) simulation.pre_roi (PIMID_PRE_ROI): fast (pimid's default) | detailed (also when unset). SE mode only (OS mode is untimed before
         * its ROI), and only for a program that carries the ROI markers (PIMID_ROI_EXPECTED, the front-end's scan): the
         * fast phase ends at the ROI baseline, which a program without them never reaches. */
        const char* pr = getenv("PIMID_PRE_ROI");
        if (pr && strcmp(pr, "fast") && strcmp(pr, "detailed")) panic("PIMID_PRE_ROI must be fast or detailed (got %s)", pr);
        if (pr && !strcmp(pr, "fast")) {
            if (g_sysMode) {   // info() is a braced macro: every branch braced
                info("[ZSim] pre-ROI (simulation.pre_roi): fast is SE mode's; OS mode is untimed before its ROI as always");
            } else if (!getenv("PIMID_ROI_EXPECTED")) {
                info("[ZSim] pre-ROI (simulation.pre_roi): fast, but the program carries no ROI markers: the whole run is detailed");
            } else {
                g_ffPreRoi = true;
                if (const char* c = getenv("PIMID_PRE_ROI_CPI")) {   // simulation.pre_roi_cpi (core.h g_ffCpi; default 2)
                    char* e = nullptr; const long v = strtol(c, &e, 10);
                    if (!*c || *e || v < 1 || v > 64) panic("PIMID_PRE_ROI_CPI must be a whole number from 1 to 64 (got %s)", c);
                    g_ffCpi = (uint32_t)v;
                }
                info("[ZSim] pre-ROI (simulation.pre_roi): fast -- until the ROI baseline each instruction costs %u cycle%s "
                     "(simulation.pre_roi_cpi) and no access is timed%s", g_ffCpi, g_ffCpi == 1 ? "" : "s",
                     g_roiCold ? "" : "; the caches and branch predictors are warmed functionally (roi_start: warm)");
            }
        }
        if (g_roiCold) {
            info("[ZSim] region start (simulation.roi_start): cold -- at the ROI baseline the caches, prefetchers, branch predictors%s, "
                 "DRAM row buffers, controller queues and measured latencies are as if nothing had run before the region",
                 g_sysMode ? ", TLBs" : "");
        } else if (g_sysMode) {
            const std::string w = g_warmInsns ? "last " + std::to_string(g_warmInsns) + " instructions" : std::string("instructions");
            info("[ZSim] region start (simulation.roi_start): warm -- the untimed phase's %s feed the caches, TLBs and branch "
                 "predictors functionally", w.c_str());
        }
    }
    rtInit();   // 1.12.18: PIM runtime primitives (simulation.pim_runtime -> PIMID_PIM_RUNTIME)
    g_cosim_trace = (getenv("PIMID_COSIM_TRACE") != nullptr);
    if (g_cosim_trace) {
        info("[ZSim] Co-sim thread-lifecycle trace enabled (PIMID_COSIM_TRACE)");
    }
    g_cosim_no_offload = (getenv("PIMID_COSIM_NO_OFFLOAD") != nullptr);
    if (g_cosim_no_offload) {
        info("[ZSim] NO_OFFLOAD baseline: ROI/WORK markers are stat-only "
             "(no device migration, no transfer charged; host-only run)");
    }

    char msg[512];
    snprintf(msg, sizeof(msg),
             "ZSim+QEMU plugin loaded: %u cores (%u host, %u device), %u MHz, phase=%u\n"
             "  Config: %s\n  Output: %s\n",
             zinfo->numCores, nHostCores, nDeviceCores,
             zinfo->freqMHz, zinfo->phaseLength,
             cfgPath, outputDir);
    qemu_plugin_outs(msg);

    /* Register remaining QEMU callbacks (vcpu_init/exit already registered above) */
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans_cb, NULL);
    qemu_plugin_register_vcpu_syscall_cb(id, syscall_cb, NULL);
    qemu_plugin_register_vcpu_syscall_ret_cb(id, syscall_ret_cb, NULL);   /* 1.12.17: MAP_STACK mappings */
    g_guestCpus = zinfo->numCores;   /* (1.12.107): the guest's processor queries (guestCpuSyscallFilter) */
    g_guestPinned = getenv("PIMID_GUEST_PINNED_FILES") != nullptr;   /* (1.12.285): a pinned sysroot is in use */
    qemu_plugin_register_vcpu_syscall_filter_cb(id, guestCpuSyscallFilter, NULL);
    /* (1.12.157): PIMID seeds the guest (-seed); QEMU answers the guest's getrandom() from that seed only with
     * external/qemu-patches/0005, which exports this flag (without it the host answered, and glibc's malloc
     * stores a getrandom() value in every freed chunk, memory the DQ data statistics read) */
    if (!g_sysMode && !dlsym(RTLD_DEFAULT, "qemu_getrandom_seeded"))   // system mode: the guest kernel answers getrandom()
        panic("this QEMU lacks external/qemu-patches/0005-linux-user-seeded-getrandom.patch (docs/build.md): "
              "the guest's getrandom() would come from the host");
    if (g_sysMode) {
        /* the guest clock (QEMU patch 0009), halted CPUs, interrupt and exception deliveries */
        g_sysClockAdvance = (void (*)(int64_t))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_clock_advance");
        g_sysClockRelease = (void (*)())dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_clock_release");
        g_sysClockStat = (int64_t (*)(int))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_clock_stat");
        /* repeatable runs (QEMU patch 0010): the clock owned from the VM start, the wake hook, parked callbacks */
        g_sysClockOwn = (void (*)())dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_clock_own");
        g_sysWakeHook = (void (*)(void (*)(unsigned int)))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_wake_hook");
        g_sysPark = (int (*)(int))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_vcpu_park");
        g_sysRestart = (void (*)(int))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_vcpu_restart");
        g_sysStopping = (int (*)())dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_vcpu_stopping");
        g_sysExclusive = (int (*)())dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_vcpu_exclusive");
        g_sysDetStat = (int64_t (*)(int))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_det_stat");
        g_sysTimeSource = (void (*)(int64_t (*)(unsigned int)))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_time_source");
        g_sysDet = g_sysClockAdvance && g_sysClockOwn && g_sysWakeHook && g_sysPark && g_sysRestart && g_sysStopping &&
                   g_sysExclusive && g_sysDetStat && g_sysTimeSource;
        if (g_sysDet) {
            g_sysClockOwn();
            g_sysWakeHook(sysWake);
            g_sysTimeSource(sysOwnNs);
        }
        /* the guest CPUs' cores (the out-of-order and in-order cores outside a device node) keep elapsed time
         * (Core::pimidSetElapsedClock) */
        for (uint32_t c = 0; c < zinfo->numCores; c++) {
            Core* co = zinfo->cores[c];
            if (co && !co->pimidDeviceGrid() && !pimidDeviceNodeCore(c)) co->pimidSetElapsedClock();
        }
        /* the PE device (QEMU patch 0011): which vCPUs are its PEs, its launches and ends */
        g_sysPeIndexFn = (int (*)(unsigned int))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_pe_index");
        if (auto peHooks = (void (*)(void (*)(int, unsigned, unsigned, unsigned, uint64_t),
                                     void (*)(unsigned, unsigned, unsigned, uint64_t)))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_pe_hooks"))
            peHooks(sysPeLaunch, sysPeExit);
        /* replayable page faults (QEMU patch 0013): a PE's stall and its replay */
        if (auto pfHooks = (void (*)(void (*)(unsigned, unsigned, uint64_t, uint32_t), void (*)(int, unsigned, unsigned)))
                dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_pe_fault_hooks"))
            pfHooks(sysPeFault, sysPeReplay);
        /* a fault that ends a launch: its running PEs stop at a point the simulation fixes (QEMU patch 0013) */
        g_sysPeStopFn = (void (*)(unsigned))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_pe_stop");
        if (auto stopHook = (void (*)(bool (*)(unsigned, unsigned)))dlsym(RTLD_DEFAULT, "qemu_plugin_pimid_pe_stop_hook"))
            if (g_sysPeStopFn) stopHook(sysPeStopHook);
        qemu_plugin_register_vcpu_idle_cb(id, sysIdle, NULL);
        OOOCore::wrongPathXlate = sysWrongPathXlate;   // wrong-path fetches at guest-physical addresses
        if (g_sysDet) qemu_plugin_register_vcpu_resume_cb(id, sysResume, NULL);
        qemu_plugin_register_vcpu_discon_cb(id, (enum qemu_plugin_discon_type)(QEMU_PLUGIN_DISCON_INTERRUPT | QEMU_PLUGIN_DISCON_EXCEPTION),
                                            sysDiscontinuity, NULL);
        for (uint32_t v = 0; v < MAX_VCPUS; v++) g_sysCpu[v].la57 = 0xff;
        if (g_sys.tlbOn) {
            g_sysTlb = new SysTlb[MAX_VCPU_SLOTS];
            if (g_sys.tlbGuestPageSize && !g_sys.tlbReadLeafEntry) {
                warn("tlb.guest_page_size needs tlb.read_leaf_entry, which is off (the page's size is read with its leaf entry): every user page counts as 4 KB");
                g_sys.tlbGuestPageSize = false;
            }
            for (uint32_t v = 0; v < MAX_VCPUS; v++) {
                g_sysTlb[v].init(g_sys);
                if (g_sys.tlbGuestPageSize) g_sysTlb[v].setLeafBits(sysLeafBits, v);   // (1.14.27)
            }
        }
        /* REP strings on the out-of-order cores: their line accesses hold the queues, paced; the DRAM replay's gate
         * holds the core's clock for them */
        uint32_t nOoo = 0;
        for (uint32_t i = 0; i < zinfo->numCores; i++) {
            OOOCore* oc = zinfo->cores[i] ? zinfo->cores[i]->asOOOCore() : nullptr;
            if (oc) { oc->setRepStringModel(g_sys.repFillsInFlight, g_sys.repPaceCycles, g_sys.repThrottle); nOoo++; }
        }
        DramEpochReplay::setRepThrottle(g_sys.repThrottle);
        char sm[768];
        snprintf(sm, sizeof(sm), "[system] system-mode QEMU: the guest kernel runs inside the simulation, one simulated core per guest CPU"
                 " (%u cores, %u out-of-order); guest clock %s\n", zinfo->numCores, nOoo,
                 g_sysClockAdvance ? "follows simulated time" : "on host time (this QEMU lacks the plugin clock of external/qemu-patches/0009)");
        qemu_plugin_outs(sm);
        if (const char* mr = getenv("PIMID_MPI_RANKS")) {
            if (atoi(mr) > 1) {
                snprintf(sm, sizeof(sm), "[system] message passing: the program's %d ranks run as ordinary guest threads under the guest"
                         " kernel; PIMID's MPI model does not price their messages. Each rank may mark its region: the ROI runs from"
                         " the first roi_begin to the roi_end that closes the last open one. Ranks as guest processes: the guest's"
                         " MPICH (os_config.mpi_runtime: mpich).\n", atoi(mr));
                qemu_plugin_outs(sm);
                g_sysMpiNotice = true;
                g_sysMpiProcs = (uint32_t)atoi(mr);
            }
        }
        if (const char* mp = getenv("PIMID_SYS_MPI_PROCS")) {   // the guest runner's --mpiexec N
            if (atoi(mp) > 0) g_sysMpiProcs = (uint32_t)atoi(mp);
            if (atoi(mp) > 0) {
                snprintf(sm, sizeof(sm), "[system] message passing: the program runs as %u processes, started by MPICH's mpiexec in the"
                         " guest; their messages go through the guest's shared memory, timed as the guest's own execution. Each process"
                         " may mark its region: the ROI runs from the first roi_begin to the roi_end that closes the last open one.\n",
                         g_sysMpiProcs);
                qemu_plugin_outs(sm);
            }
        }
        if (g_sysDet) {
            char tt[160];   // the untimed turn: a number of instructions, or adaptive (run.untimed_turn_insns 0)
            if (g_sys.untimedTurnInsns) snprintf(tt, sizeof(tt), "turns of %lu instructions", (unsigned long)g_sys.untimedTurnInsns);
            else snprintf(tt, sizeof(tt), "adaptive turns of %lu instructions (%lu while the guest boots without a snapshot)",
                          (unsigned long)g_sys.untimedTurnRun, (unsigned long)g_sys.untimedTurnBoot);
            snprintf(sm, sizeof(sm), "[system] repeatable: the guest clock is the simulation's from the VM start (seeded with the snapshot's);"
                     " untimed phase one CPU at a time, %s (a spin-wait hint ends one), %lu ps of guest time per"
                     " instruction; timed phase in the"
                     " fixed thread order, every wake of a halted CPU announced to it; the guest's time stamp counter reads its CPU's own"
                     " simulated time at the instruction; inside the ROI the guest clock, and so every timer, steps once per phase"
                     " (%.3f us = %u cycles at %u MHz, os_config.phase_ns)\n",
                     tt, (unsigned long)g_sys.untimedPsPerInsn,
                     zinfo->freqMHz ? (double)zinfo->phaseLength / zinfo->freqMHz : 0.0, (unsigned)zinfo->phaseLength,
                     (unsigned)zinfo->freqMHz);
        } else {
            snprintf(sm, sizeof(sm), "[system] WARNING: not repeatable: this QEMU lacks external/qemu-patches/0010 (the guest clock follows host"
                     " time until the first ROI, and the guest CPUs' interleaving follows the host)\n");
        }
        qemu_plugin_outs(sm);
        {   /* (1.14.0) wake.cost time: the wake cost is a time, the profile's cycles at its clock; at the host's clock here */
            std::string werr;
            if (!sysWakeSetup(g_sys, zinfo->freqMHz, werr)) {
                qemu_plugin_outs(("ERROR: OS mode: " + werr + "\n").c_str());
                return -1;
            }
        }
        for (const std::string& l : sysParamsText(g_sys)) qemu_plugin_outs((l + "\n").c_str());
    }
    if (!g_sysMode) {   // user mode: the guest's processor queries (system mode: the guest kernel's own CPUs)
        char gm[256];
        snprintf(gm, sizeof(gm), "[guest] processors: the guest sees %u (0-%u, the simulated cores) in sched_getaffinity and"
                 " /sys/devices/system/cpu, not the host's [(1.12.107)]\n", g_guestCpus, g_guestCpus ? g_guestCpus - 1 : 0);
        qemu_plugin_outs(gm);
    }
    qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);

    return 0;
}

/* PIMID 1.11.90: component version stamp. The loader in src/main.cpp reads
 * the "@(#)PIMID_COMPONENT" string from this file and refuses a component
 * whose version differs from the binary's (see locatePimidComponent). */
#ifndef PIMID_VERSION
#error "PIMID_VERSION must be defined for the component version stamp"
#endif
extern "C" __attribute__((visibility("default"), used))
const char zsim_qemu_component_stamp[] = "@(#)PIMID_COMPONENT libzsim_qemu.so " PIMID_VERSION;
extern "C" __attribute__((visibility("default")))
const char* zsim_qemu_component_version(void) { return PIMID_VERSION; }

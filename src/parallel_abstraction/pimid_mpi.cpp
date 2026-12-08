/**
 * pimid_mpi.cpp -- Multi-process MPI implementation for PIMID.
 *
 * Replaces the previous pthread-mailbox implementation. Each MPI rank now
 * runs as a separate process, with PIMID itself as the launcher (no mpirun
 * dependency). Inter-rank messaging uses POSIX shared memory + pshared
 * mutex/condvar, so workloads parallelize across host pCPUs (the previous
 * in-process design serialized under qemu-user's TCG core lock).
 *
 * Process-level rank assignment is via env vars set by the PIMID launcher:
 *   PIMID_MPI_RANKS  -- total rank count (required, set by launcher)
 *   PIMID_MPI_RANK   -- this process's rank id (0..N-1, set by launcher)
 *   PIMID_MPI_SHM    -- name of the POSIX shm object backing the mailboxes
 *                      (optional; defaults to /pimid_mpi_<pid_of_rank0>)
 *
 * Workloads that never call MPI symbols simply ignore all of this -- each
 * rank runs independently. Workloads that DO call MPI get a working
 * cross-process shm transport, with magic-op latency injection unchanged.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "parallel_abstraction/pimid_mpi.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <cerrno>
#include <vector>
#include <deque>

/* ---- ZSim/QEMU magic ops (only effective under instrumentation) ---- */

#define COMPILER_BARRIER() { __asm__ __volatile__("" ::: "memory"); }

/* (1.14.14) the spin-wait hint: `pause` on x86-64, a compiler barrier elsewhere.
 * (1.14.14) RISC-V uses Zihintpause's PAUSE (0x0100000F), the ISA's own
 * spin-wait hint: QEMU executes it as a no-op, and the decoder treats it as a
 * NOP, as it treats x86's PAUSE, so a spin loop costs the same on both ISAs
 * instead of a serializing FENCE. Written as a word so it assembles with the
 * baseline -march (Zihintpause is a hint the hardware may ignore). */
#if defined(__x86_64__)
#define PIMID_CPU_RELAX() __asm__ __volatile__("pause")
#elif defined(__riscv)
#define PIMID_CPU_RELAX() __asm__ __volatile__(".4byte 0x0100000F")   /* pause */
#elif defined(__aarch64__)
/* (1.14.15) AArch64 uses YIELD, the ISA's own spin-wait hint. QEMU executes
 * it as a no-op and the decoder classifies it as a NOP, as it classifies
 * x86's PAUSE and RISC-V's Zihintpause PAUSE. */
#define PIMID_CPU_RELAX() __asm__ __volatile__("yield")
#else
#define PIMID_CPU_RELAX() __asm__ __volatile__("" ::: "memory")
#endif

#define ZSIM_MAGIC_OP_MPI_REGISTER  2048
#define ZSIM_MAGIC_OP_MPI_SEND      2049
#define ZSIM_MAGIC_OP_MPI_RECV      2050
#define ZSIM_MAGIC_OP_MPI_BARRIER   2051
/* Comm-window bracket: while open, the plugin keeps this rank's core ATTACHED
 * across the transport's polling sleeps (no syscallLeave) and does NOT count
 * the transport's own instructions, so post-comm compute is counted and the
 * reported cycle/instr totals are deterministic (wall-clock poll invisible). */
#define ZSIM_MAGIC_OP_MPI_COMM_BEGIN 2055
#define ZSIM_MAGIC_OP_MPI_COMM_END   2056
/* Phase-2 cross-rank NoC contention: after the sender computes its contention
 * wait against the shared occupancy table, it emits this op so the plugin
 * charges the wait as idle CYCLES on the sender's core (the shared outbound
 * link to the destination was busy). The same wait is also stamped onto the
 * message so the receiver's rendezvous arrival accounts for it. */
#define ZSIM_MAGIC_OP_MPI_CONTEND    2057
#define ZSIM_MAGIC_OP_MPI_TIME       2058  /* plugin -> params.sim_now */
#define ZSIM_MAGIC_OP_MPI_ADVANCE    2059  /* core clock -> params.sim_send_time */
#define ZSIM_MAGIC_OP_MPI_WAIT_PEER  2068  /* thread mode: this rank blocks on a peer (inside its comm bracket) */

struct __attribute__((aligned(64))) PimidMpiParams {
    uint32_t src_pe;
    uint32_t dst_pe;
    uint64_t msg_size;
    uint64_t msg_id;
    /* sim-time rendezvous (1.2.3): plugin writes the rank's current simulated
     * time into sim_now on MPI_SEND so the sender can stamp the message; the
     * receiver copies the message's stamp into sim_send_time before MPI_RECV so
     * the plugin can advance the receiver's clock to the deterministic arrival
     * time (send_time + latency) instead of the wall-clock poll duration. */
    uint64_t sim_now;
    uint64_t sim_send_time;
    /* Cross-rank shared-link queueing wait (cycles), computed by libpimid_mpi
     * against the shared occupancy table. On SEND this is charged to the
     * sender's core (MPI_CONTEND); on RECV it is added to the rendezvous
     * arrival = sim_send_time + sim_contend_wait + hierLat + nocLat. */
    uint64_t sim_contend_wait;
    /* Filled by the plugin on SEND: the real per-message NoC cost (Garnet RTT)
     * used as the occupancy reservation duration -- NOT a magic flit constant. */
    uint64_t noc_lat;
    /* Filled by the plugin on SEND: 1 if the NoC model is the cycle-accurate
     * (detailed) Garnet, 0 for analytical/simple (or a native run with no
     * plugin). Cross-rank contention is applied ONLY when this is 1, so the
     * analytical model -- the single intentional approximation -- skips it. */
    uint32_t noc_detailed;
    /* 1.9.27: clock domain of sim_now, in MHz. Ranks exchange timestamps as
     * CYCLE counts, comparable only if both clocks tick at the same rate;
     * carrying the rate lets the consumer convert. Uses the former padding
     * word, so the layout is unchanged. 0 = unknown -> same-domain. */
    uint32_t sim_now_freq_mhz;
    /* (1.13.2) thread mode: what a SEND / RECV marker is (MF_*, the one-copy transport); the plugin's flags */
    uint32_t flags;
    uint32_t pad_;
};

static thread_local PimidMpiParams tl_mpi_params;

static inline void zsim_magic_op(uint64_t op) {
#ifdef __x86_64__
    COMPILER_BARRIER();
#ifdef PIMID_FULL_SYSTEM
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"(op), "d"(&tl_mpi_params) : "memory");
#else
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"(op));
#endif
    COMPILER_BARRIER();
#elif defined(__riscv) && __riscv_xlen == 64
    /* (1.14.14) the marker is the HINT `addi x0, t0, 0`, with the op code in
     * t0 (t1 carries the parameter block when the build passes one), as
     * %rcx/%rdx on x86-64; see external/zsim/src/pe_isa.h.
     * (1.14.14) the asm writes t0 and t1 itself: a fixed register variable
     * initialised from a constant was not materialized at every inlined site. */
    COMPILER_BARRIER();
#ifdef PIMID_FULL_SYSTEM
    __asm__ __volatile__("mv t1, %1\n\tmv t0, %0\n\taddi x0, t0, 0"
                         : : "r"(op), "r"((uint64_t)(uintptr_t)&tl_mpi_params) : "t0", "t1", "memory");
#else
    __asm__ __volatile__("mv t0, %0\n\taddi x0, t0, 0" : : "r"(op) : "t0", "memory");
#endif
    COMPILER_BARRIER();
#elif defined(__aarch64__)
    /* (1.14.15) the marker is HINT #126, with the op code in x9 (x10 carries
     * the parameter block when the build passes one), as %rcx/%rdx on
     * x86-64; see external/zsim/src/pe_isa.h. The asm writes both registers
     * itself. */
    COMPILER_BARRIER();
#ifdef PIMID_FULL_SYSTEM
    __asm__ __volatile__("mov x10, %1\n\tmov x9, %0\n\thint #126"
                         : : "r"(op), "r"((uint64_t)(uintptr_t)&tl_mpi_params) : "x9", "x10", "memory");
#else
    __asm__ __volatile__("mov x9, %0\n\thint #126" : : "r"(op) : "x9", "memory");
#endif
    COMPILER_BARRIER();
#else
    (void)op;
#endif
}

#ifdef PIMID_FULL_SYSTEM
/* A full-system build: an MPI kernel whose ranks continue on the PE device of a Linux guest (guest/libpimid, every
 * rank on its own PE). Every magic op above also carries the rank's parameter block in %rdx: the simulator reads and
 * writes it as guest memory of the PE that runs the rank. A PE makes no system call, so on a PE the waits spin: a
 * mutex is taken by trylock, a condition wait releases the mutex, pauses and takes it again (the callers recheck
 * their predicate), a signal or broadcast wakes no one (while the ranks run on their PEs no rank sleeps on the
 * host), and usleep is a pause loop. On the host they are the C library's. */
extern "C" int pimid_on_pe(void);
extern "C" void* pimid_map_local(size_t bytes, size_t slot_bytes, unsigned first_pe);   /* (1.13.2): the endpoints */
extern "C" int pimid_page_in(void* p, int write);                                       /* (1.13.2): an engine's page */
static int fs_mutex_lock(pthread_mutex_t* m) {
    if (!pimid_on_pe()) return pthread_mutex_lock(m);
    while (pthread_mutex_trylock(m)) PIMID_CPU_RELAX();
    return 0;
}
static int fs_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) {
    if (!pimid_on_pe()) return pthread_cond_wait(c, m);
    pthread_mutex_unlock(m);
    for (int i = 0; i < 16; i++) PIMID_CPU_RELAX();
    return fs_mutex_lock(m);
}
static int fs_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const struct timespec* t) {
    if (!pimid_on_pe()) return pthread_cond_timedwait(c, m, t);
    return fs_cond_wait(c, m);
}
static __attribute__((unused)) int fs_cond_signal(pthread_cond_t* c) { return pimid_on_pe() ? 0 : pthread_cond_signal(c); }
static int fs_cond_broadcast(pthread_cond_t* c) { return pimid_on_pe() ? 0 : pthread_cond_broadcast(c); }
static int fs_usleep(useconds_t us) {
    if (!pimid_on_pe()) return usleep(us);
    for (int i = 0; i < 16; i++) PIMID_CPU_RELAX();
    return 0;
}
#define pthread_mutex_lock fs_mutex_lock
#define pthread_cond_wait fs_cond_wait
#define pthread_cond_timedwait fs_cond_timedwait
#define pthread_cond_signal fs_cond_signal
#define pthread_cond_broadcast fs_cond_broadcast
#define usleep fs_usleep
#endif

/* ---- Shared-memory mailbox layout ----
 *
 * Single POSIX shm object holds:
 *   SharedHeader (barrier state, init flags)
 *   Mailbox[N]   -- one inbound queue per rank
 *
 * Each Mailbox is a fixed-size ring of MessageSlots, each MessageSlot
 * holding up to PIMID_MPI_MAX_MSG_BYTES of payload. Messages larger than
 * the slot are chunked (the workload sees a logical Send/Recv, but the
 * transport splits/joins on the wire). For typical PIM benchmarks msg
 * sizes are well under 64 KB; the ring depth tolerates burst traffic.
 */

#define PIMID_MPI_MAX_MSG_BYTES   (64 * 1024)   /* 64 KB per slot */
#define PIMID_MPI_RING_SLOTS      16            /* per mailbox */

struct MessageSlot {
    int       src;
    int       tag;
    uint32_t  size;       /* bytes used in payload */
    uint32_t  chunk_idx;  /* 0..n_chunks-1 */
    uint32_t  n_chunks;
    uint32_t  msg_id;
    uint64_t  sim_send_time;    /* sender's simulated send-time (cycles) */
    uint64_t  sim_contend_wait; /* cross-rank contention wait (cycles, Phase 2) */
    uint64_t  msg_bytes;        /* (1.12.177): the whole message's size (every chunk carries it) */
    char      payload[PIMID_MPI_MAX_MSG_BYTES];
};

/* KERNEL-WAIT-FREE TRANSPORT (2026-06-12, the 1.0.8 freeze fix).
 *
 * The previous transport used process-shared pthread mutex+condvars. Under
 * the simulator, a rank was captured (PIMID_MPI_TRACE) stuck forever in
 * pthread_mutex_lock on the barrier mutex that NO other rank held: its
 * futex wake was lost (15/16 ranks waiting in gen-2, the 16th parked on a
 * free mutex). Whether glibc's pshared paths or the simulator's syscall
 * interception eats the wake, the robust cure is the same: NO kernel
 * blocking waits anywhere in the transport. Critical sections are guarded
 * by a CAS spinlock with usleep backoff; empty/full/barrier waits poll
 * with predicate recheck. A lost wake is impossible by construction (there
 * are no wakes), and polling threads keep re-entering the simulator's
 * scheduler instead of parking in futexes. The 50-200us poll granularity
 * is invisible at simulation timescales (waits are wall-clock-only). */

struct Mailbox {
    volatile uint32_t lk;          /* 0=free, 1=held (CAS spinlock) */
    uint32_t        head;          /* next slot to read */
    uint32_t        tail;          /* next slot to write */
    uint32_t        count;         /* slots currently filled */
    /* 1.6 thread mode ONLY: private (same-process) mutex/cond waits, the OMP
     * discipline -- a waiting rank parks in a futex, the plugin deschedules
     * its core, and the wait costs ZERO simulated cycles. The kernel-wait-free
     * usleep polling below is the PROCESS-mode discipline (pshared futex wakes
     * were lost under the simulator, the 1.0.8 freeze); private futexes are
     * exercised daily by libgomp under this same plugin. In thread mode a
     * polling wait would burn shared phase-clock cycles while attached, which
     * both crawls and re-imports wall-clock into results. */
    pthread_mutex_t mtx;
    pthread_cond_t  can_recv;      /* signaled on enqueue */
    pthread_cond_t  can_send;      /* signaled on dequeue */
    /* Thread mode: source-matched receive. A slot consumed out of FIFO order
     * (receiver asked for a specific src) is tombstoned here; head advances
     * over tombstones. Per-src order is preserved (scan from head returns the
     * earliest enqueued match). Process mode never touches this. */
    uint8_t         consumed[PIMID_MPI_RING_SLOTS];
    MessageSlot     slots[PIMID_MPI_RING_SLOTS];
};

/* Phase-2 cross-rank NoC contention occupancy table.
 *
 * busy_until[p] holds the simulated cycle until which contention point p is
 * occupied. A point is, by default, keyed on the destination node
 * (dst_pe % g_contend_points) so concurrent messages aimed at the same node
 * contend (captures hotspots). The array is fixed-size at the maximum point
 * count; the active modulus g_contend_points (<= MAX) selects the granularity.
 * Protected by occ_lk (CAS spinlock, same wait-free discipline as the
 * mailboxes). Keyed purely on simulated send-time, so it is independent of
 * wall-clock except for the tie order of simultaneous reservations. */
#define PIMID_MPI_CONTEND_MAX_POINTS 256

struct SharedHeader {
    /* Barrier: lock-free generation barrier (atomics only) */
    volatile int     barrier_count;
    volatile int     barrier_gen;
    /* 1.6 thread mode ONLY: cond-parked barrier (see Mailbox comment). */
    pthread_mutex_t  bar_mtx;
    pthread_cond_t   bar_cv;
    /* Max-arrival rendezvous: max over this generation's arrivals (sim time),
     * captured into bar_release by the last arriver. Every rank ADVANCEs its
     * core to bar_release after the wake, so barrier exit time is a pure
     * function of simulated arrivals -- wake order is timing-invisible. */
    uint64_t         bar_max_arr;
    uint64_t         bar_release;
    int              nranks;
    int              _pad;
    /* Cross-rank contention occupancy (Phase 2). */
    volatile uint32_t occ_lk;     /* CAS spinlock guarding busy_until[] */
    uint32_t          _pad2;
    volatile uint64_t busy_until[PIMID_MPI_CONTEND_MAX_POINTS];
    /* Mailboxes follow: g_shared->mailboxes[0..nranks-1] */
    Mailbox          mailboxes[0];
};

static inline void mb_lock(Mailbox* mb) {
    for (int spin = 0; ; spin++) {
        if (__sync_bool_compare_and_swap(&mb->lk, 0u, 1u)) return;
        if (spin < 64) { PIMID_CPU_RELAX(); continue; }
        usleep(50);
    }
}
static inline void mb_unlock(Mailbox* mb) {
    __sync_synchronize();
    mb->lk = 0;
}

/* ---- Cross-rank contention config + occupancy lock ----
 *
 * Cross-rank NoC contention is ALWAYS active in detailed mode (no opt-in env
 * flag): the plugin tells the guest, per SEND, whether the NoC model is the
 * cycle-accurate Garnet (noc_detailed) and supplies the real per-message NoC
 * cost (noc_lat) used as the reservation duration. In analytical/simple mode
 * (the single intentional approximation) noc_detailed is 0 and contention is
 * skipped. Native runs (no plugin) leave noc_detailed 0 -> no contention.
 *
 * The reservation duration is the real Garnet-computed message latency, so the
 * default models an unsaturated network: the per-message duration is small
 * relative to the sim-time spacing between sends, so contention is near-inert
 * for low-occupancy traffic (correct: no queueing when the link is idle) and
 * grows monotonically as traffic collides on the same point.
 *   PIMID_MPI_CONTEND_POINTS   number of contention points (default 64; fewer
 *                              points => more shared => more collisions). Keyed
 *                              per destination (dst_pe % points).
 *   PIMID_DEBUG_CONTEND        1=print each reservation (point/wait/busy) */
static uint32_t g_contend_points = 64;
static int      g_contend_dbg = 0;

static inline void occ_lock(SharedHeader* h) {
    for (int spin = 0; ; spin++) {
        if (__sync_bool_compare_and_swap(&h->occ_lk, 0u, 1u)) return;
        if (spin < 64) { PIMID_CPU_RELAX(); continue; }
        usleep(20);
    }
}
static inline void occ_unlock(SharedHeader* h) {
    __sync_synchronize();
    h->occ_lk = 0;
}

/* ---- Rank-local + process-local state ----
 *
 * 1.6 THREAD MODE: ranks are guest threads of ONE process, so rank identity
 * lives in TLS. In legacy process mode the process has exactly one MPI-calling
 * thread, for which a thread_local behaves identically to the old global. */

static thread_local int g_rank = -1;
static int            g_nranks = 0;
static bool           g_thread_mode = false;  /* set by the 1.6 main harness */
static SharedHeader*  g_shared = nullptr;
static size_t         g_shared_bytes = 0;
static char           g_shm_name[256] = {0};
static int            g_shm_fd = -1;
static bool           g_we_created_shm = false;
static std::atomic<bool> g_initialized{false};
static std::atomic<int>  g_next_request{1};

/* ---- 1.12.18: PIM runtime primitives ----
 * "The PIM way, not as full SW overhead": the PE is not charged for executing
 * this shim's own code (argument and chunk bookkeeping, mailbox and staging
 * management, algorithm selection, reduction-op decoding, scratch buffers).
 * RtScope brackets it with RT_BEGIN / RT_END; the zsim plugin does not feed
 * those blocks to the core (no instructions, cycles or memory traffic). Each
 * protocol EVENT is charged the PIM primitive instead (RT_EVENT, costs in
 * simulation.pim_runtime). What a message really moves stays priced and
 * outside the window (RtPriced): the read of the sender's buffer, the write
 * of the receiver's buffer, the copies of user data a collective makes, and
 * the reduce arithmetic on user data. The injected Garnet transfer and the
 * rendezvous timing ops are unchanged. Thread mode only, and only while the
 * plugin says the PIM runtime applies to this rank (RT_QUERY: PEs only by
 * default); otherwise the shim runs exactly as before. */
#define ZSIM_MAGIC_OP_RT_BEGIN 2064
#define ZSIM_MAGIC_OP_RT_END   2065
#define ZSIM_MAGIC_OP_RT_EVENT 2066   /* %rdx = kind | participants << 32 */
#define ZSIM_MAGIC_OP_RT_QUERY 2067   /* %rdx -> uint64: 1 if the PIM runtime applies to this thread */
enum { RTK_MPI_P2P = 7, RTK_MPI_COLL_STEP = 8, RTK_MPI_RED_STEP = 9, RTK_MPI_BARRIER = 10 };   /* = the plugin's RtKind */
static bool g_rt_env = false;                 /* simulation.pim_runtime.enabled (PIMID_PIM_RUNTIME), thread mode */
static thread_local bool tl_rt_on = false;    /* the plugin applies the PIM runtime to this rank (queried per call) */
static thread_local int  tl_rt_depth = 0;     /* nesting of RtScope */
static thread_local bool tl_rt_priced = false;
static thread_local int  tl_coll = 0;         /* > 0 inside a collective: its messages are collective steps */
static inline void rt_op_rdx(uint64_t op, uint64_t v) {
#ifdef __x86_64__
    COMPILER_BARRIER();
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"(op), "d"(v) : "memory");
    COMPILER_BARRIER();
#elif defined(__riscv) && __riscv_xlen == 64
    COMPILER_BARRIER();
    /* (1.14.14) the asm places both values itself; see zsim_magic_op above. */
    __asm__ __volatile__("mv t1, %1\n\tmv t0, %0\n\taddi x0, t0, 0"
                         : : "r"(op), "r"(v) : "t0", "t1", "memory");
    COMPILER_BARRIER();
#elif defined(__aarch64__)
    COMPILER_BARRIER();
    /* (1.14.15) the op code in x9, the value in x10; see zsim_magic_op. */
    __asm__ __volatile__("mov x10, %1\n\tmov x9, %0\n\thint #126"
                         : : "r"(op), "r"(v) : "x9", "x10", "memory");
    COMPILER_BARRIER();
#else
    (void)op; (void)v;
#endif
}
static bool rt_query(void) {
    volatile uint64_t r = 0;
    rt_op_rdx(ZSIM_MAGIC_OP_RT_QUERY, (uint64_t)(uintptr_t)&r);
    return r == 1;   /* natively (no plugin) r stays 0 */
}
struct RtScope {
    bool on = false;
    RtScope() {
        if (!g_rt_env) return;
        if (tl_rt_depth == 0) tl_rt_on = rt_query();
        if (!tl_rt_on) return;
        on = true;
        if (tl_rt_depth++ == 0) zsim_magic_op(ZSIM_MAGIC_OP_RT_BEGIN);
    }
    void close() {
        if (!on) return;
        on = false;
        if (--tl_rt_depth == 0) zsim_magic_op(ZSIM_MAGIC_OP_RT_END);
    }
    ~RtScope() { close(); }
};
struct RtPriced {   /* kernel-side work inside a runtime window: executed and priced on the PE */
    bool on;
    RtPriced() : on(tl_rt_on && tl_rt_depth > 0 && !tl_rt_priced) { if (on) { tl_rt_priced = true; zsim_magic_op(ZSIM_MAGIC_OP_RT_END); } }
    ~RtPriced() { if (on) { tl_rt_priced = false; zsim_magic_op(ZSIM_MAGIC_OP_RT_BEGIN); } }
};
struct CollScope { CollScope() { tl_coll++; } ~CollScope() { tl_coll--; } };
static inline void rt_event(int kind, uint32_t participants) {
    if (g_rt_env && tl_rt_on) rt_op_rdx(ZSIM_MAGIC_OP_RT_EVENT, (uint64_t)(uint32_t)kind | ((uint64_t)participants << 32));
}
/* (1.13.2): a copy of user data by the rank (the collectives' packing, unpacking and own blocks): its message engine,
 * or its copy loop, or the host's memcpy (data_copy, with the transport below) */
static void data_copy(void* d, const void* s, size_t n);
static inline void priced_memcpy(void* d, const void* src, size_t n) { data_copy(d, src, n); }
/* Per-rank scratch for the collectives' data temporaries, preallocated by each
 * rank in MPI_Init and reused (no malloc/free per call). It holds message
 * payload and reduction operands, so it is NOT transport memory: the
 * receiver's write into it and the combine's reads of it stay priced. Its
 * pages are the rank's own (page-aligned, first touched by the rank's PE in
 * MPI_Init, so first-touch placement puts them in that PE's memory, as a PIM
 * runtime keeps a PE's buffers in its own bank). Growth (a larger message than
 * any before) happens inside the runtime window. Off: a std::vector, as before
 * 1.12.18.
 * 1.12.18 (PIM-way: no host zeroing): the scratch is
 * PIM-runtime state and is allocated the way a PIM runtime allocates device
 * buffers. It is no longer allocated and zeroed in MPI_Init: in co-sim MPI_Init
 * runs on the HOST before offload, so the 3 x 64 KB memset per rank was host
 * work whose ~49k dirty lines the kernel-entry flush wrote back. The first
 * collective that needs a slot allocates it here, inside the runtime window
 * (RtScope: the allocation is runtime bookkeeping, not fed to the core), at
 * least kScratchInit bytes, without zeroing: every use writes the bytes it
 * later reads (message receive, copy of the caller's data). Its first priced
 * touch is then the rank's PE's own write, so first-touch placement puts it in
 * that PE's memory; the PE's reads and writes of it during collectives stay
 * simulated and priced exactly as before. */
struct RankScratch { char* p[3]; size_t cap[3]; };
static RankScratch* g_scr = nullptr;
static const size_t kScratchInit = 64 * 1024;
static char* scratch_or_vec(int slot, size_t bytes, std::vector<char>& v) {
    if (tl_rt_on && tl_rt_depth > 0 && g_scr && g_rank >= 0) {
        RankScratch& s = g_scr[g_rank];
        if (s.cap[slot] < bytes) {
            size_t c = s.cap[slot] * 2;
            if (c < kScratchInit) c = kScratchInit;   /* 1.12.18: first allocation, device-side, no zeroing */
            if (c < bytes) c = bytes;
            c = (c + 4095) & ~(size_t)4095;
            free(s.p[slot]);
            s.p[slot] = (char*)aligned_alloc(4096, c);   /* own pages: first touched (placed) by this rank's PE */
            if (!s.p[slot]) { fprintf(stderr, "[pimid_mpi] scratch alloc of %zu bytes failed\n", c); abort(); }
            s.cap[slot] = c;
        }
        return s.p[slot];
    }
    v.resize(bytes);
    return v.data();
}

/* Reserve the contention point for a message sent at sim-time send_time that
 * occupies the shared link for `dur` cycles (the real Garnet-computed per-
 * message NoC cost), and return the queueing wait (cycles) the message must
 * absorb because the shared link was still busy with earlier traffic. The
 * reservation advances busy_until[point] to the message's completion time.
 * Returns 0 when no shm is mapped (solo run) or the duration is 0. */
static uint64_t contend_reserve(int dst_pe, uint64_t send_time, uint64_t dur) {
    /* 1.6 thread mode: the ONE in-process Garnet models message contention
     * physically (packets recorded into the deterministic batch replay), so
     * the occupancy table would double-count -- and its tie order is wall-
     * clock, the last source of run-to-run jitter. Process-mode only. */
    if (g_thread_mode) return 0;
    if (g_shared == nullptr || dur == 0) return 0;
    uint32_t pts = g_contend_points;
    if (pts < 1) pts = 1;
    if (pts > PIMID_MPI_CONTEND_MAX_POINTS) pts = PIMID_MPI_CONTEND_MAX_POINTS;
    uint32_t point = (uint32_t)(dst_pe < 0 ? 0 : dst_pe) % pts;

    occ_lock(g_shared);
    uint64_t busy  = g_shared->busy_until[point];
    uint64_t wait  = (busy > send_time) ? (busy - send_time) : 0;
    uint64_t start = (busy > send_time) ? busy : send_time;
    g_shared->busy_until[point] = start + dur;
    occ_unlock(g_shared);

    if (g_contend_dbg) {
        fprintf(stderr, "[contend r%d] dst=%d point=%u send=%lu busy=%lu "
                "dur=%lu wait=%lu\n", g_rank, dst_pe, point,
                (unsigned long)send_time, (unsigned long)busy,
                (unsigned long)dur, (unsigned long)wait);
    }
    return wait;
}

/* ---- Helpers ---- */

/* 1.11.94: decode the datatype handles the workloads
 * actually pass. The shim is LD_PRELOADed under binaries built with the system
 * MPI (the shipped *_mpi kernels are MPICH builds: reduction_mpi passes
 * 0x4c00080b for MPI_DOUBLE), but this function only knew the private handles
 * 1..9 of include/parallel_abstraction/pimid_mpi.h and sized everything else
 * at 4 bytes: MPI_DOUBLE moved half its data, an MPI_CHAR receive wrote 4x
 * its buffer, and the NoC packet count of double traffic was halved.
 *
 * MPICH builtin datatype handle layout (mpi.h of MPICH 4, and
 * MPIR_Datatype_get_basic_size in MPICH's mpir_datatype.h):
 *   bits 30-31  handle kind, 01 = builtin
 *   bits 26-29  object kind, 0011 = datatype      -> (h & 0xfc000000) == 0x4c000000
 *   bits  8-15  the type's size in bytes          -> (h >> 8) & 0xff
 *   bits  0-7   index within the builtin table
 * e.g. MPI_CHAR 0x4c000101 -> 1, MPI_INT 0x4c000405 -> 4, MPI_FLOAT
 * 0x4c00040a -> 4, MPI_DOUBLE 0x4c00080b -> 8, MPI_LONG 0x4c000807 -> 8.
 * A builtin of size 0 (MPI_LB/MPI_UB markers) carries no data and is refused.
 *
 * Anything else -- an OpenMPI pointer handle, a derived/pair MPICH type
 * (MPI_FLOAT_INT 0x8c000000), MPI_DATATYPE_NULL -- is REFUSED: a guessed size
 * corrupts memory and misprices traffic, so the run stops and names the
 * handle. The private table stays for workloads built against pimid_mpi.h.
 * Corpus parity: the in-ROI traffic of the shipped kernels is MPI_INT and
 * MPI_FLOAT, 4 bytes under both the old default and this decode. */
static size_t dtype_size(MPI_Datatype dt) {
    switch (dt) {
        case MPI_CHAR: case MPI_BYTE: return 1;
        case MPI_INT: case MPI_UNSIGNED: case MPI_FLOAT: return 4;
        case MPI_DOUBLE: case MPI_LONG: case MPI_UNSIGNED_LONG:
        case MPI_LONG_LONG: return 8;
        default: break;
    }
    const uint32_t h = (uint32_t)dt;
    if ((h & 0xfc000000u) == 0x4c000000u) {
        const size_t sz = (size_t)((h >> 8) & 0xffu);
        if (sz > 0) return sz;
    }
    fprintf(stderr, "[pimid_mpi] FATAL: MPI datatype handle 0x%08x is not a "
            "type the shim can size (it decodes MPICH builtin datatypes and "
            "the pimid_mpi.h handles 1..9; derived, pair, marker and OpenMPI "
            "types are not supported). Use a builtin MPICH datatype, or "
            "build the workload against MPICH.\n", (unsigned)h);
    abort();
}

/* Open/close the comm window. Outside instrumentation these are NOPs. */
static inline void mpi_comm_begin(void) { zsim_magic_op(ZSIM_MAGIC_OP_MPI_COMM_BEGIN); }
static inline void mpi_comm_end(void)   { zsim_magic_op(ZSIM_MAGIC_OP_MPI_COMM_END); }
/* Thread mode, inside a comm bracket: the rank is about to block until a peer
 * posts its message or arrives at the barrier. The simulator then bounds the
 * rank's next records by that peer's clock instead of holding its memory
 * replay at this rank's own (see the plugin's cut). */
static inline void mpi_wait_peer(int kind, int want_src) {   /* kind 1 = receive (want_src, -1 any), 2 = barrier */
    rt_op_rdx(ZSIM_MAGIC_OP_MPI_WAIT_PEER, ((uint64_t)(uint32_t)kind << 48) | ((uint64_t)(uint16_t)(want_src + 1) << 32) | (uint32_t)g_rank);
}

/* SEND-direction timing op. The plugin charges send latency on this rank's
 * core AND writes the current simulated time back into tl_mpi_params.sim_now,
 * which the caller reads to stamp the outgoing message. */
static void inject_timing_send(int src_pe, int dst_pe, uint64_t msg_size) {
    tl_mpi_params.src_pe   = (uint32_t)src_pe;
    tl_mpi_params.dst_pe   = (uint32_t)dst_pe;
    tl_mpi_params.msg_size = msg_size;
    tl_mpi_params.msg_id++;
    zsim_magic_op(ZSIM_MAGIC_OP_MPI_SEND);
}

/* RECV-direction timing op. The caller supplies the message's send-time stamp
 * and its cross-rank contention wait; the plugin advances this rank's core to
 * the deterministic arrival time (send_time + contend_wait + latency). */
static inline void set_timing_recv(int src_pe, int dst_pe, uint64_t msg_size,
                                   uint64_t send_time, uint64_t contend_wait) {
    tl_mpi_params.src_pe           = (uint32_t)src_pe;
    tl_mpi_params.dst_pe           = (uint32_t)dst_pe;
    tl_mpi_params.msg_size         = msg_size;
    tl_mpi_params.sim_send_time    = send_time;
    tl_mpi_params.sim_contend_wait = contend_wait;
}
static void inject_timing_recv(int src_pe, int dst_pe, uint64_t msg_size,
                               uint64_t send_time, uint64_t contend_wait) {
    set_timing_recv(src_pe, dst_pe, msg_size, send_time, contend_wait);
    zsim_magic_op(ZSIM_MAGIC_OP_MPI_RECV);
}

/* Charge the sender's cross-rank contention wait (shared outbound link busy)
 * as idle cycles on this rank's core. Cycles only -- instr counts stay pure
 * compute. Emitted ONCE per send (wait may be 0) so the counted-instruction
 * stream is independent of how many sends actually queued; bracketed by the
 * comm window so the op itself is not counted -> instr counts stay pure and
 * deterministic regardless of wall-clock contention. The CALLER brackets this
 * (and contend_reserve's lock spin) inside the comm window so neither the op
 * nor the lock-spin/usleep is counted. */
static void inject_contend(uint64_t contend_wait) {
    tl_mpi_params.sim_contend_wait = contend_wait;
    zsim_magic_op(ZSIM_MAGIC_OP_MPI_CONTEND);
}

static void register_mpi_params(void) {
    /* Convey the address of this thread's params block in %rdx while the
     * REGISTER opcode goes in %rcx, so the simulator can read {src_pe, dst_pe,
     * msg_size} from it on every subsequent MPI_SEND/RECV (and charge the NoC).
     * %rdx is caller-clobbered, so this is safe. */
#ifdef __x86_64__
    void* pp = (void*)&tl_mpi_params;
    COMPILER_BARRIER();
    __asm__ __volatile__("xchg %%rcx, %%rcx;"
                         : : "c"((uint64_t)ZSIM_MAGIC_OP_MPI_REGISTER), "d"(pp)
                         : "memory");
    COMPILER_BARRIER();
#elif defined(__riscv) && __riscv_xlen == 64
    /* (1.14.14) the op code in t0, the params address in t1 (pe_isa.h).
     * (1.14.14) both moves are in the asm, the address first; see zsim_magic_op. */
    COMPILER_BARRIER();
    __asm__ __volatile__("mv t1, %1\n\tmv t0, %0\n\taddi x0, t0, 0"
                         : : "r"((uint64_t)ZSIM_MAGIC_OP_MPI_REGISTER), "r"((uint64_t)(uintptr_t)&tl_mpi_params)
                         : "t0", "t1", "memory");
    COMPILER_BARRIER();
#elif defined(__aarch64__)
    /* (1.14.15) the op code in x9, the params address in x10 (pe_isa.h); the
     * address first, the op second; see zsim_magic_op. */
    COMPILER_BARRIER();
    __asm__ __volatile__("mov x10, %1\n\tmov x9, %0\n\thint #126"
                         : : "r"((uint64_t)ZSIM_MAGIC_OP_MPI_REGISTER), "r"((uint64_t)(uintptr_t)&tl_mpi_params)
                         : "x9", "x10", "memory");
    COMPILER_BARRIER();
#endif
}

static size_t shared_bytes_for(int nranks) {
    return sizeof(SharedHeader) + (size_t)nranks * sizeof(Mailbox);
}

/* Rank 0 creates and initializes the shm segment; other ranks attach.
 * Synchronization on attach: each non-zero rank busy-waits for the
 * "initialized" sentinel in the header (barrier_gen >= 0 after init,
 * we use barrier_gen=-1 to mean uninitialized) since they're spawned
 * concurrently and may race with rank 0. */
static bool open_or_create_shm(int rank, int nranks, const char* shm_name) {
    g_shared_bytes = shared_bytes_for(nranks);

    int oflag = (rank == 0) ? (O_CREAT | O_RDWR) : O_RDWR;
    int retries = (rank == 0) ? 1 : 200;  /* up to ~2s for rank0 to create */
    for (int i = 0; i < retries; i++) {
        g_shm_fd = shm_open(shm_name, oflag, 0600);
        if (g_shm_fd >= 0) break;
        if (rank == 0) {
            fprintf(stderr, "[pimid_mpi rank0] shm_open(%s) failed: %s\n",
                    shm_name, strerror(errno));
            return false;
        }
        usleep(10000);  /* 10ms */
    }
    if (g_shm_fd < 0) {
        fprintf(stderr, "[pimid_mpi rank%d] could not attach to %s after wait\n",
                rank, shm_name);
        return false;
    }

    if (rank == 0) {
        g_we_created_shm = true;
        if (ftruncate(g_shm_fd, (off_t)g_shared_bytes) < 0) {
            fprintf(stderr, "[pimid_mpi rank0] ftruncate failed: %s\n", strerror(errno));
            return false;
        }
    } else {
        /* Wait until rank 0 has finished ftruncating */
        struct stat st;
        for (int i = 0; i < 200; i++) {
            if (fstat(g_shm_fd, &st) == 0 && (size_t)st.st_size >= g_shared_bytes) break;
            usleep(10000);
        }
    }

    void* p = mmap(NULL, g_shared_bytes, PROT_READ | PROT_WRITE,
                   MAP_SHARED, g_shm_fd, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "[pimid_mpi rank%d] mmap failed: %s\n", rank, strerror(errno));
        return false;
    }
    g_shared = (SharedHeader*)p;

    if (rank == 0) {
        /* Initialize barrier + mailbox state (plain fields; no pthread
         * primitives left in the kernel-wait-free transport). */
        g_shared->barrier_count = 0;
        g_shared->barrier_gen   = 0;
        g_shared->nranks        = nranks;
        g_shared->occ_lk        = 0;
        for (int i = 0; i < PIMID_MPI_CONTEND_MAX_POINTS; i++) {
            g_shared->busy_until[i] = 0;
        }
        for (int i = 0; i < nranks; i++) {
            Mailbox* mb = &g_shared->mailboxes[i];
            mb->lk = 0;
            mb->head = mb->tail = mb->count = 0;
        }
        /* Publish "ready" marker -- non-zero ranks busy-wait on this. */
        __sync_synchronize();
        g_shared->barrier_gen = 1;   /* >0 == initialized */
    } else {
        for (int i = 0; i < 200; i++) {
            __sync_synchronize();
            if (g_shared->barrier_gen >= 1) break;
            usleep(10000);
        }
        if (g_shared->nranks != nranks) {
            fprintf(stderr, "[pimid_mpi rank%d] nranks mismatch: %d (env) vs %d (shm)\n",
                    rank, nranks, g_shared->nranks);
        }
    }
    return true;
}

/* ---- Wait-event tracing (PIMID_MPI_TRACE=1; diagnostic only) ----
 * One line per wait ENTER/EXIT to an unbuffered per-rank file, recording the
 * wait site and the protocol state visible at that moment. At a freeze, the
 * union of per-rank traces shows every rank's last protocol action. */
static FILE* g_trace = nullptr;
static void trace_init(int rank) {
    const char* e = getenv("PIMID_MPI_TRACE");
    if (!e || e[0] != '1') return;
    char p[300];
    snprintf(p, sizeof(p), "/tmp/pimid_mpi_trace_%d_rank%d.log",
             (int)getppid(), rank);  /* launcher pid: instances don't clobber */
    g_trace = fopen(p, "w");
    if (g_trace) setvbuf(g_trace, nullptr, _IONBF, 0);
}
#define MPITRACE(fmt, ...) do { if (g_trace) { \
    struct timespec _ts; clock_gettime(CLOCK_MONOTONIC, &_ts); \
    fprintf(g_trace, "%ld.%03ld r%d " fmt "\n", (long)_ts.tv_sec, \
            _ts.tv_nsec/1000000L, g_rank, ##__VA_ARGS__); } } while (0)

/* ---- Send / Recv core ---- */


/* Push one chunk to the dest mailbox (process mode). */
static int send_chunk(int dest, int tag, const char* data, uint32_t size,
                      uint32_t chunk_idx, uint32_t n_chunks, uint32_t msg_id,
                      uint64_t send_time, uint64_t contend_wait, uint64_t msg_bytes) {
    Mailbox* mb = &g_shared->mailboxes[dest];
    MPITRACE("send_enter dest=%d tag=%d chunk=%u/%u", dest, tag, chunk_idx, n_chunks);
    /* Bracket the transport (poll + payload copy) so the simulator keeps the
     * core attached without counting the wall-clock poll as compute. */
    mpi_comm_begin();
    bool waited = false;
    for (;;) {
        mb_lock(mb);
        if (mb->count < PIMID_MPI_RING_SLOTS) break;   /* lock held */
        mb_unlock(mb);
        if (!waited) { MPITRACE("send_WAIT_full dest=%d", dest); waited = true; }
        usleep(200);   /* ring full: poll until the consumer drains a slot */
    }
    MessageSlot* slot = &mb->slots[mb->tail];
    slot->src           = g_rank;
    slot->tag           = tag;
    slot->size          = size;
    slot->chunk_idx     = chunk_idx;
    slot->n_chunks      = n_chunks;
    slot->msg_id           = msg_id;
    slot->sim_send_time    = send_time;
    slot->sim_contend_wait = contend_wait;
    slot->msg_bytes        = msg_bytes;
    if (data && size > 0) memcpy(slot->payload, data, size);
    mb->tail = (mb->tail + 1) % PIMID_MPI_RING_SLOTS;
    mb->count++;
    uint32_t cnow = mb->count;
    mb_unlock(mb);
    mpi_comm_end();
    MPITRACE("send_done dest=%d count_now=%u", dest, cnow);
    return 0;
}

/* Pop one message from the local mailbox (process mode: FIFO). Blocks if empty. */
static void recv_slot(MessageSlot* out) {
    Mailbox* mb = &g_shared->mailboxes[g_rank];
    MPITRACE("recv_enter");
    /* Bracket the transport (poll + payload copy): the simulator keeps the core
     * attached across the polling sleeps without counting them, so the post-recv
     * compute is counted and cycles do not depend on wall-clock poll duration. */
    mpi_comm_begin();
    bool waited = false;
    for (;;) {
        mb_lock(mb);
        if (mb->count > 0) break;   /* lock held */
        mb_unlock(mb);
        if (!waited) { MPITRACE("recv_WAIT_empty"); waited = true; }
        usleep(200);   /* empty: poll until a producer pushes */
    }
    *out = mb->slots[mb->head];
    mb->head = (mb->head + 1) % PIMID_MPI_RING_SLOTS;
    mb->count--;
    uint32_t cnow = mb->count;
    mb_unlock(mb);
    mpi_comm_end();
    MPITRACE("recv_done src=%d tag=%d count_now=%u", out->src, out->tag, cnow);
}

/* ==== (1.13.2) THREAD MODE: THE ONE-COPY TRANSPORT ====
 * A message moves once, from the sender's memory to the receiver's, over the device's own datapaths, as a PIM device
 * with an in-memory network moves it (the emulation transport -- copy buffers, mailbox
 * slots, staging, all unpriced -- is gone, and with it the latency charged for a message by the simulator).
 *  - Endpoints. Each rank owns a slice of one region (g_ep), placed in the memory of the PE that runs the rank
 *    (MPI_PLACE): a ring of kRing header lines per source (the source's k-th message to it in line k mod kRing) and a
 *    ring of kRing FIN lines per peer. A line's address is a function of the program alone, never of wall-clock order.
 *  - Protocol, by size alone. A message of at most kInline bytes rides in its header line (inline). A larger one is a
 *    request to send: the header carries the buffer's address and the receiver pulls the bytes, then writes a FIN line
 *    back into the sender's endpoint; the sender's MPI_Send / MPI_Wait completes at the FIN. Per source, messages are
 *    received in the order they were sent; tags are not matched (as before).
 *  - Who copies. A PE with a message engine (pim.pe.mpi_copy: engine; the scratchpad's DMA engine) has it write the
 *    header and FIN lines and make the copies (MPI_ENGINE): one command each, its lines priced by the PE's memory
 *    interface. Any other PE runs the fixed 8-byte-word copy loop below (pe_copy), its loads and stores priced as the
 *    PE's own. A host rank copies a message twice through host memory (its caches), into a copy the receiver reads,
 *    and writes the header with its own stores, priced as any host access.
 *  - Timing. The SEND marker after the header line is written stamps the message with the sender's clock; the RECV
 *    marker places the receiver no earlier than that stamp; a FIN is a marker pair of its own channel. Waits are comm
 *    windows (wall-clock only, their time erased), as before. A receive from any source (MPI_ANY_SOURCE) takes the
 *    message the simulator decides by the stamps (MPI_ANYSRC): the earliest one, once no rank can still send an
 *    earlier one.
 *  - Bookkeeping (the header's fields, the counters, the requests) is runtime work, not executed on the PE (RtScope),
 *    as before; on the host it is the host's. */
#define ZSIM_MAGIC_OP_MPI_PLACE   2070   /* {base, slice, nranks, rank} */
#define ZSIM_MAGIC_OP_MPI_ENGINE  2071   /* {kind, peer, dst, src, bytes, desc, ret} */
#define ZSIM_MAGIC_OP_MPI_OWNER   2072   /* {rank + 1, lo, hi} */
#define ZSIM_MAGIC_OP_MPI_QUERY   2074   /* {onPe, copy} */
#define ZSIM_MAGIC_OP_MPI_ANYSRC  2075   /* {rank, ret} */
enum { MF_FIN = 1, MF_INLINE = 2, MF_PULL = 4, MF_HOST = 8, MF_PELOOP = 16 };   /* = the plugin's kMpiFlag* */
static const uint64_t kRing   = 256;   /* header lines per source, FIN lines per peer, in an endpoint */
static const size_t   kInline = 32;    /* the payload a header line carries */

struct __attribute__((aligned(64))) TxHdr {   /* a header line, in the receiver's endpoint */
    volatile uint64_t seq;     /* k + 1 of the message it holds, written last; 0: free */
    volatile uint64_t stamp;   /* the message's stamp (the SEND marker's) */
    uint32_t bytes; uint16_t tag; uint8_t kind; uint8_t flags;   /* kind MF_INLINE / MF_PULL; flags MF_* */
    uint64_t src;              /* MF_PULL: where the receiver pulls from (the sender's buffer, or a host sender's copy) */
    char inl[kInline];         /* MF_INLINE: the payload */
};
struct __attribute__((aligned(64))) TxFin { volatile uint64_t seq; volatile uint64_t stamp; uint64_t w[6]; };
static_assert(sizeof(TxHdr) == 64 && sizeof(TxFin) == 64, "a header and a FIN are one line each");

struct __attribute__((aligned(64))) TxDoor { pthread_mutex_t mu; pthread_cond_t cv; };
struct TxShared {   /* thread mode's state besides the endpoints: the barrier and each rank's doorbell */
    pthread_mutex_t bar_mtx;
    pthread_cond_t  bar_cv;
    int      barrier_count, barrier_gen;
    uint64_t bar_max_arr, bar_release;   /* the max-arrival rendezvous (see MPI_Barrier) */
    TxDoor   door[];
};
static TxShared* g_tx = nullptr;
static char*     g_ep = nullptr;         /* the endpoints: g_nranks slices of g_ep_slice bytes */
static size_t    g_ep_slice = 0;
static char*     g_hbar = nullptr;       /* a host rank's barrier flags: [rank][round] lines */
static const int kHbarRounds = 32;

static inline TxHdr* hdr_at(int owner, int src, uint64_t k) {
    return (TxHdr*)(g_ep + (size_t)owner * g_ep_slice) + (size_t)src * kRing + (k % kRing);
}
static inline TxFin* fin_at(int owner, int peer, uint64_t j) {
    return (TxFin*)(g_ep + (size_t)owner * g_ep_slice + (size_t)g_nranks * kRing * 64) + (size_t)peer * kRing + (j % kRing);
}

/* A rank's own transport state (its thread's). The transport's functions are not inlined into the MPI calls: their
 * frames then exist only inside the runtime window (not executed on the PE), and the PE's stack span (what
 * pim.pe.spm_stack_bytes must hold) stays the program's and the calls' own (1.12.211, recv_bytes_process). */
struct TxReq { int kind; int peer; int tag; char* buf; size_t bytes; uint64_t fin1; bool done; size_t got; int src, rtag; };
struct TxRank {
    std::vector<uint64_t> sseq, rseq;     /* per peer: messages sent to it, received from it */
    std::vector<uint64_t> fpost, fsent, fdone;   /* per peer: FINs it owes me (my pulled sends), FINs I sent it, FINs taken */
    std::vector<TxReq> req;               /* the requests (MPI_Request = index + 1) */
    std::vector<int> freeReq;
    std::deque<int> pendRecv;             /* posted receives not completed, in posting order */
    uint64_t barGen = 0;                  /* a host rank's barriers */
};
static thread_local TxRank* tl_tx = nullptr;

/* where this rank runs and how it copies (the plugin; natively: the host). sim: a simulator times this rank's waits
 * (SE mode, or a rank on a PE of an OS-mode guest); not on a host CPU of an OS-mode guest, or natively, where a wait
 * is real time and a poster wakes its waiter (tx_ring) */
struct TxWhere { bool pe; int copy; bool sim; };   /* copy: 1 the message engine, 2 the PE's copy loop; 0 on the host */
static TxWhere tx_here(void) {
    volatile uint64_t q[3] = {0, 0, 0};
    rt_op_rdx(ZSIM_MAGIC_OP_MPI_QUERY, (uint64_t)(uintptr_t)q);
    TxWhere w; w.pe = (q[0] == 1); w.copy = w.pe ? (int)q[1] : 0; w.sim = (q[2] == 1);
    return w;
}
/* one message-engine command (the plugin moves the bytes; natively, here). OS mode: a page of it not present answers
 * 3 with the page (its low bit: written), which the PE brings in (pimid_page_in) before it issues the command again */
static void tx_engine(int kind, int peer, void* dst, const void* src, size_t bytes, const void* desc) {
    for (;;) {
        volatile uint64_t m[8] = { (uint64_t)kind, (uint64_t)peer, (uint64_t)(uintptr_t)dst, (uint64_t)(uintptr_t)src,
                                   (uint64_t)bytes, (uint64_t)(uintptr_t)desc, 2, 0 };
        rt_op_rdx(ZSIM_MAGIC_OP_MPI_ENGINE, (uint64_t)(uintptr_t)m);
#ifdef PIMID_FULL_SYSTEM
        if (m[6] == 3) {
            if (pimid_page_in((void*)(uintptr_t)(m[7] & ~(uint64_t)4095), (int)(m[7] & 1)) != 0) {
                fprintf(stderr, "[pimid_mpi] rank %d: the message engine's page 0x%llx cannot be brought in\n", g_rank,
                        (unsigned long long)(m[7] & ~(uint64_t)4095));
                abort();
            }
            continue;
        }
#endif
        if (m[6] == 2 && bytes && dst != src) memmove(dst, src, bytes);   /* no simulator */
        return;
    }
}
/* the fixed 8-byte-word copy loop of a PE without a message engine (never the C
 * library's memcpy, whose code differs between the user-mode and the system-mode guest): volatile word accesses, so the
 * compiler neither calls memcpy for it nor widens it */
typedef uint64_t __attribute__((aligned(1), may_alias)) tx_u64u;
static __attribute__((noinline, optimize("no-tree-loop-distribute-patterns"))) void pe_copy(char* d, const char* s, size_t n) {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) *(volatile tx_u64u*)(d + i) = *(const volatile tx_u64u*)(s + i);
    for (; i < n; i++) *(volatile char*)(d + i) = *(const volatile char*)(s + i);
}
/* the PE copy loop reads another rank's buffer: [lo, lo + n) is that rank's copy of the program's own data
 * (workload.mpi_image_data per_rank); rank -1 ends it */
static void tx_owner(int rank, const void* lo, size_t n) {
    volatile uint64_t m[3] = { (uint64_t)(rank + 1), (uint64_t)(uintptr_t)lo, (uint64_t)(uintptr_t)lo + n };
    rt_op_rdx(ZSIM_MAGIC_OP_MPI_OWNER, (uint64_t)(uintptr_t)m);
}
/* a copy of user data by the rank itself (the collectives' packing, the root's own block): priced */
static __attribute__((noinline)) void data_copy(void* d, const void* s, size_t n) {
    if (!n || d == s) return;
    const TxWhere w = tx_here();
    if (w.pe && w.copy == 1) { tx_engine(3, g_rank, d, s, n, nullptr); return; }
    RtPriced p;   /* executed and priced: the PE's copy loop, or the host's memcpy */
    if (w.pe) pe_copy((char*)d, (const char*)s, n); else memcpy(d, s, n);
}

/* the waits: inside a comm window, the time erased, parked until the poster rings the waiter's doorbell. A poster
 * rings from its runtime window (a PE rank: not executed on the PE) or else from a comm window of its own (a host rank
 * in SE mode: how often a waiter sleeps and wakes is wall-clock, and inside the window it is neither priced nor timed,
 * as the emulation transport signalled; on a host CPU of an OS-mode guest the window is nothing and the ring is the
 * guest's own). A wait for any source polls instead (its decision waits for the other ranks' clocks, not for a post). */
static void tx_ring(int peer) {
    const bool rt = tl_rt_on && tl_rt_depth > 0 && !tl_rt_priced;
    if (!rt) mpi_comm_begin();
    TxDoor& d = g_tx->door[peer];
    pthread_mutex_lock(&d.mu);
    pthread_cond_broadcast(&d.cv);
    pthread_mutex_unlock(&d.mu);
    if (!rt) mpi_comm_end();
}
template <class Ready> static void tx_wait(int peer, Ready ready) {   /* in a comm window */
    TxDoor& d = g_tx->door[g_rank];
    pthread_mutex_lock(&d.mu);
    while (!ready()) {
        mpi_wait_peer(1, peer);
        pthread_cond_wait(&d.cv, &d.mu);
    }
    pthread_mutex_unlock(&d.mu);
}
static inline void tx_marker(uint64_t op, int src, int dst, uint64_t bytes, uint32_t flags, uint64_t stamp) {
    tl_mpi_params.src_pe = (uint32_t)src;
    tl_mpi_params.dst_pe = (uint32_t)dst;
    tl_mpi_params.msg_size = bytes;
    tl_mpi_params.flags = flags;
    if (op == ZSIM_MAGIC_OP_MPI_SEND) tl_mpi_params.msg_id++;
    else { tl_mpi_params.sim_send_time = stamp; tl_mpi_params.sim_contend_wait = 0; }
    zsim_magic_op(op);
}

/* Post a message to dst: its header line in dst's endpoint. Returns the FIN to wait for (its index + 1; 0: none). */
static __attribute__((noinline)) uint64_t tx_post(int dst, const void* buf, size_t n, int tag) {
    TxRank& R = *tl_tx;
    const uint64_t k = R.sseq[dst]++;
    TxHdr* h = hdr_at(dst, g_rank, k);
    if (h->seq != 0) {
        fprintf(stderr, "[pimid_mpi] rank %d: rank %d has not received %llu of this rank's messages (a header ring holds %llu); "
                "refusing to overwrite one\n", g_rank, dst, (unsigned long long)kRing, (unsigned long long)kRing);
        abort();
    }
    const TxWhere w = tx_here();
    uint8_t flags = (uint8_t)(!w.pe ? MF_HOST : (w.copy == 1 ? 0 : MF_PELOOP));
    uint8_t kind;
    uint64_t src = 0, fin1 = 0;
    if (n <= kInline) {
        kind = MF_INLINE;
    } else {
        kind = MF_PULL;
        if (w.pe) {
            src = (uint64_t)(uintptr_t)buf;   /* the receiver pulls the user's buffer, then FINs */
            fin1 = ++R.fpost[dst];
        } else {
            char* copy = (char*)malloc(n);    /* a host rank: copy 1, into host memory the receiver reads */
            if (!copy) { fprintf(stderr, "[pimid_mpi] rank %d: %zu-byte message copy failed\n", g_rank, n); abort(); }
            memcpy(copy, buf, n);
            src = (uint64_t)(uintptr_t)copy;
        }
    }
    flags |= kind;
    const uint64_t meta = (uint64_t)(uint32_t)n | ((uint64_t)(uint16_t)tag << 32) | ((uint64_t)kind << 48) | ((uint64_t)flags << 56);
    if (w.pe && w.copy == 1) {   /* the engine writes the line (and reads an inline payload first) */
        struct { uint64_t meta, src; char inl[kInline]; } img;
        img.meta = meta; img.src = src;
        if (kind == MF_INLINE && n) memcpy(img.inl, buf, n);   /* the image: runtime work; the engine prices the read */
        tx_engine(1, dst, (char*)h + 16, &img, kind == MF_INLINE ? 16 + n : 16, (kind == MF_INLINE && n) ? buf : nullptr);
    } else {   /* the rank's own stores (and loads of an inline payload) */
        RtPriced p;
        ((volatile uint64_t*)h)[2] = meta;
        ((volatile uint64_t*)h)[3] = src;
        if (kind == MF_INLINE && n) { if (w.pe) pe_copy(h->inl, (const char*)buf, n); else memcpy(h->inl, buf, n); }
    }
    tx_marker(ZSIM_MAGIC_OP_MPI_SEND, g_rank, dst, n, flags, 0);   /* the stamp: the sender's clock now */
    h->stamp = tl_mpi_params.sim_now;
    __atomic_store_n(&h->seq, k + 1, __ATOMIC_RELEASE);
    tx_ring(dst);
    return fin1;
}

/* Write the FIN of the pulled message just received from peer, into peer's endpoint. */
static __attribute__((noinline)) void tx_fin(int peer) {
    TxRank& R = *tl_tx;
    const uint64_t j = R.fsent[peer]++;
    TxFin* f = fin_at(peer, g_rank, j);
    if (f->seq != 0) {
        fprintf(stderr, "[pimid_mpi] rank %d: rank %d has not completed %llu sends to this rank (a FIN ring holds %llu)\n",
                g_rank, peer, (unsigned long long)kRing, (unsigned long long)kRing);
        abort();
    }
    const TxWhere w = tx_here();
    if (w.pe && w.copy == 1) tx_engine(1, peer, (char*)f + 16, (char*)f + 16, 0, nullptr);   /* one line write */
    else { RtPriced p; f->w[0] = j + 1; }   /* the rank's own store to the line */
    tx_marker(ZSIM_MAGIC_OP_MPI_SEND, g_rank, peer, 0, MF_FIN, 0);
    f->stamp = tl_mpi_params.sim_now;
    __atomic_store_n(&f->seq, j + 1, __ATOMIC_RELEASE);
    tx_ring(peer);
}

/* Wait until the sends to dst up to FIN index fin1 - 1 have completed (their FINs, in order). */
static __attribute__((noinline)) void tx_complete(int dst, uint64_t fin1) {
    TxRank& R = *tl_tx;
    while (R.fdone[dst] < fin1) {
        const uint64_t j = R.fdone[dst];
        TxFin* f = fin_at(g_rank, dst, j);
        mpi_comm_begin();
        if (__atomic_load_n(&f->seq, __ATOMIC_ACQUIRE) != j + 1)
            tx_wait(dst, [&]() { return __atomic_load_n(&f->seq, __ATOMIC_ACQUIRE) == j + 1; });
        const uint64_t stamp = f->stamp;
        f->seq = 0;
        tl_mpi_params.flags = MF_FIN;
        set_timing_recv(dst, g_rank, 0, stamp, 0);
        mpi_comm_end();
        zsim_magic_op(ZSIM_MAGIC_OP_MPI_RECV);   /* the sender goes on no earlier than the FIN */
        R.fdone[dst]++;
    }
}

/* Receive the next message from src into buf (at most n bytes). Returns the bytes; *tag_out its tag. */
static __attribute__((noinline)) size_t tx_recv(int src, void* buf, size_t n, int* tag_out) {
    TxRank& R = *tl_tx;
    const uint64_t k = R.rseq[src]++;
    TxHdr* h = hdr_at(g_rank, src, k);
    mpi_comm_begin();
    if (__atomic_load_n(&h->seq, __ATOMIC_ACQUIRE) != k + 1)
        tx_wait(src, [&]() { return __atomic_load_n(&h->seq, __ATOMIC_ACQUIRE) == k + 1; });
    tl_mpi_params.flags = h->flags;
    set_timing_recv(src, g_rank, h->bytes, h->stamp, 0);   /* in the window: nothing priced before the arrival */
    mpi_comm_end();
    zsim_magic_op(ZSIM_MAGIC_OP_MPI_RECV);   /* the receiver goes on no earlier than the stamp */
    const size_t m = (h->bytes < n) ? h->bytes : n;
    if (tag_out) *tag_out = h->tag;
    const TxWhere w = tx_here();
    if (h->kind == MF_INLINE) {
        if (w.pe && w.copy == 1) tx_engine(3, g_rank, buf, h->inl, m, nullptr);
        else { RtPriced p; if (w.pe) pe_copy((char*)buf, h->inl, m); else memcpy(buf, h->inl, m); }
    } else {
        const char* from = (const char*)(uintptr_t)h->src;
        if (w.pe && w.copy == 1) {
            tx_engine(2, src, buf, from, m, h);   /* the one copy: the engine reads the header, then pulls */
        } else {
            RtPriced p;
            (void)((volatile uint64_t*)h)[3];   /* the header's address word */
            if (w.pe) { tx_owner(src, from, m); pe_copy((char*)buf, from, m); tx_owner(-1, nullptr, 0); }
            else memcpy(buf, from, m);          /* a host rank: copy 2 from a host sender */
        }
        if (h->flags & MF_HOST) free((void*)from);   /* a host sender's copy */
        else tx_fin(src);                            /* the sender's buffer is free */
    }
    h->seq = 0;   /* the line is free */
    return m;
}

/* MPI_ANY_SOURCE: the source whose message this receive takes (inside the comm window it opens). */
static __attribute__((noinline)) int tx_any(void) {
    int src = -1;
    mpi_comm_begin();
    TxDoor& d = g_tx->door[g_rank];
    pthread_mutex_lock(&d.mu);
    for (;;) {
        volatile int64_t q[2] = { (int64_t)g_rank, -2 };
        rt_op_rdx(ZSIM_MAGIC_OP_MPI_ANYSRC, (uint64_t)(uintptr_t)q);
        if (q[1] >= 0) { src = (int)q[1]; break; }
        if (q[1] == -2) {   /* no simulator: the lowest source whose next message is posted */
            for (int s = 0; s < g_nranks && src < 0; s++)
                if (s != g_rank && __atomic_load_n(&hdr_at(g_rank, s, tl_tx->rseq[s])->seq, __ATOMIC_ACQUIRE) == tl_tx->rseq[s] + 1) src = s;
            if (src >= 0) break;
        }
        mpi_wait_peer(1, -1);
#ifdef PIMID_FULL_SYSTEM
        if (pimid_on_pe()) { pthread_cond_wait(&d.cv, &d.mu); continue; }   /* a PE: a pause loop (no system call, no vDSO) */
#endif
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100000;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&d.cv, &d.mu, &ts);
    }
    pthread_mutex_unlock(&d.mu);
    mpi_comm_end();
    return src;
}

/* MPI_Status: MPICH's layout (the workloads are MPICH builds; include/parallel_abstraction/pimid_mpi.h matches it) */
static void tx_status(MPI_Status* st, int src, int tag, size_t bytes) {
    if (!st || (uintptr_t)st == 1) return;   /* MPI_STATUS_IGNORE (MPICH: 1) */
    st->count_lo = (int)bytes;
    st->count_hi_and_cancelled = 0;
    st->MPI_SOURCE = src;
    st->MPI_TAG = tag;
    st->MPI_ERROR = MPI_SUCCESS;
}

/* The receives posted (MPI_Irecv) and not completed complete before this rank waits for anything else, in the order
 * they were posted: a receive's messages are matched in posting order, and a send waiting for its FIN never waits on
 * a peer that waits for this rank's receive. */
static __attribute__((noinline)) void tx_do_recv(TxReq& r) {
    int src = r.peer;
    if (src == MPI_ANY_SOURCE) src = tx_any();
    int tag = 0;
    r.got = tx_recv(src, r.buf, r.bytes, &tag);
    r.src = src; r.rtag = tag; r.done = true;
}
static __attribute__((noinline)) void tx_drain_recvs(void) {
    TxRank& R = *tl_tx;
    while (!R.pendRecv.empty()) {
        const int id = R.pendRecv.front();
        R.pendRecv.pop_front();
        tx_do_recv(R.req[(size_t)id]);
    }
}
static int tx_new_req(const TxReq& r) {
    TxRank& R = *tl_tx;
    int id;
    if (!R.freeReq.empty()) { id = R.freeReq.back(); R.freeReq.pop_back(); R.req[(size_t)id] = r; }
    else { id = (int)R.req.size(); R.req.push_back(r); }
    return id + 1;
}

/* the thread-mode state, built by the harness before any rank starts (pimid_thread_main) */
static bool tx_create(int nranks) {
    g_ep_slice = ((size_t)2 * (size_t)nranks * kRing * 64 + 4095) & ~(size_t)4095;
    const size_t bytes = g_ep_slice * (size_t)nranks;
#ifdef PIMID_FULL_SYSTEM
    /* OS mode: PE-local memory, rank r's slice in the units of PE r (the rank's PE), each page at its first touch */
    g_ep = (char*)pimid_map_local(bytes, g_ep_slice, 0);
    if (!g_ep) fprintf(stderr, "[pimid_mpi] the endpoints in PE-local memory: %s; in the process's memory instead\n", strerror(errno));
    /* every page present now, before the region: a rank's continuation reaches the endpoints through the page table
     * while their pages are present, and only the calling thread's contexts pin them (libpimid.h, pimid_map_local); each
     * page still goes to its rank's PE (the slot rule) */
    else memset(g_ep, 0, bytes);
#endif
    if (!g_ep) {   /* reserved, committed only where written (a header ring per source pair) */
        void* ep = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (ep == MAP_FAILED) { fprintf(stderr, "[pimid_mpi] endpoint region of %zu bytes failed\n", bytes); return false; }
        g_ep = (char*)ep;
    }
    const size_t txb = (sizeof(TxShared) + (size_t)nranks * sizeof(TxDoor) + 63) & ~(size_t)63;
    g_tx = (TxShared*)aligned_alloc(64, txb);
    g_hbar = (char*)aligned_alloc(64, (size_t)nranks * kHbarRounds * 64);
    if (!g_tx || !g_hbar) { fprintf(stderr, "[pimid_mpi] thread-mode state alloc failed\n"); return false; }
    memset((void*)g_tx, 0, txb);
    memset(g_hbar, 0, (size_t)nranks * kHbarRounds * 64);
    pthread_mutex_init(&g_tx->bar_mtx, nullptr);
    pthread_cond_init(&g_tx->bar_cv, nullptr);
    g_tx->barrier_gen = 1;
    for (int i = 0; i < nranks; i++) {
        pthread_mutex_init(&g_tx->door[i].mu, nullptr);
        pthread_cond_init(&g_tx->door[i].cv, nullptr);
    }
    return true;
}
/* each rank's thread, before its program starts: the endpoints and the rank this thread runs (MPI_PLACE) */
static void tx_place(int rank) {
    volatile uint64_t m[4] = { (uint64_t)(uintptr_t)g_ep, (uint64_t)g_ep_slice, (uint64_t)g_nranks, (uint64_t)rank };
    rt_op_rdx(ZSIM_MAGIC_OP_MPI_PLACE, (uint64_t)(uintptr_t)m);
}
static void tx_rank_init(void) {
    if (tl_tx) return;
    tl_tx = new TxRank();
    TxRank& R = *tl_tx;
    R.sseq.assign((size_t)g_nranks, 0); R.rseq.assign((size_t)g_nranks, 0);
    R.fpost.assign((size_t)g_nranks, 0); R.fsent.assign((size_t)g_nranks, 0); R.fdone.assign((size_t)g_nranks, 0);
}
/* ==== end of the one-copy transport ==== */

/* ---- MPI API ---- */

extern "C" {

int MPI_Init(int *argc, char ***argv) {
    (void)argc; (void)argv;

    /* 1.6 thread mode: the main harness already assigned this thread's rank
     * (TLS) and built the in-process region BEFORE any rank started. Every
     * rank-thread calls MPI_Init; each just registers its own params block. */
    if (g_thread_mode) {
        trace_init(g_rank);
        register_mpi_params();
        tx_rank_init();   /* (1.13.2) */
        /* 1.12.18: the rank's collective scratch is NOT
         * allocated or zeroed here (in co-sim this runs on the host before
         * offload); scratch_or_vec allocates it device-side at first use, inside
         * the runtime window. g_scr's entries start empty (calloc). */
        return MPI_SUCCESS;
    }

    if (g_initialized.exchange(true)) return MPI_SUCCESS;

    const char* env_n = getenv("PIMID_MPI_RANKS");
    const char* env_r = getenv("PIMID_MPI_RANK");
    g_nranks = env_n ? atoi(env_n) : 1;
    g_rank   = env_r ? atoi(env_r) : 0;
    if (g_nranks < 1) g_nranks = 1;
    if (g_rank < 0)   g_rank = 0;

    /* Cross-rank contention config (read once). Contention itself is always
     * active in detailed mode -- only the granularity is tunable here. */
    {
        const char* cp = getenv("PIMID_MPI_CONTEND_POINTS");
        if (cp && *cp) {
            long v = atol(cp);
            if (v < 1) v = 1;
            if (v > PIMID_MPI_CONTEND_MAX_POINTS) v = PIMID_MPI_CONTEND_MAX_POINTS;
            g_contend_points = (uint32_t)v;
        }
        const char* cd = getenv("PIMID_DEBUG_CONTEND");
        g_contend_dbg = (cd && cd[0] == '1') ? 1 : 0;
    }

    trace_init(g_rank);

    if (g_nranks == 1) {
        /* Solo run: no shm needed, MPI is a no-op transport. */
        register_mpi_params();
        return MPI_SUCCESS;
    }

    const char* shm_env = getenv("PIMID_MPI_SHM");
    if (shm_env && *shm_env) {
        snprintf(g_shm_name, sizeof(g_shm_name), "%s", shm_env);
    } else {
        /* Fallback: derive a name from PPID (the pimid launcher pid),
         * so siblings of the same launch agree on the same shm. */
        snprintf(g_shm_name, sizeof(g_shm_name), "/pimid_mpi_%d", (int)getppid());
    }

    if (!open_or_create_shm(g_rank, g_nranks, g_shm_name)) {
        return -1;
    }
    register_mpi_params();
    return MPI_SUCCESS;
}

/* (1.12.122): the binaries link the host MPI library only for its API; the guest
 * now loads this library under that library's name (see main.cpp,
 * guestMpiLibDir), so every MPI symbol the binaries use is defined here. */
int MPI_Abort(MPI_Comm comm, int errorcode) {
    (void)comm;
    fprintf(stderr, "[pimid_mpi] rank %d: MPI_Abort(%d)\n", g_rank, errorcode);
    fflush(nullptr);
    _exit(errorcode != 0 ? (errorcode & 0xff) : 1);   /* thread mode: every rank is a thread of this process */
}

int MPI_Finalize(void) {
    /* 1.6 thread mode: the region belongs to the harness (freed after all
     * rank-threads join); a rank finalizing must not unmap under its peers. */
    if (g_thread_mode) return MPI_SUCCESS;

    if (g_shared) {
        munmap(g_shared, g_shared_bytes);
        g_shared = nullptr;
    }
    if (g_shm_fd >= 0) {
        close(g_shm_fd);
        g_shm_fd = -1;
    }
    /* Rank 0 also unlinks the shm name so it doesn't outlive the launch. */
    if (g_we_created_shm && g_shm_name[0]) {
        shm_unlink(g_shm_name);
    }
    g_initialized.store(false);
    return MPI_SUCCESS;
}

int MPI_Comm_rank(MPI_Comm comm, int *rank) {
    (void)comm; *rank = g_rank;
    return MPI_SUCCESS;
}

int MPI_Comm_size(MPI_Comm comm, int *size) {
    (void)comm; *size = g_nranks;
    return MPI_SUCCESS;
}

/* ---- Point-to-point ---- */

/* 1.12.17: byte-level point-to-point under MPI_Send / MPI_Recv / MPI_Sendrecv
 * and the collectives. send_bytes and recv_bytes are the former bodies of
 * MPI_Send and MPI_Recv; xchg_bytes is the exchange step of the collective
 * algorithms (and of MPI_Sendrecv). (1.13.2): in thread mode they run the one-copy
 * transport (tx_*); the process-mode transport is unchanged. */
struct SendStamp { uint64_t send_time; uint64_t contend_wait; uint32_t msg_id; };

static SendStamp send_prelude(int dest, size_t nbytes) {   /* process mode */
    /* Emit the SEND timing op FIRST: it charges send latency on this core and
     * (under instrumentation) writes the current simulated time into
     * tl_mpi_params.sim_now, which we then stamp onto every chunk so the
     * receiver can rendezvous in simulated time. msg_id is incremented here. */
    inject_timing_send(g_rank, dest, nbytes);
    SendStamp st;
    st.send_time = tl_mpi_params.sim_now;
    st.msg_id    = (uint32_t)tl_mpi_params.msg_id;

    /* Reserve the shared contention point at the message's sim send-time and
     * charge the resulting queueing wait on this (sender) core. The reservation
     * duration is the REAL per-message NoC cost (noc_lat) the plugin just
     * computed from Garnet -- no magic flit constant. The same wait is stamped
     * onto each chunk so the receiver's rendezvous arrival accounts for it too.
     * Keyed on sim send-time -> independent of wall clock. The whole block
     * (occupancy lock spin + CONTEND op) is bracketed by the comm window so none
     * of it is counted -> instr counts stay pure compute and deterministic.
     * Applied ONLY in detailed mode (noc_detailed): analytical/simple -- the one
     * intentional approximation -- and native runs skip it automatically. */
    st.contend_wait = 0;
    if (tl_mpi_params.noc_detailed) {
        uint64_t dur = tl_mpi_params.noc_lat;
        mpi_comm_begin();
        st.contend_wait = contend_reserve(dest, st.send_time, dur);
        inject_contend(st.contend_wait);
        mpi_comm_end();
    }
    return st;
}

static uint32_t chunks_of(size_t nbytes) {
    return nbytes == 0 ? 1u
                       : (uint32_t)((nbytes + PIMID_MPI_MAX_MSG_BYTES - 1) / PIMID_MPI_MAX_MSG_BYTES);
}

static void send_chunk_at(int dest, int tag, const char* p, size_t nbytes,
                          uint32_t i, uint32_t n, const SendStamp& st) {
    const size_t off = (size_t)i * PIMID_MPI_MAX_MSG_BYTES;
    const size_t left = (nbytes > off) ? nbytes - off : 0;
    const uint32_t take = (uint32_t)((left < PIMID_MPI_MAX_MSG_BYTES) ? left : PIMID_MPI_MAX_MSG_BYTES);
    send_chunk(dest, tag, take ? p + off : nullptr, take, i, n, st.msg_id, st.send_time, st.contend_wait, nbytes);
}

static int send_bytes(const void* buf, size_t nbytes, int dest, int tag) {
    if (g_nranks <= 1) return MPI_SUCCESS;
    if (dest < 0 || dest >= g_nranks) return MPI_SUCCESS;
    if (g_thread_mode) {
        RtScope rs;   /* 1.12.18: the send's bookkeeping is runtime */
        const uint64_t fin1 = tx_post(dest, buf, nbytes, tag);
        tx_drain_recvs();   /* see tx_drain_recvs */
        if (fin1) tx_complete(dest, fin1);
        return MPI_SUCCESS;
    }
    const SendStamp st = send_prelude(dest, nbytes);
    const uint32_t n = chunks_of(nbytes);
    for (uint32_t i = 0; i < n; i++) send_chunk_at(dest, tag, (const char*)buf, nbytes, i, n, st);
    return MPI_SUCCESS;
}

/* (1.12.211): the process-mode receive, in its own frame. Its MessageSlot (a 64 KB payload) used to be a local of
 * recv_bytes, so every receive -- the thread-mode one, which never uses it, included -- entered a 64 KB frame whose
 * pages the compiler's stack probes write at entry: 16 stack stores per receive on the rank's PE (DRAM writes with
 * the stack in DRAM) and about 69 KB of stack span (a `pim.pe.stack: spm` run refused at the 8 KB reserve). The
 * frame is the runtime library's, not the workload's: a simulator artifact. noinline keeps the compiler from
 * folding it back into recv_bytes. */
static __attribute__((noinline)) size_t recv_bytes_process(char* p, size_t nbytes) {
    /* Receive until we've assembled a complete message (1+ chunks). For
     * the FIFO-matching policy this implementation has always used, we
     * receive chunks of the next message in order. */
    size_t written = 0;
    int last_src = -1;
    uint64_t send_time = 0;
    uint64_t contend_wait = 0;
    MessageSlot slot;
    do {
        recv_slot(&slot);
        if (last_src < 0) last_src = slot.src;
        send_time    = slot.sim_send_time;     /* all chunks share the stamp */
        contend_wait = slot.sim_contend_wait;  /* and the contention wait */
        size_t space = (nbytes > written) ? (nbytes - written) : 0;
        size_t take = (slot.size < space) ? slot.size : space;
        if (p && take > 0) memcpy(p + written, slot.payload, take);
        written += take;
    } while (slot.chunk_idx + 1 < slot.n_chunks);

    inject_timing_recv(last_src, g_rank, written, send_time, contend_wait);
    return written;
}

/* Returns the bytes received. source: a rank or MPI_ANY_SOURCE (thread mode). */
static size_t recv_bytes(void* buf, size_t nbytes, int source, MPI_Status* status = nullptr) {
    if (g_nranks <= 1) return 0;
    /* MPI_PROC_NULL (-1) recv is a no-op in real MPI; without this guard an
     * edge rank (e.g. stencil halo exchange) blocks forever on a mailbox no
     * rank will ever send to. Mirrors the dest guard in MPI_Send. (1.13.2):
     * MPI_ANY_SOURCE (-2, MPICH's value, as pimid_mpi.h) receives from any source,
     * in thread mode. */
    char* p = (char*)buf;
    if (g_thread_mode) {
        if (source != MPI_ANY_SOURCE && (source < 0 || source >= g_nranks)) return 0;
        RtScope rs;   /* 1.12.18 */
        tx_drain_recvs();   /* the receives posted earlier come first */
        if (source == MPI_ANY_SOURCE) source = tx_any();
        int tag = 0;
        const size_t got = tx_recv(source, p, nbytes, &tag);
        tx_status(status, source, tag, got);
        return got;
    }
    if (source < 0 || source >= g_nranks) return 0;
    return recv_bytes_process(p, nbytes);   /* (1.12.211): see recv_bytes_process */
}

/* One exchange step: send to dest and receive from source. Thread mode: post the
 * send, receive, then complete the send (its FIN), so any pairing of steps is
 * deadlock-free. Returns the bytes received. */
static size_t xchg_bytes(const void* sbuf, size_t sbytes, int dest,
                         void* rbuf, size_t rbytes, int source, MPI_Status* status = nullptr) {
    if (g_nranks <= 1) return 0;
    if (!g_thread_mode) {
        send_bytes(sbuf, sbytes, dest, 0);
        return recv_bytes(rbuf, rbytes, source);
    }
    RtScope rs;   /* 1.12.18 */
    tx_drain_recvs();
    const bool sOk = dest >= 0 && dest < g_nranks;
    const uint64_t fin1 = sOk ? tx_post(dest, sbuf, sbytes, 0) : 0;
    size_t got = 0;
    if (source == MPI_ANY_SOURCE) source = tx_any();
    if (source >= 0 && source < g_nranks) {
        int tag = 0;
        got = tx_recv(source, rbuf, rbytes, &tag);
        tx_status(status, source, tag, got);
    }
    if (fin1) tx_complete(dest, fin1);
    return got;
}

int MPI_Send(const void *buf, int count, MPI_Datatype datatype,
             int dest, int tag, MPI_Comm comm) {
    (void)comm;
    RtScope rs;   /* 1.12.18: argument bookkeeping is runtime */
    if (g_nranks <= 1) return MPI_SUCCESS;
    if (dest < 0 || dest >= g_nranks) return MPI_SUCCESS;
    return send_bytes(buf, (size_t)count * dtype_size(datatype), dest, tag);
}

int MPI_Recv(void *buf, int count, MPI_Datatype datatype,
             int source, int tag, MPI_Comm comm, MPI_Status *status) {
    (void)comm; (void)tag;
    RtScope rs;   /* 1.12.18: argument bookkeeping is runtime */
    if (g_nranks <= 1) return MPI_SUCCESS;
    recv_bytes(buf, (size_t)count * dtype_size(datatype), source, status);
    return MPI_SUCCESS;
}

int MPI_Sendrecv(const void *sendbuf, int sendcount, MPI_Datatype sendtype,
                 int dest, int sendtag,
                 void *recvbuf, int recvcount, MPI_Datatype recvtype,
                 int source, int recvtag,
                 MPI_Comm comm, MPI_Status *status) {
    (void)sendtag; (void)recvtag; (void)comm;
    RtScope rs;   /* 1.12.18: argument bookkeeping is runtime */
    if (g_nranks <= 1) return MPI_SUCCESS;
    const size_t sb = (dest >= 0 && dest < g_nranks) ? (size_t)sendcount * dtype_size(sendtype) : 0;
    const size_t rb = ((source >= 0 && source < g_nranks) || source == MPI_ANY_SOURCE) ? (size_t)recvcount * dtype_size(recvtype) : 0;
    xchg_bytes(sendbuf, sb, dest, recvbuf, rb, source, status);
    return MPI_SUCCESS;
}

/* ---- Non-blocking (1.13.2, thread mode: real requests) ----
 * MPI_Isend posts the message's header and returns; its MPI_Wait waits for the FIN of a pulled message. MPI_Irecv
 * records the receive; it completes when the rank next waits (see tx_drain_recvs). MPI_Waitall completes the posted
 * receives, then the sends, in posting order. Process mode keeps blocking calls. */
int MPI_Isend(const void *buf, int count, MPI_Datatype datatype,
              int dest, int tag, MPI_Comm comm, MPI_Request *request) {
    if (!g_thread_mode || g_nranks <= 1 || dest < 0 || dest >= g_nranks) {
        MPI_Send(buf, count, datatype, dest, tag, comm);
        *request = g_next_request.fetch_add(1);
        return MPI_SUCCESS;
    }
    RtScope rs;
    TxReq r = {};
    r.kind = 1; r.peer = dest; r.tag = tag;
    r.fin1 = tx_post(dest, buf, (size_t)count * dtype_size(datatype), tag);
    r.done = (r.fin1 == 0);
    *request = tx_new_req(r);
    return MPI_SUCCESS;
}

int MPI_Irecv(void *buf, int count, MPI_Datatype datatype,
              int source, int tag, MPI_Comm comm, MPI_Request *request) {
    if (!g_thread_mode || g_nranks <= 1) {
        MPI_Recv(buf, count, datatype, source, tag, comm, MPI_STATUS_IGNORE);
        *request = g_next_request.fetch_add(1);
        return MPI_SUCCESS;
    }
    RtScope rs;
    TxReq r = {};
    r.kind = 2; r.peer = source; r.tag = tag; r.buf = (char*)buf; r.bytes = (size_t)count * dtype_size(datatype);
    r.done = (source != MPI_ANY_SOURCE && (source < 0 || source >= g_nranks));   /* MPI_PROC_NULL */
    if (r.done) { r.src = source; r.got = 0; }
    const int id = tx_new_req(r);
    if (!r.done) tl_tx->pendRecv.push_back(id - 1);
    *request = id;
    return MPI_SUCCESS;
}

static __attribute__((noinline)) void tx_wait_req(MPI_Request* request, MPI_Status* status) {
    const int id = *request;
    if (id <= 0 || (size_t)id > tl_tx->req.size()) return;
    TxReq& r = tl_tx->req[(size_t)id - 1];
    if (r.kind == 2) {
        if (!r.done) tx_drain_recvs();   /* it, and the receives posted before it */
        tx_status(status, r.src, r.rtag, r.got);
    } else if (r.kind == 1) {
        tx_drain_recvs();
        if (!r.done) { tx_complete(r.peer, r.fin1); r.done = true; }
    }
    r.kind = 0;
    tl_tx->freeReq.push_back(id - 1);
    *request = MPI_REQUEST_NULL;
}

int MPI_Wait(MPI_Request *request, MPI_Status *status) {
    if (!g_thread_mode || !tl_tx || !request) return MPI_SUCCESS;
    RtScope rs;
    tx_wait_req(request, status);
    return MPI_SUCCESS;
}

int MPI_Waitall(int count, MPI_Request requests[], MPI_Status statuses[]) {
    if (!g_thread_mode || !tl_tx || !requests) return MPI_SUCCESS;
    RtScope rs;
    tx_drain_recvs();
    const bool ign = !statuses || (uintptr_t)statuses == 1;   /* MPI_STATUSES_IGNORE (MPICH: 1) */
    for (int i = 0; i < count; i++) tx_wait_req(&requests[i], ign ? nullptr : &statuses[i]);
    return MPI_SUCCESS;
}

/* ---- Collectives ---- */

int MPI_Barrier(MPI_Comm comm) {
    (void)comm;
    if (g_nranks <= 1) {
        zsim_magic_op(ZSIM_MAGIC_OP_MPI_BARRIER);
        return MPI_SUCCESS;
    }

    MPITRACE("barrier_enter");
    if (g_thread_mode) {
        RtScope rs;   /* 1.12.18: the barrier's bookkeeping is runtime */
        /* Cond-parked generation barrier + MAX-ARRIVAL RENDEZVOUS: every rank
         * publishes its arrival sim-time; the last arriver freezes the max as
         * the release time; every rank then ADVANCEs its core clock to that
         * release before the (deterministically priced) BARRIER op. Exit time
         * = f(arrivals) only -- futex wake order cannot touch it. */
        tx_drain_recvs();
        zsim_magic_op(ZSIM_MAGIC_OP_MPI_TIME);
        uint64_t my_arr = tl_mpi_params.sim_now;
        pthread_mutex_lock(&g_tx->bar_mtx);
        int gen = g_tx->barrier_gen;
        if (my_arr > g_tx->bar_max_arr) g_tx->bar_max_arr = my_arr;
        if (++g_tx->barrier_count >= g_nranks) {
            g_tx->barrier_count = 0;
            g_tx->bar_release = g_tx->bar_max_arr;
            g_tx->bar_max_arr = 0;
            g_tx->barrier_gen = gen + 1;
            pthread_cond_broadcast(&g_tx->bar_cv);
            tl_mpi_params.sim_send_time = g_tx->bar_release;
        } else {
            mpi_comm_begin();   /* frozen-clock bracket */
            while (g_tx->barrier_gen == gen) {
                mpi_wait_peer(2, -1);
                pthread_cond_wait(&g_tx->bar_cv, &g_tx->bar_mtx);
            }
            /* (1.12.177): the release is taken in the window: a waiter does nothing priced between the end
             * of its wait and its advance to the release */
            tl_mpi_params.sim_send_time = g_tx->bar_release;
            mpi_comm_end();
        }
        pthread_mutex_unlock(&g_tx->bar_mtx);
        zsim_magic_op(ZSIM_MAGIC_OP_MPI_ADVANCE);
        zsim_magic_op(ZSIM_MAGIC_OP_MPI_BARRIER);
        const bool host = !tx_here().pe;   /* after the op: an offloading rank enters its PE at its first barrier */
        rs.close();
        if (host) {
            /* (1.13.2) a host rank: its barrier's dissemination rounds as flag stores and loads through the host caches,
             * after the release (the rounds cannot end before the last arrival): round r stores into the flag line of
             * rank + 2^r and loads its own. The BARRIER op prices no device network for it. */
            const uint64_t g1 = ++tl_tx->barGen;
            for (int s = 1, r = 0; s < g_nranks && r < kHbarRounds; s <<= 1, r++) {
                const int to = (g_rank + s) % g_nranks;
                *(volatile uint64_t*)(g_hbar + ((size_t)to * kHbarRounds + (size_t)r) * 64) = g1;
                (void)*(volatile uint64_t*)(g_hbar + ((size_t)g_rank * kHbarRounds + (size_t)r) * 64);
            }
        } else {
            /* 1.12.18: the barrier primitive of the ranks sharing one PE, after the release */
            rt_event(RTK_MPI_BARRIER, (uint32_t)g_nranks);
        }
        return MPI_SUCCESS;
    }
    int gen = g_shared->barrier_gen;
    int pos = __sync_add_and_fetch(&g_shared->barrier_count, 1);
    MPITRACE("barrier_in gen=%d count=%d/%d", gen, pos, g_nranks);
    if (pos >= g_nranks) {
        g_shared->barrier_count = 0;
        __sync_synchronize();
        __sync_add_and_fetch(&g_shared->barrier_gen, 1);
        MPITRACE("barrier_release gen=%d", g_shared->barrier_gen);
    } else {
        /* Keep the core attached across the spin so the wall-clock poll is not
         * counted (and does not desynchronize per-rank instruction counts). */
        mpi_comm_begin();
        while (g_shared->barrier_gen == gen) {
            usleep(100);
        }
        mpi_comm_end();
    }
    MPITRACE("barrier_exit gen=%d", g_shared->barrier_gen);

    zsim_magic_op(ZSIM_MAGIC_OP_MPI_BARRIER);
    return MPI_SUCCESS;
}

/* ---- 1.12.17: MPICH's collective algorithms ----
 * The collectives run the algorithms of MPICH, chosen the way MPICH's
 * intra-communicator "auto" selection chooses them with its default
 * thresholds (Thakur, Rabenseifner and Gropp, "Optimization of Collective
 * Communication Operations in MPICH", IJHPCA 19(1):49-66, 2005; the MPICH 4
 * MPIR_CVAR_* defaults below). They used to route all data through rank 0,
 * one rank at a time. MPI_Reduce and MPI_Allreduce now also apply the
 * reduction operation at every step (they used to move the data only), as
 * MPICH does; MPI_Gatherv stays linear, as in MPICH. Every step is built on
 * send_bytes / recv_bytes / xchg_bytes, so it is priced like any message. */
static const size_t kBcastShortMsg    = 12288;    /* MPIR_CVAR_BCAST_SHORT_MSG_SIZE */
static const size_t kBcastLongMsg     = 524288;   /* MPIR_CVAR_BCAST_LONG_MSG_SIZE */
static const int    kBcastMinProcs    = 8;        /* MPIR_CVAR_BCAST_MIN_PROCS */
static const size_t kAllgatherShort   = 81920;    /* MPIR_CVAR_ALLGATHER_SHORT_MSG_SIZE */
static const size_t kAllgatherLong    = 524288;   /* MPIR_CVAR_ALLGATHER_LONG_MSG_SIZE */
static const size_t kReduceShort      = 2048;     /* MPIR_CVAR_REDUCE_SHORT_MSG_SIZE */
static const size_t kAllreduceShort   = 2048;     /* MPIR_CVAR_ALLREDUCE_SHORT_MSG_SIZE */
static const size_t kAlltoallShort    = 256;      /* MPIR_CVAR_ALLTOALL_SHORT_MSG_SIZE */
static const size_t kAlltoallMedium   = 32768;    /* MPIR_CVAR_ALLTOALL_MEDIUM_MSG_SIZE */
static const int    kAlltoallMinProcs = 8;        /* MPICH uses Bruck's alltoall from 8 processes */
static const void* const kInPlace = (const void*)-1;   /* MPICH's MPI_IN_PLACE */

static bool is_pof2(int n) { return n > 0 && (n & (n - 1)) == 0; }
static int pof2_floor(int n) { int p = 1; while (p * 2 <= n) p *= 2; return p; }

/* ---- reduction operations (MPI_Reduce_local) ---- */
enum RedOp { RO_SUM, RO_PROD, RO_MAX, RO_MIN, RO_LAND, RO_LOR, RO_LXOR, RO_BAND, RO_BOR, RO_BXOR };
enum RedType { RT_I8, RT_U8, RT_I16, RT_U16, RT_I32, RT_U32, RT_I64, RT_U64, RT_F32, RT_F64 };

static RedOp red_op(MPI_Op op) {
    switch ((uint32_t)op) {
        /* include/parallel_abstraction/pimid_mpi.h */
        case 1: return RO_SUM;  case 2: return RO_MAX;  case 3: return RO_MIN;  case 4: return RO_PROD;
        case 5: return RO_LAND; case 6: return RO_LOR;  case 7: return RO_BAND; case 8: return RO_BOR;
        /* MPICH mpi.h */
        case 0x58000001u: return RO_MAX;  case 0x58000002u: return RO_MIN;
        case 0x58000003u: return RO_SUM;  case 0x58000004u: return RO_PROD;
        case 0x58000005u: return RO_LAND; case 0x58000006u: return RO_BAND;
        case 0x58000007u: return RO_LOR;  case 0x58000008u: return RO_BOR;
        case 0x58000009u: return RO_LXOR; case 0x5800000au: return RO_BXOR;
        default: break;
    }
    fprintf(stderr, "[pimid_mpi] FATAL: MPI_Op handle 0x%08x is not supported by the shim's reductions "
            "(MPI_SUM/PROD/MAX/MIN/LAND/LOR/LXOR/BAND/BOR/BXOR of MPICH or pimid_mpi.h).\n", (unsigned)op);
    abort();
}

static RedType red_type(MPI_Datatype dt) {
    switch ((uint32_t)dt) {
        /* include/parallel_abstraction/pimid_mpi.h */
        case 1: return RT_I8;  case 2: return RT_I32; case 3: return RT_F32; case 4: return RT_F64;
        case 5: return RT_I64; case 6: return RT_U32; case 7: return RT_U64; case 8: return RT_U8;
        case 9: return RT_I64;
        /* MPICH mpi.h */
        case 0x4c000101u: case 0x4c000118u: case 0x4c000137u: return RT_I8;
        case 0x4c000102u: case 0x4c00010du: case 0x4c00013bu: case 0x4c00013fu: return RT_U8;
        case 0x4c000203u: case 0x4c000238u: return RT_I16;
        case 0x4c000204u: case 0x4c00023cu: return RT_U16;
        case 0x4c000405u: case 0x4c000439u: return RT_I32;
        case 0x4c000406u: case 0x4c00043du: return RT_U32;
        case 0x4c000807u: case 0x4c000809u: case 0x4c00083au: return RT_I64;
        case 0x4c000808u: case 0x4c000819u: case 0x4c00083eu: return RT_U64;
        case 0x4c00040au: return RT_F32;
        case 0x4c00080bu: return RT_F64;
        default: break;
    }
    fprintf(stderr, "[pimid_mpi] FATAL: MPI datatype handle 0x%08x cannot be reduced by the shim "
            "(integer, float and double builtins only).\n", (unsigned)dt);
    abort();
}

extern "C++" {   /* templates inside the shim's extern "C" block */
template <typename T> static void red_arith(RedOp o, const T* in, T* io, size_t n) {
    switch (o) {
        case RO_SUM:  for (size_t i = 0; i < n; i++) io[i] = in[i] + io[i]; return;
        case RO_PROD: for (size_t i = 0; i < n; i++) io[i] = in[i] * io[i]; return;
        case RO_MAX:  for (size_t i = 0; i < n; i++) if (in[i] > io[i]) io[i] = in[i]; return;
        case RO_MIN:  for (size_t i = 0; i < n; i++) if (in[i] < io[i]) io[i] = in[i]; return;
        case RO_LAND: for (size_t i = 0; i < n; i++) io[i] = (T)((in[i] != 0) && (io[i] != 0)); return;
        case RO_LOR:  for (size_t i = 0; i < n; i++) io[i] = (T)((in[i] != 0) || (io[i] != 0)); return;
        case RO_LXOR: for (size_t i = 0; i < n; i++) io[i] = (T)((in[i] != 0) != (io[i] != 0)); return;
        default: break;
    }
    fprintf(stderr, "[pimid_mpi] FATAL: bitwise MPI_Op on a floating-point datatype\n");
    abort();
}
}

extern "C++" {   /* templates inside the shim's extern "C" block */
template <typename T> static void red_int(RedOp o, const T* in, T* io, size_t n) {
    switch (o) {
        case RO_BAND: for (size_t i = 0; i < n; i++) io[i] = in[i] & io[i]; return;
        case RO_BOR:  for (size_t i = 0; i < n; i++) io[i] = in[i] | io[i]; return;
        case RO_BXOR: for (size_t i = 0; i < n; i++) io[i] = in[i] ^ io[i]; return;
        default: red_arith<T>(o, in, io, n); return;
    }
}
}

/* io = in (op) io, over n elements (MPI_Reduce_local; all supported ops commute). */
static void reduce_local(const void* in, void* io, size_t n, MPI_Datatype dt, MPI_Op op) {
    const RedOp o = red_op(op);
    const RedType ty = red_type(dt);
    rt_event(RTK_MPI_RED_STEP, 1);   /* 1.12.18: the combine step's primitive (default 0: the arithmetic below is simulated) */
    RtPriced pr;                     /* 1.12.18: the reduce arithmetic on user data is kernel work */
    switch (ty) {
        case RT_I8:  red_int<int8_t>(o, (const int8_t*)in, (int8_t*)io, n); return;
        case RT_U8:  red_int<uint8_t>(o, (const uint8_t*)in, (uint8_t*)io, n); return;
        case RT_I16: red_int<int16_t>(o, (const int16_t*)in, (int16_t*)io, n); return;
        case RT_U16: red_int<uint16_t>(o, (const uint16_t*)in, (uint16_t*)io, n); return;
        case RT_I32: red_int<int32_t>(o, (const int32_t*)in, (int32_t*)io, n); return;
        case RT_U32: red_int<uint32_t>(o, (const uint32_t*)in, (uint32_t*)io, n); return;
        case RT_I64: red_int<int64_t>(o, (const int64_t*)in, (int64_t*)io, n); return;
        case RT_U64: red_int<uint64_t>(o, (const uint64_t*)in, (uint64_t*)io, n); return;
        case RT_F32: red_arith<float>(o, (const float*)in, (float*)io, n); return;
        case RT_F64: red_arith<double>(o, (const double*)in, (double*)io, n); return;
    }
}

/* ---- MPI_Bcast ---- */
static void bcast_binomial(char* buf, size_t nbytes, int root) {
    const int P = g_nranks, rel = (g_rank - root + P) % P;
    int mask = 1;
    while (mask < P) {
        if (rel & mask) { recv_bytes(buf, nbytes, (g_rank - mask + P) % P); break; }
        mask <<= 1;
    }
    mask >>= 1;
    while (mask > 0) {
        if (rel + mask < P) send_bytes(buf, nbytes, (g_rank + mask) % P, 0);
        mask >>= 1;
    }
}

/* Binomial scatter of P pieces of ss bytes (the last ones short or empty).
 * Returns how many bytes this rank holds from the start of its own piece. */
static size_t bcast_scatter(char* buf, size_t nbytes, size_t ss, int root) {
    const int P = g_nranks, rel = (g_rank - root + P) % P;
    size_t curr = (rel == 0) ? nbytes : 0;
    int mask = 1;
    while (mask < P) {
        if (rel & mask) {
            const size_t off = (size_t)rel * ss;
            curr = (off < nbytes) ? recv_bytes(buf + off, nbytes - off, (g_rank - mask + P) % P) : 0;
            break;
        }
        mask <<= 1;
    }
    mask >>= 1;
    while (mask > 0) {
        if (rel + mask < P) {
            const size_t keep = ss * (size_t)mask;
            if (curr > keep) {
                send_bytes(buf + (size_t)(rel + mask) * ss, curr - keep, (g_rank + mask) % P, 0);
                curr = keep;
            }
        }
        mask >>= 1;
    }
    return curr;
}

static void bcast_scatter_rd_allgather(char* buf, size_t nbytes, int root) {   /* P a power of two */
    const int P = g_nranks, rel = (g_rank - root + P) % P;
    const size_t ss = (nbytes + P - 1) / P;
    size_t curr = bcast_scatter(buf, nbytes, ss, root);
    for (int mask = 1, i = 0; mask < P; mask <<= 1, i++) {
        const int rdst = rel ^ mask, dst = (rdst + root) % P;
        const size_t soff = (size_t)((rel >> i) << i) * ss;
        const size_t roff = (size_t)((rdst >> i) << i) * ss;
        curr += xchg_bytes(buf + (soff < nbytes ? soff : 0), curr, dst,
                           buf + (roff < nbytes ? roff : 0), roff < nbytes ? nbytes - roff : 0, dst);
    }
}

static void bcast_scatter_ring_allgather(char* buf, size_t nbytes, int root) {
    const int P = g_nranks;
    const size_t ss = (nbytes + P - 1) / P;
    bcast_scatter(buf, nbytes, ss, root);
    const int left = (P + g_rank - 1) % P, right = (g_rank + 1) % P;
    int j = g_rank, jnext = left;
    for (int i = 1; i < P; i++) {
        const size_t rj = (size_t)((j - root + P) % P) * ss, rjn = (size_t)((jnext - root + P) % P) * ss;
        const size_t rcount = rj < nbytes ? (nbytes - rj < ss ? nbytes - rj : ss) : 0;
        const size_t lcount = rjn < nbytes ? (nbytes - rjn < ss ? nbytes - rjn : ss) : 0;
        xchg_bytes(buf + (rcount ? rj : 0), rcount, right, buf + (lcount ? rjn : 0), lcount, left);
        j = jnext;
        jnext = (P + jnext - 1) % P;
    }
}

int MPI_Bcast(void *buffer, int count, MPI_Datatype datatype,
              int root, MPI_Comm comm) {
    (void)comm;
    RtScope rs; CollScope cs;   /* 1.12.18: the collective's bookkeeping is runtime; its messages are collective steps */
    if (g_nranks <= 1) return MPI_SUCCESS;
    const size_t nbytes = (size_t)count * dtype_size(datatype);
    char* buf = (char*)buffer;
    if (nbytes < kBcastShortMsg || g_nranks < kBcastMinProcs) bcast_binomial(buf, nbytes, root);
    else if (nbytes < kBcastLongMsg && is_pof2(g_nranks)) bcast_scatter_rd_allgather(buf, nbytes, root);
    else bcast_scatter_ring_allgather(buf, nbytes, root);
    return MPI_SUCCESS;
}

/* ---- MPI_Allgather / MPI_Allgatherv (byte counts and displacements) ---- */
static void allgatherv_rd(char* rbuf, const std::vector<size_t>& cnt, const std::vector<size_t>& dsp) {   /* P a power of two */
    const int P = g_nranks, rank = g_rank;
    /* MPICH gathers into a contiguous buffer laid out by rank; when the
     * displacements already are that layout, the receive buffer is used. */
    std::vector<size_t> pos(P + 1, 0);
    for (int j = 0; j < P; j++) pos[j + 1] = pos[j] + cnt[j];
    bool contiguous = true;
    for (int j = 0; j < P; j++) if (dsp[j] != dsp[0] + pos[j]) contiguous = false;
    std::vector<char> tmp;
    char* w = rbuf + dsp[0];
    if (!contiguous) { w = scratch_or_vec(0, pos[P] ? pos[P] : 1, tmp); priced_memcpy(w + pos[rank], rbuf + dsp[rank], cnt[rank]); }
    size_t curr = cnt[rank];
    for (int mask = 1, i = 0; mask < P; mask <<= 1, i++) {
        const int dst = rank ^ mask, dtr = (dst >> i) << i, mtr = (rank >> i) << i;
        curr += xchg_bytes(w + pos[mtr], curr, dst, w + pos[dtr], pos[P] - pos[dtr], dst);
    }
    if (!contiguous)
        for (int j = 0; j < P; j++) if (j != rank) priced_memcpy(rbuf + dsp[j], w + pos[j], cnt[j]);
}

static void allgatherv_bruck(char* rbuf, const std::vector<size_t>& cnt, const std::vector<size_t>& dsp) {
    const int P = g_nranks, rank = g_rank;
    std::vector<size_t> rpos(P + 1, 0);   /* block j of the work buffer is rank (rank + j) % P's */
    for (int j = 0; j < P; j++) rpos[j + 1] = rpos[j] + cnt[(rank + j) % P];
    char w[kAllgatherShort];              /* total < kAllgatherShort: on this rank's own stack */
    priced_memcpy(w, rbuf + dsp[rank], cnt[rank]);
    int pof2 = 1;
    while (pof2 <= P / 2) {
        xchg_bytes(w, rpos[pof2], (rank - pof2 + P) % P, w + rpos[pof2], rpos[2 * pof2] - rpos[pof2], (rank + pof2) % P);
        pof2 *= 2;
    }
    const int rem = P - pof2;
    if (rem)
        xchg_bytes(w, rpos[rem], (rank - pof2 + P) % P, w + rpos[pof2], rpos[pof2 + rem] - rpos[pof2], (rank + pof2) % P);
    for (int j = 1; j < P; j++) priced_memcpy(rbuf + dsp[(rank + j) % P], w + rpos[j], cnt[(rank + j) % P]);
}

static void allgatherv_ring(char* rbuf, const std::vector<size_t>& cnt, const std::vector<size_t>& dsp) {
    const int P = g_nranks;
    const int left = (P + g_rank - 1) % P, right = (g_rank + 1) % P;
    int j = g_rank, jnext = left;
    for (int i = 1; i < P; i++) {
        xchg_bytes(rbuf + dsp[j], cnt[j], right, rbuf + dsp[jnext], cnt[jnext], left);
        j = jnext;
        jnext = (P + jnext - 1) % P;
    }
}

static void allgatherv_bytes(const void* sendbuf, size_t sbytes, char* rbuf,
                             const std::vector<size_t>& cnt, const std::vector<size_t>& dsp) {
    if (sendbuf != kInPlace && sendbuf && rbuf)
        priced_memcpy(rbuf + dsp[g_rank], sendbuf, sbytes < cnt[g_rank] ? sbytes : cnt[g_rank]);
    if (g_nranks <= 1) return;
    size_t total = 0;
    for (int j = 0; j < g_nranks; j++) total += cnt[j];
    if (total < kAllgatherLong && is_pof2(g_nranks)) allgatherv_rd(rbuf, cnt, dsp);
    else if (total < kAllgatherShort) allgatherv_bruck(rbuf, cnt, dsp);
    else allgatherv_ring(rbuf, cnt, dsp);
}

int MPI_Allgather(const void *sendbuf, int sendcount, MPI_Datatype sendtype,
                  void *recvbuf, int recvcount, MPI_Datatype recvtype,
                  MPI_Comm comm) {
    (void)comm;
    RtScope rs; CollScope cs;   /* 1.12.18: the collective's bookkeeping is runtime; its messages are collective steps */
    const size_t blk = (size_t)recvcount * dtype_size(recvtype);
    const size_t sb = (sendbuf == kInPlace) ? 0 : (size_t)sendcount * dtype_size(sendtype);
    std::vector<size_t> cnt(g_nranks, blk), dsp(g_nranks);
    for (int j = 0; j < g_nranks; j++) dsp[j] = (size_t)j * blk;
    allgatherv_bytes(sendbuf, sb, (char*)recvbuf, cnt, dsp);
    return MPI_SUCCESS;
}

int MPI_Allgatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype,
                   void *recvbuf, const int *recvcounts, const int *displs,
                   MPI_Datatype recvtype, MPI_Comm comm) {
    (void)comm;
    RtScope rs; CollScope cs;   /* 1.12.18: the collective's bookkeeping is runtime; its messages are collective steps */
    const size_t ext = dtype_size(recvtype);
    const size_t sb = (sendbuf == kInPlace) ? 0 : (size_t)sendcount * dtype_size(sendtype);
    std::vector<size_t> cnt(g_nranks), dsp(g_nranks);
    for (int j = 0; j < g_nranks; j++) { cnt[j] = (size_t)recvcounts[j] * ext; dsp[j] = (size_t)displs[j] * ext; }
    allgatherv_bytes(sendbuf, sb, (char*)recvbuf, cnt, dsp);
    return MPI_SUCCESS;
}

/* ---- MPI_Reduce / MPI_Allreduce ---- */
/* Piece layout of the reduce-scatter (Rabenseifner) algorithms, in elements. */
static void rs_pieces(int count, int pof2, std::vector<int>& cnts, std::vector<int>& disps) {
    cnts.assign(pof2, count / pof2);
    for (int i = 0; i < count % pof2; i++) cnts[i]++;
    disps.assign(pof2, 0);
    for (int i = 1; i < pof2; i++) disps[i] = disps[i - 1] + cnts[i - 1];
}
static size_t rs_sum(const std::vector<int>& cnts, int a, int b) { size_t s = 0; for (int i = a; i < b; i++) s += (size_t)cnts[i]; return s; }

/* The piece range [send_idx, last_idx) survivor newrank holds after the recursive halving below. */
static void halving_final_idx(int newrank, int pof2, int* send_idx_out, int* last_idx_out) {
    int send_idx = 0, recv_idx = 0, last_idx = pof2;
    for (int mask = 1; mask < pof2; ) {
        if (newrank < (newrank ^ mask)) send_idx = recv_idx + pof2 / (mask * 2);
        else recv_idx = send_idx + pof2 / (mask * 2);
        send_idx = recv_idx;
        mask <<= 1;
        if (mask < pof2) last_idx = recv_idx + pof2 / mask;
    }
    *send_idx_out = send_idx;
    *last_idx_out = last_idx;
}

/* Recursive halving among the pof2 survivors (real rank of survivor k: realOf).
 * On return [send_idx, last_idx) of acc holds this rank's reduced pieces. */
extern "C++" {   /* templates inside the shim's extern "C" block */
template <typename RealOf>
static void reduce_scatter_halving(char* acc, char* tmp, int newrank, int pof2, const std::vector<int>& cnts,
                                   const std::vector<int>& disps, size_t ext, MPI_Datatype dt, MPI_Op op,
                                   RealOf realOf, int* send_idx_out, int* last_idx_out) {
    int send_idx = 0, recv_idx = 0, last_idx = pof2;
    for (int mask = 1; mask < pof2; ) {
        const int newdst = newrank ^ mask, dst = realOf(newdst);
        size_t send_cnt, recv_cnt;
        if (newrank < newdst) {
            send_idx = recv_idx + pof2 / (mask * 2);
            send_cnt = rs_sum(cnts, send_idx, last_idx);
            recv_cnt = rs_sum(cnts, recv_idx, send_idx);
        } else {
            recv_idx = send_idx + pof2 / (mask * 2);
            send_cnt = rs_sum(cnts, send_idx, recv_idx);
            recv_cnt = rs_sum(cnts, recv_idx, last_idx);
        }
        xchg_bytes(acc + (size_t)disps[send_idx] * ext, send_cnt * ext, dst,
                   tmp + (size_t)disps[recv_idx] * ext, recv_cnt * ext, dst);
        reduce_local(tmp + (size_t)disps[recv_idx] * ext, acc + (size_t)disps[recv_idx] * ext, recv_cnt, dt, op);
        send_idx = recv_idx;
        mask <<= 1;
        if (mask < pof2) last_idx = recv_idx + pof2 / mask;
    }
    *send_idx_out = send_idx;
    *last_idx_out = last_idx;
}
}

static void allreduce_bytes(char* acc, int count, MPI_Datatype dt, size_t ext, MPI_Op op) {
    const int P = g_nranks, rank = g_rank;
    const size_t n = (size_t)count * ext;
    const int pof2 = pof2_floor(P), rem = P - pof2;
    std::vector<char> tmpv;   /* 1.12.18: per-rank scratch under the PIM runtime */
    char* tmp = scratch_or_vec(0, n ? n : 1, tmpv);
    int newrank;
    if (rank < 2 * rem) {   /* the first 2*rem ranks fold pairwise; the odd one survives */
        if (rank % 2 == 0) { send_bytes(acc, n, rank + 1, 0); newrank = -1; }
        else { recv_bytes(tmp, n, rank - 1); reduce_local(tmp, acc, count, dt, op); newrank = rank / 2; }
    } else newrank = rank - rem;
    auto realOf = [rem](int nr) { return (nr < rem) ? nr * 2 + 1 : nr + rem; };
    if (newrank != -1) {
        if (n <= kAllreduceShort || count < pof2) {   /* recursive doubling */
            for (int mask = 1; mask < pof2; mask <<= 1) {
                const int dst = realOf(newrank ^ mask);
                xchg_bytes(acc, n, dst, tmp, n, dst);
                reduce_local(tmp, acc, count, dt, op);
            }
        } else {                                      /* Rabenseifner: reduce-scatter + allgather */
            std::vector<int> cnts, disps;
            rs_pieces(count, pof2, cnts, disps);
            int send_idx, last_idx;
            reduce_scatter_halving(acc, tmp, newrank, pof2, cnts, disps, ext, dt, op, realOf, &send_idx, &last_idx);
            int recv_idx = 0;
            for (int mask = pof2 >> 1; mask > 0; mask >>= 1) {
                const int newdst = newrank ^ mask, dst = realOf(newdst);
                size_t send_cnt, recv_cnt;
                if (newrank < newdst) {
                    if (mask != pof2 / 2) last_idx = last_idx + pof2 / (mask * 2);
                    recv_idx = send_idx + pof2 / (mask * 2);
                    send_cnt = rs_sum(cnts, send_idx, recv_idx);
                    recv_cnt = rs_sum(cnts, recv_idx, last_idx);
                } else {
                    recv_idx = send_idx - pof2 / (mask * 2);
                    send_cnt = rs_sum(cnts, send_idx, last_idx);
                    recv_cnt = rs_sum(cnts, recv_idx, send_idx);
                }
                xchg_bytes(acc + (size_t)disps[send_idx] * ext, send_cnt * ext, dst,
                           acc + (size_t)disps[recv_idx] * ext, recv_cnt * ext, dst);
                if (newrank > newdst) send_idx = recv_idx;
            }
        }
    }
    if (rank < 2 * rem) {   /* hand the result back to the folded ranks */
        if (rank % 2) send_bytes(acc, n, rank - 1, 0);
        else recv_bytes(acc, n, rank + 1);
    }
}

int MPI_Allreduce(const void *sendbuf, void *recvbuf, int count,
                  MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) {
    (void)comm;
    RtScope rs; CollScope cs;   /* 1.12.18: the collective's bookkeeping is runtime; its messages are collective steps */
    const size_t ext = dtype_size(datatype);
    if (sendbuf != kInPlace && sendbuf && recvbuf) priced_memcpy(recvbuf, sendbuf, (size_t)count * ext);
    if (g_nranks <= 1) return MPI_SUCCESS;
    allreduce_bytes((char*)recvbuf, count, datatype, ext, op);
    return MPI_SUCCESS;
}

static void reduce_binomial(char* acc, int count, MPI_Datatype dt, size_t ext, MPI_Op op, int root) {
    const int P = g_nranks, rel = (g_rank - root + P) % P;
    const size_t n = (size_t)count * ext;
    std::vector<char> tmpv;   /* 1.12.18: per-rank scratch under the PIM runtime */
    char* tmp = scratch_or_vec(0, n ? n : 1, tmpv);
    for (int mask = 1; mask < P; mask <<= 1) {
        if ((mask & rel) == 0) {
            const int src = rel | mask;
            if (src < P) {
                recv_bytes(tmp, n, (src + root) % P);
                reduce_local(tmp, acc, count, dt, op);
            }
        } else {
            send_bytes(acc, n, ((rel & ~mask) + root) % P, 0);
            break;
        }
    }
}

static void reduce_scatter_gather(char* acc, int count, MPI_Datatype dt, size_t ext, MPI_Op op, int root) {
    const int P = g_nranks, rank = g_rank;
    const size_t n = (size_t)count * ext;
    const int pof2 = pof2_floor(P), rem = P - pof2;
    std::vector<char> tmpv;   /* 1.12.18: per-rank scratch under the PIM runtime */
    char* tmp = scratch_or_vec(0, n ? n : 1, tmpv);
    int newrank;
    if (rank < 2 * rem) {   /* the first 2*rem ranks fold pairwise; the even one survives */
        if (rank % 2 != 0) { send_bytes(acc, n, rank - 1, 0); newrank = -1; }
        else { recv_bytes(tmp, n, rank + 1); reduce_local(tmp, acc, count, dt, op); newrank = rank / 2; }
    } else newrank = rank - rem;
    auto realOf = [rem](int nr) { return (nr < rem) ? nr * 2 : nr + rem; };
    std::vector<int> cnts, disps;
    rs_pieces(count, pof2, cnts, disps);
    int send_idx = 0, last_idx = pof2;
    if (newrank != -1)
        reduce_scatter_halving(acc, tmp, newrank, pof2, cnts, disps, ext, dt, op, realOf, &send_idx, &last_idx);
    /* The root's survivor is newroot. A folded (odd) root takes over its
     * partner's role: the partner hands it the pieces it reduced and leaves. */
    const bool rootFolded = (root < 2 * rem) && (root % 2 != 0);
    const int newroot = (root < 2 * rem) ? root / 2 : root - rem;
    if (rootFolded) {
        int ps = 0, pl = pof2;
        halving_final_idx(newroot, pof2, &ps, &pl);
        const size_t off = (size_t)disps[ps] * ext, nb = rs_sum(cnts, ps, pl) * ext;
        if (rank == root) {
            recv_bytes(acc + off, nb, root - 1);
            newrank = newroot; send_idx = ps; last_idx = pl;
        } else if (rank == root - 1) {
            send_bytes(acc + off, nb, root, 0);
            newrank = -1;
        }
    }
    if (newrank == -1) return;
    int j = 0, mask = 1;
    while (mask < pof2) { mask <<= 1; j++; }
    mask >>= 1; j--;
    int recv_idx = 0;
    while (mask > 0) {
        const int newdst = newrank ^ mask;
        int dst = realOf(newdst);
        if (rootFolded && newdst == newroot) dst = root;
        const int newdst_tree_root = (newdst >> j) << j, newroot_tree_root = (newroot >> j) << j;
        size_t send_cnt, recv_cnt;
        if (newrank < newdst) {
            if (mask != pof2 / 2) last_idx = last_idx + pof2 / (mask * 2);
            recv_idx = send_idx + pof2 / (mask * 2);
            send_cnt = rs_sum(cnts, send_idx, recv_idx);
            recv_cnt = rs_sum(cnts, recv_idx, last_idx);
        } else {
            recv_idx = send_idx - pof2 / (mask * 2);
            send_cnt = rs_sum(cnts, send_idx, last_idx);
            recv_cnt = rs_sum(cnts, recv_idx, send_idx);
        }
        if (newdst_tree_root == newroot_tree_root) {
            send_bytes(acc + (size_t)disps[send_idx] * ext, send_cnt * ext, dst, 0);
            break;
        }
        recv_bytes(acc + (size_t)disps[recv_idx] * ext, recv_cnt * ext, dst);
        if (newrank > newdst) send_idx = recv_idx;
        mask >>= 1; j--;
    }
}

int MPI_Reduce(const void *sendbuf, void *recvbuf, int count,
               MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm) {
    (void)comm;
    RtScope rs; CollScope cs;   /* 1.12.18: the collective's bookkeeping is runtime; its messages are collective steps */
    const size_t ext = dtype_size(datatype), n = (size_t)count * ext;
    const bool isRoot = (g_rank == root);
    if (g_nranks <= 1) {
        if (sendbuf != kInPlace && sendbuf && recvbuf) priced_memcpy(recvbuf, sendbuf, n);
        return MPI_SUCCESS;
    }
    /* The running result: the root's recvbuf, a scratch buffer elsewhere. */
    std::vector<char> accv;
    char* acc;
    if (isRoot && recvbuf) acc = (char*)recvbuf;
    else acc = scratch_or_vec(1, n ? n : 1, accv);   /* 1.12.18: per-rank scratch under the PIM runtime */
    if (!(isRoot && sendbuf == kInPlace) && sendbuf) priced_memcpy(acc, sendbuf, n);
    if (n > kReduceShort && count >= pof2_floor(g_nranks)) reduce_scatter_gather(acc, count, datatype, ext, op, root);
    else reduce_binomial(acc, count, datatype, ext, op, root);
    return MPI_SUCCESS;
}

/* ---- MPI_Gather / MPI_Scatter (binomial) and MPI_Gatherv (linear) ---- */
int MPI_Gather(const void *sendbuf, int sendcount, MPI_Datatype sendtype,
               void *recvbuf, int recvcount, MPI_Datatype recvtype,
               int root, MPI_Comm comm) {
    (void)comm;
    RtScope rs; CollScope cs;   /* 1.12.18: the collective's bookkeeping is runtime; its messages are collective steps */
    const int P = g_nranks, rel = (g_rank - root + P) % P;
    const size_t blk = (g_rank == root) ? (size_t)recvcount * dtype_size(recvtype)
                                        : (size_t)sendcount * dtype_size(sendtype);
    char* rbuf = (char*)recvbuf;
    if (P <= 1) {
        if (sendbuf != kInPlace && sendbuf && rbuf) priced_memcpy(rbuf, sendbuf, blk);
        return MPI_SUCCESS;
    }
    /* This rank's subtree, in relative rank order, starts with its own block. */
    int sub = 1;
    while (sub < P && !(rel & sub)) sub <<= 1;
    if (rel == 0) sub = P;
    else if (sub > P - rel) sub = P - rel;
    std::vector<char> tmp;
    char* w;
    if (rel == 0 && root == 0) w = rbuf;
    else if (sub == 1) w = (char*)sendbuf;   /* a leaf sends its own block */
    else w = scratch_or_vec(0, (size_t)sub * blk, tmp);   /* 1.12.18 */
    const char* own = (sendbuf == kInPlace) ? rbuf + (size_t)root * blk : (const char*)sendbuf;
    if (w != own && w != (char*)sendbuf && own) priced_memcpy(w, own, blk);
    size_t curr = 1;
    for (int mask = 1; mask < P; mask <<= 1) {
        if ((rel & mask) == 0) {
            const int src = rel | mask;
            if (src < P) {
                const size_t nb = (size_t)((mask < P - src) ? mask : P - src);
                recv_bytes(w + (size_t)mask * blk, nb * blk, (src + root) % P);
                curr += nb;
            }
        } else {
            send_bytes(w, curr * blk, ((rel & ~mask) + root) % P, 0);
            break;
        }
    }
    if (rel == 0 && root != 0)
        for (int j = 0; j < P; j++) priced_memcpy(rbuf + (size_t)((j + root) % P) * blk, w + (size_t)j * blk, blk);
    return MPI_SUCCESS;
}

int MPI_Scatter(const void *sendbuf, int sendcount, MPI_Datatype sendtype,
                void *recvbuf, int recvcount, MPI_Datatype recvtype,
                int root, MPI_Comm comm) {
    (void)comm;
    RtScope rs; CollScope cs;   /* 1.12.18: the collective's bookkeeping is runtime; its messages are collective steps */
    const int P = g_nranks, rel = (g_rank - root + P) % P;
    const size_t blk = (g_rank == root) ? (size_t)sendcount * dtype_size(sendtype)
                                        : (size_t)recvcount * dtype_size(recvtype);
    const char* sbuf = (const char*)sendbuf;
    if (P <= 1) {
        if (recvbuf != kInPlace && recvbuf && sbuf) priced_memcpy(recvbuf, sbuf, blk);
        return MPI_SUCCESS;
    }
    int sub = 1;
    while (sub < P && !(rel & sub)) sub <<= 1;
    if (rel == 0) sub = P;
    else if (sub > P - rel) sub = P - rel;
    std::vector<char> tmp;
    const char* w;
    size_t curr;
    if (rel == 0) {
        if (root == 0) w = sbuf;
        else {
            char* const t = scratch_or_vec(0, (size_t)P * blk, tmp);   /* 1.12.18 */
            for (int j = 0; j < P; j++) priced_memcpy(t + (size_t)j * blk, sbuf + (size_t)((j + root) % P) * blk, blk);
            w = t;
        }
        curr = (size_t)P;
    } else {
        int mask = 1;
        while (!(rel & mask)) mask <<= 1;
        const int parent = (g_rank - mask + P) % P;
        if (sub == 1) { recv_bytes(recvbuf, blk, parent); return MPI_SUCCESS; }   /* a leaf */
        char* const t = scratch_or_vec(0, (size_t)sub * blk, tmp);   /* 1.12.18 */
        recv_bytes(t, (size_t)sub * blk, parent);
        w = t;
        curr = (size_t)sub;
    }
    int mask = 1;
    while (mask < P && !(rel & mask)) mask <<= 1;
    for (mask >>= 1; mask > 0; mask >>= 1) {
        if (rel + mask < P && curr > (size_t)mask) {
            send_bytes(w + (size_t)mask * blk, (curr - (size_t)mask) * blk, (g_rank + mask) % P, 0);
            curr = (size_t)mask;
        }
    }
    if (recvbuf != kInPlace && recvbuf) priced_memcpy(recvbuf, w, blk);
    return MPI_SUCCESS;
}

int MPI_Gatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype,
                void *recvbuf, const int *recvcounts, const int *displs,
                MPI_Datatype recvtype, int root, MPI_Comm comm) {
    (void)comm;
    RtScope rs; CollScope cs;   /* 1.12.18: the collective's bookkeeping is runtime; its messages are collective steps */
    /* Linear, as MPICH's MPIR_Gatherv_allcomm_linear. */
    size_t rtsz = dtype_size(recvtype);
    if (g_rank != root) {
        MPI_Send(sendbuf, sendcount, sendtype, root, 0, comm);
    } else {
        char* rbuf = (char*)recvbuf;
        for (int i = 0; i < g_nranks; i++) {
            if (i == root) {
                if (sendbuf && sendbuf != kInPlace && rbuf)
                    priced_memcpy(rbuf + (size_t)displs[i] * rtsz, sendbuf,
                           (size_t)sendcount * dtype_size(sendtype));
            } else {
                MPI_Recv(rbuf + (size_t)displs[i] * rtsz, recvcounts[i], recvtype,
                         i, 0, comm, MPI_STATUS_IGNORE);
            }
        }
    }
    return MPI_SUCCESS;
}

/* ---- MPI_Alltoall: Bruck (short), scattered (medium), pairwise (long) ---- */
int MPI_Alltoall(const void *sendbuf, int sendcount, MPI_Datatype sendtype,
                 void *recvbuf, int recvcount, MPI_Datatype recvtype,
                 MPI_Comm comm) {
    (void)comm;
    RtScope rs; CollScope cs;   /* 1.12.18: the collective's bookkeeping is runtime; its messages are collective steps */
    const int P = g_nranks, rank = g_rank;
    const size_t sblk = (size_t)sendcount * dtype_size(sendtype);
    const size_t rblk = (size_t)recvcount * dtype_size(recvtype);
    const char* sbuf = (const char*)sendbuf;
    char* rbuf = (char*)recvbuf;
    if (sbuf && rbuf) priced_memcpy(rbuf + (size_t)rank * rblk, sbuf + (size_t)rank * sblk, sblk);
    if (P <= 1) return MPI_SUCCESS;
    if (sblk <= kAlltoallShort && P >= kAlltoallMinProcs) {
        /* Bruck: rotate up by rank, log2(P) exchanges of the blocks whose index
         * has bit k set, then block j came from rank (rank - j). */
        std::vector<char> wv, pkv, rkv;   /* 1.12.18: per-rank scratch under the PIM runtime */
        char* const w = scratch_or_vec(0, (size_t)P * sblk, wv);
        char* const pk = scratch_or_vec(1, (size_t)P * sblk, pkv);
        char* const rk = scratch_or_vec(2, (size_t)P * sblk, rkv);
        for (int j = 0; j < P; j++) priced_memcpy(w + (size_t)j * sblk, sbuf + (size_t)((rank + j) % P) * sblk, sblk);
        for (int pof2 = 1; pof2 < P; pof2 <<= 1) {
            size_t nb = 0;
            for (int j = 0; j < P; j++)
                if (j & pof2) { priced_memcpy(pk + nb * sblk, w + (size_t)j * sblk, sblk); nb++; }
            xchg_bytes(pk, nb * sblk, (rank + pof2) % P, rk, nb * sblk, (rank - pof2 + P) % P);
            nb = 0;
            for (int j = 0; j < P; j++)
                if (j & pof2) { priced_memcpy(w + (size_t)j * sblk, rk + nb * sblk, sblk); nb++; }
        }
        for (int j = 1; j < P; j++) priced_memcpy(rbuf + (size_t)((rank - j + P) % P) * rblk, w + (size_t)j * sblk, rblk);
    } else if (sblk <= kAlltoallMedium) {
        /* Scattered: step i sends to rank - i and receives from rank + i. */
        for (int i = 1; i < P; i++) {
            const int dst = (rank - i + P) % P, src = (rank + i) % P;
            xchg_bytes(sbuf + (size_t)dst * sblk, sblk, dst, rbuf + (size_t)src * rblk, rblk, src);
        }
    } else {
        /* Pairwise exchange (XOR partners when P is a power of two). */
        for (int i = 1; i < P; i++) {
            int src, dst;
            if (is_pof2(P)) src = dst = rank ^ i;
            else { src = (rank - i + P) % P; dst = (rank + i) % P; }
            xchg_bytes(sbuf + (size_t)dst * sblk, sblk, dst, rbuf + (size_t)src * rblk, rblk, src);
        }
    }
    return MPI_SUCCESS;
}

/* ---- Utility ---- */

int MPI_Type_size(MPI_Datatype datatype, int *size) {
    *size = (int)dtype_size(datatype);
    return MPI_SUCCESS;
}

double MPI_Wtime(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

}  /* extern "C" */

/* ==== 1.6 thread mode: rank = guest thread, ONE process ====================
 *
 * The app binary is UNTOUCHED standard MPI. This library interposes
 * __libc_start_main (it is preloaded ahead of libc by the PIMID launcher):
 * when the launcher requests >1 rank (PIMID_MPI_RANKS, internal channel),
 * the app's real main() is captured and a harness
 * main runs instead. The harness builds the in-process transport region and
 * spawns one thread per rank, each executing the app's own main(argc, argv)
 * with its rank identity in TLS. To the zsim plugin this is an OMP-shaped
 * process: N guest threads -> N cores, one Garnet, phase-barrier ordering --
 * venue-independent by construction (no shm, no cut, no replay windows).
 */

#define PIMID_MPI_MAX_RANKS 1024

static int (*g_app_main)(int, char**, char**) = nullptr;

struct PimidRankThread {
    int    rank;
    int    argc;
    char** argv;
    char** envp;
    int    ret;
};

/* (1.13.2): every rank's thread places its endpoint (MPI_PLACE) before any rank's program starts, so no message
 * reaches an endpoint not placed yet */
static pthread_barrier_t g_start;
static void* pimid_rank_trampoline(void* arg) {
    PimidRankThread* rt = (PimidRankThread*)arg;
    g_rank = rt->rank;   /* TLS: this thread IS rank r from before main() */
    tx_place(rt->rank);
    pthread_barrier_wait(&g_start);
    rt->ret = g_app_main(rt->argc, rt->argv, rt->envp);
    return nullptr;
}

static int pimid_thread_main(int argc, char** argv, char** envp) {
    const char* n = getenv("PIMID_MPI_RANKS");
    int nranks = n ? atoi(n) : 1;
    if (nranks < 1) nranks = 1;
    if (nranks > PIMID_MPI_MAX_RANKS) nranks = PIMID_MPI_MAX_RANKS;

    g_thread_mode = true;
    g_nranks = nranks;
    if (!tx_create(nranks)) return 1;   /* (1.13.2): the endpoints, the barrier, the doorbells */
    {   /* 1.12.18: PIM runtime primitives (simulation.pim_runtime.enabled, default true) */
        const char* e = getenv("PIMID_PIM_RUNTIME");
        g_rt_env = !(e && strstr(e, "enabled=0"));
        if (g_rt_env) {   /* the buffers themselves are allocated by each rank in MPI_Init */
            g_scr = (RankScratch*)calloc((size_t)nranks, sizeof(RankScratch));
            if (!g_scr) { fprintf(stderr, "[pimid_mpi] scratch table alloc failed\n"); return 1; }
        }
    }

    fprintf(stderr, "[pimid_mpi] thread mode: %d ranks as threads of one "
            "process (the one-copy transport)\n", nranks);

    /* Rank 0 runs ON this (the process main) thread -- the OMP master-is-
     * worker-0 shape. Threads == simulated cores exactly: a separate harness
     * thread would occupy a core slot blocked in pthread_join (the scheduler
     * rightly refuses to fake-leave it) and starve one rank forever, which is
     * precisely the hang the first smoke hit. */
    static PimidRankThread rt[PIMID_MPI_MAX_RANKS];
    static pthread_t       th[PIMID_MPI_MAX_RANKS];
    pthread_barrier_init(&g_start, nullptr, (unsigned)nranks);
    for (int r = 1; r < nranks; r++) {
        rt[r].rank = r; rt[r].argc = argc; rt[r].argv = argv;
        rt[r].envp = envp; rt[r].ret = 0;
        int rc = pthread_create(&th[r], nullptr, pimid_rank_trampoline, &rt[r]);
        if (rc != 0) {
            fprintf(stderr, "[pimid_mpi] pthread_create(rank %d) failed: %s\n",
                    r, strerror(rc));
            return 1;
        }
    }
    g_rank = 0;
    tx_place(0);
    pthread_barrier_wait(&g_start);
    int worst = g_app_main(argc, argv, envp);
    for (int r = 1; r < nranks; r++) {
        pthread_join(th[r], nullptr);
        if (rt[r].ret > worst) worst = rt[r].ret;
    }
    return worst;
}

extern "C" int __libc_start_main(int (*main_fn)(int, char**, char**), int argc,
                                 char** argv,
                                 int (*init_fn)(int, char**, char**),
                                 void (*fini_fn)(void),
                                 void (*rtld_fini)(void), void* stack_end) {
    using real_start_t = int (*)(int (*)(int, char**, char**), int, char**,
                                 int (*)(int, char**, char**), void (*)(void),
                                 void (*)(void), void*);
    real_start_t real = (real_start_t)dlsym(RTLD_NEXT, "__libc_start_main");
    if (!real) {
        fprintf(stderr, "[pimid_mpi] cannot resolve real __libc_start_main\n");
        _exit(127);
    }
    const char* ranks = getenv("PIMID_MPI_RANKS");
    /* Thread-based rank emulation is THE MPI execution model (1.8.3): it
     * engages whenever the launcher requests more than one rank AND this is
     * not a per-rank trace-gen process (which carries PIMID_MPI_RANK).
     * Everything else -- OMP workloads, solo runs, trace-gen ranks -- boots
     * the app untouched. */
    if (!getenv("PIMID_MPI_RANK") && ranks && atoi(ranks) > 1) {
        g_app_main = main_fn;
        return real(pimid_thread_main, argc, argv, init_fn, fini_fn,
                    rtld_fini, stack_end);
    }
    return real(main_fn, argc, argv, init_fn, fini_fn, rtld_fini, stack_end);
}

/* PIMID 1.11.90: component version stamp. The loader in src/main.cpp reads
 * the "@(#)PIMID_COMPONENT" string from this file and refuses a component
 * whose version differs from the binary's (see locatePimidComponent). */
#ifndef PIMID_VERSION
#error "PIMID_VERSION must be defined for the component version stamp"
#endif
extern "C" __attribute__((visibility("default"), used))
const char pimid_mpi_component_stamp[] = "@(#)PIMID_COMPONENT libpimid_mpi.so " PIMID_VERSION;
extern "C" __attribute__((visibility("default")))
const char* pimid_mpi_component_version(void) { return PIMID_VERSION; }


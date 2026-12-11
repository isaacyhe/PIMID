#ifndef __ZSIM_HOOKS_H__
#define __ZSIM_HOOKS_H__

#include <stdint.h>
#include <stdio.h>

//Avoid optimizing compilers moving code around this barrier
#define COMPILER_BARRIER() { __asm__ __volatile__("" ::: "memory");}

//These need to be in sync with the simulator
#define ZSIM_MAGIC_OP_ROI_BEGIN         (1025)
#define ZSIM_MAGIC_OP_ROI_END           (1026)
#define ZSIM_MAGIC_OP_REGISTER_THREAD   (1027)
#define ZSIM_MAGIC_OP_HEARTBEAT         (1028)
#define ZSIM_MAGIC_OP_WORK_BEGIN        (1029) //ubik
#define ZSIM_MAGIC_OP_WORK_END          (1030) //ubik

/* PIMID MPI magic ops — unified in-process MPI timing */
#define ZSIM_MAGIC_OP_MPI_REGISTER  (2048)
#define ZSIM_MAGIC_OP_MPI_SEND      (2049)
#define ZSIM_MAGIC_OP_MPI_RECV      (2050)
#define ZSIM_MAGIC_OP_MPI_BARRIER   (2051)
/* Comm-window bracket: keep the rank core attached across transport polls. */
#define ZSIM_MAGIC_OP_MPI_COMM_BEGIN (2055)
#define ZSIM_MAGIC_OP_MPI_COMM_END   (2056)
/* Phase-2 cross-rank NoC contention: charge sender queueing wait. */
#define ZSIM_MAGIC_OP_MPI_CONTEND    (2057)
/* System mode (a guest kernel under qemu-system): a marker, op | id << 32; the simulator prints the running
 * kernel-event totals of the guest CPUs, so a program can bracket one operation. */
#define ZSIM_MAGIC_OP_SYS_MARK       (3099)

/* (1.14.19) PuM: one bulk operation (the parameter block's address is in the second-argument register),
 * and the brackets of the untimed fallback loop that produces the operation's data. */
#define ZSIM_MAGIC_OP_PUM_OP        (3100)
#define ZSIM_MAGIC_OP_PUM_EMU_BEGIN (3101)
#define ZSIM_MAGIC_OP_PUM_EMU_END   (3102)
#define ZSIM_MAGIC_OP_PUM_ALLOC     (3103)
#define ZSIM_MAGIC_OP_PUM_INFO      (3104)

#ifdef __x86_64__
#define HOOKS_STR  "HOOKS"
static inline void zsim_magic_op(uint64_t op) {
    COMPILER_BARRIER();
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"(op));
    COMPILER_BARRIER();
}
#elif defined(__riscv) && __riscv_xlen == 64
/* (1.14.14) RISC-V: the marker is the HINT `addi x0, t0, 0` (rd=x0: no
 * architectural effect; the unprivileged ISA reserves the HINT encodings with
 * rd=x0 and rs1!=x0 for custom use), with the op code in t0. The simulator
 * reads t0 at the marker, as it reads %rcx on x86-64, so runtime-built op
 * values work the same way.
 * (1.14.14) the op is moved into t0 by the asm itself: a fixed register
 * variable initialised from a constant was not materialized at every inlined
 * site, so the marker could read a stale t0. */
#define HOOKS_STR  "HOOKS"
static inline void zsim_magic_op(uint64_t op) {
    COMPILER_BARRIER();
    __asm__ __volatile__("mv t0, %0\n\taddi x0, t0, 0" : : "r"(op) : "t0", "memory");
    COMPILER_BARRIER();
}
#elif defined(__aarch64__)
/* (1.14.15) AArch64: the marker is HINT #126 (0xD5032FDF), an imm7 value the
 * Arm ARM leaves unallocated; QEMU executes it as a NOP. The op code travels
 * in x9 and the asm writes it itself, so an inlined copy cannot read a stale
 * value. See external/zsim/src/pe_isa.h for the register table. */
#define HOOKS_STR  "HOOKS"
static inline void zsim_magic_op(uint64_t op) {
    COMPILER_BARRIER();
    __asm__ __volatile__("mov x9, %0\n\thint #126" : : "r"(op) : "x9", "memory");
    COMPILER_BARRIER();
}
#else
#define HOOKS_STR  "NOP-HOOKS"
static inline void zsim_magic_op(uint64_t op) {
    //NOP
}
#endif

/* (1.14.19) PuM markers.  zsim_pum_op passes the parameter block in the
 * second-argument register (%rdx / t1 / x10); the alloc and info markers use
 * the same register for their small guest block. */
static inline void zsim_pum_op(void* params) {
#if defined(__x86_64__)
    COMPILER_BARRIER();
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"((uint64_t)ZSIM_MAGIC_OP_PUM_OP), "d"((uint64_t)(uintptr_t)params));
    COMPILER_BARRIER();
#elif defined(__riscv) && __riscv_xlen == 64
    COMPILER_BARRIER();
    __asm__ __volatile__("mv t1, %1\n\tmv t0, %0\n\taddi x0, t0, 0"
                         : : "r"((uint64_t)ZSIM_MAGIC_OP_PUM_OP), "r"((uint64_t)(uintptr_t)params)
                         : "t0", "t1", "memory");
    COMPILER_BARRIER();
#elif defined(__aarch64__)
    COMPILER_BARRIER();
    __asm__ __volatile__("mov x10, %1\n\tmov x9, %0\n\thint #126"
                         : : "r"((uint64_t)ZSIM_MAGIC_OP_PUM_OP), "r"((uint64_t)(uintptr_t)params)
                         : "x9", "x10", "memory");
    COMPILER_BARRIER();
#else
    (void)params;
#endif
}
static inline void zsim_pum_emu_begin(void) { zsim_magic_op(ZSIM_MAGIC_OP_PUM_EMU_BEGIN); }
static inline void zsim_pum_emu_end(void) { zsim_magic_op(ZSIM_MAGIC_OP_PUM_EMU_END); }
static inline void zsim_pum_alloc(void* p, uint64_t bytes) {
    uint64_t block[2] = { (uint64_t)(uintptr_t)p, bytes };
#if defined(__x86_64__)
    COMPILER_BARRIER();
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"((uint64_t)ZSIM_MAGIC_OP_PUM_ALLOC), "d"((uint64_t)(uintptr_t)block));
    COMPILER_BARRIER();
#elif defined(__riscv) && __riscv_xlen == 64
    COMPILER_BARRIER();
    __asm__ __volatile__("mv t1, %1\n\tmv t0, %0\n\taddi x0, t0, 0"
                         : : "r"((uint64_t)ZSIM_MAGIC_OP_PUM_ALLOC), "r"((uint64_t)(uintptr_t)block)
                         : "t0", "t1", "memory");
    COMPILER_BARRIER();
#elif defined(__aarch64__)
    COMPILER_BARRIER();
    __asm__ __volatile__("mov x10, %1\n\tmov x9, %0\n\thint #126"
                         : : "r"((uint64_t)ZSIM_MAGIC_OP_PUM_ALLOC), "r"((uint64_t)(uintptr_t)block)
                         : "x9", "x10", "memory");
    COMPILER_BARRIER();
#else
    (void)block;
#endif
}
static inline void zsim_pum_info(void* info) {
#if defined(__x86_64__)
    COMPILER_BARRIER();
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"((uint64_t)ZSIM_MAGIC_OP_PUM_INFO), "d"((uint64_t)(uintptr_t)info));
    COMPILER_BARRIER();
#elif defined(__riscv) && __riscv_xlen == 64
    COMPILER_BARRIER();
    __asm__ __volatile__("mv t1, %1\n\tmv t0, %0\n\taddi x0, t0, 0"
                         : : "r"((uint64_t)ZSIM_MAGIC_OP_PUM_INFO), "r"((uint64_t)(uintptr_t)info)
                         : "t0", "t1", "memory");
    COMPILER_BARRIER();
#elif defined(__aarch64__)
    COMPILER_BARRIER();
    __asm__ __volatile__("mov x10, %1\n\tmov x9, %0\n\thint #126"
                         : : "r"((uint64_t)ZSIM_MAGIC_OP_PUM_INFO), "r"((uint64_t)(uintptr_t)info)
                         : "x9", "x10", "memory");
    COMPILER_BARRIER();
#else
    (void)info;
#endif
}

/* The ROI markers print nothing. A print here runs on the core being measured: under
 * thread-MPI the region starts at the entry barrier's release and ends at the last rank's
 * arrival at the closing barrier, so rank 0's print before ROI_BEGIN and after ROI_END was
 * timed (about 10 k cycles each on a PE). The simulator reports every ROI transition itself.
 * The marker string stays in the binary: the simulator looks for it to know that the
 * program has an ROI. */
static const char zsim_roi_marker[] __attribute__((used)) = "[" HOOKS_STR "] ROI begin";

#ifdef PIMID_FULL_SYSTEM
/* A full-system build (the program runs in a Linux guest; compiled with -DPIMID_FULL_SYSTEM and linked with
 * libpimid, guest/libpimid): the ROI is also a PIM region on the PE device (/dev/pimid0). In an OpenMP program its
 * parallel constructs are launches on the PEs, and the region's setup comes before the begin marker, untimed. In a
 * serial or MPI kernel the thread continues on a PE (every rank on its own), and the markers run there. */
#ifdef __cplusplus
extern "C" {
#endif
int pimid_fs_roi_begin(void);
int pimid_fs_roi_close(void);
void pimid_fs_roi_end(void);
int pimid_fs_rank_roi_begin(int rank, int nranks);
int pimid_fs_rank_roi_end(int rank, int nranks);
#ifdef __cplusplus
}
#endif

static inline void zsim_roi_begin() {
    if (!pimid_fs_roi_begin())
        zsim_magic_op(ZSIM_MAGIC_OP_ROI_BEGIN);
}

static inline void zsim_roi_end() {
    if (!pimid_fs_roi_close()) {
        zsim_magic_op(ZSIM_MAGIC_OP_ROI_END);
        pimid_fs_roi_end();
    }
}

/* An MPI kernel's region: every rank calls these with its rank and the number of ranks. */
#define PIMID_MPI_ROI_BEGIN(rank, nranks) \
    do { if (!pimid_fs_rank_roi_begin((rank), (nranks)) && (rank) == 0) zsim_magic_op(ZSIM_MAGIC_OP_ROI_BEGIN); } while (0)
#define PIMID_MPI_ROI_END(rank, nranks) \
    do { if (!pimid_fs_rank_roi_end((rank), (nranks)) && (rank) == 0) zsim_magic_op(ZSIM_MAGIC_OP_ROI_END); } while (0)
#else
static inline void zsim_roi_begin() {
    zsim_magic_op(ZSIM_MAGIC_OP_ROI_BEGIN);
}

static inline void zsim_roi_end() {
    zsim_magic_op(ZSIM_MAGIC_OP_ROI_END);
}

#if defined(PIMID_MPI_EVERY_RANK)
/* An MPI kernel's region in OS mode, its ranks MPICH processes or PIMID's thread ranks (the guest image's builds):
 * every rank marks it. At the begin the ranks have just left the kernel's barrier; at the end they meet at a barrier
 * first, so every rank has begun before any ends. The simulator's region runs from the first roi_begin to the roi_end
 * that closes the last open region: from the barrier's release to the last rank's arrival at the end, the region
 * PIMID's MPI ROI rule gives in SE mode and on the PEs. */
#if defined(PIMID_MPI_WARMUP)
/* The MPICH builds (<kernel>_mpich, -DPIMID_MPI_WARMUP): before its region each rank keeps 16 receives and 16 sends to
 * itself outstanding at once, then the ranks meet at a barrier. MPICH preallocates 8 requests; the first time a rank
 * has more alive it allocates 4,096 more and touches them all (about 4.5 MB, a thousand page faults), so without this
 * that can happen inside the region, on whichever rank first needs a ninth request. */
#define PIMID_MPI_ROI_BEGIN(rank, nranks) \
    do { \
        (void)(nranks); \
        int pimid_w_b_[16], pimid_w_c_[16]; \
        MPI_Request pimid_w_r_[32]; \
        for (int pimid_w_i_ = 0; pimid_w_i_ < 16; pimid_w_i_++) \
            MPI_Irecv(&pimid_w_b_[pimid_w_i_], 1, MPI_INT, (rank), 32700 + pimid_w_i_, MPI_COMM_WORLD, &pimid_w_r_[pimid_w_i_]); \
        for (int pimid_w_i_ = 0; pimid_w_i_ < 16; pimid_w_i_++) { \
            pimid_w_c_[pimid_w_i_] = pimid_w_i_; \
            MPI_Isend(&pimid_w_c_[pimid_w_i_], 1, MPI_INT, (rank), 32700 + pimid_w_i_, MPI_COMM_WORLD, &pimid_w_r_[16 + pimid_w_i_]); \
        } \
        MPI_Waitall(32, pimid_w_r_, MPI_STATUSES_IGNORE); \
        MPI_Barrier(MPI_COMM_WORLD); \
        zsim_roi_begin(); \
    } while (0)
#else
#define PIMID_MPI_ROI_BEGIN(rank, nranks) do { (void)(rank); (void)(nranks); zsim_roi_begin(); } while (0)
#endif
#define PIMID_MPI_ROI_END(rank, nranks) \
    do { (void)(rank); (void)(nranks); MPI_Barrier(MPI_COMM_WORLD); zsim_roi_end(); } while (0)
#else
/* An MPI kernel's region: every rank calls these; rank 0 marks the ROI (the simulator applies the MPI ROI rules). */
#define PIMID_MPI_ROI_BEGIN(rank, nranks) do { (void)(nranks); if ((rank) == 0) zsim_roi_begin(); } while (0)
#define PIMID_MPI_ROI_END(rank, nranks)   do { (void)(nranks); if ((rank) == 0) zsim_roi_end(); } while (0)
#endif
#endif

static inline void zsim_heartbeat() {
    zsim_magic_op(ZSIM_MAGIC_OP_HEARTBEAT);
}

static inline void zsim_sys_mark(uint32_t id) { zsim_magic_op(((uint64_t)id << 32) | ZSIM_MAGIC_OP_SYS_MARK); }
static inline void zsim_work_begin() { zsim_magic_op(ZSIM_MAGIC_OP_WORK_BEGIN); }
static inline void zsim_work_end() { zsim_magic_op(ZSIM_MAGIC_OP_WORK_END); }

/* Data-size-aware WORK_BEGIN: high 32 bits carry payload size in bytes.
 * When size_bytes > 0, PCIe M/D/1 uses actual transfer size instead of
 * fixed 64B cache line for serialization. size_bytes == 0 → default 64B. */
static inline void zsim_work_begin_sized(uint32_t size_bytes) {
    uint64_t encoded = ((uint64_t)size_bytes << 32) | ZSIM_MAGIC_OP_WORK_BEGIN;
    zsim_magic_op(encoded);
}

/* ---- PIMID MPI parameter block ---- */

struct __attribute__((aligned(64))) PimidMpiParams {
    uint32_t src_pe;
    uint32_t dst_pe;
    uint64_t msg_size;
    uint64_t msg_id;
    uint64_t sim_now;          /* plugin -> guest: current sim-time (SEND) */
    uint64_t sim_send_time;    /* guest -> plugin: message send-time (RECV) */
    uint64_t sim_contend_wait; /* guest -> plugin: cross-rank contention wait */
    uint64_t noc_lat;          /* plugin -> guest: real per-message NoC cost
                                * (Garnet RTT) = occupancy reserve duration */
    uint32_t noc_detailed;     /* plugin -> guest: 1=detailed (cycle-accurate)
                                * Garnet -> apply contention; 0=analytical */
    uint32_t _pad;
};

/* Register this thread's MPI parameter block address with ZSim.
 * Must be called once per thread after MPI_Init. */
static inline void zsim_mpi_register(PimidMpiParams* params) {
    /* The magic op handler reads the params address from RCX.
     * We pass the address as the op value; the handler knows REGISTER
     * means "read RCX as an address". For non-x86, this is a NOP. */
#ifdef __x86_64__
    COMPILER_BARRIER();
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"(ZSIM_MAGIC_OP_MPI_REGISTER));
    COMPILER_BARRIER();
    /* Now pass the params address via a second magic op with the address */
    (void)params;  /* address passed via separate mechanism — see pimid_mpi.cpp */
#elif defined(__riscv) && __riscv_xlen == 64
    /* (1.14.14) the op code in t0, the params address in t1, as %rcx/%rdx on
     * x86-64 (pe_isa.h's register table). The asm moves the address into t1
     * first and the op into t0 second, so both are in place when the marker
     * executes. */
    COMPILER_BARRIER();
    __asm__ __volatile__("mv t1, %1\n\tmv t0, %0\n\taddi x0, t0, 0"
                         : : "r"((uint64_t)ZSIM_MAGIC_OP_MPI_REGISTER), "r"((uint64_t)(uintptr_t)params)
                         : "t0", "t1", "memory");
    COMPILER_BARRIER();
#elif defined(__aarch64__)
    /* (1.14.15) the op code in x9, the params address in x10 (pe_isa.h's
     * register table). The asm moves the address first and the op second, so
     * both are in place when HINT #126 executes. */
    COMPILER_BARRIER();
    __asm__ __volatile__("mov x10, %1\n\tmov x9, %0\n\thint #126"
                         : : "r"((uint64_t)ZSIM_MAGIC_OP_MPI_REGISTER), "r"((uint64_t)(uintptr_t)params)
                         : "x9", "x10", "memory");
    COMPILER_BARRIER();
#else
    (void)params;
#endif
}

static inline void zsim_mpi_send(void) { zsim_magic_op(ZSIM_MAGIC_OP_MPI_SEND); }
static inline void zsim_mpi_recv(void) { zsim_magic_op(ZSIM_MAGIC_OP_MPI_RECV); }
static inline void zsim_mpi_barrier(void) { zsim_magic_op(ZSIM_MAGIC_OP_MPI_BARRIER); }

/* ---- Host-Device Co-Simulation Offload API ----
 *
 * Semantically modeled on CUDA: kernel launch is a synchronous handoff of
 * control from host to device, executed on the SAME guest thread. The
 * simulator transitions the thread's domain to DEVICE via zsim_work_begin
 * (also injecting host->device PCIe latency), runs the kernel under
 * DEVICE accounting (cycles attributed to ALU PEs), then transitions back
 * to HOST via zsim_work_end (with device->host PCIe latency).
 *
 * Earlier this routine spawned a pthread for the device side, mirroring the
 * traditional Pin-mode ZSim host/device pattern. That created a dynamic-
 * thread admission race: QEMU asynchronously fires vcpu_init_cb for the
 * cloned device pthread, which is admitted to the phase barrier as a HOST
 * participant before WORK_BEGIN can retag it; meanwhile the host thread is
 * parked in pthread_join outside the barrier. Two participants, one able to
 * make progress, deadlock. The fix is to remove the pthread entirely —
 * a CUDA-style synchronous launch needs only a single guest thread doing
 * a domain transition, not a producer/consumer pair fighting over the
 * barrier. No new magic ops were required.
 *
 * Async device kernels (kernel queued, host continues, sync later) are a
 * separate model; if/when added they will be a different API call, not a
 * silent change to this synchronous one.
 */

static inline void pimid_offload_sync(void (*kernel)(void*), void* arg) {
    zsim_work_begin();   /* host thread switches to DOMAIN_DEVICE */
    kernel(arg);         /* runs inline; accounted to device PEs */
    zsim_work_end();     /* back to DOMAIN_HOST */
}

#endif /*__ZSIM_HOOKS_H__*/

/* SPDX-License-Identifier: GPL-2.0 */
/*
 * libpimid.c: the C API over /dev/pimid0 (libpimid.h).
 *
 * Memory the library keeps per context, in one mapping aligned to PE_BLOCK:
 * block 0 holds the launch record, block i (1..n) is PE i-1's stack, with the
 * PE's record at its top and, below it, the return address a PE starts with
 * (pimid_pe_exit, a UD2 the device takes as the PE's end). A PE finds its
 * record from its stack pointer, so pimid_pe_index() needs no thread-local
 * storage: the PEs share the caller's FS base.
 *
 * A continuation launch (pimid_continue) keeps its frame in block 0 at
 * CX_OFF: the register file and the XSAVE image the thread hands to its PE
 * and the PE hands back. The thread waits on a stack of its own (cstk), since
 * the PE runs on the thread's stack; the PE heap (struct pe_heap) serves the
 * allocation functions on the PE.
 *
 * The launch model is the device's (pimid_info.launch_mode). driver: every
 * launch is a LAUNCH system call, and pimid_wait a WAIT. user_ring: the
 * context's command ring and doorbell page are mapped once, when it opens; a
 * launch writes a command into the ring and its count to the doorbell (no
 * system call), and pimid_wait polls the ring's completion record (with the
 * device's ring interrupt: RING_WAIT sleeps on it). The ring's launches run
 * on the ranges the region's first launch declared (pimid_launch_prepin, or
 * a context's first launch). resident: a context's first launch starts a
 * team of all its PEs through the driver; the team's PEs wait in
 * pimid_team_entry, spinning on a generation count in block 0, and every
 * launch (the first included) is handed to them there: the host writes the
 * launch record and the PEs' records, then the count; the last PE to return
 * from the function marks the launch done, which pimid_wait polls.
 * pimid_team_end ends the team (pimid_fs_roi_end, pimid_close).
 * Continuations launch through the driver in every model.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cpuid.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <asm/prctl.h>

#include "libpimid.h"
#include "pimid.h"
#include "pimid_omp.h"

#define PE_BLOCK  (64 * 1024)     /* a PE's stack; blocks are aligned to it */
#define PE_REC     64              /* the PE's record at the top of its block */
#define PE_PAD     (PE_REC + 8)    /* the entry's stack pointer: below the record, at the return address */
#define PE_MAGIC   0x50494d4950455245ull
#define MPOL_BIND_ 2
#define MPOL_MF_STRICT_ 1
#define MPOL_MF_MOVE_ 2

struct launch {
    void (*fn)(void *);
    void *arg;
    unsigned n;
    unsigned bar_count;
    unsigned bar_sense;
    struct pimid_omp_launch omp;   /* OpenMP's constructs on the PEs (pimid_omp.c) */
    struct pe_heap *heap;      /* the context's PE heap (the allocation functions on the PEs) */
    /* resident: the team's hand-over (pimid_team_entry) */
    uint32_t team_gen;         /* counts the launches handed to the team (and its end) */
    uint32_t team_done;        /* the generation of the last launch its PEs completed */
    uint32_t team_left;        /* PEs of the launch that have returned from its function */
    uint32_t team_exit;        /* the team ends at the next generation */
    /* (1.13.2) the PEs' synchronization (struct pe_sync): */
    uint64_t launch_no;        /* this context's launches and hand-outs, counted: a barrier episode's launch */
    uint64_t team_no;          /* resident: the launch_no of the team's start (its generations' key) */
    uint32_t sync_local;       /* 1: PE-local flags (system.devices[].pe_sync: local), 0: the shared words (central) */
    uint32_t pad_sync;
};
/* the launch record stays in the first 4 KiB of block 0 */
_Static_assert(sizeof(struct launch) <= 4096, "struct launch outgrew its room in block 0");

struct pe_rec {
    uint64_t magic;
    int32_t pe;
    int32_t n;
    struct launch *L;
    uint32_t sense;
    uint32_t pad0;
    struct pimid_omp_pe omp;
    uint64_t pad1;
};
_Static_assert(sizeof(struct pe_rec) == PE_REC, "struct pe_rec is not PE_REC bytes");

/* (1.13.2): each PE's synchronization flags, the bottom PE_FLAGS bytes of its block: PE-local memory, never part of its
 * stack (the stack is declared above them). libpimid's flags are the first 128 bytes; the OpenMP target PE runtime keeps
 * its flags above them (guest/omptarget/pe/pimid_omp_pe.c). With system.devices[].pe_sync: local (the default;
 * PIMID_PE_SYNC unset) a PE waits only on these flags: a barrier is a dissemination barrier (round k: PE m signals
 * PE m + 2^k and waits for PE m - 2^k), and a resident team's generation is handed down a binomial tree (PE m forwards it
 * to m + d for each power of two d > m), the algorithms SE mode prices. pe_sync: central (PIMID_PE_SYNC=central) spins
 * on the shared words in block 0, as from 1.13.0 to 1.13.1. A flag carries the launch number, so a flag left by an
 * earlier launch never releases a wait. */
#define PE_FLAGS 512
#define PE_SYNC_ROUNDS 12          /* a barrier of up to 4096 PEs */
struct pe_sync {
    uint64_t bar_no;                          /* the launch the barrier episodes belong to (set at the PE's entry) */
    uint64_t bar_ep;                          /* the barriers this PE entered in that launch */
    volatile uint64_t bar_f[PE_SYNC_ROUNDS];  /* round k: the episode this round's sender reached */
    volatile uint64_t gen_f;                  /* resident: the team's generation, handed down the binomial tree */
    uint32_t local;                           /* this launch: 1 PE-local flags, 0 the shared words */
    uint32_t pad;
};
_Static_assert(sizeof(struct pe_sync) == 128, "struct pe_sync is libpimid's 128 bytes of the PE sync area");

static int sync_is_local(void)
{
    static int v = -1;

    if (v < 0) {
        const char *e = getenv("PIMID_PE_SYNC");

        v = !(e && !strcmp(e, "central"));
    }
    return v;
}

struct range {
    uintptr_t a;
    size_t len;
    unsigned flags;
};

struct alloc {
    void *p;
    size_t len;
};

struct pimid_dev {
    int fd;
    struct pimid_info info;
    char *mem;                 /* block 0 + the PE stacks */
    size_t mem_len;
    struct range *pin;         /* pimid_alloc blocks and pimid_pin ranges */
    size_t npin, pincap;
    int mapped;                /* pimid_pin_mapped: every launch also declares the private mappings */
    struct range *map;         /* pimid_pin_mapped: the [heap] and the C library's block mappings, declared whole */
    size_t nmap;
    int no_pin_cache;          /* PIMID_PIN_CACHE=0 in the environment: every launch pins its ranges afresh */
    struct alloc *al;
    size_t nal, alcap;
    struct pimid_range *req;
    size_t reqcap;
    uint32_t running;          /* a launch was made and not yet waited for: its records are left alone */
    int stk_slot;              /* its entry in g_stk */
    long heap_map;             /* the [heap] entry of map (pimid_pin_mapped), -1 for none */
    pthread_t tid;             /* the thread that opened it */
    int rank_local;            /* pimid_open_rank: it pins only its own PE-local memory (loc_mine) */
    /* the continuation launch */
    char *cx;                  /* the frame (block 0 + CX_OFF) */
    char *pgin;                /* the page-in stub's XSAVE image (block 0, after the frame's) */
    char *cstk;                /* the thread's stack while its PE runs */
    size_t cstk_len;
    struct pe_heap *heap;      /* the PE heap */
    struct range *cmap;        /* the private mappings, as a continuation pins them */
    size_t ncmap, cmapcap;
    unsigned cflags;
    struct pimid_status cst;
    /* user ring (PIMID_LAUNCH_USER_RING): the ring page and the doorbell page, mapped when the context opens */
    struct pimid_ring_done *ring;
    volatile uint32_t *db;
    uint32_t ring_tail;        /* commands written */
    int ring_declared;         /* a LAUNCH or PIN_ONLY launch has declared the ranges the ring's launches run on */
    uint32_t decl_gen;         /* g_decl_gen when the ring's ranges, or the resident team's, were declared */
    int ring_pending;          /* a command written and not yet waited for */
    /* resident (PIMID_LAUNCH_RESIDENT) */
    int team;                  /* the team's launch runs */
    int team_pending;          /* a launch handed to the team and not yet waited for */
    uint32_t team_gen;
};

/* read on the PEs: where the PE stacks of each open context are (a PE finds its record from its stack pointer) */
#define MAX_STK 256
static struct {
    char *base;
    size_t len;
} g_stk[MAX_STK];
static unsigned g_nstk;        /* the entries in use are below it */

static int stk_register(char *base, size_t len)
{
    for (unsigned i = 0; i < MAX_STK; i++) {
        char *none = NULL;
        if (__atomic_compare_exchange_n(&g_stk[i].base, &none, (char *)1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            unsigned n = __atomic_load_n(&g_nstk, __ATOMIC_RELAXED);
            __atomic_store_n(&g_stk[i].len, len, __ATOMIC_RELAXED);
            __atomic_store_n(&g_stk[i].base, base, __ATOMIC_RELEASE);
            while (n <= i && !__atomic_compare_exchange_n(&g_nstk, &n, i + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                ;
            return (int)i;
        }
    }
    return -1;
}

static void stk_unregister(int i)
{
    if (i < 0)
        return;
    __atomic_store_n(&g_stk[i].len, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_stk[i].base, NULL, __ATOMIC_RELEASE);
}

/* ---- pins taken at allocation ----
 * The process's PE-local memory (pimid_alloc_pe, pimid_alloc_spread, pimid_map_local) and its open contexts. A context
 * pins such a mapping when it opens, and an open context pins a new mapping when it is made, as a device registers
 * memory at setup; the pages present then are pinned (all of pimid_alloc_pe's; pimid_map_local's come at their first
 * touch). pimid_pin_local pins them again when a region opens, before its first launch, which then finds them in its
 * pin cache. The PE heap is pinned when it is made. Host only.
 *
 * Which mappings a context pins (loc_mine): all of the process's, except in a rank's context (pimid_open_rank: an MPI
 * rank, a thread of the process, continuing on its own PE), which pins only its own: the mappings made for it and the
 * ones pimid_map_local made in its thread. A rank's continuation declares the rest of the PE-local memory without
 * pins (PIMID_RANGE_NOPIN, cont_maps), so its PE can still reach any of it. That is safe without the pins: the PEs
 * reach memory only through the process's page table, and the driver's MMU notifier makes them drop a translation
 * before the kernel frees or reuses its frame, so a page that is present but not pinned is either there or faults.
 * PE-local pages are the driver's own (on no LRU list): the kernel never reclaims or migrates them, and they go only
 * with their mapping. With n ranks the region's setup pins n mappings, not n x n. */
#define LOCAL_PIN (PIMID_RANGE_PRESENT | PIMID_RANGE_WRITE)   /* as a launch declares PE-local memory */
struct loc {
    uintptr_t a;
    size_t len;
    const pimid_t *ctx;        /* the context it was made for (pimid_alloc_pe, pimid_alloc_spread); NULL: pimid_map_local */
    pthread_t tid;             /* the thread that made it */
    size_t slot;               /* its slot of one PE's memory (bytes; 0: the whole mapping) */
};
static pthread_mutex_t g_reg_mu = PTHREAD_MUTEX_INITIALIZER;
/* counts changes to the memory a launch declares (allocations, pins, PE-local mappings): a user ring's or a resident
 * team's declaration older than the last change is made again at the next launch */
static uint32_t g_decl_gen;
static void decl_changed(void)
{
    __atomic_add_fetch(&g_decl_gen, 1, __ATOMIC_RELAXED);
}
static struct loc *g_loc;
static size_t g_nloc, g_loccap;
static pimid_t *g_open[MAX_STK];   /* by the context's slot in g_stk */

/* 1 when the context d pins the PE-local mapping e */
static int loc_mine(const pimid_t *d, const struct loc *e)
{
    return !d->rank_local || e->ctx == d || (!e->ctx && pthread_equal(e->tid, d->tid));
}

/* the context pins one range now (PIMID_IOC_PIN); without the call (an older driver), while a launch of the context
 * runs, or without the pin cache (PIMID_PIN_CACHE=0), the launch that declares the range pins it */
static void prepin(pimid_t *d, uintptr_t a, size_t len, unsigned flags)
{
    struct pimid_range r;
    struct pimid_pin_req q;
    int e = errno;

    if (d->no_pin_cache || !len)
        return;
    memset(&r, 0, sizeof(r));
    r.addr = a;
    r.len = len;
    r.flags = flags;
    memset(&q, 0, sizeof(q));
    q.ranges = (uintptr_t)&r;
    q.n_ranges = 1;
    (void)ioctl(d->fd, PIMID_IOC_PIN, &q);
    errno = e;
}

/* a new PE-local mapping (made for ctx; NULL: pimid_map_local), pinned now by the open contexts that pin it */
static void local_register(uintptr_t a, size_t len, const pimid_t *ctx, size_t slot)
{
    struct loc e;
    unsigned i;

    e.a = a;
    e.len = len;
    e.ctx = ctx;
    e.tid = pthread_self();
    e.slot = slot;
    pthread_mutex_lock(&g_reg_mu);
    if (g_nloc == g_loccap) {
        size_t c = g_loccap ? g_loccap * 2 : 16;
        struct loc *nv = realloc(g_loc, c * sizeof(*nv));

        if (nv) {
            g_loc = nv;
            g_loccap = c;
        }
    }
    if (g_nloc < g_loccap)
        g_loc[g_nloc++] = e;
    decl_changed();
    for (i = 0; i < MAX_STK; i++)
        if (g_open[i] && loc_mine(g_open[i], &e))
            prepin(g_open[i], a, len, LOCAL_PIN);
    pthread_mutex_unlock(&g_reg_mu);
}

static void local_unregister(uintptr_t a)
{
    size_t i;

    pthread_mutex_lock(&g_reg_mu);
    for (i = 0; i < g_nloc; i++) {
        if (g_loc[i].a == a) {
            g_loc[i] = g_loc[--g_nloc];
            break;
        }
    }
    decl_changed();
    pthread_mutex_unlock(&g_reg_mu);
}

static void ctx_register(pimid_t *d)
{
    size_t i;

    pthread_mutex_lock(&g_reg_mu);
    g_open[d->stk_slot] = d;
    for (i = 0; i < g_nloc; i++)
        if (loc_mine(d, &g_loc[i]))
            prepin(d, g_loc[i].a, g_loc[i].len, LOCAL_PIN);
    pthread_mutex_unlock(&g_reg_mu);
}

/* d's PE-local memory (loc_mine), pinned again into d now (its pages present now): when a region opens */
void pimid_pin_local(pimid_t *d)
{
    size_t i;

    if (!d)
        return;
    pthread_mutex_lock(&g_reg_mu);
    for (i = 0; i < g_nloc; i++)
        if (loc_mine(d, &g_loc[i]))
            prepin(d, g_loc[i].a, g_loc[i].len, LOCAL_PIN);
    pthread_mutex_unlock(&g_reg_mu);
}

/* 1 when [a, b) lies in PE-local memory that d pins */
static int loc_pinned(const pimid_t *d, uintptr_t a, uintptr_t b)
{
    size_t i;
    int r = 0;

    pthread_mutex_lock(&g_reg_mu);
    for (i = 0; i < g_nloc && !r; i++)
        r = loc_mine(d, &g_loc[i]) && a >= g_loc[i].a && b <= g_loc[i].a + g_loc[i].len;
    pthread_mutex_unlock(&g_reg_mu);
    return r;
}

/* 1 when a lies in the process's PE-local memory */
static int loc_holds(uintptr_t a)
{
    size_t i;
    int r = 0;

    pthread_mutex_lock(&g_reg_mu);
    for (i = 0; i < g_nloc && !r; i++)
        r = a >= g_loc[i].a && a < g_loc[i].a + g_loc[i].len;
    pthread_mutex_unlock(&g_reg_mu);
    return r;
}

/* the slot size of the PE-local mapping that starts at a (0: one slot, or not one of them) */
static size_t loc_slot(uintptr_t a)
{
    size_t i, r = 0;

    pthread_mutex_lock(&g_reg_mu);
    for (i = 0; i < g_nloc; i++)
        if (g_loc[i].a == a) {
            r = g_loc[i].slot;
            break;
        }
    pthread_mutex_unlock(&g_reg_mu);
    return r;
}

static void ctx_unregister(pimid_t *d)
{
    pthread_mutex_lock(&g_reg_mu);
    if (d->stk_slot >= 0 && g_open[d->stk_slot] == d)
        g_open[d->stk_slot] = NULL;
    pthread_mutex_unlock(&g_reg_mu);
}

/* a thread on a continuation: its context, and 1 while it runs on the PE (thread-local storage, which the PE shares) */
static __thread pimid_t *t_cont;
static __thread int t_cont_on;
/* (1.13.2) while a continuation runs on a device that pins: its context's page-in XSAVE image (pimid_page_in_stub);
 * NULL otherwise */
static __thread char *t_pgin __attribute__((used, tls_model("initial-exec")));

/* ---- the continuation frame ----
 * pimid_cx_save(f) stores the register file (RAX..R15, RSP and RIP after its return, RFLAGS) and the XSAVE image
 * (every component XCR0 enables) in f and returns 0; pimid_cx_load(f, v) loads them and makes that pimid_cx_save
 * return v, on the stack and in the thread (or PE) that loads it. A PE of a continuation starts at pimid_cx_entry
 * with RDI = the frame. pimid_cx_call_on(fn, arg, top) calls fn(arg) on the stack below top (fn does not return). */
#define CX_OFF     4096            /* the frame in block 0 */
#define CX_XSAVE   192             /* the XSAVE image in the frame (64-byte aligned) */
long pimid_cx_save(void *f) __attribute__((returns_twice));
void pimid_cx_load(void *f, long v) __attribute__((noreturn));
void pimid_cx_entry(void);
void pimid_cx_call_on(void (*fn)(void *), void *arg, void *top) __attribute__((noreturn));
__asm__(".text\n"
        ".globl pimid_cx_save\n"
        ".type pimid_cx_save, @function\n"
        "pimid_cx_save:\n"
        "    movq %rax, 0(%rdi)\n"
        "    movq %rbx, 8(%rdi)\n"
        "    movq %rcx, 16(%rdi)\n"
        "    movq %rdx, 24(%rdi)\n"
        "    movq %rsi, 32(%rdi)\n"
        "    movq %rdi, 40(%rdi)\n"
        "    movq %rbp, 48(%rdi)\n"
        "    leaq 8(%rsp), %rax\n"
        "    movq %rax, 56(%rdi)\n"
        "    movq %r8, 64(%rdi)\n"
        "    movq %r9, 72(%rdi)\n"
        "    movq %r10, 80(%rdi)\n"
        "    movq %r11, 88(%rdi)\n"
        "    movq %r12, 96(%rdi)\n"
        "    movq %r13, 104(%rdi)\n"
        "    movq %r14, 112(%rdi)\n"
        "    movq %r15, 120(%rdi)\n"
        "    movq (%rsp), %rax\n"
        "    movq %rax, 128(%rdi)\n"
        "    pushfq\n"
        "    popq %rax\n"
        "    movq %rax, 136(%rdi)\n"
        "    movl $-1, %eax\n"
        "    movl $-1, %edx\n"
        "    xsave64 192(%rdi)\n"
        "    xorl %eax, %eax\n"
        "    ret\n"
        ".size pimid_cx_save, .-pimid_cx_save\n"
        ".globl pimid_cx_load\n"
        ".type pimid_cx_load, @function\n"
        "pimid_cx_load:\n"
        "    movq %rsi, 0(%rdi)\n"
        "    movl $-1, %eax\n"
        "    movl $-1, %edx\n"
        "    xrstor64 192(%rdi)\n"
        "    movq 8(%rdi), %rbx\n"
        "    movq 16(%rdi), %rcx\n"
        "    movq 24(%rdi), %rdx\n"
        "    movq 32(%rdi), %rsi\n"
        "    movq 48(%rdi), %rbp\n"
        "    movq 64(%rdi), %r8\n"
        "    movq 72(%rdi), %r9\n"
        "    movq 80(%rdi), %r10\n"
        "    movq 88(%rdi), %r11\n"
        "    movq 96(%rdi), %r12\n"
        "    movq 104(%rdi), %r13\n"
        "    movq 112(%rdi), %r14\n"
        "    movq 120(%rdi), %r15\n"
        "    movq 56(%rdi), %rsp\n"
        "    pushq 128(%rdi)\n"
        "    pushq 136(%rdi)\n"
        "    popfq\n"
        "    movq 0(%rdi), %rax\n"
        "    movq 40(%rdi), %rdi\n"
        "    ret\n"
        ".size pimid_cx_load, .-pimid_cx_load\n"
        ".globl pimid_cx_entry\n"
        ".type pimid_cx_entry, @function\n"
        "pimid_cx_entry:\n"
        "    movl $1, %esi\n"
        "    jmp pimid_cx_load\n"
        ".size pimid_cx_entry, .-pimid_cx_entry\n"
        ".globl pimid_cx_call_on\n"
        ".type pimid_cx_call_on, @function\n"
        "pimid_cx_call_on:\n"
        "    movq %rdx, %rsp\n"
        "    andq $-16, %rsp\n"
        "    movq %rdi, %rax\n"
        "    movq %rsi, %rdi\n"
        "    callq *%rax\n"
        "    ud2\n"
        ".size pimid_cx_call_on, .-pimid_cx_call_on\n");

/* the instruction a PE ends on: the device takes the UD2 at this address as the PE's normal end */
void pimid_pe_exit(void);
__asm__(".text\n"
        ".globl pimid_pe_exit\n"
        ".type pimid_pe_exit, @function\n"
        "pimid_pe_exit:\n"
        "    ud2\n"
        ".size pimid_pe_exit, .-pimid_pe_exit\n");

/* (1.13.2): the PE's own stack, told to the simulator at the PE's entry: [lo, hi) is where this run's frames live (an
 * OpenMP PE's block below its launch record; a continuation's thread stack). A compute unit with a scratchpad keeps its
 * stack there (pim.pe.stack). Outside the simulator the instruction does nothing. */
#define SYS_PE_STACK_OP 3095
static inline void pe_declare_stack(uintptr_t lo, uintptr_t hi)
{
    volatile uint64_t r[2];

    r[0] = lo;
    r[1] = hi;
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"((uint64_t)SYS_PE_STACK_OP), "d"(r) : "memory");
}

/* an OpenMP PE's block (blocks are aligned to PE_BLOCK): its sync flags at the bottom, its stack above them and below the
 * launch record at the block's top; returns the block */
static inline char *pe_declare_block_stack(void)
{
    const uintptr_t lo = (uintptr_t)__builtin_frame_address(0) & ~(uintptr_t)(PE_BLOCK - 1);

    pe_declare_stack(lo + PE_FLAGS, lo + PE_BLOCK - PE_REC);
    return (char *)lo;
}

/* a dissemination barrier of the n PEs of this launch, this PE m, on the flags of the PEs' blocks (blk: this PE's) */
static void pe_barrier_local(char *blk, unsigned me, unsigned n, struct launch *L)
{
    struct pe_sync *s = (struct pe_sync *)blk;
    const uint64_t e = (s->bar_no << 20) | ++s->bar_ep;
    unsigned long spins = 0;
    unsigned k, d;

    for (k = 0, d = 1; d < n; k++, d <<= 1) {
        struct pe_sync *t = (struct pe_sync *)(blk + ((long)((me + d) % n) - (long)me) * (long)PE_BLOCK);

        __atomic_store_n(&t->bar_f[k], e, __ATOMIC_RELEASE);
        while (__atomic_load_n(&s->bar_f[k], __ATOMIC_ACQUIRE) < e) {
            if (!(++spins & 1023) && __atomic_load_n(&L->omp.abort, __ATOMIC_RELAXED))
                __builtin_trap();   /* another PE refused a construct (pimid_omp.c): this one ends too */
            __builtin_ia32_pause();
        }
    }
}

/* where a PE starts (RDI = the launch, RSI = its index, RDX = the PE count) */
__attribute__((used, noinline)) static void pimid_pe_entry(struct launch *L, long pe, long n)
{
    struct pe_sync *s;

    (void)pe;
    (void)n;
    s = (struct pe_sync *)pe_declare_block_stack();
    s->bar_no = L->launch_no;   /* (1.13.2): this launch's barriers */
    s->bar_ep = 0;
    s->local = L->sync_local;
    L->fn(L->arg);
}

/* resident: where a team's PEs start (RDI = the launch record, RSI = the PE's index). A PE waits for the next
 * generation, spinning in its own code; it runs each launch it is one of the PEs of; the last PE back marks the
 * launch done (its closing barrier). The team's end is a generation with team_exit set: the PE returns to its exit. */
__attribute__((used, noinline)) static void pimid_team_entry(struct launch *L, long pe, long n)
{
    uint32_t gen = 0;
    char *blk = pe_declare_block_stack();
    struct pe_sync *s = (struct pe_sync *)blk;
    const uint32_t local = L->sync_local;   /* (1.13.2): the team's sync, fixed at its start */
    const uint64_t team = L->team_no;

    for (;;) {
        uint32_t g;

        if (local) {   /* the generation from this PE's flag, then on down the binomial tree */
            uint64_t v;
            long d;

            while (((v = __atomic_load_n(&s->gen_f, __ATOMIC_ACQUIRE)) >> 32) != team || (uint32_t)v == gen)
                __builtin_ia32_pause();
            g = (uint32_t)v;
            for (d = 1; d < n; d <<= 1)
                if (pe < d && pe + d < n)
                    __atomic_store_n(&((struct pe_sync *)(blk + d * (long)PE_BLOCK))->gen_f, v, __ATOMIC_RELEASE);
        } else {
            while ((g = __atomic_load_n(&L->team_gen, __ATOMIC_ACQUIRE)) == gen)
                __builtin_ia32_pause();
        }
        gen = g;
        if (__atomic_load_n(&L->team_exit, __ATOMIC_ACQUIRE))
            return;
        if (pe < (long)L->n) {
            s->bar_no = L->launch_no;
            s->bar_ep = 0;
            s->local = local;
            L->fn(L->arg);
            if (local) {   /* the closing barrier of the launch's PEs; PE 0 then marks the launch done */
                pe_barrier_local(blk, (unsigned)pe, L->n, L);
                if (pe == 0)
                    __atomic_store_n(&L->team_done, gen, __ATOMIC_RELEASE);
            } else if (__atomic_add_fetch(&L->team_left, 1, __ATOMIC_ACQ_REL) == L->n)
                __atomic_store_n(&L->team_done, gen, __ATOMIC_RELEASE);
        }
    }
}

static struct pe_rec *pe_rec(char *stk, unsigned i)
{
    return (struct pe_rec *)(stk + (size_t)(i + 1) * PE_BLOCK - PE_REC);
}

static struct pe_rec *self_rec(void)
{
    uintptr_t sp;
    unsigned i, n;
    char *b0 = __atomic_load_n(&g_stk[0].base, __ATOMIC_ACQUIRE);

    __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
    /* the first context's stacks first, without the walk of the table (most programs open one context) */
    if (b0 && sp >= (uintptr_t)b0 && sp - (uintptr_t)b0 < __atomic_load_n(&g_stk[0].len, __ATOMIC_RELAXED)) {
        struct pe_rec *r = pe_rec(b0, (unsigned)((sp - (uintptr_t)b0) / PE_BLOCK));
        return r->magic == PE_MAGIC ? r : NULL;
    }
    n = __atomic_load_n(&g_nstk, __ATOMIC_ACQUIRE);
    for (i = 1; i < n; i++) {
        char *b = __atomic_load_n(&g_stk[i].base, __ATOMIC_ACQUIRE);
        size_t len = __atomic_load_n(&g_stk[i].len, __ATOMIC_RELAXED);
        if (b && sp >= (uintptr_t)b && sp - (uintptr_t)b < len) {
            struct pe_rec *r = pe_rec(b, (unsigned)((sp - (uintptr_t)b) / PE_BLOCK));
            return r->magic == PE_MAGIC ? r : NULL;
        }
    }
    return NULL;
}

int pimid_pe_index(void)
{
    struct pe_rec *r;

    if (t_cont_on)
        return 0;
    r = self_rec();
    return r ? r->pe : -1;
}

int pimid_pe_count(void)
{
    struct pe_rec *r;

    if (t_cont_on)
        return 1;
    r = self_rec();
    return r ? r->n : 0;
}

int pimid_on_pe(void)
{
    return t_cont_on || self_rec() != NULL;
}

void pimid_pe_barrier(void)
{
    struct pe_rec *r = self_rec();
    struct launch *L;
    unsigned s;

    if (!r)
        return;
    L = r->L;
    {   /* (1.13.2) pe_sync: local: the dissemination barrier on the PEs' own flags */
        char *blk = (char *)r + PE_REC - PE_BLOCK;

        if (((struct pe_sync *)blk)->local) {
            pe_barrier_local(blk, (unsigned)r->pe, (unsigned)r->n, L);
            return;
        }
    }
    s = r->sense ^ 1u;
    r->sense = s;
    if (__atomic_add_fetch(&L->bar_count, 1, __ATOMIC_ACQ_REL) == L->n) {
        __atomic_store_n(&L->bar_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&L->bar_sense, s, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&L->bar_sense, __ATOMIC_ACQUIRE) != s) {
            if (__atomic_load_n(&L->omp.abort, __ATOMIC_RELAXED))
                __builtin_trap();   /* another PE refused a construct (pimid_omp.c): this one ends too */
            __builtin_ia32_pause();
        }
    }
}

static int add_range(struct range **v, size_t *n, size_t *cap, uintptr_t a, size_t len, unsigned flags)
{
    if (*n == *cap) {
        size_t c = *cap ? *cap * 2 : 16;
        struct range *nv = realloc(*v, c * sizeof(**v));
        if (!nv)
            return -ENOMEM;
        *v = nv;
        *cap = c;
    }
    (*v)[*n].a = a;
    (*v)[*n].len = len;
    (*v)[*n].flags = flags;
    (*n)++;
    return 0;
}

static pimid_t *open_ctx(unsigned first, unsigned n_pes, unsigned flags, int rank_local)
{
    struct pimid_query q;
    struct pimid_context_req c;
    pimid_t *d;
    char *m;
    size_t len, i;
    int fd, e;

    fd = open("/dev/pimid0", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    memset(&c, 0, sizeof(c));
    c.n_pes = n_pes;
    c.pe_first = first;
    c.flags = flags;
    if (ioctl(fd, PIMID_IOC_QUERY, &q) || q.abi_version != PIMID_ABI_VERSION ||
        ioctl(fd, PIMID_IOC_CREATE_CONTEXT, &c)) {
        e = errno ? errno : EPROTO;
        close(fd);
        errno = e;
        return NULL;
    }
    d = calloc(1, sizeof(*d));
    if (!d) {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }
    d->fd = fd;
    {
        const char *pc = getenv("PIMID_PIN_CACHE");
        d->no_pin_cache = pc && !strcmp(pc, "0");
    }
    d->heap_map = -1;
    d->info.num_pes = q.num_pes;
    d->info.num_contexts = q.num_contexts;
    d->info.free_pes = q.free_pes;
    d->info.placement = q.placement;
    d->info.units = q.units;
    d->info.pes_per_unit = q.pes_per_unit;
    for (i = 0; i < 8; i++)
        d->info.mem_node[i] = q.mem_node[i];
    d->info.host_node = q.host_node;
    d->info.ctx_pes = c.pe_count;
    d->info.ctx_first = c.pe_first;
    d->info.alloc_node = q.mem_node[0];
    d->info.fault_mode = q.fault_mode;
    d->info.unit_pages = q.unit_pages;
    d->info.launch_mode = q.launch_mode;
    if ((q.launch_mode & PIMID_LAUNCH_MODE_MASK) == PIMID_LAUNCH_USER_RING) {   /* the ring and its doorbell, once */
        void *rp = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)PIMID_MAP_RING);
        void *dp = rp == MAP_FAILED ? MAP_FAILED : mmap(NULL, 4096, PROT_WRITE, MAP_SHARED, fd, (off_t)PIMID_MAP_DOORBELL);

        if (rp == MAP_FAILED || dp == MAP_FAILED) {
            if (rp != MAP_FAILED)
                munmap(rp, 4096);
            d->info.launch_mode = PIMID_LAUNCH_DRIVER;   /* no ring for this context: launches by system call */
        } else {
            d->ring = (struct pimid_ring_done *)rp;
            d->db = (volatile uint32_t *)dp;
        }
    }
    /* block 0 and the PE stacks, aligned to a block */
    len = (size_t)(c.pe_count + 1) * PE_BLOCK;
    m = mmap(NULL, len + PE_BLOCK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        e = errno;
        close(fd);
        free(d);
        errno = e;
        return NULL;
    }
    {
        char *a = (char *)(((uintptr_t)m + PE_BLOCK - 1) & ~(uintptr_t)(PE_BLOCK - 1));
        if (a > m)
            munmap(m, (size_t)(a - m));
        if (a + len < m + len + PE_BLOCK)
            munmap(a + len, (size_t)(m + len + PE_BLOCK - (a + len)));
        m = a;
    }
    memset(m, 0, len);
    d->mem = m;
    d->mem_len = len;
    d->stk_slot = stk_register(m + PE_BLOCK, (size_t)c.pe_count * PE_BLOCK);   /* this context's PE stacks */
    if (d->stk_slot < 0) {
        munmap(m, len);
        close(fd);
        free(d);
        errno = EMFILE;
        return NULL;
    }
    d->tid = pthread_self();
    d->rank_local = rank_local;
    ctx_register(d);
    return d;
}

pimid_t *pimid_open(unsigned n_pes)
{
    return open_ctx(0, n_pes, 0, 0);
}

pimid_t *pimid_open_at(unsigned first, unsigned n_pes)
{
    return open_ctx(first, n_pes, PIMID_CTX_AT, 0);
}

pimid_t *pimid_open_rank(unsigned pe)
{
    return open_ctx(pe, 1, PIMID_CTX_AT, 1);
}

int pimid_query(pimid_t *d, struct pimid_info *info)
{
    struct pimid_query q;

    if (ioctl(d->fd, PIMID_IOC_QUERY, &q))
        return -errno;
    d->info.free_pes = q.free_pes;
    *info = d->info;
    return 0;
}

/* the context's information as it was opened, without a system call (free_pes as of the last pimid_query) */
int pimid_info_of(pimid_t *d, struct pimid_info *info)
{
    *info = d->info;
    return 0;
}

void *pimid_alloc(pimid_t *d, size_t bytes)
{
    size_t len = (bytes + 4095) & ~(size_t)4095;
    void *p;

    if (!len)
        len = 4096;
    p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
        return NULL;
    if (d->info.alloc_node >= 0) {
        unsigned long mask[16];
        int node = d->info.alloc_node;

        memset(mask, 0, sizeof(mask));
        mask[node / 64] |= 1ul << (node % 64);
        if (syscall(SYS_mbind, p, len, MPOL_BIND_, mask, 1025ul, MPOL_MF_STRICT_ | MPOL_MF_MOVE_)) {
            int e = errno;
            munmap(p, len);
            errno = e;
            return NULL;
        }
    }
    memset(p, 0, len);   /* first touch: the pages are allocated now, on the node */
    if (add_range(&d->pin, &d->npin, &d->pincap, (uintptr_t)p, len, PIMID_RANGE_WRITE)) {
        munmap(p, len);
        errno = ENOMEM;
        return NULL;
    }
    if (d->nal == d->alcap) {
        size_t c = d->alcap ? d->alcap * 2 : 16;
        struct alloc *na = realloc(d->al, c * sizeof(*na));
        if (!na) {
            d->npin--;
            munmap(p, len);
            errno = ENOMEM;
            return NULL;
        }
        d->al = na;
        d->alcap = c;
    }
    d->al[d->nal].p = p;
    d->al[d->nal].len = len;
    d->nal++;
    decl_changed();
    return p;
}

/* a local-memory mapping of the device file fd (LOCAL, then mmap) */
static void *map_local_fd(int fd, size_t len, unsigned pe_first, uint64_t slot_pages)
{
    struct pimid_local_req r;
    void *p;

    memset(&r, 0, sizeof(r));
    r.pe_first = pe_first;
    r.slot_pages = slot_pages;
    if (ioctl(fd, PIMID_IOC_LOCAL, &r))
        return NULL;
    p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return p == MAP_FAILED ? NULL : p;
}

static void *alloc_local(pimid_t *d, size_t bytes, unsigned pe, uint64_t slot_pages)
{
    size_t len = (bytes + 4095) & ~(size_t)4095;
    char *p;
    size_t i;

    if (pe >= d->info.ctx_pes) {
        errno = EINVAL;
        return NULL;
    }
    if (!len)
        len = 4096;
    p = map_local_fd(d->fd, len, d->info.ctx_first + pe, slot_pages);
    if (!p)
        return NULL;
    for (i = 0; i < len; i += 4096)
        p[i] = 0;   /* every page now, from the PE's units (the driver zeroes them) */
    if (d->nal == d->alcap) {
        size_t c = d->alcap ? d->alcap * 2 : 16;
        struct alloc *na = realloc(d->al, c * sizeof(*na));
        if (!na) {
            munmap(p, len);
            errno = ENOMEM;
            return NULL;
        }
        d->al = na;
        d->alcap = c;
    }
    d->al[d->nal].p = p;
    d->al[d->nal].len = len;
    d->nal++;
    local_register((uintptr_t)p, len, d, (size_t)slot_pages * 4096);   /* pinned now by the open contexts (loc_mine) */
    return p;
}

void *pimid_alloc_pe(pimid_t *d, size_t bytes, unsigned pe)
{
    return alloc_local(d, bytes, pe, 0);
}

void *pimid_alloc_spread(pimid_t *d, size_t bytes)
{
    const size_t pages = (bytes + 4095) / 4096, n = d->info.ctx_pes ? d->info.ctx_pes : 1;

    return alloc_local(d, bytes, 0, (pages + n - 1) / n);
}

void *pimid_map_local(size_t bytes, size_t slot_bytes, unsigned first_pe)
{
    size_t len = (bytes + 4095) & ~(size_t)4095;
    int fd, e;
    void *p;

    if (!len || (slot_bytes & 4095)) {
        errno = EINVAL;
        return NULL;
    }
    fd = open("/dev/pimid0", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    p = map_local_fd(fd, len, first_pe, slot_bytes / 4096);
    e = errno;
    close(fd);   /* the mapping stays */
    if (p)   /* its pages come at their first touch: pinned where present now, and again when a region opens */
        local_register((uintptr_t)p, len, NULL, slot_bytes);
    errno = e;
    return p;
}

int pimid_dealloc(pimid_t *d, void *p)
{
    size_t i, j;

    for (i = 0; i < d->nal; i++) {
        if (d->al[i].p != p)
            continue;
        for (j = 0; j < d->npin; j++) {
            if (d->pin[j].a == (uintptr_t)p) {
                d->pin[j] = d->pin[--d->npin];
                break;
            }
        }
        local_unregister((uintptr_t)p);
        munmap(p, d->al[i].len);
        d->al[i] = d->al[--d->nal];
        decl_changed();
        return 0;
    }
    return -1;
}

int pimid_pin(pimid_t *d, const void *p, size_t bytes, int writable)
{
    decl_changed();
    return add_range(&d->pin, &d->npin, &d->pincap, (uintptr_t)p, bytes, writable ? PIMID_RANGE_WRITE : 0);
}

int pimid_pin_mapped(pimid_t *d)
{
    FILE *f;
    char line[512];
    size_t cap = 0;

    /* Every launch declares the process's private mappings anyway (PIMID_LAUNCH_MAPPED), as the pages present at the
     * launch. These are declared whole besides (every page, populated and pinned): the C library's heap, which a PE's
     * malloc uses, and its blocks of their own mapping (malloc and calloc above the mmap threshold; a block calloc
     * left untouched has no pages yet). The pin cache keeps them from launch to launch while they stay the same. */
    d->mapped = 1;
    decl_changed();
    f = fopen("/proc/self/maps", "re");
    if (!f)
        return -errno;
    free(d->map);
    d->map = NULL;
    d->nmap = 0;
    d->heap_map = -1;
    while (fgets(line, sizeof(line), f)) {
        unsigned long a, b;
        char perms[8] = "", path[256] = "";

        if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255s", &a, &b, perms, path) < 3)
            continue;
        if (perms[3] != 'p' || perms[0] != 'r' || perms[1] != 'w')
            continue;
        if (a >= (uintptr_t)d->mem && b <= (uintptr_t)d->mem + d->mem_len)
            continue;   /* the PE stacks: declared by every launch */
        if (!strcmp(path, "[heap]")) {
            d->heap_map = (long)d->nmap;
            if (add_range(&d->map, &d->nmap, &cap, a, b - a, PIMID_RANGE_WRITE)) {
                fclose(f);
                return -ENOMEM;
            }
        } else if (!path[0]) {
            /* the C library's blocks that start this anonymous mapping, one after the other */
            while (b - a >= 4096) {
                const uint64_t *h = (const uint64_t *)a;
                const uint64_t sz = h[1] & ~(uint64_t)7;
                if (h[0] || (h[1] & 7) != 2 || sz < 4096 || (sz & 4095) || sz > b - a)
                    break;
                if (add_range(&d->map, &d->nmap, &cap, a, sz, PIMID_RANGE_WRITE)) {
                    fclose(f);
                    return -ENOMEM;
                }
                a += sz;
            }
        }
    }
    fclose(f);
    return 0;
}

static int heap_create(pimid_t *d);
static void heap_flush(struct pe_heap *h);
void pimid_heap_real_free(void *p) __attribute__((weak));   /* pimid_heap.c: the C library's free */

int pimid_heap_prepare(pimid_t *d)
{
    if (!pimid_heap_real_free || d->heap)
        return 0;
    return heap_create(d);
}

int pimid_launch(pimid_t *d, void (*fn)(void *), void *arg, unsigned n)
{
    return pimid_launch_omp(d, fn, arg, n, NULL, PIMID_WS_STATIC, 0);
}

/* the request of a launch of n PEs (pimid_launch_omp): its ranges in d->req (block 0 and the PE stacks, the context's
 * pins, the mappings pimid_pin_mapped declared) and the request itself; 0 or -errno */
static int omp_request(pimid_t *d, unsigned n, struct pimid_launch_req *q)
{
    char *stk = d->mem + PE_BLOCK;
    size_t nr, k = 0, i;
    uint64_t fs;

    nr = 1 + d->npin + d->nmap;
    if (nr > d->reqcap) {
        struct pimid_range *nv = realloc(d->req, nr * sizeof(*nv));
        if (!nv)
            return -ENOMEM;
        d->req = nv;
        d->reqcap = nr;
    }
    if (d->heap_map >= 0) {   /* the heap up to its current end (the host may have grown it since pimid_pin_mapped) */
        uintptr_t top = (uintptr_t)sbrk(0);
        if (top > d->map[d->heap_map].a)
            d->map[d->heap_map].len = top - d->map[d->heap_map].a;
    }
    memset(d->req, 0, nr * sizeof(*d->req));
    d->req[k].addr = (uintptr_t)d->mem;
    d->req[k].len = (size_t)(n + 1) * PE_BLOCK;
    d->req[k++].flags = PIMID_RANGE_WRITE;
    for (i = 0; i < d->npin; i++, k++) {
        d->req[k].addr = d->pin[i].a;
        d->req[k].len = d->pin[i].len;
        d->req[k].flags = d->pin[i].flags;
    }
    for (i = 0; i < d->nmap; i++, k++) {
        d->req[k].addr = d->map[i].a;
        d->req[k].len = d->map[i].len;
        d->req[k].flags = d->map[i].flags;
    }
    __asm__ volatile("mov %%fs:0, %0" : "=r"(fs));   /* the thread pointer (the TCB points to itself) */
    memset(q, 0, sizeof(*q));
    q->entry = (uintptr_t)pimid_pe_entry;
    q->arg = (uintptr_t)d->mem;
    q->exit_rip = (uintptr_t)pimid_pe_exit;
    q->stack_base = (uintptr_t)stk;
    q->stack_stride = PE_BLOCK;
    q->stack_pad = PE_PAD;
    q->fs_base = fs;
    q->ranges = (uintptr_t)d->req;
    q->n_ranges = (uint32_t)nr;
    q->n_pes = n;
    q->flags = PIMID_LAUNCH_MAPPED |  /* the process's private mappings as they are now: its code, data, heap and stacks */
               (d->no_pin_cache ? PIMID_LAUNCH_NO_PIN_CACHE : 0);
    return 0;
}

/* Before a PIM region: the pins a first launch of n PEs would make, made now (PIMID_LAUNCH_PIN_ONLY, the same
 * request), so that the region's first launch finds them in the pin cache and costs what a later launch does (the
 * continuations pin before the region too). Nothing without the pin cache (PIMID_PIN_CACHE=0). */
int pimid_launch_prepin(pimid_t *d, unsigned n)
{
    struct pimid_launch_req q;
    uint32_t idle = 0;
    int r;

    if (!d || d->no_pin_cache)
        return 0;
    if (d->ring)
        n = d->info.ctx_pes;   /* user ring: the ranges of every later launch, so every PE's stack */
    if (n == 0 || n > d->info.ctx_pes)
        return -EINVAL;
    if (!__atomic_compare_exchange_n(&d->running, &idle, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return -EBUSY;
    r = pimid_heap_prepare(d);
    if (d->ring)
        d->decl_gen = __atomic_load_n(&g_decl_gen, __ATOMIC_RELAXED);
    if (!r)
        r = omp_request(d, n, &q);
    if (!r) {
        q.flags |= PIMID_LAUNCH_PIN_ONLY;
        if (ioctl(d->fd, PIMID_IOC_LAUNCH, &q))
            r = -errno;
        else if (d->ring)
            d->ring_declared = 1;   /* the ring's launches run on these ranges */
    }
    __atomic_store_n(&d->running, 0, __ATOMIC_RELEASE);
    return r;
}

/* user ring: command number ring_tail into its slot, then the doorbell (a store to the context's doorbell page) */
static void ring_submit(pimid_t *d, unsigned n)
{
    struct pimid_ring_cmd *c = (struct pimid_ring_cmd *)((char *)d->ring + PIMID_RING_CMD_OFF) +
                               d->ring_tail % PIMID_RING_ENTRIES;
    uint64_t fs;

    __asm__ volatile("mov %%fs:0, %0" : "=r"(fs));   /* the thread pointer (the TCB points to itself) */
    c->entry = (uintptr_t)pimid_pe_entry;
    c->arg = (uintptr_t)d->mem;
    c->exit_rip = (uintptr_t)pimid_pe_exit;
    c->stack_base = (uintptr_t)(d->mem + PE_BLOCK);
    c->stack_stride = PE_BLOCK;
    c->stack_pad = PE_PAD;
    c->fs_base = fs;
    c->fs_stride = 0;
    c->gs_base = 0;
    c->n_pes = n;
    c->flags = (d->info.launch_mode & PIMID_LAUNCH_RING_IRQ) ? PIMID_RING_CMD_IRQ : 0;
    c->seq = d->ring_tail;
    d->ring_tail++;
    d->ring_pending = 1;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *d->db = d->ring_tail;
}

/* resident: the launch record and the records of PEs 0..n-1 for a launch, then the generation that hands it over */
static void team_hand(pimid_t *d, void (*fn)(void *), void *arg, unsigned n, const struct pimid_omp_ws *first,
                      uint32_t rt_kind, uint64_t rt_chunk);

/* resident: the team of all the context's PEs, started by one launch through the driver */
static int team_start(pimid_t *d)
{
    struct launch *L = (struct launch *)d->mem;
    char *stk = d->mem + PE_BLOCK;
    struct pimid_launch_req q;
    const unsigned n = d->info.ctx_pes;
    uint32_t idle = 0;
    unsigned i;
    int e;

    if (!__atomic_compare_exchange_n(&d->running, &idle, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return -EBUSY;
    e = pimid_heap_prepare(d);
    d->decl_gen = __atomic_load_n(&g_decl_gen, __ATOMIC_RELAXED);
    if (!e)
        e = omp_request(d, n, &q);
    if (e) {
        __atomic_store_n(&d->running, 0, __ATOMIC_RELEASE);
        return e;
    }
    L->heap = d->heap;
    L->n = 0;
    L->team_gen = L->team_done = L->team_left = L->team_exit = 0;
    L->launch_no++;             /* (1.13.2): the team's key */
    L->team_no = L->launch_no;
    L->sync_local = (uint32_t)sync_is_local();
    for (i = 0; i < n; i++) {
        struct pe_rec *r = pe_rec(stk, i);
        r->magic = PE_MAGIC;
        r->pe = (int32_t)i;
        r->n = (int32_t)n;
        r->L = L;
        r->sense = 0;
        memset(&r->omp, 0, sizeof(r->omp));
        *(uint64_t *)((char *)r - 8) = (uint64_t)(uintptr_t)pimid_pe_exit;
    }
    q.entry = (uintptr_t)pimid_team_entry;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (ioctl(d->fd, PIMID_IOC_LAUNCH, &q)) {
        e = errno;
        __atomic_store_n(&d->running, 0, __ATOMIC_RELEASE);
        return -e;
    }
    d->team = 1;
    d->team_gen = 0;
    return 0;
}

static void team_hand(pimid_t *d, void (*fn)(void *), void *arg, unsigned n, const struct pimid_omp_ws *first,
                      uint32_t rt_kind, uint64_t rt_chunk)
{
    struct launch *L = (struct launch *)d->mem;
    char *stk = d->mem + PE_BLOCK;
    size_t i;

    L->heap = d->heap;
    L->fn = fn;
    L->arg = arg;
    L->n = n;
    L->bar_count = 0;
    L->bar_sense = 0;
    L->team_left = 0;
    L->launch_no++;             /* (1.13.2): this hand-out's barriers */
    memset(&L->omp, 0, sizeof(L->omp));
    L->omp.rt_kind = rt_kind;
    L->omp.rt_chunk = rt_chunk;
    if (first) {   /* a combined parallel loop or sections: its PEs start inside it */
        struct pimid_omp_ws *w = &L->omp.ws[1 % PIMID_OMP_WS_SLOTS];
        *w = *first;
        w->gen = 1;
        w->lock = 0;
        w->left = n;
        w->next = 0;
    }
    for (i = 0; i < n; i++) {
        struct pe_rec *r = pe_rec(stk, (unsigned)i);
        r->magic = PE_MAGIC;
        r->pe = (int32_t)i;
        r->n = (int32_t)n;
        r->L = L;
        r->sense = 0;
        memset(&r->omp, 0, sizeof(r->omp));
        r->omp.ws_gen = first ? 1 : 0;
    }
    d->team_gen++;
    d->team_pending = 1;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_store_n(&L->team_gen, d->team_gen, __ATOMIC_RELEASE);
    if (L->sync_local)   /* (1.13.2): to PE 0's flag; the PEs hand it on */
        __atomic_store_n(&((struct pe_sync *)stk)->gen_f, (L->team_no << 32) | d->team_gen, __ATOMIC_RELEASE);
}

int pimid_launch_omp(pimid_t *d, void (*fn)(void *), void *arg, unsigned n, const struct pimid_omp_ws *first,
                     uint32_t rt_kind, uint64_t rt_chunk)
{
    struct launch *L = (struct launch *)d->mem;
    char *stk = d->mem + PE_BLOCK;
    struct pimid_launch_req q;
    size_t i;
    uint32_t idle = 0;
    int e;

    if (n == 0 || n > d->info.ctx_pes)
        return -EINVAL;
    if ((d->info.launch_mode & PIMID_LAUNCH_MODE_MASK) == PIMID_LAUNCH_RESIDENT && !d->rank_local) {
        /* resident: the team takes the launch (started first, at the context's first launch) */
        if (d->team_pending)
            return -EBUSY;
        if (d->team && d->decl_gen != __atomic_load_n(&g_decl_gen, __ATOMIC_RELAXED))
            pimid_team_end(d);   /* memory declared since the team started: a new team declares it */
        if (!d->team && (e = team_start(d)))
            return e;
        team_hand(d, fn, arg, n, first, rt_kind, rt_chunk);
        return 0;
    }
    /* a launch of this context is running: refused before its records are touched */
    if (!__atomic_compare_exchange_n(&d->running, &idle, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return -EBUSY;
    /* the allocation functions are wrapped: the PEs get a heap (pimid_heap_prepare makes it before) */
    e = pimid_heap_prepare(d);
    if (d->ring && d->decl_gen != __atomic_load_n(&g_decl_gen, __ATOMIC_RELAXED))
        d->ring_declared = 0;   /* memory declared since the ring's declaration: declared again now */
    if (!e && (!d->ring || !d->ring_declared))   /* user ring: a request only to declare the ranges */
        e = omp_request(d, d->ring ? d->info.ctx_pes : n, &q);
    if (e) {
        __atomic_store_n(&d->running, 0, __ATOMIC_RELEASE);
        return e;
    }
    L->heap = d->heap;
    L->fn = fn;
    L->arg = arg;
    L->n = n;
    L->bar_count = 0;
    L->bar_sense = 0;
    L->launch_no++;             /* (1.13.2): this launch's barriers */
    L->sync_local = (uint32_t)sync_is_local();
    memset(&L->omp, 0, sizeof(L->omp));
    L->omp.rt_kind = rt_kind;
    L->omp.rt_chunk = rt_chunk;
    if (first) {   /* a combined parallel loop or sections: its PEs start inside it */
        struct pimid_omp_ws *w = &L->omp.ws[1 % PIMID_OMP_WS_SLOTS];
        *w = *first;
        w->gen = 1;
        w->lock = 0;
        w->left = n;
        w->next = 0;
    }
    for (i = 0; i < n; i++) {
        struct pe_rec *r = pe_rec(stk, (unsigned)i);
        r->magic = PE_MAGIC;
        r->pe = (int32_t)i;
        r->n = (int32_t)n;
        r->L = L;
        r->sense = 0;
        memset(&r->omp, 0, sizeof(r->omp));
        r->omp.ws_gen = first ? 1 : 0;
        *(uint64_t *)((char *)r - 8) = (uint64_t)(uintptr_t)pimid_pe_exit;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (d->ring) {   /* user ring: the ranges declared once (a region's prepin does it before), then the command */
        if (!d->ring_declared) {
            d->decl_gen = __atomic_load_n(&g_decl_gen, __ATOMIC_RELAXED);
            q.flags |= PIMID_LAUNCH_PIN_ONLY;
            if (ioctl(d->fd, PIMID_IOC_LAUNCH, &q)) {
                int e = errno;
                __atomic_store_n(&d->running, 0, __ATOMIC_RELEASE);
                return -e;
            }
            d->ring_declared = 1;
        }
        ring_submit(d, n);
        return 0;
    }
    if (ioctl(d->fd, PIMID_IOC_LAUNCH, &q)) {
        int e = errno;
        __atomic_store_n(&d->running, 0, __ATOMIC_RELEASE);
        return -e;
    }
    return 0;
}

int pimid_omp_self(struct pimid_omp_launch **ls, struct pimid_omp_pe **ps, int *pe, int *n)
{
    struct pe_rec *r = self_rec();

    if (!r)
        return -1;
    *ls = &r->L->omp;
    *ps = &r->omp;
    *pe = r->pe;
    *n = r->n;
    return 0;
}

const char *pimid_omp_refused(pimid_t *d)
{
    return __atomic_load_n(&((struct launch *)d->mem)->omp.refused, __ATOMIC_ACQUIRE);
}

/* A PE's allocations come from its context's PE heap (pimid_heap.c, PIMID_PE_HEAP_KB): a PE cannot grow the C
 * library's heap (brk and mmap are system calls). */
static size_t pe_heap_kb(void)
{
    const char *e = getenv("PIMID_PE_HEAP_KB");

    return (size_t)(e && atol(e) > 0 ? atol(e) : 1024);
}

/* a launch that ended with a system call on a PE: what it was, or NULL. The number is known when the instruction
 * before the SYSCALL sets it (mov $n, %eax), as the C library's brk and mmap do. */
const char *pimid_pe_syscall(const struct pimid_status *st, char *buf, size_t len)
{
    const uintptr_t rip = (uintptr_t)st->fault_rip;
    const unsigned char *ins = (const unsigned char *)rip;
    long nr = -1;

    if (st->status != PIMID_ST_FAULT || st->fault_vector != 6 || rip < 4096 || ins[0] != 0x0f || ins[1] != 0x05)
        return NULL;
    if (ins[-5] == 0xb8) {
        uint32_t v;
        memcpy(&v, ins - 4, 4);
        nr = (long)v;
    }
    if (nr == 12 || nr == 9 || nr == 25 || nr == 10)   /* brk, mmap, mremap, mprotect */
        snprintf(buf, len, "a PE needed heap growth (system call %ld at 0x%llx; a PE makes none): a PE's allocations "
                 "come from the PE heap, PIMID_PE_HEAP_KB (now %zu KiB)", nr, (unsigned long long)rip, pe_heap_kb());
    else if (nr >= 0)
        snprintf(buf, len, "PE %u made system call %ld (at 0x%llx); a PE makes none", st->fault_pe, nr,
                 (unsigned long long)rip);
    else
        snprintf(buf, len, "PE %u made a system call (at 0x%llx); a PE makes none", st->fault_pe,
                 (unsigned long long)rip);
    return buf;
}

static void status_of_wait(struct pimid_status *st, const struct pimid_wait_req *w)
{
    st->status = w->status;
    st->reason = w->reason;
    st->fault_pe = w->fault_pe;
    st->fault_vector = w->fault_vector;
    st->fault_error = w->fault_error;
    st->fault_addr = w->fault_addr;
    st->fault_rip = w->fault_rip;
    st->pinned_pages = w->pinned_pages;
    st->faults = w->faults;
    st->fault_pages_on_node = w->fault_pages_on_node;
}

/* user ring: until the device has completed every command written; polled in the ring page, or with the device's ring
 * interrupt (and without poll) asleep in RING_WAIT */
static int ring_wait(pimid_t *d, struct pimid_status *st, unsigned flags)
{
    const struct pimid_ring_done *dn = d->ring;
    const uint32_t want = d->ring_tail;
    uint32_t status;

    if (!(flags & PIMID_WAIT_POLL) && (d->info.launch_mode & PIMID_LAUNCH_RING_IRQ)) {
        struct pimid_ring_wait w;

        memset(&w, 0, sizeof(w));
        w.seq = want;
        while (ioctl(d->fd, PIMID_IOC_RING_WAIT, &w) && errno == EINTR)
            ;
    }
    while ((int32_t)(__atomic_load_n(&dn->seq, __ATOMIC_ACQUIRE) - want) < 0)
        __builtin_ia32_pause();
    status = __atomic_load_n(&dn->status, __ATOMIC_ACQUIRE);
    d->ring_pending = 0;
    __atomic_store_n(&d->running, 0, __ATOMIC_RELEASE);
    if (st) {
        memset(st, 0, sizeof(*st));
        st->status = status & 0xff;
        st->reason = (status >> 8) & 0xff;
        st->fault_pe = dn->fault_pe;
        st->fault_vector = dn->fault_vector;
        st->fault_error = dn->fault_error;
        st->fault_addr = dn->fault_addr;
        st->fault_rip = dn->fault_rip;
    }
    return (status & 0xff) == PIMID_ST_DONE ? 0 : -1;
}

static int wait_common(pimid_t *d, struct pimid_status *st, unsigned flags);

/* resident: until the team's PEs have completed the launch handed to them (polled in block 0). A PE that refused a
 * construct, or a fault that ended the team (seen by a WAIT that does not block, every 2^20 polls), ends the team: its
 * launch's status is collected and returned. */
static int team_wait(pimid_t *d, struct pimid_status *st)
{
    struct launch *L = (struct launch *)d->mem;
    const uint32_t gen = d->team_gen;
    unsigned long spins = 0;

    d->team_pending = 0;
    while (__atomic_load_n(&L->team_done, __ATOMIC_ACQUIRE) != gen) {
        if (__atomic_load_n(&L->omp.abort, __ATOMIC_RELAXED))
            break;
        if (!(++spins & ((1ul << 20) - 1))) {
            struct pimid_wait_req w;

            memset(&w, 0, sizeof(w));
            w.flags = PIMID_WAIT_PEEK;
            if (!ioctl(d->fd, PIMID_IOC_WAIT, &w) && w.status != PIMID_ST_RUNNING) {   /* the team has ended */
                d->team = 0;
                if (w.status != PIMID_ST_IDLE)
                    __atomic_store_n(&d->running, 0, __ATOMIC_RELEASE);
                if (st) {
                    memset(st, 0, sizeof(*st));
                    status_of_wait(st, &w);
                }
                return -1;
            }
        }
        __builtin_ia32_pause();
    }
    if (__atomic_load_n(&L->team_done, __ATOMIC_ACQUIRE) == gen) {
        if (st) {
            memset(st, 0, sizeof(*st));
            st->status = PIMID_ST_DONE;
        }
        return 0;
    }
    d->team = 0;   /* a refusal: the team's launch has failed; collected through the driver */
    wait_common(d, st, 0);
    return -1;
}

/* resident: the team ends (its PEs return to their exit) and its launch is collected; nothing without a team */
void pimid_team_end(pimid_t *d)
{
    struct launch *L;

    if (!d || !d->team)
        return;
    if (d->team_pending)
        (void)team_wait(d, NULL);
    if (!d->team)
        return;
    L = (struct launch *)d->mem;
    __atomic_store_n(&L->team_exit, 1, __ATOMIC_RELEASE);
    d->team_gen++;
    __atomic_store_n(&L->team_gen, d->team_gen, __ATOMIC_RELEASE);
    if (L->sync_local)   /* (1.13.2): the exit generation down the PEs' flags too */
        __atomic_store_n(&((struct pe_sync *)(d->mem + PE_BLOCK))->gen_f, (L->team_no << 32) | d->team_gen, __ATOMIC_RELEASE);
    d->team = 0;
    (void)wait_common(d, NULL, 0);
    heap_flush(d->heap);
}

static int wait_common(pimid_t *d, struct pimid_status *st, unsigned flags)
{
    struct pimid_wait_req w;

    if (d->ring_pending)
        return ring_wait(d, st, flags);
    if (d->team_pending)
        return team_wait(d, st);
    memset(&w, 0, sizeof(w));
    w.flags = flags;
    while (ioctl(d->fd, PIMID_IOC_WAIT, &w)) {
        if (errno != EINTR) {
            if (st) {
                memset(st, 0, sizeof(*st));
                st->status = PIMID_ST_IDLE;
            }
            return -1;
        }
    }
    if (w.status != PIMID_ST_IDLE)
        __atomic_store_n(&d->running, 0, __ATOMIC_RELEASE);   /* the launch has ended: the context takes another */
    if (st)
        status_of_wait(st, &w);
    return w.status == PIMID_ST_DONE ? 0 : -1;
}

int pimid_wait(pimid_t *d, struct pimid_status *st)
{
    int r = wait_common(d, st, 0);

    heap_flush(d->heap);
    return r;
}

int pimid_wait_poll(pimid_t *d, struct pimid_status *st)
{
    int r = wait_common(d, st, PIMID_WAIT_POLL);

    heap_flush(d->heap);
    return r;
}

int pimid_abort(pimid_t *d)
{
    return ioctl(d->fd, PIMID_IOC_ABORT) ? -errno : 0;
}

/* ---- the PE heap ----
 * One mapping of the library's per context, touched and pinned with every launch, divided into power-of-two blocks;
 * a 16-byte header before each pointer holds the block's size class and the pointer's offset in its block. A freed
 * block goes on its class's free list. Every PE heap of the process is listed in g_heaps, so a block is freed into
 * its own heap from any thread, on a PE or on the host. A block of the C library's heap freed on a PE is freed when
 * its thread is back on the host (t_defer). */
#define PH_MAGIC   0x5045480000000000ull
#define PH_MAXK    40
#define MAX_HEAPS  1024
struct pe_heap {
    char *base, *cur, *end;
    int lk;
    void *fl[PH_MAXK];
    void *defer;               /* C library blocks freed on a PE, freed on the host after the launch */
};
static struct pe_heap *g_heaps[MAX_HEAPS];
static int g_nheaps;
void pimid_heap_real_free(void *p) __attribute__((weak));   /* pimid_heap.c: the C library's free */

static void ph_lock(struct pe_heap *h)
{
    while (__atomic_exchange_n(&h->lk, 1, __ATOMIC_ACQUIRE))
        __builtin_ia32_pause();
}

static void ph_unlock(struct pe_heap *h)
{
    __atomic_store_n(&h->lk, 0, __ATOMIC_RELEASE);
}

/* the PE heap of the caller: its continuation's context's, or its launch's; NULL on the host */
static struct pe_heap *cur_heap(void)
{
    struct pe_rec *r;

    if (t_cont_on)
        return t_cont ? t_cont->heap : NULL;
    r = self_rec();
    return r ? r->L->heap : NULL;
}

int pimid_heap_on(void)
{
    return cur_heap() != NULL;
}

struct pe_heap *pimid_heap_owner(const void *p)
{
    int i, n = __atomic_load_n(&g_nheaps, __ATOMIC_ACQUIRE);

    for (i = 0; i < n; i++) {
        struct pe_heap *h = g_heaps[i];

        if (h && (const char *)p >= h->base && (const char *)p < h->end)
            return h;
    }
    return NULL;
}

static void *ph_alloc(struct pe_heap *h, size_t n, size_t align);

/* on a PE: n bytes aligned to align (a power of two up to 4096) from its context's heap; NULL when it is full */
void *pimid_heap_alloc(size_t n, size_t align)
{
    return ph_alloc(cur_heap(), n, align);
}

static void *ph_alloc(struct pe_heap *h, size_t n, size_t align)
{
    size_t need, sz;
    unsigned k = 5;
    char *blk, *p;

    if (!h)
        return NULL;
    if (align < 16)
        align = 16;
    if (align > 4096 || (align & (align - 1)))
        return NULL;
    need = n + align;
    if (need < n)
        return NULL;
    while (k < PH_MAXK && ((size_t)1 << k) < need)
        k++;
    if (k >= PH_MAXK)
        return NULL;
    sz = (size_t)1 << k;
    ph_lock(h);
    blk = h->fl[k];
    if (blk)
        h->fl[k] = *(void **)blk;
    else if ((size_t)(h->end - h->cur) >= sz) {
        blk = h->cur;
        h->cur += sz;
    }
    ph_unlock(h);
    if (!blk)
        return NULL;
    p = (char *)(((uintptr_t)blk + 16 + align - 1) & ~(uintptr_t)(align - 1));
    ((uint64_t *)p)[-2] = PH_MAGIC | k;
    ((uint64_t *)p)[-1] = (uint64_t)(p - blk);
    return p;
}

size_t pimid_heap_size(const void *p)
{
    const uint64_t *hd = (const uint64_t *)p - 2;

    return ((size_t)1 << (hd[0] & 0xff)) - (size_t)hd[1];
}

void pimid_heap_free(struct pe_heap *h, void *p)
{
    uint64_t *hd = (uint64_t *)p - 2;
    unsigned k;
    char *blk;

    if ((hd[0] & ~0xffull) != PH_MAGIC)
        return;     /* not a block's pointer */
    k = (unsigned)(hd[0] & 0xff);
    blk = (char *)p - hd[1];
    hd[0] = 0;
    ph_lock(h);
    *(void **)blk = h->fl[k];
    h->fl[k] = blk;
    ph_unlock(h);
}

void pimid_heap_defer(void *p)
{
    struct pe_heap *h = cur_heap();

    if (!h)
        return;
    ph_lock(h);
    *(void **)p = h->defer;
    h->defer = p;
    ph_unlock(h);
}

/* on the host: the C library blocks the PEs freed */
static void heap_flush(struct pe_heap *h)
{
    void *p;

    if (!h)
        return;
    ph_lock(h);
    p = h->defer;
    h->defer = NULL;
    ph_unlock(h);
    while (p) {
        void *n = *(void **)p;

        if (pimid_heap_real_free)
            pimid_heap_real_free(p);
        p = n;
    }
}

static int heap_create(pimid_t *d)
{
    size_t len = pe_heap_kb() * 1024;
    struct pe_heap *h;
    char *m;
    int i;

    len = (len + 4095) & ~(size_t)4095;
    m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED)
        return -errno;
    memset(m, 0, len);   /* every page present: pinned with every launch */
    h = (struct pe_heap *)m;
    h->base = m;
    h->cur = m + ((sizeof(*h) + 63) & ~(size_t)63);
    h->end = m + len;
    i = __atomic_fetch_add(&g_nheaps, 0, __ATOMIC_ACQUIRE);
    do {
        if (i >= MAX_HEAPS) {
            munmap(m, len);
            return -ENOSPC;
        }
    } while (!__atomic_compare_exchange_n(&g_nheaps, &i, i + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    g_heaps[i] = h;
    d->heap = h;
    if (add_range(&d->pin, &d->npin, &d->pincap, (uintptr_t)m, len, PIMID_RANGE_WRITE))
        return -ENOMEM;
    (void)pimid_place(d, m, len, 0);   /* in the PE's memory (the context's first PE), before it is pinned */
    prepin(d, (uintptr_t)m, len, PIMID_RANGE_WRITE);   /* pinned now, not by the first launch */
    return 0;
}

/* ---- the continuation launch ---- */

#define STACK_TOUCH (256 * 1024)   /* the thread's stack below pimid_continue, touched so that it is pinned */
#define CSTK_LEN    (64 * 1024)
#define XS_ROUND(b) (((size_t)(b) + 63) & ~(size_t)63)   /* an XSAVE image's bytes, to 64 */

static int cont_setup(pimid_t *d)
{
    unsigned a, b, c, x;
    int r;

    if (!__get_cpuid(1, &a, &b, &c, &x) || !(c & (1u << 27)))
        return -ENOTSUP;   /* no XSAVE enabled by the kernel */
    if (!__get_cpuid_count(0xd, 0, &a, &b, &c, &x) || b == 0 || CX_OFF + CX_XSAVE + 2 * XS_ROUND(b) > PE_BLOCK)
        return -ENOTSUP;
    d->cstk = mmap(NULL, CSTK_LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (d->cstk == MAP_FAILED) {
        d->cstk = NULL;
        return -errno;
    }
    d->cstk_len = CSTK_LEN;
    if (!d->heap && (r = heap_create(d)))
        return r;
    d->cx = d->mem + CX_OFF;   /* block 0 is zeroed at the open: the XSAVE header's reserved bytes are 0 */
    d->pgin = d->cx + CX_XSAVE + XS_ROUND(b);   /* the page-in stub's image, 64-byte aligned as the frame's */
    return 0;
}

/* the 256 KiB of the thread's stack below the caller, present (bounded by the stack's own mapping) */
static __attribute__((noinline)) void stack_touch(void)
{
    pthread_attr_t at;
    uintptr_t sp, lo, p;
    void *sa;
    size_t ss;

    __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
    lo = sp > STACK_TOUCH ? sp - STACK_TOUCH : 0;
    if (!pthread_getattr_np(pthread_self(), &at)) {
        if (!pthread_attr_getstack(&at, &sa, &ss) && (uintptr_t)sa + 4096 > lo)
            lo = (uintptr_t)sa + 4096;
        pthread_attr_destroy(&at);
    }
    for (p = (sp - 512) & ~(uintptr_t)4095; p >= lo && p >= 4096; p -= 4096)
        *(volatile char *)p = 0;
}

/* PIMID_PE_LOCAL_WHOLE=0: a continuation pins only the present pages of its PE-local memory, its used part too */
static int local_whole(void)
{
    const char *e = getenv("PIMID_PE_LOCAL_WHOLE");

    return !(e && !strcmp(e, "0"));
}

/* [*lo, *hi): the pages of the mapping [a, b) from its first present page to its last (mincore), page aligned; empty
 * when none is present */
static void local_used(uintptr_t a, uintptr_t b, uintptr_t *lo, uintptr_t *hi)
{
    const size_t chunk = (size_t)1 << 30;   /* 1 GiB of the mapping per call: a 256 KiB vector */
    static __thread unsigned char *vec;
    uintptr_t c;

    *lo = *hi = 0;
    if (!vec && !(vec = malloc(chunk >> 12)))
        return;
    for (c = a; c < b; c += chunk) {
        const size_t len = b - c < chunk ? b - c : chunk, np = len >> 12;
        size_t i;

        if (mincore((void *)c, len, vec))
            return;
        for (i = 0; i < np; i++) {
            if (!(vec[i] & 1))
                continue;
            if (!*hi)
                *lo = c + (i << 12);
            *hi = c + ((i + 1) << 12);
        }
    }
}

/* a C library malloc arena's heap (a thread's arena: an anonymous mapping, not [heap]): it starts at a multiple of the
 * heap size (64 MiB) with the heap's header, whose writable size (mprotect_size) is the mapping's and whose used size
 * is within it. Its pages are the threads' malloc blocks, not a stack, even when the mapping lies just above another
 * arena's unused reserve (inaccessible, as a stack's guard page is). */
static int arena_heap(unsigned long a, unsigned long b)
{
    const unsigned long *h = (const unsigned long *)a;   /* ar_ptr, prev, size, mprotect_size */

    if (a & ((64ul << 20) - 1) || b - a < 4096)
        return 0;
    return h[0] != 0 && h[3] == b - a && h[2] >= 4096 && h[2] <= h[3];
}

/* the private mappings as a continuation pins them: the whole mapping, missing pages faulted in, except the thread
 * stacks ([stack], and a writable anonymous mapping just above a guard page that is not a malloc arena's heap,
 * arena_heap) and the mappings larger than
 * PIMID_PE_PIN_MB (256 MiB by default), where the present pages are pinned. PE-local memory (any context's): the
 * present pages; a rank's context (pimid_open_rank) declares the PE-local memory it does not pin (loc_mine) without
 * pins, PIMID_RANGE_NOPIN: its PE may still reach those pages while they are present, which is safe without a pin
 * (the notes above loc_mine) */
static int cont_maps(pimid_t *d)
{
    const char *e = getenv("PIMID_PE_PIN_MB");
    unsigned long cap = (unsigned long)(e && atol(e) > 0 ? atol(e) : 256) << 20;
    unsigned long prev_b = 0;
    int prev_guard = 0;
    FILE *f = fopen("/proc/self/maps", "re");
    char line[512];

    if (!f)
        return -errno;
    d->ncmap = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long a, b;
        char perms[8] = "", path[256] = "";
        unsigned flags = 0;
        int guard, above_guard;

        if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255s", &a, &b, perms, path) < 3)
            continue;
        guard = perms[0] == '-' && perms[1] == '-' && perms[2] == '-';
        above_guard = prev_guard && prev_b == a;
        prev_guard = guard;
        prev_b = b;
        if (perms[3] == 's' && !strcmp(path, "/dev/pimid0")) {   /* PE-local memory (any context's) */
            const unsigned pin = !d->rank_local || loc_pinned(d, a, b) ? PIMID_RANGE_PRESENT : PIMID_RANGE_NOPIN;
            uintptr_t lo = 0, hi = 0;

            if (pin == PIMID_RANGE_PRESENT && perms[1] == 'w' && local_whole()) {
                /* the PE-local memory this context pins: the part it uses whole (missing pages faulted in, from
                 * their PE's units), as a private mapping's whole; that part is from the start of the slot (one
                 * PE's part of the mapping, or the mapping) of its first present page to its last present page
                 * (local_used). The rest: the pages present now. */
                local_used(a, b, &lo, &hi);
                if (hi > lo) {
                    const size_t sl = loc_slot(a);

                    lo = sl ? a + (lo - a) / sl * sl : a;
                }
            }
            if (hi > lo) {
                if ((lo > a && add_range(&d->cmap, &d->ncmap, &d->cmapcap, a, lo - a, pin | PIMID_RANGE_WRITE)) ||
                    add_range(&d->cmap, &d->ncmap, &d->cmapcap, lo, hi - lo, PIMID_RANGE_WRITE) ||
                    (hi < b && add_range(&d->cmap, &d->ncmap, &d->cmapcap, hi, b - hi, pin | PIMID_RANGE_WRITE))) {
                    fclose(f);
                    return -ENOMEM;
                }
                continue;
            }

            if (add_range(&d->cmap, &d->ncmap, &d->cmapcap, a, b - a,
                          pin | (perms[1] == 'w' ? PIMID_RANGE_WRITE : 0))) {
                fclose(f);
                return -ENOMEM;
            }
            continue;
        }
        if (perms[3] != 'p' || (perms[0] != 'r' && perms[1] != 'w'))
            continue;
        if (!strcmp(path, "[vvar]") || !strcmp(path, "[vdso]") || !strcmp(path, "[vsyscall]"))
            continue;
        if (perms[1] == 'w')
            flags |= PIMID_RANGE_WRITE;
        if (!strcmp(path, "[stack]") || (above_guard && perms[1] == 'w' && !path[0] && !arena_heap(a, b)) || b - a > cap)
            flags |= PIMID_RANGE_PRESENT;
        {   /* block 0 + the PE stack and the PE heap are pinned whole: the mapping's parts outside them */
            uintptr_t hole[2][2] = {{(uintptr_t)d->mem, (uintptr_t)d->mem + d->mem_len}, {0, 0}}, cur = a;
            int j;

            if (d->heap) {
                hole[1][0] = (uintptr_t)d->heap->base;
                hole[1][1] = (uintptr_t)d->heap->end;
                if (hole[1][0] < hole[0][0]) {
                    uintptr_t t0 = hole[0][0], t1 = hole[0][1];
                    hole[0][0] = hole[1][0];
                    hole[0][1] = hole[1][1];
                    hole[1][0] = t0;
                    hole[1][1] = t1;
                }
            }
            for (j = 0; j < 2 && cur < b; j++) {
                if (hole[j][1] <= cur || hole[j][0] >= b || hole[j][0] == hole[j][1])
                    continue;
                if (hole[j][0] > cur && add_range(&d->cmap, &d->ncmap, &d->cmapcap, cur, hole[j][0] - cur, flags)) {
                    fclose(f);
                    return -ENOMEM;
                }
                cur = hole[j][1];
            }
            if (cur < b && add_range(&d->cmap, &d->ncmap, &d->cmapcap, cur, b - cur, flags)) {
                fclose(f);
                return -ENOMEM;
            }
        }
    }
    fclose(f);
    return 0;
}

/* ---- placement (PIMID_IOC_PLACE): memory a PE will use moved into its units before a region, as SE mode keeps a
 * PE's data in the PE's own memory. Without PE-local memory (ENODEV) or an older driver (ENOTTY) nothing moves. */
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif

/* the ranges [a[i], a[i] + len[i]) moved into the units of the device's PE pe */
static int place_ranges(pimid_t *d, const struct range *v, size_t n, unsigned pe)
{
    struct pimid_place_req q;
    struct pimid_range *r;
    size_t i;
    int ret = 0;

    if (!n)
        return 0;
    if (n > PIMID_MAX_RANGES)
        n = PIMID_MAX_RANGES;
    r = calloc(n, sizeof(*r));
    if (!r)
        return -ENOMEM;
    for (i = 0; i < n; i++) {
        r[i].addr = v[i].a;
        r[i].len = v[i].len;
    }
    memset(&q, 0, sizeof(q));
    q.ranges = (uintptr_t)r;
    q.n_ranges = (uint32_t)n;
    q.pe = pe;
    if (ioctl(d->fd, PIMID_IOC_PLACE, &q))
        ret = -errno;
    free(r);
    return ret;
}

int pimid_place(pimid_t *d, const void *p, size_t bytes, unsigned pe)
{
    struct range v;

    if (!d || pe >= d->info.ctx_pes)
        return -EINVAL;
    v.a = (uintptr_t)p;
    v.len = bytes;
    v.flags = 0;
    return place_ranges(d, &v, 1, d->info.ctx_first + pe);
}

/* the calling thread's stack: the 256 KiB below the caller touched, then the stack's present pages */
static void thread_stack(uintptr_t *lo, uintptr_t *hi);

int pimid_place_stack(pimid_t *d)
{
    struct range v[2];
    uintptr_t lo = 0, hi = 0;

    if (!d)
        return -EINVAL;
    stack_touch();
    thread_stack(&lo, &hi);
    v[0].a = lo;
    v[0].len = hi - lo;
    v[0].flags = 0;
    v[1].a = (uintptr_t)d->mem;   /* block 0: the continuation's frame */
    v[1].len = PE_BLOCK;
    v[1].flags = 0;
    return hi > lo ? place_ranges(d, v, 2, d->info.ctx_first) : place_ranges(d, v + 1, 1, d->info.ctx_first);
}

/* the process's private writable memory, made present where a continuation pins a mapping whole (missing pages
 * faulted in: every private mapping but the stacks, up to PIMID_PE_PIN_MB), moved into the context's first PE: a
 * program whose region runs on one PE (a serial kernel, one MPI rank, an OpenMP program on one PE) */
int pimid_place_private(pimid_t *d)
{
    const char *e = getenv("PIMID_PE_PIN_MB");
    unsigned long cap = (unsigned long)(e && atol(e) > 0 ? atol(e) : 256) << 20;
    unsigned long prev_b = 0;
    int prev_guard = 0, r;
    struct range *v = NULL;
    size_t n = 0, vc = 0;
    char line[512];
    FILE *f;

    if (!d)
        return -EINVAL;
    stack_touch();
    f = fopen("/proc/self/maps", "re");
    if (!f)
        return -errno;
    while (fgets(line, sizeof(line), f)) {
        unsigned long a, b;
        char perms[8] = "", path[256] = "";
        int guard, above_guard;

        if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255s", &a, &b, perms, path) < 3)
            continue;
        guard = perms[0] == '-' && perms[1] == '-' && perms[2] == '-';
        above_guard = prev_guard && prev_b == a;
        prev_guard = guard;
        prev_b = b;
        if (perms[3] != 'p' || perms[1] != 'w')
            continue;
        if (!strcmp(path, "[vvar]") || !strcmp(path, "[vdso]") || !strcmp(path, "[vsyscall]"))
            continue;
        if (!(!strcmp(path, "[stack]") || (above_guard && !path[0] && !arena_heap(a, b)) || b - a > cap))
            (void)madvise((void *)a, b - a, MADV_POPULATE_WRITE);
        if (add_range(&v, &n, &vc, a, b - a, 0)) {
            fclose(f);
            free(v);
            return -ENOMEM;
        }
    }
    fclose(f);
    r = place_ranges(d, v, n, d->info.ctx_first);
    free(v);
    return r;
}

/* OpenMP: block 0 (the launch's record) into the context's first PE, and PE i's stack block into PE i */
int pimid_place_pe_stacks(pimid_t *d)
{
    unsigned i;
    int r = 0;

    if (!d)
        return -EINVAL;
    for (i = 0; i <= d->info.ctx_pes && !r; i++) {
        struct range v;

        v.a = (uintptr_t)d->mem + (size_t)i * PE_BLOCK;
        v.len = PE_BLOCK;
        v.flags = 0;
        r = place_ranges(d, &v, 1, d->info.ctx_first + (i ? i - 1 : 0));
    }
    return r;
}

static void thread_stack(uintptr_t *lo, uintptr_t *hi)
{
    pthread_attr_t at;
    void *sa;
    size_t ss;

    *lo = *hi = 0;
    if (!pthread_getattr_np(pthread_self(), &at)) {
        if (!pthread_attr_getstack(&at, &sa, &ss)) {
            *lo = (uintptr_t)sa;
            *hi = (uintptr_t)sa + ss;
        }
        pthread_attr_destroy(&at);
    }
}

/* the launch request: one PE, starting at pimid_cx_entry with the frame, on the thread's FS and GS base; with
 * PIMID_PIN_CACHE=0 it pins its ranges afresh (PIMID_LAUNCH_NO_PIN_CACHE), as pimid_launch_omp's launches do */
static int cont_request(pimid_t *d, struct pimid_launch_req *q)
{
    size_t nr = 1 + d->npin + d->ncmap, k = 0, i;
    unsigned long gs = 0;
    uint64_t fs;

    if (nr > PIMID_MAX_RANGES)
        return -E2BIG;
    if (nr > d->reqcap) {
        struct pimid_range *nv = realloc(d->req, nr * sizeof(*nv));

        if (!nv)
            return -ENOMEM;
        d->req = nv;
        d->reqcap = nr;
    }
    memset(d->req, 0, nr * sizeof(*d->req));
    d->req[k].addr = (uintptr_t)d->mem;
    d->req[k].len = 2 * PE_BLOCK;
    d->req[k++].flags = PIMID_RANGE_WRITE;
    for (i = 0; i < d->npin; i++, k++) {
        d->req[k].addr = d->pin[i].a;
        d->req[k].len = d->pin[i].len;
        d->req[k].flags = d->pin[i].flags;
    }
    for (i = 0; i < d->ncmap; i++, k++) {
        d->req[k].addr = d->cmap[i].a;
        d->req[k].len = d->cmap[i].len;
        d->req[k].flags = d->cmap[i].flags;
    }
    __asm__ volatile("mov %%fs:0, %0" : "=r"(fs));
    syscall(SYS_arch_prctl, ARCH_GET_GS, &gs);
    memset(q, 0, sizeof(*q));
    q->entry = (uintptr_t)pimid_cx_entry;
    q->arg = (uintptr_t)d->cx;
    q->exit_rip = (uintptr_t)pimid_pe_exit;
    q->stack_base = (uintptr_t)d->mem + PE_BLOCK;
    q->stack_stride = PE_BLOCK;
    q->stack_pad = PE_PAD;
    q->fs_base = fs;
    q->gs_base = gs;
    q->ranges = (uintptr_t)d->req;
    q->n_ranges = (uint32_t)nr;
    q->n_pes = 1;
    q->flags = d->no_pin_cache ? PIMID_LAUNCH_NO_PIN_CACHE : 0;   /* PIMID_PIN_CACHE=0: pinned afresh, as a launch */
    return 0;
}

/* on the PE: a scratchpad query (pimid_spm.h's magic op), which tells the simulator that the thread now runs on this
 * PE, so that a scratchpad the thread opened on the host follows it; the answer is not used (outside the simulator the
 * instruction does nothing) */
static void cont_note_pe(void)
{
    volatile uint64_t m[6] = {0, 0, 0, 0, 0, 0};

    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"((uint64_t)2061), "d"(m) : "memory");
}

static __thread struct pimid_launch_req t_creq;
static __thread int t_cerr;
static __thread uintptr_t t_cstk_lo, t_cstk_hi;   /* (1.13.2): the thread's stack, which the continuation's PE runs on */

/* the thread, on its own stack while the PE runs: launch, wait, and continue where the PE handed back */
static void cont_drive(void *arg)
{
    pimid_t *d = arg;
    char buf[256];

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (ioctl(d->fd, PIMID_IOC_LAUNCH, &t_creq)) {
        t_cerr = -errno;
        pimid_cx_load(d->cx, 3);     /* the PE did not start: back where the thread was */
    }
    if (wait_common(d, &d->cst, (d->cflags & PIMID_CONT_POLL) ? PIMID_WAIT_POLL : 0)) {
        const uintptr_t fa = (uintptr_t)d->cst.fault_addr;
        const int loc = d->cst.status == PIMID_ST_FAULT && d->cst.fault_vector == 14 && loc_holds(fa);

        fprintf(stderr, "[libpimid] FATAL: the continuation on PE %u failed: %s%s\n", d->info.ctx_first,
                pimid_status_text(&d->cst, buf, sizeof(buf)),
                loc ? " (PE-local memory the continuation found not present)" : "");
        _exit(70);   /* the PE may have changed the thread's stack: it cannot run on */
    }
    pimid_cx_load(d->cx, 2);         /* the PE's registers and XSAVE image, in pimid_return */
}

static __attribute__((noinline)) int cont_once(pimid_t *d, unsigned flags)
{
    long v;
    int r;

    if (!d->cx && (r = cont_setup(d)))
        return r;
    stack_touch();
    if ((r = cont_maps(d)) || (r = cont_request(d, &t_creq)))
        return r;
    d->cflags = flags;
    t_cerr = 0;
    t_cont = d;
    t_cont_on = 1;
    thread_stack(&t_cstk_lo, &t_cstk_hi);
    v = pimid_cx_save(d->cx);
    if (v == 0)
        pimid_cx_call_on(cont_drive, d, d->cstk + d->cstk_len);
    if (v == 1) {                   /* on the PE */
        cont_note_pe();
        if (t_cstk_hi > t_cstk_lo)
            pe_declare_stack(t_cstk_lo, t_cstk_hi);
        t_pgin = (d->info.fault_mode & PIMID_FAULTS_REPLAY) ? NULL : d->pgin;
        return 0;
    }
    t_cont_on = 0;                  /* the launch did not start */
    return t_cerr ? t_cerr : -EIO;
}

int pimid_continue(pimid_t *d, unsigned flags)
{
    int r, tries;

    if (!d)
        return -EINVAL;
    if (t_cont_on || pimid_on_pe())
        return -EBUSY;
    pimid_team_end(d);   /* resident: the context's team ends first; a continuation launches through the driver */
    for (tries = 0;; tries++) {
        r = cont_once(d, flags);   /* 0 on the PE */
        /* EFAULT: a mapping the launch listed went away before the driver pinned it (another thread of the
         * process unmapped it); list the mappings again */
        if (r != -EFAULT || tries >= 16)
            return r;
    }
}

void pimid_return(void)
{
    long v;

    if (!t_cont_on || !t_cont)
        return;
    v = pimid_cx_save(t_cont->cx);
    if (v == 0)
        pimid_pe_exit();            /* the PE ends at its UD2 */
    t_cont_on = 0;                  /* the thread, back on the host */
    t_pgin = NULL;
    heap_flush(t_cont->heap);
}

/* pimid_spm.h's call of pimid_page_in (rdi: the address, rsi: write) from inline assembly: every general register
 * and the flags are kept, so the compiled kernel around the call keeps its registers; the caller has stepped over its
 * red zone. (1.13.2) Where the PE's own page fault brings the page in (faults: replay) or ends the launch, the stub
 * touches the page itself, as pimid_page_in does there, and calls nothing, so the vector state is untouched. A
 * continuation on a device that pins goes back to the host for the page (pimid_page_in), whose code may change the
 * vector state: the whole XSAVE state is kept around the call, in the context's block 0 (t_pgin), not on the PE's
 * stack, which on a compute unit with a scratchpad is the scratchpad's stack share (pim.pe.stack). Before 1.13.2 the
 * image was on the stack, and with the stack in the scratchpad a PE that brought a page in took 4 KiB more of it. */
__asm__(".text\n"
        ".globl pimid_page_in_stub\n"
        ".type pimid_page_in_stub, @function\n"
        "pimid_page_in_stub:\n"
        "    pushq %rbp\n"
        "    movq %rsp, %rbp\n"
        "    pushq %rax\n    pushq %rbx\n    pushq %rcx\n    pushq %rdx\n    pushq %rsi\n    pushq %rdi\n"
        "    pushq %r8\n    pushq %r9\n    pushq %r10\n    pushq %r11\n    pushq %r12\n    pushq %r13\n"
        "    pushq %r14\n    pushq %r15\n"
        "    pushfq\n"
        "    movq t_pgin@gottpoff(%rip), %rax\n"
        "    movq %fs:(%rax), %r14\n"
        "    testq %r14, %r14\n"
        "    jnz 2f\n"
        "    andq $-4096, %rdi\n"
        "    testl %esi, %esi\n"
        "    jz 1f\n"
        "    lock addb $0, (%rdi)\n"
        "    jmp 3f\n"
        "1:\n"
        "    movb (%rdi), %al\n"
        "    jmp 3f\n"
        "2:\n"
        "    movq %rdi, %r12\n"
        "    movq %rsi, %r13\n"
        "    andq $-16, %rsp\n"
        "    xorl %eax, %eax\n"
        "    movq %rax, 512(%r14)\n    movq %rax, 520(%r14)\n    movq %rax, 528(%r14)\n    movq %rax, 536(%r14)\n"
        "    movq %rax, 544(%r14)\n    movq %rax, 552(%r14)\n    movq %rax, 560(%r14)\n    movq %rax, 568(%r14)\n"
        "    movl $-1, %eax\n"
        "    movl $-1, %edx\n"
        "    xsave64 (%r14)\n"
        "    movq %r12, %rdi\n"
        "    movl %r13d, %esi\n"
        "    call pimid_page_in@PLT\n"
        "    movl $-1, %eax\n"
        "    movl $-1, %edx\n"
        "    xrstor64 (%r14)\n"
        "3:\n"
        "    leaq -120(%rbp), %rsp\n"
        "    popfq\n"
        "    popq %r15\n    popq %r14\n    popq %r13\n    popq %r12\n    popq %r11\n    popq %r10\n"
        "    popq %r9\n    popq %r8\n    popq %rdi\n    popq %rsi\n    popq %rdx\n    popq %rcx\n"
        "    popq %rbx\n    popq %rax\n"
        "    popq %rbp\n"
        "    ret\n"
        ".size pimid_page_in_stub, .-pimid_page_in_stub\n");

/* the page of p touched: an atomic add of 0 to its first byte (a write that changes nothing, safe beside other
 * accesses to the page), or a load */
static void page_touch(void *p, int write)
{
    unsigned char *b = (unsigned char *)((uintptr_t)p & ~(uintptr_t)4095);

    if (write)
        (void)__atomic_fetch_add(b, 0, __ATOMIC_RELAXED);
    else
        (void)*(volatile unsigned char *)b;
}

int pimid_page_in(void *p, int write)
{
    pimid_t *d = t_cont;
    unsigned flags;
    int r;

    if (!pimid_on_pe())
        return -EINVAL;
    if (!t_cont_on || !d || (d->info.fault_mode & PIMID_FAULTS_REPLAY)) {
        page_touch(p, write);       /* the PE's own page fault: replayed (replay mode), else it ends the launch */
        return 0;
    }
    /* a continuation on a device that pins: back on the host, where the page fault brings the page in (PE-local
     * memory: from the PE's units), then on the PE again */
    flags = d->cflags;
    pimid_return();
    page_touch(p, write);
    r = pimid_continue(d, flags);
    if (r) {
        fprintf(stderr, "[libpimid] FATAL: the continuation on PE %u cannot go on after bringing in a page: %s\n",
                d->info.ctx_first, strerror(-r));
        exit(70);
    }
    return 0;
}

void pimid_close(pimid_t *d)
{
    if (!d)
        return;
    pimid_team_end(d);
    ctx_unregister(d);
    ioctl(d->fd, PIMID_IOC_DESTROY_CONTEXT);
    if (d->ring) {
        munmap((void *)d->db, 4096);
        munmap(d->ring, 4096);
    }
    close(d->fd);
    stk_unregister(d->stk_slot);
    while (d->nal)
        pimid_dealloc(d, d->al[0].p);
    munmap(d->mem, d->mem_len);
    if (d->cstk)
        munmap(d->cstk, d->cstk_len);
    /* the PE heap stays: blocks the program still holds are freed into it */
    free(d->pin);
    free(d->map);
    free(d->cmap);
    free(d->al);
    free(d->req);
    free(d);
}

const char *pimid_status_text(const struct pimid_status *st, char *buf, size_t len)
{
    static const char *const vec[32] = {
        "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range", "invalid opcode (a system "
        "call or an instruction a PE does not run)", "no math coprocessor", "double fault", "", "invalid TSS",
        "segment not present", "stack fault", "general protection", "page fault (an address the launch did not "
        "pin, or one no mapping allows)", "", "x87 error", "alignment check", "machine check", "SIMD error",
    };

    if (pimid_pe_syscall(st, buf, len))   /* a system call on a PE, heap growth named */
        return buf;
    switch (st->status) {
    case PIMID_ST_DONE:
        snprintf(buf, len, "done");
        break;
    case PIMID_ST_FAULT:
        snprintf(buf, len, "PE %u: exception %u (%s), error code 0x%x, address 0x%llx, instruction 0x%llx",
                 st->fault_pe, st->fault_vector,
                 st->fault_vector == 14 && (st->fault_error & PIMID_FAULT_ERR_RANGE) ?
                     "page fault: an address outside the memory the launch declared" :
                 st->fault_vector < 32 && vec[st->fault_vector] ? vec[st->fault_vector] : "interrupt instruction",
                 st->fault_error, (unsigned long long)st->fault_addr, (unsigned long long)st->fault_rip);
        break;
    case PIMID_ST_ABORTED:
        snprintf(buf, len, "aborted");
        break;
    case PIMID_ST_REFUSED:
        snprintf(buf, len, "refused by the device (reason %u)", st->reason);
        break;
    default:
        snprintf(buf, len, "no launch to wait for");
    }
    return buf;
}

int pimid_launch_ranges(pimid_t *d, void (*fn)(void *), void *arg, unsigned n,
                        const struct pimid_pin_range *r, size_t nr)
{
    size_t keep = d->npin, i;
    int e;

    for (i = 0; i < nr; i++) {
        e = add_range(&d->pin, &d->npin, &d->pincap, (uintptr_t)r[i].addr, r[i].len,
                      r[i].writable ? PIMID_RANGE_WRITE : 0);
        if (e) {
            d->npin = keep;
            return e;
        }
    }
    e = pimid_launch(d, fn, arg, n);   /* the driver has copied the ranges when it returns */
    d->npin = keep;
    return e;
}

void pimid_pe_stacks(pimid_t *d, uintptr_t *base, uintptr_t *stride)
{
    *base = (uintptr_t)d->mem + PE_BLOCK;
    *stride = PE_BLOCK;
}

static int pin_code_at(pimid_t *d, uintptr_t s)
{
    uintptr_t a = s & ~(uintptr_t)4095, b = (s + 63) & ~(uintptr_t)4095;   /* the pages of [s, s + 64) */

    return add_range(&d->pin, &d->npin, &d->pincap, a, b - a + 4096, 0);
}

int pimid_pin_code(pimid_t *d)
{
    int e = pin_code_at(d, (uintptr_t)pimid_pe_entry);

    return e ? e : pin_code_at(d, (uintptr_t)pimid_pe_exit);
}

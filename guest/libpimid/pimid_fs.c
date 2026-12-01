/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid_fs.c: PIMID's annotations in a full-system build (a program compiled
 * with -DPIMID_FULL_SYSTEM and linked with libpimid.a).
 *
 * The ROI markers of zsim_hooks.h (zsim_roi_begin / zsim_roi_end, and
 * PIMID_MPI_ROI_BEGIN / PIMID_MPI_ROI_END in an MPI kernel) and the API of
 * include/pimid/api.h (PIMID_BEGIN_PIM_REGION / PIMID_END_PIM_REGION,
 * pimid_malloc) open and close a PIM region. How the region reaches the PE
 * device depends on the program:
 *
 *  - An OpenMP program linked with the OpenMP wraps (pimid_fs_omp.c and
 *    pimid_omp.c; libpimid.a @libpimid.wrap): inside a region each OpenMP
 *    parallel construct is a launch on the PEs, and the region's other code
 *    runs on the host. On a PE omp_get_thread_num() and omp_get_num_threads()
 *    are its index and the PE count, an OpenMP barrier is a barrier of the
 *    launch's PEs, and the other constructs are in pimid_omp.c.
 *  - Any other program (a serial or an MPI kernel): the thread that opens the
 *    region continues on a PE (pimid_continue, libpimid.h), and the ROI
 *    begins on the PE; at the end the ROI ends on the PE and the thread
 *    returns to the host. Every rank of an MPI kernel (PIMID's MPI library:
 *    ranks are threads) continues on the PE of its rank's number; the ranks
 *    meet on their PEs, the ROI begins when the last of them arrives and ends
 *    when the last arrives at the end, as in SE mode. The thread waits by
 *    polling the device with PIMID_PE_WAIT=poll.
 *
 * In a guest without the device the region runs on the host.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <link.h>
#include <linux/futex.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "libpimid.h"
#include "pimid.h"
#include "pimid_omp.h"

#define ROI_BEGIN_OP 1025   /* zsim_hooks.h: ZSIM_MAGIC_OP_ROI_BEGIN */
#define ROI_END_OP   1026

static pimid_t *g_dev;
static int g_tried;
static int g_active;

/* the OpenMP wraps (pimid_fs_omp.c) are linked: OpenMP parallel constructs are the launches */
void __wrap_GOMP_parallel(void (*fn)(void *), void *data, unsigned num_threads, unsigned flags) __attribute__((weak));
void pimid_fs_omp_region(pimid_t *d) __attribute__((weak));   /* pimid_fs_omp.c */

static int fs_omp(void)
{
    return __wrap_GOMP_parallel != NULL;
}

static inline void fs_magic(uint64_t op)
{
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"(op) : "memory");
}

/* opens the device once; NULL without it */
pimid_t *pimid_fs_dev(void)
{
    if (!g_tried) {
        g_tried = 1;
        g_dev = pimid_open(0);
        if (g_dev) {
            struct pimid_info i;
            pimid_query(g_dev, &i);
            fprintf(stderr, "[libpimid] /dev/pimid0: a context with %u of %u PEs; device memory %s%d\n",
                    i.ctx_pes, i.num_pes, i.alloc_node >= 0 ? "node " : "none, ordinary memory: node ",
                    i.alloc_node >= 0 ? i.alloc_node : 0);
        } else {
            fprintf(stderr, "[libpimid] no PE device (/dev/pimid0: %s); PIM regions run on the host\n",
                    strerror(errno));
        }
    }
    return g_dev;
}

int pimid_fs_region_active(void)
{
    return g_active;
}

static void fs_region_begin(void)
{
    if (pimid_fs_dev()) {
        pimid_heap_prepare(g_dev);   /* before the region: its pages are touched now, not in the first launch */
        pimid_pin_local(g_dev);      /* and the PE-local memory pinned now, with the pages the program touched */
        pimid_pin_mapped(g_dev);
        if (pimid_fs_omp_region)     /* and the PEs' memory placed and the first launch's pins made now */
            pimid_fs_omp_region(g_dev);
        g_active = 1;
    }
}

/* ---- the continuation (serial and MPI kernels) ---- */

static __thread pimid_t *t_dev;           /* this thread's context: one PE */
static __thread int t_dev_tried;
static __thread int t_ranks;              /* the ranks that meet on their PEs (1: a serial kernel) */
static __thread int t_rank;               /* this thread's rank */
#define FS_MEET_MAX 1024
static unsigned g_meet_count;
static volatile unsigned *g_meet_flag[FS_MEET_MAX];   /* a waiting rank's flag, in its PE's memory (its stack) */
static unsigned g_cont_flags;

/* the context of the rank's PE (the PE of the rank's number, a rank's context: pimid_open_rank; a serial kernel: the
 * first free PE); NULL without the device. Any other failure ends the program: the other ranks would wait for this one
 * on their PEs. */
static pimid_t *rank_dev(int rank, int nranks)
{
    if (!t_dev_tried) {
        const char *w = getenv("PIMID_PE_WAIT");

        t_dev_tried = 1;
        if (w && !strcmp(w, "poll"))
            g_cont_flags = PIMID_CONT_POLL;
        t_dev = nranks > 1 ? pimid_open_rank((unsigned)rank) : pimid_open(1);
        if (!t_dev && errno != ENOENT && errno != ENODEV && errno != ENXIO) {
            fprintf(stderr, "[libpimid] FATAL: rank %d of %d: no context on PE %d: %s\n", rank, nranks,
                    nranks > 1 ? rank : 0, strerror(errno));
            exit(70);
        }
        if (!t_dev && rank == 0)
            fprintf(stderr, "[libpimid] no PE device (/dev/pimid0: %s); the region runs on the host\n",
                    strerror(errno));
        if (t_dev && rank == 0) {
            struct pimid_info i;

            pimid_query(t_dev, &i);
            fprintf(stderr, "[libpimid] /dev/pimid0: the region continues on the PEs (%d rank%s, rank r on PE r of %u)%s\n",
                    nranks, nranks > 1 ? "s" : "", i.num_pes, g_cont_flags ? "; the host polls" : "");
        }
    }
    return t_dev;
}

/* on the PEs: the ranks meet; the last to arrive executes the marker, then lets the others go. A waiting rank polls a
 * flag on its own stack, in its PE's own memory (the ranks' stacks are placed there), so its polling stays in its own
 * unit; the last arrival writes each waiting rank's flag once. */
static void fs_meet(unsigned n, uint64_t op)
{
    volatile unsigned flag = 0;
    const int r = t_rank;

    if (n > 1 && r >= 0 && r < FS_MEET_MAX)
        __atomic_store_n(&g_meet_flag[r], &flag, __ATOMIC_RELAXED);
    if (__atomic_add_fetch(&g_meet_count, 1, __ATOMIC_ACQ_REL) == n) {
        __atomic_store_n(&g_meet_count, 0, __ATOMIC_RELAXED);
        fs_magic(op);
        for (unsigned i = 0; i < n && i < FS_MEET_MAX; i++) {
            volatile unsigned *f = __atomic_exchange_n(&g_meet_flag[i], NULL, __ATOMIC_ACQ_REL);

            if (f && f != &flag)
                __atomic_store_n(f, 1u, __ATOMIC_RELEASE);
        }
    } else {
        while (!__atomic_load_n(&flag, __ATOMIC_ACQUIRE))
            __builtin_ia32_pause();
    }
}

/* A program of several ranks: its own data (every loaded segment, and the argument area at the top of the main stack)
 * are registered with the simulator once, before the ranks continue on their PEs. A rank's access to them is placed in
 * its PE's own memory, as each process of a multi-process program holds its own copy (workload.mpi_image_data per_rank,
 * as in SE mode). Without the simulator the operation does nothing. */
#define SYS_IMAGE_RANGE_OP 3096
extern void *__libc_stack_end;

static void fs_image_range(uint64_t lo, uint64_t hi)
{
    static volatile uint64_t r[2];

    r[0] = lo;
    r[1] = hi;
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"((uint64_t)SYS_IMAGE_RANGE_OP), "d"((void *)r) : "memory");
}

static int fs_image_object(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    (void)data;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];

        if (ph->p_type == PT_LOAD && ph->p_memsz)
            fs_image_range(info->dlpi_addr + ph->p_vaddr, info->dlpi_addr + ph->p_vaddr + ph->p_memsz);
    }
    return 0;
}

static void fs_image_register(void)
{
    static int done;
    char line[512];
    FILE *f;

    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL))
        return;
    dl_iterate_phdr(fs_image_object, NULL);
    f = fopen("/proc/self/maps", "r");   /* the argument area: from the stack's start-up end to the stack's top */
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        unsigned long lo, hi;

        if (strstr(line, "[stack]") && sscanf(line, "%lx-%lx", &lo, &hi) == 2) {
            const uint64_t sp = (uint64_t)(uintptr_t)__libc_stack_end;

            if (sp >= lo && sp < hi)
                fs_image_range(sp & ~63ull, hi);
            break;
        }
    }
    fclose(f);
}

/* the ranks meet on the host before any of them continues: every rank's context, PE heap and earlier allocations then
 * exist when each lists the mappings its continuation declares (the device confines a PE to them) */
static unsigned g_host_meet_count, g_host_meet_gen;

static void fs_host_meet(unsigned n)
{
    unsigned gen = __atomic_load_n(&g_host_meet_gen, __ATOMIC_ACQUIRE);

    if (__atomic_add_fetch(&g_host_meet_count, 1, __ATOMIC_ACQ_REL) == n) {
        __atomic_store_n(&g_host_meet_count, 0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_host_meet_gen, 1, __ATOMIC_RELEASE);
        syscall(SYS_futex, &g_host_meet_gen, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
        return;
    }
    while (__atomic_load_n(&g_host_meet_gen, __ATOMIC_ACQUIRE) == gen)
        syscall(SYS_futex, &g_host_meet_gen, FUTEX_WAIT_PRIVATE, gen, NULL, NULL, 0);
}

static int fs_cont_begin(int rank, int nranks)
{
    pimid_t *d;
    int r;

    if (nranks < 1 || rank < 0 || rank >= nranks)
        return 0;
    d = rank_dev(rank, nranks);
    if (!d)
        return 0;
    /* the memory the PE will use moved into its units before the region, as SE mode keeps a PE's data in its own
     * memory: a region on one PE (a serial kernel, one rank) takes the process's private memory along; a rank of
     * several, its own stack (its data are in its PE-local memory). Before the ranks meet: no rank's pins hold the
     * pages yet. */
    t_rank = rank;
    if (nranks > 1) {
        pimid_heap_prepare(d);
        (void)pimid_place_stack(d);
        fs_image_register();
        fs_host_meet((unsigned)nranks);
    } else {
        (void)pimid_place_private(d);
    }
    /* the PE-local memory pinned before the continuation, as the ranks touched it: a rank's context pins its own rank's
     * only (pimid_open_rank), a serial kernel's context every mapping; the continuation declares the rest without pins */
    pimid_pin_local(d);
    r = pimid_continue(d, g_cont_flags);
    if (r) {
        fprintf(stderr, "[libpimid] FATAL: rank %d: the continuation launch: %s\n", rank, strerror(-r));
        exit(70);
    }
    /* on the PE */
    t_ranks = nranks;
    fs_meet((unsigned)nranks, ROI_BEGIN_OP);
    return 1;
}

static int fs_cont_end(void)
{
    if (!t_dev || !t_ranks || pimid_pe_index() < 0)
        return 0;
    fs_meet((unsigned)t_ranks, ROI_END_OP);
    t_ranks = 0;
    pimid_return();
    return 1;
}

/* zsim_hooks.h, full-system build: before the ROI begin marker; 1 when the marker ran on a PE (a continuation) */
int pimid_fs_roi_begin(void)
{
    if (fs_omp()) {
        fs_region_begin();   /* the setup is not part of the region */
        return 0;
    }
    return fs_cont_begin(0, 1);
}

/* zsim_hooks.h, full-system build: before the ROI end marker; 1 when the marker ran on the PE and the thread is
 * back on the host */
int pimid_fs_roi_close(void)
{
    return fs_cont_end();
}

/* zsim_hooks.h, full-system build: after the ROI end marker */
void pimid_fs_roi_end(void)
{
    g_active = 0;
    pimid_team_end(g_dev);   /* resident: the team ends after the region */
}

/* pimid_omp.c: the device while a PIM region is open and the caller is not a PE */
pimid_t *pimid_fs_region_dev(void)
{
    return g_active && g_dev && pimid_pe_index() < 0 ? g_dev : NULL;
}

/* zsim_hooks.h, PIMID_MPI_ROI_BEGIN / PIMID_MPI_ROI_END: every rank */
int pimid_fs_rank_roi_begin(int rank, int nranks)
{
    return fs_cont_begin(rank, nranks);
}

int pimid_fs_rank_roi_end(int rank, int nranks)
{
    (void)rank;
    (void)nranks;
    return fs_cont_end();
}

/* ---- include/pimid/api.h ---- */

typedef struct pimid_context *pimid_context_t;

pimid_context_t pimid_init(void)
{
    return pimid_fs_dev() ? (pimid_context_t)1 : NULL;
}

void pimid_finalize(pimid_context_t ctx)
{
    (void)ctx;
}

int pimid_is_active(void)
{
    return pimid_fs_dev() != NULL;
}

void pimid_begin_pim_region(const char *name)
{
    (void)name;
    fs_region_begin();
}

void pimid_end_pim_region(void)
{
    g_active = 0;
    pimid_team_end(g_dev);
}

/* device memory: each PE's share (one slot per PE of the context) in that PE's own units, else on the device's
 * memory node, else ordinary memory */
static void *fs_device_alloc(size_t size)
{
    void *p;

    if (!pimid_fs_dev())
        return NULL;
    p = pimid_alloc_spread(g_dev, size);
    return p ? p : pimid_alloc(g_dev, size);
}

void *pimid_malloc(size_t size)
{
    void *p = fs_device_alloc(size);

    return p ? p : malloc(size);
}

void *pimid_aligned_alloc(size_t alignment, size_t size)
{
    void *p = alignment <= 4096 ? fs_device_alloc(size) : NULL;

    return p ? p : aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment);
}

void pimid_free(void *p)
{
    if (!p)
        return;
    if (!g_dev || pimid_dealloc(g_dev, p))
        free(p);
}

int pimid_get_num_pes(void)
{
    struct pimid_info i;

    if (!pimid_fs_dev() || pimid_query(g_dev, &i))
        return 0;
    return (int)i.ctx_pes;
}

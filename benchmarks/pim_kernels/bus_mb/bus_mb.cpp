/* bus_mb.cpp -- (1.14.21; --inflight 1.14.24) shared-bus microbenchmark for the DRAM's in-memory network.
 *
 * One worker thread per processing element but the first, which runs the main thread (placement: BANK, an ALU element:
 * every access is a blocking memory access, so A streaming threads keep A requests outstanding). The config gives the
 * elements an explicit mapping: worker k < N owns exactly one unit, the k-th target unit (U + S * k), and the N
 * target-owning workers put one page of lines in it by first touch before the ROI; the workers N .. N + A - 1 are the
 * streams, each owning a unit of another chip. In the ROI each
 * stream issues `ops` accesses to the target units in turn, a read or a write by the mix pattern, with `think`
 * register-only operations between accesses (the offered load: more think = a lighter load). Every stream access is remote.
 *
 *   --ustart U --ustep S --nt N   the target units U, U+S, ... (N of them, global unit ids), owned by elements 0 .. N-1
 *   --mix RW...       the operation pattern, cycled (at most 64): R read, W write ("R", "W", "RW", "RRWW")
 *   --active N        streaming elements (the outstanding requests)
 *   --ops N           accesses per active thread
 *   --think K         register-only operations between two accesses
 *   --lines L         distinct lines of the data page each target is accessed at (a power of two, 1..64)
 *   --seed S          seed of the line order
 *   --trace N         print the first N operations of thread 0 as BUSMB_TRACE lines (after the ROI)
 *   --inflight N      (1.14.24) lines each operation moves (a power of two, 1..lines; default 1). 1: one blocking load or
 *                     store, the worker below as in 1.14.21 (its code and this program's data addresses unchanged).
 *                     N > 1: the N consecutive lines of the target's data page from the operation's line rounded down to
 *                     a multiple of N, moved by the PE scratchpad's DMA engine (a read brings them in, a write flushes
 *                     them out); the engine issues them one per memory-interface issue gap, so a stream keeps up to N
 *                     lines in flight and waits for the last. It needs the engine (pim.pe.spm_bytes > 0,
 *                     pim.pe.spm_staging: dma, room for N lines) and stops with BUSMB_ERROR without it.
 *   --predelay N      (1.14.24) register-only operations the main thread runs after every element has placed its data
 *                     and before the ROI begins (default 0: none, as before). The ROI's work is unchanged; its start moves
 *                     against the simulator's phases and the memory's refresh: a start perturbation.
 * and the device organisation the harness appends: --placement --pes --total-units --pages-per-unit.
 *
 * Every stream's address/command trace is reproducible from the BUSMB_PARAMS and BUSMB_LAYOUT lines it prints. Operation i
 * of stream thread t is mix[i % len(mix)] on the target unit ustart + ustep * (i % nt), at line (state >> 33) & (lines - 1), where
 * state starts at seed * 2654435761 + t and steps once per operation as state = state * 6364136223846793005 +
 * 1442695040888963407 (the state is stepped before the line is taken). A line is the 64 B at byte 64 * line of the target's
 * data page, the page MARGIN of its owner's slot. The loop holds everything in registers: each operation is one memory
 * access, to the target. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include "zsim_hooks.h"
#include "pimid_devorg.h"
#include "pimid_spm.h"   /* (1.14.24) the DMA engine's operations only (no new library calls) */

#define MAXT 256
#define PAGE 4096u
#define MARGIN 8u   /* pages after the unit's first: a stray first touch by the element does not move the data page out of its unit */

static const char* argstr(int argc, char** argv, const char* flag, const char* def) {
    for (int i = 1; i < argc - 1; i++) if (strcmp(argv[i], flag) == 0) return argv[i + 1];
    return def;
}

struct Job {
    int tid;
    int active;
    uint64_t ops, think, seed;
    int lines;
    int inflight;   /* (1.14.24) lines per operation (in the padding: the other members keep their offsets) */
    uint64_t mixbits;
    int nmix;
    uint32_t ustart, ustep, nt;
    pimid_devorg_t dev;
    unsigned char* base;
    size_t slot;
};
/* (1.14.24) --inflight > 1: each stream's scratchpad area (the RAM its DMA engine moves a block into or out of, then the
 * engine's command block). Defined before the barriers, so the program's other data keeps the addresses of 1.14.21. */
#define SPMAREA 4096u
static unsigned char g_spm_area[MAXT][SPMAREA + 128];   /* no alignment attribute: the data section keeps its own */
static inline unsigned char* spm_area(int tid) { return (unsigned char*)(((uintptr_t)g_spm_area[tid] + 63) & ~(uintptr_t)63); }
static volatile int g_spm_err = 0;   /* 1: a stream found no DMA engine with room for its block; 2: a transfer was refused */
static pthread_barrier_t b1, b2, b3;
static Job g_job[MAXT];


static void* worker(void* p) {
    const Job* j = (const Job*)p;
    const int tid = j->tid, active = j->active, lines = j->lines, nmix = j->nmix;
    const uint64_t ops = j->ops, think = j->think, mixbits = j->mixbits;
    const uint32_t nt = j->nt;
    unsigned char* const base = j->base;
    const uint64_t slotb = (uint64_t)j->slot;
    unsigned char* slot = base + (size_t)tid * j->slot;
    if ((uint32_t)tid < nt) {   /* the target-owning element: its first-touched pages are in its one unit; the data page is page MARGIN */
        for (unsigned pg = 0; pg <= MARGIN; pg++) slot[(size_t)pg * PAGE] = 1;
        unsigned char* page = slot + (size_t)MARGIN * PAGE;
        for (int l = 0; l < 64; l++) page[l * 64] = (unsigned char)(tid + l);
    }
    pthread_barrier_wait(&b1);
    pthread_barrier_wait(&b2);   /* the main thread begins the ROI between b1 and b2 */
    if ((uint32_t)tid >= nt && tid < (int)nt + active) {
        uint64_t sink = 0, st = j->seed * 2654435761ull + (uint64_t)tid;
        uint32_t k = 0;
        int mi = 0;
        for (uint64_t i = 0; i < ops; i++) {
            st = st * 6364136223846793005ull + 1442695040888963407ull;
            const uint64_t a = (uint64_t)(uintptr_t)base + (uint64_t)k * slotb + (uint64_t)MARGIN * PAGE +
                               ((st >> 33) & (uint64_t)(lines - 1)) * 64u;
            if (++k == nt) k = 0;
            if ((mixbits >> mi) & 1ull) *(volatile uint64_t*)a = i;
            else sink += *(volatile uint64_t*)a;
            if (++mi == nmix) mi = 0;
            for (uint64_t q = 0; q < think; q++) sink += q;   /* register-only work: the offered load */
        }
        if (sink == 0x123456789abcdefull) printf("x");   /* keep sink live */
    }
    pthread_barrier_wait(&b3);
    return NULL;
}

/* (1.14.24) binds the stream's area as its scratchpad; false: no DMA engine with room for `need` bytes */
static bool spm_bind(int tid, uint64_t need) {
    pimid_spm_msg_t m = {0, 0, 0, 0, 0, 0};
    pimid__spm_op(ZSIM_MAGIC_OP_SPM_QUERY, &m);
    if (m.ret0 < need || m.ret1 != PIMID_SPM_DMA) return false;
    unsigned char* area = spm_area(tid);
    m.a = (uint64_t)(uintptr_t)area; m.b = m.ret0 < SPMAREA ? m.ret0 : SPMAREA; m.c = (uint64_t)(uintptr_t)(area + SPMAREA);
    m.ret0 = 0;
    pimid__spm_op(ZSIM_MAGIC_OP_SPM_BIND, &m);
    return m.ret0 == 1;
}
/* (1.14.24) one block transfer by the engine: dir 0 memory -> area, 1 area -> memory */
static inline bool spm_move(int tid, uint64_t dst, uint64_t src, uint64_t n, uint64_t dir) {
    pimid_spm_msg_t* m = (pimid_spm_msg_t*)(spm_area(tid) + SPMAREA);
    m->a = dst; m->b = src; m->c = n; m->d = dir; m->ret0 = 0;
    pimid__spm_op(ZSIM_MAGIC_OP_SPM_DMA, m);
    return m->ret0 == 1;
}

/* (1.14.24) --inflight N > 1: the worker above with each operation one N-line DMA block (the thread's start routine when
 * N > 1, so the blocking worker is the code of 1.14.21) */
static void* worker_blocks(void* p) {
    const Job* j = (const Job*)p;
    const int tid = j->tid, active = j->active, lines = j->lines, nmix = j->nmix, nin = j->inflight;
    const uint64_t ops = j->ops, think = j->think, mixbits = j->mixbits;
    const uint32_t nt = j->nt;
    unsigned char* const base = j->base;
    const uint64_t slotb = (uint64_t)j->slot;
    unsigned char* slot = base + (size_t)tid * j->slot;
    const bool stream = (uint32_t)tid >= nt && tid < (int)nt + active;
    if ((uint32_t)tid < nt) {
        for (unsigned pg = 0; pg <= MARGIN; pg++) slot[(size_t)pg * PAGE] = 1;
        unsigned char* page = slot + (size_t)MARGIN * PAGE;
        for (int l = 0; l < 64; l++) page[l * 64] = (unsigned char)(tid + l);
    }
    if (stream && !spm_bind(tid, (uint64_t)nin * 64u)) g_spm_err = 1;   /* before the ROI */
    pthread_barrier_wait(&b1);
    pthread_barrier_wait(&b2);   /* the main thread begins the ROI between b1 and b2 */
    if (stream && !g_spm_err) {
        uint64_t sink = 0, st = j->seed * 2654435761ull + (uint64_t)tid;
        uint32_t k = 0;
        int mi = 0;
        const uint64_t blk = (uint64_t)nin * 64u, lmask = (uint64_t)(lines - 1) & ~(uint64_t)(nin - 1);
        volatile uint64_t* const area = (volatile uint64_t*)spm_area(tid);
        const uint64_t ar = (uint64_t)(uintptr_t)spm_area(tid);
        for (uint64_t i = 0; i < ops; i++) {
            st = st * 6364136223846793005ull + 1442695040888963407ull;
            const uint64_t a = (uint64_t)(uintptr_t)base + (uint64_t)k * slotb + (uint64_t)MARGIN * PAGE + ((st >> 33) & lmask) * 64u;
            if (++k == nt) k = 0;
            bool ok;
            if ((mixbits >> mi) & 1ull) { area[0] = i; ok = spm_move(tid, a, ar, blk, 1); }
            else { ok = spm_move(tid, ar, a, blk, 0); sink += area[0]; }
            if (!ok) { g_spm_err = 2; break; }
            if (++mi == nmix) mi = 0;
            for (uint64_t q = 0; q < think; q++) sink += q;   /* register-only work: the offered load */
        }
        if (sink == 0x123456789abcdefull) printf("x");   /* keep sink live */
    }
    pthread_barrier_wait(&b3);
    return NULL;
}

int main(int argc, char** argv) {
    const uint32_t ustart = (uint32_t)strtoul(argstr(argc, argv, "--ustart", "0"), NULL, 10);
    const uint32_t ustep = (uint32_t)strtoul(argstr(argc, argv, "--ustep", "1"), NULL, 10);
    uint32_t nt = (uint32_t)strtoul(argstr(argc, argv, "--nt", "1"), NULL, 10);
    if (nt < 1) nt = 1;
    const std::string mix = argstr(argc, argv, "--mix", "R");
    const uint64_t ops = strtoull(argstr(argc, argv, "--ops", "2000"), NULL, 10);
    const uint64_t think = strtoull(argstr(argc, argv, "--think", "0"), NULL, 10);
    int lines = atoi(argstr(argc, argv, "--lines", "16"));
    if (lines < 1) lines = 1;
    if (lines > 64) lines = 64;
    while (lines & (lines - 1)) lines &= lines - 1;   /* a power of two: the line is taken by a mask, not a division */
    const uint64_t seed = strtoull(argstr(argc, argv, "--seed", "1"), NULL, 10);
    const int tracen = atoi(argstr(argc, argv, "--trace", "0"));
    const int inflight = atoi(argstr(argc, argv, "--inflight", "1"));   /* (1.14.24) */
    const uint64_t predelay = strtoull(argstr(argc, argv, "--predelay", "0"), NULL, 10);   /* (1.14.24) */
    if (inflight < 1 || inflight > lines || (inflight & (inflight - 1)) || (unsigned)inflight * 64u > SPMAREA) {
        printf("BUSMB_ERROR bad --inflight %d (a power of two, 1..lines = %d)\n", inflight, lines); return 1;
    }
    pimid_devorg_t dev = pimid_devorg_from_args(argc, argv);
    int T = dev.num_pes - 1;   /* the main thread has the first element */
    if (T > MAXT) T = MAXT;
    int active = atoi(argstr(argc, argv, "--active", "1"));
    if (active > T - (int)nt) active = T - (int)nt;
    if (active < 1) { printf("BUSMB_ERROR no stream element: %d elements, %u targets\n", T, nt); return 1; }
    int nmix = (int)mix.size();
    if (nmix < 1 || nmix > 64) { printf("BUSMB_ERROR bad --mix\n"); return 1; }
    uint64_t mixbits = 0;
    for (int i = 0; i < nmix; i++) if (mix[i] == 'W') mixbits |= (1ull << i);
    size_t slot = 0;
    unsigned char* base = (unsigned char*)pimid_devorg_alloc(&dev, &slot);
    if (!base) { printf("BUSMB_ERROR device buffer not mapped\n"); return 1; }
    pthread_barrier_init(&b1, NULL, T + 1);
    pthread_barrier_init(&b2, NULL, T + 1);
    pthread_barrier_init(&b3, NULL, T + 1);
    pthread_t th[MAXT];
    for (int t = 0; t < T; t++) {
        Job& j = g_job[t];
        j.tid = t; j.active = active; j.ops = ops; j.think = think; j.seed = seed; j.lines = lines; j.inflight = inflight;
        j.mixbits = mixbits; j.nmix = nmix; j.ustart = ustart; j.ustep = ustep; j.nt = nt; j.dev = dev; j.base = base; j.slot = slot;
        if (pthread_create(&th[t], NULL, inflight > 1 ? worker_blocks : worker, &g_job[t]) != 0) { printf("BUSMB_ERROR thread %d\n", t); return 1; }
    }
    pthread_barrier_wait(&b1);   /* every element has placed its data */
    uint64_t pd = 0;
    for (uint64_t q = 0; q < predelay; q++) { pd += q; __asm__ volatile("" : "+r"(pd)); }   /* (1.14.24) register-only (not folded): the ROI starts later */
    if (pd == 0x123456789abcdefull) printf("x");   /* keep pd live */
    zsim_roi_begin();
    pthread_barrier_wait(&b2);
    pthread_barrier_wait(&b3);   /* the streams are done */
    zsim_roi_end();
    for (int t = 0; t < T; t++) pthread_join(th[t], NULL);
    if (g_spm_err) {
        printf("BUSMB_ERROR --inflight %d: %s\n", inflight, g_spm_err == 1 ? "no scratchpad DMA engine with room for the block"
                                                                        : "the DMA engine refused a transfer");
        return 1;
    }
    printf("BUSMB_PARAMS ustart=%u ustep=%u nt=%u mix=%s ops=%llu active=%d think=%llu lines=%d seed=%llu threads=%d\n", ustart, ustep, nt,
           mix.c_str(), (unsigned long long)ops, active, (unsigned long long)think, lines, (unsigned long long)seed, T);
    if (predelay > 0) printf("BUSMB_PREDELAY ops=%llu\n", (unsigned long long)predelay);   /* (1.14.24) */
    if (inflight > 1)   /* (1.14.24) a default run prints the lines of 1.14.21 only */
        printf("BUSMB_INFLIGHT lines_per_op=%d lines_total=%llu\n", inflight,
               (unsigned long long)ops * (unsigned long long)active * (unsigned long long)inflight);
    printf("BUSMB_LAYOUT elements=%d target_owners=0..%u data_page=%u page=%u total_units=%llu placement=%s\n",
           T, nt - 1, MARGIN, PAGE, (unsigned long long)dev.total_units, pimid_devorg_level_name(dev.level));
    {   /* the first operations of thread 0, rebuilt from the parameters */
        uint64_t st = seed * 2654435761ull;
        for (int i = 0; i < tracen; i++) {
            st = st * 6364136223846793005ull + 1442695040888963407ull;
            printf("BUSMB_TRACE tid=0 i=%d op=%c unit=%u line=%u\n", i, mix[(size_t)i % mix.size()], ustart + ustep * ((uint32_t)i % nt),
                   (unsigned)((st >> 33) & ((uint64_t)(lines - 1) & ~(uint64_t)(inflight - 1))));   /* a block's first line */
        }
    }
    printf("BUSMB_DONE ops_total=%llu\n", (unsigned long long)ops * (unsigned long long)active);
    return 0;
}

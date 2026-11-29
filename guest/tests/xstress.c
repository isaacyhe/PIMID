/* xstress -- provokes the work QEMU must do with every guest CPU out of guest code, inside the region of interest.
 *
 * Usage: xstress [THREADS [ITERS]]   (defaults: one thread per online CPU, 20000)
 * Every thread, pinned to its CPU, adds to one counter with a LOCK XADD at a misaligned address: QEMU cannot do a
 * misaligned atomic in parallel, so each one runs alone (every other CPU out of guest code). Combined with a small
 * translation cache (the runner's --tb-size), the threads' code is also flushed again and again. The total is checked.
 * Prints BENCH_CHECKSUM (THREADS x ITERS).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
/* PIMID's region-of-interest markers (as zsim_hooks.h: magic ops 1025 / 1026; the string tells the launcher the
 * program has its own region) */
static const char roi_marker[] __attribute__((used)) = "[HOOKS] ROI begin";
static inline void magic_op(unsigned long op) { __asm__ __volatile__("xchg %%rcx, %%rcx" : : "c"(op) : "memory"); }
static inline void zsim_roi_begin(void) { magic_op(1025); }
static inline void zsim_roi_end(void) { magic_op(1026); }

static unsigned char buf[256] __attribute__((aligned(64)));
static volatile uint32_t* ctr = (volatile uint32_t*)(buf + 62);   // misaligned, across a cache line
static long iters;
static int ncpu;

static void* worker(void* arg) {
    const long id = (long)arg;
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET((int)(id % ncpu), &s);
    sched_setaffinity(0, sizeof s, &s);
    for (long i = 0; i < iters; i++) {
        uint32_t one = 1;
        __asm__ __volatile__("lock xaddl %0, %1" : "+r"(one), "+m"(*ctr) : : "memory");
    }
    return NULL;
}

/* the positional arguments: the launcher may add its own options (--name value) after them */
static int positional(int argc, char** argv, char** out, int max) {
    int k = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == '-') { i++; continue; }
        if (k < max) out[k++] = argv[i];
    }
    return k;
}

int main(int argc, char** argv) {
    char* pa[4];
    argc = positional(argc, argv, pa, 4) + 1;
    char* av[5] = {argv[0], pa[0], pa[1], pa[2], pa[3]};
    argv = av;
    ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    const int t = argc > 1 ? atoi(argv[1]) : ncpu;
    iters = argc > 2 ? atol(argv[2]) : 20000;
    pthread_t th[256];
    zsim_roi_begin();
    for (long i = 0; i < t && i < 256; i++) pthread_create(&th[i], NULL, worker, (void*)i);
    for (long i = 0; i < t && i < 256; i++) pthread_join(th[i], NULL);
    zsim_roi_end();
    const uint64_t want = (uint64_t)t * (uint64_t)iters;
    printf("xstress: %d threads x %ld misaligned atomic adds: %u (%s)\n", t, iters, *ctr, *ctr == want ? "right" : "WRONG");
    printf("BENCH_CHECKSUM %u\n", *ctr);
    return *ctr == want ? 0 : 1;
}

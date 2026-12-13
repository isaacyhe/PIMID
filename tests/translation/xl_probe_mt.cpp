/* xl_probe_mt.cpp -- the page-touching probe of xl_probe.cpp, one region per thread (1.14.21).
 * --nt worker threads each allocate their own region of --pages 4 KiB pages (page aligned) and, with --init 1, write
 * it, before the ROI, so the pages are first touched by, and placed with, the PE that runs the thread. The main thread
 * only opens and closes the ROI. In the ROI every worker reads one 8-byte word of each of its pages, --passes times, in
 * page order: the page sequence of every PE is known exactly.
 *   --init 1   (default) every page is written before the ROI
 *   --init 0   the pages are first touched in the ROI
 * Prints BENCH_BASE of worker 0's region. Standalone, no shared headers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include "zsim_hooks.h"

#define MAXT 64

static long parse_long_arg(int argc, char** argv, const char* flag, long def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atol(argv[i + 1]);
    return def;
}

static long g_pages, g_passes, g_init;
static pthread_barrier_t b1, b2, b3;
static volatile uint64_t* g_base[MAXT];
static uint64_t g_sum[MAXT];

static void* worker(void* arg) {
    const long t = (long)(intptr_t)arg;
    volatile uint64_t* b = (volatile uint64_t*)aligned_alloc(4096, (size_t)g_pages * 4096);
    if (b && g_init)
        for (long p = 0; p < g_pages; p++) b[(size_t)p * 512] = (uint64_t)p;
    g_base[t] = b;
    pthread_barrier_wait(&b1);   /* every thread has placed its data */
    pthread_barrier_wait(&b2);   /* the main thread begins the ROI between b1 and b2 */
    uint64_t sum = 0;
    for (long r = 0; r < g_passes; r++)
        for (long p = 0; p < g_pages; p++) sum += b[(size_t)p * 512];
    g_sum[t] = sum;
    pthread_barrier_wait(&b3);
    return nullptr;
}

int main(int argc, char* argv[]) {
    g_pages = parse_long_arg(argc, argv, "--pages", 128);
    g_passes = parse_long_arg(argc, argv, "--passes", 4);
    g_init = parse_long_arg(argc, argv, "--init", 1);
    const long T = parse_long_arg(argc, argv, "--nt", 8);
    if (g_pages < 1 || g_passes < 1 || T < 1 || T > MAXT) { fprintf(stderr, "bad arguments\n"); return 1; }
    pthread_barrier_init(&b1, NULL, (unsigned)T + 1);
    pthread_barrier_init(&b2, NULL, (unsigned)T + 1);
    pthread_barrier_init(&b3, NULL, (unsigned)T + 1);
    pthread_t th[MAXT];
    for (long t = 0; t < T; t++)
        if (pthread_create(&th[t], NULL, worker, (void*)(intptr_t)t) != 0) { printf("XLPROBE_ERROR thread %ld\n", t); return 1; }
    pthread_barrier_wait(&b1);
    zsim_roi_begin();
    pthread_barrier_wait(&b2);
    pthread_barrier_wait(&b3);   /* the workers are done */
    zsim_roi_end();
    for (long t = 0; t < T; t++) pthread_join(th[t], NULL);

    uint64_t sum = 0;
    for (long t = 0; t < T; t++) sum += g_sum[t];
    printf("xl_probe_mt: threads %ld pages %ld passes %ld init %ld\n", T, g_pages, g_passes, g_init);
    printf("BENCH_BASE: %p\n", (void*)g_base[0]);
    printf("BENCH_CHECKSUM: %f\n", (double)(sum & 0xFFFFFFFFull));
    printf("BENCH_DONE\n");
    return 0;
}

/* xl_probe.cpp -- a page-touching probe for the PE-side address translation tests (1.14.21).
 * A region of --pages 4 KiB pages, page aligned, is touched one 8-byte word per page, --passes times, in the region of
 * interest: the page sequence is known exactly, so the TLB's hits and misses, the walk caches' hits and the page-table
 * traffic can be worked out by hand.
 *   --init 1   (default) every page is written before the ROI (the pages are present, accessed and dirty)
 *   --init 0   the pages are first touched in the ROI (accessed/dirty bit writes, and faults with faults: replay)
 *   --mode load | store | both     both = a load, then a store, of the same word
 *   --stride S                     touch every S-th page of a region S times as large (default 1)
 * Prints the region's base address: BENCH_BASE. Standalone, no shared headers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "zsim_hooks.h"

static long parse_long_arg(int argc, char** argv, const char* flag, long def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atol(argv[i + 1]);
    return def;
}
static const char* parse_str_arg(int argc, char** argv, const char* flag, const char* def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return argv[i + 1];
    return def;
}

int main(int argc, char* argv[]) {
    const long K = parse_long_arg(argc, argv, "--pages", 64);
    const long R = parse_long_arg(argc, argv, "--passes", 4);
    const long S = parse_long_arg(argc, argv, "--stride", 1);
    const long init = parse_long_arg(argc, argv, "--init", 1);
    const char* mode = parse_str_arg(argc, argv, "--mode", "load");
    const bool doLoad = strcmp(mode, "load") == 0 || strcmp(mode, "both") == 0;
    const bool doStore = strcmp(mode, "store") == 0 || strcmp(mode, "both") == 0;
    if (K < 1 || R < 1 || S < 1 || (!doLoad && !doStore)) { fprintf(stderr, "bad arguments\n"); return 1; }

    const size_t bytes = (size_t)K * (size_t)S * 4096;
    volatile uint64_t* base = (volatile uint64_t*)aligned_alloc(4096, bytes);
    if (!base) { fprintf(stderr, "alloc failed\n"); return 1; }
    if (init)
        for (long p = 0; p < K; p++) base[(size_t)p * (size_t)S * 512] = (uint64_t)p;

    uint64_t sum = 0;
    zsim_roi_begin();
    for (long r = 0; r < R; r++)
        for (long p = 0; p < K; p++) {
            volatile uint64_t* w = base + (size_t)p * (size_t)S * 512;
            if (doLoad) sum += *w;
            if (doStore) *w = (uint64_t)r;
        }
    zsim_roi_end();

    printf("xl_probe: pages %ld stride %ld passes %ld mode %s init %ld\n", K, S, R, mode, init);
    printf("BENCH_BASE: %p\n", (void*)base);
    printf("BENCH_CHECKSUM: %f\n", (double)(sum & 0xFFFFFFFFull));
    printf("BENCH_DONE\n");
    return 0;
}

/* histogram_target.c -- integer histogram, OpenMP target offload version.
 *
 * The kernel is one `target teams distribute parallel for` region whose threads add to the shared bins with
 * atomic updates. In OS mode (os: linux) with a PE device it runs on the PEs through the OpenMP offload runtime
 * (libomptarget's pimid plugin and /dev/pimid0); without a device it runs on the host. Build with the OpenMP
 * target toolchain (guest/omptarget/build_llvm.sh):
 *   clang++ -x c++ -std=c++11 -O2 -fopenmp -fopenmp-targets=x86_64-pc-linux-gnu \
 *       -I external/zsim/misc/hooks histogram_target.c -o histogram_target
 *   (C++, as PIMID's other kernels: zsim_hooks.h is C++.)
 *
 * Before the ROI the program starts the device and runs the kernel once (into a scratch histogram); the ROI is
 * the second run. The data and the checksum are those of histogram.c. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <omp.h>
#include "zsim_hooks.h"

#define DEFAULT_SIZE 16384
#define DEFAULT_BINS 256

static int parse_int_arg(int argc, char** argv, const char* flag, int def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atoi(argv[i + 1]);
    return def;
}

static uint32_t bench_rand(uint32_t* s) {
    *s = *s * 1103515245 + 12345;
    return (*s >> 16) & 0x7FFF;
}

static void histogram(const int* data, int* hist, int n, int nbins) {
    #pragma omp target teams distribute parallel for map(to: data[0:n]) map(tofrom: hist[0:nbins])
    for (int i = 0; i < n; i++) {
        #pragma omp atomic update
        hist[data[i]]++;
    }
}

int main(int argc, char* argv[]) {
    int N = parse_int_arg(argc, argv, "--size", DEFAULT_SIZE);
    int nbins = parse_int_arg(argc, argv, "--bins", DEFAULT_BINS);
    uint32_t seed = 42;
    int* data = (int*)malloc((size_t)N * sizeof(int));
    int* hist = (int*)calloc((size_t)nbins, sizeof(int));
    int* scratch = (int*)calloc((size_t)nbins, sizeof(int));
    if (!data || !hist || !scratch) { fprintf(stderr, "malloc failed\n"); return 1; }
    for (int i = 0; i < N; i++)
        data[i] = bench_rand(&seed) % nbins;

    histogram(data, scratch, N, nbins);   /* setup: the first launch */
    zsim_roi_begin();
    histogram(data, hist, N, nbins);
    zsim_roi_end();

    long checksum = 0, weighted = 0, ref = 0;
    for (int i = 0; i < nbins; i++) {
        checksum += hist[i];
        weighted += (long)i * hist[i];
    }
    for (int i = 0; i < N; i++) ref += data[i];
    printf("TARGET_BINS: %s\n", weighted == ref && memcmp(hist, scratch, (size_t)nbins * sizeof(int)) == 0 ? "ok"
                                                                                                         : "MISMATCH");
    printf("BENCH_CHECKSUM: %ld\n", checksum);
    printf("BENCH_DONE\n");
    free(data); free(hist); free(scratch);
    return 0;
}

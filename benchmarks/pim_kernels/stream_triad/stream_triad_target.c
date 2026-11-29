/* stream_triad_target.c -- STREAM Triad a[i] = b[i] + scalar * c[i], OpenMP target offload version.
 *
 * The kernel is one `target teams distribute parallel for` region. In OS mode (os: linux) with a PE device it
 * runs on the PEs through the OpenMP offload runtime (libomptarget's pimid plugin and /dev/pimid0); without a
 * device it runs on the host. Build with the OpenMP target toolchain (guest/omptarget/build_llvm.sh):
 *   clang++ -x c++ -std=c++11 -O2 -fopenmp -fopenmp-targets=x86_64-pc-linux-gnu \
 *       -I external/zsim/misc/hooks stream_triad_target.c -o stream_triad_target
 *   (C++, as PIMID's other kernels: zsim_hooks.h is C++.)
 *
 * Before the ROI the program starts the device and runs the kernel once (the device's start, loading the target
 * image and the first launch are setup); the ROI is the second run. The values are those of stream_triad_omp. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <omp.h>
#include "zsim_hooks.h"

#define DEFAULT_SIZE 8192

static int parse_int_arg(int argc, char** argv, const char* flag, int def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atoi(argv[i + 1]);
    return def;
}

static void triad(float* a, const float* b, const float* c, float scalar, int n) {
    #pragma omp target teams distribute parallel for map(to: b[0:n], c[0:n]) map(from: a[0:n])
    for (int i = 0; i < n; i++)
        a[i] = b[i] + scalar * c[i];
}

int main(int argc, char* argv[]) {
    int N = parse_int_arg(argc, argv, "--size", DEFAULT_SIZE);
    float scalar = 3.0f;
    float* a = (float*)malloc((size_t)N * sizeof(float));
    float* b = (float*)malloc((size_t)N * sizeof(float));
    float* c = (float*)malloc((size_t)N * sizeof(float));
    if (!a || !b || !c) { fprintf(stderr, "malloc failed\n"); return 1; }
    for (int i = 0; i < N; i++) {
        a[i] = 0.0f;
        b[i] = 1.0f;
        c[i] = 2.0f;
    }

    /* where the target regions run, and how teams and threads are placed */
    int nteams = 0, nthreads = 0, initial = 1;
    #pragma omp target teams map(from: nteams, nthreads, initial)
    {
        if (omp_get_team_num() == 0) {
            nteams = omp_get_num_teams();
            initial = omp_is_initial_device();
            #pragma omp parallel
            {
                if (omp_get_thread_num() == 0) nthreads = omp_get_num_threads();
            }
        }
    }
    printf("TARGET_DEVICE: %s, %d device(s), %d teams of %d threads\n", initial ? "host" : "PE device",
           omp_get_num_devices(), nteams, nthreads);

    triad(a, b, c, scalar, N);   /* setup: the first launch */
    zsim_roi_begin();
    triad(a, b, c, scalar, N);
    zsim_roi_end();

    double checksum = 0.0;
    for (int i = 0; i < N; i++) checksum += a[i];
    /* the same sum on the device (a reduction over teams and threads) */
    double dsum = 0.0;
    #pragma omp target teams distribute parallel for reduction(+: dsum) map(to: a[0:N])
    for (int i = 0; i < N; i++)
        dsum += a[i];
    printf("TARGET_REDUCTION: %s\n", dsum == checksum ? "ok" : "MISMATCH");
    printf("BENCH_CHECKSUM: %f\n", checksum);
    printf("BENCH_DONE\n");
    free(a); free(b); free(c);
    return 0;
}

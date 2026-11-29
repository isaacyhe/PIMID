/* gemv_target.c -- General Matrix-Vector Multiply y = A * x, OpenMP target offload version.
 *
 * The kernel is one `target teams distribute parallel for` region over the rows of A. In OS mode (os: linux)
 * with a PE device it runs on the PEs through the OpenMP offload runtime (libomptarget's pimid plugin and
 * /dev/pimid0); without a device it runs on the host. Build with the OpenMP target toolchain
 * (guest/omptarget/build_llvm.sh):
 *   clang++ -x c++ -std=c++11 -O2 -fopenmp -fopenmp-targets=x86_64-pc-linux-gnu \
 *       -I external/zsim/misc/hooks gemv_target.c -o gemv_target
 *   (C++, as PIMID's other kernels: zsim_hooks.h is C++.)
 *
 * Before the ROI the program starts the device and runs the kernel once; the ROI is the second run. A, x and the
 * checksum are those of gemv.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <omp.h>
#include "zsim_hooks.h"

#define DEFAULT_SIZE 256

static int parse_int_arg(int argc, char** argv, const char* flag, int def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atoi(argv[i + 1]);
    return def;
}

static void gemv(const float* A, const float* x, float* y, int n) {
    #pragma omp target teams distribute parallel for map(to: A[0:(size_t)n * n], x[0:n]) map(from: y[0:n])
    for (int i = 0; i < n; i++) {
        float sum = 0.0f;
        for (int j = 0; j < n; j++)
            sum += A[(size_t)i * n + j] * x[j];
        y[i] = sum;
    }
}

int main(int argc, char* argv[]) {
    int N = parse_int_arg(argc, argv, "--size", DEFAULT_SIZE);
    float* A = (float*)malloc((size_t)N * N * sizeof(float));
    float* x = (float*)malloc((size_t)N * sizeof(float));
    float* y = (float*)calloc((size_t)N, sizeof(float));
    if (!A || !x || !y) { fprintf(stderr, "malloc failed\n"); return 1; }
    for (int i = 0; i < N; i++) {
        x[i] = 1.0f;
        for (int j = 0; j < N; j++)
            A[(size_t)i * N + j] = (float)((i + j) % 7);
    }

    int nteams = 0, initial = 1;
    #pragma omp target teams map(from: nteams, initial)
    {
        if (omp_get_team_num() == 0) {
            nteams = omp_get_num_teams();
            initial = omp_is_initial_device();
        }
    }
    printf("TARGET_DEVICE: %s, %d device(s), %d teams\n", initial ? "host" : "PE device", omp_get_num_devices(),
           nteams);

    gemv(A, x, y, N);   /* setup: the first launch */
    zsim_roi_begin();
    gemv(A, x, y, N);
    zsim_roi_end();

    double checksum = 0.0;
    for (int i = 0; i < N; i++) checksum += y[i];
    printf("BENCH_CHECKSUM: %f\n", checksum);
    printf("BENCH_DONE\n");
    free(A); free(x); free(y);
    return 0;
}

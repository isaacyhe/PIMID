/* vector_add_i32_omp.c -- c[i] = a[i] + b[i], the scalar integer twin of
 * vector_add_i32_pum_omp (1.14.21): the same per-thread slices and sizes, the
 * same data and checksum, an ordinary element loop in place of the PuM call.
 * It is the unmodified kernel the PuM inference detector (pim.pe.pum.infer)
 * is checked against. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <omp.h>
#include "zsim_hooks.h"

#ifndef PUM_MAX_THREADS
#define PUM_MAX_THREADS 128
#endif

static int parse_int_arg(int argc, char** argv, const char* flag, int def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atoi(argv[i + 1]);
    return def;
}

static double g_sum[PUM_MAX_THREADS];
static long g_bad[PUM_MAX_THREADS];
static int* g_a[PUM_MAX_THREADS];
static int* g_b[PUM_MAX_THREADS];
static int* g_c[PUM_MAX_THREADS];

int main(int argc, char* argv[]) {
    int N = parse_int_arg(argc, argv, "--size", 8192);      /* elements per PE */
    int T = parse_int_arg(argc, argv, "--threads", 0);
    if (T <= 0) T = omp_get_max_threads();
    if (T > PUM_MAX_THREADS) T = PUM_MAX_THREADS;
    const long M = (long)N * T;
    const size_t bytes = (size_t)N * sizeof(int);
    omp_set_num_threads(T);

#pragma omp parallel num_threads(T)
    {
        const int t = omp_get_thread_num();
        g_a[t] = (int*)malloc(bytes);
        g_b[t] = (int*)malloc(bytes);
        g_c[t] = (int*)malloc(bytes);
        if (g_a[t] && g_b[t] && g_c[t]) {
            const long base = (long)t * N;
            for (int i = 0; i < N; i++) {
                g_a[t][i] = (int)(base + i);
                g_b[t][i] = (int)(M - (base + i));
            }
            g_bad[t] = 0;
        } else {
            g_bad[t] = N;
        }
        g_sum[t] = 0.0;
    }

    zsim_roi_begin();
#pragma omp parallel num_threads(T)
    {
        const int t = omp_get_thread_num();
        if (g_a[t] && g_b[t] && g_c[t]) {
            int* c = g_c[t];
            const int* a = g_a[t];
            const int* b = g_b[t];
            for (int i = 0; i < N; i++) c[i] = a[i] + b[i];
        }
    }
    zsim_roi_end();

#pragma omp parallel num_threads(T)
    {
        const int t = omp_get_thread_num();
        if (g_a[t] && g_b[t] && g_c[t]) {
            long bad = 0;
            double s = 0.0;
            for (int i = 0; i < N; i++) {
                if (g_c[t][i] != g_a[t][i] + g_b[t][i]) bad++;
                s += g_c[t][i];
            }
            g_bad[t] = bad; g_sum[t] = s;
            free(g_a[t]); free(g_b[t]); free(g_c[t]);
        }
    }

    long bad = 0;
    double checksum = 0.0;
    for (int t = 0; t < T; t++) { bad += g_bad[t]; checksum += g_sum[t]; }
    printf("PUM_THREADS: %d\n", T);
    printf("BENCH_CHECKSUM: %.0f\n", checksum);
    printf("BENCH_BAD: %ld\n", bad);
    printf("BENCH_DONE\n");
    return bad ? 1 : 0;
}

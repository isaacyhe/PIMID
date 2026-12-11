/* vector_add_i32_pum_omp.c -- c[i] = a[i] + b[i] through the PuM API, one
 * PuM operation per OpenMP thread on that PE's own bank (1.14.19).
 *
 * Every thread allocates its slice with pimid_pum_alloc (first touch on the
 * PE it runs on), fills it, and calls the API once inside the ROI.  The
 * checksum is the scalar kernel's at the same total size: with
 * a[g] = g and b[g] = M - g, every c[g] is M, so sum = M*M for
 * M = size * threads. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <omp.h>
#include "zsim_hooks.h"
#include "pimid_pum.h"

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
static int g_rc[PUM_MAX_THREADS];
static int* g_a[PUM_MAX_THREADS];
static int* g_b[PUM_MAX_THREADS];
static int* g_c[PUM_MAX_THREADS];
static void* g_ptrs[PUM_MAX_THREADS][3];
static struct PimidPumGroup g_grp[PUM_MAX_THREADS];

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
        const size_t sizes[3] = {bytes, bytes, bytes};
        if (pimid_pum_alloc_group(3, sizes, g_ptrs[t], &g_grp[t]) != 0) {
            g_a[t] = g_b[t] = g_c[t] = NULL;
            g_bad[t] = N; g_rc[t] = -1; g_sum[t] = 0.0;
        } else {
            g_a[t] = (int*)g_ptrs[t][0];
            g_b[t] = (int*)g_ptrs[t][1];
            g_c[t] = (int*)g_ptrs[t][2];
            const long base = (long)t * N;
            for (int i = 0; i < N; i++) {
                g_a[t][i] = (int)(base + i);
                g_b[t][i] = (int)(M - (base + i));
            }
            g_bad[t] = 0; g_rc[t] = 0; g_sum[t] = 0.0;
        }
    }

    zsim_roi_begin();
#pragma omp parallel num_threads(T)
    {
        const int t = omp_get_thread_num();
        if (g_a[t] && g_b[t] && g_c[t]) {
            g_rc[t] = pimid_pum_op(PIMID_PUM_ADD, g_c[t], g_a[t], g_b[t], bytes, 32);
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
            pimid_pum_free_group(g_ptrs[t], &g_grp[t]);
        }
    }

    long bad = 0;
    int rc = 0;
    double checksum = 0.0;
    for (int t = 0; t < T; t++) { bad += g_bad[t]; checksum += g_sum[t]; if (g_rc[t]) rc = g_rc[t]; }
    printf("PUM_THREADS: %d\n", T);
    printf("PUM_RC: %d\n", rc);
    printf("BENCH_CHECKSUM: %.0f\n", checksum);
    printf("BENCH_BAD: %ld\n", bad);
    printf("BENCH_DONE\n");
    return bad || rc ? 1 : 0;
}

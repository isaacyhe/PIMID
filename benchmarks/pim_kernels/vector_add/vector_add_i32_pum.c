/* vector_add_i32_pum.c -- c[i] = a[i] + b[i] through the PuM API (1.14.19).
 * Integer variant: SIMDRAM's arithmetic micro-programs are integer/fixed
 * point.  The checksum is the scalar kernel's: sum(i + (N-i)) = N*N. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zsim_hooks.h"
#include "pimid_pum.h"

#define DEFAULT_SIZE 8192

static int parse_int_arg(int argc, char** argv, const char* flag, int def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atoi(argv[i + 1]);
    return def;
}

int main(int argc, char* argv[]) {
    int N = parse_int_arg(argc, argv, "--size", DEFAULT_SIZE);
    const size_t bytes = (size_t)N * sizeof(int);
    const size_t sizes[6] = {bytes, bytes, bytes, bytes, bytes, bytes};
    void* ptrs[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
    struct PimidPumGroup grp;
    if (pimid_pum_alloc_group(6, sizes, ptrs, &grp) != 0) { fprintf(stderr, "alloc failed\n"); return 1; }
    int* va = (int*)ptrs[0];
    int* vb = (int*)ptrs[1];
    int* vc = (int*)ptrs[2];
    int* a = (int*)ptrs[3];
    int* b = (int*)ptrs[4];
    int* c = (int*)ptrs[5];
    for (int i = 0; i < N; i++) { a[i] = i; b[i] = N - i; }

    zsim_roi_begin();
    pimid_pum_transpose(va, a, bytes, 32, 1);
    pimid_pum_transpose(vb, b, bytes, 32, 1);
    int rc = pimid_pum_op(PIMID_PUM_ADD, vc, va, vb, bytes, 32);
    pimid_pum_transpose(c, vc, bytes, 32, 0);
    zsim_roi_end();

    double checksum = 0.0;
    for (int i = 0; i < N; i++) checksum += c[i];
    printf("PUM_RC: %d\n", rc);
    printf("BENCH_CHECKSUM: %.0f\n", checksum);
    printf("BENCH_DONE\n");

    pimid_pum_free_group(ptrs, &grp);
    return 0;
}

/* stream_triad_i32_pum.c -- c[i] = a[i] + 3*b[i] through the PuM API
 * (1.14.19).  The checksum is the scalar kernel's: 7*N. */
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
    const size_t sizes[8] = {bytes, bytes, bytes, bytes, sizeof(int), bytes, bytes, bytes};
    void* ptrs[8] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    struct PimidPumGroup grp;
    if (pimid_pum_alloc_group(8, sizes, ptrs, &grp) != 0) {
        fprintf(stderr, "alloc failed\n"); return 1;
    }
    int* va = (int*)ptrs[0];
    int* vb = (int*)ptrs[1];
    int* vt = (int*)ptrs[2];
    int* vc = (int*)ptrs[3];
    int* sb = (int*)ptrs[4];
    int* a = (int*)ptrs[5];
    int* b = (int*)ptrs[6];
    int* c = (int*)ptrs[7];
    for (int i = 0; i < N; i++) { a[i] = 1; b[i] = 2; }
    *sb = 3;

    zsim_roi_begin();
    pimid_pum_transpose(va, a, bytes, 32, 1);
    pimid_pum_transpose(vb, b, bytes, 32, 1);
    int rc1 = pimid_pum_op_ex(PIMID_PUM_MUL, vt, vb, sb, bytes, 32,
                              PIMID_PUM_F_VERTICAL | PIMID_PUM_F_BROADCAST);
    int rc2 = pimid_pum_op(PIMID_PUM_ADD, vc, va, vt, bytes, 32);
    pimid_pum_transpose(c, vc, bytes, 32, 0);
    zsim_roi_end();

    double checksum = 0.0;
    for (int i = 0; i < N; i++) checksum += c[i];
    printf("PUM_RC: %d %d\n", rc1, rc2);
    printf("BENCH_CHECKSUM: %.0f\n", checksum);
    printf("BENCH_DONE\n");

    pimid_pum_free_group(ptrs, &grp);
    return 0;
}

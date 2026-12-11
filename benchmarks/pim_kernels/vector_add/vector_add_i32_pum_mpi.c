/* vector_add_i32_pum_mpi.c -- c[i] = a[i] + b[i] through the PuM API, one
 * PuM operation per MPI rank on that rank's PE (1.14.19).
 *
 * Each rank owns a row-aligned slice of 8192 elements (32 KB); its operands
 * are first-touched by the rank's own thread, so they land in that PE's bank.
 * With a[g] = g and b[g] = M - g, every c[g] is M and the reduced checksum is
 * M*M, the scalar kernel's at the same total size. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mpi.h>
#include "zsim_hooks.h"
#include "pimid_pum.h"
#include "../../include/pimid_devorg.h"

#define PER_RANK 8192

int main(int argc, char* argv[]) {
    MPI_Init(&argc, &argv);
    int rank = 0, nprocs = 1;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &nprocs);

    long per = PER_RANK;
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], "--size") == 0) per = atol(argv[i + 1]);
    const long M = per * nprocs;
    const size_t bytes = (size_t)per * sizeof(int);
    const size_t sizes[3] = {bytes, bytes, bytes};
    void* ptrs[3] = {NULL, NULL, NULL};
    struct PimidPumGroup grp;
    if (pimid_pum_alloc_group(3, sizes, ptrs, &grp) != 0) { fprintf(stderr, "rank %d: alloc failed\n", rank); MPI_Abort(MPI_COMM_WORLD, 1); }
    int* a = (int*)ptrs[0];
    int* b = (int*)ptrs[1];
    int* c = (int*)ptrs[2];

    const long base = (long)rank * per;
    for (long i = 0; i < per; i++) { a[i] = (int)(base + i); b[i] = (int)(M - (base + i)); }

    MPI_Barrier(MPI_COMM_WORLD);
    PIMID_MPI_ROI_BEGIN(rank, nprocs);
    const int rc = pimid_pum_op(PIMID_PUM_ADD, c, a, b, bytes, 32);
    PIMID_MPI_ROI_END(rank, nprocs);
    MPI_Barrier(MPI_COMM_WORLD);

    long bad = 0;
    double local_sum = 0.0;
    for (long i = 0; i < per; i++) {
        if (c[i] != a[i] + b[i]) bad++;
        local_sum += c[i];
    }
    int bad_i = (int)bad, bad_all = 0;
    double sum = 0.0;
    MPI_Reduce(&bad_i, &bad_all, 1, MPI_INT, MPI_SUM, 0, MPI_COMM_WORLD);
    MPI_Reduce(&local_sum, &sum, 1, MPI_DOUBLE, MPI_SUM, 0, MPI_COMM_WORLD);
    if (rank == 0) {
        printf("PUM_RANKS: %d\n", nprocs);
        printf("PUM_RC: %d\n", rc);
        printf("BENCH_CHECKSUM: %.0f\n", sum);
        printf("BENCH_BAD: %d\n", bad_all);
        printf("BENCH_DONE\n");
    }
    pimid_pum_free_group(ptrs, &grp);
    return bad || rc ? 1 : 0;
}

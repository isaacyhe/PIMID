/* mpiroi -- the region of interest of an MPI program whose ranks are processes (OS mode, os_config.mpi_runtime:
 * mpich), for tests.
 *
 * Usage: mpiroi [N [MODE]]   (defaults: 200000, all)
 * Rank r sums N * (r + 1) numbers between its markers, so the ranks end their regions at different times. MODE all:
 * every rank marks its own region, after a barrier (rank 0's share is long enough that every rank has begun before it
 * ends); rank0: rank 0 alone marks, around its own share. The run's region is then the first rank's begin to the last
 * rank's end (all), or rank 0's region (rank0). Prints each rank's sum and BENCH_CHECKSUM, the sum over the ranks.
 * Build: external/mpich/bin/mpicc -O2 -o mpiroi guest/tests/mpiroi.c
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* PIMID's region-of-interest markers (as zsim_hooks.h: magic ops 1025 / 1026; the string tells the launcher the
 * program has its own region) */
static const char roi_marker[] __attribute__((used)) = "[HOOKS] ROI begin";
static inline void magic_op(unsigned long op) { __asm__ __volatile__("xchg %%rcx, %%rcx" : : "c"(op) : "memory"); }
static inline void zsim_roi_begin(void) { magic_op(1025); }
static inline void zsim_roi_end(void) { magic_op(1026); }

int main(int argc, char** argv) {
    MPI_Init(&argc, &argv);
    int rank, size;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &size);
    const long n = argc > 1 ? atol(argv[1]) : 200000;
    const int all = !(argc > 2 && strcmp(argv[2], "rank0") == 0);
    const int marks = all || rank == 0;
    volatile unsigned long acc = 0;
    MPI_Barrier(MPI_COMM_WORLD);
    if (marks) zsim_roi_begin();
    for (long i = 0; i < n * (rank + 1); i++) acc += (unsigned long)i ^ (unsigned long)rank;
    if (marks) zsim_roi_end();
    unsigned long mine = acc, total = 0;
    MPI_Reduce(&mine, &total, 1, MPI_UNSIGNED_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
    printf("rank %d of %d: %lu (%s)\n", rank, size, mine, all ? "every rank marks" : "rank 0 marks");
    if (rank == 0) printf("BENCH_CHECKSUM: %lu\n", total);
    MPI_Finalize();
    return 0;
}

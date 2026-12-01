/* mpi_micro_mpi.c -- message-passing microbenchmarks for PIMID's one-copy transport (1.13.2).
 *
 *   --test pingpong  ranks 0 and P-1 (the farthest pair) bounce one message of --size bytes, --iters round trips;
 *                    the other ranks only take the region's barriers.
 *   --test exchange  every rank sends --size bytes to every other rank and receives as much from each
 *                    (MPI_Isend / MPI_Irecv / MPI_Waitall), --iters times.
 *   --test any       every rank but 0 sends --iters messages of --size bytes to rank 0, rank r after r units of work
 *                    before each; rank 0 receives them with MPI_ANY_SOURCE and folds each message's source, in the
 *                    order it received them, into the checksum, so another decision gives another checksum.
 *
 * A message of at most 32 bytes rides in its header line; a larger one is pulled by the receiver. Each run prints
 * BENCH_CHECKSUM over the bytes received (and, for any, the order). Run with workload.type: mpi and as many ranks as
 * PEs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <mpi.h>
#include "zsim_hooks.h"

static int arg_int(int argc, char** argv, const char* flag, int def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atoi(argv[i + 1]);
    return def;
}
static const char* arg_str(int argc, char** argv, const char* flag, const char* def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return argv[i + 1];
    return def;
}
static uint64_t fold(uint64_t h, const unsigned char* p, size_t n) {
    for (size_t i = 0; i < n; i++) h = h * 1099511628211ull ^ p[i];
    return h;
}
static volatile uint64_t g_sink;
static void work(int units) {   /* compute between sends: rank r's messages leave at their own times */
    uint64_t x = (uint64_t)units;
    for (int i = 0; i < units * 64; i++) x = x * 6364136223846793005ull + 1442695040888963407ull;
    g_sink = x;
}

int main(int argc, char* argv[]) {
    MPI_Init(&argc, &argv);
    int rank = 0, P = 1;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &P);
    const char* test = arg_str(argc, argv, "--test", "pingpong");
    const int size = arg_int(argc, argv, "--size", 8);
    const int iters = arg_int(argc, argv, "--iters", 16);
    const int t = !strcmp(test, "exchange") ? 1 : !strcmp(test, "any") ? 2 : 0;

    const size_t blk = (size_t)(size > 0 ? size : 1);
    const size_t nbuf = (t == 1) ? blk * (size_t)P : blk;
    unsigned char* sbuf = (unsigned char*)malloc(nbuf);
    unsigned char* rbuf = (unsigned char*)malloc(nbuf);
    MPI_Request* req = (MPI_Request*)malloc(sizeof(MPI_Request) * 2 * (size_t)P);
    for (size_t i = 0; i < nbuf; i++) { sbuf[i] = (unsigned char)(rank * 131 + i * 7); rbuf[i] = 0; }
    uint64_t h = 14695981039346656037ull;

    MPI_Barrier(MPI_COMM_WORLD);
    PIMID_MPI_ROI_BEGIN(rank, P);
    if (t == 0) {
        const int peer = (rank == 0) ? P - 1 : 0;
        if (P > 1 && (rank == 0 || rank == P - 1)) {
            for (int it = 0; it < iters; it++) {
                if (rank == 0) {
                    MPI_Send(sbuf, size, MPI_CHAR, peer, 0, MPI_COMM_WORLD);
                    MPI_Recv(rbuf, size, MPI_CHAR, peer, 0, MPI_COMM_WORLD, MPI_STATUS_IGNORE);
                } else {
                    MPI_Recv(rbuf, size, MPI_CHAR, peer, 0, MPI_COMM_WORLD, MPI_STATUS_IGNORE);
                    MPI_Send(rbuf, size, MPI_CHAR, peer, 0, MPI_COMM_WORLD);
                }
            }
            h = fold(h, rbuf, (size_t)size);
        }
    } else if (t == 1) {
        for (int it = 0; it < iters; it++) {
            int n = 0;
            for (int d = 1; d < P; d++) {
                const int src = (rank - d + P) % P;
                MPI_Irecv(rbuf + (size_t)src * blk, size, MPI_CHAR, src, it, MPI_COMM_WORLD, &req[n++]);
            }
            for (int d = 1; d < P; d++) {
                const int dst = (rank + d) % P;
                MPI_Isend(sbuf + (size_t)dst * blk, size, MPI_CHAR, dst, it, MPI_COMM_WORLD, &req[n++]);
            }
            MPI_Waitall(n, req, MPI_STATUSES_IGNORE);
            h = fold(h, rbuf, nbuf);
        }
    } else {
        if (rank == 0) {
            for (int m = 0; m < (P - 1) * iters; m++) {
                MPI_Status st;
                MPI_Recv(rbuf, size, MPI_CHAR, MPI_ANY_SOURCE, 0, MPI_COMM_WORLD, &st);
                const unsigned char s = (unsigned char)st.MPI_SOURCE;
                h = fold(h, &s, 1);
                h = fold(h, rbuf, (size_t)size);
            }
        } else {
            for (int it = 0; it < iters; it++) {
                work(rank);
                sbuf[0] = (unsigned char)rank;
                MPI_Send(sbuf, size, MPI_CHAR, 0, 0, MPI_COMM_WORLD);
            }
        }
    }
    PIMID_MPI_ROI_END(rank, P);
    MPI_Barrier(MPI_COMM_WORLD);

    /* the checksum: every rank's fold, gathered at rank 0 in rank order */
    uint64_t* all = (uint64_t*)malloc(sizeof(uint64_t) * (size_t)P);
    MPI_Gather(&h, 1, MPI_UNSIGNED_LONG, all, 1, MPI_UNSIGNED_LONG, 0, MPI_COMM_WORLD);
    if (rank == 0) {
        uint64_t c = 0;
        for (int r = 0; r < P; r++) c = c * 31 + all[r];
        printf("BENCH_CHECKSUM: %llu\n", (unsigned long long)(c >> 1));
        printf("BENCH_DONE\n");
    }
    free(all); free(req); free(sbuf); free(rbuf);
    MPI_Finalize();
    return 0;
}

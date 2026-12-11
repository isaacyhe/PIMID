/* bfs_pum.c -- breadth-first search with a bitmap frontier through the PuM API
 * (1.14.19).  The graph, the source and the traversal are the scalar bfs
 * kernel's, so BENCH_LEVELS and BENCH_CHECKSUM match at the same arguments.
 * The frontier merge is Ambit OR on the visited and frontier bitmaps; the CSR
 * scatter itself stays ordinary. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zsim_hooks.h"
#include "pimid_pum.h"

#define DEFAULT_VERTICES 512
#define DEFAULT_DEGREE   8

static uint64_t splitmix64(uint64_t* s) {
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static int parse_int_arg(int argc, char** argv, const char* flag, int def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atoi(argv[i + 1]);
    return def;
}

int main(int argc, char* argv[]) {
    int V = parse_int_arg(argc, argv, "--vertices", DEFAULT_VERTICES);
    int deg = parse_int_arg(argc, argv, "--degree", DEFAULT_DEGREE);
    int source = parse_int_arg(argc, argv, "--source", 0);
    uint32_t seed = 42;

    int total_edges = V * deg;
    int* row_ptr = (int*)malloc((V + 1) * sizeof(int));
    int* col_idx = (int*)malloc((size_t)total_edges * sizeof(int));
    int* dist = (int*)malloc((size_t)V * sizeof(int));
    int* frontier = (int*)malloc((size_t)V * sizeof(int));
    int* next_frontier = (int*)malloc((size_t)V * sizeof(int));
    const size_t bmbytes = ((size_t)V + 7) / 8;
    const size_t sizes[3] = {bmbytes, bmbytes, bmbytes};
    void* ptrs[3] = {NULL, NULL, NULL};
    struct PimidPumGroup grp;
    if (!row_ptr || !col_idx || !dist || !frontier || !next_frontier ||
        pimid_pum_alloc_group(3, sizes, ptrs, &grp) != 0) {
        fprintf(stderr, "alloc failed\n"); return 1;
    }
    unsigned char* visited = (unsigned char*)ptrs[0];
    unsigned char* front = (unsigned char*)ptrs[1];
    unsigned char* next = (unsigned char*)ptrs[2];

    for (int i = 0; i <= V; i++) row_ptr[i] = i * deg;
    uint64_t gs = (uint64_t)seed;
    for (int i = 0; i < V; i++)
        for (int d = 0; d < deg; d++)
            col_idx[i * deg + d] = (int)(splitmix64(&gs) % (uint64_t)V);

    for (int i = 0; i < V; i++) dist[i] = -1;
    dist[source] = 0;
    frontier[0] = source;
    int fsize = 1;
    memset(visited, 0, bmbytes);
    memset(front, 0, bmbytes);
    visited[source >> 3] |= (unsigned char)(1u << (source & 7));
    front[source >> 3] |= (unsigned char)(1u << (source & 7));
    int rc = 0;

    zsim_roi_begin();
    int level = 0;
    while (fsize > 0) {
        level++;
        int nsize = 0;
        memset(next, 0, bmbytes);
        for (int f = 0; f < fsize; f++) {
            int u = frontier[f];
            for (int e = row_ptr[u]; e < row_ptr[u + 1]; e++) {
                int v = col_idx[e];
                if (dist[v] == -1) {
                    dist[v] = level;
                    next_frontier[nsize++] = v;
                    next[v >> 3] |= (unsigned char)(1u << (v & 7));
                }
            }
        }
        /* published frontier merges into the visited bitmap (Ambit OR) */
        int r = pimid_pum_op(PIMID_PUM_OR, visited, visited, front, bmbytes, 8);
        if (r && !rc) rc = r;
        int* tmp = frontier; frontier = next_frontier; next_frontier = tmp;
        unsigned char* bt = front; front = next; next = bt;
        fsize = nsize;
    }
    zsim_roi_end();

    long visited_count = 0;
    for (int i = 0; i < V; i++)
        if (dist[i] >= 0) visited_count++;

    printf("PUM_RC: %d\n", rc);
    printf("BENCH_LEVELS: %d\n", level);
    printf("BENCH_VISITED: %ld\n", visited_count);
    printf("BENCH_CHECKSUM: %ld\n", visited_count);
    printf("BENCH_DONE\n");

    pimid_pum_free_group(ptrs, &grp);
    free(row_ptr); free(col_idx); free(dist); free(frontier); free(next_frontier);
    return 0;
}

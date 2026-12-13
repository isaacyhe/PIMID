/* linked_list_omp.cpp -- a linked list of 64-byte objects (OpenMP). (1.14.21)
 * The list of linked_list.cpp, built before the region of interest by the main thread. Thread t of T starts at node
 * t*N/T of the list (found before the ROI) and walks its N/T nodes --passes times, node after node: T independent
 * chains, each load depending on the previous node's next pointer. --order seq (default) links the nodes in allocation
 * order; --order random links them in a seeded random permutation. Standalone, no shared headers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <list>
#include <vector>
#include <omp.h>
#include "zsim_hooks.h"

#define DEFAULT_OBJECTS 16384L
#define DEFAULT_PASSES  10L
#define DEFAULT_SEED    12345L

struct Obj { uint64_t value; uint64_t payload[7]; };   /* 64 bytes */
typedef std::list<Obj> List;

static long parse_long_arg(int argc, char** argv, const char* flag, long def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atol(argv[i + 1]);
    return def;
}
static const char* parse_str_arg(int argc, char** argv, const char* flag, const char* def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return argv[i + 1];
    return def;
}
static uint64_t splitmix64(uint64_t* s) {
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

int main(int argc, char* argv[]) {
    const long N = parse_long_arg(argc, argv, "--objects", DEFAULT_OBJECTS);
    const long P = parse_long_arg(argc, argv, "--passes", DEFAULT_PASSES);
    uint64_t seed = (uint64_t)parse_long_arg(argc, argv, "--seed", DEFAULT_SEED);
    const char* order = parse_str_arg(argc, argv, "--order", "seq");
    const bool random_order = strcmp(order, "random") == 0;
    if (!random_order && strcmp(order, "seq") != 0) { fprintf(stderr, "--order is seq or random\n"); return 1; }
    if (N < 1 || P < 1) { fprintf(stderr, "need --objects and --passes >= 1\n"); return 1; }
    const int T = omp_get_max_threads();

    List built;
    for (long i = 0; i < N; i++) {
        Obj o;
        o.value = 0;
        for (int j = 0; j < 7; j++) o.payload[j] = splitmix64(&seed);
        built.push_back(o);
    }
    List chain;
    if (!random_order) {
        chain.swap(built);
    } else {
        std::vector<List::iterator> its;
        its.reserve((size_t)N);
        for (List::iterator it = built.begin(); it != built.end(); ++it) its.push_back(it);
        for (long i = N - 1; i > 0; i--) {
            const long j = (long)(splitmix64(&seed) % (uint64_t)(i + 1));
            List::iterator t = its[(size_t)i]; its[(size_t)i] = its[(size_t)j]; its[(size_t)j] = t;
        }
        for (long i = 0; i < N; i++) chain.splice(chain.end(), built, its[(size_t)i]);
    }
    /* the start of each thread's chain, and its length */
    std::vector<List::iterator> start((size_t)T);
    std::vector<long> len((size_t)T);
    {
        List::iterator it = chain.begin();
        long at = 0;
        for (int t = 0; t < T; t++) {
            const long lo = (long)((int64_t)N * t / T), hi = (long)((int64_t)N * (t + 1) / T);
            for (; at < lo; at++) ++it;
            start[(size_t)t] = it;
            len[(size_t)t] = hi - lo;
        }
    }
    /* the OpenMP thread pool is created here, before the ROI */
    #pragma omp parallel num_threads(T)
    { }

    uint64_t sum = 0;
    zsim_roi_begin();
    #pragma omp parallel num_threads(T) reduction(+ : sum)
    {
        const int t = omp_get_thread_num();
        for (long p = 0; p < P; p++) {
            List::iterator it = start[(size_t)t];
            for (long i = 0; i < len[(size_t)t]; i++, ++it) {
                sum += it->payload[0] + it->value;
                it->value++;
            }
        }
    }
    zsim_roi_end();

    printf("linked_list: order %s, objects %ld, passes %ld, threads %d\n", order, N, P, T);
    printf("BENCH_CHECKSUM: %f\n", (double)(sum & 0xFFFFFFFFFFFFull));
    printf("BENCH_DONE\n");
    return 0;
}

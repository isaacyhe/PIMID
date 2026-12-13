/* hash_map_omp.cpp -- a hash table of 64-byte objects (OpenMP). (1.14.21)
 * The table of hash_map.cpp, built before the region of interest by the main thread. The ROI splits its work
 * statically over the threads:
 *   --mode iterate  (default) the table's nodes are listed in iteration order before the ROI; thread t visits its
 *                   share of that list --passes times (key, value, one payload word; the value counts the visit).
 *   --mode lookup   thread t looks up its share of --lookups keys chosen at random from the table (all present).
 * Every thread's sum is an integer and the result is their total, so it does not depend on the thread count's
 * scheduling. Standalone, no shared headers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unordered_map>
#include <vector>
#include <omp.h>
#include "zsim_hooks.h"

#define DEFAULT_OBJECTS 16384L
#define DEFAULT_PASSES  10L
#define DEFAULT_LOOKUPS 20000L
#define DEFAULT_SEED    12345L

struct Obj { uint64_t value; uint64_t payload[7]; };   /* 64 bytes */
typedef std::unordered_map<uint64_t, Obj> Table;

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
    const long L = parse_long_arg(argc, argv, "--lookups", DEFAULT_LOOKUPS);
    uint64_t seed = (uint64_t)parse_long_arg(argc, argv, "--seed", DEFAULT_SEED);
    const char* mode = parse_str_arg(argc, argv, "--mode", "iterate");
    const bool lookup = strcmp(mode, "lookup") == 0;
    if (!lookup && strcmp(mode, "iterate") != 0) { fprintf(stderr, "--mode is iterate or lookup\n"); return 1; }
    if (N < 1 || P < 1 || L < 1) { fprintf(stderr, "need --objects, --passes and --lookups >= 1\n"); return 1; }
    const int T = omp_get_max_threads();

    Table table;
    table.reserve((size_t)N);
    std::vector<uint64_t> keys;
    keys.reserve((size_t)N);
    while ((long)table.size() < N) {
        const uint64_t k = splitmix64(&seed);
        Obj o;
        o.value = 0;
        for (int j = 0; j < 7; j++) o.payload[j] = splitmix64(&seed);
        if (table.emplace(k, o).second) keys.push_back(k);
    }
    std::vector<uint64_t> probe;
    std::vector<std::pair<const uint64_t, Obj>*> nodes;
    if (lookup) {
        probe.resize((size_t)L);
        for (long i = 0; i < L; i++) probe[(size_t)i] = keys[(size_t)(splitmix64(&seed) % (uint64_t)N)];
    } else {
        nodes.reserve((size_t)N);
        for (Table::iterator it = table.begin(); it != table.end(); ++it) nodes.push_back(&*it);
    }
    /* the OpenMP thread pool is created here, before the ROI */
    #pragma omp parallel num_threads(T)
    { }

    uint64_t sum = 0;
    zsim_roi_begin();
    #pragma omp parallel num_threads(T) reduction(+ : sum)
    {
        const int t = omp_get_thread_num();
        if (lookup) {
            const long lo = (long)((int64_t)L * t / T), hi = (long)((int64_t)L * (t + 1) / T);
            for (long i = lo; i < hi; i++) {
                Table::const_iterator it = table.find(probe[(size_t)i]);
                sum += it->second.payload[0] + it->first;
            }
        } else {
            const long lo = (long)((int64_t)N * t / T), hi = (long)((int64_t)N * (t + 1) / T);
            for (long p = 0; p < P; p++)
                for (long i = lo; i < hi; i++) {
                    std::pair<const uint64_t, Obj>* n = nodes[(size_t)i];
                    sum += n->first + n->second.value + n->second.payload[0];
                    n->second.value++;
                }
        }
    }
    zsim_roi_end();

    printf("hash_map: mode %s, objects %ld, %s %ld, threads %d\n", mode, N, lookup ? "lookups" : "passes", lookup ? L : P, T);
    printf("BENCH_CHECKSUM: %f\n", (double)(sum & 0xFFFFFFFFFFFFull));
    printf("BENCH_DONE\n");
    return 0;
}

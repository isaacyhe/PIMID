/* hash_map.cpp -- a hash table of 64-byte objects (serial). (1.14.21)
 * A std::unordered_map from a 64-bit key to a 64-byte object is built before the region of interest, from keys a
 * seeded splitmix64 stream gives. Two modes:
 *   --mode iterate  (default) the ROI walks the whole table --passes times, node after node, summing the key, the
 *                   value and one payload word, and counting the visit in the value. The nodes sit where the
 *                   allocator put them, so the walk is the pattern of a linked list.
 *   --mode lookup   the ROI looks up --lookups keys chosen at random from the table (all present): the bucket array,
 *                   then the node, two dependent loads to a random page each, the case that stresses a TLB.
 * Standalone, no shared headers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unordered_map>
#include <vector>
#include "zsim_hooks.h"

#define DEFAULT_OBJECTS 16384L
#define DEFAULT_PASSES  10L
#define DEFAULT_LOOKUPS 20000L
#define DEFAULT_SEED    12345L

struct Obj { uint64_t value; uint64_t payload[7]; };   /* 64 bytes */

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

    std::unordered_map<uint64_t, Obj> table;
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
    if (lookup) {
        probe.resize((size_t)L);
        for (long i = 0; i < L; i++) probe[(size_t)i] = keys[(size_t)(splitmix64(&seed) % (uint64_t)N)];
    }

    uint64_t sum = 0;
    zsim_roi_begin();
    if (lookup) {
        for (long i = 0; i < L; i++) {
            std::unordered_map<uint64_t, Obj>::const_iterator it = table.find(probe[(size_t)i]);
            sum += it->second.payload[0] + it->first;
        }
    } else {
        for (long p = 0; p < P; p++)
            for (std::unordered_map<uint64_t, Obj>::iterator it = table.begin(); it != table.end(); ++it) {
                sum += it->first + it->second.value + it->second.payload[0];
                it->second.value++;
            }
    }
    zsim_roi_end();

    printf("hash_map: mode %s, objects %ld, %s %ld, threads 1\n", mode, N, lookup ? "lookups" : "passes", lookup ? L : P);
    printf("BENCH_CHECKSUM: %f\n", (double)(sum & 0xFFFFFFFFFFFFull));
    printf("BENCH_DONE\n");
    return 0;
}

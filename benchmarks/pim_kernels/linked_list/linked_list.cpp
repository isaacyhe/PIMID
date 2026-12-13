/* linked_list.cpp -- a linked list of 64-byte objects (serial). (1.14.21)
 * A std::list of --objects objects is built before the region of interest. The ROI walks it --passes times, node after
 * node (every load depends on the previous node's next pointer), summing one payload word and counting the visit in
 * the value. --order seq (default) links the nodes in the order they were allocated, so the walk goes through memory
 * the way the allocator laid it out; --order random links them in a seeded random permutation, so each step is to a
 * random page. Standalone, no shared headers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <list>
#include <vector>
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
        /* relink the allocated nodes in a random permutation (Fisher-Yates): the nodes stay where they are */
        std::vector<List::iterator> its;
        its.reserve((size_t)N);
        for (List::iterator it = built.begin(); it != built.end(); ++it) its.push_back(it);
        for (long i = N - 1; i > 0; i--) {
            const long j = (long)(splitmix64(&seed) % (uint64_t)(i + 1));
            List::iterator t = its[(size_t)i]; its[(size_t)i] = its[(size_t)j]; its[(size_t)j] = t;
        }
        for (long i = 0; i < N; i++) chain.splice(chain.end(), built, its[(size_t)i]);
    }

    uint64_t sum = 0;
    zsim_roi_begin();
    for (long p = 0; p < P; p++)
        for (List::iterator it = chain.begin(); it != chain.end(); ++it) {
            sum += it->payload[0] + it->value;
            it->value++;
        }
    zsim_roi_end();

    printf("linked_list: order %s, objects %ld, passes %ld, threads 1\n", order, N, P);
    printf("BENCH_CHECKSUM: %f\n", (double)(sum & 0xFFFFFFFFFFFFull));
    printf("BENCH_DONE\n");
    return 0;
}

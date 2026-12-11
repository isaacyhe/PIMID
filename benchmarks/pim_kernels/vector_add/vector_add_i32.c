/* vector_add_i32.c -- c[i] = a[i] + b[i], the scalar integer baseline
 * (1.14.19).  Its BENCH_CHECKSUM at --size N is N*N, the checksum the PuM
 * variant must print at the same arguments. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zsim_hooks.h"

#define DEFAULT_SIZE 8192

static int parse_int_arg(int argc, char** argv, const char* flag, int def) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return atoi(argv[i + 1]);
    return def;
}

int main(int argc, char* argv[]) {
    int N = parse_int_arg(argc, argv, "--size", DEFAULT_SIZE);
    int* a = (int*)malloc((size_t)N * sizeof(int));
    int* b = (int*)malloc((size_t)N * sizeof(int));
    int* c = (int*)malloc((size_t)N * sizeof(int));
    if (!a || !b || !c) { fprintf(stderr, "malloc failed\n"); return 1; }
    for (int i = 0; i < N; i++) { a[i] = i; b[i] = N - i; }
    zsim_roi_begin();
    for (int i = 0; i < N; i++) c[i] = a[i] + b[i];
    zsim_roi_end();
    double checksum = 0.0;
    for (int i = 0; i < N; i++) checksum += c[i];
    printf("BENCH_CHECKSUM: %.0f\n", checksum);
    printf("BENCH_DONE\n");
    free(a); free(b); free(c);
    return 0;
}

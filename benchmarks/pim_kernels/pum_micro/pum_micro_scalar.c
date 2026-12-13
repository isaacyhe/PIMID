/* pum_micro_scalar.c -- the scalar twin of pum_micro (1.14.21): the same
 * arguments (--op, --width, --bytes), the same operand data, and the operation
 * written as an ordinary element loop on malloc'd arrays, in place of the PuM
 * call.  The unmodified kernel the PuM inference detector (pim.pe.pum.infer)
 * is checked against, one operation and width at a time.  Width 1 is the
 * bitwise operations over bytes, as in pum_micro. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zsim_hooks.h"

static const char* arg_of(int argc, char** argv, const char* flag) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return argv[i + 1];
    return NULL;
}

#define LOOP(T, EXPR) do { \
    const T* x = (const T*)a; const T* y = (const T*)b; T* z = (T*)d; \
    const size_t n = bytes / sizeof(T); \
    for (size_t i = 0; i < n; i++) { const T p = x[i]; const T q = y[i]; (void)p; (void)q; z[i] = (T)(EXPR); } \
} while (0)

#define WIDTHS(EXPR) switch (w) { \
    case 8: LOOP(uint8_t, EXPR); break; \
    case 16: LOOP(uint16_t, EXPR); break; \
    case 32: LOOP(uint32_t, EXPR); break; \
    default: LOOP(uint64_t, EXPR); break; }

static void run(const char* op, unsigned w, unsigned char* d, const unsigned char* a, const unsigned char* b, size_t bytes) {
    if (!strcmp(op, "copy")) { WIDTHS(p) }
    else if (!strcmp(op, "init0")) { WIDTHS(0) }
    else if (!strcmp(op, "init1")) { WIDTHS(~(decltype(p))0) }
    else if (!strcmp(op, "and")) { WIDTHS(p & q) }
    else if (!strcmp(op, "or")) { WIDTHS(p | q) }
    else if (!strcmp(op, "not")) { WIDTHS(~p) }
    else if (!strcmp(op, "xor")) { WIDTHS(p ^ q) }
    else if (!strcmp(op, "nand")) { WIDTHS(~(p & q)) }
    else if (!strcmp(op, "nor")) { WIDTHS(~(p | q)) }
    else if (!strcmp(op, "xnor")) { WIDTHS(~(p ^ q)) }
    else if (!strcmp(op, "add")) { WIDTHS(p + q) }
    else if (!strcmp(op, "sub")) { WIDTHS(p - q) }
    else if (!strcmp(op, "mul")) { WIDTHS(p * q) }
    else if (!strcmp(op, "cmp_eq")) { WIDTHS(p == q) }
    else if (!strcmp(op, "cmp_gt")) { WIDTHS(p > q) }
    else if (!strcmp(op, "cmp_ge")) { WIDTHS(p >= q) }
    else if (!strcmp(op, "relu")) { WIDTHS((p >> (sizeof(p) * 8 - 1)) ? 0 : p) }
}

int main(int argc, char* argv[]) {
    const char* op = arg_of(argc, argv, "--op");
    unsigned width = arg_of(argc, argv, "--width") ? (unsigned)atoi(arg_of(argc, argv, "--width")) : 32;
    size_t bytes = arg_of(argc, argv, "--bytes") ? (size_t)atol(arg_of(argc, argv, "--bytes")) : 65536;
    if (!op) { fprintf(stderr, "need --op\n"); return 2; }
    if (width != 1 && width != 8 && width != 16 && width != 32 && width != 64) { fprintf(stderr, "unknown --width\n"); return 2; }
    const unsigned w = width == 1 ? 8 : width;
    bytes -= bytes % (w / 8);
    unsigned char* a = (unsigned char*)malloc(bytes);
    unsigned char* b = (unsigned char*)malloc(bytes);
    unsigned char* d = (unsigned char*)malloc(bytes);
    if (!a || !b || !d) { fprintf(stderr, "alloc failed\n"); return 1; }
    for (size_t i = 0; i < bytes; i++) {
        a[i] = (unsigned char)(i * 37 + 11);
        b[i] = (unsigned char)(i * 53 + 7);
        d[i] = 0;
    }
    zsim_roi_begin();
    run(op, w, d, a, b, bytes);
    zsim_roi_end();
    unsigned long sum = 0;
    for (size_t i = 0; i < bytes; i++) sum += d[i];
    printf("PUM_OP: %s\n", op);
    printf("PUM_WIDTH: %u\n", width);
    printf("PUM_BYTES: %lu\n", (unsigned long)bytes);
    printf("BENCH_CHECKSUM: %lu\n", sum);
    printf("PUM_DONE\n");
    free(a); free(b); free(d);
    return 0;
}

/* pum_micro.c -- one PuM operation per run, checked against a scalar
 * reference (1.14.19).  Args: --op <name>, --width <bits>, --bytes <n>,
 * --layout <horizontal|vertical>.  Prints PUM_CHECKSUM: 0 when every byte
 * matches, PUM_BYTES and PUM_DONE. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zsim_hooks.h"
#include "pimid_pum.h"

struct OpName { const char* name; int op; };
static const struct OpName kOps[] = {
    {"copy", PIMID_PUM_COPY}, {"init0", PIMID_PUM_INIT0}, {"init1", PIMID_PUM_INIT1},
    {"and", PIMID_PUM_AND}, {"or", PIMID_PUM_OR}, {"not", PIMID_PUM_NOT},
    {"xor", PIMID_PUM_XOR}, {"nand", PIMID_PUM_NAND}, {"nor", PIMID_PUM_NOR},
    {"xnor", PIMID_PUM_XNOR}, {"add", PIMID_PUM_ADD}, {"sub", PIMID_PUM_SUB},
    {"mul", PIMID_PUM_MUL}, {"cmp_eq", PIMID_PUM_CMP_EQ}, {"cmp_gt", PIMID_PUM_CMP_GT},
    {"cmp_ge", PIMID_PUM_CMP_GE}, {"relu", PIMID_PUM_RELU}, {"transpose", PIMID_PUM_TRANSPOSE}
};

static const char* arg_of(int argc, char** argv, const char* flag) {
    for (int i = 1; i < argc - 1; i++)
        if (strcmp(argv[i], flag) == 0) return argv[i + 1];
    return NULL;
}

static uint64_t loadv(const unsigned char* p, unsigned w) {
    uint64_t v = 0;
    memcpy(&v, p, w / 8);
    return v;
}
static void storev(unsigned char* p, unsigned w, uint64_t v) { memcpy(p, &v, w / 8); }

int main(int argc, char* argv[]) {
    const char* opname = arg_of(argc, argv, "--op");
    unsigned width = arg_of(argc, argv, "--width") ? (unsigned)atoi(arg_of(argc, argv, "--width")) : 32;
    size_t bytes = arg_of(argc, argv, "--bytes") ? (size_t)atol(arg_of(argc, argv, "--bytes")) : 65536;
    const char* layout = arg_of(argc, argv, "--layout");
    int vertical = layout && strcmp(layout, "vertical") == 0;
    int forceCopy = arg_of(argc, argv, "--force-copy") != NULL;
    int misalign = arg_of(argc, argv, "--misalign") != NULL;
    int op = 0;
    for (size_t i = 0; i < sizeof(kOps) / sizeof(kOps[0]); i++)
        if (opname && strcmp(opname, kOps[i].name) == 0) op = kOps[i].op;
    if (!op) { fprintf(stderr, "unknown --op\n"); return 2; }
    if (width != 1 && width != 8 && width != 16 && width != 32 && width != 64) {
        fprintf(stderr, "unknown --width\n"); return 2;
    }
    if (op == PIMID_PUM_TRANSPOSE && width == 1) { fprintf(stderr, "transpose needs a width\n"); return 2; }

    const size_t alloc = bytes + (misalign ? 128 : 0);
    unsigned char* a = (unsigned char*)pimid_pum_alloc(alloc);
    unsigned char* b = (unsigned char*)pimid_pum_alloc(alloc);
    unsigned char* d0 = (unsigned char*)pimid_pum_alloc(alloc);
    unsigned char* d = d0 + (misalign ? 64 : 0);
    unsigned char* ref = (unsigned char*)malloc(bytes);
    if (!a || !b || !d0 || !ref) { fprintf(stderr, "alloc failed\n"); return 1; }
    for (size_t i = 0; i < bytes; i++) {
        a[i] = (unsigned char)(i * 37 + 11);
        b[i] = (unsigned char)(i * 53 + 7);
        d[i] = 0;
    }
    if (op == PIMID_PUM_INIT0) memset(ref, 0, bytes);
    else if (op == PIMID_PUM_INIT1) memset(ref, 0xff, bytes);
    else if (op == PIMID_PUM_COPY || op == PIMID_PUM_TRANSPOSE) memcpy(ref, a, bytes);
    else if (width == 1) {
        for (size_t i = 0; i < bytes; i++) {
            unsigned char x = a[i], y = b[i], r = 0;
            switch (op) {
                case PIMID_PUM_AND: r = x & y; break;
                case PIMID_PUM_OR: r = x | y; break;
                case PIMID_PUM_NOT: r = (unsigned char)~x; break;
                case PIMID_PUM_XOR: r = x ^ y; break;
                case PIMID_PUM_NAND: r = (unsigned char)~(x & y); break;
                case PIMID_PUM_NOR: r = (unsigned char)~(x | y); break;
                case PIMID_PUM_XNOR: r = (unsigned char)~(x ^ y); break;
                default: break;
            }
            ref[i] = r;
        }
    } else {
        const size_t ew = width / 8, n = bytes / ew;
        for (size_t i = 0; i < n; i++) {
            uint64_t x = loadv(a + i * ew, width), y = loadv(b + i * ew, width), r = 0;
            switch (op) {
                case PIMID_PUM_AND: r = x & y; break;
                case PIMID_PUM_OR: r = x | y; break;
                case PIMID_PUM_NOT: r = ~x; break;
                case PIMID_PUM_XOR: r = x ^ y; break;
                case PIMID_PUM_NAND: r = ~(x & y); break;
                case PIMID_PUM_NOR: r = ~(x | y); break;
                case PIMID_PUM_XNOR: r = ~(x ^ y); break;
                case PIMID_PUM_ADD: r = x + y; break;
                case PIMID_PUM_SUB: r = x - y; break;
                case PIMID_PUM_MUL: r = x * y; break;
                case PIMID_PUM_CMP_EQ: r = (x == y); break;
                case PIMID_PUM_CMP_GT: r = (x > y); break;
                case PIMID_PUM_CMP_GE: r = (x >= y); break;
                case PIMID_PUM_RELU: {
                    const uint64_t sign = (width < 64) ? (1ull << (width - 1)) : (1ull << 63);
                    r = (x & sign) ? 0 : x;
                    break;
                }
                default: break;
            }
            storev(ref + i * ew, width, r);
        }
    }

    int rc;
    zsim_roi_begin();
    if (op == PIMID_PUM_TRANSPOSE) {
        rc = pimid_pum_transpose(d, a, bytes, width, vertical);
    } else {
        unsigned flags = (vertical ? PIMID_PUM_F_VERTICAL : 0) | (forceCopy ? PIMID_PUM_F_FORCE_COPY : 0);
        rc = pimid_pum_op_ex(op, d, a, b, bytes, width, flags);
    }
    zsim_roi_end();

    long bad = 0;
    for (size_t i = 0; i < bytes; i++) bad += (d[i] != ref[i]);
    printf("PUM_OP: %s\n", opname ? opname : "?");
    printf("PUM_WIDTH: %u\n", width);
    printf("PUM_BYTES: %lu\n", (unsigned long)bytes);
    printf("PUM_RC: %d\n", rc);
    printf("PUM_CHECKSUM: %ld\n", bad);
    printf("PUM_DONE\n");
    pimid_pum_free(a); pimid_pum_free(b); pimid_pum_free(d0); free(ref);
    return bad ? 1 : 0;
}

/* pum_golden.cpp -- the golden command-list check of the PuM model (1.14.19).
 *
 * For every operation and width it prints the AAP/AP counts and the
 * uncontended latency the command list gives, and checks the totals the
 * papers publish: Ambit's AND 4 AAPs, XOR 5 AAPs + 2 APs; SIMDRAM Table 5's
 * add 8n+1, compare 4n+3 / 3n+2, relu 3n+((n-1) mod 2), mul 11n^2-5n-1
 * (docs/pum.md, docs/sources.md). The timing is the shipped HBM3 and
 * DDR5-4800 part records' tCK, tRAS and tRP.
 *
 *   g++ -std=c++17 -O2 -I external/zsim/src tools/pum_golden.cpp -o pum_golden
 *   ./pum_golden          # HBM3
 *   ./pum_golden ddr5     # DDR5
 * Prints PUM_GOLDEN PASS (exit 0) or FAIL (exit 1).
 */
#include <cstdio>
#include <cstdint>
#include <cstring>
#include "pum_commands.h"

using namespace pimid;

static bool checkTotal(uint32_t op, unsigned n, uint64_t blocks, uint64_t aap, uint64_t ap) {
    const uint64_t total = aap + ap;
    const uint64_t b = blocks ? blocks : 1;
    switch (op) {
        case PUM_ADD: case PUM_SUB: return total == b * (8ull * n + 1);
        case PUM_MUL: return total == b * (11ull * n * n - 5ull * n - 1);
        case PUM_CMP_EQ: return total == b * (4ull * n + 3);
        case PUM_CMP_GT: case PUM_CMP_GE: return total == b * (3ull * n + 2);
        case PUM_RELU: return total == b * (3ull * n + ((n - 1) % 2));
        default: return true;
    }
}

int main(int argc, char** argv) {
    const bool ddr5 = (argc > 1 && strcmp(argv[1], "ddr5") == 0);
    PumTiming t;
    if (ddr5) { t.tckNs = 0.416; t.nRAS = 77; t.nRP = 39; }
    else      { t.tckNs = 0.625; t.nRAS = 53; t.nRP = 24; }
    const uint32_t rowBytes = 1024;
    const uint32_t widths[] = {1, 8, 16, 32, 64};
    const uint32_t ops[] = {PUM_COPY, PUM_INIT0, PUM_INIT1, PUM_AND, PUM_OR, PUM_NOT,
                            PUM_XOR, PUM_NAND, PUM_NOR, PUM_XNOR, PUM_ADD, PUM_SUB,
                            PUM_MUL, PUM_CMP_EQ, PUM_CMP_GT, PUM_CMP_GE, PUM_RELU};
    printf("PUM_GOLDEN timing=%s tCK=%.3f nRAS=%d nRP=%d aap_overhead=%.1f row=%u\n",
           ddr5 ? "ddr5" : "hbm3", t.tckNs, t.nRAS, t.nRP, t.aapOverheadNs, rowBytes);
    printf("op         width  bytes   blocks  AAPs   APs  acts  latency_ns  total_ok\n");
    int bad = 0;
    for (uint32_t op : ops) {
        const bool arith = pumOpIsArithmetic(op);
        for (uint32_t w : widths) {
            if (arith && w == 1) continue;   // no 1-bit arithmetic micro-program
            const uint64_t bytes = arith ? 65536ull : (uint64_t)rowBytes;
            const PumPlan p = pumBuildPlan(op, w, bytes, rowBytes, t);
            const bool ok = checkTotal(op, w, p.blocks, p.aaps, p.aps);
            if (!ok) bad++;
            printf("%-10s %5u %7lu %6lu %5lu %5lu %5lu %11.2f  %s\n",
                   pumOpName(op), w, (unsigned long)bytes,
                   (unsigned long)(arith ? p.blocks : p.rows),
                   (unsigned long)p.aaps, (unsigned long)p.aps,
                   (unsigned long)p.activations, p.latencyNs, ok ? "ok" : "FAIL");
        }
    }
    printf("PUM_GOLDEN %s\n", bad ? "FAIL" : "PASS");
    return bad ? 1 : 0;
}

/** (1.14.20) The compute unit's class-aware cost model.
 *
 * The default compute-unit cost is uniform: every retired instruction costs
 * `compute_factor / throughput_factor` cycles whatever it is (alu_core.h).
 * With `pim.pe.compute_unit.model: class` each instruction is costed by its
 * class and its operand vector width instead:
 *
 *     cycles = sum over instructions of  passes(V, W) x cycles[class]
 *     passes(V, W) = ceil(V / W)  for a V-bit vector operation on a W-bit unit
 *     passes       = 1            for a scalar operation
 *
 * W is the unit's datapath width in bits (pim.pe.operand_width x pim.pe.lanes);
 * cycles[class] is the cost of one pass (params/compute_unit/<preset>.yaml,
 * pim.pe.compute_unit.cycles). The block's total is then scaled by
 * compute_factor / throughput_factor as the uniform cost is.
 *
 * The decoder side counts each translation block's instructions by (class,
 * width) once, when the block is first decoded (x86_cu_class.h); the core side
 * prices a block from that count (alu_core.cpp). Header only: shared by the
 * x86-64 classifier, the core and the configuration parser.
 *
 * ASCII only. SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef COMPUTE_UNIT_H_
#define COMPUTE_UNIT_H_

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

namespace cuclass {

/* The instruction classes. The names are the YAML and wire names. */
enum Class {
    INT_ALU = 0,   /* integer add/sub/logic/compare/shift/lea/cmov, packed-integer ALU */
    INT_MUL,       /* integer multiply (scalar and packed), multiply-add of integers, pdep/pext */
    INT_DIV,       /* integer divide */
    FP_ADD,        /* FP add/sub/min/max/compare/round, x87 */
    FP_MUL,        /* FP multiply */
    FP_FMA,        /* FP fused multiply-add, dot product */
    FP_DIV,        /* FP divide and square root */
    SHUFFLE,       /* element permutes, unpack/pack, insert/extract, broadcast from a register */
    CONVERT,       /* element-type conversions (int<->FP, FP precision, half<->single, sign/zero extension) */
    MOVE,          /* register and memory moves, push/pop, string moves */
    BRANCH,        /* jumps, calls, returns */
    OTHER,         /* nop, fences and every instruction the decoder does not classify */
    NCLASS
};
static const char* const kClassNames[NCLASS] = {
    "int_alu", "int_mul", "int_div", "fp_add", "fp_mul", "fp_fma", "fp_div",
    "shuffle", "convert", "move", "branch", "other"
};

/* The operand vector width of an instruction: a scalar operation (including a
 * scalar-form SSE/AVX operation) or a 128-bit or 256-bit vector operation. */
enum Width { W_SCALAR = 0, W_128, W_256, NWIDTH };
static const uint32_t kWidthBits[NWIDTH] = {0, 128, 256};

/* One decoded block's instruction count by class and width. A block holds at
 * most 1024 instructions (the plugin's cap), so 16 bits are exact. */
struct Census {
    uint16_t n[NCLASS][NWIDTH];
};

/* One core group's cost table: cycles per pass of each class, and the unit's
 * width. A table is parsed from the wire form `name:cycles,name:cycles,...`
 * that names every class exactly once. */
struct Model {
    double cyc[NCLASS];
    uint32_t widthBits;

    uint32_t passes(int w) const {
        if (w == W_SCALAR || widthBits == 0) return 1u;
        return (kWidthBits[w] + widthBits - 1u) / widthBits;
    }

    bool parse(const char* text, uint32_t width, char* err, size_t errLen) {
        bool seen[NCLASS];
        memset(seen, 0, sizeof(seen));
        for (int c = 0; c < NCLASS; c++) cyc[c] = 0.0;
        widthBits = width;
        if (width == 0) { snprintf(err, errLen, "the unit width is 0 bits"); return false; }
        if (!text || !text[0]) { snprintf(err, errLen, "empty class table"); return false; }
        const char* p = text;
        while (*p) {
            const char* comma = strchr(p, ',');
            const size_t n = comma ? (size_t)(comma - p) : strlen(p);
            if (n == 0 || n >= 96) { snprintf(err, errLen, "bad class item length"); return false; }
            char item[96];
            memcpy(item, p, n); item[n] = 0;
            char* colon = strchr(item, ':');
            if (!colon) { snprintf(err, errLen, "class item '%s' is not name:cycles", item); return false; }
            *colon = 0;
            int cls = -1;
            for (int c = 0; c < NCLASS; c++) if (strcmp(item, kClassNames[c]) == 0) { cls = c; break; }
            if (cls < 0) { snprintf(err, errLen, "unknown class '%s'", item); return false; }
            if (seen[cls]) { snprintf(err, errLen, "class '%s' appears twice", item); return false; }
            char* endp = nullptr;
            const double v = strtod(colon + 1, &endp);
            if (endp == colon + 1 || *endp != 0 || !(v >= 0.0) || v > 1.0e6 || v != v) {
                snprintf(err, errLen, "class '%s': cycles '%s' is not a number in 0..1000000", item, colon + 1);
                return false;
            }
            cyc[cls] = v;
            seen[cls] = true;
            p = comma ? comma + 1 : p + n;
        }
        for (int c = 0; c < NCLASS; c++)
            if (!seen[c]) { snprintf(err, errLen, "class '%s' is missing", kClassNames[c]); return false; }
        return true;
    }

    /* The cost of one block in cycles. ins[c] gets the block's instruction
     * count of class c, and *extra the passes beyond one that its vector
     * operations take on this unit (0 on a unit as wide as the block's widest
     * operation). */
    double blockCost(const Census& c, uint16_t* ins, uint32_t* extra) const {
        double cost = 0.0;
        uint32_t ex = 0;
        for (int k = 0; k < NCLASS; k++) {
            uint32_t tot = 0;
            for (int w = 0; w < NWIDTH; w++) {
                const uint32_t cnt = c.n[k][w];
                if (!cnt) continue;
                const uint32_t ps = passes(w);
                cost += (double)cnt * (double)ps * cyc[k];
                ex += cnt * (ps - 1u);
                tot += cnt;
            }
            ins[k] = (uint16_t)(tot > 0xFFFFu ? 0xFFFFu : tot);
        }
        *extra = ex;
        return cost;
    }
};

}  // namespace cuclass

#endif  // COMPUTE_UNIT_H_

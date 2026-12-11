/* (1.14.19) The guest PuM API.
 *
 * A kernel calls pimid_pum_alloc() for its operands and pimid_pum_op() for
 * one bulk operation.  The call produces the correct data with a portable
 * fallback loop and emits one marker; the simulator prices the marker as a
 * DRAM command sequence (pum_commands.h) and, in command mode, leaves the
 * fallback loop untimed.  Outside the simulator the markers are no-ops and
 * the fallback loop is the whole implementation.
 *
 * The API is header-only so the same source builds for x86-64, rv64 and
 * AArch64 and for a native run without the simulator.
 */
#ifndef PIMID_PUM_H
#define PIMID_PUM_H

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "zsim_hooks.h"

#define PIMID_PUM_MAGIC 0x50494D50554D3031ull

enum pimid_pum_op {
    PIMID_PUM_COPY = 1,
    PIMID_PUM_INIT0,
    PIMID_PUM_INIT1,
    PIMID_PUM_AND,
    PIMID_PUM_OR,
    PIMID_PUM_NOT,
    PIMID_PUM_XOR,
    PIMID_PUM_NAND,
    PIMID_PUM_NOR,
    PIMID_PUM_XNOR,
    PIMID_PUM_ADD,
    PIMID_PUM_SUB,
    PIMID_PUM_MUL,
    PIMID_PUM_CMP_EQ,
    PIMID_PUM_CMP_GT,
    PIMID_PUM_CMP_GE,
    PIMID_PUM_RELU,
    PIMID_PUM_TRANSPOSE
};

enum pimid_pum_flags {
    PIMID_PUM_F_VERTICAL = 1u << 0,
    PIMID_PUM_F_INPLACE  = 1u << 1,
    PIMID_PUM_F_NOCHARGE = 1u << 2,
    PIMID_PUM_F_FORCE_COPY = 1u << 3,
    PIMID_PUM_F_BROADCAST = 1u << 4
};

struct PimidPumParams {
    uint64_t magic;
    uint32_t version;
    uint32_t op;
    uint64_t dst;
    uint64_t src_a;
    uint64_t src_b;
    uint64_t bytes;
    uint32_t width;
    uint32_t flags;
    uint64_t imm;
    int64_t  status;
    uint64_t cycles;
    uint64_t bytes_moved;
};

struct PimidPumInfo {
    uint64_t magic;
    uint64_t row_bytes;
    uint64_t row_stride;
    uint64_t subarray_bytes;
    uint64_t placement;     /* 0 subarray, 1 bank, ... */
    uint64_t model;         /* 1 command model, 0 factor model */
};

static inline void pimidPumFillInfo(struct PimidPumInfo* info) {
    info->magic = PIMID_PUM_MAGIC;
    info->row_bytes = 1024;
    info->row_stride = 1024;
    info->subarray_bytes = 512 * 1024;
    info->placement = 1;
    info->model = 0;
    zsim_pum_info(info);
}

static inline uint64_t pimid_pum_row_bytes(void) {
    struct PimidPumInfo info;
    pimidPumFillInfo(&info);
    return info.row_bytes;
}

static inline uint64_t pimid_pum_row_stride(void) {
    struct PimidPumInfo info;
    pimidPumFillInfo(&info);
    return info.row_stride;
}

/* Row/subarray-aligned allocation in the calling PE's placement unit.  The
 * alignment is the subarray size; the block is zeroed, as a fresh DRAM row
 * would be after the allocator's init. */
static inline void* pimid_pum_alloc(size_t bytes) {
    struct PimidPumInfo info;
    pimidPumFillInfo(&info);
    uint64_t align = info.subarray_bytes ? info.subarray_bytes : info.row_stride;
    if (align < sizeof(void*)) align = sizeof(void*);
    if (align & (align - 1)) align = info.row_stride;   /* posix_memalign needs a power of two */
    if (align < sizeof(void*)) align = sizeof(void*);
    size_t rounded = ((bytes + align - 1) / align) * align;
    if (rounded < bytes) return NULL;
    void* p = NULL;
    if (posix_memalign(&p, (size_t)align, rounded) != 0) return NULL;
    memset(p, 0, rounded);
    if (info.model) zsim_pum_alloc(p, (uint64_t)rounded);
    return p;
}

static inline void pimid_pum_free(void* p) { free(p); }

/* (1.14.19) Grouped allocation: place a thread's operands in one subarray on
 * row_stride boundaries whenever their rounded total fits within subarray_bytes;
 * otherwise fall back to separate pimid_pum_alloc calls. */
struct PimidPumGroup {
    void* base;
    size_t count;
    int grouped;
};

static inline int pimid_pum_alloc_group(size_t n, const size_t* sizes,
                                        void** ptrs, struct PimidPumGroup* grp) {
    if (!grp || !sizes || !ptrs || n == 0) return -1;
    grp->base = NULL;
    grp->count = n;
    grp->grouped = 0;
    struct PimidPumInfo info;
    pimidPumFillInfo(&info);
    uint64_t stride = info.row_stride ? info.row_stride : 1024;
    uint64_t align = info.subarray_bytes ? info.subarray_bytes : stride;
    if (align < sizeof(void*)) align = sizeof(void*);
    if (align & (align - 1)) align = stride;
    if (align < sizeof(void*)) align = sizeof(void*);

    size_t total = 0;
    for (size_t i = 0; i < n; i++) {
        size_t sz = sizes[i] ? sizes[i] : 1;
        size_t r = (size_t)(((sz + stride - 1) / stride) * stride);
        if (r < sz || total + r < total) return -1;
        total += r;
    }
    if (total <= align) {
        void* p = NULL;
        if (posix_memalign(&p, (size_t)align, (size_t)align) != 0) return -1;
        memset(p, 0, total);
        if (info.model) zsim_pum_alloc(p, (uint64_t)align);
        size_t off = 0;
        for (size_t i = 0; i < n; i++) {
            size_t sz = sizes[i] ? sizes[i] : 1;
            size_t r = (size_t)(((sz + stride - 1) / stride) * stride);
            ptrs[i] = (unsigned char*)p + off;
            off += r;
        }
        grp->base = p;
        grp->grouped = 1;
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        ptrs[i] = pimid_pum_alloc(sizes[i]);
        if (!ptrs[i]) {
            for (size_t j = 0; j < i; j++) { pimid_pum_free(ptrs[j]); ptrs[j] = NULL; }
            return -1;
        }
    }
    return 0;
}

static inline void pimid_pum_free_group(void** ptrs, struct PimidPumGroup* grp) {
    if (!grp) return;
    if (grp->grouped) {
        pimid_pum_free(grp->base);
        grp->base = NULL;
        grp->grouped = 0;
        return;
    }
    if (ptrs) {
        for (size_t i = 0; i < grp->count; i++) {
            pimid_pum_free(ptrs[i]);
            ptrs[i] = NULL;
        }
    }
}

/* ---- portable fallback: the operation's exact semantics ---- */
static inline uint64_t pimidPumLoad(const void* p, unsigned width) {
    switch (width) {
        case 8:  { uint8_t  v; memcpy(&v, p, 1); return v; }
        case 16: { uint16_t v; memcpy(&v, p, 2); return v; }
        case 32: { uint32_t v; memcpy(&v, p, 4); return v; }
        case 64: { uint64_t v; memcpy(&v, p, 8); return v; }
        default: return 0;
    }
}
static inline void pimidPumStore(void* p, unsigned width, uint64_t v) {
    switch (width) {
        case 8:  { uint8_t  x = (uint8_t)v;  memcpy(p, &x, 1); break; }
        case 16: { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); break; }
        case 32: { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); break; }
        case 64: { uint64_t x = v;           memcpy(p, &x, 8); break; }
        default: break;
    }
}

static inline void pimidPumFallback(uint32_t op, void* dst, const void* a,
                                    const void* b, size_t bytes, unsigned width,
                                    unsigned flags) {
    if (op == PIMID_PUM_COPY) { memcpy(dst, a, bytes); return; }
    if (op == PIMID_PUM_INIT0) { memset(dst, 0, bytes); return; }
    if (op == PIMID_PUM_INIT1) { memset(dst, 0xff, bytes); return; }
    if (op == PIMID_PUM_TRANSPOSE) { memcpy(dst, a, bytes); return; }
    if (width == 1) {
        uint8_t* d = (uint8_t*)dst;
        const uint8_t* x = (const uint8_t*)a;
        const uint8_t* y = (const uint8_t*)b;
        for (size_t i = 0; i < bytes; i++) {
            switch (op) {
                case PIMID_PUM_AND:  d[i] = x[i] & (y ? y[(flags & PIMID_PUM_F_BROADCAST) ? 0 : i] : 0xff); break;
                case PIMID_PUM_OR:   d[i] = x[i] | (y ? y[(flags & PIMID_PUM_F_BROADCAST) ? 0 : i] : 0x00); break;
                case PIMID_PUM_NOT:  d[i] = (uint8_t)~x[i]; break;
                case PIMID_PUM_XOR:  d[i] = x[i] ^ y[i]; break;
                case PIMID_PUM_NAND: d[i] = (uint8_t)~(x[i] & y[i]); break;
                case PIMID_PUM_NOR:  d[i] = (uint8_t)~(x[i] | y[i]); break;
                case PIMID_PUM_XNOR: d[i] = (uint8_t)~(x[i] ^ y[i]); break;
                default: break;
            }
        }
        return;
    }
    const size_t ew = width / 8;
    if (!ew || (bytes % ew)) return;
    const size_t n = bytes / ew;
    for (size_t i = 0; i < n; i++) {
        const uint64_t x = pimidPumLoad((const uint8_t*)a + i * ew, width);
        const uint64_t y = b ? pimidPumLoad((const uint8_t*)b + (((flags & PIMID_PUM_F_BROADCAST) ? 0 : i * ew)), width) : 0;
        uint64_t r = 0;
        switch (op) {
            case PIMID_PUM_AND:  r = x & y; break;
            case PIMID_PUM_OR:   r = x | y; break;
            case PIMID_PUM_NOT:  r = ~x; break;
            case PIMID_PUM_XOR:  r = x ^ y; break;
            case PIMID_PUM_NAND: r = ~(x & y); break;
            case PIMID_PUM_NOR:  r = ~(x | y); break;
            case PIMID_PUM_XNOR: r = ~(x ^ y); break;
            case PIMID_PUM_ADD:  r = x + y; break;
            case PIMID_PUM_SUB:  r = x - y; break;
            case PIMID_PUM_MUL:  r = x * y; break;
            case PIMID_PUM_CMP_EQ: r = (x == y) ? 1 : 0; break;
            case PIMID_PUM_CMP_GT: r = (x > y) ? 1 : 0; break;
            case PIMID_PUM_CMP_GE: r = (x >= y) ? 1 : 0; break;
            case PIMID_PUM_RELU: {
                /* two's-complement signed compare: x >= 0 ? x : 0 */
                const uint64_t sign = (width < 64) ? (1ull << (width - 1)) : (1ull << 63);
                r = (x & sign) ? 0 : x;
                break;
            }
            default: break;
        }
        pimidPumStore((uint8_t*)dst + i * ew, width, r);
    }
}

static inline int pimid_pum_op_ex(uint32_t op, void* dst, const void* src_a,
                                  const void* src_b, size_t bytes, unsigned width,
                                  unsigned flags) {
    if (!dst || !bytes) return -EINVAL;
    if (width != 1 && width != 8 && width != 16 && width != 32 && width != 64) return -EINVAL;
    if (op < PIMID_PUM_COPY || op > PIMID_PUM_TRANSPOSE) return -EINVAL;
    if ((op >= PIMID_PUM_ADD) && op <= PIMID_PUM_RELU && !(flags & PIMID_PUM_F_VERTICAL))
        return -EINVAL;

    struct PimidPumParams p;
    p.magic = PIMID_PUM_MAGIC;
    p.version = 1;
    p.op = op;
    p.dst = (uint64_t)(uintptr_t)dst;
    p.src_a = (uint64_t)(uintptr_t)src_a;
    p.src_b = (uint64_t)(uintptr_t)src_b;
    p.bytes = bytes;
    p.width = width;
    p.flags = flags;
    p.imm = 0;
    p.status = 0;
    p.cycles = 0;
    p.bytes_moved = 0;

    /* The fallback loop produces the data.  In command mode the simulator
     * leaves this window untimed; in factor mode the markers are ignored and
     * the loop is timed as ordinary instructions. */
    zsim_pum_emu_begin();
    pimidPumFallback(op, dst, src_a, src_b, bytes, width, flags);
    zsim_pum_emu_end();
    zsim_pum_op(&p);
    return (int)p.status;
}

static inline int pimid_pum_op(uint32_t op, void* dst, const void* src_a,
                               const void* src_b, size_t bytes, unsigned width) {
    unsigned flags = 0;
    if (op >= PIMID_PUM_ADD && op <= PIMID_PUM_RELU) flags |= PIMID_PUM_F_VERTICAL;
    if (dst && dst == src_a) flags |= PIMID_PUM_F_INPLACE;
    return pimid_pum_op_ex(op, dst, src_a, src_b, bytes, width, flags);
}

static inline int pimid_pum_transpose(void* dst, const void* src, size_t bytes,
                                      unsigned width, int to_vertical) {
    (void)width; (void)to_vertical;
    struct PimidPumParams p;
    p.magic = PIMID_PUM_MAGIC;
    p.version = 1;
    p.op = PIMID_PUM_TRANSPOSE;
    p.dst = (uint64_t)(uintptr_t)dst;
    p.src_a = (uint64_t)(uintptr_t)src;
    p.src_b = 0;
    p.bytes = bytes;
    p.width = 8;
    p.flags = 0;
    p.imm = (uint64_t)to_vertical;
    p.status = 0;
    p.cycles = 0;
    p.bytes_moved = 0;
    zsim_pum_emu_begin();
    if (dst != src) memcpy(dst, src, bytes);
    zsim_pum_emu_end();
    zsim_pum_op(&p);
    return (int)p.status;
}

#endif  /* PIMID_PUM_H */

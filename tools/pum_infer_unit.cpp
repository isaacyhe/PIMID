/* (1.14.21) pum_infer_unit.cpp -- the PuM-inference detector's logic on synthetic
 * loops, with no simulator: g++ -O2 -std=c++17 -I external/zsim/src
 * tools/pum_infer_unit.cpp -o pum_infer_unit && ./pum_infer_unit
 * Each case feeds the stream of block, load and store calls a loop of the named
 * shape produces, then checks what the detector reports. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "pum_infer_core.h"

using namespace pimid;
using namespace pimid::infer;

static const uint64_t kBase = 0x10000000ull;

struct Mem {
    std::vector<uint8_t> v;
    explicit Mem(size_t n) : v(n, 0) {}
    uint8_t* at(uint64_t addr) { return v.data() + (addr - kBase); }
    bool read(uint64_t addr, void* buf, size_t n) {
        if (addr < kBase || addr + n > kBase + v.size()) return false;
        memcpy(buf, at(addr), n);
        return true;
    }
};

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, ...) do { if (cond) { g_pass++; } else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static PeDetector make(Mem& m, uint64_t minBytes = 1024) {
    PeDetector d;
    Params p;
    p.minBytes = minBytes;
    d.configure(0, p, [&m](uint64_t a, void* b, size_t n) { return m.read(a, b, n); });
    d.reset();
    return d;
}

/* one iteration of a loop body: its block, its loads, its stores, and some stack traffic */
static void iter(PeDetector& d, uint64_t blk, std::vector<uint64_t> loads, std::vector<uint64_t> stores,
                 uint32_t instrs, bool stack = true) {
    d.block(blk, instrs, instrs - loads.size() - stores.size() - 2, 0, 0, 1, (uint32_t)loads.size(), (uint32_t)stores.size());
    for (uint64_t a : loads) d.access(false, a);
    for (uint64_t a : stores) d.access(true, a);
    if (stack) d.access(false, 0x7ffff000ull);   /* an invariant load, as a spilled variable */
}

static const Candidate* one(const PeDetector& d, size_t n = 1) {
    return d.found().size() == n ? &d.found()[n - 1] : nullptr;
}

template <typename T>
static void fillRamp(Mem& m, uint64_t addr, size_t n, std::function<T(size_t)> f) {
    for (size_t i = 0; i < n; i++) { T v = f(i); memcpy(m.at(addr + i * sizeof(T)), &v, sizeof(T)); }
}

template <typename T>
static T rd(Mem& m, uint64_t addr, size_t i) { T v; memcpy(&v, m.at(addr + i * sizeof(T)), sizeof(T)); return v; }

/* c[i] = f(a[i], b[i]) over n elements of type T, a at kBase, b and c at 1 MiB steps */
template <typename T>
static PeDetector binaryLoop(Mem& m, size_t n, std::function<T(T, T)> f, std::function<T(size_t)> fa,
                             std::function<T(size_t)> fb, bool swapOrderOfLoads = false) {
    const uint64_t A = kBase, B = kBase + (1 << 20), C = kBase + (2 << 20);
    fillRamp<T>(m, A, n, fa);
    fillRamp<T>(m, B, n, fb);
    for (size_t i = 0; i < n; i++) { T v = f(rd<T>(m, A, i), rd<T>(m, B, i)); memcpy(m.at(C + i * sizeof(T)), &v, sizeof(T)); }
    PeDetector d = make(m);
    for (size_t i = 0; i < n; i++) {
        std::vector<uint64_t> ld;
        if (!swapOrderOfLoads) { ld.push_back(A + i * sizeof(T)); ld.push_back(B + i * sizeof(T)); }
        else { ld.push_back(B + i * sizeof(T)); ld.push_back(A + i * sizeof(T)); }
        iter(d, 0x401200, ld, {C + i * sizeof(T)}, 7);
    }
    d.flush();
    return d;
}

int main() {
    /* 1. add, 32 bit, the vector_add shape: a = i, b = N - i */
    {
        Mem m(4 << 20);
        const size_t N = 8192;
        PeDetector d = binaryLoop<int32_t>(m, N, [](int32_t x, int32_t y) { return x + y; },
                                           [](size_t i) { return (int32_t)i; }, [](size_t i) { return (int32_t)(N - i); });
        const Candidate* c = one(d);
        CHECK(c && c->op == PUM_ADD && c->width == 32 && c->bytes == N * 4 && c->op2 == 0 && !c->swapped,
              "add32: %zu found, op %u width %u bytes %lu", d.found().size(), c ? c->op : 0, c ? c->width : 0, c ? (unsigned long)c->bytes : 0);
        CHECK(c && c->blk == 0x401200 && c->a.lo == kBase && c->b.lo == kBase + (1 << 20) && c->dst.lo == kBase + (2 << 20),
              "add32 operands");
        CHECK(c && c->mix.nLoad == 2 && c->mix.nStore == 1, "add32 mix per element: %lu loads %lu stores", c ? (unsigned long)c->mix.nLoad : 0, c ? (unsigned long)c->mix.nStore : 0);
    }
    /* 2. subtract, the loads in the other order: b - a is reported with the operands in API order */
    {
        Mem m(4 << 20);
        const size_t N = 4096;
        PeDetector d = binaryLoop<int32_t>(m, N, [](int32_t x, int32_t y) { return x - y; },
                                           [](size_t i) { return (int32_t)(i * 7 + 3); }, [](size_t i) { return (int32_t)(i * 3 + 1); });
        const Candidate* c = one(d);
        CHECK(c && c->op == PUM_SUB && c->width == 32 && !c->swapped, "sub32 found %zu", d.found().size());
        PeDetector d2 = binaryLoop<int32_t>(m, N, [](int32_t x, int32_t y) { return y - x; },
                                            [](size_t i) { return (int32_t)(i * 7 + 3); }, [](size_t i) { return (int32_t)(i * 3 + 1); });
        const Candidate* c2 = one(d2);
        CHECK(c2 && c2->op == PUM_SUB && c2->swapped && c2->a.lo == kBase + (1 << 20), "sub32 swapped: %zu found", d2.found().size());
    }
    /* 3. bitwise at 8 bits and 64 bits, mul at 16, compare at 8 */
    {
        Mem m(4 << 20);
        auto fa = [](size_t i) { return (uint8_t)(i * 37 + 11); };
        auto fb = [](size_t i) { return (uint8_t)(i * 53 + 7); };
        struct { const char* nm; uint32_t op; std::function<uint8_t(uint8_t, uint8_t)> f; } tc[] = {
            {"and", PUM_AND, [](uint8_t x, uint8_t y) { return (uint8_t)(x & y); }},
            {"or", PUM_OR, [](uint8_t x, uint8_t y) { return (uint8_t)(x | y); }},
            {"xor", PUM_XOR, [](uint8_t x, uint8_t y) { return (uint8_t)(x ^ y); }},
            {"nand", PUM_NAND, [](uint8_t x, uint8_t y) { return (uint8_t)~(x & y); }},
            {"nor", PUM_NOR, [](uint8_t x, uint8_t y) { return (uint8_t)~(x | y); }},
            {"xnor", PUM_XNOR, [](uint8_t x, uint8_t y) { return (uint8_t)~(x ^ y); }},
            {"cmp_gt", PUM_CMP_GT, [](uint8_t x, uint8_t y) { return (uint8_t)(x > y); }},
            {"cmp_ge", PUM_CMP_GE, [](uint8_t x, uint8_t y) { return (uint8_t)(x >= y); }},
            {"cmp_eq", PUM_CMP_EQ, [](uint8_t x, uint8_t y) { return (uint8_t)(x == y); }},
        };
        for (auto& t : tc) {
            PeDetector d = binaryLoop<uint8_t>(m, 65536, t.f, fa, fb);
            const Candidate* c = one(d);
            const bool inAlso = c && c->also.find(pumOpName(t.op)) != std::string::npos;   /* cmp_gt and cmp_ge differ only where a == b */
            CHECK(c && (c->op == t.op || inAlso) && c->width == 8 && c->bytes == 65536, "%s8: %zu found op %u", t.nm, d.found().size(), c ? c->op : 0);
        }
        PeDetector dm = binaryLoop<uint16_t>(m, 32768, [](uint16_t x, uint16_t y) { return (uint16_t)(x * y); },
                                             [](size_t i) { return (uint16_t)(i * 37 + 11); }, [](size_t i) { return (uint16_t)(i * 53 + 7); });
        const Candidate* cm = one(dm);
        CHECK(cm && cm->op == PUM_MUL && cm->width == 16 && cm->bytes == 65536, "mul16 %zu", dm.found().size());
        PeDetector dx = binaryLoop<uint64_t>(m, 8192, [](uint64_t x, uint64_t y) { return x ^ y; },
                                             [](size_t i) { return (uint64_t)i * 0x9E3779B97F4A7C15ull; }, [](size_t i) { return (uint64_t)i * 0xBF58476D1CE4E5B9ull + 5; });
        const Candidate* cx = one(dx);
        CHECK(cx && cx->op == PUM_XOR && cx->width == 64 && std::string(cx->cls) == "bitwise" && cx->widthAny, "xor64 %zu", dx.found().size());
    }
    /* 4. unary: not, relu, a scalar operand */
    {
        Mem m(4 << 20);
        const size_t N = 4096;
        const uint64_t A = kBase, C = kBase + (2 << 20);
        fillRamp<int32_t>(m, A, N, [](size_t i) { return (int32_t)((int)i * 37 - 70000); });
        struct { const char* nm; uint32_t op; std::function<int32_t(int32_t)> f; } tc[] = {
            {"not", PUM_NOT, [](int32_t x) { return ~x; }},
            {"relu", PUM_RELU, [](int32_t x) { return x < 0 ? 0 : x; }},
            {"add_k", PUM_ADD, [](int32_t x) { return x + 1000; }},
            {"xor_k", PUM_XOR, [](int32_t x) { return x ^ 0x5a5a; }},
            {"mul_k", PUM_MUL, [](int32_t x) { return x * 5; }},
        };
        for (auto& t : tc) {
            for (size_t i = 0; i < N; i++) { int32_t v = t.f(rd<int32_t>(m, A, i)); memcpy(m.at(C + i * 4), &v, 4); }
            PeDetector d = make(m);
            for (size_t i = 0; i < N; i++) iter(d, 0x401300, {A + i * 4}, {C + i * 4}, 5);
            d.flush();
            const Candidate* c = one(d);
            CHECK(c && c->op == t.op && c->width == 32, "%s: %zu found op %u", t.nm, d.found().size(), c ? c->op : 0);
        }
    }
    /* 5. copy, unrolled by four with 8-byte elements; vector accesses of 32 bytes */
    {
        Mem m(4 << 20);
        const size_t N = 16384;
        const uint64_t A = kBase, C = kBase + (2 << 20);
        fillRamp<uint64_t>(m, A, N, [](size_t i) { return (uint64_t)i * 0x1234567ull + 99; });
        memcpy(m.at(C), m.at(A), N * 8);
        PeDetector d = make(m);
        for (size_t i = 0; i < N; i += 4)
            iter(d, 0x402000, {A + i * 8, A + i * 8 + 8, A + i * 8 + 16, A + i * 8 + 24}, {C + i * 8, C + i * 8 + 8, C + i * 8 + 16, C + i * 8 + 24}, 12);
        d.flush();
        const Candidate* c = one(d);
        CHECK(c && c->op == PUM_COPY && std::string(c->cls) == "copy" && c->bytes == N * 8, "copy unrolled: %zu found", d.found().size());
        PeDetector d2 = make(m);
        for (size_t i = 0; i < N * 8; i += 128)
            iter(d2, 0x402100, {A + i, A + i + 32, A + i + 64, A + i + 96}, {C + i, C + i + 32, C + i + 64, C + i + 96}, 10);
        d2.flush();
        const Candidate* c2 = one(d2);
        CHECK(c2 && c2->op == PUM_COPY && c2->bytes == N * 8, "copy vector: %zu found", d2.found().size());
    }
    /* 5b. a library copy: the loop covers the middle, the head and the tail are separate accesses, and a REP-style copy
     * shows one access per line, the first at an address inside its line */
    {
        Mem m(4 << 20);
        const size_t n = 65536;
        const uint64_t S = kBase + 0x400 + 0x10, D = kBase + (1 << 20) + 0x30;
        fillRamp<uint8_t>(m, S, n, [](size_t i) { return (uint8_t)(i * 37 + 11); });
        memcpy(m.at(D), m.at(S), n);
        /* the head and tail vectors are loaded first, the loop runs on the middle, the head and tail are stored last */
        PeDetector d = make(m);
        for (size_t o = 0; o < 128; o += 32) d.access(false, S + o);
        for (size_t o = n - 128; o < n; o += 32) d.access(false, S + o);
        for (size_t o = 128; o < n - 128; o += 128)
            iter(d, 0x405000, {S + o, S + o + 32, S + o + 64, S + o + 96}, {D + o, D + o + 32, D + o + 64, D + o + 96}, 10);
        for (size_t o = 0; o < 128; o += 32) d.access(true, D + o);
        for (size_t o = n - 128; o < n; o += 32) d.access(true, D + o);
        d.flush();
        const Candidate* c = one(d);
        CHECK(c && c->op == PUM_COPY && c->bytes + 64 >= n && c->bytes <= n + 64 && c->dst.lo == D && c->a.lo == S, "library copy: %zu found, bytes %lu dst+%ld src+%ld", d.found().size(), c ? (unsigned long)c->bytes : 0, c ? (long)(c->dst.lo - D) : 0, c ? (long)(c->a.lo - S) : 0);
        /* REP-style: one access per line, the first inside its line, source and destination at different line offsets */
        PeDetector r = make(m);
        r.access(false, S); r.access(true, D);
        for (uint64_t a = (S & ~63ull) + 64, b = (D & ~63ull) + 64; a < S + n; a += 64, b += 64) { iter(r, 0x405100, {a}, {b}, 3, false); }
        r.flush();
        const Candidate* cr = one(r);
        CHECK(cr && cr->op == PUM_COPY && cr->bytes + 128 >= n && cr->bytes <= n + 128, "rep copy: %zu found, bytes %lu", r.found().size(), cr ? (unsigned long)cr->bytes : 0);
        /* a vector fill with its head stored apart */
        memset(m.at(D), 0, n);
        PeDetector z = make(m);
        for (size_t o = 128; o < n - 128; o += 128) iter(z, 0x405200, {}, {D + o, D + o + 32, D + o + 64, D + o + 96}, 6);
        for (size_t o = 0; o < 128; o += 32) z.access(true, D + o);
        for (size_t o = n - 128; o < n; o += 32) z.access(true, D + o);
        z.flush();
        const Candidate* cz = one(z);
        CHECK(cz && cz->op == PUM_INIT0 && cz->bytes + 192 >= n && cz->bytes <= n, "library fill: %zu found, bytes %lu dst+%ld", z.found().size(), cz ? (unsigned long)cz->bytes : 0, cz ? (long)(cz->dst.lo - D) : 0);
    }
    /* 5c. a copy into vb, then vc = va + vb, in one subarray with the buffers back to back: the add's first store is at the
     * address the copy's store stream would continue at, and it must not join it */
    {
        Mem m(4 << 20);
        const size_t N = 8192;
        const uint64_t X = kBase + 0x1000, VA = X, VB = X + N * 4, VC = X + 2 * N * 4, SRC = kBase + (2 << 20);
        fillRamp<int32_t>(m, VA, N, [](size_t i) { return (int32_t)i; });
        fillRamp<int32_t>(m, SRC, N, [](size_t i) { return (int32_t)(i * 3 + 1); });
        memcpy(m.at(VB), m.at(SRC), N * 4);
        for (size_t i = 0; i < N; i++) { int32_t v = rd<int32_t>(m, VA, i) + rd<int32_t>(m, VB, i); memcpy(m.at(VC + i * 4), &v, 4); }
        PeDetector d = make(m);
        for (size_t i = 0; i < N; i++) iter(d, 0x406000, {SRC + i * 4}, {VB + i * 4}, 5);
        for (size_t i = 0; i < N; i++) iter(d, 0x406100, {VA + i * 4, VB + i * 4}, {VC + i * 4}, 7);
        d.flush();
        CHECK(d.found().size() == 2 && d.found()[0].op == PUM_COPY && d.found()[1].op == PUM_ADD && d.found()[1].bytes == N * 4,
              "back-to-back buffers: %zu found", d.found().size());
    }
    /* 6. fills: zero, ones, a byte, a word; a ramp is not a fill */
    {
        Mem m(4 << 20);
        const uint64_t C = kBase + (2 << 20);
        struct { const char* nm; uint8_t byte; uint32_t op; } tc[] = {{"init0", 0, PUM_INIT0}, {"init1", 0xff, PUM_INIT1}, {"init_5a", 0x5a, 0}};
        for (auto& t : tc) {
            memset(m.at(C), t.byte, 32768);
            PeDetector d = make(m);
            for (size_t i = 0; i < 32768; i += 32) iter(d, 0x402200, {}, {C + i}, 4);
            d.flush();
            const Candidate* c = one(d);
            CHECK(c && std::string(c->cls) == "init" && c->op == t.op && c->bytes == 32768, "%s: %zu found", t.nm, d.found().size());
        }
        fillRamp<int32_t>(m, C, 8192, [](size_t) { return (int32_t)-1; });
        PeDetector dw = make(m);
        for (size_t i = 0; i < 8192; i++) iter(dw, 0x402300, {}, {C + i * 4}, 4);
        dw.flush();
        const Candidate* cw = one(dw);
        CHECK(cw && cw->op == PUM_INIT1 && cw->bytes == 32768, "dist = -1: %zu found", dw.found().size());
        fillRamp<int32_t>(m, C, 8192, [](size_t i) { return (int32_t)i; });
        PeDetector dr = make(m);
        for (size_t i = 0; i < 8192; i++) iter(dr, 0x402300, {}, {C + i * 4}, 4);
        dr.flush();
        CHECK(dr.found().empty(), "a ramp store is not a fill: %zu found", dr.found().size());
        fillRamp<int32_t>(m, C, 8192, [](size_t) { return (int32_t)7; });
        PeDetector dc = make(m);
        for (size_t i = 0; i < 8192; i++) iter(dc, 0x402300, {}, {C + i * 4}, 4);
        dc.flush();
        const Candidate* cc = one(dc);
        CHECK(cc && cc->op == 0 && cc->imm == 7 && cc->width == 32, "word fill: %zu found", dc.found().size());
    }
    /* 7. the stream_triad shape on constant data: c = a + 3*b with a = 1, b = 2 */
    {
        Mem m(4 << 20);
        PeDetector d = binaryLoop<int32_t>(m, 8192, [](int32_t x, int32_t y) { return x + 3 * y; },
                                           [](size_t) { return 1; }, [](size_t) { return 2; });
        const Candidate* c = one(d);
        CHECK(c && c->op == PUM_MUL && c->op2 == PUM_ADD && c->imm == 3 && c->width == 32 && c->bytes == 32768,
              "triad: %zu found op %u/%u imm %lu", d.found().size(), c ? c->op : 0, c ? c->op2 : 0, c ? (unsigned long)c->imm : 0);
    }
    /* 7b. the same loop with b loaded first (the compiler may): constant data reads as a + 3*b and as b + 5*a, the smaller scalar is reported */
    {
        Mem m(4 << 20);
        PeDetector d = binaryLoop<int32_t>(m, 8192, [](int32_t x, int32_t y) { return x + 3 * y; },
                                           [](size_t) { return 1; }, [](size_t) { return 2; }, true);
        const Candidate* c = one(d);
        CHECK(c && c->op == PUM_MUL && c->op2 == PUM_ADD && c->imm == 3 && c->a.lo == kBase && !c->alt.empty(),
              "triad, b loaded first: %zu found, k %lu a 0x%lx", d.found().size(), c ? (unsigned long)c->imm : 0, c ? (unsigned long)c->a.lo : 0);
    }
    /* 7c. the same fused loop on varying data: the scalar is pinned by the values, no other reading fits */
    {
        Mem m(4 << 20);
        PeDetector d = binaryLoop<int32_t>(m, 8192, [](int32_t x, int32_t y) { return x + 3 * y; },
                                           [](size_t i) { return (int32_t)(i * 5 + 2); }, [](size_t i) { return (int32_t)(i * 7 + 3); });
        const Candidate* c = one(d);
        CHECK(c && c->op == PUM_MUL && c->op2 == PUM_ADD && c->imm == 3 && c->alt.empty() && c->a.lo == kBase,
              "triad on ramps: %zu found, k %lu alt [%s]", d.found().size(), c ? (unsigned long)c->imm : 0, c ? c->alt.c_str() : "");
        PeDetector ds = binaryLoop<int32_t>(m, 8192, [](int32_t x, int32_t y) { return x - 6 * y; },
                                            [](size_t i) { return (int32_t)(i * 5 + 2); }, [](size_t i) { return (int32_t)(i * 7 + 3); });
        const Candidate* cs = one(ds);
        CHECK(cs && cs->op == PUM_MUL && cs->op2 == PUM_SUB && cs->imm == 6 && cs->alt.empty(), "a - 6*b on ramps: %zu found", ds.found().size());
    }
    /* 8. two loops in a row are two candidates; a loop whose sources are overwritten before the next loop still reads right */
    {
        Mem m(4 << 20);
        const size_t N = 8192;
        const uint64_t A = kBase, B = kBase + (1 << 20), C = kBase + (2 << 20), D2 = kBase + (3 << 20);
        fillRamp<int32_t>(m, A, N, [](size_t i) { return (int32_t)i; });
        fillRamp<int32_t>(m, B, N, [](size_t i) { return (int32_t)(i * 3); });
        for (size_t i = 0; i < N; i++) { int32_t v = rd<int32_t>(m, A, i) + rd<int32_t>(m, B, i); memcpy(m.at(C + i * 4), &v, 4); }
        memcpy(m.at(D2), m.at(C), N * 4);
        PeDetector d = make(m);
        for (size_t i = 0; i < N; i++) iter(d, 0x401200, {A + i * 4, B + i * 4}, {C + i * 4}, 7);
        for (int k = 0; k < 40; k++) d.access(false, 0x7ffe0000 + k * 8);   /* the code between the loops */
        for (size_t i = 0; i < N; i++) iter(d, 0x401400, {C + i * 4}, {D2 + i * 4}, 5);
        d.flush();
        CHECK(d.found().size() == 2 && d.found()[0].op == PUM_ADD && d.found()[1].op == PUM_COPY,
              "two loops: %zu found", d.found().size());
    }
    /* 9. no bulk pattern: a gather, a pointer chase, a short loop, an in-place update, a read-only scan */
    {
        Mem m(4 << 20);
        std::mt19937_64 rng(7);
        const uint64_t A = kBase, C = kBase + (2 << 20);
        PeDetector d = make(m);
        for (size_t i = 0; i < 20000; i++) iter(d, 0x403000, {A + (rng() % 100000) * 4}, {}, 6);
        d.flush();
        CHECK(d.found().empty(), "gather: %zu found", d.found().size());
        PeDetector ds = make(m);
        for (size_t i = 0; i < 100; i++) iter(ds, 0x403100, {A + i * 4}, {C + i * 4}, 5);
        ds.flush();
        CHECK(ds.found().empty(), "short loop (400 B): %zu found", ds.found().size());
        fillRamp<int32_t>(m, A, 8192, [](size_t i) { return (int32_t)i; });
        PeDetector dp = make(m);
        for (size_t i = 0; i < 8192; i++) iter(dp, 0x403200, {A + i * 4}, {A + i * 4}, 5);
        dp.flush();
        CHECK(dp.found().empty() && !dp.rejects().empty(), "in-place update: %zu found", dp.found().size());
        PeDetector dr = make(m);
        for (size_t i = 0; i < 8192; i++) iter(dr, 0x403300, {A + i * 4}, {}, 4);
        dr.flush();
        CHECK(dr.found().empty(), "read-only scan: %zu found", dr.found().size());
        /* a sequential store of data-dependent values behind a random gather (the bfs frontier) */
        PeDetector db = make(m);
        for (size_t i = 0; i < 8192; i++) {
            iter(db, 0x403400, {A + (rng() % 20000) * 4}, {}, 6, false);
            if ((rng() & 3) == 0) iter(db, 0x403410, {}, {C + (i / 2) * 4}, 3, false);
        }
        db.flush();
        CHECK(db.found().empty(), "frontier store: %zu found", db.found().size());
    }
    /* 10. floating point: the same words added as floats are not an integer add */
    {
        Mem m(4 << 20);
        PeDetector d = binaryLoop<float>(m, 8192, [](float x, float y) { return x + y; },
                                         [](size_t i) { return (float)i * 0.5f; }, [](size_t i) { return (float)(8192 - i) * 0.25f; });
        CHECK(d.found().empty(), "float add: %zu found", d.found().size());
    }
    printf("%d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

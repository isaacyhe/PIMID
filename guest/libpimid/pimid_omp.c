/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid_omp.c: OpenMP's constructs on the PEs, in a full-system build
 * (pimid_fs.c). Inside a PIM region a parallel construct is a launch on the
 * PEs, one OpenMP thread per PE, and its PEs run the constructs below
 * themselves, with their shared state in the launch record:
 *   - loops of every schedule (static, dynamic, guided, runtime, auto; with
 *     the monotonic and nonmonotonic modifiers), signed and unsigned, with or
 *     without nowait, combined with the parallel construct or not;
 *   - sections, combined or not;
 *   - single, master, barrier;
 *   - critical, with or without a name;
 *   - atomic updates the compiler hands to the runtime
 *     (GOMP_atomic_start/end: wide types, reductions of several variables);
 *   - the C library's allocation functions, one PE at a time (the PEs share
 *     the caller's thread-local storage, hence its arena and cache), from the
 *     reserve libpimid sets up at the top of the heap when the region opens; an
 *     allocation that needs more (a system call) ends the launch with a
 *     message naming the reserve.
 * A construct the PEs do not run is refused, never run on the host's OpenMP
 * threads instead:
 *   - met on a PE (a task, taskwait, taskgroup, ordered, single with
 *     copyprivate, cancellation, a nested parallel region, a loop or sections
 *     with task reductions): the PE ends the launch, the other PEs leave their
 *     waits, and the program stops with a message naming the construct;
 *   - a combined construct the PEs do not run (parallel with task
 *     reductions, teams on the host): the program stops before it starts.
 * Outside a region, and in a guest without the device, OpenMP is libgomp as
 * usual.
 *
 * The program is linked with libpimid.a and the wraps in libpimid.wrap
 * (gcc ... libpimid.a @libpimid.wrap).
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <omp.h>
#include <sys/mman.h>
#include <sys/types.h>

#include "libpimid.h"
#include "pimid.h"
#include "pimid_omp.h"

typedef unsigned long long ull;

/* ---- on a PE ---- */

struct self {
    struct pimid_omp_launch *L;
    struct pimid_omp_pe *p;
    int pe, n;
};

static int self(struct self *s)
{
    return pimid_omp_self(&s->L, &s->p, &s->pe, &s->n);
}

/* another PE refused a construct: this one ends too (the launch has failed) */
static void check_abort(const struct pimid_omp_launch *L)
{
    if (__atomic_load_n(&L->abort, __ATOMIC_RELAXED))
        __builtin_trap();
}

void pimid_omp_pe_refuse(const char *what)
{
    struct self s;

    if (!self(&s)) {
        const char *none = NULL;
        __atomic_compare_exchange_n(&s.L->refused, &none, what, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        __atomic_store_n(&s.L->abort, 1, __ATOMIC_RELEASE);
    }
    __builtin_trap();   /* the PE ends: the launch fails, and the caller names the construct */
}

static void lock(const struct pimid_omp_launch *L, uint32_t *l)
{
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) {
            check_abort(L);
            __builtin_ia32_pause();
        }
    }
}

static void unlock(uint32_t *l)
{
    __atomic_store_n(l, 0, __ATOMIC_RELEASE);
}

static uint64_t div_up(uint64_t d, uint64_t i)
{
    return d / i + (d % i != 0);
}

/* the iterations of start, start + incr, ... before end */
static uint64_t count_l(long start, long end, long incr)
{
    if (incr > 0)
        return end > start ? div_up((uint64_t)end - (uint64_t)start, (uint64_t)incr) : 0;
    if (incr < 0)
        return start > end ? div_up((uint64_t)start - (uint64_t)end, -(uint64_t)incr) : 0;
    return 0;
}

static uint64_t count_ull(bool up, ull start, ull end, ull incr)
{
    if (!incr)
        return 0;
    if (up)
        return end > start ? div_up(end - start, incr) : 0;
    return start > end ? div_up(start - end, -incr) : 0;
}

/* enters the PE's next work-sharing construct; the first PE there sets it up (in a slot the PEs have all left) */
static struct pimid_omp_ws *ws_enter(struct self *s, uint32_t kind, uint64_t count, uint64_t start, uint64_t end,
                                     uint64_t incr, uint64_t chunk)
{
    uint64_t g = ++s->p->ws_gen;
    struct pimid_omp_ws *w = &s->L->ws[g % PIMID_OMP_WS_SLOTS];

    s->p->trip = 0;
    for (;;) {
        lock(s->L, &w->lock);
        if (w->gen == g)
            break;
        if (w->gen < g && w->left == 0) {
            w->gen = g;
            w->left = (uint32_t)s->n;
            w->kind = kind;
            w->count = count;
            w->start = start;
            w->end = end;
            w->incr = incr;
            w->chunk = chunk;
            w->next = 0;
            break;
        }
        unlock(&w->lock);       /* a PE is still in the construct that used this slot before */
        check_abort(s->L);
        __builtin_ia32_pause();
    }
    unlock(&w->lock);
    return w;
}

static struct pimid_omp_ws *ws_cur(struct self *s)
{
    return &s->L->ws[s->p->ws_gen % PIMID_OMP_WS_SLOTS];
}

static void ws_leave(struct self *s)
{
    __atomic_sub_fetch(&ws_cur(s)->left, 1, __ATOMIC_RELEASE);
}

/* the PE's next iterations [*k0, *k1) of the construct; false when it has none left */
static bool ws_take(struct self *s, struct pimid_omp_ws *w, uint64_t *k0, uint64_t *k1)
{
    const uint64_t N = w->count, n = (uint64_t)s->n, i = (uint64_t)s->pe;
    uint64_t c = w->chunk, a, b;

    if (w->kind == PIMID_WS_STATIC) {
        if (!c) {                                   /* one block per PE, as libgomp splits it */
            uint64_t q = N / n, t = N % n;
            if (s->p->trip++)
                return false;
            if (i < t) {
                t = 0;
                q++;
            }
            a = q * i + t;
            if (!q || a >= N)
                return false;
            *k0 = a;
            *k1 = a + q;
            return true;
        } else {                                    /* chunks round robin */
            unsigned __int128 x = ((unsigned __int128)s->p->trip * n + i) * c;
            if (x >= N)
                return false;
            s->p->trip++;
            a = (uint64_t)x;
            *k0 = a;
            *k1 = N - a > c ? a + c : N;
            return true;
        }
    }
    if (!c)
        c = 1;
    a = __atomic_load_n(&w->next, __ATOMIC_RELAXED);
    do {
        if (a >= N)
            return false;
        if (w->kind == PIMID_WS_GUIDED) {
            uint64_t rem = N - a, q = rem / n + (rem % n != 0);
            if (q < c)
                q = c;
            b = q < rem ? a + q : N;
        } else {
            b = N - a > c ? a + c : N;
        }
    } while (!__atomic_compare_exchange_n(&w->next, &a, b, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    *k0 = a;
    *k1 = b;
    return true;
}

static bool next_l(struct self *s, long *istart, long *iend)
{
    struct pimid_omp_ws *w = ws_cur(s);
    uint64_t k0, k1;

    if (!ws_take(s, w, &k0, &k1))
        return false;
    *istart = (long)(w->start + k0 * w->incr);
    *iend = k1 == w->count ? (long)w->end : (long)(w->start + k1 * w->incr);
    return true;
}

static bool next_ull(struct self *s, ull *istart, ull *iend)
{
    struct pimid_omp_ws *w = ws_cur(s);
    uint64_t k0, k1;

    if (!ws_take(s, w, &k0, &k1))
        return false;
    *istart = w->start + k0 * w->incr;
    *iend = k1 == w->count ? w->end : w->start + k1 * w->incr;
    return true;
}

static void rt_sched(const struct self *s, uint32_t *kind, uint64_t *chunk)
{
    *kind = s->L->rt_kind ? s->L->rt_kind : PIMID_WS_STATIC;
    *chunk = s->L->rt_chunk;
}

static bool start_l(struct self *s, uint32_t kind, long start, long end, long incr, uint64_t chunk, long *istart,
                    long *iend)
{
    ws_enter(s, kind, count_l(start, end, incr), (uint64_t)start, (uint64_t)end, (uint64_t)incr, chunk);
    return istart ? next_l(s, istart, iend) : true;
}

static bool start_ull(struct self *s, uint32_t kind, bool up, ull start, ull end, ull incr, uint64_t chunk,
                      ull *istart, ull *iend)
{
    ws_enter(s, kind, count_ull(up, start, end, incr), start, end, incr, chunk);
    return istart ? next_ull(s, istart, iend) : true;
}

/* GCC's schedule codes (GOMP_loop_start): runtime, static, dynamic, guided, auto; the monotonic flag is bit 31 */
static void gfs_sched(const struct self *s, long sched, uint64_t chunk_in, uint32_t *kind, uint64_t *chunk)
{
    *chunk = chunk_in;
    switch (sched & 0x7fffffffL) {
    case 0:
        rt_sched(s, kind, chunk);
        break;
    case 2:
        *kind = PIMID_WS_DYNAMIC;
        break;
    case 3:
        *kind = PIMID_WS_GUIDED;
        break;
    case 4:
        *kind = PIMID_WS_STATIC;
        *chunk = 0;
        break;
    default:
        *kind = PIMID_WS_STATIC;
    }
}

/* the C library's heap asked the system for memory, or gave memory back, on a PE */
static const char heap_grow[] = "a PE needed heap growth";
static const char heap_release[] = "a PE gave heap memory back to the system";

/* ---- the host: a parallel construct of a region ---- */

static void host_refuse(const char *what)
{
    fprintf(stderr, "[libpimid] FATAL: %s in a PIM region: the PEs do not run it, and it is not run on the host's "
            "OpenMP threads instead\n", what);
    exit(70);
}

void pimid_omp_run(void (*fn)(void *), void *data, unsigned num_threads, const struct pimid_omp_ws *first)
{
    pimid_t *d = pimid_fs_region_dev();
    struct pimid_status st;
    struct pimid_info i;
    const char *what;
    omp_sched_t k;
    int ch, r;
    uint32_t rk;
    unsigned n;

    n = num_threads ? num_threads : (unsigned)omp_get_max_threads();
    /* the context's PEs: a query to the driver, except under a launch model that launches without it (no system call
     * in the region) */
    pimid_info_of(d, &i);
    if ((i.launch_mode & PIMID_LAUNCH_MODE_MASK) == PIMID_LAUNCH_DRIVER)
        pimid_query(d, &i);
    if (n > i.ctx_pes)
        n = i.ctx_pes;
    omp_get_schedule(&k, &ch);
    switch ((int)k & ~(int)omp_sched_monotonic) {
    case omp_sched_dynamic:
        rk = PIMID_WS_DYNAMIC;
        break;
    case omp_sched_guided:
        rk = PIMID_WS_GUIDED;
        break;
    case omp_sched_auto:
        rk = PIMID_WS_STATIC;
        ch = 0;
        break;
    default:
        rk = PIMID_WS_STATIC;
    }
    r = pimid_launch_omp(d, fn, data, n, first, rk, ch > 0 ? (uint64_t)ch : 0);
    if (r) {
        fprintf(stderr, "[libpimid] FATAL: launch on %u PEs: %s\n", n, strerror(-r));
        exit(70);
    }
    r = pimid_wait(d, &st);
    what = pimid_omp_refused(d);
    if (what == heap_grow || what == heap_release) {
        fprintf(stderr, "[libpimid] FATAL: %s (a system call, which a PE cannot make); the launch on %u PEs was "
                "ended. The PEs' allocations come from the context's PE heap: raise it with PIMID_PE_HEAP_KB\n",
                what, n);
        exit(70);
    }
    if (what) {
        fprintf(stderr, "[libpimid] FATAL: %s in a PIM region: the PEs do not run it, and it is not run on the "
                "host's OpenMP threads instead; the launch on %u PEs was ended\n", what, n);
        exit(70);
    }
    if (r) {
        char buf[256];
        fprintf(stderr, "[libpimid] FATAL: the launch on %u PEs failed: %s\n", n,
                pimid_status_text(&st, buf, sizeof(buf)));
        exit(70);
    }
}

/* ---- combined parallel constructs (called on the host) ---- */

#define PAR_LOOP(name, KIND)                                                                                      \
    void __real_GOMP_parallel_loop_##name(void (*)(void *), void *, unsigned, long, long, long, long, unsigned);  \
    void __wrap_GOMP_parallel_loop_##name(void (*fn)(void *), void *data, unsigned nt, long start, long end,       \
                                          long incr, long chunk, unsigned flags)                                  \
    {                                                                                                             \
        struct pimid_omp_ws w;                                                                                    \
        if (pimid_pe_index() >= 0)                                                                                \
            pimid_omp_pe_refuse("a nested parallel region");                                                      \
        if (!pimid_fs_region_dev()) {                                                                             \
            __real_GOMP_parallel_loop_##name(fn, data, nt, start, end, incr, chunk, flags);                       \
            return;                                                                                               \
        }                                                                                                         \
        memset(&w, 0, sizeof(w));                                                                                 \
        w.kind = (KIND);                                                                                          \
        w.count = count_l(start, end, incr);                                                                      \
        w.start = (uint64_t)start;                                                                                \
        w.end = (uint64_t)end;                                                                                    \
        w.incr = (uint64_t)incr;                                                                                  \
        w.chunk = chunk > 0 ? (uint64_t)chunk : 0;                                                                \
        pimid_omp_run(fn, data, nt, &w);                                                                          \
    }

PAR_LOOP(static, PIMID_WS_STATIC)
PAR_LOOP(dynamic, PIMID_WS_DYNAMIC)
PAR_LOOP(guided, PIMID_WS_GUIDED)
PAR_LOOP(nonmonotonic_dynamic, PIMID_WS_DYNAMIC)
PAR_LOOP(nonmonotonic_guided, PIMID_WS_GUIDED)

/* schedule(runtime): the run-sched-var of the calling thread */
#define PAR_LOOP_RT(name)                                                                                         \
    void __real_GOMP_parallel_loop_##name(void (*)(void *), void *, unsigned, long, long, long, unsigned);        \
    void __wrap_GOMP_parallel_loop_##name(void (*fn)(void *), void *data, unsigned nt, long start, long end,       \
                                          long incr, unsigned flags)                                              \
    {                                                                                                             \
        struct pimid_omp_ws w;                                                                                    \
        omp_sched_t k;                                                                                            \
        int ch;                                                                                                   \
        if (pimid_pe_index() >= 0)                                                                                \
            pimid_omp_pe_refuse("a nested parallel region");                                                      \
        if (!pimid_fs_region_dev()) {                                                                             \
            __real_GOMP_parallel_loop_##name(fn, data, nt, start, end, incr, flags);                              \
            return;                                                                                               \
        }                                                                                                         \
        omp_get_schedule(&k, &ch);                                                                                \
        memset(&w, 0, sizeof(w));                                                                                 \
        switch ((int)k & ~(int)omp_sched_monotonic) {                                                             \
        case omp_sched_dynamic: w.kind = PIMID_WS_DYNAMIC; break;                                                 \
        case omp_sched_guided: w.kind = PIMID_WS_GUIDED; break;                                                   \
        case omp_sched_auto: w.kind = PIMID_WS_STATIC; ch = 0; break;                                             \
        default: w.kind = PIMID_WS_STATIC;                                                                        \
        }                                                                                                         \
        w.count = count_l(start, end, incr);                                                                      \
        w.start = (uint64_t)start;                                                                                \
        w.end = (uint64_t)end;                                                                                    \
        w.incr = (uint64_t)incr;                                                                                  \
        w.chunk = ch > 0 ? (uint64_t)ch : 0;                                                                      \
        pimid_omp_run(fn, data, nt, &w);                                                                          \
    }

PAR_LOOP_RT(runtime)
PAR_LOOP_RT(nonmonotonic_runtime)
PAR_LOOP_RT(maybe_nonmonotonic_runtime)

void __real_GOMP_parallel_sections(void (*)(void *), void *, unsigned, unsigned, unsigned);
void __wrap_GOMP_parallel_sections(void (*fn)(void *), void *data, unsigned nt, unsigned count, unsigned flags)
{
    struct pimid_omp_ws w;

    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a nested parallel region");
    if (!pimid_fs_region_dev()) {
        __real_GOMP_parallel_sections(fn, data, nt, count, flags);
        return;
    }
    memset(&w, 0, sizeof(w));
    w.kind = PIMID_WS_SECTIONS;
    w.count = count;
    pimid_omp_run(fn, data, nt, &w);
}

unsigned __real_GOMP_parallel_reductions(void (*)(void *), void *, unsigned, unsigned);
unsigned __wrap_GOMP_parallel_reductions(void (*fn)(void *), void *data, unsigned nt, unsigned flags)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a nested parallel region");
    if (pimid_fs_region_dev())
        host_refuse("a parallel construct with task reductions");
    return __real_GOMP_parallel_reductions(fn, data, nt, flags);
}

void __real_GOMP_teams_reg(void (*)(void *), void *, unsigned, unsigned, unsigned);
void __wrap_GOMP_teams_reg(void (*fn)(void *), void *data, unsigned nteams, unsigned limit, unsigned flags)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a teams construct");
    if (pimid_fs_region_dev())
        host_refuse("a teams construct");
    __real_GOMP_teams_reg(fn, data, nteams, limit, flags);
}

/* ---- loops (called in a parallel construct; on the host they are libgomp's) ---- */

#define LOOP_START(name, KIND)                                                                                    \
    bool __real_GOMP_loop_##name##_start(long, long, long, long, long *, long *);                                 \
    bool __wrap_GOMP_loop_##name##_start(long start, long end, long incr, long chunk, long *istart, long *iend)   \
    {                                                                                                             \
        struct self s;                                                                                            \
        if (self(&s))                                                                                             \
            return __real_GOMP_loop_##name##_start(start, end, incr, chunk, istart, iend);                        \
        return start_l(&s, (KIND), start, end, incr, chunk > 0 ? (uint64_t)chunk : 0, istart, iend);              \
    }

#define LOOP_START_RT(name)                                                                                       \
    bool __real_GOMP_loop_##name##_start(long, long, long, long *, long *);                                       \
    bool __wrap_GOMP_loop_##name##_start(long start, long end, long incr, long *istart, long *iend)               \
    {                                                                                                             \
        struct self s;                                                                                            \
        uint32_t kind;                                                                                            \
        uint64_t chunk;                                                                                           \
        if (self(&s))                                                                                             \
            return __real_GOMP_loop_##name##_start(start, end, incr, istart, iend);                               \
        rt_sched(&s, &kind, &chunk);                                                                              \
        return start_l(&s, kind, start, end, incr, chunk, istart, iend);                                          \
    }

#define LOOP_NEXT(name)                                                                                           \
    bool __real_GOMP_loop_##name##_next(long *, long *);                                                          \
    bool __wrap_GOMP_loop_##name##_next(long *istart, long *iend)                                                 \
    {                                                                                                             \
        struct self s;                                                                                            \
        if (self(&s))                                                                                             \
            return __real_GOMP_loop_##name##_next(istart, iend);                                                  \
        return next_l(&s, istart, iend);                                                                          \
    }

LOOP_START(static, PIMID_WS_STATIC)
LOOP_START(dynamic, PIMID_WS_DYNAMIC)
LOOP_START(guided, PIMID_WS_GUIDED)
LOOP_START(nonmonotonic_dynamic, PIMID_WS_DYNAMIC)
LOOP_START(nonmonotonic_guided, PIMID_WS_GUIDED)
LOOP_START_RT(runtime)
LOOP_START_RT(nonmonotonic_runtime)
LOOP_START_RT(maybe_nonmonotonic_runtime)
LOOP_NEXT(static)
LOOP_NEXT(dynamic)
LOOP_NEXT(guided)
LOOP_NEXT(runtime)
LOOP_NEXT(nonmonotonic_dynamic)
LOOP_NEXT(nonmonotonic_guided)
LOOP_NEXT(nonmonotonic_runtime)
LOOP_NEXT(maybe_nonmonotonic_runtime)

#define ULL_START(name, KIND)                                                                                     \
    bool __real_GOMP_loop_ull_##name##_start(bool, ull, ull, ull, ull, ull *, ull *);                             \
    bool __wrap_GOMP_loop_ull_##name##_start(bool up, ull start, ull end, ull incr, ull chunk, ull *istart,       \
                                             ull *iend)                                                           \
    {                                                                                                             \
        struct self s;                                                                                            \
        if (self(&s))                                                                                             \
            return __real_GOMP_loop_ull_##name##_start(up, start, end, incr, chunk, istart, iend);                \
        return start_ull(&s, (KIND), up, start, end, incr, chunk, istart, iend);                                  \
    }

#define ULL_START_RT(name)                                                                                        \
    bool __real_GOMP_loop_ull_##name##_start(bool, ull, ull, ull, ull *, ull *);                                  \
    bool __wrap_GOMP_loop_ull_##name##_start(bool up, ull start, ull end, ull incr, ull *istart, ull *iend)       \
    {                                                                                                             \
        struct self s;                                                                                            \
        uint32_t kind;                                                                                            \
        uint64_t chunk;                                                                                           \
        if (self(&s))                                                                                             \
            return __real_GOMP_loop_ull_##name##_start(up, start, end, incr, istart, iend);                       \
        rt_sched(&s, &kind, &chunk);                                                                              \
        return start_ull(&s, kind, up, start, end, incr, chunk, istart, iend);                                    \
    }

#define ULL_NEXT(name)                                                                                            \
    bool __real_GOMP_loop_ull_##name##_next(ull *, ull *);                                                        \
    bool __wrap_GOMP_loop_ull_##name##_next(ull *istart, ull *iend)                                               \
    {                                                                                                             \
        struct self s;                                                                                            \
        if (self(&s))                                                                                             \
            return __real_GOMP_loop_ull_##name##_next(istart, iend);                                              \
        return next_ull(&s, istart, iend);                                                                        \
    }

ULL_START(static, PIMID_WS_STATIC)
ULL_START(dynamic, PIMID_WS_DYNAMIC)
ULL_START(guided, PIMID_WS_GUIDED)
ULL_START(nonmonotonic_dynamic, PIMID_WS_DYNAMIC)
ULL_START(nonmonotonic_guided, PIMID_WS_GUIDED)
ULL_START_RT(runtime)
ULL_START_RT(nonmonotonic_runtime)
ULL_START_RT(maybe_nonmonotonic_runtime)
ULL_NEXT(static)
ULL_NEXT(dynamic)
ULL_NEXT(guided)
ULL_NEXT(runtime)
ULL_NEXT(nonmonotonic_dynamic)
ULL_NEXT(nonmonotonic_guided)
ULL_NEXT(nonmonotonic_runtime)
ULL_NEXT(maybe_nonmonotonic_runtime)

/* GCC's generic entry points (a schedule code; reductions and conditional lastprivate go through mem) */
bool __real_GOMP_loop_start(long, long, long, long, long, long *, long *, uintptr_t *, void **);
bool __wrap_GOMP_loop_start(long start, long end, long incr, long sched, long chunk, long *istart, long *iend,
                            uintptr_t *reductions, void **mem)
{
    struct self s;
    uint32_t kind;
    uint64_t c;

    if (self(&s))
        return __real_GOMP_loop_start(start, end, incr, sched, chunk, istart, iend, reductions, mem);
    if (reductions || mem)
        pimid_omp_pe_refuse("a worksharing loop with task reductions or a conditional lastprivate");
    gfs_sched(&s, sched, chunk > 0 ? (uint64_t)chunk : 0, &kind, &c);
    return start_l(&s, kind, start, end, incr, c, istart, iend);
}

bool __real_GOMP_loop_ull_start(bool, ull, ull, ull, long, ull, ull *, ull *, uintptr_t *, void **);
bool __wrap_GOMP_loop_ull_start(bool up, ull start, ull end, ull incr, long sched, ull chunk, ull *istart, ull *iend,
                                uintptr_t *reductions, void **mem)
{
    struct self s;
    uint32_t kind;
    uint64_t c;

    if (self(&s))
        return __real_GOMP_loop_ull_start(up, start, end, incr, sched, chunk, istart, iend, reductions, mem);
    if (reductions || mem)
        pimid_omp_pe_refuse("a worksharing loop with task reductions or a conditional lastprivate");
    gfs_sched(&s, sched, chunk, &kind, &c);
    return start_ull(&s, kind, up, start, end, incr, c, istart, iend);
}

void __real_GOMP_loop_end(void);
void __wrap_GOMP_loop_end(void)
{
    struct self s;

    if (self(&s)) {
        __real_GOMP_loop_end();
        return;
    }
    ws_leave(&s);
    pimid_pe_barrier();
}

void __real_GOMP_loop_end_nowait(void);
void __wrap_GOMP_loop_end_nowait(void)
{
    struct self s;

    if (self(&s)) {
        __real_GOMP_loop_end_nowait();
        return;
    }
    ws_leave(&s);
}

/* ---- sections ---- */

static unsigned sections_next(struct self *s)
{
    uint64_t k0, k1;

    return ws_take(s, ws_cur(s), &k0, &k1) ? (unsigned)k0 + 1 : 0;
}

unsigned __real_GOMP_sections_start(unsigned);
unsigned __wrap_GOMP_sections_start(unsigned count)
{
    struct self s;

    if (self(&s))
        return __real_GOMP_sections_start(count);
    ws_enter(&s, PIMID_WS_SECTIONS, count, 0, 0, 1, 1);
    return sections_next(&s);
}

unsigned __real_GOMP_sections2_start(unsigned, uintptr_t *, void **);
unsigned __wrap_GOMP_sections2_start(unsigned count, uintptr_t *reductions, void **mem)
{
    struct self s;

    if (self(&s))
        return __real_GOMP_sections2_start(count, reductions, mem);
    if (reductions || mem)
        pimid_omp_pe_refuse("sections with task reductions");
    ws_enter(&s, PIMID_WS_SECTIONS, count, 0, 0, 1, 1);
    return sections_next(&s);
}

unsigned __real_GOMP_sections_next(void);
unsigned __wrap_GOMP_sections_next(void)
{
    struct self s;

    if (self(&s))
        return __real_GOMP_sections_next();
    return sections_next(&s);
}

void __real_GOMP_sections_end(void);
void __wrap_GOMP_sections_end(void)
{
    struct self s;

    if (self(&s)) {
        __real_GOMP_sections_end();
        return;
    }
    ws_leave(&s);
    pimid_pe_barrier();
}

void __real_GOMP_sections_end_nowait(void);
void __wrap_GOMP_sections_end_nowait(void)
{
    struct self s;

    if (self(&s)) {
        __real_GOMP_sections_end_nowait();
        return;
    }
    ws_leave(&s);
}

/* ---- single, critical, atomic ---- */

bool __real_GOMP_single_start(void);
bool __wrap_GOMP_single_start(void)
{
    struct self s;
    uint64_t mine;

    if (self(&s))
        return __real_GOMP_single_start();
    mine = s.p->single_gen++;      /* every PE meets the single constructs in the same order */
    return __atomic_compare_exchange_n(&s.L->single_count, &mine, mine + 1, false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_RELAXED);
}

void __real_GOMP_critical_start(void);
void __wrap_GOMP_critical_start(void)
{
    struct self s;

    if (self(&s)) {
        __real_GOMP_critical_start();
        return;
    }
    lock(s.L, &s.L->crit_lock);
}

void __real_GOMP_critical_end(void);
void __wrap_GOMP_critical_end(void)
{
    struct self s;

    if (self(&s)) {
        __real_GOMP_critical_end();
        return;
    }
    unlock(&s.L->crit_lock);
}

/* a named critical construct's lock: one per name, in the launch record (the program's own variable for the name
 * is left alone: its page need not be present) */
static uint32_t *named_lock(struct self *s, void **pptr)
{
    for (unsigned i = 0; i < PIMID_OMP_NAMED; i++) {
        void **k = __atomic_load_n(&s->L->named[i].key, __ATOMIC_ACQUIRE);
        if (!k && __atomic_compare_exchange_n(&s->L->named[i].key, &k, pptr, false, __ATOMIC_ACQ_REL,
                                              __ATOMIC_ACQUIRE))
            return &s->L->named[i].lock;
        if (k == pptr)
            return &s->L->named[i].lock;
    }
    pimid_omp_pe_refuse("more than 16 named critical constructs in one parallel region");
}

void __real_GOMP_critical_name_start(void **);
void __wrap_GOMP_critical_name_start(void **pptr)
{
    struct self s;

    if (self(&s)) {
        __real_GOMP_critical_name_start(pptr);
        return;
    }
    lock(s.L, named_lock(&s, pptr));
}

void __real_GOMP_critical_name_end(void **);
void __wrap_GOMP_critical_name_end(void **pptr)
{
    struct self s;

    if (self(&s)) {
        __real_GOMP_critical_name_end(pptr);
        return;
    }
    unlock(named_lock(&s, pptr));
}

void __real_GOMP_atomic_start(void);
void __wrap_GOMP_atomic_start(void)
{
    struct self s;

    if (self(&s)) {
        __real_GOMP_atomic_start();
        return;
    }
    lock(s.L, &s.L->atomic_lock);
}

void __real_GOMP_atomic_end(void);
void __wrap_GOMP_atomic_end(void)
{
    struct self s;

    if (self(&s)) {
        __real_GOMP_atomic_end();
        return;
    }
    unlock(&s.L->atomic_lock);
}

/* ---- constructs the PEs do not run: refused on a PE, libgomp's elsewhere ---- */

#define REFUSE_V(name, what)                                                                                      \
    void __real_GOMP_##name(void);                                                                                \
    void __wrap_GOMP_##name(void)                                                                                 \
    {                                                                                                             \
        if (pimid_pe_index() >= 0)                                                                                \
            pimid_omp_pe_refuse(what);                                                                            \
        __real_GOMP_##name();                                                                                     \
    }

#define REFUSE_R(ret, name, what)                                                                                 \
    ret __real_GOMP_##name(void);                                                                                 \
    ret __wrap_GOMP_##name(void)                                                                                  \
    {                                                                                                             \
        if (pimid_pe_index() >= 0)                                                                                \
            pimid_omp_pe_refuse(what);                                                                            \
        return __real_GOMP_##name();                                                                              \
    }

REFUSE_V(taskwait, "a taskwait construct")
REFUSE_V(taskyield, "a taskyield construct")
REFUSE_V(taskgroup_start, "a taskgroup construct")
REFUSE_V(taskgroup_end, "a taskgroup construct")
REFUSE_V(ordered_start, "an ordered construct")
REFUSE_V(ordered_end, "an ordered construct")
REFUSE_R(void *, single_copy_start, "a single construct with copyprivate")
REFUSE_R(bool, barrier_cancel, "a cancellation construct")
REFUSE_R(bool, loop_end_cancel, "a cancellation construct")
REFUSE_R(bool, sections_end_cancel, "a cancellation construct")

void __real_GOMP_single_copy_end(void *);
void __wrap_GOMP_single_copy_end(void *data)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a single construct with copyprivate");
    __real_GOMP_single_copy_end(data);
}

bool __real_GOMP_cancel(int, bool);
bool __wrap_GOMP_cancel(int which, bool do_cancel)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a cancel construct");
    return __real_GOMP_cancel(which, do_cancel);
}

bool __real_GOMP_cancellation_point(int);
bool __wrap_GOMP_cancellation_point(int which)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a cancellation point");
    return __real_GOMP_cancellation_point(which);
}

void __real_GOMP_task(void (*)(void *), void *, void (*)(void *, void *), long, long, bool, unsigned, void **, int,
                      void *);
void __wrap_GOMP_task(void (*fn)(void *), void *data, void (*cpyfn)(void *, void *), long size, long align,
                      bool if_clause, unsigned flags, void **depend, int priority, void *detach)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a task construct");
    __real_GOMP_task(fn, data, cpyfn, size, align, if_clause, flags, depend, priority, detach);
}

void __real_GOMP_taskloop(void (*)(void *), void *, void (*)(void *, void *), long, long, unsigned, unsigned long,
                          int, long, long, long);
void __wrap_GOMP_taskloop(void (*fn)(void *), void *data, void (*cpyfn)(void *, void *), long size, long align,
                          unsigned flags, unsigned long num_tasks, int priority, long start, long end, long step)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a taskloop construct");
    __real_GOMP_taskloop(fn, data, cpyfn, size, align, flags, num_tasks, priority, start, end, step);
}

#define ORDERED_START(name)                                                                                       \
    bool __real_GOMP_loop_ordered_##name##_start(long, long, long, long, long *, long *);                         \
    bool __wrap_GOMP_loop_ordered_##name##_start(long start, long end, long incr, long chunk, long *istart,       \
                                                 long *iend)                                                      \
    {                                                                                                             \
        if (pimid_pe_index() >= 0)                                                                                \
            pimid_omp_pe_refuse("a loop with the ordered clause");                                                \
        return __real_GOMP_loop_ordered_##name##_start(start, end, incr, chunk, istart, iend);                    \
    }

ORDERED_START(static)
ORDERED_START(dynamic)
ORDERED_START(guided)

bool __real_GOMP_loop_ordered_runtime_start(long, long, long, long *, long *);
bool __wrap_GOMP_loop_ordered_runtime_start(long start, long end, long incr, long *istart, long *iend)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a loop with the ordered clause");
    return __real_GOMP_loop_ordered_runtime_start(start, end, incr, istart, iend);
}

bool __real_GOMP_loop_ordered_start(long, long, long, long, long, long *, long *, uintptr_t *, void **);
bool __wrap_GOMP_loop_ordered_start(long start, long end, long incr, long sched, long chunk, long *istart, long *iend,
                                    uintptr_t *reductions, void **mem)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a loop with the ordered clause");
    return __real_GOMP_loop_ordered_start(start, end, incr, sched, chunk, istart, iend, reductions, mem);
}

/* the C library's heap system calls (its internal names, which malloc and free call): refused on a PE before they
 * are made, so the PE ends the launch cleanly and the others leave their waits */
void *__real___sbrk(intptr_t);
void *__wrap___sbrk(intptr_t inc)
{
    if (inc && pimid_pe_index() >= 0)
        pimid_omp_pe_refuse(inc > 0 ? heap_grow : heap_release);
    return __real___sbrk(inc);
}

void *__real___mmap(void *, size_t, int, int, int, off_t);
void *__wrap___mmap(void *a, size_t len, int prot, int flags, int fd, off_t off)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse(heap_grow);
    return __real___mmap(a, len, prot, flags, fd, off);
}

void *__real___mremap(void *, size_t, size_t, int, ...);
void *__wrap___mremap(void *a, size_t old_len, size_t new_len, int flags, ...)
{
    void *na = NULL;

    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse(heap_grow);
    if (flags & MREMAP_FIXED) {
        va_list ap;
        va_start(ap, flags);
        na = va_arg(ap, void *);
        va_end(ap);
    }
    return __real___mremap(a, old_len, new_len, flags, na);
}

int __real___mprotect(void *, size_t, int);
int __wrap___mprotect(void *a, size_t len, int prot)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse(heap_grow);
    return __real___mprotect(a, len, prot);
}

int __real___munmap(void *, size_t);
int __wrap___munmap(void *a, size_t len)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse(heap_release);
    return __real___munmap(a, len);
}

int __real___madvise(void *, size_t, int);
int __wrap___madvise(void *a, size_t len, int advice)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse(heap_release);
    return __real___madvise(a, len, advice);
}

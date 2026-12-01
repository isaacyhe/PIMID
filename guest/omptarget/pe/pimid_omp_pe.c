/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid_omp_pe.c: the OpenMP runtime of target regions on PIMID's PE device (OS mode).
 *
 * Linked into every OpenMP target image (the x86-64 image clang builds for -fopenmp-targets=x86_64-pc-linux-gnu),
 * where it defines the libomp entry points the image calls, so that they run on the PEs: the image is linked with
 * -Bsymbolic, so its calls bind to these definitions and not to libomp's.
 *
 * The plugin (libomptarget's pimid plugin) starts __pimid_omp_pe_main(launch record) on every PE of its context:
 *
 * - PE 0 is the initial thread of the target region and runs the outlined target function. The other PEs wait
 *   for work from PE 0 (a league job).
 * - A teams construct (__kmpc_fork_teams) on PE 0 splits the PEs into groups of team_size PEs. The first PE of
 *   group g runs the teams region for teams g, g + groups, g + 2 * groups, ... in turn; the other PEs of the group
 *   run the parallel regions it starts (__kmpc_fork_call), one thread per PE. Without num_teams or thread_limit a
 *   team is one PE and there is one team per PE.
 * - A parallel region outside teams runs on the launch's PEs, one thread per PE.
 * - Nested parallel regions run serialized (one thread).
 * - Loops: the static schedules of libomp (the same iterations per thread as on the host); a dynamic, guided or
 *   runtime schedule gives each thread the share a static schedule would.
 * - Barriers, reductions, critical, single and master run on the PEs with atomic instructions in the process's
 *   memory. Tasks, ordered regions, doacross loops, copyprivate, OpenMP allocators, threadprivate variables, locks
 *   and omp_get_wtime do not: the PE records the call (launch->error) and ends the launch with an invalid-opcode
 *   fault, which the plugin reports by name.
 *
 * A PE runs without an operating system and without thread-local storage (it shares the caller's FS base): this
 * file calls no library function, keeps its state in the plugin's pinned block and finds its PE from its stack
 * pointer. Build it with -ffreestanding -fno-builtin -fno-stack-protector.
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "pimid_omp_pe.h"

#define API __attribute__((visibility("default"), used))
#define HIDDEN __attribute__((visibility("hidden")))

typedef struct ident ident_t;
typedef int32_t kmp_critical_name[8];

void __pimid_omp_invoke(void *fn, long n, void *const *args) HIDDEN;

/* the current launch record; set by the plugin before each launch */
API void *__pimid_omp_launch_ptr;

#define CUR ((struct pimid_omp_launch *)__pimid_omp_launch_ptr)

static inline void relax(void)
{
    __builtin_ia32_pause();
}

__attribute__((noreturn, noinline)) static void unsupported(uint32_t code)
{
    if (CUR)
        __atomic_store_n(&CUR->error, code, __ATOMIC_SEQ_CST);
    __builtin_trap();
}

/* this PE's index from its stack pointer; -1 off the PEs */
static inline int32_t pe_from_sp(void)
{
    uintptr_t sp;
    struct pimid_omp_launch *l = CUR;

    __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
    if (!l || sp < l->stk_base || sp - l->stk_base >= l->stk_stride * l->n_pes)
        return -1;
    return (int32_t)((sp - l->stk_base) / l->stk_stride);
}

static inline struct pimid_omp_pe *me_sp(void)
{
    int32_t p = pe_from_sp();
    return p >= 0 ? &CUR->pe[p] : NULL;
}

static inline struct pimid_omp_pe *me_gtid(int32_t gtid)
{
    struct pimid_omp_launch *l = CUR;

    if (l && gtid >= 0 && (uint32_t)gtid < l->n_pes)
        return &l->pe[gtid];
    return me_sp();
}

/* a sense-reversing barrier of n participants; the sense is read before arriving, so participants may change */
static void bar_wait(volatile uint32_t *count, volatile uint32_t *sense, uint32_t n)
{
    uint32_t s;

    if (n <= 1)
        return;
    s = __atomic_load_n(sense, __ATOMIC_ACQUIRE) ^ 1u;
    if (__atomic_add_fetch(count, 1, __ATOMIC_ACQ_REL) == n) {
        __atomic_store_n(count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(sense, s, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(sense, __ATOMIC_ACQUIRE) != s)
            relax();
    }
}

/* ---- (1.13.2) synchronization on PE-local flags (system.devices[].pe_sync: local, the default) ----
 * Every wait spins on a flag in the waiting PE's own memory, at the bottom of its stack block, above libpimid's 128 bytes
 * of the 512-byte sync area (libpimid.c, struct pe_sync; the PE's stack starts above the area). A barrier is a
 * dissemination barrier (round k: member m signals member m + 2^k and waits for member m - 2^k), and a job is handed
 * down a binomial tree from the group's member 0 (member m forwards it to m + d for each power of two d > m): the
 * algorithms SE mode prices. pe_sync: central keeps the shared-word versions (bar_wait, a job epoch every member
 * polls), as from 1.13.0 to 1.13.1. A flag carries the launch number and the job, so a flag of an earlier launch or job
 * never releases a wait. A group is the members base .. base + n - 1 (a team: its PEs; the league: every PE). */
#define SYNC_OFF 128
#define SYNC_ROUNDS 12
struct sync_set { uint64_t key, ep; volatile uint64_t f[SYNC_ROUNDS]; };
struct omp_sync {
    struct sync_set league;          /* the league's barrier at the end of a league job */
    struct sync_set team;            /* the barriers of a team's parallel region */
    struct sync_set lpar;            /* the barriers of a parallel region outside teams */
    volatile uint64_t lg_job;        /* the league's jobs, handed down the league's binomial tree */
    volatile uint64_t tm_job;        /* a team's jobs, handed down the team's binomial tree */
};
_Static_assert(SYNC_OFF + sizeof(struct omp_sync) <= 512, "the PE sync area is 512 bytes (libpimid.c PE_FLAGS)");
#define SET_LEAGUE offsetof(struct omp_sync, league)
#define SET_TEAM   offsetof(struct omp_sync, team)
#define SET_LPAR   offsetof(struct omp_sync, lpar)
#define FLAG_LG    offsetof(struct omp_sync, lg_job)
#define FLAG_TM    offsetof(struct omp_sync, tm_job)

static inline char *sync_of(int32_t p)
{
    return (char *)(uintptr_t)(CUR->stk_base + (uint64_t)p * CUR->stk_stride + SYNC_OFF);
}

static inline int sync_local(void)
{
    return CUR->sync_local != 0;
}

/* a dissemination barrier of the group base .. base + n - 1, this PE member m, in the given job */
static void dis_barrier(size_t set, int32_t base, uint32_t n, uint32_t m, uint32_t job)
{
    struct sync_set *s = (struct sync_set *)(sync_of(base + (int32_t)m) + set);
    const uint64_t key = (CUR->launch_no << 40) | ((uint64_t)job << 16);
    uint64_t e;
    uint32_t k, d;

    if (n <= 1)
        return;
    if (s->key != key) {
        s->key = key;
        s->ep = 0;
    }
    if (++s->ep > 0xFFFFu)
        unsupported(PIMID_OMP_ERR_NONE);
    e = key | s->ep;
    for (k = 0, d = 1; d < n; k++, d <<= 1) {
        struct sync_set *t = (struct sync_set *)(sync_of(base + (int32_t)((m + d) % n)) + set);

        __atomic_store_n(&t->f[k], e, __ATOMIC_RELEASE);
        while (__atomic_load_n(&s->f[k], __ATOMIC_ACQUIRE) < e)
            relax();
    }
}

/* member m of the group base .. base + n - 1 hands job value v to its children in the binomial tree */
static void job_forward(size_t flag, int32_t base, uint32_t n, uint32_t m, uint64_t v)
{
    uint32_t d;

    for (d = 1; d < n; d <<= 1)
        if (m < d && m + d < n)
            __atomic_store_n((volatile uint64_t *)(sync_of(base + (int32_t)(m + d)) + flag), v, __ATOMIC_RELEASE);
}

/* a waiting member: this launch's next job after `seen`, from its own flag, handed on to its children */
static uint32_t job_wait(size_t flag, int32_t base, uint32_t n, uint32_t m, uint32_t seen)
{
    volatile uint64_t *f = (volatile uint64_t *)(sync_of(base + (int32_t)m) + flag);
    const uint64_t no = CUR->launch_no;
    uint64_t v;

    while (((v = __atomic_load_n(f, __ATOMIC_ACQUIRE)) >> 32) != no || (uint32_t)v == seen)
        relax();
    job_forward(flag, base, n, m, v);
    return (uint32_t)v;
}

/* a team's new job: the epoch every member polls (central), or down the team's tree (local); member 0 publishes */
static void team_publish(struct pimid_omp_team *tm, int32_t base, uint32_t n)
{
    __atomic_store_n(&tm->epoch, tm->epoch + 1, __ATOMIC_RELEASE);
    if (sync_local())
        job_forward(FLAG_TM, base, n, 0, (CUR->launch_no << 32) | tm->epoch);
}

/* the barrier of the parallel region this PE runs in (its team's, or a region's outside teams) */
static void region_barrier(struct pimid_omp_pe *me)
{
    if (me->nth <= 1)
        return;
    if (!sync_local())
        bar_wait(&me->tm->bar_count, &me->tm->bar_sense, (uint32_t)me->nth);
    else if (me->in_teams)
        dis_barrier(SET_TEAM, me->gtid - me->tid, (uint32_t)me->nth, (uint32_t)me->tid, me->tm->epoch);
    else
        dis_barrier(SET_LPAR, me->gtid - me->tid, (uint32_t)me->nth, (uint32_t)me->tid, CUR->lg_epoch);
}

static void spin_lock(volatile uint32_t *l)
{
    while (__atomic_exchange_n(l, 1u, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(l, __ATOMIC_RELAXED))
            relax();
}

static void spin_unlock(volatile uint32_t *l)
{
    __atomic_store_n(l, 0u, __ATOMIC_RELEASE);
}

/* the entries an array of a region's arguments takes: its arguments and six more (__pimid_omp_invoke reads six), an
 * argument count out of range taking none (collect refuses it) */
static inline int32_t fork_slots(int32_t argc)
{
    return (argc >= 0 && argc <= PIMID_OMP_MAX_FORK_ARGS ? argc : 0) + 6;
}

/* microtask(&gtid, &btid, args...). (1.13.2) The arrays of arguments are sized by the region's argument count, not
 * by the largest one allowed: a PE's stack may be a 4 KB share of its scratchpad (pim.pe.stack), and three arrays of
 * 64 arguments held 1.7 KB of it in a teams region's parallel region. */
static void invoke_micro(void *fn, int32_t gtid, int32_t btid, int32_t argc, void *const *args)
{
    void *a[fork_slots(argc) + 2];
    int32_t g = gtid, b = btid;
    int32_t i;

    a[0] = &g;
    a[1] = &b;
    for (i = 0; i < argc; i++)
        a[i + 2] = args[i];
    for (; i < 6; i++)
        a[i + 2] = 0;
    __pimid_omp_invoke(fn, argc + 2, a);
}

static int32_t collect(void **dst, int32_t argc, va_list ap)
{
    int32_t i;

    if (argc < 0 || argc > PIMID_OMP_MAX_FORK_ARGS)
        unsupported(PIMID_OMP_ERR_ARGS);
    for (i = 0; i < argc; i++)
        dst[i] = va_arg(ap, void *);
    return argc;
}

static void team_job_worker(struct pimid_omp_pe *me, struct pimid_omp_team *tm, int32_t k, int32_t team_size)
{
    for (;;) {
        uint32_t e;

        if (sync_local())
            e = job_wait(FLAG_TM, me->gtid - k, (uint32_t)team_size, (uint32_t)k, me->seen_team);
        else
            while ((e = __atomic_load_n(&tm->epoch, __ATOMIC_ACQUIRE)) == me->seen_team)
                relax();
        me->seen_team = e;
        if (tm->kind == 2)
            return;
        if (k < tm->nth) {
            me->tid = k;
            me->nth = tm->nth;
            me->team = tm->team;
            me->nteams = tm->nteams;
            me->team_size = team_size;
            me->in_teams = 1;
            me->level = 1;
            me->single = 0;
            me->tm = tm;
            invoke_micro(tm->fn, me->gtid, k, tm->argc, tm->args);
            region_barrier(me);
            me->level = 0;
            me->tid = 0;
            me->nth = 1;
        }
    }
}

static void league_barrier(void)
{
    if (sync_local()) {   /* in the league job that just ended: PE 0 published it, the others saw it */
        const int32_t p = pe_from_sp();

        dis_barrier(SET_LEAGUE, 0, CUR->n_pes, (uint32_t)p, p == 0 ? CUR->lg_epoch : CUR->pe[p].seen_league);
    } else {
        bar_wait(&CUR->lg_bar_count, &CUR->lg_bar_sense, CUR->n_pes);
    }
}

/* a teams job on PE p (the league job published by __kmpc_fork_teams) */
static void run_teams(int32_t p)
{
    struct pimid_omp_launch *l = CUR;
    struct pimid_omp_pe *me = &l->pe[p];
    int32_t S = l->lg_team_size, G = l->lg_groups, T = l->lg_nteams;
    int32_t g = p / S, k = p % S, t;

    if (g < G) {
        struct pimid_omp_team *tm = &l->team[g];

        if (k == 0) {
            for (t = g; t < T; t += G) {
                me->in_teams = 1;
                me->team = t;
                me->nteams = T;
                me->team_size = S;
                me->tid = 0;
                me->nth = 1;
                me->level = 0;
                me->single = 0;
                me->tm = tm;
                invoke_micro(l->lg_fn, p, 0, l->lg_argc, l->lg_args);
            }
            tm->kind = 2;
            team_publish(tm, g * S, (uint32_t)S);
        } else {
            team_job_worker(me, tm, k, S);
        }
    }
    me->in_teams = 0;
    me->team = 0;
    me->nteams = 1;
    me->team_size = (int32_t)l->n_pes;
    me->tid = 0;
    me->nth = 1;
    me->level = 0;
    me->tm = &l->team[l->n_pes];
    league_barrier();
}

/* a parallel region outside teams on PE p (the league job published by __kmpc_fork_call on PE 0) */
static void run_league_parallel(int32_t p)
{
    struct pimid_omp_launch *l = CUR;
    struct pimid_omp_pe *me = &l->pe[p];
    struct pimid_omp_team *tm = &l->team[l->n_pes];

    if (p < l->lg_nth) {
        me->tid = p;
        me->nth = l->lg_nth;
        me->level = 1;
        me->single = 0;
        me->tm = tm;
        invoke_micro(l->lg_fn, p, p, l->lg_argc, l->lg_args);
        me->tid = 0;
        me->nth = 1;
        me->level = 0;
    }
    league_barrier();
}

static void publish_league(uint32_t kind)
{
    CUR->lg_kind = kind;
    __atomic_store_n(&CUR->lg_epoch, CUR->lg_epoch + 1, __ATOMIC_RELEASE);
    if (sync_local())   /* (1.13.2): down the league's tree from PE 0 */
        job_forward(FLAG_LG, 0, CUR->n_pes, 0, (CUR->launch_no << 32) | CUR->lg_epoch);
}

/* where every PE starts */
API void __pimid_omp_pe_main(void *arg)
{
    struct pimid_omp_launch *l = (struct pimid_omp_launch *)arg;
    int32_t p = pe_from_sp();
    struct pimid_omp_pe *me;

    if (p < 0 || l != CUR)
        unsupported(PIMID_OMP_ERR_NONE);
    me = &l->pe[p];
    me->gtid = p;
    me->tid = 0;
    me->nth = 1;
    me->team = 0;
    me->nteams = 1;
    me->team_size = (int32_t)l->n_pes;
    me->tm = &l->team[l->n_pes];
    if (p == 0) {
        __pimid_omp_invoke(l->kernel, l->nargs, l->args);
        publish_league(3);
        return;
    }
    for (;;) {
        uint32_t e;

        if (sync_local())
            e = job_wait(FLAG_LG, 0, l->n_pes, (uint32_t)p, me->seen_league);
        else
            while ((e = __atomic_load_n(&l->lg_epoch, __ATOMIC_ACQUIRE)) == me->seen_league)
                relax();
        me->seen_league = e;
        switch (l->lg_kind) {
        case 1:
            run_teams(p);
            break;
        case 2:
            run_league_parallel(p);
            break;
        default:
            return;
        }
    }
}

/* ---- teams and parallel regions ---- */

API void __kmpc_push_num_teams(ident_t *loc, int32_t gtid, int32_t num_teams, int32_t num_threads)
{
    struct pimid_omp_pe *me = me_gtid(gtid);

    (void)loc;
    if (me) {
        me->push_nteams = num_teams;
        me->push_tlimit = num_threads;
    }
}

API void __kmpc_push_num_teams_51(ident_t *loc, int32_t gtid, int32_t lb, int32_t ub, int32_t num_threads)
{
    __kmpc_push_num_teams(loc, gtid, ub > 0 ? ub : lb, num_threads);
}

API void __kmpc_push_num_threads(ident_t *loc, int32_t gtid, int32_t num_threads)
{
    struct pimid_omp_pe *me = me_gtid(gtid);

    (void)loc;
    if (me)
        me->push_nth = num_threads;
}

API void __kmpc_push_proc_bind(ident_t *loc, int32_t gtid, int proc_bind)
{
    (void)loc;
    (void)gtid;
    (void)proc_bind;
}

API void __kmpc_fork_teams(ident_t *loc, int32_t argc, void *microtask, ...)
{
    struct pimid_omp_launch *l = CUR;
    void *args[fork_slots(argc)];
    struct pimid_omp_pe *me = me_sp();
    int32_t P, T, S, G, p;
    va_list ap;

    (void)loc;
    va_start(ap, microtask);
    collect(args, argc, ap);
    va_end(ap);
    p = me ? me->gtid : -1;
    if (!me || p != 0 || me->in_teams || me->level > 0) {
        /* off the PEs or not the initial thread: one team, here */
        int32_t sv_t = me ? me->team : 0, sv_n = me ? me->nteams : 1, sv_i = me ? me->in_teams : 0;
        if (me) {
            me->team = 0;
            me->nteams = 1;
            me->in_teams = 1;
        }
        invoke_micro(microtask, p < 0 ? 0 : p, 0, argc, args);
        if (me) {
            me->team = sv_t;
            me->nteams = sv_n;
            me->in_teams = sv_i;
        }
        return;
    }
    P = (int32_t)l->n_pes;
    T = me->push_nteams > 0 ? me->push_nteams : (int32_t)l->num_teams;
    S = me->push_tlimit > 0 ? me->push_tlimit : (int32_t)l->thread_limit;
    me->push_nteams = me->push_tlimit = 0;
    if (S > P)
        S = P;
    if (T > 0 && S > 0) {
        /* as given */
    } else if (T > 0) {
        S = P / T > 1 ? P / T : 1;
    } else if (S > 0) {
        T = P / S > 1 ? P / S : 1;
    } else {
        S = 1;
        T = P;
    }
    G = P / S;
    if (G > T)
        G = T;
    if (G < 1)
        G = 1;
    l->lg_fn = microtask;
    l->lg_argc = argc;
    for (int32_t i = 0; i < argc; i++)
        l->lg_args[i] = args[i];
    l->lg_nteams = T;
    l->lg_team_size = S;
    l->lg_groups = G;
    publish_league(1);
    run_teams(0);
}

static void fork_serialized(struct pimid_omp_pe *me, void *microtask, int32_t argc, void *const *args)
{
    int32_t sv_tid = me ? me->tid : 0, sv_nth = me ? me->nth : 1;

    if (me) {
        me->level++;
        me->tid = 0;
        me->nth = 1;
    }
    invoke_micro(microtask, me ? me->gtid : 0, 0, argc, args);
    if (me) {
        me->level--;
        me->tid = sv_tid;
        me->nth = sv_nth;
    }
}

static void fork_parallel(void *microtask, int32_t argc, void *const *args)
{
    struct pimid_omp_launch *l = CUR;
    struct pimid_omp_pe *me = me_sp();
    int32_t req, nth;

    if (!me) {
        fork_serialized(NULL, microtask, argc, args);
        return;
    }
    req = me->push_nth > 0 ? me->push_nth : me->def_nth;
    me->push_nth = 0;
    if (me->level > 0 || me->tid != 0) {
        fork_serialized(me, microtask, argc, args);
        return;
    }
    if (!me->in_teams) {
        /* outside teams: only PE 0 (the initial thread) gets here; the region runs on the launch's PEs */
        nth = (int32_t)l->n_pes;
        if (l->thread_limit > 0 && (int32_t)l->thread_limit < nth)
            nth = (int32_t)l->thread_limit;
        if (req > 0 && req < nth)
            nth = req;
        if (nth <= 1 || me->gtid != 0) {
            fork_serialized(me, microtask, argc, args);
            return;
        }
        l->team[l->n_pes].single = 0;
        l->lg_fn = microtask;
        l->lg_argc = argc;
        for (int32_t i = 0; i < argc; i++)
            l->lg_args[i] = args[i];
        l->lg_nth = nth;
        publish_league(2);
        run_league_parallel(0);
        return;
    }
    /* in a team: the region runs on the team's PEs */
    nth = me->team_size;
    if (req > 0 && req < nth)
        nth = req;
    if (nth <= 1) {
        fork_serialized(me, microtask, argc, args);
        return;
    }
    {
        struct pimid_omp_team *tm = me->tm;

        tm->fn = microtask;
        tm->argc = argc;
        for (int32_t i = 0; i < argc; i++)
            tm->args[i] = args[i];
        tm->nth = nth;
        tm->team = me->team;
        tm->nteams = me->nteams;
        tm->single = 0;
        tm->kind = 1;
        team_publish(tm, me->gtid, (uint32_t)me->team_size);
        me->level = 1;
        me->tid = 0;
        me->nth = nth;
        me->single = 0;
        invoke_micro(microtask, me->gtid, 0, argc, args);
        region_barrier(me);
        me->level = 0;
        me->tid = 0;
        me->nth = 1;
    }
}

API void __kmpc_fork_call(ident_t *loc, int32_t argc, void *microtask, ...)
{
    void *args[fork_slots(argc)];
    va_list ap;

    (void)loc;
    va_start(ap, microtask);
    collect(args, argc, ap);
    va_end(ap);
    fork_parallel(microtask, argc, args);
}

API void __kmpc_fork_call_if(ident_t *loc, int32_t argc, void *microtask, int32_t cond, void *args)
{
    void *a[6] = {args, 0, 0, 0, 0, 0};

    (void)loc;
    if (argc > 1)
        unsupported(PIMID_OMP_ERR_ARGS);
    if (cond)
        fork_parallel(microtask, argc, a);
    else
        fork_serialized(me_sp(), microtask, argc, a);
}

API void __kmpc_serialized_parallel(ident_t *loc, int32_t gtid)
{
    struct pimid_omp_pe *me = me_gtid(gtid);

    (void)loc;
    if (!me)
        return;
    if (me->ser_depth >= PIMID_OMP_SER_DEPTH)
        unsupported(PIMID_OMP_ERR_NESTING);
    me->ser_save[me->ser_depth][0] = me->tid;
    me->ser_save[me->ser_depth][1] = me->nth;
    me->ser_depth++;
    me->level++;
    me->tid = 0;
    me->nth = 1;
    me->push_nth = 0;
}

API void __kmpc_end_serialized_parallel(ident_t *loc, int32_t gtid)
{
    struct pimid_omp_pe *me = me_gtid(gtid);

    (void)loc;
    if (!me || me->ser_depth <= 0)
        return;
    me->ser_depth--;
    me->level--;
    me->tid = me->ser_save[me->ser_depth][0];
    me->nth = me->ser_save[me->ser_depth][1];
}

API int32_t __kmpc_global_thread_num(ident_t *loc)
{
    int32_t p = pe_from_sp();

    (void)loc;
    return p >= 0 ? p : 0;
}

API int32_t __kmpc_global_num_threads(ident_t *loc)
{
    (void)loc;
    return CUR ? (int32_t)CUR->n_pes : 1;
}

API int32_t __kmpc_bound_thread_num(ident_t *loc)
{
    struct pimid_omp_pe *me = me_sp();

    (void)loc;
    return me ? me->tid : 0;
}

API int32_t __kmpc_bound_num_threads(ident_t *loc)
{
    struct pimid_omp_pe *me = me_sp();

    (void)loc;
    return me ? me->nth : 1;
}

API int32_t __kmpc_in_parallel(ident_t *loc)
{
    struct pimid_omp_pe *me = me_sp();

    (void)loc;
    return me ? me->nth > 1 : 0;
}

API int32_t __kmpc_ok_to_fork(ident_t *loc)
{
    (void)loc;
    return 1;
}

API void __kmpc_begin(ident_t *loc, int32_t flags)
{
    (void)loc;
    (void)flags;
}

API void __kmpc_end(ident_t *loc)
{
    (void)loc;
}

/* ---- synchronization ---- */

API void __kmpc_barrier(ident_t *loc, int32_t gtid)
{
    struct pimid_omp_pe *me = me_gtid(gtid);

    (void)loc;
    if (me && me->nth > 1)
        region_barrier(me);
}

API int32_t __kmpc_cancel_barrier(ident_t *loc, int32_t gtid)
{
    __kmpc_barrier(loc, gtid);
    return 0;
}

API int32_t __kmpc_cancel(ident_t *loc, int32_t gtid, int32_t kind)
{
    (void)loc;
    (void)gtid;
    (void)kind;
    return 0;
}

API int32_t __kmpc_cancellationpoint(ident_t *loc, int32_t gtid, int32_t kind)
{
    (void)loc;
    (void)gtid;
    (void)kind;
    return 0;
}

API void __kmpc_flush(ident_t *loc)
{
    (void)loc;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

API void __kmpc_critical(ident_t *loc, int32_t gtid, kmp_critical_name *crit)
{
    (void)loc;
    (void)gtid;
    spin_lock((volatile uint32_t *)crit);
}

API void __kmpc_critical_with_hint(ident_t *loc, int32_t gtid, kmp_critical_name *crit, uint32_t hint)
{
    (void)hint;
    __kmpc_critical(loc, gtid, crit);
}

API void __kmpc_end_critical(ident_t *loc, int32_t gtid, kmp_critical_name *crit)
{
    (void)loc;
    (void)gtid;
    spin_unlock((volatile uint32_t *)crit);
}

/* reductions: every thread combines its value into the shared one under one lock (libomp's critical method) */
API int32_t __kmpc_reduce_nowait(ident_t *loc, int32_t gtid, int32_t num_vars, size_t reduce_size, void *reduce_data,
                                 void (*reduce_func)(void *, void *), kmp_critical_name *lck)
{
    (void)loc;
    (void)gtid;
    (void)num_vars;
    (void)reduce_size;
    (void)reduce_data;
    (void)reduce_func;
    (void)lck;
    spin_lock(&CUR->red_lock);
    return 1;
}

API void __kmpc_end_reduce_nowait(ident_t *loc, int32_t gtid, kmp_critical_name *lck)
{
    (void)loc;
    (void)gtid;
    (void)lck;
    spin_unlock(&CUR->red_lock);
}

API int32_t __kmpc_reduce(ident_t *loc, int32_t gtid, int32_t num_vars, size_t reduce_size, void *reduce_data,
                          void (*reduce_func)(void *, void *), kmp_critical_name *lck)
{
    return __kmpc_reduce_nowait(loc, gtid, num_vars, reduce_size, reduce_data, reduce_func, lck);
}

API void __kmpc_end_reduce(ident_t *loc, int32_t gtid, kmp_critical_name *lck)
{
    __kmpc_end_reduce_nowait(loc, gtid, lck);
    __kmpc_barrier(loc, gtid);
}

API int32_t __kmpc_master(ident_t *loc, int32_t gtid)
{
    struct pimid_omp_pe *me = me_gtid(gtid);

    (void)loc;
    return me ? me->tid == 0 : 1;
}

API void __kmpc_end_master(ident_t *loc, int32_t gtid)
{
    (void)loc;
    (void)gtid;
}

API int32_t __kmpc_masked(ident_t *loc, int32_t gtid, int32_t filter)
{
    struct pimid_omp_pe *me = me_gtid(gtid);

    (void)loc;
    return me ? me->tid == filter : filter == 0;
}

API void __kmpc_end_masked(ident_t *loc, int32_t gtid)
{
    (void)loc;
    (void)gtid;
}

API int32_t __kmpc_single(ident_t *loc, int32_t gtid)
{
    struct pimid_omp_pe *me = me_gtid(gtid);
    uint32_t c, expect;

    (void)loc;
    if (!me || me->nth <= 1)
        return 1;
    c = ++me->single;
    expect = c - 1;
    return __atomic_compare_exchange_n(&me->tm->single, &expect, c, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

API void __kmpc_end_single(ident_t *loc, int32_t gtid)
{
    (void)loc;
    (void)gtid;
}

/* ---- worksharing loops ---- */

enum {
    SCH_STATIC_CHUNKED = 33, SCH_STATIC = 34, SCH_STATIC_BALANCED = 41, SCH_STATIC_BALANCED_CHUNKED = 45,
    ORD_STATIC_CHUNKED = 65, ORD_STATIC = 66, DIST_STATIC_CHUNKED = 91, DIST_STATIC = 92,
    SCH_MODIFIERS = (1 << 29) | (1 << 30)
};

/* libomp's __kmp_for_static_init for one loop type: tid of nth gets [*plower, *pupper], stride *pstride */
#define STATIC_INIT(NAME, T, UT, ST)                                                                              \
    static void NAME(int32_t sched, int32_t tid, int32_t nth, int32_t *plast, T *plower, T *pupper, ST *pstride,  \
                     ST incr, ST chunk)                                                                           \
    {                                                                                                             \
        UT trip;                                                                                                  \
        if (incr > 0 ? (*pupper < *plower) : (*plower < *pupper)) {                                               \
            if (plast)                                                                                            \
                *plast = 0;                                                                                       \
            *pstride = incr;                                                                                      \
            return;                                                                                               \
        }                                                                                                         \
        if (nth <= 1) {                                                                                           \
            if (plast)                                                                                            \
                *plast = 1;                                                                                       \
            *pstride = incr > 0 ? (ST)(*pupper - *plower + 1) : (ST)(-(*plower - *pupper + 1));                  \
            return;                                                                                               \
        }                                                                                                         \
        if (incr == 1)                                                                                            \
            trip = (UT)(*pupper - *plower) + 1;                                                                   \
        else if (incr == -1)                                                                                      \
            trip = (UT)(*plower - *pupper) + 1;                                                                   \
        else if (incr > 0)                                                                                        \
            trip = (UT)(*pupper - *plower) / (UT)incr + 1;                                                        \
        else                                                                                                      \
            trip = (UT)(*plower - *pupper) / (UT)(-incr) + 1;                                                     \
        if (sched == SCH_STATIC_CHUNKED || sched == ORD_STATIC_CHUNKED || sched == SCH_STATIC_BALANCED_CHUNKED) { \
            UT nchunks;                                                                                           \
            ST span;                                                                                              \
            if (chunk < 1)                                                                                        \
                chunk = 1;                                                                                        \
            else if ((UT)chunk > trip)                                                                            \
                chunk = (ST)trip;                                                                                 \
            nchunks = trip / (UT)chunk + (trip % (UT)chunk ? 1 : 0);                                              \
            span = chunk * incr;                                                                                  \
            if (nchunks < (UT)nth) {                                                                              \
                *pstride = span * (ST)nchunks;                                                                    \
                if ((UT)tid < nchunks) {                                                                          \
                    *plower = *plower + span * tid;                                                               \
                    *pupper = *plower + span - incr;                                                              \
                } else {                                                                                          \
                    *plower = *pupper + (incr > 0 ? 1 : -1);                                                      \
                }                                                                                                 \
            } else {                                                                                              \
                *pstride = span * nth;                                                                            \
                *plower = *plower + span * tid;                                                                   \
                *pupper = *plower + span - incr;                                                                  \
            }                                                                                                     \
            if (plast)                                                                                            \
                *plast = (UT)tid == (nchunks - 1) % (UT)nth;                                                      \
            return;                                                                                               \
        }                                                                                                         \
        if (trip < (UT)nth) {                                                                                     \
            if ((UT)tid < trip)                                                                                   \
                *pupper = *plower = *plower + tid * incr;                                                         \
            else                                                                                                  \
                *plower = *pupper + (incr > 0 ? 1 : -1);                                                          \
            if (plast)                                                                                            \
                *plast = (UT)tid == trip - 1;                                                                     \
        } else {                                                                                                  \
            UT small = trip / (UT)nth, extras = trip % (UT)nth;                                                   \
            *plower += incr * (ST)((UT)tid * small + ((UT)tid < extras ? (UT)tid : extras));                      \
            *pupper = *plower + (ST)small * incr - ((UT)tid < extras ? 0 : incr);                                 \
            if (plast)                                                                                            \
                *plast = tid == nth - 1;                                                                          \
        }                                                                                                         \
        *pstride = (ST)trip;                                                                                      \
    }

STATIC_INIT(static_init_4, int32_t, uint32_t, int32_t)
STATIC_INIT(static_init_4u, uint32_t, uint32_t, int32_t)
STATIC_INIT(static_init_8, int64_t, uint64_t, int64_t)
STATIC_INIT(static_init_8u, uint64_t, uint64_t, int64_t)

/* a distribute schedule divides among the teams; any other among the threads of the innermost parallel region */
static void who(struct pimid_omp_pe *me, int32_t *sched, int32_t *tid, int32_t *nth)
{
    int32_t s = *sched & ~SCH_MODIFIERS;

    if (s == DIST_STATIC || s == DIST_STATIC_CHUNKED) {
        s = s == DIST_STATIC ? SCH_STATIC : SCH_STATIC_CHUNKED;
        *tid = me ? me->team : 0;
        *nth = me ? me->nteams : 1;
    } else {
        *tid = me ? me->tid : 0;
        *nth = me ? me->nth : 1;
    }
    *sched = s;
}

#define FOR_STATIC_API(SUF, T, ST)                                                                                \
    API void __kmpc_for_static_init_##SUF(ident_t *loc, int32_t gtid, int32_t sched, int32_t *plast, T *plower,  \
                                          T *pupper, ST *pstride, ST incr, ST chunk)                              \
    {                                                                                                             \
        struct pimid_omp_pe *me = me_gtid(gtid);                                                                  \
        int32_t tid, nth;                                                                                         \
        (void)loc;                                                                                                \
        who(me, &sched, &tid, &nth);                                                                              \
        static_init_##SUF(sched, tid, nth, plast, plower, pupper, pstride, incr, chunk);                          \
    }                                                                                                             \
    API void __kmpc_distribute_static_init_##SUF(ident_t *loc, int32_t gtid, int32_t sched, int32_t *plast,       \
                                                 T *plower, T *pupper, ST *pstride, ST incr, ST chunk)            \
    {                                                                                                             \
        struct pimid_omp_pe *me = me_gtid(gtid);                                                                  \
        int32_t s = (sched & ~SCH_MODIFIERS) == SCH_STATIC_CHUNKED ? DIST_STATIC_CHUNKED : DIST_STATIC, tid, nth; \
        (void)loc;                                                                                                \
        who(me, &s, &tid, &nth);                                                                                  \
        static_init_##SUF(s, tid, nth, plast, plower, pupper, pstride, incr, chunk);                              \
    }                                                                                                             \
    API void __kmpc_dist_for_static_init_##SUF(ident_t *loc, int32_t gtid, int32_t sched, int32_t *plast,         \
                                               T *plower, T *pupper, T *pupperD, ST *pstride, ST incr, ST chunk)  \
    {                                                                                                             \
        struct pimid_omp_pe *me = me_gtid(gtid);                                                                  \
        int32_t s, tid, nth, last = 0;                                                                            \
        ST st;                                                                                                    \
        (void)loc;                                                                                                \
        tid = me ? me->team : 0;                                                                                  \
        nth = me ? me->nteams : 1;                                                                                \
        static_init_##SUF(SCH_STATIC, tid, nth, &last, plower, pupper, &st, incr, 0);                             \
        if (pupperD)                                                                                              \
            *pupperD = *pupper;                                                                                   \
        s = sched & ~SCH_MODIFIERS;                                                                               \
        tid = me ? me->tid : 0;                                                                                   \
        nth = me ? me->nth : 1;                                                                                   \
        static_init_##SUF(s, tid, nth, plast, plower, pupper, pstride, incr, chunk);                              \
        if (plast)                                                                                                \
            *plast = *plast && last;                                                                              \
    }                                                                                                             \
    API void __kmpc_team_static_init_##SUF(ident_t *loc, int32_t gtid, int32_t *plast, T *plower, T *pupper,      \
                                           ST *pstride, ST incr, ST chunk)                                        \
    {                                                                                                             \
        struct pimid_omp_pe *me = me_gtid(gtid);                                                                  \
        (void)loc;                                                                                                \
        static_init_##SUF(SCH_STATIC_CHUNKED, me ? me->team : 0, me ? me->nteams : 1, plast, plower, pupper,      \
                          pstride, incr, chunk);                                                                  \
    }

FOR_STATIC_API(4, int32_t, int32_t)
FOR_STATIC_API(4u, uint32_t, int32_t)
FOR_STATIC_API(8, int64_t, int64_t)
FOR_STATIC_API(8u, uint64_t, int64_t)

API void __kmpc_for_static_fini(ident_t *loc, int32_t gtid)
{
    (void)loc;
    (void)gtid;
}

/* dynamic, guided and runtime schedules: one chunk per thread, the share a static schedule gives it */
#define DISPATCH_API(SUF, T, ST)                                                                                  \
    API void __kmpc_dispatch_init_##SUF(ident_t *loc, int32_t gtid, int32_t sched, T lb, T ub, ST st, ST chunk)   \
    {                                                                                                             \
        struct pimid_omp_pe *me = me_gtid(gtid);                                                                  \
        T lo = lb, hi = ub;                                                                                       \
        ST stride;                                                                                                \
        int32_t last = 0;                                                                                         \
        (void)loc;                                                                                                \
        (void)sched;                                                                                              \
        (void)chunk;                                                                                              \
        if (!me)                                                                                                  \
            return;                                                                                               \
        static_init_##SUF(SCH_STATIC, me->tid, me->nth, &last, &lo, &hi, &stride, st, 0);                         \
        me->d_lb = (int64_t)lo;                                                                                   \
        me->d_ub = (int64_t)hi;                                                                                   \
        me->d_st = (int64_t)st;                                                                                   \
        me->d_last = last;                                                                                        \
        me->d_done = st > 0 ? hi < lo : lo < hi;                                                                  \
    }                                                                                                             \
    API int32_t __kmpc_dispatch_next_##SUF(ident_t *loc, int32_t gtid, int32_t *plast, T *plb, T *pub, ST *pst)   \
    {                                                                                                             \
        struct pimid_omp_pe *me = me_gtid(gtid);                                                                  \
        (void)loc;                                                                                                \
        if (!me || me->d_done)                                                                                    \
            return 0;                                                                                             \
        *plb = (T)me->d_lb;                                                                                       \
        *pub = (T)me->d_ub;                                                                                       \
        if (pst)                                                                                                  \
            *pst = (ST)me->d_st;                                                                                  \
        if (plast)                                                                                                \
            *plast = me->d_last;                                                                                  \
        me->d_done = 1;                                                                                           \
        return 1;                                                                                                 \
    }                                                                                                             \
    API void __kmpc_dispatch_fini_##SUF(ident_t *loc, int32_t gtid)                                               \
    {                                                                                                             \
        (void)loc;                                                                                                \
        (void)gtid;                                                                                               \
    }

DISPATCH_API(4, int32_t, int32_t)
DISPATCH_API(4u, uint32_t, int32_t)
DISPATCH_API(8, int64_t, int64_t)
DISPATCH_API(8u, uint64_t, int64_t)

API void __kmpc_dispatch_deinit(ident_t *loc, int32_t gtid)
{
    (void)loc;
    (void)gtid;
}

/* ---- tasks: none run on the PEs; waiting for none is immediate ---- */

API int32_t __kmpc_omp_taskwait(ident_t *loc, int32_t gtid)
{
    (void)loc;
    (void)gtid;
    return 0;
}

API int32_t __kmpc_omp_taskyield(ident_t *loc, int32_t gtid, int end_part)
{
    (void)loc;
    (void)gtid;
    (void)end_part;
    return 0;
}

API void __kmpc_taskgroup(ident_t *loc, int32_t gtid)
{
    (void)loc;
    (void)gtid;
}

API void __kmpc_end_taskgroup(ident_t *loc, int32_t gtid)
{
    (void)loc;
    (void)gtid;
}

#define UNSUPPORTED(NAME, CODE) \
    API void NAME(void) { unsupported(CODE); }

UNSUPPORTED(__kmpc_omp_task_alloc, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_omp_target_task_alloc, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_omp_task, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_omp_task_with_deps, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_omp_task_begin_if0, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_omp_task_complete_if0, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_omp_wait_deps, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_taskloop, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_taskloop_5, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_task_reduction_init, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_taskred_init, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_task_reduction_get_th_data, PIMID_OMP_ERR_TASK)
UNSUPPORTED(__kmpc_ordered, PIMID_OMP_ERR_ORDERED)
UNSUPPORTED(__kmpc_end_ordered, PIMID_OMP_ERR_ORDERED)
UNSUPPORTED(__kmpc_doacross_init, PIMID_OMP_ERR_DOACROSS)
UNSUPPORTED(__kmpc_doacross_wait, PIMID_OMP_ERR_DOACROSS)
UNSUPPORTED(__kmpc_doacross_post, PIMID_OMP_ERR_DOACROSS)
UNSUPPORTED(__kmpc_doacross_fini, PIMID_OMP_ERR_DOACROSS)
UNSUPPORTED(__kmpc_copyprivate, PIMID_OMP_ERR_COPYPRIVATE)
UNSUPPORTED(__kmpc_alloc, PIMID_OMP_ERR_ALLOC)
UNSUPPORTED(__kmpc_aligned_alloc, PIMID_OMP_ERR_ALLOC)
UNSUPPORTED(__kmpc_free, PIMID_OMP_ERR_ALLOC)
UNSUPPORTED(omp_alloc, PIMID_OMP_ERR_ALLOC)
UNSUPPORTED(omp_aligned_alloc, PIMID_OMP_ERR_ALLOC)
UNSUPPORTED(omp_free, PIMID_OMP_ERR_ALLOC)
UNSUPPORTED(__kmpc_threadprivate_cached, PIMID_OMP_ERR_THREADPRIVATE)
UNSUPPORTED(__kmpc_threadprivate_register, PIMID_OMP_ERR_THREADPRIVATE)
UNSUPPORTED(omp_get_wtime, PIMID_OMP_ERR_WTIME)
UNSUPPORTED(omp_get_wtick, PIMID_OMP_ERR_WTIME)
UNSUPPORTED(omp_init_lock, PIMID_OMP_ERR_LOCK)
UNSUPPORTED(omp_set_lock, PIMID_OMP_ERR_LOCK)
UNSUPPORTED(omp_unset_lock, PIMID_OMP_ERR_LOCK)
UNSUPPORTED(omp_test_lock, PIMID_OMP_ERR_LOCK)
UNSUPPORTED(omp_destroy_lock, PIMID_OMP_ERR_LOCK)

/* ---- the OpenMP API on a PE ---- */

API int omp_get_thread_num(void)
{
    struct pimid_omp_pe *me = me_sp();
    return me ? me->tid : 0;
}

API int omp_get_num_threads(void)
{
    struct pimid_omp_pe *me = me_sp();
    return me ? me->nth : 1;
}

API int omp_get_max_threads(void)
{
    struct pimid_omp_pe *me = me_sp();

    if (!me)
        return 1;
    if (me->level > 0)
        return 1;
    if (me->def_nth > 0 && me->def_nth < me->team_size)
        return me->def_nth;
    return me->team_size;
}

API void omp_set_num_threads(int n)
{
    struct pimid_omp_pe *me = me_sp();

    if (me)
        me->def_nth = n;
}

API int omp_get_team_num(void)
{
    struct pimid_omp_pe *me = me_sp();
    return me ? me->team : 0;
}

API int omp_get_num_teams(void)
{
    struct pimid_omp_pe *me = me_sp();
    return me ? me->nteams : 1;
}

API int omp_get_team_size(int level)
{
    struct pimid_omp_pe *me = me_sp();

    if (level == 0)
        return 1;
    return me && level == me->level ? me->nth : (level == 1 ? 1 : -1);
}

API int omp_get_level(void)
{
    struct pimid_omp_pe *me = me_sp();
    return me ? me->level : 0;
}

API int omp_get_active_level(void)
{
    struct pimid_omp_pe *me = me_sp();
    return me && me->nth > 1 ? 1 : 0;
}

API int omp_in_parallel(void)
{
    struct pimid_omp_pe *me = me_sp();
    return me ? me->nth > 1 : 0;
}

API int omp_get_thread_limit(void)
{
    struct pimid_omp_pe *me = me_sp();
    return me ? me->team_size : 1;
}

API int omp_get_num_procs(void)
{
    return CUR ? (int)CUR->n_pes : 1;
}

API int omp_is_initial_device(void)
{
    return 0;
}

API int omp_get_device_num(void)
{
    return 0;
}

API int omp_in_final(void)
{
    return 1;
}

API int omp_get_dynamic(void)
{
    return 0;
}

API void omp_set_dynamic(int on)
{
    (void)on;
}

API int omp_get_nested(void)
{
    return 0;
}

API int omp_get_max_active_levels(void)
{
    return 1;
}

API int omp_get_cancellation(void)
{
    return 0;
}

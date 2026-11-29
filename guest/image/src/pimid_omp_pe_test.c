/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid-omp-pe-test: OpenMP's constructs in a PIM region, on the PE device (a full-system build: -DPIMID_FULL_SYSTEM,
 * libpimid.a and libpimid.wrap; compiled as C++11 like PIMID's kernels).
 *   (no argument)  the refusals, then the constructs;
 *   run            the constructs, between the ROI markers: loops of every schedule (static, dynamic, guided,
 *                  runtime; signed, unsigned, negative steps; nowait chains), sections, single, master, critical
 *                  (named and nested), atomic, a reduction of two variables, and malloc and free on every PE at
 *                  once. Every iteration must run once, on a PE, and the results must be exact;
 *   refuse WHAT    (used by the first form) a construct the PEs do not run: the program must stop with status 70
 *                  and a message naming it, without running it on the host.
 * Prints PIMID_OMP_PE_TEST ok|FAIL lines; exit status 0 when every check passed.
 */
#include <errno.h>
#include <omp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "libpimid.h"
#include "zsim_hooks.h"

extern "C" {
void *pimid_malloc(size_t size);
int pimid_get_num_pes(void);
void pimid_begin_pim_region(const char *name);
void pimid_end_pim_region(void);
}

#define N 4096
static int g_fail;
static int np;                  /* the PEs of the context */
static int *hits, *owner;       /* per iteration: how often it ran, and on which PE */

static void check(int ok, const char *what, const char *detail)
{
    printf("PIMID_OMP_PE_TEST %s %s%s%s\n", ok ? "ok" : "FAIL", what, detail ? ": " : "", detail ? detail : "");
    if (!ok)
        g_fail = 1;
}

static void reset(void)
{
    memset(hits, 0, N * sizeof(int));
    for (int i = 0; i < N; i++)
        owner[i] = -2;
}

static inline void mark(long i)
{
    __atomic_add_fetch(&hits[i], 1, __ATOMIC_RELAXED);
    owner[i] = pimid_pe_index();
}

/* every iteration i with want(i) ran once, on a PE; more than one PE took part when there are several */
static void verify(const char *what, int (*want)(int))
{
    char buf[200];
    int bad = 0, host = 0, pes[64] = {0}, used = 0;

    for (int i = 0; i < N; i++) {
        int w = want ? want(i) : 1;
        if (hits[i] != w)
            bad++;
        if (w && owner[i] < 0)
            host++;
        if (w && owner[i] >= 0 && owner[i] < 64 && !pes[owner[i]]++)
            used++;
    }
    snprintf(buf, sizeof(buf), "%d iterations wrong, %d off the PEs, %d of %d PEs took part", bad, host, used, np);
    check(!bad && !host && (np < 2 || used > 1), what, buf);
}

static int every3(int i)
{
    return (N - 1 - i) % 3 == 0;
}

static void loops(void)
{
    reset();
    #pragma omp parallel for schedule(dynamic) num_threads(np)
    for (int i = 0; i < N; i++)
        mark(i);
    verify("parallel for schedule(dynamic)", NULL);

    reset();
    #pragma omp parallel for schedule(dynamic, 7) num_threads(np)
    for (int i = 0; i < N; i++)
        mark(i);
    verify("parallel for schedule(dynamic, 7)", NULL);

    reset();
    #pragma omp parallel for schedule(monotonic: dynamic) num_threads(np)
    for (int i = 0; i < N; i++)
        mark(i);
    verify("parallel for schedule(monotonic: dynamic)", NULL);

    reset();
    #pragma omp parallel for schedule(guided) num_threads(np)
    for (int i = 0; i < N; i++)
        mark(i);
    verify("parallel for schedule(guided)", NULL);

    reset();
    #pragma omp parallel for schedule(guided, 5) num_threads(np)
    for (int i = 0; i < N; i++)
        mark(i);
    verify("parallel for schedule(guided, 5)", NULL);

    reset();
    #pragma omp parallel for schedule(static, 3) num_threads(np)
    for (int i = 0; i < N; i++)
        mark(i);
    verify("parallel for schedule(static, 3)", NULL);

    static const omp_sched_t kinds[] = { omp_sched_dynamic, omp_sched_guided, omp_sched_static, omp_sched_auto };
    static const char *const names[] = { "runtime: dynamic, 3", "runtime: guided, 2", "runtime: static",
                                         "runtime: auto" };
    static const int chunks[] = { 3, 2, 0, 0 };
    for (int k = 0; k < 4; k++) {
        omp_set_schedule(kinds[k], chunks[k]);
        reset();
        #pragma omp parallel for schedule(runtime) num_threads(np)
        for (int i = 0; i < N; i++)
            mark(i);
        verify(names[k], NULL);
    }

    reset();
    #pragma omp parallel for schedule(dynamic, 4) num_threads(np)
    for (unsigned long long i = 0; i < N; i++)
        mark((long)i);
    verify("unsigned loop, schedule(dynamic, 4)", NULL);

    reset();
    #pragma omp parallel for schedule(dynamic, 2) num_threads(np)
    for (long i = N - 1; i >= 0; i -= 3)
        mark(i);
    verify("negative step, schedule(dynamic, 2)", every3);

    reset();
    #pragma omp parallel for schedule(guided) num_threads(np)
    for (unsigned long long i = N; i > 0; i--)
        mark((long)(i - 1));
    verify("unsigned loop counting down, schedule(guided)", NULL);
}

/* 24 loops with nowait in one parallel construct: more than the launch's 16 work-sharing slots */
static void nowait_chain(void)
{
    static int *chain;
    char buf[160];
    int bad = 0;

    chain = (int *)pimid_malloc(24 * N * sizeof(int));
    memset(chain, 0, 24 * N * sizeof(int));
    reset();
    #pragma omp parallel num_threads(np)
    {
        for (int l = 0; l < 24; l++) {
            #pragma omp for schedule(dynamic, 3) nowait
            for (int i = 0; i < N; i++)
                __atomic_add_fetch(&chain[l * N + i], 1, __ATOMIC_RELAXED);
        }
        #pragma omp barrier
        #pragma omp for schedule(guided)
        for (int i = 0; i < N; i++)
            mark(i);
    }
    for (int i = 0; i < 24 * N; i++)
        bad += chain[i] != 1;
    snprintf(buf, sizeof(buf), "%d of %d iterations wrong", bad, 24 * N);
    check(!bad, "24 loops with nowait in one parallel construct", buf);
    verify("a loop after a barrier", NULL);
}

static void sections_single_master(void)
{
    int *sec = (int *)pimid_malloc(64 * sizeof(int));
    int *cnt = sec + 16;
    char buf[200];
    int ok = 1;

    memset(sec, 0, 64 * sizeof(int));
    #pragma omp parallel sections num_threads(np)
    {
        #pragma omp section
        { __atomic_add_fetch(&sec[0], 1, __ATOMIC_RELAXED); sec[8] = pimid_pe_index(); }
        #pragma omp section
        { __atomic_add_fetch(&sec[1], 1, __ATOMIC_RELAXED); sec[9] = pimid_pe_index(); }
        #pragma omp section
        { __atomic_add_fetch(&sec[2], 1, __ATOMIC_RELAXED); sec[10] = pimid_pe_index(); }
        #pragma omp section
        { __atomic_add_fetch(&sec[3], 1, __ATOMIC_RELAXED); sec[11] = pimid_pe_index(); }
        #pragma omp section
        { __atomic_add_fetch(&sec[4], 1, __ATOMIC_RELAXED); sec[12] = pimid_pe_index(); }
    }
    for (int k = 0; k < 5; k++)
        ok &= sec[k] == 1 && sec[8 + k] >= 0;
    snprintf(buf, sizeof(buf), "5 sections ran %d %d %d %d %d times, on PEs %d %d %d %d %d", sec[0], sec[1], sec[2],
             sec[3], sec[4], sec[8], sec[9], sec[10], sec[11], sec[12]);
    check(ok, "parallel sections", buf);

    memset(sec, 0, 64 * sizeof(int));
    #pragma omp parallel num_threads(np)
    {
        #pragma omp sections
        {
            #pragma omp section
            __atomic_add_fetch(&sec[0], 1, __ATOMIC_RELAXED);
            #pragma omp section
            __atomic_add_fetch(&sec[1], 1, __ATOMIC_RELAXED);
            #pragma omp section
            __atomic_add_fetch(&sec[2], 1, __ATOMIC_RELAXED);
        }
        for (int k = 0; k < 10; k++) {
            #pragma omp single
            cnt[0]++;
        }
        for (int k = 0; k < 10; k++) {
            #pragma omp single nowait
            __atomic_add_fetch(&cnt[1], 1, __ATOMIC_RELAXED);
        }
        #pragma omp master
        { cnt[2]++; cnt[3] = omp_get_thread_num(); }
        if (omp_get_thread_num() != pimid_pe_index() || omp_get_num_threads() != pimid_pe_count())
            __atomic_add_fetch(&cnt[4], 1, __ATOMIC_RELAXED);
    }
    snprintf(buf, sizeof(buf), "sections %d %d %d, single %d (nowait %d) of 10, master %d time(s) on thread %d, "
             "%d PE(s) with a wrong thread number", sec[0], sec[1], sec[2], cnt[0], cnt[1], cnt[2], cnt[3], cnt[4]);
    check(sec[0] == 1 && sec[1] == 1 && sec[2] == 1 && cnt[0] == 10 && cnt[1] == 10 && cnt[2] == 1 && cnt[3] == 0 &&
          cnt[4] == 0, "sections, single, master, thread numbers in a parallel construct", buf);
}

static void critical_atomic_reduction(void)
{
    long *c = (long *)pimid_malloc(16 * sizeof(long));
    long double *ld = (long double *)(c + 8);
    double a = 0, b = 0, want = 0;
    char buf[200];

    memset(c, 0, 16 * sizeof(long));
    *ld = 0;
    #pragma omp parallel num_threads(np)
    {
        for (int k = 0; k < 200; k++) {
            #pragma omp critical
            c[0]++;
            #pragma omp critical(outer)
            {
                #pragma omp critical(inner)
                c[1]++;
                c[2]++;
            }
            #pragma omp atomic
            *ld += 1.0L;
        }
    }
    snprintf(buf, sizeof(buf), "critical %ld, named and nested %ld %ld, atomic (long double) %.0Lf; want %d each",
             c[0], c[1], c[2], *ld, 200 * np);
    check(c[0] == 200 * np && c[1] == 200 * np && c[2] == 200 * np && *ld == 200.0L * np,
          "critical, named critical nested, atomic on long double", buf);

    for (int i = 0; i < N; i++)
        want += (double)i;
    #pragma omp parallel for schedule(dynamic, 16) reduction(+: a, b) num_threads(np)
    for (int i = 0; i < N; i++) {
        a += (double)i;
        b += 2.0 * (double)i;
    }
    snprintf(buf, sizeof(buf), "a %.0f (want %.0f), b %.0f (want %.0f)", a, want, b, 2 * want);
    check(a == want && b == 2 * want, "reduction(+: a, b) with schedule(dynamic, 16)", buf);
}

/* malloc and free on every PE at once, small blocks and blocks of 64 KiB (from the context's PE heap, which main()
 * makes 4 MiB unless PIMID_PE_HEAP_KB is given); then a block larger than the PE heap, which must be NULL on every PE */
static void heap(void)
{
    long *ok = (long *)pimid_malloc(4096);
    char buf[160];
    long big = 0;

    ok[0] = ok[1] = 0;
    #pragma omp parallel num_threads(np)
    {
        for (int k = 0; k < 50; k++) {
            char *a = (char *)malloc(100 + k), *b = (char *)malloc(64 << 10);
            int good = a && b && pimid_pe_index() >= 0;
            if (good) {
                for (int i = 0; i < 100 + k; i++)
                    a[i] = (char)(i * 7 + k);
                for (int i = 0; i < (64 << 10); i += 512)
                    b[i] = (char)(i * 3 + k);
                for (int i = 0; i < 100 + k; i++)
                    good &= a[i] == (char)(i * 7 + k);
                for (int i = 0; i < (64 << 10); i += 512)
                    good &= b[i] == (char)(i * 3 + k);
            }
            free(a);
            free(b);
            __atomic_add_fetch(&ok[good ? 0 : 1], 1, __ATOMIC_RELAXED);
        }
    }
    snprintf(buf, sizeof(buf), "%ld of %d malloc/free rounds right, %ld wrong", ok[0], 50 * np, ok[1]);
    check(ok[0] == 50 * np && !ok[1], "malloc and free on every PE at once", buf);
    #pragma omp parallel num_threads(np)
    {
        char *p = (char *)malloc((size_t)64 << 20);   /* above the PE heap: NULL, no system call */
        __atomic_add_fetch(&big, p == NULL && pimid_pe_index() >= 0, __ATOMIC_RELAXED);
        free(p);
    }
    snprintf(buf, sizeof(buf), "%ld of %d PEs got NULL for 64 MiB", big, np);
    check(big == np, "a block larger than the PE heap", buf);
}

/* ---- refusals: each in a process of its own ---- */

static int refuse_child(const char *what)
{
    int *x;

    alarm(120);                 /* a construct neither refused nor run must not hang the check */
    x = (int *)pimid_malloc(4096);
    pimid_begin_pim_region("refuse");
    np = pimid_get_num_pes();
    if (!strcmp(what, "task")) {
        #pragma omp parallel num_threads(np)
        {
            #pragma omp task
            x[0]++;
        }
    } else if (!strcmp(what, "task-in-single")) {         /* one PE refuses; the others wait at the barrier */
        #pragma omp parallel num_threads(np)
        {
            #pragma omp single
            {
                #pragma omp task
                x[0]++;
                #pragma omp taskwait
            }
        }
    } else if (!strcmp(what, "ordered")) {
        #pragma omp parallel for ordered num_threads(np)
        for (int i = 0; i < 64; i++) {
            #pragma omp ordered
            x[i]++;
        }
    } else if (!strcmp(what, "nested")) {
        #pragma omp parallel num_threads(np)
        {
            #pragma omp parallel num_threads(2)
            __atomic_add_fetch(&x[1], 1, __ATOMIC_RELAXED);
        }
    } else if (!strcmp(what, "heap")) {                  /* a block far above the reserve: a mapping of its own */
        #pragma omp parallel num_threads(np)
        {
            char *p = (char *)malloc((size_t)64 << 20);
            if (p)
                p[0] = 1;
            __atomic_add_fetch(&x[3], p != NULL, __ATOMIC_RELAXED);
            free(p);
        }
    } else if (!strcmp(what, "copyprivate")) {
        #pragma omp parallel num_threads(np)
        {
            int v;
            #pragma omp single copyprivate(v)
            v = 7;
            __atomic_add_fetch(&x[2], v, __ATOMIC_RELAXED);
        }
    } else {
        return 2;
    }
    pimid_end_pim_region();
    printf("NOT REFUSED: %s ran\n", what);
    return 0;
}

static void refusal(const char *what, const char *expect)
{
    char out[4096], buf[600];
    int p[2], st = 0;
    ssize_t n, got = 0;
    pid_t k;

    if (pipe(p))
        return;
    k = fork();
    if (k == 0) {
        dup2(p[1], 1);
        dup2(p[1], 2);
        close(p[0]);
        execl("/proc/self/exe", "pimid-omp-pe-test", "refuse", what, (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    while (got < (ssize_t)sizeof(out) - 1 && (n = read(p[0], out + got, sizeof(out) - 1 - got)) > 0)
        got += n;
    out[got] = 0;
    close(p[0]);
    waitpid(k, &st, 0);
    {
        char *m = strstr(out, "FATAL: ");
        char *e = m ? strchr(m, '\n') : NULL;
        if (e)
            *e = 0;
        snprintf(buf, sizeof(buf), "exit %d; %.500s", WIFEXITED(st) ? WEXITSTATUS(st) : -1, m ? m : out);
    }
    check(WIFEXITED(st) && WEXITSTATUS(st) == 70 && strstr(out, expect) && !strstr(out, "NOT REFUSED"), what, buf);
}

static void run(void)
{
    zsim_roi_begin();
    np = pimid_get_num_pes();
    if (np < 1) {
        check(0, "device", "no PE device");
        zsim_roi_end();
        return;
    }
    hits = (int *)pimid_malloc(2 * N * sizeof(int));
    owner = hits + N;
    loops();
    nowait_chain();
    sections_single_master();
    critical_atomic_reduction();
    heap();
    zsim_roi_end();
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    setenv("PIMID_PE_HEAP_KB", "4096", 0);   /* the heap check's 64 KiB blocks on every PE at once */
    if (argc > 2 && !strcmp(argv[1], "refuse"))
        return refuse_child(argv[2]);
    if (argc < 2) {
        refusal("task", "FATAL: a task construct");
        refusal("task-in-single", "FATAL: a task construct");
        refusal("ordered", "FATAL: a loop with the ordered clause");
        refusal("nested", "FATAL: a nested parallel region");
        refusal("copyprivate", "FATAL: a single construct with copyprivate");
    }
    if (argc < 2 || !strcmp(argv[1], "run"))
        run();
    return g_fail;
}

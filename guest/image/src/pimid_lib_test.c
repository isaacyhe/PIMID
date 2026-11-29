/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid-lib-test: checks of libpimid and the driver's WAIT.
 *   relaunch  a second pimid_launch while one runs is refused (EBUSY) and the running launch is unharmed;
 *   handles   two contexts in one process: each launch runs on its own context's PE stacks, a context
 *             closed meanwhile harms neither, and launches on both run at once;
 *   poll      (one guest CPU) a polling WAIT leaves the CPU to another process: the launch ends when that
 *             process runs, long before the 5 s alarm.
 * With none of these names among the arguments, all three. Prints PIMID_LIB_TEST ok|FAIL lines; exit status 0 when every check passed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include "libpimid.h"
#include "pimid.h"

static int g_fail;

static void check(int ok, const char *what, const char *detail)
{
    printf("PIMID_LIB_TEST %s %s%s%s\n", ok ? "ok" : "FAIL", what, detail ? ": " : "", detail ? detail : "");
    if (!ok)
        g_fail = 1;
}

struct shared {
    volatile uint32_t go;          /* the PEs wait for it */
    volatile uint32_t arrived;     /* PEs that started */
    volatile int32_t idx[64];      /* pimid_pe_index() of PE slot i */
    volatile int32_t cnt[64];      /* pimid_pe_count() */
    volatile uint64_t sp[64];      /* a stack address of the PE */
    volatile uint64_t tag[64];     /* the launch's argument tag */
};

struct arg {
    struct shared *s;
    uint64_t tag;
    int wait_go;
};

static void pe_record(void *p)
{
    struct arg *a = p;
    int i = pimid_pe_index();
    volatile int local = 0;

    __atomic_add_fetch(&a->s->arrived, 1, __ATOMIC_ACQ_REL);
    while (a->wait_go && !a->s->go)
        __builtin_ia32_pause();
    if (i >= 0 && i < 64) {
        a->s->idx[i] = i;
        a->s->cnt[i] = pimid_pe_count();
        a->s->sp[i] = (uint64_t)(uintptr_t)&local;
        a->s->tag[i] = a->tag;
    }
}

static struct shared *new_shared(pimid_t *d)
{
    struct shared *s = pimid_alloc(d, sizeof(*s));
    if (s)
        memset((void *)s, 0, sizeof(*s));
    return s;
}

static int verify(struct shared *s, unsigned n, uint64_t tag, char *buf, size_t len)
{
    int ok = 1;

    for (unsigned i = 0; i < n; i++)
        ok &= s->idx[i] == (int32_t)i && s->cnt[i] == (int32_t)n && s->tag[i] == tag;
    for (unsigned i = 0; i < n; i++)
        for (unsigned j = i + 1; j < n; j++)
            ok &= s->sp[i] / 65536 != s->sp[j] / 65536;     /* each PE on a stack block of its own */
    snprintf(buf, len, "%u PEs: index/count/tag %s, stacks %s", n, ok ? "right" : "WRONG", ok ? "distinct" : "?");
    return ok;
}

static void t_relaunch(void)
{
    struct pimid_info info;
    struct pimid_status st;
    struct arg *a1, *a2;
    struct shared *s;
    char buf[256];
    int r;
    pimid_t *d = pimid_open(0);

    if (!d) {
        check(0, "relaunch", strerror(errno));
        return;
    }
    pimid_query(d, &info);
    s = new_shared(d);
    a1 = pimid_alloc(d, 2 * sizeof(*a1));     /* the arguments in memory the launch pins */
    a2 = a1 + 1;
    *a1 = (struct arg){ s, 0x1111, 1 };
    *a2 = (struct arg){ s, 0x2222, 0 };
    r = pimid_launch(d, pe_record, a1, info.ctx_pes);
    while (r == 0 && s->arrived < info.ctx_pes)
        usleep(1000);
    {
        int r2 = pimid_launch(d, pe_record, a2, 1);         /* while the first runs */
        snprintf(buf, sizeof(buf), "second launch while one runs: %d (%s)", r2, r2 ? strerror(-r2) : "accepted");
        check(r == 0 && r2 == -EBUSY, "relaunch refused", buf);
    }
    s->go = 1;
    r = pimid_wait(d, &st);
    check(r == 0 && verify(s, info.ctx_pes, 0x1111, buf, sizeof(buf)), "relaunch: the running launch unharmed", buf);
    r = pimid_launch(d, pe_record, a2, 1);                   /* after the wait: accepted */
    r = r ? r : pimid_wait(d, &st);
    check(r == 0 && s->tag[0] == 0x2222, "relaunch: a launch after the wait", NULL);
    pimid_close(d);
}

static void t_handles(void)
{
    struct pimid_info i1, i2;
    struct pimid_status st;
    struct shared *s1, *s2, *s3;
    struct arg *a, *b;
    char buf[256];
    pimid_t *d1, *d2, *d3;
    int r, ok;

    d1 = pimid_open(2);
    d2 = pimid_open(1);
    if (!d1 || !d2) {
        check(0, "handles", "two contexts (2 and 1 PEs) could not be opened: the device needs 3 PEs");
        return;
    }
    pimid_query(d1, &i1);
    pimid_query(d2, &i2);
    s1 = new_shared(d1);
    s2 = new_shared(d2);
    a = pimid_alloc(d1, sizeof(*a));               /* the arguments in memory the launches pin */
    b = pimid_alloc(d2, sizeof(*b));
    *a = (struct arg){ s1, 0xd1, 0 };
    r = pimid_launch(d1, pe_record, a, 2);        /* 2 PEs on d1 while d2 (1 PE) is open */
    r = r ? r : pimid_wait(d1, &st);
    ok = r == 0 && verify(s1, 2, 0xd1, buf, sizeof(buf));
    check(ok, "handles: launch on the first of two contexts", buf);
    *b = (struct arg){ s2, 0xd2, 0 };
    r = pimid_launch(d2, pe_record, b, 1);
    r = r ? r : pimid_wait(d2, &st);
    ok = r == 0 && verify(s2, 1, 0xd2, buf, sizeof(buf));
    check(ok && s1->sp[0] / 65536 != s2->sp[0] / 65536, "handles: launch on the second, on stacks of its own", buf);
    pimid_close(d2);
    memset((void *)s1, 0, sizeof(*s1));
    *a = (struct arg){ s1, 0xd1d1, 0 };
    r = pimid_launch(d1, pe_record, a, 2);        /* the other context closed */
    r = r ? r : pimid_wait(d1, &st);
    check(r == 0 && verify(s1, 2, 0xd1d1, buf, sizeof(buf)), "handles: launch after the other context closed", buf);
    /* two contexts launched at once */
    d3 = pimid_open(1);
    if (!d3) {
        check(0, "handles: a third context", strerror(errno));
        pimid_close(d1);
        return;
    }
    s3 = new_shared(d3);
    memset((void *)s1, 0, sizeof(*s1));
    {
        struct arg *a3 = pimid_alloc(d3, sizeof(*a3));
        struct pimid_status st3;
        int r1, r3;
        *a = (struct arg){ s1, 0xa1, 1 };
        *a3 = (struct arg){ s3, 0xa3, 0 };
        r1 = pimid_launch(d1, pe_record, a, 2);
        r3 = pimid_launch(d3, pe_record, a3, 1);
        r3 = r3 ? r3 : pimid_wait(d3, &st3);         /* d3's launch ends while d1's PEs still wait */
        s1->go = 1;
        r1 = r1 ? r1 : pimid_wait(d1, &st);
        ok = r1 == 0 && r3 == 0 && verify(s1, 2, 0xa1, buf, sizeof(buf));
        ok = ok && verify(s3, 1, 0xa3, buf, sizeof(buf));
        check(ok, "handles: launches on two contexts at once", buf);
    }
    pimid_close(d3);
    pimid_close(d1);
}

static volatile sig_atomic_t g_alarm;
static volatile uint32_t *g_flag;

static void on_alarm(int sig)
{
    (void)sig;
    g_alarm = 1;
    if (g_flag)
        *g_flag = 1;           /* the other process never ran: release the PE here so the test ends */
}

static void pe_wait_flag(void *p)
{
    volatile uint32_t *f = p;

    while (!*f)
        __builtin_ia32_pause();
}

static void t_poll(void)
{
    volatile uint32_t *flag = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE,
                                   -1, 0);
    struct pimid_status st;
    struct timespec t0, t1;
    struct sigaction sa;
    char buf[256];
    double s;
    pid_t b;
    int r;
    pimid_t *d;

    if (flag == MAP_FAILED) {
        check(0, "poll", strerror(errno));
        return;
    }
    *flag = 0;
    b = fork();
    if (b == 0) {              /* the other process: it releases the PE once it runs */
        usleep(100000);
        *flag = 1;
        _exit(0);
    }
    d = pimid_open(1);
    if (!d) {
        check(0, "poll", strerror(errno));
        return;
    }
    pimid_pin(d, (const void *)flag, 4096, 1);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);
    g_flag = flag;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    r = pimid_launch(d, pe_wait_flag, (void *)flag, 1);
    alarm(5);
    r = r ? r : pimid_wait_poll(d, &st);
    alarm(0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    s = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
    snprintf(buf, sizeof(buf), "the polling WAIT returned %d after %.3f s; %s", r, s,
             g_alarm ? "the other process did not run before the alarm" : "the other process ran");
    check(r == 0 && !g_alarm, "poll leaves the CPU to other tasks", buf);
    waitpid(b, NULL, 0);
    pimid_close(d);
}

int main(int argc, char **argv)
{
    int r = 0, h = 0, p = 0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int i = 1; i < argc; i++) {   /* other arguments (the ones a run adds) are ignored */
        r |= !strcmp(argv[i], "relaunch");
        h |= !strcmp(argv[i], "handles");
        p |= !strcmp(argv[i], "poll");
    }
    if (!r && !h && !p)
        r = h = p = 1;
    if (r)
        t_relaunch();
    if (h)
        t_handles();
    if (p)
        t_poll();
    return g_fail;
}

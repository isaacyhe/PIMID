/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid-pe-review: regression probes of /dev/pimid0's isolation and lifetime rules (raw ioctls, no libpimid).
 *   uaf       a PE writes a page its process then unmaps; new mappings must not get the PE's writes, and the PE's
 *             next write ends the launch with a page fault
 *   uafx      as uaf, with the new mapping in another process
 *   spin      PE 0 faults while PE 1 waits for it: the fault ends the launch, WAIT returns
 *   orphan    the context's owner exits while its launch runs: the launch ends; a child holding the fd can neither
 *             launch, wait nor destroy
 *   bigrange  a 2 TiB pin range is refused, without a kernel warning
 *   forkcow none|present|pin
 *             a fork while a PE writes a private page: undeclared (the launch ends with a range fault), declared
 *             present, or declared and pinned: the child's copy never changes, the parent keeps the PE's writes
 *   pollhog   a polled WAIT on one guest CPU lets another process run
 *   present   PIMID_RANGE_PRESENT pins the present pages of THP and hugetlbfs mappings
 *   cache     a second launch with the same ranges reuses their pins; a range the kernel invalidated is pinned again
 * Each launch declares the program's text, the PE stacks and the control page. Prints PIMID_PE_REVIEW PASS|FAIL
 * lines; exit status 0 when every check passed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <asm/prctl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/klog.h>
#include <time.h>

#include "pimid.h"

extern char __executable_start[], etext[];
static int g_fail;

static void verdict(int ok, const char *what, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void verdict(int ok, const char *what, const char *fmt, ...)
{
    char b[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    printf("PIMID_PE_REVIEW %s %s: %s\n", ok ? "PASS" : "FAIL", what, b);
    fflush(stdout);
    if (!ok)
        g_fail = 1;
}

__asm__(".text\n.globl pe_exit\npe_exit:\n\tud2\n");
extern char pe_exit[];

#define STK 65536
#define MAXPE 8

struct ctl {
    volatile uint64_t ready, go, done, stop, seen;
    volatile uint32_t *p;
    volatile uint64_t *counter;
};

static int fd = -1;
static uint8_t *stacks;
static struct ctl *c;

static void *map(size_t n)
{
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(2);
    }
    return p;
}

static unsigned ctx_open(unsigned n)
{
    struct pimid_context_req r = { .n_pes = n };

    fd = open("/dev/pimid0", O_RDWR);
    if (fd < 0 || ioctl(fd, PIMID_IOC_CREATE_CONTEXT, &r)) {
        printf("PIMID_PE_REVIEW open/create failed: %s\n", strerror(errno));
        exit(2);
    }
    stacks = map((size_t)MAXPE * STK);
    c = map(4096);
    return r.pe_count;
}

static int launch(void *fn, void *arg, unsigned n, struct pimid_range *extra, unsigned n_extra)
{
    struct pimid_range rg[9];
    struct pimid_launch_req q;
    unsigned long fsb = 0;
    unsigned nr = 0;

    for (unsigned i = 0; i < n; i++)
        *(uint64_t *)(stacks + (size_t)(i + 1) * STK - 8) = (uint64_t)(uintptr_t)pe_exit;
    rg[nr++] = (struct pimid_range){ (uintptr_t)stacks, (uint64_t)MAXPE * STK, PIMID_RANGE_WRITE, 0 };
    rg[nr++] = (struct pimid_range){ (uintptr_t)c, 4096, PIMID_RANGE_WRITE, 0 };
    rg[nr++] = (struct pimid_range){ (uintptr_t)__executable_start, (uintptr_t)etext - (uintptr_t)__executable_start, 0, 0 };
    for (unsigned k = 0; k < n_extra; k++)
        rg[nr++] = extra[k];
    syscall(SYS_arch_prctl, ARCH_GET_FS, &fsb);
    memset(&q, 0, sizeof(q));
    q.entry = (uintptr_t)fn;
    q.arg = (uintptr_t)arg;
    q.exit_rip = (uintptr_t)pe_exit;
    q.stack_base = (uintptr_t)stacks;
    q.stack_stride = STK;
    q.stack_pad = 8;
    q.fs_base = fsb;
    q.ranges = (uintptr_t)rg;
    q.n_ranges = nr;
    q.n_pes = n;
    return ioctl(fd, PIMID_IOC_LAUNCH, &q) ? -errno : 0;
}

static int wait_launch(struct pimid_wait_req *w, int poll)
{
    memset(w, 0, sizeof(*w));
    w->flags = poll ? PIMID_WAIT_POLL : 0;
    return ioctl(fd, PIMID_IOC_WAIT, w) ? -errno : 0;
}

static void on_alarm(int s) { (void)s; }

static void no_restart_alarm(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;   /* no SA_RESTART: the ioctl returns EINTR */
    sigaction(SIGALRM, &sa, NULL);
}

/* ---- PE functions: no libc, no TLS ---- */

__attribute__((noinline)) void pe_uaf(struct ctl *k)
{
    volatile uint32_t *p = k->p;

    p[1] = 0x12345678;          /* a write: the PE's TLB now holds a writable translation of p */
    k->seen = p[0];
    k->ready = 1;
    while (!k->go)
        ;
    for (int i = 0; i < 1024; i++)
        p[i] = 0xA5A5A5A5u;
    k->done = 1;
}

__attribute__((noinline)) void pe_spin(struct ctl *k, unsigned long i)
{
    if (i == 0)
        *(volatile int *)0x10 = 1;      /* PE 0 faults */
    else
        while (!k->stop)                /* PE 1 waits for PE 0 (a barrier would) */
            ;
}

__attribute__((noinline)) void pe_count(struct ctl *k)
{
    while (!k->stop)
        (*k->counter)++;
}

__attribute__((noinline)) void pe_waitflag(struct ctl *k)
{
    while (!*k->counter)
        ;
}

__attribute__((noinline)) void pe_nop(struct ctl *k)
{
    (void)k;
}

/* ---- probes ---- */

static long scan(uint32_t *q, size_t pages)
{
    long hits = 0;

    for (size_t pg = 0; pg < pages; pg++) {
        uint32_t *w = q + pg * 1024;
        int n = 0;
        for (int i = 0; i < 1024; i++)
            n += w[i] == 0xA5A5A5A5u;
        if (n)
            hits++;
    }
    return hits;
}

static int t_uaf(int other_process)
{
    struct pimid_wait_req w;
    int to_child[2], to_parent[2];
    pid_t child = -1;
    const size_t pages = 512;
    char b;

    if (other_process) {
        if (pipe(to_child) || pipe(to_parent))
            return 2;
        child = fork();
        if (child == 0) {
            uint32_t *q;
            read(to_child[0], &b, 1);               /* the parent has unmapped its page */
            q = map(pages * 4096);                  /* fresh frames for this process */
            for (size_t i = 0; i < pages * 1024; i++)
                q[i] = 0;
            write(to_parent[1], "2", 1);
            read(to_child[0], &b, 1);               /* the parent's PE has written */
            {
                long h = scan(q, pages);
                verdict(h == 0, "uafx frames", "%ld of %zu pages of another process hold the PE's pattern", h, pages);
                _exit(h != 0);
            }
        }
    }
    ctx_open(1);
    c->p = map(4096);
    memset((void *)c->p, 0x11, 4096);
    {
        struct pimid_range pr = { (uintptr_t)c->p, 4096, PIMID_RANGE_WRITE | PIMID_RANGE_PRESENT, 0 };
        if (launch(pe_uaf, c, 1, &pr, 1)) {
            printf("PIMID_PE_REVIEW uaf launch failed\n");
            return 2;
        }
    }
    if (0) {
        printf("PIMID_PE_REVIEW uaf launch failed\n");
        return 2;
    }
    while (!c->ready)
        usleep(1000);
    printf("PIMID_PE_REVIEW uaf: PE read p[0]=0x%llx; the process now unmaps p (%p)\n", (unsigned long long)c->seen,
           (void *)c->p);
    {
        uintptr_t pa = (uintptr_t)c->p;
        munmap((void *)c->p, 4096);
        if (other_process) {
            int st = 0;
            write(to_child[1], "1", 1);
            read(to_parent[0], &b, 1);
            c->go = 1;
            wait_launch(&w, 0);
            verdict(w.status == PIMID_ST_FAULT && w.fault_vector == 14 && (w.fault_addr & ~4095ull) == pa, "uafx launch",
                    "status %u, vector %u, address 0x%llx (the unmapped page 0x%lx): the PE's write after munmap faulted",
                    w.status, w.fault_vector, (unsigned long long)w.fault_addr, (unsigned long)pa);
            write(to_child[1], "3", 1);
            waitpid(child, &st, 0);
            if (!WIFEXITED(st) || WEXITSTATUS(st))
                g_fail = 1;
        } else {
            uint32_t *q = map(pages * 4096);
            long h;
            for (size_t i = 0; i < pages * 1024; i++)
                q[i] = 0;
            c->go = 1;
            wait_launch(&w, 0);
            h = scan(q, pages);
            verdict(w.status == PIMID_ST_FAULT && w.fault_vector == 14 && (w.fault_addr & ~4095ull) == pa && h == 0, "uaf",
                    "status %u, vector %u, address 0x%llx (the unmapped page 0x%lx); %ld of %zu new pages hold the PE's"
                    " pattern", w.status, w.fault_vector, (unsigned long long)w.fault_addr, (unsigned long)pa, h, pages);
        }
    }
    return 0;
}

static int t_spin(void)
{
    struct pimid_wait_req w;
    int r;

    if (ctx_open(2) < 2) {
        printf("PIMID_PE_REVIEW spin needs 2 PEs\n");
        return 2;
    }
    no_restart_alarm();
    launch(pe_spin, c, 2, NULL, 0);
    alarm(5);
    r = wait_launch(&w, 0);
    alarm(0);
    verdict(r == 0 && w.status == PIMID_ST_FAULT && w.fault_pe == 0 && w.fault_vector == 14 && w.fault_addr == 0x10 &&
            (w.fault_error & PIMID_FAULT_ERR_RANGE), "spin",
            "WAIT %d (%s), status %u, fault PE %u vector %u error 0x%x address 0x%llx: PE 0's fault ended the launch while"
            " PE 1 waited", r, r ? strerror(-r) : "ok", w.status, w.fault_pe, w.fault_vector, w.fault_error,
            (unsigned long long)w.fault_addr);
    c->stop = 1;
    return 0;
}

static int t_orphan(void)
{
    int done[2];
    pid_t a;
    char b;

    if (pipe(done))
        return 2;
    a = fork();
    if (a == 0) {                                   /* A: owns the context */
        volatile uint64_t *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE,
                                         -1, 0);
        struct pimid_range r = { (uintptr_t)shared, 4096, PIMID_RANGE_WRITE, 0 };
        pid_t cpid;

        close(done[0]);
        ctx_open(1);
        c->counter = shared;
        if (launch(pe_count, c, 1, &r, 1)) {
            printf("PIMID_PE_REVIEW orphan launch failed\n");
            _exit(2);
        }
        while (*shared < 1000)
            ;
        cpid = fork();
        if (cpid == 0) {                            /* C: holds A's fd and the shared page */
            struct pimid_wait_req w;
            uint64_t c1, c2, c3, c4;
            int r1, r2;

            usleep(300000);                         /* A has exited by now */
            c1 = *shared;
            usleep(300000);
            c2 = *shared;
            {
                int r3;
                verdict(c2 == c1, "orphan stop", "owner exited; the PE counter %llu -> %llu", (unsigned long long)c1,
                        (unsigned long long)c2);
                r1 = launch(pe_nop, c, 1, NULL, 0);
                no_restart_alarm();
                alarm(1);
                r2 = wait_launch(&w, 0);
                alarm(0);
                r3 = ioctl(fd, PIMID_IOC_DESTROY_CONTEXT) ? -errno : 0;
                c3 = *shared;
                usleep(200000);
                c4 = *shared;
                verdict(r1 == -EPERM && r2 == -EPERM && r3 == -EPERM && c4 == c3, "orphan fd",
                        "a child holding the owner's fd: LAUNCH %d, WAIT %d, DESTROY %d (-EPERM is %d); counter %llu -> %llu",
                        r1, r2, r3, -EPERM, (unsigned long long)c3, (unsigned long long)c4);
                _exit(g_fail);
            }
        }
        _exit(0);                                   /* A exits with its launch running */
    }
    close(done[1]);
    waitpid(a, NULL, 0);
    read(done[0], &b, 1);                           /* EOF once C has exited */
    usleep(100000);
    return 0;
}

static int t_bigrange(void)
{
    struct pimid_range r = { 0x100000, 2ull << 40, 0, 0 };
    int ret;

    ctx_open(1);
    ret = launch(pe_nop, c, 1, &r, 1);
    if (!ret) {
        struct pimid_wait_req w;
        wait_launch(&w, 0);
    }
    {
        static char kbuf[1 << 20];
        int n = klogctl(3, kbuf, sizeof(kbuf) - 1);
        char *l, *save = NULL;
        char seen[200] = "none";
        int warned = 0;
        if (n > 0) {
            kbuf[n] = 0;
            for (l = strtok_r(kbuf, "\n", &save); l; l = strtok_r(NULL, "\n", &save))
                if (!warned && (strstr(l, "WARNING: CPU") || strstr(l, "kvmalloc"))) {
                    warned = 1;
                    snprintf(seen, sizeof(seen), "%s", l);
                }
        }
        verdict(ret == -E2BIG && !warned, "bigrange", "LAUNCH with a 2 TiB range: %d (%s); kernel warning: %s", ret,
                ret ? strerror(-ret) : "accepted", seen);
    }
    return 0;
}

/* fork while a PE writes a private page of the parent: whose memory does the PE write? */
static int t_forkcow(const char *how)
{
    volatile uint64_t *x = map(4096);
    struct pimid_range r = { (uintptr_t)x, 4096, PIMID_RANGE_WRITE, 0 };
    struct pimid_wait_req w;
    int go[2];
    pid_t k;
    char b;

    if (!strcmp(how, "present"))
        r.flags |= PIMID_RANGE_PRESENT;
    ctx_open(1);
    c->counter = x;
    launch(pe_count, c, 1, &r, strcmp(how, "none") ? 1 : 0);
    if (!strcmp(how, "none")) {             /* x is not declared: the PE's first write ends the launch */
        wait_launch(&w, 0);
        verdict(w.status == PIMID_ST_FAULT && w.fault_vector == 14 && (w.fault_error & PIMID_FAULT_ERR_RANGE) &&
                w.fault_addr == (uintptr_t)x, "forkcow none", "status %u, vector %u, error 0x%x, address 0x%llx: an"
                " undeclared page ends the launch", w.status, w.fault_vector, w.fault_error, (unsigned long long)w.fault_addr);
        return 0;
    }
    while (x[0] < 100000)
        ;
    if (pipe(go))
        return 2;
    k = fork();
    if (k == 0) {
        uint64_t v1 = x[0], v2, v3, v4;
        usleep(200000);
        v2 = x[0];
        read(go[0], &b, 1);                 /* the parent has written its copy */
        v3 = x[0];
        usleep(200000);
        v4 = x[0];
        verdict(v2 == v1 && v4 == v3, "forkcow child", "%s: the child's private copy %llu -> %llu, after the parent's"
                " write %llu -> %llu", how, (unsigned long long)v1, (unsigned long long)v2, (unsigned long long)v3,
                (unsigned long long)v4);
        _exit(g_fail);
    }
    usleep(300000);
    x[1] = 1;                               /* the parent writes its page: a copy-on-write break */
    {
        uint64_t p1 = x[0], p2;
        usleep(200000);
        p2 = x[0];
        verdict(p2 > p1, "forkcow parent", "%s: after its own write the parent's page %llu -> %llu", how,
                (unsigned long long)p1, (unsigned long long)p2);
    }
    write(go[1], "1", 1);
    {
        int st = 0;
        waitpid(k, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st))
            g_fail = 1;
    }
    c->stop = 1;
    wait_launch(&w, 0);
    verdict(w.status == PIMID_ST_DONE, "forkcow launch", "%s: launch status %u", how, w.status);
    return 0;
}

/* 1 guest CPU: A polls WAIT while the launch ends only when B (another process) runs */
static int t_pollhog(void)
{
    volatile uint64_t *flag = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    struct pimid_range r = { (uintptr_t)flag, 4096, PIMID_RANGE_WRITE, 0 };
    struct pimid_wait_req w;
    struct timespec t0, t1;
    pid_t b;
    int ret;

    *flag = 0;
    b = fork();
    if (b == 0) {
        usleep(100000);
        *flag = 1;            /* releases the PE */
        _exit(0);
    }
    ctx_open(1);
    c->counter = flag;
    launch(pe_waitflag, c, 1, &r, 1);
    no_restart_alarm();
    alarm(5);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    ret = wait_launch(&w, 1);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    alarm(0);
    verdict(ret == 0 && w.status == PIMID_ST_DONE && *flag, "pollhog", "WAIT(poll) %d (%s) after %.3f s, status %u;"
            " the other process %s", ret, ret ? strerror(-ret) : "ok",
            (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9, w.status, *flag ? "ran" : "never ran");
    if (ret) {
        ret = wait_launch(&w, 0);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        printf("PIMID_PE_REVIEW pollhog: then WAIT(interrupt) %d, status %u at %.3f s\n", ret, w.status,
               (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9);
    }
    waitpid(b, NULL, 0);
    return 0;
}

static unsigned long long pinned(void *p, size_t n, unsigned flags)
{
    struct pimid_range r = { (uintptr_t)p, n, flags, 0 };
    struct pimid_wait_req w;
    int ret = launch(pe_nop, c, 1, &r, 1);

    if (ret)
        return (unsigned long long)ret;
    wait_launch(&w, 0);
    return w.pinned_pages;
}

static int t_present(void)
{
    const size_t sz = 8u << 20;
    unsigned long long base;
    uint8_t *raw, *thp, *huge;
    FILE *f;
    char line[256];

    ctx_open(1);
    base = pinned(c, 0, 0);                         /* the library-like ranges alone: stacks + ctl */
    raw = mmap(NULL, sz + (2u << 20), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    thp = (uint8_t *)(((uintptr_t)raw + (2u << 20) - 1) & ~(uintptr_t)((2u << 20) - 1));
    madvise(thp, sz, MADV_HUGEPAGE);
    for (size_t i = 0; i < sz; i += 4096)
        thp[i] = 1;
    f = fopen("/proc/self/smaps_rollup", "r");
    while (f && fgets(line, sizeof(line), f))
        if (!strncmp(line, "AnonHugePages", 13))
            printf("PIMID_PE_REVIEW present: %s", line);
    if (f)
        fclose(f);
    {
        unsigned long long a = pinned(thp, sz, PIMID_RANGE_PRESENT), b = pinned(thp, sz, 0);
        verdict(a == base + 2048 && b == base + 2048, "present thp", "8 MiB THP: PRESENT pins %llu pages, plain %llu"
                " (base %llu; expected base + 2048)", a, b, base);
    }
    f = fopen("/proc/sys/vm/nr_hugepages", "w");
    if (f) {
        fputs("8\n", f);
        fclose(f);
    }
    huge = mmap(NULL, 4u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
    if (huge == MAP_FAILED) {
        printf("PIMID_PE_REVIEW present: no hugetlb pages (%s)\n", strerror(errno));
        return 0;
    }
    for (size_t i = 0; i < (4u << 20); i += 4096)
        huge[i] = 1;
    {
        unsigned long long a = pinned(huge, 4u << 20, PIMID_RANGE_PRESENT), b = pinned(huge, 4u << 20, 0);
        verdict(a == base + 1024 && b == base + 1024, "present hugetlb", "4 MiB hugetlbfs: PRESENT pins %llu pages, plain"
                " %llu (base %llu; expected base + 1024)", a, b, base);
    }
    return 0;
}

/* the pin cache: a second launch with the same ranges reuses their pins; a range whose mapping changed is pinned again */
static int t_cache(void)
{
    uint8_t *buf = map(4 * 4096);
    struct pimid_range r = { (uintptr_t)buf, 4 * 4096, PIMID_RANGE_WRITE | PIMID_RANGE_PRESENT, 0 };
    struct pimid_wait_req w1, w2, w3;

    ctx_open(1);
    launch(pe_nop, c, 1, &r, 1);
    wait_launch(&w1, 0);
    launch(pe_nop, c, 1, &r, 1);
    wait_launch(&w2, 0);
    mprotect(buf, 4096, PROT_READ);           /* the kernel invalidates the range's translations */
    mprotect(buf, 4096, PROT_READ | PROT_WRITE);
    launch(pe_nop, c, 1, &r, 1);
    wait_launch(&w3, 0);
    verdict(w1.status == PIMID_ST_DONE && w2.status == PIMID_ST_DONE && w3.status == PIMID_ST_DONE &&
            w2.ranges_cached == w1.ranges_cached + w1.ranges_pinned && w2.ranges_pinned == 0 && w3.ranges_pinned >= 1 &&
            w1.pinned_pages == w2.pinned_pages, "cache",
            "launch 1: %u ranges cached, %u pinned (%llu pages); launch 2: %u cached, %u pinned (%llu pages); after an"
            " mprotect: %u cached, %u pinned", w1.ranges_cached, w1.ranges_pinned, (unsigned long long)w1.pinned_pages,
            w2.ranges_cached, w2.ranges_pinned, (unsigned long long)w2.pinned_pages, w3.ranges_cached, w3.ranges_pinned);
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2)
        return 2;
    if (!strcmp(argv[1], "uaf"))
        t_uaf(0);
    else if (!strcmp(argv[1], "uafx"))
        t_uaf(1);
    else if (!strcmp(argv[1], "spin"))
        t_spin();
    else if (!strcmp(argv[1], "orphan"))
        t_orphan();
    else if (!strcmp(argv[1], "bigrange"))
        t_bigrange();
    else if (!strcmp(argv[1], "forkcow") && argc > 2)
        t_forkcow(argv[2]);
    else if (!strcmp(argv[1], "pollhog"))
        t_pollhog();
    else if (!strcmp(argv[1], "present"))
        t_present();
    else if (!strcmp(argv[1], "cache"))
        t_cache();
    else
        return 2;
    return g_fail;
}

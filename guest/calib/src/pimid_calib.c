/* pimid-calib: microbenchmarks for the kernel event costs of PIMID's system mode (params/os/<profile>.yaml, event_cycles).
 *
 * The same static binary runs natively (the machine a profile is fitted against) and inside the Linux guest under
 * PIMID. The simulator's region-of-interest markers (magic ops 1025 / 1026) and its event-counter marker (magic op
 * 3099 | id << 32) are compiled in. Each is the instruction `xchg %rcx, %rcx`, which does nothing on a real CPU, so the
 * native run executes the same code. Every marker sits outside the two clock reads of a sample.
 *
 * usage: pimid-calib [options] GROUP[,GROUP...]
 *   --scale native|sim   operation counts and sample counts (default native; sim = sizes the simulator runs in seconds)
 *   --reps N             samples per row (default: 15 native, 3 sim)
 *   --cpus LIST          CPUs to use, comma separated; the first runs the measured thread, the others the helper threads
 *                        and the peer of pipex (default: the CPUs the process may run on, in order)
 *   --threads LIST       helper-thread counts of the shootdown group (default 1,3,7, limited by the CPUs given)
 *   --scrub-mb N         cache scrub before each cold sample (default 512 native, 0 sim: the simulator starts the region
 *                        of interest with empty caches, so the cold group runs first and alone)
 *   --cold-mb N          region of the cold group (default 256 native, 4 sim)
 *   --cold-row ROW       simulator scale: the one row of the cold group this run measures (clear4k_cold, copy4k_cold,
 *                        copy4k_cold_movsq; default clear4k_cold)
 *   --no-roi             do not issue the region-of-interest markers (the run then needs the runner's own markers)
 *   --uclamp N           natively: the utilization clamp minimum (0..1024) set on this process and inherited by every
 *                        process and thread it starts (default 1024: the cpufreq governor runs each CPU the suite uses
 *                        at its highest clock while one of its tasks is there, also a CPU that just woke from idle;
 *                        idle states are not changed). 0: the governor's own choice. Not used in the simulator.
 *   (each option can also be written NAME=VALUE, e.g. scale=sim reps=3)
 * groups: entry fault fork mm shoot mem memcold tlb hw move tick all (all = every group except memcold and move)
 *
 * Output: lines starting with "CALIB ", parsed by guest/calib/calib_results.py:
 *   CALIB info KEY VALUE                      once per run (scale, cpus, page size, ...)
 *   CALIB sys KEY VALUE                       the system: kernel, command line, vulnerabilities, CPU flags of interest
 *   CALIB ghz GROUP VALUE                     the core clock under load, from a chain of dependent imul (3 cycles each)
 *   CALIB sample ROW K NS_PER_OP OPS          one timed sample
 *   CALIB row ROW MEDIAN MIN MAX N OPS        the row's summary (ns per operation)
 *   CALIB aux ROW KEY VALUE                   side values a row reports (counts, checks)
 *   CALIB mark ID ROW K b|e OPS               which marker brackets which sample (printed at the end)
 *   CALIB skip ROW REASON                     a row that cannot run here (e.g. one NUMA node)
 *   CALIB info clock_hold ...                 natively: the utilization clamp requested and in effect
 *   CALIB done RC
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <dirent.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- simulator markers (no-ops natively) ---- */
#define CALIB_OP_ROI_BEGIN 1025UL
#define CALIB_OP_ROI_END 1026UL
#define CALIB_OP_SYS_MARK 3099UL
static inline void calib_op(uint64_t op) {
    __asm__ __volatile__("" ::: "memory");
    __asm__ __volatile__("xchg %%rcx, %%rcx" : : "c"(op));
    __asm__ __volatile__("" ::: "memory");
}
/* the runner looks for this string to know that the program places its own region of interest */
static const char calib_roi_marker[] __attribute__((used)) = "[HOOKS] ROI begin";

/* ---- settings ---- */
static int g_sim, g_reps = -1, g_roi = 1, g_uclamp = 1024;
static int g_cpus[256], g_ncpu;
static int g_threads[16], g_nthreads;
static long g_scrub_mb = -1, g_cold_mb = -1;

static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}
static long S(long native, long sim) { return g_sim ? sim : native; }   /* a count at the chosen scale */
static int R(void) { return g_reps > 0 ? g_reps : (g_sim ? 3 : 15); }

/* ---- markers and samples ---- */
#define MAXMARK 65536
struct mrec { const char* row; int k; long ops; char be; };
static struct mrec g_mk[MAXMARK];
static unsigned g_nmk;
static const char* keep_name(const char* row) {   /* row names outlive the caller's buffers (printed at the end) */
    static const char* names[512];
    static int n;
    for (int i = 0; i < n; i++) if (!strcmp(names[i], row)) return names[i];
    if (n < 512) return names[n++] = strdup(row);
    return "?";
}
static void mark(const char* row, int k, long ops, char be) {
    if (g_nmk + 1 >= MAXMARK) return;
    unsigned id = ++g_nmk;
    g_mk[id].row = keep_name(row); g_mk[id].k = k; g_mk[id].ops = ops; g_mk[id].be = be;
    calib_op(((uint64_t)id << 32) | CALIB_OP_SYS_MARK);
}
#define MAXS 512
static double g_s[MAXS];
static int g_ns;
static const char* g_row;
static long g_ops;
static double g_t0;
static void row_probe(const char* row);
static void row_begin(const char* row, long ops) { row_probe(row); g_row = row; g_ops = ops; g_ns = 0; }
/* a sample: k < 0 is the warm-up (timed and marked like the others, not counted in the summary) */
static inline void smp_b(int k) { mark(g_row, k, g_ops, 'b'); g_t0 = now_ns(); }
static inline void smp_e(int k) {
    double t1 = now_ns();
    mark(g_row, k, g_ops, 'e');
    double per = (t1 - g_t0) / (double)g_ops;
    printf("CALIB sample %s %d %.3f %ld\n", g_row, k, per, g_ops);
    if (k >= 0 && g_ns < MAXS) g_s[g_ns++] = per;
}
static int cmpd(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y; }
static void ghz_after(const char* row);
static void row_end(void) {
    ghz_after(g_row);
    if (!g_ns) return;
    double v[MAXS];
    memcpy(v, g_s, sizeof(double) * g_ns);
    qsort(v, g_ns, sizeof(double), cmpd);
    double med = (g_ns & 1) ? v[g_ns / 2] : 0.5 * (v[g_ns / 2 - 1] + v[g_ns / 2]);
    printf("CALIB row %s %.3f %.3f %.3f %d %ld\n", g_row, med, v[0], v[g_ns - 1], g_ns, g_ops);
}
static void aux(const char* row, const char* key, double v) { printf("CALIB aux %s %s %.4f\n", row, key, v); }
static void skip(const char* row, const char* why) { printf("CALIB skip %s %s\n", row, why); }

/* ---- CPUs, threads ---- */
static int g_pin_fail;
static void pin_to(int cpu) {
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    if (sched_setaffinity(0, sizeof s, &s)) g_pin_fail++;
}
static volatile int g_stop;
static volatile unsigned long g_sink[64 * 8] __attribute__((aligned(64)));
static pthread_t g_th[64];
static int g_nth;
static void* spinner(void* a) {
    long i = (long)a;
    pin_to(g_cpus[1 + i]);
    while (!g_stop) g_sink[i * 8]++;
    return 0;
}
static void spinners_start(int T) {
    g_stop = 0;
    for (long i = 0; i < T; i++) pthread_create(&g_th[i], 0, spinner, (void*)i);
    g_nth = T;
    usleep(20000);
}
static void spinners_stop(void) {
    g_stop = 1;
    for (int i = 0; i < g_nth; i++) pthread_join(g_th[i], 0);
    g_nth = 0;
}

/* the core clock under load: dependent imul, 3 cycles each on the x86 cores of interest */
static void ghz_n(const char* name, long n) {
    unsigned long x = 3;
    double t0 = now_ns();
    for (long i = 0; i < n; i += 8)
        __asm__ volatile("imul %0,%0\nimul %0,%0\nimul %0,%0\nimul %0,%0\nimul %0,%0\nimul %0,%0\nimul %0,%0\nimul %0,%0" : "+r"(x) : : "cc");
    double t1 = now_ns();
    printf("CALIB ghz %s %.4f\n", name, 3.0 * (double)n / (t1 - t0));
}
static void preheat(void);
static void ghz(const char* grp) { preheat(); ghz_n(grp, S(30000000, 200000)); }
/* natively the clock is probed again right before and right after each row (frequency scaling moves it between and
 * within rows); a group starts with 300 ms of load so the clock has settled */
static void row_probe(const char* row) { if (!g_sim) ghz_n(row, 3000000); }
static void ghz_after(const char* row) {
    if (g_sim) return;
    char n[96];
    snprintf(n, sizeof n, "%s@after", row);
    ghz_n(n, 3000000);
}
static void preheat(void) {
    if (g_sim) return;
    double t0 = now_ns();
    volatile unsigned long x = 0;
    while (now_ns() - t0 < 3e8) for (int i = 0; i < 10000; i++) x += (unsigned long)i;
}

static char* region(size_t n) {
    char* p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { printf("CALIB error mmap %zu errno %d\n", n, errno); fflush(stdout); exit(3); }
    madvise(p, n, MADV_NOHUGEPAGE);   /* 4 KB pages: one fault per page */
    return p;
}
static void touch_all(char* p, size_t n, char v) { for (size_t i = 0; i < n; i += 4096) p[i] = v; }

/* natively: hold the clock of every CPU the suite uses. The schedutil governor sets a CPU's clock from the utilization
 * of the tasks there; a CPU that mostly waits (the pipex peer) is otherwise left at its lowest clock, which then runs its
 * whole wake-up path slowly. A utilization clamp minimum of 1024 makes the governor ask for the highest clock whenever
 * one of the suite's tasks is runnable on a CPU. It needs no privilege, it is inherited across fork and threads, and
 * it leaves the idle states alone. */
struct calib_sched_attr {
    uint32_t size, sched_policy;
    uint64_t sched_flags;
    int32_t sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime, sched_deadline, sched_period;
    uint32_t sched_util_min, sched_util_max;
};
static void clock_hold(void) {
    if (g_sim) return;
    if (g_uclamp <= 0) { printf("CALIB info clock_hold none (the governor's own choice)\n"); return; }
    struct calib_sched_attr a;
    memset(&a, 0, sizeof a);
    a.size = sizeof a;
    a.sched_flags = 0x08 | 0x10 | 0x20 | 0x40;   /* KEEP_POLICY | KEEP_PARAMS | UTIL_CLAMP_MIN | UTIL_CLAMP_MAX */
    a.sched_util_min = (uint32_t)(g_uclamp > 1024 ? 1024 : g_uclamp);
    a.sched_util_max = 1024;
    int rc = (int)syscall(SYS_sched_setattr, 0, &a, 0), err = rc ? errno : 0;
    struct calib_sched_attr g;
    memset(&g, 0, sizeof g);
    int rg = (int)syscall(SYS_sched_getattr, 0, &g, sizeof g, 0);
    printf("CALIB info clock_hold uclamp_min requested %u set %u rc %d errno %d\n", a.sched_util_min, rg ? 0 : g.sched_util_min, rc, err);
}
/* the clock right after a wake-up, natively: 2000 untimed pipe round trips between the two CPUs of pipex right after
 * its row; each side times 600 dependent imul (1800 cycles) as soon as its read returns. Medians in GHz, as aux of
 * pipex: peer_ghz_after_wake (the peer CPU), self_ghz_after_wake (the measured CPU). */
static double imul_ghz(void) {
    unsigned long x = 3;
    double t0 = now_ns();
    for (int i = 0; i < 600; i += 8)
        __asm__ volatile("imul %0,%0\nimul %0,%0\nimul %0,%0\nimul %0,%0\nimul %0,%0\nimul %0,%0\nimul %0,%0\nimul %0,%0" : "+r"(x) : : "cc");
    double t1 = now_ns();
    return 1800.0 / (t1 - t0);
}
static void pipe_clock(const char* row) {
    enum { NCLK = 2000 };
    int a[2], b[2];
    double* g = mmap(0, sizeof(double) * 2 * NCLK, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (g == MAP_FAILED || pipe(a) || pipe(b)) return;
    char x = 1;
    pid_t c = fork();
    if (c == 0) {
        pin_to(g_cpus[1]);
        close(a[1]); close(b[0]);
        for (int i = 0; i < NCLK && read(a[0], &x, 1) == 1; i++) { g[NCLK + i] = imul_ghz(); if (write(b[1], &x, 1) != 1) break; }
        _exit(0);
    }
    close(a[0]); close(b[1]);
    for (int i = 0; i < NCLK; i++) { if (write(a[1], &x, 1) != 1 || read(b[0], &x, 1) != 1) break; g[i] = imul_ghz(); }
    close(a[1]); close(b[0]);
    waitpid(c, 0, 0);
    qsort(g, NCLK, sizeof(double), cmpd);
    qsort(g + NCLK, NCLK, sizeof(double), cmpd);
    aux(row, "self_ghz_after_wake", g[NCLK / 2]);
    aux(row, "peer_ghz_after_wake", g[NCLK + NCLK / 2]);
    aux(row, "peer_ghz_after_wake_p10", g[NCLK + NCLK / 10]);
    munmap(g, sizeof(double) * 2 * NCLK);
}

/* ================= group entry: kernel entry and exit ================= */
static void sigh(int s) { (void)s; }
static void t_pipe(const char* row, int cross) {
    int a[2], b[2];
    if (pipe(a) || pipe(b)) { skip(row, "pipe"); return; }
    long N = S(20000, 300);
    char x = 1;
    pid_t c = fork();
    if (c == 0) {
        if (cross) pin_to(g_cpus[1]);
        close(a[1]); close(b[0]);
        while (read(a[0], &x, 1) == 1) if (write(b[1], &x, 1) != 1) break;
        _exit(0);
    }
    close(a[0]); close(b[1]);
    for (int i = 0; i < 50; i++) if (write(a[1], &x, 1) != 1 || read(b[0], &x, 1) != 1) break;
    row_begin(row, N);
    for (int k = -1; k < R(); k++) {
        smp_b(k);
        for (long i = 0; i < N; i++) if (write(a[1], &x, 1) != 1 || read(b[0], &x, 1) != 1) break;
        smp_e(k);
    }
    row_end();
    close(a[1]); close(b[0]);
    waitpid(c, 0, 0);
}
static void g_entry(void) {
    ghz("entry");
    long N = S(100000, 2000);
    row_begin("syscall", N);   /* getppid: SYSCALL, SWAPGS x2, SYSRET and the shortest real handler */
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) syscall(SYS_getppid); smp_e(k); }
    row_end();
    row_begin("syscall_ni", N);   /* a number no system call has: entry, dispatch, -ENOSYS, exit */
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) syscall(1000); smp_e(k); }
    row_end();
    /* signal to self: delivery (signal frame with the FPU state), handler, rt_sigreturn (return through IRET) */
    signal(SIGUSR1, sigh);
    N = S(20000, 300);
    pid_t me = getpid();
    row_begin("sig", N);
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) kill(me, SIGUSR1); smp_e(k); }
    row_end();
    /* sched_yield between two processes on one CPU: per operation two context switches (address-space switch, FPU
     * state) and two system calls; the peer counts its own yields so the switch rate is checked */
    {
        volatile unsigned long* cnt = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        *cnt = 0;
        pid_t c = fork();
        if (c == 0) { cnt[1] = (unsigned long)sched_getcpu(); for (;;) { sched_yield(); (*cnt)++; } }
        N = S(20000, 300);
        for (int i = 0; i < 100; i++) sched_yield();
        row_begin("yield", N);
        unsigned long c0 = *cnt;
        long done = 0;
        for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) sched_yield(); smp_e(k); done += N; }
        row_end();
        aux("yield", "peer_yields_per_op", (double)(*cnt - c0) / (double)done);
        aux("yield", "peer_cpu", (double)cnt[1]);   /* the peer must share the measured thread's CPU */
        aux("yield", "self_cpu", (double)sched_getcpu());
        kill(c, SIGKILL);
        waitpid(c, 0, 0);
        munmap((void*)cnt, 4096);
    }
    t_pipe("pipe", 0);   /* one byte each way, peer on the same CPU: 2 switches + 4 system calls per round trip */
    if (g_ncpu > 1) { t_pipe("pipex", 1); if (!g_sim) pipe_clock("pipex"); }   /* peer on another CPU: a wake-up of an idle CPU per message */
    else skip("pipex", "one_cpu");
}

/* ================= group fault: exceptions (page faults) ================= */
static void g_fault(void) {
    ghz("fault");
    size_t n = (size_t)S(16, 1) << 20, pages = n >> 12;
    /* read of a never-touched anonymous page: exception, the shared zero page is mapped, IRET; nothing cleared */
    row_begin("zfault", (long)pages);
    for (int k = -1; k < R(); k++) {
        char* p = region(n);
        volatile char s = 0;
        smp_b(k);
        for (size_t i = 0; i < n; i += 4096) s += ((volatile char*)p)[i];
        smp_e(k);
        (void)s;
        munmap(p, n);
    }
    row_end();
    /* first write: exception, a page allocated and cleared (clear_page), mapped, IRET */
    row_begin("fault", (long)pages);
    for (int k = -1; k < R(); k++) {
        char* p = region(n);
        smp_b(k); touch_all(p, n, 1); smp_e(k);
        munmap(p, n);
    }
    row_end();
    /* a write to a mapped, writable page: the baseline of the loop itself */
    {
        char* p = region(n);
        touch_all(p, n, 1);
        row_begin("touch", (long)pages);
        for (int k = -1; k < R(); k++) { smp_b(k); touch_all(p, n, (char)(k + 3)); smp_e(k); }
        row_end();
        munmap(p, n);
    }
    /* copy-on-write: the child is alive (paused), the parent writes every page: allocate, copy (copy_mc / rep movs),
     * flush the old translation, IRET */
    row_begin("cowfault", (long)pages);
    for (int k = -1; k < R(); k++) {
        char* p = region(n);
        touch_all(p, n, 1);
        pid_t c = fork();
        if (c == 0) { pause(); _exit(0); }
        smp_b(k); touch_all(p, n, 3); smp_e(k);
        kill(c, SIGKILL); waitpid(c, 0, 0);
        munmap(p, n);
    }
    row_end();
    /* write-protect fault with reuse: the child has exited, so each page has one user and is made writable, no copy */
    row_begin("wpfault", (long)pages);
    for (int k = -1; k < R(); k++) {
        char* p = region(n);
        touch_all(p, n, 1);
        pid_t c = fork();
        if (c == 0) _exit(0);
        waitpid(c, 0, 0);
        smp_b(k); touch_all(p, n, 4); smp_e(k);
        munmap(p, n);
    }
    row_end();
}

/* ================= group fork ================= */
static void g_fork(void) {
    ghz("fork");
    const long mb[2] = {S(4, 1), S(64, 8)};
    static const char* rf[2] = {"fork_small", "fork_large"};
    static const char* rw[2] = {"exitwait_small", "exitwait_large"};
    for (int z = 0; z < 2; z++) {
        size_t n = (size_t)mb[z] << 20;
        char* p = region(n);
        touch_all(p, n, 1);
        aux(rf[z], "pages", (double)(n >> 12));
        row_probe(rf[z]);
        double sf[MAXS], sw[MAXS];
        int nf = 0;
        int reps = g_sim ? R() : (R() < 21 ? 21 : R());
        for (int k = -1; k < reps; k++) {
            /* fork() of a process with n bytes touched; the child exits at once; then its exit + waitpid */
            mark(rf[z], k, 1, 'b');
            double t0 = now_ns();
            pid_t c = fork();
            if (c == 0) _exit(0);
            double t1 = now_ns();
            mark(rf[z], k, 1, 'e');
            mark(rw[z], k, 1, 'b');
            double t2 = now_ns();
            waitpid(c, 0, 0);
            double t3 = now_ns();
            mark(rw[z], k, 1, 'e');
            printf("CALIB sample %s %d %.3f 1\n", rf[z], k, t1 - t0);
            printf("CALIB sample %s %d %.3f 1\n", rw[z], k, t3 - t2);
            if (k >= 0 && nf < MAXS) { sf[nf] = t1 - t0; sw[nf] = t3 - t2; nf++; }
            touch_all(p, n, (char)k);   /* write-protect faults (reuse) outside the samples: the next fork copies writable PTEs again */
        }
        g_row = rf[z]; g_ops = 1; g_ns = nf; memcpy(g_s, sf, sizeof(double) * nf); row_end();
        g_row = rw[z]; g_ops = 1; g_ns = nf; memcpy(g_s, sw, sizeof(double) * nf); row_end();
        munmap(p, n);
    }
}

/* ================= group mm: address-space operations ================= */
static void mm_rows(const char* sfx) {
    char r1[32], r2[32], r3[32], r4[32], r5[32], r6[32];
    snprintf(r1, sizeof r1, "mprot_ro%s", sfx); snprintf(r2, sizeof r2, "mprot_rw%s", sfx);
    snprintf(r3, sizeof r3, "munmap%s", sfx); snprintf(r4, sizeof r4, "mprot1%s", sfx);
    snprintf(r5, sizeof r5, "dontneed1%s", sfx); snprintf(r6, sizeof r6, "mapunmap1%s", sfx);
    size_t n = (size_t)S(4, 1) << 20, pages = n >> 12;
    int reps = g_sim ? R() : (R() < 21 ? 21 : R());
    double s1[MAXS], s2[MAXS], s3[MAXS];
    row_probe(r1);
    int m = 0;
    for (int k = -1; k < reps; k++) {
        char* p = region(n);
        touch_all(p, n, 1);
        double t0, t1, t2, t3;
        mark(r1, k, (long)pages, 'b'); t0 = now_ns();
        mprotect(p, n, PROT_READ);
        t1 = now_ns(); mark(r1, k, (long)pages, 'e');
        mark(r2, k, (long)pages, 'b'); t1 = now_ns();
        mprotect(p, n, PROT_READ | PROT_WRITE);
        t2 = now_ns(); mark(r2, k, (long)pages, 'e');
        mark(r3, k, (long)pages, 'b'); t2 = now_ns();
        munmap(p, n);
        t3 = now_ns(); mark(r3, k, (long)pages, 'e');
        printf("CALIB sample %s %d %.3f %zu\nCALIB sample %s %d %.3f %zu\nCALIB sample %s %d %.3f %zu\n",
               r1, k, (t1 - t0) / pages, pages, r2, k, (t2 - t1) / pages, pages, r3, k, (t3 - t2) / pages, pages);
        if (k >= 0 && m < MAXS) { s1[m] = (t1 - t0) / pages; s2[m] = (t2 - t1) / pages; s3[m] = (t3 - t2) / pages; m++; }
    }
    g_ops = (long)pages; g_ns = m;
    g_row = r1; memcpy(g_s, s1, sizeof(double) * m); row_end();
    g_row = r2; memcpy(g_s, s2, sizeof(double) * m); row_end();
    g_row = r3; memcpy(g_s, s3, sizeof(double) * m); row_end();
    long N = S(20000, 200);
    volatile char* q = (volatile char*)region(4096);
    *q = 1;
    /* one page made read-only and writable again, then written: per system call (two per iteration); each
     * mprotect flushes the page's translation (INVLPG locally, IPIs to the other CPUs this address space runs on) */
    row_begin(r4, 2 * N);
    for (int k = -1; k < R(); k++) {
        smp_b(k);
        for (long i = 0; i < N; i++) { mprotect((void*)q, 4096, PROT_READ); mprotect((void*)q, 4096, PROT_READ | PROT_WRITE); *q = (char)i; }
        smp_e(k);
    }
    row_end();
    /* write one page, then MADV_DONTNEED it: a first-touch fault, the unmap and one flush per iteration */
    row_begin(r5, N);
    for (int k = -1; k < R(); k++) {
        smp_b(k);
        for (long i = 0; i < N; i++) { *q = (char)i; madvise((void*)q, 4096, MADV_DONTNEED); }
        smp_e(k);
    }
    row_end();
    munmap((void*)q, 4096);
    /* mmap + write + munmap of one page */
    row_begin(r6, N);
    for (int k = -1; k < R(); k++) {
        smp_b(k);
        for (long i = 0; i < N; i++) {
            volatile char* t = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            *t = 1;
            munmap((void*)t, 4096);
        }
        smp_e(k);
    }
    row_end();
}
static void g_mm(void) { ghz("mm"); mm_rows(""); }
/* the same with T threads of this process spinning in user mode on other CPUs: every flush is a TLB shootdown */
static void g_shoot(void) {
    ghz("shoot");
    for (int i = 0; i < g_nthreads; i++) {
        int T = g_threads[i];
        char sfx[16];
        snprintf(sfx, sizeof sfx, "_t%d", T);
        if (T + 1 > g_ncpu) {
            char r[48];
            snprintf(r, sizeof r, "mprot1%s", sfx);
            skip(r, "not_enough_cpus");
            continue;
        }
        spinners_start(T);
        mm_rows(sfx);
        spinners_stop();
    }
}

/* ================= group mem: the page clear and copy instructions ================= */
static char g_a4[4096] __attribute__((aligned(4096))), g_b4[4096] __attribute__((aligned(4096)));
static inline void clear4k(void* d) { unsigned long c = 4096; __asm__ volatile("rep stosb" : "+D"(d), "+c"(c) : "a"(0) : "memory"); }
static inline void copy4k_b(void* d, void* s) { unsigned long c = 4096; __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(c) : : "memory"); }
static inline void copy4k_q(void* d, void* s) { unsigned long c = 512; __asm__ volatile("rep movsq" : "+D"(d), "+S"(s), "+c"(c) : : "memory"); }
static void g_mem(void) {
    ghz("mem");
    long N = S(100000, 1000);
    memset(g_a4, 1, 4096); memset(g_b4, 2, 4096);
    row_begin("clear4k_hot", N);   /* rep stosb, 4 KB in the L1: clear_page / clear_user with ERMS */
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) clear4k(g_a4); smp_e(k); }
    row_end();
    row_begin("copy4k_hot", N);   /* rep movsb: memcpy / copy_user with FSRM */
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) copy4k_b(g_b4, g_a4); smp_e(k); }
    row_end();
    row_begin("copy4k_hot_movsq", N);   /* rep movsq: copy_page with REP_GOOD */
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) copy4k_q(g_b4, g_a4); smp_e(k); }
    row_end();
}
static char *g_ca, *g_cb, *g_cs;
static size_t g_cn, g_csn;
static void g_memcold_prepare(void) {   /* before the region of interest: the simulator's caches are empty at its start */
    long mb = g_cold_mb > 0 ? g_cold_mb : S(256, 4);
    long scrub = g_scrub_mb >= 0 ? g_scrub_mb : S(512, 0);
    g_cn = (size_t)mb << 20; g_csn = (size_t)scrub << 20;
    g_ca = region(g_cn); g_cb = region(g_cn); g_cs = g_csn ? region(g_csn) : 0;
    touch_all(g_ca, g_cn, 1); touch_all(g_cb, g_cn, 2);
    if (g_cs) touch_all(g_cs, g_csn, 0);
}
static const char* g_cold_row;   /* simulator: the one cold row of this run (--cold-row) */
static void g_memcold(void) {
    size_t np = g_cn >> 12;
    int reps = g_sim ? 1 : R();
    const char* rows[3] = {"clear4k_cold", "copy4k_cold", "copy4k_cold_movsq"};
    for (int r = 0; r < 3; r++) {
        /* simulator: only the first pass after the region of interest begins is cold, so a run measures one row */
        if (g_sim && strcmp(rows[r] + 0, g_cold_row ? g_cold_row : "clear4k_cold")) continue;
        row_begin(rows[r], (long)np);
        for (int k = 0; k < reps; k++) {
            if (g_cs) for (size_t i = 0; i < g_csn; i += 64) g_cs[i]++;
            smp_b(k);
            if (r == 0) for (size_t i = 0; i < np; i++) clear4k(g_ca + (i << 12));
            else if (r == 1) for (size_t i = 0; i < np; i++) copy4k_b(g_cb + (i << 12), g_ca + (i << 12));
            else for (size_t i = 0; i < np; i++) copy4k_q(g_ca + (i << 12), g_cb + (i << 12));
            smp_e(k);
        }
        row_end();
    }
    munmap(g_ca, g_cn); munmap(g_cb, g_cn);
    if (g_cs) munmap(g_cs, g_csn);
}

/* ================= group tlb: a page walk per access ================= */
static uint64_t g_rs = 88172645463325252ull;
static uint64_t rnd(void) { g_rs ^= g_rs << 13; g_rs ^= g_rs >> 7; g_rs ^= g_rs << 17; return g_rs; }
#define NODE(base, i) ((base) + ((size_t)(i) << 12) + ((((size_t)(i) * 37) & 63) << 6))
static void chase(const char* row, void* first, long n, int reps) {
    row_begin(row, n);
    void* volatile keep;
    for (int k = -1; k < reps; k++) {
        void* q = first;
        smp_b(k);
        for (long i = 0; i < n; i++) q = *(void**)q;
        smp_e(k);
        keep = q;
    }
    (void)keep;
    row_end();
}
static void g_tlb(void) {
    ghz("tlb");
    size_t NP = 16384;   /* 64 MB of 4 KB pages, one 64-byte node per page: 1 MB of lines, more pages than a second-level TLB holds */
    char* sp = region(NP << 12);
    char* dn = region(NP << 6);
    uint32_t* ord = malloc(NP * sizeof(uint32_t));
    for (size_t i = 0; i < NP; i++) ord[i] = (uint32_t)i;
    for (size_t i = NP - 1; i > 0; i--) { size_t j = rnd() % (i + 1); uint32_t t = ord[i]; ord[i] = ord[j]; ord[j] = t; }
    for (size_t k = 0; k < NP; k++) {
        *(void**)NODE(sp, ord[k]) = NODE(sp, ord[(k + 1) % NP]);
        *(void**)(dn + ((size_t)ord[k] << 6)) = dn + ((size_t)ord[(k + 1) % NP] << 6);
    }
    int reps = g_sim ? R() : (R() < 21 ? 21 : R());
    chase("chase_4k", NODE(sp, ord[0]), (long)NP, reps);   /* every access on another page */
    chase("chase_dense", dn + ((size_t)ord[0] << 6), (long)NP, reps);   /* the same order, nodes packed in 1 MB (256 pages) */
    munmap(sp, NP << 12); munmap(dn, NP << 6); free(ord);
}

/* ================= group hw: instruction costs measurable in user mode ================= */
/* XRSTOR of every state component reloads the x87, SSE and AVX registers (and AVX-512's when XCR0 enables them) from
   the save area: the asm that executes it must declare them clobbered, or the compiler keeps a value in one of them
   across it (a sample's start time, kept in an XMM register, was reloaded from the save area at every operation).
   Without AVX-512 code generation the compiler uses only XMM0-15 and the x87 stack, so these are all it can lose. */
#define CALIB_X87_SSE_CLOBBERS "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)", \
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", \
    "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"
#if defined(__AVX512F__)
#define CALIB_XSTATE_CLOBBERS CALIB_X87_SSE_CLOBBERS, "xmm16", "xmm17", "xmm18", "xmm19", "xmm20", "xmm21", "xmm22", \
    "xmm23", "xmm24", "xmm25", "xmm26", "xmm27", "xmm28", "xmm29", "xmm30", "xmm31", \
    "k1", "k2", "k3", "k4", "k5", "k6", "k7"
#else
#define CALIB_XSTATE_CLOBBERS CALIB_X87_SSE_CLOBBERS
#endif
__asm__(".text\n"
        ".p2align 4\n.globl calib_fret\n.type calib_fret,@function\ncalib_fret:\n ret\n"
        ".p2align 4\n.globl calib_fret2\n.type calib_fret2,@function\ncalib_fret2:\n nop\n ret\n"
        /* a return shaped like the SRSO safe-RET sequence: the return is always mispredicted */
        ".p2align 4\n.globl calib_fsafe\n.type calib_fsafe,@function\ncalib_fsafe:\n call 1f\n int3\n1:\n lea 8(%rsp), %rsp\n ret\n"
        ".p2align 4\n.globl calib_thunk\n.type calib_thunk,@function\ncalib_thunk:\n call 2f\n3:\n pause\n lfence\n jmp 3b\n2:\n mov %rax, (%rsp)\n ret\n"
        ".p2align 4\n.globl calib_fpol\n.type calib_fpol,@function\ncalib_fpol:\n lea calib_fret(%rip), %rax\n jmp calib_thunk\n");
extern void calib_fret(void), calib_fret2(void), calib_fsafe(void), calib_fpol(void);
static void g_hw(void) {
    ghz("hw");
    long N = S(2000000, 2000);
    static unsigned short sel;
    static unsigned char xa[16384] __attribute__((aligned(64)));
    { unsigned long v; __asm__ volatile("mov %%ss, %0" : "=r"(v)); sel = (unsigned short)v; }
    row_begin("verw", N);
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) __asm__ volatile("verw %0" : : "m"(sel) : "cc"); smp_e(k); }
    row_end();
    row_begin("iretq", N);   /* IRETQ to the same privilege level */
    for (int k = -1; k < R(); k++) {
        smp_b(k);
        for (long i = 0; i < N; i++)
            __asm__ volatile("sub $128, %%rsp\n mov %%ss, %%eax\n push %%rax\n lea 8(%%rsp), %%rax\n push %%rax\n pushfq\n mov %%cs, %%eax\n"
                             " push %%rax\n lea 1f(%%rip), %%rax\n push %%rax\n iretq\n1:\n add $128, %%rsp" : : : "rax", "memory", "cc");
        smp_e(k);
    }
    row_end();
    __asm__ volatile("xsave64 %0" : "+m"(xa) : "a"(-1), "d"(-1));
    row_begin("xsave", N);   /* every state component XCR0 enables */
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) __asm__ volatile("xsave64 %0" : "+m"(xa) : "a"(-1), "d"(-1)); smp_e(k); }
    row_end();
    row_begin("xrstor", N);
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) __asm__ volatile("xrstor64 %0" : : "m"(xa), "a"(-1), "d"(-1) : "memory", CALIB_XSTATE_CLOBBERS); smp_e(k); }
    row_end();
    row_begin("lfence", N);
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) __asm__ volatile("lfence"); smp_e(k); }
    row_end();
    {
        volatile unsigned long v = 0;
        row_begin("lockinc", N);
        for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) __asm__ volatile("lock incq %0" : "+m"(v) : : "cc"); smp_e(k); }
        row_end();
        row_begin("plaininc", N);
        for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) __asm__ volatile("incq %0" : "+m"(v) : : "cc"); smp_e(k); }
        row_end();
    }
    N = S(20000000, 20000);
    row_begin("retplain", N);
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) calib_fret(); smp_e(k); }
    row_end();
    row_begin("retsafe", N);
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) calib_fsafe(); smp_e(k); }
    row_end();
    row_begin("retpol", N);
    for (int k = -1; k < R(); k++) { smp_b(k); for (long i = 0; i < N; i++) calib_fpol(); smp_e(k); }
    row_end();
    {
        void (*volatile tbl[2])(void) = {calib_fret, calib_fret2};
        unsigned long x = 12345;
        row_begin("indsame", N);
        for (int k = -1; k < R(); k++) {
            smp_b(k);
            for (long i = 0; i < N; i++) { x = x * 6364136223846793005UL + 1442695040888963407UL; tbl[(x >> 63) & 0](); }
            smp_e(k);
        }
        row_end();
        row_begin("indrand", N);
        for (int k = -1; k < R(); k++) {
            smp_b(k);
            for (long i = 0; i < N; i++) { x = x * 6364136223846793005UL + 1442695040888963407UL; tbl[x >> 63](); }
            smp_e(k);
        }
        row_end();
    }
}

/* ================= group move: move_pages between two NUMA nodes ================= */
#ifndef MPOL_BIND
#define MPOL_DEFAULT 0
#define MPOL_BIND 2
#endif
#define MPOL_MF_MOVE (1 << 1)
static int numa_nodes(int* out, int max) {
    FILE* f = fopen("/sys/devices/system/node/has_memory", "r");
    if (!f) f = fopen("/sys/devices/system/node/online", "r");
    if (!f) return 1;
    char buf[256];
    int n = 0;
    if (fgets(buf, sizeof buf, f)) {
        char* p = buf;
        while (*p && n < max) {
            int a = (int)strtol(p, &p, 10), b = a;
            if (*p == '-') b = (int)strtol(p + 1, &p, 10);
            for (int i = a; i <= b && n < max; i++) out[n++] = i;
            if (*p == ',') p++; else break;
        }
    }
    fclose(f);
    return n;
}
static void g_move(void) {
    int nodes[64], nn = numa_nodes(nodes, 64);
    if (nn < 2) { skip("move_b1", "one_numa_node"); skip("move_b32", "one_numa_node"); skip("move_b512", "one_numa_node"); return; }
    ghz("move");
    int from = nodes[0], to = nodes[1];
    const char* env = getenv("CALIB_MOVE_FROM");
    if (env) from = atoi(env);
    env = getenv("CALIB_MOVE_TO");
    if (env) to = atoi(env);
    const long bat[3] = {1, 32, 512};
    const long mbs[3] = {S(1, 1), S(4, 1), S(4, 2)};
    static const char* rn[3] = {"move_b1", "move_b32", "move_b512"};
    for (int z = 0; z < 3; z++) {
        size_t n = (size_t)mbs[z] << 20, np = n >> 12;
        void** pg = malloc(np * sizeof(void*));
        int* nd = malloc(np * sizeof(int));
        int* st = malloc(np * sizeof(int));
        row_begin(rn[z], (long)np);
        long moved = 0, asked = 0;
        for (int k = -1; k < R(); k++) {
            unsigned long mask = 1UL << from;
            syscall(SYS_set_mempolicy, MPOL_BIND, &mask, 64);
            char* p = region(n);
            touch_all(p, n, 1);
            syscall(SYS_set_mempolicy, MPOL_DEFAULT, NULL, 0);
            for (size_t i = 0; i < np; i++) { pg[i] = p + (i << 12); nd[i] = to; st[i] = -1; }
            smp_b(k);
            for (size_t i = 0; i < np; i += (size_t)bat[z]) {
                size_t c = np - i < (size_t)bat[z] ? np - i : (size_t)bat[z];
                syscall(SYS_move_pages, 0, c, pg + i, nd + i, st + i, MPOL_MF_MOVE);
            }
            smp_e(k);
            for (size_t i = 0; i < np; i++) { moved += st[i] == to; asked++; }
            munmap(p, n);
        }
        row_end();
        aux(rn[z], "moved_share", asked ? (double)moved / (double)asked : 0.0);
        aux(rn[z], "from_node", from); aux(rn[z], "to_node", to);
        free(pg); free(nd); free(st);
    }
}

/* ================= group tick: the timer interrupt as a busy loop sees it ================= */
static inline uint64_t rdtsc_(void) { unsigned lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
static void g_tick(void) {
    ghz("tick");
    /* spin reading the TSC for D ms; a gap well above the loop's own step is time the CPU spent elsewhere (the tick,
     * other interrupts); reported: gaps per second and the median gap */
    double D = (double)S(2000, 5) * 1e6;
    static double gap[200000];
    int ng = 0;
    double t0 = now_ns();
    uint64_t c0 = rdtsc_(), prev = c0, minstep = ~0ULL;
    long iters = 0;
    mark("tickgap", 0, 1, 'b');
    for (;;) {
        uint64_t c = rdtsc_();
        uint64_t d = c - prev;
        if (d && d < minstep) minstep = d;
        if (d > 2000 && ng < 200000) gap[ng++] = (double)d;
        prev = c;
        if ((++iters & 1023) == 0 && now_ns() - t0 > D) break;
    }
    mark("tickgap", 0, 1, 'e');
    double t1 = now_ns();
    uint64_t c1 = rdtsc_();
    double tsc_ghz = (double)(c1 - c0) / (t1 - t0);
    qsort(gap, ng, sizeof(double), cmpd);
    printf("CALIB aux tickgap tsc_ghz %.4f\n", tsc_ghz);
    printf("CALIB aux tickgap gaps_per_s %.2f\n", ng / ((t1 - t0) * 1e-9));
    printf("CALIB aux tickgap loop_step_ns %.3f\n", (double)minstep / tsc_ghz);
    printf("CALIB aux tickgap iterations %ld\n", iters);
    if (ng) {
        printf("CALIB row tickgap %.3f %.3f %.3f %d 1\n", gap[ng / 2] / tsc_ghz, gap[0] / tsc_ghz, gap[ng - 1] / tsc_ghz, ng);
        printf("CALIB aux tickgap p90_ns %.3f\n", gap[(ng * 9) / 10] / tsc_ghz);
    } else skip("tickgap", "no_gap_seen");
}

/* ================= the system the program runs on (read before the region of interest) ================= */
static void sys_file(const char* key, const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return;
    char b[1024];
    if (fgets(b, sizeof b, f)) { b[strcspn(b, "\n")] = 0; printf("CALIB sys %s %s\n", key, b); }
    fclose(f);
}
static void sysinfo(void) {
    struct utsname u;
    if (!uname(&u)) printf("CALIB sys kernel %s\nCALIB sys kernel_version %s\n", u.release, u.version);
    sys_file("cmdline", "/proc/cmdline");
    sys_file("clocksource", "/sys/devices/system/clocksource/clocksource0/current_clocksource");
    sys_file("cpus_online", "/sys/devices/system/cpu/online");
    sys_file("numa_nodes", "/sys/devices/system/node/online");
    DIR* d = opendir("/sys/devices/system/cpu/vulnerabilities");
    if (d) {
        struct dirent* e;
        char path[512], key[300];
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            snprintf(path, sizeof path, "/sys/devices/system/cpu/vulnerabilities/%s", e->d_name);
            snprintf(key, sizeof key, "vuln_%s", e->d_name);
            sys_file(key, path);
        }
        closedir(d);
    }
    FILE* f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[8192];
        int got = 0;
        static const char* want[] = {"pti", "pcid", "invpcid", "rep_good", "erms", "fsrm", "la57", "pge", "smap", "smep",
                                     "md_clear", "ibrs_enhanced", "ibpb", "xsaves", "xsaveopt", "avx512f", "x2apic", 0};
        while (fgets(line, sizeof line, f) && got < 4) {
            line[strcspn(line, "\n")] = 0;
            char* v = strchr(line, ':');
            if (!v) continue;
            v += 2;
            if (!strncmp(line, "model name", 10)) { printf("CALIB sys cpu_model %s\n", v); got++; }
            else if (!strncmp(line, "microcode", 9)) { printf("CALIB sys microcode %s\n", v); got++; }
            else if (!strncmp(line, "cpu family", 10)) { printf("CALIB sys cpu_family %s\n", v); got++; }
            else if (!strncmp(line, "flags", 5)) {
                printf("CALIB sys flags_of_interest");
                for (int i = 0; want[i]; i++) {
                    char pat[40];
                    snprintf(pat, sizeof pat, " %s ", want[i]);
                    char buf[8200];
                    snprintf(buf, sizeof buf, " %s ", v);
                    if (strstr(buf, pat)) printf(" %s", want[i]);
                }
                printf("\n");
                got++;
            }
        }
        fclose(f);
    }
}

/* ================= main ================= */
static int has(const char* list, const char* g) {
    size_t l = strlen(g);
    const char* p = list;
    for (;;) {
        const char* e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == l && !strncmp(p, g, l)) return 1;
        if (!e) return 0;
        p = e + 1;
    }
}
static int parse_list(const char* s, int* out, int max) {
    int n = 0;
    while (*s && n < max) {
        char* e;
        long v = strtol(s, &e, 10);
        if (e == s) break;
        out[n++] = (int)v;
        s = *e == ',' ? e + 1 : e;
        if (!*e) break;
    }
    return n;
}
int main(int argc, char** argv) {
    setvbuf(stdout, 0, _IOLBF, 0);
    const char* groups = 0;
    const char* cpus = 0;
    const char* threads = "1,3,7";
    for (int i = 1; i < argc; i++) {
        /* NAME=VALUE is the same as --NAME VALUE (a launcher that treats --words as its own can pass these) */
        static char eqbuf[64][160];
        static char* eqv[128];
        const char* eq = strchr(argv[i], '=');
        if (argv[i][0] != '-' && eq && i < 64 && (size_t)(eq - argv[i]) < 32) {
            snprintf(eqbuf[i], sizeof eqbuf[i], "--%.*s", (int)(eq - argv[i]), argv[i]);
            eqv[0] = eqbuf[i]; eqv[1] = (char*)eq + 1;
            if (!strcmp(eqv[0], "--no-roi")) { g_roi = 0; continue; }
            argv[i] = eqv[1];
            if (!strcmp(eqv[0], "--scale")) { g_sim = !strcmp(eqv[1], "sim"); continue; }
            if (!strcmp(eqv[0], "--reps")) { g_reps = atoi(eqv[1]); continue; }
            if (!strcmp(eqv[0], "--cpus")) { cpus = eqv[1]; continue; }
            if (!strcmp(eqv[0], "--threads")) { threads = eqv[1]; continue; }
            if (!strcmp(eqv[0], "--scrub-mb")) { g_scrub_mb = atol(eqv[1]); continue; }
            if (!strcmp(eqv[0], "--cold-mb")) { g_cold_mb = atol(eqv[1]); continue; }
            if (!strcmp(eqv[0], "--cold-row")) { g_cold_row = eqv[1]; continue; }
            if (!strcmp(eqv[0], "--uclamp")) { g_uclamp = atoi(eqv[1]); continue; }
            fprintf(stderr, "pimid-calib: unknown argument %.*s\n", (int)(eq - argv[i] + 1), eqbuf[i] + 2);
            return 2;
        }
        if (!strcmp(argv[i], "--scale") && i + 1 < argc) g_sim = !strcmp(argv[++i], "sim");
        else if (!strcmp(argv[i], "--reps") && i + 1 < argc) g_reps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpus") && i + 1 < argc) cpus = argv[++i];
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) threads = argv[++i];
        else if (!strcmp(argv[i], "--scrub-mb") && i + 1 < argc) g_scrub_mb = atol(argv[++i]);
        else if (!strcmp(argv[i], "--cold-mb") && i + 1 < argc) g_cold_mb = atol(argv[++i]);
        else if (!strcmp(argv[i], "--cold-row") && i + 1 < argc) g_cold_row = argv[++i];
        else if (!strcmp(argv[i], "--no-roi")) g_roi = 0;
        else if (!strcmp(argv[i], "--uclamp") && i + 1 < argc) g_uclamp = atoi(argv[++i]);
        else if (argv[i][0] != '-' && !groups) groups = argv[i];
        else {
            /* a launcher may append its own options (PIMID passes --placement, --pes, --total-units, --pages-per-unit
             * to every workload): an unknown option is reported and skipped with its value */
            printf("CALIB info ignored_argument %s\n", argv[i]);
            if (argv[i][0] == '-' && i + 1 < argc && argv[i + 1][0] != '-') i++;
        }
    }
    if (!groups) { fprintf(stderr, "usage: pimid-calib [--scale native|sim] [--reps N] [--cpus LIST] [--threads LIST] GROUP[,GROUP...]\n"); return 2; }
    if (cpus) g_ncpu = parse_list(cpus, g_cpus, 256);
    else {
        cpu_set_t s;
        sched_getaffinity(0, sizeof s, &s);
        for (int c = 0; c < CPU_SETSIZE && g_ncpu < 256; c++) if (CPU_ISSET(c, &s)) g_cpus[g_ncpu++] = c;
    }
    int tl[16], nt = parse_list(threads, tl, 16);
    for (int i = 0; i < nt; i++) if (tl[i] > 0 && tl[i] < 64) g_threads[g_nthreads++] = tl[i];
    clock_hold();
    pin_to(g_cpus[0]);
    {
        cpu_set_t s;
        sched_getaffinity(0, sizeof s, &s);
        printf("CALIB info pinned cpu %d count %d running_on %d failures %d\n", g_cpus[0], CPU_COUNT(&s), sched_getcpu(), g_pin_fail);
    }
    int all = has(groups, "all");
    printf("CALIB info version 1\nCALIB info scale %s\nCALIB info reps %d\nCALIB info groups %s\nCALIB info cpu0 %d\nCALIB info ncpus %d\n",
           g_sim ? "sim" : "native", R(), groups, g_cpus[0], g_ncpu);
    printf("CALIB info pagesize %ld\nCALIB info roi %d\n", sysconf(_SC_PAGESIZE), g_roi);
    sysinfo();
    /* memcold first: its regions are prepared before the region of interest, so the simulator's caches are cold */
    if (has(groups, "memcold")) g_memcold_prepare();
    if (g_roi) calib_op(CALIB_OP_ROI_BEGIN);
    if (has(groups, "memcold")) { ghz("memcold"); g_memcold(); }
    if (all || has(groups, "entry")) g_entry();
    if (all || has(groups, "fault")) g_fault();
    if (all || has(groups, "fork")) g_fork();
    if (all || has(groups, "mm")) g_mm();
    if (all || has(groups, "shoot")) g_shoot();
    if (all || has(groups, "mem")) g_mem();
    if (all || has(groups, "tlb")) g_tlb();
    if (all || has(groups, "hw")) g_hw();
    if (has(groups, "move")) g_move();
    if (all || has(groups, "tick")) g_tick();
    if (g_roi) calib_op(CALIB_OP_ROI_END);
    for (unsigned i = 1; i <= g_nmk && i < MAXMARK; i++) printf("CALIB mark %u %s %d %c %ld\n", i, g_mk[i].row, g_mk[i].k, g_mk[i].be, g_mk[i].ops);
    printf("CALIB done 0\n");
    return 0;
}

/* timerlat -- how late a guest timer wakes its thread, as the guest's own clock measures it (system-mode tests).
 *
 * Usage: timerlat [ITERS [PERIOD_NS]]   (defaults: 200, 50321)
 * One thread sleeps to absolute CLOCK_MONOTONIC deadlines PERIOD_NS apart (clock_nanosleep, TIMER_ABSTIME) and records
 * how late each wake is (clock_gettime after the wake minus the deadline). The default period is not a whole number of
 * microseconds, so successive deadlines fall at different points of a simulator phase (100 ns or longer), not always
 * at the same distance from its end. A second thread spins on another CPU, so the guest is never wholly idle and its
 * clock moves with the simulation (not by the all-idle skip to the next timer).
 * The timer slack is set to 1 ns (PR_SET_TIMERSLACK), so the kernel does not defer the wake on purpose.
 * The region of interest covers the loop. Prints the lateness (min, median, p90, max, ns) and BENCH_CHECKSUM (ITERS).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sys/prctl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
/* PIMID's region-of-interest markers (as zsim_hooks.h: magic ops 1025 / 1026; the string tells the launcher the
 * program has its own region) */
static const char roi_marker[] __attribute__((used)) = "[HOOKS] ROI begin";
static inline void magic_op(unsigned long op) { __asm__ __volatile__("xchg %%rcx, %%rcx" : : "c"(op) : "memory"); }

static volatile int stop_spin;
static void* spinner(void* arg) {
    (void)arg;
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(1, &s); sched_setaffinity(0, sizeof(s), &s);
    while (!stop_spin) __asm__ __volatile__("" ::: "memory");
    return NULL;
}
static int cmp64(const void* a, const void* b) {
    const int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return x < y ? -1 : x > y;
}
static int64_t ns(const struct timespec* t) { return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec; }

int main(int argc, char** argv) {
    /* the positional arguments: the launcher may add its own options (--name value) after them */
    char* pa[2] = {NULL, NULL};
    int k = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == '-') { i++; continue; }
        if (k < 2) pa[k++] = argv[i];
    }
    const int iters = pa[0] ? atoi(pa[0]) : 200;
    const int64_t period = pa[1] ? atoll(pa[1]) : 50321;
    if (iters < 1 || period < 1000) return 2;
    int64_t* late = calloc((size_t)iters, sizeof(int64_t));
    if (!late) return 1;
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(0, &s); sched_setaffinity(0, sizeof(s), &s);
    prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
    pthread_t th;
    pthread_create(&th, NULL, spinner, NULL);
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    int64_t next = ns(&t) + period;
    magic_op(1025);
    for (int i = 0; i < iters; i++) {
        struct timespec d = {(time_t)(next / 1000000000LL), (long)(next % 1000000000LL)};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &d, NULL) != 0) {}
        clock_gettime(CLOCK_MONOTONIC, &t);
        late[i] = ns(&t) - next;
        next += period;
    }
    magic_op(1026);
    stop_spin = 1;
    pthread_join(th, NULL);
    qsort(late, (size_t)iters, sizeof(int64_t), cmp64);
    printf("TIMERLAT iters %d period_ns %lld min %lld median %lld p90 %lld max %lld\n", iters, (long long)period,
           (long long)late[0], (long long)late[iters / 2], (long long)late[(iters * 9) / 10], (long long)late[iters - 1]);
    printf("BENCH_CHECKSUM %d\n", iters);
    free(late);
    return 0;
}

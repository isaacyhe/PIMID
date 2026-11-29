/* mproc -- a multi-process workload for system-mode tests.
 *
 * Usage: mproc [MB [PROCS [ROUNDS]]]   (defaults: 4 MB, one process per online CPU, 2 rounds)
 * In each round the parent forks PROCS children. Child p updates its share of the parent's array (one copy-on-write
 * fault per page), sums it and sends the sum through a pipe; the parent collects the sums and waits for every child.
 * The region of interest covers the rounds. Prints BENCH_CHECKSUM.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
/* PIMID's region-of-interest markers (as zsim_hooks.h: magic ops 1025 / 1026; the string tells the launcher the
 * program has its own region) */
static const char roi_marker[] __attribute__((used)) = "[HOOKS] ROI begin";
static inline void magic_op(unsigned long op) { __asm__ __volatile__("xchg %%rcx, %%rcx" : : "c"(op) : "memory"); }
static inline void zsim_roi_begin(void) { magic_op(1025); }
static inline void zsim_roi_end(void) { magic_op(1026); }

/* the positional arguments: the launcher may add its own options (--name value) after them */
static int positional(int argc, char** argv, char** out, int max) {
    int k = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == '-') { i++; continue; }
        if (k < max) out[k++] = argv[i];
    }
    return k;
}

int main(int argc, char** argv) {
    char* pa[4];
    argc = positional(argc, argv, pa, 4) + 1;
    char* av[5] = {argv[0], pa[0], pa[1], pa[2], pa[3]};
    argv = av;
    const size_t mb = argc > 1 ? (size_t)atoi(argv[1]) : 4;
    int procs = argc > 2 ? atoi(argv[2]) : (int)sysconf(_SC_NPROCESSORS_ONLN);
    const int rounds = argc > 3 ? atoi(argv[3]) : 2;
    const int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (procs < 1) procs = 1;
    const size_t n = mb << 20;
    unsigned char* a = malloc(n);
    if (!a) return 1;
    for (size_t i = 0; i < n; i++) a[i] = (unsigned char)(i * 131 + (i >> 12));
    uint64_t total = 0;
    zsim_roi_begin();
    for (int r = 0; r < rounds; r++) {
        int fd[2];
        if (pipe(fd)) return 1;
        for (int p = 0; p < procs; p++) {
            const pid_t c = fork();
            if (c < 0) return 1;
            if (c == 0) {
                cpu_set_t s;
                CPU_ZERO(&s);
                CPU_SET(p % ncpu, &s);
                sched_setaffinity(0, sizeof s, &s);
                const size_t lo = n / (size_t)procs * (size_t)p, hi = p == procs - 1 ? n : n / (size_t)procs * (size_t)(p + 1);
                uint64_t sum = 0;
                for (size_t i = lo; i < hi; i++) { a[i] = (unsigned char)(a[i] * 31u + (unsigned)p + (unsigned)r); sum += a[i]; }
                uint64_t msg[2] = {(uint64_t)p, sum};
                if (write(fd[1], msg, sizeof msg) != (ssize_t)sizeof msg) _exit(2);
                _exit(0);
            }
        }
        close(fd[1]);
        uint64_t got[2];
        for (int p = 0; p < procs; p++) {
            if (read(fd[0], got, sizeof got) != (ssize_t)sizeof got) return 1;
            total += got[1] * (got[0] + 1);
        }
        close(fd[0]);
        for (int p = 0; p < procs; p++) { int st; if (wait(&st) < 0 || !WIFEXITED(st) || WEXITSTATUS(st)) return 1; }
    }
    zsim_roi_end();
    printf("mproc: %zu MB, %d processes, %d rounds\n", mb, procs, rounds);
    printf("BENCH_CHECKSUM %llu\n", (unsigned long long)total);
    return 0;
}

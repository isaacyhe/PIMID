/* SPDX-License-Identifier: GPL-2.0 */
/*
 * omptarget.c: checks of OpenMP target offload on the PE device (OS mode), one line per check, PASS or FAIL, then
 * "PIMID_OMPTARGET_TEST <passed>/<total>". Without a device the target regions run on the host and every check
 * must still pass.
 *
 *   clang -O2 -fopenmp -fopenmp-targets=x86_64-pc-linux-gnu omptarget.c -o pimid-omptarget-test
 *   pimid-omptarget-test [--check N]...   the checks numbered N only (default: 1 to 12); other arguments (the
 *                                         device organization PIMID passes to every workload) are ignored
 *
 * Check 13 runs only when named: a target region that makes a system call, which a PE does not run. On the PE
 * device the program must end with the offload runtime's error naming the fault; reaching its PASS/FAIL line fails.
 */
#include <omp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int npass, ntotal;
static int nsel, sel[32];

static int want(int n)
{
    if (!nsel)
        return n <= 12;
    for (int i = 0; i < nsel; i++)
        if (sel[i] == n)
            return 1;
    return 0;
}

static void check(const char *name, int ok)
{
    ntotal++;
    npass += ok != 0;
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
}

#pragma omp declare target
int g_counter;
int g_table[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
#pragma omp end declare target

int main(int argc, char **argv)
{
    enum { N = 10000 };
    for (int i = 1; i + 1 < argc && nsel < 32; i++)
        if (!strcmp(argv[i], "--check"))
            sel[nsel++] = atoi(argv[++i]);
    int initial = -1, procs = 0;

    #pragma omp target map(from: initial, procs)
    {
        initial = omp_is_initial_device();
        procs = omp_get_num_procs();
    }
    printf("device: %s, %d device(s), %d processors\n", initial ? "host" : "PE device", omp_get_num_devices(), procs);

    if (want(1)) /* 1. teams distribute parallel for, default geometry */
    {
        int *a = (int *)malloc(N * sizeof(int));
        long s = 0;
        for (int i = 0; i < N; i++)
            a[i] = -1;
        #pragma omp target teams distribute parallel for map(tofrom: a[0:N])
        for (int i = 0; i < N; i++)
            a[i] = 2 * i;
        for (int i = 0; i < N; i++)
            s += a[i] == 2 * i;
        check("teams distribute parallel for", s == N);
        free(a);
    }

    if (want(2)) /* 2. two teams of up to four threads: teams region code once per team, parallel regions on the team's PEs,
     * barrier, single, master, critical */
    {
        int teams = 0, per_team[2] = {0, 0}, singles[2] = {0, 0}, masters[2] = {0, 0}, crit = 0, bar_ok[2] = {1, 1};
        int nth[2] = {0, 0};
        #pragma omp target teams num_teams(2) thread_limit(4) map(tofrom: teams, per_team, singles, masters, crit, bar_ok, nth)
        {
            int t = omp_get_team_num();
            int seen[8] = {0};
            if (t == 0)
                teams = omp_get_num_teams();
            per_team[t] += 1;   /* the teams region runs once per team */
            #pragma omp parallel shared(seen)
            {
                int me = omp_get_thread_num(), n = omp_get_num_threads();
                if (me == 0)
                    nth[t] = n;
                seen[me] = 1;
                #pragma omp barrier
                for (int k = 0; k < n; k++)
                    if (!seen[k]) {
                        #pragma omp atomic write
                        bar_ok[t] = 0;
                    }
                #pragma omp single
                singles[t]++;
                #pragma omp master
                masters[t]++;
                #pragma omp critical
                crit++;
            }
        }
        int ok = teams >= 1 && teams <= 2;
        int ncrit = 0;
        for (int t = 0; t < teams; t++) {
            ok &= per_team[t] == 1 && singles[t] == 1 && masters[t] == 1 && bar_ok[t] && nth[t] >= 1 && nth[t] <= 4;
            ncrit += nth[t];
        }
        ok &= crit == ncrit;
        printf("  %d teams, threads %d and %d\n", teams, nth[0], nth[1]);
        check("teams with parallel regions: barrier, single, master, critical", ok);
    }

    if (want(3)) /* 3. target parallel for (no teams) with a reduction */
    {
        long sum = 0;
        int threads = 0;
        #pragma omp target parallel for reduction(+: sum) map(tofrom: sum, threads)
        for (int i = 1; i <= N; i++) {
            sum += i;
            if (i == 1)
                threads = omp_get_num_threads();
        }
        printf("  %d threads\n", threads);
        check("target parallel for reduction", sum == (long)N * (N + 1) / 2);
    }

    if (want(4)) /* 4. a serial target region */
    {
        int v = 0;
        #pragma omp target map(tofrom: v)
        {
            for (int i = 0; i < 100; i++)
                v += i;
        }
        check("serial target region", v == 4950);
    }

    if (want(5)) /* 5. dynamic and guided schedules, and a reduction over teams and threads */
    {
        long s1 = 0, s2 = 0;
        #pragma omp target teams distribute parallel for schedule(dynamic, 7) reduction(+: s1) map(tofrom: s1)
        for (int i = 0; i < N; i++)
            s1 += i % 13;
        #pragma omp target parallel for schedule(guided) reduction(+: s2) map(tofrom: s2)
        for (int i = 0; i < N; i++)
            s2 += i % 13;
        long ref = 0;
        for (int i = 0; i < N; i++)
            ref += i % 13;
        check("dynamic and guided schedules", s1 == ref && s2 == ref);
    }

    if (want(6)) /* 6. more teams than PEs */
    {
        int nt = 3 * (procs > 0 ? procs : 1) + 1, *seen = (int *)calloc((size_t)nt, sizeof(int)), got = 0;
        #pragma omp target teams num_teams(nt) map(tofrom: seen[0:nt], got)
        {
            #pragma omp atomic update
            seen[omp_get_team_num()]++;
            if (omp_get_team_num() == 0)
                got = omp_get_num_teams();
        }
        int ok = got >= 1 && got <= nt;   /* an implementation may create fewer teams (the host's libomp does) */
        for (int t = 0; t < nt; t++)
            ok &= seen[t] == (t < got);
        printf("  %d teams for num_teams(%d)\n", got, nt);
        check("more teams than PEs", ok);
        free(seen);
    }

    if (want(7)) /* 7. a firstprivate array larger than 1 KiB: the region writes its copy, the original stays */
    {
        struct big { int v[512]; } b;
        int out = 0;
        for (int i = 0; i < 512; i++)
            b.v[i] = i;
        #pragma omp target firstprivate(b) map(from: out)
        {
            int s = 0;
            for (int i = 0; i < 512; i++) {
                s += b.v[i];
                b.v[i] = -1;
            }
            out = s;
        }
        check("firstprivate copy", out == 511 * 512 / 2 && b.v[7] == 7);
    }

    if (want(8)) /* 8. target data, target update, enter and exit data */
    {
        double *x = (double *)malloc(N * sizeof(double));
        for (int i = 0; i < N; i++)
            x[i] = i;
        #pragma omp target enter data map(to: x[0:N])
        #pragma omp target teams distribute parallel for
        for (int i = 0; i < N; i++)
            x[i] += 1.0;
        #pragma omp target update from(x[0:N])
        int ok = x[5] == 6.0;
        #pragma omp target data map(tofrom: x[0:N])
        {
            #pragma omp target teams distribute parallel for
            for (int i = 0; i < N; i++)
                x[i] *= 2.0;
        }
        #pragma omp target exit data map(from: x[0:N])
        ok &= x[5] == 12.0 && x[N - 1] == 2.0 * N;
        check("target data, update, enter and exit data", ok);
        free(x);
    }

    if (want(9)) /* 9. device memory from omp_target_alloc, used through is_device_ptr, copied with omp_target_memcpy */
    {
        int dev = omp_get_default_device(), host = omp_get_initial_device();
        int *d = (int *)omp_target_alloc(N * sizeof(int), dev), *h = (int *)malloc(N * sizeof(int)), ok = d != NULL;
        if (d) {
            #pragma omp target teams distribute parallel for is_device_ptr(d)
            for (int i = 0; i < N; i++)
                d[i] = 3 * i;
            ok &= omp_target_memcpy(h, d, N * sizeof(int), 0, 0, host, dev) == 0;
            ok &= h[0] == 0 && h[N - 1] == 3 * (N - 1);
            omp_target_free(d, dev);
        }
        check("omp_target_alloc and omp_target_memcpy", ok);
        free(h);
    }

    if (want(10)) /* 10. map(from:) of memory the host has never touched (a fresh mapping) */
    {
        size_t n = 4u << 20;
        unsigned char *p = (unsigned char *)malloc(n);
        int ok;
        #pragma omp target teams distribute parallel for map(from: p[0:n])
        for (size_t i = 0; i < n; i++)
            p[i] = (unsigned char)(i * 7);
        ok = p[0] == 0 && p[1] == 7 && p[n - 1] == (unsigned char)((n - 1) * 7);
        check("map(from:) of untouched memory", ok);
        free(p);
    }

    if (want(11)) /* 11. declare target variables */
    {
        int s = 0;
        g_counter = 5;
        #pragma omp target update to(g_counter)
        #pragma omp target map(from: s)
        {
            int t = 0;   /* s is map(from:): its device copy starts undefined */
            for (int i = 0; i < 16; i++)
                t += g_table[i];
            s = t;
            g_counter += t;
        }
        #pragma omp target update from(g_counter)
        if (!(s == 136 && g_counter == 141))
            printf("  sum %d (136), counter %d (141)\n", s, g_counter);
        check("declare target variables", s == 136 && g_counter == 141);
    }

    if (want(12)) /* 12. a C library call on the PEs (memcpy of 64 bytes and of 4 KiB) */
    {
        char *src = (char *)malloc(8192), *dst = (char *)calloc(8192, 1);
        for (int i = 0; i < 8192; i++)
            src[i] = (char)i;
        #pragma omp target map(to: src[0:8192]) map(tofrom: dst[0:8192])
        {
            memcpy(dst, src, 64);
            memcpy(dst + 4096, src + 4096, 4096);
        }
        check("memcpy on the device", memcmp(dst, src, 64) == 0 && memcmp(dst + 4096, src + 4096, 4096) == 0 &&
                                          dst[100] == 0);
        free(src);
        free(dst);
    }

    if (want(13)) /* 13. a system call in a target region: on the PEs the launch ends with an error */
    {
        int r = -1, initial13 = 1;
        #pragma omp target map(from: r, initial13)
        {
            initial13 = omp_is_initial_device();
            r = sched_yield();
        }
        check("a system call on the device ends the program (reached: only right on the host)", initial13 && r == 0);
    }

    printf("PIMID_OMPTARGET_TEST %d/%d\n", npass, ntotal);
    return npass == ntotal ? 0 : 1;
}

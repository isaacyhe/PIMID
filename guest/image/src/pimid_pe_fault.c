/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid-pe-fault: PE page faults on the PE device, in either fault mode.
 *   1. a triad a[i] = b[i] + s * c[i] on every PE of a context, where a is
 *      mapped and never touched before the launch (b and c are written by the
 *      host); the launch is the program's region of interest. With faults:
 *      replay the PEs fault on a's pages, the driver brings them in and the
 *      launch completes: the checksum, the fault count, and (move_pages) the
 *      node of a's pages are printed. With faults: pin the launch ends with a
 *      page fault on a, as a pinning device does.
 *   2. a PE reading an address no mapping allows ends the launch with a page
 *      fault in either mode;
 *   3. the triad again, on a second untouched buffer, after that fault.
 * Usage: pimid-pe-fault [--size N] [--host] (N doubles per array, default 65536; other arguments, such as the
 * device geometry the simulator passes to every workload, are ignored). --host: the host CPU runs the same triad on
 * the untouched buffer in the region of interest instead (its own first-touch faults, for comparison), and nothing
 * else runs.
 * Prints PIMID_PE_FAULT ok|FAIL lines; exit status 0 when every check passed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#include "libpimid.h"
#include "pimid.h"

/* PIMID's region-of-interest markers (zsim_hooks.h's magic operations), and the string the simulator looks for to
 * know that the program has a region of interest */
static const char roi_marker[] __attribute__((used)) = "[HOOKS] ROI begin";
static inline void magic_op(unsigned long op)
{
    __asm__ __volatile__("" ::: "memory");
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"(op));
    __asm__ __volatile__("" ::: "memory");
}
static void zsim_roi_begin(void) { magic_op(1025); }
static void zsim_roi_end(void) { magic_op(1026); }

static int g_fail;

static void check(int ok, const char *what, const char *detail)
{
    printf("PIMID_PE_FAULT %s %s%s%s\n", ok ? "ok" : "FAIL", what, detail ? ": " : "", detail ? detail : "");
    if (!ok)
        g_fail = 1;
}

struct triad {
    double *a;
    const double *b, *c;
    double s;
    size_t n;
};
static struct triad g_t;

static void pe_triad(void *p)
{
    const struct triad *t = p;
    const int pe = pimid_pe_index(), np = pimid_pe_count();
    const size_t lo = t->n * (size_t)pe / (size_t)np, hi = t->n * (size_t)(pe + 1) / (size_t)np;

    for (size_t i = lo; i < hi; i++)
        t->a[i] = t->b[i] + t->s * t->c[i];
}

static volatile uintptr_t g_unmapped = 0x10;   /* never mapped in a Linux process */

static void pe_bad_read(void *p)
{
    (void)p;
    if (pimid_pe_index() == pimid_pe_count() - 1)
        *(volatile int *)g_unmapped = 1;
}

/* the pages of [p, p + len) on node `node` (move_pages without nodes: where each page is now) */
static size_t pages_on_node(void *p, size_t len, int node, size_t *npages)
{
    const size_t n = (len + 4095) / 4096;
    void **pg = calloc(n, sizeof(*pg));
    int *st = calloc(n, sizeof(*st));
    size_t on = 0;

    *npages = n;
    if (!pg || !st)
        return 0;
    for (size_t i = 0; i < n; i++)
        pg[i] = (char *)p + i * 4096;
    if (syscall(SYS_move_pages, 0, n, pg, NULL, st, 0) == 0)
        for (size_t i = 0; i < n; i++)
            on += st[i] == node;
    free(pg);
    free(st);
    return on;
}

/* --host: the host runs the triad on an untouched buffer, the region of interest (the kernel's own first-touch faults) */
static void host_triad(size_t n)
{
    const size_t len = n * sizeof(double);
    double *a = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    double want = 0.0, got = 0.0;
    char buf[200];

    if (a == MAP_FAILED) {
        check(0, "host triad", "mmap");
        return;
    }
    for (size_t i = 0; i < n; i++)
        want += g_t.b[i] + g_t.s * g_t.c[i];
    zsim_roi_begin();
    for (size_t i = 0; i < n; i++)
        a[i] = g_t.b[i] + g_t.s * g_t.c[i];
    zsim_roi_end();
    for (size_t i = 0; i < n; i++)
        got += a[i];
    snprintf(buf, sizeof(buf), "the host's own first touch of %zu pages; %zu elements, checksum %.1f (expected %.1f)",
             (len + 4095) / 4096, n, got, want);
    check(got == want, "host triad", buf);
    munmap(a, len);
}

/* the triad on an untouched output buffer; roi: the launch is the region of interest */
static void run_triad(pimid_t *d, const struct pimid_info *info, size_t n, const char *tag, int roi)
{
    const size_t len = n * sizeof(double);
    double *a = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct pimid_status st;
    double want = 0.0, got = 0.0;
    size_t bad = 0, npages = 0, on = 0;
    char buf[320];
    int r;

    if (a == MAP_FAILED) {
        check(0, tag, "mmap");
        return;
    }
    g_t.a = a;
    for (size_t i = 0; i < n; i++)
        want += g_t.b[i] + g_t.s * g_t.c[i];
    pimid_pin_mapped(d);   /* the pages present now: b, c, this program's own; none of a's */
    if (roi)
        zsim_roi_begin();
    r = pimid_launch(d, pe_triad, &g_t, info->ctx_pes);
    if (!r)
        r = pimid_wait(d, &st);
    if (roi)
        zsim_roi_end();
    if (!(info->fault_mode & PIMID_FAULTS_REPLAY)) {
        /* a pinning device: the PEs' first store to a, which the launch did not pin, ends the launch */
        char why[200];

        snprintf(buf, sizeof(buf), "faults: pin; %s", r ? pimid_status_text(&st, why, sizeof(why)) : "the launch completed");
        check(r && st.status == PIMID_ST_FAULT && st.fault_vector == 14 && st.fault_addr >= (uintptr_t)a &&
              st.fault_addr < (uintptr_t)a + len, tag, buf);
        munmap(a, len);
        return;
    }
    if (r) {
        check(0, tag, pimid_status_text(&st, buf, sizeof(buf)));
        munmap(a, len);
        return;
    }
    for (size_t i = 0; i < n; i++) {
        got += a[i];
        bad += a[i] != g_t.b[i] + g_t.s * g_t.c[i];
    }
    if (info->alloc_node >= 0)
        on = pages_on_node(a, len, info->alloc_node, &npages);
    else
        npages = (len + 4095) / 4096;
    snprintf(buf, sizeof(buf), "faults: replay%s; %u PEs, %zu elements, checksum %.1f (expected %.1f), %zu wrong;"
             " %u page faults replayed, %u of them on the device node; %zu of a's %zu pages on node %d",
             (info->fault_mode & PIMID_FAULTS_PLACE_DEVICE) ? " (pages on the device node)" : "", info->ctx_pes, n,
             got, want, bad, st.faults, st.fault_pages_on_node, on, npages, info->alloc_node);
    check(!bad && got == want && st.faults >= npages &&
          (!(info->fault_mode & PIMID_FAULTS_PLACE_DEVICE) || info->alloc_node < 0 || on == npages), tag, buf);
    munmap(a, len);
}

int main(int argc, char **argv)
{
    size_t n = 65536;
    int host = 0;
    struct pimid_info info;
    struct pimid_status st;
    double *b, *c;
    char buf[256];
    pimid_t *d;

    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--size") && i + 1 < argc)
            n = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--host"))
            host = 1;
    }
    d = pimid_open(0);
    if (!d || !n) {
        check(0, "open", d ? "no elements" : strerror(errno));
        return 1;
    }
    pimid_query(d, &info);
    snprintf(buf, sizeof(buf), "%u PEs in this context; fault mode %s%s; device memory node %d", info.ctx_pes,
             (info.fault_mode & PIMID_FAULTS_REPLAY) ? "replay" : "pin",
             (info.fault_mode & PIMID_FAULTS_PLACE_DEVICE) ? " (faulted pages on the device node)" : "",
             info.alloc_node);
    check(info.ctx_pes > 0, "query", buf);
    b = malloc(n * sizeof(double));
    c = malloc(n * sizeof(double));
    if (!b || !c) {
        check(0, "malloc", NULL);
        return 1;
    }
    for (size_t i = 0; i < n; i++) {
        b[i] = (double)(i % 1000);
        c[i] = (double)((i * 7) % 100);
    }
    g_t.b = b;
    g_t.c = c;
    g_t.s = 3.0;
    g_t.n = n;
    if (host) {
        host_triad(n);
        pimid_close(d);
        return g_fail;
    }
    run_triad(d, &info, n, "triad", 1);
    pimid_pin_mapped(d);
    if (!pimid_launch(d, pe_bad_read, NULL, info.ctx_pes)) {
        int r = pimid_wait(d, &st);
        check(r && st.status == PIMID_ST_FAULT && st.fault_vector == 14 && st.fault_addr == g_unmapped, "bad address",
              pimid_status_text(&st, buf, sizeof(buf)));
    } else {
        check(0, "bad address", "pimid_launch");
    }
    run_triad(d, &info, n, "triad after the fault", 0);
    pimid_close(d);
    return g_fail;
}

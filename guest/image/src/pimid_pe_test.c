/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid-pe-test: checks the PE device, its driver and libpimid in the guest.
 *   1. QUERY, a context, pimid_alloc;
 *   2. a launch on every PE of the context: each PE sums its share of an array and writes its index, a PE barrier
 *      between two phases;
 *   3. a PE that reads an address no launch pinned and that is not mapped ends the launch with a page fault;
 *   4. a PE that makes a system call ends the launch with an invalid opcode (no system calls on a PE);
 *   5. a launch waited for by polling the device;
 *   6. a launch of PEs that spin until ABORT stops them, then a launch again;
 *   7. a continuation launch: the thread itself goes on on a PE (its x2APIC ID there is a PE's) with its registers
 *      and its x87 / SSE state (the MXCSR rounding mode and the x87 control word it set), computes on its own
 *      stack, and comes back; once with the thread sleeping on the interrupt, once polling;
 *   8. PE-local memory (when the guest has a device memory node): each PE's block lies in that PE's own placement
 *      units (the frames read back from /proc/self/pagemap), and each PE sums its own block;
 *   9. with "procs N": N processes at once, each with its own context of PEs (static partition), each launching.
 * Prints PIMID_PE_TEST ok|FAIL lines; exit status 0 when every check passed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cpuid.h>
#include <xmmintrin.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include "libpimid.h"
#include "pimid.h"

#define N_ELEM 65536
static int g_fail;

static void check(int ok, const char *what, const char *detail)
{
    printf("PIMID_PE_TEST %s %s%s%s\n", ok ? "ok" : "FAIL", what, detail ? ": " : "", detail ? detail : "");
    if (!ok)
        g_fail = 1;
}

struct sum_arg {
    const uint32_t *x;
    size_t n;
    uint64_t *part;     /* one per PE */
    int32_t *who;       /* one per PE */
    uint64_t *phase2;   /* one per PE: the sum of every PE's part, after the barrier */
};

static void pe_sum(void *p)
{
    struct sum_arg *a = p;
    const int pe = pimid_pe_index(), np = pimid_pe_count();
    const size_t lo = a->n * (size_t)pe / (size_t)np, hi = a->n * (size_t)(pe + 1) / (size_t)np;
    uint64_t s = 0;

    for (size_t i = lo; i < hi; i++)
        s += a->x[i];
    a->part[pe] = s;
    a->who[pe] = pe;
    pimid_pe_barrier();
    s = 0;
    for (int k = 0; k < np; k++)
        s += a->part[k];
    a->phase2[pe] = s;
}

static volatile uintptr_t g_unmapped = 0x10;   /* never mapped in a Linux process */

static void pe_bad_read(void *p)
{
    (void)p;
    if (pimid_pe_index() == 1 || pimid_pe_count() == 1)
        *(volatile int *)g_unmapped = 1;
}

static void pe_syscall(void *p)
{
    (void)p;
    if (pimid_pe_index() == 0)
        syscall(SYS_getpid);
}

static int run_sum(pimid_t *d, unsigned n, const char *tag, int poll)
{
    struct sum_arg *a = pimid_alloc(d, sizeof(*a));
    uint32_t *x = pimid_alloc(d, N_ELEM * sizeof(uint32_t));
    uint64_t *part = pimid_alloc(d, 64 * sizeof(uint64_t) * 4);
    struct pimid_status st;
    uint64_t want = 0;
    char buf[256];
    int ok = 1;

    if (!a || !x || !part) {
        check(0, tag, "pimid_alloc");
        return 1;
    }
    for (size_t i = 0; i < N_ELEM; i++) {
        x[i] = (uint32_t)(i * 2654435761u >> 7);
        want += x[i];
    }
    a->x = x;
    a->n = N_ELEM;
    a->part = part;
    a->who = (int32_t *)(part + 64);
    a->phase2 = part + 128;
    for (unsigned k = 0; k < n; k++)
        a->who[k] = -1;
    if (pimid_launch(d, pe_sum, a, n)) {
        check(0, tag, "pimid_launch");
        return 1;
    }
    if (poll ? pimid_wait_poll(d, &st) : pimid_wait(d, &st)) {
        check(0, tag, pimid_status_text(&st, buf, sizeof(buf)));
        return 1;
    }
    for (unsigned k = 0; k < n; k++)
        ok &= a->who[k] == (int32_t)k && a->phase2[k] == want;
    snprintf(buf, sizeof(buf), "%u PEs, sum %llu (expected %llu), %llu pages pinned", n,
             (unsigned long long)a->phase2[0], (unsigned long long)want, (unsigned long long)st.pinned_pages);
    check(ok, tag, buf);
    return !ok;
}

/* PEs that spin until the launch is aborted (PE 0 first says that it runs) */
static volatile uint32_t g_spinning;

static void pe_spin(void *p)
{
    (void)p;
    if (pimid_pe_index() == 0)
        __atomic_store_n(&g_spinning, 1, __ATOMIC_RELEASE);
    for (;;)
        __builtin_ia32_pause();
}

static unsigned x2apic_id(void)
{
    unsigned a, b, c, d;

    return __get_cpuid_count(0xb, 0, &a, &b, &c, &d) ? d : 0;
}

/* the continuation: the thread computes on a PE, on its own stack, with its own x87 / SSE state. (1.13.2) The array
 * it computes on is 1 KiB: a PE's stack may be the 4 KiB stack share of its scratchpad (pim.pe.stack), and the 4 KiB
 * array of 1.13.1 alone filled it. */
#define CONT_LOCAL 128
static __attribute__((noinline)) int cont_test(pimid_t *d, unsigned flags, const char *tag)
{
    const unsigned host_id = x2apic_id();
    const unsigned csr = _mm_getcsr();
    volatile float one = 1.0f, three = 3.0f;
    unsigned pe_id, pe_csr, idx, cnt;
    volatile uint64_t local[CONT_LOCAL];
    uint64_t s = 0;
    unsigned short fcw, fcw_set, pe_fcw;
    float r;
    char buf[256];
    int ok;

    __asm__ volatile("fnstcw %0" : "=m"(fcw));
    fcw_set = (unsigned short)((fcw & ~0x0c00u) | 0x0c00u);   /* x87: round toward zero */
    __asm__ volatile("fldcw %0" : : "m"(fcw_set));
    _mm_setcsr((csr & ~0x6000u) | 0x6000u);      /* SSE: round toward zero */
    if (pimid_continue(d, flags)) {
        _mm_setcsr(csr);
        check(0, tag, "pimid_continue");
        return 1;
    }
    /* on the PE */
    pe_id = x2apic_id();
    pe_csr = _mm_getcsr();
    __asm__ volatile("fnstcw %0" : "=m"(pe_fcw));
    idx = (unsigned)pimid_pe_index();
    cnt = (unsigned)pimid_pe_count();
    for (unsigned i = 0; i < CONT_LOCAL; i++)
        local[i] = (uint64_t)i * i;
    for (unsigned i = 0; i < CONT_LOCAL; i++)
        s += local[i];
    r = one / three;                             /* toward zero: 0.33333331, not 0.33333334 */
    pimid_return();
    /* on the host again */
    ok = pe_id >= 0x100000u && host_id < 0x100000u && x2apic_id() < 0x100000u && (pe_csr & 0x6000u) == 0x6000u &&
         (pe_fcw & 0x0c00u) == 0x0c00u && idx == 0 && cnt == 1 && s == 690880ull && r < 0.33333334f && !pimid_on_pe();
    snprintf(buf, sizeof(buf), "x2APIC ID on the PE 0x%x, on the host 0x%x; MXCSR 0x%x and x87 control 0x%x on the PE; "
             "PE %u of %u; sum %llu; 1/3 rounded toward zero %.9g; %s", pe_id, host_id, pe_csr, pe_fcw, idx, cnt,
             (unsigned long long)s, (double)r,
             flags & PIMID_CONT_POLL ? "polled" : "slept");
    _mm_setcsr(csr);
    __asm__ volatile("fldcw %0" : : "m"(fcw));
    check(ok, tag, buf);
    return !ok;
}

/* PE-local memory: each PE's block in its own units; each PE sums its own block */
struct local_arg {
    uint32_t *blk[64];
    size_t n;
    uint64_t sum[64];
};

static void pe_local_sum(void *p)
{
    struct local_arg *a = p;
    const int pe = pimid_pe_index();
    uint64_t s = 0;

    for (size_t i = 0; i < a->n; i++)
        s += a->blk[pe][i];
    a->sum[pe] = s;
}

static int local_test(pimid_t *d, const struct pimid_info *info)
{
    const unsigned n = info->ctx_pes < 64 ? info->ctx_pes : 64;
    const size_t elems = 16384;   /* 64 KiB per PE */
    struct local_arg *a = pimid_alloc(d, sizeof(*a));
    struct pimid_query q;
    struct pimid_status st;
    unsigned long long base;
    unsigned bad = 0, pages = 0;
    char buf[256];
    int fd, ok;

    if (!info->unit_pages) {
        check(1, "local memory", "none in this guest (no device memory node or no unit layout): skipped");
        return 0;
    }
    fd = open("/dev/pimid0", O_RDWR);
    if (!a || fd < 0 || ioctl(fd, PIMID_IOC_QUERY, &q)) {
        check(0, "local memory", "query");
        return 1;
    }
    close(fd);
    base = (unsigned long long)q.local_pfn_lo | ((unsigned long long)q.local_pfn_hi << 32);
    fd = open("/proc/self/pagemap", O_RDONLY);
    a->n = elems;
    for (unsigned k = 0; k < n; k++) {
        const unsigned pe = info->ctx_first + k;
        const unsigned long lo = (unsigned long)pe * info->units / info->num_pes;
        unsigned long hi = (unsigned long)(pe + 1) * info->units / info->num_pes;

        if (hi <= lo)
            hi = lo + 1;
        a->blk[k] = pimid_alloc_pe(d, elems * sizeof(uint32_t), k);
        if (!a->blk[k]) {
            check(0, "local memory", strerror(errno));
            return 1;
        }
        for (size_t i = 0; i < elems; i++)
            a->blk[k][i] = (uint32_t)(k + 1);
        for (size_t off = 0; off < elems * sizeof(uint32_t); off += 4096) {
            uint64_t e = 0;
            const uintptr_t v = (uintptr_t)a->blk[k] + off;

            if (fd < 0 || pread(fd, &e, 8, (off_t)(v / 4096 * 8)) != 8 || !(e >> 63)) {
                bad++;
                continue;
            }
            {
                const unsigned long long pfn = e & ((1ull << 55) - 1), u = (pfn - base) / info->unit_pages;

                pages++;
                if (pfn < base || u < lo || u >= hi)
                    bad++;
            }
        }
    }
    if (fd >= 0)
        close(fd);
    {
        struct pimid_query q2;
        unsigned elsewhere = 0;

        fd = open("/dev/pimid0", O_RDWR);
        if (fd >= 0 && !ioctl(fd, PIMID_IOC_QUERY, &q2))
            elsewhere = q2.local_elsewhere - q.local_elsewhere;
        if (fd >= 0)
            close(fd);
        snprintf(buf, sizeof(buf), "%u PEs x %zu KiB: %u pages, %u outside their PE's units, as the driver placed them (%u, "
                 "where a PE's units had no free page); %u units of %u pages from frame 0x%llx",
                 n, elems * 4 / 1024, pages, bad, elsewhere, info->units, info->unit_pages, base);
        check(bad == elsewhere && pages == n * 16, "local memory", buf);
    }
    ok = !pimid_launch(d, pe_local_sum, a, n) && !pimid_wait(d, &st);
    for (unsigned k = 0; ok && k < n; k++)
        ok = a->sum[k] == (uint64_t)elems * (k + 1);
    check(ok, "local memory launch", ok ? "each PE summed its own block" : pimid_status_text(&st, buf, sizeof(buf)));
    return !ok || bad;
}

static int one_process(unsigned want_pes, int faults)
{
    struct pimid_info info;
    struct pimid_status st;
    char buf[256];
    pimid_t *d = pimid_open(want_pes);

    if (!d) {
        check(0, "open", strerror(errno));
        return 1;
    }
    pimid_query(d, &info);
    snprintf(buf, sizeof(buf), "device %u PEs, %u contexts; this context PEs %u-%u; placement %u; device memory node %d",
             info.num_pes, info.num_contexts, info.ctx_first, info.ctx_first + info.ctx_pes - 1, info.placement,
             info.alloc_node);
    check(info.ctx_pes > 0, "query", buf);
    run_sum(d, info.ctx_pes, "launch", 0);
    if (faults) {
        pimid_pin_mapped(d);
        if (!pimid_launch(d, pe_bad_read, NULL, info.ctx_pes)) {
            int r = pimid_wait(d, &st);
            check(r && st.status == PIMID_ST_FAULT && st.fault_vector == 14, "fault",
                  pimid_status_text(&st, buf, sizeof(buf)));
        } else {
            check(0, "fault", "pimid_launch");
        }
        if (!pimid_launch(d, pe_syscall, NULL, info.ctx_pes)) {
            int r = pimid_wait(d, &st);
            check(r && st.status == PIMID_ST_FAULT && st.fault_vector == 6, "syscall",
                  pimid_status_text(&st, buf, sizeof(buf)));
        } else {
            check(0, "syscall", "pimid_launch");
        }
        run_sum(d, info.ctx_pes, "launch after faults", 0);
        run_sum(d, info.ctx_pes, "launch, polled", 1);
        __atomic_store_n(&g_spinning, 0, __ATOMIC_RELAXED);
        if (!pimid_launch(d, pe_spin, NULL, info.ctx_pes)) {
            int r;

            while (!__atomic_load_n(&g_spinning, __ATOMIC_ACQUIRE))
                __builtin_ia32_pause();
            r = pimid_abort(d);
            r = r ? r : pimid_wait(d, &st);
            check(r && st.status == PIMID_ST_ABORTED, "abort", pimid_status_text(&st, buf, sizeof(buf)));
        } else {
            check(0, "abort", "pimid_launch");
        }
        run_sum(d, info.ctx_pes, "launch after abort", 0);
        cont_test(d, 0, "continuation");
        cont_test(d, PIMID_CONT_POLL, "continuation, polled");
        local_test(d, &info);
    }
    pimid_close(d);
    return g_fail;
}

int main(int argc, char **argv)
{
    int procs = 0;

    if (argc > 2 && !strcmp(argv[1], "procs"))
        procs = atoi(argv[2]);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (procs <= 1)
        return one_process(0, 1);
    {
        struct pimid_info info;
        pimid_t *probe = pimid_open(1);
        unsigned each;
        int rc = 0;

        if (!probe) {
            check(0, "open", strerror(errno));
            return 1;
        }
        pimid_query(probe, &info);
        pimid_close(probe);
        each = info.num_pes / (unsigned)procs;
        if (!each) {
            check(0, "procs", "fewer PEs than processes");
            return 1;
        }
        for (int p = 0; p < procs; p++) {
            if (fork() == 0)
                _exit(one_process(each, 0));
        }
        for (int p = 0; p < procs; p++) {
            int s = 0;
            wait(&s);
            rc |= !WIFEXITED(s) || WEXITSTATUS(s);
        }
        check(!rc, "processes", "each with its own context, launched at once");
        return rc;
    }
}

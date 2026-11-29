/* pimid-numa -- the guest's memory nodes, and a page-placement probe.
 *
 * Usage:
 *   pimid-numa show
 *       The memory nodes as the guest kernel sees them: each node's CPUs and
 *       memory (node 0 is the host's memory with every CPU; node 1 is the
 *       device's memory, without CPUs).
 *   pimid-numa probe MIB [PASSES]
 *       Two buffers of MIB MiB each. A keeps the default policy: its pages
 *       land where they are first touched, on node 0 (the touching CPU's
 *       node). B is bound to node 1 with mbind(MPOL_BIND) before it is
 *       touched. The node of every page of both is read back with
 *       move_pages() and printed, with the guest-physical frames behind each
 *       buffer (/proc/self/pagemap). Then, inside the region of interest,
 *       PASSES (default 1) read-modify-write sweeps over A, then over B, one
 *       write per 64-byte line, between the system markers 1, 2 and 3
 *       (zsim_sys_mark): the simulator prints its counters at each marker,
 *       the memory requests by node among them. Exit status 0 only when every
 *       page of A is on node 0 and every page of B on node 1.
 *   pimid-numa chase NODE MIB STEPS
 *       A dependent-load chase (load-to-use latency): one buffer of MIB MiB on
 *       NODE (0: the default policy, first touch on node 0; 1: mbind to node
 *       1), in transparent huge pages where the kernel gives them, holding a
 *       random cycle through all its lines; inside the region of interest
 *       STEPS loads follow it between the system markers 1 and 2, so the
 *       simulator's marker cycles give the cycles per load. Exit status 0
 *       only when every page is on NODE.
 *
 * Plain system calls, no libnuma: the guest image is static busybox.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

/* PIMID's markers (external/zsim/misc/hooks/zsim_hooks.h, which is C++): the region of interest and the system marker */
static inline void magic_op(uint64_t op) {
    __asm__ __volatile__("" ::: "memory");
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"(op));
    __asm__ __volatile__("" ::: "memory");
}
static inline void zsim_roi_begin(void) { magic_op(1025); }
static inline void zsim_roi_end(void) { magic_op(1026); }
static inline void zsim_sys_mark(uint32_t id) { magic_op(((uint64_t)id << 32) | 3099); }
/* the string the simulator looks for to know that a program marks its own region of interest */
static const char roi_marker[] __attribute__((used)) = "[HOOKS] ROI begin";

#define MPOL_BIND_ 2

static void show(void) {
    for (int n = 0; n < 64; n++) {
        char p[128], cpus[256] = "", line[256];
        snprintf(p, sizeof(p), "/sys/devices/system/node/node%d/cpulist", n);
        FILE* f = fopen(p, "r");
        if (!f) continue;
        if (!fgets(cpus, sizeof(cpus), f)) cpus[0] = 0;
        fclose(f);
        cpus[strcspn(cpus, "\n")] = 0;
        unsigned long kb = 0;
        snprintf(p, sizeof(p), "/sys/devices/system/node/node%d/meminfo", n);
        if ((f = fopen(p, "r"))) {
            while (fgets(line, sizeof(line), f)) {
                const char* m = strstr(line, "MemTotal:");
                if (m) { kb = strtoul(m + 9, NULL, 10); break; }
            }
            fclose(f);
        }
        printf("node %d cpus %s memory %lu MiB\n", n, cpus[0] ? cpus : "(none)", kb >> 10);
    }
}

/* the node of every page of [p, p + bytes): counts[node], -1 on an error */
static int nodes_of(char* p, size_t bytes, long counts[2], long* other) {
    const size_t pg = 4096, n = bytes / pg;
    void** pages = malloc(n * sizeof(void*));
    int* status = malloc(n * sizeof(int));
    if (!pages || !status) return -1;
    for (size_t i = 0; i < n; i++) pages[i] = p + i * pg;
    if (syscall(SYS_move_pages, 0, n, pages, NULL, status, 0) != 0) { perror("move_pages"); return -1; }
    counts[0] = counts[1] = 0; *other = 0;
    for (size_t i = 0; i < n; i++) {
        if (status[i] == 0 || status[i] == 1) counts[status[i]]++;
        else (*other)++;
    }
    free(pages); free(status);
    return 0;
}

/* the guest-physical range of the frames behind [p, p + bytes) (/proc/self/pagemap; the guest runs as root): the lowest
 * and the highest frame address, and how many runs of consecutive frames there are; 0 when it cannot be read */
static int frames_of(char* p, size_t bytes, unsigned long* lo, unsigned long* hi, long* runs) {
    const size_t pg = 4096, n = bytes / pg;
    FILE* f = fopen("/proc/self/pagemap", "rb");
    if (!f) return 0;
    *lo = ~0ul; *hi = 0; *runs = 0;
    unsigned long prev = ~0ul;
    for (size_t i = 0; i < n; i++) {
        uint64_t e = 0;
        if (fseek(f, (long)(((uintptr_t)(p + i * pg) / pg) * 8), SEEK_SET) || fread(&e, 8, 1, f) != 1 || !(e >> 63)) { fclose(f); return 0; }
        const unsigned long pfn = (unsigned long)(e & ((1ull << 55) - 1));
        if (pfn == 0) { fclose(f); return 0; }   /* frame numbers hidden */
        if (pfn * pg < *lo) *lo = pfn * pg;
        if (pfn * pg > *hi) *hi = pfn * pg;
        if (pfn != prev + 1) (*runs)++;
        prev = pfn;
    }
    fclose(f);
    return 1;
}

static unsigned long sweep(volatile char* p, size_t bytes) {
    unsigned long s = 0;
    for (size_t i = 0; i < bytes; i += 64) { s += (unsigned char)p[i]; p[i] = (char)(p[i] + 1); }
    return s;
}

static int probe(size_t mib, int passes) {
    const size_t bytes = mib << 20;
    char* a = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char* b = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED || b == MAP_FAILED) { perror("mmap"); return 2; }
    unsigned long mask = 1ul << 1;   /* node 1 */
    if (syscall(SYS_mbind, b, bytes, MPOL_BIND_, &mask, 8 * sizeof(mask), 0) != 0) { perror("mbind"); return 2; }
    memset(a, 1, bytes);   /* first touch: A on the touching CPU's node, B on node 1 */
    memset(b, 1, bytes);
    long ca[2], cb[2], oa, ob;
    if (nodes_of(a, bytes, ca, &oa) || nodes_of(b, bytes, cb, &ob)) return 2;
    printf("A (default policy): %ld pages on node 0, %ld on node 1, %ld elsewhere\n", ca[0], ca[1], oa);
    printf("B (mbind to node 1): %ld pages on node 0, %ld on node 1, %ld elsewhere\n", cb[0], cb[1], ob);
    const int placed = (ca[1] == 0 && oa == 0 && cb[0] == 0 && ob == 0);
    unsigned long lo, hi;
    long runs;
    if (frames_of(a, bytes, &lo, &hi, &runs))
        printf("A frames: guest-physical 0x%lx to 0x%lx, %ld run(s) of consecutive frames\n", lo, hi + 4095, runs);
    if (frames_of(b, bytes, &lo, &hi, &runs))
        printf("B frames: guest-physical 0x%lx to 0x%lx, %ld run(s) of consecutive frames\n", lo, hi + 4095, runs);
    unsigned long s = 0;
    zsim_roi_begin();
    zsim_sys_mark(1);
    for (int k = 0; k < passes; k++) s += sweep(a, bytes);
    zsim_sys_mark(2);
    for (int k = 0; k < passes; k++) s += sweep(b, bytes);
    zsim_sys_mark(3);
    zsim_roi_end();
    printf("sweeps: %d over A then %d over B, %zu MiB each, checksum %lu\n", passes, passes, mib, s);
    printf("placement %s\n", placed ? "as asked" : "NOT as asked");
    return placed ? 0 : 1;
}

/* a dependent-load chase over a random cycle of the buffer's lines (Sattolo's shuffle, a fixed seed) */
static int chase(int node, size_t mib, long steps) {
    const size_t bytes = mib << 20, lines = bytes / 64;
    char* p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); return 2; }
    (void)madvise(p, bytes, 14 /* MADV_HUGEPAGE */);
    if (node == 1) {
        unsigned long mask = 1ul << 1;
        if (syscall(SYS_mbind, p, bytes, MPOL_BIND_, &mask, 8 * sizeof(mask), 0) != 0) { perror("mbind"); return 2; }
    }
    uint32_t* perm = malloc(lines * sizeof(uint32_t));
    if (!perm) return 2;
    for (size_t i = 0; i < lines; i++) perm[i] = (uint32_t)i;
    uint64_t x = 0x9E3779B97F4A7C15ull;
    for (size_t i = lines - 1; i > 0; i--) {   /* Sattolo: one cycle through every line */
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        const size_t j = (size_t)(x % i);
        const uint32_t t = perm[i]; perm[i] = perm[j]; perm[j] = t;
    }
    for (size_t i = 0; i < lines; i++) *(uint64_t*)(p + (size_t)i * 64) = (uint64_t)perm[i] * 64;
    free(perm);
    long c[2], o;
    if (nodes_of(p, bytes, c, &o)) return 2;
    printf("chase buffer (node %d asked): %ld pages on node 0, %ld on node 1, %ld elsewhere\n", node, c[0], c[1], o);
    const int placed = (node == 0) ? (c[1] == 0 && o == 0) : (c[0] == 0 && o == 0);
    volatile uint64_t off = 0;
    zsim_roi_begin();
    zsim_sys_mark(1);
    uint64_t q = off;
    for (long k = 0; k < steps; k++) q = *(volatile uint64_t*)(p + q);
    zsim_sys_mark(2);
    zsim_roi_end();
    off = q;
    printf("chase: %ld dependent loads over %zu MiB on node %d, last offset %lu\n", steps, mib, node, (unsigned long)off);
    printf("placement %s\n", placed ? "as asked" : "NOT as asked");
    return placed ? 0 : 1;
}

int main(int argc, char** argv) {
    /* PIMID's launcher appends the device's organisation (--placement, --pes, ...) for kernels that read it: the options
     * from the first "--" word on are not this program's */
    int n = 1;
    while (n < argc && strncmp(argv[n], "--", 2) != 0) n++;
    argc = n;
    if (argc == 2 && !strcmp(argv[1], "show")) { show(); return 0; }
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "probe")) {
        const long mib = strtol(argv[2], NULL, 10), passes = (argc == 4) ? strtol(argv[3], NULL, 10) : 1;
        if (mib < 1 || passes < 1) { fprintf(stderr, "pimid-numa probe MIB [PASSES]: positive numbers\n"); return 2; }
        show();
        return probe((size_t)mib, (int)passes);
    }
    if (argc == 5 && !strcmp(argv[1], "chase")) {
        const long node = strtol(argv[2], NULL, 10), mib = strtol(argv[3], NULL, 10), steps = strtol(argv[4], NULL, 10);
        if ((node != 0 && node != 1) || mib < 1 || steps < 1) { fprintf(stderr, "pimid-numa chase NODE MIB STEPS: node 0 or 1, positive numbers\n"); return 2; }
        show();
        return chase((int)node, (size_t)mib, steps);
    }
    fprintf(stderr, "usage: pimid-numa show | pimid-numa probe MIB [PASSES] | pimid-numa chase NODE MIB STEPS\n");
    return 2;
}

/* SPDX-License-Identifier: GPL-2.0 */
/*
 * libpimid: the C API of PIMID's PE device in a Linux guest (/dev/pimid0).
 *
 *   pimid_t *d = pimid_open(0);                 a context with every free PE
 *   float *x = pimid_alloc(d, bytes);           memory on the device's memory node
 *   pimid_launch(d, fn, arg, n);                fn(arg) on n PEs, in this process's address space
 *   pimid_wait(d, &st);                         until every PE has returned
 *   pimid_close(d);
 *
 * On a PE, pimid_pe_index() is the PE's index in the launch (0..n-1) and
 * pimid_pe_count() is n; on the host they return -1 and 0. A PE runs without
 * an operating system: no system calls. The launch pins the library's own
 * memory (PE stacks, pimid_alloc blocks, pimid_pin ranges) and the pages
 * present in the process's private mappings, which it declares as they are at
 * the launch (shared mappings need pimid_pin). On
 * a device that pins (fault_mode 0), a PE that touches a declared page that
 * is not present ends the launch with PIMID_ST_FAULT. On a device that replays
 * faults (PIMID_FAULTS_REPLAY), such a PE waits while the driver brings the
 * page in, then goes on; the status counts these faults. In either mode a PE
 * that touches memory the launch did not declare, or an address no mapping
 * allows, or makes a system call, ends the launch with PIMID_ST_FAULT, and the
 * launch's other PEs are stopped.
 *
 * A continuation launch moves the calling thread itself onto one PE:
 *
 *   pimid_continue(d, 0);                       from here on, this thread runs on a PE of d
 *   ...                                         (no system calls)
 *   pimid_return();                             back on the host
 *
 * The PE takes over the thread's register file (general registers, flags,
 * FS and GS base) and its XSAVE image (x87, SSE and AVX state, MXCSR) and runs
 * on from the return of pimid_continue(), on the thread's own stack and
 * thread-local storage. pimid_return(), executed on the PE, hands the
 * register file and the XSAVE image back, and the thread runs on from the
 * return of pimid_return(). Meanwhile the thread waits in the driver. The
 * launch pins the library's memory, the pages present in the thread's stack
 * (the 256 KiB below the call are touched first) and in the other thread
 * stacks, and the whole of every other private mapping up to 256 MiB
 * (PIMID_PE_PIN_MB), its missing pages faulted in; larger mappings are pinned
 * where present. While a thread runs on a PE, the allocation functions take
 * memory from the context's PE heap (PIMID_PE_HEAP_KB, 1 MiB by default) when
 * the program is linked with
 *   -Wl,--wrap=malloc,--wrap=free,--wrap=calloc,--wrap=realloc,
 *   -Wl,--wrap=aligned_alloc,--wrap=posix_memalign,--wrap=memalign
 * A continuation that fails (a fault on the PE) ends the process: the PE may
 * have changed the thread's stack.
 */
#ifndef LIBPIMID_H
#define LIBPIMID_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pimid_dev pimid_t;

struct pimid_info {
    unsigned num_pes;          /* PEs of the device */
    unsigned num_contexts;
    unsigned free_pes;
    unsigned placement, units, pes_per_unit;
    int mem_node[8];           /* memory nodes without CPUs (device memory), -1 after the last */
    int host_node;
    unsigned ctx_pes;          /* this context's PEs */
    unsigned ctx_first;
    int alloc_node;            /* the node pimid_alloc places memory on; -1: no device node, ordinary memory */
    unsigned fault_mode;       /* PIMID_FAULTS_* (pimid.h): 0 = the device pins, else it replays PE page faults */
    unsigned unit_pages;       /* pages of one placement unit in that node; 0: no PE-local memory */
    unsigned launch_mode;      /* PIMID_LAUNCH_* (pimid.h): driver, user_ring or resident, and PIMID_LAUNCH_RING_IRQ */
};

struct pimid_status {
    unsigned status;           /* PIMID_ST_* (pimid.h): 2 done, 3 fault, 4 aborted, 5 refused */
    unsigned reason;
    unsigned fault_pe, fault_vector, fault_error;
    uint64_t fault_addr, fault_rip;
    uint64_t pinned_pages;
    unsigned faults;               /* PE page faults the driver resolved (replay mode) */
    unsigned fault_pages_on_node;  /* pages of those on the device's memory node */
};

/* opens /dev/pimid0 and creates a context with n_pes PEs (0: every free PE); NULL and errno on failure */
pimid_t *pimid_open(unsigned n_pes);
/* as pimid_open, on the n_pes PEs from PE first (EBUSY when one of them is taken) */
pimid_t *pimid_open_at(unsigned first, unsigned n_pes);
/* a rank's context: as pimid_open_at(pe, 1), for a thread that continues on PE pe (an MPI rank whose ranks are
 * threads). Of the process's PE-local memory it pins only its own: the mappings made for it and those pimid_map_local
 * made in the calling thread. Its continuations declare the rest without pinning it: the PE reaches it, through the
 * page table, while its pages are present */
pimid_t *pimid_open_rank(unsigned pe);
int pimid_query(pimid_t *d, struct pimid_info *info);
/* memory on the device's memory node (the first CPU-less node), touched by the caller; page-aligned */
void *pimid_alloc(pimid_t *d, size_t bytes);
/* memory in the placement units of the context's PE pe (its local memory on the device's memory node), zeroed and
 * present, page-aligned, and pinned now by every open context and by each context opened later (a launch finds it in
 * its context's pin cache; of the rank contexts, pimid_open_rank, only d and those of the calling thread pin it);
 * NULL and errno (ENODEV: no PE-local memory in this guest) */
void *pimid_alloc_pe(pimid_t *d, size_t bytes, unsigned pe);
/* as pimid_alloc_pe, cut into one slot per PE of the context (the k-th slot in the k-th PE's units), as a static
 * OpenMP schedule splits an array */
void *pimid_alloc_spread(pimid_t *d, size_t bytes);
/* frees a pimid_alloc or pimid_alloc_pe block; -1 when p is not one */
int pimid_dealloc(pimid_t *d, void *p);
/* without a context: bytes of device memory whose slot i (slot_bytes each, a multiple of 4096; 0: one slot) is placed
 * in the units of the device's PE first_pe + i, each page at its first touch; its present pages are pinned by every
 * open context, by each context opened later, and again when a region opens (pimid_pin_local); of the rank contexts
 * (pimid_open_rank), only those of the calling thread pin it; NULL and errno */
void *pimid_map_local(size_t bytes, size_t slot_bytes, unsigned first_pe);
/* the process's PE-local memory (pimid_alloc_pe, pimid_alloc_spread, pimid_map_local) pinned into d's pin cache now,
 * its pages present now: before a region's first launch (the annotation layer and the continuations call it when a
 * region opens). Every PE-local mapping, or for a rank's context (pimid_open_rank) its own only */
void pimid_pin_local(pimid_t *d);
/* a range every later launch pins (writable: the PEs may write it) */
int pimid_pin(pimid_t *d, const void *p, size_t bytes, int writable);
/* kept for older programs: every launch declares the process's private mappings as they are at that launch (its
 * code, data, heap and stacks) and pins their pages present then, whether or not this is called */
int pimid_pin_mapped(pimid_t *d);
/* fn(arg) on n PEs (n <= the context's PEs); returns 0 or -errno. How it reaches the PEs is the device's launch model
 * (info.launch_mode): a system call (driver), a command in the context's ring and a store to its doorbell
 * (user_ring), or the context's resident team of PEs, started by its first launch (resident) */
int pimid_launch(pimid_t *d, void (*fn)(void *), void *arg, unsigned n);
/* until the launch ends; 0 when every PE returned, -1 otherwise (st says why). driver: asleep until the completion
 * interrupt; user_ring: polls the ring's completion record (with the device's ring interrupt: asleep until it);
 * resident: polls the team's completion */
int pimid_wait(pimid_t *d, struct pimid_status *st);
/* as pimid_wait, polling the device instead of sleeping on its interrupt */
int pimid_wait_poll(pimid_t *d, struct pimid_status *st);
/* resident: the context's team ends (its PEs return) and its launch is collected; nothing in the other models */
void pimid_team_end(pimid_t *d);
/* ends the launch in progress where its PEs are; pimid_wait then reports PIMID_ST_ABORTED */
int pimid_abort(pimid_t *d);
void pimid_close(pimid_t *d);

/* the continuation launch (above): returns 0 on the PE; -errno on the host when the launch cannot start */
#define PIMID_CONT_POLL 1u         /* the thread polls the device while its PE runs */
int pimid_continue(pimid_t *d, unsigned flags);
/* on the PE of a continuation: back to the host (elsewhere: nothing) */
void pimid_return(void);
/* 1 while the caller runs on a PE (a launch's or a continuation's) */
int pimid_on_pe(void);

/* on a PE: its index in the launch and the launch's PE count (0 and 1 on a continuation); on the host -1 and 0 */
int pimid_pe_index(void);
int pimid_pe_count(void);
/* on a PE: every PE of the launch waits here for the others */
void pimid_pe_barrier(void);
/* makes the context's PE heap now (programs linked with the allocation wraps); else the first launch makes it */
int pimid_heap_prepare(pimid_t *d);
/* the pins a launch of n PEs makes (its ranges and the process's private mappings as they are now), made into d's pin
 * cache now, with no PE started: before a region, so that its first launch finds them there and costs what a later
 * launch does (the annotation layer calls it when an OpenMP program's region opens). 0 or -errno; nothing without
 * the pin cache (PIMID_PIN_CACHE=0) */
int pimid_launch_prepin(pimid_t *d, unsigned n);
/* placement (the driver's PLACE): memory a PE will use moved into that PE's units, its own unit first, as SE mode
 * keeps a PE's data in the PE's own memory; only present pages of anonymous memory the process alone maps and nothing
 * pins move. pimid_place: [p, p + bytes) into the context's PE pe. pimid_place_stack: the calling thread's stack (its
 * present pages, the 256 KiB below the caller touched first) and the context's frame block, into the context's first
 * PE. pimid_place_private: the process's private writable memory (made present where a continuation would pin it
 * whole) into the context's first PE, for a region that runs on one PE. pimid_place_pe_stacks: the launch record and
 * each PE's stack block into that PE. The annotation layer calls them before a region; 0 or -errno (ENODEV without
 * PE-local memory) */
int pimid_place(pimid_t *d, const void *p, size_t bytes, unsigned pe);
int pimid_place_stack(pimid_t *d);
int pimid_place_private(pimid_t *d);
int pimid_place_pe_stacks(pimid_t *d);
/* on a PE: the page of p (PE-local memory, say, that a scratchpad transfer reaches before anything touched it)
 * brought in, as a write when write is set. A PE of a continuation on a device in pin mode goes back to the host for
 * it and continues on its PE again; any other PE takes the page fault itself (in replay mode the driver brings the
 * page in and the PE runs on). 0, or -errno with the PE still where it was */
int pimid_page_in(void *p, int write);
/* a short description of a failed launch */
const char *pimid_status_text(const struct pimid_status *st, char *buf, size_t len);


/* ---- for programs that drive the device from a shared library (the OpenMP offload plugin) ---- */

/* a range one launch pins, besides the ranges every launch pins */
struct pimid_pin_range {
    const void *addr;
    size_t len;
    int writable;              /* the PEs may write it (missing pages are faulted in writable) */
};
/* pimid_launch with nr more ranges for this launch only */
int pimid_launch_ranges(pimid_t *d, void (*fn)(void *), void *arg, unsigned n,
                        const struct pimid_pin_range *r, size_t nr);
/* where the PE stacks are: PE i's stack is [*base + i * *stride, + *stride) */
void pimid_pe_stacks(pimid_t *d, uintptr_t *base, uintptr_t *stride);
/* every later launch also pins the library's own instructions a PE runs (its start and its end); a static program
 * has them present already, a shared library may not */
int pimid_pin_code(pimid_t *d);

#ifdef __cplusplus
}
#endif
#endif

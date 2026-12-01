/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid_omp.h: libpimid's internal interface for OpenMP on the PEs, shared by
 * libpimid.c, pimid_fs.c and pimid_omp.c. Not installed.
 *
 * The OpenMP state of a launch lives in its launch record (block 0 of the
 * context's memory, pinned for the launch); each PE's own state lives in its
 * PE record. Both are reset at every launch.
 */
#ifndef PIMID_OMP_H
#define PIMID_OMP_H

#include <stddef.h>
#include <stdint.h>

#include "libpimid.h"

#define PIMID_OMP_WS_SLOTS 16      /* work-sharing constructs in flight at once (loops and sections with nowait) */
#define PIMID_OMP_NAMED    16      /* names of critical constructs per launch */

enum {
    PIMID_WS_STATIC = 1,
    PIMID_WS_DYNAMIC,
    PIMID_WS_GUIDED,
    PIMID_WS_SECTIONS,
};

/* a work-sharing construct of a launch (a loop or sections), shared by its PEs */
struct pimid_omp_ws {
    uint64_t gen;              /* the construct's number in the launch (1, 2, ...); 0: the slot is unused */
    uint32_t lock;
    uint32_t left;             /* PEs that have not left the construct */
    uint64_t next;             /* the next iteration (section) to hand out, counted from 0 */
    uint64_t count;            /* its iterations (sections) */
    uint64_t start, end, incr; /* iteration k is start + k * incr, modulo 2^64 (signed and unsigned loops alike) */
    uint64_t chunk;            /* the schedule's chunk size; 0 for static: one block per PE */
    uint32_t kind;             /* PIMID_WS_* */
    uint32_t pad;
};

/* the OpenMP state of a launch */
struct pimid_omp_launch {
    uint32_t abort;            /* a PE refused a construct: the others end at their next wait */
    uint32_t crit_lock;        /* critical without a name */
    uint32_t atomic_lock;      /* GOMP_atomic_start/end */
    uint32_t rt_kind;          /* schedule(runtime): the caller's run-sched-var at the launch (PIMID_WS_*) */
    uint32_t heap_lock;        /* unused (the PEs allocate from the PE heap, pimid_heap.c) */
    uint32_t pad;
    uint64_t rt_chunk;
    const char *refused;       /* the construct a PE refused (a string of the program) */
    uint64_t single_count;     /* single constructs taken */
    struct {
        void **key;            /* the critical construct's name (the address GCC passes) */
        uint32_t lock;
        uint32_t pad;
    } named[PIMID_OMP_NAMED];
    struct pimid_omp_ws ws[PIMID_OMP_WS_SLOTS];
};

/* a PE's own OpenMP state */
struct pimid_omp_pe {
    uint64_t ws_gen;           /* the work-sharing constructs it has entered */
    uint64_t single_gen;       /* the single constructs it has met */
    uint64_t trip;             /* static schedule: the chunks it took in the current loop */
};

/* libpimid.c */
/* pimid_launch with the launch's OpenMP state set up: the first work-sharing construct already entered (a combined
 * parallel loop or sections; NULL for none) and the run-sched-var */
int pimid_launch_omp(pimid_t *d, void (*fn)(void *), void *arg, unsigned n, const struct pimid_omp_ws *first,
                     uint32_t rt_kind, uint64_t rt_chunk);
/* on a PE: its launch's and its own OpenMP state, its index and the PE count (0); on the host -1 */
int pimid_omp_self(struct pimid_omp_launch **ls, struct pimid_omp_pe **ps, int *pe, int *n);
/* after a launch: the construct a PE refused, or NULL */
const char *pimid_omp_refused(pimid_t *d);
/* a launch that ended with a system call on a PE: a description (heap growth named), or NULL */
const char *pimid_pe_syscall(const struct pimid_status *st, char *buf, size_t len);

/* pimid_fs.c: the device while a PIM region is open (and the caller is not a PE), else NULL */
pimid_t *pimid_fs_region_dev(void);

/* pimid_omp.c */
/* a parallel construct of a PIM region: a launch on the PEs, then its end; the program stops if it fails */
void pimid_omp_run(void (*fn)(void *), void *data, unsigned num_threads, const struct pimid_omp_ws *first);
/* libpimid.c: the context's information without a system call */
int pimid_info_of(pimid_t *d, struct pimid_info *info);
/* on a PE: the PE ends the launch, which the program reports naming the construct */
void pimid_omp_pe_refuse(const char *what) __attribute__((noreturn));

#endif

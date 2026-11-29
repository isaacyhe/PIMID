/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid_fs_omp.c: OpenMP in a full-system build (pimid_fs.c). Inside a PIM
 * region an OpenMP parallel construct runs on the PE device:
 * GOMP_parallel(fn, data, n) is a launch of fn(data) on n PEs (at most the
 * context's), and on a PE omp_get_thread_num() and omp_get_num_threads() are
 * its index and the PE count, and an OpenMP barrier is a barrier of the
 * launch's PEs; the other constructs are in pimid_omp.c. Outside a region,
 * and in a guest without the device, OpenMP is libgomp as usual.
 *
 * Link with libpimid.a and the wraps in libpimid.wrap:
 *   gcc ... libpimid.a @libpimid.wrap
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libpimid.h"
#include "pimid.h"
#include "pimid_omp.h"

pimid_t *pimid_fs_dev(void);
int pimid_fs_region_active(void);

void __real_GOMP_parallel(void (*fn)(void *), void *data, unsigned num_threads, unsigned flags);
void __real_GOMP_barrier(void);
int __real_omp_get_thread_num(void);
int __real_omp_get_num_threads(void);
int __real_omp_get_max_threads(void);

void __wrap_GOMP_parallel(void (*fn)(void *), void *data, unsigned num_threads, unsigned flags)
{
    if (pimid_pe_index() >= 0)
        pimid_omp_pe_refuse("a nested parallel region");
    if (!pimid_fs_region_active() || !pimid_fs_dev()) {
        __real_GOMP_parallel(fn, data, num_threads, flags);
        return;
    }
    pimid_omp_run(fn, data, num_threads, NULL);
}

void __wrap_GOMP_barrier(void)
{
    if (pimid_pe_index() >= 0)
        pimid_pe_barrier();
    else
        __real_GOMP_barrier();
}

int __wrap_omp_get_thread_num(void)
{
    int pe = pimid_pe_index();
    return pe >= 0 ? pe : __real_omp_get_thread_num();
}

int __wrap_omp_get_num_threads(void)
{
    return pimid_pe_index() >= 0 ? pimid_pe_count() : __real_omp_get_num_threads();
}

int __wrap_omp_get_max_threads(void)
{
    return pimid_pe_index() >= 0 ? pimid_pe_count() : __real_omp_get_max_threads();
}

/* pimid_fs.c, as a region opens (before it): the memory the PEs will use placed in their units (the process's private
 * memory on a context of one PE, else the launch record and each PE's stack), as SE mode keeps a PE's data in its own
 * memory; then the pins of the region's first launch made now (pimid_launch_prepin), for the PEs a parallel construct
 * without num_threads gets (pimid_omp_run), so that the first launch costs what a later one does */
void pimid_fs_omp_region(pimid_t *d)
{
    struct pimid_info i;
    unsigned n = (unsigned)__real_omp_get_max_threads();

    if (!d || pimid_query(d, &i))
        return;
    if (i.ctx_pes == 1)
        (void)pimid_place_private(d);
    else
        (void)pimid_place_pe_stacks(d);
    if (n > i.ctx_pes)
        n = i.ctx_pes;
    if (n)
        (void)pimid_launch_prepin(d, n);
}

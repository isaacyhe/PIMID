/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid_heap.c: the allocation functions of a program whose threads continue
 * on PEs (libpimid.h, pimid_continue), linked with
 *   -Wl,--wrap=malloc,--wrap=free,--wrap=calloc,--wrap=realloc,
 *   -Wl,--wrap=aligned_alloc,--wrap=posix_memalign,--wrap=memalign
 * On a PE they take memory from the context's PE heap (no system call, no page
 * fault); on the host they are the C library's. A PE heap block is freed into
 * its heap from any thread; a C library block freed on a PE is freed when its
 * thread is back on the host.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void *__real_malloc(size_t n);
void __real_free(void *p);
void *__real_calloc(size_t a, size_t b);
void *__real_realloc(void *p, size_t n);
void *__real_aligned_alloc(size_t align, size_t n);
int __real_posix_memalign(void **pp, size_t align, size_t n);
void *__real_memalign(size_t align, size_t n);

/* libpimid.c */
struct pe_heap;
int pimid_heap_on(void);
void *pimid_heap_alloc(size_t n, size_t align);
struct pe_heap *pimid_heap_owner(const void *p);
void pimid_heap_free(struct pe_heap *h, void *p);
size_t pimid_heap_size(const void *p);
void pimid_heap_defer(void *p);

void pimid_heap_real_free(void *p)
{
    __real_free(p);
}

void *__wrap_malloc(size_t n)
{
    if (pimid_heap_on())
        return pimid_heap_alloc(n ? n : 1, 16);
    return __real_malloc(n);
}

void __wrap_free(void *p)
{
    struct pe_heap *h;

    if (!p)
        return;
    h = pimid_heap_owner(p);
    if (h)
        pimid_heap_free(h, p);
    else if (pimid_heap_on())
        pimid_heap_defer(p);
    else
        __real_free(p);
}

void *__wrap_calloc(size_t a, size_t b)
{
    if (pimid_heap_on()) {
        size_t n;
        void *p;

        if (__builtin_mul_overflow(a, b, &n))
            return NULL;
        p = pimid_heap_alloc(n ? n : 1, 16);
        if (p)
            memset(p, 0, n);
        return p;
    }
    return __real_calloc(a, b);
}

void *__wrap_realloc(void *p, size_t n)
{
    struct pe_heap *h;
    size_t old;
    void *q;

    if (!p)
        return __wrap_malloc(n);
    h = pimid_heap_owner(p);
    if (!h && !pimid_heap_on())
        return __real_realloc(p, n);
    if (n == 0) {
        __wrap_free(p);
        return NULL;
    }
    old = h ? pimid_heap_size(p) : malloc_usable_size(p);
    if (h && n <= old)
        return p;
    q = __wrap_malloc(n);
    if (!q)
        return NULL;
    memcpy(q, p, old < n ? old : n);
    __wrap_free(p);
    return q;
}

void *__wrap_aligned_alloc(size_t align, size_t n)
{
    if (pimid_heap_on())
        return pimid_heap_alloc(n ? n : 1, align);
    return __real_aligned_alloc(align, n);
}

void *__wrap_memalign(size_t align, size_t n)
{
    if (pimid_heap_on())
        return pimid_heap_alloc(n ? n : 1, align);
    return __real_memalign(align, n);
}

int __wrap_posix_memalign(void **pp, size_t align, size_t n)
{
    if (pimid_heap_on()) {
        void *p = pimid_heap_alloc(n ? n : 1, align);

        if (!p)
            return ENOMEM;
        *pp = p;
        return 0;
    }
    return __real_posix_memalign(pp, align, n);
}

/* mpi_static_start.c -- lets PIMID's MPI library (src/parallel_abstraction/
 * pimid_mpi.cpp) start its ranks in a statically linked guest program.
 *
 * In a dynamically linked program the library interposes __libc_start_main
 * and finds the C library's own with dlsym(RTLD_NEXT, ...); the dynamic loader
 * has set up the C library by then. A static program has no loader: until the
 * C library's __libc_start_main has run, its environment and its IFUNC-
 * selected string functions (getenv, strcmp, ...) are not ready. So the image
 * builder compiles pimid_mpi.cpp with
 *   -D__libc_start_main=pimid_mpi_libc_start_main
 * and links with
 *   -Wl,--wrap=__libc_start_main -Wl,--wrap=dlsym
 * The program's start code calls __wrap___libc_start_main below, which lets the
 * C library start as usual with start_main as the program's main. start_main
 * then calls the library's start hook, whose "real __libc_start_main" (its one
 * dlsym call) is run_main: the C library is up, so it only calls the main it
 * is given -- the program's own, or the library's rank harness, which runs the
 * program's main on PIMID_MPI_RANKS threads, as under user mode. The library's
 * code is unchanged.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <string.h>
#include <unistd.h>

typedef int (*main_fn_t)(int, char**, char**);
typedef void (*void_fn_t)(void);

extern int __real___libc_start_main(main_fn_t, int, char**, main_fn_t, void_fn_t, void_fn_t, void*);
extern int pimid_mpi_libc_start_main(main_fn_t, int, char**, main_fn_t, void_fn_t, void_fn_t, void*);

static main_fn_t program_main;

/* the library's "real __libc_start_main" once the C library is up: call the main */
static int run_main(main_fn_t main_fn, int argc, char** argv, main_fn_t init_fn, void_fn_t fini_fn,
                    void_fn_t rtld_fini, void* stack_end) {
    (void)init_fn; (void)fini_fn; (void)rtld_fini; (void)stack_end;
    return main_fn(argc, argv, environ);
}

static int start_main(int argc, char** argv, char** envp) {
    (void)envp;
    return pimid_mpi_libc_start_main(program_main, argc, argv, NULL, NULL, NULL, NULL);
}

int __wrap___libc_start_main(main_fn_t main_fn, int argc, char** argv, main_fn_t init_fn,
                             void_fn_t fini_fn, void_fn_t rtld_fini, void* stack_end) {
    program_main = main_fn;
    return __real___libc_start_main(start_main, argc, argv, init_fn, fini_fn, rtld_fini, stack_end);
}

void* __wrap_dlsym(void* handle, const char* name) {
    if (handle == RTLD_NEXT && name && strcmp(name, "__libc_start_main") == 0)
        return (void*)&run_main;
    return NULL;
}

/* pimid-roi -- issues one of PIMID's region-of-interest markers from a shell.
 *
 * Usage: pimid-roi begin|end|snapshot
 * begin and end: the same magic operations as zsim_roi_begin() / zsim_roi_end()
 * in zsim_hooks.h. snapshot: the guest's snapshot point (magic op 3098), where
 * the boot of a deterministic snapshot stops (guest/image/init issues it once,
 * before it waits for a run request). Outside the simulator they do nothing.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>

static inline void magic_op(unsigned long op) {
    __asm__ __volatile__("" ::: "memory");
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"(op));
    __asm__ __volatile__("" ::: "memory");
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "begin")) { magic_op(1025); return 0; }
    if (argc == 2 && !strcmp(argv[1], "end")) { magic_op(1026); return 0; }
    if (argc == 2 && !strcmp(argv[1], "snapshot")) { magic_op(3098); return 0; }
    fprintf(stderr, "usage: pimid-roi begin|end|snapshot\n");
    return 2;
}

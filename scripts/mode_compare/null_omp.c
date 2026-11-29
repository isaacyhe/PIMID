/* null_omp.c -- the fixed cost of a run and of one offload: the ROI is one empty OpenMP parallel region.
 * SE mode: the team's threads move onto the PEs at the ROI begin and run nothing. OS mode (built with
 * -DPIMID_FULL_SYSTEM and libpimid): the parallel region is one launch on the PEs through /dev/pimid0.
 * -DPAD_BYTES=N adds N bytes of initialized data to the file (the program-transfer test). */
#include <stdio.h>
#include <omp.h>
#include "zsim_hooks.h"

#ifdef PAD_BYTES
static const char pad[PAD_BYTES] = {1};
#endif

int main(int argc, char** argv) {
    volatile int sink = 0;
    int n = 0;
#ifdef PAD_BYTES
    if (argc > 1000) puts(pad);
#endif
    (void)argv;
    zsim_roi_begin();
    #pragma omp parallel
    {
        if (omp_get_thread_num() == 0) n = omp_get_num_threads();
        if (omp_get_thread_num() < 0) sink = 1;
    }
    zsim_roi_end();
    printf("team %d\nBENCH_CHECKSUM: %d\nBENCH_DONE\n", n, (int)sink);
    return 0;
}

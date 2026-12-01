/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid_omp_pe.h: the launch record of an OpenMP target region on PIMID's PE device (OS mode), shared by the
 * offload plugin (libomptarget's pimid plugin, on the host) and the PE runtime (pimid_omp_pe.c, linked into every
 * target image, on the PEs).
 *
 * The plugin allocates one block per device: the launch record, then n_pes PE records, then n_pes + 1 team
 * records (one per group of PEs that runs a team, plus the team of a parallel region outside teams). Before each
 * launch it writes the fields above `zero_from` and zeroes the rest of the block. Every PE then starts at
 * __pimid_omp_pe_main(record).
 */
#ifndef PIMID_OMP_PE_H
#define PIMID_OMP_PE_H

#include <stdint.h>

#define PIMID_OMP_PE_ABI        2   /* 2 (1.13.2): launch_no and sync_local */
#define PIMID_OMP_MAX_ARGS      256     /* kernel arguments */
#define PIMID_OMP_MAX_FORK_ARGS 64      /* arguments of a teams or parallel region */
#define PIMID_OMP_SER_DEPTH     8       /* nested serialized parallel regions */

/* the runtime calls a PE does not run: the PE records which one and ends the launch with an invalid-opcode fault */
enum pimid_omp_pe_error {
    PIMID_OMP_ERR_NONE = 0,
    PIMID_OMP_ERR_TASK,            /* explicit tasks */
    PIMID_OMP_ERR_ORDERED,         /* ordered regions */
    PIMID_OMP_ERR_DOACROSS,        /* doacross loops */
    PIMID_OMP_ERR_COPYPRIVATE,     /* single copyprivate */
    PIMID_OMP_ERR_ALLOC,           /* OpenMP memory allocators */
    PIMID_OMP_ERR_THREADPRIVATE,   /* threadprivate variables */
    PIMID_OMP_ERR_WTIME,           /* omp_get_wtime, omp_get_wtick */
    PIMID_OMP_ERR_ARGS,            /* a teams or parallel region with more than PIMID_OMP_MAX_FORK_ARGS arguments */
    PIMID_OMP_ERR_NESTING,         /* serialized parallel regions nested deeper than PIMID_OMP_SER_DEPTH */
    PIMID_OMP_ERR_LOCK,            /* OpenMP lock routines */
    PIMID_OMP_ERR_COUNT
};

struct pimid_omp_team;

struct pimid_omp_pe {               /* one per PE */
    int32_t gtid;                   /* the PE's index in the launch */
    int32_t tid, nth;               /* thread number and thread count of the innermost parallel region */
    int32_t team, nteams;           /* team number and team count (0 and 1 outside teams) */
    int32_t team_size;              /* the PEs of this PE's team */
    int32_t level;                  /* nesting of parallel regions */
    int32_t in_teams;
    int32_t push_nth;               /* num_threads of the next parallel region (0: none) */
    int32_t push_nteams, push_tlimit;
    int32_t def_nth;                /* omp_set_num_threads (0: none) */
    uint32_t seen_league;           /* the last league job seen */
    uint32_t seen_team;             /* the last team job seen */
    uint32_t single;                /* single constructs met in this region */
    int32_t ser_depth;
    struct pimid_omp_team *tm;      /* the team whose barrier and jobs this PE uses now */
    int64_t d_lb, d_ub, d_st;       /* a loop with a dynamic schedule: this PE's share */
    int32_t d_last, d_done;
    int32_t ser_save[PIMID_OMP_SER_DEPTH][2];  /* tid and nth saved by __kmpc_serialized_parallel */
} __attribute__((aligned(64)));

struct pimid_omp_team {             /* one per group of PEs */
    volatile uint32_t epoch;        /* a new job: a parallel region, or the end of the group's teams */
    volatile uint32_t kind;         /* 1 parallel region, 2 end */
    void *fn;
    int32_t argc, nth, team, nteams;
    volatile uint32_t single;
    uint32_t pad0;
    void *args[PIMID_OMP_MAX_FORK_ARGS];
    volatile uint32_t bar_count __attribute__((aligned(64)));
    volatile uint32_t bar_sense;
    uint32_t pad1[14];
} __attribute__((aligned(64)));

struct pimid_omp_launch {
    /* written by the plugin before each launch */
    uint32_t abi;
    uint32_t n_pes;                 /* PEs of this launch */
    uint32_t num_teams;             /* the num_teams clause (0: none) */
    uint32_t thread_limit;          /* the thread_limit clause (0: none) */
    uint64_t stk_base, stk_stride;  /* PE i's stack is [stk_base + i * stk_stride, + stk_stride) */
    void *kernel;                   /* the outlined target region */
    uint32_t nargs;
    uint32_t sync_local;            /* (1.13.2) 1: waits on PE-local flags (pe_sync: local), 0: on shared words (central) */
    uint64_t launch_no;             /* (1.13.2) the process's launches, counted: the PE flags' key */
    struct pimid_omp_pe *pe;        /* n_pes records */
    struct pimid_omp_team *team;    /* n_pes + 1 records */
    void *args[PIMID_OMP_MAX_ARGS];
    /* zeroed by the plugin before each launch */
    uint64_t zero_from __attribute__((aligned(64)));
    volatile uint32_t error;        /* enum pimid_omp_pe_error */
    volatile uint32_t red_lock;     /* reductions */
    volatile uint32_t lg_epoch __attribute__((aligned(64)));  /* a new league job */
    volatile uint32_t lg_kind;      /* 1 teams, 2 parallel region, 3 end of the target region */
    void *lg_fn;
    int32_t lg_argc, lg_nteams, lg_team_size, lg_groups, lg_nth;
    void *lg_args[PIMID_OMP_MAX_FORK_ARGS];
    volatile uint32_t lg_bar_count __attribute__((aligned(64)));
    volatile uint32_t lg_bar_sense;
} __attribute__((aligned(64)));

/* the block the plugin allocates for n PEs */
#define PIMID_OMP_BLOCK_BYTES(n) \
    (sizeof(struct pimid_omp_launch) + (size_t)(n) * sizeof(struct pimid_omp_pe) + \
     ((size_t)(n) + 1) * sizeof(struct pimid_omp_team))

#endif

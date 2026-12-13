# The same kernel in SE mode and OS mode

A kernel can run in both modes from one configuration file: only the host's `os` key differs
(`system.hosts[].os`, or `--os`). Both runs time the PEs with the same core, memory, network and power models, so the
device's work is comparable. They are still two different experiments: OS mode adds the operating system's work around
each offload, and the operating system, not PIMID, decides where the data lives. This page lists what differs between
the two runs and where each difference shows in the output.

## Running it

| | SE mode (`os: none`) | OS mode (`os: linux`) |
|---|---|---|
| OpenMP kernel | `benchmarks/pim_kernels/<kernel>/<kernel>_omp` | the image's `<kernel>_omp_pe`: the same source, built with libpimid ([guest/README.md](../guest/README.md#the-pe-device)) |
| Serial kernel | `benchmarks/pim_kernels/<kernel>/<kernel>` | `<kernel>_pe` |
| MPI kernel (PIMID's MPI, one rank per PE) | `benchmarks/pim_kernels/<kernel>/<kernel>_mpi` | `<kernel>_mpi_pe` |
| What reaches the PEs | the region's threads (OpenMP threads, the serial thread, the ranks) move onto the PEs at the ROI begin and back at its end | an OpenMP parallel region of the ROI is one launch through the driver (`/dev/pimid0`), or with `system.devices[].launch` a command in a ring the process writes itself (`user_ring`) or a work descriptor for PEs that stay launched (`resident`) ([os_mode.md](os_mode.md#46-launch-models)); a serial kernel's thread, and each rank of an MPI kernel, continues on its PE at the ROI begin with its registers and stack (a continuation) and comes back at the ROI end |

```
./build/pimid --method exec --config CONFIG.yaml --os none  --workload benchmarks/pim_kernels/gemv/gemv_omp --size 512 --workload-type openmp
./build/pimid --method exec --config CONFIG.yaml --os linux --workload guest/out/bin/gemv_omp_pe          --size 512 --workload-type openmp
```

## What differs, and where it shows

| | SE mode | OS mode | Where it shows |
|---|---|---|---|
| **Before the ROI** | Simulated from the program's start (by default `simulation.pre_roi: fast`: at `pre_roi_cpi` cycles per instruction, default 2, no access timed, `warm` fed functionally; `detailed` times it). At the ROI begin the models start cold by default (`simulation.roi_start`: caches, predictors, DRAM rows and queues as built, the setup's dirty lines written back untimed); `warm` keeps what the setup left, and the offload's coherence flush then writes its dirty lines back. An out-of-order or in-order core's pipeline is emptied at its current cycle (`pre_roi: detailed` leaves instructions in flight; they are squashed untimed, and the clock does not move). | Run untimed. Cold by default, the same set with the TLBs; `warm` feeds the untimed run's fetches, accesses and branches into the caches, TLBs and predictors. Each OpenMP launch's coherence flush then writes the dirty lines back before its PEs start, as SE mode's does (with `resident`, the first region's launch only), and a continuation's PE flushes at the region's start before the region's work. The cores' pipelines start empty. | the `[roi] cold start` line; memory-controller accesses in the ROI; `xingFlushBytes` |
| **The offload** | The threads move to the PEs; the doorbell, command and acknowledgement delay each PE's start. | A system call into the driver: it declares the memory the PEs may reach, pins what its pin cache does not hold yet, writes the launch descriptor and rings the doorbell. Each PE then starts after the same delay. The last PE's end raises an interrupt and the wait call returns; the pins stay cached for the next launch. Both kinds of offload make their pins before the ROI begins: a continuation (serial and MPI kernels) pins the memory it will use, and an OpenMP program's first launch has its pins made at the region's start, so the region holds the launches and the waits. That is the default launch model, `driver`; `user_ring` replaces the two system calls by stores to the process's ring and doorbell page and a polling loop, and `resident` makes one launch and then a descriptor write and a closing barrier per region. | the host core's instructions and cycles in the ROI; the `[pe]` and `[system] kernel events` lines |
| **The host during the offload** | Idle. | Runs the driver before and after the PEs, halts while they run, and takes the completion interrupt and any timer tick (`driver`, and `user_ring` with `completion: interrupt`); polls the completion in its own memory and keeps its CPU (`user_ring`, `resident`). | `[system] halted CPUs`, `[system] kernel events` |
| **Where the data lives** | PIMID places pages by address; a kernel's placement step puts each PE's share in that PE's own unit, and a page the PE touches first in the ROI goes to the PE's memory, from the unit the PE sits at. | Linux picks the physical pages, and the driver places the memory a PE will use in that PE's units before the region, own unit first, as SE mode's first touch does: the kernels' device layout and `pimid_malloc` (PE-local memory, `pimid_alloc_pe`, `pimid_alloc_spread`), and a serial kernel's or a rank's other data. `pimid_alloc` memory is on the device's node, other memory on the host's; its unit follows the device's interleaving of guest-physical addresses. | the `[pe] PE memory accesses` line (OS mode); `ftPages` (SE mode); the PE memory latency |
| **The PE's path to memory** | An access to the PE's own unit takes no hop and makes no packet; an access to another unit crosses the configured device network. | The same rule, at the access's guest-physical address. | `Total packets`, `Busiest tree link`; the PE memory latency |
| **The PE scratchpad** | Served (`pim.pe.spm_bytes`): the kernels stage their data through it. | Served the same way: the scratchpad binds to the PE that runs the launch or the continued thread, with SE mode's semantics and costs. | `spmReads`, `dmaLines`; the PE memory accesses |
| **PIMID's MPI on the PEs** | The one-copy transport: a message is its header line, its copy and its FIN line, made by the PE's message engine or copy loop and priced as the PE's memory accesses; barriers and the PIM runtime's primitives as PIMID's rules charge them; the library's own work and its waits are not timed. | The same transport and rules: the engine's lines are priced at their guest-physical addresses; the windows and the primitives are recognised in the guest and charged as in SE mode, in the PE's own cycles. The library's instructions inside its windows still count among the PEs' instructions (SE mode removes them), but take no time: their cycles are rewound and their accesses are not fed to the memory models. | the `[mpi] one-copy transport`, `[pim-runtime]` and `[pe] MPI library` lines; the PE instructions |
| **The DRAM charges of ranks on the PEs** | A rank's accesses are charged when they issue and reconciled with what the replayed DRAM controller measured; each rendezvous is settled first, so a rank's over-charges are refunded and its delays applied before the ranks meet. | Reconciled with what the replayed controller measured, at every phase barrier rather than at each rendezvous: the guest runs the program as one process, so its ranks' accesses are replayed and their balances reconciled at the phase barriers, as for the threads of any program. A rank's over-charges are refunded from its later charges and its delays applied. A PE memory access of the 2-D stencil or BFS on 8 PEs costs 17-23 cycles after the reconciliation, against 20-31 in SE mode (started cold). | `reconcileRefunds`, `reconciledCycles` and `reconcilePending` in `zsim.out`; the run time of MPI kernels on several PEs |
| **The OpenMP runtime on the PEs** | The PE threads stay resident: a parallel region's start is a broadcast over the device network and its end a barrier. These events, and the barriers and queries inside the region, are charged as the PIM runtime's primitives, and the runtime's code is not counted as the program's. | Each parallel region is a launch from the host (the offload row above), or with `launch: resident` a region of PEs that stay launched: a descriptor write starts it and a barrier among its PEs ends it, as SE mode's resident threads, with the PEs polling between regions. libpimid's barriers and work sharing run on the PEs as the program's code, timed like it: about 1-2 % of the PEs' cycles, the order of SE mode's primitive charges. | the `[pim-runtime]` line (SE mode); the PE instructions |
| **Address translation on the PEs** | None. | The PEs translate through the launching process's page table; their TLB misses and page walks are priced. | `[system] TLB` |
| **A PE touching a new page** | Handled as for any thread. | With `system.devices[].faults: pin` (the default) a PE that touches a declared page that was not present when the launch began ends the launch with an error; with `replay` it stalls while the driver brings the page in, then runs the access again. A continuation pins the part of its PE-local memory it uses whole, so its slot's pages are present; a scratchpad transfer into a page that is still missing is answered "not present" and the kernel brings the page in. A PE's `malloc` takes memory from the context's PE heap, made and pinned before the region. | the program's `[libpimid]` message; the `[pe] replayable page faults` line |
| **Run time** | The latest PE's ROI end on its own clock, plus the DRAM balance, in PE cycles. | The elapsed simulated time from ROI begin to ROI end on the global clock, in host cycles; the driver's work before and after the PEs is inside it. | `roiWallCycles`, `roiWallSource`; compare the two modes in seconds |
| **Energy** | Priced over the run time. | Priced over the run time: the longer window adds the static power of that time. | the power report |

**Separating the scratchpad.** To see how much of a run comes from the scratchpad alone, run either mode once more
with `pim.pe.spm_bytes: 0`: the kernel then takes its path without a scratchpad.

## How close they are

The same kernels, sizes and system in both modes (the co-simulation reference system with DDR5 or HBM3 device memory,
1 or 8 PEs; `scripts/mode_compare/mode_matrix.sh`), each run's time on its own run-time clock, OS mode against SE
mode. The PE time is the busiest PE's cycles in the ROI on the device's clock. The host time is the busiest host
core's busy time in the ROI in OS mode; SE mode's host is idle while its threads are on the PEs. The SE-mode runs
simulate the program's setup in full (`simulation.pre_roi: detailed`, as every release before 1.13.3); at the default,
`fast`, their regions' run times on DDR5 move by -1.2 % to +3.2 % ([yaml_reference.md](yaml_reference.md#before-the-region-simulationpre_roi)).

| Kernels | Run time, 1 PE | Run time, 8 PEs | PE time, 1 PE | PE time, 8 PEs | Host time in the region (OS mode) |
|---|---|---|---|---|---|
| serial (a continuation) | 0.99-1.15 | 0.99-1.15 | 1.00-1.16 | 1.00-1.16 | 0.07-0.29 ms |
| PIMID's MPI (one rank per PE) | 1.00-1.14 | 0.73-1.01 | - | - | 0.06-0.31 ms |
| OpenMP (`launch: driver`), started cold | 1.03-1.27 | 1.19-2.05 | 1.00-1.12 | 0.79-1.03 | 0.20-0.86 ms |
| OpenMP (`launch: driver`), started warm | 1.04-1.30 | 1.15-1.49 | 1.02-1.23 | 0.88-1.40 | 0.14-0.59 ms |
| an empty OpenMP region (`driver`) | 8.5-28 | 8.9-26 | - | - | 0.05-0.17 ms |

For an MPI kernel, SE mode's PE cycles also hold each rank's protocol after its ROI end, so the PE time is not
compared there.

The OpenMP kernels under each launch model (`system.devices[].launch`, [os_mode.md](os_mode.md#46-launch-models)):
run time OS/SE, median and range over the five kernels on DDR5 and HBM3 device memory; the empty region's run time.

| `launch` | 1 PE, cold | 8 PEs, cold | 1 PE, warm | 8 PEs, warm | the empty region, 8 PEs | the host in the region |
|---|---|---|---|---|---|---|
| `driver` | 1.08 (1.03-1.27) | 1.33 (1.19-2.05) | 1.11 (1.04-1.30) | 1.29 (1.15-1.49) | 60-173 us | runs the driver, halts while the PEs run |
| `user_ring` | 1.01 (1.00-1.13) | 1.00 (0.86-1.17) | 1.06 (1.02-1.21) | 1.06 (0.82-1.29) | 17-38 us | polls throughout |
| `user_ring`, `completion: interrupt` | 1.05 (1.01-1.21) | 1.11 (0.93-1.39) | 1.09 (1.04-1.27) | 1.14 (0.92-1.34) | 45-91 us | halts while the PEs run |
| `resident` | 1.04 (1.02-1.16) | 1.20 (0.91-1.72) | 1.07 (1.03-1.21) | 1.12 (0.84-1.45) | 38-138 us | polls throughout |

SE mode's empty region takes 6.7-7.7 us on 8 PEs. The busiest PE's time is the same under the three models within a
few per cent (8 PEs, cold: 0.77-1.03 with `driver` and the two `user_ring` forms, 0.79-1.12 with `resident`, whose
PEs also poll between regions).

- **Serial kernels.** The PEs run the same instructions (within 3 %), scratchpad transfers and memory path. A
  continuation writes the host's dirty lines back when its region begins, as SE mode does at the ROI begin; started
  warm, OS mode's caches hold more dirty lines than SE mode's (the guest's whole untimed run is fed to them), so its
  flush is larger (STREAM triad started warm: 1.15 with DDR5 and 1.08 with HBM3, against 1.00 and 1.01 started cold).
  The flush's memory-controller balance is the host's, its source, as in SE mode, so OS mode's host time of a serial
  or MPI region includes it. What is left is the continuation's host part, the run time's 5 us grain, and for GEMV and
  the 2-D stencil with HBM3 a higher PE memory latency.
- **PIMID's MPI.** On one PE the two modes agree within 1 % started cold; started warm OS mode takes 1.02-1.14 times
  SE mode's time, with the larger flush of the serial kernels. On 8 PEs OS mode takes 0.73-1.01 times SE mode's time,
  mostly for two reasons that are not the messages:
  - SE mode starts the ranks one after another inside the region, about 2.8 k PE cycles apart, so the last of 8
    starts 19.4-19.5 k PE cycles (39 us) after the region begins. OS mode's ranks have all started when the region
    begins.
  - The replayed DRAM measures shorter latencies in OS mode for these kernels, with fewer row conflicts (BFS on DDR5,
    started cold: 43 % of the requests against 48 %), so a PE memory access costs less (BFS on DDR5: 18.4 cycles
    against 22.4 on average over the PEs).

  STREAM triad sends no message in the region: its difference is the ranks' start, the DRAM balance SE mode adds at
  the region's end and the last rank's own time, with the same instructions and scratchpad transfers. In BFS the
  difference also holds the messages and the waits for the slowest rank. The MPI library's instructions inside its
  windows take no time in either mode.
- **OpenMP, `driver`.** Started cold on 8 PEs, the busiest PE takes SE mode's time or less (0.79-1.03). The difference
  in run time is the host's launch path inside the region: the driver call, the completion interrupt and the wake of
  the waiting thread, 0.2-0.86 ms per program for one to ten launches. That is a real cost of a device that the host
  drives through a driver; SE mode models PE threads that stay resident. The largest factors are the shortest regions:
  STREAM triad and histogram on 8 PEs take 0.24-0.43 ms in SE mode. On one PE, BFS's PE time is 1.12 times SE mode's,
  with more PE memory accesses and DRAM row misses in OS mode. Started warm, each launch's coherence flush writes the
  setup's dirty lines back, and the PEs start once its writebacks are in their banks, in both modes: with DDR5 on 8
  PEs STREAM triad's mean PE memory latency is 33.3 cycles against SE mode's 31.7. OS mode's warm flush is larger
  (above), so its PEs wait longer for the drain (538,640 cycles in all over the 8 PEs, against 89,800), and STREAM
  triad's busiest PE takes 1.40 times SE mode's time.
- **OpenMP, `user_ring`.** The region makes no system call: the host writes the command and the doorbell, the device
  starts the PEs, and the host polls the completion. Started cold on 8 PEs the run time is SE mode's within 17 % for
  every kernel (0.86-1.17); the 2-D stencil and BFS, with ten and seven regions, take 0.86-0.99 of SE mode's time,
  whose resident threads pay a broadcast and a barrier over the device network per region where OS mode's PEs start
  from a command each. With `completion: interrupt` the host's CPU halts while the PEs run, and the wait's system call,
  the interrupt and the wake add 6-100 us per region (one cell, GEMV on 8 PEs with HBM3 started cold, takes 15 us
  less).
- **OpenMP, `resident`.** The first region pays one launch through the driver (the empty region: 38-138 us); later
  regions cost a descriptor write and a barrier. Programs of one region therefore stay near `driver`'s time (STREAM
  triad, GEMV and histogram on 8 PEs, cold: 1.16-1.72 against 1.23-2.05), and those of many regions come close to
  `user_ring`'s (the 2-D stencil and BFS on 8 PEs, cold: 0.91-1.03 against 0.86-0.99).
- **An empty region** is the launch alone: 60-173 us with `driver`, 17-38 us with `user_ring`, against SE mode's
  6.7-7.7 us.

`simulation.roi_start` cold and warm give nearly the same factors for the serial and MPI kernels (warm adds the
larger flush at the region's start). Checksums are the same in every cell. MPI between host ranks (PIMID's MPI in both
modes, or MPICH processes bound to cores in OS mode, the ranks on one more CPU than there are ranks) is 1.5-6.6 times
SE mode in OS mode with PIMID's MPI and 1.8-5.3 times with MPICH: the waits of thread ranks are system calls and
wake-up interrupts under the guest kernel, and MPICH's ranks poll.

## Speed

An OS-mode run costs more wall time than an SE-mode run of the same kernel. Most of it comes before the ROI (SE mode
runs a program up to its ROI fast by default, `simulation.pre_roi: fast`, in a tenth of the host time a detailed run
takes on 9 cells of the 1.12.300 design-space runs):

- the snapshot's boot, once per machine (each PE count is its own machine);
- for every run, the snapshot's restore, the program's copy into the guest (one pass through the firmware
  configuration device) and the program up to its ROI, all untimed: about ten seconds for a static kernel.

The ROI itself costs about the same host time in both modes. QEMU's own memory is a few hundred MB in OS mode (the
guest's memory, the translation cache, one thread per PE) against tens of MB in SE mode. Whichever mode runs, the
simulator's memory and power models are the largest process.

## Regenerating the comparison

`scripts/mode_compare/mode_matrix.sh --out DIR` runs the comparison on one machine: DDR5 and HBM3 device memory, 1 and
8 PEs, the OpenMP, serial and MPI forms of the PIM kernels and a program whose ROI is one empty parallel region (the
fixed cost of an offload), each in SE mode and in OS mode and with the region started cold and warm, plus MPI between
four host ranks on five cores (PIMID's MPI in both modes, MPICH in OS mode). `--modes os` runs the OS-mode side only,
`--starts`, `--pes`, `--mems`, `--forms` and `--kernels` choose a part; `--set full` and `--set speed` run the earlier
OpenMP-only sets (with 64 PEs, the no-scratchpad and host-alone cells). `scripts/mode_compare/mode_table.py
--equivalence DIR/cells [DIR2/cells ...]` prints the tables: the run-time and PE-time factors and OS mode's host time
by form, region start and PE count, and every cell's counters; with several machines it checks that every cell's
simulated values agree.

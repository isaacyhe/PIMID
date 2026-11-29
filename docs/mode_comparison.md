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
| What reaches the PEs | the region's threads (OpenMP threads, the serial thread, the ranks) move onto the PEs at the ROI begin and back at its end | an OpenMP parallel region of the ROI is one launch through the driver (`/dev/pimid0`); a serial kernel's thread, and each rank of an MPI kernel, continues on its PE at the ROI begin with its registers and stack (a continuation) and comes back at the ROI end |

```
./build/pimid --method exec --config CONFIG.yaml --os none  --workload benchmarks/pim_kernels/gemv/gemv_omp --size 512 --workload-type openmp
./build/pimid --method exec --config CONFIG.yaml --os linux --workload guest/out/bin/gemv_omp_pe          --size 512 --workload-type openmp
```

## What differs, and where it shows

| | SE mode | OS mode | Where it shows |
|---|---|---|---|
| **Before the ROI** | Simulated from the program's start. At the ROI begin the models start cold by default (`simulation.roi_start`: caches, predictors, DRAM rows and queues as built, the setup's dirty lines written back untimed); `warm` keeps what the setup left, and the offload's coherence flush then writes its dirty lines back. Instructions in flight at the ROI begin stay in the core's pipeline. | Run untimed. Cold by default, the same set with the TLBs; `warm` feeds the untimed run's fetches, accesses and branches into the caches, TLBs and predictors, and each OpenMP launch's coherence flush then writes the dirty lines back (a continuation makes none). The cores' pipelines start empty. | the `[roi] cold start` line; memory-controller accesses in the ROI; `xingFlushBytes` |
| **The offload** | The threads move to the PEs; the doorbell, command and acknowledgement delay each PE's start. | A system call into the driver: it declares the memory the PEs may reach, pins what its pin cache does not hold yet, writes the launch descriptor and rings the doorbell. Each PE then starts after the same delay. The last PE's end raises an interrupt and the wait call returns; the pins stay cached for the next launch. Both kinds of offload make their pins before the ROI begins: a continuation (serial and MPI kernels) pins the memory it will use, and an OpenMP program's first launch has its pins made at the region's start, so the region holds the launches and the waits. | the host core's instructions and cycles in the ROI; the `[pe]` and `[system] kernel events` lines |
| **The host during the offload** | Idle. | Runs the driver before and after the PEs, halts while they run, and takes the completion interrupt and any timer tick. | `[system] halted CPUs`, `[system] kernel events` |
| **Where the data lives** | PIMID places pages by address; a kernel's placement step puts each PE's share in that PE's own unit, and a page the PE touches first in the ROI goes to the PE's memory, from the unit the PE sits at. | Linux picks the physical pages, and the driver places the memory a PE will use in that PE's units before the region, own unit first, as SE mode's first touch does: the kernels' device layout and `pimid_malloc` (PE-local memory, `pimid_alloc_pe`, `pimid_alloc_spread`), and a serial kernel's or a rank's other data. `pimid_alloc` memory is on the device's node, other memory on the host's; its unit follows the device's interleaving of guest-physical addresses. | the `[pe] PE memory accesses` line (OS mode); `ftPages` (SE mode); the PE memory latency |
| **The PE's path to memory** | An access to the PE's own unit takes no hop and makes no packet; an access to another unit crosses the configured device network. | The same rule, at the access's guest-physical address. | `Total packets`, `Busiest tree link`; the PE memory latency |
| **The PE scratchpad** | Served (`pim.pe.spm_bytes`): the kernels stage their data through it. | Served the same way: the scratchpad binds to the PE that runs the launch or the continued thread, with SE mode's semantics and costs. | `spmReads`, `dmaLines`; the PE memory accesses |
| **PIMID's MPI on the PEs** | Messages, barriers and the PIM runtime's primitives are charged by PIMID's MPI rules; the library's own transport and its communication windows are not timed as the program's accesses. | The same rules: the transport ranges, the windows and the primitives are recognised in the guest and charged as in SE mode, in the PE's own cycles. The library's instructions inside its windows still count among the PEs' instructions (SE mode removes them), but take no time: their cycles are rewound and their accesses are not fed to the memory models. | the `[pim-runtime]` and `[pe] MPI library` lines; the PE instructions |
| **The DRAM charges of ranks on the PEs** | A rank's accesses are charged when they issue and reconciled with what the replayed DRAM controller measured; each rendezvous is settled first, so a rank's over-charges are refunded and its delays applied before the ranks meet. | Not yet reconciled when the ranks run on several PEs: no over-charge is refunded and no delay applied, and the ranks' balances stay pending to the region's end. A PE memory access of the 2-D stencil or BFS on 8 PEs costs 24-25 cycles, against 14-18 in SE mode. This is a known difference of OS mode, to be fixed in a later release; a single rank, a serial kernel and OpenMP launches are reconciled. | `reconcileRefunds`, `reconciledCycles` and `reconcilePending` in `zsim.out`; the run time of MPI kernels on several PEs |
| **The OpenMP runtime on the PEs** | The PE threads stay resident: a parallel region's start is a broadcast over the device network and its end a barrier. These events, and the barriers and queries inside the region, are charged as the PIM runtime's primitives, and the runtime's code is not counted as the program's. | Each parallel region is a launch from the host (the offload row above). libpimid's barriers and work sharing run on the PEs as the program's code, timed like it: about 1-2 % of the PEs' cycles, the order of SE mode's primitive charges. | the `[pim-runtime]` line (SE mode); the PE instructions |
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
core's busy time in the ROI in OS mode; SE mode's host is idle while its threads are on the PEs.

| Kernels | Run time, 1 PE | Run time, 8 PEs | PE time, 1 PE | PE time, 8 PEs | Host time in the region (OS mode) |
|---|---|---|---|---|---|
| serial (a continuation) | 1.00-1.09 | 1.00-1.09 | 1.00-1.09 | 1.00-1.09 | 0.04-0.14 ms |
| PIMID's MPI (one rank per PE) | 0.97-1.05 | 0.83-1.30 | - | - | 0.03-0.16 ms |
| OpenMP (launches), started cold | 1.03-1.35 | 1.06-1.97 | 1.00-1.26 | 0.78-1.04 | 0.20-0.82 ms |
| OpenMP, started warm | 1.04-1.34 | 1.00-1.65 | 1.02-1.31 | 0.78-1.48 | 0.13-0.59 ms |
| an empty OpenMP region | 7.0-24 | 7.3-22 | - | - | 0.05-0.17 ms |

For an MPI kernel, SE mode's PE cycles also hold each rank's protocol after its ROI end, so the PE time is not
compared there.

- **Serial kernels.** The PEs run the same instructions (within 3 %), scratchpad transfers and memory path (mean PE
  memory latency 0.94-1.24 times SE mode's). What is left is the continuation's host part, the run time's 5 us grain,
  and for the 2-D stencil with HBM3 a higher PE memory latency.
- **PIMID's MPI.** On one PE the two modes agree within 5 %, and on 8 PEs STREAM triad, GEMV and histogram are
  0.83-1.02. The 2-D stencil and BFS on 8 PEs take 1.17-1.30 times as long. The ranks' DRAM charges are not reconciled
  in OS mode (the table above), so a PE memory access costs 24-25 cycles, against 14-18 in SE mode. This is a known
  difference of OS mode, to be fixed in a later release. The MPI library's instructions inside its windows take no
  time in either mode.
- **OpenMP.** Started cold on 8 PEs, the busiest PE takes SE mode's time or less (0.78-1.04). The difference in run
  time is the host's launch path inside the region: the driver call, the completion interrupt and the wake of the
  waiting thread, 0.2-0.82 ms per program for one to ten launches. That is a real cost of a device that the host
  drives through a driver; SE mode models PE threads that stay resident (the OpenMP runtime row above). The largest
  factors are the shortest regions: STREAM triad and histogram on 8 PEs take 0.25-0.47 ms in SE mode. On one PE, BFS's
  PE time is 1.26 times SE mode's, with more PE memory accesses and DRAM row misses in OS mode. Started warm, each
  launch's coherence flush writes the setup's dirty lines back, and the PEs' accesses then wait longer in OS mode than
  in SE mode. With DDR5 on 8 PEs, STREAM triad's and histogram's mean PE memory latency is 102-104 cycles against
  33-37 started cold, while SE mode's is 41-42. Their busiest PE takes up to 1.5 times SE mode's time.
- **An empty region** is the launch alone: 0.05-0.17 ms against SE mode's 7-8 us.

`simulation.roi_start` cold and warm give the same factors for the serial and MPI kernels. Checksums are the same in
every cell, and every cell gives the same results on two host types. MPI between host ranks (PIMID's MPI in both
modes, or MPICH processes bound to cores in OS mode, the ranks on one more CPU than there are ranks) is 1.4-10.3 times
SE mode in OS mode with PIMID's MPI and 1.7-6.9 times with MPICH: the waits of thread ranks are system calls and
wake-up interrupts under the guest kernel, and MPICH's ranks poll.

## Speed

An OS-mode run costs more wall time than an SE-mode run of the same kernel. Most of it comes before the ROI:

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

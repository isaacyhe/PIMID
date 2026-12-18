# OS mode: running a program inside Linux

PIMID runs a host's program in one of two modes:

- **SE mode** (`os: none`, the default): the program runs alone under `qemu-x86_64`, and its system calls are
  served by the host's kernel. Every configuration without the `os` key runs this way.
- **OS mode** (`os: linux`): a stock Linux 6.8.12 boots under `qemu-system-x86_64`, and the program runs inside it.
  The guest kernel's page tables, system calls, exceptions, interrupts and scheduling are simulated with the
  program. With a device, the device's memory is a memory node of the guest without CPUs, and the device's PEs are an
  accelerator the guest drives through a driver, `/dev/pimid0`.

[modes.md](modes.md) compares the two modes. This guide covers OS mode: what to build, how to write a configuration,
how to run a program and offload part of it to the PEs, how repeatable runs and snapshots work, and the limits. The
last section helps choose between the two modes. Every key is described in
[yaml_reference.md](yaml_reference.md#guest-operating-system-os-os_config); the guest's software and its runner in
[guest/README.md](../guest/README.md).

Contents:
1. [What you need](#1-what-you-need)
2. [Writing a configuration](#2-writing-a-configuration)
3. [Running a program](#3-running-a-program)
4. [Offloading to the PEs](#4-offloading-to-the-pes)
5. [Repeatable runs and snapshots](#5-repeatable-runs-and-snapshots)
6. [Limits](#6-limits)
7. [SE mode or OS mode?](#7-se-mode-or-os-mode)

## 1. What you need

The Docker image ships everything below already built: `qemu-system-x86_64` with its firmware in
`/opt/pimid/external/qemu-system/`, the guest in `/opt/pimid/guest/out/`, and the two toolchains that build programs
for the guest: MPICH in `/opt/pimid/external/mpich/` and the OpenMP target toolchain in `/opt/pimid/external/llvm/`.
In a source tree, build PIMID as [build.md](build.md) describes, then the OS-mode QEMU and the guest. Everything
builds without root, from the tree's top directory (`pimid/`).

**The OS-mode QEMU.** The same QEMU 11.1.2 source as SE mode, with the tree's patches, built a second time:

```bash
scripts/build_qemu.sh system        # or: all (both binaries; about 2 minutes with QEMU_JOBS=64)
```

It installs `external/qemu-system/bin/qemu-system-x86_64`, stripped, and the four firmware files it loads in
`external/qemu-system/share/qemu/`; that directory works wherever it is copied. An empty `external/qemu` is cloned
first (QEMU v11.1.2); for a build without network, see [build.md](build.md#os-mode-qemu) (`QEMU_OFFLINE=1`).

**The guest.** Two kernels and the root image, into `guest/out/` (where OS mode looks for them):

```bash
guest/kernel/build.sh --jobs 64                     # guest/out/bzImage          (about 1 minute)
guest/kernel/build.sh --profile trimmed --jobs 64   # guest/out/bzImage-trimmed  (about 1 minute)
guest/mpich/build_mpich.sh --jobs 32                # external/mpich: MPICH, for MPI ranks as processes (about 3 minutes)
guest/omptarget/build_llvm.sh --jobs 32             # external/llvm: the OpenMP target toolchain (about 4 minutes)
guest/image/build_initramfs.sh                      # guest/out/initramfs.cpio.gz and guest/out/bin/ (about 1 minute)
```

- The kernel is stock Linux 6.8.12 with no patches; the tarball is downloaded from kernel.org and checked by its
  SHA-256 (`--src FILE` uses a local copy). `default` is `x86_64_defconfig` plus the options PIMID needs; `trimmed`
  leaves out the graphics, sound and USB drivers, for a smaller kernel and a shorter boot. Both build in PIMID's PE
  driver when the tree has it.
- The root image holds busybox, the guest tools and PIMID's kernels (stream triad, GEMV, BFS, 2-D stencil and
  histogram; serial, OpenMP `_omp` and MPI `_mpi`), all static, in `/pimid/bin`; the same programs are in
  `guest/out/bin/` on the host, ready to be given as a workload.
- With the PE device, the image build also writes `guest/out/lib/libpimid.a` and its headers in
  `guest/out/include/` (Section 4), and the OpenMP kernels built for the PEs (`<kernel>_omp_pe`).
- With MPICH in `external/mpich` (`guest/mpich/build_mpich.sh`, MPICH 4.3.2 from its release tarball), the image also
  holds MPICH's `mpiexec` and library, and the MPI kernels built with it (`<kernel>_mpich`, dynamically linked), whose
  ranks are processes (Section 3).
- With the OpenMP target toolchain in `external/llvm` (`guest/omptarget/build_llvm.sh`, LLVM 20.1.8 from its release
  tarball), the image also holds the target versions of STREAM triad, GEMV and histogram (`<kernel>_target`), a check
  program, and the loader and libraries they load (Section 4.4). Build the toolchain again after any change to
  libpimid: its PE-device plugin compiles its own copy.
- The builds are reproducible: the same tarball, configuration and toolchain give the same files, byte for byte, in
  any directory, from any checkout and on any machine (the OpenMP target toolchain carries a patch for this: stock
  clang names target regions after the source file's inode). The configurations record the toolchain (Ubuntu 24.04's gcc 13.3.0 and binutils 2.42); another one
  is refused unless `--allow-toolchain-mismatch` is given.
- A larger image adds layers to the small one, each built by a recipe in `guest/image/recipes/`:
  `guest/image/build_rootfs.sh --out DIR redis` writes `DIR/redis.cpio.gz`, used with `os_config.initrd`.

`./build/pimid --check-components` checks the simulator's plugins, among them `libpimid_detboot.so`, the plugin of a
deterministic boot (Section 5).

## 2. Writing a configuration

OS mode is a key of the host: `system.hosts[].os: linux`. `--os linux` on the command line sets it for every host and
overrides the YAML (`--os none` turns it off). It needs `--method exec`, one host and one workload binary. Settings of
the guest go under `system.hosts[].os_config`; every key is optional.

### 2.1 A host alone

A host with no device and no `system.memories[]` entry runs in OS mode only (SE mode refuses it): the guest has one
memory node, `os_config.memory`, on the host's own memory controller (`hosts[].memory`). This is the host-only Linux
baseline. `examples/host_only_linux.yaml`, with an `os_config` added:

```yaml
system:
  hosts:
    - name: host
      core_type: ooo_core
      num_cores: 4
      os: linux
      os_config:                     # optional
        cpus: 4                      # guest CPUs, 1 to num_cores (default num_cores)
        memory: 1G                   # the guest's memory (default 1G, a whole number of MiB)
        snapshot_deterministic: true # the default: the snapshot is the same file on every host (Section 5)
      frequency_mhz: 2000
      tech_node_nm: 22
      cache: { l1d_kb: 32, l1i_kb: 32, l2_kb: 256 }
      memory:
        technology: DDR5
      noc: { topology: crossbar, model: analytical, hop_cycles: 4 }
```

### 2.2 A host and a device: two memory nodes

With a device, the guest has two memory nodes: node 0 is the host's memory and has every guest CPU
(`os_config.memory`); node 1 is the device's memory and has none. The guest kernel places pages itself: a page goes
to node 0 when the program first touches it, unless the program asks for node 1 (`mbind`, `set_mempolicy`,
`move_pages`; `numactl` in a larger image). Every access is priced by the node its guest-physical address lands in.
Any co-simulation configuration runs in OS mode with `os: linux` added to its host:

- **The device as the host's memory** (no `system.memories[]` entry; `examples/cosim/host_device_basic.yaml`,
  `examples/cosim/baseline_host_4core.yaml`): both nodes are the device's array behind the host's memory controller,
  as the host uses it in SE mode. Node 0 is the host's share (the lowest pages of every placement unit), node 1 the
  rest of every unit, laid out by the device's address map.
- **A declared host memory** (a `system.memories[]` entry, as below): node 0 is that memory on its own controller;
  node 1 is the whole device, reached over the host-device link. A node-1 load or store pays the host's memory path,
  the link's load/store latency and the device's controller. The latency comes from the link's class
  (`power.link.link_type`, or the class the device's attachment implies) in `params/link/load_store.yaml`, and
  `power.link.load_store_ns` replaces it:

| Class | Added per load or store | Class | Added per load or store |
|---|---|---|---|
| `pcie_gen3` | 766 ns | `nvlink_3_0`, `nvlink_4_0` | 679 ns |
| `pcie_gen4`, `pcie_gen5` | 1026 ns | `nvlink_c2c` | 608 ns |
| `cxl_2_0`, `cxl_3_0` | 100 ns | `ualink_1_0` | 1000 ns |
| `interposer` | 4 ns | `dram_channel` | 0 |

```yaml
system:
  hosts:
    - name: host
      core_type: ooo_core
      num_cores: 4
      os: linux
      frequency_mhz: 2000
      tech_node_nm: 22
      cache: { l1d_kb: 32, l1i_kb: 32, l2_kb: 256 }
      noc: { topology: crossbar, model: analytical, hop_cycles: 4 }
  memories:
    - name: main_memory              # the host's own memory: node 0
      attachment: external
      tech_node_nm: 22
      memory: { technology: DDR5 }
  devices:
    - name: device                   # the device's memory: node 1, over the link
      attachment: external
      frequency_mhz: 2000
      tech_node_nm: 22
      pe_type: alu_core
      num_pes: 8
      pim: { placement: { level: BANK }, mc: { type: simple } }
      memory: { technology: DDR5, banks: 16 }
      noc: { model: detailed }
  network: { topology: crossbar, model: detailed }
power:
  link:
    link_type: cxl_2_0               # a node-1 access adds 100 ns
    # load_store_ns: 250             # or give the added latency directly
```

The run prints the layout (`[guest] memory:`, `[guest] guest memory nodes`) and, at the end, the guest's memory
requests by node. Inside the guest, `/pimid/bin/pimid-numa show` lists the nodes, `pimid-numa probe MIB` places one
buffer by first touch and one on node 1 and sweeps both, and `pimid-numa chase NODE MIB STEPS` measures a node's
load-to-use latency. `system.page_placement: standalone` (the simulator's own placement in SE mode) is refused in
OS mode: the guest kernel places the pages.

### 2.3 The PEs

With a device whose node has PEs (`num_pes`), the guest also gets the PE device: QEMU adds `-device pimid-pe,pes=N`,
and the guest kernel's driver exposes it as `/dev/pimid0` (Section 4). The PEs are processors the guest does not see
as CPUs; each runs on one of the device's PE cores, the guest CPUs on the host's cores. Guest CPUs and PEs together
number at most 2 048. `PIMID_COSIM_NO_OFFLOAD=1` runs the same configuration without the PE device (the device's
memory stays node 1): the host-only baseline of an offload.

### 2.4 The guest machine

| Key | Default | What it sets |
|---|---|---|
| `cpus` | `num_cores` | guest CPUs; each runs on one simulated host core |
| `memory` | `1G` | node 0 (the host's memory) |
| `cpu_model` | `EPYC-Genoa` | the CPU the guest sees: any model `qemu-system-x86_64 -cpu help` lists |
| `kernel_profile` | `default` | `default` or `trimmed` |
| `kernel`, `initrd` | `guest/out/...` | another kernel (a bzImage) or root image |
| `cmdline` | `guest/run/cmdline` | the kernel command line; the same for every run, part of the machine |
| `profile` | the CPU model's | the kernel event-cost profile (2.5) |
| `snapshot` | `auto` | `auto`, a file, or `none` (the boot is timed) (Section 5) |
| `snapshot_deterministic` | `true` | `true`: the snapshot is the same file on every host; `false`: a host-timed snapshot (Section 5) |
| `phase_ns` | 5 000 ns at 2 GHz | the simulator's phase in guest time; a guest timer fires up to one phase late |
| `mpi_runtime` | `pimid` | how an MPI program's ranks run: threads of one process (`pimid`) or MPICH processes (`mpich`) (Section 3) |
| `mpi_bind` | `core` | with `mpi_runtime: mpich`: each rank bound to one guest CPU (`core`), or left to the guest kernel's scheduler (`none`) (Section 3) |
| `untimed_turn_insns` | 0 (adaptive) | the untimed schedule's turn before the ROI, in guest instructions: 0 or `adaptive`, 1 000 while a program runs and 100 000 while the guest boots without a snapshot; N > 0, N throughout (Section 5) |
| `perturb_seed` | 0 | a repeatable change of the guest's initial state, for the mean and spread of a result (Section 5) |

Under `EPYC-Genoa`, `EPYC-Milan`, `EPYC-Turin`, `SapphireRapids` and `GraniteRapids` the stock kernel clears and
copies pages with its string-instruction routines; under a model without them (for example `max`) the run warns once.
For `SapphireRapids` and `GraniteRapids` the kernel command line gains `pti=off mds=off`, because the guest kernel
would otherwise treat the processor as affected by Meltdown and MDS, which the native parts are not.

### 2.5 Kernel event costs: calibration profiles and host presets

The guest kernel's instructions are simulated, but some kernel events also cost microcode, pipeline serialisation
and mitigation work that the instructions do not show. OS mode adds a fixed number of core cycles to each such
event (system call entry and exit, exceptions, interrupts, IRET, CR3 writes, INVLPG, XSAVE, context switches, the
wake-up of a halted CPU); the numbers are a profile, `params/os/profiles/<name>.yaml`:

| Profile | Used for | Fitted against |
|---|---|---|
| `genoa` | `cpu_model: EPYC-Genoa`, and any model without a profile of its own | an AMD EPYC 9684X, host preset `zen4-epyc-9684x` |
| `sapphirerapids` | `cpu_model: SapphireRapids` | an Intel Xeon w9-3575X (turbo off), host preset `sapphirerapids-w9-3575x` |
| `lean`, `mitigated` | `os_config.profile: lean` / `mitigated` | hardware costs only / a server with page-table isolation, IBRS and buffer clearing |

A host preset (`system.hosts[].preset`, `params/host/<name>.yaml`) gives the host the processor's clock and caches
and, in OS mode, its TLB geometry and the cost of user-mode IRET, XSAVE, XRSTOR and VERW instructions, for every key
the host does not set itself. To model the machine a profile was fitted on:

```yaml
      preset: sapphirerapids-w9-3575x
      os: linux
      os_config:
        cpu_model: SapphireRapids    # profile sapphirerapids, and pti=off mds=off on the command line
```

The run prints the profile it used (`[guest] kernel event costs: profile ...`) and the cycles of every class.
`os_config.event_cycles` replaces chosen classes' costs in the configuration and keeps the profile's others:

```yaml
      os_config:
        cpu_model: SapphireRapids
        event_cycles: {wake: 3130}   # the sapphirerapids profile, with its wake-up cost at 3130 cycles
```

`PIMID_SYS_<CLASS>_CYCLES` in the environment replaces one class's cost for one run, over the profile and
`event_cycles` (for example `PIMID_SYS_CONTEXT_SWITCH_CYCLES=0`). The run log names the classes each one set.

**How the profiles are fitted.** One static program, `guest/calib`, runs a suite of microbenchmarks natively and in
the guest; its markers are no-ops on a real processor. The native runs are on the anchor processor under its
distribution's kernel, so its mitigations are part of the costs (on the EPYC 9684X, the clearing of the CPU buffers on
every return to user space against the Transient Scheduler Attacks, which the guest kernel does not do). The simulated
runs are a host alone with 8 guest CPUs on the anchor's host preset, from a deterministic snapshot. The costs are
fitted by non-negative least squares on the rows dominated by kernel entries and exits (system calls, a signal,
`sched_yield` between two processes, page faults, `mprotect`), with weak priors for the CR3 write and the interrupt
from published hardware measurements, and checked by rerunning the suite with them. Each profile's header names the
processor, its kernel and mitigations, the host preset, the fitted rows and the fit's median and largest error. A pipe
between two processes on one CPU, a check row, stays 21 % (genoa) and 26 % (sapphirerapids) below the native time: the
native kernel also accounts each sleep and wake-up in the control groups the program runs in (pressure-stall
information, group scheduling, memory cgroups) and runs AppArmor's checks, which the guest kernel does not do
([guest/calib/README.md](../guest/calib/README.md#what-a-profile-does-not-close-the-pipe-row)). The wake of a halted
CPU (interrupt delivery and the exit from its idle state) is the wake class's, fitted on a pipe between two CPUs
against a native run with both CPUs' clocks held (the simulator has no frequency governor). To fit a profile for
another processor, see [guest/calib/README.md](../guest/calib/README.md).

## 3. Running a program

```bash
./build/pimid --method exec --config examples/host_only_linux.yaml \
    --workload guest/out/bin/stream_triad_omp --size 16384 --workload-type openmp
```

What happens:

1. **Snapshot.** The first run of a guest machine boots it untimed and saves it while `/init` waits for a run request
   (`[guest] making snapshot ...`); later runs of the same machine resume that snapshot. The boot is never timed.
2. **Timed run.** QEMU resumes the snapshot with the PIMID plugin. The program, its arguments and its environment
   reach the guest through a QEMU firmware configuration file; the program is copied in and started.
3. **The region of interest.** The program's ROI markers start and end the measured region (`[system] ROI begin: the
   guest is timed from here on`); a program without markers is measured whole. After the ROI the guest runs on to its
   power-off unsimulated.
4. **Output.** The program's output, the simulator's report and the statistics, as in SE mode. The run prints
   `[guest]` lines (the machine, its snapshot, the kernel and image, the command line, the program) and `[system]`
   lines (the guest clock, kernel events, TLB, memory requests by node).

**The run time.** The run time is the elapsed simulated time from ROI begin to ROI end on the global clock. A halted
guest CPU's clock and time-stamp counter keep running, as an invariant TSC does; a CPU woken by an interrupt resumes
at the time the interrupt was raised (plus the wake cost when the profile prices wake-ups, 2.5); time during which
every guest CPU is halted counts too. The `cycles` statistic of a core stays its busy (unhalted) count. A program
that exits inside its region (before its `roi_end`, on an error for example) has the region closed at its exit,
where the guest runner closes it.

**The state at the region's start.** `simulation.roi_start` (`--roi-start`) says what the caches, TLBs, branch
predictors, prefetchers, DRAM row buffers and controller queues hold when the region begins, with the same meaning in
both modes ([yaml_reference.md](yaml_reference.md#region-start-simulationroi_start)). `cold`, the default: as if
nothing had run before the region. `warm`: the untimed run's instruction fetches, data accesses and branches are fed
into the caches, TLBs and predictors, without timing; it starts at the snapshot, so the guest's own work before the
program (copying it in, starting it) counts as warm-up too, unless `simulation.warm_instructions: N` keeps only the
last N instructions.

**Your own program.** A program must be static, unless the root image holds its loader and libraries. An image built
with the OpenMP target toolchain holds the loader, the C and C++ runtime and the OpenMP libraries
([openmp_target.md](openmp_target.md)); a dynamic program whose loader the image does not hold is refused by name.
Mark the region of interest with PIMID's markers, the same as in SE mode. Their header, `zsim_hooks.h`, is C++:
compile with `g++`, as PIMID's kernels (`.c` files) are built; a C program may need casts where C++ is stricter, such
as on the `void *` a `malloc` returns.

```c
#include "zsim_hooks.h"            /* external/zsim/misc/hooks/ */
...
    zsim_roi_begin();
    kernel();                      /* the measured region */
    zsim_roi_end();
```

```bash
g++ -O2 -static -fopenmp -I external/zsim/misc/hooks -o myprog myprog.c
./build/pimid --method exec --config my_linux.yaml --workload ./myprog ARG1 ARG2 --workload-type openmp
```

The program's environment is the OpenMP runtime's variables, PIMID's guest variables and `workload.env`, as in SE
mode. `zsim_sys_mark(id)` prints the guest's memory requests by node so far, tagged with `id`, and since 1.14.26 the
DRAM requests the host and the processing elements have sent (`dram_host_reads`, `dram_host_writes`, `dram_pe_reads`,
`dram_pe_writes`): the difference of two marks is the traffic of the window between them.

**Message passing (MPI).** An MPI program on the host (`--workload-type mpi --mpi-ranks N`) runs its N ranks in one of
two ways, chosen by the host's `os_config.mpi_runtime`:

| `mpi_runtime` | The ranks | The program | Their messages |
|---|---|---|---|
| `pimid` (the default) | threads of one process, made by PIMID's MPI library, as in SE mode | built with PIMID's MPI library: the image's `<kernel>_mpi` | copied through the process's memory; PIMID's MPI model does not price them in OS mode |
| `mpich` | N processes, started by MPICH's `mpiexec` in the guest | built with MPICH's compiler wrapper: the image's `<kernel>_mpich`, or your own | MPICH's shared-memory channel between the processes, timed as the guest's own execution |

```yaml
      os: linux
      os_config:
        mpi_runtime: mpich           # the ranks are processes of the guest's MPICH
```

```bash
./build/pimid --method exec --config my_linux.yaml \
    --workload guest/out/bin/histogram_mpich --size 65536 --workload-type mpi --mpi-ranks 4
```

- **MPICH in the guest.** The image holds MPICH 4.3.2, built from its release tarball by
  `guest/mpich/build_mpich.sh`: the ch3 device with its nemesis channel, whose ranks on one machine exchange messages
  through shared memory (`/dev/shm`), and the Hydra process manager. The guest runs
  `mpiexec -n N -launcher fork -bind-to core <program> <arguments>`: mpiexec forks its proxy, the proxy forks the
  ranks, each bound to one guest CPU, and the two talk over the loopback interface (the guest has no network card; its name, `pimid`, resolves to the loopback
  address). The ranks are ordinary processes: the guest
  kernel schedules them on the guest CPUs, and their start-up, polling and messages are timed like any code of the
  guest. The run log says so once (`[system] message passing:`).
- **Your own program.** Build it with MPICH's compiler wrappers, `external/mpich/bin/mpicc` or `mpicxx` (in the Docker
  image `/opt/pimid/external/mpich/bin/`). They link `libmpi.so.12` without a run path; the image holds it in
  `/usr/lib/x86_64-linux-gnu`, with the loader and the C runtime. A program that includes `zsim_hooks.h` is C++, so
  use `mpicxx`. The guest has no compiler, and its image holds no compiler wrappers. The same source
  builds for either runtime; `guest/image/build_initramfs.sh` builds each `_mpi.c` kernel both ways.

  ```bash
  external/mpich/bin/mpicxx -O2 -I external/zsim/misc/hooks -o myprog myprog.c
  ```
- **The region of interest.** Each rank may call `zsim_roi_begin` and `zsim_roi_end`, and the run has one region: it
  begins at the first rank's `roi_begin` and ends at the `roi_end` that closes the last open region. The markers in
  between are counted, not acted on (`[system] MPI ranks:` lines), so a later rank's `roi_begin` does not restart
  the region and an earlier rank's `roi_end` does not end it; a marker after the end is ignored. When every rank
  marks, put a barrier before `roi_end`, so that no rank ends its region before the last one has begun. PIMID's kernels
  in the guest image (`<kernel>_mpich`, and `<kernel>_mpi` with thread ranks) mark the region on every rank
  (`PIMID_MPI_ROI_BEGIN` / `PIMID_MPI_ROI_END`): at the begin right after a barrier, at the end after another, so the
  region runs from the barrier's release to the last rank's arrival at its end, the region PIMID's MPI ROI rule gives
  in SE mode and on the PEs. The run time is the
  elapsed time on the global clock, as for any OS-mode run.
- **Checked before the run.** With `mpich`, a program that is not linked with MPICH's library is refused (an `_mpi`
  program, whose ranks are threads, would run the whole job in each process). With `pimid`, a program linked with
  MPICH's library is refused (its ranks need mpiexec).
- **Give the guest at least one CPU more than the ranks** (the host's `num_cores`: the ranks + 1 or more). mpiexec
  and its proxy stay in the guest while the ranks run and need a CPU now and then: they pass on the ranks' output
  and answer their start-up. With as many ranks as CPUs, or more, the guest kernel can take a CPU from a rank inside
  the region, and the other ranks keep polling for it until the kernel gives it back. The run log warns
  (`WARNING: N MPI processes on M guest CPUs`) when the ranks are as many as the guest CPUs or more.
- **The ranks are bound, one per guest CPU** (`os_config.mpi_bind: core`, the default; Hydra's `-bind-to core`).
  Unbound ranks can end up two on one CPU while another CPU idles: Linux does not move a task that ran in the last
  0.5 ms, and its next balancing pass can be milliseconds away, while every rank keeps polling. Natively, 16 unbound
  MPICH ranks of the histogram took a median 15 ms on 16, 17 or 32 cores, against 0.17 ms bound one per core. In the
  guest, the same kernel with 16 ranks on 16 CPUs took 0.32 to 13.99 million cycles over four initial states
  (`perturb_seed` 0 to 3) unbound and built without the warm-up below, and 0.29 to 0.34 million bound and warmed
  (0.31 to 0.36 million warmed but unbound). With the warm-up, the 4-rank histogram on 4 CPUs took 0.17 to 0.22
  million bound and 0.18 to 0.25 million unbound (`perturb_seed` 1 to 3): binding narrows the spread over the
  initial states.
  `mpi_bind: none` leaves the ranks to the guest kernel's scheduler.
- **The request pool is grown before the region.** MPICH preallocates 8 requests; the first time a rank has more
  alive at once it allocates 4 096 more and touches them all (4.5 MB, about 1 100 page faults: about 2 ms, natively
  and in the guest), and the other ranks poll until it is done. PIMID's `_mpich` kernels therefore keep 16 receives
  and 16 sends to themselves outstanding just before their region, then meet at a barrier (`-DPIMID_MPI_WARMUP`, the
  MPICH builds only). A program whose region keeps more than 8 requests alive at once should do the same.
- **The two runtimes compared.** PIMID's kernels give the same results under both. Their run times differ because
  the ranks wait differently. MPICH's ranks poll its shared-memory queues in user space: a rank in `MPI_Barrier` or
  `MPI_Reduce` keeps its CPU, and the ranks leave a barrier together. The thread ranks of PIMID's library wait in the
  guest kernel (futex): their CPUs halt and are woken by interrupts, one after another. Both measure the same region,
  from the barrier's release to the last rank's arrival at its end. Measured on a host alone with 4 guest CPUs (ROI
  cycles, MPICH bound and warmed against threads, the default untimed turn, over four initial states,
  `perturb_seed` 0 to 3): histogram 172 to 219 thousand against 689 to 713 thousand, BFS 397 to 447 thousand against
  1.25 to 1.35 million and 2-D stencil 197 to 216 thousand against 517 to 657 thousand, where the threads' sleeps
  and wakes in the barriers, the reduction and the exchanges cost 2.8 to 3.4 times MPICH's polling (by the means);
  STREAM triad 109 to 141 thousand against 124 to 142 thousand and GEMV 108 to 178 thousand against 140 to 145
  thousand, where the region holds mostly computation and the two runtimes lie within or near each other's spread.
  An MPICH run also takes longer to simulate: mpiexec, its proxy and the N processes
  start before the ROI, one CPU at a time (about 110 million guest instructions at 4 ranks and several hundred million
  at 16, against 18 and 23 million with threads).
- **MPI ranks on the PEs** run PIMID's MPI library, never MPICH: a PE runs user code with no operating system under it
  and makes no system calls (Section 4.3), and MPICH's start-up and transport need them (processes, sockets to its
  proxy, shared files mapped into each rank). PIMID's library implements the calls PIMID's kernels use: `MPI_Init`,
  `MPI_Finalize`, `MPI_Comm_rank`, `MPI_Comm_size`, `MPI_Send`, `MPI_Recv`, `MPI_Isend`, `MPI_Irecv`, `MPI_Wait`,
  `MPI_Waitall`, `MPI_Sendrecv`, `MPI_Barrier`, `MPI_Bcast`, `MPI_Reduce`, `MPI_Allreduce`, `MPI_Gather`,
  `MPI_Gatherv`, `MPI_Allgather`, `MPI_Allgatherv`, `MPI_Scatter`, `MPI_Alltoall`, `MPI_Type_size`, `MPI_Wtime` and
  `MPI_Abort`.

**Without the simulator.** The runner boots the guest and runs a program untimed, for checking a program's output
quickly:

```bash
guest/run/pimid-guest run --cpus 4 --program guest/out/bin/stream_triad_omp -- --size 16384
guest/run/pimid-guest key --cpus 4        # the machine's snapshot key, without running anything
```

## 4. Offloading to the PEs

With a device and OS mode, a process opens `/dev/pimid0`, gets a context with some of the PEs, and launches functions
of its own on them. The PEs run the process's code in its own address space: they translate through its page table,
so they dereference the process's pointers. Four programming layers sit on the driver: libpimid (4.1), PIMID's
annotations for OpenMP (4.2), OpenMP `target` regions (4.4) and serial and MPI kernels continued on PEs (4.5).

### 4.1 libpimid

`guest/out/include/libpimid.h` and `guest/out/lib/libpimid.a` (the sources are `guest/libpimid/`):

| Call | What it does |
|---|---|
| `pimid_open(n)` / `pimid_open_at(first, n)` | a context with `n` PEs (0: every free PE), or with the `n` PEs from PE `first`; NULL and `errno` without the device |
| `pimid_query(d, &info)` | the PE count, the context's PEs, the placement, the memory nodes without CPUs |
| `pimid_alloc(d, bytes)` / `pimid_dealloc(d, p)` | memory on the device's memory node |
| `pimid_alloc_pe(d, bytes, pe)` / `pimid_alloc_spread(d, bytes)` | PE-local memory: in the placement units of one PE of the context, or one slot per PE, each in its PE's units; pinned when it is made |
| `pimid_map_local(bytes, slot_bytes, first_pe)` | PE-local memory without a context, each page placed at its first touch |
| `pimid_pin(d, p, bytes, writable)` | a range every later launch pins |
| `pimid_launch(d, fn, arg, n)` | `fn(arg)` on `n` PEs of the context; a second launch while one runs is refused (`-EBUSY`) |
| `pimid_wait(d, &st)` / `pimid_wait_poll(d, &st)` | until every PE has returned, on the completion interrupt or by polling |
| `pimid_abort(d)` | ends the launch in progress where its PEs are |
| `pimid_continue(d, flags)` / `pimid_return()` | the calling thread continues on a PE and comes back (4.5) |
| `pimid_close(d)` | ends the context |
| on a PE: `pimid_pe_index()`, `pimid_pe_count()`, `pimid_pe_barrier()` | the PE's index in the launch, the launch's PE count, a barrier of the launch's PEs |

A STREAM triad on every PE of the context:

```c
/* A STREAM triad on the PE device through libpimid: a[i] = b[i] + 3 c[i] on every PE of the context.
   C that also compiles as C++ (zsim_hooks.h, the ROI markers, is C++): build it with g++. */
#include <stdio.h>
#include <stdlib.h>
#include "libpimid.h"
#include "zsim_hooks.h"

struct triad { float *a, *b, *c; long n; };

static void pe_triad(void *p)                    /* runs on each PE, in this process's address space */
{
    struct triad *t = (struct triad *)p;
    long lo = t->n * pimid_pe_index() / pimid_pe_count();
    long hi = t->n * (pimid_pe_index() + 1) / pimid_pe_count();
    for (long i = lo; i < hi; i++)
        t->a[i] = t->b[i] + 3.0f * t->c[i];
}

int main(int argc, char **argv)
{
    long n = argc > 1 ? atol(argv[1]) : 4096;
    pimid_t *d = pimid_open(0);                  /* a context with every free PE */
    if (!d) { perror("pimid_open"); return 1; }
    struct pimid_info info;
    pimid_query(d, &info);
    struct triad *t = (struct triad *)pimid_alloc(d, sizeof *t);  /* device memory (node 1), declared to each launch */
    t->n = n;
    t->a = (float *)pimid_alloc(d, n * sizeof(float));
    t->b = (float *)pimid_alloc(d, n * sizeof(float));
    t->c = (float *)pimid_alloc(d, n * sizeof(float));
    for (long i = 0; i < n; i++) { t->b[i] = 1.0f; t->c[i] = 2.0f; }

    struct pimid_status st;
    zsim_roi_begin();
    int rc = pimid_launch(d, pe_triad, t, info.ctx_pes);
    if (rc == 0) rc = pimid_wait(d, &st);
    zsim_roi_end();
    if (rc) { char buf[256]; fprintf(stderr, "launch: %s\n", pimid_status_text(&st, buf, sizeof buf)); return 1; }

    double sum = 0;
    for (long i = 0; i < n; i++) sum += t->a[i];
    printf("%u PEs, %llu pages pinned\nBENCH_CHECKSUM: %f\n", info.ctx_pes, (unsigned long long)st.pinned_pages, sum);
    pimid_close(d);
    return 0;
}
```

```bash
g++ -O2 -static -I guest/out/include -I external/zsim/misc/hooks -o pe_triad pe_triad.c guest/out/lib/libpimid.a
./build/pimid --method exec --config my_device_linux.yaml --workload ./pe_triad 4096 --no-power
```

Here `my_device_linux.yaml` is `examples/cosim/host_device_basic.yaml` with `os: linux` on its host (one host core,
8 PEs). The run's `[pe]` lines give the device's PEs and the cores they run on, and for each launch its context, its
PEs, the guest CPU that launched it, how each PE ended (at its exit, or by a fault) and the start latency charged.

### 4.2 PIMID's annotations: OpenMP regions on the PEs

A program written for co-simulation runs unchanged: build it with `-DPIMID_FULL_SYSTEM`, `libpimid.a` and the OpenMP
wraps, and the OpenMP parallel constructs of its PIM region (`zsim_roi_begin` / `zsim_roi_end`, or
`PIMID_BEGIN_PIM_REGION` / `PIMID_END_PIM_REGION`) run on the PEs, one OpenMP thread per PE; `omp_get_thread_num()`
and `omp_get_num_threads()` are the PE's index and count there, and an OpenMP barrier is a barrier of the PEs.
Loops of every schedule, `sections`, `single`, `master`, `critical` and the atomic updates and reductions run among
the PEs; a construct they do not run (tasks, `ordered`, `copyprivate`, cancellation, a nested parallel region) stops
the program with a message naming it. A PE's `malloc` takes memory from the context's PE heap (`PIMID_PE_HEAP_KB`,
1 MiB by default), made when the region opens. Outside the region, and in a guest without the device, OpenMP is
libgomp as usual.

```bash
g++ -std=c++11 -O2 -I external/zsim/misc/hooks -DPIMID_FULL_SYSTEM -fopenmp \
    -o triad_omp_pe benchmarks/pim_kernels/stream_triad/stream_triad_omp.c guest/out/lib/libpimid.a \
    @guest/out/lib/libpimid.wrap -static -Wl,-z,now -lpthread
./build/pimid --method exec --config my_device_linux.yaml \
    --workload ./triad_omp_pe --size 4096 --workload-type openmp --no-power
```

The image holds these builds of PIMID's OpenMP kernels as `guest/out/bin/<kernel>_omp_pe` (`/pimid/bin/` in the
guest); the command above gives the same file as the image's `stream_triad_omp_pe`.

### 4.3 What a PE may do

- A PE runs user code of the launching process with no operating system under it: a system call or an interrupt
  instruction ends the launch with an error, and `pimid_wait` reports the fault, its address and the instruction
  (`pimid_status_text`). A launch's PEs reach only the memory its descriptor declares.
- Page faults (`system.devices[].faults`): with `pin` (the default) a page fault ends the launch the same way; with
  `replay` the PE stalls on the access, the device reports the fault to the driver, the driver resolves it in the
  process's address space (with `fault_config.migrate: on_fault`, on the device's memory node) and the PE runs the
  access again while the other PEs keep running. A fault no mapping allows ends the launch in both modes, and the
  other PEs stop at the same point on every host.
- A launch declares the memory its PEs may reach: libpimid's PE stacks, the `pimid_alloc` memory, the `pimid_pin`
  ranges and the process's private mappings as they are at the launch (code, data, heap, stacks); the device keeps
  the PEs inside it. The driver pins the declared pages present at the launch and keeps them pinned for later
  launches (a pin cache, as GPU and RDMA drivers keep), until the process changes those mappings or closes the
  context. PE-local memory and the PE heap are pinned when they are made, before the region, so a region's first
  launch finds them in the cache ([guest/README.md](../guest/README.md#the-pe-device)).
- Each process opens its own context; the driver gives each context a fixed share of the PEs, and a process sees only
  its own PEs. Several processes can launch at once (`pimid-pe-test procs 2` in the image shows it).
- A launch ends with an interrupt to the waiting process; `pimid_wait_poll` polls the device instead. An OpenMP
  program's parallel regions can also start and end without the driver (4.6).
- A PE runs on the device's clock. The costs charged on it (the launch latency, its kernel event and TLB costs) take the
  same time in its own cycles as they would in the host's, and its time-stamp counter (`rdtsc`, `clock_gettime`,
  `omp_get_wtime`) reads the one counter the whole machine shares.

### 4.4 OpenMP `target` regions

A program's standard OpenMP `target` regions run on the PEs when it is built with the OpenMP target toolchain
(`clang -fopenmp -fopenmp-targets=x86_64-pc-linux-gnu`): the guest's OpenMP offload runtime has a plugin for the PE
device, and a PE runtime linked into the program runs teams, parallel regions, worksharing, barriers and reductions on
the PEs, one thread per PE. Mapped data is shared with the host by default; `PIMID_TARGET_MAP=device` places it on
the device's memory node and copies it. An image built with the toolchain holds target versions of STREAM triad, GEMV
and histogram (`/pimid/bin/<kernel>_target`) and a check program. [openmp_target.md](openmp_target.md) has the details.

### 4.5 Serial and MPI kernels on the PEs

A program built with `-DPIMID_FULL_SYSTEM` and `libpimid.a` that is not an OpenMP program runs its region of interest
on a PE by continuing its thread there: at the region's begin the thread hands its registers and its vector state to
a PE (`pimid_continue`), which runs on from that point on the thread's own stack; at the region's end the PE hands them
back (`pimid_return`) and the thread runs on, on the host. A serial kernel (`/pimid/bin/<kernel>_pe`) continues on
one PE. In an MPI kernel of PIMID's MPI library (`/pimid/bin/<kernel>_mpi_pe`, `PIMID_MPI_ROI_BEGIN` /
`PIMID_MPI_ROI_END`) every rank continues on the PE of its number and the ranks meet on their PEs; a waiting rank
polls a flag in its own PE's memory. The library is priced as in SE mode: a message is the one-copy transport's
([cosim.md](cosim.md#mpi-semantics)), its header line, its copy and, for a pulled message, its FIN line, made by the
PE's message engine (its lines priced at their guest-physical addresses; a page not present yet is brought in by the
PE and the engine's command issued again) or by the PE's copy loop; the endpoints are PE-local memory, each rank's
in its PE's units, touched before the region. The library's own work is not priced: its waits (its comm windows) and
its bookkeeping (the PIM runtime's windows). An `MPI_Barrier` costs a barrier among the ranks' PEs over the network,
and a receive from `MPI_ANY_SOURCE` is decided by the stamps, as in SE mode. A rank's accesses to the program's own data (its loaded segments and
the argument area) are placed in its PE's own memory (`workload.mpi_image_data: per_rank`), and so are its accesses to
its other data on the host's memory node (allocated on the host before the region), as SE mode's first touch places
a rank's pages with its PE. The `[pe] MPI library`
line of the run log counts what these rules took out. A kernel's scratchpad follows its thread onto the PE. On a PE the allocation functions take memory from the context's PE heap (`PIMID_PE_HEAP_KB`, 1 MiB by
default); a continuation pins the thread's stacks and the whole of every private mapping up to `PIMID_PE_PIN_MB`
(256 MiB). The kernels' device data is PE-local memory: each PE's slot lies in that PE's own placement units of the
device's memory node (`pimid_alloc_pe`, `pimid_alloc_spread`). With `PIMID_PE_WAIT=poll` the waiting threads poll
the device instead of sleeping; a polling thread keeps its guest CPU, so an MPI program then needs a guest CPU for
each rank (with more ranks than guest CPUs the run is refused, rc 2: it would hang). When the region begins on the PE, the PE first writes the host's dirty cache lines
back (the coherence flush), as SE mode does at the region's start, and then runs the region.

### 4.6 Launch models

How an OpenMP program's parallel regions reach the PEs is the device's `launch` key (`system.devices[].launch`,
[yaml_reference.md](yaml_reference.md#devices)). The program is the same in all three; libpimid reads the model from
the driver.

```yaml
  devices:
    - name: device
      num_pes: 8
      launch: user_ring              # driver (the default), user_ring or resident
      launch_config:
        completion: poll             # user_ring only: poll (the default) or interrupt
```

| `launch` | A parallel region starts | It ends | On the host, per region |
|---|---|---|---|
| `driver` (the default) | with a system call: the driver declares and pins the PEs' memory (its pin cache keeps the pins), writes the launch descriptor and rings the device's doorbell | the last PE's end raises an interrupt, which wakes the waiting thread | two system calls (the launch and the wait), the interrupt and the wake |
| `user_ring` | the program writes a command into its context's ring and stores to the doorbell page mapped into it; the device reads the command and starts the PEs | the device writes a completion record into the ring, which the program polls (`completion: poll`), or raises an interrupt the program sleeps on (`interrupt`) | a few stores and the polling loop, no system call (`interrupt`: the wait's system call and the wake) |
| `resident` | the first region launches every PE of the context once, through the driver; each later region starts when the program writes the region's work descriptor and a generation word, which the waiting PEs poll | the last PE to arrive at the region's closing barrier marks the region done; the program polls that mark | the descriptor's stores and the polling loop |

- **What is timed.** Every step is code the guest runs and is timed as such: the driver's calls, libpimid's stores to
  the ring or the descriptor, the doorbell store, and the polling loops on the host and on the PEs. The doorbell's
  crossing to the device, the device's read of the command or descriptor and the completion's crossing back are the
  launch latency on each PE's start, the same in all three models.
- **Set up once.** A `user_ring` context gets its ring and its doorbell page when it is created. A ring launch's PEs
  may reach the memory the region declared when it opened, with the same pins the region's first launch makes in
  `driver` (before the region). `resident`'s one launch declares and pins as a `driver` launch does. When the program
  changes libpimid's memory after that (`pimid_alloc`, `pimid_pin`, PE-local memory), the next launch declares it
  again: through the driver once with `user_ring`, by a new team with `resident`. Memory the program maps by other
  means after the region opened is outside both.
- **The coherence flush.** Before a launch's PEs start, the host's dirty cache lines are written back, in every model:
  at each region with `driver` and `user_ring`, at the first region with `resident` (as SE mode flushes once, at the
  region's start).
- **The PEs between regions.** `resident`'s PEs poll between regions, so their busy cycles include that polling. They
  stop when the program's ROI ends (outside the measured region) or when it closes the device.
- **Several processes.** Every context has its own ring, doorbell page, descriptor and PEs, so several processes or
  threads with their own contexts launch independently, as with `driver`.
- **Serial and MPI kernels** continued on the PEs (4.5) launch through the driver in every model: they make one launch
  per region.
- **Page faults.** `user_ring` runs with `faults: pin` only (a `replay` device is refused): the driver resolves a
  PE's fault for a launch it made. `resident` takes either.

Which to use:

| Model | When |
|---|---|
| `driver` | The default. A device every offload of which goes through the operating system's driver, as an accelerator without user-mode submission. |
| `user_ring` | A device with user-mode submission, as GPUs have: the program launches without a system call, and the host keeps its CPU while it polls. Set against `driver`, it shows the operating system's share of each launch. With `completion: interrupt` the host's CPU halts while the PEs run, at the cost of the wait's system call and the wake. |
| `resident` | PE threads that stay on the device for the whole region, SE mode's assumption for OpenMP (a broadcast and a barrier per region), with a real mechanism. Use it to compare OS mode with SE mode, and for programs with many short parallel regions. |

## 5. Repeatable runs and snapshots

**Every run of one snapshot with one configuration and one program repeats bit for bit**, for any number of guest
CPUs, whatever the host and its load: `zsim.out` and every ROI-scoped line of the run log are the same. Nothing the
guest sees comes from the host:

- the guest CPUs run in PIMID's fixed order: one at a time before the ROI, in turns of instructions; in the
  simulator's own order inside it; a CPU woken by an interrupt rejoins at its place in that order. The turn is
  `os_config.untimed_turn_insns`: by default (0, or `adaptive`) 1 000 instructions whenever a program runs, and
  100 000 only while Linux boots under the simulator without a snapshot; a number N > 0 gives turns of N instructions
  throughout. Short turns matter for a region whose threads or ranks a barrier releases just before the ROI begin
  marker: with long turns the ones that get turns first run part of the region untimed, before measurement starts,
  by an amount that moves with the guest's initial state; with 1 000-instruction turns they advance nearly together
  and the region is measured whole ([yaml_reference.md](yaml_reference.md#guest-operating-system-os-os_config), the
  key's row);
- PIMID drives the guest clock from the moment the snapshot resumes, and a CPU's time-stamp counter reads its own
  simulated time; guest timers fire at the simulator's phase boundaries (`os_config.phase_ns`);
- QEMU runs with a fixed seed for RDRAND and RDSEED (`-seed 0`), a fixed start date that follows the guest clock,
  no network card and no disk.

**The snapshot.** A snapshot is made once per guest machine (QEMU and its firmware, kernel, image, command line,
CPUs, memory nodes, CPU model and the other settings that decide a run) and kept in `PIMID_GUEST_CACHE` (default
`~/.cache/pimid/guest`) under the machine's key (`guest/run/pimid-guest key ...` prints it). `os_config.snapshot`
names a file instead, or `none` boots under the simulator (the boot is then timed). A snapshot made for another
machine is refused, naming what differs. Every run prints the md5 of the file it resumed
(`[guest] snapshot md5 ...`): that file is the unit of reproducibility. The program's file name is part of what the
guest sees (the program runs as `/pimid-guest/<file name>`), so the same binary under another name can give slightly
different cycles.

**Deterministic snapshots (the default).** The boot runs under the same fixed schedule and instruction-count clock as
a run before its ROI, and the machine is saved at a fixed point of `/init`: the snapshot is the same file, bit for bit,
wherever and however often it is made, and so are the runs from it. Runs from deterministic snapshots were identical on
AMD EPYC 9684X, 9654 and 9554, Intel Xeon Platinum 8592+, Xeon Platinum 8470, Xeon Silver 4410T and Xeon w9-3575X
hosts. **Host-timed snapshots** (`os_config.snapshot_deterministic: false`) boot on QEMU's own clock and speed, so two
snapshots of one machine are different files (each repeats exactly). Their boot is faster: about 3 s for 4 guest CPUs
on an EPYC 9554 host, against about 16 s for a deterministic one. The setting is part of the snapshot key, so the two
kinds of one machine are kept as two files.

**The guest's initial state.** A run repeats bit for bit, but another initial state of the guest (another image, another
snapshot) can move a multi-CPU OS-mode result, as a machine's run time varies from run to run. `os_config.perturb_seed:
k` pads the guest image by k times 4 KiB: a small, repeatable change of that state, with its own snapshot, the same on every
host. `scripts/perturb_seeds.py --seeds N -- ./build/pimid ...` runs one configuration over N seeds (5 by default) and
prints each seed's run time and energy, their mean, coefficient of variation, minimum and maximum. Seed 0 is the image
as built. Multi-CPU results move with the guest's schedule, and results on the PEs with where the guest places their
pages (over 5 seeds an OpenMP `target` STREAM triad on 64 PEs ran up to 31 % longer than its fastest seed). For
multi-CPU and PE results in a paper, report the mean and the spread over 5 or more seeds rather than one seed's value;
gates, regressions and the reproduction set stay on seed 0. This follows common full-system simulation practice: runs
are deterministic by default, and perturbed runs are averaged.

**Which lines repeat.** The lines marked `(ROI)` and the statistics cover the region of interest. The lines marked
`(whole run)` also count the unsimulated runs before and after it; they repeat too, except the count of work queued
by another QEMU thread, which follows host timing. Lines with host times never repeat.

**The release check.** In the image, `pimid_smoke --repro` runs three OS-mode cells after the SE-mode ones: a host
alone, a host with the device's memory as node 1, and a launch on the PEs, each from its own deterministic snapshot
(logs in `OUT/os/`).

## 6. Limits

- One host, and at most one device, as in SE mode. Linux 6.8.12 only; the driver targets it.
- The guest program must be static, or the image must hold its loader and libraries (`build_rootfs.sh`).
- No network and no disk in the guest; files reach it only as the program and the root image.
- The guest CPU has no PCID (QEMU's TCG does not offer it), so every switch of address space flushes the simulated
  TLB's non-global entries: about 6 % of a pipe round trip between two processes on one CPU.
- A guest timer fires up to one phase after its deadline (5 us with the defaults; `os_config.phase_ns`).
- The wake of a halted CPU costs one fixed number of cycles (the profile's wake class), whatever its idle state; a
  processor's frequency changes (its governor) are not modelled.
- The Zen 4 host preset keeps the out-of-order core record's core (Golden Cove class).
- PEs: no system calls or interrupts on a PE; a page fault ends the launch, or with `faults: replay` stalls the PE
  until the driver resolves it; at most 2 048 guest CPUs and PEs together, and 1 024 contexts.
- Launch models (4.6): `user_ring` and `resident` are for OpenMP programs' parallel regions; a `user_ring` launch's PEs
  reach the memory declared when the region opened (and again after a libpimid allocation), and `user_ring` needs
  `faults: pin`. A polled completion is seen when the polling thread next reads it in the simulator's fixed order,
  as any flag one simulated thread writes and another polls.
- MPI on the host: with `mpi_runtime: pimid` the ranks are threads of one process and a message is the guest's own
  two copies through host memory (the one-copy transport's host path), timed as the guest's code; with `mpich` they
  are processes of one guest machine, exchanging messages through shared memory only.
- Speed: an OS-mode run costs a fixed host time on top of the region of interest: about 8 s for a small static
  kernel (the snapshot's restore, the program's copy into the guest and its start, all untimed), and the snapshot's
  boot once per guest machine (10-17 s, deterministic). The region itself takes about the same host time in both
  modes ([mode_comparison.md](mode_comparison.md#speed)). An MPICH program starts more processes before its region
  (Section 3).

## 7. SE mode or OS mode?

| Question | Mode |
|---|---|
| The program's own work on the host and the device: the papers' co-simulation studies, sweeps over memory technologies, placements, PE types | **SE mode**: faster, and every earlier configuration runs as before |
| A device run (no host) | **SE mode** (OS mode needs a host) |
| What the operating system adds: system calls, page faults, TLB shootdowns, context switches, scheduling, interrupts, kernel page clears and copies | **OS mode** |
| Where the OS places memory: first touch, `mbind`, NUMA policies, a device's memory as a CPU-less node, a link's load/store latency | **OS mode** |
| The PEs as an OS-visible accelerator: a driver, launches, pinning, several processes sharing the device | **OS mode** |
| A host alone, as a Linux machine (no device) | **OS mode** (SE mode refuses a host alone) |
| PIMID's own MPI between PEs, or message-passing kernels priced by PIMID's MPI model | both: SE mode, or OS mode with the ranks continued on their PEs (4.5) |
| An MPI program as it runs on a Linux machine: its ranks processes of a stock MPI library (MPICH), with their start-up, shared-memory transport and the kernel's scheduling | **OS mode**, `os_config.mpi_runtime: mpich` |
| Results that must be bit for bit the same on any host | both: SE mode always; OS mode from a deterministic snapshot |

The two modes share the simulator's models (cores, caches, memories, networks, power), so a configuration moves from
one to the other by its host's `os` key alone; OS mode then adds the guest kernel, its memory placement and the
driver's launches to what is measured.

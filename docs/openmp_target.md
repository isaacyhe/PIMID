# OpenMP target offload in OS mode

In OS mode (`os: linux` on a host, with PEs in `system.devices[]`), a program's
standard OpenMP `target` regions run on the device's PEs. The guest's OpenMP
offload runtime (LLVM's libomptarget) has a plugin for the PE device,
`pimid`, which launches each target region on the PEs through the device's
Linux driver (`/dev/pimid0`, see [guest/README.md](../guest/README.md#the-pe-device)).

```c
#pragma omp target teams distribute parallel for map(to: b[0:n], c[0:n]) map(from: a[0:n])
for (int i = 0; i < n; i++)
    a[i] = b[i] + scalar * c[i];
```

Target programs run in OS mode. In SE mode (`os: none`) the device is reached
through PIMID's annotations (`PIMID_BEGIN_PIM_REGION`, OpenMP parallel
regions), not through OpenMP `target`.

## How a target region runs on the PEs

- **The target image is x86-64 code.** The PEs run x86-64 code in the calling
  process's address space, through its page table. A program is compiled for
  the offload target `x86_64-pc-linux-gnu` (the host's instruction set), and
  the plugin loads its target image into the process with `dlopen`, as LLVM's
  host plugin does.
- **Launch.** For each target region, libomptarget maps the data, then the
  plugin starts every PE of its device context (libpimid's `pimid_launch`) at
  the PE runtime's entry with a launch record: the outlined region, its
  arguments and the `num_teams` and `thread_limit` clauses. It waits for the
  device's completion interrupt.
- **Teams and threads on PEs** (the PE runtime, `guest/omptarget/pe/`, linked
  into every target image):
  - PE 0 runs the target region; the other PEs wait for its work.
  - A `teams` construct splits the PEs into groups of `thread_limit` PEs. The
    first PE of a group runs the teams region; the group's other PEs run the
    `parallel` regions it starts, one thread per PE.
  - Without `num_teams` or `thread_limit`, each PE is a team of one thread.
    With `num_teams(T)` alone, a team gets PEs / T PEs. More teams than groups
    run in turn on the groups.
  - A `parallel` region outside `teams` runs on all the launch's PEs. Nested
    parallel regions run with one thread.
  - Loops take the static schedules of libomp (the same iterations per thread
    as on the host). A `dynamic`, `guided` or `runtime` schedule gives each
    thread the share a static schedule would.
  - Barriers, reductions, `critical`, `single`, `master` and atomic updates
    run on the PEs with atomic instructions in the process's memory.
- **Mapped data** (`PIMID_TARGET_MAP`):
  - `shared` (default): mapped data stays where it is. A map clause neither
    allocates nor copies (libomptarget's zero-copy mapping); the PEs read and
    write the host's memory. A `firstprivate` aggregate still gets its own
    copy.
  - `device`: a map clause allocates on the device's memory node (the first
    memory node without CPUs; ordinary memory when the guest has none) and
    copies to it and back, as for a device with its own memory.
  - Device memory from `omp_target_alloc` is on the device's memory node in
    both cases.
- **Pages.** A launch pins the PE stacks, the target image's segments, the
  device allocations and the mapped sections of the region; pages of a mapped
  section that are not present yet are faulted in by the driver first. Other
  memory the region reaches must be present: with the device's default
  `faults: pin` a PE that touches a missing page ends the launch with a page
  fault; with `system.devices[].faults: replay` the driver brings the page in
  and the PE runs the access again ([os_mode.md](os_mode.md), 4.3). The pins
  stay cached for the next launch, as for every launch.
- **Timing.** The PEs' execution is timed on the device's PE cores, like every
  launch (the `[pe]` report lines); libomptarget, the plugin and the driver run
  on the host's cores.
- **Without the device** (no PEs in the configuration, or
  `PIMID_COSIM_NO_OFFLOAD=1`), the plugin finds no `/dev/pimid0` and the target
  regions run on the host (OpenMP's host fallback). `OMP_TARGET_OFFLOAD=MANDATORY`
  makes that an error instead.

**What the PEs do not run.** A PE runs without an operating system: no system
calls or interrupts, page faults only as the device's fault mode allows
(above), and no thread-local storage (it shares the
calling thread's FS base). Explicit tasks, `ordered`, doacross loops,
`copyprivate`, OpenMP allocators, `threadprivate` variables, OpenMP locks and
`omp_get_wtime` end the launch with an error that names them. A library call
that makes a system call (`printf`, `malloc`) ends the launch with an
invalid-opcode fault, which the plugin reports with the PE, the instruction
and the function.

**Limits.** 64 KiB of stack per PE; at most 256 arguments per target region and
64 per teams or parallel region.

**Tracing.** `PIMID_TARGET_TRACE=1` writes one line per device start, image
load, allocation, copy and launch (with its mapped sections and how it ended)
to the guest console (`console.log` in the run's `guest/` directory), which a
run keeps even when the program does not end.

## The toolchain

```
guest/omptarget/build_llvm.sh --jobs 32     # into external/llvm
```

It builds clang and lld 20.1.8, libomp and libomptarget (with the `pimid`
plugin and no other) from the LLVM release tarball (downloaded and SHA-256
checked, or `--src FILE`), without root. It needs cmake, ninja, gcc and g++,
python3, patch and curl (or `--src`). On 96 cores it takes about 4 minutes;
the install takes about 1 GB.

The source carries one patch, `guest/omptarget/patches/0001-*.patch`, applied
after the tarball is unpacked. Stock clang names each target region
`__omp_offloading_<device>_<file>_<function>_l<line>`, where `<device>` and
`<file>` are the source file's device and inode numbers; another copy of the
same sources then gives other names, another code layout of the program and,
in OS mode, other results. With the patch the two numbers come from the MD5 of
the file's name (its last path component) and its contents, so a program
builds to the same bytes from any checkout, directory, file system or machine.
Two source files with the same name and the same contents get the same
numbers, as one file compiled twice does with stock clang.

`external/llvm/bin/clang.cfg` (and `clang++.cfg`) sets three defaults for every
compile with this clang:

| Option | Why |
|---|---|
| `--gcc-install-dir=` the host g++'s directory | the C and C++ runtime of the host's g++; clang would otherwise take the newest GCC directory, which can lack C++ headers (Ubuntu 24.04 with gcc-14's libraries installed) |
| `-Xopenmp-target=x86_64-pc-linux-gnu -march=x86-64` | target images for the baseline x86-64 instruction set; without it the target image is compiled for the build host's processor (`-march=native`) |
| `-Xoffload-linker-x86_64-pc-linux-gnu .../lib/pimid/pimid_omp_pe.o` | the PE runtime in every target image |

`external/llvm/llvm.record` lists the sources, the patches (with their
SHA-256), the options, the host toolchain and the hashes of the runtime
libraries.

The Docker image ships the part of the toolchain that builds target programs
(clang with its configurations, lld, the offload packager and linker wrapper,
`llvm-ar` and `llvm-objcopy`, the resource headers, libomp, libomptarget with
the `pimid` plugin, the PE runtime and `llvm.record`) in
`/opt/pimid/external/llvm/`, so `/opt/pimid/external/llvm/bin/clang` builds
target programs inside the image with the image's g++ runtime.

## Building a program

```
external/llvm/bin/clang -O2 -fopenmp -fopenmp-targets=x86_64-pc-linux-gnu prog.c -o prog
external/llvm/bin/clang++ -O2 -fopenmp -fopenmp-targets=x86_64-pc-linux-gnu prog.cpp -o prog
```

The program is dynamically linked (libomptarget is a shared library). It
loads `libomp.so` and `libomptarget.so.20.1` from the guest image, so the image
must be built with the same toolchain.

## The guest image

`guest/image/build_initramfs.sh` takes the toolchain (`--llvm DIR`, default
`external/llvm` when present). It then builds the OpenMP target versions of
three kernels and a set of checks into `/pimid/bin`:

| Program | What it runs |
|---|---|
| `stream_triad_target` | STREAM triad, one `target teams distribute parallel for` region; prints where the regions run and how many teams and threads they get, and checks a device-side reduction |
| `gemv_target` | y = A x over the rows of A |
| `histogram_target` | a histogram with atomic updates of the shared bins |
| `pimid-omptarget-test` | checks of teams, parallel regions, synchronization, schedules, mapping, device memory, `declare target` variables and a library call on the PEs; prints `PIMID_OMPTARGET_TEST passed/total`; `--check N` runs check N only, and `--check 13` makes a system call in a target region, which must end the program with the plugin's error |

Each kernel runs once before its ROI (the device's start, loading the target
image and the first launch are setup) and once in it. Their data and checksums
are those of the existing kernels. The image also gets the loader, the build
host's C and C++ runtime, libomp and libomptarget; `initramfs.record` lists
their hashes.

## Running

A configuration with an OS-mode host and a device with PEs:

```yaml
system:
  hosts:
    - name: host
      os: linux
      core_type: in_order_core
      num_cores: 1
      memory:
        technology: DDR5
  devices:
    - name: device
      pe_type: alu_core
      num_pes: 8
      pim:
        placement:
          level: BANK
      memory:
        technology: DDR4
workload:
  env:
    PIMID_TARGET_MAP: shared      # or device
```

```
./build/pimid --method exec --config my.yaml --workload guest/out/bin/stream_triad_target --size 4096
```

The program's output shows the device and the mapping:

```
[pimid] OpenMP target device: 8 of 8 PEs; mapped data shared with the host (no copies)
TARGET_DEVICE: PE device, 1 device(s), 8 teams of 1 threads
```

The plugin reads these variables in the guest; they are set in `workload.env`, or in the simulator's environment:

| Variable | Meaning |
|---|---|
| `PIMID_TARGET_MAP` | `shared` (default) or `device`, as above |
| `PIMID_TARGET_PES` | the PEs of the plugin's device context (default: every free PE) |
| `PIMID_TARGET_QUIET` | `1`: no `[pimid]` line at the device's start |
| `PIMID_TARGET_TRACE` | `1`: the plugin's work on the guest console, as above |

The OpenMP variables (`OMP_*`) of the simulator's environment reach the guest
program as for other OpenMP programs.

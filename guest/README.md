# Guest software for OS mode

With `os: linux` on a host (`system.hosts[].os`, or `--os linux`), PIMID runs
the workload inside a Linux guest under `qemu-system-x86_64` instead of as a
user process under `qemu-x86_64`. This folder builds that guest and runs it:

| Path | What it is |
|---|---|
| `kernel/build.sh` | Builds the guest kernel: stock Linux 6.8.12 from kernel.org, no patches, plus PIMID's PE driver; the default or the trimmed profile |
| `kernel/config-6.8.12` | The default kernel's exact configuration (`x86_64_defconfig` + `kernel/pimid.fragment`, no modules) |
| `kernel/config-6.8.12-trimmed` | The trimmed kernel's (the same + `kernel/trimmed.fragment`: no graphics, sound or USB) |
| `image/build_initramfs.sh` | Builds the small root image: busybox, `/init`, PIMID's kernels (static) |
| `image/build_rootfs.sh` | Builds larger images: the small image plus layers made by `image/recipes/*.sh` |
| `image/init` | The guest's init: waits for a run request, runs it, powers off |
| `image/src/` | Guest tools: `pimid-run` (runs a request), `pimid-roi` (ROI markers from a shell), `kpeek` (shows a kernel routine's bytes), `pimid-fwcopy` (copies a firmware configuration file in one pass), `pimid-numa` (the memory nodes, and a page-placement probe), `pimid-pe-test` (checks the PE device) |
| `run/pimid-guest` | The runner: boots the guest untimed, saves a snapshot, resumes it timed |
| `run/cmdline` | The guest kernel command line, the same for every run |
| `run/pimid-guest --profile`, `../params/os/profiles/` | The kernel event-cost profiles: the runner prices the guest's kernel events with the CPU model's profile, or the one `--profile` (`os_config.profile`) names |
| `run/cmdline.models` | Words added to that line for one CPU model, so the guest kernel's mitigations match the processor the model's event-cost profile is fitted against |
| `tests/` | Test programs for repeatable runs (`mproc.c`: processes forked on every CPU, copy-on-write faults and pipes; `xstress.c`: threads adding to one counter with misaligned atomic instructions, which QEMU runs with every other CPU stopped; `timerlat.c`: how late a guest timer wakes its thread, with another CPU busy); build each with `gcc -O2 -static -pthread` and run it as a host workload; `mpiroi.c`: MPI ranks as MPICH processes, each marking its own region (build it with `external/mpich/bin/mpicc`, run it with `os_config.mpi_runtime: mpich`) |
| `driver/` | The Linux driver of the PE device (`/dev/pimid0`), built into the kernel; `driver/pimid.h` is its interface |
| `libpimid/` | `libpimid`, the C library over `/dev/pimid0`, and PIMID's annotations on it (`pimid_fs.c`) |
| `omptarget/` | OpenMP `target` offload to the PEs: `build_llvm.sh` (the toolchain: clang, lld, libomp, libomptarget 20.1.8), `plugin/` (libomptarget's `pimid` plugin), `pe/` (the OpenMP runtime of a target region on the PEs) |
| `tests/omptarget.c` | `pimid-omptarget-test`: checks of OpenMP target offload on the PEs |
| `mpich/build_mpich.sh` | Builds MPICH 4.3.2 from its release tarball (into `external/mpich`): the library, `mpicc` / `mpicxx` and Hydra's `mpiexec`, for MPI programs whose ranks are guest processes |

Everything builds without root. The outputs go to `guest/out/` by default
(`bzImage`, `bzImage-trimmed`, `initramfs.cpio.gz`, the static programs in
`bin/`), which is where the runner and `os: linux` look for them. The
release ships both kernels and the small image there.

## Kernel

```
guest/kernel/build.sh [--profile default|trimmed] [--out DIR] [--src linux-6.8.12.tar.xz] [--jobs N]
```

- **Source:** `linux-6.8.12.tar.xz` from kernel.org, SHA-256
  `19b31956d229b5b9ca5671fa1c74320179682a3d8d00fc86794114b21da86039` (checked;
  downloaded when `--src` is not given).
- **Configuration:** `kernel/config-6.8.12`, made by `build.sh --regen-config`
  from `x86_64_defconfig`, `kernel/pimid.fragment` (serial console, NUMA with
  automatic balancing off by default, transparent huge pages on `madvise`,
  virtio PCI, virtio block, 9p over virtio, QEMU firmware configuration in
  sysfs) and `make mod2noconfig` (no modules: the kernel is one file).
- **Two profiles.** `default` builds `DIR/bzImage` from `config-6.8.12`.
  `--profile trimmed` builds `DIR/bzImage-trimmed` from
  `config-6.8.12-trimmed`, which also merges `kernel/trimmed.fragment`: no
  graphics (DRM), sound or USB. The guest has none of these devices
  (`-nodefaults`), so the drivers only probe and find nothing; without them
  the kernel is smaller and boots faster. `os_config.kernel_profile` (or the
  runner's `--kernel-profile`) picks one; `os_config.kernel` (`--kernel`), a
  path, overrides it. Each has its own record (`kernel.record`,
  `kernel-trimmed.record`).
- **PIMID's driver:** `driver/` is copied into the tree as
  `drivers/misc/pimid` and built in (`CONFIG_PIMID_PE=y` in
  `pimid.fragment`); the kernel's own sources change only by the two lines
  that hook the directory into `drivers/misc/Kconfig` and
  `drivers/misc/Makefile`. The record lists the driver's hash
  (`driver_sha256`).
- **Toolchain:** the configuration records it (`CONFIG_CC_VERSION_TEXT` and
  the version numbers of gcc, as and ld). The reference build used Ubuntu
  24.04's gcc 13.3.0-6ubuntu2~24.04.1 and binutils 2.42-4ubuntu2.10; a
  different toolchain is refused unless `--allow-toolchain-mismatch` is given.
- **Reproducible:** the build fixes the kernel's build identity
  (`KBUILD_BUILD_TIMESTAMP`, `_USER`, `_HOST`, `_VERSION`), so the same
  tarball, configuration and toolchain give the same `bzImage`, byte for byte,
  in any directory, for either profile. `DIR/kernel.record` and
  `DIR/kernel-trimmed.record` list the hashes.
- **Host tools** besides gcc, make, flex, bison and perl: `bc` and the libelf
  headers. When missing on Ubuntu they are fetched without root
  (`apt-get download`, `dpkg-deb -x`).

## Root images

```
guest/image/build_initramfs.sh [--out DIR] [--linux-src FILE] [--busybox-src FILE]
guest/image/build_rootfs.sh --out DIR [--base FILE] RECIPE...
```

The small image holds busybox 1.36.1 (static, from its tarball, SHA-256
checked), `/init`, the guest tools and PIMID's kernels stream_triad, gemv,
bfs, stencil_2d and histogram, each serial, OpenMP (`_omp`) and MPI (`_mpi`),
linked statically, in `/pimid/bin` (and in `DIR/bin` on the host). With the
OpenMP target toolchain (`--llvm DIR`, default `external/llvm` when present;
see [OpenMP target offload](#openmp-target-offload)) it also holds
stream_triad, gemv and histogram as OpenMP target programs (`_target`) and
`pimid-omptarget-test`, dynamically linked, with the loader and the libraries
they load (the build host's C and C++ runtime, libomp and libomptarget, each
listed with its hash in `DIR/initramfs.record`). The MPI
variants contain PIMID's MPI library: ranks are threads of one process, as in
SE mode, and `PIMID_MPI_RANKS` sets their number. With MPICH (`--mpich DIR`,
default `external/mpich` when present; see [MPICH](#mpich)) the image also
holds the same MPI kernels built with MPICH (`_mpich`, dynamically linked),
MPICH's `mpiexec` and its proxy in `/usr/bin`, and `libmpi.so.12` in
`/usr/lib/x86_64-linux-gnu`. The cpio is written by the
kernel's `gen_init_cpio` with one time stamp and owner 0:0 and compressed with
`gzip -n`, so it is reproducible; `DIR/initramfs.record` lists every file's
hash. The image does not carry PIMID's version number: in the MPI programs,
the component stamp of PIMID's MPI library is `guest-` and 16 hex digits of a
SHA-256 of its two source files (`pimid_mpi.cpp`, `pimid_mpi.h`), which the
record names, so the same sources give the same image under any version.

`build_rootfs.sh` adds layers to the small image (the kernel unpacks
concatenated archives in order). A recipe names its source tarballs with their
SHA-256 and installs into a staging root; `image/recipes/redis.sh` builds
Redis 7.2.4 statically and `/pimid/bin/redis-bench`, which runs
redis-benchmark between ROI markers against a local server.

## Running

```
guest/run/pimid-guest run [machine options] [--snapshot auto|none|FILE] [--plugin ARG]
                          (--program HOSTFILE | --guest-program PATH) [--env NAME=VALUE ...] -- ARGS...
guest/run/pimid-guest snapshot [machine options] [--out FILE]
guest/run/pimid-guest key [machine options]
```

`pimid` runs `pimid-guest run` itself for a host with `os: linux`; it can also
be run by hand (without `--plugin` the guest runs untimed, which is how the
kernels' checksums are checked).

**The run protocol.**

1. **Untimed boot.** QEMU boots the kernel and image with no plugin. `/init`
   prints `PIMID_GUEST_READY`, the CPU flags the kernel set
   (`PIMID_GUEST_CPU_FLAGS`, kept in the snapshot's record; the runner prints
   `rep_good`, `erms` and `fsrm` and warns once when `rep_good` is missing,
   see [CPU model](#cpu-model)) and its memory nodes (`PIMID_GUEST_NODE`,
   `PIMID_GUEST_SRAT`, also kept; the runner checks them, see
   [Memory nodes](#memory-nodes)), then waits for a run request in the QEMU
   firmware configuration file `opt/pimid/run`. The booting QEMU gives
   `PIMID_WAIT` there, so this guest can never start a workload.
2. **Snapshot.** While the guest waits, the runner saves the machine
   (`migrate` to a file over QMP), checks that no workload started, and writes
   a record next to it (`FILE.json`, with the file's md5). The snapshot is
   always taken before the workload starts. By default
   (`--snapshot-deterministic`, `os_config.snapshot_deterministic: true`) the
   boot runs under the plugin `libpimid_detboot.so` (`--boot-plugin`; PIMID's
   fixed schedule and instruction-count clock, as before a run's ROI),
   `/init` stops the machine at a fixed point (`pimid-roi snapshot`, before it
   reads the request) and the runner saves it then
   (`-global migration.store-global-state=off`: the file then holds no
   host-dependent run state); the snapshot is the same file bit for bit
   wherever and however often it is made. With `--no-snapshot-deterministic`
   (`os_config.snapshot_deterministic: false`) the boot runs on QEMU's own
   clock and speed and the machine is saved while the guest waits: a
   host-timed snapshot, faster to make, but two of one machine are different
   files.
3. **Timed run.** A new QEMU resumes the snapshot (`-incoming file:`) with the
   plugin. Its `opt/pimid/run` holds the request: the program, its arguments,
   its environment (only these variables) and how its ROI is marked. A host
   program travels in `opt/pimid/run.prog` (a 64 MiB slot: the guest's view of
   a firmware file keeps the size its boot saw, so both files keep one size)
   and is copied to `/pimid-guest` by `pimid-fwcopy`, in one pass through the
   firmware configuration device's I/O ports. (Through the sysfs file each read
   returns one page and the kernel reads the item again from its first byte up to
   the read's offset, so that copy takes time quadratic in the program's size;
   `/init` uses it only when the ports are not available, and says so with a
   `PIMID_GUEST_NOTE` line.)
   `pimid-run` starts it with standard output and error in files (never a
   terminal) and standard input `/dev/null`, issues the ROI markers around it
   if the program has none of its own, and `/init` prints its exit status and
   output and powers the guest off. The runner prints the program's output
   and exits with its status. The runner prints the snapshot's md5
   (`[guest] snapshot md5 ...`): runs of one snapshot repeat bit for bit
   (see [Repeatable runs](../docs/yaml_reference.md#guest-operating-system-os-os_config)).

**One snapshot, many runs.** Nothing about the run is in the snapshot or on
the kernel command line, so one snapshot serves every program. A snapshot is
reused only by a run of the same machine: the QEMU binary and firmware, the
kernel, the image, the command line, CPUs, memory (both nodes), CPU model, machine type,
TCG threading, icount, seed, clock, how the snapshot is made (and the boot
plugin of a deterministic one) and extra QEMU arguments and variables. The
translation-cache size (`--tb-size`, MiB) is not part of it: a snapshot holds
no translated code, so only the run uses it. A run always passes it (default
1024: QEMU's own default is the host's memory / 8, up to 1 GiB, so it would
be smaller on a host with less than 8 GB, and the cache would be flushed at
other points).
Their hash is the snapshot key; `--snapshot auto` keeps one snapshot per key
in `PIMID_GUEST_CACHE` (default `~/.cache/pimid/guest`), and a snapshot file
made for another machine is refused, naming what differs. `--snapshot none`
boots under the run's QEMU, so the boot is timed.

**The kernel command line** is the one line in `run/cmdline`, the same for
every run, printed with its length. Its content and length move the guest's
memory layout, so a run never adds words to it. The one exception is per CPU
model: `run/cmdline.models` can give a model words that follow the fixed line
for every run of that model (see the table after this one), and a guest with
the device's memory node (`--device-memory`) adds `hashdist=0`: the kernel's
boot-time hash tables (dentries, inodes) stay on the CPUs' node, where
interleaved over both nodes they took the device node's lowest frames, the first
PE's own unit (at HBM3 BANK placement all of it). The full line is part of the
snapshot key. A line given with `--cmdline` or `--cmdline-file`
(`os_config.cmdline`) is used as given.

| Word | Why |
|---|---|
| `console=ttyS0` | the serial console |
| `quiet` | the boot messages stay in the kernel log |
| `panic=-1` | a kernel panic ends QEMU at once (with `-no-reboot`) |
| `nokaslr` | the kernel at a fixed address |
| `norandmaps` | user programs' stacks, heaps and mappings at fixed addresses, as in SE mode |
| `tsc=reliable` | the time stamp counter is the clock source without a watchdog |
| `spectre_v2=off spec_rstack_overflow=off` | no return thunks or retpolines (see the CPU model below) |
| `noreplace-smp` | the kernel keeps its SMP lock prefixes whatever the CPU count |

| CPU model | Words added | Why |
|---|---|---|
| `SapphireRapids` | `pti=off mds=off` | Under TCG the guest gets no `IA32_ARCH_CAPABILITIES`, so the kernel treats the processor as affected by Meltdown and MDS. It would then isolate page tables (two CR3 writes on every kernel entry and exit) and clear CPU buffers with VERW on every exit. Native Sapphire Rapids processors report both as `Not affected`. |

**The simulator's environment.** QEMU gets a few base variables (`PATH`,
`HOME`, `TMPDIR`, `LD_LIBRARY_PATH`, `LANG`, `LC_ALL`, `USER`), every
`PIMID_*` and `ZSIM_*` variable of the runner's environment (the plugin's
parameters: `PIMID_PARAMS` among them, checked to be a directory) and
`--qemu-env`. `PIMID_SYS_VCLOCK=1` is added unless `--qemu-env` or the
environment sets it: the guest's time stamp counter then counts the guest
clock the plugin drives (QEMU patch 0009; an empty value or `0` turns it
off; QEMU patch 0010 adds the rest of PIMID's control of the guest's time and
schedule, see [Repeatable runs](../docs/yaml_reference.md#guest-operating-system-os-os_config)).
It is part of the snapshot key. The run prints the simulator variables
it passed and records everything in `WORKDIR/guest_run.json`: QEMU's argument
list and environment, the request, the snapshot and its record, the exit
status.

## The PE device

With a device in the configuration (PEs in `system.devices[]`) and `os: linux`,
the guest gets the device's PEs as an accelerator it drives through a driver:

- **QEMU:** `pimid` adds `-device pimid-pe,pes=N,contexts=C` (QEMU patches
  0011 and 0012), N the device's PE count (the guest's CPUs and the PEs
  together at most 2048) and C = N contexts (at least 8, at most 1024). The PEs are processors the guest does not
  see as CPUs: no APIC, not in the ACPI tables; the guest kernel boots with the
  host's CPUs only. In the simulation each PE runs on one of the device's PE
  cores, the guest CPUs on the host's cores. A no-offload baseline
  (`PIMID_COSIM_NO_OFFLOAD=1`) runs without the device.
- **Driver** (`driver/pimid.c`, built in): `/dev/pimid0`, with
  - `QUERY`: the PE count, the contexts, the placement level and the memory
    nodes without CPUs;
  - `CREATE_CONTEXT` / `DESTROY_CONTEXT`: PEs of the calling process, a fixed
    share no other context uses (closing the file destroys it too);
  - `LAUNCH`: PEs start a function of the process in its own address space,
    translating through its page table, confined to the memory the launch
    declares (below);
  - `CREATE_CONTEXT` with `PIMID_CTX_AT`: the PEs from a chosen first PE;
  - `WAIT`: until every PE has returned; the device interrupts at the end
    (up to 32 MSI-X vectors, shared by the contexts when there are more), or
    WAIT polls it when asked to;
  - `ABORT`: the launch's PEs stop where they are; WAIT reports the abort;
  - `LOCAL`, then `mmap`: PE-local memory. The guest's device memory node is
    laid out unit by unit (the launcher gives the device the units and the
    pages per unit); page i of the mapping comes, at its first touch, from the
    placement units of PE `pe_first + i / slot_pages`, the units the device
    assigns that PE, filled in order: the PE's own unit (its first, where the
    PE sits) until its pool is empty, then the next. The driver fills a pool
    per unit when it starts (up to a quarter of the unit, 16 MiB at most);
    when a PE's pools are empty, the page comes from elsewhere on the node;
  - `PLACE`: the caller's pages in given ranges moved into a PE's units (from
    their pools, its own unit first), by the kernel's page migration: present
    pages of anonymous memory the process alone maps, not pinned, not huge
    pages; the others stay where they are.
  - the launch model (`system.devices[].launch`, QEMU patch 0016; QUERY's
    `launch_mode`): with `user_ring` each context gets a command ring when it
    is created, and `mmap` at `PIMID_MAP_RING` and `PIMID_MAP_DOORBELL` maps
    the ring and the context's doorbell page into the process; a launch is
    then a command written into the ring and a store to the doorbell, and its
    end a completion record the device writes into the ring (`RING_WAIT`
    sleeps on the completion interrupt instead); with `resident` libpimid
    makes one launch, and the PEs take each later region from memory
    ([docs/os_mode.md](../docs/os_mode.md#46-launch-models)).
  A context belongs to the process that created it: LAUNCH, WAIT and
  DESTROY from any other process (one that inherited the file, say) are
  refused. When the creator closes the file, execs or exits, a running launch
  is aborted first, and a launch holds the process's address space until it
  is reaped, so PEs never run on a torn-down address space.
- **libpimid** (`libpimid/libpimid.h`): `pimid_open` (`pimid_open_at`: on
  chosen PEs), `pimid_query`, `pimid_alloc` (memory on the device's memory
  node; ordinary memory when the guest has no memory node without CPUs),
  `pimid_alloc_pe` (memory in one PE's own units), `pimid_alloc_spread`
  (one slot per PE, each in its PE's units), `pimid_map_local` (the same
  without a context), `pimid_launch`, `pimid_wait` (`pimid_wait_poll`),
  `pimid_abort`, `pimid_close`; on a PE `pimid_pe_index`, `pimid_pe_count` and
  `pimid_pe_barrier`. A second launch on a context whose launch still runs is
  refused (`-EBUSY`); each context has its own PE stacks, so several contexts
  can be open in one process. A continuation launch, `pimid_continue` /
  `pimid_return`, moves the calling thread itself onto a PE: the PE takes
  over the thread's register file (general registers, flags, FS and GS base)
  and its XSAVE image (x87, SSE and AVX state, MXCSR), runs on from the call
  on the thread's own stack and thread-local storage, and hands both back at
  `pimid_return`; meanwhile the thread waits in the driver. On a PE (a
  launch's or a continuation's) the wrapped allocation functions
  (`pimid_heap.c`) take memory from the context's PE heap
  (`PIMID_PE_HEAP_KB`, 1 MiB by default).
  `image/build_initramfs.sh` builds `out/lib/libpimid.a`
  and puts the headers in `out/include/`.
- **PIMID's annotations:** in a program compiled with `-DPIMID_FULL_SYSTEM`
  and linked with `libpimid.a`, the ROI (`zsim_roi_begin` / `zsim_roi_end`,
  or `PIMID_BEGIN_PIM_REGION` / `PIMID_END_PIM_REGION`) runs on the PEs:
  - an OpenMP program linked with the OpenMP wraps runs each OpenMP parallel
    construct of the ROI on the PEs, one OpenMP thread per PE
    (`/pimid/bin/<kernel>_omp_pe`);
  - a serial program continues on a PE for its ROI (`/pimid/bin/<kernel>_pe`);
    the ROI's markers run on the PE, so the ROI is the PE's run;
  - an MPI kernel (PIMID's MPI library: the ranks are threads of one process)
    continues each rank on the PE of its number (`PIMID_MPI_ROI_BEGIN` /
    `PIMID_MPI_ROI_END`, `/pimid/bin/<kernel>_mpi_pe`); the ranks meet on
    their PEs, the ROI begins when the last arrives and ends when the last
    arrives at its end, as in SE mode (a waiting rank polls a flag in its own
    PE's memory). On a PE the library's waits spin (no system calls), and the
    library is priced as in SE mode: a message costs the sender's read of its
    buffer, its latency over the device's in-memory network (the sender is
    charged it, the receiver waits for its arrival) and the receiver's write
    of its buffer. The library's transport memory, its waits and its
    bookkeeping are not priced (the PIM runtime's primitives instead); a
    barrier costs a barrier among the ranks' PEs. A program of several ranks
    registers its own data (its loaded segments and the argument area) at the
    region's begin, and a rank's accesses to them are placed in its PE's own
    memory (`workload.mpi_image_data: per_rank`), as are its accesses to its
    other data on the host's memory node (allocated before the region).

  The kernels' device layout (`pimid_devorg_alloc`) is PE-local memory: PE
  i's slot lies in PE i's own units, as the kernels lay it out by virtual
  address in SE mode; `pimid_malloc` gives each PE of the context its slot
  in its own units. With `PIMID_PE_WAIT=poll` the waiting threads poll the
  device. Without the device the region runs on the host. The SE-mode
  builds of the kernels are unchanged.
- **OpenMP on the PEs:** in a region the PEs run, among themselves, loops of
  every schedule (static, dynamic, guided, runtime, auto; signed and
  unsigned; with or without `nowait`), `sections`, `single`, `master`,
  barriers, `critical` (with or without a name) and the atomic updates and
  reductions the compiler hands to the runtime. A construct the PEs do not
  run (a task, `taskwait`, `taskgroup`, `ordered`, `single` with
  `copyprivate`, cancellation, a nested parallel region, `teams`, task
  reductions) stops the program with a message naming it; it never runs on
  the host's OpenMP threads instead.
- **The PE scratchpad:** a kernel opens its scratchpad on the host before
  its region (`pimid_spm.h`); the simulator answers with the device PE's
  scratchpad and binds it to the PE that the thread continues on (or that
  the launch runs), so the PE's accesses to the scratchpad RAM are
  scratchpad accesses and its DMA transfers are priced, as in SE mode. A
  transfer that reaches a page not present (memory nothing touched before,
  such as PE-local memory a region writes first) is answered "not present";
  the PE then brings the page in (`pimid_page_in`) and issues the transfer
  again: in replay mode, or on a launch's PE, it takes the page fault itself
  (the driver gives the page and the PE runs on); a continuation's PE on a
  device that pins goes back to the host for it and continues on its PE
  again. Both are timed.
- **Where a PE's memory is:** as in SE mode, a PE's data are in its own
  memory unit, which the PE reaches with no network hop (on the detailed
  network: no packet); only accesses to other units cross the in-memory
  network. PE-local memory fills the PE's own unit first. Before a region
  (with the rest of its setup, untimed) the memory the PEs will use moves
  into their units (`PLACE`): a region on one PE (a serial kernel, an MPI
  program of one rank, an OpenMP program on one PE) takes the process's
  private memory along, made present first where a continuation pins a
  mapping whole; each rank of several takes its own stack (its data are
  the kernels' device layout, PE-local already); an OpenMP region on several
  PEs places each PE's stack in that PE and the launch record in the first.
  The PE heap is made in its context's first PE. The `[pe]` summary line
  `PE memory accesses` counts the region's PE accesses in the PE's own unit
  and through the network, by memory node.
- **What a PE runs:** user code of the launching process, with no operating
  system: a system call or an interrupt instruction ends the launch with an
  error (the fault, its address and instruction are reported).
  A continuation declares and pins the pages present in the thread stacks
  (the 256 KiB below the call are touched first) and the whole of every other
  private mapping up to 256 MiB (`PIMID_PE_PIN_MB`), its missing pages faulted
  in (a thread's malloc arena included, as the C library's main heap); a
  larger mapping is declared where present. Of the PE-local memory it pins,
  the part it uses is pinned whole, its missing pages faulted in from their
  PE's units: from the start of the slot (one PE's share of the mapping) of
  its first present page to its last present page (`PIMID_PE_LOCAL_WHOLE=0`:
  the present pages only); the rest where present. Its ranges go through the
  same pin cache and MMU notifier as a launch's. A continuation that fails
  ends the program.
- **Declared memory:** a launch declares its memory: libpimid's PE stacks,
  the `pimid_alloc` memory, the `pimid_pin` ranges, and the process's private
  mappings as they are at the launch (code, data, heap, stacks; libpimid
  declares them on every launch; a shared mapping needs `pimid_pin`). After
  `pimid_pin_mapped` (the annotation layer calls it when a region opens) the
  C library's heap, up to its current end, and its blocks of their own
  mapping (malloc and calloc above the mmap threshold) are declared whole:
  every page, populated and pinned. The
  device confines the PEs to it: an access outside it ends the launch with a
  page fault marked as such (`PIMID_FAULT_ERR_RANGE`). The first PE that
  faults ends the launch: the others are stopped, and WAIT reports which PE
  faulted.
- **Pinning:** the driver pins the declared pages present at the launch
  (FOLL_PIN, hugetlb and transparent huge pages included), charged to the
  process's locked memory (`RLIMIT_MEMLOCK`, unless it may lock memory without
  limit); a range larger than the guest's memory is refused. The pins are a
  cache, as GPU and RDMA drivers keep: they stay after the launch, and a later
  launch that declares the same range reuses them without walking it again.
  A cached range of present pages keeps the pages it pinned: a page the
  program touches on the host after the pin is reached through the page table
  but is not pinned, and the MMU notifier still drops the PEs' translations if
  the kernel moves it.
  A range the kernel changed meanwhile (unmapped, protection changed, a fork)
  and a range the launch no longer declares are unpinned and pinned afresh;
  closing the context unpins everything. `PIMID_PIN_CACHE=0` in the program's
  environment (in `workload.env`, or in the simulator's environment, which
  passes it on) makes every launch pin afresh, a continuation's included, and
  libpimid then pins nothing before a launch. Part of a private mapping that
  the launch declares itself is pinned once, as declared, not again as the
  mapping's present pages.
- **Declared but not pinned:** a launch may declare a range without pinning
  it (`PIMID_RANGE_NOPIN`): the PEs may reach it, and reach its pages while
  they are present. A page that is present but not pinned is safe: the PEs
  reach memory only through the process's page table, and the MMU notifier
  makes them drop a translation before the kernel frees or reuses its frame,
  so a PE never reaches a frame the process no longer owns, pinned or not. A
  pin only keeps a page in place while a launch runs and saves the next
  launch the walk; if the kernel takes an unpinned page away, the PE's next
  access faults as on any page that is not present (`pin`: the launch ends;
  `replay`: the driver brings the page back). PE-local memory never goes that
  way: its pages are the driver's own, which the kernel neither reclaims nor
  migrates, and they go only with their mapping.
- **Pinned before the region:** `PIN` puts ranges in a context's pin cache
  without a launch, as a GPU driver registers memory at setup (a range the
  cache holds is pinned afresh). libpimid pins PE-local memory
  (`pimid_alloc_pe`, `pimid_alloc_spread`, `pimid_map_local`) when it is
  made, in every open context, and a context opened later pins the PE-local
  memory made before it. `pimid_map_local`'s pages come at their first touch,
  so `pimid_pin_local` pins the PE-local memory again, as the program
  touched it, when a region opens: the annotation layer's region begin and a
  continuation call it. The PE heap is pinned when it is made. In an OpenMP
  program the region's start also makes the pins of the region's first
  launch (`LAUNCH` with `PIMID_LAUNCH_PIN_ONLY`: the same request, its
  declared ranges and the private mappings, and no PE started), as a
  continuation pins before its region. The first launch of a region then
  finds them in its pin cache, so their pinning is not part of the region,
  and costs what a later launch does. Ranges that changed in between are
  pinned by the launch, as above.
- **A rank pins its own:** each rank of an MPI kernel continues on its own PE
  in a context of its own (`pimid_open_rank`), and that context pins only
  the rank's PE-local memory: the mappings made for it and those
  `pimid_map_local` made in the rank's thread (in the kernels, the rank's
  device layout, whose slot of its PE is the only one the rank touches). The
  MPI library's own memory (its shared region and message staging) is
  private memory, declared and pinned by each continuation as above. A
  continuation declares the other ranks' PE-local memory without pinning it,
  so its PE can still reach it, safely, as above. With n ranks the region's
  setup thus pins n PE-local mappings, not n x n, while the ranks that have
  reached their PEs already wait for the others.
- **malloc on a PE:** on a PE (a launch's or a continuation's) the wrapped
  allocation functions (`pimid_heap.c`; `libpimid.wrap` for the OpenMP
  builds) take memory from the context's PE heap, `PIMID_PE_HEAP_KB` (1 MiB by
  default), made when a PIM region opens, before the ROI; it serves several
  PEs at once. A block the PE heap cannot hold is NULL, as from any malloc. A
  C library block freed on a PE is freed on the host after the launch. A PE
  cannot grow the C library's heap (that takes a system call): such a call is
  refused on the PE, and the program ends with "a PE needed heap growth".
- **Translations:** the driver registers an MMU notifier on the process:
  whenever the kernel invalidates the process's TLB entries (munmap,
  mprotect, a fork's write protection, migration, reclaim), the running PEs
  drop theirs before the kernel goes on, so a PE never reaches a page the
  process no longer owns.
- **Page faults** (`system.devices[].faults`):
  - `pin` (the default): a PE that touches a declared page that is not
    present ends the launch with a page fault.
  - `replay`: the PE stalls on the access, as on a GPU with replayable page
    faults. The device writes a record (the address, the access type and the
    PE) into the context's fault ring and interrupts the driver. The driver
    resolves the fault in the launching process's address space
    (`pin_user_pages_remote` on the process's memory map, as the process's own
    fault would be resolved), keeps the page pinned until the launch ends, and
    tells the device to replay: the PE runs the access again. The other PEs
    keep running meanwhile. A fault that no mapping allows (an address without
    a mapping, a write to a read-only mapping, an instruction fetch from memory
    that is not executable) ends the launch with the fault reported, as with
    `pin`. WAIT returns the number of faults the driver resolved
    (`struct pimid_status`, `faults`).
  - `fault_config.migrate: on_fault` (with `replay`): the driver places a page
    that a PE's fault brings in on the device's memory node (node 1), as GPU
    unified memory places a page the GPU faults on in GPU memory: while the
    page is faulted in, the mapping takes the device node as its preferred
    node. Only anonymous memory without a memory policy of its own is placed.
    Pages that are present when the launch starts do not fault, since the PEs
    translate through the process's own page table, and stay where they are.
  - Timing: a stalled PE's time runs on; the driver's service runs on a guest
    CPU as kernel code and is timed; the device's report latency (from the
    fault to its interrupt) and replay latency (from the replay command to the
    PE's next try) are `fault_config.report_ns` and `fault_config.replay_ns`,
    by default the host-device link's latency for the fault record and the
    interrupt message, and for the replay command. The run log's
    `[pe] replayable page faults` line gives the faults, the replays and the
    PEs' stall cycles.
- **Check:** `/pimid/bin/pimid-pe-test` (one process: a launch on every PE,
  a page fault, a system call, a polled wait, an abort, two continuations;
  `procs N`: N processes at once);
  `/pimid/bin/pimid-lib-test` (a second launch while one runs, several
  contexts in one process, a polling WAIT on one CPU);
  `/pimid/bin/pimid-omp-pe-test` (OpenMP's constructs on the PEs, and the
  refused ones);
  `/pimid/bin/pimid-pe-fault [--size N]` (a triad whose output was never
  touched before the launch, the launch its region of interest: with `replay`
  the checksum, the faults and, with `on_fault`, the node of the output's
  pages; with `pin` the page fault that ends the launch; then a PE reading an
  address no mapping allows); `/pimid/bin/pimid-pe-review TEST` (the device's
  isolation and lifetime rules, each with a PASS or FAIL line: `uaf`, `uafx`,
  `spin`, `orphan`, `bigrange`, `forkcow none|present|pin`, `pollhog`,
  `present`, `cache`).

## OpenMP target offload

In OS mode a program's OpenMP `target` regions run on the PE device:

```
guest/omptarget/build_llvm.sh --jobs 32          # the toolchain, into external/llvm
guest/image/build_initramfs.sh                   # the image, with the target programs and their libraries
external/llvm/bin/clang -O2 -fopenmp -fopenmp-targets=x86_64-pc-linux-gnu prog.c -o prog
```

- **The build** (`omptarget/build_llvm.sh`): clang, lld and the OpenMP
  runtimes from the LLVM 20.1.8 release tarball (its SHA-256 checked). The
  build runs at one fixed path, the link `/tmp/pimid-llvm-20.1.8` to its work
  directory (one build at a time per host), and installs there before the copy
  to its prefix, so the toolchain is the same bit for bit wherever it is built
  and installed; `external/llvm/llvm.record` lists the sources, the patches,
  the options and the hashes of what a guest image takes. The source carries
  one patch (`omptarget/patches/`): clang names each target region after a
  hash of its source file's name and contents, where stock clang uses the
  file's device and inode numbers, so a target program is the same bytes from
  any checkout, directory or machine (with stock clang, a copy of the same
  sources gives other names, another code layout and other OS-mode results).
- **The plugin** (`omptarget/plugin/`, built into libomptarget): the target
  image is x86-64 code, loaded into the process with `dlopen`; each target
  region runs on the PEs of a `/dev/pimid0` context (libpimid), in the
  process's address space. Without `/dev/pimid0` there is no device and target
  regions run on the host.
- **The PE runtime** (`omptarget/pe/`, linked into every target image by the
  toolchain's `clang.cfg`): the OpenMP entry points a target image calls, run
  on the PEs. PE 0 runs the region; a `teams` construct puts the teams on
  groups of PEs (one PE per team by default) and a `parallel` region on the
  PEs of its team, one thread per PE.
- **Mapped data**: shared with the host by default (no copies; the launch pins
  the mapped sections); `PIMID_TARGET_MAP=device` copies it to the device's
  memory node.
- **Checks**: `/pimid/bin/pimid-omptarget-test` (12 checks; `--check 13`: a
  system call in a target region must end the program with the plugin's
  error).

[docs/openmp_target.md](../docs/openmp_target.md) has the details: what the PEs
run and do not run, the variables, a configuration and the output.

## MPICH

In OS mode an MPI program's ranks can be processes of the guest, started by
MPICH's `mpiexec` (`os_config.mpi_runtime: mpich`; the default, `pimid`, keeps
them threads of one process):

```
guest/mpich/build_mpich.sh --jobs 32             # MPICH 4.3.2, into external/mpich
guest/image/build_initramfs.sh                   # the image, with mpiexec, libmpi.so.12 and the _mpich kernels
external/mpich/bin/mpicxx -O2 -I external/zsim/misc/hooks prog.c -o prog
guest/run/pimid-guest run --cpus 4 --program prog --mpiexec 4 -- ARGS   # untimed, 4 processes
```

- **The build** (`mpich/build_mpich.sh`): the ch3 device with the nemesis
  channel (ranks on one machine exchange messages through shared memory, so the
  guest needs only its loopback interface), the Hydra process manager, no
  Fortran, MPI-IO or GPU support, MPICH's own hwloc without I/O discovery, and
  shared libraries only. MPICH is configured for the guest's paths (prefix
  `/usr`), the build runs at one fixed path, and the files are stripped, so the
  install is the same bit for bit wherever it is built; `external/mpich/mpich.record`
  lists the sources, the options and every file's hash. The compiler wrappers in
  `external/mpich/bin` find their headers and library relative to themselves and
  link without a run path.
- **In the guest**: `--mpiexec N` (the runner) or `mpi_runtime: mpich` (the
  simulator) runs `/usr/bin/mpiexec -n N -launcher fork -bind-to core <program> <arguments>`
  (each process bound to one CPU; `--mpi-bind none` or `os_config.mpi_bind: none` leaves them unbound; the guest's
  name, `pimid`, set by `/init` with its `/etc/hosts`, resolves to the loopback
  address); the
  program's own environment reaches every rank. `tests/mpiroi.c` checks the
  region of interest when every rank marks it.
- **The region of interest**: each rank may mark its own region; the run has
  one, from the first `roi_begin` to the `roi_end` that closes the last open one
  ([os_mode.md](../docs/os_mode.md#3-running-a-program)).

## QEMU flags

The runner uses `PIMID_QEMU_SYSTEM`, else `external/qemu-system/bin/qemu-system-x86_64`
(where `scripts/build_qemu.sh` installs it, with its firmware in
`external/qemu-system/share/qemu/`), else `qemu-system-x86_64` on `PATH`. It
builds QEMU's command line from fixed parts and its options:

```
qemu-system-x86_64 [-L FIRMWARE] -nodefaults -no-user-config -nic none -machine pc[,max-ram-below-4g=LOW]
  -accel tcg,thread=multi|single[,tb-size=MIB] -cpu MODEL -smp N -m MEM [NODES] -display none -no-reboot
  -rtc base=2024-01-01T00:00:00,clock=vm -serial file:CONSOLE
  -kernel BZIMAGE -initrd IMAGE -append CMDLINE
  -fw_cfg name=opt/pimid/run,file=REQUEST -fw_cfg name=opt/pimid/run.prog,file=PROGRAM
  -seed N [-icount SPEC] [--qemu-arg ...]
  snapshot: -qmp unix:SOCKET,server=on,wait=off      run: [-incoming file:SNAPSHOT] [-plugin ARG -d plugin]
```

With a plugin the run adds `-d plugin`: the plugin's OS-mode report (the `[system]` lines: kernel events,
TLB, REP strings, guest clock) goes through QEMU's plugin log.

With `--device-memory` (which `os: linux` gives whenever the configuration has a device) `NODES` is the two memory nodes of
[Memory nodes](#memory-nodes), `-m` their sum and `LOW` node 0's part below 4 GiB:

```
  -object memory-backend-ram,id=pimid-node0,size=NODE0 -object memory-backend-ram,id=pimid-node1,size=NODE1
  -numa node,nodeid=0,cpus=0-(N-1),memdev=pimid-node0 -numa node,nodeid=1,memdev=pimid-node1
```

The flags that decide whether a run can repeat exactly:

- **TCG threading** (`--tcg-thread`, default `multi`): `multi` runs one host
  thread per vCPU; without a plugin their interleaving follows the host's
  scheduling, with PIMID's plugin they run in its fixed order (and so does a
  deterministic snapshot's boot). `single` runs every vCPU on one thread, in
  turn.
- **icount** (`--icount`): QEMU's instruction counter as the guest clock and
  for the vCPU time slices. QEMU accepts it only with `--tcg-thread single`.
- **CPU model** (`--cpu-model`): it decides which instructions and kernel paths
  exist (string instructions, RDRAND/RDSEED, PCID, 5-level paging, the
  vulnerabilities the kernel mitigates).
- **seed** (`--seed`, default 0, always passed): the guest's RDRAND and
  RDSEED return values from this fixed seed.
- **rtc** (default `base=2024-01-01T00:00:00,clock=vm`): the guest's
  wall-clock time starts at a fixed date and follows the guest clock, not the
  host's.
- **the device set** (`-nodefaults -nic none`): no network card, no VGA, no
  disk; the guest has the serial port, the firmware configuration device and
  what the machine type builds in.

All of them are part of the snapshot key.

## Memory nodes

A host alone (no device: `examples/host_only_linux.yaml`) gives the guest one
memory node, `--memory` (`os_config.memory`), with every CPU; every access goes
to the host's own memory controller. With a device the guest has two memory
nodes. Node 0 is the host's memory and has every
guest CPU; node 1 is the device's memory and has none. The guest kernel
places pages on them itself: a page goes to the node of the CPU that first
touches it (node 0), unless the program asks for another (`mbind`,
`set_mempolicy`, `move_pages`, `numactl` in a larger image), and the kernel
falls back to node 1 when node 0 is full. PIMID prices each access by the node
its guest-physical address lands in.

**Sizes, from the configuration.** `os_config.memory` (default `1G`, a whole
number of MiB) is node 0. Node 1 is the device's memory, the device's address
map (its placement units times `pages_per_unit` pages of 4 KiB):

- **The device is the host's memory** (no `system.memories[]` entry, the
  co-simulation default): the host keeps using the device's array, as in user
  mode. Node 0 is the host's share of it, the lowest
  ceil(node 0 / (units x 4 KiB)) pages of every unit; node 1 is the rest of
  every unit. `os_config.memory` must leave the device some memory: a size
  that takes every unit's pages is refused at load (rc 2).
- **A declared host memory** (`system.memories[]`): node 0 is that memory and
  node 1 the whole device, reached over the host-device link: a node-1 access
  adds the link class's load/store latency (`power.link.load_store_ns`; the
  classes' values in docs/yaml_reference.md, Link Types).

**Fixed layout.** The runner gives QEMU's pc machine one memory backend per
node, node 0 first with every CPU, and `max-ram-below-4g` = the part of node 0
below 4 GiB (at most 3 GiB). The guest-physical layout follows from the two
sizes alone:

| Node | Guest-physical ranges (end exclusive) |
|---|---|
| 0 | `[0, LOW)` with `LOW` = min(node 0, 3 GiB), the 640 KiB - 1 MiB hole aside; when node 0 is larger than 3 GiB, also `[4 GiB, 4 GiB + node 0 - LOW)` |
| 1 | `[4 GiB + node 0 - LOW, + node 1)`: from 4 GiB on when node 0 fits below 4 GiB |

QEMU writes these ranges into the ACPI SRAT, the guest kernel reads them, and
`/init` prints what it read. The runner compares them with the layout it gave
QEMU, and that node 0 has every CPU and node 1 none, at the snapshot boot (or
after a run without a snapshot), and stops with a message naming what differs.
The ranges are the same in every run of a machine: the kernel's memory
hotplug is not built (`CONFIG_MEMORY_HOTPLUG` is not set) and QEMU gets no
`maxmem` or memory slots, so no memory can appear later; `nokaslr` keeps the
kernel image and its direct map at fixed addresses (it also turns off the
randomization of the kernel's memory regions); the SRAT marks no range
hot-pluggable.

**Inside the guest.** `/pimid/bin/pimid-numa show` lists the nodes;
`pimid-numa probe MIB [PASSES]` places one buffer by first touch and one with
`mbind` on node 1, prints where every page went (`move_pages`), and sweeps both
inside the ROI between system markers 1, 2 and 3, so the run log shows each
sweep's memory requests by node. `pimid-numa chase NODE MIB STEPS` follows a
random cycle through a buffer on node 0 or node 1 between system markers 1 and
2: the markers' cycles give the load-to-use latency of each node.

## CPU model

`os_config.cpu_model` (`--cpu-model`) takes any CPU model this QEMU knows:
the name (before a comma; QEMU options may follow) must be one that
`qemu-system-x86_64 -cpu help` lists, checked when the configuration is
loaded and again by the runner. After the boot the runner reads the CPU flags
the guest kernel set; when `rep_good` is missing it prints one warning: page
copies take the kernel's slow path under that model (`copy_page` runs its
register loop), and page clears too when the model also lacks `erms` (with
`erms`, `clear_page` still uses `rep stosb`).

The default CPU model is `EPYC-Genoa` (AMD family 25, model 17). Under it the
stock kernel sets `X86_FEATURE_REP_GOOD`, `ERMS` and `FSRM` (and, from FSRM,
`FSRS`) on TCG, so its string routines use the string instructions:

| Routine | Kernel choice | Instruction |
|---|---|---|
| `copy_page` | `ALTERNATIVE "jmp copy_page_regs", "", REP_GOOD` | `rep movsq` |
| `clear_page` | `alternative_call_2(clear_page_orig, clear_page_rep, REP_GOOD, clear_page_erms, ERMS)` | `rep stosb` |
| `memcpy`, `copy_to/from_user` | `FSRM` | `rep movsb` |
| `memset`, `clear_user` | `FSRS` | `rep stosb` |

The kernel sets REP_GOOD by family (`init_amd`: family 0x10 and later;
`init_intel`: family 6 when the fast-string bit of `IA32_MISC_ENABLE` is set,
which QEMU sets), ERMS and FSRM from CPUID leaf 7. QEMU's `max` CPU on TCG is
an AMD family 6 part: ERMS and FSRM, but no REP_GOOD, so `copy_page` took the
unrolled register loop. `kpeek` shows the patched code in a running guest
(`copy_page` starts `66 90` (a NOP) instead of `eb 2a` (a jump)).

Models that give all three on TCG (QEMU 11.1.2): `EPYC-Genoa`, `EPYC-Milan`,
`EPYC-Turin`, `SapphireRapids`, `GraniteRapids`. `EPYC-Rome` and `EPYC`
(family 23) give REP_GOOD only, and the kernel then returns through a
return thunk (its retbleed mitigation); `Skylake-Server`,
`Cascadelake-Server` and `Icelake-Server` give REP_GOOD and ERMS but no FSRM.
`EPYC-Genoa` is the closest to `max`: the same vendor, 5-level paging (LA57)
like `max`, and the Zen 4 machine the native calibration targets. What else
it changes against `max`:

- CPUID: vendor AuthenticAMD (as `max`), family 25 / model 17 (`max`: 6 / 6),
  model name "AMD EPYC-Genoa Processor".
- Flags it adds: `rep_good`, `extd_apicid`. Flags it drops: `x2apic` (the
  guest uses the xAPIC), `3dnow`, `3dnowext`, `mpx` (and its XSAVE
  components), `ss`, `acpi`, `cmp_legacy`, `vgif`.
- TCG lacks 34 of the model's features and QEMU says so at start (`TCG
  doesn't support requested feature`): AVX-512, PCID and INVPCID, XSAVEC and
  XSAVES, GFNI, VPCLMULQDQ, IBPB/IBRS/STIBP/SSBD, CLZERO, TOPOEXT and other
  AMD extensions. The guest never sees them; PCID stays off, as under `max`.
- Vulnerabilities: the kernel counts the model as exposed to Speculative
  Return Stack Overflow, which by default makes every kernel return go
  through a "safe RET" thunk. `spec_rstack_overflow=off` on the command
  line keeps plain returns; with it (and `spectre_v2=off`) the mitigation
  state is that of `max`: Spectre v1 usercopy and swapgs barriers on, the
  rest off or not affected.

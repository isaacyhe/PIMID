# Building and Running

## Prerequisites (Ubuntu/Debian)

```bash
sudo apt install build-essential cmake libboost-all-dev libyaml-cpp-dev \
    libhdf5-dev libconfig-dev libconfig++-dev \
    ninja-build libglib2.0-dev libpixman-1-dev python3-venv
```

## Custom QEMU (required for exec/trace-gen)

PIMID needs QEMU with TCG plugin support; the stock `qemu-user` package does
not include it. The build expects it at `external/qemu/build/qemu-x86_64`:

```bash
cd external/qemu
git clone --depth 1 --branch v11.1.2 https://gitlab.com/qemu-project/qemu.git .
git apply ../qemu-patches/0001-i386-one-rep-iteration-per-block-with-plugins.patch
git apply ../qemu-patches/0002-x86_64-linux-user-reserved-va-without-vsyscall-page.patch
git apply ../qemu-patches/0003-linux-user-fixed-width-guest-process-and-thread-ids.patch
git apply ../qemu-patches/0004-linux-user-fixed-step-guest-time-stamp-counter.patch
git apply ../qemu-patches/0005-linux-user-seeded-getrandom.patch
git apply ../qemu-patches/0006-linux-user-fixed-guest-stat-block-size.patch
git apply ../qemu-patches/0007-linux-user-guest-stdio-never-a-terminal.patch
git apply ../qemu-patches/0008-linux-user-fixed-guest-identity.patch
git apply ../qemu-patches/0009-system-plugin-driven-guest-clock.patch
git apply ../qemu-patches/0010-system-repeatable-guest-events.patch
git apply ../qemu-patches/0011-system-pimid-pe-device.patch
git apply ../qemu-patches/0012-system-pimid-pe-many-contexts.patch
git apply ../qemu-patches/0013-system-pimid-pe-replayable-faults.patch
git apply ../qemu-patches/0015-system-device-clocks-at-the-vcpus-own-time.patch
git apply ../qemu-patches/0016-system-pimid-pe-launch-models.patch
git apply ../qemu-patches/0017-linux-user-fixed-step-guest-counters-riscv.patch
mkdir build && cd build
../configure --target-list=x86_64-linux-user --enable-plugins --enable-tcg \
             --disable-docs --disable-werror
ninja -j$(nproc) qemu-x86_64
```

`scripts/build_qemu.sh` runs these steps in one command and builds the OS-mode QEMU
([below](#os-mode-qemu)) from the same tree. It also configures a second directory,
`external/qemu/build-isa/`, with
`--target-list=riscv64-linux-user,aarch64-linux-user` and the same
other flags, and builds `qemu-riscv64` and `qemu-aarch64` there; runs
look for the RISC-V binary at `external/qemu/build-isa/qemu-riscv64`, then in the
system's directories (`/usr/bin`, `/usr/local/bin`), then in `PATH`.
`scripts/build_qemu.sh user` builds both user-mode directories.

A tree that an earlier version's patches already changed is neither a clean v11.1.2 checkout nor
a tree with this version's whole patch set, and `build_qemu.sh` stops with
"neither a clean tree nor one with every patch applied", naming the patch that does not undo.
Reset the tree to v11.1.2 and run the script again:

```bash
git -C external/qemu checkout -- .
```

> **QEMU 11.1.2 is required (since PIMID 1.12.16).** The ZSim and trace plugins are built
> against its plugin API (version 7; QEMU 9.2 refuses them), and from 10.2.0 QEMU flushes its
> translations *before* entering parallel mode at a guest's first thread. 9.2 queued that flush
> as exclusive work, which deadlocked under ZSim when a program had more threads than simulated
> cores. Its plugin header includes `<glib.h>`, so building PIMID's plugins needs the glib
> development headers (found through `pkg-config glib-2.0`), which building QEMU needs anyway.
>
> **Every patch in `external/qemu-patches/` is applied to the one source tree.** 0001-0008 are required by
> `qemu-x86_64`; 0009 to 0013, 0015 and 0016 change only the OS-mode binary ([below](#os-mode-qemu)); 0017
> gives the non-x86 linux-user targets the fixed-step guest counter 0004 gives x86-64 (it also supplies
> the symbol 0004 defined only in the x86 target, so `qemu-riscv64` and `qemu-aarch64`
> link). 0001: QEMU 10 and later run a `REP`
> string instruction (`memset`, `memcpy`) for up to 65535 iterations inside one block execution;
> ZSim ends a phase only at a block boundary, so a long one piled its timing events into one phase
> and overflowed ZSim's global heap. With a plugin loaded the patch runs one iteration per block
> execution, as QEMU 9.2 did. Both plugins stop with a message naming the patch if it is missing.
> 0002 (since PIMID 1.12.62): PIMID launches the guest with `-B 0 -R 0x8000000000`, a guest
> address space reserved by QEMU, so that the guest's layout does not depend on the host process
> (see [Reproducibility](architecture.md#reproducibility)). Stock QEMU refuses `-R` for an x86_64
> guest -- the run stops with `qemu-x86_64: Cannot allocate vsyscall page` -- because the legacy
> vsyscall page lies outside any reservation; the patch runs the guest without that page under
> `-R`, as on a host booted with `vsyscall=none` (glibc reaches the time calls through the vDSO).
> 0003 (since PIMID 1.12.124, second version since 1.12.157): PIMID launches the guest with
> `-tid-base 10000000`: every process and thread ID the guest sees is 10000000 + 4194304 + its order of
> first sight (eight digits, independent of the host's process numbering), and every ID it passes back
> is translated back (see [Reproducibility](architecture.md#reproducibility)). A QEMU without the patch
> stops at once with `qemu: unknown option 'tid-base'`. 0004 (since 1.12.157): PIMID launches the guest
> with `-tsc-step 1001`: the guest's time stamp counter advances by 1001 on every read instead of
> following the host's; a QEMU without it stops at once with `qemu: unknown option 'tsc-step'`. 0005
> (since 1.12.157): with `-seed` the guest's `getrandom()` is answered from QEMU's seeded generator, as
> `AT_RANDOM` already was (without it the host answered; a QEMU without 0005 runs, but the guest's heap
> contents then depend on the host's random source). 0006: PIMID launches the guest with `-st-blksize 4096`: the guest's `stat` calls report a 4096-byte block size instead of the host file system's, so the guest's output buffers no longer follow the file system the run's log is written to; a QEMU without it stops at once with `qemu: unknown option 'st-blksize'`. 0007: PIMID launches the guest with `-stdio-notty`: the guest's standard input, output and error are never a terminal (terminal ioctls on them fail with `ENOTTY`, and `fstat` reports a pipe owned by the process's own user and group, with device, inode and times 0), so a run started at a terminal does the same work, and leaves the same data in the guest's memory, as one whose output goes to a file or a pipe; a QEMU without it stops at once with `qemu: unknown option 'stdio-notty'`. 0008: PIMID launches the guest with `-guest-ids 1000:1000 -rlimit-stack 8388608 -0 /pimid-guest/<program> -execfn /pimid-guest/<program>`: the guest sees one fixed identity (user and group 1000, one group; the files of the user running PIMID owned by 1000:1000 with permissions 0755 or 0644; `uname` node `pimid`, release 6.8.0), an 8 MiB stack limit and its program as `/pimid-guest/<file name>`, whoever runs PIMID, wherever it is installed and whatever `ulimit -s` says; a QEMU without it stops at once with `qemu: unknown option 'guest-ids'`. PIMID's `qemu-x86_64`, built from QEMU 11.1.2 with the patches as above, has md5 `a7b17fbc4dff095e18f1d8c6d6f74c01`; with or without 0009 and 0010 it is the same binary, byte for byte. The binary also embeds its source path and, built in a git checkout, the checkout's description (`11.1.2 (v11.1.2-dirty)`), so a build in another directory has another md5 and runs the same.

### OS-mode QEMU

OS-mode runs (a Linux guest that boots; [modes.md](modes.md)) use `qemu-system-x86_64`, built from the same patched tree in a second
build directory with a pinned feature set, and installed with the firmware it loads:

```bash
cd external/qemu                  # the tree above, every patch applied
mkdir build-system && cd build-system
../configure --target-list=x86_64-softmmu --enable-plugins --enable-tcg \
             --disable-docs --disable-werror \
             --without-default-features --enable-attr --enable-virtfs
ninja -j$(nproc) qemu-system-x86_64
mkdir -p ../../qemu-system/bin ../../qemu-system/share/qemu
strip --strip-all -o ../../qemu-system/bin/qemu-system-x86_64 qemu-system-x86_64
cp ../pc-bios/{bios-256k.bin,linuxboot_dma.bin,kvmvapic.bin,vgabios-stdvga.bin} ../../qemu-system/share/qemu/
```

`scripts/build_qemu.sh system` does the same.

- **Stripped.** The installed binary, which the release and the image ship, is stripped: about 28 MB instead of
  about 74 MB with its debugging information. Stripping keeps the dynamic symbol table, through which plugins reach
  the functions QEMU exports to them. The unstripped binary stays in `external/qemu/build-system/`, for a debugger.

- **Pinned features.** `--without-default-features` turns every optional feature off, so the binary links zlib,
  glib (with gmodule and pcre2) and the C library only, whatever else the build machine has installed (a default
  configure picks up dozens of optional libraries). `--enable-tcg --enable-plugins` give the TCG accelerator and the
  plugin interface, and `--enable-attr --enable-virtfs` give 9p file sharing between host and guest (`-virtfs`).
  The binary has no KVM, no display and no user-mode network back end.
- **Dependencies.** Beyond the SE-mode build's (`qemu-x86_64`): zlib (`zlib1g-dev`; at run time `libz.so.1`), and two QEMU
  subprojects that configure downloads, `dtc` (libfdt, linked in) and `keycodemapdb` (build time only).
- **No network on the build machine.** Configure downloads the subprojects it needs from gitlab.com:
  `berkeley-softfloat-3` and `berkeley-testfloat-3` for both builds, `dtc` and `keycodemapdb` for the OS-mode
  build. Fetch them beforehand on a machine with network, in `external/qemu` after a first configure:
  `build/pyvenv/bin/meson subprojects download dtc keycodemapdb berkeley-softfloat-3 berkeley-testfloat-3`.
  Then copy the tree and configure with `--disable-download` (`QEMU_OFFLINE=1 scripts/build_qemu.sh`).
- **Network: `-nic none`.** PIMID starts the OS-mode QEMU with `-nic none`: the guest has no network card
  (files reach it in its initramfs or by 9p). Without `-nic none` QEMU adds its default network card, whose option ROM
  (`efi-e1000.rom`) is not installed, and stops with `failed to find romfile "efi-e1000.rom"`.
- **Firmware.** The binary loads four files at start: the BIOS (`bios-256k.bin`), the `-kernel` loader
  (`linuxboot_dma.bin`), the VAPIC option ROM (`kvmvapic.bin`) and the VGA BIOS (`vgabios-stdvga.bin`), 0.3 MB from
  QEMU's `pc-bios/`. QEMU looks for them in `share/qemu` beside the `bin` directory that holds it, so
  `external/qemu-system/` works wherever it is copied, without `-L`; `qemu-system-x86_64 -L help` lists the
  directories it searches. Without them it stops with `could not load PC BIOS 'bios-256k.bin'`.
- **Patch 0009** lets a plugin drive the guest's clock with simulated time: the clock moves only when the plugin
  advances it, and skips ahead to the next timer while every guest CPU is idle. With `PIMID_SYS_VCLOCK` set to any
  value other than an empty one or `0`, the guest's time stamp counter counts that clock, one tick per nanosecond (the
  patch's description has the details); the guest runner sets `PIMID_SYS_VCLOCK=1` unless the environment already
  sets it. Until a plugin takes the clock over, QEMU runs as without the patch.
- **Patch 0010** makes an OS-mode run repeat bit for bit (see
  [Repeatable runs](yaml_reference.md#guest-operating-system-os-os_config)). A plugin that takes the clock over
  owns it from the moment the machine starts or resumes (its value is saved in a snapshot): the main loop never runs
  the guest clock's timers, a guest CPU thread does, after the plugin advances the clock; the time stamp counter a
  CPU reads comes from the plugin (its own simulated time); an interrupt that wakes a halted guest CPU is reported to
  the plugin in the thread that raised it (the wake hook), and the plugin's idle and resume callbacks run without the
  global lock, so a woken CPU waits for its turn before it takes the interrupt. A plugin waiting for a
  CPU's turn can leave the CPU's execution section (`qemu_plugin_pimid_vcpu_park`), so a translation-cache flush, an
  atomic instruction QEMU runs alone or other work that stops every CPU proceeds while CPUs wait; a block whose code
  was flushed meanwhile is left, translated again (with no more instructions than it had) and run before any
  interrupt that arrived meanwhile, as without the flush; a block whose translation overflows the cache keeps its own cflags (an I/O instruction run alone, a
  block left after a flush) for the lookup after the flush, so where the cache fills up does not change what runs.
  A halted CPU runs work queued by another thread without leaving its idle wait. The
  plugin can also stop the machine at a guest-chosen point (a deterministic snapshot), and a stopped machine is saved
  in one pass, so the file does not depend on the host's speed. Interrupts raised outside a guest CPU and work queued
  by another thread are counted. Without a plugin that takes the clock, QEMU runs as with 0009 alone.
- **Patch 0011** adds `pimid-pe`, the PE device a Linux guest drives (`guest/README.md`, "The PE device"): a PCI
  device whose PEs are CPUs the guest does not see (no APIC, not in the ACPI tables), each started by a launch on the
  calling process's page table and timed by the plugin on one of the device's PE cores. `os: linux` adds
  `-device pimid-pe,pes=N` for a configuration with PEs. The patch's description has the registers and the launch
  descriptor. It changes only code of the OS-mode binary: `qemu-x86_64` built with it has the same code and data.
- **Patch 0012** lets the PE device hold up to 1024 contexts (one per PE: each process, or each MPI rank that
  continues on its own PE, has its own), with at most 32 MSI-X vectors that the contexts share; the device's interface
  version is 2. A started PE has AVX enabled as on its launching CPU (before, every AVX instruction on a PE raised an
  invalid-opcode fault, glibc's `memcpy` among them), and the property `unit-pages` gives the device the layout of
  its memory node (PE-local memory). It changes only the device's files; `qemu-x86_64` is unchanged.
- **Patch 0013** adds to `pimid-pe`, in both of its page-fault modes, declared ranges (a launch's PEs reach only
  the memory its descriptor lists; an access outside it is a page fault that ends the launch), the end of a launch at
  its first fault (the other PEs stop; with the timing plugin loaded, the plugin stops each from its own thread at its
  first block of the next phase, so where a PE stops does not depend on host thread timing), and FLUSH (the running PEs drop their translations; the driver's
  MMU notifier uses it). It adds replayable page faults (device property `faults=replay`; the default, `faults=pin`,
  ends a PE at its page fault as in 0011): a PE that faults stalls on the faulting instruction; the device writes a
  record into the context's fault ring in guest memory and raises the context's interrupt; the driver resolves the
  fault and writes REPLAY, and the PE executes the instruction again. `migrate=on_fault` asks the driver to place the
  pages it faults in on the device's memory node. The patch's description has the registers and the record. It
  touches only files of the OS-mode binary.
- There is no patch 0014: the AVX enable of a started PE is part of 0012.
- **Patch 0015** makes the guest's device clocks agree with its time stamp counter: a device register access by a
  guest CPU (a port or memory-mapped read or write: the PIT, the HPET, the ACPI PM timer, the local APIC timer)
  reads the clock at that CPU's own simulated time, the value its time stamp counter reads there. The clock a plugin
  owns moves in steps, and the device counters stood still between steps while the time stamp counter ran on: a
  guest kernel that calibrated its counter against the PIT on a deterministic boot found 932 MHz for 1000, and every
  duration it measured was 7 % long. A timer a CPU arms counts from the time of its write; timers fire as the clock
  passes their deadlines. Without a plugin-owned clock and time source, nothing changes.
- **Patch 0016** adds the PE device's launch models, the device property `launch` (`system.devices[].launch`), which
  a new register reports to the driver. `launch=driver`, the default, is the device of 0011-0013 unchanged: the same
  PCI configuration, registers and saved state. `launch=user_ring` gives each context a command ring in guest memory,
  which the driver sets up, and a doorbell page in a new BAR, which the driver maps into the process: the process
  writes a launch command into the ring and its tail into the doorbell page from user mode, without a system call;
  the device reads the command, starts it as it starts a driver's descriptor, and writes a completion record into the
  ring as the launch ends (`ring-irq=on` also raises the context's interrupt). `launch=resident` is only reported:
  the driver and its library keep one launch running as a resident team of PEs. The patch's description has the
  registers, the command and the record. It changes only the device's files; `qemu-x86_64` is unchanged.

### OpenMP target toolchain

OpenMP `target` programs for OS mode ([openmp_target.md](openmp_target.md)) are built with LLVM 20.1.8 and the OpenMP
offload runtime with PIMID's PE-device plugin:

```bash
guest/omptarget/build_llvm.sh --jobs 32        # clang, lld, libomp, libomptarget into external/llvm
guest/image/build_initramfs.sh                 # with external/llvm: the image gets the target programs and libraries
```

The toolchain is optional: without it the guest image is built as before, without target programs.

### MPICH for OS mode

MPI programs whose ranks are processes of the guest (`os_config.mpi_runtime: mpich`, [os_mode.md](os_mode.md)) are
built with MPICH 4.3.2, which the guest image also carries:

```bash
guest/mpich/build_mpich.sh --jobs 32           # MPICH from its release tarball into external/mpich (about 3 minutes)
guest/image/build_initramfs.sh                 # with external/mpich: the image gets mpiexec, libmpi.so.12 and the _mpich kernels
```

MPICH is optional: without it the image has no MPICH, and MPI programs run with PIMID's MPI library only.

## Guest libraries (since 1.12.135)

In SE mode the program runs under `qemu-x86_64`, which by default gives it the host's own C library, C++
library and OpenMP runtime. Their code runs inside the simulated region, so a host with another
distribution gives other results for the same program (measured: glibc 2.43 instead of 2.39 moved
serial cells by up to 0.25% and small OpenMP cells by tens of percent). PIMID therefore runs every
guest on one pinned copy of these libraries, the Ubuntu 24.04 packages
`libc6 2.39-0ubuntu8.9`, `libstdc++6`, `libgcc-s1` and `libgomp1 14.2.0-4ubuntu2~24.04.1`:

```bash
scripts/fetch_guest_sysroot.sh        # once; CMake runs it at configure time (PIMID_FETCH_GUEST_SYSROOT, default ON)
```

The script downloads the four packages from Launchpad, checks their pinned sha256 sums, and unpacks
them into `guest-sysroot/noble/` (about 13 MB; not tracked by git). At every launch PIMID checks the
libraries a guest loads (`ld.so`, `libc`, `libm`, `libmvec`, `libgcc_s`, `libgomp`, `libstdc++`)
against sizes and hashes compiled into it and passes the directory to QEMU with `-L`: QEMU then
opens a file the guest asks for from this directory when it is there and from the host otherwise,
so the guest sees its usual paths (`/lib/x86_64-linux-gnu/libc.so.6`) and libraries the sysroot
does not hold (a workload's own) still come from the host. The `[guest] launch:` line names the
guest libraries in use.

- No network on the build machine: download the eight `.deb` files elsewhere and run the script with
  `PIMID_GUEST_DEBS=<dir>`.
- A missing sysroot: the run continues on the host's libraries, with a warning.
- A modified sysroot: the run stops (`[guest] FATAL: ... is not PIMID's pinned copy`).
- The sysroot also carries the guest's name-service files (`etc/nsswitch.conf`, `etc/passwd`, `etc/group`;
  (1.12.280)); a sysroot installed before them gets them at its first launch, and copies that differ stop the run.
- The sysroot also carries CPython's load-time libraries (zlib, expat, libffi), the C.UTF-8 locale
  (`usr/lib/locale/C.utf8`, from Ubuntu's `libc-bin`) and empty system Python package directories ((1.12.285)). A sysroot
  installed before them gets the directories at its first launch and a note about the rest: run the script again.
  Copies that differ stop the run.
- A Python guest: name its packages with `workload.env`'s `PYTHONPATH`; the system's package directories look empty
  to it. Its standard library is still the machine's (`/usr/lib/python3.12`): on machines with another Python build,
  unpack that Python into the sysroot too (`usr/lib/python3.12`, with its `__pycache__`), or use the container image.
- `PIMID_GUEST_SYSROOT=<dir>` names another copy (it must pass the same check);
  `PIMID_GUEST_SYSROOT=host` runs on the host's libraries.

## Guest MPI shim

`libpimid_mpi.so`, PIMID's message-passing library, runs inside the guest (the workloads load it in place of
MPICH), so its machine code is part of the program being simulated: compiled by another compiler it gives other
message-passing results (measured: GCC 13.4 instead of 13.3 moved the thread-MPI and co-simulation MPI cells compared).
The tree therefore ships one prebuilt copy, `guest-shim/libpimid_mpi.so`, built with Ubuntu 24.04's g++
`13.3.0-6ubuntu2~24.04.1` and the build's own flags, and the build installs it next to `pimid` instead of
compiling it. Before the first launch PIMID checks the shim the guest will load against
`guest-shim/libpimid_mpi.so.sum` (its size and FNV-1a 64 hash; the file also records its md5, the PIMID version it
carries and the compiler); the `[mpi] guest shim` line reports it.

```bash
scripts/build_guest_shim.sh           # Ubuntu 24.04, g++ 13.3.0: rebuilds guest-shim/libpimid_mpi.so and its .sum
scripts/build_guest_shim.sh --check   # rebuilds in a scratch directory and compares with the tracked copy
```

- The shim carries the PIMID version (its component stamp), so it is rebuilt whenever the version or
  `src/parallel_abstraction/pimid_mpi.cpp` changes; the script refuses any other compiler.
- A different shim: the run stops (`[mpi] FATAL: the guest's MPI shim ... is not PIMID's prebuilt copy`);
  `PIMID_GUEST_SHIM=local` runs it with a warning.
- `-DPIMID_BUILD_GUEST_SHIM=ON` compiles the shim from source instead (development; run with
  `PIMID_GUEST_SHIM=local`).

## Cross-built PE ISA guests

`pim.pe.isa: rv64` ([cores.md](cores.md#pe-instruction-set-pimpeisa)) runs the workload under
`qemu-riscv64` with the same `libzsim_qemu.so` plugin. On Ubuntu 24.04 the cross compiler, the
emulator and the guest are three commands:

```bash
sudo apt install g++-13-riscv64-linux-gnu   # Ubuntu 24.04's cross g++ 13.3, the x86 build's version
scripts/build_qemu.sh user                  # qemu-x86_64 and external/qemu/build-isa/qemu-riscv64
scripts/build_guest_isa.sh rv64             # guest sysroot, MPI shim and kernels, where PIMID looks
```

(1.14.15) `pim.pe.isa: aarch64` uses the same flow with Ubuntu 24.04's aarch64 cross compiler:

```bash
sudo apt install g++-13-aarch64-linux-gnu
scripts/build_qemu.sh user                  # also builds external/qemu/build-isa/qemu-aarch64
scripts/build_guest_isa.sh aarch64          # guest-sysroot/noble-arm64, guest-shim/aarch64 and the kernels
```

`build_qemu.sh user` builds `qemu-x86_64` and, in `external/qemu/build-isa/`, `qemu-riscv64`
and `qemu-aarch64` from the same source and patch set. PIMID looks for the ISA's emulator
there, then in the system's directories (`/usr/bin`, `/usr/local/bin`), then in `PATH`.

`build_guest_isa.sh rv64` installs, by default, where PIMID reads:

- `guest-sysroot/noble-riscv64/`: the guest libraries, the Ubuntu 24.04 packages `libc6
  2.39-0ubuntu8.9`, `libgcc-s1`/`libgomp1`/`libstdc++6` `14.2.0-4ubuntu2~24.04.1`, `zlib1g
  1.3.dfsg-3.1ubuntu2.2`, `libexpat1 2.6.1-2ubuntu0.6` and `libffi8 3.4.6-1build1` for
  `riscv64`, downloaded from Launchpad and checked against the sha256 values in the script. The
  directory is replaced whole on every run, so no file of an earlier set survives. It has no
  C.UTF-8 locale (that comes from `libc-bin`, which this package set does not carry), so the
  guest runs in the C locale.
- `guest-shim/rv64/libpimid_mpi.so` and its `.sum`: the cross-built guest MPI shim.
- `benchmarks/pim_kernels/<kernel>/rv64/<kernel>`, `<kernel>_omp` and `<kernel>_mpi`: the
  kernels, with the flags of the native x86-64 build.

The script holds the pinned package set and its sha256 values for each target; a mismatch stops
it. Without `DEBS` it downloads the seven `.deb` files; `DEBS=<dir>` takes them from a directory
instead (for a machine without network) and checks them against the same values (there is no
sums file to supply). `CXX` names another compiler (default
`riscv64-linux-gnu-g++-13` or `aarch64-linux-gnu-g++-13` from `PATH`); the script accepts only
Ubuntu 24.04's `13.3.0-6ubuntu2~24.04.1`. `OUT=<dir>` writes the older layout, all under one
directory and nothing in the tree: `<dir>/sysroot/`, `<dir>/lib/` and `<dir>/bench/<kernel>/`.

(1.14.15) `build_guest_isa.sh aarch64` installs the same parts for the AArch64 guest:
`guest-sysroot/noble-arm64/` (the same package versions and pinned sha256 values, for
`arm64`), `guest-shim/aarch64/libpimid_mpi.so` and its `.sum`, and
`benchmarks/pim_kernels/<kernel>/aarch64/<kernel>`, `<kernel>_omp` and `<kernel>_mpi`.

```bash
scripts/build_guest_isa.sh rv64                          # install into the tree
OUT=$PWD/isa-guest/rv64 scripts/build_guest_isa.sh rv64  # keep the guest in one directory
scripts/build_guest_isa.sh --check                       # rebuild the shim in a scratch directory and compare
scripts/build_guest_isa.sh --shim-only                   # rebuild and install only the shim and its .sum
```

`--check` compares the rebuilt shim with `guest-shim/rv64/libpimid_mpi.so` by size, FNV-1a 64 and
md5, and exits 1 on a difference. `--shim-only` is for a version change, which changes the
version stamp the shim embeds.

The sysroot is not tracked by git, like the x86 one; the shim is, like the x86 one. At every
launch PIMID checks the libraries the rv64 or aarch64 guest loads against sizes and hashes
compiled into it, and the shim against its `.sum`; a mismatch stops the run with the command that
rebuilds it. The run prints one `[pe] isa: rv64 ...` or `[pe] isa: aarch64 ...` line naming the
emulator, the guest sysroot and the guest MPI shim; an x86-64 run prints nothing new.
`examples/pe_isa_rv64.yaml` and `examples/pe_isa_aarch64.yaml` are small device-scope `gemv_omp`
cells that use these files. A guest kernel (`os: linux`) runs x86-64 only and a non-x86
`pim.pe.isa` there is refused with the key named.

## Build PIMID

```bash
mkdir -p build && cd build
cmake ..
make -j$(nproc)
make -C ../benchmarks all     # build the benchmark suite
```

All bundled models (Ramulator2, CACTI, NVSim, McPAT, Garnet) build
automatically. HDF5 is located via CMake's find_package, so distros shipping
only `libhdf5_serial` work out of the box.

## Run

```bash
./build/pimid --method exec --config examples/tech_DDR4.yaml --no-power
```

Config workload paths resolve relative to the current directory first, then
relative to the PIMID root (the executable's tree or `$PIMID_ROOT`), so the
shipped examples work from any directory.

## Building without root (HPC / cloud)

- User-local tools: `python3 -m pip install --user meson ninja tomli`;
  configure with `-DCMAKE_PREFIX_PATH=$HOME/.local`; run with
  `LD_LIBRARY_PATH=$HOME/.local/lib64:$LD_LIBRARY_PATH`.
- **yaml-cpp is vendored** (via Ramulator's FetchContent). Do not install a
  system/local yaml-cpp -- it creates a duplicate target. If
  `find_package(yaml-cpp)` misses, add `-DCMAKE_CXX_FLAGS="-DHAVE_YAML_CPP"`.
- Missing `libconfig` headers: build it from source into `~/.local`.
- Use a fresh build directory whenever a dependency is added (CMake caches
  negative find results).

## Docker

```bash
docker pull ghcr.io/isaacyhe/pimid:latest                    # also tagged by version, e.g. :<version>
docker run --rm -it ghcr.io/isaacyhe/pimid:latest            # shell at /opt/pimid
docker run --rm ghcr.io/isaacyhe/pimid:latest \
    pimid --method exec --config examples/tech_DDR4.yaml --no-power
docker run --rm ghcr.io/isaacyhe/pimid:latest pimid_smoke            # feature sweep
docker run --rm ghcr.io/isaacyhe/pimid:latest pimid_smoke --repro    # the release's reproduction set
docker run --rm ghcr.io/isaacyhe/pimid:latest pimid-cache list       # the characterization cache warehouse
docker run --rm -v "$PWD:/work" ghcr.io/isaacyhe/pimid:latest \
    pimid-migrate-config --check /work/my_config.yaml                # is an older file in the current shape?
```

The image ships the prebuilt simulator, PIMID's QEMU (11.1.2 with every patch in
`external/qemu-patches/`: `qemu-x86_64`, and `qemu-system-x86_64`, stripped, with its firmware), the guest Linux
of `os: linux` runs (`guest/`: the runner, the default and the trimmed stock 6.8.12 kernel, the busybox root image
and its programs in `guest/out/`), the toolchains that build programs for the guest (the OpenMP target toolchain's
part in `external/llvm/`, MPICH in `external/mpich/`), the plugins, the prebuilt guest MPI shim and the
pinned guest sysroot (both checked before every launch, as in a built tree), the
part records, the examples, the benchmark workloads, the characterization cache
warehouse (it fills at run time; set `PIMID_CACHE_DIR` to keep it outside the
container), and the tools `pimid-cache` and `pimid-migrate-config`. The feature
sweep covers every example family, the co-simulation examples (including the
addressed one), the refusal of multi-node configurations, the tools, the OS-mode QEMU's start
with its firmware and the CLI.

**The image reproduces a built tree bit for bit.** The guest sees one fixed
identity, file block size, stack limit, program path and non-terminal standard
streams whoever runs it and wherever it runs (the launch options in
[architecture.md](architecture.md)), so the image gives the same results as a
tree built from the same release. `pimid_smoke --repro` runs a short reference
set (device serial, OpenMP and message-passing cells; co-simulation and
host-only cells; a non-volatile memory), then three OS-mode cells (a host alone,
the device's memory as a second guest memory node, a launch on the PEs), each
from its own deterministic snapshot; the same set runs from a built tree with
`PIMID_ROOT=<tree>/pimid PIMID_BIN=<tree>/pimid/build/pimid pimid_smoke --repro`,
and the two sets of logs are equal once paths and host timers are set aside. Run
the image as root (the default): the files under `/opt/pimid` are then the
running user's own, as a built tree is for its owner, and a workload of your own
gives the same results when its files belong to the running user.

The image is built from a release tree built on Ubuntu 24.04, the image's base.
`PIMID_SRC_ROOT` names the source root the binaries were built in: they read the
CACTI and NVSim data from it, so the image recreates that path.

## Reproducibility (ASLR)

Since 1.12.62 the guest's addresses do not depend on the host's address-space
layout: the launch reserves the guest address space (see
[Reproducibility](architecture.md#reproducibility)). Measured on 116 cells,
three jobs with ASLR on against three with it off: every cycle count, access
count and power figure of the 107 serial cells was the same. ASLR still
reaches one report line on the host side: the McPAT clock-feasibility line
("N array(s) sized by CACTI for this clock") of the OOO host core follows the
host layout (its power does not). For identical logs keep ASLR off with `setarch`:

```bash
setarch -R ./build/pimid --method exec --config <cfg>
# Docker: the default seccomp profile blocks personality(); add
docker run --security-opt seccomp=unconfined ... setarch -R pimid ...
```

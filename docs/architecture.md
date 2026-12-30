# Architecture

![PIMID system architecture](figures/PIMID_arch.png)

*(Regenerate with `python3 figures/gen_pimid_arch.py` -- PDF for the paper,
PNG for this page.)*

PIMID is an execution-driven, cycle-accurate simulator for Processing-in-Memory
architectures. A workload binary runs in SE mode under QEMU's user-mode
emulator, or in OS mode in a Linux guest under QEMU's system emulator
([modes.md](modes.md)); a TCG plugin (`libzsim_qemu.so`) intercepts every instruction and drives ZSim
microarchitectural models (cores, caches, memory controllers, NoC), which are
backed by Ramulator2, CACTI, NVSim, McPAT, and Garnet.

## Simulation flow (exec mode)

```
workload binary
   `- QEMU (TCG): qemu-x86_64 in SE mode, qemu-system-x86_64 in OS mode
        `- libzsim_qemu.so plugin -- every instruction/memory access
             `- ZSim core model (alu / in_order / ooo / null)
                  `- caches -> PE memory interface
                       |- NoC model (analytical | detailed Garnet)
                       `- memory backend (Ramulator2 / CACTI / NVSim)
```

## Simulation methods

| Method | Description | Requires |
|---|---|---|
| `exec` | Execution-driven cycle-accurate (QEMU + ZSim) | plugin-capable `qemu-x86_64`, workload binary |
| `trace-gen` | Record a trace for later replay: every memory access, every executed basic block (address, count, size, domain), the ROI markers, offload brackets and barriers, plus the blocks' instruction bytes in `<trace>.blocks` (1.11.100) | same as exec |
| `trace` | Replay a recorded trace through the models, without QEMU (1.11.100). Blocks are decoded with the execution path's decoder, and each block's terminator is classified and its outcome fed to the core's predictors as in execution. Every thread is joined to its core, and a phase ends only when every joined core has crossed it (the scheduler barrier's condition, driven by one host thread). `roi_begin` rebases every counter and `roi_end` freezes them; device-domain events run on the device cores; barriers go through the phase barrier; the DRAM controller replay is folded at the end, as in execution. | trace file (+ `.blocks`) |
| `synthetic` | Garnet synthetic traffic injection (no workload at all) | nothing |

## Device runs and co-simulations

The nodes in the configuration decide which kind of run it is (1.12.9; the
`scope` key and the `--scope` flag are retired and dropped with a warning):

- a **device run** -- a system with no hosts: one `system.devices[]` entry, a
  single PIM device with PEs in the memory hierarchy, run on the device path
  ([yaml_reference.md](yaml_reference.md#configuration-shape-1128));
- a **co-simulation** -- a system with `system.hosts[]`: hosts (with caches) +
  devices connected by a system interconnect; supports host->device offload
  ([cosim.md](cosim.md)).

## Two-fabric system view (co-simulation)

A co-simulation system has **two fabrics joined by one bridge**:

```
        host cores                              device PEs
           |                                        |
      host fabric            host<->device       device H-tree
   (analytic ring,          BRIDGE (protocol      (JEDEC-based,
    crossbar or bus)      --  x phy; boundary  --  placement-driven
           |                traffic only)             tree)
       host main memory                          device memory tech
       (replayed DRAM +                          (PE-MI + Garnet)
        host-path adder)
```

- **Device H-tree** -- the device side of DRAM technologies is always a tree
  built from the JEDEC organization ([network.md](network.md)). Every PE
  memory access is priced here (own unit = 0 hops; elsewhere = tree distance).
- **Host fabric** -- analytic: the `ring` (default since 1.12.23, the
  published Nehalem-EX ring), a `crossbar` or a `bus`
  (`system.hosts[].noc.topology`). At 1 core there is no fabric; at
  multi-core it adds the fabric's latency on the host memory path, and the
  host memory is the replayed Ramulator2 controller (an M/D/1 queue only
  before its first epoch, or with `dram_replay: false`). Host core
  loads/stores are priced here (out-of-ROI code, and the whole kernel under
  NO_OFFLOAD baselines); the fabric's power is priced from the data messages
  and hops it measured (1.12.19).
- **Bridge** -- the two-layer (`protocol` x `phy`) join. It carries only
  boundary traffic: launch cmd/ack, Case-1 coherence flush, Case-2 DMA. It is
  where host-core traffic and device-PE traffic meet; neither fabric's ordinary
  traffic crosses it. The device-internal fabric and the host<->device
  interconnect remain two separate Garnet instances; the analytic host tier
  and bridge charges compose over them. See [cosim.md](cosim.md).

## Execution models for parallel workloads

- **OpenMP**: one process; all threads share one simulator instance and one
  Garnet network (real cross-thread contention).
- **MPI**: in the exec method the N ranks are threads of one process
  (thread-MPI, since 1.8.3) with `libpimid_mpi.so` loaded in place of the
  host's MPI library (1.12.122); ranks exchange data through the one-copy
  transport (each rank's endpoint in its PE's memory; no external mpirun) and
  drive one logical Garnet network. The trace
  method runs the ranks as processes that replay one merged record log (see
  [network.md](network.md)).

## Reproducibility

**Given a deterministic instruction stream, the simulator is exact.** Repeated
runs of a single-threaded workload produce bit-identical results -- cycles and
access counts, every digit -- in any job, node or working directory.

**The launch fixes the guest's starting image (since 1.12.62).** QEMU builds
the guest's initial memory image from the host process: where its mappings
go, the environment block and argument strings on its stack, and the 16
`AT_RANDOM` bytes. The simulated address layout follows that image -- which
addresses share a bank, a row, a channel, a cache set -- so a memory-bound
result moves with it while the instruction stream stays the same. Through
1.12.52 all of it followed the host:

- the guest inherited pimid's whole environment (the job id, the working
  directory, the scheduler's variables, the path of the build tree), and its
  startup code walks that environment, so even the number of pre-ROI memory
  accesses changed with it;
- QEMU placed every guest mapping (program, dynamic linker, main stack,
  thread stacks, heap arenas) in the host process's free address space, among
  its own and the plugin's libraries, wherever the host threads' allocations
  of that moment left room. In about 3% of runs a malloc arena of QEMU's RCU
  thread was being created while the plugin loaded, its libraries landed
  128 MiB lower, and the main stack moved (0x7ffff4851000 to 0x7ffff4ce5000 ..
  0x7ffff5d42000); a multi-threaded run's thread stacks and arenas moved in
  most runs;
- `AT_RANDOM` came from the host's random generator.

Measured over six jobs of the same configurations: a serial device cell
spread by up to 4.9% in cycles, and none of 40 single-core host baselines
repeated bit for bit. PIMID now launches QEMU with these options (the SE-mode
emulator's own options):

| option | effect |
|---|---|
| `-B 0 -R 0x8000000000` | The guest address space [64 KiB, 512 GiB) is reserved at guest_base 0 before the program is loaded, and QEMU places every guest mapping in it with its own allocator, which no host thread touches. guest_base stays 0, so a guest address is still the host address. The bound stays below ZSim's shared heap (0xABBA000000). Needs `external/qemu-patches/0002-...` (see [Building](build.md)). |
| `-s 8M` | The main stack is 8 MiB (QEMU's default), whatever the host's stack rlimit. |
| `-seed 0` | `AT_RANDOM` and the guest's `getrandom()` are one fixed sequence (each thread its own, seeded from its creator's at clone). Before 1.12.157 QEMU passed `getrandom()` to the host, so only `AT_RANDOM` was fixed; glibc's malloc stores a `getrandom()` value in every freed chunk, so the heap's contents depended on the host's random source. Since 1.12.157 this needs `external/qemu-patches/0005-...`. |
| `-L <pimid>/guest-sysroot/noble` | The guest's system libraries (C, C++, OpenMP runtime, dynamic linker) come from PIMID's pinned Ubuntu 24.04 copy instead of the host's, so results do not depend on the host's distribution (since 1.12.135; see [Building: guest libraries](build.md#guest-libraries-since-112135)). |
| `-tid-base 10000000` | Every process, thread, process-group and session ID the guest sees is 10000000 + 4194304 + its order of first sight (since 1.12.157; before: the host's plus 10000000), and every such ID the guest passes back (`kill`, `tgkill`, `wait4`, `sched_*`, `/proc/<id>/...` paths, ...) is translated back (since 1.12.124; needs `external/qemu-patches/0003-...`). glibc formats each new thread's ID in decimal when the thread starts (it names the thread's stack mapping), so the host's ID length -- 5 to 7 digits on one cluster, set by how many processes the host had started -- changed every multi-threaded result; the guest's IDs now always have eight digits. glibc also stores the IDs in its thread descriptors and mutex owner words, memory the measured DQ data statistics read, so since 1.12.157 the IDs no longer follow the host's numbering either (patch 0003, second version: a table in memory shared with forked processes; a thread's entry is released when it exits). Not translated: thread IDs the kernel itself writes into priority-inheritance or robust futex words (no shipped workload uses those mutex kinds; glibc, libgomp, libstdc++ and MPICH do not), and IDs inside `/proc/<id>/status` text. |
| `-tsc-step 1001` | The guest's `RDTSC` / `RDTSCP` read a counter that advances by 1001 on every read of the reading thread (a new thread starts from its creator's count) instead of the host's time stamp counter (since 1.12.157; needs `external/qemu-patches/0004-...`). The guest's dynamic linker stores its startup timings in its data, and the lines around them are read and written back inside the ROI, so host time reached the measured DQ data statistics. The step is odd, so the low bits glibc's adaptive mutex takes as its backoff jitter still vary from read to read, and a wait for T ticks ends after T/1001 reads; the shipped guest code reads the counter only there (libgomp and PIMID's MPI shim do not). |
| `-st-blksize 4096` | The guest's `stat`, `fstat`, `newfstatat` and `statx` report a 4096-byte preferred block size instead of the host file system's (needs `external/qemu-patches/0006-...`). glibc sizes a stream's buffer from it (at most 8192 bytes), so the guest's standard output was buffered in 8192 bytes with the log on a parallel file system and in 4096 bytes on a local disk or in a pipe, and multi-threaded and message-passing results followed the file system the log was written to. A terminal as standard output is covered by `-stdio-notty`. |
| `-stdio-notty` | The guest's standard input, output and error are never a terminal: terminal ioctls on them fail with `ENOTTY`, and `fstat`, `newfstatat` and `statx` report a pipe owned by the process's own user and group, with device, inode and times 0 (needs `external/qemu-patches/0007-...`). The rest of a stream's real status stayed in the guest's memory (the stat buffer on the stack), and the lines a rank later read from there carried it into the measured DQ data and wire activity: a terminal belongs to the group tty, a log file to the user's group. glibc tests whether a stream is a terminal (the device and `isatty`) and line-buffers one, so a run started at a terminal did other work around its writes than the same run with its output in a log file. `PIMID_GUEST_TTY=1` (debugging at a terminal) gives the guest the host's streams instead; the run line says so. |
| `-guest-ids 1000:1000` | The guest sees one fixed identity, whoever runs PIMID (needs `external/qemu-patches/0008-...`): `getuid`, `geteuid`, `getresuid` answer 1000, the group calls 1000, `getgroups` the one group 1000; the auxiliary vector carries `AT_UID`..`AT_EGID` 1000 and `AT_SECURE` 0; a file of the user running PIMID is reported owned by 1000:1000 with permissions 0755 (a directory or an executable) or 0644; `uname` reports node `pimid`, release 6.8.0. The guest keeps these values in its memory (the dynamic linker keeps each library's stat), and the measured DQ data and wire activity count every byte of a line it reads: another user's id, or a library installed group-writable, changed results. Files of other owners, root included, are reported as they are. |
| `-rlimit-stack 8388608` | The stack limit the guest reads is 8 MiB (soft; hard unlimited), whatever `ulimit -s` says. glibc sizes every thread's stack from it, so 16 MiB or unlimited moved every multi-threaded result. |
| `-0` / `-execfn /pimid-guest/<program>` | The guest sees its program as `/pimid-guest/` and the program's file name (`argv[0]` and `AT_EXECFN`, which QEMU places on the guest's stack); QEMU still loads it from where it is. The installation path changed every result before. |
| `-tb-size 1024` | QEMU's translation buffer is 1 GiB on every host (QEMU's default is an eighth of the host's memory, at most 1 GiB). |
| `-U` / `-E` | Every variable of pimid's environment is removed and the guest's set is added back in sorted order (since 1.12.64; QEMU writes the strings in its list order, so a string's address follows the strings around it, and the guest's startup scans them). The set is `workload.env`, the variables PIMID sets for the guest (the OpenMP settings below, `LD_BIND_NOW=1`, the MPI shim's), and, from pimid's own environment, only the OpenMP runtime's variables by name (the `OMP_*` variables of OpenMP 5.2 and libgomp's `GOMP_*` ones, with their device suffixes `_ALL`, `_DEV`, `_DEV_<n>`; since 1.12.192 any other `OMP_` or `GOMP_` variable is dropped) and the `PIMID_*` variables the shipped guest code reads. Installation and user values (`PATH`, `LD_LIBRARY_PATH`, `HOME`, `USER`, `LANG`, `LC_*`, `TZ`, path-valued `PIMID_*` such as `PIMID_QEMU`) are not passed; a workload that needs one sets it in `workload.env`. Since 1.12.192 the guest's environment is a fixed image. From the top of the stack: the program's name; the variables of these known names (and the dynamic loader's) in sorted order; filler variables with empty values (`_PIMID_ENV_SLOT_NN...`), so that the other `workload.env` variables and the fillers are always 17 entries with the same number of name characters (glibc's startup reads every name up to its `=`); the padding; the other `workload.env` variables, right above the arguments. Nothing else of the user's environment reaches the guest, and the strings the guest reads keep their addresses whatever the other `workload.env` variables are. A `workload.env` variable is still part of the workload's input: the guest's startup reads it, so adding one, or changing its name or value, can change a result. Up to 16 such variables keep the layout fixed (510 characters of names in all always do); more, or longer names, are passed with a note. An `OMP_` or `GOMP_` variable of pimid's environment that is not one of the OpenMP runtime's is not passed, with a note. `PIMID_GUEST_ENV_PAD` pads the strings QEMU copies to the stack (the program's name, the environment, the arguments) to a multiple of 4096 bytes. A value holding a comma, which QEMU's `-E` cannot carry, is passed in the host's order, with a warning. |
| `-E LD_LIBRARY_PATH=...` | The guest's dynamic linker searches `/lib/x86_64-linux-gnu:/usr/lib/x86_64-linux-gnu:/lib:/usr/lib` (its own default directories) before the host's `/etc/ld.so.cache` (since 1.12.107). The cache lists every library installed on the machine, so its size and order differ between machines, and the lookup over it changed the number of loads the guest's startup made. A library found in these directories is opened by path and the cache is not read. A `workload.env` `LD_LIBRARY_PATH` stays in front of them; a library found in neither is still looked up in the cache. |

**The guest's file status carries no host file state (since 1.12.157).** The answer of a successful
`stat`, `fstat`, `lstat`, `newfstatat` or `statx` held the host file's device, inode and times: the
dynamic linker stats every library it opens and glibc's stdio stats a stream at its first use, and
those buffers stay in memory lines the measured DQ data statistics read later, so the data-pattern
counters followed the host (access times change between two runs; device, inode and change times
differ between two copies of a tree). The ZSim plugin rewrites the answer in the guest's buffer when
the call returns: device 1, inode = the order in which the guest first saw that host file (two names
of one file still compare equal, two files still differ), every time 0, blocks = size / 512 rounded
up, `statx` mount id 0; the status of descriptor 0, 1 or 2 reports size 0 (the standard streams are
the launcher's log files). Type, permissions, links, owner, device number, size and block size stay
the host's (glibc sizes a stream's buffer by the block size, so it is left alone). Trace generation's
own plugin does not rewrite them.

**The guest sees the simulated machine's processors (since 1.12.107).** The
guest's processor queries used to reach the host: glibc and the OpenMP
runtime read `/sys/devices/system/cpu/possible` and `online` and call
`sched_getaffinity`, and with `OMP_PLACES=cores` the runtime reads each
processor's topology files, so the host's processor count sized the runtime's
allocations and startup loops. The ZSim plugin now answers these queries with
processors `0..N-1`, N = the run's simulated cores (one thread per core, one
package): `sched_getaffinity` returns that set, `sched_setaffinity` accepts a
set holding one of them and leaves the host threads unpinned, and other paths
under `/sys/devices/system/cpu/` are not found. Trace generation (`--method trace-gen`, since 1.12.119) answers
them the same way in its own plugin, with N = the configured machine's cores (host cores and device PEs in a
co-simulation, the PEs in a device run), so a recorded trace does not depend on the host either.

So a serial workload's addresses depend on its configuration only -- the
binary, its arguments and the guest variables it is given -- not on the job,
the node or its type (its core count, its installed libraries), the working directory, the installation's paths, the order in which a
script sets its variables, or host address-space randomization. Measured over six jobs on five nodes, each in its
own directory: all 107 serial cells (48 device, 40 single-core host
baselines, 18 PE-type cells, the 1-core DDR5 baseline) repeated bit for bit in
every simulated and priced figure. Two builds can be compared from any two
directories. A variable a workload needs from the shell beyond those passed
goes in `workload.env`. Every run prints the launch it used (`[guest]
launch: ...`).

**The guest reads simulated time ((1.12.275)).** The guest's `clock_gettime`, `gettimeofday` and `time` are answered by
PIMID, not by the host: a fixed epoch plus the calling thread's core clock (its raw cycles at its own rate), never
earlier than that thread's previous read (`CLOCK_REALTIME`, `gettimeofday` and `time` from 2026-01-01T00:00:00Z,
`CLOCK_TAI` 37 s later, the monotonic and boot clocks from 1000 s, the CPU-time clocks from 0; any other clock is the
host's). Before, a program that follows the clock's value (CPython reads it about 400 times while it starts) ran
other instructions in every run. A wait with an absolute deadline on one of these clocks (`FUTEX_WAIT_BITSET` and the
priority-inheritance waits, `futex_waitv`, `clock_nanosleep` with `TIMER_ABSTIME`) waits on the host's clock: for the
call its deadline is moved to the same distance from the host's clock, and the guest's value is put back when the
call returns; ((1.12.280)) so is an absolute deadline armed on a timer of one of these clocks (`timerfd_settime` with
`TFD_TIMER_ABSTIME`, `timer_settime` with `TIMER_ABSTIME`), whose clock PIMID records when the timer is created. A
relative timeout (`poll`, `epoll_wait`, a relative `FUTEX_WAIT`) runs for its length on the host's clock. Files the
guest reads from the machine it runs on (locale data, a language's library directories) are still that machine's;
the container image gives every machine the same ones.

**A timed wait expires on simulated time ((1.12.284)).** The guest's sleeps and waits with a timeout (`nanosleep`,
`clock_nanosleep`, `poll`, `ppoll`, `select`, `pselect6`, `epoll_wait`, `epoll_pwait`, `epoll_pwait2`, `semtimedop`, `FUTEX_WAIT`
and `FUTEX_WAIT_BITSET`) end at the phase that reaches the thread's core clock at the call plus the timeout. The thread
leaves its core at once. At that phase's end the wait is marked expired and the thread's rejoin is counted like that
of a woken thread, so it takes its place in that phase before the next turn runs, and its core's clock resumes at the
deadline (booked as waiting, as a wake; a device element's clock stands still while its thread is out, a host core's
moves to the phase clock as it rejoins); with every thread out, time moves to
the earliest deadline, first for that long on the host's clock (a host process may be what the wait waits for), then
by idle phases. A wake or an event ends the wait as before. An expiring futex wait wakes the other waiters on its word
too: they see a spurious wake, which futex allows. The timeout stays on the host's clock for a call with a signal mask
to apply during the wait, for `rt_sigtimedwait`, `recvmmsg`, `io_getevents`, `mq_timedsend`, `mq_timedreceive`, `futex_waitv`
and the priority-inheritance futex waits, for the timers (`timerfd`, `timer_settime`), for a wait in the message-passing
transport's comm window (it keeps the core), and before a thread has a core or after the ROI. What a wait waits for can
still follow the host: an event from a host process, or an fd event from another simulated thread, ends the wait when
the host delivers it.

**The guest's name-service lookups read PIMID's files ((1.12.280)).** The guest sysroot carries `etc/nsswitch.conf`
(every database from `files`), `etc/passwd` and `etc/group` (root and the guest's identity, 1000:1000), and QEMU opens
them from the sysroot, so a user or group lookup (CPython makes one while it starts) is answered by glibc's built-in
files module. Before, it followed the host's `/etc/nsswitch.conf`: the host's user file, the host's own
`libnss_systemd` and `libnss_sss` modules loaded into the simulated region, the SSSD cache file and a request to the
host's `systemd-userdbd`, whose reply raced a timeout. `scripts/fetch_guest_sysroot.sh` writes the three files; a
sysroot installed before writes them at its first launch; copies that differ stop the run.

**The guest reads no file of the node it runs on ((1.12.285)).** A program that follows what it reads ran other
instructions on another node, and a CPython co-simulation gave another run time on every machine. So:

- `lseek` on the standard streams answers `ESPIPE`, as for the pipes the guest is told they are. It used to answer the
  offset in the launcher's log, which follows everything written there before.
- `getdents64` lists a directory sorted by name, with the guest's inode numbers and offsets that are places in the
  list, not in the host file system's order with its inode numbers and hash offsets. A file status reports a directory
  with size 4096 and two links: its real size follows its file system's history.
- With the pinned sysroot, `/etc/ld.so.preload`, `/etc/ld.so.cache`, `/etc/localtime`,
  `/usr/lib/locale/locale-archive`, `/usr/share/locale/locale.alias` and `/usr/lib/locale/C.UTF-8/` are absent on every
  machine. So a library is looked up in the guest's library path only (name another directory with `workload.env`'s
  `LD_LIBRARY_PATH`) and the guest's time zone is UTC. The C.UTF-8 locale and CPython's load-time libraries (zlib, expat,
  libffi) are the sysroot's; any other library the guest loads from the system directories is still the machine's.
- The system's Python package directories (`/usr/lib/python3/dist-packages`, `/usr/local/lib/python3.12/dist-packages`)
  look empty; a program names its packages with `PYTHONPATH`.

A Python standard library on the machine's disk is still that machine's; the container image gives every machine the
same one.

**The program's command line and environment are part of its input (since 1.12.125, corrected in 1.12.136).**
PIMID passes the program path exactly as it was given -- as the guest's `argv[0]` and as the file name QEMU
records for it -- and the guest's startup reads it, as it reads the other arguments and the guest's environment
variables. A different string length anywhere there -- two spellings of the same file (`/a/b/prog`,
`/a/./b/prog`, `/a/x/../b/prog`), an installation at another path, a guest variable one character longer -- gives
the guest a few more or fewer instructions and memory accesses before the ROI, so the caches and DRAM start the ROI
in a slightly different state. A single-threaded program barely notices: serial device and PE-type cells did not
change at all, 1-core host baselines moved by at most 0.01%. A multi-threaded program amplifies it, because its
threads' order inside the ROI follows their simulated time, which this shifts. Measured on one build and node (base
1.12.130), same program and configuration:

| cell | program path spellings | one guest variable of 1 to 16 characters |
|---|---|---|
| MPI bfs, 16 ranks, host baseline | 101726 / 105865 | 103957 .. 105919 (4%) |
| OpenMP gemv, 16 host cores | 15938 / 15766 | 15868 .. 16027 (1.0%) |
| OpenMP gemv, 16 PEs (device) | 179993 / 179993 | 178759 (0.7%) |

A small cell can move by much more in relative terms. Every one of these runs repeats exactly. Starting the ROI on
a phase boundary does not remove the effect (tested), because the state the pre-ROI work leaves behind still
differs. **Results compare exactly when the program path, its arguments and the guest's environment are the same
strings** -- the `[guest] launch:` line prints the program path and its length.

**A parallel workload is timed by the model.** Its threads are real threads
inside the emulator, but their simulated time does not come from the host's
interleaving. Each core and PE keeps its own clock from its ROI baseline;
every NoC record and DRAM request is stamped on that ROI-relative clock; a
thread woken by another, or taking a lock word another released, moves its
clock to max(own, the waker's or releaser's time) and takes that core's
origin; the core that opens a barrier first moves to the latest arrival at it
(since 1.14.70; before, a barrier opened at the clock of the core whose turn
came last, which need not be the latest one); and at each phase barrier the records are folded at the consistent
cut (the earliest ROI-relative time over the cores still running or waiting).
Accesses are priced from frozen epochs (`simulation.det_epoch_phases`, one phase by default): an
access reads an earlier epoch's per-pair NoC latency and DRAM service latency
by epoch index from its own clock, never a live value (DRAM: its own epoch, since 1.12.145; since 1.12.227 set in cycles, `simulation.dram_epoch_cycles`, 10 000 by default). DRAM is timed this way
only: every Ramulator2-timed memory -- the device's memory interfaces, the
host memory controller, and since 1.12.147 a memory of
type Ramulator such as the `HOST_MC` placement's -- is a replayed controller
charged in the bound phase; no memory controller is timed in the weave phase
(see [memory.md](memory.md)). Message-passing ranks
use the same mechanism and also meet at their rendezvous; on device PEs each rendezvous is settled against the DRAM
replay first ((1.12.216), memory.md). Since 1.12.199 each
rank's ROI starts where it leaves the kernel-entry barrier (the barrier on the
line before rank 0's roi_begin), after the barrier's own cost (its latency and
the barrier primitive): its clock, the clock its records, its rendezvous and
its cut are on, and its statistics all start there, so the startup skew before
the barrier and the barrier itself are outside every rank's ROI, as an MPI
program times a region (a barrier, then the timer); the ROI ends at the last
rank's arrival at the closing barrier. The run time is the
ROI's elapsed wall-clock time, the latest ROI end on the cores' own clocks;
for message-passing ranks that run on the host cores (a no-offload baseline)
it is the global phase clock from the entry barrier's release (the phase in
which its last rank arrives; the clock's resolution is one phase) to the last
rank's arrival at the closing barrier,
the axis their DRAM records are stamped on.
Since 1.12.76 a guest thread's identity is its QEMU vCPU index (the guest's own
thread-creation order), its host/device domain is read by its parent at the
clone, it runs on a fixed home core of its domain (core vcpu mod n, as libgomp
places thread i under `OMP_PROC_BIND=true`; `PIMID_NO_PE_PIN=1` turns this off),
and a futex wait that sleeps leaves its core at once.
Since 1.12.123 the threads of a shared-memory run (serial, OpenMP, co-simulation) also
take their turns in a fixed order, so multi-threaded results are the same in every run:

- One core runs at a time, for a turn of at most 1000 cycles of its own clock, the cores
  in the order of their clocks (the lower core id on a tie), so no thread runs far ahead
  of the threads it has just woken.
- A thread that joins during a turn (woken, created, moved between host and device,
  handed a core) takes its place in that order within the same phase.
- A turn passes on only when every thread it woke, created or moved has joined and every
  thread it put to sleep is queued in the kernel on its futex word (read from /proc, so
  the next turn cannot change the word before the kernel compares it).
- A new thread takes the core (thread id mod n) of its mask, and threads waiting for a
  core are served by phase and thread id. Since 1.12.158 that includes a thread that
  rejoins after a wait while its core runs another thread: it waits in that queue, and
  the queue is served once every join the turn caused has arrived. Before, the threads
  one turn woke took the free and parked cores in the order their host threads arrived,
  so with more threads than cores (the 4-core co-simulation cells run 16) the runs
  differed from program start.
- Since 1.12.161 the order also holds after the ROI's end, until the statistics are
  written: a co-simulation MPI cell's post-ROI collective (its protocol tail) and the
  DRAM replay's last records ran in the host's order.
- Since 1.12.172 a thread's exit is ordered too: at its exit call, in its own turn, its
  core is marked finished for the replays' consistent cut and its ID word is cleared and
  its joiners woken (before, both happened when QEMU tore the host thread down).
- Since 1.12.180 "until the statistics are written" means until the write has ended, not
  until it starts: the master of an OpenMP co-simulation cell returns to the host before
  the write, so the workers its last barrier woke ran during it and moved their PE clocks
  under the write, and a thread whose exit call ends the run left its core before the
  write while the other threads took their turns.

The simulated time still comes from the model; the host decides neither the order in
which threads touch shared state nor which core a thread gets. The cost is host time:
OpenMP device cells take about a fifth longer to simulate.

Since 1.12.126 thread-MPI runs (ranks as threads of one process) are also the same
in every run: the ranks keep the simulator's own order, one rank at a time for a
whole phase in the order of a seeded shuffle drawn at each phase end, and that
order is made repeatable the same way (a rank that joins mid-phase takes its place
by its position in the shuffle; a turn passes on only once the ranks it woke have
joined and the ranks it put to sleep are queued in the kernel; a message wait
leaves the core at once). The ranks' clocks stay where the transport puts them,
so which message a receive takes first and the order of the contention
reservations no longer come from the host. Since 1.12.179 the ranks one turn wakes
together (a barrier's release) take their places in the run list when that turn
settles, all at once and in core order; before, each took its place when its host
thread got there, and that arrangement changed the next phase's shuffle (a co-simulation
MPI cell's post-ROI collective tail followed that arrangement). Process-mode MPI ranks
keep their own ordering.

**Message-passing ranks on device PEs stay within the read lag.** Since 1.12.188 the ranks of a thread-MPI run on
device PEs (co-simulation with offload, or device scope) are kept, at every phase barrier while they are in their
kernels, where each access reads an epoch the consistent cut has passed: an access of epoch k reads epoch k-2 of the
DRAM replay and of the NoC, two phases with one-phase epochs (the defaults: the DRAM epoch is
`simulation.dram_epoch_cycles` long, one phase at the default `simulation.phase_length`). (1) Until every rank has entered its PE and run, every
rank has left the entry barrier (where its ROI starts) and the ROI opener (rank 0) has run its roi_begin, nothing is
folded, and each PE stops one epoch in (the opener runs on to its roi_begin, a rank still leaving the barrier runs
on to its start). (2) Then a PE whose ROI-relative clock is in an epoch past the DRAM cut's
epoch takes the next phase barrier without running, its ROI-relative clock unchanged (an in-order or OOO PE books
the phase as waiting); an unheld PE is at most in the cut's epoch and advances about a phase in a phase, so the
epoch it reads has been folded, and the NoC cut is never below the DRAM cut. (3) The PE that pins the cut is never
held; when the cut is pinned by a rank waiting in a receive from a known source or in a barrier, the ranks it waits
for are not held either and may run past the lag until it resumes (the DRAM replay counts such reads as reads before
the lag). (4) A wait the cut does not see (a lock, a futex wait outside a communication bracket, a receive from any
source) can leave no free rank able to move: a phase with a held PE in which nothing free made progress lifts the
holds until the cut advances. The run log's `[cut-hold]` line counts the held phases, the pinned phases and these
releases. The device-time waits of accesses the DRAM replay does not price (the shared channel's bandwidth wait, an
interface's M/D/1 wait) are keyed on the access's own ROI-relative epoch and are final at the same cut; they were
keyed on the phase in which the simulator ran the access. With `simulation.det_closed_loop` (the default of the
detailed network) the shared channel's wait is not charged: the replay serves those accesses on the channel (1.14.55).
A held phase is simulated time of no core, so the ranks
run as if they had started together on their ROI-relative clocks, and the result no longer follows the order in
which the ranks happened to be simulated.

**Regressions can be gated exactly.** Run the single-threaded build and
require bit-identical output; it costs one run. The settings below keep the
parallel runtime from resizing its team and from spinning at barriers, so
that a waiting thread's time is the model's synchronisation, not host-side
spinning.

## Guest OpenMP runtime settings

PIMID sets four environment variables in the guest before launching a workload.
They are applied to every workload, not only ones declared `openmp`, because
their absence changes results and a workload's declared type is not a reliable
guide to whether it uses OpenMP -- the reference kernels include OpenMP binaries
that no configuration declares. They are inert for a program with no OpenMP
runtime, so applying them unconditionally costs nothing.

| variable | value | why |
|---|---|---|
| `OMP_NUM_THREADS` | PE count (`system.hosts[].num_cores` for a `PIMID_COSIM_NO_OFFLOAD` host baseline, where the host runs the kernel) | Without it libgomp sizes its team from `omp_get_num_procs()`, which in SE mode reports the **host machine's** core count. The team would then depend on which machine the job landed on. |
| `OMP_DYNAMIC` | `FALSE` | Permits the runtime to resize the team at run time. With it enabled the runtime, not the configuration, chooses the team size and therefore the work each thread does. |
| `OMP_WAIT_POLICY` | `PASSIVE` | Threads sleep at a barrier instead of spinning. A spinning thread executes instructions, and the simulator charges cycles for them -- so the reported time would include spinning whose duration the host kernel decides. Barriers are also recognised by their sleeping threads: with spinning ones a barrier opens at the clock of the core that came last in the simulator's order. |
| `GOMP_SPINCOUNT` | `0` | Removes the residual spin before a thread sleeps, for the same reason. |

An explicit `workload.env` entry overrides any of them; PIMID sets them without
overwrite so a deliberate choice always wins.

**These settings change results.** Enabling them on a configuration that
previously ran without moved reported cycles by several percent and memory reads
by a fraction of a percent -- the latter because a dynamically-resized team does
a different amount of work per thread. Numbers produced before and after this change are therefore not
comparable, and a run's provenance should record which behaviour applied.


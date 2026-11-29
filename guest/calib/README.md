# Kernel event-cost calibration (`guest/calib`)

In OS mode (`os: linux`) the simulator adds a fixed number of host-core cycles to some kernel events: system call
entry and exit, exceptions, interrupts, IRET, address-space switches, INVLPG, XSAVE and others (`event_cycles` in
`params/os/default.yaml`). The kernel's own instructions are simulated, but these costs are not. They are microcode,
pipeline serialisation and mitigation sequences. This directory measures them on a real machine and fits them for
the simulator.

| File | What |
|---|---|
| `src/pimid_calib.c` | The microbenchmarks. `make` builds one static binary, `build/pimid-calib`. |
| `run_native.sh` | Records the machine and runs the suite on it, pinned to fixed cores. |
| `run_sim.py` | Runs the same binary in the Linux guest under PIMID. |
| `calib_results.py` | Turns either side's logs into one JSON format. Also prints tables. |
| `fit_profile.py` | Fits the event costs and writes an os record with them. |

## The program

`pimid-calib [--scale native|sim] [--reps N] [--cpus LIST] [--threads LIST] GROUP[,GROUP...]`

| Group | Rows |
|---|---|
| `entry` | `syscall` (getppid), `syscall_ni` (a number no system call has), `sig` (signal to self, handler, return), `yield` and `pipe` (two processes on one CPU), `pipex` (pipe to another CPU) |
| `fault` | `zfault` (read of a new page: the zero page), `fault` (first write), `touch` (mapped page), `cowfault` (copy-on-write), `wpfault` (write-protect fault, page reused) |
| `fork` | `fork_small`, `fork_large`, `exitwait_small`, `exitwait_large` (per-page slopes `forkpage`, `exitwaitpage`) |
| `mm` | `mprot_ro`, `mprot_rw`, `munmap` (per page), `mprot1`, `dontneed1`, `mapunmap1` (one page) |
| `shoot` | the `mm` rows with 1, 3 or 7 threads of the process running on other CPUs: TLB shootdowns |
| `mem`, `memcold` | `rep stosb`, `rep movsb`, `rep movsq` of 4 KB, cached and cold |
| `tlb` | pointer chase over 4 KB pages against the same nodes packed in 1 MB |
| `hw` | `verw`, `iretq`, `xsave`, `xrstor`, `lfence`, locked increment, returns (plain, safe-RET shaped, retpoline), indirect calls |
| `move` | `move_pages` between two NUMA nodes, 1, 32 and 512 pages per call |
| `tick` | the gaps a busy loop sees (timer and other interrupts) |

The program marks its region of interest and brackets every sample with a marker (magic op 3099). The simulator then
prints its kernel-event counters at each marker. Each marker is `xchg %rcx, %rcx`, which does nothing on a real CPU, so
the native run executes the same code. Every marker sits outside the sample's two clock reads.

Natively the core clock is probed before and after each row (a chain of dependent `imul`), so a result also has a
cycle count. With `--scale sim` the operation counts are small enough that a group simulates in minutes.

## Native side

```
make
./run_native.sh OUT [--runs 5]            # in an exclusive job on the machine
python3 calib_results.py native OUT > OUT/results.json
```

`OUT/machine.txt` records the CPU, microcode, kernel, command line, `/sys/devices/system/cpu/vulnerabilities/*`,
governor, turbo, SMT, NUMA layout, idle states and kernel options. Nothing is changed on the machine. The measured
thread runs on a physical core of one last-level-cache domain of the first socket. Helper threads run on the next
cores, and memory is bound to that node. `--clock hold` (the default) keeps every CPU the suite uses at its highest
clock while the suite's tasks run there (a utilization clamp, `pimid-calib --uclamp 1024`, which needs no privilege
and leaves the idle states as they are); `--clock governor` leaves the clock to the frequency governor. The
simulator has no governor, so the rows a profile is fitted on are measured with the clocks held: with the governor's
choice a CPU that mostly waits, such as the far side of `pipex`, can run at its lowest clock after each wake-up.

## Simulated side

```
python3 run_sim.py OUT --cpu-model EPYC-Genoa --cpus 8 --host-preset zen4-epyc-9684x --profile zero
```

Each group is one PIMID run with `os: linux` on the host configuration given (`--config`, default
`examples/host_only_linux.yaml`: a host alone, whose guest has one memory node, the host's own memory). The guest's
snapshot is deterministic (`os_config.snapshot_deterministic: true`, the simulator's default; `--snapshot
deterministic`, the default here): its boot runs under the simulator's clock, so the snapshot and every row are the same
on every host and in every fit. `--snapshot host` takes a host-timed snapshot (`snapshot_deterministic: false`), booted
on QEMU's own clock, whose rows differ from snapshot to snapshot by up to a few percent. `--host-preset NAME` gives that host a named processor
(`params/host/NAME.yaml`: its clock, L3 and caches), the anchor-like host a profile is fitted on. With
`--profile zero` every event cost is 0, which is the base run a fit needs. `--profile FILE` takes the costs from an
os record or a profile. `--os-profile NAME` lets the guest runner price the events with
`params/os/profiles/NAME.yaml`, as `os_config.profile` does. `OUT/results.json` has the native format. For every row
it also gives the simulated cycles and the kernel events per operation, read from the markers.

## Fit

```
python3 fit_profile.py --native NATIVE/results.json [--check OTHER/results.json] --sim SIM/results.json \
    --name genoa --out OUT/genoa.yaml --template ../../params/os/profiles/genoa.yaml
```

For each row, the simulated cycles are the base plus the sum over event classes of count times cost. The base and
the counts come from the simulated run. The costs are fitted by non-negative least squares on the relative error.
The fitted rows are those dominated by kernel entries and exits and context switches: `syscall`, `syscall_ni`, `sig`,
`yield`, `zfault`, `wpfault` and `mprot1`. Every other row is printed as a check, with the cross-check machines beside
it; `pipe` is one of the checks (below).

The wake cost (`event_cycles.wake`, the wake of a halted CPU) is fitted on its own row, `pipex` (a pipe round trip
with the far side on another CPU, both sides halting and being woken), in a closed loop: `--wake-runs` takes the
suite's `entry` rows rerun with a trial wake cost, and the cost is moved until the simulated `pipex` meets the native
one.

Each parameter is pulled weakly toward a prior:
- IRET, XSAVE and the return thunk: native minus simulated, from the `hw` rows (the simulated row without the user-mode instruction cycles its run charged, so the prior is the instruction's cost beyond the core model);
- `cr3_write`: 100 cycles, from the Linux documentation of page-table isolation;
- `interrupt`: 690 cycles, the delivery of a user interrupt as measured on Sapphire Rapids in the xUI paper (ASPLOS 2025).

`--target cycles` (default) compares cycles at the probed native clock; the costs are core cycles and apply at any
host clock. `--out` writes the profile file (`params/os/profiles/NAME.yaml`, from `--template`): it keeps the
template's comments and fields, and adds the fitted `event_cycles` and the facts of the fit.

## What a profile does not close: the pipe row

`pipe` (two processes passing a byte back and forth through a pipe on one CPU) stays 21 % (genoa) and 26 %
(sapphirerapids) below the native time. The difference is kernel work the native machine does and the guest kernel does not do.
Measured with `perf` on an AMD EPYC 9654 under the same Ubuntu 6.8 kernel as the anchors, a native round trip runs
about 30,100 kernel instructions; the guest kernel runs about 10,700. Most of the extra work is in putting a process
to sleep and waking it: without the share of the `yield` row (the same two processes switching without a pipe),
20,400 native instructions against 6,800 in the guest. The native kernel accounts every sleep and wake-up at each
level of the control-group tree the batch system starts the program in (six levels): pressure-stall information and
the scheduler's group scheduling, with memory-cgroup accounting and AppArmor's checks on every read and write on top.
The guest kernel has none of these, and its programs run in the root control group.

This is how the measured machine is configured, not a cost of the processor, and the guest has no event that marks
it: the costs are per kernel event, and `yield`, which takes the same context-switch cost, already fits within 4 %.
So `pipe` is a check row, not fitted: fitting it would raise the context-switch cost of every switch to cover work
that only the native machine's configuration adds.

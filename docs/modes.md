# SE mode and OS mode

PIMID runs a workload in one of two modes. `system.hosts[].os` picks the mode (`--os` overrides it for every host),
and the run log's `Method:` line names it. "Full system" is PIMID's scope, a host and its device, in either mode.

**SE mode** (`os: none`) is syscall emulation: the program runs alone under `qemu-x86_64`, and QEMU and the host's
kernel serve its system calls. PIMID times the program's own instructions; of its system calls it times only the waits
(a thread that blocks until another wakes it) and the clock reads, and the rest of what the host's kernel does for the
program (file I/O, memory mapping, thread creation, signals) takes no simulated time. **OS mode** (`os: linux`) runs
Linux 6.8.12 and the program under `qemu-system-x86_64`, and times the kernel's work like the program's.

| | SE mode (`os: none`) | OS mode (`os: linux`) |
|---|---|---|
| What runs | The program alone, under `qemu-x86_64` | Linux 6.8.12 and the program, under `qemu-system-x86_64` |
| The program's system calls | Served by QEMU and the host's kernel, outside the simulation; only the waits and the clock reads are timed | Served by the guest kernel, timed like the program |
| What is timed | The program's own instructions, PIMID's runtime (scheduling of its threads, message passing, the offload) | Also the kernel: system call entry and exit, page faults, interrupts, context switches, TLB upkeep and shootdowns, the scheduler; kernel event costs from a fitted profile (`params/os/profiles/`) |
| Memory placement | PIMID places the pages (first touch, `system.page_placement`) | The guest kernel places them on its memory nodes: the host's memory, and with a device the device's memory as a node without CPUs |
| The device's PEs | The program's marked regions run on the PEs (co-simulation) | The PEs are a PCI device with a Linux driver (`/dev/pimid0`); a program built with `libpimid`, or with OpenMP `target` regions, launches its regions there, and several processes can share it |
| MPI ranks on the host | Threads of one process (PIMID's MPI library); PIMID's MPI model prices their messages | Threads of one process (PIMID's MPI library, the default), or processes started by MPICH's `mpiexec` in the guest (`os_config.mpi_runtime: mpich`, a program built with MPICH), their shared-memory messages timed as the guest's own execution |
| MPI ranks on the PEs | PIMID's MPI library | PIMID's MPI library and the subset of MPI it implements; MPICH does not run on a PE, which makes no system calls |
| Repeatability | Bit for bit | Bit for bit, the boot too (deterministic snapshots, the default); a multi-CPU or PE result also moves with the guest's initial state, so a paper reports its mean and spread over 5 or more perturbation seeds (`os_config.perturb_seed`) |
| Run time | The ROI's run time on the simulated clocks | The elapsed simulated time from ROI begin to ROI end on the global clock; idle CPUs keep elapsed time |
| Before the ROI (`simulation.pre_roi`, `--pre-roi`) | `fast` (default): `simulation.pre_roi_cpi` cycles per instruction (default 2) and no access timed, the thread order, page placement and the lock model as in a detailed run; `detailed`: simulated from the program's first instruction | Untimed (the guest runs, nothing is simulated), its CPUs one at a time in turns of 1 000 instructions (100 000 while the guest boots without a snapshot; `os_config.untimed_turn_insns`), so threads released just before the ROI do not run part of it untimed |
| State at ROI begin (`simulation.roi_start`, `--roi-start`) | `cold` (default): caches, predictors, prefetchers, DRAM row buffers and controller queues as if nothing had run; `warm`: what the program's run before the ROI left (with `pre_roi: fast`, its fetches, accesses and branches warm the caches and predictors functionally) | `cold` (default): the same set, TLBs included; `warm`: the untimed run's fetches, accesses and branches warm the caches, TLBs and predictors functionally |

**Limits.**
- SE mode runs no host-alone system: a host needs a device (`system.devices[]`). A device alone runs in SE mode.
- OS mode runs no device-only system: it needs a host. A host alone (no device and no `system.memories[]` entry) runs
  in OS mode only, with one guest memory node, the host's memory on its own controller
  (`examples/host_only_linux.yaml`).

**The same kernel in both modes:** [mode_comparison.md](mode_comparison.md) lists what differs between an SE-mode and
an OS-mode run of one configuration, and where each difference shows in the output.

Configuration: [yaml_reference.md](yaml_reference.md#guest-operating-system-os-os_config). The guest, its kernel and
its tools: [guest/README.md](../guest/README.md), and the OS-mode guide [os_mode.md](os_mode.md). Building both QEMUs:
[build.md](build.md).

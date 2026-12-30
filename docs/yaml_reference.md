# PIMID YAML Configuration Reference

Complete reference for all YAML configuration keys supported by PIMID.

## Table of Contents

- [Top-Level Keys](#top-level-keys)
- [Loader Rules](#loader-rules)
- [Workload Configuration](#workload-configuration)
- [PIM Configuration](#pim-configuration)
  - [Processing Elements](#processing-elements-pimpe)
  - [PE Placement](#pe-placement-pimplacement)
  - [PE-to-Memory Mapping](#pe-to-memory-mapping-pimmapping)
  - [Distributed Memory Controllers](#distributed-memory-controllers-pimmc)
- [Core Record Overrides](#core-record-overrides-core)
- [Memory Configuration](#memory-configuration)
  - [Memory Timing Override](#memory-timing-override)
  - [Memory Controller](#memory-controller)
- [Cache Configuration](#cache-configuration)
  - [Cache-Wide Keys](#cache-wide-keys)
  - [CACTI Search](#cacti-search-cachecacti)
- [NoC Configuration](#noc-configuration)
  - [Per-Level Overrides](#per-level-overrides-noclevels)
  - [Bridge Overrides](#bridge-overrides-nocbridges)
- [Simulation Parameters](#simulation-parameters)
- [Synthetic Traffic](#synthetic-traffic-synthetic)
- [Power Analysis](#power-analysis)
  - [McPAT Overrides](#mcpat-overrides)
  - [Host-Device Link](#host-device-link-powerlink-legacy-powerpcie)
- [System Configuration](#system-configuration)
  - [Hosts](#hosts)
  - [Guest Operating System](#guest-operating-system-os-os_config)
  - [Host Memory Path (co-simulation)](#host-memory-path-co-simulation)
  - [Host NoC (co-simulation)](#host-noc-co-simulation)
  - [Separate Host Memory (co-simulation)](#separate-host-memory-co-simulation)
  - [Devices](#devices)
  - [Host-Device Bridge (co-simulation)](#host-device-bridge-co-simulation)
  - [Coherence (co-simulation)](#coherence-co-simulation)
  - [Data placement (co-simulation)](#data-placement-co-simulation)
  - [Kernel Launch (co-simulation)](#kernel-launch-co-simulation)
  - [System Network](#system-network)
  - [Host Block (retired)](#host-block-host-scope-cosim----retired-in-1128)
- [Enumerations](#enumerations)
- [Override Rules](#override-rules)
- [Examples](#examples)

---

## Top-Level Keys

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `scope` | string | retired | Retired (1.12.9): the nodes decide -- `system.hosts[]` present is a co-simulation, none a device run. A `scope:` key, `--scope` and the scope part of `--mode` are dropped with a warning. Through 1.12.8 it chose the path (`device` / `system`; the flat `cosim` spelling was retired in 1.12.8). |
| `method` | string | `"exec"` | Simulation method: `exec` (execution-driven, the default), `trace` (replay a recorded trace; needs `--trace-file`), `trace-gen` (record a trace, no simulation; needs `--trace-file`) or `synthetic` (parametric traffic into Garnet, see [Synthetic Traffic](#synthetic-traffic-synthetic)). CLI `--method` overrides. Any other word is refused (rc 1). |
| `name` | string | `"PIMID_Simulation"` | Configuration name (appears in banner) |
| `description` | string | `""` | Configuration description |

---

## Configuration Shape (1.12.8)

Every hardware block is written under `system:` (everything under system). A device is a `system.devices[]` entry (a memory
with PEs), a memory without PEs a `system.memories[]` entry, a host a
`system.hosts[]` entry. The nodes decide what the run is (1.12.9): a system
with `system.hosts[]` is a co-simulation, one without is a device run. A
device-only run:

```yaml
workload:
  binary: ./my_benchmark
system:
  devices:
    - name: device
      pim:
        pe: { type: alu_core, count: 4 }
        placement: { level: BANK }
        mc: { type: simple }
      memory:
        technology: SRAM
```

The left margin keeps the run's keys: `workload`, `method`, `name`,
`description`, `simulation`, `synthetic`, `power`, `cache.dir` / `mode` /
`enabled` / `cacti` and the `core.*` records. A `pim`, `memory`, `noc` or
`technology` block, a `cache` level or `cache.pg`, a `host` block, or
`power.host_tech_node_nm` / `power.device_tech_node_nm` left at the margin is
dropped before the key schema runs, with one `[config] WARNING` naming every
dropped key; the run continues on the nodes. A file with no device node is
refused, naming `system.devices[]`; a second node in a device run is refused
by name (the device-run model has one memory, the device's). A `scope:`
line is a retired word, dropped with a warning (1.12.9).
In a device run a key the node does not give takes the device-run default
(as the margin form did: a core-type PE's 16 KB L1I and 2 MB L2); in a
co-simulation it takes the node table's default (32/32/256 KB caches,
`alu_core`, 0 PEs, 1000 MHz, `DDR4`).
`scripts/pimid-migrate-config` rewrites a pre-1.12.8 file into this shape,
text-preserving, and checks the rewrite; `--check` reports whether a file is
already in shape. The key tables below describe each block as written in its
node; the device-run-only cache keys (`cache.l2.count`, the `energy_nj` /
`static_power_mw` overrides, `cache.pg`) are accepted in the device node of a
device run and stay refused in a co-simulation node.
A device or a memory may declare its address window and a host or a device
what it may address (1.12.12, the address configuration layer; see Address
map below): optional keys, checked against the node map; without them the
layout is 1.12.10's.

## Loader Rules

These rules hold for every key on this page (1.11.106 unless a release is
named).

**Every key must be one the loader reads.** An unknown top-level section has
been refused since 1.11.76. Since 1.11.106 every nested key is checked as
well: a key the loader does not read is refused at load (rc 2), naming the
key and the nearest accepted key at that place, so a misspelt
`memory.technolgy` no longer runs the SRAM default in silence. The maps whose
contents are the user's own are exempt: `workload.env`,
`system.hosts[].workload.env`, `system.devices[].workload.env`,
`pim.mapping.map`, `pim.mc.groups` and `power.mcpat_overrides` (whose names
are checked separately, see [McPAT Overrides](#mcpat-overrides)). A
`system.hosts[]` node accepts the keys listed under [Hosts](#hosts). A
`system.devices[]` node accepts its node keys and every device key --
each `pim.*`, `memory.*`, `noc.*`, `cache.*`, `core.*` and
`technology.node_nm` key on this page, under the node (1.11.107, one
vocabulary; see [Devices](#devices) for what the system model does with each).

**A word is one YAML scalar.** Every string knob refuses a map, a sequence or
an empty value where a word is expected, naming the key path (rc 2). yaml-cpp
used to turn the first two into the key's default and the third into the word
`null`, in silence. Numbers and booleans have refused a value of the wrong
type since 1.11.90; a boolean also accepts `0` and `1`.

**One name per quantity.** Where one quantity has two names, giving both
refuses (rc 2), naming both; the later one used to win in silence. The pairs:

- `power.temperature_k` / `power.temperature_c`
- `technology.node_nm` / `system.tech_node_nm` / `power.tech_node_nm` (any two of the three)
- `pim.pe.core_type` / `pim.pe.type`
- `pim.pe.placement` / `pim.placement`
- `noc.virtual_channels_per_vn` / `noc.vcs_per_vnet`
- `memory.timing.read_latency_ns` / `memory.timing.subarray_read_ns`, and `memory.timing.write_latency_ns` / `memory.timing.subarray_write_ns`
- `noc.bridges` / `noc.gateways`
- `power.link` / `power.pcie`
- inside a `system.devices[]` node, each flat node key and the device key
  it aliases, and the pairs above that are device keys (1.11.107; the
  list is under [Devices](#devices))

The L0 words follow the same rule since 1.11.74: one of
`memory.subarrays_per_bank` / `subbanks_per_bank` / `mats_per_bank`, and one
of `noc.levels.subarray` / `subbank` / `mat`.

**A closed vocabulary refuses an unknown word.** Each row below lists the
words its key accepts; any other word is refused at load (rc 2 unless the row
says otherwise) instead of being replaced by a default.

---

## Workload Configuration

```yaml
workload:
  binary: ./path/to/binary
  args: ["--size", "1024", "--threads", "4"]
  env:
    OMP_NUM_THREADS: "4"
    LD_PRELOAD: "/path/to/lib.so"
  type: serial
  mpi_ranks: 4
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `workload.binary` | string | `""` | Path to workload binary. CLI `--workload` overrides this. |
| `workload.args` | list | `[]` | Command-line arguments (YAML list of strings). CLI `--workload` args override. |
| `workload.env` | map | `{}` | Environment variables injected into the workload process. In a co-simulation a node's own `workload.env` joins this map (see [Hosts](#hosts)). |
| `workload.type` | string | `"serial"` | Workload type: `serial`, `openmp`, or `mpi`. |
| `workload.mpi_image_data` | string | `"per_rank"` | Since (1.12.281). Message passing with more than one rank on the device's elements (thread-MPI: the ranks are threads of one process): where the program's own data lives -- every loaded object's segments (code, read-only data, data, bss) and argv / envp / auxv. `per_rank`: a rank's accesses to it are placed in its own element's memory, as each process of a multi-process program (or each PIM core with its own memory) holds its own copy. `shared`: one copy, where its first toucher placed it, so every other rank's access crosses the in-memory network: the behaviour of the releases before (1.12.281), which it reproduces. The MPI library's transport memory is never priced either way; host cores (message-passing host baselines) and runs with one rank are unaffected. Any other value stops the run (rc 1). |
| `workload.mpi_ranks` | int | `0` | Number of MPI ranks. 0 = auto (defaults to `pim.pe.count`; `system.hosts[].num_cores` for a `PIMID_COSIM_NO_OFFLOAD` host baseline, where the host runs the kernel). CLI `--mpi-ranks` overrides. |
| `workload.mpich_path` | string | - | Deprecated and ignored, with a warning: PIMID no longer uses `mpirun`. The command-line flag `--mpich-path <dir>` is the same: accepted and ignored with a warning. |

**The guest's environment is set by the launch (since 1.12.64).** The guest gets
`workload.env`, the OpenMP settings PIMID adds, and from pimid's own environment
only the OpenMP runtime's variables by name (the `OMP_*` variables of OpenMP 5.2 and
libgomp's `GOMP_*` ones, with their device suffixes) and the `PIMID_*` variables the
shipped guest code reads.
Nothing else of the user's environment reaches the guest (since 1.12.192 an `OMP_` or
`GOMP_` name that is not the OpenMP runtime's is dropped, with a note); a workload that needs
another variable sets it in `workload.env`. Since 1.12.192 the guest's environment is a
fixed image: the variables of known names first, filler variables with empty values
that keep the number of entries and of name characters the same, the padding, then
the other `workload.env` variables, so the strings the guest reads keep their
addresses. A `workload.env` variable is part of the workload's input: the guest's
startup reads it, so adding one, or changing its name or value, can change a result.
Up to 16 such variables keep the layout fixed (510 characters of names in all always
do); more, or longer names, are passed with a note. `PATH`, `LD_LIBRARY_PATH`, `HOME`,
`LANG` and the other
installation and user values are not passed: a workload that needs one (a guest
library outside the system paths, say) sets it in `workload.env`. A dynamic-loader
variable of `workload.env` (`LD_*`) reaches the guest only, never the emulator
itself (since 1.12.120). The guest's
`LD_LIBRARY_PATH` always ends with the system library directories
(`/lib/x86_64-linux-gnu:/usr/lib/x86_64-linux-gnu:/lib:/usr/lib`, since 1.12.107), so
its libraries are not looked up in the host's loader cache. The strings on
the guest's stack are padded to a fixed size, its `AT_RANDOM` bytes are seeded,
and its address space is reserved by the launch, so a serial result does not
depend on the job, the node, the working directory, the installation's paths or
the order of the launching script's variables: repeated runs are bit-identical.
See [Reproducibility](architecture.md#reproducibility).

---

## PIM Configuration

Written in the node (`system.devices[]`, for a memory without PEs `system.memories[]`
where the block applies) since 1.12.8; a block at the left margin is ignored with a
warning (see [Configuration Shape](#configuration-shape-1128)).

### Processing Elements (`pim.pe`)

```yaml
pim:
  pe:
    type: alu_core
    count: 8
    frequency_mhz: 1000
    compute_factor: 1.0
    access_factor: 1.0
    throughput_factor: 1.0
    operand_width: 32
    energy_factor: 1.0
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `pim.pe.type` | string | `"in_order_core"` | PE core type. See [PE Types](#pe-types). |
| `pim.pe.core_type` | string | - | Alias for `pim.pe.type`; giving both is refused (1.11.106). |
| `pim.pe.isa` | string | `"x86_64"` | The run's PE instruction set (1.14.14): `x86_64`, `rv64` or `aarch64`. One guest process runs in SE mode, so its host threads and its PE threads share the ISA; a device node may give the key, but every node and the top level must agree. (1.14.15) All three values are accepted in SE mode; a guest kernel (`os: linux`) runs `x86_64` only and refuses a non-x86 value, naming this key. `rv64` needs the cross-built guest (`scripts/build_guest_isa.sh rv64`) and `qemu-riscv64`; `aarch64` needs `scripts/build_guest_isa.sh aarch64` and `qemu-aarch64`. Env `PIMID_PE_ISA` overrides the YAML value. See [cores.md](cores.md#pe-instruction-set-pimpeisa). |
| `pim.pe.isa_profile` | string or map | the ISA's file | (1.14.16) Replaces the run's micro-op profile: a scalar names a file under `params/isa/` (with or without `.yaml`); a map may give `file:` and/or `in_order:` and `ooo:` entries. An entry is a class name (`ALU`, `FADDD`, `FDIVS`, `LOAD`, ...) with any of `latency`, `ports` (`[p0, p1]` or `p0,p1`), `occupancy`, `acc`; fields not given keep the base entry. The profile is one for the run: the key may be given at the top level (device scope) or on a node (system scope), and every node shares the resolution. See [cores.md](cores.md#per-isa-micro-op-profiles) and [below](#pimpeisa_profile). |
| `pim.pe.count` | int | `4` | Number of processing elements. |
| `pim.pe.frequency_mhz` | int | `2000` | PE clock frequency in MHz. Overrides `system.frequency_mhz`. `noc.clock_mhz`, when given, overrides both. |
| `pim.pe.pg` | bool | `false` | Power-gate the PE cores and their private caches over their measured idle residency. The shared L2/L3 gate with them unless `cache.pg: false`. |
| `pim.pe.fp_emulation_cycles` | int | `0` | Cycles charged per floating-point-class instruction when `floating_point: false` (software emulation). `0` charges nothing; the run then reports how many FP instructions executed uncharged. A non-negative integer. |
| `pim.pe.arch_int_regs` | int | `16` | Architectural integer registers the power model prices (McPAT's register file). Default 16, the simulated x86-64 guest's count (since 1.11.97; it was 32). The timing model executes x86-64 whatever the value; a set value is printed as the user's. Must be >= 1. In a co-simulation it prices every host -- the host node on the per-node path (since 1.11.94) and the host of the `trace` method's power path (since 1.12.2; McPAT's built-in 32 before) -- and it is the default of every device node, which may set its own (`system.devices[].pim.pe.arch_int_regs`, 1.11.107); the device's own value prices it on both power paths (the `trace` path since 1.12.2, with the node's `lanes`, `imem_bytes` and `operand_width`). |
| `pim.pe.arch_fp_regs` | int | `16` | Architectural floating-point registers the power model prices; as `arch_int_regs`. |
| `pim.pe.element_bits` | int | - | Withdrawn: refused (rc 1). The element's datapath width is `pim.pe.operand_width`, which the timing model reads; a second name let the two halves disagree. |

### pim.pe.isa_profile

(1.14.16) The run's micro-op profile: one table per ISA and core model in
`params/isa/<isa>.yaml` (`in_order:` and `ooo:`). Each entry gives a class's
`latency` (cycles), `ports` (a list of `p0`..`p31`, or a comma-separated
string), `occupancy` (cycles a non-pipelined unit stays busy; default 0) and
`acc` (FMA accumulate-forwarding latency; default 0). A class the table does
not list takes its `GENERIC` entry. The 32-bit mask holds the Cortex-X925's
23 issue pipelines (p0..p22), Golden Cove's 12 ports (p0..p11) and Skymont's
31 ports (p0..p30).

(1.14.17) A model map may also state its documented micro-op rules as
`micro_fusion: true|false` (a load+op pair is one front-end micro-op and two
scheduler entries) and `macro_fusion: true|false` (a flag-setting instruction
and the following Jcc are one micro-op). Both default false: a profile that
does not state a rule does not get it. The rules themselves are implemented
in the x86-64 decoder; the two model-level keys travel with the table.

A profile gives a reference core's instruction timings only. Core size --
issue width, ROB and queue sizes, fetch width, branch predictor, caches --
is the run's configuration on every ISA. The AArch64 out-of-order timings
are the Cortex-X925 guide's; the AArch64 in-order
timings the Cortex-A520 guide's; the rv64 timings the
SiFive P550 and SpacemiT X60 sources named in
[cores.md](cores.md#per-isa-micro-op-profiles); the x86-64 out-of-order
timings Golden Cove's and the x86-64 in-order timings Skymont's, with the
documents, published measurements and the Sapphire Rapids system
measurement named in [cores.md](cores.md#x86-64-golden-cove-out-of-order-and-skymont-in-order).
`params/isa/x86_64_generic.yaml` holds the 1.14.16 table for a run that
must reproduce that release's x86-64 results. The microbenchmarks verify
per-instruction timings, not whole-kernel run time against a chip.

The key replaces the whole file when
given as a string, or single entries when given as a map:

```yaml
pim:
  pe:
    isa_profile:
      file: my-aarch64.yaml          # optional: whole file under params/isa/
      in_order:
        FMAD: {latency: 9}           # one entry; other fields keep the base
      ooo:
        FADDD: {latency: 6, ports: [p6, p7]}
```

The key is run-wide; device scope gives it at the top level and system scope on a device/host node. (1.14.17) All
three ISAs read their profile per micro-op class; an x86-64 run with no key
uses `params/isa/x86_64.yaml` (Golden Cove out-of-order, Skymont in-order).
The `micro_fusion`/`macro_fusion` keys are properties of the profile file's
model maps; the per-entry override map accepts `latency`, `ports`,
`occupancy` and `acc` only.

(1.14.20) An x86-64 model map also holds `fence_cycles`, the residual cost in
cycles (0..65535, default 0) of each explicit fence, flush or microcoded state
instruction beyond what the core model's own waits produce: `lfence`, `mfence`,
`sfence`, `clflush`, `clflushopt`, `clwb`, `xsave` (XSAVE, XSAVEOPT, FXSAVE) and
`xrstor` (XRSTOR, FXRSTOR). A run sets single kinds in the same map as the
class entries:

```yaml
pim:
  pe:
    isa_profile:
      ooo:
        fence_cycles: {mfence: 33}
```

What each core model does with the kinds is in
[cores.md](cores.md#x86-64-fences-flushes-and-the-0f-ae-group).

**ALU Scaling Factors** (only meaningful for `alu_core`):

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `pim.pe.compute_factor` | double | `1.0` | Cycles-per-instruction multiplier. Higher = slower compute. |
| `pim.pe.access_factor` | double | `1.0` | Cycles per load/store. `0.0` = free local access (PUM). |
| `pim.pe.throughput_factor` | double | `1.0` | Parallelism divider on instruction count. |
| `pim.pe.bit_serial` | bool | `false` | Datapath model. `false` = bit-parallel (operand width has no cycle cost). `true` = bit-serial PUM (compute cost proportional to `operand_width`). |
| `pim.pe.operand_width` | int | `32` | Datapath width in bits, used by both halves of the model. Timing: with `bit_serial: true` compute cost scales linearly with width (a W-bit op = W bit-steps); with `bit_serial: false` it has no cycle cost, except under `pim.pe.compute_unit.model: class` (1.14.20), where the unit is `operand_width x lanes` bits wide and a vector operation wider than that takes several passes. Power/area: always sizes the register files, queue entries and result buses. The power model quantises to 32-bit granularity, so a narrower element is priced as 32-bit and says so. |
| `pim.pe.energy_factor` | double | `1.0` | Per-op energy scale factor (reporting only, does not affect timing). |
| `pim.pe.compute_unit.model` | string | `uniform` | (1.14.20) The compute unit's cost model. `uniform`: every instruction costs `compute_factor / throughput_factor` cycles. `class`: each instruction costs `passes x cycles` of its class (`int_alu`, `int_mul`, `int_div`, `fp_add`, `fp_mul`, `fp_fma`, `fp_div`, `shuffle`, `convert`, `move`, `branch`, `other`), a V-bit vector operation taking `ceil(V / W)` passes on a W-bit unit and a scalar one pass; W = `pim.pe.operand_width x pim.pe.lanes`. Needs `pim.pe.type: alu_core`, `pim.pe.isa: x86_64` and `bit_serial: false`. See [cores.md](cores.md#class-aware-cost-pimpecompute_unit-11421). |
| `pim.pe.compute_unit.preset` | string | `unit` | (1.14.20) The per-class cycles per pass: a file under `params/compute_unit/` (without `.yaml`). `unit` costs every class at one cycle (not a published unit); no published unit's table is shipped ([sources.md](sources.md#compute-unit-class-model-11421)). Refused without `model: class`. |
| `pim.pe.compute_unit.cycles.<class>` | double | the preset's | (1.14.20) Overrides one class's cycles per pass (0 to 1000000), by class name; an unknown class is refused. Refused without `model: class`. |
| `pim.pe.translation.enabled` | bool | required | (1.14.21) PE-side address translation in SE mode, `pim.pe.type: alu_core` only ([translation.md](translation.md)): each load and store of the PE goes through a data TLB, and a miss walks x86-64 page tables through the PE's own memory interface. The block's one required key. `false` with any other key of the block is refused, as is the block with another PE type or with `os: linux`. Without the block nothing changes: the run is bit-identical to one without the feature. |
| `pim.pe.translation.preset` | string | `pe_default` | (1.14.21) The values the keys below replace: a file under `params/translation/` (without `.yaml`). `pe_default`: a 64-entry 4-way data TLB, walk caches of 2 / 4 / 32 entries, the tables' pages spread over every unit. `pim_highend`: the same with a 1,024-entry 8-way second-level TLB of 10 cycles. A missing preset is refused. The sources of the values are in the files' comments and in [sources.md](sources.md#pe-address-translation-11423). |
| `pim.pe.translation.tlb.l1_sets` | int | `16` | (1.14.21) Sets of the first-level data TLB: a power of two, 1 to 65536 (1 = fully associative). The set of a page is its number modulo the sets. |
| `pim.pe.translation.tlb.l1_ways` | int | `4` | (1.14.21) Ways of the first-level data TLB, 1 to 128; least recently used replaced. |
| `pim.pe.translation.tlb.l1_hit_cycles` | int | `1` | (1.14.21) PE cycles of a first-level lookup, in series with the access (0 to 1000). |
| `pim.pe.translation.tlb.l2_sets` | int | `0` | (1.14.21) Sets of the second-level data TLB (a power of two). `l2_sets` and `l2_ways` are both 0 (no second level) or both set; one without the other is refused. |
| `pim.pe.translation.tlb.l2_ways` | int | `0` | (1.14.21) Ways of the second-level data TLB, 1 to 128 when it exists. |
| `pim.pe.translation.tlb.l2_hit_cycles` | int | `0` | (1.14.21) PE cycles a first-level miss adds for the second-level lookup, whether it hits or not (0 to 1000). |
| `pim.pe.translation.pwc.pml4` | int | `2` | (1.14.21) Entries of the walk cache of level-4 (PML4) entries, fully associative, least recently used; 0 = none (0 to 1024). |
| `pim.pe.translation.pwc.pdpt` | int | `4` | (1.14.21) Entries of the walk cache of level-3 (PDPT) entries; 0 = none. |
| `pim.pe.translation.pwc.pd` | int | `32` | (1.14.21) Entries of the walk cache of level-2 (page directory) entries; 0 = none. The longest prefix the three hold decides which levels a walk skips; the leaf is always read. |
| `pim.pe.translation.pwc.hit_cycles` | int | `1` | (1.14.21) PE cycles of a walk's lookup of its walk caches, once per walk (0 to 1000). |
| `pim.pe.translation.walk.model` | string | `levels` | (1.14.21) The walk: one dependent read through the PE's memory interface for each level the walk caches miss. The only value. |
| `pim.pe.translation.walk.ad_writes` | bool | `true` | (1.14.21) Write the accessed bit to the leaf entry on a page's first access and the dirty bit on its first store (a page-table write through the memory interface, tracked per PE). `false`: no write, the bits are not modelled. |
| `pim.pe.translation.walk.pte_cached` | bool | `false` | (1.14.21) `true` is refused: a PE has no data cache, so its page-table reads go to the memory. |
| `pim.pe.translation.page_table` | string | `interleaved` | (1.14.21) Where the table pages are: `interleaved` (spread page by page over all units), `local` (in the unit the walking PE is attached to: no walk crosses the network) or `central` (all in `central_unit`). Not a first-touch claim: a function of the address and the PE. |
| `pim.pe.translation.central_unit` | int | `0` | (1.14.21) The unit that holds every table page with `page_table: central` (0 to 16777216, taken modulo the units); refused with another placement. |
| `pim.pe.translation.page_size` | string | `4k` | (1.14.21) The only page size; `2m` is refused. |
| `pim.pe.translation.faults` | string | `pin` | (1.14.21) `pin`: every page is present. `replay`: a PE's first touch of a page no element has touched walks, waits `report_ns + service_ns + replay_ns` and walks again. `replay` needs `fault_config.service_ns`. |
| `pim.pe.translation.fault_config.report_ns` | double | `0` | (1.14.21) ns the PE waits to report a fault (0 to 10000000); refused with `faults: pin`. |
| `pim.pe.translation.fault_config.service_ns` | double | none | (1.14.21) ns the fault takes to be serviced. No default: SE mode has no kernel to time, so the figure is the run's own, with its source. Required with `faults: replay`. |
| `pim.pe.translation.fault_config.replay_ns` | double | `0` | (1.14.21) ns between the service and the replay of the access (0 to 10000000). |
| `pim.pe.pum.model` | string | `auto` | (1.14.19) PuM cost model: `auto` = `command` on a PuM design point (alu_core, SUBARRAY/BANK placement, `access_factor: 0.0`, DRAM), `factor` elsewhere; `command` forces the command model and is refused on a cell that is not a PuM design point; `factor` forces the factor model. See [pum.md](pum.md). |
| `pim.pe.pum.lisa` | bool | `false` | (1.14.19) Use the LISA row-buffer-move copy path for misaligned operands or operands in another subarray of the same bank at any placement level (148.5 ns per 8 KB per hop, [L] Table 1 p.3); cross-bank operands and transpositions use the controller copy path. |
| `pim.pe.pum.subarrays` | string | `serial` | (1.14.19) The unit of PuM occupancy: `serial` = the bank (subarrays of one bank serialize); `parallel` = the subarray (a part with per-subarray row-address latches, [K]): operations in different subarrays of one bank overlap, an ordinary access to another subarray proceeds while PuM runs, and one in the busy subarray waits. `parallel` is refused unless the command model is in effect. See [pum.md](pum.md). |
| `pim.pe.pum.tfaw_mode` | string | `weighted` | (1.14.19) tFAW accounting of a PuM primitive: `weighted` = `1 + k*(W-1)` tokens, `per_primitive` = 1, `per_wordline` = W, `exempt` = none (sweep only). |
| `pim.pe.pum.tfaw_k` | double | `0.22` | (1.14.19) k in the weighted tFAW token count: the extra activation per additional wordline, [A] Sec. 7 p.27. Accepted range 0..4. |
| `pim.pe.pum.require_alloc` | bool | `true` | (1.14.19) Refuse a PuM operand outside an arena registered by `pimid_pum_alloc`. |
| `pim.pe.pum.emu_max_insns` | int | `16000000` | (1.14.19) Bookkeeping limit for the untimed fallback window. |
| `pim.pe.pum.infer` | string | `off` | (1.14.21) `warn` reports, at the ROI end, the loops of an unmodified kernel that a PuM operation could have served (a copy or fill, a bitwise operation, an integer operation), with their operands' mapping, the API call that would replace them and a command estimate from this model's own primitive costs. It only observes: no timing, counter or power changes, and `off` runs none of its code. `alu_core` PEs, user mode. See [pum.md](pum.md) "Inference". |

(1.14.19) With `model: command` a PuM operation is one replay record at the
calling PE's stamp and epoch, released in stamp order. Under the default
`subarrays: serial`, it is served from a per-bank PuM queue: a primitive waits
for the bank's earlier accepted ordinary requests, ordinary requests to that
bank that arrive later wait in a per-bank queue (not in a channel door), an open
row is closed with one PRE, and the bank node's command-ready clocks are raised
for the primitive's end while its first activation enters the node's timing
history. Under `subarrays: parallel`, the occupancy unit is the subarray (or the
subarray span of a LISA operation), with per-subarray controller holds and rank
and bank-group timing only, leaving other subarrays and their open rows
untouched. Other banks are unaffected apart from the window and tRRD. The
activation ledger lives at
the node the part's spec places nFAW at (rank, pseudo-channel or chip-rank
under the chip split): an ordinary ACT enters 1.000 at the clock the
controller issues it, a PuM primitive its weighted tokens, and neither side
can push the four-token window past 4.000. tRRD spaces each side from the
other at the spec's nRRD_S/nRRD_L. PuM operations from several PEs overlap
when their banks differ and serialize on one bank or in one window. The
calling PE is charged the uncontended command time plus the interface's
measured PuM wait of the previous epoch; measured minus charged settles through
the same closed loop as its ordinary blocking accesses. The untimed fallback
window of `pimid_pum_op` is per thread, and the fallback's blocks are neither
charged nor counted.
| `pim.pe.lanes` | int | `1` | Datapath replication. `1` = scalar, `W` = W-wide. Sizes the arithmetic units, register file and result bus in the power/area model. It does not speed the element up on its own under the uniform cost -- that timing model expresses width through `throughput_factor`, so set both (under `pim.pe.compute_unit.model: class`, 1.14.21, `lanes` widens the unit's passes and `throughput_factor` is left at 1). Declaring lanes without throughput_factor warns, since the result is an element that pays for W lanes and runs like one. |
| `pim.pe.floating_point` | bool | `true` | Whether the element has a floating-point unit. Default true because three of the five kernels are FP32. Warns when false: this removes the unit from the power description only -- the timing model never sees an opcode, so it will not charge software emulation. Accurate for an integer kernel, not for a floating-point one. |
| `pim.pe.imem_bytes` | int | `4096` | Size of the element's resident instruction memory. Spans a command-driven in-bank engine (hundreds of bytes) to a programmable near-bank one (kilobytes); minimum 64. This is the axis that decides which kernels fit on an element. |
| `pim.pe.spm_bytes` | int | `8192` | Size of the compute unit's data scratchpad (since 1.12.18; 8192 since 1.13.2, 4096 before: the default stack share of `spm_stack_bytes` and the kernel's 4096 bytes of earlier releases): a private RAM beside the datapath that the kernel fills and drains a block at a time, as UPMEM's WRAM (64 KB) or an HBM-PIM register file. A power of two of at least 128 bytes (16 rows of its 64-bit word; CACTI builds no array below 16 rows), or `0` for none; anything else is refused. Its access time and energy come from CACTI at the PE's logic node (a plain RAM with a 64-bit word: no tags, no miss path). It belongs to the compute unit (`alu_core`); giving it to an in-order or out-of-order PE, which has an L1 data cache instead, is refused. Nothing enters it by itself -- see [the scratchpad section of benchmarks.md](benchmarks.md#the-pe-scratchpad). |
| `pim.pe.spm_staging` | string | `dma` | Who moves the scratchpad's blocks (since 1.12.18). `dma`: a DMA engine on each PE issues the block's lines through the PE's own memory path in address order, at the path's bandwidth; the PE waits and executes no copy instructions. The engine is priced from McPAT's own models (a one-line buffer, its three 64-bit counter registers and one adder). `core`: the PE copies the block with its own 8-byte loads and stores, each one priced. |
| `pim.pe.mpi_copy` | string | `auto` | How a PE copies a message of the one-copy MPI transport (since 1.13.2; [cosim.md](cosim.md#mpi-semantics)). `engine`: its message engine writes the message's header and FIN lines and makes the copy, one command each; the engine is the scratchpad's DMA engine moving memory to memory, priced as such (no hardware beyond it: a line buffer, its counters and one adder; its lines count as DMA lines in the power report), and each of its lines is the PE's memory access. `pe`: the MPI library's fixed 8-byte-word copy loop, executed by the PE, each load and store priced. `auto`: `engine` where the PE has the engine (a compute unit, `alu_core`, with `spm_bytes` > 0 and `spm_staging: dma`), else `pe`. `engine` without the engine is refused. |
| `pim.pe.stack` | string | `auto` | Where the compute unit's own stack lives (since 1.12.18). `auto` (the default since 1.13.2): in the scratchpad when the PE has one that holds `spm_stack_bytes` and leaves the kernel at least 128 bytes, else in the PE's DRAM (`spm_bytes: 0`, or a scratchpad too small for the share); the run log says which (`[config] pim.pe.stack: auto: ...`). `dram`: in the PE's own DRAM, as from 1.12.18 to 1.13.1; every stack access, a compiler's register spill included, is a memory access, and since the PE has no cache, a kernel's run time then depends on where each thread's stack starts within a DRAM row: a change of 64 bytes in a library's thread-local storage alone moved BFS on 16 HBM3 bank PEs by up to +6.4 % (13 of the 16 positions within a 1 KB row lie within 0.2 % of one another; 2 or 3 lie 6.2-6.4 % above them), stencil by up to 3 % on 8 PEs. `spm`: in the scratchpad, as UPMEM keeps each tasklet's stack in its WRAM; stack accesses then cost scratchpad accesses, and the stack takes `spm_stack_bytes` of `spm_bytes`, the kernel's buffers the rest. Another thread's stack (an OpenMP master's shared variables, read by its workers) is always in its owner's memory. Each PE reports the stack span it touched in the ROI (`stackSpanBytes`), in either mode. Needs `spm_bytes` > 0 for `spm`; compute unit (`alu_core`) only. |
| `pim.pe.spm_stack_bytes` | int | `4096` | The stack's share of the scratchpad with `stack: spm`, or with `auto` where it puts the stack there (since 1.12.18; 4096 since 1.13.2, 8192 before); refused with `stack: dram`. A positive multiple of 64 leaving the kernel at least 128 bytes, so the default needs `spm_bytes` of at least 8192 (with `auto`, a smaller scratchpad keeps the stack in DRAM unless this key is given). A run whose stack spans more than this in the ROI stops with an error naming both values (a co-simulation rank's post-ROI tail is outside the ROI and not counted). The default holds the ROI stack of every shipped kernel: at most 664 bytes measured for the serial and OpenMP forms, 1,656 bytes for the OpenMP target programs (2,216 for the target runtime's own test) and 2,500 bytes for the message-passing ones (908 in SE mode). (Since 1.12.211 the MPI library's process-mode receive, with its 64 KB message slot, is a frame of its own; before, every receive entered that frame and a rank that receives inside the ROI touched about 69 KB.) |

**Cycle model**: BBL cycles = `instructions * compute_factor / throughput_factor`, load/store = `access_factor` cycles each.

**What the compute unit is, and is not.** All PE types consume the same x86-64
instruction stream: QEMU executes the guest binary and the plugin reports retired
instruction counts and load/store addresses. The compute unit does not decode --
it charges every instruction the same scaled cost, so it models no instruction
set and cannot distinguish a floating-point operation from an integer one. What
it does model, and what these knobs describe, is the cost of an operation and the
cost of reaching data: the memory-interface path, locality, and the in-memory
network hierarchy. Use it for memory-bound kernels, which is what it is for.

**In-order core** (`in_order_core` only; see [cores.md](cores.md)):

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `pim.pe.issue_width` | int | `2` | In-order core issue width (uops issued per cycle, program order). Valid 1-6, the 6-port FU model; any other width is refused (rc 2, since 1.12.2, as `system.hosts[].issue_width`; through 1.12.1 it ran, and was priced, at the default 2); practical range 1-4 -- real in-order cores are 2-3 wide, and beyond 4 the ports and RAW chains bind first. Applies to `in_order_core` only; env `PIMID_INORDER_WIDTH` overrides YAML. Since 1.11.89 McPAT prices the core at this same resolved width (both scopes; printed as `McPAT issue width N = the timing model's (...)`). |
| `pim.pe.branch_predictor` | string | the core record (`pag`) | In-order branch predictor (1.12.1): `pag` = the PAg direction predictor + 512-entry BTB + 16-entry RAS; `none` = no prediction structure, static not-taken (a taken conditional branch, an indirect jmp/call or a return pays the execute-depth flush `in_order.mispredict_penalty_cycles`; a direct call/jmp pays the decode-depth resteer `in_order.resteer_penalty_cycles`; a not-taken branch is free). Absent = the core record's `in_order.branch_predictor` (`params/core/default.yaml`, ships `pag`). Any other word is refused (rc 2), and so is the key on any core type but `in_order_core`. With `issue_width: 1` this is the scalar single-issue PE that replaced `simple_core`; McPAT then prices 1 ALU / 1 MUL / 1 FPU with no predictor at the in-order refill depth. `core.in_order.branch_predictor` is not a key (refused): the predictor is set per element. |

### PE Placement (`pim.placement`)

```yaml
pim:
  placement:
    level: BANK
    connection: shared_io
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `pim.placement.level` | string | `"BANK"` | Where PEs sit in the memory hierarchy. See [Placement Levels](#placement-levels). Case-folded since 1.11.106 (`bank` = `BANK`); a word that names no tier is refused. |
| `pim.placement.connection` | string | `"shared_io"` | PE-memory connectivity: `shared_io` (PE shares memory org's NI) or `separate_endpoints` (PE has own NI). |
| `pim.placement.local_link_latency` | int | `2` | Local link latency in cycles (only for `separate_endpoints`). |

**Placement determines the hierarchy position.** PEs at `BANK` level are at hierarchy level L1 (bank). Non-`HOST_MC` placements require a `pim.mc` section.

The same block is accepted nested as `pim.pe.placement` (`pim.pe.placement.level`,
`.connection`, `.local_link_latency`; the form most examples use). Giving both
`pim.placement` and `pim.pe.placement` is refused (1.11.106).

### PE-to-Memory Mapping (`pim.mapping`)

```yaml
pim:
  mapping:
    mode: uniform
    pes_per_mem_org: 1        # 1 PE per memory org (1:1)
    # OR
    mem_orgs_per_pe: 4        # 4 memory orgs per PE (1:4)
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `pim.mapping.mode` | string | `"uniform"` | Mapping mode: `uniform` (auto-computed) or `explicit` (user-specified table). |
| `pim.mapping.pes_per_mem_org` | int | `0` | M:1 mapping -- M PEs share each memory org, at a coarse placement level (`BANK_GROUP`, `CHIP`, `RANK`, `CHANNEL`, `LOGIC_DIE`) only; refused at `BANK` and below (since 1.14.5). Mutually exclusive with `mem_orgs_per_pe`. |
| `pim.mapping.mem_orgs_per_pe` | int | `0` | 1:N mapping -- each PE covers N memory orgs. Mutually exclusive with `pes_per_mem_org`. |
| `pim.mapping.map` | list | `[]` | Explicit mapping (mode=`explicit`). Each entry: `{pe: <id>, mem_orgs: [<ids>]}`. |

If neither `pes_per_mem_org` nor `mem_orgs_per_pe` is set, PIMID auto-derives a 1:N mapping.

The automatic map needs the PE count to split the placement level's memory units evenly: a divisor of the unit
count (each PE owns the same number of units) or, at a coarse level, a multiple of it (each unit holds the same number
of PEs). Since 1.14.5 another count is refused at config load (rc 2) with the counts that fit; before, PIMID changed
the PE count to one of them with a warning, and so simulated another design than the one configured.

At `BANK` and below (`SUBARRAY`, `SUBBANK`, `MAT`) a memory unit belongs to at most one PE (since 1.14.5): more PEs
than units, an M:1 ratio, a 1:N ratio that runs out of units, or an explicit map that gives one unit to two PEs is
refused at config load (rc 2). At the coarser levels several PEs may share a unit, and they share its banks.

### Distributed Memory Controllers (`pim.mc`)

```yaml
pim:
  mc:
    type: simple
    pes_per_mc: 1
    local_latency: -1         # -1 = auto from technology
    bandwidth_mbs: -1         # -1 = auto from technology
    groups:
      - id: 0
        type: simple
        bandwidth_mbs: 12800
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `pim.mc.type` | string | `"simple"` | PE-MC type: `simple` (M/D/1 queuing always active; the only PE-MC model). Another word is accepted with a warning that it has no separate implementation; under a `system.devices[]` node anything but `simple` is refused (1.11.106). |
| `pim.mc.pes_per_mc` | int | `1` | Number of PEs sharing each memory controller. |
| `pim.mc.local_latency` | int | `-1` | Local access latency in cycles. `-1` = auto-derived from memory technology. On DRAM the replayed controller times the accesses, and this is only the estimate before its first result. |
| `pim.mc.bandwidth_mbs` | int | `-1` | Bandwidth in MB/s. `-1` = auto-derived from Ramulator. |
| `pim.mc.groups` | list | `[]` | Per-group overrides. Each entry: `{id, type, local_latency, bandwidth_mbs}`; a group `type` other than `simple` warns, as `pim.mc.type` does. |
| `pim.mc.placement` | string | `"with_core"` | Where each controller sits: `with_core` (beside the PE and its caches) or `standalone` (its own NoC endpoint, one per memory organisation, so even a local access takes one extra hop). Any other word is refused. |
| `pim.mc.clock_gear` | int | `1` | Controller clock McPAT prices, as the DRAM preset's CK x this gear: `1` (an on-die controller) or `2` (a gear-2 controller); any other value is refused (rc 1). A non-DRAM memory has no CK: its controller is priced at half the core clock and the key does not apply. |
| `pim.mc.epoch_replay` | bool | `true` | Replay every memory interface's DRAM requests through Ramulator2 once per epoch and price the previous epoch's measured service latency. Applies to a DRAM technology on the `ramulator` controller, for shared-memory and message-passing (`exec` method) runs; a message-passing run folds each epoch at the consistent cut of its ranks' clocks. A message-passing `trace` run keeps the deterministic M/D/1 service. `false` keeps the analytical (M/D/1) service. The run prints which one it used. |
| `pim.mc.bank_parallel.channel_is_device` | string | `auto` | Since (1.12.276). Whether the DRAM's channel level is the device: `true` keeps the device's ACT-to-ACT (tRRD, tFAW), precharge-all and refresh timing at the channel level when the replayed controller is bank-parallel (`BANK` and `BANK_GROUP` placement) and lifts only the column-to-column constraints there; `false` treats the channel level as the shared command bus and lifts the constraints after ACT and column commands there too. `auto` takes the technology's part record (`params/dram/<tech>.yaml`, `bank_parallel.channel_is_device`: `true` for GDDR6, which has no rank level; `false` for the others). |
| `pim.mc.bank_parallel.column_commands` | list or `auto` | `auto` | Since (1.14.22). The column commands whose data-bus, column-to-column and turnaround constraints the bank-parallel controller lifts above the element's tier. `auto` takes the part record's `bank_parallel.column_commands` (`params/dram/<tech>.yaml`); a list names the standard's own commands (Ramulator2's names, as `[RD, WR, RDA, WRA]`); `[]` lifts none, so the element keeps the channel's and the rank's column rules. A run with shared buses (`noc.levels_from_part`) needs a non-empty list. The run prints the lists in force when the YAML sets one. LPDDR5 before 1.14.22: `[]`, with `activate_commands: []` and `bank_column_cycle: lift`. |
| `pim.mc.bank_parallel.activate_commands` | list or `auto` | `auto` | Since (1.14.22). The activates whose channel command-bus occupancy the bank-parallel controller lifts above the element's tier: `auto` takes the part record's `bank_parallel.activate_commands`, a list names the standard's commands, `[]` lifts none. |
| `pim.mc.activation_window` | string | `auto` | Since (1.12.276). The JEDEC four-activate window (tFAW, Ramulator2's nFAW) in the device's DRAM replay: `enforce` holds it where the standard places it; `off` lifts it (a design that widens the window); the run is then optimistic by whatever the window would have serialised, and the log says so. `auto` takes the technology's part record (`activation_window`: `enforce` in every shipped record). A decoupled host memory keeps its standard's window. |
| `pim.mc.chip_internal_width_bits` | int | `0` | Since (1.14.22). Bits one column access moves between a chip's bank and its processing element, at a chip-split placement (`SUBARRAY`, `BANK`, `BANK_GROUP` or `CHIP` placement on DDR3, DDR4 or DDR5, where the replay holds each chip of a rank as its own rank). `0`, the default, is the chip's own width, device width x burst length, read from the replayed organisation: DDR4 x8 BL8 = 64 bits = 8 B, DDR5 x8 BL16 = 128 bits = 16 B, DDR5 x4 = 8 B, so a 64-byte PE request costs 8, 4 and 8 column commands to its chip's bank. A larger power of two is a design with a wider internal datapath (a column command then moves that many bits; 512 makes a 64-byte request one command, as before 1.14.22); a value below the chip's own is refused (a chip cannot deliver less per column access), and so is a value that is not a power of two of at least 8. A host request stays rank-wide (every chip of the rank in lock step). HBM, GDDR6 and LPDDR5 have one chip per replayed channel, whose column already is the chip's (32 B), so the key has no effect there. The run prints the value in force and its source in the replay's `B per column access` line. |
| `pim.mc.bank_parallel.bank_column_cycle` | string | `auto` | Since (1.14.22). Whether a PE that owns a bank (`SUBARRAY` or `BANK` placement) keeps the column cycle of its own bank. `auto` keeps it as the part record lists it (`bank_parallel.own_column_cycle`: the standard's same-bank-group column-to-column rules, read-read and write-write tCCD_L and write-to-read tWTR_L, JESD79-4C, JESD79-5B, JESD209-5C, JESD238B.01, JESD250D): two column commands of one bank are spaced by them, while different banks of a group, the chip's I/O and the channel bus are lifted as before. `lift` lifts them too, as before 1.14.22 (a bank then takes a column command every clock). |
| `pim.mc.chip_bus_timing` | string | `auto` | Since (1.14.22). At `CHIP` placement on a rank-level DRAM (DDR3, DDR4, DDR5), whether PE traffic between the chips of one physical rank pays the rank switch (nCS, tRTRS) and the channel's data-bus occupancy. `auto`: it pays neither (each PE drives its own chip through the chip's I/O; the DQ pins carry nothing), and the switch and the burst occupancy still bind between ranks; a chip's own rules stay. `full`: the whole timing table, as before 1.14.22. No effect at other placements. |
| `pim.mc.host_data_bus` | string | `auto` | Since (1.14.22). At `BANK` and `BANK_GROUP` placement, the host's data bus, same-group column spacing, turnaround and rank switch for a host's accesses to the shared array. `auto`: on every standard whose part record lifts column commands (DDR3, DDR4, DDR5, LPDDR5, GDDR6, HBM2, HBM3). `ddr5`: on DDR5 only, as in 1.12.169 to 1.14.21. |
| `pim.mc.host_write_queue` | int | `0` | Since (1.14.26). The host writes the controller holds where a host shares the processing elements' arrays (`BANK` and `BANK_GROUP` placement). `0`: host writes fill the buffer sized for all banks. `N`: more than `N` host writes wait outside, and a processing element's write never waits behind them; `48` with marks at 32 and 16 is the queue of Chatterjee et al., "Staged Reads", HPCA 2012. |
| `pim.mc.host_drain_writes` | int | `16` | Since (1.14.26). While host reads wait, the host returns to reads after this many writes, so a long burst of writes cannot hold them. 16 is the distance between the two marks above; gem5's memory controller has the same limit (`min_writes_per_switch`). `0`: no limit, as before 1.14.26. |
| `pim.mc.host_drain_reads` | int | `16` | Since (1.14.26). Above the high mark the host turns to writes after at least this many reads (gem5: `min_reads_per_switch`). `0`: at once, as before 1.14.26. |
| `pim.mc.host_bypass_limit` | `none` or int | `4` | Since (1.14.26). While a host request waits for a bank, at most this many column commands of processing elements go first at that bank (counted per chip; any chip of the rank at the limit holds them all). `4` (default): the cap of FR-FCFS+Cap (Mutlu and Moscibroda, MICRO 2007), which counts younger requests only; here every column command counts. `none`: no limit, as before 1.14.26: processing elements that stream open rows can hold a host request back for a long time. `0`: the host first (as in Cho et al., arXiv 1908.06362). A limit moves bandwidth from the processing elements to the host where both use the same banks. |
| `pim.mc.pg` | bool | `false` | Power-gate the memory controller logic over its measured idle residency. It gates neither DRAM (see `memory.power_down`) nor an array (see `memory.array_pg`). |

**Required** for all placement levels except `HOST_MC`. Without PE-MCs, every memory access would traverse the full hierarchy to the host MC.

---

### Message Relay (`pim.relay`) (1.14.27)

`pim.relay` models messages between the elements of a PIM memory. Each element sits in one bank and sends messages of up to 64 bytes through a mailbox in its own bank. The key `carrier` chooses who carries the messages.

- `carrier: chip` (the default): a relay in the buffer chip of each rank collects the messages over the rank's own data wires. It shares those wires with the host's accesses, and the host goes first. The relay then writes each message to its destination bank. A message for an element of another rank waits in a mailbox of the sender's rank relay. The host reads that mailbox and passes the message on to the destination rank.
- `carrier: host`: there is no relay. Host threads of the program read every element's mailbox and hand each message to the element it is for. Nothing is timed on the wires or in a router.

The relay is off unless `enabled: true`. With `enabled: true`, every key is required and has no default, except `carrier`, which defaults to `chip`, and the keys that `carrier: host` does not use (see below). A missing key or a value that is not valid stops the run at config load (exit code 2). Without the section, or with `enabled: false`, no relay is built.

The keys go under the device's `pim` block.

| Key | Unit | Meaning | Allowed values | If missing or too small |
|-----|------|---------|----------------|-------------------------|
| `enabled` | bool | Turns the relay on. | `true`, `false` | Missing: off. |
| `carrier` | word | Who carries the messages: `chip` (a relay in each rank's buffer chip) or `host` (host threads, no relay). | `chip`, `host` | Missing: `chip`. Any other word: refused at config load. |
| `clock_mhz` | MHz | Chip carrier only. Clock of the relay's router. It sets the length of one relay clock, in which `router_bytes_per_clock` and `router_delay_clocks` count. | number above 0 | Missing or not above 0: refused at config load. |
| `granule_bytes` | bytes per chip | Chip carrier only. Bytes that one transfer moves from each chip's element of the rank. The chips work in lock step. | whole number, from 64 up to `bank_buffer_bytes` | Missing: refused at config load. Below 64 or above `bank_buffer_bytes`: the run stops when the region begins. |
| `state_interval_cycles` | element cycles | Both carriers. Chip: how often the relay reads each element's state; a message is gathered only after a state read has counted it. Host: the grid on which the end of a round is seen. | whole number above 0, at least four times the epoch below | Missing or not above 0: refused at config load. Less than four times the epoch: the run stops when the region begins. |
| `state_bits` | bits per element | Chip carrier only. State that each element (bank) gives in one state read. One read takes ceil(bits / bits one column access moves from a chip) bursts for each bank of the chip. | whole number above 0 | Missing or not above 0: refused at config load. |
| `router_bytes_per_clock` | bytes per relay clock | Chip carrier only. Bytes that the rank's router moves per relay clock. | number above 0 | Missing or not above 0: refused at config load. |
| `router_delay_clocks` | relay clocks | Chip carrier only. Fixed delay added to each message after its last byte leaves the rank's wires. | number, 0 or more | Missing or negative: refused at config load. 0 is allowed. |
| `bank_buffer_bytes` | bytes per element | Chip carrier only. Scatter buffer, in the buffer chip, for the messages of one element (one bank of one chip). Messages that do not fit go to the backup buffer. | whole number, at least `granule_bytes` | Missing or not above 0: refused at config load. Below `granule_bytes`: the run stops when the region begins. |
| `backup_buffer_bytes` | bytes per rank | Chip carrier only. Holds the rank's messages that do not fit into their bank buffers. | whole number, at least chips per rank x `granule_bytes` | Missing or not above 0: refused at config load. Below that bound: the run stops when the region begins. When the buffer is full, gathers that would overflow it wait. |
| `rank_mailbox_bytes` | bytes per rank | Chip carrier only. Holds the messages of the rank's elements that are for other ranks, until the host takes them. | whole number, at least chips per rank x `granule_bytes` | Missing or not above 0: refused at config load. Below that bound: the run stops when the region begins. When the mailbox is full, gathers that would overflow it wait. |
| `pe_mailbox_bytes` | bytes per element | Both carriers. Outgoing mailbox of each element. The bank also holds an incoming region of the same size. Both lie in the bank's last rows. | whole number above 0; both regions must fit in the bank's rows | Missing or not above 0: refused at config load. Not fitting in the bank's rows: the run stops when the region begins. Too small: `pimid_msg_send` answers 0 more often. The incoming region has no such check: messages that arrive beyond it are counted in the report. |
| `parallel_transfers` | count | Chip carrier only. Transfers that may be on one rank's wires at once. Two bank transfers in flight at once are in different bank groups. A bank transfer does not start beside a state read. | whole number, 1 or more | Missing or 0: refused at config load. |
| `wake_cycles` | element cycles | Both carriers. Delay between the end of a scatter in the bank (chip) or the planned delivery of a message (host) and the moment the element can take the message. | whole number, 0 or more | Missing or negative: refused at config load. 0 is allowed. A fraction is cut off. |
| `min_interval_ns` | ns | Chip carrier only. Shortest time between two rounds of part-filled gathers of a rank, and between two rounds of part-filled scatters. A gather goes at once from an element known to hold more than one granule, and a scatter goes at once when a granule of whole messages waits for an element. `auto` = banks per chip x (one planned read transfer + one planned write transfer). | `auto`, or a time in ns above 0 | Missing: refused at config load. Text that is neither `auto` nor a number above 0: refused at config load. |

**Keys with `carrier: host`.** Only `state_interval_cycles`, `pe_mailbox_bytes` and `wake_cycles` are given. Any other relay key, including `min_interval_ns`, stops the run at config load (exit code 2).

**Refused at config load (exit code 2):** a missing key, a value that is not above 0 (`router_delay_clocks` and `wake_cycles` may be 0), a `carrier` word other than `chip` or `host`, and a key that `carrier: host` does not use. No value is assumed for a missing key.

**Refused when the run starts.** The message names the rule. These apply to both carriers.

- Placement other than `BANK` (`pim.placement.level`), and more than one element per memory controller (`pim.mc.pes_per_mc`). The relay assumes one element per bank.
- An element without a bank of its own (see `pim.mapping`).
- More than 64 banks per chip. The relay keeps its pending-bank sets in 64-bit masks.
- A memory whose ranks hold one chip, or a run without a host data bus (`pim.mc.host_data_bus`). The setting `auto` turns the bus on for the standards listed under that key.
- A DRAM part that does not name the timings nRCD, nCL, nCWL, nBL, nCCDL and nCCDS.
- The two mailbox regions (2 x `pe_mailbox_bytes`) not fitting in a bank's rows.
- `state_interval_cycles` below four times the epoch. With `carrier: chip` the epoch is the DRAM replay epoch (`simulation.dram_epoch_cycles`, rounded to whole phases of `simulation.phase_length`). With `carrier: host` it is the phase length (`simulation.phase_length`). The relays plan from what the memory has done. With the defaults (10 000 cycles for both keys), `state_interval_cycles` must be at least 40 000 for `carrier: chip`.

The chip carrier also refuses these, when the run starts:

- `granule_bytes` below 64 or above `bank_buffer_bytes`. A transfer must hold a whole message, and it must fit a bank buffer.
- `backup_buffer_bytes` or `rank_mailbox_bytes` below chips per rank x `granule_bytes`. A transfer brings one granule per chip and goes only when it has room. A smaller buffer could never take one.

**Example, chip carrier.** The values are examples, not a recommendation. The example assumes 8 chips per rank (DDR4 x8). The device's other keys (`num_pes`, `memory`, `pim.mapping`) are as in the device examples, with one bank per element.

```yaml
simulation:
  phase_length: 1000
  dram_epoch_cycles: 1000
system:
  devices:
  - name: device
    # num_pes, memory and pim.mapping: as in the device examples, one bank per element
    pim:
      placement: {level: BANK}
      mc: {type: simple}
      relay:
        enabled: true
        carrier: chip
        clock_mhz: 1000
        granule_bytes: 256
        state_interval_cycles: 8000
        state_bits: 128
        router_bytes_per_clock: 16
        router_delay_clocks: 2
        bank_buffer_bytes: 1024
        backup_buffer_bytes: 65536
        rank_mailbox_bytes: 131072
        pe_mailbox_bytes: 262144
        parallel_transfers: 1
        wake_cycles: 1
        min_interval_ns: auto
```

**Example, host carrier.** Same remark: the values are examples, not a recommendation.

```yaml
      relay:
        enabled: true
        carrier: host
        state_interval_cycles: 8000
        pe_mailbox_bytes: 262144
        wake_cycles: 1
```

**Calls.** A program uses these calls from `misc/hooks/pimid_msg.h`. They are x86-64 only. On another guest architecture they do nothing and answer 0. Before the region begins, or without `pim.relay`, every call answers 0 and prints one warning for the run. Call `pimid_msg_open` inside the region. `rank` is the rank's number over all channels: channel x ranks per channel + rank. A call of the other carrier (`pimid_msg_pull` and `pimid_msg_push` under `carrier: host`; `pimid_msg_outpull` and `pimid_msg_give` under `carrier: chip`) stops the run. So does a `max` below 64 in `pimid_msg_take`, `pimid_msg_wait`, `pimid_msg_pull` and `pimid_msg_outpull`.

| Call | What it does | Returns |
|------|--------------|---------|
| `pimid_msg_open(n)` | Elements 0 to n-1 take part, and the relays start. Messages sent before this call wait in the mailboxes. | 1 |
| `pimid_msg_send(dst, p, bytes)` | The element sends `bytes` bytes from `p` to element `dst`. `bytes` must be from 1 to 64. | 1 if accepted. 0 if the element's mailbox is full or `dst` is not an element. A size outside 1 to 64, or a caller that is not an element, stops the run. |
| `pimid_msg_take(p, max, &bytes, &count, &at)` | Looks for messages delivered to this element and copies them into `p`, one after the other, up to `max` bytes. `bytes` and `count` say what came. `at` is the time of the answer, in memory clocks after the region's start. `max` must be at least 64. The look takes no time of its own, and the element does not count as waiting. | 1: messages came. 0: none is there. |
| `pimid_msg_wait(p, max, &bytes, &count, &at)` | As `pimid_msg_take`, but the element waits until there is an answer. It loops on the simulator's answer, so outside the simulator it does not return. | 1: messages came. 2: every element waits, and no message is held anywhere; `count` is then the sum of the notes made since the previous round. |
| `pimid_msg_note(n)` | The element adds `n` to the work it has noted for the next round. | 1 |
| `pimid_msg_pull(rank, p, max, &count)` | Chip carrier only. Host: takes the messages for other ranks from the mailbox of the rank's relay. Each message is written to `p` as a 16-byte record `{bytes, dst, src, 0}` (32-bit fields), followed by its bytes. `max` limits the message bytes only, so `p` needs 16 more bytes per message. | Message bytes taken, without the records. `count` is the number of messages. |
| `pimid_msg_push(rank, p, count)` | Chip carrier only. Host: hands `count` records, in the same layout, to the rank's relay. Each message must be for an element of that rank. | The number of records accepted, counted from the first. |
| `pimid_msg_outpull(pe, p, max, &count, &at)` | Host carrier only. Takes the messages that element `pe` had sent when the phase began, in the form of `pimid_msg_pull`. `at` is a byte offset: the bytes this element has handed over so far, not a time. | Message bytes taken; `count` is the number of messages. 0 if `pe` is not an element. |
| `pimid_msg_give(p, count)` | Host carrier only. Hands `count` records, in the same layout, to the elements they are for. They can be taken from the next phase on. | The number of records accepted, counted from the first. A record for no element ends the list. |
| `pimid_msg_clock(&waited)` | The caller's clock, in memory clocks after the region's start. `waited` is the element cycles that the element has waited in `pimid_msg_wait`. | The clock. |
| `pimid_msg_self()` | The number of the element the caller runs on. | The element number. |

**Limits**

- **Phase granularity.** With the chip carrier, the relays plan one phase at a time, at the end of each phase. An element learns of a message only when its delivery has been planned. An element that waits moves phase by phase until something comes, and that time is charged to it. A look (`pimid_msg_take`) that finds nothing costs no time. With the host carrier, a message given in one phase is delivered at the next planning, and `pimid_msg_outpull` returns only the messages that were in the mailbox when the phase began.
  A longer phase can add waiting. Example: 32 messages back and forth between two ranks (chip carrier, DDR4, state read every 5 us, 33 host clocks per setting) had a median run time 8 % longer with a phase of 1 000 ns than with 400 ns. Use a short phase for programs that exchange messages (`os_config.phase_ns` or `simulation.phase_length`). With the chip carrier, a phase may be at most a quarter of `state_interval_cycles`.
- **Scatter between runs.** The relays read the elements' state once per `state_interval_cycles`, and a host program that polls the relays has a rhythm of its own. In the example above, about nine of ten round trips took a whole number of state intervals: 2, 3 or 4, depending on how these rhythms fall together. A small change of any clock can add an interval to many round trips: over host clocks from 2 584 to 2 616 MHz, the shortest and the longest run differed by a factor of 1.7. A single run repeats exactly, but it does not show how the system behaves in general. Run such a program at several host clocks that differ slightly (for example ten, 1 MHz apart), and compare medians.
- **Sends and copies (both carriers).** A send does not stall the element. The mailbox writes are replayed as ordinary DRAM writes, and no element waits for them. Copying bytes into and out of the simulated memory is not timed, except for the wait in `pimid_msg_wait`.
- **Gathers (chip).** A gather takes only what the last state read counted. A part-filled gather starts only while an element of its rank waits in `pimid_msg_wait`.
- **Wires (chip).** Relay transfers are replayed through the memory's DRAM controller. Host requests of the same rank go first. A waiting relay request counts for `pim.mc.host_bypass_limit` as a waiting host request does.
- **Router (chip).** The router of each rank is one unit. Messages pass through it one after another, at `router_bytes_per_clock`, plus `router_delay_clocks`.
- **Between ranks (chip).** The relay does not forward messages between ranks. The host does, with `pimid_msg_pull` and `pimid_msg_push`. A pulled message counts as held until it is pushed.
- **Cost of carrying (host).** The carrying adds no simulated time: the host calls charge nothing. The cost is the loads and stores that the host threads of the program execute, which are timed as any other instructions. The memory is set up as for the chip carrier, so the placement and memory rules above still apply.
- **Full mailboxes and order.** A full mailbox refuses a send, and the sender retries. Messages to one element arrive in the order that the relay routes them. An element's incoming queue has no bound; the report gives its largest content and the number of messages that arrived beyond `pe_mailbox_bytes`.
- **Order of a bank's transfers (chip).** A scatter goes before a gather. Two scatters in a row to the same bank wait for the write recovery and the precharge between them, as the DRAM standard asks.

**Report.** Lines that begin with `[relay]` give the number of messages sent, taken and refused, the transfers of each kind and their bytes, the largest content of each mailbox and buffer, the mean time from a send to the delivery, and the elements' waiting time.

## Core Record Overrides (`core`)

A run record, written at the left margin (one record for every core of the type, hosts and
devices alike); it is not a node block.

The timing cores' front-end penalties come from the core part record,
`params/core/default.yaml` (since 1.11.97), which records each value's
derivation. A `core:` key replaces one field for the run -- every core of that
type, host and device -- and the run prints it as the user's number.

The record's `ooo_host` section sizes the host out-of-order core's window: `rob_entries`,
`load_queue_entries`, `store_queue_entries`, `scheduler_entries`, `l1d_fill_buffers` (0 = unlimited) and `store_buffer`. It
has no `core:` key; edit the record to run another window ([cores.md](cores.md)).

```yaml
core:
  in_order:
    mispredict_penalty_cycles: 7
    resteer_penalty_cycles: 4
  ooo:
    mispredict_penalty_cycles: 17
    fetch_width_bytes: 16
    rep_strings_held: 1      # 1 (default since 1.14.71): the lines of a REP string (rep movs, rep stos; large memcpy and memset) hold queue, reorder-buffer and fill-buffer entries in user mode; 0: they hold nothing
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `core.in_order.mispredict_penalty_cycles` | int | record (`7`) | `in_order_core` refill bubble for a conditional mispredict, and for an indirect jump, call or return whose target the BTB/RAS missed (all resolved at execute). Also the in-order pipeline depth McPAT prices. Range 0..1000. Env `PIMID_INORDER_MISPRED_PENALTY` overrides it inside the core. |
| `core.in_order.resteer_penalty_cycles` | int | record (`4`) | `in_order_core` decode-depth resteer: a taken direct branch that misses the BTB. Range 0..1000, and not above `mispredict_penalty_cycles`. Env `PIMID_INORDER_RESTEER_PENALTY` overrides it inside the core. |
| `core.ooo.mispredict_penalty_cycles` | int | record (`17`) | `ooo_core`: how far the wrong path is fetched after a mispredict (the redirect itself is charged by resolution time). Wrong-path depth = ceil(penalty x fetch width / line size) lines. Range 0..1000. |
| `core.ooo.fetch_width_bytes` | int | record (`16`) | `ooo_core` fetch width in bytes per cycle. Range 1..64, and not above `system.cache_line_size`. On a processing element it is also the bytes one instruction-cache read delivers (below). |

A value outside its range is refused at load (rc 1).

The record's `in_order.fetch_width_bytes` (`16`, no config key) is the
`in_order_core` fetch width. A processing element's instruction cache (an
`in_order_core` or `ooo_core` PE) is read at its core type's fetch width: zsim
counts the aligned fetch-width chunks every fetched block spans (`ifetchChunks`,
wrong-path lines included on `ooo_core`), McPAT prices that many reads of a
fetch-width output, and each line miss as one fill of line / width writes. The
cache is still looked up, and its latency charged, once per line. The width
follows Ariane's 16 kB 4-way instruction cache, which delivers a 32-bit fetch in
one cycle (Zaruba and Benini, IEEE TVLSI 2019, Table II), at an x86 in-order
core's 16 B ("16 bytes or two instructions per clock cycle", Knights Corner, A.
Fog, *The microarchitecture of Intel, AMD and VIA CPUs*); the derivations are in
the record. Host cores keep the full-line access, one read per line fetched. See [cores.md](cores.md)
for the pipelines these values feed.

---

## Memory Configuration

Written in the node (`system.devices[]`, for a memory without PEs `system.memories[]`
where the block applies) since 1.12.8; a block at the left margin is ignored with a
warning (see [Configuration Shape](#configuration-shape-1128)).

```yaml
memory:
  technology: DDR4
  banks: 4
  subarrays_per_bank: 4
  latency: -1                 # -1 = auto from external models
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `memory.technology` | string | `"SRAM"` | Memory technology. See [Memory Technologies](#memory-technologies). |
| `memory.topology` | string | per technology | (1.12.65). The memory node's topology: `rdimm`, `udimm`, `sodimm` or `soldered`. It sets the DQ/DQS series stub between the connector and the DRAM in the termination loop: DDR3/DDR4 DIMMs 15 ohm, DDR5 RDIMM 15 ohm, DDR5 UDIMM/SODIMM 0, soldered 0. Defaults: DDR3/DDR4/DDR5 `rdimm` (the host baselines are server class), LPDDR5/GDDR6/HBM2/HBM3 `soldered` (their only topology). Refused: any other value, a DIMM topology on LPDDR5/GDDR6/HBM, any value on a non-DRAM memory, `lrdimm` (data buffers not modelled), `camm2`/`lpcamm2`. The log prints the topology, the stub and its source. |
| `memory.banks` | int | `4` | Number of memory banks. Honoured for SRAM and the NVMs. **Inert for every DRAM technology**, which always simulates its preset's full bank count -- see the table below. |
| `memory.subarrays_per_bank` | int | derived | Count of the tier one level below the bank. The `4` in the config struct is only a starting value: on a DRAM technology the run computes the count as the preset's `bank_rows` / subarray height (512 rows, 1024 on HBM), and since 1.11.73 a non-DRAM technology takes it from its own array model (CACTI for SRAM, NVSim for the NVMs). Setting this key overrides the derivation, and the run says which key set it. Family spellings `memory.subbanks_per_bank` (SRAM) and `memory.mats_per_bank` (NVM) are accepted since 1.11.74 -- give exactly one, and the wrong family's word is refused. |
| `memory.latency` | int | `-1` | Has no effect on the accesses of processing elements, and a run that sets it prints a warning (1.14.27). Use `pim.mc.local_latency` for an element's access time in its own memory unit. |
| `memory.dram.device_width` | string | unset | DRAM device width for the DDR family (`x4`/`x8`/`x16`). Selects the org preset row and, since 1.11.66, the org Ramulator instantiates -- the two are bound by a live shape check. Unset means each technology's own JEDEC default, which is x8 for DDR3/DDR4/DDR5 and x16 for LPDDR5 and GDDR6; it is not a literal x8. LPDDR5 accepts only x16 and GDDR6 only x8/x16 (their other presets do not exist upstream), and HBM refuses the key outright -- a stacked part has no x4/x8/x16 width. An unrecognised value is refused since 1.11.76. On a non-DRAM technology (SRAM, the NVMs) the key is refused (1.11.106; it used to pass the width check and be ignored). |
| `memory.dram.ddr3_variant` | string | `DDR3` (the part record's default) | Since 1.12.25. The DDR3 part's voltage variant: `DDR3` = 1.5 V, SSTL-15 termination (JESD79-3E); `DDR3L` = 1.35 V, SSTL-135 (JESD79-3-1). Both price the same 4 Gb x8 die Rev E currents (Micron Table 20 is titled "for 1.35/1.5V Operation"), so the variant moves VDD and VDDQ only. Run-wide (the part record is one per technology); refused when the run has no DDR3 memory. |
| `memory.dram.trfc_basis` | string | `datasheet` (the part record's default) | Since 1.12.25. The tRFC a part with tRFC bases (DDR3) is timed and refreshed at: `datasheet` = the Micron 4 Gb sheet's 260 ns (the tRFC its IDD5B loop runs at), `jedec` = JESD79-3E Table 61's 300 ns. Written into the Ramulator timing as a `tRFC` override and used for the refresh energy per REF. Run-wide; refused when no record of the run carries tRFC bases. |
| `memory.dram.refresh_kind` | string | `normal` | Since (1.14.30). How a DDR5 memory is refreshed. `normal`: all banks of a rank for tRFC1 every tREFI (16 Gb: 295 ns every 3.9 us). `fine`: fine granularity refresh (JESD79-5), tRFC2 every tREFI / 2 (160 ns every 1.95 us), with the refresh energy from the data sheet's IDD5F and IPP5F. One value for all DDR5 memories of a run. Refused for another value, without DDR5 memory, and at speed grade 5600, whose record has no fine-refresh current. Compare the two kinds over several element clocks, not in one run: elements that run the same loop wait for a refresh's end together and meet the next one at the same point, so at one clock nearly every refresh costs its whole time and at another almost none. GEMV with 8 in-order elements on DDR5 changed by -5.2 to +7.1 % between the two kinds over 16 clocks from 700 to 1,300 MHz, by -0.3 % in the mean. |
| `memory.dram.timing_clocks` | string | unset | Since (1.14.27). Timing values of the device memory's DRAM standard in place of the preset's: a list such as `"nRRDS=7, nRRDL=8, nFAW=36"`, in memory clocks, by the names the standard's Ramulator2 table uses (`external/ramulator/src/dram/impl/`). They reach the replayed controller, the shared buses of the in-memory network and the latencies derived from the preset; a `[config]` line prints each old and new value. A host memory of its own keeps its preset. Refused: an unknown name, the clock, burst and refresh values (`rate`, `tCK_ps`, `nBL`, `nREFI`, `nRFC`), `nRAS` or `nRP` without `nRC`, a non-DRAM device, and a value that does not reach the controller. |
| `memory.dram.timetable.file` | string | unset | Since (1.14.27). A text file with the phases of another user of the channel's wires that the memory controller does not time itself, for example transfers between PEs over the chips' own pins. One phase per line: `<duration ns> <unit ns> [label]`, the unit (one transfer that cannot be interrupted) at most the duration; every channel follows the same list. Needs a DRAM device memory and `SUBARRAY`, `BANK` or `BANK_GROUP` placement. A report line per channel gives the list's begin and end, how often it stopped, and the host requests served meanwhile. |
| `memory.dram.timetable.policy` | string | `hold` | Who waits. `hold`: the host's requests wait until the list has ended; a host access made meanwhile is charged the rest of it once. A core that makes no access during the list is not delayed. `yield`: the list stops at the end of a unit while a host request waits or is in service; a host that keeps the channel busy all the time can hold it back without end. `observe`: nobody waits, and the host's use of the wires is only counted. |
| `memory.dram.timetable.start_us` | float | `0` | The list's start, in microseconds after the measured region begins. |
| `memory.dram.ddr5_speed_grade` | int | `4800` (the part record's grade) | DDR5 speed grade, one of `3200`, `4000` (since 1.14.27), `4800`, `5600` (since 1.11.66). Since 1.12.19 the default is `4800` again (DDR5-4800B, Micron MT60B 16 Gb x8 Die Rev A, core sheet Table 6): Rev D's Table 8 has no 4800 column, which is why 1.12.18 defaulted to `5600`, but Rev A publishes the 4800 column for the same 16 Gb x8 part. `5600` (Rev D) and `3200` stay selectable. Selects one part: timing preset (`DDR5_3200AN` / `DDR5_4800B` / `DDR5_5600B` -- the B bins at 4800/5600 because the Micron MT60B dies whose IDD currents are used are -48B/-56B parts), org (the 16 Gb MT60B die at every grade; 3200 ran the 8 Gb part until 1.12.141), IDD row (Micron Rev A / Rev D addenda), and data rate. Since 1.12.141 the 3200 IDD, IDDQ and IPP rows are scaled from the Rev A 4800 column by data rate (burst increments and background standby x 3200/4800; activate, refresh and power-down currents as at 4800), on the 16 Gb organisation the 3200 bin runs since then (tRFC1 295 ns). Any other value is a FATAL configuration error. |
| `memory.row_policy.host_idle_timeout_clocks` | int | `128` | Since 1.12.18. DRAM row policy for host (CPU) requests on DDR4 and DDR3: adaptive open page -- a bank whose row a host access left open is precharged after this many memory clocks with no access to it (Ramulator2 plugin PimidSourceRowPolicy, host: timeout). Default 128 = the only published timer value, AMD BKDG Family 15h Models 00h-0Fh (42301 Rev 3.14) D18F2x90 DynPageCloseEn=0, p.307-308: "automatically closed after 128 clocks of inactivity". Intel's adaptive default (Lenovo Press LP1477 p.18) publishes no timer. PE (in-memory) requests are always open page (SK hynix AiM, Hot Chips 34; Samsung PIMSimulator open_page); every other host technology (LPDDR5, GDDR6, HBM2/HBM3) is open page; DDR5 host is closed page (next key). Must be >= 1 (FATAL otherwise). |
| `memory.row_policy.host_policy` | string | `auto` | Since 1.14.26. The host row policy of the run's controllers: `open`, `closed`, `timeout` or `auto` (the technology's: DDR5 `closed`, DDR4/DDR3 `timeout`, every other technology `open`). A decoupled host memory takes `system.hosts[].memory.row_policy` when that is not `auto`. Any other value is FATAL. |
| `memory.row_policy.host_closed_mode` | string | `auto_precharge` | Since 1.12.18. How the DDR5 host closed-page policy closes a row (Lenovo Press LP1836 p.12, 4th/5th Gen Xeon SP: page policy "Closed (Default)"): `auto_precharge` translates host reads/writes to RDA/WRA (Ramulator2 DDR5 model; PIMID adds their row prerequisites); `explicit_pre` issues a separate PRE after every host column access (Ramulator2 ClosedRowPolicy cap 1). Any other value is FATAL. Co-simulation YAML and the analytical oracle emit the policy from one function (RamulatorWrapper::rowPolicyYaml). |
| `memory.dq_turnaround` | bool | `true` | Charge the shared DQ bus a direction-reversal penalty (JEDEC tWTR) between a write and a read. Since 1.11.65 the penalty is computed as nWTR_L x tCK from the Ramulator timing preset the run selects (DDR3 7.5 ns, DDR4 7.5, DDR5 10.0, LPDDR5 12.5, GDDR6 6.28, HBM2 8.33, HBM3 8.125 at the shipped presets; GDDR6 read 11.0 in 1.11.65 from a wrong clock, corrected in 1.11.66) and printed at load; earlier releases carried a hand-written table that had drifted 1.75x low for GDDR6. Set `false` for a design with a dedicated PIM interconnect and no shared bus. |
| `memory.subarray_height` | int | per technology (`512`; `1024` on HBM2/HBM3) | Rows per subarray on a DRAM technology: the subarray count is derived as the preset's bank rows / this height unless `memory.subarrays_per_bank` is given. `0` or absent = the per-technology value (measured die geometry). Not used by SRAM or the NVMs. |
| `memory.organization.bank_groups` | int | the technology's | Bank groups per chip (for HBM2/HBM3, per channel with 2 pseudo-channels folded into `bank_groups`) in both the in-memory hierarchy and, since 1.14.26, the device's Ramulator2 controller (`org.bankgroup`, `org.bank`, and `org.density` in Mb scaled by the bank-count ratio; a `[config]` line notes the active override, and a decoupled host's separate memory does not inherit it). `0` or absent = the technology's preset at the selected device width; an override equal to the preset leaves every emitted config unchanged. Kept from the preset: rows per bank, columns per row, device width, capacity per bank (chip and rank capacities scale with bank count), and the preset's non-refresh timings (refresh `nRFC` follows the scaled density). Refused: on SRAM or NVM (1.12.247); if `< 0` or not a power of two; on DDR3 for `bank_groups > 1` (DDR3 has no `bankgroup` level; `0`/`unset` or `1` only); on HBM2/HBM3 if `bank_groups` is odd (2 pseudo-channels folded); or when the scaled density has no refresh-table entry in Ramulator (`DDR3`: 1/2/4/8 Gb; `DDR4`/`LPDDR5`/`HBM2`/`HBM3`: 2/4/8/16 Gb; `DDR5`: 8/16/32 Gb; `GDDR6`: 4/8/16 Gb). |
| `memory.organization.banks_per_group` | int | the technology's | Banks per bank group in the in-memory hierarchy and the device's Ramulator2 controller; same scaling, kept fields, and refusals as `bank_groups` (on DDR3, sets `org.bank` directly within the 1/2/4/8 Gb refresh-table densities). |
| `memory.local_path` | string | `bus` | (1.12.259) How an SRAM or NVM element reaches the banks of its own group at the `BANK` placement: `bus` = the group's shared local bus, priced as a link in both network models, only traffic between groups crossing the die router; `garnet` = every bank its own network endpoint and the element its own port on the group's router, every access a network request and reply in the detailed model and the same router path in the analytical model; `garnet_bus` (1.12.259) = the same endpoints with each group's router a shared bus (one transfer per cycle, arbitrated), priced as a bus with its arbiter. Refused on a DRAM device, at `MAT` / `SUBBANK`, and with a named flat `noc.topology`. See [network.md](network.md). |
| `memory.write_buffer_entries` | int | `32` | (1.12.266) Posted writes on an SRAM or NVM device at the `BANK` placement, with every `memory.local_path`, in both network models. Each element's controller takes a write to a bank of its own slot into its write buffer and acknowledges it one cycle later; the write then crosses the path and waits for its bank. The banks serve reads first: a read is served ahead of the posted writes still waiting for its bank, which start after it (a write that has started is not interrupted), and while more than 80% of the entries are taken the oldest writes keep their place until at most 80% remain. A read of a line a buffered write holds is answered by the controller from the buffer one cycle after its issue, with no path or bank access. A write that finds every entry taken waits for the earliest to complete. Fences and barriers do not wait for the buffer to drain, as on Intel Optane DC persistent memory, whose fences wait for a store to reach the memory controller's write pending queue, not the media (Yang et al., FAST 2020). A write to another element's slot is acknowledged by its bank. `0` = blocking writes: a write is acknowledged when its bank has written it. The scheduling is the baseline PCM controller of Qureshi et al., PreSET, ISCA 2012 (Sec. 4.1 and Table 1: read priority while the write queue is under 80% full, a read of a pending line served by the write queue); PCM controllers buffer writes the same way in Qureshi et al., HPCA 2010. The default depth is the write queue PIMID prices for every PIM element controller (PARE, Green et al., MICRO 2026, Sec. V-A). The power model prices the controller's write buffer for that many lines and, past 32 entries, its write queue for that many requests. Refused on a DRAM device, at `MAT` / `SUBBANK`, and with a named flat `noc.topology`. See [network.md](network.md). |
| `memory.channels` | int | the part record's `channels` | Since (1.14.27). Device memory channels (also `system.devices[].memory.channels`). Defaults to the part record's channel count (`1` for DDR3 and DDR4, `2` for DDR5 and GDDR6, `4` for LPDDR5, `8` for HBM2, `16` for HBM3). A DDR5 channel is one 32-bit sub-channel: a module channel counts as `2`, eight of them as `16`. Takes 1, 2, 4, ... times the part record's channel count (the controller's address map gives a channel whole address bits); stacked parts (whose part record has `stack_dies > 0`, such as HBM2 and HBM3) accept only the part record's own channel count, and non-DRAM parts accept only `1`. Scales device capacity, aggregate channel bandwidth, placement slots, generated network channel fanout, array and PHY power/area, host-device `dram_channel` link bandwidth, and the replayed DRAM controller's channel count. Refused with a FATAL error if invalid or if the host CPUs and device elements exceed the 2048-element simulation limit. A decoupled host memory uses `system.hosts[].memory.channels` instead. |
| `memory.ranks_per_channel` | int | `1` | Ranks per channel: the fanout of the rank tier. Refused above 1 on HBM2/HBM3, which fold the channel count into chips per rank. |
| `memory.ports_per_bank` | int | `1` | Physical read/write ports per bank (a multiport SRAM; DRAM and NVM parts have one). Bounds the PE memory interfaces (organisations x ports) and sets the array model's port count. A value below 1 is taken as 1. |
| `memory.bank_kb` | int | `64` | SRAM/NVM bank size in KB; device capacity = `memory.banks` x this size. Must be >= 1. A set value is printed as the user's. |
| `memory.nvm_layout` | string | `balanced` | (1.14.44) How the array model chooses the layout (rows, columns, column switches) of a non-volatile bank. `balanced`: the shortest read among the layouts with at most 1 % more read energy, at most 10 % more leakage, area and write energy, and no longer write than the least-read-energy layout. `read_energy`: the least-read-energy layout, the rule before 1.14.44. STT_MRAM, PCM, RERAM, FEFET, SOT_MRAM, FERAM; no effect on SRAM and DRAM. Part of the NVSim characterisation key. See docs/memory.md. |
| `memory.capacity_overflow` | string | `refuse` | Since 1.14.11 (SE mode, DRAM): what happens when a PE's data and stacks together outgrow its memory. `refuse`: the run stops and names the page count and the capacity. `wrap`: the pages wrap onto the PE's units again and share their rows (1.13 and before). One value per run. |
| `memory.page_rows` | string | `touch_order` | Since 1.14.11 (SE mode, DRAM): where a placed page sits inside its unit, and so which DRAM rows it uses. `touch_order` (default): in the order its owner first touches its pages (as an operating system hands out free frames), a registered thread stack at the top of its PE's own unit (the one it is attached to), from the top down, so no two placed pages of a unit share a row; when a unit's data (from the bottom) and stacks (from the top) meet, both continue in the PE's next unit, and a run stops only when the PE's whole memory is full. A stack page first touched by the creating thread before its stack is registered moves into the owner's memory when the stack registers. `address_free`: the row its virtual address gives where no other page holds it, else the next free place in the unit. `address`: the row its virtual address gives (1.13 and before; two pages of different arrays in one unit could share rows and be timed as one row). Message-passing buffers and per-rank image copies keep the address's row. `PIMID_PAGE_ROWS` in the environment wins, for one run. One value per run. |
| `memory.sram_cell_type` | string | `hp` | The SRAM device array's data-array cell flavor, one of CACTI's ITRS cells, for the array's timing and power together; the periphery follows `power.device_corner`. Measured on the 64 KB bank (512-bit access, 22 nm, 350 K, HP periphery): `hp` (default), high-performance cells: leakage 9.53 mW per bank (19.1 mW/Mb), read 12.5 pJ and write 39.4 pJ per access, 0.219 ns access, 215 F^2/bit. `lop`, low-operating-power cells: 11.9 mW (23.7 mW/Mb), 15.8 / 20.1 pJ, 0.305 ns, 254 F^2/bit. `lstp`, low-standby-power cells: 1.09 mW (2.17 mW/Mb), 22.1 / 27.0 pJ, 0.356 ns, 608 F^2/bit (the search, which minimises the cycle time, builds the slower cells into small subarrays). `lstp` cells with the default HP periphery are how last-level-cache arrays are built, as in the 22 nm Xeon LLC arrays Neural Cache computes in, accessed in one 4 GHz cycle (Eckert et al., ISCA 2018). For scale: a last-level cache leaks about 100 mW/MB, 12.5 mW/Mb (Horowitz, ISSCC 2014), and a 22 nm low-standby-power cell 10 pA (Jan et al., IEDM 2012). The run prints the flavor on its `[sram]` array line, and the bank's leakage split into cells and periphery on the line after. |
| `memory.power_down` | bool | per technology | Since 1.12.20: DRAM precharge power-down in the replayed Ramulator2 controller -- a rank (a channel without a rank level) enters power-down after `memory.power_down_idle_clocks` idle memory clocks, the first command after it waits tXP, and the energy model credits the measured residency at IDD2P (Background is the reduced figure; a credit line is printed). Default ON for DDR3 (AMD BKDG 42301 Table 81 p.162-163, PowerDownEn = 1 in normal operation), DDR4 (Lenovo Press LP1267 p.34, Memory Power Down Enable default Enable) and DDR5 (Lenovo Press LP1977 p.27, default Enabled); OFF for LPDDR5, GDDR6, HBM2 and HBM3. tXP: DDR3 max(3nCK,6ns) JESD79-3D, DDR4 max(4nCK,6ns) JESD79-4, DDR5 7.5 ns JESD79-5, LPDDR5 7.5 ns JESD209-5, GDDR6 12 tCK (Samsung K4Z80325BC Rev. 1.3 Table 92 p.158), HBM3 max(10nCK,7.5ns) (JESD238B.01 p.178); HBM2: not modelled unless `memory.power_down_threshold_ns` gives tXP. HBM IDD2P is IDD2N x 28/40 (Chatterjee et al. HPCA 2017 Table II). |
| `memory.power_down_idle_clocks` | int | `64` | Since 1.12.19. Memory clocks a rank must be idle (no queued request, no command) before the controller enters precharge power-down. Default 64 = AMD BKDG 42301 Rev 3.14 D18F2x248 PchgPDEnDelay / AggrPDDelay (p.366, BIOS defaults 00h = 64 clocks), the only published controller timer value found (a DDR3-era controller); AMD PG313/PG276 and Intel UG-20031 expose the idle count without a default. Must be >= 1. |
| `memory.power_down_threshold_ns` | double | the sourced tXP | Power-down entry threshold (ns) for the gap-measured residency. `<= 0` or absent = the generation's sourced tXP (DDR3/DDR4 6 ns, DDR5/LPDDR5 7.5 ns). GDDR6 and HBM have no tabulated tXP: without this key their gap-measured residency is not used and the phase-granular estimate is reported, with a line saying so. |
| `memory.channels_per_die` | int | channels / core dies | 1.12.18, stacked parts (HBM) only: the channel-to-die layout the fabric's TSV crossings are charged under. Channel c (the folded chip slot) sits on core die c / channels_per_die + 1, counted up from the base logic die (0), which holds the hub. Default: channels spread evenly from the bottom (HBM3: 16 channels over 8 core dies = 2 per die). A stated layout (JESD238 leaves the channel-to-die map to the vendor), and the run says so. Must be >= 1; a layout needing more core dies than the stack has is refused (rc 2); ignored, with a warning, on a part that is not stacked. |
| `memory.array_pg` | bool | `false` | Array-periphery power gating over the measured idle residency: retention-free on the NVMs; on SRAM the periphery gates (its leakage to CACTI's Vcc_min/Vdd, 0.35) and the cell array holds its data at retention voltage (its leakage to CACTI's SRAM-cell Vcc_min/Vdd, 0.65), the two split by CACTI's own cell / periphery leakage figures. Refused on every DRAM technology (a DRAM cell must be refreshed, so the array cannot be gated), and refused together with any `cache.cacti.power_gating.*` flag (one leakage gated twice). |
| `memory.nvm_write_budget.enabled` | bool | `false` | The device write-power budget for an NVM array (1.12.114). When on, each of the device's M PE memory interfaces starts a write at most every M x (one write's energy) / budget, so the device's time-averaged write power stays within the budget (shared equally; an idle interface's share is not lent). The budget and the write energy are both supply-side: each NVM write energy carries its write pump's efficiency. PCM, STT_MRAM and RERAM each have a default (below), FEFET, SOT_MRAM and FERAM have none (`memory.nvm_write_budget.mw` must be given; none is published), taken per device (the device as one chip), unscaled; on SRAM or DRAM the option is refused. Off or on, an NVM run prints whether the budget would bind and by how much (`[nvm] write budget`). |
| `memory.nvm_write_budget.mw` | float (mW) | PCM: 90.2; STT_MRAM: 96.0; RERAM: 130.5 | The budget; a given value overrides the default. PCM default: Jiang, Zhao, Yang, Zhang, ISCA 2014, Table 4 (22 nm PCM, 1 GB chip): the RESET charge pump's output, 7 mA at 5 V = 35 mW, drawn at the 0.388 supply efficiency the PCM writes are priced with (Luo, Hu, Shi, Xue, Zhuge, ASP-DAC 2016): 35 mW / 0.388 = 90.2 mW per chip, so the budget and the write energy carry one efficiency. STT_MRAM and RERAM (no chip-level write budget is published for either): the method of Xu et al., HPCA 2015, Sec. 4.3, which gives an NVM chip the write power of a DRAM chip on the same interface, (IDD4W - IDD3N) x VDD from the DRAM records (`params/dram`): STT_MRAM on DDR4 (DDR4-2400 x8, (123 - 43) mA x 1.2 V = 96.0 mW; IPP4W = IPP3N, no VPP increment), RERAM on DDR3 (DDR3-1600 x8, (125 - 38) mA x 1.5 V = 130.5 mW). The device is taken as one chip in every case. |
| `memory.nvm_write_verify.reram_rounds` | float | `13` | Program-verify rounds per RERAM write access (>= 1). Default 13: the open SLC write-verify macro EMBER (TSMC 40 nm, Levy et al., JSSC 2024), whose energy and bandwidth against pulse count give 12.9 and 13.2 rounds per word. With the shipped cell the rounds set the write time and energy through the same macro's measured fits: (0.71 + 6.06 R) ns per bit of a 48-bit word and (41.37 + 27.91 R) pJ per bit, every 48-bit word of an access written in parallel (3.82 us and 404 pJ/bit at 13). A cell file without the fits keeps the earlier rule: the cell pulses per bit scale with the rounds (3.2 per 13 rounds, never below one pulse), the write energy adds one word read per round and the write latency one pulse and one read per round. Reads are unchanged. Part of the NVSim characterisation key. |
| `memory.nvm_write_verify.stt_retries` | string | `independent` | STT_MRAM write-verify retry model. `independent` (default): a 10 ns write fails a bit with probability 0.045 (Dong et al., ISSCC 2018, Fig. 30.2.5a) and each retry fails independently, giving 2.69 rounds and 1.047 pulses per bit over a 512-bit access. `cumulative`: a retry adds to the switching already made (a bit is still unwritten after k rounds with probability 0.045^(2k-1)), giving 2.046 rounds and 1.045 pulses per bit. Part of the NVSim characterisation key. |
| `memory.nvm_write_pump.efficiency` | float or `ideal` | `0.5` | Efficiency of the charge pump that makes the RERAM (2.0 V) and STT_MRAM (1.3 V) write supply from the logic supply; the cell write energy is divided by it. Default 0.5, just under the efficiencies measured on a published on-chip pump (52.3 % conventional and 63.7 % with charge sharing, Huang, Zhang, Yoshihara, IEICE Trans. Fundamentals E95-A, 2012); the 5 V PCM RESET pump of Jiang et al., ISCA 2014 is 21.6 %. `ideal`: the ideal n-stage Dickson pump bound Vw / (ceil(Vw / Vdd) Vdd) (Atmel, US7259612B2; Kashiwase et al., 2002), 0.741 for RERAM and 0.722 for STT_MRAM at 22 nm. A number in (0, 1] replaces it. Applies only when the cell write supply is above the logic supply, and not to the shipped RERAM cell, whose write energy is a measured macro energy that already includes its write supplies. Applies to the FEFET cell too (4.5 and 5 V). Part of the NVSim characterisation key. |
| `memory.nvm_write_pulse.fefet_ns` | float (ns) | `500` | (1.14.39) Length of each of the two pulses of a FEFET write, erase and program. Above 0, at most 1e6. Default 500, measured at +4.5 V and -5 V on 28 nm FeFETs (arXiv 2512.03461). Other published values: 1 us at +-4.5 V (arXiv 2304.03124), the 10 ns range at 4.2 V on a 22 nm chip (Duenkel et al., IEDM 2017). Part of the NVSim characterisation key. |

Per-technology bank counts, and what a request of `banks: 16` actually runs.

`memory.banks` is inert for every DRAM technology: the organisation comes from the
preset (measured on 1.11.83: DDR4 at `banks:` 16, 32, 128, 256 and 1024 gives
byte-identical output, and `banks: 1` differs from `banks: 16` only by the warning
line; DDR3, LPDDR5 and GDDR6 behave the same). Since 1.11.84 the run prints a
warning on every DRAM run whose `memory.banks` differs from the preset's count;
nothing else about such a run changes. (Before 1.11.84 this table claimed that
`banks: 16` ran 16 banks on DDR3, DDR4, DDR5-3200, LPDDR5 and GDDR6; only the
LPDDR5 row was right.)

| technology | minimum per chip | what `banks: 16` actually runs |
|---|---:|---|
| DDR3 | 8 (8 banks/BG x 1 BG) | **64** (8 x 1 x 8 chips/rank) |
| DDR4 | 16 (4 x 4) | **128** (4 x 4 x 8 chips/rank) |
| DDR5 (every grade; until 1.12.141 grade 3200 ran the 8 Gb part: 16 = 2 x 8 per chip, 128 in all) | 32 (4 x 8) | **256** (the 16 Gb part's 8 chips x 32) |
| LPDDR5 | 16 (4 x 4) | 16 -- its preset count is 16, so no substitution |
| GDDR6 | 16 (4 x 4) per channel | 16 per channel, as asked, on each of the device's 2 channels (32 in all); since 1.12.52 the channels are the channel tier, not chips/rank, so no substitution (as LPDDR5) |
| HBM2 | 32 (4 x 8) per channel | **256** |
| HBM3 | 32 (4 x 8) per channel | **512** |

DDR5 joined the substituting group in 1.11.72: its default part moved to
4800B / 16 Gb in 1.11.66 (5600B / 16 Gb in 1.12.18, 4800B again since 1.12.19), and that die carries 8 bank groups of 4 banks
where the 8 Gb die carries 8 of 2. A config that says `banks: 16` on
DDR5 therefore simulates 256, and says so.

### Memory Timing Override

To override the external model (Ramulator2/CACTI/NVSim) for memory parameters, **all 5 values must be provided**:

```yaml
memory:
  timing:
    read_latency_ns: 10.0
    write_latency_ns: 10.0
  energy:
    read_energy_nj: 3.5
    write_energy_nj: 3.5
  power:
    static_power_mw: 100.0
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `memory.timing.read_latency_ns` | double | `-1.0` | Read latency (ns). Part of 5-param override. |
| `memory.timing.write_latency_ns` | double | `-1.0` | Write latency (ns). Part of 5-param override. |
| `memory.energy.read_energy_nj` | double | `-1.0` | Read energy (nJ). Part of 5-param override. |
| `memory.energy.write_energy_nj` | double | `-1.0` | Write energy (nJ). Part of 5-param override. |
| `memory.power.static_power_mw` | double | `-1.0` | Static/leakage power (mW). Part of 5-param override. |

Alternative key names: `memory.timing.subarray_read_ns` (= `read_latency_ns`) and `memory.timing.subarray_write_ns` (= `write_latency_ns`). Giving both names of one value is refused (1.11.106).

**Partial override warning**: Providing fewer than 5 parameters triggers a warning; external models are used instead.

### Memory Controller

```yaml
memory:
  controller:
    type: auto                # auto-derived from technology
    bandwidth: "25.6 GB/s"
    ramulator_config: /path/to/ramulator.yaml
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `memory.controller.type` | string | `"auto"` | Controller type: `auto`, `simple`, `weavesimple`, `ramulator`. `md1`/`weavemd1` were removed (M/D/1 queuing is always active in `simple`): they are accepted with a warning and run `simple`. `ramulator` on a non-DRAM technology is refused (1.11.106; it used to run `simple`). Any other word is refused. Since 1.12.147 a `ramulator` controller that is built (the `HOST_MC` placement) is a replayed controller: Ramulator2 epoch replay, charged in the bound phase, an M/D/1 bootstrap before the first replayed epoch; the weave-timed Ramulator controller is removed. |
| `memory.controller.bandwidth` | string | `""` | Bandwidth with units. Formats: `"25.6 GB/s"`, `"19200 MB/s"`, `"1 TB/s"`, `"6400000 KB/s"`, `"6400"` (bare number = MB/s). A value that does not parse is refused (1.11.106; it used to keep the default with a warning). On SRAM and the NVMs a value above the array's own cap (banks x line / access time from the array model, printed on the `[bw]` line) is refused (1.11.106; it used to be clamped in silence). On a DRAM technology under `simple`/`weavesimple` a value above the part's rank bandwidth is clamped to it with a warning. |
| `memory.controller.bound_latency` | int | `-1` | Bound latency for Weave controllers (cycles). |
| `memory.controller.ramulator_config` | string | `""` | Path to custom Ramulator2 YAML config. Overrides auto-generated config. |
| `memory.controller.write_high_watermark` | float | `0.6667` (32/48) | Since 1.12.18. Write-drain mode: the replayed (Ramulator2) controller enters write mode when its write queue holds more than this fraction of its size, or when no read is pending. Outside write mode reads beat writes; inside it writes win; a lone candidate always issues; row hits first within the chosen direction. The default is the published 32-of-48 high water mark (Chatterjee et al., "Staged Reads", HPCA 2012, Table 1 p.2 and p.6). The queue is Ramulator's 32 entries per channel, scaled by the banks per channel when the PEs sit below the channel tier (bank-parallel controller: 32 x banks per channel). Applies to every emitted Ramulator controller; ignored with `ramulator_config`. Must satisfy 0 < low < high <= 1. |
| `memory.controller.write_low_watermark` | float | `0.3333` (16/48) | Since 1.12.18. Write mode ends when the write queue holds less than this fraction of its size while a read is pending. Default: the published 16-of-48 low water mark (same source). |
| `memory.controller.host_interleave_bytes` | int or `auto` | `auto` | Since (1.12.282). How a host page that no element has placed is laid over the shared array's units when the device is the host's memory (a co-simulation, a no-offload baseline), at `SUBARRAY`, `BANK` and `BANK_GROUP` placement. `auto` takes the technology's part record (`host_interleave_bytes` in `params/dram/<tech>.yaml`: DDR5 `256`, every other technology `4096`). `4096` puts each page on one unit, page by page (1.12.146); a power of two from `64` to `2048` spreads chunks of that size over the bank groups first (on HBM the channels next), then the banks, ranks and channels, as a host memory controller interleaves them, and keeps each bank's chunks in order on its rows. Written under the device's `memory.controller`. Pages an element has placed keep the element's layout. The run logs the value and its source. |

**Auto-derivation rules** (when `type: auto`):
- DRAM technologies -> `ramulator` (cycle-accurate Ramulator2, by epoch replay: the PE memory interfaces' replay, or at `HOST_MC` the replayed host-side controllers, since 1.12.147)
- SRAM -> `simple` (fixed latency from CACTI)
- NVM (STT-MRAM, PCM, ReRAM, FeFET, SOT-MRAM) -> `simple` (fixed latency from NVSim)
- In-order/out-of-order cores auto-upgrade a `simple` controller to `weavesimple`

---

## Cache Configuration

Written in the node (`system.devices[]`, for a memory without PEs `system.memories[]`
where the block applies) since 1.12.8; a block at the left margin is ignored with a
warning (see [Configuration Shape](#configuration-shape-1128)).

```yaml
cache:
  l1d:
    size_kb: 32
    ways: 8
  l1i:
    size_kb: 16
    ways: 4
  l2:
    enabled: true
    size_kb: 2048
    ways: 16
    count: 1               # >1 = clustered L2s
  l3:
    enabled: false
    size_kb: 4096
    ways: 16
```

### Cache-Wide Keys

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `cache.mode` | string | `rw` | Mode of the characterization cache (the warehouse of CACTI/NVSim results, not a simulated cache): `rw`, `ro`, `wo` or `off`, with the aliases `on` (= `rw`), `read-only` / `readonly` (= `ro`), `write-only` / `writeonly` (= `wo`) and `none` / `disable` / `disabled` (= `off`), any case. Any other word is refused (1.11.106; it used to run `rw` in silence), whether it comes from this key, `--cache` or `PIMID_CACHE_MODE`. The command line (`--cache`, `--no-cache`) wins over the environment, which wins over this key. See [cache_warehouse.md](cache_warehouse.md). |
| `cache.dir` | string | `<pimid>/cache` | Warehouse root directory. Absent: `cache/` in the PIMID tree, located from the running binary. `--cache-dir` and `PIMID_CACHE_DIR` override it. |
| `cache.enabled` | bool | `true` | `false` = `mode: off`. Read only when `cache.mode` is absent. |
| `cache.pg` | bool | follows `pim.pe.pg` | Whether the shared L2/L3 power-gate (over their own measured residency) when `pim.pe.pg` gates the PEs. It takes effect only together with `pim.pe.pg: true` in a device run: `false` then keeps the shared caches ungated; with `pim.pe.pg` off nothing is gated, whatever this key says. Read outside the `cache.l2` block since 1.11.106 (it used to be read only when a `cache.l2` section was present). |

### L1 Data Cache (`cache.l1d`)

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `cache.l1d.size_kb` | int | `32` | L1D size in KB. |
| `cache.l1d.ways` | int | record (`8`) | L1D associativity. Absent: the cache record's (`params/cache/default.yaml`). |
| `cache.l1d.banks` | int | record (slice rule) | Banks CACTI characterises the level with. Absent: the cache record's slice rule, clamp(size / 2 MB, 1, 32), so one bank at 2 MB and below; an integer fixes the count. A count outside CACTI's 1..32 is refused. A cache above 64 MB is built as 2 MB slices of one bank each and does not use the key. |
| `cache.l1d.latency_ns` | double | `-1.0` | Override CACTI-derived latency (ns). Requires all 3 override params. |
| `cache.l1d.energy_nj` | double | `-1.0` | Override access energy (nJ). |
| `cache.l1d.static_power_mw` | double | `-1.0` | Override leakage power (mW). |

### L1 Instruction Cache (`cache.l1i`)

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `cache.l1i.size_kb` | int | `16` | L1I size in KB. |
| `cache.l1i.ways` | int | record (`4`) | L1I associativity. Absent: the cache record's. |
| `cache.l1i.banks` | int | record (slice rule) | As `cache.l1d.banks`, for the L1I. |
| `cache.l1i.latency_ns` | double | `-1.0` | Override latency (ns). |
| `cache.l1i.energy_nj` | double | `-1.0` | Override energy (nJ). |
| `cache.l1i.static_power_mw` | double | `-1.0` | Override leakage (mW). |

### L2 Cache (`cache.l2`)

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `cache.l2.enabled` | bool | `true` | Enable L2 cache. |
| `cache.l2.size_kb` | int | `2048` | L2 size in KB (per instance if clustered). |
| `cache.l2.ways` | int | record (`8`) | L2 associativity. Absent: the cache record's 8 (since 1.11.95; the device-run timing model used to build 16 ways while McPAT priced 8). |
| `cache.l2.banks` | int | record (slice rule) | As `cache.l1d.banks`, for the L2. |
| `cache.l2.index_hash` | string | `auto` | (1.14.54) How a line's set is picked: `auto` (default since 1.14.62), `h3` when more than one core shares one instance of the cache and `none` otherwise; `none`, the low bits of its address (the old behaviour); `h3`, a hash of the address, as large shared caches of real processors do. With `none`, elements whose data start at the same offset of equally spaced slots share the same few sets, and more elements than ways evict each other's lines. On a node of `system.devices[]` also `cache.l2_index_hash`. |
| `cache.l2.count` | int | `1` | Number of L2 instances. `>1` = clustered (independent L2s). |
| `cache.l2.latency_ns` | double | `-1.0` | Override latency (ns). |
| `cache.l2.energy_nj` | double | `-1.0` | Override energy (nJ). |
| `cache.l2.static_power_mw` | double | `-1.0` | Override leakage (mW). |

### L3 Cache (`cache.l3`)

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `cache.l3.enabled` | bool | `false` | Enable L3 cache (requires L2 to be enabled). |
| `cache.l3.size_kb` | int | `4096` | L3 size in KB. |
| `cache.l3.ways` | int | record (`16`) | L3 associativity. Absent: the cache record's. |
| `cache.l3.banks` | int | record (slice rule) | As `cache.l1d.banks`, for the L3. |
| `cache.l3.index_hash` | string | `auto` | (1.14.54) How a line's set is picked: `auto` (default since 1.14.62), `h3` when more than one core shares one instance of the cache and `none` otherwise; `none`, the low bits of its address (the old behaviour); `h3`, a hash of the address, as large shared caches of real processors do. With `none`, elements whose data start at the same offset of equally spaced slots share the same few sets, and more elements than ways evict each other's lines. On a node of `system.devices[]` also `cache.l3_index_hash`. |
| `cache.l3.latency_ns` | double | `-1.0` | Override latency (ns). |
| `cache.l3.energy_nj` | double | `-1.0` | Override energy (nJ). |
| `cache.l3.static_power_mw` | double | `-1.0` | Override leakage (mW). |

**Cache override rule**: All 3 params (`latency_ns`, `energy_nj`, `static_power_mw`) must be provided per cache level to override CACTI. Partial overrides are ignored with a warning.

**Note**: `alu_core` PEs skip cache hierarchy creation entirely (no L1/L2/L3).

### CACTI Search (`cache.cacti`)

CACTI's design-space search and its power-gating model, as knobs (1.11.95).
They apply to every CACTI solve PIMID makes through its CACTI wrapper (the
cache latencies and the SRAM array). The defaults are CACTI's shipped
`cache.cfg`, and every run prints the search it used on a `[cacti] search:`
line.

```yaml
cache:
  cacti:
    objective: "0:0:0:100:0"
    deviate: "20:100000:100000:100000:100000"
    optimize: ED2
    power_gating:
      array: false
      perf_loss: 0.01
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `cache.cacti.objective` | string | `"0:0:0:100:0"` | CACTI's optimisation weights as five integers `d:dp:lp:ct:a` (delay, dynamic power, leakage power, cycle time, area: the `cache.cfg` order). Anything else is refused (rc 1). |
| `cache.cacti.deviate` | string | `"20:100000:100000:100000:100000"` | CACTI's maximum allowed deviation per term, in the same five-integer form. |
| `cache.cacti.optimize` | string | `ED2` | Search target: `ED2` (or `ED^2`), `ED` or `NONE`. Anything else is refused (rc 1). |
| `cache.cacti.power_gating.array` | bool | `false` | CACTI power-gates the array inside the characterisation. |
| `cache.cacti.power_gating.bitline_floating` | bool | `false` | CACTI floats the bitlines of an idle array. |
| `cache.cacti.power_gating.wordline` | bool | `false` | CACTI gates the wordline drivers. |
| `cache.cacti.power_gating.columnline` | bool | `false` | CACTI gates the column lines. |
| `cache.cacti.power_gating.interconnect` | bool | `false` | CACTI gates the interconnect. |
| `cache.cacti.power_gating.perf_loss` | double | `0.01` | The delay CACTI's gating may cost, as a fraction; must lie in (0, 1) (refused otherwise, rc 2). |

The `power_gating` flags read as booleans since 1.11.106 (`0`/`1` accepted,
any other non-boolean refused; such a value used to become `false` in
silence). Any flag on together with `memory.array_pg: true` is refused (rc 1):
one leakage cannot be reduced twice, by CACTI's gating inside the
characterisation and by PIMID's residency-based gating outside it.

---

## NoC Configuration

Written in the node (`system.devices[]`, for a memory without PEs `system.memories[]`
where the block applies) since 1.12.8; a block at the left margin is ignored with a
warning (see [Configuration Shape](#configuration-shape-1128)).

```yaml
noc:
  topology: MESH_2D
  routing: XY
  model: detailed
  router_pipe_stages: 1
  link_latency: 1
  vcs_per_vnet: 4
  buffers_per_vc: 4
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `noc.topology` | string | `"MESH_2D"` | Network topology: `MESH_2D` (alias `MESH`), `TORUS_2D`, `RING`, `CROSSBAR`, `FAT_TREE`, `BUS`, `H_TREE` or `CUSTOM`, in any case, for every memory family. Any other word is refused (1.11.106; on an SRAM/NVM device it used to run a 1 x N mesh with XY routing in silence). A DRAM device then applies its own rule: the tier tree, or the in-die `MESH_2D` / `RING` / `CROSSBAR` of 1.11.103. An SRAM or NVM device at the `BANK` placement with the key absent (or `H_TREE`) is built as its elements' local groups under the die; a named flat fabric as that fabric (1.12.247). See [NoC Topologies](#noc-topologies). |
| `noc.routing` | string | `""` | Routing algorithm. Empty = auto-derived from topology. See [Routing Algorithms](#routing-algorithms). |
| `noc.model` | string | `"detailed"` | Network model: `detailed` (Garnet cycle-accurate; the default) or `analytical` (closed-form hop-count + M/D/1 + MLP). No other values are accepted. |
| `noc.router_pipe_stages` | int | `1` | Pipeline stages of every router (cycles a flit spends in a router): the detailed network's routers on every topology, the analytical model's per-hop router term and the analytical DRAM hierarchy at every level, and the router stages priced. At least 1. Per level, a topology file's `pipe` line overrides it (see [network.md](network.md#topology-file-noctopology_file)). |
| `noc.router_latency` | int | - | The old name of `noc.router_pipe_stages`, read as it with a NOTE; giving both is refused. |
| `noc.link_latency` | int | `1` | Link traversal latency in cycles. |
| `noc.mlp` | int | 1 | Memory-level-parallelism intensity `M` of the analytical model (`t_eff = max((L + W_q)/M, P*D/c)`). Absent: 1 for every core: `alu_core` and `in_order_core` have one access outstanding, and `ooo_core` overlaps its accesses itself (1.14.6 to 1.14.66: the L1D fill buffers for `ooo_core`, which counted its overlap twice; before 1.14.6: 10 for every core on a DRAM device). The packet header's tag field and the shared-bank wait's bound keep 10 on a DRAM device in both models. Under the analytical model a DRAM PE's local accesses are those to the unit it is attached to (since 1.14.6); the other units of its slot take the analytical remote path, as the detailed model routes them. Must be >= 1: a smaller value is refused (1.11.106; it used to be clamped to 1 in silence). |
| `noc.vcs_per_vnet` | int | `4` | Virtual channels per virtual network. |
| `noc.vc_reuse` | string | `queue` | (1.14.27) When a virtual channel (VC) of a detailed network takes the next packet. `credit`: after the credit of the last packet's tail has come back from the receiver, so a link carries at most (VCs of the class) x (flits per packet) per credit round trip. `queue`: as soon as that tail has been sent and the receiver's buffer has room; packets then queue in the VC. The VC count, the buffers and their priced area are the same. `credit` is the rule of earlier releases. See [network.md](network.md#virtual-channel-reuse). |
| `noc.virtual_channels_per_vn` | int | `4` | The same setting as `noc.vcs_per_vnet` under its other name; giving both is refused (1.11.106). |
| `noc.buffers_per_vc` | int | unset | Buffers per virtual channel: every buffer of the device network takes it, as given. Unset (the default): each link's buffer holds its credit round trip, on every detailed fabric ([network.md](network.md#buffer-depth)). Earlier releases built max(this, one data packet): `5` reproduces their depth at the default 576-bit messages and 128-bit flits. |
| `noc.single_path_as_link` | bool | `true` | (1.12.231): on the detailed DRAM tree, a node with exactly two attachments (its parent and one router child, or its parent and one endpoint) whose two links have the same width and clock is built as part of a link, not as a router: one link to the first router above, its latency the sum of the links it replaces, its credits returning in one cycle. The power model prices the routers and the links that are built. A two-attachment node where the width or the clock changes stays a router, and so do the root and the in-die fabric's nodes. `false`: every node is built as a router and priced as one. A `CUSTOM` topology file is built as written. |
| `noc.levels_from_part` | bool | `false` | (1.14.21): take each level's kind (bus or router) from the part record's `network.levels` block (`params/dram/<tech>.yaml`), and with it the bus's timing from the record's `timing_preset`. Off: every level a router. A technology whose record has no `network:` block (or lifts no column command above the element) is refused with it; every shipped record has both, LPDDR5's column commands since (1.14.22). See `network.md`, Shared buses. |
| `noc.levels.<level>.kind` | string | unset | (1.14.21): `bus` or `router` for this level; overrides the part record. A `bus` alone turns the shared-bus model on for that level (the timing still comes from the record's `network.levels.<level>.ramulator_level`; a level with none is refused). A level at or below the element's tier stays a router (the controller prices it). |
| `noc.mpi_pair_window_epochs` | int | `8` | (1.12.237): thread-MPI under `detailed`: a remote access's two messages are priced at their own source-destination pair's mean measured latency over this many of the newest wholly folded epochs (`simulation.det_epoch_phases` phases each); a pair with no sample in the window pays the ladder cost of its distance. At least 1. See network.md, "Thread-MPI per-access pricing". |
| `noc.fabric_clock_mhz` | double | the fastest inner level clock | (1.12.236): the clock the generated DRAM tree's detailed network runs at, its own clock domain. Default: the fastest inner level clock (subarray, bank, bank group) of the memory's hierarchy. Links cost the analytical hierarchy's per-level fixed latency and router stages one cycle of their level's clock, both converted to fabric cycles and rounded up. Must be above 0. Other topologies and the host network run at the device clock. See network.md, "Fabric clock". |
| `noc.topology_file` | string | `""` | The network's file for `noc.topology: CUSTOM` on an SRAM, PCM, ReRAM, FeFET, SOT-MRAM or STT-MRAM device with the detailed network, and for `--method synthetic` with a schedule. Since 1.14.33 refused (rc 2) everywhere else: on a DRAM device, whose network is the generated tree, with `noc.model: analytical`, and with another topology. Before, the file was ignored there. See [network.md](network.md#topology-file-noctopology_file). |
| `noc.routing_table_file` | string | `""` | Refused since 1.14.33 (rc 2). No release read the file: PIMID computes the routes from the network's links and their weights. |
| `noc.ring_direction` | string | `bidirectional` | `RING` direction: `bidirectional` (`bi`) or `unidirectional` (`uni`), any case. Any other word is refused. |
| `noc.clock_mhz` | int | unset | Sets the whole device clock (`sys.frequency`), not a separate NoC clock domain: the element, its caches and every fabric that runs at the device clock. The generated DRAM tree's network has its own clock (`noc.fabric_clock_mhz`). Overrides `system.frequency_mhz` and `pim.pe.frequency_mhz`; the run prints a NOTE naming the key it overrode. |
| `simulation.dram_trace_out` | path | (off) | (1.14.21): write a CSV of every DRAM request (`.gz`: compressed) and a `part.json` beside it; see network.md. The runner allows only a folder under its runs directory. |
| `simulation.dram_trace_commit` | string | (unrecorded) | (1.14.21): the commit text written in the trace header. |
| `noc.flit_size_bits` | int | `128` | Garnet flit width in bits, a multiple of 8 between 8 and 4096 (refused otherwise, rc 1). Absent on an SRAM, PCM, ReRAM, FeFET, SOT-MRAM or STT-MRAM device at `BANK` with no flat topology named: the bank's access width (the die's link width, 512 bits for a 64 B line). Reaches Garnet's network-interface flit and the topology emitter (a ladder rung runs at its true width up to the flit). |
| `noc.header_bits` | int | `64` | Data-message header in bits. The derived data message is `system.cache_line_size` x 8 + this (576 bits for 64 B lines). Must be >= 0. |
| `noc.data_message_bits` | int | derived | Data-message size in bits. `0` or absent = `system.cache_line_size` x 8 + `noc.header_bits`. Sets a packet's flit count (message bits / flit width). |
| `noc.control_message_bits` | int | `64` | The size of the device fabric's control messages (Garnet's Control class): a remote read's request and a remote write's ack, each PIMID's 64-bit header word alone. Another value is moved by the timing and the flit counts, with a warning: the measured wire activity counts the 64-bit word. |
| `noc.pg` | bool | `false` | Power-gate the device fabric over its measured idle residency. |

### Numbers from synthesis and place-and-route (`implementation`)

(1.14.27) The PE's clock, its energy, and the latency and energy of the in-memory links come from the configuration and from the power model.
`implementation` takes chosen ones from a table written by a synthesis and place-and-route run instead. Without the block, and with everything
`analytical`, no result differs.

```yaml
implementation:
  source: spr                                        # for every quantity not named below
  table: examples/tables/implementation_table.yaml
  link_energy: analytical                            # this one stays with the power model
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `implementation.source` | string | `analytical` | `analytical` (the configuration and the power model) or `spr` (the table), for every quantity not given on its own. |
| `implementation.table` | string (path) | - | The table file, relative to the working directory. Required when a quantity is `spr`. |
| `implementation.pe_clock` | string | `source` | The PE clock: `timing.pe_clock_mhz` of the table as `pim.pe.frequency_mhz` (whole MHz, rounded down). |
| `implementation.pe_energy` | string | `source` | Dynamic energy and leakage of the table's `pe.*` entries. |
| `implementation.link_latency` | string | `source` | `timing.links` of the table as `noc.levels.<level>.latency_ns`. |
| `implementation.link_energy` | string | `source` | Dynamic energy and leakage of the table's `noc.*` and `bridge.*` entries. |
| `implementation.area` | string | `source` | The areas of all entries. |

The table names its `design`, `standard`, `pe_type`, `isa`, `kit`, `corner` and `source`, and has `timing` (`pe_clock_mhz`, `links`) and `components` (the entries of
`power.component_table`, [power.md](power.md)). A run on another memory standard, PE type or instruction set is refused, as is a quantity with two sources
(`spr` and the key it stands for) and a quantity the table lacks. Each run prints one line per quantity with its source.

### Per-Level Overrides (`noc.levels`)

The 7-level memory hierarchy can have per-level network overrides:

```yaml
noc:
  levels:
    bank:
      model: simple
      link_width_bits: 128
      frequency_ghz: 2.4
    chip:
      model: detailed
      virtual_channels_per_vn: 8
```

Valid level names: `subarray`, `bank`, `bank_group`, `chip`, `rank`, `channel`, `system`.

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `noc.levels.<level>.model` | string | `"detailed"` | Per-level model: `detailed` (default) or `simple` (per-level analytical path). |
| `noc.levels.<level>.link_width_bits` | int | `-1` | Link width in bits. `-1` = auto from technology; with `noc.levels_from_part: true`, auto = the part record's `network.levels.<level>.width_bits` where the record gives one (the run prints each width and where it came from). On the tree of a DRAM a link of the level moves width x `frequency_ghz` / fabric clock bits per network clock, at most `noc.flit_size_bits`, and the setting changes the links of that level only (since 1.14.47; before, one for a subarray, bank or bank group set the links of all three). The power model prices these three levels at one width. |
| `noc.levels.<level>.frequency_ghz` | double | `-1.0` | Link frequency in GHz. `-1` = auto: on the tree of a DRAM the clock that gives the level its data rate (transfers per second). |
| `noc.levels.<level>.latency_cycles` | int | `-1` | Latency of one link of the level, in cycles of the level's clock, on both networks. Absent: the level's own. |
| `noc.levels.<level>.latency_ns` | double | absent | (1.14.27) The same in ns, rounded up to whole cycles of the level's clock. Not together with `latency_cycles`. |
| `noc.levels.<level>.topology` | string | `""` | The topology whose mean hop count this level has in the latency ladder: `bus`, `crossbar`, `point-to-point`, `ring`, `mesh_2d`, `torus_2d`, `fat_tree` or `h_tree`; another word is refused (rc 2, since 1.14.27). A topology that does not fit the level's node count keeps the default, with a warning. With more than one hop, the level's routers do not skip a pipeline stage (`router_bypass`). Which links and routers the network has does not change: `noc.levels.<level>.kind` (a shared bus or a router) and `noc.topology_file` change that. |
| `noc.levels.<level>.router_latency` | - | - | Refused at load: router timing is pipeline stages (`noc.router_pipe_stages`; per level, the topology file's `pipe` line). |
| `noc.levels.<level>.router_pipeline` | - | - | Refused at load, as `router_latency`. Its names (`full`, `reduced`, `simple`, `minimal` = 4, 3, 2, 1 stages) never reached a latency. |
| `noc.levels.<level>.router_bypass` | bool | true | A router at this level, when the level is single-hop (a bus or crossbar, or one node), takes one pipeline stage fewer when it has more than one. Both the analytical hierarchy and the generated DRAM tree of the detailed network apply it. |
| `noc.levels.<level>.virtual_networks` | int | `-1` | Virtual networks. |
| `noc.levels.<level>.virtual_channels_per_vn` | int | `-1` | VCs per virtual network. |
| `noc.levels.<level>.input_buffer_depth` | int | `-1` | Input buffer depth of the routers at this level: the analytical DRAM hierarchy's, and on the detailed network the buffers per VC of the routers the tree (or a `CUSTOM` file's `rlevel` lines) puts at this level, as given. `-1` = the network's rule. |
| `noc.levels.<level>.output_buffer_depth` | int | `-1` | Output buffer depth: the analytical DRAM hierarchy's, and on the detailed network the buffers per VC fed by the links that leave this level's routers (the receiving level's `input_buffer_depth` wins). `-1` = the network's rule. |

### Bridge Overrides (`noc.bridges`)

Bridges connect adjacent hierarchy levels. Each can have independent model and parameters:

```yaml
noc:
  bridges:
    bank_bankgroup:
      model: simple
      lower_width_bits: 64
      upper_width_bits: 8
      latency_ns: 1.0
    chip_rank:
      model: detailed
```

Valid boundary names: `subarray_bank`, `bank_bankgroup`, `bankgroup_chip`, `chip_rank`, `rank_channel`, `channel_system`.

(`noc.gateways` is the deprecated name of `noc.bridges`, read with a warning when `noc.bridges` is absent; giving both is refused since 1.11.106.)

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `noc.bridges.<name>.model` | string | `""` | Bridge model: `simple`, `detailed`, or `""` (auto). `md1` accepted as alias for `simple`. |
| `noc.bridges.<name>.count` | int | - | Refused at load (rc 2, "parsed but NOT IMPLEMENTED", since 1.11.57): the bridge override interface carries router and link parameters only, so a bridge count would change nothing. |
| `noc.bridges.<name>.lower_width_bits` | int | `-1` | Lower-side link width in bits. |
| `noc.bridges.<name>.lower_frequency_mhz` | double | - | Refused at load, as `count`: no bridge clock reaches the model. |
| `noc.bridges.<name>.upper_width_bits` | int | `-1` | Upper-side link width in bits. |
| `noc.bridges.<name>.upper_frequency_mhz` | double | - | Refused at load, as `count`. |
| `noc.bridges.<name>.fifo_depth` | int | - | Refused at load, as `count`: no FIFO depth reaches the model. |
| `noc.bridges.<name>.latency_ns` | double | `-1.0` | Bridge base latency in nanoseconds. |
| `noc.bridges.<name>.latency_cycles` | int | `-1` | Bridge latency in cycles (backward compat). |
| `noc.bridges.<name>.width_bits` | int | `-1` | Single-width field (sets both lower + upper). |
| `noc.bridges.<name>.router_bypass` | bool | - | The bridge's router; unset, as `noc.levels.<level>.router_bypass`. |
| `noc.bridges.<name>.virtual_networks` | int | `-1` | As `noc.levels.<level>.virtual_networks`, for the bridge's router. |
| `noc.bridges.<name>.virtual_channels_per_vn` | int | `-1` | As `noc.levels.<level>.virtual_channels_per_vn`. |
| `noc.bridges.<name>.input_buffer_depth` | int | `-1` | As `noc.levels.<level>.input_buffer_depth`. |
| `noc.bridges.<name>.output_buffer_depth` | int | `-1` | As `noc.levels.<level>.output_buffer_depth`. |
| `noc.bridges.<name>.router_latency`, `noc.bridges.<name>.router_pipeline` | - | - | Refused at load, as on a level (also under `noc.gateways`): router timing is pipeline stages (`noc.router_pipe_stages`). |

**Bridge latency formula**: `base_latency + max(ingress_time, egress_time)`, where ingress/egress depend on link width and frequency.

---

## Simulation Parameters

```yaml
simulation:
  phase_length: 10000
  max_instructions: 1000000000000
  stats_interval: 100000
  parallel: true
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `simulation.parallel` | bool | `true` | Parallelize the simulation whenever it is safe to do so; `false` forces a serial simulation. Since 1.12.123 the timing plugin runs the cores of a shared-memory run (serial, OpenMP, co-simulation) one at a time in a fixed order (see [architecture.md](architecture.md), "A parallel workload is timed by the model"), whatever this key says; the key still sizes the scheduler that order runs in, and the results do not depend on it. MPI workloads are always simulated serially (one rank at a time, in the fixed rank order since 1.12.126) regardless of this key; it is accepted today and starts being honored when parallel MPI simulation becomes safe. |
| `simulation.phase_length` | int | `10000` | ZSim phase length, in core cycles: each core advances this many of its own cycles per phase (the scheduler's bound-weave quantum); (1.12.277, (1.12.283)): in an offload co-simulation whose device elements run on another clock than the host cores, the device elements advance this x f_dev / f_host of theirs (fewer on a slower device, more on a faster one), so a phase is one stretch of time on both sides. Since 1.12.227 the DRAM epoch replay's epoch does not follow it: it is set in cycles, `simulation.dram_epoch_cycles`. A run whose region of interest is shorter than one phase prints a `[roi] WARNING` line: its run time can be far off, so use a larger input or compare with a shorter phase. |
| `simulation.max_instructions` | long | `1000000000000` | Runaway guard: total-instruction budget across all cores; the run terminates (rc=0, stats dumped) when reached. The default (1e12) is effectively unlimited -- if you lower it, make sure it exceeds the workload's full instruction count, or the run is silently truncated mid-kernel (watch for "Max total instructions reached" in the log / a missing BENCH_DONE). |
| `simulation.stats_interval` | int | `100000` | Statistics collection interval. |
| `simulation.det_closed_loop` | bool | `true` with a detailed network | (1.14.27) With `noc.model: analytical`, `false` turns off the replay of shared SRAM and non-volatile banks (on by default since 1.14.45) and the wait for them is estimated. The detailed network's replay as a closed loop: an access is issued when the one it waited for has actually returned, plus the PE's own time, and the network runs on from phase to phase. In a single-process run the DRAM controller's replay runs inside the loop; with message passing a bank serves one request after the other, at the mean service time and latency the controller measured. A PE is charged the path's unloaded latency, the memory's own time and half of the wait its last accesses met beyond them; the rest is settled on its clock at the next phase barrier, and at the end of the run (see [Closed-loop replay](network.md#closed-loop-replay)). With `false`, the rule of earlier releases, a phase's packets are injected at their recorded times on an empty network, and under load the measured latency swings with the latency charged before. The first phase after a jump in load is still priced at the old load, so a run of a few tens of phases is more exact with a shorter `simulation.phase_length` (2000). Replaces `simulation.det_load_pricing` (not together). Off by default when `simulation.det_load_pricing` or `simulation.det_feedback_damping` is given, and with `pim.relay`, which cannot run with it. |
| `simulation.validity_report` | string | `on` | `on`: the run ends with lines starting `[validity]`: each parameter record it read, the checks its validation record lists (test, result, tolerance, source, release), and a warning for each configuration value outside a range a check covered (see [validity.md](validity.md)). `off`: no such lines, and the records are not read. |
| `simulation.det_epoch_phases` | int | `1` | Epoch length, in phases, of the epoch-frozen NoC feedback (and, until 1.12.145, of the DRAM epoch replay) under `detailed`: thread-MPI and, since 1.12.18, single-process runs (serial, OpenMP, co-simulation OpenMP). Records are stamped on the core's ROI-relative clock (single-process: a device PE's origin starts at its own baseline at roi_begin and travels with its clock -- a PE synced to a waker or a lock releaser takes that core's origin, so PEs joined by a sync share one axis; co-simulation: counted from the host's offload doorbell; host cores keep their own baseline), folded at the consistent cut at the phase barrier (sleeping, exited and vacated cores exempt), and an access in epoch k is priced from epoch k-2's frozen per-pair NoC table and DRAM service latency (the read lag absorbs the up-to-one-phase skew between cores; see [network.md](network.md)). START-UP bias: the first 2 x det_epoch_phases x phase_length cycles of the ROI (20k PE cycles at the defaults) are priced from the bootstrap (the NoC table frozen at the ROI baseline, the analytical DRAM service). The default is 1 since 1.12.187 (it was 4): with 4-phase epochs a burst measured in one epoch was charged to every access of the next 40 000 cycles, and on a few shared lines read by every PE the charge settled in one of two states that a few hundred start-up instructions decided (device OpenMP gemv on HBM3: 53 660 or 88 066 cycles); one-phase epochs follow the load, as the DRAM replay's do. Single-process run time (roiWallSource 3): the latest ROI end on the cores' own clocks, the axis the records carry. Larger = looser, with more lag; `1` = per phase. Must be >= 1. Handed to the timing plugin as `PIMID_DET_EPOCH_PHASES`, which the key overrides. Since 1.12.145 the DRAM epoch replay has its own epoch, `simulation.dram_epoch_phases`; since 1.12.227 it is set in cycles, `simulation.dram_epoch_cycles`. |
| `simulation.device_tables` | string | `ptm` | Since 1.14.9: the device tables CACTI, McPAT and NVSim read. `ptm` (default): tables built from the Predictive Technology Model's device cards, all measured the same way (SPICE with Xyce: drive and leakage currents at 300-400 K, threshold, gate capacitance, and the drive resistance fitted to each device's FO4 delay): planar bulk cards at 22, 32, 45, 65 and 90 nm and multi-gate (FinFET) cards at 14, 10 and 7 nm, a node between two tables blended linearly. A device class with no card (the low-operating-power class; the low-standby-power class at 65 and 90 nm) is CACTI's ITRS column scaled by that node's measured high-performance correction. `itrs`: CACTI's ITRS projections as 1.13 and before read them (22-90 nm; below 22 nm the 22 nm table), to reproduce earlier results. `PIMID_DEVICE_TABLES` in the environment wins, for one run. |
| `simulation.fin_pitch` | string | `drawn` | Since 1.14.10: the fin pitch the 7, 10 and 14 nm PTM FinFET device tables divide per-fin capacitance and current by (and size the 6T SRAM cell's transistor widths from). `drawn` (default): `0.027 um x F_geo(N) / F_geo(7)` (27.0, 32.3 and 38.2 nm at 7, 10 and 14 nm), matching the ASAP7 layout geometry CACTI and NVSim draw widths at (`F_geo`). `ptm`: each PTM-MG card's own fin pitch (22, 28 and 32 nm at 7, 10 and 14 nm, read from `external/cacti/tech_params/ptm_fin/`). Affects 7-16 nm (and any other node below 22 nm blended with the 14 nm table) under `simulation.device_tables: ptm` only; 22-90 nm tables are untouched, and under `itrs` the key has no effect. `PIMID_FIN_PITCH` in the environment wins, for one run. |
| `simulation.det_load_pricing` | bool | `true` | (1.14.21) The detailed model prices an access from the measured load: an epoch whose load exceeded the bottleneck's capacity (or whose replay still carried such a backlog) is not priced from its measured mean latency, which is a flood's backlog, but at the pair's unloaded latency plus the closed-loop wait (see network.md, "Load pricing"); an epoch within capacity keeps its measured means. `false` restores the pre-1.14.21 pricing from the mean latency measured two epochs earlier. |
| `noc.bus_line_bursts` | string | `auto` | (1.14.23, bus option) The data bursts one line message books on a bus. `auto`: ceil(line bits / the bits of one burst), the burst being the level's width in force (the part record's `network.levels.<level>.width_bits`, or the run's `link_width_bits`; inside a chip, a wider `pim.mc.chip_internal_width_bits`): a PE's 64 B line is 8 bursts on a DDR4 x8 chip's bank-group and chip buses, 1 on the 512-bit channel. `one`: one burst per message whatever its size, as before 1.14.23. The run prints the bursts per level in its `[bus] data bursts per 64-B line message` line (see network.md, "Shared buses"). |
| `noc.bus_arbitration` | string | `round_robin` | (1.14.27, detailed model) The order in which a shared bus serves its input ports. `round_robin`: from the port after the last served, with one pointer for both directions, so a read that comes down puts the writes back to the first port, and with `noc.bus_starve_clocks` those of the last ports can wait very long. `least_recent`: the port longest unserved first. |
| `noc.bus_channels` | int | `0` | (1.14.27, bus option, detailed model) Virtual channels per virtual network on every link with a shared bus at one end. A DRAM bus is scheduled and has no virtual channels; with few of them, lines that wait for a later bus keep other lines from a free one, and the bus loses rate. They exist in the simulation only: area and power take `noc.vcs_per_vnet`, and so do the links between two routers. `0`: `noc.vcs_per_vnet` everywhere. |
| `noc.bus_refresh` | bool | `true` | Since 1.14.24 (bus option). Every shared bus is idle for tRFC once per tREFI, the DRAM's all-bank refresh, in both network models. In the detailed model a line starts only if all its bursts fit before the next refresh; since 1.14.27 each later burst is checked too, so none runs into it. `false`: no refresh on the buses, as 1.14.23. |
| `noc.bus_starve_clocks` | int | `0` | (1.14.27, bus option, detailed model) DRAM clocks for which one direction of a shared bus may wait only for the bus to turn before it is critical: then no line of the other direction starts until `noc.bus_run_lines` of its lines have started or none is waiting. `254` is a shipping DDR controller's reset value (see network.md, "Shared buses"). `0`: no bound, and a line can wait as long as the other direction keeps coming. With `noc.det_bus_lane_state: path` the default is `254` and the limit also holds for a line that later lines overtake (since 1.14.34; before, `path` ignored the key). |
| `noc.bus_run_lines` | int | `15` | (1.14.27, with `noc.bus_starve_clocks`) The most lines a critical direction starts before the other may start one. `15` is the same controller's reset value. Must be 1 or more. |
| `noc.det_bus_data_first` | bool | `true` | (1.14.0, bus option, detailed model) A detailed bus grants data bursts first: a flit that starts no data burst (a read's request, a write's acknowledgement, a line message's head flit) does not take the bus's cycle, and in an input port a burst that may start goes before such a flit. `false`: one flit of any kind per cycle, round-robin over the bus's ports and a port's virtual channels, as 1.14.24 (see network.md, "Shared buses"). |
| `noc.det_bus_lane_state` | string | `last_burst` | (1.14.27, bus option, detailed model) How a detailed DRAM bus lane tracks spacing across grants and overlapping batches. `last_burst` (default): keeps only the lane's last granted burst, as 1.14.26. `calendar`: keeps a per-lane calendar of booked bursts on the simulated axis so an earlier-base batch can fill idle holes before later bursts. `path`: gives a data line its time on every bus of its route in one step, when it can start; it waits at its source until then, and lines of one direction go in groups (since 1.14.34; see network.md, "Planning the whole way"). |
| `noc.link_flits_per_cycle` | string | `auto` | (default `auto` since 1.14.32, `1` before) How many flits per tick a Garnet link wider than one flit carries. `auto`: a flit is as wide as the network's narrowest link, and a link passes `floor(link width / flit width)` flits and credits per tick, so a 512-bit rank link carries eight times a 64-bit chip link; router ports, switch and bus arbiters and the buffers behind wide links follow. `1`: one flit per tick on every link, whatever its width; a message is cut into flits of its source's link width. With `1` a wide link moves less than its width, and a link narrower than the source's moves more. Set `1` to compare with results of 1.14.31 and earlier. The key acts on the tree PIMID generates (every DRAM device; SRAM, PCM, ReRAM, FeFET, SOT-MRAM and STT-MRAM without a named flat topology). The links of `MESH_2D`, `TORUS_2D`, `RING`, `CROSSBAR`, `FAT_TREE` and `BUS` outside DRAM all have one width, so nothing changes there. A topology file of your own says it itself (`linkrate auto` or `1`; without the line: `1`). |
| `noc.bus_timing` | string | `standard` | Since (1.14.27). What spaces two bursts on a shared bus (`noc.levels_from_part`, `noc.levels.<level>.kind: bus`): `standard` = the DRAM standard's table (column spacing within and across bank groups, read/write turnaround, rank switch, refresh); `burst` = the burst's own transfer time only, the constant-rate link that several published models use, for comparison. The bank's own timing and the router levels do not change. The `[bus]` lines say which is on. |
| `noc.private_paths` | bool | `false` | Since (1.14.27). Analytical network with shared buses (`noc.levels_from_part: true`) only: every element gets its own path to every bank instead of the shared buses. A line takes its bytes over the rate of the narrowest bus level, one line after another for one element, reads and writes in one queue, with no hop latency and no waiting for other elements. A comparison arm that several published models use, not a model of a DRAM. Refused with the detailed network or without the buses. |
| `noc.bus_wait_update` | string | `phase` | Since (1.14.27). Analytical network with shared buses only: how the table of bus waits follows the traffic. `traffic`, the rule of earlier releases: it is renewed when an access crosses a bus in a new phase. `phase`: it is renewed for every phase, also those without traffic, and a queue goes on draining while an access waits at an earlier bus of its path. The two differ when many elements wait at the same time, above all at the start of a region. Since (1.14.28) the backlog holds only accesses that have reached the bus by the phase's end; in 1.14.27 the waits could grow without bound at some phase lengths. |
| `noc.bus_load_pricing` | bool | `true` | (1.14.21, bus option) The analytical bus calendar's wait table of a phase the bus could not keep up with is the closed-loop wait instead of the phase's mean booked wait. `false`: the previous phase's mean booked wait. |
| `simulation.det_feedback_damping` | int | `0` | (1.14.21) An experiment on the detailed model's epoch-frozen latency feedback, off by default: `1` prices an access at the mean of the pair's previous published latency and the epoch's mean (half-weight update), `2` at the count-weighted mean of the last two epochs. Debug runs (`PIMID_DEBUG_CHECKS`) print one `EPOCHLAT` line per published epoch. |
| `simulation.dram_price_window` | int | `8` | (1.12.153) The DRAM epoch replay's price window, in epochs: an access is charged the weighted mean service latency over the epoch it reads (see `simulation.dram_epoch_cycles`) and the window - 1 finalized epochs before it, per memory interface and access kind (reads; writes, at the time the controller takes them; a host prefetcher's reads), each epoch weighed by its request count. `1` = the epoch read alone (the rule before 1.12.153). Must be >= 1. Handed to the timing plugin as `PIMID_DRAM_PRICE_WINDOW`, which the key overrides. |
| `simulation.cosim_epoch` | string | `phase` | (1.14.27) Length of one epoch of the memory replay and of the device network in a co-simulation whose device runs slower than its host. `cycles`, the rule of earlier releases: `simulation.phase_length` device cycles, as in a device run. `phase`: the device cycles of one host phase. An access is priced from the epoch two before its own, so on a slow device `cycles` gives the host old prices: 10,000 cycles at 350 MHz are 28.6 us. No effect in a device-only or host-only run, or when the device is at least as fast as its host |
| `simulation.ooo_replay` | string | `core` | (1.14.72) When the DRAM replay sends the accesses of the device's out-of-order elements in a single-process run. `core`: when the element's own micro-ops, run again with the latencies measured so far, start them. `balance`, the rule of earlier releases: at their charged times, moved by one balance per element. See [the DRAM replay](memory.md). No effect on message passing, full-system runs, runs without out-of-order elements on the device, or without the closed loop. Host cores, in-order and ALU elements keep their own rule. |
| `simulation.dram_settlement_cap` | string | `none` | Since (1.14.26). `outstanding`: an out-of-order core's closed-loop DRAM stall balance (its stall credit and the refunds it took) never exceeds the time it had a request outstanding (the union of `[completion - measured, completion]` over its requests completed in the region of interest, on its own clock). It matters when a core's requests wait very long and overlap, as a host starved by processing elements does. `none`: no bound. Handed to the replay as `PIMID_DRAM_SETTLEMENT_CAP`, which the key overrides. |
| `simulation.dram_epoch_cycles` | int | `10000` | (1.12.227) Epoch length, in cycles, of the DRAM epoch replay. It becomes a whole number of phases of `simulation.phase_length`: the nearest, at least 1, and the run says so when it is not exact. At the default phase length this is one phase, as before; a shorter `simulation.phase_length` no longer shortens the DRAM epoch with it. Since (1.14.29), with the detailed network, every access reaches the memory at the end of its phase also when the epoch spans several. Must be >= 1. Ignored when `simulation.dram_epoch_phases` is set. |
| `simulation.dram_epoch_phases` | int | `1` | Epoch length, in phases, of the DRAM epoch replay (device and host memory interfaces), when it is set; otherwise `simulation.dram_epoch_cycles` sets it (a note says which applies). An access in epoch k is priced from the newest epoch at or before k-2 the controller has been fed (its measured mean, or while it is in flight the mean with its unfinished requests counted at their age). It was `det_epoch_phases` (4) until 1.12.145. Must be >= 1. Handed to the timing plugin as `PIMID_DRAM_EPOCH_PHASES`, which the key overrides. |
| `simulation.pim_runtime.*` | map | see below | PIM runtime primitives (1.12.18): the parallel runtime's own code is not executed on a PE; each runtime event is charged its primitive. [Section below](#pim-runtime-primitives-simulationpim_runtime). |
| `simulation.lock_sync` | bool | `true` | 1.12.18: model the lock word. A lock handed from one thread to another carries the releaser's clock: when a thread takes a word (an atomic read-modify-write -- `LOCK`-prefixed RMW or `XCHG` with memory -- that changes it from its free value) that another thread released (the holder wrote the free value back, by an atomic RMW or a plain store), the acquirer's clock becomes max(own, release time), on the same clock domain only (host cores with host cores, device PEs with device PEs). This makes spinning locks (taken without a futex sleep on a lightly loaded simulation host) serialize like sleeping ones; atomic counters and a thread re-taking its own lock never sync. Per-core stats `lockSyncs` / `lockSyncCycles` (device PEs: the jumps are waiting, kept out of `cycles`); the run log prints a `[lock-sync]` ROI line. Thread-MPI runs never use it (the transport places rank clocks). `false` turns it off. A timing switch, so it lives here, not under `power.models`. Handed to the timing plugin as `PIMID_LOCK_SYNC`, which the key overrides. |
| `simulation.roi_start` | string | `cold` | The state of the timing models when the region of interest begins: `cold` (as if nothing had run before the region) or `warm` (what the run before the region left). Same meaning in SE mode and OS mode. `--roi-start` overrides it. [Section below](#region-start-simulationroi_start). |
| `simulation.pre_roi` | string | `fast` | SE mode: how the program runs before the region begins: `fast` (`simulation.pre_roi_cpi` cycles per instruction and no access timed; the thread order, page placement and the lock model run as in a detailed run) or `detailed` (every instruction simulated, from the program's first: the results of 1.13.2 and earlier). Only for a program with ROI markers. OS mode ignores it: its run before the region is untimed. `--pre-roi` overrides it. [Section below](#before-the-region-simulationpre_roi). |
| `simulation.pre_roi_cpi` | int | `2` | With `pre_roi: fast`: the cycles each instruction costs before the region, 1 to 64. It sets the pace at which threads interleave before the region, which a message-passing program's region depends on. `--pre-roi-cpi` overrides it. [Section below](#before-the-region-simulationpre_roi). |
| `simulation.warm_instructions` | long | `0` | With `roi_start: warm`, in OS mode and in SE mode with `pre_roi: fast`: only the last N instructions before the region warm the models (0: all of them). Ignored otherwise. |
| `simulation.mpi_contention_points` | int | `64` | Number of contention points on which the MPI transport reserves message time (keyed by destination PE modulo the count; fewer points, more collisions). Applies under `detailed`. Must be >= 1; the transport caps it at 256 without a message. Handed to the MPI shim as `PIMID_MPI_CONTEND_POINTS`, which the key overrides. |

### Region start (`simulation.roi_start`)

```yaml
simulation:
  roi_start: cold          # cold (default) | warm
  warm_instructions: 0     # warm, OS mode or pre_roi fast: only the last N instructions warm the models (0 = all)
```

The run time and the energy of a region depend on what the caches, TLBs, branch predictors and memory controllers hold
when the region begins. `simulation.roi_start` says what they hold, with the same meaning in SE mode (`os: none`) and
OS mode (`os: linux`). Both modes default to `cold`.

**`cold` (default).** When the region begins (`roi_begin`; in an MPI program whose ranks other than 0 never call it,
the first MPI barrier), the timing models are as if nothing had run before the region:

| Part | At the region's start |
|------|------------------------|
| Caches (L1I, L1D, L2, L3 of the host; every cache of the device) | Empty. Their dirty lines are written back untimed: nothing is charged and no memory traffic is counted, and the memory keeps the program's data. The replacement state and the non-inclusive L3's snoop filter are as built. |
| L2 prefetchers (host streamer) | No stream, no outstanding prefetch. |
| Branch predictors | Conditional history and counters, branch target buffer and return stack as built. |
| TLBs (OS mode: each guest CPU and each PE; first and second level) | Empty, global entries included. SE mode has no TLB model. The model has no page-walk cache: a walk reads the leaf entry through the data caches, which are empty. |
| DRAM (every replayed host and device controller: DDR3, DDR4, DDR5, LPDDR5, GDDR6, HBM2, HBM3) | The requests made before the region are served first; then every open bank is closed with an untimed precharge-all, so the region starts with every row buffer closed and every queue empty. |
| Memory controllers, PE memory interfaces (every memory technology, SRAM and the non-volatile ones included), host fabric | No queued or booked work (bus and bank bookings, the PE write buffer), no open-row register set, and no measured load: the first accesses are priced at the zero-load latency. |
| Network | Its records made before the region are replayed first; its measured latencies are then cleared, so the region's first epoch is priced at the zero-load latency. |
| Core pipelines | Empty in both modes. OS mode's cores have not run before the region. In SE mode the instructions in flight at `roi_begin` of an out-of-order or an in-order core (the reorder buffer, the load and store queues, the issue window, the results still pending, the execution ports' booking, and the last block, which waits for its addresses) are squashed untimed at the core's current cycle: the clock does not move and nothing is charged to the region, and the run log prints one `[roi] cold start ... pipeline emptied` line for each core that held any. A memory response still due stays with the memory hierarchy; an in-order core's next access does not start before it. With `simulation.pre_roi: fast` nothing was simulated before the region, and a core holds no instruction. The ALU core blocks on each access and holds nothing in flight. |

Not reset, because they are not state the timing models learned from the program: the memory's and the scratchpads'
contents (the program's data), page placement and the page tables, the clocks, and the DRAM refresh schedule (it
follows elapsed time). The activity counters start at the region in both settings, as always. The run log says what was reset: `[roi] cold start
...` and, per DRAM controller, `cold start: every bank closed before the region`. A cold region's timing still depends
slightly on where it starts on the simulation's phase grid (the memory and the network are priced per epoch), so two
cold runs of one region after different setups can differ by a fraction of a percent.

**`warm`.** The region starts with what the run before it left there.
- SE mode simulates the program from its first instruction, so the caches, predictors and controllers hold the
  program's setup (its dirty lines among them) when the region begins. This is how SE mode always ran; a warm SE-mode
  run with `simulation.pre_roi: detailed` gives the results it gave before this key existed. With `pre_roi: fast`
  (the default) the setup is not timed: its fetches, data accesses and branches are fed into each core's caches and
  branch predictors functionally instead ([below](#before-the-region-simulationpre_roi)).
- OS mode runs the guest untimed up to the region. With `warm`, the instruction fetches, the data accesses (by their
  guest-physical addresses, as in the region) and the branches of that untimed run are fed into the caches, the TLBs
  and the branch predictors, without timing: no memory controller, network or prefetcher sees them and nothing is
  counted. Each guest CPU warms the core it runs on in the region; the PEs are not warmed. The untimed run starts at
  the guest's snapshot, so the guest's own work before the program (copying the program in, starting it) counts as
  warm-up too, unless `simulation.warm_instructions: N` bounds it: then only the untimed run's last N instructions are
  fed (recorded as the guest runs and fed at the region's start). The prefetchers are not trained. The run log prints a `[system] warm start` line with the counts.

The setting changes results in both directions: a cold region pays the misses its setup would have avoided, but it
does not write the setup's dirty lines back inside the region (nor flush them to the device at the first launch), as a
warm one does when it evicts them. Compare runs in the same setting.

### Before the region (`simulation.pre_roi`)

```yaml
simulation:
  pre_roi: fast            # fast (default) | detailed; SE mode only
  pre_roi_cpi: 2           # fast: cycles per instruction before the region, 1 to 64
```

SE mode simulates a program from its first instruction. The region's results discard what ran before it, but the
simulation still spends host time on it: the threads' start, the setup's loops, the barriers before the region.
`simulation.pre_roi: fast` (the default since 1.13.3) runs that part fast; `detailed` (`--pre-roi detailed`) simulates
it in full, as every earlier release did:

- Each instruction before the region costs `simulation.pre_roi_cpi` cycles (default 2, `--pre-roi-cpi`) on the core
  its thread runs on, and no access is timed: no cache, network or memory model sees it.
- What decides the region's own work runs as in a detailed run: the order of the threads (one at a time, by their
  clocks), their joins and leaves, page placement by first touch (a page lives in the memory of the first PE whose
  access reaches a memory interface), stack ownership and the lock model (`simulation.lock_sync`).
- With `roi_start: cold` nothing else is needed: the models are reset when the region begins.
- With `roi_start: warm` the fetches, data accesses and branches before the region are fed into each core's caches
  and branch predictors functionally, as OS mode's warm start feeds them; `simulation.warm_instructions` bounds it to
  the last N instructions. The prefetchers are not trained and no DRAM row is opened.
- The fast part ends at the region's baseline (`roi_begin`; for an MPI program whose other ranks never call it, the
  first MPI barrier; for an offloading co-simulation, its first window). From there the run is detailed. The run log
  prints a `[roi] pre-ROI fast phase` line with the instructions and blocks it ran.

It applies only to a program with ROI markers. A program without them is measured whole and runs detailed, with a
note in the log. A program that ends before its region begins exits with the ROI-never-opened status and a message
that names this key.

What moves against `detailed`: the clocks when the region begins (and with them the DRAM refresh phase), the order in
which the threads reach their setup's barriers and first touches (their interleaving follows their clocks), and with
`warm` the state the setup leaves (functional warming in place of a timed run). A message-passing program's region
depends on that order: its ranks meet at every barrier, so a rank that starts later holds all of them. The pace
before the region, `pre_roi_cpi`, sets it. A detailed run's setup takes 1.5 to 2.4 cycles per instruction on the
mode comparison's message-passing cells, and at the default of 2 the fast phase's regions are within 3.2 % of the
detailed runs' on those cells and within 0.5 % on 9 design-space cells (changelog, 1.13.3); at 1, an 8-rank STREAM
triad's 130 k-cycle region ran 5.2 % longer than the detailed run's. A serial or OpenMP program's region does not depend on it.
A program whose setup runs at another pace can set it; `detailed` gives the timed setup itself. The checksums do not
change, and every setting repeats bit for bit. Compare runs in the same setting.

### PIM runtime primitives (`simulation.pim_runtime`)

1.12.18. OpenMP and MPI runtime overhead is modelled the way a PIM device incurs
it, not as full software overhead: a PE is **not** charged for executing
the parallel runtime's own code -- libgomp (team launch, thread start and wake,
barriers, locks and critical sections, the runtime's atomics, reduction
bookkeeping) and the thread-MPI shim `libpimid_mpi` (argument bookkeeping, the
transport's headers and requests, algorithm selection, reduction-op decoding,
scratch buffers). That code is not fed to the core: no instructions,
no cycles, no memory traffic, no energy. Each runtime **event** is charged the
cost of the corresponding PIM runtime primitive instead, as idle cycles on the
PE's own clock. The kernel's own work stays simulated: user code inside a
critical section, the inline atomics the compiler emits (`#pragma omp atomic`,
the combine of a scalar `reduction` clause), the reduce arithmetic on user
buffers, and every line a message moves (the one-copy transport's header,
copy and FIN lines, and the copies of user data a collective makes).
Ordering is kept: a waiter still cannot run ahead of its releaser (futex wake
sync, MPI rendezvous); the primitive is added to that ordering (release,
barrier and launch are charged before the release stamp, an acquire after the
acquisition, an MPI send before its send stamp, a receive after its
rendezvous). See [benchmarks.md](benchmarks.md#parallel-runtime-on-pes-pim-runtime-primitives).

The defaults for locks, work-sharing dispatch, queries and the MPI handshakes
are UPMEM's **measured** on-chip primitives, the device's PEs treated as one
synchronisation domain (every run prints "Locks and handshakes assume
DPU-style atomics across the device's PEs"). Cycles are used as published
(UPMEM DPU pipeline cycles; the `alu_core` PE is the analogous pipeline) unless
`cycle_basis: time`. P is the number of participants (the OpenMP team size from
the `num_threads` argument of `GOMP_parallel*` or the nthreads ICV; the MPI rank
count).

**Barriers and launches among PEs.** PrIM's barrier (`barrier_table`) is
measured among tasklets that share one DPU pipeline: its growth with the
participant count is serialisation on that one core. It prices only the
participants that share one PE. Among participants on separate PEs a barrier
is a dissemination barrier over the device NoC (Hensgen, Finkel and Manber,
IJPP 17(1), 1988; Mellor-Crummey and Scott, ACM TOCS 9(1), 1991):
ceil(log2 D) rounds over the D PEs; in round k participant i writes a one-flit
flag to participant (i + 2^k) mod D and spins on its own flag for the one from
(i - 2^k) mod D. A round costs that flag's one-way NoC latency between the two
PEs (the zero-load walk over the built H-tree, the cost an unsampled remote
access is priced at; 0 between PEs behind one network interface) and the local
read that observes it (the PE's local access latency), and the barrier ends
when the last participant has seen its last flag. A parallel-region launch is
a binomial broadcast from the master over the same NoC: in round k each
participant i < 2^k that has the region writes participant i + 2^k. The
participants occupy the device's PEs in home order (participant i on PE i mod
n of the n PEs), so D = min(P, n); when P > n, up to ceil(P / n) participants
share a PE and their group adds `barrier_table(ceil(P / n))`. The cost is a
function of the topology only (deterministic; the flags are priced, not
injected as traffic). Each device run prints it for all its PEs:
`[pim-runtime] barrier among PEs: ... All n PEs: barrier B, launch L PE
cycles`. Setting `<event>_cycles` replaces the whole model for that event.

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `enabled` | bool | `true` | `false`: the runtime's code is executed and priced like kernel code (the pre-1.12.18 model). |
| `apply_to` | `pe` \| `all` | `pe` | Which cores the model applies to. `pe`: device PEs only -- a host CPU really runs libgomp and the MPI library, so host cores (co-simulation, host-only baselines) execute them. `all`: host cores too. |
| `cycle_basis` | `pe_cycles` \| `time` | `pe_cycles` | `pe_cycles`: the published cycle counts are PE cycles. `time`: they are cycles of a `source_clock_mhz` clock, converted through time to the PE clock (x PE MHz / `source_clock_mhz`). |
| `source_clock_mhz` | float | `350` | Clock of the published cycles (PrIM's UPMEM DPU: 350 MHz). Used by `cycle_basis: time`. |
| `barrier_table` | map P: cycles | `{2: 224, 4: 504, 8: 1201, 16: 2777}` | Barrier cost per participant count for participants that share one PE (see "Barriers and launches among PEs" above), from PrIM (Gomez-Luna et al., IEEE Access 2022, arXiv 2105.03814) Appendix Fig. 21 (reduction final step, 1 DPU, int64): (barrier tree - hands tree) / log2 T = (528-304)/1, (1776-768)/2, (4996-1392)/3, (13760-2654)/4 at T = 2/4/8/16; consistent with the SDK's barrier.c (about 12-15 lock-serialised instructions x 11 cycles per arrival). Linear interpolation in P (P = 1: 0); above the largest P, linear extrapolation from the last two points, printed as an extrapolation. |
| `reduction_table` | map P: cycles | `{2: 304, 4: 768, 8: 1392, 16: 2654}` | OpenMP reduction combine per reduction: PrIM Fig. 21 hands tree (measured, includes the adds), interpolated like `barrier_table`. |
| `omp_launch_cycles` | float | binomial broadcast among PEs + `barrier_table` of a PE's group | Parallel-region launch (`GOMP_parallel*`), charged on the master before it wakes the team: among PEs a binomial broadcast over the NoC; among threads sharing one PE one barrier (UPMEM tasklets are resident; a fork/join is a barrier_wait). |
| `omp_barrier_cycles` | float | dissemination barrier among PEs + `barrier_table` of a PE's group | Explicit and implicit barriers (`GOMP_barrier`, `GOMP_loop_end`, `GOMP_sections_end`, `GOMP_parallel_end`, and the end of every region body), per participant. |
| `omp_lock_acquire_cycles` | float | `11` | `GOMP_critical_start`, `GOMP_atomic_start`, `GOMP_ordered_start`, `omp_set_lock` / `omp_test_lock` (and nest / name variants). UPMEM SDK syslib/mutex.h: one `acquire` instruction; latency 11 cycles (revolver pipeline: one thread's instructions dispatch 11 cycles apart, PrIM Sec. 2.2; uPIMulator Table I). Charged after the acquisition. Under contention the critical sections serialise through the lock-word / futex ordering; the primitive is per acquire. |
| `omp_lock_release_cycles` | float | `11` | The matching `*_end` / `omp_unset_lock`. SDK `release` instruction, 11 cycles. |
| `omp_loop_dispatch_cycles` | float | `22` | Work-sharing dispatch (`GOMP_loop_*_start/next`, `GOMP_sections_*`, `GOMP_single_*`): one lock-protected counter update = acquire + release (11 + 11). |
| `omp_reduction_cycles` | float | `reduction_table(P)` | Runtime reduction entry points (`GOMP_taskgroup_reduction_*`, `GOMP_task_reduction_remap`, `GOMP_workshare_task_reduction_unregister`). GCC lowers a scalar `reduction` clause to an inline atomic in the region body, which is kernel code and stays simulated (no runtime event). |
| `omp_query_cycles` | float | `1` | `omp_get_thread_num`, `omp_get_num_threads`, `omp_set_num_threads` and the other `omp_*` queries: one register read / instruction at the PE's one cycle per instruction. |
| `mpi_p2p_protocol_cycles`, `mpi_collective_step_cycles` | | | Removed in 1.13.2 (refused): a message's handshake is the one-copy transport's header and FIN lines, priced as the PE's memory accesses. They were 110 cycles per endpoint (UPMEM SDK handshake.c). |
| `mpi_reduction_step_cycles` | float | `0` | Per combine step of `MPI_Reduce` / `MPI_Allreduce` beyond the reduce arithmetic, which is simulated (a collective is a tree of point-to-point steps; no separate primitive). |
| `mpi_barrier_cycles` | float | `barrier_table` of the ranks sharing one PE | `MPI_Barrier`, after the max-arrival release, P = ranks. The dissemination barrier among the ranks' PEs is charged by the barrier itself, with or without this model. |
| `<event>_scaling` | `constant` \| `linear` \| `log2` | `constant` | With `<event>_cycles` set: cost = cycles x 1, x P or x ceil(log2 P). For the table-default events (`omp_launch`, `omp_barrier`, `omp_reduction`, `mpi_barrier`) it is refused without `<event>_cycles`. |

A libgomp entry point without a PIM primitive (`GOMP_task*`, `GOMP_target*`,
`GOMP_teams*`, `GOMP_cancel*`, OpenACC) refuses on a PE, naming the function.
Each run prints the parameters in force and, at the stats dump, one
`[pim-runtime] ROI core N:` line per core (events as count/cycles per kind,
primitive cycles charged, runtime instructions and memory accesses not
executed) and a `[pim-runtime] ROI total:` line.

Example (illustrative values, not defaults):

```yaml
simulation:
  pim_runtime:
    omp_barrier_cycles: 20
    omp_barrier_scaling: log2
    mpi_barrier_cycles: 300
```


---

## Synthetic Traffic (`synthetic`)

Read by `--method synthetic` only. `synthetic.pattern`, `injection_rate`,
`injection_rate_min`, `injection_rate_max`, `injection_rate_step`, `packets` and
`warmup` are documented with the mode in [network.md](network.md) ("Synthetic
traffic mode"). An unknown `pattern` is refused (1.11.106; it used to run
`uniform` with a warning).

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `synthetic.schedule_file` | string | - | The transfers of `synthetic.pattern: schedule` ([network.md](network.md), "Scheduled transfers"). Given with that pattern and only with it. |
| `synthetic.power` | bool | follows `power.enabled` | Run power analysis on the synthetic network. Absent: whatever `power.enabled` / `--power` / `--no-power` resolved to. |

---

## Power Analysis

```yaml
power:
  enabled: true
  report_detail: standard
  tech_node_nm: 22          # process node for ALL power domains (host + device)
  # device_tech_node_nm: 22 # optional device-only override
  # host_tech_node_nm: 22   # optional host-only override
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `power.enabled` | bool | `true` | Enable McPAT power analysis. CLI `--power`/`--no-power` overrides. |
| `power.models.dram_refresh_counted` | bool | `true` | Since 1.12.18. With the DRAM controller replayed (Ramulator2), refresh is charged from the refresh commands it counted (energy per command: VDD x (IDD5 - IDD2N) x tRFC + VPP x (IPP5B - IPP2N) x tRFC from the datasheet row; since 1.12.18 the excess is over precharged standby, IDD2N, because a REFab interrupts whatever state the unit held) in place of the datasheet duty inside the background. `false` keeps the datasheet duty; the report says so. |
| `power.models.dram_activates_counted` | bool | `true` | Since 1.12.18. Charge every ACT command the replayed controller issued at the energy model's activate + precharge energy, and the per-access terms at the column burst only. `false` weights the per-access terms by the measured row-miss fraction instead (the two are never both charged). |
| `power.models.dram_bank_open_measured` | bool | `true` | Since 1.12.18. Use the replayed controller's measured bank-open time to split DRAM background between active (IDD3N) and precharge (IDD2N) standby. `false` uses the traffic-phase fraction. |
| `power.models.dram_data_pattern` | bool | `true` | (1.12.61). The column-burst read and write energy at the run's measured line data (1.12.58 counters), where the part record carries a `data_pattern` block: DDR3 by the 1s fraction (Ghose et al., SIGMETRICS 2018, Table 5, I/O-corrected), HBM2 by the DQ pin-transition rate (Olgun et al., MICRO 2026; the authors' relative model). Normalised at uniform-random data. ACT carries no data term. `false` prices the record's burst as is. |
| `power.models.dram_dbi` | bool | `true` | (1.12.58). Data bus inversion where the standard has it, applied per byte to the run's measured line data before the DQ termination duty is taken: DDR4 x8/x16 read and write (invert a byte with more than four 0 bits, DBI_n LOW), LPDDR5 read and write DBI-DC (invert a byte with more than four 1 bits, DMI HIGH), GDDR6 read and write DBIdc (the POD rule, JESD250D). DDR5 has none (JESD79-5D), x4 DDR4 has none. `false` prices the raw data. The duty itself is always the measured one; a run with no readable line data keeps the formula's 0.5 and says so. |
| `power.models.mc_command_ops` | bool | `true` | Since 1.12.18. Charge each refresh command the replayed controller issued as one pass of the memory controller's transaction engine (McPAT). There is no share-of-peak background; idle clocking is the clock-network model's. `false` prices the controller from its data transactions and leakage only. |
| `power.component_table` | string (path) | absent | (1.14.21) A table file of numbers for chosen components: synthesis, place-and-route or other measured area, leakage and dynamic energy per event, which replace the model's value for the components it names (the PE's logic and SRAM, the routers, links, bus arbiters and network interfaces of a level, the host-device link controller); every total that includes a replaced component follows, timing never changes, and no model factor (the DRAM-process factors, the pitch penalty, the power gating) is applied to a table value. Absent: no number differs from the model's. The path is read as given (relative to the working directory). Format, components, the factors skipped and the refusals: `docs/power.md`, "External per-component numbers"; example: `examples/tables/power_component_table.yaml`. A table that names an unknown component, field or event, a negative value or a component twice is refused (exit code 2); an entry that matches nothing in the run is a warning. |
| `power.report_detail` | string | `"standard"` | Report level: `summary` (one line), `standard` (component breakdown), `verbose` (+ per-component area, XML dump). |
| `power.tech_node_nm` | int | device node (`22`) | Process (technology) node in nm applied to **all** power domains. Sets both the device and host node in one place (uniform iso-process study). Giving it together with `system.tech_node_nm` or `technology.node_nm` is refused (1.11.106). |
| `power.device_tech_node_nm` | int | `22` | Device-only process node override. Leaves the host node untouched. |
| `power.host_tech_node_nm` | int | inherits device | Host-only process node override. When unset, the host **inherits the device node** (uniform process); the legacy hardcoded 7nm host default is removed. |
| `power.models.ucie_link` | bool | `true` | McPAT's UCIe link model for the `interposer` class (1.12.18): the link energy is measured crossing bytes x 8 x (analog PHY + digital interface + transaction layer, the last at the digital interface's figure) pJ/bit from the published two-node rows (22 nm, 3 nm; selected by `power.link.process_node_nm`; `power.link.pj_per_bit_override` replaces the whole per-bit figure), computed inside the McPAT fork, and McPAT's controller dynamic is not charged on top. `false` runs the pre-1.12.18 path (McPAT controller dynamic + the band's applied pJ/bit) and the run prints a `[link]` line saying so. See [power.md](power.md#the-host-device-link-ucie). |
| `power.periphery_device` | string | `lstp` | CACTI device column the DRAM-periphery leakage ratio is taken from: `hp`, `lstp`, `lop` or `comm-dram` (`lp-dram` is unpopulated at 22 nm). Default `lstp` since 1.11.97 (it was `comm-dram`); the area and dynamic factors keep the comm-dram geometry. Any other word is refused (rc 1); a set value is printed as the user's. |
| `power.models.clock_network` | bool | `true` | Price each component's clock distribution network (1.12.18; the model is the McPAT fork's, `external/mcpat/logic.h` ClockNetwork, after Wattch, Brooks/Tiwari/Martonosi ISCA 2000). `false`: clock distribution is not priced and the run says so ("not priced, user option"). |
| `power.logic_reference_mhz` | double | unset | Clock (MHz) of the logic-process design a DRAM-periphery PE is compared against. PIMID divides it by the CV/I delay ratio read from the CACTI columns to bound the PE clock, and warns when the requested PE clock exceeds the bound. Unset: in co-simulation the host's clock is used; in a device run the bound is skipped with a printed reason. Must be above 0 and at most 20000 (refused otherwise, rc 1). |
| `power.models.noc_links` | bool | `true` | 1.12.18: price the in-memory fabric's links. Each tree level's up-links (one per tree node below the root, a node built as part of a link included), and every level with no branch router and no endpoint, become a links-only McPAT instance: wire from McPAT's interconnect over CACTI's wire tables (type Global_ho: repeaters 0.8x the delay-optimal size at 1.4x its spacing, Ho 2003; Global before) at the level's process node (the DRAM array's CACTI table on the die, `power.tech_node_nm` off it), length derived by McPAT from the die area and the parent level's region count (H-tree, CACTI 6.0 HPL-2009-85), activity = the level's measured link flit traversals re-cut at the level's width. A flat mesh gets McPAT's own mesh links with the measured link traversals. Bus levels keep their bus (it is the level's wire). Endpoint-to-router links are not priced. `false`: the pre-1.12.18 behaviour; the run prints that the links are not priced by user option. |
| `power.models.fabric_tsv` | bool | `true` | 1.12.18: price the die crossings of a stacked part's (HBM) chip-tier up-links as CACTI-3DD TSVs (Coarse column) in the McPAT fork. Each transfer is charged the die boundaries it actually crosses under the stated channel-to-die layout (`memory.channels_per_die`): a PE on core die a to the base-die hub and up to core die b crosses a + b, PE <-> hub crosses a. zsim counts the crossings per packet (Garnet path walk and analytical tier walk) and the run prints their distribution; the TSV count priced for leakage and area is the sum of the die index over the built channel routers, x flit bits, both directions. `false`: not priced by user option. |
| `power.models.vector_moves_split` | bool | `true` | 1.12.18. The decoder counts pure vector moves (movss/movsd/movaps/movd/movq loads, stores, register copies) inside the FP class; with this on, McPAT prices them as FP register-file and load/store activity (one read and/or one write by form) and not as FPU accesses, FPU result-bus traffic or soft-float work. Instruction counts and timing are unchanged. `false`: moves are priced as FP arithmetic, as before 1.12.18, and the run says so. |
| `power.models.mcpat_fu_base_energy` | bool | `false` | 1.12.18. McPAT charges every out-of-order core a fixed base energy per functional-unit type (ALU 89 mW, MUL 2 x 89 mW, FPU 3 x 89 mW at 1.2 V, scaled by Vdd^2; Wattch average, `external/mcpat/logic.cc` FunctionalUnit) x execution time, whatever the activity. That term is the idle clocking of the units, which the gated clock network (`power.models.clock_network`) now prices, so by default it is removed and the run prints the amount (`[mcpat fu]`). `true` charges it as upstream McPAT does. In-order and embedded cores never had it. |
| `power.models.mcpat_layout_energy_overhead` | bool | `false` | 1.12.18. Upstream McPAT multiplies every array's dynamic and short-circuit energy by its two layout area overheads (macro 1.1 x chip 1.2 = 1.32) "to maintain constant power density". CACTI already computes energy from its own layout and wires, and PIMID's direct CACTI pricing never applies it, so by default the overheads stay on area only. McPAT's short-circuit factor (`sckt_co_eff`, 1.13; McPAT MICRO 2009) is kept. `true` restores upstream behaviour. |
| `power.models.fpu_published` | bool | `true` | 1.12.18. The decoder counts FP operations by type and precision (add/sub, multiply, FMA, divide/sqrt, x87; single/double; scalar lanes of packed forms). Priced in the McPAT fork per scalar operation, each source scaled from its printed node and supply to the run node with CACTI's technology tables (minimum-inverter switched capacitance ratio x (Vdd / Vdd_source)^2): FP32 add 0.9 pJ and mult 3.7 pJ (M. Horowitz, ISSCC 2014, Fig. 1.1.9, 45 nm 0.9 V); FP32 FMA 14.86 pJ and FP64 FMA 52.98 pJ (S. Galal, PhD thesis, Stanford 2012, Table 4.2, 45 nm 0.9 V, dynamic power / frequency at 2.08 / 1.81 GHz: 30.9 / 95.9 mW; the table's leakage 1.2 / 4.6 mW is not added, McPAT charges the FPU leakage; 1.12.18 rule); FP64 add 5.0 pJ and mult 19.4 pJ (Galal Fig. 3.7, the knee of the DP adder/multiplier frontier; Pmin 2.5 / 9.68 pJ is an asymptote; a ~2 GHz unit is likely above the knee -- printed caveat). Guards printed (WARNING outside their range): FPnew (Mach et al., IEEE TVLSI 2021, 22FDX 0.8 V: FP64 FMA 26.7 pJ, FP32 FMA 9.44 pJ), Keckler et al., IEEE Micro 2011 Table 1 (40 nm 0.9 V: DFMA 50 pJ). Divide/sqrt and x87 keep McPAT's per-op energy. FPU area and leakage: `power.models.fu_area_published`. `false`: McPAT's per-op energy for every FP operation. |
| `power.models.int_alu_published` | bool | `true` | 1.12.18. The x86 decoder counts scalar GPR integer operations by class and operand width (add/logic 8/16/32/64 bit, multiply 8/16/32/64 bit, divide). In the McPAT fork the ALU prices 8- and 32-bit add/logic at M. Horowitz, ISSCC 2014, Fig. 1.1.9 (45 nm, 0.9 V: Add 8 bit 0.03 pJ, 32 bit 0.1 pJ) and the MUL unit 8- and 32-bit multiplies (Mult 8 bit 0.2 pJ, 32 bit 3.1 pJ), scaled to the run node with CACTI's tables (minimum-inverter switched capacitance ratio x (Vdd / 0.9 V)^2). 16- and 64-bit operations and divide keep McPAT's per-op energy, as do moves, LEA and NOPs. ALU/MUL area and leakage: `power.models.fu_area_published`. `false`: McPAT's per-op energy for every integer operation. |
| `power.models.fu_area_published` | bool | `true` | 1.12.29. Replaces McPAT's functional-unit area literals (`external/mcpat/logic.cc` FunctionalUnit: FPU 4.47 mm^2 embedded / 8.47 mm^2 server at 90 nm x (F/90)^2; ALU 280 x 260 um^2 (x2 server) and MUL 3x the ALU, x logic_scaling_co_eff) by published areas, per unit, chosen by the core's datapath width: FP 32 bit = the RI5CY transprecision FPU (W_fpu 32: FP32/FP16/FP16alt FMA, COMP, CONV, no DIVSQRT), 69 kGE; FP 64 bit (device elements) = the Ariane transprecision FPU (W_fpu 64, FP64..FP8, DIVSQRT, COMP, CONV), 247 kGE = 0.049 mm^2; 32-bit integer ALU (incl. RI5CY's iterative divider) 10 kGE and multiplier 18 kGE (S. Mach et al., "FPnew", IEEE TVLSI 29(4) 2021, GF 22FDX, 1 GE = 0.199 um^2: Sec. IV-A.2 / Fig. 4, Sec. IV-B.2 / Fig. 6, Table IV). Node scaling: area x (F / 22 nm)^2, the feature-size-squared rule McPAT applies to its own FPU literal. McPAT's macro layout overhead and, on DRAM silicon, the DRAM-periphery area factor still apply (the published figures are cell area). The unit's leakage (area x density x Isub/Ig) follows the area by the same ratio. McPAT's literal kept (printed): 64-bit integer ALU/MUL, and the host's FPU (x86-64 FP/SIMD datapath >= 128 bit; no FPnew configuration matches). Guards printed: Gautschi et al., TVLSI 2017 Sec. IV-F (65 nm, 8.3 kGE ALU, 12.6 kGE multiplier; 1 GE from Table V); FP32-only RI5CY FPU 36 kGE. `false`: McPAT's literals for every unit. |
| `power.models.clock_global_local` | bool | `true` | 1.12.18. In every component's clock tree (`power.models.clock_network`) the global part -- (1.12.30) the H-tree to the leaf-cluster buffers, L = 1.5 D (sqrt(N/k) - 1), k = `power.clock.leaf_cluster_sinks` -- switches every cycle the component is powered; the local part -- the cluster nets and the register clock pins -- is gated by the component's measured activity (Wattch, ISCA 2000, Sec. 2.2.1 conditional clocking of units; Sec. 3.2: Alpha 21264 34% clock incl. unit clock nodes vs Pentium Pro 7.9% global network). Only power gating (`pg` flags, off by default) stops the global part, for the measured gated residency. The ungated reference stays printed. `false`: the whole tree gated by activity (pre-rule). |
| `power.clock.leaf_cluster_sinks` | int >= 1 | `30` | (1.12.30). Register sinks per leaf clock cluster (one local clock buffer each) in every component clock tree. Default 30 = the OpenROAD TritonCTS sink-cluster size cap (default 30); IBM US 8,458,634 B2 (a local clock buffer drives at most 24, 26 or 32 latches) brackets it. The global H-tree (CACTI repeated global wire) reaches the ceil(N/k) cluster buffers; each cluster's net is unrepeated local wire over its k register cells. The die-level trunk (`power.models.clock_die_trunk`) is not clustered. Below 1 is refused. |
| `power.models.idle_halt` | bool | `true` | PIMID 1.12.18 (idle halt). A core or PE with nothing to run is halted, as real chips do (x86 HLT / C1, ARM WFI): its whole clock tree, the global part included, is off while halted; its leakage stays (only power gating, `pg`, off by default, removes leakage). Running time is measured per core: a device PE's busy cycles (its own ROI activity; time blocked in a futex or lock wait, or with no thread, is halted), a host core's zsim unhalted cycles (the core recorder subtracts the time its thread is descheduled). McPAT prices a device's PEs (and a host's cores) as one homogeneous core group, so the core clock's global part is charged x the group's mean running fraction (= the sum of the cores' running times), printed with every core's running cycles (`[power] idle halt`); the local part stays gated by the measured activity. Memory controllers, NoC routers and caches keep global-on / local-gated (they keep serving refresh, traffic and snoops). A core group with no per-core record keeps the global part every powered cycle and the run says so. `[mcpat clock] coreN runtime idle halt` prints the halted (not charged) energy. `false`: the global part runs every powered cycle (the clock_global_local behaviour). |
| `power.models.host_noc` | bool | `true` | 1.12.19. Price the host CPU's on-chip network in McPAT as the topology the timing model ran (`system.hosts[].noc.topology`), from the data messages and hops it measured (zsim hostFabric, ROI): `ring` = 3-port stops (two directions + local) traversed hops + 1 times per flit and two neighbour links per stop traversed hops times (link length: the ring loop's, 2 x sqrt(host die area) / stops, from the Nehalem-EX floorplan of two columns of core/slice rows with the rings through the slice columns, Rusu ISSCC 2009 / JSSC 2010; before: McPAT's 1-D mesh derivation, half of it); `crossbar` = one router with a port per core, L3 slice and memory controller plus a port wire per agent over the host die; `bus` = a 256-b data bus and a 48-b command/address bus (one command per access; 48 b = the cores' physical address width, a modelling choice). Flits 256 b (the Nehalem-EX data ring, 32 B per direction, Hot Chips 21 2009; Westmere-EP's own width taken as the same); McPAT's clock network applies. Ledger `<host>.noc`. Control messages ride three more networks of the data network's shape, 64 b wide (request, snoop, acknowledge; power.md). A 1-core host has no fabric and no NoC term. `false`: the pre-1.12.23 leakage-only placeholder (a 1x1 router and a bus, zero accesses). |
| `power.models.per_die_process` | bool | `true` | PIMID 1.12.18 (per-die process). Honour `system.devices[].process` (see [Devices](#devices)): every component is priced at the die it sits on, each McPAT component carrying its die's technology (its own InputParameter: node and CACTI device type). `false`: the block is ignored with a printed line; one technology per McPAT chip, as before. Without a process block nothing changes either way. |
| `power.models.clock_die_trunk` | bool | `true` | PIMID 1.12.18 (each die has its own clock tree). One die-level H-tree trunk per die and clock domain, feeding the component clock trees on that die and ending at each component tree's root (leaves = component tree roots, no register pins), so no part of it is inside a component tree: Wattch/CACTI model of `power.models.clock_network` (CACTI Global wire at the die's node), L = 1.5 D (sqrt(N) - 1) over the die (the DRAM die: the calibrated die area, one trunk per DRAM die that holds the device's DRAM-side components -- the built fabric's stack core dies or chips; the logic die: the area McPAT gives the components on it). Charged every cycle any component on the die is clocked: a die with a memory controller, router or cache is on every powered cycle; a die whose cores are all halted has its trunk off (max of its leaves' on-fractions). A trunk on the DRAM die takes the comm-dram periphery factors like the trees beside it. In the ledger once per die: `device.logic_die.clock_trunk`, `device.dram_die<k>.clock_trunk`, `<host>.die.clock_trunk` (in a co-simulation: `<node>.<die>.clock_trunk`). `false`: not priced; the run says so. |
| `power.models.l1d_access_width` | bool | `true` | 1.12.18. The L1D access CACTI prices is the 16 B one load/store moves in the timing core (zsim's Westmere-class OOO core, one 128-bit load port), not the 64 B line: McPAT charges one access per load/store uop. The fork reads McPAT's own output_width field of `dcache_config` and charges a line fill as line/16 writes; Horowitz ISSCC 2014 "Cache (64bit) 32KB 20 pJ" (scaled) is printed as the guard (`[mcpat l1]`). `false`: full-line access (upstream). |
| `power.models.tlb_btb_measured` | bool | `true` | 1.12.18 (input fix). Host cores: ITLB accesses = instruction fetches (icache reads), DTLB = data accesses (dcache reads + writes) -- 64-bit mode always pages; device elements keep 0. BTB reads = every branch-class instruction, writes = mispredictions + indirect target rewrites (McPAT's own BTB definition). `false`: TLB accesses 0 and BTB = indirect resolutions only. |
| `power.models.frontend_from_timing` | bool | `true` | 1.12.18. Size McPAT's instruction buffer from the timing core's own front end instead of the 32-entry preset: OOO 28 instructions (zsim OOOCore uopQueue), in-order one issue group, ALU element 1 (its implied fetch register). A buffer that holds no more than one fetch group is the IF/ID pipeline latch McPAT's pipeline model already prices, so the fork builds no separate array for it (no double count). The ALU element's instruction store (`pim.pe.imem_bytes`) is a plain RAM either way (since 1.11.3). `false`: the 32-entry preset. |
| `power.models.dram_io_share_split` | bool | `true` | 1.12.18. An IDD row that folded the DQ I/O energy into its burst current (HBM2 and HBM3: `idd.io_share` in params/dram/hbm2.yaml and hbm3.yaml, from the 1.11.91 derivation) has that share removed from the array burst; the I/O of an access that crosses the DQ is priced once, by the IDDQ term. Since 1.12.18 an `io_share` anchored on a published I/O energy (`anchor_read_pj_bit`, `anchor_write_pj_bit`, `channel_gbps`, `anchor_source`, all four or none; the loader refuses a share that is not anchor x channel_gbps / vdd to 0.05 mA) prices that crossing I/O at the share itself, reads and writes (HBM3: the Samsung 4 nm HBM3 PHY, JSSC 2024 Table II, 0.29 R / 0.25 W pJ/b, unscaled; HBM2: the Samsung HBM2E PHY, Hot Chips 32, 0.56 R / 1.07 W pJ/b, unscaled), and the record's `iddq_band_pj_bit` becomes a guard printed beside it. The optional `read_energy_guard` block (published older-generation pJ/b and the generational gain) prints `[guard]` lines comparing the derived total read energy, WARNING when outside; never priced. `false`: the share stays inside every burst (a crossing access then also pays the IDDQ band: I/O counted twice), as before 1.12.18. |
| `power.models.dram_vpp_dynamic` | bool | `true` | 1.12.18. Price the VPP (wordline pump) rail's active rows the record publishes: activate + precharge VPP x (IPP0 x tRC - IPP3N x tRAS - IPP2N x (tRC - tRAS)), burst VPP x (IPP4R/IPP4W - IPP3N) x tBurst, refresh VPP x (IPP5B - IPP3N) x tRFC (inside the refresh terms). DDR5 (Micron 16 Gb Rev A T6 / Rev D T8), DDR4 (MT40A Rev B T148; IPP5B computed from IPP5R), LPDDR5 (the 1.8 V VDD1 rail, Micron Y52P T18) and GDDR6 (Samsung K4Z80325BC T82; the activation on the IDD7 route, `idd.vpp_actpre_pj_override`); a column the cited sheet does not publish is reported as such and prices nothing. `false`: the VPP rail is standby only, as before. |
| `power.models.flush_writebacks_replayed` | bool | `true` | 1.12.18. The co-simulation coherence flush's writebacks are sent to the host memory controllers at flush time (and through the host DRAM replay when it is on, Ramulator source_id 1): they count once in the controller's writes (McPAT MC memory_writes, the host-originated array class) and their ACTs/row state are the replayed controller's. `false`: they are charged array-side only with the 0.5 row-miss fallback, as before. |
| `power.models.passthrough_as_wire` | - | - | Removed (1.12.231): refused at load. A node of the detailed DRAM tree with two attachments and the same width and clock on both links is built as part of a link and priced as one (`noc.single_path_as_link`). |
| `power.models.sharer_bits_from_children` | bool | `true` | 1.12.18 (sharer bits from the real child count). The SBT directory of an L2/L3 (`power.models.coherence_directory`) widens each line by one sharer bit per child cache the directory tracks: an L2 by the L1s zsim gives it (L1I + L1D per core / L2 instances: 2 for a private L2), the L3 by the L2s (or by every L1 when there is no L2). Passed to the McPAT fork as L2/L3 param `dir_sharers`; McPAT keeps its byte rounding, ceil(n/8)*8 bits (McPAT 1.0, Li et al., MICRO 2009, `sharedcache.cc`). `false`: McPAT's ceil(number_of_cores/8)*8. |
| `power.models.coherence_directory` | bool | `true` | 1.12.18: the in-cache coherence directory of every non-terminal cache (zsim keeps a sharer bitset per line in L2/L3), priced by McPAT as SBT (`merged_dir`, Li et al., MICRO 2009): each line widens by its sharer bits and the INV/INVX/FWD the children received are home-node write accesses. `false`: not priced; the run says so ("NOT PRICED by user option"). |
| `power.models.nondram_array_system` | bool | `true` | 1.12.18: in a co-simulation, the energy and leakage of an SRAM / STT_MRAM / PCM / RERAM / FEFET / SOT_MRAM / FERAM main-memory array (CACTI 7 / NVSim, the device-run call, at the owning node's process node), summed into System Total Power. Its area is counted either way. `false`: not priced; the run says so. |
| `power.models.tlb_published_geometry` | bool | `true` | 1.12.18. A host `ooo_core` whose TLB accesses are counted (`power.models.tlb_btb_measured`) gets the TLB arrays of the core the timing model mirrors (Westmere/Nehalem, Intel 64 and IA-32 Architectures Optimization Reference Manual 248966-031 sec. 2.5.4: ITLB 128 + 7, DTLB 64 + 32 entries, 4-way; from the core record) instead of a 1-entry array. The second-level TLB has no McPAT structure and is not priced (stated). An in-order host and every device element keep the 1-entry array (no TLB in their timing model). `false`: the 1-entry array. |
| `power.models.dram_vpp_standby_ratio` | bool | `true` | (1.12.142). HBM2/HBM3: price the VPP rail's standby as the record's `idd.vpp_standby.ratio` x the VDD standby power (Xilinx XPE 2023.1.2 HBM_Data 'Idle VPP Dynamic' / 'idle VDD dynamic' ratio). `false` leaves it unpriced (`+ipp=n/a`). No effect on a record with an `ipp` row. |
| `power.models.iddq_write_termination_once` | bool | `true` | 1.12.18. Where the record states that the sheet measured IDDQ4W with the DRAM's write termination enabled (`iddq.wr_includes_rtt_wr`; DDR5: Micron DDR5 core sheet Rev D Table 387 pp.449-452, notes 2-4: RON RZQ/7, RTT_NOM RZQ/6, RTT_WR RZQ/2), a crossing write is charged the IDDQ4W excess only and the separately computed termination is printed as a guard, so the termination is charged once. Not applied to an anchored I/O share or a banded technology (HBM). `false`: both are charged. |
| `power.models.host_uncore_static` | bool | `true` | (1.12.97). In a co-simulation: the host socket's core-count-independent uncore (I/O and system agent, root complex, interrupt and power management, clock generation), once per host, ledger `<host>.uncore_static` = max(0, `power.host_uncore.w_per_socket` - the run's MC leakage, MC PHY static and die clock trunk). `false`: not charged. |
| `power.models.host_uncore_load` | bool | `true` | (1.12.154). In a co-simulation: the host uncore's rise above the awake-idle floor under load (the raised uncore clock and voltage), ledger `<host>.uncore_load` = max(0, `power.host_uncore.load_w_per_mb_llc` x the host L3 MB x the busiest host core's running fraction - the run's McPAT L3, NoC and MC clock networks). Needs `power.models.host_uncore_static`. `false`: not charged. |
| `power.host_uncore.load_w_per_mb_llc` | float (W/MB) | `0.31` | (1.12.154). 6.2 W between the 1.2 and 2.7 GHz uncore clock on one Xeon E5-2620 v4 socket with a 20 MB LLC at no LLC/memory traffic (Gholkar et al., SC19, Fig. 2a). The default is the host's at 22 nm; a host at another node takes it x the logic switching-energy ratio E(N) / E(22 nm) (DeepScaleTool), and the run says so. A given value is used at any node. |
| `power.host_uncore.w_per_socket` | float (W) | `18.5` | (1.12.97). The intercept of a least-squares line over the package C1E power of 34 Haswell-EP SKUs (Intel 330783-002, Sec. 2.10: C1E = 18.5 W + 1.91 W/core). The default is the host's at 22 nm (Haswell-EP is Intel's 22 nm process); a host at another node takes it x E(N) / E(22 nm) (DeepScaleTool), and the run says so. A given value is used at any node. |
| `power.models.host_mc_phy_static` | bool | `true` | 1.12.18. In a co-simulation: the PHY static power (CACTI-IO: phase rotator, receiver and PLL static) of each host memory controller whose accesses drive the DRAM's DQ pins, the same evaluation a device run charges at a crossing placement. One ledger entry per host controller, `<host>.memory_controllers_phy`; the shared array's memory term carries none. Not charged for SRAM / NVM memories. `false`: not charged. |

**Process-node resolution.** The device node defaults to 22nm (unchanged; device
power flows are bit-identical at default). The host node, when not given its own
value, inherits the device node so a single `power.tech_node_nm` yields a uniform
iso-process study. A per-node YAML `tech_node_nm` under `system.hosts[]` /
`system.devices[]` still wins over these `power.*` knobs.

**Valid nodes: 7 to 90 nm.** The default device tables (`simulation.device_tables: ptm`) have their own tables
at 7, 10 and 14 nm (device rows from multi-gate cards; wire rows, since (1.14.13), from ASAP7's published stack at
7 nm, interpolated at 10 and 14 nm; see docs/power.md), so the rest of this paragraph's account of nodes below
22 nm describes `simulation.device_tables: itrs`, the path that reproduces earlier results. CACTI's ITRS tables are 22, 32, 45, 65 and 90 nm, and
every linked tool evaluates those from its own tables; 22 nm is the finest. A
node below it (7-21 nm, accepted since (1.12.299); refused before) runs CACTI,
McPAT and NVSim at the node itself on the 22 nm table's per-micrometre device parameters
and wire materials, every geometry (devices, cells, wire cross-sections) drawn
at the node, so its timing, energy and area all come from the tools at the
node; McPAT's own node rules (per-operation energies, published cells,
gate-level factors, the UCIe rows) apply as they are, the DRAM-periphery factor
reads and a core's local clock wire hold their 22 nm values, and the run prints
one `[tech] N nm is below CACTI's finest table` line (extrapolated). NVSim
reads its 22 nm device branch at the node's feature size (the STT_MRAM,
RERAM, FEFET, SOT_MRAM and FERAM cell energies are held, as at every node). A node below 7 nm is
refused (rc 1). A
node between two tables (accepted since (1.12.294); refused before) is
interpolated from the two bracketing tables, linearly, the way CACTI itself
does it (the larger table's share is (N - smaller) / (larger - smaller)); NVSim
blends its device and wire tables, and PIMID its DRAM-periphery factor reads,
with the same weight, and the run prints one `[tech] N nm lies between CACTI's
... tables` line naming the weights. Any value outside 7-90 is a FATAL
configuration error (the old behavior -- silently clamping sub-22 requests to
22 -- is removed; CACTI's 16nm table is a stub and is no longer read). At a node other than 22 nm the run prints one `[config] held at
every process node` line naming the terms that do not follow the node (the
DRAM array's part record, the DRAM interface PHY, the SerDes link classes, the
RDIMM register, the TSV capacitance and, above 45 nm, the element's gate-level
wire-load and timing-repair factors), and the STT_MRAM and RERAM cells and
write budgets say they are held. DRAM memory domains carry no
free node at all: their periphery class is derived from the memory technology
and printed. `power.device_corner` (`hp` default, `lstp`, `lop`) selects the
CACTI device column for logic-family components; it is refused, with a printed
reason, for DRAM-periphery components (one commodity-DRAM column per table).
An SRAM or NVM memory array (STT_MRAM, PCM, RERAM, FEFET, SOT_MRAM, FERAM) is characterised at the configured corner for its
power and, since 1.12.112, for its timing too: its access and write times, the device's M/D/1 cap and the PE interfaces' bank model follow `power.device_corner`, which stays a configuration option (`hp`, `lstp`,
`lop`; PCM has no `lstp` or `lop` design point and is refused there).
PEs on a logic die (1.12.18) -- a DDR-family
RANK/CHANNEL placement (a DIMM-buffer-style die), the HBM logic/base die, any
device whose PEs are priced in the logic family under the per-die process
rule -- stay on `hp` when `power.device_corner` is not written, and the whole
logic die (PEs, NoC routers, memory controllers) is priced at one corner (one
die, one process). Two alternatives were tried and rejected: `lop` raised the
PE leakage (CACTI's 22 nm lop off-current exceeds hp's above ~60 C: 17.85 ->
29.66 mW/PE at 350 K) and `lstp` cut the leakage to 0.17 mW/PE but raised the
dynamic power to 16.1 mW/PE at one instruction per cycle, above the published
6.1-14.3 mW band. A written `power.device_corner`,
`system.devices[].process.logic_die.device_type` or
`power.mcpat_overrides.device_type` still chooses. The run prints a
clock-feasibility check at the corner in use (the clock is never changed): the
McPAT fork's `[mcpat timing]` line: every array CACTI sized for the core --
register files, buffers, DMA arrays -- is sized for energy-delay (McPAT's
clock-targeted search is off, `opt_local=0`) and then checked against the
cycle/access targets of the PE clock, PASS/FAIL; and the PE scratchpad's CACTI
access time against one PE cycle. McPAT has no logic (ALU/bypass) delay model, so the datapath logic is
not checked, and the run says so.

`power.interconnect_projection` (`conservative` default, `aggressive`) selects
the ITRS wire projection, and feeds both CACTI and McPAT so one die is modelled
with one metal stack. Conservative is the default on physics, not caution: the
aggressive column sets copper barrier thickness to zero at every node, which no
process can build, and holds the scattering coefficient at 1.00, which
measurement contradicts once wire dimensions approach the electron mean free
path. An invalid value is a FATAL configuration error.

`power.subarray_pitch_factor` (default `1.0`, range `[1.0, 10.0]`) is an
additional area penalty for a PE laid out on the memory array's bitline pitch.
It is distinct from the DRAM-periphery area factor: that one prices the
device (a DRAM-process transistor is larger), this one prices the layout (a
circuit pressed against the array cannot be wider than the pitch it sits on,
however small its transistors are). Vogelsang (MICRO 2010) draws the same
distinction between on-pitch circuitry -- sense-amp stripes, local wordline
drivers -- and off-pitch circuitry limited by wiring.

It applies only at `SUBARRAY` placement on a DRAM technology, and setting it
anywhere else prints that it was ignored rather than discarding it silently.
Values below 1.0 are refused: the knob multiplies a penalty, so below 1 it
would claim the PE is denser than the baseline it is measured against. Values
above 1.25 are accepted with a warning, because Samsung's FIMDRAM (ISSCC 2021,
paper 25.4) bounds a real DRAM-process compute unit at about 3.05x its
logic-process area, which leaves roughly 1.25x for pitch once the 2.44x device
factor is applied. Their unit is bank-shared rather than subarray-pressed, so
this is a warning and not a refusal.

SRAM and NVM technologies never take this factor: their PEs are logic-family
(SRAM is a logic process; MRAM/PCM/ReRAM place their storage element in the
metal stack above conventional logic transistors; a FeFET is a logic transistor with a ferroelectric gate stack), so no periphery transform
is applied at all.

### Operating temperature and refresh (`power.temperature_*`)

```yaml
power:
  temperature_c: 77         # or temperature_k: 350; default 350 K = 77 C
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `power.temperature_k` | int | `350` | Operating temperature in kelvin. Reaches McPAT, CACTI and NVSim (leakage), and since 1.11.65 the DRAM refresh rate. **Legal values: any integer in 300..400**; the loader refuses anything outside. CACTI tabulates its leakage currents (I_off_n, I_g_on_n) every 10 K: on a multiple of 10 the tabulated row is used, between two rows the value is interpolated from the two bracketing rows (log-linear; linear where a row is zero), in CACTI, McPAT and the DRAM-periphery leakage factor alike. NVSim tabulates every 1 K. The refresh ladder compares the temperature in Celsius (`K - 273.15`) strictly against its 85 C / 95 C thresholds: 358 K (84.85 C) is nominal and 359 K (85.85 C) is the first doubled point; 368 K (94.85 C) and 369 K (95.85 C) bracket the HBM 95 C rung. |
| `power.temperature_c` | int | -- | Same knob in Celsius (`+273`); the 300..400 K window applies after conversion (so 85 C = 358 K, nominal refresh; 86 C = 359 K, doubled). Give one of the two: giving both is refused (1.11.106; `temperature_k` used to win in silence). |

**Refresh follows temperature (since 1.11.65).** Every DRAM family refreshes
twice as often above 85 C, and HBM four times as often above 95 C; before
1.11.65 the refresh duty was temperature-flat and a 105 C run priced the same
refresh power as a 45 C one. The multiplier on tREFI is now:

| Family | <= 85 C | 85-95 C | > 95 C | Sources |
|---|---|---|---|---|
| DDR3/DDR4/DDR5, LPDDR5, GDDR6 | 1x | 0.5x | 0.5x (held) | JESD79-5D Table 70 (tREFI 3.9 us -> 1.95 us); JESD79-3E / Micron extended-temperature 2x refresh; JESD209-5C Table 240 NOTE 2 + MR4 derating |
| HBM2, HBM3 | 1x | 0.5x | 0.25x | AMD PG276 p.23 (3.9 -> 1.95 us at 85-95 C); AMD DS923 note 16 (>= 4x above 95 C); Intel UG-20031 Table 30 / Agilex M HBM2E IP UG Table 5 (TEMP[2:0] ladder) |

The cold-end rungs the HBM controllers expose (2x and 4x slower refresh below
vendor-specific thresholds) are deliberately not credited: they would grant a
refresh-power discount on a threshold no standard fixes. Above 105 C no source
specifies a rate (HBM CATTRIP is 120 C); the last rung is held. The default
350 K sits inside the nominal range, so results at the default are unchanged
from earlier releases -- the ladder engages only when a config states a
temperature above 85 C.

**Static terms held at every temperature (1.12.159).** These are measured idle or standby figures whose sources
state no temperature dependence, so they are held at their sources' values. Every run says so on a
"[config] held at their sources' values" line:
- host memory-controller PHY idle;
- HBM PHY idle;
- SerDes ASPM L1 and L0 idle;
- UCIe clock-gated idle;
- RDIMM register static;
- host uncore static.

NVM cells (PCM, ReRAM, STT-MRAM, all 1T1R; SOT-MRAM, a transistor in each path; FeFET, taken the same, its lines at 0 V between accesses) draw no standby current: NVSim (Dong et al., TCAD 2012) and IRDS 2022
More Moore 5.3.3 say the access transistor cuts the leakage path. Their periphery leakage follows the temperature
through the device tables.

**IDD currents vs temperature (1.12.88).** A part record may carry an
`idd_temperature` block; the run prints `[mem] <TECH> IDD at <T> K` when it
applies. Records without one keep their stated-condition currents at every
temperature.

| Record | Form | Rule | Source |
|---|---|---|---|
| HBM2 | `LINEAR_STANDBY` | IDD2N and IDD3N +0.801, IDD2P +0.561 mA/C per channel from 54.2 C (one standby slope, IDD2N's). Held outside 48-86 C. IDD0, IDD4R, IDD4W and IDD5 move with their standby baseline, so the activate, burst and refresh excesses stay as measured. | Olgun et al., MICRO 2026; extended version arXiv:2610.14244, Appendix A, Table 4 |
| HBM3 | `LINEAR_STANDBY` | IDD2N and IDD3N +0.401, IDD2P +0.280 mA/C per channel from 54.2 C: the measured HBM2 per-stack IDD2N slope (6.41 mA/C) over this record's 16 channels, not scaled with the record's standby. Held outside 48-86 C. | same |
| DDR4 | `STEP_ABOVE` | Above 85 C: x1.03 on IDD0, IDD2N, IDD3N, IDD4R and IDD4W; x1.40 on IDD2P. IDD5 moves with IDD2N. | Micron MT40A 8 Gb DDR4 datasheet, IDD note 24 |

The HBM rule applies at every temperature, the 350 K default included: the
measured standby is a 54.2 C value.

### DQ termination override (`power.termination_pj_per_bit`)

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `power.termination_pj_per_bit` | float | unset (model) | Prices both read and write DQ termination at the stated pJ/bit, overriding the read/write split loops. Use it to state an ODT-on operating point for LPDDR5 (whose JEDEC default is ODT disabled, JESD209-5C Table 84) or a non-default RTT for any DDR family. Wired since 1.11.63; earlier releases named the key in console messages but did not parse it. The override replaces termination only: since 1.11.91 a DQ-crossing access also pays the DQ output rail (IDDQ, printed `iddq=`), which this key does not change. |

### McPAT Overrides

Override auto-derived McPAT architectural parameters:

```yaml
power:
  mcpat_overrides:
    pipeline_depth: 14
    issue_width: 2
    num_alus: 4
    device_type: 0
    longer_channel_device: 1
    number_hardware_threads: 1
    interconnect_projection_type: 0
```

These overrides feed the **McPAT power/area model only** -- they do not change
ZSim cycle timing. The timing microarchitecture is set per core model
(`ooo_core` issues 4 wide; its window comes from the core record: a processing
element's is the Westmere-class 128-entry ROB, a host core's is `ooo_host`, Golden
Cove's 512-entry ROB; `in_order_core` issue width defaults to 2, env-tunable via
`PIMID_INORDER_WIDTH`).

| Override Key | Type | Description |
|-------------|------|-------------|
| `pipeline_depth` | int | Pipeline stages (auto: `alu_core` 5, `null_core` 5, `in_order_core` = `core.in_order.mispredict_penalty_cycles` (7) for every predictor and issue width, the scalar profile included, `ooo_core` 13 = zsim's dispatch stage; it was 14 and 19). |
| `issue_width` | int | Issue width (auto: alu=1, null=1, ooo=4; in_order_core = the width the timing model runs, i.e. `pim.pe.issue_width` (an in-order host: `system.hosts[].issue_width`) resolved as zsim resolves it, default 2 -- since 1.11.89, it was 1). The in-order ALU count is 3, or 1 for the scalar profile (issue width 1 + `branch_predictor: none`). |
| `num_alus` | int | Number of ALUs. |
| `num_muls` | int | Number of multipliers. |
| `num_fpus` | int | Number of FPUs. |
| `device_type` | int | McPAT device corner: 0 (hp), 1 (lstp), 2 (lop). Anything else is refused at config load (1.11.90); CACTI's lp-dram column is reached through `power.device_corner` on a DRAM-periphery placement, not through this key. |
| `longer_channel_device` | int | 0=short channel, 1=long channel. |
| `number_hardware_threads` | int | Hardware threads per core. |
| `interconnect_projection_type` | int | NoC projection type. |
| `core.pipeline_duty_cycle` | double | Pipeline duty cycle (0-1). |
| `mc.peak_transfer_rate` | int | MC peak transfer rate (MT/s). |
| `mc.databus_width` | int | MC databus width (bits). |
| `mc.number_ranks` | int | Number of memory ranks. |
| `noc.<index>.duty_cycle` | double | NoC level duty cycle (the 0-based level index, as the code looks it up; a level word is refused). |
| `noc.<index>.chip_coverage` | double | NoC level chip coverage (0-based level index). |
| `noc.<index>.total_accesses` | double | NoC level total accesses (0-based level index). |

Only these sixteen names are accepted: any other name under
`power.mcpat_overrides` is refused at load (1.11.106; it used to be stored and
never read), and every value must be a number. In the three `noc.<index>.*`
names, `<index>` is the level's index counted from the PE's own level:
`noc.0.duty_cycle` is the PE's level, `noc.1.duty_cycle` the next one up. An
override for a level that is not priced (no branch router and no endpoint) is
reported as ignored.

### Host-Device Link (`power.link`, legacy `power.pcie`)

```yaml
power:
  link:
    enabled: true
    link_type: pcie_gen5
    model: simple
    base_latency_ns: 500.0
    bandwidth_GBs: 63.0
    num_lanes: 16
```

`power.link` is the preferred name of this block. `power.pcie` is its legacy
name (renamed in 1.11.34, since the block carries CXL, NVLink, UALink,
interposer and DRAM-channel classes as well as PCIe): the loader reads
`power.link`, and reads `power.pcie` only when `power.link` is absent, with a
deprecation NOTE. Every key below is read under either name
(`power.pcie.link_type` = `power.link.link_type`, and so on). Giving both
blocks is refused (1.11.106).

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `power.link.enabled` | bool | `true` | Price the host-device link (its energy and its controller). A declared link enables pricing by default; an explicit `false` keeps the link's timing and drops its energy. |
| `power.link.link_type` | string | the attachment's class | Link class: `pcie_gen3`, `pcie_gen4`, `pcie_gen5`, `cxl_2_0`, `cxl_3_0`, `nvlink_3_0`, `nvlink_4_0`, `nvlink_c2c`, `ualink_1_0`, `interposer` or `dram_channel` (see [Link Types](#link-types-co-simulation)). Absent: the class follows `system.devices[].attachment`. A named class overrides that default with a `[link]` note; a `system.network.links[].type` is the authoritative type when one is declared. Any other word is refused. |
| `power.link.model` | string | `"simple"` | Link timing model word: `simple` (includes M/D/1 queuing; `md1` is an alias), `analytical` or `detailed`; any other word is refused. Validated and printed on the `Interconnect:` line; it does not set the system network's model, which is `system.network.model` (the retired `scope: cosim` form used it as that model). |
| `power.link.base_latency_ns` | double | `500.0` | Per-transaction overhead (ns). When not set, the class's preset ([Link Types](#link-types-co-simulation)); `dram_channel` the part's tRCD + tCL. |
| `power.link.bandwidth_GBs` | double | `63.0` | Peak bandwidth (GB/s), one direction. When not set, the class's preset (rate x lanes x encoding x data-link share); `dram_channel` the part's channel bandwidth. |
| `power.link.num_lanes` | int | `16` | Lane count of a PCIe / CXL link (1, 2, 4, 8 or 16): the link controller McPAT prices and the preset bandwidth. NVLink, UALink and an interposer have their own lane structure. |
| `power.link.num_units` | int | `1` | Link units of the host-link controller. Read only by the co-simulation `trace` method's power path; the `exec` co-simulation prices one unit per device, and a device run prices no host link. |
| `power.link.num_channels` | int | `16` | Channel count of the same controller, read on the same path as `num_units` and only when `num_lanes` <= 0 (the lane count is used otherwise). |
| `power.link.duty_cycle` | double | measured | Link duty-cycle override (0-1), printed beside the measured value. Absent: the co-simulation derives it from the measured crossing bytes over the link's capacity and the run's time (since 1.11.40); the `trace` path takes 0.01. |
| `power.link.total_load_perc` | double | `0` | Link-controller load fraction (0-1). Read only by the `trace` method's power path (absent: 0, said so); the `exec` co-simulation uses the measured duty. |
| `power.link.pj_per_bit_override` | double | unset | Link energy in pJ/bit, replacing the class's cited value; the printed band is then omitted (an overridden figure has no sourced range). Also prices a `dram_channel` crossing, which otherwise carries no separate link energy. |
| `power.link.process_node_nm` | int | the die's node | Process node (nm) of the die the `interposer` link sits on; it selects the UCIe energy row McPAT prices the link with (1.12.18). Accepted: 3 to 90; anything else is refused at load. The rows are measured at `22` and `3`; any other node is priced from them and the run prints the method: above 22 nm the analog PHY is held at the 22 nm row and the digital interface and transaction layer scale by the logic switching-energy ratio E(N) / E(22 nm) (DeepScaleTool), between 3 and 22 nm both are interpolated log-log in the node (see [power.md](power.md#the-host-device-link-ucie)). Absent: the node of the die McPAT prices (`power.tech_node_nm`, default 22 -> the 22 nm row). 3 nm is not a CACTI node, so this key is separate from `power.tech_node_nm`: it changes only the link's per-bit energy, not the die's CACTI/McPAT tables. Rows (pJ/bit, analog PHY + digital interface): 3 nm advanced 0.29 + 0.10, 3 nm standard 0.52 + 0.10, 22 nm standard 1.2 + 0.192 (digital: lower bound), 22 nm advanced 0.669 + 0.192 (lower bound); sources and derivations in [power.md](power.md#the-host-device-link-ucie). With `power.link.pj_per_bit_override` no row is needed. A `power.link` section holding only this key does not mark the link timing as configured. Alias `power.pcie.process_node_nm`. |
| `power.link.controller_clock_mhz` | int | the class's published clock | Link controller clock (MHz, > 0; 0 or a negative value is refused) for any link class (1.12.18). Absent: PCIe/CXL take the PIPE-derived clock; `interposer` takes the UCIe D2D adapter clock McPAT derives as lanes x lane rate / (8 x 64 B FDI) (64 x 16 GT/s -> 2000 MHz; sources in [power.md](power.md#the-host-device-link-ucie)); `nvlink_*` and `ualink_1_0` have no default controller clock and are refused at load without this key (they used to run on a 1000 MHz assumed clock). A given value is printed as the user's. |
| `power.link.header_bytes` | int | the class's | Protocol framing bytes per transaction: charged by the timing model and priced at the link's pJ/bit. Absent: the class's value (PCIe 24, the MWr header with framing and DLL, Neugebauer et al. SIGCOMM 2018; CXL, NVLink and UALink 16; `interposer` and `dram_channel` 0). `0` is a real value. |
| `power.link.coherence_extra_ns` | double | `0.0` | Average extra latency (ns) of a coherent access over the link. |
| `power.link.load_store_ns` | double | the class's | With `os: linux` and a declared host memory (`system.memories[]`): what a guest's load or store of one line in the device's memory node adds over the same access to the host's own memory, in ns: the link's round trip and its protocol and port logic on both sides (the device's DRAM access is its replayed controller's). Absent: the link class's row of `params/link/load_store.yaml` (the Load/store column of [Link Types](#link-types-co-simulation)). 0 to 100000. Read by nothing else (a run without a guest kernel, or one whose device is the host's memory, prints a note). Alias `power.pcie.load_store_ns`. |

---

## System Configuration

A system with `system.hosts[]` is a co-simulation (1.12.9: no scope key; the
nodes decide).

```yaml
system:
  frequency_mhz: 2000
  cache_line_size: 64
  tech_node_nm: 22
  hosts: [...]       # processors
  devices: [...]     # memories with PEs (PIM devices)
  memories: [...]    # memories without PEs (1.12.7)
  network: {...}
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.frequency_mhz` | int | `2000` | Reference system frequency. |
| `system.cache_line_size` | int | `64` | Cache line size in bytes. |
| `system.tech_node_nm` | int | `22` | Technology node (nm). Also available as `technology.node_nm`; giving two of `system.tech_node_nm`, `technology.node_nm` and `power.tech_node_nm` is refused (1.11.106). |

### Hosts

A host has no PEs and no placement level: a `pim` block written on a host node
is dropped with a `[config] WARNING` naming the node and the keys, and the run
continues on the node's other keys (1.12.6, the key schema refused
it through 1.12.5).

```yaml
system:
  hosts:
    - name: cpu0
      core_type: ooo_core
      num_cores: 4
      frequency_mhz: 3000
      tech_node_nm: 22   # valid: 7-90 (tables 7/10/14/22/32/45/65/90, others interpolated; fatal outside)
      memory:
        technology: DDR5
      cache:
        l1d_kb: 32
        l1i_kb: 32
        l2_kb: 256
        l3_kb: 0
      workload:
        binary: ./host_app
        args: ["--mode", "host"]
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.hosts[].name` | string | - | Host node name (required). The retired flat `host:` block (see [Host Block](#host-block-host-scope-cosim----retired-in-1128)) was `system.hosts[0]`, named `host`. |
| `system.hosts[].core_type` | string | `"ooo_core"` | Host core type. |
| `system.hosts[].preset` | string | absent | A named host preset, `params/host/<name>.yaml`: a processor's clock, the size of its L3 and its caches (size, associativity, load-to-use latency, L3 inclusion, in the cache record's `host` format, [cores.md](cores.md#the-hosts-caches)). The host takes them for every key it does not give: `frequency_mhz`, `cache.l3_kb` (unless `cache.l3_kb` or `cache.l3` is given), and in place of the cache record's host core for the cache sizes, associativities and latencies it does not give. The out-of-order core is the core record's either way. With `os: linux` the preset's `system_mode` section also gives the guest's simulated TLB geometry and the cost of user-mode IRET, XSAVE, XRSTOR and VERW instructions (the os record's `tlb` and `user_instruction_cycles`; a `PIMID_SYS_*` variable already set wins). Shipped: `zen4-epyc-9684x` (3700 MHz; 32 KB 8-way L1D at 4 cycles, 32 KB L1I, 1 MB 8-way L2 at 14 cycles, 96 MB L3 at 14.6 ns) and `sapphirerapids-w9-3575x` (2200 MHz, turbo off; the cache record's Golden Cove caches; 96 MB L3, the nearest buildable size to its 97.5 MB). Each file gives the sources of its values. An unknown name is refused (rc 2), naming the presets shipped. The run prints what the preset set. |
| `system.hosts[].num_cores` | int | `4` | Number of host cores. |
| `system.hosts[].allowed_address_ranges` | list of `{ base, size }` | every window of the run | What the host may address (1.12.12). Given, the ranges must contain every device's and memory's window (a host that does not reach a node is not supported; refused naming the node); a range covering addresses no node owns is kept with a WARNING. `system.hosts[].address` is refused by name: a host has no window of its own. |
| `system.hosts[].frequency_mhz` | double | `3000.0` | Host frequency. |
| `system.hosts[].tech_node_nm` | int | inherits device (`22`) | Host technology node. Valid: 7-90 nm (tables at 7/10/14/22/32/45/65/90 under the default `simulation.device_tables: ptm`, a node between two tables interpolated; under `itrs`, tables at 22-90 nm and a node below 22 nm on the 22 nm table at its own feature size) -- any other value is a fatal error (see Process-node resolution). |
| `system.hosts[].memory.technology` | string | `"DDR4"` | Host memory technology. When the device is the host's memory (`is_default_mem` derived `true`) it is forced = the device tech; with a `system.memories[]` entry (1.12.10) it is that memory's `memory.technology`. `system.hosts[].mem` is retired. |
| `system.hosts[].memory.bandwidth_mbs` | int | `-1` | Per-channel host memory bandwidth (MB/s). `-1` = auto from tech. |
| `system.hosts[].memory.topology` | string | per technology | (1.12.65). The memory node's topology: `rdimm`, `udimm`, `sodimm` or `soldered`. It sets the DQ/DQS series stub between the connector and the DRAM in the termination loop: DDR3/DDR4 DIMMs 15 ohm, DDR5 RDIMM 15 ohm, DDR5 UDIMM/SODIMM 0, soldered 0. Defaults: DDR3/DDR4/DDR5 `rdimm` (the host baselines are server class), LPDDR5/GDDR6/HBM2/HBM3 `soldered` (their only topology). Refused: any other value, a DIMM topology on LPDDR5/GDDR6/HBM, any value on a non-DRAM memory, `lrdimm` (data buffers not modelled), `camm2`/`lpcamm2`. The log prints the topology, the stub and its source. Under `is_default_mem: true` the host memory is the device's array and takes the device's topology. |
| `system.hosts[].memory.channels` | int | `-1` | Number of channels of the host's own memory. `-1` = the part record's count (DDR3 and DDR4 1, DDR5 2, HBM3 16). A DDR5 channel is one 32-bit sub-channel: a server with eight DDR5 module channels has `16`. Since (1.14.27) the memory's power, energy and area, its interface, its module registers and its memory controllers follow this key too; before, only the timing did. When the device is the host's memory, `memory.channels` sets its channels. |
| `system.hosts[].memory.ddr5_speed_grade` | int | the run's grade | Since (1.14.27). The DDR5 speed grade of the host's own memory: `3200`, `4000`, `4800` or `5600`. It sets the memory's timings, bandwidth and currents, and leaves the device's memory alone. Refused (rc 2) for a host memory that is not DDR5 and for a host whose memory is the device. |
| `system.hosts[].memory.refresh_kind` | string | `normal` | Since (1.14.30). `memory.dram.refresh_kind` for the host's own DDR5 memory: `normal` or `fine`. Refused if another DDR5 memory of the run has a different value. |
| `system.hosts[].memory.ranks_per_channel` | int | `1` | Since (1.14.27). Ranks on each channel of the host's own memory: 1, 2 or 4. With more than one, the ranks refresh in turn, one every tREFI / ranks, and a rank that waits for its refresh holds only its own requests; the banks, the background power and the dies count every rank. Needs the host memory's replayed controller and a DDR3, DDR4, DDR5 or LPDDR5 memory that is not the device's; refused otherwise (rc 2). While one rank refreshes, its requests can fill the 32-entry queue and hold back the other rank, so a stream of reads alone can be slower than with one rank. |
| `system.hosts[].cache.l1d_kb` | int | record (`48`) | Host L1D size. Absent = the cache record's host core ([cores.md](cores.md#the-hosts-caches)); a host with no `cache:` block, or with some keys of it, takes the record for every key it does not give. |
| `system.hosts[].cache.l1i_kb` | int | record (`32`) | Host L1I size; as `l1d_kb`. |
| `system.hosts[].cache.l2_kb` | int | record (`2048`) | Host L2 size; as `l1d_kb`. |
| `system.hosts[].cache.l2_pair_prefetch` | bool or `next` | the preset's, else the core record's (`true`) | What the host's L2 fetches beside a line it missed. `true`: the other line of the 128-byte aligned pair (Intel's optimization manual, "spatial prefetcher"). `next` (1.14.27): the next line of the same 4 KB page (AMD's Zen 3 and Zen 4 optimization guides describe an "L2 Up/Down" prefetcher that fetches the next or the previous line). `false`: nothing. With `next` the model fetches on every miss and never the previous line; an EPYC 9684X and a Xeon w9-3575X fetched the next line after 82 and 90 % of the misses of a random pointer chase, and no other neighbour as reliably. `true` or `next` on a host without an L2 prefetcher (no L2, `host_prefetch.l2_streamer` false, or a core that is not out-of-order) is a fatal error. |
| `system.hosts[].cache.l3_kb` | int | record (`1920` per core) | Host L3 size, the total, shared by the host's cores. Absent: the record's 1.875 MB slice per core (4 cores 7680, 16 cores 30720; a core count that is not a power of two builds the next power of two of slices). Given: that size with the record's associativity and 33 ns unless `l3_ways` / `l3_latency_ns` are given (the nearest associativity that makes a power-of-two number of sets is built, and said, or the run is refused; [cores.md](cores.md#the-hosts-caches)). `0` is no L3, as `l3: none`. |
| `system.hosts[].cache.l3` | string | absent | `none`: the host has no L3 (the L2's misses go to memory; no L3 is priced; the run prints `L3: none`). The only value; any other is refused (rc 2), as is `l3: none` together with a non-zero `l3_kb`. |
| `system.hosts[].cache.l3_cores_per_group` | int | the preset's, else `0` | How many cores share one L3. `0`: one L3 for all cores. With a number, cores 0 to N-1 share the first L3, the next N the second, and so on; `l3_kb` (or the record's slices of N cores) is the size of each, at most 32. An L2's evictions go into its own group's L3. A line that the own L3 does not hold but another group does comes from there, `l3_other_group_ns` later: a read leaves a copy there, a write takes the line from all others. A line nobody holds comes from memory. Needs `l3_inclusion: non-inclusive`. The preset `zen4-epyc-9684x` gives 8. |
| `system.hosts[].cache.l3_index_hash` | string | the preset's, else `none` | How a non-inclusive L3 picks a line's set: `none`, the low bits of its address; `h3`, a hash of the address (with 2 MB pages the low bits reach only part of the sets that a page could use). No shipped preset gives it. |
| `system.hosts[].cache.l3_other_group_ns` | float | the preset's | What a line takes longer from another group's L3 than from the own one, in ns. Required when `l3_cores_per_group` makes more than one L3 and no preset gives it. |
| `system.hosts[].cache.l3_inclusion` | string | record (`non-inclusive`) | `non-inclusive`: a line read from memory fills the L2 only, the L2's evictions (clean and dirty) are written into the L3, lines shared across cores are copied into it, and a snoop filter tracks the L2s' lines ([cores.md](cores.md#the-hosts-caches)). `inclusive`: the L3 holds every line an L2 holds. Any other value is refused (rc 2), as is the key on a host without an L3. |
| `system.hosts[].cache.l1d_latency_ns` | double | record (5 cycles) | Host L1D latency (ns), the latency the cache charges; `<= 0` or absent = the record's load-to-use (whatever the size). |
| `system.hosts[].cache.l1i_latency_ns` | double | CACTI | Host L1I latency (ns); `<= 0` or absent = CACTI's. |
| `system.hosts[].cache.l2_latency_ns` | double | record (16 cycles load-to-use) | Host L2 latency (ns), the latency beyond the L1D the cache charges; as `l1d_latency_ns`. |
| `system.hosts[].cache.l3_latency_ns` | double | record (33 ns load-to-use) | Host L3 latency (ns), the latency beyond the L2 and before the host fabric the cache charges; as `l1d_latency_ns`. |
| `system.hosts[].cache.l1d_ways` | int | record (`12`) | Host L1D associativity; absent = the cache record's host core (for a size given, the nearest associativity that makes a power-of-two number of sets, or a refusal). |
| `system.hosts[].cache.l1i_ways` | int | record (`8`) | Host L1I associativity; as `l1d_ways`. |
| `system.hosts[].cache.l2_ways` | int | record (`16`) | Host L2 associativity; as `l1d_ways`. |
| `system.hosts[].cache.l3_ways` | int | record (`15`) | Host L3 associativity; as `l1d_ways`. The size and the associativity must make a power-of-two number of sets of 64 B lines. |
| `system.hosts[].cache.l1d_banks` | int | record (slice rule) | Host L1D bank count; absent = the cache record's slice rule (as `cache.l1d.banks`). |
| `system.hosts[].cache.l1i_banks` | int | record (slice rule) | Host L1I bank count; as `l1d_banks`. |
| `system.hosts[].cache.l2_banks` | int | record (slice rule) | Host L2 bank count; as `l1d_banks`. |
| `system.hosts[].cache.l3_banks` | int | record (slice rule) | Host L3 bank count; as `l1d_banks`. Under a sliced L3 (`l3_slicing`), the bank count of one slice. |
| `system.hosts[].cache.l3_slicing` | string or int | `per_core` | How the host L3 is priced; power and area only, the timing is the same under every value. `per_core`: one slice per core -- the cache record's L3 is its built slices (one per core, 1.875 MB each; a core count that is not a power of two has the next power of two of them), a given `l3_kb` is divided by the core count. Each slice is one McPAT instance of size `l3_kb` / slices: McPAT sums their area, leakage and clock trees, each takes its share of the accesses, misses and directory writes and is a leaf of the die's clock trunk, and the run prints `L3: <MB> in <S> slices of <KB> KB (McPAT instances)`. `monolithic`: one array, priced with one bank per slice of the record's bank rule (the pricing of a 64 MB or smaller L3 before slicing). A positive integer: that many slices. A count that does not divide the L3 into whole KB slices is refused, as is the key on a host without an L3. |
| `system.hosts[].cache.l3_slice_kb` | int | absent | The priced slice size (KB). Alone: `l3_kb` / this size slices (it must divide the L3). Together with `l3_slicing` (a count or `monolithic`) the two must agree with the L3 size (count x size = `l3_kb`), or the run is refused naming both. |
| `system.hosts[].floating_point` | bool | `true` | Whether the host cores have an FPU (per node: a device's setting does not leak onto the host). |
| `system.hosts[].fp_emulation_cycles` | int | `0` | Cycles the host charges per FP-class instruction when `floating_point: false`. |
| `system.hosts[].issue_width` | int | `2` | An `in_order_core` host's issue width, 1-6 (1.11.107; as `pim.pe.issue_width`, which a host could not set: before it only `PIMID_INORDER_WIDTH` narrowed an in-order host). Emitted as the host group's `issueWidth` and priced by McPAT at the same width. Refused (rc 2) on any other host core type, where it would change nothing, and outside 1-6. |
| `system.hosts[].branch_predictor` | string | the core record (`pag`) | An `in_order_core` host's branch predictor, `pag` or `none` (1.12.1; as `pim.pe.branch_predictor`). Emitted as the host group's `branchPredictor` and priced by McPAT the same way (`none`: no predictor). Refused (rc 2) on a host without a branch predictor, where it would change nothing, and for any other word. An `ooo_core` host takes `ltage` (the default since 1.14.27) or `pag` (the model's own predictor with 18 outcomes of history per branch, the default of earlier releases). `ltage` is the published L-TAGE predictor (A. Seznec, *The L-TAGE Branch Predictor*, Journal of Instruction-Level Parallelism 9, 2007), with histories of 4 to 640 branches in 12 tagged tables (241.5 Kbit) and a 256-entry loop predictor. `pag` mispredicts the exit of every loop longer than its history, which the processors of today do not; their makers do not publish their predictors, so `ltage` is a published design and not one processor's. It keeps one history per core and is updated at the prediction. McPAT prices its tables by their sizes; the writes of the tagged tables and of the loop predictor are McPAT's estimate. With `issue_width: 1` and `none` an in-order host is the scalar single-issue PE. |
| `system.hosts[].cache_flush` | string | `model` | Host cache-flush instruction handling (`CLFLUSH`, `CLFLUSHOPT`, `CLWB`, 1.14.27): `model` (default) invalidates (`CLFLUSH`/`CLFLUSHOPT`) or cleans (`CLWB`) the addressed cache line across all host cache levels with at most one writeback to memory if modified; `ignore` leaves host caches untouched while keeping instruction timing. Any other value is refused (rc 2). |
| `system.hosts[].nt_stores` | string | `ordinary` | The streaming (non-temporal) stores of an `ooo_core` host (`MOVNTI`, `MOVNTPS`/`MOVNTPD`, `MOVNTDQ`, `MOVNTQ` and their VEX forms, 1.14.27). `ordinary` (default) prices them as ordinary stores: the line is read into the caches and written back later. `model`: the stores of a line gather in a write-combining buffer (one of the core's L1D fill buffers) and the line goes to memory without being read; a cached copy is dropped; the buffer is held until the memory controller accepts the write, and `SFENCE`, `MFENCE` and locked instructions wait for all of them. A buffer that leaves before it holds the whole line is one partial write. The run prints the counts (`Host streaming stores`). `model` on any other host core type is refused (rc 2). With the default, a run that executed any in its region of interest prints their number in an `[isa] WARNING` line. |
| `system.hosts[].store_read_skip.from_load` | number, 0 to 1 | none | Ordinary stores of an `ooo_core` host that skip the read of their line (1.14.27). A store that misses the caches normally reads its line from memory first; processors leave this read out for lines they expect to be written in full, when the memory is busy. The exact conditions are not published, so the section has no default values: without it every such store reads its line. `from_load` is the memory's traffic in the last phase, as a part of its peak, from which reads are left out (0: always). The end of the run prints the mean and the largest traffic by phase, to compare with. Needs a host with a memory of its own and that memory's replayed controller, and cache lines of at most 64 bytes. |
| `system.hosts[].store_read_skip.share` | number, 0 to 1 | none | The part of the eligible reads that is left out, evenly spaced (0.5: every second one); both keys of the section must be given (1.14.27). A read is eligible when the memory is at or above `from_load` and the line below or above was written in full by the same core's ordinary stores; the L2 prefetches such a store starts follow the same rule. The stores of string instructions (`REP STOS`, `REP MOVS`) keep reading their lines. A line whose read was left out is read after all when the program reads it, or stops following it, before every byte was written. The end of the run prints how many reads were eligible, left out and made up for. |
| `system.hosts[].sw_prefetch` | string | `ignore` | The software prefetch instructions of an `ooo_core` host (`PREFETCHT0`, `PREFETCHT1`, `PREFETCHT2`, `PREFETCHNTA`, 1.14.27). `ignore` (default): they do nothing, as in earlier releases. `model`: a prefetch is a load that no instruction waits for. It takes a load port and, in full-system mode, looks up the TLB. If its line is not in the L1D, it takes a fill buffer until the line arrives. A later load or store of the line waits only for the rest of the way. All four forms bring the line into the L1D. A prefetch of a page that is not mapped does nothing. An operand with a segment base or a 32-bit address is not followed. `PREFETCHW` is not modelled. The run prints the counts (`Host software prefetches`). `model` on any other host core type is refused (rc 2). Instructions of processing elements are not modelled. With the default, a run that executed any in its region of interest prints their number in an `[isa] WARNING` line. |
| `system.hosts[].late_prefetch` | string | `shifted` | Since (1.14.27). An `ooo_core` host whose L1D fill buffers are all busy starts a line request late. What that does to a line an L2 prefetch is already bringing: `shifted` (default) moves its arrival by the same delay, as in earlier releases, so the core waits longer than the line takes. `arrival`: the line comes when it comes, and only the rest of the request starts late. Only runs with late prefetches under a heavy memory load change. The change can go either way: the cores send their requests sooner, which also loads the memory more. On one saturated DDR4 channel a load that waits behind 4 to 16 streaming cores took 14 to 29 % longer with `arrival`. All hosts of a run take the same value. |
| `system.hosts[].pg` | bool | `false` | Power-gate the host as one piece: cores and host memory controller share one domain and one idle residency. Since 1.11.106 the residency is 1 minus the measured union of core-active and host-MC-active phases; it used to take max(core, mc), which understates activity and over-credits the gating. A stats file without the union counter falls back to the max and the `[pg]` line says it over-credits. |
| `system.hosts[].workload` | map | - | Per-host workload: `binary`, `args`, `env`. A node without a `binary` inherits the top-level binary and args. |
| `system.hosts[].workload.env` | map | `{}` | Environment for the node's workload, read since 1.11.106 (documented earlier and ignored). The system runs as one simulated process, so the map joins that process's environment, the top-level `workload.env`. Nodes are applied in file order, hosts before devices; a name already set with a different value takes the node's value and the run prints a NOTE naming both values. A value that is not a map of `NAME: value` is refused. |

#### Guest Operating System (`os`, `os_config`)

A host runs its workload in one of two ways ([modes.md](modes.md)). With
`os: none` (the default), SE mode, the program runs under `qemu-x86_64` as a
user process, as in every earlier release; configurations without the key run
in SE mode (the region's start state is `simulation.roi_start`, cold by
default; `warm` is the start of earlier releases). With
`os: linux` the program runs inside a Linux guest under
`qemu-system-x86_64`: the guest kernel, its page tables, system calls and
interrupts execute along with the program. `--os none|linux` on the command
line sets `os` for every host and overrides the YAML.

```yaml
system:
  hosts:
    - name: cpu0
      num_cores: 4
      os: linux
      os_config:          # optional; every key has a default
        cpus: 4
        memory: 2G
        snapshot: auto
        profile: genoa    # kernel event costs (default: the cpu_model's profile)
```

How an `os: linux` run proceeds (`guest/run/pimid-guest`, see
[guest/README.md](../guest/README.md)):

- The guest boots without the simulator, waits for a run request, and its
  machine state is saved (a snapshot). The boot is never timed.
- The run resumes the snapshot under `qemu-system-x86_64` with the PIMID
  plugin. The workload binary is copied into the guest and started there with
  the workload's arguments and environment (the OpenMP runtime's variables,
  PIMID's guest-read variables and `workload.env`, as in SE mode).
- The program's ROI markers start and end the measured region; a program
  without markers is measured as a whole.
- The program, its arguments and its environment reach the guest through a
  QEMU firmware configuration file, never the kernel command line, so every
  run of one snapshot has the same command line.
- A host alone (no device and no `system.memories[]` entry; allowed only with
  `os: linux`, e.g. `examples/host_only_linux.yaml`): the guest has one memory
  node, the host's memory, with every guest CPU, sized by `os_config.memory`.
  Every access goes to the host's own memory controller (`hosts[].memory`,
  replayed as a declared host memory is). This is the host-only Linux baseline,
  and the machine the kernel event-cost calibration runs on.
- With a device the guest has two memory nodes. Node 0 is the host's memory, with every
  guest CPU (`os_config.memory`); node 1 is the device's memory, without CPUs.
  The guest kernel places pages itself (first touch, `mbind`, `numactl`), and
  each access is priced by the node its guest-physical address lands in:
  - the device is the host's memory (no `system.memories[]` entry, the
    co-simulation default): both nodes are the device's array behind the
    host's memory controller, as the host uses it in SE mode. Node 0 is the
    host's share, the lowest pages of every placement unit, spread by the
    host's interleave (`memory.controller.host_interleave_bytes`); node 1 is
    the rest of every unit, by the device's address map: frame f of the node is
    in unit f / P1 (P1 = the unit's pages left after the host's share), as
    `pages_per_unit` lays a unit out;
  - a declared host memory (`system.memories[]`): node 0 is that memory, on
    its own controller; node 1 is the whole device, reached over the
    host-device link on the device's replayed controller. A node-1 access
    pays the host's memory path, the link's load/store latency of its class
    (`power.link.load_store_ns`; the classes' values in
    [Link Types](#link-types-co-simulation)) and the device's controller.
  Node 0 starts at address 0, node 1 at 4 GiB (after node 0's part above
  4 GiB when node 0 is larger than 3 GiB). The run prints `[guest] guest memory
  nodes`, `[system] guest memory` with the layout, and at the end `[system]
  guest memory requests by node`; the guest's system markers
  (`zsim_sys_mark`) print the requests so far by node. See
  [guest/README.md](../guest/README.md#memory-nodes).
- `system.page_placement: standalone` (the simulator's own placement in SE
  mode) is refused with `os: linux` (rc 2): the guest kernel places the pages.

The workload binary must be statically linked, or the guest image must hold
its loader and libraries; a dynamic binary whose loader the image does not
hold is refused by name. `guest/image/build_initramfs.sh` builds PIMID's
kernels (stream triad, gemv, bfs, stencil_2d and histogram; serial, OpenMP and
MPI) static, into `guest/out/bin`; with the OpenMP target toolchain it also
builds their OpenMP target versions (stream triad, gemv, histogram), which are
dynamic, and adds their loader and libraries to the image
([openmp_target.md](openmp_target.md)); with MPICH (`external/mpich`,
`guest/mpich/build_mpich.sh`) it builds the MPI kernels with MPICH as well
(`<kernel>_mpich`, dynamic) and adds MPICH's `mpiexec` and library.

The guest CPU has no PCID (QEMU's TCG does not offer it), so every switch of
address space flushes the simulated TLB's non-global entries: a pipe round
trip between two processes on one CPU makes about 84 page walks, about 6 % of
its simulated time, that a processor with PCID avoids.

**Context switches.** The switch of a guest CPU from one process to another
is an event of its own, `context_switch`: a CR3 write that loads another
page-table root than the same CPU's previous CR3 write (a reload of the same
root, a TLB flush, is not one), detected in the guest's own instruction order.
When the guest kernel isolates its page tables (page-table isolation: the Intel
CPU models whose command line does not turn it off; the run log says `guest
kernel page-table isolation: on`), every kernel entry and exit switches
between the two halves of one address space's PGD pair; those writes are not
switches, and only a change of address space counts. The guest runner reads the
isolation from the guest kernel's CPU flags at the snapshot boot.
It prices the work of a switch that the other kernel events do not carry: the
bookkeeping a processor's kernel does around a switch outside the simulated
instructions, state saved lazily, the cost of entering another address space.
Qualitatively, `context_switch.enabled` in the os record
(`params/os/default.yaml`; `true` by default, `PIMID_SYS_CONTEXT_SWITCH_ENABLED=0`
for one run) turns its detection, counter and charge on or off.
Quantitatively, the profile's `event_cycles.context_switch` (see
`os_config.profile`; `PIMID_SYS_CONTEXT_SWITCH_CYCLES` for one run) is its
cost in host-core cycles. The run's event counters report `context_switch`.

**Wake-ups.** A guest CPU with nothing to run halts (HLT) and leaves its
core; an interrupt from another CPU, a timer or a device wakes it, and it
resumes at the time that interrupt was raised. A processor's CPU instead waits
in an idle state and takes time to leave it, and its kernel does idle-exit
work the guest's halt path does not have. The wake-up is an event of its own,
`wake`: the end of a guest CPU's halt in the region of interest. A wake that
reaches a CPU before it halted is not one, and a PE's start is not one. Its
cost is added to the time the CPU resumes at and counts as waiting, like the
halt itself: the `cycles` statistic (busy cycles) and the power model's
activity do not include it, the run time and the time-stamp counter the guest
reads do. Qualitatively, `wake.enabled` in the os record
(`params/os/default.yaml`; `false` by default, `PIMID_SYS_WAKE_ENABLED=1` for
one run) turns its counter and charge on or off; a profile turns it on with a
`wake: enabled: true` block (the `genoa` and `sapphirerapids` profiles do).
Quantitatively, the profile's `event_cycles.wake` (`PIMID_SYS_WAKE_CYCLES` for
one run) is its cost, one cost for every wake-up. `wake.cost` in the os record
(since 1.14.2; `cycles` by default, `PIMID_SYS_WAKE_COST` for one run,
`os_config.wake_cost` for one host) says what that number is. With `cycles` it
is host-core cycles, the same number at any host clock. With `time` it is the
cost at the clock the profile was fitted at (its host preset's: 3700 MHz for
`genoa`, 2200 MHz for `sapphirerapids`), and a host at another clock pays the
same time, rounded to the nearest cycle: `genoa`'s 5109 cycles are 2762 cycles
on a 2000 MHz host. With `split` the profile's measured clock-independent part
(`wake: exit_ns`) is a time and the rest cycles. At the profile's own clock
the three give the same cost. Measured on the EPYC 9684X, a wake-up is almost
all kernel work that scales with the clock: the native pipe round trip between
two CPUs at 3.68, 1.98 and 1.48 GHz leaves 103 ns per wake-up (+- 149 ns) that
does not (`genoa`'s `exit_ns`), so `cycles` is the default and `time`
undercharges a slower host (by about 46 % at 2000 MHz); `sapphirerapids` has
no `exit_ns` (its clock could not be held for the measurement), so `split` is
refused with it. A profile without a host preset needs `cycles`.
`wake.by_halt` (since 1.14.2; `false` by default, `PIMID_SYS_WAKE_BY_HALT=1`
for one run) adds the deeper idle states a longer halt reaches: the profile's
`wake: by_halt_ns` table gives the extra exit time after a halt of a given
length, measured on its processor with the clocks held (`genoa`: +1.05 us
after 200 us, +1.77 us after 1 ms, +14.9 us after 3 ms; `sapphirerapids`:
+4.44, +5.42 and +5.62 us), linear between its points and the end values
outside them, a time at the host's clock. The halt runs from the CPU's halt to
its wake; the table starts at 0, since `event_cycles.wake` prices the short
halts of the profile's fit. The run's event counters report `wake`, and the
settings line says whether it is on and what it costs; with `wake.by_halt` a
`[system] wake-ups by halt length` line at the end gives the extra cycles.

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.hosts[].os` | string | `none` | `none`: SE mode, the program alone under `qemu-x86_64`, its system calls served by the host's kernel. `linux`: OS mode, Linux and the program under `qemu-system-x86_64` (see [modes.md](modes.md)). Any other word is refused (rc 2). `linux` needs `--method exec`, exactly one host and one workload binary for the run; a device run (no host) with `--os linux` is refused. A host alone (no device, no `system.memories[]` entry) runs only with `linux`, with one guest memory node; with `none` a host needs a device. |
| `system.hosts[].os_config` | map | absent | Settings of the guest, read only with `os: linux` (given with `os: none`, refused: they would change nothing). Every key is optional. |
| `system.hosts[].os_config.kernel_profile` | string | `default` | Which shipped guest kernel runs, both stock Linux 6.8.12 built by `guest/kernel/build.sh`: `default` (`guest/out/bzImage`: `x86_64_defconfig` plus the options PIMID needs) or `trimmed` (`guest/out/bzImage-trimmed`: the same without graphics, sound and USB drivers, which the guest has no devices for; a smaller kernel and a shorter boot). Any other word is refused (rc 2). |
| `system.hosts[].os_config.kernel` | string | the `kernel_profile` kernel | The guest kernel (a bzImage), a path. Given, it overrides `kernel_profile`. The shipped kernels run at most 64 CPUs (`CONFIG_NR_CPUS`). For more, set that option in a copy of `guest/kernel/config-6.8.12` (up to 512), build it with `guest/kernel/build.sh --out DIR`, and give `DIR/bzImage` here; the limit is read from the `kernel.config` beside it. |
| `system.hosts[].os_config.initrd` | string | `guest/out/initramfs.cpio.gz` | The guest root image (an initramfs). The default is the busybox image that `guest/image/build_initramfs.sh` builds; `guest/image/build_rootfs.sh` builds larger ones. |
| `system.hosts[].os_config.cmdline` | string | the line in `guest/run/cmdline`, plus the words `guest/run/cmdline.models` gives the CPU model, plus `hashdist=0` with a device memory node | The kernel command line, the same for every run. Its content and length are part of the guest machine: the run log prints it with its length. A per-model addition makes the guest kernel turn on the same mitigations as the native processor (`SapphireRapids`: `pti=off mds=off`). With the device's memory node the kernel keeps its boot-time hash tables on the CPUs' node (`hashdist=0`), so they do not take the device node's lowest frames (the first PE's own unit). A line given here is used as given, with no addition. |
| `system.hosts[].os_config.cpus` | int | `num_cores` | Guest CPUs, 1 to `num_cores`; each runs on one of the host's simulated cores. |
| `system.hosts[].os_config.memory` | string | `1G` | The guest's first memory node, the host's memory (it has the guest CPUs): a whole number of MiB, as QEMU's `-m` takes it (a number of MiB, or a number with K, M, G or T). The guest's second node is the device's memory, without CPUs, sized from the device (see below); a host alone (no device) has this node only, on the host's own memory controller. When the device is the host's memory (no `system.memories[]` entry) the first node is a share of the device's array, and a size that leaves the device no memory for the second node is refused (rc 2). |
| `system.hosts[].os_config.cpu_model` | string | `EPYC-Genoa` | The QEMU CPU model the guest sees: any model `qemu-system-x86_64 -cpu help` lists, checked when the configuration is loaded (an unknown name is refused, rc 2; QEMU options may follow a comma). Under `EPYC-Genoa` (the default), `EPYC-Milan`, `EPYC-Turin`, `SapphireRapids` and `GraniteRapids` the stock kernel sets `rep_good`, `erms` and `fsrm`, and clears and copies pages with its string-instruction routines (`rep movsq`, `rep movsb`, `rep stosb`). After the boot the run reads the guest kernel's CPU flags; without `rep_good` (for example under `max`) it prints one warning: page copies then take the kernel's slow path (a register loop instead of `rep movsq`), and page clears too when the model also lacks `erms`. See [guest/README.md](../guest/README.md). |
| `system.hosts[].os_config.profile` | string | the CPU model's profile | The kernel event-cost profile, `params/os/profiles/<name>.yaml`: the host-core cycles OS mode adds to each kernel event (system call entry and exit, exception, interrupt, IRET, CR3 write, INVLPG, XSAVE, context switch, wake-up, ...; the `event_cycles` of `params/os/default.yaml`). Absent: the profile fitted for `cpu_model` (`genoa` for `EPYC-Genoa`, `sapphirerapids` for `SapphireRapids`); a model without one takes `genoa`, and the run log says so. `lean` (hardware costs only, no mitigation) and `mitigated` (a Skylake-SP server with page-table isolation, IBRS and MDS buffer clearing) are named options. The costs are core cycles, so a profile applies to any host clock; each profile names the host preset it was fitted on. A `PIMID_SYS_<CLASS>_CYCLES` variable in the environment replaces that class's cost for one run. An unknown name is refused (rc 2), naming the profiles shipped. |
| `system.hosts[].os_config.event_cycles` | map | absent | Per-class overrides of the profile's kernel event costs, in host-core cycles: `{wake: 3130}` replaces the profile's wake-up cost and keeps its other classes. The classes are the profile's: `lock`, `syscall`, `sysret`, `iret`, `exception`, `interrupt`, `kernel_ret`, `kernel_indirect`, `cr3_write`, `invlpg`, `swapgs`, `xsave`, `wrmsr`, `verw`, `context_switch`, `wake`. Another name, or a value that is not a whole number from 0 to 100000000, is refused (rc 2). A wake-up cost applies where the wake class is on (the `genoa` and `sapphirerapids` profiles turn it on); with the os record's `wake.cost: time` it is taken at the profile's clock, as the profile's own is. A `PIMID_SYS_<CLASS>_CYCLES` variable in the environment still replaces a class for one run. The run log (`[guest] kernel event costs: ...`) names the classes this key set. |
| `system.hosts[].os_config.wake_cost` | string | the os record's `wake.cost` (`cycles`) | Since 1.14.2: what the profile's wake-up cost is at this host's clock: `cycles` (host-core cycles at any clock; measured to be the right model on the EPYC 9684X), `time` (the same time as at the profile's clock), or `split` (the profile's `wake: exit_ns` a time, the rest cycles; refused with a profile that has no `exit_ns`). `PIMID_SYS_WAKE_COST` in the environment still wins, for one run. See Wake-ups above. |
| `system.hosts[].os_config.snapshot` | string | `auto` | `auto`: the snapshot is made once for this guest machine (QEMU binary and firmware, kernel, image, command line, CPUs, memory, CPU model) and reused by every later run of it; it is kept in `PIMID_GUEST_CACHE` (default `~/.cache/pimid/guest`). A file path: that snapshot, made there if it does not exist; a snapshot made for another machine is refused, naming what differs. `none`: no snapshot; the guest boots under the simulator, so the boot is timed. |
| `system.hosts[].os_config.snapshot_deterministic` | bool | `true` | How a snapshot is made (one that already exists is used as it is). `true` (deterministic): the boot runs under PIMID's fixed schedule and instruction-count clock (the plugin `libpimid_detboot.so`, as before the ROI of a run) and the snapshot is taken at a fixed point of `/init`, so the file is the same bit for bit wherever and however often it is made. `false` (host-timed): the guest boots on QEMU's own clock and speed and the snapshot is taken while `/init` waits for the run request; the boot is faster, two snapshots of one machine are different files, and every run of one snapshot repeats. It is part of the snapshot key, so the two kinds are kept as different files. |
| `system.hosts[].os_config.mpi_runtime` | string | `pimid` | How an MPI program's ranks run in the guest (`workload.type: mpi`, `--mpi-ranks N`). `pimid`: PIMID's MPI library makes them threads of one process, as in SE mode (a program built with it: the image's `<kernel>_mpi`). `mpich`: the guest image's MPICH starts them as N processes, `mpiexec -n N -launcher fork -bind-to core <program>` (a program built with MPICH's `mpicc` or `mpicxx`, `external/mpich/bin/`: the image's `<kernel>_mpich`; give the host at least N + 1 cores, since mpiexec and its proxy also need a CPU now and then, and the run log warns when N is the cores or more); their messages go through MPICH's shared-memory channel and are timed as the guest's own execution, and each rank may mark its own region (the region runs from the first `roi_begin` to the `roi_end` that closes the last open one). A program built for the other runtime is refused before the run (rc 2), and so is any other word. For a workload that is not MPI the key changes nothing, and the run log says so. It does not change the guest machine, so it is not part of the snapshot key. |
| `system.hosts[].os_config.mpi_bind` | string | `core` | With `mpi_runtime: mpich`: how mpiexec places the ranks. `core`: each rank bound to one guest CPU (Hydra's `-bind-to core`), so the guest kernel never puts two polling ranks on one CPU while another idles. `none`: the ranks are left to the guest kernel's scheduler, which can do that for milliseconds (it does not move a task that ran in the last 0.5 ms). Refused (rc 2) with `mpi_runtime: pimid`, whose thread ranks it would not change, and for any other word. Not part of the snapshot key. |
| `system.hosts[].os_config.phase_ns` | number | absent (`simulation.phase_length` cycles: 5 000 ns at the default 10 000 cycles and 2 GHz) | The simulator's phase, in ns of guest time; it sets `simulation.phase_length` to the host cycles of that time (rounded; giving both, with different phases, is refused). Inside the ROI the guest clock, and so every guest timer, moves once per phase, so a timer interrupt arrives up to one phase after its deadline: a shorter phase is more punctual and slower, since every phase ends at a barrier of all cores (measured with 2- and 4-CPU guests on AMD and Intel hosts: 1 000 ns took 2 to 27 % more host time in the ROI than 5 000 ns, with five times the phases; a guest timer woke its thread a median 4.1 to 4.8 us after its deadline rather than 6.1 to 6.5 us, and 90 % of wakes came within 5.4 to 6.1 us rather than 8.6 to 8.9 us. About 3.1 us of that, the shortest delay at any phase, is the guest kernel's own path from the interrupt to the thread; `guest/tests/timerlat.c` measures it). It also sets the other per-phase quantities: the fixed thread order's phase and the NoC feedback epoch (`simulation.det_epoch_phases` phases); the DRAM epoch stays at `simulation.dram_epoch_cycles`, the nearest whole number of the new phases. From 100 to 1 000 000 ns, and at least 1 000 host cycles (500 ns at 2 GHz). Runs repeat bit for bit at any setting. The snapshot is taken before the simulation starts, so the phase is not part of the snapshot key. |
| `system.hosts[].os_config.untimed_turn_insns` | number, 0 .. 100 000 000, or `adaptive` | 0 (adaptive turns; `run.untimed_turn_insns` of `params/os/default.yaml`) | The turn of the untimed schedule, in guest instructions: before the ROI the guest CPUs run one at a time, each for a turn of instructions before the next one runs. **0** (the default; the word `adaptive` means the same): adaptive turns, 1 000 instructions whenever a program runs, and 100 000 only while Linux boots under the simulator without a snapshot (`snapshot: none`), until the guest is ready (the `os` record's `run.untimed_turn_run` and `run.untimed_turn_boot`). A run that resumes a snapshot starts after that point, so it takes 1 000-instruction turns throughout. **N > 0**: turns of N instructions for the whole run (100 000: long turns throughout). `PIMID_SYS_UNTIMED_TURN_INSNS` in the environment overrides the key, with the same values. The snapshot's boot always uses its own 100 000, so snapshots and their keys do not depend on the key. Why short turns: when a program releases its threads or ranks (a barrier, a thread start) just before its ROI begin marker, the ones that get turns before the marker run part of the region's work untimed, before measurement starts, and how much depends on where the turn boundaries fall. With 100 000-instruction turns (50 us of guest time each, as long as a small region) a 16-rank MPI histogram measured a third of its region, and a few KiB more in the guest image moved its run time by up to 3x; with 1 000-instruction turns the threads advance nearly together, as on a machine, and the same program measures its whole region and varies by 2 %. Single-threaded regions are not affected. Short turns can make the untimed part before the ROI take more host time: over a set of 103 OS-mode test cells about 5 % more in all, and up to about twice as long for a cell whose untimed part dominates its run (a 64-rank MPI program on 64 PEs: 13 minutes against 7.5). |
| `system.hosts[].os_config.perturb_seed` | integer, 0 .. 4096 | 0 | 0: the guest image as built, bit for bit. k > 0: the guest runner appends a padding member of 4 x k KiB (`/pimid-pad/pad`, bytes derived from k) to the image, a small, repeatable change of the guest's initial state (the unpacked size and the page allocator's state; nothing the guest runs). Each seed is its own guest machine with its own snapshot key, the same on every host. `PIMID_PERTURB_SEED` in the environment overrides it. Multi-CPU OS-mode results depend on the guest's schedule (which CPU wins a wake, where a timer falls), and results on the PEs on where the guest places their pages, so their spread over seeds shows how much the initial state moves them: `scripts/perturb_seeds.py` runs one configuration over several seeds (5 by default) and prints the mean and the spread. For multi-CPU and PE results in a paper, report the mean and the spread over 5 or more seeds rather than one seed's value. Gates, regressions and the reproduction set run seed 0. This follows common full-system simulation practice: runs are deterministic by default, and perturbed runs are averaged. |

The run prints `[guest]` lines: the guest machine and its snapshot key, the
kernel and image hashes, the kernel command line and its length, the
program, how its ROI is marked (a program that marks its own region and
exits inside it, before its roi_end, has the region closed at its exit, with a
`[system] the program ended inside its region of interest` line), the guest
kernel's string-copy features
(`rep_good`, `erms`, `fsrm`), and the simulator variables (`PIMID_*`,
`ZSIM_*`) passed to QEMU. `PIMID_QEMU_SYSTEM` names the
`qemu-system-x86_64` binary (default: `external/qemu-system/bin/`, where
`scripts/build_qemu.sh` installs it, then `PATH`), `PIMID_QEMU_FIRMWARE` its
firmware directory (default: `share/qemu` beside the binary's `bin`
directory). QEMU runs with `-nodefaults -nic none` (no network card) and with
`PIMID_SYS_VCLOCK=1`: the guest's time stamp counter counts the guest clock
the simulator drives. Set `PIMID_SYS_VCLOCK` to `0` (or empty) in the
environment to leave the counter as QEMU has it; the setting is part of the
guest machine, so it has its own snapshot.

**Repeatable runs.** Every run of one snapshot with one configuration and one
program repeats bit for bit, whatever the number of guest CPUs, the host and
its load: the statistics (`zsim.out`) and every ROI-scoped line of the run log
are the same. Nothing the guest sees comes from the host:

- The guest CPUs run in PIMID's fixed order: before the first ROI begin marker
  one at a time, in turns of instructions (`os_config.untimed_turn_insns`; by
  default 1 000 while a program runs and 100 000 while the guest boots without
  a snapshot, the `os` record's `run.untimed_turn_*` fields in
  `params/os/default.yaml`; a PAUSE instruction, the spin-wait hint, ends a
  turn and counts as its full length);
  inside the ROI in the
  simulator's own order. A CPU woken by another (an inter-processor interrupt) or by a timer
  rejoins at its place in that order.
- PIMID drives the guest clock from the moment the snapshot resumes: by
  instruction count before the ROI (`run.untimed_ps_per_insn`), by simulated
  time inside it, skipping ahead while every CPU is halted. The time stamp
  counter a CPU reads is its own simulated time at the block that reads it
  (one count per nanosecond, never below a value already read), so two reads
  a few instructions apart differ. The device timers a CPU reads (the PIT,
  the HPET, the ACPI PM timer, the local APIC timer) read the same time, so
  the guest kernel calibrates its time stamp counter at 1000 MHz on every
  boot. Timers fire when the guest clock passes
  their deadline: inside the ROI the clock moves at the simulator's phase
  boundaries (`os_config.phase_ns`, 5 us with the defaults), so a timer
  interrupt arrives up to one phase after its deadline (the guest clock is the
  same on every CPU only at a phase boundary); before and after the ROI, at
  the end of a turn. While every CPU is halted, the clock skips straight to
  the next deadline.
- QEMU runs with `-seed 0` (RDRAND and RDSEED from a fixed seed) and
  `-rtc base=2024-01-01T00:00:00,clock=vm` (the guest's date starts at a fixed
  time and follows the guest clock); both are part of the snapshot key.

The run log says this at the start (`[system] repeatable: ...`) and counts
it at the end (`[system] repeatable runs: ...`): the instructions and turns
before the ROI, the CPUs that joined the ROI, the wakes, and the two kinds of
event that come from outside PIMID's order. An interrupt raised outside a
guest CPU is a device completing in QEMU's main loop; PIMID's machine
(`-nodefaults -nic none`, no disk) has none after the snapshot, and a run
that counts one prints a warning, since it may not repeat. Work queued for a
guest CPU by another thread (QEMU's RCU thread asking every CPU to pass a
quiescent point) runs between two of that CPU's blocks, or inside the idle
wait of a halted CPU, and changes nothing the guest sees; its count follows
host timing.

A run that stops making progress (no simulator phase ends, and before the ROI
no guest instruction runs) for 1800 s of wall time ends with an error instead
of hanging: `[system] FATAL: the simulation made no progress ...`, with the
phase, the joins the fixed order still awaits, each guest CPU's state (woken,
waiting to rejoin, halted) and the untimed schedule's state. Set
`PIMID_SYS_WATCHDOG_S` to another bound in seconds (`0`: none). The bound
only ends such a run; no simulated value depends on it.

A signal to pimid (SIGTERM, SIGINT or SIGHUP: a job's time limit, a
timeout, Ctrl-C) ends the run and the guest's QEMU with it, within seconds.
pimid forwards the signal to the processes it started, kills any still
running `PIMID_TERM_GRACE_S` seconds later (default 15), and exits with 128
plus the signal. A QEMU also ends when pimid or the guest runner dies.
Inside the timed ROI the simulation stops at once and writes no statistics:
a run cut short is not a result.

**Variation over the guest's initial state.** A run repeats bit for bit, but a different initial state of the guest
(another image, another snapshot) can move a multi-CPU OS-mode result, as a machine's run time varies from run to
run. `scripts/perturb_seeds.py --seeds N -- build/pimid ...` runs one configuration over N perturbation seeds
(`os_config.perturb_seed`, through `PIMID_PERTURB_SEED`) and prints, per seed and in summary (mean, coefficient of
variation, minimum and maximum), the run time and the energy (the run's Total Power times its run-time window).
Measured over 9 seeds with 1 000-instruction untimed turns: a CV of 0.5 % for the calibration rows, 2-5 % for 4-
and 16-CPU OpenMP and MPI kernels, at or below the same programs' run-to-run spread on real machines (9-26 %).
Results on the PEs can move more, since the initial state decides where the guest places their pages: over 5 seeds
the largest run time of an OpenMP `target` STREAM triad on 64 PEs was 31 % above the smallest (lavaMD on 4 PEs: 2.3
% over 3 seeds). For multi-CPU and PE results in a paper, report the mean and the spread over 5 or more seeds;
gates, regressions and the reproduction set stay on seed 0.

Which lines repeat: `zsim.out`, the `[roi]` lines, every model's report, and
the `[system]` lines marked `(ROI)` count the region of interest. The lines
marked `(whole run)` count the whole QEMU run (the guest clock, the REP
strings and exception deliveries, the repeatable-runs counters); they repeat
too, except the work queued by another thread, which follows host timing.
Lines with host times (wall time, speed) never repeat. After the ROI end the
guest runs on to its power-off unsimulated, under the same one-at-a-time
schedule and instruction-count clock as before the ROI, so the program's
output after the ROI repeats as well; nothing measured depends on it.

**Run time and halted CPUs.** In OS mode the run time (`roiWallCycles` in
`zsim.out`, the `[roi] run time` line) is the simulated time from the
program's `roi_begin` to its `roi_end` on the global clock, for one process or
many alike and whatever the guest CPUs do meanwhile: time a CPU spends halted
(HLT, the guest kernel's idle loop) is in it, and so is time the guest clock
skips while every CPU is halted (the `[roi] OS mode` line gives that part).
A guest CPU's clock keeps running while it is halted, as a real core's time
stamp counter does. When an interrupt wakes it, it resumes at the time the
interrupt was raised: the waking CPU's clock for an inter-processor interrupt,
the phase boundary for a timer. The time stamp counter it reads and the clock
its memory requests carry then cover the halt. A core's `cycles` in `zsim.out`
stay its unhalted (busy) cycles, the count the power model prices activity on;
its `wakeSyncs` and `wakeSyncCycles` count the wakes that moved its clock
forward and by how much (the `[system] halted CPUs` line sums them). The time a
CPU takes to leave a hardware idle state and an interrupt's delivery latency
are the wake class's (Wake-ups, above): with it on (the `genoa` and
`sapphirerapids` profiles) a woken CPU resumes `event_cycles.wake` cycles after
its interrupt is raised, with it off at that instant. The cores of the guest
CPUs keep elapsed time whether they are out-of-order or in-order; a PE keeps
the device's clock.

A message-passing program on the host (`--mpi-ranks`, `workload.type: mpi`)
runs its ranks as threads of one process under the guest kernel (the default,
`os_config.mpi_runtime: pimid`): PIMID's MPI library carries their messages
through the process's memory, and PIMID's MPI model (its message pricing and
rank order) does not apply to them. With `os_config.mpi_runtime: mpich` the
ranks are processes of the guest's MPICH, started by its `mpiexec`, and their
messages go through shared memory in the guest, timed as its own execution.
With either runtime each rank may mark its region, and the run has one region,
from the first `roi_begin` to the `roi_end` that closes the last open one
(PIMID's MPI kernels mark it on every rank, after a barrier at each end). The
run log says which runtime once (`[system] message passing:`). PIMID's MPI
model applies to ranks continued on the PEs ([os_mode.md](os_mode.md), 4.5).

The out-of-order core's wrong-path instruction fetches (after a mispredicted
branch) go to the guest-physical address of their target under the running
CPU's page tables, as the block's own fetch does; a target with no
translation is not fetched (`[system] wrong-path instruction fetches:`).

`[guest] snapshot md5 ...` names the snapshot file a run resumed. The
reproducibility unit is that file: runs of it repeat on any host. Two
snapshots of one machine made on two hosts, or twice, are the same file,
except host-timed ones (`os_config.snapshot_deterministic: false`).

#### Host Memory Path (co-simulation)

The host main-memory idle latency is a physical composition (tRCD + tCAS)
plus a **calibrated host-path adder** so the effective idle latency matches
measured real sockets (DDR5 ~110 ns, HBM3 ~235 ns). Since 1.12.18 the
physical part is the replayed Ramulator2 controller's measured service latency
(`memory.dram_replay`, below); tRCD + tCAS remains the bootstrap. Host-role only -- never
applied to device (PE) memory. The adder is expressed either as an aggregate
or as a four-way decomposition; see
[cosim_calibration.md](cosim_calibration.md). `PIMID_DEBUG_HOSTMEM` prints the
composition.

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.hosts[].memory.dram_replay` | bool | `true` | 1.12.18: replay the host memory through Ramulator2 per epoch (as the device memory). Host accesses are priced at the replayed controller's measured service latency plus the host-path adder (the M/D/1 latency serves the first epoch only), and the host energy uses the controller's measured row behaviour, counted activates, counted refresh commands and bank-open time. A shared array (the device is the host's memory) uses the device's replay instance; a decoupled host memory gets its own. `false` = the M/D/1 host controller, for timing and energy inputs alike; the `[mem] host DRAM controller:` line says which ran. Off by construction for a non-DRAM host memory, trace-method MPI, and a shared array whose device memory is not replayed. |
| `system.hosts[].memory.address_map` | string | `auto` | Since 1.14.26. How a host's own replayed memory (a decoupled host memory; a host that shares the device's array uses the device's map) decodes a physical address into channel, rank, bank group, bank, row and column. `bitslice`: the linear slice order RoBaRaCoCh (channel bits lowest above the line, then column, rank, bank group, bank, row); with a channel count that is not a power of two the channel is the line index modulo the count (every channel used). `fold5`: `bitslice` with each rank, bank-group and bank bit XOR'd with every K-th row bit (K = their number) and each channel bit with every C-th row bit from the second row bit on (C = the channel bits), the form of the published client DDR4/DDR5 functions (Pessl et al., USENIX Security 2016; Jattke et al., USENIX Security 2024, Table 11). `intel4`: the Intel client DDR5 form (Wi et al., DRAMSec 2025, Table 2): BA0, BA1, BG1 and BG2 each XOR every fourth row bit, BG0 and the channel bits unhashed (DDR4: K = the bank-group and bank bits minus one). `amd_df4`: the memory-controller select of AMD's Data Fabric 4 hashed interleave (Zen 4 server, one socket) as the Linux kernel's AMD address translation library decodes it (drivers/ras/amd/atl), for 1, 2, 3, 4, 5, 6, 8, 10 or 12 controllers (DDR5: two sub-channels per controller; 16 controllers is a two-socket mode and is refused), then `fold5` inside the sub-channel; DDR4/DDR5 only. `auto`: the host preset's `memory_controller.address_map`. A host with its own replayed memory and no preset that gives a map must name one here: the run stops and says so (1.14.25 and earlier decoded such a memory with `bitslice`). The `[mem] hostDramReplay:` line names the mapper that ran. Rules and their check against the kernel decoder: `tests/hostmap/`. |
| `system.hosts[].memory.load_order` | string | `dependence` where it applies | Since 1.14.27. When a load reaches the replayed memory controller. `stamps`, the rule of earlier releases: at the time the core gave it, which counts the average latency for every earlier load. A load whose address comes from an earlier miss can then reach the controller before that miss has returned, for example while a refresh holds it, and both are measured with the same wait. `dependence`: such a load goes to the controller when that miss has returned and the work on the address is done, together with the prefetches and writebacks it causes; loads that do not depend on a miss in flight go as before. Pointer chasing becomes faster, the more so the more the latency varies; bandwidth streams change by no more than their scatter between runs. Dependences are followed through registers, not through memory, and the one that is ready last counts. Applies to an `ooo_core` host with a replayed memory (`memory.dram_replay`) of its own; other hosts use `stamps`, and `dependence` written out is refused (rc 2) there, as is any other word. |
| `system.hosts[].memory.idle_reference` | string | `service` where it applies | Since 1.14.27. What the default host-path adder leaves to the memory. The adder is a published idle load-to-use latency less the memory's part. `array`, the rule of earlier releases: less tRCD + tCAS. The replayed controller's measured latency also holds the line's data burst and the waits for a refresh, which the published latency holds too, so both count twice and an idle DDR5 host is about 14 ns slower than the published value. `service`: the adder gives up the data burst and the mean wait for a refresh, tRFC^2 / (2 tREFI), of the replayed part. Needs `memory.dram_replay` and the default adder: without a replay, or with `memory.latency_adder_ns` or `memory.host_path.*`, the default is `array`, and `service` written out is refused. |
| `system.hosts[].memory.row_policy` | string | `auto` | Since 1.14.26. The row policy of a decoupled host memory's own controller for host requests: `open`, `closed` (a host column access closes its row unless another queued request hits that row; `memory.row_policy.host_closed_mode` says how) or `timeout` (`memory.row_policy.host_idle_timeout_clocks`). `auto`: the technology's (DDR5 `closed`, DDR4/DDR3 `timeout`, every other technology `open`). |
| `system.hosts[].memory.latency_adder_ns` | double | `-1` | Aggregate host-path adder (ns). `-1` = auto per-tech default (DDR5 77, HBM3 203; see `memory.idle_reference`). |
| `system.hosts[].memory.host_path.fabric_ns` | double | `-1` | IO-die / mesh / interconnect traversal (core->MC). `-1` = per-tech default. |
| `system.hosts[].memory.host_path.coherence_ns` | double | `-1` | Snoop / directory / coherence-engine latency. `-1` = per-tech default. |
| `system.hosts[].memory.host_path.mc_pipeline_ns` | double | `-1` | Memory-controller command pipeline + queueing depth. `-1` = per-tech default. |
| `system.hosts[].memory.host_path.phy_ns` | double | `-1` | PHY / command-interface wire + serialization tail. `-1` = per-tech default. |

Validity: `latency_adder_ns` and any `host_path.*` are **mutually exclusive**
(competing totals) -- setting both is a config error. A partial `host_path`
merges over the per-tech default split (e.g. `coherence_ns: 0` = a
"no coherence machinery" what-if).

#### Host NoC (co-simulation)

Host-side fabric. A 1-core host has no fabric (core->caches->MC direct); a
multi-core host adds the fabric's latency on the host memory path (`ring`, the
default since 1.12.23: the stops crossed; `crossbar`: `hop_cycles`) (port contention priced by the host memory controller: the replayed Ramulator2 controller since 1.12.18, the M/D/1 queue with `memory.dram_replay: false`).

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.hosts[].noc.topology` | string | `"ring"` | 1.12.23: `ring` (default), `crossbar` or `bus`; any other word is refused (rc 1). The same topology runs the timing (zsim host fabric: L2 <-> L3 and LLC <-> memory-controller accesses) and the power (`power.models.host_noc`). `ring`: the published Nehalem-EX ring (Kottapalli and Baxter, Hot Chips 21, 2009): one stop per core (its L2 and the L3 slices it holds) and per host memory controller, two counter-rotating rings, 1 cycle per stop, the shorter direction; zero-load (per-segment contention is not modelled; the memory controller keeps its queue); a get pays request + response hops, a dirty writeback the data hops. `crossbar`: the pre-1.12.23 uniform hop of `hop_cycles` per access, now on the L2 <-> L3 path too. `bus`: one shared bus, 1 command beat + the line's data beats (line / 256 b) per access; an access waits for it, at most one transaction of each other core (round-robin arbitration). The L3 slice of a line is a hash of its address (a multiplicative hash). Before 1.12.23: | Host fabric topology. Only the crossbar is modelled: any other word is accepted with a WARNING (1.11.106; it used to be accepted in silence) and the fabric still runs as the analytic crossbar (one uniform hop plus the host memory controller's queue). The host NoC has no power model. |
| `system.hosts[].noc.model` | string | `"analytical"` | `analytical`. No host Garnet is instantiated: any other word (`detailed` included) is accepted with a warning and runs the analytical model of the chosen topology (1.12.23). |
| `system.hosts[].noc.hop_cycles` | int | `4` | Core->LLC/MC one-hop latency (core clock) of the `crossbar` topology. Applied only when `num_cores > 1`. |

#### Separate Host Memory (co-simulation)

Retired (1.12.10). A separate host main memory is a `system.memories[]`
entry (see [Memories](#memories)); the `system.hosts[].mem` block below is
dropped with a warning.

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.hosts[].mem` | map | retired | Retired (1.12.10): the host's own main memory is a `system.memories[]` entry (see [Memories](#memories)); a `mem` block is dropped with a warning. From 1.7.4 to 1.12.9 it named the host's separate memory (`technology`, `bandwidth_gbs`, `channels`; `capacity_gb` was refused). |

### Devices

A device is a memory with PEs (1.12.7: the list says what a node is). A
`devices[]` entry with no PEs is refused (rc 2), naming `system.memories[]` as
the place for a memory without PEs. The `type` key is retired: `type: compute`
is dropped with a warning, and a `type: memory` entry left here is read as a
memory, moved to `system.memories[]` with a warning naming its new place.

```yaml
system:
  devices:
    - name: hbm_pim
      attachment: internal     # internal or external; the default link class follows
      pe_type: alu_core
      num_pes: 64
      frequency_mhz: 1000
      tech_node_nm: 22
      memory:
        technology: HBM3
      pim:
        placement: { level: BANK }
        mc: { type: simple }
      noc:
        topology: MESH_2D      # inside a DRAM die: the in-die fabric (1.11.103)
        model: analytical
      workload:
        binary: ./pim_kernel
```

**One vocabulary (1.11.107).** A device node is a device-run configuration
plus its node keys (`name`, `type`, `attachment`, `is_default_mem`,
`workload`): it takes every `pim.*`, `memory.*`, `noc.*`, `cache.*`, `core.*`
and `technology.node_nm` key, read by the same code as at the top level, and a
key means there what it means at the top level. Until 1.11.106 a device
key written inside a node was ignored in silence; 1.11.106 refused it.

- **The flat node keys are aliases.** `pe_type` = `pim.pe.type` (or
  `pim.pe.core_type`), `num_pes` = `pim.pe.count`, `frequency_mhz` =
  `pim.pe.frequency_mhz` (and `noc.clock_mhz`, which at the top level also sets
  the device clock), `tech_node_nm` = `technology.node_nm`, and for each cache
  level `cache.<level>_kb` = `cache.<level>.size_kb`, `cache.<level>_ways` =
  `cache.<level>.ways`, `cache.<level>_banks` = `cache.<level>.banks`,
  `cache.<level>_latency_ns` = `cache.<level>.latency_ns` (the node's own
  latency override, as the flat key), with `cache.l2_kb` / `cache.l3_kb` and
  `cache.l2.enabled` / `cache.l3.enabled` also one quantity (a node's level is
  present when its size is above 0). **Giving both forms of one quantity in a
  node is refused** (rc 2), naming both; so are the device-key pairs of
  [Loader Rules](#loader-rules) (`pim.pe.core_type` / `pim.pe.type`,
  `pim.pe.placement` / `pim.placement`, ...) inside a node.
- **What a node does not give.** A per-node key (the set under "Per node"
  below) that the top level gives is the node's default: a top-level
  `pim.pe.issue_width`, `pim.pe.branch_predictor`, `pim.pe.type`,
  `pim.pe.count`, `pim.pe.frequency_mhz` / `noc.clock_mhz`,
  `memory.technology`, a `pim.pe.*` factor or flag, the `pg` flags or a cache
  size, `ways`, `banks` or `latency_ns` reaches every device node that does
  not set it, and a node's own value wins (1.12.2; through 1.12.1 such a key
  was read at the top level and reached no node). An inherited L2 or L3 size
  makes the level present when it is above 0, unless `cache.<level>.enabled`
  is given. A per-node key neither the node nor the top level gives takes the
  defaults in the table below (`alu_core`, 0 PEs, 1000 MHz, `DDR4`, 32/32/256
  KB caches and no L3, ...). The node keys the built device carries into the
  run -- `pim.placement`, `pim.mc.type` / `pes_per_mc`, `noc.topology`,
  `memory.ports_per_bank` -- take this table's defaults (`BANK`, `simple`, 1,
  `MESH_2D`, 1) when the node does not give them (since 1.12.8 the left margin
  holds no device key; through 1.12.7 a top-level value was the node's default,
  1.12.2, or refused when unequal, 1.12.5). A host node takes none of these:
  its keys are its own `system.hosts[]` keys.
- **Per node.** The model reads these per node, so each device node may differ:
  the clock, process node, PE type and count, memory technology, the PE's
  `pim.pe.*` datapath and power keys (factors, `operand_width`, `bit_serial`,
  `floating_point`, `fp_emulation_cycles`, `issue_width`, `branch_predictor`
  (1.12.1), `lanes`, `imem_bytes`, `arch_int_regs`, `arch_fp_regs`, `pg`),
  `pim.mc.pg`, `noc.pg` and the cache sizes, ways, banks and latencies. A node's
  `pim.pe.arch_int_regs` / `arch_fp_regs`, `lanes`, `imem_bytes` and
  `operand_width` price that node's cores in McPAT (1.11.107; McPAT used the
  run's values for every node).
- **The built device.** The system model builds one device configuration -- the
  first compute device with PEs -- and every other device key the node
  gives (`pim.placement.*`, `pim.mapping`, `pim.mc.*`, `noc.model`,
  `noc.topology`, `noc.levels`, `noc.bridges`, `memory.banks`,
  `memory.dram`, `memory.timing`, `memory.controller`, ...) takes effect
  through it, as in a device run.
- **Run-wide keys.** The device node's `memory.dram.ddr5_speed_grade` and
  `memory.dram.device_width` set every DRAM model of the run -- the device's,
  and the shared array when the device is the host's main memory; a memory
  declared beside the device is the host's own main memory with its own grade
  (`system.memories[].memory.dram.ddr5_speed_grade`, 1.12.10). `core.in_order.*`
  / `core.ooo.*` set every core of that type, hosts included.
- **Refused instead of merged.** A key outside the per-node set must resolve to
  the same value (the node's own, else the top level's, else unset) at every
  node it reaches -- every compute device with PEs; for the DRAM grade every
  DDR5 device, for the device width every DRAM device, plus a separate host
  memory of that family; for `core.<type>.*` every device and host running
  that core type. A difference is refused (rc 2) naming both nodes and the
  reason -- two devices with different DDR5 grades, or a device's
  `core.in_order.*` with an in-order host -- because the model would apply one
  value to both; write it once at the top level instead. With no compute
  device that has PEs, a key that takes effect through the built device would
  be ignored, and is refused.
- **Not node keys** (refused in a node, rc 2, with the reason): `cache.mode`,
  `cache.enabled`, `cache.dir` and `cache.cacti.*` (the run's characterization
  cache and CACTI search -- write them at the top level), `cache.l2.count` (a
  node is built with one L2 per PE), `cache.<level>.energy_nj` /
  `static_power_mw` (a node's caches are CACTI-priced) and `cache.pg` (a
  node's caches have no gating flag of their own). A memory
  (`system.memories[]`; `type: memory` through 1.12.6) has no PEs, fabric or caches: `pe_type`, `num_pes` and any
  `pim`, `noc`, `cache` or `core` key on it is dropped with a `[config]
  WARNING` naming the node and the keys, and the run continues (1.12.6,
  refused 1.11.107 to 1.12.5). A `pim` block on a host node (a
  placement level among its keys) is dropped the same way (1.12.6; the key
  schema refused it before).

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.devices[].name` | string | - | Device name (required). |
| `system.devices[].type` | string | retired | Retired (1.12.7): the list says what a node is. `type: compute` is dropped with a warning; a `type: memory` entry under `devices` is read as a memory and moved to `system.memories[]` with a warning naming its place; any other word is dropped as a retired key. Through 1.12.6 it chose between a compute device and a memory-only device. |
| `system.devices[].attachment` | string | `"external"` | `internal` or `external`; any other word is refused (1.11.106; it used to run as `external` and, since 1.11.103, take the PCIe class). Since 1.11.103 it also picks the default host-device link class (`interposer` for an internal on-package part, `dram_channel` for an internal DDR-family part, `pcie_gen5` for an external device); a named `system.network.links[].type` / `power.link.link_type` overrides it with a printed note. See [Link Types](#link-types-co-simulation). |
| `system.devices[].pe_type` | string | the top-level `pim.pe.type`, else `"alu_core"` | PE core type (compute devices only). Alias of `pim.pe.type` / `pim.pe.core_type` in the node. |
| `system.devices[].pim.pe.issue_width` | int | the top-level `pim.pe.issue_width`, else `2` | Per-device in-order issue width (as `pim.pe.issue_width`, 1-6; the node's own). |
| `system.devices[].pim.pe.branch_predictor` | string | the top-level `pim.pe.branch_predictor`, else the core record (`pag`) | Per-device in-order branch predictor, `pag` or `none` (1.12.1; as `pim.pe.branch_predictor`; the node's own). Refused (rc 2) when the node gives it and the node's PE type (`pe_type` / `pim.pe.type`) is not `in_order_core`. An inherited top-level value names the top-level key in the `[params] <node>: in_order branch predictor` line. |
| `system.devices[].num_pes` | int | the top-level `pim.pe.count`, else `0` | Number of PEs (compute devices only). Alias of `pim.pe.count` in the node. |
| `system.devices[].faults` | string | `pin` | The PE device's page faults in OS mode (`os: linux`); refused in SE mode (`os: none`), where a PE never faults, and on a device without PEs. In both modes a launch's PEs reach only the memory it declares (see [guest/README.md](../guest/README.md#the-pe-device)). `pin`: the driver pins the declared pages present at the launch, and a PE that touches a declared page that is not present ends the launch with a page fault (its address and instruction are reported). `replay`: such a PE stalls on the access, as on a GPU with replayable page faults; the device reports the fault (address, access type, PE) to the driver, the driver resolves it in the launching process's address space, and the PE runs the access again while the other PEs keep running. A fault that no mapping allows (an address without a mapping, or an access its protection forbids) ends the launch with the fault reported, as with `pin`. Any other word is refused (rc 2). |
| `system.devices[].fault_config` | map | absent | Settings of `faults: replay`; every key is optional. Given with `faults: pin`, refused (rc 2): they would change nothing. |
| `system.devices[].fault_config.migrate` | string | `none` | `none`: a page that a PE's fault brings in goes where the kernel puts it (the process's memory policy; node 0 by default). `on_fault`: the driver places it on the device's memory node (node 1), as GPU unified memory places a page the GPU faults on in GPU memory. Only anonymous memory without a memory policy of its own is placed; a mapping with its own policy keeps it. Pages present when a launch starts do not fault (the PEs translate through the process's own page table) and stay where they are. Any other word is refused (rc 2). |
| `system.devices[].fault_config.report_ns` | number | from the link | The device's fault report latency, in ns: from a PE's fault until its interrupt reaches the host; a guest CPU the interrupt wakes takes it no earlier. Absent: the host-device link's latency (the `system.bridge` model) for a 32-byte fault record plus a 4-byte interrupt message, the way a launch's command and acknowledgement are priced. 0 to 10000000. |
| `system.devices[].fault_config.replay_ns` | number | from the link | The device's replay latency, in ns: from the driver's replay command until the stalled PE runs the access again. Absent: the link's latency for an 8-byte command. 0 to 10000000. |
| `system.devices[].launch` | string | `driver` | How an OpenMP program's parallel regions reach the PE device in OS mode (`os: linux`); refused in SE mode (`os: none`), where the PE threads stay resident, and on a device without PEs. `driver`: each parallel region is a system call into the driver (`/dev/pimid0`): it declares and pins the memory the PEs may reach, writes the launch descriptor and rings the device's doorbell; the PEs start, and the last one's end raises an interrupt that wakes the waiting thread. `user_ring`: the driver gives each context, when it is created, a command ring in the process's memory and a doorbell page mapped into the process; a region writes its command into the ring and its doorbell with ordinary stores (no system call), the device reads the command and starts the PEs, and the program polls a completion flag the device writes into the ring (or sleeps until the device's interrupt, `launch_config.completion: interrupt`). `resident`: the first region launches every PE of the context once, through the driver; the PEs then wait on the device, polling a word in the process's memory, and each later region starts when the program writes its work descriptor there and ends when the last PE arrives at the region's closing barrier, which the waiting program polls. Every step is executed and timed as the program's and the driver's own code; the doorbell, the command's fetch and the completion cross the host-device link as in `driver`. Serial and MPI kernels continued on the PEs launch through the driver in every model. `user_ring` with `faults: replay` is refused (rc 2): the driver resolves a PE's fault only for a launch it made. See [os_mode.md](os_mode.md#46-launch-models). Any other word is refused (rc 2). |
| `system.devices[].launch_config` | map | absent | Settings of `launch: user_ring`; every key is optional. Given with another launch model, refused (rc 2): they would change nothing. |
| `system.devices[].launch_config.completion` | string | `poll` | How a `user_ring` program learns that its region has ended. `poll`: it polls the completion flag in the ring, keeping its CPU. `interrupt`: it sleeps in the driver until the device's completion interrupt (one system call per region, at its end). Any other word is refused (rc 2). |
| `system.devices[].pe_sync` | string | `local` | How the PE runtimes of OS mode wait: libpimid's OpenMP on the PEs and the OpenMP `target` PE runtime, at a barrier and for their next job (a parallel region, a team's region, a resident team's next launch) (since 1.13.2). `local`: every wait spins on a flag in the waiting PE's own memory. A barrier is a dissemination barrier (in round k each PE writes a flag of the PE 2^k ahead of it and waits on its own), and a job is handed down a binomial tree (the publishing PE writes its children's flags, and each passes it on). These are the algorithms SE mode's runtime model prices. `central`: every PE spins on one shared word (a sense-reversing barrier, a shared job epoch), as from 1.13.0 to 1.13.1; with many PEs their polls cross the device's network to that word and slow the PE that is still working. The flags are the bottom 512 bytes of each PE's stack block, in its own memory; the stack starts above them. Refused in SE mode (rc 2), where the runtime model prices the waits. |
| `system.devices[].frequency_mhz` | double | the top-level `pim.pe.frequency_mhz` / `noc.clock_mhz`, else `1000` | Device frequency. Alias of `pim.pe.frequency_mhz` (an integer there) and `noc.clock_mhz` in the node. |
| `system.devices[].tech_node_nm` | int | the device node (`22`) | Device technology node. Alias of `technology.node_nm` in the node. |
| `system.devices[].process` | map | absent (today's pricing) | PIMID 1.12.18 (per-die process; `power.models.per_die_process`). One block per die the device has; every component is priced at the die it physically sits on. Where a component sits follows the placement matrix: at a DRAM-periphery placement (SUBARRAY..CHIP, and CHANNEL on LPDDR/GDDR/HBM) the PEs, their caches and element controllers and the NoC levels marked on the DRAM die are on the DRAM die (priced at the DRAM die's node through the CACTI periphery transform); the off-die NoC levels (rank/channel/system tier) and the link controller on the logic die; at a logic placement (RANK and above, LOGIC_DIE) every logic component is on the logic die. The fabric's on-die links and TSVs take the DRAM die's node, its off-die links the logic die's. The memory array itself is the memory model's (`memory.technology`). One device is built, so two devices giving different blocks are refused. Absent: every number is today's. |
| `system.devices[].process.logic_die.node_nm` | int | the run's logic node, `power.tech_node_nm` (since 1.14.4 for the off-die routers of a DRAM-periphery placement too, as for its off-die links; before, those routers took the McPAT chip node, the DRAM die's) | Node of the logic / base die. 7 to 90 (tables at 7, 10, 14, 22, 32, 45, 65 and 90 nm under the default `simulation.device_tables: ptm`; a node between two tables is interpolated; under `itrs`, tables at 22-90 nm and a node below 22 nm on the 22 nm table at its own feature size); anything else is refused (rc 1). The UCIe link keeps its own `power.link.process_node_nm` (3 to 90). |
| `system.devices[].process.logic_die.device_type` | string | `power.device_corner` if written, else `hp` (1.12.18, whole logic die at one corner; lop and lstp tried and rejected) | CACTI logic device of the logic die: `hp`, `lstp` or `lop`; anything else is refused. |
| `system.devices[].process.dram_die.generation` | string | the device's `memory.technology` | The DRAM generation of the core dies (a DRAM technology: DDR3, DDR4, DDR5, LPDDR5, GDDR6, HBM2, HBM3): its CACTI DRAM table (32 nm for DDR3, 22 nm otherwise) is the DRAM die's node. Give this or `node_nm`, not both (refused). |
| `system.devices[].process.dram_die.node_nm` | int | the generation's CACTI table | Node of the DRAM core dies (7 to 90; refused otherwise; below 22 nm the DRAM-periphery factors read the 22 nm table, held). The DRAM-periphery factors are read from this node's table (a node between two tables: the two tables blended, as CACTI does); a node whose table does not populate the family's column is refused by the factor derivation (FATAL, rc 2). |
| `system.devices[].process.dram_die.family` | string | `comm-dram` | The CACTI DRAM periphery device the DRAM die is built from (the column the area and dynamic factors are read from): `comm-dram` or `lp-dram` (all-zero at 22 nm: refused there by the factor derivation; real data at 32 and 45 nm). The leakage column stays `power.periphery_device`. |
| `system.devices[].memory` | map | - | Device memory: every `memory.*` key (1.11.107; `technology`, `banks` and `ports_per_bank` only before). |
| `system.devices[].is_default_mem` | bool | derived | `true`: this PIM device is the host's main memory (host tech = device tech by construction). Since 1.12.10 the system decides: a `system.memories[]` entry present makes that memory the host's and the device not (`false`); a written `true` beside a memory is dropped with a warning; `false` without a memory is refused, naming `system.memories[]`. |
| `system.devices[].pim` | map | - | Device PIM block: every `pim.*` key (1.11.107), each meaning what its top-level `pim.*` key means; `mc.type` accepts `simple` only (1.11.106). |
| `system.devices[].noc` | map | - | Device NoC: every `noc.*` key (1.11.107). `model` is `analytical` or `detailed` (as the top-level `noc.model`; anything else is refused; absent = the top-level `noc.model`); `topology` is upper-cased and checked against the `noc.topology` list (1.11.106); `pg` gates the fabric. |
| `system.devices[].cache` | map | - | Device caches: the flat keys `l1d_kb`, `l1i_kb`, `l2_kb`, `l3_kb` and per level `<level>_latency_ns`, `<level>_ways`, `<level>_banks` (as the host's), or their device-key forms `cache.<level>.size_kb` / `.ways` / `.banks` / `.latency_ns` and `cache.l2.enabled` / `cache.l3.enabled` (1.11.107; one form per quantity). A level is present when its size is above 0; `cache.l3.enabled: true` needs `cache.l3.size_kb`. Since 1.11.107 a device node's L3 is priced by McPAT as well as built (it was built and left out of the node's McPAT description). |
| `system.devices[].workload` | map | - | Per-device workload: `binary`, `args`, `env`. A node without a `binary` inherits the top-level binary and args. |
| `system.devices[].workload.env` | map | `{}` | As `system.hosts[].workload.env`: joins the one simulated process's environment (1.11.106). |

The two fault latencies are the device's own steps. The driver's service between them (finding the mapping, bringing
the page in, placing it) is the guest kernel's code and is timed on the guest CPU that runs it; a stalled PE's time
runs on meanwhile. No published measurement separates the hardware steps of a GPU page fault: the published costs
cover the whole service, 20 us per fault (a modelled value; Zheng et al., HPCA 2016) to 45 us (measured on a GTX 1080
Ti; Ganguly et al., ISCA 2019), and reports on NVIDIA's driver find the interrupt, the replay and the fault-buffer
flush negligible within it (Allen and Ge, SC 2021; Allen, Cooper and Ge, ACM TACO 2024). The defaults therefore take
only the link crossings the two steps need.

### Address map (1.12.12)

The address configuration layer (1.12.12). A device or
a memory declares its window with `address: { base, size }`; a host or a
device declares what it may address with `allowed_address_ranges`, a list of
`{ base, size }` ranges. A byte count is written as an integer (bytes), a
`0x` hex integer, or a decimal with a binary suffix `K` / `M` / `G` / `T`
(`KiB` to `TiB` accepted): `4G`, `0x100000000` and `4294967296` are the same
window. The keys are optional and checked against the node map; a node
reaching beyond its own window is not supported.

```yaml
system:
  hosts:
    - name: host
      allowed_address_ranges:
        - { base: 0x0, size: 8G }          # both windows
  memories:
    - name: main_memory
      memory: { technology: DDR5 }
      address: { base: 0x0, size: 4G }
  devices:
    - name: device
      pe_type: alu_core
      num_pes: 8
      memory: { technology: DDR4 }
      address: { base: 0x100000000, size: 4G }
      allowed_address_ranges:
        - { base: 0x100000000, size: 4G }  # its own window (the default)
```

- **All or none.** Every device and memory declares an `address`, or none
  does; a partial declaration is refused naming the nodes without one.
  Without declarations the 1.12.10 layout stands: the memories without PEs
  take the first 4 GB windows, the devices follow.
- **Aligned, disjoint.** `base` and `size` are multiples of the 4 GB window
  granularity the node map decodes at (`0x100000000`); `size` is not 0; a
  window that leaves the 64-bit space, or two windows that overlap, are
  refused naming the nodes. The declared windows are the emitted node map's
  (`addrStart` / `addrEnd`), and the run prints the resulting address map.
- **Reach.** Absent, a host addresses every window of the run and a device its
  own. Given, a host's ranges must contain every node's window (a host that
  does not reach a node is not supported); a device's ranges must stay
  inside its own window and cover it (a device that reaches another node's
  memory, or free address space, is not supported). A host range that
  covers addresses no node owns is kept with a warning.
- **Refused by name.** `allowed_address_ranges` on a memory (a memory
  addresses nothing); `address` on a host (a host has no window of its own;
  the memory it owns is the `system.memories[]` entry); either key in a
  device run (one memory, no address map).

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.devices[].address` | `{ base, size }` | laid out | The device's window (1.12.12): base and size as byte counts, multiples of 4 GB. All devices and memories declare one, or none does. |
| `system.devices[].allowed_address_ranges` | list of `{ base, size }` | its own window | What the device may address (1.12.12): inside its own window and covering it; beyond it is not supported (refused). |
| `system.memories[].address` | `{ base, size }` | laid out | The memory's window (1.12.12), as `system.devices[].address`. |
| `system.hosts[].allowed_address_ranges` | list of `{ base, size }` | every window | What the host may address (1.12.12): must contain every node's window. |

### Memories

A memory is a memory without PEs (1.12.7; the `type: memory` device of
1.11.90 to 1.12.6, read by the same code). Since 1.12.10 a memory declared
beside the device is the host's own main memory (it is a memory in
the system): its `memory.technology` and `memory.dram.ddr5_speed_grade`
(`3200` / `4800` / `5600`) are honoured in the host memory's idle latency,
per-channel bandwidth and array energy, so the host's memory and the PIM device
may run at different speeds. The device is then not the host's memory
(`is_default_mem` derived `false`). One memory in this build (one host, one
device, one host memory): a second entry is refused by name; several memories
are the multi-memory model's, after 1.12. A key on the memory that the host
memory model does not read (`memory.banks`, ...) is dropped with a warning
naming it; `pim`, `pe_type`, `num_pes`, `noc`, `cache` and `core` on it are
dropped with a warning (1.12.6). The host's bandwidth and channel overrides
stay `system.hosts[].memory.bandwidth_mbs` / `channels`.

The node lists say what the run is and how the address space is laid out
(1.12.10): devices only is a device run; hosts and devices alone make the
device the host's main memory; hosts, a memory and a device lay the address
space memory first, then device (the node map's windows); hosts and a memory
alone describe a host-only system, which, like several hosts, devices or
memories, is not supported. A host alone (no memory either) is supported only
under `os: linux`, as a Linux machine with one memory node (Guest Operating
System below). Every device and memory may declare its window,
and a host or a device what it may address (1.12.12, Address map below); a
node reaching beyond its own window is not supported.

```yaml
system:
  memories:
    - name: far_dram
      attachment: external
      tech_node_nm: 22
      memory:
        technology: DDR5
        banks: 16
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.memories[].name` | string | - | Memory name (required). |
| `system.memories[].attachment` | string | `"external"` | `internal` or `external`, as `system.devices[].attachment`. |
| `system.memories[].address` | `{ base, size }` | laid out | The memory's window (1.12.12; see Address map). `allowed_address_ranges` on a memory is refused by name: a memory addresses nothing. |
| `system.memories[].memory.technology` | string | `"DDR4"` | The host memory's technology (one of the 11). |
| `system.memories[].memory.dram.ddr5_speed_grade` | int | the run's | The host memory's own DDR5 speed grade (1.12.10). Dropped with a warning on a non-DDR5 memory. |
| `system.memories[].frequency_mhz` | double | `1000` | The node clock (the memory's own, for its timing conversions). |
| `system.memories[].tech_node_nm` | int | `system.tech_node_nm` (`22`) | Process node. Alias of `technology.node_nm` in the node. |
| `system.memories[].memory` | map | - | Every `memory.*` key, as in a device node. |
| `system.memories[].workload` | map | - | Accepted as on a device node; a memory runs nothing. |

### Host-Device Bridge (co-simulation)

Two-layer host<->device link (`protocol` x `phy`). Carries only boundary
traffic (launch cmd/ack, Case-1 flush, Case-2 DMA). All fields optional;
unset fields default from the **device** memory technology. Supersedes the
flat `system.network.links[].type` charge whenever a co-simulation config is
emitted. Since 1.12.99, over a host-device link class other
than `dram_channel` the unset latency is the link's per-transaction latency +
the technology row's (disjoint: host-side and device-side), the bandwidth the
narrower of the link and the row's aggregate, the link's coherence extra and
header bytes are added, and a SerDes-class link (PCIe, CXL, NVLink, UALink)
charges the ASPM L1 exit (5 us) to a transfer that finds it idle longer than
its L1 entry timer (8 us). The keys below still override. See [cosim.md](cosim.md) for the per-tech default table and
[cosim_calibration.md](cosim_calibration.md) for the anchors.

```yaml
system:
  bridge:
    protocol: native        # native | ddr_t | cxl_mem | loadstore
    phy: interposer         # on_die | pcb | interposer | serdes
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.bridge.protocol` | string | auto (device tech) | Per-transaction overhead class: `native`, `ddr_t`, `cxl_mem`, `loadstore`. |
| `system.bridge.phy` | string | auto (device tech) | Physical attach: `on_die`, `pcb`, `interposer`, `serdes`. |
| `system.bridge.bandwidth_gbs` | double | auto | Per-channel bandwidth (GB/s). |
| `system.bridge.latency_ns` | double | auto | Wire + command-interface/MC pipeline latency (ns). |
| `system.bridge.channels` | int | auto | Bridge channel count (aggregate BW = per-channel x channels). |
| `system.bridge.protocol_overhead_ns` | double | auto | Per-transaction protocol handshake (ns). Defaults to the protocol's own overhead (ddr_t 30, cxl_mem 40, native/loadstore 0). |
| `system.bridge.uncached_ns` | double | auto | Pure serialized cross-bridge access (ns); charged to Case-2 / uncached-window ops. |

**Validity (illegal combos = config error):** `cxl_mem` requires `serdes`;
`loadstore` requires `on_die`; `native` is forbidden on `serdes`.

### Coherence (co-simulation)

Case-1 (unified address space) flush accounting, charged on the host core at
`roi_begin`. `mode: separate` = Case-2 cache bypass (no flush; the bridge
bulk-DMA path prices the crossing). Baselines never flush.

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.coherence.mode` | string | `"unified"` | `unified` (Case 1: flush inputs + invalidate outputs) or `separate` (Case 2: cache bypass, no flush). |
| `system.coherence.writeback_bw_gbs` | double | `-1` | Host cache writeback bandwidth (GB/s). `-1` = auto = host memory aggregate BW. |
| `system.coherence.flush_fixed_ns` | double | `200` | Fixed flush/wbinvd latency (ns), charged per rank (each core issues its own flush; 1.11.62). A stated constant -- see the stated-constant register. |

`system.coherence.footprint_bytes` is refused at config time (since 1.11.59;
key retired at 1.11.40): the flush footprint is measured from the host's dirty
cache lines. Since 1.11.62 each arriving rank walks the registry and charges
the delta dirtied since the previous walk:
`flush_cycles(rank) = flush_fixed_ns + ceil(delta / writeback_bytes_per_cycle)`.
`PIMID_DEBUG_COHERENCE` prints the resolved fixed charge at emit;
`PIMID_FLUSH_TRACE=1` prints each walk (rank, delta, cumulative).

### Data placement (co-simulation)

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.page_placement` | string | `first_touch` | Where a co-simulation's host-initialised data lives in the device memory. `first_touch`: a page the host initialised is placed by the first element that touches it inside the ROI; until then the host's own accesses see it interleaved over the device's units, page by page. `standalone`: every page a host thread touches before the ROI is claimed by the element that thread will run on (thread i on element i modulo the element count), as a device run's elements claim the pages they touch while initialising; the elements' in-ROI first touches are then the device run's. Compute-unit (`alu_core`) elements only (another element type is refused, rc 1); refused in a device run (no `system.hosts[]`), rc 1; no effect under `PIMID_COSIM_NO_OFFLOAD`. Any other word is refused. See [cosim.md](cosim.md), Parity. |

### Kernel Launch (co-simulation)

Offload launch cost tree, charged on the host core at the offload doorbell
(before device migration). `total = doorbell + dispatch + bridge(cmd) +
bridge(ack)`. DDR5 vs HBM3 differ only in the bridge component. Under
message-passing co-simulation each rank's device kernel starts when its launch
completes on its host core (docs/cosim.md, the launch section).

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.launch.doorbell_ns` | double | `300` | User-mode doorbell write + cmd-packet formation (no syscall). |
| `system.launch.dispatch_ns` | double | `5000` | Runtime/OS dispatch software cost (~5 us; low end of the 5-20 us GPU launch band). |
| `system.launch.cmd_bytes` | int | `64` | Command packet size (host->device, crosses the bridge). |
| `system.launch.ack_bytes` | int | `64` | Acknowledgement packet size (device->host, crosses the bridge). |

Completion is busy-wait only (no IRQ mode, no polling knob).
`PIMID_DEBUG_LAUNCH` prints the resolved charge.

### System Network

Connects hosts and devices:

```yaml
system:
  network:
    topology: crossbar
    model: simple
    link_width_bits: 512
    frequency_ghz: 1.0
    latency_cycles: 5
    links:
      - src: cpu0
        dst: hbm_pim
        type: interposer
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `system.network.topology` | string | `"CROSSBAR"` | System-level topology: `CROSSBAR`, `MESH_2D` (alias `MESH`), `TORUS_2D`, `RING`, `FAT_TREE` or `BUS`. Upper-cased at load since 1.11.106, so `crossbar` is accepted, and the printed `System Network:` line is upper-case. Any other word is refused (it used to price 0.0 hops in the analytical model and run MESH_2D on the detailed multi-device path). |
| `system.network.model` | string | `"simple"` | Network model: `simple` (includes M/D/1), `detailed`. `md1` and `analytical` accepted as aliases for `simple`. |
| `system.network.link_width_bits` | int | `512` | Link width in bits. |
| `system.network.frequency_ghz` | double | `1.0` | Network frequency in GHz. |
| `system.network.latency_cycles` | int | `5` | Base latency in cycles. |
| `system.network.router_pipe_stages` | int | `1` | Pipeline stages of the host network's routers (cycles per router; the per-hop router term). At least 1. The host network has no topology file, so there is no per-level or per-router setting. |
| `system.network.router_latency` | int | - | The old name of `system.network.router_pipe_stages`, read as it with a NOTE; giving both is refused. |
| `system.network.virtual_channels_per_vn` | int | `4` | VCs per virtual network: the detailed host network's routers, and the queueing term of the simple model (its service capacity is VCs x 2 vnets). Earlier releases defaulted to `1`; give `1` to reproduce them. |
| `system.network.input_buffer_depth` | int | `4` | Input buffer depth. On the detailed host network: unset, each link's buffer holds its credit round trip; given (`4` is the depth of earlier releases), every buffer takes it. |
| `system.network.output_buffer_depth` | int | `4` | Output buffer depth. |
| `system.network.links` | list | `[]` | Per-link overrides: `{src, dst, type, base_latency_ns, bandwidth_GBs}`. `src` and `dst` are required (an entry missing either is refused, since 1.11.71), and one of them must name a device node: an entry whose pair names no device is refused (1.11.106; it used to be dropped with a warning). `type` is a [link class](#link-types-co-simulation) (absent: the attachment's class) and its preset fills the timing fields not set. `lanes` (PCIe / CXL only: 1, 2, 4, 8 or 16; other classes have a fixed lane structure and refuse it) sets the width the preset bandwidth and the link energy follow (it was refused from 1.11.57 to (1.12.99), when no lane count scaled the link). **Superseded by [`system.bridge`](#host-device-bridge-co-simulation)** for the host<->device boundary charge in co-simulation; still parsed for backward compatibility. |

### Host Block (`host`, `scope: cosim`) -- retired in 1.12.8

The flat spelling put the device at the left margin, which holds no hardware since
1.12.8: a `host:` block or a device block at the margin is dropped with a warning, and
since 1.12.9 a `scope:` word (`cosim` included) is ignored with a warning; write
`system.hosts[]` / `system.devices[]`. The section is kept for the record of 1.12.2 to 1.12.7.

`scope: cosim` is a co-simulation with its two nodes given by the flat keys
(1.12.2). The `host:` block is `system.hosts[0]`, named `host`: it
is read by the code that reads a declared host node, with that node's defaults
(below; the caches' ways and banks are the cache record's), its refusals (the
key paths print as `host.<key>`) and its pricing. The top-level device keys
(`pim`, `memory`, `noc`, `cache`, `core`, `technology`) are the device node,
named `device`, built where a declared device node is built, so the system
steps after the load (the DRAM part records, the cache and core records, the
link class, the device's memory-hierarchy derivation) run on it as on a
declared node. A `system:` block may carry `frequency_mhz`, `network`,
`bridge`, `coherence` and `launch`, read as in a co-simulation; a `scope: cosim`
config that also declares `system.hosts[]` / `system.devices[]` is refused
(rc 2, since 1.11.90). The system network is `system.network` where given;
otherwise CROSSBAR with `power.link.model` as its model, plus the host-device
link from `power.link.*` when a `power.link` block is given and
`system.network.links` is not. The run prints one NOTE naming the two nodes.
Through 1.12.1 both nodes were synthesized after the system steps had run:
the host's cache ways stayed unresolved and every cached host was refused
("CACTI could not price the host L1D (32 KB -1-way ..."), the device's
memory hierarchy was not derived, and a given `system.network` topology and
model were replaced in silence.

Under `scope: device` and `scope: system` the block is not a node: a
`scope: system` config describes its hosts under `system.hosts[]`, and
`host.issue_width` / `host.branch_predictor` are refused there (rc 2); the
other keys fill the fields a run without a host node falls back to.

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `host.core_type` | string | `"ooo_core"` | Host core type, as `system.hosts[].core_type` (the same aliases; an unknown word is refused, rc 1). `simple_core` (and `Simple` / `simple`) was retired in 1.12.1 and is refused (rc 1) with a message naming the replacement. Outside `scope: cosim` the word must be spelled exactly (`ooo_core`, `in_order_core`, `alu_core` or `null_core`). |
| `host.num_cores` | int | `4` | Host core count (see also `workload.mpi_ranks`). |
| `host.frequency_mhz` | double | `3000.0` | Host clock (MHz). |
| `host.tech_node_nm` | int | inherits device | Host process node. It sets the same field as `power.host_tech_node_nm` and wins when both are given; absent both, the host inherits the device node. |
| `host.cache.l1d_kb` | int | record (`48`) | Host L1D size (KB); the fallback of a run without a host node is the cache record's host core. |
| `host.cache.l1i_kb` | int | record (`32`) | Host L1I size (KB). |
| `host.cache.l2_kb` | int | record (`2048`) | Host L2 size (KB). |
| `host.cache.l3_kb` | int | record (`1920` per core) | Host L3 size (KB); `0` = no L3. |
| `host.memory.technology` | string | `"DDR4"` | Host memory technology, canonicalised as `memory.technology` is (see [Memory Technologies](#memory-technologies)). |
| `host.issue_width` | int | `2` | An `in_order_core` host's issue width, 1-6, as `system.hosts[].issue_width` (1.12.2; read under `scope: cosim` only). |
| `host.branch_predictor` | string | the core record (`pag`) | An `in_order_core` host's branch predictor, `pag` or `none`, as `system.hosts[].branch_predictor` (1.12.2; read under `scope: cosim` only; 1.12.1 refused the key in every scope). |

---

## Enumerations

### Memory Technologies

| Value | Backend | Description |
|-------|---------|-------------|
| `DDR3` | Ramulator2 | DDR3 SDRAM |
| `DDR4` | Ramulator2 | DDR4 SDRAM |
| `DDR5` | Ramulator2 | DDR5 SDRAM |
| `LPDDR5` | Ramulator2 | Low-power DDR5 |
| `GDDR6` | Ramulator2 | Graphics DDR6 |
| `HBM2` | Ramulator2 | High Bandwidth Memory 2 |
| `HBM3` | Ramulator2 | High Bandwidth Memory 3 |
| `SRAM` | CACTI | Static RAM |
| `STT_MRAM` | NVSim | Spin-Transfer Torque MRAM (aliases: `STT-MRAM`, `STTMRAM`, `MRAM`) |
| `PCM` | NVSim | Phase-Change Memory (alias: `PCRAM`). `3DXPOINT` is refused: no 3D XPoint cell is modelled (it was priced as this 1T PCM cell until 1.12.113) |
| `RERAM` | NVSim | Resistive RAM (aliases: `RESISTIVE`, `MEMRISTOR`) |
| `FEFET` | NVSim | Ferroelectric FET, one transistor per cell (1.14.39) |
| `SOT_MRAM` | NVSim | Spin-orbit-torque MRAM, two transistors and one junction per cell (1.14.41; aliases: `SOT-MRAM`, `SOTMRAM`) |
| `FERAM` | NVSim | Ferroelectric RAM, one transistor and one ferroelectric capacitor per cell; a read ends with a write-back (1.14.43; alias: `FRAM`) |

### PE Types

| Value | ZSim Core | Description |
|-------|-----------|-------------|
| `compute_unit` | ALU | A datapath rather than a processor: register file, arithmetic units, result bus and a resident instruction store; no caches, no speculation. Sized by `lanes` / `operand_width` / `floating_point` / `imem_bytes`. Aliases: `alu_core` (names the entire existing sweep corpus, so it is permanent), `ComputeUnit`, `cu`, `compute_unit_pe`. Bare `alu` and `ALU` were retired and are now rejected. |
| `in_order_core` | InOrder | Decode-driven in-order pipeline: real RAW/port stalls, issue width `pim.pe.issue_width` (default 2), branch predictor `pim.pe.branch_predictor` (`pag` default, or `none`), mispredict bubbles, contention-aware two-phase bound/weave. With issue width 1 and `none` it is the scalar single-issue PE. Aliases: `InOrder`, `in-order`, `in_order`. |
| `ooo_core` | Out-of-order | Decode-driven out-of-order superscalar (4-wide, BTB+RAS branch prediction; the window is the core record's: a 128-entry ROB on a processing element, `ooo_host`'s 512-entry ROB on a host core). Aliases: `OOO`, `OoO`, `ooo`, `out-of-order`. |
| `null_core` | Null | No timing model: IPC = 1 instruction counting; drops all memory accesses. Aliases: `Null`, `null`. |

Any other value (including the removed `timing_core`) is rejected with an error.
`simple_core` and its aliases `Simple` / `simple` were retired in 1.12.1 and are
refused with a message naming the replacement: `in_order_core`
with `pim.pe.issue_width: 1` and `pim.pe.branch_predictor: none`.

### NoC Topologies

| Value | Default Routing | Description |
|-------|----------------|-------------|
| `MESH_2D` | XY | 2D mesh grid |
| `TORUS_2D` | DOR | 2D torus (wraparound mesh) |
| `RING` | SHORTEST | Bidirectional ring |
| `CROSSBAR` | DIRECT | Full crossbar (1-hop) |
| `FAT_TREE` | NCA | Fat-tree (hierarchical) |
| `BUS` | DIRECT | Shared bus |
| `H_TREE` | NCA | H-tree (DRAM-style hierarchy) |
| `CUSTOM` | TABLE | On a DRAM device the generated tree; on other devices your own network (requires `noc.topology_file` and the detailed network) |

`noc.topology` accepts every value above for every memory family, in any case,
with `MESH` as an alias of `MESH_2D`; any other word is refused at load
(1.11.106). `system.network.topology` accepts `CROSSBAR`, `MESH_2D` (`MESH`),
`TORUS_2D`, `RING`, `FAT_TREE` and `BUS`, also upper-cased at load. The host
fabric (`system.hosts[].noc`) is analytical: the ring, crossbar or bus of `system.hosts[].noc.topology` (1.12.19; the analytic crossbar before).

**Inside a DRAM device (1.11.103)** the datapath above the die is
the tree whatever the configuration says, and a named `MESH_2D`, `RING` or
`CROSSBAR` is the fabric inside each DIE: a grid of the die's organisations
at the placement tier (bank groups x banks [x subarrays]), one router with
its own endpoint per node, the die's exit to its chip router at node (0,0)
or at the crossbar's hub, links at the placement tier's ladder rung. The
chip, rank and channel tiers keep the tree and the channel-DQ wall is
unchanged. The analytical model prices all three; the detailed (Garnet)
model runs the `CROSSBAR` and refuses a `MESH_2D` or `RING` (its TABLE
routing with the tree's UP/DOWN classes cannot keep them deadlock-free). A
non-tree fabric named at the `CHIP` tier or above, and `TORUS_2D`, `FAT_TREE`
or `BUS`, are refused: the model does not define them there. Without a named
fabric a DRAM device runs the tree.

### Routing Algorithms

| Value | Description |
|-------|-------------|
| `XY` | Dimension-ordered XY routing (deadlock-free for mesh) |
| `DOR` | Dimension-ordered routing (generalized) |
| `SHORTEST` | Shortest-path routing |
| `DIRECT` | Direct routing (1-hop, for crossbar/bus) |
| `NCA` | Nearest Common Ancestor (for tree topologies) |
| `TABLE` | Table-based routing (tables computed from the links and their weights) |
| `CUSTOM` | User-defined routing |

### Placement Levels

| Value | Hierarchy Level | Description |
|-------|----------------|-------------|
| `SUBARRAY` | L0 | PE one tier below the bank on a DRAM technology (the subarray: each unit's rows lie in its own subarray of the bank, so units of one bank conflict on the bank's row buffer); accepted as the legacy spelling on SRAM/NVM |
| `SUBBANK` | L0 | PE one tier below the bank on SRAM (CACTI subbank: the mats that form one data word). Refused on other families |
| `MAT` | L0 | PE one tier below the bank on STT_MRAM/PCM/RERAM/FEFET/SOT_MRAM/FERAM (NVSim mat). Refused on other families |
| `BANK` | L1 | PE at bank level |
| `BANK_GROUP` | L2 | PE at bank group level |
| `CHIP` | L3 | PE at chip/die level |
| `RANK` | L4 | PE at rank level |
| `CHANNEL` | L5 | PE at channel level (aggregation tier; on-die for the channel-centric LPDDR/GDDR/HBM families) |
| `LOGIC_DIE` | L6 | PE on the logic/base die (HBM) |
| `HOST_MC` | L7 | PE shares host memory controller (no PE-MC needed); the top rung, priced as the host path (since 1.11.94). On a DRAM technology the shared controllers (one per channel) are replayed through Ramulator2 and charged in the bound phase at the measured service latency (since 1.12.147, see [memory.md](memory.md)); `pim.mc.epoch_replay` does not apply (there is no weave-timed alternative). An `alu_core` element at this tier has no memory interface and issues no DRAM request. |

The same family words apply to the two other places that name L0
(1.11.74): the L0 count under `memory` -- `subarrays_per_bank` (DRAM; legacy
spelling on SRAM/NVM, accepted with a NOTE), `subbanks_per_bank` (SRAM
only), `mats_per_bank` (NVM only) -- and the L0 entry under `noc.levels` --
`subarray`, `subbank`, `mat`. Give exactly one of each; a word that names a
tier the technology does not have is refused.

Values are case-folded since 1.11.106 (`bank` = `BANK`). A word that names no
tier is refused at config load (since 1.11.90; it used to run `BANK` in
silence).

### Network Models

| Value | Description |
|-------|-------------|
| `analytical` | Closed-form per-access timing: `t_eff = max((L + W_q)/M, P*D/c)` -- hop-count unloaded latency `L`, M/D/1 contention `W_q`, memory-level parallelism `M` (`noc.mlp`). |
| `detailed` | Cycle-accurate Garnet simulation. |

No other values are accepted (legacy names `simple`, `md1`, `calibrated`, `calqueue`, `curve`, `injector`, `parallel` were removed).

Under `detailed`, thread-MPI per-access latency is priced from **measured**
Garnet congestion via epoch-frozen deterministic feedback (1.9.0), and since
1.12.18 single-process runs (serial, OpenMP) use the same epoch-frozen feedback. Env `PIMID_MPI_ANALYTICAL_PRICING=1` forces the
analytical override on the MPI path (A/B only; not the default). See
[network.md](network.md) "Thread-MPI per-access pricing".

### Link Types (co-simulation)

The same eleven classes are accepted by `system.network.links[].type` and
`power.link.link_type`; any other word is refused. The timing columns are the
one preset a class fills the unset fields with, wherever it is named or
defaulted (`power.link`, `system.network.links[]`, the attachment's class).
Bandwidth is computed, one direction: lane rate x lanes x encoding x the data
link layer's share, / 8 (PCIe: 57.88 of 62.96 Gb/s, Neugebauer et al.,
SIGCOMM 2018); the PCIe / CXL rows are x16 and scale with `power.link.num_lanes`
or an entry's `lanes` (1, 2, 4, 8, 16).

| Value | Base latency | Bandwidth | Header | Coherence extra | Description |
|-------|--------------|-----------|--------|-----------------|-------------|
| `pcie_gen3` | 500 ns | 14.48 GB/s | 24 B | 0 ns | PCIe Gen 3 (8 GT/s per lane, 128b/130b, x16). Latency: a 64 B DMA read over Gen3 x8, minimum 493-520 ns, median 547 ns (Neugebauer et al., SIGCOMM 2018, Fig. 6); header: MWr 24 B = 2 framing + 6 DLL + 4 + 12 (ibid.) |
| `pcie_gen4` | 500 ns | 28.97 GB/s | 24 B | 0 ns | PCIe Gen 4 (16 GT/s per lane, x16); latency carried from Gen3 |
| `pcie_gen5` | 500 ns | 57.93 GB/s | 24 B | 0 ns | PCIe Gen 5 (32 GT/s per lane, x16); latency carried from Gen3 |
| `cxl_2_0` | 80 ns | 63.02 GB/s | 16 B | 50 ns | CXL 2.0 (PCIe Gen 5 electrical). Latency: CXL-attached memory adds 70-90 ns over local (Li et al., "Pond", ASPLOS 2023); header and coherence extra carried |
| `cxl_3_0` | 80 ns | 118 GB/s | 16 B | 30 ns | CXL 3.0 (PCIe 6.0 electrical: 64 GT/s PAM4, 256 B flits with 236 B of TLP); latency as CXL 2.0 |
| `nvlink_3_0` | 700 ns | 300 GB/s | 16 B | 0 ns | NVLink 3.0, an A100's 12 links x 25 GB/s per direction (NVIDIA Ampere in-depth blog, 2020); latency carried |
| `nvlink_4_0` | 500 ns | 450 GB/s | 16 B | 0 ns | NVLink 4.0, an H100's 18 links, 900 GB/s total (NVIDIA); latency carried |
| `nvlink_c2c` | 100 ns | 450 GB/s | 16 B | 50 ns | NVLink-C2C, 900 GB/s total (NVIDIA, Hot Chips 34); latency carried |
| `ualink_1_0` | 200 ns | 100 GB/s | 16 B | 40 ns | UALink 1.0 x4 at 200 GT/s per lane; latency carried |
| `interposer` | 5 ns | 128 GB/s | 0 B | 0 ns | One UCIe advanced-package module, 64 lanes x 16 GT/s (the rate the UCIe energy rows are measured at; UCIe 1.1: 256 GB/s per module at 32 GT/s). Latency: UCIe 1.1 KPI < 2 ns Tx + Rx one way; 4.2 ns measured end to end (ISSCC 2026 8.3) |
| `dram_channel` | tRCD + tCL | channels x channel width x data rate | 0 B | 0 ns | The device's own DRAM channel (1.11.103): a DIMM-resident DDR-family device. Timing from the part record; no separate link energy (the channel's I/O and termination are in the DRAM energy model) and no link controller (the host memory controller is priced as itself). |

**Load/store to the device's memory node (`os: linux`).** With a guest kernel and a declared host memory
(`system.memories[]`), the device's memory is the guest's second memory node, and a guest load or store of one of its
lines pays what the host's own memory costs plus what the link adds: its round trip and the protocol and port logic on
both sides (the device's DRAM access is its replayed controller's). The value of each class is in the link record
`params/link/load_store.yaml` (`added_ns`, with its source; `PIMID_PARAMS` names another directory);
`power.link.load_store_ns` replaces it for one run. Where a source gives a total load latency, the value is that total
minus the local-memory latency the same source measured; an uncached MMIO read over PCIe holds no DRAM access, so its
total is the value.

| Class | Added per load or store | Source |
|-------|-------------------------|--------|
| `pcie_gen3` | 766 ns | 64 B MMIO read, Xeon Gold 6248 to an Alveo U55C (Hou et al., "Understanding Routable PCIe Performance for Composable Infrastructures", NSDI 2024, Fig. 3a); a device's 64 B DMA read takes 493-520 ns at least (Neugebauer et al., SIGCOMM 2018, Fig. 6) |
| `pcie_gen4` | 1026 ns | 64 B MMIO read, Ice Lake to an E810 NIC over PCIe 4.0 x16, median (Schuh et al., "CC-NIC", ASPLOS 2024, Sec. 2) |
| `pcie_gen5` | 1026 ns | carried from Gen 4 (set by the protocol stack and the ports, not the lane rate) |
| `cxl_2_0` | 100 ns | a CXL memory device 214 ns against local DDR5 114 ns, the lowest of three devices measured (100, 122, 157 ns over local) (Liu et al., "Systematic CXL Memory Characterization and Performance Analysis at Scale", ASPLOS 2025, Table 1); 70 ns estimated from the ports (Li et al., "Pond", ASPLOS 2023, Sec. 2) |
| `cxl_3_0` | 100 ns | carried from CXL 2.0: "no added latency over CXL 2.0" (CXL Consortium, CXL 3.0 specification release, 2022) |
| `nvlink_3_0` | 679 ns | carried from NVLink 4 |
| `nvlink_4_0` | 679 ns | a Hopper GPU's load from a peer GPU's HBM, 1022.9 ns, against its own, 344.2 ns (Fusco et al., "Understanding Data Movement in Tightly Coupled Heterogeneous Systems: A Case Study with the Grace Hopper Superchip", 2024, Fig. 11) |
| `nvlink_c2c` | 608 ns | a Grace CPU's load from the Hopper HBM against one from its own memory: 798.8 vs 170.0 ns (Fusco et al., Fig. 11) and 807 vs 220 ns (Werner et al., "Towards Memory Disaggregation via NVLink C2C", HCDS 2025); the mean of the two differences |
| `ualink_1_0` | 1000 ns | the UALink 1.0 target for a request-to-response round trip, under 1 us (UALink Consortium, "Introducing UALink 200G 1.0 Specification", 2025, Fig. 2): an upper bound |
| `interposer` | 4 ns | UCIe die-to-die latency under 2 ns Tx + Rx each way (UCIe Consortium, "UCIe 1.0: Characteristics and Key Metrics", Hot Chips 2023) |
| `dram_channel` | 0 ns | the host's own DRAM channel: no link between |

**Default class (1.11.103).** When no class is
named, the class follows the attachment the device's placement implies: an
on-package part (an HBM stack, SRAM, the NVMs) with `attachment: internal`
takes `interposer`; a DDR-family part (DDR3/DDR4/DDR5/LPDDR5/GDDR6) with
`attachment: internal` takes `dram_channel`; an `external` device takes
`pcie_gen5`. A named class (`power.link.link_type` or a
`system.network.links[].type`) overrides the default and the run prints a
`[link]` note naming both. The defaulted class carries its timing preset for
the fields the configuration did not set, exactly as naming it does.

---

## Override Rules

1. **CLI overrides YAML**: `--workload` overrides `workload.binary`, `--mpi-ranks` overrides `workload.mpi_ranks`, `--os` overrides every `system.hosts[].os`, `--roi-start` overrides `simulation.roi_start`, `--pre-roi` overrides `simulation.pre_roi`, `--pre-roi-cpi` overrides `simulation.pre_roi_cpi`, etc.
2. **5-param memory override**: All 5 memory params must be provided to override external models. Partial = warning + external model used.
3. **3-param cache override**: All 3 cache params (`latency_ns`, `energy_nj`, `static_power_mw`) must be provided per level.
4. **Auto-derivation**: `-1` or unset values are auto-derived from the memory technology via external models.
5. **Backward compatibility**: `noc.gateways` is the deprecated name of `noc.bridges`, `power.pcie` the legacy name of `power.link`, and `scope:` / `--scope` are retired words, dropped with a warning (1.12.9; the nodes decide). Giving both names of one block or quantity is refused (see [Loader Rules](#loader-rules)). For `system.network.model` and `noc.bridges.*.model`, `analytical`/`md1` are accepted as aliases of `simple`, and `power.link.model` accepts `md1` for `simple`; the top-level `noc.model` accepts only `analytical` | `detailed`.

---

## Examples

### Minimal Device Config

```yaml
workload:
  binary: ./my_benchmark
system:
  devices:
    - name: device
      pim:
        pe: { type: alu_core, count: 4 }
        placement: { level: BANK }
        mc: { type: simple }
      memory:
        technology: SRAM
```

### DDR4 with Queuing-Aware NoC

```yaml
workload:
  binary: ./benchmark
  args: ["--size", "4096"]
system:
  devices:
    - name: device
      pim:
        pe:
          type: in_order_core
          count: 16
          frequency_mhz: 1500
          placement: { level: BANK }
        mc:
          type: simple
          bandwidth_mbs: 12800
      memory:
        technology: DDR4
      noc:
        model: analytical          # hop count + M/D/1 queuing + MLP
        vcs_per_vnet: 8            # no topology: a DRAM device's datapath is the tier tree
      cache:
        l1d: { size_kb: 64, ways: 8 }
        l2: { size_kb: 4096, count: 4 }
simulation:
  max_instructions: 50000000
power:
  enabled: true
  report_detail: verbose
```

### HBM3 PUM Design Point

```yaml
system:
  devices:
    - name: device
      pim:
        pe:
          type: alu_core
          count: 128
          frequency_mhz: 500
          compute_factor: 50.0       # tRAS-bound row activation
          access_factor: 0.0          # Free local SRAM access
          throughput_factor: 256.0    # 256-wide SIMD in subarray
          bit_serial: true            # Bit-serial datapath
          operand_width: 1            # 1-bit operands (cycles follow operand_width)
          energy_factor: 0.01         # Minimal switching energy
          placement: { level: SUBARRAY }
        mc: { type: simple }
      memory:
        technology: HBM3
      noc:
        topology: H_TREE
        model: analytical
```

### PuM command model design point (1.14.19)

The same element with the command-level PuM model and its sweep keys. `auto`
is the default; the block is shown to name every key.

```yaml
system:
  devices:
    - name: device
      pim:
        pe:
          type: alu_core
          count: 128
          frequency_mhz: 500
          compute_factor: 50.0
          access_factor: 0.0
          throughput_factor: 256.0
          bit_serial: true
          operand_width: 1
          energy_factor: 0.01
          placement: { level: SUBARRAY }
          pum:
            model: auto            # auto | command | factor
            lisa: false            # LISA copy path
            tfaw_mode: weighted    # weighted | per_primitive | per_wordline | exempt
            tfaw_k: 0.22
            require_alloc: true
        mc: { type: simple }
      memory:
        technology: HBM3
      noc:
        topology: H_TREE
        model: analytical
```

### Multi-Level Hierarchy Tuning

```yaml
system:
  devices:
    - name: device
      pim:
        pe: { type: alu_core, count: 32, placement: { level: BANK } }
        mc: { type: simple }
      memory:
        technology: DDR4
      noc:
        topology: MESH_2D
        model: analytical
        levels:
          bank:
            model: simple
            link_width_bits: 128
            frequency_ghz: 2.4
          bank_group:
            model: detailed         # Garnet for bank-group level
            virtual_channels_per_vn: 8
          chip:
            model: simple
        bridges:
          bank_bankgroup:
            model: simple
            lower_width_bits: 128
            upper_width_bits: 64
            latency_ns: 0.5
          bankgroup_chip:
            model: detailed
```

### Co-simulation with Host + Device

This build prices one memory per role, so it refuses a second device node
(see [cosim.md](cosim.md), Limitations). The second device of the layout is
kept below, commented, as the shape to restore when per-node memory counters
exist.

```yaml
workload:
  binary: ./host_app
system:
  hosts:
    - name: cpu0
      core_type: ooo_core
      num_cores: 8
      frequency_mhz: 3500
      tech_node_nm: 22         # valid: 7-90 (tables 7/10/14/22/32/45/65/90, others interpolated)
      memory: { technology: DDR5 }
      cache:
        l1d_kb: 48
        l2_kb: 1280
        l3_kb: 32768
  devices:
    - name: hbm_pim
      attachment: internal     # on-package: the default link class is interposer
      pe_type: alu_core
      num_pes: 64
      frequency_mhz: 1200
      memory: { technology: HBM3 }
      pim:
        placement: { level: BANK }
        mc: { type: simple }
      workload:
        binary: ./pim_kernel
    # - name: sram_accel       # a second device is refused in this build
    #   attachment: internal
    #   pe_type: alu_core
    #   num_pes: 16
    #   memory: { technology: SRAM }
    #   pim:
    #     placement: { level: BANK }
    #     mc: { type: simple }
    #   workload:
    #     binary: ./sram_kernel
  network:
    topology: CROSSBAR
    model: simple
    links:
      - src: cpu0
        dst: hbm_pim
        type: interposer
```

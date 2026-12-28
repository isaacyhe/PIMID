# Example configs

`examples/` holds runnable YAML configs covering every PIMID feature
dimension; they are also shipped in the Docker image as a smoke set.

## Coverage

| Group | Files | Values |
|---|---|---|
| Memories with slow writes (5) | `nvm_*.yaml` | Uses where data is read far more than written, on ReRAM: `nvm_lookup` (index or database lookup), `nvm_sparse` (sparse matrix-vector), `nvm_inference` (fixed weights), `nvm_scan` (sums over a table), `nvm_filter` (stencil with one write check instead of 13) |
| Memory tech (14) | `tech_*.yaml` | DDR3, DDR4, DDR5, LPDDR5, GDDR6, HBM2, HBM3, SRAM, STT_MRAM, PCM, ReRAM, FeFET, SOT_MRAM, FeRAM |
| Core / PE type (4, plus the scalar in-order PE) | `core_*.yaml` | ooo_core (out-of-order), in_order_core, in_order_scalar (in_order_core with issue_width 1 and branch_predictor none; replaced simple_core in 1.12.1), alu_core, null_core |
| NoC topology (6) | `topo_*.yaml` | MESH_2D, CROSSBAR, RING, TORUS_2D, FAT_TREE, BUS |
| Network model (2) | `netmodel_*.yaml` | detailed (cycle-accurate Garnet; the default), analytical (hop-count + M/D/1 + MLP closed form, `noc.mlp` knob) |
| Hierarchical DRAM placement (5) | `placement_*.yaml` | SUBARRAY, BANK, BANK_GROUP, CHIP, RANK |
| HBM logic-die placement (2) | `logicdie_*.yaml` | HBM2, HBM3 |
| PE address translation (3, 1.14.21) | `translation_*.yaml` | `translation_on`: the preset's TLB and walk caches, tables spread over every unit; `translation_highend_local`: a second-level TLB and each PE's tables in its own unit; `translation_replay`: replayable faults with a stated service time ([translation.md](translation.md)) |

MPI (`--workload-type mpi --mpi-ranks N`), trace generation
(`--method trace-gen`) and power on/off (`--power` / `--no-power`) are
selected on the command line. A co-simulation is a configuration with
`system.hosts[]` -- the `cosim/` configs below.

Subdirectories: `cosim/` (host-device and multi-device reference configs),
`figures/` (the scripts that run the figure experiments) and `integration/` (external-model adapter example -- see
[external_models.md](external_models.md)). Per-benchmark run configs live
with each suite under `benchmarks/` (see [benchmarks.md](benchmarks.md)).

### Co-simulation configs (`cosim/`)

| File | Covers |
|---|---|
| `host_device_basic.yaml` | Minimal host + PIM device, `attachment: internal` (the device is host main memory). |
| `multi_device.yaml` | Host + PCIe-attached PIM device; the second device is kept commented as the multi-device reference layout. This build prices one memory per role (1.11.45), so a second device node is refused at config load -- see the file header. |
| `host_memory_device_addressed.yaml` | Host + its own DDR5 main memory + a DDR4 PIM device with the address map declared (1.12.12): the two windows (`address: { base, size }`) and the two allowed-range lists, written out as the default layout. |
| `baseline_host_1core.yaml` | Host-only NO_OFFLOAD baseline: 1 OoO core @2GHz, no fabric (1-core crossbar is degenerate). |
| `baseline_host_4core.yaml` | Host-only NO_OFFLOAD baseline: 4 OoO cores, analytic crossbar fabric (`hop_cycles: 4`). |
| `baseline_host_16core.yaml` | Host-only NO_OFFLOAD baseline: 16 OoO cores, analytic crossbar fabric. |

The three `baseline_host_*core.yaml` are the conventional-multicore reference
for the paper's co-simulation experiment. Each is a co-simulation config run under
`PIMID_COSIM_NO_OFFLOAD=1`: the ROI/WORK markers become stat-only (no device
migration, no boundary charge), so the unmodified OMP/MPI kernel runs on the
host cores end to end against the host memory tech. The device block is
required by the parser but is inert under the knob. The experiment sets
`memory.technology` per cell (host tech = device tech of the paired co-simulation
cell -- no host-tech confound); `DDR5` in the files is a placeholder default.

```bash
PIMID_COSIM_NO_OFFLOAD=1 ./build/pimid --method exec \
    --config examples/cosim/baseline_host_4core.yaml \
    --workload benchmarks/pim_kernels/gemv/gemv_omp \
    --workload-type openmp --size 512
```

See [cosim.md](cosim.md) and [benchmarks.md](benchmarks.md) for the full
experiment shape.

### A host alone under Linux (`host_only_linux.yaml`)

`host_only_linux.yaml` is a host with 4 OoO cores and its own DDR5 main memory, and no device, under a Linux guest
(`os: linux`). The guest has one memory node, the host's memory, and every access goes to the host's own replayed
memory controller. A host alone runs only under `os: linux` (with `os: none` a host needs a device); it is the
host-only Linux baseline and the machine the kernel event-cost calibration runs on (`guest/calib/run_sim.py`).

```bash
./build/pimid --method exec --config examples/host_only_linux.yaml \
    --workload guest/out/bin/stream_triad_omp --size 16384 --workload-type openmp
```

### A table of external component numbers (`tables/`)

`tables/power_component_table.yaml` is an example table for `power.component_table`
(numbers from a synthesis or place-and-route run for the PE's logic and SRAM, a
level's routers, links and bus arbiters, and the host-device link controller; the
format is in [power.md](power.md), "External per-component numbers"). It is a
table, not a run configuration, so it sits in its own folder; name it in a run
configuration:

```yaml
power:
  component_table: examples/tables/power_component_table.yaml
```

## Run one

```bash
./build/pimid --method exec --config examples/tech_DDR4.yaml
```

## NVSim characterization is slow

The six NVSim-backed technologies (STT_MRAM, PCM, ReRAM, FeFET, SOT_MRAM, FeRAM) characterize their
array with NVSim the first time a part is run -- about 5 minutes or more. Later
runs reuse the cached result (see [cache_warehouse.md](cache_warehouse.md)), so
allow a long timeout for a first run.

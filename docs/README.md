# PIMID Documentation

| Document | Covers |
|---|---|
| [modes.md](modes.md) | SE mode (`os: none`) and OS mode (`os: linux`): what runs, what is timed, their limits |
| [mode_comparison.md](mode_comparison.md) | The same kernel in SE mode and OS mode: what differs between the two runs and where it shows |
| [architecture.md](architecture.md) | Simulation engine: QEMU + ZSim plugin, methods (exec / trace / trace-gen / synthetic), device runs and co-simulations, reproducibility, two-Garnet hierarchy |
| [memory.md](memory.md) | 11 memory technologies, backend models (Ramulator2 / CACTI / NVSim), PE placement levels, characterization cache |
| [network.md](network.md) | The two NoC models (analytical closed form + detailed Garnet), 8 topologies, DRAM-as-Garnet-tree, synthetic traffic |
| [cores.md](cores.md) | The four PE core models (and the scalar single-issue in-order PE), MLP intensity, ALU scaling factors |
| [translation.md](translation.md) | PE-side address translation in SE mode: the data TLB, the page walk through the PE's memory interface, where the tables are, faults, the counters, power, and the limits |
| [cosim.md](cosim.md) | Host-device co-simulation: system model, the six boundary decisions (launch / coherence / host NoC / bridge / memory topology / host pricing), NO_OFFLOAD baseline, task-region window, MPI semantics |
| [os_mode.md](os_mode.md) | OS mode (`os: linux`): building the guest and the OS-mode QEMU, configurations (a host alone, two memory nodes, the PEs, calibration profiles), running programs, offloading to the PEs with libpimid, repeatable runs and snapshots, limits, choosing a mode |
| [cosim_calibration.md](cosim_calibration.md) | Co-simulation calibration: three-tier evidence, measured anchors + sources, source->sim provenance, the total-measured/split-inferred host-path note |
| [benchmarks.md](benchmarks.md) | 49-benchmark suite, data-model variants, NPB details, building and running |
| [examples.md](examples.md) | The example YAML config set and what each group covers |
| [power.md](power.md) | McPAT power/area integration |
| [build.md](build.md) | Building from source, custom QEMU, no-root/HPC notes, Docker, reproducibility |
| [openmp_target.md](openmp_target.md) | OpenMP `target` offload in OS mode: the PE-device plugin, teams and threads on PEs, data mapping, the toolchain, building and running a program |
| [yaml_reference.md](yaml_reference.md) | Complete configuration key reference |
| [dram_specs.md](dram_specs.md) | Per-technology JEDEC organization mapping |
| [memory_spec_structs.md](memory_spec_structs.md) | C++ architecture-spec structs (internal port bitwidths, scaling studies) |
| [cache_warehouse.md](cache_warehouse.md) | Characterization cache warehouse internals |
| [external.md](external.md) | Vendored external simulators (QEMU, ZSim, Ramulator2, CACTI, NVSim, McPAT, Garnet) |
| [external_models.md](external_models.md) | Integrating your own network/memory model via the adapter interface |
| [sources.md](sources.md) | Every external number's source: papers, JEDEC standards, datasheets |
| [derivations/hbm_gddr6_idd.md](derivations/hbm_gddr6_idd.md) | How the HBM3, HBM2 and GDDR6 IDD rows are computed, with bands |
| [changelog.md](changelog.md) | Release and defect ledger, newest first | 

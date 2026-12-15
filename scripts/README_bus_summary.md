# bus_summary.py

Writes one machine-readable `summary.json` beside the `out.log` of each bus-microbenchmark cell, and an optional
manifest. Python 3, standard library only.

```
python3 scripts/bus_summary.py CELL_DIR [CELL_DIR ...]      # one summary.json per folder
python3 scripts/bus_summary.py --all DIR                    # every folder directly under DIR that holds an out.log
python3 scripts/bus_summary.py --all DIR --manifest M.csv   # write or update the manifest (rows keyed by cell)
python3 scripts/bus_summary.py CELL_DIR --check             # print CHK-OK / CHK-XX / CHK-INFO per bus level
python3 scripts/bus_summary.py CELL_DIR --no-write          # print the JSON (one cell), write nothing
        --window-us 20        window length (default 20)
        --window-clock done|ctrl   trace time column the windows are binned on (default t_done_ns)
```

Exit status: 0 all good, 1 at least one CHK-XX, 2 a cell could not be read.
Output is deterministic: sorted keys, floats rounded to 6 decimals, no time stamps, no absolute paths.

## The microbenchmark

The cells run `benchmarks/pim_kernels/bus_mb/bus_mb` (x86-64 guest; `make -C benchmarks/pim_kernels busmb` rebuilds it).
One streaming thread per processing element drives the target units of the pattern; its source comment gives every
option and the rule that rebuilds each stream's address and command trace from the `BUSMB_PARAMS` and `BUSMB_LAYOUT`
lines it prints.

- `--active N` streams, each with `--ops N` operations, `--think K` register-only operations between two of them.
- `--inflight N` (1.14.24; a power of two up to `--lines`, default 1): the lines one operation moves. With 1 an
  operation is one blocking load or store (an ALU element keeps one request outstanding), the benchmark of 1.14.21.
  With N > 1 an operation moves N consecutive lines of the target's data page through the element's scratchpad DMA
  engine, which issues them one per memory-interface issue gap: a stream keeps up to N lines in flight and waits for
  the last. The run then prints `BUSMB_INFLIGHT lines_per_op=N lines_total=...`. It needs the engine
  (`pim.pe.spm_bytes` > 0 with room for N lines, `pim.pe.spm_staging: dma`, both defaults) and stops with
  `BUSMB_ERROR` without it. A block is N lines of one bank and row, so the pattern changes with N as well as the
  concurrency: keep the lines per stream (`ops x N`) fixed when comparing N.

## Inputs (per cell folder)

| file | use |
|---|---|
| `out.log` | `[bus] level` / `[bus] width level` lines, the per-level `Level N (name) BUS/ROUTER` statistics lines, the last `[roi] run time` line, version, part record line, PE count and placement, `BUSMB_PARAMS`, dramReplay notes |
| `part.json` (optional) | standard, part name, organization, timings (tRFC, tREFI), rank-coordinate meaning |
| `trace.csv.gz` (optional) | per-level windows, latency, and transfers where the log has none |
| config YAML (optional) | pattern token, mix, PE-to-unit map. Taken from the folder, or from the path the log names when that file exists |

Without `part.json`, `trace.csv.gz` or the YAML the script still runs; every value it then cannot give is `null`, with
the reason in `notes`.

## Schema (schema_version 1)

Top level: `schema_version`, `cell`, `release` (version in the log), `commit` (hash from the trace header, else null),
`standard`, `part`, `organization_preset`, `timing_preset`, `backend` (`detailed|analytical`), `noc_kind` (`bus` when any
level is a bus, else `router`), `flit_bits` (the NoC flit size in the log), `link_width_bits` (a run-wide setting; null
when the run has none: use `levels[].link_width_bits`), `pattern`, `pattern_raw`, `mix`, `pe_count`, `placement`,
`run_time_cycles` (the last `[roi] run time` line; for "A -> B cycles" it is B), `run_time_ns`, `driven_level`,
`driven_ratio`, `l0_network_ns`, `l0_network_source`, `levels`, `notes`.

`l0_network_ns` (1.14.24): the unloaded network round trip of the ROI's accesses, mean over them, from the log's
`[noc] unloaded network round trip` line: detailed backend, each access's request and response at the lowest latency
a message of its path group measured in the run (the pairs of one message class with the same zero-load formula value
and the same number of DRAM buses on the path; an idle pair's floor); analytical backend, the tier walk's two legs. Both include the element's local link both
ways. `l0_network_source` names the backend. Null (with a note) when the log has no such line. Subtracting it from a
row's charged latency does not give the row's DRAM time: the charged latency is not paired with the row's own
completion (`t_done_ns`).

`levels[]`, innermost first (levels with a statistics line or a bus rule line):

| field | meaning |
|---|---|
| `name`, `kind` | `bank`, `bank_group`, `chip`, `rank`, `channel`, `system`; `bus` or `router` |
| `wire` | the physical wire a bus level models; from the part record when it names one, else the script's table (and `notes` says "wire from script table"); null for routers |
| `link_width_bits`, `burst_bytes` | `[bus] width level` bits; burst bytes = bits / 8 (one column access on that wire) |
| `lanes`, `spacing_ck`, `rank_switch_spacing_ck`, `tck_ps` | the level's burst rules as printed (RD->RD, RD->WR, WR->RD, WR->WR in clocks) |
| `bound_Bps` | burst bytes / (RD->RD spacing x tCK); the spacing is never less than nBL. Per wire (one lane). A write-only cell can use `spacing_ck["WR->WR"]` to recompute |
| `bound_rank_switch_Bps` | same with the RD->RD spacing across a rank switch (levels that have one) |
| `bound_mix_Bps`, `bound_mix_basis` | the bound of the cell's own mix (reads: RD->RD; writes: WR->WR; read-write: (RD->RD + WR->WR) / 2 per burst), and the spacing used; `--check` and `driven_ratio` use it when set |
| `bound_refresh_Bps` | `bound_Bps` x (1 - tRFC / tREFI) with the **all-bank** tRFC (`nRFC`, or `nRFC1` for DDR5) over `nREFI`, from `part.json`; `notes` names the key |
| `bytes`, `transfers` | transfers = data messages (reads + writes) that crossed a node of the level, all buses of the level, as the log prints them; bytes = transfers x `burst_bytes` (the model books one burst slot per data message) |
| `sustained_Bps` | `bytes` / ROI time (all buses of the level together) |
| `sustained_busiest_unit_Bps` | the busiest single wire's rate over the ROI (trace; comparable to `bound_Bps`) |
| `busiest_window_Bps`, `window_us` | busiest single wire in any fixed `window_us` bin. From a field in the log when one is printed (none today), else from the trace (see below) |
| `lat_mean_ns`, `lat_p95_ns` | trace: `t_done_ns - t_ctrl_ns` over the rows that cross the level (nearest-rank 95th percentile) |
| `util_busiest`, `util_mean`, `active_buses`, `wait_mean_ns`, `wait_max_ns` | straight from the log's statistics line (busy fraction of the ROI of the busiest bus and of the active ones, bus waiting per burst) |
| `host`, `pe` | counters split by traffic class; only when the log shows host traffic on the levels (a `host_on_levels` setting or per-class fields), else null |
| `source` | where `rules`, `transfers`, `window`, `latency` came from (`log`, `trace`, null) |

`driven_level` is the level the microbenchmark is designed to saturate. It is derived from the run's own target
geometry: the target units `ustart + ustep * k` (k < nt) of the `BUSMB_PARAMS` line, decoded through the part's
organization (channel, rank coordinate, bank group, bank; bank fastest) and confirmed to be hit in the trace (else the
`nt` most-hit banks, if they hold at least 80% of the ROI rows). All targets in one bank group -> `bank_group`; same
chip, different bank groups -> `chip`; different physical ranks of one channel -> `channel`; on a stacked part (HBM)
the chip level is the channel and its pseudo-channel DQs are its lanes. When no trace is available it comes from the
pattern's design. If the two disagree, or the level is not a bus in this run (for example the HBM3 channel is a
router), it is null. It never falls back to the highest ratio. `driven_ratio` = that level's `busiest_window_Bps` /
`bound_Bps`; both are per wire (per lane), and for `rank2` the bound is the same-rank one (see
`bound_rank_switch_Bps`).

## Pattern vocabulary

`pattern` is one of `sameBG_rd, diffBG_rd, sameBG_wr, sameBG_rw, rank2_rd, random_rd, other`; `pattern_raw` keeps the
name it was read from. Order of sources: the config's header token, then the cell name (any name ending in the token,
optionally followed by a load point `_t<think>` and the lines each operation moves `_i<N>`, the benchmark's `--inflight`;
for example `dq4_ddr4_det_samebg`, `ex_hbm2_det_samebg_rw`, `dbg_mx_ddr5_det_rank2`), then the target geometry with the
`--mix` letters. A disagreement with the geometry is noted.

| token / cell name | `--mix` | pattern |
|---|---|---|
| `samebg` (`dq4_ddr4_det_samebg`) | R | `sameBG_rd` |
| `samebg_w` (`ex_*_samebg_w`) | W | `sameBG_wr` |
| `samebg_rw` (`*_samebg_rw`) | RW | `sameBG_rw` |
| `diffbg` (`*_diffbg`) | R | `diffBG_rd` |
| `rank2` (`*_rank2`) | R | `rank2_rd` |
| `random` | R | `random_rd` |
| anything else (`diffbg_w`, `rank2_rw`, `dt_*` without a config, other benchmarks) | - | `other` |

## How the numbers are made

* **Rules and widths** come from the `[bus] level` and `[bus] width level` lines, read by label (`RD->RD 6`), so extra
  fields and the older line format are tolerated. The `x N bit` in a level line is not used. A level with no width line
  has no burst bytes, hence no bound and no bytes.
* **Windows from the trace.** Rows with `roi == 1` are binned on `t_done_ns` into fixed `window_us` bins from t = 0,
  per node of the level (bank group = ch,rank,bg; chip = ch,rank; channel = ch), and the busiest bin gives
  rows x `burst_bytes` / window. Which rows cross a level:
  1. the log counts no data message at the level -> 0;
  2. a config PE-to-unit map is available and, with the part's organization, places the sources so that the per-level
     crossings reproduce the log's counts within 2% -> rows that cross the level (a message crosses 2 nodes of a level
     when its two ends are in different nodes, 1 when the level is where they meet);
  3. bank group, otherwise: every row crosses the bank group of its target, when the log's count is at least the row
     count (the chip bus is not treated this way: a source in the target's own bank group never reaches it);
  4. otherwise null, with the reason in `notes`.

  The path model needs the config's PE-to-unit map, which the log does not print. A cell therefore gets its chip and
  channel windows only when the config is reachable (in the folder, or at the path the log names); the same cell can
  give a different summary where it is not. On a stacked part the chip node of the path is the channel, the rank node
  is the whole stack, and windows are counted per pseudo-channel lane.
* A log field named like `busiest window <number> GB/s` on a `[bus]` or `Level N` line, if one appears, is used before
  the trace.
* **Check.** `--check` prints one line per bus level: `CHK-OK` when `busiest_window_Bps <= bound x 1.01`, where the
  bound is `bound_mix_Bps` (else `bound_Bps`); `CHK-XX` when a window from the log exceeds it; `CHK-INFO` when a window
  from the trace exceeds it (see Limits: a trace window is not a measurement of the wire, so it does not fail the
  check); `CHK-NA` when either value is null. Exit status 1 counts only `CHK-XX`.

## Limits

* The trace times are controller-side times of the DRAM replay. The replay removes the bus timing constraints above the
  bank tier, so a trace window is not a measurement of the bus, and can exceed the bound (CHK-INFO). `notes` says so
  when it does. A window printed by the simulator for the bus itself (device time) would replace it.
* The trace has no source-side wire times, so windows count the target side.
* `bound_Bps` uses RD->RD for every cell. `bound_mix_Bps` is the bound of the cell's own mix: RD->RD for reads,
  WR->WR for writes, and (RD->RD + WR->WR) / 2 per burst for a read-write mix (reads and writes each batched; every
  turnaround only lowers the rate, so it is an upper bound). `bound_mix_basis` states the spacing used. Fixed bins can understate a sliding window.
* The PE-to-unit map is not in the log. A log line printing it (pe id and unit id per PE) would let the chip and channel
  windows be filled without the config.
* Cells without `part.json` have no tRFC/tREFI, so `bound_refresh_Bps` is null; cells whose log has no
  `[bus] width level` lines (older runs) have null bounds and bytes.
* `host` / `pe` stay null until the log carries per-class information.

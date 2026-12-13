# Processing-using-memory (PuM): the command-level model

Sources: [A] V. Seshadri, O. Mutlu, "In-DRAM Bulk Bitwise Execution Engine"
(Ambit, MICRO 2017), arXiv:1905.09822; [R] V. Seshadri et al., "RowClone"
(MICRO 2013), arXiv:1805.03502; [S] G. F. Oliveira et al., "SIMDRAM" (ASPLOS
2021), arXiv:2105.12839; [L] K. Chang et al., "LISA" (HPCA 2016),
arXiv:1805.03184; [K] Y. Kim, V. Seshadri, D. Lee, J. Liu, O. Mutlu, "A Case
for Exploiting Subarray-Level Parallelism (SALP) in DRAM", ISCA 2012. Every
number used, with its page, is a row of `docs/sources.md` under "Processing
using memory (PuM)". The golden command-list check is `tools/pum_golden.cpp`.

(1.14.19) A PuM design point prices an explicit bulk operation as the DRAM
command sequence a real in-array implementation would issue, timed by the
run's part record. The factor model of the compute unit is unchanged and can
be selected for reproduction: `pim.pe.pum.model: factor`.

## The design point

A cell is a PuM design point when all of these hold:

1. memory technology is DRAM (`DDR3`, `DDR4`, `DDR5`, `LPDDR5`, `GDDR6`,
   `HBM2`, `HBM3`);
2. `pim.pe.type: alu_core`;
3. `pim.pe.placement.level` is `SUBARRAY` or `BANK`;
4. `pim.pe.access_factor: 0.0`.

`pim.pe.pum.model` selects the model:

| Value | Meaning |
|---|---|
| `auto` (default) | `command` on a PuM design point, `factor` elsewhere. |
| `command` | The command model. Refused at load on a cell that is not a PuM design point. |
| `factor` | The factor model. `pimid_pum_op` returns `-ENOTSUP` and its fallback loop stays in the timed instruction stream. |

A kernel that does not call the API keeps the factor charge in command mode;
the ROI end prints one note saying so. In command mode the factor knobs
(`compute_factor`, `throughput_factor`, `bit_serial`, `operand_width`,
`energy_factor`) price only the ordinary instructions around the calls, not
the PuM operation.

## The guest API

`benchmarks/include/pimid_pum.h` is header-only and builds for x86-64, rv64
and AArch64, with or without the simulator:

```c
void *pimid_pum_alloc(size_t bytes);       /* subarray-aligned, zeroed */
void  pimid_pum_free(void *p);
int   pimid_pum_alloc_group(size_t n, const size_t *sizes, void **ptrs,
                            struct PimidPumGroup *grp); /* pack into one subarray if total fits */
void  pimid_pum_free_group(void **ptrs, struct PimidPumGroup *grp);
uint64_t pimid_pum_row_bytes(void);
uint64_t pimid_pum_row_stride(void);

int pimid_pum_op(uint32_t op, void *dst, const void *src_a, const void *src_b,
                 size_t bytes, unsigned width);
int pimid_pum_op_ex(uint32_t op, void *dst, const void *src_a, const void *src_b,
                    size_t bytes, unsigned width, unsigned flags);
int pimid_pum_transpose(void *dst, const void *src, size_t bytes,
                        unsigned width, int to_vertical);
```

`op` is one of `PIMID_PUM_{COPY,INIT0,INIT1,AND,OR,NOT,XOR,NAND,NOR,XNOR,ADD,
SUB,MUL,CMP_EQ,CMP_GT,CMP_GE,RELU,TRANSPOSE}`; `width` is 1, 8, 16, 32 or 64.
`bytes` is the length of each operand. A `src_b` of one element with
`PIMID_PUM_F_BROADCAST` is a scalar operand. Arithmetic requires the vertical
layout flag (`PIMID_PUM_F_VERTICAL`, set by `pimid_pum_op` for
`ADD..RELU`); `PIMID_PUM_F_FORCE_COPY` forces the copy path. `dst == src_a` is
allowed and charged one extra copy.

Each call emits one marker. The library first runs a portable fallback loop
that produces the data, inside an untimed window (`PUM_EMU_BEGIN/END`); then
the operation marker hands the parameter block to the simulator, which prices
the command sequence and advances the calling PE's clock. The fallback loop is
the whole implementation outside the simulator, so the same source runs
natively and under the simulator.

Under `os: linux` (a guest kernel) the call is refused with `-ENOTSUP` and one
printed diagnostic: there is no command ring from a guest kernel to the
device. The fallback loop still produces the data.

## Command sequences

`n` is the element width in bits; `R` is the per-device page. `L_AAP = tRAS +
4 ns + tRP` is Ambit's overlapped two-wordline activation (the split B-group
decoder, [A] Sec. 4.3 p.22); `L_FPM = 2 tRAS + tRP` is commodity RowClone;
`L_AP = tRAS + tRP` is a three-wordline activation and precharge. The 4 ns is
a per-technology parameter (`pum.aap_overhead_ns`, default 4.0), not a JEDEC
value.

| Operation | Layout | Sequence | AAPs / APs | Uncontended latency | Source |
|---|---|---|---|---|---|
| copy | horizontal | `ACT src; ACT dst; PRE` (RowClone FPM) | 1 / 0 | `L_FPM` per row | [R] Sec. 2.1 p.2 |
| init 0/1 | horizontal | `ACT C0/C1; ACT dst; PRE` | 1 / 0 | `L_FPM` per row | [A] Sec. 3.1.4 p.17 |
| NOT | horizontal | `AAP(src,B5); AAP(B4,dst)` | 2 / 0 | `2 L_AAP` | [A] Sec. 3.2 pp.17-18 |
| AND / OR | horizontal | four AAPs through the C and T rows | 4 / 0 | `4 L_AAP` | [A] Fig. 20a p.21 |
| NAND / NOR | horizontal | five AAPs through the B rows | 5 / 0 | `5 L_AAP` | [A] Fig. 20b p.21 |
| XOR / XNOR | horizontal | five AAPs and two APs | 5 / 2 | `5 L_AAP + 2 L_AP` | [A] Fig. 20c p.21 |
| AP / TRA | either | three wordlines in one activation, then precharge | 0 / 1 | `L_AP` | [S] Sec. 2.2.2 pp.3-4 |
| add / sub | vertical | per bit 6 AAPs + 2 APs, one initial AAP | `6n+1` / `2n` | `(6n+1)L_AAP + 2n L_AP` | [S] Fig. 5c p.6, Table 5 p.21 (`8n+1` total) |
| mul | vertical | micro-program, total `11n^2-5n-1` | `10n^2-5n-1` / `n^2` | from the counts | [S] Table 5 p.21 |
| compare eq | vertical | total `4n+3` | `3n+3` / `n` | from the counts | [S] Table 5 p.21 |
| compare gt / ge | vertical | total `3n+2` | `n+2` / `2n` | from the counts | [S] Table 5 p.21 |
| relu | vertical | total `3n+((n-1) mod 2)` | `n+((n-1) mod 2)` / `2n` | from the counts | [S] Table 5 p.21 |
| transpose | both | read the horizontal lines, write the vertical lines | - | controller read+write | [S] Sec. 5.1 pp.8-9 |

For the operations whose paper publishes only the total, the AAP/AP split is
this implementation's micro-program allocation and the total is what the
golden test checks. Bitwise operations are row-wide: one call with `bytes =
k*R` issues k row operations; `width` is checked and reported, not a cost
multiplier. An n-bit arithmetic block holds `8R` elements (all bits of an
element in one column); `bytes` is split into `ceil(elements/(8R))` blocks.

## tFAW and tRRD

The part record's tFAW window admits four activation commands at the node the
standard places it at: the rank on DDR4/DDR5/LPDDR5, the pseudo-channel on
HBM2/HBM3, the channel where the channel is the device. With the chip split
(a DDR5 rank's chips are each its own Ramulator rank) that node is each chip.
A PuM primitive charges `1 + k*(W-1)` tokens against the four-token capacity,
where W is the number of wordlines it raises: 2 for an AAP, an FPM copy or a
LISA movement, 3 for an AP/TRA. With k = 0.22 (Ambit's extra activation energy
per additional wordline, [A] Sec. 7 p.27) an AAP charges 1.22 and a TRA 1.44
tokens.

(1.14.19) The account is one ledger at that node, a PIMID-side sliding token
sum in the replayed controller: an ordinary ACT enters it at the clock the
controller issues it (the 1.12.273 issue path) as 1.000; a PuM primitive
inserts its weighted amount when it starts. In a command-model cell the ledger
is filled from the run's first ordinary ACT, so the first primitive joins the
window those ACTs already occupy. A PuM primitive starts only when the sliding
sum over the last `nFAW` DRAM clocks plus its tokens is at most 4.000; an
ordinary ACT issues only when the same ledger can take 1.000, so a mixed
window never carries more than four. A cell that selects the factor model, or
any run without a PuM record, never reads the ledger and is timed exactly as
Ramulator times it. The part's own fixed four-entry window is not applied to a
PuM primitive's activation: the weighted ledger replaces it, so the window is
charged once. tRRD is applied both ways at the spec's levels: a PuM primitive's
first activation is spaced from the unit's latest activation (ordinary or PuM),
and an ordinary ACT from the latest PuM start, by nRRD_S across bank groups and
nRRD_L within one.

(1.14.19) A primitive that cannot start returns the constraint that ends last:
a refresh due, queued, in progress, or refresh-to-ACT timing (`refresh`), a
power-down unit waking at tXP (`pd`), closing an open row or any
precharge-to-ACT constraint (`PRE`, `PREsb`, `PREA` -> `ACT`, `pre`), a
bank-level ACT constraint of the PuM's own bank under `serial` or subarray
under `parallel` (`bank`, e.g. `nRC` or `RDA`/`WRA` -> `ACT`), an ACT-to-ACT
constraint above the bank level (`nRRD_S`/`nRRD_L`, `tRRD`), or the token
ledger (`tFAW`). The replay books each waiting tick to that cause; on a tie the
order is refresh, power-down, row close, bank, tRRD, window.
The `[pum]` lines print `bank_waits`, `trrd_waits`, `tfaw_waits` and
`refresh_waits` with their nanoseconds (and the row-close waits separately);
each count is primitives that waited on the cause, each time is the summed
wait. An ordinary ACT held by the activation window or tRRD is counted by cause
(window or tRRD).

`pim.pe.pum.tfaw_mode` selects the accounting for a sensitivity sweep:

| Mode | Tokens per primitive |
|---|---|
| `weighted` (default) | `1 + k*(W-1)` |
| `per_primitive` | 1 |
| `per_wordline` | `W` |
| `exempt` | 0 (no tFAW and no tRRD for PuM commands; sweep only) |

`pim.pe.pum.tfaw_k` sets k (default 0.22, accepted range 0..4).
`pum.aap_overhead_ns` is a part-record parameter (default 4.0).

## Banks, layout and copies

A PuM operation is one replay record. It is recorded at the calling PE's stamp
and epoch next to the ordinary records, and
released in stamp order by the epoch replay. (1.14.19) A record whose epoch
the cut has already folded is fed alone at the controller's clock instead,
without replaying that epoch again: its charge and interval are counted in the
epoch it is moved to, and the cut folds that epoch once. The record goes to a
per-occupancy-unit PuM queue (per bank under the default `serial`, per subarray
under `parallel`), never into a channel door. The primitive waits until the
unit's earlier accepted ordinary requests complete; ordinary requests to that
unit that arrive after the record are held in a per-unit queue (their measured
latency still starts when they first reached the replay), and requests to every
other unit are unaffected apart from the shared window and tRRD.

The primitive enters Ramulator's own state. Under the default `serial`
occupancy, if the bank has an open row it is
first closed with one PRE, obeying tRAS/tWR/tRTP as Ramulator does; then the
primitive's duration raises the bank's command-ready clocks for every
command to its end, and its first activation enters the node's timing history
(timing only, no row state) so the part's tRRD and tRC space the next ordinary
ACT. The bank ends closed. The primitive list of one operation runs back to
back on its bank, each subject to tRRD and the window; different banks proceed
in parallel. No second bank timeline or activation window is kept.

(1.14.19) The controller's refresh and power-down state is obeyed. A primitive
does not start while an all-bank refresh covers its rank or channel, or a
same-bank refresh covers its bank where the part has one; a PuM operation waits
behind a queued refresh at the head of the controller's priority queue in the
same way an ordinary access does (including while it waits on prerequisites
such as an all-bank precharge or another bank's precharge-to-refresh time),
unless a primitive already holds a bank the refresh covers, in which case the
queued refresh is left in the priority queue without stopping the channel's
other banks. A rank in power-down exits and waits the part's tXP before the
primitive. A bank a primitive occupies keeps its power-down unit awake to the
primitive's end. None of the shipped parts has a same-bank refresh, so only the
all-bank refresh path is exercised.

(1.14.19) `pim.pe.pum.subarrays` selects the unit of PuM occupancy:

| Value | Unit |
|---|---|
| `serial` (default; also when the key is absent) | the bank |
| `parallel` | the subarray |

Under `serial`, two operations whose units are different subarrays of one bank
serialize on that bank, and the occupancy key is the bank address (with every
level below the bank divided out), so subarrays of one bank share the key.

At `SUBARRAY` placement on DRAM, each unit's rows lie in its own subarray of the
bank (`subarray * rows_per_subarray + local_row`); a unit's rows beyond one
subarray wrap within that subarray, as rows beyond a bank wrap at `BANK`
placement.

Under `parallel`, the bank's subarrays are independent units of occupancy,
modelling a part with per-subarray row-address latches [K]; commodity DDR and
HBM parts do not have them. The occupancy key is the bank key combined with
the subarray index: the operation's row divided by the part's rows per
subarray, the boundary `pimid_pum_alloc` aligns to. PuM operations in
different subarrays of one bank overlap; in the same subarray they take turns.
An ordinary access to a different subarray of the bank proceeds while PuM
runs, and a row it has open stays open: the primitive closes a row only in its
own subarray. An ordinary access to the subarray PuM is using waits, as serial
makes it wait for the bank; ordinary accesses against each other stay
bank-level (one open row per bank). A PuM operation respects its own subarrays'
bank-level timing (set by commands to those subarrays) while ignoring bank-level
timing set only by other subarrays' commands, and its activation enters the rank
and bank-group timing history without entering the bank's, so its tRC does not
delay ordinary ACTs in the bank's other subarrays; the controller keeps the hold
and per-subarray bank-level timing per bank and subarray. tRRD and the activation window still
apply between all activations, PuM and ordinary. Under `parallel` with
`pim.pe.pum.lisa: true`, an operation whose primitives include a LISA copy
occupies every subarray from the lowest to the highest subarray among its
destination and source operands (`dst`, `src_a` and `src_b`), inclusive, in the
replay queues as well as in the controller: it waits for in-flight ordinary
requests in all of those subarrays, holds subsequent ordinary requests to any
of them, and PuM operations on overlapping spans take turns per operation
rather than per primitive. Refresh and power-down keep the rules above: a refresh waits while any subarray
of a bank it covers is held, and a power-down unit stays awake to the latest end
clock (`max`) of any primitive on that unit.
`parallel` needs the command model: a cell whose model resolves to `factor`
is refused at load.

The calling PE is charged the command list's uncontended time plus the
interface's measured PuM wait of the previous epoch (the same one-epoch-lag
per-interface pricing an ordinary request uses, a fourth price kind). The
record's measured latency is its release-to-completion tick, and measured minus
charged settles through the same closed-loop balance and phase-barrier
settlement the PE's ordinary blocking accesses use. Nothing in the calling PE's
bound phase advances the replay clock. (1.14.19) A record released behind the
controller's clock carries its lateness into the settlement as an ordinary
blocking record does. The `[pum]` line's
`late_records` and `late_ticks` are the replay's counts for the whole run; the
same counts are printed for any cell under `PIMID_DEBUG_CHECKS=1`, so the
ordinary baseline is read from the same code path.

The untimed fallback window is per thread: a thread's `PIMID_PUM_*` fallback
loop is neither charged nor counted, and one PE's fallback does not stop the
other PEs' timing or their instruction counts.

An operand is row-aligned when its address and `bytes` are multiples of the
row stride. Operands are co-located only when all operands (`dst`, `src_a`,
`src_b`) lie in `dst`'s subarray, at any placement level. Misaligned operands,
operands in another subarray or bank, and `dst == src_a` take a copy path,
printed:

| Path | When | Charge |
|---|---|---|
| `fpm` | operands in `dst`'s subarray, copy forced or partial row | RowClone FPM primitives of the same operation, per row |
| `lisa` | `pim.pe.pum.lisa: true` and operands in `dst`'s bank (including across subarrays of one bank at `SUBARRAY` and `BANK` placement) | a LISA row-buffer movement primitive per row, 148.5 ns per 8 KB scaled to the part's page ([L] Table 1 p.3) |
| `controller` | otherwise (operands in different banks, or different subarrays when `lisa` is false) | ordinary read and write records through the replayed controller at the caller's stamp, priced by their measured latency |

A copy through the controller is ordinary traffic, so it occupies the
controller's queues and banks like any other access. A transposition is the
same read and write traffic ([S] Sec. 5.1 pp.8-9); the model has no separate
transposition unit. `pim.pe.pum.lisa` defaults to false. A misaligned in-place
operation is charged one extra copy; it is not refused.
`pim.pe.pum.require_alloc` (default true) refuses an operand outside an arena
registered by `pimid_pum_alloc`.

## Energy

Each primitive is priced from the part record's activate+precharge energy
(the same activate-and-precharge energy the array energy uses):

```
E_FPM = 2 * E_actpre
E_AAP = E_actpre * (1 + 0.22)
E_AP  = E_actpre * (1 + 2 * 0.22)
```

The multi-row factor is Ambit's: activation energy rises 22 % per additional
wordline, [A] Sec. 7 p.27 and Table 4 p.27. A controller copy adds the array
read and write energy per 64-byte line, and a transposition is two such
passes. The per-run table prints the energy; it is reported separately and is
not part of the run's `Total Power` line.

## Inference: a warn-only detector

`pim.pe.pum.infer` (`off` | `warn`, default `off`; (1.14.21)). The explicit API
is the way a kernel reaches the PuM model. With `warn`, an unmodified kernel's
loops are also checked against the shipped operations, and the regions a PuM
unit could have served are printed at the ROI end. The detector only observes:
it changes no timing, no counter and no power, and with `off` (the key absent
is the same) none of its code runs, so a run is identical to a run of the same build
without the key (checked on six cells, also against the build without the detector). It watches `alu_core` PEs in user mode; an `os: linux` run is not
observed.

**What it sees and how it decides.** In the ROI each PE's block, load and store
calls are watched, in program order. A load or store call carries an address and
no size, and a block call carries the block's address and its instruction-class
counts but not its opcodes, so the detector does not read opcodes. It finds
*streams*, runs of accesses of one kind at consecutive addresses (the step of
the first two accesses is the element size), groups the streams that ran
together over the same number of elements into one loop, and then asks the data
what the loop did: it reads the bytes the streams touched (read-only) and tests
them against the shipped operations, element by element, at the element width.

| Loop (by its streams) | Reported as | The test |
|---|---|---|
| stores only | `init0`, `init1`, or a constant fill | every byte equals one value (INIT0, INIT1); a constant word is reported as a fill the shipped fills do not cover |
| one load stream, one store stream | `copy` | the stores equal the loads (a library copy of whole lines or vectors is matched at small shifts) |
| one load stream, one store stream | `not`, `relu`, or an operation with a scalar | every element equals the operation's result; the scalar is solved from the first elements |
| two load streams, one store stream | `and`, `or`, `xor`, `nand`, `nor`, `xnor`, `add`, `sub`, `mul`, `cmp_eq`, `cmp_gt`, `cmp_ge` | every element equals the operation's result; `sub` and the compares are tried in both operand orders |
| two load streams, one store stream | `d = a + k*b` or `d = a - k*b`, k in 2..64 | reported as the two API calls it is: a multiply by a scalar, then an add or a subtract |

A reported operation is one the loop's result equals, exactly, over the bytes
read (up to 4 MiB of each operand). When the values cannot tell two operations
apart (a constant array, or `cmp_gt` against `cmp_ge` on data with no equal
pair) the others are named in a note. A loop whose result no operation
reproduces is not reported: a float loop, a gather, a prefix sum. A region
smaller than one row stride is not reported (one in-array operation works on
whole rows). `transpose` is a layout conversion of the API and cannot be seen
in a kernel that has no vertical data.

**What it does not find.** Descending or strided loops, a loop that updates its
source in place (the old values are gone when the loop has run), loops of more
than two load streams, narrowing or widening elements, and tiled loops that
stage through a scratchpad (each tile is a separate loop below one row). A
library copy or fill loop is reported without the head and the tail the library
handles apart (a few vectors), unless the copy's data proves them.

**The report.** One block per candidate, then a summary; every line starts
with `[pum-infer]`. For a candidate it prints the PE and the block address of
the loop; the operation class, the operation and the element width (the width
of a bitwise operation, a copy or a fill is not a cost, as in the API); the
element count and byte count; each operand's address range, whether it is
row-aligned, and its unit, subarray and row by the run's mapping; whether the
operands would be co-located in one subarray, and which copy path a call would
take, by the rule `pimid_pum_op` applies (the detector re-derives that
verdict for every real call in the same run and prints whether it agrees); the explicit API call; for the integer operations the transpositions
the vertical layout needs; and an estimate of the commands, from this model's own
primitive counts and the part record's latencies and tFAW tokens (one
bank, no waiting, no copy traffic). In a cell that is not a PuM design point
there is no part record, so the commands are counted and not timed, and the
mapping is not available. A PE that has a scratchpad gets no mapping either:
its accesses need not reach the array, and looking up the placement of an
address the PE never sent there would place that page for it. The lookups are
made only for the first and the last address the PE itself accessed. An API call the run made is listed as served. A loop
the detector judged and did not report is listed with its block and streams.

```
[pum-infer] pe 0 candidate 1: arith add width 32, 8192 elements, 32768 B, block 0x5555557480
[pum-infer]   dst   [0x555556b2c0, 0x55555732c0) 32768 B, row-aligned no, unit 0 subarray 0 row 284
[pum-infer]   src_a [0x55555632b0, 0x555556b2b0) 32768 B, row-aligned no, unit 0 subarray 0 row 280
[pum-infer]   src_b [0x555555b2a0, 0x55555632a0) 32768 B, row-aligned no, unit 0 subarray 0 row 276
[pum-infer]   mapping: all operands in one subarray: yes (subarrays dst 0, src_a 0, src_b 0); in one bank: yes; a call would take the copy path: fpm
[pum-infer]   API: pimid_pum_op(PIMID_PUM_ADD, dst, src_a, src_b, 32768, 32)
[pum-infer]   layout: integer operations run on bit-sliced (vertical) data: 3 transpositions of 32768 B (2 in, 1 out), ...
[pum-infer]   commands: 1 row/block operation(s): RowClone x 0, AAP x 193, AP x 64, 578 activations, 327.62 tFAW tokens, 13140.1 ns uncontended on one bank
```

**Why this hook.** The observing point is the ALU core's call table, which the
core hands the plugin: with `warn` a thin wrapper stands in front of the three
calls, with `off` the table is the unmodified one and the hot path does not
change. The PE memory interface sees only the accesses that leave a PE's own
unit, at line granularity; the decoder's micro-op classes are per block, cannot
tell an AND from an ADD, and differ per ISA. The data test does not
depend on the ISA; it has been measured on x86-64 only. `tools/pum_infer_unit.cpp` checks the detector's logic
on synthetic loops without the simulator.

## What the model does not do

- `os: linux` PuM calls are refused; the driver command-ring path is not in
  this model.
- Inference of bulk patterns from an unmodified kernel does not price anything:
  an unmodified kernel keeps the factor charge with a printed note, and
  `pim.pe.pum.infer: warn` only reports where the API could have been used
  (see "Inference").
- An in-array copy is a primitive of the operation's own record and occupies
  the operation's bank (under `serial`) or subarray span (under `parallel`); a
  controller copy and a transposition are ordinary read and write records, not a
  separate reservation.
- A PuM primitive's activation enters the controller's timing history but not
  its power counters; the per-run `[pum]` energy is the analytic command price
  (the array energy line reports ordinary traffic only).
- ECC and data-scrambling keys do not exist in this tree, so there is nothing
  for a PuM design point to refuse.
- No reliability model: the default operation is the three-input MAJ/AND/OR
  the papers show at about 99 % success. FCDRAM's NOT 98.37 % and Yuksel et
  al.'s MAJ3 99.00 / MAJ5 79.64 / MAJ7 33.87 / MAJ9 5.91 % are printed as
  guards in `docs/sources.md`, not priced.

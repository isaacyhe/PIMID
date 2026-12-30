# Memory Technologies

PIMID models 11 memory technologies through three production backends:

| Technology | Backend | Notes |
|---|---|---|
| DDR3, DDR4, DDR5 | Ramulator2 | JEDEC-verified presets |
| LPDDR5, GDDR6 | Ramulator2 | |
| HBM2, HBM3 | Ramulator2 | HBM3 = 16 channels, HBM2 = 8 |
| SRAM | CACTI 7.0 | arrays + cache timing/area |
| STT-MRAM, PCM, ReRAM, FeFET, SOT-MRAM | NVSim | first run characterizes (~5-7 min), then cached |

**SRAM and NVM timing (no replayed controller).** A PE's memory interface times an SRAM or NVM access with the
array model of one bank unit (`memory.bank_kb`, default 64 KB): a read takes the array's access time, and a write
takes the array's write time (NVSim's write latency; 1.12.90). Each bank serves one access at a time: it is busy
for the access time (a write: the write time), and a request to a busy bank waits until it is free (the bank model,
1.12.111). The interface's own rate is its banks' aggregate (banks it covers x line / access time), so many
requests spread over its banks overlap while requests to one bank serialise.

The accesses of all elements to a bank are served one after another in the order in which they arrive, by the closed-loop replay (with the
detailed network since 1.14.38, with the analytical network since 1.14.45); what an element was charged too little in a phase is settled at the phase
barrier. With the analytical network a message to a bank and back takes the time that model gives its path. MPI programs, `memory.nvm_write_budget`,
`pim.relay`, `simulation.det_closed_loop: false` and, with the analytical network, `noc.mlp` above 1 (up to 1.14.66 also
out-of-order cores) estimate the wait instead, and such a run prints a warning: where elements write to the same bank and writes are slow it can be far off.
There a request waits for the other
elements' use of its bank, from the latest final epoch: the M/D/1 wait of that use, bounded by the bank's closed
population (at most the other elements that used the bank in that epoch, each with the PE's in-flight window,
can be ahead of it), so the wait is never more than (those elements) x (window) x (their mean service time).
The array is characterised at `power.device_corner` for both its power and its timing.
At the `BANK` placement the element's controller posts the writes to the banks of its slot ((1.12.266),
`memory.write_buffer_entries`, 32 entries by default): a write is acknowledged when the controller has taken it into
its write buffer, and it then waits for its bank. The banks serve reads first: a read goes ahead of the posted writes
still waiting for its bank, a write that has started holds the bank for the write time, and while more than 80% of
the entries are taken the oldest writes keep their place. A read of a buffered line is answered from the buffer. The
other elements' use of the bank is then a two-class queue that serves reads first (non-preemptive priority, Cobham
1954): a read waits for the other elements' reads and for the access in service, a write for both classes. `0` keeps
blocking writes (see [network.md](network.md)).

Per-technology JEDEC organization (channels, banks, timings) drives both the
memory timing and the device-internal network shape -- see
[dram_specs.md](dram_specs.md) and [network.md](network.md).

**Device channel count (1.14.27).** `memory.channels` (or `system.devices[].memory.channels`) sets the number of channels on the device memory, defaulting to the part record's `channels`. On unstacked parts it accepts 1, 2, 4, ... times the part record's `channels`, scaling capacity, aggregate bandwidth, placement slots, generated internal-network channel fanout, array and PHY power/area, host-device `dram_channel` link bandwidth, and the replayed Ramulator2 controller together; stacked parts (where the part record defines `stack_dies > 0`) accept only the part record's own `channels`, and non-DRAM parts accept only `1`, while total host CPUs and processing elements stay within the 2048-element limit.

**Both memories are replayed controllers (1.12.18).** The device
memory's interfaces (since 1.11.98) and, in a co-simulation, the host memory
controller record every DRAM access per epoch and replay it through a
Ramulator2 controller at the epoch boundary; each access is priced at an
earlier epoch's measured service latency of its interface (the newest epoch at
or before k-2 the controller has been fed; 1.12.145). The host keeps its
calibrated host-path adder on top (no DRAM timing in it); the M/D/1 queue it
used before prices only the first epoch, or everything with
`system.hosts[].memory.dram_replay: false`. When the device is the host's
memory the host joins the device's instance: one controller, one refresh
schedule, the controller's row and activate counters split by origin. A
decoupled host memory has its own instance. The controller counters (row hits /
misses / conflicts, activates, refresh commands, replayed and idle cycles,
bank-open time) feed the energy model; see [power.md](power.md).

**The host memory's address map (1.14.26).** A decoupled host memory decodes each physical address with
`system.hosts[].memory.address_map`: `bitslice` (the linear RoBaRaCoCh slices), `fold5` and `intel4` (the bank bits,
and for `fold5` the channel bits, XOR'd with strided row bits, the published forms of client Intel and AMD functions)
or `amd_df4` (AMD's Data Fabric 4 controller select as the Linux kernel decodes it). `auto` takes the host preset's
line; a host with its own memory and no preset must name its map, or the run stops. With `bitslice`, when the row bits start at or below address bit 21 (16 DDR5 sub-channels
of one rank, for example), three arrays on 2 MB pages map their lines at the same offset to the same channel and bank
(the page-frame bits are all row bits), so a STREAM triad's three streams meet in one bank; the hashed maps spread them. `tests/hostmap/` checks the maps against an independent reference and, for
`amd_df4`, every decoded address back through a port of the kernel's decoder.

**Under load the price follows the controller (1.12.145).** A request's latency
counts from the moment it reached the controller's door, so a wait at a full queue is latency. The replay has its own
epoch (`simulation.dram_epoch_cycles`, 10 000 cycles, one phase at the default phase length; since 1.12.227 a shorter
`simulation.phase_length` no longer shortens it), and an epoch still in flight is priced with its unfinished requests
counted at their age, so the latency the cores pay follows what the controller measures on loaded multi-core cells as
it already did on single-core ones.

**The price is a window, and message-passing host records sit on the phase grid.**
An access is charged the request-weighted mean latency over the epoch it reads and the seven finalized epochs before
it (`simulation.dram_price_window`, 8 epochs; 1 = the epoch read alone). A single epoch read two back let a bursty
load lock into a cycle of period two lags -- burst epochs priced at the quiet epoch before them, quiet epochs at the
burst. Under thread-MPI the host cores' records are stamped on the ROI-relative phase grid, the axis the
shared-memory replay uses (the phases since the ROI baseline, plus the core's offset in its phase): a rank's own
clock stops while it waits, so on that clock a rank that had waited trailed the others and its records fell behind
the replay clock; on the grid every host record lands in the epoch of the phase it was issued in, and a host read
takes the epoch two back like every message-passing read. A run whose ranks all run on the host cores (a no-offload
baseline) folds its epochs at the grid, phase by phase, and its run time is counted on the same grid (see
[power.md](power.md)). An access a device interface priced at the replay and the replay then found outside the ROI
leaves `replayPriced` / `replayLat`, as it leaves rd / wr, so the charged view counts the ROI's requests only.

**A rank waiting on a peer does not hold the replay (1.12.176, 1.12.178).** Under thread-MPI the device replay folds an
epoch only once every rank that can still record into it has passed it (the consistent cut, 1.12.17). A rank parked in
a blocking wait -- a receive whose message has not been posted, a barrier whose last rank has not arrived -- announces
the wait, and the cut holds it at the earliest time it can be released instead of at its own frozen clock: a receive
from one source by the oldest message from that source already posted to it (or, with none, by that source's own
bound); a receive from any source by the messages posted to it and the other ranks' bounds; a barrier by its latest
arrival and, until it is released, the bounds of the ranks that have not arrived. A rank that is not waiting is bounded
by its clock. The bounds are solved together at each phase end from the simulated state alone; a wait that cannot be
bounded falls back to the rank's own clock.

**The price is per request and per kind.** Each epoch of the price window weighs its mean latency by its request
count, and an interface's reads, writes and prefetches are priced apart: a read at its reads' latency, a store at the
time the controller took the interface's writes into its write queue (stores are posted: a store holds its core until
then), a host L2 prefetcher's request at the prefetches' latency (they run ahead of the demand traffic and queue behind
it).
A mean below one cycle is priced at one cycle. An access of the second ROI epoch reads the first once it has been
fed instead of the analytical bootstrap.

**The replay is closed-loop, and each core pays what its own accesses measured.** In cut mode a core's accesses
reach the controller as the core can issue them. A blocking core (ALU, in-order) has one access in flight: its next
access goes at its stamp + the balance it has not paid yet, and no earlier than its previous access's completion +
the core's own time between the two (the first access after a message-passing wait: at its stamp + balance). An
out-of-order core has one L1D fill buffer per line miss in flight (the host core's 16, a processing element's 10,
`ooo.l1d_fill_buffers` in the core record). A scratchpad DMA transfer's lines go at the engine's pace from the
transfer's first line, and the core waits for the last. Every access a core waits for adds measured - charged to its
core's balance (an out-of-order core's divided by the overlap of its accesses in the epoch; a DMA transfer once, by
its last line). With `simulation.dram_settlement_cap: outstanding`
(since 1.14.26; default `none`) an out-of-order core's stall credit is bounded by the union of `[completion - measured,
completion]` over its requests completed in the ROI: overlapping long waits cannot stall it longer than it had requests
outstanding.

**An out-of-order element's accesses go when its own micro-ops start them** (`simulation.ooo_replay: core`, the default
since 1.14.72). The balance above is one number per core. For a core that runs other work while it waits, it says how late
the core is, but not which of its next accesses that delays. So the core records its micro-ops in the timed region, and the
replay runs them again beside the memory, by the core model's own rules (issue width and ports, scheduling window, reorder
buffer, load and store queues, fill buffers, store forwarding, fetch, branch redirects), with the latencies the memory and
the network have measured so far. An access is sent at the start this gives, and what it takes moves everything that
depends on it, and nothing else. With the same latencies the second run gives the core model's own times, to the cycle; only
a region that begins with the core at work (`roi_start: warm`, or a second region) differs by what was in the core's
pipeline then. A wait at a lock, a flag or a barrier takes the other core's time in the replay as well. The core's clock is still settled at the
phase barriers as below: its balance is how far the second run is behind or ahead, not the overlap estimate. At the region's
end the core's time is the end of the second run.
- Used in single-process runs (an OpenMP or serial program on the device, or offloaded by a host) for the device's
  out-of-order elements with the DRAM replay's closed loop. Host cores, in-order and ALU elements, message-passing programs
  and full-system runs keep the balance rule.
- With the detailed network, the network then runs inside the memory replay's loop, as it does for message passing. That holds
  for all elements of the device, so in-order and ALU elements beside out-of-order ones are settled there too.
- What the second run has no rule for sends all elements back to the balance rule for the rest of the region, with a warning in
  the log: a cache flush after the first access, block transfers, prefetches, operations inside the memory, and an access that
  never ends. Fences and software prefetch instructions have the core's own rules. The line that a flush instruction writes back
  goes with the access before it, not with the flush: programs that flush in a loop come out too long.
- `simulation.ooo_replay: balance` is the rule of the releases before.

At the phase barrier a positive balance is added to the core's clock; a negative one is refunded
from the core's later charges, never below zero. A rank entering a message-passing operation settles its balance
first: a delay, or its clock moved back as far as it went since its last synchronization (a rank on a device PE
settles at its rendezvous instead, below). The run time covers what
no barrier applied: each core ends no earlier than its end + its balance, nor than the completion of its last access
it waited for (a blocking core: + its own time after it, unless it waited after it); `roiWallBalanceCycles` is the
part of the run time this adds. The replay statistics report `reconciledAccesses`, `reconciledCycles`,
`reconcileRefunds`, `reconcilePending`, `reconcilePendingMax`, `reconciledCharged`, `ctrlRoiTailTicks` (the last
waited access past the window's close) and `ctrlRoiDrainTicks` (the last request: writebacks and posted stores drain
after the cores). The closed loop holds a core's next access across the controller's channels, so the two-channel
DDR5 replay runs as one instance.

**Message-passing ranks on device PEs settle at the rendezvous (1.12.216).** The controller's clock follows the ranks'
real time: a rank's real time is its clock plus the balance it has not paid yet (the shift its accesses are released
at); every record reaches its core's queue as soon as it exists, and at each phase barrier the controller runs to the
earliest time a PE can still release an access at -- a running PE's clock plus its shift, a rank waiting on a peer by
its wake bound on that axis -- so no access is released behind its clock; the epochs are still folded at the cut, for
the prices. An access a rank issues behind the controller's clock all the same (its balance shrank, a rewind) makes
the rank wait for the clock: the wait is added to what the access measured, for the rank's balance (not to the
prices); a rank on an out-of-order core, timed at its stamps, waits for the clock without the charge (1.12.291). At a rendezvous the rank waits, taking the phase barriers without running, until the controller has
completed the accesses its settlement needs: at a barrier, every rank's accesses before its arrival, and the release
is the latest settled arrival; at a receive, the sender's accesses before its send and the receiver's before its
receive, and the message arrives at the send time plus the sender's balance then (both ways, an over-charge no
further back than the sender's last rendezvous), plus the contention wait and the latency, while the receiver's own
balance moves its clock both ways (no further back than its last rendezvous: a receive or a release) and it goes on
at the later of the two. A rank waiting for its settlement does not bound the controller (the accesses it waits for
complete after the controller's clock); once settled it goes on no earlier than the controller's clock. When no rank
could move in a phase and the controller could not run, it runs without the bound to the next completion of a
waiting rendezvous' accesses. A rank waiting for its settlement does not count as one that could move: it moves only
once the controller has run for it; nor does a rank parked in message passing count by its phase state: it moves when
its wait ends. The run log's `[settle]` line counts the settled barriers and messages, these
unbounded runs, the held PE-phases, the balance applied at the rendezvous, how far the senders' balances moved the
arrivals, and the accesses issued behind the controller's clock. A rank on a host core, and a rendezvous outside the
ROI, keep the settling at message-passing entry. With `PIMID_SETTLE_DIAG=1` (since 1.14.3; no timing change) a second
`[settle] diagnostic` line compares each later move a rank takes at a barrier exit or a receive with the latency its
core measured, since its previous one, for the accesses it waited for (a DMA transfer and a flush's wait included): a
ratio above 1 would move the rank later than its accesses took, a wait counted twice.

**Host commands at bank-parallel placements (1.12.169, 1.12.173; every standard since 1.14.22).** At `BANK` and
`BANK_GROUP` placement the replayed controller is bank-parallel: a PE's data stays inside its
chip, so the controller lifts the column-to-column constraints above the PE's tier. The host's
requests (a host baseline, or the host of a co-simulation) go through the same controller, and
they keep the standard's timing on every standard whose part record lifts column commands
(`bank_parallel.column_commands`: DDR3, DDR4, DDR5, LPDDR5, GDDR6, HBM2, HBM3; since 1.14.22, before it
DDR5 alone). A host column command holds its channel's data bus for the standard's burst
(the part record's `network.burst_timing`: nBL, BL/2 clocks, 8 tCK for DDR5 BL16; LPDDR5 nBL16; JESD79-4C,
JESD79-5B, JESD209-5C, JESD250D, JESD235D, JESD238B.01), in either
direction. The bus is the channel's, or an HBM pseudo-channel's, which has pins of its own (two
pseudo-channels of one channel do not share a bus). Between host column commands the controller keeps
the same-bank-group column spacing (tCCD_L, and on DDR5 tCCD_L_WR), the read/write
turnaround (tWTR_S/L and the tCCD_S composites) and the rank switch; the chips of a lock-step
rank count as one rank. Host reads and writes are batched as a controller batches them: write
mode starts when more than 32 host writes are held in a 48-entry per-channel write queue
(Chatterjee et al., HPCA 2012, Table 1) or no host read is held, and ends when fewer than 16
are held while a host read waits. A PE's commands neither wait for the bus nor occupy it.
LPDDR5's record lifts no column command (its PEs keep the whole table, and so does the host), so
nothing is added there. `pim.mc.host_data_bus: ddr5` restores the earlier scope (DDR5 only).

**Who goes first where a host and elements share the banks (1.14.26).** At `BANK` and `BANK_GROUP` placement the host's
rank-wide commands and the elements' own column accesses meet in the same banks. Three rules decide the order, each a
key under `pim.mc` (see [yaml_reference.md](yaml_reference.md)). (1) Row hits go first, as in FR-FCFS, so elements that
stream through open rows could hold a waiting host request back without end; `host_bypass_limit` (default 4) lets at
most that many element column commands pass it at a bank. (2) While host reads wait, the host writes at most
`host_drain_writes` (16) lines before it returns to reads, so the writes a host sends at a launch cannot hold its reads.
(3) Above the write queue's high mark the host turns to writes after `host_drain_reads` (16) reads. A lower bypass limit
gives the host more of the shared banks and the elements less. Report the limit with any result of a run in which both
use the memory at the same time.

**What a PE request costs at a chip, and the column cycle of its bank (1.14.22).** A column access of
one chip moves device width x burst length: DDR4 x8 BL8 = 8 B, DDR5 x8 BL16 = 16 B, DDR5 x4 BL16 = 8 B (an HBM pseudo-channel
moves 32 B, a GDDR6 x16 channel 32 B, an LPDDR5 x16 channel 32 B: one chip per replayed channel, so the replayed column
already is the chip's). At a chip split (`SUBARRAY`, `BANK`, `BANK_GROUP` and `CHIP` placement on DDR3, DDR4, DDR5, where each chip of a rank is its own replayed rank) a PE's
64-byte request goes to one chip's bank and costs `ceil(64 / chip column)` column commands to it: 8 on DDR4 x8, 4 on
DDR5 x8, 8 on DDR5 x4; a host request is still one rank-wide column command in lock step. Only `pim.mc.chip_internal_width_bits` widens
the chip's column (a design with a wider internal datapath), and the run prints the value used and its source. A PE that owns a bank
(`SUBARRAY` and `BANK` placement) bypasses the shared bank-group I/O between different banks, the chip's I/O and the channel
bus, but a bank's own commands keep the same-bank-group column spacing of the standard (read-read and write-write tCCD_L, write-to-read
tWTR_L; the part record's `bank_parallel.own_column_cycle` lists the rules), so one bank cannot deliver more than the column bytes of its chip per tCCD_L.
`pim.mc.bank_parallel.bank_column_cycle: lift` restores the earlier lift. At `CHIP` placement PE traffic between the chips of one physical
rank pays neither the rank switch (nCS, tRTRS) nor the channel's data-bus occupancy, since the PEs do not use the DQ pins; both still bind between ranks.
`pim.mc.chip_bus_timing: full` restores the whole table.

**Activation window (tFAW) in the replay ((1.12.273)).** The replay holds JEDEC's four-activate window (Ramulator2's
nFAW) where the standard places it: per rank on DDR3, DDR4, DDR5 and LPDDR5 (per chip with the chip split), per
pseudo-channel on HBM2 and HBM3. The bank-parallel controller keeps it with the other ACT-to-ACT limits (tRRD),
refresh and precharge-all. GDDR6 has no rank level: its channel is the device, and it places tFAW, tRRD_S, the
precharge-all timing and the refresh spacing at the channel level; there the bank-parallel controller lifts only the
column-to-column constraints and keeps the rest ((1.12.274); before, it lifted the channel's ACT and column constraints
with the command bus, and a GDDR6 run at `BANK` or `BANK_GROUP` placement held none of them but tRRD_L). At the end of
the run the replay's activation-window line counts the ACTs
issued, those under a kept window, those that waited for it (the window was the last of their constraints to clear
and cleared after the request arrived) with the DRAM cycles it held them, and the ACTs issued inside a full window
(0 where the window is enforced); a second line counts the ACTs with no window on their path. The same counts come by
window unit ((1.12.286)), the node the window sits at (a rank, one chip with the chip split; a pseudo-channel; a GDDR6
channel): one line gives the number of units, their ACTs, how many had ACTs that waited and how many broke the window,
and another lists the units that waited, most DRAM cycles first (at most 16). The configuration
warning for more than four activation streams per rank says which case a run is in.
Both rules come from configuration ((1.12.276)): each technology's part record (`params/dram/<tech>.yaml`) states
`bank_parallel.channel_is_device` (`true` for GDDR6 only) and `activation_window` (`enforce` in every shipped record),
and the run's YAML overrides either (`pim.mc.bank_parallel.channel_is_device`, `pim.mc.activation_window`: `auto` takes
the record). The log names each value and where it came from. With the window off the replay removes every window
constraint and the warning and the activation-window line say so; a decoupled host memory keeps its standard's window.
The record also names what the bank-parallel controller lifts, in the replayed standard's own words ((1.14.1)):
`bank_parallel.bank_level` and `bank_group_level` (the levels a BANK and a BANK_GROUP placement's element owns; `none`
for DDR3, which has no bank groups), `column_commands` and `activate_commands`. A name the standard does not have stops
the run at its start. LPDDR5's record names its own commands: `column_commands` lists RD16, WR16, RD16A and WR16A, and
`activate_commands` ACT-1 and ACT-2, the two commands of its activate. Above the element the controller then lifts the
table's own rows: the data bus (nBL16, channel), tCCD_S, the read-to-write and write-to-read turnarounds and the rank
switch (nCS, rank), and tCCD_L with its turnarounds (bank group; a BANK_GROUP element keeps this level). The activates
lift nothing until the LPDDR5 table gets a channel-level command-bus row after an activate (its channel level holds only
the data-bus rows; the DDR5 and HBM3 tables have such a row); tRRD, tFAW and the row timings, measured at ACT-2, stay at
every placement. Since 1.14.22 the record also lists the column cycle a bank keeps, `bank_parallel.own_column_cycle`
(required; `[]` keeps none): each entry is a rule of the standard's timing table (`ramulator_level`, `from`, `to` and its
`source`) that the replay moves to the bank's own node, so that a PE that owns a bank is held to it between its own column
commands and lifted from it between different banks.

**A memory of type Ramulator is a replayed controller too (1.12.147).** With
`pim.placement.level: HOST_MC` the elements share the host memory controller,
which is built as one controller per channel of the memory (HBM3 16, DDR5 2).
Each controller is one interface of a single replay instance of that memory --
its own Ramulator2 YAML, technology, channel count and Ramulator's own address
mapper (RoBaRaCoCh), the line's own address -- and is charged in the bound
phase at the measured service latency of its interface (no path adder: the
controller charges the DRAM service, as before). An M/D/1 at tRCD + tCAS and
the channel's bandwidth prices the accesses before the first replayed epoch
(WeaveSimple's form for in-order and OOO elements, as on the replayed host
memory). The controller's row hits / misses / conflicts, activates, refresh
commands, replayed and idle cycles and bank-open time are the run's controller
counters (stats group `memDramReplay`). The weave-timed Ramulator controller
this replaces -- DAMOV-style: the bound phase charged tRCD + tCAS, Ramulator2
ran in the weave phase, so a dependent request never saw its latency -- is
removed, and no DRAM is timed in the weave phase any more. A system router
device of type Ramulator (PIMID's emitter never writes one; only a
hand-written zsim configuration can) is refused at load. An ALU element at
`HOST_MC` reaches no memory controller (it has no memory interface and
charges its flat access cost), so its run has no DRAM traffic to replay.

## PE placement levels

PEs attach inside the memory hierarchy via `pim.placement.level`. The levels,
finest to coarsest, are `SUBARRAY`, `BANK`, `BANK_GROUP`, `RANK`, `CHANNEL`,
`LOGIC_DIE`, plus `HOST_MC` (PEs share the host memory controller, a replayed controller since 1.12.147; see above). `CHIP`
exists as a virtual layer but is degenerate -- not a distinct placement tier.

Which levels are valid is **per technology**: a tier must be real silicon in
that device's JEDEC organization, so the coarse anchor differs by device class
-- DDRx is rank-centric, LPDDR5/GDDR6 are channel-centric, and only HBM has an
in-package logic die.

| Technology | Valid placement ladder (fine -> coarse) |
|---|---|
| DDR3 | `SUBARRAY -> BANK -> RANK` (no bank groups) |
| DDR4, DDR5 | `SUBARRAY -> BANK -> BANK_GROUP -> RANK` |
| LPDDR5, GDDR6 | `SUBARRAY -> BANK -> BANK_GROUP -> CHANNEL` |
| HBM2, HBM3 | `SUBARRAY -> BANK -> BANK_GROUP -> CHANNEL -> LOGIC_DIE` |
| SRAM | `SUBBANK -> BANK` (one die: at BANK each element and the banks of its slot are one local group under the die (1.12.259); there is no bank-group, chip, rank or channel tier to place at; `memory.local_path` chooses the group's path, its local bus, its router or its shared bus on the network) |
| STT_MRAM, PCM, RERAM, FEFET, SOT_MRAM, FERAM | `MAT -> BANK` (as SRAM) |

**FeFET (1.14.39).** A one-transistor cell whose gate stack is ferroelectric: the stored value is its threshold voltage. A
read senses the channel current and is fast: 3.1 ns for a 64 KB bank at 22 nm (STT_MRAM 2.6 ns, RERAM 4.5 ns). A write drives the gate, the word line, at 4.5 to
5 V: the word is erased, then programmed, two pulses of 500 ns each by default. **That pulse length decides how fast FeFET
writes are, and published values spread from about 10 ns to 1 us**; set `memory.nvm_write_pulse.fefet_ns` to study another
one. During a write every other word line of the subarray is held at a third of the write voltage and the bit and source
lines of the cells that keep their state at two thirds (the V/3 scheme), so nearly all of the write energy is line charge and
grows with the subarray: 2.7 nJ for a 64-byte line in a 64 KB bank (RERAM 207 nJ, STT_MRAM 1.4 nJ), 10.7 nJ in a 1 MB bank. No published FeFET memory macro states its read energy or access time: both are the array
model's, not measured ones. A cell survives about 1e5 writes (IEDM 2017); PIMID does not limit writes. The device is an
embedded memory on a logic process, attached to a host like STT_MRAM.

**SOT-MRAM (1.14.41).** The bit is a magnetic tunnel junction, as in STT-MRAM, on top of a heavy-metal track. A write sends its
current through the track, not through the junction, so it is fast and has a transistor of its own; a read goes through the junction by
a second transistor with a word line of its own, so the wide write transistors do not slow it down. A 64 KB bank at 22 nm writes a 64-byte line in 2.0 ns and 0.10 nJ (STT_MRAM 35 ns and 1.4 nJ) and reads it in 2.2 ns and
0.12 nJ (STT_MRAM 2.6 ns and 0.12 nJ); the price is the larger cell, 0.051 against 0.040 mm^2. **The write pulse and energy (0.52 ns, 0.17 pJ per bit) are
those of a simulated 14 nm cell** (arXiv 2303.12310); a device measured by imec (arXiv 1810.10356), its current scaled to a track as
wide as the junction, agrees with them (0.5 mA, 0.22 pJ from a 0.9 V supply in 0.5 ns). The cell area (94 F^2) is an estimate from the transistor widths; DeepNVM++
(arXiv 2012.04559) estimates about 46 F^2. No write-verify and no charge pump are priced: no failure rate of a SOT-MRAM array is published, and the write needs
no raised supply. Read time and energy are the array model's, not measured ones. A track survived 5e10 pulses (arXiv 1810.10356); PIMID does not limit writes. In large banks the
column switches, wide enough for the 0.5 mA write current, load their select lines: a 1 MB bank writes in 14 ns and reads in 15 ns (STT_MRAM 40 ns and 4.2 ns), so a program
that mostly reads runs slower there than on STT_MRAM; in the default 64 KB banks it does not. The device is an embedded memory on a logic process, attached to a host like STT_MRAM.

**FeRAM (1.14.43).** The bit is the polarization of a ferroelectric capacitor (hafnium zirconium oxide) behind one transistor, as in DRAM but without
refresh. A read moves the charge to the bit line and erases the cell, so every read ends with a write-back: a 64 KB bank at 22 nm delivers a 64-byte line after 6.2 ns and
stays busy for 8.5 ns. A write takes 37.5 ns: the ones and the zeros of a row are written one after the other. Both cost little energy, 24 and 22 pJ (STT_MRAM 122 pJ and 1.4 nJ).
A write of 8 bytes opens a longer row, so it reads and rewrites the rest. **Times and energies are those of a simulated 28 nm array at 1.0 V**
(Adnaan et al., IEEE JxCDC 2024), read off its figures (within 5 %) and written as straight lines in the rows and columns of a subarray; subarrays have 128 to 256 rows and columns,
the published range. A measured 64 kbit chip at 130 nm writes in 10 ns at 2.5 V (Okuno et al., IEEE JEDS 2022). The write-back time is published for one array
size only and is taken as the same share of the read at the others. A cell survived 1e9 cycles (JEDS 2022), and a read wears it like a write; PIMID does not limit them. No charge pump and no
write-verify are priced. The device is an embedded memory on a logic process, attached to a host like STT_MRAM.

**Layout of an NVM array.** For STT_MRAM, PCM, RERAM, FEFET, SOT_MRAM and FERAM, NVSim tries every way to divide a bank into subarrays. `memory.nvm_layout` says which one is
taken. `balanced` (default since 1.14.44): of the layouts with at most 1 % more read energy and 10 % more leakage, area and write energy than the one with the least read energy, and no longer
write, the one with the shortest read. `read_energy`: the one with the least read energy, whatever its speed (the rule of the releases before). The limits are PIMID's choice. Read times of
a 64-byte line at 22 nm, in ns, `read_energy` and `balanced`:

| Bank | STT_MRAM | PCM | RERAM | FEFET | SOT_MRAM | FERAM |
|---|---|---|---|---|---|---|
| 64 KB (default) | 3.5, 2.6 | 67, 50 | 5.1, 4.5 | 4.6, 3.1 | 2.8, 2.2 | 6.2, 6.2 |
| 256 KB | 3.6, 2.8 | 67, 53 | 10, 4.6 | 4.7, 4.7 | 2.9, 2.9 | 7.3, 7.2 |
| 1 MB | 4.2, 4.2 | 76, 49 | 27, 16 | 4.9, 4.9 | 15, 15 | 8.8, 8.8 |

The read time still depends on the bank size: compare memories at the same bank size.

The layout also sets the number of mats per bank and the width of each mat's link, and so what an element at a mat or a subarray reaches, and how many such elements fit. For PCM and RERAM the two rules differ there (64 KB
at 22 nm: PCM 1 mat of 512 bits with `read_energy`, 4 of 128 bits with `balanced`; RERAM 1 of 512 and 2 of 256). The log line `L0 = mat` prints both.

**Where an element's data lives on SRAM/NVM.** A page belongs to the element that touches it first
(first-touch placement), and on SRAM and NVM an element owns several banks (fig2: 256 banks of 64 KB, 16
elements, 16 banks each). The element's pages, in the order it touches them, form one address space over its
own banks, cut into rows of one mat row of the bank: consecutive rows go to consecutive banks (column low, bank
next, row high, the JEDEC order). The mat row is the array model's: NVSim's subarrays across the mat times the
subarray's columns (ReRAM and FeFET 128 B, STT-MRAM, PCM, SOT-MRAM and FeRAM 64 B at the default 64 KB bank), CACTI's subarrays per
mat row times the subarray's columns for SRAM (64 B). The run prints it as `[placement] <tech> mat row`. Thread stacks
follow the same rule inside their owner's banks. A row the array model cannot source keeps whole-unit blocks
(pages_per_unit contiguous pages per bank), as DRAM does.

**Exactly one tier below the bank, per family (1.11.73).** The word for that
tier is the family's own, and each family has only one:

| Family | Tier below the bank | What it is | Count and width come from |
|---|---|---|---|
| DRAM | `SUBARRAY` | the local-sense-amp row stripe (512 rows; 1024 on HBM) | the preset's `bank_rows` / the subarray height; width = the global sense-amp datapath of the architecture object |
| SRAM | `SUBBANK` | CACTI's line of mats activated together to produce one data word; its width is the bank's (`num_do_b_subbank = out_w`) | CACTI geometry: mats per access, `out_w` |
| NVM | `MAT` | NVSim's mat, the unit it H-trees into a bank | NVSim: `numRowMat x numColumnMat`, `mat.numDataBit` (cached per part since 1.11.73) |

`SUBARRAY` on SRAM/NVM is accepted as the legacy spelling (same level, the run
names the canonical word once); `SUBBANK` on a non-SRAM part or `MAT` on a
non-NVM part names a tier the part does not have and is refused. The L0 count
key (`memory.subarrays_per_bank` / `subbanks_per_bank` / `mats_per_bank`) and
the `noc.levels` L0 key (`subarray` / `subbank` / `mat`) follow the same rule
(1.11.74). NVSim itself defines bank, mat and subarray and nothing else, so no
NVM has a subbank; CACTI defines the subbank for SRAM. Note that
CACTI's and NVSim's *own* "subarray" is a smaller thing than the DRAM
subarray -- it is the array slice below a mat -- and is deliberately not a
PIMID tier: there is one level below the bank, not two. An NVSim cache entry
written before 1.11.73 carries no mat count or width; the run says the tier
is not sourceable, keeps the tree shape it has as a stated count, and
refuses to place PEs at `MAT` until the cache is regenerated (or
`memory.subarrays_per_bank` states a count explicitly, which is then labelled
as user-set exactly as on DRAM).

Finer placement = more PEs, each local to a smaller slice, and a deeper, more
parallel device network. Coarser placement funnels more PEs through shared
datapaths, so they contend more. The detailed model charges this contention for
real -- including cross-rank contention under message-passing (see
[network.md](network.md)). Under shared DRAM buses, `noc.det_bus_lane_state`
((1.14.27)) selects how detailed bus lanes track spacing: `last_burst` (default)
tracks only the last granted burst per lane; `calendar` keeps per-lane burst
calendars on the simulated axis so earlier-base batches can use idle holes; and
`path` reserves every bus on a data line's route in one step at injection,
bounded by the configured intermediate router buffer capacities while holding
unscheduled waits at the source so virtual channels never stall independent lines.

At `SUBARRAY` placement on DRAM, each placement unit is one subarray of its
bank: its rows lie in that unit's own subarray of the bank (`subarray *
rows_per_subarray + local_row`), so accesses from PEs in different subarrays of
one bank do not alias the same rows and conflict on the bank's row buffer.

Access pricing is purely by data location: a PE's access to its own placement
unit traverses zero network hops; anything else pays the real tiered tree
distance to where the data lives (or to its region's abstract endpoint, for
regions hosting no PE). Nothing is cached, migrated, or auto-prepped by the
simulator; data placement is the workload's job (see the device-org prep
section in [benchmarks.md](benchmarks.md)). The compute unit's own data RAM
(`pim.pe.spm_bytes`, 1.12.18) is a scratchpad, not a cache: it holds only the
blocks the kernel moves into it ([benchmarks.md](benchmarks.md#the-pe-scratchpad)).

**Where data lives: first touch (1.12.18).** A 4 KB data page lives in the
memory of the first PE that accesses it, in every mode (serial, shared memory,
message passing), as Linux places a page on the node of the thread that first
touches it and as real PIM keeps a PE's data in its own bank (UPMEM's MRAM,
the HBM-PIM / AiM banks). A PE's pages fill its own units in the order it
touches them, `pages_per_unit` pages to a unit. A thread's stack follows its
own rule (it lives in its PE's memory, claimed by that PE; 1.12.17). So a
program decides placement the way it would on the hardware: data a thread
initialises lives with that thread's PE, and data one thread initialises for
all (a serial setup loop) lives with that one PE. Until 1.12.17 pages were
placed by address, in blocks of `pages_per_unit` pages across all units,
whoever used them; placement-dependent results of 1.12.17 and earlier are not
comparable. A page no PE has touched is the host's own and is spread over all units (1.12.146): page by page, consecutive pages on different channels first (1.14.27), or ((1.12.282)) in chunks of `host_interleave_bytes` over the bank groups first, then the banks, ranks and channels, as a host memory controller interleaves consecutive lines. The technology's part record sets it (DDR5 256 B, the others page by page); `memory.controller.host_interleave_bytes` overrides. Page by page, a host stream's lines sit in one bank group: on DDR5 consecutive column commands then pay tCCD_L (tCCD_L_WR for writes) and a host write drain is one bank group's. Capacity is not enforced: a PE that touches more pages than its
units hold wraps around within them, as the address map did. Each PE
interface reports `ftPages`, the pages it first touched inside the ROI (pages
claimed during setup are not counted there).

**Under a guest kernel the kernel places the pages.** With `os: linux` the simulator claims no page. A host alone (no
device) gives the guest one memory node, the host's memory on its own controller. With a device the guest has
two memory nodes, node 0 the host's memory (with the guest CPUs) and node 1 the device's memory (without CPUs), and its
kernel puts each page on one of them (first touch by the touching CPU's node, `mbind`, `numactl`). A host access is
priced by the node its guest-physical address lands in. When the device is the host's memory, node 0 is the host's
share of the array, the lowest pages of every unit laid out by the host's interleave, and node 1 the rest of every
unit by the device's address map (frame f of the node in unit f / P1, P1 the unit's pages left after the host's
share, at its place in that unit's block); with a declared host memory node 0 is that memory and node 1 the whole
device, reached over the host-device link (its class's load/store latency, `power.link.load_store_ns`). A line of node 1 opens its own row in every chip of a lock-step rank (a
host line of node 0 is divided over the chips, as above). See [yaml_reference.md](yaml_reference.md#guest-operating-system-os-os_config)
and [guest/README.md](../guest/README.md#memory-nodes).

**Message passing: each rank's own copy of the program's data ((1.12.281)).** The ranks of a message-passing run are
threads of one process, so the program's own data -- its and its libraries' code, read-only data, data and bss, and
argv / envp / auxv at the top of the main stack -- exists once, and under first touch it lives with the element that
touched it first: every other rank's read of an argument string, a string literal or a library global crossed the
in-memory network to that element and queued there. With `workload.mpi_image_data: per_rank` (the default) a rank's
access to that data is placed in its own element's memory, at its offset in the object, as each process of a
multi-process program holds its own copy; the main thread's own accesses to its stack keep the stack rule.
`shared` keeps the single copy (the releases before). The data the kernels build (heap, their slots), the threads'
stacks and the MPI library's transport memory are placed as before; host cores are unaffected.

When multiple PEs are placed at a level and no explicit `pim.mapping` is
given, PEs are distributed **distant/strided** across that level's units -- each
PE local to its own evenly-spaced slice (e.g. 4 PEs over 512 banks land on banks
0, 128, 256, 384), never clustered at the front. This keeps per-PE working sets
disjoint and the load balanced; an explicit `pim.mapping` overrides it.

## Characterization cache warehouse

Expensive deterministic backend characterizations (NVSim's multi-minute design
search) are memoized in a central warehouse with `rw/ro/wo/off` modes and an
inspectable manifest: a technology is characterized once and reused by every
later run and sweep process. Details: [cache_warehouse.md](cache_warehouse.md).

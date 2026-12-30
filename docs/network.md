# Network Models

PIMID has exactly two NoC models (`noc.model`):

## `detailed` -- cycle-accurate Garnet (the default)

The full Garnet 3.0 engine (extracted from gem5): routers, virtual channels,
credit-based flow control, deadlock-free routing.

- **Synchronous NoC accounting, always.** Garnet batches drain inline at
  phase boundaries, so every access is charged the latency the model actually
  computes -- and, with the fixed thread order (1.12.123) and the fixed
  thread-MPI rank order (1.12.126), the same in every run. There is no
  approximate fast path inside `detailed`; if you need speed over cycle
  accounting, use `noc.model: analytical`.
- **No lost wakes in the MPI transport (since 1.0.8).** Up to 1.0.7 a multi-rank
  detailed-MPI simulation could hang in about 8% of runs: a rank stayed parked in a
  process-shared mutex acquisition on a free mutex (its futex wake was lost under
  syscall interception). The transport is now kernel-wait-free -- CAS spinlocks with
  `usleep` backoff for critical sections, polling with predicate recheck for
  empty/full/barrier waits -- so a wake cannot be lost; 120 consecutive runs of the
  formerly affected cells did not hang. `PIMID_MPI_TRACE=1` dumps per-rank transport
  wait events to /tmp for diagnosis.
- **One logical Garnet across MPI ranks.** All MPI ranks drive a single
  logical network; cross-rank packets (memory traffic and MPI message payloads
  alike) physically contend on shared links. There is no isolated per-rank
  network mode. Two realizations:
  - **exec / thread-MPI (the only exec-method MPI model, 1.8.3).** The N ranks
    are core-threads inside **one process** sharing **one in-process Garnet**
    directly (`sharedNoc() == null`) -- the same single-network machinery the
    OpenMP/device path uses, not the per-rank record log of the trace method.
  - **trace method (per-rank processes).** Ranks run as separate processes and
    drive one logical network via a launcher-owned shared record log: every
    rank publishes its network-traversing accesses `{src, dst, cycle}` and at
    its own phase drain replays the identical merged multi-rank stream through
    its local Garnet replica. A drain resets Garnet and replays a record
    window, so N replicas of the same merged stream are, in effect, one network. No
    barriers and no coordinator: ranks blocked in MPI, exited ranks, and
    pre-ROI ranks are exempt from the merge cut (deadlock-free by
    construction); if the shared log cannot be created or attached the run
    refuses to start.
  Records are stamped on the ROI-relative clock (the floor-free cross-rank
  axis); the message rendezvous (`send_time + contention_wait + NoC_latency`,
  1.3.1) is unchanged.
- **One timeline inside a process too (1.5.6).** Per-core cycle counters are
  private work clocks (an init-heavy thread runs far ahead of fresh workers),
  so single-process (OpenMP/device) batch records are stamped on the global
  phase clock with a deterministic intra-phase offset -- same-phase packets
  genuinely coexist in the replay. (`PIMID_NOC_DIAG_SPAN=1` prints per-drain
  batch spans for diagnosis.)

- **DRAM device networks are sparse placement-driven trees (1.5.3).** A DRAM
  device's internal datapath is a hierarchical distribution fabric, not a
  mesh. PIMID regenerates a CUSTOM tree per simulation from the PE placement
  (on the detailed model it is written as `/tmp/pimid_<tech>_pe<N>_<pid>.topo`,
  beside the run's zsim config, and removed when the run exits -- 1.12.2; it
  used to be written into the working directory and left there):
  only PE-hosting branches are materialized down to the placement level, and
  every empty region hangs one abstract endpoint at its maximal-empty-subtree
  root -- so an access to a non-PE region still travels the real tiered
  distance (same bank as a PE < other bank-group < other channel) while the
  region's device time comes from the aggregate DRAM model. The emitter and
  the runtime routing share one builder (`sparse_htree.h`), so endpoint ids
  cannot drift. Node count scales with PEs x tree depth, not device size:
  sparse placements simulate fast, and a fully-placed device grows the
  complete tree naturally. Accesses are priced purely by data location: an
  access to the PE's own unit traverses zero network hops and pays no network
  latency (1.5.5); everything else pays the Garnet-measured distance.
  Per-link latency/width derive from the technology's JEDEC organization
  (per-channel bandwidth x channel count from Ramulator2); per-technology
  bandwidth is modeled by NI-side flit count; tree routing uses up/down
  virtual-channel classes and is deadlock-free (validated drain-complete
  across packet counts, technologies, and traffic patterns).
- **Two-attachment nodes are links (1.12.231).** A node of the tree with exactly
  two attachments -- its parent and one router child, or its parent and one
  endpoint -- whose two links have the same width and the same clock (the
  ladder's own width and clock, before the 128-bit flit clamp) arbitrates
  nothing and changes nothing in the datapath, so it is not built as a
  router. The writer emits one link from the node below it to the first
  router above, its latency the sum of the links it replaces, marked `span`:
  its credits return in one cycle, since a link has no buffer of its own
  along the way. `lseg` lines (which Garnet skips) keep each replaced link's
  level, width and stack die, so the per-level link counts, the link service
  and the die crossings are those of the links the tree describes. A
  two-attachment node where the width or the clock changes is a converter and
  stays a router, and so do the root and every in-die fabric node; the
  `[htree] two-attachment nodes` line gives the counts per level.
  `noc.single_path_as_link: false` builds every node as a router. A `CUSTOM`
  file the user writes is built as written. The analytical model's tier walk
  applies the same rule: such a node adds the latency of the links it
  replaces and no router stages; converters, merges and branch routers keep
  theirs.
- **Each link moves its own level's data rate.** On the tree of a DRAM the
  link above a subarray, bank, bank group, chip, rank or channel moves
  width x data rate of that level: per network clock that is
  width x level clock / fabric clock bits, at most `noc.flit_size_bits`. A
  bank's link moves one column access (burst length x data pins) per column
  spacing inside a bank group (tCCD_L; DDR3: tCCD), the spacing the memory
  controller keeps, read from the simulated standard's timing; a bank group's
  link moves the same, because its banks share one column path. In GB/s:
  DDR3-1600 1.6, DDR4-2400 1.6, DDR5-4800 3.2, LPDDR5-6400 6.4, GDDR6 at
  14 Gb/s 18.7, HBM2 9.6, HBM3 12.8. For DDR4-2400 (fabric clock 1.2 GHz)
  that is 10.67 bits per clock; a chip's link moves 16, a rank's and a
  channel's 128 (64 pins, two transfers per clock). The run prints the rate;
  `noc.levels.bank` and `noc.levels.bank_group` (`link_width_bits`,
  `frequency_ghz`) replace it by width x clock. An element's own link is the port of the unit it sits
  at, so an element at a rank reads at the rank's rate; how fast the banks
  deliver is the memory controller's part. A link that stands in for several
  levels moves the rate of the slowest. The topology file lists the rates in a
  comment line, and the link-occupancy floor below uses the same ones.
- **Links at full rate (1.12.233).** On the tree the writer emits, every link
  carries its width per cycle when nothing contends for it. A flit is as wide
  as the narrowest link, and a wider link passes several flits per cycle
  (`noc.link_flits_per_cycle: auto`, the default since 1.14.32; with `1` every
  link passes one flit per cycle whatever its width). The
  buffer each link feeds holds the link's credit round trip per VC -- link
  latency + the receiving router's pipe stages + the credit latency + 1 (a
  network interface receives in one stage and, as a sender, reads its
  credits one cycle late) -- and never less than the network's depth (one
  full data packet). With `noc.vc_reuse: queue` (the default) rate limits come only
  from the flit count at the port width and from contention at the routers;
  with `credit` short packets can also wait for a free VC (see
  [Virtual-channel reuse](#virtual-channel-reuse)). The tree runs 4 VCs per
  vnet by default, 2 per up/down class, so a packet can follow the one ahead
  of it on a link before that one's tail has freed its VC downstream (with
  one VC per class back-to-back short packets ran at about 5/8 of the link
  rate); `noc.vcs_per_vnet` sets it. The topology file says so
  with a `buffers rtt` line. The same rule holds on every detailed fabric
  (see [Buffer depth](#buffer-depth)); an explicit `noc.buffers_per_vc`
  keeps that one depth on every link.
- **SRAM and NVM devices: local groups under the die (1.12.247).** At the
  `BANK` placement an SRAM, PCM, ReRAM, FeFET, SOT-MRAM or STT-MRAM device with no flat
  topology named is one die on which each processing element's interface and
  the banks of its slot form one local group on a local bus, and the groups
  hang on the die's router, the tree's root. The device has no bank-group,
  rank, channel or system tier: `memory.organization` is refused on it, and so
  is a placement at `BANK_GROUP`, `CHIP`, `RANK`, `CHANNEL` or `LOGIC_DIE`. An
  access inside the element's slot crosses its local bus in both models: the
  request and the reply each cost one device cycle plus their flits beyond
  the first at the bus width, and the element's controller books the bus in
  slots (1.12.257): the request takes the first free slot from its issue, the
  bank starts when the request has arrived (and is free), and the reply takes
  the first free slot from the bank's answer, so a long array access holds no
  bus. The bus is priced as a link at the group tier, with no router.
  An access to another element's slot, and every message between elements,
  crosses the die router. The local bus and the die links run at the device
  clock and carry the bank's access width (the 512-bit line the array model
  characterises the bank for); one crossing costs one device cycle. Both
  models build the same tree, so the rules above hold on it: each group is a
  link to the die router (one router in all), the die router is priced at
  its port count, links run at full rate with 4 VCs per vnet, and the fabric
  clock is the device clock. Until this release such a device ran a flat
  `MESH_2D` with one router per bank (256 for the 256-bank devices), on which
  an element's banks sat on different mesh nodes, and the analytical model
  priced a different shape (every bank in one group, and rank and channel
  tiers the device does not have). The `MAT` (`SUBBANK`) placement keeps the
  flat fabric.
- **Elements at mats: the analytical network (1.14.68).** It works on the fabric
  the detailed network builds there, the flat one (`MESH_2D` by default, one
  router per mat or subbank). An access costs its two messages over the routers
  and links between the two nodes, nothing in the element's own mat. A line is
  several flits (5 of 128 bits), and messages wait for each other at three
  places: where a node sends, where a node receives, and on a mesh on every link
  of the way (columns first, then rows). The messages are counted on the same
  routers and links, so the power model prices this fabric in both models. The
  array's own time is charged once, by the bank model.
  Until 1.14.68 the analytical model walked the tree of banks here and had no
  wait at a mat's port. It still does for message-passing programs. On a torus,
  ring, crossbar or fat tree only the waits at the nodes are modelled, not those
  on the links.
- **Elements at mats: first prices and barriers (1.14.69).** A detailed run
  charges an access whose way it has not measured yet what its two messages take
  on the idle flat fabric. The flags of a barrier or a launch between elements
  take the same fabric, in both network models. Until 1.14.68 both were priced
  over the tree of banks, which this placement does not have.
- **`memory.local_path` (1.12.258).** How an SRAM or NVM element reaches the
  banks of its own group, at the `BANK` placement. `bus` (the default) is the
  shared local bus above. `garnet` builds the group as a router instead: every
  bank of the group is its own network endpoint, the element's interface is
  its own port on the group's router, and the group routers hang on the die
  router. In the detailed model every access, inside the group included, is a
  request and a reply message on the network, and the bank starts when the
  request has arrived. The analytical model prices an access inside the group
  along the same path: the element's port into the router carries the
  requests and the router's port back to it the replies, one flit per cycle,
  each message costs the network interfaces, a router stage per router it
  crosses, a link per link between two routers and its flits beyond the
  first, and the bank
  starts when the request has arrived; an access to another group's bank is
  priced as any routed access. Every link of the die, a bank's link to its
  group router included, costs one device cycle and is the bank's access
  width wide, clamped at `noc.flit_size_bits` as every link is: with the
  default 128-bit flit a line reply is 5 flits on the router path against 2
  on the 512-bit local bus. The rules above hold (a bank leaf is a link,
  full rate, 4 VCs per vnet, the device clock as the fabric clock); a group
  router has a port per bank, one for the element and one to the die router
  (18 for a group of 16 banks), and the power model's router classes stop at
  16 ports, so it is priced as a 16-port router. `garnet_bus` (1.12.259) builds
  the same endpoints with each group's router a shared bus: one transfer per
  cycle over all its ports, granted in turn, in the tree's up/down VC classes
  and with the routers' pipe and buffer rules (the topology file's
  `bus <level>` line). The analytical model books the requests and the
  replies of an access inside the group on that one medium. The power model
  prices each group's bus as a bus, its wire and an arbiter over its ports
  (CACTI's matrix arbiter, charged per access), and the group's link to the
  die router as a link. The key is refused on a DRAM device, at the `MAT` /
  `SUBBANK` placement, and with a named flat `noc.topology`.
- **Posted writes: `memory.write_buffer_entries` (1.12.266).** On an SRAM or NVM
  device at the `BANK` placement each element's controller has a write
  buffer, 32 entries by default. A write to a bank of the element's own slot
  is acknowledged one cycle after the controller has taken it into the
  buffer, on every local path (`bus`, `garnet`, `garnet_bus`) and in both
  models: the write then travels the path and waits for its bank (the bus
  slots or the router ports are booked, the detailed model still sends its
  request and its ack). The banks serve reads first: a read is served
  ahead of the posted writes still waiting for its bank, which start after
  it; a write that has started is not interrupted. While more than 80% of
  the entries are taken, the oldest writes keep their place, a read waiting
  for them, until at most 80% would remain (the baseline PCM controller of
  PreSET, ISCA 2012). A read of a line a buffered write holds is answered
  by the controller from the buffer one cycle after its issue, with no path
  or bank access. An entry is free again when its write's ack would have
  reached the element; a write that finds every entry taken waits for the
  earliest of them. Fences and barriers do not wait for the buffer, as on
  Intel Optane DC persistent memory, whose fences wait for a store to reach
  the controller's write pending queue, not the media. A write to another
  element's slot is acknowledged by its bank, as before; the other
  elements' use of a bank (see [memory.md](memory.md)) also serves reads
  first. `0` keeps blocking writes. The run prints the depth on a
  `[hierarchy] ... element controllers: posted writes` line, and each
  element's statistics count its posted writes (`wbPosted`), those that
  found the buffer full (`wbFull`) and the cycles they waited for an entry
  (`wbFullCycles`).
- Flat topologies remain available for non-DRAM device memories, when named: `MESH_2D`
  (alias `MESH`), `TORUS_2D`, `RING`, `CROSSBAR`, `FAT_TREE`, `BUS`,
  `H_TREE`, `CUSTOM` (file-defined). Since 1.11.106 `noc.topology` accepts
  exactly this list, in any case, for every memory family, and refuses any
  other word at load (an SRAM/NVM device used to run an unknown word as a
  1 x N mesh with XY routing in silence); a DRAM device then applies its own
  rule, the tree or the in-die fabric below. The system network
  (`system.network.topology`) accepts `CROSSBAR`, `MESH_2D` (`MESH`),
  `TORUS_2D`, `RING`, `FAT_TREE` and `BUS`, upper-cased at load (so the
  printed `System Network:` line is upper-case). The host fabric is analytic:
  `ring` (default), `crossbar` or `bus` (below).
- **The in-die fabric (1.11.103).** A `MESH_2D`, `RING` or
  `CROSSBAR` named on a DRAM device is that fabric inside each die, over the
  die's organisations at the placement tier (the grid of a chip's bank
  groups x banks [x subarrays], `gridW x gridH` from the part record's
  counts). Every grid node is a router at the placement level with its own
  endpoint (the PE placed there, else an aggregated endpoint fronting that
  organisation); the die's exit to its chip router is node (0,0) (MESH,
  RING) or the hub (CROSSBAR); hops come from the grid positions (dimension
  order on a MESH, the shorter arc on a RING, node-hub-node on a CROSSBAR);
  links take the placement tier's ladder rung; leaving a die charges the
  tiers the grid replaced, as the tree would. The chip, rank and channel
  tiers above the die keep the tree. The per-access walk, the analytical
  census (mean cost, mean links, hotspot) and McPAT's router census (every
  grid node and hub is a priced switch at the placement tier) take the same
  path. The detailed model runs the CROSSBAR and refuses a MESH or RING it
  cannot route deadlock-free by TABLE; the analytical model prices all three.
  Since 1.12.143, on the analytical model the fabric's energy
  follows the same walk: the grid tier's switches are priced as routers (not
  as a shared bus); the die's node links (MESH/RING node-node, CROSSBAR
  node-hub) are one link instance priced from the node-link traversals the
  walk counts, at the built link count and the mean node-link length (each
  built link's Manhattan distance in node pitches, pitch = sqrt(die area /
  nodes per die); a CROSSBAR spoke runs to the hub at the die centre); and
  the die's exit -- one up-link per gridded die at the grid tier and at every
  tier the grid replaced, as the timing charges it -- is priced on the tree's
  links. Until then the node links rode a bus priced alike for all three
  fabrics, and the exits above the grid tier were reported as not priced.
  The same release makes the per-access walk reach the die: a target unit on
  a gridded die is looked up by the chip and every component below it (its
  grid node), where the lookup used to stop at the first tier the grid
  replaced, find no endpoint and fall back to the arithmetic ladder -- so the
  analytical timing never crossed the die fabric and MESH_2D, RING and
  CROSSBAR ran identically.
- **NoC energy (1.11.92).** McPAT charges one router access per flit per
  router crossed. The network counts true flits (ceil(message bits / source
  port width), 5 for a 576-bit data message on a 128-bit port) and routers
  crossed (links + 1 per packet); `Total hops` stays the link count, the
  latency input. On the detailed DRAM tree each level's accesses are
  measured: the Garnet routers' own crossbar counters, attributed to levels
  by the `rlevel` lines the tree builder writes into the `.topo` file, then
  re-cut at the level's own datapath width from the sourced ladder. The
  analytical NoC counts the same quantities from its tier walk. A stats file
  without per-level counts falls back to the old preset split and the
  `[NoC] level` line says `PRESET`; a run with fabric traffic and no count at
  all, or a detailed run with no stats file, is refused (exit 3). Levels with
  no branch router and no endpoint price no router (their links are priced,
  see [power.md](power.md)). Since 1.12.150 a flat
  fabric Garnet built (an SRAM/NVM device's `MESH_2D`, say) is priced as that
  fabric -- every router it built, from its measured crossbar flits, and on a
  `MESH_2D` its links -- and the router model is calibrated per shape on
  published routers (see [power.md](power.md)). Such a fabric's nodes are the
  device's units (shared I/O): an element sits at its home unit's node, an
  access goes to the node of the unit it reads, and a message between elements
  runs between their home nodes ((1.12.246); they used to take the hierarchy
  tree's endpoint ids, which put every bank without an element on one node).
- **A link serves one flit of its width per cycle (1.12.171).** On the detailed
  model's DRAM tree the network counts, per up-link, the cycles of service the
  ROI's packets put on it (ceil(message bits / bits per network clock) each,
  at the rate of the link's level; the topology file carries it as
  `rlinkw`). When the busiest link needs more time than the PEs' own ends, the
  run time closes at that link's service time (the link was the bottleneck) and
  the run prints a line saying so; the link duty is taken over a window of at
  least that service time, so it stays within 1. In a thread-MPI
  co-simulation, records stamped after the ROI window closed are neither
  replayed nor counted.

## `analytical` -- closed form

Per-access effective latency:

```
t_eff = max( (L + W_q) / M ,  P * D / c )
```

- `L` -- unloaded latency: hop-count round trip + serialization + memory access.
  For DRAM the per-hop link latency derives from the technology's
  **per-channel** bandwidth (the DQ datapath one access actually traverses),
  hop-normalized to the per-channel subtree depth; aggregate multi-channel
  bandwidth enters through the floor term instead.
- `W_q` -- M/D/1 queuing contention at the bottleneck channel, computed from
  the aggregate injection rate spread over the topology's channels
- `M` -- memory-level-parallelism intensity (`noc.mlp`, at least 1; omitted, 1:
  `alu_core` and `in_order_core` have one access outstanding, and `ooo_core`
  overlaps its accesses itself)
- `P * D / c` -- aggregate-bandwidth floor: P PEs sharing c channels of
  deterministic service time D

`M = 1` degenerates to a fully serial latency model; large `M` approaches the
bandwidth roofline.
Runs at analytical speed (~seconds) -- use it for large design-space sweeps,
and `detailed` for ground truth.

## Thread-MPI per-access pricing (measured feedback, 1.9.0)

For thread-MPI under `detailed` Garnet, per-access memory latency is priced
from **measured** Garnet congestion, not from the analytical closed form.
Ranks share one in-process Garnet (above), so an access can be charged the
contention the replay actually observed. The feedback is **epoch-frozen**
rather than read live:

- Garnet congestion is sampled once per N-phase **epoch** on the per-core
  ROI-relative axis; ROI-gated recording, single-actor complete-bucket folds.
  An access in epoch `k` prices each of its two messages at **its own
  source-destination pair's** frozen latency of its class, read from the
  newest epoch that is wholly folded, `min(k-2, last folded epoch)` -- a keyed
  table lookup, never a live rolling scalar. Each pair's value is its mean
  over the last 8 folded epochs (`noc.mpi_pair_window_epochs`); a pair with no sample
  there takes the ladder cost of its distance on the built tree. The trace method's
  per-rank-process shared record log keeps the epoch's mean over all
  messages, read at `k-1`.
- Until 1.12.237 an access was priced at the epoch's mean over every replayed
  message, read at epoch `k-2` only. The mean gave every rank the same cost per
  access, so ranks running the same code could fall into step and inject in
  bursts; and a rank running ahead of the slowest one read an epoch not yet
  folded and fell to the static average. Which of the two happened depended on
  the guest's memory layout.
- This replaces a live per-drain EWMA read, which depended on how many drains
  a rank had blended and was read-depth inflated. On the epoch-mean model the
  frozen level sat **+5-12% above the analytical floor**.
- Since 1.12.18 single-process runs (serial, OpenMP, co-simulation OpenMP) use the
  same mechanism: per-core ROI-relative stamps, the consistent cut, and an
  epoch-frozen per-pair table read at epoch `k-2`
  (`simulation.det_epoch_phases`, one phase by default since 1.12.187; see
  the YAML reference).

**Escape hatch.** `PIMID_MPI_ANALYTICAL_PRICING=1` forces the old analytical
override (the topology-pure, load-independent `2 * nocAvgOneWayLatency`) for
A/B comparison. It is no longer the default MPI model.

## Host fabric and the host<->device bridge (co-simulation)

In a co-simulation the device H-tree above is joined to a **host fabric**
by a **bridge**. The two are priced separately and traffic is charged to
exactly one of them:

- **Device H-tree** prices every device-PE memory access (as above).
- **Host fabric** (`system.hosts[].noc`, default `ring` / `analytical`)
  prices host-core loads/stores. A 1-core host has no fabric (core -> caches
  -> MC direct). A multi-core host runs the topology it names (1.12.23):
  `ring` (default; the published Nehalem-EX ring, one stop per core and per
  host memory controller, 1 cycle per stop), `crossbar` (one hop,
  `hop_cycles`, core clock) or `bus`; any other word is refused (rc 1). Port
  contention is priced by the host memory controller (the replayed Ramulator2 controller since 1.12.18; the M/D/1 queue with `system.hosts[].memory.dram_replay: false`), so the fabric
  stays analytic: no host Garnet is instantiated, and a `noc.model` other
  than `analytical` is accepted with a warning. The same topology is priced
  in McPAT from the data messages and hops it measured
  (`power.models.host_noc`, 1.12.19; see [power.md](power.md)). Host
  memory bandwidth comes from the replayed Ramulator2 controller (since
  1.12.18; with `system.hosts[].memory.dram_replay: false`, a single
  aggregate M/D/1 queue at per-channel x channels GB/s), so one DDR5
  channel saturates under many host cores while HBM3's wide aggregate does
  not.
- **Bridge** (`system.bridge`, two-layer `protocol` x `phy`) prices only the
  host<->device boundary traffic -- launch cmd/ack, Case-1 coherence flush,
  Case-2 DMA. A crossing costs `phy_latency + protocol_overhead +
  ceil(bytes / aggregate_bytes_per_cycle)`. Neither fabric's ordinary traffic
  crosses it. Defaults derive from the device memory tech; the per-tech table
  and illegal-combo rules are in [cosim.md](cosim.md).

## Synthetic traffic mode

`--method synthetic` injects parametric traffic directly into Garnet -- no
workload or QEMU needed:

```yaml
synthetic:
  pattern: uniform        # uniform, bit-complement, tornado, neighbor,
                          # transpose, bit-reverse, bit-rotation, shuffle,
                          # memory-directed (PE -> memory-node hotspot)
  injection_rate: 0.1     # or injection_rate_min/max/step for a sweep
  packets: 10000
  warmup: 1000
  power: true             # default: follows power.enabled / --power / --no-power
```

Reports total cycles, average latency, and throughput per injection rate.

The pattern aliases `bitcomp`, `bitrev`, `bitrot` and `memdir` are accepted;
any other `pattern` is refused at load (1.11.106; it used to run `uniform`
with a warning). Defaults: 0.1 flits/node/cycle, 10000 packets, 1000 warmup
packets. A sweep runs when `injection_rate_min` and `injection_rate_max` are
both given with 0 < min < max (`injection_rate_step` defaults to 0.02).
`power` (bool) turns power analysis on or off for the synthetic run; absent,
it follows `power.enabled` and the `--power` / `--no-power` flags.

### Scheduled transfers

`synthetic.pattern: schedule` sends the transfers of a file (`synthetic.schedule_file`) through the detailed network, phase by phase.
It times a collective, or any fixed communication plan, on a given network: no element computes, no bank is accessed, no host runs.

```
phase ring_step0 15      # a phase, with an optional fixed time in ns that adds to its own
send 0 1 4096            # source endpoint, destination endpoint, bytes (a multiple of 64)
send 1 2 4096
phase ring_step1
send 0 1 4096
```

A line `endpoints_per_rank <n>` before the first phase says which rank an endpoint belongs to (endpoints 0 to n-1 are rank 0, and so on).
Each message is then read data of its source's rank for a DRAM bus on its way, which spaces bursts of different ranks and stops for
refresh (a `bus` level of the topology file). Without it a bus passes the messages without those rules.

All transfers of a phase start together. The next phase starts when the last message of the phase has arrived. A message carries 64
bytes and no header; a source with several transfers sends their messages in turn. The run prints each phase's network time, the total
with the fixed times, and whether every source-destination pair received its bytes; it ends with an error when one did not. The network is
`noc.topology`, with `noc.topology_file` for `CUSTOM`. Power is not priced for this pattern.

## Per-level and bridge overrides

When PEs sit deep inside a DRAM device (`placement: BANK` or `SUBARRAY`),
memory traffic does not cross one flat network -- it climbs a hierarchy:

```
subarray -> bank -> bank_group -> chip -> rank -> channel -> system
```

Each rung is physically different silicon: a subarray's local wiring, the
bank I/O, the shared channel DQ bus. Real DRAM datapaths are asymmetric --
wide and parallel near the arrays, narrow and shared toward the channel.
PIMID exposes that structure through two override mechanisms. If you never
touch them, the per-technology JEDEC-based defaults apply; they exist for
expert tuning and design-space exploration.

### Level overrides (`noc.levels.<level>`)

Give any hierarchy level its own network parameters instead of the global
`noc.*` settings. Valid level names: `subarray`, `bank`, `bank_group`,
`chip`, `rank`, `channel`, `system`.

```yaml
system:
  devices:
    - name: device
      noc:
        model: detailed            # global default
        levels:
          bank:
            model: simple          # this level: per-level analytical path
            link_width_bits: 64    # narrow bank I/O
            frequency_ghz: 2.4
          chip:
            model: detailed        # this level: full Garnet
            virtual_channels_per_vn: 8
```

Per-level knobs include `model`, `topology`, `link_width_bits`,
`frequency_ghz`, `latency_cycles`, `router_bypass`, `virtual_networks`,
`virtual_channels_per_vn`, and input/output buffer depths. A router's timing
is not a per-level YAML setting: it is the router's pipeline stages (see
[Router pipeline stages](#router-pipeline-stages)); `router_latency` and
`router_pipeline` under `noc.levels`, `noc.bridges` or `noc.gateways` are
refused at load.

### Bridge overrides (`noc.bridges.<boundary>`)

The boundaries between adjacent levels are modeled as bridges -- the
mux/TSV/bus transition points where the datapath changes width and clock.
Valid boundary names: `subarray_bank`, `bank_bankgroup`, `bankgroup_chip`,
`chip_rank`, `rank_channel`, `channel_system`.

```yaml
system:
  devices:
    - name: device
      noc:
        bridges:
          bank_bankgroup:
            lower_width_bits: 64   # bank side of the crossing
            upper_width_bits: 8    # serialized toward the bank group
            latency_ns: 1.0
          chip_rank:
            model: detailed
```

A bridge override is the natural place to model serialization chokepoints
(e.g. a wide internal prefetch funneling into a narrow external bus) without
touching either adjacent level.

### Router pipeline stages

A router's timing is one number: its pipeline stages, the cycles a flit
spends in it (Garnet's router latency, `Router::get_pipe_stages()`).

- `noc.router_pipe_stages` (default 1) sets every router of the device
  network: the detailed network's routers on every topology (the generated
  DRAM tree, `H_TREE`, `MESH_2D` and the rest, and a `CUSTOM` file), the
  per-hop router term of the analytical model, and the router stages the
  power model prices. The analytical DRAM hierarchy charges the same count at
  every level.
- A stage lasts one cycle of the router's own clock: its level's
  `noc.levels.<level>.frequency_ghz`, else the memory technology's clock. With
  `router_bypass` on (the default), a router at a single-hop level (a bus or
  crossbar, or a single node) takes one stage fewer when it has more than one.
  The analytical hierarchy has always charged a router this way. The
  generated DRAM tree runs at the fabric clock (below), so it gives each
  level's routers their stages times the fabric clock over the level's clock,
  rounded up, and never less than one fabric cycle per stage. The two models
  then charge a router the same time to within one fabric cycle.
- Per level, a topology file can set a level's routers with a
  `pipe <level> <stages>` line (below), in network cycles. The generated DRAM
  tree writes one for each level whose routers come out at a number other than
  `noc.router_pipe_stages` (none when no level is slower than half the fabric
  clock and no stage is bypassed), and prints the levels it set. A
  hand-written file runs as written: every stage one network cycle, no bypass.
- `system.network.router_pipe_stages` (default 1) is the same setting for
  the host system network, which has no topology file.
- `noc.router_latency` and `system.network.router_latency` are the old
  names, read as aliases with a NOTE; giving a key under both names is
  refused.

The per-level and bridge `router_latency` / `router_pipeline` YAML keys are
gone. The pipeline names they took (`full`, `reduced`, `simple`, `minimal`,
for 4, 3, 2 and 1 stages) never reached a latency: no model read them, so a
configuration that set one ran exactly as without it. A per-level
`router_latency` set the analytical hierarchy's router cycles at that level;
that is now the level's `pipe` line on the detailed network, and the global
stage count on the analytical one. A bridge's crossing keeps its own
`latency_ns` / `latency_cycles`: in the tree a bridge is the link between a
level's router and its parent, which has no pipeline.

### Fabric clock (`noc.fabric_clock_mhz`)

The generated DRAM tree's network runs in its own clock domain, the fabric
clock. A DRAM datapath runs at the memory's clocks (about 0.8 to 14 GHz), much
faster than a PE clock, and a link or router stage charged as one PE cycle
would cost several times its real time.

- The default fabric clock is the fastest inner level clock of the memory's
  hierarchy (subarray, bank, and bank group where the part has bank groups):
  DDR3 0.8 GHz, DDR4 1.2 GHz,
  DDR5-3200 1.6 GHz, LPDDR5 0.8 GHz, GDDR6 1.75 GHz, HBM2 1.2 GHz, HBM3
  1.6 GHz. `noc.fabric_clock_mhz` sets it.
- A link costs the fixed latency the analytical hierarchy charges one crossing
  of a level (the level's `latency_cycles` at its clock), for the level of the
  router it enters going up: an endpoint's link its router's level, a
  router's up-link its parent's level. A link standing in for nodes that are
  not routers costs the sum of the links it replaces. The time is converted to
  fabric cycles and rounded up, at least one cycle per link. The file's header
  prints the fabric clock and the per-level link cycles.
- A router stage lasts one cycle of its level's clock, converted to fabric
  cycles the same way (above).
- The records the network replays are stamped in device cycles. An injection
  goes to the first fabric edge at or after its time, and a measured latency
  goes back to device cycles rounded up. Both conversions are exact integer
  arithmetic, made per record and per packet, so nothing drifts across
  phases.
- Bandwidth does not depend on the fabric clock's choice: a link moves its
  level's data rate, counted in bits per fabric cycle. The link service the run
  time is floored at is counted in fabric cycles and converted to device
  cycles.
- The power model prices the network at the fabric clock, and its link and
  router duty are counted against fabric cycles.
- Every other detailed topology (`MESH_2D`, `H_TREE`, a hand-written `CUSTOM`
  file and the rest) and the host system network run at the device clock, as
  before.

### Topology file (`noc.topology_file`)

A `CUSTOM` topology is read from a text file, one entry per line; `#`
starts a comment. Ids are 0-based. A DRAM device writes its own file (the
generated tree above); a hand-written file is used as written.

A file of your own runs on an SRAM, PCM, ReRAM, FeFET, SOT-MRAM or STT-MRAM device with
`noc.topology: CUSTOM` and `noc.model: detailed`, and in synthetic mode with a
schedule. Since 1.14.33 a run that names a file anywhere else stops with a
message (rc 2): on a DRAM device, whose network is always the generated tree,
with the analytical model, and with a topology other than `CUSTOM`. So does
`CUSTOM` without a file on a device that has no generated tree. Earlier
releases ignored the file in these cases and ran another network.

| Line | Fields | Meaning |
|------|--------|---------|
| `routers <N>` | count | The routers, ids `0 .. N-1`. Required. Router 0 is the root when the links form a tree. |
| `endpoints <M>` | count | The endpoints (network interfaces), ids `0 .. M-1`. Absent: one per router. |
| `ext <ep> <router> [latency] [width] [span]` | latency cycles (`-1` or absent: `noc.link_latency`), width bits (`0` or absent: `noc.flit_size_bits`), `span` as for `int` | Endpoint `ep`'s link to its router. The endpoint cuts a message into flits of this width. |
| `int <src> <dst> [weight] [latency] [width] [span]` | weight (default 1, the routing cost), latency, width as for `ext`; `span`: the link stands in for nodes that are not routers (written by the DRAM-tree writer, after the latency and width) | One direction of a router-to-router link; give both directions for a two-way link. The link carries one flit per cycle, or `floor(width / flit width)` with `linkrate auto`, and returns credits over its own latency; a `span` link returns them in one cycle. |
| `... rate <bits>` | bits per network cycle, a decimal number above 0, as the last field of an `ext` line (both directions) or an `int` line | The link moves this many bits per cycle: a flit of F bits holds it for F / rate cycles (the fraction carries over to the next flit) and arrives after that time plus the link's latency. Detailed network only. With `linkrate auto` the link counts with the largest power of two not above its rate when the flit width is chosen, and passes as many flits per cycle as its rate gives, to the fraction. Refused together with a bus that books its bursts ahead (`noc.det_bus_lane_state`). A line without it: one flit per cycle, or what `linkrate auto` gives. The DRAM-tree writer uses it for a bank's and a bank group's links where their rate is no whole number of bits per cycle. |
| `linkrate <auto or 1>` | `1` when the line is absent | `auto`: a flit is as wide as the file's narrowest link, and a link passes `floor(width / flit width)` flits per cycle. `1`: every link passes one flit per cycle whatever its width. Written by the DRAM-tree writer from `noc.link_flits_per_cycle` (`auto` by default since 1.14.32); a file of your own keeps `1` unless it has the line. |
| `buffers rtt` | - | Every link's receiving buffer per virtual channel holds the link's credit round trip (link latency + the receiving router's pipeline stages + credit latency + 1), so an uncontended link carries its full rate. Written by the DRAM-tree writer unless `noc.buffers_per_vc` is given. A file without it follows the network's rule all the same ([Buffer depth](#buffer-depth)). |
| `rlevel <router> <level> [branch]` | level `0` subarray, `1` bank, `2` bank group, `3` chip, `4` rank, `5` channel, `6` system; branch `1` = two or more router children | The hierarchy level of a router: what `pipe` lines and the per-level traffic counts are keyed by. |
| `rlinkw <router> <bits>` | width bits | The width of a router's link to its parent, for the link-occupancy floor and the link power. |
| `rdie <router> <die>` | core die | The stacked die a chip-slot router sits on (HBM), for the die crossings. |
| `lseg <r\|e> <id> <level> <bits> <die> <parent level>` | written by the DRAM-tree writer | Accounting only: the links a `span` link replaced (their level, width, die and parent level), for the per-level traffic and link pricing. Garnet ignores it. |
| `pipe <level> <stages>` | level as for `rlevel`, stages >= 1 | Every router the `rlevel` lines put at that level runs `stages` pipeline stages instead of `noc.router_pipe_stages`. A level no router sits at, a second line for a level, or stages below 1 are refused. |

When the links form a tree, the routers route up to the common ancestor and
down, with separate virtual-channel classes for the two phases
(deadlock-free); any other graph is routed by shortest path. A small
two-level tree with its leaves at the bank level, three stages there:

```
routers 3
endpoints 2
int 0 1 1 1 128
int 1 0 1 1 128
int 0 2 1 1 128
int 2 0 1 1 128
ext 0 1 1 128
ext 1 2 1 128
rlevel 0 6 1
rlevel 1 1 0
rlevel 2 1 0
pipe 1 3
```

A packet between the two endpoints crosses routers 1, 0 and 2: 3 + 1 + 3
router cycles, plus the four links.

### Closed-loop replay

`simulation.det_closed_loop: true` (the default since 1.14.27) replays the detailed
network's traffic as the PEs issue it. With `false`, a phase's packets are
injected at their recorded times, which carry the latencies charged before, so
under load the measured latency follows the charged one with a lag. With `true`,
an access enters the network when the access it waited for has returned, plus
the PE's own time between the two, and the network runs on from phase to phase.

An access is charged at once, and its replay comes at the next phase barrier:

- **The charge.** The path's unloaded latency (the lowest any message of the
  same path length and class has measured), the memory's own time, and half of
  the wait beyond them that the PE's last replayed accesses met. A wait longer
  than half a phase counts in full only when the one before it was as long.
  On a DRAM device reads and stores are measured and charged apart (since
  1.14.53): a read waits for its line, a store only until the controller has
  taken it into its write queue. That is one cycle, and longer when the queue
  is full.
- **The settlement.** At each phase barrier a PE's clock moves by what the
  replay says it is behind: the actual minus the recorded issue time of its
  last access, or, when its accesses still wait in the replay, the replay's
  time minus the recorded time of the oldest of them. A PE that was charged too
  much gets it back from its next charges. What is still open at the end of
  the region moves the reported run time. An access recorded behind the
  replay's clock is issued at that clock, and a PE's first access starts with
  the typical delay of the others. What the memory's own settlement has charged
  the PE since that access was recorded counts against such a delay, at a phase
  barrier (since 1.14.57) and at the end of the region (since 1.14.58).
  On an out-of-order core a delay moves everything it still waits for (since
  1.14.59).

With `noc.model: analytical` no network is replayed, but the banks of an SRAM or
non-volatile memory are (at banks since 1.14.45, at mats since 1.14.64): the same loop, charge and settlement, with
each message arriving after the time the analytical model gives its path.

**Trips between caches.** An element with caches pays one round trip over the
in-memory network for each miss: to the shared second-level cache, and from
there to the memory. Both networks price these trips once, at the start, on an
idle network, so they never wait in a queue. On the default tree the trip adds
the cycles of every router and link on the way, as built for this memory, and
the cache line's length on the narrowest link. On the other topologies it
counts one router more than the links between routers, and the line's length on
the configured link width. Since 1.14.46 the analytical network charges the
same trip as the detailed one. `[GarnetNetwork] cache trips: priced on the
built die tree` in the log says that the tree is in use.

The half is a chosen value. The wait is known only after the phase it was
measured in, so a full charge is too high when the load falls, and a PE that
reaches a barrier of the program late delays all the others, which nothing
gives back. With no charge for the wait the PEs' clocks run far ahead of the
replay, and some loaded cases come out too fast.

On a device whose DRAM is replayed, the DRAM controller's replay runs inside
this loop, on the same clock. An access reaches the controller when the network
has delivered its request, and its reply leaves when the controller is done
with it, so bank conflicts, refresh and the turns between reads and writes are
the controller's own. A store holds its PE until the controller has taken it
into its write queue. The accesses of a PE to its own bank do not cross the
network; they reach the controller at their recorded times.

Programs on message passing do not run the controller in the loop yet. There a
bank serves one access after the other, each for the mean time the controller
measured for that PE unit, reads and writes apart, and waiting reads first. The
mean does not follow the order the controller chooses: with reads and writes
mixed on loaded banks the rate differs by up to 9 % from the controller's.

**Measured accuracy.** 35 synthetic runs on OpenMP devices (reads on DDR4, DDR5
and HBM3 with shared buses and with routers, the flat topologies, and programs
with barriers) were compared with a separate driver. The driver issues the same
accesses into the same network code and moves every PE by what each access
really took; it serves each DRAM access in one fixed time. In the closed loop, the run
time was within 5 % of the driver's in 30 of the 35 runs (median 3.5 %, largest
10.0 %). Without it, 6 runs were (median 34 %, largest 200 %). The five runs
outside 5 % all use router networks.

An access is replayed in its PE's own order. The replay does not know the
program's barriers: a PE's wait there is taken from its recorded time.

### Virtual-channel reuse

A packet holds one virtual channel (VC) of a link. `noc.vc_reuse` sets when
the sender may give that VC to the next packet:

- `credit` (earlier releases): when the credit of the packet's tail has come back.
  The receiver's VC then never holds two packets, and a link carries at most
  (VCs of the packet's class) x (flits per packet) in one credit round trip,
  whatever the buffer depth. On the generated DRAM tree, with 4 VCs (2 per
  up/down class) and replies of 2 or 3 flits, this limit is below the link
  rate on links into one busy chip.
- `queue` (the default since 1.14.27): when the tail has been sent and the receiver's VC has a free
  buffer. Packets queue in the VC in order, and each is routed when it
  reaches the front. The up/down classes and the orders of the flat
  topologies are kept, so the networks stay free of deadlock.

Both use the same VCs and buffers, and the power model prices them the same.

### Buffer depth

Every detailed fabric sizes the buffer each link feeds, per virtual channel, at
the link's credit round trip: link latency + the receiving router's pipeline
stages + the credit latency + 1. A network interface receives in one stage and,
as a sender, reads its credits one cycle late. The depth is never below one
data packet. Behind a link that passes several flits per cycle the buffer holds
that many flits for each cycle of the round trip, up to one data packet. An
uncontended link then carries its full rate, and rate limits come only from the flit count at the port width and from contention.
This holds on the generated DRAM tree, `MESH_2D`, `TORUS_2D`, `RING`,
`CROSSBAR`, `FAT_TREE`, `BUS`, `H_TREE`, a hand-written `CUSTOM` file (built
as written; only its buffers follow the rule), the detailed host network and
the synthetic mode.

An explicit depth wins:
- `noc.buffers_per_vc` sets every buffer of the device network, as given:
  Garnet's wormhole flow control needs no whole packet per virtual channel.
  Earlier releases raised it to one data packet.
- `noc.levels.<level>.input_buffer_depth` sets the input buffers of the
  routers at that level, and `output_buffer_depth` the buffers fed by the
  links leaving that level's routers (the input setting wins where both apply).
  Levels are the tree's levels, or a `CUSTOM` file's `rlevel` levels; a
  topology without levels ignores them. A per-level depth is used as given,
  also where it is below `noc.buffers_per_vc`. The analytical DRAM hierarchy
  reads the same keys, as before.
- `system.network.input_buffer_depth` sets every buffer of the detailed host
  network. Its routers run 4 virtual channels per vnet by default, as the DRAM
  tree (`system.network.virtual_channels_per_vn`, which also sets the simple
  model's queueing capacity).

To run the depths of an earlier release, give the depth that release built:
one data packet, or `noc.buffers_per_vc` where that was larger. With the
default 576-bit messages and 128-bit flits that is `noc.buffers_per_vc: 5` on
every device topology and in the synthetic mode, and
`system.network.input_buffer_depth: 4` on the detailed host network; earlier
releases also ran `noc.vcs_per_vnet: 2` on the generated DRAM tree and
`system.network.virtual_channels_per_vn: 1` on the host network.

### When to use which

- **Sweep a single bottleneck** -- override one bridge (e.g. shrink
  `bank_bankgroup` width) and watch the bandwidth knee move.
- **Mixed fidelity** -- keep the contended level on `detailed` Garnet and let
  quiet levels run the cheap per-level analytical path.
- **What-if datapaths** -- give a level a non-default topology or clock to
  model a hypothetical device organization.

The complete key list with defaults is in
[yaml_reference.md](yaml_reference.md) (sections "Per-Level Overrides" and
"Bridge Overrides").

## Shared buses in the in-memory network (`noc.levels_from_part`, 1.14.21)

By default every level of the in-memory network is a router. With `noc.levels_from_part: true` the levels where the DRAM
standard has a shared medium become **buses**: the bank group's local I/O (shared by its banks), the chip's global I/O (shared
by its bank groups), the DQ bus of a channel (shared by its ranks), and an HBM channel's data bus (one per pseudo-channel).
A run's `noc.levels.<level>.kind: bus|router` overrides the part record per level (a `bus` alone also turns the option on for
that level). Nothing here is active at the default: every existing run is unchanged.

**Where the levels come from.** Each part record (`params/dram/<tech>.yaml`) may carry a `network:` block:

```yaml
network:
  read_command: RD              # the standard's column commands
  write_command: WR
  levels:
    bank_group:
      kind: bus                 # bus | router
      ramulator_level: bankgroup    # the level of the standard's timing table whose column-to-column rules the bus carries
      rank_switch_level: rank       # optional: the level whose sibling rules apply between two ranks (the rank-to-rank switch)
      lanes_level: pseudochannel    # optional: the nodes of this level in one parent are independent copies of the bus
      source: "JESD79-5D: tCCD_L ..."
  attachment: { chip: rank, rank: rank, channel: channel }   # the standard's level an element at that tier owns
```

The timing is never written in the simulator: the run reads, from the live timing table of the record's `timing_preset`, the
largest start-to-start spacing between two column commands at the named level (read-read, write-write, read-write,
write-read) and, for the rank switch, the sibling constraints. The run prints one `[bus] level ...` line per level above the
element: its kind and where that came from (part record key or the run's `kind`), the four spacings in clocks, the rank-switch
spacings, the lanes, the burst (nBL clocks, the time it occupies the bus, the channel width), tCK, the `timing_preset` and the
standard level used.

**What the printed spacings are.** They are spacings between the *starts of two data bursts* on the bus, in clocks. The
standard's table gives command-to-command spacings; a read's data follows its command by CL and a write's by CWL, so a
read-then-write pair has its bursts `table - (CL - CWL)` apart and a write-then-read pair `table + (CL - CWL)` (never less than
zero), and every spacing is at least the burst itself (nBL). Between two ranks the data bus needs the burst plus the switch time
(tRTRS, `nCS`): `nBL + nCS` for any pair with a read, `nBL` for two writes (one driver). In command time these are the JEDEC
formulas: write-to-read across ranks `CWL + BL/2 + tRTRS - CL`, read-to-write `CL + BL/2 + tRTRS - CWL`. The `[bus]` line prints
the inputs of these formulas (CL, CWL, nBL, nCS), and the line shows both the table's command values and the burst values they
became. The analytical calendar keeps these spacings and the burst times in 1/1024 of a device cycle, so a burst of 4 ck =
2.5 ns is 2.5 cycles and the bus's capacity is the standard's (HBM3 400 per us, DDR5 tCCD_S 300 per us, tCCD_L 200 per us), not
the capacity of whole-cycle spacings (333, 250); the report prints its totals in cycles.

**What a bus does.** One data burst (a read's reply, a write's request) at a time per bus (per lane):
- *Column rate:* a burst starts at least `tCCD` after the previous one of the same kind (`tCCD_L` on a bank group's bus,
  `tCCD_S` on the chip's and channel's); *half-duplex:* a read after a write waits the write-to-read spacing, a write after a read
  the read-to-write spacing; *rank switch:* two bursts from different ranks are at least the rank-to-rank spacing apart.
  Control messages (a read's request, a write's ack) are not held.
- *Occupancy:* a burst occupies the bus for the record's burst time (nBL x tCK), and no burst starts inside the previous one.
  In the analytical model that is exactly the calendar's slot. In the detailed model the bus's links carry the width below.
- *Bursts per line* (1.14.23, `noc.bus_line_bursts`, default `auto`): a message carries one 64 B line, and a bus whose burst
  is narrower than the line carries it as ceil(line / burst) bursts, each at the column rate. On DDR4 x8 a PE's line is 8
  bursts of 8 B on its chip's bank-group bus and on its chip's I/O (8 x tCCD_L = 40 ns on one bank group), and 1 burst on
  the 512-bit channel. The burst is the level's width in force (the part record's `network.levels.<level>.width_bits`, or
  the run's `link_width_bits`); inside a chip a wider `pim.mc.chip_internal_width_bits` widens it, so `512` makes a line one
  burst again. At a placement above the chip a line spreads over the rank's chips in lock step, so each chip's bus carries
  its share (one burst on DDR4 x8 at `RANK`). The detailed arbiter holds every flit that starts a burst and keeps the bus
  until the line's last one; the analytical calendar spaces a line by all its bursts. A line's own later bursts add no
  latency: each crosses the bus while the bank reads the next column, and the DRAM replay already times the line's column
  reads; they add occupancy, which the next lines wait for. `one` books one burst per message whatever its size, as before
  1.14.23. The run prints the bursts per level in its `[bus] data bursts per 64-B line message` line.
- *Order of service:* a bus does **not** serve first come, first served, in either model. The detailed arbiter grants one flit
  that starts a burst per cycle, round-robin over its input ports, and holds the first flit of a burst until the spacing allows
  it; a burst of another port that is allowed goes first. A flit that starts no burst (a read's request, a write's
  acknowledgement, a line message's head flit) does not take the bus's cycle, and in a port a burst that may start goes before
  it (1.14.0, `noc.det_bus_data_first`, default `true`). `false` grants one flit of any kind per cycle, round-robin over the
  ports and a port's virtual channels, as 1.14.24: there a port's turn could go to a head flit while a burst waited behind it,
  and on HBM3, where a line is 3 flits and its head starts no burst, a bank group carried 0.93 of its column rate. The analytical calendar books each burst in the
  earliest slot at or after its arrival that keeps the spacing to both neighbours, so a burst can fill a hole before one booked
  earlier; the bursts of one phase are booked in the order (arrival, element, count). The memory controller (FR-FCFS) reorders as
  well. An outside reference that serves in arrival order (FCFS) is not like for like.
- *Ports (detailed):* `noc.bus_arbitration: round_robin` (default) looks for the next burst from the port after the one last
  served. Both directions share the pointer: a read that comes down through the first port sets it back, so the writes start
  again from the first ports. Where the bus turns often (`noc.bus_starve_clocks`, below) the last ports then wait far longer
  than the first. `least_recent` serves the port longest unserved first (a matrix arbiter), whichever direction went in
  between. Use it with `noc.bus_starve_clocks`.
- *Turns (detailed):* after a write burst the next write may start sooner than a read, so while writes keep coming a read that
  waits never gets the bus, and the same holds the other way round. `noc.bus_starve_clocks: N` bounds this as a DDR
  controller does: a direction that has waited N DRAM clocks only for the turn is critical, and no line of the other direction
  starts until `noc.bus_run_lines` lines of it (default 15) have started or none is waiting. The rule and its values are the
  register description of a shipping controller (UDDRC_PERFWR1 and UDDRC_PERFLPR1, Microchip SAMA7D65 manual; the same block
  in AMD UG1087, Zynq UltraScale+): a queue goes critical after 127 clocks of the controller, 254 DRAM clocks where the
  controller runs at half the DRAM clock, and is then served for up to 15 transactions. The controller's preference for reads is
  not modelled. The default `0` sets no bound: a PE's read can then wait until the stores of the other PEs end. The analytical calendar has no such case (a burst takes the next hole).
- *Planning the whole way (detailed, `noc.det_bus_lane_state: path`):* with the default, `last_burst`, each bus decides at the
  moment a burst could start, and knows nothing of the buses behind it. A line can then hold its place on one bus and wait for
  the next, and the time is lost for both; with several ranks on a channel the channel stays below its rate. `path` gives a line
  its time on every bus of its way in one step, when the line can start, and only if the routers between the buses have room for
  it. Until then it waits at its source; once released it enters the network in the same cycle, however many lines of that
  source are released together (since 1.14.35; before, one line per cycle in the order of release). A line that could start but would only wait for a later bus to turn round lets the lines
  of the other direction go first, so reads and writes run in groups (since 1.14.34; before, `path` gave out the times in the
  order of arrival and turned the bus for almost every line of a mixed program). `noc.bus_starve_clocks: N` bounds the wait for
  a turn here too, and with `path` it is 254 when the key is not given: after N DRAM clocks up to `noc.bus_run_lines` lines of
  the waiting direction get their times next, the oldest first. A line that has waited for all the work it found in front of it
  when it arrived, plus one refresh and N clocks, gets its next possible times at once, so that later lines with a shorter way
  cannot overtake it without end. `0` switches both limits off, and a line can then wait without end. On the way the
  routers and the source serve the flit first that must leave first for its line to keep its times. Refresh, the spacing between
  bursts and the turnaround times are the same as with `last_burst`. The run prints how many lines waited, how long, and how many
  bursts crossed a bus later than planned (`[noc] bus path reservation`).
- *State across replays (detailed):* the network clock restarts at each replay batch, and the spans of two batches can overlap
  on the simulated axis. The last burst of each bus (its time, kind and rank) is kept on the simulated axis across batches, so
  the next batch finds the bus as busy as it was and no two bursts start closer than their spacing, whichever batch they belong
  to (before 1.14.21's second round the batches could overlap and the bus could carry more than its capacity).

**Which wire each level models, and its bound.** A level is a bus when the standard has one shared wire there; the bound is what
one such wire carries per second at the part's speed. The record names the standard's section where it has one (JESD79-5D,
JESD79-4C, JESD238B.01); nothing here comes from a vendor document.

| Level | The wire | DDR4-2400 x8 (JESD79-4C; tCK 833 ps, tCCD_S 4 ck, tCCD_L 6 ck, BL8 x 8 bit = 8 B per column access) | HBM3 as shipped (JESD238B.01; 6.4 Gb/s per pin, tCCD_S 2 ck, tCCD_L 4 ck, 32 B per column access) |
|---|---|---|---|
| bank | the bank's sense amplifiers to the bank group's local I/O: one column access per tCCD_L at best (a row miss pays tRC first) | 1.6 GB/s per chip (8 B per 5.0 ns) | 12.8 GB/s (32 B per 2.5 ns) |
| bank group (`bank_group`) | the bank group's internal I/O, shared by its 4 banks; consecutive columns of one group are tCCD_L apart | 1.6 GB/s per chip (a PE's 64 B line is 8 bursts of 8 B there); 12.8 GB/s for the 8 chips of a rank in lock step | 12.8 GB/s |
| chip (`chip`) | the chip's global I/O between its bank groups and its DQ pins; columns of different groups are tCCD_S apart | 2.4 GB/s per chip (8 B per 3.33 ns = 8 DQ x 2400 MT/s); 19.2 GB/s for the rank | 25.6 GB/s per pseudo-channel (32 B per 1.25 ns); the HBM channel is the chip slot, 2 pseudo-channels = 51.2 GB/s |
| rank | the chips of a rank drive separate DQ lanes of the same bus in lock step: a converter, no wire of its own | -- | -- |
| channel (`channel`) | the channel's DQ bus, shared by its ranks: one burst of nBL clocks, tRTRS idle between bursts of two ranks | 19.2 GB/s (64 DQ x 2400 MT/s; nBL 4 ck per 64 B) | the pseudo-channel's DQ, 25.6 GB/s (a stack: 16 channels x 51.2 = 819.2 GB/s) |

The bound of the whole path is the smallest of its levels, per second of simulated time; a standard that keeps its turnaround
at another level than the DQ (LPDDR5: the rank) names that level in `network.levels.<level>.turnaround_level`. The
line model charges a PE request its line's bursts on each bus of its path (see *Bursts per line* above).

**Load pricing (the detailed model's feedback, 1.14.21).** A PE is priced for an access from what the network measured: the mean
latency of the access's (source, destination) pair in the epoch two epochs earlier. That is unchanged while the network
keeps up. An epoch whose offered load exceeded the capacity of its busiest link or bus (the service its own records ask of
each link, and each bus's column-rate slots, over the epoch) measured a flood's backlog -- PEs priced cheaply from an idle
network issued far faster than a closed loop can -- and charging that mean two epochs later throttled them (the old limit
cycle: epochs of ~12 000 messages alternating with epochs of ~30). So such an epoch, and the epochs the replay still carries
its backlog into, are published at the pair's unloaded latency plus the closed-loop wait: the step that brings the PEs' access
cycle (epoch length x PEs / requests) to the one at which the offered load is the capacity, an integral step on the wait
actually charged (gain 0.7, target 0.97). The unloaded latency of a pair is the lower of its zero-load cost (injection +
hops x (router + link) + ejection) and the lowest single-packet latency any replay batch measured for it. The DRAM replay's
price does not read an epoch so flagged. `simulation.det_load_pricing: false` restores the old pricing. A debug run
(`PIMID_DEBUG_CHECKS`) prints one `PRICE` line per epoch (load, access cycle, charged and published excess) with either setting.

**Link widths.** With the option on, the links of each level default to the memory's own organization,
from the part record (`network.levels.<level>.width_bits`, with `width_source` saying where the number comes from): one column
access = BL x device width at the bank, the bank group's local I/O and the chip's global I/O (DDR5 x8: 16 x 8 = 128 bit; HBM:
the pseudo-channel's 128 channel bits x 2 transfers per Ramulator column access = 256), data bits x BL on the channel or
sub-channel (DDR5: 32 x 16 = 512; the ECC bits of an ECC DIMM are not counted), the rank's lock-step devices at the rank level.
They are settings, not constants: a run's `noc.levels.<level>.link_width_bits` replaces the record's value, and the run prints
`[bus] width level <level>: <bits> bit [<where it came from>]` for each. The Garnet flit is the widest link a level
carries in one cycle: with `noc.levels_from_part` the default flit is the part record's widest level width (DDR5 512, HBM 256,
as an SRAM/NVM die's flit follows its bank access width), an explicit `noc.flit_size_bits` wins, and the run prints the value
and where it came from (`[noc] flit width ...`). A level wider than the flit is carried in flits of the configured size, and
the `[bus] width level` line says so. A link takes the width of the level
at its lower end (for the links of an element's endpoint, the level it fronts), and a link incident to a bus level takes the
bus's; a level the record gives no width keeps the tree's own ladder. The run prints, after the topology is written, the width
every level's up-links are served at (`[bus] up-link width per level ...`): the busiest-link floor ("Busiest tree link") serves
one flit of that width per cycle. Nothing changes without the option. The busiest-link floor ("run time raised ... the busiest
tree link needs that long") is computed from the same link widths, so with the record's widths and the default flit the bank
port is no longer what sets the run time (the microbenchmarks no longer need a 576-bit flit for that).
- A level at or below the element's own tier is never a bus: the replayed controller prices it (the boundary rule).

**Detailed model.** The topology file gets `bus <level> rr N rw N wr N ww N srr N srw N swr N sww N lanes N` (network cycles) and
the level's routers are built as arbiters (`BusArbiter`); a data message carries a bus tag (direction, rank, lane) set by the
PE interface, and the arbiter holds the first flit of a burst until its rule allows it.

**Analytical model.** One calendar per bus node and lane. An access is charged, at each bus of its path, the wait the bus had in
the previous phase (mean per node, lane and direction, half-weighted into the table), and records its burst; when the next
phase starts, all records of the phase are booked, sorted by (arrival, element, count), into the calendars and the table is
rebuilt. The result does not depend on the order the host threads ran in (3 repeats of a 64-element cell are identical, line for
line). The bus wait joins the M/D/1 term, so it is divided by the access window M like the rest of the contention.

**Boundary rule.** The replayed controller prices the element's tier and below; the network prices everything above. At
SUBARRAY, BANK and BANK_GROUP the controller already lifts the column rules above the element. With buses on, the same is done
at CHIP, RANK and CHANNEL: it keeps the level the part record's `network.attachment` names and below, and does not enforce the
column rules above it, nor the rank-to-rank switch at that level (the controller's own scheduling is unchanged). A technology
whose record lifts no column command (an empty `bank_parallel.column_commands`) or names no attachment level for the
placement is refused with buses, because they would be counted twice. Every shipped record lists its column commands:
LPDDR5's does since (1.14.22) (RD16, WR16, RD16A, WR16A), so LPDDR5 is accepted with buses; its burst is the record's
`network.burst_timing` (`nBL16`).

**Report.** With buses on the end-of-run block has one line per level, both models: messages by direction (read data, write
data, control), busy cycles (data transfer) and the utilisation of the busiest bus and the mean of the active ones, the
column-rate slots, the turnaround cycles (read-to-write, write-to-read, rank switch), and the wait of the data bursts (total,
mean, max). A router level shows its message counts and flit traversals; its waiting is not measured.

**Power.** A bus level is priced as a bus (wire plus an arbiter over its ports), as the SRAM/NVM group buses are.

**DRAM request trace (`simulation.dram_trace_out`, 1.14.21).** A path (the runner allows only a folder under its runs
directory; a name ending in `.gz` is written compressed) turns on a CSV of every request the DRAM controller served, in the
order the requests entered it: `t_inject_ns` (the request's stamp on the PE side), `t_ctrl_ns` (the tick it entered the
controller, after the door queue), `t_ck`, `op` (R/W), `addr`, the coordinates the controller decodes (`ch,rank,bg,bank,row,col`;
-1: no such level; `col` is a burst index, the device column divided by the prefetch size; at a placement at or below the chip
the `rank` column counts one entity per chip of every physical rank, because the replay keeps every chip's banks as their own
state: `part.json` gives `physical.ranks_per_channel` and `chips_per_rank` for the real counts), `src` (the issuing PE, `h<core>`
for a host core), `seq`, `t_done_ns` (the controller completed it), `t_done_pe_ns` (the data back at the PE: stamp plus the
latency the PE was charged; -1 when not noted. The charge comes from the epoch's priced table, not from this request's own
completion, so it can be earlier than `t_done_ns` (a few percent of the rows in the microbenchmarks) and is on average later) and `roi`. Header lines (`#`) say the part, the speed grade, the timing preset,
the address mapping, tCK and the clock the `t_ck` column counts, the refresh mode (all-bank), the PIMID version and commit
(`simulation.dram_trace_commit`), the scheduler and row policy, a `controller (live)` line with the controller's own queue sizes (read, write, active and priority
buffers per channel; a bank-parallel controller has the default size times the banks of the channel), its write-drain
watermarks (fractions of the write buffer) and its cap on consecutive row hits (`none` for FR-FCFS), read from the running
controller, and whether each bus level serves in arrival order (it does not). A footer line gives the row count. Next to the trace the run writes
`part.json`: the organization (counts per level, device width, devices per rank, burst length, bytes per column access,
whether `col` is a device column or a burst index), every timing in clocks and tCK, read from the live part, never typed. The
number of rows equals the end-of-run statistic `ctrlRequests` when every request has completed. Off by default: no file, no
change to a run.

**Limits.**
- The SUBARRAY placement keeps the `bank` level (the bank's global data lines, shared by its subarrays) a router: the standard
  gives that medium no column rule of its own, so there is nothing for a bus to enforce.
- The bus tag holds one lane field: one level of a part may have lanes (an HBM channel's pseudo-channels).
- `memory.local_path` (SRAM/NVM) is refused on a DRAM device. With `noc.levels_from_part: true` it is accepted and names the kind
  of the bank-group tier: `bus` (the default) leaves it as the part record and `noc.levels.bank_group.kind` say, `garnet_bus`
  makes it a shared bus, `garnet` a router; the run's `noc.levels.bank_group.kind` wins when given. The element's own tier is
  the controller's either way.

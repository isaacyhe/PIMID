# Power and Area

Every number here comes from a tool, driven by measured activity. Where something
is assumed rather than measured, this page says so -- the assumptions matter as
much as the results.

## What prices what

| component | timing | power | area |
|---|---|---|---|
| processing elements | zsim | McPAT | McPAT |
| element memory interfaces | queueing model | McPAT | McPAT |
| memory array (DRAM) | Ramulator2 | Ramulator2 | CACTI |
| memory array (NVM) | NVSim | NVSim | NVSim |
| caches | zsim | McPAT | CACTI |
| interconnect | Garnet | McPAT (routers; links over CACTI wires since 1.12.18, energy-efficient repeaters since 1.12.54, routers calibrated per shape on published routers since 1.12.150) | McPAT |
| stacked-die crossings (HBM TSVs) | Garnet | CACTI-3DD, in the McPAT fork (1.12.18) | CACTI-3DD |
| clock distribution | -- | McPAT fork, Wattch model (1.12.18) | -- |
| memory controllers | Ramulator2 (replayed) | McPAT | McPAT |
| host-device link (`interposer`) | link model | McPAT fork, UCIe class (1.12.18) | McPAT |

Power analysis is on by default; `--no-power` disables it for fast timing sweeps.
`pim.pe.energy_factor` scales reported per-operation element energy and does not
affect timing.

## The reference class

A power model prices a die against a measured population, and that choice matters
more than any single parameter. McPAT offers two: server processors, where the
undifferentiated-core term is a curve fitted to Niagara, Merom, Penryn and
Opteron die measurements; and embedded parts, calibrated against ARM designs and
a parametrized-processor study.

**A device's elements are priced against the embedded population, a host's
cores against the server one.** A processing element on a memory die is not a fragment of a server
processor, and pricing it as one made the undifferentiated term -- which carries
no dynamic power at all, only leakage -- larger than everything the description
actually named.

This is not a discount. It is the other of the two populations the tool was
calibrated against, and the one a memory-die element belongs to.

**It does not claim in-memory logic is cheap.** The literature is consistent that
logic built in a memory process is slower and larger than the same logic in a
logic process. Since 1.11.2/1.11.12 that penalty is modelled: the placement x
technology matrix selects a DRAM-periphery process family for elements that
live on DRAM silicon (subarray..chip on DRAM technologies, and the channel
tier on channel-centric LPDDR/GDDR/HBM), and McPAT itself applies the family
factors -- area x2.44 (22nm class; x2.46 at the 32nm DDR3 class), dynamic
x0.82/x0.66 and the comm-dram leakage rebase -- computed from CACTI's own
hp vs comm-dram device columns at 350K. Rank/channel placements on DDR-class
parts and the HBM base die keep the logic family (their logic sits on a
buffer or base die), as do STT_MRAM, RERAM, FEFET, SOT_MRAM, FERAM and SRAM (embedded over logic
CMOS). PCM is a standalone memory process: at subarray..chip placements its
on-die logic (PEs, their caches, the element controllers and the on-die
fabric) takes the same DRAM-periphery family, factors and node pin.
The applied factor and its uncertainty band are printed by every run.

## The element

The element is composed from what it is, rather than borrowed from a processor
with fields turned down. Its arithmetic follows the datapath -- one unit of each
kind per lane, since a lane that cannot multiply or cannot do floating point
stalls on kernels for which the timing model charges no stall. Its instruction
store is an explicitly sized resident memory. Its datapath width is the same
field the timing model charges through, not a second one.

The knobs are `pim.pe.lanes`, `pim.pe.operand_width`, `pim.pe.floating_point`,
`pim.pe.imem_bytes` and `pim.pe.spm_bytes` / `pim.pe.spm_staging` -- see the
configuration reference, which also records where a knob reaches only one half
of the model and warns rather than pretending otherwise.

Both of the element's stores are plain RAMs in McPAT: the resident instruction
store and, since 1.12.18, the data scratchpad (`pim.pe.spm_bytes`, a 64-bit
word), each with no tag array and no miss, fill or prefetch buffers. The
scratchpad is read and written by the counts the run measured (with
`pim.pe.stack: spm` these include the stack's accesses); at 0 bytes the
element has no data store at all. Until 1.12.18 the element described no data
store, so McPAT built one from its parser defaults (a one-byte cache). With
`spm_staging: dma` the element also carries the scratchpad's DMA engine, built
from McPAT's own models: a one-line buffer (16 words: CACTI builds no array
below 16 rows), its three 64-bit counter registers (priced as McPAT prices a
register file, at CACTI's smallest 64-bit array of 16 rows, so the three-register
set is overstated by that floor) and one integer adder. Per line moved it charges
a write and a read of each of the buffer's 16 words, three register reads and
writes and three adder operations.

## Instruction decode (1.12.28)

Upstream McPAT's instruction decoders were the largest single
cost of a processing element (13 pJ per instruction at 32 nm, 5.8 at 22 nm),
because upstream McPAT loads every decoded line with 1024 maximum-width gates
(100 F NMOS each; its own note: "TODO: this number 1024 needs to be
revisited") -- more switched capacitance per instruction than a whole small
RISC core (RI5CY, Gautschi et al., IEEE TVLSI 2017, Table V: 26.28 uW/MHz at
65 nm and 1.08 V for the entire core).

- **Decoder output load.** A decoded line drives the core's own
  control structure: the pipeline-register sink count McPAT builds the core's
  clock tree over (`num_piperegs x num_pipelines`, the "pipeline registers" of
  the `[mcpat clock]` line), each a minimum-size gate.
- **Every core is an x86 core.** The workloads are x86 binaries the timing
  cores execute, in-order `alu_core` processing elements included, so McPAT
  decodes in two sequencer passes, keeps its x86 prefix decoder, and latches
  the micro-opcode in the pipeline.
- **No separate operand decoder.** McPAT's operand decoder re-decodes the
  register specifier that the register file's own row predecoder and decoder
  already decode inside every read and write CACTI charges; it is priced at
  zero, and each run prints the register file's decoder share as the evidence.
- **Guard.** Each core prints `[mcpat decode]`: decode energy per instruction
  plus the core's clock network per cycle at activity 1 (per instruction at
  IPC 1, the basis of the published figure; the run's own clock per
  instruction would charge idle and stalled cycles to the instructions) against Horowitz, ISSCC 2014, Fig. 1.1.9 (45 nm, 0.9 V: a simple
  in-order processor at 70 pJ/instruction, of which I-cache 25, register file 6
  and "Control" 39 pJ), scaled with Stillmaker & Baas, Integration 58 (2017),
  Eq. (6)/(9), Table 5 (45 nm HP/LP at 0.9 V to the run node's rows at its Vdd;
  22 nm uses the nearest row, 20 nm). The value is McPAT's, at the logic table,
  before any DRAM-periphery family factor. Until the clock-tree model is
  reviewed the comparison is for information: the line prints the reference
  band and the ratio to it. Out-of-order cores have no reference (the figure
  is an in-order core).

## The memory array

**Each memory is charged once.** This build models one host, one device and
at most one host memory (1.12.10): the device's memory either *is* the host's
main memory, or the host has its own main memory, a `system.memories[]` entry
(a memory without PEs). Where the device is the host's memory, the host's
accesses and the elements' accesses land on the same silicon, so the charge is
their sum, applied once; a host term beside a device term would price that
silicon twice. A separate host memory is its own silicon and is charged once,
as itself.

A host-only system (no device) and multi-node systems are refused at load,
rather than charged on a model this build does not have.

**The host memory's controller is measured too (1.12.18).** The host
memory is replayed through Ramulator2 like the device memory (see
[memory.md](memory.md)), so the host-originated accesses are priced from the
replayed controller's counters, not from the stated 0.5 row-miss fallback:
their row-miss fraction is the host requests' own share of the controller's
row hits / misses / conflicts, and their activates are counted (each ACT once
at the energy model's activate + precharge energy; the per-access terms then
carry the column burst only). Since 1.12.20 the replayed controller also models DRAM precharge power-down (memory.power_down; default ON for DDR3/DDR4/DDR5, where a published controller default exists, OFF elsewhere): a rank (a channel on a standard without a rank level) with no queued request and no command for memory.power_down_idle_clocks memory clocks (default 64, AMD BKDG 42301 p.366) enters power-down, and the first command after it waits tXP. The energy model credits the measured unit-cycle residency at IDD2P instead of the standby current; the Background line is the reduced figure and a separate 'power-down credit' line states the saving (never a negative ledger entry). Refresh still interrupts power-down (the counted refresh energy is unchanged). The array's refresh is charged as counted in
place of the datasheet duty, and the IDD3N share uses the controller's
measured bank-open time. Since 1.12.18 (IDD2N baseline: the refresh interrupts the state) one refresh command on one IDD unit costs VDD x (IDD5 - IDD2N) x tRFC, plus VPP x (IPP5B - IPP2N) x tRFC where the record has an IPP row (GDDR6; on LPDDR5 the 1.8 V VDD1 rail in the IPP slot; DDR4's IPP5B is computed from the distributed-refresh IPP5R as its IDD5B is from IDD5R): JEDEC measures IDD5 with every bank precharged and a REFab needs them precharged, so the refresh interrupts whatever state the unit held and its excess is over precharged standby (it was IDD5 - IDD3N). The datasheet duty it replaces is the same IDD2N-relative excess, so after the substitution every background state stands at IDD2N for the refresh duty and nothing is counted twice. HBM records: HBM2's IDD5 is IDD2N plus the measured SAFARI refresh excess (now priced exactly); HBM3's IDD2N = IDD3N, so its refresh is unchanged. On a shared array there is one controller, so these
array-wide terms are measured once over all traffic and charged once; the
refresh commands are charged to the host memory controller in McPAT (refresh
is the host controller's job, as on UPMEM, HBM-PIM and AiM; the PEs' memory
interfaces issue none), never to both. A decoupled host memory's own
controller gets its own counted refresh commands. Coherence-flush writebacks
go to the host memory controllers at flush time and count once in their
writes (`power.models.flush_writebacks_replayed`); with the host replayed,
their activates and row state are the replayed controller's. These energies are computed in the energy model
(`pimid_energy.h`, through `RamulatorWrapper`); the report passes the counts.
`system.hosts[].memory.dram_replay: false` restores the unmeasured host path.

**HBM standby VPP (1.12.142).** The HBM records price the
pump rail's standby as a ratio of the VDD standby power of the same unit and state, from the same vendor
estimator as the activation share (Xilinx XPE 2023.1.2 HBM_Data 'Idle VPP Dynamic' / 'idle VDD dynamic': 0.1007
for the 8-high HBM3 record, 0.0856 for the 4-high HBM2 record; `power.models.dram_vpp_standby_ratio`).
It is the `+ipp` term of the Background line. Refresh, burst and activation VPP are not affected.

**HBM standby.** HBM2 prices the measured standby (Olgun et al., MICRO 2026; extended version arXiv:2610.14244,
Appendix A, Table 3) at its 2.4 Gb/s preset (x2, standby linear in the data rate). HBM3 prices the standby of the
measurement's authors' released HBM3E device configuration (github.com/CMU-SAFARI/HBM-Power, config/HBM3E_6400MTs):
70.5 mA per 32-bit pseudo-channel at 6400 MT/s, 141.0 mA per channel, 2.48 W of VDD standby per 8-high stack at
54.2 C. The configuration the authors compared against measured H200 power carries twice that standby
(docs/derivations/hbm_gddr6_idd.md sec. 1.14).

Non-DRAM technologies (SRAM, STT_MRAM, PCM, RERAM, FEFET, SOT_MRAM, FERAM) are charged in a
co-simulation by the same function a device run uses (1.12.18): CACTI 7 for SRAM, NVSim for
the NVMs, per-access energy on the measured accesses of every class plus the
array leakage (x banks, after any measured array gating), in watts on the run's
wall clock. Their area was already in System Total Area and is not added twice.

**NVM writes (1.12.162, 1.12.163).** A RERAM or STT_MRAM write is priced with
write-verify. A RERAM write runs `memory.nvm_write_verify.reram_rounds`
program-verify rounds (default 13, from the EMBER macro, Levy et al., JSSC
2024), each adding a word read to the write energy and a pulse and a read to the
write latency; an STT_MRAM write retries the bits that failed
(`memory.nvm_write_verify.stt_retries`; a 10 ns pulse fails a bit with
probability 0.045, Dong et al., ISSCC 2018). The write supply of both comes from
a charge pump: the cell write energy is divided by
`memory.nvm_write_pump.efficiency` (default 0.5; `ideal` gives the Dickson-pump
bound). PCM writes can be held to a device write-power budget
(`memory.nvm_write_budget`, off by default; 162 mW per device from Jiang et al.,
ISCA 2014). Keys and sources: the YAML reference.

**FEFET writes (1.14.39).** No current flows through a FeFET when it is written; the energy charges lines. With W the
word line's and L one bit or source line's capacitance, R rows, C columns and b bits written, each step at a gate voltage
V takes [W (1 + (R - 1) / 9) + 2 L (4/9) (C - k)] V^2 from the write supply: k = b in the erase step (-5 V) and b / 2 in
the program step (4.5 V, half of the bits stay erased on average). Both steps and 1 fJ per switched cell are added and
divided by the pump efficiency.

The replayed window's time-based counters (DRAM cycles, idle cycles, refresh commands, bank-open and power-down
time) are read at the ROI end's own DRAM tick. Where the end becomes known after the replayed clock has passed it
(a run time raised after the final drain under the closed loop, or a message-passing epoch replayed ahead of it),
they come from a per-tick record of the last 131072 DRAM cycles, so the window covers exactly the ROI (since 1.12.212;
before, they came from the last 1024-cycle snapshot at or before the end, up to 1023 DRAM cycles short). A
co-simulation message-passing run learns its ROI end only when its last rank leaves the kernel window, where the
run time is also raised to the busiest link's service time if that is longer, and afterwards by the DRAM balance no
barrier applied; by then the replayed clock often stands millions of DRAM cycles past the end (the other ranks run
their post-ROI tails, and a rank waiting to settle at the closing barrier does not hold the controller back). Every
rank's arrival at the closing barrier is a lower bound of that end. From the highest arrival the replay can still
cover, starting at the 1024-cycle snapshot at or below it (filled from the per-tick record when the clock has already
passed it, otherwise as the clock crosses it), the replay keeps every DRAM cycle's increments of those counters, 8
bytes a cycle for up to 4194304 cycles, until the end is final. The end's counters are the last 1024-cycle snapshot
at or before it plus the increments since, so the window covers exactly the ROI here too (since 1.12.225; before, these
runs kept the last 1024-cycle snapshot, up to 1023 DRAM cycles short). The record takes 32 MB per controller
instance (64 MB for the two-channel DDR5 replay) while the end is pending. An end beyond it would take the last
1024-cycle snapshot, and the run would print the shortfall.

## Node scaling of published per-op logic energies (1.12.33)

The published per-operation energies (FPU, integer ALU and multiplier, the
DMA adder) scale from their source node to the run node with the
published-silicon ratio of DeepScaleTool (Sarangi & Baas, ISCAS 2021; a fit
to Intel silicon, Holt ISSCC 2016), log-log between its table nodes. The fit
is voltage-less: each node at its nominal supply. Nodes outside 7-130 nm
keep the CACTI ratio (C_inv x Vdd^2), printed. CACTI arrays and wires stay
CACTI's, Vdd-aware.

## PE core energy: integer ops, bypass, store buffer (1.12.32)

Integer add/logic energy is linear in
width from Horowitz ISSCC 2014 Fig. 1.1.9's published 8- and 32-bit add
(0.03 / 0.1 pJ at 45 nm, node-scaled): 16 bit on the line between the
points, 64 bit = 2 x 32 bit; an ALU access the decoder does not
classify by width is one 64-bit add, and McPAT's Wattch-derived "1.15 nJ"
per-op literal is no longer used for the ALU or the DMA adder (multiply
keeps the published 8/32-bit points and McPAT's value elsewhere). The
bypass buses' length uses each unit's height = sqrt of its published area
(units without a published area keep McPAT's literal), and the
in-order FP bypass bus is one FP datum wide. An in-order device PE's
load/store structure is a store buffer: one write and one read per store,
none per load; OOO cores keep McPAT's queue. A device PE's
instruction store, data store and DMA energy are printed
(`[mcpat stores]`) so the PE is judged on its core alone, as RI5CY's
Table V is.

## Clock distribution (1.12.18)

Upstream McPAT ships its clock-network calls commented out and the class they
name does not exist, so no component carried clock-tree power. The McPAT fork
now prices one per core, cache, memory controller, NoC router and pipelined
link, following the clock model of D. Brooks, V. Tiwari, M. Martonosi,
"Wattch: A Framework for Architectural-Level Power Analysis and
Optimizations", ISCA 2000: global clock wiring, clock buffers and clocked
node load, E = C Vdd^2 per cycle. The wiring is an H-tree over the
component's McPAT area whose leaves reach each clocked sink, total length
L = 1.5 D (sqrt(N) - 1) for side D and N sinks (H-tree distribution after
Bakoglu, 1990, ch. 8; Wattch's own clock-line length is this sum at three
levels). Wire capacitance, repeaters (the clock buffers) and their leakage
come from CACTI's repeated-wire model at the run's node and device type, and
the pin load from McPAT's register cell, so the model scales with the node
through CACTI's tables and carries no constant of its own. The sinks are
only structure counts McPAT/CACTI already make: a core's pipeline registers,
a cache's or controller's array port registers (McPAT's own shared-cache
rule), a router's matrix-arbiter flip-flops, a link's inserted pipeline
registers. Pin energy McPAT already charges inside the pipeline is not
charged again.

**Core trees (1.12.30).** A core's tree spans its clocked logic only,
taken as the pipeline-register area McPAT builds for the units that exist
plus the integer ALU(s), the multiplier/divider and the instruction decoders
(the `[mcpat clock] coreN: tree span` line prints the parts). The FPU and the
arrays (instruction and data stores, register files, queues, TLBs,
predictors) are not spanned: they time their own accesses inside CACTI, and
until this release their area put a 22 nm alu_core PE's flops about 18 um of
repeated global wire apart (core area 0.431 mm^2, 68% of it the FPU). The
pipeline-register count no longer carries upstream McPAT's x1.5
"control and interrupt registers" rule of thumb, and each stage latches the
opcode as an encoded micro-op field (its bit width) instead of one line per
opcode value. An in-order core's later stage registers are sized from
what they carry, the field set of the textbook pipelined datapath (Patterson
& Hennessy, Computer Organization and Design, the five-stage
pipeline-register figure): ID/EX = control + PC + two source operands +
immediate + three register specifiers; EX/MEM = control + branch target +
zero flag + ALU result + store data + destination register; MEM/WB =
control + load data + ALU result + destination register, with the data
fields the core's integer width and the control field the encoded micro-op.
Upstream McPAT latched the whole instruction into ID/EX and 8*2*int_data_width
extra bits (sixteen data words) into each of EX/MEM and MEM/WB.
The OOO branch has no such term (its stage registers already follow the
renamed operands and tags).

**Leaf clusters (1.12.30).** The register sinks of a
tree are grouped into leaf clusters of k = `power.clock.leaf_cluster_sinks`
(default 30, the OpenROAD TritonCTS sink-cluster size cap; IBM US 8,458,634
B2: a local clock buffer drives at most 24, 26 or 32 latches). The global
H-tree, CACTI's repeated global wire, spans the tree area and ends at the
ceil(N/k) cluster buffers: L_g = 1.5 D (sqrt(N/k) - 1). Each cluster's local
net is unrepeated CACTI local wire, an H-tree to its k sinks, 1.5 d
(sqrt(k) - 1), over the cluster's area d^2. In a core the tree area is
clocked logic (the flops sit among that logic), so a cluster's area is its
share of it, A / ceil(N/k); in the other trees (caches, controllers,
routers, links, whose area includes their arrays) it is k McPAT register
cells. Each cluster has a local clock buffer; since 1.12.68 it is a two-inverter clock buffer priced from published
liberty data: input C = C_load / 10 (C_load = the cluster's net + its
register clock pins; OpenROAD TritonCTS grows a sink cluster to at most 10x
the sink buffer's input capacitance), internal energy 0.5 x C_load x Vdd^2
per cycle, so input + internal = 0.6 x C_load x Vdd^2. A liberty clock
buffer at electrical effort 10 costs 0.49-0.59 of C_load Vdd^2 (Nangate45
BUF/CLKBUF, ASAP7 BUFx2-x6f, typical corner), and the leaf buffers of a
placed-and-routed 1,940-register RISC-V core (OpenROAD flow, Nangate45 and
ASAP7, buffers sized by load, no dummy loads) cost 0.61-0.64. Its leakage
is two CACTI inverters at the node. (Through 1.12.61 it was one inverter
sized at stage effort 4, input C_load / 4, output diffusion only.) The
global part (wire, repeaters, buffer inputs) switches every powered cycle;
the local nets, buffer internal energy and register pins are gated by the
measured activity
(`power.models.clock_global_local`). Each tree prints the split and the
ratio of its local load (nets + buffer outputs + pins) to the global
network itself (wire + repeaters), beside the published observation that
the local clock buffers' load is generally more than ~10x the clock
network's own (arXiv 1401.0015): printed, not judged.

**Measured wire capacitance (1.12.67).** In a core tree the local clock nets
are priced at measured silicon wire capacitance instead of CACTI's local
wire: 0.200 fF/um at 32 nm (Natarajan et al., IEDM 2008: the measured
median at M2, 112.5 nm pitch) and 0.169 fF/um at 22 nm (Auth et
al., VLSI 2012, "13-18% lower capacitance than 32nm", midpoint), log-log
between them. Silicon comb structures are measured with the neighbours
grounded, the expected coupling of a clock net among signal wires that
switch independently or stay quiet; CACTI's local wire carries a
worst-case Miller factor of 1.5 on both sidewalls (0.246 / 0.239 fF/um at
32 / 22 nm). Leaf clock nets are routed with default rules, unshielded
(OpenROAD clock_tree_synthesis applies its non-default rule to every level
except the leaf nets). Above 32 nm (to 90 nm; since (1.12.297)) no silicon value is
published either: the nets take the 32 nm value x CACTI's local-wire
capacitance ratio C(N) / C(32 nm), CACTI's node trend with its Miller
factor cancelling (45 nm x 1.050, 65 nm x 1.115, 90 nm x 1.190), and the run
prints the factor (extrapolated). Below 22 nm (since (1.14.13)) the nets take
the 22 nm silicon value x CACTI's local-wire capacitance ratio C(N) / C(22 nm),
and the run prints the factor with ASAP7's extracted clock-wire capacitance
(0.145 fF/um, setRC -clock) beside it as a guard (not applied): the wire rows
there now come from ASAP7's published stack at 7 nm and an interpolation between
the 22 nm table and that anchor at 10 and 14 nm (below). Under
`simulation.device_tables: itrs` the nets still hold the 22 nm value (since
(1.12.298)), as every wire on that path holds the 22 nm table's per-micrometre
capacitance, and the run says so (held).

**Wires below 22 nm (1.14.13).** Under the default device tables the CACTI and
NVSim wire at 7, 10 and 14 nm is drawn from the node's own table rows, not the
1.12.298 rule that shrank the 22 nm row's barrier, dishing and inter-layer
dielectric by F_geo / 22. The 7 nm rows are an effective-conductor fit to
ASAP7's published stack (BSD-3, OpenROAD-flow-scripts `platforms/asap7`: the
tech LEF's M1-M9 pitch and minimum width, and `setRC.tcl`'s extracted resistance
and capacitance per layer; class targets are the mean of M2/M3 for local, M4/M5
for semi-global and M8/M9 for global): pitch from the layer pitch, barrier and
dishing 0 because the extracted resistance already holds the barrier, aspect
ratio from that resistance, ILD = the 22 nm row x F_geo(7) / 22, and the fringe
capacitance from the extracted capacitance minus CACTI's vertical and sidewall
terms at Miller 1 (the extraction's quiet neighbours; the table keeps its own
Miller value for runs). Resistivity, alpha scatter, the dielectric constants and
the Miller value stay at the 22 nm row's. The 10 and 14 nm rows interpolate each
of those quantities between the 22 nm table and the 7 nm anchor, log-linear in
F_geo; the DRAM columns stay at 22 nm. `simulation.device_tables: itrs`
keeps the 1.12.298 rule exactly, as the reproduction path for older results.

Since 1.12.77, with the internal diagnostic switch on
(PIMID_DEBUG_CHECKS=1), a core with DMA registers also prints its tree
built over the core's own register sinks alone ("coreN core-only"): same
span, cluster count, lengths and local clock buffers recomputed for that
sink count. It is printed, not priced; the priced tree keeps every sink.

**The flip-flop (1.12.31)** is re-sourced from two
published open standard-cell libraries, node-scaled: Nangate 45 nm Open
Cell Library DFF_X1 (1.10 V) and ASAP7 DFFHQNx1 RVT (0.70 V), from their
liberty files (CK and D pin capacitance; CK internal energy per cycle with
Q held and with Q toggling; Q/QN and D internal energy per transition; the
smallest slew/load entry). Energies scale with Stillmaker & Baas 2017
Eq. (6)/(9), Table 5 (the nearest row: 22 nm -> 20 nm), capacitances as
energy / V^2; the value applied is the midpoint over the device-type row
pairs of the library nearest the node (Nangate at 22 and 32 nm, ASAP7 below
17.7 nm), and the bracket over both libraries is printed (`[mcpat dff]`).
Per register per cycle the clock costs C_CK V^2 + the CK internal energy
with Q held; a toggling cycle adds the CK difference, the Q and D internal
energies and half C_D V^2 (the next register's D pin). The same register
is used by McPAT's pipeline registers and by the clock tree's pins (one
cell for every core, an X1 flop); liberty energy includes short-circuit,
so no sckt factor is applied to it; leakage and area stay McPAT's. 22 nm:
CK pin 0.224 fF (McPAT's NAND2 register: 0.113 fF in a PE, 1.57 fF in the
host), clock 1.01 fJ/cycle (0.082 / 1.14), bracket over both libraries
CK [0.185, 1.31] fF, clock [0.83, 3.02] fJ/cycle. Core clock trees print a
local/global load ratio of 7.4-9.2x (PEs) and 3.2x (host). The die-level trunk keeps one leaf per
component tree root (its leaves are not registers). Runtime clock energy is gated by each component's measured
activity (Wattch's conditional-clocking style cc2: clock power scales with
measured port usage), and the ungated value is printed beside it as a
reference; peak power is ungated. Not priced: the memory-controller
backend/PHY and router pipeline
registers (the run says so), the link controller. `power.models.clock_network: false`
turns the model off.

**Idle halt (1.12.18, `power.models.idle_halt`).** A core or PE with nothing to run is halted as
real chips are (x86 HLT / C1, ARM WFI) and its whole clock tree, global part
included, is off while halted; leakage stays. The running time is the
timing model's own per-core count (a device PE's busy cycles, a host core's
zsim unhalted cycles); McPAT prices the cores as one homogeneous group, so
the core tree's global part is charged times the group's mean running
fraction. Controllers, routers and caches keep serving and keep
global-on / local-gated.

**Per-die clock trunk (1.12.18, `power.models.clock_die_trunk`).** The
die-level tree joining the component trees is priced once per die (and
clock domain) with the same model: an H-tree over the die whose leaves are
the component trees' roots, CACTI Global wire at the die's node, charged
every cycle any component on the die is clocked. It ends at each
component's clock entry, so it overlaps no component tree, and it is its
own ledger entry per die (`device.<die>.clock_trunk`,
`<host>.die.clock_trunk`).

**Host on-chip network (1.12.19, `power.models.host_noc`,
`system.hosts[].noc.topology`).** The host CPU's uncore fabric is priced as
the topology the timing model ran -- by default the published Nehalem-EX
ring (Kottapalli and Baxter, Hot Chips 21, 2009: two counter-rotating
rings, stops shared by core/cache, 32 B data ring per direction, one stop
per clock), optionally the crossbar or a shared bus -- from the data
messages and hops the timing model measured; flit 256 b. It replaces the
leakage-only placeholder that `<host>.noc` carried through 1.12.18; a
1-core host has no fabric. Ring link length:
2 x sqrt(host die area) / stops, the loop of the Nehalem-EX floorplan (two
columns of core/LLC-slice rows, the rings through the slice columns; Rusu,
ISSCC 2009 / JSSC 2010) on a square die (the stop spacing in mm
computed from it; the die area counts every slice of a last-level cache priced as its slices, one McPAT instance each:
a host's L3 by default, one slice per core, `system.hosts[].cache.l3_slicing`); McPAT's upstream 2-D mesh formula gave half
of it.

Host control messages (ring and crossbar). The ring is four physical rings,
request, snoop, acknowledge and data (Paccagnella et al., "Lord of the
Ring(s)", USENIX Security 2021, Sec. 2; "4 protocol rings", Kottapalli and
Baxter, Hot Chips 21), so the three control networks are priced as copies of
the data network (the same stops or ports and links), 64 b wide each: one
64-bit word holds the 48-bit physical address with the command and its IDs,
the size of the device fabric's control messages (`noc.control_message_bits`). Each fabric access sends a request and
an acknowledgement; each invalidation, downgrade or forward an L2 receives
(zsim INV/INVX/FWD) sends a snoop and its response on the acknowledge network.
A control message makes the traversals of a measured data flit (the measured
mean hops), at random-data wire activity (0.25). On the bus a snoop is the
command broadcast itself, priced with the command bus.

**Device NoC routers and flat fabrics (1.12.150).** A device fabric Garnet built flat (an SRAM or NVM device's
`MESH_2D`, say) is priced as that fabric -- every router Garnet built, at its
port count and the Garnet flit, from the flits its crossbar counters
measured, and on a `MESH_2D` its R(C-1) + C(R-1) links, one tile pitch
sqrt(array area / tiles) long (the DSENT tile-pitch convention, applied to
SRAM/NVM PIM fabrics). A router's duty is accesses / (cycles x
routers x min(input, output) ports), so every NoC duty lies in [0, 1]. A
router's input buffer is one queue array per port, (VCs x entries) x flit
bits. CACTI's router (buffers, crossbar, arbiters) is calibrated per shape on
published routers: up to 8 ports its area and leakage are scaled by k, the
published / model ratio of the ~1 GHz routers (Celerity, Piton, MIT SWIFT, the
MIT 16-node chip, the DSENT validation router) and of the 3.6-4 GHz ones
(Kumar et al., the Intel 80-tile router), log-log interpolated in clock x node
between the two groups; at 16 ports and more the crossbar is scaled
by the geometric mean over four published crossbars (16 to 64 ports; a larger
router keeps the model's own crossbar growth with the port count at that
factor). 9 to 15 ports, and
2-port datapaths wider than 128 b, take the low-radix rule (the run says
so). Leakage follows area; the dynamic energy per flit is not scaled. The anchors are in
[sources.md](sources.md).

PIMID 1.12.231, the detailed DRAM tree priced as built: a node of the tree with
exactly two attachments and the same width and clock on both of its links is
built as part of a link ([network.md](network.md)), so there is no router to
price there. Its flits are priced once, as the links it replaces, each at its
own level, width and die (a stacked part's die crossings stay TSVs); the
routers that are built are priced from their own measured crossbar counters.
Every router that is built is a priced node at its own port count -- its
parent, its router children and its endpoint NIs: a branch router, a merge router with one router child and
endpoints, a converter (a two-attachment node where the width or the clock
changes), the root, an in-die node. Routers of one level with the same port
count are one McPAT instance times their count (at its own port count, however
many: the classes stopped at 16 ports until 1.12.262, which priced a 17- or 18-port
router as a 16-port one; a port toward a router that is the memory's, below the
placement level with no endpoint beneath it, is not counted), and each class is priced from
the flits its own routers measured (Garnet's crossbar counters by router, summed
by level and port count); the NIs of a level from the flits through them. The
routers a tree builds below the placement level (a LOGIC_DIE placement's channel
routers, the chip routers under a folded RANK placement's leaves) are priced as
routers too, and their up-links as the links of their level, when an endpoint
sits beneath them; a router there with no endpoint beneath it (the chip routers
a folded RANK placement builds to cover the memory) carries no flit and is the
memory's, as its channel TSVs are, and is not priced. The tree runs 4 VCs per vnet by
default (2 per up/down class), and its buffers are priced at that count.
Earlier releases priced as nodes only the routers with two or more router
children (the others' flits were priced on those; a level's accesses were split
over its classes by node count), ran 2 VCs per vnet, built every node as a
router, and took the flits of the nodes with one router child and no
endpoint out of the level's router accesses
(`power.models.passthrough_as_wire`). That key is refused now;
`noc.single_path_as_link: false` builds every node as a router and prices it
as one. The input buffers are priced as built: on the tree each link's
receiving buffer holds its credit round trip ([network.md](network.md)), and
each level's router instances take the mean depth of the level's router input
buffers, so the area and leakage of the deeper buffers are charged.

**An idle network.** A device whose in-memory network carries no packet in the
region (one PE whose accesses all stay off the network, say) still has the
network it built, and its statistics file says so: the routers by level, their
buffers, the clock and the widths, with zero traffic. It is priced as built, in
a device run and in a co-simulation alike: the same routers, links and network
interfaces at their port counts and process nodes as in any other run, with
zero accesses. Its traffic energy is 0. Its leakage and its clock network are
charged over the region (McPAT's clock network charges its global part every
cycle; the local part is gated by the duty, here 0), and each die's clock trunk
reaches the network's routers on that die, as in a run with traffic.
`noc.pg: true` gates the leakage by the network's measured idle residency, as
for any network. The run log says "the in-memory network carried no traffic in
the region (0 packets): priced as an idle network". A fabric Garnet built flat
as a ring, a crossbar or a bus is one McPAT network instance (a mesh adds its
links as a second one); it is priced from its statistics in a co-simulation as
in a device run, with the same structure. A co-simulation prices its device
network from a placeholder fabric (a router grid and a bus at zero activity)
only when the statistics file is missing (a detailed network without one is
refused); its log line says so, and that the NoC power is not measured.

**Wire activity (measured).** Every NoC link, bus
and TSV wire is charged C V^2 per 0->1 transition (the DSENT / ORION 2.0
physical convention), on the measured data: zsim reads each fabric packet's
64 B line from the guest memory at the access, headed by PIMID's own 64-bit
packet header word with its real field values:
destination and source node 12 b each, type 2 b, tag ceil(log2 noc.mlp) b,
and on write requests the line address relative to the device window in the
remaining bits (34 at the defaults; counted as the line address's low bits);
message class and length are implied by the type. It is the same 64-bit header the fabric timing moves -- and counts the 0->1 transitions between successive flits of each
source port, per flit width (zsim groups nocWire, hostFabWire). Random data
gives 0.25 per wire-bit; McPAT's per-bit C V^2 is scaled by the measured value
at runtime (peak keeps the full charge). Unreadable runs (multi-process,
trace-driven, analytical NoC) use 0.25 and say so.

**Per-die process (1.12.18, `system.devices[].process`,
`power.models.per_die_process`).** Each component is priced at the die it
sits on -- the McPAT fork gives every component the InputParameter
(node, CACTI device type) of its die; see the YAML reference.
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

## The host-device link (UCIe)

Since 1.12.18 an `interposer` link is priced by a UCIe link class inside the
McPAT fork's link controller model (`external/mcpat/iocontrollers.cc`); PIMID
only passes the parameters (package, lanes, lane rate, the die's process node)
and the measured crossing bytes. Sources:

- [UCIe11] D. Das Sharma, "The UCIe 1.1 Specification: Future Applications of Chiplets", UCIe Consortium, 2023 (uciexpress.org white paper), table "UCIe 1.0/1.1: Characteristics and Key Metrics": data rates 4, 8, 12, 16, 24, 32 GT/s; 16 lanes per
  cluster (standard) / 64 (advanced). (Its 0.25 / 0.5 pJ/b power-efficiency
  targets are no longer applied: they are specification targets with no node.)
- [HC23] UCIe Consortium, "UCIe Protocol", Hot Chips 2023 UCIe Tutorial ("All examples show 64B data width on FDI"; "Protocol Layer presents 64B of the Flit on FDI").
- [CDN26] D. T. Melek et al. (Cadence), "A 0.29 pJ/b 5.27 Tb/s/mm UCIe Advanced Package Link With 2.5-D CoWoS Interposer and a 0.52 pJ/b 0.448 Tb/s/mm UCIe Standard Package Link With Organic Substrate in 3 nm FinFET", IEEE JSSC vol. 61, no. 7, July 2026, DOI 10.1109/JSSC.2026.3651425: "The link operates under a core supply (VDD) of 0.75 V, and a high supply (VDDH) of 1.2 V, and a TX driver supply (VCCIO) of 0.45 V. One UCIe-AP module consumes a total of 297 mW of measured analog power, which corresponds to 0.29 pJ/bit analog power efficiency" (64 lanes x 16 Gb/s; PLL in the TX common block); standard package: "the PHY exhibits an analog power efficiency of 0.52 pJ/bit running at 16 Gb/s/pin for a 25 mm channel".
- [INT26] S. Mondal et al. (Intel), "A 48Gb/s/lane 1.24Tb/s/mm UCIe-Compliant Die-to-Die Link Over 30mm Standard Package", ISSCC 2026, paper 8.1, DOI 10.1109/ISSCC49663.2026.11409120: "Fabricated in 22nm FinFET CMOS"; "At VDD=0.7V (VDDH=0.85V for TX pre-driver)"; "energy efficiency of 1.2pJ/b (0.45, 0.69, and 0.06pJ/b in TX, RX, and PI+QH, respectively; a PLL is not integrated in this work)".
- [MS26] R. Shivnaraine et al. (Microsoft), "A 0.23pJ/b 24Gb/s Modular D2D Interface With Zero Wake Penalty Clock Gating in 3nm", ISSCC 2026, paper 8.3, DOI 10.1109/ISSCC49663.2026.11409276: "0.33pJ/b (0.23pJ/b PHY only) at 24Gb/s - power is quoted at 0.75V for 24Gb/s"; its digital interface "manages traffic flow control (credit based), performs calibration tasks during initialization, houses error correction, and redundancy/repair logic".
- [SB17] A. Stillmaker and B. Baas, "Scaling equations for the accurate prediction of CMOS device performance from 180 nm to 7 nm", Integration, the VLSI Journal, vol. 58, pp. 74-81, 2017, Table 2 (cross-check only).

**Two process nodes.** The per-bit energy is analog
PHY + digital interface + transaction layer, from the row of the die's node (pJ/bit):

| node | package | analog PHY | digital interface | transaction layer | total |
|---|---|---|---|---|---|
| 3 nm | advanced | 0.29 [CDN26] | 0.10 [MS26] | 0.10 | 0.49 |
| 3 nm | standard | 0.52 [CDN26] | 0.10 [MS26] | 0.10 | 0.72 |
| 22 nm | standard | 1.2 [INT26] | 0.192 (lower bound) | 0.192 | 1.584 |
| 22 nm | advanced | 0.669 | 0.192 (lower bound) | 0.192 | 1.054 |

- transaction layer = the digital interface's figure of the same node: the
  protocol layer above the FDI (packet handling, credits, ordering) is digital
  logic like the interface below it. McPAT's controller figure (below) covers
  the PHY, the data link and the transaction layer together, so it does not
  price the layer alone.

- digital, 3 nm = 0.33 - 0.23 = 0.10 [MS26]. It is a UCIe-like digital
  interface (flow control, calibration, error correction, repair), not the
  UCIe D2D adapter itself.
- digital, 22 nm = 0.10 x E22/E7 = 0.10 x 1.923 = 0.192, the
  published digital chain (the most accurate of three; the other two are printed
  as references, below): CACTI C_inv x Vdd^2
  22 nm (0.172 fF, 0.8 V) / 32 nm (0.325 fF, 0.9 V) = 0.418 (each node's minimum
  inverter at its own feature size; until this release both were drawn at the
  run's 22 nm, giving 0.220 fF, 0.618 and 0.284), times [SB17]
  Table 2 FO4 inverter energy 32 nm 0.51 fJ / 7 nm 0.111 fJ = 4.595 ([SB17]
  has no 22 nm row). It is a lower bound: the published chain stops at 7 nm,
  and the 7 -> 3 nm step is taken as 1.
- Internal references, printed and never applied: (a)
  the analog node ratio, 0.10 x 1.2 / 0.52 = 0.231; (b) [SB17] Table 2's own
  20 nm row (Multi-Gate, 0.9 V, FO4 inverter 0.198 fJ), the nearest published
  node to 22 nm, in place of the CACTI step: 0.10 x 0.198 / 0.111 = 0.178. The
  former reference (b), a TSMC press chain, was computed from the applied value
  itself (circular) and is removed. Guard: the run prints a warning (not fatal)
  when the applied value falls outside [min, max] of the references
  (0.178 .. 0.231).
- analog, 22 nm advanced = 1.2 x (0.29 / 0.52): Cadence's same-node
  advanced/standard package ratio applied to Intel's 22 nm standard package.
  Caveats, printed at runtime: 48 vs 16 Gb/s, PLL not integrated (Intel) vs
  included (Cadence), 30 vs 25 mm standard-package reach, two vendors.
- **Cross-check against McPAT** (printed, never charged): McPAT's own link
  controller dynamic for the same link (lanes x GT/s at the derived clock),
  per bit, beside the applied digital interface.
- **Node selection**: `power.link.process_node_nm` (3 to 90; anything else is
  refused at load; the key alone does not mark the link timing as configured). Absent, McPAT uses the node of the die it prices
  (`power.tech_node_nm`, default 22). 3 nm is not a CACTI node, so the key changes
  only the link's per-bit energy. `power.link.pj_per_bit_override` replaces the
  whole per-bit figure (analog + digital + transaction layer) and needs no row.
- **A node without a row** (any node other than 22 and 3; until this release
  such a node was refused, so a co-simulation whose die sat at 32-90 nm stopped
  in McPAT). The link is priced from the two rows of its package, and the run
  prints a `[link] UCIe link at N nm` line naming the method:
  - above 22 nm (extrapolated): the analog PHY is held at the 22 nm row, the
    nearest measured node (a link PHY's energy is set by its channel and
    signalling); the digital interface, and so the transaction layer, is the
    22 nm figure x the logic switching-energy ratio E(N) / E(22 nm) of
    DeepScaleTool (Sarangi and Baas, ISCAS 2021), the table the per-operation
    energies use. 45 nm: analog 1.2 (standard package) or 0.669 (advanced),
    digital 0.192 x 0.63 / 0.30 = 0.404 pJ/bit, the transaction layer the same.
  - between 3 and 22 nm (interpolated): the analog PHY and the digital
    interface each log-log in the node between the 3 nm and 22 nm figures.

What McPAT computes for the interposer class (UCIe advanced package, 64 lanes,
16 GT/s):

- **Controller clock**: `power.link.controller_clock_mhz` when given;
  otherwise the D2D adapter clock, lanes x rate / (8 bits x 64 B FDI) =
  64 x 16 / 512 = 2000 MHz, derived in McPAT and printed by it.
- **link.phy** (analog PHY + digital interface + transaction layer): measured
  bytes crossed x 8 x (analog + digital + transaction layer) pJ/bit, charged once, at the end that prices the link, and
  booked as the ledger's own `link` entry. Peak (TDP) dynamic is the link at
  full rate, lanes x GT/s x pJ/bit. The UCIe PHY is a parallel AFE, so no SerDes
  term is charged.
- **link.controller**: McPAT's controller area and leakage. Its dynamic term
  is not charged: McPAT's figure (Cadence ChipEstimate, "the PHY, the data link
  and transaction layer", modelled per lane) covers the same PHY and
  adapter-level logic the analog + digital pJ/bit prices, and the model does
  not split it. The run prints the amount left out. The transaction layer above
  the FDI is priced in the per-bit term (above).

PCIe, CXL, NVLink and UALink keep their per-bit band (the pJ/bit selected from
the cited band, McPAT's SerDes dynamic removed), priced over the run in its
link states (1.12.100): ASPM L1 between transfers at 25 mW
per lane per end (Synopsys 2015: 20-30 mW), L0 for the 8 us L1 entry timer after
each transfer and during each 5 us L1 exit (the timing model charges the exit;
the plugin counts both) at lanes x line rate x pJ/bit, the active bits at bytes x
8 x pJ/bit. The whole-run L0 figure is printed as information. A UCIe link that carries nothing is
clock-gated, at 0.05/0.33 of its full-rate per-bit power (Shivnaraine et al.,
ISSCC 2026 8.3; the UCIe 1.1 KPI: savings >= 85%, 0.5-1 ns entry/exit).
The SerDes-class link controller's logic (transaction, data link and PHY-layer
logic; 1.12.156) is priced per end for the whole run from
the published FPGA hard block: the UltraScale+ PCI Express integrated block's
VCCINT current per link speed and width (Xilinx Power Estimator 2023.1.2, 16 nm,
at 0.85 V), the table row for a PCIe gen1-gen4 x1-x16 link, the least-squares line
over the 20 rows in lanes x GT/s for any other (Gen5, CXL, NVLink, UALink: an
extrapolation), scaled to the run's node by the published-silicon logic
ratio (DeepScaleTool). It replaces McPAT's controller dynamic; McPAT keeps the
controller's area and leakage.
NVLink and UALink need `power.link.controller_clock_mhz`: they have no default
controller clock, and the run is refused without one. `power.models.ucie_link:
false` restores the pre-1.12.18 interposer pricing.

## Totals and the power ledger (1.12.18)

Every reported total is the sum of its scope's components, each priced from
measured activity. The device `--- System Total ---` is logic (McPAT) plus
memory (array dynamic + static: background, VPP, counted refresh, PHY
static) over the run window; until 1.12.18 a device run printed the DRAM
terms beside a logic-only total. Each run prints a ledger: every term the
total adds, once, under a physical-component key with the model that priced
it (`logic.pe_cores`, `logic.noc`, `logic.memory_controllers`,
`device.<die>.clock_trunk`, `memory.array.dynamic`, `memory.array.static`;
in a co-simulation also `link` and `<host>.memory_controllers_phy`). The run
stops (`[ledger] FATAL`, exit code 5) and reports no total when a key is
registered twice, when McPAT's components do not add up to McPAT's total,
when the ledger does not add up to the printed total, or when a component
the scope must price is missing. No share-of-peak convention prices anything:
a memory controller is McPAT leakage + its measured transactions + one
transaction-engine pass per counted refresh command
(`power.models.mc_command_ops`), and its idle clocking is the clock model's.
Its front end has the published organisation of one of the two per-channel
controllers of Green et al. (PARE, MICRO 2026), one controller per channel,
each with a 32-entry input queue and a 32-entry serviced-request queue
(McPAT's write and read buffers). A host memory controller is PARE's
conventional sorting FR-FCFS controller (Sec. IV): one read and one write
transaction queue of 16 entries per bank of the channel it serves, each a CAM
on the row address with its own arbiter; the banks are the channel's ranks x
bank groups x banks (16 on a DDR4 channel or an LPDDR5 or GDDR6 channel, 32 on
a DDR5 sub-channel or an HBM2 channel, 64 on the channel of an 8-high HBM3
stack). A PIM element controller is PARE itself (Sec. V-A): one read and one
write unified queue of 32 entries, each a CAM on the bank ID of its region (the
device's banks over its controllers); an SRAM or NVM element controller's peak
rate is its banks' share of the array's bank-parallel rate. One that posts writes
(`memory.write_buffer_entries`) holds that many lines in its write buffer (McPAT's write buffer at that
many lines of bus words, when that is more than the read buffer's 32) and, past 32 entries, that many
requests in its write queue (its two queues are then priced at their mean depth). A request is written into, searched in
and picked from one queue, so its energy is one queue's; the area, the leakage
and the clocked port registers are every queue's (a host controller's per-bank
queues are priced as one array of all their entries). A transaction is the run's
cache line. The run prints the structure it priced on a
`memory-controller structure` line.
Where there are several controllers (a device's: one PIM element controller
per PE, for its region's banks, and one controller per channel that holds banks
with no PE, for those banks; an HBM stack's channel is the chip slot), every
controller's transactions are priced,
each once, and leakage, area and the clock network count every controller.
A host's memory controllers are priced per memory type, following the
published controller organisation of that type over the memory's channels
(the run prints `[power] <host> memory controllers: N x M channel(s)`):
HBM2 and HBM3 one controller per channel (Green et al., PARE, MICRO 2026,
Sec. III, Fig. 3); DDR5 up to two DDR5 channels, four 32-bit sub-channels, per
controller (Intel, "Technical Overview of the 4th Gen Intel Xeon Scalable
Processor Family": four memory controllers, up to eight DDR5 channels); DDR4
and DDR3 up to two 64-bit channels per controller (the same overview, 3rd Gen,
for DDR4; DDR3 is given DDR4's organisation); LPDDR5 four x16 channels per
controller ("12th Generation Intel Core Processor Datasheet, Volume 2 of 2":
two memory controllers of two channels, each driving two LPDDR5
sub-channels); GDDR6 one controller per two-channel device (NVIDIA, "NVIDIA
Ampere GA102 GPU Architecture": twelve 32-bit memory controllers). With the
presets this is 16 controllers for an HBM3 stack, 8 for HBM2, one controller
of two sub-channels for DDR5, one of four channels for LPDDR5, one of two
channels for GDDR6 and one for DDR4 and DDR3. Only the priced structure
follows it; the controllers the timing builds are unchanged. A controller of
several channels has each channel's request queues, arbiters and read and
write buffers, in its area and its leakage alike. Where the host
memory controller PHY static is a measured PHY idle (DDR4, DDR5, HBM2, HBM3:
the whole PHY, its leakage included), McPAT's PHY leakage is not added for the
same PHY; its area and its per-bit energy stay.
A controller's backend area is McPAT's fit for a high-performance controller
(its type 0), carried to the run's node with the square of the feature size,
the transistor-area scaling McPAT's own low-power controller fit uses; its
leakage follows the area. The PHY's area keeps McPAT's single power of the
feature size: its I/O drivers and ESD do not shrink with the logic.
Every model added in 1.12.18 has a `power.models.*` switch (see the YAML
reference); a model switched off is printed as not priced by user option.

## External per-component numbers (1.14.21)

Synthesis and place-and-route results, or any other measured numbers, can
replace the model's own estimate for chosen components. `power.component_table:
<path>` names a table file; the default is no table, and then no number
anywhere differs from a run without the key. The model's estimates stay as they
are: the table replaces the value the model reports for a component, and every
total that includes it follows (the component's line, the NoC level rows, the
system total, the area, the peak leakage, the ledger). Timing never changes.

**The file** is YAML with a `components` list (and an optional `description`).
Each entry names a component and gives some of `area_mm2`, `leakage_mw` and
`dynamic_energy_pj` (with its `event`), and a free-text `source` (a tool, a
technology kit, a corner). A field an entry leaves out keeps the model's value.
All values are per instance and 0 or more; PIMID multiplies by the number of
instances the run prices and prints that number. `leakage_mw` is the static
power, subthreshold and gate together. `dynamic_energy_pj` is per event; PIMID
multiplies it by the run's count of that event and divides by the window the
model turns its own energy into power over (the component's execution time).

```yaml
components:
  - component: pe.alu_core.logic       # one PE's logic
    area_mm2: 0.0040
    leakage_mw: 0.30
    dynamic_energy_pj: 1.8
    event: instruction
    source: "logic synthesis, 22 nm kit, typical corner"
  - component: pe.alu_core.sram        # its instruction and data stores
    area_mm2: 0.0032
    leakage_mw: 0.12
    dynamic_energy_pj: 0.9
    event: access
    source: "SRAM macro datasheet, 22 nm, typical corner"
  - component: noc.router              # every router of the fabric ...
    ports: 4                           # ... with four ports
    level: bank                        # ... at the bank level
    area_mm2: 0.0011
    source: "post-route report, 22 nm"
```

**Components.** The PE classes are `alu_core`, `in_order` and `ooo`.

| component | what it replaces | instances | event |
|---|---|---|---|
| `pe.<class>` | the whole PE core: logic, SRAM and its clock network | the PEs (`pim.pe.count`) | `instruction` |
| `pe.<class>.sram` | the PE's instruction store (resident memory or L1I) and data store (scratchpad or L1D), with their tag, miss, fill and prefetch buffers: McPAT's instruction and data cache objects | the PEs | `access`: instruction-store reads + data-store reads and writes, as the model hands them to McPAT |
| `pe.<class>.logic` | the rest of the core: execution unit, register files, TLBs, predictors, pipeline, clock network | the PEs | `instruction` |
| `noc.router` | the routers of a level, one McPAT instance per port count (`_rNp`): buffers, crossbar, allocator, clock network | the routers of the instance (its nodes) | `flit`: one flit through a router |
| `noc.network_interface` | the endpoint network interfaces of a level (`_ni`, priced as a 2-port class) | the interfaces | `flit` |
| `noc.link` | a level's links-only instance (a router level's up-links, a TSV stack) and the wire of a bus level | the links priced | `flit`: one flit over one link (a TSV: one flit x die crossed) |
| `noc.bus_arbiter` | the arbiter of each bus of a bus level (`noc.levels_from_part`, `memory.local_path`); the model gives it no area | the buses | `grant`: one per access |
| `bridge.host_device` | the host-device link controller of a node, PHY term included; each end of the link prices its own, so a co-simulation has one for the host and one for the device | the link controllers of the node | `bit` or `byte` crossing the link |

`pe.<class>` cannot be given together with its `.logic` or `.sram`. A `noc.*`
entry may carry `level:` (`subarray`, `bank`, `bank_group`, `chip`, `rank`,
`channel`, `system`, or 0 to 6; the level of the instance name, `L1_bank_r4p` is
`bank`) and `instance:` (one McPAT instance by the name the run prints on its
NoC Power Breakdown row, e.g. `L1_bank_grid_links` or `L3_chip_tsv`: the links
of one level can be of different kinds, a grid's node links, a router level's
up-links, TSVs), and `noc.router` also `ports:`. Any entry may carry `node:`,
the name of one node of a system; without it the entry applies to every device
node (and every link controller: `bridge.host_device` without `node:` replaces
the controller at both ends of the link). Where two entries name the same
component, the one naming an `instance` wins, else the one with more
qualifiers; two of equal detail are refused (exit code 2, at the power
analysis, after the simulation: which entry takes which component is known
only then).

The dynamic energy of a host-device crossing is charged once, at the end of the
link that prices it (the model's own convention): `bridge.host_device` with a
dynamic energy per `bit` or `byte` gives the other end 0 events, and its area
and leakage still replace the model's.

**Bridges between tiers of the in-memory network** are not a component of their
own in the model; they are priced as what they are built as. A bridge between
two tiers of the same width and clock is built as part of a link (the run prints
`Hierarchy bridges built as links`), priced by `noc.link`. A bridge where the
width or the clock changes (a converter) is built as a router with two
attachments, and is priced as the two-port router class of the level it sits in:
`noc.router` with `ports: 2` and its `level` (the row `L3_chip_r2p` of the NoC
Power Breakdown is the converters of a DDR5 or HBM3 stack's chip level; with
`noc.single_path_as_link: false` every such node is a router). The two-port
class of the top level can be the root with two attachments: the same entry at
`level: system`.

Not replaceable: host cores, caches and memory controllers, the device's L2 and
L3 caches, the PE memory-interface controllers, the memory array, and the clock
trunk.

**Where it applies, and what is not applied.** The table's value replaces the
value the model reported for the component, after the model's own factors,
and it is final:

- PE (all three names): the DRAM-process area factor (the comm-dram to hp
  gate-length ratio, 2.444 at 22 nm) and the pitch penalty on the on-pitch
  logic share (`power.subarray_pitch_factor`), the DRAM-process dynamic factor,
  the subthreshold and gate leakage factors, and the power-gating residency
  interpolation of the leakage are not applied to the table's value. The
  model's value of the SRAM is the cores' value times the SRAM arrays' share
  of one core (area, subthreshold leakage, gate leakage and runtime dynamic
  energy, each from McPAT's own arrays), the logic's is the rest.
- `noc.router`, `noc.network_interface`, `noc.link`, `noc.bus_arbiter`: the
  dynamic and leakage factors of a level on the memory die and the NoC power
  gating scale are not applied. The area of the NoC carries no DRAM-process
  factor in the model, so none is skipped there. A bus instance is its wire
  and its arbiter: `noc.bus_arbiter` replaces the arbiter, `noc.link` the rest.
  A flat fabric's instance holds its routers and its links together and is
  replaced as `noc.router`.
- `bridge.host_device`: the link controller's value is the whole component
  (controller and PHY term; the run's `link.phy` split reads 0 when the entry
  replaces its dynamic energy); no factor is skipped.

The model's clock network of a replaced component is part of its value: the
"of which clock network" line of the row is reduced by it for the fields the
entry replaces.

**What does not follow the table.** Quantities the model derives from its own
areas are not re-derived from the table's: the die clock trunk, and the lengths
of the buses and links (which set their wire energy and leakage where the
table leaves those to the model). The peak dynamic power is the model's
(the table has no peak activity); peak power follows by the leakage
difference. Timing and the memory array are untouched.

**What the run prints.** One line per replaced component, in the order the
model prices them:

```
  [component table] device: pe.alu_core.sram (4 instance(s)): area model 0.163545 mm^2, table 0.0128 mm^2 (the model's includes its area factor 2.44444; not applied to the table's); leakage model 0.0414362 mW, table 0.48 mW; dynamic model 1.17076 mW, table 0.815294 mW (0.9 pJ x 38803 access over 4.28345e-05 s); source: SRAM macro datasheet, 22 nm, typical corner
```

The breakdown row of the component says `[component table] includes numbers
from the table ... for: <names>`, a NoC level row ends with `[component table:
<names>]`, and the ledger names `McPAT, with numbers from power.component_table`
as the model of a replaced component. A refused table stops the run with exit
code 2 and the entry named, before any simulation: an unknown component, field,
event or qualifier, a negative or non-finite value, an entry with no value, a
dynamic energy without its event, a missing source, a component given twice. An
entry that matches no component of the run (another PE class, a level the
fabric does not have, no bus arbiter without the bus option) is reported by
a warning at the end of the power analysis and replaces nothing.

(1.14.27) `implementation` ([yaml_reference.md](yaml_reference.md)) takes the same entries from a table that also carries the PE's clock and the links' latencies, and
chooses per quantity what the run uses of it; not together with `power.component_table`.

## Measured, and assumed

Measured from the run: element and host activity counts, cache accesses and
misses, interconnect packets and hops, memory reads and writes, cycles.

**Assumed -- worth knowing before quoting a result:**

- **Operations without a published energy.** The instruction mix is counted
  by class (since 1.11.10), and since 1.12.18 FP add/multiply/FMA and 8/32-bit
  integer add/logic/multiply are priced per operation from published energies
  (`power.models.fpu_published`, `power.models.int_alu_published`). FP
  divide/sqrt, x87, 16/64-bit integer operations and integer divide keep
  McPAT's per-operation energy (the run says so).
- **Functional-unit area (1.12.19, `power.models.fu_area_published`).**
  McPAT's FPU/ALU/MUL areas are literals (an ARM VFP+NEON block of 4.47 mm^2
  at 90 nm for an embedded FPU: 0.29 mm^2 at 22 nm with layout overhead,
  four times a whole 65 nm RI5CY core). They are replaced per unit by
  published cell areas chosen by datapath width: FP 32 bit 69 kGE (RI5CY
  transprecision FPU), FP 64 bit 247 kGE (Ariane transprecision FPU, device
  elements), 32-bit ALU 10 kGE and multiplier 18 kGE (S. Mach et al., "FPnew",
  IEEE TVLSI 2021, GF 22FDX, 1 GE = 0.199 um^2, Fig. 4 and Fig. 6, Table IV),
  scaled x (F / 22 nm)^2 (the feature-size rule McPAT uses for its own
  literal). Leakage follows the area. The divider is counted once (in the
  RI5CY ALU). 64-bit integer units and the host x86 FPU (FP/SIMD datapath >=
  128 bit) keep McPAT's literal (the run says so). The RI5CY FPU carries FP16 lanes and no divide/sqrt;
  the multiplier includes RI5CY's dot-product units: both printed. Every run
  prints the McPAT literal (reference) beside the value used.
- **Interface energy** per access is computed from the part record (DQ termination per JEDEC ODT class,
  the IDDQ row where one is published, the RDIMM register where present) on the measured accesses that
  cross the DQ pins; a row without an IDDQ figure (DDR3, DDR4, GDDR6) charges termination only.
- **Power gating** has no temporal weighting of its own.
- **Host uncore (1.12.97).** The host socket's I/O and system agent is one term per
  socket, `<host>.uncore_static`, from the Haswell-EP package C1E power (Intel
  330783-002, Sec. 2.10; the intercept of a fit over 34 SKUs), not a
  block-by-block model of the root complex, interrupt controller,
  power-management unit and PLLs. It is an awake-idle
  floor and includes regulator loss in its source. Under load the uncore
  clock rises (1.12.154): `<host>.uncore_load`, 0.31 W per MB of host L3 at the
  raised clock (Gholkar et al., SC19) x the busiest host core's running
  fraction, less the uncore clock networks McPAT already prices. The floor is a
  measured awake-idle package power, so it already holds the idle uncore's
  clocking: the uncore clock networks McPAT prices (L3, NoC, memory controllers)
  beyond what the load term can absorb (the load term is the rise above the
  floor and is never below 0) are subtracted from `<host>.uncore_static`, so the
  idle clocking is counted once. A busy host's load term absorbs them all and
  nothing more is subtracted; a nearly idle co-simulation host's is about 0, so
  the floor gives up the priced clocking instead. Beyond the
  sources (the C1E fit spans 4 to 18 cores; the uncore-clock measurement is of a
  20 MB LLC) both terms are extrapolated from them: the static term is the
  fit's core-count-independent intercept at any core count, and the load term
  grows linearly with the host's L3 (one 1.875 MB slice per core, 0.58 W per
  core at the raised clock). A run of a larger host says so. Both defaults are
  the host's at 22 nm; a host at another node takes each x the logic
  switching-energy ratio E(N) / E(22 nm) of DeepScaleTool (Sarangi and Baas,
  ISCAS 2021), the table the per-operation energies use (extrapolated; at
  45 nm x 2.1), and the run prints the factor. A value given in
  `power.host_uncore` is used as given at any node.
- **L2 and L3 writes.** Every line written into an L2 or an L3 besides its
  write requests is priced as a write of that cache (the cache's `fill`
  counter), so the levels and both kinds of L3 count alike: an L2's or an
  inclusive L3's fills on read misses (prefetches included) and the dirty lines
  its children write back; a non-inclusive L3's lines from the L2s (their
  evictions, clean and dirty, and copies of lines shared across cores). A write
  miss's fill is the write its request is already priced as. The host fabric
  carries a clean eviction to a non-inclusive L3 as it carries a dirty one.
- **Host arrays outside McPAT's components** are priced with CACTI 7 at the
  node's technology, corner, temperature and metal stack, sized from what they
  hold, and added to the cache they belong to: their energy and leakage to its
  line, its power gating and the node total, their area to its area and so to
  the die's (which the die's clock trunk and the host ring's links span). The
  non-inclusive L3's snoop filter, in the L3: one slice per core, each with as
  many entries as an L2 has lines and the L2's sets and associativity; an entry
  is the tag (the 48-bit physical address above the line and set bits), 3 state
  bits (valid, held exclusively, dirty) and one holder bit per L2. A lookup per
  request that reaches it reads one set; an update writes one entry. Its size
  grows with the square of the core count (the entries and each entry's holder
  bits both scale with it): at 22 nm its leakage is about 35 mW per slice up to
  4 cores, 0.56 W at 16 cores, 2.2 W at 32 and 4.4 W at 64. Each core's L2
  streamer, in the L2: its stream table (the configured streams, a CAM on the
  4 KB page number holding the direction, latest line, furthest prefetched line
  and LRU rank), searched and written once per L1D request it sees; its
  superqueue (the configured entries, a line address and 4 state bits each),
  written when a request leaves the L2 for the L3 and read when its line returns.
  The superqueue is the L2's outstanding-request queue, so McPAT's template miss
  buffer of that L2 is not priced beside it.
- **Outside the simulated chips.** Voltage-regulator and power-supply
  conversion loss, the board and cooling are not modelled; no total includes
  them.

**Host power gating is credited from a measured union (1.11.106).** With
`system.hosts[].pg: true` the host gates as one piece, cores and host memory
controller together, so it is idle only when nothing in it is busy. Its idle
residency is 1 minus the measured union of core-active and host-MC-active
phases: zsim's union tracker counts the phases in which any core retired or
the host memory controller took an access. The earlier credit used
max(core-active, MC-active), which understates activity and so over-credits
the gating, while the printed text called it conservative. A stats file
without the union counter falls back to the max, and the `[pg]` line says that
it over-credits. Configurations without `system.hosts[].pg` are unaffected.

## Substituted values are refused

A number a linked tool could not produce is not replaced by a plausible one in
silence. Since 1.11.90 McPAT counts what it substitutes -- a clamped or
unsolved CACTI array, a sanitised router field, a link left at zero power, a
non-finite reduction factor -- and the run refuses (rc 3). Since 1.11.106 the
CACTI wire model joins them. At some nodes it returns a non-positive power for
a wire, and the wire used to be priced at zero power and zero delay without a
word, silently removing it from a cache, array or router characterisation. A
wire of non-zero length (or a wire type whose own characterisation is
non-positive at the node) priced that way now prints a
`[cacti] WARNING: wire ...` line and is counted; the CACTI solve that met it
is refused (rc 3), and a McPAT run carries the count back to the parent, which
refuses as it does for the other substitutions. A zero-length wire is exempt:
it has no power and no delay to substitute. `PIMID_ALLOW_ARRAY_CLAMP=1`
reports anyway, with the warnings printed.

## Reproducibility

A single-threaded workload is exact: repeated runs give bit-identical cycles
and access counts, so a regression can be gated by requiring bit-identical
output from one run.

A parallel workload is timed by the model, not by the host's interleaving.
Every core and PE keeps its own simulated clock, counted from its ROI
baseline, and every NoC record and DRAM request is stamped on that
ROI-relative clock. A thread woken by another, or taking a lock word another
released, first moves its clock to max(own, the waker's or releaser's time)
and takes that core's origin, so threads joined by a synchronisation share
one time axis. A release made before the ROI baseline and taken after it
carries the releaser's origin of this ROI, not the one it had before it. At each phase barrier the records are folded at the
consistent cut, the earliest ROI-relative time over the cores still running
or waiting (sleeping, exited and vacated cores are exempt). Epochs of
`simulation.det_epoch_phases` phases (one by default) are frozen as they are folded, and an
access is priced from an earlier epoch's frozen per-pair NoC latency table
and DRAM service latency, read by epoch index from the access's own clock,
never from a live value (the DRAM replay has its own epoch, since 1.12.145; since 1.12.227 it is
set in cycles, `simulation.dram_epoch_cycles`, 10 000 by default). Since 1.12.123 the threads of
a shared-memory run, and since 1.12.126 the ranks of a thread-MPI run, take
their turns in a fixed order, so multi-threaded timing is the same in every
run (see [architecture.md](architecture.md#reproducibility)). The run time and every time-based power term use
the ROI's elapsed wall-clock time, the latest ROI end on the cores' own
clocks (a message-passing rank's ROI starts where it leaves the kernel-entry barrier, since 1.12.199); for
message-passing ranks on the host cores (a no-offload baseline), the global phase clock from the entry barrier's
release to the last rank's arrival at the closing barrier. See [network.md](network.md) and the YAML reference
(`simulation.det_epoch_phases`).

# PE-side address translation (SE mode)

(1.14.21) A processing element can translate the address of each of its loads and stores. The translation is a timing and
traffic layer, not a renaming of the address space: each access goes through a data TLB, a TLB miss walks x86-64 page tables, and
the walk's reads and writes go through the element's own memory interface, so the device's memory and network models price
them like any other access. The data access itself keeps its guest address, so the scratchpad and stack windows, the per-rank
program image, the first-touch placement and the measured data statistics work as without translation.

It is off by default, and a run without the block is bit-identical to one from a build without the feature. It applies to
`pim.pe.type: alu_core` in SE mode (`os: none`); the block is refused for the other PE types and with `os: linux`, where the
PEs translate through the guest's own page tables.

## Turning it on

```yaml
system:
  devices:
    - name: device
      pim:
        pe:
          type: alu_core
          count: 8
          translation:
            enabled: true          # the only required key; every other value is the preset's
        placement: { level: BANK }
      memory: { technology: HBM3 }
```

`examples/translation_on.yaml`, `translation_highend_local.yaml` and `translation_replay.yaml` are runnable. The keys are in
[yaml_reference.md](yaml_reference.md#processing-elements-pimpe) (`pim.pe.translation.*`); the defaults come from
`params/translation/pe_default.yaml`, with the source of each value in its comments and in [sources.md](sources.md#pe-address-translation-11423).
A preset is a file: `pim_highend` adds a second-level TLB, and a study with its own numbers adds a file of the same shape beside it
and names it with `preset`.

## What is translated

Every load and store of the element that reaches its memory interface. Not translated:

- accesses inside the scratchpad window, the DMA engine's command block, and the element's own stack when it is in the scratchpad
  (they never reach the memory interface);
- the copy loop of a staging window, whose cost is charged in bulk on the link, and accesses made while the PE is parked in an
  MPI communication window (the memory interface prices and counts nothing there);
- an address above the guest's reservation (512 GiB), which nothing maps (counted as `xlBypass`);
- the instruction fetch: a PE's instructions are not modelled as memory traffic, so there is no instruction TLB.

A scratchpad DMA transfer translates the memory side of the transfer once for each 4 KiB page it covers.

## The model

**The TLB.** One data TLB of `l1_sets` x `l1_ways` entries for 4 KiB pages: the set is the page number modulo the sets, and the
least recently used way is replaced (an invalid way is filled first). A lookup costs `l1_hit_cycles` PE cycles, in series with the
access. An optional second level (`l2_sets` x `l2_ways`, `l2_hit_cycles` more cycles) is looked up on a first-level miss and
refills the first level; a walk fills both. Each entry remembers whether its page's dirty bit is set.

**The walk.** A miss in every level walks the page tables. The walk caches (`pwc.pml4`, `pwc.pdpt`, `pwc.pd` entries, fully
associative, least recently used) hold the upper-level entries: the longest prefix they hold decides which levels the walk skips,
and the walk always reads the leaf entry. The levels it reads are read top down, each read starting when the one before it
returned, and each is an access of this PE: its own access charge, then the memory interface. The walk caches' lookup costs
`pwc.hit_cycles` once per walk. Table entries are not cached (a PE has no data cache): every read goes to the memory.

**The tables.** The x86-64 format: 4 levels, 8-byte entries, 9 index bits per level, 4 KiB pages. There is no allocator: the entries
are at synthetic addresses in a region at 1 TiB, above the guest's address space, and the address of the entry that maps a page at
any level is a function of the page number alone, so neighbouring pages' entries share 64-byte lines exactly as in a radix table
(8 leaf entries to a line). The data statistics (the measured DQ and fabric wire activity) read those lines as x86-64 entries: a
leaf entry maps its page onto the frame of the same number, a non-leaf entry points at its table page.

**Accessed and dirty bits.** With `walk.ad_writes` (the default) the walker writes the leaf entry (one page-table write through
the memory interface) when a page is first accessed and when it is first stored to: one write if the first access is a store, two
if a load comes first. The state is per PE: a page that k PEs touch is written up to 2k times, the over-count of keeping no
state shared between PEs (below).

**Faults.** `faults: pin` (the default): every page is present. `faults: replay`: a PE's first touch of a page no element has
touched is a fault. The walk reads its entries and ends at the missing page; the PE then waits `report_ns + service_ns +
replay_ns`, and walks again (the walk caches are warm: the leaf is read alone) before the access completes and the page's bits
are written. SE mode has no kernel to time, so `fault_config.service_ns` has no default and is required with `replay`. "Touched"
is the first-touch table that already places every page, so a page the program wrote before the ROI is present. A page two PEs
first touch in the same phase follows host order, as the placement of that page already does.

**Before the ROI.** The pre-ROI fast phase runs no translation. The pages it touches are present, accessed and dirty when the ROI
starts, and the TLB and the walk caches are empty: `simulation.roi_start: cold` (the default) empties them at the region's start
too, so a timed pre-ROI phase leaves nothing behind; `roi_start: warm` keeps what it left.

## Where the tables are

`page_table` puts the table pages on the device's units:

| Value | The unit of a page-table line |
|---|---|
| `interleaved` (default) | table pages spread page by page over all the units, as a kernel that allocates tables without locality does |
| `local` | the unit the walking PE is attached to: a walk never crosses the network, the least a walk can cost |
| `central` | one unit, `central_unit`, for every PE: a hot spot |

All three are a function of the address and the accessing PE only. A first-touch claim of table pages would make the unit of a
page two PEs walk depend on which walked first, and would count them as the claimant's data pages (`ftPages`, the capacity), so
the tables take no part in the first-touch placement. The rows of the lines fold by address.

## What a run reports

- A `[config]` line with the preset and the resolved values, and one line per PE core.
- Each translating PE's core group has the ROI counters `xl*`: `xlLookups`, `xlL1Hits`, `xlL2Hits`, `xlMisses`, `xlWalks`,
  `xlPwcHitPd` / `Pdpt` / `Pml4`, `xlPteRdL1` .. `L4` (reads by level), `xlPteRdRemote`, `xlPteWr`, `xlPteWrRemote`, `xlFaults`,
  `xlBypass`, and the cycles `xlTlbCycles`, `xlWalkCycles`, `xlAdCycles` and `xlFaultCycles`, which add up to `xlCycles`. A
  translation that misses every level is a *miss*; a *walk* is one pass through the tables, so a replayed fault makes two walks
  of one miss.
- Each PE memory interface has `pageWalkRd`, `pageWalkWr`, `pageWalkRemote` and `pageWalkReplayed`: the page walkers' requests
  (`MemReq::PAGEWALK`) that reached it, those outside the issuing PE's unit on the path `access()` takes, and those recorded in
  the DRAM epoch replay. They are registered only when a PE translates.
- At the end of the run, `[xlate]` lines: one per PE (its counters, the mean walk in cycles, the share of its busy cycles spent
  translating), the total, and the page walkers' requests as the memory interfaces and the replay saw them.

The walk is in the traffic counters like any access: the memory interfaces' `rd + wr` equal the translated accesses plus
`xlPteRd*` plus `xlPteWr`, and the DRAM replay's records equal `rd + wr`.

## Power and area

With translation on the PEs' TLBs and walk caches are priced with CACTI 7 at the PE's node and added to the PE core (their
energy and leakage to the core's power, their area to the core's and the total; nothing is added when translation is off). Each
array's `[power]` line gives its geometry, energies, leakage, area and accesses:

- **The data TLB, each level:** a set-associative RAM of `sets` rows, a row holding its ways' entries; a lookup reads one row
  (the compare is in the read) and a fill writes one entry. A fully associative level (one set) is a CAM searched by a lookup.
  An entry is the virtual page number less its set index (36 bits of a 48-bit address, less log2 of the sets), the frame (36 bits)
  and 5 state bits (valid, writable, user, accessed, dirty). Reads are the translated accesses; fills are the first-level misses
  (the second level is read on those, and written when a walk completes).
- **The walk caches:** a CAM each on the part of the page number above its level (9, 18, 27 bits), holding the next table's
  frame (36 bits) and a valid bit. A walk searches each once; each level the walk read writes its entry.
- **The walk's reads and writes** are in the DRAM and NoC energy already, as accesses.

CACTI builds no array below 64 bytes, so a walk cache of 2 or 4 entries is priced as the 64-byte array and says so (an upper
bound for that array). McPAT's own DTLB stays at its 1-entry floor with no accesses, as for every device element (McPAT cannot
omit it). A PE on a DRAM die keeps McPAT's DRAM-periphery factors for its other structures; these arrays use the CACTI numbers
of the node.

## Determinism

Every state a walk reads or changes is per PE: the TLB levels, the walk caches and the PE's knowledge of its pages' bits. Nothing
is shared between PEs, there is no lock, counter or allocator in the hot path, and the table entries are functions of the page
number. Repeated runs are bit-identical; the checks are in the next section. The one thing that is not a function of the PE's own
history is `faults: replay` on a page two PEs first touch in the same phase (above).

## Checking the model by hand

The cells below are 8-byte reads of one word of each of K consecutive 4 KiB pages, R passes, with the default TLB (16 sets x 4
ways = 64 entries, reach 256 KiB) and walk caches 2 / 4 / 32. The first walk reads four levels, the next ones in the same 2 MiB
region read the leaf alone, and a new 2 MiB region adds one level-2 read:

| Pages x passes | Per set | Misses | Page-table reads |
|---|---|---|---|
| 48 x 4 | 3 pages, resident | 48 (the first pass) | 48 + 3 |
| 64 x 4 | 4 pages, the capacity | 64 | 64 + 3 |
| 128 x 4 | 8 pages, cycled in order: least-recently-used thrashes | 512 (all) | 512 + 3 |
| 64 pages 64 KiB apart x 4 | all 64 in one set | 256 (all) | 256 + 5 (the level-4 and level-3 entries once, a level-2 entry for each of the three 2 MiB regions) |

A random pointer chase over P pages misses with probability `1 - ways / (P / sets)`, about `1 - 64 / P` for the default TLB. Stores
make the walks write: with `ad_writes`, K pages first touched by a load and then stored to are written 2 x K times, by stores
alone K times. `tests/translation/translation_unit.cpp` builds against `translation.h` alone and checks these counts, the entry
addresses and line sharing, the TLB's and the walk caches' replacement, the walk plan and the configuration reader:

```bash
g++ -std=c++17 -O2 -I external/zsim/src tests/translation/translation_unit.cpp -o translation_unit && ./translation_unit
```

`tests/translation/xl_probe.cpp` and `xl_probe_mt.cpp` are the page-touching workloads (one region, or one per thread) to run
under the simulator and compare with the table.

## Limits

- 4 KiB pages only (`page_size: 2m` is refused); one data TLB, no instruction TLB; no ASID, no invalidation by another agent.
- Accesses are attributed to the page of their address: a load or store has no size at the point it is translated, so one that
  crosses a page is translated for its first page.
- Accessed and dirty state is per PE, so shared pages are written more than once. The pre-ROI fast phase marks a page accessed and
  dirty for the PE that touched it; another PE that first touches the page in the ROI writes the bits itself.
- The tables take no capacity and no first-touch claim, and their rows fold by address.
- The replay prices a read at its interface's measured service latency, so a walk read and a data read of one memory interface
  are priced alike. When a few memory interfaces hold the hot data of many PEs, the PEs' translation time can hide behind the
  queue at that memory: the run time of such a cell may not move although every PE's own time does.
- SE mode and `alu_core` PEs only. Run on DRAM (DDR5, HBM3) and SRAM devices; the NVM technologies go through the same memory
  interface and are not among the runs it was checked on. The scratchpad's DMA engine translates; the message engine and the
  processing-using-memory commands do not.

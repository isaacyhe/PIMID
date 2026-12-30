// part_records.h -- shipped parameter records (the values that used to be
// bound into the code), loaded at startup.
//
// 1.11.94 ( "we should not bind the sim and param hard",
// /16/22): a calibrated set is ONE record per part, all
// fields required, provenance beside each value, selectable or replaceable as
// a whole, never patched per field. 1.11.94 was STEP 1 of the two-step
// migration: the loader read the record AND cross-checked every field against
// the code tables that still held the same values. 1.11.101 is STEP 2: the
// code tables are gone and the record is the single source -- the CACTI
// wrapper's generation, feature size and density, the Ramulator wrapper's
// preset names, channel count and dies per stack, the energy model's refresh
// ladder and channel width, and the die population all read the registry
// below. A missing record, a missing field or an inconsistent record refuses.
#ifndef PIMID_PARAMS_PART_RECORDS_H
#define PIMID_PARAMS_PART_RECORDS_H

#include <map>
#include <string>
#include <vector>
#include <cstdint>

namespace pimid {
namespace params {

/* One rung of a refresh ladder: tREFI is multiplied by `factor` when the
 * operating temperature is above `above_c` (JEDEC temperature-compensated
 * refresh); rungs are listed in ascending temperature. */
struct RefreshRung { double above_c; double factor; };

/* 1.11.104 (IDD-RECORDS step 1): the part's
 * measured data, transcribed into the record with its source beside each
 * value. In this release the energy model still prices from its code table
 * and CROSS-CHECKS every record value against it at registration (a
 * mismatch refuses); step 2 (1.11.105) deletes the table. */
struct IddRow {
    bool has_fine = false; double fine_idd5 = 0.0, fine_ipp5b = 0.0, fine_trfc_ns = 0.0, fine_trefi_ns = 0.0; std::string fine_source;   // (1.14.30): fine granularity refresh (optional block fine_refresh)
    double vdd = 0.0;
    double idd0 = 0.0, idd2n = 0.0, idd3n = 0.0, idd4r = 0.0, idd4w = 0.0, idd5 = 0.0, idd2p = 0.0;   // mA, the row's basis
    double trfc_ns = 0.0, trefi_ns = 0.0;
    std::string source;
    bool has_iddq = false; double iddq3n = -1.0, iddq4r = -1.0, iddq4w = -1.0, vddq = -1.0; std::string iddq_source;   // VDDQ rail, when published
    /* 1.12.18: optional iddq.wr_includes_rtt_wr (+ wr_rtt_source):
     * IDDQ4W was measured with the DRAM's RTT_WR enabled, so the write DC
     * termination current is inside it. */
    bool iddq_wr_includes_rtt_wr = false; std::string iddq_wr_rtt_source;
    bool has_ipp = false;  double ipp2n = -1.0, ipp3n = -1.0, vpp = -1.0; std::string ipp_source;                      // VPP rail, when published
    double ipp0 = -1.0, ipp4r = -1.0, ipp4w = -1.0, ipp5b = -1.0;   // 1.12.18 (bug 3b): the VPP active rows, when published (optional in ipp)
    /* (1.12.79) optional idd.standby_clock: the standby currents (IDD2N/IDD3N and their IPP pair) of a row measured at a
     * faster clock than the one modelled, scaled by modelled / measured rate for the BACKGROUND only (power-down,
     * refresh and the activate/burst baselines keep the row). 1.0 = none. */
    double standby_clock_scale = 1.0; std::string standby_clock_source;
    /* 1.12.18 (bug 2b/8a): the I/O-equivalent share inside idd4r / idd4w of a
     * row that carries one (optional block idd.io_share). */
    bool has_io_share = false; double idd4r_io = -1.0, idd4w_io = -1.0; std::string io_share_provenance, io_share_source;
    /* 1.12.18 (Re-derive I/O share): an io_share ANCHORED on a published
     * I/O energy carries the anchor (pJ/bit per direction) and the channel rate its mA were computed at.
     * The loader checks idd4r_ma = anchor_read_pj_bit x channel_gbps / vdd (and the write) to 0.05 mA,
     * and the energy model prices a DQ-crossing access's I/O at this share. All four keys or none. */
    bool io_share_anchored = false; double io_anchor_rd_pj_bit = -1.0, io_anchor_wr_pj_bit = -1.0, io_channel_gbps = -1.0;
    std::string io_anchor_source;
};
/* (1.12.88): the part's IDD currents vs temperature (optional idd_temperature block). form LINEAR_STANDBY: the
 * standby currents move by a published slope in mA per degree C from the temperature they were measured at,
 * held at the ends of the measured range; IDD0 and IDD5 move with IDD2N, IDD4R and IDD4W with IDD3N (the
 * activate, burst and refresh excesses stay as measured). form STEP_ABOVE: above above_c each listed current
 * takes its published derating factor; IDD5 moves with IDD2N. No block: the currents are temperature-flat. */
struct IddTemperatureRec {
    bool valid = false;
    std::string form, provenance, source;
    double reference_c = 0.0, lo_c = 0.0, hi_c = 0.0;          // LINEAR_STANDBY
    double slope_idd2n = 0.0, slope_idd3n = 0.0, slope_idd2p = 0.0;   // mA per C, per the record's basis
    double above_c = 0.0;                                       // STEP_ABOVE
    double f_idd0 = 1.0, f_idd2n = 1.0, f_idd3n = 1.0, f_idd4r = 1.0, f_idd4w = 1.0, f_idd2p = 1.0;
};
struct IddBlock {
    std::string basis;                 // "per device" | "per channel"
    int channels_basis = 1;            // the row's channel aggregation (HBM: the stack's channels)
    std::string provenance;            // MEASURED | CALIBRATED | DERIVED
    std::string idd3n_bank_state;      // ALL_BANKS | ONE_BANK | UNVERIFIED
    std::map<int, IddRow> by_grade;    // keyed by the data rate (DDR5: 3200 / 4800 / 5600); 0 = the single row
    /* (1.12.48): optional per-device-width rows (key "x4" | "x8" | "x16") of a single-grade
     * record: the single row with the width's own published columns replacing it (idd.by_width). */
    std::map<std::string, IddRow> by_width;
    double e_actpre_pj_override = -1.0;   // GDDR6: the IDD7-route activation energy, pJ
    /* second supply rails: the VPP share of an e_actpre_pj_override activation, pJ per IDD
     * unit, on the same route (GDDR6: IDD7 - IPP3N), at the maximum (not scaled by the activate factor). Needs
     * e_actpre_pj_override and an ipp row; refused together with ipp.ipp0 (that would price the VPP activation twice). */
    double vpp_actpre_pj_override = -1.0;
    double stack_floor_mw = -1.0;         // HBM: the per-stack static floor, mW
    /* 1.12.18: WHAT LOOP THE ROW'S idd0 IS. HBM records
     * must say ONE_PC_PER_TRC: one 1 KB pseudo-channel activation per tRC per channel, the
     * loop the SAFARI base ran. The JEDEC IDD0 loops (JESD235D Table 60, JESD238B.01
     * Table 85) activate PC0 AND PC1 every nRC, i.e. two pages per tRC; such a value
     * must be converted before it is entered (the loader refuses any other label). */
    std::string idd0_loop;
    /* 1.12.18: HBM activation VPP priced as a RATIO of the VDD
     * activate energy (Xilinx XPE 2023.1.2 HBM_Data VPP Activate / VDD activate (read)),
     * derived; alt_* is the other XPE stack column, printed beside it. Refused together
     * with an ipp.ipp0 row (that would price the VPP activation twice). */
    bool has_vpp_act = false;
    double vpp_act_ratio = -1.0, vpp_act_alt_ratio = -1.0;
    std::string vpp_act_device, vpp_act_alt_device, vpp_act_provenance, vpp_act_source;
    /* (1.12.142): HBM standby VPP priced as a RATIO of the VDD standby
     * power (Xilinx XPE 2023.1.2 HBM_Data 'Idle VPP Dynamic' / 'idle VDD dynamic'), derived;
     * alt_* is the other XPE stack column, printed beside it. Refused together with an ipp
     * row (that would price the standby VPP twice). */
    bool has_vpp_standby = false;
    double vpp_standby_ratio = -1.0, vpp_standby_alt_ratio = -1.0;
    std::string vpp_standby_device, vpp_standby_alt_device, vpp_standby_provenance, vpp_standby_source;
    /* 1.12.18: activate+precharge guard per 1 KB row, nJ (printed, never priced) */
    bool has_act_guard = false;
    double act_guard_lo = -1.0, act_guard_ceiling = -1.0, act_guard_hi = -1.0;
    std::string act_guard_source;
    /* 1.12.18 (floor option 2): like-for-like XPE background guard per stack, mW
     * (DRAM VDD + VDDQ + VPP rails; printed by readEnergyGuardLines, never priced) */
    bool has_bg_guard = false;
    double bg_guard_lo_mw = -1.0, bg_guard_hi_mw = -1.0;
    std::string bg_guard_source;
};
struct ComponentFactorsRec {           // typical / maximum per component; apply = false for a measured row
    bool apply = false;
    double standby = 1.0, standby_premium = 1.0, act = 1.0, burst_rd = 1.0, burst_wr = 1.0, refresh = 1.0, pd = 1.0;
    std::string source;
};
struct TerminationRec {                // DQ termination scheme and electricals; the formula stays in the tool
    std::string scheme;                // POD | SSTL | LVSTL | none
    double vddq = -1.0, ron_rd = 0.0, rtt_rd = 0.0, ron_wr = 0.0, rtt_wr = 0.0;
    std::string source;
};
struct IddqBandRec { bool valid = false; double lo = 0.0, hi = 0.0; std::string source; };   // HBM VDDQ I/O band, pJ/bit
/* 1.12.18: published whole-device read energy of older generations, a GUARD
 * printed against the model's derived total read energy (never priced, never tuned). */
struct ReadEnergyGuardRec {
    bool valid = false;
    struct Ref { std::string label; double pj_bit = 0.0; std::string source; };
    std::vector<Ref> references;
    double max_generation_gain = 0.0;   // expected band per reference: [(1 - gain) x pj_bit, pj_bit]
    std::string gain_source;
};

/* 1.12.25: a voltage variant of the part (record block 'variants'; memory.dram.ddr3_variant selects one). */
struct VariantRec { double vdd = 0.0, vddq = 0.0; std::string source; };
/* 1.12.25: one tRFC basis (record block 'trfc_bases'; memory.dram.trfc_basis selects one). */
struct TrfcBasisRec { double trfc_ns = 0.0; std::string source; };

/* (1.12.269): the die of a grade that runs on another die revision of the part (record block 'die_by_grade'). */
struct DieRec { std::string part, generation, density_source; double feature_nm = 0.0, density_mb_per_mm2 = 0.0; };

/* The DRAM part record. Field names mirror the YAML keys. */
struct DramPartRecord {
    std::string file;              // the record file that was loaded
    std::string technology;        // DDR3 .. HBM3 (canonical PIMID name)
    std::string part;              // vendor part or family name
    std::string vendor;
    std::string generation;        // vendor generation label (3x/2x, 1z, 1a, ...)
    double feature_nm = 0.0;       // the generation's feature size F
    int cell_factor_f2 = 0;        // cell area in F^2 (6 = buried wordline)
    double density_mb_per_mm2 = 0; // measured full-die density
    std::string density_source;
    std::string organization_preset;   // Ramulator org preset name
    std::string timing_preset;         // Ramulator timing preset name
    int channels = 0;              // channels the preset instantiates (HBM: per stack; DDR5: the two 32-bit sub-channels of one DIMM channel)
    int channel_width_bits = 0;    // 1.11.101: JEDEC data width of ONE channel; the DDR family's devices per rank = this / device width
    int stack_dies = 0;            // HBM core dies per stack (0 for non-stacked)
    /* (1.12.52) GDDR6 die count (clean fix): channels ONE die carries, for a non-stacked part.
     * 1 (default) for the DDR family and LPDDR5 (one x16 channel per die); GDDR6 2 (JESD250D 4.1, required in its
     * record). The die population, the per-die clock trunk and the placement capacity divide by it. */
    int channels_per_die = 1;
    /* (1.14.36): channels ONE rank spans (DDR5: a module's rank lies on both 32-bit sub-channels, 2). Required where a part that is not
     * stacked has more than one channel. The one queue of the simple controllers serves the whole rank: rank bus x this. */
    int channels_per_rank = 1;
    /* (1.12.276): the timing rules the DRAM replay applies to this part (required; the run's YAML overrides each, pim.mc.*).
     * bank_parallel.channel_is_device: the channel level is the device (GDDR6: no rank level), so at BANK and
     * BANK_GROUP placement the bank-parallel controller keeps its ACT-to-ACT, precharge-all and refresh timing there and
     * lifts only the column-to-column constraints; false: the channel level holds only the shared command bus.
     * activation_window: "enforce" holds the four-activate window (nFAW), "off" lifts it. */
    bool bank_parallel_channel_is_device = false;
    std::string activation_window = "enforce";
    /* (1.14.0): the bank-parallel controller's names in the replayed standard, Ramulator2's level and command names
     * (required, under bank_parallel): bank_level, the level a BANK placement's element owns; bank_group_level, a
     * BANK_GROUP placement's ("none": the standard has no bank groups, and a BANK_GROUP placement keeps the bank's
     * constraints as a BANK placement does); column_commands, the column commands whose data-bus, column-to-column and
     * turnaround constraints it lifts above the element's tier; activate_commands, the activates whose channel
     * command-bus occupancy it lifts. An empty list lifts nothing of that kind. */
    std::string bank_parallel_bank_level = "bank", bank_parallel_bank_group_level = "bankgroup";
    std::vector<std::string> bank_parallel_column_commands, bank_parallel_activate_commands;
    /* (1.14.22): the column cycle of one bank (required, under bank_parallel: own_column_cycle, a list; [] keeps none). A
     * processing element that owns a bank (BANK placement, or below) bypasses the shared bank-group I/O between different banks
     * of a group, the chip I/O and the channel bus, but not the column cycle of its own bank: two column commands of one
     * bank are spaced by the standard's same-bank-group column-to-column rules (read-read and write-write tCCD_L, write-to-read
     * tWTR_L). Each entry names a rule of the replayed standard's timing table: ramulator_level (the level that table holds it at),
     * from and to (the preceding and the following column commands) and source (the standard's section). The replay keeps
     * each such rule between the commands of one bank and lifts it between different banks, as it lifts the rest. */
    struct OwnCycleRec { std::string ramulator_level; std::vector<std::string> from, to; std::string source; };
    std::vector<OwnCycleRec> bank_parallel_own_column_cycle;
    /* (1.12.282): how a host page no element has placed is laid over the shared array when the device is the host's
     * memory (required; memory.controller.host_interleave_bytes overrides): 4096 = page by page on one unit; a power of
     * two from 64 to 2048 = chunks of that size over the bank groups first, then the banks, ranks and channels. */
    int host_interleave_bytes = 4096;
    /* (1.14.21): which levels of the part's in-memory network are shared buses (optional; absent = every level a
     * router). network.levels.<level> for the seven tree levels (subarray, bank, bank_group, chip, rank, channel,
     * system; an HBM channel is the chip slot): kind (bus | router); for a bus, ramulator_level (the standard's level
     * whose column-to-column constraints the bus carries), optional rank_switch_level (the level whose sibling
     * constraints apply when two bursts come from different nodes of it: the rank-to-rank switch), optional
     * lanes_level (the nodes of that level in one parent are independent copies of the bus: pseudo-channels), and
     * source (the standard's section). network.read_command / write_command name the standard's column commands. The
     * run uses these only when noc.levels_from_part is on; noc.levels.<level>.kind overrides each. */
    struct NetworkLevelRec {
        bool present = false;
        std::string kind = "router";
        std::string ramulator_level, rank_switch_level, lanes_level, source;
        std::string turnaround_level;   // optional: a second level whose read/write turnaround spacing this bus also carries (the standard keeps it there)
        int width_bits = 0;          // optional: the link width of this level with the in-memory network's buses (0: the tree's own)
        std::string width_source;    // where that width comes from (required with width_bits)
    };
    bool has_network_levels = false;
    std::string network_read_command = "RD", network_write_command = "WR";
    /* network.burst_timing: the name, in the standard's own timing table, of the time one data burst occupies the bus (DDR/HBM/GDDR:
     * nBL; LPDDR5: nBL16). Required with a network block: the code carries no list of names. */
    std::string network_burst_timing;
    NetworkLevelRec network_levels[7];
    /* network.attachment (optional): the standard's level an element placed at CHIP, RANK or CHANNEL owns (index 0, 1, 2).
     * The replayed controller keeps the constraints of that level and below and does not enforce the column rules of the
     * levels above it (the network's buses carry those), and the rank-to-rank switch between the element's own units, when
     * noc.levels_from_part is on. A placement with no entry cannot have buses above it. */
    std::string network_attachment[3];
    double die_capacity_gb = 0.0;  // HBM core die capacity (0 for non-stacked)
    std::vector<RefreshRung> refresh_ladder;
    IddBlock idd;                        // 1.11.104
    IddTemperatureRec idd_temperature;   // (1.12.88): optional
    ComponentFactorsRec component_factors;
    TerminationRec termination;
    IddqBandRec iddq_band;
    ReadEnergyGuardRec read_energy_guard;   // 1.12.18: optional (HBM3)
    /* 1.12.25 (DDR3): optional voltage variants and tRFC bases; 'variant' / 'trfc_basis' name the ones in force
     * (empty when the record has no such block) -- the record's idd rows and termination already carry them. */
    std::string variant_default, variant;
    std::map<std::string, VariantRec> variants;
    std::string trfc_basis_default, trfc_basis;
    std::string refresh_kind = "normal";   // (1.14.30): memory.dram.refresh_kind; "fine": the rows carry their fine_refresh values
    std::map<std::string, TrfcBasisRec> trfc_bases;
    /* (1.12.269): optional per-grade dies (DDR5: a grade sold on another die revision). The selected grade's die replaces
     * part, generation, feature_nm, density_mb_per_mm2 and density_source at load, so every reader of the record
     * prices the die the grade runs on; a grade not listed runs on the record's own die. die_grade: the grade whose
     * listed die is in force (0 = the record's own die). */
    std::map<int, DieRec> die_by_grade;
    int die_grade = 0;
    /* (1.12.61): optional data-dependent column-burst energy (data_pattern block).
     * ONES_LINEAR: factor 1 + k (f_ones - 0.5); DQ_TOGGLE_RELATIVE: pJ(dq, tsv, bg) / pJ(reference). */
    struct DataPatternRec {
        bool valid = false;
        std::string form, provenance, source;
        double read_ones = 0.0, write_ones = 0.0;
        double floor_pj_bit = 0.0, c_dq = 0.0, c_tsv = 0.0, c_bg = 0.0, tsv_rate = 0.5, bg_rate = 0.5;
        double ref_dq_rate = 0.5, ref_tsv_rate = 0.5, ref_bg_rate = 0.5;
        bool apply_to_writes = true;
    } data_pattern;
};

/* The directory the records are read from: $PIMID_PARAMS when set, else the
 * tree the binary was built from (PIMID_PARAMS_DIR, compiled in like
 * CACTI_DATA_DIR). */
std::string paramsDir();

/* Load params/dram/<tech>.yaml. Returns false with `error` set when the file
 * is missing, unreadable, or lacks a required field. Never substitutes. */
bool loadDramPartRecord(const std::string& tech, DramPartRecord& out, std::string& error);

/* 1.11.101 (step 2): the registry. checkDramPartRecords (main.cpp) loads the
 * record of every DRAM technology a run names and registers it; every former
 * code table reads it from here. dramPartRecord() REFUSES (exit 2) for a
 * technology no record was registered for: nothing is substituted. */
void registerDramPartRecord(const DramPartRecord& rec);
const DramPartRecord& dramPartRecord(const std::string& tech);
bool hasDramPartRecord(const std::string& tech);
/* 1.12.25: the run's choice of a record's voltage variant and tRFC basis ("" = the record's default), applied
 * whenever the record is loaded from then on (checkDramPartRecords sets it before it loads). A name the record
 * does not carry refuses at load. */
void setDramRecordSelection(const std::string& tech, const std::string& variant, const std::string& trfc_basis);
void setDramRecordRefreshKind(const std::string& tech, const std::string& kind);   // (1.14.30): "" or "normal", "fine"
/* (1.12.269): the run's DDR5 grade (MT/s; 0 = the record's own) for the record's die_by_grade, applied the same way. */
void setDramRecordGrade(const std::string& tech, int grade_mts);
/* 1.12.18: the data rate (MT/s) the record's timing preset names ("DDR5_5600B" -> 5600); 0 when the name
 * carries none. The one place a code site that is not a Ramulator wrapper reads the record's DDR5 grade. */
int dramRecordGradeMTs(const std::string& tech);
/* The record's internal consistency (there is no table left to compare
 * with): the channel width is a power of two from 16 to 256 bits, the ladder
 * rises in temperature with factors in (0, 1], an HBM record's die capacity
 * equals the named preset's stack capacity over its dies, and the
 * channel count equals the IDD row's basis the energy model prices with. */
bool validateDramPartRecord(const DramPartRecord& rec, std::vector<std::string>& errors);

/* One line stating the record in force (the only print-out; derivations stay
 * in the record file and the code comments). */
std::string describeDramPartRecord(const DramPartRecord& rec);

/* 1.11.95: the cache part record (params/cache/default.yaml): the geometry
 * every cache level is built and priced with. banks < 0 = the slice rule. */
struct CacheLevelRecord { int ways = -1; int line_bytes = -1; int banks = -1; };
/* The caches of a HOST core (cache record section `host`): size and associativity of each level, and the load-to-use
 * latency a load measures when it hits there (L1D, L2 in core cycles; the shared last-level cache in ns). The last-level
 * cache is shared and has one slice of `kb` per core of the host. */
struct HostCacheLevelRecord { int kb = -1; int ways = -1; int cycles = -1; double ns = -1.0; int slices = 1; };
struct HostCacheRecord {
    HostCacheLevelRecord l1d, l1i, l2, l3;
    bool l3_non_inclusive = false;   // host.l3.inclusion: non-inclusive (the L2s' evictions fill it) or inclusive
    int l3_cores_per_group = 0;      // host.l3.cores_per_group (optional): the cores that share one L3; 0 = every core
    int l3_index_hash = 0;           // host.l3.index_hash (optional, 1.14.27): 0 none (the low address bits pick a line's set), 1 h3 (a hash of the address)
    double l3_other_group_ns = -1.0; // host.l3.other_group_ns: what a line takes longer from another group's L3
    int l2_pair_prefetch = -1;       // host.l2.pair_prefetch (optional): the L2 completes 128-byte blocks; 1 yes, 0 no, 2 it fetches the next line instead, -1 the core record's host_prefetch.spatial
};
struct CacheRecord {
    std::string file, record;
    int slice_mb = 2;
    /* 1.11.101: a cache above max_slices x
     * slice_mb is REPLICATED slices -- area, leakage and energy scale with the
     * slice count; latency = one slice's CACTI access + the mean mesh hop
     * count to the home slice x home_hop_cycles. Up to the bound the slice
     * rule stays (one CACTI array of up to 32 banks). */
    int max_slices = 32;
    int home_hop_cycles = 2;
    CacheLevelRecord l1d, l1i, l2, l3;
    HostCacheRecord host;   // the host core's caches (the levels above are every other cache: a processing element's)
    const CacheLevelRecord& level(const std::string& name) const;   // "l1d" | "l1i" | "l2" | "l3"
};
/* Loads params/cache/default.yaml (PIMID_PARAMS honoured); false + error on a
 * missing file or field, or a value outside its range. */
bool loadCacheRecord(CacheRecord& out, std::string& error);
/* A named host preset (params/host/<name>.yaml, system.hosts[].preset): a processor's clock and its caches in the cache
 * record's `host` format (sizes, associativity, load-to-use latencies, L3 inclusion), and optionally the L3's total size.
 * A host with a preset takes them for every key its configuration does not give. */
struct HostPreset {
    std::string name, file, record;
    double frequency_mhz = -1.0;
    int l3_kb = -1;          // the L3's total size (KB) when the processor's L3 is not one slice per core; -1 = slices
    HostCacheRecord host;
    /* system mode (os: linux) only: the TLB geometry (l1_sets, l1_ways, l2_sets, l2_ways) and the user-mode instruction
     * cycles (iret, xsave, xrstor, verw) of the processor, handed to the plugin as PIMID_SYS_* variables; -1 = the os
     * record's */
    int tlb[4] = {-1, -1, -1, -1};
    int user_cycles[4] = {-1, -1, -1, -1};
    /* (1.14.26): memory_controller.address_map (bitslice | fold5 | intel4 | amd_df4): the host's memory address map; "" = the technology's */
    std::string address_map;
};
/* The PIMID_SYS_* variables a preset's system-mode fields set (name, value), in a fixed order; empty without them. */
std::vector<std::pair<std::string, std::string>> hostPresetSystemVariables(const HostPreset& p);
/* Loads params/host/<name>.yaml (PIMID_PARAMS honoured); false + error (naming the presets shipped) otherwise. */
bool loadHostPreset(const std::string& name, HostPreset& out, std::string& error);
/* The slice rule: clamp(size_kb / (slice_mb * 1024), 1, 32). */
int cacheBanksSlice(int size_kb, int slice_mb);
std::string describeCacheRecord(const CacheRecord& rec);

/* 1.11.97: the core part record (params/core/default.yaml): the front-end
 * penalties, wrong-path fetch width and retire width of the two decoded
 * timing cores. A field a core type does not carry stays -1. For in_order,
 * retire_width -1 means "issue" (retires what it issued). Derivations of
 * every value are in the record file. */
struct CoreTypeRecord {
    int mispredict_penalty_cycles = -1;   // mispredict: in_order execute-depth bubble; ooo TOTAL redirect cost from resolution (1.12.0)
    int resteer_penalty_cycles = -1;      // BTB/RAS target resteer, decode depth (in_order)
    int fetch_width_bytes = -1;           // fetch bytes per cycle: ooo wrong-path step; both: a PE's instruction-cache read width (1.12.71)
    int retire_width = -1;                // commit width McPAT prices; in_order: -1 = issue width
    int rep_strings_held = 1;             // (1.14.71) ooo: the lines of a REP string hold queue, reorder-buffer and fill-buffer entries (1), or nothing (0)
    int l1d_fill_buffers = -1;            // (1.12.189) ooo: a processing element's L1D fill buffers (-1: not carried)
    /* 1.12.1: the in-order element's branch predictor, "pag" |
     * "none" (in_order only; ooo always runs its PAg). A config sets it per
     * element (pim.pe.branch_predictor, devices[].pim.pe.branch_predictor,
     * hosts[].branch_predictor); this is the value where none is set. */
    std::string branch_predictor;
    /* 1.12.18: the first-level TLB geometry of the core the
     * timing model mirrors (ooo only; -1 = not carried). Derivation and
     * citations in params/core/default.yaml. */
    int itlb_entries = -1, itlb_large_entries = -1, dtlb_entries = -1, dtlb_large_entries = -1;
    int tlb_associativity = -1, stlb_entries = -1;
};
/* The out-of-order window of a HOST core (ooo_host): reorder buffer, load and store queues, scheduler and L1D fill
 * buffers of the server core the host stands for, and whether a store leaves the ROB before its line is written.
 * A processing element's out-of-order core keeps the timing core's own window. */
struct HostOooRecord {
    int rob_entries = -1, load_queue_entries = -1, store_queue_entries = -1, scheduler_entries = -1, l1d_fill_buffers = -1;
    bool store_buffer = false;
};
/* The L2 hardware prefetchers of a HOST out-of-order core (host_prefetch): the streamer's stream count, distance and
 * prefetches per L2 lookup, the spatial (pair-line) prefetcher, and the L2 superqueue that bounds the misses in flight. */
struct HostPrefetchRecord {
    bool l2_streamer = false, spatial = false;
    int streams = -1, distance_lines = -1, prefetches_per_lookup = -1, superqueue_entries = -1;
};
struct CoreRecord {
    std::string file, record;
    CoreTypeRecord in_order, ooo;
    HostOooRecord ooo_host;
    HostPrefetchRecord host_prefetch;
};
/* Loads params/core/default.yaml (PIMID_PARAMS honoured); false + error on a
 * missing file or field, a value outside its range, an in_order
 * branch_predictor that is not pag or none (1.12.1), or an ooo retire_width
 * that is not the timing core's compiled ROB retire width. */
bool loadCoreRecord(CoreRecord& out, std::string& error);
/* The ROB retire width zsim OOOCore is compiled with (ReorderBuffer<128, 4>,
 * external/zsim/src/ooo_core.h). Restated here only to refuse a record that
 * disagrees with the timing core; the template is the authority. */
constexpr int kOooRobRetireWidth = 4;
std::string describeCoreRecord(const CoreRecord& rec);

/* (1.14.16) Per-ISA micro-op profiles (params/isa/<isa>.yaml): for every
 * instruction class the latency, the execution ports it may issue on and the
 * occupancy of a non-pipelined unit, for the in-order and the out-of-order
 * core model, plus the accumulate-forwarding latency of the FMA classes.
 * A class a model does not list takes that model's GENERIC entry. */
struct IsaClassRecord {
    int latency = -1;      // cycles
    uint32_t ports = 0;    // bit mask, p0 = bit 0 .. p31 = bit 31 (zero until set)
    int occupancy = -1;    // cycles a non-pipelined unit stays busy
    int acc_latency = -1;  // FMA accumulate forwarding latency (0: none)
};
struct IsaModelRecord {
    std::map<std::string, IsaClassRecord> classes;
    /* (1.14.17) The model's documented micro-op rules: micro_fusion is the
     * micro-fusion of a load+op pair into one front-end micro-op, macro_fusion
     * the fusion of a flag-setting instruction and the following Jcc. Both
     * default false: a profile that does not state the rule does not get it. */
    bool micro_fusion = false;
    bool macro_fusion = false;
    /* (1.14.20) The residual cost of an explicit x86-64 fence, flush or microcoded state instruction, by kind
     * (isaFenceKindNames()): cycles beyond what the core model's own waits for the kind produce. A kind that is
     * absent costs 0 beyond them. */
    std::map<std::string, int> fence_cycles;
};
struct IsaProfileRecord {
    std::string file, isa;
    IsaModelRecord in_order, ooo;
};
/* The profile class names, in the order the emitter uses (the zsim parser
 * accepts them by name; this order is documentation and table order). */
const std::vector<std::string>& isaProfileClassNames();
/* (1.14.20) The kinds of explicit fence, flush and microcoded state instruction that a profile's `fence_cycles` prices:
 * lfence, mfence, sfence, clflush, clflushopt, clwb, xsave (XSAVE, XSAVEOPT, FXSAVE), xrstor (XRSTOR, FXRSTOR). */
const std::vector<std::string>& isaFenceKindNames();
/* Loads params/isa/<isa>.yaml (or `file`, a name under params/isa/) and
 * validates every entry against the class and port names. */
bool loadIsaProfile(const std::string& isa, const std::string& file, IsaProfileRecord& out, std::string& error);
/* The wire form PIMID emits to zsim: NAME:latency:ports:occupancy:acc for
 * every class the profile lists; a class it omits takes the model's GENERIC
 * entry. */
std::string renderIsaProfile(const IsaProfileRecord& rec, bool in_order);

/* (1.14.20) The compute unit's class-model presets (params/compute_unit/<name>.yaml): the cost, in cycles, of one
 * pass of each instruction class (pim.pe.compute_unit.model: class; docs/cores.md). A V-bit vector operation on a
 * W-bit unit takes ceil(V / W) passes of its class's cost; a scalar operation takes one. A preset names every class. */
struct ComputeUnitRecord {
    std::string file, record;
    std::map<std::string, double> cycles;   // class name -> cycles per pass
};
/* The class names, in the order the wire form lists them (the zsim parser takes them by name). */
const std::vector<std::string>& computeUnitClassNames();
/* Loads params/compute_unit/<name>.yaml (PIMID_PARAMS honoured; `name` is a file stem, no path). False + error on a
 * missing file, a missing, unknown or non-numeric class, or a cost outside 0..1000000. */
bool loadComputeUnitPreset(const std::string& name, ComputeUnitRecord& out, std::string& error);
/* The wire form PIMID emits to zsim: name:cycles for every class, in the class order. */
std::string renderComputeUnitCycles(const std::map<std::string, double>& cycles);

/* (1.14.21) The PE address-translation presets (params/translation/<name>.yaml; pim.pe.translation.preset): the data TLB
 * levels, the walk caches, the walk model and the page-table placement of a PE in SE mode, each value with its source in
 * the file's comments. Every key is required; `v` maps a key's dotted name (tlb.l1_sets, pwc.pd, walk.ad_writes,
 * page_table, ...) to its scalar text. */
struct TranslationRecord {
    std::string file, record;
    std::map<std::string, std::string> v;
};
/* The keys a preset gives, in the order the file lists them. */
const std::vector<std::string>& translationRecordKeys();
/* Loads params/translation/<name>.yaml (PIMID_PARAMS honoured; `name` is a file stem, no path). False + error on a missing
 * file, a missing or unknown key, or a key that is not a scalar. */
bool loadTranslationPreset(const std::string& name, TranslationRecord& out, std::string& error);

/* The host-device link's load/store record (params/link/load_store.yaml): for every link class, the latency a host
 * load or store of one line in the device's memory adds over the same access to the host's own memory -- the link's
 * round trip and the protocol and port logic on both sides; the DRAM access itself is the device's controller's -- with
 * its source. A guest kernel's run (os: linux) whose device memory (its second memory node) is reached over the link
 * prices every node-1 access with its class's row; power.link.load_store_ns replaces the row for one run. */
struct LinkLoadStoreRow { double added_ns = -1.0; std::string source; };
struct LinkLoadStoreRecord {
    std::string file, record;
    std::map<std::string, LinkLoadStoreRow> classes;   // link class (power.link.link_type) -> its row
};
/* The link classes PIMID's link model distinguishes (power.link.link_type, system.network.links[].type); the record
 * carries a row for each. */
const std::vector<std::string>& linkClassNames();
/* Loads params/link/load_store.yaml (PIMID_PARAMS honoured); false + error on a missing file, class or field, or an
 * added latency outside 0..100000 ns. */
bool loadLinkLoadStoreRecord(LinkLoadStoreRecord& out, std::string& error);

} // namespace params
} // namespace pimid

#endif

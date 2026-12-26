#ifndef PIMID_MCPAT_WRAPPER_H
#define PIMID_MCPAT_WRAPPER_H

#include "common/types.h"
#include "power/component_table.h"   // (1.14.21) power.component_table
#include <string>
#include <memory>
#include <map>
#include <vector>

// Forward declarations for McPAT types
class ParseXML;
class Processor;

namespace pimid {
/* 1.12.18: the run's power.models.clock_network, set once after the YAML is
 * read (main.cpp); every McPATConfig built afterwards starts from it. */
inline bool& mcpatClockNetworkDefault() { static bool v = true; return v; }
/* 1.12.18: the run's power.models.vector_moves_split (bug 1b), set the same way. */
inline bool& mcpatVectorMovesSplitDefault() { static bool v = true; return v; }
/* 1.12.18: power.models.mcpat_fu_base_energy
 * (default false = removed), fpu_published, frontend_from_timing. */
inline bool& mcpatFuBaseEnergyDefault() { static bool v = false; return v; }
inline bool& mcpatFpuPublishedDefault() { static bool v = true; return v; }
inline bool& mcpatFrontendFromTimingDefault() { static bool v = true; return v; }
/* PIMID 1.12.18: power.models.
 * int_alu_published, clock_global_local, l1d_access_width, tlb_btb_measured
 * (all default true), set the same way. */
inline bool& mcpatIntAluPublishedDefault() { static bool v = true; return v; }
inline bool& mcpatClockGlobalLocalDefault() { static bool v = true; return v; }
inline int& mcpatClockLeafSinksDefault() { static int v = 30; return v; }   /* PIMID (1.12.30, F2): power.clock.leaf_cluster_sinks */
inline bool& mcpatL1dAccessWidthDefault() { static bool v = true; return v; }
inline bool& mcpatTlbBtbMeasuredDefault() { static bool v = true; return v; }
/* 1.12.29: power.models.fu_area_published (default
 * true): published functional-unit areas in the McPAT fork (logic.cc). */
inline bool& mcpatFuAreaPublishedDefault() { static bool v = true; return v; }
/* 1.12.18: power.models.mcpat_layout_energy_overhead
 * (default false = McPAT's layout area overheads do not scale array energy). */
inline bool& mcpatLayoutEnergyOverheadDefault() { static bool v = false; return v; }
/* 1.12.18: power.models.tlb_published_geometry (default true). */
inline bool& mcpatTlbPublishedGeometryDefault() { static bool v = true; return v; }
/* PIMID 1.12.18: power.models.idle_halt (a core
 * with nothing to run is halted: its whole clock tree is off) and
 * power.models.clock_die_trunk (one die-level clock trunk per die), both
 * default true, set the same way. The models live in the McPAT fork. */
inline bool& mcpatIdleHaltDefault() { static bool v = true; return v; }
inline bool& mcpatClockDieTrunkDefault() { static bool v = true; return v; }
/* 1.12.18 (sharer bits from the real child count):
 * power.models.sharer_bits_from_children (default true). */
inline bool& mcpatSharerBitsFromChildrenDefault() { static bool v = true; return v; }

/**
 * Wrapper class that adapts McPAT to PIMID's power model interface
 * Provides integrated power, area, and timing modeling for:
 * - CPU cores
 * - Caches (L1, L2, L3)
 * - NoCs (Network-on-Chip) -- N instances, one per hierarchy level
 * - Memory controllers
 * - PCIe (for co-sim transfers)
 */
class McPATWrapper {
public:
    enum class ComponentType {
        CORE,              // CPU core
        L1_CACHE,          // L1 cache
        L2_CACHE,          // L2 cache
        L3_CACHE,          // L3 cache (shared)
        NOC,               // Network-on-Chip (aggregate of all levels)
        MEMORY_CONTROLLER, // Memory controller
        PCIE               // PCIe controller
        /* 1.11.51 (N5): FULL_SYSTEM is GONE. It was declared and never
         * populated -- the E8-completed rollup lives inside the McPAT fork
         * (processor.cc, correct if anything reads the Processor object
         * directly), but no PIMID-side extraction ever filled this slot, and
         * a declared-but-empty system total invites someone to read zeros.
         * Consumers want getSystemPower()/getTotalArea(), which are real. */
    };

    struct PowerMetrics {
        // Dynamic power (W)
        double subthreshold_leakage;
        double gate_leakage;
        double power_gated_leakage = 0.0;  // 1.11.8: tool's gated endpoint (W)
        double runtime_dynamic;
        double total_leakage;
        double total_dynamic;
        double total_power;

        /* 1.11.57 (latent C026): `double total_energy;` -- commented "Energy
         * (nJ)" -- is DELETED from this struct, along with its
         * zero-initialiser.
         *
         * What was wrong: the field was declared, zero-initialised in this
         * constructor, and never assigned ANYWHERE. extractResults() fills
         * every other member of every PowerMetrics it builds and skips this
         * one, and the blob transported between the forked child and the
         * parent copies the struct verbatim, so a zero went in and a zero
         * came out. It nevertheless had a consumer that read it as a live
         * measurement: power_model_manager.cpp did
         * `metrics.total_energy_j = mcpat_metrics.total_energy;` -- assigning
         * a permanently-zero nanojoule field into a joule field, so a
         * PowerEstimate labelled MCPAT would have reported exactly 0 J of
         * energy for any component, with two independent errors (never
         * assigned, and nJ read as J) that happen to be invisible together
         * because zero times any unit conversion is still zero.
         *
         * Why it was invisible: PowerModelManager is compiled but never
         * instantiated -- grep for it outside its own .cpp/.h finds only the
         * CMakeLists line. main.cpp's real energy path is
         * McPATWrapper::getEnergyForPeriod(), which multiplies a measured
         * power by a caller-supplied period and is unaffected by any of this.
         *
         * DELETED rather than assigned, because there is no honest value to
         * assign: an energy needs a time base, McPAT's per-component
         * rt_power is already a power at the Processor level, and this struct
         * carries no period. A member that cannot be filled correctly must
         * not be left readable -- a zero read as a measurement is the exact
         * failure mode this project treats most seriously. The consumer was
         * fixed in the same change to derive energy from total_power_w and
         * the run's elapsed time, which is a quantity it does have. */

        PowerMetrics()
            : subthreshold_leakage(0.0)
            , gate_leakage(0.0)
            , runtime_dynamic(0.0)
            , total_leakage(0.0)
            , total_dynamic(0.0)
            , total_power(0.0)
        {}
    };

    /**
     * Per-hierarchy-level NoC configuration for McPAT.
     * Each level becomes a separate system.nocN component in the XML.
     */
    struct NoCLevelConfig {
        std::string name;         // e.g. "L0_PE_mesh", "L1_bank_bus"
        int type;                 // 0=bus, 1=router-based NoC
        int horizontal_nodes;
        int vertical_nodes;
        int input_ports;
        int output_ports;
        int flit_bits;
        double clock_mhz;
        double chip_coverage;     // fraction of chip area
        int vcs_per_port = 0;     // 1.11.97: vnets x vcs_per_vnet of the built fabric; 0 = the configured vcs_per_vnet alone
        /* 1.11.50 (L74): does this fabric level sit on the DRAM die? The
         * DRAM-periphery family transform follows this per level instead of
         * blanketing every level in the run: subarray..chip fabrics are on
         * the die; rank/channel/system fabrics are buffer-die or host-board
         * logic per the placement matrix. Default 1 = on die (the single-
         * fabric device case, which is what an unannotated level meant). */
        int on_dram_die;
        /* 1.11.93: the VC depth the ROUTER WAS BUILT WITH, which is what
         * McPAT prices. Garnet raises the configured noc.buffers_per_vc to
         * one whole data packet (576 b at the flit width: 5 at 128 b), and
         * the simulation ran on that. 0 = not known (no stats file): the
         * configured depth is priced and the level line says so. */
        int vc_buffer_entries = 0;
        /* 1.12.18: link pricing. A router level's up-links, and a
         * pass-through level, are described as a LINKS-ONLY instance
         * (routers_present=0, has_global_link=1). link_kind 0 = planar wire
         * (McPAT interconnect, CACTI wire model), 1 = TSV (CACTI-3DD,
         * Coarse). link_span_area_mm2 / link_parent_regions: the structure
         * the links span (die area, parent regions); McPAT derives the
         * length of one link from them (0 = McPAT's own mesh derivation).
         * tech_node_nm > 0: the process node this instance is priced at
         * (0 = the processor's). link_traversals >= 0 is the links'
         * measured activity (-1 = McPAT's upstream total_accesses);
         * tsv_die_crossings >= 0 the flit x dies-crossed count of a TSV
         * instance. PIMID passes structure and activity; the energy, length
         * and TSV arithmetic live in the McPAT fork. */
        int routers_present = 1;
        int has_global_link = 0;
        int link_kind = 0;
        double link_span_area_mm2 = 0.0;
        int link_parent_regions = 0;
        /* 1.12.23: 1 = the links span the processor's own area, derived in
         * the McPAT fork once the chip is built (a host crossbar's port wires);
         * 2 = a ring loop; (1.12.150) 3 = a flat 2-D mesh's tile pitch,
         * sqrt(link_span_area_mm2 / link_parent_regions) (the array the routers
         * sit over; the processor's area when 0), the regions being the tiles. */
        int link_span_processor = 0;
        /* (1.12.259): > 1 = a bus level whose bus arbitrates this many requesters (memory.local_path garnet_bus) */
        int bus_arbiter_ports = 0;
        /* the router's pipeline depth in cycles (the router latency the timing model ran); its
         * (stages - 1) x input ports x flit bits pipeline registers clock the router tree */
        int router_stages = 1;
        /* 1 = this level's routers sit in another level's stops and share their clock roots
         * (the die's clock trunk counts each stop once) */
        int clock_root_shared = 0;
        /* link_kind 2 = an off-package device-tree link that rides the
         * DRAM channel; priced at this energy per bit crossed (pJ/bit; < 0 = not set). */
        double link_io_pj_per_bit = -1.0;
        /* the stacked part's core supply (V) its TSV interface
         * switches at, from the part record (HBM3 1.1 V); < 0 = the run's logic Vdd. */
        double tsv_vdd = -1.0;
        /* measured 0->1 transitions per wire-bit per traversal of
         * this instance's wires; < 0 = not given. */
        double link_activity = -1.0;
        int tech_node_nm = 0;
        int64_t link_traversals = -1;
        int64_t tsv_die_crossings = -1;
        // Activity
        uint64_t total_accesses;  // packets at this level
        double duty_cycle;        // derived: total_accesses / total_cycles

        NoCLevelConfig()
            : name("noc"), type(1), horizontal_nodes(4), vertical_nodes(4)
            , input_ports(5), output_ports(5), flit_bits(128)
            , clock_mhz(1000.0), chip_coverage(1.0)
            , on_dram_die(1)
            , total_accesses(0), duty_cycle(0.0)
        {}
    };

    /**
     * Memory controller technology parameters for McPAT.
     * Auto-derived from memory technology or overridden via YAML.
     */
    struct MCTechParams {
        int peak_transfer_rate = 3200;  // MB/s, McPAT's unit (the YAML override mc.peak_transfer_rate is MT/s)
        int databus_width = 64;         // bits
        int number_ranks = 2;
        int number_mcs = 1;
        /* (1.12.132) the PHY energy per bit (pJ), read and
         * write; > 0 replaces McPAT's own PHY dynamic (never added to it). */
        double phy_pj_bit_rd = -1.0;
        double phy_pj_bit_wr = -1.0;
        /* The controller's STRUCTURE is one of the two published per-channel
         * controllers of Green et al., "PARE: A Power and Area-Efficient Memory
         * Controller for High-Bandwidth DRAM", MICRO 2026, whose synthesized
         * area and energy the paper reports (Table IV):
         *   channels_per_mc 1            one controller per channel (Sec. II,
         *                                Fig. 3: the controllers are replicated
         *                                per channel).
         *   req_window                   a HOST controller: the conventional
         *                                sorting FR-FCFS controller (SMC, Sec.
         *                                IV b), one read and one write queue of
         *                                16 entries per bank (8 + 8 for its
         *                                8-bank channel), each with its own CAM
         *                                and age-ordered arbiter; the banks are
         *                                those of the channel it serves (ranks x
         *                                bank groups x banks; an 8-high HBM3
         *                                stack's channel: 64). A PIM ELEMENT
         *                                controller: PARE itself (Sec. V-A), one
         *                                read and one write unified queue of 32
         *                                entries.
         *   req_cam_tag_bits             the SMC's CAMs compare the row address
         *                                (Sec. VIII-B a): the row bits of the
         *                                simulated part; PARE's compare the bank
         *                                ID (Sec. V-A): the bits of a bank of the
         *                                element's region. A memory without a row
         *                                buffer compares the line address.
         *   io_buffer 32                 the read and write buffers, at the
         *                                32-entry depth of the controller's input
         *                                queue (Sec. IV a); its serviced-request
         *                                queue, which serves the returning side as
         *                                the input queue serves the arriving one
         *                                (Sec. IV d), is taken at the same depth.
         *   block_size                   the transaction: the run's cache line
         *                                (the requests the memory receives).
         *   addressbus_width 48          the request address stored in each entry
         *                                (the physical_address_width the cores'
         *                                XML gives); the CAM compares the row bits
         *                                above, so this feeds no tag here. */
        int memory_channels_per_mc = 1;
        /* (1.12.209) the PHY's static power is charged by the caller (the measured
         * interface idle): McPAT's PHY leakage is not added; its area stays. */
        bool phy_static_external = false;
        int banks_served = 8;               // banks one controller sequences (PARE's channel: 8)
        bool unified_queues = false;        // true: PARE's unified read and write queues (a PIM element controller)
        int req_window_size_per_channel = 256;     // the transaction queues' entries
        int req_window_queues_per_channel = 16;    // SMC: one read + one write queue per bank
        int req_cam_tag_bits = 0;           // 0 = McPAT's address + opcode tag
        std::string req_cam_field;          // what the CAM compares ("row address", "line address")
        int io_buffer_size_per_channel = 32;
        /* (1.12.266): an SRAM/NVM element controller that posts writes (memory.write_buffer_entries): its write buffer's
         * entries (bus words) when more than the read buffer's, and its write queue's entries when more than the read
         * queue's (the two unified queues are then priced at their mean depth); 0 = as the read side */
        int write_buffer_size_per_channel = 0;
        int write_queue_entries = 0;
        int block_size_bytes = 64;
        int addressbus_width = 48;
    };
    /* The physical address width the generated XML gives the cores and the
     * memory controller's request entries. */
    static constexpr int kPhysicalAddressWidth = 48;

    /**
     * PCIe statistics for co-sim transfer power modeling.
     */
    struct PCIeStats {
        int number_units = 0;
        int num_channels = 0;
        double duty_cycle = 0.0;
        double total_load_perc = 0.0;
        /* 1.11.7: measured crossing activity + link description.
         * transferred_bytes drives McPAT's byte-based link dynamic;
         * link_clock_mhz replaces the hardwired 350; link_pj_per_bit is
         * chosen from linkEnergyPJPerBit() (cited per-link-type table). */
        double transferred_bytes = 0.0;
        double link_pj_per_bit = 0.0;
        int    link_clock_mhz = 0;   // 0 = legacy 350
        /* 1.11.29: the link CLASS, so the report names what it priced rather
         * than saying "PCIe" for a CXL/NVLink/UALink/interposer run. */
        std::string link_type_name = "pcie";
        /* 1.12.18: UCIe link class, priced INSIDE the McPAT fork
         * (iocontrollers.cc, PIMID 1.12.18). These are parameters only:
         *   link_class      0 legacy, 1 UCIe (power.models.ucie_link)
         *   ucie_package    1 advanced, 2 standard, 0 none
         *   lane_rate_gts   the class's published lane rate (specFor)
         *   phy_pj_per_bit  <0 = McPAT's UCIe table; >=0 = user override
         *   link_energy_end true at the end that prices the link once
         * link_clock_mhz 0 with lane_rate_gts > 0 asks McPAT to derive the
         * D2D controller clock (lanes x rate / (8 x 64 B FDI)). */
        int    link_class = 0;
        int    ucie_package = 0;
        double lane_rate_gts = 0.0;
        double phy_pj_per_bit = -1.0;
        bool   link_energy_end = true;
        /* 1.12.18 (two-node UCIe rows): process node
         * of the die the link sits on, which selects McPAT's UCIe energy row
         * (3 to 90; rows at 22 and 3; power.link.process_node_nm). 0 = not given: McPAT uses
         * its run's node. A structural parameter only -- the rows and their
         * arithmetic live in iocontrollers.cc. */
        int    link_node_nm = 0;
        /* (serial links calibrated): the link's measured idle (plugin) */
        double link_l0_idle_s = 0.0, link_l1_exits = 0.0, link_l1_exit_s = 0.0;
    };

    /* 1.12.18: what McPAT's link model reported, read back from the child
     * (ledger keys: link.controller = the McPAT controller's area, leakage
     * and -- legacy classes only -- dynamic; link.phy = the UCIe adapter+PHY
     * per-bit term). */
    struct LinkModelReadback {
        bool   ucie = false;
        double clock_mhz = 0.0;
        bool   clock_derived = false;
        double ucie_pj_per_bit = 0.0;
        double phy_joules = 0.0;
        double phy_w = 0.0;
        double ctrl_dyn_excluded_w = 0.0;
        /* 1.12.18 (two-node rows): McPAT's split, read back, no arithmetic */
        int    node_nm = 0;
        double analog_pj = 0.0;
        double digital_pj = 0.0;
        double tl_pj = 0.0;        // the transaction layer above the FDI
        bool   user_pj = false;
        double ref_ctrl_pj = 0.0;
    };
    const LinkModelReadback& getLinkModelReadback() const { return link_readback_; }

    /* 1.11.8: per-component power gating. pg_* mark components the
     * DESCRIBED DESIGN can gate (v7 spec: per-component flag, default
     * false); r_* are measured idle residencies (1 - activePhases/phases).
     * When any pg_* is set, sys.power_gating is emitted so McPAT/CACTI
     * compute the sleep-transistor gated endpoint, and extraction
     * interpolates leak_eff = active*(1-r) + gated*r per component.
     * All false => XML and results identical to 1.11.7 (gate invariant). */
    struct PGSpec {
        bool pg_core = false, pg_noc = false, pg_mc = false;
        /* 1.11.94: the shared caches' own flag; when unset they follow pg_core (today's wiring). */
        bool pg_cache_set = false, pg_cache = false;
        double r_core = 0.0, r_noc = 0.0, r_mc = 0.0;
        /* 1.11.18: the SHARED caches gate on their own
         * no-access signal, not on core retirement -- the power-gating spec says so, and
         * the counter (pgSharedCacheActivePhases) has been instrumented,
         * exported and parsed since 1.11.8 while L2/L3 were interpolated
         * with r_core. A core can retire from its L1s for long windows with
         * the LLC untouched, so the two residencies are genuinely different
         * numbers. Defaults to r_core when no shared-cache counter was seen
         * (single-level configs), which reproduces the old behavior. */
        double r_shared_cache = 0.0;
        bool   have_shared_cache = false;
    };
    void setPGSpec(const PGSpec& s) { pg_spec_ = s; }

    /* 1.11.7: per-link-type transfer energy, pJ/bit, PHY/link share only
     * (McPAT's ctrl term prices the controller logic separately -- no
     * double count). Unknown types return -1: caller must reject loudly or
     * use the user override knob (printed k-style).
     * 1.11.56: the scalar table that used to be listed here
     * (pcie_gen3 5.0, gen4 6.0, gen5 7.0, cxl 8.4, nvlink 1.3) is RETIRED and
     * has been since 1.11.40 -- it was still printed in this header as though
     * it were the live surface, which is how a reader would have concluded
     * that "cxl 8.4" was a sourced figure. The live surface is the band table
     * in linkEnergyBandPJPerBit(), whose entries carry their own provenance
     * strings; the only residue of the old scalars is the CXL coherence
     * delta, which that function warns about as unsourced. */
    /* 1.11.40: a physical rate is NOT one number. Every energy
     * per bit here is a point on a distribution that moves with process node,
     * operating point, and what the measurement included (PLL and clocking in
     * or out). Carrying a scalar asserts a precision no source supports, and
     * the collapse is where the information was lost: the UCIe entry had its
     * 0.25-0.5 range SOURCED and written into the comment, then returned 0.5.
     *
     * lo/hi are the published bounds. single_point marks an entry where only
     * one figure was found -- the band is then lo==hi and that is a statement
     * about OUR SOURCING, not about the hardware, so it is reported as such
     * rather than passing for a converged value. */
    struct LinkEnergyBand {
        double lo = -1.0;
        double hi = -1.0;
        bool   single_point = false;
        /* 1.11.56: is the LOW end a BOUND rather than an
         * achievable value? The gen4 entry's 1.93 pJ/bit is a
         * transmitter-only measurement, so no complete link can reach it --
         * the entry said so in prose while mid() quietly averaged it into
         * the number the XML was priced from (3.965 against a full-link
         * 6.0). A bound belongs in the reported band and NOT in the applied
         * scalar, which is what this flag separates. */
        bool   lo_is_bound = false;
        const char* provenance = "";
        bool valid() const { return lo > 0.0 && hi >= lo; }
        double mid() const { return 0.5 * (lo + hi); }
        /* The value actually applied to the model: the midpoint, unless the
         * floor is a bound, in which case the only end that describes a
         * complete link is the one to price from. */
        double applied() const { return lo_is_bound ? hi : mid(); }
    };
    static LinkEnergyBand linkEnergyBandPJPerBit(const std::string& link_type);

    /* The band's applied value (its midpoint, or its top when the floor is a
     * bound -- see LinkEnergyBand::applied). Kept because McPAT's interface
     * takes a scalar; every CALLER that reports a number must report the
     * band alongside it. */
    static double linkEnergyPJPerBit(const std::string& link_type);
    /* 1.11.29: does this link class carry an off-package SerDes? Drives
     * McPAT withPHY, which includes/excludes the SerDes area AND its
     * dynamic term. Interposer is parallel on-package: no SerDes. */
    static bool linkHasSerDes(const std::string& link_type);
    /* 1.11.34 (UCIe): lanes per PHY module for classes with their own module
     * structure -- interposer is 64 (advanced package). <=0 = use the user's
     * configured lane count. */
    static int  linkLanesPerModule(const std::string& link_type);
    /* 1.11.34: every class we model runs a transaction/data-link stack,
     * interposer included -- UCIe's D2D adapter carries PCIe/CXL flit mode. */
    static bool linkHasProtocolStack(const std::string& link_type);
    /* 1.11.29: per-lane SerDes rate (Gb/s) for the link class; <=0 when
     * unknown, which leaves the legacy 4 Gb/s rather than guessing. */
    static double linkSerDesLaneGbps(const std::string& link_type);
    /* 1.11.21 (E1+E2): the DRAM-periphery AREA factor is a ratio between two
     * columns of one CACTI table, and baseline_device names the denominator
     * (0 hp, 1 lstp, 2 lop, 3 lp-dram, 4 comm-dram).
     *
     * 1.11.56: the refusal contract stated here was FALSE, and
     * the .cpp had said the opposite three lines from the code. This claimed
     * a non-hp baseline was refused "for which fd/fl have no derivation";
     * the implementation accepts ANY baseline in 0..4 and derives all three
     * factors against that column, which is the whole point of the 1.11.21
     * rework and is what the shared caller in main.cpp now depends on (it
     * passes the user's power.mcpat_overrides.device_type straight through).
     * The header mattered here: a reader of this comment would have believed
     * that device_type: 1 on a family-1 placement at 22 nm could not be
     * priced, when in fact it is accepted and gives fa = 1.571 rather than
     * the hp 2.444.
     *
     * The ACTUAL contract: returns false only when the composition is
     * arithmetically impossible -- baseline_device outside 0..4, or a column
     * that the table does not populate at that node (lp-dram at 22 nm).
     * Callers REFUSE on false -- they must not price from it. */
    static bool periphFactorsFor(int dram_table_nm, int logic_node_nm,
                                 int baseline_device, int temp_k,
                                 double& fa, double& fd, double& fl,
                                 int periph_device = 4, int leakage_device = 4);   // PIMID 1.12.18 (per-die process): DRAM die family column
    /* 1.12.18: CV/I gate delay of CACTI device column dev_a over
     * dev_b at table_nm: (C_g_ideal + C_fringe) x Vdd / I_on_n. False when a
     * row or a column is missing/zero. */
    static bool deviceDelayRatio(int table_nm, int dev_a, int dev_b, double& ratio);
    /* (1.12.295): the published logic switching-energy ratio E(nm) / E(ref_nm), DeepScaleTool
     * (Sarangi and Baas, ISCAS 2021; the table external/mcpat/logic.cc applies to the
     * per-operation energies). False outside the table's 7-130 nm. */
    static bool logicEnergyRatio(double nm, double ref_nm, double& ratio);

    /**
     * Device profile: controls core microarchitecture type in McPAT XML.
     */
    enum class DeviceProfile {
        DEVICE_INORDER,  // machine_type=1, in-order PIM PE (default)
        DEVICE_ALU,      // machine_type=1, compute-unit datapath
        /* 1.9.37: ONE out-of-order model, host and device alike. A separate
         * device variant was briefly added and then withdrawn: an out-of-order
         * PROCESSING ELEMENT is hypothetical -- no shipping in-memory part has
         * one (UPMEM's element is deliberately in-order with many threads to
         * hide latency; the stacked-memory in-bank engine is command-driven
         * SIMD) -- so there is no silicon to calibrate a distinct device variant
         * against, and splitting the enum bought a name without a difference.
         * The out-of-order description remains characterised-core-shaped, which
         * for a hypothetical machine is the most defensible reference available.
         * Note it therefore carries an x86 decode flag; that is a known
         * inaccuracy for a device element, recorded rather than papered over. */
        OOO              // machine_type=0, out-of-order core (host or device)
    };

    /**
     * NoC activity statistics from Garnet simulation (legacy, kept for compatibility).
     * Used when setNoCLevels() is not called.
     */
    struct NoCActivityStats {
        uint64_t total_packets;
        uint64_t total_flits;
        uint64_t total_hops;
        uint64_t buffer_reads;
        uint64_t buffer_writes;
        uint64_t crossbar_traversals;
        uint64_t arbiter_events;
        uint64_t link_traversals;
        uint64_t total_cycles;
        double clock_mhz;

        NoCActivityStats()
            : total_packets(0), total_flits(0), total_hops(0)
            , buffer_reads(0), buffer_writes(0)
            , crossbar_traversals(0), arbiter_events(0)
            , link_traversals(0), total_cycles(0), clock_mhz(1000.0)
        {}
    };

    struct SystemConfig {
        // Core parameters
        int num_cores;
        double core_clock_mhz;
        int pipeline_depth;
        /* 1.9.36: parametric datapath description, used when the profile is
         * DEVICE_ALU. McPAT has only two core models -- OOO and Inorder
         * (basic_components.h:88) -- and NEITHER describes a processing element
         * that is a datapath rather than a processor. These parameters let the
         * generated description say what the element actually is instead of
         * borrowing an in-order core wholesale. */
        int  pe_lanes;         // 1 = scalar; W = W-wide SIMD
        /* 1.9.40: this is NOT its own configuration knob. It mirrors
         * alu_operand_width (pim.pe.operand_width), the width the TIMING model
         * already charges through ALUCore::operandWidth. 1.9.39 briefly gave the
         * power model a second name for the same physical quantity, parsed
         * separately -- so operand_width: 64 would have produced a 64-bit
         * datapath in timing and a 32-bit one in power. One quantity, one name.
         * Note the power model quantises to 32-bit granularity; a narrower
         * element warns rather than silently disagreeing. */
        int  pe_element_bits;
        bool pe_has_fp;        // three of five kernels are FP32, so normally true
        int  pe_imem_bytes;    // instruction store: ~128 B command file .. 24 KB
        int  pe_spm_bytes;     // 1.12.18: data scratchpad (0 = none)
        bool pe_spm_dma;       // 1.12.18: the scratchpad has a DMA engine (spm_staging dma)
                               // spans command-driven to fully programmable, and
                               // gates which kernels can run at all
        int issue_width;
        /* 1.11.97: McPAT's peak commit width. The timing core's
         * retire width from the core record (params/core/default.yaml
         * retire_width: ooo 4 = the ROB retire width; in_order "issue").
         * -1 = the issue width McPAT is handed (in_order "issue", and the
         * stage-less ALU / null elements, which the record does not
         * describe). Was commit_width = issue_width for every profile. */
        int commit_width = -1;
        int periphery_leakage_device = 4;
        /* 1.12.18: YAML power.models.clock_network (default true). Passed to
         * McPAT as sys param pimid_clock_network; the clock-network model
         * itself lives in the McPAT fork (external/mcpat/logic.h). */
        bool clock_network = mcpatClockNetworkDefault();
        bool vector_moves_split = mcpatVectorMovesSplitDefault();   // 1.12.18 (bug 1b)
        /* 1.12.18: passed to the McPAT fork as sys params
         * pimid_fu_base_energy / pimid_fpu_published and core param
         * pimid_ib_entries; the models live in the fork (logic.cc, core.cc). */
        bool fu_base_energy = mcpatFuBaseEnergyDefault();
        bool fpu_published = mcpatFpuPublishedDefault();
        bool frontend_from_timing = mcpatFrontendFromTimingDefault();
        /* PIMID 1.12.18: passed to the McPAT fork as sys params
         * pimid_int_alu_published / pimid_clock_split and as the dcache
         * output-width field; tlb_btb_measured selects the TLB/BTB access
         * statistics. The models live in the fork. */
        bool int_alu_published = mcpatIntAluPublishedDefault();
        bool clock_global_local = mcpatClockGlobalLocalDefault();
        int clock_leaf_sinks = mcpatClockLeafSinksDefault();   /* PIMID (1.12.30, F2) */
        bool l1d_access_width = mcpatL1dAccessWidthDefault();
        bool tlb_btb_measured = mcpatTlbBtbMeasuredDefault();
        bool fu_area_published = mcpatFuAreaPublishedDefault();   // 1.12.29: sys param pimid_fu_area_published
        /* 1.12.18: the first-level TLB geometry the core
         * record gives an OOO core (describeTimingCore(); 0 = none: McPAT's
         * 1-entry floor). Emitted only for a HOST core whose translations
         * are counted (the tlb_btb_measured rule); the associativity goes to
         * the McPAT fork as itlb/dtlb param pimid_assoc. */
        bool tlb_published_geometry = mcpatTlbPublishedGeometryDefault();
        bool layout_energy_overhead = mcpatLayoutEnergyOverheadDefault();   // 1.12.18; sys param pimid_layout_energy_overhead
        /* the out-of-order window McPAT prices (a host core: the core record's ooo_host; a processing element's out-of-order
         * core: the timing core's own 128 / 36 / 32 / 32) */
        int rob_entries = 128, window_entries = 36, load_buffer_entries = 32, store_buffer_entries = 32;
        int itlb_entries = 0, dtlb_entries = 0, tlb_assoc = 0;
        int stlb_entries = 0;   /* (1.12.129): the core record's second-level TLB (ooo.stlb_entries); dtlb param pimid_stlb_entries */
        /* PIMID 1.12.18: passed to the McPAT fork
         * as sys params pimid_idle_halt / pimid_clock_trunk; the models live
         * in the fork (logic.h ClockNetwork, processor.cc). */
        bool idle_halt = mcpatIdleHaltDefault();
        bool clock_die_trunk = mcpatClockDieTrunkDefault();
        /* PIMID 1.12.18 (per-die process): the LOGIC die's node
         * and CACTI device type when the components on it are priced apart
         * from the chip node (tech_node_nm / device_type), i.e. when the
         * DRAM-die components set the chip node; 0 / -1 = the chip's. The
         * per-die trunk's structure: the DRAM dies holding components, the
         * area of one (mm^2), the logic die's area (0 = McPAT's own). */
        int logic_die_node_nm = 0;
        /* PIMID 1.12.18 (per-die process): the DRAM die's periphery device
         * family, the CACTI column the area and dynamic factors are read from
         * (4 = comm-dram, the default; 3 = lp-dram). */
        int dram_periph_device = 4;
        int logic_die_device_type = -1;
        int dram_die_count = 1;
        double dram_die_area_mm2 = 0.0;
        double logic_die_area_mm2 = 0.0;
        /* 1.12.18: passed to the McPAT fork as L2/L3 param
         * dir_sharers (the cache's zsim children); false = McPAT's
         * number_of_cores. */
        bool sharer_bits_from_children = mcpatSharerBitsFromChildrenDefault();
        int arch_int_regs = 32, arch_fp_regs = 32;   // 1.11.94: McPAT architectural register files   // 1.11.94 (knob): CACTI column for the DRAM-periphery leakage ratio (4 = comm-dram)
        int num_alus;
        int num_muls;
        int num_fpus;
        /* 1.11.51 (L215/L223): soft-float emulation cycles per FP op, for
         * the FPU-less energy fold (see the FU-stat emission). 0 = none. */
        int fp_emul_cycles = 0;

        /* 1.9.32: reference class. McPAT prices a die against one of two
         * measured populations. The default one is server processors -- the
         * undifferentiated-core term is a curve fitted to Niagara, Niagara2,
         * Merom, Penryn, Prescott and Opteron die photographs, the functional
         * units carry desktop areas, and the wires are top-level global. The
         * other is embedded parts, calibrated to ARM and to Sandia's
         * parametrized processor study.
         *
         * A processing element sitting on a memory die is not a fragment of an
         * Opteron. This flag selects the embedded population for device scope
         * and leaves host scope on the server one, which is what the host
         * actually is. It was never emitted before, so every element in every
         * sweep was priced as server silicon by omission rather than by
         * choice. */
        bool device_scope;

        // Cache parameters
        uint64_t l1i_size_bytes;
        uint64_t l1d_size_bytes;
        uint64_t l2_size_bytes;
        uint64_t l3_size_bytes;
        /* 1.11.95: the geometry McPAT prices
         * each level with -- associativity, line, bank count and hit latency
         * (cycles at the core clock) -- from the cache record, the config and
         * the same CACTI query the timing model uses. Until 1.11.94 the XML
         * carried literals (8/8/16 ways, 64 B, 1/8/16 banks, 3/23/23 cycles)
         * whatever the run built. The defaults below ARE those literals, so a
         * caller that does not fill them prices as before. */
        int l1i_ways = 8, l1d_ways = 8, l2_ways = 8, l3_ways = 16;
        int cache_line_bytes = 64;
        int l1i_banks = 1, l1d_banks = 1, l2_banks = 8, l3_banks = 16;
        int l1i_latency_cycles = 3, l1d_latency_cycles = 3, l2_latency_cycles = 23, l3_latency_cycles = 23;
        int l3_replicated_slices = 1;   // S identical L3 slices (l3_size_bytes is one), priced as S McPAT instances

        // Memory parameters
        int num_memory_controllers;
        double mc_clock_mhz;

        // NoC parameters (used when noc_levels_ is empty)
        bool has_noc;
        int noc_topology;  // 0=mesh, 1=crossbar, 2=bus
        int noc_num_routers;
        int noc_num_rows;
        int noc_num_cols;
        int noc_flit_size_bits;
        int noc_input_ports;
        int noc_output_ports;
        int noc_vcs_per_vnet;
        int noc_vc_buffer_size;  // In flits
        double noc_clock_mhz;

        // Technology
        int tech_node_nm;
        int temperature_k;

        /* 1.11.2: process family of the PE silicon (device scope only).
         *   0 = LOGIC          native McPAT pricing, unchanged
         *   1 = DRAM_PERIPHERY the PE is built from the DRAM die's
         *       peripheral transistors (UPMEM-style). Interim factor model
         *       until 1.11.3 lands a real McPAT device family: the CORE
         *       component is rescaled by factors derived from CACTI's own
         *       22nm device tables (tech_params/22nm.dat, hp vs comm-dram
         *       columns) -- see extractResults() for the derivation.
         * In-class defaults keep every existing construction site (which
         * assigns fields one by one) at native-logic behavior. */
        int process_family = 0;
        /* 1.11.93 (F1): how many L2 caches the TIMING model built. The
         * device-scope zsim config writes `caches = cache.l2.count` (default
         * 1, shared by every PE); the system-scope writer builds one per
         * core. McPAT prices exactly this many shared L2 instances; 0 = one
         * per core (a caller that never said). */
        int l2_instances = 0;
        /* 1.11.93 (F6): the timing core runs a branch predictor (zsim
         * OOOCore and InOrderCore do; ALUCore and NullCore do not, nor does
         * an InOrderCore run with branch predictor none, 1.12.1). The
         * structure itself is zsim's, fixed at compile time, and
         * is described in the wrapper next to its file:line citations. */
        bool has_branch_predictor = false;
        bool bp_ltage = false;   // (1.14.27) the host's predictor is the published L-TAGE (zsim ltage.h), not the PAg
        double subarray_pitch_factor = 1.0;  // extra area factor at SUBARRAY placement
        // 1.11.3: which CACTI table the DRAM generation class maps to (22 or
        // 32); selects the per-class hp/comm-dram factor set.
        int dram_periph_table_nm = 22;
        /* 1.11.19: what this node's memory
         * controllers actually DRIVE. The backend cost model is the same
         * for all three (McPAT's full-MC fit), so the placement ladder
         * stays iso-model; only the driver differs.
         *   NONE       on-die element MC (subarray..chip): no pins at all
         *   INTERPOSER HBM base die / channel tier: TSVs + microbumps
         *   OFFCHIP    rank+/host MC: off-package DQ with ODT
         * Supersedes the 1.11.15 boolean, which could only express
         * "off-chip or embedded" and reached "no PHY" by switching McPAT to
         * a different backend curve entirely. */
        enum class MCPhyTier { NONE, INTERPOSER, OFFCHIP };
        MCPhyTier mc_phy_tier = MCPhyTier::OFFCHIP;
        /* 1.11.98: McPAT's controller background
         * -- 10% of peak dynamic power every cycle "for routine jobs including
         * refreshing and scrubbing" (memoryctrl.cc) -- is a stated convention.
         * When the run MEASURES its controller (epoch replay: refresh commands
         * counted, idle cycles counted, PHY static from the IO model) the
         * fraction is 0 and the measured terms are reported beside it. */
        double mc_background_fraction = 0.0;   // 1.12.18 (no 10% convention): routine work is counted, not assumed

        // McPAT system-level parameters (exposed for architecture exploration)
        /* CACTI device corner. 0=HP, 1=LSTP, 2=LOP, 3=LP-DRAM, 4=COMM-DRAM.
         * 1.11.56: the enumeration used to stop at 2, and 3 is
         * not hypothetical -- applyCornerAndPeripheryPricing() in main.cpp
         * maps a family-1 placement onto the lp-dram column and assigns 3
         * here. It is forwarded three ways: as McPAT's global CACTI device,
         * as the periphery baseline index, and (since 1.11.49) as the L2 and
         * L3 array device. A reader working from "0=HP, 1=LSTP, 2=LOP" had
         * no way to anticipate a DRAM corner reaching the cache arrays.
         * validateConfiguration() does not range-check this field. */
        int device_type;
        int longer_channel_device;          // 0 or 1
        int number_hardware_threads;        // threads per core
        int interconnect_projection_type;   // 0=aggressive, 1=conservative

        // XML configuration file (optional)
        std::string xml_file;

        SystemConfig()
            : num_cores(4)
            , core_clock_mhz(2000.0)
            , pipeline_depth(14)
            , pe_lanes(1)
            , pe_element_bits(32)
            , pe_has_fp(true)
            , pe_imem_bytes(4096)
            , pe_spm_bytes(0)
            , pe_spm_dma(false)
            , issue_width(4)
            , num_alus(3)
            , num_muls(1)
            , num_fpus(1)
            , device_scope(false)
            , l1i_size_bytes(32 * 1024)
            , l1d_size_bytes(32 * 1024)
            , l2_size_bytes(256 * 1024)
            , l3_size_bytes(8 * 1024 * 1024)
            , num_memory_controllers(1)
            , mc_clock_mhz(800.0)
            , has_noc(true)
            , noc_topology(0)
            , noc_num_routers(16)
            , noc_num_rows(4)
            , noc_num_cols(4)
            , noc_flit_size_bits(128)
            , noc_input_ports(5)
            , noc_output_ports(5)
            , noc_vcs_per_vnet(4)
            , noc_vc_buffer_size(4)
            , noc_clock_mhz(1000.0)
            , tech_node_nm(22)
            , temperature_k(350)
            , device_type(0)
            , longer_channel_device(1)
            , number_hardware_threads(1)
            , interconnect_projection_type(0)
            , xml_file("")
        {}
    };

    explicit McPATWrapper(const SystemConfig& config);
    ~McPATWrapper();

    // Initialization and configuration
    void initialize();
    void reconfigure(const SystemConfig& config);

    // Set runtime statistics (needed for dynamic power calculation)
    void setMCBackgroundFraction(double f) { config_.mc_background_fraction = f; }   // 1.11.98
    void setMCCommandOps(uint64_t n) { mc_command_ops_ = n; }   // 1.12.18: counted command-only operations (refresh)
    void setTotalCycles(uint64_t cycles);
    /* 1.11.93 (F3): setBusyCycles() is GONE. Every caller passed the total
     * cycle count, so busy/total -- McPAT's pipeline_duty_cycle, defined as
     * runtime IPC / peak IPC (Niagara1_sharing_ST.xml:128) -- was 1.0 by
     * construction and every PE was charged a full-rate pipeline whether it
     * retired anything or not. No zsim core exports a busy-cycle counter
     * (alu/simple/null/in_order/ooo checked), so busy cycles are derived per
     * core as min(window, retired instructions / peak IPC) -- see
     * pricedPipelineDuty(). Supply the per-core counts here; without them the
     * all-core total over num_cores is used (the same mean when no core
     * saturates). */
    void setPerCoreInstructions(const std::vector<uint64_t>& instrs);
    /* PIMID 1.12.18 (idle halt): each core's
     * MEASURED running cycles over the priced window (device PE: its busy
     * cycles; host core: zsim's unhalted cycles -- the time a thread was
     * runnable on it), one entry per core in core order. McPAT receives
     * the running fraction (mean and max over the cores, the template
     * standing for all of them). */
    void setPerCoreRunCycles(const std::vector<uint64_t>& cycles);
    /* PIMID 1.12.18 (per-die clock trunk): McPAT's per-die
     * trunk, one entry per die KIND (count dies; watts summed over them).
     * NOT inside any component; INSIDE getSystemPower(). */
    struct TrunkDie {
        char name[16]; int count; double area_mm2, leaves, node_nm, on;
        double rt_w, ungated_w, peak_w, leak_w, gate_w;
    };
    const std::vector<TrunkDie>& getClockTrunks() const { return trunk_dies_; }
    PowerMetrics getClockTrunkPower() const { return trunk_power_; }
    /* 1.11.93 (F6): ROI-windowed BTB lookups (indirect jmp/call resolutions)
     * and RAS returns, measured by zsim (roiIndirBranches / roiRasReturns).
     * They drive the BTB and RAS McPAT now builds for cores that have them. */
    void setMeasuredControlFlow(uint64_t indirect_branches, uint64_t ras_returns);
    /* (1.12.32): the in-order core's measured taken direct BTB lookups (ROI). */
    void setMeasuredDirectBranches(uint64_t direct_branches, bool present);
    /* 1.11.93 (F3): the pipeline duty the XML carries, with its parts, for
     * the core-description line. `per_core` says whether per-core counts
     * were supplied. */
    double pricedPipelineDuty(double* ipc = nullptr, int* peak = nullptr,
                              bool* per_core = nullptr) const;
    /* 1.11.93 (F1): the L2 instances priced (0 = no L2 described). */
    int pricedL2Instances() const;
    /* 1.9.28: MEASURED core activity. Without it the XML is built from fixed
     * fractions of the instruction count (70% int / 10% fp / 10% branch) for
     * every workload, so dynamic power is driven by a constant rather than by
     * what the program executed. Pass 0 for an unavailable counter and that
     * term falls back to the previous fraction. */
    void setMeasuredCoreActivity(uint64_t uops, uint64_t branches,
                                 uint64_t mispredicted);
    /* 1.11.97: MEASURED branch-predictor table writes (ROI, all
     * cores): zsim counts every predictor update that changes a stored value
     * -- the per-branch history register (McPAT's L1 local table) and the
     * 2-bit counter table (McPAT's L2 local table) separately. `present` is
     * false when the dump carried no such counters (an older zsim); McPAT
     * then keeps its own estimate (mispredicts + 10% of branches) and the
     * XML says nothing new. */
    void setMeasuredPredictorWrites(uint64_t history_writes, uint64_t counter_writes,
                                    bool present);

    /* 1.11.10: the COUNTED instruction mix, classified by the decoder
     * (x86_decoder.h OpClass) rather than the documented 87.5/12.5 split that
     * stood in for it. All-core totals, and since 1.11.93 (F2) the XML
     * hands them to McPAT AS all-core totals: McPAT's homogeneous-core
     * convention is that core statistics are the sum over every core
     * (processor.cc:114 scales leakage and area by the core count, NOT
     * runtime dynamic). Zero for any class means "not measured" and that term
     * falls back to the previous fraction, so a core model without a decoder
     * behaves exactly as before. */
    void setMeasuredMix(uint64_t nInt, uint64_t nMul, uint64_t nFp,
                        uint64_t nLd, uint64_t nSt, uint64_t nBr = 0) {
        meas_int_ = nInt; meas_mul_ = nMul; meas_fp_ = nFp;
        meas_ld_ = nLd;   meas_st_ = nSt;   meas_mix_br_ = nBr;
        power_computed_ = false;
    }
    /* 1.12.18: (bug 1b) the PURE vector moves inside nFp, by form (register
     * copy, load, store), all cores. Priced as FP register-file and
     * load/store activity, never as FPU work (power.models.vector_moves_split). */
    void setMeasuredVectorMoves(uint64_t reg, uint64_t ld, uint64_t st) {
        meas_vm_reg_ = reg; meas_vm_ld_ = ld; meas_vm_st_ = st;
        power_computed_ = false;
    }
    /* 1.12.18: the decoder's FP operations by
     * type and precision, all cores: [k] instructions, [9 + k] scalar lane
     * operations, k = AddS MulS AddD MulD FmaS FmaD DivS DivD X87. Passed to
     * McPAT as core stats pimid_fp_ins_<Cat> / pimid_fp_lanes_<Cat>. */
    void setMeasuredFpOps(const uint64_t* v) {
        for (int k = 0; k < 18; k++) meas_fpc_[k] = v[k];
        power_computed_ = false;
    }
    /* PIMID 1.12.18: the decoder's scalar GPR
     * integer operations, all cores, k = Alu8 Alu16 Alu32 Alu64 Mul8 Mul16
     * Mul32 Mul64 Div. Passed to McPAT as core stats pimid_int_ops_<Cat>. */
    void setMeasuredIntOps(const uint64_t* v) {
        for (int k = 0; k < 9; k++) meas_iops_[k] = v[k];
        power_computed_ = false;
    }

    void setTotalInstructions(uint64_t instructions);

    // Split cache stat setters -- use actual ZSim counters, not combined reads/writes
    void setL1IAccesses(uint64_t reads, uint64_t read_misses);
    /* PIMID (1.12.71): a processing element's
     * instruction cache is read at its fetch width. chunks = the cores'
     * ifetchChunks (zsim, ROI), present = the dump carried them, fetch_bytes
     * = the core type's fetch width (core record). Not called for host cores,
     * which keep the full-line access. */
    void setL1IFetchChunks(uint64_t chunks, bool present, int fetch_bytes);
    void setL1DAccesses(uint64_t reads, uint64_t writes, uint64_t read_misses, uint64_t write_misses);
    /* 1.12.18: the compute unit's scratchpad words read/written and the lines
     * its DMA engine moved (all cores, as every other count). */
    void setScratchpadAccesses(uint64_t reads, uint64_t writes, uint64_t dma_lines,
                               uint64_t cmd_reads, uint64_t cmd_writes);
    void setL2Accesses(uint64_t reads, uint64_t writes, uint64_t read_misses, uint64_t write_misses);
    void setL3Accesses(uint64_t reads, uint64_t writes, uint64_t read_misses, uint64_t write_misses);
    /* An array McPAT has no component for (a non-inclusive L3's snoop filter; an L2 prefetcher's stream table and
     * superqueue), priced with CACTI by the caller at the node's technology and added to the component it belongs to:
     * dynamic = (reads x read energy + writes x write energy) over the run, leakage = all instances. It joins that
     * component's line, its power gating and the node's total. */
    struct ExtraArray {
        std::string name;
        double read_nJ = 0.0, write_nJ = 0.0;           // per access, one instance
        double leak_sub_W = 0.0, leak_gate_W = 0.0;     // all instances
        uint64_t reads = 0, writes = 0;                 // the run's accesses
        double area_mm2 = 0.0;                          // all instances: it joins the component's (and the die's) area
    };
    void addExtraArray(ComponentType comp, const ExtraArray& a);
    /* The L2's outstanding requests are a superqueue priced as an extra array: McPAT's template miss buffer of the L2
     * is then not priced (it would price them a second time). */
    void setL2MissBufferReplaced(bool on) { l2_missb_off_ = on; power_computed_ = false; }
    /* 1.12.18: coherence events (zsim INV + INVX + FWD) received by the
     * L1s and by the L2s, all cores of this node. Each is work done by the
     * directory of the level above; the XML writer maps them onto McPAT's
     * SBT directory (merged_dir) of the cache that owns it. */
    void setCoherenceDirectoryEvents(uint64_t from_l1_children, uint64_t from_l2_children,
                                     bool enabled = true);   // power.models.coherence_directory

    // Memory controller stats from ZSim (rd/wr counters)
    void setMemControllerAccesses(uint64_t reads, uint64_t writes);

    // MC technology parameters (auto-derived or YAML override)
    void setMCTechParams(const MCTechParams& params);

    // N NoC levels (one per hierarchy level)
    void setNoCLevels(const std::vector<NoCLevelConfig>& levels);

    // Set NoC activity from Garnet simulation (legacy fallback)
    void setNoCActivity(const NoCActivityStats& stats);

    // PCIe stats for co-sim transfers
    void setPCIeStats(const PCIeStats& stats);

    // Device profile (host OOO vs device in-order vs ALU)
    void setDeviceProfile(DeviceProfile profile);

    // Run power analysis
    void computePower();

    // Query power results by component
    PowerMetrics getComponentPower(ComponentType component) const;
    /* 1.12.18: the clock-network share of a component (already INCLUDED in
     * getComponentPower and getSystemPower; Wattch clock model, D. Brooks,
     * V. Tiwari, M. Martonosi, ISCA 2000 -- external/mcpat/logic.h). */
    PowerMetrics getClockPower(ComponentType component) const;
    PowerMetrics getSystemPower() const;

    // Specific component queries
    double getCorePower() const;           // Total power for all cores
    double getCachePower() const;          // Total cache hierarchy power
    double getMemoryControllerPower() const;
    double getNoCPower() const;

    // Per-NoC-level power breakdown
    const std::vector<PowerMetrics>& getNoCLevelPower() const { return noc_level_power_; }

    // Area queries
    double getComponentArea(ComponentType component) const;  // mm^2
    double getTotalArea() const;  // mm^2

    // Peak power (useful for thermal design)
    double getPeakPower() const;  // W

    // Energy for a given time period
    double getEnergyForPeriod(double time_seconds) const;  // Joules

    // Validation
    bool isValid() const;
    std::string getErrorMessage() const;

    // Configuration access
    const SystemConfig& getConfig() const { return config_; }

    // Print detailed results
    void printDetailedResults() const;
    void printComponentBreakdown() const;
    void printSummaryLine() const;

    /* (1.14.21) power.component_table: numbers from a table file replace the model's for the components it names
     * (docs/power.md, "External per-component numbers"). Without a table (never bound, or an empty one) nothing here
     * runs and every number is the model's. host_side: this wrapper prices a host (only bridge.host_device entries
     * apply to it; a device wrapper takes the pe.* and noc.* ones, and bridge.host_device for its own end of the
     * link). node: the node's name, for an entry's node qualifier. One CtRecord per replaced component group: the model's value, the table's, and the inputs. */
    struct CtRecord {
        int entry, inst, cls;               // table entry; NoC instance (-1 = none); CtClass
        int has_area, has_leak, has_dyn;    // the fields the entry replaces
        double count, events, window_s;     // instances priced; events of the entry's kind; the window its dynamic power is over
        double model_area_mm2, new_area_mm2;    // totals over `count`
        double model_leak_w, new_leak_w;        // subthreshold + gate
        double model_dyn_w, new_dyn_w;
        double area_factor;                 // the area factor the model's value carries (1 = none); not applied to the table's
        double clk_dyn_w, clk_leak_w;       // the model's clock-network share inside the model value (taken off the clock line)
    };
    static constexpr int kMaxCtRecords = 96;
    void setComponentTable(const ComponentTable* table, bool host_side, const std::string& node);
    bool componentOverridden(ComponentType t) const;
    const std::vector<CtRecord>& getComponentTableRecords() const { return ct_records_; }

private:
    // Configuration
    SystemConfig config_;

    // McPAT objects
    ParseXML* mcpat_parser_;
    Processor* mcpat_processor_;

    // Cached power results
    std::map<ComponentType, PowerMetrics> component_power_;
    std::map<ComponentType, PowerMetrics> clock_power_;   // 1.12.18: share of component_power_ (gated by measured activity)
    std::map<ComponentType, double> clock_ungated_w_;     // 1.12.18: ungated runtime clock dynamic, reference only
    PowerMetrics system_power_;

    // Runtime statistics
    uint64_t total_cycles_;
    uint64_t total_instructions_;
    std::vector<uint64_t> per_core_instrs_;      // 1.11.93 (F3)
    std::vector<uint64_t> per_core_run_cycles_;  // PIMID 1.12.18 (idle halt)
    std::vector<TrunkDie> trunk_dies_;           // PIMID 1.12.18 (per-die trunk)
    PowerMetrics trunk_power_;
    uint64_t meas_indir_ = 0, meas_ras_ = 0;     // 1.11.93 (F6), ROI-windowed
    uint64_t meas_direct_ = 0; bool meas_direct_present_ = false;   // (1.12.32): in-order taken direct BTB lookups, ROI
    uint64_t meas_bp_hist_writes_ = 0, meas_bp_pht_writes_ = 0;   // 1.11.97, ROI-windowed
    bool meas_bp_writes_present_ = false;
    /* 1.11.93 (F3/F6): the issue width McPAT is handed (the peak IPC the
     * duty divides by) -- one owner for the XML and the printed duty. */
    int effectiveIssueWidth() const;
    uint64_t meas_uops_ = 0;         // 1.9.28: 0 => fall back to fractions
    uint64_t meas_branches_ = 0;
    uint64_t meas_int_ = 0, meas_mul_ = 0, meas_fp_ = 0,
             meas_ld_ = 0, meas_st_ = 0, meas_mix_br_ = 0;   // 1.11.10/.15
    uint64_t meas_vm_reg_ = 0, meas_vm_ld_ = 0, meas_vm_st_ = 0;   // 1.12.18 (bug 1b)
    uint64_t meas_fpc_[18] = {};                                   // 1.12.18
    uint64_t meas_iops_[9] = {};                                   // PIMID 1.12.18
    mutable bool warned_vm_ = false;                               // 1.12.18 (bug 1b)
    uint64_t meas_mispred_ = 0;
    /* 1.11.60: THE GATE THAT DECIDES WHETHER A LATCHED
     * DIAGNOSTIC MAY FIRE, and the reason every one of them used to state the
     * opposite of the truth.
     *
     * Every latched note below lives inside generateXMLConfig(). That function
     * ran twice: once from initialize() -> createMcPATInput(), and once inside
     * the forked child. initialize() runs BEFORE any setter -- main.cpp calls
     * initialize(), then setTotalCycles(), setMeasuredMix(), setNoCLevels() --
     * so the first pass saw an all-zero wrapper: no measured mix, no NoC
     * levels, no counters. It latched every "nothing was measured" note on
     * that empty state and printed it. The second pass, the one over the real
     * post-setter state, runs in the child, whose stdout is /dev/null and
     * whose latches are already true, so it said nothing. The log therefore
     * carried the negative of what the run did: a run with a fully measured
     * instruction mix printed "no measured load/store mix in this run".
     *
     * It was invisible because both passes are called "generating the McPAT
     * input" and nobody had reason to think the first one was over a wrapper
     * that had not been told anything yet; 1.11.56's C014 removed the only
     * OTHER parent-side pass, which had been the one visible evaluation of
     * the real state, and the remaining first pass looked like its
     * replacement.
     *
     * The gate is false everywhere except during one deliberate pass that
     * computePower() runs in the PARENT, after every setter and after the
     * tech-node clamp, immediately before fork(). See diagOnce(). */
    bool diagnostics_live_ = false;
    /* 1.11.60: the one place a latched diagnostic is
     * allowed to claim its turn. Returns true only when diagnostics are live
     * AND this latch has not fired; sets the latch in that case and only in
     * that case, so a suppressed pass does not consume the message the live
     * pass exists to print. */
    bool diagOnce(bool& latch) const {
        if (!diagnostics_live_) return false;
        if (latch) return false;
        latch = true;
        return true;
    }
    /* 1.9.29: the measured counters are used only when self-consistent against
     * the instruction count (see the mix construction in the XML writer). This
     * latches the one-time warning when they are not, so a sweep does not emit
     * the same line for every node of every cell. */
    mutable bool warned_mix_ = false;
    /* 1.11.52: latch + emitter for the unsourced-fraction
     * warning. Three blocks substitute invented activity when nothing was
     * measured, and all three were silent. */
    mutable bool warned_unsourced_mix_ = false;
    void warnUnsourcedMix(const char* which, const char* frac) const;
    /* 1.11.52: latch for the unsourced-fraction warning --
     * three blocks substitute invented activity when nothing was measured,
     * and all three were silent. */
    mutable bool warned_narrow_datapath_ = false;  // 1.9.40
    /* 1.11.56: latch for the one-time note that this run's
     * instruction supply and datapath were selected by different switches
     * (l1i_size_bytes vs device_profile_). */
    mutable bool warned_profile_split_ = false;
    mutable bool warned_ifetch_width_ = false;   // PIMID (1.12.71)
    /* 1.11.56: latch for the one-time warning that no link
     * clock was supplied and the unsourced 350 MHz literal is in force. */
    mutable bool warned_link_clock_ = false;
    /* 1.11.56: latch for the one-time warning that the link
     * class is unknown, so McPAT's historical 4 Gb/s SerDes rate stands. */
    mutable bool warned_link_class_ = false;
    /* The memory-controller structure line last printed by this wrapper
     * (printed again only when the structure changes, e.g. another node's
     * memory). */
    mutable std::string mc_structure_said_;
    /* 1.11.93 (F3): the 1.11.57 (C035) busy > total latch is gone with
     * setBusyCycles(): busy cycles are derived and bounded by the window. */
    /* 1.11.57 (latent C018): latch for the one-time warning that the legacy
     * single-NoC branch had no NoC activity and is pricing the fabric from
     * memory-controller transaction counts instead. */
    mutable bool warned_noc_substitution_ = false;
    /* 1.11.57 (latent C015): latch for the one-time CACTI tech-node clamp
     * warning, so hoisting the clamp into the parent does not print it twice
     * (the child inherits the latch across fork()). */
    bool warned_tech_clamp_ = false;
    /* 1.9.36: per-core intra-core power split, transported from the forked child
     * (which alone holds the model object). Diagnostic only -- nothing consumes
     * these -- but they are what makes the ALU-versus-core error MEASURABLE
     * before an ALU model replaces it. */
    double core_ifu_w_ = 0.0, core_lsu_w_ = 0.0, core_mmu_w_ = 0.0;
    double core_exu_w_ = 0.0, core_pipe_w_ = 0.0, core_undiff_w_ = 0.0;
    /* 1.11.93 (F6): the predictor's share of the fetch unit, so a gate can
     * see that it is priced: BTB and direction-predictor (+RAS) area of ONE
     * core template, and their runtime power. */
    double core_btb_area_mm2_ = 0.0, core_bpt_area_mm2_ = 0.0, core_bp_w_ = 0.0;
  public:
    struct CoreBreakdown { double ifu, lsu, mmu, exu, corepipe, undiff; };
    CoreBreakdown getCoreBreakdown() const {
        return { core_ifu_w_, core_lsu_w_, core_mmu_w_,
                 core_exu_w_, core_pipe_w_, core_undiff_w_ };
    }
  private:

    // Split cache stats
    uint64_t l1i_reads_;
    uint64_t l1i_read_misses_;
    uint64_t l1i_fetch_chunks_ = 0;   // PIMID (1.12.71): reads at the fetch width
    bool     l1i_fetch_present_ = false;
    int      l1i_fetch_bytes_ = 0;    // 0 = full-line access (host cores)
    uint64_t l1d_reads_;
    uint64_t l1d_writes_;
    uint64_t l1d_read_misses_;
    uint64_t l1d_write_misses_;
    uint64_t spm_reads_ = 0, spm_writes_ = 0, dma_lines_ = 0;   // 1.12.18
    uint64_t dma_cmd_reads_ = 0, dma_cmd_writes_ = 0;           // 1.12.18: command registers
    uint64_t l2_reads_;
    uint64_t l2_writes_;
    uint64_t l2_read_misses_;
    uint64_t l2_write_misses_;
    uint64_t l3_reads_;
    uint64_t l3_writes_;
    uint64_t l3_read_misses_;
    uint64_t l3_write_misses_;
    std::vector<std::pair<ComponentType, ExtraArray>> extra_arrays_;   // addExtraArray()
    double extra_peak_leak_w_ = 0.0;
    bool l2_missb_off_ = false;   // setL2MissBufferReplaced()
    double extraAreaMm2(ComponentType comp) const {
        double a = 0.0;
        for (const auto& ea : extra_arrays_) if (ea.first == comp) a += ea.second.area_mm2;
        return a;
    }
    uint64_t coh_l1_events_ = 0;   // 1.12.18: received by the L1s
    uint64_t coh_l2_events_ = 0;   // 1.12.18: received by the L2s
    bool coh_dir_enabled_ = true;  // 1.12.18: power.models.coherence_directory

    // MC stats
    uint64_t mc_reads_;
    uint64_t mc_writes_;
    uint64_t mc_command_ops_ = 0;   // 1.12.18

    // MC technology params
    MCTechParams mc_tech_;

    // NoC per-level configs
    std::vector<NoCLevelConfig> noc_levels_;

    // NoC activity stats (legacy fallback)
    NoCActivityStats noc_activity_;

    // PCIe stats
    PCIeStats pcie_stats_;

    // Device profile
    DeviceProfile device_profile_;

    // Per-NoC-level power results
    std::vector<PowerMetrics> noc_level_power_;

    /* (1.14.21) power.component_table: the bound table, and what it replaced in the last computePower(). */
    const ComponentTable* ct_ = nullptr;
    bool ct_host_ = false;
    std::string ct_node_;
    struct CtAssign { int entry; int inst; };   // table entry -> NoC instance (-1: the PE, or the link controller)
    std::vector<CtAssign> ct_assign_;           // set by the parent before the McPAT child is forked
    std::vector<CtRecord> ct_records_;          // filled by the child, carried back in the result blob
    std::vector<std::string> ct_level_marks_;   // per NoC instance: the table class that replaced it ("" = none)
    double ct_peak_leak_delta_w_ = 0.0;         // the leakage difference peak power follows by
    void printComponentTableMark(ComponentType t) const;
    void resolveComponentTable();
    void applyComponentTable(double noc_pg_scale);
    void printComponentTableLines() const;
    double peSramAccesses() const;

    // Peak power (design-time, from power.readOp.dynamic + leakage)
    double peak_power_ = 0.0;

    // McPAT area results (mm^2), populated by extractResults()
    double mcpat_core_area_mm2_ = 0.0;
    /* 1.11.29: the LINK controller area. McPAT computes it
     * (iocontrollers.cc: (ctrl_area + SerDer_area)/8*num_channels) and
     * getComponentArea had no PCIE case, so it fell through to 0 -- the
     * area was calculated and then dropped, including from the system
     * total. Measured: the controller carries 0.0037 W of leakage per
     * end, so it is present; only its area was invisible. */
    double mcpat_pcie_area_mm2_ = 0.0;
    LinkModelReadback link_readback_;   // 1.12.18
    /* 1.11.56: fam_core_power_ratio_ is DELETED. Its comment
     * said "the CoreBreakdown block weights are multiplied by this", and
     * they are not -- the member lost its assignment in the 1.11.12
     * migration, and 1.11.15 responded by scaling each block by fdW/flW
     * directly at the capture site (mcpat_wrapper.cpp, in the child). The
     * member survived as a zero-referenced 1.0 with a comment describing a
     * mechanism that does not exist, in the header a future edit reads as
     * the contract. No number moves: the scaling that the comment claimed
     * happens elsewhere, and did already. */
    PGSpec pg_spec_;   // 1.11.8
    double mcpat_l2_area_mm2_ = 0.0;
    double mcpat_l3_area_mm2_ = 0.0;
    double mcpat_noc_area_mm2_ = 0.0;
    double mcpat_mc_area_mm2_ = 0.0;
    double mcpat_total_area_mm2_ = 0.0;

    // State
    bool initialized_;
    bool valid_;
    bool power_computed_;
    bool user_provided_xml_;
    std::string error_message_;

    /* 1.11.56: ONE predicate for "is this component part of the
     * system the user described". The 1.11.29 rule ("never report a
     * component nobody asked for") had been implemented in the printer only,
     * so the system total kept summing components the breakdown refused to
     * print -- the two disagreed by exactly the stubs this file is forced to
     * emit for McPAT's positional parser. Both callers now ask the same
     * question. */
    bool componentIsDescribed(ComponentType t) const;

    // Helper functions
    void runMcPAT();
    void validateConfiguration();
    /* 1.11.57 (latent C015): the CACTI tech-node clamp, extracted from
     * runMcPAT() so the PARENT can apply it before fork(). runMcPAT() runs
     * only in the forked child, so the clamp used to mutate a config_ that
     * died with the child -- see the definition for what that hid. Idempotent
     * and latched, so calling it from both sides is safe and silent the
     * second time. */
    void clampTechNodeForCacti();
    /* 1.11.57 (latent C012): a 64-bit hash of everything that changes a McPAT
     * answer -- every SystemConfig field plus every setter's state. It goes
     * into the result-blob filename, into the archived XML's filename, and
     * into the blob itself, where the parent verifies it against its own
     * recomputation before believing a single number in the file. See the
     * definition for what the pid-only key could not distinguish. */
    uint64_t inputFingerprint() const;
    void createMcPATInput();
    /* 1.11.56: the XML path the parent chose for the next
     * computePower(). The child writes there, so a caller can archive the
     * exact inputs a power number came from. Empty = use the old indexed
     * name (no archiving expected). */
    std::string pending_xml_path_;
public:
    /* The McPAT input XML this wrapper last priced from, for archiving.
     * Empty before the first computePower(). */
    const std::string& lastInputXmlPath() const { return pending_xml_path_; }
private:
    void extractResults();
    std::string generateXMLConfig() const;
};

} // namespace pimid

#endif // PIMID_MCPAT_WRAPPER_H

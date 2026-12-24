#include "wire.h"   // 1.11.106: pimid_cacti_wire_zeroed_count (the CACTI zeroed-wire ledger)
#include "common/debug_checks.h"
#include "common/format_scope.h"  // 1.12.15: scoped stream formats
#include "power/mcpat_wrapper.h"
#include "power/cacti_io_wrapper.h"   // (serial links calibrated): one lane-rate table
#include <iostream>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <stdexcept>
#include <vector>
#include <climits>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <cerrno>
#include <fcntl.h>

#include "globalvar.h"
#include "XML_Parse.h"
#include "processor.h"

namespace pimid {

/* CACTI builds only power-of-two associativities. A 12-way or 15-way cache (the host core's L1D and last-level slice) is
 * priced at the next power of two with the same capacity; the run says so once per level. */
static int pricedWays(const char* level, int ways) {
    if (ways < 1 || (ways & (ways - 1)) == 0) return ways;
    int p = 1; while (p < ways) p *= 2;
    static std::vector<std::string> told;
    const std::string key = std::string(level) + std::to_string(ways);
    if (std::find(told.begin(), told.end(), key) == told.end()) {
        told.push_back(key);
        std::cout << "  [power] " << level << ": CACTI builds power-of-two associativities; the " << ways << "-way array is priced as " << p
                  << "-way with the same capacity" << std::endl;
    }
    return p;
}


//=============================================================================
// McPATWrapper Implementation
//=============================================================================

McPATWrapper::McPATWrapper(const SystemConfig& config)
    : config_(config)
    , mcpat_parser_(nullptr)
    , mcpat_processor_(nullptr)
    , total_cycles_(0)
    , total_instructions_(0)
    , l1i_reads_(0)
    , l1i_read_misses_(0)
    , l1d_reads_(0)
    , l1d_writes_(0)
    , l1d_read_misses_(0)
    , l1d_write_misses_(0)
    , l2_reads_(0)
    , l2_writes_(0)
    , l2_read_misses_(0)
    , l2_write_misses_(0)
    , l3_reads_(0)
    , l3_writes_(0)
    , l3_read_misses_(0)
    , l3_write_misses_(0)
    , mc_reads_(0)
    , mc_writes_(0)
    , device_profile_(DeviceProfile::DEVICE_INORDER)
    , initialized_(false)
    , valid_(false)
    , power_computed_(false)
    , user_provided_xml_(!config.xml_file.empty())
    , error_message_("")
{
}

McPATWrapper::~McPATWrapper() {
    delete mcpat_processor_;
    delete mcpat_parser_;
    mcpat_processor_ = nullptr;
    mcpat_parser_ = nullptr;
}

void McPATWrapper::initialize() {
    if (initialized_) {
        std::cerr << "[McPATWrapper] Warning: Already initialized" << std::endl;
        return;
    }

    validateConfiguration();
    if (!valid_) {
        throw std::runtime_error("[McPATWrapper] Invalid configuration: " + error_message_);
    }

    try {
        createMcPATInput();
        initialized_ = true;

        std::cout << "[McPATWrapper] Initialized with:" << std::endl;
        std::cout << "  Cores: " << config_.num_cores << std::endl;
        std::cout << "  Core Clock: " << config_.core_clock_mhz << " MHz" << std::endl;
        std::cout << "  L1I/L1D: " << (config_.l1i_size_bytes/1024) << "/"
                  << (config_.l1d_size_bytes/1024) << " KB" << std::endl;
        /* 1.11.93 (F1): the L2 as McPAT prices it -- instance count and
         * sharing, the timing model's. */
        std::cout << "  L2: " << (config_.l2_size_bytes/1024) << " KB";
        if (pricedL2Instances() > 0)
            std::cout << " x " << pricedL2Instances() << " shared instance(s), "
                      << (std::max(1, config_.num_cores) / pricedL2Instances())
                      << " core(s) per L2";
        std::cout << std::endl;
        std::cout << "  L3: " << (config_.l3_size_bytes * static_cast<uint64_t>(std::max(1, config_.l3_replicated_slices)) / (1024*1024)) << " MB";
        if (config_.l3_replicated_slices > 1)
            std::cout << " in " << config_.l3_replicated_slices << " slices of " << (config_.l3_size_bytes / 1024) << " KB (McPAT instances)";
        std::cout << std::endl;
        std::cout << "  Technology: " << config_.tech_node_nm << " nm" << std::endl;
        if (device_profile_ == DeviceProfile::OOO)
            std::cout << "  Profile: HOST_OoO (x86 out-of-order)" << std::endl;
        else if (device_profile_ == DeviceProfile::DEVICE_ALU)
            std::cout << "  Profile: DEVICE_ALU (no caches)" << std::endl;
        else   /* 1.11.89: the width McPAT is handed, printed with the profile */
            std::cout << "  Profile: DEVICE_INORDER (issue_width="
                      << config_.issue_width << ")" << std::endl;

    } catch (const std::exception& e) {
        valid_ = false;
        error_message_ = std::string("Initialization failed: ") + e.what();
        throw;
    }
}

void McPATWrapper::reconfigure(const SystemConfig& config) {
    config_ = config;
    initialized_ = false;
    power_computed_ = false;
    initialize();
}

void McPATWrapper::validateConfiguration() {
    valid_ = true;
    error_message_ = "";

    if (config_.num_cores < 1 || config_.num_cores > 1024) {
        valid_ = false;
        error_message_ = "Number of cores out of range (1-1024)";
        return;
    }

    if (config_.core_clock_mhz < 100 || config_.core_clock_mhz > 10000) {
        valid_ = false;
        error_message_ = "Core clock out of range (100-10000 MHz)";
        return;
    }

    if (config_.tech_node_nm < 7 || config_.tech_node_nm > 90) {
        valid_ = false;
        error_message_ = "Technology node out of range (7nm - 90nm)";
        return;
    }
}

void McPATWrapper::setTotalCycles(uint64_t cycles) {
    total_cycles_ = cycles;
    power_computed_ = false;
}

void McPATWrapper::setPerCoreInstructions(const std::vector<uint64_t>& instrs) {
    per_core_instrs_ = instrs;   // 1.11.93 (F3)
    power_computed_ = false;
}

void McPATWrapper::setPerCoreRunCycles(const std::vector<uint64_t>& cycles) {
    per_core_run_cycles_ = cycles;   // PIMID 1.12.18 (idle halt)
    power_computed_ = false;
}

void McPATWrapper::setMeasuredDirectBranches(uint64_t direct_branches, bool present) {
    meas_direct_ = direct_branches;   // (1.12.32)
    meas_direct_present_ = present;
    power_computed_ = false;
}

void McPATWrapper::setMeasuredControlFlow(uint64_t indirect_branches,
                                          uint64_t ras_returns) {
    meas_indir_ = indirect_branches;   // 1.11.93 (F6)
    meas_ras_   = ras_returns;
    power_computed_ = false;
}

/* 1.11.93 (F3/F6): the issue width McPAT is handed -- and so the peak IPC
 * the pipeline duty divides by. OOO: zsim OOOCore issues ISSUES_PER_CYCLE =
 * 4 uops per cycle (external/zsim/src/ooo_core.cpp:56). ALU: one operation
 * per lane per cycle (the element is sized from pe_lanes, below). In-order
 * and null: the width the caller resolved (in-order: pim.pe.issue_width,
 * the zsim InOrderCore issueWidth; null: 1, NullCore retires one
 * instruction per cycle). 1.12.1: the retired simple_core was priced here
 * at 1 too. */
int McPATWrapper::effectiveIssueWidth() const {
    if (device_profile_ == DeviceProfile::OOO) return 4;
    if (device_profile_ == DeviceProfile::DEVICE_ALU)
        return (config_.pe_lanes > 0) ? config_.pe_lanes : 1;
    return std::max(1, config_.issue_width);
}

/* 1.11.93 (F3): McPAT's pipeline_duty_cycle is runtime IPC over peak IPC
 * (McPAT's own Niagara1_sharing_ST.xml:128). It scales the pipeline-register
 * term, which McPAT charges per cycle x core (core.cc:3992-4039 multiply by
 * total_cycles x number_of_cores), so with the old busy = total every PE was
 * charged a full-rate pipeline for the whole window. On the HBM3 reference
 * cell (16 alu_core PEs, stream_triad) that term was ~98% of core dynamic at
 * a measured IPC of 0.021; a device with zero retired instructions was
 * priced at 0.019 W.
 *
 * No zsim core exports a busy-cycle counter (alu_core.cpp, simple_core.cpp,
 * null_core.cpp, in_order_core.cpp, ooo_core.cpp checked: `cycles` is the
 * core's clock, and in_order's depStalls/issueStalls are whole-run, not ROI).
 * So a core's busy cycles are derived: min(window, retired instructions /
 * peak IPC) -- the cycles it would have needed at full issue rate -- and the
 * duty is their mean over the cores, over the window. Per-core counts when
 * the caller supplied them; otherwise the all-core total over num_cores
 * (identical unless a core saturates). */
double McPATWrapper::pricedPipelineDuty(double* ipc, int* peak, bool* per_core) const {
    const int pk = effectiveIssueWidth();
    const double n = static_cast<double>(std::max(1, config_.num_cores));
    const double T = static_cast<double>(total_cycles_);
    const bool pc = !per_core_instrs_.empty() &&
                    per_core_instrs_.size() == static_cast<size_t>(std::max(1, config_.num_cores));
    if (peak) *peak = pk;
    if (per_core) *per_core = pc;
    if (!(T > 0.0)) { if (ipc) *ipc = 0.0; return 0.0; }
    double busy_sum = 0.0, instr_sum = 0.0;
    if (pc) {
        for (uint64_t v : per_core_instrs_) {
            instr_sum += static_cast<double>(v);
            busy_sum  += std::min(T, static_cast<double>(v) / pk);
        }
    } else {
        instr_sum = static_cast<double>(total_instructions_);
        busy_sum  = n * std::min(T, instr_sum / n / pk);
    }
    if (ipc) *ipc = instr_sum / (n * T);
    return busy_sum / (n * T);
}

/* 1.11.93 (F1): the shared L2 instances McPAT prices -- the timing model's
 * count (SystemConfig::l2_instances), else one per core. */
int McPATWrapper::pricedL2Instances() const {
    if (config_.l1i_size_bytes == 0 || config_.l2_size_bytes == 0) return 0;
    return (config_.l2_instances > 0) ? config_.l2_instances
                                      : std::max(1, config_.num_cores);
}

void McPATWrapper::setTotalInstructions(uint64_t instructions) {
    total_instructions_ = instructions;
}

void McPATWrapper::setMeasuredCoreActivity(uint64_t uops, uint64_t branches,
                                           uint64_t mispredicted) {
    meas_uops_ = uops;
    meas_branches_ = branches;
    meas_mispred_ = mispredicted;
    power_computed_ = false;
}

void McPATWrapper::setMeasuredPredictorWrites(uint64_t history_writes,
                                              uint64_t counter_writes,
                                              bool present) {
    meas_bp_hist_writes_ = history_writes;   // 1.11.97
    meas_bp_pht_writes_  = counter_writes;
    meas_bp_writes_present_ = present;
    power_computed_ = false;
}

void McPATWrapper::setL1IFetchChunks(uint64_t chunks, bool present, int fetch_bytes) {
    l1i_fetch_chunks_ = chunks;
    l1i_fetch_present_ = present;
    l1i_fetch_bytes_ = fetch_bytes;
}

void McPATWrapper::setL1IAccesses(uint64_t reads, uint64_t read_misses) {
    l1i_reads_ = reads;
    l1i_read_misses_ = read_misses;
    power_computed_ = false;
}

void McPATWrapper::setL1DAccesses(uint64_t reads, uint64_t writes,
                                   uint64_t read_misses, uint64_t write_misses) {
    l1d_reads_ = reads;
    l1d_writes_ = writes;
    l1d_read_misses_ = read_misses;
    l1d_write_misses_ = write_misses;
    power_computed_ = false;
}

void McPATWrapper::setScratchpadAccesses(uint64_t reads, uint64_t writes, uint64_t dma_lines,
                                         uint64_t cmd_reads, uint64_t cmd_writes) {
    spm_reads_ = reads;
    spm_writes_ = writes;
    dma_lines_ = dma_lines;
    dma_cmd_reads_ = cmd_reads;
    dma_cmd_writes_ = cmd_writes;
    power_computed_ = false;
}

void McPATWrapper::setL2Accesses(uint64_t reads, uint64_t writes,
                                  uint64_t read_misses, uint64_t write_misses) {
    l2_reads_ = reads;
    l2_writes_ = writes;
    l2_read_misses_ = read_misses;
    l2_write_misses_ = write_misses;
    power_computed_ = false;
}

void McPATWrapper::setL3Accesses(uint64_t reads, uint64_t writes,
                                  uint64_t read_misses, uint64_t write_misses) {
    l3_reads_ = reads;
    l3_writes_ = writes;
    l3_read_misses_ = read_misses;
    l3_write_misses_ = write_misses;
    power_computed_ = false;
}

void McPATWrapper::addExtraArray(ComponentType comp, const ExtraArray& a) {
    extra_arrays_.push_back({comp, a});
    power_computed_ = false;
}

void McPATWrapper::setCoherenceDirectoryEvents(uint64_t from_l1_children,
                                               uint64_t from_l2_children,
                                               bool enabled) {
    coh_l1_events_ = from_l1_children;   // 1.12.18
    coh_l2_events_ = from_l2_children;
    coh_dir_enabled_ = enabled;
    power_computed_ = false;
}

void McPATWrapper::setMemControllerAccesses(uint64_t reads, uint64_t writes) {
    mc_reads_ = reads;
    mc_writes_ = writes;
    power_computed_ = false;
}

void McPATWrapper::setMCTechParams(const MCTechParams& params) {
    mc_tech_ = params;
    power_computed_ = false;
}

void McPATWrapper::setNoCLevels(const std::vector<NoCLevelConfig>& levels) {
    noc_levels_ = levels;
    power_computed_ = false;
}

void McPATWrapper::setNoCActivity(const NoCActivityStats& stats) {
    noc_activity_ = stats;
    power_computed_ = false;
}

/* 1.11.16 (verification audit): ONE authority for the DRAM-periphery family
 * factors. They were duplicated as literals in computePower's block-split,
 * which is exactly the aggregate-vs-parts drift trap 1.11.12 removed by
 * moving the transform into the tool -- a future edit to the emitted factors
 * would have left the printed core split scaled by stale numbers. */
/* 1.11.21 (+E2, I want CORRECTNESS): the AREA factor is not
 * a constant. It is a RATIO between two columns of the SAME CACTI table --
 * l_phy(comm-dram) / l_phy(BASELINE) -- and mcfg.device_type is what names
 * the baseline. Shipping it as a literal meant the number was the hp ratio
 * and only the hp ratio, while device_type could move the baseline out from
 * under it. From the tables themselves:
 *
 *   l_phy (um)   hp      lstp    lop     lp-dram   comm-dram
 *     22 nm      0.009   0.014   0.011   0         0.022
 *     32 nm      0.013   0.020   0.016   0.056     0.032
 *
 *   comm-dram/hp   = 2.444 (22) / 2.462 (32)  <- the old 2.44 / 2.46
 *   comm-dram/lstp = 1.571 (22) / 1.600 (32)  <- what the override silently
 *                                                kept reporting as 2.44
 *
 * so the literal hid a 1.55x error on any non-hp baseline. Read the row.
 *
 * Note lp-dram is ALL ZERO at 22 nm and fully populated at 32/45 nm. That is
 * the fact the 1.11.13 refusal cites, and it is node-specific -- so it is
 * CHECKED here against the table rather than asserted for every node. */
/* Read one parameter row from a CACTI technology table. The five columns are
 * hp, lstp, lop, lp-dram, comm-dram in that order. temp >= 0 selects the
 * temperature-indexed variant (I_off_n), where the first number on the line is
 * the temperature in Celsius and the five columns follow it. */
static bool cactiRowFile(int table_nm, const char* tag, double col[5], int temp) {
#ifndef CACTI_DATA_DIR
    (void)table_nm; (void)tag; (void)col; (void)temp; return false;
#else
    /* 1.14.9: these rows give RATIOS between device classes (the DRAM periphery's comm-dram device against
     * the baseline class, a DRAM die's node against the logic node), so they are read from CACTI's ITRS tables
     * (tech_params/itrs/) under either simulation.device_tables: no PTM card covers the comm-dram class, and a
     * ratio of one PTM column to one ITRS column would mix two definitions of a device (ITRS's physical gate length
     * against PTM's drawn one). McPAT itself runs on the tables the run chose; these factors scale it as before. */
    std::string path = std::string(CACTI_DATA_DIR) + "/tech_params/itrs/" +
                       std::to_string(table_nm) + "nm.dat";
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind(tag, 0) != 0) continue;
        std::vector<double> n;
        std::istringstream is(line);
        std::string tok;
        while (is >> tok) {
            try { size_t used = 0; double v = std::stod(tok, &used);
                  if (used == tok.size()) n.push_back(v); }
            catch (...) { /* the tag and its "(unit)" */ }
        }
        if (temp < 0) {
            if (n.size() < 5) continue;
            for (int i = 0; i < 5; ++i) col[i] = n[i];
            return true;
        }
        if (n.size() < 6 || static_cast<int>(n[0] + 0.5) != temp) continue;
        for (int i = 0; i < 5; ++i) col[i] = n[i + 1];
        return true;
    }
    return false;
#endif
}

/* PIMID (1.12.294): a row at a node BETWEEN two CACTI tables (23-89 nm other than 32,
 * 45 and 65), blended from the two bracketing tables the way CACTI blends them
 * (external/cacti/parameter.cc: alpha x larger + (1 - alpha) x smaller, alpha =
 * (N - smaller) / (larger - smaller)), so a factor derived here and the McPAT run
 * it multiplies describe one interpolated node. Before, no such file existed and
 * the read failed (a refusal, rc 2). A table node reads its own file, exactly as
 * before. */
static bool cactiRow(int table_nm, const char* tag, double col[5], int temp = -1) {
    /* (1.12.298): below the finest table, the 22 nm row, held (the device parameters CACTI itself
     * uses there, external/cacti/parameter.cc). */
    if (table_nm > 0 && table_nm < 22) return cactiRowFile(22, tag, col, temp);
    static const int kTables[] = {22, 32, 45, 65, 90};
    for (int i = 0; i + 1 < 5; ++i) {
        if (table_nm > kTables[i] && table_nm < kTables[i + 1]) {
            double lg[5], sm[5];
            if (!cactiRowFile(kTables[i + 1], tag, lg, temp) || !cactiRowFile(kTables[i], tag, sm, temp)) return false;
            const double alpha = static_cast<double>(table_nm - kTables[i]) / static_cast<double>(kTables[i + 1] - kTables[i]);
            for (int k = 0; k < 5; ++k) col[k] = alpha * lg[k] + (1 - alpha) * sm[k];
            return true;
        }
    }
    return cactiRowFile(table_nm, tag, col, temp);
}

/* PIMID (1.12.105): a temperature-indexed row (I_off_n, I_g_on_n) at ANY integer
 * temperature in 300..400 K, the same rule CACTI applies in
 * external/cacti/parameter.cc. The rows are labelled by the offset from 300 K
 * and tabulated every 10 K. On the grid the tabulated row is returned exactly
 * (one read, no arithmetic). Between two rows each column is interpolated
 * from the two bracketing rows: log-linear for the currents (positive ends),
 * linear when either end is zero or negative (an unpopulated column), and
 * linear for any other temperature-tabulated row. Derived values. */
static bool cactiRowAtK(int table_nm, const char* tag, double col[5], int temp_k) {
    int off = temp_k - 300;
    if (off < 0) off = 0;
    if (off > 100) off = 100;
    const int lo = (off / 10) * 10;
    if (off == lo) return cactiRow(table_nm, tag, col, lo);
    double a[5], b[5];
    if (!cactiRow(table_nm, tag, a, lo) || !cactiRow(table_nm, tag, b, lo + 10)) return false;
    const double w = (off - lo) / 10.0;
    const bool current = (std::strcmp(tag, "-I_off_n") == 0 || std::strcmp(tag, "-I_g_on_n") == 0);
    for (int i = 0; i < 5; ++i) {
        if (current && a[i] > 0.0 && b[i] > 0.0)
            col[i] = std::exp(std::log(a[i]) + (std::log(b[i]) - std::log(a[i])) * w);
        else
            col[i] = a[i] + (b[i] - a[i]) * w;
    }
    return true;
}

/* 1.11.21 (+E2): the DRAM-periphery family factors are all
 * THREE derived from the CACTI table the run is already using. None is a
 * constant. Each reproduces the literal it replaces, at the literal's own
 * conditions -- which is how we know the derivations are the ones the
 * original numbers came from:
 *
 *   fa = l_phy(comm-dram) / l_phy(base)
 *        22nm hp 2.4444 (was 2.44)      32nm hp 2.4615 (was 2.46)
 *   fd = [(C_g_ideal + C_fringe)(cd) / (...)(base)] * (Vdd_cd/Vdd_base)^2
 *        22nm hp 0.8241 (was 0.82)      32nm hp 0.6646 (was 0.66)
 *        The Vdd^2 term is NOT a double count: applyFam multiplies McPAT's
 *        already-computed dynamic (processor.cc:443), and McPAT computed it
 *        at the BASE column's Vdd, so the conversion to the comm-dram rail
 *        has to happen here.
 *   fl = [I_off_n(cd,T) / I_off_n(base,T)] * (Vdd_cd/Vdd_base)
 *        22nm hp @50C 1.035e-5 (was 1.0e-5)   32nm hp @50C 3.119e-6 (was 3.1e-6)
 *
 * TEMPERATURE, and a defect the derivation exposed: the leakage literals
 * reproduce the table at 50 C, but temperature_k defaults to 350 K = 77 C and
 * that is what every run configures. Leakage is strongly temperature
 * dependent -- at 22nm the derived factor is 1.035e-5 at 50 C and 7.0e-6 at
 * 70 C, a 30% difference -- so the shipped constant was evaluated at a
 * temperature no run uses. fl now reads the row for the CONFIGURED
 * temperature (PIMID (1.12.105): interpolated between the two bracketing 10 K
 * rows off the grid, see cactiRowAtK; it used to snap to the nearest row).
 *
 * BASELINE, and the corner axis (E2): for a DRAM-periphery component the
 * low-power device is lp-dram, NOT logic lstp -- the low-power variant of a
 * DRAM periphery transistor is the one the DRAM table carries. So on a
 * periphery placement power.device_corner maps hp -> hp and lstp|lop ->
 * lp-dram. That column is ALL ZERO at 22 nm and fully populated at 32/45 nm,
 * so the refusal is a populated-column CHECK per node, not a blanket rule
 * justified by a 22 nm-only fact. */
/* 1.11.22: the ratio spans TWO tables, and both ends are now named.
 *
 * 1.11.21 derived the factors but read numerator AND denominator from the
 * DRAM table. McPAT does not price there: it prices the component at
 * tech_node_nm (the logic node), while dram_table_nm comes from the memory
 * TECHNOLOGY (DDR3 -> 32, everything else -> 22). When they differ, the
 * denominator was hp at the DRAM table's node while McPAT had priced at hp of
 * the logic node -- l_phy(hp) is 0.009 at 22 nm and 0.013 at 32 nm, so the
 * product was neither node's comm-dram. Same defect class as E1, one level
 * up: a within-table ratio multiplied across tables.
 *
 * Inert for the current corpus (non-DDR3 maps to 22 and the fleet runs
 * tech_node_nm=22, so the tables coincide and it cancels). It bites DDR3 at
 * any node, and every technology at a non-22 nm logic node -- both of which
 * the 300-cell fleet contains.
 *
 *   numerator   comm-dram column @ dram_table_nm   (what the PE becomes)
 *   denominator baseline column  @ logic_node_nm   (what McPAT priced) */
static bool periphFamilyFactors(int dram_table_nm, int logic_node_nm,
                                int baseline_device, int temp_k,
                                double& fa, double& fd, double& fl,
                                double& fg,     // 1.11.54 (E004): gate-leakage ratio
                                int leakage_device = 4,   // 1.11.94: column for fl/fg; 4 = comm-dram
                                int periph_device = 4) {  // PIMID 1.12.18 (per-die process): the DRAM die family, column for fa/fd
    double lp_d[5], cg_d[5], cf_d[5], vd_d[5], io_d[5];   // DRAM table
    double lp_l[5], cg_l[5], cf_l[5], vd_l[5], io_l[5];   // logic table
    if (!cactiRow(dram_table_nm, "-l_phy", lp_d) ||
        !cactiRow(dram_table_nm, "-C_g_ideal", cg_d) ||
        !cactiRow(dram_table_nm, "-C_fringe", cf_d) ||
        !cactiRow(dram_table_nm, "-Vdd", vd_d)) return false;
    if (!cactiRow(logic_node_nm, "-l_phy", lp_l) ||
        !cactiRow(logic_node_nm, "-C_g_ideal", cg_l) ||
        !cactiRow(logic_node_nm, "-C_fringe", cf_l) ||
        !cactiRow(logic_node_nm, "-Vdd", vd_l)) return false;
    if (baseline_device < 0 || baseline_device > 4) return false;
    const int B = baseline_device;
    const int CD = (periph_device == 3 || periph_device == 4) ? periph_device : 4;   // PIMID 1.12.18: comm-dram (4) or lp-dram (3)
    const int LD = (leakage_device >= 0 && leakage_device <= 4) ? leakage_device : CD;   // 1.11.94: leakage column (area/dynamic keep comm-dram)
    if (!(vd_l[B] > 0.0) || !(lp_l[B] > 0.0)) return false;   // column unpopulated
    if (!(vd_d[CD] > 0.0) || !(lp_d[CD] > 0.0)) return false;

    fa = lp_d[CD] / lp_l[B];
    const double c_base = cg_l[B] + cf_l[B], c_cd = cg_d[CD] + cf_d[CD];
    if (!(c_base > 0.0)) return false;
    const double vr = vd_d[CD] / vd_l[B];
    fd = (c_cd / c_base) * vr * vr;

    /* 1.11.52: index the row the way CACTI itself does.
     *
     * The I_off_n rows are labelled by an OFFSET FROM 300 K, not by Celsius:
     * external/cacti/parameter.cc:175 selects a row with
     *     if (thermal_temp == (temperature - 300))
     * where `temperature` is g_ip->temp, the same Kelvin value PIMID emits as
     * sys.temperature. This code read the label as Celsius (temp_k - 273), so
     * at the default 350 K it took row 80 -- the row CACTI uses for 380 K --
     * while McPAT priced the design at 350 K. Measured on 22nm.dat: the
     * leakage factor was 6.81e-6 where the correct row gives 1.035e-5, i.e.
     * the DRAM-periphery leakage ratio was understated by ~34%. With the
     * 1.11.52 temperature knob the error was a fixed +27..+30 K offset at
     * every legal setting, coinciding only at 400 K by clamping accident. */
    /* PIMID (1.12.105): any integer temperature; off the 10 K grid the rows are
     * interpolated as CACTI does (cactiRowAtK). On the grid the row is the
     * tabulated one, as before. */
    if (!cactiRowAtK(dram_table_nm, "-I_off_n", io_d, temp_k)) return false;
    if (!cactiRowAtK(logic_node_nm, "-I_off_n", io_l, temp_k)) return false;
    if (!(io_l[B] > 0.0)) return false;
    if (!(io_d[LD] > 0.0) || !(vd_d[LD] > 0.0)) return false;   // 1.11.94: an unpopulated column refuses
    const double vr_l = vd_d[LD] / vd_l[B];
    fl = (io_d[LD] / io_l[B]) * vr_l;
    /* 1.11.54: GATE leakage gets its OWN ratio. The transform
     * scaled gate leakage by fl -- a SUBTHRESHOLD ratio derived from the
     * I_off_n rows -- but gate leakage is oxide tunnelling, which McPAT
     * computes with cmos_Ig_leakage and CACTI tabulates separately as
     * I_g_on_n. The two do not track each other: at 22 nm the comm-dram
     * device's off-current is ~10x the hp device's while its gate current is
     * a different ratio entirely, so applying one to the other mis-scales a
     * term PIMID reports (gate_leakage is read, not merely displayed).
     * Falls back to fl when a table lacks the rows, so an older .dat cannot
     * turn this into a hard failure. */
    double ig_d[5], ig_l[5];
    if (cactiRowAtK(dram_table_nm, "-I_g_on_n", ig_d, temp_k) &&
        cactiRowAtK(logic_node_nm, "-I_g_on_n", ig_l, temp_k) &&
        ig_l[B] > 0.0 && ig_d[LD] > 0.0) {
        fg = (ig_d[LD] / ig_l[B]) * vr_l;
    } else {
        /* MEASURED 1.11.54: CACTI tabulates NO gate-leakage current for the
         * DRAM device columns -- I_g_on_n is 0 for both lp-dram and comm-dram
         * at 22, 32 and 45 nm, while the logic columns carry real values. So
         * this branch is the one that runs today, at every node, and the
         * gate-leakage ratio is UNSOURCED.
         *
         * The subthreshold ratio stands in for it, which is directionally
         * defensible rather than arbitrary: both mechanisms move the same way
         * between these devices. A periphery transistor is high-Vt (hence
         * fl ~ 1e-5, a huge subthreshold reduction) AND thick-oxide, because
         * it must withstand the boosted wordline rail -- and gate leakage is
         * exponential in oxide thickness, so it too collapses. The magnitude
         * is not sourced and is stated as such wherever it is reported. */
        fg = fl;
    }
    return true;
}

/* (1.12.295): see mcpat_wrapper.h. */
bool McPATWrapper::logicEnergyRatio(double nm, double ref_nm, double& ratio) {
    double e = 0.0, er = 0.0;
    ratio = 0.0;
    if (!::pimid_dst_energy_at(nm, e) || !::pimid_dst_energy_at(ref_nm, er) || !(e > 0.0) || !(er > 0.0)) return false;
    ratio = e / er;
    return true;
}

/* 1.12.18: the CV/I delay ratio between two device columns, the
 * same physics the DRAM-periphery clock ceiling uses (1.11.35). */
bool McPATWrapper::deviceDelayRatio(int table_nm, int dev_a, int dev_b, double& ratio) {
    ratio = 0.0;
    if (dev_a < 0 || dev_a > 4 || dev_b < 0 || dev_b > 4) return false;
    double cg[5], cf[5], vdd[5], ion[5];
    if (!cactiRow(table_nm, "-C_g_ideal", cg) || !cactiRow(table_nm, "-C_fringe", cf) ||
        !cactiRow(table_nm, "-Vdd", vdd) || !cactiRow(table_nm, "-I_on_n", ion)) return false;
    if (!(ion[dev_a] > 0.0) || !(ion[dev_b] > 0.0)) return false;
    const double ta = (cg[dev_a] + cf[dev_a]) * vdd[dev_a] / ion[dev_a];
    const double tb = (cg[dev_b] + cf[dev_b]) * vdd[dev_b] / ion[dev_b];
    if (!(ta > 0.0) || !(tb > 0.0)) return false;
    ratio = ta / tb;
    return true;
}

bool McPATWrapper::periphFactorsFor(int dram_table_nm, int logic_node_nm,
                                    int baseline_device, int temp_k,
                                    double& fa, double& fd, double& fl,
                                    int periph_device, int leakage_device) {
    double fg_unused = 0.0;   // 1.11.54: reporting callers do not need it
    return periphFamilyFactors(dram_table_nm, logic_node_nm, baseline_device,
                               temp_k, fa, fd, fl, fg_unused, leakage_device, periph_device);   // (1.12.101): the priced leakage column
}

/* 1.11.51 (L105/L68): the legacy 3-arg wrapper is GONE. It priced the
 * baseline at the DRAM table's own node with device hp and 350 K, while
 * main.cpp derived the same factors at the CONFIGURED logic node, corner
 * baseline and temperature -- two factor computations in one run, and the
 * XML (the applied one) was the wrong one. Every caller now names all four
 * inputs; a table that cannot be read is a hard stop, not a fallback. */
static void periphFamilyFactorsCfg(int table_nm, int logic_node_nm,
                                   int baseline_device, int temp_k,
                                   double& fa, double& fd, double& fl,
                                   double& fg,     // 1.11.54 (E004)
                                   int leakage_device = 4,   // 1.11.94
                                   int periph_device = 4) {  // PIMID 1.12.18 (per-die process)
    if (!periphFamilyFactors(table_nm, logic_node_nm, baseline_device,
                             temp_k, fa, fd, fl, fg, leakage_device, periph_device)) {
        std::cerr << "[power] FATAL: cannot derive the DRAM-periphery factors"
                  << " (" << (periph_device == 3 ? "lp-dram" : "comm-dram") << " from " << table_nm << "nm.dat / baseline"
                  << " device " << baseline_device << " from "
                  << logic_node_nm << "nm.dat at " << (temp_k - 273)
                  << "C).\n";
        std::exit(2);
    }
}

/* 1.11.29 (step 1): does this link class have an off-package
 * SerDes PHY? McPAT's withPHY includes/excludes BOTH the SerDes area and its
 * dynamic term, so it is the single largest structural lever we have -- and
 * PIMID emitted the literal 1 for every class.
 *
 * An INTERPOSER link is a wide parallel on-package connection over microbumps:
 * no serialiser, no equaliser, no CDR. Charging it a full off-package SerDes
 * is wrong in KIND, not degree -- which is why it leads this ordering. Our own
 * termination model already returns zero for HBM "by physics (interposer)",
 * and our link table prices it at 0.5 pJ/bit against PCIe gen5's 7.0; paying
 * for a SerDes here contradicted both in the same run.
 *
 * Everything else in the table (PCIe, CXL, NVLink, UALink) genuinely rides a
 * SerDes, so they keep the PHY. CXL in particular runs on the PCIe gen5/6
 * electrical PHY -- pricing its PHY as PCIe is correct; what CXL adds beyond
 * it is coherence logic, which we do NOT model and which is recorded as an
 * acknowledged omission rather than invented. */
/* 1.11.29 (step 3): per-lane SerDes rate, Gb/s, cited per class. McPAT's
 * dynamic term is 10 mW/(Gb/s) x rate, and the rate was the literal 4 --
 * PCIe 2.0. These are the published signalling rates of the classes our link
 * table already prices:
 *   PCIe gen3  8.0 GT/s    gen4 16.0    gen5 32.0    (PCI-SIG)
 *   CXL 1.1/2.0 rides the gen5 PHY; CXL 3.0 the gen6 PHY -> gen5 rate here,
 *              which is also why pricing its PHY as PCIe is correct: it IS.
 *   NVLink 4.0 100 Gb/s per differential pair (NVIDIA)
 *   UALink 1.0 200G-class SerDes
 *   interposer parallel, no SerDes -- withPHY=0, so the rate is unused.
 * Returns <=0 when the class is unknown, which leaves McPAT's historical 4
 * rather than inventing a rate for something we cannot name. */
double McPATWrapper::linkSerDesLaneGbps(const std::string& link_type) {
    /* (serial links calibrated): the class's lane rate from the ONE
     * specification table (CactiIOWrapper specFor), which the timing preset
     * reads too. This table had NVLink at 100 Gb/s against specFor's 25 and CXL
     * 3.0 at gen5's 32. */
    if (!linkHasSerDes(link_type)) return -1.0;
    return PIMID::CactiIOWrapper::linkRateGTs(link_type);
}

bool McPATWrapper::linkHasSerDes(const std::string& link_type) {
    if (link_type.rfind("interposer", 0) == 0) return false;
    if (link_type == "dram_channel") return false;   // 1.11.103: the DRAM channel's I/O is the DRAM energy model's
    return true;
}

/* 1.11.34: lanes per PHY module, from UCIe. An interposer link is NOT counted
 * in PCIe lanes -- UCIe organises the advanced package (interposer/bridge) in
 * modules of N=64 single-ended unidirectional data lanes, against N=16 for the
 * standard organic package. Defaulting an interposer to a PCIe lane count was
 * a category error: they are different quantities.
 * Returns <=0 when the class has no module structure of its own, leaving the
 * user's power.link.num_lanes to govern. */
int McPATWrapper::linkLanesPerModule(const std::string& link_type) {
    if (link_type.rfind("interposer", 0) == 0) return 64;   // UCIe advanced pkg
    /* (serial links calibrated): NVLink and UALink have the product's own
     * lane (signal pair) structure (specFor); PCIe / CXL: the user's lanes. */
    if (link_type.rfind("nvlink", 0) == 0 || link_type.rfind("ualink", 0) == 0)
        return PIMID::CactiIOWrapper::linkDefaultLanes(link_type);
    return -1;                                              // SerDes classes: user lanes
}

/* 1.11.34: does this class run a transaction/data-link protocol stack?
 * YES for every class we model, INCLUDING interposer -- and that reverses an
 * earlier assumption of mine. UCIe's die-to-die adapter explicitly carries
 * "PCIe flit mode" and "CXL flit mode" over the D2D link, so the protocol
 * logic McPAT prices as ctrl_area is genuinely present; only the SerDes is
 * not. Removing the stack for interposer, as this release first proposed,
 * would have under-counted real silicon.
 * (UCIe: FDI between protocol layer and adapter, RDI between adapter and PHY.)
 *
 * NOT SOURCEABLE, stated rather than guessed: UCIe PHY AREA. No public mm^2 or
 * gate count exists -- the IP vendors do not publish it -- so an interposer
 * PHY's area is McPAT's PCIe controller minus its SerDes, which is a bound
 * rather than a measurement. */
bool McPATWrapper::linkHasProtocolStack(const std::string& /*link_type*/) {
    return true;
}

McPATWrapper::LinkEnergyBand
McPATWrapper::linkEnergyBandPJPerBit(const std::string& link_type) {
    LinkEnergyBand b;
    /* PCIe gen5. SOURCED BAND, and the reason this change exists: the old
     * scalar was 7.0, which is BELOW the lowest published figure. A single
     * value picked without looking at the spread landed outside the spread.
     *   7.6  pJ/bit  PCIe gen5/SAS4 SerDes, Samsung 8LPP (semiwiki)
     *  11.4  pJ/bit  32 Gb/s NRZ 37dB SerDes, 10nm CMOS, PCIe Gen5 --
     *                INCLUDING PLL and clocking (IEEE, doc 9075947)
     * The 1.5x spread is mostly what the measurement counted: clocking in or
     * out. That is a boundary, not noise, so both ends are carried. */
    /* (serial links calibrated): sources named. 7.6: Analog Bits Gen5/SAS4
     * SerDes on Samsung 8LPP, "0.583 sq. mm and 7.6 pj/bit" (T. Simon, "Low Power
     * High Performance PCIe SerDes IP for Samsung Silicon", SemiWiki, 2021-12-02,
     * from M. Tirupattur's SAFE Forum talk); 11.4: Intel, "A 32Gb/s NRZ 37dB SerDes
     * in 10nm CMOS to Support PCI Express Gen 5 Protocol", CICC 2020 (M. Bichan et
     * al.), "11.4pJ/bit including PLL and clocking". Reference (not in the band):
     * NVIDIA's NVLink-C2C "1.3 picojoules per bit ... 5x the energy efficiency of
     * the existing PCIe Gen 5 standard" (NVIDIA blog, 2022-08-19) puts gen5 at
     * ~6.5 pJ/bit. */
    if (link_type.rfind("pcie_gen5", 0) == 0) {
        b.lo = 7.6; b.hi = 11.4;
        b.provenance = "7.6 Analog Bits Gen5 SerDes Samsung 8LPP (SemiWiki 2021) .. 11.4 Intel 10nm incl PLL+clocking (CICC 2020)";
        return b;
    }
    /* PCIe gen4. TWO published figures, and the gap between them is a
     * BOUNDARY, not a spread -- they measure different things:
     *   1.93 pJ/bit  TRANSMITTER ONLY, 16 Gb/s, 28 nm CMOS, including
     *                interface, bias and BIST (MDPI Electronics 10(1):68)
     *   6.0  pJ/bit  FULL SerDes (TX+RX), Analog Bits Gen4 1-16G on Samsung
     *                7LPP/5LPE (semiwiki)
     * A real link needs both ends, so 1.93 is a LOWER BOUND that no complete
     * link can reach, not an achievable full-link figure. Carried as the band
     * floor with that stated, because hiding it would discard the measurement
     * and inventing a TX+RX total from it would be fabrication. */
    /* (serial links calibrated): a second FULL-SerDes point, "It uses 117.7
     * mW per lane at 16Gbps (7.35mW/Gbps)" (the Gen4 SerDes of a Samsung NVMe SSD,
     * SemiWiki 2021-12-02, as above), beside "The Gen4 silicon is 1-16G with power
     * coming in at 6 pj/bit" (ibid.). The band is the two full-link figures; the
     * 1.93 transmitter-only figure (W. Bae, S.-Y. Cho, D.-K. Jeong, MDPI
     * Electronics 10(1):68, 2021) stays a stated bound below it. */
    if (link_type.rfind("pcie_gen4", 0) == 0) {
        b.lo = 6.0; b.hi = 7.35;
        b.provenance = "6.0 Analog Bits Gen4 Samsung 7LPP/5LPE .. 7.35 Gen4 SSD SerDes 117.7 mW/lane at 16G (SemiWiki 2021); 1.93 TX-only 28nm (MDPI 2021) is a bound below the band";
        return b;
    }
    /* PCIe gen3: one figure, and it RETIRES the 5.0 this table used to return,
     * which had no source. Analog Bits Gen3 1-8G on Samsung 7LPP/5LPE. */
    /* (serial links calibrated): a second point, "~54mW and ~6.8 mW/Gbps" (PCIe
     * Gen3 in 28 FDSOI and 28LP bulk, dynamic power; SemiWiki 2021-12-02, as above);
     * the Synopsys PHY target "less than 5mW/Gb/lane" (R. Solomon, "Power Gating:
     * Reducing PCI Express Power Consumption to Mobile Levels", Synopsys technical
     * bulletin, 2015) lies inside. */
    if (link_type.rfind("pcie_gen3", 0) == 0) {
        b.lo = 4.0; b.hi = 6.8;
        b.provenance = "4.0 Analog Bits Gen3 Samsung 7LPP/5LPE .. 6.8 Gen3 28nm FDSOI/LP dynamic (SemiWiki 2021)";
        return b;
    }
    /* CXL rides the gen5 PHY plus a coherence delta, so its band is the gen5
     * band shifted by that delta -- derived from gen5, not independently
     * asserted, so the two cannot drift apart. */
    if (link_type.rfind("cxl", 0) == 0) {
        LinkEnergyBand g5 = linkEnergyBandPJPerBit("pcie_gen5");
        /* 1.11.56: the delta is UNSOURCED and now says so out
         * loud. It is not a published measurement -- it is the difference
         * between two scalars this file has since retired as unsourced
         * themselves (cxl 8.4 minus pcie_gen5 7.0), so it inherits their
         * standing rather than repairing it. We cannot source it: no
         * published figure separates CXL's coherence-controller energy from
         * the gen5 PHY it rides. It is kept because deleting it would assert
         * the opposite unsourced claim (that coherence is free), and it is
         * warned about once per process so a run that prices a CXL link
         * cannot present the +1.4 pJ/bit as a fact. */
        const double coherence_delta = 1.4;
        static bool warned_cxl_delta = false;
        if (!warned_cxl_delta) {
            warned_cxl_delta = true;
            if (pimid::debugChecks())
                std::cerr << "[McPATWrapper] WARNING: the CXL coherence delta ("
                          << coherence_delta << " pJ/bit, added to both ends of "
                             "the PCIe gen5 band) is UNSOURCED -- it is the "
                             "difference of two retired unsourced scalars, not a "
                             "published measurement. It governs the link SerDes "
                             "dynamic energy and the reported link-energy band "
                             "for every cxl* link type." << std::endl;
            else
                std::cerr << "[McPATWrapper] NOTE: the CXL coherence delta ("
                          << coherence_delta << " pJ/bit, added to both ends of "
                             "the PCIe gen5 band) governs the link SerDes "
                             "dynamic energy and the reported link-energy band "
                             "for every cxl* link type." << std::endl;
        }
        b.lo = g5.lo + coherence_delta;
        b.hi = g5.hi + coherence_delta;
        b.provenance = pimid::debugChecks() ? "gen5 band + 1.4 coherence delta (delta UNSOURCED: difference of two retired scalars, not a measurement)"
                                           : "gen5 band + 1.4 coherence delta";
        /* (serial links calibrated): CXL 3.0 runs the PCIe 6.0 64 GT/s PAM4
         * PHY; no published value found for a 64 GT/s PCIe 6.0 PHY's energy per
         * bit, so the gen5 band is carried for it and the text says so. */
        if (link_type.rfind("cxl_3", 0) == 0)
            b.provenance = pimid::debugChecks() ? "gen5 band + 1.4 coherence delta, CARRIED for a 64 GT/s PCIe 6.0 PHY: NO PUBLISHED SOURCE FOUND (delta UNSOURCED)"
                                               : "gen5 band + 1.4 coherence delta, carried for a 64 GT/s PCIe 6.0 PHY";
        return b;
    }
    /* UCIe. The range was ALREADY sourced and written down here, then thrown
     * away by returning 0.5. ADVANCED package (interposer/bridge, <=2 mm):
     * 0.25-0.5 pJ/bit. STANDARD package (organic, <=25 mm): 0.5-1 pJ/bit.
     * (uciexpress.org; UCIe overview, Hot Chips 2023 tutorial.) We model the
     * advanced package, so that is the band carried. */
    if (link_type.rfind("interposer", 0) == 0) {
        b.lo = 0.25; b.hi = 0.5;
        b.provenance = "UCIe advanced package 0.25-0.5 (uciexpress.org, HC2023)";
        return b;
    }
    /* NVLink. TWO ANGLES, which is what makes this a band rather than a point:
     *   1.17 pJ/bit  measured PHY -- 25 Gb/s/pin ground-referenced single-ended
     *                signalling, 16 nm FinFET (NVIDIA Research, JSSC 2019)
     *   1.30 pJ/bit  NVIDIA's product-level figure for NVLink
     * A research PHY and a shipped product are different claims; keeping both
     * ends preserves that rather than averaging one into the other. */
    /* (serial links calibrated): the 1.30 is NVLink-C2C's, "data transfers that
     * consume just 1.3 picojoules per bit" (NVIDIA blog on Hot Chips 34,
     * 2022-08-19), an on-package link; the 1.17 is J. Poulton et al., "A 1.17-pJ/b,
     * 25-Gb/s/pin Ground-Referenced Single-Ended Serial Link for Off- and
     * On-Package Communication", JSSC 54(1), 2019, 16 nm. No published value found
     * for the board-level NVLink 3.0 / 4.0 PHY; both are carried for it as a
     * LOWER BOUND (short-reach figures), and C2C takes its own figure. */
    if (link_type.rfind("nvlink_c2c", 0) == 0) {
        b.lo = b.hi = 1.30; b.single_point = true;
        b.provenance = "1.3 NVLink-C2C (NVIDIA, Hot Chips 34 blog 2022)";
        return b;
    }
    if (link_type.rfind("nvlink", 0) == 0) {
        b.lo = 1.17; b.hi = 1.30;
        b.provenance = pimid::debugChecks() ? "board-level NVLink 3/4 PHY: NO PUBLISHED SOURCE FOUND; carried 1.17 GRS 16nm (JSSC 2019) .. 1.30 NVLink-C2C (NVIDIA 2022), short-reach figures, a LOWER BOUND"
                                           : "board-level NVLink 3/4 PHY: carried 1.17 GRS 16nm (JSSC 2019) .. 1.30 NVLink-C2C (NVIDIA 2022), short-reach figures, a LOWER BOUND";
        return b;
    }
    /* UALink 200G. SOURCED, and it RETIRES the 8.0 that D1 assumed from
     * "200G-class SerDes" -- the published figure is 3.5 pJ/bit for 200 Gb/s
     * reaching the edge of the board, INCLUDING the SerDes and short-reach
     * link DSP (arXiv 2510.15893). The old assumption was 2.3x above it.
     * Single point: only the short-reach case is published, so a longer-reach
     * UALink would sit above this and that end is NOT sourced. */
    /* (serial links calibrated): the 3.5 is NOT in the cited paper. arXiv
     * 2510.15893 (M. Bernadskiy et al., "Accelerating Frontier MoE Training with 3D
     * Integrated Optics", 2025) states: "host SerDes in an LPO-based system are
     * expected to rely on DSPs and be in the range of 4.5-6 pJ/bit" and "5 pJ/bit
     * for LR class 112 Gb/s PAM-4 SerDes with DSP", citing ISSCC 2021 11.2 and
     * ISSCC 2022 (5 nm LR). 112G-class figures: no published value found at 200G. */
    if (link_type.rfind("ualink", 0) == 0) {
        b.lo = 4.5; b.hi = 6.0;
        b.provenance = pimid::debugChecks() ? "4.5-6 host SerDes with DSP, 112G class (arXiv 2510.15893); 200G NOT published; retires 3.5 (not in the cited paper)"
                                           : "4.5-6 host SerDes with DSP, 112G class (arXiv 2510.15893), carried for 200G; retires 3.5 (not in the cited paper)";
        return b;
    }
    /* 1.11.103: a DIMM-resident device is reached
     * over its own DRAM channel. The channel's I/O and termination energy is
     * priced per access by the DRAM energy model (current-difference IDD + termination),
     * so this class carries NO separate link energy: the band stays invalid
     * on purpose and the caller prices 0 pJ/bit and says why. */
    if (link_type == "dram_channel") {
        b.provenance = "no separate link energy: the DRAM channel's I/O and termination are priced by the DRAM energy model";
        return b;
    }
    return b;   // invalid: caller warns and prices at zero
}

double McPATWrapper::linkEnergyPJPerBit(const std::string& link_type) {
    LinkEnergyBand b = linkEnergyBandPJPerBit(link_type);
    /* 1.11.56: applied(), not mid(). A band end flagged as a
     * BOUND is not a candidate value to average -- see the gen4 entry. */
    return b.valid() ? b.applied() : -1.0;
}

void McPATWrapper::setPCIeStats(const PCIeStats& stats) {
    pcie_stats_ = stats;
    power_computed_ = false;
}

void McPATWrapper::setDeviceProfile(DeviceProfile profile) {
    device_profile_ = profile;
    power_computed_ = false;
}

void McPATWrapper::createMcPATInput() {
    /* 1.11.56: these lines go to STDERR now. This function used
     * to run twice -- once in the parent (dead work, removed) and once in the
     * forked child -- and the parent's copy was where the log line came from.
     * With the dead call gone the only remaining caller is the child, whose
     * STDOUT is /dev/null, so on std::cout the diagnostic would have
     * disappeared along with the dead work. Stderr survives the redirect. */
    /* 1.11.60: SAY WHICH PASS THIS IS. There are two,
     * and until now both announced themselves with the same two lines, so the
     * log showed "Generated XML configuration:" twice -- once for
     * /tmp/mcpat_input_0.xml, which initialize() writes from a wrapper no
     * setter has touched and which nothing ever reads, and once for the file
     * the run was really priced from. A reader had no way to tell them apart
     * and would naturally take the first. initialize() is the only caller that
     * reaches here with initialized_ still false, so that flag names the pass
     * exactly. */
    const bool priced_pass = initialized_;
    std::cerr << (priced_pass
                    ? "[McPATWrapper] Creating McPAT configuration"
                    : "[McPATWrapper] Validating McPAT configuration "
                      "(pre-setter probe; not the priced input)")
              << std::endl;

    if (!config_.xml_file.empty() && user_provided_xml_) {
        std::cerr << "  Using XML file: " << config_.xml_file << std::endl;
        valid_ = true;
        return;
    }

    // Generate XML configuration from parameters
    std::string xml_content = generateXMLConfig();

    // Write to temporary file for McPAT.
    /* Unique per call so cosim per-node analysis does not overwrite the host
     * XML before we can examine it.
     * 1.11.56: this path is NOT diagnostic-only, whatever the
     * old note said -- it is the file the forked child hands to ParseXML, so
     * the index is load-bearing. It is also why the parent-side generation in
     * computePower() was dead work: a second call here hands back a different
     * name, so a caller cannot pre-generate "the" XML for the child. */
    /* 1.11.56 (main.cpp half): the PARENT names the file when it
     * wants to archive it. The index lives in a function-local static that
     * only the child increments, so the parent could never predict the path
     * -- which is why the archive step in main.cpp had been copying a name
     * nothing writes. When pending_xml_path_ is set the child writes there
     * and the parent knows where to look; otherwise the old indexed name
     * stands. */
    std::string temp_xml;
    if (!pending_xml_path_.empty()) {
        temp_xml = pending_xml_path_;
    } else {
        static int xml_call_idx = 0;
        temp_xml = "/tmp/mcpat_input_" + std::to_string(xml_call_idx++) + ".xml";
    }
    std::ofstream xml_file(temp_xml);
    if (!xml_file) {
        throw std::runtime_error("Failed to create McPAT XML file");
    }

    xml_file << xml_content;
    xml_file.close();

    config_.xml_file = temp_xml;
    valid_ = true;

    /* 1.11.60: the probe's file is labelled as a probe.
     * It is left on disk rather than removed: config_.xml_file points at it,
     * and a direct caller of runMcPAT() (no fork, no pending path) still
     * relies on that. What changes is that the log no longer presents it as
     * the priced input. */
    std::cerr << (priced_pass ? "  Generated XML configuration: "
                              : "  Wrote configuration probe (unpriced, unread): ")
              << temp_xml << std::endl;  // 1.11.56 (C014), 1.11.60 (C006)
}

/* 1.11.57 (latent C015): the CACTI tech-node clamp, LIFTED OUT of runMcPAT()
 * so that it can be applied in the parent process. Answering the finding's
 * question -- "make the clamp visible to the parent, or make the parent stop
 * believing it applied" -- with the FIRST option, and here is why.
 *
 * WHAT WAS WRONG. runMcPAT() is called from exactly one place: inside the
 * forked child in computePower(). The clamp wrote config_.tech_node_nm = 22
 * in the CHILD's address space. The child serialises power and area numbers
 * back through the result blob and then _Exit()s; config_ does not travel.
 * So the parent kept the node the caller asked for while every number it
 * received had been priced at the clamped node -- and printDetailedResults()
 * prints "Technology: <config_.tech_node_nm> nm" from the parent's copy. A
 * 16 nm request would have been validated at 16, printed at 16, and priced
 * at 22, with the warning line the only evidence and nothing tying it to the
 * report. The same stale field also feeds periphFamilyFactorsCfg() in the
 * parent's block-split, so the two halves could have disagreed about which
 * node's device tables applied.
 *
 * WHY IT WAS INVISIBLE. No reachable path can request a sub-22 nm node any
 * more. Every McPATWrapper construction in main.cpp routes its node through
 * validateTechNodeNm(), which accepts only 22-90 nm ((1.12.294): a node between
 * the 22, 32, 45, 65 and 90 nm tables is interpolated) and exits
 * otherwise, and the process-family pins can only reassign 22 or 32. So the
 * clamp has not fired since that validator landed, and the wrapper's own
 * 7-90 nm window in validateConfiguration() is never the binding constraint.
 *
 * WHY VISIBLE RATHER THAN REMOVED. The clamp is a real CACTI limit, not a
 * fallback we invented, and this class is constructible from outside main.cpp
 * (it is a public API with public setters). Keeping the clamp and making the
 * parent see it is the option that stays correct if someone constructs a
 * wrapper directly; making the parent "stop believing it applied" would mean
 * refusing out-of-range nodes here, which duplicates main.cpp's validator and
 * turns a survivable case into a hard failure for a caller that never asked
 * for one. Latched so the parent's warning is not repeated by the child that
 * inherits it across fork(). */
void McPATWrapper::clampTechNodeForCacti() {
    /* (1.12.298): CACTI prices 7-180 nm; 7-21 nm on the 22 nm table at F = N (external/cacti/parameter.cc).
     * It was 22-180 nm, with a node below 22 clamped to 22. */
    if (config_.tech_node_nm < 7) {
        if (!warned_tech_clamp_) {
            warned_tech_clamp_ = true;
            std::cerr << "[McPATWrapper] Warning: " << config_.tech_node_nm
                      << "nm not supported by CACTI (min 7nm). Clamping to 22nm for power estimation."
                      << " The configuration now READS 22nm everywhere, including"
                      << " the printed report -- the priced node and the reported"
                      << " node are the same number by construction."
                      << std::endl;
        }
        config_.tech_node_nm = 22;
    } else if (config_.tech_node_nm > 180) {
        if (!warned_tech_clamp_) {
            warned_tech_clamp_ = true;
            std::cerr << "[McPATWrapper] Warning: " << config_.tech_node_nm
                      << "nm not supported by CACTI (max 180nm). Clamping to 180nm for power estimation."
                      << " The configuration now READS 180nm everywhere, including"
                      << " the printed report."
                      << std::endl;
        }
        config_.tech_node_nm = 180;
    }
}

void McPATWrapper::runMcPAT() {
    /* 1.11.57 (latent C015): still applied here, but computePower() has
     * already applied it in the parent, so this call is a no-op in the normal
     * flow and exists only for a direct caller of runMcPAT(). */
    clampTechNodeForCacti();

    // Regenerate XML with current stats (uses clamped tech_node_nm)
    createMcPATInput();

    if (config_.xml_file.empty()) {
        throw std::runtime_error("[McPATWrapper] No XML file available for McPAT");
    }

    // Save CWD and stdout early so they can be restored in both success and error paths
    char saved_cwd[PATH_MAX];
    bool cwd_saved = (getcwd(saved_cwd, sizeof(saved_cwd)) != nullptr);
    std::streambuf* orig_cout = std::cout.rdbuf();

    try {
        // Clean up any previous McPAT objects
        delete mcpat_processor_;
        mcpat_processor_ = nullptr;
        delete mcpat_parser_;
        mcpat_parser_ = nullptr;

        // McPAT global: optimize for target clock rate
        opt_for_clk = true;

        // Parse XML
        mcpat_parser_ = new ParseXML();
        std::string xml_path = config_.xml_file;
        std::vector<char> path_buf(xml_path.begin(), xml_path.end());
        path_buf.push_back('\0');
        mcpat_parser_->parse(path_buf.data());

        // CACTI reads tech_params/*.dat via relative paths -- chdir to CACTI data dir
#ifdef CACTI_DATA_DIR
        if (chdir(CACTI_DATA_DIR) != 0) {
            std::cerr << "[McPATWrapper] Warning: Could not chdir to CACTI data directory: "
                      << CACTI_DATA_DIR << std::endl;
        }
#endif

        // Suppress McPAT/CACTI verbose output.
        // When running inside a subprocess-isolated McPAT child (env var set by
        // computePower()), skip the rdbuf swap entirely: CACTI may call exit(0)
        // on error_checking() failure, and the atexit cleanup of std::cout
        // would then dereference an rdbuf whose stack lifetime ended via the
        // throw/unwind path -- producing a spurious SIGSEGV in the child even
        // when CACTI itself exited cleanly. fd-level redirection (done by the
        // child) handles silencing for the subprocess case.
        const bool in_isolated_child = (getenv("PIMID_MCPAT_CHILD") != nullptr);
        std::ostringstream suppress;
        if (!in_isolated_child) {
            std::cout.rdbuf(suppress.rdbuf());
        }

        // Processor constructor does all computation
        mcpat_processor_ = new Processor(mcpat_parser_);

        // Restore stdout
        if (!in_isolated_child) {
            std::cout.rdbuf(orig_cout);
        }

        // Restore original working directory
        if (cwd_saved) {
            if (chdir(saved_cwd) != 0) { /* ignore */ }
        }

        valid_ = true;
        std::cout << "[McPATWrapper] McPAT power analysis complete" << std::endl;
    } catch (const std::exception& e) {
        // CRITICAL: Restore stdout and CWD before propagating error
        std::cout.rdbuf(orig_cout);
        if (cwd_saved) {
            if (chdir(saved_cwd) != 0) { /* ignore */ }
        }

        delete mcpat_processor_;
        mcpat_processor_ = nullptr;
        delete mcpat_parser_;
        mcpat_parser_ = nullptr;
        valid_ = false;
        throw std::runtime_error(std::string("[McPATWrapper] McPAT failed: ") + e.what());
    } catch (...) {
        std::cout.rdbuf(orig_cout);
        if (cwd_saved) {
            if (chdir(saved_cwd) != 0) { /* ignore */ }
        }

        delete mcpat_processor_;
        mcpat_processor_ = nullptr;
        delete mcpat_parser_;
        mcpat_parser_ = nullptr;
        valid_ = false;
        throw std::runtime_error("[McPATWrapper] McPAT failed with unknown error");
    }
}

// ---------------------------------------------------------------------------
// Subprocess-isolated power analysis.
//
// McPAT links CACTI 6.5-P, which carries non-reentrant globals (interface_ip
// in particular). A second McPAT::Processor() constructor in the same process
// inherits dirty globals from the first call and reliably crashes inside CACTI
// (e.g. "Must have at least one port") during dual-McPAT cosim runs. Restarting
// the process between calls is the only realistic isolation for that library.
//
// Implementation: fork() per computePower(). The child runs the existing
// in-process McPAT pipeline and serializes the result-cache fields it would
// have populated (POD doubles + a small vector of PowerMetrics) to a temp
// file, then _exits. The parent waits, reads the blob, populates its own
// cache. Existing getXxxPower()/area accessors are unchanged because they
// read from those cache fields, not the Processor object itself.
//
// On child crash (non-zero exit / signal), the parent throws -- same surface
// as the original in-process exception path.
// ---------------------------------------------------------------------------
namespace {
struct ResultBlob {
    /* 1.11.57 (latent C012): SELF-IDENTIFYING HEADER. The blob used to carry
     * no statement of what question it answered -- see inputFingerprint()
     * below for the failure that made possible. `magic` catches a file that
     * is not one of ours or was written by a differently-laid-out build;
     * `fingerprint` must equal the parent's own recomputation over the inputs
     * it configured, or the parent refuses the file instead of unpacking it
     * into its result cache. Both are first so a short/truncated file fails
     * on them rather than on a plausible-looking double. */
    uint64_t magic;
    uint64_t fingerprint;
    // Cached PowerMetrics for ComponentType enum entries we extract.
    // 7 entries today: CORE, L1_CACHE, L2_CACHE, L3_CACHE, MEMORY_CONTROLLER,
    // NOC, PCIE. Fixed-size to keep the blob layout trivially POD.
    static constexpr int kNumComponents = 7;
    McPATWrapper::PowerMetrics component_power[kNumComponents];
    McPATWrapper::PowerMetrics system_power;
    double peak_power;
    double core_area_mm2;
    double pcie_area_mm2;   // 1.11.29: link controller area (was dropped)
    double l2_area_mm2;
    double l3_area_mm2;
    double noc_area_mm2;
    double mc_area_mm2;
    double total_area_mm2;
    int num_noc_levels;          // entries that follow, can be 0
    /* 1.9.36: per-core intra-core split (dynamic+leakage, watts, ONE core).
     * Needed because a processing element declared as an ALU is emitted with
     * byte-identical input to an in-order core, so it is charged for an
     * instruction fetch unit, address translation, a load/store unit, a
     * scheduler and a floating-point unit it does not have. Replacing that with
     * a real ALU model cannot be VALIDATED without first knowing how much of the
     * present figure belongs to the parts being removed. Only the child holds
     * the model object, and its standard output is sent to the null device on
     * purpose, so the split has to travel back the same way the areas do. */
    double core_ifu_w, core_lsu_w, core_mmu_w, core_exu_w, core_pipe_w, core_undiff_w;
    /* 1.11.93 (F6): the predictor inside the fetch unit (one core template):
     * BTB area, direction predictor + RAS area, and their runtime power. */
    double core_btb_area_mm2, core_bpt_area_mm2, core_bp_w;
    /* 1.11.90: the McPAT fork's substitution ledger (basic_components.h),
     * one count per kind: array power clamps and unsolved arrays, router
     * sanitiser clamps, links left at zero power, non-finite reduction
     * factors. The child cannot refuse on its own behalf without losing the
     * count, so it carries them back and the PARENT refuses. */
    int subst_counts[5];   // 1.11.106: + zeroed wires (PIMID_SUBST_WIRE)
    /* 1.12.18: the clock-network share of each component above (Wattch clock
     * model, D. Brooks, V. Tiwari, M. Martonosi, ISCA 2000; McPAT logic.h
     * ClockNetwork), already inside component_power. */
    McPATWrapper::PowerMetrics clock_power[kNumComponents];
    double clock_ungated_w[kNumComponents];   // reference: the same, ungated (dynamic, W)
    McPATWrapper::LinkModelReadback link_readback;   // 1.12.18: McPAT's UCIe link model
    /* PIMID 1.12.18 (per-die clock trunk): McPAT's trunks, one per die kind. */
    static constexpr int kMaxTrunks = 4;
    int num_trunks;
    McPATWrapper::TrunkDie trunks[kMaxTrunks];
    McPATWrapper::PowerMetrics trunk_power;
    /* (1.14.21) power.component_table: what the child replaced (zero records without a table). */
    int num_ct;
    McPATWrapper::CtRecord ct[McPATWrapper::kMaxCtRecords];
    // After this struct, num_noc_levels * sizeof(PowerMetrics) bytes follow.
};
constexpr McPATWrapper::ComponentType kComponentOrder[ResultBlob::kNumComponents] = {
    McPATWrapper::ComponentType::CORE,
    McPATWrapper::ComponentType::L1_CACHE,
    McPATWrapper::ComponentType::L2_CACHE,
    McPATWrapper::ComponentType::L3_CACHE,
    McPATWrapper::ComponentType::MEMORY_CONTROLLER,
    McPATWrapper::ComponentType::NOC,
    McPATWrapper::ComponentType::PCIE,
};

/* 1.11.57 (latent C012): the blob's format stamp. Bump it whenever the layout
 * of ResultBlob changes, so a file written by a different build is rejected
 * rather than reinterpreted. */
constexpr uint64_t kResultBlobMagic = 0x50494D4944425037ULL;  // "PIMIDBP7" (1.12.18: + clock_power, + link_readback; + per-die trunks; (1.14.21) + component-table records)

/* FNV-1a over raw bytes. Not a cryptographic hash and does not need to be:
 * its job is to make two DIFFERENT input sets collide with negligible
 * probability, not to resist an adversary. */
struct FnvHash {
    uint64_t h = 1469598103934665603ULL;
    void bytes(const void* p, size_t n) {
        const unsigned char* b = static_cast<const unsigned char*>(p);
        for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    }
    void operator()(uint64_t v)    { bytes(&v, sizeof v); }
    void operator()(int v)         { int64_t w = v; bytes(&w, sizeof w); }
    void operator()(bool v)        { unsigned char c = v ? 1 : 0; bytes(&c, 1); }
    void operator()(double v)      { bytes(&v, sizeof v); }
    void operator()(const std::string& s) { bytes(s.data(), s.size()); (*this)(0); }
};

}  // namespace

/* 1.11.57 (latent C012): EVERYTHING THAT CHANGES A McPAT ANSWER, hashed.
 *
 * WHAT WAS WRONG. computePower()'s result blob was keyed on the process id
 * alone -- "/tmp/pimid_mcpat_blob_<pid>.bin" -- and the archived XML on a
 * per-process counter. Neither key contained a single INPUT. The complete
 * list of inputs that move a McPAT number is the body of this function: every
 * SystemConfig field (core count and clock, pipeline depth, the pe_* datapath
 * description, issue width and functional-unit counts, device scope, the four
 * cache sizes, controller count and clock, the NoC block, tech node,
 * temperature, process family and its DRAM-periphery table, subarray pitch,
 * MC PHY tier, CACTI device corner, long-channel flag, thread count and
 * interconnect projection) plus every setter's state (total and busy cycles,
 * instruction count, the measured mix, the four cache access sets, MC reads
 * and writes, the MC technology block, the NoC level vector, the legacy NoC
 * activity struct, the PCIe stats, the power-gating spec and the device
 * profile). A key holding none of them cannot tell one question from
 * another, which is the definition of a cache that may answer a question it
 * was not asked.
 *
 * WHY IT WAS INVISIBLE. Within one process the calls are fully serialised by
 * waitpid() and the blob is std::remove()d on every exit path, and across
 * processes the pid differs, so no reachable configuration collides TODAY.
 * That is exactly why it was recorded as latent rather than fixed: the
 * protection is an accident of the current call pattern, not a property of
 * the key. Two threads calling computePower() on two wrappers -- the obvious
 * way to speed up a per-node cosim sweep -- would compute the same path from
 * the same getpid(), and each parent would read whichever child wrote last.
 * The result would be a complete, plausible, silently wrong power report for
 * one of the two nodes, with no diagnostic anywhere.
 *
 * THE FIX has two halves. The key now carries the fingerprint AND a
 * per-call sequence number, so two concurrent calls cannot name the same
 * file; and the blob carries the fingerprint INSIDE it, which the parent
 * checks against its own recomputation before unpacking. The second half is
 * the one that matters: a filename can be made unique, but only a stamped
 * payload can prove that the numbers in it answer the configuration this
 * wrapper is holding.
 *
 * MAINTENANCE. A field added to SystemConfig or a new setter added to this
 * class must be added here too. A missing field does not break the build --
 * it silently narrows the key -- so the rule is: if it reaches the XML, it
 * belongs in this function. config_.xml_file is deliberately EXCLUDED: it is
 * an output of createMcPATInput(), not an input, except in the
 * user_provided_xml_ case, which is hashed as the path string instead. */
uint64_t McPATWrapper::inputFingerprint() const {
    FnvHash f;

    // --- SystemConfig: core and datapath ---
    f(config_.num_cores);         f(config_.core_clock_mhz);
    f(config_.pipeline_depth);    f(config_.pe_lanes);
    f(config_.pe_element_bits);   f(config_.pe_has_fp);
    f(config_.pe_imem_bytes);     f(config_.issue_width);
    f(config_.pe_spm_bytes);      f(config_.pe_spm_dma);       // 1.12.18
    f(config_.num_alus);          f(config_.num_muls);
    f(config_.num_fpus);          f(config_.fp_emul_cycles);
    f(config_.device_scope);
    // --- caches ---
    f(config_.l1i_size_bytes);    f(config_.l1d_size_bytes);
    f(config_.l2_size_bytes);     f(config_.l3_size_bytes);   f(config_.l3_replicated_slices);
    // --- memory controllers ---
    f(config_.num_memory_controllers);  f(config_.mc_clock_mhz);
    // --- NoC (used when noc_levels_ is empty) ---
    f(config_.has_noc);           f(config_.noc_topology);
    f(config_.noc_num_routers);   f(config_.noc_num_rows);
    f(config_.noc_num_cols);      f(config_.noc_flit_size_bits);
    f(config_.noc_input_ports);   f(config_.noc_output_ports);
    f(config_.noc_vcs_per_vnet);  f(config_.noc_vc_buffer_size);
    f(config_.noc_clock_mhz);
    // --- technology and family ---
    f(config_.tech_node_nm);      f(config_.temperature_k);
    f(config_.process_family);    f(config_.subarray_pitch_factor);
    f(config_.dram_periph_table_nm);
    f(static_cast<int>(config_.mc_phy_tier));
    f(config_.device_type);       f(config_.longer_channel_device);
    f(config_.periphery_leakage_device);   // 1.11.94: part of the priced identity
    f(config_.clock_network ? 1 : 0);        // 1.12.18: power.models.clock_network
    f(config_.arch_int_regs);     f(config_.arch_fp_regs);
    f(config_.number_hardware_threads);
    f(config_.interconnect_projection_type);
    /* Only an externally supplied XML is an INPUT; a generated one is an
     * output of this same configuration and hashing it would be circular. */
    f(user_provided_xml_);
    if (user_provided_xml_) f(config_.xml_file);

    // --- setter state: activity ---
    f(total_cycles_);   f(total_instructions_);
    /* 1.11.93: per-core counts (the duty), measured BTB/RAS activity, the
     * L2 instance count and the predictor switch all reach the XML. */
    f(static_cast<uint64_t>(per_core_instrs_.size()));
    for (uint64_t v : per_core_instrs_) f(v);
    f(meas_indir_);     f(meas_ras_);
    f(meas_direct_);    f(meas_direct_present_ ? 1 : 0);   // (1.12.32)
    f(config_.l2_instances);  f(config_.has_branch_predictor); f(config_.bp_ltage ? 1 : 0);
    f(meas_uops_);      f(meas_branches_); f(meas_mispred_);
    f(meas_bp_hist_writes_); f(meas_bp_pht_writes_); f(meas_bp_writes_present_);   // 1.11.97
    f(config_.commit_width);                                                       // 1.11.97
    f(meas_int_);       f(meas_mul_);      f(meas_fp_);
    f(meas_ld_);        f(meas_st_);       f(meas_mix_br_);
    f(meas_vm_reg_);    f(meas_vm_ld_);    f(meas_vm_st_);                       // 1.12.18 (bug 1b)
    f(config_.vector_moves_split ? 1 : 0);
    for (uint64_t v : meas_fpc_) f(v);                                              // 1.12.18
    for (uint64_t v : meas_iops_) f(v);                                             // PIMID 1.12.18
    f(config_.int_alu_published ? 1 : 0); f(config_.clock_global_local ? 1 : 0); f(config_.clock_leaf_sinks);   /* (1.12.30, F2) */
    f(config_.l1d_access_width ? 1 : 0);  f(config_.tlb_btb_measured ? 1 : 0);
    f(config_.fu_area_published ? 1 : 0);                                          // 1.12.19
    f(config_.tlb_published_geometry ? 1 : 0);                                     // 1.12.18
    f(config_.layout_energy_overhead ? 1 : 0);                                     // 1.12.18
    f(config_.rob_entries); f(config_.window_entries); f(config_.load_buffer_entries); f(config_.store_buffer_entries);
    f(config_.itlb_entries); f(config_.dtlb_entries); f(config_.tlb_assoc); f(config_.stlb_entries);
    f(config_.fu_base_energy ? 1 : 0); f(config_.fpu_published ? 1 : 0); f(config_.frontend_from_timing ? 1 : 0);
    f(config_.sharer_bits_from_children ? 1 : 0);   // 1.12.18
    for (const auto& ea : extra_arrays_) {   // addExtraArray()
        f(static_cast<uint64_t>(ea.first)); f(ea.second.reads); f(ea.second.writes);
        f(static_cast<uint64_t>(std::llround(ea.second.read_nJ * 1e9))); f(static_cast<uint64_t>(std::llround(ea.second.write_nJ * 1e9)));
        f(static_cast<uint64_t>(std::llround((ea.second.leak_sub_W + ea.second.leak_gate_W) * 1e12)));
        f(static_cast<uint64_t>(std::llround(ea.second.area_mm2 * 1e9)));
    }
    f(l2_missb_off_ ? 1 : 0);
    /* PIMID 1.12.18 (idle halt, per-die process, per-die trunk) */
    f(config_.idle_halt ? 1 : 0); f(config_.clock_die_trunk ? 1 : 0);
    f(config_.logic_die_node_nm); f(config_.logic_die_device_type);
    f(config_.dram_die_count); f(config_.dram_die_area_mm2); f(config_.logic_die_area_mm2);
    f(config_.dram_periph_device);
    f(static_cast<uint64_t>(per_core_run_cycles_.size()));
    for (uint64_t v : per_core_run_cycles_) f(v);
    f(l1i_reads_);      f(l1i_read_misses_);
    f(l1i_fetch_chunks_); f(l1i_fetch_present_ ? 1 : 0); f(l1i_fetch_bytes_);   // PIMID (1.12.71)
    f(l1d_reads_);      f(l1d_writes_);    f(l1d_read_misses_); f(l1d_write_misses_);
    f(spm_reads_);      f(spm_writes_);    f(dma_lines_);                          // 1.12.18
    f(dma_cmd_reads_);  f(dma_cmd_writes_);
    f(l2_reads_);       f(l2_writes_);     f(l2_read_misses_);  f(l2_write_misses_);
    f(l3_reads_);       f(l3_writes_);     f(l3_read_misses_);  f(l3_write_misses_);
    f(coh_l1_events_);  f(coh_l2_events_);  f(coh_dir_enabled_);                   // 1.12.18
    f(mc_reads_);       f(mc_writes_);   f(mc_command_ops_);

    // --- setter state: memory-controller technology ---
    f(mc_tech_.peak_transfer_rate);  f(mc_tech_.databus_width);
    f(config_.mc_background_fraction);   // 1.11.98
    f(mc_tech_.number_ranks);        f(mc_tech_.number_mcs);
    f(mc_tech_.memory_channels_per_mc);
    f(mc_tech_.phy_static_external ? 1 : 0);   // (1.12.209)
    f(mc_tech_.req_window_size_per_channel);
    f(mc_tech_.io_buffer_size_per_channel);
    if (mc_tech_.write_buffer_size_per_channel > 0) f(mc_tech_.write_buffer_size_per_channel);   // (1.12.266)
    if (mc_tech_.write_queue_entries > 0) f(mc_tech_.write_queue_entries);   // (1.12.266)
    f(mc_tech_.block_size_bytes);    f(mc_tech_.addressbus_width);
    f(mc_tech_.req_window_queues_per_channel); f(mc_tech_.req_cam_tag_bits);
    f(mc_tech_.banks_served); f(mc_tech_.unified_queues ? 1 : 0);

    // --- setter state: NoC levels (the live path) ---
    f(static_cast<uint64_t>(noc_levels_.size()));
    for (const auto& lvl : noc_levels_) {
        f(lvl.name);            f(lvl.type);
        f(lvl.horizontal_nodes); f(lvl.vertical_nodes);
        f(lvl.input_ports);     f(lvl.output_ports);
        f(lvl.flit_bits);       f(lvl.clock_mhz);
        f(lvl.chip_coverage);   f(lvl.on_dram_die);
        f(lvl.vc_buffer_entries);   // 1.11.93
        f(lvl.routers_present); f(lvl.has_global_link);   // 1.12.18
        f(lvl.link_kind);       f(lvl.link_span_area_mm2);
        f(lvl.link_parent_regions); f(lvl.tech_node_nm);
        f(lvl.link_span_processor);   // 1.12.19
        if (lvl.bus_arbiter_ports) f(lvl.bus_arbiter_ports);   // (1.12.259)
        f(lvl.router_stages);
        f(lvl.clock_root_shared);
        f(lvl.link_io_pj_per_bit);
        f(lvl.tsv_vdd);
        f(lvl.link_activity);
        f(static_cast<uint64_t>(lvl.link_traversals));
        f(static_cast<uint64_t>(lvl.tsv_die_crossings));
        f(lvl.total_accesses);  f(lvl.duty_cycle);
    }

    // --- setter state: legacy NoC activity (the fallback path) ---
    f(noc_activity_.total_packets);   f(noc_activity_.total_flits);
    f(noc_activity_.total_hops);      f(noc_activity_.buffer_reads);
    f(noc_activity_.buffer_writes);   f(noc_activity_.crossbar_traversals);
    f(noc_activity_.arbiter_events);  f(noc_activity_.link_traversals);
    f(noc_activity_.total_cycles);    f(noc_activity_.clock_mhz);

    // --- setter state: link/PCIe ---
    f(pcie_stats_.number_units);      f(pcie_stats_.num_channels);
    f(pcie_stats_.duty_cycle);        f(pcie_stats_.total_load_perc);
    f(pcie_stats_.transferred_bytes); f(pcie_stats_.link_pj_per_bit);
    f(pcie_stats_.link_clock_mhz);    f(pcie_stats_.link_type_name);
    f(pcie_stats_.link_class);        f(pcie_stats_.ucie_package);      // 1.12.18
    f(pcie_stats_.lane_rate_gts);     f(pcie_stats_.phy_pj_per_bit);
    f(pcie_stats_.link_energy_end);
    f(pcie_stats_.link_node_nm);      // 1.12.18: two-node UCIe rows
    f(pcie_stats_.link_l0_idle_s); f(pcie_stats_.link_l1_exits); f(pcie_stats_.link_l1_exit_s);

    // --- setter state: power gating and profile ---
    f(pg_spec_.pg_core);  f(pg_spec_.pg_noc);  f(pg_spec_.pg_mc);
    f(pg_spec_.r_core);   f(pg_spec_.r_noc);   f(pg_spec_.r_mc);
    f(pg_spec_.r_shared_cache); f(pg_spec_.have_shared_cache);
    f(static_cast<int>(device_profile_));

    /* (1.14.21) power.component_table: part of the question the McPAT child answers; hashed only when a table is
     * bound, so a run without one hashes as before. */
    if (ct_) {
        f(ct_->fingerprint());
        f(ct_host_);
        f(ct_node_);
        for (const auto& a : ct_assign_) { f(a.entry); f(a.inst); }
    }

    return f.h;
}

void McPATWrapper::computePower() {
    if (!initialized_) {
        throw std::runtime_error("[McPATWrapper] Not initialized");
    }

    /* 1.11.56: the parent-side createMcPATInput() call is GONE,
     * and with it a comment that described the opposite of what happened. It
     * claimed the parent generated the XML "so the child reads the same file
     * path we configured". It could not: the child calls runMcPAT(), which
     * calls createMcPATInput() again, and that function allocates a NEW path
     * from a function-local `static int xml_call_idx`. The child therefore
     * never read the parent's file -- the parent wrote one orphan
     * /tmp/mcpat_input_N.xml per computePower() call that nothing read and
     * nothing removed, and (because the counter is copied at fork) the
     * parent's next call reused the path the previous child had written.
     * The child still generates the XML it actually parses; nothing else in
     * the parent reads config_.xml_file or valid_ after this point. */

    /* 1.11.57 (latent C015): clamp the tech node HERE, in the parent, BEFORE
     * fork(). runMcPAT() still clamps, but by then it is running in the child
     * and the mutation dies with it -- see clampTechNodeForCacti(). Applying
     * it first means the node this wrapper reports and the node McPAT prices
     * are the same field. Must precede inputFingerprint() so the parent and
     * the child hash the same node. */
    clampTechNodeForCacti();

    /* (1.14.21) power.component_table: which table entry takes which component of this run, decided here in the
     * parent (a refused combination stops the run before the McPAT child starts). Nothing without a table. */
    resolveComponentTable();

    /* 1.11.60: THE ONE PASS THAT MAY SPEAK.
     *
     * Every latched diagnostic in generateXMLConfig() describes the state the
     * wrapper was handed -- whether a mix was measured, whether NoC levels
     * were supplied, whether the link controller was given a clock. Until now
     * the only pass that could print ran from initialize(), i.e. BEFORE any of
     * those setters, so it described an empty wrapper and latched itself shut;
     * the pass over the real state ran in the forked child with stdout on
     * /dev/null. The result was a log that reported the negative of the run:
     * "no measured load/store mix in this run" on a run with 132014 measured
     * loads, and "(0 reads + 0 writes = 0)" for a substitution that never
     * happened because setNoCLevels() had taken the per-level branch.
     *
     * So the evaluation happens HERE: in the parent, after every setter, after
     * the tech-node clamp, before fork(). The XML string is discarded -- the
     * child regenerates the file it parses, exactly as 1.11.56's C014 arranged
     * -- so this re-adds no orphan file and no second authority over the
     * inputs; it re-adds only the DISCLOSURE that C014 removed along with the
     * dead work. It is a string build over the current configuration, and it
     * happens once per computePower().
     *
     * The alternative -- emitting from the child on stderr, which survives the
     * /dev/null redirect -- was rejected: the child's evaluation happens after
     * the clamp mutation and inside a process whose failure mode is _Exit(),
     * so a message from there cannot be relied on to appear at all when McPAT
     * aborts, and the diagnostics are about the INPUTS, which the parent owns
     * and can state before it risks the fork. */
    {
        diagnostics_live_ = true;
        (void)generateXMLConfig();
        diagnostics_live_ = false;
    }

    /* 1.11.57 (latent C012): the blob key carries the INPUTS now -- a
     * fingerprint over every configuration field and every setter's state --
     * plus a per-call sequence number, so two concurrent computePower() calls
     * in one process cannot name the same file. The pid stays because /tmp is
     * node-local and shared between processes. See inputFingerprint() for the
     * full input list and for what the pid-only key could not distinguish. */
    const uint64_t fingerprint = inputFingerprint();
    static int blob_seq = 0;
    const int this_seq = blob_seq++;
    char blob_path[96];
    std::snprintf(blob_path, sizeof(blob_path),
                  "/tmp/pimid_mcpat_blob_%d_%d_%016llx.bin",
                  (int)getpid(), this_seq,
                  (unsigned long long)fingerprint);

    /* 1.11.56: choose the XML path HERE, in the parent, so
     * lastInputXmlPath() can tell a caller where the priced inputs went.
     * 1.11.57 (latent C012): the same fingerprint goes into the XML name, so
     * an archived input file states which configuration it describes instead
     * of only which call index produced it. */
    {
        static int parent_xml_idx = 0;
        char fp_hex[24];
        std::snprintf(fp_hex, sizeof(fp_hex), "%016llx",
                      (unsigned long long)fingerprint);
        pending_xml_path_ = "/tmp/mcpat_input_p" + std::to_string((int)getpid()) +
                            "_" + std::to_string(parent_xml_idx++) +
                            "_" + fp_hex + ".xml";
    }

    pid_t child = fork();
    if (child < 0) {
        throw std::runtime_error("[McPATWrapper] fork() failed for McPAT isolation");
    }

    if (child == 0) {
        // Child: do the in-process McPAT work, serialize, exit. Any CACTI
        // global pollution dies with this process.
        //
        // Silence McPAT/CACTI chatter at the fd level (not std::cout.rdbuf).
        // CACTI calls exit(0) on error_checking() failure; std::cout cleanup
        // during atexit then reads from an rdbuf whose stack lifetime ended
        // inside runMcPAT() -- that produces a spurious SIGSEGV in the child
        // even when CACTI's own logic exited cleanly. fd-level redirect
        // survives atexit because it does not require any C++ object state.
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            close(devnull);
        }
        // Tell runMcPAT() to skip the std::cout.rdbuf swap (would crash in
        // atexit if CACTI calls exit() during the new Processor() ctor).
        setenv("PIMID_MCPAT_CHILD", "1", 1);
        try {
            pimid_reset_substitutions();   // 1.11.90: this child's ledger only
            const int wire_zeroed_before = pimid_cacti_wire_zeroed_count();   // 1.11.106: the parent's earlier solves are not this child's
            runMcPAT();
            extractResults();

            FILE* f = std::fopen(blob_path, "wb");
            if (!f) std::_Exit(20);

            ResultBlob blob{};
            /* 1.11.57 (latent C012): stamp what this blob answers. The child
             * recomputes the fingerprint from its OWN state rather than
             * copying the parent's variable, so a child that mutated the
             * configuration on its way through runMcPAT() produces a stamp
             * that no longer matches and the parent refuses the file. */
            blob.magic       = kResultBlobMagic;
            blob.fingerprint = inputFingerprint();
            for (int i = 0; i < ResultBlob::kNumComponents; i++) {
                auto it = component_power_.find(kComponentOrder[i]);
                if (it != component_power_.end()) blob.component_power[i] = it->second;
                auto ic = clock_power_.find(kComponentOrder[i]);   // 1.12.18
                if (ic != clock_power_.end()) blob.clock_power[i] = ic->second;
                auto iu = clock_ungated_w_.find(kComponentOrder[i]);
                blob.clock_ungated_w[i] = (iu != clock_ungated_w_.end()) ? iu->second : 0.0;
            }
            blob.system_power    = system_power_;
            blob.peak_power      = peak_power_;
            blob.core_area_mm2   = mcpat_core_area_mm2_;
            blob.l2_area_mm2     = mcpat_l2_area_mm2_;
            blob.l3_area_mm2     = mcpat_l3_area_mm2_;
            blob.noc_area_mm2    = mcpat_noc_area_mm2_;
            blob.mc_area_mm2     = mcpat_mc_area_mm2_;
            blob.pcie_area_mm2   = mcpat_pcie_area_mm2_;
            blob.total_area_mm2  = mcpat_total_area_mm2_;
            blob.num_noc_levels  = static_cast<int>(noc_level_power_.size());
            static_assert(PIMID_SUBST_KINDS == 5, "ResultBlob::subst_counts size");
            for (int k = 0; k < PIMID_SUBST_KINDS; k++)
                blob.subst_counts[k] = pimid_substitution_count(k);
            blob.subst_counts[PIMID_SUBST_WIRE] = pimid_cacti_wire_zeroed_count() - wire_zeroed_before;   // 1.11.106: this child's solves
            blob.link_readback = link_readback_;   // 1.12.18
            blob.num_trunks = 0;   // PIMID 1.12.18 (per-die trunk)
            for (const auto& t : trunk_dies_)
                if (blob.num_trunks < ResultBlob::kMaxTrunks) blob.trunks[blob.num_trunks++] = t;
            blob.trunk_power = trunk_power_;
            blob.num_ct = static_cast<int>(std::min<size_t>(ct_records_.size(), McPATWrapper::kMaxCtRecords));   // (1.14.21)
            for (int k = 0; k < blob.num_ct; k++) blob.ct[k] = ct_records_[(size_t)k];
            blob.core_ifu_w = blob.core_lsu_w = blob.core_mmu_w = 0.0;
            blob.core_exu_w = blob.core_pipe_w = blob.core_undiff_w = 0.0;
            blob.core_btb_area_mm2 = blob.core_bpt_area_mm2 = blob.core_bp_w = 0.0;
            if (!mcpat_processor_->cores.empty()) {
                const Core& c0 = *mcpat_processor_->cores[0];
                /* 1.11.18: UNITS. A per-core sub-block's
                 * rt_power.readOp.dynamic is ENERGY (Joules over the run) --
                 * McPAT converts it to Watts only when aggregating into the
                 * Processor level (processor.cc:114 multiplies the core's
                 * rt_power by 1/executionTime). The leakage term is already
                 * Watts. Adding them raw added Joules to Watts, so every
                 * printed block weight was wrong by the run length (and the
                 * blocks-sum-vs-total check compared incomparable units).
                 * Divide the dynamic term, as the tool does. */
                const double execT = (c0.executionTime > 0.0) ? c0.executionTime : 1.0;
                auto w = [execT](const Component* p) -> double {
                    return p ? (p->rt_power.readOp.dynamic / execT
                                + p->rt_power.readOp.leakage) : 0.0;
                };
                /* 1.11.4: block weights carry the family core-power ratio so
                 * the printed split is consistent with the scaled core total
                 * (audit: they were captured unscaled). */
                /* 1.11.15 (audit): fam_core_power_ratio_ lost its assignment
                 * in the 1.11.12 migration, so the blocks printed logic-priced
                 * values under a family-priced total. Scale each block's
                 * dynamic and leakage by the family factors DIRECTLY -- the
                 * per-core sub-objects are not transformed by processor.cc's
                 * applyFam (it works on the Processor-level aggregates).
                 * 1.11.56: fam_core_power_ratio_ itself is now
                 * DELETED from the header. It had been dead since 1.11.12 and
                 * its declaration still claimed these weights were multiplied
                 * by it. They are scaled here, by fdW/flW, and nowhere else. */
                double fdW = 1.0, flW = 1.0;
                if (config_.process_family == 1) {
                    double faW = 1.0;   // 1.11.16: same authority as the XML emission
                    double fgW = 1.0;   // 1.11.54 (E004)
                    periphFamilyFactorsCfg(config_.dram_periph_table_nm,
                                           config_.tech_node_nm,
                                           config_.device_type,
                                           config_.temperature_k,
                                           faW, fdW, flW, fgW,
                                           config_.periphery_leakage_device,   // 1.11.94
                                           config_.dram_periph_device);        // PIMID 1.12.18 (per-die process)
                    (void)faW; (void)fgW;
                }
                auto wf = [&](const Component* p, const char* label) -> double {
                    if (!p) return 0.0;
                    double dyn = p->rt_power.readOp.dynamic / execT;  // 1.11.18: J -> W
                    double leak = p->rt_power.readOp.leakage;
                    /* 1.11.90: REFUSE, do not zero. A non-finite block made
                     * the printed split silently lose that block. */
                    if (!std::isfinite(dyn) || !std::isfinite(leak)) {
                        throw std::runtime_error(
                            "FATAL: McPAT produced a non-finite value for the "
                            "core sub-block '" + std::string(label) + "' (runtime dynamic "
                            + std::to_string(dyn) + " W, leakage "
                            + std::to_string(leak) + " W). This build used to "
                            "print it as 0 in the core breakdown; power was "
                            "asked for and not produced, so the run stops.");
                    }
                    return dyn * fdW + leak * flW;
                };
                blob.core_ifu_w    = wf(c0.ifu, "ifu");
                blob.core_lsu_w    = wf(c0.lsu, "lsu");
                blob.core_mmu_w    = wf(c0.mmu, "mmu");
                blob.core_exu_w    = wf(c0.exu, "exu");
                blob.core_pipe_w   = wf(c0.corepipe, "corepipe");
                blob.core_undiff_w = wf(c0.undiffCore, "undiffCore");
                /* 1.11.93 (F6): the predictor, when McPAT built one
                 * (prediction_width > 0). Area in um^2 -> mm^2. */
                if (c0.ifu && c0.ifu->BTB) {
                    blob.core_btb_area_mm2 = c0.ifu->BTB->area.get_area() * 1e-6;
                    blob.core_bp_w += wf(c0.ifu->BTB, "BTB");
                }
                if (c0.ifu && c0.ifu->BPT) {
                    blob.core_bpt_area_mm2 = c0.ifu->BPT->area.get_area() * 1e-6;
                    blob.core_bp_w += wf(c0.ifu->BPT, "branch predictor");
                }
            }

            std::fwrite(&blob, sizeof(blob), 1, f);
            if (blob.num_noc_levels > 0) {
                std::fwrite(noc_level_power_.data(),
                            sizeof(PowerMetrics), blob.num_noc_levels, f);
            }
            std::fflush(f);
            std::fclose(f);
            std::_Exit(0);
        } catch (const std::exception& e) {
            // Write a one-line diagnostic to the original stderr so the
            // parent's output reflects WHY the child failed (otherwise we
            // see just "exit code 21" and lose the McPAT/CACTI message).
            const char* prefix = "[McPATWrapper child] exception: ";
            (void)!write(STDERR_FILENO, prefix, std::strlen(prefix));
            const char* msg = e.what();
            (void)!write(STDERR_FILENO, msg, std::strlen(msg));
            (void)!write(STDERR_FILENO, "\n", 1);
            std::_Exit(21);
        } catch (...) {
            std::_Exit(21);
        }
    }

    // Parent: wait and reap.
    int status = 0;
    pid_t w;
    do { w = waitpid(child, &status, 0); } while (w < 0 && errno == EINTR);
    if (w < 0) {
        std::remove(blob_path);
        throw std::runtime_error("[McPATWrapper] waitpid failed for McPAT child");
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::remove(blob_path);
        std::string detail;
        if (WIFSIGNALED(status)) {
            detail = "killed by signal " + std::to_string(WTERMSIG(status));
        } else if (WIFEXITED(status)) {
            detail = "exit code " + std::to_string(WEXITSTATUS(status));
        } else {
            detail = "unknown status";
        }
        throw std::runtime_error(
            "[McPATWrapper] McPAT child failed (" + detail + ")");
    }

    // Read the serialized result blob back into our cache fields.
    FILE* f = std::fopen(blob_path, "rb");
    if (!f) {
        throw std::runtime_error("[McPATWrapper] Could not open result blob");
    }
    ResultBlob blob{};
    if (std::fread(&blob, sizeof(blob), 1, f) != 1) {
        std::fclose(f);
        std::remove(blob_path);
        throw std::runtime_error("[McPATWrapper] Short read on result blob");
    }
    /* 1.11.57 (latent C012): CHECK THAT THIS BLOB ANSWERS OUR QUESTION before
     * a single number out of it reaches the result cache. The filename is now
     * unique per call and per input, but a unique name only prevents a
     * collision -- it cannot prove that the bytes at that name were produced
     * from the configuration this wrapper is holding. The stamp can, so it is
     * verified rather than trusted. Throwing is correct here: there is no
     * degraded answer to fall back to, and silently accepting a mismatched
     * blob is precisely the failure this fix exists to make impossible. */
    if (blob.magic != kResultBlobMagic) {
        std::fclose(f);
        std::remove(blob_path);
        throw std::runtime_error(
            "[McPATWrapper] Result blob has the wrong format stamp -- it was "
            "not written by this build. Refusing to read power numbers out of "
            "it.");
    }
    if (blob.fingerprint != fingerprint) {
        std::fclose(f);
        std::remove(blob_path);
        char detail[192];
        std::snprintf(detail, sizeof(detail),
                      "[McPATWrapper] Result blob answers a DIFFERENT "
                      "configuration (blob %016llx, expected %016llx). "
                      "Refusing to report it.",
                      (unsigned long long)blob.fingerprint,
                      (unsigned long long)fingerprint);
        throw std::runtime_error(detail);
    }
    /* 1.11.90: THE SUBSTITUTION LEDGER, checked in the parent. Every place
     * the McPAT fork replaced a number it could not produce (an ArrayST
     * power field clamped to 0 or an array CACTI found no organisation for,
     * a router field sanitised, a link left at zero power, a non-finite
     * reduction factor) printed a "[mcpat] WARNING" line naming it in the
     * child and counted it. Any count refuses the run: power was asked for
     * and part of it was not produced. PIMID_ALLOW_ARRAY_CLAMP=1 is the
     * stated escape for a user who wants the report anyway; the counts are
     * then printed so the log carries them. */
    {
        const int na = blob.subst_counts[PIMID_SUBST_ARRAY];
        const int nn = blob.subst_counts[PIMID_SUBST_NOC];
        const int nl = blob.subst_counts[PIMID_SUBST_LINK];
        const int nr = blob.subst_counts[PIMID_SUBST_REDUCTION];
        const int nw = blob.subst_counts[PIMID_SUBST_WIRE];   // 1.11.106 (census A6)
        if (na + nn + nl + nr + nw > 0) {
            char counts[320];
            std::snprintf(counts, sizeof(counts),
                          "%d array clamp(s) or unsolved array(s), %d router "
                          "field(s) sanitised, %d link(s) left at zero power, "
                          "%d non-finite reduction factor(s), %d wire(s) of non-zero length zeroed",
                          na, nn, nl, nr, nw);
            const char* allow = std::getenv("PIMID_ALLOW_ARRAY_CLAMP");
            if (allow && std::string(allow) == "1") {
                std::cerr << "[McPATWrapper] WARNING: PIMID_ALLOW_ARRAY_CLAMP=1:"
                             " reporting power although McPAT substituted "
                          << counts << " (each named on a [mcpat] WARNING line"
                             " above). Those structures are priced at zero or"
                             " at a stand-in, not by the model." << std::endl;
            } else {
                std::fclose(f);
                std::remove(blob_path);
                throw std::runtime_error(
                    std::string("McPAT substituted numbers it could not "
                    "produce: ") + counts + " (each named on a [mcpat] "
                    "WARNING line above). Options: change the geometry or "
                    "the node named there, or set PIMID_ALLOW_ARRAY_CLAMP=1 "
                    "to report anyway with the counts printed.");
            }
        }
    }
    /* 1.11.92: PIMID_KEEP_MCPAT_XML makes the priced input
     * greppable by a gate. The XML is already left in /tmp and archived to
     * the run's output directory by main.cpp, but both are node-local on a
     * compute node. =1 names the priced file on stderr; any other value is
     * taken as a directory and the file is also copied there. */
    if (const char* keep = std::getenv("PIMID_KEEP_MCPAT_XML")) {
        if (keep[0] && !pending_xml_path_.empty()) {
            std::cerr << "[power] McPAT XML kept (PIMID_KEEP_MCPAT_XML): "
                      << pending_xml_path_ << std::endl;
            if (std::string(keep) != "1") {
                std::string base = pending_xml_path_;
                size_t sl = base.rfind('/');
                if (sl != std::string::npos) base = base.substr(sl + 1);
                std::string dst = std::string(keep) + "/" + base;
                std::ifstream in(pending_xml_path_, std::ios::binary);
                std::ofstream out(dst, std::ios::binary);
                if (in.good() && out.good()) {
                    out << in.rdbuf();
                    std::cerr << "[power] McPAT XML copied to " << dst << std::endl;
                } else {
                    std::cerr << "[power] WARNING: could not copy the McPAT XML to "
                              << dst << std::endl;
                }
            }
        }
    }
    component_power_.clear();
    for (int i = 0; i < ResultBlob::kNumComponents; i++) {
        component_power_[kComponentOrder[i]] = blob.component_power[i];
        clock_power_[kComponentOrder[i]] = blob.clock_power[i];   // 1.12.18
        clock_ungated_w_[kComponentOrder[i]] = blob.clock_ungated_w[i];
    }
    system_power_         = blob.system_power;
    peak_power_           = blob.peak_power;
    mcpat_core_area_mm2_  = blob.core_area_mm2;
    mcpat_l2_area_mm2_    = blob.l2_area_mm2;
    mcpat_l3_area_mm2_    = blob.l3_area_mm2;
    mcpat_noc_area_mm2_   = blob.noc_area_mm2;
    mcpat_mc_area_mm2_    = blob.mc_area_mm2;
    mcpat_pcie_area_mm2_  = blob.pcie_area_mm2;
    link_readback_        = blob.link_readback;   // 1.12.18
    trunk_dies_.assign(blob.trunks, blob.trunks + std::max(0, std::min(blob.num_trunks, (int)ResultBlob::kMaxTrunks)));   // PIMID 1.12.18
    trunk_power_          = blob.trunk_power;
    /* (1.14.21) what the component table replaced, and which NoC instance rows carry a mark */
    ct_records_.assign(blob.ct, blob.ct + std::max(0, std::min(blob.num_ct, McPATWrapper::kMaxCtRecords)));
    ct_level_marks_.assign(noc_levels_.size(), std::string());
    for (const auto& r : ct_records_)
        if (ct_ && r.inst >= 0 && r.inst < (int)ct_level_marks_.size() && r.entry >= 0 && r.entry < (int)ct_->entries.size()) {
            std::string& m = ct_level_marks_[(size_t)r.inst];
            if (!m.empty()) m += ", ";
            m += ct_->entries[(size_t)r.entry].name;
        }
    core_ifu_w_    = blob.core_ifu_w;      // 1.9.36
    core_lsu_w_    = blob.core_lsu_w;
    core_mmu_w_    = blob.core_mmu_w;
    core_exu_w_    = blob.core_exu_w;
    core_pipe_w_   = blob.core_pipe_w;
    core_undiff_w_ = blob.core_undiff_w;
    core_btb_area_mm2_ = blob.core_btb_area_mm2;   // 1.11.93 (F6)
    core_bpt_area_mm2_ = blob.core_bpt_area_mm2;
    core_bp_w_         = blob.core_bp_w;
    /* 1.9.36: report the split for a device profile. An ALU datapath has a
     * register file, an arithmetic unit and a result bus -- roughly the
     * execution unit alone. Everything else listed here is charged to it today
     * because the generator emits identical input for an ALU and an in-order
     * core. The percentage is what an ALU model has to remove, and is the
     * yardstick that model will be validated against. */
    if (device_profile_ != DeviceProfile::OOO) {
        double tot = core_ifu_w_ + core_lsu_w_ + core_mmu_w_
                   + core_exu_w_ + core_pipe_w_ + core_undiff_w_;
        double absent = core_ifu_w_ + core_lsu_w_ + core_mmu_w_;
        if (tot > 0.0) {
            /* 1.11.93 (F2/F12): the blocks are McPAT's core TEMPLATE (cores[0])
             * and, since 1.11.93, it is fed the ALL-CORE activity (McPAT's
             * homogeneous convention), so its runtime dynamic is the whole
             * device's while its leakage is one core's. The label used to say
             * "per core", which was true of the old (divided) activity only.
             * pipe and undiff read 0 BY CONSTRUCTION and the label now says
             * why: corepipe is apportioned into ifu/lsu/mmu/exu (core.cc
             * :3959-4043), and UndiffCore sets only `power` -- never rt_power
             * -- and is added to the core total from `power` (core.cc:4047),
             * so a runtime split cannot see it. */
            pimid::debugStream(std::cout) << "  [CoreBreakdown] core template, "
                      << (device_profile_ == DeviceProfile::DEVICE_ALU
                              ? "DEVICE_ALU" : "DEVICE_INORDER")
                      << " (dynamic: all " << config_.num_cores
                      << " cores' activity; leakage: one core)"
                      << ": ifu=" << core_ifu_w_ << "W lsu=" << core_lsu_w_
                      << "W mmu=" << core_mmu_w_ << "W exu=" << core_exu_w_
                      << "W pipe=" << core_pipe_w_
                      << "W (apportioned into ifu/lsu/mmu/exu) undiff="
                      << core_undiff_w_
                      << "W (McPAT sets undiffCore's peak power, not its runtime"
                         " power; it is in the core total, not in this split)"
                      << std::endl;
            /* Report the pieces, NOT a single removable percentage.
             *
             * Two McPAT conventions make a naive share misleading, and both were
             * verified in core.cc rather than assumed:
             *   - corepipe is APPORTIONED into ifu/lsu/exu/mmu/rnu (:3959-4023),
             *     so it reads zero afterwards and its cost is already inside
             *     those four. An ALU processing element still HAS a pipeline, so
             *     that share is not removable.
             *   - undiffCore is added straight to the CORE total (:4028) and to
             *     no sub-block, so the blocks do not sum to the core.
             * Consequently ifu+lsu+mmu is an upper bound on what could be
             * removed, and a loose one: instruction supply and address
             * generation are genuinely needed and sit inside it. */
            double core_tot = component_power_.count(ComponentType::CORE)
                ? component_power_[ComponentType::CORE].total_power : 0.0;
            /* 1.11.93 (F2): WHY THE TWO DIFFER, corrected again. The 1.11.52
             * (C013) note said "(1) POPULATION: the blocks are ONE core; the
             * core total is all num_cores of them" and concluded the blocks
             * sat ~16x below the total on a 16-PE device. That was FALSE for
             * the dynamic term, and the reference log showed it: on the HBM3
             * 16-PE cell the ONE-core block sum was 0.00959933 W and the
             * 16-core total 0.00960278 W. McPAT scales a homogeneous core's
             * area and LEAKAGE by the core count but NOT its runtime dynamic
             * (processor.cc:114, set_pppm(..., 1/executionTime, numCore,
             * numCore, numCore)): the dynamic is expected to arrive already
             * summed over the cores (core.cc charges the pipeline over
             * total_cycles x number_of_cores; McPAT's Niagara1.xml gives its
             * 8 cores 800,000 instructions in 100,000 cycles). The wrapper
             * divided every activity statistic by the core count, so the
             * activity term was num_cores times low and the two numbers
             * agreed. Since 1.11.93 the XML carries the all-core totals. What
             * separates the two numbers now:
             *   (1) LEAKAGE POPULATION: the blocks carry one core's leakage,
             *       the total all num_cores cores' (dynamic: the same
             *       all-core number on both sides).
             *   (2) LEAKAGE BASIS: the blocks read rt_power (runtime), the
             *       total reads power (peak); 1.11.33 measured those ~6x
             *       apart.
             *   (3) undiffCore: in the total, not in the blocks (above).
             * The blocks are a SHAPE, not an addend of the total. */
            pimid::debugStream(std::cout) << "  [CoreBreakdown] blocks sum=" << tot << "W (core template:"
                         " all-core dynamic, one core's runtime leakage)";
            if (core_tot > 0.0) pimid::debugStream(std::cout) << "  core total=" << core_tot << "W ("
                                          << config_.num_cores
                                          << " core(s): same dynamic, peak leakage of"
                                             " every core, plus the undifferentiated"
                                             " core) -- the blocks are a shape, not"
                                             " an addend";
            pimid::debugStream(std::cout) << std::endl;
            pimid::debugStream(std::cout) << "  [CoreBreakdown] ifu+lsu+mmu = " << absent << "W = "
                      << (100.0 * absent / tot) << "% of the block sum -- an UPPER BOUND on what an "
                         "ALU model removes, not the error: it includes apportioned pipeline power, "
                         "and instruction supply and address generation are still required."
                      << std::endl;
        }
    }
    /* 1.11.93 (F6): the branch predictor McPAT built for a core that runs
     * one (inside ifu above), stated so its pricing can be checked. */
    if (core_btb_area_mm2_ > 0.0 || core_bpt_area_mm2_ > 0.0) {
        pimid::debugStream(std::cout) << "  [CoreBreakdown] branch predictor (core template, inside ifu):"
                     " BTB area " << core_btb_area_mm2_ << " mm^2, direction"
                     " predictor + RAS area " << core_bpt_area_mm2_
                  << " mm^2, runtime " << core_bp_w_ << " W" << std::endl;
    }
    mcpat_total_area_mm2_ = blob.total_area_mm2;
    {   /* (1.14.21) arrays priced outside McPAT that belong to the core (addExtraArray: the PEs' TLBs and walk caches when they
         * translate): their area joins the core's and the total. Nothing is added when there are none. */
        const double xa = extraAreaMm2(ComponentType::CORE);
        if (xa > 0.0) { mcpat_core_area_mm2_ += xa; mcpat_total_area_mm2_ += xa; }
    }

    noc_level_power_.clear();
    if (blob.num_noc_levels > 0) {
        noc_level_power_.resize(blob.num_noc_levels);
        if (std::fread(noc_level_power_.data(),
                       sizeof(PowerMetrics), blob.num_noc_levels, f)
            != static_cast<size_t>(blob.num_noc_levels)) {
            std::fclose(f);
            std::remove(blob_path);
            throw std::runtime_error("[McPATWrapper] Short read on NoC level blob");
        }
    }
    std::fclose(f);
    std::remove(blob_path);

    power_computed_ = true;

    std::cout << "[McPATWrapper] Power analysis complete" << std::endl;
    std::cout << "  Total Power: " << system_power_.total_power << " W" << std::endl;
    printComponentTableLines();   // (1.14.21) nothing without a table
}

void McPATWrapper::extractResults() {
    if (!mcpat_processor_) {
        throw std::runtime_error("[McPATWrapper] McPAT processor object is null -- cannot extract results");
    }

    // Extract real results from McPAT Processor object
    bool long_channel = (config_.longer_channel_device != 0);

    /* 1.11.90: a NON-FINITE PROCESSOR-LEVEL AGGREGATE REFUSES. These reads
     * used to be `isfinite(v) ? v : 0.0`, so one NaN router or block silently
     * zeroed a whole component's dynamic or leakage, and the run reported
     * the remainder as the total. The rule since 1.11.88 is that power was
     * asked for and not produced: the run stops. extractResults runs in the
     * forked child; the throw reaches the child's catch (which prints this
     * text on stderr) and the parent's caller turns the failed child into the
     * 1.11.52 FATAL with rc 3.
     *
     * Only a component the user DESCRIBED is checked (componentIsDescribed):
     * an undescribed positional stub is excluded from every total, peak and
     * breakdown, so it is zeroed outright rather than read. */
    auto refuseNonFinite = [](const char* comp, const char* field, double v) {
        if (std::isfinite(v)) return;
        throw std::runtime_error(
            std::string("FATAL: McPAT produced a non-finite ") + field
            + " (" + std::to_string(v) + ") for the " + comp + " component."
            " This build used to replace it with 0 and report the rest as the"
            " total; power was asked for and not produced, so the run stops."
            " Any [mcpat] or [cacti] WARNING line above names the structure.");
    };
    // Helper lambda to extract power from a McPAT Component
    auto extractComponent = [long_channel, &refuseNonFinite](
            const Component& comp, const char* cname, bool described) -> PowerMetrics {
        PowerMetrics pm;
        if (!described) return pm;   // 1.11.90: excluded from every total
        double dyn = comp.rt_power.readOp.dynamic;
        if (pimid_fault("extract")) dyn = NAN;   // 1.11.90 gate injection
        refuseNonFinite(cname, "runtime dynamic power", dyn);
        pm.runtime_dynamic = dyn;
        double sub = long_channel
            ? comp.power.readOp.longer_channel_leakage
            : comp.power.readOp.leakage;
        double gate = comp.power.readOp.gate_leakage;
        refuseNonFinite(cname, long_channel ? "long-channel subthreshold leakage"
                                            : "subthreshold leakage", sub);
        refuseNonFinite(cname, "gate leakage", gate);
        pm.subthreshold_leakage = sub;
        pm.gate_leakage         = gate;
        double pgl = long_channel
            ? comp.power.readOp.power_gated_with_long_channel_leakage
            : comp.power.readOp.power_gated_leakage;                   // 1.11.8
        refuseNonFinite(cname, "power-gated leakage", pgl);
        pm.power_gated_leakage = pgl;
        pm.total_leakage = pm.subthreshold_leakage + pm.gate_leakage;
        pm.total_dynamic = pm.runtime_dynamic;
        pm.total_power = pm.total_dynamic + pm.total_leakage;
        return pm;
    };

    // Core (includes L1 caches in McPAT's model)
    component_power_[ComponentType::CORE] = extractComponent(
        mcpat_processor_->core, "core", componentIsDescribed(ComponentType::CORE));
    // L1 is embedded in core -- zero out separate L1 to avoid double-counting
    component_power_[ComponentType::L1_CACHE] = PowerMetrics();

    // L2
    component_power_[ComponentType::L2_CACHE] = extractComponent(
        mcpat_processor_->l2, "L2", componentIsDescribed(ComponentType::L2_CACHE));

    // L3
    component_power_[ComponentType::L3_CACHE] = extractComponent(
        mcpat_processor_->l3, "L3", componentIsDescribed(ComponentType::L3_CACHE));
    /* An L3 of S slices is S McPAT instances (number_of_L3s): McPAT sums their area, leakage, clock trees and the
     * die's trunk leaves itself; each instance carries one slice's share of the accesses. */

    /* Arrays priced outside McPAT (addExtraArray), into their component before its power gating and the node total.
     * The energies are per access and the run is McPAT's execution time (total cycles at the core clock); their
     * power-gated leakage takes the component's own gated share. */
    extra_peak_leak_w_ = 0.0;
    for (const auto& ea : extra_arrays_) {
        if (!componentIsDescribed(ea.first)) continue;
        PowerMetrics& pm = component_power_[ea.first];
        const ExtraArray& a = ea.second;
        const double t = (config_.core_clock_mhz > 0.0) ? static_cast<double>(total_cycles_) / (config_.core_clock_mhz * 1e6) : 0.0;
        const double dyn = (t > 0.0) ? (static_cast<double>(a.reads) * a.read_nJ + static_cast<double>(a.writes) * a.write_nJ) * 1e-9 / t : 0.0;
        refuseNonFinite(a.name.c_str(), "runtime dynamic power", dyn);
        const double gated_share = (pm.subthreshold_leakage > 0.0) ? pm.power_gated_leakage / pm.subthreshold_leakage : 0.0;
        pm.runtime_dynamic += dyn;
        pm.total_dynamic = pm.runtime_dynamic;
        pm.subthreshold_leakage += a.leak_sub_W;
        pm.gate_leakage += a.leak_gate_W;
        pm.power_gated_leakage += a.leak_sub_W * gated_share;
        pm.total_leakage = pm.subthreshold_leakage + pm.gate_leakage;
        pm.total_power = pm.total_dynamic + pm.total_leakage;
        extra_peak_leak_w_ += a.leak_sub_W + a.leak_gate_W;
    }

    // Memory Controller
    component_power_[ComponentType::MEMORY_CONTROLLER] = extractComponent(
        mcpat_processor_->mcs, "memory controller",
        componentIsDescribed(ComponentType::MEMORY_CONTROLLER));

    // NoC -- use Processor-level aggregate (already normalized energy->Watts)
    // The per-NoC nocs[i]->rt_power stores raw energy; Processor multiplies
    // by 1/executionTime during aggregation into noc.rt_power (Watts).
    noc_level_power_.clear();
    if (mcpat_processor_->numNOC > 0) {
        // Per-level breakdown: divide each nocs[i] energy by executionTime
        for (int i = 0; i < mcpat_processor_->numNOC; i++) {
            double execTime = mcpat_processor_->nocs[i]->nocdynp.executionTime;
            const std::string lvl = "NoC level " + std::to_string(i);
            if (pimid_fault("noclevel")) execTime = 0.0;   // 1.11.90 gate injection
            /* 1.11.90: a non-positive execution time used to become 1.0 s,
             * which prints this level's Joules as Watts. Refused, as is a
             * non-finite energy or leakage (the leakage was unguarded). */
            if (!(execTime > 0.0)) {
                throw std::runtime_error(
                    "FATAL: " + lvl + " has execution time "
                    + std::to_string(execTime) + " s, so its energy cannot be"
                    " turned into power. This build used to divide by 1.0 s"
                    " and print Joules as Watts. The run's cycle count or"
                    " clock did not reach this NoC level.");
            }
            PowerMetrics level_pm;
            double rawDyn = mcpat_processor_->nocs[i]->rt_power.readOp.dynamic;
            refuseNonFinite(lvl.c_str(), "runtime dynamic energy", rawDyn);
            level_pm.runtime_dynamic = rawDyn / execTime;
            level_pm.subthreshold_leakage = long_channel
                ? mcpat_processor_->nocs[i]->power.readOp.longer_channel_leakage
                : mcpat_processor_->nocs[i]->power.readOp.leakage;
            level_pm.gate_leakage = mcpat_processor_->nocs[i]->power.readOp.gate_leakage;
            refuseNonFinite(lvl.c_str(), "subthreshold leakage", level_pm.subthreshold_leakage);
            refuseNonFinite(lvl.c_str(), "gate leakage", level_pm.gate_leakage);
            level_pm.total_leakage = level_pm.subthreshold_leakage + level_pm.gate_leakage;
            level_pm.total_dynamic = level_pm.runtime_dynamic;
            level_pm.total_power = level_pm.total_dynamic + level_pm.total_leakage;
            noc_level_power_.push_back(level_pm);
        }
        // Aggregate: use Processor's pre-computed noc (already in Watts)
        component_power_[ComponentType::NOC] = extractComponent(
            mcpat_processor_->noc, "NoC", componentIsDescribed(ComponentType::NOC));
    } else {
        component_power_[ComponentType::NOC] = PowerMetrics();
    }

    /* 1.12.18: THE CLOCK-NETWORK SHARE of each component (Wattch clock model,
     * D. Brooks, V. Tiwari, M. Martonosi, ISCA 2000; McPAT logic.h
     * ClockNetwork). McPAT added each clock network to its component, so the
     * entries above already include it; these are read from the Processor's
     * clk_* aggregates (built with the same multipliers and family transform)
     * on the same basis as the component: runtime dynamic, peak-basis
     * leakage. L1 lives in the core's tree; the link controller has none in
     * McPAT (not modelled, stated in power.md). */
    clock_power_.clear();
    clock_ungated_w_.clear();
    /* the ungated reference (print it beside the
     * measured-activity-gated value that the totals carry) */
    {
        const Processor& P = *mcpat_processor_;
        auto u = [&](ComponentType t, double w) { clock_ungated_w_[t] = componentIsDescribed(t) ? w : 0.0; };
        u(ComponentType::CORE, P.clku_core);
        u(ComponentType::L2_CACHE, P.clku_l2);
        u(ComponentType::L3_CACHE, P.clku_l3);
        u(ComponentType::MEMORY_CONTROLLER, P.clku_mcs);
        u(ComponentType::NOC, (P.numNOC > 0) ? P.clku_noc : 0.0);
        clock_ungated_w_[ComponentType::L1_CACHE] = 0.0;
        clock_ungated_w_[ComponentType::PCIE] = 0.0;
    }
    clock_power_[ComponentType::CORE] = extractComponent(
        mcpat_processor_->clk_core, "core clock network", componentIsDescribed(ComponentType::CORE));
    clock_power_[ComponentType::L1_CACHE] = PowerMetrics();
    clock_power_[ComponentType::L2_CACHE] = extractComponent(
        mcpat_processor_->clk_l2, "L2 clock network", componentIsDescribed(ComponentType::L2_CACHE));
    clock_power_[ComponentType::L3_CACHE] = extractComponent(
        mcpat_processor_->clk_l3, "L3 clock network", componentIsDescribed(ComponentType::L3_CACHE));
    /* An L3 of S slices: McPAT aggregates the clock trees of its S instances (processor.cc clkAgg). */
    clock_power_[ComponentType::MEMORY_CONTROLLER] = extractComponent(
        mcpat_processor_->clk_mcs, "memory controller clock network",
        componentIsDescribed(ComponentType::MEMORY_CONTROLLER));
    clock_power_[ComponentType::NOC] = (mcpat_processor_->numNOC > 0)
        ? extractComponent(mcpat_processor_->clk_noc, "NoC clock network", componentIsDescribed(ComponentType::NOC))
        : PowerMetrics();
    clock_power_[ComponentType::PCIE] = PowerMetrics();
    /* PIMID 1.12.18 (per-die clock trunk): McPAT's per-die
     * trunk (processor.cc), its own entry: in no component above, in the
     * system total below. Read, not computed. */
    trunk_dies_.clear();
    for (const auto& t : mcpat_processor_->trunk_dies) {
        TrunkDie d{};
        std::snprintf(d.name, sizeof(d.name), "%s", t.name.c_str());
        d.count = t.count; d.area_mm2 = t.area_mm2; d.leaves = t.leaves; d.node_nm = t.node_nm; d.on = t.on;
        d.rt_w = t.rt_w; d.ungated_w = t.ungated_w; d.peak_w = t.peak_w; d.leak_w = t.leak_w; d.gate_w = t.gate_w;
        refuseNonFinite("per-die clock trunk", "runtime dynamic power", d.rt_w);
        trunk_dies_.push_back(d);
    }
    trunk_power_ = trunk_dies_.empty() ? PowerMetrics()
        : extractComponent(mcpat_processor_->clk_trunk, "per-die clock trunk", true);

    // PCIe
    if (mcpat_processor_->pcie) {
        /* 1.11.7 (audit blocker): read the AGGREGATED component (pcies),
         * not the raw controller object -- the Processor multiplies by
         * number_units x clockRate during aggregation, and reading the raw
         * object under-reported dynamic by exactly that factor. */
        component_power_[ComponentType::PCIE] = extractComponent(
            mcpat_processor_->pcies, "PCIe link controller",
            componentIsDescribed(ComponentType::PCIE));
        /* 1.12.18: read McPAT's UCIe link model state (no arithmetic). */
        const PCIeController* pc = mcpat_processor_->pcie;
        link_readback_.ucie                = pc->ucie;
        link_readback_.clock_mhz           = pc->clock_mhz;
        link_readback_.clock_derived       = pc->clock_derived;
        link_readback_.ucie_pj_per_bit     = pc->ucie_pj_per_bit;
        link_readback_.phy_joules          = pc->ucie_phy_joules;
        link_readback_.phy_w               = pc->ucie_phy_w;
        link_readback_.ctrl_dyn_excluded_w = pc->ctrl_dyn_excluded_w;
        link_readback_.node_nm             = pc->ucie_node_nm;      // 1.12.18: two-node rows
        link_readback_.analog_pj           = pc->ucie_analog_pj;
        link_readback_.digital_pj          = pc->ucie_digital_pj;
        link_readback_.tl_pj               = pc->ucie_tl_pj;
        link_readback_.user_pj             = pc->ucie_user_pj;
        link_readback_.ref_ctrl_pj         = pc->ucie_ref_ctrl_pj;
    } else {
        link_readback_ = LinkModelReadback();   // 1.12.18
    }

    // Store areas from McPAT (um^2 -> mm^2)
    mcpat_core_area_mm2_ = mcpat_processor_->core.area.get_area() * 1e-6;
    mcpat_l2_area_mm2_ = mcpat_processor_->l2.area.get_area() * 1e-6;
    mcpat_l3_area_mm2_ = mcpat_processor_->l3.area.get_area() * 1e-6;
    mcpat_noc_area_mm2_ = mcpat_processor_->noc.area.get_area() * 1e-6;
    mcpat_mc_area_mm2_ = mcpat_processor_->mcs.area.get_area() * 1e-6;
    mcpat_pcie_area_mm2_ = mcpat_processor_->pcies.area.get_area() * 1e-6;  // 1.11.29
    mcpat_total_area_mm2_ = mcpat_processor_->area.get_area() * 1e-6;

    /* 1.11.12: the DRAM-periphery family MOVED INTO McPAT (processor.cc,
     * driven by the dram_periph_* XML params). What used to be a
     * post-scaling of extracted results is now a property of the machine
     * McPAT priced, so components, aggregate and areas are transformed by
     * the tool that owns them -- the borders rule, and the end of a class
     * of aggregate-vs-parts drift. Extraction reads what McPAT produced. */

    /* 1.11.8: power-gating interpolation at the tool boundary.
     * Endpoints are BOTH the tool's (active leakage and power_gated_leakage
     * from the same McPAT/CACTI run); the measured residency r weights them:
     * leak_eff = active*(1-r) + gated*r. Applied only to components the
     * described design gates (pg flags).
     *
     * 1.11.16 (verification audit) -- three corrections here.
     * (1) The interpolation runs on SUBTHRESHOLD leakage only. The gated
     *     endpoint is a subthreshold quantity (every McPAT producer derives
     *     it from power.readOp.leakage alone), while the old active side
     *     used sub+gate: the bases differed by the gate-leakage share, and
     *     gate-oxide tunnelling -- which a sleep rail does NOT remove -- was
     *     credited with PG savings. Gate leakage now stays at its active
     *     value.
     * (2) The 1.11.15 comment claimed savings were CONSERVATIVE because
     *     blocks without sleep-tx models "keep active leakage". They kept
     *     ZERO (the dead-endpoint defect, fixed in array.cc this release),
     *     which is anti-conservative; with the uniform analytic endpoint the
     *     residual is Vcc_min/Vdd (~0.35) of active, McPAT's own retention
     *     floor.
     * (3) Diagnostics go to STDERR: extractResults runs in the forked child
     *     whose stdout is /dev/null, so the 1.11.15 inversion warning was
     *     unreachable. The check is also two-sided now -- a near-zero gated
     *     endpoint (the failure mode that actually shipped) warns just like
     *     an inverted one. */
    double noc_pg_scale = 1.0;   // (1.14.21) the NoC's gating scale, for the component table's arbiter share
    {
        auto applyPG = [&](ComponentType t, double r) -> double {
            if (r <= 0.0) return 1.0;
            if (r > 1.0) r = 1.0;
            PowerMetrics& pm = component_power_[t];
            double active = pm.subthreshold_leakage;
            double gated  = pm.power_gated_leakage;
            if (gated > active) {
                std::cerr << "[pg] WARNING: gated leakage (" << gated
                          << " W) exceeds active subthreshold (" << active
                          << " W) -- endpoints on different bases; clamping, "
                             "no savings credited for this component."
                          << std::endl;
                gated = active;
            } else if (active > 0.0 && gated < 0.05 * active) {
                std::cerr << "[pg] WARNING: gated leakage (" << gated
                          << " W) is below 5% of active (" << active
                          << " W) -- a zero/degenerate gated endpoint (the "
                             "1.11.15 dead-endpoint class) credits near-total "
                             "leakage elimination; check the tool endpoints."
                          << std::endl;
            }
            double eff = active * (1.0 - r) + gated * r;
            double scale = (active > 0.0) ? eff / active : 1.0;
            pm.subthreshold_leakage *= scale;
            pm.total_leakage = pm.subthreshold_leakage + pm.gate_leakage;
            pm.total_power   = pm.total_dynamic + pm.total_leakage;
            return scale;
        };
        /* 1.11.18: shared caches gate on the shared-cache signal, not
         * on core retirement; fall back to r_core only when the run carried
         * no shared-cache counter. */
        const double r_sc = pg_spec_.have_shared_cache ? pg_spec_.r_shared_cache
                                                       : pg_spec_.r_core;
        if (pg_spec_.pg_core) applyPG(ComponentType::CORE, pg_spec_.r_core);
        const bool pg_cache = pg_spec_.pg_cache_set ? pg_spec_.pg_cache : pg_spec_.pg_core;   // 1.11.94
        if (pg_cache) applyPG(ComponentType::L2_CACHE, r_sc);
        if (pg_cache) applyPG(ComponentType::L3_CACHE, r_sc);
        if (pg_spec_.pg_noc) {
            double s = applyPG(ComponentType::NOC, pg_spec_.r_noc);
            noc_pg_scale = s;   // (1.14.21)
            /* 1.11.16: the per-level NoC breakdown must ride the same scale
             * or the printed levels sum to the pre-gating leakage while the
             * aggregate shows the post-gating figure -- the aggregate-vs-
             * parts drift this train exists to end, one layer up. */
            for (auto& lv : noc_level_power_) {
                lv.subthreshold_leakage *= s;
                lv.total_leakage = lv.subthreshold_leakage + lv.gate_leakage;
                lv.total_power   = lv.total_dynamic + lv.total_leakage;
            }
        }
        if (pg_spec_.pg_mc)   applyPG(ComponentType::MEMORY_CONTROLLER, pg_spec_.r_mc);
    }

    /* (1.14.21) power.component_table: the table's numbers replace the model's here, after the power gating (the
     * table's values are final) and before the totals below are summed, so every total, both ledger checks and the
     * area follow. A run without a table skips this. */
    applyComponentTable(noc_pg_scale);

    /* System total.
     * 1.11.56: sum ONLY the components the described system
     * has. This loop used to add every entry of component_power_, including
     * two that exist purely to satisfy McPAT's positional XML parser: the
     * 1x1, zero-activity, chip_coverage=0 NoC stub emitted even when
     * has_noc is false, and the memory controller, which is emitted and
     * extracted unconditionally. The breakdown printed next to the total
     * already refused to show them, so the parts did not sum to the whole --
     * reachable today on the dual-McPAT host (has_noc false, no setNoCLevels)
     * and on the NoC probe (num_memory_controllers 0). This MOVES the total
     * on those two paths, downward, by the stubs' leakage. What it does not
     * move is getTotalArea(), which is McPAT's own Processor area and would
     * have to be rebuilt from the parts to be gated the same way; the stub's
     * area is still inside it.
     * 1.11.57: peak_power_ was the OTHER one this note should
     * have named, and it is gated the same way now -- see the peak block
     * below. getTotalArea() remains the single exception. */
    system_power_ = PowerMetrics();
    for (const auto& pair : component_power_) {
        if (!componentIsDescribed(pair.first)) continue;
        system_power_.runtime_dynamic += pair.second.runtime_dynamic;
        system_power_.subthreshold_leakage += pair.second.subthreshold_leakage;
        system_power_.gate_leakage += pair.second.gate_leakage;
        system_power_.total_leakage += pair.second.total_leakage;
    }
    /* PIMID 1.12.18 (per-die clock trunk): its own entry, once. */
    system_power_.runtime_dynamic += trunk_power_.runtime_dynamic;
    system_power_.subthreshold_leakage += trunk_power_.subthreshold_leakage;
    system_power_.gate_leakage += trunk_power_.gate_leakage;
    system_power_.total_leakage += trunk_power_.total_leakage;
    system_power_.total_dynamic = system_power_.runtime_dynamic;
    system_power_.total_power = system_power_.total_dynamic + system_power_.total_leakage;

    // Extract real peak power from McPAT design-time power (power.readOp.dynamic)
    // This is the maximum power assuming all units active at peak frequency,
    // as opposed to rt_power.readOp.dynamic which is scaled by runtime activity.
    bool long_channel_peak = long_channel;
    /* 1.11.90: refuse a non-finite peak read, as the runtime reads above
     * (every call below is already gated on componentIsDescribed). */
    auto peakDynamic = [&refuseNonFinite](const Component& comp, const char* cname) -> double {
        double d = comp.power.readOp.dynamic;
        refuseNonFinite(cname, "peak dynamic power", d);
        return d;
    };
    auto peakLeakage = [long_channel_peak, &refuseNonFinite](const Component& comp,
                                                             const char* cname) -> double {
        double sub = long_channel_peak
            ? comp.power.readOp.longer_channel_leakage
            : comp.power.readOp.leakage;
        double gate = comp.power.readOp.gate_leakage;
        refuseNonFinite(cname, "peak subthreshold leakage", sub);
        refuseNonFinite(cname, "peak gate leakage", gate);
        return sub + gate;
    };

    double peak_dyn = 0.0;
    double peak_leak = 0.0;
    {
        // 1.11.2/1.11.4: peak reads the raw processor structures, so the CORE
        // share carries the same DRAM-periphery factors as the runtime
        // metrics -- same values, same 80C-row derivation, same plain-leakage
        // rebase (no long-channel stacking) as the block above.
        double core_pd = peakDynamic(mcpat_processor_->core, "core");
        double core_pl = peakLeakage(mcpat_processor_->core, "core");
        // 1.11.12: peak reads the same family-priced structures; no rescale.
        peak_dyn += core_pd;
        peak_leak += core_pl;
    }
    /* 1.11.57: the SAME PREDICATE as the runtime total.
     *
     * C032 (1.11.56) applied "report only what the described system has" to
     * the breakdown and to system_power_, and named the one quantity it did
     * not move: getTotalArea(). peak_power_ was the other one, and nobody
     * named it -- so on the two paths C032 is about (the dual-McPAT host, with
     * has_noc false and no setNoCLevels, and the NoC probe with zero memory
     * controllers) the printed "Peak Power" still included the positional
     * stubs that the printed breakdown and the printed system total both
     * excluded. Two totals a few lines apart described two different machines,
     * and 1.11.56's own C006 fix had just made reported PEAK the number that
     * moves. Small in watts -- a 1x1 zero-activity chip_coverage=0 NoC stub is
     * mostly leakage -- but it is the difference between a total that sums its
     * parts and one that does not. */
    if (componentIsDescribed(ComponentType::L2_CACHE)) {
        peak_dyn += peakDynamic(mcpat_processor_->l2, "L2");
        peak_leak += peakLeakage(mcpat_processor_->l2, "L2");
    }
    if (componentIsDescribed(ComponentType::L3_CACHE)) {
        peak_dyn += peakDynamic(mcpat_processor_->l3, "L3");
        peak_leak += peakLeakage(mcpat_processor_->l3, "L3");   // every slice: McPAT's instances
    }
    peak_leak += extra_peak_leak_w_;   // arrays priced outside McPAT (addExtraArray): their leakage is there at peak too
    if (componentIsDescribed(ComponentType::MEMORY_CONTROLLER)) {
        peak_dyn += peakDynamic(mcpat_processor_->mcs, "memory controller");
        peak_leak += peakLeakage(mcpat_processor_->mcs, "memory controller");
    }
    if (componentIsDescribed(ComponentType::NOC)) {
        peak_dyn += peakDynamic(mcpat_processor_->noc, "NoC");
        peak_leak += peakLeakage(mcpat_processor_->noc, "NoC");
    }
    if (mcpat_processor_->pcie && componentIsDescribed(ComponentType::PCIE)) {
        peak_dyn += peakDynamic(mcpat_processor_->pcies, "PCIe link controller");   // 1.11.7: aggregated
        peak_leak += peakLeakage(mcpat_processor_->pcies, "PCIe link controller");
    }
    if (!trunk_dies_.empty()) {   // PIMID 1.12.18 (per-die clock trunk)
        peak_dyn += peakDynamic(mcpat_processor_->clk_trunk, "per-die clock trunk");
        peak_leak += peakLeakage(mcpat_processor_->clk_trunk, "per-die clock trunk");
    }
    peak_leak += ct_peak_leak_delta_w_;   // (1.14.21) the leakage the component table changed (its peak dynamic is the model's)
    peak_power_ = peak_dyn + peak_leak;
}

//=============================================================================
// (1.14.21) power.component_table -- external per-component numbers
//=============================================================================
/* A table (component_table.h) names components of the power model and gives their area, leakage and dynamic energy per
 * event. Where an entry matches a component this wrapper prices, the table's value REPLACES the model's value for it:
 *  - the model value is the value the model reported for that component (after the DRAM-process factors and the power
 *    gating, as it entered the totals), so a part of a component (the PE's SRAM, a bus's arbiter) is a share or a
 *    difference of reported values and the totals change by exactly (table - model);
 *  - the table value is final: the area factor (and the pitch penalty), the dynamic and leakage factors of the DRAM
 *    process and the power-gating residency are not applied to it;
 *  - a field the entry leaves out keeps the model's value; the table has no say in the model's timing.
 * Where it runs: extractResults() (the McPAT child), after the gating and before the totals are summed. The parent
 * resolves which entry takes which component before forking (resolveComponentTable), and prints what the child
 * replaced (printComponentTableLines).
 * Not re-derived from the table's area: the clock trunk, the lengths of the buses and links (sized from the model's
 * areas), and the peak dynamic power (the table has no peak activity). Peak power follows by the leakage difference. */
void McPATWrapper::setComponentTable(const ComponentTable* table, bool host_side, const std::string& node) {
    ct_ = (table && !table->empty()) ? table : nullptr;
    ct_host_ = host_side;
    ct_node_ = node;
    ct_assign_.clear();
    ct_records_.clear();
    ct_level_marks_.clear();
    power_computed_ = false;
}

/* The wrapper's PE class as the table names it. */
static int ctPeClassOf(McPATWrapper::DeviceProfile p) {
    return p == McPATWrapper::DeviceProfile::DEVICE_ALU ? 0 : (p == McPATWrapper::DeviceProfile::OOO ? 2 : 1);
}

void McPATWrapper::resolveComponentTable() {
    ct_assign_.clear();
    if (!ct_) return;
    const auto& E = ct_->entries;
    auto refuse = [&](const std::string& msg) {
        std::cerr << "[component table] FATAL: " << msg << " (table " << ct_->path << ")" << std::endl;
        std::exit(2);
    };
    auto nodeOk = [&](const CtEntry& e) { return e.node.empty() || e.node == ct_node_; };
    // detail of an entry: one named instance outranks any other entry; otherwise the qualifiers are counted
    auto spec = [](const CtEntry& e) {
        return (e.instance.empty() ? 0 : 100) + (e.level >= 0 ? 1 : 0) + (e.ports >= 0 ? 1 : 0) + (e.node.empty() ? 0 : 1);
    };
    auto take = [&](int idx, int inst) { ct_assign_.push_back({idx, inst}); ct_->matched[(size_t)idx] = 1; };

    // the PE: the entry of the part, a node-qualified entry before a general one
    if (!ct_host_ && componentIsDescribed(ComponentType::CORE)) {
        const int pc = ctPeClassOf(device_profile_);
        int slot[3] = {-1, -1, -1};   // the whole PE, its logic, its SRAM
        for (size_t i = 0; i < E.size(); ++i) {
            const CtEntry& e = E[i];
            const int k = (e.cls == CtClass::PE_WHOLE) ? 0 : (e.cls == CtClass::PE_LOGIC) ? 1 : (e.cls == CtClass::PE_SRAM) ? 2 : -1;
            if (k < 0 || e.pe_class != pc || !nodeOk(e)) continue;
            if (slot[k] < 0 || spec(e) > spec(E[(size_t)slot[k]])) slot[k] = (int)i;
        }
        if (slot[0] >= 0 && (slot[1] >= 0 || slot[2] >= 0))
            refuse("'" + E[(size_t)slot[0]].name + "' (the whole PE) and '" +
                   E[(size_t)(slot[1] >= 0 ? slot[1] : slot[2])].name + "' name the same PE: give the whole PE, or its logic and SRAM");
        for (int k = 0; k < 3; ++k) if (slot[k] >= 0) take(slot[k], -1);
    }

    // the NoC instances: a level's router classes, network interfaces, links, bus wire and bus arbiter
    if (!ct_host_ && !noc_levels_.empty()) {
        for (size_t i = 0; i < noc_levels_.size(); ++i) {
            const NoCLevelConfig& c = noc_levels_[i];
            const int lvl = (c.name.size() >= 3 && c.name[0] == 'L' && c.name[1] >= '0' && c.name[1] <= '6' && c.name[2] == '_')
                          ? c.name[1] - '0' : -1;
            const bool ni = c.name.size() > 3 && c.name.compare(c.name.size() - 3, 3, "_ni") == 0;
            std::vector<CtClass> roles;
            if (c.type == 0) {                       // a bus: its wire, and its arbiter when it has one
                roles.push_back(CtClass::NOC_LINK);
                if (c.bus_arbiter_ports > 1) roles.push_back(CtClass::NOC_BUS_ARBITER);
            } else if (c.routers_present) {
                roles.push_back(ni ? CtClass::NOC_NI : CtClass::NOC_ROUTER);
            } else {
                roles.push_back(CtClass::NOC_LINK);  // a links-only instance
            }
            for (CtClass role : roles) {
                int best = -1;
                bool tie = false;
                for (size_t j = 0; j < E.size(); ++j) {
                    const CtEntry& e = E[j];
                    if (e.cls != role || !nodeOk(e)) continue;
                    if (e.level >= 0 && e.level != lvl) continue;
                    if (!e.instance.empty() && e.instance != c.name) continue;
                    if (e.ports >= 0 && (role != CtClass::NOC_ROUTER || e.ports != c.input_ports)) continue;
                    if (best < 0 || spec(e) > spec(E[(size_t)best])) { best = (int)j; tie = false; }
                    else if (spec(e) == spec(E[(size_t)best])) tie = true;
                }
                if (tie)
                    refuse("two entries of equal detail name '" + c.name + "' (" + E[(size_t)best].name +
                           "): give one of them a level, ports, instance or node qualifier the other lacks");
                if (best >= 0) take(best, (int)i);
            }
        }
    }

    // the host-device bridge's link controller: each end of the link prices its own, so a host wrapper and a device
    // wrapper both take the entry (a node qualifier picks one end)
    if (componentIsDescribed(ComponentType::PCIE)) {
        int best = -1;
        for (size_t j = 0; j < E.size(); ++j) {
            const CtEntry& e = E[j];
            if (e.cls != CtClass::BRIDGE_HOST_DEVICE || !nodeOk(e)) continue;
            if (best < 0 || spec(e) > spec(E[(size_t)best])) best = (int)j;
        }
        if (best >= 0) take(best, -1);
    }
}

/* The accesses the PE's instruction and data stores answer in this run, as the XML hands them to McPAT: the
 * instruction store of an ALU element is read once per instruction, a cache-based element's L1I at its fetch width
 * (the chunks zsim counted); the data store is the scratchpad, or the L1D read and write counts. */
double McPATWrapper::peSramAccesses() const {
    if (config_.l1i_size_bytes == 0)
        return static_cast<double>(total_instructions_) +
               (config_.pe_spm_bytes > 0 ? static_cast<double>(spm_reads_ + spm_writes_) : 0.0);
    uint64_t i = l1i_reads_;
    if (config_.device_scope && l1i_fetch_present_ && l1i_fetch_bytes_ > 0 && l1i_fetch_bytes_ < (int)config_.cache_line_bytes &&
        config_.cache_line_bytes % l1i_fetch_bytes_ == 0)
        i = l1i_fetch_chunks_;
    return static_cast<double>(i) + static_cast<double>(l1d_reads_) + static_cast<double>(l1d_writes_);
}

void McPATWrapper::applyComponentTable(double noc_pg_scale) {
    ct_records_.clear();
    ct_peak_leak_delta_w_ = 0.0;
    if (!ct_ || ct_assign_.empty() || !mcpat_processor_) return;
    const Processor& P = *mcpat_processor_;
    const auto& E = ct_->entries;
    const bool long_channel = (config_.longer_channel_device != 0);
    auto need = [](double v, const char* what) {
        if (!std::isfinite(v))
            throw std::runtime_error(std::string("FATAL: component table: a non-finite ") + what + " in the model value it replaces");
    };
    // the model's values as reported before any replacement: replacements of one run do not read one another
    const PowerMetrics core0 = component_power_[ComponentType::CORE];
    const PowerMetrics pcie0 = component_power_[ComponentType::PCIE];
    const std::vector<PowerMetrics> noc0 = noc_level_power_;
    const double core_area0 = mcpat_core_area_mm2_;
    const double pcie_area0 = mcpat_pcie_area_mm2_;

    for (const auto& as : ct_assign_) {
        const CtEntry& e = E[(size_t)as.entry];
        if (static_cast<int>(ct_records_.size()) >= kMaxCtRecords)
            throw std::runtime_error("FATAL: component table: more than " + std::to_string(kMaxCtRecords) +
                                     " replaced components; narrow an entry with a level, ports or node qualifier");
        CtRecord r{};
        r.entry = as.entry; r.inst = as.inst; r.cls = static_cast<int>(e.cls);
        r.has_area = e.has_area; r.has_leak = e.has_leak; r.has_dyn = e.has_dyn;
        r.area_factor = 1.0;
        double m_area = 0.0, m_sub = 0.0, m_gate = 0.0, m_dyn = 0.0;   // the model's value of the part, totals over its instances
        double count = 0.0, events = 0.0, window = 0.0;
        double clk_dyn = 0.0, clk_leak = 0.0;
        PowerMetrics* comp = nullptr;          // the component the part belongs to
        PowerMetrics* level = nullptr;         // and its NoC instance row
        double* area_sum = nullptr;            // the component's cached area
        ComponentType ct = ComponentType::CORE;

        switch (e.cls) {
        case CtClass::PE_WHOLE: case CtClass::PE_LOGIC: case CtClass::PE_SRAM: {
            if (P.cores.empty()) continue;
            const Core& c0 = *P.cores[0];
            ct = ComponentType::CORE; comp = &component_power_[ct]; area_sum = &mcpat_core_area_mm2_;
            /* The SRAM arrays' share of the core, from McPAT's own sub-objects of one core (raw, before any factor).
             * The DRAM-process factors, the pitch penalty and the gating scale a whole core uniformly, so the share
             * holds on the value the model reported. */
            double s_area = 0.0, s_sub = 0.0, s_gate = 0.0, s_dyn = 0.0;
            auto arr = [&](const Component& c) {
                s_area += c.area.get_area();
                s_sub  += long_channel ? c.power.readOp.longer_channel_leakage : c.power.readOp.leakage;
                s_gate += c.power.readOp.gate_leakage;
                s_dyn  += c.rt_power.readOp.dynamic;
            };
            if (c0.ifu) arr(c0.ifu->icache);
            if (c0.lsu) arr(c0.lsu->dcache);
            const double c_area = c0.area.get_area();
            const double c_sub  = long_channel ? c0.power.readOp.longer_channel_leakage : c0.power.readOp.leakage;
            const double c_gate = c0.power.readOp.gate_leakage;
            const double c_dyn  = c0.rt_power.readOp.dynamic;
            auto share = [](double a, double b) { return (b > 0.0) ? std::min(1.0, std::max(0.0, a / b)) : 0.0; };
            const double fa = share(s_area, c_area), fs = share(s_sub, c_sub), fg = share(s_gate, c_gate), fd = share(s_dyn, c_dyn);
            const double w_area = core_area0, w_sub = core0.subthreshold_leakage, w_gate = core0.gate_leakage, w_dyn = core0.runtime_dynamic;
            if (e.cls == CtClass::PE_SRAM)       { m_area = fa * w_area; m_sub = fs * w_sub; m_gate = fg * w_gate; m_dyn = fd * w_dyn; }
            else if (e.cls == CtClass::PE_WHOLE) { m_area = w_area; m_sub = w_sub; m_gate = w_gate; m_dyn = w_dyn; }
            else { m_area = (1.0 - fa) * w_area; m_sub = (1.0 - fs) * w_sub; m_gate = (1.0 - fg) * w_gate; m_dyn = (1.0 - fd) * w_dyn; }
            count = static_cast<double>(config_.num_cores);
            window = c0.executionTime;
            events = (e.cls == CtClass::PE_SRAM) ? peSramAccesses() : static_cast<double>(total_instructions_);
            const double raw_total = c_area * static_cast<double>(P.procdynp.numCore);
            if (raw_total > 0.0) r.area_factor = P.core.area.get_area() / raw_total;   // what the model scaled the PE's area by
            if (e.cls != CtClass::PE_SRAM) {   // the core's clock network is part of its logic
                const PowerMetrics& ck = clock_power_[ComponentType::CORE];
                clk_dyn = ck.runtime_dynamic; clk_leak = ck.total_leakage;
            }
            break;
        }
        case CtClass::NOC_ROUTER: case CtClass::NOC_NI: case CtClass::NOC_LINK: case CtClass::NOC_BUS_ARBITER: {
            const int i = as.inst;
            if (i < 0 || i >= P.numNOC || i >= static_cast<int>(noc0.size())) continue;
            const NoC& nc = *P.nocs[(size_t)i];
            const NoCLevelConfig& cfg = noc_levels_[(size_t)i];
            ct = ComponentType::NOC; comp = &component_power_[ct]; level = &noc_level_power_[(size_t)i]; area_sum = &mcpat_noc_area_mm2_;
            const double fold = P.procdynp.homoNOC ? static_cast<double>(P.procdynp.numNOC) : 1.0;
            const double nodes = static_cast<double>(nc.nocdynp.total_nodes);
            window = nc.nocdynp.executionTime;
            const PowerMetrics& ip = noc0[(size_t)i];
            const double inst_area = nc.area.get_area() * 1e-6 * fold;
            /* the bus arbiter's part of the instance: raw per access and per bus, with the factors processor.cc
             * applies to a NoC on the memory die (dynamic, subthreshold and gate leakage) and the NoC's gating scale */
            double a_sub = 0.0, a_gate = 0.0, a_dyn = 0.0;
            if (nc.bus_arb_exist && nc.bus_arb) {
                const bool fam = (P.XML->sys.dram_periph_family == 1) && P.XML->sys.NoC[i].on_dram_die;
                const double fdy = fam ? P.XML->sys.dram_periph_dyn : 1.0;
                const double fle = fam ? P.XML->sys.dram_periph_leak : 1.0;
                const double fga = fam ? ((P.XML->sys.dram_periph_gate_leak > 0.0) ? P.XML->sys.dram_periph_gate_leak : fle) : 1.0;
                const Component& ab = *nc.bus_arb;
                a_dyn  = (window > 0.0) ? ab.rt_power.readOp.dynamic / window * fdy : 0.0;
                a_sub  = (!fam && long_channel ? ab.power.readOp.longer_channel_leakage : ab.power.readOp.leakage) * nodes * fle * noc_pg_scale;
                a_gate = ab.power.readOp.gate_leakage * nodes * fga;
            }
            const double link_acc = nc.link_is_tsv
                ? std::max(0.0, static_cast<double>(P.XML->sys.NoC[i].tsv_die_crossings))
                : ((P.XML->sys.NoC[i].link_traversals >= 0) ? static_cast<double>(P.XML->sys.NoC[i].link_traversals)
                                                            : static_cast<double>(nc.rtp_stats.readAc.access));
            if (e.cls == CtClass::NOC_BUS_ARBITER) {
                m_area = 0.0; m_sub = a_sub; m_gate = a_gate; m_dyn = a_dyn;   // CACTI gives the arbiter no area
                count = nodes; events = static_cast<double>(nc.rtp_stats.readAc.access);
            } else {
                m_area = inst_area; m_sub = ip.subthreshold_leakage; m_gate = ip.gate_leakage; m_dyn = ip.runtime_dynamic;
                if (cfg.type == 0) { m_sub -= a_sub; m_gate -= a_gate; m_dyn -= a_dyn; }   // a bus: its wire is what is left of the instance
                if (e.cls == CtClass::NOC_LINK) {
                    count = static_cast<double>(nc.nocdynp.global_linked_ports) * nodes; events = link_acc;
                } else {
                    count = nodes; events = static_cast<double>(nc.rtp_stats.readAc.access);
                }
                if (window > 0.0) {   // the instance's clock network is inside its model value (family transform already applied)
                    clk_dyn  = nc.clk.rt_power.readOp.dynamic / window;
                    clk_leak = nc.clk.power.readOp.leakage + nc.clk.power.readOp.gate_leakage;
                }
            }
            break;
        }
        case CtClass::BRIDGE_HOST_DEVICE: {
            if (!P.pcie) continue;
            ct = ComponentType::PCIE; comp = &component_power_[ct]; area_sum = &mcpat_pcie_area_mm2_;
            m_area = pcie_area0; m_sub = pcie0.subthreshold_leakage; m_gate = pcie0.gate_leakage; m_dyn = pcie0.runtime_dynamic;
            count = static_cast<double>(pcie_stats_.number_units);
            window = (config_.core_clock_mhz > 0.0) ? static_cast<double>(total_cycles_) / (config_.core_clock_mhz * 1e6) : 0.0;
            events = pcie_stats_.transferred_bytes * (e.event == "bit" ? 8.0 : 1.0);
            break;
        }
        }
        need(m_area, "area"); need(m_sub + m_gate, "leakage"); need(m_dyn, "dynamic power");

        const double m_leak = m_sub + m_gate;
        const double n_area = e.has_area ? count * e.area_mm2 : m_area;
        const double n_leak = e.has_leak ? count * e.leak_mw * 1e-3 : m_leak;
        double n_dyn = m_dyn;
        if (e.has_dyn) {
            if (!(window > 0.0))
                throw std::runtime_error("FATAL: component table: '" + e.name + "' gives a dynamic energy but the run has no window to turn it into power");
            n_dyn = events * e.dyn_pj * 1e-12 / window;
        }
        r.count = count; r.events = events; r.window_s = window;
        r.model_area_mm2 = m_area; r.new_area_mm2 = n_area;
        r.model_leak_w = m_leak;   r.new_leak_w = n_leak;
        r.model_dyn_w = m_dyn;     r.new_dyn_w = n_dyn;
        r.clk_dyn_w = e.has_dyn ? clk_dyn : 0.0; r.clk_leak_w = e.has_leak ? clk_leak : 0.0;

        // the differences, into the component, its NoC instance row, its area and the totals that follow
        const double d_sub = e.has_leak ? (n_leak - m_sub) : 0.0;
        const double d_gate = e.has_leak ? -m_gate : 0.0;
        const double d_dyn = n_dyn - m_dyn;
        const double d_area = n_area - m_area;
        auto bump = [&](PowerMetrics& p) {
            p.subthreshold_leakage += d_sub;
            p.gate_leakage += d_gate;
            p.total_leakage = p.subthreshold_leakage + p.gate_leakage;
            p.runtime_dynamic += d_dyn;
            p.total_dynamic = p.runtime_dynamic;
            p.total_power = p.total_dynamic + p.total_leakage;
        };
        if (comp) bump(*comp);
        if (level) bump(*level);
        if (area_sum) *area_sum += d_area;
        mcpat_total_area_mm2_ += d_area;
        ct_peak_leak_delta_w_ += (n_leak - m_leak);
        // the clock network line is a share of the component: what was inside the replaced value comes off it
        if (e.has_dyn || e.has_leak) {
            PowerMetrics& ck = clock_power_[ct];
            if (e.has_dyn) { ck.runtime_dynamic = std::max(0.0, ck.runtime_dynamic - clk_dyn); ck.total_dynamic = ck.runtime_dynamic; }
            if (e.has_leak) { ck.total_leakage = std::max(0.0, ck.total_leakage - clk_leak); ck.subthreshold_leakage = std::max(0.0, ck.subthreshold_leakage - clk_leak); }
            ck.total_power = ck.total_dynamic + ck.total_leakage;
        }
        if (e.cls == CtClass::BRIDGE_HOST_DEVICE && e.has_dyn) {   // the table's value covers the PHY term too
            link_readback_.phy_w = 0.0;
            link_readback_.phy_joules = 0.0;
        }
        ct_records_.push_back(r);
    }
}

/* One line per replaced component (group): the model's value, the table's, and the table's source. Stdout of the
 * parent; the child's is the null device. */
void McPATWrapper::printComponentTableLines() const {
    if (!ct_) return;
    for (const auto& r : ct_records_) {
        if (r.entry < 0 || r.entry >= static_cast<int>(ct_->entries.size())) continue;
        const CtEntry& e = ct_->entries[(size_t)r.entry];
        std::ostringstream o;
        o << std::setprecision(6);
        o << "  [component table] " << (ct_node_.empty() ? std::string() : ct_node_ + ": ") << ComponentTable::describe(e);
        if (r.inst >= 0 && r.inst < static_cast<int>(noc_levels_.size())) o << " -> " << noc_levels_[(size_t)r.inst].name;
        o << " (" << r.count << " instance(s)):";
        if (r.has_area) {
            o << " area model " << r.model_area_mm2 << " mm^2, table " << r.new_area_mm2 << " mm^2";
            if (r.area_factor != 1.0)
                o << " (the model's includes its area factor " << r.area_factor << "; not applied to the table's)";
            o << ";";
        }
        if (r.has_leak)
            o << " leakage model " << r.model_leak_w * 1e3 << " mW, table " << r.new_leak_w * 1e3 << " mW;";
        if (r.has_dyn)
            o << " dynamic model " << r.model_dyn_w * 1e3 << " mW, table " << r.new_dyn_w * 1e3 << " mW ("
              << e.dyn_pj << " pJ x " << r.events << " " << e.event << " over " << r.window_s << " s);";
        o << " source: " << e.source;
        std::cout << o.str() << std::endl;
    }
}

bool McPATWrapper::componentOverridden(ComponentType t) const {
    for (const auto& r : ct_records_) {
        const CtClass c = static_cast<CtClass>(r.cls);
        const bool pe = (c == CtClass::PE_WHOLE || c == CtClass::PE_LOGIC || c == CtClass::PE_SRAM);
        const bool noc = (c == CtClass::NOC_ROUTER || c == CtClass::NOC_NI || c == CtClass::NOC_LINK || c == CtClass::NOC_BUS_ARBITER);
        if ((pe && t == ComponentType::CORE) || (noc && t == ComponentType::NOC) ||
            (c == CtClass::BRIDGE_HOST_DEVICE && t == ComponentType::PCIE))
            return true;
    }
    return false;
}

/* The breakdown row of a component names what the table replaced in it. */
void McPATWrapper::printComponentTableMark(ComponentType t) const {
    if (!ct_ || !componentOverridden(t)) return;
    std::string what;
    for (const auto& r : ct_records_) {
        if (r.entry < 0 || r.entry >= static_cast<int>(ct_->entries.size())) continue;
        const std::string& n = ct_->entries[(size_t)r.entry].name;
        const CtClass c = static_cast<CtClass>(r.cls);
        const bool pe = (c == CtClass::PE_WHOLE || c == CtClass::PE_LOGIC || c == CtClass::PE_SRAM);
        const bool noc = (c == CtClass::NOC_ROUTER || c == CtClass::NOC_NI || c == CtClass::NOC_LINK || c == CtClass::NOC_BUS_ARBITER);
        if (!((pe && t == ComponentType::CORE) || (noc && t == ComponentType::NOC) ||
              (c == CtClass::BRIDGE_HOST_DEVICE && t == ComponentType::PCIE)))
            continue;
        if (what.find(n) != std::string::npos) continue;
        if (!what.empty()) what += ", ";
        what += n;
    }
    std::cout << "    [component table] includes numbers from the table (" << ct_->path << ") for: " << what << std::endl;
}

//=============================================================================
// Query functions
//=============================================================================

McPATWrapper::PowerMetrics McPATWrapper::getComponentPower(ComponentType component) const {
    auto it = component_power_.find(component);
    if (it != component_power_.end()) {
        return it->second;
    }
    return PowerMetrics();
}

McPATWrapper::PowerMetrics McPATWrapper::getClockPower(ComponentType component) const {
    auto it = clock_power_.find(component);   // 1.12.18
    return (it != clock_power_.end()) ? it->second : PowerMetrics();
}

McPATWrapper::PowerMetrics McPATWrapper::getSystemPower() const {
    return system_power_;
}

double McPATWrapper::getCorePower() const {
    return getComponentPower(ComponentType::CORE).total_power;
}

double McPATWrapper::getCachePower() const {
    double total = 0.0;
    total += getComponentPower(ComponentType::L1_CACHE).total_power;
    total += getComponentPower(ComponentType::L2_CACHE).total_power;
    total += getComponentPower(ComponentType::L3_CACHE).total_power;
    return total;
}

double McPATWrapper::getMemoryControllerPower() const {
    return getComponentPower(ComponentType::MEMORY_CONTROLLER).total_power;
}

double McPATWrapper::getNoCPower() const {
    return getComponentPower(ComponentType::NOC).total_power;
}

double McPATWrapper::getComponentArea(ComponentType component) const {
    if (power_computed_) {   // 1.9.34: see getTotalArea()
        switch (component) {
            case ComponentType::CORE:
                return mcpat_core_area_mm2_;
            case ComponentType::L1_CACHE:
                return 0.0;  // included in core
            case ComponentType::L2_CACHE:
                return mcpat_l2_area_mm2_;
            case ComponentType::L3_CACHE:
                return mcpat_l3_area_mm2_;
            case ComponentType::MEMORY_CONTROLLER:
                return mcpat_mc_area_mm2_;
            case ComponentType::PCIE:
                return mcpat_pcie_area_mm2_;   // 1.11.29: was falling through to 0
            case ComponentType::NOC:
                return mcpat_noc_area_mm2_;
            default:
                return 0.0;
        }
    }
    return 0.0;
}

double McPATWrapper::getTotalArea() const {
    /* 1.9.34: gate on power_computed_, not on the Processor object.
     *
     * computePower() became fork()-isolated to survive a co-simulation crash.
     * mcpat_processor_ is only ever assigned inside runMcPAT(), i.e. only in the
     * CHILD; the child extracts the areas and ships them back through the result
     * blob, and the parent caches them into mcpat_*_area_mm2_. But these two
     * accessors kept testing the Processor pointer, which in the parent is
     * permanently null -- so the areas were transported correctly and then
     * discarded, and every reported area was 0.00 mm^2 in BOTH scopes. Every
     * other cached field (system_power_, peak_power_, component_power_) is read
     * without such a guard, which is exactly why power survived and only area
     * was lost. */
    if (power_computed_) {
        return mcpat_total_area_mm2_;
    }
    return 0.0;
}

double McPATWrapper::getPeakPower() const {
    return peak_power_;
}

double McPATWrapper::getEnergyForPeriod(double time_seconds) const {
    return system_power_.total_power * time_seconds;
}

bool McPATWrapper::isValid() const {
    return valid_;
}

std::string McPATWrapper::getErrorMessage() const {
    return error_message_;
}

void McPATWrapper::printDetailedResults() const {
    if (!power_computed_) {
        std::cout << "[McPATWrapper] Power not yet computed" << std::endl;
        return;
    }

    std::cout << "\n=== McPAT Power Analysis Results ===" << std::endl;
    std::cout << "Configuration:" << std::endl;
    {
        /* 1.11.93 (F3): the pipeline duty McPAT was handed, as a run fact. */
        double ipc = 0.0; int peak = 1; bool per_core = false;
        const double duty = pricedPipelineDuty(&ipc, &peak, &per_core);
        std::cout << "  Cores: " << config_.num_cores << " @ " << config_.core_clock_mhz
                  << " MHz, pipeline duty " << duty << " (measured IPC " << ipc
                  << " / peak " << peak
                  << (per_core ? ", per core" : ", all-core mean") << ")" << std::endl;
    }
    std::cout << "  Technology: " << config_.tech_node_nm << " nm" << std::endl;

    printComponentBreakdown();

    // Per-level NoC breakdown
    if (!noc_level_power_.empty() && !noc_levels_.empty()) {
        std::cout << "\nNoC Power Breakdown (" << noc_level_power_.size() << " levels):" << std::endl;
        for (size_t i = 0; i < noc_level_power_.size() && i < noc_levels_.size(); i++) {
            const auto& pm = noc_level_power_[i];
            const auto& cfg = noc_levels_[i];
            std::cout << "  " << cfg.name
                      << " (" << cfg.horizontal_nodes << "x" << cfg.vertical_nodes
                      << (cfg.type == 0 ? " bus"
                          : (cfg.routers_present == 0
                                 ? (cfg.link_kind == 1 ? " TSV links" : " links")   /* 1.12.18 */
                                 : " NoC")) << "):"
                      << "  " << pm.runtime_dynamic << "W dynamic, "
                      << pm.total_leakage << "W leakage";
            if (i < ct_level_marks_.size() && !ct_level_marks_[i].empty())   // (1.14.21)
                std::cout << "  [component table: " << ct_level_marks_[i] << "]";
            std::cout << std::endl;
        }
    }

    std::cout << "\nSystem Totals:" << std::endl;
    std::cout << "  Total Dynamic Power: " << system_power_.total_dynamic << " W" << std::endl;
    std::cout << "  Total Leakage Power: " << system_power_.total_leakage << " W" << std::endl;
    std::cout << "  Total Power: " << system_power_.total_power << " W" << std::endl;
    std::cout << "  Peak Power: " << getPeakPower() << " W" << std::endl;
    std::cout << "  Total Area: " << getTotalArea() << " mm^2" << std::endl;
    /* 1.11.27: the PE's OWN area, reported separately. Total Area bundles the
     * NoC, MC, caches and memory die, so it cannot be compared against a
     * published per-compute-unit figure -- attempting exactly that against
     * Samsung's FIMDRAM PCU compared different quantities and produced a
     * meaningless 3.8x. The core area is what the DRAM-periphery factor
     * actually scales, and it is what a silicon anchor is quoted per. */
    std::cout << "    of which PE/core: "
              << getComponentArea(ComponentType::CORE) << " mm^2"
              << " (the quantity the periphery area factor scales)" << std::endl;
    /* 1.11.29: the LINK controller, broken out. It was never reported, so the
     * question "how much of a co-sim cell is the link?" could not be answered
     * without instrumenting -- and that question decides whether the McPAT
     * PCIe-2.0 SerDes constant is a results problem or a correctness tidy-up.
     * Reported only when a link is configured. */
    {
        const auto lpm = getComponentPower(ComponentType::PCIE);
        const double lp = lpm.total_power;
        const double la = getComponentArea(ComponentType::PCIE);
        if (lp > 0.0 || la > 0.0) {
            const double tp = system_power_.total_power;
            const double ta = getTotalArea();
            std::cout << "    of which link ctrl: " << la << " mm^2 ("
                      << (ta > 0.0 ? 100.0 * la / ta : 0.0) << "% of area), "
                      << lp << " W (" << (tp > 0.0 ? 100.0 * lp / tp : 0.0)
                      << "% of power)" << std::endl;
        }
    }
    std::cout << "=====================================\n" << std::endl;
}

/* 1.11.52: the "warned fallback" that never warned. Three
 * blocks substitute unsourced fractions of the retired instruction count when
 * a run carried no measurement -- mispredicts 1%, loads/stores 20%/10%, and
 * the int/fp/mul mix 70/10/5% -- and all three were silent, so a run priced
 * on invented activity looked exactly like a measured one in the log.
 * Latched: say it once, naming what was missing and what stood in. */
void McPATWrapper::warnUnsourcedMix(const char* which, const char* frac) const {
    /* 1.11.60: through diagOnce(), so the pass that
     * consumes this latch is the one over the post-setter state. It used to be
     * consumed by initialize()'s pass, where meas_ld_/meas_st_ are necessarily
     * 0 because setMeasuredMix() has not been called yet -- which is why a run
     * with 132014 measured loads printed "no measured load/store mix". */
    if (!diagOnce(warned_unsourced_mix_)) return;
    std::cout << "  [Activity] WARNING: no measured " << which
              << " in this run; McPAT is driven by " << (pimid::debugChecks() ? "UNSOURCED" : "fixed") << " fractions of the "
                 "retired instruction count (" << frac
              << "). These are stand-ins, not measurements -- the core dynamic "
                 "power below rests on them." << std::endl;
}

void McPATWrapper::printSummaryLine() const {
    if (!power_computed_) return;
    pimid::fmt_scoped(std::cout) << "Power: " << std::fixed << std::setprecision(2)
              << system_power_.total_power << "W ("
              << system_power_.total_dynamic << "W dynamic + "
              << system_power_.total_leakage << "W leakage), Area: "
              << getTotalArea() << " mm^2"
              << std::defaultfloat << std::endl;
}

/* 1.11.56: see the declaration. L1 is folded into McPAT's core
 * and is extracted as a zero, so its answer never changes a sum; it is listed
 * for completeness and to keep the printer and the total on one predicate. */
bool McPATWrapper::componentIsDescribed(ComponentType t) const {
    switch (t) {
        case ComponentType::CORE:
            return config_.num_cores > 0;
        case ComponentType::L1_CACHE:
            return config_.l1i_size_bytes > 0 || config_.l1d_size_bytes > 0;
        case ComponentType::L2_CACHE:
            return config_.l2_size_bytes > 0;
        case ComponentType::L3_CACHE:
            return config_.l3_size_bytes > 0;
        case ComponentType::MEMORY_CONTROLLER:
            return config_.num_memory_controllers > 0;
        case ComponentType::NOC:
            return config_.has_noc || !noc_levels_.empty();
        case ComponentType::PCIE:
            return pcie_stats_.number_units > 0;
    }
    return true;
}

void McPATWrapper::printComponentBreakdown() const {
    std::cout << "\nComponent Power Breakdown:" << std::endl;
    if (!config_.clock_network)   // 1.12.18
        std::cout << "  (clock distribution is NOT priced: power.models.clock_network: false, user option)" << std::endl;

    /* 1.12.18: each component carries its clock network (McPAT logic.h
     * ClockNetwork, the Wattch clock model: D. Brooks, V. Tiwari,
     * M. Martonosi, ISCA 2000), printed as its own line. It is INSIDE the
     * component's figures above it, not an addend. */
    auto print_clock = [this](ComponentType t) {
        const PowerMetrics ck = getClockPower(t);
        if (ck.total_power <= 0.0 && ck.total_dynamic <= 0.0) return;
        auto iu = clock_ungated_w_.find(t);
        /* values as McPAT computed them (no clock arithmetic in PIMID, user
         * rule 2026-10-23); leakage before the power-gating interpolation */
        std::cout << "    of which clock network (McPAT, Wattch model, gated by measured activity): "
                  << ck.runtime_dynamic << " W dynamic, " << ck.total_leakage << " W leakage" << std::endl;
        pimid::debugStream(std::cout) << "      clock network UNGATED dynamic (reference, in no total): "
                  << ((iu != clock_ungated_w_.end()) ? iu->second : 0.0) << " W" << std::endl;
    };
    auto print_component = [this, &print_clock](const std::string& name, const PowerMetrics& power,
                                           ComponentType t) {
        std::cout << "  " << name << ":" << std::endl;
        std::cout << "    Dynamic: " << power.runtime_dynamic << " W" << std::endl;
        std::cout << "    Leakage: " << power.total_leakage << " W" << std::endl;
        std::cout << "    Total: " << power.total_power << " W" << std::endl;
        print_clock(t);
        printComponentTableMark(t);   // (1.14.21) a row with numbers from the component table says so
    };

    /* 1.11.29: report the system the USER DEFINED. The scope is
     * theirs -- host or no host, L3 or no L3, link or no link -- so a
     * component appears only when it was configured. NoC and PCIe were
     * already gated; cores, caches and MCs were not, so a device with no L3
     * printed "L3 Cache: 0 W" as though the model had priced one. Same
     * principle as the E8 rollup: never report a component nobody asked for. */
    /* 1.11.56: these gates were the ONLY place the rule was
     * applied; the system total summed everything. Both now go through
     * componentIsDescribed(), so the breakdown adds up to the total printed
     * beside it. */
    if (componentIsDescribed(ComponentType::CORE))
        print_component("Cores", getComponentPower(ComponentType::CORE), ComponentType::CORE);
    if (componentIsDescribed(ComponentType::L1_CACHE))
        print_component("L1 Caches", getComponentPower(ComponentType::L1_CACHE), ComponentType::L1_CACHE);
    if (componentIsDescribed(ComponentType::L2_CACHE)) {
        /* 1.11.93 (F1): priced as the timing model's shared instances, so
         * this line carries the L2 (a private L2 used to be folded into
         * "Cores" and this line printed 0 W). */
        const int nl2 = pricedL2Instances();
        print_component("L2 Caches (" + std::to_string(nl2) + " x "
                        + std::to_string(config_.l2_size_bytes / 1024) + " KB, shared by "
                        + std::to_string(nl2 > 0 ? std::max(1, config_.num_cores) / nl2 : 0)
                        + " core(s) each)",
                        getComponentPower(ComponentType::L2_CACHE), ComponentType::L2_CACHE);
    }
    if (componentIsDescribed(ComponentType::L3_CACHE))
        print_component("L3 Cache", getComponentPower(ComponentType::L3_CACHE), ComponentType::L3_CACHE);
    if (componentIsDescribed(ComponentType::MEMORY_CONTROLLER))
        print_component("Memory Controllers",
                        getComponentPower(ComponentType::MEMORY_CONTROLLER),
                        ComponentType::MEMORY_CONTROLLER);
    if (componentIsDescribed(ComponentType::NOC)) {
        print_component("NoC", getComponentPower(ComponentType::NOC), ComponentType::NOC);
    }
    /* PIMID 1.12.18 (per-die clock trunk): McPAT's numbers. */
    if (!trunk_dies_.empty()) {
        std::cout << "  Clock trunk (one die-level H-tree per die, McPAT; in no component above, in the total):" << std::endl;
        for (const auto& t : trunk_dies_)
            std::cout << "    " << t.name << " x" << t.count << ": " << t.rt_w << " W dynamic (on " << t.on
                      << " of the cycles; ungated " << t.ungated_w << " W), " << (t.leak_w + t.gate_w)
                      << " W leakage; " << t.leaves << " component tree root(s) per die over " << t.area_mm2
                      << " mm^2 at " << t.node_nm << " nm" << std::endl;
    } else if (config_.clock_network && !config_.clock_die_trunk) {
        std::cout << "  Clock trunk: NOT priced BY USER OPTION (power.models.clock_die_trunk: false)" << std::endl;
    }
    if (componentIsDescribed(ComponentType::PCIE)) {
        print_component("Link controller (" + pcie_stats_.link_type_name + ")",
                        getComponentPower(ComponentType::PCIE), ComponentType::PCIE);
        /* 1.12.18: the ledger split McPAT's UCIe model reports. link.phy is
         * McPAT's own number (bytes x 8 x pJ/bit); link.controller is the
         * rest of the McPAT link component (area, leakage; no dynamic). */
        if (link_readback_.ucie) {
            std::cout << "    link.phy (UCIe analog PHY + digital interface + transaction layer, McPAT, "
                      << (link_readback_.user_pj ? std::string("user value")
                                                 : std::to_string(link_readback_.node_nm) + " nm row")
                      << "): "
                      << link_readback_.phy_w << " W, " << link_readback_.phy_joules
                      << " J at " << link_readback_.analog_pj << " + " << link_readback_.digital_pj
                      << " + " << link_readback_.tl_pj
                      << " = " << link_readback_.ucie_pj_per_bit << " pJ/bit; ";
            if (pimid::debugChecks())
                std::cout << "McPAT controller reference " << link_readback_.ref_ctrl_pj << " pJ/bit (cross-check, not charged); ";
            std::cout << "link.controller dynamic excluded ("
                      << link_readback_.ctrl_dyn_excluded_w << " W not charged); clock "
                      << link_readback_.clock_mhz << " MHz"
                      << (link_readback_.clock_derived ? " (derived in McPAT)" : " (given)")
                      << std::endl;
        }
        std::cout << "    Area:    " << getComponentArea(ComponentType::PCIE)
                  << " mm^2" << std::endl;
    }
}

//=============================================================================
// XML Generation for McPAT
//=============================================================================

std::string McPATWrapper::generateXMLConfig() const {
    std::ostringstream xml;

    /* No instruction cache => the element is described with a resident
     * instruction store instead of a cache hierarchy.
     * 1.11.56: the name is now honest about what it selects.
     * `alu_only` reads like "this is an ALU element", but it is not the ALU
     * SWITCH -- that is `is_alu` (device_profile_ == DEVICE_ALU) below, which
     * selects the DATAPATH sizing. This one keys on l1i_size_bytes and
     * selects the INSTRUCTION SUPPLY description. The two agree on every
     * configuration the fleet ships, but they are independent, and one
     * reachable configuration separates them: cache.l1i.size_kb: 0 with a
     * non-ALU pe_type gives an element whose instruction supply is described
     * as a scratchpad while its register files, buffers and issue width come
     * from the in-order profile rather than from pe_lanes. That is a
     * defensible description of a real machine, so it is not forced into
     * agreement here -- but it is no longer silent (see the warning below). */
    const bool no_icache = (config_.l1i_size_bytes == 0);
    bool alu_only = no_icache;
    /* 1.11.56: the L2 must be gated on the L2's OWN size. This
     * keyed only on l1i, so a config with an instruction cache and
     * cache.l2.enabled: false (l2_size_bytes == 0, reachable from three
     * places in main.cpp) still emitted <param name="L2_config"
     * value="0,64,..."/>. That is not a harmless zero: sharedcache.cc sets
     * interface_ip.cache_sz = 0, array.cc clamps it to 64 against nbanks 8,
     * and io.cc rejects the geometry ("Cache size must >=64") -- the McPAT
     * child throws and the whole run dies with exit code 21. A cache the
     * user switched off is now simply not described, which is the same thing
     * the ALU path has always done. */
    const bool has_l2 = (config_.l2_size_bytes > 0);
    /* 1.11.93 (F1): the L2 the TIMING model built, not one per core. This was
     * `num_cores`, emitted with Private_L2 = 1: every in-order, OOO and simple
     * PE was priced with its own 2 MB L2 folded into "Cores", while the
     * device-scope zsim config builds `caches = cache.l2.count` (default 1)
     * L2s shared by every PE (the in-order reference log: l1d-0..15 -> l2-0,
     * priced as 16 x 2048 KB; PE/core area 165.5 mm^2; "L2 Caches: 0 W").
     * Now McPAT gets pricedL2Instances() shared instances (Private_L2 = 0,
     * homogeneous), each fed its share of the zsim l2 group's accesses, and
     * the "L2 Caches" line carries them. The system-scope per-node writer
     * builds one L2 per core, and its caller says so. */
    int num_l2s = (alu_only || !has_l2) ? 0 : pricedL2Instances();
    bool has_l3 = !alu_only && (config_.l3_size_bytes > 0);
    /* an L3 of S slices is S homogeneous instances, one slice each (config_.l3_size_bytes is the slice) */
    const int num_l3s = has_l3 ? std::max(1, config_.l3_replicated_slices) : 0;
    int num_cache_levels = alu_only ? 0 : (has_l3 ? 3 : (has_l2 ? 2 : 1));

    // Determine number of NoC instances
    // McPAT XML parser uses positional component counting; with 0 NoCs + 0 L2s +
    // 0 L3s the counter never advances past core0, causing MC parse to fail.
    // Always emit at least 1 NoC (with minimal activity) to keep parsing correct.
    int num_nocs = 1;
    if (!noc_levels_.empty()) {
        num_nocs = static_cast<int>(noc_levels_.size());
    } else if (config_.has_noc) {
        num_nocs = 1;
    }

    // Device profile settings
    /* 1.9.37: an out-of-order PROCESSING ELEMENT is out-of-order too.
     * is_ooo gates every speculative structure in the generated description --
     * machine type, reorder buffer, instruction window, renaming, physical
     * register count, load/store ordering, FP issue width, and the reorder and
     * rename activity statistics. Testing only for the host profile meant a
     * device element declared out-of-order was described with NO reorder
     * buffer, NO instruction window and NO renaming, while the timing model
     * simulated all of it. Two halves of one model describing different
     * machines -- the recurring failure of this release train. */
    bool is_ooo = (device_profile_ == DeviceProfile::OOO);
    /* 1.9.36: DEVICE_ALU is no longer emitted as an in-order core.
     *
     * McPAT offers exactly two core models, OOO and Inorder
     * (basic_components.h:88), and both describe a PROCESSOR -- fetch, decode,
     * control. A processing element here is a DATAPATH. Until now the generator
     * branched only on is_ooo, so an ALU element and an in-order core produced
     * BYTE-IDENTICAL input and the element was charged for a branch predictor,
     * caches, address translation and a scheduler it does not have.
     *
     * This does not invent a third McPAT core type -- it cannot -- but it stops
     * describing the element as something it is not, and makes the description
     * parametric from pe_lanes / pe_element_bits / pe_has_fp / pe_imem_bytes.
     *
     * WHAT THIS DOES NOT FIX, and it is the larger term: McPAT's undifferentiated
     * core is a regression on pipeline depth fitted to 90 nm commercial parts
     * (logic.cc:752+; the in-order branch -2.19*log(d)+6.55 crosses zero at 19.9
     * stages). It accounted for roughly 99% of measured element core power at
     * every profile, because a shallow datapath pipeline is evaluated off the
     * low end of that fit where it is largest. Sizing the structures correctly
     * addresses the other ~1%. Removing the lump needs the element composed from
     * McPAT primitives (ArrayST, FunctionalUnit, interconnect), which inherit no
     * undifferentiated term. Recorded in the release notes rather than hidden. */
    const bool is_alu = (device_profile_ == DeviceProfile::DEVICE_ALU);
    /* 1.11.56: the two switches for one concept, said out loud.
     * `no_icache` (above) decides the INSTRUCTION SUPPLY -- resident imem and
     * no caches -- and `is_alu` decides the DATAPATH -- register files,
     * buffers, result buses and issue width sized from pe_lanes. They are set
     * from different inputs (cache.l1i.size_kb vs pe_type) and nothing
     * reconciles them, so a config can describe one machine's front end
     * beside another machine's back end. Only one direction is reachable
     * (l1i 0 on a non-ALU profile; the ALU profile forces all four cache
     * sizes to 0), and it is a legitimate machine, so it is described rather
     * than refused -- but it is stated, once, so nobody reads the resulting
     * XML as an ALU element's. */
    /* 1.11.60: diagOnce() -- see the gate's declaration.
     * This one described a real configuration either way (both switches are
     * set before initialize()), but it shared the latch discipline that made
     * its neighbours lie, so it is moved onto the same gate. */
    if ((no_icache != is_alu) && diagOnce(warned_profile_split_)) {
        std::cerr << "[McPATWrapper] NOTE: instruction supply and datapath are "
                     "described from different switches in this configuration -- "
                     "l1i_size_bytes=" << config_.l1i_size_bytes
                  << " selects a " << (no_icache ? "resident instruction store, "
                                                   "no caches"
                                                 : "cache hierarchy")
                  << ", while the device profile selects the "
                  << (is_alu ? "ALU datapath (sized from pe_lanes)"
                             : "in-order/OOO datapath (register files, buffers "
                               "and issue width from the core profile, NOT from "
                               "pe_lanes)")
                  << ". Both halves are emitted as configured." << std::endl;
    }
    const int  lanes  = (config_.pe_lanes > 0) ? config_.pe_lanes : 1;

    int machine_type = is_ooo ? 0 : 1;
    /* PIMID (1.12.28, x86 for all): every core is priced as an x86 core --
     * the workloads are x86 binaries the timing cores execute (QEMU user mode), in-order alu_core
     * PEs included. McPAT then decodes in two sequencer passes and keeps the x86 prefix decoder
     * (real x86 hardware), and the pipeline latches the micro-opcode (micro_opcode_width). */
    int x86 = 1;
    /* 1.11.93 (F8): the OUT-OF-ORDER structures are zsim OOOCore's, the core
     * the timing side simulates -- the power side described a different,
     * larger machine (ROB 192, window 64, depth 19):
     *   ROB 128 entries          external/zsim/src/ooo_core.h:469
     *                            (ReorderBuffer<128, 4> rob)
     *   instruction window 36    external/zsim/src/ooo_core.h:468
     *                            (WindowStructure<1024, 36> insWindow)
     *   load / store queues 32   external/zsim/src/ooo_core.h:458-459
     *                            (ReorderBuffer<32, 4> loadQueue/storeQueue)
     *   issue width 4            external/zsim/src/ooo_core.cpp:56
     *                            (ISSUES_PER_CYCLE; effectiveIssueWidth())
     *   pipeline depth           from the caller (main.cpp: the zsim stage
     *                            constants, ooo_core.cpp:49-52)
     * zsim does NOT define, and these stay McPAT-side values, said so:
     *   FP instruction window 32 -- zsim's 36-entry window is UNIFIED (one
     *     window for every uop class); McPAT's OOO model always builds a
     *     separate FP issue queue and needs a size. 32 is McPAT's Penryn
     *     reference (ProcessorDescriptionFiles/Penryn.xml:90).
     *   physical registers 180 (int and fp) -- zsim models register
     *     dependences through an architectural scoreboard (regScoreboard,
     *     ooo_core.h:440) and has no physical register file or rename
     *     table. 180 is this wrapper's long-standing value; it is NOT in
     *     any of the fork's reference XMLs (Xeon.xml:98 and Penryn.xml:99
     *     give 256, Alpha21364.xml:97 gives 80), so it is an unsourced
     *     stand-in, kept rather than re-chosen here. */
    int rob_size = is_ooo ? config_.rob_entries : 0;
    int inst_window_size = is_ooo ? config_.window_entries : 0;
    int fp_inst_window_size = is_ooo ? 32 : 0;
    int phy_regs_irf = is_ooo ? 180 : 32;
    int phy_regs_frf = is_ooo ? 180 : 32;
    int rename_scheme = is_ooo ? 0 : 0;  // RAT-based for both
    const char* lsu_order = is_ooo ? "OOO" : "inorder";
    /* 1.11.93 (F8): the caller's depth on every profile (it used to be forced
     * to 19 for OOO, which also silently ignored a pipeline_depth override). */
    int pipeline_depth = config_.pipeline_depth;
    int issue_width = effectiveIssueWidth();
    // FP issue width: McPAT never defaults fp_issue_width, so it MUST be emitted
    // for the OOO profile or the FPIssueQueue array is built with zero ports and
    // CACTI aborts ("Must have at least one port", exit 21). 2 matches McPAT's
    // own 4-wide x86 OOO references (Xeon, Penryn). Emitted only for is_ooo so
    // the inorder/ALU device XML stays byte-identical (those profiles never
    // build the FP issue queue, so they neither need nor previously emitted it).
    int fp_issue_width = is_ooo ? 2 : 0;
    int store_buffer = is_ooo ? config_.store_buffer_entries : 4;
    int load_buffer = is_ooo ? config_.load_buffer_entries : 4;
    int num_alus = config_.num_alus;
    int num_muls = config_.num_muls;
    int num_fpus = config_.num_fpus;
    if (is_alu) {
        /* A datapath: a register file, arithmetic units, a result bus and an
         * instruction store. No speculation, no dynamic scheduling, no caches.
         * Register file scales with lanes -- for a wide element the file and the
         * result bus dominate, which is why real parts share one compute unit
         * between banks rather than widening indefinitely. */
        phy_regs_irf   = 8 * lanes;
        const bool has_fpu_here = config_.pe_has_fp && (config_.num_fpus != 0);
        phy_regs_frf   = has_fpu_here ? (8 * lanes) : 1;  // 0 aborts CACTI
        issue_width    = lanes;   // == effectiveIssueWidth() on this profile
        /* 1.11.57 (latent C029): `fp_issue_width = has_fpu_here ? lanes : 0;`
         * used to sit here and is DELETED rather than emitted.
         *
         * What was wrong: it computed a value that had no exit. The parameter
         * is written into the XML only under `if (is_ooo)` a few hundred
         * lines below, and this whole block is the is_alu branch, where
         * is_ooo is false by construction. So the assignment ran, produced
         * `lanes`, and the variable was then re-read only by an emission that
         * cannot happen -- dead work wearing the shape of configuration.
         *
         * Why it was invisible: the value could not reach McPAT, so no number
         * moved. The trap was for the next reader: a live-looking assignment
         * next to issue_width invites "we compute this, why not emit it", and
         * emitting it would NOT be neutral. ParseXML would set
         * fp_issue_width, core.cc:4313-4314 would copy it into
         * coredynp.fp_issueW and fp_decodeW, and those size the FP issue
         * queue and the FP rename structures -- which the in-order machine
         * type does not build. The profiles that skip the emission are
         * exactly the profiles that have nothing to size with it.
         *
         * Deleted, not emitted, for that reason. fp_issue_width keeps its
         * is_ooo initialiser of 0 through this branch, so the generated XML
         * is byte-identical. The element's FP capability is already carried
         * where it belongs: num_fpus and phy_regs_frf, both set just below
         * from the same has_fpu_here. */
        store_buffer   = 1;      // request issue only; no queueing, no cache
        load_buffer    = 1;
        lsu_order      = "inorder";
        /* 1.9.32: arithmetic composed from the datapath instead of inherited.
         * The element previously declared one integer ALU, no multiplier and NO
         * FLOATING-POINT UNIT AT ALL -- while the timing model ran stream_triad,
         * gemv and stencil_2d on it, every one of them FP32. The two halves were
         * describing different machines again: the timing side retired
         * single-cycle floating-point operations on hardware the power side said
         * did not exist, so their energy was never charged.
         *
         * One of each unit per lane is what makes a lane a lane: a lane that
         * cannot multiply or cannot do floating point stalls on the kernels we
         * run, and the timing model charges no such stall. The multiplier is not
         * optional for the same reason -- gemv and stencil are multiply-
         * accumulate in their inner loop.
         *
         * pe_has_fp exists because an integer-only element is a real design
         * point (histogram and bfs are INT32 throughout); it is a configuration
         * choice, not a default. */
        num_alus = lanes;
        num_muls = lanes;
        /* 1.11.53 (completing it): the ALU branch OVERWRITES the
         * FPU count, so a zero the caller already resolved was discarded and
         * re-derived from pe_has_fp. Those two flags are set from different
         * places -- main.cpp zeroes num_fpus from the NODE's floating_point
         * while pe_has_fp arrives from the pim.pe block -- so an FPU-less
         * element could emit `lanes` FPUs here while the soft-float fold
         * (which gates on config_.num_fpus == 0) ALSO charged its FP ops as
         * integer work: energy for hardware the element does not have, twice.
         * An explicit zero from the caller now wins; pe_has_fp only decides
         * the count when the caller left it unresolved. */
        const bool caller_removed_fpu = (config_.num_fpus == 0);
        num_fpus = (config_.pe_has_fp && !caller_removed_fpu) ? lanes : 0;
    }

    xml << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    xml << "<component id=\"root\" name=\"root\">\n";

    // System parameters
    xml << "  <component id=\"system\" name=\"system\">\n";
    xml << "    <param name=\"number_of_cores\" value=\"" << config_.num_cores << "\"/>\n";
    xml << "    <param name=\"number_of_L1Directories\" value=\"0\"/>\n";
    xml << "    <param name=\"number_of_L2Directories\" value=\"0\"/>\n";
    xml << "    <param name=\"number_of_L2s\" value=\"" << num_l2s << "\"/>\n";
    /* 1.11.56: Private_L2 must follow num_l2s, not alu_only --
     * processor.cc:74 errors out when Private_L2 is set and numCore !=
     * numL2, which is exactly the state an l1i-present/L2-absent config
     * reached once num_l2s stopped being num_cores.
     * 1.11.93 (F1): always 0. McPAT then prices the L2s as system-level
     * shared caches (processor.cc:133-160) -- which is what a shared L2 is,
     * and a per-core one priced this way costs the same while showing on its
     * own line instead of inside "Cores". */
    xml << "    <param name=\"Private_L2\" value=\"0\"/>\n";
    xml << "    <param name=\"number_of_L3s\" value=\"" << num_l3s << "\"/>\n";
    xml << "    <param name=\"number_of_NoCs\" value=\"" << num_nocs << "\"/>\n";
    xml << "    <param name=\"homogeneous_cores\" value=\"1\"/>\n";
    xml << "    <param name=\"homogeneous_L2s\" value=\"" << (num_l2s > 0 ? 1 : 0) << "\"/>\n";
    xml << "    <param name=\"homogeneous_L1Directories\" value=\"0\"/>\n";
    xml << "    <param name=\"homogeneous_L2Directories\" value=\"0\"/>\n";
    xml << "    <param name=\"homogeneous_L3s\" value=\"" << (num_l3s > 0 ? 1 : 0) << "\"/>\n";
    xml << "    <param name=\"homogeneous_ccs\" value=\"1\"/>\n";
    xml << "    <param name=\"homogeneous_NoCs\" value=\"" << (num_nocs == 1 ? 1 : 0) << "\"/>\n";
    xml << "    <param name=\"core_tech_node\" value=\"" << config_.tech_node_nm << "\"/>\n";
    xml << "    <param name=\"target_core_clockrate\" value=\"" << static_cast<int>(config_.core_clock_mhz) << "\"/>\n";
    xml << "    <param name=\"temperature\" value=\"" << config_.temperature_k << "\"/>\n";
    xml << "    <param name=\"number_cache_levels\" value=\"" << num_cache_levels << "\"/>\n";
    xml << "    <param name=\"interconnect_projection_type\" value=\"" << config_.interconnect_projection_type << "\"/>\n";
    /* 1.11.3 gate-0 verdict: device_type=4 (comm-dram) as a GLOBAL device is
     * rejected by CACTI itself -- UCA asserts power.readOp.dynamic > 0 because
     * the retention-grade device (Vth 1.0 > Vdd 0.9) only functions inside the
     * DRAM-array machinery where wordline boost exists. General logic cannot
     * be priced in that device by these tools; the factor harness below is
     * therefore the mechanism, not an interim. */
    xml << "    <param name=\"device_type\" value=\"" << config_.device_type << "\"/>\n";
    xml << "    <param name=\"longer_channel_device\" value=\"" << config_.longer_channel_device << "\"/>\n";
    /* 1.9.32: reference class, emitted explicitly instead of inherited.
     * McPAT defaults Embedded to false, i.e. "this die belongs to the server
     * population". Nothing ever overrode it, so a processing element was priced
     * against Niagara/Merom/Opteron die measurements: a five-stage element drew
     * an undifferentiated-core term of about three square millimetres at the
     * fit's 90 nm base, which is larger than everything the description
     * actually names by orders of magnitude and which supplied nearly all of
     * the element's power -- all of it leakage, since that term has no dynamic
     * component at all.
     *
     * Device scope now selects the embedded population. That is not a discount
     * applied to make a number smaller; it is the other of the two populations
     * McPAT was calibrated against, and it is the one a memory-die element
     * belongs to. It changes three things together, which is why it has to be
     * one flag rather than three edits: the undifferentiated term switches to
     * Sandia's parametrized-processor fit, the functional units switch to ARM
     * areas and per-access energies, and the wires switch from top-level global
     * to the local/semi-global stack an on-die element would actually use.
     *
     * Host scope stays on the server population, because the host is a server
     * part. */
    xml << "    <param name=\"Embedded\" value=\"" << (config_.device_scope ? 1 : 0) << "\"/>\n";
    xml << "    <param name=\"pimid_clock_network\" value=\"" << (config_.clock_network ? 1 : 0) << "\"/>\n";   // 1.12.18
    /* 1.12.18: the switches only;
     * the models are the fork's (logic.cc FunctionalUnit). */
    xml << "    <param name=\"pimid_layout_energy_overhead\" value=\"" << (config_.layout_energy_overhead ? 1 : 0) << "\"/>\n";   // 1.12.18
    xml << "    <param name=\"pimid_fu_base_energy\" value=\"" << (config_.fu_base_energy ? 1 : 0) << "\"/>\n";
    xml << "    <param name=\"pimid_fpu_published\" value=\"" << (config_.fpu_published ? 1 : 0) << "\"/>\n";
    /* PIMID 1.12.18: switches and
     * MEASURED residencies only; the models are the fork's (logic.cc
     * FunctionalUnit, logic.h ClockNetwork). pimid_clock_pg_*: the measured
     * power-gated residency of each component class the described design
     * gates (pg flags), 0 otherwise -- the only thing that stops the global
     * part of a clock tree. */
    xml << "    <param name=\"pimid_int_alu_published\" value=\"" << (config_.int_alu_published ? 1 : 0) << "\"/>\n";
    xml << "    <param name=\"pimid_fu_area_published\" value=\"" << (config_.fu_area_published ? 1 : 0) << "\"/>\n";   // 1.12.19
    xml << "    <param name=\"pimid_clock_split\" value=\"" << (config_.clock_global_local ? 1 : 0) << "\"/>\n";
    xml << "    <param name=\"pimid_clock_leaf_sinks\" value=\"" << config_.clock_leaf_sinks << "\"/>\n";   /* (1.12.30, F2) */
    /* PIMID 1.12.18 (idle halt, per-die process,
     * per-die clock trunk): switches and STRUCTURE only; the models are the
     * fork's (logic.h ClockNetwork, processor.cc). */
    xml << "    <param name=\"pimid_idle_halt\" value=\"" << (config_.idle_halt ? 1 : 0) << "\"/>\n";
    xml << "    <param name=\"pimid_clock_trunk\" value=\"" << (config_.clock_die_trunk ? 1 : 0) << "\"/>\n";
    xml << "    <param name=\"pimid_logic_die_node\" value=\"" << config_.logic_die_node_nm << "\"/>\n";
    xml << "    <param name=\"pimid_logic_die_device_type\" value=\"" << config_.logic_die_device_type << "\"/>\n";
    xml << "    <param name=\"pimid_dram_die_count\" value=\"" << std::max(1, config_.dram_die_count) << "\"/>\n";
    xml << "    <param name=\"pimid_dram_die_area_mm2\" value=\"" << config_.dram_die_area_mm2 << "\"/>\n";
    xml << "    <param name=\"pimid_logic_die_area_mm2\" value=\"" << config_.logic_die_area_mm2 << "\"/>\n";
    {
        const bool pg_cache = pg_spec_.pg_cache_set ? pg_spec_.pg_cache : pg_spec_.pg_core;
        const double r_sc = pg_spec_.have_shared_cache ? pg_spec_.r_shared_cache : pg_spec_.r_core;
        xml << "    <param name=\"pimid_clock_pg_core\" value=\"" << (pg_spec_.pg_core ? pg_spec_.r_core : 0.0) << "\"/>\n";
        xml << "    <param name=\"pimid_clock_pg_cache\" value=\"" << (pg_cache ? r_sc : 0.0) << "\"/>\n";
        xml << "    <param name=\"pimid_clock_pg_noc\" value=\"" << (pg_spec_.pg_noc ? pg_spec_.r_noc : 0.0) << "\"/>\n";
        xml << "    <param name=\"pimid_clock_pg_mc\" value=\"" << (pg_spec_.pg_mc ? pg_spec_.r_mc : 0.0) << "\"/>\n";
    }
    /* Only ever read inside the embedded undifferentiated-core term, where it
     * decides whether that term exists at all. Kept at 1 so the element still
     * carries clocking and control overhead; 0 would zero it, which is a
     * cheaper answer than the truth. */
    xml << "    <param name=\"opt_clockrate\" value=\"1\"/>\n";
    /* 1.11.51 (N1): the SUBARRAY pitch penalty, emitted for EVERY family --
     * geometry does not care which process the transistors came from. The
     * family block below still emits dram_periph_pitch for the family-1
     * transform; family-0 (SRAM/NVM placements) reads this one. */
    xml << "    <param name=\"core_pitch_factor\" value=\""
        << ((config_.subarray_pitch_factor > 0.0)
                ? config_.subarray_pitch_factor : 1.0) << "\"/>\n";
    /* 1.11.12 (borders rule): the DRAM-periphery family is DESCRIBED to
     * McPAT, which owns the components and applies it internally; the
     * wrapper no longer post-scales results. Scope says which components sit
     * on the memory die: PE cores + their caches + the on-die fabric + the
     * element controllers (subarray..chip placements). Rank/channel and
     * base-die designs keep their logic on a buffer die and stay family 0. */
    if (config_.process_family == 1) {
        double fa, fd, fl;
        /* 1.11.51 (L105): the APPLIED factors now come from the same four
         * inputs main.cpp prints -- logic node, corner baseline device and
         * temperature included -- instead of a table_nm/hp/350K shortcut
         * that silently disagreed with the printed derivation whenever the
         * logic node, corner or temperature was not the default. */
        double fg = 1.0;   // 1.11.54 (E004): gate-leakage ratio, emitted below
        periphFamilyFactorsCfg(config_.dram_periph_table_nm,
                               config_.tech_node_nm, config_.device_type,
                               config_.temperature_k, fa, fd, fl, fg,
                               config_.periphery_leakage_device,   // 1.11.94 (knob)
                               config_.dram_periph_device);        // PIMID 1.12.18 (per-die process)
        double pitch = (config_.subarray_pitch_factor > 0.0)
                           ? config_.subarray_pitch_factor : 1.0;
        xml << "    <param name=\"dram_periph_family\" value=\"1\"/>\n";
        /* 1.11.34 (E11): fa and PITCH are emitted SEPARATELY. They were
         * multiplied into one scalar, so wherever the area factor went the
         * pitch penalty went too -- onto the caches and the memory controller.
         * Those are OFF-PITCH circuits: per Vogelsang (MICRO 2010) the on-pitch
         * circuitry is the sense-amp stripes and local wordline drivers, laid
         * out on the array's bitline pitch, while a cache or MC sits further
         * out and is limited by wiring. Only the PE core abuts the array. */
        xml << "    <param name=\"dram_periph_area\" value=\"" << fa << "\"/>\n";
        xml << "    <param name=\"dram_periph_pitch\" value=\"" << pitch << "\"/>\n";
        xml << "    <param name=\"dram_periph_dyn\" value=\"" << fd << "\"/>\n";
        xml << "    <param name=\"dram_periph_leak\" value=\"" << fl << "\"/>\n";
        /* 1.11.54: gate leakage is oxide tunnelling and gets its
         * OWN ratio from the I_g_on_n rows, instead of borrowing the
         * subthreshold ratio above. */
        xml << "    <param name=\"dram_periph_gate_leak\" value=\"" << fg << "\"/>\n";
        if (fg == fl)
            std::cout << "  [tech] gate-leakage ratio" << pimid::provLabel(" UNSOURCED") << ": CACTI has no "
                         "I_g_on_n data for the DRAM device columns (0 at 22, "
                         "32 and 45 nm), so the subthreshold ratio " << fl
                      << " stands in -- same direction (high-Vt AND thick-oxide"
                         " both collapse leakage)" << pimid::provLabel(", unsourced magnitude") << "."
                      << std::endl;
        /* 1.11.34 (E10): the scope mask is GONE. It was emitted as the
         * literal 15 -- every bit, always -- with no configuration surface, so
         * it had one reachable value and its bit structure implied a
         * selectability that did not exist.
         * The LINK CONTROLLER stays untransformed for a stated reason rather
         * than a missing mask bit: our placement ladder maps LOGIC_DIE (the
         * HBM base die) to family 0, and an HBM device reaches its host
         * THROUGH that base die; for DDR-class parts the controller is
         * host-side. Either way it is logic silicon.
         *
         * 1.11.50 (L80, closing the audit finding): the same reason covers
         * the remaining family, stated per class rather than left implied.
         * A channel-centric LPDDR/GDDR PIM module reaches the host link
         * through an interface/buffer chip (there is no host-socket LPDDR
         * or GDDR link; the SerDes endpoint is standard-logic SerDes IP
         * either way) -- so the device end of the co-sim link is logic
         * silicon at EVERY family placement, and adding it to the rebuilt
         * totals untransformed is the correct pricing, not an omission. */
    }
    /* 1.11.8: sys.power_gating enables McPAT/CACTI's sleep-transistor
     * model so per-component power_gated_leakage endpoints are computed.
     * Emitted only when the described design gates SOMETHING -- all-false
     * keeps the XML byte-identical to 1.11.7. */
    xml << "    <param name=\"power_gating\" value=\""
        << ((pg_spec_.pg_core || pg_spec_.pg_noc || pg_spec_.pg_mc) ? 1 : 0)
        << "\"/>\n";
    /* 1.9.32: datapath width. McPAT reads machine_bits ONLY to size the
     * datapath -- the integer and floating-point register widths, the load/store
     * queue entries, and the integer, multiply and floating-point bypass buses.
     * It has nothing to do with the address widths, which are emitted
     * separately below.
     *
     * A 64 was emitted for every scope, so a 32-bit processing element carried
     * 64-bit registers and 64-bit result buses. Device scope now states the
     * element's own width; host scope stays 64, which the host is. */
    int machine_bits = config_.device_scope ? config_.pe_element_bits : 64;
    /* McPAT quantises the datapath to 32-bit granularity (it computes
     * ceil(bits/32)*32 internally), so a narrower element -- an 8- or 16-bit
     * bit-serial datapath, which is a real in-memory design point the TIMING
     * model already supports via operand_width -- is priced as 32-bit. Say so
     * once rather than let the two halves quietly disagree about how wide the
     * element is; refusing would remove a capability the timing side has. */
    /* 1.11.60: diagOnce(). */
    if (config_.device_scope && machine_bits < 32 &&
        diagOnce(warned_narrow_datapath_)) {
        std::cerr << "[power] WARNING: operand_width=" << machine_bits
                  << " is narrower than the power model's 32-bit granularity; "
                  << "the datapath is priced as 32-bit while the timing model "
                  << "charges " << machine_bits << " bits. Register files, "
                  << "queues and result buses are therefore OVERSTATED for this "
                  << "element.\n";
    }
    xml << "    <param name=\"machine_bits\" value=\"" << machine_bits << "\"/>\n";
    xml << "    <param name=\"virtual_address_width\" value=\"48\"/>\n";
    xml << "    <param name=\"physical_address_width\" value=\"" << kPhysicalAddressWidth << "\"/>\n";
    xml << "    <param name=\"virtual_memory_page_size\" value=\"4096\"/>\n";

    /* 1.11.57 (latent C035): IDLE CYCLES, COMPUTED ONCE AND UNABLE TO WRAP.
     *
     * WHAT WAS WRONG. Both emission sites (here and the per-core stat block
     * below) wrote `total_cycles_ - busy_cycles_` directly. Both operands are
     * uint64_t, they have independent setters -- setTotalCycles() and
     * setBusyCycles() -- and nothing in this class or its callers enforces an
     * ordering between them. busy > total is therefore representable, and the
     * subtraction does not go negative in unsigned arithmetic: it wraps. A
     * one-cycle inversion emits 18446744073709551615 idle cycles; a
     * ten-thousand-cycle one emits 18446744073709541616. Downstream of that,
     * McPAT's XML_Parse reads the per-core stat with atof() into
     * sys.core[i].idle_cycles and core.cc copies it to coredynp.idle_cycles
     * (:4348) -- in this fork nothing then reads it, and the SYSTEM-level
     * idle_cycles this line emits is not parsed at all. So the wrap would
     * today land in the archived XML rather than in a power number: an input
     * record claiming 1.8e19 idle cycles on a run of a few million, which
     * discredits the archive and would become a real power error the moment
     * any consumer -- a newer McPAT, or a PIMID-side reader -- started using
     * the stat. That is exactly the inheritance this fix prevents.
     *
     * WHY IT WAS INVISIBLE. Every reachable caller in main.cpp passes the
     * SAME value to both setters, so the difference is exactly 0 in every run
     * this tree has produced. The one asymmetric caller lives in
     * power_model_manager.cpp, which sets total cycles and never sets busy
     * cycles at all, and that class is never instantiated. The defect becomes
     * live the moment a caller aggregates busy cycles across cores while
     * reporting wall-clock cycles -- the natural thing to do for a multi-PE
     * device -- because then busy legitimately exceeds total.
     *
     * THE FIX clamps at zero and SAYS SO once, rather than clamping quietly:
     * busy > total is not a rounding artefact, it means the two counters were
     * measured against different populations or different clocks, and the
     * caller needs to know that its inputs disagree. Zero is the right
     * clamped value -- a fully busy core has no idle cycles -- but it is a
     * consequence of the inconsistency, not a measurement of it. */
    /* 1.11.93 (F3): busy cycles are derived here (pricedPipelineDuty(): the
     * mean over the cores of min(window, instructions / peak IPC)), so they
     * cannot exceed the window and the idle subtraction cannot wrap; the
     * 1.11.57 clamp-and-warn for a caller-supplied busy > total has nothing
     * left to guard and is removed with setBusyCycles(). */
    const uint64_t busy_cycles = static_cast<uint64_t>(
        std::llround(pricedPipelineDuty() * static_cast<double>(total_cycles_)));
    const uint64_t idle_cycles =
        (total_cycles_ > busy_cycles) ? total_cycles_ - busy_cycles : 0;

    // System statistics
    xml << "    <stat name=\"total_cycles\" value=\"" << total_cycles_ << "\"/>\n";
    xml << "    <stat name=\"idle_cycles\" value=\"" << idle_cycles << "\"/>\n";
    xml << "    <stat name=\"busy_cycles\" value=\"" << busy_cycles << "\"/>\n";

    // Core component -- homogeneous_cores=1 means emit exactly ONE core template
    for (int i = 0; i < 1; i++) {
        xml << "    <component id=\"system.core" << i << "\" name=\"core" << i << "\">\n";
        xml << "      <param name=\"clock_rate\" value=\"" << static_cast<int>(config_.core_clock_mhz) << "\"/>\n";
        xml << "      <param name=\"vdd\" value=\"0\"/>\n";
        xml << "      <param name=\"power_gating_vcc\" value=\"-1\"/>\n";
        xml << "      <param name=\"opt_local\" value=\"0\"/>\n";
        xml << "      <param name=\"instruction_length\" value=\"32\"/>\n";
        xml << "      <param name=\"opcode_width\" value=\"7\"/>\n";
        xml << "      <param name=\"x86\" value=\"" << x86 << "\"/>\n";
        xml << "      <param name=\"micro_opcode_width\" value=\"8\"/>\n";
        xml << "      <param name=\"machine_type\" value=\"" << machine_type << "\"/>\n";
        xml << "      <param name=\"number_hardware_threads\" value=\"" << config_.number_hardware_threads << "\"/>\n";
        xml << "      <param name=\"fetch_width\" value=\"" << issue_width << "\"/>\n";
        xml << "      <param name=\"number_instruction_fetch_ports\" value=\"1\"/>\n";
        /* 1.12.18: the scratchpad's DMA engine (line buffer, counter
         * registers, one adder -- the fork builds it from McPAT's models). */
        if (alu_only && config_.pe_spm_bytes > 0 && config_.pe_spm_dma)
            xml << "      <param name=\"pimid_dma_engine\" value=\"" << config_.cache_line_bytes << "\"/>\n";
        xml << "      <param name=\"decode_width\" value=\"" << issue_width << "\"/>\n";
        xml << "      <param name=\"issue_width\" value=\"" << issue_width << "\"/>\n";
        xml << "      <param name=\"peak_issue_width\" value=\"" << issue_width << "\"/>\n";
        if (is_ooo) {
            xml << "      <param name=\"fp_issue_width\" value=\"" << fp_issue_width << "\"/>\n";
        }
        /* 1.11.97: the timing core's retire width from the core
         * record (SystemConfig::commit_width); -1 = the issue width above
         * (in_order retires what it issues; ALU/null are not described
         * by the record). Was commit_width = issue_width unconditionally. */
        const int commit_width = (config_.commit_width > 0) ? config_.commit_width : issue_width;
        xml << "      <param name=\"commit_width\" value=\"" << commit_width << "\"/>\n";
        xml << "      <param name=\"pipelines_per_core\" value=\"1,1\"/>\n";
        xml << "      <param name=\"pipeline_depth\" value=\"" << pipeline_depth << ","
            << pipeline_depth << "\"/>\n";
        xml << "      <param name=\"ALU_per_core\" value=\"" << num_alus << "\"/>\n";
        xml << "      <param name=\"MUL_per_core\" value=\"" << num_muls << "\"/>\n";
        xml << "      <param name=\"FPU_per_core\" value=\"" << num_fpus << "\"/>\n";
        xml << "      <param name=\"instruction_buffer_size\" value=\"32\"/>\n";
        /* 1.12.18: the instruction-holding
         * front-end buffer of the TIMING core, in instructions (STRUCTURE
         * only -- the fork sizes the array from it, core.cc InstFetchU):
         *   OOO: 28 = zsim OOOCore's decode->issue queue, CycleQueue<28>
         *     uopQueue ("models issue queue", external/zsim/src/ooo_core.h:529),
         *     the only front-end buffer the OOO timing model has (fetch is
         *     modelled as 16 B/cycle accesses straight into decode).
         *   in-order: one issue group (issue_width instructions). InOrderCore
         *     fetches a block through the L1I and issues up to issueWidth
         *     uops per cycle, stopping at the first that cannot issue
         *     (in_order_core.h header): no queue beyond the group in flight.
         *   ALU element (alu_core): 1. ALUCore has no fetch stage or buffer
         *     at all -- it charges instrs x compute_factor cycles per block
         *     (alu_core.cpp ALUCore::bbl) -- so the only instruction holder
         *     it implies is the one-entry fetch register of the instruction
         *     being executed.
         * The 32 above stays for power.models.frontend_from_timing: false. */
        if (config_.frontend_from_timing) {
            const int ib_entries = is_ooo ? 28 : (is_alu ? 1 : issue_width);
            xml << "      <param name=\"pimid_ib_entries\" value=\"" << ib_entries << "\"/>\n";
        }
        xml << "      <param name=\"decoded_stream_buffer_size\" value=\"16\"/>\n";
        xml << "      <param name=\"instruction_window_scheme\" value=\"0\"/>\n";
        xml << "      <param name=\"instruction_window_size\" value=\"" << inst_window_size << "\"/>\n";
        xml << "      <param name=\"fp_instruction_window_size\" value=\"" << fp_inst_window_size << "\"/>\n";
        xml << "      <param name=\"ROB_size\" value=\"" << rob_size << "\"/>\n";
        xml << "      <param name=\"archi_Regs_IRF_size\" value=\"" << config_.arch_int_regs << "\"/>\n";   // 1.11.94
        xml << "      <param name=\"archi_Regs_FRF_size\" value=\"" << config_.arch_fp_regs << "\"/>\n";
        xml << "      <param name=\"phy_Regs_IRF_size\" value=\"" << phy_regs_irf << "\"/>\n";
        xml << "      <param name=\"phy_Regs_FRF_size\" value=\"" << phy_regs_frf << "\"/>\n";
        xml << "      <param name=\"rename_scheme\" value=\"" << rename_scheme << "\"/>\n";
        xml << "      <param name=\"register_windows_size\" value=\"0\"/>\n";
        xml << "      <param name=\"LSU_order\" value=\"" << lsu_order << "\"/>\n";
        xml << "      <param name=\"store_buffer_size\" value=\"" << store_buffer << "\"/>\n";
        xml << "      <param name=\"load_buffer_size\" value=\"" << load_buffer << "\"/>\n";
        xml << "      <param name=\"memory_ports\" value=\"1\"/>\n";
        /* 1.11.93 (F6): the branch predictor the TIMING core runs. Nothing
         * was emitted before, so prediction_width parsed as 0 (core.cc:4312)
         * and McPAT built no BTB, no predictor and no RAS (core.cc:236), while
         * zsim's in-order and OOO cores ran all three -- and RAS_size = 16,
         * function_calls = inst/100 and a 1% mispredict stand-in fed nothing.
         * zsim OOOCore and InOrderCore run the SAME structures:
         *   direction: BranchPredictorPAg<11, 18, 14> (ooo_core.h:477,
         *     in_order_core.h:165; class at ooo_core.h:49-68): 2^11 = 2048
         *     per-address history registers of 18 bits, indexing ONE pattern
         *     table of 2^14 = 16384 two-bit counters (uint8_t, values 0..3;
         *     weak-not-taken 1, taken > 1). No global history, no chooser.
         *   targets: IndirectPredictor<9, 16> (ooo_core.h:548,
         *     in_order_core.h:177; class at ooo_core.h:122-159): a
         *     direct-mapped, PC-tagged BTB of 2^9 = 512 entries, each holding
         *     one 8-byte target, and a 16-entry return-address stack.
         *   one prediction per basic block (the core predicts the branch that
         *     ends the BBL: ooo_core.cpp:560-561), so prediction_width = 1.
         * McPAT's predictor is the Alpha-21264 tournament; the fork (1.11.93)
         * builds a two-level local predictor with NO global table and NO
         * chooser when their entry counts are 0, and sizes the pattern table
         * with its own local_predictor_l2_entries. ALU and null cores, and an
         * in-order core with branch predictor none (1.12.1), run no
         * predictor: prediction_width 0, nothing built. */
        const bool has_bp = config_.has_branch_predictor && !is_alu;
        xml << "      <param name=\"prediction_width\" value=\"" << (has_bp ? 1 : 0) << "\"/>\n";
        xml << "      <param name=\"RAS_size\" value=\"" << (has_bp ? 16 : 0) << "\"/>\n";

        // Core statistics
        /* 1.11.93 (F2): ALL-CORE TOTALS, as McPAT's homogeneous-core
         * convention requires. processor.cc:114 multiplies a homogeneous
         * core's leakage and area by the core count but NOT its runtime
         * dynamic (set_pppm(..., 1/executionTime, numCore, numCore, numCore)),
         * core.cc:3969-4039 charge the pipeline over total_cycles x
         * number_of_cores, and McPAT's own Niagara1.xml gives its 8 cores
         * 800,000 instructions in 100,000 cycles. This block divided every
         * activity statistic by num_cores, so the activity term of core
         * dynamic power was num_cores times low (the HBM3 16-PE reference:
         * ONE core's block sum 0.00959933 W = the 16-core total 0.00960278 W).
         * Every core statistic below -- instructions, mix, loads/stores,
         * branches, register files, result buses, units, L1s -- is now the
         * sum over the cores. The L2 is per INSTANCE (see there). */
        uint64_t inst_all = total_instructions_;
        /* 1.11.93 (F3): runtime IPC / peak IPC, derived per core -- see
         * pricedPipelineDuty(). It was busy/total with busy = total. */
        const double pipeline_duty_cycle = pricedPipelineDuty();

        xml << "      <stat name=\"total_instructions\" value=\"" << inst_all << "\"/>\n";
        /* 1.9.28: prefer MEASURED activity.
         *
         * 1.9.33: the branch count is now the simulator's OWN branch counter,
         * not the basic-block count. 1.9.28 used bbls on the reasoning that a
         * BBL terminates at a control transfer -- true for a real
         * multi-instruction basic block, but on this QEMU-fed decode path a BBL
         * averages ~1.09 instructions, so bbls ~= instrs and the "measured"
         * branch rate came out at 91.5%. The in-order core always exported a
         * real `branches` counter; the OOO core ran a predictor but exported
         * only its MISSES, so 1.9.33 added the total there too. Both cores now
         * report it, and both report it ROI-windowed like instrs.
         * The integer/floating split is still an assumption (zsim does not
         * classify retired ops), but it is now applied to the NON-branch
         * remainder instead of to the whole stream, so a branch-heavy workload
         * is no longer forced to the same mix as a floating-point one.
         *
         * 1.9.29 CORRECTION -- 1.9.28 SHIPPED THIS WITHOUT CHECKING THE BASES.
         * The activity counters and the instruction count are NOT on the same
         * base. Measured on a co-simulation dump: instrs 52,093 against uops
         * 4,247,062, bbls 649,332 and branches 580,744 -- every activity counter
         * is 10-80x the instruction count it is supposed to be a fraction of.
         * The consequence was a degenerate mix: the co-simulation host was
         * described to the power model as 91.5% branches, and the device-scope
         * path (added in 1.9.29) hit the clamp below and was described as 100%
         * branches with zero integer and zero floating-point operations. That is
         * worse than the fixed fractions it replaced -- 1.9.28 exchanged an
         * invented-but-plausible mix for a measured-but-impossible one, and the
         * A/B did not catch it because a degenerate mix barely moves the total.
         *
         * WHY THIS IS A GATE AND NOT A CORRECTION: scaling counters on
         * different bases by a factor chosen to make the ratio look right
         * would be exactly the class of invented constant this release train
         * exists to remove. So the measured set is used ONLY when it is
         * self-consistent, and otherwise the stand-in fractions are used and
         * the output says so.
         *
         * 1.11.42 STATUS (closure): the base mismatch described
         * above is HISTORICAL -- it does not reproduce on current binaries.
         * The per-node activity split gives each node counters on its own
         * base (co-sim host measures instrs=10 against uops=11, consistent),
         * and across 75 recent gate-run logs the rejection path is never
         * taken: every run prints "instruction mix COUNTED". Both co-sim
         * nodes count from their own real decoded traces (device:
         * 3830+1707+1147 per core x 8 = 53,472 of 53,479 retired). The
         * fractions below survive only as a warned last resort for a future
         * counter regression -- and they are UNSOURCED stand-ins, not
         * "documented": the only documentation was PIMID citing itself, and
         * changelog 1.11.10 already measured the 87.5%-integer assumption
         * wrong on FP workloads. */
        const bool meas_self_consistent =
            (meas_branches_ > 0) &&
            /* branches cannot exceed instructions retired */
            (meas_branches_ <= inst_all) &&
            /* every instruction decodes to at least one micro-op */
            (meas_uops_ == 0 ||
             meas_uops_ >= inst_all);

        uint64_t br_all = meas_self_consistent
            ? meas_branches_
            : inst_all * 10 / 100;   // UNSOURCED stand-in (see E22 note)
        /* 1.11.60: diagOnce(). meas_branches_ is 0 at
         * initialize(), so this condition was false on the only pass that
         * could speak. */
        if (!meas_self_consistent && meas_branches_ > 0 &&
            diagOnce(warned_mix_)) {
            std::cout << "  [Activity] WARNING: measured instruction mix rejected as "
                         "inconsistent (instrs=" << inst_all
                      << " branches=" << (meas_branches_)
                      << " uops=" << (meas_uops_)
                      << ", all cores); using documented fractions instead. The counters are "
                         "on different bases -- see mcpat_wrapper.cpp." << std::endl;
        }
        if (br_all > inst_all) br_all = inst_all;
        uint64_t nonbr = inst_all - br_all;
        uint64_t int_all = nonbr * 875 / 1000;   // 87.5% of non-branch
        uint64_t fp_all  = nonbr - int_all;
        /* 1.11.10: use the COUNTED mix when the decoder produced one.
         * The 87.5/12.5 split above was a documented stand-in for exactly this
         * measurement; it stays as the fallback for core models that never
         * decode. int carries mul/div (McPAT has no separate integer-multiply
         * stat at this level; the FU it drives is the same execution unit). */
        bool mix_measured = (meas_int_ + meas_fp_ + meas_mul_) > 0;
        if (mix_measured) {
            uint64_t mi = (meas_int_ + meas_mul_);
            uint64_t mf = meas_fp_;
            /* 1.11.15 (audit): when the census is measured, its BRANCH class
             * replaces the core counter -- the decoder classifies ALL control
             * transfers (call/ret/jmp/indirect) while the core counter is
             * conditional-only, and the difference was silently priced at
             * zero execution energy. With census branches the classes sum to
             * the census total by construction, so the check becomes
             * SYMMETRIC: any deficit against retired instructions is printed,
             * and a deficit above 5% rejects the measurement.
             *
             * 1.11.16 (verification audit): the value logic is now independent
             * of the print-once latch, and every fallback is a REAL fallback.
             * The 1.11.15 shape had three defects: (1) the reject branch
             * zeroed mi/mf and then flowed into the assignment below -- the
             * XML carried a 0-int/0-fp/100%-branch mix, the exact 1.9.28
             * degeneracy this guard exists to prevent; (2) the <=5% residual
             * correction sat INSIDE the !warned_mix_ guard, so the number
             * depended on whether a message had been printed (and the child's
             * regenerated XML could differ from the parent's); (3) fallbacks
             * kept int/fp from the PRE-census nonbr while branch kept the
             * census value, so the classes no longer summed to retirement. */
            uint64_t pre_br = br_all, pre_int = int_all, pre_fp = fp_all;
            if (meas_mix_br_ > 0) {
                br_all = meas_mix_br_;
                if (br_all > inst_all) br_all = inst_all;
                nonbr = inst_all - br_all;
                int_all = nonbr * 875 / 1000;   // fraction fallback, census-branch base
                fp_all  = nonbr - int_all;
            }
            bool census_ok = true;
            uint64_t classified = mi + mf + br_all;
            if (classified < inst_all) {
                uint64_t deficit = inst_all - classified;
                if (deficit * 20 > inst_all) {   // >5%: reject the census
                    census_ok = false;
                    if (diagOnce(warned_mix_)) {   // 1.11.60 (C006)
                        std::cout << "  [Activity] measured mix rejected: "
                                  << deficit << "/" << inst_all
                                  << " retired instructions (all cores) are in NO "
                                     "class (>5%) -- census and retirement "
                                     "disagree; using documented fractions."
                                  << std::endl;
                    }
                } else if (deficit > 0) {
                    mi += deficit;    // conservative: residual as int-class
                    if (diagOnce(warned_mix_)) {   // 1.11.60 (C006)
                        std::cout << "  [Activity] mix census covers "
                                  << classified << "/" << inst_all
                                  << " (all cores; deficit " << deficit
                                  << ", <5%); residual priced as integer."
                                  << std::endl;
                    }
                }
            }
            if (!census_ok) {
                /* 1.11.94: a census
                 * that disagrees with retirement by more than 5% is a broken
                 * measurement, and the 87.5/12.5 fractions it used to fall back
                 * to describe no workload of ours. Refuse, naming the deficit. */
                std::cerr << "\n[Activity] FATAL: the instruction-mix census covers "
                          << classified << " of " << inst_all << " retired instructions (all cores); "
                          << (inst_all - classified) << " are in NO class, above the 5% tolerance. "
                             "The mix prices every ALU/FPU/predictor access, and the run no longer "
                             "substitutes documented fractions for a measurement it cannot trust (1.11.94). "
                             "This is a timing-model census defect for this workload; report it with the "
                             "zsim.out of this run." << std::endl;
                (void)pre_br; (void)pre_int; (void)pre_fp;
                std::exit(2);
            } else if (mi + mf > nonbr) {
                /* More classified instructions than retired ones means the two
                 * counters are on different bases -- the 1.9.28/1.11.9 defect
                 * class. Say so and keep the fractions (recomputed above on
                 * the census-branch base, so int+fp+branch still sums). */
                if (diagOnce(warned_mix_)) {   // 1.11.60 (C006)
                    std::cout << "  [Activity] measured mix (" << mi << " int+mul, "
                              << mf << " fp, all cores) exceeds retired non-branch "
                              << nonbr << " -- bases disagree, using fractions"
                              << std::endl;
                }
            } else {
                int_all = mi;
                fp_all  = mf;
                if (diagOnce(warned_mix_)) {   // 1.11.60 (C006)
                    std::cout << "  [Activity] instruction mix COUNTED: "
                              << int_all << " int+mul, " << fp_all
                              << " fp, " << br_all << " branch, all cores "
                              << "(decoder-classified; the 87.5/12.5 stand-in "
                                 "is not used)" << std::endl;
                }
            }
        }
        xml << "      <stat name=\"int_instructions\" value=\"" << int_all << "\"/>\n";
        xml << "      <stat name=\"fp_instructions\" value=\"" << fp_all << "\"/>\n";
        /* 1.9.28: measured, not a fixed 1%. Mispredicts drive pipeline-flush
         * energy, and their rate varies enormously by workload -- a regular
         * stencil and an irregular graph traversal are not the same machine. */
        /* 1.9.29: gated on the same self-consistency test. A mispredict count
         * taken from a different base than the branch count it is a subset of
         * would report a mispredict RATE that is meaningless. */
        /* 1.11.93 (F6): McPAT reads branch_instructions and
         * branch_mispredictions ONLY in the branch-predictor block (core.cc
         * :1965-1966: reads = branches, writes = mispredicts + 10% of
         * branches). For a core that runs a predictor they are the counts the
         * predictor itself saw: the core's resolved conditional branches and
         * its mispredictions (zsim `branches`/`mispredBranches`, ROI-windowed)
         * -- not the census branch class, which also holds calls, returns and
         * jumps the PAg never sees (those drive the BTB and RAS below). No
         * predictor: nothing reads them; the census value stays for the record
         * and mispredictions are 0. The 1% mispredict stand-in is GONE: an
         * unmeasured count is 0, not one percent of the instructions. */
        const uint64_t br_pred = has_bp ? meas_branches_ : br_all;
        uint64_t mispred_all = (has_bp && meas_self_consistent) ? meas_mispred_ : 0;
        if (mispred_all > br_pred) mispred_all = br_pred;
        xml << "      <stat name=\"branch_instructions\" value=\"" << br_pred << "\"/>\n";
        xml << "      <stat name=\"branch_mispredictions\" value=\"" << mispred_all << "\"/>\n";
        /* 1.11.97: predictor WRITES MEASURED. McPAT's runtime path
         * writes each predictor table "branch_mispredictions + 0.1 x
         * branch_instructions" times (core.cc BranchPredictor::computeEnergy,
         * "10% of BR will flip internal bits") -- an estimate of the updates
         * that change a stored value. zsim now counts exactly those updates
         * (BranchPredictorPAg::predict, ooo_core.h): history-register writes
         * for the level-1 table (2048 x 18 bits) and 2-bit counter writes for
         * the level-2 table (16384 x 2 bits), ROI-windowed, all cores, the
         * same base as branch_instructions above. The fork reads them as
         * predictor_l1_writes / predictor_l2_writes (XML_Parse, fork
         * 1.11.97) and keeps its estimate only when they are absent: a core
         * without a predictor, or a dump without the counters. */
        if (has_bp && meas_bp_writes_present_) {
            xml << "      <stat name=\"predictor_l1_writes\" value=\"" << meas_bp_hist_writes_ << "\"/>\n";
            xml << "      <stat name=\"predictor_l2_writes\" value=\"" << meas_bp_pht_writes_ << "\"/>\n";
        }
        /* 1.11.47 (FIX-PRE-FLEET L200): mixLd/mixSt were measured, parsed,
         * stored -- and never used; loads/stores stayed hardcoded 20%/10%.
         * Measured values now reach McPAT, UNSOURCED fractions only as the
         * warned fallback for cores that never decode. */
        const bool ldst_measured = (meas_ld_ + meas_st_) > 0;
        if (!ldst_measured)
            warnUnsourcedMix("load/store mix", "20% loads, 10% stores");
        const uint64_t ld_pc = ldst_measured ? meas_ld_ : inst_all * 20 / 100;
        const uint64_t st_pc = ldst_measured ? meas_st_ : inst_all * 10 / 100;
        xml << "      <stat name=\"load_instructions\" value=\"" << ld_pc << "\"/>\n";
        if (alu_only && config_.pe_spm_bytes > 0 && config_.pe_spm_dma)
        {
            xml << "      <stat name=\"pimid_dma_lines\" value=\"" << dma_lines_ << "\"/>\n";   // 1.12.18
            xml << "      <stat name=\"pimid_dma_cmd_reads\" value=\"" << dma_cmd_reads_ << "\"/>\n";
            xml << "      <stat name=\"pimid_dma_cmd_writes\" value=\"" << dma_cmd_writes_ << "\"/>\n";
        }
        xml << "      <stat name=\"store_instructions\" value=\"" << st_pc << "\"/>\n";
        xml << "      <stat name=\"committed_instructions\" value=\"" << inst_all << "\"/>\n";
        xml << "      <stat name=\"committed_int_instructions\" value=\"" << int_all << "\"/>\n";
        xml << "      <stat name=\"committed_fp_instructions\" value=\"" << fp_all << "\"/>\n";
        xml << "      <stat name=\"pipeline_duty_cycle\" value=\"" << pipeline_duty_cycle << "\"/>\n";
        /* PIMID 1.12.18 (idle halt): each core's
         * MEASURED running fraction = its running cycles (device PE: busy
         * cycles, i.e. without futex/lock waits; host core: zsim's unhalted
         * cycles; a core with no thread has none) over the priced window,
         * capped at 1. McPAT prices the cores as ONE homogeneous template x
         * number_of_cores, so it gets the group MEAN (template x count then
         * charges the sum of the cores' running times) and the MAX (the die
         * trunk runs while any core runs). -1 = not measured. */
        {
            double r_mean = -1.0, r_max = -1.0;
            const size_t nc = static_cast<size_t>(std::max(1, config_.num_cores));
            const bool have = config_.idle_halt && total_cycles_ > 0 && per_core_run_cycles_.size() == nc;
            if (have) {
                double s = 0.0; r_max = 0.0;
                for (uint64_t c : per_core_run_cycles_) {
                    const double r = std::min(1.0, static_cast<double>(c) / static_cast<double>(total_cycles_));
                    s += r; r_max = std::max(r_max, r);
                }
                r_mean = s / static_cast<double>(nc);
            }
            if (diagnostics_live_ && config_.idle_halt) {
                if (have) {
                    std::cout << "  [power] idle halt (power.models.idle_halt): " << nc << " core(s), running cycles";
                    for (size_t q = 0; q < per_core_run_cycles_.size() && q < 64; q++) std::cout << " " << per_core_run_cycles_[q];
                    if (per_core_run_cycles_.size() > 64) std::cout << " ...";
                    std::cout << " of " << total_cycles_ << " -> running fraction mean " << r_mean << ", max " << r_max
                              << "; McPAT prices the cores as one homogeneous group, so the core clock's global part is"
                                 " charged x the group MEAN (the sum of the cores' running times); halted cores keep"
                                 " their leakage" << std::endl;
                } else {
                    std::cout << "  [power] idle halt: NO MEASURED RUNNING TIME for this core group ("
                              << per_core_run_cycles_.size() << " per-core record(s) for " << nc
                              << " core(s)); the core clock's global part stays every powered cycle" << std::endl;
                }
            }
            xml << "      <stat name=\"pimid_running_fraction\" value=\"" << r_mean << "\"/>\n";
            xml << "      <stat name=\"pimid_running_fraction_max\" value=\"" << r_max << "\"/>\n";
        }
        xml << "      <stat name=\"total_cycles\" value=\"" << total_cycles_ << "\"/>\n";
        /* 1.11.57 (latent C035): the clamped value computed above, not a
         * second unguarded subtraction. This is the site McPAT actually
         * parses. */
        xml << "      <stat name=\"idle_cycles\" value=\"" << idle_cycles << "\"/>\n";
        xml << "      <stat name=\"busy_cycles\" value=\"" << busy_cycles << "\"/>\n";
        /* 1.11.93 (F7): EXECUTION ACTIVITY FROM THE MEASURED MIX. The unit
         * counts are computed first because the register files and result
         * buses below are derived from them. */
        const bool mm_ = (meas_int_ + meas_fp_ + meas_mul_) > 0;
        if (!mm_) warnUnsourcedMix("instruction mix",
                                   "70% int, 10% fp, 5% mul");
        uint64_t ia_pc = mm_ ? meas_int_ : inst_all * 70 / 100;
        uint64_t fp_pc = mm_ ? meas_fp_  : inst_all * 10 / 100;
        const uint64_t mu_pc = mm_ ? meas_mul_ : inst_all * 5 / 100;
        /* 1.12.18: (bug 1b) VECTOR MOVES ARE NOT FPU WORK. The decoder's FP
         * class holds the pure vector moves (movss/movsd/movaps/movd/movq:
         * loads, stores, register copies) beside the FP arithmetic. A move
         * uses the FP/vector register file and, in its memory forms, the
         * load/store unit (already in load/store_instructions); it uses no FP
         * execution unit. The moves leave fp_pc here, so the FPU and its
         * result bus no longer see them, and the register files below charge
         * each one read and/or one write by form. The instruction class
         * counts (fp_instructions above) are unchanged. On a soft-float
         * element the timing charges the whole FP class as emulation, so the
         * split is not applied there (the fold below stays the timing's twin). */
        uint64_t vm_reg = 0, vm_ld = 0, vm_st = 0;
        const bool vm_soft = (config_.num_fpus == 0 && config_.fp_emul_cycles > 0);
        const uint64_t vm_meas = meas_vm_reg_ + meas_vm_ld_ + meas_vm_st_;
        if (mm_ && config_.vector_moves_split && !vm_soft && vm_meas > 0) {
            if (vm_meas > fp_pc) {
                std::cerr << "  [Activity] WARNING: the vector-move census (" << vm_meas
                          << ") exceeds the FP class (" << fp_pc << "): bases disagree, the moves are not split"
                          << std::endl;
            } else {
                vm_reg = meas_vm_reg_; vm_ld = meas_vm_ld_; vm_st = meas_vm_st_;
                fp_pc -= vm_meas;
                if (diagOnce(warned_vm_))
                    std::cout << "  [Activity] vector moves: " << vm_meas << " of the FP class (reg " << vm_reg
                              << ", load " << vm_ld << ", store " << vm_st << ", all cores) priced as register-file /"
                                 " load-store activity, not FPU work (power.models.vector_moves_split; 1.12.18)" << std::endl;
            }
        } else if (mm_ && !config_.vector_moves_split && vm_meas > 0 && diagOnce(warned_vm_)) {
            std::cout << "  [Activity] vector moves (" << vm_meas << ") priced as FPU work BY USER OPTION"
                         " (power.models.vector_moves_split: false)" << std::endl;
        }
        const uint64_t vm_all = vm_reg + vm_ld + vm_st;
        /* 1.11.51 (L215/L223): on an FPU-less element the FP class does
         * not vanish -- it EXECUTES as a soft-float integer sequence the
         * timing side already charges at fp_emul_cycles per op. Pricing
         * it at a zero-FPU cost while adding only cycles made the
         * FPU-less element look MORE power-efficient (same energy over
         * more time), and on the ALU profile the emulation bypassed
         * every datapath scaling the element applies to its integer
         * work. The fold below routes the emulation through the integer
         * ALU stat -- one integer-op-equivalent per charged cycle, the
         * same 1-CPI equivalence the timing charge uses -- so it now
         * rides exactly the datapath factors real integer work rides. */
        const bool soft_float = (config_.num_fpus == 0 && config_.fp_emul_cycles > 0);
        if (soft_float && fp_pc > 0) {
            uint64_t emul_ops = fp_pc * (uint64_t)config_.fp_emul_cycles;
            std::cout << "  [Activity] FPU-less element: " << fp_pc
                      << " FP ops (all cores) priced as soft-float integer work ("
                      << emul_ops << " int-op equivalents at "
                      << config_.fp_emul_cycles << " cycles/op)."
                      << std::endl;
            ia_pc += emul_ops;
            fp_pc = 0;
        }
        /* 1.11.93 (F7): the OOO rename and window statistics follow the
         * measured FP class instead of a flat 10% of instructions: the FP
         * rename table and FP window see the FP ops, the integer ones see
         * the rest. No measured mix: the 10% stand-in, UNSOURCED (warned
         * above). */
        const uint64_t fp_sched = fp_pc + vm_all;   // 1.12.18 (bug 1b): a move renames/issues on the FP side
        const uint64_t int_sched = (inst_all > fp_sched) ? inst_all - fp_sched : 0;
        xml << "      <stat name=\"ROB_reads\" value=\"" << (is_ooo ? inst_all : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"ROB_writes\" value=\"" << (is_ooo ? inst_all : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"rename_reads\" value=\"" << (is_ooo ? int_sched : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"rename_writes\" value=\"" << (is_ooo ? int_sched : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"fp_rename_reads\" value=\"" << (is_ooo ? fp_sched : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"fp_rename_writes\" value=\"" << (is_ooo ? fp_sched : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"inst_window_reads\" value=\"" << (is_ooo ? int_sched : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"inst_window_writes\" value=\"" << (is_ooo ? int_sched : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"inst_window_wakeup_accesses\" value=\"" << (is_ooo ? int_sched : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"fp_inst_window_reads\" value=\"" << (is_ooo ? fp_sched : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"fp_inst_window_writes\" value=\"" << (is_ooo ? fp_sched : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"fp_inst_window_wakeup_accesses\" value=\"" << (is_ooo ? fp_sched : 0ULL) << "\"/>\n";
        /* 1.11.93 (F7): REGISTER FILES FROM THE MEASURED MIX. This was
         * int reads = 2 x instructions, int writes = instructions, fp reads =
         * 20% and fp writes = 10% of instructions for every workload -- while
         * the decoder counted, e.g., 48% FP instructions on the HBM3
         * stream_triad cell. Now, per McPAT field:
         *   int_regfile_reads  = 2 x (mixInt + mixMul [+ soft-float int-op
         *                        equivalents])  -- two source operands per
         *                        integer op
         *                      + 1 x mixLd      -- the address base of a load
         *                      + 2 x mixSt      -- address base and data
         *   int_regfile_writes = (mixInt + mixMul [+ soft-float]) + mixLd
         *                        -- one destination per op and per load
         *   float_regfile_reads  = 2 x mixFp ; float_regfile_writes = mixFp
         * (mixLd/mixSt are load/store UOPS, counted beside the instruction
         * classes, so a memory-operand instruction contributes both its
         * class's operands and its access's). Operand counts are the
         * two-source/one-destination form McPAT's own register-file model
         * assumes (it sizes the files with 2 read and 1 write port per issue
         * slot); a load's destination is charged to the integer file because
         * the census does not say which file a load writes. Branches read
         * EFLAGS, which McPAT's register files do not hold: none charged.
         * No measured mix: the old literals, UNSOURCED (warned above). */
        uint64_t irf_r, irf_w, frf_r, frf_w;
        if (mm_) {
            irf_r = 2 * (ia_pc + mu_pc) + (ldst_measured ? ld_pc + 2 * st_pc : 0);
            irf_w = (ia_pc + mu_pc) + (ldst_measured ? ld_pc : 0);
            frf_r = 2 * fp_pc;
            frf_w = fp_pc;
            /* 1.12.18: (bug 1b) a vector move by form: a register copy reads
             * one FP register and writes one; a load writes one (its
             * destination, which the load term above had put in the integer
             * file); a store reads one (its data, likewise). */
            if (vm_all > 0) {
                frf_r += vm_reg + vm_st;
                frf_w += vm_reg + vm_ld;
                if (ldst_measured) {
                    irf_w -= std::min<uint64_t>(vm_ld, irf_w);
                    irf_r -= std::min<uint64_t>(vm_st, irf_r);
                }
            }
        } else {
            irf_r = inst_all * 2;          // UNSOURCED stand-in (no decoder)
            irf_w = inst_all;
            frf_r = inst_all * 20 / 100;
            frf_w = inst_all * 10 / 100;
        }
        xml << "      <stat name=\"int_regfile_reads\" value=\"" << irf_r << "\"/>\n";
        xml << "      <stat name=\"int_regfile_writes\" value=\"" << irf_w << "\"/>\n";
        xml << "      <stat name=\"float_regfile_reads\" value=\"" << frf_r << "\"/>\n";
        xml << "      <stat name=\"float_regfile_writes\" value=\"" << frf_w << "\"/>\n";
        /* 1.11.93 (F6): RAS activity, MEASURED -- the returns resolved
         * against the RAS (zsim roiRasReturns, ROI-windowed; each return
         * pops what its call pushed). McPAT charges one RAS read and one
         * write per function_call (core.cc:1983-1984). Was inst/100. No
         * predictor: no RAS, 0. */
        xml << "      <stat name=\"function_calls\" value=\"" << (has_bp ? meas_ras_ : 0ULL) << "\"/>\n";
        xml << "      <stat name=\"context_switches\" value=\"0\"/>\n";
        /* 1.11.47 (FIX-PRE-FLEET L199): the measured mix never reached the
         * stats that actually drive execution-unit power -- ialu/fpu/mul
         * stayed at 70/10/5% while the census sat computed above. Measured
         * classes now drive the units; the fractions remain only as the
         * warned no-decode fallback. */
        xml << "      <stat name=\"ialu_accesses\" value=\"" << ia_pc << "\"/>\n";
        xml << "      <stat name=\"fpu_accesses\" value=\"" << fp_pc << "\"/>\n";
        /* 1.12.18: the measured FP
         * operations by type and precision (a subset of the FP class above,
         * all cores); the fork prices them with published per-operation
         * energies when pimid_fpu_published is set (logic.cc). */
        {
            static const char* const kCat[9] = {"AddS", "MulS", "AddD", "MulD", "FmaS", "FmaD", "DivS", "DivD", "X87"};
            for (int k = 0; k < 9; k++) {
                xml << "      <stat name=\"pimid_fp_ins_" << kCat[k] << "\" value=\"" << meas_fpc_[k] << "\"/>\n";
                xml << "      <stat name=\"pimid_fp_lanes_" << kCat[k] << "\" value=\"" << meas_fpc_[9 + k] << "\"/>\n";
            }
        }
        /* PIMID 1.12.18: the measured scalar
         * GPR integer operations by class and width (subsets of the integer
         * and mul classes above, all cores). */
        {
            static const char* const kIc[9] = {"Alu8", "Alu16", "Alu32", "Alu64", "Mul8", "Mul16", "Mul32", "Mul64", "Div"};
            for (int k = 0; k < 9; k++)
                xml << "      <stat name=\"pimid_int_ops_" << kIc[k] << "\" value=\"" << meas_iops_[k] << "\"/>\n";
        }
        xml << "      <stat name=\"mul_accesses\" value=\"" << mu_pc << "\"/>\n";
        /* 1.11.93 (F7): each result bus carries the results of its own unit:
         * cdb_alu = the integer-ALU accesses (was every instruction,
         * whatever its class), cdb_mul = multiplies, cdb_fpu = FP ops (0 on
         * an FPU-less element: 1.11.51 L215, no FPU result bus exists). */
        xml << "      <stat name=\"cdb_alu_accesses\" value=\"" << ia_pc << "\"/>\n";
        xml << "      <stat name=\"cdb_mul_accesses\" value=\"" << mu_pc << "\"/>\n";
        xml << "      <stat name=\"cdb_fpu_accesses\" value=\"" << (soft_float ? 0ULL : fp_pc) << "\"/>\n";

        if (alu_only) {
            /* 1.9.32: the element's instruction store, stated instead of
             * inherited. McPAT builds an instruction-fetch unit for every core
             * unconditionally, and this path emitted no icache parameters at
             * all -- so the store was constructed from ParseXML's initialize(),
             * which fills the whole config vector with the literal value 1. The
             * element's instruction supply was therefore a ONE-BYTE, one-line,
             * one-way cache: not a modelling choice, an uninitialised default
             * that nothing had ever looked at.
             *
             * What a processing element really has is a resident instruction
             * memory, sized by pe_imem_bytes -- roughly a hundred bytes for a
             * command-driven in-bank engine, kilobytes for a programmable
             * near-bank one. That size is the interesting design axis: it
             * decides which kernels can run on the element at all.
             *
             * Direct-mapped, one instruction word per line, and ZERO misses:
             * the program is resident, so there is no refill path to charge.
             *
             * 1.12.18: the RESIDUAL this note
             * used to name (a tag array and miss/fill/prefetch buffers) was
             * closed in the fork by 1.11.3: buffer_sizes[0] == 0 below
             * makes InstFetchU build the store as a plain RAM (pure_ram, no
             * tag, no miss/fill/prefetch buffers; core.cc), the same marker
             * the 1.12.18 data scratchpad uses. */
            int imem_bytes = config_.pe_imem_bytes;
            if (imem_bytes < 64) {
                std::cerr << "[power] WARNING: pe_imem_bytes=" << imem_bytes
                          << " is below the smallest array the model can build; "
                          << "using 64 bytes. An element this small is command-"
                          << "driven and should be described as such, not as a "
                          << "degenerate instruction memory.\n";
                imem_bytes = 64;
            }
            uint64_t ifetch_all = inst_all;   // 1.11.93 (F2): all cores
            xml << "      <component id=\"system.core" << i << ".icache\" name=\"icache\">\n";
            xml << "        <param name=\"icache_config\" value=\"" << imem_bytes
                << ",8,1,1,1,1,64,0\"/>\n";
            /* 1.11.3: buffer_sizes[0]=0 is the fork's marker for a
             * RESIDENT store -- InstFetchU builds it as a pure RAM (no tag)
             * and does not build miss/fill/prefetch buffers at all. */
            xml << "        <param name=\"buffer_sizes\" value=\"0,0,0,0\"/>\n";
            xml << "        <stat name=\"read_accesses\" value=\"" << ifetch_all << "\"/>\n";
            xml << "        <stat name=\"read_misses\" value=\"0\"/>\n";
            xml << "        <stat name=\"conflicts\" value=\"0\"/>\n";
            xml << "      </component>\n";

            /* 1.12.18: the element's DATA store, stated instead of inherited.
             * Until now this path described none, so McPAT built the data
             * cache from ParseXML's initialize() -- every field the literal 1:
             * a one-byte cache with one access, the same uninitialised default
             * 1.9.32 removed from the instruction side. What the element has
             * is its scratchpad (pim.pe.spm_bytes): a plain RAM with a 64-bit
             * word, no tags and no miss path (buffer_sizes 0, the fork's pure
             * store), read and written by the counts the run measured. 0 bytes
             * = no data store at all, and the fork builds none. */
            xml << "      <component id=\"system.core" << i << ".dcache\" name=\"dcache\">\n";
            xml << "        <param name=\"dcache_config\" value=\"" << config_.pe_spm_bytes
                << ",8,1,1,1,1,64,0\"/>\n";
            xml << "        <param name=\"buffer_sizes\" value=\"0,0,0,0\"/>\n";
            xml << "        <stat name=\"read_accesses\" value=\"" << (config_.pe_spm_bytes > 0 ? spm_reads_ : 0) << "\"/>\n";
            xml << "        <stat name=\"write_accesses\" value=\"" << (config_.pe_spm_bytes > 0 ? spm_writes_ : 0) << "\"/>\n";
            xml << "        <stat name=\"read_misses\" value=\"0\"/>\n";
            xml << "        <stat name=\"write_misses\" value=\"0\"/>\n";
            xml << "      </component>\n";
        }

        if (!alu_only) {
            // L1 icache. 1.11.93 (F2): all-core totals (the cores' icaches
            // are inside McPAT's core template, whose runtime dynamic is not
            // multiplied by the core count).
            uint64_t l1i_reads_all = l1i_reads_;
            uint64_t l1i_misses_all = l1i_read_misses_;
            /* PIMID (1.12.71): a processing element's
             * instruction cache delivers its fetch width per read, not a whole
             * line: the output (config field 6) is the core type's fetch width
             * (core record: in_order / ooo fetch_width_bytes, 16 B) and the
             * reads are the fetch-width chunks the cores fetched (zsim
             * ifetchChunks), as Ariane's 16 kB 4-way instruction cache delivers
             * its 32-bit fetch in one cycle (Zaruba and Benini, IEEE TVLSI 2019,
             * Table II). The misses stay line misses; the fork charges each
             * line fill as line / output writes (core.cc InstFetchU). Host
             * cores keep the full-line access and the per-line count. */
            int l1i_out_bytes = 64;
            if (config_.device_scope && l1i_fetch_bytes_ > 0 && l1i_fetch_bytes_ < (int)config_.cache_line_bytes
                && config_.cache_line_bytes % l1i_fetch_bytes_ == 0) {
                if (l1i_fetch_present_) {
                    l1i_out_bytes = l1i_fetch_bytes_;
                    l1i_reads_all = l1i_fetch_chunks_;
                    if (diagOnce(warned_ifetch_width_))
                        pimid::debugStream(std::cerr) << "[power] PE instruction cache read at the fetch width: " << l1i_out_bytes
                                  << " B per read, " << l1i_fetch_chunks_ << " reads (" << l1i_reads_
                                  << " line fetches, " << l1i_read_misses_ << " line misses)" << std::endl;
                } else if (diagOnce(warned_ifetch_width_)) {
                    std::cerr << "[power] WARNING: the stats dump has no instruction-fetch chunk count"
                                 " (ifetchChunks); the PE instruction cache is priced per line fetch with a"
                                 " full-line output" << std::endl;
                }
            }
            xml << "      <component id=\"system.core" << i << ".icache\" name=\"icache\">\n";
            xml << "        <param name=\"icache_config\" value=\"" << config_.l1i_size_bytes
                << "," << config_.cache_line_bytes << "," << pricedWays("L1I", config_.l1i_ways) << "," << config_.l1i_banks
                << ",1," << config_.l1i_latency_cycles << "," << l1i_out_bytes << ",0\"/>\n";   /* 1.11.95: size,line,assoc,banks,throughput,latency,output,policy */
            xml << "        <param name=\"buffer_sizes\" value=\"16,16,16,0\"/>\n";
            xml << "        <stat name=\"read_accesses\" value=\"" << l1i_reads_all << "\"/>\n";
            xml << "        <stat name=\"read_misses\" value=\"" << l1i_misses_all << "\"/>\n";
            xml << "        <stat name=\"conflicts\" value=\"0\"/>\n";
            xml << "      </component>\n";

            // L1 dcache. 1.11.93 (F2): all-core totals, as the icache.
            uint64_t l1d_reads_all = l1d_reads_;
            uint64_t l1d_writes_all = l1d_writes_;
            uint64_t l1d_rmisses_all = l1d_read_misses_;
            uint64_t l1d_wmisses_all = l1d_write_misses_;
            xml << "      <component id=\"system.core" << i << ".dcache\" name=\"dcache\">\n";
            xml << "        <param name=\"dcache_config\" value=\"" << config_.l1d_size_bytes
                << "," << config_.cache_line_bytes << "," << pricedWays("L1D", config_.l1d_ways) << "," << config_.l1d_banks
                << ",1," << config_.l1d_latency_cycles << "," << (config_.l1d_access_width ? 16 : 64)
                << ",0\"/>\n";   /* 1.11.95: size,line,assoc,banks,throughput,latency,output,policy */
            /* PIMID 1.12.18: output = the
             * bytes ONE load/store moves, which is what McPAT charges per
             * access (one CACTI access per load/store uop). The timing core is
             * zsim's Westmere-class OOO core (Sanchez, Kozyrakis, ISCA 2013,
             * validated against Westmere), one 128-bit load port: 16 B per
             * access (Intel 64 and IA-32 Architectures Optimization Reference
             * Manual, Nehalem/Westmere L1 data cache, 16 bytes per load).
             * The 64 emitted before was the full line, which CACTI priced as a
             * 512-bit read (the output H-tree dominated: 175 pJ per load at
             * 22 nm). The fork honours the field (core.cc LoadStoreU) and
             * charges line fills as line/16 writes. power.models.
             * l1d_access_width: false restores the full line. The icache of a
             * processing element is read at its fetch width since PIMID (1.12.71)
             * (above): its reads are the
             * fetch-width chunks zsim counts (ifetchChunks), not one per 64 B
             * line. A host core's icache keeps the full line: zsim counts one
             * fetch per 64 B line per block, so each counted host fetch
             * delivers up to a line. */
            xml << "        <param name=\"buffer_sizes\" value=\"16,16,16,16\"/>\n";
            xml << "        <stat name=\"read_accesses\" value=\"" << l1d_reads_all << "\"/>\n";
            xml << "        <stat name=\"write_accesses\" value=\"" << l1d_writes_all << "\"/>\n";
            xml << "        <stat name=\"read_misses\" value=\"" << l1d_rmisses_all << "\"/>\n";
            xml << "        <stat name=\"write_misses\" value=\"" << l1d_wmisses_all << "\"/>\n";
            xml << "        <stat name=\"conflicts\" value=\"0\"/>\n";
            xml << "      </component>\n";
        }
        /* 1.11.93 (F6): the predictor structures -- zsim's, cited at the
         * prediction_width emission above. McPAT builds them only when
         * prediction_width > 0 (core.cc:236), so nothing is emitted for a
         * core without one. */
        if (has_bp) {
            xml << "      <component id=\"system.core" << i << ".predictor\" name=\"PBT\">\n";
            xml << "        <param name=\"prediction_width\" value=\"1\"/>\n";
            /* level 1: 2048 histories x 18 bits; level 2: the pattern table,
             * 16384 x 2-bit counters (local_predictor_l2_entries, fork
             * 1.11.93). No global table, no chooser: 0 = not built.
             * (1.14.27) McPAT rounds a row up to whole bytes, so 18-bit and 2-bit rows were priced as 24 and 8 bits, 180 Kbit in
             * all. The same bits in full rows: 1536 x 24 (2048 x 18) and 4096 x 8 (16384 x 2), 68 Kbit. */
            /* (1.14.27) L-TAGE (zsim ltage.h; Seznec 2007, Table 1) on McPAT's four tables, each as large as its part and
             * as wide as what one prediction reads of it. Local 1 and 2: the base table's 16K prediction and 4K hysteresis
             * bits, 8 to a row. Global: the 12 tagged tables (221.5 Kbit), read together, 186 bits a prediction. Chooser:
             * the loop predictor, 64 sets of 4 x 52 bits. The writes of the last two are McPAT's own estimate. */
            const bool lt = config_.bp_ltage;
            xml << "        <param name=\"local_predictor_size\" value=\"" << (lt ? "8,8" : "18,8") << "\"/>\n";
            xml << "        <param name=\"local_predictor_entries\" value=\"" << (lt ? 2048 : 1536) << "\"/>\n";
            xml << "        <param name=\"local_predictor_l2_entries\" value=\"" << (lt ? 512 : 4096) << "\"/>\n";
            xml << "        <param name=\"global_predictor_entries\" value=\"" << (lt ? 1181 : 0) << "\"/>\n";
            xml << "        <param name=\"global_predictor_bits\" value=\"" << (lt ? 186 : 0) << "\"/>\n";
            xml << "        <param name=\"chooser_predictor_entries\" value=\"" << (lt ? 64 : 0) << "\"/>\n";
            xml << "        <param name=\"chooser_predictor_bits\" value=\"" << (lt ? 208 : 0) << "\"/>\n";
            xml << "      </component>\n";
            /* BTB_config = capacity bytes, line bytes, associativity, banks,
             * throughput, latency: 512 entries x one 8-byte target =
             * 4096 B, 8 B lines (the PC is the tag, which McPAT sizes from
             * virtual_address_width), direct-mapped, one bank. zsim charges
             * the BTB no latency of its own (a wrong target costs the
             * mispredict bubble), so throughput and latency are 1 cycle, the
             * smallest McPAT accepts. Accesses: every indirect jmp/call
             * resolution reads the entry and rewrites it (ooo_core.h:139-144),
             * MEASURED as zsim roiIndirBranches. */
            xml << "      <component id=\"system.core" << i << ".BTB\" name=\"BTB\">\n";
            xml << "        <param name=\"BTB_config\" value=\"4096,8,1,1,1,1\"/>\n";
            /* PIMID 1.12.18: INPUT BUG: the
             * reads were the indirect resolutions only (6-14 against 66,000
             * branches). McPAT's own definition (core.cc InstFetchU, the
             * runtime BTB stats: read_accesses "branch_instructions", write
             * "branch_mispredictions"; its peak path reads it on every
             * fetch) is a lookup per branch: reads = every branch-class
             * instruction the decoder counted (br_all: conditional, direct,
             * indirect, call, return -- the fetch looks each one up), writes =
             * the measured mispredictions (McPAT's definition: a re-installed
             * target) + zsim's measured indirect target rewrites
             * (ooo_core.h IndirectPredictor::update). power.models.
             * tlb_btb_measured: false restores the indirect-only counts. */
            /* (1.12.32): an IN-ORDER device PE reads its BTB on the timing model's
             * MEASURED lookups: the taken direct branches (zsim InOrderCore looks each up, 1.11.98) plus the
             * indirect resolutions (roiDirectBranches + roiIndirBranches); the direction predictor stays per
             * branch. OOO cores and the host keep the per-branch lookup. A dump without the direct count
             * keeps the per-branch lookup and says so. */
            const bool inorder_pe_btb = config_.device_scope && !is_ooo;
            uint64_t btb_r = config_.tlb_btb_measured ? br_all : meas_indir_;
            if (config_.tlb_btb_measured && inorder_pe_btb) {
                if (meas_direct_present_) btb_r = meas_direct_ + meas_indir_;
                if (diagnostics_live_)
                    std::cerr << "[power] in-order PE BTB reads: " << (meas_direct_present_
                                  ? "MEASURED taken direct lookups " + std::to_string(meas_direct_) + " + indirect resolutions "
                                    + std::to_string(meas_indir_) + " = " + std::to_string(btb_r)
                                  : std::string("no roiDirectBranches in the dump: per-branch lookup kept, ") + std::to_string(btb_r))
                              << " (per-branch count " << br_all << ")" << std::endl;
            }
            const uint64_t btb_w = config_.tlb_btb_measured ? mispred_all + meas_indir_ : meas_indir_;
            xml << "        <stat name=\"read_accesses\" value=\"" << btb_r << "\"/>\n";
            xml << "        <stat name=\"write_accesses\" value=\"" << btb_w << "\"/>\n";
            xml << "      </component>\n";
        }
        /* 1.11.93 (F10): ADDRESS TRANSLATION, stated. Nothing was emitted, so
         * McPAT built 1-entry TLBs with ParseXML's default of 1 access each.
         * No zsim core models a TLB (grep of external/zsim/src: no TLB in
         * any core or in the cache hierarchy; the timing side charges no
         * translation for any PE, ALU, null, in-order or OOO), so no
         * translation activity is priced on any profile: 0 accesses, 0
         * misses. McPAT cannot omit the TLB arrays -- MemManU builds both
         * unconditionally and a 0-entry array is a 0-byte CACTI request
         * (core.cc:971/998, cache_sz = number_entries x line) -- so they keep
         * McPAT's minimum of 1 entry: its leakage and area remain, a floor
         * the tool imposes, not a structure the element has. */
        /* PIMID 1.12.18: INPUT BUG: a HOST
         * core runs a 64-bit Linux user process, and IA-32e paging is always
         * on in 64-bit mode (Intel SDM Vol. 3A, 4.1.1 / 4.5), so every
         * instruction fetch and every data access is translated: McPAT's own
         * definition (core.cc MemManU: peak itlb = fetch, dtlb = LSU
         * accesses; runtime total_accesses) is itlb = instruction fetches
         * (the icache reads above), dtlb = data accesses (dcache reads +
         * writes). zsim models no TLB, so no miss is measured: 0. Device
         * elements (physical addressing) keep 0 accesses. The 1-entry
         * array stays (no TLB size is modelled anywhere in the timing).
         * power.models.tlb_btb_measured: false restores 0. */
        const bool tlb_meas = config_.tlb_btb_measured && !config_.device_scope && !alu_only;
        const uint64_t itlb_acc = tlb_meas ? l1i_reads_ : 0;
        const uint64_t dtlb_rd = tlb_meas ? l1d_reads_ : 0, dtlb_wr = tlb_meas ? l1d_writes_ : 0;
        /* 1.12.18: (the published spec of the core
         * the timing model mirrors) a HOST core whose translations are
         * counted gets the record's TLB arrays (params/core/default.yaml ooo:
         * Westmere/Nehalem, Intel 248966-031 sec. 2.5.4: ITLB 128 + 7, DTLB
         * 64 + 32 entries, 4-way), set by describeTimingCore() for ooo_core
         * only. An in-order host (no published core mirrored) and every
         * device element (no TLB in the timing model) keep the 1-entry floor.
         * power.models.tlb_published_geometry: false restores the floor. */
        const bool tlb_geo = tlb_meas && is_ooo && config_.tlb_published_geometry &&
                             config_.itlb_entries > 0 && config_.dtlb_entries > 0;
        const int itlb_n = tlb_geo ? config_.itlb_entries : 1;
        const int dtlb_n = tlb_geo ? config_.dtlb_entries : 1;
        xml << "      <component id=\"system.core" << i << ".itlb\" name=\"itlb\">\n";
        xml << "        <param name=\"number_entries\" value=\"" << itlb_n << "\"/>\n";
        if (tlb_geo && config_.tlb_assoc > 0)
            xml << "        <param name=\"pimid_assoc\" value=\"" << config_.tlb_assoc << "\"/>\n";
        xml << "        <stat name=\"total_accesses\" value=\"" << itlb_acc << "\"/>\n";
        xml << "        <stat name=\"total_misses\" value=\"0\"/>\n";
        xml << "        <stat name=\"conflicts\" value=\"0\"/>\n";
        xml << "      </component>\n";
        xml << "      <component id=\"system.core" << i << ".dtlb\" name=\"dtlb\">\n";
        xml << "        <param name=\"number_entries\" value=\"" << dtlb_n << "\"/>\n";
        if (tlb_geo && config_.tlb_assoc > 0)
            xml << "        <param name=\"pimid_assoc\" value=\"" << config_.tlb_assoc << "\"/>\n";   /* 1.12.18: */
        if (tlb_geo && config_.stlb_entries > 0)   /* (1.12.129): the second-level TLB behind the DTLB (leakage and area; no lookup is counted) */
            xml << "        <param name=\"pimid_stlb_entries\" value=\"" << config_.stlb_entries << "\"/>\n";
        xml << "        <stat name=\"total_accesses\" value=\"" << dtlb_rd + dtlb_wr << "\"/>\n";
        xml << "        <stat name=\"read_accesses\" value=\"" << dtlb_rd << "\"/>\n";
        xml << "        <stat name=\"write_accesses\" value=\"" << dtlb_wr << "\"/>\n";
        xml << "        <stat name=\"read_misses\" value=\"0\"/>\n";
        xml << "        <stat name=\"write_misses\" value=\"0\"/>\n";
        xml << "        <stat name=\"total_misses\" value=\"0\"/>\n";
        xml << "        <stat name=\"conflicts\" value=\"0\"/>\n";
        xml << "      </component>\n";
        xml << "    </component>\n";  // close coreN
    }

    // L2 cache: homogeneous_L2s=1 means emit exactly ONE L2 template.
    // 1.11.56: emitted only when an L2 was actually configured.
    if (num_l2s > 0) {
        for (int i = 0; i < 1; i++) {
            /* 1.11.93 (F1): per INSTANCE. Unlike a homogeneous core, McPAT
             * multiplies a homogeneous L2's runtime dynamic by the instance
             * count (processor.cc:141-143), so the template carries one
             * instance's share of the zsim l2 group's accesses. */
            const uint64_t nl2 = static_cast<uint64_t>(std::max(1, num_l2s));
            uint64_t l2_reads_per = l2_reads_ / nl2;
            uint64_t l2_writes_per = l2_writes_ / nl2;
            uint64_t l2_rmisses_per = l2_read_misses_ / nl2;
            uint64_t l2_wmisses_per = l2_write_misses_ / nl2;
            xml << "    <component id=\"system.L2" << i << "\" name=\"L2" << i << "\">\n";
            xml << "      <param name=\"L2_config\" value=\"" << config_.l2_size_bytes
                << "," << config_.cache_line_bytes << "," << pricedWays("L2", config_.l2_ways) << "," << config_.l2_banks
                << ",8," << config_.l2_latency_cycles << ",64,1\"/>\n";   /* 1.11.95: assoc/banks/latency from the run */
            xml << "      <param name=\"buffer_sizes\" value=\"16,16,16,16\"/>\n";
            /* arrays priced outside McPAT that belong to the L2 (addExtraArray): their area, per instance; and McPAT's
             * miss buffer off where the superqueue holds the L2's outstanding requests */
            if (extraAreaMm2(ComponentType::L2_CACHE) > 0.0)
                xml << "      <param name=\"pimid_extra_area_mm2\" value=\"" << extraAreaMm2(ComponentType::L2_CACHE) / static_cast<double>(nl2) << "\"/>\n";
            if (l2_missb_off_)
                xml << "      <param name=\"pimid_missb_off\" value=\"1\"/>\n";
            xml << "      <param name=\"clockrate\" value=\"" << static_cast<int>(config_.core_clock_mhz) << "\"/>\n";
            xml << "      <param name=\"ports\" value=\"1,1,1\"/>\n";
            /* 1.11.49 (FIX-PRE-FLEET L69): the corner the system declares is
             * the corner the caches get. This was a hardcoded 0 (hp) in the
             * same XML whose system-level device_type carried the user's
             * power.device_corner -- silently overriding it for every L2. */
            xml << "      <param name=\"device_type\" value=\"" << config_.device_type << "\"/>\n";
            xml << "      <stat name=\"read_accesses\" value=\"" << l2_reads_per << "\"/>\n";
            xml << "      <stat name=\"write_accesses\" value=\"" << l2_writes_per << "\"/>\n";
            xml << "      <stat name=\"read_misses\" value=\"" << l2_rmisses_per << "\"/>\n";
            xml << "      <stat name=\"write_misses\" value=\"" << l2_wmisses_per << "\"/>\n";
            xml << "      <stat name=\"conflicts\" value=\"0\"/>\n";
            /* 1.11.56: MEASURED, not an unsourced fraction of a
             * tautology. This read busy_cycles_/total_cycles_ * 0.5. Every
             * reachable caller passes the same value to setTotalCycles and
             * setBusyCycles, so the first factor is identically 1.0 and the
             * emitted number was the bare literal 0.5 -- "this L2 is 50% busy"
             * asserted about every run this simulator has ever produced, with
             * no source. (0.5 is the value in McPAT's own Xeon reference XML,
             * which is a description of a Xeon, not of a PIM element.)
             * The quantity is measurable and we already count it: accesses
             * per cycle at this cache instance. McPAT uses cachep.duty_cycle
             * only on the is_tdp branch of SharedCache::computeEnergy, where
             * it sets the peak-power access rate, so what moves is the
             * reported PEAK power of L2 (and L3 below) -- runtime dynamic is
             * driven by the access counts and does not change. Clamped to
             * [0,1] because McPAT reads it as a per-port rate. */
            const double l2_duty =
                (total_cycles_ > 0)
                    ? std::min(1.0, static_cast<double>(l2_reads_per + l2_writes_per)
                                        / static_cast<double>(total_cycles_))
                    : 0.0;
            xml << "      <stat name=\"duty_cycle\" value=\"" << l2_duty << "\"/>\n";
            /* 1.12.18: the L2's in-cache coherence directory, as McPAT
             * models one (SBT, merged_dir=1; Li et al., MICRO 2009). zsim's
             * L2 is non-terminal whenever an L1 sits below it, and its
             * MESITopCC keeps a sharer bitset per line for those L1s; McPAT
             * then widens every line by ceil(number_of_cores/8)*8 sharer
             * bits (sharedcache.cc, dir_overhead) and prices the home-node
             * accesses on top of the data accesses.
             *   writes = INV + INVX + FWD the L1 children received (the
             *            directory updated their sharer state), per instance
             *            as every other L2 count; McPAT's Xeon.xml: "the
             *            invalidates can be considered as writes".
             *   write misses = 0: zsim delivers an invalidate only to a line
             *            the directory tracks (inclusive hierarchy;
             *            MESIBottomCC::processInval asserts the line valid).
             *   reads = 0: the sharer bits are read on the line's own
             *            GETS/GETX, which the widened line already prices
             *            (every data access reads blockW*(1+dir_overhead));
             *            zsim exports no directory-only lookup to add.
             *   dir_duty_cycle: measured, directory accesses per cycle per
             *            instance, the duty_cycle construction above (TDP
             *            branch only). */
            const bool l2_dir_present = (config_.l1i_size_bytes > 0 || config_.l1d_size_bytes > 0);
            const bool l2_dir = l2_dir_present && coh_dir_enabled_;
            if (l2_dir_present && !coh_dir_enabled_ && diagnostics_live_)
                std::cout << "  [mcpat] L2 coherence directory: NOT PRICED by user "
                             "option (power.models.coherence_directory: false)" << std::endl;
            if (l2_dir) {
                const uint64_t l2_dir_wr_per = coh_l1_events_ / nl2;
                const double l2_dir_duty =
                    (total_cycles_ > 0)
                        ? std::min(1.0, static_cast<double>(l2_dir_wr_per)
                                            / static_cast<double>(total_cycles_))
                        : 0.0;
                xml << "      <param name=\"merged_dir\" value=\"1\"/>\n";
                /* 1.12.18 (sharer bits from the real
                 * child count): the L1s zsim hangs under each L2 -- its
                 * cache tree gives every parent children / parents of the
                 * "l1i|l1d" group (zsim init.cpp, childrenPerParent): 2 for a
                 * private L2 with L1I + L1D. The McPAT fork sizes the sharer
                 * bits from it (sharedcache.cc, dir_sharers). */
                const int l2_l1_per_core = (config_.l1i_size_bytes > 0 ? 1 : 0)
                                         + (config_.l1d_size_bytes > 0 ? 1 : 0);
                const int l2_kids = (num_l2s > 0)
                    ? (config_.num_cores * l2_l1_per_core + num_l2s - 1) / num_l2s : 0;
                if (config_.sharer_bits_from_children && l2_kids > 0)
                    xml << "      <param name=\"dir_sharers\" value=\"" << l2_kids << "\"/>\n";
                xml << "      <stat name=\"homenode_read_accesses\" value=\"0\"/>\n";
                xml << "      <stat name=\"homenode_write_accesses\" value=\"" << l2_dir_wr_per << "\"/>\n";
                xml << "      <stat name=\"homenode_read_misses\" value=\"0\"/>\n";
                xml << "      <stat name=\"homenode_write_misses\" value=\"0\"/>\n";
                xml << "      <stat name=\"dir_duty_cycle\" value=\"" << l2_dir_duty << "\"/>\n";
                if (diagnostics_live_) {
                    const int l1_per_core = (config_.l1i_size_bytes > 0 ? 1 : 0)
                                          + (config_.l1d_size_bytes > 0 ? 1 : 0);
                    pimid::debugStream(std::cout) << "  [mcpat] L2 directory (SBT merged_dir=1): "
                              << coh_l1_events_ << " directory writes (INV+INVX+FWD "
                                 "received by the L1s) over " << nl2
                              << " L2 instance(s) = " << l2_dir_wr_per
                              << " homenode writes each, dir_duty_cycle "
                              << l2_dir_duty << "; sharer bits/line "
                              << ((config_.sharer_bits_from_children && l2_kids > 0)
                                      ? static_cast<int>(std::ceil(l2_kids / 8.0)) * 8
                                      : static_cast<int>(std::ceil(config_.num_cores / 8.0)) * 8)
                              << ((config_.sharer_bits_from_children && l2_kids > 0)
                                      ? " (McPAT fork: ceil(dir_sharers/8)*8, dir_sharers = the "
                                      : " (McPAT: ceil(number_of_cores/8)*8 BY USER OPTION"
                                        " power.models.sharer_bits_from_children: false; zsim tracks ")
                              << (num_l2s > 0 ? (config_.num_cores * l1_per_core) / num_l2s : 0)
                              << " L1 children per L2; number_of_cores " << config_.num_cores
                              << " would give " << static_cast<int>(std::ceil(config_.num_cores / 8.0)) * 8
                              << "); priced by McPAT/CACTI at this "
                                 "node's " << config_.tech_node_nm << " nm, the cache's own node"
                              << std::endl;
                }
            }
            xml << "    </component>\n";
        }
    }

    // L3 cache (shared) -- skip if ALU-only or no L3
    if (has_l3) {
        xml << "    <component id=\"system.L3\" name=\"L3\">\n";
        // 1.9.10 fix: McPAT/CACTI cache_config field 1 is capacity in BYTES (as L2
        // above correctly emits). This path emitted MEGABYTES, so a 32MB LLC became a
        // "32-byte" array and CACTI's ArrayST::error_checking() rejected the geometry
        // (the standalone-L3 failure that forced host LLC to be literature-anchored).
        xml << "      <param name=\"L3_config\" value=\"" << config_.l3_size_bytes
            << "," << config_.cache_line_bytes << "," << pricedWays("L3", config_.l3_ways) << "," << config_.l3_banks
            << ",16," << config_.l3_latency_cycles << ",64,1\"/>\n";   /* 1.11.95: assoc/banks/latency from the run */
        xml << "      <param name=\"clockrate\" value=\"" << static_cast<int>(config_.core_clock_mhz) << "\"/>\n";
        xml << "      <param name=\"ports\" value=\"1,1,1\"/>\n";
        xml << "      <param name=\"device_type\" value=\"" << config_.device_type << "\"/>\n";  /* 1.11.49 (L69) */
        xml << "      <param name=\"buffer_sizes\" value=\"16,16,16,16\"/>\n";
        /* one instance (slice) of num_l3s: McPAT multiplies a homogeneous set's runtime dynamic by the instance count
         * (processor.cc), so the template carries one slice's share of the accesses (a request reaches one slice), and
         * the area of the arrays priced outside McPAT in the L3 (addExtraArray) per slice */
        const uint64_t nl3 = static_cast<uint64_t>(num_l3s);
        if (extraAreaMm2(ComponentType::L3_CACHE) > 0.0)
            xml << "      <param name=\"pimid_extra_area_mm2\" value=\"" << extraAreaMm2(ComponentType::L3_CACHE) / static_cast<double>(nl3) << "\"/>\n";
        xml << "      <stat name=\"read_accesses\" value=\"" << l3_reads_ / nl3 << "\"/>\n";
        xml << "      <stat name=\"write_accesses\" value=\"" << l3_writes_ / nl3 << "\"/>\n";
        xml << "      <stat name=\"read_misses\" value=\"" << l3_read_misses_ / nl3 << "\"/>\n";
        xml << "      <stat name=\"write_misses\" value=\"" << l3_write_misses_ / nl3 << "\"/>\n";
        xml << "      <stat name=\"conflicts\" value=\"0\"/>\n";
        /* 1.11.56: measured, same reasoning as the L2 above --
         * the old expression was busy_cycles_/total_cycles_ * 0.3, i.e. the
         * literal 0.3, and 0.3 was not even McPAT's own reference value for a
         * shared L3 (that XML uses 1). The L3 is shared, so its accesses are
         * not divided per core. */
        const double l3_duty =
            (total_cycles_ > 0)
                ? std::min(1.0, static_cast<double>((l3_reads_ + l3_writes_) / nl3)
                                    / static_cast<double>(total_cycles_))
                : 0.0;
        xml << "      <stat name=\"duty_cycle\" value=\"" << l3_duty << "\"/>\n";
        /* 1.12.18: the L3's in-cache directory, same SBT mapping as the
         * L2 above. Its children are the L2s when there are L2s, otherwise
         * the L1s; their INV + INVX + FWD are its writes. The L3 is shared,
         * so the count is not divided. */
        const bool l3_kids_l2 = (num_l2s > 0);
        const bool l3_dir_present = l3_kids_l2 ||
                            (config_.l1i_size_bytes > 0 || config_.l1d_size_bytes > 0);
        const bool l3_dir = l3_dir_present && coh_dir_enabled_;
        if (l3_dir_present && !coh_dir_enabled_ && diagnostics_live_)
            std::cout << "  [mcpat] L3 coherence directory: NOT PRICED by user "
                         "option (power.models.coherence_directory: false)" << std::endl;
        if (l3_dir) {
            const uint64_t l3_dir_wr = (l3_kids_l2 ? coh_l2_events_ : coh_l1_events_) / nl3;   // per slice, as the accesses
            const double l3_dir_duty =
                (total_cycles_ > 0)
                    ? std::min(1.0, static_cast<double>(l3_dir_wr)
                                        / static_cast<double>(total_cycles_))
                    : 0.0;
            xml << "      <param name=\"merged_dir\" value=\"1\"/>\n";
            /* 1.12.18 (sharer bits from the real child
             * count): zsim builds ONE L3 (caches = 1) whose children are
             * every L2, or every L1I and L1D when there is no L2. */
            const int l3_l1_per_core = (config_.l1i_size_bytes > 0 ? 1 : 0)
                                     + (config_.l1d_size_bytes > 0 ? 1 : 0);
            const int l3_kids = l3_kids_l2 ? num_l2s : config_.num_cores * l3_l1_per_core;
            if (config_.sharer_bits_from_children && l3_kids > 0)
                xml << "      <param name=\"dir_sharers\" value=\"" << l3_kids << "\"/>\n";
            xml << "      <stat name=\"homenode_read_accesses\" value=\"0\"/>\n";
            xml << "      <stat name=\"homenode_write_accesses\" value=\"" << l3_dir_wr << "\"/>\n";
            xml << "      <stat name=\"homenode_read_misses\" value=\"0\"/>\n";
            xml << "      <stat name=\"homenode_write_misses\" value=\"0\"/>\n";
            xml << "      <stat name=\"dir_duty_cycle\" value=\"" << l3_dir_duty << "\"/>\n";
            if (diagnostics_live_) {
                pimid::debugStream(std::cout) << "  [mcpat] L3 directory (SBT merged_dir=1): "
                          << l3_dir_wr << " directory writes (INV+INVX+FWD received by the "
                          << (l3_kids_l2 ? "L2s" : "L1s") << "), dir_duty_cycle "
                          << l3_dir_duty << "; sharer bits/line "
                          << ((config_.sharer_bits_from_children && l3_kids > 0)
                                  ? static_cast<int>(std::ceil(l3_kids / 8.0)) * 8
                                  : static_cast<int>(std::ceil(config_.num_cores / 8.0)) * 8)
                          << ((config_.sharer_bits_from_children && l3_kids > 0)
                                  ? " (McPAT fork: ceil(dir_sharers/8)*8, dir_sharers = the "
                                  : " (McPAT: ceil(number_of_cores/8)*8 BY USER OPTION"
                                    " power.models.sharer_bits_from_children: false; zsim tracks ")
                          << l3_kids << " " << (l3_kids_l2 ? "L2" : "L1")
                          << " children; number_of_cores " << config_.num_cores << " would give "
                          << static_cast<int>(std::ceil(config_.num_cores / 8.0)) * 8
                          << "); priced by McPAT/CACTI at this node's "
                          << config_.tech_node_nm << " nm, the cache's own node" << std::endl;
            }
        }
        xml << "    </component>\n";
    }

    // NoC -- N instances from noc_levels_ (or single legacy instance)
    if (!noc_levels_.empty()) {
        // N heterogeneous NoC instances
        for (size_t ni = 0; ni < noc_levels_.size(); ni++) {
            const auto& lvl = noc_levels_[ni];
            xml << "    <component id=\"system.noc" << ni << "\" name=\"noc" << ni << "\">\n";
            xml << "      <param name=\"clockrate\" value=\"" << static_cast<int>(lvl.clock_mhz) << "\"/>\n";
            xml << "      <param name=\"vdd\" value=\"0\"/>\n";
            xml << "      <param name=\"power_gating_vcc\" value=\"-1\"/>\n";
            xml << "      <param name=\"type\" value=\"" << lvl.type << "\"/>\n";
            xml << "      <param name=\"horizontal_nodes\" value=\"" << lvl.horizontal_nodes << "\"/>\n";
            xml << "      <param name=\"vertical_nodes\" value=\"" << lvl.vertical_nodes << "\"/>\n";
            /* 1.11.92 (F3): with has_global_link=0 McPAT builds no links for
             * router levels, so their wires carried no energy or area.
             * 1.12.18 (make the power model complete, mcpat
             * and cacti wire modelling should be applied at the most
             * appropriate places): FIXED for the links. Each level's up-links
             * (and each pure pass-through level) arrive here as their own
             * LINKS-ONLY instance -- routers_present=0, has_global_link=1, an
             * explicit per-link length or a TSV, and their own measured
             * link_traversals -- so McPAT's one-access-count-per-instance
             * limit no longer forces links and routers to share a count. The
             * router instances keep has_global_link=0 and are priced exactly
             * as before. (1.12.231): a node built as part of a link is not a
             * router instance at all; its links are priced here. */
            xml << "      <param name=\"has_global_link\" value=\"" << lvl.has_global_link << "\"/>\n";
            xml << "      <param name=\"routers_present\" value=\"" << lvl.routers_present << "\"/>\n";   /* 1.12.18 */
            xml << "      <param name=\"link_kind\" value=\"" << lvl.link_kind << "\"/>\n";
            xml << "      <param name=\"link_span_area_mm2\" value=\"" << lvl.link_span_area_mm2 << "\"/>\n";
            xml << "      <param name=\"link_parent_regions\" value=\"" << lvl.link_parent_regions << "\"/>\n";
            xml << "      <param name=\"link_span_processor\" value=\"" << lvl.link_span_processor << "\"/>\n";   /* 1.12.23 */
            if (lvl.bus_arbiter_ports > 0)   /* (1.12.259): a bus level's arbiter */
                xml << "      <param name=\"bus_arbiter_ports\" value=\"" << lvl.bus_arbiter_ports << "\"/>\n";
            if (lvl.link_kind == 1 && lvl.tsv_vdd > 0.0)   /* the TSV interface supply */
                xml << "      <param name=\"tsv_vdd\" value=\"" << lvl.tsv_vdd << "\"/>\n";
            if (lvl.link_activity >= 0.0)   /* measured wire activity */
                xml << "      <param name=\"link_activity\" value=\"" << lvl.link_activity << "\"/>\n";
            if (lvl.link_kind == 2)   /* channel I/O energy of an off-package link */
                xml << "      <param name=\"link_io_pj_per_bit\" value=\"" << lvl.link_io_pj_per_bit << "\"/>\n";
            xml << "      <param name=\"tech_node\" value=\"" << lvl.tech_node_nm << "\"/>\n";
            xml << "      <param name=\"link_throughput\" value=\"1\"/>\n";
            xml << "      <param name=\"link_latency\" value=\"1\"/>\n";
            xml << "      <param name=\"input_ports\" value=\"" << lvl.input_ports << "\"/>\n";
            xml << "      <param name=\"output_ports\" value=\"" << lvl.output_ports << "\"/>\n";
            xml << "      <param name=\"virtual_channel_per_port\" value=\""
                << std::max(1, (lvl.vcs_per_port > 0) ? lvl.vcs_per_port : config_.noc_vcs_per_vnet) << "\"/>\n";   /* 1.11.97: vnets x VCs the fabric built */
            /* 1.11.93: the depth Garnet BUILT (lvl.vc_buffer_entries: the
             * configured noc.buffers_per_vc raised to one whole data packet,
             * 5 at 576 b / 128 b), which is the buffer the simulation ran on;
             * 1.11.92 priced the configured 2 and only printed the built 5.
             * The configured depth only where the built one is unknown. */
            xml << "      <param name=\"input_buffer_entries_per_vc\" value=\""
                << std::max(1, (lvl.vc_buffer_entries > 0) ? lvl.vc_buffer_entries
                                                           : config_.noc_vc_buffer_size)
                << "\"/>\n";
            xml << "      <param name=\"flit_bits\" value=\"" << lvl.flit_bits << "\"/>\n";
            xml << "      <param name=\"chip_coverage\" value=\"" << lvl.chip_coverage << "\"/>\n";
            /* 1.11.50 (L74): per-level family scope -- see NoCLevelConfig. */
            xml << "      <param name=\"on_dram_die\" value=\"" << lvl.on_dram_die << "\"/>\n";
            if (lvl.router_stages > 1)   /* the router's pipeline depth (1 = McPAT's default) */
                xml << "      <param name=\"router_stages\" value=\"" << lvl.router_stages << "\"/>\n";
            if (lvl.clock_root_shared)   /* its stops' clock roots are another level's */
                xml << "      <param name=\"clock_root_shared\" value=\"1\"/>\n";
            xml << "      <param name=\"link_routing_over_percentage\" value=\"0.5\"/>\n";
            xml << "      <stat name=\"total_accesses\" value=\"" << lvl.total_accesses << "\"/>\n";
            if (lvl.link_traversals >= 0)   /* 1.12.18: the links' own activity */
                xml << "      <stat name=\"link_traversals\" value=\"" << lvl.link_traversals << "\"/>\n";
            if (lvl.tsv_die_crossings >= 0)
                xml << "      <stat name=\"tsv_die_crossings\" value=\"" << lvl.tsv_die_crossings << "\"/>\n";
            xml << "      <stat name=\"duty_cycle\" value=\"" << lvl.duty_cycle << "\"/>\n";
            xml << "    </component>\n";
        }
    } else if (config_.has_noc) {
        // Single legacy NoC instance
        int grid = static_cast<int>(std::sqrt(config_.num_cores));
        if (grid < 1) grid = 1;
        int noc_type = (config_.noc_topology == 2) ? 0 : 1;  // bus=0, else router=1
        /* 1.11.57 (latent C018): THE SUBSTITUTION ANNOUNCES ITSELF NOW.
         *
         * WHAT WAS WRONG. When no NoC activity had been supplied this branch
         * silently fell back to `mc_reads_ + mc_writes_` and emitted the
         * result as the fabric's total_accesses and duty cycle -- a number
         * that looks in every way like a measurement of the network and is
         * not one. It is wrong twice over. It is the wrong POPULATION:
         * memory-controller transactions are the subset of traffic that
         * reached DRAM, while a fabric also carries PE-to-PE, cache-to-cache
         * and control packets that never touch an MC. And it is the wrong
         * UNIT: McPAT charges a router access per traversal, so a packet
         * crossing N routers is N accesses -- which is why the live
         * per-level path in main.cpp feeds total_hops and not packet counts,
         * and why that change measured a 2.04x difference. Substituting MC
         * transactions understates router activity on both counts at once.
         *
         * WHY IT WAS INVISIBLE. This entire `else if (config_.has_noc)`
         * branch is unreachable. Every reachable construction that sets
         * has_noc also calls setNoCLevels() with a non-empty vector, which
         * routes to the per-level branch above: device scope gates both on
         * the same `num_pes > 1 || hierarchy_enabled` condition, the co-sim
         * and probe paths always call it, and the host sets has_noc = false
         * and takes the stub below. setNoCActivity() has no caller in src/ at
         * all, so noc_activity_.total_packets is 0 in every run -- meaning
         * the ternary has only ever been capable of selecting the fallback,
         * in a branch nothing enters.
         *
         * ANNOUNCED RATHER THAN REFUSED. Emitting 0 accesses would be its own
         * fabrication (a NoC that carried nothing), and refusing would fail a
         * legacy path that a caller may deliberately want as a coarse
         * estimate. So the substitution stands and says what it is, once per
         * wrapper. If the path is ever made live, the correct repair is to
         * call setNoCLevels() with measured traversals -- not to trust this
         * number. */
        uint64_t noc_accesses = noc_activity_.total_packets;
        if (noc_accesses == 0) {
            noc_accesses = mc_reads_ + mc_writes_;
            /* 1.11.60: diagOnce(). This is the second
             * message the audit caught stating the negative of the truth: at
             * initialize() mc_reads_/mc_writes_ are 0, so it reported the
             * substitution as "(0 reads + 0 writes = 0)" and then went silent
             * for the pass that had the real transaction counts. */
            if (diagOnce(warned_noc_substitution_)) {
                std::cerr << "[power] WARNING: legacy single-NoC path has NO "
                             "measured NoC activity; SUBSTITUTING "
                             "memory-controller transactions ("
                          << mc_reads_ << " reads + " << mc_writes_
                          << " writes = " << noc_accesses
                          << ") as the fabric's total_accesses. This is NOT a "
                             "measurement of the NoC: MC transactions exclude "
                             "all traffic that never reaches DRAM, and McPAT "
                             "charges one router access per TRAVERSAL while "
                             "this counts whole transactions -- so NoC dynamic "
                             "power below is understated on both counts. Supply "
                             "setNoCLevels() with measured traversals to price "
                             "the fabric properly." << std::endl;
            }
        }
        double noc_duty_cycle = (total_cycles_ > 0)
            ? static_cast<double>(noc_accesses) / total_cycles_
            : 0.0;

        xml << "    <component id=\"system.noc0\" name=\"noc0\">\n";
        xml << "      <param name=\"clockrate\" value=\"" << static_cast<int>(config_.core_clock_mhz) << "\"/>\n";
        xml << "      <param name=\"vdd\" value=\"0\"/>\n";
        xml << "      <param name=\"power_gating_vcc\" value=\"-1\"/>\n";
        xml << "      <param name=\"type\" value=\"" << noc_type << "\"/>\n";
        xml << "      <param name=\"horizontal_nodes\" value=\"" << grid << "\"/>\n";
        xml << "      <param name=\"vertical_nodes\" value=\"" << grid << "\"/>\n";
        xml << "      <param name=\"has_global_link\" value=\"0\"/>\n";
        xml << "      <param name=\"link_throughput\" value=\"1\"/>\n";
        xml << "      <param name=\"link_latency\" value=\"1\"/>\n";
        xml << "      <param name=\"input_ports\" value=\"5\"/>\n";
        xml << "      <param name=\"output_ports\" value=\"5\"/>\n";
        xml << "      <param name=\"virtual_channel_per_port\" value=\""
            << std::max(1, config_.noc_vcs_per_vnet) << "\"/>\n";
        xml << "      <param name=\"input_buffer_entries_per_vc\" value=\""
            << std::max(1, config_.noc_vc_buffer_size) << "\"/>\n";
        xml << "      <param name=\"flit_bits\" value=\"128\"/>\n";
        xml << "      <param name=\"chip_coverage\" value=\"1\"/>\n";
        xml << "      <param name=\"link_routing_over_percentage\" value=\"0.5\"/>\n";
        xml << "      <stat name=\"total_accesses\" value=\"" << noc_accesses << "\"/>\n";
        xml << "      <stat name=\"duty_cycle\" value=\"" << noc_duty_cycle << "\"/>\n";
        xml << "    </component>\n";
    } else {
        // Minimal NoC stub -- McPAT's positional XML parser requires at least 1 NoC
        // component to correctly offset to the MC section
        xml << "    <component id=\"system.noc0\" name=\"noc0\">\n";
        xml << "      <param name=\"clockrate\" value=\"" << static_cast<int>(config_.core_clock_mhz) << "\"/>\n";
        xml << "      <param name=\"vdd\" value=\"0\"/>\n";
        xml << "      <param name=\"power_gating_vcc\" value=\"-1\"/>\n";
        xml << "      <param name=\"type\" value=\"0\"/>\n";
        xml << "      <param name=\"horizontal_nodes\" value=\"1\"/>\n";
        xml << "      <param name=\"vertical_nodes\" value=\"1\"/>\n";
        xml << "      <param name=\"has_global_link\" value=\"0\"/>\n";
        xml << "      <param name=\"link_throughput\" value=\"1\"/>\n";
        xml << "      <param name=\"link_latency\" value=\"1\"/>\n";
        xml << "      <param name=\"input_ports\" value=\"1\"/>\n";
        xml << "      <param name=\"output_ports\" value=\"1\"/>\n";
        xml << "      <param name=\"flit_bits\" value=\"64\"/>\n";
        xml << "      <param name=\"chip_coverage\" value=\"0\"/>\n";
        xml << "      <param name=\"link_routing_over_percentage\" value=\"0\"/>\n";
        xml << "      <stat name=\"total_accesses\" value=\"0\"/>\n";
        xml << "      <stat name=\"duty_cycle\" value=\"0\"/>\n";
        xml << "    </component>\n";
    }

    // Memory controller -- uses actual mc_reads_/mc_writes_ and mc_tech_ params
    xml << "    <component id=\"system.mc\" name=\"mc\">\n";
    /* 1.11.19: ONE BACKEND MODEL, THREE INTERFACE
     * TIERS. The backend is always type=0 -- McPAT's Cadence full-MC fit --
     * so every placement on the ladder is priced on the same basis and the
     * placement study stays iso-model. Only the DRIVER varies with where
     * the controller physically sits:
     *
     *   subarray..chip (on-die)  withPHY=0            no driver at all
     *   logic-die / channel      withPHY=1, class=1   interposer/TSV
     *   rank+ / host MC          withPHY=1, class=0   off-package DDR
     *
     * This REPLACES the 1.11.15/1.11.16 shape, which expressed "no PHY" as
     * type=1 -- that also silently swapped the BACKEND cost model (embedded
     * DDR3-Lite fit, ~15x area drop at 22nm), so an on-die MC was compared
     * against a rank MC on two different curves. memoryctrl.cc now honors
     * withPHY for type=0 (it used to ignore it there). */
    xml << "      <param name=\"type\" value=\"0\"/>\n";
    xml << "      <param name=\"mc_clock\" value=\"" << static_cast<int>(config_.mc_clock_mhz) << "\"/>\n";
    xml << "      <param name=\"vdd\" value=\"0\"/>\n";
    xml << "      <param name=\"power_gating_vcc\" value=\"-1\"/>\n";
    xml << "      <param name=\"peak_transfer_rate\" value=\"" << mc_tech_.peak_transfer_rate << "\"/>\n";
    /* The structural numbers come from MCTechParams (the published
     * per-channel controller, see its declaration); the run says once per
     * structure what it priced. */
    if (diagnostics_live_) {
        const int nq = std::max(1, mc_tech_.req_window_queues_per_channel);
        std::ostringstream d;
        d << "  [power] memory-controller structure (McPAT front end, per controller): "
          << mc_tech_.memory_channels_per_mc << " channel, " << mc_tech_.banks_served << " bank(s) served; request window "
          << nq << " queues x " << (mc_tech_.req_window_size_per_channel + nq - 1) / nq << " entries";
        if (mc_tech_.unified_queues && mc_tech_.write_queue_entries > 0)   // (1.12.266): a deeper write queue (posted writes)
            d << " (one read, one write: unified; a read queue of " << (mc_tech_.req_window_size_per_channel - mc_tech_.write_queue_entries)
              << " and a write queue of " << mc_tech_.write_queue_entries << " entries, priced at their mean depth)";
        else if (mc_tech_.unified_queues) d << " (one read, one write: unified)";
        else if (nq > 1) d << " (" << nq / 2 << " read, " << nq - nq / 2 << " write: one of each per bank)";
        d << ", each a CAM on ";
        if (mc_tech_.req_cam_tag_bits > 0)
            d << "the " << mc_tech_.req_cam_tag_bits << "-bit " << (mc_tech_.req_cam_field.empty() ? std::string("address") : mc_tech_.req_cam_field);
        else d << "the " << mc_tech_.addressbus_width << "-bit address and the opcode";
        d << " with its own arbiter";
        if (!mc_tech_.unified_queues && nq > 1)
            d << " (the queues' storage priced as one array of " << mc_tech_.req_window_size_per_channel << " entries)";
        std::ostringstream bufs;   // (1.12.266): a write buffer deeper than the read buffer (posted writes)
        if (mc_tech_.write_buffer_size_per_channel > 0)
            bufs << "a " << mc_tech_.io_buffer_size_per_channel << "-entry read buffer and a "
                 << mc_tech_.write_buffer_size_per_channel << "-entry write buffer (its posted writes' lines)";
        else bufs << mc_tech_.io_buffer_size_per_channel << "-entry read and write buffers";
        d << "; " << bufs.str() << "; " << mc_tech_.block_size_bytes
          << " B transactions -- " << (mc_tech_.unified_queues ? "the PARE controller of Green et al., MICRO 2026, Sec. V-A"
                                                                : "the conventional sorting FR-FCFS controller of Green et al., PARE, MICRO 2026, Sec. IV")
          << pimid::provLabel(" (DERIVED: the SMC's per-bank queues carried to the bank count of the channel served; the"
                              " serviced-request queue depth taken as the input queue's 32; the buffers' entries are McPAT's bus"
                              " words; a memory without a row buffer compares the line address; element controllers at the mean"
                              " bank count of their regions)");
        if (d.str() != mc_structure_said_) {
            std::cout << d.str() << std::endl;
            mc_structure_said_ = d.str();
        }
    }
    xml << "      <param name=\"block_size\" value=\"" << mc_tech_.block_size_bytes << "\"/>\n";
    xml << "      <param name=\"number_mcs\" value=\"" << mc_tech_.number_mcs << "\"/>\n";
    xml << "      <param name=\"memory_channels_per_mc\" value=\""
        << mc_tech_.memory_channels_per_mc << "\"/>\n";
    xml << "      <param name=\"number_ranks\" value=\"" << mc_tech_.number_ranks << "\"/>\n";
    /* 1.11.19: the interface tier (see the type comment above). */
    xml << "      <param name=\"withPHY\" value=\""
        << (config_.mc_phy_tier == SystemConfig::MCPhyTier::NONE ? 0 : 1) << "\"/>\n";
    xml << "      <param name=\"background_fraction\" value=\"" << config_.mc_background_fraction << "\"/>\n";   /* 1.11.98: 0 when the controller is measured */
    xml << "      <param name=\"phy_class\" value=\""
        << (config_.mc_phy_tier == SystemConfig::MCPhyTier::INTERPOSER ? 1 : 0) << "\"/>\n";
    if (mc_tech_.phy_static_external)   // (1.12.209): the PHY's static power is the caller's measured idle
        xml << "      <param name=\"phy_static_external\" value=\"1\"/>\n";
    if (mc_tech_.phy_pj_bit_rd > 0.0 && mc_tech_.phy_pj_bit_wr > 0.0) {   // (1.12.132)
        xml << "      <param name=\"phy_pj_bit_rd\" value=\"" << mc_tech_.phy_pj_bit_rd << "\"/>\n";
        xml << "      <param name=\"phy_pj_bit_wr\" value=\"" << mc_tech_.phy_pj_bit_wr << "\"/>\n";
    }
    /* 1.11.19: state the interface class explicitly
     * instead of riding McPAT's default. XML_Parse defaults LVDS=true, which
     * is why the code path yields ~2.2 pJ/bit while docs/changelog.md:2088
     * cited ~9 (the non-LVDS branch). A differential memory PHY is the
     * right class for every DDR-family part we model, so the value is the
     * same -- but it is now SAID, and the cited figure is reproducible. */
    xml << "      <param name=\"LVDS\" value=\"1\"/>\n";
    xml << "      <param name=\"req_window_size_per_channel\" value=\""
        << mc_tech_.req_window_size_per_channel << "\"/>\n";   // 1.11.56 (C008)
    xml << "      <param name=\"IO_buffer_size_per_channel\" value=\""
        << mc_tech_.io_buffer_size_per_channel << "\"/>\n";     // 1.11.56 (C008)
    if (mc_tech_.write_buffer_size_per_channel > 0)   // (1.12.266): posted writes' lines
        xml << "      <param name=\"write_buffer_size_per_channel\" value=\""
            << mc_tech_.write_buffer_size_per_channel << "\"/>\n";
    xml << "      <param name=\"req_window_queues_per_channel\" value=\""
        << mc_tech_.req_window_queues_per_channel << "\"/>\n";
    /* (1.12.249): a host controller's per-bank queues are one array of all their entries (their area and leakage). */
    xml << "      <param name=\"req_window_shared\" value=\""
        << ((!mc_tech_.unified_queues && mc_tech_.req_window_queues_per_channel > 1) ? 1 : 0) << "\"/>\n";
    xml << "      <param name=\"req_cam_tag_bits\" value=\""
        << mc_tech_.req_cam_tag_bits << "\"/>\n";
    xml << "      <param name=\"databus_width\" value=\"" << mc_tech_.databus_width << "\"/>\n";
    xml << "      <param name=\"addressbus_width\" value=\""
        << mc_tech_.addressbus_width << "\"/>\n";               // 1.11.56 (C008)
    /* The counts are the TOTALS over every controller (number_mcs of them). McPAT prices the controllers'
     * runtime dynamic (front end, transaction engine, PHY, command operations) from these counts once, for all of
     * them: processor.cc scales the MC's runtime power by 1 / execution time and multiplies only its leakage by
     * number_mcs, and the background term already carries number_mcs. A per-controller count (total / number_mcs,
     * as emitted before) priced one controller's share of the traffic: a device with 48 element controllers was
     * charged 1/48 of its controllers' traffic energy. The clock network's activity is per controller and divides
     * by number_mcs itself (memoryctrl.cc). */
    xml << "      <stat name=\"memory_accesses\" value=\"" << (mc_reads_ + mc_writes_) << "\"/>\n";
    xml << "      <stat name=\"memory_reads\" value=\"" << mc_reads_ << "\"/>\n";
    xml << "      <stat name=\"memory_writes\" value=\"" << mc_writes_ << "\"/>\n";
    xml << "      <stat name=\"pimid_command_ops\" value=\"" << mc_command_ops_ << "\"/>\n";   // 1.12.18
    xml << "    </component>\n";

    // NIU -- mandatory stub
    xml << "    <component id=\"system.niu\" name=\"niu\">\n";
    xml << "      <param name=\"type\" value=\"1\"/>\n";
    xml << "      <param name=\"clockrate\" value=\"350\"/>\n";
    xml << "      <param name=\"vdd\" value=\"0\"/>\n";
    xml << "      <param name=\"power_gating_vcc\" value=\"-1\"/>\n";
    xml << "      <param name=\"number_units\" value=\"0\"/>\n";
    xml << "      <stat name=\"duty_cycle\" value=\"0\"/>\n";
    xml << "      <stat name=\"total_load_perc\" value=\"0\"/>\n";
    xml << "    </component>\n";

    // PCIe -- active when co-sim transfers present, otherwise stub.
    // 1.11.7: clock from the configured link (350 was a hardwired literal),
    // measured bytes + per-link-type pJ/bit drive the dynamic term inside
    // the fork (iocontrollers.cc) -- zero traffic = zero link dynamic.
    {
        /* 1.11.56: the 350 is UNSOURCED and was silent. It is
         * McPAT's historical niu/pcie stub clock, not a property of any link
         * this tree models, and the link controller's digital dynamic power
         * scales linearly with it -- for a gen5/CXL link whose derived
         * controller clock is 1000 MHz, falling back to 350 prices that
         * controller at 0.35x. One caller derives the clock and warns
         * (the co-sim path); the dual-McPAT HOST site does not set
         * link_clock_mhz at all, so the fallback fires there on every system
         * -scope run with a host node and power.pcie.enabled. We cannot fix
         * that caller from here, and we will not present its result as
         * priced: say what stood in, name what it governs, once. */
        int link_clk = pcie_stats_.link_clock_mhz;
        /* 1.12.18: a D2D class (lane rate given) with no clock leaves the
         * clock to McPAT, which derives it from the UCIe parameters. */
        const bool mcpat_derives_clock = (link_clk <= 0 && pcie_stats_.lane_rate_gts > 0.0);
        if (mcpat_derives_clock) {
            link_clk = 0;
        } else if (link_clk <= 0) {
            link_clk = 350;
            /* 1.11.60: diagOnce(). pcie_stats_ is set
             * by setPCIeStats() after initialize(), so number_units was 0 on
             * the pass that held the latch and this note could not fire. */
            if (pcie_stats_.number_units > 0 && diagOnce(warned_link_clock_)) {
                std::cerr << "[McPATWrapper] WARNING: no link controller clock was "
                             "supplied for link type '" << pcie_stats_.link_type_name
                          << "'; the " << pimid::provLabel("UNSOURCED ") << "350 MHz literal is in force. The "
                             "link controller's digital dynamic power scales "
                             "linearly with this clock." << std::endl;
            }
        }
        xml << "    <component id=\"system.pcie\" name=\"pcie\">\n";
        xml << "      <param name=\"type\" value=\"1\"/>\n";
        /* 1.11.29 step 1: from the link CLASS, not a literal. */
        const bool has_serdes = linkHasSerDes(pcie_stats_.link_type_name);
        xml << "      <param name=\"withPHY\" value=\"" << (has_serdes ? 1 : 0)
            << "\"/>\n";
        /* 1.11.29 step 3: the class's own signalling rate, not PCIe 2.0's. */
        const double lane_gbps = linkSerDesLaneGbps(pcie_stats_.link_type_name);
        if (lane_gbps > 0.0) {
            xml << "      <param name=\"serdes_lane_gbps\" value=\"" << lane_gbps
                << "\"/>\n";
        } else if (has_serdes &&   /* 1.12.18: no SerDes, no SerDes rate to warn about */
                   pcie_stats_.number_units > 0 && diagOnce(warned_link_class_)) {
            /* 1.11.60: diagOnce(); same reason as the
             * link clock note above. */
            /* 1.11.56: a link type this table cannot name gets
             * McPAT's historical 4 Gb/s (PCIe 2.0) SerDes rate, silently. The
             * bare name "pcie" -- which is PCIeStats' own default, and what
             * the host site leaves in place -- matches no prefix here, so a
             * host link is priced at PCIe 2.0 while the report calls it
             * whatever the run configured. Not repaired here (the rate is
             * only knowable from the class); said. */
            std::cerr << "[McPATWrapper] WARNING: link type '"
                      << pcie_stats_.link_type_name << "' names no known SerDes "
                         "class, so serdes_lane_gbps is not emitted and McPAT's "
                         "historical 4 Gb/s (PCIe 2.0) rate prices this link."
                      << std::endl;
        }
        xml << "      <param name=\"clockrate\" value=\"" << link_clk << "\"/>\n";
        xml << "      <param name=\"vdd\" value=\"0\"/>\n";
        xml << "      <param name=\"power_gating_vcc\" value=\"-1\"/>\n";
        xml << "      <param name=\"number_units\" value=\"" << pcie_stats_.number_units << "\"/>\n";
        xml << "      <param name=\"num_channels\" value=\"" << pcie_stats_.num_channels << "\"/>\n";
        xml << "      <stat name=\"duty_cycle\" value=\"" << pcie_stats_.duty_cycle << "\"/>\n";
        xml << "      <stat name=\"total_load_perc\" value=\"" << pcie_stats_.total_load_perc << "\"/>\n";
        xml << "      <stat name=\"transferred_bytes\" value=\"" << pcie_stats_.transferred_bytes << "\"/>\n";
        xml << "      <stat name=\"link_pj_per_bit\" value=\"" << pcie_stats_.link_pj_per_bit << "\"/>\n";
        /* (serial links calibrated): the idle link is priced (L0 SerDes; UCIe clock-gated). */
        xml << "      <param name=\"link_idle_l0\" value=\"1\"/>\n";
        xml << "      <param name=\"link_ctrl_published\" value=\"1\"/>\n";   // (link controller logic priced)
        xml << "      <param name=\"link_l0_idle_s\" value=\"" << pcie_stats_.link_l0_idle_s << "\"/>\n";
        xml << "      <param name=\"link_l1_exits\" value=\"" << pcie_stats_.link_l1_exits << "\"/>\n";
        xml << "      <param name=\"link_l1_exit_s\" value=\"" << pcie_stats_.link_l1_exit_s << "\"/>\n";
        /* 1.12.18: UCIe link class parameters (iocontrollers.cc, PIMID 1.12.18). */
        xml << "      <param name=\"link_class\" value=\"" << pcie_stats_.link_class << "\"/>\n";
        if (pcie_stats_.lane_rate_gts > 0.0) {
            xml << "      <param name=\"lanes\" value=\"" << pcie_stats_.num_channels << "\"/>\n";
            xml << "      <param name=\"lane_rate_gts\" value=\"" << pcie_stats_.lane_rate_gts << "\"/>\n";
        }
        if (pcie_stats_.link_class == 1) {
            xml << "      <param name=\"ucie_package\" value=\"" << pcie_stats_.ucie_package << "\"/>\n";
            xml << "      <param name=\"phy_pj_per_bit\" value=\"" << pcie_stats_.phy_pj_per_bit << "\"/>\n";
            xml << "      <param name=\"link_energy_end\" value=\"" << (pcie_stats_.link_energy_end ? 1 : 0) << "\"/>\n";
            /* 1.12.18: the die's process node for the two-node UCIe rows (0 = McPAT's run node) */
            xml << "      <param name=\"link_node_nm\" value=\"" << pcie_stats_.link_node_nm << "\"/>\n";
        }
        xml << "    </component>\n";
    }

    // Flash controller -- mandatory stub
    xml << "    <component id=\"system.flashc\" name=\"flashc\">\n";
    xml << "      <param name=\"number_flashcs\" value=\"0\"/>\n";
    xml << "      <param name=\"type\" value=\"1\"/>\n";
    xml << "      <param name=\"withPHY\" value=\"1\"/>\n";
    xml << "      <param name=\"peak_transfer_rate\" value=\"200\"/>\n";
    xml << "      <param name=\"vdd\" value=\"0\"/>\n";
    xml << "      <param name=\"power_gating_vcc\" value=\"-1\"/>\n";
    xml << "      <stat name=\"duty_cycle\" value=\"0\"/>\n";
    xml << "    </component>\n";

    xml << "  </component>\n";
    xml << "</component>\n";

    return xml.str();
}

} // namespace pimid

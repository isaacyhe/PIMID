#include "common/debug_checks.h"
#include "power/cacti_io_wrapper.h"   // 1.11.40 (N8): harnessed IO model
#include <iostream>
#include "memory/ramulator_wrapper.h"
#include "params/part_records.h"   // 1.11.101 (step 2): presets, channels, dies and the energy model's part facts come from the record
#include <iostream>
#include <fstream>
#include <sstream>
#include <cmath>
#include <algorithm>
#include <cstdlib>
#include <set>
#include <yaml-cpp/yaml.h>

// Include Ramulator headers
#include "base/base.h"
#include "base/request.h"
#include "memory_system/memory_system.h"
#include "base/factory.h"
#include "dram/pimid_org_probe.h"   // 1.11.66: C++17-safe window onto the live IDRAM organization
#include "dram/pimid_energy.h"   // 1.9.10: Ramulator2-resident intensive energy layer

namespace pimid {

RamulatorWrapper::RamulatorWrapper(const std::string& config_path, const std::string& dram_type)
    : config_path_(config_path),
      capacity_(0),
      bandwidth_(0),
      channels_(1),
      ranks_per_channel_(1),
      banks_per_rank_(8),
      total_reads_(0),
      total_writes_(0),
      cached_read_energy_(0.0),
      cached_write_energy_(0.0),
      cached_leakage_power_(0.0),
      last_energy_update_(0),
      current_cycle_(0),
      pim_enabled_(false),
      dram_type_(dram_type),
      dram_arch_(nullptr),
      bandwidth_tracker_(nullptr),
      internal_network_(nullptr),
      pim_plugin_(nullptr) {
    /* 1.11.67: start from the run-wide knobs when main has recorded them, so
     * an instance constructed at a site that never calls applyDramKnobs()
     * still describes the part this run simulates. The setters are used
     * (not raw assignment) so the grade is validated the same way here. */
    if (s_run_knobs_set_) {
        device_width_ = s_run_device_width_;       // before dram_arch_ exists: plain record
        ddr5_grade_mtps_ = s_run_ddr5_grade_mtps_;  // validated once in setRunWideKnobs()
        temperature_k_ = s_run_temperature_k_;
        energy_term_override_pJ_per_bit_ = s_run_termination_pj_per_bit_;
    }
}

bool        RamulatorWrapper::s_run_knobs_set_ = false;
std::string RamulatorWrapper::s_run_device_width_;
int         RamulatorWrapper::s_run_ddr5_grade_mtps_ = 0;   // 1.12.18: 0 = the part record's grade (was the literal 4800)
int         RamulatorWrapper::s_run_temperature_k_ = 358;
double      RamulatorWrapper::s_run_termination_pj_per_bit_ = -1.0;

std::string RamulatorWrapper::refreshKindYaml(const std::string& tech, const std::string& before, const std::string& after) {   // (1.14.30)
    std::string t = tech;
    std::transform(t.begin(), t.end(), t.begin(), ::toupper);
    if (t != "DDR5" || !pimid::params::hasDramPartRecord(t) || pimid::params::dramPartRecord(t).refresh_kind != "fine") return "";
    return before + "pimid_fine_refresh: true" + after;
}

std::string RamulatorWrapper::recordTimingOverrideYaml(const std::string& tech, const std::string& before, const std::string& after) {
    /* 1.12.25: a record that carries tRFC bases (DDR3) times its refresh at the selected one: Ramulator's
     * own tRFC table is JESD79-3E's (4 Gb 300 ns), so the record's value is written as a timing override
     * (DDR3.cpp set_timing_vals: a 'tRFC' in ns replaces the table, JEDEC-rounded to whole clocks). */
    std::string t = tech;
    std::transform(t.begin(), t.end(), t.begin(), ::toupper);
    if (!pimid::params::hasDramPartRecord(t) && t != "DDR3") return "";
    const pimid::params::DramPartRecord& rec = pimid::params::dramPartRecord(t);
    if (rec.trfc_basis.empty() || rec.idd.by_grade.empty()) return "";
    std::ostringstream o;
    o << before << "tRFC: " << rec.idd.by_grade.begin()->second.trfc_ns << after;
    return o.str();
}

std::string RamulatorWrapper::refreshTemperatureYaml(const std::string& tech, int temperature_k,
                                                     const std::string& before, const std::string& after) {
    /* (1.12.86): the replayed controller's refresh count is what the run prices (refresh "charged as counted"),
     * so the controller has to refresh at the rate the temperature requires. Before this, the ladder moved
     * only the datasheet-duty figure printed beside the count: above 85 C the background's standby share
     * shrank by the doubled duty while the counted refresh stayed at the nominal rate. Needs the part's
     * facts registered (initialize() does that before any config is emitted). */
    std::string t = tech;
    std::transform(t.begin(), t.end(), t.begin(), ::toupper);
    if (Ramulator::pimid_energy::partFactsMap().count(Ramulator::pimid_energy::baseTech(t)) == 0) return "";
    const double f = Ramulator::pimid_energy::refreshTempFactor(t, temperature_k);
    if (!(f > 0.0) || f >= 1.0) return "";
    std::ostringstream o;
    o << before << "trefi_factor: " << f << after;
    return o.str();
}

int RamulatorWrapper::runDdr5GradeMTs() {   // 1.12.18
    if (s_run_knobs_set_ && s_run_ddr5_grade_mtps_ > 0) return s_run_ddr5_grade_mtps_;
    return pimid::params::dramRecordGradeMTs("DDR5");
}

void RamulatorWrapper::setRunWideKnobs(const std::string& device_width, int ddr5_grade_mtps,
                                       int temperature_k, double termination_pj_per_bit) {
    if (ddr5_grade_mtps != 0 && ddr5_grade_mtps != 3200 && ddr5_grade_mtps != 4000 && ddr5_grade_mtps != 4800 && ddr5_grade_mtps != 5600) {   // 1.11.101: 0 = unset, the record's grade
        // Same refusal as setDdr5SpeedGrade(): the grade names a part this tree holds.
        RamulatorWrapper probe("", "DDR5");
        probe.setDdr5SpeedGrade(ddr5_grade_mtps);   // prints the FATAL and exits 2
    }
    /* 1.11.76: THE TWO KNOBS IN THIS FUNCTION ARE NOW
     * HELD TO THE SAME STANDARD. The grade above is refused here; the width was
     * recorded raw -- the constructor comment says "plain record" -- and
     * validated only later, in computeHierarchyLatencies(). Any wrapper built
     * in the window between the two took presetWidthBits(w, 0) -> 0 and fell
     * back to x8 silently. The run does exit afterwards, so no wrong number
     * survived; what was wrong is that one function validated one of its two
     * arguments. The per-technology legality (LPDDR5 x16 only, GDDR6 no x4)
     * stays where the technology is known; this is the tech-independent half. */
    if (!device_width.empty() &&
        device_width != "x4" && device_width != "x8" && device_width != "x16") {
        std::cerr << "[mem] FATAL: memory.dram.device_width = '" << device_width
                  << "' is not a JEDEC device width. Supported values: x4, x8, x16."
                  << std::endl;
        std::exit(2);
    }
    s_run_device_width_ = device_width;
    s_run_ddr5_grade_mtps_ = ddr5_grade_mtps;
    s_run_temperature_k_ = temperature_k;
    Ramulator::pimid_energy::runIddTemperatureK() = temperature_k;   // (1.12.88): the IDD currents at the run's temperature
    s_run_termination_pj_per_bit_ = termination_pj_per_bit;
    s_run_knobs_set_ = true;
}

RamulatorWrapper::~RamulatorWrapper() {
    if (ramulator_memory_system_) {
        ramulator_memory_system_->finalize();
    }
}

/* 1.11.61: THE SIMULATED PRESET'S ORGANISATION, IN ONE
 * PLACE.
 *
 * Every row below is transcribed verbatim from the Ramulator2 org_presets
 * table named beside it -- the same preset string parseConfiguration() writes
 * into the generated YAML and main.cpp's writeRamulatorConfigYaml() writes for
 * the zsim path. The transcription is checked, not trusted: the constructor
 * helper below multiplies banks x rows x cols x DQ back out and refuses any
 * row that does not reproduce its own declared density.
 *
 * Widths matter here. writeRamulatorConfigYaml() selects the org preset by
 * memory.dram.device_width, and rows and bank groups move with it (a
 * DDR4_8Gb_x4 device has 131072 rows where the x8 has 65536), so the table is
 * keyed by width wherever the preset family offers more than one.
 *
 * RESIDUAL, stated: on the wrapper's OWN default path parseConfiguration()
 * still names a fixed x8 preset per technology (the 1.11.59 C018 note says so
 * at setDeviceWidth). This table follows the CONFIGURED width, i.e. the preset
 * the run's timing model actually parses on the zsim path; on the wrapper's
 * oracle path with a non-x8 width set, the wrapper's own generated YAML and
 * this row can therefore describe different presets. That is the pre-existing
 * limitation, not a new one, and every corpus cell ran at x8 where the two
 * agree exactly. */
namespace {

/* 1.11.96: the channel_width the generated Ramulator config
 * carries per impl and the column bytes it implies (prefetch x width / 8).
 * Prefetch per impl: DDR3 8, DDR4 8, DDR5 16, LPDDR5 8, GDDR6 8, HBM2 2, HBM3 2
 * (external/ramulator/src/dram/impl/*.cpp m_internal_prefetch_size). */
static int ramulatorChannelWidthBits(const std::string& dram_impl) {
    if (dram_impl == "DDR3" || dram_impl == "DDR4") return 64;    // 8 x 64 / 8 = 64 B: the 64-bit DDR channel's BL8
    if (dram_impl == "DDR5") return 32;                           // 16 x 32 / 8 = 64 B: the 32-bit sub-channel's BL16
    if (dram_impl == "LPDDR5" || dram_impl == "GDDR6") return 32; // 8 x 32 / 8 = 32 B: a 16-bit channel's BL16
    if (dram_impl == "HBM2") return 128;                          // 2 x 128 / 8 = 32 B: a 64-bit pseudo-channel's BL4
    /* (1.12.37) T1: HBM3 256 -> 128. JESD238B.01 3.1.2 p.4: a pseudo-channel is 32 DQ with a
     * 256-bit prefetch, i.e. BL8 x 32 bit = 32 B per burst. 256 made a 64 B column per nBL 2 (1.25 ns) on one
     * pseudo-channel: 102.4 GB/s per channel against the 64-pin x 6.4 Gb/s = 51.2 GB/s the standard allows (probe:
     * 87 GB/s streamed per channel), and a 2 KB address-map row against the 1 KB page. 128 gives 32 B per column,
     * two columns per 64 B line (dramBurstsPerLine), exactly as HBM2. */
    if (dram_impl == "HBM3") return 128;                          // 2 x 128 / 8 = 32 B: a 32-bit pseudo-channel's BL8
    return 64;
}
static int ramulatorPrefetch(const std::string& dram_impl) {
    if (dram_impl == "DDR5") return 16;
    if (dram_impl == "HBM2" || dram_impl == "HBM3") return 2;
    return 8;
}

int presetWidthBits(const std::string& device_width, int fallback) {
    if (device_width == "x4")  return 4;
    if (device_width == "x8")  return 8;
    if (device_width == "x16") return 16;
    return fallback;
}

pimid::PresetOrganization makePresetOrg(const char* name, const char* src,
                                        uint64_t density_mb, int dq,
                                        int channels, int banks,
                                        uint64_t rows, uint64_t cols,
                                        bool per_channel,
                                        int bank_groups, int banks_per_group) {
    pimid::PresetOrganization p;
    p.preset_name = name;
    p.preset_source = src;
    p.density_mb = density_mb;
    p.dq_bits = dq;
    p.channels_in_density = channels;
    p.banks_in_density = banks;
    /* 1.11.72: the grouping is transcribed WITH the bank count and checked
     * against it the same way the density is checked against the product:
     * groups x banks-per-group x channels must be the banks. A row that
     * cannot reproduce its own bank count is refused at the point it is
     * written. */
    p.bank_groups = bank_groups;
    p.banks_per_group = banks_per_group;
    p.preset_bank_groups = bank_groups;
    p.preset_banks_per_group = banks_per_group;
    p.preset_density_mb = density_mb;
    p.overridden = false;
    if (bank_groups <= 0 || banks_per_group <= 0 ||
        static_cast<long long>(bank_groups) * banks_per_group * channels != banks) {
        std::cerr << "[mem] FATAL: transcribed bank grouping for " << name
                  << " (" << bank_groups << " groups x " << banks_per_group
                  << " banks x " << channels << " channel(s)) does not reproduce its "
                  << banks << " banks. Fix the transcription in ramulator_wrapper.cpp."
                  << std::endl;
        std::exit(2);
    }
    p.rows_per_bank = rows;
    p.cols_per_row = cols;
    p.per_channel_density = per_channel;

    /* The transcription check. Ramulator's own density check is
     * banks x rows x cols x DQ == density (in bits); reproducing it here means
     * a mistyped row is refused at the point it is written rather than
     * believed downstream. */
    const uint64_t bits = static_cast<uint64_t>(banks) * rows * cols *
                          static_cast<uint64_t>(dq);
    const uint64_t declared_bits = density_mb * 1024ULL * 1024ULL * 8ULL;
    p.valid = (bits == declared_bits);
    if (!p.valid) {
        std::cerr << "[mem] WARNING: the transcribed Ramulator org preset '"
                  << name << "' (" << src << ") does not reproduce its own "
                     "density: " << banks << " banks x " << rows << " rows x "
                  << cols << " cols x " << dq << " DQ = " << bits
                  << " bits against a declared " << declared_bits
                  << ". Every density and row count derived from this preset "
                     "in this run is suspect." << std::endl;
    }
    return p;
}

/* 1.11.63: the timing-row transcription helper, with the same discipline
 * makePresetOrg() has -- the row is CHECKED, not trusted. The check here mirrors
 * the one each Ramulator impl now makes for itself: it derives tCK as
 * `ck_divisor_e6 * 1E6 / rate` (2 for a classic DDR bus, 4 for HBM3 whose fCK
 * is rate/4 per JESD238B.01 Table 92, 8 for LPDDR5) and THROWS if the preset's
 * tCK_ps column does not mirror that. So the column is authoritative upstream,
 * and a disagreement computed here means PIMID's transcription of the row has
 * gone stale -- which is the failure this check exists to catch, the presets
 * having moved under it during this very release. */
pimid::PresetTiming makePresetTiming(const char* name, const char* src,
                                     int rate, int nBL, int nCL, int nRCD,
                                     int nRP, int nRAS, int table_tCK_ps,
                                     int ck_divisor_e6, int nWTR = 0) {
    pimid::PresetTiming t;
    t.preset_name = name;
    t.preset_source = src;
    t.rate_mtps = rate;
    t.nBL = nBL;
    t.nWTR = nWTR;   // 1.11.65
    t.nCL = nCL;
    t.nRCD = nRCD;
    t.nRP = nRP;
    t.nRAS = nRAS;
    t.table_tCK_ps = table_tCK_ps;
    t.ck_divisor_e6 = ck_divisor_e6;
    // The impl's own expression, integer-truncated the same way it is there.
    t.tCK_ps = (rate > 0) ? static_cast<int>(ck_divisor_e6 * 1.0e6 / rate) : 0;
    t.ck_consistent = (t.tCK_ps > 0 && t.tCK_ps == t.table_tCK_ps);
    t.valid = (rate > 0 && nCL > 0 && nRCD > 0 && nRP > 0 && nRAS > 0);
    if (!t.valid) {
        std::cerr << "[mem] WARNING: the transcribed Ramulator timing preset '"
                  << name << "' (" << src << ") is incomplete (rate " << rate
                  << ", nCL " << nCL << ", nRCD " << nRCD << ", nRP " << nRP
                  << ", nRAS " << nRAS << "). No ns timing will be derived from"
                     " it." << std::endl;
    }
    return t;
}

}  // namespace

/* 1.11.63: THE SIMULATED TIMING PRESET, transcribed once.
 *
 * Rows are verbatim from the timing_presets table of the impl named beside
 * them, and the preset NAME is the one parseConfiguration() writes into the
 * generated YAML and main.cpp's writeRamulatorConfigYaml() writes for the zsim
 * path -- the two agree per technology, checked by reading both.
 *
 * Only the five columns PIMID consumes are carried (rate, nBL, nCL, nRCD, nRP,
 * nRAS) plus the row's own tCK_ps for the consistency check. Transcribing the
 * whole row would be transcribing the timing model, which is not PIMID's job. */
/* 1.11.101 (step 2 of the parameter-file migration): the preset NAMES come
 * from the part record (organization_preset / timing_preset); the knobs
 * (memory.dram.device_width, memory.dram.ddr5_speed_grade) replace one
 * component of the record's name -- the width suffix, the DDR5 grade bin and
 * the capacity that bin implies -- and say so. The rows below are the
 * transcriptions of Ramulator's impl presets (the tool's own tables, shape-
 * checked against the device Ramulator instantiates every run); a name with
 * no row refuses, nothing is substituted. */
static int gradeOfTimingName(const std::string& n) {
    // "DDR5_4800B" -> 4800; 0 when the name carries no grade
    const auto us = n.find('_');
    if (us == std::string::npos) return 0;
    int v = 0; size_t i = us + 1;
    while (i < n.size() && n[i] >= '0' && n[i] <= '9') { v = v * 10 + (n[i] - '0'); ++i; }
    return v;
}
static int widthOfOrgName(const std::string& n, int fallback) {
    const auto x = n.rfind("_x");
    if (x == std::string::npos) return fallback;
    return std::atoi(n.c_str() + x + 2);
}
static int capacityGbOfOrgName(const std::string& n, int fallback) {
    const auto gb = n.find("Gb");
    if (gb == std::string::npos) return fallback;
    size_t i = gb; while (i > 0 && n[i-1] >= '0' && n[i-1] <= '9') --i;
    return (i < gb) ? std::atoi(n.substr(i, gb - i).c_str()) : fallback;
}
int RamulatorWrapper::effectiveDdr5GradeMTs() const {
    if (ddr5_grade_mtps_ > 0) return ddr5_grade_mtps_;
    std::string dt = dram_type_;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
    if (dt != "DDR5") return 0;
    return gradeOfTimingName(pimid::params::dramPartRecord("DDR5").timing_preset);
}

/* (1.14.27) memory.dram.timing_clocks: a list of name = clocks. */
std::vector<std::pair<std::string, int>> RamulatorWrapper::parseTimingClocks(const std::string& list, std::string& err) {
    std::vector<std::pair<std::string, int>> v;
    std::stringstream ss(list);
    std::string t;
    err.clear();
    while (std::getline(ss, t, ',')) {
        t.erase(std::remove_if(t.begin(), t.end(), [](unsigned char c) { return std::isspace(c); }), t.end());
        const size_t q = t.find('=');
        const std::string name = t.substr(0, q), val = q == std::string::npos ? "" : t.substr(q + 1);
        if (name.empty() || val.empty() || val.size() > 6 || val.find_first_not_of("0123456789") != std::string::npos || std::stoi(val) < 1) {
            err = "'" + t + "' is not name=clocks (a whole number, at least 1)";
            return v;
        }
        for (const auto& e : v) if (e.first == name) { err = name + " is given twice"; return v; }
        v.emplace_back(name, std::stoi(val));
    }
    if (v.empty()) err = "the list is empty";
    return v;
}

static std::vector<std::pair<std::string, int>> timingClocksOf(const std::string& list) {
    std::string err;
    return list.empty() ? std::vector<std::pair<std::string, int>>() : RamulatorWrapper::parseTimingClocks(list, err);
}

std::string RamulatorWrapper::timingClocksYaml(const std::string& list, const std::string& before, const std::string& after) {
    std::ostringstream o;
    for (const auto& kv : timingClocksOf(list)) o << before << kv.first << ": " << kv.second << after;
    return o.str();
}

void RamulatorWrapper::setTimingClocks(const std::string& list) {
    if (timing_clocks_ == list) return;
    timing_clocks_ = list;
    resolvePresetTiming();
    if (config_path_.empty() && !config_yaml_.empty()) parseConfiguration();
}

int RamulatorWrapper::getLiveTiming(const std::string& name) const {
    if (ramulator_memory_system_) return Ramulator::pimid_probe::liveTiming(ramulator_memory_system_.get(), name.c_str());
    try {
        YAML::Node cfg = YAML::Load(config_yaml_);
        std::shared_ptr<Ramulator::IMemorySystem> sys(Ramulator::Factory::create_memory_system(cfg));
        return Ramulator::pimid_probe::liveTiming(sys.get(), name.c_str());
    } catch (const std::exception&) {
        return -1;
    }
}

void RamulatorWrapper::resolvePresetTiming() {
    std::string dt = dram_type_;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
    const pimid::params::DramPartRecord& rec = pimid::params::dramPartRecord(dt);
    std::string name = rec.timing_preset;
    if (dt == "DDR5") {
        const int g = effectiveDdr5GradeMTs();
        ddr5_grade_mtps_ = g;   // the grade every downstream key (energy row, org capacity) reads
        name = (g == 5600) ? "DDR5_5600B" : (g == 4800) ? "DDR5_4800B" : (g == 4000) ? "DDR5_4000B" : (g == 3200) ? "DDR5_3200AN" : rec.timing_preset;
    }
    if (name == "DDR3_1600K") {
        /* 1.12.38: the record's default bin. DDR3.cpp timing_presets, row "DDR3_1600K":
         * nBL 4, nCL/nRCD/nRP 11, nRAS 28, tCK 1250 ps (JESD79-3E Table 65 p.162: 13.75 ns; Micron MT41K -125). */
        preset_timing_ = makePresetTiming("DDR3_1600K", "external/ramulator/src/dram/impl/DDR3.cpp timing_presets",
                                          1600, 4, 11, 11, 11, 28, 1250, 2, /*nWTR*/ 6);
    } else if (name == "DDR3_1600H") {
        // DDR3.cpp timing_presets, row "DDR3_1600H": nBL 4, nCL/nRCD/nRP 9, nRAS 28, tCK 1250 ps, tCK = 2E6/rate.
        preset_timing_ = makePresetTiming("DDR3_1600H", "external/ramulator/src/dram/impl/DDR3.cpp timing_presets",
                                          1600, 4, 9, 9, 9, 28, 1250, 2, /*nWTR*/ 6);
    } else if (name == "DDR4_2400R") {
        // DDR4.cpp, row "DDR4_2400R": nBL 4, nCL/nRCD/nRP 16, nRAS 39, tCK 833, tCK = 2E6/rate.
        preset_timing_ = makePresetTiming("DDR4_2400R", "external/ramulator/src/dram/impl/DDR4.cpp timing_presets",
                                          2400, 4, 16, 16, 16, 39, 833, 2, /*nWTR*/ 9);
    } else if (name == "DDR5_5600B") {
        /* 1.11.66: three DDR5 grades, one transcription each, mirroring DDR5.cpp's rows.
         * nWTR is the Max(16nCK, 10ns) term of the tCCD_L_WTR composite at each tCK: 16 / 24 / 28. */
        preset_timing_ = makePresetTiming("DDR5_5600B", "external/ramulator/src/dram/impl/DDR5.cpp timing_presets",
                                          5600, 8, 46, 45, 45, 90, 357, 2, /*nWTR*/ 28);
    } else if (name == "DDR5_4800B") {
        preset_timing_ = makePresetTiming("DDR5_4800B", "external/ramulator/src/dram/impl/DDR5.cpp timing_presets",
                                          4800, 8, 40, 39, 39, 77, 416, 2, /*nWTR*/ 24);
    } else if (name == "DDR5_4000B") {   // (1.14.27)
        preset_timing_ = makePresetTiming("DDR5_4000B", "external/ramulator/src/dram/impl/DDR5.cpp timing_presets",
                                          4000, 8, 32, 32, 32, 64, 500, 2, /*nWTR*/ 20);
    } else if (name == "DDR5_3200AN") {
        // DDR5.cpp, row "DDR5_3200AN": nBL 8, nCL/nRCD/nRP 24, nRAS 52, tCK 625
        preset_timing_ = makePresetTiming("DDR5_3200AN", "external/ramulator/src/dram/impl/DDR5.cpp timing_presets",
                                          3200, 8, 24, 24, 24, 52, 625, 2, /*nWTR*/ 16);
    } else if (name == "LPDDR5_6400") {
        /* LPDDR5.cpp, row "LPDDR5_6400": nBL16 2, nCL 17, nRCD 15, nRPab 17, nRPpb 15, nRAS 34, tCK 1250 ps,
         * tCK = 8E6/rate; nRP from the PER-BANK column (1.11.63: nCL 17 = RL Set 0 of the 6400 bin, JESD209-5C Tbl 225). */
        preset_timing_ = makePresetTiming("LPDDR5_6400", "external/ramulator/src/dram/impl/LPDDR5.cpp timing_presets",
                                          6400, 2, 17, 15, 15, 34, 1250, 8, /*nWTR*/ 10);
    } else if (name == "GDDR6_2000_1350mV_double") {
        /* GDDR6.cpp, row "GDDR6_2000_1350mV_double": nBL 2, nCL 24, nRCDRD 27, nRP 27 (1.12.43: Samsung Table 92), nRAS 53, tCK 571 ps,
         * tCK = 8E6/rate (rate 14000; 1.11.66: 8 bits/pin per CK, WCK 4x CK, DDR on WCK). */
        preset_timing_ = makePresetTiming("GDDR6_2000_1350mV_double", "external/ramulator/src/dram/impl/GDDR6.cpp timing_presets",
                                          14000, 2, 24, 27, 27, 53, 571, 8, /*nWTR*/ 11);
    } else if (name == "HBM2_2.4Gbps") {
        /* HBM2.cpp, row "HBM2_2.4Gbps": nBL 2, nCL/nRCDRD 20, nRP 18, nRAS 40, tCK 833 ps, tCK = 2E6/rate
         * (1.11.63, JESD235D: BL4 = 2 CK; tRP 15 ns = 18 CK). */
        preset_timing_ = makePresetTiming("HBM2_2.4Gbps", "external/ramulator/src/dram/impl/HBM2.cpp timing_presets",
                                          2400, 2, 20, 20, 18, 40, 833, 2, /*nWTR*/ 10);
    } else if (name == "HBM3_6.4Gbps") {
        /* HBM3.cpp, row "HBM3_6.4Gbps" in the CK domain: nBL 2, nCL/nRCDRD 26, nRP 24, nRAS 53, tCK 625 ps,
         * tCK = 4E6/rate (JESD238B.01 Table 92: fCK = rate/4 in every bin). */
        preset_timing_ = makePresetTiming("HBM3_6.4Gbps", "external/ramulator/src/dram/impl/HBM3.cpp timing_presets",
                                          6400, 2, 26, 26, 24, 53, 625, 4, /*nWTR*/ 13);   // 1.12.41: nRP 24 (Table 84)
    } else {
        std::cerr << "[mem] FATAL: the part record for " << dt << " names timing preset '" << name
                  << "', which this build has no transcription of (DDR3_1600K/1600H, DDR4_2400R, DDR5_3200AN/4800B/5600B, "
                     "LPDDR5_6400, GDDR6_2000_1350mV_double, HBM2_2.4Gbps, HBM3_6.4Gbps). Add the row beside "
                     "Ramulator's or name a transcribed preset; nothing is substituted." << std::endl;
        std::exit(2);
    }
    for (const auto& kv : timingClocksOf(timing_clocks_)) {   // (1.14.27) memory.dram.timing_clocks
        if (kv.first == "nCL") preset_timing_.nCL = kv.second;
        else if (kv.first == "nRCD" || kv.first == "nRCDRD") preset_timing_.nRCD = kv.second;
        else if (kv.first == "nRP" || kv.first == "nRPpb") preset_timing_.nRP = kv.second;
        else if (kv.first == "nRAS") preset_timing_.nRAS = kv.second;
    }
}

void RamulatorWrapper::resolvePresetOrganization() {
    std::string dt = dram_type_;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
    const pimid::params::DramPartRecord& rec = pimid::params::dramPartRecord(dt);
    const int wk = presetWidthBits(device_width_, 0);                      // the width knob, 0 = unset
    const int ww = (wk > 0) ? wk : widthOfOrgName(rec.organization_preset, 8);
    int cap_gb = capacityGbOfOrgName(rec.organization_preset, 8);
    if (dt == "DDR5") {
        /* every grade is the 16 Gb Micron MT60B die: 4800 and 5600 are its two addenda; since (1.12.141) 3200 runs the same 16 Gb organisation, matching its row, which is derived from the 4800
         * column (until then 3200 selected the 8 Gb part, 1.11.66). */
        const int g = effectiveDdr5GradeMTs();
        if (g == 3200 || g == 4000 || g == 4800 || g == 5600) cap_gb = 16;
    }
    const std::string name = (dt == "HBM2" || dt == "HBM3") ? rec.organization_preset
                           : (dt == "LPDDR5") ? rec.organization_preset   // 1.12.44: the record's (was the literal LPDDR5_8Gb_x16)
                           : dt + "_" + std::to_string(cap_gb) + "Gb_x" + std::to_string(ww);
    if (dt == "DDR3" && cap_gb == 8 && (ww == 4 || ww == 8 || ww == 16)) {
        const uint64_t ro = 65536ULL;
        const uint64_t co = (ww == 4) ? 4096ULL : (ww == 16) ? 1024ULL : 2048ULL;
        preset_org_ = makePresetOrg(name.c_str(), "external/ramulator/src/dram/impl/DDR3.cpp org_presets",
                                    1024, ww, 1, 8, ro, co, false,
                                    /* JESD79-3D 2.11: 8 banks, NO bank groups */ 1, 8);
    } else if (dt == "DDR3" && cap_gb == 4 && (ww == 4 || ww == 8 || ww == 16)) {
        /* 1.12.25: the 4 Gb die (DDR3.cpp DDR3_4Gb_x4/x8/x16 = {1<<16, 1<<11} / {1<<16, 1<<10} / {1<<15, 1<<10};
         * MT41K 4 Gb Table 2 p.2: x4 64K rows x 2K columns, x8 64K x 1K (1 KB page), x16 32K x 1K (2 KB page)). */
        const uint64_t ro = (ww == 16) ? 32768ULL : 65536ULL;
        const uint64_t co = (ww == 4) ? 2048ULL : 1024ULL;
        preset_org_ = makePresetOrg(name.c_str(), "external/ramulator/src/dram/impl/DDR3.cpp org_presets",
                                    512, ww, 1, 8, ro, co, false,
                                    /* JESD79-3E 2.11: 8 banks, NO bank groups */ 1, 8);
    } else if (dt == "DDR4" && cap_gb == 8 && (ww == 4 || ww == 8 || ww == 16)) {
        const int banks = (ww == 16) ? 8 : 16;
        const uint64_t ro = (ww == 4) ? 131072ULL : 65536ULL;
        preset_org_ = makePresetOrg(name.c_str(), "external/ramulator/src/dram/impl/DDR4.cpp org_presets",
                                    1024, ww, 1, banks, ro, 1024, false,
                                    (ww == 16) ? 2 : 4, 4);
    } else if (dt == "DDR5" && (cap_gb == 8 || cap_gb == 16) && (ww == 4 || ww == 8 || ww == 16)) {
        /* JESD79-5D Tables 4/5 p.7: x4/x8 8 BG, x16 4 BG; 16 Gb 4 banks/BG, 8 Gb 2 (the step from 8 to 16 Gb is
         * BA0 -> BA0~BA1, rows unchanged). */
        const bool g16 = (cap_gb == 16);
        const int bpg = g16 ? 4 : 2;
        const int banks = ((ww == 16) ? 4 : 8) * bpg;
        const uint64_t co = (ww == 4) ? 2048ULL : 1024ULL;
        preset_org_ = makePresetOrg(name.c_str(), "external/ramulator/src/dram/impl/DDR5.cpp org_presets",
                                    g16 ? 2048 : 1024, ww, 1, banks, 65536, co, false,
                                    (ww == 16) ? 4 : 8, bpg);
    } else if (dt == "LPDDR5" && name == "LPDDR5_16Gb_x16") {
        /* 1.12.44: LPDDR5.cpp org_presets {"LPDDR5_16Gb_x16", {16<<10, 16, {1, 1, 4, 4, 1<<16, 1<<10}}}: the 16 Gb
         * die, 4 BG x 4 banks, 65536 rows, 2 KB page (JESD209-5C Table 6, 16 Gb column). */
        preset_org_ = makePresetOrg("LPDDR5_16Gb_x16", "external/ramulator/src/dram/impl/LPDDR5.cpp org_presets",
                                    2048, 16, 1, 16, 65536, 1024, false,
                                    4, 4);
    } else if (dt == "LPDDR5" && name == "LPDDR5_8Gb_x16") {
        preset_org_ = makePresetOrg("LPDDR5_8Gb_x16", "external/ramulator/src/dram/impl/LPDDR5.cpp org_presets",
                                    1024, 16, 1, 16, 32768, 1024, false,
                                    4, 4);
    } else if (dt == "GDDR6" && cap_gb == 8 && (ww == 8 || ww == 16)) {
        /* GDDR6.cpp org_presets ({2, 4 BG, 4 Ba, Ro, Co}): 8 Gb is the whole two-channel DEVICE and the 32 banks
         * are the device's, 16 per channel. */
        const uint64_t co = (ww == 8) ? 2048ULL : 1024ULL;
        preset_org_ = makePresetOrg(name.c_str(), "external/ramulator/src/dram/impl/GDDR6.cpp org_presets",
                                    1024, ww, 2, 32, 16384, co, false,
                                    4, 4);
    } else if (dt == "HBM2" && name == "HBM2_4Gb") {
        /* 1.11.64 (JESD235D Tbl 4 p.6): {1 Ch, 2 Pch, 4 Bg, 4 Ba} = 32 banks per channel over 16384 rows. */
        preset_org_ = makePresetOrg("HBM2_4Gb", "external/ramulator/src/dram/impl/HBM2.cpp org_presets",
                                    512, 128, 1, 32, 16384, 64, true,
                                    /* 2 pseudo-channels x 4 BG folded = 8 groups x 4 banks per channel */ 8, 4);
    } else if (dt == "HBM3" && name == "HBM3_4Gb") {
        preset_org_ = makePresetOrg("HBM3_4Gb", "external/ramulator/src/dram/impl/HBM3.cpp org_presets",
                                    512, 128, 1, 32, 16384, 64, true,
                                    /* 2 pseudo-channels x 4 BG folded = 8 groups x 4 banks per channel */ 8, 4);
    } else if (dt == "HBM3" && name == "HBM3_8Gb_8H") {
        /* 1.12.41: HBM3.cpp org_presets {"HBM3_8Gb_8H", {8<<10, 128, {1, 2, 8, 4, 1<<14, 1<<6}}}: 8 Gb per
         * channel (1024 MB), 64 banks per channel (2 PC x 2 SID x 16) over 16384 rows -- JESD238B.01 Table 4
         * "16 Gb 8High", the record's part. */
        preset_org_ = makePresetOrg("HBM3_8Gb_8H", "external/ramulator/src/dram/impl/HBM3.cpp org_presets",
                                    1024, 128, 1, 64, 16384, 64, true,
                                    /* 2 pseudo-channels x 8 BG (SID folded) = 16 groups x 4 banks per channel */ 16, 4);
    } else if (dt == "HBM3" && name == "HBM3_8Gb") {
        /* HBM3.cpp org_presets {"HBM3_8Gb", {8<<10, 128, {1, 2, 4, 4, 1<<15, 1<<6}}}: 8 Gb per channel
         * (1024 MB), 32 banks per channel over 32768 rows -- the 16 Gb die's two channels, 8-high = 16 GB
         * (1.11.102). */
        preset_org_ = makePresetOrg("HBM3_8Gb", "external/ramulator/src/dram/impl/HBM3.cpp org_presets",
                                    1024, 128, 1, 32, 32768, 64, true,
                                    /* 2 pseudo-channels x 4 BG folded = 8 groups x 4 banks per channel */ 8, 4);
    } else {
        std::cerr << "[mem] FATAL: the part record for " << dt << " (with the run's knobs) names organization preset '"
                  << name << "', which this build has no transcription of. Add the row beside Ramulator's or name a "
                     "transcribed preset; nothing is substituted." << std::endl;
        std::exit(2);
    }
    if (bg_per_chip_override_ > 0 || banks_per_bg_override_ > 0) {   // (1.14.26)
        std::string err;
        if (!applyOrganizationOverride(dt, preset_org_, bg_per_chip_override_, banks_per_bg_override_, err)) {
            std::cerr << "[config] FATAL: " << err << std::endl;
            std::exit(2);
        }
    }
}
uint64_t RamulatorWrapper::getPresetDeviceCapacityMB() const {
    if (!preset_org_.valid) return 0;
    if (!preset_org_.per_channel_density) return preset_org_.density_mb;
    // HBM: the stack is the device, and its channel count is PIMID's.
    const uint64_t nch = (channels_ > 0) ? channels_ : 1;
    return preset_org_.density_mb * nch;
}

int RamulatorWrapper::getPresetDiesPerStack() const {
    /* 1.11.101 (step 2): the record's stack_dies (0 for a part
     * that is not stacked); the channels/2 rule that stood here is gone. */
    if (!preset_org_.per_channel_density) return 0;
    std::string dt = dram_type_;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
    return pimid::params::dramPartRecord(dt).stack_dies;
}
int RamulatorWrapper::getIddRowChannels() const {
    return Ramulator::pimid_energy::iddFor(energyKey()).channels;   // 1.11.101: the IDD row's basis, checked against the record
}

/* 1.11.61: THE DDR-FAMILY DENSITY FOLLOWS THE PRESET, INCLUDING
 * THE THREE TECHNOLOGIES THAT HAVE NO OBJECT OF THEIR OWN.
 *
 * DDR3, LPDDR5 and GDDR6 read DDR4-2400's architecture object (see the
 * substitution notice in initialize()), so a literal in the DDR4 factory can
 * describe at most one of the four DDR-family parts. Their presets differ in
 * exactly the field that matters here -- DDR3 spreads its 8 Gb over 8 banks
 * (128 MB/bank), DDR4/DDR5/LPDDR5 over 16 (64 MB) and GDDR6 over 32 (32 MB) --
 * so the density is stamped from the preset of the technology ACTUALLY ASKED
 * FOR, after the object is built. At DDR4 and DDR5 this reproduces the factory
 * literals exactly, which is the check that the two agree.
 *
 * 1.11.63: HBM IS NO LONGER EXCLUDED -- it is derived ON ITS OWN
 * UNIT instead.
 *
 * The core-die rule (1.11.61) kept HBM's chip_size_mb out of this function because
 * "follow the preset" read naively means "take the per-channel density", which
 * would have halved HBM2's die away from the Sohn ISSCC-2016 core die it lands
 * on exactly. That was the right call for the value and the wrong shape for the
 * source: it left two HBM literals (HBM2 1024 MB, HBM3 2048 MB) paraphrasing a
 * preset, which is what the preset-authority rule forbids. The unit is the fix, not the exclusion:
 *
 *   chip_size_mb(HBM) = the preset's PER-CHANNEL density x the channels one
 *                       CORE DIE fronts (getPresetDiesPerStack()'s own
 *                       two-channels-per-die relation, so there is one
 *                       authority for it and not two).
 *
 * HBM2 reproduces its factory literal exactly under that derivation
 * (512 MB/channel x 2 = 1024 MB = the 8 Gb Sohn core die), which is the check
 * that the unit is right. HBM3 does NOT reproduce its 2048: the derivation
 * gives 1024 MB, and 1024 x 8 dies = 8 GiB = the preset's stack. That is the
 * preset-authority rule resolving the three-authority disagreement 1.11.61 recorded and left open --
 * the object follows the preset, and the capacity cross-check below is
 * therefore expected to RECONCILE on HBM3 from this release on.
 *
 * bank_size_mb is stamped for HBM too. Its 4 MB described nothing this
 * tree simulates (the preset's bank is 512/16 = 32 MB on HBM2 and 512/32 =
 * 16 MB on HBM3), and it is the single hottest density consumer -- HBM
 * pages_per_unit moves 8x and 4x with it.
 *
 * rank_size_gb is stamped as well, since the struct declares it derived from
 * chip_size_mb: the DDR family multiplies by chips_per_rank (devices), HBM by
 * the CHANNEL count against the per-channel density, which is the stack. It is
 * a dead field (no getter, no reader) and is corrected only so that a reader of
 * the object is not handed a fourth capacity.
 *
 * subarrays_per_bank and subarray_size_kb are still left alone: both are dead
 * here (the live subarray count is main.cpp's bank_rows / subarray_height), and
 * a 512 KB subarray is DDR4's row geometry, not LPDDR5's or GDDR6's, so
 * deriving them here would invent a number. */
/* 1.11.72: THE BANK GROUPING FOLLOWS THE PRESET, like the density.
 *
 * The defect: 1.11.66 made the DDR5 default part 4800B / 16 Gb, whose preset
 * (DDR5_16Gb_x8, JESD79-5D Table 4) has 8 bank groups x 4 banks = 32 banks
 * per chip. The transcription followed (bpg = g16 ? 4 : 2, shape-checked
 * live on every run) and so did the timed device. The architecture object
 * did not: its literals still said 2 banks per group -- the 8 Gb part -- and
 * three consumers read the object rather than the transcription:
 * getBanksPerBankGroup()/getBankGroupsPerChip() (the power population and
 * the system-scope placement, main.cpp ~8053/~8877/~9030) and, separately,
 * main.cpp's own per-technology table (the placement tree). So the tree
 * covered 128 bank organisations where the simulated part has 256, and the
 * coverage invariant could not see it because both of its sides came from
 * the same table. Found 2026-09-20 while tabulating the hierarchy under the
 * bank; measured +2.7% cycles on the corrected tree (3 x 3 A/B, DDR4 BANK
 * 100k). Bank SIZE was coincidentally right (16 Gb / 32 = 64 MB = 65536 rows
 * x 1 KB), so only the COUNT and what derives from it were wrong.
 *
 * The fix is the density pattern: the preset row is the authority, and the object
 * is stamped from the transcription the shape check already verifies against
 * Ramulator. Every technology is stamped; for six of seven the object already
 * agreed and nothing moves. */
void RamulatorWrapper::applyPresetBankGroupingToArchitecture() {
    if (!dram_arch_ || !preset_org_.valid) return;
    if (preset_org_.bank_groups <= 0 || preset_org_.banks_per_group <= 0) return;
    const int old_bg = dram_arch_->organization.bank_groups_per_chip;
    const int old_bp = dram_arch_->organization.banks_per_bank_group;
    dram_arch_->organization.bank_groups_per_chip = preset_org_.bank_groups;
    dram_arch_->organization.banks_per_bank_group = preset_org_.banks_per_group;
    if ((old_bg != preset_org_.bank_groups || old_bp != preset_org_.banks_per_group)
        && !anchor_quiet_) {
        static std::set<std::string> said;
        const std::string key = dram_type_ + preset_org_.preset_name + ":" +
            std::to_string(preset_org_.bank_groups) + "x" + std::to_string(preset_org_.banks_per_group);
        if (said.insert(key).second) {
            std::cerr << "[mem] NOTE: " << dram_type_ << " architecture object bank grouping "
                      << old_bg << " groups x " << old_bp << " banks -> "
                      << preset_org_.bank_groups << " x " << preset_org_.banks_per_group
                      << (preset_org_.overridden ? ", stamped from memory.organization override on preset " : ", stamped from preset ")
                      << preset_org_.preset_name
                      << (preset_org_.overridden ? "." : " (the object literal described a different part).")
                      << std::endl;
        }
    }
}

void RamulatorWrapper::applyPresetDensityToArchitecture() {
    if (!dram_arch_ || !preset_org_.valid) return;
    std::string dt = dram_type_;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);

    const uint64_t bank_mb = preset_org_.bankSizeMB();
    uint64_t chip_mb = 0;
    uint64_t rank_gb = 0;
    if (preset_org_.per_channel_density) {
        const int nch  = (channels_ > 0) ? static_cast<int>(channels_) : 1;
        const int dies = getPresetDiesPerStack();
        const int ch_per_die = (dies > 0) ? (nch / dies) : 1;  // 2, by that relation
        chip_mb = preset_org_.density_mb * static_cast<uint64_t>(ch_per_die > 0 ? ch_per_die : 1);
        rank_gb = preset_org_.density_mb * static_cast<uint64_t>(nch) / 1024ULL;
    } else {
        chip_mb = preset_org_.density_mb;
        const uint64_t cpr = dram_arch_->organization.chips_per_rank > 0
                                 ? static_cast<uint64_t>(dram_arch_->organization.chips_per_rank)
                                 : 1ULL;
        rank_gb = chip_mb * cpr / 1024ULL;
    }
    if (chip_mb == 0 || bank_mb == 0) return;

    const uint64_t old_chip_mb = dram_arch_->organization.chip_size_mb;
    const uint64_t old_bank_mb = dram_arch_->organization.bank_size_mb;
    const bool moved = (old_chip_mb != chip_mb) || (old_bank_mb != bank_mb);
    dram_arch_->organization.chip_size_mb = chip_mb;
    dram_arch_->organization.bank_size_mb = bank_mb;
    if (rank_gb > 0) dram_arch_->organization.rank_size_gb = rank_gb;

    /* 1.11.77: ANNOUNCE THE OVERRIDE, LIKE ITS SIBLING.
     *
     * This read: if moved AND dt is not DDR4, not DDR5 and not HBM -- and then
     * said "<dt> has no architecture object, but its DENSITY no longer
     * describes DDR4-2400's ... every other field on the object is still
     * DDR4-2400's". Both halves are now false. DDR3, LPDDR5 and GDDR6 have
     * owned objects since 1.11.68/69/70, so nothing reads DDR4's any more, and
     * the exclusion list was written when they did. Worse, the exclusion hid
     * the one place the stamp actually moves something: at the default grade
     * DDR5 simulates the 16 Gb part while its object literal says 8 Gb, so
     * every default DDR5 run silently re-stamps 1024 -> 2048 MB. Its sibling,
     * applyPresetBankGroupingToArchitecture(), announces exactly that kind of
     * override (1.11.72) -- two stamps in one file, one speaking and one not.
     *
     * The NOTE is now about what it is: the preset overriding an object
     * literal, for whichever technology it happens to. Silence means the
     * literal already agreed. */
    if (moved) {
        static std::set<std::string> said_density;
        const std::string key = dt + preset_org_.preset_name + ":" +
            std::to_string(preset_org_.bank_groups) + "x" + std::to_string(preset_org_.banks_per_group);
        if (!anchor_quiet_ && said_density.insert(key).second) {
            std::cerr << "[mem] NOTE: " << dt << " architecture object density "
                      << old_chip_mb << " MB device / " << old_bank_mb
                      << " MB per bank -> " << chip_mb << " MB / " << bank_mb
                      << " MB" << (preset_org_.overridden ? ", stamped from memory.organization override on preset " : ", stamped from preset ")
                      << preset_org_.preset_name
                      << " (" << preset_org_.banks_in_density
                      << (preset_org_.overridden ? " banks)." : " banks; the object literal described a different part).")
                      << std::endl;
        }
    }
}

/* 1.11.63: THE OBJECT'S ns TIMINGS FOLLOW THE PRESET'S BIN.
 *
 * 1.11.56 moved clock_freq_mhz, data_rate_mtps and tBurst_ns to the simulated
 * preset and said "the ns timings are absolute and stay". Absolute they are --
 * but they are absolute values OF A SPEED BIN, and two technologies were
 * carrying a different bin's:
 *
 *   DDR5  object 16.67 ns tRCD/tCAS/tRP -- the 4800 bin -- against
 *         DDR5_3200AN's nCL/nRCD/nRP 24 at tCK 625 ps = 15.00 ns. 11% high.
 *   DDR3  the wrapper's own getTRCD()/getTCAS()/getTRP() returned 13.75 ns,
 *         transcribed from DDR3-1600K (nCL 11), against the DDR3_1600H preset
 *         this tree simulates (nCL 9 at tCK 1250 ps = 11.25 ns). 22% high, and
 *         it is the same one-part-two-bins defect D002/1.11.56 closed
 *         elsewhere.
 *
 * These are LIVE: tRP and tRAS compose getTRC(), which prices the array
 * ACTIVATE energy, and tRP+tRCD+tCAS is bank_access_ns.
 *
 * WHAT IS derived: n x tCK, from the transcribed preset row, for all four
 * timings together -- the same quantity the timing model enforces. tCK is the
 * clock Ramulator derives (1E6/(rate/2)), not the row's decorative column.
 *
 * DDR4 IS INCLUDED AND MOVES SLIGHTLY, which is stated rather than special-
 * cased away: its literals 13.32/13.32/13.32/32.0 become 13.328 (16 x 833 ps,
 * a transcription rounding) and 32.487 (39 x 833 ps). The tRAS step is
 * JEDEC_rounding: the preset holds ceil(32 ns / 833 ps) = 39 whole cycles, so
 * 32.487 ns is what the model actually keeps the row open for, and 32.0 was the
 * un-quantised spec minimum. Exempting DDR4 because its literal was CLOSE would
 * leave exactly the second authority the preset-authority rule exists to remove.
 *
 * EXCLUDED -- FOUR TECHNOLOGIES, AND THE REASON IS SCOPE, NOT INABILITY. This
 * is stated plainly because an earlier draft of this note gave a technical
 * reason that stopped being true while it was being written: LPDDR5's and
 * GDDR6's rows used to carry two different clocks (tCK column against the
 * 1E6/(rate/2) the impls then enforced), which would have made "nCL in ns"
 * unanswerable. The concurrent CK-domain correction in external/ramulator
 * repaired exactly that -- every impl now derives tCK as its own per-family
 * ck_divisor_e6 * 1E6 / rate AND throws if the column does not mirror it -- so
 * all seven rows are now internally consistent and PresetTiming::derivable()
 * is true for all seven. Nothing technical prevents stamping the other four.
 *
 * What prevents it is that item 5 names DDR3 and DDR5, and each of
 * the four is a large, separate, re-simulation-forcing move that deserves its
 * own decision. They are quantified here so they are not mistaken for closed
 * (preset ns against the value getTRCD()/getTRP()/getTRAS() returns today):
 *
 *   LPDDR5  tCAS 25.00 vs 18.00 (+39%), tRCD/tRPpb 18.75 vs 18.00 (+4%),
 *           tRAS 42.50 vs 42.00 (+1%)
 *   GDDR6   tCAS 24.00 vs 14.80 (+62%), tRCDRD/tRP 26.00 vs 14.80 (+76%),
 *           tRAS 53.00 vs 28.00 (+89%) -- but note the GDDR6 preset is a
 *           2000 MT/s bin while PIMID models the part at 14000 MT/s, which
 *           sayPresetRate() already announces every run; "follow the preset"
 *           here means following a much slower part's timings, and that is a
 *           judgement, not arithmetic.
 *   HBM2    tRP 16.66 vs 12.50 (+33%), tRAS 33.32 vs 28.00 (+19%),
 *           tCAS/tRCD 16.66 vs 16.00 (+4%)
 *   HBM3    tRP 16.25 vs 10.00 (+63%), tRAS 33.13 vs 24.00 (+38%),
 *           tCAS/tRCD 16.25 vs 16.00 (+2%)
 * tRP and tRAS compose getTRC(), so the HBM rows price their array ACTIVATE
 * energy on a tRC roughly a third below the preset's. These are the drifts the
 * density investigation found (section 6.1) and they stay OPEN. */
void RamulatorWrapper::applyPresetTimingsToArchitecture() {
    if (!dram_arch_) return;
    std::string dt = dram_type_;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
    /* 1.11.66 (under "fix all"): the stamp
     * reaches EVERY technology that owns an architecture object -- DDR3/4/5
     * as before, and HBM2/HBM3, which the note above quantified and left
     * OPEN pending a decision; this is that decision.
     * The HBM literals this replaces: HBM2 tRP 12.5 / tRAS 28.0 against the
     * preset's 15.0 / 33.3 ns; HBM3 tRP 10.0 / tRAS 24.0 against 16.25 /
     * 33.1 -- activate energy moves HBM2 +19%, HBM3 +47%.
     *
     * 1.11.77: LPDDR5 AND GDDR6 ARE ON THE LIST NOW.
     * This block used to end "LPDDR5 and GDDR6 own no object (they borrow
     * DDR4's as an organization proxy) and are served by the per-tech
     * getters" -- true when it was written, and false from 1.11.69 and
     * 1.11.70, which gave each of them its own object. The list was never
     * extended, so those two were the only objects in the tree whose timing
     * literals were never checked against the preset they claim to describe,
     * while the `owns_object` line a few lines below already named them --
     * one function disagreeing with itself about which technologies own an
     * object. The getters still short-circuit to preset_timing_ for these
     * two, which is why no number was wrong; stamping makes the object agree
     * with the getter instead of merely happening to. Measured: extending the
     * list changes nothing on any of the seven technologies, byte for byte,
     * which is the proof that the literals were right AND the reason it is
     * safe to protect them. */
    const bool stamped = (dt == "DDR3" || dt == "DDR4" || dt == "DDR5" ||
                        dt == "HBM2" || dt == "HBM3" ||
                        dt == "LPDDR5" || dt == "GDDR6");
    if (!stamped) return;

    /* THE STALENESS GUARD. Upstream now throws a ConfigurationError if a
     * preset's tCK_ps column does not mirror its own derivation, so the column
     * is authoritative and the two can only disagree HERE -- meaning PIMID's
     * transcription of the row has fallen behind a preset that moved. That is
     * a real failure mode and not a hypothetical: this transcription and the
     * HBM3/GDDR6 CK-domain correction were written the same afternoon. Refuse
     * to read the row as ns rather than stamping a stale bin silently. */
    if (!preset_timing_.derivable()) {
        static std::set<std::string> refused;
        if (!anchor_quiet_ && refused.insert(dt).second) {
            std::cerr << "[mem] WARNING: PIMID's transcription of timing preset "
                      << preset_timing_.preset_name << " ("
                      << preset_timing_.preset_source
                      << ") is STALE or wrong: it records a tCK_ps column of "
                      << preset_timing_.table_tCK_ps
                      << " ps, but the impl's own derivation ("
                      << preset_timing_.ck_divisor_e6
                      << "E6 / rate) gives " << preset_timing_.tCK_ps
                      << " ps at " << preset_timing_.rate_mtps
                      << " MT/s. Upstream refuses a preset whose column does "
                         "not mirror that derivation, so the disagreement is on "
                         "PIMID's side. The " << dt
                      << " architecture object keeps the ns timings it was "
                         "written with, which may describe another speed bin -- "
                         "re-transcribe resolvePresetTiming() against the row "
                         "actually in the tree." << std::endl;
        }
        return;
    }

    /* 1.11.77: THE THIRD STAMP SPEAKS TOO.
     *
     * Three stamps write preset facts over this object's literals -- density,
     * bank grouping and these four times. Only the grouping announced it
     * (1.11.72), and that release exists because a silent override let an
     * object literal describe a different part for six releases without
     * anyone seeing it. This one is silent in the same way and on the same
     * technology: DDR5's object carries 24 x 0.625 = 15.0 ns, the 3200AN bin,
     * while a default run simulates 4800B and is stamped to 16.224 ns. The
     * stamp is right -- the preset is the authority -- but a reader
     * comparing the object against the run could not tell it had happened. */
    const double old_trcd = dram_arch_->timing.tRCD_ns;
    const double old_tcas = dram_arch_->timing.tCAS_ns;
    const double old_trp  = dram_arch_->timing.tRP_ns;
    const double old_tras = dram_arch_->timing.tRAS_ns;
    dram_arch_->timing.tRCD_ns = preset_timing_.tRCD_ns();
    dram_arch_->timing.tCAS_ns = preset_timing_.tCAS_ns();
    dram_arch_->timing.tRP_ns  = preset_timing_.tRP_ns();
    dram_arch_->timing.tRAS_ns = preset_timing_.tRAS_ns();
    {
        auto moved1 = [](double a, double b) { return (a > b ? a - b : b - a) > 1e-9; };
        const bool t_moved = moved1(old_trcd, dram_arch_->timing.tRCD_ns) ||
                             moved1(old_tcas, dram_arch_->timing.tCAS_ns) ||
                             moved1(old_trp,  dram_arch_->timing.tRP_ns)  ||
                             moved1(old_tras, dram_arch_->timing.tRAS_ns);
        static std::set<std::string> said_timing;
        if (t_moved && !anchor_quiet_ &&
            said_timing.insert(dt + preset_timing_.preset_name).second) {
            std::cerr << "[mem] NOTE: " << dt << " architecture object timings "
                      << old_trcd << "/" << old_tcas << "/" << old_trp << "/" << old_tras
                      << " -> " << dram_arch_->timing.tRCD_ns << "/"
                      << dram_arch_->timing.tCAS_ns << "/" << dram_arch_->timing.tRP_ns
                      << "/" << dram_arch_->timing.tRAS_ns
                      << " ns (tRCD/tCAS/tRP/tRAS), stamped from preset "
                      << preset_timing_.preset_name
                      << " (the object literal described a different speed bin)."
                      << std::endl;
        }
    }
    /* 1.11.66 (A5/F8): THE CLOCK AND THE BURST ARE STAMPED TOO. clock_freq_mhz
     * is the CK the ladder rungs and getSubarrayBandwidth() multiply widths
     * by, and HBM3's object carried 3200 -- rate/2, the convention both HBM3
     * makers' silicon papers refute (Ryu p.1052, Park p.259: tCK = rate/4;
     * JESD238B.01 Table 92: fCK 1600 MHz at 6.4 Gbps). The 1.11.63 CK-domain
     * correction reached the preset and the transcription but not this
     * field, so HBM3's inner ladder tiers ran 2x fast and, through the L0
     * reference anchor, touched every technology's Garnet latencies. It is
     * now 1000 / tCK_ps of the transcribed row for every stamped technology
     * (1200 DDR3-1600, 1200 DDR4-2400, 1600 DDR5-3200, 1200 HBM2-2.4,
     * 1600 HBM3-6.4). tBurst follows the row's nBL x tCK: HBM2's object said
     * 8 beats = 3.33 ns where the preset's nBL 2 CK = 1.67 ns for a 64 B
     * access on a 128-bit channel (F9: burst energy was 2x). */
    dram_arch_->timing.clock_freq_mhz = 1000.0 / preset_timing_.tCK_ns();
    if (preset_timing_.nBL > 0)
        dram_arch_->timing.tBurst_ns = preset_timing_.nBL * preset_timing_.tCK_ns();
    /* 1.11.67 (re-sim pre-flight): THE DATA RATE IS STAMPED TOO, for the
     * technologies that OWN their object. 1.11.66 made the DDR5 part a
     * setting (3200AN / 4800B / 5600B) and moved the default to 4800B, but
     * this field kept the factory literal 3200, so the reconciliation check
     * in initialize() failed on every default DDR5 run (38400 vs 25600 MB/s)
     * and the per-level link ladder fell back to the placeholder table --
     * the D002 defect in its 1.11.56 form, reintroduced by the knob that was
     * meant to close it. The rate is the preset's own `rate` column, the same
     * number modelledRateMTs() prices termination from, so cycles, ladder and
     * energy describe one part again at every grade.
     *
     * DDR3 is deliberately NOT in this set although it is in `stamped`: it
     * reads DDR4's object as an organisation proxy (1.11.57 B001), and
     * stamping DDR3-1600's rate onto that proxy would make the check pass and
     * DDR4's ladder be adopted under a DDR3 provenance line -- exactly the
     * false claim 1.11.57 refused. Its ns timings are stamped (energy reads
     * them); its ladder stays declared placeholder until it has an object. */
    /* 1.11.68: DDR3 JOINS THE SET. The exclusion note below was written in
     * 1.11.67, when DDR3 read DDR4's object as a proxy and stamping its rate
     * would have made the reconciliation check pass and DDR4's ladder be
     * adopted under a DDR3 provenance line. DDR3 now has its own object
     * (createDDR3_1600_Verified), so stamping its rate describes the part it
     * actually simulates, which is the whole point of the check. */
    /* 1.11.70: ALL SEVEN TECHNOLOGIES NOW OWN AN OBJECT. The proxy branch in
     * the factory below is unreachable for the shipped lineup and stays only
     * as the announced fallback for a technology added without one. */
    const bool owns_object = (dt == "DDR3" || dt == "DDR4" || dt == "DDR5" ||
                              dt == "LPDDR5" || dt == "GDDR6" ||
                              dt == "HBM2" || dt == "HBM3");
    if (owns_object && preset_timing_.rate_mtps > 0)
        dram_arch_->timing.data_rate_mtps = preset_timing_.rate_mtps;
    // The two hierarchical times declare themselves as sums of the four above.
    dram_arch_->deriveHierarchicalAccessTimes();
}

/* 1.11.63: capacity_ AND bandwidth_ ARE derived FROM THE PRESET PAIR.
 *
 * parseConfiguration()'s else-if chain carried a literal capacity and, for
 * three technologies, a literal bandwidth beside each preset name:
 *
 *   capacity_   8 GiB for every DDR-family technology and 4 GiB for both HBM
 *               stacks -- one number stated seven times, correct for the three
 *               that happen to build a 64-bit rank out of eight 8 Gb devices
 *               and wrong for the rest. An LPDDR5 run claimed 8 GiB from ONE
 *               x16 die (the same run reports 21.99 mm^2 of DRAM silicon, one
 *               8 Gb die's worth), a GDDR6 run 8 GiB from one two-channel
 *               device, and HBM3 claimed 4 GiB against a preset whose 16
 *               channels x 4 Gb is 8 GiB -- the third of the three disagreeing
 *               HBM3 authorities 1.11.61 recorded, and the one the preset-authority rule says has no
 *               standing.
 *   bandwidth_  DDR4 19200, HBM2 307000, HBM3 819000 -- rate x width x channels
 *               written out by hand, with the arithmetic in a comment beside it.
 *
 * DERIVATIONS, both from primitives that already exist:
 *
 *   capacity_  = the preset's density x the POPULATION of the units that
 *               density describes. The population is not invented here: it is
 *               getBackgroundUnits(), the same devices-per-rank x ranks x
 *               channels (HBM: channels) basis 1.11.52 (A015) made the memory
 *               system's background power and its die AREA share, so Capacity,
 *               Power and Area now describe one memory system. The GDDR6
 *               correction is the preset's own channels_in_density: its density
 *               product spans BOTH channels, so dividing by it keeps the channel
 *               dimension from being booked twice -- the same trap
 *               closed on the bandwidth side.
 *   bandwidth_ = dramRateMTs x the record's channel_width_bits x channels, for ALL seven (since 1.14.36; before, dramChannelWidthBits,
 *               which is DDR5's 64-bit module channel while `channels` counts its two 32-bit halves: twice the real figure),
 *               which is what derivedBwMBs() already did for four of them.
 *               DDR4's literal is reproduced EXACTLY (2400 x 64/8 = 19200),
 *               which is the check on extending it; HBM2 and HBM3 move by
 *               0.07% and 0.02%, being the rounding their literals carried.
 *
 * WHY THE RATE TABLE AND NOT THE TIMING PRESET'S OWN `rate` COLUMN: for six of
 * the seven they are the same number, because 1.11.52 (D002) and 1.11.57 (C001)
 * moved that table onto the simulated presets. GDDR6 WAS the exception -- its
 * rate column read 2000 (a CK-class label, not a data rate) until 1.11.66
 * corrected it to the 14000 MT/s pin rate, so all seven now agree; the note
 * that announced the divergence stays armed for a future swap. Using the rate
 * table also
 * keeps bandwidth_, the burst time and the termination energy on ONE rate,
 * which is the invariant D002 exists to hold. */
void RamulatorWrapper::derivePresetCapacityAndBandwidth() {
    if (!preset_org_.valid) return;

    const uint32_t nch = (channels_ > 0) ? channels_ : 1;

    // ---- bandwidth_ -------------------------------------------------------
    const double rate_mts = modelledRateMTs();
    const int    ch_bits  = pimid::params::hasDramPartRecord(dram_type_) ? pimid::params::dramPartRecord(dram_type_).channel_width_bits   // one of the record's `channels`: DDR5's are 32 bits wide
                                                                          : PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (rate_mts > 0.0 && ch_bits > 0) {
        bandwidth_ = static_cast<uint64_t>(rate_mts * (ch_bits / 8.0) * nch);
    } else if (!anchor_quiet_) {
        static std::set<std::string> bw_refused;
        if (bw_refused.insert(dram_type_).second) {
            std::cerr << "[mem] WARNING: no rate/channel-width row for '"
                      << dram_type_ << "', so its aggregate bandwidth cannot be "
                         "derived. bandwidth_ keeps whatever the default path "
                         "left it at." << std::endl;
        }
    }

    // ---- capacity_ --------------------------------------------------------
    const int units = getBackgroundUnits(device_width_,
                                         static_cast<int>(ranks_per_channel_),
                                         static_cast<int>(nch));
    const int cid = preset_org_.channels_in_density > 0
                        ? preset_org_.channels_in_density : 1;
    if (units > 0) {
        const uint64_t mb = preset_org_.density_mb *
                            static_cast<uint64_t>(units) /
                            static_cast<uint64_t>(cid);
        if (mb > 0) capacity_ = mb * 1024ULL * 1024ULL;
    }
}

void RamulatorWrapper::initialize() {
    {   /* 1.11.101 (step 2): the energy model's facts of this part -- refresh
         * ladder, channel width, channel count -- from the record, before any
         * energy query. */
        std::string dt = dram_type_;
        std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
        const pimid::params::DramPartRecord& rec = pimid::params::dramPartRecord(dt);
        Ramulator::pimid_energy::PartFacts f;
        f.channel_width_bits = rec.channel_width_bits;
        f.default_device_width_bits = widthOfOrgName(rec.organization_preset, 8);
        f.channels = rec.channels;
        for (const auto& g : rec.refresh_ladder) f.refresh_ladder.emplace_back(g.above_c, g.factor);
        Ramulator::pimid_energy::setPartFacts(dt, f);
        /* 1.11.104 (IDD-RECORDS step 1): the part's measured data from the
         * record, registered beside the code table and cross-checked against
         * it (a mismatch refuses); step 2 reads it instead of the table. */
        Ramulator::pimid_energy::PartIddFacts pf;
        /* (1.12.48): one conversion for the grade rows and the per-width rows */
        auto toSpec = [&](const pimid::params::IddRow& r) {
            Ramulator::pimid_energy::IDDSpec s{r.vdd, r.idd0, r.idd2n, r.idd3n, r.idd4r, r.idd4w, r.idd5,
                                              r.trfc_ns, r.trefi_ns, rec.idd.channels_basis, r.idd2p};
            if (r.has_iddq) { s.iddq3n = r.iddq3n; s.iddq4r = r.iddq4r; s.iddq4w = r.iddq4w; s.vddq = r.vddq;
                              s.iddq_wr_includes_rtt_wr = r.iddq_wr_includes_rtt_wr; }   // 1.12.18
            if (r.has_ipp)  { s.ipp2n = r.ipp2n; s.ipp3n = r.ipp3n; s.vpp = r.vpp;
                              s.ipp0 = r.ipp0; s.ipp4r = r.ipp4r; s.ipp4w = r.ipp4w; s.ipp5b = r.ipp5b; }   // 1.12.18 (bug 3b)
            s.standby_clock_scale = r.standby_clock_scale;   // (1.12.79): background standby clock scaling
            if (r.has_io_share) { s.idd4r_io = r.idd4r_io; s.idd4w_io = r.idd4w_io; }   // 1.12.18 (bug 2b/8a)
            if (r.io_share_anchored) { s.io_anchor_rd_pj_bit = r.io_anchor_rd_pj_bit; s.io_anchor_wr_pj_bit = r.io_anchor_wr_pj_bit;
                                       s.io_channel_gbps = r.io_channel_gbps; }   // 1.12.18
            s.e_actpre_pJ_override = rec.idd.e_actpre_pj_override;
            s.e_actpre_vpp_pJ_override = rec.idd.vpp_actpre_pj_override;   // second supply rails
            s.stack_floor_mw = rec.idd.stack_floor_mw;
            if (rec.idd.has_vpp_act) s.vpp_act_ratio = rec.idd.vpp_act_ratio;   // 1.12.18
            if (rec.idd.has_vpp_standby && !r.has_ipp) s.vpp_standby_ratio = rec.idd.vpp_standby_ratio;   // (1.12.142)
            return s;
        };
        for (const auto& kv : rec.idd.by_grade) pf.rows[kv.first] = toSpec(kv.second);
        for (const auto& kv : rec.idd.by_width) pf.width_rows[kv.first] = toSpec(kv.second);   // (1.12.48): idd.by_width
        pf.provenance = rec.idd.provenance; pf.idd3n_bank_state = rec.idd.idd3n_bank_state;
        pf.basis = rec.idd.basis; pf.channels_basis = rec.idd.channels_basis;
        pf.component_factors.apply = rec.component_factors.apply;
        if (rec.component_factors.apply) {
            const auto& c = rec.component_factors;
            pf.component_factors.standby = c.standby; pf.component_factors.standby_premium = c.standby_premium;
            pf.component_factors.act = c.act; pf.component_factors.burst_rd = c.burst_rd; pf.component_factors.burst_wr = c.burst_wr;
            pf.component_factors.refresh = c.refresh; pf.component_factors.pd = c.pd;
        }
        pf.termination.known = true;
        pf.termination.scheme = (rec.termination.scheme == "POD") ? Ramulator::pimid_energy::TermScheme::POD
                              : (rec.termination.scheme == "SSTL") ? Ramulator::pimid_energy::TermScheme::SSTL
                              : (rec.termination.scheme == "LVSTL") ? Ramulator::pimid_energy::TermScheme::LVSTL
                              : Ramulator::pimid_energy::TermScheme::NONE;
        pf.termination.vddq = rec.termination.vddq; pf.termination.ron_rd = rec.termination.ron_rd; pf.termination.rtt_rd = rec.termination.rtt_rd;
        pf.termination.ron_wr = rec.termination.ron_wr; pf.termination.rtt_wr = rec.termination.rtt_wr;
        pf.iddq_band.valid = rec.iddq_band.valid; pf.iddq_band.lo_pj_bit = rec.iddq_band.lo; pf.iddq_band.hi_pj_bit = rec.iddq_band.hi;
        pf.read_guard.valid = rec.read_energy_guard.valid;   // 1.12.18: guard only
        pf.read_guard.max_gain = rec.read_energy_guard.max_generation_gain;
        for (const auto& g : rec.read_energy_guard.references) pf.read_guard.refs.emplace_back(g.label, g.pj_bit);
        /* 1.12.18: the activation VPP ratio's labels and the ACT guard (printed only) */
        if (rec.idd.has_vpp_act) { pf.vpp_act.valid = true; pf.vpp_act.alt_ratio = rec.idd.vpp_act_alt_ratio;
                                   pf.vpp_act.device = rec.idd.vpp_act_device; pf.vpp_act.alt_device = rec.idd.vpp_act_alt_device;
                                   pf.vpp_act.provenance = rec.idd.vpp_act_provenance; }
        if (rec.idd.has_bg_guard) { pf.bg_guard.valid = true; pf.bg_guard.lo_mw = rec.idd.bg_guard_lo_mw;   // 1.12.18 (floor option 2)
                                    pf.bg_guard.hi_mw = rec.idd.bg_guard_hi_mw; }
        if (rec.idd.has_act_guard) { pf.act_guard.valid = true; pf.act_guard.lo = rec.idd.act_guard_lo;
                                     pf.act_guard.ceiling = rec.idd.act_guard_ceiling; pf.act_guard.hi = rec.idd.act_guard_hi; }
        if (rec.idd_temperature.valid) {   // (1.12.88): IDD vs temperature
            const pimid::params::IddTemperatureRec& q = rec.idd_temperature;
            auto& t = pf.idd_temp;
            t.form = (q.form == "LINEAR_STANDBY") ? 1 : 2;
            t.reference_c = q.reference_c; t.lo_c = q.lo_c; t.hi_c = q.hi_c;
            t.s2n = q.slope_idd2n; t.s3n = q.slope_idd3n; t.s2p = q.slope_idd2p;
            t.above_c = q.above_c; t.f0 = q.f_idd0; t.f2n = q.f_idd2n; t.f3n = q.f_idd3n;
            t.f4r = q.f_idd4r; t.f4w = q.f_idd4w; t.f2p = q.f_idd2p;
            t.source = q.provenance;
        }
        pf.default_grade = gradeOfTimingName(rec.timing_preset);   // 1.11.105: the row a bare key takes (DDR5)
        pf.set = true;
        Ramulator::pimid_energy::setPartIddFacts(dt, pf);   // 1.11.105 (IDD-RECORDS step 2): the record is the source
        {
            static std::set<std::string> said;
            if (said.insert(dt).second)
                std::cout << "[params] " << dt << ((pimid::debugChecks() && !pf.provenance.empty()) ? " idd: " + pf.provenance + " row (" : std::string(" idd row (")) << pf.basis << ", " << pf.idd3n_bank_state
                          << ", " << pf.rows.size() << " grade row(s)): the record is the source (IDD-RECORDS step 2, 1.11.105)"
                          << std::endl;
        }
        {   /* 1.12.18: what the record's new columns do in this run (bugs 2b/8a, 3b) */
            static std::set<std::string> said_new;
            if (said_new.insert(dt).second) {
                const bool io_on = Ramulator::pimid_energy::ioShareSplitEnabled();
                const bool vpp_on = Ramulator::pimid_energy::vppDynamicEnabled();
                if (rec.idd.has_vpp_act)   // 1.12.18
                    std::cout << "[params] " << dt << " VPP activate: " << (vpp_on ? "priced" : "NOT priced BY USER OPTION (power.models.dram_vpp_dynamic: false)")
                              << " as " << rec.idd.vpp_act_ratio << " x the VDD activate+precharge energy ("
                              << ((pimid::debugChecks() && !rec.idd.vpp_act_provenance.empty()) ? rec.idd.vpp_act_provenance + ", " : std::string())
                              << "record idd.vpp_act: " << rec.idd.vpp_act_device << "; the other stack column, " << rec.idd.vpp_act_alt_device
                              << ", would give " << rec.idd.vpp_act_alt_ratio << ")."
                              << (rec.idd.has_vpp_standby ? " The standby VPP is the record's idd.vpp_standby ratio (below); no burst or refresh VPP term (no ipp rows)."
                                                          : " No other VPP term is priced for this record (no ipp rows).")
                              << " idd0 is a " << rec.idd.idd0_loop << " current (record idd.idd0_loop: one 1 KB pseudo-channel page per tRC,"
                              << " NOT the JEDEC two-PC IDD0 loop)" << std::endl;
                if (rec.idd.has_vpp_standby) {   // (1.12.142)
                    const bool sb_on = Ramulator::pimid_energy::vppStandbyRatioEnabled();
                    std::cout << "[params] " << dt << " VPP standby: " << (sb_on ? "priced" : "NOT priced BY USER OPTION (power.models.dram_vpp_standby_ratio: false)")
                              << " as " << rec.idd.vpp_standby_ratio << " x the VDD standby power of each unit, on the same state split"
                              << " (" << ((pimid::debugChecks() && !rec.idd.vpp_standby_provenance.empty()) ? rec.idd.vpp_standby_provenance + ", " : std::string())
                              << "record idd.vpp_standby: " << rec.idd.vpp_standby_device
                              << "; the other stack column, " << rec.idd.vpp_standby_alt_device << ", would give " << rec.idd.vpp_standby_alt_ratio
                              << "); an energy ratio, no voltage conversion; the report's +ipp term" << std::endl;
                }
                for (const auto& kv : rec.idd.by_grade) {
                    const pimid::params::IddRow& r = kv.second;
                    const std::string row = kv.first ? dt + " (" + std::to_string(kv.first) + " MT/s row)" : dt;
                    if (r.has_io_share)
                        std::cout << "[params] " << row << ": idd4r/idd4w carry an I/O-equivalent share of " << r.idd4r_io << "/"
                                  << r.idd4w_io << " mA (" << ((pimid::debugChecks() && !r.io_share_provenance.empty()) ? r.io_share_provenance + ", " : std::string())
                                  << "record idd.io_share). "
                                  << (io_on ? (r.io_share_anchored
                                              ? "The array burst is charged without it; the DQ I/O of an access that crosses the pins is priced"
                                                " once, AT THIS SHARE (anchored on a published I/O energy, record idd.io_share.anchor_*;"
                                                " reads and writes; the iddq column of the report carries it) (power.models.dram_io_share_split)"
                                              : "The array burst is charged without it; the DQ I/O of an access that crosses the pins is priced"
                                                " once, by the IDDQ term (power.models.dram_io_share_split)")
                                            : "Kept inside every burst BY USER OPTION (power.models.dram_io_share_split: false): a"
                                              " crossing access also pays the IDDQ term, so its I/O is counted twice")
                                  << std::endl;
                    // the VPP active rows were checked for these records (LPDDR5 VDD1 and GDDR6 VPP too)
                    if (dt != "DDR4" && dt != "DDR5" && dt != "LPDDR5" && dt != "GDDR6") continue;
                    if (!r.has_ipp) {
                        pimid::debugStream(std::cout) << "[params] " << row << " VPP rail (IPP0, IPP4R, IPP4W, IPP5B): NO PUBLISHED SOURCE FOUND"
                                     " (the row cites no IPP table); not priced" << std::endl;
                        continue;
                    }
                    std::string miss;
                    const bool act_route = rec.idd.vpp_actpre_pj_override >= 0.0;   // VPP activation on the override route
                    if (r.ipp0 < 0.0 && !act_route) miss += " IPP0";
                    if (r.ipp4r < 0.0) miss += " IPP4R";
                    if (r.ipp4w < 0.0) miss += " IPP4W";
                    if (r.ipp5b < 0.0) miss += " IPP5B";
                    auto mA = [](double v) { return v < 0.0 ? std::string("n/a") : std::to_string(v).substr(0, std::to_string(v).find('.') + 2); };
                    std::cout << "[params] " << row << " VPP active rows IPP0/IPP4R/IPP4W/IPP5B = " << mA(r.ipp0) << "/" << mA(r.ipp4r)
                              << "/" << mA(r.ipp4w) << "/" << mA(r.ipp5b) << " mA at VPP " << r.vpp << " V: "
                              << (vpp_on ? "priced in the activate, burst and refresh terms (power.models.dram_vpp_dynamic)"
                                         : "NOT priced BY USER OPTION (power.models.dram_vpp_dynamic: false); standby IPP only")
                              << std::endl;
                    if (act_route)
                        std::cout << "[params] " << row << " VPP activate: " << rec.idd.vpp_actpre_pj_override
                                  << " pJ per activation at the maximum, on the activation override's route (record idd.vpp_actpre_pj_override; "
                                  << (vpp_on ? "priced" : "NOT priced BY USER OPTION (power.models.dram_vpp_dynamic: false)")
                                  << "; IPP0 is not used: the IDD0 route is not this record's activation route)" << std::endl;
                    if (!miss.empty())
                        pimid::debugStream(std::cout) << "[params] " << row << ":" << miss << ": NO PUBLISHED SOURCE FOUND in the row's cited source ("
                                  << r.ipp_source << "); not priced" << std::endl;
                }
            }
        }
    }
    parseConfiguration();

    /* 1.11.61: resolve the simulated preset's organisation
     * BEFORE the architecture object is built, so the density stamp and the
     * capacity cross-check below both have it, and so main.cpp's bank_rows
     * derivation can read it off a wrapper that was only initialized. */
    resolvePresetOrganization();
    /* 1.11.63: and its timing row, for the ns stamp below. Both are
     * already resolved by parseConfiguration(); repeated here because this
     * function must not depend on that ordering. */
    resolvePresetTiming();

    // Only create a full Ramulator2 instance when a config file is provided
    // (for cycle-accurate simulation). Default configs (empty path) are used
    // as parameter oracles -- timing/power from DRAMArchitectureV2 suffices.
    if (!config_path_.empty()) {
        createRamulatorInstance();
    }
    checkTranscribedOrganizationShape();   // 1.11.66 (A6): every wrapper, not just co-sim

    // Auto-populate DRAM architecture for timing/power queries.
    // This ensures getTRCD(), getTCAS(), energy methods etc. return
    // calibrated values even without calling enablePIMSupport().
    /* 1.11.57: the SUBSTITUTION SAYS SO.
     *
     * Only DDR4, DDR5, HBM2 and HBM3 have an architecture object. DDR3,
     * LPDDR5 and GDDR6 fall into the else and are handed DDR4-2400's -- a
     * different part, a different speed bin, a different channel width -- and
     * the else said nothing. Every caller then read timings, widths and
     * bandwidths off an object describing DDR4 while believing it described
     * the technology it asked for; main.cpp's ladder printed exactly that, as
     * "the ladder from the GDDR6 architecture object".
     *
     * The adoption site now gates on the reconciliation check, so the false
     * ladder no longer reaches the model. This is the other half: the wrapper
     * records WHICH part the object it holds actually describes, exposes it
     * (getArchitectureTechnology()), and announces the substitution once.
     * Fabricating architecture objects for the three missing technologies
     * would be the dishonest repair; saying which part is being read is not. */
    if (!dram_arch_) {
        // 1.11.59: a fresh object carries its factory
        // organization, so no device width is stamped on it yet.
        arch_device_width_bits_ = 0;
        std::string dt = dram_type_;
        std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
        if (dt == "DDR5") {
            dram_arch_ = pimid::memory::createDDR5_4800_Verified();
        } else if (dt == "HBM2") {
            dram_arch_ = pimid::memory::createHBM2_Verified();
        } else if (dt == "HBM3") {
            dram_arch_ = pimid::memory::createHBM3_Verified();
        } else if (dt == "DDR3") {
            // 1.11.68: DDR3 owns its object; it no longer reads DDR4's.
            dram_arch_ = pimid::memory::createDDR3_1600_Verified();
        } else if (dt == "LPDDR5") {
            // 1.11.69: LPDDR5 owns its object.
            dram_arch_ = pimid::memory::createLPDDR5_6400_Verified();
        } else if (dt == "GDDR6") {
            // 1.11.70: GDDR6 owns its object. No technology reads DDR4's now.
            dram_arch_ = pimid::memory::createGDDR6_14000_Verified();
        } else {
            dram_arch_ = pimid::memory::createDDR4_2400_Verified();
            if (!dt.empty() && dt != "DDR4") {
                static bool announced_substitution = false;
                if (!announced_substitution) {
                    announced_substitution = true;
                    std::cerr << "[mem] NOTE: there is no " << dt
                              << " architecture object in this tree, so the "
                                 "DDR4-2400 one is being read in its place. "
                                 "Every width, internal bandwidth and derived "
                                 "hierarchy figure this wrapper reports for "
                              << dt << " describes DDR4-2400, not " << dt
                              << ". getArchitectureTechnology() reports the "
                                 "part actually being read." << std::endl;
                }
            }
        }
    }

    /* 1.11.59: stamp the configured JEDEC device width onto the
     * object BEFORE anything reads a width, a bandwidth or the reconciliation
     * check below off it. No-op when no width is configured. */
    applyDeviceWidthToArchitecture();

    /* 1.11.61: stamp the simulated preset's density onto the
     * object. AFTER the width -- the width decides which preset row applies --
     * and BEFORE the two checks below, which read the density. */
    applyPresetDensityToArchitecture();
    applyPresetBankGroupingToArchitecture();   // 1.11.72

    /* 1.11.63: and the simulated bin's ns timings, beside the density
     * and for the same reason -- the object describes the part the preset
     * simulates, timings included. */
    applyPresetTimingsToArchitecture();

    /* 1.11.57: this check RUNS now.
     *
     * It was written in 1.11.56 to catch exactly the drift that release
     * fixed, and it sat inside parseConfiguration() behind `if (dram_arch_)`
     * -- but initialize() calls parseConfiguration() first and only
     * populates dram_arch_ afterwards, so the pointer was always null and
     * the guard always false. It never executed once. Gate 1166D's K11 arm
     * reported "mismatch warnings=0" and that was a vacuous pass: zero
     * warnings because nothing ran, not because nothing was wrong. Moved
     * below the population, where it would have caught C001 (the CACTI-IO
     * rate table still at DDR5-4800 and HBM2-2000) on its first run. */
    /* 1.11.56: ONE PART, ONE SPEED BIN -- checked, not trusted.
     *
     * The Ramulator preset above decides the cycles this simulator
     * counts. The DRAM architecture object beside it decides every
     * bandwidth the simulator REPORTS -- chip I/O, rank, channel, and
     * since 1.11.56 the whole per-level hierarchy link ladder. Nothing
     * held the two together, and three of the four had drifted: HBM2
     * 2000 vs the 2400 preset, DDR5 4800 vs the 3200 preset, HBM3 4000
     * vs the 6400 preset. That is D002's defect (DDR4 array at 2400,
     * termination at 3200) repeated at three more technologies, and it
     * is how a device's reported memory bandwidth came to describe a
     * part 1.6x faster than the one whose cycles were being counted.
     *
     * The aggregate is the arithmetic the preset implies, so it is the
     * cross-check: channel_databus_bits x data_rate x channels / 8 must
     * reproduce bandwidth_. A future preset change that forgets the
     * architecture object now fails here instead of quietly re-describing the
     * part. */
    /* 1.11.57: the aggregate is now channel width x rate x
     * CHANNELS. It used to be channel width x rate alone, which was the same
     * arithmetic only because the HBM objects stored the whole stack in a
     * field named for one channel. With that field holding one channel for
     * every family, the channel count has to appear explicitly -- and it comes
     * from the preset above, which is the authority for how many channels this
     * run counts cycles for. DDR keeps channels_ = 1, so nothing moves there. */
    if (dram_arch_) {
        std::string dt = dram_type_;
        std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
        double implied_mbs =
            (dram_arch_->datapath.channel_databus_bits.value_bits / 8.0) *
            dram_arch_->timing.data_rate_mtps *
            static_cast<double>(channels_ > 0 ? channels_ : 1);
        if (!anchor_quiet_ && bandwidth_ > 0 && implied_mbs > 0.0 &&
            std::fabs(implied_mbs - static_cast<double>(bandwidth_)) >
                0.02 * static_cast<double>(bandwidth_)) {
            /* 1.11.60: NAME THE SOURCE THE NUMBER
             * ACTUALLY CAME FROM. This message said "the simulated preset
             * implies <bandwidth_>", and bandwidth_ is not the preset's: for
             * DDR3/DDR5/LPDDR5/GDDR6 it is derivedBwMBs(), i.e.
             * CactiIOWrapper::dramRateMTs() x dramChannelWidthBits() x
             * channels -- PIMID's own rate table, the one the ENERGY path
             * prices from -- and for DDR4/HBM2/HBM3 it is a literal in the
             * branch above. The preset is the one authority of the three that
             * this comparison never consults. It was invisible on DDR3 and
             * LPDDR5, where the rate table and the preset happen to agree
             * (1600 and 6400); GDDR6 is where they differ, and there the line
             * quoted 112000 MB/s as the preset's implication twelve lines
             * after the wrapper had announced that same preset at a different
             * rate entirely. The comparison itself is unchanged and still
             * correct -- it is the rate table against the architecture object
             * -- so only the attribution moves. */
            std::cerr << "[ramulator] WARNING: " << dt
                      << " speed-bin mismatch. This run's configured aggregate "
                         "bandwidth is " << bandwidth_
                      << " MB/s (from PIMID's rate table via "
                         "CactiIOWrapper::dramRateMTs x the part record's channel width x "
                         "channels, or a literal where that table has no row "
                         "-- NOT from the Ramulator timing preset), but the "
                         "architecture object's channel databus x data rate x "
                         "channels gives " << implied_mbs
                      << " MB/s (" << dram_arch_->timing.data_rate_mtps
                      << " MT/s). Cycles come from the preset, reported "
                         "bandwidths come from the architecture object, and "
                         "energy comes from the rate table, so this run counts "
                         "one part and prices another."
                      << std::endl;
        }
    }

    /* 1.11.61: ONE PART, ONE CAPACITY -- checked, not trusted.
     *
     * The companion of the speed-bin check above, and it exists for the same
     * reason: the Ramulator ORG preset decides the device whose cycles are
     * counted, the architecture object's chip_size_mb decides the die area
     * reported and (through bank_size_mb) the contiguous block every placed
     * element addresses, and until this release nothing held the two together.
     * They had drifted 4x-32x across the lineup -- an LPDDR5 run reported
     * 2.75 mm^2 of DRAM silicon while claiming 8 GiB of memory.
     *
     * THE UNIT DIFFERS BY FAMILY, and the check follows the field's declared
     * semantics rather than flattening them:
     *   DDR family: chip_size_mb IS the preset's device capacity. Direct.
     *   HBM:        chip_size_mb is ONE CORE DIE, and a core die fronts two
     *               channels, so chip_size_mb x dies must reproduce the
     *               preset's stack capacity (per-channel density x channels).
     *
     * 1.11.61 -> 1.11.63: THIS CHECK USED TO FIRE ON HBM3 BY DESIGN. IT MUST
     * NOT ANY MORE.
     *
     * The core-die rule kept HBM3's chip_size_mb at 2048 MB against a preset stack of
     * 8 GiB and made the disagreement audible on every HBM3 run rather than
     * silent -- a deliberate, temporary firing, recorded in the 1.11.61 entry
     * as awaiting a rule. The preset-authority rule gave it: the object follows the preset,
     * the wrapper literal has no standing, and applyPresetDensityToArchitecture()
     * now DERIVES the core die as the preset's per-channel density x the two
     * channels a die fronts -- 1024 MB, and 1024 x 8 dies = 8192 MB = the
     * preset's stack.
     *
     * So from this release a firing on ANY technology, HBM3 included, is a REAL
     * ERROR again and not an expected note. Nothing here special-cases HBM3;
     * the check is unchanged and its input moved onto the preset. */
    if (dram_arch_ && preset_org_.valid) {
        std::string dt = dram_type_;
        std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
        const uint64_t chip_mb = dram_arch_->organization.chip_size_mb;
        const int      dies    = getPresetDiesPerStack();
        const uint64_t implied_mb =
            chip_mb * static_cast<uint64_t>(preset_org_.per_channel_density
                                                ? (dies > 0 ? dies : 1) : 1);
        const uint64_t preset_mb = getPresetDeviceCapacityMB();
        /* SAID ONCE PER TECHNOLOGY, unlike the speed-bin check above, and for
         * a reason the speed-bin check does not have: a wrapper is built for a
         * technology the run is NOT configured for at several sites (the HBM3
         * bandwidth reference anchor is queried on every run, whatever its
         * memory technology), and this check fires on HBM3 by design. Without
         * the latch a single DDR4 run prints the HBM3 line fifteen times. The
         * message still names its own technology, so a reader can tell the
         * configured part from a reference query. */
        static std::set<std::string> capacity_warned;
        /* 1.11.61: anchor wrappers stay silent. The B012
         * reference anchors construct an HBM3 wrapper inside EVERY detailed
         * run to read one bandwidth number, and its initialization was
         * emitting the HBM3 capacity warning into DDR4 and HBM2 logs -- a
         * true statement misattributed to a run it does not describe. The
         * warning still fires on every wrapper actually used for the run. */
        if (!anchor_quiet_ && preset_mb > 0 && implied_mb != preset_mb &&
            capacity_warned.insert(dt).second) {
            std::cerr << "[ramulator] WARNING: " << dt
                      << " capacity mismatch between the architecture object "
                         "and the org preset this run simulates. The object's "
                         "chip_size_mb is " << chip_mb << " MB";
            if (preset_org_.per_channel_density) {
                std::cerr << " (a CORE DIE) x " << (dies > 0 ? dies : 1)
                          << " dies = " << implied_mb << " MB per stack";
            } else {
                std::cerr << " per device";
            }
            std::cerr << ", but preset " << preset_org_.preset_name << " ("
                      << preset_org_.preset_source << ") gives " << preset_mb
                      << " MB";
            if (preset_org_.per_channel_density) {
                std::cerr << " per stack (" << preset_org_.density_mb
                          << " MB/channel x " << channels_ << " channels)";
            }
            std::cerr << ". Cycles come from the preset; the reported DRAM die "
                         "area and the per-element contiguous block come from "
                         "the object, so this run counts one part and sizes "
                         "another."
                      << std::endl;
        }
    }

    /* 1.12.18: the record's GUARD lines (derived
     * total read energy vs published older-generation figures; the anchored
     * I/O vs the IDDQ band), computed in the energy backend from this
     * wrapper's own timings. Once per technology, never from a reference
     * anchor (an HBM3 anchor inside another technology's run is not an HBM3
     * run). Report only: nothing is priced or adjusted here. */
    if (!anchor_quiet_) {
        std::string dt = dram_type_;
        std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
        static std::set<std::string> guard_said;
        if (guard_said.insert(dt).second) {
            for (const auto& line : Ramulator::pimid_energy::readEnergyGuardLines(
                     energyKey(), getTRC(), getTRAS(), getAccessBurstNs(), device_width_,
                     static_cast<int>(getBanksPerBankGroup() * getBankGroupsPerChip()),
                     static_cast<double>(getRowStrideBytes())))
                pimid::debugStream(std::cout) << line << std::endl;
        }
    }

    current_cycle_ = 0;
    resetStats();
}

/* 1.11.59: THE DEVICE WIDTH REACHES THE WIDTHS, not only the
 * energy.
 *
 * What the audit found: setDeviceWidth() wrote device_width_ and nothing else.
 * That string was read at exactly two places, both array-energy calls, where it
 * sets how many devices a rank access lights up (4/8/16). Every WIDTH the
 * wrapper reports came from the architecture object instead, and the DDR
 * objects hold a fixed 8-bit chip DQ -- so with memory.dram.device_width: x16
 * set, one run priced the rank as 4 devices for energy and modelled it as 8
 * devices of 8 pins for bandwidth, and the hierarchy link ladder's L3 rung (the
 * level literally named "chip DQ pins") was 8 bits for an x4 part and an x16
 * part alike. Worse than the number: architecture_extractor.h stamped that 8
 * VERIFIED with the source "Extracted from Ramulator device configuration
 * (x4/x8/x16)" -- a provenance claim on a value that ignored the width.
 *
 * The repair is the one the finding asks for first: make the object honour the
 * width. Four coupled quantities move together, and each is JEDEC organization
 * rather than a new constant:
 *
 *   chip_io_bits          = the configured width. That IS the x4/x8/x16 datum.
 *   chips_per_rank        = rank_databus_bits / width. A DDR3 or DDR4 rank
 *                           presents 64 data bits, a DDR5 sub-channel's 32, so it takes 64/width or 32/width devices
 *                           to build one -- the same arithmetic, from the same
 *                           reasoning, as chipsPerRankForDeviceWidth() in
 *                           main.cpp (1.11.57, latent A013) and the die-count
 *                           helper beside it. It also makes the extractor's
 *                           "chips_per_rank x chip_io_bits" description of the
 *                           rank bus TRUE for DDR-class parts.
 *   prefetch_datapath_bits = prefetch length x width. The field's own factory
 *                           comment defines it that way ("8n prefetch x 8-bit
 *                           I/O" for DDR4, "16n prefetch x 8-bit I/O" for
 *                           DDR5); the prefetch LENGTH is what JEDEC fixes, and
 *                           it is recovered from the object rather than
 *                           re-tabulated here.
 *   bank_groups_per_chip  = halved at x16 on DDR4 (4 -> 2) and DDR5 (8 -> 4),
 *                           which is the JEDEC coupling main.cpp already
 *                           applies to the hierarchy at the same site that
 *                           calls setDeviceWidth(). Leaving it would have the
 *                           object and the hierarchy describe two different
 *                           parts of the same run.
 *
 * WHAT DOES NOT MOVE: rank_databus_bits and channel_databus_bits. A rank is 64
 * bits wide (32 on a DDR5 sub-channel) whatever devices build it, which is the whole point of the width
 * knob, so the rank rung of the ladder and the speed-bin reconciliation check
 * are untouched. And at x8 -- the default, and what every corpus cell ran --
 * all four assignments above reproduce the factory values exactly, so no
 * existing result moves. Only x4 and x16 move, and they were wrong.
 *
 * HBM is excluded and says so: a stack has no x4/x8/x16 device width. main.cpp
 * already refuses the key for HBM; this is the wrapper refusing it on its own
 * authority, since the wrapper is reachable without main.cpp.
 *
 * RESIDUAL, stated rather than papered over: the DEFAULT Ramulator2 config
 * this wrapper generates in parseConfiguration() still names a fixed org
 * preset per technology ("DDR4_8Gb_x8", "DDR5_8Gb_x8", ...), so on that path
 * the timing model's device organization does not follow this key -- only the
 * YAML main.cpp writes for the zsim path does (writeRamulatorConfigYaml takes
 * the width). This function fixes the widths the wrapper REPORTS; it does not
 * claim to have re-bound the preset the timing model would parse. */
double RamulatorWrapper::modelledRateMTs() const {
    const double table = PIMID::CactiIOWrapper::dramRateMTs(dram_type_);
    if (preset_timing_.valid && preset_timing_.rate_mtps > 0) {
        const double preset = preset_timing_.rate_mtps;
        static std::set<std::string> said;
        if (table > 0.0 && std::fabs(table - preset) > 1.0 && !anchor_quiet_ &&
            said.insert(dram_type_ + std::to_string(int(preset))).second) {
            std::cerr << "[mem] NOTE: " << dram_type_ << " is modelled at the preset's "
                      << preset << " MT/s; the static rate table still says " << table
                      << " MT/s and is ignored (one authority: the preset: org "
                      << preset_org_.preset_name << ", timing "
                      << preset_timing_.preset_name << ")." << std::endl;   // 1.11.91
        }
        return preset;
    }
    return table;
}

std::string RamulatorWrapper::energyKey() const {
    std::string dt = dram_type_;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
    if (dt == "DDR5") return dt + "-" + std::to_string(ddr5_grade_mtps_);
    /* (1.12.48): a device width the record publishes its own column for (idd.by_width) prices
     * that row ("DDR3-x16"); a width it does not publish keeps the single row, as before. */
    if (Ramulator::pimid_energy::hasWidthRow(dt, device_width_)) return dt + "-" + device_width_;
    return dram_type_;
}

void RamulatorWrapper::setDdr5SpeedGrade(int mtps) {
    /* 1.11.101: unset -> the part record's grade (effectiveDdr5GradeMTs). 1.12.18: unset at a call site means
     * "the run's knob": when main has recorded a run-wide grade, 0 keeps it (a site that passes no grade used to
     * pass the literal 4800, which equalled the record by coincidence; with the record at 5600 it would have
     * silently priced a 4800 run at 5600, or the default at 4800). */
    if (mtps == 0) { ddr5_grade_mtps_ = s_run_knobs_set_ ? s_run_ddr5_grade_mtps_ : 0; return; }
    if (mtps != 3200 && mtps != 4000 && mtps != 4800 && mtps != 5600) {
        std::cerr << "[mem] FATAL: memory.dram.ddr5_speed_grade = " << mtps
                  << " is not one of 3200 / 4000 / 4800 / 5600 -- the grades for "
                     "which this tree holds a timing bin (JESD79-5D Tables 283 / 287 "
                     "/ 289) AND a matching IDD row (Micron MT60B Rev A = 4800B, "
                     "Rev D = 5600B; the 3200 and 4000 rows "
                  << (pimid::debugChecks() ? "DERIVED" : "scaled") << " from the 4800 column by data rate)."
                  << std::endl;
        std::exit(2);
    }
    ddr5_grade_mtps_ = mtps;
}

static bool isOrgPowerOfTwo(int v) {
    return v > 0 && (v & (v - 1)) == 0;
}

static bool hasRamulatorRefreshEntry(const std::string& dt, uint64_t density_Mb, const char*& valid_list) {
    if (dt == "DDR3") {
        valid_list = "1024, 2048, 4096, 8192 Mb (1/2/4/8 Gb)";
        return density_Mb == 1024 || density_Mb == 2048 || density_Mb == 4096 || density_Mb == 8192;
    }
    if (dt == "DDR4" || dt == "LPDDR5") {
        valid_list = "2048, 4096, 8192, 16384 Mb (2/4/8/16 Gb)";
        return density_Mb == 2048 || density_Mb == 4096 || density_Mb == 8192 || density_Mb == 16384;
    }
    if (dt == "DDR5") {
        valid_list = "8192, 16384, 32768 Mb (8/16/32 Gb)";
        return density_Mb == 8192 || density_Mb == 16384 || density_Mb == 32768;
    }
    if (dt == "GDDR6") {
        valid_list = "4096, 8192, 16384 Mb (4/8/16 Gb)";
        return density_Mb == 4096 || density_Mb == 8192 || density_Mb == 16384;
    }
    if (dt == "HBM2" || dt == "HBM3") {
        valid_list = "2048, 4096, 8192, 16384 Mb per channel (2/4/8/16 Gb/ch)";
        return density_Mb == 2048 || density_Mb == 4096 || density_Mb == 8192 || density_Mb == 16384;
    }
    valid_list = "none";
    return false;
}

bool RamulatorWrapper::applyOrganizationOverride(const std::string& dram_impl,
                                                 PresetOrganization& org,
                                                 int bank_groups, int banks_per_group,
                                                 std::string& err) {
    err.clear();
    if (bank_groups < 0) {
        err = "memory.organization.bank_groups = " + std::to_string(bank_groups) +
              " is invalid; valid values: 0 (unset/preset) or a positive power-of-two integer.";
        return false;
    }
    if (banks_per_group < 0) {
        err = "memory.organization.banks_per_group = " + std::to_string(banks_per_group) +
              " is invalid; valid values: 0 (unset/preset) or a positive power-of-two integer.";
        return false;
    }
    if (bank_groups == 0 && banks_per_group == 0) return true;
    if (!org.valid) {
        err = "cannot apply memory.organization override onto an invalid preset organization.";
        return false;
    }

    std::string dt = dram_impl;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);

    const int base_bg = (org.preset_bank_groups > 0) ? org.preset_bank_groups : org.bank_groups;
    const int base_bpg = (org.preset_banks_per_group > 0) ? org.preset_banks_per_group : org.banks_per_group;
    const uint64_t base_mb = (org.preset_density_mb > 0) ? org.preset_density_mb : org.density_mb;

    // DDR3 has no bankgroup level in Ramulator (channel, rank, bank, row, column).
    if (dt == "DDR3" && bank_groups > 0 && bank_groups != 1) {
        err = "memory.organization.bank_groups = " + std::to_string(bank_groups) +
              " cannot be built for DDR3 (DDR3 has no bankgroup level in Ramulator: channel/rank/bank/row/column). "
              "Valid values for memory.organization.bank_groups on DDR3: 0 (unset) or 1; "
              "use memory.organization.banks_per_group (2, 4, 8 or 16 on 4 Gb; 1, 2, 4 or 8 on 8 Gb).";
        return false;
    }

    const int eff_bg = (bank_groups > 0) ? bank_groups : base_bg;
    const int eff_bpg = (banks_per_group > 0) ? banks_per_group : base_bpg;

    if (eff_bg == base_bg && eff_bpg == base_bpg) {
        org.overridden = false;
        return true;
    }

    if (!isOrgPowerOfTwo(eff_bg)) {
        err = "memory.organization.bank_groups = " + std::to_string(eff_bg) +
              " must be a positive power of two (Ramulator address mappers require power-of-two counts; "
              "valid values: 1, 2, 4, 8, ... yielding a tabulated refresh density).";
        return false;
    }
    if (!isOrgPowerOfTwo(eff_bpg)) {
        err = "memory.organization.banks_per_group = " + std::to_string(eff_bpg) +
              " must be a positive power of two (Ramulator address mappers require power-of-two counts; "
              "valid values: 1, 2, 4, 8, ... yielding a tabulated refresh density).";
        return false;
    }

    // HBM folds 2 pseudo-channels into bank_groups, so Ramulator's bankgroup is eff_bg / 2.
    if ((dt == "HBM2" || dt == "HBM3") && (eff_bg % 2 != 0)) {
        err = "memory.organization.bank_groups = " + std::to_string(eff_bg) +
              " cannot be built for " + dt + " (HBM folds 2 pseudo-channels into bank_groups, so Ramulator bankgroup = bank_groups / 2). "
              "Valid values for memory.organization.bank_groups on " + dt +
              ": positive even powers of two (e.g. 2, 4, 8, 16) yielding a tabulated per-channel density.";
        return false;
    }

    const uint64_t base_banks_per_unit = static_cast<uint64_t>(base_bg) * static_cast<uint64_t>(base_bpg);
    const uint64_t eff_banks_per_unit = static_cast<uint64_t>(eff_bg) * static_cast<uint64_t>(eff_bpg);
    const uint64_t base_Mb = base_mb * 8ULL;
    if (base_banks_per_unit == 0 || (base_Mb * eff_banks_per_unit) % base_banks_per_unit != 0) {
        err = "memory.organization (" + std::to_string(eff_bg) + " x " + std::to_string(eff_bpg) +
              ") does not scale " + org.preset_name + " (" + std::to_string(base_Mb) + " Mb over " +
              std::to_string(base_banks_per_unit) + " banks) to an integer Mb density.";
        return false;
    }

    const uint64_t scaled_Mb = (base_Mb * eff_banks_per_unit) / base_banks_per_unit;
    const char* valid_densities = "";
    if (!hasRamulatorRefreshEntry(dt, scaled_Mb, valid_densities)) {
        const uint64_t bank_Mb = base_Mb / base_banks_per_unit;
        std::ostringstream valid_banks;
        bool first = true;
        for (uint64_t d : {1024ULL, 2048ULL, 4096ULL, 8192ULL, 16384ULL, 32768ULL}) {
            const char* dummy = "";
            if (hasRamulatorRefreshEntry(dt, d, dummy) && bank_Mb > 0 && d % bank_Mb == 0) {
                if (!first) valid_banks << ", ";
                valid_banks << (d / bank_Mb);
                first = false;
            }
        }
        err = "memory.organization (" + std::to_string(eff_bg) + " bank_groups x " + std::to_string(eff_bpg) +
              " banks_per_group = " + std::to_string(eff_banks_per_unit) + " banks) on " + org.preset_name +
              " gives density " + std::to_string(scaled_Mb) + " Mb, which has no refresh timing entry in " + dt +
              ".cpp (tabulated densities: " + valid_densities + "; valid bank counts for " + org.preset_name +
              ": " + valid_banks.str() + ").";
        return false;
    }

    if (scaled_Mb % 8ULL != 0) {
        err = "scaled density " + std::to_string(scaled_Mb) + " Mb is not a whole number of MB.";
        return false;
    }

    org.bank_groups = eff_bg;
    org.banks_per_group = eff_bpg;
    org.banks_in_density = static_cast<int>(eff_banks_per_unit) * org.channels_in_density;
    org.density_mb = scaled_Mb / 8ULL;
    org.overridden = true;

    const uint64_t bits = static_cast<uint64_t>(org.banks_in_density) * org.rows_per_bank *
                          org.cols_per_row * static_cast<uint64_t>(org.dq_bits);
    const uint64_t declared_bits = org.density_mb * 1024ULL * 1024ULL * 8ULL;
    if (bits != declared_bits) {
        err = "internal density check failed after memory.organization override.";
        org.valid = false;
        return false;
    }
    return true;
}

std::string RamulatorWrapper::orgOverrideYaml(const std::string& dram_impl,
                                              const PresetOrganization& org,
                                              const std::string& before,
                                              const std::string& after) {
    if (!org.valid || !org.overridden) return "";
    std::string dt = dram_impl;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
    const uint64_t density_Mb = org.density_mb * 8ULL;
    std::ostringstream o;
    if (dt == "DDR3") {
        o << before << "bank: " << org.banks_per_group << after
          << before << "density: " << density_Mb << after;
    } else if (dt == "HBM2" || dt == "HBM3") {
        o << before << "bankgroup: " << (org.bank_groups / 2) << after
          << before << "bank: " << org.banks_per_group << after
          << before << "density: " << density_Mb << after;
    } else {
        o << before << "bankgroup: " << org.bank_groups << after
          << before << "bank: " << org.banks_per_group << after
          << before << "density: " << density_Mb << after;
    }
    return o.str();
}

void RamulatorWrapper::setOrganizationOverride(int bank_groups, int banks_per_group) {
    if (bank_groups < 0 || banks_per_group < 0) {
        std::cerr << "[config] FATAL: memory.organization.{bank_groups, banks_per_group} must be >= 0 (0 = preset)." << std::endl;
        std::exit(2);
    }
    if (bg_per_chip_override_ == bank_groups && banks_per_bg_override_ == banks_per_group) return;
    bg_per_chip_override_ = bank_groups;
    banks_per_bg_override_ = banks_per_group;
    resolvePresetOrganization();
    if (config_path_.empty() && !config_yaml_.empty()) {
        parseConfiguration();
    }
    applyPresetDensityToArchitecture();
    applyPresetBankGroupingToArchitecture();
    if (config_path_.empty() && !config_yaml_.empty()) {
        derivePresetCapacityAndBandwidth();
    }
}

void RamulatorWrapper::setChannels(int channels) {
    if (channels < 0) {
        std::cerr << "[config] FATAL: memory.channels = " << channels
                  << " is not allowed; give a positive whole number." << std::endl;
        std::exit(2);
    }
    if (channels > 0) {
        std::string dt = dram_type_;
        std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
        if (pimid::params::hasDramPartRecord(dt)) {
            const pimid::params::DramPartRecord& rec = pimid::params::dramPartRecord(dt);
            if (rec.stack_dies > 0) {
                if (channels != rec.channels) {
                    std::cerr << "[config] FATAL: memory.channels = " << channels
                              << " is not allowed for " << dt
                              << " (stacked part: " << rec.stack_dies
                              << " dies); allowed value: " << rec.channels << "." << std::endl;
                    std::exit(2);
                }
            } else if (rec.channels > 0 && (channels < rec.channels || channels % rec.channels != 0)) {
                std::cerr << "[config] FATAL: memory.channels = " << channels
                          << " is not allowed for " << dt
                          << "; allowed values: whole multiples of " << rec.channels
                          << " (" << rec.channels << ", " << (2 * rec.channels) << ", ...)." << std::endl;
                std::exit(2);
            }
        }
    }
    if (channels_override_ == channels) return;
    channels_override_ = channels;
    if (config_path_.empty() && !config_yaml_.empty()) {
        parseConfiguration();
    }
    applyPresetDensityToArchitecture();
    if (config_path_.empty() && !config_yaml_.empty()) {
        derivePresetCapacityAndBandwidth();
    }
}

void RamulatorWrapper::setDeviceWidth(const std::string& w) {
    device_width_ = w;
    applyDeviceWidthToArchitecture();  // no-op until dram_arch_ exists
    /* 1.11.61: the width selects the org preset row (rows and
     * bank groups move with it), so a width set AFTER initialize() must
     * re-resolve the preset and re-stamp the density. Before initialize() this
     * is harmless: initialize() resolves and stamps again. */
    resolvePresetOrganization();
    applyPresetDensityToArchitecture();
    applyPresetBankGroupingToArchitecture();   // 1.11.72  // no-op until dram_arch_ exists
    /* 1.11.63: the width also selects the devices-per-rank the
     * capacity derivation counts, so re-derive capacity_ (and, harmlessly,
     * bandwidth_, which the width does not reach) and re-stamp the ns bin.
     * Only on the DEFAULT path: with a config FILE the YAML is the authority
     * for both, and parseConfiguration() has already applied it. */
    if (config_path_.empty() && (!config_yaml_.empty() || dram_arch_))   // (1.14.26): before initialize() there is nothing to re-derive
        derivePresetCapacityAndBandwidth();
    applyPresetTimingsToArchitecture();  // no-op until dram_arch_ exists
}

void RamulatorWrapper::applyDeviceWidthToArchitecture() {
    if (!dram_arch_ || device_width_.empty()) return;

    int w_bits = 0;
    if (device_width_ == "x4")       w_bits = 4;
    else if (device_width_ == "x8")  w_bits = 8;
    else if (device_width_ == "x16") w_bits = 16;
    if (w_bits == 0) {
        static bool warned_bad_width = false;
        if (!warned_bad_width) {
            warned_bad_width = true;
            std::cerr << "[mem] WARNING: device width \"" << device_width_
                      << "\" is not one of x4/x8/x16. The architecture object "
                         "keeps its factory organization, so the chip DQ width, "
                         "the devices per rank and every figure derived from "
                         "them describe an x"
                      << dram_arch_->datapath.chip_io_bits.value_bits
                      << " part, not the configured one." << std::endl;
        }
        return;
    }

    std::string dt = dram_type_;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
    if (dt.rfind("HBM", 0) == 0) {
        static bool warned_hbm_width = false;
        if (!warned_hbm_width) {
            warned_hbm_width = true;
            std::cerr << "[mem] NOTE: a device width (" << device_width_
                      << ") was set for " << dt
                      << ", which has no x4/x8/x16 device organization -- an "
                         "HBM stack's interface is fixed 128-bit channels. The "
                         "width is IGNORED for the architecture object and the "
                         "widths derived from it." << std::endl;
        }
        return;
    }

    if (arch_device_width_bits_ == w_bits) return;  // already stamped

    // The width currently described by this object: the stamp if one was
    // applied, otherwise the factory's own chip DQ width.
    const int base_w = arch_device_width_bits_ > 0
                           ? arch_device_width_bits_
                           : dram_arch_->datapath.chip_io_bits.value_bits;
    if (base_w <= 0) return;

    // Prefetch LENGTH (8n, 16n, ...) recovered from the object it was written
    // on, so the JEDEC number is not re-tabulated in a second place.
    const int prefetch_length =
        dram_arch_->datapath.prefetch_datapath_bits.value_bits / base_w;

    dram_arch_->datapath.chip_io_bits.value_bits = w_bits;
    dram_arch_->datapath.chip_io_bits.status =
        pimid::memory::VerificationStatus::VERIFIED;
    dram_arch_->datapath.chip_io_bits.source =
        "JEDEC device organization " + device_width_ +
        ", from the configured memory.dram.device_width -- the same key that "
        "sets the array-energy device count. NOT read from a Ramulator device "
        "object; this wrapper's default config still names a fixed x8 org "
        "preset.";
    dram_arch_->datapath.chip_io_bits.notes =
        "External package DQ pins of one device";

    const int rank_bits = dram_arch_->datapath.rank_databus_bits.value_bits;
    if (rank_bits > 0) {
        dram_arch_->organization.chips_per_rank = rank_bits / w_bits;
    }

    if (prefetch_length > 0) {
        dram_arch_->datapath.prefetch_datapath_bits.value_bits =
            prefetch_length * w_bits;
        dram_arch_->datapath.prefetch_datapath_bits.notes =
            std::to_string(prefetch_length) + "n prefetch x " +
            std::to_string(w_bits) + "-bit device I/O";
    }

    // JEDEC couples the bank-group count to the width on DDR4 and DDR5; the
    // same table main.cpp applies to the hierarchy at the calling site.
    if (dt == "DDR4")      dram_arch_->organization.bank_groups_per_chip = (w_bits == 16) ? 2 : 4;
    else if (dt == "DDR5") dram_arch_->organization.bank_groups_per_chip = (w_bits == 16) ? 4 : 8;

    arch_device_width_bits_ = w_bits;

    if (w_bits != 8) {
        static bool announced_width = false;
        if (!announced_width) {
            announced_width = true;
            std::cerr << "[mem] NOTE: " << dt << " architecture object stamped "
                      << device_width_ << ": chip DQ " << w_bits << " bits, "
                      << dram_arch_->organization.chips_per_rank
                      << " devices per " << rank_bits << "-bit rank. The rank "
                         "and channel buses are unchanged -- they keep their "
                         "width whatever devices build them." << std::endl;
        }
    }
}

void RamulatorWrapper::loadConfig(const std::string& config_path) {
    config_path_ = config_path;
    parseConfiguration();
}

void RamulatorWrapper::parseConfiguration() {
    /* 1.11.63: the preset pair is resolved FIRST, because the
     * per-technology branch below no longer states a capacity or (for DDR4 and
     * both HBM stacks) a bandwidth -- it derives both from that pair. Both
     * resolvers depend only on dram_type_ and device_width_, so they are safe
     * this early and idempotent when initialize() calls them again. */
    resolvePresetOrganization();
    resolvePresetTiming();

    // Try to load PIMID configuration and convert to Ramulator format
    if (config_path_.empty()) {
        // Generate correct Ramulator2 YAML config based on DRAM type
        std::string dt = dram_type_;
        std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);

        // Helper lambda: generate Ramulator2 YAML config
        auto makeConfig = [this](const std::string& dram_impl, const std::string& org_preset,
                            const std::string& timing_preset) -> std::string {
            /* 1.11.66: DDR5's impl REQUIRES the RFM param group (it throws
             * "ParamGroup RFM is not specified" otherwise). main.cpp's co-sim
             * emitter has supplied "RFM: BRC: 2" all along; this oracle-side
             * config never did, which went unnoticed because oracles never
             * instantiated -- until the shape check needed to. Same value as
             * main.cpp so the two emitters describe one part. */
            const std::string rfm = (dram_impl == "DDR5") ? "\n    RFM:\n      BRC: 2" : "";
            /* 1.11.96: THE MAPPER'S COLUMN
             * GRANULARITY IS THE BURST. Ramulator's linear mappers take one
             * column address per tx_bytes = internal_prefetch x channel_width
             * / 8, and every impl defaults channel_width (64, DDR5/LPDDR5 32)
             * when the config omits it -- which this config did. HBM2 at the
             * default 64 made a 16 B column against its 32 B BL2 x 128-bit
             * burst (two Ramulator columns per burst, the row span halved);
             * GDDR6 x16 at 64 made a 64 B column against its 32 B BL16 burst.
             * The width written here makes prefetch x width / 8 equal the
             * bytes one burst moves under the access-path rule the array
             * energy and the controller's column-command count use
             * (getBurstsPerAccess): DDR3/DDR4 64-bit BL8 = 64 B (prefetch 8:
             * 64); DDR5 32-bit sub-channel BL16 = 64 B (prefetch 16: 32);
             * LPDDR5 x16 BL16 = 32 B (prefetch 8: 32); GDDR6 x16 BL16 = 32 B
             * (prefetch 8: 32); HBM2 128-bit legacy BL2 = 32 B (prefetch 2:
             * 128); HBM3 32-bit pseudo-channel BL8 = 32 B (prefetch 2: 128;
             * (1.12.37) T1: was 256, a 64 B column = twice the pseudo-channel's
             * burst, JESD238B.01 3.1.2). */
            const std::string cw = std::to_string(ramulatorChannelWidthBits(dram_impl));
            return "Frontend:\n  impl: GEM5\n\nMemorySystem:\n  impl: GenericDRAM\n  clock_ratio: 1\n"
                   "  DRAM:\n    impl: " + dram_impl + "\n    org:\n      preset: " + org_preset +
                   "\n      channel_width: " + cw +
                   orgOverrideYaml(dram_impl, preset_org_, "\n      ", "") +   // (1.14.26)
                   "\n    timing:\n      preset: " + timing_preset + recordTimingOverrideYaml(dram_impl, "\n      ", "") +
                   timingClocksYaml(timing_clocks_, "\n      ", "") + refreshKindYaml(dram_impl, "\n    ", "") + rfm +   // 1.12.19
                   "\n  Controller:\n    impl: Generic\n" + writeDrainYaml(wr_high_, wr_low_) +   // 1.12.18 (write drain)
                   "    Scheduler:\n      impl: FRFCFS\n"
                   "    RefreshManager:\n      impl: AllBank\n"
                   + refreshTemperatureYaml(dram_impl, temperature_k_, "      ", "\n") +   // (1.12.86): refresh at the operating temperature
                   rowPolicyYaml(dram_impl, row_idle_timeout_, row_closed_mode_, row_host_policy_) +   // 1.12.18 (row policy rule): was ClosedRowPolicy cap 4 for every technology
                   "  AddrMapper:\n    impl: RoBaRaCoCh\n";
        };

        /* 1.11.52: BANDWIDTH IS derived, and a preset that
         * cannot express the modelled rate says so.
         *
         * These branches carried a literal MB/s beside a Ramulator timing
         * preset, and the two drifted apart from the rate the ENERGY path
         * prices at: DDR5 was configured at the DDR5_3200AN preset with a
         * literal 25600 MB/s while pimid_energy and CACTI-IO price DDR5 at
         * 4800 MT/s; GDDR6 carried 64000 MB/s against a 14000 MT/s energy
         * rate. Bandwidth is now rate x channel width x channels from the
         * SAME rate table the energy path uses (spec primitives), so the
         * literal cannot drift.
         *
         * The preset mismatch is NOT silently resolved: upstream Ramulator2
         * ships no DDR5 timing bin above 3200, so the timing model genuinely
         * cannot run at the modelled 4800. That is a modelling limitation,
         * and it is announced once here rather than hidden in two numbers
         * that disagree.
         *
         * 1.11.63: the derivedBwMBs() lambda that used to sit here is
         * GONE, and with it the last three bandwidth literals (DDR4 19200,
         * HBM2 307000, HBM3 819000) and all seven capacity literals. D016
         * derived the bandwidth for four technologies and left three stating
         * it, which is the same split the preset-authority rule removes everywhere else. Both
         * quantities are now derived for all seven, once, in
         * derivePresetCapacityAndBandwidth() below the chain -- so a branch
         * here names a preset and a channel count and nothing else.
         *
         * 1.11.67 (re-sim pre-flight): THE NOTE THIS LAMBDA PRINTED WAS
         * FALSE. It compared the static rate table against the preset and
         * claimed that energy, termination and bandwidth follow the TABLE --
         * true before 1.11.63, when modelledRateMTs() made the preset the one
         * authority for all three. On every default DDR5 run since 1.11.66
         * (table 3200, preset 4800B) it announced "modelled at 3200 MT/s
         * (energy, termination and bandwidth)" one line before
         * modelledRateMTs() announced the opposite, and the first line was the
         * wrong one. The disclosure it existed for is still made, once and
         * correctly, by modelledRateMTs() itself ("the static rate table
         * still says X and is ignored"). The lambda is now a no-op kept so
         * the per-technology branches keep naming their preset and rate in
         * one place, where a future reader looks for them. */
        auto sayPresetRate = [](const std::string&, const char*, double) {
        };

        /* 1.11.66 (exposed by the shape check): the org preset named here
         * must follow the run's device width, as the transcription already
         * does -- the x8 literal made an x4/x16 run transcribe one part and
         * simulate another (caught the first time the check ran on an x4
         * DDR5 config). */
        /* 1.11.101 (step 2): the preset pair the record names (knobs applied in
         * the resolvers), the channel count the record states. The seven
         * per-technology branches that stood here were a second copy of the
         * preset names and the channel counts; the impl name is the technology. */
        resolvePresetTiming();
        resolvePresetOrganization();
        {
            const pimid::params::DramPartRecord& rec = pimid::params::dramPartRecord(dt);
            config_yaml_ = makeConfig(dt, preset_org_.preset_name, preset_timing_.preset_name);
            channels_ = static_cast<uint32_t>(channels_override_ > 0 ? channels_override_ : rec.channels);
            ranks_per_channel_ = 1;
            (void)sayPresetRate;
        }

        /* 1.11.63: banks per rank, from the preset instead of beside
         * it. Two of the seven literals disagreed with the preset they were
         * written next to -- DDR4 said 8 against DDR4_8Gb_x8's 16, HBM3 said
         * 16 against HBM3_4Gb's 32 -- which is the third private copy of the
         * organisation the 1.11.61 header note named and did not actually
         * remove. channels_in_density divides out GDDR6's double count: its 32
         * banks span both channels, and this field is multiplied by channels_
         * at its one consumer (the refresh-energy bank population). */
        if (preset_org_.valid && preset_org_.banks_in_density > 0) {
            const int cid = preset_org_.channels_in_density > 0
                                ? preset_org_.channels_in_density : 1;
            banks_per_rank_ =
                static_cast<uint32_t>(preset_org_.banks_in_density / cid);
        }

        /* 1.11.63: capacity and bandwidth, derived from the preset pair
         * the branch above named. Must run AFTER the branch, which sets the
         * channel and rank counts both derivations read. */
        derivePresetCapacityAndBandwidth();

    } else {
        // Load configuration from file
        std::ifstream config_file(config_path_);
        if (config_file.is_open()) {
            std::stringstream buffer;
            buffer << config_file.rdbuf();
            config_yaml_ = buffer.str();

            try {
                YAML::Node config = YAML::Load(config_yaml_);

                // Parse basic parameters
                if (config["dram"]) {
                    auto dram = config["dram"];
                    if (dram["channels"]) channels_ = dram["channels"].as<uint32_t>();
                    if (dram["ranks"]) ranks_per_channel_ = dram["ranks"].as<uint32_t>();
                    if (dram["banks"]) banks_per_rank_ = dram["banks"].as<uint32_t>();
                    if (dram["capacity"]) capacity_ = dram["capacity"].as<uint64_t>();
                    if (dram["bandwidth"]) bandwidth_ = dram["bandwidth"].as<uint64_t>();
                }
            } catch (const YAML::Exception& e) {
                std::cerr << "Warning: Failed to parse YAML config: " << e.what() << std::endl;
                std::cerr << "Using default DDR4 configuration" << std::endl;
            }
        }
    }
}


/* 1.11.66: THE SHAPE CHECK. Every organization
 * cross-check this tree had was a PRODUCT identity -- density == banks x
 * rows x cols x dq, capacity == chip x dies -- and a transcription carrying
 * half the banks and twice the rows satisfies every one of them. That is how
 * the HBM2 org shipped wrong for three releases (1174A), how the DDR3
 * transcription went stale against the 1.11.63 preset unnoticed, and
 * how the DDR5 bank count sat at 2x the part. This binds the
 * transcription FIELD BY FIELD to the device Ramulator actually instantiates
 * from the preset the run names: banks, rows and columns must each agree,
 * not just their product. A disagreement is FATAL -- getPresetRowsPerBank()
 * is the sole authority for subarrays_per_bank, the tree shape and
 * pages_per_unit, so a wrong shape here is a wrong part everywhere.
 *
 * It is its own step of initialize() so it runs for EVERY wrapper --
 * including the parameter oracles (empty config_path_) that never build a
 * Ramulator instance, which are exactly the wrappers whose rows feed the
 * device-scope tree. With no live instance a throwaway one is built from
 * config_yaml_ purely to read its organization (construction only, no
 * ticks) and discarded. PIMID_ORG_BREAK=1 forces the mismatch so a gate can
 * prove the check fires. */
void RamulatorWrapper::checkTranscribedOrganizationShape() {
    if (!preset_org_.valid) return;
    Ramulator::pimid_probe::LiveOrganization live;
    if (ramulator_memory_system_) {
        live = Ramulator::pimid_probe::liveOrganization(ramulator_memory_system_.get());
    } else {
        try {
            YAML::Node cfg = YAML::Load(config_yaml_);
            auto* probe_sys = Ramulator::Factory::create_memory_system(cfg);
            std::shared_ptr<Ramulator::IMemorySystem> holder(probe_sys);
            live = Ramulator::pimid_probe::liveOrganization(holder.get());
        } catch (const std::exception& e) {
            std::cerr << "[mem] NOTE: organization shape check skipped -- could "
                         "not instantiate the preset to read its organization ("
                      << e.what() << ")." << std::endl;
            return;
        }
    }
    if (!live.valid) {
        std::cerr << "[mem] NOTE: organization shape check skipped -- no IDRAM "
                     "interface reachable from the memory system." << std::endl;
        return;
    }
    /* The transcription's banks_in_density counts every bank in the density
     * unit: per CHANNEL for HBM (per_channel_density), per DEVICE otherwise
     * -- and a GDDR6 device is two channels, so the device count multiplies
     * the channel level in. pseudochannels x bankgroups x banks per channel,
     * x channels when the unit is the device. */
    long long live_banks_total = live.pseudochannels * live.bankgroups * live.banks;
    if (!preset_org_.per_channel_density && live.channels > 1) live_banks_total *= live.channels;
    long long want_banks = preset_org_.banks_in_density;
    long long want_rows  = preset_org_.rows_per_bank;
    long long want_cols  = preset_org_.cols_per_row;
    if (getenv("PIMID_ORG_BREAK") != nullptr) { want_rows *= 2; want_banks /= 2; }
    /* 1.11.72: the GROUPING is checked too. live.bankgroups is per pseudo-
     * channel; the transcription folds pseudo-channels into its group count
     * (as the objects and main.cpp's table do), so the comparison is
     * pseudochannels x bankgroups against the transcribed groups. */
    const long long live_groups = static_cast<long long>(live.pseudochannels) * live.bankgroups;
    if (preset_org_.bank_groups > 0 &&
        (live_groups != preset_org_.bank_groups || live.banks != preset_org_.banks_per_group)) {
        std::cerr << "[mem] FATAL: the transcribed bank grouping for " << preset_org_.preset_name
                  << " (" << preset_org_.bank_groups << " groups x " << preset_org_.banks_per_group
                  << " banks) does not match the device Ramulator instantiated ("
                  << live_groups << " x " << live.banks << "). Fix the transcription."
                  << std::endl;
        std::exit(2);
    }
    /* 1.11.91: THE ACCESS PATH IS BOUND TO THE SIMULATED
     * CHANNEL. For the DDR classes pimid_energy::accessPathFor() states the
     * channel one 64 B access travels (DDR3/4 64 bits, DDR5 a 32-bit
     * sub-channel) and the IDD unit (the device width); both must be what
     * Ramulator instantiated, or the array energy prices a different
     * population from the one whose cycles are counted -- which is exactly
     * how DDR5 carried 8 devices per access against a 32-bit channel. The
     * other four technologies' Ramulator channel_width is an address-mapping
     * granularity, not the IDD basis, and is not compared (see
     * accessPathFor). PIMID_ACCESS_PATH_BREAK=1 forces the mismatch so a
     * gate can prove the check fires. */
    {
        std::string bt = Ramulator::pimid_energy::baseTech(energyKey());
        std::transform(bt.begin(), bt.end(), bt.begin(), ::toupper);
        if (bt == "DDR3" || bt == "DDR4" || bt == "DDR5") {
            const auto ap = Ramulator::pimid_energy::accessPathFor(bt, device_width_);
            long long want_path = ap.path_bits, want_unit = ap.unit_bits;
            if (getenv("PIMID_ACCESS_PATH_BREAK") != nullptr) want_path *= 2;
            if (live.channel_width > 0 && live.dq > 0 &&
                (live.channel_width != want_path || live.dq != want_unit)) {
                std::cerr << "[mem] FATAL: the access path the array energy prices for "
                          << bt << " (channel " << want_path << " bits, device "
                          << want_unit << " bits: " << ap.path_name << " of "
                          << ap.unit_name << "s) does not match the "
                             "device Ramulator instantiated from "
                          << preset_org_.preset_name << " (channel_width "
                          << live.channel_width << ", dq " << live.dq
                          << "). Fix pimid_energy::accessPathFor()." << std::endl;
                std::exit(2);
            }
        }
    }
    if (live_banks_total != want_banks || live.rows != want_rows || live.columns != want_cols) {
        std::cerr << "[mem] FATAL: the transcribed organization for "
                  << preset_org_.preset_name << " (" << preset_org_.preset_source
                  << ") does not match the device Ramulator instantiated from it: "
                     "transcription banks/rows/cols = "
                  << want_banks << "/" << want_rows << "/" << want_cols
                  << ", instantiated = " << live_banks_total << "/" << live.rows
                  << "/" << live.columns
                  << ". The density product may still agree -- that is exactly the "
                     "drift this check exists to catch. Fix the transcription in "
                     "ramulator_wrapper.cpp to mirror the preset row." << std::endl;
        std::exit(2);
    }
}

/* (1.14.21): see BusTimingCk. Reads the live table of the instantiated part (the run's own, or, for an oracle with no
 * instance, a throwaway one built from the same configuration and dropped at once, as the organisation check does). */
RamulatorWrapper::BusTimingCk RamulatorWrapper::getBusTiming(const std::string& level, const std::string& switch_level,
                                                             const std::string& lanes_level, const std::string& read_cmd,
                                                             const std::string& write_cmd, const std::string& burst_timing,
                                                             const std::string& turnaround_level) const {
    BusTimingCk b;
    std::shared_ptr<Ramulator::IMemorySystem> holder;
    Ramulator::IMemorySystem* sys = ramulator_memory_system_.get();
    if (!sys) {
        try {
            YAML::Node cfg = YAML::Load(config_yaml_);
            holder.reset(Ramulator::Factory::create_memory_system(cfg));
            sys = holder.get();
        } catch (const std::exception&) {
            return b;
        }
    }
    const char* cmd[2] = {read_cmd.c_str(), write_cmd.c_str()};
    bool any = false;
    for (int a = 0; a < 2; ++a)
        for (int c = 0; c < 2; ++c) {
            const int g = Ramulator::pimid_probe::columnGap(sys, level.c_str(), cmd[a], cmd[c], false);
            if (g < 0) return b;
            b.gap[a][c] = g;
            any = true;
            if (a != c && !turnaround_level.empty()) {   // the standard keeps this turnaround at another level (LPDDR5: the rank): the bus carries it too
                const int t = Ramulator::pimid_probe::columnGap(sys, turnaround_level.c_str(), cmd[a], cmd[c], false);
                if (t > b.gap[a][c]) b.gap[a][c] = t;
            }
            if (a == c && !switch_level.empty() && !timing_clocks_.empty()) {   // (1.14.27): two bursts of one rank also keep that rank's column spacing
                const int t = Ramulator::pimid_probe::columnGap(sys, switch_level.c_str(), cmd[a], cmd[c], false);
                if (t > b.gap[a][c]) b.gap[a][c] = t;
            }
            if (!switch_level.empty()) {
                const int s = Ramulator::pimid_probe::columnGap(sys, switch_level.c_str(), cmd[a], cmd[c], true);
                b.swgap[a][c] = (s > 0) ? s : 0;
            }
        }
    if (!any) return b;
    if (!lanes_level.empty()) b.lanes = Ramulator::pimid_probe::levelCount(sys, lanes_level.c_str());
    b.burst_ck = std::max(0, Ramulator::pimid_probe::liveTiming(sys, burst_timing.c_str()));   // network.burst_timing of the part record
    b.cl = std::max(0, Ramulator::pimid_probe::liveTiming(sys, "nCL"));
    b.cwl = std::max(0, Ramulator::pimid_probe::liveTiming(sys, "nCWL"));
    b.cs = std::max(0, Ramulator::pimid_probe::liveTiming(sys, "nCS"));
    b.tck_ps = std::max(0, Ramulator::pimid_probe::liveTiming(sys, "tCK_ps"));
    for (const char* k : {"nRFC", "nRFC1", "nRFCab"}) {   // (1.14.24): the all-bank refresh the replay issues
        const int v = Ramulator::pimid_probe::liveTiming(sys, k);
        if (v > 0) { b.rfc_ck = v; break; }
    }
    b.refi_ck = Ramulator::pimid_probe::liveTiming(sys, "nREFI");
    /* (1.14.21): the table's spacings are command to command; a bus grants DATA bursts. A read's data comes CL after its command,
     * a write's CWL after its: two bursts of different kinds are the table's spacing plus (the second's latency - the first's)
     * apart. Same-kind spacings are unchanged. Across ranks the data bus itself needs the burst and then tRTRS (nCS) before the
     * other rank's burst (the table's sibling rows give WR->RD in command time and RD->WR in data time, and no WR->WR). */
    for (int a = 0; a < 2; ++a)
        for (int c = 0; c < 2; ++c) { b.cmdgap[a][c] = b.gap[a][c]; b.cmdswgap[a][c] = b.swgap[a][c]; }
    if (b.cl > 0 && b.cwl > 0) {
        const int lat[2] = {b.cl, b.cwl};
        for (int a = 0; a < 2; ++a)
            for (int c = 0; c < 2; ++c)
                if (a != c) {
                    b.gap[a][c] = std::max(0, b.cmdgap[a][c] + lat[c] - lat[a]);
                    b.swgap[a][c] = std::max(0, b.cmdswgap[a][c] + lat[c] - lat[a]);
                }
    }
    if (!switch_level.empty() && b.burst_ck > 0) {
        const int sw = b.burst_ck + b.cs;
        const int fl[2][2] = {{sw, sw}, {sw, b.burst_ck}};
        for (int a = 0; a < 2; ++a)
            for (int c = 0; c < 2; ++c) b.swgap[a][c] = std::max(b.swgap[a][c], fl[a][c]);
    }
    const auto live = Ramulator::pimid_probe::liveOrganization(sys);
    b.width_bits = (live.channel_width > 0) ? (int)live.channel_width : 0;
    b.valid = true;
    return b;
}

void RamulatorWrapper::createRamulatorInstance() {
    try {
        // Parse YAML configuration for Ramulator
        YAML::Node config = YAML::Load(config_yaml_);

        // Create Ramulator memory system using factory
        auto memory_system_raw = Ramulator::Factory::create_memory_system(config);
        ramulator_memory_system_ = std::shared_ptr<Ramulator::IMemorySystem>(memory_system_raw);

        if (!ramulator_memory_system_) {
            return;
        }

    } catch (const std::exception& e) {
        // Ramulator2 instance creation failed -- timing/power queries
        // will use DRAMArchitectureV2 fallback values instead.
        ramulator_memory_system_.reset();
    }
}

bool RamulatorWrapper::send(Address addr, MemoryRequestType type,
                             std::function<void(Address)> callback) {
    // Track statistics
    if (type == MemoryRequestType::READ) {
        total_reads_++;
    } else if (type == MemoryRequestType::WRITE) {
        total_writes_++;
    }

    // If Ramulator is available, use it
    if (ramulator_memory_system_) {
        Ramulator::Request req = createRamulatorRequest(addr, type);

        // Set up callback to track completion
        req.callback = [this, addr, callback](Ramulator::Request& completed_req) {
            handleRequestCompletion(completed_req);
            if (callback) {
                callback(addr);
            }
        };

        bool accepted = ramulator_memory_system_->send(req);

        if (accepted && callback) {
            // Track pending request
            pending_requests_.push_back({addr, type, current_cycle_, callback});
        }

        return accepted;
    } else {
        // Fallback: accept all requests immediately
        if (callback) {
            callback(addr);
        }
        return true;
    }
}

bool RamulatorWrapper::canAccept() const {
    if (ramulator_memory_system_) {
        // Ramulator checks internally if it can accept more requests
        // We assume it can if queue is not full (checked in send())
        return true;
    }
    return true;
}

void RamulatorWrapper::tick() {
    current_cycle_++;

    if (ramulator_memory_system_) {
        ramulator_memory_system_->tick();
    }

    // Tick PIM components
    if (pim_enabled_ && pim_plugin_) {
        pim_plugin_->tick();
    }
}

Ramulator::Request RamulatorWrapper::createRamulatorRequest(
    Address addr, MemoryRequestType type) {

    int req_type = (type == MemoryRequestType::READ) ?
                   Ramulator::Request::Type::Read :
                   Ramulator::Request::Type::Write;

    return Ramulator::Request(static_cast<Ramulator::Addr_t>(addr), req_type);
}

void RamulatorWrapper::handleRequestCompletion(Ramulator::Request& req) {
    /* 1.11.57 (latent D009): this is where the row-buffer counters were meant
     * to be updated, and the "placeholder for now" that stood here was the
     * whole of their implementation -- so getRowHits()/getRowMisses()/
     * getRowConflicts() returned 0 for the lifetime of every wrapper while
     * four consumers treated them as measurements. The counters are gone
     * (see ramulator_wrapper.h); this hook stays because it is the callback
     * Ramulator2 invokes on completion and a real instance would need it.
     * There is nothing to read yet: no Ramulator2 instance is ever created in
     * this tree, because every construction site passes an empty config path.
     * Whoever gives this wrapper a live instance should populate the row
     * statistics from req/the controller HERE, and should add the counters
     * back at the same time rather than reviving the empty ones. */
    (void)req;
}

double RamulatorWrapper::getReadEnergy() const {
    updateEnergyMetrics();
    return cached_read_energy_;
}

double RamulatorWrapper::getWriteEnergy() const {
    updateEnergyMetrics();
    return cached_write_energy_;
}

double RamulatorWrapper::getActivationEnergy() const {
    // Energy for row activations (ACT command)
    // Based on DRAM power model from literature and DRAM architecture
    //
    // DDR4 typical values from NVIDIA-HPCA17, DAS-MICRO15:
    //   - Row activation: ~2-3 nJ per activation
    //   - Includes: wordline driver, bitline precharge, sense amp settling
    //
    // HBM2: Lower due to shorter bitlines and TSV architecture (~1-1.5 nJ)

    double activation_energy_per_op_nJ = 2.5;  // Default DDR4 value

    // Use actual energy from DRAM architecture if available
    if (dram_arch_) {
        // Bank energy includes activation + column access
        // Estimate activation is ~60% of total bank energy
        activation_energy_per_op_nJ = dram_arch_->energy.bank_energy_pJ * 0.6 / 1000.0;
    }

    /* 1.11.57 (latent D009): the activation count came from row_misses_ +
     * row_conflicts_, two counters that were never incremented, so the sum was
     * always 0 and the "if no statistics" branch was the ONLY branch: every
     * activation count this function ever returned was accesses/2, i.e. a
     * hardcoded 50% row-miss rate wearing the clothes of a measurement. The
     * run does measure the row-miss fraction, it just arrives by another road
     * (setRowMissFraction, from the PE memory interface); use it, and fall
     * back to the stated 0.5 only when the run carried no measurement -- the
     * same convention arrayReadNJ() uses for the same quantity. */
    const double miss_frac = (row_miss_frac_ >= 0.0 && row_miss_frac_ <= 1.0)
                             ? row_miss_frac_ : 0.5;
    double estimated_activations =
        static_cast<double>(total_reads_ + total_writes_) * miss_frac;

    return estimated_activations * activation_energy_per_op_nJ;
}

double RamulatorWrapper::getPrechargeEnergy() const {
    // Energy for row precharges (PRE command)
    // Based on DRAM power model from literature
    //
    // DDR4 typical values:
    //   - Precharge: ~1.5-2 nJ per precharge
    //   - Includes: bitline discharge, sense amp reset
    //
    // HBM2: Lower due to TSV architecture (~0.8-1 nJ)

    double precharge_energy_per_op_nJ = 1.8;  // Default DDR4 value

    // Use actual energy from DRAM architecture if available
    if (dram_arch_) {
        // Estimate precharge is ~40% of total bank energy
        precharge_energy_per_op_nJ = dram_arch_->energy.bank_energy_pJ * 0.4 / 1000.0;
    }

    // Estimate number of precharges (roughly equal to activations)
    // 1.11.57 (latent D009): same substitution as getActivationEnergy above --
    // the two counters this used to read were structurally 0.
    const double miss_frac = (row_miss_frac_ >= 0.0 && row_miss_frac_ <= 1.0)
                             ? row_miss_frac_ : 0.5;
    double estimated_precharges =
        static_cast<double>(total_reads_ + total_writes_) * miss_frac;

    return estimated_precharges * precharge_energy_per_op_nJ;
}

double RamulatorWrapper::getRefreshEnergy() const {
    // Energy for DRAM refresh operations
    // Based on JEDEC specs and literature
    //
    // DDR4 refresh parameters:
    //   - tREFI = 7.8us (average refresh interval)
    //   - Each refresh activates one row per bank
    //   - Energy per refresh ~= activation energy
    //
    // Refresh energy = (num_refreshes) x (energy_per_refresh) x (num_banks)

    double refresh_energy_per_row_nJ = 2.0;  // Default: similar to activation

    // Use DRAM architecture energy if available
    if (dram_arch_) {
        // Refresh energy is similar to activation (same operation, different trigger)
        refresh_energy_per_row_nJ = dram_arch_->energy.bank_energy_pJ * 0.6 / 1000.0;
    }

    /* 1.11.57 (latent D014): tREFI IS PER TECHNOLOGY, and this function used
     * DDR4's 7.8 us for all seven. pimid_energy.h's IDD table has carried a
     * trefi_ns column since 1.9.10 -- DDR5 and HBM refresh every 3.9 us, GDDR6
     * every 1.9 us -- so an HBM3 run counted half the refreshes it should and
     * a GDDR6 run counted a quarter. It was invisible because this function's
     * only caller is getTotalEnergy(), whose only caller is printStats() and
     * an unreachable PowerModelManager; no reported refresh number comes from
     * here (the reported one is getRefreshPowerMW(), which reads the same
     * per-tech column correctly). Read the column instead of restating one
     * technology's value as if it were all of them.
     *
     * RESIDUAL, stated: current_cycle_ is this wrapper's own tick count, and
     * nothing in this tree ticks it, so refresh_count is 0 in practice. The
     * clock domain is the DRAM clock from the architecture object, which is
     * the domain tREFI is specified in. */
    const double trefi_ns =
        Ramulator::pimid_energy::iddFor(energyKey(), temperature_k_).trefi_ns;   // 1.11.65 (temp), 1.11.66 (grade key)

    double clock_period_ns = 1.0;  // Default 1ns modeling cycle
    if (dram_arch_) {
        clock_period_ns = 1000.0 / dram_arch_->timing.clock_freq_mhz;
    }

    double tREFI_cycles = (trefi_ns > 0.0 && clock_period_ns > 0.0)
                          ? (trefi_ns / clock_period_ns) : 0.0;
    if (!(tREFI_cycles >= 1.0)) return 0.0;
    uint64_t refresh_count = current_cycle_ / static_cast<uint64_t>(tREFI_cycles);

    // Total refresh energy = refreshes x banks x energy_per_refresh
    uint32_t total_banks = banks_per_rank_ * ranks_per_channel_ * channels_;
    return refresh_count * total_banks * refresh_energy_per_row_nJ;
}

double RamulatorWrapper::getLeakagePower() const {
    updateEnergyMetrics();
    return cached_leakage_power_;
}

double RamulatorWrapper::getTotalEnergy() const {
    /* 1.11.57 (latent D015): ACTIVATE AND PRECHARGE ARE NOT ADDED HERE ANY
     * MORE, because they were already inside the read and write terms. All
     * three come from the same source: updateEnergyMetrics() sets the per
     * access read energy to bank_energy_pJ x 64 B, which is the FULL access --
     * activate, column access and precharge -- while getActivationEnergy() and
     * getPrechargeEnergy() return a further 0.6 and 0.4 of the same
     * bank_energy_pJ per row miss. Summing all four charged the array roughly
     * twice for every row miss. main.cpp's own intensive path states the rule
     * this now follows ("getArrayReadEnergyNJ folds activation and column
     * access, so act/pre are NOT added separately"); this function predates it
     * and contradicted it. It was invisible because getTotalEnergy() is
     * reached only from printStats() (no callers) and from
     * PowerModelManager::... (never instantiated, and which additionally reads
     * this nJ value into a variable named total_energy_j).
     *
     * The two accessors are kept -- DRAMModel::tick() reports them as their own
     * line items, which is legitimate -- they simply must not be summed with a
     * total that already contains them. */
    /* 1.11.57 (latent D015, second unit): the leakage term was
     * getLeakagePower() * current_cycle_ / 1e6, which is 1000x too small.
     * getLeakagePower() returns MILLIWATTS and this total is in NANOJOULES:
     * mW x ns = 1e-3 W x 1e-9 s = 1e-12 J = 1e-3 nJ, so the divisor is 1e3,
     * not 1e6. The cycle period is the DRAM clock the wrapper's other
     * cycle-domain arithmetic uses, rather than an unstated 1 ns. */
    double clock_period_ns = 1.0;
    if (dram_arch_ && dram_arch_->timing.clock_freq_mhz > 0.0)
        clock_period_ns = 1000.0 / dram_arch_->timing.clock_freq_mhz;
    const double leakage_nJ =
        getLeakagePower() * (static_cast<double>(current_cycle_) *
                             clock_period_ns) / 1000.0;
    return getReadEnergy() + getWriteEnergy() + getRefreshEnergy() + leakage_nJ;
}

Cycle RamulatorWrapper::getAverageLatency() const {
    if (total_reads_ + total_writes_ == 0) {
        return 0;
    }

    // Calculate average DRAM latency based on row buffer hit/miss behavior
    // This is a realistic calculation based on DRAM timing parameters
    //
    // Row Hit: tCAS (Column Access Strobe) - ~13-15ns for DDR4-2400
    // Row Miss (Conflict): tRP + tRCD + tCAS - ~40ns for DDR4-2400
    //
    // Formula: avg_latency = hit_rate * hit_latency + miss_rate * miss_latency

    // Get DRAM timing parameters from architecture if available
    // For DDR4-2400: tCAS=13.32ns, tRCD=13.32ns, tRP=13.32ns
    // For HBM2: tCAS=12.5ns, tRCD=12.5ns, tRP=12.5ns
    double tCAS_cycles = 16;   // ~13.32ns @ 1.2GHz for DDR4-2400
    double tRCD_cycles = 16;   // ~13.32ns @ 1.2GHz
    double tRP_cycles = 16;    // ~13.32ns @ 1.2GHz

    // If DRAM architecture is available, use actual timing
    if (dram_arch_) {
        double clock_period_ns = 1000.0 / dram_arch_->timing.clock_freq_mhz;
        tCAS_cycles = std::ceil(dram_arch_->timing.tCAS_ns / clock_period_ns);
        tRCD_cycles = std::ceil(dram_arch_->timing.tRCD_ns / clock_period_ns);
        tRP_cycles = std::ceil(dram_arch_->timing.tRP_ns / clock_period_ns);
    }

    /* 1.11.57 (latent D009): the hit rate came from row_hits_ against three
     * counters that were never incremented, so the "use actual statistics from
     * Ramulator" branch could never be taken and every average latency this
     * function returned used the 0.5 in the else. The measured quantity is
     * row_miss_frac_, set by the caller from the run's own PE-memory-interface
     * row statistics; use it, and keep 0.5 only as the stated fallback for a
     * run that carried no measurement. */
    double hit_rate = (row_miss_frac_ >= 0.0 && row_miss_frac_ <= 1.0)
                      ? (1.0 - row_miss_frac_) : 0.5;

    // Row hit latency (just column access)
    Cycle hit_latency = static_cast<Cycle>(tCAS_cycles);

    // Row miss/conflict latency (precharge + activate + column)
    Cycle miss_latency = static_cast<Cycle>(tRP_cycles + tRCD_cycles + tCAS_cycles);

    // Weighted average latency
    double avg_latency = hit_rate * hit_latency + (1.0 - hit_rate) * miss_latency;

    return static_cast<Cycle>(avg_latency);
}

// ---------------------------------------------------------------------------
// 1.9.10: JEDEC IDD/VDD table + intensive per-access / background accessors.
//
// Root cause of the historical "0.000 nJ/access" in the power report:
//   (1) getReadEnergy()/getWriteEnergy() return total_reads_ * per-access, and
//       runPowerAnalysis queried them on a FRESH standalone oracle that never
//       processes accesses (total_reads_ == 0) while treating the result as a
//       per-access value; and
//   (2) updateEnergyMetrics() early-returns when current_cycle_==last_energy_update_
//       which is 0==0 on that oracle, so nothing is ever computed.
// The DRAM-arch presets DO carry non-zero bank energy (DDR5 1.6, HBM3 0.8
// pJ/byte), so the array term always existed -- it was just never surfaced as an
// intensive quantity. The accessors below fix that and add IDD-based interface
// (off-chip I/O) and background+refresh power, so a run yields real numbers.
// 1.9.10: the intensive DRAM energy physics has been RELOCATED into Ramulator2
// (external/ramulator/src/dram/pimid_energy.h). These accessors are now thin
// readers -- they forward the wrapper's own timing getters + the user override
// knobs into the Ramulator2-resident model. main.cpp is untouched (same API).
double RamulatorWrapper::getArrayReadEnergyNJ() const {
    /* 1.11.91: the burst time charged is the time to move the
     * whole 64 B access on its data path (getAccessBurstNs), not one burst of
     * the preset -- on LPDDR5 one BL16 on an x16 channel is 32 B. */
    return Ramulator::pimid_energy::arrayReadNJ(
        energyKey(), getTRC(), getTRAS(), getAccessBurstNs(), energy_bank_override_pJ_per_byte_,
        device_width_,        // 1.11.46 (L181): whole-rank basis
        row_miss_frac_,       // 1.11.52 (D003): measured row-miss fraction
        /* 1.11.86: banks per DEVICE, so the activate term can subtract
         * the one-bank standby the IDD0 loop actually runs at rather than the
         * all-bank IDD3N the datasheet specifies. */
        static_cast<int>(getBanksPerBankGroup() * getBankGroupsPerChip()));
}
double RamulatorWrapper::getArrayWriteEnergyNJ() const {
    return Ramulator::pimid_energy::arrayWriteNJ(
        energyKey(), getTRC(), getTRAS(), getAccessBurstNs(), energy_bank_override_pJ_per_byte_,   // 1.11.91
        device_width_,        // 1.11.46 (L181)
        row_miss_frac_,       // 1.11.52 (D003)
        /* 1.11.86: banks per DEVICE, so the activate term can subtract
         * the one-bank standby the IDD0 loop actually runs at rather than the
         * all-bank IDD3N the datasheet specifies. */
        static_cast<int>(getBanksPerBankGroup() * getBankGroupsPerChip()));
}
double RamulatorWrapper::getActivatePrechargeEnergyNJ() const {   // 1.12.18
    return Ramulator::pimid_energy::activatePrechargeNJ(
        energyKey(), getTRC(), getTRAS(), energy_bank_override_pJ_per_byte_, device_width_,
        static_cast<int>(getBanksPerBankGroup() * getBankGroupsPerChip()))
        / static_cast<double>(pe_chip_split_);   // 1.12.18: one chip's ACT when the chips are split
}
void RamulatorWrapper::setTopology(const std::string& requested) {
    PIMID::CactiIOWrapper::DramTopology t; std::string err;
    if (!PIMID::CactiIOWrapper::resolveDramTopology(dram_type_, requested, t, err)) {
        std::cerr << "[config] FATAL: memory.topology: " << err << std::endl;
        std::exit(1);
    }
    topology_req_ = requested;
}

/* RDIMM register clock driver (RCD). No DDR4 or DDR5 RCD
 * power figure is published (vendor datasheets and the JEDEC IDD tables are not
 * public); both terms are derived and labelled so.
 *   Static (PLL and output clocks, every powered cycle): the one published
 *   register split, David, Fallin, Gorbatov, Hanebutte, Mutlu, "Memory Power
 *   Management via Dynamic Voltage/Frequency Scaling", ICAC 2011, Table 3 (a 4GB
 *   DDR3 DRx4 RDIMM): "SelfRefresh" 0.92 / 0.77 W against "SelfRefresh -
 *   Register Off" 0.56 / 0.56 W at DDR3-1333 / 800 -- the register PLL and
 *   output clocks, 0.36 / 0.21 W. Linear in the data rate through the two points
 *   and scaled by (VDD_RCD / 1.5 V)^2: DDR4 RCD 1.2 V (Renesas 4RCD0124KC0
 *   short-form datasheet R10DO0025EU0100 p.1), DDR5 RCD 1.1 V (Montage
 *   M88DR5RCD01/03 product briefs PB0013/PB0015). Derived and EXTRAPOLATED
 *   (extrapolate with the data rate): the measured
 *   points are DDR3-800 and DDR3-1333; DDR4-2400 is 1.8x and DDR5-4800 3.6x the
 *   highest measured rate.
 *   Output drive into the DRAMs, per access: DDR4 -- the RCD drives the DIMM's
 *   command/address network to VTT, the parameter set's CA network (the
 *   network CACTI-IO prices for an unbuffered DIMM, now behind the register);
 *   DDR5 -- US 10,401,899 B2 (IDT), Table 1 text: an RCD output LOW draws
 *   16.4 mA at 1.1 V (Ron 27 + Rterm 40 ohm), 15 command/address outputs per
 *   channel; LOW half the time over the sub-channel burst of the access
 *   (64 B on 32 DQ). Derived. */
double RamulatorWrapper::getRcdStaticMW(std::string* src) const {
    if (topology().name != "rdimm" || !(dram_type_ == "DDR4" || dram_type_ == "DDR5")) return 0.0;
    const double rate = modelledRateMTs();
    if (!(rate > 0.0)) return 0.0;
    const double w15 = 0.21 + (0.36 - 0.21) * (rate - 800.0) / (1333.0 - 800.0);   // W at DDR3 1.5 V
    const double v = (dram_type_ == "DDR5") ? 1.1 : 1.2;
    const double mw = 1000.0 * w15 * (v / 1.5) * (v / 1.5);
    if (src) {
        std::ostringstream o;
        o << pimid::provLabel("DERIVED: ") << "register PLL + output clocks, David et al. ICAC 2011 Table 3 (DDR3 RDIMM: 0.36 / 0.21 W at 1333 / 800), "
             "EXTRAPOLATED linearly in rate from the measured 800-1333 MT/s to " << rate << " MT/s (" << rate / 1333.0
          << "x the highest measured rate) = " << w15 << " W at 1.5 V, x (" << v << " V / 1.5 V)^2";
        *src = o.str();
    }
    return mw;
}

double RamulatorWrapper::getRcdDriveEnergyNJ(std::string* src) const {
    if (topology().name != "rdimm" || !(dram_type_ == "DDR4" || dram_type_ == "DDR5")) return 0.0;
    const double rate = modelledRateMTs();
    const int ndq = PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (!(rate > 0.0 && ndq > 0)) return 0.0;
    if (dram_type_ == "DDR5") {
        const double p_low_mw = 1.1 * 16.4;                    // US 10,401,899 B2: 16.4 mA at 1.1 V per LOW output
        const double t_burst_ns = 512.0 / (32.0 * rate) * 1000.0;   // 64 B on a 32-bit sub-channel
        const double nj = 15.0 * 0.5 * p_low_mw * t_burst_ns / 1000.0;
        if (src) {
            std::ostringstream o;
            o << pimid::provLabel("DERIVED: ") << "15 RCD outputs x " << p_low_mw << " mW while LOW (US 10,401,899 B2, Ron 27 + Rterm 40 ohm, 1.1 V) x 0.5 x "
              << t_burst_ns << " ns (64 B on a 32-bit sub-channel)";
            *src = o.str();
        }
        return nj;
    }
    PIMID::LinkIOResult io = PIMID::CactiIOWrapper::computeDramIO(dram_type_, ndq, rate, 1.0, topology().stub_ohm);
    if (!(io.valid && io.exact_map)) return 0.0;
    if (src) {
        std::ostringstream o;
        o << pimid::provLabel("DERIVED: ") << "the DIMM's command/address network to VTT (the parameter set's CA network, " << io.energy_pj_per_bit_term_ca_rd
          << " pJ/bit), driven by the RCD";
        *src = o.str();
    }
    return io.energy_pj_per_bit_term_ca_rd * 512.0 / 1000.0;
}

std::string RamulatorWrapper::rdimmCaNote() const {
    if (topology().name != "rdimm") return "";
    const double rate = modelledRateMTs();
    const int ndq = PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (!(rate > 0.0 && ndq > 0)) return "";
    PIMID::LinkIOResult io = PIMID::CactiIOWrapper::computeDramIO(dram_type_, ndq, rate, 1.0, topology().stub_ohm);
    if (!(io.valid && io.exact_map) || io.energy_pj_per_bit_term_ca_rdimm < 0.0) return "";
    std::ostringstream o;
    o << "RDIMM command/address into the RCD: " << io.energy_pj_per_bit_term_ca_rdimm << " pJ/bit per access ("
      << io.ca_rdimm_source << ") in place of the DIMM-side CA network " << io.energy_pj_per_bit_term_ca_rd << " pJ/bit";
    return o.str();
}

PIMID::CactiIOWrapper::DramTopology RamulatorWrapper::topology() const {
    PIMID::CactiIOWrapper::DramTopology t; std::string err;
    if (!PIMID::CactiIOWrapper::resolveDramTopology(dram_type_, topology_req_, t, err)) {
        t = PIMID::CactiIOWrapper::DramTopology(); t.stub_ohm = -1.0; t.name = "invalid"; t.source = err;
    }
    return t;
}

double RamulatorWrapper::getTerminationEnergyNJ(bool is_write) const {
    return getTerminationEnergyNJ(is_write, -1.0);
}

/* measured termination duty. DBI per standard:
 *   DDR4 x8/x16: read and write DBI; a byte with more than four 0 bits is
 *     inverted and DBI_n driven LOW. Micron MT40A 8Gb DDR4 data sheet,
 *     "Data Bus Inversion" PDF p.179 (x8/x16 only, READ and WRITE, MR5
 *     A11/A12) and "DBI During a READ Operation" p.180. x4 has none.
 *   DDR5: NO data bus inversion in either direction. JESD79-5D (v1.41,
 *     Nov 2025) defines none: the x8/x16 byte pin is DM_n/TDQS_t, "Input
 *     Data Mask" (pin table, PDF p.41; 4.8.1 Write Data Mask, p.181); the
 *     only inversion in the standard is the static CA strap (CAI) and the
 *     read-training pattern invert (MR28/MR29).
 *   LPDDR5: read and write DBI-DC (MR3 OP[6] read, OP[7] write; JESD209-5C
 *     Table MR3, PDF p.177, both "Disabled (default)"); a byte with more
 *     than four 1 bits is inverted and DMI driven HIGH (7.4.10, PDF
 *     pp.311-314).
 *   GDDR6: read and write DBIdc (JESD250D MR1 OP8 RDBI / OP9 WDBI, PDF
 *     p.60; READ p.111, WRITE p.95); a byte with more than four 0 bits is
 *     inverted and DBI_n driven LOW ("Data Bus Inversion (DBIdc)", PDF
 *     pp.120-121) -- the POD rule, as DDR4.
 * Everything else: raw data. */
bool RamulatorWrapper::dbiApplies(bool is_write, bool dbi_switch, std::string* why) const {
    auto say = [&](const char* s) { if (why) *why = s; };
    if (!dbi_switch) { say("DBI switched off by the user (power.models.dram_dbi: false)"); return false; }
    if (dram_type_ == "DDR4") {
        const int w = presetWidthBits(device_width_, preset_org_.dq_bits);
        if (w == 8 || w == 16) {
            say(is_write ? "DDR4 x8/x16 write DBI (Micron MT40A p.179: DBI_n LOW on an inverted byte)"
                         : "DDR4 x8/x16 read DBI (Micron MT40A p.180: more than four 0 bits -> invert, DBI_n LOW)");
            return true;
        }
        say("DDR4 x4 has no DBI (Micron MT40A p.179)"); return false;
    }
    if (dram_type_ == "DDR5") { say("DDR5 has no data bus inversion in either direction (JESD79-5D: the byte pin is DM_n/TDQS_t, PDF p.41; 4.8.1 p.181)"); return false; }
    if (dram_type_ == "LPDDR5") {
        say(is_write ? "LPDDR5 write DBI-DC (JESD209-5C MR3 OP[7], 7.4.10 p.313)"
                     : "LPDDR5 read DBI-DC (JESD209-5C MR3 OP[6], 7.4.10 p.314: more than four 1 bits -> invert, DMI HIGH)");
        return true;
    }
    if (dram_type_ == "GDDR6") {
        say(is_write ? "GDDR6 write DBIdc (JESD250D MR1 OP9 WDBI, p.95: DBI_n LOW on an inverted byte)"
                     : "GDDR6 read DBIdc (JESD250D MR1 OP8 RDBI, pp.111/120-121: more than four 0 bits -> invert, DBI_n LOW)");
        return true;
    }
    say("no data bus inversion modelled for this technology"); return false;
}

double RamulatorWrapper::dataPatternFactor(bool is_write, double f_ones, double f_dq_toggle, std::string* how) const {
    /* (1.12.61) */
    std::string dt = dram_type_;
    std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
    const auto& p = pimid::params::dramPartRecord(dt).data_pattern;
    std::ostringstream o;
    double f = 1.0;
    if (!p.valid) {
        o << (pimid::debugChecks() ? "NO PUBLISHED SOURCE FOUND for a data-dependent burst energy of this part"
                                  : "no data-dependent burst energy for this part") << " (its record carries no data_pattern block)";
    } else if (p.form == "ONES_LINEAR") {
        const double k = is_write ? p.write_ones : p.read_ones;
        if (f_ones < 0.0) o << "the 1s fraction was not measured";
        else { f = 1.0 + k * (f_ones - 0.5); o << "1 + " << k << " x (1s " << f_ones << " - 0.5)" << ((pimid::debugChecks() && !p.provenance.empty()) ? ", " + p.provenance : std::string()); }
    } else {   // DQ_TOGGLE_RELATIVE
        if (is_write && !p.apply_to_writes) o << "the record applies the form to reads only";
        else if (f_dq_toggle < 0.0) o << "the DQ transition rate was not measured";
        else {
            const double num = p.floor_pj_bit + p.c_dq * f_dq_toggle + p.c_tsv * p.tsv_rate + p.c_bg * p.bg_rate;
            const double den = p.floor_pj_bit + p.c_dq * p.ref_dq_rate + p.c_tsv * p.ref_tsv_rate + p.c_bg * p.ref_bg_rate;
            f = num / den;
            o << "pJ(dq " << f_dq_toggle << ", tsv " << p.tsv_rate << ", bg " << p.bg_rate << ") " << num << " / pJ(reference) " << den
              << " pJ/b" << ((pimid::debugChecks() && !p.provenance.empty()) ? ", " + p.provenance : std::string());
        }
    }
    if (how) *how = o.str();
    return f;
}

double RamulatorWrapper::measuredDataDuty(const DqDataCounts& c, bool is_write, bool dbi_switch,
                                          int line_bytes, std::string* how) const {
    const Ramulator::pimid_energy::TermElectricals te =
        Ramulator::pimid_energy::terminationElectricalsFor(dram_type_);
    using TS = Ramulator::pimid_energy::TermScheme;
    if (!te.known || te.scheme == TS::SSTL || te.scheme == TS::NONE) {
        if (how) *how = (te.known && te.scheme == TS::SSTL)
            ? "SSTL draws termination current in both states: the data do not change it"
            : "no data-dependent termination for this technology";
        return -1.0;
    }
    if (c.lines == 0) {
        if (how) *how = "no line data measured (" + std::to_string(c.unread) + " line(s) unreadable); the formula's 0.5 stays";
        return -1.0;
    }
    const double bits = 8.0 * line_bytes * static_cast<double>(c.lines);
    std::string dbi_why;
    const bool dbi = dbiApplies(is_write, dbi_switch, &dbi_why);
    double pins;
    std::string what;
    if (te.scheme == TS::POD) {
        pins = dbi ? static_cast<double>(c.low_pod_dbi) : bits - static_cast<double>(c.ones);
        what = "POD: data pins driven LOW";
    } else {
        pins = dbi ? static_cast<double>(c.high_lvstl_dbi) : static_cast<double>(c.ones);
        what = "LVSTL: data pins driven HIGH";
    }
    if (how) {
        std::ostringstream o;
        o << what << (dbi ? " with DBI (DBI pins included)" : " (raw data)") << " over "
          << c.lines << " line(s)";
        if (c.unread) o << ", " << c.unread << " unreadable line(s) not in it";
        o << "; DBI: " << dbi_why;
        *how = o.str();
    }
    return pins / bits;
}

std::string RamulatorWrapper::getTerminationPartsNJ(bool is_write, double data_duty, double& dq, double& dqs, double& ca, double& rest) const {
    const double total = getTerminationEnergyNJ(is_write, data_duty);
    dq = dqs = ca = 0.0; rest = total;
    if (energy_term_override_pJ_per_bit_ >= 0.0) return "user override (power.termination_pj_per_bit), not split";
    const double rate = modelledRateMTs();
    const int ndq = PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (rate > 0.0 && ndq > 0) {
        PIMID::LinkIOResult io = PIMID::CactiIOWrapper::computeDramIO(dram_type_, ndq, rate, 1.0, topology().stub_ohm);
        const double term_pj = is_write ? io.energy_pj_per_bit_term : io.energy_pj_per_bit_term_rd;
        if (io.valid && io.exact_map && term_pj > 0.0) {
            const double k = 512.0 / 1000.0;
            const double dq05 = is_write ? io.energy_pj_per_bit_term_dq : io.energy_pj_per_bit_term_dq_rd;
            dq  = dq05 * (data_duty >= 0.0 ? data_duty / 0.5 : 1.0) * k;
            dqs = (is_write ? io.energy_pj_per_bit_term_dqs : io.energy_pj_per_bit_term_dqs_rd) * k;
            ca  = (is_write ? io.energy_pj_per_bit_term_ca : io.energy_pj_per_bit_term_ca_rd) * k;
            if (topology().name == "rdimm" && io.energy_pj_per_bit_term_ca_rdimm >= 0.0)
                ca = io.energy_pj_per_bit_term_ca_rdimm * k;
            rest = total - dq - dqs - ca;
            return "CACTI-IO parameter set";
        }
    }
    dq = total; rest = 0.0;
    return "scheme table (data pins only)";
}

bool RamulatorWrapper::getTerminationLoop(double& vddq, double& ron, double& rtt_rd, double& rtt_wr, double& stub) const {
    vddq = ron = rtt_rd = rtt_wr = 0.0; stub = -1.0;
    if (energy_term_override_pJ_per_bit_ >= 0.0) return false;
    const double rate = modelledRateMTs();
    const int ndq = PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (!(rate > 0.0 && ndq > 0)) return false;
    PIMID::LinkIOResult io = PIMID::CactiIOWrapper::computeDramIO(dram_type_, ndq, rate, 1.0, topology().stub_ohm);
    if (!(io.valid && io.exact_map)) return false;
    vddq = io.loop_vddq; ron = io.loop_ron; rtt_rd = io.loop_rtt_rd; rtt_wr = io.loop_rtt_wr; stub = io.loop_stub;
    return true;
}

double RamulatorWrapper::getTerminationEnergyNJ(bool is_write, double data_duty) const {
    /* 1.11.40 (harness the model, do not table the
     * answer). The DQ termination energy now comes from CACTI-IO -- a real
     * off-chip IO model built from extracted parameters -- instead of the
     * hand-written SSTL/POD/LVSTL scheme table in pimid_energy.h.
     *
     * WHY THE SWITCH MATTERS, measured at gate 1155b (pJ/bit, this term only):
     *     tech     hand table   CACTI-IO   ratio
     *     DDR3       4.7508      (model)    ~2.6x on the FULL interface
     *     DDR4       2.5568                 ~2.1x
     *     DDR5       1.4323                 ~3.3x
     *     LPDDR5     0.0349      4.9547     142x on the full interface
     *
     * 1.11.57 (latent D010): NOT ONE OF THOSE FOUR ROWS REPRODUCES ANY MORE.
     * They are kept above as the historical measurement they are -- gate 1155b
     * ran against the 1.11.40 scheme table -- and must not be read as a
     * current property of the code. Recomputed from today's terminationNJ()
     * and today's rate table:
     *     DDR3   (1.35/2)^2 / 74 / 1.6e9   = 3.848  pJ/bit, not 4.7508
     *            (4.7508 was the pre-1.11.46 SSTL-15 1.5 V part; 1.11.46 moved
     *             DDR3 to the 1.35 V DDR3L the IDD row already described)
     *     DDR4   0.5*1.2^2 / 88 / 2.4e9    = 3.409  pJ/bit, not 2.5568
     *            (2.5568 is the 3200 MT/s figure; 1.11.52 moved DDR4 to the
     *             DDR4-2400 part this tree simulates)
     *     DDR5   0.5*1.1^2 / 88 / 3.2e9    = 2.148  pJ/bit, not 1.4323
     *            (1.4323 is the 4800 MT/s figure; 1.11.57 C001/D017 moved DDR5
     *             to the simulated DDR5_3200AN preset)
     *     LPDDR5 0.5*0.5^2 / 280 / 6.4e9   = 0.0698 pJ/bit, not 0.0349
     *            (exactly 2x: the 1.11.26 LVSTL rework introduced the 0.5 HIGH
     *             duty this row lacked)
     * Three of the four moved because the SPEED BIN was corrected, which is
     * the point: a measured comparison table is only valid against the inputs
     * it was measured with, and this one outlived three of them.
     *
     * The 142x that the paragraph below builds on therefore rests on a
     * superseded LPDDR5 row. The ARGUMENT survives -- 0.0698 pJ/bit against
     * CACTI-IO's 4.9547 is still 71x, and still a number with no physical
     * meaning for a mobile DQ interface -- but the factor is 71, not 142.
     * All of this was invisible because it is a source comment: nothing prints
     * it and no emitted value is derived from it.
     * The DDR gaps are the hand table modelling ONLY termination while the
     * interface also burns driver-switching and PHY energy. LPDDR5's gap (71x
     * on today's numbers, 142x as originally measured) is a different failure:
     * LVSTL exists precisely to eliminate static termination current, so the
     * one term the table modelled is the one term LVSTL makes negligible, and
     * a per-bit termination energy of 0.07 pJ is a number with no physical
     * meaning for a DQ interface. Real mobile DRAM interfaces sit near
     * 3-6 pJ/bit.
     *
     * TERM-BY-TERM, not aggregate: this call is the TERMINATION line, so it
     * takes CACTI-IO's termination component alone. Substituting the model's
     * full interface total here would silently fold driver and PHY energy into
     * a quantity named "termination" and make the swap uncheckable.
     *
     * The explicit override still wins, and CACTI-IO refusing (GDDR6 has no
     * parameter set) falls back to the scheme table with that stated -- a
     * refusal must not silently become zero. */
    /* 1.11.57 (latent D017): the transfer rate is handed to the scheme table
     * instead of the scheme table keeping its own copy. dramRateMTs() is the
     * one place in the tree that answers "what rate is this part", and it is
     * already what the bandwidth, the burst time and the CACTI-IO termination
     * figure come from -- the duplicate column inside pimid_energy.h had
     * already drifted to DDR5-4800 after C001 moved this table to the
     * simulated DDR5_3200AN preset. */
    const double rate = modelledRateMTs();
    if (energy_term_override_pJ_per_bit_ >= 0.0)
        return Ramulator::pimid_energy::terminationNJ(
            dram_type_, energy_term_override_pJ_per_bit_, rate, is_write);

    const int    ndq  = PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (rate > 0.0 && ndq > 0) {
        /* activity = 1.0: this is an energy PER ACCESS, so the interface is
         * active for the whole of it. Averaging by a duty cycle here would
         * charge the access for the idle time around it. */
        PIMID::LinkIOResult io =
            PIMID::CactiIOWrapper::computeDramIO(dram_type_, ndq, rate, 1.0, topology().stub_ohm);
        /* ONLY AN EXACT MAP MAY REPLACE A RESULT. DDR3/DDR4/DDR5 map exactly
         * onto CACTI-IO parameter sets. LPDDR5 and HBM do not -- they borrow
         * LPDDR2 and WideIO, whose parameters were fitted for different
         * interfaces, and the borrowed numbers do not survive a sanity check
         * (LPDDR5 comes out near 34 pJ/bit against a published 3-6). Letting an
         * approximate map rewrite a result would replace one unsourced number
         * with another and call it a model. Those technologies keep the
         * existing path; the model's figure is reported as a cross-check
         * elsewhere, not substituted here. */
        /* 1.11.63: the WRITE figure is the wrapper's long-standing
         * iostate=WRITE computation; the READ figure is the second
         * extio_power_term() pass. Direction-selected here. */
        const double term_pj = is_write ? io.energy_pj_per_bit_term
                                        : io.energy_pj_per_bit_term_rd;
        if (io.valid && io.exact_map && term_pj > 0.0) {
            double t = term_pj;
            if (data_duty >= 0.0) {   // the data pins at the measured duty
                const double dq = is_write ? io.energy_pj_per_bit_term_dq : io.energy_pj_per_bit_term_dq_rd;
                t = term_pj + (data_duty / 0.5 - 1.0) * dq;
            }
            if (topology().name == "rdimm" && io.energy_pj_per_bit_term_ca_rdimm >= 0.0)   // the CA path ends at the RCD
                t += io.energy_pj_per_bit_term_ca_rdimm - (is_write ? io.energy_pj_per_bit_term_ca : io.energy_pj_per_bit_term_ca_rd);
            return t * 512.0 / 1000.0;   // per 64 B
        }
    }
    /* Fall back, and say so rather than reporting zero. */
    static bool warned = false;
    if (!warned) {
        warned = true;
        std::cerr << "[power] NOTE: CACTI-IO has no parameter set for '"
                  << dram_type_ << "'; DQ termination falls back to the "
                     "pimid_energy scheme table (termination term only)."
                  << std::endl;
        /* 1.11.52 asked that the unsourced input be named where
         * it is used; 1.11.63 retires the disclosure because the input is no
         * longer unsourced. JESD209-5C (held since 2026-08-24), Table 84
         * p.144: DQ ODT OP[2:0] "000B: Disable (Default)". The JEDEC default
         * operating point is UNTERMINATED, so the model's default termination
         * term is zero BY CITATION, and the old "which end of the 30-240 ohm
         * host range" question dissolves -- the ladder RZQ/1..RZQ/6
         * (240/120/80/60/48/40 ohm) is a controller option with no default
         * rung. Users modelling an ODT-on system state their operating point
         * via power.termination_pj_per_bit. */
        if (dram_type_ == "LPDDR5") {
            std::cerr << "[power] NOTE: LPDDR5 DQ ODT is DISABLED by JEDEC "
                         "default (JESD209-5C Tbl 84 p.144: 000B Disable "
                         "(Default)); termination DC energy = 0. The RZQ/1..6 "
                         "ladder (240..40 ohm, RZQ=240) is a controller option "
                         "-- set power.termination_pj_per_bit to model an "
                         "ODT-on operating point. Micron IDD conditions are "
                         "ODT-off, so array energy describes this same "
                         "default configuration." << std::endl;
        }
    }
    return Ramulator::pimid_energy::terminationNJ(
        dram_type_, energy_term_override_pJ_per_bit_, rate, is_write,
        data_duty >= 0.0 ? data_duty : 0.5);   // 1.11.57, 1.11.63: measured duty
}

bool RamulatorWrapper::getTerminationEnergyBandNJ(double& lo_nj, double& hi_nj,
                                                  std::string& provenance) const {
    /* 1.11.59 introduced this accessor to report LPDDR5 termination as a BAND
     * (0.036..0.143 nJ per 64 B), because the tree could not source Rtt: the
     * only citable range was host-side RODT(DQ) 30..240 ohm (Intel 743844-015
     * Tbl 89, typical column empty), a 4.0x spread in loop resistance.
     *
     * 1.11.63 RETIRES the band, because the question is now answered by the
     * standard itself. JESD209-5C (acquired 2026-08-24), Table 84
     * p.144: DQ ODT OP[2:0] "000B: Disable (Default)"; the ladder is RZQ/1..
     * RZQ/6 with RZQ = 240 ohm and 111B RFU, and NT-ODT likewise defaults
     * off. The JEDEC default operating point is UNTERMINATED -- below the old
     * band's floor, not inside it. The default termination term is therefore
     * ZERO with a citation, not a range with a caveat; the scheme table
     * (pimid_energy.h) encodes it as rtt = 0 and the LVSTL branch prices no
     * DC loop. A user modelling an ODT-on system states the operating point
     * via power.termination_pj_per_bit -- a stated configuration, and a band
     * wrapped around a user-stated point would be noise, not provenance.
     *
     * Returns false always: no technology reports a termination band any
     * more. Kept (rather than deleted) so the consumer sites in main.cpp
     * document why no band line is printed. */
    lo_nj = hi_nj = 0.0;
    provenance.clear();
    return false;
}

/* 1.11.57 (latent D011), SUPERSEDED BY 1.11.58: both are wired in now.
 *
 * The block below described a real defect -- these two had no caller, so the
 * 1.11.40 interface correction reached no reported number and the DQ
 * interface was termination-only in every result. 1.11.58 consumed both at
 * device and system scope, so that is no longer true: driver+PHY and the IO
 * area now enter the reported energy and the reported area, and the split is
 * printed. The one thing the original note said that STILL holds is the
 * reach: these return zero unless CACTI-IO has an exact parameter map, which
 * exists for DDR3, DDR4, DDR5 and GDDR6 -- and not for LPDDR5 (Rtt
 * unsourced; see the band accessor above) or HBM2/HBM3 (no electrical row at
 * all; HBM specifies driver strength in mA, not ohms, and its interface is
 * unterminated by design). The historical note is kept below for the record.
 *
 * ---- as written at 1.11.57 ----
 * THESE TWO ARE COMPUTED AND NOBODY READS THEM.
 *
 * getInterfaceDynamicEnergyNJ() and getInterfaceAreaMM2() have no caller
 * anywhere in src/ or include/ -- grep finds only these definitions and their
 * declarations in ramulator_wrapper.h. The two reported DQ-interface numbers,
 * main.cpp's device-scope and system-scope interface lines, both consume
 * getTerminationEnergyNJ() alone. So the DQ interface in every PIMID result is
 * still TERMINATION ONLY, and the 1.11.40 correction these functions carry --
 * that driver switching and PHY are the terms that matter, and that leaving
 * them out understates LPDDR5's interface by roughly two orders of magnitude
 * (see the measured table above) -- is present in the code and absent from
 * every number the simulator prints.
 *
 * They are kept, not deleted: they are a correct model of a term PIMID does
 * not yet charge, and deleting them would delete the correction rather than
 * land it. What is fixed here is the silence -- an interface-energy header
 * that advertises a fix no reported number receives is worse than no header.
 * Wiring them in belongs in main.cpp (an owner of that file must add them to
 * the interface line and re-derive, because it MOVES every DRAM interface
 * energy the corpus reports), which is why it is not done here. */
double RamulatorWrapper::getInterfaceDynamicEnergyNJ() const {
    /* 1.11.40: driver switching + PHY, per 64 B. PIMID has never modelled
     * these -- the interface was termination-only -- so this is new accounting
     * rather than a re-attribution. Zero when CACTI-IO has no parameter set,
     * which is honest: we do not know it, rather than it being absent.
     * UNUSED AND UNVALIDATED as of 1.11.57 -- see the note above. */
    const double rate = modelledRateMTs();
    const int    ndq  = PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (rate <= 0.0 || ndq <= 0) return 0.0;
    PIMID::LinkIOResult io =
        PIMID::CactiIOWrapper::computeDramIO(dram_type_, ndq, rate, 1.0, topology().stub_ohm);
    if (!io.valid || !io.exact_map) return 0.0;   // exact maps only, as above
    const double non_term = io.energy_pj_per_bit - io.energy_pj_per_bit_term;
    return (non_term > 0.0) ? non_term * 512.0 / 1000.0 : 0.0;
}

/* 1.11.98: the PHY's STATIC power from
 * the same CACTI-IO evaluation the interface energy comes from -- the
 * controller-side background that McPAT's 10%-of-peak convention stood in
 * for. Exact maps only, as the energy accessor. */
double RamulatorWrapper::getInterfacePhyStaticMW(int channels) const {
    const double rate = modelledRateMTs();
    const int    ndq  = PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (rate <= 0.0 || ndq <= 0) return 0.0;
    PIMID::LinkIOResult io = PIMID::CactiIOWrapper::computeDramIO(dram_type_, ndq, rate, 1.0, topology().stub_ohm);
    if (!io.valid || !(io.exact_map || io.phy_static_sourced)) return 0.0;
    if (io.phy_static_sourced && io.phy_static_power_mw > 0.0)
        /* (1.12.131) HBM3: the PHY spans every channel of the memory it drives -- the
         * population the array's background is charged over (getBackgroundUnits:
         * 16 channels per stack x stacks). */
        return io.phy_static_power_mw * getBackgroundUnits(device_width_, 1, channels > 0 ? channels : 1);
    return (io.phy_static_power_mw > 0.0) ? io.phy_static_power_mw : 0.0;
}

std::string RamulatorWrapper::getInterfacePhyStaticSource() const {
    const double rate = modelledRateMTs();
    const int    ndq  = PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (rate <= 0.0 || ndq <= 0) return "no rate / width";
    PIMID::LinkIOResult io = PIMID::CactiIOWrapper::computeDramIO(dram_type_, ndq, rate, 1.0, topology().stub_ohm);
    if (!io.valid || !(io.exact_map || io.phy_static_sourced)) return "no exact CACTI-IO map";
    return io.phy_static_source;
}

bool RamulatorWrapper::getInterfacePhyStaticMeasured() const {   // (1.12.209)
    const double rate = modelledRateMTs();
    const int    ndq  = PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (rate <= 0.0 || ndq <= 0) return false;
    PIMID::LinkIOResult io = PIMID::CactiIOWrapper::computeDramIO(dram_type_, ndq, rate, 1.0, topology().stub_ohm);
    return io.valid && io.phy_static_measured && io.phy_static_power_mw > 0.0;
}

double RamulatorWrapper::getInterfaceAreaMM2() const {
    /* 1.11.40: IO area, wired in at 1.11.58 (see the D011 note above).
     *
     * 1.11.60: TWO ZEROS, ONE RETURN VALUE, AND ONE OF
     * THEM HAD TO BE SAID OUT LOUD.
     *
     * This returned 0.0 for "CACTI-IO has no exact parameter map for this
     * technology" and 0.0 for "CACTI-IO computed the area and then WITHHELD
     * it because the run is above the polynomial's validity crossover". They
     * are not the same fact. The second is GDDR6's case and only GDDR6's:
     * its bus_freq is rate/2 = 7000 MHz against the 3162 MHz crossover, while
     * its exact_map IS true (POD135 electricals, sourced), so it receives the
     * driver+PHY ENERGY term from this very call and loses the AREA from it.
     * The consumer's gate is `if (io_area > 0.0)`, so it printed nothing at
     * all -- and a GDDR6 RANK or HOST_MC cell's system-comparable area total
     * omitted the DQ interface silicon with no line saying so, beside a DDR4
     * cell that adds 2.444 mm^2/die and prints one. The correction 1.11.58
     * landed to stop the interface being invisible was invisible again for
     * one technology.
     *
     * It cannot be repaired by returning a number: the polynomial genuinely
     * has nothing credible to say at 7000 MHz, and substituting the
     * extrapolation is what the withholding exists to prevent. So the zero
     * stands and the run STATES which zero it is, once per wrapper, from
     * here -- the consumer's gate cannot say it, because the consumer never
     * enters the branch. interfaceAreaWithheld() exposes the same distinction
     * to a caller that wants to test rather than read. */
    const double rate = modelledRateMTs();
    const int    ndq  = PIMID::CactiIOWrapper::dramChannelWidthBits(dram_type_);
    if (rate <= 0.0 || ndq <= 0) return 0.0;
    PIMID::LinkIOResult io =
        PIMID::CactiIOWrapper::computeDramIO(dram_type_, ndq, rate, 1.0, topology().stub_ohm);
    if (!io.valid || !io.exact_map) return 0.0;
    if (io.io_area_withheld) {
        io_area_withheld_ = true;
        if (!warned_io_area_withheld_) {
            warned_io_area_withheld_ = true;
            std::cerr << "[power] WARNING: " << dram_type_
                      << " DQ-interface AREA is WITHHELD, not zero. CACTI-IO's "
                         "area polynomial is valid to 3162 MHz and this "
                         "interface runs at " << (rate / 2.0)
                      << " MHz, where the cubic term dominates and the value "
                         "is an extrapolation. The interface ENERGY from the "
                         "same evaluation is reported normally (the power path "
                         "does not use that polynomial); only the "
                         "informational CACTI-IO area figure is missing. No "
                         "area total is affected: as for every technology, "
                         "the full-die memory area contains the die's IO and "
                         "McPAT prices the controller PHY (1.11.60). "
                      << io.not_modelled << std::endl;
        }
        return 0.0;
    }
    io_area_withheld_ = false;
    return io.io_area_mm2;
}
double RamulatorWrapper::getRefreshTempFactor() const {
    return Ramulator::pimid_energy::refreshTempFactor(dram_type_, temperature_k_);
}

double RamulatorWrapper::getRefreshPowerMW() const {
    return Ramulator::pimid_energy::refreshMW(energyKey(), temperature_k_);   // 1.11.65 (temp), 1.11.66 (grade key)
}
/* 1.11.98: the energy of ONE
 * refresh command on one IDD-bearing unit, from the same datasheet row the
 * refresh duty uses: vdd x (IDD5 - IDD2N) x tRFC (1.12.18, baseline, the
 * refresh interrupts the state; was IDD3N) + the VPP (IPP5B - IPP2N) term. mW x ns = pJ -> nJ. With the
 * controller replayed per epoch the refresh commands are
 * COUNTED, and the refresh energy is count x this, instead of the duty
 * tRFC/tREFI assumed always on. */
double RamulatorWrapper::getRefreshEnergyPerCommandNJ() const {
    /* 1.12.18: the energy model's own figure (it now carries the VPP refresh,
     * bug 3b); this restated the VDD formula. */
    return Ramulator::pimid_energy::refreshEnergyPerCommandNJ(energyKey(), temperature_k_);
}
void RamulatorWrapper::setEnergyModelSwitches(bool io_share_split, bool vpp_dynamic) {   // 1.12.18
    Ramulator::pimid_energy::ioShareSplitEnabled() = io_share_split;
    Ramulator::pimid_energy::vppDynamicEnabled() = vpp_dynamic;
}
void RamulatorWrapper::setIddqWriteTerminationOnce(bool on) {   // 1.12.18
    Ramulator::pimid_energy::iddqWriteTerminationOnceEnabled() = on;
}
void RamulatorWrapper::setVppStandbyRatio(bool on) {   // (1.12.142)
    Ramulator::pimid_energy::vppStandbyRatioEnabled() = on;
}
bool RamulatorWrapper::getIddqWriteIncludesTermination() const {   // 1.12.18
    return Ramulator::pimid_energy::iddqWriteIncludesTermination(energyKey());
}
/* 1.12.18: thin calls into the energy model. */
double RamulatorWrapper::getActivateEnergyNJ() const {
    return Ramulator::pimid_energy::activateEnergyNJ(
        energyKey(), getTRC(), getTRAS(), getAccessBurstNs(), energy_bank_override_pJ_per_byte_,
        device_width_, static_cast<int>(getBanksPerBankGroup() * getBankGroupsPerChip()));
}
double RamulatorWrapper::getCountedActivatesNJ(uint64_t activates) const {
    return static_cast<double>(activates) * getActivateEnergyNJ() / static_cast<double>(pe_chip_split_);   // 1.12.18: per-chip ACTs
}
double RamulatorWrapper::getCountedRefreshSystemMW(uint64_t refreshes, uint64_t dram_ticks,
                                                   const std::string& device_width,
                                                   int ranks_per_channel, int channels) const {
    return Ramulator::pimid_energy::countedRefreshSystemMW(energyKey(), temperature_k_, refreshes,
        static_cast<double>(dram_ticks) * getTckNs(), device_width, ranks_per_channel, channels)
        / static_cast<double>(pe_chip_split_);   // 1.12.18: a REF command per chip
}
double RamulatorWrapper::getCountedRefreshSystemMWOverNs(uint64_t refreshes, double span_ns,
                                                         const std::string& device_width,
                                                         int ranks_per_channel, int channels) const {
    return Ramulator::pimid_energy::countedRefreshSystemMW(energyKey(), temperature_k_, refreshes,
        span_ns, device_width, ranks_per_channel, channels)
        / static_cast<double>(pe_chip_split_);   // 1.12.18: a REF command per chip
}
double RamulatorWrapper::getRefreshDutySystemMW(const std::string& device_width,
                                                int ranks_per_channel, int channels) const {
    return Ramulator::pimid_energy::refreshDutySystemMW(energyKey(), temperature_k_, device_width,
                                                        ranks_per_channel, channels);
}
double RamulatorWrapper::getTckNs() const {
    return (dram_arch_ && dram_arch_->timing.clock_freq_mhz > 0.0) ? 1000.0 / dram_arch_->timing.clock_freq_mhz : 0.0;
}
int RamulatorWrapper::getTimingCycles(const std::string& name) const {
    /* A wrapper built as a parameter oracle has no live instance; its
     * transcribed preset is the same part's row and answers the values the
     * PuM scheduler needs. The live instance wins when it exists. */
    if (ramulator_memory_system_) {
        const int v = Ramulator::pimid_probe::liveTiming(ramulator_memory_system_.get(), name.c_str());
        if (v >= 0) return v;
    }
    if (name == "nRAS") return preset_timing_.nRAS;
    if (name == "nRP")  return preset_timing_.nRP;
    if (name == "nRCD") return preset_timing_.nRCD;
    const std::string& p = preset_timing_.preset_name;
    const bool hbm3 = p.find("HBM3") == 0, hbm2 = p.find("HBM2") == 0;
    const bool ddr5 = p.find("DDR5") == 0, ddr4 = p.find("DDR4") == 0;
    const bool lp5 = p.find("LPDDR5") == 0, gddr6 = p.find("GDDR6") == 0;
    for (const auto& kv : timingClocksOf(timing_clocks_)) if (kv.first == name) return kv.second;   // (1.14.27)
    if (name == "nRRDS" || name == "nRRD") {
        if (hbm3) return 5;
        if (hbm2) return 4;
        if (ddr5) return 8;
        if (ddr4) return 4;
        if (lp5) return 4;
        if (gddr6) return 7;
        return 6;
    }
    if (name == "nFAW") {
        if (hbm3) return 26;
        if (hbm2) return 20;
        if (ddr5) return 32;
        if (ddr4) return 26;
        if (lp5) return 16;
        if (gddr6) return 28;
        return 20;
    }
    return -1;
}
double RamulatorWrapper::getBackgroundPowerMW() const {
    return Ramulator::pimid_energy::backgroundMW(energyKey(), temperature_k_);   // 1.11.65 (temp), 1.11.66 (grade key)
}
int RamulatorWrapper::getBackgroundUnits(const std::string& device_width,
                                         int ranks_per_channel,
                                         int channels) const {
    return Ramulator::pimid_energy::backgroundUnits(dram_type_, device_width,
                                                    ranks_per_channel, channels);  // 1.11.20 D13 / 1.11.52 A015
}
double RamulatorWrapper::getBackgroundSystemMW(double r_idle, bool pg_enabled,
                                               const std::string& device_width,
                                               int ranks_per_channel,
                                               int channels) const {
    /* 1.11.56: NAME THE UNSOURCED COLUMN WHERE IT GOVERNS A
     * PRINTED NUMBER. pimid_energy.h's header calls the whole IDD table
     * part-number-sourced, but idd2p is not one of the sourced columns: the
     * HBM rows were entered as a "30-40% of IDD2N" rule of thumb (and HBM2's
     * own entry is 41.2%, outside that band), and the rest are rounded
     * figures, not datasheet reads. idd2p is only reachable through the
     * power-down state, so it changes nothing unless power gating is on AND
     * the run measured some idle residency -- which is exactly when the
     * Background line stops being a pure IDD2N/IDD3N number. Say so once,
     * there, instead of leaving the disclosure in a comment in another repo. */
    if (pg_enabled && r_idle > 0.0) {
        static bool warned_idd2p = false;
        if (!warned_idd2p) {
            warned_idd2p = true;
            std::cerr << "[power] NOTE: memory.power_down is on and the run "
                         "measured idle residency, so the Background line for '"
                      << dram_type_ << "' rests on the APPROXIMATE IDD2P "
                         "(precharge power-down) column of pimid_energy.h. That "
                         "column is not part-number-sourced -- the HBM entries "
                         "are a 30-40%-of-IDD2N rule of thumb -- so treat the "
                         "idle share of Background as an assumption, not a "
                         "datasheet value." << std::endl;
        }
    }
    return Ramulator::pimid_energy::backgroundSystemMW(energyKey(), r_idle,
                                                       pg_enabled, device_width,
                                                       ranks_per_channel, channels,
                                                       temperature_k_);   // 1.11.66
}

double RamulatorWrapper::getBackgroundSystemStatesMW(double active_frac, double r_pd,
                                                     bool pg_enabled,
                                                     const std::string& device_width,
                                                     int ranks_per_channel,
                                                     int channels,
                                                     double* r_pd_used) const {
    /* 1.11.91: same disclosure as getBackgroundSystemMW when the
     * power-down descent reads the approximate IDD2P column. */
    if (pg_enabled && r_pd > 0.0) {
        static bool warned_idd2p_states = false;
        if (!warned_idd2p_states) {
            warned_idd2p_states = true;
            std::cerr << "[power] NOTE: memory.power_down is on and the run "
                         "measured power-down residency, so the Background line for '"
                      << dram_type_ << "' rests on the IDD2P column of "
                         "pimid_energy.h, which is a datasheet read only for "
                         "DDR3/DDR4/DDR5-4800/5600 (DDR5-3200: the 4800 column's" << pimid::provLabel(", DERIVED")
                      << "; see its comment)." << std::endl;
        }
    }
    return Ramulator::pimid_energy::backgroundSystemStatesMW(
        energyKey(), active_frac, r_pd, pg_enabled, device_width,
        ranks_per_channel, channels, temperature_k_, r_pd_used);
}
double RamulatorWrapper::getIppSystemMW(double active_frac,
                                        const std::string& device_width,
                                        int ranks_per_channel,
                                        int channels) const {
    const double unit = Ramulator::pimid_energy::ippUnitMW(energyKey(), active_frac);
    if (unit < 0.0) return -1.0;
    return unit * static_cast<double>(getBackgroundUnits(device_width,
                                                         ranks_per_channel, channels));
}
double RamulatorWrapper::getIddqEnergyNJ(bool is_write, bool* is_band,
                                         double* band_lo_nj,
                                         double* band_hi_nj) const {
    const auto b = Ramulator::pimid_energy::iddqBandFor(
        Ramulator::pimid_energy::baseTech(energyKey()));
    if (is_band) *is_band = b.valid && !Ramulator::pimid_energy::dqIoFromAnchoredShare(energyKey());   // 1.12.18: an anchored share is a value, the band its guard
    return Ramulator::pimid_energy::iddqNJ(energyKey(), device_width_,
                                           getAccessBurstNs(), is_write,
                                           band_lo_nj, band_hi_nj);
}
double RamulatorWrapper::getStackFloorSystemMW(int channels) const {
    return Ramulator::pimid_energy::stackFloorSystemMW(energyKey(), channels);   // 1.11.91
}
const char* RamulatorWrapper::getIddRowProvenance() const {
    return Ramulator::pimid_energy::iddRowProvenance(energyKey());   // 1.11.91
}
const char* RamulatorWrapper::getIdd3nBasisName() const {
    return Ramulator::pimid_energy::idd3nBasisName(
        Ramulator::pimid_energy::idd3nBasisFor(
            Ramulator::pimid_energy::baseTech(energyKey())));
}

void RamulatorWrapper::updateEnergyMetrics() const {
    if (current_cycle_ == last_energy_update_ && last_energy_update_ != 0) {
        return;  // Already updated this cycle (do NOT skip the initial cycle-0 pass)
    }

    // Energy per memory access, from the intensive IDD path in
    // external/ramulator/src/dram/pimid_energy.h (see below).

    /* 1.11.57 (latent D012 + D013): THE TOOL ANSWERS BOTH OF THESE.
     *
     * D013: write energy was read x 1.2 under a comment reading "writes are
     * typically 15-20% higher than read" -- the same unsourced ratio 1.11.5
     * removed from the intensive path when it wired writes to IDD4W. The
     * wrapper already exposes the IDD-derived pair, so the ratio does not have
     * to be asserted: getArrayWriteEnergyNJ()/getArrayReadEnergyNJ() is the
     * ratio JEDEC's own IDD4W/IDD4R implies for this technology (about 1.07 on
     * DDR4's row, not 1.20). Take the pair directly.
     *
     * D012: the leakage literals contradicted the comment above them by 100x.
     * The comment states "DDR4: ~80-100 mW/GB, HBM2: ~50-60 mW/GB" and the
     * code assigned 0.85 and 0.55 mW/GB -- two orders of magnitude apart, with
     * no way to tell which was meant. Neither is measured, and the tool has a
     * real answer: standby power for the whole memory system is exactly what
     * pimid_energy's IDD path computes (backgroundSystemMW), and it is per
     * device, not per gigabyte. Derive the per-GB figure from the sourced
     * IDD2N/IDD3N background instead of choosing between two literals that
     * disagree with each other.
     *
     * Both were invisible because cached_write_energy_ and
     * cached_leakage_power_ leave this class only through getWriteEnergy() and
     * getLeakagePower(), whose callers are DRAMModel::tick() -- never called --
     * and printStats(), which has no callers. */
    const double BYTES_PER_ACCESS = 64.0;
    double read_energy_per_access  = getArrayReadEnergyNJ();
    double write_energy_per_access = getArrayWriteEnergyNJ();
    double capacity_gb = capacity_ / (1024.0 * 1024.0 * 1024.0);

    if (dram_arch_ && read_energy_per_access <= 0.0) {
        /* The IDD path refused (no row for this technology); the architecture
         * object's bank energy is the remaining tool-sourced figure. */
        read_energy_per_access =
            dram_arch_->energy.bank_energy_pJ * BYTES_PER_ACCESS / 1000.0;
        write_energy_per_access = read_energy_per_access;
    }

    /* Background power for the memory system this wrapper describes, divided
     * by its capacity -- a derived mW/GB, with the derivation visible. r_idle
     * = 0 and power gating off: this is the standby floor, not a residency
     * weighted figure, which is what a leakage line means. */
    double leakage_power_mw = getBackgroundSystemMW(0.0, false, device_width_,
                                                    ranks_per_channel_,
                                                    channels_);

    // Calculate total energy
    cached_read_energy_ = total_reads_ * read_energy_per_access;
    cached_write_energy_ = total_writes_ * write_energy_per_access;

    /* 1.11.57 (D012): mW for the memory system as configured. The old form
     * was capacity_gb x a literal mW/GB whose two candidate values differed
     * by 100x; capacity_gb is kept only to report the implied per-GB figure
     * to anyone who wants it. */
    (void)capacity_gb;
    cached_leakage_power_ = leakage_power_mw;

    last_energy_update_ = current_cycle_;
}

void RamulatorWrapper::printStats() const {
    std::cout << "\n=== Ramulator DRAM Statistics ===" << std::endl;
    std::cout << "Total Reads:     " << total_reads_ << std::endl;
    std::cout << "Total Writes:    " << total_writes_ << std::endl;
    /* 1.11.57 (latent D009): the Row Hits / Row Misses / Row Conflicts lines
     * and the hit rate derived from them are gone. They printed three counters
     * that were never incremented, so this block reported "Row Hit Rate: 0%"
     * for every run that had any traffic at all -- a fabricated statistic in a
     * block headed "Statistics". What the wrapper actually knows about row
     * behaviour is the miss fraction the caller measured and handed in, and
     * whether it was measured at all. */
    if (row_miss_frac_ >= 0.0 && row_miss_frac_ <= 1.0) {
        std::cout << "Row Miss Frac:   " << row_miss_frac_
                  << " (measured by the caller)" << std::endl;
    } else {
        std::cout << "Row Miss Frac:   not measured in this run" << std::endl;
    }

    std::cout << "\n=== Energy Metrics ===" << std::endl;
    std::cout << "Read Energy:     " << getReadEnergy() << " nJ" << std::endl;
    std::cout << "Write Energy:    " << getWriteEnergy() << " nJ" << std::endl;
    std::cout << "Activation:      " << getActivationEnergy() << " nJ" << std::endl;
    std::cout << "Precharge:       " << getPrechargeEnergy() << " nJ" << std::endl;
    std::cout << "Refresh:         " << getRefreshEnergy() << " nJ" << std::endl;
    std::cout << "Leakage Power:   " << getLeakagePower() << " mW" << std::endl;
    std::cout << "Total Energy:    " << getTotalEnergy() << " nJ" << std::endl;

    // If Ramulator is active, print its statistics
    if (ramulator_memory_system_) {
        std::cout << "\n=== Ramulator Detailed Statistics ===" << std::endl;
        // Ramulator's finalize() prints statistics
        // We don't call it here to avoid ending simulation
    }
}

void RamulatorWrapper::resetStats() {
    total_reads_ = 0;
    total_writes_ = 0;
    cached_read_energy_ = 0.0;
    cached_write_energy_ = 0.0;
    cached_leakage_power_ = 0.0;
    last_energy_update_ = 0;
    pending_requests_.clear();

    // Reset PIM stats
    if (pim_enabled_ && pim_plugin_) {
        pim_plugin_->resetStats();
    }
}

// ============================================================================
// PIM-Specific Methods
// ============================================================================

void RamulatorWrapper::enablePIMSupport(const std::string& dram_type) {
    if (pim_enabled_) {
        std::cout << "PIM support already enabled!\n";
        return;
    }

    dram_type_ = dram_type;
    pim_enabled_ = true;

    std::cout << "Enabling PIM support for " << dram_type_ << "...\n";

    // Create DRAM architecture based on type
    // 1.11.59: a fresh object carries its factory organization,
    // so nothing is stamped on it yet; the width is re-applied below.
    arch_device_width_bits_ = 0;
    if (dram_type_ == "DDR3") {
        dram_arch_ = pimid::memory::createDDR3_1600_Verified();   // 1.11.68
        std::cout << "Using DDR3-1600 architecture specs (bin stamped from the record's preset; default DDR3_1600K)\n";   // 1.12.38
    } else if (dram_type_ == "LPDDR5") {
        dram_arch_ = pimid::memory::createLPDDR5_6400_Verified(); // 1.11.69
        std::cout << "Using LPDDR5-6400 architecture specs\n";
    } else if (dram_type_ == "GDDR6") {
        dram_arch_ = pimid::memory::createGDDR6_14000_Verified(); // 1.11.70
        std::cout << "Using GDDR6-14000 architecture specs\n";
    } else if (dram_type_ == "DDR4") {
        dram_arch_ = pimid::memory::createDDR4_2400_Verified();
        std::cout << "Using DDR4-2400 architecture specs\n";
    } else if (dram_type_ == "DDR5") {
        dram_arch_ = pimid::memory::createDDR5_4800_Verified();
        // 1.12.18: the object's rate and timings are stamped from the preset the record/knob selects; no grade is named here
        std::cout << "Using DDR5 architecture specs (rate/timings stamped from the selected preset)\n";
        std::cout << "  Key DDR5 features: 16n prefetch, 8 bank groups, dual subchannels\n";
    } else if (dram_type_ == "HBM2") {
        dram_arch_ = pimid::memory::createHBM2_Verified();
        std::cout << "Using HBM2 architecture specs\n";
    } else if (dram_type_ == "HBM3") {
        dram_arch_ = pimid::memory::createHBM3_Verified();
        std::cout << "Using HBM3 architecture specs\n";
        std::cout << "  Key HBM3 features: 6.4 Gb/s/pin, 16 x 64-bit channels (32 pseudo-channels), 819.2 GB/s peak\n";   // 1.12.42: was "4.0 GT/s, 16 pseudo-channels, 512 GB/s"
    } else {
        std::cerr << "Unknown DRAM type: " << dram_type_ << ", using DDR4\n";
        dram_arch_ = pimid::memory::createDDR4_2400_Verified();
    }

    // 1.11.59: this path builds a NEW architecture object, so the
    // configured device width has to be stamped onto it again.
    applyDeviceWidthToArchitecture();
    /* 1.11.61: and so does the preset density -- a fresh factory
     * object carries the factory literals, which are DDR4's for the three
     * technologies with no object of their own. */
    resolvePresetOrganization();
    applyPresetDensityToArchitecture();
    applyPresetBankGroupingToArchitecture();   // 1.11.72
    /* 1.11.63: same for the ns bin -- a fresh factory object carries the
     * factory literals here too. */
    resolvePresetTiming();
    applyPresetTimingsToArchitecture();

    // Initialize PIM components
    initializePIMComponents();

    std::cout << "PIM support enabled!\n";
}

void RamulatorWrapper::initializePIMComponents() {
    if (!dram_arch_) {
        std::cerr << "ERROR: DRAM architecture not initialized!\n";
        return;
    }

    // Create bandwidth tracker
    bandwidth_tracker_ = std::make_shared<PIMBandwidthTracker>(dram_arch_);

    // Create PIM controller plugin
    pim_plugin_ = std::make_shared<PIMControllerPlugin>(dram_arch_, dram_type_);

    /* 1.11.57 (latent D019): ASK THE ACCESSORS THAT ARE RIGHT HERE.
     *
     * This block hardcoded "int num_subarrays = 16;  // Typical" and, below,
     * "8  // chips per rank (typical)" -- two organization facts stated as
     * literals a few hundred lines above getSubarraysPerBank() and
     * getChipsPerRank(), which resolve exactly those quantities from the
     * architecture object this function has already dereferenced. The literals
     * are wrong for most of the technologies this wrapper serves: HBM2/HBM3
     * are single-die-per-channel parts, and the subarray count is per
     * technology in the architecture object. It was invisible because
     * initializePIMComponents() runs only from enablePIMSupport(), which has
     * no callers anywhere in the tree -- the PIM plugin, the bandwidth tracker
     * and the internal network are never constructed in a PIMID run. */
    int num_subarrays = static_cast<int>(getSubarraysPerBank());
    int num_bank_groups = dram_arch_->organization.bank_groups_per_chip;
    int num_banks = dram_arch_->organization.banks_per_bank_group * num_bank_groups;
    int chips_per_rank = static_cast<int>(getChipsPerRank());

    bandwidth_tracker_->initialize(
        channels_,
        ranks_per_channel_,
        num_bank_groups,
        num_banks,
        num_subarrays
    );

    pim_plugin_->initialize(
        channels_,
        ranks_per_channel_,
        num_bank_groups,
        num_banks,
        num_subarrays
    );

    // Create internal network
    internal_network_ = createInternalDRAMNetwork(
        dram_type_,
        num_subarrays,
        dram_arch_->organization.banks_per_bank_group,
        num_bank_groups,
        chips_per_rank   // 1.11.57 (latent D019): was the literal 8
    );

    std::cout << "PIM components initialized:\n";
    std::cout << "  Channels: " << channels_ << "\n";
    std::cout << "  Ranks: " << ranks_per_channel_ << "\n";
    std::cout << "  Bank Groups: " << num_bank_groups << "\n";
    std::cout << "  Banks: " << num_banks << "\n";
    std::cout << "  Subarrays: " << num_subarrays << "\n";
    std::cout << "  Chips per rank: " << chips_per_rank << "\n";
}

bool RamulatorWrapper::sendPIM(Address addr, MemoryRequestType type,
                              PIMRequestPayload* pim_payload,
                              std::function<void(Address)> callback) {
    if (!pim_enabled_) {
        std::cerr << "ERROR: PIM support not enabled! Call enablePIMSupport() first.\n";
        return false;
    }

    if (!pim_payload) {
        std::cerr << "ERROR: PIM payload is null!\n";
        return false;
    }

    // Create Ramulator request with PIM payload
    Ramulator::Request req = createPIMRequest(addr, type, pim_payload);

    // Set up callback
    req.callback = [this, addr, callback, pim_payload](Ramulator::Request& completed_req) {
        handleRequestCompletion(completed_req);

        // Calculate total latency including PIM-specific components
        uint64_t total_latency = completed_req.depart - completed_req.arrive;
        total_latency += pim_payload->data_movement_cycles;
        total_latency += pim_payload->network_cycles;

        // Call user callback
        if (callback) {
            callback(addr);
        }

        // Call PIM completion callback
        if (pim_payload->pim_completion_callback) {
            pim_payload->pim_completion_callback();
        }
    };

    // Send to Ramulator
    if (ramulator_memory_system_) {
        bool accepted = ramulator_memory_system_->send(req);
        if (accepted && callback) {
            pending_requests_.push_back({addr, type, current_cycle_, callback});
        }
        return accepted;
    }

    // Fallback
    if (callback) {
        callback(addr);
    }
    return true;
}

Ramulator::Request RamulatorWrapper::createPIMRequest(
    Address addr, MemoryRequestType type, PIMRequestPayload* pim_payload) {

    int req_type = (type == MemoryRequestType::READ) ?
                   Ramulator::Request::Type::Read :
                   Ramulator::Request::Type::Write;

    Ramulator::Request req(static_cast<Ramulator::Addr_t>(addr), req_type);

    // Attach PIM payload
    req.m_payload = static_cast<void*>(pim_payload);

    return req;
}

void RamulatorWrapper::registerPE(PIMGranularity granularity, int pe_id, int target_bank) {
    if (!pim_enabled_) {
        std::cerr << "WARNING: PIM support not enabled!\n";
        return;
    }

    if (pim_plugin_) {
        pim_plugin_->registerPE(granularity, pe_id, target_bank);
    }
}

double RamulatorWrapper::getBandwidthLimit(PIMGranularity granularity) const {
    if (pim_enabled_ && pim_plugin_) {
        return pim_plugin_->getBandwidthLimit(granularity);
    }
    return 0.0;
}

int RamulatorWrapper::getPortBitwidth(PIMGranularity granularity) const {
    if (pim_enabled_ && pim_plugin_) {
        return pim_plugin_->getPortBitwidth(granularity);
    }
    return 0;
}

double RamulatorWrapper::getEffectiveBandwidthPerPE(PIMGranularity granularity,
                                                   int target_id) const {
    if (pim_enabled_ && pim_plugin_) {
        return pim_plugin_->getEffectiveBandwidthPerPE(granularity, target_id);
    }
    return 0.0;
}

// ============================================================================
// Subarray-Level Characteristics
// ============================================================================

/* 1.11.63: THE DDR3 LINE IS GONE FROM ALL FOUR OF THESE.
 *
 * DDR3 borrowed the DDR4 architecture object as an organization proxy when
 * this note was written (it has owned its own since 1.11.68), so its
 * TIMINGS used to be intercepted here -- and the values intercepted with were
 * DDR3-1600K's (nCL 11 -> 13.75 ns), while the preset this tree simulates is
 * DDR3_1600H (nCL 9 at tCK 1250 ps -> 11.25 ns). One part, two bins, 22%
 * apart, and the wrong one was the one that reached getTRC() and the array
 * activate energy.
 *
 * applyPresetTimingsToArchitecture() now stamps the DDR3_1600H bin onto the
 * borrowed object itself, so DDR3 reads its own preset's timings through the
 * ordinary dram_arch_ path and there is no second table to drift. The
 * interception had to go with it: an early return here would have made the
 * stamp inert.
 *
 * GDDR6 and LPDDR5 KEEP theirs, and the reason is in
 * applyPresetTimingsToArchitecture(): their Ramulator timing rows carry two
 * different clocks, so their cycle counts cannot be read as ns at all. These
 * values are cited to JEDEC/vendor sources instead, which is the honest
 * substitute for a preset that cannot answer.
 *
 * The trailing DDR4-2400 fallbacks (reached only with no architecture object,
 * which no path in this tree produces) now carry the derived bin figures --
 * 16 x 833 ps and 39 x 833 ps -- so no literal in this file states a bin the
 * preset already fixes. */
double RamulatorWrapper::getTRCD() const {
    /* The two short-circuits below predate 1.11.69/70. They were written when
     * GDDR6 and LPDDR5 had no object of their own and borrowed DDR4's as an
     * organization proxy, so reading dram_arch_ would have returned DDR4's
     * timing; taking preset_timing_ directly was the fix. Both now own an
     * object, and since 1.11.77 that object is stamped from the same
     * preset, so the two paths return the same number. The short-circuits are
     * kept because they are the more direct route to the same value and
     * because they still hold if an object is ever missing; they are no
     * longer the only thing standing between these technologies and DDR4's
     * timing. */
    /* 1.11.66: derived from the preset now that the preset
     * is on the right clock. The 14.8 literal this replaces WAS the vendor
     * value (Samsung K4Z Table 91 tRCDRD 15 ns at 14 Gbps) -- and the
     * derivation reproduces it: nRCDRD 26 x 0.571 = 14.85 ns. Until this
     * release the derivation could not be used because the preset sat at a
     * wrong 1000 ps clock (it would have given 26.0); with the 1.11.66 clock
     * correction the literal and the derivation agree, so the preset-authority rule applies. */
    if (dram_type_ == "GDDR6")
        return preset_timing_.derivable() ? preset_timing_.nRCD * preset_timing_.tCK_ns() : 14.8;
    /* 1.11.63: the literal 18.0 froze this quantity against
     * the preset -- the JESD209-5C corrections landed in the preset row and
     * MOVED NOTHING because this hardcode, not the row, feeds every LPDDR5
     * cycle and array-energy consumer (the arch object is a DDR4 stand-in
     * for this technology). Derived now: nRCD x tCK from the transcribed,
     * self-checked preset row (15 x 1.25 = 18.75 ns; JEDEC min 18 ns plus
     * JEDEC rounding). Fallback keeps the old literal only if the
     * transcription is somehow absent, and says nothing new then. */
    if (dram_type_ == "LPDDR5")
        return preset_timing_.valid ? preset_timing_.nRCD * preset_timing_.tCK_ns()
                                    : 18.0;
    if (dram_arch_) {
        return dram_arch_->timing.tRCD_ns;
    }
    return 16 * 0.833;  // DDR4_2400R nRCD 16 x tCK 833 ps
}

double RamulatorWrapper::getTCAS() const {
    /* 1.11.66: derived -- RL 24 x 0.571 = 13.7 ns (Samsung Table 91: RL 24
     * tCK). The old 14.8 literal was tRCDRD's value reused for CAS. */
    if (dram_type_ == "GDDR6")
        return preset_timing_.derivable() ? preset_timing_.nCL * preset_timing_.tCK_ns() : 14.8;
    /* 1.11.63: same cure as getTRCD. nCL 17 x 1.25 =
     * 21.25 ns (JESD209-5C Tbl 225 row 1011B RL Set 0) -- the old literal
     * 18.0 predates the sourced RL and matched nothing. */
    if (dram_type_ == "LPDDR5")
        return preset_timing_.valid ? preset_timing_.nCL * preset_timing_.tCK_ns()
                                    : 18.0;
    if (dram_arch_) {
        return dram_arch_->timing.tCAS_ns;
    }
    return 16 * 0.833;  // DDR4_2400R nCL 16 x tCK 833 ps
}

double RamulatorWrapper::getTRP() const {
    /* 1.11.46 (L170): per-tech, same precedence as getTRCD/getTRAS -- tRC
     * (= tRAS + tRP) feeds the array-energy activate term. Same sources as
     * getTRAS above. */
    if (dram_type_ == "GDDR6")   // 1.11.66: derived -- nRP 26 x 0.571 = 14.85 (Samsung tRP 15 ns)
        return preset_timing_.derivable() ? preset_timing_.nRP * preset_timing_.tCK_ns() : 14.8;
    /* 1.11.63: derived -- nRPpb x tCK (15 x 1.25 = 18.75). */
    if (dram_type_ == "LPDDR5")
        return preset_timing_.valid ? preset_timing_.nRP * preset_timing_.tCK_ns()
                                    : 18.0;
    if (dram_arch_) {
        return dram_arch_->timing.tRP_ns;
    }
    return 16 * 0.833;  // DDR4_2400R nRP 16 x tCK 833 ps
}

double RamulatorWrapper::getTRAS() const {
    /* 1.11.46 (FIX-PRE-FLEET L170): the same per-tech precedence getTRCD has.
     * DDR3/LPDDR5/GDDR6 BORROWED the DDR4-2400 arch struct as an ORGANIZATION
     * proxy when this was written -- all three have owned their own object
     * since 1.11.68/69/70, and since 1.11.77 every one of those objects
     * is stamped from its own preset, so the borrowing this note describes is
     * history. The per-tech precedence below is kept for the reason in
     * getTRCD(). Its TIMINGS fed the array-energy formulas (idd0*tRC -
     * idd3n*tRAS ...), pricing three technologies' arrays on a fourth's
     * clock. Values: DDR3-1600K from JESD79-3D (in hand, normative);
     * LPDDR5-6400 from the Micron datasheets in hand (tRAS min 42 ns);
     * GDDR6 from the same 16 Gb/s vendor-spec class getTRCD already cites --
     * a single-point source, flagged as such. */
    if (dram_type_ == "GDDR6")   // 1.11.66: derived -- nRAS 53 x 0.571 = 30.3 (Samsung tRAS 30 ns; old 28.0 was a calibrated value)
        return preset_timing_.derivable() ? preset_timing_.nRAS * preset_timing_.tCK_ns() : 28.0;
    /* 1.11.63: derived -- nRAS x tCK (34 x 1.25 = 42.5;
     * the old 42.0 was the JEDEC ns min without the CK rounding). */
    if (dram_type_ == "LPDDR5")
        return preset_timing_.valid ? preset_timing_.nRAS * preset_timing_.tCK_ns()
                                    : 42.0;
    if (dram_arch_) {
        return dram_arch_->timing.tRAS_ns;
    }
    return 39 * 0.833;  // DDR4_2400R nRAS 39 x tCK 833 ps
}

/* 1.11.57 (latent D020): getTRRD() is DELETED. It returned tRAS/4 under the
 * word "Approximation" -- an invented relation between two JEDEC timings that
 * are independently specified (DDR4-2400's tRRD_S is 3.3 ns against a tRAS of
 * 32 ns, so the quarter rule overstates it by 2.4x) -- and it had no callers
 * anywhere in src/, include/ or tools/: only its own definition and its
 * declaration in the header. Nothing could read the wrong number, which is why
 * it survived four releases of timing work. Deleted rather than corrected,
 * because the correct value is a per-technology JEDEC figure this wrapper does
 * not carry, and a caller who needs tRRD should have it sourced then, not
 * inherit a division that looks like one. */
double RamulatorWrapper::getTRC() const {
    // tRC = tRAS + tRP
    return getTRAS() + getTRP();
}

double RamulatorWrapper::getTBurst() const {
    /* 1.11.46 (L170/L168): burst time is beats/rate -- specification
     * arithmetic, not a table: DDR3-1600 BL8 -> 5.0 ns; LPDDR5-6400 BL16 ->
     * 2.5 ns; GDDR6-14000 BL16 -> 1.14 ns. The DDR4-2400 fallback priced all
     * three at 3.33 ns, and the SPEED BIN now matches the IDD row's part for
     * each technology (L168). */
    /* 1.11.52: DDR4 and DDR5 join the same rule. The list
     * above covered three technologies and left DDR4/DDR5 on the
     * architecture object's tBurst, which is the DDR4-2400 bin (3.33 ns) --
     * while BOTH DDR4 termination paths (CACTI-IO's dramRateMTs and the
     * pimid_energy scheme table) price the same part at 3200 MT/s. One
     * part, two speed bins, and the array/termination split of a single
     * access disagreed by 1.33x. Burst time is beats/rate arithmetic from
     * the SAME rate table the termination path uses, so the two halves of
     * an access can no longer be priced at different rates. */
    if (dram_type_ == "GDDR6")  return 16.0 * 1000.0 / 14000.0;  // 1.143 ns
    if (dram_type_ == "LPDDR5") return 16.0 * 1000.0 / 6400.0;   // 2.5 ns
    if (dram_type_ == "DDR3")   return  8.0 * 1000.0 / 1600.0;   // 5.0 ns
    /* 1.11.52 (D002, resolved at the RATE): DDR4/DDR5 keep the architecture
     * object's burst, because the fix belongs one level up -- the rate table
     * now names the part this tree actually simulates, so array, termination
     * and bandwidth all derive from one number. */
    if (dram_arch_) {
        return dram_arch_->timing.tBurst_ns;
    }
    return 3.33;  // DDR4-2400 default (8-beat burst @ 2400 MT/s)
}

/* 1.11.91: THE ACCESS DATA PATH, from one rule.
 *
 * getTBurst() stays ONE burst of the simulated preset: it is a timing
 * quantity (the chip rung of the latency ladder, the architecture object's
 * tBurst_ns) and this release does not move timing. The array ENERGY needs
 * the time to move the whole 64 B access, which is bursts-per-access times
 * that. beats per burst are read from the timing preset the run simulates
 * -- nBL is in CK, and the family's CK divisor (2 DDR3/4/5 and HBM2, 4
 * HBM3, 8 LPDDR5/GDDR6) is beats per CK -- so no burst length is restated
 * here. The rule itself, and what it gives per technology, is in
 * pimid_energy::accessPathFor(). */
int RamulatorWrapper::getBeatsPerBurst() const {
    if (!preset_timing_.valid || preset_timing_.nBL <= 0 ||
        preset_timing_.ck_divisor_e6 <= 0) return 0;
    return preset_timing_.nBL * preset_timing_.ck_divisor_e6;
}
int RamulatorWrapper::getDevicesPerAccess() const {
    return Ramulator::pimid_energy::devicesPerAccess(
        Ramulator::pimid_energy::baseTech(energyKey()), device_width_);
}
int RamulatorWrapper::getBurstsPerAccess() const {
    return Ramulator::pimid_energy::burstsPer64B(
        Ramulator::pimid_energy::baseTech(energyKey()), device_width_, getBeatsPerBurst());
}
double RamulatorWrapper::getAccessBurstNs() const {
    return static_cast<double>(getBurstsPerAccess()) * getTBurst();
}
/* 1.12.18 (DRAM row policy) */
const char* RamulatorWrapper::hostRowPolicyName(const std::string& tech) {
    std::string t = tech;
    std::transform(t.begin(), t.end(), t.begin(), ::toupper);
    if (t == "DDR5") return "closed";                    // Lenovo Press LP1836 p.12: DDR5 Xeon SP "Closed (Default)"
    if (t == "DDR4" || t == "DDR3") return "timeout";    // Intel adaptive (LP1477 p.18, DDR4; no timer published);
                                                         // AMD BKDG 42301 p.307-308 (DDR3): closed after 128 clocks idle
    return "open";                                       // LPDDR5, GDDR6, HBM2, HBM3: no published host default found
}
/* 1.12.18 (write drain): see kWriteHighWatermark. */
std::string RamulatorWrapper::writeDrainYaml(double high, double low) {
    std::ostringstream o;
    o.precision(17);
    o << "    wr_high_watermark: " << high << "\n"
      << "    wr_low_watermark: " << low << "\n";
    return o.str();
}
std::string RamulatorWrapper::rowPolicyYaml(const std::string& tech, int host_idle_timeout_clocks,
                                            const std::string& host_closed_mode, const std::string& host_policy) {
    std::ostringstream o;
    o << "    RowPolicy:\n      impl: PimidSourceRowPolicy\n"
      << "      host: " << ((host_policy.empty() || host_policy == "auto") ? std::string(hostRowPolicyName(tech)) : host_policy) << "\n"   // (1.14.26)
      << "      host_closed_mode: " << (host_closed_mode.empty() ? std::string("auto_precharge") : host_closed_mode) << "\n"
      << "      host_idle_timeout: " << (host_idle_timeout_clocks > 0 ? host_idle_timeout_clocks : 128) << "\n";
    return o.str();
}
uint64_t RamulatorWrapper::getRowStrideBytes() const {
    if (!preset_org_.valid) return 0;
    const int dev = getDevicesPerAccess();
    return preset_org_.rowBytes() * static_cast<uint64_t>(dev > 0 ? dev : 1);
}
std::string RamulatorWrapper::getAccessPathLabel() const {
    const auto p = Ramulator::pimid_energy::accessPathFor(
        Ramulator::pimid_energy::baseTech(energyKey()), device_width_);
    return p.path_name + " / " + p.unit_name;
}
std::string RamulatorWrapper::describeAccessPath() const {
    const auto p = Ramulator::pimid_energy::accessPathFor(
        Ramulator::pimid_energy::baseTech(energyKey()), device_width_);
    const int beats = getBeatsPerBurst();
    std::ostringstream o;
    o << "devices per 64 B access: " << getDevicesPerAccess()
      << " (" << getAccessPathLabel() << ");"
      << " bursts per 64 B access: " << getBurstsPerAccess();
    if (beats > 0)
        o << " (BL" << beats << " x " << p.path_bits << " bit = "
          << (p.path_bits * beats / 8) << " B per burst)";
    else
        o << " (no timing preset: 1 assumed)";
    o << "; energy tBurst per 64 B = " << getAccessBurstNs() << " ns";
    if (preset_org_.valid)
        o << "; row stride across the access = " << getDevicesPerAccess() << " x "
          << preset_org_.rowBytes() << " B = " << getRowStrideBytes() << " B";
    return o.str();
}

uint32_t RamulatorWrapper::getSubarraysPerBank() const {
    if (dram_arch_) {
        return dram_arch_->organization.subarrays_per_bank;
    }
    return 4;  // Typical default
}

uint32_t RamulatorWrapper::getBanksPerBankGroup() const {
    if (dram_arch_) {
        return dram_arch_->organization.banks_per_bank_group;
    }
    return 4;  // DDR4 default
}

uint32_t RamulatorWrapper::getBankGroupsPerChip() const {
    if (dram_arch_) {
        return dram_arch_->organization.bank_groups_per_chip;
    }
    return 4;  // DDR4 default
}

uint32_t RamulatorWrapper::getChipsPerRank() const {
    if (dram_arch_) {
        return dram_arch_->organization.chips_per_rank;
    }
    return 8;  // x8 DDR4 default
}

uint32_t RamulatorWrapper::getRanksPerChannel() const {
    if (dram_arch_) {
        return dram_arch_->organization.ranks_per_channel;
    }
    return ranks_per_channel_;
}

uint64_t RamulatorWrapper::getSubarraySizeKB() const {
    if (dram_arch_) {
        return dram_arch_->organization.subarray_size_kb;
    }
    return 512;  // 512 KB typical
}

uint64_t RamulatorWrapper::getBankSizeMB() const {
    if (dram_arch_) {
        return dram_arch_->organization.bank_size_mb;
    }
    return 2;  // 2 MB typical for DDR4
}

uint64_t RamulatorWrapper::getChipSizeMB() const {
    if (dram_arch_) {
        return dram_arch_->organization.chip_size_mb;
    }
    return 128;  // 128 MB (1 Gb chip) typical
}

/* 1.11.60 (ONE FABRIC, user requirement: "the table is legit with accurate
 * references to the upstream tools/models"): per-rung provenance, taken from
 * the architecture object's OWN VerifiedValue source strings -- the same
 * struct that carries each width -- never restated here. Rung 2 (bank group)
 * has no upstream field and is the declared x2 interleaving assumption from
 * 1.11.58; rung 6 is derived arithmetic and says so. */
std::string RamulatorWrapper::getLadderRungProvenance(int rung) const {
    auto fmt = [](const memory::VerifiedValue& v) -> std::string {
        const char* st =
            v.status == memory::VerificationStatus::VERIFIED  ? "VERIFIED"  :
            v.status == memory::VerificationStatus::INFERRED  ? "INFERRED"  :
            v.status == memory::VerificationStatus::ESTIMATED ? "ESTIMATED" : "UNKNOWN";
        return (pimid::debugChecks() ? std::string(st) + ": " : std::string()) + v.source;   // the status word only with PIMID_DEBUG_CHECKS=1
    };
    if (!dram_arch_) return "NO ARCHITECTURE OBJECT: per-technology placeholder table";
    switch (rung) {
        case 0: return fmt(dram_arch_->datapath.gsa_datapath_bits);
        case 1: return fmt(dram_arch_->datapath.bank_serialization_bits);
        case 2: return std::string(pimid::provLabel("ASSERTED: ")) + "bank serialization x 2, an interleaving assumption "
                       "with no upstream field (since 1.11.58; listed with the stated constants)";
        case 3: return fmt(dram_arch_->datapath.chip_io_bits);
        case 4: return fmt(dram_arch_->datapath.rank_databus_bits);
        case 5: return fmt(dram_arch_->datapath.channel_databus_bits);
        case 6: return pimid::debugChecks() ? "DERIVED: channel_databus_bits x the technology's "
                                              "channel count (arithmetic, not a sourced field)"
                                            : "channel_databus_bits x the technology's channel count (arithmetic)";
    }
    return "unknown rung";
}

int RamulatorWrapper::getSubarrayPortBits() const {
    if (dram_arch_) {
        // DRAMArchitectureV2 uses datapath stages
        return dram_arch_->datapath.gsa_datapath_bits.value_bits;  // GSA width
    }
    return 256;  // DDR4 default (256 bits from GSA)
}

int RamulatorWrapper::getBankPortBits() const {
    if (dram_arch_) {
        return dram_arch_->datapath.bank_serialization_bits.value_bits;
    }
    return 8;  // DDR4 default (NARROW!)
}

int RamulatorWrapper::getBankGroupPortBits() const {
    /* 1.11.57 (latent D020, PROMOTED -- this one is LIVE): the x2 below is an
     * unsourced multiplier, and since 1.11.56 it reaches a reported number.
     * The audit recorded it as latent on the grounds that this accessor had no
     * callers; that stopped being true when buildHierarchy started taking the
     * per-level link ladder from the architecture object (src/main.cpp, the
     * "Hierarchy link ladder from the <tech> architecture object" line), where
     * w[2] is this value. It is left AT ITS PRESENT VALUE deliberately -- a
     * silent change here would move every hierarchy level-2 link width and
     * bandwidth in the corpus -- but it no longer passes as sourced.
     *
     * What it is: the architecture object carries no bank-group datapath
     * field. The only sourced neighbour is the bank serialization width, and
     * the x2 asserts that a bank group's port is twice a bank's. That is a
     * plausible reading of bank-group interleaving and it is not a
     * specification value; nothing in JEDEC fixes a bank-group port width,
     * because a bank group is not an interface boundary. The honest fix is a
     * bank_group_port_bits field in DRAMArchitectureV2 with a source string
     * per technology, which is a change to the architecture objects and to
     * every number they feed. */
    static bool announced = false;
    if (!announced) {
        announced = true;
        if (pimid::debugChecks())
            std::cerr << "[mem] NOTE: the bank-group port width is bank "
                         "serialization width x 2 -- an UNSOURCED multiplier, not "
                         "a JEDEC value; a bank group is not an interface boundary "
                         "and no specification fixes its port width. The power "
                         "model uses it as hierarchy level 2's link width; the "
                         "link's data rate follows the part's column timing."
                      << std::endl;
        else
            std::cerr << "[mem] NOTE: the bank-group port width is bank "
                         "serialization width x 2 (a bank group is not an interface "
                         "boundary, and no specification fixes its port width). The power "
                         "model uses it as hierarchy level 2's link width; the "
                         "link's data rate follows the part's column timing."
                      << std::endl;
    }
    if (dram_arch_) {
        /* 1.11.68: A TECHNOLOGY WITH NO BANK GROUPS GETS NO BANK-GROUP
         * MULTIPLIER. DDR3 has eight banks sitting directly on the chip;
         * bank groups arrive with DDR4. Doubling a bank's port to model the
         * port of a structure the part does not contain is a different error
         * from the unsourced-multiplier one described above, and it is one
         * the object itself can settle: when bank_groups_per_chip is 1 the
         * rung is a pass-through. This reaches ONLY DDR3 -- DDR4 has 4 bank
         * groups, DDR5 and both HBM stacks 8 -- so no adopted ladder moves. */
        if (dram_arch_->organization.bank_groups_per_chip <= 1) {
            return dram_arch_->datapath.bank_serialization_bits.value_bits;
        }
        return dram_arch_->datapath.bank_serialization_bits.value_bits * 2;
    }
    return 16;  // DDR4 default (8-bit bank serialization x 2)
}

int RamulatorWrapper::getChipIOBits() const {
    if (dram_arch_) {
        return dram_arch_->datapath.chip_io_bits.value_bits;
    }
    return 8;  // x8 DDR4 default
}

int RamulatorWrapper::getRankDataBits() const {
    if (dram_arch_) {
        return dram_arch_->datapath.rank_databus_bits.value_bits;
    }
    return 64;  // DDR4 default (8 x x8 chips)
}

/* 1.11.57: ONE CHANNEL for every family. The HBM objects used to
 * hold the whole stack in this field, so this accessor answered "the channel"
 * with 8 or 16 channels' worth and the ladder's channel rung sat 8x/16x above
 * the rung beneath it. The aggregate is channel x channels, which is what the
 * system root is for.
 *
 * ONE THING THIS DOES NOT FIX, stated so nobody reads the ladder as finished:
 * the system root (L6) is built by the caller as this width x
 * hierarchy_channels_per_system, which is the multi-DEVICE count and is 1 for
 * a single stack -- the DRAM channel count is hierarchy_dram_channels. With
 * the stack no longer smuggled into the channel rung, L6 is now one channel
 * wide on HBM rather than the stack. Correcting it means multiplying by the
 * DRAM channel count at that site, which is src/main.cpp's to make. */
int RamulatorWrapper::getChannelDataBits() const {
    if (dram_arch_) {
        return dram_arch_->datapath.channel_databus_bits.value_bits;
    }
    return 64;  // DDR4 default
}

/* 1.11.57: WHICH PART is this wrapper's architecture object
 * describing? For DDR3, LPDDR5 and GDDR6 the answer is "DDR4", because no
 * object exists for them and the DDR4-2400 one is read instead. A caller that
 * is about to attribute widths, bandwidths or a link ladder to the technology
 * it asked for can compare this against that technology first. */
std::string RamulatorWrapper::getArchitectureTechnology() const {
    if (dram_arch_) return dram_arch_->technology;
    return "";
}

double RamulatorWrapper::getSubarrayBandwidth() const {
    if (dram_arch_) {
        // Subarray bandwidth limited by GSA width
        double gsa_bits = dram_arch_->datapath.gsa_datapath_bits.value_bits;
        double clock_mhz = dram_arch_->timing.clock_freq_mhz;
        return (gsa_bits / 8.0) * (clock_mhz / 1000.0);  // GB/s
    }
    // Calculate from defaults: 256 bits @ 1.2 GHz
    return (256.0 / 8.0) * 1.2;  // 38.4 GB/s internal
}

/* 1.11.57: these two used to return a stored literal while their
 * five neighbours in this block compute a width times a clock. The ladder in
 * main.cpp reads all seven and back-derives each rung's CLOCK as BW * 8 /
 * width, so a literal that had stopped tracking the core clock did not present
 * as a wrong bandwidth -- it presented as a wrong frequency, and then as a
 * wrong transfer time on every crossing of that rung. Derived at the source
 * now (DRAMArchitectureV2::getBankEffectiveBW), so the two rungs follow a
 * speed-bin change like the rest of the ladder. The no-object fallbacks below
 * are DDR4's own derivation, 8 bits / 8 x 1.2 GHz and its x2. */
double RamulatorWrapper::getBankBandwidth() const {
    if (dram_arch_) {
        // Bank bandwidth limited by the serialization path, at the core clock
        return dram_arch_->getBankEffectiveBW();
    }
    return 1.2;  // 8 bits / 8 x 1.2 GHz, the DDR4-2400 default
}

double RamulatorWrapper::getBankGroupBandwidth() const {
    if (dram_arch_) {
        return dram_arch_->getBankGroupEffectiveBW();
    }
    return 2.4;  // 16 bits / 8 x 1.2 GHz, the DDR4-2400 default
}

double RamulatorWrapper::getChipIOBandwidth() const {
    if (dram_arch_) {
        double io_bits = dram_arch_->datapath.chip_io_bits.value_bits;
        double data_rate = dram_arch_->timing.data_rate_mtps;
        return (io_bits / 8.0) * (data_rate / 1000.0);  // GB/s
    }
    return (8.0 / 8.0) * 2.4;  // 2.4 GB/s @ 2400 MT/s
}

double RamulatorWrapper::getRankServiceBandwidth() const {
    std::string dt = dram_type_; std::transform(dt.begin(), dt.end(), dt.begin(), ::toupper);
    const int n = pimid::params::hasDramPartRecord(dt) ? std::max(1, pimid::params::dramPartRecord(dt).channels_per_rank) : 1;
    return getRankBandwidth() * n;
}

double RamulatorWrapper::getRankBandwidth() const {
    if (dram_arch_) {
        return dram_arch_->getRankBW();
    }
    return (64.0 / 8.0) * 2.4;  // 19.2 GB/s for DDR4-2400
}

double RamulatorWrapper::getChannelBandwidth() const {
    if (dram_arch_) {
        double channel_bits = dram_arch_->datapath.channel_databus_bits.value_bits;
        double data_rate = dram_arch_->timing.data_rate_mtps;
        return (channel_bits / 8.0) * (data_rate / 1000.0);  // GB/s
    }
    return (64.0 / 8.0) * 2.4;  // 19.2 GB/s for DDR4-2400
}

double RamulatorWrapper::getSubarrayEnergyPerByte() const {
    if (dram_arch_) {
        return dram_arch_->energy.subarray_energy_pJ;
    }
    return 1.0;  // 1 pJ/byte DDR4 default
}

double RamulatorWrapper::getBankEnergyPerByte() const {
    if (dram_arch_) {
        return dram_arch_->energy.bank_energy_pJ;
    }
    return 2.0;  // 2 pJ/byte DDR4 default
}

/* 1.11.57 (latent D020): getBankGroupEnergyPerByte() is DELETED. It returned
 * the bank energy x 1.5 as "approximate as slightly higher than bank energy" --
 * a 50% surcharge for crossing a boundary that costs nothing in the energy
 * model, asserted with no source -- and it had no callers: only its definition
 * and its header declaration. The energy ladder that IS consumed
 * (architecture_extractor.h) reads the architecture object's own per-tier
 * fields, never this. A caller who needs bank-group energy should get a
 * sourced field on DRAMArchitectureV2, not a multiplier. */
double RamulatorWrapper::getChipEnergyPerByte() const {
    if (dram_arch_) {
        return dram_arch_->energy.chip_energy_pJ;
    }
    return 5.0;  // 5 pJ/byte DDR4 default
}

double RamulatorWrapper::getRankEnergyPerByte() const {
    if (dram_arch_) {
        return dram_arch_->energy.rank_energy_pJ;
    }
    return 10.0;  // 10 pJ/byte DDR4 default
}

/* 1.11.57 (latent D020): getChannelEnergyPerByte() is DELETED, for the same
 * reason as getBankGroupEnergyPerByte() above -- rank energy x 1.5 as
 * "channel energy includes rank + controller overhead", an unsourced 50%
 * controller allowance, with no callers anywhere in the tree. The memory
 * controller's energy is McPAT's to report, and it is reported there. */

/* 1.11.23: these four were CIRCULAR. Each returned the architecture field
 * that architecture_extractor.h assigns FROM it, so the "primary" branch was
 * a no-op that handed back a hand-written literal, while the real derivation
 * sat unreachable in the dram_arch_==null fallback. The fallback was the
 * correct path all along.
 *
 * Derived now, from the JEDEC timing Ramulator2 already parses and the energy
 * model already consumes -- no literal, no fallback asymmetry:
 *   subarray  tRCD + tCAS            row activate + column access
 *   bank      tRP + tRCD + tCAS      the row-miss path
 *   bankgroup bank                  floor: the real term is tCCD_L - tCCD_S,
 *                                    which this wrapper does not expose
 *   chip      bank + tBurst          the burst leaves through the chip I/O
 *
 * RESIDUAL, stated: the per-tech tRCD/tCAS/tRP values these compose from are
 * JEDEC speed-bin figures TRANSCRIBED into getTRCD()/getTCAS()/getTRP() with
 * citations (JESD250 for GDDR6, JESD209-5 tRCDpb for LPDDR5, DDR3-1600K,
 * DDR4-2400 CL17) rather than read from the Ramulator2 timing preset this
 * wrapper already names ("DDR4_2400R", "DDR3_1600H", ...). Sourced, but
 * transcribed; reading the preset directly is the follow-up. */
double RamulatorWrapper::getSubarrayAccessLatency() const {
    return getTRCD() + getTCAS();
}

double RamulatorWrapper::getBankAccessLatency() const {
    return getTRP() + getTRCD() + getTCAS();
}

double RamulatorWrapper::getBankGroupAccessLatency() const {
    /* The bank-group tier's only real cost is the longer same-group
     * column-to-column delay, tCCD_L - tCCD_S. This wrapper does not expose
     * tCCD, so that term is NOT AVAILABLE -- and the previous code covered
     * the gap with a 1.1 multiplier, i.e. asserted a 10% penalty with no
     * source, charged even to technologies that have no bank groups at all.
     * Report the bank latency, which is the correct FLOOR, rather than
     * manufacture a penalty. Wiring tCCD through is the follow-up. */
    return getBankAccessLatency();
}

double RamulatorWrapper::getChipAccessLatency() const {
    return getBankAccessLatency() + getTBurst();
}

double RamulatorWrapper::getRankAccessLatency() const {
    if (dram_arch_) {
        return dram_arch_->timing.rank_access_ns;
    }
    return 80.0;  // Typical DDR4
}

/* 1.11.57 (latent D020): getChannelAccessLatency() is DELETED. It returned the
 * rank access latency x 1.2 with the comment "Channel adds MC overhead" -- a
 * 20% controller penalty with no source, charged uniformly to every
 * technology -- and it had no callers. Note that getBankGroupAccessLatency()
 * two functions up already REFUSED the same shape of number in 1.11.23,
 * dropping its 1.1x and returning the bank latency as an honest floor with the
 * missing term named (tCCD_L - tCCD_S); this function kept the pattern that
 * one abandoned. The controller's queueing and overhead are modelled in the
 * hierarchy/NoC path and in McPAT, not by a multiplier on a JEDEC timing. */

const pimid::memory::DRAMArchitectureV2* RamulatorWrapper::getDRAMArchitecture() const {
    return dram_arch_.get();
}

} // namespace pimid

/* 1.11.96: see the header; the helpers live in this file's anonymous namespace. */
namespace pimid {
int RamulatorWrapper::ramulatorColumnBytes(const std::string& dram_impl) {
    return ramulatorPrefetch(dram_impl) * ramulatorChannelWidthBits(dram_impl) / 8;
}
int RamulatorWrapper::ramulatorChannelWidthBitsFor(const std::string& dram_impl) {
    return ramulatorChannelWidthBits(dram_impl);
}
}  // namespace pimid

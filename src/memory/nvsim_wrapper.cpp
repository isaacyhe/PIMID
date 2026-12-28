#include "memory/nvsim_wrapper.h"
#include "util/cache_warehouse.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <iomanip>      // 1.11.94: full-precision store
#include <cstdlib>
#include <cmath>
#include <cctype>       // 1.11.57 (latent D027): cell-file name sanitising
#include <cstring>
#include <stdexcept>
#include <map>
#include <set>          // (1.12.296): one cell note per technology and node
#include <memory>       // (1.12.103): std::unique_ptr for the fallback search
#include <sys/stat.h>
#include <sys/types.h>

// Include NVSim headers if available
#ifdef HAVE_NVSIM
#include "InputParameter.h"
#include "MemCell.h"
#include "Result.h"
#include "Bank.h"
#include "BankWithHtree.h"
#include "BankWithoutHtree.h"
#include "Technology.h"
#include "Wire.h"
#include "global.h"
#include "formula.h"
#include "cacti/pimid_node.h"   // 1.14.8: the node's geometric scale
#include "macros.h"

// NVSim global pointers are declared as 'extern' in global.h and defined
// in nvsim_globals.cpp. We access them here - do NOT redefine them.
// The globals are: nvsim::inputParameter, nvsim::tech, nvsim::cell, etc.

// Use nvsim namespace to access NVSim types and globals
using namespace nvsim;

/* PIMID 1.14.9: NVSim's device parameters from the run's device tables. Under simulation.device_tables ptm (the
 * default) NVSim's HP, LSTP and LOP devices at 7-90 nm are CACTI's hp, lstp and lop columns of
 * external/cacti/tech_params (PTM's cards measured in one way; at 7, 10 and 14 nm simulation.fin_pitch=ptm /
 * PIMID_FIN_PITCH=ptm reads tech_params/ptm_fin/), a node between two tables blended linearly as CACTI blends them;
 * under itrs, and above 90 nm, NVSim's own (MASTAR/ITRS) branches. Units: the tables' per-um values x 1e6
 * (per m), areas per um^2 x 1e12, lengths x 1e-6, mobility (um^2/V/s) x 1e-12; NVSim's on-currents over temperature
 * are the tables' -nvsim_I_on_n/_p rows, PMOS leakage -nvsim_I_off_p. The hole mobility is the electron mobility x the
 * PMOS/NMOS drive ratio (no PTM hole mobility in the tables). */
namespace {
bool pimidFinPitchPtm() {
    const char* fp = std::getenv("PIMID_FIN_PITCH");
    if (!fp || !fp[0] || !std::strcmp(fp, "drawn")) return false;
    if (!std::strcmp(fp, "ptm")) return true;
    std::cerr << "[config] FATAL: PIMID_FIN_PITCH is '" << fp << "'; it is drawn or ptm." << std::endl;
    std::exit(2);
}
bool pimidTableRow(int nm, const char* tag, double col[3], int temp, int block = 0) {
#ifndef CACTI_DATA_DIR
    (void)nm; (void)tag; (void)col; (void)temp; (void)block; return false;
#else
    const char* sub = (nm < 22 && pimidFinPitchPtm()) ? "/tech_params/ptm_fin/" : "/tech_params/";
    std::ifstream f(std::string(CACTI_DATA_DIR) + sub + std::to_string(nm) + "nm.dat");
    if (!f) return false;
    std::string line;
    const size_t tl = std::strlen(tag);
    while (std::getline(f, line)) {
        if (line.compare(0, tl, tag) != 0 || (line.size() > tl && line[tl] != ' ' && line[tl] != '\t')) continue;
        std::istringstream is(line.substr(tl));
        std::string unit; is >> unit;
        std::vector<double> v; double x;
        while (is >> x) v.push_back(x);
        if (temp >= 0) { if (v.size() < 4 || (int)(v[0] + 0.5) != temp) continue; v.erase(v.begin()); }
        if ((int)v.size() < 3 + 4 * block) return false;
        for (int i = 0; i < 3; i++) col[i] = v[4 * block + i];
        return true;
    }
    return false;
#endif
}
bool pimidTableRowAt(int nm, const char* tag, double col[3], int temp, int block = 0) {
    static const int t[] = {7, 10, 14, 22, 32, 45, 65, 90};
    for (int i = 0; i < 8; i++) if (nm == t[i]) return pimidTableRow(nm, tag, col, temp, block);
    for (int i = 0; i + 1 < 8; i++)
        if (nm > t[i] && nm < t[i + 1]) {
            double a[3], b[3];
            if (!pimidTableRow(t[i + 1], tag, a, temp, block) || !pimidTableRow(t[i], tag, b, temp, block)) return false;
            const double al = (double)(nm - t[i]) / (double)(t[i + 1] - t[i]);
            for (int k = 0; k < 3; k++) col[k] = al * a[k] + (1 - al) * b[k];
            return true;
        }
    return false;
}
/* PIMID 1.14.13: below 22 nm under the default tables, the wire geometry the CACTI row carries at the node
 * (pitch in F x F_geo, aspect ratio, ILD and barrier in um, fringe in F/um); block 0 is the aggressive projection's
 * columns 0-2, block 1 the conservative projection's 4-6. The DRAM word line has no row here and keeps NVSim's. */
bool pimidWireHook(int nm, int wireType, double* pitch_m, double* aspect, double* ild_m, double* barrier_m,
                   double* fringe_f_per_m) {
    const char* e = std::getenv("PIMID_DEVICE_TABLES");
    if ((e && !std::strcmp(e, "itrs")) || nm < 7 || nm >= 22 || wireType < 0 || wireType > 5) return false;
    const int cls = wireType / 2;                    /* local, semi-global, global */
    const int block = (wireType % 2) ? 1 : 0;        /* aggressive / conservative */
    double v[3];
    auto need = [&](const char* tag) -> double {
        if (!pimidTableRowAt(nm, tag, v, -1, block)) {
            std::cerr << "[NVSimWrapper] FATAL: the wire table at " << nm << " nm has no " << tag
                      << " row (external/cacti/tech_params; simulation.device_tables ptm)" << std::endl;
            std::exit(3);
        }
        return v[cls];
    };
    *pitch_m = need("-wire_pitch") * pimid_geo_nm(nm) * 1e-9;   /* the row's pitch is in F */
    *aspect = need("-aspect_ratio");
    *ild_m = need("-ild_thickness") * 1e-6;
    *barrier_m = need("-barrier_thickness") * 1e-6;
    *fringe_f_per_m = need("-fringe_cap") * 1e6;                /* F/um -> F/m */
    return true;
}
bool pimidNvsimTechHook(Technology* t, int nm, DeviceRoadmap r) {
    const char* e = std::getenv("PIMID_DEVICE_TABLES");
    if ((e && !std::strcmp(e, "itrs")) || nm < 7 || nm > 90) return false;
    const int c = (r == HP) ? 0 : (r == LSTP) ? 1 : 2;
    double v[3];
    auto need = [&](const char* tag, int temp = -1) -> double {
        if (!pimidTableRowAt(nm, tag, v, temp)) {
            std::cerr << "[NVSimWrapper] FATAL: the device table at " << nm << " nm has no " << tag
                      << (temp >= 0 ? " row at +" + std::to_string(temp) + " K" : std::string(" row"))
                      << " (external/cacti/tech_params; simulation.device_tables ptm)" << std::endl;
            std::exit(3);
        }
        return v[c];
    };
    t->vdd = need("-Vdd");
    t->vth = need("-Vth");
    t->phyGateLength = need("-l_phy") * 1e-6;
    t->capIdealGate = need("-C_g_ideal") * 1e6;
    t->capFringe = need("-C_fringe") * 1e6;
    t->capOx = need("-C_ox") * 1e12;
    t->capJunction = 0;   // Initialize's common part sets the junction terms
    const double n2p = need("-n2p_drv_rt");
    t->effectiveElectronMobility = need("-Mobility_n") * 1e-12;
    t->effectiveHoleMobility = t->effectiveElectronMobility / n2p;
    t->pnSizeRatio = n2p;
    t->effectiveResistanceMultiplier = need("-nmos_effective_resistance_multiplier");
    for (int k = 0; k <= 100; k += 10) {
        t->currentOnNmos[k] = need("-nvsim_I_on_n", k) * 1e6;
        t->currentOnPmos[k] = need("-nvsim_I_on_p", k) * 1e6;
        t->currentOffNmos[k] = need("-I_off_n", k) * 1e6;
        t->currentOffPmos[k] = need("-nvsim_I_off_p", k) * 1e6;
    }
    return true;
}
}   // namespace
#endif

namespace pimid {

#ifdef HAVE_NVSIM

//=============================================================================
// NVSimWrapper Implementation
//=============================================================================

NVSimWrapper::NVSimWrapper(const NVMConfig& config)
    : config_(config)
    , nvsim_input_(nullptr)
    , nvsim_cell_(nullptr)
    , nvsim_result_(nullptr)
    , initialized_(false)
    , valid_(false)
    , error_message_("")
{
}

NVSimWrapper::~NVSimWrapper() {
    // Clean up in reverse order of creation
    // Result first (it may reference Bank which uses other objects)
    if (nvsim_result_) {
        delete nvsim_result_;
        nvsim_result_ = nullptr;
    }

    // Clean up Technology and Wire that we allocated in runNVSim()
    // These are owned by us since we created them
    if (tech != nullptr) {
        delete tech;
        tech = nullptr;
    }
    if (localWire != nullptr) {
        delete localWire;
        localWire = nullptr;
    }
    if (globalWire != nullptr) {
        delete globalWire;
        globalWire = nullptr;
    }

    // Clean up cell - reset global first to avoid dangling pointer
    if (nvsim_cell_) {
        if (cell == nvsim_cell_) {
            cell = nullptr;
        }
        delete nvsim_cell_;
        nvsim_cell_ = nullptr;
    }

    // Clean up input - reset global first to avoid dangling pointer
    if (nvsim_input_) {
        if (inputParameter == nvsim_input_) {
            inputParameter = nullptr;
        }
        delete nvsim_input_;
        nvsim_input_ = nullptr;
    }
}

void NVSimWrapper::initialize() {
    if (initialized_) {
        std::cerr << "[NVSimWrapper] Warning: Already initialized, reinitializing..." << std::endl;

        // Clean up in reverse order of creation (same as destructor)
        if (nvsim_result_) {
            delete nvsim_result_;
            nvsim_result_ = nullptr;
        }

        // Clean up Technology and Wire
        if (tech != nullptr) {
            delete tech;
            tech = nullptr;
        }
        if (localWire != nullptr) {
            delete localWire;
            localWire = nullptr;
        }
        if (globalWire != nullptr) {
            delete globalWire;
            globalWire = nullptr;
        }

        // Clean up cell and reset global
        if (nvsim_cell_) {
            if (cell == nvsim_cell_) {
                cell = nullptr;
            }
            delete nvsim_cell_;
            nvsim_cell_ = nullptr;
        }

        // Clean up input and reset global
        if (nvsim_input_) {
            if (inputParameter == nvsim_input_) {
                inputParameter = nullptr;
            }
            delete nvsim_input_;
            nvsim_input_ = nullptr;
        }
    }

    validateConfiguration();
    if (!valid_) {
        throw std::runtime_error("[NVSimWrapper] Invalid configuration: " + error_message_);
    }

    try {
        createNVSimInput();
        loadCellParameters();
        runNVSim();
        initialized_ = true;

        std::cout << "[NVSimWrapper] Initialized with:" << std::endl;
        std::cout << "  Capacity: " << (config_.capacity_bytes / 1024) << " KB" << std::endl;
        std::cout << "  Word Width: " << config_.word_width_bits << " bits" << std::endl;
        std::cout << "  Technology: " << config_.process_node_nm << " nm" << std::endl;

        if (valid_ && (nvsim_result_ || cached_)) {   // 1.14: a cache hit prints the same summary
            std::cout << "  Read Latency: " << (getReadLatency() * 1e9) << " ns" << std::endl;
            std::cout << "  Write Latency: " << (getWriteLatency() * 1e9) << " ns" << std::endl;
            std::cout << "  Area: " << getArea() << " mm^2" << std::endl;
            std::cout << "  Read Energy: " << getReadDynamicEnergy() << " nJ" << std::endl;
            std::cout << "  Write Energy: " << getWriteDynamicEnergy() << " nJ" << std::endl;
        }
    } catch (const std::exception& e) {
        valid_ = false;
        error_message_ = std::string("Initialization failed: ") + e.what();
        throw;
    }
}

void NVSimWrapper::reconfigure(const NVMConfig& config) {
    config_ = config;
    initialized_ = false;
    initialize();
}

void NVSimWrapper::validateConfiguration() {
    valid_ = true;
    error_message_ = "";

    // Validate capacity
    if (config_.capacity_bytes < 1024 || config_.capacity_bytes > (16ULL * 1024 * 1024 * 1024)) {
        valid_ = false;
        error_message_ = "Capacity out of range (1KB - 16GB)";
        return;
    }

    // Validate word width
    if (config_.word_width_bits < 8 || config_.word_width_bits > 1024) {
        valid_ = false;
        error_message_ = "Word width out of range (8 - 1024 bits)";
        return;
    }

    // Validate technology node
    /* (1.12.299): 7-90 nm. NVSim has device tables from 22 nm up (external/nvsim/Technology.cpp); a node
     * below them (7-21 nm) runs on the 22 nm branch at its own feature size (runNVSim). */
    if (config_.process_node_nm < 7 || config_.process_node_nm > 90) {
        valid_ = false;
        error_message_ = "Technology node out of range (7nm - 90nm)";
        return;
    }
}

std::string NVSimWrapper::getCellFileName() const {
    // If user provided a cell file, use it
    if (!config_.cell_file.empty()) {
        return config_.cell_file;
    }

    // Otherwise, use default based on NVM type
    switch (config_.nvm_type) {
        case NVMType::STTRAM:
            return "sample_STTRAM.cell";
        case NVMType::PCRAM:
            return "sample_PCRAM.cell";
        case NVMType::RERAM:
            return "RRAM_1T1R.cell";   // (1.12.109): 1T1R (NVMExplorer), was the selector-less sample_RRAM.cell
        case NVMType::FEFET:
            return "FeFET_1T.cell";   // (1.14.39)
        case NVMType::SOTMRAM:
            return "SOT_2T1MTJ.cell";   // (1.14.41)
        case NVMType::FERAM:
            return "FeRAM_1T1C.cell";   // (1.14.43)
        case NVMType::SLCNAND:
            return "sample_SLCNAND.cell";
        default:
            return "sample_STTRAM.cell";  // Default to STT-RAM
    }
}

/* (1.12.162): the write options that reach this characterisation, as a key string. Only
 * RERAM and STT_MRAM have any; "" for every other technology. */
std::string NVSimWrapper::writeOptionsKey() const {
    const WriteOptions& o = writeOptions();
    std::ostringstream os;
    if (config_.nvm_type == NVMType::RERAM) {
        os << "wv" << o.reram_rounds << "_emb";   /* (1.12.244): the 1T1R cell calibrated to EMBER */
    } else if (config_.nvm_type == NVMType::STTRAM) {
        os << (o.stt_cumulative ? "wvcum" : "wvind");
    } else if (config_.nvm_type == NVMType::FEFET) {
        os << "gw";   /* (1.14.39): gate-written cell */
        if (o.fefet_pulse_ns > 0) os << o.fefet_pulse_ns << "ns";
    }
    /* (1.12.243): the PCM cell's published read time bounds the sense path; entries made before it are not reused. */
    if (config_.nvm_type == NVMType::PCRAM) os << "crl";
    if (config_.nvm_type == NVMType::RERAM || config_.nvm_type == NVMType::STTRAM || config_.nvm_type == NVMType::FEFET) {
        if (o.pump_ideal) os << "_peideal";
        else if (o.pump_eff > 0) os << "_pe" << o.pump_eff;
        else os << "_pecell";   // the cell file's published-design efficiency
    }
    if (o.layout_balanced) os << "_bal" << o.layout_energy << "e" << o.layout_leakage << "l" << o.layout_area << "a" << o.layout_write_energy << "w";   // (1.14.44)
    return os.str();
}

void NVSimWrapper::createNVSimInput() {
    // NVSim classes are now in the nvsim:: namespace (local copy in external/nvsim)
    // to avoid symbol collision with CACTI's global namespace classes.
    nvsim_input_ = new InputParameter();

    // Basic parameters
    nvsim_input_->capacity = config_.capacity_bytes;
    nvsim_input_->wordWidth = config_.word_width_bits;
    nvsim_input_->processNode = config_.process_node_nm;
    nvsim_input_->temperature = config_.temperature_k;

    // Device roadmap - IMPORTANT: must be set for Technology initialization
    /* 1.11.49 (L77): from power.device_corner via config, no longer hardwired
     * HP. NVSim has real ITRS HP/LSTP/LOP columns, so unlike the DRAM-
     * periphery family (one comm-dram column, corner refused) the corner is
     * genuinely selectable here. */
    nvsim_input_->deviceRoadmap = (config_.device_corner == 1) ? LSTP
                                : (config_.device_corner == 2) ? LOP : HP;

    // Design target
    if (config_.is_cache) {
        nvsim_input_->designTarget = nvsim::cache;  // qualify: avoid clash with pimid::cache namespace
        nvsim_input_->associativity = config_.associativity;
    } else {
        nvsim_input_->designTarget = RAM_chip;
        nvsim_input_->associativity = 1;
    }

    // Optimization target (select the first enabled optimization)
    if (config_.optimize_read_latency) {
        nvsim_input_->optimizationTarget = read_latency_optimized;
    } else if (config_.optimize_write_latency) {
        nvsim_input_->optimizationTarget = write_latency_optimized;
    } else if (config_.optimize_read_energy) {
        nvsim_input_->optimizationTarget = read_energy_optimized;
    } else if (config_.optimize_write_energy) {
        nvsim_input_->optimizationTarget = write_energy_optimized;
    } else if (config_.optimize_leakage) {
        nvsim_input_->optimizationTarget = leakage_optimized;
    } else if (config_.optimize_area) {
        nvsim_input_->optimizationTarget = area_optimized;
    } else {
        // Default to read energy optimization
        nvsim_input_->optimizationTarget = read_energy_optimized;
    }

    // Page and block sizes for Flash/DRAM
    nvsim_input_->pageSize = config_.page_size_bits;
    nvsim_input_->flashBlockSize = config_.block_size_bits;

    // Set cell file
    nvsim_input_->fileMemCell = getCellFileName();

    // Use reasonable defaults for other parameters
    nvsim_input_->routingMode = h_tree;
    nvsim_input_->internalSensing = true;
    nvsim_input_->useCactiAssumption = false;

    // NOTE: Don't set global inputParameter here - do it in runNVSim() after all
    // objects are created, to match NVSim's main() initialization order

    std::cout << "[NVSimWrapper] Input parameters configured" << std::endl;
}

void NVSimWrapper::loadCellParameters() {
    // MemCell is in nvsim:: namespace (no collision with other libraries)
    nvsim_cell_ = new MemCell();

    // Build cell file path from NVSIM_DATA_DIR
    std::string cell_filename = getCellFileName();
#ifdef NVSIM_DATA_DIR
    std::string cell_path = std::string(NVSIM_DATA_DIR) + "/" + cell_filename;
#else
    std::string cell_path = cell_filename;
#endif
    std::cout << "[NVSimWrapper] Loading cell parameters from: " << cell_path << std::endl;

    // Try to load from file
    std::ifstream test(cell_path);
    if (test.good()) {
        test.close();
        nvsim_cell_->ReadCellFromFile(cell_path);
        std::cout << "[NVSimWrapper] Cell loaded: type=" << nvsim_cell_->memCellType
                  << " area=" << nvsim_cell_->area << " F^2" << std::endl;
    } else {
        // Fall back to manual type assignment if file not found
        std::cerr << "[NVSimWrapper] Cell file not found: " << cell_path
                  << ", using manual type assignment" << std::endl;
        if (config_.nvm_type == NVMType::FEFET) throw std::runtime_error("the FeFET cell file " + cell_path + " was not found; there is no built-in FeFET cell");   // (1.14.39)
        if (config_.nvm_type == NVMType::SOTMRAM) throw std::runtime_error("the SOT-MRAM cell file " + cell_path + " was not found; there is no built-in SOT-MRAM cell");   // (1.14.41)
        if (config_.nvm_type == NVMType::FERAM) throw std::runtime_error("the FeRAM cell file " + cell_path + " was not found; there is no built-in FeRAM cell");   // (1.14.43)
        switch (config_.nvm_type) {
            case NVMType::STTRAM:  nvsim_cell_->memCellType = MRAM;      break;
            case NVMType::PCRAM:   nvsim_cell_->memCellType = PCRAM;     break;
            case NVMType::RERAM:   nvsim_cell_->memCellType = memristor; break;
            case NVMType::SLCNAND: nvsim_cell_->memCellType = SLCNAND;  break;
            case NVMType::MLCNAND: nvsim_cell_->memCellType = MLCNAND;  break;
            case NVMType::FBDRAM:  nvsim_cell_->memCellType = FBRAM;    break;
            default:               nvsim_cell_->memCellType = MRAM;      break;
        }
    }

    /* (1.12.162): the write-verify options. The cell file carries the defaults; a
     * RERAM rounds override scales the pulses per bit with it (the cell file's
     * pulses per round, never below one pulse), and the STT_MRAM cumulative model
     * takes the cell file's cumulative pair. */
    {
        const WriteOptions& o = writeOptions();
        if (nvsim_cell_->memCellType == memristor && nvsim_cell_->writeVerifyRounds > 0 &&
            o.reram_rounds != nvsim_cell_->writeVerifyRounds) {
            const double scale = o.reram_rounds / nvsim_cell_->writeVerifyRounds;
            nvsim_cell_->writePulsesPerBit = std::max(1.0, nvsim_cell_->writePulsesPerBit * scale);
            nvsim_cell_->writeVerifyRounds = o.reram_rounds;
        } else if (nvsim_cell_->memCellType == MRAM && o.stt_cumulative &&
                   nvsim_cell_->writeVerifyRoundsAlt > 0) {
            nvsim_cell_->writeVerifyRounds = nvsim_cell_->writeVerifyRoundsAlt;
            nvsim_cell_->writePulsesPerBit = std::max(1.0, nvsim_cell_->writePulsesPerBitAlt);
        }
    }
    /* (1.12.163): the charge-pump efficiency. The cell file carries the published-design
     * value; `ideal` clears it (the Dickson bound), a number replaces it. */
    {
        const WriteOptions& o = writeOptions();
        if (config_.nvm_type == NVMType::FEFET && o.fefet_pulse_ns > 0)   /* (1.14.39) */
            nvsim_cell_->resetPulse = nvsim_cell_->setPulse = o.fefet_pulse_ns * 1e-9;
        if (o.pump_ideal) nvsim_cell_->writePumpEfficiency = 0;
        else if (o.pump_eff > 0) nvsim_cell_->writePumpEfficiency = o.pump_eff;
    }
    /* (1.12.296): an STT_MRAM or RERAM cell at a node other than 22 nm keeps the cell file's energies, and the run
     * says why, once per technology and node: NVSim's own cell-scaling rule (MemCell::CellScaling) takes an
     * MRAM cell's resistance ~ 1/F^2 and current ~ F, so a write pulse's energy is constant, and has no rule
     * for a memristor. Nothing is changed. */
    if (config_.process_node_nm > 0 && config_.process_node_nm != 22 &&
        (nvsim_cell_->memCellType == MRAM || nvsim_cell_->memCellType == memristor)) {
        static std::set<std::pair<int, int>> said;
        if (said.insert({static_cast<int>(config_.nvm_type), config_.process_node_nm}).second) {
            if (config_.nvm_type == NVMType::SOTMRAM)   /* (1.14.41) */
                std::cout << "[nvm] SOT_MRAM cell at " << config_.process_node_nm << " nm: the cell file's current, pulse, energies, resistances"
                             " and " << nvsim_cell_->area << " F^2, as at 22 nm; no rule for scaling them is published (held)" << std::endl;
            else if (config_.nvm_type == NVMType::FEFET)   /* (1.14.39) */
                std::cout << "[nvm] FEFET cell at " << config_.process_node_nm << " nm: the cell file's voltages, pulses, resistances"
                             " and " << nvsim_cell_->area << " F^2, as at 22 nm; no rule for scaling them is published (held)" << std::endl;
            else
            if (nvsim_cell_->memCellType == MRAM)
                std::cout << "[nvm] STT_MRAM cell energies at " << config_.process_node_nm << " nm: the cell's values,"
                             " as at 22 nm; NVSim's MRAM cell-scaling rule (resistance ~ 1/F^2, current ~ F) keeps a write"
                             " pulse's energy constant (held)" << std::endl;
            else
                std::cout << "[nvm] RERAM cell energies at " << config_.process_node_nm << " nm: the cell's values (the"
                             " measured 40 nm macro's read and write energies), as at 22 nm; NVSim has no cell-scaling rule"
                             " for a memristor (held)" << std::endl;
        }
    }
    if (config_.nvm_type == NVMType::FERAM) {   /* (1.14.43) */
        static std::set<int> said;
        if (said.insert(config_.process_node_nm).second)
            std::cout << "[nvm] FERAM cell at " << config_.process_node_nm << " nm: the times and energies of a simulated 28 nm array at 1.0 V and "
                      << nvsim_cell_->area << " F^2; no rule for scaling them is published (held)" << std::endl;
    }
    /* (1.12.299): below the 22 nm device table (7-21 nm) a cell file's F^2 count would shrink the cell as F^2, but
     * published STT-MRAM bitcells do not: TSMC 22 nm 0.0456 um^2 (ISSCC 2020, 13.3; about 94 F^2), Samsung 14 nm
     * 0.024 um^2 and 8 nm about 0.017 um^2 (IEDM 2024, 11-3). An STT_MRAM cell there takes that trend as a ratio
     * to 22 nm: F2(N) = F2_file x [A(N) / A(22)] / (N / 22)^2, A log-log in the node through 22 / 14 / 8 nm
     * (interpolated) and along the 14 -> 8 nm slope below 8 nm (extrapolated). A RERAM cell keeps its F^2 count:
     * no 1T1R bitcell area of the same family is published at 22 nm and below to scale it by (held). The scaled
     * cell gets its own cache entry (runNVSim). */
    if (config_.process_node_nm >= 7 && config_.process_node_nm < 22 &&
        (nvsim_cell_->memCellType == MRAM || nvsim_cell_->memCellType == memristor)) {
        const int n = config_.process_node_nm;
        static std::set<std::pair<int, int>> told;
        const bool first = told.insert({static_cast<int>(config_.nvm_type), n}).second && config_.nvm_type != NVMType::FEFET && config_.nvm_type != NVMType::SOTMRAM;
        if (nvsim_cell_->memCellType == MRAM && config_.nvm_type != NVMType::SOTMRAM) {   // (1.14.41): the trend is of STT-MRAM bitcells
            const double f2_file = nvsim_cell_->area;
            const double n_lo = (n >= 14) ? 14.0 : 8.0, n_hi = (n >= 14) ? 22.0 : 14.0;
            const double a_lo = (n >= 14) ? 0.024 : 0.017, a_hi = (n >= 14) ? 0.0456 : 0.024;
            const double a_n = std::exp(std::log(a_lo) + (std::log(n / n_lo) / std::log(n_hi / n_lo)) * (std::log(a_hi) - std::log(a_lo)));
            const double k = (a_n / 0.0456) / ((n / 22.0) * (n / 22.0));
            nvsim_cell_->area = f2_file * k;
            nvsim_cell_->heightInFeatureSize = std::sqrt(nvsim_cell_->area * nvsim_cell_->aspectRatio);
            nvsim_cell_->widthInFeatureSize = std::sqrt(nvsim_cell_->area / nvsim_cell_->aspectRatio);
            if (first)
                std::cout << "[nvm] STT_MRAM cell at " << n << " nm: the cell file's " << f2_file << " F^2 scaled to the"
                             " published bitcell-area trend (22 nm 0.0456, 14 nm 0.024, 8 nm 0.017 um^2) = " << nvsim_cell_->area
                          << " F^2, x " << k << " (the trend's area ratio to 22 nm over (N / 22)^2) ("
                          << (n < 8 ? "extrapolated" : "interpolated") << ")" << std::endl;
        } else if (first) {
            std::cout << "[nvm] RERAM cell at " << n << " nm: the cell file's " << nvsim_cell_->area << " F^2, as at 22 nm:"
                         " no 1T1R bitcell area of the same family is published at 22 nm and below to scale it by (held)"
                      << std::endl;
        }
    }
    // NOTE: Don't set global cell here - do it in runNVSim() to match
    // NVSim's main() initialization order (after Technology is initialized)
}

// Process-wide cache of NVSim characterization results, keyed on the parameters
// the design-space search depends on. Avoids re-running the (~minutes-long)
// search for identical configs -- notably the timing + power paths of a single
// simulation, which build the same config twice.
namespace {
    struct NVMCacheKey {
        int nvm_type; uint64_t capacity_bytes; int process_node_nm; uint32_t word_width_bits;
        /* 1.11.52 (+ the D-series cache-key findings): TEMPERATURE
         * is a key axis now that power.temperature_k exists. It was safe to
         * omit only while every call site passed 350 K; wiring the knob into
         * the array queries makes two reachable configurations differ in it,
         * which is exactly the LSTP-served-an-HP-entry failure that put
         * device_corner in the key in 1.11.49. */
        /* 1.11.49: the DEVICE CORNER is part of the result's
         * identity. Without it, an LSTP query silently served the pre-generated
         * HP entry -- the L77 fix compiled and did nothing, and the gate
         * caught it: LSTP leakage == HP leakage exactly. */
        int device_corner;
        int temperature_k;
        /* (1.12.103): the temperature the organisation was SEARCHED at. Before
         * this, an entry at temperature_k T was a search run at T; now it is
         * the 350 K design evaluated at T, a different quantity under the same
         * temperature, so the design temperature is a key axis (and a stem
         * suffix) and a per-T-searched entry can never be served for it. */
        int design_temperature_k;
        /* 1.11.57 (latent D027): THE REST OF THE DESIGN INPUTS.
         *
         * createNVSimInput() feeds NVSim five more things that select a
         * different design point, and none of them were in the key:
         * designTarget/associativity (from is_cache), optimizationTarget (the
         * first-true precedence over the six optimize_* flags), pageSize and
         * flashBlockSize, and fileMemCell (from cell_file). The omission was
         * safe only by coincidence -- every reachable call site happens to pass
         * the same value for all five today -- so the key answered a question
         * it had not been asked the moment any of them was wired to a knob.
         * That is exactly how the 1.11.49 corner bug worked: the fix compiled,
         * did nothing, and served the pre-generated entry instead.
         *
         * opt_target is the RESOLVED target, not the raw flags, because the
         * precedence collapses many flag combinations onto one design point;
         * keying on the resolution avoids splitting the cache for
         * configurations NVSim would characterize identically. */
        int design_target;       // 0 = RAM_chip, 1 = cache
        int associativity;       // as passed to NVSim (forced to 1 for RAM_chip)
        int opt_target;          // 0 rd-lat 1 wr-lat 2 rd-eng 3 wr-eng 4 leak 5 area
        uint64_t page_size_bits;
        uint64_t block_size_bits;
        std::string cell_file;   // "" = the per-type sample cell
        std::string write_opts;  // (1.12.162): RERAM/STT_MRAM write options ("" = none)
        std::string cell_hash;   // (1.12.265): the cell file's keyed content and the calibration revision (nvsimCellHash)
        bool operator<(const NVMCacheKey& o) const {
            if (nvm_type != o.nvm_type) return nvm_type < o.nvm_type;
            if (capacity_bytes != o.capacity_bytes) return capacity_bytes < o.capacity_bytes;
            if (process_node_nm != o.process_node_nm) return process_node_nm < o.process_node_nm;
            if (temperature_k != o.temperature_k) return temperature_k < o.temperature_k;
            if (design_temperature_k != o.design_temperature_k) return design_temperature_k < o.design_temperature_k;
            if (word_width_bits != o.word_width_bits) return word_width_bits < o.word_width_bits;
            if (device_corner != o.device_corner) return device_corner < o.device_corner;
            if (design_target != o.design_target) return design_target < o.design_target;
            if (associativity != o.associativity) return associativity < o.associativity;
            if (opt_target != o.opt_target) return opt_target < o.opt_target;
            if (page_size_bits != o.page_size_bits) return page_size_bits < o.page_size_bits;
            if (block_size_bits != o.block_size_bits) return block_size_bits < o.block_size_bits;
            if (cell_file != o.cell_file) return cell_file < o.cell_file;
            if (write_opts != o.write_opts) return write_opts < o.write_opts;
            return cell_hash < o.cell_hash;
        }
    };
    /* 1.14: the accessors a fresh characterization answers from NVSim's result tree, stored with each cache entry so
     * a cache hit (disk or memory) answers them exactly as the fresh run did. Before, a hit had none of them: the
     * SET/RESET latencies, the decoder/wordline/bitline/sense-amp delays and energies were absent, and a model built
     * its inner-bank terms from the bus and IO alone, so one configuration gave two answers. */
    static const char* const kNvsimExtras[] = {"getBitlineCapacitance", "getBitlineDelay", "getBitlineEnergy", "getBitlineLength", "getBitlineResistance", "getColumnDecoderDelay", "getDecoderDelay", "getDecoderEnergy", "getDecoderLeakage", "getHeight", "getMatArea", "getPrechargeDelay", "getPrechargerEnergy", "getResetLatency", "getSenseAmpDelay", "getSenseAmpEnergy", "getSenseAmpLeakage", "getSetLatency", "getSubarrayArea", "getWidth", "getWordlineCapacitance", "getWordlineDelay", "getWordlineEnergy", "getWordlineLeakage", "getWordlineLength", "getWordlineResistance"};
    struct NVMCacheVal {
        double read_latency_s, write_latency_s, read_energy_nj,
               write_energy_nj, leakage_mw, area_mm2;
        /* 1.11.25: the sub-bank ladder. NVSim resolves subarray and mat
         * latency, and the tier model needs them -- but characterization is
         * slow, so the results are PREGENERATED and a run normally reads this
         * cache rather than NVSim. If the ladder is not in the cache it is
         * not available at all, which is why it lives here and not only in
         * the result tree. Default -1 = absent, e.g. an older cache file:
         * the tier is then reported unsourceable, never filled. */
        double mat_latency_s = -1.0;
        /* 1.11.73 (one level below the bank): the MAT is the NVM tier below
         * the bank, so its width and count must survive the cache like its
         * latency does. -1 = absent (older cache file): the tier's width and
         * count are then reported unsourceable, never filled. */
        int    mat_width_bits = -1;   // bank->mat.numDataBit
        int    mats_per_bank  = -1;   // bank->numRowMat x numColumnMat
        /* 1.11.102: the subarray geometry the architecture extractors need
         * (wordlines x bitlines per subarray / mat; the ReRAM crossbar). The
         * cache never carried it, so every cached characterization handed
         * the extractors 0: literals (512 x 256, 1024 x 1024, 256 x 256)
         * through 1.11.93, a refusal from 1.11.94. -1 = absent (older file). */
        int    subarray_rows  = -1;   // bank->mat.subarray.numRow
        int    subarray_cols  = -1;   // bank->mat.subarray.numColumn
        /* (1.12.256): one row of the mat, numColumnSubarray x subarray.numColumn -- the granularity the device
         * address map interleaves an element's data by. -1 = absent (older file): computed on load where the
         * capacity fixes the mat's subarray grid (NVSim searches 1 or 2 per side: 1 or 4 subarrays are
         * unambiguous), otherwise not sourceable. */
        int    mat_row_bits   = -1;
        /* (1.12.103): how the entry was produced when temperature_k differs from
         * design_temperature_k. 1 = the design-temperature organisation
         * evaluated at temperature_k; 0 = that organisation is infeasible at
         * temperature_k (or none was found at the design temperature) and
         * the search was run at temperature_k instead. -1 = not applicable
         * (temperature_k == design_temperature_k) or absent. */
        int    design_held    = -1;
        std::map<std::string, double> extra;   // 1.14: kNvsimExtras, by name
    };
    static std::map<NVMCacheKey, NVMCacheVal> g_nvsim_cache;

    // Persistent (on-disk, XML) NVSim characterization cache. NVSim's design-space
    // search costs minutes; each sweep cell is a separate process, so an in-memory
    // cache alone does not help across cells. We persist results to one XML file
    // per design key in the warehouse's nvsim/ directory (cache_warehouse.cpp) so the first cell
    // characterizes a config and all later cells (and the power path) reuse it.
    static std::string nvsimCacheDir() {
        // Routed through the centralized cache warehouse so --cache-dir /
        // PIMID_CACHE_DIR relocate the nvsim cache automatically (and the
        // backend subdir is mkdir -p'd for us).
        return pimid::cache::backendDir("nvsim");
    }
    /* 1.11.57 (latent D033): ONE identity string for a characterization, built
     * from the WHOLE key, used by both the cache filename and the manifest.
     *
     * The manifest key used to be assembled by hand from three fields
     * (type, capacity, node) while the filename already carried more, so two
     * genuinely different characterizations -- different width, corner,
     * temperature, optimization target -- landed on one manifest identity, and
     * a reader that dedups by (backend, key) taking the last line silently
     * dropped all but one of them. That is the same failure mode the cache key
     * itself had before 1.11.49/1.11.52/1.11.57: an entry answering a question
     * it was not asked. Two hand-maintained field lists was the root cause, so
     * there is now only one; anything added to NVMCacheKey has to be added
     * here, and the manifest cannot drift behind the cache again. */
    static std::string nvsimCacheStem(const NVMCacheKey& k) {
        std::ostringstream os;
        os << "nvm_t" << k.nvm_type
           << "_c" << k.capacity_bytes << "_n" << k.process_node_nm
           << "_w" << k.word_width_bits;
        /* 1.11.49: corner joins the FILENAME for non-HP so the pre-generated
         * HP set keeps its names (no regeneration for the default), while
         * LSTP/LOP can never collide with it. */
        if (k.device_corner != 0) os << "_dc" << k.device_corner;
        /* 1.11.52: same discipline as the corner -- the DEFAULT 350 K keeps
         * the pre-existing filenames (no regeneration of the warmed set),
         * any other temperature gets its own entry. */
        if (k.temperature_k != 350) os << "_t" << k.temperature_k;
        /* (1.12.103): the design temperature joins the name whenever it is not
         * the plain 350 K-searched-at-350 K entry, so a 350 K entry keeps its
         * name and an entry searched at its own temperature (written before
         * this change, e.g. ..._t330.xml) is never read for a held design. */
        if (k.temperature_k != k.design_temperature_k || k.design_temperature_k != 350)
            os << "_dt" << k.design_temperature_k;
        /* 1.11.57 (latent D027): the five newly-keyed inputs join the FILENAME
         * under the same rule the corner and the temperature already use --
         * only a NON-DEFAULT value appends a suffix, so every entry in the
         * pre-generated set keeps its name and nothing has to be recharacterized
         * for this fix. The defaults are the values every reachable call site
         * passes today: RAM_chip, associativity 1, read-energy-optimized, no
         * page/block size, and the per-type sample cell file. */
        if (k.design_target != 0) os << "_ca" << k.associativity;
        if (k.opt_target != 2)    os << "_o" << k.opt_target;
        if (k.page_size_bits != 0)  os << "_pg" << k.page_size_bits;
        if (k.block_size_bits != 0) os << "_bl" << k.block_size_bits;
        if (!k.cell_file.empty()) {
            // Basename only, and only characters that are safe in a filename.
            std::string base = k.cell_file.substr(k.cell_file.find_last_of('/') + 1);
            std::string safe;
            for (char c : base) {
                safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' ||
                         c == '_' || c == '.') ? c : '_';
            }
            os << "_cell" << safe;
        }
        /* (1.12.162): the write options join the name whenever a technology has them. */
        if (!k.write_opts.empty()) os << "_" << k.write_opts;
        /* (1.12.265): the cell file's content joins the name, so two cell files with one name (an edited
         * cell, another tree's cell) can never share an entry. */
        if (!k.cell_hash.empty()) os << "_h" << k.cell_hash.substr(0, 12);
        return os.str();
    }
    static std::string nvsimCachePath(const NVMCacheKey& k) {
        return nvsimCacheDir() + "/" + nvsimCacheStem(k) + ".xml";
    }
    // Minimal scalar XML reader (looks for <field>value</field>). Returns true on
    // a complete, well-formed hit.
    static bool nvsimDiskLoad(const NVMCacheKey& k, NVMCacheVal& v) {
        std::string path = nvsimCachePath(k);
        std::ifstream f(path);
        /* 1.12.5: the warehouse is the only store. From 1.11.52 to 1.12.4 a miss
         * consulted the pre-1.11.52 per-user location (~/.cache/pimid/nvsim) and
         * copied a passing entry forward (1.12.2 checked before copying). That
         * read is gone: a miss is characterized and stored in the warehouse. */
        if (!f.good()) return false;
        std::string xml((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
        const std::string& src = path;
        auto get = [&](const char* tag, double& out) -> bool {
            std::string open = std::string("<") + tag + ">";
            std::string close = std::string("</") + tag + ">";
            size_t a = xml.find(open); if (a == std::string::npos) return false;
            a += open.size();
            size_t b = xml.find(close, a); if (b == std::string::npos) return false;
            try { out = std::stod(xml.substr(a, b - a)); } catch (...) { return false; }
            return true;
        };
        /* 1.11.57 (latent D034): THE STORED RECORD IS CHECKED AGAINST THE KEY
         * THAT ASKED FOR IT.
         *
         * The XML used to carry three of the key's fields (type, capacity,
         * node) while the FILENAME carried all of them, so a cache file that
         * had been renamed, hand-copied or restored into the wrong name was
         * undetectable: the load matched on the name, the body could not
         * contradict it, and the run priced one configuration with another
         * one's characterization. cache/README.md states the opposite
         * discipline in so many words -- "The filename IS the key: every input
         * that changes the characterization must appear in it" -- which the
         * filename honoured and the contents did not.
         *
         * nvsimDiskStore now writes every key field (see below), and this is
         * the matching read side: any key field PRESENT in the file must agree
         * with the key that was asked for, or the entry is refused. Absence is
         * not a failure -- a pre-1.11.57 file simply carries fewer fields and
         * is still trusted on its filename, exactly as before -- so no warmed
         * entry has to be recharacterized for this fix. A file rewritten by
         * this version onwards is self-describing and a mismatch is loud. */
        auto agrees = [&](const char* tag, double expected) -> bool {
            double found = 0.0;
            if (!get(tag, found)) return true;        // older file: field absent
            if (found == expected) return true;
            std::cerr << "[NVSimWrapper] REFUSING cached characterization "
                      << src << ": its <" << tag << "> is " << found
                      << " but this query asks for " << expected
                      << ". The file does not describe the configuration its "
                         "name claims -- it has been renamed, copied or "
                         "restored into the wrong entry. Recharacterizing."
                      << std::endl;
            return false;
        };
        auto getStr = [&](const char* tag, std::string& out) -> bool {
            std::string open = std::string("<") + tag + ">";
            std::string close = std::string("</") + tag + ">";
            size_t a = xml.find(open); if (a == std::string::npos) return false;
            a += open.size();
            size_t b = xml.find(close, a); if (b == std::string::npos) return false;
            out = xml.substr(a, b - a);
            return true;
        };
        /* 1.11.60: THE PRODUCING VERSION IS READ, so the
         * stamp stops being a line of manifest text nobody consults.
         *
         * 1.11.57 bumped cache::kToolVersion to close its own C014, whose note
         * names the real trap precisely: "the semantic change that does NOT
         * move the filename". But the string reached exactly one place -- the
         * manifest JSON in cache_warehouse.cpp -- and no load path anywhere
         * read it, so bumping it changed nothing about which entry gets
         * served. This loader verified eleven key fields and the cell file and
         * not the version that produced them, which is the one check the trap
         * requires: a release that changes what a characterization MEANS,
         * without changing any keyed input, produces a file whose name and
         * whose eleven fields all still match.
         *
         * Absence is trusted, deliberately. Every entry in the shipped warm
         * set predates this field, and refusing them would recharacterize the
         * whole store -- minutes per cell, for entries that are not known to
         * be wrong. So the check binds forward: files written from 1.11.60
         * onwards carry their version and a mismatch refuses them. Entries
         * older than that still ride on their filename (the legacy copy-forward
         * that imported such entries on a name match is gone since 1.12.5,
         * the warehouse is the only store).
         */
        {
            std::string ver;
            if (getStr("tool_version", ver) && ver != pimid::cache::toolVersion()) {
                std::cerr << "[NVSimWrapper] REFUSING cached characterization "
                          << src << ": it was produced by PIMID " << ver
                          << " and this build's characterization semantics are "
                          << pimid::cache::toolVersion()
                          << ". The keyed inputs all match -- what changed is "
                             "what the stored numbers MEAN, which no filename "
                             "or key field can express. Recharacterizing."
                          << std::endl;
                return false;
            }
        }
        if (!agrees("nvm_type", k.nvm_type)) return false;
        if (!agrees("capacity_bytes", static_cast<double>(k.capacity_bytes))) return false;
        if (!agrees("process_node_nm", k.process_node_nm)) return false;
        if (!agrees("word_width_bits", static_cast<double>(k.word_width_bits))) return false;
        if (!agrees("device_corner", k.device_corner)) return false;
        if (!agrees("temperature_k", k.temperature_k)) return false;
        if (!agrees("design_temperature_k", k.design_temperature_k)) return false;
        if (!agrees("design_target", k.design_target)) return false;
        if (!agrees("associativity", k.associativity)) return false;
        if (!agrees("opt_target", k.opt_target)) return false;
        if (!agrees("page_size_bits", static_cast<double>(k.page_size_bits))) return false;
        if (!agrees("block_size_bits", static_cast<double>(k.block_size_bits))) return false;
        {
            std::string wo;
            if (getStr("write_opts", wo) && wo != k.write_opts) {
                std::cerr << "[NVSimWrapper] REFUSING cached characterization "
                          << src << ": its <write_opts> is \"" << wo
                          << "\" but this query asks for \"" << k.write_opts
                          << "\". Recharacterizing." << std::endl;
                return false;
            }
        }
        {
            std::string cf;
            if (getStr("cell_file", cf) && cf != k.cell_file) {
                std::cerr << "[NVSimWrapper] REFUSING cached characterization "
                          << src << ": its <cell_file> is \"" << cf
                          << "\" but this query asks for \"" << k.cell_file
                          << "\". Recharacterizing." << std::endl;
                return false;
            }
        }
        {   /* (1.12.265): the entry must come from the same cell inputs and calibration; an entry without the
             * field predates the check and is recharacterized. */
            std::string ch;
            if (!getStr("cell_hash", ch) || ch != k.cell_hash) {
                std::cerr << "[NVSimWrapper] REFUSING cached characterization "
                          << src << ": its cell hash is \"" << ch
                          << "\" but this query's cell file and calibration hash to \"" << k.cell_hash
                          << "\". Recharacterizing." << std::endl;
                return false;
            }
        }

        /* 1.11.94: THE VALUE FORMAT IS READ.
         * nvsimDiskStore used to stream the doubles at the default ostream
         * precision (6 significant digits), so a warm run priced every NVSim
         * quantity with values rounded at ~1e-6 relative while the cold run
         * that wrote them used the full-precision result (read_latency_s
         * 3.297734e-09 stored as 3.29773e-09). Entries written from 1.11.94
         * carry <value_format>g17</value_format> and 17 significant digits,
         * which round-trips every double exactly, so warm == cold.
         *
         * An entry WITHOUT the marker was written at 6 digits. It is read
         * exactly as before (the corpus' PCM/ReRAM/STT-MRAM cells
         * load such entries from the shipped cache, and recharacterizing them
         * would move their numbers) and the load says so in one line, so the
         * two formats are never mixed silently. PIMID_NVSIM_CACHE_REQUIRE_FULL=1
         * treats such an entry as a miss instead: it is recharacterized and
         * rewritten at full precision. An unknown marker is refused. */
        {
            std::string fmt;
            if (getStr("value_format", fmt)) {
                if (fmt != "g17") {
                    std::cerr << "[NVSimWrapper] REFUSING cached characterization "
                              << path << ": unknown <value_format> \"" << fmt
                              << "\". Recharacterizing." << std::endl;
                    return false;
                }
            } else {
                const char* req = getenv("PIMID_NVSIM_CACHE_REQUIRE_FULL");
                if (req && req[0] && req[0] != '0') {
                    std::cout << "[NVSimWrapper] cached characterization " << path
                              << " stores 6-significant-digit values (pre-1.11.94"
                                 " format); PIMID_NVSIM_CACHE_REQUIRE_FULL is set,"
                                 " so it is recharacterized at full precision"
                              << std::endl;
                    return false;
                }
                std::cout << "[NVSimWrapper] cached characterization " << path
                          << " stores 6-significant-digit values (pre-1.11.94"
                             " format); delete it, or set"
                             " PIMID_NVSIM_CACHE_REQUIRE_FULL=1, to recharacterize"
                             " at full precision" << std::endl;
            }
        }
        const bool core = get("read_latency_s", v.read_latency_s)
            && get("write_latency_s", v.write_latency_s)
            && get("read_energy_nj", v.read_energy_nj)
            && get("write_energy_nj", v.write_energy_nj)
            && get("leakage_mw", v.leakage_mw)
            && get("area_mm2", v.area_mm2);
        if (!core) return false;
        /* 1.11.25: the sub-bank ladder is OPTIONAL on read. A cache written
         * before this release does not carry it, and re-characterizing every
         * pregenerated cell to obtain it would cost minutes per cell. Absent
         * leaves the fields at -1 and the subarray/mat tiers are reported
         * unsourceable -- the run still works, it simply cannot price those
         * placements until the cache is regenerated. Never fabricated. */
        if (!get("mat_latency_s", v.mat_latency_s)) v.mat_latency_s = -1.0;
        { double t; v.mat_width_bits = get("mat_width_bits", t) ? static_cast<int>(t) : -1; }
        { double t; v.mats_per_bank  = get("mats_per_bank",  t) ? static_cast<int>(t) : -1; }
        { double t; v.subarray_rows  = get("subarray_rows",  t) ? static_cast<int>(t) : -1; }   // 1.11.102
        { double t; v.subarray_cols  = get("subarray_cols",  t) ? static_cast<int>(t) : -1; }
        { double t; v.mat_row_bits   = get("mat_row_bits",   t) ? static_cast<int>(t) : -1; }   // (1.12.256)
        { double t; v.design_held    = get("design_held",    t) ? static_cast<int>(t) : -1; }
        {   /* 1.14: an entry must carry every per-component value, else it is recharacterized */
            double ne = -1;
            if (!get("extras", ne) || ne < (double)(sizeof(kNvsimExtras) / sizeof(kNvsimExtras[0]))) {
                std::cout << "[NVSimWrapper] cached characterization " << path << " carries no per-component values"
                             " (written before 1.14): recharacterized" << std::endl;
                return false;
            }
            for (const char* n : kNvsimExtras) {
                double x;
                if (!get((std::string("x_") + n).c_str(), x)) return false;
                v.extra[n] = x;
            }
        }
        if (v.subarray_rows <= 0 || v.subarray_cols <= 0) {
            /* 1.11.102: an entry without the subarray geometry cannot build the
             * array architecture. Under PIMID_NVSIM_CACHE_REQUIRE_FULL it is a
             * miss (recharacterized and rewritten); otherwise it is used and the
             * extractor refuses, naming the knob. */
            const char* req = getenv("PIMID_NVSIM_CACHE_REQUIRE_FULL");
            if (req && req[0] && req[0] != '0') {
                std::cout << "[NVSimWrapper] cached characterization " << path
                          << " carries no subarray geometry (pre-1.11.102 format); PIMID_NVSIM_CACHE_REQUIRE_FULL is set,"
                             " so it is recharacterized" << std::endl;
                return false;
            }
            std::cout << "[NVSimWrapper] cached characterization " << path
                      << " carries no subarray geometry (pre-1.11.102 format); the array architecture cannot be built from it:"
                         " delete it, or set PIMID_NVSIM_CACHE_REQUIRE_FULL=1, to recharacterize" << std::endl;
        }
        return true;
    }
    static void nvsimDiskStore(const NVMCacheKey& k, const NVMCacheVal& v) {
        std::string dir = nvsimCacheDir();
        // best-effort mkdir -p of the warehouse's nvsim directory
        std::string acc;
        for (size_t i = 0; i <= dir.size(); ++i) {
            if (i == dir.size() || dir[i] == '/') {
                if (!acc.empty() && acc != "/") {
                    struct stat st; if (stat(acc.c_str(), &st) != 0) (void)mkdir(acc.c_str(), 0755);
                }
            }
            if (i < dir.size()) acc += dir[i];
        }
        std::ofstream f(nvsimCachePath(k));
        if (!f.good()) return;
        /* 1.11.57 (latent D034): EVERY KEY FIELD IS IN THE BODY NOW, not just
         * the three that happened to be in the key when this writer was
         * written. The record must let a reader reconstruct exactly which
         * inputs produced these numbers without decoding the filename -- and
         * it must let the loader above catch a file that is not what its name
         * says. Adding fields is backward-compatible in both directions: an
         * older reader ignores what it does not look for, and the newer reader
         * treats an absent field as "not stated" rather than as a mismatch. */
        /* 1.11.60: the producing version is part of the
         * record now. cache::kToolVersion existed since 1.11.52 and moved at
         * 1.11.57 to close a finding about staleness, but it was written only
         * into the manifest and read by nothing, so it could not refuse a
         * single entry. Written here, it is checked by nvsimDiskLoad(). */
        /* 1.11.94: 17 significant digits
         * round-trip every IEEE double through std::stod exactly, so a warm
         * run reads back the very values the cold run computed. The marker
         * tells nvsimDiskLoad which format it is reading. */
        f << std::setprecision(17);
        f << "<nvsim_characterization>\n"
          << "  <tool_version>" << pimid::cache::toolVersion() << "</tool_version>\n"
          << "  <value_format>g17</value_format>\n"
          << "  <nvm_type>" << k.nvm_type << "</nvm_type>\n"
          << "  <capacity_bytes>" << k.capacity_bytes << "</capacity_bytes>\n"
          << "  <process_node_nm>" << k.process_node_nm << "</process_node_nm>\n"
          << "  <word_width_bits>" << k.word_width_bits << "</word_width_bits>\n"
          << "  <device_corner>" << k.device_corner << "</device_corner>\n"
          << "  <temperature_k>" << k.temperature_k << "</temperature_k>\n"
          << "  <design_temperature_k>" << k.design_temperature_k << "</design_temperature_k>\n"
          << "  <design_target>" << k.design_target << "</design_target>\n"
          << "  <associativity>" << k.associativity << "</associativity>\n"
          << "  <opt_target>" << k.opt_target << "</opt_target>\n"
          << "  <page_size_bits>" << k.page_size_bits << "</page_size_bits>\n"
          << "  <block_size_bits>" << k.block_size_bits << "</block_size_bits>\n"
          << "  <cell_file>" << k.cell_file << "</cell_file>\n"
          << "  <write_opts>" << k.write_opts << "</write_opts>\n"
          << "  <cell_hash>" << k.cell_hash << "</cell_hash>\n"
          << "  <read_latency_s>" << v.read_latency_s << "</read_latency_s>\n"
          << "  <write_latency_s>" << v.write_latency_s << "</write_latency_s>\n"
          << "  <read_energy_nj>" << v.read_energy_nj << "</read_energy_nj>\n"
          << "  <write_energy_nj>" << v.write_energy_nj << "</write_energy_nj>\n"
          << "  <leakage_mw>" << v.leakage_mw << "</leakage_mw>\n"
          << "  <area_mm2>" << v.area_mm2 << "</area_mm2>\n"
          << "  <mat_latency_s>" << v.mat_latency_s << "</mat_latency_s>\n"
          << "  <mat_width_bits>" << v.mat_width_bits << "</mat_width_bits>\n"
          << "  <mats_per_bank>" << v.mats_per_bank << "</mats_per_bank>\n"
          << "  <subarray_rows>" << v.subarray_rows << "</subarray_rows>\n"   // 1.11.102
          << "  <subarray_cols>" << v.subarray_cols << "</subarray_cols>\n"
          << "  <mat_row_bits>" << v.mat_row_bits << "</mat_row_bits>\n"   // (1.12.256)
          << "  <design_held>" << v.design_held << "</design_held>\n"
          << "  <extras>" << v.extra.size() << "</extras>\n";   // 1.14
        for (const auto& kv : v.extra) f << "  <x_" << kv.first << ">" << kv.second << "</x_" << kv.first << ">\n";
        f << "</nvsim_characterization>\n";
    }
}

/* (1.12.265): a characterization's identity includes WHAT the cell file says, not only its name. The hash runs
 * over the file's key lines (those NVSim reads: leading '-', trailing blanks dropped), so an edited cell file,
 * or another tree's cell file under the same name, gets its own entry; comments do not change it. The
 * calibration revision joins it: bump kNvsimCalibrationRev whenever the NVSim characterization code changes
 * what a cell's numbers produce. FNV-1a, 64 bit. */
static const char* kNvsimCalibrationRev = "3";   // 1.14: per-component values stored (and the device tables below); 3 (1.14.44): the load of the column-select lines
/* (1.12.299): extra = what the run changed in the cell after reading it ("" = nothing: the hash exactly as before). */
static std::string nvsimCellHash(const std::string& path, const std::string& extra = "", int node_nm = 0) {
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&h](const std::string& s) {
        for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
        h ^= static_cast<unsigned char>('\n'); h *= 1099511628211ULL;
    };
    mix(std::string("rev ") + kNvsimCalibrationRev);
    {   /* 1.14.9: the device tables and FinFET fin pitch the run reads (simulation.device_tables,
         * simulation.fin_pitch). Keeping "tables ptm" alone for fin_pitch=ptm preserves rev-2 entries written
         * before fin_pitch was split out (those entries used the card's fin pitch), while drawn hashes
         * separately so drawn and ptm never share an entry. */
        const char* t = getenv("PIMID_DEVICE_TABLES");
        const bool itrs = t && !strcmp(t, "itrs");
        mix(std::string("tables ") + (itrs ? "itrs" : "ptm"));
        if (!itrs && !pimidFinPitchPtm()) mix("fin_pitch drawn");
        /* 1.14.13: below 22 nm the default tables draw the wire from the node's own row, not the 22 nm
         * geometry; those entries get their own key. Every other key is unchanged. */
        if (!itrs && node_nm > 0 && node_nm < 22) mix("wire rows below 22 nm");
    }
    if (!extra.empty()) mix(extra);
    std::ifstream f(path);
    if (!f.good()) {
        mix("no cell file");
    } else {
        std::string line;
        while (std::getline(f, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
            if (!line.empty() && line[0] == '-') mix(line);
        }
    }
    std::ostringstream os;
    os << std::hex << std::setw(16) << std::setfill('0') << h;
    return os.str();
}

void NVSimWrapper::runNVSim() {
    // Cache short-circuit: if this exact (type, capacity, node) was characterized
    // before, reuse the scalar outputs and skip the expensive design-space search.
    /* 1.11.57 (latent D027): resolve the optimization target with EXACTLY the
     * precedence createNVSimInput() uses, so the key records the design point
     * NVSim will actually search for rather than the flag soup that selects
     * it. Keep the two in step if that precedence ever changes. */
    const int opt_target = config_.optimize_read_latency  ? 0
                         : config_.optimize_write_latency ? 1
                         : config_.optimize_read_energy   ? 2
                         : config_.optimize_write_energy  ? 3
                         : config_.optimize_leakage       ? 4
                         : config_.optimize_area          ? 5
                                                          : 2;  // default branch
    NVMCacheKey key{ (int)config_.nvm_type, config_.capacity_bytes,
                     config_.process_node_nm, config_.word_width_bits,
                     config_.device_corner,          // 1.11.49
                     config_.temperature_k,          // 1.11.52 (D055)
                     config_.design_temperature_k,   // (1.12.103)
                     config_.is_cache ? 1 : 0,       // 1.11.57 (D027)
                     config_.is_cache ? config_.associativity : 1,
                     opt_target,
                     config_.page_size_bits,
                     config_.block_size_bits,
                     config_.cell_file,
                     writeOptionsKey(),
                     nvsimCellHash(
#ifdef NVSIM_DATA_DIR
                         std::string(NVSIM_DATA_DIR) + "/" +
#endif
                         getCellFileName(),
                         (nvsim_cell_ && nvsim_cell_->memCellType == MRAM && config_.nvm_type != NVMType::SOTMRAM && config_.process_node_nm >= 7 &&
                          config_.process_node_nm < 22) ? std::string("stt cell area on the published bitcell trend")
                                                        : std::string(),
                         config_.process_node_nm) };   // (1.12.265): the cell file's content; (1.12.299): its area; (1.14.13): the wire row
    // Reads (both the in-memory map and the on-disk XML) are skipped unless the
    // warehouse mode permits reading -- OFF/WO must truly recompute.
    if (pimid::cache::readEnabled()) {
        // 1) In-memory cache (same process, e.g. timing + power paths).
        auto it = g_nvsim_cache.find(key);
        NVMCacheVal v;
        bool hit = false;
        if (it != g_nvsim_cache.end()) { v = it->second; hit = true; }
        // 2) On-disk XML cache (across sweep processes). Promote into memory.
        else if (nvsimDiskLoad(key, v)) { g_nvsim_cache[key] = v; hit = true;
            std::cout << "[NVSimWrapper] Loaded NVSim characterization from disk cache "
                      << nvsimCachePath(key) << std::endl;
        }
        if (hit) {
            cached_ = true;
            cached_extra_ = v.extra;   // 1.14
            cached_read_latency_s_  = v.read_latency_s;
            cached_write_latency_s_ = v.write_latency_s;
            cached_mat_latency_s_ = v.mat_latency_s;
            cached_mat_width_bits_ = v.mat_width_bits;     // 1.11.73
            cached_mats_per_bank_  = v.mats_per_bank;
            cached_subarray_rows_  = v.subarray_rows;      // 1.11.102
            cached_subarray_cols_  = v.subarray_cols;
            cached_mat_row_bits_   = v.mat_row_bits;       // (1.12.256)
            if (cached_mat_row_bits_ <= 0 && v.mats_per_bank > 0 && v.subarray_rows > 0 && v.subarray_cols > 0) {
                /* an entry written before the field: the capacity fixes the mat's subarray grid when it
                 * holds 1 (1 x 1) or 4 (2 x 2) subarrays; 2 is ambiguous (1 x 2 or 2 x 1) and stays unsourced */
                const uint64_t per = (uint64_t)v.mats_per_bank * (uint64_t)v.subarray_rows * (uint64_t)v.subarray_cols;
                const uint64_t bits = (uint64_t)key.capacity_bytes * 8ull;
                if (per > 0 && bits % per == 0) {
                    const uint64_t s = bits / per;
                    if (s == 1) cached_mat_row_bits_ = v.subarray_cols;
                    else if (s == 4) cached_mat_row_bits_ = 2 * v.subarray_cols;
                }
            }
            if (config_.temperature_k != config_.design_temperature_k)   // (1.12.103)
                std::cout << "[NVSimWrapper] cached characterization: "
                          << (v.design_held == 1 ? "array organisation searched at the design temperature "
                                                 : "array organisation searched at the run temperature (not the design temperature ")
                          << config_.design_temperature_k << " K"
                          << (v.design_held == 1 ? "" : ")") << ", evaluated at "
                          << config_.temperature_k << " K" << std::endl;
            cached_read_energy_nj_  = v.read_energy_nj;
            cached_write_energy_nj_ = v.write_energy_nj;
            cached_leakage_mw_      = v.leakage_mw;
            cached_area_mm2_        = v.area_mm2;
            valid_ = true;
            std::cout << "[NVSimWrapper] Reusing cached NVSim characterization "
                      << "(type=" << (int)config_.nvm_type
                      << ", " << ((config_.capacity_bytes % (1024*1024) == 0)
                                  ? std::to_string(config_.capacity_bytes / (1024*1024)) + "MB"
                                  : (config_.capacity_bytes % 1024 == 0)
                                    ? std::to_string(config_.capacity_bytes / 1024) + "KB"
                                    : std::to_string(config_.capacity_bytes) + "B")   // (1.12.239): exact unit
                      << ", "
                      << config_.process_node_nm << "nm)" << std::endl;
            return;
        }
    }
    try {
        std::cout << "[NVSimWrapper] Running NVSim analysis..." << std::endl;

        // Set global pointers in the same order as NVSim's main():
        // 1. inputParameter  2. tech  3. cell  4. localWire/globalWire

        inputParameter = nvsim_input_;

        // Set search bounds (equivalent to RESTORE_SEARCH_SIZE macro)
        RESTORE_SEARCH_SIZE;

        // Initialize global Technology object
        if (tech == nullptr) {
            tech = new Technology();
        }
        /* (1.12.299): below NVSim's finest device table (7-21 nm) the 22 nm branch is read, its per-micrometre
         * device parameters held, and the feature size set to the node's geometric scale (since 1.14 F_geo,
         * pimid_node.h; before, the node itself), so every geometry NVSim draws from it (cells in F^2,
         * transistor widths, the wire pitches) is at that scale, as CACTI does there; featureSizeInNano keeps
         * the node's label. NVSim initialised nothing below 22 nm. No interpolation follows: there is no
         * second table. */
        int pn = nvsim_input_->processNode;
        nvsim::pimid_tech_hook = pimidNvsimTechHook;   // 1.14.9
        nvsim::pimid_wire_hook = pimidWireHook;        // 1.14.13
        const char* dtab = std::getenv("PIMID_DEVICE_TABLES");
        const bool ptm_tables = !(dtab && !std::strcmp(dtab, "itrs")) && pn >= 7 && pn <= 90;
        const bool below_tables = !ptm_tables && (pn > 0 && pn < 22);
        if (ptm_tables) {   // the hook reads the tables at the node itself (blended between two), no interpolation below
            tech->Initialize(pn, nvsim_input_->deviceRoadmap);
            if (pn < 22) tech->featureSize = pimid_geo_nm(pn) * 1e-9;   // the label stays featureSizeInNano
        } else if (below_tables) {
            tech->Initialize(22, nvsim_input_->deviceRoadmap);
            tech->featureSizeInNano = pn;
            tech->featureSize = pimid_geo_nm(pn) * 1e-9;
        } else {
            tech->Initialize(nvsim_input_->processNode, nvsim_input_->deviceRoadmap);
        }

        // Technology interpolation for intermediate nodes (matching NVSim main.cpp:97-123)
        Technology techHigh;
        double alpha = 0;
        if (pn > 200) {
            // No interpolation for > 200nm
        } else if (pn > 120) {
            techHigh.Initialize(200, nvsim_input_->deviceRoadmap);
            alpha = (pn - 120.0) / 60;
        } else if (pn > 90) {
            techHigh.Initialize(120, nvsim_input_->deviceRoadmap);
            alpha = (pn - 90.0) / 30;
        } else if (pn > 65) {
            techHigh.Initialize(90, nvsim_input_->deviceRoadmap);
            alpha = (pn - 65.0) / 25;
        } else if (pn > 45) {
            techHigh.Initialize(65, nvsim_input_->deviceRoadmap);
            alpha = (pn - 45.0) / 20;
        } else if (pn >= 32) {
            techHigh.Initialize(45, nvsim_input_->deviceRoadmap);
            alpha = (pn - 32.0) / 13;
        } else if (pn >= 22) {
            techHigh.Initialize(32, nvsim_input_->deviceRoadmap);
            alpha = (pn - 22.0) / 10;
        }
        if (!below_tables && !ptm_tables) tech->InterpolateWith(techHigh, alpha);

        // Set global cell pointer
        cell = nvsim_cell_;

        // Initialize global Wire objects
        if (localWire == nullptr) {
            localWire = new Wire();
        }
        if (globalWire == nullptr) {
            globalWire = new Wire();
        }

        // Now safe to create Result - all global dependencies are initialized
        nvsim_result_ = new Result();

        // --- BIGFOR design-space search (replicating NVSim main.cpp:286-302) ---
        long long capacity = (long long)nvsim_input_->capacity * 8;  // bytes -> bits
        long blockSize = nvsim_input_->wordWidth;
        int associativity = nvsim_input_->associativity;

        // Adjust block size for SLC NAND or DRAM memory chip
        if (nvsim_input_->designTarget == RAM_chip &&
            (cell->memCellType == SLCNAND || cell->memCellType == DRAM)) {
            blockSize = nvsim_input_->pageSize;
            associativity = 1;
        }

        /* (1.12.103): ONE ORGANISATION, ITS TEMPERATURE MOVES.
         *
         * NVSim's search optimises the organisation for the temperature it is
         * given: currentOn/currentOff at that temperature size the drivers
         * and decide feasibility (SubArray.cpp: Ion/Ioff against the bitline
         * leakage tolerance), so a search per run temperature returned a
         * different bank at each one -- measured on the PCM BANK gemv cell,
         * device leakage 33.3 / 11.8 / 18.9 mW at 300 / 330 / 350 K, i.e. not
         * monotone. A fabricated chip has one organisation. The search now
         * runs at design_temperature_k (350 K, the temperature every
         * characterisation used before 1.11.52), and the organisation it
         * chooses -- mat and subarray partition, active mats/subarrays, sense-
         * amp and output mux degrees, rows per set, buffer design level, local
         * and global wire type / repeater / swing -- is evaluated at
         * temperature_k exactly as NVSim's own wire-refinement pass evaluates a
         * fixed organisation (TRY_AND_UPDATE in macros.h). That evaluation
         * recomputes everything NVSim derives from temperature for that
         * organisation: transistor on-resistance and driver sizing, gate and
         * subthreshold leakage, wire resistance. A run at the design
         * temperature takes the unchanged single-search path below. */
        const int run_t = config_.temperature_k;
        const int design_t = config_.design_temperature_k;
        const bool hold_design = (run_t != design_t);

        auto searchAt = [&](int tk, Result* best, const Result* wires = nullptr) -> long long {   // (1.14.44): wires: search with that result's wires
            nvsim_input_->temperature = tk;
            // Declare loop variables used by BIGFOR macro
            int numRowMat, numColumnMat, numActiveMatPerRow, numActiveMatPerColumn;
            int numRowSubarray, numColumnSubarray, numActiveSubarrayPerRow, numActiveSubarrayPerColumn;
            int muxSenseAmp, muxOutputLev1, muxOutputLev2, numRowPerSet;
            int areaOptimizationLevel;
            int localWireType, globalWireType;
            int localWireRepeaterType, globalWireRepeaterType;
            int isLocalWireLowSwing, isGlobalWireLowSwing;
            for (int i = 0; i < (int)full_exploration; i++)
                best[i].optimizationTarget = (OptimizationTarget)i;
            Bank *dataBank;
            long long numSolution = 0;
            INITIAL_BASIC_WIRE;
            if (wires) {
                localWire->Initialize(nvsim_input_->processNode, wires->localWire->wireType,
                                      wires->localWire->wireRepeaterType, tk, wires->localWire->isLowSwing);
                globalWire->Initialize(nvsim_input_->processNode, wires->globalWire->wireType,
                                       wires->globalWire->wireRepeaterType, tk, wires->globalWire->isLowSwing);
            }
            BIGFOR {
                if (blockSize / (numActiveMatPerRow * numActiveMatPerColumn *
                                 numActiveSubarrayPerRow * numActiveSubarrayPerColumn) == 0) {
                    continue;  // Too aggressive partitioning
                }
                CALCULATE(dataBank, data_array);
                /* (1.14.44): balanced: a row of the mat holds at least one access, as the data placement needs to interleave rows */
                if (!dataBank->invalid && !(wires && (long)dataBank->numColumnSubarray * dataBank->mat.subarray.numColumn < blockSize)) {
                    Result tempResult;
                    numSolution++;
                    *(tempResult.bank) = *dataBank;
                    *(tempResult.localWire) = *localWire;
                    *(tempResult.globalWire) = *globalWire;
                    for (int i = 0; i < (int)full_exploration; i++)
                        best[i].compareAndUpdate(tempResult);
                }
                delete dataBank;
            }

            // Wire refinement pass (matching NVSim main.cpp:308-319)
            if (numSolution > 0) {
                Bank *trialBank;
                Result tempResult;
                REFINE_LOCAL_WIRE_FORLOOP {
                    localWire->Initialize(nvsim_input_->processNode, (WireType)localWireType,
                            (WireRepeaterType)localWireRepeaterType, nvsim_input_->temperature,
                            (bool)isLocalWireLowSwing);
                    for (int i = 0; i < (int)full_exploration; i++) {
                        LOAD_GLOBAL_WIRE(best[i]);
                        TRY_AND_UPDATE(best[i], data_array);
                    }
                }
                REFINE_GLOBAL_WIRE_FORLOOP {
                    globalWire->Initialize(nvsim_input_->processNode, (WireType)globalWireType,
                            (WireRepeaterType)globalWireRepeaterType, nvsim_input_->temperature,
                            (bool)isGlobalWireLowSwing);
                    for (int i = 0; i < (int)full_exploration; i++) {
                        LOAD_LOCAL_WIRE(best[i]);
                        TRY_AND_UPDATE(best[i], data_array);
                    }
                }
            }
            return numSolution;
        };

        /* (1.12.103): evaluate ONE given organisation at temperature tk, the
         * TRY_AND_UPDATE sequence with the organisation's own wires. Returns
         * false when NVSim marks that organisation invalid at tk. */
        auto evaluateAt = [&](int tk, const Result& design, Result& out) -> bool {
            nvsim_input_->temperature = tk;
            localWire->Initialize(nvsim_input_->processNode, design.localWire->wireType,
                                  design.localWire->wireRepeaterType, tk, design.localWire->isLowSwing);
            globalWire->Initialize(nvsim_input_->processNode, design.globalWire->wireType,
                                   design.globalWire->wireRepeaterType, tk, design.globalWire->isLowSwing);
            const Bank& d = *design.bank;
            Bank* b = (nvsim_input_->routingMode == h_tree) ? static_cast<Bank*>(new BankWithHtree())
                                                             : static_cast<Bank*>(new BankWithoutHtree());
            b->Initialize(d.numRowMat, d.numColumnMat, d.capacity, d.blockSize, d.associativity,
                          d.numRowPerSet, d.numActiveMatPerRow, d.numActiveMatPerColumn, d.muxSenseAmp,
                          nvsim_input_->internalSensing, d.muxOutputLev1, d.muxOutputLev2,
                          d.numRowSubarray, d.numColumnSubarray,
                          d.numActiveSubarrayPerRow, d.numActiveSubarrayPerColumn,
                          d.areaOptimizationLevel, data_array);
            b->CalculateArea();
            b->CalculateRC();
            b->CalculateLatencyAndPower();
            const bool ok = !b->invalid;
            if (ok) {
                *(out.bank) = *b;
                *(out.localWire) = *localWire;
                *(out.globalWire) = *globalWire;
            }
            delete b;
            return ok;
        };

        int optIdx = (int)nvsim_input_->optimizationTarget;
        if (optIdx >= (int)full_exploration) optIdx = (int)read_latency_optimized;

        // Best results array (one per optimization target)
        Result bestDataResults[(int)full_exploration];
        Result heldResult;                       // (1.12.103) the design at run_t
        std::unique_ptr<Result[]> runSearch;     // (1.12.103) fallback search at run_t
        const Result* chosen = nullptr;
        int design_held = -1;                    // see NVMCacheVal::design_held
        int design_reproduced = -1;              // 1/0: the design re-evaluated at design_t matches the search

        // Suppress NVSim output during search
        std::streambuf* orig_cout = std::cout.rdbuf();
        std::streambuf* orig_cerr = std::cerr.rdbuf();
        std::ostringstream suppress;
        std::cout.rdbuf(suppress.rdbuf());
        std::cerr.rdbuf(suppress.rdbuf());

        long long numSolution = searchAt(hold_design ? design_t : run_t, bestDataResults);
        if (numSolution > 0) chosen = &bestDataResults[optIdx];
        /* (1.14.44): memory.nvm_layout: balanced. A second search, for the shortest read, with the first result's wires and with NVSim's own
         * limits set from it; the first result stays where nothing within the limits reads faster. */
        std::unique_ptr<Result[]> balancedSearch;
        auto balance = [&](int tk) {
            if (!writeOptions().layout_balanced || !chosen) return;
            const WriteOptions& o = writeOptions();
            const Bank& e = *chosen->bank;
            balancedSearch.reset(new Result[(int)full_exploration]);
            Result& r = balancedSearch[(int)read_latency_optimized];
            r.limitReadDynamicEnergy = e.readDynamicEnergy * (1 + o.layout_energy);
            r.limitLeakage = e.leakage * (1 + o.layout_leakage);
            r.limitArea = e.area * (1 + o.layout_area);
            r.limitWriteLatency = e.writeLatency;
            r.limitWriteDynamicEnergy = e.writeDynamicEnergy * (1 + o.layout_write_energy);
            if (searchAt(tk, balancedSearch.get(), chosen) > 0 && r.bank->readLatency < e.readLatency) chosen = &r;
        };
        balance(hold_design ? design_t : run_t);
        if (hold_design) {
            design_held = 0;
            if (chosen) {
                /* Self-check: the fixed-organisation evaluation must reproduce
                 * the searched result at the design temperature, or it is not
                 * evaluating the same design. Bitwise, every priced field. */
                Result check;
                const Bank& s = *chosen->bank;
                design_reproduced = (evaluateAt(design_t, *chosen, check)
                    && check.bank->readLatency == s.readLatency
                    && check.bank->writeLatency == s.writeLatency
                    && check.bank->readDynamicEnergy == s.readDynamicEnergy
                    && check.bank->writeDynamicEnergy == s.writeDynamicEnergy
                    && check.bank->leakage == s.leakage
                    && check.bank->area == s.area
                    && check.bank->mat.readLatency == s.mat.readLatency) ? 1 : 0;
                if (evaluateAt(run_t, *chosen, heldResult)) {
                    design_held = 1;
                    chosen = &heldResult;
                }
            }
            if (design_held == 0) {
                /* The design-temperature organisation is infeasible at run_t
                 * (or the search at design_t found none): say so and search at
                 * run_t, the pre-(1.12.103) behaviour, rather than price nothing. */
                runSearch.reset(new Result[(int)full_exploration]);
                numSolution = searchAt(run_t, runSearch.get());
                chosen = (numSolution > 0) ? &runSearch[optIdx] : nullptr;
                balance(run_t);   // (1.14.44)
            }
            nvsim_input_->temperature = run_t;
        }

        // Restore stdout/stderr
        std::cout.rdbuf(orig_cout);
        std::cerr.rdbuf(orig_cerr);

        if (hold_design) {
            if (design_held == 1)
                std::cout << "[NVSimWrapper] array organisation searched at the design temperature "
                          << design_t << " K and evaluated at the run temperature " << run_t << " K"
                          << " (design re-evaluated at " << design_t << " K reproduces the search: "
                          << (design_reproduced == 1 ? "yes" : "NO") << ")" << std::endl;
            else
                std::cout << "[NVSimWrapper] WARNING: "
                          << (design_reproduced < 0 ? "NVSim found no array organisation at the design temperature "
                                                    : "the array organisation searched at the design temperature ")
                          << design_t << " K"
                          << (design_reproduced < 0 ? "" : " is infeasible in NVSim at the run temperature")
                          << "; the organisation is searched at the run temperature " << run_t
                          << " K instead, so this run prices a different design from the "
                          << design_t << " K one" << std::endl;
            if (design_reproduced == 0)
                std::cerr << "[NVSimWrapper] WARNING: re-evaluating the searched organisation at "
                          << design_t << " K does not reproduce the search result bitwise" << std::endl;
        }

        // Store the result matching the user's optimization target
        if (numSolution > 0 && chosen) {
            *(nvsim_result_->bank) = *(chosen->bank);
            *(nvsim_result_->localWire) = *(chosen->localWire);
            *(nvsim_result_->globalWire) = *(chosen->globalWire);
            valid_ = true;
            std::cout << "[NVSimWrapper] NVSim found " << numSolution << " valid design points" << std::endl;
            // Populate both caches so identical future configs (the power path of
            // this run, and every other sweep process) skip the expensive search.
            /* 1.11.25: capture the sub-bank ladder too. This is the ONLY
             * moment it is available -- characterization is slow and every
             * later run reads the cache, so a field not stored here does not
             * exist for the corpus. Read from the result tree directly (the
             * accessors would consult the not-yet-populated cache members). */
            NVMCacheVal v{ getReadLatency(), getWriteLatency(),
                           getReadDynamicEnergy(), getWriteDynamicEnergy(),
                           getLeakagePower(), getArea() };
            v.design_held = design_held;   // (1.12.103)
            {   /* 1.14: every per-component accessor, from the result tree (cached_ is false here) */
                static double (NVSimWrapper::* const fns[])() const = {&NVSimWrapper::getBitlineCapacitance, &NVSimWrapper::getBitlineDelay, &NVSimWrapper::getBitlineEnergy, &NVSimWrapper::getBitlineLength, &NVSimWrapper::getBitlineResistance, &NVSimWrapper::getColumnDecoderDelay, &NVSimWrapper::getDecoderDelay, &NVSimWrapper::getDecoderEnergy, &NVSimWrapper::getDecoderLeakage, &NVSimWrapper::getHeight, &NVSimWrapper::getMatArea, &NVSimWrapper::getPrechargeDelay, &NVSimWrapper::getPrechargerEnergy, &NVSimWrapper::getResetLatency, &NVSimWrapper::getSenseAmpDelay, &NVSimWrapper::getSenseAmpEnergy, &NVSimWrapper::getSenseAmpLeakage, &NVSimWrapper::getSetLatency, &NVSimWrapper::getSubarrayArea, &NVSimWrapper::getWidth, &NVSimWrapper::getWordlineCapacitance, &NVSimWrapper::getWordlineDelay, &NVSimWrapper::getWordlineEnergy, &NVSimWrapper::getWordlineLeakage, &NVSimWrapper::getWordlineLength, &NVSimWrapper::getWordlineResistance};
                static_assert(sizeof(fns) / sizeof(fns[0]) == sizeof(kNvsimExtras) / sizeof(kNvsimExtras[0]), "kNvsimExtras");
                for (size_t i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) v.extra[kNvsimExtras[i]] = (this->*fns[i])();
            }
            if (nvsim_result_ && nvsim_result_->bank) {
                const double mat = nvsim_result_->bank->mat.readLatency;
                v.mat_latency_s      = (mat > 0.0) ? mat : -1.0;
                // 1.11.73: the mat's width and the bank's mat count, from NVSim.
                const long mw = nvsim_result_->bank->mat.numDataBit;
                const int  mm = nvsim_result_->bank->numRowMat * nvsim_result_->bank->numColumnMat;
                v.mat_width_bits = (mw > 0) ? static_cast<int>(mw) : -1;
                v.mats_per_bank  = (mm > 0) ? mm : -1;
                const long sr = nvsim_result_->bank->mat.subarray.numRow;      // 1.11.102
                const long sc = nvsim_result_->bank->mat.subarray.numColumn;
                v.subarray_rows = (sr > 0) ? static_cast<int>(sr) : -1;
                v.subarray_cols = (sc > 0) ? static_cast<int>(sc) : -1;
                const long ncs = nvsim_result_->bank->numColumnSubarray;      // (1.12.256)
                v.mat_row_bits  = (sc > 0 && ncs > 0) ? static_cast<int>(sc * ncs) : -1;
            }
            // Persist only when the warehouse mode permits writing (RW/WO).
            // The in-memory map is process-local but gated too for consistency.
            if (pimid::cache::writeEnabled()) {
                g_nvsim_cache[key] = v;
                nvsimDiskStore(key, v);
            }
            // Record a manifest entry for this fresh characterization. This is a
            // no-op when writes are disabled, so it's safe to call unconditionally.
            {
                /* 1.11.57 (latent D033): the manifest identity IS the cache
                 * file stem now -- literally the same string, so the record
                 * names the exact file on disk it describes and can never
                 * again be coarser than the key that produced it. The key was
                 * "t<type>_c<cap>_n<node>", which merged every width, corner,
                 * temperature, design target and optimization target into one
                 * provenance row. The stem keeps the tree's suffix rule (a
                 * suffix appears only for a non-default value), so a
                 * default-configuration row reads almost as it did before,
                 * gaining only the "nvm_" prefix and the width that was always
                 * in the filename. params carries every key field spelled out,
                 * so a provenance audit does not have to parse the stem. */
                std::ostringstream keyss, paramss, valss;
                keyss << nvsimCacheStem(key);
                paramss << "\"nvm_type\":" << key.nvm_type
                        << ",\"capacity_bytes\":" << key.capacity_bytes
                        << ",\"process_node_nm\":" << key.process_node_nm
                        << ",\"word_width_bits\":" << key.word_width_bits
                        << ",\"device_corner\":" << key.device_corner
                        << ",\"temperature_k\":" << key.temperature_k
                        << ",\"design_temperature_k\":" << key.design_temperature_k
                        << ",\"design_target\":" << key.design_target
                        << ",\"associativity\":" << key.associativity
                        << ",\"opt_target\":" << key.opt_target
                        << ",\"page_size_bits\":" << key.page_size_bits
                        << ",\"block_size_bits\":" << key.block_size_bits
                        << ",\"cell_file\":\"" << key.cell_file << "\""
                        << ",\"write_opts\":\"" << key.write_opts << "\""
                        << ",\"cell_hash\":\"" << key.cell_hash << "\"";
                valss << "\"read_latency_s\":" << v.read_latency_s
                      << ",\"write_latency_s\":" << v.write_latency_s
                      << ",\"read_energy_nj\":" << v.read_energy_nj
                      << ",\"write_energy_nj\":" << v.write_energy_nj
                      << ",\"leakage_mw\":" << v.leakage_mw
                      << ",\"area_mm2\":" << v.area_mm2;
                pimid::cache::recordManifest("nvsim", keyss.str(),
                                             paramss.str(), valss.str());
            }
        } else {
            valid_ = false;
            error_message_ = "NVSim found no valid design points for the given configuration";
            std::cerr << "[NVSimWrapper] " << error_message_ << std::endl;
            /* 1.11.52 (found by the corner cache-warming sweep): say WHICH
             * input has no feasible design instead of leaving a bare "no
             * valid design points" for the caller to guess at. MEASURED at
             * 22 nm, 64 KB, widths 512 and 64: PCM characterizes at HP and
             * returns ZERO design points at BOTH low-power corners (4/4
             * failures), while STT-MRAM and ReRAM succeed at all three.
             * That is the expected direction physically -- a PCM RESET
             * needs a high drive current that low-power periphery devices
             * cannot supply -- but the measurement is per (type, corner,
             * node, capacity, width), so this reports the correlation and
             * does not assert it as a law. */
            if (config_.device_corner != 0) {
                std::cerr << "[NVSimWrapper]   the requested DEVICE CORNER is "
                          << (config_.device_corner == 1 ? "LSTP" : "LOP")
                          << ": no array organisation in NVSim's search space "
                             "meets the cell's drive requirement with "
                             "low-power periphery devices. Measured 2026-08-17 "
                             "at 22 nm / 64 KB: PCM fails at LSTP and LOP "
                             "(both widths); STT-MRAM and ReRAM succeed at all "
                             "corners. Use the HP corner for this technology, "
                             "or a technology whose write current the corner "
                             "can drive." << std::endl;
            }
            /* 1.11.56 (D032): THROW. Every query returns 0.0 when !valid_,
             * so a swallowed failure here does not surface as an error --
             * it surfaces as an NVM array of 0.000 nJ read, 0.000 nJ write,
             * 0.000 mW leakage and 0.000 mm^2, which is a fabricated number
             * wearing a real number's units. Callers that can degrade
             * (the model classes, the area query) already catch and say so;
             * the ones that cannot must not be handed a zero. */
            throw std::runtime_error(error_message_);
        }

    } catch (const std::exception& e) {
        if (valid_) {   // not our own no-design-points throw, which already reported
            valid_ = false;
            error_message_ = std::string("NVSim execution failed: ") + e.what();
            std::cerr << "[NVSimWrapper] " << error_message_ << std::endl;
        }
        throw;   // 1.11.56 (D032): see above -- a swallowed failure reads as zeros
    }
}

//=============================================================================
// Query functions
//=============================================================================

double NVSimWrapper::getReadLatency() const {
    if (cached_) return cached_read_latency_s_;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->readLatency;  // seconds
}

double NVSimWrapper::getWriteLatency() const {
    if (cached_) return cached_write_latency_s_;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->writeLatency;  // seconds
}
/* 1.11.23: the SET/RESET split, read from NVSim's own bank result rather than
 * asserted as a fraction of the write latency. */
/* 1.11.25: real sub-bank latencies, straight from NVSim's result tree. */
double NVSimWrapper::getMatLatency() const {
    if (cached_) return cached_mat_latency_s_;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return -1.0;
    double v = nvsim_result_->bank->mat.readLatency;
    return (v > 0.0) ? v : -1.0;
}

double NVSimWrapper::getSetLatency() const {
    if (cached_) { auto it = cached_extra_.find("getSetLatency"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return -1.0;
    double v = nvsim_result_->bank->setLatency;
    return (v > 0.0) ? v : -1.0;
}

double NVSimWrapper::getResetLatency() const {
    if (cached_) { auto it = cached_extra_.find("getResetLatency"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return -1.0;
    double v = nvsim_result_->bank->resetLatency;
    return (v > 0.0) ? v : -1.0;
}


double NVSimWrapper::getReadDynamicEnergy() const {
    if (cached_) return cached_read_energy_nj_;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->readDynamicEnergy * 1e9;  // J -> nJ
}

double NVSimWrapper::getWriteDynamicEnergy() const {
    if (cached_) return cached_write_energy_nj_;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->writeDynamicEnergy * 1e9;  // J -> nJ
}

double NVSimWrapper::getLeakagePower() const {
    if (cached_) return cached_leakage_mw_;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->leakage * 1000.0;  // W -> mW
}

double NVSimWrapper::getReadEDP() const {
    return getReadDynamicEnergy() * (getReadLatency() * 1e9);  // Energy * Delay
}

double NVSimWrapper::getWriteEDP() const {
    return getWriteDynamicEnergy() * (getWriteLatency() * 1e9);  // Energy * Delay
}

double NVSimWrapper::getArea() const {
    if (cached_) return cached_area_mm2_;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->area * 1e6;  // m^2 -> mm^2
}

double NVSimWrapper::getHeight() const {
    if (cached_) { auto it = cached_extra_.find("getHeight"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->height * 1e3;  // m -> mm
}

double NVSimWrapper::getWidth() const {
    if (cached_) { auto it = cached_extra_.find("getWidth"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->width * 1e3;  // m -> mm
}

double NVSimWrapper::getCellReadLatency() const {
    if (!valid_ || !nvsim_cell_) return 0.0;
    // For NVM cells, use setPulse as "read" time (voltage/current sensing)
    return nvsim_cell_->setPulse;  // seconds
}

double NVSimWrapper::getCellWriteLatency() const {
    if (!valid_ || !nvsim_cell_) return 0.0;
    // Use resetPulse for write (typically the slower operation)
    return nvsim_cell_->resetPulse;  // seconds
}

double NVSimWrapper::getCellArea() const {
    if (!valid_ || !nvsim_cell_) return 0.0;
    // cell->area is in units of F^2 (feature size squared)
    double F = pimid_geo_nm(nvsim_cell_->processNode) * 1e-3;  // nm -> um; 1.14.8: the node's geometric scale
    return nvsim_cell_->area * F * F;  // um^2
}

uint32_t NVSimWrapper::getNumRows() const {
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0;
    // Total rows = numRowMat * numRowSubarray * subarray rows
    return nvsim_result_->bank->numRowMat *
           nvsim_result_->bank->numRowSubarray *
           nvsim_result_->bank->mat.subarray.numRow;
}

uint32_t NVSimWrapper::getNumColumns() const {
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0;
    return nvsim_result_->bank->numColumnMat *
           nvsim_result_->bank->numColumnSubarray *
           nvsim_result_->bank->mat.subarray.numColumn;
}

uint32_t NVSimWrapper::getNumBanks() const {
    return 1;  // NVSim models a single bank
}

double NVSimWrapper::getReadBandwidth() const {
    if (getReadLatency() == 0) return 0.0;
    double bytes_per_access = config_.word_width_bits / 8.0;
    return bytes_per_access / getReadLatency() / 1e9;  // GB/s
}

double NVSimWrapper::getWriteBandwidth() const {
    if (getWriteLatency() == 0) return 0.0;
    double bytes_per_access = config_.word_width_bits / 8.0;
    return bytes_per_access / getWriteLatency() / 1e9;  // GB/s
}

bool NVSimWrapper::isValid() const {
    return valid_;
}

/* 1.11.57 (latent C011): see the header. valid_ alone does not mean there is a
 * result tree -- a cache hit sets valid_ = true and leaves nvsim_result_ null,
 * and the cache is the normal path. Every per-component accessor in this file
 * needs the tree, so this is the one predicate a caller must consult before
 * attributing a component number to NVSim. */
bool NVSimWrapper::hasComponentBreakdown() const {
    /* 1.14: a cache entry carries every per-component value (kNvsimExtras), so a hit has the breakdown too */
    return valid_ && ((nvsim_result_ != nullptr && nvsim_result_->bank != nullptr) || (cached_ && !cached_extra_.empty()));
}

std::string NVSimWrapper::getErrorMessage() const {
    return error_message_;
}

//=============================================================================
// Subarray-Level Characteristics
//=============================================================================

/* 1.11.56: THE BREAKDOWN IS NVSIM'S OWN, NOT A PERCENTAGE SPLIT.
 *
 * These six accessors used to return fixed fractions of mat.readLatency
 * (0.10 / 0.20 / 0.45 / 0.15 / 0.05 / 0.05). Nothing about a particular array
 * reached them: change the cell, the node, the mux ratio or the aspect ratio
 * and every component moved in exact lockstep, because they were one number
 * scaled six ways. They also summed to 0.95, so the "breakdown" did not even
 * reproduce the total it was cut from. The extractors assign them into
 * inner_bank.row_decoder_ns / wordline_ns / bitline_read_ns / sense_amp_ns /
 * column_mux_ns, which the NVM models sum and PRINT as "Inner-bank read
 * latency" -- an invented split presented as tool output.
 *
 * NVSim resolves all of it. SubArray::CalculateLatency() composes
 *
 *   subarray.readLatency = MAX(rowDecoder.readLatency, columnDecoderLatency)
 *                        + bitlineDelay + bitlineMux.readLatency
 *                        + senseAmp.readLatency
 *                        + senseAmpMuxLev1.readLatency
 *                        + senseAmpMuxLev2.readLatency
 *
 * and Mat::CalculateLatency() adds predecoderLatency on top. The accessors
 * below read those terms directly, so the five delay components an extractor
 * sums reconstruct the array NVSim characterized instead of 95% of a single
 * scalar, and each one now responds to the array it describes.
 *
 * Two structural quirks, stated rather than papered over:
 *  - There is no separate wordline term. NVSim charges the wordline INSIDE the
 *    row decoder -- RowDecoder::capLoad is documented as "Load capacitance,
 *    i.e. wordline capacitance" -- so getWordlineDelay() returns 0 and
 *    getDecoderDelay() carries predecode + decode + wordline drive. Splitting
 *    a number NVSim never separated is what produced this finding.
 *  - columnDecoderLatency is MAX'd against the row decoder, not added, so it
 *    is not the additive column term. The additive column path is the mux data
 *    path (bitline mux + both sense-amp mux levels), which is what
 *    getColumnDecoderDelay() returns.
 *
 * All return SECONDS, and 0.0 when there is no result to read -- notably on a
 * cache hit, where the pregenerated NVSim cache carries only the top-level
 * figures. That is the pre-existing contract for these six and is unchanged.
 */
double NVSimWrapper::getDecoderDelay() const {
    if (cached_) { auto it = cached_extra_.find("getDecoderDelay"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    const auto& mat = nvsim_result_->bank->mat;
    // Predecode + row decode + wordline drive: NVSim's row-access path.
    return mat.predecoderLatency + mat.subarray.rowDecoder.readLatency;
}

double NVSimWrapper::getWordlineDelay() const {
    if (cached_) { auto it = cached_extra_.find("getWordlineDelay"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    /* Folded into the row decoder above (RowDecoder drives the wordline and
     * its capLoad IS the wordline capacitance). Reporting a separate term here
     * would double-count the same picoseconds. */
    return 0.0;
}

double NVSimWrapper::getBitlineDelay() const {
    if (cached_) { auto it = cached_extra_.find("getBitlineDelay"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->mat.subarray.bitlineDelay;
}

double NVSimWrapper::getSenseAmpDelay() const {
    if (cached_) { auto it = cached_extra_.find("getSenseAmpDelay"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->mat.subarray.senseAmp.readLatency;
}

double NVSimWrapper::getColumnDecoderDelay() const {
    if (cached_) { auto it = cached_extra_.find("getColumnDecoderDelay"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    const auto& sub = nvsim_result_->bank->mat.subarray;
    // The ADDITIVE column path: bitline mux + both sense-amp mux levels.
    return sub.bitlineMux.readLatency
         + sub.senseAmpMuxLev1.readLatency
         + sub.senseAmpMuxLev2.readLatency;
}

double NVSimWrapper::getPrechargeDelay() const {
    if (cached_) { auto it = cached_extra_.find("getPrechargeDelay"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->mat.subarray.precharger.readLatency;
}

/* 1.11.102: cache-aware, like getMatsPerBank(): the model's own wrapper
 * instance always loads the entry the first instance wrote, so the geometry
 * must survive the cache. An older entry yields -1 -> 0 and the extractor
 * refuses, naming PIMID_NVSIM_CACHE_REQUIRE_FULL. */
double NVSimWrapper::getReadHoldTime() const {   // (1.14.43)
    if (config_.nvm_type != NVMType::FERAM) return 0.0;
    if (!nvsim_cell_ || nvsim_cell_->ferroLinesMax <= 0) throw std::runtime_error("the FeRAM cell file gives no -Ferro lines: no write-back time");
    const double r = getSubarrayRows(), c = getSubarrayCols();
    if (r <= 0 || c <= 0) throw std::runtime_error("the FeRAM array's rows and columns are unknown: no write-back time");
    return (1.0 - nvsim_cell_->ferroDataShare) * nvsim_cell_->ferroCycle(r, c);
}

uint32_t NVSimWrapper::getSubarrayRows() const {
    if (cached_) return (cached_subarray_rows_ > 0) ? static_cast<uint32_t>(cached_subarray_rows_) : 0;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0;
    return nvsim_result_->bank->mat.subarray.numRow;
}

uint32_t NVSimWrapper::getSubarrayCols() const {
    if (cached_) return (cached_subarray_cols_ > 0) ? static_cast<uint32_t>(cached_subarray_cols_) : 0;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0;
    return nvsim_result_->bank->mat.subarray.numColumn;
}

/* (1.12.256): one row of the bank's mat; cache-aware like getSubarrayCols(). */
uint32_t NVSimWrapper::getMatRowBits() const {
    if (cached_) return (cached_mat_row_bits_ > 0) ? static_cast<uint32_t>(cached_mat_row_bits_) : 0;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0;
    return nvsim_result_->bank->numColumnSubarray * nvsim_result_->bank->mat.subarray.numColumn;
}

uint32_t NVSimWrapper::getSubarraysPerMat() const {
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0;
    return nvsim_result_->bank->numRowSubarray *
           nvsim_result_->bank->numColumnSubarray;
}

/* 1.11.73: cache-aware, like getMatLatency(). From the cache an older file
 * yields -1 -> 0 here, and the caller reports the count unsourceable. */
uint32_t NVSimWrapper::getMatsPerBank() const {
    if (cached_) return (cached_mats_per_bank_ > 0) ? static_cast<uint32_t>(cached_mats_per_bank_) : 0;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0;
    const int mm = nvsim_result_->bank->numRowMat * nvsim_result_->bank->numColumnMat;
    return (mm > 0) ? static_cast<uint32_t>(mm) : 0;
}
uint32_t NVSimWrapper::getMatWidthBits() const {
    if (cached_) return (cached_mat_width_bits_ > 0) ? static_cast<uint32_t>(cached_mat_width_bits_) : 0;
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0;
    const long mw = nvsim_result_->bank->mat.numDataBit;
    return (mw > 0) ? static_cast<uint32_t>(mw) : 0;
}

uint32_t NVSimWrapper::getNumSenseAmps() const {
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0;
    // SA count = subarray cols / mux ratio
    int mux = nvsim_result_->bank->muxSenseAmp;
    if (mux <= 0) mux = 1;
    return getSubarrayCols() / mux;
}

double NVSimWrapper::getWordlineLength() const {
    if (cached_) { auto it = cached_extra_.find("getWordlineLength"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    // Mat width gives the physical extent of the wordline
    return nvsim_result_->bank->mat.width;  // meters
}

double NVSimWrapper::getBitlineLength() const {
    if (cached_) { auto it = cached_extra_.find("getBitlineLength"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->mat.height;  // meters
}

/* 1.11.57 (latent D030): THE FALLBACK WIRE CONSTANTS NOW STATE THE UNIT THEY
 * ARE ACTUALLY IN.
 *
 * The audit flagged the wordline capacitance fallback as "1000x its own
 * comment", and it was -- but the disagreement is the COMMENT's, not the
 * number's, and the honest fix is therefore the comment. The lengths these
 * four multiply are METRES (getWordlineLength()/getBitlineLength() return
 * bank->mat.width/height, NVSim's own SI fields), so the coefficients are
 * per-metre and must match NVSim's Wire::capWirePerUnit / resWirePerUnit,
 * documented in external/nvsim/Wire.h:90-91 as ohm/m and F/m.
 *
 * WAS: `0.2e-9` annotated "0.2 fF/nm". 0.2 fF/nm is 2e-7 F/m -- a thousand
 * times the coefficient written beside it, and physically absurd: NVSim's own
 * CalculateWireCapacitance (external/nvsim/formula.cpp:362) is a sum of two
 * terms of order 2*PERMITTIVITY*k*(aspect ratio), i.e. some 1e-10 F/m, and
 * Wire.cpp:788 prints capWirePerUnit/1e6 under the label "F/um" for exactly
 * that reason.
 * IS: the same `0.2e-9`, annotated 0.2 fF/um (= 0.2 pF/mm), which is what
 * 0.2e-9 F/m means and the standard local-interconnect figure. The resistance
 * pair reads the same way: 10e6 ohm/m is 10 ohm/um, the right order for a
 * minimum-pitch local wire at these nodes (copper resistivity over a ~30 nm x
 * ~60 nm cross-section). No value changes; only the annotations that would
 * have led the next reader to "correct" a correct number by 1000x.
 *
 * WHY THE ERROR WAS INVISIBLE: these four fallbacks are doubly unreachable.
 * On the fresh-characterization path localWire is initialized by NVSim, so the
 * tool's own per-unit values are used and the fallback branch is dead; on the
 * normal (cached) path nvsim_result_ is null, so the length is 0.0 and the
 * product is 0 whatever the coefficient. On top of that the only consumer of
 * all four is printDetailedResults(), which has no callers. A wrong constant
 * here could not reach a printed number, let alone a reported one. */
double NVSimWrapper::getWordlineCapacitance() const {
    if (cached_) { auto it = cached_extra_.find("getWordlineCapacitance"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    // Estimate from wire model
    if (localWire && localWire->initialized)
        return getWordlineLength() * localWire->capWirePerUnit;
    // fallback: 0.2e-9 F/m = 0.2 fF/um, local wire (see the D030 note above)
    return getWordlineLength() * 0.2e-9;
}

double NVSimWrapper::getWordlineResistance() const {
    if (cached_) { auto it = cached_extra_.find("getWordlineResistance"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (localWire && localWire->initialized)
        return getWordlineLength() * localWire->resWirePerUnit;
    // fallback: 10e6 ohm/m = 10 ohm/um, local wire
    return getWordlineLength() * 10e6;
}

double NVSimWrapper::getBitlineCapacitance() const {
    if (cached_) { auto it = cached_extra_.find("getBitlineCapacitance"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (localWire && localWire->initialized)
        return getBitlineLength() * localWire->capWirePerUnit;
    // fallback: 0.3e-9 F/m = 0.3 fF/um (bitlines run denser than wordlines)
    return getBitlineLength() * 0.3e-9;
}

double NVSimWrapper::getBitlineResistance() const {
    if (cached_) { auto it = cached_extra_.find("getBitlineResistance"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (localWire && localWire->initialized)
        return getBitlineLength() * localWire->resWirePerUnit;
    // fallback: 15e6 ohm/m = 15 ohm/um
    return getBitlineLength() * 15e6;
}

/* 1.11.57 (latent D059): THE ENERGY BREAKDOWN IS NVSIM'S OWN NOW, TOO.
 *
 * These eight accessors returned fixed percentages of one mat-level scalar:
 * 10/20/40/20/10 of mat.readDynamicEnergy for the five energies and 15/25/30
 * of mat.leakage for the three leakages. That is precisely the defect D031
 * found in the six DELAY accessors, which 1.11.56 rebuilt on NVSim's own
 * terms; the energy half was left behind because its only consumers
 * (subarray_read_energy_pJ, subarray_leakage_mw) are read by nothing today.
 * A percentage split is not a breakdown: change the cell, the node or the mux
 * ratio and all five moved in exact lockstep, because they were one number
 * scaled five ways -- and they were labelled "NVSim extraction" downstream.
 *
 * NVSim resolves every one of them. SubArray::CalculatePower() composes
 *
 *   subarray.readDynamicEnergy = <array/bitline charge>
 *                              + cellReadEnergy + rowDecoder + bitlineMuxDecoder
 *                              + senseAmpMuxLev1Decoder + senseAmpMuxLev2Decoder
 *                              + precharger + bitlineMux + senseAmp
 *                              + senseAmpMuxLev1 + senseAmpMuxLev2
 *
 * (SubArray.cpp:854-856) and the leakage the same way (:872-874), each term a
 * FunctionUnit with its own readDynamicEnergy and leakage. The accessors below
 * read those terms.
 *
 * Two structural notes, same as the delay side:
 *  - There is no separate WORDLINE term. NVSim charges the wordline inside the
 *    row decoder and even overwrites rowDecoder.readDynamicEnergy with the
 *    computed wordline energy for some cell types (SubArray.cpp:789-792), so
 *    getWordlineEnergy()/getWordlineLeakage() return 0 and the decoder term
 *    carries it. Splitting a number NVSim never separated is the defect.
 *  - The BITLINE term is the only one NVSim does not keep as a named member:
 *    it is the array charge computed before the components are added in. It is
 *    recovered exactly by subtracting the named terms from the subarray total,
 *    which is NVSim's own composition run backwards, not an assertion. Clamped
 *    at 0 so an invalid design point (which sets the total to 1e41) or a NAND
 *    path cannot produce a negative energy.
 *
 * All are per SUBARRAY -- the previous percentages were of a MAT, so the
 * extractors' divide-by-subarray-count is removed alongside this. Energies in
 * nJ, leakages in mW, 0.0 when there is no result tree to read (see
 * hasComponentBreakdown -- notably every cache hit). */
double NVSimWrapper::getDecoderEnergy() const {
    if (cached_) { auto it = cached_extra_.find("getDecoderEnergy"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    // Row decode + wordline drive: NVSim folds the wordline in here.
    return nvsim_result_->bank->mat.subarray.rowDecoder.readDynamicEnergy * 1e9;
}

double NVSimWrapper::getWordlineEnergy() const {
    if (cached_) { auto it = cached_extra_.find("getWordlineEnergy"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    /* Folded into the row decoder above; reporting it separately would
     * double-count the same joules. See the block comment. */
    return 0.0;
}

double NVSimWrapper::getBitlineEnergy() const {
    if (cached_) { auto it = cached_extra_.find("getBitlineEnergy"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    const auto& sub = nvsim_result_->bank->mat.subarray;
    // NVSim's own sum, inverted: the array charge is the total less the
    // named components it accumulated on top (SubArray.cpp:854-856).
    double components = sub.cellReadEnergy
                      + sub.rowDecoder.readDynamicEnergy
                      + sub.bitlineMuxDecoder.readDynamicEnergy
                      + sub.senseAmpMuxLev1Decoder.readDynamicEnergy
                      + sub.senseAmpMuxLev2Decoder.readDynamicEnergy
                      + sub.precharger.readDynamicEnergy
                      + sub.bitlineMux.readDynamicEnergy
                      + sub.senseAmp.readDynamicEnergy
                      + sub.senseAmpMuxLev1.readDynamicEnergy
                      + sub.senseAmpMuxLev2.readDynamicEnergy;
    double bitline = sub.readDynamicEnergy - components;
    return (bitline > 0.0) ? bitline * 1e9 : 0.0;
}

double NVSimWrapper::getSenseAmpEnergy() const {
    if (cached_) { auto it = cached_extra_.find("getSenseAmpEnergy"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->mat.subarray.senseAmp.readDynamicEnergy * 1e9;
}

double NVSimWrapper::getPrechargerEnergy() const {
    if (cached_) { auto it = cached_extra_.find("getPrechargerEnergy"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->mat.subarray.precharger.readDynamicEnergy * 1e9;
}

double NVSimWrapper::getDecoderLeakage() const {
    if (cached_) { auto it = cached_extra_.find("getDecoderLeakage"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->mat.subarray.rowDecoder.leakage * 1000.0;  // W -> mW
}

double NVSimWrapper::getWordlineLeakage() const {
    if (cached_) { auto it = cached_extra_.find("getWordlineLeakage"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    // Folded into the row decoder, as with the energy and the delay.
    return 0.0;
}

double NVSimWrapper::getSenseAmpLeakage() const {
    if (cached_) { auto it = cached_extra_.find("getSenseAmpLeakage"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->mat.subarray.senseAmp.leakage * 1000.0;  // W -> mW
}

double NVSimWrapper::getSubarrayArea() const {
    if (cached_) { auto it = cached_extra_.find("getSubarrayArea"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    // Mat area / subarrays_per_mat
    double mat_area_mm2 = nvsim_result_->bank->mat.area * 1e6;  // m^2 -> mm^2
    uint32_t sa_per_mat = getSubarraysPerMat();
    return (sa_per_mat > 0) ? mat_area_mm2 / sa_per_mat : mat_area_mm2;
}

double NVSimWrapper::getMatArea() const {
    if (cached_) { auto it = cached_extra_.find("getMatArea"); if (it != cached_extra_.end()) return it->second; }   // 1.14
    if (!valid_ || !nvsim_result_ || !nvsim_result_->bank) return 0.0;
    return nvsim_result_->bank->mat.area * 1e6;  // m^2 -> mm^2
}

void NVSimWrapper::printDetailedResults() const {
    if (!valid_) {
        std::cout << "[NVSimWrapper] No valid results available" << std::endl;
        if (!error_message_.empty()) {
            std::cout << "  Error: " << error_message_ << std::endl;
        }
        return;
    }

    std::cout << "\n=== NVSim Results ===" << std::endl;
    std::cout << "Configuration:" << std::endl;
    std::cout << "  Capacity: " << (config_.capacity_bytes / 1024) << " KB" << std::endl;
    std::cout << "  Word Width: " << config_.word_width_bits << " bits" << std::endl;
    std::cout << "  Technology: " << config_.process_node_nm << " nm" << std::endl;

    std::cout << "\nTiming:" << std::endl;
    std::cout << "  Read Latency: " << (getReadLatency() * 1e9) << " ns" << std::endl;
    std::cout << "  Write Latency: " << (getWriteLatency() * 1e9) << " ns" << std::endl;

    std::cout << "\nTiming Breakdown (subarray-level):" << std::endl;
    std::cout << "  Decoder Delay: " << (getDecoderDelay() * 1e9) << " ns" << std::endl;
    std::cout << "  Wordline Delay: " << (getWordlineDelay() * 1e9) << " ns" << std::endl;
    std::cout << "  Bitline Delay: " << (getBitlineDelay() * 1e9) << " ns" << std::endl;
    std::cout << "  Sense Amp Delay: " << (getSenseAmpDelay() * 1e9) << " ns" << std::endl;
    std::cout << "  Column Decoder Delay: " << (getColumnDecoderDelay() * 1e9) << " ns" << std::endl;

    std::cout << "\nSubarray Organization:" << std::endl;
    std::cout << "  Rows per Subarray: " << getSubarrayRows() << std::endl;
    std::cout << "  Cols per Subarray: " << getSubarrayCols() << std::endl;
    std::cout << "  Subarrays per Mat: " << getSubarraysPerMat() << std::endl;
    std::cout << "  Mats per Bank: " << getMatsPerBank() << std::endl;
    std::cout << "  Sense Amplifiers: " << getNumSenseAmps() << std::endl;

    std::cout << "\nElectrical Parameters:" << std::endl;
    std::cout << "  Wordline Length: " << (getWordlineLength() * 1e6) << " um" << std::endl;
    std::cout << "  Bitline Length: " << (getBitlineLength() * 1e6) << " um" << std::endl;
    std::cout << "  Wordline Capacitance: " << (getWordlineCapacitance() * 1e15) << " fF" << std::endl;
    std::cout << "  Wordline Resistance: " << getWordlineResistance() << " Ohm" << std::endl;
    std::cout << "  Bitline Capacitance: " << (getBitlineCapacitance() * 1e15) << " fF" << std::endl;
    std::cout << "  Bitline Resistance: " << getBitlineResistance() << " Ohm" << std::endl;

    std::cout << "\nArea:" << std::endl;
    std::cout << "  Total Area: " << getArea() << " mm^2" << std::endl;
    std::cout << "  Height: " << getHeight() << " mm" << std::endl;
    std::cout << "  Width: " << getWidth() << " mm" << std::endl;
    std::cout << "  Subarray Area: " << (getSubarrayArea() * 1e6) << " um^2" << std::endl;
    std::cout << "  Mat Area: " << (getMatArea() * 1e6) << " um^2" << std::endl;

    std::cout << "\nEnergy:" << std::endl;
    std::cout << "  Read Energy: " << getReadDynamicEnergy() << " nJ" << std::endl;
    std::cout << "  Write Energy: " << getWriteDynamicEnergy() << " nJ" << std::endl;
    std::cout << "  Read EDP: " << getReadEDP() << " nJ*ns" << std::endl;
    std::cout << "  Write EDP: " << getWriteEDP() << " nJ*ns" << std::endl;

    std::cout << "\nEnergy Breakdown (subarray-level):" << std::endl;
    std::cout << "  Decoder Energy: " << getDecoderEnergy() << " nJ" << std::endl;
    std::cout << "  Wordline Energy: " << getWordlineEnergy() << " nJ" << std::endl;
    std::cout << "  Bitline Energy: " << getBitlineEnergy() << " nJ" << std::endl;
    std::cout << "  Sense Amp Energy: " << getSenseAmpEnergy() << " nJ" << std::endl;

    std::cout << "\nPower:" << std::endl;
    std::cout << "  Leakage Power: " << getLeakagePower() << " mW" << std::endl;

    std::cout << "\nLeakage Breakdown (subarray-level):" << std::endl;
    std::cout << "  Decoder Leakage: " << getDecoderLeakage() << " mW" << std::endl;
    std::cout << "  Wordline Leakage: " << getWordlineLeakage() << " mW" << std::endl;
    std::cout << "  Sense Amp Leakage: " << getSenseAmpLeakage() << " mW" << std::endl;

    std::cout << "\nBandwidth:" << std::endl;
    std::cout << "  Read Bandwidth: " << getReadBandwidth() << " GB/s" << std::endl;
    std::cout << "  Write Bandwidth: " << getWriteBandwidth() << " GB/s" << std::endl;
    std::cout << "===================\n" << std::endl;
}

#else
#error "NVSim is mandatory for PIMID. Check external/nvsim/ and CMakeLists.txt."
#endif  // HAVE_NVSIM

} // namespace pimid

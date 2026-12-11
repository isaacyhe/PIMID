/* (1.14.19) The PuM command-level model.
 *
 * One PuM operation is expanded into the command sequences of
 * pum_commands.h and issued to a per-bank scheduler. The scheduler keeps a
 * bank's reserved time, the shared tFAW token window and the tRRD spacing from
 * the part record; different banks proceed in parallel. The charge a calling
 * PE receives is the operation's completion time on this timeline, converted
 * to its own clock. Energy is the sum of the primitive prices, each from the
 * part's activate/precharge energy with the multi-row factor of [A] Sec. 7
 * p.27 (one additional wordline +22 %).
 */
#ifndef PIMID_PUM_MODEL_H
#define PIMID_PUM_MODEL_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "pum_commands.h"

class DramEpochReplay;   /* (1.14.19) the replayed Ramulator controller */

namespace pimid {

/* The params block the guest fills and the simulator reads (the same layout
 * is in external/zsim/misc/hooks/zsim_hooks.h). */
static const uint64_t kPumMagic = 0x50494D50554D3031ull;

struct PimidPumParams {
    uint64_t magic;       /* 0x50494D50554D3031 "PIMPUM01" */
    uint32_t version;     /* 1 */
    uint32_t op;
    uint64_t dst;
    uint64_t src_a;
    uint64_t src_b;
    uint64_t bytes;
    uint32_t width;
    uint32_t flags;       /* bit 0 vertical, bit 1 in-place, bit 2 no-charge */
    uint64_t imm;
    int64_t  status;      /* out: 0 or -errno */
    uint64_t cycles;      /* out: charged cycles */
    uint64_t bytes_moved; /* out: copy/transpose bytes */
};

enum PumFlags : uint32_t {
    PUM_F_VERTICAL = 1u << 0,
    PUM_F_INPLACE  = 1u << 1,
    PUM_F_NOCHARGE = 1u << 2,
    PUM_F_FORCE_COPY = 1u << 3,
    PUM_F_BROADCAST = 1u << 4
};
enum PumTfawMode : int {
    PUM_TFAW_WEIGHTED = 0,
    PUM_TFAW_PER_PRIMITIVE = 1,
    PUM_TFAW_PER_WORDLINE = 2,
    PUM_TFAW_EXEMPT = 3
};

struct PumTech {
    bool valid = false;
    double tckNs = 0.625;
    int nRAS = 0, nRP = 0, nRRD = 0, nFAW = 0;
    double aapOverheadNs = 4.0;
    uint32_t rowBytes = 1024;      /* per-device page */
    uint32_t rowStrideBytes = 1024;/* system bytes one ACT makes resident */
    uint32_t rowsPerBank = 0;
    uint32_t subarraysPerBank = 1;
    uint32_t banksPerDevice = 1;
    double actPrechargeNJ = 0.0;
    double arrayReadNJ = 0.0;
    double arrayWriteNJ = 0.0;
    double tfawK = 0.22;
    int tfawMode = PUM_TFAW_WEIGHTED;
    bool lisa = false;
    /* (1.14.19) the unit of PuM occupancy: false = the bank, true = the
     * subarray (per-subarray row-address latches). */
    bool subarrayParallel = false;
    uint32_t reservedRows = 16;
};

struct PumRequest {
    uint32_t op = 0;
    uint64_t dst = 0, srcA = 0, srcB = 0;
    uint64_t bytes = 0;
    unsigned width = 0;
    uint32_t flags = 0;
    uint32_t unit = 0;          /* placement unit of the destination */
    uint32_t bank = 0;          /* bank id within the channel */
    uint32_t channel = 0;       /* channel / pseudo-channel */
    uint32_t subarray = 0;      /* (1.14.19) subarray within the bank (trace fallback under parallel) */
    /* (1.14.19) the destination's place inside its bank, from the interface's
     * one row rule: the bank slot inside the placement unit and the row.  The
     * replay composes the primitive's address from them, so pumRowOf gives the
     * operation's row (and, under subarrays: parallel, its subarray). */
    uint32_t slot = 0;
    uint64_t row = 0;
    uint32_t srcUnit = 0;       /* the first source operand's, when it has one */
    uint32_t srcSlot = 0;
    uint64_t srcRow = 0;
    bool srcRowKnown = false;
    uint32_t srcBUnit = 0;      /* (1.14.19) the second source operand's, when it has one */
    uint32_t srcBSlot = 0;
    uint64_t srcBRow = 0;
    bool srcBRowKnown = false;
    bool localOperands = true;  /* all operands in dst's subarray (co-located) */
    bool sameBank = true;       /* (1.14.19) all operands in dst's DRAM bank */
    uint32_t subLo = 0, subHi = 0;   /* (1.14.19) inclusive subarray span across operands (first..last byte) */
    bool spanSet = false;
    uint64_t stampCycles = 0;   /* (1.14.19) ROI-relative cycle of the call on the replay's axis */
    uint64_t epoch = 0;         /* (1.14.19) the replay epoch the call belongs to */
    uint32_t core = ~0u;        /* (1.14.19) the calling core */
    uint32_t mi = ~0u;          /* (1.14.19) the calling memory interface */
    /* (1.14.19) move copy/transposition traffic through the replay: per line,
     * record an ordinary read or write and return the price charged for it (core
     * cycles).  Empty: the analytical copy charge is used (trace mode). */
    std::function<uint32_t(uint64_t addr, uint64_t bytes, bool write)> traffic;
};

struct PumResult {
    int status = 0;
    uint64_t cycles = 0;
    double ns = 0.0;
    double energy_nj = 0.0;
    uint64_t aaps = 0, aps = 0, activations = 0;
    uint64_t tfawTokens = 0;
    uint64_t tfawWaits = 0;
    double tfawWaitNs = 0.0;
    uint64_t bankWaits = 0;      /* (1.14.19) primitives that waited for their bank */
    double bankWaitNs = 0.0;
    uint64_t trrdWaits = 0, refreshWaits = 0, preWaits = 0;   /* (1.14.19) the trace path has no controller ledger */
    uint64_t copyBytes = 0;
    double copyNs = 0.0, copyNJ = 0.0;
    uint64_t primCycles = 0;      /* (1.14.19) the command list's uncontended time, core cycles */
    uint64_t trafficCycles = 0;   /* (1.14.19) the copy/transposition traffic's price, core cycles */
    uint64_t waitCycles = 0;      /* (1.14.19) the interface's measured PuM wait, core cycles */
};

class PumEngine {
  public:
    struct OpStat {
        uint64_t calls = 0, aaps = 0, aps = 0, acts = 0, tokens = 0, tfawWaits = 0, bankWaits = 0;
        uint64_t trrdWaits = 0, refreshWaits = 0, preWaits = 0;
        double ns = 0.0, energy_nj = 0.0, copyBytes = 0.0, copyNs = 0.0, bankWaitNs = 0.0;
    };
    struct Stats {
        uint64_t ops = 0, aaps = 0, aps = 0, acts = 0, tokens = 0, tfawWaits = 0, bankWaits = 0;
        uint64_t trrdWaits = 0, refreshWaits = 0, preWaits = 0;
        uint64_t copyBytes = 0, bytesMoved = 0;
        double tfawWaitNs = 0.0, energyNJ = 0.0, copyNs = 0.0, bankWaitNs = 0.0;
        std::map<uint32_t, OpStat> byOp;
    };

    void configure(const PumTech& tech) {
        std::lock_guard<std::mutex> g(mu_);
        tech_ = tech;
        configured_ = true;
    }
    bool configured() const { return configured_; }
    /* (1.14.19) the untimed fallback window: the calling thread's blocks are
     * neither charged nor counted while it is open.  The window is per thread,
     * so several PEs can run their fallback loops at once without one of them
     * hiding the others' work. */
    void emuBegin();
    void emuEnd();
    bool emuActive() const;
    const PumTech& tech() const { return tech_; }

    void registerArena(uint64_t lo, uint64_t bytes) {
        if (!bytes) return;
        std::lock_guard<std::mutex> g(mu_);
        arenas_.push_back(std::make_pair(lo, lo + bytes));
    }
    bool inArena(uint64_t addr, uint64_t bytes) const {
        std::lock_guard<std::mutex> g(mu_);
        for (const auto& r : arenas_)
            if (addr >= r.first && addr + bytes <= r.second) return true;
        return false;
    }

    /* (1.14.19) A replay pointer records the operation in the replayed
     * controller at the PE's stamp and epoch; the caller is charged the
     * uncontended command time, the copy traffic and the interface's measured
     * PuM wait, and nothing here ticks the replay.  Without one (trace mode)
     * the engine's private per-bank timeline is used and the analytic copy
     * charge is added. */
    PumResult submit(const PumRequest& req, uint64_t nowCycles, double freqMHz,
                     DramEpochReplay* replay = nullptr);

    /* The per-run table, printed once at the ROI end. */
    void printRoi();

  private:
    struct BankKey {
        uint32_t channel, bank, subarray;
        bool operator<(const BankKey& o) const {
            if (channel != o.channel) return channel < o.channel;
            if (bank != o.bank) return bank < o.bank;
            return subarray < o.subarray;
        }
    };
    struct TfawEnt { double at; double tokens; };

    mutable std::mutex mu_;
    PumTech tech_;
    bool configured_ = false;
    std::vector<std::pair<uint64_t, uint64_t>> arenas_;
    std::map<BankKey, double> bankFreeNs_;
    std::map<uint32_t, double> lastPrimNs_;          /* channel -> last primitive's start */
    std::map<uint32_t, std::vector<TfawEnt>> window_;/* channel -> tokens inside the window */
    Stats stats_;
    bool printed_ = false;

    double tfawReady(uint32_t channel, double tokens, double now);
    double copyPath(const PumRequest& req, bool& lisa, uint64_t& bytes,
                    double& ns, double& nj);
};

PumEngine& pumEngine();

/* Format and print the per-run table (no-op if no operation ran). */
void pumReportRoi();

}  // namespace pimid

#endif  // PIMID_PUM_MODEL_H

/* sys_mode.cpp -- see sys_mode.h. */
#include "sys_mode.h"

#include <yaml-cpp/yaml.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

const char* const kSysEventName[SYS_EV_N] = {
    "lock", "syscall", "sysret", "iret", "exception", "interrupt", "kernel_ret", "kernel_indirect",
    "cr3_write", "invlpg", "swapgs", "xsave", "wrmsr", "verw", "context_switch", "wake", "user_iret", "user_xsave", "user_xrstor", "user_verw",
    "kernel_call"};

namespace {

std::string paramsDir() {   // as pimid::params::paramsDir (src/params/part_records.cpp)
    const char* env = std::getenv("PIMID_PARAMS");
    if (env && env[0]) return std::string(env);
#ifdef PIMID_PARAMS_DIR
    return std::string(PIMID_PARAMS_DIR);
#else
    return std::string("params");
#endif
}

/* One record field: its place in the record, the variable that replaces it for one run, and where it goes. */
struct Field {
    const char* section;
    const char* key;
    const char* env;
    enum { BOOL, U32, U64, COST } type;   // COST (1.14.0): the word cycles (0), time (1) or split (2)
    void* dst;
};

bool parseBool(const std::string& s, bool* out) {
    if (s == "1" || s == "true") { *out = true; return true; }
    if (s == "0" || s == "false") { *out = false; return true; }
    return false;
}

bool parseU64(const std::string& s, uint64_t* out) {
    if (s.empty()) return false;
    char* e = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &e, 10);
    if (!e || *e) return false;
    *out = (uint64_t)v;
    return true;
}

bool setField(const Field& f, const std::string& v) {
    uint64_t u = 0;
    switch (f.type) {
        case Field::BOOL: return parseBool(v, (bool*)f.dst);
        case Field::U32: if (!parseU64(v, &u) || u > 0xffffffffull) return false; *(uint32_t*)f.dst = (uint32_t)u; return true;
        case Field::U64: if (!parseU64(v, &u)) return false; *(uint64_t*)f.dst = u; return true;
        case Field::COST:
            if (v == "cycles") { *(uint32_t*)f.dst = 0; return true; }
            if (v == "time") { *(uint32_t*)f.dst = 1; return true; }
            if (v == "split") { *(uint32_t*)f.dst = 2; return true; }
            return false;
    }
    return false;
}

bool pow2(uint32_t v) { return v && !(v & (v - 1)); }

}  // namespace

bool sysLoadParams(SysParams& p, std::string& error) {
    static char evEnv[SYS_EV_PRICED][48];
    std::vector<Field> fields = {
        {"run", "untimed_until_roi", "PIMID_SYS_UNTIMED_UNTIL_ROI", Field::BOOL, &p.untimedUntilRoi},
        {"run", "post_roi_wait_s", "PIMID_SYS_POST_ROI_WAIT_S", Field::U64, &p.postRoiWaitSec},
        {"run", "untimed_turn_insns", "PIMID_SYS_UNTIMED_TURN_INSNS", Field::U64, &p.untimedTurnInsns},
        {"run", "untimed_turn_run", "PIMID_SYS_UNTIMED_TURN_RUN", Field::U64, &p.untimedTurnRun},
        {"run", "untimed_turn_boot", "PIMID_SYS_UNTIMED_TURN_BOOT", Field::U64, &p.untimedTurnBoot},
        {"run", "untimed_ps_per_insn", "PIMID_SYS_UNTIMED_PS_PER_INSN", Field::U64, &p.untimedPsPerInsn},
        {"cpus", "halted_cpu_leaves_cut", "PIMID_SYS_HALTED_CPU_LEAVES_CUT", Field::BOOL, &p.haltedCpuLeavesCut},
        {"cpus", "user_code_runtime_pc", "PIMID_SYS_USER_CODE_RUNTIME_PC", Field::BOOL, &p.runtimePc},
        {"context_switch", "enabled", "PIMID_SYS_CONTEXT_SWITCH_ENABLED", Field::BOOL, &p.cswitchOn},
        {"wake", "enabled", "PIMID_SYS_WAKE_ENABLED", Field::BOOL, &p.wakeOn},
        {"wake", "cost", "PIMID_SYS_WAKE_COST", Field::COST, &p.wakeCost},   // (1.14.0)
        {"wake", "by_halt", "PIMID_SYS_WAKE_BY_HALT", Field::BOOL, &p.wakeByHalt},   // (1.14.0)
        {"tlb", "enabled", "PIMID_SYS_TLB_ENABLED", Field::BOOL, &p.tlbOn},
        {"tlb", "l1_sets", "PIMID_SYS_TLB_L1_SETS", Field::U32, &p.tlbL1Sets},
        {"tlb", "l1_ways", "PIMID_SYS_TLB_L1_WAYS", Field::U32, &p.tlbL1Ways},
        {"tlb", "l2_sets", "PIMID_SYS_TLB_L2_SETS", Field::U32, &p.tlbL2Sets},
        {"tlb", "l2_ways", "PIMID_SYS_TLB_L2_WAYS", Field::U32, &p.tlbL2Ways},
        {"tlb", "l2_hit_cycles", "PIMID_SYS_TLB_L2_HIT_CYCLES", Field::U32, &p.tlbL2HitCycles},
        {"tlb", "walk_cycles", "PIMID_SYS_TLB_WALK_CYCLES", Field::U32, &p.tlbWalkCycles},
        {"tlb", "walkers", "PIMID_SYS_TLB_WALKERS", Field::U32, &p.tlbWalkers},
        {"tlb", "read_leaf_entry", "PIMID_SYS_TLB_READ_LEAF_ENTRY", Field::BOOL, &p.tlbReadLeafEntry},
        {"tlb", "guest_page_size", "PIMID_SYS_TLB_GUEST_PAGE_SIZE", Field::BOOL, &p.tlbGuestPageSize},   // (1.14.27)
        {"rep_strings", "per_line", "PIMID_SYS_REP_PER_LINE", Field::BOOL, &p.repPerLine},
        {"rep_strings", "fills_in_flight", "PIMID_SYS_REP_FILLS_IN_FLIGHT", Field::U32, &p.repFillsInFlight},
        {"rep_strings", "pace_cycles", "PIMID_SYS_REP_PACE_CYCLES", Field::U32, &p.repPaceCycles},
        {"rep_strings", "throttle", "PIMID_SYS_REP_THROTTLE", Field::BOOL, &p.repThrottle},
    };
    for (int k = 0; k < SYS_EV_PRICED; k++) {   // PIMID_SYS_<NAME>_CYCLES, e.g. PIMID_SYS_SYSCALL_CYCLES, PIMID_SYS_USER_IRET_CYCLES
        std::string e = std::string("PIMID_SYS_") + kSysEventName[k] + "_CYCLES";
        for (char& c : e) c = (char)toupper((unsigned char)c);
        snprintf(evEnv[k], sizeof(evEnv[k]), "%s", e.c_str());
        if (k < SYS_EV_KERNEL_PRICED) fields.push_back({"event_cycles", kSysEventName[k], evEnv[k], Field::U32, &p.evCycles[k]});
        else fields.push_back({"user_instruction_cycles", kSysEventName[k] + 5, evEnv[k], Field::U32, &p.evCycles[k]});   // key without "user_"
    }

    p.file = paramsDir() + "/os/default.yaml";
    if (char* rp = realpath(p.file.c_str(), nullptr)) { p.file = rp; free(rp); }   // the report names the file read
    YAML::Node rec;
    try { rec = YAML::LoadFile(p.file); }
    catch (const std::exception& e) {
        error = "the os record " + p.file + " is not readable (" + e.what() + "); the simulator ships params/os/default.yaml, "
                "and PIMID_PARAMS names the directory that holds it";
        return false;
    }
    for (const Field& f : fields) {
        const YAML::Node s = rec[f.section];
        if (!s || !s[f.key]) { error = std::string("os record ") + p.file + ": required field " + f.section + "." + f.key + " is missing"; return false; }
        std::string v;
        try { v = s[f.key].as<std::string>(); }
        catch (const std::exception&) { error = std::string("os record ") + p.file + ": field " + f.section + "." + f.key + " is not a scalar"; return false; }
        if (f.dst == &p.untimedTurnInsns && v == "adaptive") v = "0";   // the word for 0: adaptive turns
        if (!setField(f, v)) { error = std::string("os record ") + p.file + ": field " + f.section + "." + f.key + " = '" + v + "' is not a valid value"; return false; }
    }
    p.replaced.clear();
    for (const Field& f : fields) {
        const char* e = std::getenv(f.env);
        if (!e) continue;
        if (!setField(f, (f.dst == &p.untimedTurnInsns && std::string(e) == "adaptive") ? std::string("0") : std::string(e))) { error = std::string(f.env) + "='" + e + "' is not a valid value for " + f.section + "." + f.key; return false; }
        p.replaced.push_back(std::string(f.section) + "." + f.key + "=" + e + " (" + f.env + ")");
    }
    if (!pow2(p.tlbL1Sets) || !pow2(p.tlbL2Sets) || p.tlbL1Ways < 1 || p.tlbL1Ways > 128 || p.tlbL2Ways < 1 || p.tlbL2Ways > 128) {
        error = "os record: tlb sets must be powers of two and ways 1 to 128 (a fully associative level: 1 set)"; return false;
    }
    if (p.tlbWalkers > 8) { error = "os record: tlb.walkers is at most 8"; return false; }
    if (!p.untimedTurnInsns && (!p.untimedTurnRun || !p.untimedTurnBoot)) {
        error = "os record: adaptive turns (run.untimed_turn_insns 0) need run.untimed_turn_run and run.untimed_turn_boot of at least 1";
        return false;
    }
    if (const char* e = std::getenv("PIMID_SYS_PTI")) p.pti = std::atoi(e) != 0;   // a property of the guest, set by the guest runner
    if (const char* e = std::getenv("PIMID_SYS_WAKE_FIT_MHZ")) {   // (1.14.0) the profile's clock, set by the guest runner
        uint64_t u = 0;
        if (!parseU64(e, &u) || !u || u > 100000) { error = std::string("PIMID_SYS_WAKE_FIT_MHZ='") + e + "' is not a clock in MHz"; return false; }
        p.wakeFitMHz = (uint32_t)u;
    }
    if (const char* e = std::getenv("PIMID_SYS_WAKE_EXIT_NS")) {   // (1.14.0) the profile's wake: exit_ns, from the guest runner
        uint64_t u = 0;
        if (!parseU64(e, &u) || u > 1000000ull) { error = std::string("PIMID_SYS_WAKE_EXIT_NS='") + e + "' is not a time in ns (0 to 1 ms)"; return false; }
        p.wakeExitNs = (int64_t)u;
    }
    if (const char* e = std::getenv("PIMID_SYS_WAKE_HALT_TABLE")) {   // (1.14.0) the profile's by_halt_ns, from the guest runner
        std::string s(e), item;
        std::stringstream ss(s);
        while (std::getline(ss, item, ',')) {
            const size_t k = item.find(':');
            uint64_t x = 0, y = 0;
            if (k == std::string::npos || !parseU64(item.substr(0, k), &x) || !parseU64(item.substr(k + 1), &y) || y > 1000000000ull ||
                (!p.wakeHaltNs.empty() && x <= p.wakeHaltNs.back())) {
                error = "PIMID_SYS_WAKE_HALT_TABLE='" + s + "': give HALT_NS:EXTRA_NS pairs, the halts increasing, each extra at most 1 s";
                return false;
            }
            p.wakeHaltNs.push_back(x); p.wakeExtraNs.push_back(y);
        }
    }
    if (p.repFillsInFlight > 64) { error = "os record: rep_strings.fills_in_flight is at most 64"; return false; }
    return true;
}

bool sysWakeSetup(SysParams& p, uint32_t hostMHz, std::string& error) {
    p.wakeGiven = p.evCycles[SYS_EV_WAKE];
    if (p.wakeOn && p.wakeByHalt && p.wakeHaltNs.empty()) {
        error = "the os record's wake.by_halt is true, and the profile gives no halt-length table (wake: by_halt_ns, which the"
                " guest runner passes as PIMID_SYS_WAKE_HALT_TABLE)";
        return false;
    }
    if (p.wakeOn && p.wakeByHalt && !hostMHz) { error = "wake.by_halt: the host's clock is unknown"; return false; }
    if (!p.wakeOn || p.wakeCost == 0) return true;
    const char* how = (p.wakeCost == 1) ? "time" : "split";
    if (!p.wakeFitMHz) {
        error = std::string("the os record's wake.cost is ") + how + ", and the profile names no clock it was fitted at (its"
                " host_preset, which the guest runner passes as PIMID_SYS_WAKE_FIT_MHZ); give wake.cost cycles or a profile"
                " fitted on a host preset";
        return false;
    }
    if (!hostMHz) { error = std::string("wake.cost ") + how + ": the host's clock is unknown"; return false; }
    uint64_t c;
    if (p.wakeCost == 1) {
        c = ((uint64_t)p.wakeGiven * hostMHz + p.wakeFitMHz / 2) / p.wakeFitMHz;
    } else {   // split: exit_ns a time at the host's clock, the rest of the fitted cost cycles
        if (p.wakeExitNs < 0) {
            error = "the os record's wake.cost is split, and the profile gives no measured clock-independent part of a wake (wake:"
                    " exit_ns, which the guest runner passes as PIMID_SYS_WAKE_EXIT_NS); give wake.cost cycles or time";
            return false;
        }
        const double exitFit = (double)p.wakeExitNs * p.wakeFitMHz / 1000.0;
        if (exitFit > (double)p.wakeGiven) {
            error = "wake.cost split: the profile's exit_ns is more than its whole wake cost at its clock"; return false;
        }
        c = (uint64_t)std::llround((double)p.wakeGiven - exitFit + (double)p.wakeExitNs * hostMHz / 1000.0);
    }
    if (c > 0xffffffffull) { error = std::string("wake.cost ") + how + ": the wake cost at the host's clock exceeds 2^32 cycles"; return false; }
    p.evCycles[SYS_EV_WAKE] = (uint32_t)c;
    p.wakeHostMHz = hostMHz;
    return true;
}

uint64_t sysWakeByHaltCycles(const SysParams& p, uint64_t haltCycles, uint32_t hostMHz) {
    if (!p.wakeByHalt || p.wakeHaltNs.empty() || !hostMHz) return 0;
    const uint64_t h = (uint64_t)((unsigned __int128)haltCycles * 1000u / hostMHz);   // the halt, ns
    const std::vector<uint64_t>& X = p.wakeHaltNs;
    const std::vector<uint64_t>& Y = p.wakeExtraNs;
    uint64_t e;
    if (h <= X.front()) e = Y.front();
    else if (h >= X.back()) e = Y.back();
    else {
        size_t i = 1;
        while (X[i] < h) i++;   // X[i-1] < h <= X[i]
        const __int128 d = (__int128)Y[i] - (__int128)Y[i - 1];
        e = (uint64_t)((__int128)Y[i - 1] + d * (__int128)(h - X[i - 1]) / (__int128)(X[i] - X[i - 1]));
    }
    return (uint64_t)(((unsigned __int128)e * hostMHz + 500u) / 1000u);   // the extra time at the host's clock
}

std::vector<std::string> sysParamsText(const SysParams& p) {
    std::vector<std::string> out;
    char b[512];
    out.push_back("[system] settings: " + p.file);
    for (const std::string& r : p.replaced) out.push_back("[system] replaced for this run: " + r);
    char turn[160];
    if (!p.untimedTurnInsns)
        snprintf(turn, sizeof(turn), "adaptive turns: %lu instructions while a program runs, %lu while the guest boots without a snapshot",
                 (unsigned long)p.untimedTurnRun, (unsigned long)p.untimedTurnBoot);
    else
        snprintf(turn, sizeof(turn), "turns of %lu instructions", (unsigned long)p.untimedTurnInsns);
    snprintf(b, sizeof(b), "[system] run: untimed until the first ROI begin %s (one CPU at a time, %s, %lu ps per"
             " instruction); after the ROI the guest runs unsimulated for at most %lu s",
             p.untimedUntilRoi ? "yes" : "no", turn, (unsigned long)p.untimedPsPerInsn, (unsigned long)p.postRoiWaitSec);
    out.push_back(b);
    snprintf(b, sizeof(b), "[system] guest CPUs: a halted CPU %s the consistent cut; user code feeds branch prediction and the iTLB at %s",
             p.haltedCpuLeavesCut ? "leaves" : "stays in", p.runtimePc ? "the address it runs at" : "the address it was translated at");
    out.push_back(b);
    if (p.tlbOn)
        snprintf(b, sizeof(b), "[system] TLB per CPU: L1 data and instruction %u x %u, second level %u x %u; second-level hit %u, page walk %u cycles;"
                 " %u page walkers%s; leaf entry read through the caches: %s; user pages: %s", p.tlbL1Sets, p.tlbL1Ways, p.tlbL2Sets, p.tlbL2Ways,
                 p.tlbL2HitCycles, p.tlbWalkCycles, p.tlbWalkers, p.tlbWalkers ? "" : " (no limit)", p.tlbReadLeafEntry ? "yes" : "no",
                 p.tlbGuestPageSize ? "the guest's page sizes" : "4 KB each, whatever the guest maps");
    else snprintf(b, sizeof(b), "[system] TLB per CPU: off");
    out.push_back(b);
    if (p.cswitchOn)
        snprintf(b, sizeof(b), "[system] context switches (a CR3 write that loads another page-table root than the CPU had): counted,"
                 " %u cycles each%s", p.evCycles[SYS_EV_CSWITCH],
                 p.pti ? "; the guest isolates its page tables, so a write of a PGD pair's user half (the return to user space)"
                         " is not a switch" : "");
    else snprintf(b, sizeof(b), "[system] context switches: off (not detected; context_switch.enabled false)");
    out.push_back(b);
    if (p.wakeOn && p.wakeCost == 1)   // (1.14.0) wake.cost time
        snprintf(b, sizeof(b), "[system] wake-ups (a halted guest CPU woken by an interrupt): counted, %u cycles each of waiting before the"
                 " CPU runs again (the idle state's exit): a time, the profile's %u cycles at its %u MHz at this host's %u MHz"
                 " (wake.cost time)", p.evCycles[SYS_EV_WAKE], p.wakeGiven, p.wakeFitMHz, p.wakeHostMHz);
    else if (p.wakeOn && p.wakeCost == 2)   // (1.14.0) wake.cost split
        snprintf(b, sizeof(b), "[system] wake-ups (a halted guest CPU woken by an interrupt): counted, %u cycles each of waiting before the"
                 " CPU runs again (the idle state's exit): the profile's %u cycles at its %u MHz, of which %ld ns a time and the"
                 " rest cycles, at this host's %u MHz (wake.cost split)", p.evCycles[SYS_EV_WAKE], p.wakeGiven, p.wakeFitMHz,
                 (long)p.wakeExitNs, p.wakeHostMHz);
    else if (p.wakeOn)
        snprintf(b, sizeof(b), "[system] wake-ups (a halted guest CPU woken by an interrupt): counted, %u cycles each of waiting before the"
                 " CPU runs again (the idle state's exit)", p.evCycles[SYS_EV_WAKE]);
    else snprintf(b, sizeof(b), "[system] wake-ups: off (not counted, not charged; wake.enabled false)");
    out.push_back(b);
    if (p.wakeOn && p.wakeByHalt) {   // (1.14.0)
        std::ostringstream w;
        w << "[system] wake-ups by halt length (wake.by_halt): plus the deeper idle states' exit, linear between";
        for (size_t i = 0; i < p.wakeHaltNs.size(); i++)
            w << (i ? "," : "") << " +" << p.wakeExtraNs[i] << " ns after a " << p.wakeHaltNs[i] << " ns halt";
        w << " (the end values outside), at this host's clock";
        out.push_back(w.str());
    }
    snprintf(b, sizeof(b), "[system] REP strings: %s; line fills in flight %u; a missing line paced at %u cycles; core clock held to the DRAM replay's gate: %s",
             p.repPerLine ? "one instruction per cache line" : "one instruction per iteration", p.repFillsInFlight, p.repPaceCycles,
             p.repThrottle ? "yes" : "no");
    out.push_back(b);
    std::ostringstream o;
    o << "[system] kernel event cycles:";
    for (int k = 0; k < SYS_EV_KERNEL_PRICED; k++) o << " " << kSysEventName[k] << " " << p.evCycles[k];
    out.push_back(o.str());
    std::ostringstream u;
    u << "[system] user-mode instruction cycles:";
    for (int k = SYS_EV_KERNEL_PRICED; k < SYS_EV_PRICED; k++) u << " " << (kSysEventName[k] + 5) << " " << p.evCycles[k];
    out.push_back(u.str());
    return out;
}

/* Decoding follows the instruction's legacy prefixes (66 67 F2 F3 and the segment overrides) and its REX byte. */
SysInsn sysDecode(const uint8_t* b, size_t n, bool kernelHalf, bool atomicRmw) {
    SysInsn r;
    size_t o = 0;
    bool pfx = false;   // an operand-size or REP prefix (they change the 0F AE / 0F C7 forms into other instructions)
    while (o < n && (b[o] == 0x66 || b[o] == 0x67 || b[o] == 0xf2 || b[o] == 0xf3 || b[o] == 0x2e || b[o] == 0x36 ||
                     b[o] == 0x3e || b[o] == 0x26 || b[o] == 0x64 || b[o] == 0x65)) {
        if (b[o] == 0x66 || b[o] == 0xf2 || b[o] == 0xf3) pfx = true;
        o++;
    }
    uint8_t rex = 0;
    if (o < n && (b[o] & 0xf0) == 0x40) rex = b[o++];
    const uint8_t b0 = o < n ? b[o] : 0, b1 = o + 1 < n ? b[o + 1] : 0, b2 = o + 2 < n ? b[o + 2] : 0;
    const uint8_t r2 = (b2 >> 3) & 7;
    const bool mem2 = o + 2 < n && (b2 >> 6) != 3;   // the ModRM byte after 0F xx names memory
    if (atomicRmw) r.ev = SYS_EV_LOCK;
    else if (o + 1 < n && b0 == 0x0f && b1 == 0x05) { r.ev = SYS_EV_SYSCALL; r.kernelEntry = true; }
    else if (o + 1 < n && b0 == 0x0f && b1 == 0x07) { r.ev = SYS_EV_SYSRET; r.kernelEntry = true; }
    else if (o < n && b0 == 0xcf) { r.ev = kernelHalf ? SYS_EV_IRET : SYS_EV_UIRET; r.kernelEntry = true; }
    else if (o + 2 < n && b0 == 0x0f && b1 == 0x01 && b2 == 0xf8) r.ev = SYS_EV_SWAPGS;
    else if (b0 == 0x0f && b1 == 0x01 && mem2 && r2 == 7) r.ev = SYS_EV_INVLPG;
    else if (o + 2 < n && b0 == 0x0f && b1 == 0x22 && r2 == 3 && !(rex & 4)) r.ev = SYS_EV_CR3;
    else if (o + 1 < n && b0 == 0x0f && b1 == 0x30) r.ev = SYS_EV_WRMSR;
    else if (o + 2 < n && b0 == 0x0f && b1 == 0x00 && r2 == 5) r.ev = kernelHalf ? SYS_EV_VERW : SYS_EV_UVERW;
    else if (b0 == 0x0f && mem2 && !pfx && ((b1 == 0xae && (r2 == 0 || r2 == 1 || r2 == 4 || r2 == 5 || r2 == 6)) || (b1 == 0xc7 && r2 >= 3 && r2 <= 5))) {
        /* 0F AE /0 FXSAVE /1 FXRSTOR /4 XSAVE /5 XRSTOR /6 XSAVEOPT; 0F C7 /3 XRSTORS /4 XSAVEC /5 XSAVES */
        const bool restore = (b1 == 0xae && (r2 == 1 || r2 == 5)) || (b1 == 0xc7 && r2 == 3);
        r.ev = kernelHalf ? SYS_EV_XSAVE : (restore ? SYS_EV_UXRSTOR : SYS_EV_UXSAVE);
    }
    if (kernelHalf) {
        if (o < n && (b0 == 0xc3 || b0 == 0xc2)) r.kev = SYS_EV_KRET;
        else if (o + 1 < n && b0 == 0xff && (((b1 >> 3) & 7) == 2 || ((b1 >> 3) & 7) == 4)) r.kev = SYS_EV_KIND;
        else if (o < n && b0 == 0xe8) r.kev = SYS_EV_KCALL;
    }
    if (r.ev == SYS_EV_CR3) r.cr3Src = (b2 & 7) | ((rex & 1) << 3);   // MOV r64, CR3: ModRM.rm is the source
    if (r.ev == SYS_EV_INVLPG) {
        r.invlpg = true;
        const uint8_t mod = b2 >> 6, rm = b2 & 7;
        if (rm != 4 && !(mod == 0 && rm == 5)) {   // [base] or [base + disp]: no SIB byte, not RIP-relative
            int32_t disp = 0;
            if (mod == 1 && o + 3 < n) disp = (int8_t)b[o + 3];
            else if (mod == 2 && o + 6 < n)
                disp = (int32_t)((uint32_t)b[o + 3] | ((uint32_t)b[o + 4] << 8) | ((uint32_t)b[o + 5] << 16) | ((uint32_t)b[o + 6] << 24));
            r.invlpgOperand = (uint32_t)(rm | ((rex & 1) << 3)) | ((uint32_t)disp << 8);
        }
    }
    return r;
}

/* ---- SysTlb ---- */
void SysTlb::init(const SysParams& p) {
    d1_.sets = i1_.sets = p.tlbL1Sets; d1_.ways = i1_.ways = p.tlbL1Ways;
    l2_.sets = p.tlbL2Sets; l2_.ways = p.tlbL2Ways;
    d1_.w.assign((size_t)d1_.sets * d1_.ways, Way());
    i1_.w.assign((size_t)i1_.sets * i1_.ways, Way());
    l2_.w.assign((size_t)l2_.sets * l2_.ways, Way());
    l2Cyc_ = p.tlbL2HitCycles; walkCyc_ = p.tlbWalkCycles;
}

/* a hit refreshes the entry's age; a miss installs the key in the least recently used way */
bool SysTlb::find(Level& L, uint64_t key) {
    Way* s = &L.w[(size_t)((key >> 1) & (L.sets - 1)) * L.ways];
    const uint64_t t = key + 1;
    for (uint32_t w = 0; w < L.ways; w++) if (s[w].tag == t) { s[w].stamp = now_; return true; }
    uint32_t v = 0;
    for (uint32_t w = 1; w < L.ways; w++) if (s[w].stamp < s[v].stamp) v = w;
    s[v].tag = t; s[v].stamp = now_;
    return false;
}

void SysTlb::drop(Level& L, uint64_t key) {
    Way* s = &L.w[(size_t)((key >> 1) & (L.sets - 1)) * L.ways];
    for (uint32_t w = 0; w < L.ways; w++) if (s[w].tag == key + 1) s[w].tag = 0;
}

void SysTlb::dropNonGlobal(Level& L) {
    for (Way& w : L.w) if (w.tag && !((w.tag - 1) & 1)) w.tag = 0;
}

bool SysTlb::probe(Level& L, uint64_t key, uint64_t now) {
    Way* s = &L.w[(size_t)((key >> 1) & (L.sets - 1)) * L.ways];
    for (uint32_t w = 0; w < L.ways; w++) if (s[w].tag == key + 1) { s[w].stamp = now; return true; }
    return false;
}
/* (1.14.27) a user address with tlb.guest_page_size: an entry covers the page the guest's page table maps, so the lookup tries each
 * size that was ever filled; the walk tells the size */
uint32_t SysTlb::accessSized(uint64_t va, bool insn, bool* walk) {
    uint64_t k[3] = {keyOf(va), 0, 0};
    int n = 1;
    if (large_[0]) k[n++] = largeKey(va, 21);
    if (large_[1]) k[n++] = largeKey(va, 30);
    Level& l1 = insn ? i1_ : d1_;
    for (int i = 0; i < n; i++) if (probe(l1, k[i], now_)) return 0;
    nL1Miss++;
    for (int i = 0; i < n; i++) if (probe(l2_, k[i], now_)) { find(l1, k[i]); cycles += l2Cyc_; return l2Cyc_; }
    const uint32_t bits = leafBits_(vcpu_, va);
    const uint64_t key = bits == 12 ? k[0] : largeKey(va, bits);
    if (bits != 12) large_[bits == 21 ? 0 : 1] = true;
    find(l1, key); find(l2_, key);
    nWalk++; *walk = true;
    cycles += l2Cyc_ + walkCyc_;
    return l2Cyc_ + walkCyc_;
}
uint32_t SysTlb::access(uint64_t va, bool insn, bool* walk) {
    if (leafBits_ && isUser(va)) { now_++; *walk = false; return accessSized(va, insn, walk); }   // (1.14.27)
    const uint64_t key = keyOf(va);
    now_++;
    *walk = false;
    if (find(insn ? i1_ : d1_, key)) return 0;
    nL1Miss++;
    if (find(l2_, key)) { cycles += l2Cyc_; return l2Cyc_; }
    nWalk++; *walk = true;
    cycles += l2Cyc_ + walkCyc_;
    return l2Cyc_ + walkCyc_;
}

void SysTlb::coldReset() {
    for (Level* L : {&d1_, &i1_, &l2_}) for (Way& w : L->w) w = Way();
    now_ = 0;
}

void SysTlb::flushNonGlobal() { dropNonGlobal(d1_); dropNonGlobal(i1_); dropNonGlobal(l2_); }

void SysTlb::dropPage(uint64_t va) {
    const uint64_t key = keyOf(va);
    drop(d1_, key); drop(i1_, key); drop(l2_, key);
    if (leafBits_ && isUser(va)) for (const uint32_t bits : {21u, 30u}) {   // (1.14.27)
        const uint64_t k = largeKey(va, bits);
        drop(d1_, k); drop(i1_, k); drop(l2_, k);
    }
}

/* sys_mode.h -- system mode: the plugin runs inside qemu-system-x86_64 and a guest kernel (Linux) runs inside the
 * simulation. The plugin detects it at install (qemu_info_t.system_emulation); a user-mode run (qemu-x86_64) never
 * reads the settings below and executes none of the code that uses them.
 *
 * What system mode adds to the plugin (qemu_zsim_plugin.cpp, section "system mode"):
 *  - the guest clock follows simulated time (the clock exports of QEMU patch 0009);
 *  - one simulated core per guest CPU; a halted guest CPU leaves its core and the consistent cut;
 *  - data and instruction fetches reach the caches at guest-physical addresses; device (MMIO) accesses are not timed;
 *  - the guest is untimed until its first ROI begin marker (boot is never simulated);
 *  - a REP string retires one instruction per cache line; its line accesses hold the core's queues and are paced;
 *  - a TLB per guest CPU, kept by the guest's own CR3 writes and INVLPG; a miss delays its access (page walkers, the
 *    leaf page-table entry read through the caches);
 *  - host-cycle costs of kernel events the instruction stream does not carry (SYSCALL, exceptions, CR3 writes, ...);
 *  - user code blocks feed branch prediction and the instruction TLB at the address they run at;
 *  - per-CPU event counters and a guest marker (magic op ZSIM_MAGIC_OP_SYS_MARK | id << 32).
 *
 * The settings come from the os record, params/os/default.yaml (the directory PIMID_PARAMS names, else the source
 * tree's params/), as every part record does. A field can be replaced for one run by PIMID_SYS_<FIELD> (sensitivity
 * studies); the run log names each replaced field. */
#ifndef PIMID_SYS_MODE_H
#define PIMID_SYS_MODE_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

/* Kernel events the core model does not price by itself. The first SYS_EV_PRICED classes carry a host-cycle cost
 * (SysParams::evCycles); kernel direct calls are counted only. */
enum SysEvent {
    SYS_EV_LOCK,       // LOCK-prefixed (or XCHG-with-memory) read-modify-write
    SYS_EV_SYSCALL,    // SYSCALL
    SYS_EV_SYSRET,     // SYSRET
    SYS_EV_IRET,       // IRET
    SYS_EV_EXC,        // an exception delivered (page faults, ...)
    SYS_EV_INT,        // an interrupt delivered
    SYS_EV_KRET,       // a near RET at a kernel-half address (return thunks)
    SYS_EV_KIND,       // an indirect CALL / JMP at a kernel-half address (IBRS, retpolines)
    SYS_EV_CR3,        // MOV to CR3
    SYS_EV_INVLPG,     // INVLPG
    SYS_EV_SWAPGS,     // SWAPGS
    SYS_EV_XSAVE,      // XSAVE* / XRSTOR* / FXSAVE / FXRSTOR
    SYS_EV_WRMSR,      // WRMSR
    SYS_EV_VERW,       // VERW
    SYS_EV_CSWITCH,    // a context switch: a CR3 write that loads another page-table root than the CPU had (the switch
                       // work outside the other classes; os record context_switch.enabled)
    SYS_EV_WAKE,       // a wake-up: the join that ends a guest CPU's halt, woken by an interrupt; its cost is waiting time
                       // before the CPU runs again (the idle state's exit; os record wake.enabled)
    /* user-mode instances (an instruction at a user-half address): no kernel event, the instruction's own hardware cost
     * beyond what the core model charges (os record user_instruction_cycles) */
    SYS_EV_UIRET,      // IRET (to the same privilege level)
    SYS_EV_UXSAVE,     // XSAVE / XSAVEOPT / XSAVEC / XSAVES / FXSAVE
    SYS_EV_UXRSTOR,    // XRSTOR / XRSTORS / FXRSTOR
    SYS_EV_UVERW,      // VERW
    SYS_EV_PRICED,
    SYS_EV_KERNEL_PRICED = SYS_EV_UIRET,   // the kernel event classes (os record event_cycles) come first
    SYS_EV_KCALL = SYS_EV_PRICED,   // a direct CALL at a kernel-half address (counted)
    SYS_EV_N
};
extern const char* const kSysEventName[SYS_EV_N];   // the record's and the report's names

struct SysParams {
    std::string file;                    // the record loaded
    std::vector<std::string> replaced;   // "field=value" for each PIMID_SYS_<FIELD> applied
    /* run flow */
    bool untimedUntilRoi = true;         // nothing is simulated until the guest's first ROI begin marker
    uint64_t postRoiWaitSec = 600;       // after the ROI end and the statistics, the guest runs unsimulated this long at most
    uint64_t untimedTurnInsns = 0;       // untimed phase: a guest CPU's turn, in instructions (det_sched.h); 0 = adaptive turns
    uint64_t untimedTurnRun = 1000;      // adaptive: the turn while a program runs (from the guest's ready point on; a resumed snapshot: from its start)
    uint64_t untimedTurnBoot = 100000;   // adaptive: the turn while the guest boots under the simulator (no snapshot), until its ready point
    uint64_t untimedPsPerInsn = 1000;    // untimed phase: guest time per instruction, in picoseconds
    /* guest CPUs */
    bool haltedCpuLeavesCut = true;      // a halted CPU leaves the consistent cut; re-based to the folded DRAM cut on wake
    bool runtimePc = true;               // a user block feeds branch prediction and the iTLB at the address it runs at
    /* TLB */
    bool cswitchOn = true;               // context switches (SYS_EV_CSWITCH) are detected, counted and priced
    bool wakeOn = false;                 // wake-ups of a halted guest CPU (SYS_EV_WAKE) are counted and priced
    uint32_t wakeCost = 0;               // (1.14.0) wake.cost: 0 cycles (event_cycles.wake is host-core cycles at any clock),
                                         // 1 time (the cost at wakeFitMHz; a host at another clock pays the same time),
                                         // 2 split (wakeExitNs of it a time, the rest cycles; sysWakeSetup)
    int64_t wakeExitNs = -1;             // (1.14.0) the profile's measured clock-independent part of a wake (ns), from the guest
                                         // runner (PIMID_SYS_WAKE_EXIT_NS); -1 = not given
    uint32_t wakeFitMHz = 0;             // (1.14.0) the clock the profile was fitted at (its host preset's), from the guest
                                         // runner (PIMID_SYS_WAKE_FIT_MHZ); 0 = not given
    uint32_t wakeGiven = 0;              // (1.14.0) with wake.cost time or split: event_cycles.wake as given, at wakeFitMHz
    uint32_t wakeHostMHz = 0;            // (1.14.0) with wake.cost time or split: the host clock it was converted to
    bool wakeByHalt = false;             // (1.14.0) wake.by_halt: a wake-up also pays the profile's halt-length table, the
                                         // deeper idle states a longer halt reaches (a time, at the host's clock)
    std::vector<uint64_t> wakeHaltNs, wakeExtraNs;   // (1.14.0) the table: halt length -> extra exit time (ns), linear
                                                      // between points, the end values outside (PIMID_SYS_WAKE_HALT_TABLE)
    bool pti = false;                    // the guest kernel isolates its page tables (PTI; PIMID_SYS_PTI, from the guest's
                                         // CPU flags): each address space has a PGD pair, the user half 4 KiB above the kernel's
    bool tlbOn = true;
    uint32_t tlbL1Sets = 16, tlbL1Ways = 4;    // per CPU, one for data and one for instructions
    uint32_t tlbL2Sets = 256, tlbL2Ways = 8;   // shared second level
    uint32_t tlbL2HitCycles = 7;         // a first-level miss that hits the second level
    uint32_t tlbWalkCycles = 30;         // a page walk, on top of the second-level lookup, leaf entry in the L1D
    uint32_t tlbWalkers = 4;             // page walks in flight at most (0 = no limit)
    bool tlbReadLeafEntry = true;        // a walk reads the leaf page-table entry's line through the caches
    bool tlbGuestPageSize = true;        // (1.14.27) a user page has the size its leaf entry gives it (4 KB, 2 MB, 1 GB); false: 4 KB
    /* REP strings */
    bool repPerLine = true;              // one retired instruction per new cache line (fast strings)
    uint32_t repFillsInFlight = 16;      // line fills of REP strings in flight at most (0 = the accesses hold no queue)
    uint32_t repPaceCycles = 6;          // a missing line arrives at most this long after the previous one (0 = no pacing)
    bool repThrottle = true;             // the core's clock is held to the DRAM replay's gate for REP-string accesses
    /* host cycles each priced class adds: the kernel events (event_cycles), then the user-mode instances
     * (user_instruction_cycles) */
    uint32_t evCycles[SYS_EV_PRICED] = {};
};

/* Load the os record (and the PIMID_SYS_* replacements). false: error says why (the run stops). */
bool sysLoadParams(SysParams& p, std::string& error);
/* (1.14.0) The wake class at the host's clock (HOST_MHZ), once at the start. wake.cost time: event_cycles.wake becomes
 * the same time at that clock: the given cycles x HOST_MHZ / wakeFitMHz, rounded to the nearest cycle. wake.cost split:
 * the profile's exit_ns is a time, the rest of the given cycles at wakeFitMHz stays cycles. wake.by_halt:
 * the table must be given. Nothing changes with wake.cost cycles, wake.by_halt false or the class off.
 * false: error says why (the run stops). */
bool sysWakeSetup(SysParams& p, uint32_t hostMHz, std::string& error);
/* (1.14.0) wake.by_halt: the extra exit time of a wake-up after a halt of HALT_CYCLES host cycles, in host cycles
 * (0 when off) */
uint64_t sysWakeByHaltCycles(const SysParams& p, uint64_t haltCycles, uint32_t hostMHz);
/* The record's settings as report lines (each without a trailing newline). */
std::vector<std::string> sysParamsText(const SysParams& p);

/* ---- context switches ----
 * One per guest CPU, fed every CR3 write's new value on that CPU (in guest order): note() is true when the write loads
 * another page-table root (the physical address of the top-level table, CR3 bits 12-51) than the CPU's previous write.
 * The first write a CPU makes after the plugin starts is not a switch (no previous root is known). A reload of the same
 * root (a full TLB flush) is not one. */
class SysCswitch {
  public:
    /* pti: under page-table isolation every kernel entry and exit switches between the two halves of one address
     * space's PGD pair (8 KiB aligned; the user half has bit 12 set). A write of the user half (the return to user
     * space) is not a switch and is not remembered; the kernel half names the address space. */
    bool note(uint64_t cr3, bool pti = false) {
        const uint64_t root = cr3 & 0x000ffffffffff000ull;
        if (pti && (root & 0x1000ull)) return false;
        const bool sw = last_ && root != last_;
        last_ = root;
        return sw;
    }
  private:
    uint64_t last_ = 0;
};

/* ---- instruction classes (translation time) ---- */
struct SysInsn {
    int ev = -1;              // SysEvent of the instruction, -1 = none
    int kev = -1;             // a kernel control-flow class (SYS_EV_KRET / KIND / KCALL) when kernelHalf, -1 = none
    bool kernelEntry = false; // SYSCALL / SYSRET / IRET: the CPU's page-table root can be read here
    int cr3Src = -1;          // MOV to CR3: the source register (x86 encoding 0-15)
    bool invlpg = false;      // INVLPG m
    uint32_t invlpgOperand = 0xff;   // base register | displacement << 8; 0xff = the operand form was not decoded
};
/* b: the instruction's bytes (n of them); kernelHalf: it sits at a kernel-half address; atomicRmw: the plugin's
 * isAtomicRmw for it. */
SysInsn sysDecode(const uint8_t* b, size_t n, bool kernelHalf, bool atomicRmw);

/* ---- a TLB of one guest CPU ----
 * Two first levels (data, instructions) and a shared second level, set-associative, LRU. A user address is a 4 KB
 * page; a kernel-half address is treated as a 2 MB global page. A CR3 write drops every non-global entry (the model
 * has no PCID), INVLPG drops one page. */
class SysTlb {
  public:
    void init(const SysParams& p);
    /* (1.14.27) tlb.guest_page_size: the size of the user page that maps va, from the guest's page table, as its address bits (12, 21
     * or 30; 12 when the table cannot be read). Called on a walk only. */
    void setLeafBits(uint32_t (*fn)(unsigned vcpu, uint64_t va), unsigned vcpu) { leafBits_ = fn; vcpu_ = vcpu; }
    /* host cycles the translation of va adds (0: a first-level hit); *walk: a page walk was needed */
    uint32_t access(uint64_t va, bool insn, bool* walk);
    void flushNonGlobal();
    void dropPage(uint64_t va);
    void coldReset();      // the region's cold start: every entry dropped, global ones included, as built
    void clearCounts() { nL1Miss = nWalk = cycles = nCr3 = nInvlpg = nInvAll = 0; }   // the end of functional warming
    uint64_t nL1Miss = 0, nWalk = 0, cycles = 0, nCr3 = 0, nInvlpg = 0, nInvAll = 0;
  private:
    struct Way { uint64_t tag = 0; uint64_t stamp = 0; };   // tag = key + 1 (0: empty)
    struct Level { std::vector<Way> w; uint32_t sets = 0, ways = 0; };
    static uint64_t keyOf(uint64_t va) { return ((va >> 47) & 1) ? (((va >> 21) << 1) | 1) : ((va >> 12) << 1); }
    static bool isUser(uint64_t va) { return !((va >> 47) & 1); }
    /* a large user page: its own key space (bit 62: 2 MB, bit 61: 1 GB), bit 0 clear as for every non-global entry */
    static uint64_t largeKey(uint64_t va, uint32_t bits) { return ((va >> bits) << 1) | (1ull << (bits == 21 ? 62 : 61)); }
    static bool probe(Level& L, uint64_t key, uint64_t now);   // a lookup that fills nothing
    uint32_t accessSized(uint64_t va, bool insn, bool* walk);
    uint32_t (*leafBits_)(unsigned vcpu, uint64_t va) = nullptr;
    unsigned vcpu_ = 0;
    bool large_[2] = {false, false};   // a 2 MB / 1 GB user entry was ever filled: only then are its keys looked up
    bool find(Level& L, uint64_t key);
    void drop(Level& L, uint64_t key);
    static void dropNonGlobal(Level& L);
    Level d1_, i1_, l2_;
    uint64_t now_ = 0;
    uint32_t l2Cyc_ = 0, walkCyc_ = 0;
};

#endif  // PIMID_SYS_MODE_H

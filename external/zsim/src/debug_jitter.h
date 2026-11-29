/* debug_jitter.h -- debug only: random host sleeps at the scheduler's sync points (PIMID_DEBUG_JITTER=<seed>)
 *
 * A fuzzer for the determinism contract of OS mode. What a run computes must not depend on how fast the host runs
 * its threads, so no sleep inserted here may change a result or stop a run. A loaded host stretches the windows
 * between two threads' steps at random; this widens them on purpose, at the places where threads hand work to each
 * other: the untimed schedule's turns and its start barrier, idle, resume and wake, the hand-over to the timed phase,
 * the wake gate, a join and its settle, a halt's leave, the phase barrier's waits, a wakeup of a waiting thread, and
 * a PE's launch, stop and end; in app mode also a syscall that keeps its core (a fake leave), as if the host ran it slowly.
 *
 * Unset (the default), each site is one relaxed load and a predicted branch, and nothing is printed: a run is the
 * same as one without this file. Set:
 *   PIMID_DEBUG_JITTER=<seed>      on, with this seed (a nonzero integer; 0: off)
 *   PIMID_DEBUG_JITTER_PCT=<p>     the share of site visits that sleep, in percent (default 20)
 *   PIMID_DEBUG_JITTER_MAX_US=<u>  the longest sleep in microseconds (default 2000); lengths are log-uniform from 1 us
 *   PIMID_DEBUG_JITTER_SITES=<a,b> only these sites sleep (names as in siteName; default: every site)
 * The seed fixes each thread's draws by the order of its own visits. The host still decides how the threads
 * interleave, so two runs with one seed are two different schedules, and both must give the run's one result.
 * The run's end prints one line with the sleeps per site (debugReport). */
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>

namespace pimid_jitter {

enum Site : unsigned {
    TURN = 0,    // det_sched: a vCPU given the turn, before it leaves its wait
    SEEN,        // det_sched: leaving the wait for every vCPU's first report
    IDLE,        // det_sched: a vCPU's idle (halted)
    RESUME,      // a vCPU leaving its idle wait (det_sched and the timed phase)
    WAKE,        // an interrupt (an IPI, a timer, a PE's end MSI) wakes a halted CPU
    HANDOVER,    // the untimed schedule hands the CPUs to the timed phase
    GATE,        // the wake gate (woken CPUs join in index order)
    JOIN,        // a thread about to join its core
    JOINED,      // a thread back from its join
    SETTLE,      // the turn holder settles the joins its turn caused
    HALT,        // a halted CPU about to leave its core
    LEAVE,       // the scheduler's leave
    BARRIER,     // back from a phase-barrier wait
    YIELD,       // back from a turn hand-off in the phase
    WAKEUP,      // the scheduler wakes a waiting thread
    CONTEXT,     // back from the wait for a core
    PE_LAUNCH,   // a PE launch (the doorbell)
    PE_STOP,     // a PE stop request
    PE_EXIT,     // a PE's end
    SYSCALL,     // app mode: a guest syscall entered (read, write, poll, a wait ...), after the scheduler's leave decision
    NSITES
};
inline const char* siteName(unsigned s) {
    static const char* const n[NSITES] = {"turn", "seen", "idle", "resume", "wake", "handover", "gate", "join", "joined",
                                          "settle", "halt", "leave", "barrier", "yield", "wakeup", "context", "pe_launch",
                                          "pe_stop", "pe_exit", "syscall"};
    return s < NSITES ? n[s] : "?";
}

struct Cfg { uint64_t seed = 0; uint32_t pct = 20; uint32_t maxUs = 2000; uint64_t sites = ~0ull; };
inline Cfg g_cfg;
inline std::atomic<int> g_state{-1};   // -1 not read yet, 0 off, 1 on
inline std::atomic<uint64_t> g_sleeps[NSITES];
inline std::atomic<uint64_t> g_visits{0}, g_sleptUs{0};
inline std::atomic<uint32_t> g_threads{0};

inline int initSlow() {
    static const int s = [] {
        const char* e = getenv("PIMID_DEBUG_JITTER");
        const uint64_t seed = e ? strtoull(e, nullptr, 0) : 0;
        if (!seed) return 0;
        g_cfg.seed = seed;
        if (const char* p = getenv("PIMID_DEBUG_JITTER_PCT")) g_cfg.pct = (uint32_t)std::min<unsigned long>(100, strtoul(p, nullptr, 0));
        if (const char* m = getenv("PIMID_DEBUG_JITTER_MAX_US")) g_cfg.maxUs = (uint32_t)std::max<unsigned long>(1, strtoul(m, nullptr, 0));
        if (const char* l = getenv("PIMID_DEBUG_JITTER_SITES")) {
            g_cfg.sites = 0;
            for (unsigned k = 0; k < NSITES; k++) {
                const char* n = siteName(k); const size_t len = strlen(n);
                for (const char* q = l; (q = strstr(q, n)) != nullptr; q += len)
                    if ((q == l || q[-1] == ',') && (q[len] == 0 || q[len] == ',')) { g_cfg.sites |= 1ull << k; break; }
            }
        }
        fprintf(stderr, "[debug] PIMID_DEBUG_JITTER=%lu: random host sleeps at the scheduler's sync points (%u%% of the visits, "
                "1 to %u us); a debug run: its results must equal the run's without it\n",
                (unsigned long)seed, g_cfg.pct, g_cfg.maxUs);
        return 1;
    }();
    g_state.store(s, std::memory_order_release);
    return s;
}
inline bool on() {
    const int s = g_state.load(std::memory_order_relaxed);
    return __builtin_expect(s < 0 ? initSlow() : s, 0) != 0;
}
inline void hit(unsigned site) {
    static thread_local uint64_t x = 0;
    if (!x) {
        const uint64_t t = g_threads.fetch_add(1, std::memory_order_relaxed) + 1;
        x = (g_cfg.seed * 0x9E3779B97F4A7C15ull) ^ (t * 0xD1B54A32D192ED03ull) ^ 0x2545F4914F6CDD1Dull;
        if (!x) x = 1;
    }
    if (site < 64 && !(g_cfg.sites >> site & 1)) return;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;   // xorshift64
    g_visits.fetch_add(1, std::memory_order_relaxed);
    if ((uint32_t)(x % 100) >= g_cfg.pct) return;
    const double u = (double)((x >> 20) & 0xFFFFF) / (double)0xFFFFF;
    const uint64_t us = (uint64_t)std::exp(u * std::log((double)g_cfg.maxUs));
    struct timespec ts = {(time_t)(us / 1000000), (long)((us % 1000000) * 1000)};
    nanosleep(&ts, nullptr);
    if (site < NSITES) g_sleeps[site].fetch_add(1, std::memory_order_relaxed);
    g_sleptUs.fetch_add(us, std::memory_order_relaxed);
}
/* one line at the run's end (nothing when off) */
inline void debugReport(void (*out)(const char*)) {
    if (g_state.load(std::memory_order_relaxed) <= 0 || !out) return;
    uint64_t n = 0;
    for (unsigned s = 0; s < NSITES; s++) n += g_sleeps[s].load();
    char m[1024];
    int k = snprintf(m, sizeof(m), "[debug] host jitter (seed %lu): %lu of %lu site visits slept, %.1f ms in all; by site:",
                     (unsigned long)g_cfg.seed, (unsigned long)n, (unsigned long)g_visits.load(), (double)g_sleptUs.load() / 1000.0);
    for (unsigned s = 0; s < NSITES && k > 0 && (size_t)k < sizeof(m) - 48; s++) {
        const uint64_t c = g_sleeps[s].load();
        if (c) k += snprintf(m + k, sizeof(m) - k, " %s %lu", siteName(s), (unsigned long)c);
    }
    if (k > 0 && (size_t)k < sizeof(m) - 2) { m[k++] = '\n'; m[k] = 0; }
    out(m);
}

}  // namespace pimid_jitter

#define PIMID_JITTER(site) do { if (pimid_jitter::on()) pimid_jitter::hit(pimid_jitter::site); } while (0)

/* det_sched.cpp -- system mode: the deterministic schedule of the untimed phase (det_sched.h) */
#include "det_sched.h"
#include <algorithm>
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include "debug_jitter.h"   // debug only: PIMID_DEBUG_JITTER

namespace detsched {
namespace {
constexpr unsigned kMax = 2048;   // vCPUs: the guest's and a PE device's
enum St : uint8_t { UNSEEN = 0, RUNNABLE = 1, HALTED = 2 };
std::mutex mu;
std::condition_variable cv[kMax];
bool on = false;
unsigned nv = 0;
uint64_t turnLen = 0, ps = 1000;
Hooks H{};
St st[kMax];
uint64_t ownPs[kMax];       // a vCPU's own time (ps): when its next instruction runs
std::atomic<int> turn{-1};  // the vCPU holding the turn, -1: none
std::atomic<bool> fastOk{false};   // on, and the scheduler's state lets the holder count a block without the lock
uint64_t inTurn = 0;        // instructions of the current turn (whole blocks; written by the holder)
Stats S{};
std::atomic<uint8_t> whereV[kMax];
inline void at(unsigned v, int w) { if (v < kMax) whereV[v].store((uint8_t)w, std::memory_order_relaxed); }
/* The schedule starts once every vCPU has reported: its first idle callback (halted) or its first block (running).
 * Until then a vCPU that has not reported counts as runnable here, while QEMU's all-idle skip looks at the vCPUs
 * themselves: a halted vCPU whose thread had not reported yet let the skip move the clock to its timer, the timer's
 * interrupt was not announced (the vCPU was not in its idle wait yet), and the vCPU ran on from an own time behind the
 * clock. Which thread reported first followed host timing (a 1-PE OS-mode cell under load: two outcomes). */
bool allSeen = false;
std::condition_variable cvSeen;

/* the next turn holder: earliest own time among the vCPUs that are not halted (lower index on a tie); a vCPU not
 * seen yet counts as runnable (it reports at once: its first block or its idle callback) */
int pickLocked() {
    int best = -1;
    for (unsigned v = 0; v < nv; v++)
        if (st[v] != HALTED && (best < 0 || ownPs[v] < ownPs[best])) best = (int)v;
    return best;
}
uint64_t minOwnLocked() {
    uint64_t m = UINT64_MAX;
    for (unsigned v = 0; v < nv; v++) if (st[v] != HALTED) m = std::min(m, ownPs[v]);
    return m;
}
bool allSeenLocked() {
    if (allSeen) return true;
    for (unsigned v = 0; v < nv; v++) if (st[v] == UNSEEN) return false;
    allSeen = true;
    cvSeen.notify_all();
    return true;
}
/* the calling vCPU (it has reported) waits until every vCPU has; park: it waits inside guest code (a block's
 * callback). true: leave the block (the VM is stopping, or its code was flushed meanwhile) */
bool waitSeen(std::unique_lock<std::mutex>& lk, unsigned v, bool park) {
    if (allSeenLocked()) return false;
    at(v, 4);
    bool parked = false;
    if (park && H.park) { lk.unlock(); H.park(1); lk.lock(); parked = true; }
    bool stop = false;
    while (on && !allSeenLocked()) {
        if (H.stopping && H.stopping()) { stop = true; break; }
        cvSeen.wait_for(lk, std::chrono::milliseconds(20));
    }
    int r = 0;
    at(v, 5);
    if (parked) { lk.unlock(); PIMID_JITTER(SEEN); r = H.park(0); lk.lock(); }
    at(v, 6);
    if (stop || r) { S.restarts++; return true; }
    return false;
}
void giveTurnLocked(int t) {
    turn = t;
    if (t >= 0) cv[t].notify_one();
}
/* The guest clock follows the earliest own time of the vCPUs that run (called without the lock: the advance runs the
 * guest's timers, whose interrupts call wake()). */
void advanceClock(uint64_t targetPs) {
    if (targetPs == UINT64_MAX || !H.clockAdvance || !H.clockNow) return;
    const int64_t now = H.clockNow();
    const int64_t target = (int64_t)(targetPs / 1000);
    if (target > now) { H.clockAdvance(target - now); S.advanced += (uint64_t)(target - now); }
}
/* the calling vCPU waits until it holds the turn (or the scheduler is off); true: leave the block. park: the vCPU waits
 * inside guest code (a block's callback), where it is parked; outside it (the resume callback) it is not running */
bool waitTurn(std::unique_lock<std::mutex>& lk, unsigned v, bool park = true) {
    S.waits++;
    at(v, 1);
    lk.unlock();
    if (park && H.park) H.park(1);
    lk.lock();
    bool stop = false;
    unsigned spins = 0;
    while (on && turn.load() != (int)v) {
        if (H.stopping && H.stopping()) { stop = true; break; }
        cv[v].wait_for(lk, std::chrono::milliseconds(20));
        if (++spins == 1000 && H.warn) {   // 20 s without a turn: the schedule's state, once
            char m[1024];
            int k = snprintf(m, sizeof(m), "vCPU %u waited 20 s of wall time for its turn; ", v);
            dumpState(m + k, sizeof(m) - k);
            H.warn(m);
        }
    }
    at(v, 2);
    lk.unlock();
    PIMID_JITTER(TURN);
    const int r = (park && H.park) ? H.park(0) : 0;
    lk.lock();
    at(v, 3);
    if (stop || r) { S.restarts++; return true; }
    return false;
}
}  // namespace

void dumpState(char* m, size_t n) {
    int k = snprintf(m, n, "turn %d, %lu instructions into it; %lu instructions, %lu turns, %lu wakes, %lu idles, %lu resumes,"
                     " %lu pauses; states (U/R/H) and own times (us):", turn.load(), (unsigned long)inTurn, (unsigned long)S.insns,
                     (unsigned long)S.turns, (unsigned long)S.wakes, (unsigned long)S.idles, (unsigned long)S.resumes,
                     (unsigned long)S.pauses);
    for (unsigned u = 0; u < nv && k > 0 && (size_t)k < n - 32; u++)
        k += snprintf(m + k, n - k, " %u:%c%lu", u, "URH"[st[u]], (unsigned long)(ownPs[u] / 1000000));
}

void init(unsigned nvcpus, uint64_t turnInsns, uint64_t psPerInsn, const Hooks& h) {
    std::lock_guard<std::mutex> g(mu);
    nv = std::min(nvcpus, kMax);
    turnLen = std::max<uint64_t>(1, turnInsns);
    ps = std::max<uint64_t>(1, psPerInsn);
    H = h;
    const int64_t now = H.clockNow ? std::max<int64_t>(0, H.clockNow()) : 0;
    for (unsigned v = 0; v < nv; v++) { st[v] = UNSEEN; ownPs[v] = (uint64_t)now * 1000; }
    allSeen = false;
    turn = -1; inTurn = 0; S = Stats{};
    on = true;
    fastOk.store(true, std::memory_order_release);
}

bool active() { return fastOk.load(std::memory_order_acquire); }

void setTurn(uint64_t turnInsns) {
    std::lock_guard<std::mutex> g(mu);
    turnLen = std::max<uint64_t>(1, turnInsns);
}

bool block(unsigned v, uint32_t n) {
    /* the fast path: the holder within its turn (no other thread changes the turn while it runs) */
    if (fastOk.load(std::memory_order_acquire) && turn.load(std::memory_order_relaxed) == (int)v && st[v] == RUNNABLE &&
        __atomic_load_n(&inTurn, __ATOMIC_RELAXED) < turnLen) {
        __atomic_store_n(&inTurn, inTurn + n, __ATOMIC_RELAXED);
        __atomic_fetch_add(&S.insns, n, __ATOMIC_RELAXED);
        return false;
    }
    std::unique_lock<std::mutex> lk(mu);
    if (!on || v >= nv) return false;
    if (st[v] != RUNNABLE) {   // first sight (a vCPU running at the resume), or back from a wake the hook announced
        const bool first = st[v] == UNSEEN;
        st[v] = RUNNABLE;
        const int64_t now = H.clockNow ? H.clockNow() : 0;
        ownPs[v] = std::max(ownPs[v], (uint64_t)now * 1000);   // never behind the clock
        if (first && waitSeen(lk, v, true)) return true;
        if (!on) return false;
    }
    if (turn.load() < 0) giveTurnLocked(pickLocked());
    if (turn.load() != (int)v && waitTurn(lk, v)) return true;
    if (!on) return false;
    if (inTurn >= turnLen) {   // the turn is over before this block
        S.turns++;
        ownPs[v] += inTurn * ps;
        inTurn = 0;
        const uint64_t target = minOwnLocked();
        lk.unlock();
        advanceClock(target);   // the guest's timers due by then fire here; their wakes come back through wake()
        lk.lock();
        if (!on) return false;
        const int nxt = pickLocked();
        if (nxt != (int)v) {
            S.switches++;
            giveTurnLocked(nxt);
            if (waitTurn(lk, v)) return true;
            if (!on) return false;
        }
    }
    inTurn += n;
    S.insns += n;
    return false;
}

void idle(unsigned v) {
    PIMID_JITTER(IDLE);
    std::unique_lock<std::mutex> lk(mu);
    if (!on || v >= nv) return;
    S.idles++;
    const bool holder = turn.load() == (int)v;
    if (holder) {
        ownPs[v] += inTurn * ps;
        inTurn = 0;
    }
    const bool first = st[v] == UNSEEN;
    st[v] = HALTED;
    if (first) {   // its first report: the schedule goes on once every vCPU has reported
        waitSeen(lk, v, false);
        if (!on) return;
    }
    if (!holder && turn.load() >= 0) return;   // another vCPU holds the turn
    /* The vCPU keeps (or takes) the turn while the clock follows the others (with none left, QEMU's all-idle skip):
     * the timers due by then fire here, before any other vCPU runs, and their wakes come back through wake(). Given
     * away first, the turn's new holder would run beside them. */
    turn = (int)v;
    const uint64_t target = minOwnLocked();
    lk.unlock();
    advanceClock(target);
    lk.lock();
    if (on && turn.load() == (int)v) giveTurnLocked(pickLocked());
}

void pause(unsigned v) {
    /* the holder only (no lock): its turn is over at its next block, counted in full */
    if (!fastOk.load(std::memory_order_acquire) || turn.load(std::memory_order_relaxed) != (int)v) return;
    if (__atomic_load_n(&inTurn, __ATOMIC_RELAXED) < turnLen) __atomic_store_n(&inTurn, turnLen, __ATOMIC_RELAXED);
    __atomic_fetch_add(&S.pauses, 1, __ATOMIC_RELAXED);
}

void resume(unsigned v) {
    PIMID_JITTER(RESUME);
    std::unique_lock<std::mutex> lk(mu);
    if (!on || v >= nv || st[v] != RUNNABLE) return;   // not woken by an interrupt the hook announced: it halts again
    S.resumes++;
    if (turn.load() < 0) giveTurnLocked(pickLocked());
    if (turn.load() != (int)v) waitTurn(lk, v, false);
}

void wake(unsigned v) {
    PIMID_JITTER(WAKE);
    std::lock_guard<std::mutex> g(mu);
    if (!on || v >= nv) return;
    S.wakes++;
    if (st[v] == HALTED) {
        st[v] = RUNNABLE;
        const int64_t now = H.clockNow ? H.clockNow() : 0;
        ownPs[v] = std::max(ownPs[v], (uint64_t)now * 1000);
    }
}

void rearm(unsigned me, const bool* halted) {
    std::lock_guard<std::mutex> g(mu);
    if (me >= nv) return;
    const int64_t now = H.clockNow ? std::max<int64_t>(0, H.clockNow()) : 0;
    for (unsigned v = 0; v < nv; v++) { st[v] = halted[v] ? HALTED : RUNNABLE; ownPs[v] = (uint64_t)now * 1000; }
    st[me] = RUNNABLE;
    allSeen = true;
    turn = (int)me;
    inTurn = 0;
    on = true;
    fastOk.store(true, std::memory_order_release);
}

unsigned handover(unsigned me, unsigned* out, unsigned max, void (*take)(unsigned vcpu)) {
    PIMID_JITTER(HANDOVER);
    std::lock_guard<std::mutex> g(mu);
    unsigned k = 0;
    if (!on) return 0;
    for (unsigned v = 0; v < nv; v++)
        if ((st[v] == RUNNABLE || st[v] == UNSEEN || v == me) && k < max) out[k++] = v;
    /* the listed vCPUs are taken (credited) while every one of them still waits: a vCPU released first ran into its
     * join before its credit existed, joined uncredited, and the credit that followed was never consumed (the turn
     * holder then waited for it forever, a loaded host making the window wide) */
    if (take)
        for (unsigned i = 0; i < k; i++) take(out[i]);
    on = false;
    fastOk.store(false, std::memory_order_release);
    turn = -1;
    for (unsigned v = 0; v < nv; v++) cv[v].notify_all();
    cvSeen.notify_all();
    return k;
}

int64_t ownNs(unsigned v) {
    if (v >= nv) return 0;
    const uint64_t o = __atomic_load_n(&ownPs[v], __ATOMIC_RELAXED);
    const uint64_t t = __atomic_load_n(&inTurn, __ATOMIC_RELAXED);
    return (int64_t)((o + (turn.load(std::memory_order_relaxed) == (int)v ? t * ps : 0)) / 1000);
}

Stats stats() { std::lock_guard<std::mutex> g(mu); return S; }

int where(unsigned v) { return v < kMax ? whereV[v].load(std::memory_order_relaxed) : 0; }

uint64_t progress() {
    return __atomic_load_n(&S.insns, __ATOMIC_RELAXED) + __atomic_load_n(&S.turns, __ATOMIC_RELAXED) +
           __atomic_load_n(&S.idles, __ATOMIC_RELAXED) + __atomic_load_n(&S.wakes, __ATOMIC_RELAXED) +
           __atomic_load_n(&S.resumes, __ATOMIC_RELAXED);
}

}  // namespace detsched

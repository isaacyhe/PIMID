/** $glic$
 * Copyright (C) 2012-2015 by Massachusetts Institute of Technology
 * Copyright (C) 2010-2013 by The Board of Trustees of Stanford University
 * Copyright (C) 2011 Google Inc.
 *
 * This file is part of zsim.
 *
 * zsim is free software; you can redistribute it and/or modify it under the
 * terms of the GNU General Public License as published by the Free Software
 * Foundation, version 2.
 *
 * If you use this software in your research, we request that you reference
 * the zsim paper ("ZSim: Fast and Accurate Microarchitectural Simulation of
 * Thousand-Core Systems", Sanchez and Kozyrakis, ISCA-40, June 2013) as the
 * source of the simulator in any publications that use this software, and that
 * you send us a citation of your work.
 *
 * zsim is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "scheduler.h"
bool g_detOrder = false;
std::atomic<int64_t> g_detPending{0};
std::atomic<uint8_t> g_detCredit[MAX_THREADS];
uint64_t (*g_detClockOf)(uint32_t cid) = nullptr;
void (*g_detTurnStart)() = nullptr;
void (*g_detBeforeLeave)(uint32_t tid) = nullptr;
void (*g_twOnPhase)(uint64_t phase) = nullptr;   // (1.12.284)
uint64_t (*g_twEarliest)() = nullptr;
void (*g_twFree)() = nullptr;
bool g_detClockMode = true;
volatile uint32_t g_simStopping = 0;   // see barrier.h
uint64_t g_detShufKey[MAX_THREADS];
#include "bithacks.h"
#include <fstream>
#include <regex>
#include <sys/stat.h>
#include "config.h" // for ParseList
#include <pthread.h>
#include "process_tree.h"
#include "profile_stats.h"
#include "str.h"
#include "syscall_name.h"

//The scheduler class started simple, but at some point having it all in the header is too ridiculous. Migrate non perf-intensive calls here! (all but sync, really)

#define WATCHDOG_INTERVAL_USEC (50)

/* 1.12.18: defined by the QEMU plugin (post-ROI run to exit); false elsewhere. */
__attribute__((weak)) bool pimidPostRoiFree() { return false; }
#define WATCHDOG_MAX_MULTIPLER (40) //50us-2ms waits
#define WATCHDOG_STALL_THRESHOLD (100)

//#define DEBUG_FL(args...) info(args)
#define DEBUG_FL(args...)

//#define DEBUG_FUTEX(args...) info(args)
#define DEBUG_FUTEX(args...)

// Unlike glibc's sleep functions suck, this ensures guaranteed minimum sleep time
static void TrueSleep(uint32_t usecs) {
    struct timespec req;
    struct timespec rem;

    req.tv_sec = usecs/1000000;
    req.tv_nsec = (usecs*1000) % 1000000000;

    while (req.tv_sec != 0 || req.tv_nsec != 0) {
        int res = syscall(SYS_nanosleep, &req, &rem); //we don't call glibc's nanosleep because errno is not thread-safe in pintools.
        if (res == 0) break;
        req = rem;
        if (res != -EINTR && res != 0) panic("nanosleep() returned an unexpected error code %d", res);
        //info("nanosleep() interrupted!");
    }
}

/* Hacky way to figure out if a thread is sleeping on a certain futex.
 *
 * Uses /proc/<pid>/task/<tid>/syscall, which is only set when the process is
 * actually sleeping on the syscall, not just in the kernel (see Linux kernel
 * docs). This interface has been available since ~2008.
 */
bool IsSleepingInFutex(uint32_t linuxPid, uint32_t linuxTid, uintptr_t futexAddr) {
    std::string fname = "/proc/" + Str(linuxPid) + "/task/" + Str(linuxTid) + "/syscall";
    std::ifstream fs(fname);
    if (!fs.is_open()) {
        warn("Could not open %s", fname.c_str());
        return false;
    }

    std::stringstream ss;
    ss << fs.rdbuf();
    fs.close();

    std::vector<std::string> argList = ParseList<std::string>(ss.str());
    bool match = argList.size() >= 2 &&
        strtoul(argList[0].c_str(), nullptr, 0) == SYS_futex &&
        (uintptr_t)strtoul(argList[1].c_str(), nullptr, 0) == futexAddr;
    //info("%s | %s | SYS_futex = %d futexAddr = 0x%lx | match = %d ", ss.str().c_str(), Str(argList).c_str(), SYS_futex, futexAddr, match);
    return match;
}


/* App mode: a call that a fake leave keeps on its core (syscallLeave) and that returns by itself. The host may run it
 * slowly, as a write to a log file on a loaded node, but no simulated thread has to act before it returns. The stall
 * detector below used to force such a call off its core after about 0.2 s of wall time without a phase end, and
 * blacklisted its PC. From then on the thread left and rejoined around every such call at phases the host's timing
 * chose, which moved the program's interleaving: the MPI runtime's polling counts and the data its traffic carried
 * changed, on a loaded host only. Such a call now keeps its core until it returns; the phase waits for it as for a
 * slow instruction, and the run is the one an idle host gives. The detector still acts, as before, on a call that can
 * wait for another thread: a read or poll on a pipe or socket, an accept, a sleeping futex not marked blocking. A
 * write to a pipe, FIFO or socket can wait for its reader; it is let go after kSelfReturnBackstopNs with no phase end
 * (a reader that cannot run), with a warning. */
static const uint64_t kSelfReturnBackstopNs = 120ull * 1000 * 1000 * 1000;
enum SelfReturn { SR_NO = 0, SR_YES, SR_UNLESS_STUCK };
static SelfReturn returnsByItself(int nr, uint64_t pc, uint64_t arg0) {
    switch (nr) {
        case 35: case 230: return SR_YES;                      // nanosleep, clock_nanosleep on the host's clock
        case 202: return pc == 0x1000 + 202 ? SR_YES : SR_NO;  // a futex call that does not sleep (a wake, a changed word)
        case 0: case 1: {                                      // read, write
            struct stat st;
            if (fstat((int)arg0, &st) != 0) return SR_NO;
            if (S_ISREG(st.st_mode) || S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) return SR_YES;
            return nr == 1 ? SR_UNLESS_STUCK : SR_NO;
        }
        default: return SR_NO;
    }
}

void Scheduler::watchdogThreadFunc() {
    uint64_t lastPhase = 0;
    uint64_t selfStallNs = 0;   // when the fake leaves that return by themselves began holding the phase (0: none)
    int multiplier = 1;
    uint64_t lastMs = 0;
    uint64_t fakeLeaveStalls = 0;
    while (true) {
        TrueSleep(multiplier*WATCHDOG_INTERVAL_USEC);

        const bool term = zinfo->terminationConditionMet;   // (1.12.180): read once (see TakeBarrier in the plugin)
        if (term && pimidPostRoiFree()) {
            if (g_twFree) g_twFree();   // (1.12.284): no phase will come: the timed waits end
            continue;   // 1.12.18: the program is running to its own exit after the ROI
        }
        if (term) {
            // Synchronize to avoid racing with EndOfPhaseActions code
            // (zinfo->terminationConditionMet is set on EndOfPhaseActions,
            // which has schedLock held, we must let it finish)
            futex_lock(&schedLock);
            info("Terminating scheduler watchdog thread");
            futex_unlock(&schedLock);
            SimEnd();
        }

        //Fastpath (unlocked, benign read races, only modifies local state)
        if (lastPhase != curPhase && pendingPidCleanups.size() == 0) {
            lastPhase = curPhase;
            fakeLeaveStalls = 0;
            selfStallNs = 0;
            if (multiplier < WATCHDOG_MAX_MULTIPLER) multiplier++;
            continue;
        }

        //if (lastPhase == curPhase && scheduledThreads == outQueue.size() && !sleepQueue.empty()) info("Mult %d curPhase %ld", multiplier, curPhase);

        futex_lock(&schedLock);

        // Stall-escalation policy around synchronous NoC draining:
        //  1. While a LOCAL inline Garnet drain runs (nocInlineDrain), the
        //     frozen phase clock is legitimate -- skip escalation entirely.
        //  2. In a synchronous-NoC MPI rank, long mailbox futex waits are
        //     usually normal (a PEER process may be draining, invisible
        //     here), but a genuine cross-rank freeze also exists (observed:
        //     all 16 ranks parked at one phase for 45+ min with escalation
        //     fully suppressed). So escalate in SOFT-RESCUE mode: fire at 4x
        //     the threshold (rare), force the real leaves (breaks the
        //     freeze), but NEVER insert into the permanent blacklist -- the
        //     blacklist made every later mailbox wait pay a full leave/join
        //     (a wedging storm: 32 firings, 198s cell -> >45 min).
        static const bool syncMpiRank =
            (getenv("PIMID_MPI_RANK") != nullptr);  // detailed is always sync now
        bool skipStallEscalation = (zinfo->hierarchy.nocInlineDrain != 0);
        const uint64_t stallThreshold =
            syncMpiRank ? 4 * WATCHDOG_STALL_THRESHOLD : WATCHDOG_STALL_THRESHOLD;

        if (!skipStallEscalation &&
            lastPhase == curPhase && !fakeLeaves.empty() && (fakeLeaves.front()->th->futexJoin.action != FJA_WAKE)) {
            /* the first fake leave that may wait for another thread is the one let go; one that returns by itself
             * keeps its core (returnsByItself) */
            FakeLeaveInfo* act = nullptr;
            if (++fakeLeaveStalls >= stallThreshold) {
                const uint64_t nowNs = getNs();
                if (!selfStallNs) selfStallNs = nowNs;
                for (FakeLeaveInfo* q = fakeLeaves.front(); q && !act; q = q->next) {
                    const SelfReturn r = returnsByItself(q->syscallNumber, q->pc, q->arg0);
                    if (r == SR_NO) act = q;
                    else if (r == SR_UNLESS_STUCK && nowNs - selfStallNs > kSelfReturnBackstopNs) {
                        warn("[zsim] a write to a pipe, FIFO or socket (fd %ld) has kept its core %lu s without a phase end: "
                             "its reader may be a simulated thread that cannot run; it leaves its core",
                             (long)q->arg0, (unsigned long)((nowNs - selfStallNs) / 1000000000ull));
                        act = q;
                    }
                }
                if (!act) fakeLeaveStalls = 0;   // every one returns by itself: the phase waits for them
                else if (act != fakeLeaves.front()) { fakeLeaves.remove(act); fakeLeaves.push_front(act); }
            }
            if (act) {
                selfStallNs = 0;
                info("Detected possible stall due to fake leaves (%ld current)", fakeLeaves.size());
                // Uncomment to print all leaves
                FakeLeaveInfo* pfl = fakeLeaves.front();
                while (pfl) {
                    info(" [%d/%d] %s (%d) @ 0x%lx", getPid(pfl->th->gid), getTid(pfl->th->gid), GetSyscallName(pfl->syscallNumber), pfl->syscallNumber, pfl->pc);
                    pfl = pfl->next;
                }

                // Trigger a leave() on the first process, if the process's blacklist regex allows it
                FakeLeaveInfo* fl = fakeLeaves.front();
                ThreadInfo* th = fl->th;
                uint32_t pid = getPid(th->gid);
                uint32_t tid = getTid(th->gid);
                uint32_t cid = th->cid;

                const g_string& sbRegexStr = zinfo->procArray[pid]->getSyscallBlacklistRegex();
                std::regex sbRegex(sbRegexStr.c_str());
                if (std::regex_match(GetSyscallName(fl->syscallNumber), sbRegex)) {
                    // If this is the last leave we catch, it is the culprit for sure -> blacklist it
                    // Over time, this will blacklist every blocking syscall
                    // The root reason for being conservative though is that we don't have a sure-fire
                    // way to distinguish IO waits from truly blocking syscalls (TODO)
                    // SOFT-RESCUE (sync MPI): force the leaves but never
                    // blacklist -- mailbox waits are normal there and a
                    // blacklisted mailbox PC wedges the run.
                    if (fakeLeaves.size() == 1 && !syncMpiRank) {
                        info("Blacklisting from future fake leaves: [%d] %s @ 0x%lx | arg0 0x%lx arg1 0x%lx", pid, GetSyscallName(fl->syscallNumber), fl->pc, fl->arg0, fl->arg1);
                        blockingSyscalls[pid].insert(fl->pc);
                    }

                    uint64_t pc = fl->pc;
                    do {
                        finishFakeLeave(th);

                        futex_unlock(&schedLock);
                        leave(pid, tid, cid);
                        futex_lock(&schedLock);

                        // also do real leave for other threads blocked at the same pc ...
                        fl = fakeLeaves.front();
                        if (fl == nullptr || getPid(th->gid) != pid || fl->pc != pc)
                            break;
                        th = fl->th;
                        tid = getTid(th->gid);
                        cid = th->cid;
                        // ... until a lower bound on queue size, in order to make blacklist work
                    } while (fakeLeaves.size() > 8);
                } else {
                    info("Skipping, [%d] %s @ 0x%lx | arg0 0x%lx arg1 0x%lx does not match blacklist regex (%s)",
                            pid, GetSyscallName(fl->syscallNumber), fl->pc, fl->arg0, fl->arg1, sbRegexStr.c_str());
                }
                fakeLeaveStalls = 0;
            }
        } else {
            fakeLeaveStalls = 0;
            selfStallNs = 0;
        }

        if (lastPhase == curPhase && scheduledThreads == outQueue.size() && !sleepQueue.empty()) {
            //info("Watchdog Thread: Sleep dep detected...")
            int64_t wakeupPhase = sleepQueue.front()->wakeupPhase;
            int64_t wakeupCycles = (wakeupPhase - curPhase)*zinfo->phaseLength;
            int64_t wakeupUsec = (wakeupCycles > 0)? wakeupCycles/zinfo->freqMHz : 0;

            //info("Additional usecs of sleep %ld", wakeupUsec);
            if (wakeupUsec > 10*1000*1000) warn("Watchdog sleeping for a long time due to long sleep, %ld secs", wakeupUsec/1000/1000);

            futex_unlock(&schedLock);
            TrueSleep(WATCHDOG_INTERVAL_USEC + wakeupUsec);
            futex_lock(&schedLock);

            if (lastPhase == curPhase && scheduledThreads == outQueue.size() && !sleepQueue.empty()) {
                ThreadInfo* sth = sleepQueue.front();
                uint64_t curMs = curPhase*zinfo->phaseLength/zinfo->freqMHz/1000;
                uint64_t endMs = sth->wakeupPhase*zinfo->phaseLength/zinfo->freqMHz/1000;
                (void)curMs; (void)endMs; //make gcc happy
                if (curMs > lastMs + 1000) {
                    info("Watchdog Thread: Driving time forward to avoid deadlock on sleep (%ld -> %ld ms)", curMs, endMs);
                    lastMs += 1000;
                }
                while (sth->state == SLEEPING) {
                    idlePhases.inc();
                    callback(); //sth will eventually get woken up

                    if (futex_haswaiters(&schedLock)) {
                        //happens commonly with multiple sleepers and very contended I/O...
                        //info("Sched: Threads waiting on advance, startPhase %ld curPhase %ld", lastPhase, curPhase);
                        break;
                    }

                    if (zinfo->terminationConditionMet) {
                        info("Termination condition met inside watchdog thread loop, exiting");
                        break;
                    }
                }
                idlePeriods.inc();
                multiplier = 0;
            }
        }

        /* (1.12.284): every thread is out and a guest timed wait is armed: time moves to its deadline, as for a sleeping
         * thread above: first for that long on the host's clock (a host process may be what the wait waits for), then by
         * idle phases. Not while a join is pending: the thread that expired joins before time moves on. */
        const uint64_t twNext = g_twEarliest ? g_twEarliest() : 0;
        if (twNext && lastPhase == curPhase && scheduledThreads == outQueue.size() && g_detPending.load() == 0) {
            const int64_t wakeupCycles = ((int64_t)twNext - (int64_t)curPhase)*zinfo->phaseLength;
            const int64_t wakeupUsec = (wakeupCycles > 0)? wakeupCycles/zinfo->freqMHz : 0;
            futex_unlock(&schedLock);
            TrueSleep(WATCHDOG_INTERVAL_USEC + wakeupUsec);
            futex_lock(&schedLock);
            if (lastPhase == curPhase && scheduledThreads == outQueue.size()) {
                uint64_t n;
                while ((n = g_twEarliest()) != 0 && curPhase < n && g_detPending.load() == 0) {
                    idlePhases.inc();
                    callback();   // the wait expires at its phase (g_twOnPhase)
                    if (futex_haswaiters(&schedLock)) break;
                    if (zinfo->terminationConditionMet) break;
                }
                idlePeriods.inc();
                multiplier = 0;
            }
        }

        if (multiplier < WATCHDOG_MAX_MULTIPLER) {
            multiplier++;
        }

        lastPhase = curPhase;

        //Lazily clean state of processes that terminated abruptly
        //NOTE: For now, we rely on the process explicitly telling us that it's going to terminate.
        //We could make this self-checking by periodically checking for liveness of the processes we're supposedly running.
        //The bigger problem is that if we get SIGKILL'd, we may not even leave a consistent zsim state behind.
        while (pendingPidCleanups.size()) {
            std::pair<uint32_t, uint32_t> p = pendingPidCleanups.back();
            uint32_t pid = p.first; //the procIdx pid
            uint32_t osPid = p.second;

            std::stringstream ss;
            ss << "/proc/" << osPid;
            struct stat dummy;
            if (stat(ss.str().c_str(), &dummy) == 0) {
                info("[watchdog] Deferring cleanup of pid %d (%d), not finished yet", pid, osPid);
                break;
            }

            pendingPidCleanups.pop_back(); //must happen while we have the lock

            futex_unlock(&schedLock);
            processCleanup(pid);
            futex_lock(&schedLock);
        }

        if (terminateWatchdogThread) {
            futex_unlock(&schedLock);
            break;
        } else {
            futex_unlock(&schedLock);
        }
    }
    /* (1.12.180): no "finished" line: the loop ends only when the simulation ends (notifyTermination), and the process
     * exits right after; whether this thread printed before the exit followed the host (a line present in a few
     * runs of a cell and absent in the others) */
}

void Scheduler::threadTrampoline(void* arg) {
    Scheduler* sched = static_cast<Scheduler*>(arg);
    sched->watchdogThreadFunc();
}

void Scheduler::startWatchdogThread() {
    /* (1.12.174): announced here, by the starting thread, so the line keeps its place in the run log (printed by the new
     * thread it landed before or after the next line of the starting thread, as the host scheduled them) */
    info("Started scheduler watchdog thread");
    pthread_t watchdog_thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    pthread_create(&watchdog_thread, &attr, [](void* arg) -> void* {
        threadTrampoline(arg);
        return nullptr;
    }, this);
    pthread_attr_destroy(&attr);
    pthread_detach(watchdog_thread);
}


// Accurate join-leave implementation
void Scheduler::syscallLeave(uint32_t pid, uint32_t tid, uint32_t cid, uint64_t pc, int syscallNumber, uint64_t arg0, uint64_t arg1) {
    futex_lock(&schedLock);
    uint32_t gid = getGid(pid, tid);
    ThreadInfo* th = contexts[cid].curThread;
    assert(th->gid == gid);
    assert_msg(th->cid == cid, "%d != %d", th->cid, cid);
    assert(th->state == RUNNING);
    assert_msg(pid < blockingSyscalls.size(), "%d >= %ld?", pid, blockingSyscalls.size());

    bool blacklisted = blockingSyscalls[pid].find(pc) != blockingSyscalls[pid].end();
    if (blacklisted || th->markedForSleep) {
        DEBUG_FL("%s @ 0x%lx calling leave(), reason: %s", GetSyscallName(syscallNumber), pc, blacklisted? "blacklist" : "sleep");
        futex_unlock(&schedLock);
        leave(pid, tid, cid);
    } else {
        DEBUG_FL("%s @ 0x%lx skipping leave()", GetSyscallName(syscallNumber), pc);
        FakeLeaveInfo* si = new FakeLeaveInfo(pc, th, syscallNumber, arg0, arg1);
        fakeLeaves.push_back(si);
        futex_unlock(&schedLock);
    }
}

/* Wake/wait matching code */

// External interface, must be non-blocking
void Scheduler::notifyFutexWakeStart(uint32_t pid, uint32_t tid, uint32_t maxWakes) {
    futex_lock(&schedLock);
    ThreadInfo* th = gidMap[getGid(pid, tid)];
    DEBUG_FUTEX("[%d/%d] wakeStart max %d", pid, tid, maxWakes);
    assert(th->futexJoin.action == FJA_NONE);

    // Programs sometimes call FUTEX_WAIT with maxWakes = UINT_MAX to wake
    // everyone waiting on it; we cap to a reasonably high number to avoid
    // overflows on maxAllowedFutexWakeups
    maxWakes = MIN(maxWakes, 1<<24 /*16M wakes*/);

    maxAllowedFutexWakeups += maxWakes;
    th->futexJoin.maxWakes = maxWakes;
    futex_unlock(&schedLock);
}

void Scheduler::notifyFutexWakeEnd(uint32_t pid, uint32_t tid, uint32_t wokenUp) {
    futex_lock(&schedLock);
    ThreadInfo* th = gidMap[getGid(pid, tid)];
    DEBUG_FUTEX("[%d/%d] wakeEnd woken %d", pid, tid, wokenUp);
    th->futexJoin.action = FJA_WAKE;
    th->futexJoin.wokenUp = wokenUp;
    futex_unlock(&schedLock);
}

void Scheduler::notifyFutexWaitWoken(uint32_t pid, uint32_t tid) {
    futex_lock(&schedLock);
    ThreadInfo* th = gidMap[getGid(pid, tid)];
    DEBUG_FUTEX("[%d/%d] waitWoken", pid, tid);
    th->futexJoin = {FJA_WAIT, 0, 0};
    futex_unlock(&schedLock);
}

// Internal, called with schedLock held
void Scheduler::futexWakeJoin(ThreadInfo* th) {  // may release schedLock
    assert(th->futexJoin.action == FJA_WAKE);

    uint32_t maxWakes = th->futexJoin.maxWakes;
    uint32_t wokenUp = th->futexJoin.wokenUp;

    // Adjust allowance
    assert(maxWakes <= maxAllowedFutexWakeups);
    assert(wokenUp <= maxWakes);
    maxAllowedFutexWakeups -= (maxWakes - wokenUp);

    assert(unmatchedFutexWakeups <= maxAllowedFutexWakeups); // should panic...

    DEBUG_FUTEX("Futex wake matching %d %d", unmatchedFutexWakeups, maxAllowedFutexWakeups);

    while (true) {
        futex_unlock(&schedLock);
        uint64_t startNs = getNs();
        uint32_t iters = 0;
        while (wokenUp > unmatchedFutexWakeups) {
            TrueSleep(10*(1 + iters));  // linear backoff, start small but avoid overwhelming the OS with short sleeps
            iters++;
            uint64_t curNs = getNs();
            if (curNs - startNs > (2L<<31L) /* ~2s */) {
                futex_lock(&schedLock);
                warn("Futex wake matching failed (%d/%d) (external/ff waiters?)", unmatchedFutexWakeups, wokenUp);
                unmatchedFutexWakeups = 0;
                maxAllowedFutexWakeups -= wokenUp;
                return;
            }
        }

        futex_lock(&schedLock);

        // Recheck after acquire, may have concurrent wakes here
        if (wokenUp <= unmatchedFutexWakeups) {
            unmatchedFutexWakeups -= wokenUp;
            maxAllowedFutexWakeups -= wokenUp;
            break;
        }
    }

    DEBUG_FUTEX("Finished futex wake matching");
}

void Scheduler::futexWaitJoin(ThreadInfo* th) {
    assert(th->futexJoin.action == FJA_WAIT);
    if (unmatchedFutexWakeups >= maxAllowedFutexWakeups) {
        warn("External futex wakes? (%d/%d)", unmatchedFutexWakeups, maxAllowedFutexWakeups);
    } else {
        unmatchedFutexWakeups++;
    }
}

void Scheduler::finishFakeLeave(ThreadInfo* th) {
    assert(th->fakeLeave);
    DEBUG_FL("%s (%d)  @ 0x%lx finishFakeLeave()", GetSyscallName(th->fakeLeave->syscallNumber), th->fakeLeave->syscallNumber, th->fakeLeave->pc);
    assert_msg(th->state == RUNNING, "gid 0x%x invalid state %d", th->gid, th->state);
    FakeLeaveInfo* si = th->fakeLeave;
    fakeLeaves.remove(si);
    delete si;
    assert(th->fakeLeave == nullptr);
}

void Scheduler::waitUntilQueued(ThreadInfo* th) {
    /* (1.12.123): with a fixed thread order the barrier, not the order in which the
     * threads take the scheduler lock, decides who runs next */
    if (g_detOrder) return;
    uint64_t startNs = getNs();
    uint32_t sleepUs = 1;
    while(!IsSleepingInFutex(th->linuxPid, th->linuxTid, (uintptr_t)&schedLock)) {
        TrueSleep(sleepUs++); // linear backoff, start small but avoid overwhelming the OS with short sleeps
        uint64_t curNs = getNs();
        if (curNs - startNs > (2L<<31L) /* ~2s */) {
            warn("waitUntilQueued for pid %d tid %d timed out", getPid(th->gid), getTid(th->gid));
            return;
        }
    }
}


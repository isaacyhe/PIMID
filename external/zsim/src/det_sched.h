/* det_sched.h -- system mode: the deterministic schedule of the untimed phase.
 *
 * Under qemu-system the guest's vCPUs are host threads (MTTCG). While the guest is timed, PIMID's fixed thread order
 * runs one simulated core at a time. Before that (the untimed phase: a fast-forward to the guest's first ROI begin,
 * or the boot of a deterministic snapshot) nothing is simulated, and this scheduler takes its place:
 *   - one vCPU runs at a time, for a turn of a fixed number of guest instructions (whole blocks), then the vCPU whose
 *     own time is earliest (the lower index on a tie) runs next;
 *   - a vCPU's own time is its instruction count times a fixed time per instruction; the guest clock (owned by the
 *     plugin, QEMU patch 0010) advances to the earliest own time of the vCPUs that are not halted, so the guest's
 *     timers fire at instruction counts, never at host times;
 *   - a halted vCPU leaves the order (its idle callback); an interrupt that gives it work (QEMU's wake hook, in the
 *     waker's thread) puts it back, at the guest clock of that moment, and it takes the interrupt in its turn;
 *   - a PAUSE instruction (the spin-wait hint) ends the turn, counted in full: a CPU spinning on another lets it run.
 * Everything the vCPUs see then follows from the instruction stream, so the untimed phase repeats on every host.
 * A vCPU waiting for its turn is parked (QEMU patch 0010): it does not count as running for work that needs every
 * vCPU out of guest code. */
#ifndef PIMID_DET_SCHED_H
#define PIMID_DET_SCHED_H
#include <cstddef>
#include <cstdint>

namespace detsched {

struct Hooks {
    void (*clockAdvance)(int64_t ns);   // move the guest clock (on the calling vCPU's thread)
    int64_t (*clockNow)();              // the guest clock (ns)
    int (*park)(int begin);             // a waiting vCPU does not count as running; park(0) = 1: leave the block
    int (*stopping)();                  // the VM is stopping: a waiting vCPU leaves its wait
    void (*warn)(const char*);          // a diagnostic line (a vCPU waited 20 s for its turn), or null
};

/* nvcpus guest CPUs; a turn of turnInsns instructions; psPerInsn picoseconds of guest time per instruction */
void init(unsigned nvcpus, uint64_t turnInsns, uint64_t psPerInsn, const Hooks& h);
bool active();
/* A block of n instructions is about to run on vcpu (its thread, at the block's start). Returns once the vCPU holds
 * the turn, or once the scheduler is off. Returns true when the block must be left before it runs: the VM is
 * stopping, or the translation cache was flushed while the vCPU waited. */
bool block(unsigned vcpu, uint32_t n);
/* the vCPU halted (its idle callback; the BQL is not held) */
void idle(unsigned vcpu);
/* an interrupt gave the halted vCPU work (QEMU's wake hook: the BQL is held, in the waker's thread) */
void wake(unsigned vcpu);
/* the vCPU leaves its idle wait (QEMU's resume callback, patch 0010: the BQL is not held, the vCPU is outside guest
 * code). One that an interrupt woke waits here for its turn, so it takes the interrupt, and looks up the code it then
 * runs, in its turn and not beside the turn holder. Returns at once for a vCPU that was not woken (it halts again),
 * and when the scheduler switches off meanwhile. */
void resume(unsigned vcpu);
/* the vCPU ran PAUSE, the spin-wait hint (its thread, in the block): if it holds the turn, the turn ends at its next
 * block, counted in full (as if it had spun to the turn's end), so a CPU waiting for another lets it run at once */
void pause(unsigned vcpu);
/* The timed phase begins (on `me`, the turn holder): the scheduler switches off and every vCPU that is not halted is
 * listed in out (lowest index first; they take their first turns under the simulator's own order). take(v) runs for
 * each listed vCPU first, before any waiting vCPU leaves its wait: whatever it records (the plugin's join credit) is
 * in place before that vCPU can run. Returns how many were listed. */
unsigned handover(unsigned me, unsigned* out, unsigned max, void (*take)(unsigned vcpu) = nullptr);
/* After the ROI end the guest runs on unsimulated, and the scheduler takes over again (from the guest clock of now):
 * `me` (the CPU that ended the ROI) holds the first turn, the CPUs with halted[v] set are halted, the others
 * runnable (they wait for their turns at their next block, or in the resume callback). */
void rearm(unsigned me, const bool* halted);

/* the turn length from the next turn on (adaptive turns: shorter once the guest is ready) */
void setTurn(uint64_t turnInsns);
/* the vCPU's own time (ns): where its next instruction runs, for its own time reads (its own thread; no lock) */
int64_t ownNs(unsigned vcpu);

struct Stats {
    uint64_t turns;      // turns ended at their length
    uint64_t switches;   // turns that went to another vCPU
    uint64_t waits;      // waits for a turn
    uint64_t insns;      // instructions run under the scheduler
    uint64_t advanced;   // ns the scheduler advanced the guest clock
    uint64_t wakes, idles, restarts, resumes, pauses;
};
Stats stats();
/* the schedule's state in one line (turn, counts, each vCPU's state and own time), read without the lock */
void dumpState(char* buf, size_t n);
/* a count that grows with every instruction, turn, idle, wake and resume (read without the lock: the stall watchdog) */
uint64_t progress();
/* where the vCPU is in the schedule, for the stall watchdog's report: 0 none, 1 waiting for its turn, 2 leaving that
 * wait (unparking), 3 past it, 4 waiting for every vCPU's first report, 5 leaving that wait, 6 past it, 7 in resume,
 * 8 in idle, 9 past idle */
int where(unsigned vcpu);

}  // namespace detsched
#endif

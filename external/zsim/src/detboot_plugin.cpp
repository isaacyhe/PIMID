/* libpimid_detboot.so -- the boot of a deterministic snapshot (os_config.snapshot_deterministic).
 *
 * The guest runner loads this plugin, not the simulator, into the QEMU that boots the guest for a snapshot. With QEMU
 * patch 0010 it owns the guest clock from the start and schedules the vCPUs as the simulator's untimed phase does
 * (det_sched.h): one at a time, turns of a fixed number of instructions, the clock advanced by instruction count.
 * The boot then depends on nothing of the host. At the guest's snapshot point (magic op 3098, which guest/image/init
 * issues before it waits for a run request) every vCPU stops at its next instruction boundary and the VM pauses; the
 * runner then saves it. The same QEMU, firmware, kernel, image and machine options give the same snapshot file on
 * every host.
 *
 * Arguments: turn=<instructions> (default 100000), ps=<picoseconds per instruction> (default 1000).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <glib.h>
extern "C" {
#include <qemu/qemu-plugin.h>
}
#include "det_sched.h"

extern "C" {
QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
}

namespace {
constexpr uint64_t kSnapshotOp = 3098;   // ZSIM_MAGIC_OP_SYS_SNAPSHOT
constexpr unsigned kMaxV = 2048;   // vCPUs: the guest's and a PE device's
void (*clockAdvance)(int64_t);
int64_t (*clockStat)(int);
void (*clockOwn)();
void (*wakeHook)(void (*)(unsigned int));
int (*park)(int);
void (*restart)();
int (*stopping)();
int (*exclusive)();
void (*vmStop)();
int64_t (*detStat)(int);
void (*timeSource)(int64_t (*)(unsigned int));
uint64_t turnInsns = 100000, psPerInsn = 1000;
std::atomic<int> initState{0};
std::atomic<int> stopped{0};
std::atomic<uint64_t> exclSkips{0}, earlyLeaves{0};
struct qemu_plugin_register* rcxReg;
int64_t stopNs = -1;
unsigned stopCpu = 0;

int64_t nowNs() { return clockStat ? clockStat(2) : 0; }
void lazyInit() {
    if (initState.load(std::memory_order_acquire) == 2) return;
    int z = 0;
    if (initState.compare_exchange_strong(z, 1)) {
        detsched::Hooks h{};
        h.clockAdvance = clockAdvance;
        h.clockNow = nowNs;
        h.park = park;   // a vCPU waiting for its turn inside a block's callback does not count as running
        h.stopping = stopping;
        h.warn = [](const char* m) { char b[1100]; snprintf(b, sizeof(b), "[detboot] WARNING: %s\n", m); qemu_plugin_outs(b); };
        const unsigned n = (unsigned)(detStat(7) > 0 ? detStat(7) : 1);
        detsched::init(n, turnInsns, psPerInsn, h);
        initState.store(2, std::memory_order_release);
    } else {
        while (initState.load(std::memory_order_acquire) != 2) g_usleep(1);
    }
}
void onWake(unsigned int v) { lazyInit(); detsched::wake(v); }
void onIdle(unsigned int v, void*) { lazyInit(); detsched::idle(v); }
void onPause(unsigned int v, void*) { detsched::pause(v); }   // a spin-wait gives the turn up (det_sched.h)
void onResume(unsigned int v, void*) { lazyInit(); detsched::resume(v); }   // a woken vCPU takes its interrupt in its turn
/* the guest's time stamp counter: the reading vCPU's own time (its instruction count) */
int64_t ownTime(unsigned int v) { return initState.load(std::memory_order_acquire) == 2 ? detsched::ownNs(v) : 0; }
struct Tb { uint64_t addr; uint32_t n; };
void onBlock(unsigned int v, void* ud) {
    const Tb* tb = (const Tb*)ud;
    if (exclusive()) { exclSkips.fetch_add(1); return; }   // an instruction QEMU runs alone, every other vCPU out of guest code
    lazyInit();
    /* the block waits for its turn (parked); left before it ran (its code flushed meanwhile, or the VM stopping), it
     * is looked up again and counted when it runs */
    if (detsched::block(v, tb->n)) { earlyLeaves.fetch_add(1); restart(); }
}
void onMagic(unsigned int v, void*) {
    if (!rcxReg) return;
    GByteArray* b = g_byte_array_new();
    uint64_t rcx = 0;
    if (qemu_plugin_read_register(rcxReg, b) && b->len >= 8) memcpy(&rcx, b->data, 8);   // API 7: true on success, the value in b
    g_byte_array_free(b, TRUE);
    if (rcx != kSnapshotOp || stopped.exchange(1)) return;
    stopNs = nowNs();
    stopCpu = v;
    vmStop();   // every vCPU stops at its next instruction boundary; the VM pauses
}
void onTrans(struct qemu_plugin_tb* tb, void*) {
    const size_t n = qemu_plugin_tb_n_insns(tb);
    Tb* t = (Tb*)malloc(sizeof(Tb));   // kept: QEMU may run the block again after a flush of its own translation
    t->addr = qemu_plugin_tb_vaddr(tb);
    t->n = (uint32_t)n;
    qemu_plugin_register_vcpu_tb_exec_cb(tb, onBlock, QEMU_PLUGIN_CB_NO_REGS, t);
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn* in = qemu_plugin_tb_get_insn(tb, i);
        uint8_t bytes[3];
        const size_t sz = qemu_plugin_insn_size(in);
        if (sz == 3 && qemu_plugin_insn_data(in, bytes, 3) == 3 &&
            bytes[0] == 0x48 && bytes[1] == 0x87 && bytes[2] == 0xc9)   // xchg %rcx,%rcx: a magic op
            qemu_plugin_register_vcpu_insn_exec_cb(in, onMagic, QEMU_PLUGIN_CB_R_REGS, nullptr);
        else if (sz == 2 && qemu_plugin_insn_data(in, bytes, 2) == 2 && bytes[0] == 0xf3 && bytes[1] == 0x90)   // PAUSE
            qemu_plugin_register_vcpu_insn_exec_cb(in, onPause, QEMU_PLUGIN_CB_NO_REGS, nullptr);
    }
}
void onVcpuInit(unsigned int, void*) {
    if (rcxReg) return;
    GArray* regs = qemu_plugin_get_registers();
    for (guint i = 0; regs && i < regs->len; i++) {
        qemu_plugin_reg_descriptor* d = &g_array_index(regs, qemu_plugin_reg_descriptor, i);
        if (d->name && !strcmp(d->name, "rcx")) rcxReg = d->handle;
    }
    if (regs) g_array_free(regs, TRUE);
}
void onExit(void*) {
    const detsched::Stats d = detsched::stats();
    char m[768];
    snprintf(m, sizeof(m), "[detboot] snapshot point %s on CPU %u at guest time %" PRId64 " ns; %" PRIu64 " instructions in %" PRIu64
             " turns (%" PRIu64 " to another CPU), clock advanced %" PRIu64 " ns by instruction count, all-idle skips %" PRId64
             "; wakes %" PRIu64 ", interrupts raised outside a vCPU %" PRId64 ", work queued by another thread %" PRId64
             ", spin-wait hints that ended a turn %" PRIu64 "; parked waits %" PRId64 ", blocks left before they ran %" PRIu64
             ", translation-cache flushes %" PRId64 ", instructions run alone %" PRIu64 "\n",
             stopped.load() ? "reached" : "NOT reached", stopCpu, stopNs, d.insns, d.turns, d.switches, d.advanced, detStat(3),
             d.wakes, detStat(1), detStat(2), d.pauses, detStat(4), earlyLeaves.load(), detStat(6), exclSkips.load());
    qemu_plugin_outs(m);
}
template <class T> bool sym(T& f, const char* name) { f = (T)dlsym(RTLD_DEFAULT, name); return f != nullptr; }
}  // namespace

/* the component version stamp: pimid reads it from the file before it hands the plugin to the guest runner, and
 * refuses a plugin of another build */
#ifndef PIMID_VERSION
#error "PIMID_VERSION must be defined for the component version stamp"
#endif
extern "C" __attribute__((visibility("default"), used))
const char pimid_detboot_component_stamp[] = "@(#)PIMID_COMPONENT libpimid_detboot.so " PIMID_VERSION;

extern "C" QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t* info, int argc, char** argv) {
    if (!info || !info->system_emulation) { fprintf(stderr, "libpimid_detboot: OS mode only\n"); return -1; }
    for (int i = 0; i < argc; i++) {
        if (!strncmp(argv[i], "turn=", 5)) turnInsns = strtoull(argv[i] + 5, nullptr, 0);
        else if (!strncmp(argv[i], "ps=", 3)) psPerInsn = strtoull(argv[i] + 3, nullptr, 0);
    }
    const bool ok = sym(clockAdvance, "qemu_plugin_pimid_clock_advance") && sym(clockStat, "qemu_plugin_pimid_clock_stat") &&
                    sym(clockOwn, "qemu_plugin_pimid_clock_own") && sym(wakeHook, "qemu_plugin_pimid_wake_hook") &&
                    sym(park, "qemu_plugin_pimid_vcpu_park") && sym(restart, "qemu_plugin_pimid_vcpu_restart") &&
                    sym(stopping, "qemu_plugin_pimid_vcpu_stopping") && sym(exclusive, "qemu_plugin_pimid_vcpu_exclusive") &&
                    sym(vmStop, "qemu_plugin_pimid_vm_stop") && sym(detStat, "qemu_plugin_pimid_det_stat") &&
                    sym(timeSource, "qemu_plugin_pimid_time_source");
    if (!ok) { fprintf(stderr, "libpimid_detboot: this QEMU lacks external/qemu-patches/0010 (deterministic guest events)\n"); return -1; }
    clockOwn();
    wakeHook(onWake);
    timeSource(ownTime);
    qemu_plugin_register_vcpu_init_cb(id, onVcpuInit, nullptr);
    qemu_plugin_register_vcpu_tb_trans_cb(id, onTrans, nullptr);
    qemu_plugin_register_vcpu_idle_cb(id, onIdle, nullptr);
    qemu_plugin_register_vcpu_resume_cb(id, onResume, nullptr);
    qemu_plugin_register_atexit_cb(id, onExit, nullptr);
    char m[384];
    snprintf(m, sizeof(m), "[detboot] deterministic boot: the guest clock is the plugin's from the start; one CPU at a time, turns of %" PRIu64
             " instructions, %" PRIu64 " ps per instruction (a CPU's time stamp counter: its own time); the guest stops at its snapshot"
             " point (magic op %" PRIu64 ")\n",
             turnInsns, psPerInsn, kSnapshotOp);
    qemu_plugin_outs(m);
    return 0;
}

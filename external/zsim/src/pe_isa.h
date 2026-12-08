/** Per-ISA constants of the QEMU plugin: the guest architecture, the
 * registers the magic-op marker uses and the guest syscall numbers PIMID's
 * shared paths compare against.
 *
 * The x86-64 column holds the numbers the plugin used before the PE ISA key
 * existed, so an x86-64 run looks up the same values it compared directly.
 * The rv64/aarch64 column holds the asm-generic table (Linux's
 * include/uapi/asm-generic/unistd.h). A call the asm-generic table does not
 * define (open, stat, lstat, fork, time, ...) is -1: no guest number ever
 * equals it.
 *
 * The marker instruction: on x86-64 the magic ops are built from
 *   mov $op,%rcx ; xchg %rcx,%rcx
 * and the plugin reads %rcx (and %rdx, %rsp, %rdi) at execution time. On
 * RISC-V the same op stream is carried by the HINT
 *   addi x0, t0, 0
 * with the op code in t0: rd=x0 makes it a HINT (no architectural effect);
 * the unprivileged ISA reserves the rd=x0 HINT encodings with rs1!=x0 for
 * custom use, which is what the marker is. On AArch64 it is HINT #126
 * (0xD5032FDF), an imm7 value the Arm ARM leaves unallocated: the encoding
 * matches QEMU's HINT pattern and QEMU executes it as a NOP. The other x86
 * registers map to the guest ABI registers:
 *
 *   x86-64  rv64        aarch64     use
 *   rcx     t0 (x5)     x9          the magic op code
 *   rdx     t1 (x6)     x10         the marker's second argument (MPI params, SPM message, ...)
 *   rsp     sp (x2)     sp          the thread's stack pointer at roi_begin
 *   rdi     a0 (x10)    x0          the first integer argument (omp_set_num_threads)
 *   rdx     a2 (x12)    x2          the third integer argument (GOMP_parallel's num_threads)
 *   [rsp]   ra (x1)     x30         the return address at a runtime entry point
 *
 * The hooks write the op and argument registers themselves (t0/t1, x9/x10);
 * sp, a0/x0, a2/x2 and ra are only read by the plugin, so the guest's own use
 * of those registers is unaffected. The AArch64 registers are caller-saved
 * and are not x16/x17/x18 (the intra-procedure-call scratch registers) or
 * x29/x30 (the frame pointer and link register).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PE_ISA_H_
#define PE_ISA_H_

#include <stdint.h>
#include <stddef.h>

namespace peisa {

enum Isa {
    ISA_X86_64 = 0,
    ISA_RV64,
    ISA_AARCH64,
    ISA_UNKNOWN
};

inline const char* isaName(Isa i) {
    switch (i) {
        case ISA_X86_64: return "x86_64";
        case ISA_RV64: return "rv64";
        case ISA_AARCH64: return "aarch64";
        default: return "unknown";
    }
}

inline bool isRiscv(Isa i) { return i == ISA_RV64; }

/* The guest syscalls the plugin's shared paths treat specially. */
enum SysKind {
    SYSC_READ = 0, SYSC_WRITE, SYSC_MMAP, SYSC_MUNMAP, SYSC_CLONE, SYSC_EXIT, SYSC_EXIT_GROUP,
    SYSC_FUTEX, SYSC_SET_TID_ADDRESS, SYSC_POLL, SYSC_SELECT, SYSC_NANOSLEEP,
    SYSC_CLOCK_NANOSLEEP, SYSC_EPOLL_WAIT, SYSC_PSELECT6, SYSC_PPOLL, SYSC_EPOLL_PWAIT,
    SYSC_ACCEPT, SYSC_ACCEPT4, SYSC_RECVFROM, SYSC_RECVMSG, SYSC_SEMTIMEDOP,
    SYSC_EPOLL_PWAIT2, SYSC_FUTEX_WAITV, SYSC_LSEEK, SYSC_GETDENTS64, SYSC_CLOSE,
    SYSC_OPEN, SYSC_OPENAT, SYSC_ACCESS, SYSC_FACCESSAT, SYSC_FACCESSAT2, SYSC_STAT,
    SYSC_LSTAT, SYSC_FSTAT, SYSC_NEWFSTATAT, SYSC_STATX, SYSC_READLINK, SYSC_READLINKAT,
    SYSC_SCHED_GETAFFINITY, SYSC_SCHED_SETAFFINITY, SYSC_CLOCK_GETTIME, SYSC_GETTIMEOFDAY,
    SYSC_TIME, SYSC_TIMERFD_CREATE, SYSC_TIMERFD_SETTIME, SYSC_TIMER_CREATE, SYSC_TIMER_SETTIME,
    SYSC_COUNT
};

/* x86-64, rv64, aarch64 (the last two share asm-generic). -1: the
 * asm-generic table has no such call. */
struct SysEntry { int16_t n[3]; };
static const SysEntry kSyscalls[SYSC_COUNT] = {
    /* READ                     */ {{  0,  63,  63 }},
    /* WRITE                    */ {{  1,  64,  64 }},
    /* MMAP                     */ {{  9, 222, 222 }},
    /* MUNMAP                   */ {{ 11, 215, 215 }},
    /* CLONE                    */ {{ 56, 220, 220 }},
    /* EXIT                     */ {{ 60,  93,  93 }},
    /* EXIT_GROUP               */ {{231,  94,  94 }},
    /* FUTEX                    */ {{202,  98,  98 }},
    /* SET_TID_ADDRESS          */ {{218,  96,  96 }},
    /* POLL                     */ {{  7,  -1,  -1 }},   /* asm-generic 7 is fsetxattr: poll is absent */
    /* SELECT                   */ {{ 23,  -1,  -1 }},   /* asm-generic 23 is dup: select is absent */
    /* NANOSLEEP                */ {{ 35, 101, 101 }},
    /* CLOCK_NANOSLEEP          */ {{230, 115, 115 }},
    /* EPOLL_WAIT               */ {{232,  -1,  -1 }},   /* asm-generic has epoll_pwait only */
    /* PSELECT6                 */ {{270,  72,  72 }},
    /* PPOLL                    */ {{271,  73,  73 }},
    /* EPOLL_PWAIT              */ {{281,  22,  22 }},
    /* ACCEPT                   */ {{ 43, 202, 202 }},
    /* ACCEPT4                  */ {{288, 242, 242 }},
    /* RECVFROM                 */ {{ 45, 207, 207 }},
    /* RECVMSG                  */ {{ 47, 212, 212 }},
    /* SEMTIMEDOP               */ {{220, 192, 192 }},
    /* EPOLL_PWAIT2             */ {{441, 441, 441 }},
    /* FUTEX_WAITV              */ {{449, 449, 449 }},
    /* LSEEK                    */ {{  8,  62,  62 }},
    /* GETDENTS64               */ {{217,  61,  61 }},
    /* CLOSE                    */ {{  3,  57,  57 }},
    /* OPEN                     */ {{  2,  -1,  -1 }},   /* asm-generic: openat only */
    /* OPENAT                   */ {{257,  56,  56 }},
    /* ACCESS                   */ {{ 21,  -1,  -1 }},   /* asm-generic: faccessat only */
    /* FACCESSAT                */ {{269,  48,  48 }},
    /* FACCESSAT2               */ {{439, 439, 439 }},
    /* STAT                     */ {{  4,  -1,  -1 }},   /* asm-generic 64-bit: newfstatat only */
    /* LSTAT                    */ {{  6,  -1,  -1 }},
    /* FSTAT                     */ {{  5,  80,  80 }},
    /* NEWFSTATAT               */ {{262,  79,  79 }},
    /* STATX                    */ {{332, 291, 291 }},
    /* READLINK                 */ {{ 89,  -1,  -1 }},
    /* READLINKAT               */ {{267,  78,  78 }},
    /* SCHED_GETAFFINITY        */ {{204, 123, 123 }},
    /* SCHED_SETAFFINITY        */ {{203, 122, 122 }},
    /* CLOCK_GETTIME            */ {{228, 113, 113 }},
    /* GETTIMEOFDAY             */ {{ 96, 169, 169 }},
    /* TIME                     */ {{201,  -1,  -1 }},
    /* TIMERFD_CREATE           */ {{283,  85,  85 }},
    /* TIMERFD_SETTIME          */ {{286,  86,  86 }},
    /* TIMER_CREATE             */ {{222, 107, 107 }},
    /* TIMER_SETTIME            */ {{223, 110, 110 }},
};

inline int sysno(SysKind k, Isa i) {
    if (k < 0 || k >= SYSC_COUNT) return -1;
    return kSyscalls[k].n[(int)i < 3 ? (int)i : 0];
}

/* The kind of a guest syscall number, or SYSC_COUNT when the plugin has no
 * special handling for it. */
inline SysKind sysKind(int64_t num, Isa i) {
    for (int k = 0; k < SYSC_COUNT; k++)
        if (kSyscalls[k].n[(int)i < 3 ? (int)i : 0] == num) return (SysKind)k;
    return SYSC_COUNT;
}

inline bool sysIs(int64_t num, SysKind k, Isa i) { return num == sysno(k, i); }

/* Register names the marker path reads with qemu_plugin_get_registers(). x86:
 * %rcx/%rdx/%rsp/%rdi; RISC-V: t0/t1/sp/a0; aarch64: x9/x10/sp/x0 (the ABI
 * names QEMU's gdbstub publishes).
 *
 * arg2 is the third integer argument of the C function whose entry the
 * runtime callback sees (GOMP_parallel's num_threads): on x86-64 %rdx, on
 * RISC-V a2, on AArch64 x2. It is NOT the marker's second argument: on the
 * register-marker ISAs t1/x10 are scratch registers the hook itself writes,
 * and carry the MPI parameter block or the scratchpad message instead. ra is
 * the return-address register of an ISA that keeps it in a register (RISC-V
 * x1, AArch64 x30); x86-64 keeps it on the stack and leaves this empty. */
struct RegMap {
    const char* op;
    const char* arg;
    const char* sp;
    const char* arg0;
    const char* arg2;
    const char* ra;
};
static const RegMap kRegMap[3] = {
    {"rcx", "rdx", "rsp", "rdi", "rdx", ""},    /* x86_64 */
    {"t0", "t1", "sp", "a0", "a2", "ra"},       /* rv64 */
    {"x9", "x10", "sp", "x0", "x2", "x30"},     /* aarch64 */
};
inline const RegMap& regMap(Isa i) { return kRegMap[(int)i < 3 ? (int)i : 0]; }

/* The magic-op marker of a RISC-V guest: addi x0, t0, 0 = 0x00028013. QEMU
 * executes it as a HINT (rd=x0), and the plugin reads t0 at its execution
 * callback. */
static const uint8_t kRvMarker[4] = {0x13, 0x80, 0x02, 0x00};

inline bool isRvMarker(const uint8_t* b, size_t len) {
    return len == 4 && b[0] == kRvMarker[0] && b[1] == kRvMarker[1] &&
           b[2] == kRvMarker[2] && b[3] == kRvMarker[3];
}

/* (1.14.15) The magic-op marker of an AArch64 guest: HINT #126 = 0xD5032FDF.
 * imm7 126 (CRm:op2 = 0b1111:110) is unallocated in the Arm ARM HINT space;
 * QEMU's A64 decoder matches the whole HINT group and executes the encoding
 * as a NOP. The plugin reads x9 (the op code) and x10 (the argument) at the
 * marker's execution callback. */
static const uint8_t kA64Marker[4] = {0xdf, 0x2f, 0x03, 0xd5};

inline bool isA64Marker(const uint8_t* b, size_t len) {
    return len == 4 && b[0] == kA64Marker[0] && b[1] == kA64Marker[1] &&
           b[2] == kA64Marker[2] && b[3] == kA64Marker[3];
}

}  // namespace peisa

#endif  // PE_ISA_H_

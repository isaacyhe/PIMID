/* pimid_msg.h (1.14.27): messages between the elements of a memory device through the relays of pim.relay.
 * Each call is one operation of the element's controller; outside the simulator it does nothing and answers 0 (pimid_msg_wait then never ends). */
#ifndef PIMID_MSG_H_
#define PIMID_MSG_H_
#include <stdint.h>
#include "zsim_hooks.h"
#define PIMID_MSG_OP 2080
/* {kind, a, b, c, answer, answer2, answer3, answer4} */
static inline uint64_t pimid_msg_call(volatile uint64_t* m) {
#if defined(__x86_64__)
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"((uint64_t)PIMID_MSG_OP), "d"((uint64_t)(uintptr_t)m) : "memory");
#endif
    return m[4];
}
/* n elements (0 .. n-1) take part, and the relays begin to work: the program calls it once. Messages sent before wait in the elements' mailboxes */
static inline uint64_t pimid_msg_open(uint32_t n) { volatile uint64_t m[8] = {1, n, 0, 0, 0, 0, 0, 0}; return pimid_msg_call(m); }
/* an element sends bytes (at most 64, the message's own header included) to element dst; 0: its mailbox is full, try again, or there is no element dst */
static inline uint64_t pimid_msg_send(uint32_t dst, const void* p, uint32_t bytes) {
    volatile uint64_t m[8] = {2, dst, (uint64_t)(uintptr_t)p, bytes, 0, 0, 0, 0};
    return pimid_msg_call(m);
}
/* an element looks for what has been delivered to it, copied one after the other to p (room for max bytes, at least 64).
 * 1: *bytes and *count say what came; 0: nothing is there. The look takes no time of its own, and the element does not count as waiting.
 * *at, when given: the moment of the answer, in memory clocks after the region's begin */
static inline uint64_t pimid_msg_take(void* p, uint32_t max, uint32_t* bytes, uint32_t* count, uint64_t* at) {
    volatile uint64_t m[8] = {10, (uint64_t)(uintptr_t)p, max, 0, 0, 0, 0, 0};
    const uint64_t r = pimid_msg_call(m);
    *bytes = (uint32_t)m[5]; *count = (uint32_t)m[6];
    if (at) *at = m[7];
    return r;
}
/* as pimid_msg_take, and waits until there is something to say. 1: messages came;
 * 2: every element waits and no message exists anywhere, seen at a point of the state grid; *count is then the sum of what the elements
 * noted since the last such answer. An element that waits again without anything sent is told again at the next point.
 * The loop is kept short: its instructions are the simulation's, not the element's */
static inline uint64_t pimid_msg_wait(void* p, uint32_t max, uint32_t* bytes, uint32_t* count, uint64_t* at) {
    volatile uint64_t m[8] = {3, (uint64_t)(uintptr_t)p, max, 0, 0, 0, 0, 0};
#if defined(__x86_64__)
    __asm__ __volatile__("1: xchg %%rcx, %%rcx; cmpq $0, 32(%%rdx); je 1b" : : "c"((uint64_t)PIMID_MSG_OP), "d"((uint64_t)(uintptr_t)m) : "memory", "cc");
#endif
    *bytes = (uint32_t)m[5]; *count = (uint32_t)m[6];
    if (at) *at = m[7];
    return m[4];
}
/* a host thread takes messages to other ranks from the mailbox of a rank's relay (their bytes to p), and hands messages to a rank's
 * relay: those it has pulled, and one thread per rank. The caller pays for the loads and stores of the bytes itself. A message as {bytes, dst, src, 0} (4 x 32 bits) and its bytes; max
 * counts the messages' bytes only, so p needs 16 bytes more for each message. */
static inline uint64_t pimid_msg_pull(uint32_t rank, void* p, uint32_t max, uint32_t* count) {
    volatile uint64_t m[8] = {4, rank, (uint64_t)(uintptr_t)p, max, 0, 0, 0, 0};
    const uint64_t r = pimid_msg_call(m);
    *count = (uint32_t)m[6];
    return r;
}
static inline uint64_t pimid_msg_push(uint32_t rank, const void* p, uint32_t count) {   /* returns how many were accepted, from the first on */
    volatile uint64_t m[8] = {5, rank, (uint64_t)(uintptr_t)p, count, 0, 0, 0, 0};
    return pimid_msg_call(m);
}
/* an element notes n for the round that is running: the sum over all elements comes with the answer 2 of pimid_msg_wait */
static inline uint64_t pimid_msg_note(uint64_t n) { volatile uint64_t m[8] = {7, n, 0, 0, 0, 0, 0, 0}; return pimid_msg_call(m); }
/* pim.relay.carrier: host -- host threads carry the messages. outpull: what element pe's mailbox held when the simulated phase began, in
 * the form of pimid_msg_pull; *at: where it begins in the mailbox, in bytes since the region's begin. give: hands messages to the elements
 * they are for; they can take them from the next phase on. The caller pays for the loads and stores itself. */
static inline uint64_t pimid_msg_outpull(uint32_t pe, void* p, uint32_t max, uint32_t* count, uint64_t* at) {
    volatile uint64_t m[8] = {8, pe, (uint64_t)(uintptr_t)p, max, 0, 0, 0, 0};
    const uint64_t r = pimid_msg_call(m);
    *count = (uint32_t)m[6]; if (at) *at = m[7];
    return r;
}
static inline uint64_t pimid_msg_give(const void* p, uint32_t count) {   /* returns how many were accepted, from the first on */
    volatile uint64_t m[8] = {9, 0, (uint64_t)(uintptr_t)p, count, 0, 0, 0, 0};
    return pimid_msg_call(m);
}
/* the caller's clock in memory clocks after the region's begin, and the cycles the element has waited in pimid_msg_wait (untimed) */
static inline uint64_t pimid_msg_clock(uint64_t* waited) { volatile uint64_t m[8] = {6, 0, 0, 0, 0, 0, 0, 0}; const uint64_t r = pimid_msg_call(m); if (waited) *waited = m[5]; return r; }
/* the element the caller runs on (the messages' addresses) */
static inline uint32_t pimid_msg_self(void) { volatile uint64_t m[8] = {6, 0, 0, 0, 0, 0, 0, 0}; pimid_msg_call(m); return (uint32_t)m[6]; }
#endif

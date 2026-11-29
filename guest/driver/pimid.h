/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * pimid.h: the interface of /dev/pimid0, the driver of PIMID's PE device
 * (pimid-pe). Shared by the guest kernel's driver (drivers/misc/pimid) and
 * libpimid.
 *
 * A process opens /dev/pimid0 and creates one context on the file; the
 * context owns a fixed set of PEs (a static partition) until it is destroyed
 * or the file is closed. LAUNCH starts n PEs on a function of the calling
 * process: every PE runs in the process's address space, translating through
 * its page table. The driver pins the pages of the declared ranges until the
 * launch ends, so a PE never faults on them; the device confines the PEs to
 * the declared ranges (an access outside them ends the launch with a page
 * fault, PIMID_FAULT_ERR_RANGE in its error code). WAIT blocks until every PE
 * has ended and returns the launch's status; the first PE that faults ends
 * the launch (the others are aborted). A context belongs to the process that
 * created it: only that process launches, waits and destroys. The pins stay
 * after a launch (a pin cache): a later launch that declares the same range
 * reuses them, unless the kernel changed the range's mappings meanwhile.
 * PIN puts ranges in the cache before any launch (as a device's memory
 * registration at setup), so that the first launch finds them there.
 *
 * A launch may declare a range without its pins (PIMID_RANGE_NOPIN): the PEs
 * may reach it, through the page table, while its pages are present. That is
 * safe because the driver makes the PEs drop their translations whenever the
 * kernel invalidates the process's (an MMU notifier), before a frame is freed
 * or reused: a PE never reaches a frame the process no longer owns, pinned or
 * not. A page that goes away under such a range faults like a page that is
 * not present.
 *
 * A device in replay mode (QUERY's fault_mode) lets a PE fault on a page the
 * launch did not pin: the PE stalls, the driver resolves the fault in the
 * process's address space (and, with PIMID_FAULTS_PLACE_DEVICE, allocates
 * the page on the device's memory node), and the PE runs the access again.
 * A fault the driver cannot resolve ends the launch with PIMID_ST_FAULT.
 */
#ifndef _UAPI_LINUX_PIMID_H
#define _UAPI_LINUX_PIMID_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define PIMID_ABI_VERSION 2

struct pimid_query {
	__u32 abi_version;      /* PIMID_ABI_VERSION */
	__u32 device_version;   /* the device's interface version */
	__u32 num_pes;          /* PEs of the device */
	__u32 num_contexts;     /* contexts it can hold at once */
	__u32 free_pes;         /* PEs no context owns now */
	__u32 placement;        /* the placement level the device reports (PIMID_PLACEMENT_*) */
	__u32 units;            /* placement units (banks, ...) */
	__u32 pes_per_unit;
	__s32 mem_node[8];      /* memory nodes without CPUs (device memory), -1 after the last */
	__s32 host_node;        /* the node of the calling CPU */
	__u32 fault_mode;       /* PIMID_FAULTS_*: 0 = pin */
	__u32 unit_pages;       /* pages of one placement unit in the device's memory node (0: not known) */
	__u32 local_pfn_lo;     /* the node's first frame (unit 0 starts there) */
	__u32 local_pfn_hi;
	__u32 local_elsewhere;  /* local pages placed outside their PE's units (its units' pools were empty) */
	__u32 reserved[2];
};
#define PIMID_FAULTS_REPLAY        (1u << 0)  /* a PE's page fault is resolved and replayed */
#define PIMID_FAULTS_PLACE_DEVICE  (1u << 1)  /* the faulted pages go on the device's memory node */

#define PIMID_PLACEMENT_NONE       0
#define PIMID_PLACEMENT_CHANNEL    1
#define PIMID_PLACEMENT_RANK       2
#define PIMID_PLACEMENT_CHIP       3
#define PIMID_PLACEMENT_BANK_GROUP 4
#define PIMID_PLACEMENT_BANK       5
#define PIMID_PLACEMENT_SUBARRAY   6
#define PIMID_PLACEMENT_LOGIC_DIE  7

struct pimid_context_req {
	__u32 n_pes;            /* in: PEs wanted; 0 = every free PE */
	__u32 ctx;              /* out: the context's number */
	__u32 pe_first;         /* out: its first PE; in with PIMID_CTX_AT: the first PE wanted */
	__u32 pe_count;         /* out: its PEs */
	__u32 flags;            /* in: PIMID_CTX_* */
	__u32 reserved[3];
};
#define PIMID_CTX_AT (1u << 0)  /* the n_pes PEs from pe_first (EBUSY if one of them is taken) */

/* a range the driver pins for a launch */
struct pimid_range {
	__u64 addr;
	__u64 len;
	__u32 flags;            /* PIMID_RANGE_* */
	__u32 reserved;
};
#define PIMID_RANGE_WRITE    (1u << 0)  /* the PEs may write it */
#define PIMID_RANGE_PRESENT  (1u << 1)  /* only the pages present now: missing pages are not faulted in */
#define PIMID_RANGE_NOPIN    (1u << 2)  /* LAUNCH only: declared, not pinned (the PEs reach the pages present) */

/*
 * PE i of a launch of n_pes starts at entry in 64-bit user mode with
 *   RDI = arg, RSI = i, RDX = n_pes,
 *   RSP = stack_base + (i + 1) * stack_stride - stack_pad,
 *   FS base = fs_base (+ i * fs_stride with PIMID_LAUNCH_PER_PE_FS), GS base = gs_base,
 * and ends when it executes the instruction at exit_rip (a UD2). Any other
 * exception, a system call among them, ends the launch with PIMID_ST_FAULT.
 */
struct pimid_launch_req {
	__u64 entry;
	__u64 arg;
	__u64 exit_rip;
	__u64 stack_base;
	__u64 stack_stride;
	__u64 stack_pad;
	__u64 fs_base;
	__u64 fs_stride;
	__u64 gs_base;
	__u64 ranges;           /* user pointer to struct pimid_range[n_ranges] */
	__u32 n_ranges;
	__u32 n_pes;
	__u32 flags;            /* PIMID_LAUNCH_* */
	__u32 reserved;
};
#define PIMID_LAUNCH_PER_PE_FS (1u << 0)
#define PIMID_LAUNCH_MAPPED    (1u << 1)  /* also declare every private mapping of the process now, as PRESENT ranges */
#define PIMID_LAUNCH_NO_PIN_CACHE (1u << 2) /* unpin every cached range first: this launch pins all its ranges afresh */
/* pin the launch's ranges into the pin cache as this launch would (its declared ranges and, with PIMID_LAUNCH_MAPPED,
 * the private mappings now) and start no PE: a later launch that declares the same ranges finds them there. Made
 * before a PIM region, it gives the region's first launch the cost of a later one. */
#define PIMID_LAUNCH_PIN_ONLY  (1u << 3)
#define PIMID_MAX_RANGES       4096

struct pimid_wait_req {
	__u32 flags;            /* in: PIMID_WAIT_POLL: poll the device instead of sleeping on its interrupt */
	__u32 status;           /* out: PIMID_ST_* */
	__u32 reason;           /* out: the device's refusal reason (PIMID_ST_REFUSED) */
	__u32 fault_pe;         /* out (PIMID_ST_FAULT): the PE, its exception vector and error code */
	__u32 fault_vector;
	__u32 fault_error;
	__u64 fault_addr;       /* CR2 of a page fault */
	__u64 fault_rip;
	__u64 pinned_pages;     /* pages the launch held */
	__u32 seq;              /* launches ended in this context */
	__u32 faults;           /* out (replay mode): PE page faults the driver resolved */
	__u32 fault_pages_on_node;  /* out: pages of those on the device's memory node */
	__u32 ranges_cached;    /* out: declared ranges the launch found in the pin cache */
	__u32 ranges_pinned;    /* out: declared ranges it pinned afresh */
	__u32 reserved[1];
};
#define PIMID_WAIT_POLL (1u << 0)

/* a page fault's error code (fault_error) bit: the address is outside the launch's declared ranges */
#define PIMID_FAULT_ERR_RANGE (1u << 30)

#define PIMID_ST_IDLE     0
#define PIMID_ST_RUNNING  1
#define PIMID_ST_DONE     2
#define PIMID_ST_FAULT    3
#define PIMID_ST_ABORTED  4
#define PIMID_ST_REFUSED  5

#define PIMID_IOC_MAGIC 'P'
#define PIMID_IOC_QUERY           _IOR(PIMID_IOC_MAGIC, 1, struct pimid_query)
#define PIMID_IOC_CREATE_CONTEXT  _IOWR(PIMID_IOC_MAGIC, 2, struct pimid_context_req)
#define PIMID_IOC_DESTROY_CONTEXT _IO(PIMID_IOC_MAGIC, 3)
#define PIMID_IOC_LAUNCH          _IOW(PIMID_IOC_MAGIC, 4, struct pimid_launch_req)
#define PIMID_IOC_WAIT            _IOWR(PIMID_IOC_MAGIC, 5, struct pimid_wait_req)
/* ends the launch in progress: its PEs stop where they are; WAIT then returns PIMID_ST_ABORTED */
#define PIMID_IOC_ABORT           _IO(PIMID_IOC_MAGIC, 6)
/*
 * Local memory: the next mmap of this file (MAP_SHARED, offset 0) is memory
 * of the device's memory node in the placement units of PEs: page i of the
 * mapping, at its first touch, comes from the units of PE
 * pe_first + i / slot_pages (slot_pages 0: every page from PE pe_first).
 * A PE's units are the ones the device assigns it (units / PEs per PE, in
 * order); its pages fill them in order, its own unit (the first, where the
 * PE sits) first. The pages stay until the mapping is gone. ENODEV when the
 * guest has no device memory node.
 */
struct pimid_local_req {
	__u32 pe_first;         /* the device's PE (not the context's) */
	__u32 reserved;
	__u64 slot_pages;
};
#define PIMID_IOC_LOCAL           _IOW(PIMID_IOC_MAGIC, 7, struct pimid_local_req)

/*
 * PIN: the context pins ranges now, into its pin cache, without a launch. A
 * later launch that declares one of them with the same start, end and flags
 * finds it there (ranges_cached), unless the kernel changed its mappings in
 * between; a range the cache holds already is pinned afresh (a PRESENT range:
 * the pages present now). A launch that does not declare a cached range
 * unpins it. EBUSY while a launch runs; EINVAL for a PIMID_RANGE_NOPIN range.
 */
struct pimid_pin_req {
	__u64 ranges;           /* user pointer to struct pimid_range[n_ranges] */
	__u32 n_ranges;
	__u32 reserved;
};
#define PIMID_IOC_PIN             _IOW(PIMID_IOC_MAGIC, 8, struct pimid_pin_req)

/*
 * PLACE: the caller's pages in the ranges (their flags are not read) moved
 * into the units of the device's PE pe, its own unit first, as SE mode keeps
 * a PE's data in the PE's own memory: before a region, for the memory the PE
 * will use. Only present pages of anonymous memory that this process alone
 * maps, that nothing pins and that are not huge pages move; the rest stay
 * where they are. ENODEV when the guest has no PE-local memory.
 */
struct pimid_place_req {
	__u64 ranges;           /* user pointer to struct pimid_range[n_ranges] */
	__u32 n_ranges;
	__u32 pe;               /* the device's PE (not the context's) */
	__u32 reserved;
	__u32 pad;
	__u64 moved;            /* out: pages moved into the PE's units */
	__u64 there;            /* out: pages in its units already */
	__u64 left;             /* out: pages left where they are */
};
#define PIMID_IOC_PLACE           _IOWR(PIMID_IOC_MAGIC, 9, struct pimid_place_req)

#endif

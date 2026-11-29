/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid_pe_regs.h: the registers and launch descriptor of the pimid-pe PCI
 * device (QEMU, PIMID patches 0011-0012: include/hw/i386/pimid-pe.h holds the same
 * definitions; PIMID_PE_VERSION changes when either side changes).
 */
#ifndef PIMID_PE_REGS_H
#define PIMID_PE_REGS_H

#include <linux/types.h>

#define PIMID_PE_VENDOR_ID      0x1234
#define PIMID_PE_DEVICE_ID      0x5049
#define PIMID_PE_ID             0x44494d50  /* "PMID" */
#define PIMID_PE_VERSION        2
#define PIMID_PE_MAX_CONTEXTS   1024

#define PIMID_PE_REG_ID           0x00
#define PIMID_PE_REG_VERSION      0x04
#define PIMID_PE_REG_NUM_PES      0x08
#define PIMID_PE_REG_NUM_CTX      0x0c
#define PIMID_PE_REG_PLACEMENT    0x10
#define PIMID_PE_REG_UNITS        0x14
#define PIMID_PE_REG_PES_PER_UNIT 0x18
#define PIMID_PE_REG_FEATURES     0x1c
#define PIMID_PE_REG_LAUNCHES     0x20
#define PIMID_PE_REG_VECTORS      0x24  /* MSI-X vectors: context c signals vector c % vectors */
#define PIMID_PE_REG_UNIT_PAGES   0x28  /* pages of one placement unit in the device memory node */
#define PIMID_PE_REG_FAULT_MODE   0x2c
#define PIMID_PE_FEAT_REPLAY      (1u << 3)   /* replayable PE page faults */
#define PIMID_PE_FEAT_RANGES      (1u << 4)   /* a launch's declared ranges are enforced (PIMID_PE_DESC_RANGES) */
#define PIMID_PE_FEAT_FLUSH       (1u << 5)   /* FLUSH drops the running PEs' translations */
#define PIMID_PE_FM_REPLAY        (1u << 0)
#define PIMID_PE_FM_PLACE_DEVICE  (1u << 1)   /* place faulted pages on the device's memory node */

#define PIMID_PE_CTX_BASE         0x1000
#define PIMID_PE_CTX_STRIDE       0x100
#define PIMID_PE_CTX_DESC         0x00
#define PIMID_PE_CTX_DOORBELL     0x08
#define PIMID_PE_CTX_STATUS       0x0c
#define PIMID_PE_CTX_PE_FIRST     0x10
#define PIMID_PE_CTX_PE_COUNT     0x14
#define PIMID_PE_CTX_SEQ          0x18
#define PIMID_PE_CTX_FAULT_PE     0x1c
#define PIMID_PE_CTX_FAULT_VECTOR 0x20
#define PIMID_PE_CTX_FAULT_ERROR  0x24
#define PIMID_PE_CTX_FAULT_ADDR   0x28
#define PIMID_PE_CTX_FAULT_RIP    0x30
#define PIMID_PE_CTX_ACK          0x38
/* replay mode: the context's fault ring */
#define PIMID_PE_CTX_FAULT_RING   0x40
#define PIMID_PE_CTX_FAULT_SIZE   0x48
#define PIMID_PE_CTX_FAULT_PUT    0x4c
#define PIMID_PE_CTX_FAULT_GET    0x50
#define PIMID_PE_CTX_REPLAY       0x54
#define PIMID_PE_CTX_CANCEL       0x58
#define PIMID_PE_CTX_FAULTS       0x5c
#define PIMID_PE_CTX_FLUSH        0x60  /* both modes: the launch's running PEs drop their translations */
#define PIMID_PE_CTX_FLUSH_PEND   0x64  /* running PEs that have not yet (0: done) */
#define PIMID_PE_RP_REPLAY        1

#define PIMID_PE_DB_LAUNCH        1
#define PIMID_PE_DB_ABORT         2

#define PIMID_PE_DESC_MAGIC       0x4c4d4950  /* "PIML" */
#define PIMID_PE_DESC_PER_PE_FS   (1u << 0)
/* reserved[0]: the bus address of reserved[1] ranges (struct pimid_pe_range), sorted, apart, page aligned; a PE
 * access outside them is a page fault with PIMID_PE_FERR_RANGE (pimid.h: PIMID_FAULT_ERR_RANGE), which ends the launch */
#define PIMID_PE_DESC_RANGES      (1u << 1)
#define PIMID_PE_MAX_RANGES       8192
#define PIMID_PE_FERR_RANGE       (1u << 30)

struct pimid_pe_range {
	__le64 start;
	__le64 end;
};

/* replay mode: one record per PE page fault, written by the device */
struct pimid_pe_fault_rec {
	__le64 addr;
	__le64 rip;
	__le32 pe;
	__le32 error;
	__le32 seq;
	__le32 reserved;
};

struct pimid_pe_desc {
	__le32 magic;
	__le32 version;
	__le32 n_pes;
	__le32 flags;
	__le64 cr3;
	__le64 entry;
	__le64 arg;
	__le64 exit_rip;
	__le64 stack_base;
	__le64 stack_stride;
	__le64 stack_pad;
	__le64 fs_base;
	__le64 fs_stride;
	__le64 gs_base;
	__le64 reserved[3];
};

#endif

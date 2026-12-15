/* NVMe definitions used by the driver: controller registers, the 64-byte
 * submission queue entry, the 16-byte completion queue entry and the
 * opcodes we send. Section numbers refer to the NVMe Base Specification 2.0. */
#ifndef USPACE_NVME_H
#define USPACE_NVME_H

#include <stdint.h>
#include "vfio.h"

/* Controller registers in BAR0 (spec 3.1.4) */
#define NVME_REG_CAP   0x00	/* Controller Capabilities (64-bit) */
#define NVME_REG_VS    0x08	/* Version */
#define NVME_REG_CC    0x14	/* Controller Configuration */
#define NVME_REG_CSTS  0x1c	/* Controller Status */
#define NVME_REG_AQA   0x24	/* Admin Queue Attributes (queue sizes) */
#define NVME_REG_ASQ   0x28	/* Admin Submission Queue base address (64-bit) */
#define NVME_REG_ACQ   0x30	/* Admin Completion Queue base address (64-bit) */
#define NVME_REG_DBS   0x1000	/* first doorbell register */

#define NVME_CC_EN          (1u << 0)
#define NVME_CC_SHN_NORMAL  (1u << 14)
#define NVME_CC_IOSQES      (6u << 16)	/* SQ entry = 2^6 = 64 bytes */
#define NVME_CC_IOCQES      (4u << 20)	/* CQ entry = 2^4 = 16 bytes */
#define NVME_CSTS_RDY       (1u << 0)
#define NVME_CSTS_CFS       (1u << 1)	/* controller fatal status */
#define NVME_CSTS_SHST_MASK (3u << 2)
#define NVME_CSTS_SHST_DONE (2u << 2)

/* Admin opcodes (spec 5) */
#define NVME_ADMIN_DELETE_SQ  0x00
#define NVME_ADMIN_CREATE_SQ  0x01
#define NVME_ADMIN_DELETE_CQ  0x04
#define NVME_ADMIN_CREATE_CQ  0x05
#define NVME_ADMIN_IDENTIFY   0x06

/* NVM command set I/O opcodes (NVM Command Set spec 3) */
#define NVME_CMD_FLUSH 0x00
#define NVME_CMD_WRITE 0x01
#define NVME_CMD_READ  0x02

/* Submission queue entry: every command is 64 bytes (spec 4.2) */
struct nvme_cmd {
	uint8_t  opcode;
	uint8_t  flags;
	uint16_t cid;		/* command id, echoed back in the completion */
	uint32_t nsid;		/* namespace id */
	uint64_t rsvd;
	uint64_t mptr;
	uint64_t prp1;		/* address of the data buffer (one page) */
	uint64_t prp2;
	uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};

/* Completion queue entry: 16 bytes (spec 4.6) */
struct nvme_cpl {
	uint32_t result;
	uint32_t rsvd;
	uint16_t sq_head;	/* how far the controller consumed the SQ */
	uint16_t sq_id;
	uint16_t cid;
	uint16_t status;	/* bit 0 = phase tag, bits 15:1 = status */
};

_Static_assert(sizeof(struct nvme_cmd) == 64, "SQ entry must be 64 bytes");
_Static_assert(sizeof(struct nvme_cpl) == 16, "CQ entry must be 16 bytes");

/* One submission/completion queue pair. Both are ring buffers in DMA memory:
 * we write commands at sq_tail and ring the SQ doorbell; the controller writes
 * completions and we consume them at cq_head, then ring the CQ doorbell. */
struct nvme_queue {
	uint16_t id;
	uint16_t depth;
	struct nvme_cmd *sq;
	struct nvme_cpl *cq;
	uint64_t sq_iova, cq_iova;
	uint16_t sq_tail, cq_head;
	uint8_t phase;		/* expected phase bit of the next new completion */
	uint16_t next_cid;
	volatile uint32_t *sq_doorbell, *cq_doorbell;
};

struct nvme_ctrl {
	struct vfio_dev dev;
	uint64_t cap;
	uint32_t vs;
	struct nvme_queue admin, io;
	void *buf;		/* one 4 KiB DMA page for identify and I/O data */
	uint64_t buf_iova;
	/* from Identify */
	char model[41], serial[21], firmware[9];
	uint32_t nsid;		/* namespace we use (1) */
	uint64_t ns_blocks;	/* namespace size in logical blocks */
	uint32_t block_size;	/* bytes per logical block */
};

int nvme_open(struct nvme_ctrl *c, const char *bdf);
void nvme_close(struct nvme_ctrl *c);
/* Read/write nblocks starting at lba; nblocks * block_size must fit in 4 KiB.
 * Returns 0, or the NVMe status code (>0), or -1 on a driver error. */
int nvme_rw(struct nvme_ctrl *c, int write, uint64_t lba, uint32_t nblocks, void *data);
int nvme_flush(struct nvme_ctrl *c);

#endif

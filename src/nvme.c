/* A minimal polled NVMe driver in user space.
 *
 * Flow: reset the controller, give it an admin queue pair, enable it,
 * identify the controller and namespace 1, create one I/O queue pair,
 * then read/write blocks through it. Commands are sent one at a time
 * and completions are polled (no interrupts). */
#include "nvme.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define QUEUE_DEPTH 32
#define PAGE 4096

/* ---------------- register access ---------------- */

static uint32_t rd32(struct nvme_ctrl *c, uint32_t off)
{
	return *(volatile uint32_t *)(c->dev.bar0 + off);
}

static void wr32(struct nvme_ctrl *c, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(c->dev.bar0 + off) = v;
}

static uint64_t rd64(struct nvme_ctrl *c, uint32_t off)
{
	return rd32(c, off) | (uint64_t)rd32(c, off + 4) << 32;
}

static void wr64(struct nvme_ctrl *c, uint32_t off, uint64_t v)
{
	wr32(c, off, (uint32_t)v);
	wr32(c, off + 4, (uint32_t)(v >> 32));
}

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* CAP.TO is the worst-case time to become ready, in 500 ms units. */
static double ready_timeout(struct nvme_ctrl *c)
{
	return ((c->cap >> 24) & 0xff) * 0.5 + 1.0;
}

/* Wait until (CSTS & mask) == want. */
static int wait_csts(struct nvme_ctrl *c, uint32_t mask, uint32_t want, const char *what)
{
	double deadline = now() + ready_timeout(c);

	while ((rd32(c, NVME_REG_CSTS) & mask) != want) {
		if (rd32(c, NVME_REG_CSTS) & NVME_CSTS_CFS) {
			fprintf(stderr, "nvme: controller fatal status while waiting for %s\n", what);
			return -1;
		}
		if (now() > deadline) {
			fprintf(stderr, "nvme: timeout waiting for %s\n", what);
			return -1;
		}
		usleep(1000);
	}
	return 0;
}

/* ---------------- queues ---------------- */

static int queue_init(struct nvme_ctrl *c, struct nvme_queue *q, uint16_t id)
{
	uint32_t stride = 4u << ((c->cap >> 32) & 0xf);	/* CAP.DSTRD */

	memset(q, 0, sizeof(*q));
	q->id = id;
	q->depth = QUEUE_DEPTH;
	q->phase = 1;		/* the controller writes phase 1 on its first pass */
	q->sq = vfio_dma_alloc(&c->dev, PAGE, &q->sq_iova);
	q->cq = vfio_dma_alloc(&c->dev, PAGE, &q->cq_iova);
	if (!q->sq || !q->cq)
		return -1;
	/* Each queue has a tail doorbell (SQ) and a head doorbell (CQ). */
	q->sq_doorbell = (volatile uint32_t *)(c->dev.bar0 + NVME_REG_DBS + (2 * id) * stride);
	q->cq_doorbell = (volatile uint32_t *)(c->dev.bar0 + NVME_REG_DBS + (2 * id + 1) * stride);
	return 0;
}

/* Put a command on the submission queue, ring the doorbell and poll the
 * completion queue for its result. Returns the NVMe status (0 = success)
 * or -1 if the controller never answered. */
static int submit_and_wait(struct nvme_queue *q, struct nvme_cmd *cmd,
			   uint32_t *result)
{
	cmd->cid = q->next_cid++;
	q->sq[q->sq_tail] = *cmd;
	q->sq_tail = (q->sq_tail + 1) % q->depth;
	__sync_synchronize();	/* the entry must be in memory before the doorbell write */
	*q->sq_doorbell = q->sq_tail;

	double deadline = now() + 5.0;
	volatile struct nvme_cpl *cpl = &q->cq[q->cq_head];
	/* A new entry is recognised by its phase bit, which flips on every
	 * pass the controller makes over the ring. */
	while ((cpl->status & 1) != q->phase) {
		if (now() > deadline) {
			fprintf(stderr, "nvme: command 0x%02x timed out\n", cmd->opcode);
			return -1;
		}
	}
	__sync_synchronize();	/* read the rest of the entry only after the phase bit */

	uint16_t status = (cpl->status >> 1) & 0x7ff;	/* SCT (bits 10:8) and SC (7:0) */
	uint16_t cid = cpl->cid;
	if (result)
		*result = cpl->result;

	q->cq_head = (q->cq_head + 1) % q->depth;
	if (q->cq_head == 0)
		q->phase ^= 1;
	*q->cq_doorbell = q->cq_head;	/* tell the controller the slot is free */

	if (cid != cmd->cid) {
		fprintf(stderr, "nvme: completion for cid %u, expected %u\n", cid, cmd->cid);
		return -1;
	}
	return status;
}

static int admin(struct nvme_ctrl *c, struct nvme_cmd *cmd, const char *what)
{
	int st = submit_and_wait(&c->admin, cmd, NULL);
	if (st != 0)
		fprintf(stderr, "nvme: %s failed (status 0x%x)\n", what, st);
	return st;
}

/* ---------------- identify ---------------- */

static void copy_trimmed(char *dst, const uint8_t *src, size_t len)
{
	memcpy(dst, src, len);
	dst[len] = '\0';
	while (len > 0 && (dst[len - 1] == ' ' || dst[len - 1] == '\0'))
		dst[--len] = '\0';
}

static int identify(struct nvme_ctrl *c)
{
	const uint8_t *id = c->buf;
	struct nvme_cmd cmd = { .opcode = NVME_ADMIN_IDENTIFY, .prp1 = c->buf_iova, .cdw10 = 1 };

	/* CNS 1: Identify Controller */
	if (admin(c, &cmd, "identify controller"))
		return -1;
	copy_trimmed(c->serial, id + 4, 20);
	copy_trimmed(c->model, id + 24, 40);
	copy_trimmed(c->firmware, id + 64, 8);
	uint32_t nn;
	memcpy(&nn, id + 516, 4);	/* number of namespaces */
	if (nn < 1) {
		fprintf(stderr, "nvme: controller has no namespaces\n");
		return -1;
	}

	/* CNS 0: Identify Namespace 1 */
	c->nsid = 1;
	cmd = (struct nvme_cmd){ .opcode = NVME_ADMIN_IDENTIFY, .nsid = c->nsid, .prp1 = c->buf_iova, .cdw10 = 0 };
	if (admin(c, &cmd, "identify namespace"))
		return -1;
	memcpy(&c->ns_blocks, id + 0, 8);		/* NSZE */
	uint8_t flbas = id[26] & 0xf;			/* which LBA format is in use */
	uint32_t lbaf;
	memcpy(&lbaf, id + 128 + 4 * flbas, 4);
	c->block_size = 1u << ((lbaf >> 16) & 0xff);	/* LBADS = log2(block size) */
	if (c->ns_blocks == 0 || c->block_size < 512 || c->block_size > PAGE) {
		fprintf(stderr, "nvme: unsupported namespace (%llu blocks of %u bytes)\n",
			(unsigned long long)c->ns_blocks, c->block_size);
		return -1;
	}
	return 0;
}

/* ---------------- public API ---------------- */

int nvme_open(struct nvme_ctrl *c, const char *bdf)
{
	memset(c, 0, sizeof(*c));
	if (vfio_open(&c->dev, bdf))
		return -1;

	c->cap = rd64(c, NVME_REG_CAP);
	c->vs = rd32(c, NVME_REG_VS);
	if (!((c->cap >> 37) & 1)) {
		fprintf(stderr, "nvme: controller does not support the NVM command set\n");
		return -1;
	}
	if (((c->cap >> 48) & 0xf) != 0) {
		fprintf(stderr, "nvme: controller does not support 4 KiB pages\n");
		return -1;
	}
	if ((c->cap & 0xffff) + 1 < QUEUE_DEPTH) {
		fprintf(stderr, "nvme: queues too small (MQES)\n");
		return -1;
	}

	/* 1. Reset: disable the controller and wait until it reports not ready. */
	wr32(c, NVME_REG_CC, rd32(c, NVME_REG_CC) & ~NVME_CC_EN);
	if (wait_csts(c, NVME_CSTS_RDY, 0, "disable"))
		return -1;

	/* 2. Allocate DMA memory and tell the controller where the admin queues are. */
	c->buf = vfio_dma_alloc(&c->dev, PAGE, &c->buf_iova);
	if (!c->buf || queue_init(c, &c->admin, 0) || queue_init(c, &c->io, 1))
		return -1;
	wr32(c, NVME_REG_AQA, (QUEUE_DEPTH - 1) << 16 | (QUEUE_DEPTH - 1));
	wr64(c, NVME_REG_ASQ, c->admin.sq_iova);
	wr64(c, NVME_REG_ACQ, c->admin.cq_iova);

	/* 3. Enable: NVM command set, 4 KiB pages, 64/16-byte queue entries. */
	wr32(c, NVME_REG_CC, NVME_CC_IOSQES | NVME_CC_IOCQES | NVME_CC_EN);
	if (wait_csts(c, NVME_CSTS_RDY, NVME_CSTS_RDY, "enable"))
		return -1;

	/* 4. Find out what we are talking to. */
	if (identify(c))
		return -1;

	/* 5. Create one I/O queue pair: the CQ first, since the SQ points to it.
	 *    cdw10 = queue size - 1 (bits 31:16) | queue id; PC = physically contiguous;
	 *    interrupts stay disabled because we poll. */
	struct nvme_cmd cmd = { .opcode = NVME_ADMIN_CREATE_CQ, .prp1 = c->io.cq_iova,
				.cdw10 = (QUEUE_DEPTH - 1) << 16 | c->io.id, .cdw11 = 1 };
	if (admin(c, &cmd, "create I/O CQ"))
		return -1;
	cmd = (struct nvme_cmd){ .opcode = NVME_ADMIN_CREATE_SQ, .prp1 = c->io.sq_iova,
				 .cdw10 = (QUEUE_DEPTH - 1) << 16 | c->io.id,
				 .cdw11 = (uint32_t)c->io.id << 16 | 1 };	/* CQ id | PC */
	if (admin(c, &cmd, "create I/O SQ"))
		return -1;
	return 0;
}

int nvme_rw(struct nvme_ctrl *c, int write, uint64_t lba, uint32_t nblocks, void *data)
{
	if (nblocks == 0 || (uint64_t)nblocks * c->block_size > PAGE) {
		fprintf(stderr, "nvme: transfer must be 1..%u blocks\n", PAGE / c->block_size);
		return -1;
	}
	size_t len = (size_t)nblocks * c->block_size;
	if (write)
		memcpy(c->buf, data, len);

	struct nvme_cmd cmd = {
		.opcode = write ? NVME_CMD_WRITE : NVME_CMD_READ,
		.nsid = c->nsid,
		.prp1 = c->buf_iova,		/* one page, so PRP2 is not needed */
		.cdw10 = (uint32_t)lba,		/* starting LBA, low and high halves */
		.cdw11 = (uint32_t)(lba >> 32),
		.cdw12 = nblocks - 1,		/* number of blocks, zero-based */
	};
	int st = submit_and_wait(&c->io, &cmd, NULL);
	if (st == 0 && !write)
		memcpy(data, c->buf, len);
	return st;
}

int nvme_flush(struct nvme_ctrl *c)
{
	struct nvme_cmd cmd = { .opcode = NVME_CMD_FLUSH, .nsid = c->nsid };
	return submit_and_wait(&c->io, &cmd, NULL);
}

void nvme_close(struct nvme_ctrl *c)
{
	if (c->dev.bar0 && (rd32(c, NVME_REG_CSTS) & NVME_CSTS_RDY)) {
		/* Delete the I/O queues (SQ before its CQ), then a normal shutdown
		 * so the controller writes back anything it has cached. */
		struct nvme_cmd cmd = { .opcode = NVME_ADMIN_DELETE_SQ, .cdw10 = c->io.id };
		if (c->io.sq)
			submit_and_wait(&c->admin, &cmd, NULL);
		cmd = (struct nvme_cmd){ .opcode = NVME_ADMIN_DELETE_CQ, .cdw10 = c->io.id };
		if (c->io.cq)
			submit_and_wait(&c->admin, &cmd, NULL);
		wr32(c, NVME_REG_CC, rd32(c, NVME_REG_CC) | NVME_CC_SHN_NORMAL);
		wait_csts(c, NVME_CSTS_SHST_MASK, NVME_CSTS_SHST_DONE, "shutdown");
		wr32(c, NVME_REG_CC, 0);
	}
	vfio_close(&c->dev);
}

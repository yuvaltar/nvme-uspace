/* nvme-uspace: command-line front end for the user-space NVMe driver.
 *
 *   nvme-uspace BDF info              controller and namespace details
 *   nvme-uspace BDF read  LBA [N]     read N blocks (default 1) to stdout
 *   nvme-uspace BDF write LBA [N]     write N blocks from stdin (zero-padded)
 *   nvme-uspace BDF flush             flush the volatile write cache
 *   nvme-uspace BDF stress N          write N blocks one command at a time, read
 *                                     them back and verify (wraps the queues)
 *
 * BDF is the PCI address of an NVMe device bound to vfio-pci, e.g. 0000:00:04.0. */
#include "nvme.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int usage(void)
{
	fprintf(stderr, "usage: nvme-uspace BDF info | read LBA [N] | write LBA [N] | flush | stress N\n");
	return 2;
}

static int parse_u64(const char *s, uint64_t *out)
{
	char *end;
	if (!s || !*s || *s == '-')
		return -1;
	*out = strtoull(s, &end, 0);
	return *end ? -1 : 0;
}

/* Explain the status codes the tests expect; print others as numbers. */
static void report_status(const char *op, int st)
{
	const char *name = st == 0x080 ? "LBA Out of Range"
			 : st == 0x002 ? "Invalid Field in Command"
			 : st == 0x00b ? "Invalid Namespace or Format" : "error";
	fprintf(stderr, "%s failed: NVMe status 0x%03x (%s)\n", op, st, name);
}

/* Every block gets its own LBA number stamped in it, so a block read back
 * from the wrong place, or a stale completion, is detected. Hundreds of
 * commands in one run make the 32-entry queues wrap many times. */
static int stress(struct nvme_ctrl *c, uint64_t n)
{
	uint8_t blk[4096];
	uint64_t lba, got;

	if (n > c->ns_blocks)
		n = c->ns_blocks;
	for (lba = 0; lba < n; lba++) {
		memset(blk, (int)(lba & 0xff), c->block_size);
		memcpy(blk, &lba, sizeof(lba));
		if (nvme_rw(c, 1, lba, 1, blk))
			return fprintf(stderr, "stress: write %llu failed\n", (unsigned long long)lba), 1;
	}
	for (lba = 0; lba < n; lba++) {
		if (nvme_rw(c, 0, lba, 1, blk))
			return fprintf(stderr, "stress: read %llu failed\n", (unsigned long long)lba), 1;
		memcpy(&got, blk, sizeof(got));
		if (got != lba || blk[c->block_size - 1] != (uint8_t)(lba & 0xff))
			return fprintf(stderr, "stress: block %llu has wrong data\n", (unsigned long long)lba), 1;
	}
	printf("stress: %llu blocks written and verified (%llu commands)\n",
	       (unsigned long long)n, (unsigned long long)(2 * n));
	return 0;
}

int main(int argc, char **argv)
{
	struct nvme_ctrl c;
	uint64_t lba = 0, n = 1;
	int rc = 1;

	if (argc < 3)
		return usage();
	const char *op = argv[2];
	if (!strcmp(op, "read") || !strcmp(op, "write")) {
		if (argc < 4 || argc > 5 || parse_u64(argv[3], &lba) ||
		    (argc == 5 && parse_u64(argv[4], &n)) || n == 0 || n > 4096)
			return usage();
	} else if (!strcmp(op, "stress")) {
		if (argc != 4 || parse_u64(argv[3], &n) || n == 0 || n > 100000)
			return usage();
	} else if (strcmp(op, "info") && strcmp(op, "flush")) {
		return usage();
	}

	if (nvme_open(&c, argv[1]))
		goto out;

	if (!strcmp(op, "info")) {
		printf("model:     %s\n", c.model);
		printf("serial:    %s\n", c.serial);
		printf("firmware:  %s\n", c.firmware);
		printf("version:   %u.%u\n", c.vs >> 16, (c.vs >> 8) & 0xff);
		printf("namespace: %u, %llu blocks of %u bytes (%llu MiB)\n", c.nsid,
		       (unsigned long long)c.ns_blocks, c.block_size,
		       (unsigned long long)(c.ns_blocks * c.block_size >> 20));
		rc = 0;
	} else if (!strcmp(op, "stress")) {
		rc = stress(&c, n);
	} else if (!strcmp(op, "flush")) {
		int st = nvme_flush(&c);
		if (st)
			report_status("flush", st);
		rc = st ? 1 : 0;
	} else {
		size_t len = (size_t)n * c.block_size;
		uint8_t *data = calloc(1, len);
		if (!data)
			goto out;
		int write = !strcmp(op, "write");
		if (write) {
			size_t got = 0;
			ssize_t r;
			while (got < len && (r = read(STDIN_FILENO, data + got, len - got)) > 0)
				got += (size_t)r;
		}
		int st = nvme_rw(&c, write, lba, (uint32_t)n, data);
		if (st) {
			if (st > 0)
				report_status(op, st);
		} else {
			if (!write && fwrite(data, 1, len, stdout) != len)
				perror("stdout");
			else
				rc = 0;
		}
		free(data);
	}
out:
	nvme_close(&c);
	return rc;
}

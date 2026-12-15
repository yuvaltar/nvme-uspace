#include "vfio.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <linux/pci_regs.h>
#include <linux/vfio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define IOVA_BASE 0x10000000ull

static int fail(const char *what)
{
	fprintf(stderr, "vfio: %s: %s\n", what, strerror(errno));
	return -1;
}

/* Turn on memory decoding and bus mastering in PCI config space,
 * otherwise the device can neither answer register reads nor do DMA. */
static int enable_bus_master(struct vfio_dev *d)
{
	struct vfio_region_info cfg = { .argsz = sizeof(cfg), .index = VFIO_PCI_CONFIG_REGION_INDEX };
	uint16_t cmd;

	if (ioctl(d->device, VFIO_DEVICE_GET_REGION_INFO, &cfg) < 0)
		return fail("config region info");
	if (pread(d->device, &cmd, sizeof(cmd), cfg.offset + PCI_COMMAND) != sizeof(cmd))
		return fail("read PCI command");
	cmd |= PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
	if (pwrite(d->device, &cmd, sizeof(cmd), cfg.offset + PCI_COMMAND) != sizeof(cmd))
		return fail("write PCI command");
	return 0;
}

int vfio_open(struct vfio_dev *d, const char *bdf)
{
	char path[PATH_MAX], link[PATH_MAX];
	ssize_t n;

	memset(d, 0, sizeof(*d));
	d->container = d->group = d->device = -1;
	d->next_iova = IOVA_BASE;

	/* 1. A container holds the IOMMU address space for our DMA mappings. */
	d->container = open("/dev/vfio/vfio", O_RDWR);
	if (d->container < 0)
		return fail("open /dev/vfio/vfio");
	if (ioctl(d->container, VFIO_GET_API_VERSION) != VFIO_API_VERSION)
		return fprintf(stderr, "vfio: unknown API version\n"), -1;
	if (!ioctl(d->container, VFIO_CHECK_EXTENSION, VFIO_TYPE1_IOMMU))
		return fprintf(stderr, "vfio: no type1 IOMMU support\n"), -1;

	/* 2. The device's IOMMU group is the unit VFIO hands to user space. */
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/iommu_group", bdf);
	n = readlink(path, link, sizeof(link) - 1);
	if (n < 0)
		return fail(path);
	link[n] = '\0';
	snprintf(path, sizeof(path), "/dev/vfio/%s", basename(link));
	d->group = open(path, O_RDWR);
	if (d->group < 0)
		return fail(path);

	struct vfio_group_status st = { .argsz = sizeof(st) };
	if (ioctl(d->group, VFIO_GROUP_GET_STATUS, &st) < 0)
		return fail("group status");
	if (!(st.flags & VFIO_GROUP_FLAGS_VIABLE))
		return fprintf(stderr, "vfio: group not viable (bind all its devices to vfio-pci)\n"), -1;
	if (ioctl(d->group, VFIO_GROUP_SET_CONTAINER, &d->container) < 0)
		return fail("set container");
	if (ioctl(d->container, VFIO_SET_IOMMU, VFIO_TYPE1_IOMMU) < 0)
		return fail("set IOMMU type");

	/* 3. Get a file descriptor for the device itself. */
	d->device = ioctl(d->group, VFIO_GROUP_GET_DEVICE_FD, bdf);
	if (d->device < 0)
		return fail("get device fd");

	/* 4. Map BAR0 (the NVMe registers) into our address space. */
	struct vfio_region_info bar = { .argsz = sizeof(bar), .index = VFIO_PCI_BAR0_REGION_INDEX };
	if (ioctl(d->device, VFIO_DEVICE_GET_REGION_INFO, &bar) < 0)
		return fail("BAR0 region info");
	if (!(bar.flags & VFIO_REGION_INFO_FLAG_MMAP))
		return fprintf(stderr, "vfio: BAR0 cannot be mmapped\n"), -1;
	void *p = mmap(NULL, bar.size, PROT_READ | PROT_WRITE, MAP_SHARED, d->device, bar.offset);
	if (p == MAP_FAILED)
		return fail("mmap BAR0");
	d->bar0 = p;
	d->bar0_size = bar.size;

	return enable_bus_master(d);
}

void *vfio_dma_alloc(struct vfio_dev *d, size_t size, uint64_t *iova)
{
	size_t page = (size_t)sysconf(_SC_PAGESIZE);

	size = (size + page - 1) & ~(page - 1);
	/* Anonymous mmap memory is page aligned and zeroed. VFIO pins it,
	 * so it cannot move while the device writes to it. */
	void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) {
		fail("mmap DMA buffer");
		return NULL;
	}
	struct vfio_iommu_type1_dma_map map = {
		.argsz = sizeof(map),
		.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE,
		.vaddr = (uintptr_t)p,
		.iova = d->next_iova,
		.size = size,
	};
	if (ioctl(d->container, VFIO_IOMMU_MAP_DMA, &map) < 0) {
		fail("IOMMU map");
		munmap(p, size);
		return NULL;
	}
	*iova = d->next_iova;
	d->next_iova += size;
	return p;
}

void vfio_close(struct vfio_dev *d)
{
	if (d->bar0)
		munmap((void *)d->bar0, d->bar0_size);
	if (d->device >= 0)
		close(d->device);
	if (d->group >= 0)
		close(d->group);	/* closing the group also drops our DMA mappings */
	if (d->container >= 0)
		close(d->container);
}

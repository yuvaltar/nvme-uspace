/* Minimal VFIO helpers: give a user-space process a PCI device's registers
 * and let the device DMA into our memory through the IOMMU. */
#ifndef USPACE_VFIO_H
#define USPACE_VFIO_H

#include <stddef.h>
#include <stdint.h>

struct vfio_dev {
	int container, group, device;
	volatile uint8_t *bar0;	/* controller registers, mapped into our address space */
	size_t bar0_size;
	uint64_t next_iova;	/* bump allocator for device-visible addresses */
};

int vfio_open(struct vfio_dev *d, const char *bdf);
void vfio_close(struct vfio_dev *d);
/* Allocate zeroed, page-aligned memory and map it for device DMA.
 * Returns the CPU pointer and stores the device address (IOVA) in *iova. */
void *vfio_dma_alloc(struct vfio_dev *d, size_t size, uint64_t *iova);

#endif

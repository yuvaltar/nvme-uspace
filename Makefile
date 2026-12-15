CC      ?= gcc
CFLAGS  ?= -O2 -g -Wall -Wextra -Werror -std=gnu11
LDFLAGS ?= -static

KVER    ?= $(shell ls /lib/modules | grep -- '-generic$$' | sort -V | tail -1)
KERNEL  ?= /boot/vmlinuz-$(KVER)
MODDIR  ?= /lib/modules/$(KVER)/kernel

SRC = src/main.c src/nvme.c src/vfio.c
HDR = src/nvme.h src/vfio.h

nvme-uspace: $(SRC) $(HDR)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

test: nvme-uspace
	scripts/qemu-test.sh $(KERNEL) $(MODDIR) ./nvme-uspace

clean:
	rm -f nvme-uspace

.PHONY: test clean

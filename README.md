# nvme-uspace

A minimal **user-space NVMe driver in C**. It takes an NVMe controller away from
the kernel with **VFIO**, maps its registers into a normal process, and talks to
it directly: reset, admin queues, Identify, one I/O queue pair, and block
reads and writes. About 700 lines of commented C, no dependencies.

The same idea (drive the device from user space, skip the kernel block layer)
is what storage stacks like SPDK are built on.

```
$ nvme-uspace 0000:00:04.0 info
model:     QEMU NVMe Ctrl
serial:    uspace-test
firmware:  8.2.2
version:   1.4
namespace: 1, 131072 blocks of 512 bytes (64 MiB)

$ printf 'hello' | nvme-uspace 0000:00:04.0 write 0
$ nvme-uspace 0000:00:04.0 read 0 | head -c 5
hello
```

## How it works

| File | What it does |
|------|--------------|
| `src/vfio.c` | Opens the device's IOMMU group, `mmap`s BAR0 (the NVMe registers), enables bus mastering, and maps our buffers in the IOMMU so the device can DMA into them |
| `src/nvme.c` | The driver: controller bring-up, queues, commands |
| `src/main.c` | Command-line tool: `info`, `read`, `write`, `flush`, `stress` |

**Bring-up** (`nvme_open`), following the NVMe spec:

1. Read `CAP` (queue limits, doorbell stride, timeout) and check the controller supports the NVM command set and 4 KiB pages.
2. Clear `CC.EN` and wait for `CSTS.RDY = 0` (reset).
3. Allocate the admin submission/completion queues in DMA memory and write their sizes and addresses to `AQA`, `ASQ`, `ACQ`.
4. Set `CC.EN` (with 64-byte SQ and 16-byte CQ entries) and wait for `CSTS.RDY = 1`.
5. **Identify Controller** (model, serial, firmware) and **Identify Namespace 1** (size, block size).
6. **Create I/O Completion Queue**, then **Create I/O Submission Queue** that points to it.

**Submitting a command** (`submit_and_wait`): both queues are ring buffers.
The driver copies the 64-byte command to the SQ tail, issues a memory barrier,
and writes the new tail to the SQ **doorbell** register. It then polls the CQ
head until an entry with the expected **phase bit** appears (the controller
flips the bit on every pass over the ring, which is how new entries are told
from old ones), checks the command id and status, advances the head, flips the
expected phase on wrap-around, and writes the CQ head doorbell.

**Read/Write**: opcode `0x02`/`0x01`, namespace id, the buffer's IOVA in `PRP1`,
starting LBA in `CDW10-11`, and zero-based block count in `CDW12`. One page per
command, so `PRP2` is not needed.

**Shutdown** (`nvme_close`): delete the I/O SQ and CQ, set `CC.SHN` for a normal
shutdown and wait for `CSTS.SHST` to report it is complete.

Kept simple on purpose: polling instead of interrupts, one command in flight,
one I/O queue pair, up to 4 KiB per command.

## Tests

`make test` boots a stock Ubuntu kernel in QEMU with an emulated NVMe
controller behind an emulated Intel IOMMU, binds the controller to `vfio-pci`
and runs [`scripts/guest-test.sh`](scripts/guest-test.sh):

- Identify returns the expected model, serial and namespace size
- 1,000 writes and 1,000 reads in one run, each block stamped with its LBA (the 32-entry queues wrap and the phase bit flips many times)
- single-block and 4 KiB round trips, the last block of the namespace
- a read past the end fails with the controller's **LBA Out of Range** status; an oversized transfer is rejected
- **cross-check with the kernel driver**: rebind the controller to the kernel's `nvme` driver and read what the user-space driver wrote through `/dev/nvme0n1`, then write with the kernel and read it back from user space
- no IOMMU (DMAR) faults or kernel errors in `dmesg`
- after the guest powers off, the host checks the data is in the disk image

The same runs in GitHub Actions on every push.

## Build and run

```sh
make                                     # static binary ./nvme-uspace
make test                                # needs qemu-system-x86, busybox-static, cpio, zstd, linux-image-generic
```

On a real machine (requires an IOMMU, root, and a **spare** NVMe drive, since
binding it to `vfio-pci` takes it away from the kernel):

```sh
modprobe vfio-pci
echo vfio-pci > /sys/bus/pci/devices/0000:01:00.0/driver_override
echo 0000:01:00.0 > /sys/bus/pci/devices/0000:01:00.0/driver/unbind
echo 0000:01:00.0 > /sys/bus/pci/drivers_probe
./nvme-uspace 0000:01:00.0 info
```

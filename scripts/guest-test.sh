#!/bin/busybox sh
# Runs inside the QEMU guest as /init. The guest has one emulated NVMe
# controller at $BDF (64 MiB, 512-byte blocks) behind an emulated Intel IOMMU.
BDF=0000:00:04.0
DEV=/sys/bus/pci/devices/$BDF
BLOCKS=131072
TOOL=/nvme-uspace

/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /tmp
dmesg -n 1
# Drop boot messages so the final check sees only what happens during the tests
# (under KVM with -cpu host the kernel can warn about the host CPU at boot).
dmesg -c > /dev/null

pass=0 failed=0
ok()   { pass=$((pass + 1)); echo "ok   - $*"; }
bad()  { failed=$((failed + 1)); echo "FAIL - $*"; }
check() { desc=$1; shift; if "$@"; then ok "$desc"; else bad "$desc"; fi; }

bind() {	# bind the controller to the given driver (vfio-pci or nvme)
	[ -e $DEV/driver ] && echo $BDF > $DEV/driver/unbind
	echo "$1" > $DEV/driver_override
	echo $BDF > /sys/bus/pci/drivers_probe
}

echo "=== kernel $(uname -r)"
# Under KVM the emulated IOMMU has no interrupt remapping, and VFIO then refuses
# the device (EPERM). The driver polls and never uses interrupts, so allowing
# this in the test VM is safe.
for m in iommufd vfio vfio_iommu_type1 irqbypass vfio-pci-core vfio-pci nvme-auth nvme-core nvme; do
	args=
	[ $m = vfio_iommu_type1 ] && args=allow_unsafe_interrupts=1
	insmod /modules/$m.ko $args 2>/dev/null || { echo "insmod $m failed"; }
done
[ -d /sys/kernel/iommu_groups/0 ] && ok "IOMMU is on" || bad "no IOMMU groups (intel_iommu=on?)"
bind vfio-pci
check "controller bound to vfio-pci" [ "$(basename $(readlink $DEV/driver))" = vfio-pci ]

echo "=== identify"
$TOOL $BDF info > /tmp/info 2>&1; cat /tmp/info
check "identify controller (QEMU model, test serial)" grep -q "model: *QEMU NVMe Ctrl" /tmp/info
grep -q "serial: *uspace-test" /tmp/info || bad "serial number"
check "identify namespace ($BLOCKS blocks of 512 bytes)" grep -q "$BLOCKS blocks of 512 bytes" /tmp/info

echo "=== read/write"
check "1000 writes + 1000 reads in one run (queues wrap, phase bit flips)" sh -c "$TOOL $BDF stress 1000 | grep -q verified"
printf 'hello from user space' | $TOOL $BDF write 0
$TOOL $BDF read 0 | head -c 21 > /tmp/got
check "single block round trip" [ "$(cat /tmp/got)" = "hello from user space" ]

dd if=/dev/urandom of=/tmp/rand bs=512 count=8 2>/dev/null
$TOOL $BDF write 100 8 < /tmp/rand
$TOOL $BDF read 100 8 > /tmp/back
check "8-block (4 KiB) random round trip" cmp -s /tmp/rand /tmp/back

printf 'last block' | $TOOL $BDF write $((BLOCKS - 1))
check "last block of the namespace" [ "$($TOOL $BDF read $((BLOCKS - 1)) | head -c 10)" = "last block" ]

$TOOL $BDF read $BLOCKS > /dev/null 2> /tmp/err
check "read past the end fails with LBA Out of Range" grep -q "LBA Out of Range" /tmp/err
if $TOOL $BDF read 0 9 > /dev/null 2>&1; then bad "9-block read accepted"; else ok "transfer larger than one page is rejected"; fi
check "flush" $TOOL $BDF flush

check "write host pattern at LBA 300 (checked from the host after shutdown)" sh -c "$TOOL $BDF write 300 8 < /host-pattern"

echo "=== cross-check with the kernel's nvme driver"
bind nvme
i=0; while [ ! -b /dev/nvme0n1 ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
check "kernel nvme driver sees the namespace" [ -b /dev/nvme0n1 ]
dd if=/dev/nvme0n1 of=/tmp/kern bs=512 skip=100 count=8 2>/dev/null
check "kernel reads what the user-space driver wrote" cmp -s /tmp/rand /tmp/kern
dd if=/dev/urandom of=/tmp/rand2 bs=512 count=8 2>/dev/null
dd if=/tmp/rand2 of=/dev/nvme0n1 bs=512 seek=200 count=8 conv=fsync 2>/dev/null
bind vfio-pci
$TOOL $BDF read 200 8 > /tmp/back2
check "user-space driver reads what the kernel wrote" cmp -s /tmp/rand2 /tmp/back2

echo "=== kernel log"
if dmesg | grep -E "DMAR.*fault|BUG|WARNING|Oops|Call Trace"; then
	bad "kernel log has IOMMU faults or errors"
else
	ok "no IOMMU faults or kernel errors"
fi

echo "=== $pass passed, $failed failed"
[ $failed -eq 0 ] && echo "RESULT: PASS" || echo "RESULT: FAIL"
reboot -f

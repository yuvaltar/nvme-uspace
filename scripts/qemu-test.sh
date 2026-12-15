#!/usr/bin/env bash
# Boot a Linux kernel in QEMU with an emulated NVMe controller behind an
# emulated Intel IOMMU, run the driver tests inside it, then check the disk
# image from the host.
#
# usage: qemu-test.sh KERNEL_IMAGE MODULES_DIR NVME_USPACE_BINARY
set -euo pipefail

if [[ $# -ne 3 ]]; then
	echo "usage: $0 KERNEL_IMAGE MODULES_DIR BINARY" >&2
	exit 2
fi
KERNEL=$1 MODDIR=$2 BIN=$3
BUSYBOX=${BUSYBOX:-$(command -v busybox || echo /bin/busybox)}
here=$(dirname "$(realpath "$0")")

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
root=$work/root
mkdir -p "$root"/{bin,dev,proc,sys,modules}
cp "$BUSYBOX" "$root/bin/busybox"
cp "$BIN" "$root/nvme-uspace"
cp "$here/guest-test.sh" "$root/init"
chmod +x "$root/init"

# Modules for VFIO and for the kernel nvme driver (Ubuntu ships them zstd-compressed).
for m in iommufd vfio vfio_iommu_type1 irqbypass vfio-pci-core vfio-pci nvme-auth nvme-core nvme; do
	f=$(find "$MODDIR" -name "$m.ko*" | head -1)
	[[ -n $f ]] || { echo "module $m not found in $MODDIR" >&2; exit 2; }
	case $f in
	*.zst) zstd -qdc "$f" > "$root/modules/$m.ko" ;;
	*)     cp "$f" "$root/modules/$m.ko" ;;
	esac
done

# A known 4 KiB pattern the guest writes at LBA 300; checked in the image afterwards.
head -c 4096 /dev/urandom > "$root/host-pattern"
cp "$root/host-pattern" "$work/host-pattern"

(cd "$root" && find . | cpio -o -H newc --quiet | gzip -1) > "$work/initramfs.gz"
truncate -s 64M "$work/disk.img"

accel=(-accel tcg)
[[ -w /dev/kvm ]] && accel=(-accel kvm -cpu host)

log=$work/console.log
timeout "${QEMU_TIMEOUT:-900}" qemu-system-x86_64 "${accel[@]}" \
	-machine q35 -m 1024 -smp 2 -nographic -no-reboot \
	-device intel-iommu \
	-drive file="$work/disk.img",if=none,id=d0,format=raw \
	-device nvme,drive=d0,serial=uspace-test,addr=04.0 \
	-kernel "$KERNEL" -initrd "$work/initramfs.gz" \
	-append "console=ttyS0 intel_iommu=on panic=-1 quiet loglevel=3" | tee "$log"

status=0
grep -q "^RESULT: PASS" "$log" || status=1

echo "=== host check of the disk image"
if cmp -s "$work/host-pattern" <(dd if="$work/disk.img" bs=512 skip=300 count=8 status=none); then
	echo "ok   - data written by the user-space driver is in the disk image"
else
	echo "FAIL - disk image does not contain the pattern at LBA 300"
	status=1
fi
exit $status

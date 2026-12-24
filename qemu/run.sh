#!/bin/sh
# Boot a Linux guest whose NVMe controller is emulated by QEMU and run a script in it.
# Usage, in the image of qemu/Dockerfile: qemu/run.sh [script for the guest]
# Without a script it runs qemu/tests.sh, checks the disk image and writes results/qemu.json.
set -eu
cd "$(dirname "$0")/.."
tests=${1:-qemu/tests.sh}
work=${WORK:-/tmp/nvme-qemu}
mkdir -p "$work/root/bin"
cmake -S . -B "$work/build" -DNVMESS_BACKEND_VFIO=ON -DNVMESS_BUILD_TESTS=OFF \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXE_LINKER_FLAGS=-static > /dev/null
cmake --build "$work/build" -j4 > "$work/build.log" 2>&1 || { tail -30 "$work/build.log"; exit 1; }

kernel=$(ls /guest/boot/vmlinuz-*)
version=${kernel#/guest/boot/vmlinuz-}
root=$work/root
cp /bin/busybox "$root/bin/"
cp "$work/build/nvmeslotswap" "$root/bin/"
cp qemu/init "$root/init"; cp "$tests" "$root/tests.sh"; chmod +x "$root/init"
mkdir -p "$root/proc" "$root/sys" "$root/dev" "$root/lib/modules/$version"
modprobe -d /guest -S "$version" -a --show-depends vfio-pci vfio_iommu_type1 |
  sed -n 's/^insmod \([^ ]*\).*/\1/p' | sort -u | while read -r m; do cp "$m" "$root/lib/modules/$version/"; done
find "$root/lib/modules/$version" -name '*.xz' -exec xz -d {} +
depmod -b "$root" "$version" 2>/dev/null
(cd "$root" && find . | cpio -o -H newc 2>/dev/null) > "$work/initrd"

disk=$work/nvme.img
rm -f "$disk"; truncate -s "${DISK_MB:-64}M" "$disk"
nvme="nvme,drive=disk,serial=QEMU0001,logical_block_size=${LBA:-4096},physical_block_size=4096"
accel=tcg; cpu=max
[ -w /dev/kvm ] && accel=kvm && cpu=host
case $(uname -m) in
  aarch64) set -- qemu-system-aarch64 -machine "virt,gic-version=3,iommu=smmuv3,accel=$accel" ;;
  x86_64) set -- qemu-system-x86_64 -machine "q35,kernel-irqchip=split,accel=$accel" -device intel-iommu,intremap=on ;;
esac
# shellcheck disable=SC2086
timeout "${TIMEOUT:-600}" "$@" -cpu $cpu -smp 4 -m 1G -nographic -no-reboot -nic none \
  -kernel "$kernel" -initrd "$work/initrd" \
  -append "console=ttyAMA0 console=ttyS0 quiet panic=-1 intel_iommu=on iommu.passthrough=0" \
  -drive "file=$disk,if=none,id=disk,format=raw,cache=unsafe" -device "$nvme" ${QEMU_ARGS:-} \
  < /dev/null | tee "$work/log"

[ "$tests" = qemu/tests.sh ] || exit 0
sed -i 's/\r//g' "$work/log"
python3 qemu/collect.py "$work/log" "$disk" "${OUT:-results/qemu.json}" "$accel" "$("$1" --version | head -1)"

# Running on a PCI controller through VFIO

## In QEMU

`qemu/run.sh` runs in the image of `qemu/Dockerfile`. It builds the driver, packs it with the VFIO
modules into a small initramfs, and boots a guest whose NVMe controller QEMU emulates. In the guest,
`qemu/init` binds the controller to `vfio-pci` and runs `qemu/tests.sh`. Afterwards
`qemu/collect.py` checks the disk image and writes `results/qemu.json`.

It works on arm64 (`virt` machine with an SMMUv3) and x86-64 (`q35` with an Intel IOMMU), with KVM
if `/dev/kvm` is there. To run your own script in the guest, pass it as an argument. To see QEMU's
view of protocol errors, set `QEMU_ARGS="-trace pci_nvme_err* -trace pci_nvme_ub*"`.

QEMU 10.0 supports the Firmware Slot log page (0x03), but not Firmware Image Download (0x11), and
Identify Controller reports that firmware commands are not supported.

## On your own hardware

This has not been tried. **`io` and `swap-test` overwrite the first namespace, and `swap-test` with
an action from 0 to 3 sends a firmware image in this project's own format.** A real SSD should
refuse such an image, but do not try it on one whose data or warranty you need.

`vfio-probe` and `ident` do not write to the namespace, but they do take the controller away from
Linux, and `ident` resets it. With the IOMMU enabled:

```bash
cmake -S . -B build-vfio -DNVMESS_BACKEND_VFIO=ON && cmake --build build-vfio -j
BDF=0000:01:00.0     # from lspci; must not hold a mounted disk
echo vfio-pci > /sys/bus/pci/devices/$BDF/driver_override
echo $BDF > /sys/bus/pci/devices/$BDF/driver/unbind
echo $BDF > /sys/bus/pci/drivers_probe
GROUP=$(basename "$(readlink /sys/bus/pci/devices/$BDF/iommu_group)")
./build-vfio/nvmeslotswap ident --vfio-device $BDF --vfio-group /dev/vfio/$GROUP
```

Every device in the IOMMU group must be bound to `vfio-pci`.

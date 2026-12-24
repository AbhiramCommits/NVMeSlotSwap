# QEMU, a Linux kernel for the guest, and what is needed to build the driver.
FROM debian:trixie
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake python3 busybox-static cpio kmod ca-certificates nvme-cli \
      $(case $(dpkg --print-architecture) in arm64) echo qemu-system-arm ipxe-qemu;; amd64) echo qemu-system-x86;; esac) \
    && rm -rf /var/lib/apt/lists/*
RUN apt-get update && cd /tmp && apt-get download $(apt-cache depends linux-image-$(dpkg --print-architecture) \
      | sed -n 's/.*Depends: \(linux-image-[0-9].*\)/\1/p' | head -1) \
    && dpkg -x linux-image-*.deb /guest && rm linux-image-*.deb \
    && ln -s usr/lib /guest/lib && depmod -b /guest $(ls /guest/lib/modules)

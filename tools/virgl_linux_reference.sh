#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Build a disposable Linux initramfs with the host Mesa libraries. Choose a
# matching, readable distro kernel with a built-in serial console and virtio PCI.
set -euo pipefail
kernel_image=${1:?usage: virgl_linux_reference.sh KERNEL_IMAGE MODULE_VERSION [amd|intel]}
module_version=${2:?missing module version}
vendor=${3:-amd}
case $vendor in
  amd) iommu=amd-iommu,intremap=on,dma-remap=on ;;
  intel) iommu=intel-iommu,intremap=on ;;
  *) echo 'expected amd or intel' >&2; exit 1 ;;
esac
out=${BUILD_DIR:-build}/virgl-linux
mkdir -p "$out"
root=$(mktemp -d "$out/staging.XXXXXX")
trap 'rm -rf -- "$root"' EXIT
install_file() { install -D "$1" "$root$2"; }
install_elf() {
    install_file "$1" "$2"
    local dependency
    while read -r dependency; do
        install_file "$dependency" "$dependency"
    done < <(ldd "$1" | awk '/=> \// {print $3} /^[[:space:]]*\/.* \(/ {print $1}')
}
cc -O2 -Wall tests/virgl/linux_draw.c -o "$out/draw" $(pkg-config --cflags --libs gbm egl glesv2)
libdir=$(pkg-config --variable=libdir gbm)
install_elf "$out/draw" /draw
install_file "$(command -v busybox)" /bin/busybox
for lib in libEGL_mesa.so.0 gbm/dri_gbm.so dri/virtio_gpu_dri.so; do
    install_elf "$libdir/$lib" "$libdir/$lib"
done
install_file /usr/share/glvnd/egl_vendor.d/50_mesa.json /usr/share/glvnd/egl_vendor.d/50_mesa.json
mkdir -p "$root"/{dev,sys,proc,tmp}
cat >"$root/init" <<'INIT'
#!/bin/busybox sh
export PATH=/bin
busybox mount -t devtmpfs dev /dev
busybox mount -t sysfs sys /sys
busybox mount -t proc proc /proc
INIT
modprobe -S "$module_version" --show-depends virtio_gpu >"$out/modules"
while read -r command module _; do
    [[ $command == insmod ]] || continue
    name=$(basename "$module" .zst)
    case $module in
      *.ko.zst) zstd -dc "$module" >"$root/$name" ;;
      *.ko) cp "$module" "$root/$name" ;;
      *) echo "Unsupported module compression: $module" >&2; exit 1 ;;
    esac
    echo "busybox insmod /$name" >>"$root/init"
done <"$out/modules"
printf 'busybox sleep 1\n/draw\nbusybox poweroff -f\n' >>"$root/init"
chmod +x "$root/init"
(cd "$root" && find . -print0 | cpio --null -o -H newc --quiet) | zstd -T8 -2 -q -f -o "$out/initrd.zst"
timeout 60 build/tools/qemu-build/qemu-system-x86_64 \
    -machine q35,kernel-irqchip=split -accel kvm -cpu host -smp 2 -m 2G -vga none -nodefaults \
    -device pcie-root-port,id=gpurp,bus=pcie.0,addr=2,chassis=1 \
    -device virtio-vga-gl,bus=gpurp,iommu_platform=on -device "$iommu" \
    -display egl-headless -serial "file:$out/$vendor.log" -kernel "$kernel_image" \
    -initrd "$out/initrd.zst" -append 'console=ttyS0 rdinit=/init panic=-1' -no-reboot
grep -E 'cap set [0-9]|GL_RENDERER=' "$out/$vendor.log"
grep -F VIRGL_TEXTURE_PASS "$out/$vendor.log"

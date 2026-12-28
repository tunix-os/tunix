#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Build a disposable Linux initramfs with the host Mesa libraries. Choose a
# matching, readable distro kernel with a built-in serial console and virtio PCI.
set -euo pipefail
kernel_image=${1:?usage: virgl_linux_reference.sh KERNEL_IMAGE MODULE_VERSION [amd|intel]}
module_version=${2:?missing module version}
vendor=${3:-amd}
device=virtio-vga-gl,bus=gpurp,iommu_platform=on,xres=1920,yres=1080
hostmem=$(PYTHONPATH=tools QEMU_GPU_HOSTMEM="${VIRGL_HOSTMEM:-${QEMU_GPU_HOSTMEM:-1G}}" \
    python3 -B -c 'from qemu_platform import gpu_aperture; print(gpu_aperture("virtio-vga-gl").get("hostmem", 0))')
if [[ $hostmem != 0 ]]; then device+=",hostmem=$hostmem,blob=on"; fi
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
    done < <(LD_LIBRARY_PATH="$libdir" ldd "$1" | awk '/=> \// {print $3} /^[[:space:]]*\/.* \(/ {print $1}')
}
read -ra client_flags <<< "${VIRGL_CLIENT_FLAGS:-}"
"${CC:-cc}" -O2 -Wall "${client_flags[@]}" tests/mesa/{linux_draw,desktop}.c \
    -o "$out/draw" $(pkg-config --cflags --libs gbm egl glesv2 gl)
libdir=$(pkg-config --variable=libdir gbm)
if [[ -n ${VIRGL_MESA_PREFIX:-} ]]; then
    libdir=$(realpath -e "$VIRGL_MESA_PREFIX/lib")
fi
install_elf "$out/draw" /draw
install_file "$(command -v busybox)" /bin/busybox
for lib in libEGL_mesa.so.0 gbm/dri_gbm.so; do
    install_elf "$libdir/$lib" "$libdir/$lib"
done
# New Mesa builds can link Gallium directly without the DRI entry shim.
if [[ -f "$libdir/dri/virtio_gpu_dri.so" ]]; then
    install_elf "$libdir/dri/virtio_gpu_dri.so" "$libdir/dri/virtio_gpu_dri.so"
fi
install_file /usr/share/glvnd/egl_vendor.d/50_mesa.json /usr/share/glvnd/egl_vendor.d/50_mesa.json
mkdir -p "$root"/{dev,sys,proc,tmp}
cat >"$root/init" <<'INIT'
#!/bin/busybox sh
export PATH=/bin
busybox mount -t devtmpfs dev /dev
busybox mount -t sysfs sys /sys
busybox mount -t proc proc /proc
INIT
printf "export LD_LIBRARY_PATH='%s'\n" "$libdir" >>"$root/init"
if [[ -d $module_version ]]; then
    # Also accept a matching extracted distro module tree, without installing it.
    for module in virtio_dma_buf virtio-gpu; do
        printf 'insmod %s\n' "$module_version/$module.ko"
    done >"$out/modules"
else
    modprobe -S "$module_version" --show-depends virtio_gpu >"$out/modules"
fi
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
launcher=(timeout 120)
cpu=(-cpu host,migratable=off -smp 2)
if [[ ${VIRGL_BENCHMARK:-0} == 1 ]]; then
    launcher=(python3 -B tools/virgl/linux.py "$out/$vendor.log")
    cpu=()
    printf 'echo VIRGL_READY\nbusybox sleep 1\n/draw --benchmark\nbusybox sleep 1\n' >>"$root/init"
else
    printf 'busybox sleep 1\n/draw\n' >>"$root/init"
fi
echo 'busybox poweroff -f' >>"$root/init"
chmod +x "$root/init"
(cd "$root" && find . -print0 | cpio --null -o -H newc --quiet) | zstd -T8 -2 -q -f -o "$out/initrd.zst"
# Allocate large 64-bit PCI windows with the same firmware as the Tunix guest.
firmware=(-drive "if=pflash,format=raw,unit=0,readonly=on,file=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
          -drive "if=pflash,format=raw,unit=1,snapshot=on,file=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}")
"${launcher[@]}" build/tools/qemu-build/qemu-system-x86_64 \
    -machine q35,kernel-irqchip=split -accel kvm "${cpu[@]}" -m 8G -vga none -nodefaults \
    -device pcie-root-port,id=gpurp,bus=pcie.0,addr=2,chassis=1 \
    -device "$device" -device "$iommu" \
    "${firmware[@]}" -display egl-headless -serial "file:$out/$vendor.log" -kernel "$kernel_image" \
    -initrd "$out/initrd.zst" -append 'console=ttyS0 rdinit=/init panic=-1' -no-reboot
grep -E 'cap set [0-9]|GL_RENDERER=|^VA ' "$out/$vendor.log"
grep -F VIRGL_TEXTURE_PASS "$out/$vendor.log"
if [[ ${VIRGL_BENCHMARK:-0} == 1 ]]; then
    python3 -B tools/virgl/stats.py "$out/$vendor.log"
fi

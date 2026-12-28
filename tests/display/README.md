# Two accelerated GPU providers

The optional VT-d guest test runs a second VirGL device in a separate QEMU
process. Each process owns its own renderer. VFIO-user exports the second
device over a private Unix socket and the guest still negotiates protected
DMA and MSI-X. Ordinary multi-GPU tests need only the usual Tunix QEMU.

Build a second copy of the pinned QEMU with
`--enable-vfio-user-server --enable-opengl --enable-virglrenderer` and KVM.
Use the QEMU subproject's libvfio-user revision
`4d9f663450fa80ff375612dbbafe073700e3d3d8`. The fixture needs two changes
to this revision. Installing an MSI-X trigger eventfd must enable delivery,
and a VT-d range invalidation must remove every enclosed mapping. The patch
preflights the whole interval and rejects partial overlap before modifying any
registration. Dirty-bitmap unmaps keep their original semantics. The fixture's
GPU uses vector zero.

From the Tunix root, with Meson, Ninja and the libvfio-user build dependencies
available, build a private copy for this test:

```sh
mkdir -p build/display-fixture/source
git -C qemu/subprojects/libvfio-user archive 4d9f663450fa80ff375612dbbafe073700e3d3d8 |
    tar -x -C build/display-fixture/source
patch -d build/display-fixture/source -p1 < tests/display/vfio-user-range-irq.patch
meson setup build/display-fixture/lib build/display-fixture/source
ninja -C build/display-fixture/lib lib/libvfio-user.so.0.0.1
LD_LIBRARY_PATH="$PWD/build/display-fixture/lib/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    make -j32 test-display-multiple-uefi QEMU_VIRGL=1 IOMMU_TEST_VENDOR=intel \
    DISPLAY_VFIO_GPU_SERVER="$PWD/build/display-vfu-qemu/qemu-system-x86_64"
```

The guest must open both exact render endpoints, reject a foreign allocation
while both contexts are live, restart the selected driver,
and transfer the terminal to the surviving GPU. The test repeats with reversed
PCI port order.

During firmware probing, QEMU can report a run of rejected byte reads at
BAR 2 offsets `0x00` to `0x7f`. [OVMF probes for a VGA EDID block there](https://github.com/tianocore/edk2/blob/master/OvmfPkg/QemuVideoDxe/Initialize.c#L287-L320).
QEMU's `hw/display/virtio-vga.c` leaves that legacy block unmapped. The
Tunix driver queries EDID over the VirtIO control queue. Investigate other
offsets and any DMA map or unmap failures separately.

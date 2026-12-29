// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_provider.hpp>
#include <kernel/edu_policy.hpp>
#include <kernel/audio_policy.hpp>
#include <kernel/virtio_gpu_policy.hpp>
#include <kernel/nic_policy.hpp>
#include <kernel/rtl8169_policy.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/virtual_memory.hpp>

namespace kernel::device {
const Provider& e1000e_provider();
const Provider& rtl8169_provider();
const Provider& virtio_net_provider();
const Provider& virtio_gpu_provider();
const Provider& virtio_sound_provider();
const Provider& hda_provider(const DevicePolicy&);

namespace {
bool edu_quiescent(volatile uint32_t* words) {
    return !(reinterpret_cast<volatile uint64_t*>(words)[0x98 / 8] & 1) && !(words[0x20 / 4] & 1);
}

bool edu_drain(volatile uint32_t* words) {
    const auto deadline = clock::now() + 2000000000;
    do {
        if (edu_quiescent(words)) {
            return true;
        }
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}

bool edu_readback(volatile uint32_t* words) {
    asm volatile("mfence" ::: "memory");
    const auto identity = words[0];
    asm volatile("mfence" ::: "memory");
    return identity == 0x010000ed;
}

void edu_ack(volatile uint32_t* words) {
    words[0x64 / 4] = ~0u;
}

bool edu_sanitize(volatile uint32_t* words, uint64_t physical, const QueueGeometry&) {
    if (!edu_drain(words)) {
        return false;
    }
    auto* bytes = static_cast<volatile uint8_t*>(memory::physical_pointer({physical}));
    for (unsigned i = 0; i < 4096; ++i) {
        bytes[i] = 0;
    }
    words[0x20 / 4] = 0;
    edu_ack(words);
    auto* r = reinterpret_cast<volatile uint64_t*>(words);
    r[0x80 / 8] = 0x1000;
    r[0x88 / 8] = 0x40000;
    r[0x90 / 8] = 4096;
    r[0x98 / 8] = 1;
    return edu_drain(words);
}

void noop(volatile uint32_t*) {}

bool edu_pending(volatile uint32_t* words) {
    return words[0x24 / 4] != 0;
}

bool unsupported(volatile uint32_t*, uint64_t, const QueueGeometry&) {
    return false;
}

const Provider edu_provider{DriverClass::diagnostic,
                            "/usr/libexec/drivers/edu-drv",
                            &edu::policy,
                            1u << 20,
                            1,
                            edu_quiescent,
                            edu_readback,
                            edu_drain,
                            edu_sanitize,
                            noop,
                            noop,
                            noop,
                            edu_pending,
                            edu_ack,
                            unsupported,
                            nullptr};
}

bool virtio_emulator_bars(void*, const pci::Function& f, pci::Bar* bars, size_t& count) {
    // Modern-only QEMU layout: MSI-X BAR1 and 64-bit prefetchable BAR4/5.
    // Size probing below must agree with these complete acquired extents.
    if (f.bars[0] || f.bars[2] || f.bars[3] || !f.bars[1] || (f.bars[1] & 15) ||
        (f.bars[4] & 15) != 12)
        return false;
    const auto base = (uint64_t(f.bars[5]) << 32) | (f.bars[4] & ~15ull);
    if (!base || base > UINT64_MAX - 16384)
        return false;
    bars[0] = {{f.bars[1], uint64_t(f.bars[1]) + 4096}, 1, false, false, false};
    bars[1] = {{base, base + 16384}, 4, false, true, true};
    count = 2;
    return true;
}

const Provider* reviewed_provider(const pci::Function& function) {
    if (TUNIX_IOMMU_BOOT && matches(audio::ich6, function))
        return &hda_provider(audio::ich6);
    if (TUNIX_IOMMU_BOOT && matches(audio::ich9, function))
        return &hda_provider(audio::ich9);
    if (TUNIX_IOMMU_BOOT && matches(audio::virtio_policy, function))
        return &virtio_sound_provider();
    if (TUNIX_IOMMU_BOOT && matches(gpu::virtio_policy, function))
        return &virtio_gpu_provider();
    if (TUNIX_RTL8169_DRIVER && matches(nic::rtl8169_policy, function))
        return &rtl8169_provider();
    if ((TUNIX_IOMMU_BOOT || TUNIX_NIC_LAB) && matches(nic::policy, function)) {
        return &e1000e_provider();
    }
    if ((TUNIX_IOMMU_BOOT || TUNIX_NIC_LAB) && matches(nic::virtio_policy, function)) {
        return &virtio_net_provider();
    }
    return matches(edu::policy, function) ? &edu_provider : nullptr;
}
}

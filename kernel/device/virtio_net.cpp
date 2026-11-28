#include <kernel/device_provider.hpp>
#include <kernel/nic_policy.hpp>
#include <kernel/virtio_pci.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/smp.hpp>
#include <kernel/virtual_memory.hpp>

namespace kernel::device {
namespace {
// Modern-only QEMU provider. Acquisition verifies this layout before the first
// MMIO write. All common-register selectors are serialized by the grant's
// transition mutex; interrupt callbacks touch only ISR/message masking.
volatile uint8_t& byte(volatile uint32_t* r, unsigned offset) {
    return reinterpret_cast<volatile uint8_t*>(r)[offset];
}
volatile uint16_t& half(volatile uint32_t* r, unsigned offset) {
    return reinterpret_cast<volatile uint16_t*>(r)[offset / 2];
}
void address(volatile uint32_t* r, unsigned offset, uint64_t value) {
    r[offset / 4] = uint32_t(value);
    r[offset / 4 + 1] = uint32_t(value >> 32);
}

bool quiescent(volatile uint32_t* r) {
    const auto status = byte(r, 20);
    return status != 255 && !(status & (4 | 64 | 128));
}

bool readback(volatile uint32_t* r) {
    asm volatile("mfence" ::: "memory");
    const auto value = byte(r, 20);
    asm volatile("mfence" ::: "memory");
    return value != 255;
}

bool drain(volatile uint32_t* r) {
    byte(r, 20) = 0;
    const auto deadline = clock::now() + 2000000000;
    do {
        if (!byte(r, 20)) return true; // Device reset acknowledgement retires DMA.
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}

uint64_t offered_features(volatile uint32_t* r) {
    r[0] = 0;
    const uint64_t low = r[1];
    r[0] = 1;
    return low | (uint64_t(r[1]) << 32);
}

unsigned pairs(volatile uint32_t* r) {
    constexpr unsigned maximum = tunix::virtio_net::maximum_pairs;
    constexpr unsigned override = TUNIX_NIC_QUEUE_PAIRS;
    static_assert(override <= maximum);
    unsigned requested = override ? override : smp::online_count();
    if (requested > maximum)
        requested = maximum;
    virtio::Features features;
    return virtio::negotiate(offered_features(r), half(r, 0x2008), requested, features)
               ? features.pairs : 0;
}

// Only the kernel maps the arena's trailing control page. This excludes CPU
// aliases, not descriptor-directed DMA by the device owner: the driver controls
// DMA throughout its own bounded arena. Only MQ is negotiated among control
// features; malformed commands cannot expand queue addresses or IOMMU authority.
// Never trust an acknowledgement as proof that DMA has retired.
bool configure_queue(volatile uint32_t* r, unsigned q, unsigned depth, uint64_t base,
                     unsigned available, unsigned used, bool interrupt) {
    half(r, 22) = q;
    if (half(r, 24) < depth || half(r, 28) || half(r, 30) != q ||
        q >= tunix::virtio_net::notify_slots) return false;
    half(r, 24) = depth;
    half(r, 26) = interrupt ? 0 : 0xffff;
    if (half(r, 26) != (interrupt ? 0 : 0xffff)) return false;
    address(r, 32, base);
    address(r, 40, base + available);
    address(r, 48, base + used);
    half(r, 28) = 1;
    return half(r, 24) == depth && half(r, 28) == 1;
}

bool sanitize(volatile uint32_t* r, uint64_t control_frame, unsigned count) {
    if (!drain(r)) return false;
    if (!control_frame) return true; // Firmware handoff: reset only, no grant yet.
    byte(r, 20) = 1;
    byte(r, 20) = 3;
    virtio::Features features;
    if (!virtio::negotiate(offered_features(r), half(r, 0x2008), count, features) ||
        features.pairs != count) return false;
    r[2] = 0; r[3] = uint32_t(features.accepted);
    r[2] = 1; r[3] = uint32_t(features.accepted >> 32);
    byte(r, 20) = 11;
    if (byte(r, 20) != 11 || half(r, 18) < 2) return false;
    half(r, 16) = 0xffff; // No configuration-change vector in this bounded profile.
    for (unsigned p = 0; p < features.pairs; ++p)
        for (unsigned lane = 0; lane < 2; ++lane)
            if (!configure_queue(r, 2 * p + lane, 16,
                    0x1000 + p * tunix::virtio_net::pair_bytes + lane * 4096, 256, 296, true))
                return false;
    if (features.accepted & virtio::multiqueue) {
        // The control queue follows the device's advertised maximum, not our
        // smaller selected count. Bound its doorbell inside the reviewed page.
        const unsigned control = 2 * half(r, 0x2008);
        if (control >= half(r, 18) || !configure_queue(r, control, 4,
            0x1000 + count * tunix::virtio_net::pair_bytes, 64, 80, false)) return false;
    }
    return quiescent(r);
}

void noop(volatile uint32_t*) {}
void ack(volatile uint32_t* r) { const uint8_t value = byte(r, 0x1000); (void)value; }
bool pending(volatile uint32_t* r) { return (byte(r, 0x1000) & 3) != 0; }

bool start(volatile uint32_t* r, uint64_t control_frame, unsigned count) {
    if (byte(r, 20) == 15) return true;
    if (byte(r, 20) != 11 || !count || count > tunix::virtio_net::maximum_pairs) return false;
    r[2] = 0;
    if ((count > 1) != bool(r[3] & virtio::multiqueue)) return false;
    const unsigned control = count > 1 ? 2 * half(r, 0x2008) : 0;
    if (count > 1 && (control < count * 2 || control >= tunix::virtio_net::notify_slots))
        return false;
    // Driver initialized every descriptor before this syscall. Device must not
    // consume rings before DRIVER_OK; a notify sent earlier need not be retained.
    asm volatile("mfence" ::: "memory");
    byte(r, 20) = 15;
    if (byte(r, 20) != 15) return false;
    if (count > 1) {
        const auto offset = count * tunix::virtio_net::pair_bytes;
        auto* page = static_cast<volatile uint8_t*>(memory::physical_pointer({control_frame}));
        auto* words = reinterpret_cast<volatile uint16_t*>(page);
        struct Descriptor { uint64_t address; uint32_t length; uint16_t flags, next; };
        auto* descriptors = reinterpret_cast<volatile Descriptor*>(page);
        const auto base = 0x1000 + offset;
        descriptors[0].address = base + 512;
        descriptors[0].length = 4;
        descriptors[0].flags = 1; descriptors[0].next = 1;
        descriptors[1].address = base + 516;
        descriptors[1].length = 1;
        descriptors[1].flags = 2; descriptors[1].next = 0;
        page[512] = 4; page[513] = 0; // MQ / VQ_PAIRS_SET.
        page[514] = uint8_t(count); page[515] = uint8_t(count >> 8);
        page[516] = 255;
        words[64 / 2] = 1; // No control-queue IRQ; bounded thread-context wait.
        words[68 / 2] = 0;
        asm volatile("mfence" ::: "memory");
        words[66 / 2] = 1;
        asm volatile("mfence" ::: "memory");
        half(r, 0x3000 + control * 4) = control;
        const auto deadline = clock::now() + 1000000000;
        while (!words[82 / 2]) {
            if (clock::now() >= deadline) return false; // Caller must revoke, never reuse.
            thread::sleep_until(clock::now() + 1000000);
        }
        asm volatile("lfence" ::: "memory");
        auto* used = reinterpret_cast<volatile uint32_t*>(page + 84);
        if (words[82 / 2] != 1 || used[0] || used[1] != 1 || page[516]) return false;
    }
    for (unsigned q = 0; q < 2 * count; ++q) half(r, 0x3000 + q * 4) = q;
    return true;
}

uint64_t identity(volatile uint32_t* r) {
    uint64_t mac = 0;
    for (unsigned i = 0; i < 6; ++i) mac |= uint64_t(byte(r, 0x2000 + i)) << (8 * i);
    return mac;
}

const Provider provider{&nic::virtio_policy, 16384, 4, quiescent, readback, drain, sanitize,
                        noop, noop, ack, pending, ack, start, identity, 4, true, true, true, 1,
                        pairs, tunix::virtio_net::pair_bytes};
}

const Provider& virtio_net_provider() { return provider; }
}

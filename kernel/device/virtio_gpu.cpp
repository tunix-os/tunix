#include <kernel/clock.hpp>
#include <kernel/device_provider.hpp>
#include <kernel/memory.hpp>
#include <kernel/thread.hpp>
#include <kernel/virtio_gpu.hpp>
#include <kernel/virtio_gpu_policy.hpp>
#include <tunix/virtio_gpu_layout.hpp>

namespace kernel::device {
namespace {
// These offsets are admitted by reviewed_gpu_layout before the first write.
struct Registers {
    volatile uint8_t* base;
    explicit Registers(volatile uint32_t* bar)
        : base(reinterpret_cast<volatile uint8_t*>(bar) + 0x1000) {}
    uint8_t read8(unsigned i) const { return base[i]; }
    uint16_t read16(unsigned i) const { return *reinterpret_cast<volatile uint16_t*>(base + i); }
    uint32_t read32(unsigned i) const { return *reinterpret_cast<volatile uint32_t*>(base + i); }
    void write8(unsigned i, uint8_t v) { base[i] = v; }
    void write16(unsigned i, uint16_t v) { *reinterpret_cast<volatile uint16_t*>(base + i) = v; }
    void write32(unsigned i, uint32_t v) { *reinterpret_cast<volatile uint32_t*>(base + i) = v; }
};

constexpr virtio::Layout transport() {
    virtio::Layout l{};
    l.notify.bytes = 4096;
    l.notify_multiplier = 4;
    l.vectors = 1; // Only kernel-owned vector zero is used.
    return l;
}
bool drain(volatile uint32_t* bar) {
    Registers r(bar);
    r.write8(20, 0);
    const auto deadline = clock::now() + 2000000000;
    do {
        if (!r.read8(20))
            return true;
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}
bool discover(volatile uint32_t* bar, QueueGeometry& geometry) {
    Registers r(bar);
    virtio::gpu::Control control;
    if (!drain(bar) || !virtio::gpu::prepare(r, transport(), tunix::virtio::split_maximum_depth, control, TUNIX_SELF_TESTS))
        return false;
    const auto scanouts = bar[0x2008 / 4];
    if (!scanouts || scanouts > 16)
        return false;
    const uint32_t capsets = control.has_virgl ? bar[0x200c / 4] : 0;
    const auto queue = tunix::virtio_gpu::private_bytes(control.depth, capsets != 0);
#if TUNIX_SELF_TESTS
    // G2's private fixed-size test fronts share the initial DMA mapping.
    const auto fixtures = tunix::virtio::align(65 * 64 * 4, 4096) +
                          tunix::virtio::align(80 * 48 * 4, 4096) + 2 * 4096;
#else
    constexpr uint64_t fixtures = 0;
#endif
    geometry.display = {control.depth, control.doorbell, scanouts, control.has_edid, queue + fixtures,
                        capsets};
    return drain(bar);
}

bool sanitize(volatile uint32_t* bar, uint64_t frame, const QueueGeometry& geometry) {
    if (!drain(bar))
        return false;
    if (!frame)
        return true;
    Registers r(bar);
    const auto& d = geometry.display;
    virtio::gpu::Control control;
    return virtio::gpu::prepare(r, transport(), d.depth, control, TUNIX_SELF_TESTS) &&
           (control.has_virgl ? bar[0x200c / 4] : 0) == d.capsets &&
           control.depth == d.depth && control.doorbell == d.doorbell && control.has_edid == d.edid &&
           virtio::gpu::bind(r, transport(), control, gpu::virtio_policy.limits.iova.begin,
                             d.arena_bytes, 0);
}

bool start(volatile uint32_t* bar, uint64_t, const QueueGeometry&) {
    Registers r(bar);
    if (r.read8(20) != 11)
        return false;
    asm volatile("mfence" ::: "memory");
    r.write8(20, 15);
    return r.read8(20) == 15;
}
bool idle(volatile uint32_t* bar) { return Registers(bar).read8(20) == 0; }
bool readback(volatile uint32_t* bar) { return Registers(bar).read8(20) != 255; }
bool pending(volatile uint32_t* bar) { return Registers(bar).read8(0x800) & 3; }
void ack(volatile uint32_t* bar) { (void)pending(bar); }
void noop(volatile uint32_t*) {}
uint64_t no_mac(volatile uint32_t*) { return 0; }
const Provider provider{&gpu::virtio_policy, 16384, 4, idle, readback, drain, sanitize,
                        noop, noop, ack, pending, ack, start, no_mac, 2, true, true, true,
                        0, discover, true};
}
const Provider& virtio_gpu_provider() { return provider; }
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/display/virtio/queue.hpp"
#include <kernel/virtio_gpu.hpp>
#include "userspace/services/display/virtio/resource.hpp"
#include <cstdio>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cassert>
using namespace tunix::display;
using namespace tunix::display::virtio;

// QTest executes each common-register access against the real device model.
struct Registers {
    unsigned read(char width, unsigned offset) {
        printf("read %c %u\n", width, offset);
        fflush(stdout);
        char reply[40];
        assert(fgets(reply, sizeof(reply), stdin));
        return strtoul(reply, nullptr, 10);
    }

    void write(char width, unsigned offset, uint32_t value) {
        printf("write %c %u %u\n", width, offset, value);
    }

    unsigned read8(unsigned offset) {
        return read('b', offset);
    }

    unsigned read16(unsigned offset) {
        return read('w', offset);
    }

    unsigned read32(unsigned offset) {
        return read('l', offset);
    }

    void write8(unsigned o, unsigned v) {
        write('b', o, v);
    }

    void write16(unsigned o, unsigned v) {
        write('w', o, v);
    }

    void write32(unsigned o, unsigned v) {
        write('l', o, v);
    }
};

template <class Submit> struct Owner {
    Submit& submit;
    uint64_t next{};

    uint64_t fence() {
        return ++next;
    }

    bool definite_refusal() const {
        return false;
    }

    template <class Cmd> bool execute(const Cmd& cmd) {
        submit(cmd);
        return true;
    }
};

// The fixture maps the device model's guest RAM. Only QTest handles MMIO.
int main(int argc, char** argv) {
    assert(argc == 2);
    const int fd = open(argv[1], O_RDWR);
    assert(fd >= 0);
    constexpr unsigned depth = 8;
    constexpr uint64_t physical = 0x100000;
    constexpr uint64_t base = 0x10100000;
    constexpr auto bytes = ControlQueue::arena_bytes(depth);
    constexpr auto ring = tunix::virtio::RingLayout::for_depth(depth);
    void* ram = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, physical);
    assert(ram != MAP_FAILED);
    close(fd);
    ControlQueue queue;
    assert(queue.initialize(ram, base, bytes, depth));
    namespace pci = kernel::device::virtio;
    Registers registers;
    pci::Layout layout{};
    layout.vectors = 3;
    layout.notify.bytes = 4096;
    layout.notify_multiplier = 4;
    pci::gpu::Control control;
    assert(pci::gpu::prepare(registers, layout, depth, control));
    assert(control.depth == depth && control.has_edid);
    assert(pci::gpu::bind(registers, layout, control, base, bytes, 0));
    printf("ready %zu %u\n", physical + ring.used, control.doorbell);
    fflush(stdout);
    uint64_t seq = 0;
    auto emit = [&](const auto& cmd, uint32_t type = 0x1100, unsigned size = sizeof(Header)) {
        auto before = queue.published();
        assert(queue.submit(cmd, ++seq, type, size));
        printf("%u\n", unsigned(queue.needs_kick(before)));
        fflush(stdout);
        assert(getchar() == '\n');
        assert(queue.collect([&](uint64_t fence, const uint8_t* snapshot, size_t length) {
            assert(fence == seq);
            if (type == 0x1101) {
                DisplayInfo info;
                memcpy(&info, snapshot, sizeof(info));
                assert(valid_display_info(info, length, 1, fence) && info.outputs[0].enabled);
            } else if (type == 0x1104) {
                Edid info;
                memcpy(&info, snapshot, sizeof(info));
                assert(edid_bytes(info, length, fence) >= 128);
            }
        }) == ControlQueue::Result::done);
    };
    Owner owner{emit};
    Mode mode{1, 65, 64};
    Resource2D initial, resized;
    assert(initial.prepare(owner, mode, 1, 0x10400000, 16640));
    assert(initial.present(owner, 0, {0, 0, 65, 64}, true));
    assert(initial.present(owner, 0, {63, 62, 2, 2}, false));
    // Keep the existing front pinned until its replacement is visible.
    assert(resized.prepare(owner, {2, 80, 48}, 2, 0x10405000, 15360));
    assert(resized.present(owner, 0, {0, 0, 80, 48}, true));
    assert(initial.retire(owner));
    assert(owner.execute(set_scanout(0, {}, 0, owner.fence())));
    assert(resized.retire(owner));
    emit(get_display_info(owner.fence()), 0x1101, sizeof(DisplayInfo));
    emit(get_edid(0, owner.fence()), 0x1104, sizeof(Edid));
    munmap(ram, bytes);
}

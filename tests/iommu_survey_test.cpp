// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/iommu_survey.hpp>
#include <kernel/drivers/intel_stolen.hpp>
using namespace kernel::device::intel_gop;
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace kernel::iommu;

struct Fixture {
    unsigned reads = 0, fail = 0, status_reads = 0, root_reads = 0;
    bool change_status = false, change_root = false, optional = true, missing = false;

    static bool read(void* p, unsigned offset, unsigned width, uint64_t& value) {
        auto& f = *static_cast<Fixture*>(p);
        if (++f.reads == f.fail)
            return false;
        switch (offset) {
        case 0:
            assert(width == 4);
            value = f.missing ? UINT32_MAX : 0x10;
            break;
        case 8:
            assert(width == 8);
            value = 1ull << 10;
            break;
        case 0x10:
            assert(width == 8);
            value = f.optional ? 10 : 0;
            break;
        case 0x1c:
            assert(width == 4);
            value = 0x80000000u | (f.change_status && f.status_reads++ ? 1u << 25 : 0);
            break;
        case 0x20:
            assert(width == 8);
            value = 0x12345000 + (f.change_root && f.root_reads++ ? 4096 : 0);
            break;
        case 0x34:
            assert(width == 4);
            value = 2;
            break;
        case 0x90:
            assert(width == 8 && f.optional);
            value = 0x23000;
            break;
        case 0xb8:
            assert(width == 8 && f.optional);
            value = 0x34000;
            break;
        default:
            assert(false);
            return false; // Never command/status-clear/fault-record accesses.
        }
        return true;
    }
};

struct GraphicsFixture {
    unsigned calls = 0, fail = 0, change = 0;
    bool host = false;
    uint64_t identity = 0x46d18086, control = 0x200, high = 0, low = 0x7c800001;

    static bool read(void* opaque, unsigned offset, unsigned width, uint64_t& value) {
        auto& f = *static_cast<GraphicsFixture*>(opaque);
        if (++f.calls == f.fail)
            return false;
        switch (offset) {
        case 0:
            assert(width == 4);
            value = f.host ? 0x461c8086 : f.identity;
            break;
        case 8:
            assert(width == 4);
            value = f.host ? 0x06000001 : 0x03000001;
            break;
        case 0x0e:
            assert(width == 1);
            value = 0;
            break;
        case 4:
            assert(width == 2);
            value = 7;
            break;
        case 0x60:
            assert(width == 4);
            value = 0x10000;
            break;
        case 0x50:
            assert(width == 2);
            value = f.control;
            break;
        case 0xc0:
            assert(width == 4);
            value = f.low;
            break;
        case 0xc4:
            assert(width == 4);
            value = f.high;
            break;
        case 0xb0:
        case 0xb4:
        case 0xb8:
        case 0xbc:
            assert(width == 4 && f.host);
            value = 0x7c000001;
            break;
        case 0x10:
        case 0x14:
        case 0x18:
        case 0x1c:
            assert(width == 4);
            value = 0;
            break;
        default:
            assert(false);
            return false;
        }
        if (f.calls == f.change)
            value ^= 1;
        return true;
    }
};

struct TranslationFixture {
    uint64_t entries[4]{0x7c800001, 0x7c801001, 0, 0};
    unsigned calls = 0, fail = 0, change = 0;

    static bool read(void* opaque, unsigned offset, unsigned width, uint64_t& value) {
        auto& f = *static_cast<TranslationFixture*>(opaque);
        assert(width == 8 && !(offset & 7) && offset < sizeof(f.entries));
        if (++f.calls == f.fail)
            return false;
        value = f.entries[offset / 8] ^ (f.calls == f.change ? 4096 : 0);
        return true;
    }
};

void translation_tests() {
    TranslationFixture f;
    GraphicsTranslationSnapshot result;
    auto scan = [&](TranslationFixture& fixture, GraphicsTranslationSnapshot& out) {
        return survey_adln_graphics_translations({&fixture, TranslationFixture::read}, 32,
                                                 0x7c000000, 0x80800000, 0, 8192, out);
    };
    assert(scan(f, result) && result.present == 2 && !result.outside && !result.unsupported &&
           !result.framebuffer_missing);
    for (unsigned i = 1; i <= 8; ++i) {
        TranslationFixture fail;
        fail.fail = i;
        result.present = 123;
        assert(!scan(fail, result) && result.present == 123);
    }
    TranslationFixture changed;
    changed.change = 2;
    assert(!scan(changed, result));
    TranslationFixture outside;
    outside.entries[1] = 0x100001;
    assert(scan(outside, result) && result.outside == 1 && result.first_outside_index == 1 &&
           result.first_outside_entry == 0x100001);
    TranslationFixture missing;
    missing.entries[0] = 0;
    assert(scan(missing, result) && result.framebuffer_missing == 1);
    TranslationFixture local;
    local.entries[0] |= 2;
    assert(scan(local, result) && result.unsupported == 1);
    assert(!survey_adln_graphics_translations({&f, TranslationFixture::read}, 32, 0x7c000000,
                                              0x80800000, 16384, 1, result));
    assert(!survey_adln_graphics_translations({nullptr, nullptr}, 32, 0x7c000000, 0x80800000, 0, 1,
                                              result));
}

void graphics_layout_tests() {
    GraphicsSnapshot gpu;
    gpu.control = 0x2c1;
    gpu.base_low = 0x7c800001;
    gpu.data_begin = 0x7c800000;
    gpu.data_end = 0x80800000;
    GraphicsHostSnapshot host{0x2c1, 0x7c800001, 0x7c000001, 0x7b000001, 0x80800001};
    assert(adln_graphics_reserved_layout(gpu, host, 0x7c000000, 0x80800000));
    for (unsigned mode = 0; mode < 15; ++mode) {
        auto g = gpu;
        auto h = host;
        uint64_t begin = 0x7c000000, end = 0x80800000;
        switch (mode) {
        case 0:
            begin -= 4096;
            break;
        case 1:
            end += 4096;
            break;
        case 2:
            begin = end;
            break;
        case 3:
            g.base_high = 1;
            break;
        case 4:
            g.control ^= 0x100;
            break;
        case 5:
            h.data ^= 1;
            break;
        case 6:
            h.gtt ^= 1;
            break;
        case 7:
            h.low_top ^= 1;
            break;
        case 8:
            h.tseg ^= 1;
            break;
        case 9:
            h.tseg = h.gtt;
            break;
        case 10:
            g.data_end += 4096;
            break;
        case 11:
            g.data_begin += 4096;
            break;
        case 12:
            g.control = h.control = 0x281;
            break; // Wrong GTT size.
        case 13:
            g.control = h.control = 0x3c1;
            break; // Wrong DSM size.
        case 14:
            g.base_low |= 2;
            h.data |= 2;
            break; // Reserved address bits.
        }
        assert(!adln_graphics_reserved_layout(g, h, begin, end));
    }
}

void graphics_root_topology() {
    kernel::pci::Inventory inventory{};
    assert(inventory.functions.allocate(3));
    inventory.count = 3;
    auto& gpu = inventory.functions[1];
    gpu.vendor = 0x8086;
    gpu.device_id = 0x46d4;
    gpu.class_revision = 0x03000000;
    gpu.address = {3, 96, 7, 0};
    gpu.parent = SIZE_MAX;
    auto& host = inventory.functions[2];
    host.vendor = 0x8086;
    host.device_id = 0x4617;
    host.class_revision = 0x06000000;
    host.address = {3, 96, 1, 0};
    host.parent = SIZE_MAX;
    auto& other = inventory.functions[0];
    other = host;
    ++other.address.segment;
    assert(companion_host(inventory, gpu) == &host);
    other.address.segment = host.address.segment;
    ++other.address.device;
    assert(!companion_host(inventory, gpu));
    ++other.address.bus;
    assert(companion_host(inventory, gpu) == &host);
    gpu.parent = 0;
    assert(!companion_host(inventory, gpu));
}

void graphics_resources() {
    GraphicsFixture alternate;
    alternate.identity = 0x46d08086;
    GraphicsSnapshot gpu;
    assert(survey_adln_graphics({&alternate, GraphicsFixture::read}, gpu));
    gpu.bars[0] = 0x80000004;
    gpu.bars[1] = 1;
    gpu.bars[2] = 0x4000000c;
    gpu.bars[3] = 2;
    for (unsigned ggms = 1; ggms <= 3; ++ggms) {
        gpu.control = ggms << 6;
        for (unsigned encoding : {0u, 1u, 3u, 7u}) {
            gpu.msac = encoding << 16;
            Resources r;
            assert(decode_resources(gpu, r));
            assert(r.registers + r.table_offset == 0x180800000 && r.aperture == 0x240000000);
            assert(r.table_bytes == (1u << ggms << 20) && r.aperture_bytes == uint64_t(encoding + 1)
                                                                                  << 27);
        }
    }
    gpu.bars[2] = 12;
    gpu.msac = 31u << 16;
    Resources large;
    assert(decode_resources(gpu, large) && large.aperture_bytes == (1ull << 32));
    for (unsigned msac : {2u << 16, 0xffffffffu}) {
        gpu.msac = msac;
        assert(!decode_resources(gpu, large));
    }
    kernel::iommu::ReservedMemory span{}, parts[]{{0x2000, 0x5000}, {0x1000, 0x2000}};
    assert(reserved_span(parts, 2, span) && span.begin == 0x1000 && span.end == 0x5000);
    assert(!reserved_span(parts, 0, span));
    parts[1].end += 4096;
    assert(!reserved_span(parts, 2, span));
    parts[1] = {0x6000, 0x7000};
    assert(!reserved_span(parts, 2, span));
}

void graphics_tests() {
    GraphicsFixture host;
    host.host = true;
    GraphicsHostSnapshot host_result;
    assert(survey_adln_graphics_host({&host, GraphicsFixture::read}, host_result));
    assert(host_result.data == 0x7c000001 && host_result.control == 0x200);
    for (unsigned i = 1; i <= 14; ++i) {
        GraphicsFixture f;
        f.host = true;
        f.fail = i;
        GraphicsHostSnapshot untouched;
        untouched.data = 123;
        assert(!survey_adln_graphics_host({&f, GraphicsFixture::read}, untouched));
        assert(untouched.data == 123);
    }
    for (unsigned i = 8; i <= 14; ++i) {
        GraphicsFixture f;
        f.host = true;
        f.change = i;
        assert(!survey_adln_graphics_host({&f, GraphicsFixture::read}, host_result));
    }
    GraphicsFixture wrong_host;
    assert(!survey_adln_graphics_host({&wrong_host, GraphicsFixture::read}, host_result));
    assert(wrong_host.calls == 1);
    assert(!survey_adln_graphics_host({nullptr, nullptr}, host_result));
    GraphicsFixture valid;
    GraphicsSnapshot result;
    assert(survey_adln_graphics({&valid, GraphicsFixture::read}, result));
    assert(result.data_begin == 0x7c800000 && result.data_end == 0x80800000);
    const auto calls = valid.calls;
    for (unsigned i = 1; i <= calls; ++i) {
        GraphicsFixture f;
        f.fail = i;
        GraphicsSnapshot untouched;
        untouched.data_begin = 123;
        assert(!survey_adln_graphics({&f, GraphicsFixture::read}, untouched));
        assert(untouched.data_begin == 123);
    }
    for (unsigned i = 12; i <= calls; ++i) {
        GraphicsFixture f;
        f.change = i;
        assert(!survey_adln_graphics({&f, GraphicsFixture::read}, result));
    }
    GraphicsFixture wrong;
    wrong.identity = 0x12348086;
    assert(!survey_adln_graphics({&wrong, GraphicsFixture::read}, result) && wrong.calls == 1);
    for (uint64_t control : {0ull, 0xff00ull, 0x10000ull}) {
        GraphicsFixture f;
        f.control = control;
        assert(!survey_adln_graphics({&f, GraphicsFixture::read}, result));
    }
    GraphicsFixture small;
    small.control = 0xf000;
    assert(survey_adln_graphics({&small, GraphicsFixture::read}, result));
    assert(result.data_end - result.data_begin == (4u << 20));
    GraphicsFixture absent;
    absent.high = UINT32_MAX;
    assert(!survey_adln_graphics({&absent, GraphicsFixture::read}, result));
    assert(!survey_adln_graphics({nullptr, nullptr}, result));
}

int main() {
    graphics_root_topology();
    graphics_resources();
    graphics_tests();
    graphics_layout_tests();
    translation_tests();
    IntelSnapshot result;
    Fixture valid;
    assert(survey_intel({&valid, Fixture::read}, result));
    assert(result.firmware_active() && result.root == 0x12345000 && result.queue == 0x23000);
    const auto calls = valid.reads;
    for (unsigned i = 1; i <= calls; ++i) {
        Fixture f;
        f.fail = i;
        IntelSnapshot untouched;
        untouched.version = 123;
        assert(!survey_intel({&f, Fixture::read}, untouched) && untouched.version == 123);
    }
    Fixture changing;
    changing.change_status = true;
    assert(!survey_intel({&changing, Fixture::read}, result));
    Fixture root;
    root.change_root = true;
    assert(!survey_intel({&root, Fixture::read}, result));
    Fixture absent;
    absent.missing = true;
    assert(!survey_intel({&absent, Fixture::read}, result));
    Fixture minimal;
    minimal.optional = false;
    assert(survey_intel({&minimal, Fixture::read}, result));
    assert(!result.queue && !result.interrupts);
    assert(!survey_intel({nullptr, nullptr}, result));
    puts(
        "PASS: read-only VT-d survey, optional registers, changing firmware and transactional failure");
}

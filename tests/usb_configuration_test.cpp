// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/configuration.hpp>
#include <cassert>
#include <cstdio>
#include <vector>
#include <cstdlib>
#include <kernel/heap.hpp>

namespace kernel::memory {
void* allocate(size_t bytes, size_t) {
    return std::malloc(bytes);
}

bool deallocate(void* p) {
    std::free(p);
    return true;
}
}

using namespace kernel::usb;

std::vector<uint8_t> keyboard() {
    return {9, 2, 34,   0,    1, 1, 0, 128,  50, 9, 4, 0, 0,    1, 3, 1, 1,
            0, 9, 0x21, 0x11, 1, 0, 1, 0x22, 60, 0, 7, 5, 0x81, 3, 8, 0, 4};
}

int main(int argc, char** argv) {
    Configuration out;
    if (argc == 2) {
        // sysfs supplies the device descriptor followed by configuration bytes.
        auto* file = std::fopen(argv[1], "rb");
        assert(file);
        uint8_t device[18];
        assert(std::fread(device, 1, sizeof(device), file) == sizeof(device));
        assert(device[0] == sizeof(device) && device[1] == 1 && device[17]);
        for (unsigned index = 0; index < device[17]; ++index) {
            std::vector<uint8_t> bytes(9);
            assert(std::fread(bytes.data(), 1, 9, file) == 9);
            const unsigned total = bytes[2] | unsigned(bytes[3]) << 8;
            assert(total >= 9);
            bytes.resize(total);
            assert(std::fread(bytes.data() + 9, 1, total - 9, file) == total - 9);
            assert(configuration(bytes.data(), total, out));
            std::printf(
                "PASS: captured USB configuration index=%u bytes=%u interfaces=%u alternates=%zu\n",
                index, total, out.interfaces, out.alternate_count);
        }
        std::fclose(file);
    }
    std::vector<uint8_t> many{9, 2, 0, 0, 28, 1, 0, 128, 50};
    for (unsigned interface = 0; interface < 28; ++interface)
        for (unsigned alternate = 0; alternate < 256; ++alternate)
            many.insert(many.end(), {9, 4, uint8_t(interface), uint8_t(alternate), 0, 1, 2, 0, 0});
    many[2] = many.size() & 255;
    many[3] = many.size() >> 8;
    assert(configuration(many.data(), many.size(), out) && out.alternate_count == 28 * 256);
    for (size_t i = 0; i < out.alternate_count; ++i)
        assert(!out.alternates[i].endpoints);
    many[many.size() - 6] = 254; // Duplicate near the wire length limit.
    assert(!configuration(many.data(), many.size(), out) && !out.alternates);
    uint8_t storage[]{9,    2, 39, 0, 1, 1, 0, 128,  50, 9,  4, 0, 0, 3, 8, 6, 0x50, 0, 7, 5,
                      0x83, 3, 8,  0, 4, 7, 5, 0x81, 2,  64, 0, 0, 7, 5, 2, 2, 64,   0, 0};
    assert(configuration(storage, sizeof(storage), out));
    const EndpointDescription *bulk_out, *bulk_in;
    assert(out.alternates[0].bulk_only_pipes(bulk_out, bulk_in));
    assert(bulk_in->address == 0x81 && bulk_out->address == 2);
    std::vector<uint8_t> composite(storage, storage + sizeof(storage));
    composite.insert(composite.end(), storage + 9, storage + sizeof(storage));
    composite[2] = composite.size();
    composite[4] = 2;
    composite[41] = 1; // Second interface with independent endpoint addresses.
    composite[50] = 0x84;
    composite[57] = 0x85;
    composite[64] = 6;
    assert(configuration(composite.data(), composite.size(), out));
    assert(out.alternates[0].bulk_only_pipes(bulk_out, bulk_in));
    assert(bulk_out->address == 2 && bulk_in->address == 0x81);
    assert(out.alternates[1].bulk_only_pipes(bulk_out, bulk_in));
    assert(bulk_out->address == 6 && bulk_in->address == 0x85);
    composite[13] = 255; // An overstated first interface cannot consume the second's pipes.
    assert(configuration(composite.data(), composite.size(), out));
    assert(out.alternates[0].endpoint_count == 3 && out.alternates[1].endpoint_count == 3);
    assert(out.alternates[1].bulk_only_pipes(bulk_out, bulk_in));
    assert(bulk_out->address == 6 && bulk_in->address == 0x85);
    storage[34] = 0x82;
    assert(configuration(storage, sizeof(storage), out));
    assert(!out.alternates[0].bulk_only_pipes(bulk_out, bulk_in));
    auto b = keyboard();
    assert(configuration(b.data(), b.size(), out));
    assert(out.interfaces == 1 && out.alternate_count == 1);
    assert(out.alternates[0].report_bytes == 60 && out.alternates[0].endpoint_count == 1);
    assert(out.alternates[0].endpoints[0].address == 0x81);
    for (size_t size = 0; size < b.size(); ++size)
        assert(!configuration(b.data(), size, out) && !out.value);
    for (unsigned at : {0u, 1u, 2u, 5u, 7u, 9u, 18u, 27u, 29u, 30u, 31u}) {
        auto broken = b;
        broken[at] = 0;
        assert(!configuration(broken.data(), broken.size(), out));
    }
    auto miscounted = b;
    miscounted[13] = 255;
    assert(configuration(miscounted.data(), miscounted.size(), out));
    assert(out.alternates[0].endpoint_count == 1);
    miscounted[13] = 0;
    miscounted.insert(miscounted.end(), {6, 0x30, 0, 0, 0, 0});
    miscounted[2] = miscounted.size();
    assert(configuration(miscounted.data(), miscounted.size(), out));
    assert(!out.alternates[0].endpoint_count && !out.alternates[0].endpoints);
    auto extended = b;
    extended[0] = 12;
    extended.insert(extended.begin() + 9, {0xff, 0xff, 0xff});
    extended[12] = 11;
    extended.insert(extended.begin() + 21, {0xff, 0xff});
    extended[2] = extended.size();
    assert(configuration(extended.data(), extended.size(), out) && out.interfaces == 1);
    extended[0] = 255;
    assert(!configuration(extended.data(), extended.size(), out));

    std::vector<uint8_t> all_interfaces{9, 2, 0, 0, 1, 1, 0, 128, 50};
    for (unsigned id = 0; id <= 255; ++id)
        all_interfaces.insert(all_interfaces.end(), {9, 4, uint8_t(id), 0, 0, 255, 0, 0, 0});
    all_interfaces[2] = all_interfaces.size() & 255;
    all_interfaces[3] = all_interfaces.size() >> 8;
    assert(configuration(all_interfaces.data(), all_interfaces.size(), out) &&
           out.interfaces == 256);
    auto duplicate = b;
    duplicate.insert(duplicate.end(), b.begin() + 9, b.end());
    duplicate[2] = duplicate.size();
    assert(!configuration(duplicate.data(), duplicate.size(), out));
    duplicate[4] = 2;
    duplicate[36] = 1; // Second interface has a distinct number but same endpoint.
    assert(!configuration(duplicate.data(), duplicate.size(), out));
    duplicate[54] = 0x82;
    assert(configuration(duplicate.data(), duplicate.size(), out) && out.interfaces == 2);
    assert(out.alternates[0].interrupt_endpoint(true)->address == 0x81);
    assert(out.alternates[1].interrupt_endpoint(true)->address == 0x82);
    assert(!out.alternates[1].interrupt_endpoint(false));
    // HID binding may decline interface zero while interface one stays usable.
    duplicate[25] = 1;
    duplicate[26] = 16;
    assert(configuration(duplicate.data(), duplicate.size(), out));
    assert(out.alternates[0].report_bytes == 4097 && out.alternates[1].report_bytes == 60);
    duplicate[23] = 0; // Optional descriptor count disagrees with the actual extent.
    assert(configuration(duplicate.data(), duplicate.size(), out));
    assert(out.alternates[0].report_bytes == 4097);
    for (unsigned offset : {19u, 24u}) {
        auto missing = duplicate;
        missing[offset] = 0; // Missing HID descriptor or missing mandatory report entry.
        assert(configuration(missing.data(), missing.size(), out));
        assert(!out.alternates[0].report_bytes && out.alternates[1].report_bytes == 60);
    }
    duplicate[25] = duplicate[26] = 0;
    assert(configuration(duplicate.data(), duplicate.size(), out));
    assert(!out.alternates[0].report_bytes && out.alternates[1].report_bytes == 60);
    auto alt = b;
    alt.insert(alt.end(), b.begin() + 9, b.end());
    alt[2] = alt.size();
    alt[37] = 1;
    assert(configuration(alt.data(), alt.size(), out) && out.alternate_count == 2);
    b[11] = 6; // Interface numbers need not be densely numbered.
    assert(configuration(b.data(), b.size(), out));
    b[12] = 1;
    assert(configuration(b.data(), b.size(), out) && out.alternates[0].initial);
    alt[12] = 7;
    assert(configuration(alt.data(), alt.size(), out));
    assert(out.alternates[0].initial && !out.alternates[1].initial);
    alt[37] = 0;
    assert(configuration(alt.data(), alt.size(), out));
    assert(!out.alternates[0].initial && out.alternates[1].initial);
    duplicate[37] = 3;
    duplicate[54] = 0x81; // Assumed initial settings still cannot share an endpoint.
    assert(!configuration(duplicate.data(), duplicate.size(), out));
    auto iso = keyboard();
    iso[14] = 0xe0; // Unclaimed Bluetooth-style interface, no HID contract.
    iso[30] = 1;
    iso[31] = 0; // Zero-bandwidth alternate-zero isochronous EP.
    assert(configuration(iso.data(), iso.size(), out));
    iso[30] = 2; // Zero-sized bulk endpoint remains invalid.
    assert(!configuration(iso.data(), iso.size(), out));
    puts("PASS: USB complete configurations, HID bounds, alternate and endpoint ownership");
}

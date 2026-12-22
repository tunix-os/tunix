// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/configuration.hpp>
#include <kernel/owned_array.hpp>
#include <new>

namespace kernel::usb {
Configuration::~Configuration() {
    memory::deallocate(alternates);
}

static bool parse(const uint8_t* bytes, size_t size, Configuration& parsed) {
    if (!bytes || size < 9 || size > UINT16_MAX || bytes[0] < 9 || bytes[0] > size ||
        bytes[1] != 2 || (unsigned(bytes[2]) | unsigned(bytes[3]) << 8) != size || !bytes[5] ||
        !(bytes[7] & 128))
        return false;
    // Size both arrays from the descriptor stream. bNumEndpoints is checked
    // during decoding and never controls allocation.
    const auto header = bytes[0];
    DescriptorCursor scan(bytes + header, size - header);
    // Map byte-sized interface IDs to dense one-based rows. Some devices
    // misreport bNumInterfaces; count the interfaces actually present.
    uint16_t interface_rows[256]{};

    Descriptor item;
    Walk result;
    size_t capacity = 0, endpoint_capacity = 0;
    while ((result = scan.next(item)) == Walk::descriptor) {
        if (item.type == 4) {
            if (item.length < 9)
                return false;
            ++capacity;
            auto& row = interface_rows[item.bytes[2]];
            if (!row)
                row = ++parsed.interfaces;
        }
        endpoint_capacity += item.type == 5;
    }
    if (result != Walk::end || !capacity)
        return false;
    static_assert(alignof(AlternateDescription) >= alignof(EndpointDescription));
    const size_t alternate_bytes = capacity * sizeof(AlternateDescription);
    auto* storage =
        memory::allocate(alternate_bytes + endpoint_capacity * sizeof(EndpointDescription),
                         alignof(AlternateDescription));
    if (!storage)
        return false;
    parsed.alternates = new (storage) AlternateDescription[capacity]{};
    auto* endpoints = new (static_cast<uint8_t*>(storage) + alternate_bytes)
        EndpointDescription[endpoint_capacity]{};
    size_t next_endpoint = 0;
    parsed.value = bytes[5];

    // Interface and alternate numbers are independent byte-sized wire IDs.
    // Sparse interface numbers map to dense rows. Only the discovered number
    // of rows is allocated, and duplicate detection stays linear in the blob.
    struct AlternateSet {
        uint64_t words[4]{};
        AlternateDescription* initial = nullptr;
    };

    OwnedArray<AlternateSet> seen;
    if (!seen.allocate(parsed.interfaces))
        return false;
    unsigned expected = 0, endpoint_bits = 0;
    bool saw_hid = false;
    AlternateDescription* current = nullptr;
    bool skipped_endpoint = false;
    DescriptorCursor cursor(bytes + header, size - header);
    Descriptor d;
    Walk state;
    while ((state = cursor.next(d)) == Walk::descriptor) {
        const auto* b = d.bytes;
        if (d.type == 2)
            return false;
        if (d.type == 4) {
            if (d.length < 9 || parsed.alternate_count == capacity)
                return false;
            const auto row = interface_rows[b[2]];
            auto& settings = seen[row - 1];
            auto& word = settings.words[b[3] / 64];
            const auto bit = uint64_t(1) << (b[3] % 64);
            if (word & bit)
                return false;
            word |= bit;
            current = &parsed.alternates[parsed.alternate_count++];
            if (!settings.initial || b[3] == 0)
                settings.initial = current;
            current->number = b[2];
            current->alternate = b[3];
            current->device_class = b[5];
            current->subclass = b[6];
            current->protocol = b[7];
            expected = b[4];
            skipped_endpoint = false;
            endpoint_bits = 0;
            saw_hid = false;
        } else if (d.type == 5) {
            // Match Linux's per-alternate admission: ignore surplus pipes and
            // their companions, and publish only descriptors actually received.
            if (!current)
                return false;
            skipped_endpoint = current->endpoint_count == expected;
            if (skipped_endpoint)
                continue;
            if (d.length < 7 || !(b[2] & 15) || (b[2] & 0x70) || !(b[3] & 3))
                return false;
            const unsigned bit = 1u << ((b[2] & 15) * 2 + (b[2] >> 7));
            const unsigned packet = b[4] | unsigned(b[5]) << 8;
            if ((endpoint_bits & bit) || (!(packet & 0x7ff) && (b[3] & 3) != 1) ||
                (packet & 0xe000) || ((packet >> 11) & 3) == 3)
                return false;
            endpoint_bits |= bit;
            if (!current->endpoint_count)
                current->endpoints = endpoints + next_endpoint;
            ++next_endpoint;
            current->endpoints[current->endpoint_count++] = {b[2], b[3], b[6], uint16_t(packet)};
        } else if (d.type == 0x30) {
            if (skipped_endpoint)
                continue;
            if (!current || !current->endpoint_count || d.length != 6 || b[2] > 15)
                return false;
            auto& endpoint = current->endpoints[current->endpoint_count - 1];
            if (endpoint.companion)
                return false;
            endpoint.companion = b[2] + 1;
        } else if (d.type == 0x21 && current && current->device_class == 3 && !saw_hid) {
            // Linux usbhid consumes the mandatory first report entry. Its
            // optional descriptor count can be wrong. Only read the bytes
            // present, and leave this interface unbound if the entry is absent.
            saw_hid = true;
            if (d.length >= 9 && b[6] == 0x22)
                current->report_bytes = b[7] | unsigned(b[8]) << 8;
        }
    }
    if (state != Walk::end)
        return false;
    // SET_CONFIGURATION selects alternate zero. Like Linux, assume the first
    // listed setting when a device omits zero. Validate endpoint ownership
    // across the effective settings before any class driver can bind.
    unsigned active_endpoints = 0;
    for (auto& row : seen) {
        auto& alt = *row.initial;
        alt.initial = true;
        for (unsigned i = 0; i < alt.endpoint_count; ++i) {
            const auto address = alt.endpoints[i].address;
            const unsigned bit = 1u << ((address & 15) * 2 + (address >> 7));
            if (active_endpoints & bit)
                return false;
            active_endpoints |= bit;
        }
    }
    return true;
}

bool configuration(const uint8_t* bytes, size_t size, Configuration& output) {
    Configuration parsed;
    const bool valid = parse(bytes, size, parsed);
    memory::deallocate(output.alternates);
    output.alternates = valid ? parsed.alternates : nullptr;
    output.alternate_count = valid ? parsed.alternate_count : 0;
    output.interfaces = valid ? parsed.interfaces : 0;
    output.value = valid ? parsed.value : 0;
    if (valid)
        parsed.alternates = nullptr;
    return valid;
}
}

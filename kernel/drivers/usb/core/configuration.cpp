#include <kernel/usb/configuration.hpp>

namespace kernel::usb {
bool configuration(const uint8_t* bytes, size_t size, Configuration& output) {
    output = {};
    if (!bytes || size < 9 || size > 4096 || bytes[0] != 9 || bytes[1] != 2 ||
        (unsigned(bytes[2]) | unsigned(bytes[3]) << 8) != size || !bytes[4] || !bytes[5] ||
        !(bytes[7] & 128))
        return false;
    Configuration parsed;
    parsed.value = bytes[5];
    parsed.interfaces = bytes[4];
    bool interfaces[256]{}, defaults[256]{};
    unsigned unique = 0, expected = 0, endpoint_bits = 0, active_endpoints = 0;
    bool hid = false;
    AlternateDescription* current = nullptr;
    auto complete = [&] {
        return !current ||
               (current->endpoint_count == expected && (current->device_class != 3 || hid));
    };
    DescriptorCursor cursor(bytes + 9, size - 9);
    Descriptor d;
    Walk state;
    while ((state = cursor.next(d)) == Walk::descriptor) {
        const auto* b = d.bytes;
        if (d.type == 2)
            return false;
        if (d.type == 4) {
            if (!complete() || d.length != 9 ||
                parsed.alternate_count == Configuration::max_alternates || b[4] > 16)
                return false;
            for (unsigned i = 0; i < parsed.alternate_count; ++i)
                if (parsed.alternates[i].number == b[2] && parsed.alternates[i].alternate == b[3])
                    return false;
            current = &parsed.alternates[parsed.alternate_count++];
            current->number = b[2];
            current->alternate = b[3];
            current->device_class = b[5];
            current->subclass = b[6];
            current->protocol = b[7];
            if (!interfaces[b[2]]) {
                interfaces[b[2]] = true;
                ++unique;
            }
            if (!b[3])
                defaults[b[2]] = true;
            expected = b[4];
            endpoint_bits = 0;
            hid = false;
        } else if (d.type == 5) {
            if (!current || d.length < 7 || current->endpoint_count == expected || !(b[2] & 15) ||
                (b[2] & 0x70) || !(b[3] & 3))
                return false;
            const unsigned bit = 1u << ((b[2] & 15) * 2 + (b[2] >> 7));
            const unsigned packet = b[4] | unsigned(b[5]) << 8;
            if ((endpoint_bits & bit) || (!current->alternate && (active_endpoints & bit)) ||
                (!(packet & 0x7ff) && (b[3] & 3) != 1) || (packet & 0xe000) ||
                ((packet >> 11) & 3) == 3)
                return false;
            endpoint_bits |= bit;
            if (!current->alternate)
                active_endpoints |= bit;
            current->endpoints[current->endpoint_count++] = {b[2], b[3], b[6], uint16_t(packet)};
        } else if (d.type == 0x30) {
            if (!current || !current->endpoint_count || d.length != 6 || b[2] > 15)
                return false;
            auto& endpoint = current->endpoints[current->endpoint_count - 1];
            if (endpoint.companion)
                return false;
            endpoint.companion = b[2] + 1;
        } else if (d.type == 0x21 && current && current->device_class == 3) {
            if (hid || d.length < 6 || d.length != 6 + unsigned(b[5]) * 3 || !b[5])
                return false;
            hid = true;
            for (unsigned at = 6; at < d.length; at += 3) {
                if (b[at] != 0x22)
                    continue;
                const auto length = b[at + 1] | unsigned(b[at + 2]) << 8;
                if (current->report_bytes || !length || length > 4096)
                    return false;
                current->report_bytes = length;
            }
            if (!current->report_bytes)
                return false;
        }
    }
    if (state != Walk::end || !complete() || unique != parsed.interfaces)
        return false;
    for (unsigned i = 0; i < 256; ++i)
        if (interfaces[i] && !defaults[i])
            return false;
    output = parsed;
    return true;
}
}

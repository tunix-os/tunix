// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "protocol.hpp"

namespace service_reference {
namespace {

uint64_t read_le(const uint8_t* bytes, size_t count) {
    uint64_t value = 0;
    for (size_t i = 0; i < count; ++i) {
        value |= uint64_t(bytes[i]) << (8 * i);
    }
    return value;
}

void write_le(uint8_t* bytes, uint64_t value, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        bytes[i] = uint8_t(value >> (8 * i));
    }
}

}

bool valid_record(const Record& r) {
    if (!r.identity.instance || !r.identity.connection || !r.key.request || !r.key.generation ||
        r.key.slot >= max_slots || r.input_size > max_slot_bytes ||
        r.output_size > max_slot_bytes || r.inline_size > max_inline ||
        (r.flags & ~(deadline_flag | inline_flag))) {
        return false;
    }
    if (!(r.flags & deadline_flag) && r.start_deadline != 0) {
        return false;
    }
    if (!(r.flags & inline_flag) && r.inline_size != 0) {
        return false;
    }
    switch (r.kind) {
    case Kind::submit:
        return (r.code == uint32_t(Operation::transform) ||
                r.code == uint32_t(Operation::counter)) &&
               (!(r.flags & inline_flag) ||
                (r.inline_size == r.input_size && r.output_size <= max_inline));
    case Kind::terminal:
        return r.code >= uint32_t(Outcome::done) && r.code <= uint32_t(Outcome::expired) &&
               r.input_size == 0 && !(r.flags & deadline_flag) &&
               (!(r.flags & inline_flag) || r.inline_size == r.output_size) &&
               (r.code < uint32_t(Outcome::cancelled) || r.output_size == 0);
    case Kind::cancel:
    case Kind::release:
    case Kind::accepted:
    case Kind::rejected:
        return r.code == 0 && r.input_size == 0 && r.output_size == 0 && r.flags == 0;
    }
    return false;
}

bool encode_header(const Record& r, void* bytes, size_t capacity) {
    if (!bytes || capacity < wire_size || !valid_record(r)) {
        return false;
    }
    auto* p = static_cast<uint8_t*>(bytes);
    write_le(p, protocol_version, 2);
    write_le(p + 2, uint16_t(r.kind), 2);
    write_le(p + 4, wire_size + r.inline_size, 4);
    write_le(p + 8, r.identity.instance, 8);
    write_le(p + 16, r.identity.connection, 8);
    write_le(p + 24, r.key.request, 8);
    write_le(p + 32, r.key.generation, 8);
    write_le(p + 40, r.key.slot, 4);
    write_le(p + 44, r.code, 4);
    write_le(p + 48, r.input_size, 4);
    write_le(p + 52, r.output_size, 4);
    write_le(p + 56, r.start_deadline, 8);
    write_le(p + 64, r.flags, 4);
    write_le(p + 68, r.inline_size, 4);
    write_le(p + 72, 0, 8);
    return true;
}

bool decode_record(const void* bytes, size_t size, Identity expected, Record& record) {
    if (!bytes || size < wire_size || size > wire_size + max_inline) {
        return false;
    }
    const auto* p = static_cast<const uint8_t*>(bytes);
    if (read_le(p, 2) != protocol_version || read_le(p + 4, 4) != size || read_le(p + 72, 8)) {
        return false;
    }
    Record r{};
    r.kind = Kind(read_le(p + 2, 2));
    r.identity = {read_le(p + 8, 8), read_le(p + 16, 8)};
    r.key = {read_le(p + 24, 8), read_le(p + 32, 8), uint32_t(read_le(p + 40, 4))};
    r.code = uint32_t(read_le(p + 44, 4));
    r.input_size = uint32_t(read_le(p + 48, 4));
    r.output_size = uint32_t(read_le(p + 52, 4));
    r.start_deadline = read_le(p + 56, 8);
    r.flags = uint32_t(read_le(p + 64, 4));
    r.inline_size = uint32_t(read_le(p + 68, 4));
    if (r.identity.instance != expected.instance || r.identity.connection != expected.connection ||
        wire_size + r.inline_size != size || !valid_record(r)) {
        return false;
    }
    record = r;
    return true;
}

bool next_generation(uint64_t current, uint64_t& next) {
    if (!current || current == UINT64_MAX) {
        return false;
    }
    next = current + 1;
    return true;
}

bool encode_setup(const Setup& s, void* bytes, size_t capacity) {
    if (!bytes || capacity < setup_size || !s.identity.instance || !s.slots ||
        s.slots > max_slots || !s.payload_bytes ||
        s.payload_bytes > (s.transport == Transport::copied ? max_inline : max_slot_bytes) ||
        (s.transport != Transport::copied && s.transport != Transport::shared) ||
        (s.kind != SetupKind::hello && s.kind != SetupKind::offer && s.kind != SetupKind::ready) ||
        ((s.kind == SetupKind::hello) != (s.identity.connection == 0))) {
        return false;
    }
    auto* p = static_cast<uint8_t*>(bytes);
    write_le(p, protocol_version, 2);
    write_le(p + 2, uint16_t(s.kind), 2);
    write_le(p + 4, setup_size, 4);
    write_le(p + 8, s.identity.instance, 8);
    write_le(p + 16, s.identity.connection, 8);
    write_le(p + 24, s.slots, 4);
    write_le(p + 28, s.payload_bytes, 4);
    write_le(p + 32, 3, 4);
    write_le(p + 36, uint32_t(s.transport), 4);
    write_le(p + 40, 0, 8);
    return true;
}

bool decode_setup(const void* bytes, size_t size, Setup& setup) {
    if (!bytes || size != setup_size) {
        return false;
    }
    const auto* p = static_cast<const uint8_t*>(bytes);
    if (read_le(p, 2) != protocol_version || read_le(p + 4, 4) != setup_size ||
        read_le(p + 32, 4) != 3 || read_le(p + 40, 8)) {
        return false;
    }
    Setup s{SetupKind(read_le(p + 2, 2)),
            {read_le(p + 8, 8), read_le(p + 16, 8)},
            uint32_t(read_le(p + 24, 4)),
            uint32_t(read_le(p + 28, 4)),
            Transport(read_le(p + 36, 4))};
    uint8_t scratch[setup_size];
    if (!encode_setup(s, scratch, sizeof(scratch))) {
        return false;
    }
    setup = s;
    return true;
}

}

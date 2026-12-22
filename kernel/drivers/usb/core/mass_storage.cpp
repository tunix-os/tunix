// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/mass_storage.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>

namespace kernel::usb::storage {
namespace {
void little(uint8_t* dst, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        dst[i] = value >> (i * 8);
}

uint32_t little(const uint8_t* src) {
    return src[0] | uint32_t(src[1]) << 8 | uint32_t(src[2]) << 16 | uint32_t(src[3]) << 24;
}

void big(uint8_t* dst, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        dst[bytes - 1 - i] = value >> (i * 8);
}

uint64_t big(const uint8_t* src, unsigned bytes) {
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i)
        value = (value << 8) | src[i];
    return value;
}
}

BulkOnly::Result BulkOnly::command(Link link, const uint8_t* cdb, unsigned cdb_bytes, bool in,
                                   unsigned bytes, unsigned minimum) {
    constexpr uint32_t cbw_signature = 0x43425355, csw_signature = 0x53425355;
    constexpr unsigned cbw_bytes = 31, csw_bytes = 13;
    if (link.lun > 15 || bytes > payload_bytes)
        return Result::transport_failed;
    auto* wrapper = link.wrapper;
    for (unsigned i = 0; i < cbw_bytes; ++i)
        wrapper[i] = 0;
    little(wrapper, cbw_signature);
    little(wrapper + 4, ++tag_);
    little(wrapper + 8, bytes);
    wrapper[12] = in ? 0x80 : 0;
    wrapper[13] = link.lun;
    wrapper[14] = cdb_bytes;
    for (unsigned i = 0; i < cdb_bytes; ++i)
        wrapper[15 + i] = cdb[i];

    unsigned actual;
    if (link.transfer(link.context, false, false, cbw_bytes, actual) != Transfer::complete ||
        actual != cbw_bytes)
        return Result::transport_failed;
    unsigned transferred = 0;
    if (bytes) {
        const auto data = link.transfer(link.context, in, true, bytes, transferred);
        if (data == Transfer::lost ||
            (data == Transfer::stalled && !link.clear_halt(link.context, in)))
            return Result::transport_failed;
    }
    auto status = link.transfer(link.context, true, false, csw_bytes, actual);
    if (status == Transfer::stalled && link.clear_halt(link.context, true))
        status = link.transfer(link.context, true, false, csw_bytes, actual);
    if (status != Transfer::complete || actual != csw_bytes || little(wrapper) != csw_signature ||
        little(wrapper + 4) != tag_ || little(wrapper + 8) > bytes || wrapper[12] > 1)
        return Result::transport_failed;
    if (wrapper[12] == 1)
        return Result::command_failed;
    const unsigned relevant = bytes - little(wrapper + 8);
    if (relevant < (minimum ? minimum : bytes) || relevant > transferred)
        return Result::transport_failed;
    return Result::complete;
}

int BulkOnly::sense_key(Link link) {
    const uint8_t sense[6]{0x03, 0, 0, 0, 18};
    if (command(link, sense, sizeof(sense), true, 18, 4) != Result::complete)
        return -1;
    switch (link.payload[0] & 0x7f) {
    case 0x70:
    case 0x71:
        return link.payload[2] & 15;
    case 0x72:
    case 0x73:
        return link.payload[1] & 15;
    default:
        return -1;
    }
}

BulkOnly::Result BulkOnly::check_failure(Link link) {
    const auto key = sense_key(link);
    // A reset or change of medium can invalidate both geometry and cached
    // filesystem ownership. Close this disk identity before further requests.
    return key < 0 || key == 2 || key == 6 ? Result::transport_failed : Result::command_failed;
}

bool BulkOnly::ready(Link link) {
    const uint8_t tur[6]{};
    // A power-up Unit Attention is normal. Some disks also take time to
    // become ready; keep enumeration bounded even when no medium is present.
    const auto deadline = clock::now() + 2000000000ull;
    do {
        const auto result = command(link, tur, sizeof(tur), false, 0);
        if (result == Result::complete)
            return true;
        if (result != Result::command_failed)
            return false;
        const auto key = sense_key(link);
        if (key != 2 && key != 6)
            return false;
        if (key == 2)
            thread::sleep_until(clock::now() + 100000000);
    } while (clock::now() < deadline);
    return false;
}

bool BulkOnly::identify(Link link, block::Geometry& geometry, char (&model)[41]) {
    const uint8_t inquiry[6]{0x12, 0, 0, 0, 36};
    if (!ready(link) || command(link, inquiry, sizeof(inquiry), true, 36) != Result::complete ||
        link.payload[0] != 0)
        return false;
    unsigned length = 28;
    while (length && link.payload[8 + length - 1] == ' ')
        --length;
    for (unsigned i = 0; i < length; ++i)
        model[i] = link.payload[8 + i];
    model[length] = 0;

    const uint8_t capacity[10]{0x25};
    if (command(link, capacity, sizeof(capacity), true, 8) != Result::complete)
        return false;
    uint64_t last = big(link.payload, 4);
    unsigned sector = big(link.payload + 4, 4);
    if (last == UINT32_MAX) {
        const uint8_t capacity16[16]{0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32};
        if (command(link, capacity16, sizeof(capacity16), true, 32) != Result::complete)
            return false;
        last = big(link.payload, 8);
        sector = big(link.payload + 8, 4);
    }
    if (last == UINT64_MAX || !block::supported_sector_bytes(sector) || last >= UINT64_MAX / sector)
        return false;

    // Request the mode header to check hardware write protection. A disk
    // without a usable mode header or flush command is admitted read-only.
    const uint8_t mode[6]{0x1a, 0x08, 0x3f, 0, 4};
    const auto modes = command(link, mode, sizeof(mode), true, 4);
    if (modes == Result::transport_failed)
        return false;
    bool writable = false;
    if (modes == Result::complete && !(link.payload[2] & 0x80)) {
        const auto flush = execute(link, {block::Operation::flush, 0, 0, 0});
        if (flush == Result::transport_failed)
            return false;
        writable = flush == Result::complete;
    }
    geometry = {last + 1, sector, payload_bytes / sector, writable, writable};
    return true;
}

BulkOnly::Result BulkOnly::execute(Link link, const block::Request& request) {
    uint8_t cdb[16]{};
    if (request.operation == block::Operation::flush) {
        cdb[0] = 0x35; // Whole medium, wait for completion (IMMED clear).
        return command(link, cdb, 10, false, 0);
    }
    const bool in = request.operation == block::Operation::read;
    if (request.lba <= UINT32_MAX && request.sectors - 1 <= UINT32_MAX - request.lba) {
        cdb[0] = in ? 0x28 : 0x2a;
        big(cdb + 2, request.lba, 4);
        big(cdb + 7, request.sectors, 2);
        return command(link, cdb, 10, in, request.bytes);
    }
    cdb[0] = in ? 0x88 : 0x8a;
    big(cdb + 2, request.lba, 8);
    big(cdb + 10, request.sectors, 4);
    return command(link, cdb, sizeof(cdb), in, request.bytes);
}
}

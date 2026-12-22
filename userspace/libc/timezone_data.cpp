// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "timezone_data.hpp"
#include <errno.h>
#include <string.h>

namespace tunix::timezone {
namespace {
constexpr unsigned header_bytes = 44, record_bytes = 6;

uint32_t word(const uint8_t* bytes) {
    uint32_t value;
    __builtin_memcpy(&value, bytes, sizeof(value));
    return __builtin_bswap32(value);
}

struct Header {
    uint8_t version;
    uint32_t ut, standard, leap, times, types, names;

    bool read(const uint8_t* p, size_t bytes) {
        if (bytes < header_bytes || memcmp(p, "TZif", 4))
            return false;
        version = p[4];
        if (version && (version < '2' || version > '4'))
            return false;
        ut = word(p + 20);
        standard = word(p + 24);
        leap = word(p + 28);
        times = word(p + 32);
        types = word(p + 36);
        names = word(p + 40);
        // An empty legacy block is permitted in a version 2+ file.
        return types <= 256 && (!ut || ut == types) && (!standard || standard == types);
    }

    uint64_t block_bytes(unsigned width) const {
        return uint64_t(times) * (width + 1) + uint64_t(types) * record_bytes + names +
               uint64_t(leap) * (width + 4) + standard + ut;
    }
};
}

int File::parse(const void* data, size_t bytes) {
    *this = {};
    auto* p = static_cast<const uint8_t*>(data);
    Header header;
    if (!header.read(p, bytes))
        return EINVAL;
    unsigned width = 4;
    if (const auto version = header.version) {
        const auto skip = header_bytes + header.block_bytes(width);
        if (skip > bytes || !header.read(p + skip, bytes - skip) || header.version != version)
            return EINVAL;
        p += skip;
        bytes -= skip;
        width = 8;
    }
    const auto length = header_bytes + header.block_bytes(width);
    if (length > bytes || !header.types || !header.names)
        return EINVAL;
    if (header.leap)
        return ENOTSUP;

    File view;
    view.width_ = width;
    view.transitions_ = header.times;
    view.types_ = header.types;
    view.times_ = p + header_bytes;
    view.indexes_ = view.times_ + uint64_t(width) * header.times;
    view.records_ = view.indexes_ + header.times;
    const auto* names = view.records_ + record_bytes * header.types;
    view.names_ = reinterpret_cast<const char*>(names);
    if (names[header.names - 1])
        return EINVAL;
    for (unsigned i = 0; i < header.types; ++i) {
        const auto* record = view.records_ + i * record_bytes;
        if (word(record) == 0x80000000 || record[4] > 1 || record[5] >= header.names)
            return EINVAL;
    }
    for (unsigned i = 0; i < header.times; ++i)
        if (view.indexes_[i] >= header.types || (i && view.transition(i) <= view.transition(i - 1)))
            return EINVAL;

    const auto* standard = names + header.names;
    const auto* ut = standard + header.standard;
    for (unsigned i = 0; i < header.standard; ++i)
        if (standard[i] > 1)
            return EINVAL;
    for (unsigned i = 0; i < header.ut; ++i)
        if (ut[i] && (ut[i] != 1 || !header.standard || !standard[i]))
            return EINVAL;

    const auto tail = bytes - length;
    if (header.version) {
        const auto* footer = p + length;
        if (tail < 2 || footer[0] != '\n' || footer[tail - 1] != '\n' ||
            memchr(footer + 1, '\n', tail - 2) || memchr(footer + 1, '\0', tail - 2))
            return EINVAL;
        view.footer_ = reinterpret_cast<const char*>(footer + 1);
        view.footer_bytes_ = tail - 2;
    } else if (tail) {
        return EINVAL;
    }
    *this = view;
    return 0;
}

int64_t File::transition(unsigned index) const {
    const auto* item = times_ + uint64_t(index) * width_;
    if (width_ == 4)
        return int32_t(word(item));
    uint64_t value;
    __builtin_memcpy(&value, item, sizeof(value));
    return int64_t(__builtin_bswap64(value));
}

LocalType File::type(unsigned index) const {
    const auto* record = records_ + index * record_bytes;
    return {int32_t(word(record)), record[4] != 0, names_ + record[5]};
}

unsigned File::type_at(int64_t seconds) const {
    unsigned first = 0, end = transitions_;
    while (first < end) {
        const unsigned middle = first + (end - first) / 2;
        if (transition(middle) <= seconds)
            first = middle + 1;
        else
            end = middle;
    }
    return first ? indexes_[first - 1] : 0;
}

bool File::uses_footer(int64_t seconds) const {
    return footer_bytes_ && (!transitions_ || seconds >= transition(transitions_ - 1));
}
}

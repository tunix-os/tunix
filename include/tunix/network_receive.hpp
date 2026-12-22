// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace network::receive {
// Separate pages protect packet data and the producer boundary from the
// reader. Only the cursor is writable by both peers. A consumer claims it
// across checked copyout. The owner can exclude new claims before retirement.
constexpr uint64_t busy = uint64_t{1} << 63, closed = UINT64_MAX;
constexpr unsigned page = 4096, maximum_pages = 16;
/// Absolute committed stream position within this binding's publication
/// sequence. The high bit reserves a copy in progress; all ones means closed.
struct Cursor { uint64_t position; };
/** Kernel maps this header and its trailing payload read-only to the client.
 * [start, tail) is an immutable prefix that may grow by suffix publication.
 * A new epoch can replace payload only after withdrawing the previous cursor.
 * See [direct sockets](network-direct.md). */
struct Header { uint64_t start, tail; uint32_t withdrawing; uint32_t reserved; };
/// Trusted copied broker command to the TCP owner. All addresses are in the provider.
struct Attachment { uint64_t identity, cursor, data; uint32_t pages, reserved; };
static_assert(sizeof(Cursor) == 8 && sizeof(Header) == 24 && sizeof(Attachment) == 32);

inline unsigned pages_for(unsigned bytes) {
    // Fund room for consecutive reads, up to the normal initial TCP window.
    const uint64_t desired = uint64_t(bytes) * 2 + sizeof(Header);
    unsigned pages = 2;
    while (pages < maximum_pages && uint64_t(pages) * page < desired)
        pages *= 2;
    return pages;
}
inline unsigned capacity(unsigned pages) { return pages * page - sizeof(Header); }
inline uint8_t* payload(Header* h) { return reinterpret_cast<uint8_t*>(h + 1); }
inline const uint8_t* payload(const Header* h) { return reinterpret_cast<const uint8_t*>(h + 1); }
}

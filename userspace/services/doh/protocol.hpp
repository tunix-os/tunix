// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2027 Tunix contributors

#pragma once
#include <stdint.h>

namespace tunix::doh {
// One private, connected SEQPACKET channel per resolver owner. Neither the
// upstream TLS server nor an application can select the provider or the view.
// A token is unique for the lifetime of the channel. It carries no authority.
inline constexpr uint32_t version = 1;
inline constexpr char name[] = "dns-https";

/// Followed by a NUL-terminated URL and exactly one RFC 8484 DNS wire question.
struct Request {
    uint32_t abi, url_bytes;
    uint64_t token, route, policy;
    uint16_t family, port, wire_bytes, reserved;
    uint8_t address[16];
};

/// Followed by wire_bytes DNS octets. Zero length means transport failure.
/// There is intentionally no AD, validation verdict or fallback instruction.
struct Reply {
    uint32_t abi, wire_bytes;
    uint32_t age, reserved;
    uint64_t token;
};

static_assert(sizeof(Request) == 56 && sizeof(Reply) == 24);
} // namespace tunix::doh

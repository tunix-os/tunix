// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace service_reference {

/**
 * Private, post-READY protocol; setup/SCM_RIGHTS is a separate runtime contract.
 */
constexpr uint16_t protocol_version = 1;
constexpr size_t wire_size = 80;
constexpr uint32_t max_inline = 1024;
constexpr uint32_t max_slots = 8;
constexpr uint32_t max_slot_bytes = 65536;
constexpr uint32_t deadline_flag = 1;
constexpr uint32_t inline_flag = 2;

enum class Kind : uint16_t { submit = 1, cancel, release, accepted, terminal, rejected };
enum class Operation : uint32_t { transform = 1, counter };
enum class Outcome : uint32_t { none, done, failed, cancelled, expired };

struct Identity {
    uint64_t instance;   ///< Exact service incarnation, not a transferable capability.
    uint64_t connection; ///< Connection identity established by the setup exchange.
};

struct Key {
    uint64_t request;    ///< Request identity within one connection.
    uint64_t generation; ///< Slot incarnation; stale completions cannot claim a reused slot.
    uint32_t slot;       ///< Bounded payload/ledger index.
};

/**
 * Host representation only. Encode each field explicitly, never memcpy this object.
 */
struct Record {
    Kind kind{};
    Identity identity{};
    Key key{};
    uint32_t code{};
    uint32_t input_size{};
    uint32_t output_size{};
    uint64_t start_deadline{}; ///< Monotonic start deadline when deadline_flag is present.
    uint32_t flags{};
    uint32_t inline_size{};
};

bool valid_record(const Record& record);
/**
 * Payload is separately copied by the caller. Encoding writes only the header;
 * decoding requires the exact complete record size and leaves output intact on error.
 */
bool encode_header(const Record& record, void* bytes, size_t capacity);
bool decode_record(const void* bytes, size_t size, Identity expected, Record& record);
bool next_generation(uint64_t current, uint64_t& next);

constexpr size_t setup_size = 48;
enum class SetupKind : uint16_t { hello = 7, offer, ready };
enum class Transport : uint32_t { copied = 1, shared = 2 };

struct Setup {
    SetupKind kind{};
    Identity identity{};
    uint32_t slots{};
    uint32_t payload_bytes{};
    Transport transport{Transport::copied};
};

/**
 * Operation mask 3. Copied mode 1 has no handles; shared mode 2 OFFER
 * carries input then output. Shared slot stride is payload_bytes rounded to 4096.
 * HELLO names the expected instance with connection=0; OFFER/READY name both.
 */
bool encode_setup(const Setup& setup, void* bytes, size_t capacity);
bool decode_setup(const void* bytes, size_t size, Setup& setup);

}

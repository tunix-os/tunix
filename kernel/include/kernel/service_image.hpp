// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::service_image {
// Authentication only. A role identifies a build-approved image; it does not
// confer permissions or authorize a service instance. Controlled launch does that.
enum class Role : uint32_t {
    none = 0,
    init = 1,
    edu_driver = 2,
    nic_driver = 3,
    terminal = 4,
    input = 5,
    compatibility = 6,
    stream = 7,
    network = 8,
    users = 9,
    storage = 10,
    gpu_driver = 11,
    display_policy = 12,
    device_policy = 13,
    audio = 14,
    audio_driver = 15,
    usb_audio_driver = 16,
    dns_https = 17
};
/// Dense nonzero IDs index role policy and the resource ledger.
constexpr unsigned role_count = static_cast<unsigned>(Role::dns_https);
constexpr size_t payload_size = 160, record_size = 224, trust_size = 64;
constexpr uint32_t image_abi = 1, policy_abi = 1;
enum class Error { none, bounds, format, role, abi, build, signature, digest };

// All spans are kernel-owned stable bytes. No allocation, user pointers, native
// struct decoding or hardware access. The authenticated byte count must
// match the complete supplied image span. Failure never publishes an identity.
Error verify(const uint8_t* image, size_t image_bytes, const uint8_t* record, size_t record_bytes,
             const uint8_t* trust, size_t trust_bytes, Role expected);

// Boot verifies the exact immutable embedded images before starting userspace.
// Ordinary unsigned programs remain executable. These identities are not grants.
bool initialize();
bool identify(const uint8_t* image, size_t bytes, Role& role);
// Exact boot-verified immutable backing for a controlled launch, never a path.
bool backing(Role, const uint8_t*& image, size_t& bytes, uint64_t device_policy = 0);
}

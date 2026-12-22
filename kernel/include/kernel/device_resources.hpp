// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_contract.hpp>

namespace kernel::device {
enum class SpaceKind : uint8_t { memory, io, bus, configuration };

struct Space {
    SpaceKind kind;
    uint16_t segment; // Bus numbers and PCI function identities are segmented.
    bool operator==(const Space&) const = default;
};
enum class ClaimKind : uint8_t { window, exclusive };

struct Resource {
    Space space;
    Range range;
    uint64_t owner; // Trusted kernel incarnation, not a userspace assertion.
    ClaimKind kind;
};
class ResourceRegistry;

class ResourceNode {
public:
    constexpr ResourceNode() = default;
    ResourceNode(const ResourceNode&) = delete;
    ResourceNode& operator=(const ResourceNode&) = delete;

private:
    friend class ResourceRegistry;
    ResourceRegistry* registry_ = nullptr;
    Resource resource_{};
    ResourceNode *parent_ = nullptr, *children_ = nullptr, *next_ = nullptr;
    uint64_t generation_ = 0;
};

struct ResourceToken {
    ResourceNode* node = nullptr;
    uint64_t generation = 0;
};
enum class ClaimError { none, invalid, stale, conflict, busy, exhausted };

// Control-plane index: one external sleeping mutex/boot owner serializes calls.
// Nodes are caller-owned and must outlive all tokens. Tokens do not pin storage
// and are never a userspace ABI. No allocation, hardware I/O or callbacks occur.
// The sibling scan is O(n); it is not on the driver I/O path.
class ResourceRegistry {
public:
    constexpr ResourceRegistry() = default;
    ResourceRegistry(const ResourceRegistry&) = delete;
    ResourceRegistry& operator=(const ResourceRegistry&) = delete;
    ClaimError claim(ResourceNode&, const Resource&, ResourceToken parent, ResourceToken& output);
    ClaimError release(ResourceToken);
    ClaimError check(const Resource&, ResourceToken parent = {}) const;
    bool find_gap(ResourceToken parent, uint64_t bytes, uint64_t alignment, uint64_t ceiling,
                  Range&) const;
    bool inspect(ResourceToken, Resource&) const;

    size_t count() const {
        return count_;
    }

private:
    bool live(ResourceToken) const;
    ResourceNode* roots_ = nullptr;
    uint64_t next_generation_ = 1;
    size_t count_ = 0;
};
}

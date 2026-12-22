// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_resources.hpp>
#include <kernel/device_ownership.hpp>

namespace kernel::device {
bool ResourceRegistry::live(ResourceToken token) const {
    return token.node && token.generation && token.node->registry_ == this &&
           token.node->generation_ == token.generation;
}

ClaimError ResourceRegistry::claim(ResourceNode& node, const Resource& resource,
                                   ResourceToken parent, ResourceToken& output) {
    output = {};
    if (node.registry_)
        return ClaimError::invalid;
    const auto error = check(resource, parent);
    if (error != ClaimError::none)
        return error;
    auto*& siblings = parent.node ? parent.node->children_ : roots_;
    if (!next_generation_) {
        return ClaimError::exhausted;
    }
    node.resource_ = resource;
    node.parent_ = parent.node;
    node.children_ = nullptr;
    node.next_ = siblings;
    node.generation_ = next_generation_++;
    node.registry_ = this;
    siblings = &node;
    ++count_;
    output = {&node, node.generation_};
    return ClaimError::none;
}

ClaimError ResourceRegistry::check(const Resource& resource, ResourceToken parent) const {
    if (!resource.owner || resource.range.begin >= resource.range.end ||
        (resource.space.kind != SpaceKind::memory && resource.space.kind != SpaceKind::io &&
         resource.space.kind != SpaceKind::bus) ||
        (resource.kind != ClaimKind::window && resource.kind != ClaimKind::exclusive) ||
        (resource.space.kind != SpaceKind::bus && resource.space.segment) ||
        (resource.space.kind == SpaceKind::io && resource.range.end > 65536) ||
        (resource.space.kind == SpaceKind::bus && resource.range.end > 256)) {
        return ClaimError::invalid;
    }
    if (parent.node || parent.generation) {
        if (!live(parent)) {
            return ClaimError::stale;
        }
        const auto& enclosing = parent.node->resource_;
        if (enclosing.kind != ClaimKind::window || enclosing.space != resource.space ||
            !enclosing.range.contains(resource.range)) {
            return ClaimError::conflict;
        }
    }
    auto* siblings = parent.node ? parent.node->children_ : roots_;
    for (auto* sibling = siblings; sibling; sibling = sibling->next_) {
        if (sibling->resource_.space == resource.space &&
            sibling->resource_.range.overlaps(resource.range)) {
            return ClaimError::conflict;
        }
    }
    return ClaimError::none;
}

bool ResourceRegistry::find_gap(ResourceToken parent, uint64_t bytes, uint64_t alignment,
                                uint64_t ceiling, Range& output) const {
    output = {};
    if (!live(parent) || parent.node->resource_.kind != ClaimKind::window || !bytes || !alignment ||
        (alignment & (alignment - 1)))
        return false;
    const auto& window = parent.node->resource_;
    if (ceiling > window.range.end)
        ceiling = window.range.end;
    uint64_t cursor = window.range.begin;
    while (cursor < ceiling) {
        if (cursor > UINT64_MAX - (alignment - 1))
            return false;
        cursor = (cursor + alignment - 1) & ~(alignment - 1);
        if (cursor >= ceiling || bytes > ceiling - cursor)
            return false;
        Range candidate{cursor, cursor + bytes};
        bool conflict = false;
        for (auto* child = parent.node->children_; child; child = child->next_) {
            if (child->resource_.space == window.space &&
                child->resource_.range.overlaps(candidate)) {
                cursor = child->resource_.range.end;
                conflict = true;
                break;
            }
        }
        if (!conflict) {
            output = candidate;
            return true;
        }
    }
    return false;
}

ClaimError ResourceRegistry::release(ResourceToken token) {
    if (!live(token)) {
        return ClaimError::stale;
    }
    auto& node = *token.node;
    if (node.children_) {
        return ClaimError::busy;
    }
    auto** link = node.parent_ ? &node.parent_->children_ : &roots_;
    while (*link && *link != &node) {
        link = &(*link)->next_;
    }
    if (!*link) {
        return ClaimError::invalid;
    }
    *link = node.next_;
    node.registry_ = nullptr;
    node.parent_ = node.next_ = nullptr;
    --count_;
    return ClaimError::none;
}

bool ResourceRegistry::inspect(ResourceToken token, Resource& output) const {
    if (!live(token)) {
        return false;
    }
    output = token.node->resource_;
    return true;
}
}

namespace kernel::device {
bool OwnershipLedger::reserve(Space space, Range range, uint64_t owner) {
    if (range.begin >= range.end ||
        (space.kind != SpaceKind::memory && space.kind != SpaceKind::io &&
         space.kind != SpaceKind::configuration && space.kind != SpaceKind::bus) ||
        (space.kind != SpaceKind::configuration && space.kind != SpaceKind::bus && space.segment) ||
        (space.kind == SpaceKind::bus && range.end > 256) ||
        (space.kind != SpaceKind::memory && range.end > 65536)) {
        return false;
    }
    // Preflight the complete set before merging anything. Failure cannot erase
    // an earlier reservation, even when the new range spans multiple entries.
    for (size_t i = 0; i < count_; ++i) {
        const auto& entry = *entries_.find(i);
        if (entry.space == space && entry.range.overlaps(range) && entry.owner != owner) {
            return false;
        }
    }
    for (size_t i = 0; i < count_; ++i) {
        auto& entry = *entries_.find(i);
        if (entry.space == space && entry.owner == owner && entry.range.contains(range)) {
            return true;
        }
    }
    if (!has_room()) {
        return false;
    }
    // Keep disjoint and partially overlapping provenance extents separately;
    // monotonic metadata avoids release or merge races with borrowers.
    *entries_.find(count_++) = {space, range, owner};
    return true;
}

bool OwnershipLedger::owns(Space space, Range range, uint64_t owner) const {
    for (size_t i = 0; i < count_; ++i) {
        const auto& entry = *entries_.find(i);
        if (entry.space == space && entry.owner == owner && entry.range.contains(range))
            return true;
    }
    return false;
}

bool OwnershipLedger::take_configuration(uint16_t segment, uint16_t requester, uint64_t owner,
                                         bool& from_firmware) {
    from_firmware = false;
    if (!owner)
        return false;

    const Space space{SpaceKind::configuration, segment};
    const Range range{requester, uint64_t(requester) + 1};
    Entry* firmware = nullptr;
    for (size_t i = 0; i < count_; ++i) {
        auto& entry = *entries_.find(i);
        if (entry.space != space || !entry.range.overlaps(range))
            continue;
        if (entry.owner) {
            if (entry.owner != owner)
                return false;
            continue;
        }
        if (entry.range.begin != range.begin || entry.range.end != range.end)
            return false;
        firmware = &entry;
    }
    if (!firmware)
        return reserve(space, range, owner);

    // Replace the exact reservation in place after checking every overlap.
    firmware->owner = owner;
    from_firmware = true;
    return true;
}

}

namespace kernel::device {
bool OwnershipLedger::firmware_resources(Resource* output, size_t capacity, size_t& count) const {
    count = 0;
    for (size_t i = 0; i < count_; ++i) {
        const auto& r = *entries_.find(i);
        if (r.owner || r.space.kind == SpaceKind::configuration)
            continue;
        if (!output || count == capacity) {
            count = 0;
            return false;
        }
        output[count++] = {r.space, r.range, 1, ClaimKind::exclusive};
    }
    return true;
}
}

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
    if (node.registry_ || !resource.owner || resource.range.begin >= resource.range.end ||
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
    auto*& siblings = parent.node ? parent.node->children_ : roots_;
    for (auto* sibling = siblings; sibling; sibling = sibling->next_) {
        if (sibling->resource_.space == resource.space &&
            sibling->resource_.range.overlaps(resource.range)) {
            return ClaimError::conflict;
        }
    }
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
         space.kind != SpaceKind::configuration) ||
        (space.kind != SpaceKind::configuration && space.segment) ||
        (space.kind != SpaceKind::memory && range.end > 65536)) {
        return false;
    }
    // Preflight the complete set before merging anything. Failure cannot erase
    // an earlier reservation, even when the new range spans multiple entries.
    for (size_t i = 0; i < count_; ++i) {
        const auto& entry = entries_[i];
        if (entry.space == space && entry.range.overlaps(range) && entry.owner != owner) {
            return false;
        }
    }
    for (size_t i = 0; i < count_; ++i) {
        auto& entry = entries_[i];
        if (entry.space == space && entry.owner == owner && entry.range.contains(range)) {
            return true;
        }
    }
    if (count_ == capacity) {
        return false;
    }
    // Keep disjoint and partially overlapping provenance extents separately;
    // bounded monotonic metadata avoids release or merge races with borrowers.
    entries_[count_++] = {space, range, owner};
    return true;
}
}

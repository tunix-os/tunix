// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/user_regions.hpp>
#include <kernel/user_pmd.hpp>

namespace kernel::user {
namespace {
unsigned height(const Region* node) {
    return node ? node->height : 0;
}

size_t maximum(size_t a, size_t b) {
    return a > b ? a : b;
}

// Subtract the bytes before the first aligned address. The unsigned
// offset is valid even when rounding the address up would overflow.
size_t pmd_span(uintptr_t begin, uintptr_t end) {
    const auto skip = -begin & pmd::mask;
    return end - begin > skip ? end - begin - skip : 0;
}

void update(Region& node) {
    node.height = 1 + maximum(height(node.left), height(node.right));
    node.first = node.left ? node.left->first : node.begin;
    node.last = node.right ? node.right->last : node.end;
    node.gap = node.pmd_gap = 0;
    if (node.left) {
        const auto& left = *node.left;
        node.gap = maximum(left.gap, node.begin - left.last);
        node.pmd_gap = maximum(left.pmd_gap, pmd_span(left.last, node.begin));
    }
    if (node.right) {
        const auto& right = *node.right;
        node.gap = maximum(node.gap, maximum(right.gap, right.first - node.end));
        node.pmd_gap =
            maximum(node.pmd_gap, maximum(right.pmd_gap, pmd_span(node.end, right.first)));
    }
}

Region* rotate_left(Region* node) {
    auto* next = node->right;
    node->right = next->left;
    next->left = node;
    update(*node);
    update(*next);
    return next;
}

Region* rotate_right(Region* node) {
    auto* next = node->left;
    node->left = next->right;
    next->right = node;
    update(*node);
    update(*next);
    return next;
}

Region* balance(Region* node) {
    update(*node);
    const int delta = int(height(node->left)) - int(height(node->right));
    if (delta > 1) {
        if (height(node->left->right) > height(node->left->left)) {
            node->left = rotate_left(node->left);
        }
        return rotate_right(node);
    }
    if (delta < -1) {
        if (height(node->right->left) > height(node->right->right)) {
            node->right = rotate_right(node->right);
        }
        return rotate_left(node);
    }
    return node;
}

Region* add(Region* root, Region* node) {
    if (!root) {
        update(*node);
        return node;
    }
    if (node->begin < root->begin) {
        root->left = add(root->left, node);
    } else {
        root->right = add(root->right, node);
    }
    return balance(root);
}

Region* extract_first(Region* root, Region*& first) {
    if (!root->left) {
        first = root;
        return root->right;
    }
    root->left = extract_first(root->left, first);
    return balance(root);
}

Region* erase(Region* root, uintptr_t key, Region*& removed) {
    if (!root) {
        return nullptr;
    }
    if (key < root->begin) {
        root->left = erase(root->left, key, removed);
    } else if (key > root->begin) {
        root->right = erase(root->right, key, removed);
    } else {
        removed = root;
        if (!root->left) {
            return root->right;
        }
        if (!root->right) {
            return root->left;
        }
        Region* replacement;
        auto* right = extract_first(root->right, replacement);
        replacement->left = root->left;
        replacement->right = right;
        return balance(replacement);
    }
    return balance(root);
}

// UINTPTR_MAX is past the last usable byte of any half-open interval.
uintptr_t aligned(uintptr_t address, uintptr_t mask) {
    return address > UINTPTR_MAX - mask ? UINTPTR_MAX : (address + mask) & ~mask;
}

uintptr_t search_gap(const Region* node, uintptr_t& cursor, uintptr_t end, size_t bytes,
                     uintptr_t mask, size_t* visited) {
    if (!node || node->last <= cursor || cursor >= end || bytes > end - cursor) {
        return 0;
    }
    if (visited) {
        ++*visited;
    }
    if (node->first >= cursor) {
        if (bytes <= node->first - cursor)
            return cursor;
        // Cursor is always aligned. A gap can be large enough in bytes yet
        // have no suitable 2 MiB start. Use the exact PMD summary there, or
        // the ordinary span as an upper bound for other ELF alignments.
        const auto gap = mask == pmd::mask ? node->pmd_gap : node->gap;
        if (gap < bytes) {
            cursor = aligned(node->last, mask);
            return 0;
        }
    }
    if (const auto found = search_gap(node->left, cursor, end, bytes, mask, visited)) {
        return found;
    }
    const auto boundary = node->begin < end ? node->begin : end;
    if (cursor < boundary && bytes <= boundary - cursor) {
        return cursor;
    }
    if (node->end > cursor) {
        cursor = aligned(node->end, mask);
    }
    return search_gap(node->right, cursor, end, bytes, mask, visited);
}
}

Region* RegionIndex::find(uintptr_t address) const {
    auto* node = root_;
    while (node) {
        if (address < node->begin) {
            node = node->left;
        } else if (address >= node->end) {
            node = node->right;
        } else {
            return node;
        }
    }
    return nullptr;
}

Region* RegionIndex::lower_bound(uintptr_t address) const {
    auto* node = root_;
    Region* result = nullptr;
    while (node) {
        if (node->begin >= address) {
            result = node;
            node = node->left;
        } else {
            node = node->right;
        }
    }
    return result;
}

Region* RegionIndex::first_overlap(uintptr_t begin, uintptr_t end) const {
    if (begin >= end) {
        return nullptr;
    }
    if (auto* node = find(begin)) {
        return node;
    }
    auto* next = lower_bound(begin);
    return next && next->begin < end ? next : nullptr;
}

bool RegionIndex::covered(uintptr_t begin, uintptr_t end) const {
    if (begin >= end) {
        return false;
    }
    auto* node = find(begin);
    while (node && node->end < end) {
        const auto boundary = node->end;
        node = lower_bound(boundary);
        if (!node || node->begin != boundary) {
            return false;
        }
    }
    return node != nullptr;
}

bool RegionIndex::insert(Region& region) {
    if (!region.begin || region.begin >= region.end || first_overlap(region.begin, region.end)) {
        return false;
    }
    region.left = region.right = nullptr;
    root_ = add(root_, &region);
    ++count_;
    bytes_ += region.end - region.begin;
    return true;
}

Region* RegionIndex::remove(uintptr_t begin) {
    Region* removed = nullptr;
    root_ = erase(root_, begin, removed);
    if (removed) {
        removed->left = removed->right = nullptr;
        update(*removed);
        --count_;
        bytes_ -= removed->end - removed->begin;
    }
    return removed;
}

uintptr_t RegionIndex::find_gap(uintptr_t begin, uintptr_t end, size_t bytes,
                                size_t* visited) const {
    return find_aligned_gap(begin, end, bytes, 1, visited);
}

uintptr_t RegionIndex::find_aligned_gap(uintptr_t begin, uintptr_t end, size_t bytes,
                                        size_t alignment, size_t* visited) const {
    if (visited)
        *visited = 0;
    if (!begin || !bytes || !alignment || (alignment & (alignment - 1)))
        return 0;
    const auto mask = alignment - 1;
    auto cursor = aligned(begin, mask);
    if (cursor >= end || bytes > end - cursor)
        return 0;
    if (const auto found = search_gap(root_, cursor, end, bytes, mask, visited))
        return found;
    return cursor < end && bytes <= end - cursor ? cursor : 0;
}
}

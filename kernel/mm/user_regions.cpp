#include <kernel/user_regions.hpp>

namespace kernel::user {
namespace {
unsigned height(const Region* node) {
    return node ? node->height : 0;
}

size_t maximum(size_t a, size_t b) {
    return a > b ? a : b;
}

void update(Region& node) {
    node.height = 1 + maximum(height(node.left), height(node.right));
    node.first = node.left ? node.left->first : node.begin;
    node.last = node.right ? node.right->last : node.end;
    node.gap = 0;
    if (node.left) {
        node.gap = maximum(node.left->gap, node.begin - node.left->last);
    }
    if (node.right) {
        node.gap = maximum(node.gap, maximum(node.right->gap, node.right->first - node.end));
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

uintptr_t search_gap(const Region* node, uintptr_t& cursor, uintptr_t end, size_t bytes,
                     size_t* visited) {
    if (!node || node->last <= cursor || cursor >= end) {
        return 0;
    }
    if (visited) {
        ++*visited;
    }
    if (node->first >= end) {
        return bytes <= end - cursor ? cursor : 0;
    }
    // No internal gap can satisfy this request. Skip the entire subtree and
    // leave its trailing gap for the caller (or the next subtree) to check.
    if (node->first >= cursor && node->last <= end &&
        maximum(node->first - cursor, node->gap) < bytes) {
        cursor = node->last;
        return 0;
    }
    if (const auto found = search_gap(node->left, cursor, end, bytes, visited)) {
        return found;
    }
    const auto boundary = node->begin < end ? node->begin : end;
    if (cursor < boundary && bytes <= boundary - cursor) {
        return cursor;
    }
    if (node->end > cursor) {
        cursor = node->end;
    }
    return search_gap(node->right, cursor, end, bytes, visited);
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
    if (visited) {
        *visited = 0;
    }
    if (!begin || begin >= end || !bytes || bytes > end - begin) {
        return 0;
    }
    auto cursor = begin;
    if (const auto found = search_gap(root_, cursor, end, bytes, visited)) {
        return found;
    }
    return cursor < end && bytes <= end - cursor ? cursor : 0;
}

uintptr_t RegionIndex::find_aligned_gap(uintptr_t begin, uintptr_t end, size_t bytes,
                                        size_t alignment) const {
    if (!alignment || (alignment & (alignment - 1)))
        return 0;
    const auto mask = alignment - 1;
    do {
        if (begin > UINTPTR_MAX - mask)
            return 0;
        begin = find_gap((begin + mask) & ~mask, end, bytes);
        // An unaligned gap advances to the next aligned candidate on retry.
    } while (begin & mask);
    return begin;
}
}

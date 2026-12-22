// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fair_queue.hpp>

namespace kernel::sched {
namespace {
bool earlier(const FairNode& a, const FairNode& b) {
    return a.absolute_deadline < b.absolute_deadline ||
           (a.absolute_deadline == b.absolute_deadline && a.tie_before(b));
}

unsigned height(const FairNode* node) {
    return node ? node->height : 0;
}

void update(FairNode& node) {
    const auto left = height(node.left), right = height(node.right);
    node.height = 1 + (left > right ? left : right);
    node.minimum_runtime = node.absolute_runtime;
    node.minimum_coordinate = node.absolute_runtime < node.absolute_deadline
                                  ? node.absolute_runtime
                                  : node.absolute_deadline;
    node.maximum_coordinate = node.absolute_runtime > node.absolute_deadline
                                  ? node.absolute_runtime
                                  : node.absolute_deadline;
    FairNode* children[] = {node.left, node.right};
    for (auto* child : children) {
        if (child && child->minimum_coordinate < node.minimum_coordinate)
            node.minimum_coordinate = child->minimum_coordinate;
        if (child && child->maximum_coordinate > node.maximum_coordinate)
            node.maximum_coordinate = child->maximum_coordinate;
    }
    if (node.left && node.left->minimum_runtime < node.minimum_runtime)
        node.minimum_runtime = node.left->minimum_runtime;
    if (node.right && node.right->minimum_runtime < node.minimum_runtime)
        node.minimum_runtime = node.right->minimum_runtime;
}

FairNode* rotate_left(FairNode* node) {
    auto* next = node->right;
    node->right = next->left;
    next->left = node;
    update(*node);
    update(*next);
    return next;
}

FairNode* rotate_right(FairNode* node) {
    auto* next = node->left;
    node->left = next->right;
    next->right = node;
    update(*node);
    update(*next);
    return next;
}

FairNode* balance(FairNode* node) {
    update(*node);
    const auto delta = int(height(node->left)) - int(height(node->right));
    if (delta > 1) {
        if (height(node->left->right) > height(node->left->left))
            node->left = rotate_left(node->left);
        return rotate_right(node);
    }
    if (delta < -1) {
        if (height(node->right->left) > height(node->right->right))
            node->right = rotate_right(node->right);
        return rotate_left(node);
    }
    return node;
}

FairNode* add(FairNode* root, FairNode* node) {
    if (!root) {
        update(*node);
        return node;
    }
    if (earlier(*node, *root))
        root->left = add(root->left, node);
    else
        root->right = add(root->right, node);
    return balance(root);
}

FairNode* extract_first(FairNode* root, FairNode*& first) {
    if (!root->left) {
        first = root;
        return root->right;
    }
    root->left = extract_first(root->left, first);
    return balance(root);
}

FairNode* erase(FairNode* root, const FairNode& node) {
    if (earlier(node, *root)) {
        root->left = erase(root->left, node);
    } else if (earlier(*root, node)) {
        root->right = erase(root->right, node);
    } else {
        if (!root->left)
            return root->right;
        if (!root->right)
            return root->left;
        FairNode* replacement;
        auto* right = extract_first(root->right, replacement);
        replacement->left = root->left;
        replacement->right = right;
        return balance(replacement);
    }
    return balance(root);
}

}

int64_t FairNode::runtime_value() const {
    return owner_ ? int64_t(absolute_runtime - owner_->origin_) : runtime;
}

int64_t FairNode::deadline_value() const {
    return owner_ ? int64_t(absolute_deadline - owner_->origin_) : deadline;
}

int64_t FairNode::minimum_value() const {
    return int64_t(minimum_runtime - (owner_ ? owner_->origin_ : 0));
}

bool FairQueue::insert(FairNode& node) {
    if (node.queued())
        return false;
    node.absolute_runtime = origin_ + node.runtime;
    node.absolute_deadline = origin_ + node.deadline;
    for (auto* cursor = root_; cursor;) {
        if (earlier(node, *cursor))
            cursor = cursor->left;
        else if (earlier(*cursor, node))
            cursor = cursor->right;
        else
            return false;
    }
    node.left = node.right = nullptr;
    node.owner_ = this;
    root_ = add(root_, &node);
    ++count_;
    return true;
}

bool FairQueue::remove(FairNode& node) {
    if (node.owner_ != this)
        return false;
    node.runtime = node.runtime_value();
    node.deadline = node.deadline_value();
    root_ = erase(root_, node);
    node.left = node.right = nullptr;
    node.owner_ = nullptr;
    node.height = 1;
    node.minimum_runtime = node.runtime;
    --count_;
    return true;
}

FairNode* FairQueue::eligible(int64_t limit, size_t* visited) const {
    if (visited)
        *visited = 0;
    const auto absolute_limit = origin_ + limit;
    auto* node = root_;
    while (node) {
        if (visited)
            ++*visited;
        if (node->minimum_runtime > absolute_limit)
            return nullptr;
        if (node->left && node->left->minimum_runtime <= absolute_limit) {
            node = node->left;
        } else if (node->absolute_runtime <= absolute_limit) {
            return node;
        } else {
            node = node->right;
        }
    }
    return nullptr;
}

bool FairQueue::runtime_before(const FairNode& boundary, int64_t& out, size_t* visited) const {
    if (visited)
        *visited = 0;
    bool found = false;
    const auto deadline = origin_ + boundary.deadline_value();
    for (auto* node = root_; node;) {
        if (visited)
            ++*visited;
        if (node->absolute_deadline > deadline ||
            (node->absolute_deadline == deadline && !node->tie_before(boundary))) {
            node = node->left;
            continue;
        }
        auto minimum = node->absolute_runtime;
        if (node->left && node->left->minimum_runtime < minimum)
            minimum = node->left->minimum_runtime;
        if (!found || minimum - origin_ < out)
            out = int64_t(minimum - origin_);
        found = true;
        node = node->right;
    }
    return found;
}

bool FairQueue::translate(int64_t offset) {
    const auto origin = origin_ + offset;
    constexpr __int128 epoch_limit = __int128(1) << 88;
    if (origin < -epoch_limit || origin > epoch_limit ||
        (root_ && (root_->minimum_coordinate - origin < INT64_MIN ||
                   root_->maximum_coordinate - origin > INT64_MAX)))
        return false;
    origin_ = origin;
    return true;
}
}

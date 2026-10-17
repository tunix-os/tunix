#include <kernel/fair_queue.hpp>

namespace kernel::sched {
namespace {
bool earlier(const FairNode& a, const FairNode& b) {
    return a.deadline < b.deadline || (a.deadline == b.deadline && a.identity < b.identity);
}

unsigned height(const FairNode* node) {
    return node ? node->height : 0;
}

void update(FairNode& node) {
    const auto left = height(node.left), right = height(node.right);
    node.height = 1 + (left > right ? left : right);
    node.minimum_runtime = node.runtime;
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

bool can_translate(const FairNode* node, int64_t offset) {
    if (!node)
        return true;
    const auto runtime = __int128(node->runtime) - offset;
    const auto deadline = __int128(node->deadline) - offset;
    return runtime >= INT64_MIN && runtime <= INT64_MAX && deadline >= INT64_MIN &&
           deadline <= INT64_MAX && can_translate(node->left, offset) &&
           can_translate(node->right, offset);
}

void translate_nodes(FairNode* node, int64_t offset) {
    if (!node)
        return;
    node->runtime -= offset;
    node->deadline -= offset;
    node->minimum_runtime -= offset;
    translate_nodes(node->left, offset);
    translate_nodes(node->right, offset);
}
}

bool FairQueue::insert(FairNode& node) {
    if (node.queued())
        return false;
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
    auto* node = root_;
    while (node) {
        if (visited)
            ++*visited;
        if (node->minimum_runtime > limit)
            return nullptr;
        if (node->left && node->left->minimum_runtime <= limit) {
            node = node->left;
        } else if (node->runtime <= limit) {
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
    for (auto* node = root_; node;) {
        if (visited)
            ++*visited;
        if (!earlier(*node, boundary)) {
            node = node->left;
            continue;
        }
        auto minimum = node->runtime;
        if (node->left && node->left->minimum_runtime < minimum)
            minimum = node->left->minimum_runtime;
        if (!found || minimum < out)
            out = minimum;
        found = true;
        node = node->right;
    }
    return found;
}

bool FairQueue::translate(int64_t offset) {
    if (!can_translate(root_, offset))
        return false;
    translate_nodes(root_, offset);
    return true;
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

namespace tunix::internal {
// Intrusive AVL membership; the owner supplies locking and lifetime. Nodes are
// never copied during removal, so concurrent owning references remain stable.
struct ObjectNode {
    ObjectNode *left = nullptr, *right = nullptr;
    unsigned __int128 key = 0;
    void* object = nullptr;
    unsigned height = 1;
};

class ObjectIndex {
public:
    ObjectNode* lower_bound(unsigned __int128 key) const {
        auto* node = root_;
        ObjectNode* result = nullptr;
        while (node) {
            if (node->key >= key) {
                result = node;
                node = node->left;
            } else
                node = node->right;
        }
        return result;
    }

    ObjectNode* find(unsigned __int128 key) const {
        auto* node = lower_bound(key);
        return node && node->key == key ? node : nullptr;
    }

    ObjectNode* floor(unsigned __int128 key) const {
        auto* node = root_;
        ObjectNode* result = nullptr;
        while (node) {
            if (node->key <= key) {
                result = node;
                node = node->right;
            } else
                node = node->left;
        }
        return result;
    }

    bool insert(ObjectNode& node, unsigned __int128 key, void* object) {
        if (find(key))
            return false;
        node = {nullptr, nullptr, key, object, 1};
        root_ = add(root_, &node);
        ++count_;
        return true;
    }

    bool remove(ObjectNode& node) {
        if (find(node.key) != &node)
            return false;
        root_ = erase(root_, node.key);
        node.left = node.right = nullptr;
        node.height = 1;
        --count_;
        return true;
    }

    size_t count() const {
        return count_;
    }

private:
    static unsigned height(ObjectNode* node) {
        return node ? node->height : 0;
    }

    static void update(ObjectNode* node) {
        const auto a = height(node->left), b = height(node->right);
        node->height = 1 + (a > b ? a : b);
    }

    static ObjectNode* left(ObjectNode* node) {
        auto* next = node->right;
        node->right = next->left;
        next->left = node;
        update(node);
        update(next);
        return next;
    }

    static ObjectNode* right(ObjectNode* node) {
        auto* next = node->left;
        node->left = next->right;
        next->right = node;
        update(node);
        update(next);
        return next;
    }

    static ObjectNode* balance(ObjectNode* node) {
        update(node);
        const int delta = int(height(node->left)) - int(height(node->right));
        if (delta > 1) {
            if (height(node->left->right) > height(node->left->left))
                node->left = left(node->left);
            return right(node);
        }
        if (delta < -1) {
            if (height(node->right->left) > height(node->right->right))
                node->right = right(node->right);
            return left(node);
        }
        return node;
    }

    static ObjectNode* add(ObjectNode* root, ObjectNode* node) {
        if (!root)
            return node;
        if (node->key < root->key)
            root->left = add(root->left, node);
        else
            root->right = add(root->right, node);
        return balance(root);
    }

    static ObjectNode* first(ObjectNode* root, ObjectNode*& result) {
        if (!root->left) {
            result = root;
            return root->right;
        }
        root->left = first(root->left, result);
        return balance(root);
    }

    static ObjectNode* erase(ObjectNode* root, unsigned __int128 key) {
        if (key < root->key)
            root->left = erase(root->left, key);
        else if (key > root->key)
            root->right = erase(root->right, key);
        else {
            if (!root->left)
                return root->right;
            if (!root->right)
                return root->left;
            ObjectNode* next;
            auto* remainder = first(root->right, next);
            next->left = root->left;
            next->right = remainder;
            return balance(next);
        }
        return balance(root);
    }

    ObjectNode* root_ = nullptr;
    size_t count_ = 0;
};
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fair_ledger.hpp>

namespace kernel::sched {
namespace {
using Node = FairLedgerNode;
using Aggregate = FairAggregate;

Aggregate combine(Aggregate a, const Aggregate& b) {
    a.sum += b.sum;
    a.weight += b.weight;
    a.count += b.count;
    if (b.minimum < a.minimum)
        a.minimum = b.minimum;
    if (b.maximum > a.maximum)
        a.maximum = b.maximum;
    return a;
}

unsigned height(const Node* n) {
    return n ? n->height : 0;
}

void clear(Node* n) {
    if (!n)
        return;
    n->cleared = true;
    n->debt = {};
    if (n->delayed)
        n->active = false;
}

void push(Node& n) {
    if (n.cleared) {
        clear(n.left);
        clear(n.right);
        n.cleared = false;
    }
}

void update(Node& n) {
    n.height = 1 + (height(n.left) > height(n.right) ? height(n.left) : height(n.right));
    n.ready = n.debt = {};
    if (n.active) {
        auto& a = n.delayed ? n.debt : n.ready;
        a = {n.runtime * n.weight, n.weight, 1, n.runtime, n.deadline};
    }
    if (n.left) {
        n.left->parent = &n;
        n.ready = combine(n.ready, n.left->ready);
        n.debt = combine(n.debt, n.left->debt);
    }
    if (n.right) {
        n.right->parent = &n;
        n.ready = combine(n.ready, n.right->ready);
        n.debt = combine(n.debt, n.right->debt);
    }
}

Node* left(Node* n) {
    push(*n);
    auto* next = n->right;
    push(*next);
    next->parent = n->parent;
    n->right = next->left;
    next->left = n;
    update(*n);
    update(*next);
    return next;
}

Node* right(Node* n) {
    push(*n);
    auto* next = n->left;
    push(*next);
    next->parent = n->parent;
    n->left = next->right;
    next->right = n;
    update(*n);
    update(*next);
    return next;
}

Node* balance(Node* n) {
    update(*n);
    const int delta = int(height(n->left)) - int(height(n->right));
    if (delta > 1) {
        if (height(n->left->right) > height(n->left->left))
            n->left = left(n->left);
        return right(n);
    }
    if (delta < -1) {
        if (height(n->right->left) > height(n->right->right))
            n->right = right(n->right);
        return left(n);
    }
    return n;
}

bool before(const Node& a, const Node& b) {
    return a.runtime < b.runtime || (a.runtime == b.runtime && uintptr_t(&a) < uintptr_t(&b));
}

Node* add(Node* root, Node* n) {
    if (!root) {
        update(*n);
        return n;
    }
    push(*root);
    if (before(*n, *root))
        root->left = add(root->left, n);
    else
        root->right = add(root->right, n);
    return balance(root);
}

Node* first(Node* root, Node*& result) {
    push(*root);
    if (!root->left) {
        result = root;
        return root->right;
    }
    root->left = first(root->left, result);
    return balance(root);
}

Node* erase(Node* root, const Node& n) {
    push(*root);
    if (before(n, *root))
        root->left = erase(root->left, n);
    else if (before(*root, n))
        root->right = erase(root->right, n);
    else {
        if (!root->left)
            return root->right;
        if (!root->right)
            return root->left;
        Node* replacement;
        auto* remaining = first(root->right, replacement);
        replacement->left = root->left;
        replacement->right = remaining;
        return balance(replacement);
    }
    return balance(root);
}

void clear_prefix(Node* n, __int128 limit, size_t* visited) {
    if (!n || !n->debt.count)
        return;
    if (visited)
        ++*visited;
    push(*n);
    if (n->runtime <= limit) {
        clear(n->left);
        if (n->delayed)
            n->active = false;
        clear_prefix(n->right, limit, visited);
    } else {
        clear_prefix(n->left, limit, visited);
    }
    update(*n);
}
}

void FairLedger::insert(Node& n) {
    n.left = n.right = n.parent = nullptr;
    n.height = 1;
    n.cleared = false;
    root_ = add(root_, &n);
    root_->parent = nullptr;
}

void FairLedger::remove(Node& n) {
    root_ = erase(root_, n);
    if (root_)
        root_->parent = nullptr;
    n.left = n.right = n.parent = nullptr;
    n.cleared = false;
}

bool FairLedger::active(const Node& n) {
    if (!n.active)
        return false;
    if (n.delayed)
        for (auto* p = &n; p; p = p->parent)
            if (p->cleared)
                return false;
    return true;
}

Aggregate FairLedger::total() const {
    return root_ ? combine(root_->ready, root_->debt) : Aggregate{};
}

void FairLedger::prune(size_t* visited) {
    if (visited)
        *visited = 0;
    if (!root_ || !root_->debt.count)
        return;
    // F(x)=sum_ready(w*(v-x))+sum_delayed(v>x,w*(v-x)). F is
    // monotone. Its last nonnegative key is exactly the fixed point reached
    // by repeatedly removing the minimum eligible delayed entity. Carry the
    // greater-key suffix while descending, avoiding repeated prefix queries.
    Aggregate suffix;
    const auto ready = root_->ready;
    __int128 cutoff = 0;
    bool found = false;
    for (auto* n = root_; n;) {
        if (visited)
            ++*visited;
        push(*n);
        auto greater = suffix;
        if (n->right)
            greater = combine(greater, n->right->debt);
        const auto difference =
            ready.sum + greater.sum - n->runtime * (ready.weight + greater.weight);
        if (difference >= 0) {
            cutoff = n->runtime;
            found = true;
            n = n->right;
        } else {
            if (n->active && n->delayed)
                greater = combine(greater,
                                  {n->runtime * n->weight, n->weight, 1, n->runtime, n->deadline});
            suffix = greater;
            n = n->left;
        }
    }
    if (found)
        clear_prefix(root_, cutoff, visited);
}
}

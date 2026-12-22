// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/page_index.hpp>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

static unsigned live, peak;
static bool refuse;

namespace kernel::memory {
void* allocate(size_t bytes, size_t) {
    if (refuse)
        return nullptr;
    auto* p = malloc(bytes);
    assert(p);
    peak = std::max(peak, ++live);
    return p;
}

bool deallocate(void* ptr) {
    assert(ptr && live);
    --live;
    free(ptr);
    return true;
}
}

struct Page {
    uint64_t number;

    uint64_t index_key() const {
        return number;
    }
};

using Tree = kernel::cache::PageIndex<Page>;

int main() {
    Tree tree;
    std::mt19937_64 random(17);
    constexpr size_t count = 65536;
    std::vector<Page> pages(count), others(count);
    std::vector<unsigned> order(count);
    for (unsigned mode = 0; mode < 3; ++mode) {
        for (unsigned i = 0; i < count; ++i) {
            const auto key = mode == 0   ? i
                             : mode == 1 ? UINT64_MAX - (uint64_t(i) << 47)
                                         : random();
            pages[i] = others[i] = {key};
            order[i] = i;
        }
        if (mode)
            std::shuffle(order.begin(), order.end(), random);
        for (auto i : order) {
            Tree::Changes changes;
            auto& page = pages[i];
            bool split = false;
            assert(!tree.find(page.number, &split) && !changes.available());
            auto result = tree.insert(page, changes);
            assert(split == (result == Tree::Result::need_branch));
            if (result == Tree::Result::need_branch) {
                refuse = true;
                assert(!changes.prepare());
                refuse = false;
                assert(!tree.find(page.number));
                assert(changes.prepare() && changes.available());
                result = tree.insert(page, changes);
            }
            assert(result == Tree::Result::inserted);
            assert(tree.find(page.number) == &page);
            assert(tree.insert(others[i], changes) == Tree::Result::exists);
            assert(!tree.replace(others[i], nullptr, changes));
        }
        if (!mode)
            assert(peak < count / 60); // Contiguous run, one leaf branch per 64 entries.
        std::shuffle(order.begin(), order.end(), random);
        {
            Tree::Changes retired;
            for (auto i : order) {
                auto& page = pages[i];
                assert(tree.find(page.number) == &page);
                assert(!tree.replace(page, &others[i ^ 1], retired));
                assert(tree.replace(page, &others[i], retired));
                assert(!tree.replace(page, nullptr, retired));
                assert(tree.find(page.number) == &others[i]);
                assert(tree.replace(others[i], nullptr, retired));
                assert(!tree.find(page.number));
            }
            assert(tree.empty());
        }
        assert(live == 0);
    }
    puts(
        "PASS: dense and sparse page index, branch allocation failure, replacement and retirement");
}

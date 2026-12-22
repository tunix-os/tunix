// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/task_index.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>

namespace kernel::user {
namespace {
struct Header {
    task_resource::Ticket charge;
    void* base;
};
}

void* IndexMemory::allocate(size_t bytes, size_t alignment) {
    if (!alignment || (alignment & (alignment - 1)) || alignment > 4096)
        return nullptr;
    if (alignment < alignof(Header))
        alignment = alignof(Header);
    const size_t offset = (sizeof(Header) + alignment - 1) & ~(alignment - 1);
    if (bytes > SIZE_MAX - offset)
        return nullptr;
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               bytes + offset) != task_resource::Error::none)
        return nullptr;
    auto* base = memory::allocate(bytes + offset, alignment);
    if (!base)
        return nullptr;
    auto* result = static_cast<uint8_t*>(base) + offset;
    auto* header = new (result - sizeof(Header)) Header;
    header->base = base;
    header->charge = static_cast<task_resource::Ticket&&>(charge);
    header->charge.commit();
    return result;
}

void IndexMemory::deallocate(void* pointer) {
    auto* header = reinterpret_cast<Header*>(static_cast<uint8_t*>(pointer) - sizeof(Header));
    auto charge = static_cast<task_resource::Ticket&&>(header->charge);
    auto* base = header->base;
    header->~Header();
    if (!memory::deallocate(base))
        debug::panic("identity", "index reclamation failed");
}

#if TUNIX_SELF_TESTS
bool id_index_self_test() {
    const auto before = task_resource::statistics();
    using Index = IdIndex<uintptr_t, IndexMemory>;
    // Bootstrap has a small stack; charge the directory root like other index
    // storage rather than putting a population-sized diagnostic on that stack.
    auto* storage = IndexMemory::allocate(sizeof(Index), alignof(Index));
    if (!storage)
        return false;
    auto& index = *new (storage) Index;
    bool okay = true;
    unsigned count = 0;
    for (; count < 65536; ++count) {
        auto result = index.reserve();
        if (result.error != Index::Error::none) {
            okay = false;
            break;
        }
        if (result.identity.number != count + 1 || result.identity.generation != 1 ||
            !index.publish(result.identity, count + 1)) {
            okay = false;
            ++count;
            break;
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        uintptr_t value = 0;
        const Index::Identity identity{i + 1, 1};
        if (!index.visit(identity, [&](uintptr_t entry) { value = entry; }) || value != i + 1)
            okay = false;
        if (!index.release(identity))
            okay = false;
        if (index.visit(identity, [](uintptr_t) {}))
            okay = false;
    }
    if (!index.clear())
        okay = false;
    index.~Index();
    IndexMemory::deallocate(storage);
    const auto after = task_resource::statistics();
    if (before.bytes != after.bytes || before.metadata.count() != after.metadata.count())
        okay = false;
    if (okay)
        KLOG(info, "identity",
             "65536 sparse identities: allocation/publication/reclamation passed");
    return okay;
}
#endif
}

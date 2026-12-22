// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/frame_cache.hpp>
#include <kernel/memory.hpp>
#include <kernel/page_index.hpp>
#include <kernel/partition_view.hpp>
#include <kernel/task_resources.hpp>
#include <tunix/abi.h>

namespace kernel::partition {
/**
 * Scratch view for journal recovery before PID 1 trusts the root table.
 * Only the checker sees the writable descriptor. No operation on this view
 * can write through to the underlying partition, including sync and close.
 *
 * Serialize all calls with the descriptor gate. The retained read-only lease
 * excludes media edits. Each modified page and its possible radix branch are
 * charged on demand. A failed replay discards the entire view.
 */
class Preview {
    struct Page {
        task_resource::Ticket charge;
        uint64_t index;
        Page* next;
        // Do not turn each recovered 4 KiB block plus a small header
        // into a two-page kernel mapping and a shootdown at teardown.
        uint8_t* bytes = nullptr;

        ~Page() {
            if (bytes)
                memory::release_frame(uintptr_t(bytes) - memory::direct_base);
        }

        uint64_t index_key() const {
            return index;
        }
    };

    ReadOnlyView source_;
    cache::PageIndex<Page> index_;
    Page* first_ = nullptr;
    uint64_t length_ = 0;

    // The first write initializes the entire accessible part of the page
    // before publication. A complete after-image needs no home-block read.
    long materialize(uint64_t index, size_t within, const uint8_t* data, size_t n) {
        const auto offset = index * memory::page_size;
        const auto left = length_ - offset;
        const auto valid = left < memory::page_size ? left : memory::page_size;
        task_resource::Ticket charge;
        using Index = cache::PageIndex<Page>;
        if (task_resource::reserve(charge, task_resource::Kind::metadata,
                                   task_resource::Origin::user,
                                   sizeof(Page) + memory::page_size + Index::branch_bytes) !=
            task_resource::Error::none)
            return -TU_ENOMEM;
        auto* storage = memory::allocate(sizeof(Page), alignof(Page));
        if (!storage)
            return -TU_ENOMEM;
        auto* fresh = new (storage) Page;
        fresh->index = index;
        fresh->next = first_;
        fresh->charge = static_cast<task_resource::Ticket&&>(charge);
        const auto physical = memory::allocate_frame();
        long e = -TU_ENOMEM;
        if (physical) {
            fresh->bytes = reinterpret_cast<uint8_t*>(memory::direct_base + physical);
            e = n == valid ? 0 : source_.read(offset, fresh->bytes, valid);
        }
        if (!e) {
            __builtin_memcpy(fresh->bytes + within, data, n);
            Index::Changes changes;
            auto result = index_.insert(*fresh, changes);
            if (result == Index::Result::need_branch && changes.prepare())
                result = index_.insert(*fresh, changes);
            if (result != Index::Result::inserted)
                e = -TU_ENOMEM;
        }
        if (e) {
            fresh->~Page();
            memory::deallocate(fresh);
            return e;
        }
        fresh->charge.commit();
        first_ = fresh;
        return 0;
    }

public:
    ~Preview() {
        cache::PageIndex<Page>::Changes changes;
        while (first_) {
            auto* page = first_;
            first_ = page->next;
            index_.replace(*page, nullptr, changes);
            page->~Page();
            memory::deallocate(page);
        }
    }

    /// Retain one partition lease for the checker and subsequent policy read.
    long open(const block::Device& device, unsigned number) {
        if (auto e = source_.open_partition(device, number))
            return e;
        const auto r = source_.reader();
        length_ = r.sectors * r.sector_bytes;
        return 0;
    }

    /// Borrow only under the same descriptor gate. Offsets are partition-relative.
    Reader reader() {
        auto view = source_.reader();
        view.context = this;
        view.read = [](void* p, uint64_t offset, void* out, size_t n) {
            return !static_cast<Preview*>(p)->transfer(offset, out, n, false);
        };
        return view;
    }

    /// Copy a byte range. On error the caller must abandon this replay attempt.
    long transfer(uint64_t offset, void* data, size_t bytes, bool write) {
        if (offset > length_ || bytes > length_ - offset)
            return -TU_EINVAL;
        auto* buffer = static_cast<uint8_t*>(data);
        while (bytes) {
            const auto index = offset / memory::page_size;
            const auto within = offset % memory::page_size;
            const auto room = memory::page_size - within;
            const auto n = bytes < room ? bytes : room;
            auto* page = index_.find(index);
            if (write) {
                if (page)
                    __builtin_memcpy(page->bytes + within, buffer, n);
                else if (auto e = materialize(index, within, buffer, n))
                    return e;
            } else if (page) {
                __builtin_memcpy(buffer, page->bytes + within, n);
            } else if (auto e = source_.read(offset, buffer, n)) {
                return e;
            }
            offset += n;
            buffer += n;
            bytes -= n;
        }
        return 0;
    }
};
}

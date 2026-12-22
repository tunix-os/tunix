// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/partition_view.hpp>
#include <kernel/partition_preview.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/vfs.hpp>
#include <kernel/block_observation.hpp>
#include <kernel/heap.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <tunix/abi.h>
#include <new>

namespace kernel::partition {
void self_test() {
#if TUNIX_AHCI_TEST
    auto require = [](bool value, unsigned line = __builtin_LINE()) {
        if (!value) {
            console::printf("partition-test: failed at line %u\n", uint64_t(line));
            debug::panic("partition-test", "partition discovery or bounded read failed");
        }
    };

    // Keep the parser workspace and copied catalog off the kernel stack.
    struct State {
        Workspace workspace;
        Catalog catalog;
        uint8_t bytes[8192];
    };

    auto* storage = memory::allocate(sizeof(State), alignof(State));
    require(storage);
    auto* state = new (storage) State{};
    for (unsigned disk = 0; disk < 2; ++disk) {
        ReadOnlyView whole, first, alias, second;
        const auto& device = *block::device(disk);
        auto metadata = [&] {
            struct tunix_hardware_query query{};
            query.kind = TU_HARDWARE_BLOCK_MEDIA;
            require(!block::observation::query(query) && query.count > disk);
            return query.records.media[disk];
        };
        auto* backing = cache::block_object(device);
        require(backing);
        constexpr uint64_t scratch_lba = 16384, scratch_page = scratch_lba / 8;
        cache::Lease page;
        require(!cache::acquire(*backing, scratch_page, page) && !page.data()[0]);
        require(whole.open_disk(device) == -TU_EBUSY); // Existing page owner.
        WritableView writer, competitor;
        require(writer.open_disk(device) == -TU_EBUSY);
        page.writable()[0] = 0;
        page.reset();
        require(whole.open_disk(device) == -TU_EBUSY); // Dirty data is never discarded.
        require(writer.open_disk(device) == -TU_EBUSY);
        require(!cache::flush(*backing));

        // Change the physical sector after caching it. Admission must invalidate
        // the clean old page, and cannot race a retained mutation completion.
        for (auto& byte : state->bytes)
            byte = 0;
        state->bytes[0] = 0x5a;
        block::Io write;
        require(block::submit(device, {block::Operation::write, scratch_lba, 1, 512}, state->bytes,
                              write) == block::Error::none);
        require(block::wait(write) == block::Error::none);
        require(whole.open_disk(device) == -TU_EAGAIN);
        require(block::release(write));
        require(!whole.open_disk(*block::device(disk)));
        require(!whole.read(scratch_lba * 512, state->bytes, 1) && state->bytes[0] == 0x5a);
        block::Io refused;
        require(block::submit(device, {block::Operation::write, scratch_lba, 1, 512}, state->bytes,
                              refused) == block::Error::busy);
        require(
            block::submit(device,
                          {block::Operation::write, scratch_lba, 1, 512, block::Service::writeback},
                          state->bytes, refused) == block::Error::busy);
        require(block::submit(device, {block::Operation::flush, 0, 0, 0}, nullptr, refused) ==
                block::Error::busy);
        require(!cache::acquire(*backing, scratch_page, page) && !page.writable());
        page.reset();
        require(cache::flush(*backing) == -TU_EROFS && !backing->failure);
        require(whole.discover(state->workspace, state->catalog) == Error::none);
        const auto read_lease = metadata().lease;
        require(read_lease && !(metadata().flags & TU_MEDIA_WRITE_OWNER));
        ReadOnlyView peer;
        require(!peer.open_disk(device) &&
                peer.discover(state->workspace, state->catalog) == Error::none);
        require(metadata().lease == read_lease);
        peer.reset();
        require(metadata().lease == read_lease);
        const auto& catalog = state->catalog;
        require(catalog.count == 2 && catalog.format == (disk ? Format::mbr : Format::gpt));
        require(catalog.entries[0].first == 2049 && catalog.entries[0].sectors == 17 &&
                catalog.entries[1].number == 3);
        require(!whole.slice(catalog.entries[0], first));
        require(!whole.slice(catalog.entries[0], alias));
        require(!whole.slice(catalog.entries[1], second));
        // Slices retain the physical cache identity after their parent closes.
        whole.reset();
        require(metadata().lease == read_lease);
        for (unsigned i = 0; i < 2; ++i) {
            auto& view = i ? second : first;
            require(!view.read(1, state->bytes, sizeof(state->bytes)));
            for (unsigned j = 0; j < sizeof(state->bytes); ++j)
                require(state->bytes[j] == uint8_t((j + 1) * 17 + i * 31));
        }
        require(!alias.read(17 * 512 - 1, state->bytes, 1));
        require(state->bytes[0] == uint8_t((17 * 512 - 1) * 17));
        require(!alias.read(17 * 512, nullptr, 0));
        require(alias.read(17 * 512, state->bytes, 1) == -TU_EINVAL);
        require(alias.read(UINT64_MAX, state->bytes, 2) == -TU_EINVAL);
        const auto before = cache::statistics().resident;
        require(!first.read(1, state->bytes, sizeof(state->bytes)));
        require(!alias.read(1, state->bytes, sizeof(state->bytes)));
        require(cache::statistics().resident == before); // No duplicate partition pages.
        first.reset();
        second.reset();
        require(block::submit(device, {block::Operation::flush, 0, 0, 0}, nullptr, refused) ==
                block::Error::busy); // The final slice still owns admission.
        require(metadata().lease == read_lease);
        alias.reset();
        require(!metadata().flags);

        // Replay on a private descriptor. A full page, a crossing edit
        // and the last partial page share a lifetime but never reach media.
        {
            Preview preview;
            require(!preview.open(device, 1));
            require(competitor.open_partition(device, 1) == -TU_EBUSY);
            auto& bytes = state->bytes;
            __builtin_memset(bytes, 0x3a, 4096);
            require(!preview.transfer(0, bytes, 4096, true));
            __builtin_memset(bytes, 0x58, 12);
            require(!preview.transfer(4090, bytes, 12, true));
            require(!preview.transfer(8192 + 1, bytes, 12, true));
            require(preview.transfer(17 * 512 - 1, bytes, 2, true) == -TU_EINVAL);
            const auto view = preview.reader();
            require(view.read(view.context, 0, bytes, sizeof(bytes)));
            for (unsigned j = 0; j < sizeof(bytes); ++j)
                require(bytes[j] == (j < 4090 ? 0x3a : j < 4102 ? 0x58 : uint8_t(j * 17)));
            require(view.read(view.context, 8192, bytes, 512));
            for (unsigned j = 0; j < 512; ++j)
                require(bytes[j] == (j && j <= 12 ? 0x58 : uint8_t(j * 17)));
        }
        require(!metadata().flags);

        // Last-owner release permits writes again. Restore the disposable sector
        // and fence it; the host still requires byte-for-byte unchanged media.
        for (auto& byte : state->bytes)
            byte = 0;
        require(block::submit(device, {block::Operation::write, scratch_lba, 1, 512}, state->bytes,
                              write) == block::Error::none);
        require(block::wait(write) == block::Error::none && block::release(write));
        require(block::submit(device, {block::Operation::flush, 0, 0, 0}, nullptr, write) ==
                block::Error::none);
        require(block::wait(write) == block::Error::none && block::release(write));
        require(!whole.open_disk(device));
        require(!whole.read(scratch_lba * 512, state->bytes, 1) && !state->bytes[0]);
        require(writer.open_disk(device) == -TU_EBUSY); // No readonly-to-writer upgrade gap.
        whole.reset();
        require(!writer.open_disk(device));
        if (disk) {
            // On the MBR fixture, the last two sectors are unused and straddle
            // the final partial cache page. Exercise buffered fill, writeback,
            // and reopened reads without leaving any changes to the image.
            const auto end = device.geometry.sectors * device.geometry.sector_bytes;
            const auto tail = end - 1024;
            require(end % cache::page_size == 512);
            require(!writer.read(tail, state->bytes, 1024));
            for (unsigned i = 0; i < 1024; ++i) {
                require(!state->bytes[i]);
                state->bytes[i] = 0x5a;
            }
            require(writer.write(end, state->bytes, 1) == -TU_EINVAL);
            require(!writer.write(tail, state->bytes, 1024) && !writer.close());
            require(!whole.open_disk(device) && !whole.read(tail, state->bytes, 1024));
            for (unsigned i = 0; i < 1024; ++i) {
                require(state->bytes[i] == 0x5a);
                state->bytes[i] = 0;
            }
            require(whole.read(end, state->bytes, 1) == -TU_EINVAL);
            whole.reset();
            require(!writer.open_disk(device));
            require(!writer.write(tail, state->bytes, 1024) && !writer.flush());
            console::printf("partition-test: partial final cache page read and write passed\n");
        }
        require(competitor.open_disk(device) == -TU_EBUSY && whole.open_disk(device) == -TU_EBUSY);
        require(cache::acquire(*backing, 0, page) == -TU_EBUSY);
        require(cache::flush(*backing) == -TU_EBUSY);
        require(block::submit(device, {block::Operation::read, 0, 1, 512}, nullptr, refused) ==
                block::Error::busy);
        require(block::submit(device, {block::Operation::flush, 0, 0, 0}, nullptr, refused) ==
                block::Error::busy);
        require(writer.discover(state->workspace, state->catalog) == Error::none);
        require(metadata().flags & TU_MEDIA_CATALOG_KNOWN);
        const auto first_lease = metadata().lease;
        // A whole-disk write invalidates even when it rewrites identical bytes.
        require(!writer.read(scratch_lba * 512, state->bytes, 1));
        require(!writer.write(scratch_lba * 512, state->bytes, 1));
        require(!metadata().flags);
        require(writer.discover(state->workspace, state->catalog) == Error::none);
        require(metadata().lease != first_lease && (metadata().flags & TU_MEDIA_CATALOG_KNOWN));
        require(!writer.select(state->catalog.entries[0]));
        require(writer.select(state->catalog.entries[0]) == -TU_EINVAL);
        // Selective synchronization must leave unrelated dirty ranges resident.
        // Rewrite identical bytes so the external media comparison remains valid.
        auto* domain_storage = memory::allocate(sizeof(file_pages::Domain));
        require(domain_storage);
        auto* domain = new (domain_storage) file_pages::Domain;
        thread::Mutex mutations;
        domain->bind(writer, mutations);
        domain->metadata_dependencies = true;
        file_pages::Source a, b;
        vfs::Node node_a{}, node_b{};
        domain->lock();
        auto map = [](void*, uint64_t, file_pages::Layout&) -> long { return -TU_EIO; };
        a.initialize(*domain, node_a, nullptr, 0, map, nullptr);
        b.initialize(*domain, node_b, nullptr, 0, map, nullptr);
        // Reservation cannot hide physical bytes or expose a failed edit. The
        // fixture republishes identical bytes, preserving external disk checks.
        auto* replacements = static_cast<file_pages::WritePage*>(
            memory::allocate(2 * sizeof(file_pages::WritePage)));
        require(replacements);
        new (&replacements[0]) file_pages::WritePage;
        new (&replacements[1]) file_pages::WritePage;
        replacements[0].layout.count = 1;
        replacements[0].layout.extents[0] = {0, 0, 4096};
        require(!writer.read(0, replacements[0].data, 4096));
        file_pages::WriteBatch batch;
        const auto media_page = domain->base() / 4096;
        require(!batch.prepare(a, replacements, 1));
        require(!domain->owned_mask(media_page) && domain->pages == 1);
        require(a.retire_range(0, 1) == -TU_EBUSY);
        batch.finish();
        require(!domain->pages && !a.cache.dirty_pages && !domain->owned_mask(media_page));
        // A duplicate logical page fails after preparing the first; cancellation
        // must reclaim exactly that prefix and permit a fresh reservation.
        replacements[1] = replacements[0];
        require(batch.prepare(a, replacements, 2) == -TU_EINVAL);
        batch.finish();
        require(!domain->pages);
        replacements[1].page = 1; // Distinct logical pages, overlapping disk ownership.
        require(batch.prepare(a, replacements, 2) == -TU_EIO);
        batch.finish();
        require(!domain->pages && !domain->owned_mask(media_page));
        require(!batch.prepare(a, replacements, 1));
        require(!domain->reserve(1));
        require(!batch.publish());
        cache::end_publication(*backing);
        batch.finish();
        const auto first_mask = (255u << ((domain->base() % 4096) / 512)) & 255;
        require(a.cache.dirty_pages == 1 && domain->owned_mask(media_page) == first_mask);
        // Writeback uses the committed resident EOF, even before inode metadata
        // publication advances Source::size from its original zero length.
        require(!domain->sync());
        const auto old_byte = replacements[0].data[0];
        replacements[0].data[0] ^= 255;
        require(!batch.prepare(a, replacements, 1));
        batch.finish();
        require(!cache::acquire_resident(a.cache, 0, page) && page.data()[0] == old_byte);
        page.reset();
        require(!a.retire_range(0, 1) && !domain->pages);
        // Inactive ownership excludes overlap without masking physical I/O.
        // Disjoint small-file blocks share one physical page and retire separately.
        const auto aligned = (4096 - domain->base() % 4096) % 4096;
        const auto shared_page = (domain->base() + aligned) / 4096;
        replacements[0] = {};
        replacements[0].valid = 1024;
        replacements[0].layout.count = 1;
        replacements[0].layout.extents[0] = {aligned, 0, 1024};
        require(!writer.read(aligned, replacements[0].data, 1024));
        replacements[1] = replacements[0];
        file_pages::WriteBatch neighbor;
        require(!batch.prepare(a, replacements, 1));
        require(neighbor.prepare(b, replacements + 1, 1) == -TU_EIO);
        neighbor.finish();
        require(!domain->owned_mask(shared_page));
        replacements[1].layout.extents[0].disk += 1024;
        require(!writer.read(aligned + 1024, replacements[1].data, 1024));
        require(!neighbor.prepare(b, replacements + 1, 1));
        require(!domain->owned_mask(shared_page) && domain->pages == 2);
        require(!domain->reserve(1) && !batch.publish());
        cache::end_publication(*backing);
        batch.finish();
        require(domain->owned_mask(shared_page) == 3);
        require(!domain->reserve(1) && !neighbor.publish());
        cache::end_publication(*backing);
        neighbor.finish();
        require(domain->owned_mask(shared_page) == 15);
        uint8_t routed;
        require(!writer.read(aligned + 1024, &routed, 1) && routed == replacements[1].data[0]);
        cache::FramePin original;
        require(!cache::acquire_resident(a.cache, 0, page) && page.pin_frame(original));
        page.reset();
        // The old owner may overlap its own replacement. Existing foreign
        // ownership still refuses the edit, even in the same physical page.
        replacements[0].layout.extents[0].bytes = 2048;
        require(batch.prepare(a, replacements, 1) == -TU_EIO);
        batch.finish();
        require(domain->pages == 2 && domain->owned_mask(shared_page) == 15);
        replacements[0].layout.extents[0].bytes = 1024;
        replacements[0].layout.count = 2;
        replacements[0].layout.extents[1] = {aligned + 2048, 2048, 1024};
        replacements[0].valid = 3072;
        require(!writer.read(aligned + 2048, replacements[0].data + 2048, 1024));
        require(!batch.prepare(a, replacements, 1) && batch.layout_change &&
                domain->owned_mask(shared_page) == 15);
        batch.finish();
        require(domain->pages == 2 && domain->owned_mask(shared_page) == 15);
        require(!batch.prepare(a, replacements, 1) && !domain->reserve(1) && !batch.publish());
        cache::end_publication(*backing);
        batch.finish();
        cache::FramePin committed;
        require(domain->pages == 2 && domain->owned_mask(shared_page) == 63 &&
                !cache::acquire_resident(a.cache, 0, page) && page.pin_frame(committed) &&
                original.physical() == committed.physical());
        page.reset();
        original.reset();
        committed.reset();
        require(!domain->sync() && !a.retire_range(0, 1));
        require(domain->owned_mask(shared_page) == 12);
        require(!b.retire_range(0, 1) && !domain->owned_mask(shared_page) && !domain->pages);
        console::write(
            "vfs: grouped physical ownership, inactive overlap and subpage retirement passed\n");
        // A blocked range leaves both canonical entries intact. Reclaim can
        // still retire its unpinned neighbor, then finish after the loan ends.
        replacements[0] = {};
        replacements[0].layout.count = 1;
        replacements[0].layout.extents[0] = {0, 0, 4096};
        replacements[0].valid = 4096;
        require(!writer.read(0, replacements[0].data, 4096));
        replacements[1] = replacements[0];
        replacements[1].page = 1;
        replacements[1].layout.extents[0].disk += 4096;
        require(!writer.read(4096, replacements[1].data, 4096));
        require(!batch.prepare(a, replacements, 2));
        require(!domain->reserve(2) && !batch.publish());
        cache::end_publication(*backing);
        batch.finish();
        cache::FramePin loan;
        require(!cache::acquire_resident(a.cache, 1, page) && page.pin_frame(loan));
        require(a.retire_range(0, 2) == -TU_EBUSY && domain->pages == 2);
        require(!domain->trim_one() && domain->pages == 1);
        loan.reset();
        require(!a.retire_range(0, 2) && !domain->pages);
        console::write(
            "vfs: batched ownership rollback, pinned-range refusal and reclaim fallback passed\n");
        memory::deallocate(replacements);
        console::write("vfs: canonical replacement prepare/cancel/publication passed\n");

        require(!domain->sync()); // Establish a known namespace/dependency baseline.
        uint8_t byte_a, byte_b;
        require(!writer.read(0, &byte_a, 1) && !writer.read(8192, &byte_b, 1));
        require(!writer.write(0, &byte_a, 1, &a));
        require(!writer.write(8192, &byte_b, 1, &b));
        // Background completion can leave clean/nonresident dependency ranges.
        // Retain more than the old ledger capacity without flushing the other inode.
        const auto first_page = domain->base() / 4096;
        for (unsigned i = 0; i < 160; ++i)
            a.sync_ranges.add(first_page + 4 + i * 2, 1);
        require(backing->dirty_pages == 2 && a.sync_ranges.count() == 161 &&
                !a.sync_ranges.needs_full_sync() && b.sync_ranges.count());
        require(!a.sync(0, 0, vfs::SyncIntent::data));
        require(backing->dirty_pages == 1 && !a.sync_ranges.count() && b.sync_ranges.count());
        console::write("partition-test: 161 disjoint dependencies kept sync inode-scoped\n");
        require(!b.sync(0, 0, vfs::SyncIntent::full) && !backing->dirty_pages);
        // Completion/reclaim cannot forget the need for an explicit device fence.
        require(!writer.write(0, &byte_a, 1, &a));
        require(!cache::writeback(*backing, cache::maximum_capacity, domain->epoch()).error);
        require(a.sync_ranges.count() && !backing->dirty_pages);
        // No-effect fence refusal must retain the proof even with no dirty pages.
        // Bootstrap owns the domain; no background worker has started yet.
        const auto real_flush = backing->flush;
        backing->flush = [](void*) -> long { return -TU_EAGAIN; };
        require(a.sync(0, 0, vfs::SyncIntent::full) == -TU_EAGAIN);
        require(a.sync_ranges.count() && !backing->failure);
        backing->flush = real_flush;
        require(!a.sync(0, 0, vfs::SyncIntent::full) && !a.sync_ranges.count());
        require(!writer.write(0, &byte_a, 1, &a));
        require(!writer.write(8192, &byte_b, 1, &b));
        a.sync_ranges.require_full_sync();
        require(!a.sync(0, 0, vfs::SyncIntent::full));
        require(!backing->dirty_pages && !a.sync_ranges.needs_full_sync() &&
                !b.sync_ranges.count());
        require(!writer.write(0, &byte_a, 1)); // Unknown structural owner forces closure.
        require(!writer.write(8192, &byte_b, 1, &b));
        require(domain->full_sync_required && !a.sync(0, 0, vfs::SyncIntent::data));
        require(!domain->full_sync_required && !backing->dirty_pages);
        require(!writer.write(0, &byte_a, 1, &a));
        domain->unlock();
        a.destroy(); // Retiring an inode cannot discard its still-unfenced proof.
        domain->lock();
        require(domain->full_sync_required && !b.sync(0, 0, vfs::SyncIntent::full));
        require(!domain->full_sync_required && !backing->dirty_pages);
        domain->unlock();
        b.destroy();
        domain->~Domain();
        memory::deallocate(domain_storage);
        for (unsigned i = 0; i < sizeof(state->bytes); ++i)
            state->bytes[i] = uint8_t(0xa6 ^ i);
        require(writer.write(17 * 512, state->bytes, 1) == -TU_EINVAL);
        require(!writer.write(17 * 512, nullptr, 0));
        require(!writer.write(1, state->bytes, sizeof(state->bytes)) && !writer.flush());
        require(!writer.close());
        require(!metadata().flags);
        require(!whole.open_disk(device) && !whole.slice(state->catalog.entries[0], first));
        require(!first.read(1, state->bytes, sizeof(state->bytes)));
        for (unsigned i = 0; i < sizeof(state->bytes); ++i)
            require(state->bytes[i] == uint8_t(0xa6 ^ i));
        require(!first.read(0, state->bytes, 1) && !state->bytes[0]);
        require(!first.read(17 * 512 - 1, state->bytes, 1) &&
                state->bytes[0] == uint8_t((17 * 512 - 1) * 17));
        whole.reset();
        first.reset();
        require(!writer.open_disk(device) && !writer.select(state->catalog.entries[0]));
        for (unsigned i = 0; i < sizeof(state->bytes); ++i)
            state->bytes[i] = uint8_t((i + 1) * 17);
        require(!writer.write(1, state->bytes, sizeof(state->bytes)) && !writer.close());
        // Two real volume leases share the disk epoch, while a whole-disk
        // writer and overlapping leases remain excluded. Rewrites preserve the
        // fixture exactly, including the unaligned first partition's neighbors.
        WritableView left, right, overlap;
        ReadOnlyView readonly;
        const auto left_error = left.open_partition(device, 1);
        if (left_error)
            console::printf("partition-test: volume open errno=-%u\n", uint64_t(-left_error));
        require(!left_error);
        const auto shared_epoch = metadata().lease;
        require(!right.open_partition(device, 3) && metadata().lease == shared_epoch);
        require(overlap.open_partition(device, 1) == -TU_EBUSY);
        require(readonly.open_partition(device, 1) == -TU_EBUSY);
        require(competitor.open_disk(device) == -TU_EBUSY);
        // Adjacent partitions own different sectors of the same physical page.
        // Both canonical inode domains must participate in the medium router;
        // retiring the left domain cannot expose/overwrite the right's bytes.
        auto* pair =
            static_cast<file_pages::Domain*>(memory::allocate(2 * sizeof(file_pages::Domain)));
        auto* changes = static_cast<file_pages::WritePage*>(
            memory::allocate(2 * sizeof(file_pages::WritePage)));
        require(pair && changes);
        thread::Mutex gates[2];
        file_pages::Source sources[2];
        vfs::Node nodes[2]{};
        for (unsigned i = 0; i < 2; ++i) {
            new (&pair[i]) file_pages::Domain;
            new (&changes[i]) file_pages::WritePage;
            pair[i].bind(i ? right : left, gates[i]);
            pair[i].lock();
            sources[i].initialize(pair[i], nodes[i], nullptr, 0, map, nullptr);
            const uint64_t offset = i ? 0 : 15 * 512;
            changes[i].valid = 1024;
            changes[i].layout.count = 1;
            changes[i].layout.extents[0] = {offset, 0, 1024};
            require(!(i ? right : left).read(offset, changes[i].data, 1024));
            file_pages::WriteBatch edit;
            require(!edit.prepare(sources[i], &changes[i], 1));
            require(!pair[i].reserve(1) && !edit.publish());
            cache::end_publication(*backing);
            edit.finish();
            pair[i].unlock();
        }
        constexpr uint64_t boundary = 2064 / 8;
        require(backing->writeback.lock());
        require(backing->owned_sectors(backing->mask_context, boundary) == 15);
        backing->writeback.unlock();
        pair[0].lock();
        require(!pair[0].sync());
        pair[0].unlock();
        sources[0].destroy();
        pair[0].~Domain();
        require(backing->writeback.lock());
        require(backing->owned_sectors(backing->mask_context, boundary) == 12);
        backing->writeback.unlock();
        pair[1].lock();
        require(!pair[1].sync());
        pair[1].unlock();
        sources[1].destroy();
        pair[1].~Domain();
        memory::deallocate(pair);
        memory::deallocate(changes);
        require(!left.read(1, state->bytes, 17));
        require(!left.write(1, state->bytes, 17));
        require(!right.read(1, state->bytes, 17));
        require(!right.write(1, state->bytes, 17));
        require(!left.close() && metadata().lease == shared_epoch);
        require(!readonly.open_partition(device, 1));
        ReadOnlyView retained;
        Entry entire{};
        entire.sectors = readonly.reader().sectors;
        require(!readonly.slice(entire, retained));
        readonly.reset();
        require(!retained.read(1, state->bytes, 17));
        require(!right.close() && metadata().lease == shared_epoch);
        require(competitor.open_disk(device) == -TU_EBUSY);
        const auto flush_backend = backing->flush;
        backing->flush = [](void*) -> long { return -TU_EAGAIN; };
        retained.reset(); // No public owner remains, but retryable cleanup is retained.
        require(!backing->failure && metadata().flags);
        backing->flush = flush_backend;
        require(!readonly.open_partition(device, 1));
        const auto release_backend = backing->end_write;
        static bool catalog_withdrawn;
        catalog_withdrawn = false;
        backing->end_write = [](void*) {
            struct tunix_hardware_query query{};
            query.kind = TU_HARDWARE_BLOCK_MEDIA;
            catalog_withdrawn = !block::observation::query(query);
            for (unsigned i = 0; i < query.count; ++i)
                catalog_withdrawn &= !query.records.media[i].flags;
            return false; // Definitively retain the original physical epoch.
        };
        readonly.reset();
        require(catalog_withdrawn && !metadata().flags && !backing->failure);
        backing->end_write = release_backend;
        require(!left.open_partition(device, 1) && !left.close());
        require(!metadata().flags);
        require(!competitor.open_disk(device) && !competitor.close());
        console::write(
            "partition-test: shared media, disjoint volumes, overlap refusal and retained readonly slices passed\n");
        cache::release(backing);
    }
    console::write("partition-test: private full, crossing and partial replay pages passed\n");
    console::write(
        "partition-test: selective sync, completed dependencies and fallback closure passed\n");
    state->~State();
    require(memory::deallocate(state));
    console::write(
        "partition-test: exclusive writable epochs, unaligned writes, flush and reopen passed\n");
    console::write(
        "partition-test: GPT/MBR discovery, unaligned slices, shared cache and bounds passed\n");
    console::write(
        "partition-test: stable media admission, stale cache invalidation and last-slice exclusion passed\n");
#endif
}
}

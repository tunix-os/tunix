#include <kernel/partition_view.hpp>
#include <kernel/block_observation.hpp>
#include <kernel/heap.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <tunix/abi.h>
#include <new>

namespace kernel::partition {
void self_test() {
#if TUNIX_AHCI_TEST
    auto require = [](bool value) {
        if (!value)
            debug::panic("partition-test", "partition discovery or bounded read failed");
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
        require(!peer.open_disk(device) && peer.discover(state->workspace, state->catalog) == Error::none);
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
        cache::release(backing);
    }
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

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Included with the other internal VM tests. The placement fixture deliberately
// controls physical adjacency so the walk is tested independently of THP policy.
bool pmd_self_test() {
    constexpr uintptr_t base = 8 * pmd::bytes;
    auto* space = create_space();
    if (!space)
        return false;
    const auto exercise = [&] {
        memory::Folio folio(9);
        if (!folio)
            return false;
        const auto first = folio.physical();
        if (map_anonymous_checked(*space, base, pmd::bytes, read | write, Arena::mapping,
                                  TU_MAP_FIXED_NOREPLACE) != long(base))
            return false;
        {
            Guard guard(*space);
            auto* region = space->regions.find(base);
            for (size_t i = 0; i < 512; ++i) {
                const auto address = base + i * 4096;
                auto* slot = leaf(*space, address, true);
                if (!slot || !owned::create(folio.physical()))
                    return false;
                const auto physical = folio.take();
                if (!map_frame(physical, *space, address, *region)) {
                    release_frame(physical);
                    return false;
                }
                table(physical)[0] = i;
                *slot = physical | present | writable | user | nx;
                ++space->page_count;
            }
            auto* last = leaf(*space, base + 511 * 4096);
            *last &= ~writable;
            if (pmd::promote(*space, base))
                return false;
            *last |= writable;
            if (!pmd::promote(*space, base))
                return false;
            for (size_t i = 0; i < 512; ++i) {
                const auto address = base + i * 4096;
                const auto value = root_mapping(space->root, address);
                if ((value & address_mask) != first + i * 4096 || !(value & writable) ||
                    value != root_mapping(space->user_root, address) ||
                    next_resident(space->root, 39, 0, address, top) != address)
                    return false;
            }
        }
        uint64_t last = 0;
        if (!copy_from(*space, &last, base + 511 * 4096, 8) || last != 511)
            return false;
        // A private wait can originate at any constituent. Reject both
        // destructive directions without even demoting the original leaf.
        FutexKey key{};
        uint64_t word = 0;
        constexpr auto move = TU_MREMAP_FIXED | TU_MREMAP_MAYMOVE;
        constexpr auto other = base + pmd::bytes;
        if (!acquire_futex_key(*space, base + 4096, true, key, word, true))
            return false;
        const bool intact =
            word == 1 &&
            map_anonymous_checked(*space, base, pmd::bytes, read, Arena::mapping, TU_MAP_FIXED) ==
                -TU_EBUSY &&
            remap(*space, base, pmd::bytes, pmd::bytes, move, other) == -TU_EBUSY &&
            remap(*space, base, 4096, 4096, move, base + 4096) == -TU_EBUSY &&
            remap(*space, base, pmd::bytes, 4096, 0, 0) == -TU_EBUSY &&
            memory_advice(*space, base, pmd::bytes, TU_MADV_DONTNEED) == -TU_EBUSY &&
            space->huge.count() == 1;
        release_futex_key(key);
        if (!intact)
            return false;
        frame_budget = 0;
        const auto ok = protect(*space, base + 4096, 4096, read);
        frame_budget = SIZE_MAX;
        if (!ok || space->huge.count() || (root_mapping(space->root, base + 4096) & writable) ||
            !(root_mapping(space->root, base) & writable) ||
            !protect(*space, base + 4096, 4096, read | write))
            return false;
        {
            Guard guard(*space);
            if (!pmd::promote(*space, base))
                return false;
        }
        auto* child = fork_space(*space);
        if (!child)
            return false;
        const uint64_t value = 0xfeed;
        const bool isolated = child->huge.count() && space->huge.count() &&
                              !(root_mapping(space->user_root, base) & writable) &&
                              copy_to(*child, base, &value, 8) && !child->huge.count() &&
                              space->huge.count() && copy_from(*space, &last, base, 8) && last == 0;
        release_space(*child);
        return isolated && unmap(*space, base + 4096, 4096) &&
               !root_mapping(space->user_root, base + 4096) && space->page_count == 511;
    };
    const bool passed = exercise();
    release_space(*space);
    return passed;
}

// Populate only the first page of each span in a large virtual reservation.
// Automatic allocation must preserve this sparse footprint. An explicit
// collapse then fills holes with zero and compression must split safely.
bool transparent_folio_self_test() {
    auto* space = create_space();
    if (!space)
        return false;
    const auto exercise = [&] {
        constexpr size_t spans = 8;
        const auto base = map_anonymous(*space, 0, spans * pmd::bytes, read | write);
        if (!base || (base & pmd::mask))
            return false;
        for (uint64_t i = 0; i < spans; ++i)
            if (!copy_to(*space, base + i * pmd::bytes, &i, sizeof(i)))
                return false;
        if (space->page_count != spans || space->huge.count())
            return false;
        const auto at = base + pmd::bytes;
        const auto source = *leaf(*space, at) & address_mask;
        owned::Info before, after;
        if (!owned::inspect(source, before) || !owned::pin(source))
            return false;
        const bool pin_moved = thp::move_private(source);
        owned::unpin(source);
        if (pin_moved || !thp::move_private(source) ||
            !owned::inspect(*leaf(*space, at) & address_mask, after) ||
            before.identity != after.identity || owned::inspect(source, after))
            return false;
        if (thp::collapse(*space, at, false) != -TU_EBUSY || thp::collapse(*space, at, true) ||
            space->huge.count() != 1 || space->page_count != spans + 511)
            return false;
        uint64_t data = 2;
        if (!copy_from(*space, &data, at, sizeof(data)) || data != 1 ||
            !copy_from(*space, &data, at + 4096, sizeof(data)) || data != 0)
            return false;
        const auto original = *leaf(*space, at) & address_mask;
        if (thp::move_private(original))
            return false;
        auto page = owned::reference(original);
        auto* scratch = static_cast<vm::compressed::Scratch*>(
            memory::allocate(sizeof(vm::compressed::Scratch), alignof(vm::compressed::Scratch)));
        if (!scratch || !page)
            return false;
        const auto status = compress_owned_page(*page, *scratch, false);
        memory::deallocate(scratch);
        return status == 0 && !space->huge.count() && copy_from(*space, &data, at, sizeof(data)) &&
               data == 1;
    };
    const auto cap = vm::compressed::limit();
    vm::compressed::configure(16u << 20);
    const bool passed = exercise();
    release_space(*space);
    vm::compressed::configure(cap);
    return passed;
}

// The first PMD straddles the end of a partial file page. Fault it from
// the tail first to ensure speculative zero-fill never hides image bytes.
bool bss_folio_self_test() {
    static constexpr uint8_t contents[] = {0x51, 0x17, 0x42};
    vfs::Image image(contents, contents + sizeof(contents));
    auto* space = create_space();
    if (!space)
        return false;
    const auto exercise = [&] {
        constexpr uintptr_t base = 0x2000000, tail = base + pmd::bytes;
        constexpr size_t bytes = 2 * pmd::bytes, prefix = 11;
        if (!map_image(*space, base, bytes, read | write, image, 0, sizeof(contents), prefix) ||
            memory_advice(*space, base, bytes, TU_MADV_HUGEPAGE))
            return false;
        uint8_t value = 0xff;
        if (!copy_from(*space, &value, tail - 4096, 1) || value || space->huge.count() ||
            thp::collapse(*space, base, true) != -TU_EINVAL ||
            !copy_from(*space, &value, base + prefix, 1) || value != contents[0])
            return false;
        // Split the region just past the source page. The new region's
        // backing offset still points into the original PT_LOAD segment.
        if (!protect(*space, base, 4096, read) || !copy_to(*space, tail + 8192, &value, 1) ||
            !space->huge.find(tail) ||
            map_anonymous_checked(*space, tail, 4096, read, Arena::mapping, TU_MAP_FIXED) !=
                -TU_EPERM)
            return false;
        if (memory_advice(*space, tail + 8192, 4096, TU_MADV_DONTNEED) || space->huge.count())
            return false;
        return copy_from(*space, &value, tail + 8192, 1) && !value &&
               copy_from(*space, &value, base + prefix + 2, 1) && value == contents[2];
    };
    const bool passed = exercise();
    release_space(*space);
    return passed;
}

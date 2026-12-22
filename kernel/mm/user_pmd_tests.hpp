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
        {
            Guard guard(*space);
            if (!map_locked(*space, base, pmd::bytes, read | write, true))
                return false;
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
        const bool isolated =
            copy_to(*child, base, &value, 8) && copy_from(*space, &last, base, 8) && last == 0;
        release_space(*child);
        return isolated && unmap(*space, base + 4096, 4096) &&
               !root_mapping(space->user_root, base + 4096) && space->page_count == 511;
    };
    const bool passed = exercise();
    release_space(*space);
    return passed;
}

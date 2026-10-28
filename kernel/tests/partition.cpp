#include <kernel/partition_view.hpp>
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
        require(!whole.open_disk(*block::device(disk)));
        require(discover(whole.reader(), state->workspace, state->catalog) == Error::none);
        const auto& catalog = state->catalog;
        require(catalog.count == 2 && catalog.format == (disk ? Format::mbr : Format::gpt));
        require(catalog.entries[0].first == 2049 && catalog.entries[0].sectors == 17 &&
                catalog.entries[1].number == 3);
        require(!whole.slice(catalog.entries[0], first));
        require(!whole.slice(catalog.entries[0], alias));
        require(!whole.slice(catalog.entries[1], second));
        // Slices retain the physical cache identity after their parent closes.
        whole.reset();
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
    }
    state->~State();
    require(memory::deallocate(state));
    console::write(
        "partition-test: GPT/MBR discovery, unaligned slices, shared cache and bounds passed\n");
#endif
}
}

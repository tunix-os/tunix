// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "partition_fixture.hpp"
#include <kernel/storage_layout.hpp>
#include <tunix/abi.h>
#include <memory>
using kernel::storage::Layout;
using kernel::storage::Scope;

static std::unique_ptr<Layout> stage(Disk& original, Disk& proposed, Workspace& work) {
    auto layout = std::make_unique<Layout>();
    assert(!layout->capture(original.reader(), work));
    assert(!layout->write(0, proposed.bytes.data(), layout->head_bytes()));
    const size_t tail = layout->tail_bytes();
    assert(!layout->write(proposed.bytes.size() - tail,
                          proposed.bytes.data() + proposed.bytes.size() - tail, tail));
    return layout;
}

int main(int argc, char** argv) {
    assert(argc == 2);
    Scope parent{TU_STORAGE_RIGHTS, 100, 200, {7, 0}};
    Scope child{TU_STORAGE_LAYOUT, 120, 40, {1, 0}};
    assert(parent.narrows(child));
    assert(!parent.contains(99, 1) && !parent.contains(301, 0));
    assert(parent.contains(300, 0) && !parent.contains(300, 1));
    assert(!parent.contains(UINT64_MAX, 2));
    assert(parent.permits(1) && parent.permits(3) && !parent.permits(0) && !parent.permits(129));
    child.slots[1] = 1;
    assert(!parent.narrows(child));
    child.slots[1] = 0;
    child.rights |= 128;
    assert(!parent.narrows(child));

    auto work = std::make_unique<Workspace>();
    auto result = std::make_unique<Catalog>();
    for (uint32_t sector : {512u, 4096u}) {
        for (bool gpt : {false, true}) {
            const std::string name =
                std::string(argv[1]) + (gpt ? "/gpt-" : "/mbr-") + std::to_string(sector) + ".raw";
            std::ifstream file(name, std::ios::binary);
            Disk disk{{std::istreambuf_iterator<char>(file), {}}, sector};
            assert(!disk.bytes.empty());
            auto baseline = std::make_unique<Layout>();
            assert(!baseline->capture(disk.reader(), *work));
            Scope scope{TU_STORAGE_RIGHTS, 0, disk.bytes.size() / sector, {1, 0}};
            assert(!baseline->validate(scope, *work, *result));
            uint8_t revision[32], again[32], byte;
            baseline->digest(revision);
            auto copy = std::make_unique<Layout>();
            assert(!copy->capture(disk.reader(), *work) && copy->same(*baseline));
            copy->digest(again);
            assert(!memcmp(revision, again, sizeof(revision)));
            assert(baseline->read(1024 * 1024, &byte, 1) == -TU_EACCES);
            assert(baseline->write(UINT64_MAX, &byte, 1) == -TU_EACCES);
            assert(baseline->write(baseline->head_bytes() - 1, &byte, 2) == -TU_EACCES);
            Disk proposed = disk;
            proposed.bytes[1] ^= 1;
            auto edit = stage(disk, proposed, *work);
            assert(edit->validate(scope, *work, *result) == -TU_EPERM);
            proposed = disk;
            if (gpt) {
                proposed.bytes[2 * sector + 56] = 'X';
                fix_tables(proposed);
            } else
                proposed.bytes[450] = 0x0b;
            edit = stage(disk, proposed, *work);
            assert(!edit->validate(scope, *work, *result));
            Scope no_slot = scope;
            no_slot.slots[0] = 4;
            assert(edit->validate(no_slot, *work, *result) == -TU_EPERM);
            Scope wrong_range = scope;
            wrong_range.first = result->entries[0].first + 1;
            assert(edit->validate(wrong_range, *work, *result) == -TU_EPERM);
            auto changed = std::make_unique<Layout>();
            assert(!changed->capture(proposed.reader(), *work) && !changed->same(*baseline));
            changed->digest(again);
            assert(memcmp(revision, again, 32));
            proposed = disk;
            if (gpt) {
                // Both arrays/CRCs are valid, but the protected slot's name changed.
                proposed.bytes[2 * sector + 2 * 128 + 56] = 'Y';
                fix_tables(proposed);
            } else
                proposed.bytes[446 + 2 * 16 + 4] = 0x83;
            edit = stage(disk, proposed, *work);
            assert(edit->validate(scope, *work, *result) == -TU_EPERM);
            proposed = disk;
            proposed.bytes[440] ^= 1;
            edit = stage(disk, proposed, *work);
            scope.rights &= ~TU_STORAGE_LAYOUT_META;
            assert(edit->validate(scope, *work, *result) == -TU_EPERM);
            if (!gpt) {
                // Incidental bytes in a GPT-sized snapshot are neither PROBE
                // output nor writable metadata on an MBR-only disk.
                Disk contents = disk;
                contents.bytes[sector + 5] = 9;
                auto view = std::make_unique<Layout>();
                assert(!view->capture(contents.reader(), *work));
                assert(!view->read_metadata(sector + 5, &byte, 1) && byte == 0);
                assert(!view->read(sector + 5, &byte, 1) && byte == 9);
                // Even a staged protective MBR cannot promote captured data
                // into PROBE-visible metadata before successful admission.
                byte = 0xee;
                assert(!view->write(450, &byte, 1));
                assert(!view->read_metadata(sector + 5, &byte, 1) && byte == 0);
                byte = disk.bytes[450];
                assert(!view->write(450, &byte, 1));
                byte = 0;
                assert(!view->write(sector + 5, &byte, 1));
                Scope full{TU_STORAGE_RIGHTS, 0, contents.bytes.size() / sector, {~0ull, ~0ull}};
                assert(view->validate(full, *work, *result) == -TU_EPERM);
                proposed = disk;
                proposed.bytes[sector + 5] = 7;
                edit = stage(disk, proposed, *work);
                scope.rights |= TU_STORAGE_LAYOUT_META;
                assert(edit->validate(scope, *work, *result) == -TU_EPERM);
            }
        }
    }
    puts(
        "PASS: storage attenuation, captured layouts, protected slots, extents, boot code and revisions");
}

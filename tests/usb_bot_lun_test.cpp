// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/mass_storage.hpp>
#include <cassert>

using kernel::usb::storage::BulkOnly;

struct Fixture {
    uint8_t wrapper[31]{};
    unsigned calls = 0;
    uint8_t expected_lun = 0;

    static BulkOnly::Transfer transfer(void* context, bool in, bool payload, unsigned bytes,
                                       unsigned& actual) {
        auto& f = *static_cast<Fixture*>(context);
        assert(!payload);
        if (!in) {
            assert(bytes == 31 && f.wrapper[13] == f.expected_lun && f.wrapper[15] == 0x35);
        } else {
            assert(bytes == 13);
            f.wrapper[3] = 0x53; // CSW signature, retain echoed command tag.
            f.wrapper[12] = 0;
        }
        ++f.calls;
        actual = bytes;
        return BulkOnly::Transfer::complete;
    }
};

int main() {
    BulkOnly bot;
    Fixture f;
    for (unsigned lun = 0; lun <= 16; ++lun) {
        f.expected_lun = lun;
        f.calls = 0;
        BulkOnly::Link link{uint8_t(lun), &f, f.wrapper, nullptr, Fixture::transfer, nullptr};
        const auto result = bot.execute(link, {kernel::block::Operation::flush, 0, 0, 0});
        assert(result ==
               (lun < 16 ? BulkOnly::Result::complete : BulkOnly::Result::transport_failed));
        assert(f.calls == (lun < 16 ? 2u : 0u));
    }
}

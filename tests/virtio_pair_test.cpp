// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/nic/virtio/pair.hpp"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
using raw_nic::virtio::Pair;
namespace wire = tunix::virtio_net;
constexpr unsigned rx_depth = 64, tx_depth = 256;
constexpr auto layout = wire::PairLayout::for_depths(rx_depth, tx_depth);
static_assert(!wire::PairLayout::for_depths(32, 33).bytes);
static_assert(wire::PairLayout::for_depths(32768, 32768).bytes % wire::page_bytes == 0);

int main() {
    auto* bytes = static_cast<uint8_t*>(aligned_alloc(4096, layout.bytes));
    assert(bytes);
    memset(bytes, 0, layout.bytes);
    const Pair::Queue::Ring rx(bytes, layout.receive);
    const Pair::Queue::Ring tx(bytes + layout.tx_ring, layout.transmit);
    uint16_t rx_notify = 99, tx_notify = 99;
    Pair pair;
    assert(pair.initialize(bytes, layout.bytes, 0x1000, 3, rx_depth, tx_depth, &rx_notify,
                           &tx_notify));
    assert(rx.available[1] == rx_depth && rx_notify == 6 && tx_notify == 99);
    uint8_t frame[Pair::max_frame];
    for (unsigned i = 0; i < sizeof(frame); ++i)
        frame[i] = uint8_t(i * 13);
    for (unsigned i = 0; i < tx_depth; ++i)
        assert(pair.submit(i + 1, frame, sizeof(frame)));
    assert(!pair.submit(tx_depth + 1, frame, sizeof(frame)) && pair.pending_tx() == tx_depth);
    pair.flush();
    assert(tx_notify == 7 && tx.available[1] == tx_depth);
    for (unsigned i = 0; i < tx_depth; ++i) {
        assert(tx.descriptors[i].address == 0x1000 + layout.tx_data + i * wire::buffer_bytes);
        assert(!memcmp(bytes + layout.tx_data + i * wire::buffer_bytes + 12, frame, sizeof(frame)));
        tx.completed()[i].id = tx_depth - 1 - i;
    }
    tx.used[1] = tx_depth;
    Pair::Result done;
    for (unsigned i = 0; i < tx_depth; ++i) {
        assert(pair.reap(done) == Pair::Queue::Result::completed);
        assert(done.request == tx_depth - i && done.length == sizeof(frame));
    }
    assert(!pair.pending_tx() && pair.arm_interrupts());
    uint8_t output[Pair::max_frame];
    unsigned length = 999;
    for (unsigned i = 0; i < 2 * rx_depth; ++i) {
        const auto slot = i % rx_depth;
        auto* buffer = bytes + layout.rx_data + slot * wire::buffer_bytes;
        memset(buffer, 0, 12);
        buffer[10] = uint8_t(i); // Unused without MRG_RXBUF, including QEMU zero.
        memcpy(buffer + 12, frame, sizeof(frame));
        if (i == 7)
            buffer[0] = 1; // Unnegotiated checksum offload.
        const unsigned received = i == 8 ? 42 : i == 9 ? 14 : Pair::max_frame;
        rx.completed()[slot].id = slot;
        rx.completed()[slot].length = received + 12;
        rx.used[1] = i + 1;
        assert(!pair.arm_interrupts());
        const auto result = pair.receive(output, sizeof(output), length);
        assert(result == (i == 7 ? Pair::Receive::malformed : Pair::Receive::frame));
        if (i != 7) {
            assert(length == (received < 60 ? 60 : received));
            assert(!memcmp(output, frame, received));
            for (unsigned n = received; n < length; ++n)
                assert(!output[n]); // Padding must not contain old DMA payload.
        }
        assert(rx.available[1] == rx_depth + 1 + i);
        pair.flush();
    }
    rx.completed()[0].id = rx_depth;
    rx.completed()[0].length = 14;
    rx.used[1] = 2 * rx_depth + 1;
    assert(pair.receive(output, sizeof(output), length) == Pair::Receive::corrupt && pair.failed());
    assert(!pair.submit(99, frame, sizeof(frame)) && !pair.arm_interrupts());
    // This host model has no device; a real caller needs reset/DMA retirement.
    free(bytes);
    puts(
        "virtio pair: private DMA copies, batched TX, RX repost and corrupt-queue containment passed");
}

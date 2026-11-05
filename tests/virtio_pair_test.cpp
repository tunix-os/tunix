#include "userspace/services/nic/virtio/pair.hpp"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
using raw_nic::virtio::Pair;

int main() {
    auto* bytes = static_cast<uint8_t*>(aligned_alloc(4096, Pair::arena_bytes));
    assert(bytes);
    memset(bytes, 0, Pair::arena_bytes);
    auto& rx = *reinterpret_cast<Pair::Queue::Memory*>(bytes + Pair::rx_ring);
    auto& tx = *reinterpret_cast<Pair::Queue::Memory*>(bytes + Pair::tx_ring);
    uint16_t rx_notify = 99, tx_notify = 99;
    Pair pair;
    assert(pair.initialize(bytes, Pair::arena_bytes, 0x1000, 3, &rx_notify, &tx_notify));
    assert(rx.available_index == 16 && rx_notify == 6 && tx_notify == 99);
    uint8_t frame[Pair::max_frame];
    for (unsigned i = 0; i < sizeof(frame); ++i)
        frame[i] = uint8_t(i * 13);
    for (unsigned i = 0; i < 16; ++i)
        assert(pair.submit(i + 1, frame, sizeof(frame)));
    assert(!pair.submit(17, frame, sizeof(frame)) && pair.pending_tx() == 16);
    pair.flush();
    assert(tx_notify == 7 && tx.available_index == 16);
    for (unsigned i = 0; i < 16; ++i) {
        assert(tx.descriptors[i].address == 0x1000 + Pair::tx_data + i * 2048);
        assert(!memcmp(bytes + Pair::tx_data + i * 2048 + 12, frame, sizeof(frame)));
        tx.used[i] = {15 - i, 0};
    }
    tx.used_index = 16;
    Pair::Result done;
    for (unsigned i = 0; i < 16; ++i) {
        assert(pair.reap(done) == Pair::Queue::Result::completed);
        assert(done.request == 16 - i && done.length == sizeof(frame));
    }
    assert(!pair.pending_tx() && pair.arm_interrupts());
    uint8_t output[Pair::max_frame];
    unsigned length = 999;
    for (unsigned i = 0; i < 32; ++i) {
        const auto slot = i % 16;
        auto* buffer = bytes + Pair::rx_data + slot * 2048;
        memset(buffer, 0, 12);
        buffer[10] = uint8_t(i); // Unused without MRG_RXBUF, including QEMU zero.
        memcpy(buffer + 12, frame, sizeof(frame));
        if (i == 7)
            buffer[0] = 1; // Unnegotiated checksum offload.
        const unsigned received = i == 8 ? 42 : i == 9 ? 14 : Pair::max_frame;
        rx.used[i % 16] = {slot, received + 12};
        rx.used_index = i + 1;
        assert(!pair.arm_interrupts());
        const auto result = pair.receive(output, sizeof(output), length);
        assert(result == (i == 7 ? Pair::Receive::malformed : Pair::Receive::frame));
        if (i != 7) {
            assert(length == (received < 60 ? 60 : received));
            assert(!memcmp(output, frame, received));
            for (unsigned n = received; n < length; ++n)
                assert(!output[n]); // Padding must not contain old DMA payload.
        }
        assert(rx.available_index == 17 + i);
        pair.flush();
    }
    rx.used[0] = {16, 14};
    rx.used_index = 33;
    assert(pair.receive(output, sizeof(output), length) == Pair::Receive::corrupt && pair.failed());
    assert(!pair.submit(99, frame, sizeof(frame)) && !pair.arm_interrupts());
    // This host model has no device; a real caller needs reset/DMA retirement.
    free(bytes);
    puts(
        "virtio pair: private DMA copies, batched TX, RX repost and corrupt-queue containment passed");
}

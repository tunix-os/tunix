// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <unistd.h>
#include "userspace/services/nic/hardware_queue.hpp"
#include "userspace/services/nic/shared.hpp"
#include <cassert>
#include <cstdio>

namespace {
using namespace network::nic;
tunix_nic_queue mapping{};
uint8_t* buffers[4]{};
unsigned buffer_calls{};
unsigned direction = 1, entries = 16;
uint64_t forced_identity{};
}

// The host transport fixture does not park a guest task. Wake-count/race and
// actual backing-key delivery are covered separately by directional-event tests.
extern "C" int futex(uint32_t*, int operation, uint32_t count, const timespec*) {
    assert(operation == TU_FUTEX_WAKE && count == INT32_MAX);
    return 0;
}

extern "C" int tunix_nic_queue_control(unsigned operation, tunix_nic_queue* value) {
    if (operation == TU_NIC_QUEUE_ATTACH) {
        if (value->identity != 11) {
            value->identity = 99;
            value->mapping[0] = 0x1000; // Synthetic partial export; never a live alias.
            errno = EPERM;
            return -1;
        }
        value->entries = entries;
        value->direction = direction;
        value->driver = 7;
        for (unsigned i = 0; i < 6; ++i) {
            const unsigned bytes = (i == 0 || i == 3) && entries > 64 ? entries * 64 : 4096;
            auto* data =
                mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            assert(data != MAP_FAILED);
            value->mapping[i] = uintptr_t(data);
        }
        mapping = *value;
        return 0;
    }
    if (operation == TU_NIC_BUFFER_MAP) {
        assert(buffer_calls < 4);
        auto* data =
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(data != MAP_FAILED);
        memset(data, int(buffer_calls + 1), 4096);
        buffers[buffer_calls++] = static_cast<uint8_t*>(data);
        value->mapping[0] = uintptr_t(data);
        value->identity = forced_identity ? forced_identity : buffer_calls;
        value->entries = 4096;
        return 0;
    }
    assert(operation == TU_NIC_QUEUE_RELEASE);
    return 0;
}

int main(int argc, char**) {
    bool saturated = false;
    Mappings failed;
    assert(failed.attach(0, 77) == -1 && !failed.value.identity && !failed.value.mapping[0]);
    failed.release();
    int sockets[2];
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sockets));
    raw_nic::Transport server(7);
    raw_nic::HardwareQueue engine;
    alignas(64) static uint8_t arena[tunix::e1000::arena_bytes]{};
    uint32_t registers[2048]{};
    assert(engine.initialize(2, registers, arena, sizeof(arena)));
    uint64_t sequence = 0;
    const auto command = [&](ControlOperation operation, const void* payload, unsigned bytes,
                             unsigned handles = 0) {
        uint8_t wire[sizeof(Control) + sizeof(Setup)]{};
        const Control header{version, operation, 0, ++sequence, {7, 11, direction}, bytes, 0, {}};
        memcpy(wire, &header, sizeof(header));
        if (bytes)
            memcpy(wire + sizeof(header), payload, bytes);
        const int fd = 42;
        assert(server.control(sockets[0], wire, sizeof(header) + bytes, &fd, handles));
    };
    const auto reply = [&](unsigned expected) {
        assert(server.flush(sockets[0]));
        uint8_t wire[sizeof(Control) + sizeof(Statistics)]{};
        ssize_t bytes;
        do {
            bytes = recv(sockets[1], wire, sizeof(wire), 0);
        } while (bytes == 1);
        assert(bytes >= ssize_t(sizeof(Control)));
        Control response{};
        memcpy(&response, wire, sizeof(response));
        assert(response.flags == 1 && response.error == expected && response.request == sequence);
    };
    const Setup setup{16, 1, 1514, 16, argc > 1 ? shared_notifications : 0, 0};
    command(ControlOperation::setup, &setup, sizeof(setup));
    reply(0);
    for (unsigned i = 1; i <= 4; ++i) {
        const RegisterBuffer buffer{i, 1, 0, 4096, 0};
        command(ControlOperation::register_buffer, &buffer, sizeof(buffer), 1);
        reply(0);
    }
    auto* submissions = reinterpret_cast<Submission*>(mapping.mapping[0]);
    auto* producer = reinterpret_cast<Cursor*>(mapping.mapping[1]);
    auto* completed = reinterpret_cast<Cursor*>(mapping.mapping[4]);
    auto* consumed = reinterpret_cast<Cursor*>(mapping.mapping[5]);
    auto* completions = reinterpret_cast<Completion*>(mapping.mapping[3]);
    for (unsigned i = 0; i < 4; ++i)
        submissions[i] = {i + 1u, i + 10u, i + 1u, i + 1, 0, 128, Operation::transmit, 0, {}};
    producer->sequence = 4;
    assert(server.tick(engine, saturated) && engine.pending() == 4 && server.peak_tx == 4);
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < 128; ++j)
            assert(arena[tunix::e1000::tx_buffers + i * 2048 + j] == i + 1);
    const Cancel cancel{4, 0};
    command(ControlOperation::cancel, &cancel, sizeof(cancel));
    reply(EALREADY);
    auto* tx = reinterpret_cast<raw_nic::E1000Queue::Tx*>(arena + tunix::e1000::tx_table);
    for (unsigned i = 0; i < 4; ++i)
        tx[i].status = i == 3 ? 3 : 1;
    assert(server.tick(engine, saturated) && !engine.pending() && completed->sequence == 4);
    for (unsigned i = 0; i < 4; ++i)
        assert(completions[i].request == i + 1 &&
               completions[i].error == unsigned(i == 3 ? EIO : 0) &&
               completions[i].length == unsigned(i == 3 ? 0 : 128));
    const Cancel fence{4, 0};
    command(ControlOperation::drain, &fence, sizeof(fence));
    assert(server.tick(engine, saturated) && server.input());
    consumed->sequence = 4;
    const uint8_t hint = 0;
    assert(server.control(sockets[0], &hint, 1, nullptr, 0));
    assert(server.tick(engine, saturated));
    reply(0);
    for (unsigned i = 1; i <= 4; ++i) {
        const RegisterBuffer buffer{i, 0, 0, 0, 0};
        command(ControlOperation::unregister_buffer, &buffer, sizeof(buffer));
        reply(0);
    }
    command(ControlOperation::close, nullptr, 0);
    assert(server.tick(engine, saturated));
    reply(0);
    assert(!server.active());
    // A malformed producer cursor closes admission; cleanup requires an explicit
    // outer retirement proof, never a peer claim that DMA has stopped.
    sequence = 0;
    command(ControlOperation::setup, &setup, sizeof(setup));
    reply(0);
    reinterpret_cast<Cursor*>(mapping.mapping[1])->sequence = 17;
    assert(!server.tick(engine, saturated));
    server.retired();
    assert(!server.active());
    // No posted RX credit must leave the hardware completion intact. Reposting
    // later delivers the original bytes exactly once without a software drop.
    direction = 2;
    buffer_calls = 0;
    sequence = 0;
    const Setup rx_setup{16, 2, 1514, 16, 0, 0};
    command(ControlOperation::setup, &rx_setup, sizeof(rx_setup));
    reply(0);
    const RegisterBuffer rx_buffer{1, 2, 0, 4096, 0};
    command(ControlOperation::register_buffer, &rx_buffer, sizeof(rx_buffer), 1);
    reply(0);
    auto* rx = reinterpret_cast<raw_nic::E1000Queue::Rx*>(arena);
    memset(arena + tunix::e1000::rx_buffers, 0xa5, 128);
    rx[0].length = 128;
    rx[0].status = 3;
    assert(server.tick(engine, saturated) && rx[0].status == 3 && !server.dropped && !server.rx);
    submissions = reinterpret_cast<Submission*>(mapping.mapping[0]);
    producer = reinterpret_cast<Cursor*>(mapping.mapping[1]);
    completed = reinterpret_cast<Cursor*>(mapping.mapping[4]);
    completions = reinterpret_cast<Completion*>(mapping.mapping[3]);
    submissions[0] = {1, 10, 1, 1, 0, 1514, Operation::receive_post, 0, {}};
    producer->sequence = 1;
    assert(server.tick(engine, saturated) && !rx[0].status && server.rx == 1 && !server.dropped);
    assert(completed->sequence == 1 && completions[0].length == 128);
    for (unsigned i = 0; i < 128; ++i)
        assert(buffers[0][i] == 0xa5);
    // Closing consumes no more peer buffers, but still drains private RX state.
    rx[1].length = 128;
    rx[1].status = 3;
    command(ControlOperation::close, nullptr, 0);
    assert(server.tick(engine, saturated) && !rx[1].status && server.dropped == 1);
    reply(0);
    server.retired();
    // Whole banks are a separate enrollment mode. Overlaps and failed removal
    // keep the original mapping live until both the lease and its CQ credit retire.
    entries = 128;
    sequence = buffer_calls = 0;
    const Setup bank_setup{entries, 2, 1514, entries, 0, 0};
    command(ControlOperation::setup, &bank_setup, sizeof(bank_setup));
    reply(0);
    const Bank first{1, 2}, next{3, 2}, wrong{1, 4};
    command(ControlOperation::register_bank, &wrong, sizeof(wrong), 1);
    reply(EINVAL); // Four slots do not fit the transferred page.
    forced_identity = 19;
    command(ControlOperation::register_bank, &first, sizeof(first), 1);
    reply(0);
    command(ControlOperation::register_bank, &next, sizeof(next), 1);
    reply(EEXIST);
    command(ControlOperation::register_buffer, &rx_buffer, sizeof(rx_buffer), 1);
    reply(EINVAL);
    submissions = reinterpret_cast<Submission*>(mapping.mapping[0]);
    submissions[0] = {1, 1, 1, 2, 0, 1514, Operation::receive_post, 0, {}};
    reinterpret_cast<Cursor*>(mapping.mapping[1])->sequence = 1;
    assert(server.tick(engine, saturated));
    command(ControlOperation::unregister_bank, &first, sizeof(first));
    reply(EBUSY);
    const Cancel stop{1, 0};
    command(ControlOperation::cancel, &stop, sizeof(stop));
    reply(0);
    command(ControlOperation::unregister_bank, &first, sizeof(first));
    reply(EBUSY);
    reinterpret_cast<Cursor*>(mapping.mapping[5])->sequence = 1;
    assert(server.tick(engine, saturated));
    command(ControlOperation::unregister_bank, &first, sizeof(first));
    reply(0);
    forced_identity = 20;
    command(ControlOperation::register_bank, &first, sizeof(first), 1);
    reply(0);
    command(ControlOperation::close, nullptr, 0);
    assert(server.tick(engine, saturated));
    reply(0);
    assert(!server.active());
    close(sockets[0]);
    close(sockets[1]);
    puts(
        "PASS: production NIC transport control, four TX, errors, cancellation, drain and malformed retirement");
}

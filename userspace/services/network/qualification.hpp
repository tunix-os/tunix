// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "nic_client.hpp"
#include <stdio.h>
#include <pthread.h>
#include <tunix/capability.h>

namespace network::nic {
inline void require(bool condition, const char* why) {
    if (!condition) {
        dprintf(2, "network-srv: FAILED %s errno=%d\n", why, errno);
        _exit(1);
    }
}

/** One independently addressed RX/TX exchange on every negotiated pair. The
 * isolated TAP peer steers this test EtherType to the requested real RX queue.
 * Completion identity and bytes, not feature negotiation, prove queue use. */
inline void qualify_group(int scope, unsigned group) {
    Client client;
    require(client.open(scope, nullptr, 0, group), "group enrollment");
    uint8_t* data[2]{};
    for (unsigned lane = 0; lane < 2; ++lane) {
        const int object = tunix_shm_create(4096, O_CLOEXEC);
        require(object >= 0, "group data backing");
        data[lane] = static_cast<uint8_t*>(
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        require(data[lane] != MAP_FAILED &&
                    !tunix_fd_rights_limit(object, TU_RIGHT_MAP_READ | TU_RIGHT_STAT |
                                                       TU_RIGHT_TRANSFER |
                                                       (lane ? TU_RIGHT_MAP_WRITE : 0)),
                "group buffer rights");
        const RegisterBuffer buffer{1, lane + 1, 0, 2048, 0};
        require(
            !client.rpc(lane, ControlOperation::register_buffer, &buffer, sizeof(buffer), object),
            "group buffer registration");
        close(object);
    }
    raw_nic::put(data[0], 0x020000000002ull, 6);
    raw_nic::put(data[0] + 6, client.mac, 6);
    data[0][12] = 0x88;
    data[0][13] = 0xb8;
    data[0][14] = group;
    for (unsigned i = 15; i < 128; ++i)
        data[0][i] = uint8_t(i + group);
    for (unsigned lane = 0; lane < 2; ++lane) {
        auto& map = client.lanes[lane];
        map.submissions()[0] = {1, 17, 1, 1, 0, lane ? 1514u : 128u, Operation(lane + 1), 0, {}};
        __atomic_store_n(&map.cursor(1)->sequence, uint64_t(1), __ATOMIC_RELEASE);
    }
    require(client.kick(), "group queue publication");
    for (unsigned lane = 0; lane < 2; ++lane) {
        auto& map = client.lanes[lane];
        const auto deadline = Client::now() + 5000000000;
        while (!__atomic_load_n(&map.cursor(4)->sequence, __ATOMIC_ACQUIRE))
            require(client.notified(deadline), "group completion deadline");
        const auto completion = map.completions()[0];
        require(map.cursor(4)->sequence == 1 && completion.request == 1 &&
                    completion.cookie == 17 && completion.lease == 1 && completion.buffer == 1 &&
                    completion.length == 128 && !completion.error && !completion.flags &&
                    !completion.reserved[0] && !completion.reserved[1] && !completion.reserved[2],
                "group completion identity");
        __atomic_store_n(&map.cursor(5)->sequence, uint64_t(1), __ATOMIC_RELEASE);
    }
    require(raw_nic::get(data[1], 6) == client.mac &&
                raw_nic::get(data[1] + 6, 6) == 0x020000000002ull &&
                !memcmp(data[0] + 12, data[1] + 12, 116),
            "group RX bytes");
    require(client.kick() && client.close_clean(), "group queue retirement");
    for (auto* bytes : data)
        require(!munmap(bytes, 4096), "group data retirement");
    dprintf(2, "network-srv: hardware group=%u TX/RX/retirement passed\n", group);
}

/** Live transport qualification only; no Internet stack or normal-boot traffic. */
inline void qualify(Client& client) {
    uint8_t* data[2]{};
    uint64_t submitted[2]{}, consumed[2]{};
    for (unsigned lane = 0; lane < 2; ++lane) {
        const int object = tunix_shm_create(32768, O_CLOEXEC);
        require(object >= 0, "packet pool allocation");
        data[lane] = static_cast<uint8_t*>(
            mmap(nullptr, 32768, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        require(data[lane] != MAP_FAILED, "packet pool mapping");
        require(!tunix_fd_rights_limit(object, TU_RIGHT_MAP_READ | TU_RIGHT_STAT |
                                                   TU_RIGHT_TRANSFER |
                                                   (lane ? TU_RIGHT_MAP_WRITE : 0)),
                "directional buffer rights");
        for (unsigned i = 0; i < 16; ++i) {
            RegisterBuffer buffer{i + 1, lane + 1, i * 2048u, 2048, 0};
            require(!client.rpc(lane, ControlOperation::register_buffer, &buffer, sizeof(buffer),
                                object),
                    "fixed buffer registration");
        }
        close(object);
        const auto readonly = client.lanes[lane].value.mapping[2];
        require(mprotect(reinterpret_cast<void*>(readonly), 4096, PROT_READ | PROT_WRITE) == -1,
                "foreign cursor write ceiling");
    }
    const auto submit = [&](unsigned lane, unsigned buffer, unsigned length, bool publish = true) {
        auto& map = client.lanes[lane];
        const auto producer = submitted[lane];
        const auto consumer = __atomic_load_n(&map.cursor(2)->sequence, __ATOMIC_ACQUIRE);
        require(producer - consumer < 16, "SQ credit");
        map.submissions()[producer % 16] = {producer + 1,
                                            producer + 17,
                                            producer + 1,
                                            buffer,
                                            0,
                                            length,
                                            Operation(lane + 1),
                                            0,
                                            {}};
        ++submitted[lane];
        if (publish)
            __atomic_store_n(&map.cursor(1)->sequence, submitted[lane], __ATOMIC_RELEASE);
    };
    const auto collect = [&](unsigned lane, unsigned count, bool cancelled) {
        auto& map = client.lanes[lane];
        const auto deadline = Client::now() + 5000000000;
        while (count) {
            const auto producer = __atomic_load_n(&map.cursor(4)->sequence, __ATOMIC_ACQUIRE);
            require(producer - consumed[lane] <= 16, "CQ bound");
            if (producer == consumed[lane]) {
                require(client.notified(deadline), "CQ notification deadline");
                continue;
            }
            const auto completion = map.completions()[consumed[lane] % 16];
            require(completion.request == consumed[lane] + 1 &&
                        completion.cookie == completion.request + 16 &&
                        completion.lease == completion.request && !completion.flags &&
                        !completion.reserved[0] && !completion.reserved[1] &&
                        !completion.reserved[2] &&
                        completion.error == unsigned(cancelled ? ECANCELED : 0),
                    "CQ identity/result");
            __atomic_store_n(&map.cursor(5)->sequence, ++consumed[lane], __ATOMIC_RELEASE);
            --count;
        }
        require(client.kick(), "CQ credit wake");
    };
    Statistics before{}, current{};
    require(!client.rpc(0, ControlOperation::query, nullptr, 0, -1, &before), "queue statistics");
    for (unsigned i = 0; i < 4; ++i) {
        auto* frame = data[0] + i * 2048;
        raw_nic::put(frame, 0x020000000002ull, 6);
        raw_nic::put(frame + 6, client.mac, 6);
        frame[12] = 0x88;
        frame[13] = 0xb7;
        memset(frame + 14, 0x55, 114);
        // Publish the burst together so an already-running driver sees all four.
        submit(0, i + 1, 128, i == 3);
    }
    require(client.kick(), "RX starvation traffic");
    collect(0, 4, false);
    // Leave the echoed burst without shared RX credits, then repost. The
    // private hardware ring must retain it instead of creating software loss.
    const timespec starved{0, 100000000};
    nanosleep(&starved, nullptr);
    require(!client.rpc(0, ControlOperation::query, nullptr, 0, -1, &current),
            "RX starvation query");
    require(current.dropped == before.dropped, "RX starvation retains frames");
    // The statistic is a lifetime high-water mark. Earlier owners on the
    // same driver may have filled more slots than this four-frame fixture.
    require(current.peak_tx >= 4, "four committed hardware TX descriptors");
    for (unsigned i = 0; i < 4; ++i)
        submit(1, i + 1, 1514);
    require(client.kick(), "RX starvation recovery wake");
    collect(1, 4, false);
    for (unsigned i = 0; i < 4; ++i) {
        const auto* frame = data[1] + i * 2048;
        require(raw_nic::get(frame, 6) == client.mac &&
                    raw_nic::get(frame + 6, 6) == 0x020000000002ull && frame[12] == 0x88 &&
                    frame[13] == 0xb7,
                "retained RX addresses");
        for (unsigned j = 14; j < 128; ++j)
            require(frame[j] == 0x55, "retained RX payload");
    }
    const auto cancelled_base = submitted[1];
    // Fill the RX completion ring with cancellations while keeping TX/control live.
    for (unsigned i = 0; i < 16; ++i)
        submit(1, i + 1, 1514);
    require(client.kick(), "RX post wake");
    const auto deadline = Client::now() + 5000000000;
    while (__atomic_load_n(&client.lanes[1].cursor(2)->sequence, __ATOMIC_ACQUIRE) !=
           submitted[1]) {
        require(Client::now() < deadline, "RX admission deadline");
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    for (unsigned i = 1; i <= 16; ++i) {
        Cancel cancel{cancelled_base + i, 0};
        require(!client.rpc(1, ControlOperation::cancel, &cancel, sizeof(cancel)),
                "RX cancellation");
        require(client.rpc(1, ControlOperation::cancel, &cancel, sizeof(cancel)) == EALREADY,
                "duplicate cancellation is not buffer return");
    }
    require(__atomic_load_n(&client.lanes[1].cursor(4)->sequence, __ATOMIC_ACQUIRE) ==
                cancelled_base + 16,
            "full CQ retained without overwrite");
    collect(1, 16, true);
    // Four outstanding TX descriptors and preposted RX; repeat through ring wrap.
    for (unsigned batch = 0; batch < 8; ++batch) {
        for (unsigned i = 0; i < 4; ++i) {
            const auto n = batch * 4 + i;
            auto* frame = data[0] + i * 2048;
            raw_nic::put(frame, 0x020000000002ull, 6);
            raw_nic::put(frame + 6, client.mac, 6);
            frame[12] = 0x88;
            frame[13] = 0xb6;
            for (unsigned j = 14; j < 128; ++j)
                frame[j] = uint8_t(j + n);
            submit(1, i + 1, 1514);
            submit(0, i + 1, 128);
        }
        require(client.kick(), "batch wake");
        // Shared bells and copied controls are independent paths. Observe SQ
        // admission before asserting committed cancellation; socket FIFO used
        // to provide this ordering accidentally through the copied kick byte.
        const auto admitted = Client::now() + 5000000000;
        while (__atomic_load_n(&client.lanes[0].cursor(2)->sequence, __ATOMIC_ACQUIRE) !=
               submitted[0]) {
            require(Client::now() < admitted, "committed TX admission fence");
            const timespec pause{0, 1000000};
            nanosleep(&pause, nullptr);
        }
        Cancel committed{submitted[0], 0};
        require(client.rpc(0, ControlOperation::cancel, &committed, sizeof(committed)) == EALREADY,
                "committed TX cancellation does not fabricate nontransmission");
        collect(0, 4, false);
        collect(1, 4, false);
        for (unsigned i = 0; i < 4; ++i) {
            auto* frame = data[1] + i * 2048;
            require(raw_nic::get(frame, 6) == client.mac &&
                        raw_nic::get(frame + 6, 6) == 0x020000000002ull && frame[12] == 0x88 &&
                        frame[13] == 0xb6,
                    "shared RX addresses");
            for (unsigned j = 14; j < 128; ++j)
                require(frame[j] == uint8_t(j + batch * 4 + i), "shared RX payload");
        }
    }
    submit(1, 1, 1514);
    require(client.kick(), "deferred drain post");
    const auto admitted_deadline = Client::now() + 5000000000;
    while (__atomic_load_n(&client.lanes[1].cursor(2)->sequence, __ATOMIC_ACQUIRE) !=
           submitted[1]) {
        require(Client::now() < admitted_deadline, "deferred drain admission");
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    Cancel cancelled{submitted[1], 0};
    require(!client.rpc(1, ControlOperation::cancel, &cancelled, sizeof(cancelled)),
            "deferred drain cancellation");
    // Temporarily hand only CQ consumption to this helper. The RPC owner alone
    // reads the control socket; cancellation acknowledgment proves CQ is ready.
    auto drain_reader = [&] {
        const timespec delay{0, 20000000};
        nanosleep(&delay, nullptr);
        collect(1, 1, true);
    };
    pthread_t reader;
    require(!pthread_create(
                &reader, nullptr,
                [](void* context) -> void* {
                    (*static_cast<decltype(drain_reader)*>(context))();
                    return nullptr;
                },
                &drain_reader),
            "deferred drain reader");
    require(!client.rpc(1, ControlOperation::drain, &cancelled, sizeof(cancelled)),
            "drain wakes on CQ consumption");
    require(!pthread_join(reader, nullptr), "deferred drain reader join");
    for (unsigned lane = 0; lane < 2; ++lane) {
        Cancel fence{submitted[lane], 0};
        require(lane || !client.rpc(lane, ControlOperation::drain, &fence, sizeof(fence)),
                "sealed queue drain");
        for (unsigned i = 1; i <= 16; ++i) {
            RegisterBuffer buffer{i, 0, 0, 0, 0};
            require(!client.rpc(lane, ControlOperation::unregister_buffer, &buffer, sizeof(buffer)),
                    "registered buffer retirement");
        }
        munmap(data[lane], 32768);
    }
    dprintf(2, "network-srv: shared queues wrap/full-CQ/cancel/drain passed mac=%llx\n",
            (unsigned long long)client.mac);
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/terminal/transactions.hpp"
#include "../userspace/services/owner_table.hpp"
#include <assert.h>
#include <stdio.h>
#include <string.h>
using namespace terminal_service;

static void feed(Transactions& state, const char* bytes) {
    while (*bytes)
        assert(state.input(*bytes++).result == Result::accepted);
}

static void client_growth() {
    struct Client {
        uint64_t identity{};
        Client *next{}, *previous{}, *hash_next{};
    };

    tunix::service::OwnerTable<Client, tunix::service::MemberIdentity<Client, &Client::identity>>
        clients;
    constexpr unsigned count = 3072;
    const auto* oldest = clients.create(1);
    assert(oldest);
    for (unsigned i = 2; i <= count; ++i)
        assert(clients.create(i));
    assert(clients.find(1) == oldest);
    for (unsigned i = 2; i <= count; i += 2) {
        auto* retired = clients.find(i);
        assert(retired);
        clients.remove(*retired);
        assert(!clients.find(i));
    }
    unsigned live = 0;
    for (const auto& client : clients) {
        assert(client.identity % 2);
        ++live;
    }
    assert(live == count / 2);
    while (auto* client = clients.first())
        clients.remove(*client);
}

int main() {
    client_growth();
    Transactions state;
    assert(state.begin_read(0, 20).status == Transactions::Status::invalid);
    assert(state.begin_read(1, 20).status == Transactions::Status::pending);
    feed(state, "one\ntwo\n");
    auto first = state.begin_read(1, 20);
    assert(first.status == Transactions::Status::ready && first.bytes == 4);
    assert(!state.readable());
    assert(!memcmp(first.data, "one\n", 4));
    assert(state.begin_read(1, 20).status == Transactions::Status::busy);
    assert(!state.finish_read(1, first.id + 1, true));
    assert(!state.finish_read(2, first.id, true));
    state.detach(2); // Another client's closure cannot cancel this delivery.
    assert(state.begin_read(2, 20).status == Transactions::Status::busy);
    assert(state.finish_read(1, first.id, false)); // failed client copy
    assert(state.readable());
    auto retry = state.begin_read(1, 20);
    assert(retry.id != first.id && retry.bytes == first.bytes);
    assert(!memcmp(retry.data, first.data, first.bytes));
    assert(!state.finish_read(1, first.id, true));
    assert(state.finish_read(1, retry.id, true));
    assert(!state.finish_read(1, retry.id, true));
    auto second = state.begin_read(1, 20);
    assert(!memcmp(second.data, "two\n", 4));
    state.flush_input();
    feed(state, "fresh\n");
    assert(!state.finish_read(1, second.id, true));
    auto fresh = state.begin_read(1, 20);
    assert(fresh.bytes == 6 && !memcmp(fresh.data, "fresh\n", 6));
    auto settings = state.settings();
    settings.minimum = 2;
    assert(state.configure(settings, true) == Result::invalid);
    assert(state.finish_read(1, fresh.id, true));
    feed(state, "signal\n");
    auto signal = state.begin_read(1, 20);
    assert(state.input(3).signal == Signal::interrupt);
    feed(state, "after\n");
    assert(!state.finish_read(1, signal.id, true));
    auto after = state.begin_read(1, 20);
    assert(after.bytes == 6 && !memcmp(after.data, "after\n", 6));
    settings = state.settings();
    settings.no_flush = true;
    assert(state.configure(settings, false) == Result::accepted);
    assert(state.input(26).signal == Signal::suspend);
    assert(state.finish_read(1, after.id, true));
    feed(state, "withdrawn\n");
    auto withdrawn = state.begin_read(1, 20);
    assert(withdrawn.bytes == 10);
    state.detach(1);
    assert(!state.finish_read(1, withdrawn.id, true));
    auto replacement = state.begin_read(2, 20);
    assert(replacement.bytes == 10 && !memcmp(replacement.data, "withdrawn\n", 10));
    assert(!state.finish_read(1, replacement.id, true));
    assert(state.finish_read(2, replacement.id, true));
    feed(state, "uncertain\nnext\n");
    auto uncertain = state.begin_read(1, 20);
    assert(uncertain.bytes == 10);
    assert(!state.expose_read(2, uncertain.id));
    assert(!state.expose_read(1, uncertain.id + 1));
    assert(state.expose_read(1, uncertain.id));
    assert(state.detach(1));
    assert(!state.finish_read(1, uncertain.id, true));
    auto next = state.begin_read(2, 20);
    assert(next.bytes == 5 && !memcmp(next.data, "next\n", 5));
    assert(state.finish_read(2, next.id, true));
    feed(state, "\004");
    auto empty = state.begin_read(1, 0);
    assert(empty.bytes == 0 && state.finish_read(1, empty.id, true) && state.readable());
    auto eof = state.begin_read(1, 20);
    assert(eof.bytes == 0 && state.finish_read(1, eof.id, true) && !state.readable());
    for (unsigned i = 0; i != 10000; ++i) {
        feed(state, "a\n");
        auto read = state.begin_read(1, 2);
        assert(read.bytes == 2 && state.finish_read(1, read.id, true));
        state.flush_output();
    }
    auto immediate = state.settings();
    immediate.canonical = false;
    immediate.minimum = 0;
    assert(state.configure(immediate, true) == Result::accepted);
    auto idle = state.begin_read(1, 20);
    assert(idle.status == Transactions::Status::ready && idle.idle && !idle.bytes);
    assert(state.finish_read(1, idle.id, true));
    puts("PASS: terminal read delivery/cancellation/stale ACK/flush transactions");
}

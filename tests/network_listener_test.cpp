// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/tcp/listener.hpp"
#include <assert.h>
#include <atomic>
#include <thread>
#include <vector>
#include <stdio.h>

using network::tcp::Listener;

int main() {
    auto listener = Listener::create();
    assert(listener);
    listener->configure(2, true, false, true);
    auto first = Listener::reserve(listener), second = Listener::reserve(listener);
    assert(first && second && !Listener::reserve(listener));
    assert(second.prepare() && second.complete(11, {1, 3, 3, 5}));
    assert(first.prepare() && first.complete(10, {1, 2, 3, 4}));
    Listener::Offer offer;
    assert(listener->offer(offer) && offer.endpoint == 11);
    assert(listener->finish(offer, 0)); // Failed copyout returns the same oldest child.
    assert(listener->offer(offer) && offer.endpoint == 11);
    assert(listener->finish(offer, 101) && second.accepted() == 101);
    listener->close();
    assert(second.accepted() == 101 && !first.active() && !Listener::reserve(listener));
    listener = {}; // Tickets pin storage after publication/owner withdrawal.
    first.reset();
    second.reset();

    listener = Listener::create();
    listener->configure(8, false, false);
    std::atomic<unsigned> completed{0};
    std::vector<std::thread> producers;
    for (unsigned owner = 0; owner < 16; ++owner)
        producers.emplace_back([&, owner] {
            for (unsigned i = 0; i < 256; ++i) {
                Listener::Ticket ticket;
                while (!(ticket = Listener::reserve(listener)))
                    std::this_thread::yield();
                const uint64_t id = owner * 256 + i + 1;
                while (!ticket.prepare())
                    std::this_thread::yield();
                assert(ticket.complete(id, {1, owner + 2, 3, 4}));
                while (!ticket.accepted())
                    std::this_thread::yield();
                assert(ticket.accepted() == id + 5000);
                ticket.reset();
                ++completed;
            }
        });
    unsigned accepted = 0;
    bool cancelled = false;
    while (accepted < 16 * 256) {
        if (!listener->offer(offer)) {
            std::this_thread::yield();
            continue;
        }
        if (!cancelled) {
            assert(listener->finish(offer, 0));
            cancelled = true;
        } else {
            assert(listener->finish(offer, offer.endpoint + 5000));
            ++accepted;
            cancelled = false;
        }
    }
    for (auto& producer : producers)
        producer.join();
    assert(completed == 16 * 256 && !listener->readable());
    Listener::Ticket tickets[8];
    for (auto& ticket : tickets) {
        ticket = Listener::reserve(listener);
        assert(ticket);
    }
    assert(!Listener::reserve(listener));
    listener->close();
    for (auto& ticket : tickets) {
        assert(!ticket.active());
        ticket.reset();
    }
    listener = Listener::create();
    constexpr unsigned depth = 256;
    listener->configure(depth, false, false);
    Listener::Ticket active[depth], waiting[depth];
    for (auto& ticket : active) {
        ticket = Listener::reserve(listener);
        assert(ticket);
    }
    assert(!Listener::reserve(listener));
    for (unsigned i = 0; i < depth; ++i) {
        assert(active[i].prepare() && active[i].complete(i + 1, {1, 2, 3, 4}));
        if (i + 1 < depth) {
            waiting[i] = Listener::reserve(listener);
            assert(waiting[i]); // Unrelated half-open requests have independent capacity.
        }
    }
    assert(!Listener::reserve(listener) && !waiting[0].prepare());
    assert(listener->offer(offer) && offer.endpoint == 1 && listener->finish(offer, 42));
    assert(waiting[0].prepare());
    waiting[0].cancel_prepare();
    assert(waiting[0].prepare() && waiting[0].complete(depth + 1, {1, 2, 3, 4}));
    assert(active[0].accepted() == 42); // Commit restores capacity before producer retirement.
    assert(listener->offer(offer) && offer.endpoint == 2);
    active[1].withdraw();
    assert(listener->finish(offer, 0));
    assert(!active[1].active() && listener->offer(offer) && offer.endpoint == 3);
    listener->close();
    puts(
        "network listener: global backlog, concurrent producers, cancel/commit and retained close passed");
}

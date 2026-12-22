// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/resolver/pending.hpp"
#include <assert.h>
#include <stdio.h>

using namespace network::resolver;

namespace {
Name name(const char* text) {
    Name n;
    assert(Name::parse(text, strlen(text), n));
    return n;
}

LookupKey key(const char* text = "www.example") {
    return {{1, 2, 3}, name(text), Type::a, 1};
}

Answer answer(const LookupKey& k) {
    Answer a;
    a.queried = a.canonical = k.name;
    a.type = k.type;
    a.kind = AnswerKind::positive;
    a.count = 1;
    a.ttl = 60;
    const uint8_t address[]{0, 0, 0, 42};
    assert(a.addresses.append(address, sizeof(address)));
    return a;
}

struct Callbacks {
    struct Reply {
        uint64_t client{}, request{};
        Resolution reason{};
        bool discarded{};
        Name queried;
        uint8_t address{};
        uint32_t ttl{};
    } replies[128];

    uint64_t stops[64]{};
    unsigned count{}, stop_count{};

    void reply(uint64_t client, uint64_t request, Resolution reason, const Answer* result) {
        assert(count < 128);
        for (unsigned i = 0; i < count; ++i)
            assert(replies[i].client != client || replies[i].request != request);
        auto& r = replies[count++];
        r.client = client;
        r.request = request;
        r.reason = reason;
        assert((reason == Resolution::answer) == bool(result));
        if (result) {
            r.queried = result->queried;
            r.address = result->addresses[0][3];
            r.ttl = result->ttl;
        }
    }

    void discard(uint64_t client, uint64_t request) {
        reply(client, request, Resolution::stopped, nullptr);
        replies[count - 1].discarded = true;
    }

    void stop(uint64_t group) {
        assert(stop_count < 64);
        for (unsigned i = 0; i < stop_count; ++i)
            assert(stops[i] != group);
        stops[stop_count++] = group;
    }

    const Reply& get(uint64_t client, uint64_t request) const {
        for (unsigned i = 0; i < count; ++i)
            if (replies[i].client == client && replies[i].request == request)
                return replies[i];
        assert(false);
        return replies[0];
    }
};

template <class Registry> void drain(Registry& pending, uint64_t now, Callbacks& callbacks) {
    for (unsigned i = 0; i < 1000; ++i) {
        const auto progress = pending.poll(now, callbacks);
        if (!progress.runnable)
            return;
    }
    assert(false);
}

void sharing_and_retirement() {
    Pending<4, 4> pending;
    Callbacks events;
    auto a = pending.join(key(), {1, 1, 100}, 0);
    auto b = pending.join(key("WWW.Example"), {2, 1, 200}, 0);
    assert(a.status == Admission::created && b.status == Admission::joined && a.group == b.group);
    assert(pending.groups() == 1 && pending.waiters() == 2);
    assert(!pending.wire_retired(a.group)); // No premature producer acknowledgement.
    auto value = answer(key());
    assert(pending.finish(a.group, Resolution::answer, &value, 50));
    const uint8_t address[]{0, 0, 0, 99};
    value.addresses.clear(); // Registry owns the snapshot, including its backing.
    assert(value.addresses.append(address, sizeof(address)));
    assert(!pending.finish(a.group, Resolution::answer, &value, 51));
    assert(!pending.cancel(1, 1, 51)); // Already available completion wins cancellation.
    drain(pending, 300, events);
    assert(events.count == 2 && !events.stop_count);
    assert(events.get(1, 1).reason == Resolution::answer &&
           events.get(2, 1).reason == Resolution::answer);
    assert(events.get(1, 1).address == 42 && events.get(1, 1).queried == key().name);
    assert(!pending.waiters() && pending.groups() == 1 && pending.next_deadline() == UINT64_MAX);
    assert(pending.wire_retired(a.group) && !pending.groups() && !pending.wire_retired(a.group));
    auto fresh = pending.join(key(), {1, 2, 400}, 300);
    assert(fresh.status == Admission::created && fresh.group != a.group);
    assert(!pending.finish(a.group, Resolution::timeout, nullptr, 350));
    pending.shutdown(350);
    drain(pending, 350, events);
    assert(events.stop_count == 1 && events.stops[0] == fresh.group);
    assert(pending.wire_retired(fresh.group) && !pending.groups());
}

void independent_deadlines() {
    Pending<4, 4> pending;
    Callbacks events;
    const auto group = pending.join(key(), {1, 1, 10}, 0).group;
    assert(pending.join(key(), {2, 1, 100}, 0).status == Admission::joined);
    drain(pending, 10, events);
    assert(events.count == 1 && events.get(1, 1).reason == Resolution::timeout &&
           !events.stop_count);
    const auto value = answer(key());
    assert(pending.finish(group, Resolution::answer, &value, 50));
    drain(pending, 500, events); // Delivery latency cannot invalidate an earlier answer.
    assert(events.count == 2 && events.get(2, 1).reason == Resolution::answer);
    assert(pending.wire_retired(group) && !pending.groups());

    Pending<4, 4> late;
    Callbacks other;
    const auto last = late.join(key(), {1, 2, 10}, 0).group;
    assert(late.join(key(), {2, 2, 100}, 0).status == Admission::joined);
    assert(late.finish(last, Resolution::answer, &value, 10));
    drain(late, 200, other);
    assert(other.get(1, 2).reason == Resolution::timeout &&
           other.get(2, 2).reason == Resolution::answer);
    assert(late.wire_retired(last));
}

void cancel_detach_and_ack() {
    Pending<4, 4> pending;
    Callbacks events;
    const auto first = pending.join(key(), {1, 1, 100}, 0).group;
    assert(pending.join(key(), {2, 1, 100}, 0).status == Admission::joined);
    assert(!pending.cancel(3, 1, 1) && pending.cancel(1, 1, 1) && !pending.cancel(1, 1, 1));
    drain(pending, 1, events);
    assert(!events.stop_count && events.get(1, 1).reason == Resolution::cancelled);
    assert(pending.cancel(2, 1, 2));
    drain(pending, 2, events);
    assert(events.stop_count == 1 && events.stops[0] == first && pending.groups() == 1);
    assert(pending.waiters() == 0 && pending.next_deadline() == UINT64_MAX);
    const auto next = pending.join(key(), {3, 1, 100}, 3);
    assert(next.status == Admission::created &&
           next.group != first); // Cannot resurrect a closing wire.
    assert(pending.wire_retired(first));
    assert(!pending.wire_retired(next.group));
    assert(pending.detach(3) == 1 && !pending.detach(3));
    drain(pending, 4, events);
    assert(events.get(3, 1).discarded && events.stop_count == 2);
    assert(pending.wire_retired(next.group) && !pending.groups());
    assert(!pending.poll(UINT64_MAX, events).runnable);

    Pending<2, 2> finished;
    Callbacks closed;
    const auto id = finished.join(key(), {5, 1, 100}, 0).group;
    const auto value = answer(key());
    assert(finished.finish(id, Resolution::answer, &value, 1));
    assert(finished.detach(5) == 1);
    drain(finished, 2, closed);
    assert(closed.get(5, 1).discarded && !closed.stop_count && finished.wire_retired(id));
}

void quotas_and_identity() {
    Pending<2, 2> pending(UINT64_MAX);
    Callbacks events;
    auto policy = Pending<2, 2>::Policy{};
    policy.per_client = 1;
    assert(pending.configure(policy));
    auto invalid = policy;
    invalid.scan_steps = 0;
    assert(!pending.configure(invalid));
    assert(pending.join({}, {1, 1, 100}, 0).status == Admission::invalid);
    assert(pending.join(key(), {0, 1, 100}, 0).status == Admission::invalid);
    assert(pending.join(key(), {1, 1, 0}, 0).status == Admission::invalid);
    assert(pending.join(key(), {1, 1, 10}, 10).status == Admission::expired);
    const auto first = pending.join(key(), {1, 1, 100}, 0);
    assert(first.status == Admission::created && first.group == UINT64_MAX);
    assert(pending.join(key("other.example"), {1, 1, 100}, 0).status == Admission::duplicate);
    assert(pending.join(key(), {1, 2, 100}, 0).status == Admission::capacity);
    assert(pending.join(key(), {2, 1, 100}, 0).status ==
           Admission::joined); // Joining needs no new identity.
    assert(pending.join(key("other.example"), {3, 1, 100}, 0).status == Admission::exhausted);
    policy.groups = policy.waiters = policy.per_client = 0;
    assert(pending.configure(policy));
    assert(pending.groups() == 1 && pending.waiters() == 2); // Shrink never revokes accepted work.
    pending.shutdown(1);
    drain(pending, 1, events);
    assert(events.count == 2 && events.stop_count == 1);
    assert(events.get(1, 1).reason == Resolution::stopped);
    assert(pending.wire_retired(first.group) && !pending.groups());
    assert(pending.join(key(), {3, 2, 100}, 2).status == Admission::stopped);
}

void isolated_keys_and_budgets() {
    Pending<8, 4> pending;
    Callbacks events;
    auto policy = Pending<8, 4>::Policy{};
    policy.scan_steps = policy.completions = policy.stops = 1;
    assert(pending.configure(policy));
    LookupKey keys[5]{key(), key(), key(), key(), key()};
    ++keys[1].view.provider;
    ++keys[2].view.view;
    ++keys[3].view.generation;
    ++keys[4].policy;
    uint64_t ids[5]{};
    for (unsigned i = 0; i < 5; ++i) {
        const auto result = pending.join(keys[i], {i + 1, 1, 10}, 0);
        assert(result.status == Admission::created);
        ids[i] = result.group;
    }
    for (unsigned turn = 0; turn < 100; ++turn) {
        const auto result = pending.poll(10, events);
        assert(result.scanned == 1 && result.replied <= 1 && result.stops <= 1);
        if (events.count == 5 && events.stop_count == 5)
            break;
    }
    assert(events.count == 5 && events.stop_count == 5);
    for (auto id : ids)
        assert(pending.wire_retired(id));
    assert(!pending.groups() && !pending.waiters());
}

void delivery_lifetime() {
    Pending<1, 2> pending;
    Callbacks callbacks;
    auto policy = Pending<1, 2>::Policy{};
    policy.completions = 1;
    assert(pending.configure(policy));
    const auto a = pending.join(key(), {1, 1, UINT64_MAX}, 0);
    assert(pending.join(key(), {2, 1, UINT64_MAX}, 0).status == Admission::joined);
    assert(pending.wanted(a.group, 0));
    auto value = answer(key());
    assert(pending.finish(a.group, Resolution::answer, &value, 0));
    pending.poll(2500000000ull, callbacks);
    assert(callbacks.count == 1 && callbacks.replies[0].ttl == 58);
    pending.poll(5000000000ull, callbacks);
    assert(callbacks.count == 2 && callbacks.replies[1].ttl == 55);
    assert(pending.wire_retired(a.group) && pending.groups() == 0);
    const auto b = pending.join(key(), {3, 1, 6000000000ull}, 5000000000ull);
    assert(b.status == Admission::created);
    assert(pending.wanted(b.group, 5999999999ull));
    assert(!pending.wanted(b.group, 6000000000ull)); // Expired but not yet scanned.
    drain(pending, 6000000000ull, callbacks);
    assert(pending.wire_retired(b.group) && !pending.groups());
}

}

extern "C" int tunix_network_dns_pending_test() {
    delivery_lifetime();
    sharing_and_retirement();
    independent_deadlines();
    cancel_detach_and_ack();
    quotas_and_identity();
    isolated_keys_and_budgets();
    puts(
        "network DNS pending: coalescing, waiter deadlines, cancellation, quotas and producer retirement passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dns_pending_test();
}
#endif

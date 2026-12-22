// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "tests/support/network_dns_fixture.hpp"
#include "userspace/services/network/resolver/owner.hpp"

namespace {
using namespace dns_test;
using Resolver = network::resolver::Owner<Fixture, 4, 4, 2>;
constexpr uint64_t second = 1000000000ull;

struct Clients {
    // Keep the complete transcript of the largest fixture, including discards.
    static constexpr unsigned capacity = 96;

    struct Completion {
        uint64_t client{}, request{};
        Resolution reason{};
        Answer value;
        bool discarded{};
    } values[capacity];

    unsigned count{};

    void reply(uint64_t client, uint64_t request, Resolution reason, const Answer* answer) {
        assert(count < capacity);
        for (unsigned i = 0; i < count; ++i)
            assert(values[i].client != client || values[i].request != request);
        auto& value = values[count++];
        value.client = client;
        value.request = request;
        value.reason = reason;
        assert(bool(answer) == (reason == Resolution::answer));
        if (answer)
            value.value = *answer;
    }

    void discard(uint64_t client, uint64_t request) {
        reply(client, request, Resolution::stopped, nullptr);
        values[count - 1].discarded = true;
    }

    const Completion& get(uint64_t client, uint64_t request = 1) const {
        for (unsigned i = 0; i < count; ++i)
            if (values[i].client == client && values[i].request == request)
                return values[i];
        assert(false);
        return values[0];
    }
};

Lookup lookup(const char* text = "native.example") {
    Lookup l;
    assert(Name::parse(text, strlen(text), l.key.name));
    l.key.view = {1, 2, 3};
    assert(l.servers.replace(&peer, 1));
    l.retry.udp_payload = 0;
    l.retry.retry_ns = l.retry.retry_cap_ns = l.retry.timeout_ns;
    return l;
}

struct Setup {
    Fixture* f = fixture();
    Resolver* resolver;
    Clients* clients;

    Setup() {
        void* state = malloc(sizeof(Resolver));
        void* results = malloc(sizeof(Clients));
        assert(state && results);
        resolver = new (state) Resolver(*f, 12345);
        clients = new (results) Clients;
        f->observer = resolver;
        f->observe_state = [](void* p, const socket::Message& m) {
            return static_cast<Resolver*>(p)->observe(m);
        };
    }

    ~Setup() {
        assert(resolver->drained());
        resolver->~Resolver();
        free(resolver);
        clients->~Clients();
        free(clients);
        destroy(f);
    }

    void turn(uint64_t now) {
        resolver->turn(now, *clients);
    }

    void drain(uint64_t now) {
        for (unsigned i = 0; i < 100; ++i) {
            const auto progress = resolver->turn(now, *clients);
            if (!progress.runnable)
                return;
        }
        assert(false);
    }

    size_t encode_answer(uint8_t (&packet)[1024], uint32_t ttl, const char* alias, unsigned count,
                         bool stream = false) {
        const auto question_bytes = f->output_size - (stream ? 2 : 0);
        assert(question_bytes && question_bytes + 512 < sizeof(packet));
        memcpy(packet, f->output + (stream ? 2 : 0), question_bytes);
        packet[2] = 0x81;
        packet[3] = 0x80;
        write16(packet + 6, alias ? 1 : count);
        size_t at = question_bytes;
        for (unsigned i = 0; i < (alias ? 1u : count); ++i) {
            packet[at++] = 0xc0;
            packet[at++] = 12;
            write16(packet + at, alias ? 5 : 1);
            at += 2;
            write16(packet + at, 1);
            at += 2;
            for (unsigned n = 0; n < 4; ++n)
                packet[at++] = uint8_t(ttl >> (24 - n * 8));
            if (alias) {
                Name target;
                assert(Name::parse(alias, strlen(alias), target));
                write16(packet + at, target.size());
                at += 2;
                memcpy(packet + at, target.data(), target.size());
                at += target.size();
            } else {
                write16(packet + at, 4);
                at += 2;
                packet[at++] = 10;
                packet[at++] = 0;
                packet[at++] = 0;
                packet[at++] = 42 + i;
            }
        }
        return at;
    }

    void answer(uint32_t ttl = 30, const char* alias = nullptr, unsigned count = 1) {
        uint8_t packet[1024];
        const auto size = encode_answer(packet, ttl, alias, count);
        f->udp_input({packet, size});
    }
};

void cache_and_coalescing() {
    Setup s;
    const auto l = lookup();
    const auto first = s.resolver->admit(l, {1, 1, UINT64_MAX}, 0);
    assert(first.status == Admission::created);
    assert(s.resolver->admit(l, {2, 1, UINT64_MAX}, 0).status == Admission::joined);
    s.turn(0);
    assert(s.f->sends == 1);
    s.answer();
    s.drain(10000000);
    assert(s.clients->count == 2 && s.resolver->drained());
    assert(s.clients->get(1).value.addresses[0][3] == 42);
    assert(s.resolver->statistics().joined == 1 && s.f->releases == 1);
    assert(s.resolver->admit(l, {3, 1, UINT64_MAX}, second).status == Admission::created);
    assert(s.resolver->admit(l, {3, 1, UINT64_MAX}, second).status == Admission::duplicate);
    s.drain(2 * second);
    assert(s.f->sends == 1 && s.resolver->statistics().cached == 1);
    assert(s.clients->get(3).value.ttl == 28); // Age both cache and deferred completion.
    assert(s.clients->get(1).value.ttl == 30); // Earlier owning copy is unchanged.
    auto isolated = l;
    ++isolated.key.view.provider;
    assert(s.resolver->admit(isolated, {4, 1, UINT64_MAX}, 2 * second).status ==
           Admission::created);
    s.turn(2 * second);
    assert(s.f->sends == 2);
    assert(s.resolver->cancel(4, 1, 2 * second));
    s.drain(2 * second);
    assert(s.clients->get(4).reason == Resolution::cancelled);
}

void aliases_and_absolute_deadline(bool timeout) {
    Setup s;
    const auto l = lookup();
    assert(s.resolver->admit(l, {1, 1, UINT64_MAX}, 0).status == Admission::created);
    s.turn(0);
    s.answer(5, "alias.example");
    const auto received = timeout ? 4800000000ull : 1;
    s.turn(received);
    assert(s.clients->count == 0 && s.resolver->statistics().followups == 1);
    s.turn(received);
    assert(s.f->sends == 2);
    if (timeout) {
        assert(s.resolver->next_deadline() <= 5 * second);
        s.drain(5 * second);
        assert(s.clients->get(1).reason == Resolution::timeout && s.f->sends == 2);
    } else {
        s.answer(30);
        s.drain(2 * second + 1);
        const auto& result = s.clients->get(1);
        Name alias;
        assert(Name::parse("alias.example", 13, alias));
        assert(result.reason == Resolution::answer && result.value.queried == l.key.name);
        assert(result.value.canonical == alias && result.value.aliases == 1 &&
               result.value.ttl == 3);
        assert(s.resolver->admit(l, {2, 1, UINT64_MAX}, 3 * second + 1).status ==
               Admission::created);
        s.drain(3 * second + 1);
        assert(s.f->sends == 2 && s.clients->get(2).value.ttl == 2);
    }
}

void client_lifetimes() {
    Setup s;
    const auto l = lookup();
    assert(s.resolver->admit(l, {1, 1, UINT64_MAX}, 0).status == Admission::created);
    assert(s.resolver->admit(l, {2, 1, UINT64_MAX}, 0).status == Admission::joined);
    s.turn(0);
    assert(s.resolver->cancel(1, 1, 1));
    s.drain(1);
    assert(s.f->releases == 0 && s.clients->get(1).reason == Resolution::cancelled);
    assert(s.resolver->detach(2) == 1);
    s.drain(1);
    assert(s.resolver->drained() && s.clients->get(2).discarded && s.f->releases == 1);

    auto other = lookup("expired.example");
    assert(s.resolver->admit(other, {3, 1, 2}, 1).status == Admission::created);
    s.drain(2); // Deadline passed before its first submission: no extra network work.
    assert(s.f->sends == 1 && s.clients->get(3).reason == Resolution::timeout);
    assert(s.resolver->admit(other, {4, 1, UINT64_MAX}, 3).status == Admission::created);
    s.resolver->shutdown(3);
    s.drain(3);
    assert(s.f->sends == 1 && s.clients->get(4).reason == Resolution::stopped);
    assert(s.resolver->admit(l, {5, 1, UINT64_MAX}, 3).status == Admission::stopped);
}

void frozen_policy_and_limits() {
    Setup s;
    auto l = lookup();
    assert(s.resolver->admit(l, {1, 1, UINT64_MAX}, 0).status == Admission::created);
    auto conflict = l;
    ++conflict.retry.retry_ns; // Invalid timeout relation.
    assert(s.resolver->admit(conflict, {2, 1, UINT64_MAX}, 0).status == Admission::invalid);
    conflict = l;
    conflict.retry.rounds = 2; // Valid policy, incompatible same epoch.
    assert(s.resolver->admit(conflict, {2, 1, UINT64_MAX}, 0).status == Admission::invalid);
    s.turn(0);
    s.answer(30, nullptr, 2);
    s.drain(1);
    l.selection.addresses = 1;
    ++l.key.policy;
    assert(s.resolver->admit(l, {2, 1, UINT64_MAX}, 2).status == Admission::created);
    s.turn(2); // Cached two-address RRset cannot bypass the new result bound.
    assert(s.f->sends == 2);
    s.answer(30, nullptr, 2);
    s.drain(3);
    assert(s.clients->get(2).reason == Resolution::capacity);
    auto work = Resolver::WorkPolicy{};
    work.jobs = 0;
    assert(!s.resolver->configure_work(work));
}

void alias_loop_and_tcp_fallback() {
    {
        Setup s;
        auto l = lookup();
        l.retry.rounds = 1;
        assert(s.resolver->admit(l, {1, 1, UINT64_MAX}, 0).status == Admission::created);
        s.turn(0);
        s.answer(10, "alias.example");
        s.turn(1);
        s.turn(1);
        s.answer(10, "native.example");
        s.drain(2);
        assert(s.clients->get(1).reason == Resolution::server_failure);
        assert(s.f->sends == 2 && s.f->releases == 2);
    }
    {
        Setup s;
        assert(s.resolver->admit(lookup(), {1, 1, UINT64_MAX}, 0).status == Admission::created);
        s.turn(0);
        uint8_t packet[1024];
        memcpy(packet, s.f->output, s.f->output_size);
        packet[2] = 0x83;
        packet[3] = 0x80;
        s.f->udp_input({packet, s.f->output_size});
        s.turn(1);
        s.turn(1); // New TCP attempt; asynchronous SYN has no application callback.
        assert(s.clients->count == 0 && s.f->releases == 1);
        s.f->handshake(2);
        s.turn(2);
        const auto size = s.encode_answer(packet, 30, nullptr, 1, true);
        uint8_t frame[1026];
        write16(frame, size);
        memcpy(frame + 2, packet, size);
        s.f->tcp_input({frame, size + 2}, 3);
        s.drain(3);
        assert(s.clients->get(1).reason == Resolution::answer);
        assert(s.clients->get(1).value.addresses[0][3] == 42 && s.f->releases == 2);
    }
}

void negative_cache_and_disabled_cache() {
    Setup s;
    auto l = lookup("missing.example");
    assert(s.resolver->admit(l, {1, 1, UINT64_MAX}, 0).status == Admission::created);
    s.turn(0);
    uint8_t packet[1024];
    size_t at = s.encode_answer(packet, 30, nullptr, 0);
    packet[3] = 0x83; // NXDOMAIN, with a closest enclosing SOA.
    write16(packet + 8, 1);
    Name zone, ns, mailbox;
    assert(Name::parse("example", 7, zone) && Name::parse("ns.example", 10, ns));
    assert(Name::parse("hostmaster.example", 18, mailbox));
    memcpy(packet + at, zone.data(), zone.size());
    at += zone.size();
    write16(packet + at, 6);
    at += 2;
    write16(packet + at, 1);
    at += 2;
    for (unsigned n = 0; n < 4; ++n)
        packet[at++] = uint8_t(120u >> (24 - 8 * n));
    write16(packet + at, ns.size() + mailbox.size() + 20);
    at += 2;
    memcpy(packet + at, ns.data(), ns.size());
    at += ns.size();
    memcpy(packet + at, mailbox.data(), mailbox.size());
    at += mailbox.size();
    memset(packet + at, 0, 20);
    packet[at + 19] = 30;
    at += 20;
    s.f->udp_input({packet, at});
    s.drain(1);
    assert(s.clients->get(1).value.kind == AnswerKind::nxdomain);
    assert(s.clients->get(1).value.negative_proof && s.clients->get(1).value.ttl == 30);
    l.key.type = Type::aaaa;
    assert(s.resolver->admit(l, {2, 1, UINT64_MAX}, second + 1).status == Admission::created);
    s.drain(second + 1);
    assert(s.clients->get(2).value.type == Type::aaaa && s.f->sends == 1);
    CachePolicy disabled;
    disabled.entries = 0;
    assert(s.resolver->configure_cache(disabled));
    l = lookup("uncached.example");
    assert(s.resolver->admit(l, {3, 1, UINT64_MAX}, second + 2).status == Admission::created);
    s.turn(second + 2);
    s.answer();
    s.drain(second + 3);
    assert(s.clients->get(3).reason == Resolution::answer);
    assert(s.resolver->admit(l, {4, 1, UINT64_MAX}, second + 4).status == Admission::created);
    s.turn(second + 4);
    assert(s.f->sends == 3);
    s.resolver->shutdown(second + 4);
    s.drain(second + 4);
}

void bounded_turns_and_pressure() {
    Setup s;
    auto work = Resolver::WorkPolicy{};
    work.jobs = work.events = 1;
    assert(s.resolver->configure_work(work));
    auto pending = Pending<4, 4>::Policy{};
    pending.scan_steps = pending.completions = pending.stops = 1;
    assert(s.resolver->configure_pending(pending));
    for (unsigned i = 0; i < 4; ++i) {
        auto l = lookup();
        l.key.view.view += i;
        assert(s.resolver->admit(l, {1, i + 1, UINT64_MAX}, 0).status == Admission::created);
    }
    assert(s.resolver->admit(lookup("fifth.example"), {2, 1, UINT64_MAX}, 0).status ==
           Admission::capacity);
    for (unsigned i = 0; i < 8; ++i) {
        const auto progress = s.resolver->turn(0, *s.clients);
        assert(progress.jobs <= 1 && progress.events <= 1 && progress.replies <= 1 &&
               progress.stops <= 1);
    }
    assert(s.f->sends == 4); // Work quanta do not constrain concurrent wire attempts.
    s.resolver->shutdown(1);
    s.drain(1);
    assert(s.resolver->drained() && s.clients->count == 4 && s.f->releases == 4);
}

void owner_admission_growth() {
    Setup s;
    auto policy = Pending<4, 4>::Policy{};
    policy.groups = 40;
    policy.waiters = Clients::capacity;
    assert(s.resolver->configure_pending(policy));
    for (unsigned i = 0; i < 40; ++i) {
        auto l = lookup();
        l.key.view.view += i;
        assert(s.resolver->admit(l, {i + 1, 1, UINT64_MAX}, 0).status == Admission::created);
    }
    for (unsigned i = 41; i <= Clients::capacity; ++i)
        assert(s.resolver->admit(lookup(), {i, 1, UINT64_MAX}, 0).status == Admission::joined);
    assert(s.resolver->groups() == 40 && s.resolver->waiters() == Clients::capacity);
    for (unsigned i = 1; i <= Clients::capacity; ++i)
        assert(s.resolver->detach(i) == 1);
    s.resolver->shutdown(1);
    s.drain(1);
    assert(s.resolver->drained());
    assert(s.clients->count == Clients::capacity);
    for (unsigned i = 1; i <= Clients::capacity; ++i)
        assert(s.clients->get(i).discarded);
}
}

extern "C" int tunix_network_dns_owner_test() {
    cache_and_coalescing();
    aliases_and_absolute_deadline(false);
    aliases_and_absolute_deadline(true);
    client_lifetimes();
    frozen_policy_and_limits();
    alias_loop_and_tcp_fallback();
    negative_cache_and_disabled_cache();
    bounded_turns_and_pressure();
    owner_admission_growth();
    puts("network DNS owner: native jobs, coalescing, cache, alias deadlines and lifecycle passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dns_owner_test();
}
#endif

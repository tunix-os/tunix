// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/resolver/answer.hpp"
#include "userspace/services/network/resolver/cache.hpp"
#include "userspace/services/network/resolver/continuation.hpp"
#include <assert.h>
#include <stdio.h>

using namespace network::resolver;

namespace {
Name name(const char* text) {
    Name result;
    assert(Name::parse(text, strlen(text), result));
    return result;
}

struct Packet {
    uint8_t bytes[16384]{};
    size_t size{};
    Question q;
    unsigned last_section{};

    Packet(const char* text, Type type = Type::a, unsigned rcode = 0) {
        q.name = name(text);
        q.type = type;
        q.id = 0x9281;
        size = query(q, bytes, sizeof(bytes), 0);
        assert(size >= 17);
        bytes[2] = 0x81;
        bytes[3] = uint8_t(0x80 | rcode);
    }

    void word(unsigned value) {
        assert(size + 2 <= sizeof(bytes));
        bytes[size++] = value >> 8;
        bytes[size++] = value;
    }

    void dword(uint32_t value) {
        word(value >> 16);
        word(value);
    }

    void raw(const void* p, size_t n) {
        assert(n <= sizeof(bytes) - size);
        memcpy(bytes + size, p, n);
        size += n;
    }

    void rr(unsigned section, const char* owner, Type type, uint32_t ttl, const void* data,
            size_t count, unsigned klass = 1) {
        assert(section < 3 && section >= last_section && count <= 65535);
        last_section = section;
        const auto offset = 6 + section * 2;
        const auto records = (unsigned(bytes[offset]) << 8) | bytes[offset + 1];
        bytes[offset] = (records + 1) >> 8;
        bytes[offset + 1] = records + 1;
        const auto n = name(owner);
        raw(n.data(), n.size());
        word(unsigned(type));
        word(klass);
        dword(ttl);
        word(count);
        raw(data, count);
    }

    void alias(const char* owner, const char* target, uint32_t ttl = 30) {
        const auto n = name(target);
        rr(0, owner, Type::cname, ttl, n.data(), n.size());
    }

    void a(unsigned section, const char* owner, unsigned last = 42, uint32_t ttl = 60) {
        const uint8_t address[]{192, 0, 2, uint8_t(last)};
        rr(section, owner, Type::a, ttl, address, 4);
    }

    void soa(const char* owner, uint32_t ttl, uint32_t minimum) {
        uint8_t data[22]{}; // Root MNAME, root RNAME and five 32-bit fields.
        data[18] = minimum >> 24;
        data[19] = minimum >> 16;
        data[20] = minimum >> 8;
        data[21] = minimum;
        rr(1, owner, Type::soa, ttl, data, sizeof(data));
    }

    SelectionStatus select(Selection& output, const SelectionPolicy& policy = {}) {
        Response response;
        assert(Response::parse({bytes, size}, q, response) == Match::okay);
        AnswerWorkspace workspace;
        return select_answer(response, workspace, output, policy);
    }
};

void positive_and_aliases() {
    Packet p("www.example");
    p.a(0, "last.other", 7, 120); // Graph selection is independent of answer order.
    p.alias("middle.example", "last.other", 20);
    p.alias("www.example", "middle.example", 50);
    p.alias("unrelated.example", "poison.other", 1);
    p.a(0, "poison.other", 99, 1);
    p.a(0, "last.other", 7, 100); // Duplicate contributes TTL, not another result.
    p.a(2, "last.other", 100, 1); // Additional records cannot supply/shorten the answer.
    Selection result;
    assert(p.select(result) == SelectionStatus::okay);
    assert(result.answer.kind == AnswerKind::positive && result.answer.aliases == 2 &&
           result.answer.count == 1);
    assert(result.answer.canonical == name("last.other") && result.answer.ttl == 20);
    assert(result.answer.addresses[0][3] == 7 && result.path.visited.size() == 3);
    memset(p.bytes, 0xcc, sizeof(p.bytes));
    assert(result.answer.canonical == name("last.other") && result.answer.addresses[0][3] == 7);

    Packet ipv6("v6.example", Type::aaaa);
    const uint8_t addr[]{0x20, 1, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    ipv6.rr(0, "v6.example", Type::aaaa, 45, addr, sizeof(addr));
    assert(ipv6.select(result) == SelectionStatus::okay &&
           !memcmp(result.answer.addresses[0], addr, 16));
    Packet ptr("1.2.0.192.in-addr.arpa", Type::ptr);
    const auto target = name("host.example");
    ptr.rr(0, "1.2.0.192.in-addr.arpa", Type::ptr, 70, target.data(), target.size());
    assert(ptr.select(result) == SelectionStatus::okay && result.answer.count == 1 &&
           result.answer.targets[0] == target);
    Packet cname("www.example", Type::cname);
    cname.alias("www.example", "target.example", 70);
    cname.alias("target.example", "last.example", 1);
    assert(cname.select(result) == SelectionStatus::okay && result.answer.count == 1 &&
           !result.answer.aliases);
    assert(result.answer.canonical == name("www.example") &&
           result.answer.targets[0] == name("target.example") && result.answer.ttl == 70);
}

void large_response() {
    Packet packet("large.example");
    packet.a(0, "large.example", 93, 45);
    const uint8_t empty_text = 0;
    for (unsigned index = 0; index < 1000; ++index)
        packet.rr(2, ".", Type(16), 1, &empty_text, 1);

    Response response;
    assert(Response::parse({packet.bytes, packet.size}, packet.q, response) == Match::okay);
    assert(response.record_count() == 1001);
    AnswerWorkspace workspace;
    Selection selection;
    assert(select_answer(response, workspace, selection) == SelectionStatus::okay);
    assert(selection.answer.count == 1 && selection.answer.ttl == 45 &&
           selection.answer.addresses[0][3] == 93);

    // A short response can reuse the same workspace without visiting stale records.
    Packet small("large.example");
    small.a(0, "large.example", 19, 10);
    assert(Response::parse({small.bytes, small.size}, small.q, response) == Match::okay);
    assert(select_answer(response, workspace, selection) == SelectionStatus::okay);
    assert(selection.answer.count == 1 && selection.answer.addresses[0][3] == 19);

    // Long replies still require valid framing through the final declared RR.
    assert(Response::parse({packet.bytes, packet.size - 1}, packet.q, response) ==
           Match::malformed);
    assert(response.record_count() == 1);
}

void negatives_and_proofs() {
    Selection out;
    Packet nx("www.child.example", Type::a, 3);
    nx.soa("example", 120, 30);
    nx.soa("elsewhere", 1, 1);
    nx.soa("child.example", 50, 10);
    nx.soa("child.example", 60, 20);
    assert(nx.select(out) == SelectionStatus::okay && out.answer.kind == AnswerKind::nxdomain);
    assert(out.answer.negative_proof && out.answer.ttl == 10);
    Packet alias("www.example", Type::a, 3);
    alias.alias("www.example", "missing.other", 7);
    alias.soa("example", 1, 1);
    alias.soa("other", 50, 15);
    assert(alias.select(out) == SelectionStatus::okay && out.answer.aliases == 1);
    assert(out.answer.canonical == name("missing.other") && out.answer.negative_proof &&
           out.answer.ttl == 7);
    Packet nodata("www.example", Type::aaaa);
    nodata.a(0, "www.example");
    nodata.soa("example", 50, 20);
    assert(nodata.select(out) == SelectionStatus::okay && out.answer.kind == AnswerKind::nodata &&
           out.answer.ttl == 20);
    Packet unproved("www.example", Type::a, 3);
    unproved.soa("notexample", 100, 100);
    assert(unproved.select(out) == SelectionStatus::okay && !out.answer.negative_proof &&
           !out.answer.ttl);
    Packet empty("www.example");
    assert(empty.select(out) == SelectionStatus::okay && out.answer.kind == AnswerKind::nodata &&
           !out.answer.negative_proof);
    Packet follow("www.example");
    follow.alias("www.example", "elsewhere.other", 9);
    assert(follow.select(out) == SelectionStatus::okay && out.answer.kind == AnswerKind::followup);
    assert(out.answer.canonical == name("elsewhere.other") && out.path.visited.size() == 2 &&
           out.answer.ttl == 9);
    Packet zero("www.example");
    zero.a(0, "www.example", 1, 0x80000001);
    assert(zero.select(out) == SelectionStatus::okay && out.answer.ttl == 0);
    assert(name("example").encloses(name("a.example")) &&
           !name("example").encloses(name("notexample")));
    assert(name(".").encloses(name("a.example")) && !name("a.example").encloses(name("example")));
}

void hostile_and_capacity() {
    Selection unchanged;
    unchanged.answer.count = 17;
    Packet cycle("www.example");
    cycle.alias("www.example", "b.example");
    cycle.alias("b.example", "www.example");
    assert(cycle.select(unchanged) == SelectionStatus::invalid && unchanged.answer.count == 17);
    Packet conflict("www.example");
    conflict.alias("www.example", "a.example");
    conflict.alias("www.example", "b.example");
    assert(conflict.select(unchanged) == SelectionStatus::invalid && unchanged.answer.count == 17);
    Packet coexist("www.example");
    coexist.alias("www.example", "a.example");
    coexist.a(0, "www.example");
    assert(coexist.select(unchanged) == SelectionStatus::invalid);
    Packet contradiction("www.example", Type::a, 3);
    contradiction.a(0, "www.example");
    assert(contradiction.select(unchanged) == SelectionStatus::invalid);
    Packet referral("www.child.example");
    const auto ns = name("ns.example");
    referral.rr(1, "child.example", Type(2), 100, ns.data(), ns.size());
    referral.soa("example", 100, 100);
    assert(referral.select(unchanged) == SelectionStatus::referral && unchanged.answer.count == 17);
    Packet dname("www.example");
    dname.rr(0, "example", Type(39), 100, ns.data(), ns.size());
    assert(dname.select(unchanged) == SelectionStatus::unsupported);
    Packet same_dname("example");
    same_dname.rr(0, "example", Type(39), 100, ns.data(), ns.size());
    assert(same_dname.select(unchanged) == SelectionStatus::okay &&
           unchanged.answer.kind == AnswerKind::nodata);

    Packet capacity("www.example");
    for (unsigned i = 0; i < 33; ++i)
        capacity.a(0, "www.example", i);
    unchanged.answer.count = 17;
    SelectionPolicy bounded;
    bounded.addresses = 32;
    assert(capacity.select(unchanged, bounded) == SelectionStatus::capacity &&
           unchanged.answer.count == 17);
    Packet chain("n0.example");
    char from[32], to[32];
    for (unsigned i = 0; i < Answer::maximum_aliases; ++i) {
        snprintf(from, sizeof(from), "n%u.example", i);
        snprintf(to, sizeof(to), "n%u.example", i + 1);
        chain.alias(from, to);
    }
    chain.a(0, "n16.example");
    assert(chain.select(unchanged) == SelectionStatus::okay && unchanged.answer.aliases == 16);
    SelectionPolicy shorter;
    shorter.aliases = 15;
    assert(chain.select(unchanged, shorter) == SelectionStatus::capacity);
    shorter.aliases = 0;
    assert(chain.select(unchanged, shorter) == SelectionStatus::invalid);
}

Answer positive(const char* query, unsigned last = 1, unsigned ttl = 60) {
    Packet p(query);
    p.a(0, query, last, ttl);
    Selection result;
    assert(p.select(result) == SelectionStatus::okay);
    return result.answer;
}

void cache_expiry_and_views() {
    Cache cache(23);
    const ResolverView v{1, 2, 3}, changed{1, 2, 4}, foreign{1, 3, 3}, replaced{2, 2, 3};
    const auto a = positive("www.example", 7, 5);
    Answer result;
    result.count = 19;
    assert(cache.put(v, a, 100) && cache.entries() == 1);
    assert(!cache.get(changed, a.queried, a.type, 101, result) && result.count == 19);
    assert(!cache.get(foreign, a.queried, a.type, 101, result));
    assert(!cache.get(replaced, a.queried, a.type, 101, result));
    assert(cache.get(v, a.queried, a.type, 2000000100ull, result) && result.ttl == 3);
    assert(result.addresses[0][3] == 7);
    assert(!cache.get(v, a.queried, Type::aaaa, 2000000100ull, result));
    assert(!cache.get(v, a.queried, a.type, 5000000100ull, result) && !cache.entries());
    assert(cache.put(v, a, UINT64_MAX - 4));
    assert(cache.get(v, a.queried, a.type, UINT64_MAX - 2, result) && !result.ttl);
    assert(!cache.get(v, a.queried, a.type, UINT64_MAX - 1, result));
    assert(!cache.put({}, a, 0));
    cache.clear();
}

void negative_cache_and_policy() {
    Cache cache(23);
    const ResolverView v{1, 2, 3};
    Packet nx("www.example", Type::a, 3);
    nx.soa("example", 100, 30);
    Selection selected;
    assert(nx.select(selected) == SelectionStatus::okay);
    assert(cache.put(v, selected.answer, 0));
    Answer out;
    assert(cache.get(v, name("www.example"), Type::aaaa, 1, out) &&
           out.kind == AnswerKind::nxdomain && out.type == Type::aaaa);
    assert(!cache.get(v, name("www.example"), Type::soa, 1, out));
    auto a = positive("www.example");
    assert(cache.put(v, a, 2));
    assert(cache.get(v, a.queried, Type::a, 3, out) && out.kind == AnswerKind::positive);
    assert(!cache.get(v, a.queried, Type::aaaa, 3, out));
    Packet no("www.example", Type::aaaa);
    no.soa("example", 100, 30);
    assert(no.select(selected) == SelectionStatus::okay && cache.put(v, selected.answer, 4));
    assert(cache.get(v, a.queried, Type::a, 5, out) && out.kind == AnswerKind::positive);
    assert(cache.get(v, a.queried, Type::aaaa, 5, out) && out.kind == AnswerKind::nodata);
    Packet alias("alias.example", Type::a, 3);
    alias.alias("alias.example", "missing.other");
    alias.soa("other", 100, 30);
    assert(alias.select(selected) == SelectionStatus::okay && cache.put(v, selected.answer, 6));
    assert(!cache.get(v, name("alias.example"), Type::aaaa, 7, out));
    auto zero = a;
    zero.ttl = 0;
    assert(!cache.put(v, zero, 8) && !cache.get(v, a.queried, a.type, 9, out));
    CachePolicy policy;
    policy.entries = 2;
    policy.bytes = sizeof(Cache::Entry) * 2;
    policy.positive_ttl = 2;
    assert(cache.configure(policy) && cache.entries() <= 2);
    assert(cache.put(v, a, 100));
    assert(!cache.get(v, a.queried, a.type, 2000000100ull, out));
    policy.entries = 0;
    assert(cache.configure(policy) && cache.entries() == 0);
    assert(!cache.put(v, a, 10) && !cache.get(v, a.queried, a.type, 11, out));
    policy.reclaim_steps = 0;
    assert(!cache.configure(policy));
}

void cross_packet_aliases() {
    Continuation path;
    assert(path.begin(name("a.example"), Type::a, 100));
    Packet first("a.example");
    first.alias("a.example", "b.other", 5);
    Selection selected;
    assert(first.select(selected) == SelectionStatus::okay);
    Answer output;
    output.count = 19;
    assert(path.consume(selected, 100, output) == ContinuationStatus::followup &&
           output.count == 19);
    assert(path.next_name() == name("b.other"));
    Packet loop("b.other");
    loop.alias("b.other", "a.example", 50);
    assert(loop.select(selected) == SelectionStatus::okay);
    assert(path.consume(selected, 200, output) == ContinuationStatus::invalid &&
           output.count == 19);
    assert(path.next_name() == name("b.other"));
    Packet second("b.other");
    second.a(0, "b.other", 8, 60);
    assert(second.select(selected) == SelectionStatus::okay);
    assert(path.consume(selected, 2000000100ull, output) == ContinuationStatus::complete);
    assert(output.queried == name("a.example") && output.canonical == name("b.other"));
    assert(output.ttl == 3 && output.aliases == 1 && path.done());
    assert(path.consume(selected, 2000000100ull, output) == ContinuationStatus::invalid);

    Continuation zero;
    assert(zero.begin(name("a.example"), Type::a, 0));
    Packet no_cache("a.example");
    no_cache.alias("a.example", "b.other", 0);
    assert(no_cache.select(selected) == SelectionStatus::okay);
    assert(zero.consume(selected, 0, output) == ContinuationStatus::followup);
    assert(second.select(selected) == SelectionStatus::okay);
    assert(zero.consume(selected, 10, output) == ContinuationStatus::complete && output.ttl == 0);

    Continuation limited;
    assert(limited.begin(name("a.example"), Type::a, 0, 1));
    assert(first.select(selected) == SelectionStatus::okay);
    assert(limited.consume(selected, 0, output) == ContinuationStatus::followup);
    Packet more("b.other");
    more.alias("b.other", "c.other");
    assert(more.select(selected) == SelectionStatus::okay);
    assert(limited.consume(selected, 1, output) == ContinuationStatus::capacity);
    assert(limited.next_name() == name("b.other"));
}

void cold_expiry_reclaim() {
    Cache cache(91);
    const ResolverView v{1, 1, 1};
    CachePolicy policy;
    policy.entries = 1;
    policy.reclaim_steps = 8;
    assert(cache.configure(policy));
    assert(cache.put(v, positive("old.example", 1, 1), 0));
    assert(cache.put(v, positive("fresh.example", 2, 5), 2000000000ull));
    assert(cache.entries() == 1 && cache.statistics().expired == 1);
    auto invalid = positive("fresh.example");
    invalid.ttl = 0x80000000;
    assert(!cache.put(v, invalid, 2000000001ull) && !cache.entries());
}

void cache_growth_and_pressure() {
    Cache cache(2);
    const ResolverView v{1, 1, 1};
    assert(!cache.index_bytes());
    constexpr unsigned count = 160;
    for (unsigned i = 0; i < count; ++i) {
        char query[32];
        snprintf(query, sizeof(query), "n%u.example", i);
        assert(cache.put(v, positive(query, i), 0));
    }
    assert(cache.entries() == count && !cache.statistics().evicted);
    const auto index_bytes = cache.index_bytes();
    for (unsigned i = 0; i < count; ++i) {
        char query[32];
        snprintf(query, sizeof(query), "n%u.example", i);
        Answer found;
        assert(cache.get(v, name(query), Type::a, 1, found) && found.addresses[0][3] == i);
    }
    Answer retained;
    assert(cache.get(v, name("n0.example"), Type::a, 1, retained));
    CachePolicy policy;
    policy.entries = 4;
    assert(cache.configure(policy));
    assert(cache.statistics().evicted == count - 4 &&
           cache.charged_bytes() == 4 * sizeof(Cache::Entry) && cache.index_bytes() < index_bytes);
    Answer copy;
    assert(cache.get(v, name("n0.example"), Type::a, 1, copy));
    assert(!cache.get(v, name("n1.example"), Type::a, 1, copy));
    cache.clear();
    assert(!cache.entries() && !cache.index_bytes() && !cache.charged_bytes());
    assert(retained.addresses[0][3] == 0);
}

void large_address_set() {
    Packet packet("many.example");
    for (unsigned i = 0; i < 100; ++i) {
        packet.a(0, "many.example", i, 45);
        packet.a(0, "many.example", i, 40);
    }
    Selection selection;
    assert(packet.select(selection) == SelectionStatus::okay);
    auto& answer = selection.answer;
    assert(answer.count == 100 && answer.ttl == 40 && answer.addresses.backing_bytes());
    for (unsigned i = 0; i < answer.count; ++i)
        assert(answer.addresses[i][3] == i);
    auto snapshot = answer.addresses;
    const uint8_t extra[]{0, 0, 0, 210};
    assert(snapshot.append(extra, sizeof(extra)) && snapshot.size() == 101 &&
           answer.addresses.size() == 100);

    Cache cache(15);
    const ResolverView view{1, 1, 1};
    const auto charge = sizeof(Cache::Entry) + answer.addresses.backing_bytes();
    CachePolicy policy;
    policy.entries = 1;
    policy.bytes = charge - 1;
    assert(cache.configure(policy) && !cache.put(view, answer, 0));
    policy.bytes = charge;
    assert(cache.configure(policy) && cache.put(view, answer, 0));
    assert(cache.charged_bytes() == charge);
    Answer from_cache;
    assert(cache.get(view, answer.queried, answer.type, 0, from_cache));
    policy.bytes = charge - 1;
    assert(cache.configure(policy) && !cache.entries() && !cache.charged_bytes());
    assert(from_cache.addresses.size() == 100 && from_cache.addresses[99][3] == 99);
}
}

extern "C" int tunix_network_dns_answer_test() {
    positive_and_aliases();
    large_response();
    large_address_set();
    negatives_and_proofs();
    hostile_and_capacity();
    cache_expiry_and_views();
    negative_cache_and_policy();
    cold_expiry_reclaim();
    cache_growth_and_pressure();
    cross_packet_aliases();
    puts(
        "network DNS answers/cache: alias ownership, negative proofs, view isolation, TTL and eviction passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dns_answer_test();
}
#endif

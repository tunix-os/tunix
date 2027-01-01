// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "tests/support/network_dns_fixture.hpp"
#include "userspace/services/network/resolver/service.hpp"

namespace {
using namespace dns_test;
using Adapter = Service<Fixture>;

struct Setup {
    Fixture* f = fixture();
    Policy policy;
    Adapter* service;
    uint64_t request = 1;
    unsigned notifications{};

    Setup() {
        service = new (malloc(sizeof(Adapter))) Adapter(*f, policy);
        f->observer = service;
        f->observe_state = [](void* p, const socket::Message& m) {
            return static_cast<Adapter*>(p)->observe(m);
        };
    }

    ~Setup() {
        service->shutdown(1000000000);
        for (unsigned i = 0; i < 100 && !service->drained(); ++i)
            turn(1000000000);
        assert(service->drained());
        service->~Adapter();
        free(service);
        destroy(f);
    }

    void turn(uint64_t now = 1) {
        service->turn(now, [&](const socket::Message& m) {
            assert(m.state_endpoint && (m.readiness & POLLIN));
            ++notifications;
        });
    }

    socket::Message create(const char* text = "native.example", unsigned flags = 0,
                           unsigned type = 1) {
        socket::Message m;
        m.request.abi_version = socket::version;
        m.request.operation = socket::Operation::create;
        m.request.incarnation = 19;
        m.request.cookie = request;
        m.request.request = request++;
        tunix_resolve_query q{};
        q.version = TUNIX_RESOLVE_VERSION;
        q.size = sizeof(q);
        q.type = uint16_t(type);
        q.flags = uint16_t(flags);
        m.request.argument[0] = socket::resolver_kind(q);
        Name name;
        assert(Name::parse(text, strlen(text), name));
        q.name_bytes = name.size();
        memcpy(q.name, name.data(), name.size());
        memcpy(m.data, &q, sizeof(q));
        m.request.payload_bytes = sizeof(q);
        service->request(m, 1);
        return m;
    }

    socket::Message operation(const socket::Message& created, socket::Operation op, uint64_t a = 0,
                              uint64_t b = 0, uint64_t now = 1) {
        socket::Message m;
        m.request.abi_version = socket::version;
        m.request.operation = op;
        m.request.incarnation = 19;
        m.request.cookie = created.request.cookie;
        m.request.endpoint = created.reply.result;
        m.request.request = request++;
        m.request.argument[0] = a;
        m.request.argument[1] = b;
        service->request(m, now);
        return m;
    }

    socket::Message finish(const socket::Message& c, const socket::Message& offered,
                           bool commit = true, uint64_t now = 1) {
        return operation(c, commit ? socket::Operation::acknowledge : socket::Operation::cancel,
                         offered.request.request, offered.reply.token, now);
    }

    void upstream() {
        tunix_dns_config c;
        policy.snapshot(c);
        assert(c.count == 0 && Policy::valid(c));
        c.operation = 1;
        c.count = 1;
        c.servers[0] = {peer.address, peer.port, 0, peer.link, peer.generation};
        assert(!policy.replace(c));
        auto stale = c;
        stale.operation = 1;
        --stale.generation;
        assert(policy.replace(stale) == EAGAIN);
        c.operation = 1;
        c.servers[0].reserved = 1;
        assert(policy.replace(c) == EINVAL);
    }
};

void descriptor_growth() {
    Setup s;

    struct Handle {
        uint64_t cookie, id;
    } held[192]{};

    for (auto& h : held) {
        auto c = s.create();
        assert(!c.reply.error && c.reply.result && s.service->contains(c.reply.result));
        h = {c.request.cookie, c.reply.result};
        assert(!s.finish(c, c).reply.error);
    }
    // Retire out of insertion order across hash-table resize boundaries.
    for (unsigned turn = 0; turn < sizeof(held) / sizeof(*held); ++turn) {
        const auto& h = held[(turn * 29) % (sizeof(held) / sizeof(*held))];
        socket::Message c;
        c.request.cookie = h.cookie;
        c.reply.result = h.id;
        auto r = s.operation(c, socket::Operation::receive, sizeof(tunix_resolve_result), 1);
        assert(!r.reply.error && r.reply.outcome == socket::Outcome::offered);
        assert(!s.operation(c, socket::Operation::release).reply.error &&
               !s.service->contains(h.id));
        assert(s.finish(c, r).reply.error == EBADF);
    }
    const auto replacement = s.create();
    assert(!replacement.reply.error && replacement.reply.result != held[0].id);
    assert(!s.finish(replacement, replacement, false).reply.error);
    assert(s.service->drained());
}

void lifecycle() {
    Setup s;
    auto c = s.create();
    assert(!c.reply.error && c.reply.token && c.reply.result);
    auto query = *reinterpret_cast<const tunix_resolve_query*>(c.data);
    const auto bucket = Adapter::placement(query, 123);
    query.name[1] = 'N';
    query.type = TU_RESOLVE_AAAA;
    assert(Adapter::placement(query, 123) == bucket); // Canonical identity, independent type.

    s.turn();
    assert(!s.f->sends); // CREATE is not submission.
    assert(!s.finish(c, c).reply.error);
    auto small = s.operation(c, socket::Operation::receive, 1, 1);
    assert(small.reply.error == EINVAL);
    auto read = s.operation(c, socket::Operation::receive, sizeof(tunix_resolve_result), 1);
    assert(!read.reply.error && read.reply.outcome == socket::Outcome::offered);
    tunix_resolve_result r;
    memcpy(&r, read.data + sizeof(socket::Datagram), sizeof(r));
    assert(r.status == TU_RESOLVE_UNAVAILABLE && r.version == 1 && r.size == sizeof(r));
    assert(!s.finish(c, read, false).reply.error); // Failed copyout retains exact bytes.
    auto again = s.operation(c, socket::Operation::receive, sizeof(r), 1);
    assert(!memcmp(read.data, again.data, again.reply.payload_bytes));
    assert(!s.finish(c, again).reply.error);
    assert(!s.finish(c, again).reply.error); // Idempotent terminal decision.
    assert(s.finish(c, again, false).reply.error == EINVAL);
    auto eof = s.operation(c, socket::Operation::receive, sizeof(r), 1);
    assert(!eof.reply.error && !eof.reply.payload_bytes && !eof.reply.result);
    assert(!s.operation(c, socket::Operation::release).reply.error);
    auto cancelled = s.create();
    assert(!s.finish(cancelled, cancelled, false).reply.error);
    assert(!s.service->contains(cancelled.reply.result));
}

void answer_and_cancel() {
    Setup s;
    s.upstream();
    auto a = s.create(), b = s.create();
    assert(!a.reply.error && !b.reply.error);
    assert(!s.finish(a, a).reply.error && !s.finish(b, b).reply.error);
    for (unsigned i = 0; i < 4; ++i)
        s.turn();
    assert(s.f->sends == 1 && s.f->atomic_sends); // Two live request FDs coalesce on this owner.
    assert(!s.operation(a, socket::Operation::release).reply.error);
    uint8_t response[1024];
    const auto size = s.f->output_size;
    memcpy(response, s.f->output, size);
    response[2] = 0x81;
    response[3] = 0x80;
    write16(response + 6, 1);
    write16(response + 10, 0);
    // Drop query OPT and append one answer after the original question.
    size_t at = 12;
    Name q;
    assert(Name::decode(response, size, at, q));
    at += 4;
    response[at++] = 0xc0;
    response[at++] = 12;
    write16(response + at, 1);
    at += 2;
    write16(response + at, 1);
    at += 2;
    internet::write32(response + at, 30);
    at += 4;
    write16(response + at, 4);
    at += 2;
    response[at++] = 10;
    response[at++] = 0;
    response[at++] = 0;
    response[at++] = 42;
    s.f->udp_input({response, at});
    for (unsigned i = 0; i < 8; ++i)
        s.turn();
    assert(s.notifications);
    auto read = s.operation(b, socket::Operation::receive, sizeof(tunix_resolve_result), 1);
    assert(!read.reply.error);
    tunix_resolve_result r;
    memcpy(&r, read.data + sizeof(socket::Datagram), sizeof(r));
    assert(r.status == TU_RESOLVE_SUCCESS && r.kind == TU_RESOLVE_POSITIVE &&
           r.addresses_count == 1 && r.addresses[0][3] == 42);
    assert(!s.finish(b, read).reply.error);
    assert(!s.operation(b, socket::Operation::release).reply.error);
}

void admission_and_deadline() {
    Setup s;
    auto root = s.create(".");
    assert(!root.reply.error);
    assert(!s.finish(root, root, false).reply.error);
    auto malformed = s.create();
    assert(!s.finish(malformed, malformed, false).reply.error);
    malformed.request.cookie = malformed.request.request = 999;
    auto& query = *reinterpret_cast<tunix_resolve_query*>(malformed.data);
    query.name_bytes = 2;
    query.name[0] = 0xc0;
    query.name[1] = 0;
    s.service->request(malformed, 1);
    assert(malformed.reply.error == EINVAL);
    query.name_bytes = 2;
    query.name[0] = 1;
    query.name[1] = 0;
    s.service->request(malformed, 1); // Label data zero is not a terminating root.
    assert(malformed.reply.error == EINVAL);
    s.upstream();
    tunix_dns_config c;
    s.policy.snapshot(c);
    c.operation = 1;
    c.groups = 0;
    assert(!s.policy.replace(c));
    auto disabled = s.create();
    assert(!s.finish(disabled, disabled).reply.error);
    auto read = s.operation(disabled, socket::Operation::receive, sizeof(tunix_resolve_result), 1);
    tunix_resolve_result r;
    memcpy(&r, read.data + sizeof(socket::Datagram), sizeof(r));
    assert(!read.reply.error && r.status == TU_RESOLVE_RESOURCE && !s.f->sends);
    assert(!s.operation(disabled, socket::Operation::release).reply.error);
    c.operation = 1;
    c.groups = 8;
    assert(!s.policy.replace(c));
    auto timeout = s.create();
    assert(!s.finish(timeout, timeout, false).reply.error);
    timeout.request.cookie = timeout.request.request = 1000;
    auto& q = *reinterpret_cast<tunix_resolve_query*>(timeout.data);
    q.deadline_ns = 2;
    s.service->request(timeout, 1);
    assert(!timeout.reply.error);
    assert(!s.finish(timeout, timeout, true, 2).reply.error);
    read = s.operation(timeout, socket::Operation::receive, sizeof(r), 1, 2);
    memcpy(&r, read.data + sizeof(socket::Datagram), sizeof(r));
    assert(!read.reply.error && r.status == TU_RESOLVE_TIMEOUT && !s.f->sends);
    assert(!s.operation(timeout, socket::Operation::release, 0, 0, 2).reply.error);
}

void route(tunix_dns_config& c, unsigned index, const char* text, uint64_t mask,
           bool search = false) {
    Name n;
    assert(Name::parse(text, strlen(text), n));
    auto& d = c.domains[index];
    d = {};
    d.name_bytes = n.size();
    d.servers = mask;
    d.flags = search ? TUNIX_DNS_DOMAIN_SEARCH : 0;
    memcpy(d.name, n.data(), n.size());
    if (c.domain_count <= index)
        c.domain_count = index + 1;
}

void answer(Setup& s, bool positive) {
    uint8_t response[1024];
    const auto size = s.f->output_size;
    memcpy(response, s.f->output, size);
    response[2] = 0x81;
    response[3] = 0x80;
    write16(response + 6, positive ? 1 : 0);
    write16(response + 8, 0);
    write16(response + 10, 0);
    size_t at = 12;
    Name n;
    assert(Name::decode(response, size, at, n));
    at += 4;
    if (positive) {
        const uint8_t rr[]{0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, 10, 0, 0, 42};
        memcpy(response + at, rr, sizeof(rr));
        at += sizeof(rr);
    }
    s.f->udp_input({response, at});
}

Name question(const Setup& s) {
    size_t at = 12;
    Name n;
    assert(Name::decode(s.f->output, s.f->output_size, at, n));
    return n;
}

Name named(const char* text) {
    Name n;
    assert(Name::parse(text, strlen(text), n));
    return n;
}

void learned_policy() {
    Policy policy;
    tunix_dns_config config{};
    Policy::View view;
    configuration::SharedArray<Server> learned, selected;
    const Server peer{0x0a000202, 53, 2, 5, 0x0a00020f};
    assert(learned.replace(&peer, 1));
    policy.replace_learned(learned);
    policy.snapshot(config);
    policy.effective(view);
    bool scoped;
    assert(!config.count && view.generation != config.generation);
    assert(view.select(named("public.example"), selected, scoped) && !scoped &&
           selected.size() == 1 && selected[0] == peer);

    config.operation = 1;
    config.servers[0] = {0x0a000205, 53, 0, 3, 7};
    config.count = 1;
    route(config, 0, "corp.example", 1, false);
    assert(!policy.replace(config));
    policy.effective(view);
    assert(view.select(named("service.corp.example"), selected, scoped) && scoped &&
           selected.size() == 1 && selected[0].address == 0x0a000205 &&
           !selected[0].learned_source);
    assert(view.select(named("public.example"), selected, scoped) && !scoped &&
           selected.size() == 1 && selected[0] == peer);

    config.operation = 1;
    route(config, 1, ".", 0, false);
    assert(!policy.replace(config));
    policy.effective(view);
    assert(view.select(named("public.example"), selected, scoped) && scoped && !selected.size());

    config.operation = 1;
    config.domains[0] = config.domains[1] = {};
    config.domain_count = 0;
    assert(!policy.replace(config));
    policy.effective(view);
    assert(view.select(named("public.example"), selected, scoped) && !scoped &&
           selected.size() == 1 && selected[0].address == 0x0a000205);
}

void domain_validation() {
    Setup s;
    tunix_dns_config c;
    s.policy.snapshot(c);
    c.count = 2;
    c.servers[0] = {peer.address, peer.port, 0, 2, 3};
    c.servers[1] = {0x7f000003, 53, 0, 2, 3};
    route(c, 0, "corp.example", 1);
    route(c, 1, "dept.corp.example", 2);
    assert(Policy::valid(c));
    c.operation = 1;
    assert(!s.policy.replace(c));
    auto select = [&](const char* name) {
        Policy::View view;
        s.policy.effective(view);
        configuration::SharedArray<Server> servers;
        bool scoped;
        assert(view.select(named(name), servers, scoped));
        assert(servers.size() <= 1);
        return servers.size() ? servers[0].address : 0u;
    };
    assert(select("db.corp.example") == c.servers[0].address);
    assert(select("db.dept.corp.example") == c.servers[1].address);
    assert(!select("external.example")); // Both are dedicated pools.
    route(c, 2, ".", 2);
    c.operation = 1;
    assert(!s.policy.replace(c));
    assert(select("external.example") == c.servers[1].address);
    auto bad = c;
    bad.domains[0].servers = 4;
    assert(!Policy::valid(bad));
    bad = c;
    bad.domains[0].flags = 2;
    assert(!Policy::valid(bad));
    bad = c;
    bad.ndots = 16;
    assert(!Policy::valid(bad));
    bad = c;
    route(bad, 2, "CORP.EXAMPLE", 2);
    assert(!Policy::valid(bad));
    bad = c;
    bad.domains[0].name[0] = 0xc0;
    assert(!Policy::valid(bad));
    bad = c;
    bad.domains[3].name[0] = 1;
    assert(!Policy::valid(bad));
    for (unsigned i = 0; i < 7; ++i) {
        char name[]{char('a' + i), '.', 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0};
        route(c, i, name, 1, true);
    }
    assert(!Policy::valid(c));
}

void scoped_failure() {
    Setup s;
    tunix_dns_config c;
    s.policy.snapshot(c);
    c.operation = 1;
    c.count = 2;
    c.rounds = 1;
    c.servers[0] = {0x7f000003, 53, 0, 2, 3};
    c.servers[1] = {peer.address, peer.port, 0, 2, 3};
    route(c, 0, "corp.example", 2);
    assert(!s.policy.replace(c));
    s.f->admitted = false;
    auto req = s.create("db.corp.example");
    assert(!s.finish(req, req).reply.error);
    for (unsigned i = 0; i < 16; ++i)
        s.turn(1 + i * 10000000);
    assert(s.f->admissions == 1 && s.f->last_admission == peer.address && !s.f->sends);
    auto read =
        s.operation(req, socket::Operation::receive, sizeof(tunix_resolve_result), 1, 160000001);
    tunix_resolve_result r;
    memcpy(&r, read.data + sizeof(socket::Datagram), sizeof(r));
    assert(!read.reply.error && r.status == TU_RESOLVE_FAILURE);
    assert(!s.operation(req, socket::Operation::release).reply.error);
    // Explicitly empty routes do not turn into general fallback either.
    c.operation = 1;
    c.domains[0].servers = 0;
    assert(!s.policy.replace(c));
    auto blocked = s.create("db.corp.example");
    assert(!s.finish(blocked, blocked).reply.error);
    read = s.operation(blocked, socket::Operation::receive, sizeof(r), 1);
    memcpy(&r, read.data + sizeof(socket::Datagram), sizeof(r));
    assert(!read.reply.error && r.status == TU_RESOLVE_UNAVAILABLE && s.f->admissions == 1);
}

void search_scope(bool expire) {
    Setup s;
    tunix_dns_config c;
    s.policy.snapshot(c);
    c.operation = 1;
    c.count = 2;
    c.servers[0] = {peer.address, peer.port, 0, 2, 3};
    c.servers[1] = {0x7f000003, 53, 0, 2, 3};
    c.timeout_ns = 100000000;
    c.retry_ns = 80000000;
    c.retry_cap_ns = 80000000;
    c.backpressure_ns = 1000000;
    route(c, 0, "corp.example", 1, true);
    route(c, 1, "lab.example", 1, true);
    assert(!s.policy.replace(c));
    auto req = s.create("host", TUNIX_RESOLVE_SEARCH);
    assert(!s.finish(req, req).reply.error);
    for (unsigned i = 0; i < 4; ++i)
        s.turn();
    assert(question(s) == named("host.corp.example"));
    // Replacing current policy cannot redirect an already enrolled search.
    c.operation = 1;
    c.domains[1].servers = 0;
    assert(!s.policy.replace(c));
    answer(s, false);
    for (unsigned i = 0; i < 8; ++i)
        s.turn(60000000);
    assert(question(s) == named("host.lab.example") && s.f->sends == 2);
    answer(s, expire); // Negative in ordinary case; positive after expiry in deadline case.
    const auto now = expire ? 110000000ull : 70000000ull;
    for (unsigned i = 0; i < 8; ++i)
        s.turn(now);
    auto read = s.operation(req, socket::Operation::receive, sizeof(tunix_resolve_result), 1, now);
    tunix_resolve_result r;
    memcpy(&r, read.data + sizeof(socket::Datagram), sizeof(r));
    assert(!read.reply.error && r.status == (expire ? TU_RESOLVE_TIMEOUT : TU_RESOLVE_SUCCESS));
    assert(expire || r.kind == TU_RESOLVE_NODATA);
    assert(s.f->admissions == 2 &&
           s.f->last_admission == peer.address); // No general absolute tail.
}

void route_cache_epoch() {
    Setup s;
    s.upstream();
    auto req = s.create();
    assert(!s.finish(req, req).reply.error);
    for (unsigned i = 0; i < 4; ++i)
        s.turn();
    answer(s, true);
    for (unsigned i = 0; i < 8; ++i)
        s.turn();
    auto cached = s.create();
    assert(!s.finish(cached, cached).reply.error);
    for (unsigned i = 0; i < 8; ++i)
        s.turn();
    assert(s.f->sends == 1);
    s.service->route_changed();
    auto fresh = s.create();
    assert(!s.finish(fresh, fresh).reply.error);
    for (unsigned i = 0; i < 4; ++i)
        s.turn();
    assert(s.f->sends == 2);
}

void respond_leg(Setup& s, unsigned index, bool positive, const char* alias = nullptr) {
    const auto& sent = s.f->sent[index];
    assert(sent.size);
    uint8_t response[1024];
    memcpy(response, sent.bytes, sent.size);
    response[2] = 0x81;
    response[3] = 0x80;
    write16(response + 6, positive ? (alias ? 2 : 1) : 0);
    write16(response + 8, 0);
    write16(response + 10, 0);
    size_t at = 12;
    Name n;
    assert(Name::decode(response, sent.size, at, n));
    const auto type = read16(response + at);
    at += 4;
    if (positive) {
        unsigned owner = 12;
        if (alias) {
            const auto target = named(alias);
            response[at++] = 0xc0;
            response[at++] = 12;
            write16(response + at, uint16_t(Type::cname));
            write16(response + at + 2, 1);
            internet::write32(response + at + 4, 30);
            write16(response + at + 8, target.size());
            at += 10;
            owner = at;
            memcpy(response + at, target.data(), target.size());
            at += target.size();
        }
        response[at++] = 0xc0 | (owner >> 8);
        response[at++] = owner & 0xff;
        write16(response + at, type);
        at += 2;
        write16(response + at, 1);
        at += 2;
        internet::write32(response + at, 30);
        at += 4;
        const unsigned length = type == 28 ? 16 : 4;
        write16(response + at, length);
        at += 2;
        memset(response + at, 0, length);
        if (type == 28) {
            response[at] = 0x20;
            response[at + 1] = 1;
        } else
            response[at] = 10;
        response[at + length - 1] = 42;
        at += length;
    }
    s.f->udp_input({response, at}, peer.address, peer.port, sent.endpoint, sent.port);
}

void coupled_search(bool first_positive) {
    Setup s;
    tunix_dns_config c;
    s.policy.snapshot(c);
    c.operation = 1;
    c.count = 1;
    c.servers[0] = {peer.address, peer.port, 0, 2, 3};
    route(c, 0, "corp.example", 1, true);
    route(c, 1, "lab.example", 1, true);
    assert(!s.policy.replace(c));
    auto req = s.create("host", TUNIX_RESOLVE_SEARCH, TU_RESOLVE_ADDRESSES);
    assert(!req.reply.error && !s.finish(req, req).reply.error);
    for (unsigned i = 0; i < 8; ++i)
        s.turn();
    assert(s.f->sends == 2);
    respond_leg(s, 0, first_positive);
    respond_leg(s, 1, false);
    for (unsigned i = 0; i < 12; ++i)
        s.turn();
    if (!first_positive) {
        assert(s.f->sends == 4);
        respond_leg(s, 2, true);
        respond_leg(s, 3, true);
        for (unsigned i = 0; i < 12; ++i)
            s.turn();
    } else
        assert(s.f->sends == 2); // Positive AAAA prevents A from searching another host.
    auto read =
        s.operation(req, socket::Operation::receive, sizeof(tunix_resolve_addresses_result), 1);
    tunix_resolve_addresses_result r{};
    memcpy(&r, read.data + sizeof(socket::Datagram), sizeof(r));
    assert(!read.reply.error && r.status == TU_RESOLVE_SUCCESS && r.kind == TU_RESOLVE_POSITIVE);
    assert(r.count == (first_positive ? 1u : 2u) && r.ipv6 == 1);
    Name queried;
    size_t at = 0;
    assert(Name::decode(r.queried, r.queried_bytes, at, queried));
    assert(queried == named(first_positive ? "host.corp.example" : "host.lab.example"));
    assert(!s.finish(req, read, false).reply.error);
    auto retry = s.operation(req, socket::Operation::receive, sizeof(r), 1);
    assert(!retry.reply.error && !memcmp(read.data, retry.data, read.reply.payload_bytes));
    assert(!s.finish(req, retry).reply.error);
}

void coupled_aliases(bool same) {
    Setup s;
    s.upstream();
    auto req = s.create("host", 0, TU_RESOLVE_ADDRESSES);
    assert(!req.reply.error && !s.finish(req, req).reply.error);
    for (unsigned i = 0; i < 8; ++i)
        s.turn();
    assert(s.f->sends == 2);
    respond_leg(s, 0, true, "v6.example");
    respond_leg(s, 1, true, same ? "v6.example" : "v4.example");
    for (unsigned i = 0; i < 12; ++i)
        s.turn();
    tunix_resolve_addresses_result result{};
    auto read = s.operation(req, socket::Operation::receive, sizeof(result), 1);
    assert(!read.reply.error);
    memcpy(&result, read.data + sizeof(socket::Datagram), sizeof(result));
    assert(result.status == TU_RESOLVE_SUCCESS && result.kind == TU_RESOLVE_POSITIVE);
    assert(result.count == 2 && result.ipv6 == 1);
    assert(result.addresses[0][15] == 42 && result.addresses[1][3] == 42);
    Name canonical;
    size_t at = 0;
    assert(Name::decode(result.canonical, result.canonical_bytes, at, canonical));
    assert(canonical == named(same ? "v6.example" : "host"));
    assert(!s.finish(req, read).reply.error);
}

void dual_policy() {
    Policy policy;
    tunix_dns_config6 six{};
    policy.snapshot6(six);
    assert(six.version == 2 && six.size == sizeof(six));
    six.policy.operation = 1;
    six.policy.count = 1;
    six.families[0] = 10;
    six.addresses6[0][0] = 0xfe;
    six.addresses6[0][1] = 0x80;
    six.addresses6[0][15] = 53;
    six.policy.servers[0] = {0, 53, 0, 2, 9};
    assert(!policy.replace6(six) && policy.has_ipv6());
    Policy::View view;
    configuration::SharedArray<Server> selected;
    bool scoped;
    policy.effective(view);
    assert(view.select(named("default.example"), selected, scoped) && !scoped &&
           selected.size() == 1 && selected[0].ipv6 && selected[0].valid() &&
           selected[0].link == 2);
    six.policy.operation = 1;
    six.policy.servers[0].interface_id = six.policy.servers[0].attachment = 0;
    assert(policy.replace6(six) == EINVAL); // Link-local DNS requires an attachment.

    tunix_dns_config config;
    policy.snapshot(config);
    config.operation = 1;
    config.servers[0] = {0x09090909, 53, 0, 0, 0};
    config.domain_count = 1;
    const auto corp = named("corp.example");
    config.domains[0].servers = 1;
    config.domains[0].name_bytes = corp.size();
    memcpy(config.domains[0].name, corp.data(), corp.size());
    assert(!policy.replace(config) && !policy.has_ipv6());
    Server endpoints[19]{};
    for (unsigned i = 0; i < 19; ++i) {
        endpoints[i].ipv6 = true;
        endpoints[i].address6.bytes[0] = 0xfd;
        endpoints[i].address6.bytes[15] = i + 1;
        endpoints[i].link = i < 11 ? 2 : 3;
        endpoints[i].generation = 9;
    }
    Policy::LearnedSuffix names[]{
        {2, 9, named("nested.corp.example")}, {2, 9, named("lab.example")},
        {2, 9, named("a.example")},           {2, 9, named("b.example")},
        {2, 9, named("c.example")},           {2, 9, named("d.example")},
        {2, 9, named("e.example")},           {3, 9, named("sub.lab.example")},
        {3, 9, named("lab.example")},         {4, 9, named("detached.example")},
    };
    configuration::SharedArray<Server> learned;
    configuration::SharedArray<Policy::LearnedSuffix> suffixes;
    assert(learned.replace(endpoints, 19) && suffixes.replace(names, 10));
    policy.replace_learned6(learned, suffixes);
    policy.effective(view);
    assert(view.select(named("host.nested.corp.example"), selected, scoped) && scoped &&
           selected.size() == 1 && selected[0].address == 0x09090909);
    assert(view.select(named("host.lab.example"), selected, scoped) && scoped &&
           selected.size() == 19 && selected[18].link == 3);
    assert(view.select(named("host.sub.lab.example"), selected, scoped) && scoped &&
           selected.size() == 8 && selected[0].link == 3);
    assert(view.select(named("host.e.example"), selected, scoped) && scoped &&
           selected.size() == 11 && selected[10].link == 2);
    assert(view.select(named("host.detached.example"), selected, scoped) && !scoped &&
           selected.size() == 19);
    configuration::Buffer<Name> searches;
    assert(view.searches(searches) && searches.count == 9);
    const auto old_revision = view.generation;
    policy.replace_learned6(learned, suffixes);
    assert(policy.revision() == old_revision); // Repeat advertisements keep live work/cache.
    policy.mark_learned6_unavailable();
    policy.effective(view);
    assert(view.select(named("host.lab.example"), selected, scoped) && scoped && !selected.size());
    assert(view.select(named("host.corp.example"), selected, scoped) && scoped &&
           selected.size() == 1 && selected[0].address == 0x09090909);
    policy.replace_learned6(learned, suffixes);
    policy.effective(view);
    policy.replace_learned6({}, {});
    assert(policy.revision() != old_revision);
    assert(view.select(named("host.lab.example"), selected, scoped) && selected.size() == 19);
    policy.effective(view);
    assert(view.select(named("host.lab.example"), selected, scoped) && !scoped && !selected.size());
}

}

extern "C" int tunix_network_dns_service_test() {
    descriptor_growth();
    lifecycle();
    answer_and_cancel();
    admission_and_deadline();
    domain_validation();
    learned_policy();
    dual_policy();
    scoped_failure();
    search_scope(false);
    search_scope(true);
    route_cache_epoch();
    coupled_search(true);
    coupled_search(false);
    coupled_aliases(true);
    coupled_aliases(false);
    puts("network DNS service: descriptor offers, policy and native transport passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dns_service_test();
}
#endif

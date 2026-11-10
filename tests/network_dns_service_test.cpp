#include "tests/support/network_dns_fixture.hpp"
#include "userspace/services/network/resolver/service.hpp"

namespace {
using namespace dns_test;
using Adapter = Service<Fixture, 4>;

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

    socket::Message create(const char* text = "native.example") {
        socket::Message m;
        m.request.abi_version = socket::version;
        m.request.operation = socket::Operation::create;
        m.request.incarnation = 19;
        m.request.cookie = request;
        m.request.request = request++;
        m.request.argument[0] = 3;
        tunix_resolve_query q{};
        q.version = TUNIX_RESOLVE_VERSION;
        q.size = sizeof(q);
        q.type = 1;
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

}

extern "C" int tunix_network_dns_service_test() {
    lifecycle();
    answer_and_cancel();
    admission_and_deadline();
    puts("network DNS service: descriptor offers, policy and native transport passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dns_service_test();
}
#endif

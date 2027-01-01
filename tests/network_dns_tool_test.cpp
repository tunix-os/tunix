// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/tools/network_dns.cpp"
#include "userspace/services/network/resolver/policy.hpp"
#include <string>
#include <assert.h>
#include <fcntl.h>

namespace {
unsigned writes;
int retained;
network::resolver::Policy provider;
Policy current;
}

extern "C" int tunix_network_management_open(unsigned) {
    retained = open("/dev/null", O_RDONLY);
    return retained;
}

extern "C" int tunix_network_management(int fd, tunix_net_message* m) {
    assert(fd == retained);
    if (m->operation == TU_NET_SNAPSHOT) {
        m->count = 1;
        m->records[0] = {};
        m->records[0].kind = TU_NET_LINK;
        m->records[0].interface_id = 2;
        m->records[0].attachment = 7;
        strcpy(m->records[0].name, "wan0");
        return 0;
    }
    assert(m->operation == TU_NET_RESOLVER_DUMP);
    if (const auto error = provider.dump(*m)) {
        errno = error;
        return -1;
    }
    return 0;
}

extern "C" int tunix_shm_create(size_t bytes, int flags) {
    assert(flags == O_CLOEXEC);
    const int fd = memfd_create("tunix-dns-policy", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    assert(fd >= 0 && !ftruncate(fd, bytes));
    return fd;
}

extern "C" int tunix_shm_add_seals(int fd, unsigned seals) {
    assert(seals == TU_SHM_SEAL_WRITE);
    return fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE);
}

extern "C" int tunix_network_replace_vector(int fd, const tunix_net_vector* request) {
    assert(fd == retained && request->kind == TU_NET_VECTOR_DNS && request->count);
    assert(fcntl(request->records_fd, F_GET_SEALS) & F_SEAL_WRITE);
    void* mapped = mmap(nullptr, request->count, PROT_READ, MAP_SHARED, request->records_fd, 0);
    assert(mapped != MAP_FAILED);
    const auto error = provider.replace_static(
        mapped, request->count, request->generation, [](const network::resolver::Server& server) {
            return !server.link || (server.link == 2 && server.generation == 7);
        });
    assert(!munmap(mapped, request->count));
    if (error) {
        errno = error;
        return -1;
    }
    ++writes;
    return 0;
}

int main() {
    char path[] = "/tmp/tunix-dns-tool-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    auto exercise = [&](const char* text, bool good, bool compat = false) {
        auto* f = fopen(path, "w");
        assert(f);
        fputs(text, f);
        fclose(f);
        char command[] = "dns", load[] = "load", import[] = "import-resolv";
        char* args[]{command, compat ? import : load, path};
        const auto before = writes;
        assert((network_dns_main(3, args) == 0) == good);
        assert(writes == before + (good ? 1 : 0));
        const int query = tunix_network_management_open(TUNIX_NET_INSPECT);
        assert(query >= 0 && snapshot(query, current) && !close(query));
    };
    exercise("nameserver 192.0.2.1:5353\noption timeout_ns 10000000000\n", true);
    assert(current.upstreams.count == 1 && current.upstreams[0].scope.address == 0xc0000201 &&
           current.upstreams[0].scope.port == 5353 && current.options.timeout_ns == 10000000000);
    exercise("nameserver 192.0.2.1\nunknown 1\n", false);
    exercise("option unknown 1\n", false);
    exercise("option timeout_ns -1\n", false);
    exercise("nameserver 192.0.2.1\nsearch local.test\n", false, true);
    exercise("nameserver 192.0.2.1\n", true, true);
    exercise("option timeout_ns 1\n", false, true);
    exercise(
        "nameserver 192.0.2.1 dev wan0\nsearch corp.example 0\nroute blocked.example\noption ndots 2\n",
        true);
    assert(current.upstreams[0].scope.interface_id == 2 &&
           current.upstreams[0].scope.attachment == 7 && current.routes.count == 2 &&
           current.routes[0].flags == TUNIX_DNS_DOMAIN_SEARCH &&
           current.routes[0].member_count == 1 && current.members[0] == 0 &&
           current.routes[1].member_count == 0 && current.options.ndots == 2);
    exercise("nameserver 192.0.2.1 dev missing\n", false);
    exercise("nameserver 192.0.2.1\nsearch corp.example 0\n", false, true);
    exercise(
        "nameserver [2001:db8::53]:5353\nnameserver fe80::53 dev wan0\nnameserver 192.0.2.1\nsearch corp.example 0 1\n",
        true);
    assert(
        current.upstreams.count == 3 && current.upstreams[0].family == AF_INET6 &&
        current.upstreams[1].family == AF_INET6 && current.upstreams[2].family == AF_INET &&
        current.upstreams[0].scope.port == 5353 && current.upstreams[1].scope.interface_id == 2 &&
        current.upstreams[1].scope.attachment == 7 && current.upstreams[0].address6[15] == 0x53 &&
        current.routes[0].member_count == 2 && current.members[1] == 1);
    exercise("nameserver [fe80::53%wan0]:5353\n", true);
    assert(current.upstreams[0].scope.interface_id == 2 &&
           current.upstreams[0].scope.attachment == 7);
    exercise("nameserver fe80::53%2\n", true);
    exercise("nameserver fe80::53%0\n", false);
    exercise("nameserver fe80::53%missing\n", false);
    exercise("nameserver 192.0.2.1%wan0\n", false);
    exercise("nameserver [2001:db8::53]:0\n", false);
    exercise("nameserver [2001:db8::53\n", false);
    exercise("nameserver 2001:db8::53\n", true, true);
    std::string wide;
    for (unsigned i = 0; i < 72; ++i)
        wide += "nameserver 192.0.2." + std::to_string(i + 1) + "\n";
    wide += "search wide.example";
    for (unsigned i = 0; i < 72; ++i)
        wide += " " + std::to_string(i);
    wide += "\n";
    for (unsigned i = 0; i < 22; ++i)
        wide += "search s" + std::to_string(i) + ".example 70\n";
    // An ignored comment may exceed the old file and line buffers.
    wide += "#" + std::string(66000, ' ') + "\n";
    exercise(wide.c_str(), true);
    assert(current.upstreams.count == 72 && current.routes.count == 23 &&
           current.members.count == 94 && current.members[71] == 71);
    tunix_dns_config6 legacy{};
    assert(provider.snapshot6(legacy) == E2BIG);
    network::resolver::Policy::View view;
    provider.effective(view);
    network::resolver::Name requested;
    assert(network::resolver::Name::parse("test.wide.example", 17, requested));
    network::configuration::SharedArray<network::resolver::Server> selected;
    bool scoped;
    assert(view.select(requested, selected, scoped) && scoped && selected.size() == 72 &&
           selected[71].address == 0xc0000248);
    exercise("nameserver 192.0.2.1\nsearch bad.example 70\n", false);
    assert(current.upstreams.count == 72);
    exercise("# empty policy\n", true);
    assert(!current.upstreams.count);
#if TUNIX_DNS_SECURITY
    // URL bytes have independent pagination. A complete snapshot must
    // round trip without changing the server ordinal or the TLS name.
    const std::string url = "https://resolver.example/" + std::string(4096, 'q');
    exercise(("doh 192.0.2.1 " + url +
              "\ndoh [2001:db8::53]:8443 https://v6.example/dns-query\n"
              "dnssec validate\n")
                 .c_str(),
             true);
    assert(current.upstreams.count == 2 && current.options.dnssec == TU_DNSSEC_VALIDATE);
    assert(current.upstreams[0].scope.port == 443 && current.upstreams[1].scope.port == 8443);
    assert(current.upstreams[0].https_bytes == url.size() + 1);
    assert(!memcmp(current.urls.entries, url.c_str(), url.size() + 1));
    assert(!strcmp(reinterpret_cast<char*>(current.urls.entries) + url.size() + 1,
                   "https://v6.example/dns-query"));
    assert(provider.snapshot6(legacy) == EOPNOTSUPP);

    // The broker supplies the helper identity. The provider must check
    // the complete numeric endpoint against the current static policy.
    network::socket::Message request{};
    auto allowed = [&](const auto& address) {
        request.request.payload_bytes = sizeof(address);
        memcpy(request.data, &address, sizeof(address));
        return provider.permits_https(request);
    };
    network::socket::Address peer{{192, 0, 2, 1}, {1, 187}, {}};
    assert(allowed(peer));
    ++peer.port[1];
    assert(!allowed(peer));
    network::socket::Address6 peer6{};
    memcpy(peer6.address, current.upstreams[1].address6, 16);
    network::resolver::write16(peer6.port, 8443);
    assert(allowed(peer6));
    peer6.scope = 7;
    assert(!allowed(peer6));

    exercise("nameserver 192.0.2.1\ndoh 192.0.2.2 https://dns.example/q\n", false);
    exercise("doh 192.0.2.1 https://a.example/q\nnameserver 192.0.2.2\nroute lan 0 1\n", false);
    exercise("dnssec require\noption udp_payload 0\n", false);
    exercise("doh 192.0.2.1 http://resolver.example/q\n", false);
    exercise("doh 192.0.2.1 https://user@resolver.example/q\n", false);
    exercise("doh 192.0.2.1 https://resolver.example:443/q\n", false);
    exercise("doh 192.0.2.1 https://a..example/q\n", false);
    exercise("doh fe80::53%wan0 https://resolver.example/q\n", false);
    assert(current.upstreams.count == 2 && current.options.dnssec == TU_DNSSEC_VALIDATE);
    exercise("dnssec require\nnameserver 192.0.2.1:443\n", true);
    peer.port[1] = 187;
    assert(!allowed(peer) && current.options.dnssec == TU_DNSSEC_REQUIRE);
#else
    exercise("doh 192.0.2.1 https://dns.example/query\n", false);
    exercise("dnssec require\n", false);
#endif
    unlink(path);
    puts(
        "DNS tools: native policy preflight, typed options and explicit compatibility import passed");
}

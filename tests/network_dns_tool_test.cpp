#include "userspace/tools/network_dns.cpp"
#include <assert.h>
#include <fcntl.h>

namespace {
unsigned writes;
int retained;
tunix_dns_config6 policy6{};
auto& current = policy6.policy;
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
    assert(m->operation == TU_NET_RESOLVER6);
    assert(m->resolver6.version == 2 && m->resolver6.size == sizeof(m->resolver6));
    if (m->resolver6.policy.operation == 1) {
        assert(m->resolver6.policy.generation == current.generation);
        ++writes;
        policy6 = m->resolver6;
        ++current.generation;
        current.operation = 0;
    }
    m->resolver6 = policy6;
    return 0;
}

int main() {
    char path[] = "/tmp/tunix-dns-tool-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    policy6.version = 2;
    policy6.size = sizeof(policy6);
    current.generation = 1;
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
    };
    exercise("nameserver 192.0.2.1:5353\noption timeout_ns 1000000000\n", true);
    assert(current.count == 1 && current.servers[0].address == 0xc0000201 &&
           current.servers[0].port == 5353 && current.timeout_ns == 1000000000);
    exercise("nameserver 192.0.2.1\nunknown 1\n", false);
    exercise("option unknown 1\n", false);
    exercise("option timeout_ns -1\n", false);
    exercise("nameserver 192.0.2.1\nsearch local.test\n", false, true);
    exercise("nameserver 192.0.2.1\n", true, true);
    exercise("option timeout_ns 1\n", false, true);
    exercise(
        "nameserver 192.0.2.1 dev wan0\nsearch corp.example 0\nroute blocked.example\noption ndots 2\n",
        true);
    assert(current.servers[0].interface_id == 2 && current.servers[0].attachment == 7 &&
           current.domain_count == 2 && current.domains[0].flags == TUNIX_DNS_DOMAIN_SEARCH &&
           current.domains[0].servers == 1 && current.domains[1].servers == 0 &&
           current.ndots == 2);
    exercise("nameserver 192.0.2.1 dev missing\n", false);
    exercise("nameserver 192.0.2.1\nsearch corp.example 0\n", false, true);
    exercise(
        "nameserver [2001:db8::53]:5353\nnameserver fe80::53 dev wan0\nnameserver 192.0.2.1\nsearch corp.example 0 1\n",
        true);
    assert(current.count == 3 && policy6.families[0] == AF_INET6 &&
           policy6.families[1] == AF_INET6 && policy6.families[2] == AF_INET &&
           current.servers[0].port == 5353 && current.servers[1].interface_id == 2 &&
           current.servers[1].attachment == 7 && policy6.addresses6[0][15] == 0x53 &&
           current.domains[0].servers == 3);
    exercise("nameserver [fe80::53%wan0]:5353\n", true);
    assert(current.servers[0].interface_id == 2 && current.servers[0].attachment == 7);
    exercise("nameserver fe80::53%2\n", true);
    exercise("nameserver fe80::53%0\n", false);
    exercise("nameserver fe80::53%missing\n", false);
    exercise("nameserver 192.0.2.1%wan0\n", false);
    exercise("nameserver [2001:db8::53]:0\n", false);
    exercise("nameserver [2001:db8::53\n", false);
    exercise("nameserver 2001:db8::53\n", true, true);
    exercise("# empty policy\n", true);
    assert(!current.count);
    unlink(path);
    puts(
        "DNS tools: native policy preflight, typed options and explicit compatibility import passed");
}

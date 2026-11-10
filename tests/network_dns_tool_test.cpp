#include "userspace/tools/network_dns.cpp"
#include <assert.h>
#include <fcntl.h>

namespace {
unsigned writes;
int retained;
tunix_dns_config current{};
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
    assert(m->operation == TU_NET_RESOLVER);
    if (m->resolver.operation == 1) {
        assert(m->resolver.generation == current.generation);
        ++writes;
        current = m->resolver;
        ++current.generation;
        current.operation = 0;
    }
    m->resolver = current;
    return 0;
}

int main() {
    char path[] = "/tmp/tunix-dns-tool-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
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
    exercise("# empty policy\n", true);
    assert(!current.count);
    unlink(path);
    puts(
        "DNS tools: native policy preflight, typed options and explicit compatibility import passed");
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/configuration/interfaces.hpp"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <unistd.h>
using namespace network::configuration;

static Interfaces parse(const char* text) {
    Interfaces result{};
    Diagnostic diagnostic{};
    assert(parse_interfaces(text, strlen(text), result, diagnostic));
    assert(diagnostic.error == Error::none);
    return result;
}

static void reject(const char* text, Error expected) {
    auto result = parse("iface prior inet dhcp\n");
    Diagnostic diagnostic{};
    assert(!parse_interfaces(text, strlen(text), result, diagnostic));
    if (diagnostic.error != expected)
        fprintf(stderr, "unexpected error %u for %s\n", unsigned(diagnostic.error), text);
    assert(diagnostic.error == expected && diagnostic.line && result.count == 1 &&
           !strcmp(result.entries[0].name, "prior"));
}

int main() {
    auto result = parse("# static boot policy\r\nauto lo eth0\n"
                        "iface lo inet loopback\niface eth0 inet static\n"
                        " address 192.168.4.7/24 # primary\n gateway 192.168.4.1");
    assert(result.count == 2 && result.entries[0].loopback && result.entries[0].automatic);
    assert(!strcmp(result.entries[1].name, "eth0") && result.entries[1].automatic);
    assert(result.entries[1].addresses[0].address == 0xc0a80407 &&
           result.entries[1].addresses[0].prefix == 24);
    assert(result.entries[1].gateway == 0xc0a80401);
    result = parse("iface eth0 inet static\nnetmask 255.255.254.0\naddress 10.0.1.3\n");
    assert(result.entries[0].addresses[0].prefix == 23 && !result.entries[0].automatic);
    parse("iface eth0 inet static\naddress 10.0.0.0/31\ngateway 10.0.0.1\n");
    parse("iface eth0 inet static\naddress 10.0.0.1/32\n");
    result = parse("iface eth0 inet static\naddress 10.0.0.1/24\n"
                   "address 192.168.1.1/24\ngateway 192.168.1.2\n");
    assert(result.entries[0].address_count == 2);
    assert(result.entries[0].addresses[1].address == 0xc0a80101);
    assert(result.entries[0].addresses[1].prefix == 24);
    std::string aliases = "iface eth0 inet static\n";
    for (unsigned n = 1; n <= 8; ++n)
        aliases += "address 10.0.0." + std::to_string(n) + "/24\n";
    assert(parse(aliases.c_str()).entries[0].address_count == 8);
    for (unsigned n = 9; n <= 32; ++n)
        aliases += "address 10.0.0." + std::to_string(n) + "/24\n";
    auto expanded = parse(aliases.c_str());
    assert(expanded.entries[0].address_count == 32 &&
           expanded.entries[0].addresses[31].address == 0x0a000020);
    reject("iface eth0 inet static\naddress 10.0.0.1\naddress 10.0.0.2/24\n", Error::incomplete);
    assert(parse("").count == 0);
    reject("auto missing\n", Error::incomplete);
    reject("auto eth0 eth0\n", Error::duplicate);
    reject("iface lo inet loopback\niface lo inet loopback\n", Error::duplicate);
    result = parse("auto eth0\niface eth0 inet dhcp\n");
    assert(result.entries[0].automatic && result.entries[0].dhcp &&
           !result.entries[0].address_count && !result.entries[0].gateway);
    reject("iface eth0 inet dhcp\naddress 10.0.0.1/24\n", Error::syntax);
    reject("iface lo inet dhcp\n", Error::unsupported);
    reject("iface eth0 inet6 static\n", Error::incomplete);
    result = parse("auto eth0\niface eth0 inet dhcp\niface eth0 inet6 auto\n");
    assert(result.count == 2 && result.entries[1].ipv6 && result.entries[1].autoconf6 &&
           result.entries[1].automatic);
    result = parse("iface eth0 inet6 static\naddress 2001:db8::1/64\ngateway fe80::2\n");
    assert(result.entries[0].address6_count == 1 && result.entries[0].addresses6[0].prefix == 64 &&
           result.entries[0].gateway6.link_local());
    result = parse("iface eth0 inet6 static\nnetmask 64\naddress 2001:db8::1\n");
    assert(result.entries[0].addresses6[0].prefix == 64);
    aliases = "iface eth0 inet6 static\nnetmask 64\naddress 2001:db8::1\n";
    for (unsigned n = 2; n <= 64; ++n)
        aliases += "address 2001:db8::" + std::to_string(n) + "/64\n";
    result = parse(aliases.c_str());
    assert(result.entries[0].address6_count == 64 && result.entries[0].addresses6[0].prefix == 64 &&
           result.entries[0].addresses6[63].address.bytes[15] == 0x64);
    assert(parse("iface eth0 inet6 dhcp-info\n").entries[0].information6);
    reject("iface eth0 inet6 auto\naddress 2001:db8::1\n", Error::incomplete);
    reject("iface eth0 inet6 static\naddress 2001:db8::1/129\n", Error::address);
    reject("iface eth0 inet6 static\naddress ::1/128\n", Error::address);
    reject("iface eth0 inet6 static\naddress ff02::1/64\n", Error::address);
    reject("iface eth0 inet6 static\naddress 2001:db8::1/64\ngateway 2001:db8:1::1\n",
           Error::incomplete);
    reject("iface eth0 inet loopback\n", Error::unsupported);
    reject("iface lo inet static\n", Error::unsupported);
    reject("iface eth0 inet static\naddress 10.0.0.1\n", Error::incomplete);
    reject("iface eth0 inet static\naddress 10.0.0.1/24\nnetmask 255.255.255.0\n",
           Error::duplicate);
    reject("iface eth0 inet static\naddress 10.0.0.1/24\naddress 10.0.0.1/24\n", Error::duplicate);
    reject("iface eth0 inet static\naddress 10.0.0.1/24\nup rm -rf /\n", Error::syntax);
    reject("iface eth0 inet static\naddress 10.0.0.1/24\npre-up /bin/foo\n", Error::unsupported);
    reject("iface eth0 inet static\nnetmask 255.0.255.0\n", Error::address);
    reject("iface eth0 inet static\naddress 256.0.0.1/24\n", Error::address);
    reject("iface eth0 inet static\naddress 1.2.3/24\n", Error::address);
    reject("iface eth0 inet static\naddress 1.2.3.4.5/24\n", Error::address);
    reject("iface eth0 inet static\naddress 10.0.0.1/33\n", Error::address);
    reject("iface eth0 inet static\naddress 10.0.0.1/999999999999999\n", Error::address);
    reject("iface eth0 inet static\naddress 127.0.0.1/8\n", Error::incomplete);
    reject("iface eth0 inet static\naddress 10.0.0.0/24\n", Error::incomplete);
    reject("iface eth0 inet static\naddress 10.0.0.255/24\n", Error::incomplete);
    reject("iface eth0 inet static\naddress 10.0.0.1/24\ngateway 10.1.0.1\n", Error::incomplete);
    reject("iface eth0 inet static\naddress 10.0.0.1/24\ngateway 10.0.0.255\n", Error::incomplete);
    reject("iface eth0 inet static\naddress 10.0.0.1/24\ngateway 10.0.0.1\n", Error::incomplete);
    reject("iface bad/name inet static\n", Error::syntax);
    reject("iface abcdefghijklmnop inet static\n", Error::syntax);
    std::string full = "auto";
    for (unsigned n = 0; n < 256; ++n)
        full += " eth" + std::to_string(n);
    full += "\n";
    for (unsigned n = 0; n < 256; ++n) {
        const auto name = "eth" + std::to_string(n);
        full += "iface " + name + " inet dhcp\niface " + name + " inet6 auto\n";
        full += "# pad past the former file limit while keeping every stanza valid\n";
    }
    assert(full.size() > 16384);
    result = parse(full.c_str());
    assert(result.count == 512);
    assert(!strcmp(result.entries[511].name, "eth255") && result.entries[511].automatic);

    char path[] = "/tmp/tunix-interfaces-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    auto* file = fdopen(fd, "w");
    assert(file && fwrite(full.data(), 1, full.size(), file) == full.size() && !fclose(file));
    Diagnostic large_diagnostic;
    Interfaces from_file;
    assert(read_interfaces(path, from_file, large_diagnostic) && from_file.count == result.count);
    assert(!unlink(path));
    full += "iface eth255 inet dhcp\n";
    assert(!parse_interfaces(full.data(), full.size(), from_file, large_diagnostic));
    assert(large_diagnostic.error == Error::duplicate && from_file.count == result.count);
    auto output = parse("iface prior inet dhcp\n");
    Diagnostic diagnostic{};
    const char nul[] = "iface lo inet loopback\n\0auto lo";
    assert(!parse_interfaces(nul, sizeof(nul) - 1, output, diagnostic));
    assert(output.count == 1 && !strcmp(output.entries[0].name, "prior") &&
           diagnostic.error == Error::syntax && diagnostic.line == 2);
    assert(!parse_interfaces(nullptr, 16385, output, diagnostic) && output.count == 1 &&
           !strcmp(output.entries[0].name, "prior"));
    // Exercise every truncated prefix: no reads beyond the supplied span, and
    // no output changes on failure, even when truncation leaves a valid file.
    const char sample[] =
        "auto eth0\niface eth0 inet static\naddress 10.0.0.2/24\ngateway 10.0.0.1\n";
    for (size_t n = 0; n < sizeof(sample); ++n) {
        output = parse("iface prior inet dhcp\n");
        if (!parse_interfaces(sample, n, output, diagnostic))
            assert(output.count == 1 && !strcmp(output.entries[0].name, "prior"));
    }
    puts("network interfaces: growing transactional parse and invalid policy rejection passed");
}

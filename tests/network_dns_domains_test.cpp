// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/resolver/domains.hpp"
#include <assert.h>
#include <stdio.h>

namespace {
using namespace network::resolver;

Name name(const char* value) {
    Name n;
    assert(Name::parse(value, strlen(value), n));
    return n;
}

void routes() {
    DomainRoutes<8> r;
    assert(!r.add(name("example"), 0));
    assert(!r.select(name("elsewhere")).matched());
    assert(r.add(name("."), 1));
    assert(r.add(name("corp.example"), 2));
    assert(r.add(name("dept.corp.example"), 3));
    assert(r.add(name("CORP.EXAMPLE."), 4));
    assert(!r.add(name("corp.example"), 2));
    auto s = r.select(name("mail.corp.example"));
    assert(s.rules == ((1u << 1) | (1u << 3)) && s.specificity == 2);
    s = r.select(name("host.dept.corp.example"));
    assert(s.rules == (1u << 2) && s.specificity == 3);
    assert(r.select(name("notcorp.example")).rules == 1);
    assert(r.select(name("example.corp.example.net")).rules == 1);
    assert(r.rule(1)->scope == 2 && !r.rule(8));
    // A literal dot inside one label cannot match two domain labels.
    const uint8_t opaque[]{12, 'c', 'o', 'r', 'p', '.', 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0};
    size_t at = 0;
    Name n;
    assert(Name::decode(opaque, sizeof(opaque), at, n));
    assert(r.select(n).rules == 1);
}

void candidates() {
    const Name suffixes[]{name("corp.example"), name("lab.example"), name("corp.example"),
                          name(".")};
    SearchCandidates c;
    assert(c.prepare(name("host"), suffixes, 4, 1, true) && c.count() == 3);
    assert(*c.candidate(0) == name("host.corp.example"));
    assert(*c.candidate(1) == name("host.lab.example"));
    assert(*c.candidate(2) == name("host") && !c.candidate(3));
    assert(c.prepare(name("host.example"), suffixes, 4, 1, true));
    assert(*c.candidate(0) == name("host.example"));
    assert(c.prepare(name("host.example"), suffixes, 4, 2, true));
    assert(*c.candidate(0) == name("host.example.corp.example"));
    assert(c.prepare(name("host"), suffixes, 4, 1, false) && c.count() == 1);
    assert(*c.candidate(0) == name("host"));
    assert(c.prepare(name("."), suffixes, 4, 1, true) && c.count() == 1);
    assert(!c.prepare(name("host"), nullptr, 1, 1, true));
    assert(c.count() == 1 && c.candidate(0)->root());
    const Name eight[]{name("a"), name("b"), name("c"), name("d"),
                       name("e"), name("f"), name("g"), name("h")};
    assert(c.prepare(name("host"), eight, 8, 1, true) && c.count() == 9);
    assert(*c.candidate(7) == name("host.h") && *c.candidate(8) == name("host"));
    assert(!c.prepare(name("host"), suffixes, 4, 16, true));
    char long_name[254];
    unsigned out = 0;
    for (unsigned label = 0; label < 4; ++label) {
        if (label)
            long_name[out++] = '.';
        for (unsigned i = 0; i < (label == 3 ? 61u : 63u); ++i)
            long_name[out++] = 'a';
    }
    long_name[out] = 0;
    assert(c.prepare(name(long_name), suffixes, 4, 15, true) && c.count() == 1);
    assert(*c.candidate(0) == name(long_name));
}
}

extern "C" int tunix_network_dns_domains_test() {
    routes();
    candidates();
    puts("network DNS domains: label-aware routes and immutable search candidate growth passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dns_domains_test();
}
#endif

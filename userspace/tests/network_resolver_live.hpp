// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** Real broker/owner/UDP loopback execution. This responder supplies controlled
 * bytes through ordinary socket FDs, not a private resolver test hook. */
static int network_resolver_live() {
    const int admin = tunix_network_management_open(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE);
    const int reader = tunix_network_management_open(TUNIX_NET_INSPECT);
    check(admin >= 0 && reader >= 0, "DNS policy descriptors");
    tunix_net_message policy{};
    policy.version = TUNIX_NET_VERSION;
    policy.size = sizeof(policy);
    policy.operation = TU_NET_RESOLVER;
    check(!tunix_network_management(admin, &policy), "DNS policy snapshot");
    const auto saved = policy.resolver;
    policy.resolver.operation = 1;
    policy.resolver.count = 1;
    policy.resolver.waiters = 96;
    memset(policy.resolver.servers, 0, sizeof(policy.resolver.servers));
    policy.resolver.servers[0] = {0x7f000001, 5353, 0, 1, 1};
    check(tunix_network_management(reader, &policy) == -1 && errno == EPERM,
          "DNS inspection cannot configure");
    check(!tunix_network_management(admin, &policy), "DNS configure private upstream");

    struct Responder {
        int fd;
        int tcp = -1;
        unsigned udp_queries{}, tcp_queries{}, crossed_search{};
        bool stop{}, hold{};
    } responder{socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)};

    check(responder.fd >= 0, "DNS responder socket");
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(0x7f000001);
    local.sin_port = htons(5353);
    check(!bind(responder.fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)),
          "DNS responder bind");
    responder.tcp = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    check(responder.tcp >= 0 &&
              !bind(responder.tcp, reinterpret_cast<sockaddr*>(&local), sizeof(local)) &&
              !listen(responder.tcp, 4),
          "DNS TCP fallback listener");
    pthread_t thread;
    check(!pthread_create(
              &thread, nullptr,
              [](void* p) -> void* {
                  auto& s = *static_cast<Responder*>(p);
                  while (!__atomic_load_n(&s.stop, __ATOMIC_ACQUIRE)) {
                      pollfd ready[2]{{s.fd, POLLIN, 0}, {s.tcp, POLLIN, 0}};
                      if (poll(ready, 2, 100) <= 0)
                          continue;
                      if (__atomic_load_n(&s.hold, __ATOMIC_ACQUIRE)) {
                          const timespec pause{0, 1000000};
                          nanosleep(&pause, nullptr);
                          continue;
                      }
                      uint8_t packet[4096];
                      sockaddr_in peer{};
                      socklen_t size = sizeof(peer);
                      const bool tcp = ready[1].revents & POLLIN;
                      int stream = -1;
                      ssize_t n;
                      auto read_exact = [](int fd, uint8_t* out, size_t count) {
                          size_t at = 0;
                          while (at < count) {
                              const auto bytes = read(fd, out + at, count - at);
                              if (bytes <= 0)
                                  return false;
                              at += size_t(bytes);
                          }
                          return true;
                      };
                      if (tcp) {
                          stream = accept(s.tcp, nullptr, nullptr);
                          check(stream >= 0, "DNS TCP accept");
                          const timeval timeout{2, 0};
                          check(!setsockopt(stream, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                                            sizeof(timeout)),
                                "DNS TCP timeout");
                          uint8_t prefix[2];
                          if (!read_exact(stream, prefix, 2)) {
                              close(stream);
                              continue;
                          }
                          n = (unsigned(prefix[0]) << 8) | prefix[1];
                          check(n >= 12 && n <= ssize_t(sizeof(packet)), "DNS TCP request extent");
                          if (!read_exact(stream, packet, size_t(n))) {
                              close(stream);
                              continue;
                          }
                          __atomic_add_fetch(&s.tcp_queries, 1, __ATOMIC_RELAXED);
                      } else {
                          n = recvfrom(s.fd, packet, sizeof(packet), MSG_DONTWAIT,
                                       reinterpret_cast<sockaddr*>(&peer), &size);
                          __atomic_add_fetch(&s.udp_queries, 1, __ATOMIC_RELAXED);
                      }
                      if (n < 12)
                          continue;
                      size_t at = 12;
                      while (at < size_t(n) && packet[at] && packet[at] <= 63 &&
                             packet[at] < size_t(n) - at)
                          at += packet[at] + 1;
                      if (at >= size_t(n) || packet[at] || at + 5 > size_t(n))
                          continue;
                      at += 5; // Root octet and QTYPE/QCLASS.
                      packet[2] = 0x81;
                      packet[3] = 0x80;
                      packet[6] = 0;
                      packet[7] = 1;
                      packet[8] = packet[9] = packet[10] = packet[11] = 0;
                      const auto question_end = at;
                      char question_name[NI_MAXHOST];
                      check(tunix::dns::decode(packet + 12, question_end - 16, question_name,
                                               sizeof(question_name)),
                            "DNS fixture question identity");
                      if (!strcmp(question_name, "dual.lab.example"))
                          __atomic_add_fetch(&s.crossed_search, 1, __ATOMIC_RELAXED);
                      const unsigned type = (unsigned(packet[at - 4]) << 8) | packet[at - 3];
                      packet[at++] = 0xc0;
                      packet[at++] = 12;
                      packet[at++] = 0;
                      packet[at++] = uint8_t(type);
                      packet[at++] = 0;
                      packet[at++] = 1;
                      packet[at++] = 0;
                      packet[at++] = 0;
                      packet[at++] = 0;
                      packet[at++] = 30;
                      uint8_t data[256]{};
                      uint32_t length = 0;
                      if (type == TU_RESOLVE_A) {
                          data[0] = 192;
                          data[2] = 2;
                          data[3] = 42;
                          length = 4;
                      } else if (type == TU_RESOLVE_AAAA) {
                          data[0] = 0x20;
                          data[1] = 1;
                          data[2] = 0xd;
                          data[3] = 0xb8;
                          data[15] = 42;
                          length = 16;
                      } else
                          check(type == TU_RESOLVE_PTR &&
                                    tunix::dns::encode("native.example", data, length),
                                "DNS PTR fixture type");
                      packet[at++] = uint8_t(length >> 8);
                      packet[at++] = uint8_t(length);
                      memcpy(packet + at, data, length);
                      at += length;
                      if (type == TU_RESOLVE_PTR) {
                          const auto rr_bytes = at - question_end;
                          constexpr unsigned records = 19;
                          check(question_end + records * rr_bytes <= sizeof(packet),
                                "DNS PTR fixture size");
                          packet[7] = records;
                          for (unsigned i = 1; i < records; ++i) {
                              memcpy(packet + at, packet + question_end, rr_bytes);
                              at += rr_bytes;
                              packet[at - 2] = uint8_t(i < 10 ? '0' + i : 'k' + i - 10);
                          }
                      }
                      if (!strcmp(question_name, "many.example") &&
                          (type == TU_RESOLVE_A || type == TU_RESOLVE_AAAA)) {
                          const unsigned records = type == TU_RESOLVE_A ? 75 : 90;
                          const auto rr_bytes = at - question_end;
                          check(question_end + records * rr_bytes <= sizeof(packet),
                                "DNS many-address fixture size");
                          packet[7] = records;
                          packet[at - 1] = 1;
                          for (unsigned i = 2; i <= records; ++i) {
                              memcpy(packet + at, packet + question_end, rr_bytes);
                              at += rr_bytes;
                              packet[at - 1] = i;
                          }
                      }
                      if (type == TU_RESOLVE_A && !strcmp(question_name, "dual.corp.example")) {
                          packet[7] = 0;
                          at = question_end; // AAAA-only host in the first search domain.
                      }
                      if (tcp) {
                          uint8_t framed[sizeof(packet) + 2];
                          framed[0] = uint8_t(at >> 8);
                          framed[1] = uint8_t(at);
                          memcpy(framed + 2, packet, at);
                          size_t sent = 0;
                          while (sent < at + 2) {
                              const auto n = write(stream, framed + sent, at + 2 - sent);
                              check(n > 0, "DNS TCP answer send");
                              sent += size_t(n);
                          }
                          close(stream);
                      } else {
                          // Force native resolver TCP fallback, without a private
                          // adapter hook or a host-side TCP implementation.
                          packet[2] |= 2;
                          packet[7] = 0;
                          at = question_end;
                          check(sendto(s.fd, packet, at, 0, reinterpret_cast<sockaddr*>(&peer),
                                       size) == ssize_t(at),
                                "DNS truncated UDP answer");
                      }
                  }
                  return nullptr;
              },
              &responder),
          "DNS responder thread");
    tunix_resolve_query q{};
    q.version = TUNIX_RESOLVE_VERSION;
    q.size = sizeof(q);
    q.type = TU_RESOLVE_A;
    q.flags = TUNIX_RESOLVE_NONBLOCK;
    const uint8_t name[]{6, 'n', 'a', 't', 'i', 'v', 'e', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0};
    memcpy(q.name, name, sizeof(name));
    q.name_bytes = sizeof(name);
    const int fd = tunix_resolve_start(&q);
    check(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC), "DNS mandatory CLOEXEC request");
    check(fcntl(fd, F_SETFD, 0) == -1 && errno == EPERM, "DNS CLOEXEC cannot be cleared");
    const int duplicate = dup(fd);
    check(duplicate >= 0 && (fcntl(duplicate, F_GETFD) & FD_CLOEXEC),
          "DNS duplicated FD retains CLOEXEC");
    close(duplicate);
    pollfd ready{fd, POLLIN, 0};
    check(poll(&ready, 1, 10000) == 1 && (ready.revents & POLLIN),
          "DNS async completion readiness");
    tunix_resolve_result result{};
    check(read(fd, &result, sizeof(result) - 1) == -1 && errno == EMSGSIZE,
          "DNS whole-result read bound");
    check(read(fd, reinterpret_cast<void*>(uintptr_t(1)), sizeof(result)) == -1 && errno == EFAULT,
          "DNS failed copyout");
    check(read(fd, &result, sizeof(result)) == sizeof(result) && result.version == 1 &&
              result.status == TU_RESOLVE_SUCCESS && result.kind == TU_RESOLVE_POSITIVE &&
              result.addresses_count == 1 && result.addresses[0][0] == 192 &&
              result.addresses[0][3] == 42,
          "DNS result retained after failed copyout");
    check(read(fd, &result, sizeof(result)) == 0, "DNS one-result EOF");
    close(fd);
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_CANONNAME;
    addrinfo* list = nullptr;
    check(!getaddrinfo("native.example", "80", &hints, &list) && list && list->ai_next &&
              !list->ai_next->ai_next && !strcmp(list->ai_canonname, "native.example"),
          "DNS libc dual-family lookup");
    char reverse_name[NI_MAXHOST];
    for (auto* p = list; p; p = p->ai_next)
        check(!getnameinfo(p->ai_addr, p->ai_addrlen, reverse_name, sizeof(reverse_name), nullptr,
                           0, NI_NAMEREQD) &&
                  !strcmp(reverse_name, "native.example"),
              "DNS libc IPv4/IPv6 PTR lookup");
    freeaddrinfo(list);
    auto paged = q;
    paged.type = TU_RESOLVE_PTR;
    paged.flags = TUNIX_RESOLVE_PAGED;
    check(tunix::dns::encode("42.2.0.192.in-addr.arpa", paged.name, paged.name_bytes),
          "DNS PTR page name");
    const int ptr_fd = tunix_resolve_start(&paged);
    tunix_resolve_target_page ptr{};
    check(ptr_fd >= 0 && read(ptr_fd, &ptr, sizeof(ptr)) == sizeof(ptr) && ptr.offset == 0 &&
              ptr.count == 8 && ptr.total == 19 && ptr.status == TU_RESOLVE_SUCCESS &&
              tunix::dns::decode(ptr.targets[0], ptr.targets_bytes[0], reverse_name,
                                 sizeof(reverse_name)) &&
              !strcmp(reverse_name, "native.example"),
          "DNS first PTR page");
    check(read(ptr_fd, reinterpret_cast<void*>(uintptr_t(1)), sizeof(ptr)) == -1 &&
              errno == EFAULT && read(ptr_fd, &ptr, sizeof(ptr)) == sizeof(ptr) &&
              ptr.offset == 8 && ptr.count == 8 && read(ptr_fd, &ptr, sizeof(ptr)) == sizeof(ptr) &&
              ptr.offset == 16 && ptr.count == 3 &&
              tunix::dns::decode(ptr.targets[2], ptr.targets_bytes[2], reverse_name,
                                 sizeof(reverse_name)) &&
              !strcmp(reverse_name, "native.exampls") && read(ptr_fd, &ptr, sizeof(ptr)) == 0,
          "DNS remaining PTR pages survive failed copyout");
    close(ptr_fd);
    paged.flags = 0;
    const auto legacy_ptr = tunix_resolve_start(&paged);
    check(legacy_ptr >= 0 && read(legacy_ptr, &result, sizeof(result)) == sizeof(result) &&
              result.status == TU_RESOLVE_RESOURCE && !result.targets_count,
          "DNS legacy PTR does not truncate large result");
    close(legacy_ptr);
    paged.type = TU_RESOLVE_ADDRESSES;
    paged.flags = TUNIX_RESOLVE_PAGED;
    check(tunix::dns::encode("many.example", paged.name, paged.name_bytes), "DNS paged name");
    const int page_fd = tunix_resolve_start(&paged);
    pollfd page_ready{page_fd, POLLIN, 0};
    check(page_fd >= 0 && poll(&page_ready, 1, 10000) == 1 && (page_ready.revents & POLLIN),
          "DNS paged descriptor ready");
    tunix_resolve_address_page page{};
    check(read(page_fd, &page, sizeof(page)) == sizeof(page) && page.offset == 0 &&
              page.count == 64 && page.total == 165 && page.ipv6_total == 90,
          "DNS first page and both family totals");
    check(read(page_fd, reinterpret_cast<void*>(uintptr_t(1)), sizeof(page)) == -1 &&
              errno == EFAULT,
          "DNS failed page copyout");
    check(read(page_fd, &page, sizeof(page)) == sizeof(page) && page.offset == 64 &&
              page.count == 64 && page.addresses[25][15] == 90 && page.addresses[26][3] == 1,
          "DNS failed copy retains its page and family ordering");
    check(read(page_fd, &page, sizeof(page)) == sizeof(page) && page.offset == 128 &&
              page.count == 37 && page.addresses[36][3] == 75 &&
              read(page_fd, &page, sizeof(page)) == 0,
          "DNS final page and EOF");
    close(page_fd);
    check(!getaddrinfo("many.example", nullptr, &hints, &list), "DNS libc large answer");
    unsigned addresses = 0;
    for (auto* p = list; p; p = p->ai_next, ++addresses)
        check(p->ai_family == (addresses < 90 ? AF_INET6 : AF_INET), "DNS libc family order");
    check(addresses == 165, "DNS libc receives every address across pages");
    freeaddrinfo(list);
    paged.flags = 0;
    const int legacy = tunix_resolve_start(&paged);
    tunix_resolve_addresses_result fixed{};
    check(legacy >= 0 && read(legacy, &fixed, sizeof(fixed)) == sizeof(fixed) &&
              fixed.status == TU_RESOLVE_RESOURCE && !fixed.count,
          "DNS v1 rejects oversized results without truncation");
    close(legacy);
    puts("network DNS pages: 165 addresses, failed-copy replay and EOF passed");
    int held[144];
    for (auto& descriptor : held) {
        descriptor = tunix_resolve_start(&q);
        pollfd event{descriptor, POLLIN, 0};
        check(descriptor >= 0 && poll(&event, 1, 10000) == 1 && (event.revents & POLLIN),
              "DNS hold completed descriptor beyond the former owner limit");
    }
    // All handles have the same name and therefore the same logical owner.
    for (unsigned i = 0; i < sizeof(held) / sizeof(*held); ++i) {
        const auto descriptor = held[(i * 29) % (sizeof(held) / sizeof(*held))];
        check(read(descriptor, &result, sizeof(result)) == sizeof(result) &&
                  result.status == TU_RESOLVE_SUCCESS && result.addresses_count == 1 &&
                  !close(descriptor),
              "DNS retained descriptors read and retire independently");
    }
    puts("network DNS handles: 144 live descriptors on one owner passed");
    auto burst = q;
    check(tunix::dns::encode("burst.example", burst.name, burst.name_bytes),
          "DNS simultaneous waiter name");
    __atomic_store_n(&responder.hold, true, __ATOMIC_RELEASE);
    int coalesced[80];
    for (auto& descriptor : coalesced) {
        descriptor = tunix_resolve_start(&burst);
        check(descriptor >= 0, "DNS simultaneous waiter admission");
    }
    __atomic_store_n(&responder.hold, false, __ATOMIC_RELEASE);
    for (const auto descriptor : coalesced) {
        pollfd event{descriptor, POLLIN, 0};
        check(poll(&event, 1, 10000) == 1 && (event.revents & POLLIN) &&
                  read(descriptor, &result, sizeof(result)) == sizeof(result) &&
                  result.status == TU_RESOLVE_SUCCESS && result.addresses_count == 1 &&
                  !close(descriptor),
              "DNS active waiters complete beyond former coalescing limit");
    }
    puts("network DNS waiters: 80 simultaneous coalesced lookups passed");
    auto domain_rule = [&](unsigned index, const char* name, uint64_t mask, bool search) {
        auto& d = policy.resolver.domains[index];
        d = {};
        d.servers = mask;
        d.flags = search ? TUNIX_DNS_DOMAIN_SEARCH : 0;
        check(tunix::dns::encode(name, d.name, d.name_bytes), "DNS route name");
    };
    // A private route's failed endpoint must never reach the working default peer.
    policy.resolver.operation = 1;
    policy.resolver.count = 2;
    policy.resolver.rounds = 1;
    policy.resolver.servers[1] = {0x7f000001, 5354, 0, 1, 1};
    policy.resolver.domain_count = 1;
    domain_rule(0, "corp.example", 2, false);
    check(!tunix_network_management(admin, &policy), "DNS private route publication");
    const auto before = __atomic_load_n(&responder.udp_queries, __ATOMIC_RELAXED);
    tunix_resolve_query private_query{};
    private_query.version = 1;
    private_query.size = sizeof(private_query);
    private_query.type = TU_RESOLVE_A;
    check(tunix::dns::encode("private.corp.example", private_query.name, private_query.name_bytes),
          "DNS private question");
    const int private_fd = tunix_resolve_start(&private_query);
    check(private_fd >= 0 && read(private_fd, &result, sizeof(result)) == sizeof(result) &&
              result.status == TU_RESOLVE_FAILURE,
          "DNS matched scope failure is final");
    close(private_fd);
    check(__atomic_load_n(&responder.udp_queries, __ATOMIC_RELAXED) == before,
          "DNS private failure did not reach general resolver");
    policy.resolver.operation = 1;
    policy.resolver.count = 1;
    policy.resolver.rounds = saved.rounds;
    policy.resolver.servers[1] = {};
    policy.resolver.domain_count = 3;
    domain_rule(0, "corp.example", 1, true);
    domain_rule(1, "lab.example", 1, true);
    domain_rule(2, ".", 1, false);
    check(!tunix_network_management(admin, &policy), "DNS search route publication");
    hints.ai_family = AF_INET;
    check(!getaddrinfo("native", "80", &hints, &list) &&
              !strcmp(list->ai_canonname, "native.corp.example"),
          "DNS live search expansion");
    freeaddrinfo(list);
    check(!getaddrinfo("native.", "80", &hints, &list) && !strcmp(list->ai_canonname, "native"),
          "DNS absolute input suppresses search");
    freeaddrinfo(list);
    hints.ai_family = AF_UNSPEC;
    const int dual = getaddrinfo("dual", "80", &hints, &list);
    const bool coupled = !dual && list && !list->ai_next && list->ai_family == AF_INET6 &&
                         !strcmp(list->ai_canonname, "dual.corp.example");
    if (!coupled)
        fprintf(stderr, "DNS coupled fixture: gai=%d family=%d extra=%d canonical=%s\n", dual,
                list ? list->ai_family : 0, int(list && list->ai_next),
                list && list->ai_canonname ? list->ai_canonname : "-");
    check(coupled, "DNS coupled families select one search candidate");
    freeaddrinfo(list);
    check(!__atomic_load_n(&responder.crossed_search, __ATOMIC_RELAXED),
          "DNS no cross-candidate family mixing");
    hints.ai_family = AF_INET;
    puts("network-dns-coupled: consistent candidate and partial-family result passed");
    puts("network-dns-scopes: strict failure and libc search/absolute lookup passed");
    // Capability mode retains selected-context lookup but grants no management.
    const auto child = fork();
    check(child >= 0, "DNS confined child");
    if (!child) {
        check(!tunix_cap_enter() && !tunix_confine(TU_ALLOW_RESOLVE), "DNS capability entry");
        check(socket(AF_INET, SOCK_DGRAM, 0) < 0 && errno == EPERM, "DNS-only ceiling");
        q.flags = 0;
        const int request = tunix_resolve_start(&q);
        check(request >= 0, "DNS confined selected-context lookup");
        check(read(request, &result, sizeof(result)) == sizeof(result) &&
                  result.status == TU_RESOLVE_SUCCESS,
              "DNS confined completion");
        close(request);
        hints.ai_family = AF_INET;
        hints.ai_flags |= AI_ADDRCONFIG;
        check(!getaddrinfo("native.example", "80", &hints, &list), "DNS libc confined lookup");
        freeaddrinfo(list);
        check(!tunix_confine(0) && tunix_resolve_start(&q) < 0 && errno == EPERM,
              "drop remaining DNS access");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "DNS confined lookup child");
    // Publish enough static policy to cross both server and suffix pages.
    // Only the upstream at index 71 answers the explicit route.
    tunix_net_message dump{};
    dump.version = TUNIX_NET_VERSION;
    dump.size = sizeof(dump);
    dump.operation = TU_NET_RESOLVER_DUMP;
    check(!tunix_network_management(reader, &dump), "wide DNS policy header");
    const auto old_generation = dump.generation;

    struct {
        tunix_dns_policy_header header;
        tunix_dns_upstream servers[72];
        tunix_dns_suffix routes[22];
        uint32_t members[22];
    } wide{};

    wide.header.options = dump.resolver_dump.header.options;
    wide.header.server_count = 72;
    wide.header.route_count = wide.header.member_count = 22;
    for (unsigned i = 0; i < 72; ++i) {
        wide.servers[i].family = AF_INET;
        wide.servers[i].scope = {0x7f000001, uint16_t(i == 71 ? 5353 : 5400 + i), 0, 1, 1};
    }
    for (unsigned i = 0; i < 22; ++i) {
        char suffix[48];
        snprintf(suffix, sizeof(suffix), "unused-%u.example", i);
        auto& item = wide.routes[i];
        check(tunix::dns::encode(i == 21 ? "wide.example" : suffix, item.name, item.name_bytes),
              "wide DNS route name");
        item.first_member = i;
        item.member_count = 1;
        wide.members[i] = 71;
    }
    using network::configuration::Buffer;
    Buffer<uint8_t> bytes;
    check(bytes.reserve(sizeof(wide)), "wide DNS payload");
    memcpy(bytes.entries, &wide, sizeof(wide));
    bytes.count = sizeof(wide);
    tunix_net_vector edit{
        TUNIX_NET_VERSION, sizeof(edit), TU_NET_VECTOR_DNS, 0, 0, old_generation, 0, 0, 0, -1, 0};
    check(!network_admin::replace(reader, edit, bytes) && errno == EPERM,
          "wide DNS readonly refusal");
    check(network_admin::replace(admin, edit, bytes), "wide DNS sealed replacement");
    check(!network_admin::replace(admin, edit, bytes) && errno == EAGAIN,
          "wide DNS stale edit refusal");
    tunix_net_message legacy_policy{};
    legacy_policy.version = TUNIX_NET_VERSION;
    legacy_policy.size = sizeof(legacy_policy);
    legacy_policy.operation = TU_NET_RESOLVER;
    check(tunix_network_management(reader, &legacy_policy) == -1 && errno == E2BIG,
          "wide DNS legacy observation refuses truncation");
    dump.generation = 0;
    check(!tunix_network_management(reader, &dump), "wide DNS published generation");
    const auto generation = dump.generation;
    dump.resolver_dump = {};
    dump.resolver_dump.kind = TU_NET_DNS_UPSTREAMS;
    dump.generation = old_generation;
    check(tunix_network_management(reader, &dump) == -1 && errno == EAGAIN,
          "wide DNS stale page refused");
    dump.generation = generation;
    dump.cursor = 64;
    check(!tunix_network_management(reader, &dump) && dump.count == 8 && !dump.cursor &&
              dump.resolver_dump.upstreams[7].scope.port == 5353,
          "wide DNS final server page");
    hints.ai_family = AF_INET;
    check(!getaddrinfo("native.wide.example.", "80", &hints, &list) && list && !list->ai_next,
          "wide DNS route reaches high ordinal");
    freeaddrinfo(list);
    puts("network DNS policy: sealed replacement, paged observations and ordinal 71 passed");
    __atomic_store_n(&responder.stop, true, __ATOMIC_RELEASE);
    check(!pthread_join(thread, nullptr), "DNS responder join");
    close(responder.fd);
    close(responder.tcp);
    check(responder.udp_queries && responder.tcp_queries, "DNS actual UDP-to-TCP fallback");
    policy.resolver = saved;
    policy.resolver.operation = 1;
    policy.resolver.generation = generation;
    check(!tunix_network_management(admin, &policy), "DNS policy restore");
    close(admin);
    close(reader);
    // Retain an unread handle across the enclosing provider retirement test.
    const int retained = tunix_resolve_start(&q);
    check(retained >= 0, "DNS retained provider handle");
    puts("network-dns-live: PASS");
    return retained;
}

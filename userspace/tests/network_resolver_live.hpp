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
    memset(policy.resolver.servers, 0, sizeof(policy.resolver.servers));
    policy.resolver.servers[0] = {0x7f000001, 5353, 0, 1, 1};
    check(tunix_network_management(reader, &policy) == -1 && errno == EPERM,
          "DNS inspection cannot configure");
    check(!tunix_network_management(admin, &policy), "DNS configure private upstream");

    struct Responder {
        int fd;
        int tcp = -1;
        unsigned udp_queries{}, tcp_queries{};
        bool stop{};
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
                      uint8_t packet[1024];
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
                          ++s.tcp_queries;
                      } else {
                          n = recvfrom(s.fd, packet, sizeof(packet), MSG_DONTWAIT,
                                       reinterpret_cast<sockaddr*>(&peer), &size);
                          ++s.udp_queries;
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
                      if (tcp) {
                          uint8_t framed[1026];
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
    // Capability mode retains selected-context lookup but grants no management.
    const auto child = fork();
    check(child >= 0, "DNS confined child");
    if (!child) {
        check(!tunix_cap_enter(), "DNS capability entry");
        q.flags = 0;
        const int request = tunix_resolve_start(&q);
        check(request >= 0, "DNS confined selected-context lookup");
        check(read(request, &result, sizeof(result)) == sizeof(result) &&
                  result.status == TU_RESOLVE_SUCCESS,
              "DNS confined completion");
        close(request);
        hints.ai_family = AF_INET;
        check(!getaddrinfo("native.example", "80", &hints, &list), "DNS libc confined lookup");
        freeaddrinfo(list);
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "DNS confined lookup child");
    __atomic_store_n(&responder.stop, true, __ATOMIC_RELEASE);
    check(!pthread_join(thread, nullptr), "DNS responder join");
    close(responder.fd);
    close(responder.tcp);
    check(responder.udp_queries && responder.tcp_queries, "DNS actual UDP-to-TCP fallback");
    const auto generation = policy.resolver.generation;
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

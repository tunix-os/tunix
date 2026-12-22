// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/** Public IPv6 FD qualification. Loopback traverses the real broker, owner
 * lanes and transport parsers; failed address copyout must preserve a datagram. */
static void ipv6_live(unsigned interfaces) {
    sockaddr_in6 local{};
    local.sin6_family = AF_INET6;
    local.sin6_addr.s6_addr[15] = 1;
    const int receiver = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP);
    const int sender = socket(AF_INET6, SOCK_DGRAM, 0);
    check(receiver >= 0 && sender >= 0, "IPv6 UDP socket descriptions");
    int only = 0;
    socklen_t option_size = sizeof(only);
    check(!getsockopt(sender, IPPROTO_IPV6, IPV6_V6ONLY, &only, &option_size) && only == 1,
          "IPv6-only socket semantics");
    check(!setsockopt(sender, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof(only)),
          "IPv6-only explicit selection");
    only = 0;
    check(setsockopt(sender, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof(only)) == -1 &&
              errno == ENOTSUP,
          "IPv6 mapped dual-stack request explicitly unsupported");
    check(!bind(receiver, reinterpret_cast<sockaddr*>(&local), sizeof(local)),
          "IPv6 ephemeral bind");
    socklen_t length = sizeof(local);
    check(!getsockname(receiver, reinterpret_cast<sockaddr*>(&local), &length) &&
              length == sizeof(local) && local.sin6_family == AF_INET6 &&
              local.sin6_addr.s6_addr[15] == 1,
          "IPv6 local address");
    check(!connect(sender, reinterpret_cast<sockaddr*>(&local), sizeof(local)), "IPv6 UDP connect");
    auto* udp_control = network_enroll(sender);
    check(udp_control->protocol == 6, "IPv6 direct datagram kind");
    check(send(sender, "ipv6", 4, 0) == 4, "IPv6 UDP send");
    pollfd ready{receiver, POLLIN, 0};
    check(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLIN), "IPv6 UDP readiness");
    auto* bad = mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(bad != MAP_FAILED, "IPv6 failed copy fixture");
    char bytes[16]{};
    length = sizeof(local);
    check(recvfrom(receiver, bytes, sizeof(bytes), 0, static_cast<sockaddr*>(bad), &length) == -1 &&
              errno == EFAULT,
          "IPv6 failed address copy cancels offer");
    sockaddr_in6 peer{};
    length = sizeof(peer);
    check(recvfrom(receiver, bytes, sizeof(bytes), 0, reinterpret_cast<sockaddr*>(&peer),
                   &length) == 4 &&
              !memcmp(bytes, "ipv6", 4) && length == sizeof(peer) && peer.sin6_family == AF_INET6,
          "IPv6 datagram retained after failed copy");
    munmap(bad, 4096);
    udp_maximum_loopback(sender, receiver, 65527);
    close(sender);
    close(receiver);

    const int listener = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
    const int client = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, 0);
    local.sin6_port = 0;
    check(listener >= 0 && client >= 0 &&
              !bind(listener, reinterpret_cast<sockaddr*>(&local), sizeof(local)) &&
              !listen(listener, 8),
          "IPv6 TCP bind/listen");
    length = sizeof(local);
    check(!getsockname(listener, reinterpret_cast<sockaddr*>(&local), &length),
          "IPv6 TCP local address");
    check(connect(client, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == -1 &&
              errno == EINPROGRESS,
          "IPv6 TCP connect starts asynchronously");
    ready = {listener, POLLIN, 0};
    check(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLIN), "IPv6 TCP accept readiness");
    length = sizeof(peer);
    const int accepted =
        accept4(listener, reinterpret_cast<sockaddr*>(&peer), &length, SOCK_NONBLOCK);
    check(accepted >= 0 && length == sizeof(peer) && peer.sin6_family == AF_INET6,
          "IPv6 TCP accept");
    ready = {client, POLLOUT, 0};
    check(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLOUT), "IPv6 TCP connected");
    int error = -1;
    length = sizeof(error);
    check(!getsockopt(client, SOL_SOCKET, SO_ERROR, &error, &length) && !error,
          "IPv6 TCP SO_ERROR");
    auto* tcp_control = network_enroll(client);
    check(tcp_control->protocol == 5, "IPv6 direct stream kind");
    check(send(client, "stream6", 7, 0) == 7, "IPv6 TCP send");
    ready = {accepted, POLLIN, 0};
    check(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLIN) &&
              recv(accepted, bytes, sizeof(bytes), 0) == 7 && !memcmp(bytes, "stream6", 7),
          "IPv6 TCP receive");
    int type = 0;
    length = sizeof(type);
    check(!getsockopt(accepted, SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_STREAM,
          "IPv6 accepted socket type");
    close(listener);
    close(client);
    close(accepted);
    for (unsigned device = 0; device < interfaces; ++device) {
        const int wire = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP);
        check(wire >= 0, "IPv6 wire socket");
        sockaddr_in6 remote{};
        remote.sin6_family = AF_INET6;
        remote.sin6_addr.s6_addr[0] = 0xfe;
        remote.sin6_addr.s6_addr[1] = 0x80;
        remote.sin6_addr.s6_addr[15] = 2;
        remote.sin6_port = htons(9000);
        remote.sin6_scope_id = device + 2;
        long sent = -1;
        for (unsigned attempt = 0; attempt < 300; ++attempt) {
            sent =
                sendto(wire, "wire6", 5, 0, reinterpret_cast<sockaddr*>(&remote), sizeof(remote));
            if (sent == 5)
                break;
            check(errno == ENETUNREACH || errno == EADDRNOTAVAIL || errno == EAGAIN,
                  "IPv6 DAD admission pending");
            const timespec delay{0, 10000000};
            nanosleep(&delay, nullptr);
        }
        check(sent == 5, "IPv6 wire send after DAD");
        ready = {wire, POLLIN, 0};
        check(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLIN), "IPv6 ND and wire response");
        length = sizeof(peer);
        check(recvfrom(wire, bytes, sizeof(bytes), 0, reinterpret_cast<sockaddr*>(&peer),
                       &length) == 5 &&
                  !memcmp(bytes, "wire6", 5) && peer.sin6_scope_id == device + 2 &&
                  peer.sin6_addr.s6_addr[15] == 2,
              "IPv6 link-local scope and packet integrity");
        const int refused = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        remote.sin6_port = htons(9003);
        check(refused >= 0 &&
                  !connect(refused, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) &&
                  send(refused, "error6", 6, 0) == 6,
              "IPv6 ICMP error probe");
        pollfd failure{refused, POLLIN, 0};
        check(poll(&failure, 1, 5000) == 1 && (failure.revents & POLLERR),
              "IPv6 quoted UDP error readiness");
        int socket_error = 0;
        socklen_t error_size = sizeof(socket_error);
        check(!getsockopt(refused, SOL_SOCKET, SO_ERROR, &socket_error, &error_size) &&
                  socket_error == ECONNREFUSED,
              "IPv6 ICMP port unreachable delivered to matching socket");
        close(refused);
        remote.sin6_port = htons(9000);
        constexpr unsigned large_bytes = 65527;
        auto* large = static_cast<uint8_t*>(malloc(large_bytes));
        auto* received = static_cast<uint8_t*>(malloc(large_bytes));
        check(large && received, "allocate maximum IPv6 UDP fixtures");
        for (unsigned i = 0; i < large_bytes; ++i)
            large[i] = i % 251;
        check(sendto(wire, large, large_bytes, 0, reinterpret_cast<sockaddr*>(&remote),
                     sizeof(remote)) == large_bytes,
              "IPv6 atomic fragmented UDP admission");
        ready = {wire, POLLIN, 0};
        check(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLIN) &&
                  recv(wire, received, large_bytes, 0) == large_bytes &&
                  !memcmp(large, received, large_bytes),
              "IPv6 terminal-first fragment reassembly");
        free(received);
        free(large);
        sockaddr_in6 leased{};
        leased.sin6_family = AF_INET6;
        leased.sin6_addr.s6_addr[0] = 0xfd;
        leased.sin6_addr.s6_addr[1] = 0x42;
        leased.sin6_addr.s6_addr[3] = device + 1;
        leased.sin6_addr.s6_addr[14] = 1;
        const int global = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        check(global >= 0, "DHCPv6 global socket");
        int bound = -1;
        for (unsigned attempt = 0; attempt < 600; ++attempt) {
            bound = bind(global, reinterpret_cast<sockaddr*>(&leased), sizeof(leased));
            if (!bound)
                break;
            check(errno == EADDRNOTAVAIL, "DHCPv6 tentative address admission");
            const timespec delay{0, 10000000};
            nanosleep(&delay, nullptr);
        }
        check(!bound, "DHCPv6 IA_NA address after DAD");
        remote.sin6_addr = leased.sin6_addr;
        remote.sin6_addr.s6_addr[14] = 0;
        remote.sin6_addr.s6_addr[15] = 2;
        remote.sin6_scope_id = 0;
        check(sendto(global, "wire6", 5, 0, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) ==
                  5,
              "IPv6 global send with RA on-link prefix");
        ready = {global, POLLIN, 0};
        check(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLIN) &&
                  recv(global, bytes, sizeof(bytes), 0) == 5 && !memcmp(bytes, "wire6", 5),
              "IPv6 global UDP response on DHCPv6 address");
        close(global);
        const int stream = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
        check(stream >= 0, "IPv6 real peer stream socket");
        const timeval timeout{15, 0};
        check(!setsockopt(stream, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
                  !setsockopt(stream, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)),
              "IPv6 stream deadlines");
        leased.sin6_port = 0;
        check(!bind(stream, reinterpret_cast<sockaddr*>(&leased), sizeof(leased)),
              "IPv6 stream binds IA_NA source");
        remote.sin6_port = htons(9001);
        check(!connect(stream, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)),
              "IPv6 peer TCP handshake");
        uint8_t content[6000], echoed[6000];
        for (unsigned i = 0; i < sizeof(content); ++i)
            content[i] = i % 251;
        size_t sent_bytes = 0, received_bytes = 0;
        while (sent_bytes < sizeof(content)) {
            const auto result =
                send(stream, content + sent_bytes, sizeof(content) - sent_bytes, MSG_NOSIGNAL);
            check(result > 0, "IPv6 stream send progress");
            sent_bytes += result;
        }
        check(!shutdown(stream, SHUT_WR), "IPv6 stream half close");
        while (received_bytes < sizeof(echoed)) {
            const auto result =
                recv(stream, echoed + received_bytes, sizeof(echoed) - received_bytes, 0);
            check(result > 0, "IPv6 stream receive progress");
            received_bytes += result;
        }
        check(!memcmp(content, echoed, sizeof(content)) && recv(stream, bytes, 1, 0) == 0,
              "IPv6 peer exact stream and FIN");
        close(stream);
        close(wire);
    }
    const char* names[]{"lease6", "ra6"};
    const char* canonical[]{"lease6.lab.invalid", "ra6.router.invalid"};
    for (unsigned i = 0; i < 2; ++i) {
        addrinfo hints{};
        hints.ai_family = AF_INET6;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_CANONNAME;
        addrinfo* result = nullptr;
        check(!getaddrinfo(names[i], "80", &hints, &result) && result && !result->ai_next &&
                  result->ai_family == AF_INET6 && result->ai_canonname &&
                  !strcmp(result->ai_canonname, canonical[i]),
              "IPv6 learned DHCPv6/RA search and scoped DNS");
        freeaddrinfo(result);
    }
    puts("network IPv6: live UDP/TCP, scoped envelopes and failed-copy retirement passed");
}

/** DNS payloads are independent of transport family. Exercise native UDP and
 * truncated-UDP-to-TCP fallback over IPv6 without using libc sockets in the server. */
static void ipv6_dns_live() {
    const int admin = tunix_network_management_open(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE);
    check(admin >= 0, "IPv6 DNS management");
    tunix_net_message policy{};
    policy.version = TUNIX_NET_VERSION;
    policy.size = sizeof(policy);
    policy.operation = TU_NET_RESOLVER6;
    policy.resolver6.version = 2;
    policy.resolver6.size = sizeof(policy.resolver6);
    check(!tunix_network_management(admin, &policy), "IPv6 DNS policy snapshot");
    const auto saved = policy.resolver6;
    auto& config = policy.resolver6;
    config.policy.operation = 1;
    config.policy.count = 1;
    memset(config.policy.servers, 0, sizeof(config.policy.servers));
    memset(config.families, 0, sizeof(config.families));
    memset(config.addresses6, 0, sizeof(config.addresses6));
    config.families[0] = AF_INET6;
    config.addresses6[0][15] = 1;
    config.policy.servers[0].port = 5354;
    config.policy.domain_count = 0;
    memset(config.policy.domains, 0, sizeof(config.policy.domains));
    check(!tunix_network_management(admin, &policy), "IPv6 native DNS upstream publication");

    struct Responder {
        int udp, tcp;
        bool stop{};
        unsigned datagrams{}, streams{};
    } responder{socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0),
                socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, 0)};

    sockaddr_in6 local{};
    local.sin6_family = AF_INET6;
    local.sin6_addr.s6_addr[15] = 1;
    local.sin6_port = htons(5354);
    check(responder.udp >= 0 && responder.tcp >= 0 &&
              !bind(responder.udp, reinterpret_cast<sockaddr*>(&local), sizeof(local)) &&
              !bind(responder.tcp, reinterpret_cast<sockaddr*>(&local), sizeof(local)) &&
              !listen(responder.tcp, 4),
          "IPv6 DNS responder endpoints");
    pthread_t thread;
    check(!pthread_create(
              &thread, nullptr,
              [](void* pointer) -> void* {
                  auto& server = *static_cast<Responder*>(pointer);
                  auto exact = [](int fd, uint8_t* bytes, size_t size) {
                      size_t at = 0;
                      while (at < size) {
                          const auto count = read(fd, bytes + at, size - at);
                          if (count <= 0)
                              return false;
                          at += size_t(count);
                      }
                      return true;
                  };
                  while (!__atomic_load_n(&server.stop, __ATOMIC_ACQUIRE)) {
                      pollfd ready[2]{{server.udp, POLLIN, 0}, {server.tcp, POLLIN, 0}};
                      if (poll(ready, 2, 100) <= 0)
                          continue;
                      const bool tcp = ready[1].revents & POLLIN;
                      uint8_t bytes[512];
                      int fd = server.udp;
                      ssize_t size;
                      sockaddr_in6 peer{};
                      socklen_t length = sizeof(peer);
                      if (tcp) {
                          fd = accept(server.tcp, nullptr, nullptr);
                          check(fd >= 0, "IPv6 DNS TCP accepted");
                          const timeval timeout{2, 0};
                          setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                          uint8_t prefix[2];
                          check(exact(fd, prefix, 2), "IPv6 DNS TCP length");
                          size = unsigned(prefix[0]) << 8 | prefix[1];
                          check(size >= 12 && size <= ssize_t(sizeof(bytes)) &&
                                    exact(fd, bytes, size),
                                "IPv6 DNS TCP question");
                          ++server.streams;
                      } else {
                          size = recvfrom(fd, bytes, sizeof(bytes), 0,
                                          reinterpret_cast<sockaddr*>(&peer), &length);
                          ++server.datagrams;
                      }
                      check(size >= 12, "IPv6 DNS query extent");
                      size_t question = 12;
                      while (question < size_t(size) && bytes[question]) {
                          check(bytes[question] <= 63 && bytes[question] < size_t(size) - question,
                                "IPv6 DNS query labels");
                          question += bytes[question] + 1;
                      }
                      question += 5;
                      check(question <= size_t(size) && question + 16 < sizeof(bytes),
                            "IPv6 DNS question end");
                      const bool truncated =
                          !tcp && bytes[12] == 4 && !memcmp(bytes + 13, "tcp6", 4);
                      bytes[2] = truncated ? 0x83 : 0x81;
                      bytes[3] = 0x80;
                      memset(bytes + 4, 0, 8);
                      bytes[5] = 1;
                      bytes[7] = !truncated;
                      if (!truncated) {
                          const uint8_t answer[]{0xc0, 0x0c, 0, 1, 0,   1, 0, 0,
                                                 0,    30,   0, 4, 192, 0, 2, 6};
                          memcpy(bytes + question, answer, sizeof(answer));
                          question += sizeof(answer);
                      }
                      if (tcp) {
                          uint8_t prefix[]{uint8_t(question >> 8), uint8_t(question)};
                          check(write(fd, prefix, 2) == 2 &&
                                    write(fd, bytes, question) == ssize_t(question),
                                "IPv6 DNS TCP answer");
                          close(fd);
                      } else
                          check(sendto(fd, bytes, question, 0, reinterpret_cast<sockaddr*>(&peer),
                                       length) == ssize_t(question),
                                "IPv6 DNS UDP answer");
                  }
                  return nullptr;
              },
              &responder),
          "IPv6 DNS responder thread");
    const char* names[]{"udp6.example", "tcp6.example"};
    for (const char* name : names) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* result = nullptr;
        const int lookup = getaddrinfo(name, "80", &hints, &result);
        if (lookup || !result || result->ai_next ||
            reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr.s_addr != htonl(0xc0000206))
            fprintf(stderr,
                    "IPv6 DNS diagnostic name=%s gai=%d result=%p udp=%u tcp=%u address=%x\n", name,
                    lookup, result, responder.datagrams, responder.streams,
                    result ? reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr.s_addr : 0);
        check(!lookup && result && !result->ai_next &&
                  reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr.s_addr ==
                      htonl(0xc0000206),
              "DNS lookup over IPv6 transport");
        freeaddrinfo(result);
    }
    __atomic_store_n(&responder.stop, true, __ATOMIC_RELEASE);
    pthread_join(thread, nullptr);
    check(responder.datagrams == 2 && responder.streams == 1, "IPv6 DNS UDP/TCP exchange evidence");
    close(responder.udp);
    close(responder.tcp);
    const auto generation = config.policy.generation;
    config = saved;
    config.policy.generation = generation;
    config.policy.operation = 1;
    check(!tunix_network_management(admin, &policy), "IPv6 DNS restore policy");
    close(admin);
    puts("network IPv6 DNS: native UDP, TCP fallback and scoped policy passed");
}

static void ipv6_management_live() {
    const int writer = tunix_network_management_open(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE);
    const int reader = tunix_network_management_open(TUNIX_NET_INSPECT);
    check(writer >= 0 && reader >= 0, "IPv6 management descriptions");
    tunix_net_message inventory{};
    inventory.version = TUNIX_NET_VERSION;
    inventory.size = sizeof(inventory);
    inventory.operation = TU_NET_SNAPSHOT;
    check(!tunix_network_management(reader, &inventory), "IPv6 admitted inventory");
    uint64_t attachment = 0;
    for (unsigned i = 0; i < inventory.count; ++i)
        if (inventory.records[i].kind == TU_NET_LINK && inventory.records[i].interface_id == 2)
            attachment = inventory.records[i].attachment;
    check(attachment, "IPv6 exact attachment");
    tunix_net_message request{};
    auto snapshot = [&] {
        request = {};
        request.version = TUNIX_NET_VERSION;
        request.size = sizeof(request);
        request.operation = TU_NET_IPV6;
        request.ipv6.interface_id = 2;
        request.ipv6.attachment = attachment;
        check(!tunix_network_management(reader, &request) && request.ipv6.count,
              "IPv6 scoped snapshot");
    };
    snapshot();
    auto edit = [&](unsigned operation) {
        request.cursor = 0;
        request.ipv6.operation = operation;
        request.ipv6.count = 1;
        auto& address = request.ipv6.records[0];
        address = {};
        address.interface_id = 2;
        address.attachment = attachment;
        address.kind = TU_NET_ADDRESS;
        address.address[0] = 0xfd;
        address.address[1] = 0x88;
        address.address[15] = 1;
        address.prefix = 64;
    };
    edit(TU_NET_IPV6_ADDRESS_ADD);
    check(tunix_network_management(reader, &request) == -1 && errno == EPERM,
          "IPv6 inspect rights cannot edit");
    check(!tunix_network_management(writer, &request), "IPv6 manual address starts DAD");
    const auto stale = request.generation;
    const int fd = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    sockaddr_in6 local{};
    local.sin6_family = AF_INET6;
    local.sin6_addr.s6_addr[0] = 0xfd;
    local.sin6_addr.s6_addr[1] = 0x88;
    local.sin6_addr.s6_addr[15] = 1;
    int bound = -1;
    for (unsigned i = 0; i < 300; ++i) {
        bound = bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local));
        if (!bound)
            break;
        check(errno == EADDRNOTAVAIL, "IPv6 manual DAD pending");
        const timespec delay{0, 10000000};
        nanosleep(&delay, nullptr);
    }
    check(!bound, "IPv6 manual address usable after DAD");
    edit(TU_NET_IPV6_ADDRESS_DELETE);
    request.generation = stale;
    check(tunix_network_management(writer, &request) == -1 && errno == EAGAIN,
          "IPv6 stale generation refused");
    snapshot();
    edit(TU_NET_IPV6_ADDRESS_DELETE);
    check(!tunix_network_management(writer, &request), "IPv6 bound manual address withdrawal");
    pollfd changed{fd, POLLIN, 0};
    check(poll(&changed, 1, 5000) == 1 && (changed.revents & (POLLERR | POLLHUP)),
          "IPv6 withdrawn socket readiness");
    sockaddr_in6 peer{};
    peer.sin6_family = AF_INET6;
    peer.sin6_addr.s6_addr[0] = 0xfe;
    peer.sin6_addr.s6_addr[1] = 0x80;
    peer.sin6_addr.s6_addr[15] = 2;
    peer.sin6_scope_id = 2;
    peer.sin6_port = htons(9000);
    check(sendto(fd, "x", 1, 0, reinterpret_cast<sockaddr*>(&peer), sizeof(peer)) == -1 &&
              errno == EADDRNOTAVAIL,
          "IPv6 stale bound socket cannot transmit");
    close(fd);
    snapshot();
    const auto mode = request.ipv6.mode;
    constexpr unsigned aliases = 96;
    network::configuration::Buffer<tunix_net_ipv6_record> records;
    for (unsigned i = 0; i < aliases; ++i) {
        tunix_net_ipv6_record address{};
        address.interface_id = 2;
        address.attachment = attachment;
        address.kind = TU_NET_ADDRESS;
        address.address[0] = 0xfd;
        address.address[1] = 0x89;
        address.address[15] = i + 1;
        address.prefix = 64;
        check(records.append(address), "allocate manual IPv6 address fixture");
    }
    tunix_net_vector vector{TUNIX_NET_VERSION,
                            sizeof(vector),
                            TU_NET_VECTOR_IPV6,
                            mode,
                            request.provider,
                            request.generation,
                            2,
                            attachment,
                            0,
                            -1,
                            0};
    check(network_admin::replace(writer, vector, records), "oversized IPv6 atomic replacement");
    unsigned found = 0;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        bool seen[aliases]{};
        found = 0;
        snapshot();
        for (;;) {
            for (unsigned i = 0; i < request.ipv6.count; ++i) {
                const auto& record = request.ipv6.records[i];
                const auto alias = record.address[15];
                if (record.kind == TU_NET_ADDRESS && record.address[0] == 0xfd &&
                    record.address[1] == 0x89 && alias && alias <= aliases && !seen[alias - 1]) {
                    seen[alias - 1] = true;
                    ++found;
                }
            }
            if (!request.cursor)
                break;
            if (tunix_network_management(reader, &request)) {
                check(errno == EAGAIN, "IPv6 snapshot retries only on a changed generation");
                break;
            }
        }
        if (found == aliases)
            break;
    }
    check(found == aliases, "IPv6 pagination retains every admitted alias");
    snapshot();
    vector.generation = request.generation;
    records.clear();
    check(network_admin::replace(writer, vector, records), "IPv6 empty-vector withdrawal");
    puts("network IPv6 capacity: 96 atomic aliases, paged inspection and withdrawal passed");
    close(reader);
    close(writer);
    puts("network IPv6 management: scoped rights, generations, DAD and bound withdrawal passed");
}

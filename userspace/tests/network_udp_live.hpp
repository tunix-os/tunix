// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/network_context.h>
#include <tunix/capability.h>
#include <tunix/sysctl.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/uio.h>

static void udp_buffer_options() {
    struct Tuning {
        const char* name;
        unsigned target;
        uint64_t previous{};
    } settings[]{
        {"net.core.rmem_default", 384 * 1024},
        {"net.core.wmem_default", 512 * 1024},
        {"net.core.rmem_max", 2 * 1024 * 1024},
        {"net.core.wmem_max", 3 * 1024 * 1024},
    };

    const auto tune = [](Tuning& setting, bool write, uint64_t value = 0) {
        tunix_sysctl_request request{};
        request.version = TUNIX_SYSCTL_VERSION;
        request.bytes = sizeof(request);
        request.operation = write ? TU_SYSCTL_WRITE : TU_SYSCTL_READ;
        request.value = value;
        strcpy(request.name, setting.name);
        check(!tunix_sysctl(&request), "UDP buffer policy sysctl");
        return request.value;
    };
    for (auto& setting : settings) {
        setting.previous = tune(setting, false);
        tune(setting, true, setting.target);
    }
    const auto read_buffer = [](int fd, int option) {
        int actual = 0;
        socklen_t size = sizeof(actual);
        check(!getsockopt(fd, SOL_SOCKET, option, &actual, &size) && size == sizeof(actual),
              "read UDP socket buffer");
        return unsigned(actual);
    };
    constexpr int families[]{AF_INET, AF_INET6}, options[]{SO_RCVBUF, SO_SNDBUF};
    for (int family : families) {
        const auto fd = socket(family, SOCK_DGRAM, 0);
        check(fd >= 0 && read_buffer(fd, SO_RCVBUF) == settings[0].target &&
                  read_buffer(fd, SO_SNDBUF) == settings[1].target,
              "UDP creation samples configured buffer defaults");
        for (int option : options) {
            const auto receive = option == SO_RCVBUF;
            const int large = 12 * 1024 * 1024, zero = 0, negative = -1;
            const auto ceiling = settings[receive ? 2 : 3].target * 2;
            check(!setsockopt(fd, SOL_SOCKET, option, &large, sizeof(large)) &&
                      read_buffer(fd, option) == ceiling,
                  "UDP buffer hint clamps and doubles above the old one-MiB ceiling");
            check(!setsockopt(fd, SOL_SOCKET, option, &zero, sizeof(zero)) &&
                      read_buffer(fd, option) == (receive ? 2304u : 4608u),
                  "UDP zero buffer hint selects the socket minimum");
            check(!setsockopt(fd, SOL_SOCKET, option, &negative, sizeof(negative)) &&
                      read_buffer(fd, option) == ceiling,
                  "UDP socket buffer hint uses Linux unsigned clamping");
        }
        close(fd);
    }
    for (auto& setting : settings)
        tune(setting, true, setting.previous);
}

static void udp_maximum_loopback(int sender, int receiver, unsigned length) {
    auto* bytes = static_cast<uint8_t*>(malloc(length + 1));
    auto* received = static_cast<uint8_t*>(malloc(length));
    check(bytes && received, "allocate UDP wire-limit fixtures");
    for (unsigned i = 0; i <= length; ++i)
        bytes[i] = i % 251;
    check(send(sender, bytes, length + 1, 0) == -1 && errno == EMSGSIZE,
          "UDP payload beyond IP wire length refused");
    iovec send_vectors[]{{bytes, 12289}, {bytes + 12289, length - 12289}};
    check(writev(sender, send_vectors, 2) == length, "UDP maximum gather write");
    pollfd event{receiver, POLLIN, 0};
    check(poll(&event, 1, 5000) == 1 && (event.revents & POLLIN), "UDP maximum datagram ready");
    auto* inaccessible = mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(inaccessible != MAP_FAILED && recv(receiver, inaccessible, length, 0) == -1 &&
              errno == EFAULT && !munmap(inaccessible, 4096),
          "UDP failed bulk copy retains the offered datagram");

    iovec prefix{received, 17};
    msghdr short_read{};
    short_read.msg_iov = &prefix;
    short_read.msg_iovlen = 1;
    check(recvmsg(receiver, &short_read, MSG_TRUNC | MSG_PEEK) == length &&
              (short_read.msg_flags & MSG_TRUNC) && !memcmp(received, bytes, 17),
          "UDP short peek returns the full wire length");
    iovec receive_vectors[]{{received, 8191}, {received + 8191, length - 8191}};
    check(readv(receiver, receive_vectors, 2) == length && !memcmp(received, bytes, length),
          "UDP maximum scatter read after failed copy and short peek");
    free(received);
    free(bytes);
}

static void copied_broker_burst(pid_t provider, bool retire = false) {
    constexpr unsigned count = 288;

    struct Client {
        int fd;
        int result{};
        pthread_t thread{};
    } clients[count];

    for (auto& client : clients) {
        client.fd = socket(AF_INET, SOCK_DGRAM, 0);
        check(client.fd >= 0, "prepare burst socket");
    }
    const int closing = socket(AF_INET, SOCK_DGRAM, 0);
    check(closing >= 0, "prepare prepaid release during copied burst");

    auto pending = [] {
        tunix_sysctl_request request{};
        request.version = TUNIX_SYSCTL_VERSION;
        request.bytes = sizeof(request);
        request.operation = TU_SYSCTL_READ;
        strcpy(request.name, "net.broker_rpc_pending");
        check(!tunix_sysctl(&request), "read copied RPC occupancy");
        return request.value;
    };

    check(!kill(provider, SIGSTOP), "stop provider before concurrent copied RPCs");
    int status;
    check(waitpid(provider, &status, WUNTRACED) == provider && WIFSTOPPED(status),
          "copied RPC provider parked");
    for (auto& client : clients)
        check(!pthread_create(
                  &client.thread, nullptr,
                  [](void* argument) -> void* {
                      auto& state = *static_cast<Client*>(argument);
                      sockaddr_in address{};
                      socklen_t bytes = sizeof(address);
                      state.result =
                          getsockname(state.fd, reinterpret_cast<sockaddr*>(&address), &bytes)
                              ? errno
                              : 0;
                      return nullptr;
                  },
                  &client),
              "start copied RPC caller");
    check(!close(closing), "enqueue prepaid release during copied burst");
    timespec start{};
    check(!clock_gettime(CLOCK_MONOTONIC, &start), "copied admission deadline");
    while (pending() < count) {
        timespec now{};
        check(!clock_gettime(CLOCK_MONOTONIC, &now) &&
                  (now.tv_sec - start.tv_sec) * 1000000000ll + now.tv_nsec - start.tv_nsec <
                      2000000000ll,
              "288 copied requests admitted while provider is parked");
        const timespec pause{0, 1000000};
        nanosleep(&pause, nullptr);
    }
    check(!kill(provider, retire ? SIGKILL : SIGCONT),
          retire ? "force provider loss with queued RPCs" : "resume copied RPC provider");
    for (auto& client : clients) {
        check(!pthread_join(client.thread, nullptr) && client.result == (retire ? EIO : 0),
              "expected copied RPC result on its original caller");
        close(client.fd);
    }
    check(!pending(), "copied RPC request index drained");
    puts(retire ? "nic-test: 288 pending copied RPCs retired on provider loss"
                : "nic-test: 288 pending copied RPCs completed and drained");
}

/** Called by the isolated NIC fixture after authenticated network publication.
 * Uses the public libc/FD path, not provider-private control operations. */
static int udp_live(int scope, unsigned interfaces) {
    udp_buffer_options();
    check(tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET, (uint64_t(1) << 32) + 4, 0,
                         scope, 0, 0) == -EINVAL,
          "UDP context command narrowing rejected");
    check(!tunix_network_context(scope), "select process network context");
    const int a = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const int b = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP);
    check(a >= 0 && b >= 0, "UDP socket descriptions");
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(!bind(b, reinterpret_cast<sockaddr*>(&local), sizeof(local)), "UDP ephemeral bind");
    socklen_t size = sizeof(local);
    check(!getsockname(b, reinterpret_cast<sockaddr*>(&local), &size) && size == sizeof(local) &&
              ntohs(local.sin_port) >= 49152,
          "UDP local endpoint");
    check(bind(a, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == -1 && errno == EADDRINUSE,
          "UDP cross-owner bind conflict");
    check(!connect(a, reinterpret_cast<sockaddr*>(&local), sizeof(local)), "UDP connect");
    sockaddr_in peer{};
    size = sizeof(peer);
    check(!getpeername(a, reinterpret_cast<sockaddr*>(&peer), &size) &&
              peer.sin_port == local.sin_port,
          "UDP peer name");
    char bytes[32]{};
    check(tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET, 1, 0, 0, 0, 0) == -EPERM,
          "UDP provider commands require signed network role");
    check(recv(b, bytes, sizeof(bytes), 0) == -1 && errno == EAGAIN, "UDP empty nonblocking");
    check(send(a, "hello", 5, 0) == 5, "UDP local send");
    pollfd event{b, POLLIN, 0};
    check(poll(&event, 1, 5000) == 1 && (event.revents & POLLIN), "UDP poll readiness");
    check(recv(b, bytes, 2, MSG_PEEK | MSG_TRUNC) == 5 && !memcmp(bytes, "he", 2),
          "UDP peek and full datagram length");
    auto* fault = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(fault != MAP_FAILED && !mprotect(static_cast<char*>(fault) + 4096, 4096, PROT_NONE),
          "UDP partial copy fixture");
    check(recv(b, static_cast<char*>(fault) + 4094, 5, 0) == -1 && errno == EFAULT,
          "UDP failed payload copy cancels offer");
    size = sizeof(peer);
    check(recvfrom(b, bytes, sizeof(bytes), 0, reinterpret_cast<sockaddr*>(&peer),
                   reinterpret_cast<socklen_t*>(static_cast<char*>(fault) + 4096)) == -1 &&
              errno == EFAULT,
          "UDP failed address copy cancels offer");
    check(recv(b, bytes, sizeof(bytes), 0) == 5 && !memcmp(bytes, "hello", 5),
          "UDP cancelled datagram retained");
    check(send(a, "", 0, 0) == 0 && poll(&event, 1, 5000) == 1 && recv(b, bytes, 32, 0) == 0,
          "UDP zero-length datagram");
    iovec vectors[]{{const_cast<char*>("ab"), 2}, {const_cast<char*>("cd"), 2}};
    msghdr message{};
    message.msg_iov = vectors;
    message.msg_iovlen = 2;
    check(sendmsg(a, &message, 0) == 4 && poll(&event, 1, 5000) == 1, "UDP gather send");
    vectors[0] = {bytes, 1};
    vectors[1] = {bytes + 1, 1};
    check(recvmsg(b, &message, 0) == 2 && (message.msg_flags & MSG_TRUNC) &&
              !memcmp(bytes, "ab", 2),
          "UDP scatter truncation");
    vectors[0] = {const_cast<char*>("first"), 5};
    vectors[1] = {static_cast<char*>(fault) + 4096, 1};
    check(sendmsg(a, &message, 0) == -1 && errno == EFAULT &&
              recv(b, bytes, sizeof(bytes), 0) == -1 && errno == EAGAIN,
          "UDP failed gather has no transmitted prefix");
    check(send(a, "meta", 4, 0) == 4 && poll(&event, 1, 5000) == 1, "UDP metadata fixture");
    vectors[0] = {bytes, sizeof(bytes)};
    message.msg_iovlen = 1;
    memcpy(fault, &message, sizeof(message));
    check(!mprotect(fault, 4096, PROT_READ) && recvmsg(b, static_cast<msghdr*>(fault), 0) == -1 &&
              errno == EFAULT && recv(b, bytes, sizeof(bytes), 0) == 4 && !memcmp(bytes, "meta", 4),
          "UDP failed header copy preserves datagram");
    check(!munmap(fault, 8192), "UDP fault fixture release");
    check(write(a, "vfs", 3) == 3 && poll(&event, 1, 5000) == 1 &&
              read(b, bytes, sizeof(bytes)) == 3 && !memcmp(bytes, "vfs", 3),
          "UDP ordinary VFS read/write");
    vectors[0] = {const_cast<char*>("ab"), 2};
    vectors[1] = {const_cast<char*>("cd"), 2};
    check(writev(a, vectors, 2) == 4 && poll(&event, 1, 5000) == 1, "UDP VFS vector write");
    vectors[0] = {bytes, 2};
    vectors[1] = {bytes + 2, 2};
    check(readv(b, vectors, 2) == 4 && !memcmp(bytes, "abcd", 4), "UDP VFS vector read");
    udp_maximum_loopback(a, b, 65507);
    const auto child = fork();
    check(child >= 0, "UDP context fork");
    if (!child) {
        check(!tunix_cap_enter() && tunix_network_context(scope) == -1 && errno == EPERM,
              "UDP confined context retained but not replaced");
        const int inherited = socket(AF_INET, SOCK_DGRAM, 0);
        check(inherited >= 0 && send(a, "fork", 4, 0) == 4,
              "UDP inherited context and description");
        close(inherited);
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "UDP child retirement");
    check(poll(&event, 1, 5000) == 1 && recv(b, bytes, sizeof(bytes), 0) == 4 &&
              !memcmp(bytes, "fork", 4),
          "UDP shared fork endpoint");
    for (unsigned i = 0; i < interfaces; ++i) {
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_addr.s_addr = htonl(0x0a000b02 + i * 256);
        remote.sin_port = htons(9000);
        check(sendto(b, "wire", 4, 0, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) == -1 &&
                  errno == ENETUNREACH,
              "UDP bound source route restriction");
        const int wire = socket(AF_INET, SOCK_DGRAM, 0);
        check(wire >= 0 && sendto(wire, "wire", 4, 0, reinterpret_cast<sockaddr*>(&remote),
                                  sizeof(remote)) == 4,
              "UDP physical send");
        pollfd incoming{wire, POLLIN, 0};
        check(poll(&incoming, 1, 5000) == 1 && recv(wire, bytes, sizeof(bytes), 0) == 4 &&
                  !memcmp(bytes, "wire", 4),
              "UDP independent wire peer");
        constexpr unsigned large_bytes = 65507;
        auto* large = static_cast<uint8_t*>(malloc(large_bytes));
        auto* response = static_cast<uint8_t*>(malloc(large_bytes));
        check(large && response, "allocate maximum IPv4 UDP fixtures");
        for (unsigned j = 0; j < large_bytes; ++j)
            large[j] = j % 251;
        check(sendto(wire, large, large_bytes, 0, reinterpret_cast<sockaddr*>(&remote),
                     sizeof(remote)) == large_bytes &&
                  poll(&incoming, 1, 5000) == 1 &&
                  recv(wire, response, large_bytes, 0) == large_bytes &&
                  !memcmp(large, response, large_bytes),
              "UDP bidirectional wire fragmentation");
        check(sendto(wire, "", 0, 0, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) == 0 &&
                  poll(&incoming, 1, 5000) == 1 && recv(wire, bytes, sizeof(bytes), 0) == 0,
              "UDP empty wire datagram");
        free(response);
        free(large);
        close(wire);
    }
    // SO_ERROR copyout is also transactional; a bad pointer must not clear it.
    const int refused = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in absent = local;
    absent.sin_port = htons(44001);
    check(refused >= 0 && !connect(refused, reinterpret_cast<sockaddr*>(&absent), sizeof(absent)) &&
              send(refused, "lost", 4, 0) == 4,
          "UDP unmatched local port");
    pollfd failed{refused, POLLERR, 0};
    check(poll(&failed, 1, 5000) == 1 && (failed.revents & POLLERR), "UDP ICMP error readiness");
    size = sizeof(int);
    check(getsockopt(refused, SOL_SOCKET, SO_ERROR, reinterpret_cast<void*>(1), &size) == -1 &&
              errno == EFAULT,
          "UDP failed error copy cancels clear");
    int error = 0;
    check(!getsockopt(refused, SOL_SOCKET, SO_ERROR, &error, &size) && error == ECONNREFUSED,
          "UDP correlated port-unreachable error");
    check(!getsockopt(refused, SOL_SOCKET, SO_ERROR, &error, &size) && !error,
          "UDP error clear ACK");
    close(refused);
    const int timed = socket(AF_INET, SOCK_DGRAM, 0);
    timeval timeout{0, 20000};
    check(timed >= 0 && !setsockopt(timed, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
              recv(timed, bytes, sizeof(bytes), 0) == -1 && errno == EAGAIN,
          "UDP blocking absolute receive timeout");
    close(timed);
    // An application sibling prevents changing the process-wide context.
    bool hold = true;
    pthread_t sibling;
    check(!pthread_create(
              &sibling, nullptr,
              [](void* p) -> void* {
                  while (__atomic_load_n(static_cast<bool*>(p), __ATOMIC_ACQUIRE)) {
                      const timespec delay{0, 1000000};
                      nanosleep(&delay, nullptr);
                  }
                  return nullptr;
              },
              &hold),
          "UDP context sibling");
    check(tunix_network_context(scope) == -1 && errno == EBUSY, "UDP multithread context refusal");
    __atomic_store_n(&hold, false, __ATOMIC_RELEASE);
    check(!pthread_join(sibling, nullptr), "UDP context sibling retirement");
    // Transfer a restricted open-file description through the ordinary UNIX FD path.
    int pair[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair), "UDP transfer channel");
    const int restricted = dup(b);
    check(restricted >= 0 &&
              !tunix_fd_rights_limit(restricted, TU_RIGHT_READ | TU_RIGHT_TRANSFER | TU_RIGHT_POLL),
          "UDP descriptor attenuation");
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
    char byte = 'x';
    iovec vector{&byte, 1};
    msghdr envelope{};
    envelope.msg_iov = &vector;
    envelope.msg_iovlen = 1;
    envelope.msg_control = control;
    envelope.msg_controllen = sizeof(control);
    auto* header = CMSG_FIRSTHDR(&envelope);
    header->cmsg_len = CMSG_LEN(sizeof(int));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(header), &restricted, sizeof(int));
    check(sendmsg(pair[0], &envelope, 0) == 1 && recvmsg(pair[1], &envelope, 0) == 1,
          "UDP SCM_RIGHTS transfer");
    int received;
    memcpy(&received, CMSG_DATA(CMSG_FIRSTHDR(&envelope)), sizeof(received));
    check(send(received, "x", 1, 0) == -1 && errno == EPERM && shutdown(received, SHUT_RD) == -1 &&
              errno == EPERM,
          "UDP transferred rights preserved");
    check(send(a, "fd", 2, 0) == 2 && poll(&event, 1, 5000) == 1 &&
              recv(received, bytes, 32, 0) == 2,
          "UDP transferred description shares receive queue");
    close(received);
    close(restricted);
    close(pair[0]);
    close(pair[1]);
    const auto exec_child = fork();
    check(exec_child >= 0, "UDP exec context child");
    if (!exec_child) {
        char closed_fd[24], inherited_fd[24];
        snprintf(closed_fd, sizeof(closed_fd), "%d", a);
        snprintf(inherited_fd, sizeof(inherited_fd), "%d", b);
        char path[] = "/bin/init", mode[] = "--udp-context-exec";
        char* arguments[]{path, mode, closed_fd, inherited_fd, nullptr};
        char* environment[]{nullptr};
        execve(path, arguments, environment);
        _exit(91);
    }
    check(waitpid(exec_child, &status, 0) == exec_child && WIFEXITED(status) &&
              !WEXITSTATUS(status),
          "UDP exec context, CLOEXEC and retained description");
    check(!shutdown(a, SHUT_WR) && send(a, "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE,
          "UDP write shutdown");
    check(!shutdown(b, SHUT_RD) && recv(b, bytes, sizeof(bytes), 0) == 0, "UDP read shutdown");
    close(a);
    close(b);
    puts("nic-test: UDP broker loopback, wire, fork, poll and copy cancellation passed");
    // Give final-description release commands time to retire before the fixture
    // deliberately stops NIC owners and proceeds to driver-loss qualification.
    const timespec delay{0, 20000000};
    nanosleep(&delay, nullptr);
    constexpr unsigned depth = 2304;
    rlimit saved;
    check(!getrlimit(RLIMIT_NOFILE, &saved), "UDP endpoint fixture file limits");
    const rlimit expanded{4096, saved.rlim_max < 4096 ? 4096 : saved.rlim_max};
    check(!setrlimit(RLIMIT_NOFILE, &expanded), "raise descriptor limit for endpoint growth");
    int bulk[depth];
    for (auto& fd : bulk) {
        fd = socket(AF_INET, SOCK_DGRAM, 0);
        check(fd >= 0, "UDP endpoint beyond former UID and global ceilings");
    }
    sockaddr_in large{};
    large.sin_family = AF_INET;
    large.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t large_bytes = sizeof(large);
    check(!bind(bulk[depth - 1], reinterpret_cast<sockaddr*>(&large), large_bytes) &&
              !getsockname(bulk[depth - 1], reinterpret_cast<sockaddr*>(&large), &large_bytes) &&
              large.sin_port,
          "high endpoint identity reaches its provider");
    for (auto fd : bulk)
        close(fd);
    check(!setrlimit(RLIMIT_NOFILE, &saved), "restore descriptor limit");
    puts("nic-test: 2304 simultaneous UDP endpoints passed");
    nanosleep(&delay, nullptr);
    // Exhaust publication slots, then verify CREATE cancellation returns its
    // provisional service endpoint instead of charging a permanently hidden FD.
    int filled[TU_OPEN_MAX];
    unsigned filled_count = 0;
    const int anchor = open("/dev/zero", O_RDONLY);
    check(anchor >= 0, "UDP descriptor rollback anchor");
    while (filled_count < TU_OPEN_MAX) {
        const int fd = dup(anchor);
        if (fd < 0)
            break;
        filled[filled_count++] = fd;
    }
    check(errno == EMFILE, "UDP descriptor table exhaustion");
    for (unsigned i = 0; i < 8; ++i)
        check(socket(AF_INET, SOCK_DGRAM, 0) == -1 && errno == EMFILE,
              "UDP CREATE offer rollback after FD publication failure");
    for (unsigned i = 0; i < filled_count; ++i)
        close(filled[i]);
    close(anchor);
    const int retained = socket(AF_INET, SOCK_DGRAM, 0);
    check(retained >= 0, "UDP quota recovery");
    puts("nic-test: UDP lifecycle, timeouts, rights, quota and exec passed");
    return retained;
}

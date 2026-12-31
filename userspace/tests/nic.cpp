// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/network_receive.hpp>
#include "../services/nic/protocol.hpp"
#include "../services/network/control.hpp"
#include "../services/supervisor.hpp"
#include <tunix.h>
#include <tunix/ipc.h>
#include <tunix/device.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <pthread.h>
#include <tunix/network_service.h>
#include <tunix/network_context.h>
#include <tunix/network_management.h>
#include "../tools/network_inventory.hpp"
#include "../tools/network_replace.hpp"
#include <netdb.h>
#include <tunix/dns_text.hpp>
#include <tunix/network_direct.hpp>
#include <tunix/service.h>
#include <tunix/capability.h>
#include <tunix/confinement.h>
#include <netinet/in.h>
#include <sys/uio.h>
#include <sys/time.h>

#if TUNIX_NIC_LAB || TUNIX_NIC_BOOT_TEST || TUNIX_N100_NIC_TEST
namespace {
using namespace raw_nic;
#if TUNIX_N100_NIC_TEST
int native_log = -1;
#endif

void check(bool okay, const char* why) {
    if (!okay) {
#if TUNIX_N100_NIC_TEST
        if (native_log >= 0) {
            dprintf(native_log, "FAILED %s errno=%d\n", why, errno);
            fsync(native_log);
        }
#endif
        printf("nic-test: FAILED %s errno=%d\n", why, errno);
        _exit(1);
    }
}
} // namespace

// These test helpers include public libc headers. Giving epoll_event or
// rlimit internal linkage here would change the types of the C APIs at LTO.
#if TUNIX_NIC_MULTI_TEST
#include "discovery_pressure.hpp"
#include "network_udp_live.hpp"
#include "network_direct_live.hpp"
#include "network_tcp_live.hpp"
#include "network_ipv6_live.hpp"
#include "network_management_live.hpp"
#include "network_resolver_live.hpp"
#endif

namespace {
struct Client {
    int fd;
    uint64_t instance, sequence = 0;
    uint8_t message[max_message];

    explicit Client(int scope) {
        tunix_service_endpoint endpoint{};
        check(!tunix_service_query(scope, &endpoint), "current endpoint");
        instance = endpoint.instance;
        fd = tunix_service_connect(scope, "ethernet", 0);
        check(fd >= 0, "connect raw service");
        ucred peer{};
        socklen_t size = sizeof(peer);
        check(!getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) && peer.pid == endpoint.pid &&
                  peer.uid == 2,
              "kernel peer identity");
    }

    ~Client() {
        close(fd);
    }

    unsigned exchange(unsigned op, const uint8_t* data = nullptr, unsigned bytes = 0) {
        Header header{uint16_t(op), instance, ++sequence, bytes, 0};
        encode(message, header);
        if (bytes)
            memcpy(message + header_size, data, bytes);
        check(send(fd, message, header_size + bytes, MSG_NOSIGNAL) == ssize_t(header_size + bytes),
              "request");
        pollfd event{fd, POLLIN, 0};
        check(poll(&event, 1, 5000) == 1, "reply deadline");
        const auto count = recv(fd, message, sizeof(message), 0);
        check(count > 0 && decode(message, count, header) && header.operation == (op | reply) &&
                  header.instance == instance && header.sequence == sequence && !header.error,
              "reply identity");
        return header.bytes;
    }

    void rejected(bool stale) {
        Header h{info, stale ? instance + 1 : instance, stale ? ++sequence : sequence, 0, 0};
        encode(message, h);
        check(send(fd, message, header_size, MSG_NOSIGNAL) == ssize_t(header_size),
              "bad request send");
        pollfd event{fd, POLLIN, 0};
        check(poll(&event, 1, 2000) == 1 && recv(fd, message, sizeof(message), 0) == 0,
              "stale identity or duplicate sequence closes connection");
    }

    void traffic(unsigned rounds) {
        check(exchange(info) == 8 && get(message + header_size + 6, 2) == max_frame,
              "NIC information");
        const auto mac = get(message + header_size, 6);
        for (unsigned n = 0; n < rounds; ++n) {
            const unsigned sizes[]{60, 128, 512, 1514};
            const unsigned size = sizes[n % 4];
            uint8_t frame[max_frame];
            put(frame, 0x020000000002ull, 6);
            put(frame + 6, mac, 6);
            frame[12] = 0x88;
            frame[13] = 0xb5;
            for (unsigned j = 14; j < size; ++j)
                frame[j] = uint8_t(j + n);
            check(exchange(transmit, frame, size) == 0, "TX completion");
            // The isolated host peer swaps Ethernet addresses and echoes the payload.
            uint8_t destination[6];
            memcpy(destination, frame, 6);
            memcpy(frame, frame + 6, 6);
            memcpy(frame + 6, destination, 6);
            check(exchange(receive) == size && !memcmp(message + header_size, frame, size),
                  "RX contents");
        }
    }
};
#if TUNIX_NIC_MULTI_TEST
uint64_t device_mac(service::Supervisor& supervisor) {
    Client client(supervisor.scope());
    check(client.exchange(info) == 8, "multi NIC identity");
    const auto mac = get(client.message + header_size, 6);
    // Duplicate-sequence rejection observes remote close before the next client
    // connects; local close alone does not acknowledge remote retirement.
    client.rejected(false);
    return mac;
}

void* concurrent_traffic(void* scope) {
    Client client(*static_cast<int*>(scope));
    client.traffic(20);
    return nullptr;
}

void handshake_growth(int scope) {
    int stalled[48];
    for (auto& fd : stalled) {
        fd = tunix_service_connect(scope, "ethernet", SOCK_NONBLOCK);
        check(fd >= 0, "open stalled NIC control peer");
    }
    Client healthy(scope);
    check(healthy.exchange(statistics) == 48, "healthy NIC control peer bypasses stalls");
    for (auto fd : stalled) {
        pollfd event{fd, POLLIN, 0};
        check(!poll(&event, 1, 0) && !close(fd), "stalled peers remain admitted until close");
    }
    puts("nic-test: 48 stalled control peers and healthy statistics passed");
}

void delegation_tests(service::Supervisor& first_driver, service::Supervisor& second_driver) {
    const int first = first_driver.scope(), second = second_driver.scope();
    handshake_growth(first);
    const auto child = fork();
    check(child >= 0, "UID forgery child");
    if (!child) {
        check(!setuid(7), "ordinary UID matches service UID");
        const int connection = tunix_service_connect(first, "ethernet", SOCK_NONBLOCK);
        check(connection >= 0, "ordinary explicit scope connection");
        tunix_service_peer peer{};
        socklen_t size = sizeof(peer);
        check(!getsockopt(connection, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &size) &&
                  size == sizeof(peer) && !peer.role && !peer.flags && !peer.incarnation &&
                  !peer.image && !peer.provider,
              "ordinary transport carries no delegation");
        pollfd event{connection, POLLIN, 0};
        char byte;
        check(poll(&event, 1, 5000) == 1 && recv(connection, &byte, 1, 0) == 0,
              "UID alone does not authorize NIC");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "UID forgery denied");
    tunix_network_launch input{
        TUNIX_NETWORK_LAUNCH_VERSION, sizeof(input), 2, 0, {first, first}, 0};
    tunix_service_launch service{};
    check(tunix_service_start_network(&input, &service) == -1 && errno == EINVAL,
          "duplicate NIC delegation rollback");
    input.scopes[1] = second;
    // Failed publication must return every provisional directory and role slot.
    auto* readonly = mmap(nullptr, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(readonly != MAP_FAILED, "read-only launch result");
    int failed = -1;
    for (unsigned i = 0; i < 5000; ++i) {
        failed = tunix_service_start_network(&input, static_cast<tunix_service_launch*>(readonly));
        if (!failed || errno != EAGAIN)
            break;
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    check(failed == -1 && errno == EFAULT, "delegation copyout rollback");
    check(!munmap(readonly, 4096), "release read-only launch result");
    // Exercise both cardinalities, including absence of the optional FD 7.
    for (unsigned count = 2; count; --count) {
        input.count = count;
        input.scopes[1] = count == 2 ? second : -1;
        int result = -1;
        for (unsigned i = 0; i < 5000; ++i) {
            const tunix_network_launch_vector vector{TUNIX_NETWORK_LAUNCH_VECTOR_VERSION,
                                                     sizeof(vector),
                                                     count,
                                                     0,
                                                     uintptr_t(input.scopes),
                                                     0};
            result = count == 2 ? tunix_service_start_network_vector(&vector, &service)
                                : tunix_service_start_network(&input, &service);
            if (!result || errno != EAGAIN)
                break;
            const timespec delay{0, 1000000};
            nanosleep(&delay, nullptr);
        }
        check(!result, "controlled network launch");
        pollfd ready{service.ready, POLLIN, 0};
        char byte;
        const auto polled = poll(&ready, 1, 10000);
        const auto got = polled == 1 ? read(service.ready, &byte, 1) : -1;
        if (polled != 1 || got != 1 || byte != 1) {
            const auto child = waitpid(service.pid, &status, WNOHANG);
            printf("nic-test: network pid=%d poll=%d events=%x read=%ld collected=%d status=%x\n",
                   service.pid, polled, ready.revents, long(got), child, status);
        }
        check(polled == 1 && got == 1 && byte == 1, "network delegated startup ready");
        network_management_live(service.scope);
        const int old_resolver = network_resolver_live();
        if (count == 2) {
            const int tune_fd =
                tunix_network_management_open(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE);
            check(tune_fd >= 0, "fairness tuning capability");
            const char* work_names[]{"net.work.cross_items", "net.work.timer_items",
                                     "net.work.direct_batch"};
            for (const auto* name : work_names) {
                tunix_net_message m{};
                m.version = TUNIX_NET_VERSION;
                m.size = sizeof(m);
                m.operation = TU_NET_TUNING;
                m.tuning.version = TUNIX_SYSCTL_VERSION;
                m.tuning.bytes = sizeof(m.tuning);
                m.tuning.operation = TU_SYSCTL_READ;
                strcpy(m.tuning.name, name);
                check(!tunix_network_management(tune_fd, &m), "fairness tuning generation");
                m.tuning.operation = TU_SYSCTL_WRITE;
                m.tuning.value = 1;
                m.tuning.flags = 0;
                m.tuning.minimum = m.tuning.maximum = m.tuning.initial = 0;
                m.tuning.unit[0] = 0;
                check(!tunix_network_management(tune_fd, &m), "single-item live fairness profile");
            }
            auto tuning = [&](const char* name, unsigned operation, uint64_t value = 0) {
                tunix_net_message m{};
                m.version = TUNIX_NET_VERSION;
                m.size = sizeof(m);
                m.operation = TU_NET_TUNING;
                m.tuning.version = TUNIX_SYSCTL_VERSION;
                m.tuning.bytes = sizeof(m.tuning);
                m.tuning.operation = TU_SYSCTL_READ;
                strcpy(m.tuning.name, name);
                check(!tunix_network_management(tune_fd, &m), "live capacity setting read");
                if (operation == TU_SYSCTL_WRITE) {
                    m.tuning.operation = TU_SYSCTL_WRITE;
                    m.tuning.value = value;
                    m.tuning.flags = 0;
                    m.tuning.minimum = m.tuning.maximum = m.tuning.initial = 0;
                    m.tuning.unit[0] = 0;
                    check(!tunix_network_management(tune_fd, &m), "live capacity setting write");
                }
                return m.tuning.value;
            };
            constexpr auto quote = "net.icmp.quote_history_bytes";
            const auto quote_bytes = tuning(quote, TU_SYSCTL_READ);
            check(quote_bytes &&
                      tuning(quote, TU_SYSCTL_WRITE, quote_bytes / 2) == quote_bytes / 2 &&
                      tuning(quote, TU_SYSCTL_READ) == quote_bytes / 2 &&
                      tuning(quote, TU_SYSCTL_WRITE, quote_bytes) == quote_bytes,
                  "ICMP history budget changes and restores");
            constexpr auto slaac = "net.ipv6.slaac_max_addresses";
            const auto addresses = tuning(slaac, TU_SYSCTL_READ);
            check(addresses == 16 && tuning(slaac, TU_SYSCTL_WRITE, 0) == 0 &&
                      tuning(slaac, TU_SYSCTL_READ) == 0 &&
                      tuning(slaac, TU_SYSCTL_WRITE, addresses) == addresses,
                  "SLAAC address limit can be disabled and restored");
            close(tune_fd);
        }
        const int old_management = tunix_network_management_open(TUNIX_NET_INSPECT);
        check(old_management >= 0, "retain administrative incarnation");
        network_direct_live(service.scope, service.pid);
        if (count == 2)
            copied_broker_burst(service.pid);
        const int old_socket = udp_live(service.scope, count);
        tcp_live(count);
        ipv6_live(count);
        ipv6_dns_live();
        ipv6_management_live();
        auto* retired_control = network_enroll(old_socket);
        {
            const network::ControlRequest stop{1, 4, 6, 0};
            const int fd = tunix_service_connect(service.scope, "network", SOCK_NONBLOCK);
            check(fd >= 0 && send(fd, &stop, sizeof(stop), MSG_NOSIGNAL) == sizeof(stop),
                  "UDP fixture retirement request");
            pollfd completed{fd, POLLIN, 0};
            char done;
            check(poll(&completed, 1, 15000) == 1 && recv(fd, &done, 1, 0) == 1 && done == 1,
                  "UDP fixture retirement completion");
            close(fd);
        }
        if (count == 2) {
            const auto begin_control = [&](int descriptor, unsigned operation) {
                const network::ControlRequest request{1, operation, descriptor, 0};
                const int fd = tunix_service_connect(service.scope, "network", SOCK_NONBLOCK);
                check(fd >= 0 &&
                          send(fd, &request, sizeof(request), MSG_NOSIGNAL) == sizeof(request),
                      "network supervisor notification");
                return fd;
            };
            const auto finish_control = [&](int fd, char expected) {
                pollfd ready{fd, POLLIN, 0};
                char done;
                check(poll(&ready, 1, 15000) == 1 && recv(fd, &done, 1, 0) == 1 && done == expected,
                      "network supervisor response");
            };
            const auto control_request = [&](int descriptor, unsigned operation) {
                const int fd = begin_control(descriptor, operation);
                finish_control(fd, 1);
                close(fd);
            };
            tunix_service_endpoint before{}, after{};
            check(!tunix_service_query(second, &before), "peer before network replacement");
            const int loss = begin_control(6, 3);
            finish_control(loss, 2);
            const int unaffected = begin_control(7, 1);
            check(!kill(first_driver.pid(), SIGSTOP) && !first_driver.stop(20) &&
                      WIFSIGNALED(first_driver.status()),
                  "forced shared NIC loss");
            finish_control(loss, 1);
            close(loss);
            finish_control(unaffected, 1);
            close(unaffected);
            check(!first_driver.start(5000), "replace delegated NIC");
            control_request(6, 2);
            tunix_network_delegate fresh{1, sizeof(fresh), service.scope, first, -1, 0, 0};
            check(!tunix_service_delegate_nic(&fresh) && fresh.recipient == service.instance,
                  "fresh process-bound delegation");
            control_request(fresh.descriptor, 1);
            check(!tunix_service_query(second, &after) && before.instance == after.instance,
                  "fresh attachment leaves peer incarnation unchanged");
            puts("nic-test: stale scope refused and fresh live-process delegation passed");
        }
        close(service.stop);
        check(waitpid(service.pid, &status, 0) == service.pid && WIFEXITED(status) &&
                  !WEXITSTATUS(status),
              "network probe service retirement");
        check(!retired_control->open, "provider loss closes exact socket mappings");
        tunix_resolve_result old_result{};
        pollfd resolver_lost{old_resolver, POLLIN, 0};
        check(poll(&resolver_lost, 1, 0) == 1 && (resolver_lost.revents & POLLERR) &&
                  read(old_resolver, &old_result, sizeof(old_result)) == -1 && errno == EIO,
              "DNS retired handle cannot reconnect");
        close(old_resolver);
        pollfd old{old_socket, POLLIN | POLLOUT, 0};
        check(poll(&old, 1, 0) == 1 && (old.revents & POLLERR) &&
                  send(old_socket, "x", 1, 0) == -1 && errno == EIO,
              "UDP provider loss fails old descriptions");
        check(socket(AF_INET, SOCK_DGRAM, 0) == -1 && errno == ENETUNREACH,
              "UDP dead context cannot reconnect");
        tunix_net_message retired{};
        retired.version = 1;
        retired.size = sizeof(retired);
        retired.operation = TU_NET_SNAPSHOT;
        check(tunix_network_management(old_management, &retired) == -1,
              "retired management cannot reconnect");
        close(old_management);
        close(old_socket);
        close(service.ready);
        close(service.scope);
    }
    // Purposely lose a loopback-only provider with pending calls. Its test can
    // exercise broker retirement without invalidating the NIC owners needed
    // by the following raw-traffic and restart checks.
    const tunix_network_launch local{
        TUNIX_NETWORK_LAUNCH_VERSION, sizeof(local), 0, 0, {-1, -1}, 0};
    check(!tunix_service_start_network(&local, &service), "start loopback RPC loss fixture");
    pollfd ready{service.ready, POLLIN, 0};
    char byte;
    check(poll(&ready, 1, 10000) == 1 && read(service.ready, &byte, 1) == 1 && byte == 1 &&
              !tunix_network_context(service.scope),
          "loopback RPC loss fixture ready");
    tcp_backlog_live();
    const int datagram = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t bytes = sizeof(address);
    check(datagram >= 0 && !bind(datagram, reinterpret_cast<sockaddr*>(&address), bytes) &&
              !getsockname(datagram, reinterpret_cast<sockaddr*>(&address), &bytes),
          "NIC-free UDP endpoint");
    pollfd incoming{datagram, POLLIN, 0};
    check(sendto(datagram, "x", 1, 0, reinterpret_cast<sockaddr*>(&address), bytes) == 1 &&
              poll(&incoming, 1, 5000) == 1 && (incoming.revents & POLLIN) &&
              recv(datagram, &byte, 1, 0) == 1 && byte == 'x',
          "NIC-free UDP loopback transfer");
    close(datagram);
    puts("nic-test: IPv4 TCP and UDP loopback passed with no NICs");
    copied_broker_burst(service.pid, true);
    check(waitpid(service.pid, &status, 0) == service.pid && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL,
          "collect loopback provider after loss");
    close(service.stop);
    close(service.ready);
    close(service.scope);
    puts("nic-test: process-bound delegation, UID forgery and launch rollback passed");
}

void multi_nic_tests() {
    DiscoveryPressure drivers(2), network(7);
    service::Supervisor first(TU_ROLE_NIC), second(TU_ROLE_NIC);
    check(!first.start(5000) && !second.start(5000), "two independent NIC drivers");
    const auto a = device_mac(first), b = device_mac(second);
    check(a != b, "distinct device identities");
    {
        service::Supervisor third(TU_ROLE_NIC);
        if (!third.start(5000)) {
            const auto c = device_mac(third);
            check(c != a && c != b, "third distinct NIC");
            int32_t scopes[]{first.scope(), second.scope(), third.scope()};
            tunix_network_launch_vector vector{
                TUNIX_NETWORK_LAUNCH_VECTOR_VERSION, sizeof(vector), 3, 0, uintptr_t(scopes), 0};
            tunix_service_launch pending{};
            scopes[2] = scopes[0];
            check(tunix_service_start_network_vector(&vector, &pending) == -1 && errno == EINVAL,
                  "third scope cannot repeat the first device");
            scopes[2] = third.scope();
            auto* readonly = mmap(nullptr, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            check(readonly != MAP_FAILED, "read-only vector launch result");
            check(tunix_service_start_network_vector(
                      &vector, static_cast<tunix_service_launch*>(readonly)) == -1 &&
                      errno == EFAULT,
                  "three admitted scopes reach copyout and roll back");
            check(!munmap(readonly, 4096), "release vector launch result");
            int launched = -1;
            for (unsigned i = 0; i < 5000; ++i) {
                launched = tunix_service_start_network_vector(&vector, &pending);
                if (!launched || errno != EAGAIN)
                    break;
                const timespec delay{0, 1000000};
                nanosleep(&delay, nullptr);
            }
            check(!launched, "three-scope live launch");
            pollfd ready{pending.ready, POLLIN, 0};
            char marker;
            check(poll(&ready, 1, 10000) == 1 && read(ready.fd, &marker, 1) == 1 && marker == 1 &&
                      !tunix_network_context(pending.scope),
                  "three-scope network ready");
            const int socket_fd = socket(AF_INET, SOCK_DGRAM, 0);
            sockaddr_in peer{};
            peer.sin_family = AF_INET;
            peer.sin_addr.s_addr = htonl(0x0a000d02);
            peer.sin_port = htons(9000);
            check(socket_fd >= 0 && sendto(socket_fd, "third", 5, 0,
                                           reinterpret_cast<sockaddr*>(&peer), sizeof(peer)) == 5,
                  "UDP send on third NIC");
            pollfd input{socket_fd, POLLIN, 0};
            char payload[5]{};
            check(poll(&input, 1, 5000) == 1 && recv(socket_fd, payload, sizeof(payload), 0) == 5 &&
                      !memcmp(payload, "third", sizeof(payload)),
                  "UDP echo on third NIC");
            close(socket_fd);
            puts("nic-test: third NIC UDP round trip passed");
            int status;
            check(write(pending.stop, "x", 1) == 1 &&
                      waitpid(pending.pid, &status, 0) == pending.pid && WIFEXITED(status) &&
                      WEXITSTATUS(status) == 0,
                  "retire three-interface network");
            close(pending.scope);
            close(pending.stop);
            close(pending.ready);
            check(!third.stop(), "third NIC retires independently");
            puts("nic-test: three-scope vector validation and rollback passed");
            puts("nic-test: third signed driver started and retired");
        }
    }
    delegation_tests(first, second);
    int scopes[]{first.scope(), second.scope()};
    pthread_t workers[2];
    check(!pthread_create(&workers[0], nullptr, concurrent_traffic, &scopes[0]) &&
              !pthread_create(&workers[1], nullptr, concurrent_traffic, &scopes[1]),
          "two NIC traffic workers");
    check(!pthread_join(workers[0], nullptr) && !pthread_join(workers[1], nullptr),
          "join NIC traffic");
    check(!first.stop() && !second.stop(), "stop both NIC drivers");
    // The lower catalog record is free. Policy-only selection would incorrectly
    // restart the second supervisor on that first card; exact binding must win.
    check(!second.start(5000) && device_mac(second) == b, "restart selects exact second NIC");
    {
        Client client(second.scope());
        client.traffic(12);
    }
    check(!first.start(5000) && device_mac(first) == a, "restart selects exact first NIC");
    {
        Client client(first.scope());
        client.traffic(12);
    }
    tunix_service_endpoint before{}, after{};
    check(!tunix_service_query(second.scope(), &before), "unaffected peer before crash");
    check(!kill(first.pid(), SIGSTOP) && !first.stop(20) && WIFSIGNALED(first.status()) &&
              WTERMSIG(first.status()) == SIGKILL,
          "force first NIC retirement");
    {
        Client client(second.scope());
        client.traffic(8);
    }
    check(!tunix_service_query(second.scope(), &after) && before.instance == after.instance &&
              before.pid == after.pid,
          "other NIC survives independently");
    check(!first.start(5000) && device_mac(first) == a, "exact restart after forced retirement");
    {
        Client client(first.scope());
        client.traffic(8);
    }
    check(!first.stop() && !second.stop(), "retire both NICs");
    puts(
        "nic-test: two drivers, concurrent traffic, exact-device restart and independent loss passed");
}
#endif

}

#if TUNIX_N100_NIC_TEST
namespace {
uint64_t native_now() {
    timespec time{};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

bool native_expect(bool okay, const char* why) {
    if (!okay && native_log >= 0) {
        dprintf(native_log, "FAILED %s errno=%d\n", why, errno);
        fsync(native_log);
    }
    return okay;
}

struct NativeFd {
    int fd = -1;

    ~NativeFd() {
        if (fd >= 0)
            close(fd);
    }
};

bool native_identity(int scope, uint64_t& instance, uint64_t& mac) {
    tunix_service_endpoint endpoint{};
    if (!native_expect(!tunix_service_query(scope, &endpoint), "native endpoint"))
        return false;
    NativeFd connection{tunix_service_connect(scope, "ethernet", 0)};
    if (!native_expect(connection.fd >= 0, "native INFO connect"))
        return false;
    uint8_t message[max_message];
    Header header{info, endpoint.instance, 1, 0, 0};
    encode(message, header);
    if (!native_expect(send(connection.fd, message, header_size, MSG_NOSIGNAL) == header_size,
                       "native INFO send"))
        return false;
    pollfd event{connection.fd, POLLIN, 0};
    if (!native_expect(poll(&event, 1, 5000) == 1, "native INFO deadline"))
        return false;
    const auto bytes = recv(connection.fd, message, sizeof(message), 0);
    if (!native_expect(bytes > 0 && decode(message, bytes, header) &&
                           header.operation == (info | reply) &&
                           header.instance == endpoint.instance && header.sequence == 1 &&
                           !header.error && header.bytes == 8,
                       "native INFO reply"))
        return false;
    instance = header.instance;
    mac = get(message + header_size, 6);
    return true;
}
}

// Exact-board opt-in fixture. Failures are durable diagnostics; PID 1 survives
// and supervisors retire their resources before the ordinary shell starts.
extern "C" void nic_native_tests() {
    native_log = open("/var/log/nic-native.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (native_log < 0)
        return;
    const bool passed = [] {
        service::Supervisor supervisor(TU_ROLE_NIC);
        uint64_t previous = 0, mac = 0;
        for (unsigned pass = 0; pass < 3; ++pass) {
            if (!native_expect(!supervisor.start(15000), "native controlled start/restart"))
                return false;
            uint64_t instance, current;
            if (!native_identity(supervisor.scope(), instance, current) ||
                !native_expect(instance != previous && current && (!mac || mac == current),
                               "native fresh incarnation and stable MAC"))
                return false;
            previous = instance;
            mac = current;
            if (pass == 1 && !native_expect(!kill(supervisor.pid(), SIGSTOP), "native suspend"))
                return false;
            if (!native_expect(!supervisor.stop(pass == 1 ? 20 : 5000), "native retirement") ||
                !native_expect(pass == 1 ? WIFSIGNALED(supervisor.status()) &&
                                               WTERMSIG(supervisor.status()) == SIGKILL
                                         : WIFEXITED(supervisor.status()) &&
                                               !WEXITSTATUS(supervisor.status()),
                               "native graceful/forced status"))
                return false;
        }
        return true;
    }();
    if (passed)
        dprintf(native_log, "identity, graceful and forced restart passed\n");
    fsync(native_log);
}

extern "C" void network_native_tests() {
    if (native_log < 0)
        return;
    const bool passed = [] {
        NativeFd management{tunix_network_management_open(TUNIX_NET_INSPECT)};
        if (!native_expect(management.fd >= 0, "native network inspection"))
            return false;
        // Fresh network providers quarantine non-atomic IPv4 IDs. Respect the
        // published recovery gate rather than treating delayed UDP as NIC loss.
        const auto deadline = native_now() + 130000000000ull;
        for (unsigned attempt = 0;; ++attempt) {
            tunix_net_message snapshot{};
            snapshot.version = TUNIX_NET_VERSION;
            snapshot.size = sizeof(snapshot);
            snapshot.operation = TU_NET_SNAPSHOT;
            if (!native_expect(!tunix_network_management(management.fd, &snapshot),
                               "native recovery status"))
                return false;
            if (!snapshot.quiet_remaining_ns)
                break;
            if (attempt == 130 || native_now() >= deadline) {
                errno = ETIMEDOUT;
                native_expect(false, "native recovery deadline");
                return false;
            }
            const timespec pause{1, 0};
            nanosleep(&pause, nullptr);
        }
        NativeFd socket_fd{socket(AF_INET, SOCK_DGRAM, 0)};
        if (!native_expect(socket_fd.fd >= 0, "native UDP socket"))
            return false;
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_port = htons(18772);
        peer.sin_addr.s_addr = htonl(0xc0a80168); // Explicit qualification peer 192.168.1.104.
        uint8_t sent[4096], received[4096];
        for (unsigned n = 0; n < sizeof(sent); ++n)
            sent[n] = uint8_t(n * 37 + 11);
        const unsigned sizes[]{16, 1400, 4096};
        for (unsigned bytes : sizes) {
            if (!native_expect(sendto(socket_fd.fd, sent, bytes, 0,
                                      reinterpret_cast<sockaddr*>(&peer),
                                      sizeof(peer)) == ssize_t(bytes),
                               "native UDP transmit"))
                return false;
            // Bound the fixture with readiness and a nonblocking final receive.
            pollfd ready{socket_fd.fd, POLLIN, 0};
            if (!native_expect(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLIN),
                               "native UDP receive deadline"))
                return false;
            if (!native_expect(recv(socket_fd.fd, received, sizeof(received), MSG_DONTWAIT) ==
                                       ssize_t(bytes) &&
                                   !memcmp(sent, received, bytes),
                               "native UDP echo and reassembly"))
                return false;
        }
        return true;
    }();
    if (passed)
        dprintf(native_log, "UDP LAN echo, fragmentation and reassembly passed\n");
    fsync(native_log);
    close(native_log);
    native_log = -1;
}

#endif

extern "C" void nic_tests() {
    const auto ordinary = fork();
    check(ordinary >= 0, "ordinary child");
    if (!ordinary) {
        tunix_service_launch denied{};
        check(tunix_service_role() == TU_ROLE_NONE &&
                  tunix_service_start_device(TU_ROLE_NIC, &denied) == -1 && errno == EPERM,
              "ordinary child cannot request NIC grant");
        char path[] = "/usr/libexec/drivers/e1000e-drv";
        char* argv[]{path, nullptr};
        char* env[]{nullptr};
        execve(path, argv, env);
        _exit(1);
    }
    int status;
    check(waitpid(ordinary, &status, 0) == ordinary && WIFEXITED(status) &&
              WEXITSTATUS(status) == 77,
          "signed NIC exec confers no authority");
#if TUNIX_NIC_MULTI_TEST
    multi_nic_tests();
    return;
#endif
    service::Supervisor supervisor(TU_ROLE_NIC);
    check(!supervisor.start(5000), "start NIC driver");
    uint64_t old;
    {
        Client client(supervisor.scope());
        old = client.instance;
        client.traffic(20);
        client.rejected(false);
    }
    {
        Client client(supervisor.scope());
        client.rejected(true);
    }
    check(!supervisor.stop() && WIFEXITED(supervisor.status()) && !WEXITSTATUS(supervisor.status()),
          "graceful stop");
    check(!supervisor.start(5000), "restart NIC driver");
    {
        Client client(supervisor.scope());
        check(client.instance != old, "fresh incarnation");
        client.traffic(12);
        check(!kill(supervisor.pid(), SIGSTOP), "stop driver execution");
        check(!supervisor.stop(20) && WIFSIGNALED(supervisor.status()) &&
                  WTERMSIG(supervisor.status()) == SIGKILL,
              "forced retirement");
    }
    check(!supervisor.start(5000), "restart after forced retirement");
    {
        Client client(supervisor.scope());
        client.traffic(8);
    }
    check(!supervisor.stop(), "final stop");
#if TUNIX_NIC_LAB
    bool empty = false;
    for (unsigned attempt = 0; attempt < 5000; ++attempt) {
        tunix_device_request r{};
        r.version = TUNIX_DEVICE_VERSION;
        r.size = sizeof(r);
        r.operation = TUNIX_DEVICE_STATUS;
        check(!ioctl(3, TUNIX_DEVICE_IOCTL, &r) && !r.sequence, "NIC fault/accounting status");
        if (!r.argument && !r.bytes) {
            empty = true;
            break;
        }
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    check(empty, "NIC grants and all 32-KiB arenas reclaimed");
#endif
    puts("nic-test: raw TX/RX ring wrap, identity, graceful/forced restart passed");
}
#endif

#if TUNIX_NIC_MULTI_TEST
extern "C" int network_udp_exec_test(const char* closed, const char* inherited) {
    const int a = atoi(closed), b = atoi(inherited);
    if (fcntl(a, F_GETFD) != -1 || errno != EBADF || fcntl(b, F_GETFD) < 0)
        return 92;
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return 93;
    close(fd);
    return 0;
}
#endif

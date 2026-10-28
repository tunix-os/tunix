#include "../services/nic/protocol.hpp"
#include "../services/supervisor.hpp"
#include <tunix.h>
#include <tunix/ipc.h>
#include <tunix/device.h>
#include <sys/ioctl.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <poll.h>

#if TUNIX_NIC_LAB || TUNIX_NIC_BOOT_TEST
namespace {
using namespace raw_nic;

void check(bool okay, const char* why) {
    if (!okay) {
        printf("nic-test: FAILED %s errno=%d\n", why, errno);
        _exit(1);
    }
}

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
}

extern "C" void nic_tests() {
    const auto ordinary = fork();
    check(ordinary >= 0, "ordinary child");
    if (!ordinary) {
        tunix_service_launch denied{};
        check(tunix_service_role() == TU_ROLE_NONE &&
                  tunix_service_start_device(TU_ROLE_NIC, &denied) == -1 && errno == EPERM,
              "ordinary child cannot request NIC grant");
        char path[] = "/bin/nic-driver";
        char* argv[]{path, nullptr};
        char* env[]{nullptr};
        execve(path, argv, env);
        _exit(1);
    }
    int status;
    check(waitpid(ordinary, &status, 0) == ordinary && WIFEXITED(status) &&
              WEXITSTATUS(status) == 77,
          "signed NIC exec confers no authority");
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

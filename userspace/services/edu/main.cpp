#include "device.hpp"
#include "../reference/runtime.hpp"
#include <tunix/capability.h>
#include <tunix/ipc.h>
#include <sys/socket.h>
#include <stdlib.h>
#include <string.h>

extern "C" int main(int argc, char** argv, char**) {
    using edu::check;
    if (argc == 3 && !strcmp(argv[1], "--retired-exec")) {
        check(fcntl(atoi(argv[2]), F_GETFD) == -1 && errno == EBADF,
              "exec closes operating handle");
        const auto child = fork();
        check(child >= 0, "exec detached CPU authority");
        if (!child) {
            _exit(0);
        }
        int status;
        check(waitpid(child, &status, 0) == child && status == 0, "post-exec fork completion");
        printf("device-user: successful exec detached device authority\n");
        return 0;
    }
    check(argc == 5, "driver arguments");
    const int ticket = atoi(argv[1]), scope = atoi(argv[2]), stop = atoi(argv[3]),
              ready = atoi(argv[4]);
    // The launcher passes exactly these handles; discard every unrelated inherited
    // descriptor before claiming physical authority (including the manager handle).
    for (int fd = 3; fd < 256; ++fd) {
        if (fd != ticket && fd != scope && fd != stop && fd != ready) {
            close(fd);
        }
    }
    edu::Device device;
    device.claim(ticket);
    const int listener =
        tunix_service_listen(scope, "edu", SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 4);
    close(scope);
    close(0);
    for (int fd = 1; fd <= 2; ++fd) {
        check(!tunix_fd_rights_limit(fd, TU_RIGHT_WRITE | TU_RIGHT_STAT), "diagnostic attenuation");
    }
    check(listener >= 0 && !tunix_device_rights_limit(0) && !tunix_cap_enter(),
          "driver confinement");
    service_reference::Config config{};
    config.workers = 1; // EDU has one hardware command slot; driver-local serialization.
    config.allowed_uid = geteuid();
    config.transform = edu::Device::transform;
    config.transform_context = &device;
    const char byte = 1;
    check(write(ready, &byte, 1) == 1, "driver ready");
    close(ready);
    service_reference::Statistics stats{};
    check(!service_reference::run_service(listener, stop, config, stats), "driver shutdown");
    check(stats.completed == 2 && !stats.remaining.requests && !stats.remaining.bytes &&
              !stats.remaining.responses,
          "service request credits");
    printf("device-user: confined EDU service DMA/IRQ copied/shared requests passed\n");
    // Deliberately rely on owner-loss retirement; arena and MMIO are still active.
    return 0;
}

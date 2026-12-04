#pragma once
#include "../services/control_packet.hpp"
#include "../services/display/lane_event.hpp"
#include "../services/display/presentation.hpp"
#include "../services/supervisor.hpp"
#include <tunix.h>
#include <tunix/display_inventory.h>
#include <tunix/display_surface.h>
#include <tunix/ipc.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdio.h>

namespace {
void check(bool, const char*);

#if TUNIX_SELF_TESTS
volatile uint32_t* render_guest_surface(int fd, uint64_t provider, bool relinquish) {
    using namespace tunix::display;
    const tunix_display_open fixture{0, 0, 0, 0, provider, 0};
    check(send(fd, &fixture, sizeof(fixture), MSG_NOSIGNAL) == sizeof(fixture),
          "GPU qualification session");
    service::control::Received offer;
    pollfd wake{fd, POLLIN, 0};
    uint64_t identity{}, incarnation{};
    check(poll(&wake, 1, 3000) == 1 &&
          service::control::receive(fd, &identity, sizeof(identity), offer) ==
              sizeof(identity) && identity && offer.count == 1,
          "GPU shared renderer enrollment");
    auto* memory = static_cast<uint8_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                                              MAP_SHARED, offer.descriptors[0], 0));
    check(memory != MAP_FAILED, "GPU renderer mapping");
    tunix_display_surface original{1, sizeof(original), TU_DISPLAY_ATTACH, -1, 0, 0, identity, 0};
    auto* read_only = static_cast<tunix_display_surface*>(mmap(nullptr, 4096,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(read_only != MAP_FAILED, "GPU rollback probe page");
    *read_only = original;
    check(!mprotect(read_only, 4096, PROT_READ) && tunix_display_mapping(read_only) < 0 &&
          errno == EFAULT && !munmap(read_only, 4096), "GPU failed attachment copyout");
    check(!tunix_display_mapping(&original), "GPU first renderer attachment");
    auto* old = reinterpret_cast<volatile uint32_t*>(original.address);
    old[0] = 7;
    check(send(fd, &identity, sizeof(identity), MSG_NOSIGNAL) == sizeof(identity) &&
          poll(&wake, 1, 3000) == 1 && recv(fd, &identity, sizeof(identity), MSG_TRUNC) == sizeof(identity) &&
          identity != original.identity && !old[0], "GPU explicit mapping withdrawal");
    old[0] = 99;
    service::control::Received feedback;
    check(poll(&wake, 1, 3000) == 1 &&
          service::control::receive(fd, &incarnation, sizeof(incarnation), feedback) ==
              sizeof(incarnation) && incarnation == provider && feedback.count == 1,
          "GPU renderer completion enrollment");
    auto* ack = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, feedback.descriptors[0], 0);
    check(ack != MAP_FAILED && mprotect(ack, 4096, PROT_READ | PROT_WRITE) == -1,
          "GPU completion mapping write ceiling");
    LaneEvent event;
    event.bind(reinterpret_cast<tunix::service::DirectionalState*>(memory),
               static_cast<const tunix::service::DirectionalState*>(ack));
    tunix_display_surface surface{1, sizeof(surface), TU_DISPLAY_ATTACH, -1, 0, 0, identity, 0};
    check(!tunix_display_mapping(&surface) && surface.bytes == 5 * 4096,
          "GPU process-bound pixel pages");
    auto* pixels = reinterpret_cast<uint32_t*>(surface.address);
    check(!pixels[0] && !pixels[79] && !pixels[80 * 48 - 1], "GPU fresh grant zeroes prior pixels");
    pixels[0] = 0x445566;
    const int child = fork();
    if (!child) {
        // The child retained the VA, but sees only its own zeroed pages.
        const bool inert = !pixels[0];
        pixels[0] = 99;
        tunix_display_surface retry{1, sizeof(retry), TU_DISPLAY_ATTACH, -1, 0, 0, identity, 0};
        _exit(inert && tunix_display_mapping(&retry) < 0 && errno == EPERM ? 0 : 1);
    }
    int status{};
    check(child > 0 && waitpid(child, &status, 0) == child && !status && pixels[0] == 0x445566,
          "GPU fork inherits inert pixels");
    for (unsigned y = 0; y < 48; ++y)
        for (unsigned x = 0; x < 80; ++x)
            pixels[y * 80 + x] = (x << 16) | (y << 8) | 0x57;
    auto& command = *reinterpret_cast<PresentationSlot*>(surface.address + 4 * 4096);
    auto* damage = reinterpret_cast<Damage*>(&command + 1);
    timespec begin{}, end{};
    for (uint64_t sequence = 1; sequence <= 33; ++sequence) {
        command.content = sequence;
        command.count = sequence == 1 ? 0 : 1;
        command.flags = sequence == 1 ? PresentationSlot::full : 0;
        if (sequence > 1) {
            const unsigned x = sequence - 2;
            damage[0] = {x, 0, 1, 1};
            pixels[x] ^= 0xff;
        }
        if (sequence == 2)
            clock_gettime(CLOCK_MONOTONIC, &begin);
        __atomic_store_n(&command.sequence, sequence, __ATOMIC_RELEASE);
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        const uint64_t deadline = uint64_t(now.tv_sec + 3) * 1000000000 + now.tv_nsec;
        check(!event.publish() && event.await(sequence, fd, deadline), "GPU external renderer release");
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    const auto ns = (end.tv_sec - begin.tv_sec) * 1000000000ll + end.tv_nsec - begin.tv_nsec;
    dprintf(1, "init: GPU renderer 32 one-pixel presents completed in %lld ns\n", ns);
    munmap(ack, 4096);
    munmap(memory, 4096);
    if (relinquish) {
        surface = {1, sizeof(surface), TU_DISPLAY_DETACH, -1, 0, 0, identity, 0};
        check(!tunix_display_mapping(&surface), "GPU renderer relinquish");
        surface.operation = TU_DISPLAY_ATTACH;
        check(tunix_display_mapping(&surface) == -1 && errno == EPERM,
              "GPU relinquished mapping cannot be reattached");
        return nullptr;
    }
    return pixels;
}

#endif

void qualify_live_session(int fd, int scope, uint64_t provider, const tunix_display_connector& connector) {
    using namespace tunix::display;
    // Hold idle discovery clients through inline-to-heap growth. The first
    // connection must still be usable and none of them owns the output.
    int idle[20];
    for (auto& client : idle) {
        client = tunix_service_connect(scope, "display", SOCK_NONBLOCK);
        pollfd pending{client, POLLIN, 0};
        char inventory[sizeof(tunix_display_inventory) + 16 * sizeof(tunix_display_connector)];
        check(client >= 0 && poll(&pending, 1, 3000) == 1 &&
              recv(client, inventory, sizeof(inventory), MSG_TRUNC) >=
                  ssize_t(sizeof(tunix_display_inventory)), "GPU concurrent inventory");
    }
    tunix_display_open open{1, 0, connector.width, connector.height, provider, 1};
    check(send(fd, &open, sizeof(open), MSG_NOSIGNAL) == sizeof(open), "GPU live mode request");
    pollfd ready{fd, POLLIN, 0};
    service::control::Received first, second;
    tunix_display_offer offer{};
    check(poll(&ready, 1, 5000) == 1 &&
          service::control::receive(fd, &offer, sizeof(offer), first) == sizeof(offer) &&
          offer.version == 1 && !offer.error && first.count == 1, "GPU live mode prepared");
    auto refused = [&](int fd, const tunix_display_open& request, unsigned error) {
        pollfd pending{fd, POLLIN, 0};
        tunix_display_offer reply{};
        return send(fd, &request, sizeof(request), MSG_NOSIGNAL) == sizeof(request) &&
            poll(&pending, 1, 3000) == 1 && recv(fd, &reply, sizeof(reply), MSG_TRUNC) ==
                sizeof(reply) && reply.error == error && !reply.identity;
    };
    check(refused(idle[0], open, EBUSY), "GPU exclusive output");
    auto invalid = open;
    ++invalid.width;
    check(refused(idle[1], invalid, EINVAL), "GPU unadvertised mode refusal");
    for (int client : idle) close(client);
    uint64_t identity{};
    check(poll(&ready, 1, 5000) == 1 &&
          service::control::receive(fd, &identity, sizeof(identity), second) == sizeof(identity) &&
          identity == offer.identity && second.count == 1, "GPU live events");
    tunix_display_surface surface{1, sizeof(surface), TU_DISPLAY_ATTACH, -1, 0, 0, identity, 0};
    check(!tunix_display_mapping(&surface) && surface.bytes == offer.bytes, "GPU live pixel lease");
    auto* own = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, first.descriptors[0], 0);
    auto* peer = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, second.descriptors[0], 0);
    check(own != MAP_FAILED && peer != MAP_FAILED, "GPU live event mappings");
    LaneEvent event;
    event.bind(static_cast<tunix::service::DirectionalState*>(own),
               static_cast<const tunix::service::DirectionalState*>(peer));
    auto* pixels = reinterpret_cast<uint32_t*>(surface.address);
    for (size_t y = 0; y < open.height; ++y)
        for (size_t x = 0; x < open.width; ++x)
            pixels[y * open.width + x] = ((x & 255) << 16) | ((y & 255) << 8) | 0x79;
    auto& cmd = *reinterpret_cast<PresentationSlot*>(surface.address + offer.command_offset);
    cmd.content = 1;
    cmd.flags = PresentationSlot::full;
    __atomic_store_n(&cmd.sequence, uint64_t(1), __ATOMIC_RELEASE);
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    check(!event.publish() && event.await(1, fd, uint64_t(now.tv_sec + 5) * 1000000000 + now.tv_nsec),
          "GPU live scanout committed");
    dprintf(1, "init: advertised GPU mode visible %ux%u\n", open.width, open.height);
    timespec exposure{2, 0};
    nanosleep(&exposure, nullptr);
    surface = {1, sizeof(surface), TU_DISPLAY_DETACH, -1, 0, 0, identity, 0};
    check(!tunix_display_mapping(&surface), "GPU live pixel release");
    munmap(own, 4096);
    munmap(peer, 4096);
    // A final control record closes the presentation lane. EOF confirms the
    // driver retired the resource before the next test changes this output.
    char stop = 0;
    check(send(fd, &stop, 1, MSG_NOSIGNAL) == 1 && poll(&ready, 1, 5000) == 1 &&
          recv(fd, &stop, 1, 0) == 0, "GPU live session retirement");
}

void qualify_gpu_driver(service::Supervisor& driver) {
    tunix_service_endpoint endpoint{};
    check(!tunix_service_query(driver.scope(), &endpoint), "GPU instance query");
    int fd = tunix_service_connect(driver.scope(), "display", SOCK_NONBLOCK);
    pollfd readable{fd, POLLIN, 0};
    check(fd >= 0 && poll(&readable, 1, 3000) == 1, "GPU inventory response");
    struct {
        tunix_display_inventory header;
        tunix_display_connector outputs[16];
    } inventory{};
    const auto n = fd < 0 ? -1 : recv(fd, &inventory, sizeof(inventory), MSG_TRUNC);
    check(n >= ssize_t(sizeof(inventory.header)) && inventory.header.version == 1 &&
          inventory.header.count && inventory.header.count <= 16 &&
          size_t(n) == sizeof(inventory.header) +
              inventory.header.count * sizeof(tunix_display_connector) &&
          inventory.header.provider == endpoint.instance && inventory.outputs[0].enabled,
          "GPU authenticated discovery");
    qualify_live_session(fd, driver.scope(), endpoint.instance, inventory.outputs[0]);
    close(fd);
#if !TUNIX_SELF_TESTS
    dprintf(1, "init: production GPU session passed\n");
#else
    fd = tunix_service_connect(driver.scope(), "display", SOCK_NONBLOCK);
    readable = {fd, POLLIN, 0};
    check(fd >= 0 && poll(&readable, 1, 3000) == 1 &&
          recv(fd, &inventory, sizeof(inventory), MSG_TRUNC) == n, "GPU subsequent discovery");
    auto* old_pixels = render_guest_surface(fd, endpoint.instance, false);
    close(fd);
    // A fork inherits the lookup descriptor but cannot impersonate
    // its supervisor. The GPU sends no inventory to that endpoint.
    const int child = fork();
    if (!child) {
        int connection = tunix_service_connect(driver.scope(), "display", 0);
        if (connection < 0)
            _exit(errno == EPERM || errno == EACCES ? 0 : 1);
        char byte;
        _exit(recv(connection, &byte, 1, 0) == 0 ? 0 : 1);
    }
    int status;
    check(child > 0 && waitpid(child, &status, 0) == child && status == 0,
          "GPU supervisor identity is process bound");
    // Kill an active scanout owner. Only a freshly admitted driver
    // may reuse the controller after the old DMA domain retires.
    check(!kill(driver.pid(), SIGKILL) && !driver.stop(0) &&
          !driver.start(5000), "GPU controller retirement and restart");
    check(!old_pixels[0], "GPU owner loss withdraws old pixel mapping");
    check(!tunix_service_query(driver.scope(), &endpoint), "fresh GPU instance");
    fd = tunix_service_connect(driver.scope(), "display", SOCK_NONBLOCK);
    readable = {fd, POLLIN, 0};
    check(fd >= 0 && poll(&readable, 1, 3000) == 1 &&
          recv(fd, &inventory, sizeof(inventory), MSG_TRUNC) == n &&
          inventory.header.provider == endpoint.instance, "fresh GPU inventory");
    render_guest_surface(fd, endpoint.instance, true);
    close(fd);
    dprintf(1, "init: GPU retirement and fresh scanout passed\n");
#endif
}
}

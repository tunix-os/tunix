// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/display_layout.h>
#include <tunix/display_pool.h>
#include "../services/control_packet.hpp"
#include "../services/display/lane_event.hpp"
#include "../../data/driver-sdk/include/tunix/driver/display_pixels.hpp"
#include "../services/supervisor.hpp"
#include <tunix.h>
#include <tunix/display_inventory.h>
#include <tunix/display_surface.h>
#include <tunix/render.h>
#include <tunix/capability.h>
#include <tunix/ipc.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdio.h>

namespace {
void check(bool, const char*);

[[maybe_unused]] int qualify_app_contexts(uint64_t provider, int stale = -1,
                                          const tunix_display_connector* mode = nullptr,
                                          int* full_size = nullptr) {
    int ready[2], release[2];
    check(!pipe(ready) && !pipe(release), "GPU client rendezvous");
    int retained[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, retained), "GPU export across restart");
    int exchange[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, exchange), "GPU leaf exchange");
    int children[2];
    for (auto& child : children) {
        child = fork();
        check(child >= 0, "GPU client fork");
        if (child)
            continue;
        const unsigned side = &child - children;
        close(exchange[1 - side]);
        close(retained[0]);
        close(ready[0]);
        close(release[1]);
        if (setgid(65534) || setuid(65534))
            _exit(1);
        char name[48];
        snprintf(name, sizeof(name), "render.%llu", (unsigned long long)provider);
        int fd = tunix_service_connect(TU_RENDER_SCOPE, name, SOCK_NONBLOCK);
        tunix_render_opened opened{};
        if (fd >= 0) {
            pollfd pending{fd, POLLIN, 0};
            if (poll(&pending, 1, 3000) != 1 ||
                recv(fd, &opened, sizeof(opened), MSG_TRUNC) != sizeof(opened) ||
                opened.provider != provider || !opened.context)
                _exit(2);
            // Fork copies the FD table, but the connection belongs to the
            // process image that opened it. Its child must enroll afresh.
            const int other = fork();
            if (!other) {
                tunix_render_request borrowed{1, TU_RENDER_FENCE, 0, {}};
                _exit(send(fd, &borrowed, sizeof(borrowed), MSG_NOSIGNAL) < 0 && errno == EPERM
                          ? 0
                          : 1);
            }
            int status;
            if (other < 0 || waitpid(other, &status, 0) != other || status)
                _exit(7);
            tunix_render_request barrier{1, TU_RENDER_FENCE, 0, {}};
            tunix_render_completion ack{};
            if (send(fd, &barrier, sizeof(barrier), MSG_NOSIGNAL) != sizeof(barrier) ||
                poll(&pending, 1, 3000) != 1 ||
                recv(fd, &ack, sizeof(ack), MSG_TRUNC) != sizeof(ack) || ack.sequence != 1 ||
                ack.error)
                _exit(3);
            uint64_t seq = 1;
            auto submit = [&](tunix_render_request request, int leaf, int* exported, int expected) {
                request.sequence = ++seq;
                service::control::Received reply;
                if (service::control::send(fd, &request, sizeof(request), leaf) !=
                        sizeof(request) ||
                    poll(&pending, 1, 3000) != 1 ||
                    service::control::receive(fd, &ack, sizeof(ack), reply) != sizeof(ack) ||
                    ack.sequence != seq || ack.error != unsigned(expected) ||
                    reply.count != unsigned(exported != nullptr)) {
                    dprintf(2, "GPU render op %u seq %llu error %u expected %d fds %u errno %d\n",
                            request.operation, (unsigned long long)seq, ack.error, expected,
                            reply.count, errno);
                    _exit(8);
                }
                if (exported)
                    *exported = reply.take();
                return ack.name;
            };
            tunix_render_request req{};
            if (stale >= 0) {
                req.operation = TU_RENDER_BIND_TEXTURE;
                submit(req, stale, nullptr, ESTALE);
            }
            req.operation = TU_RENDER_NEW_TEXTURE;
            req.arguments.layout = {64, 48, TU_RENDER_SAMPLE | TU_RENDER_TARGET, 0};
            int full;
            const auto local = submit(req, -1, &full, 0);
            req.operation = TU_RENDER_CLEAR;
            req.arguments.clear = {local, 0xff000080u + side};
            submit(req, -1, nullptr, 0);
            const tunix_render_point content{opened.context, seq};
            char keep = 0;
            if (!side && service::control::send(retained[1], &keep, 1, full) != 1)
                _exit(12);
            unsigned rights = TU_RENDER_SAMPLE;
            int restricted = dup(full);
            if (restricted < 0 || tunix_fd_rights_limit(restricted, TU_RIGHT_IOCTL))
                _exit(23);
            int confined = ioctl(restricted, TU_RENDER_DERIVE, &rights);
            uint64_t outer = 0;
            if (confined < 0 || tunix_fd_rights_get(confined, &outer) || outer != TU_RIGHT_IOCTL)
                _exit(24);
            close(confined);
            close(restricted);
            const int sample = ioctl(full, TU_RENDER_DERIVE, &rights);
            char token = 0;
            if (sample < 0 || service::control::send(exchange[side], &content, sizeof(content),
                                                     sample) != sizeof(content))
                _exit(9);
            close(sample);
            close(full);
            service::control::Received peer;
            tunix_render_point acquire{};
            pollfd transferred{exchange[side], POLLIN, 0};
            if (poll(&transferred, 1, 3000) != 1 ||
                service::control::receive(exchange[side], &acquire, sizeof(acquire), peer) !=
                    sizeof(acquire) ||
                peer.count != 1)
                _exit(10);
            req.operation = TU_RENDER_BIND_TEXTURE;
            const auto remote = submit(req, peer.descriptors[0], nullptr, 0);
            req.operation = TU_RENDER_BLIT;
            req.arguments.blit = {{local, 0, 0, 16, 16}, {remote, 0, 0, 16, 16}, {}};
            submit(req, -1, nullptr, EINVAL);
            req.arguments.blit = {
                {remote, 0, 0, 16, 16}, {local, 0, 0, 16, 16}, {acquire.context, UINT64_MAX}};
            submit(req, -1, nullptr, EINVAL);
            // Only one peer writes to the exported image before consuming the
            // exact creation/clear dependency; the other accepts current data.
            req.arguments.blit.acquire = side ? tunix_render_point{} : acquire;
            if (side) {
                if (poll(&transferred, 1, 3000) != 1 || recv(exchange[side], &token, 1, 0) != 1)
                    _exit(19);
            }
            submit(req, -1, nullptr, 0);
            if (!side && service::control::send(exchange[side], &token, 1) != 1)
                _exit(20);
            req.arguments.blit.acquire = {};
            const auto blit = req.arguments.blit;
            int lane;
            req.operation = TU_RENDER_LANE;
            req.arguments.lane.bytes = uint64_t(1) << 40;
            submit(req, -1, nullptr, ENOMEM);
            req.arguments.lane.bytes = 8192;
            const unsigned limit = submit(req, -1, &lane, 0);
            auto* commands = static_cast<tunix_render_blit*>(
                mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, lane, 0));
            close(lane);
            if (commands == MAP_FAILED || limit < 2 || limit > 8192 / sizeof(*commands))
                _exit(11);
            for (unsigned i = 0; i < limit; ++i)
                commands[i] = blit;
            req.operation = TU_RENDER_SUBMIT;
            req.arguments.batch = {0, limit, 0};
            commands[limit - 1].destination = blit.source;
            submit(req, -1, nullptr, EINVAL);
            commands[limit - 1] = blit;
            submit(req, -1, nullptr, 0);
            // Both paths now contain the right peer's original clear color.
            req.operation = TU_RENDER_DOWNLOAD;
            req.arguments.transfer = {{local, 0, 0, 16, 16}, 0, 4096};
            submit(req, -1, nullptr, 0);
            auto* pixels = reinterpret_cast<uint32_t*>(reinterpret_cast<char*>(commands) + 4096);
            for (unsigned i = 0; i < 256; ++i)
                if (pixels[i] != 0xff000081u)
                    _exit(21);
            req.operation = TU_RENDER_UPLOAD;
            req.arguments.transfer.rect.name = remote;
            submit(req, -1, nullptr, EPERM);
            // A private texture exercises upload/readback with nonuniform pixels.
            req.operation = TU_RENDER_NEW_TEXTURE;
            req.arguments.layout = {8, 4, TU_RENDER_SAMPLE | TU_RENDER_TARGET, 0};
            int extra;
            const unsigned tile = submit(req, -1, &extra, 0);
            close(extra);
            for (unsigned i = 0; i < 32; ++i)
                pixels[i] = 0xff010000u + i;
            req.arguments.transfer = {{tile, 0, 0, 8, 4}, 0, 4096};
            req.operation = TU_RENDER_UPLOAD;
            submit(req, -1, nullptr, 0);
            memset(pixels, 0, 128);
            req.operation = TU_RENDER_DOWNLOAD;
            submit(req, -1, nullptr, 0);
            for (unsigned i = 0; i < 32; ++i)
                if (pixels[i] != 0xff010000u + i)
                    _exit(22);
            if (!side && mode) {
                req.operation = TU_RENDER_NEW_TEXTURE;
                req.arguments.layout = {mode->width, mode->height,
                                        TU_RENDER_SAMPLE | TU_RENDER_TARGET, 0};
                int frame;
                const auto name = submit(req, -1, &frame, 0);
                req.operation = TU_RENDER_CLEAR;
                req.arguments.clear = {name, 0xffb67712u};
                submit(req, -1, nullptr, 0);
                if (service::control::send(retained[1], &keep, 1, frame) != 1)
                    _exit(25);
                close(frame);
            }
            req.operation = TU_RENDER_RELEASE_TEXTURE;
            req.arguments.name = tile;
            submit(req, -1, nullptr, 0);
            submit(req, -1, nullptr, ENOENT);
            munmap(commands, 8192);
            // Leave one lane's replies unread while the peer continues to
            // submit real work. Drain them later and check sequence continuity.
            if (!side) {
                req = {};
                req.operation = UINT32_MAX;
                uint64_t first = seq + 1;
                int bytes = 0;
                socklen_t length = sizeof(bytes);
                if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bytes, &length))
                    _exit(13);
                unsigned count = 0;
                while (count < unsigned(bytes) / sizeof(ack) + 2) {
                    req.sequence = seq + 1;
                    auto n = send(fd, &req, sizeof(req), MSG_DONTWAIT | MSG_NOSIGNAL);
                    if (n < 0 && errno == EAGAIN)
                        break;
                    if (n != sizeof(req))
                        _exit(14);
                    ++seq;
                    ++count;
                }
                if (!count || service::control::send(exchange[side], &token, 1) != 1 ||
                    poll(&transferred, 1, 3000) != 1 || recv(exchange[side], &token, 1, 0) != 1)
                    _exit(15);
                for (; first <= seq; ++first)
                    if (poll(&pending, 1, 3000) != 1 ||
                        recv(fd, &ack, sizeof(ack), 0) != sizeof(ack) || ack.sequence != first ||
                        ack.error != EINVAL)
                        _exit(16);
            } else {
                if (poll(&transferred, 1, 3000) != 1 || recv(exchange[side], &token, 1, 0) != 1)
                    _exit(17);
                req = {};
                req.operation = TU_RENDER_FENCE;
                submit(req, -1, nullptr, 0);
                if (service::control::send(exchange[side], &token, 1) != 1)
                    _exit(18);
            }
        } else if (errno != ENODEV)
            _exit(4);
        if (write(ready[1], &opened.context, sizeof(opened.context)) != sizeof(opened.context))
            _exit(5);
        char go;
        _exit(read(release[0], &go, 1) == 1 ? 0 : 6);
    }
    close(exchange[0]);
    close(exchange[1]);
    close(ready[1]);
    close(release[0]);
    uint64_t ids[2]{};
    for (auto& id : ids) {
        pollfd pending{ready[0], POLLIN, 0};
        check(poll(&pending, 1, 5000) == 1 && read(ready[0], &id, sizeof(id)) == sizeof(id),
              "GPU client context opened and fenced");
    }
    check((!ids[0] && !ids[1]) || (ids[0] && ids[1] && ids[0] != ids[1]), "GPU context isolation");
    // Kill one client while its exported leaf still lives in a socket.
    if (ids[0])
        check(!kill(children[0], SIGKILL), "GPU unclean client retirement");
    check(write(release[1], "xx", 2) == 2, "GPU client release");
    close(ready[0]);
    close(release[1]);
    for (int child : children) {
        int status;
        check(waitpid(child, &status, 0) == child, "GPU client wait");
        if (ids[0] && child == children[0])
            check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "GPU killed client status");
        else
            check(!status, "GPU client status");
    }
    close(retained[1]);
    int exported = -1;
    if (ids[0]) {
        char token;
        service::control::Received held;
        check(service::control::receive(retained[0], &token, 1, held) == 1 && held.count == 1,
              "GPU exported leaf survives client exit");
        exported = held.take();
        if (full_size) {
            service::control::Received frame;
            check(service::control::receive(retained[0], &token, 1, frame) == 1 && frame.count == 1,
                  "GPU output-size texture survives client exit");
            *full_size = frame.take();
        }
        dprintf(1, "init: independent unprivileged GPU contexts fenced\n");
    }
    close(retained[0]);
    return exported;
}

#if TUNIX_SELF_TESTS
// Keep an ordinary connection live across forced device retirement. EOF
// must arrive on the original channel without depending on rediscovery.
int watch_render_loss(uint64_t provider) {
    int ready[2];
    check(!pipe(ready), "GPU loss rendezvous");
    int child = fork();
    check(child >= 0, "GPU loss watcher fork");
    if (!child) {
        close(ready[0]);
        if (setgid(65534) || setuid(65534))
            _exit(1);
        char name[48];
        snprintf(name, sizeof(name), "render.%llu", (unsigned long long)provider);
        int fd = tunix_service_connect(TU_RENDER_SCOPE, name, SOCK_NONBLOCK);
        pollfd pending{fd, POLLIN, 0};
        tunix_render_opened opened{};
        if (fd < 0 || poll(&pending, 1, 3000) != 1 ||
            recv(fd, &opened, sizeof(opened), 0) != sizeof(opened) || opened.provider != provider ||
            write(ready[1], "r", 1) != 1)
            _exit(2);
        char byte;
        _exit(poll(&pending, 1, 10000) == 1 && recv(fd, &byte, 1, 0) == 0 ? 0 : 3);
    }
    close(ready[1]);
    char byte;
    check(read(ready[0], &byte, 1) == 1, "GPU loss watcher enrolled");
    close(ready[0]);
    return child;
}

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
                  sizeof(identity) &&
              identity && offer.count == 1,
          "GPU shared renderer enrollment");
    auto* memory = static_cast<uint8_t*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, offer.descriptors[0], 0));
    check(memory != MAP_FAILED, "GPU renderer mapping");
    tunix_display_surface original{1, sizeof(original), TU_DISPLAY_ATTACH, -1, 0, 0, identity, 0};
    auto* read_only = static_cast<tunix_display_surface*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(read_only != MAP_FAILED, "GPU rollback probe page");
    *read_only = original;
    check(!mprotect(read_only, 4096, PROT_READ) && tunix_display_mapping(read_only) < 0 &&
              errno == EFAULT && !munmap(read_only, 4096),
          "GPU failed attachment copyout");
    check(!tunix_display_mapping(&original), "GPU first renderer attachment");
    auto* old = reinterpret_cast<volatile uint32_t*>(original.address);
    old[0] = 7;
    check(send(fd, &identity, sizeof(identity), MSG_NOSIGNAL) == sizeof(identity) &&
              poll(&wake, 1, 3000) == 1 &&
              recv(fd, &identity, sizeof(identity), MSG_TRUNC) == sizeof(identity) &&
              identity != original.identity && !old[0],
          "GPU explicit mapping withdrawal");
    old[0] = 99;
    service::control::Received feedback;
    check(poll(&wake, 1, 3000) == 1 &&
              service::control::receive(fd, &incarnation, sizeof(incarnation), feedback) ==
                  sizeof(incarnation) &&
              incarnation == provider && feedback.count == 1,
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
        check(!event.publish() && event.await(sequence, fd, deadline),
              "GPU external renderer release");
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

void qualify_live_session(int fd, int scope, uint64_t provider,
                          const tunix_display_connector& connector) {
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
                      ssize_t(sizeof(tunix_display_inventory)),
              "GPU concurrent inventory");
    }
    tunix_display_open open{1, 0, connector.width, connector.height, provider, 1};
    check(send(fd, &open, sizeof(open), MSG_NOSIGNAL) == sizeof(open), "GPU live mode request");
    pollfd ready{fd, POLLIN, 0};
    service::control::Received first, second;
    tunix_display_offer offer{};
    check(poll(&ready, 1, 5000) == 1 &&
              service::control::receive(fd, &offer, sizeof(offer), first) == sizeof(offer) &&
              offer.version == 1 && !offer.error && first.count == 1,
          "GPU live mode prepared");
    auto refused = [&](int fd, const tunix_display_open& request, unsigned error) {
        pollfd pending{fd, POLLIN, 0};
        tunix_display_offer reply{};
        return send(fd, &request, sizeof(request), MSG_NOSIGNAL) == sizeof(request) &&
               poll(&pending, 1, 3000) == 1 &&
               recv(fd, &reply, sizeof(reply), MSG_TRUNC) == sizeof(reply) &&
               reply.error == error && !reply.identity;
    };
    check(refused(idle[0], open, EBUSY), "GPU exclusive output");
    auto invalid = open;
    ++invalid.width;
    check(refused(idle[1], invalid, EINVAL), "GPU unadvertised mode refusal");
    for (int client : idle)
        close(client);
    uint64_t identity{};
    check(poll(&ready, 1, 5000) == 1 &&
              service::control::receive(fd, &identity, sizeof(identity), second) ==
                  sizeof(identity) &&
              identity == offer.identity && second.count == 1,
          "GPU live events");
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
    check(!event.publish() &&
              event.await(1, fd, uint64_t(now.tv_sec + 5) * 1000000000 + now.tv_nsec),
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
              recv(fd, &stop, 1, 0) == 0,
          "GPU live session retirement");
}

void qualify_accelerated_scanout(int scope, uint64_t provider,
                                 const tunix_display_connector& connector, int source,
                                 int full_size) {
    const int fd = tunix_service_connect(scope, "display", SOCK_NONBLOCK);
    pollfd pending{fd, POLLIN, 0};
    tunix_display_inventory inventory;
    check(fd >= 0 && poll(&pending, 1, 3000) == 1 &&
              recv(fd, &inventory, sizeof(inventory), MSG_TRUNC) > ssize_t(sizeof(inventory)),
          "accelerated scanout discovery");
    const tunix_display_open open{TU_DISPLAY_GPU_SESSION, 0,        connector.width,
                                  connector.height,       provider, 0};
    uint32_t error;
    auto reply = [&](uint32_t expected) {
        return poll(&pending, 1, 5000) == 1 &&
               recv(fd, &error, sizeof(error), MSG_TRUNC) == sizeof(error) && error == expected;
    };
    check(send(fd, &open, sizeof(open), MSG_NOSIGNAL) == sizeof(open) && reply(0),
          "accelerated scanout reservation");
    const tunix_display_gpu_frame stale{UINT64_MAX, 1}, frame{};
    check(service::control::send(fd, &stale, sizeof(stale), source) == sizeof(stale) &&
              reply(ESTALE),
          "accelerated scanout refuses stale content");
    timespec before{}, after{};
    clock_gettime(CLOCK_MONOTONIC, &before);
    for (unsigned i = 0; i < 4; ++i)
        check(service::control::send(fd, &frame, sizeof(frame), source) == sizeof(frame) &&
                  reply(0),
              "accelerated GPU frame");
    clock_gettime(CLOCK_MONOTONIC, &after);
    const auto ns = (after.tv_sec - before.tv_sec) * 1000000000ll + after.tv_nsec - before.tv_nsec;
    dprintf(1, "init: accelerated GPU front visible in %lld ns (4 frames)\n", ns);
    timespec exposure{2, 0};
    nanosleep(&exposure, nullptr);
    const unsigned warm_frames = 2;
    for (unsigned i = 0; i < warm_frames; ++i)
        check(service::control::send(fd, &frame, sizeof(frame), full_size) == sizeof(frame) &&
                  reply(0),
              "accelerated scanout resize");
    clock_gettime(CLOCK_MONOTONIC, &before);
    constexpr unsigned frames = 120;
    for (unsigned i = 0; i < frames; ++i)
        check(service::control::send(fd, &frame, sizeof(frame), full_size) == sizeof(frame) &&
                  reply(0),
              "accelerated full-size frame");
    clock_gettime(CLOCK_MONOTONIC, &after);
    const auto elapsed =
        (after.tv_sec - before.tv_sec) * 1000000000ll + after.tv_nsec - before.tv_nsec;
    dprintf(1, "init: accelerated GPU resized %ux%u: %u frames in %lld ns\n", connector.width,
            connector.height, frames, elapsed);
    nanosleep(&exposure, nullptr);
    char stop = 0;
    check(send(fd, &stop, sizeof(stop), MSG_NOSIGNAL) == sizeof(stop) &&
              poll(&pending, 1, 5000) == 1 && recv(fd, &stop, sizeof(stop), 0) == 0,
          "accelerated front retirement");
    close(fd);
}

#if TUNIX_MESA_PRESENT_TEST
void qualify_egl_scanout(int scope, uint64_t provider, const tunix_display_connector& connector) {
    int channel[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, channel), "EGL handoff socket");
    const auto child = fork();
    check(child >= 0, "EGL application fork");
    if (!child) {
        close(channel[0]);
        if (fcntl(channel[1], F_SETFD, 0)) {
            dprintf(2, "init: inherit EGL handoff socket errno=%d\n", errno);
            _exit(2);
        }
        if (setgid(65534) || setuid(65534)) {
            dprintf(2, "init: EGL test credentials errno=%d\n", errno);
            _exit(3);
        }
        char width[16], height[16], descriptor[16];
        snprintf(width, sizeof(width), "%u", connector.width);
        snprintf(height, sizeof(height), "%u", connector.height);
        snprintf(descriptor, sizeof(descriptor), "%d", channel[1]);
        execl("/usr/bin/mesa-smoke", "mesa-smoke", "--present", width, height, descriptor, nullptr);
        dprintf(2, "init: EGL test exec errno=%d\n", errno);
        _exit(4);
    }
    close(channel[1]);
    int frames[2];
    for (int& frame : frames) {
        char reply[128]{};
        service::control::Received received;
        pollfd ready{channel[0], POLLIN, 0};
        if (poll(&ready, 1, 10000) != 1 ||
            service::control::receive(channel[0], reply, sizeof(reply) - 1, received) != 1 ||
            reply[0] != 'p' || received.count != 1) {
            int status{};
            int observed = waitpid(child, &status, ready.revents & POLLHUP ? 0 : WNOHANG);
            dprintf(2, "init: EGL handoff failed child=%d status=%d poll=%x errno=%d reply=%s\n",
                    observed, status, ready.revents, errno, reply);
            check(false, "EGL exported frame");
        }
        frame = received.take();
    }
    close(channel[0]);
    int status;
    check(!kill(child, SIGKILL) && waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL,
          "EGL application retirement");
    dprintf(1, "init: EGL export retained after renderer exit\n");
    qualify_accelerated_scanout(scope, provider, connector, frames[0], frames[1]);
    close(frames[0]);
    close(frames[1]);
}
#endif

void qualify_gpu_driver(service::Supervisor& driver) {
    tunix_service_endpoint endpoint{};
    check(!tunix_service_query(driver.scope(), &endpoint), "GPU instance query");
    int fd = tunix_service_connect(driver.scope(), "display", SOCK_NONBLOCK);
#if !TUNIX_GPU_SESSION_TEST
    if (fd < 0 && errno == ENOENT)
        return; // A retained firmware driver may decline graphical output.
#endif
    pollfd readable{fd, POLLIN, 0};
    check(fd >= 0 && poll(&readable, 1, 3000) == 1, "GPU inventory response");

    struct {
        tunix_display_inventory header;
        tunix_display_connector first;
    } inventory{};

    // The fixture exercises the first output. MSG_TRUNC reports the complete
    // inventory size even when the provider advertises more connectors.
    const auto n = fd < 0 ? -1 : recv(fd, &inventory, sizeof(inventory), MSG_TRUNC);
    check(n >= ssize_t(sizeof(inventory.header)) && inventory.header.version == 1 &&
              inventory.header.count &&
              size_t(n) == sizeof(inventory.header) +
                               inventory.header.count * sizeof(tunix_display_connector) &&
              inventory.header.provider == endpoint.instance && inventory.first.enabled,
          "GPU authenticated discovery");
    if (!(inventory.first.enabled & (TU_DISPLAY_CUSTOM_SIZE | TU_DISPLAY_POOL_AVAILABLE))) {
        close(fd);
        tunix_pixel_output surface{};
        check(!tunix_display_begin(driver.scope(), 0, &surface), "fixed output admission");
        check(!tunix_display_present(&surface, nullptr, 0), "fixed output flip");
        check(!tunix_display_end(&surface), "fixed output retirement");
        return;
    }
    qualify_live_session(fd, driver.scope(), endpoint.instance, inventory.first);
    close(fd);
#if TUNIX_MESA_PRESENT_TEST
    qualify_egl_scanout(driver.scope(), endpoint.instance, inventory.first);
    fd = tunix_service_connect(driver.scope(), "display", SOCK_NONBLOCK);
    readable = {fd, POLLIN, 0};
    check(fd >= 0 && poll(&readable, 1, 3000) == 1 &&
              recv(fd, &inventory, sizeof(inventory), MSG_TRUNC) == n,
          "EGL presentation lease retired");
#else
    int full_size = -1;
    int retained = qualify_app_contexts(endpoint.instance, -1, &inventory.first, &full_size);
    if (retained >= 0) {
        qualify_accelerated_scanout(driver.scope(), endpoint.instance, inventory.first, retained,
                                    full_size);
        close(full_size);
        fd = tunix_service_connect(driver.scope(), "display", SOCK_NONBLOCK);
        readable = {fd, POLLIN, 0};
        check(fd >= 0 && poll(&readable, 1, 3000) == 1 &&
                  recv(fd, &inventory, sizeof(inventory), MSG_TRUNC) == n,
              "GPU restore discovery");
        qualify_live_session(fd, driver.scope(), endpoint.instance, inventory.first);
        close(fd);
    }
#endif
#if !TUNIX_SELF_TESTS
#if !TUNIX_MESA_PRESENT_TEST
    if (retained >= 0)
        close(retained);
#else
    qualify_live_session(fd, driver.scope(), endpoint.instance, inventory.first);
    close(fd);
#endif
    dprintf(1, "init: production GPU session passed\n");
#else
    fd = tunix_service_connect(driver.scope(), "display", SOCK_NONBLOCK);
    readable = {fd, POLLIN, 0};
    check(fd >= 0 && poll(&readable, 1, 3000) == 1 &&
              recv(fd, &inventory, sizeof(inventory), MSG_TRUNC) == n,
          "GPU subsequent discovery");
    int watcher = retained >= 0 ? watch_render_loss(endpoint.instance) : -1;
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
    check(!kill(driver.pid(), SIGKILL) && !driver.stop(0) && !driver.start(5000),
          "GPU controller retirement and restart");
    if (watcher >= 0)
        check(waitpid(watcher, &status, 0) == watcher && !status, "GPU provider loss wakes client");
    check(!old_pixels[0], "GPU owner loss withdraws old pixel mapping");
    check(!tunix_service_query(driver.scope(), &endpoint), "fresh GPU instance");
    fd = tunix_service_connect(driver.scope(), "display", SOCK_NONBLOCK);
    readable = {fd, POLLIN, 0};
    check(fd >= 0 && poll(&readable, 1, 3000) == 1 &&
              recv(fd, &inventory, sizeof(inventory), MSG_TRUNC) == n &&
              inventory.header.provider == endpoint.instance,
          "fresh GPU inventory");
    if (retained >= 0) {
        int fresh = qualify_app_contexts(endpoint.instance, retained);
        check(fresh >= 0, "GPU fresh contexts after reset");
        close(fresh);
        close(retained);
    }
    render_guest_surface(fd, endpoint.instance, true);
    close(fd);
    dprintf(1, "init: GPU retirement and fresh scanout passed\n");
#endif
}
}

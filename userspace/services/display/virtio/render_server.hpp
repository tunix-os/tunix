// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../../control_runtime.hpp"
#include "../../control_packet.hpp"
#include "render_objects.hpp"
#include "virgl_state.hpp"
#include "session.hpp"
#include <tunix/render.h>
#include <tunix/service.h>
#include <tunix/service_peer.h>
#include <tunix/ipc.h>
#include <poll.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <tunix/capability.h>
#include <sys/socket.h>
#include <stdlib.h>
#include <unistd.h>

namespace tunix::display::virtio {
/// One owner handles the render control connections for this device. Do not
/// hold the hardware queue lock while polling, sending or receiving control.
template <class Driver>
bool serve_render(Driver& driver, int listener, uint64_t provider, RenderObjects<Driver>& objects,
                  pthread_mutex_t& registry, uint32_t issued) {
    ::service::control::PollArray sockets;

    struct Client {
        uint32_t context, names;
        uint64_t sequence, allocation;
        void* lane;
        size_t bytes;
        tunix_render_completion pending;
        int reply_fd, reservation, lane_charge;
        VirglState* virgl;
    };

    Client* clients = nullptr;
    size_t capacity = 0, count = 1;
    sockets.data[0] = {listener, POLLIN, 0};
    auto reserve = [&](size_t n) {
        if (!sockets.reserve(n))
            return false;
        if (capacity >= sockets.capacity)
            return true;
        auto* next = static_cast<Client*>(realloc(clients, sockets.capacity * sizeof(Client)));
        if (!next)
            return false;
        clients = next;
        capacity = sockets.capacity;
        return true;
    };
    for (;;) {
        if (poll(sockets.data, count, -1) < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        for (size_t i = count; i-- > 1;) {
            if (!sockets.data[i].revents)
                continue;
            if (clients[i].allocation) {
                QueueLock lock(registry);
                objects.retire(clients[i].allocation);
                --count;
                clients[i] = clients[count];
                sockets.data[i] = sockets.data[count];
                continue;
            }
            const bool room = reserve(count + 1);
            auto& client = clients[i];
            const int fd = sockets.data[i].fd;
            // A slow reader retains one reserved completion (and its optional
            // leaf). Stop admitting work on this lane until delivery succeeds.
            if (client.pending.sequence && sockets.data[i].revents == POLLOUT) {
                const auto sent = ::service::control::send(fd, &client.pending,
                                                           sizeof(client.pending), client.reply_fd);
                if (sent == sizeof(client.pending)) {
                    if (client.reply_fd >= 0)
                        close(client.reply_fd);
                    client.pending = {};
                    client.reply_fd = -1;
                    sockets.data[i].events = POLLIN;
                    continue;
                }
                if (sent < 0 && errno == EAGAIN)
                    continue;
            }
            bool lost_context = false;
            tunix_render_request request{};
            ::service::control::Received received;
            if (sockets.data[i].revents == POLLIN &&
                ::service::control::receive(fd, &request, sizeof(request), received) ==
                    sizeof(request) &&
                client.sequence != UINT64_MAX && request.sequence == client.sequence + 1) {
                ++client.sequence;
                tunix_render_completion done{request.sequence, EINVAL, 0};
                int reply_fd = -1;
                const bool imports = request.operation == TU_RENDER_BIND_TEXTURE ||
                                     request.operation == TU_RENDER_VIRGL_IMPORT;
                if (!request.reserved && received.count == unsigned(imports)) {
                    QueueLock lock(registry);
                    switch (request.operation) {
                    case TU_RENDER_LANE: {
                        const auto bytes = request.arguments.lane.bytes;
                        if (!bytes || bytes % 4096 || bytes > PTRDIFF_MAX)
                            break;
                        if (client.lane) {
                            done.error = EBUSY;
                            break;
                        }
                        int charge = ioctl(0, TU_RENDER_RESERVE, &bytes);
                        if (charge < 0) {
                            done.error = errno;
                            break;
                        }

                        // Hold only after successful enrollment. Every setup
                        // failure below rolls the candidate charge back.
                        struct Charge {
                            int fd;

                            ~Charge() {
                                if (fd >= 0)
                                    close(fd);
                            }
                        } candidate{charge};

                        reply_fd = tunix_shm_create(bytes, O_CLOEXEC);
                        if (reply_fd < 0) {
                            done.error = errno;
                            break;
                        }
                        void* mapping =
                            mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, reply_fd, 0);
                        if (mapping == MAP_FAILED) {
                            done.error = errno;
                            break;
                        }
                        if (tunix_fd_rights_limit(reply_fd, TU_RIGHT_STAT | TU_RIGHT_TRANSFER |
                                                                TU_RIGHT_MAP_READ |
                                                                TU_RIGHT_MAP_WRITE)) {
                            done.error = errno;
                            munmap(mapping, bytes);
                            break;
                        }
                        client.lane_charge = charge;
                        candidate.fd = -1;
                        client.lane = mapping;
                        client.bytes = bytes;
                        done.name = Driver::batch_limit;
                        done.error = 0;
                        break;
                    }
                    case TU_RENDER_SUBMIT: {
                        const auto& batch = request.arguments.batch;
                        if (!client.lane || batch.reserved || batch.offset > client.bytes ||
                            batch.count > (client.bytes - batch.offset) / sizeof(tunix_render_blit))
                            break;
                        const auto* begin = static_cast<const char*>(client.lane) + batch.offset;
                        done.error =
                            objects.batch(client.context, client.sequence, begin, batch.count);
                        break;
                    }
#if TUNIX_MESA_VIRGL
                    case TU_RENDER_VIRGL_CAPS:
                        if (client.lane) {
                            done.name = driver.render_caps(client.lane, client.bytes);
                            done.error = done.name ? 0 : ENOMEM;
                        }
                        break;
                    case TU_RENDER_VIRGL_RESOURCE:
                        done.error =
                            objects.create_private(client.context, client.names,
                                                   request.arguments.virgl_resource, done.name);
                        break;
                    case TU_RENDER_VIRGL_EXPORT: {
                        if (!room) {
                            done.error = ENOMEM;
                            break;
                        }
                        int watch = -1;
                        uint64_t allocation{};
                        done.error = objects.export_private(client.context, client.sequence,
                                                            request.arguments.name, watch,
                                                            allocation, reply_fd);
                        if (done.error == EMFILE || done.error == ENFILE)
                            objects.report_pressure();
                        if (watch >= 0) {
                            clients[count] = {};
                            clients[count].allocation = allocation;
                            sockets.data[count++] = {watch, POLLIN, 0};
                        }
                        break;
                    }
                    case TU_RENDER_VIRGL_RELEASE:
                        done.error =
                            objects.release_private(client.context, request.arguments.name);
                        break;
                    case TU_RENDER_VIRGL_IMPORT:
                        done.error = objects.import_private(client.context, client.names,
                                                            received.descriptors[0], done.name);
                        break;
                    case TU_RENDER_VIRGL_COMMAND: {
                        const auto& batch = request.arguments.batch;
                        if (!client.lane || batch.reserved || batch.offset > client.bytes ||
                            batch.count > client.bytes - batch.offset)
                            break;
                        if (!client.virgl) {
                            void* memory = malloc(sizeof(VirglState));
                            if (!memory) {
                                done.error = ENOMEM;
                                break;
                            }
                            client.virgl = new (memory) VirglState(objects.budget());
                        }
                        done.error = objects.virgl(
                            client.context, *client.virgl,
                            static_cast<const char*>(client.lane) + batch.offset, batch.count);
                        lost_context = done.error == EIO;
                        break;
                    }
                    case TU_RENDER_VIRGL_UPLOAD:
                    case TU_RENDER_VIRGL_DOWNLOAD:
                        if (client.lane)
                            done.error = objects.transfer_private(client.context, request,
                                                                  client.lane, client.bytes);
                        break;
#endif
                    case TU_RENDER_FENCE:
                        if (!driver.render_barrier(client.context))
                            return false;
                        done.error = 0;
                        break;
                    case TU_RENDER_RELEASE_TEXTURE:
                        done.error = objects.drop(client.context, request.arguments.name);
                        break;
                    case TU_RENDER_CLEAR:
                        done.error = objects.clear(client.context, request);
                        break;
                    case TU_RENDER_UPLOAD:
                    case TU_RENDER_DOWNLOAD:
                        done.error =
                            objects.transfer(client.context, request, client.lane, client.bytes);
                        break;
                    case TU_RENDER_BLIT:
                        done.error = objects.blit(client.context, request);
                        break;
                    case TU_RENDER_NEW_TEXTURE:
                    case TU_RENDER_BIND_TEXTURE: {
                        const bool create = request.operation == TU_RENDER_NEW_TEXTURE;
                        if (create && !room) {
                            done.error = ENOMEM;
                            break;
                        }
                        if (create)
                            reply_fd = ioctl(0, TU_RENDER_CREATE, &request.arguments.layout);
                        const int leaf = create ? reply_fd : received.descriptors[0];
                        uint64_t allocation{};
                        int watch = -1;
                        done.error =
                            leaf < 0 ? errno
                                     : objects.bind(client.context, client.sequence, client.names,
                                                    leaf, create, done.name, watch, allocation);
                        if (watch >= 0) {
                            clients[count] = {};
                            clients[count].allocation = allocation;
                            sockets.data[count++] = {watch, POLLIN, 0};
                        }
                        break;
                    }
                    }
                }
                const auto sent =
                    ::service::control::send(fd, &done, sizeof(done), done.error ? -1 : reply_fd);
                if (!lost_context && sent < 0 && errno == EAGAIN) {
                    client.pending = done;
                    client.reply_fd = done.error ? -1 : reply_fd;
                    if (done.error && reply_fd >= 0)
                        close(reply_fd);
                    sockets.data[i].events = POLLOUT;
                    continue;
                }
                if (reply_fd >= 0)
                    close(reply_fd);
                if (!lost_context && sent == sizeof(done))
                    continue;
            }
            if (client.pending.sequence && client.reply_fd >= 0)
                close(client.reply_fd);
            if (client.lane) {
                munmap(client.lane, client.bytes);
                close(client.lane_charge);
            }
            {
                QueueLock lock(registry);
                objects.disconnect(client.context);
            }
            if (!driver.render_close(client.context))
                return false;
            if (client.virgl) {
                QueueLock lock(registry);
                client.virgl->~VirglState();
                free(client.virgl);
            }
            close(client.reservation);
            close(fd);
            --count;
            clients[i] = clients[count];
            sockets.data[i] = sockets.data[count];
        }
        if (!sockets.data[0].revents)
            continue;
        if (sockets.data[0].revents != POLLIN)
            return false;
        const int fd = tunix_service_accept(listener, SOCK_NONBLOCK);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return false;
        }
        tunix_service_peer peer{};
        socklen_t bytes = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &bytes) ||
            bytes != sizeof(peer) || peer.role || peer.flags != TUNIX_SERVICE_PEER_RENDER ||
            !peer.incarnation || !peer.image || peer.provider != provider || issued == UINT32_MAX ||
            !reserve(count + 1)) {
            close(fd);
            continue;
        }
        const auto context = ++issued;
        // One page of validated commands can be in flight per context. Charge
        // its staging allowance and the persistent control/completion records.
        const uint64_t bytes_reserved = sizeof(Client) + sizeof(pollfd) + 4096;
        int reservation = ioctl(0, TU_RENDER_RESERVE, &bytes_reserved);
        if (reservation < 0 || driver.render_open(context)) {
            if (reservation >= 0)
                close(reservation);
            close(fd);
            continue;
        }
        tunix_render_opened opened{provider, context};
        if (send(fd, &opened, sizeof(opened), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(opened)) {
            if (!driver.render_close(context))
                return false;
            close(reservation);
            close(fd);
            continue;
        }
        clients[count] = {};
        clients[count].context = context;
        clients[count].reservation = reservation;
        sockets.data[count++] = {fd, POLLIN, 0};
    }
}
}

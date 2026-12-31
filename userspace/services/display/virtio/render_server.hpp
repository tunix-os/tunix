// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../../../../data/driver-sdk/include/tunix/driver/render_server.hpp"
#include "render_objects.hpp"
#include "virgl_state.hpp"
#include "session.hpp"
#include <tunix/virgl.h>

namespace tunix::display::virtio {
/// Hardware-side render operations. Keep all protocol interpretation, object
/// validation and GPU queue ordering inside the driver.
template <class Driver> struct VirglBackend {
    Driver& driver;
    RenderObjects<Driver>& objects;
    pthread_mutex_t& registry;

    struct Client : tunix::render::Channel<uint32_t> {
        uint32_t names;
        VirglState* virgl;
    };

    tunix::render::Capabilities capabilities() const {
        const auto layouts = snapshot_layouts(driver.caps());
        return {TU_VIRGL_PROTOCOL, TU_VIRGL_REVISION,
                TU_RENDER_ACCELERATED | TU_RENDER_SHARED_LANE | TU_RENDER_BLITS |
                    TU_RENDER_TIMELINE | TU_RENDER_DMA | TU_RENDER_PRESENT_SLOTS |
                    TU_RENDER_QUEUES | (driver.host_bytes() ? unsigned(TU_RENDER_APERTURE) : 0u),
                layouts, layouts};
    }

    uint32_t batch_limit() const {
        return Driver::batch_limit;
    }

    void dispatch_batch(unsigned count) {
        driver.dispatch_batch(count);
    }

    // Most steady-state commands carry only a reference into an admitted
    // lane. First registration and snapshot exports return a new leaf.
    bool queueable(const tunix_render_request& request) const {
        const auto extension = __builtin_bit_cast(tunix_virgl_request, request);
        switch (request.operation) {
        case TU_RENDER_VIRGL_PRESENT:
            return extension.arguments.present.allocation != 0;
        case TU_RENDER_VIRGL_SUBMIT:
            return !extension.arguments.submit.snapshot;
        case TU_RENDER_VIRGL_COMMAND:
        case TU_RENDER_VIRGL_QUEUE_UPLOAD:
        case TU_RENDER_SUBMIT:
        case TU_RENDER_BLIT:
        case TU_RENDER_CLEAR:
            return true;
        default:
            return false;
        }
    }

    uint64_t service_deadline() {
        return driver.render_deadline();
    }

    /// One page of validated blit commands per context.
    size_t context_bytes() const {
        return getpagesize();
    }

    bool open(Client& client) {
        return !driver.render_open(client.context);
    }

    void retire(uint64_t allocation) {
        QueueLock lock(registry);
        objects.retire(allocation);
    }

    bool reclaim(int error) {
        QueueLock lock(registry);
        return objects.reclaim(error);
    }

    bool disconnect(Client& client, int fd) {
        if (client.virgl && client.virgl->timeline.status) {
            driver.retire_stream(client.virgl->timeline);
            driver.resize_transfer(client.virgl->transfer, client.context, fd, 0, nullptr);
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
        return true;
    }

    bool submit(Client& client, int fd, const tunix_render_request& request, int input, bool room,
                tunix::render::Reply& reply) {
        const bool imports = request.operation == TU_RENDER_CLAIM_SLOT ||
                             request.operation == TU_RENDER_BIND_TEXTURE ||
                             request.operation == TU_RENDER_VIRGL_IMPORT;
        if (imports != (input >= 0))
            return true;
        QueueLock lock(registry);
        const auto extension = __builtin_bit_cast(tunix_virgl_request, request);
        auto& done = reply.done;
        switch (request.operation) {
        case TU_RENDER_CLAIM_SLOT:
            done.error = objects.claim_slot(client.context, input, reply.fd);
            break;
        case TU_RENDER_ACQUIRE_SLOT: {
            const auto& slot = request.arguments.slot;
            done.error = room ? objects.acquire_slot(client.context, slot.allocation, slot.sequence,
                                                     reply.watch, reply.allocation, reply.fd)
                              : ENOMEM;
            break;
        }
        case TU_RENDER_SUBMIT: {
            const auto& batch = request.arguments.batch;
            if (!client.lane || batch.reserved || batch.offset > client.bytes ||
                batch.count > (client.bytes - batch.offset) / sizeof(tunix_render_blit))
                break;
            const auto* begin = static_cast<const char*>(client.lane) + batch.offset;
            done.error = objects.batch(client.context, client.sequence, begin, batch.count);
            break;
        }
        case TU_RENDER_VIRGL_CAPS:
            if (client.lane) {
                done.name = driver.render_caps(client.lane, client.bytes);
                done.error = done.name ? 0 : ENOMEM;
            }
            break;
        case TU_RENDER_VIRGL_FEATURES:
            done.name = TU_VIRGL_SUBRESOURCES | TU_VIRGL_COMMANDS_3D | TU_VIRGL_ASYNC |
                        TU_VIRGL_TRANSFER_LANE | TU_VIRGL_QUEUE_UPLOAD | TU_VIRGL_TIMELINE_EVENT;
            if (driver.host_bytes())
                done.name |= TU_VIRGL_COHERENT_STORAGE;
            if (driver.copy_transfers())
                done.name |= TU_VIRGL_BATCH_UPLOAD;
            done.error = 0;
            break;
        case TU_RENDER_VIRGL_RESOURCE: {
            const auto& a = extension.arguments.virgl_resource;
            if (a.reserved)
                break;
            done.error = objects.create_private(
                client.context, client.names,
                {a.target, a.format, a.bind, a.width, a.height, 1, 1, 0, 0, 0}, done.name);
            break;
        }
        case TU_RENDER_VIRGL_STORAGE:
            if (client.lane && client.bytes >= sizeof(uint64_t))
                done.error =
                    objects.create_private(client.context, client.names, extension.arguments.image,
                                           done.name, fd, client.lane);
            break;
        case TU_RENDER_VIRGL_IMAGE:
            done.error = objects.create_private(client.context, client.names,
                                                extension.arguments.image, done.name);
            break;
        case TU_RENDER_VIRGL_PRESENT:
        case TU_RENDER_VIRGL_SUBMIT:
        case TU_RENDER_VIRGL_EXPORT: {
            const bool queued = request.operation != TU_RENDER_VIRGL_EXPORT;
            const auto* present = request.operation == TU_RENDER_VIRGL_PRESENT
                                      ? &extension.arguments.present
                                      : nullptr;
            const auto& batch = present ? present->batch : extension.arguments.submit;
            const auto* lane = static_cast<const char*>(client.lane);
            if (queued) {
                if (!client.virgl || !client.virgl->timeline.status ||
                    !tunix_virgl_submit_fits(batch, client.bytes) ||
                    (batch.uploads && !client.virgl->transfer.staging))
                    break;
                if (!batch.snapshot) {
                    if (present)
                        break;
                    done.error =
                        objects.virgl(client.context, *client.virgl, client.sequence, lane, batch);
                    reply.lost = done.error == EIO;
                    break;
                }
            }
            if (!room && (!present || !present->allocation)) {
                done.error = ENOMEM;
                break;
            }
            done.error = objects.export_private(
                client.context, client.sequence, queued ? batch.snapshot : extension.arguments.name,
                reply.watch, reply.allocation, reply.fd, queued ? client.virgl : nullptr, lane,
                queued ? batch : tunix_virgl_submit{}, done.name,
                present ? &present->allocation : nullptr);
            reply.lost = done.error == EIO;
            if (done.error == EMFILE || done.error == ENFILE)
                objects.report_pressure();
            break;
        }
        case TU_RENDER_VIRGL_RELEASE:
            done.error =
                objects.release_private(client.context, extension.arguments.name, client.virgl);
            break;
        case TU_RENDER_VIRGL_IMPORT:
            done.error = objects.import_private(client.context, client.names, input, done.name);
            break;
        case TU_RENDER_VIRGL_WAIT: {
            const auto& wait = extension.arguments.wait;
            if (client.virgl && !wait.reserved && wait.block <= 1)
                done.error = driver.render_wait(client.virgl->timeline, wait.sequence, wait.block);
            reply.lost = done.error == EIO;
            break;
        }
        case TU_RENDER_VIRGL_STREAM:
        case TU_RENDER_VIRGL_COMMAND: {
            const auto& batch = extension.arguments.batch;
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
            if (extension.operation == TU_RENDER_VIRGL_STREAM) {
                auto& timeline = client.virgl->timeline;
                if (timeline.status || timeline.submitted || batch.offset || batch.count ||
                    client.bytes <= sizeof(tunix_render_status))
                    break;
                client.bytes -= sizeof(tunix_render_status);
                timeline.status = reinterpret_cast<tunix_render_status*>(
                    static_cast<char*>(client.lane) + client.bytes);
                __atomic_store_n(&timeline.status->wake_at, 0, __ATOMIC_RELAXED);
                __atomic_store_n(&timeline.status->completed, 0, __ATOMIC_RELEASE);
                done.error = 0;
                break;
            }
            const tunix_virgl_submit commands{0, batch.count, 0, 0};
            if (!tunix_virgl_submit_fits(commands, client.bytes - batch.offset))
                break;
            done.error =
                objects.virgl(client.context, *client.virgl, client.sequence,
                              static_cast<const char*>(client.lane) + batch.offset, commands);
            reply.lost = done.error == EIO;
            break;
        }
        case TU_RENDER_VIRGL_COPY_LANE: {
            const auto& lane = extension.arguments.copy_lane;
            if (client.virgl && client.virgl->timeline.status && client.bytes >= sizeof(uint64_t) &&
                lane.upload_bytes)
                done.error = driver.resize_transfer(client.virgl->transfer, client.context, fd,
                                                    lane.bytes, client.lane, lane.upload_bytes);
            break;
        }
        case TU_RENDER_VIRGL_TRANSFER_LANE:
            if (client.virgl && client.virgl->timeline.status && client.bytes >= sizeof(uint64_t))
                done.error = driver.resize_transfer(client.virgl->transfer, client.context, fd,
                                                    extension.arguments.lane.bytes, client.lane);
            break;
        case TU_RENDER_VIRGL_QUEUE_UPLOAD:
        case TU_RENDER_VIRGL_WRITE_DIRECT:
        case TU_RENDER_VIRGL_READ_DIRECT:
            if (client.virgl && client.virgl->transfer.identity) {
                const auto& transfer = client.virgl->transfer;
                done.error = objects.transfer_private(client.context, extension, nullptr,
                                                      transfer.extent.bytes, client.virgl);
                reply.lost = done.error == EIO;
            }
            break;
        case TU_RENDER_VIRGL_WRITE_BOX:
        case TU_RENDER_VIRGL_READ_BOX:
        case TU_RENDER_VIRGL_UPLOAD:
        case TU_RENDER_VIRGL_DOWNLOAD:
            if (client.lane)
                done.error = objects.transfer_private(client.context, extension, client.lane,
                                                      client.bytes, client.virgl);
            reply.lost = done.error == EIO;
            break;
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
            done.error = objects.transfer(client.context, request, client.lane, client.bytes);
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
                reply.fd = objects.allocate_fd(
                    [&] { return ioctl(0, TU_RENDER_CREATE, &request.arguments.layout); });
            const int leaf = create ? reply.fd : input;
            done.error = leaf < 0
                             ? errno
                             : objects.bind(client.context, client.sequence, client.names, leaf,
                                            create, done.name, reply.watch, reply.allocation);
            break;
        }
        }
        // A later command buffer can reference state established by this
        // one. On rejection stop the queued stream before translating the
        // next buffer. No later fence can acknowledge the missing change.
        if (reply.queued && request.operation == TU_RENDER_VIRGL_COMMAND && done.error)
            reply.lost = true;
        return true;
    }
};
}

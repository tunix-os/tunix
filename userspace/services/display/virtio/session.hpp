#pragma once
#include "presentation.hpp"
#include "surface_arena.hpp"
#include "../lane_event.hpp"
#include "../../control_packet.hpp"
#include <tunix/display_layout.h>
#include <tunix/display_metadata.h>
#include <tunix/display_surface.h>
#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <stdlib.h>
#include <fcntl.h>
#include <new>

namespace tunix::display::virtio {
class QueueLock {
    pthread_mutex_t& mutex_;
public:
    explicit QueueLock(pthread_mutex_t& m) : mutex_(m) { pthread_mutex_lock(&mutex_); }
    ~QueueLock() { pthread_mutex_unlock(&mutex_); }
};

// Event pages carry advisory sequence and arm tickets. Pixel/command writes
// require the separately process-bound grant. A socket detects peer loss.
class EventPage {
public:
    int fd = -1;
    void* mapping = MAP_FAILED;
    bool create(bool producer) {
        fd = tunix_shm_create(4096, O_CLOEXEC);
        if (fd < 0) return false;
        mapping = mmap(nullptr, 4096, PROT_READ | (producer ? PROT_WRITE : 0), MAP_SHARED, fd, 0);
        return mapping != MAP_FAILED && !tunix_fd_rights_limit(fd, TU_RIGHT_STAT |
            TU_RIGHT_TRANSFER | TU_RIGHT_MAP_READ | (producer ? 0u : unsigned(TU_RIGHT_MAP_WRITE)));
    }
    ~EventPage() {
        if (mapping != MAP_FAILED) munmap(mapping, 4096);
        if (fd >= 0) close(fd);
    }
};

inline void refuse_open(int fd, int error) {
    const tunix_display_offer response{1, uint32_t(error), 0, 0, 0};
    ::service::control::send(fd, &response, sizeof(response));
}

/** Prepared surface and the driver's private validation storage. Both fronts
 * remain charged until the host and renderer have released the losing front. */
struct SessionFront {
    SurfaceArena::Extent extent;
    Resource2D resource;
    Mode mode{};
    tunix_display_surface surface{};
    uint32_t pitch{};
    uint64_t pixel_offset{};
    Damage* scratch{};
    size_t capacity{};
    bool attached{};

    const PresentationSlot* slot() const {
        return reinterpret_cast<const PresentationSlot*>(surface.address + extent.command_offset);
    }

    bool send_offer(int fd, unsigned version, int event_fd = -1) const {
        tunix_display_linear_offer offer{{{version, 0, surface.identity, extent.command_offset,
                                          extent.bytes}, pitch, 0}, TU_DISPLAY_XRGB8888, 0, pixel_offset};
        const auto bytes = version == TU_DISPLAY_LINEAR_SESSION ? sizeof(offer) :
                           version == TU_DISPLAY_PITCH_SESSION ? sizeof(offer.layout) : sizeof(offer.layout.surface);
        return ::service::control::send(fd, &offer, bytes, event_fd) == ssize_t(bytes);
    }

    template<class Driver>
    void retire(Driver& driver, SurfaceArena& arena, pthread_mutex_t& queue) {
        if (attached) {
            QueueLock lock(queue);
            if (!resource.retire(driver))
                _exit(1);
        }
        if (surface.identity) {
            tunix_display_surface release{1, sizeof(release), TU_DISPLAY_WITHDRAW, -1,
                                          0, 0, surface.identity, 0};
            if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &release))
                _exit(1);
        }
        free(scratch);
        if (extent.resource) {
            QueueLock lock(queue);
            if (!arena.release(extent))
                _exit(1);
        }
        this->~SessionFront();
        new (this) SessionFront{};
    }

    template<class Driver>
    int prepare(Driver& driver, int fd, SurfaceArena& arena, pthread_mutex_t& queue,
                uint64_t iova, Mode requested, uint64_t command_pages, bool padded_source = false) {
        mode = requested;
        const uint64_t packed = uint64_t(mode.width) * 4;
        const uint64_t row_bytes = packed + (padded_source ? 64u : 0u);
        if (row_bytes > UINT32_MAX || !mode.height || row_bytes > UINT32_MAX / mode.height)
            return EOVERFLOW;
        pitch = row_bytes;
        // A qualification source has a different origin and pitch from the
        // packed host resource. Both areas contain pixels owned by this client.
        pixel_offset = padded_source ? packed * mode.height + 64 : 0;
        const uint64_t extra = padded_source ? row_bytes * mode.height + 64 : 0;
        {
            QueueLock lock(queue);
            if (!arena.reserve(mode.width, mode.height, command_pages, extent, extra))
                return ENOSPC;
        }
        capacity = (extent.bytes - extent.command_offset - sizeof(PresentationSlot)) / sizeof(Damage);
        scratch = static_cast<Damage*>(malloc(capacity * sizeof(Damage)));
        if (!scratch)
            return ENOMEM;
        tunix_display_surface request{1, sizeof(request), TU_DISPLAY_ALLOCATE, fd,
                                      extent.offset, extent.bytes, 0, 0};
        if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &request))
            return errno;
        surface = request;
        QueueLock lock(queue);
        attached = resource.prepare(driver, mode, extent.resource, iova + extent.offset, extent.pixel_bytes);
        if (resource.indeterminate())
            _exit(1);
        return attached ? 0 : driver.command_error();
    }

    LinearPixels pixels() const {
        const auto* base = reinterpret_cast<const uint8_t*>(surface.address);
        const auto pitch = uint64_t(mode.width) * 4;
        return {base + pixel_offset, reinterpret_cast<uint8_t*>(surface.address), this->pitch, pitch,
                extent.command_offset - pixel_offset, extent.pixel_bytes};
    }
};

template<class Driver>
void run_session(Driver& driver, int fd, const tunix_display_open& open, SurfaceArena& arena,
                 pthread_mutex_t& queue, bool& occupied, tunix_display_connector& connector, uint64_t& inventory_revision,
                 uint64_t iova, bool may_modeset) {
    SessionFront fronts[2];
    auto* front = &fronts[0];
    auto* candidate = &fronts[1];
    EventPage submits, completions;
    bool visible = false;
    uint64_t prepared_revision = 0, prepared_timing = 0;
    int error = ENOMEM;
    if (submits.create(false) && completions.create(true))
        error = front->prepare(driver, fd, arena, queue, iova,
                               {1, open.width, open.height}, open.command_pages);
    if (error) {
        refuse_open(fd, error);
    } else {
        const auto identity = front->surface.identity;
        LaneEvent event;
        event.bind(static_cast<service::DirectionalState*>(completions.mapping),
                   static_cast<const service::DirectionalState*>(submits.mapping));
        Output output;
        Lease render_lease(output, render), present_lease(output, present),
              mode_lease(output, may_modeset ? unsigned(modeset) : 0u);
        alignas(PresentationLane) unsigned char lane_storage[sizeof(PresentationLane)];
        auto* lane = new (lane_storage) PresentationLane(
            present_lease, render_lease, front->mode, front->resource, front->pixels());
        if (front->send_offer(fd, open.version, submits.fd) &&
            ::service::control::send(fd, &identity, sizeof(identity), completions.fd) ==
                sizeof(identity)) {
            for (uint64_t seq = 1; seq;) {
                bool control = false;
                if (!event.await(seq, fd, UINT64_MAX, &control)) {
                    if (!control)
                        break;
                    tunix_display_timing_request wire{};
                    const auto length = recv(fd, &wire, sizeof(wire), MSG_TRUNC);
                    const auto& request = wire.mode;
                    if (!((length == sizeof(request) && request.version == 1) ||
                          (length == sizeof(wire) && request.version == 2 &&
                           request.operation == TU_DISPLAY_MODE_PREPARE)))
                        break;
                    if (!may_modeset)
                        break;
                    if (request.operation == TU_DISPLAY_MODE_RELEASE) {
                        candidate->retire(driver, arena, queue);
                        constexpr uint32_t released = 0;
                        if (::service::control::send(fd, &released, sizeof(released)) != sizeof(released))
                            break;
                        continue;
                    }
                    if (request.operation != TU_DISPLAY_MODE_PREPARE)
                        break;
                    if (!visible || candidate->attached || !request.width || !request.height ||
                        !request.command_pages) {
                        refuse_open(fd, EINVAL);
                        continue;
                    }
                    if (request.version == 2) {
                        const bool current = [&] {
                            QueueLock lock(queue);
                            return wire.revision == inventory_revision &&
                                   wire.output == uint64_t(open.connector) + 1 && driver.has_timing(wire.timing) &&
                                   request.width == connector.width && request.height == connector.height;
                        }();
                        if (!current) {
                            refuse_open(fd, ESTALE);
                            continue;
                        }
                    }
                    const auto result = candidate->prepare(driver, fd, arena, queue, iova,
                        {seq, request.width, request.height}, request.command_pages);
                    if (result) {
                        candidate->retire(driver, arena, queue);
                        refuse_open(fd, result);
                    } else {
                        prepared_revision = wire.revision;
                        prepared_timing = wire.timing;
                        if (!candidate->send_offer(fd, open.version))
                            break;
                    }
                    continue;
                }
                if (candidate->attached) {
                    const auto* slot = candidate->slot();
                    PresentationSnapshot snapshot{};
                    uint32_t status = EINVAL;
                    if (snapshot_presentation(*slot, nullptr, 0, nullptr, 0, candidate->mode,
                                              seq, snapshot) != Result::ok || !snapshot.full)
                        break;
                    {
                        QueueLock lock(queue);
                        using Switch = Resource2D::Switch;
                        Transaction transaction;
                        // SessionFront already owns the charged hardware
                        // backing. The output transaction tracks generation.
                        if (output.prepare(mode_lease, output.generation(), candidate->mode,
                                           uint64_t(candidate->mode.width) * 4,
                                           candidate->extent.pixel_bytes, transaction,
                                           [](Reservation&) { return true; }) != Result::ok ||
                            output.submit(mode_lease, transaction) != Result::ok)
                            break;
                        auto result = Switch::refused;
                        if (prepared_revision && prepared_revision != inventory_revision)
                            status = ESTALE;
                        else if (inventory_revision == UINT64_MAX)
                            status = EOVERFLOW;
                        else
                            result = candidate->resource.switch_to(driver, open.connector);
                        if (result == Switch::unknown)
                            _exit(1);
                        if (result == Switch::committed) {
                            Reservation displaced;
                            if (!output.activated(transaction, displaced))
                                _exit(1);
                            auto* previous = front;
                            front = candidate;
                            candidate = previous;
                            // The next text or compositor owner starts with the
                            // last committed mode, even after this front retires.
                            ++inventory_revision;
                            driver.committed_timing(open.connector, prepared_timing);
                            connector.width = front->mode.width;
                            connector.height = front->mode.height;
                            status = 0;
                            lane->~PresentationLane();
                            // The successful full upload is the base image for
                            // the next partial update on the replacement.
                            lane = new (lane_storage) PresentationLane(present_lease, render_lease,
                                front->mode, front->resource, front->pixels(), seq, snapshot.content);
                        } else {
                            if (!output.rejected(transaction))
                                _exit(1);
                            lane->discard_modeset(seq);
                        }
                    }
                    if (event.publish() || ::service::control::send(fd, &status, sizeof(status)) != sizeof(status))
                        break;
                } else {
                    const auto* slot = front->slot();
                    const auto* rectangles = reinterpret_cast<const Damage*>(slot + 1);
                    Result admission{};
                    uint64_t token{};
                    {
                        QueueLock lock(queue);
                        const auto outcome = lane->present(driver, *slot, rectangles, front->capacity,
                            front->scratch, front->capacity, seq, token, admission,
                            visible ? nullptr : &open.connector);
                        if (outcome == PresentationLane::Outcome::device_uncertain)
                            _exit(1);
                        if (outcome != PresentationLane::Outcome::completed)
                            break;
                        visible = true;
                    }
                    if (!lane->collected(token) || event.publish())
                        break;
                }
                ++seq;
            }
        }
        lane->~PresentationLane();
    }
    if (visible) {
        QueueLock lock(queue);
        if (!driver.execute(set_scanout(open.connector, {}, 0, driver.fence())))
            _exit(1);
    }
    candidate->retire(driver, arena, queue);
    front->retire(driver, arena, queue);
    QueueLock lock(queue);
    occupied = false;
}
}

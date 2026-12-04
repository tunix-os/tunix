#pragma once
#include "presentation.hpp"
#include "surface_arena.hpp"
#include "../lane_event.hpp"
#include "../../control_packet.hpp"
#include <tunix/display_inventory.h>
#include <tunix/display_surface.h>
#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <stdlib.h>
#include <fcntl.h>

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

template<class Driver>
void run_session(Driver& driver, int fd, const tunix_display_open& open, SurfaceArena& arena,
                 pthread_mutex_t& queue, bool& occupied, uint64_t base, uint64_t iova) {
    Mode mode{1, open.width, open.height};
    SurfaceArena::Extent extent;
    Resource2D resource;
    {
        QueueLock lock(queue);
        if (!arena.reserve(mode.width, mode.height, open.command_pages, extent)) {
            occupied = false;
            refuse_open(fd, ENOSPC);
            return;
        }
        if (!resource.prepare(driver, mode, extent.resource, iova + extent.offset, extent.pixel_bytes)) {
            if (resource.indeterminate() || !arena.release(extent)) _exit(1);
            occupied = false;
            refuse_open(fd, EIO);
            return;
        }
    }
    tunix_display_surface surface{1, sizeof(surface), TU_DISPLAY_OFFER, fd,
                                  extent.offset, extent.bytes, 0, 0};
    EventPage submits, completions;
    const size_t capacity = (extent.bytes - extent.command_offset - sizeof(PresentationSlot)) /
                            sizeof(Damage);
    auto* scratch = static_cast<Damage*>(malloc(capacity * sizeof(Damage)));
    bool visible = false;
    if (!scratch || !submits.create(false) || !completions.create(true) ||
        ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &surface)) {
        refuse_open(fd, errno ? errno : ENOMEM);
    } else {
        const tunix_display_offer offer{1, 0, surface.identity, extent.command_offset, extent.bytes};
        LaneEvent event;
        event.bind(static_cast<service::DirectionalState*>(completions.mapping),
                   static_cast<const service::DirectionalState*>(submits.mapping));
        auto* pixels = reinterpret_cast<uint8_t*>(base + extent.offset);
        const auto* slot = reinterpret_cast<const PresentationSlot*>(pixels + extent.command_offset);
        const auto* rectangles = reinterpret_cast<const Damage*>(slot + 1);
        Output output;
        Lease render_lease(output, render), present_lease(output, present);
        const uint64_t pitch = uint64_t(mode.width) * 4;
        PresentationLane lane(present_lease, render_lease, mode, resource,
                              {pixels, pixels, pitch, pitch, extent.pixel_bytes, extent.pixel_bytes});
        if (::service::control::send(fd, &offer, sizeof(offer), submits.fd) == sizeof(offer) &&
            ::service::control::send(fd, &offer.identity, sizeof(offer.identity), completions.fd) ==
                sizeof(offer.identity)) {
            for (uint64_t seq = 1; seq && event.await(seq, fd, UINT64_MAX); ++seq) {
                Result admission{};
                uint64_t token{};
                {
                    QueueLock lock(queue);
                    const auto outcome = lane.present(driver, *slot, rectangles, capacity, scratch,
                        capacity, seq, token, admission, visible ? nullptr : &open.connector);
                    if (outcome == PresentationLane::Outcome::device_uncertain) _exit(1);
                    if (outcome != PresentationLane::Outcome::completed) break;
                    visible = true;
                }
                if (!lane.collected(token) || event.publish()) break;
            }
        }
        surface = {1, sizeof(surface), TU_DISPLAY_WITHDRAW, -1, 0, 0, offer.identity, 0};
        if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &surface) && errno != ENOENT) _exit(1);
    }
    free(scratch);
    QueueLock lock(queue);
    if ((visible && !driver.execute(set_scanout(open.connector, {}, 0, driver.fence()))) ||
        !resource.retire(driver) || !arena.release(extent))
        _exit(1);
    occupied = false;
}
}

#pragma once
#include "../../services/display/output_channel.hpp"
#include "../../services/control_runtime.hpp"
#include "../../../data/driver-sdk/include/tunix/driver/display_pixels.hpp"
#include <tunix/display_layout.h>
#include <tunix/display_metadata.h>
#include <tunix/display_surface.h>
#include <tunix/service_peer.h>
#include <sys/ioctl.h>
#include <pthread.h>
#include <new>
#include <stdlib.h>

namespace {
using namespace tunix::display;

struct Binding {
    tunix_intel_display surface{};

    bool allocate(unsigned operation, uint64_t bytes) {
        surface = request(operation);
        surface.bytes = bytes;
        return ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &surface) == 0;
    }

    ~Binding() {
        if (!surface.identity)
            return;
        auto release = request(TU_INTEL_DISPLAY_RELEASE);
        release.identity = surface.identity;
        if (ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &release))
            _exit(1); // Kernel owns uncertain scanout retirement.
    }
};

/** One fixed inherited output. Shared renderer pages are CPU-only. The two
 * scanout buffers are private and we reuse one only after it is displaced. */
class FixedOutput {
    const tunix_intel_display mode_;
    const uint64_t provider_;
    bool occupied_ = false;
    bool seat_ = false;
    struct Connection { FixedOutput& owner; int fd; uint64_t command_pages; };

    void run(int fd, uint64_t command_pages) {
        constexpr uint64_t page = 4096;
        const auto command = (mode_.bytes + page - 1) & ~(page - 1);
        if (!command_pages || command_pages > (UINT64_MAX - command) / page) {
            refuse_open(fd, EINVAL);
            return;
        }
        const auto bytes = command + command_pages * page;
        Binding staging, fronts[2];
        EventPage submits, completions;
        if (!staging.allocate(TU_INTEL_DISPLAY_STAGING, bytes) ||
            !fronts[0].allocate(TU_INTEL_DISPLAY_BIND, command) ||
            !fronts[1].allocate(TU_INTEL_DISPLAY_BIND, command) ||
            !submits.create(false) || !completions.create(true)) {
            refuse_open(fd, errno);
            return;
        }
        tunix_display_surface loan{1, sizeof(loan), TU_DISPLAY_OFFER, fd,
                                  staging.surface.identity, bytes, 0, 0};
        if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &loan)) {
            refuse_open(fd, errno);
            return;
        }
        const auto capacity = (bytes - command - sizeof(PresentationSlot)) / sizeof(Damage);
        struct Scratch { Damage* data; ~Scratch() { free(data); } } scratch{
            static_cast<Damage*>(malloc(capacity * sizeof(Damage)))};
        if (!scratch.data) {
            refuse_open(fd, ENOMEM);
            return;
        }
        tunix_display_linear_offer offer{
            {{TU_DISPLAY_LINEAR_SESSION, 0, loan.identity, command, bytes}, mode_.pitch, 0},
            TU_DISPLAY_XRGB8888, 0, 0};
        if (::service::control::send(fd, &offer, sizeof(offer), submits.fd) != sizeof(offer) ||
            ::service::control::send(fd, &loan.identity, sizeof(loan.identity), completions.fd) != sizeof(loan.identity))
            return;

        LaneEvent event;
        event.bind(static_cast<tunix::service::DirectionalState*>(completions.mapping),
                   static_cast<const tunix::service::DirectionalState*>(submits.mapping));
        const auto* slot = reinterpret_cast<const PresentationSlot*>(staging.surface.address + command);
        const Mode mode{1, mode_.width, mode_.height};
        const Damage full{0, 0, mode.width, mode.height};
        for (uint64_t sequence = 1; sequence && event.await(sequence, fd, UINT64_MAX); ++sequence) {
            PresentationSnapshot snapshot{};
            if (snapshot_presentation(*slot, reinterpret_cast<const Damage*>(slot + 1),
                                      capacity, scratch.data, capacity, mode,
                                      sequence, snapshot) != Result::ok ||
                (sequence == 1 && !snapshot.full))
                break;
            const auto index = (sequence - 1) & 1;
            const auto copy = [&](const tunix_intel_display& to) {
                const LinearPixels pixels{reinterpret_cast<const uint8_t*>(staging.surface.address),
                    reinterpret_cast<uint8_t*>(to.address), mode_.pitch, mode_.pitch, command, command};
                if (snapshot.full)
                    pixels.copy(full);
                else
                    for (size_t i = 0; i < snapshot.count; ++i)
                        pixels.copy(scratch.data[i]);
            };
            const auto& back = fronts[index].surface;
            copy(back);
            auto flip = request(TU_INTEL_DISPLAY_ARM);
            flip.identity = back.identity;
            if (ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &flip))
                _exit(1);
            // Refresh the displaced buffer from the same accepted generation
            // before releasing the staging image to its producer.
            copy(fronts[index ^ 1].surface);
            if (event.publish())
                break;
        }
    }

    static void* session(void* context) {
        const auto connection = *static_cast<Connection*>(context);
        free(context);
        auto& driver = connection.owner;
        driver.run(connection.fd, connection.command_pages);
        __atomic_store_n(&driver.occupied_, false, __ATOMIC_RELEASE);
        close(connection.fd);
        return nullptr;
    }

    bool peer(int fd, tunix_service_peer& info) const {
        socklen_t size = sizeof(info);
        return !getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &info, &size) &&
            size == sizeof(info) && info.incarnation && info.image && info.provider == provider_ &&
            ((info.role == TU_ROLE_INIT && info.flags == TUNIX_SERVICE_PEER_SUPERVISOR) ||
             ((info.role == TU_ROLE_TERMINAL || info.role == TU_ROLE_DISPLAY_POLICY) &&
               info.flags == TUNIX_SERVICE_PEER_DELEGATED) ||
             (info.role == TU_ROLE_NONE && info.flags == TUNIX_SERVICE_PEER_DISPLAY));
    }

    bool dispatch(int fd) {
        uint32_t op;
        if (recv(fd, &op, sizeof(op), MSG_PEEK) != sizeof(op))
            return false;
        tunix_service_peer identity{};
        if (!peer(fd, identity))
            return false;
        if (op == TU_DISPLAY_QUERY_METADATA) {
            tunix_display_query query{};
            if (recv(fd, &query, sizeof(query), MSG_TRUNC) != sizeof(query))
                return false;
            tunix_display_metadata info{};
            info.version = TU_DISPLAY_QUERY_METADATA;
            info.provider = provider_;
            info.revision = info.output = info.timing = 1;
            info.width = mode_.width;
            info.height = mode_.height;
            info.modes = 1;
            info.flags = TU_DISPLAY_CONNECTED | TU_DISPLAY_CURRENT_MODE | TU_DISPLAY_PREFERRED_MODE;
            if (query.connector || query.mode || query.reserved || query.provider != provider_ ||
                (query.revision && query.revision != info.revision))
                info.error = ESTALE;
            ::service::control::send(fd, &info, sizeof(info));
            return false;
        }
        if (op == TU_DISPLAY_BIND_SEAT) {
            tunix_display_seat_selection seat{};
            if (recv(fd, &seat, sizeof(seat), MSG_TRUNC) != sizeof(seat))
                return false;
            uint32_t error = 0;
            if (identity.role != TU_ROLE_INIT && identity.role != TU_ROLE_DISPLAY_POLICY)
                error = EACCES;
            else if (seat.connector || seat.provider != provider_ || seat.revision != 1 || seat.output != 1)
                error = ESTALE;
            else
                seat_ = true;
            ::service::control::send(fd, &error, sizeof(error));
            return false;
        }
        tunix_display_checked_open checked{};
        const auto& open = checked.session;
        if (op != TU_DISPLAY_CHECKED_OPEN ||
            recv(fd, &checked, sizeof(checked), MSG_TRUNC) != sizeof(checked) ||
            checked.reserved || checked.revision != 1 || checked.output != 1 || checked.timing != 1 ||
            open.provider != provider_ || open.connector || open.version != TU_DISPLAY_LINEAR_SESSION ||
            !open.command_pages || open.width != mode_.width || open.height != mode_.height ||
            identity.role == TU_ROLE_DISPLAY_POLICY || (identity.role != TU_ROLE_INIT && !seat_)) {
            refuse_open(fd, EINVAL);
            return false;
        }
        if (__atomic_exchange_n(&occupied_, true, __ATOMIC_ACQ_REL)) {
            refuse_open(fd, EBUSY);
            return false;
        }
        auto* connection = static_cast<Connection*>(malloc(sizeof(Connection)));
        pthread_t worker;
        int error = ENOMEM;
        if (connection) {
            new (connection) Connection{*this, fd, open.command_pages};
            error = pthread_create(&worker, nullptr, session, connection);
        }
        if (error) {
            free(connection);
            __atomic_store_n(&occupied_, false, __ATOMIC_RELEASE);
            refuse_open(fd, error);
            return false;
        }
        pthread_detach(worker);
        return true;
    }

public:
    FixedOutput(const tunix_intel_display& mode, uint64_t provider) : mode_(mode), provider_(provider) {}

    bool serve(int listener) {
        ::service::control::PollArray sockets;
        sockets.data[0] = {4, POLLIN, 0};
        sockets.data[1] = {listener, POLLIN, 0};
        size_t count = 2;
        while (true) {
            if (poll(sockets.data, count, -1) < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (sockets.data[0].revents)
                return true;
            for (size_t i = count; i-- > 2;) {
                if (!sockets.data[i].revents)
                    continue;
                const int fd = sockets.data[i].fd;
                if (!(sockets.data[i].revents & POLLIN) || !dispatch(fd))
                    close(fd);
                sockets.data[i] = sockets.data[--count];
            }
            if (!sockets.data[1].revents)
                continue;
            if (sockets.data[1].revents != POLLIN)
                return false;
            const int fd = tunix_service_accept(listener, SOCK_NONBLOCK);
            if (fd < 0) {
                if (errno == EINTR || errno == EAGAIN)
                    continue;
                return false;
            }
            const uint32_t flags = 1 | TU_DISPLAY_HAS_METADATA | TU_DISPLAY_LINEAR_AVAILABLE |
                                  (seat_ ? TU_DISPLAY_SEAT_OUTPUT : 0);
            const struct Inventory {
                tunix_display_inventory header;
                tunix_display_connector connector;
            } inventory{{1, 1, provider_}, {flags, mode_.width, mode_.height, 0}};
            tunix_service_peer info{};
            if (peer(fd, info) && sockets.reserve(count + 1) &&
                ::service::control::send(fd, &inventory, sizeof(inventory)) == sizeof(inventory))
                sockets.data[count++] = {fd, POLLIN, 0};
            else
                close(fd);
        }
    }
};
}

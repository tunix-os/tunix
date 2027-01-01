// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "connection.hpp"
#include "scanout.hpp"
#include "../../services/control_runtime.hpp"
#include <tunix/display_desktop.h>
#include <tunix/service_peer.h>
#include <sys/ioctl.h>
#include <pthread.h>
#include <new>
#include <stdlib.h>

namespace {
using namespace tunix::display;

class IntelOutput {
    const tunix_intel_display firmware_;
    const uint64_t provider_;
    SinkCatalog& sink_;
    tunix::intel_display::SinkPresence presence_;
    bool occupied_{}, seat_{};
    pthread_mutex_t configuration_ = PTHREAD_MUTEX_INITIALIZER;
    uint64_t revision_{1}, current_{1};
    int presentation_fd_ = -1;
    uint64_t desktop_owner_{};
    bool replacement_ = false;

    struct Lock {
        pthread_mutex_t& mutex;

        explicit Lock(pthread_mutex_t& lock) : mutex(lock) {
            if (pthread_mutex_lock(&mutex))
                _exit(1);
        }

        ~Lock() {
            pthread_mutex_unlock(&mutex);
        }
    };

    struct Connection {
        IntelOutput& owner;
        int fd;
        uint64_t command_pages;
        bool may_modeset;
        tunix_intel_mode initial;
        uint64_t timing, revision;
    };

    bool timing(uint64_t id, tunix_intel_mode& mode, bool& preferred) const {
        if (id == 1) {
            mode = {};
            mode.width = firmware_.width;
            mode.height = firmware_.height;
            mode.pitch = firmware_.pitch;
            preferred = sink_.inherited_preferred();
            return true;
        }
        return id > 1 && sink_.candidate(id - 2, mode, preferred);
    }

    uint32_t refresh(uint64_t id) const {
        return id == 1 ? firmware_.refresh_mhz : sink_.refresh(id - 2);
    }

    void changed() {
        if (revision_ == UINT64_MAX)
            _exit(1);
        ++revision_;
    }

    /** Poll through the adapter owner; the hotplug worker never executes
     * presentation. Replacement invalidates old timing IDs and closes the
     * old session before publishing a different sink's admissible modes. */
    void watch() {
        using Presence = SinkCatalog::Presence;
        pollfd stop{4, POLLIN, 0};
        while (true) {
            const auto wake = poll(&stop, 1, 2000);
            if (wake < 0 && errno == EINTR)
                continue;
            if (wake)
                return;
            const auto state = sink_.presence(0);
            if (state == Presence::unavailable)
                return;
            if (state == Presence::absent) {
                Lock lock(configuration_);
                if (presence_.missing(sink_.complete()))
                    changed();
                continue;
            }
            if (state == Presence::same && sink_.complete()) {
                Lock lock(configuration_);
                replacement_ = false;
                if (presence_.found())
                    changed();
                continue;
            }

            SinkCatalog replacement;
            if (!replacement.probe(0))
                continue;
            replacement.qualify();
            Lock lock(configuration_);
            if (occupied_ && sink_.complete()) {
                if (!replacement_) {
                    // Stop a stale peer while its FD is still owned by the
                    // presentation worker. It restores the GOP front on exit.
                    presence_.detach();
                    replacement_ = true;
                    changed();
                    shutdown(presentation_fd_, SHUT_RDWR);
                }
                continue;
            }
            sink_.exchange(replacement);
            presence_.found();
            replacement_ = false;
            changed();
        }
    }

    static void* hotplug(void* opaque) {
        static_cast<IntelOutput*>(opaque)->watch();
        return nullptr;
    }

    void run(const Connection& connection) {
        const auto& [owner, fd, command_pages, may_modeset, mode, initial, revision] = connection;
        Frame frames[2];
        auto* front = &frames[0];
        auto* spare = &frames[1];
        EventPage submits, completions;
        front->id = initial;
        bool preferred;
        int error = ENOMEM;
        if (submits.create(false) && completions.create(true))
            error = front->prepare(fd, mode, command_pages, 1);
        if (error) {
            refuse_open(fd, error);
            return;
        }
        if (!front->offer(fd, submits.fd) ||
            ::service::control::send(fd, &front->transfer, sizeof(front->transfer),
                                     completions.fd) != sizeof(front->transfer))
            return;

        LaneEvent event;
        event.bind(static_cast<tunix::service::DirectionalState*>(completions.mapping),
                   static_cast<const tunix::service::DirectionalState*>(submits.mapping));
        bool pending = false;
        bool visible = false;
        for (uint64_t sequence = 1; sequence;) {
            bool control = false;
            if (!event.await(sequence, fd, UINT64_MAX, &control)) {
                if (!control || !may_modeset)
                    break;
                tunix_display_timing_request wire{};
                const auto length = recv(fd, &wire, sizeof(wire), MSG_TRUNC);
                const auto& change = wire.mode;
                if (length == sizeof(change) && change.version == 1 &&
                    change.operation == TU_DISPLAY_MODE_RELEASE) {
                    spare->reset();
                    pending = false;
                    constexpr uint32_t status = 0;
                    if (::service::control::send(fd, &status, sizeof(status)) != sizeof(status))
                        break;
                    continue;
                }
                if (length != sizeof(wire) || change.version != 2 ||
                    change.operation != TU_DISPLAY_MODE_PREPARE)
                    break;
                int status = 0;
                tunix_intel_mode next{};
                {
                    Lock lock(configuration_);
                    if (!presence_.connected() || wire.revision != revision_ || wire.output != 1 ||
                        !timing(wire.timing, next, preferred))
                        status = ESTALE;
                    else if (!visible || wire.timing == current_ || spare->transfer ||
                             !change.command_pages || change.width != next.width ||
                             change.height != next.height)
                        status = EINVAL;
                }
                if (!status)
                    status = spare->prepare(fd, next, change.command_pages, sequence);
                if (status) {
                    if (!pending && !spare->transfer)
                        spare->reset();
                    refuse_open(fd, status);
                    continue;
                }
                spare->id = wire.timing;
                spare->revision = wire.revision;
                pending = spare->offer(fd);
                if (!pending)
                    break;
                continue;
            }

            unsigned status = 0;
            if (pending) {
                {
                    Lock lock(configuration_);
                    if (!presence_.connected() || spare->revision != revision_)
                        status = ESTALE;
                    else if (!spare->present(sequence, true, status))
                        break;
                    if (!status) {
                        auto* old = front;
                        front = spare;
                        spare = old;
                        current_ = front->id;
                        changed();
                    }
                }
                pending = false;
                if (event.publish() ||
                    ::service::control::send(fd, &status, sizeof(status)) != sizeof(status))
                    break;
            } else {
                // A lease-local desktop timing becomes visible on its first
                // full paint. The firmware timing remains the recovery default.
                if (!visible && initial != 1) {
                    Lock lock(configuration_);
                    if (revision != revision_ || !presence_.connected() ||
                        !front->present(sequence, true, status) || status)
                        break;
                } else if (!front->present(sequence, false, status))
                    break;
                // The hardware may own this front even if the peer died
                // before observing completion. Restore before freeing it.
                visible = true;
                if (event.publish())
                    break;
            }
            ++sequence;
        }
        auto restore = request(TU_INTEL_DISPLAY_RESTORE);
        if (visible && ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &restore))
            _exit(1);
        Lock lock(configuration_);
        if (current_ != 1) {
            current_ = 1;
            changed();
        }
    }

    static void* session(void* context) {
        const auto connection = *static_cast<Connection*>(context);
        free(context);
        auto& driver = connection.owner;
        driver.run(connection);
        {
            Lock lock(driver.configuration_);
            driver.occupied_ = false;
            driver.presentation_fd_ = -1;
        }
        close(connection.fd);
        return nullptr;
    }

    bool peer(int fd, tunix_service_peer& info) const {
        socklen_t size = sizeof(info);
        return !getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &info, &size) &&
               size == sizeof(info) && info.incarnation && info.image &&
               info.provider == provider_ &&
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
            {
                Lock lock(configuration_);
                info.output = 1;
                info.revision = revision_;
                info.modes = 1 + sink_.admitted();
                if (sink_.complete()) {
                    info.physical_width_mm = sink_.dimensions.width_mm;
                    info.physical_height_mm = sink_.dimensions.height_mm;
                }
                tunix_intel_mode mode{};
                bool preferred;
                uint64_t id = 1;
                unsigned ordinal = query.mode;
                for (size_t i = 0; ordinal && i < sink_.size(); ++i) {
                    if (timing(i + 2, mode, preferred) && !--ordinal)
                        id = i + 2;
                }
                if (query.connector || ordinal || query.reserved || query.provider != provider_ ||
                    (query.revision && query.revision != revision_)) {
                    info.error = ESTALE;
                } else if (timing(id, mode, preferred)) {
                    info.timing = id;
                    info.width = mode.width;
                    info.height = mode.height;
                    info.refresh_mhz = refresh(id);
                    info.flags = TU_DISPLAY_DESKTOP_MODES |
                                 (presence_.connected() ? unsigned(TU_DISPLAY_CONNECTED) : 0u) |
                                 (id == current_ ? unsigned(TU_DISPLAY_CURRENT_MODE) : 0u) |
                                 (preferred ? unsigned(TU_DISPLAY_PREFERRED_MODE) : 0u);
                }
            }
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
            else {
                Lock lock(configuration_);
                if (seat.connector || seat.provider != provider_ || seat.revision != revision_ ||
                    seat.output != 1)
                    error = ESTALE;
                else
                    seat_ = true;
            }
            ::service::control::send(fd, &error, sizeof(error));
            return false;
        }
        if (op == TU_DISPLAY_DESKTOP_REVOKE) {
            tunix_display_revoke_request revoke{};
            if (recv(fd, &revoke, sizeof(revoke), MSG_TRUNC) != sizeof(revoke) ||
                identity.role != TU_ROLE_DISPLAY_POLICY || !revoke.process ||
                revoke.provider != provider_ || revoke.reserved)
                return false;
            {
                Lock lock(configuration_);
                if (occupied_ && revoke.process == desktop_owner_)
                    shutdown(presentation_fd_, SHUT_RDWR);
            }
            constexpr uint32_t ack = 0;
            ::service::control::send(fd, &ack, sizeof(ack));
            return false;
        }
        const bool desktop = op == TU_DISPLAY_DESKTOP_OPEN || op == TU_DISPLAY_DESKTOP_TEST;
        tunix_display_checked_open checked{};
        const auto& open = checked.session;
        if ((!desktop && op != TU_DISPLAY_CHECKED_OPEN) ||
            recv(fd, &checked, sizeof(checked), MSG_TRUNC) != sizeof(checked)) {
            refuse_open(fd, EINVAL);
            return false;
        }
        // Capture the approved timing under the catalog lock. Never retain
        // an index into a sink's list after dropping the lock.
        tunix_intel_mode mode{};
        tunix_display_sink result{op, 0, 0, 0};
        {
            Lock lock(configuration_);
            bool preferred;
            if (identity.role == TU_ROLE_DISPLAY_POLICY ||
                (identity.role != TU_ROLE_INIT && !seat_) ||
                (desktop && identity.flags != TUNIX_SERVICE_PEER_DISPLAY))
                result.error = EACCES;
            else if (!presence_.connected() || checked.reserved || checked.revision != revision_ ||
                     checked.output != 1 || (!desktop && checked.timing != current_) ||
                     open.provider != provider_ || open.connector ||
                     !timing(checked.timing, mode, preferred) || open.width != mode.width ||
                     open.height != mode.height)
                result.error = ESTALE;
            else if (open.version != TU_DISPLAY_LINEAR_SESSION)
                result.error = ENOTSUP;
            else if (op == TU_DISPLAY_DESKTOP_TEST)
                result.identity = sink_.identity();
            else if (!open.command_pages)
                result.error = EINVAL;
            else if (occupied_)
                result.error = EBUSY;
            else {
                occupied_ = true;
                presentation_fd_ = fd;
                desktop_owner_ =
                    identity.flags == TUNIX_SERVICE_PEER_DISPLAY ? identity.incarnation : 0;
            }
        }
        if (op == TU_DISPLAY_DESKTOP_TEST) {
            ::service::control::send(fd, &result, sizeof(result));
            return false;
        }
        if (result.error) {
            refuse_open(fd, result.error);
            return false;
        }
        auto* connection = static_cast<Connection*>(malloc(sizeof(Connection)));
        pthread_t worker;
        int error = ENOMEM;
        if (connection) {
            new (connection) Connection{*this,
                                        fd,
                                        open.command_pages,
                                        identity.role == TU_ROLE_TERMINAL,
                                        mode,
                                        checked.timing,
                                        checked.revision};
            error = pthread_create(&worker, nullptr, session, connection);
        }
        if (error) {
            free(connection);
            Lock lock(configuration_);
            occupied_ = false;
            presentation_fd_ = -1;
            refuse_open(fd, error);
            return false;
        }
        pthread_detach(worker);
        return true;
    }

public:
    IntelOutput(const tunix_intel_display& firmware, uint64_t provider, SinkCatalog& sink)
        : firmware_(firmware), provider_(provider), sink_(sink) {}

    bool serve(int listener) {
        pthread_t watcher;
        if (!pthread_create(&watcher, nullptr, hotplug, this))
            pthread_detach(watcher);
        ::service::control::PollArray sockets;
        sockets.data[0] = {4, POLLIN, 0};
        sockets.data[1] = {listener, POLLIN, 0};
        size_t count = 2;
        while (true) {
            if (poll(sockets.data, count, -1) < 0) {
                if (errno == EINTR)
                    continue;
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

            struct Inventory {
                tunix_display_inventory header;
                tunix_display_connector connector;
            } inventory{};

            {
                Lock lock(configuration_);
                const uint32_t flags = (presence_.connected() ? 1u : 0u) | TU_DISPLAY_HAS_METADATA |
                                       TU_DISPLAY_LINEAR_AVAILABLE |
                                       (seat_ ? TU_DISPLAY_SEAT_OUTPUT : 0u);
                tunix_intel_mode mode{};
                bool preferred;
                timing(current_, mode, preferred);
                inventory = {{1, 1, provider_}, {flags, mode.width, mode.height, 0}};
            }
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

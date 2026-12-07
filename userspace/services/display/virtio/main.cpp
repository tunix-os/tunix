#include "../../build_version.hpp"
#include "queue.hpp"
#if TUNIX_SELF_TESTS
#include "render_fixture.hpp"
#endif
#include "resource.hpp"
#include "session.hpp"
#include <new>
#include "surface_arena.hpp"
#include "presentation.hpp"
#include "../lane_event.hpp"
#include "../../control_packet.hpp"
#include "../../control_runtime.hpp"
#include <sys/mman.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <tunix/display_inventory.h>
#include <tunix/display_surface.h>
#include <tunix/ipc.h>
#include <tunix/network_service.h>
#include <tunix/capability.h>
#include <sys/ioctl.h>
#include <time.h>
#include <tunix.h>
#include <tunix/device.h>
#include <tunix/service.h>

namespace {
using namespace tunix::display::virtio;

bool operation(int fd, unsigned op, tunix_device_request& request) {
    request = {};
    request.version = TUNIX_DEVICE_VERSION;
    request.size = sizeof(request);
    request.operation = op;
    return ioctl(fd, TUNIX_DEVICE_IOCTL, &request) == 0;
}

int64_t milliseconds() {
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        return -1;
    return ts.tv_sec * int64_t(1000) + ts.tv_nsec / 1000000;
}

class Driver {
    ControlQueue queue_;
    volatile uint16_t* doorbell_{};
    int irq_{-1};
    bool pending_{};
    int command_error_ = EINVAL;
    bool refused_{};
    uint64_t fence_{};
    SurfaceArena arena_;
#if TUNIX_SELF_TESTS
    SurfaceArena fixture_arena_;
    size_t render_scratch_{};
#endif
    uint64_t iova_{};
    pthread_mutex_t queue_lock_ = PTHREAD_MUTEX_INITIALIZER;
    bool occupied_[sizeof(DisplayInfo::outputs) / sizeof(Scanout)]{};

#if TUNIX_SELF_TESTS
    Resource2D replacement_;
    uint8_t* replacement_pixels_{};
    SurfaceArena::Extent replacement_extent_;
#endif
    struct {
        tunix_display_inventory header;
        tunix_display_connector connectors[sizeof(DisplayInfo::outputs) / sizeof(Scanout)];
    } inventory_{};

    static uint64_t command_fence(const Header& cmd) { return cmd.fence; }
    template<class Command>
    static uint64_t command_fence(const Command& cmd) { return cmd.header.fence; }

    // Synchronous setup queries only. The presentation path can batch on
    // ControlQueue independently. Keep one absolute deadline across IRQs.
    template<class Command, class Response>
    bool query(const Command& cmd, uint32_t expected, Response& reply) {
        refused_ = false;
        const auto before = queue_.published();
        if (!queue_.submit(cmd, command_fence(cmd), expected, sizeof(reply)))
            return false;
        kick(before);
        return drain(1, [&](uint64_t, const uint8_t* data, size_t bytes) {
            if (bytes == sizeof(reply))
                memcpy(&reply, data, bytes);
        });
    }

    void kick(uint16_t before) {
        if (queue_.needs_kick(before))
            *doorbell_ = 0;
    }

    template<class Consumer>
    bool drain(unsigned remaining, Consumer consume) {
        // Read the clock only when a completion is missing. A batch already
        // present in the used ring needs neither a time read nor an IRQ ioctl.
        int64_t deadline = -1;
        while (remaining) {
            const auto result = queue_.collect(consume);
            if (result == ControlQueue::Result::done) {
                --remaining;
                continue;
            }
            if (result == ControlQueue::Result::rejected && remaining == 1) {
                refused_ = true;
                return false;
            }
            if (result != ControlQueue::Result::empty)
                break;
            const auto now = milliseconds();
            if (now < 0)
                break;
            if (deadline < 0)
                deadline = now + 3000;
            if (now >= deadline)
                break;
            if (pending_) {
                tunix_device_request r;
                if (!operation(irq_, TUNIX_DEVICE_REARM_PENDING, r))
                    break;
                pending_ = false;
            }
            if (!queue_.arm_interrupts())
                continue;
            pollfd event{irq_, POLLIN, 0};
            const auto ready = poll(&event, 1, int(deadline - now));
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready != 1 || event.revents != POLLIN)
                break;
            pending_ = true;
        }
        if (!remaining)
            return true;
        queue_.abandon();
        return false;
    }

public:
    bool definite_refusal() const { return refused_; }
    int command_error() const { return command_error_; }

    // A batch contains independent transfers. Fence every transfer before
    // flushing the output; a virtio backend may complete them out of order.
    template<class Command, class Encode>
    bool batch(size_t count, Encode encode) {
        while (count) {
            const auto before = queue_.published();
            unsigned submitted = 0;
            while (submitted < count && submitted < queue_.capacity()) {
                Command cmd;
                if (!encode(cmd, fence()) ||
                    !queue_.submit(cmd, cmd.header.fence, 0x1100, sizeof(Header))) {
                    queue_.abandon();
                    return false;
                }
                ++submitted;
            }
            kick(before);
            if (!drain(submitted, [](uint64_t, const uint8_t*, size_t) {}))
                return false;
            count -= submitted;
        }
        return true;
    }

    uint64_t fence() { return ++fence_; }

    template<class Command>
    bool execute(const Command& cmd) {
        Header reply{};
        const auto completed = query(cmd, 0x1100, reply) && ok(reply, sizeof(reply), command_fence(cmd));
        command_error_ = reply.type == 0x1201 ? ENOMEM : EINVAL; // VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY
        return completed;
    }

#if TUNIX_SELF_TESTS
    bool exercise_scanout(const tunix_device_request& grant, unsigned output) {
        // Use an odd stride and edge damage to expose rounding and offset errors.
        SurfaceArena::Extent initial;
        if (!fixture_arena_.reserve(65, 64, 1, initial) ||
            !fixture_arena_.reserve(80, 48, 1, replacement_extent_))
            return false;
        auto* pixels = reinterpret_cast<uint32_t*>(grant.mapping[1] + initial.offset);
        Resource2D front;
        for (unsigned i = 0; i < 65 * 64; ++i)
            pixels[i] = 0x005588cc;
        if (!front.prepare(*this, {1,65,64}, initial.resource, grant.argument + initial.offset, initial.pixel_bytes) ||
            !front.present(*this, output, {0,0,65,64}, true))
            return false;
        pixels[65 * 64 - 1] = 0x00ff33aa;
        const tunix::display::Damage edges[]{{64,63,1,1}, {0,0,1,1}};
        if (!front.refresh(*this, edges, 2))
            return false;
        pixels = reinterpret_cast<uint32_t*>(grant.mapping[1] + replacement_extent_.offset);
        for (unsigned y = 0; y < 48; ++y)
            for (unsigned x = 0; x < 80; ++x)
                pixels[y * 80 + x] = (x << 16) | (y << 8) | 0xab;
        replacement_pixels_ = reinterpret_cast<uint8_t*>(pixels);
        return replacement_.prepare(*this, {2,80,48}, replacement_extent_.resource,
                                    grant.argument + replacement_extent_.offset, replacement_extent_.pixel_bytes) &&
               replacement_.present(*this, output, {0,0,80,48}, true) && front.retire(*this) && fixture_arena_.release(initial);
    }
#endif



    bool start(uint64_t instance) {
        tunix_device_request grant, r;
        if (!operation(0, TUNIX_DEVICE_PREPARE, grant) ||
            !operation(0, TUNIX_DEVICE_ACTIVATE, r) || !operation(0, TUNIX_DEVICE_GPU_INFO, r))
            return false;
        if (r.argument > UINT16_MAX || r.sequence > 4094 || (r.sequence & 1) ||
            !r.bytes || r.bytes > 16 || (r.flags & ~1u))
            return false;
        iova_ = grant.argument;
        irq_ = grant.descriptors[0];
        doorbell_ = reinterpret_cast<volatile uint16_t*>(grant.mapping[0] + r.sequence);
        const unsigned depth = r.argument;
        const unsigned outputs = r.bytes;
        const bool edid = r.flags & 1;
        const auto private_bytes = tunix::virtio_gpu::private_bytes(depth, r.mapping[1] != 0);
        inventory_.header = {1, outputs, instance};
#if TUNIX_SELF_TESTS
        const uint32_t capsets = r.mapping[1];
        if (!fixture_arena_.initialize(private_bytes,
                                       grant.bytes))
            return false;
#endif
        if (!arena_.initialize(grant.bytes, r.mapping[0]) || !queue_.initialize(reinterpret_cast<void*>(grant.mapping[1]), grant.argument,
                               grant.bytes, depth, private_bytes - (r.mapping[1] ? 4096 : 0) - ControlQueue::arena_bytes(depth)) || !operation(0, TUNIX_DEVICE_START_IO, r))
            return false;
        DisplayInfo info;
        if (!query(get_display_info(++fence_), 0x1101, info) ||
            !valid_display_info(info, sizeof(info), outputs, fence_))
            return false;
#if TUNIX_SELF_TESTS
        for (uint32_t i = 0; i < capsets; ++i) {
            const GetCapsetInfo cmd{request(0x0108, ++fence_), i, 0};
            CapsetInfo cap{};
            if (!query(cmd, 0x1102, cap) || !cap.id || !cap.bytes)
                return false;
            struct { Header header; uint32_t id, version; } get{
                request(0x0109, ++fence_), cap.id, cap.version};
            if (cap.bytes > UINT32_MAX - sizeof(Header))
                return false;
            // Reserve precisely the rounded request/reply extent during exclusive startup.
            // On an uncertain completion, outer grant retirement owns the mapping.
            tunix_display_surface storage{1, sizeof(storage), TU_DISPLAY_PRIVATE_ALLOCATE,
                -1, grant.bytes, tunix::virtio::align(sizeof(get) + sizeof(Header) + cap.bytes, 4096), 0, 0};
            if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &storage) ||
                !queue_.staging_extent(reinterpret_cast<void*>(storage.address),
                                       grant.argument + storage.offset, storage.bytes))
                return false;
            auto before = queue_.published();
            if (!queue_.submit_staged(0, &get, sizeof(get),
                                      sizeof(Header) + cap.bytes, 0x1103))
                return false;
            kick(before);
            bool populated = false;
            if (!drain(1, [&](uint64_t, const uint8_t* data, size_t bytes) {
                    for (size_t j = sizeof(Header); j < bytes; ++j)
                        populated |= data[j] != 0;
                }) || ((cap.id == 1 || cap.id == 2) && !populated))
                return false;
            tunix_display_surface release{1, sizeof(release), TU_DISPLAY_PRIVATE_RELEASE,
                                          -1, storage.offset, 0, 0, 0};
            if (!queue_.staging_extent(nullptr, 0, 0) || ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &release))
                return false;
            dprintf(2, "virtio-gpu: capset=%u version=%u bytes=%u\n",
                    cap.id, cap.version, cap.bytes);
        }
        if (capsets) {
            auto send = [&](const auto& cmd) {
                const auto before = queue_.published();
                if (!queue_.submit_staged(ControlQueue::arena_bytes(depth), &cmd, sizeof(cmd),
                                          sizeof(Header), 0x1100))
                    return false;
                kick(before);
                return drain(1, [](uint64_t, const uint8_t*, size_t) {});
            };
            render_scratch_ = ControlQueue::arena_bytes(depth);
            const auto offset = private_bytes - 4096;
            if (!exercise_contexts(send, fence_, iova_ + offset,
                                   reinterpret_cast<uint8_t*>(grant.mapping[1]) + offset))
                return false;
        }
        unsigned first_enabled = outputs;
#endif
        for (unsigned i = 0; i < outputs; ++i) {
            if (!info.outputs[i].enabled)
                continue;
            size_t length = 0;
            if (edid) {
                Edid data;
                if (!query(get_edid(i, ++fence_), 0x1104, data))
                    return false;
                length = edid_bytes(data, sizeof(data), fence_);
            }
            inventory_.connectors[i] = {1, info.outputs[i].width, info.outputs[i].height,
                                        static_cast<uint32_t>(length)};
            dprintf(2, "virtio-gpu: scanout=%u size=%ux%u EDID=%zu bytes\n",
                    i, info.outputs[i].width, info.outputs[i].height, length);
#if TUNIX_SELF_TESTS
            if (first_enabled == outputs)
                first_enabled = i;
#endif
        }
#if TUNIX_SELF_TESTS
        if (first_enabled == outputs || !exercise_scanout(grant, first_enabled))
            return false;
#endif
        return true;
    }

#if TUNIX_SELF_TESTS
    // A separate process renders into process-bound pixel pages. The
    // virtqueue, admission ledger and fence state remain driver-private.
    bool exercise_renderer(int fd) {
        using namespace tunix::display;
        constexpr size_t control_bytes = 4096, pixel_bytes = 80 * 48 * 4;
        constexpr size_t extent = 4096;
        if (render_scratch_) {
            const auto transfer_page = tunix::virtio::align(render_scratch_, 4096) + 4096;
            tunix_display_surface denied{1, sizeof(denied), TU_DISPLAY_OFFER, fd,
                                         transfer_page, 4096, 0, 0};
            if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &denied) != -1 || errno != EINVAL)
                return false;
        }
        tunix_display_surface surface{1, sizeof(surface), TU_DISPLAY_OFFER, fd,
                                      replacement_extent_.offset, replacement_extent_.bytes, 0, 0};
        auto forbidden = surface;
        forbidden.offset = 0;
        if (!ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &forbidden) || errno != EINVAL)
            return false;
        if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &surface)) return false;
        auto overlap = surface;
        overlap.identity = 0;
        if (!ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &overlap) || errno != EBUSY)
            return false;
        const int object = tunix_shm_create(extent, O_CLOEXEC);
        if (object < 0)
            return false;
        auto* mapping = static_cast<uint8_t*>(mmap(nullptr, extent, PROT_READ, MAP_SHARED, object, 0));
        const uint64_t incarnation = inventory_.header.provider;
        const bool offered = mapping != MAP_FAILED &&
            !tunix_fd_rights_limit(object, TU_RIGHT_MAP_READ | TU_RIGHT_MAP_WRITE |
                                          TU_RIGHT_TRANSFER | TU_RIGHT_STAT) &&
            service::control::send(fd, &surface.identity, sizeof(surface.identity), object) == sizeof(surface.identity);
        close(object);
        if (!offered) {
            if (mapping != MAP_FAILED) munmap(mapping, extent);
            return false;
        }
        // Qualify same-incarnation withdrawal before starting either event
        // endpoint. The old renderer must already be inert on return.
        uint64_t mapped{};
        pollfd notice{fd, POLLIN, 0};
        tunix_display_surface withdraw{1, sizeof(withdraw), TU_DISPLAY_WITHDRAW, -1, 0, 0,
                                       surface.identity, 0};
        if (poll(&notice, 1, 3000) != 1 ||
            recv(fd, &mapped, sizeof(mapped), MSG_TRUNC) != sizeof(mapped) ||
            mapped != surface.identity || ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &withdraw))
            return false;
        surface.identity = 0;
        if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &surface) ||
            send(fd, &surface.identity, sizeof(surface.identity), MSG_NOSIGNAL) != sizeof(surface.identity))
            return false;
        const int feedback = tunix_shm_create(4096, O_CLOEXEC);
        auto* ack = feedback < 0 ? MAP_FAILED :
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, feedback, 0);
        const bool linked = ack != MAP_FAILED &&
            !tunix_fd_rights_limit(feedback, TU_RIGHT_MAP_READ | TU_RIGHT_TRANSFER | TU_RIGHT_STAT) &&
            service::control::send(fd, &incarnation, sizeof(incarnation), feedback) == sizeof(incarnation);
        if (feedback >= 0) close(feedback);
        if (!linked) {
            if (ack != MAP_FAILED) munmap(ack, 4096);
            munmap(mapping, extent);
            return false;
        }
        LaneEvent event;
        event.bind(static_cast<tunix::service::DirectionalState*>(ack),
                   reinterpret_cast<const tunix::service::DirectionalState*>(mapping));
        Mode mode{2,80,48};
        Output output;
        Lease renderer(output, render), lane(output, present);

        const auto& slot = *reinterpret_cast<const PresentationSlot*>(
            replacement_pixels_ + replacement_extent_.command_offset);
        const auto* wire = reinterpret_cast<const Damage*>(&slot + 1);
        constexpr size_t capacity = (control_bytes - sizeof(PresentationSlot)) / sizeof(Damage);
        Damage scratch[capacity];
        LinearPixels pixels{replacement_pixels_, replacement_pixels_, 320, 320,
                            pixel_bytes, pixel_bytes};
        PresentationLane submissions(lane, renderer, mode, replacement_, pixels);
        bool success = true;
        for (uint64_t expected = 1; expected <= 33 && success; ++expected) {
            const uint64_t sequence = expected;
            uint64_t token{};
            Result admission{};
            success = event.await(sequence, fd, uint64_t(milliseconds() + 3000) * 1000000) &&
                submissions.present(*this, slot, wire, capacity, scratch, capacity, sequence,
                                    token, admission) == PresentationLane::Outcome::completed &&
                submissions.collected(token);
            if (success && expected < 33)
                success = !event.publish();
        }
        if (!success) {
            munmap(ack, 4096);
            munmap(mapping, extent);
            return false;
        }
        // Publish a real request and discard its completion. Init kills the
        // owner while the command has an unknown outcome. Never reuse its slot.
        if (render_scratch_) {
            // Establish the context before publishing two fenced batches together.
            // Both slots remain leased when init retires this driver incarnation.
            Context create{request(0x200, fence()), 5, 0, "reset"};
            create.header.context = 3;
            auto before = queue_.published();
            if (!queue_.submit_staged(render_scratch_, &create, sizeof(create),
                                      sizeof(Header), 0x1100))
                return false;
            kick(before);
            if (!drain(1, [](uint64_t, const uint8_t*, size_t) {}))
                return false;
            before = queue_.published();
            for (unsigned i = 0; i < 2; ++i) {
                Submit batch{request(0x207, fence()), 4, 0, 0, 0};
                batch.header.context = 3;
                const auto offset = render_scratch_ + i * (sizeof(batch) + sizeof(Header));
                if (!queue_.submit_staged(offset, &batch, sizeof(batch), sizeof(Header), 0x1100))
                    return false;
            }
            kick(before);
        } else {
            const auto before = queue_.published();
            const auto abandoned = fence();
            if (!queue_.submit(get_display_info(abandoned), abandoned, 0x1101, sizeof(DisplayInfo)))
                return false;
            kick(before);
        }
        queue_.abandon();
        const bool finished = !event.publish();
        munmap(ack, 4096);
        munmap(mapping, extent);
        return finished;
    }
#endif

    struct Connection {
        Driver* driver;
        int fd;
        tunix_display_open open;
        bool may_modeset;
    };

    static void* session_thread(void* argument) {
        auto* connection = static_cast<Connection*>(argument);
        Driver& driver = *connection->driver;
        const int fd = connection->fd;
        const auto open = connection->open;
        const bool may_modeset = connection->may_modeset;
        free(connection);
#if TUNIX_SELF_TESTS
        if (!open.version) {
            if (!driver.replacement_.present(driver, 0, {0,0,80,48}, true) ||
                !driver.exercise_renderer(fd)) _exit(1);
        } else
#endif
            run_session(driver, fd, open, driver.arena_, driver.queue_lock_,
                        driver.occupied_[open.connector], driver.iova_, may_modeset);
        close(fd);
        return nullptr;
    }

    // Only admitted modesets get a worker. An inventory reader may hold its
    // socket open without consuming a thread or the output reservation.
    bool dispatch_session(int fd) {
        tunix_display_open open{};
        if (recv(fd, &open, sizeof(open), MSG_TRUNC) != sizeof(open))
            return false;
        tunix_service_peer peer{};
        socklen_t length = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &length) || length != sizeof(peer))
            return false;
        const bool may_modeset = peer.role == TU_ROLE_TERMINAL && peer.flags == TUNIX_SERVICE_PEER_DELEGATED;
#if TUNIX_SELF_TESTS
        const bool fixture = !open.version && peer.role == TU_ROLE_INIT &&
                             peer.flags == TUNIX_SERVICE_PEER_SUPERVISOR;
#else
        constexpr bool fixture = false;
#endif
        if ((!fixture && open.version != 1) || open.provider != inventory_.header.provider ||
            open.connector >= inventory_.header.count || (!fixture && !open.command_pages)) {
            refuse_open(fd, EINVAL);
            return false;
        }
        const auto& c = inventory_.connectors[open.connector];
        if (!fixture && (!c.enabled || c.width != open.width || c.height != open.height)) {
            refuse_open(fd, EINVAL);
            return false;
        }
        auto* connection = static_cast<Connection*>(malloc(sizeof(Connection)));
        if (!connection) {
            refuse_open(fd, ENOMEM);
            return false;
        }
        *connection = {this, fd, open, may_modeset};
        // One worker per admitted output, including competing open attempts
        // which arrive before the first worker gets scheduled.
        {
            QueueLock lock(queue_lock_);
            if (occupied_[open.connector]) {
                free(connection);
                refuse_open(fd, EBUSY);
                return false;
            }
            occupied_[open.connector] = true;
        }
        pthread_t worker{};
        const int error = pthread_create(&worker, nullptr, session_thread, connection);
        if (error) {
            QueueLock lock(queue_lock_);
            occupied_[open.connector] = false;
            free(connection);
            refuse_open(fd, error);
            return false;
        }
        pthread_detach(worker);
        return true;
    }

    bool serve(int listener) {
        ::service::control::PollArray sockets;
        sockets.data[0] = {4, POLLIN, 0};
        sockets.data[1] = {listener, POLLIN, 0};
        size_t count = 2;
        int64_t accept_after = 0;
        for (;;) {
            int timeout = -1;
            if (accept_after) {
                const auto now = milliseconds();
                if (now < 0) return false;
                if (now >= accept_after) {
                    sockets.data[1].fd = listener;
                    accept_after = 0;
                } else {
                    timeout = int(accept_after - now);
                }
            }
            if (poll(sockets.data, count, timeout) < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (sockets.data[0].revents) return true;
            for (size_t i = count; i-- > 2;) {
                if (!sockets.data[i].revents) continue;
                const int fd = sockets.data[i].fd;
                if (!(sockets.data[i].revents & POLLIN) || !dispatch_session(fd)) close(fd);
                sockets.data[i] = sockets.data[--count];
            }
            if (!sockets.data[1].revents) continue;
            if (sockets.data[1].revents != POLLIN) return false;
            const int fd = tunix_service_accept(listener, SOCK_NONBLOCK);
            if (fd < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) {
                    const auto now = milliseconds();
                    if (now < 0) return false;
                    accept_after = now + ::service::control::admission_retry_ns / 1000000;
                    sockets.data[1].fd = -1;
                    continue;
                }
                return false;
            }
            tunix_service_peer peer{};
            socklen_t length = sizeof(peer);
            if (!getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &length) &&
                length == sizeof(peer) && peer.incarnation && peer.image &&
                ((peer.role == TU_ROLE_INIT && peer.flags == TUNIX_SERVICE_PEER_SUPERVISOR) ||
                 (peer.role == TU_ROLE_TERMINAL && peer.flags == TUNIX_SERVICE_PEER_DELEGATED)) &&
                peer.provider == inventory_.header.provider && sockets.reserve(count + 1)) {
                const size_t bytes = sizeof(inventory_.header) +
                    inventory_.header.count * sizeof(tunix_display_connector);
                if (send(fd, &inventory_, bytes, MSG_NOSIGNAL | MSG_DONTWAIT) == ssize_t(bytes)) {
                    sockets.data[count++] = {fd, POLLIN, 0};
                    continue;
                }
            }
            close(fd);
        }
    }
};
}

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "virtio-gpu-drv"))
        return 0;
    if (argc != 3 || strcmp(argv[1], "--service-device") || tunix_service_role() != TU_ROLE_GPU)
        return 77;
    Driver driver;
    const auto instance = strtoull(argv[2], nullptr, 10);
    if (!instance || !driver.start(instance)) {
        dprintf(2, "virtio-gpu: setup failed errno=%d\n", errno);
        return 1;
    } // Kernel grant retirement owns reset and outstanding DMA.
    const int listener = tunix_service_listen(3, "display", SOCK_SEQPACKET | SOCK_NONBLOCK,
                                               UINT32_MAX);
    if (listener < 0 || close(3) || tunix_cap_enter())
        return 1;
    const char ready = 1;
    if (write(5, &ready, sizeof(ready)) != sizeof(ready))
        return 1;
    close(5);
    // Workers can be asleep on client events. Process teardown withdraws
    // all grants before freeing their backing; never destroy the shared
    // queue in this thread while a worker can still return from a wait.
    _exit(driver.serve(listener) ? 0 : 1);
}

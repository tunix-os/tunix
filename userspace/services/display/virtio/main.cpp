// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../../build_version.hpp"
#include "queue.hpp"
#include <tunix/device_regions.h>
#include <tunix/display_desktop.h>
#include "geometry.hpp"
#if TUNIX_SELF_TESTS
#include "render_fixture.hpp"
#include "../../../tests/render_images.hpp"
#endif
#include "render_server.hpp"
#include "resource.hpp"
#include "pool.hpp"
#include <new>
#include "surface_arena.hpp"
#include "presentation.hpp"
#include "topology.hpp"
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
#include <tunix/service.h>
#include <tunix/service_peer.h>
#include <tunix/sync.h>
#include <tunix/capability.h>
#include <sys/ioctl.h>
#include <time.h>
#include <tunix.h>
#include <tunix/device.h>
#include <tunix/virgl.h>
#include <tunix/render_memory.h>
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

#if TUNIX_SELF_TESTS
bool verify_render_leaf(uint64_t provider) {
    tunix_render_layout layout{7, 5, TU_RENDER_SAMPLE | TU_RENDER_TARGET, 0};
    const int owner = ioctl(0, TU_RENDER_CREATE, &layout);
    if (owner < 0)
        return false;
    const int watcher = ioctl(owner, TU_RENDER_WATCH, nullptr);
    if (watcher < 0) {
        close(owner);
        return false;
    }
    unsigned rights = TU_RENDER_SAMPLE;
    const int reader = ioctl(owner, TU_RENDER_DERIVE, &rights);
    close(owner);
    if (reader < 0)
        return false;
    int channel[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel)) {
        close(reader);
        return false;
    }
    char tag = 'r';
    const bool sent = ::service::control::send(channel[0], &tag, 1, reader) == 1;
    close(reader); // Only the queued attachment owns the derived description now.
    ::service::control::Received packet;
    const bool received = sent && ::service::control::receive(channel[1], &tag, 1, packet) == 1 &&
                          tag == 'r' && packet.count == 1;
    close(channel[0]);
    close(channel[1]);
    if (!received)
        return false;
    tunix_render_import request{packet.descriptors[0], 0, {}};
    const bool imported = ioctl(0, TU_RENDER_IMPORT, &request) == 0;
    rights = TU_RENDER_TARGET;
    const bool denied = ioctl(request.fd, TU_RENDER_DERIVE, &rights) == -1 && errno == EPERM;
    pollfd retired{watcher, POLLIN, 0};
    const bool live = poll(&retired, 1, 0) == 0;
    close(packet.take());
    const bool gone = poll(&retired, 1, 100) == 1 && (retired.revents & POLLHUP);
    close(watcher);
    if (!live || !gone)
        return false;
    const auto& info = request.allocation;
    return imported && denied && info.provider == provider && info.grant && info.allocation &&
           info.layout.rights == TU_RENDER_SAMPLE && info.layout.width == layout.width &&
           info.layout.height == layout.height;
}
#endif

class Driver {
    ControlQueue queue_;
    VirglFlights flights_;
    PresentationBurst burst_;
    bool concurrent_{}; ///< Render dispatch thread only. Never a hardware capacity hint.
    QueueNotification notification_;
    volatile uint16_t* doorbell_{};
    int irq_{-1};
    bool pending_{};
    TopologyWatch watch_;
    DisplayInfo reported_{};
    bool read_edid_ = false, extend_seat_ = false;
    size_t usable_bytes_{};
    int command_error_ = EINVAL;
    bool refused_{};
    uint64_t fence_{};
    SurfaceArena arena_;
    SurfaceArena::Extent staging_extent_;
#if TUNIX_SELF_TESTS
    SurfaceArena fixture_arena_;
#endif
    size_t render_scratch_{};
    uint32_t texture_limit_{};
    uint8_t* transfer_page_{};
    uint64_t transfer_iova_{};
    tunix_display_surface render_stage_{};
    virgl_caps_v2 caps_{};
    size_t virgl_caps_bytes_{};
    uint64_t host_bytes_{};
    uint64_t iova_{};
    pthread_mutex_t queue_lock_ = PTHREAD_MUTEX_INITIALIZER;
    // Context IDs 1..3 belong to boot qualification. Each advertised
    // scanout has one private composition context below the client range.
    static constexpr uint32_t first_scanout_context = 4;
    pthread_mutex_t render_lock_ = PTHREAD_MUTEX_INITIALIZER;
    RenderObjects<Driver> render_objects_{*this};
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

    uint64_t inventory_revision_ = 1;
    unsigned seat_output_ = UINT32_MAX;
    tunix_service_peer primary_owner_{};

    // Borrowed only while occupied_ holds the reservation. Retirement clears
    // occupied_ under queue_lock_ before releasing a worker's descriptor.
    struct Owner {
        uint64_t process;
        int fd;
    };

    Owner owners_[sizeof(DisplayInfo::outputs) / sizeof(Scanout)]{};

    Viewer viewers_[sizeof(DisplayInfo::outputs) / sizeof(Scanout)]{};

    static uint64_t command_fence(const Header& cmd) {
        return cmd.fence;
    }

    template <class Command> static uint64_t command_fence(const Command& cmd) {
        return cmd.header.fence;
    }

    enum class Query { normal, first_after_reset };

    // Synchronous setup queries only. The presentation path can batch on
    // ControlQueue independently. Keep one absolute deadline across IRQs.
    template <class Command, class Response>
    bool query(const Command& cmd, uint32_t expected, Response& reply, Query kind = Query::normal) {
        refused_ = false;
        const auto before = queue_.published();
        if (!queue_.submit(cmd, command_fence(cmd), expected, sizeof(reply)))
            return false;
        kick(before);
        return drain(
            1,
            [&](uint64_t, const uint8_t* data, size_t bytes) {
                if (bytes == sizeof(reply))
                    memcpy(&reply, data, bytes);
            },
            false, kind == Query::first_after_reset ? &before : nullptr);
    }

    // The notify address is stable for the entire control queue lifetime.
    // Only this naturally aligned MMIO write can run outside queue_lock_.
    void notify_device() {
        notification_.flush([&] { __atomic_store_n(doorbell_, uint16_t(0), __ATOMIC_RELAXED); });
    }

    void kick(uint16_t before, bool defer = false) {
        if (queue_.needs_kick(before))
            notification_.request();
        if (!defer)
            notify_device();
    }

    // A surfaceless client may flush once and then observe only its shared
    // timeline. Progress must not depend on a seat watching for hotplug or
    // on the next submit. In 2D-only mode all queue users wait synchronously.
    bool standby_irq() const {
        return virgl_caps_bytes_ != 0 || watch_.socket() >= 0;
    }

    // Configuration and controlq use the same routed vector. Only the
    // queue mutex owner may consume it, even if both threads saw POLLIN.
    bool rearm() {
        tunix_device_request r{};
        r.size = sizeof(r);
        r.version = TUNIX_DEVICE_VERSION;
        r.operation =
            watch_.socket() < 0 ? unsigned(TUNIX_DEVICE_REARM_PENDING) : TUNIX_DEVICE_DISPLAY_REARM;
        const int result = ioctl(irq_, TUNIX_DEVICE_IOCTL, &r);
        pending_ = false;
        return result == 0 || (result == 1 && watch_.mark());
    }

    template <class Consumer>
    bool drain(unsigned remaining, Consumer consume, bool routed = false,
               const uint16_t* first_kick = nullptr, unsigned monitors = 0) {
        // Another context, scanout or an arena resize can need the last
        // asynchronous command before we reach the dispatch boundary.
        notify_device();
        // Read the clock only when a completion is missing. A batch already
        // present in the used ring needs neither a time read nor an IRQ ioctl.
        int64_t deadline = -1;
        int64_t backoff = 1;
        while (remaining) {
            const auto result = queue_.collect(consume);
            if (result == ControlQueue::Result::done ||
                (routed && result == ControlQueue::Result::rejected)) {
                --remaining;
                continue;
            }
            if (result == ControlQueue::Result::rejected && remaining == 1) {
                refused_ = true;
                return false;
            }
            if (result != ControlQueue::Result::empty)
                break;
            if (monitors && queue_.monitor_used(tunix_monitor32)) {
                --monitors;
                continue;
            }
            monitors = 0;
            const auto now = milliseconds();
            if (now < 0)
                break;
            if (deadline < 0)
                deadline = now + 3000;
            if (now >= deadline)
                break;
            if (pending_ && !rearm())
                break;
            if (!queue_.arm_interrupts())
                continue;
            // A device can still be retiring the old renderer's host mappings
            // when it sees our first notification after reset. QEMU can then
            // return before fetching the available descriptor. Remind it to
            // look at the same ring, never repost the request or move its
            // deadline. Steady-state commands wait only for the IRQ.
            const auto wake = first_kick && backoff < deadline - now ? now + backoff : deadline;
            pollfd event{irq_, POLLIN, 0};
            auto until = now;
            int ready;
            do {
                ready = poll(&event, 1, int(wake - until));
                if (ready >= 0 || errno != EINTR)
                    break;
                // A signal may have raced IRQ publication. Retry the wait
                // before collecting another response or returning to idle.
                until = milliseconds();
            } while (until >= 0 && until < wake);
            if (!ready || (ready < 0 && errno == EINTR && until >= wake)) {
                if (first_kick && wake < deadline) {
                    kick(*first_kick);
                    backoff *= 2;
                }
                continue; // Final check of the used ring before declaring a timeout.
            }
            if (ready != 1 || event.revents != POLLIN)
                break;
            pending_ = true;
            // The standby dispatcher was not woken for this event. Re-enable
            // delivery even if the next collection completes this batch.
            if (standby_irq() && !rearm())
                break;
        }
        if (!remaining)
            return true;
        queue_.abandon();
        return false;
    }

    // Short control operations often return before an IRQ round trip. Try
    // at most ten libc waits (each programmed for <= 500 ns) for the whole
    // batch. Never spin on a missing wait backend, a draw or a slow device.
    // An IRQ remains the progress mechanism after that one initial window.
    bool finish_control(uint16_t before, unsigned count, bool brief) {
        const bool monitor = brief && tunix_sync_usable_waits();
        if (monitor)
            queue_.suppress_interrupts();
        kick(before);
        const bool ok =
            drain(count, [](uint64_t, const uint8_t*, size_t) {}, false, nullptr, monitor ? 10 : 0);
        if (monitor)
            queue_.arm_interrupts();
        return ok;
    }

public:
    template <class Command>
    bool render_command(Command& cmd, uint32_t type, uint32_t context, bool* rejected = nullptr) {
        QueueLock lock(queue_lock_);
        Header h = request(type, fence());
        h.context = context;
        memcpy(&cmd, &h, sizeof(h));
        refused_ = false;
        const auto before = queue_.published();
        if (!queue_.submit_staged(render_scratch_, &cmd, sizeof(cmd), sizeof(Header),
                                  gpu_reply::ok))
            return false;
        const bool ok = finish_control(before, 1, type == gpu_cmd::create_3d);
        // A timeout or malformed used entry does not retire this descriptor.
        // Leave its staging, backing and IOVA intact for whole-device reset.
        if (!ok && !refused_)
            _exit(1);
        if (rejected)
            *rejected = refused_;
        return ok;
    }

    int render_open(uint32_t id) {
        Context cmd{{}, 6, 0, "client"};
        bool rejected = false;
        if (render_command(cmd, gpu_cmd::create_context, id, &rejected))
            return 0;
        if (!rejected)
            _exit(1);
        return ENOMEM;
    }

    bool render_barrier(uint32_t id) {
        Submit cmd{{}, 4, 0, 0, 0};
        return render_command(cmd, gpu_cmd::submit_3d, id);
    }

    bool render_close(uint32_t id) {
        Header cmd{};
        return render_command(cmd, gpu_cmd::destroy_context, id);
    }

    const virgl_caps_v2& caps() const {
        return caps_;
    }

    uint64_t host_bytes() const {
        return host_bytes_;
    }

private:
    // Like Linux virtgpu_vq, keep context membership acknowledgements
    // separate from renderer fences. First retire actual GPU use. Changes
    // to two distinct contexts can complete in either order, but both must
    // succeed before the new name is published.
    void resource_control(uint32_t type, uint32_t context, uint32_t handle, uint32_t from = 0) {
        QueueLock lock(queue_lock_);
        collect_flights(true);
        auto before = queue_.published();
        unsigned count = 0;
        auto finish = [&] {
            if (!finish_control(before, count, type != gpu_cmd::unmap_blob))
                _exit(1);
            count = 0;
            before = queue_.published();
        };
        auto publish = [&](uint32_t op, uint32_t id) {
            const Resource cmd{{op, 0, 0, id, 0, {}}, handle, 0};
            if (!queue_.submit(cmd, ++fence_, gpu_reply::ok, sizeof(Header)))
                _exit(1);
            ++count;
        };
        if (from) {
            publish(gpu_cmd::detach_resource, from);
            if (from == context || count == queue_.capacity())
                finish();
        }
        publish(type, context);
        finish();
    }

public:
    void render_rebind(uint32_t handle, uint32_t from, uint32_t to) {
        resource_control(gpu_cmd::attach_resource, to, handle, from);
    }

    // Host-only texture names have no attached DMA storage, aliases or
    // reusable handles. Waiting for the unref acknowledgement is sufficient
    // after draining every use. Guest-backed resources keep the fenced path.
    void render_drop_texture(uint32_t handle) {
        resource_control(gpu_cmd::unref, 0, handle);
    }

    void unmap_storage(uint32_t handle) {
        // MAP aliases are already inaccessible to the client. Drain all GPU
        // fences before UNMAP_BLOB. Virtio may suspend this request during a
        // host memory-region grace period. QEMU can resume it only without a
        // renderer fence. The used descriptor and OK response prove retirement.
        resource_control(gpu_cmd::unmap_blob, 0, handle);
    }

    int map_storage(uint32_t handle, uint64_t offset, uint32_t& cache) {
        QueueLock lock(queue_lock_);

        struct {
            Header header;
            uint32_t handle, reserved;
            uint64_t offset;
        } map{request(gpu_cmd::map_blob, fence()), handle, 0, offset};

        struct {
            Header header;
            uint32_t cache, padding;
        } info{};

        if (!query(map, gpu_reply::map_info, info)) {
            if (refused_)
                return ENOMEM;
            _exit(1);
        }
        cache = info.cache & 15; // VIRTIO_GPU_MAP_CACHE_MASK
        return 0;
    }

    int render_image(const tunix_virgl_image& layout, uint32_t& handle, uint32_t storage = 0) {
        if (layout.target == 2 && (layout.width > texture_limit_ || layout.height > texture_limit_))
            return EINVAL;
        {
            QueueLock lock(queue_lock_);
            handle = arena_.issue_resource();
        }
        if (!handle)
            return EOVERFLOW;

        if (storage)
            return VirglStorage::create(*this, storage, handle, layout);

        struct Texture {
            Header header;
            uint32_t id, target, format, bind, width, height, depth, layers;
            uint32_t last_level, samples, flags, padding;
        } cmd{{},
              handle,
              layout.target,
              layout.format,
              layout.bind,
              layout.width,
              layout.height,
              layout.depth,
              layout.layers,
              layout.last_level,
              layout.samples,
              layout.flags,
              0};

        bool rejected = false;
        if (render_command(cmd, gpu_cmd::create_3d, 0, &rejected))
            return 0;
        if (!rejected)
            _exit(1);
        return ENOMEM;
    }

    int render_texture(const tunix_render_layout& layout, uint32_t& handle,
                       uint32_t format = VIRGL_FORMAT_B8G8R8A8_UNORM) {
        return render_image({plane, format, VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW,
                             layout.width, layout.height, 1, 1, 0, 0, 0},
                            handle);
    }

    /** Grow one private DMA staging mapping on demand. Reuse it for an
     * entire renderer grant. Scanout surfaces and staging share an arena. */
    int reserve_render_stage(size_t bytes) {
        if (bytes <= render_stage_.bytes)
            return 0;
        size_t rounded = tunix::virtio::align(bytes, 4096);
        if (!rounded)
            return EOVERFLOW;
        if (render_stage_.bytes) {
            tunix_display_surface release{
                1, sizeof(release), TU_RENDER_RELEASE_PRIVATE, -1, render_stage_.offset, 0, 0, 0};
            if (ioctl(0, TU_RENDER_WINDOW_IOCTL, &release) || !arena_.release(staging_extent_))
                _exit(1);
            render_stage_ = {};
        }
        if (!arena_.reserve_bytes(rounded, staging_extent_))
            return ENOMEM;
        tunix_display_surface allocation{1,
                                         sizeof(allocation),
                                         TU_RENDER_PRIVATE,
                                         -1,
                                         staging_extent_.offset,
                                         rounded,
                                         0,
                                         0};
        if (ioctl(0, TU_RENDER_WINDOW_IOCTL, &allocation)) {
            arena_.release(staging_extent_);
            return errno;
        }
        render_stage_ = allocation;
        return 0;
    }

    unsigned render_caps(void* mapping, size_t bytes) const {
        if (!virgl_caps_bytes_ || bytes < virgl_caps_bytes_)
            return 0;
        memcpy(mapping, &caps_, virgl_caps_bytes_);
        return virgl_caps_bytes_;
    }

private:
    // Only async VirGL descriptors use the extra arena while flights are
    // outstanding. Synchronous control and scanout commands acquire it back
    // through fence(), before touching staging or publishing descriptors.
    template <class Waiting> void collect_until(Waiting waiting, bool defer_irq = false) {
        if (!flights_.pending())
            return;
        auto record = [&](uint64_t id, const uint8_t* data, size_t) {
            Header reply;
            memcpy(&reply, data, sizeof(reply));
            if (!flights_.complete(id, reply.type != gpu_reply::ok, [](uint64_t* word) {
                    futex(reinterpret_cast<uint32_t*>(word), TU_FUTEX_WAKE, INT32_MAX, nullptr);
                }))
                _exit(1);
        };
        // Wait only for the requested prefix. A different client may have
        // filled the rest of the queue since this fence was issued. Consume
        // any additional ready replies and re-arm before relinquishing it.
        while (flights_.pending() && waiting())
            if (!drain(1, record, true))
                _exit(1);
        while (flights_.pending()) {
            const auto result = queue_.collect(record);
            if (result == ControlQueue::Result::uncertain)
                _exit(1);
            if (result == ControlQueue::Result::empty && (defer_irq || queue_.arm_interrupts()))
                return;
        }
        if (!queue_.staging_extent(nullptr, 0, 0))
            _exit(1);
    }

    void collect_flights(bool block, bool defer_irq = false) {
        collect_until([block] { return block; }, defer_irq);
    }

    static uint64_t monotonic_ns() {
        timespec now{};
        if (clock_gettime(CLOCK_MONOTONIC, &now))
            return UINT64_MAX;
        return uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
    }

public:
    // No registry lock. This is the same arm-and-recheck used by the IRQ
    // worker. An unfinished tail gets a real interrupt after the deadline.
    void dispatch_batch(unsigned count) {
        concurrent_ = count > 1;
    }

    uint64_t render_deadline() {
        // Every ready batch ends here, before sleeping or fetching more.
        // Acknowledging queue acceptance did not signal device retirement.
        notify_device();
        return burst_.deadline(monotonic_ns, [&] {
            QueueLock lock(queue_lock_);
            collect_flights(false);
        });
    }

    int render_wait(RenderTimeline& client, uint64_t sequence, bool block) {
        QueueLock lock(queue_lock_);
        if (!client.status || !sequence || sequence > client.submitted)
            return EINVAL;
        if (client.retired < sequence)
            collect_until([&] { return block && client.retired < sequence; });
        if (client.lost)
            return EIO;
        return client.retired < sequence ? EAGAIN : 0;
    }

    void retire_stream(RenderTimeline& client) {
        QueueLock lock(queue_lock_);
        if (client.submitted != client.retired)
            collect_until([&] { return client.submitted != client.retired; });
    }

private:
    struct Submission {
        Header header;
        uint32_t bytes, padding;
    };

    // Commands and direct transfers share one retirement order. Prepare
    // owns the private slot until it calls publish. Failed validation consumes
    // neither a GPU fence number nor arena space.
    template <class Prepare>
    int enqueue(RenderTimeline& timeline, uint64_t sequence, size_t span, Prepare prepare,
                bool synchronous = false, SnapshotReceipt* snapshot = nullptr) {
        const auto stride = tunix::virtio::align(span + sizeof(Header), alignof(Submission));
        QueueLock queue(queue_lock_);
        if (!flights_.prepare(queue_.capacity()))
            return ENOMEM;
        collect_until([&] { return flights_.full(); });
        size_t offset;
        if (!flights_.reserve(render_stage_.bytes, stride, offset)) {
            // Grow only when concurrent submits demonstrate pressure. The
            // queue cannot consume more than one maximum-size slice per slot.
            const size_t limit =
                queue_.capacity() *
                tunix::virtio::align(sizeof(Submission) + TU_RENDER_VIRGL_COMMAND_BYTES +
                                         sizeof(Header),
                                     alignof(Submission));
            size_t target = render_stage_.bytes * 2;
            if (target > limit)
                target = limit;
            collect_flights(true);
            if (target < stride)
                target = stride;
            if (reserve_render_stage(target)) {
                if (auto error = reserve_render_stage(stride))
                    return error;
            }
            offset = 0;
        }
        if (timeline.lost)
            return EIO;
        auto* memory = reinterpret_cast<uint8_t*>(render_stage_.address);
        auto* slot = memory + offset;
        return prepare(slot, [&](uint32_t operation, uint32_t context) {
            const uint64_t id = ++fence_;
            auto header = request(operation, id);
            header.context = context;
            memcpy(slot, &header, sizeof(header));
            if (!flights_.pending() &&
                !queue_.staging_extent(memory, iova_ + render_stage_.offset, render_stage_.bytes))
                _exit(1);
            const auto before = queue_.published();
            // Suppress only notifications for work we are about to harvest.
            // A blocking queue user always arms and rechecks before sleeping.
            const bool block =
                synchronous || !timeline.status || operation == gpu_cmd::transfer_from_host_3d;
            const bool defer = snapshot && !block && burst_.begin(monotonic_ns());
            if (defer)
                queue_.suppress_interrupts();
            if (!queue_.submit_staged(offset, slot, span, sizeof(Header), gpu_reply::ok) ||
                !flights_.publish(id, timeline, sequence, offset + stride, snapshot))
                _exit(1);
            // Do not hold the registry and queue mutexes across the MMIO
            // exit for a burst. No timer or wait for another request.
            kick(before, defer && concurrent_);
            // A direct read joins the issuing context's draw stream. Its
            // fence covers the draw as well as the DMA into the pixel window.
            // It is the last flight under this lock, so retire through it
            // before replying without a separate pre-submit drain.
            collect_flights(block, defer);
            burst_.scanned(defer && flights_.pending());
            return timeline.lost ? EIO : 0;
        });
    }

public:
    /** Assemble into private queue space. Validation and state accounting
     * finish before publish, including for a submission with a snapshot. */
    template <class Prepare>
    int render_virgl(uint32_t context, RenderTimeline& timeline, uint64_t sequence, uint32_t bytes,
                     Prepare prepare, SnapshotReceipt* snapshot, bool synchronous) {
        static_assert(offsetof(BlitSubmission, opcode) == sizeof(Submission));
        static_assert(sizeof(BlitSubmission) - sizeof(Submission) == TU_VIRGL_SNAPSHOT_BYTES);
        return enqueue(
            timeline, sequence, sizeof(Submission) + bytes,
            [&](uint8_t* slot, auto publish) {
                auto* batch = reinterpret_cast<Submission*>(slot);
                *batch = {{}, bytes, 0};
                return prepare(slot + sizeof(Submission),
                               [&] { return publish(gpu_cmd::submit_3d, context); });
            },
            synchronous, snapshot);
    }

    void render_resource(uint32_t type, uint32_t context, uint32_t handle) {
        if (type == gpu_cmd::attach_resource || type == gpu_cmd::detach_resource)
            return resource_control(type, context, handle);
        Resource cmd{{}, handle, 0};
        if (!render_command(cmd, type, context))
            _exit(1);
    }

    bool render_clear(uint32_t context, uint32_t handle, const tunix_render_layout& layout,
                      uint32_t bgra = 0, unsigned level = 0, unsigned slices = 1) {
        // Clear the complete allocation before publishing its first leaf.
        struct Clear {
            Header header;
            uint32_t bytes, padding, cmd, resource, level, x, y, z, w, h, d, color[4];
        } clear{{},    52, 0, (12u << 16) | 47u, handle,        level,
                0,     0,  0, layout.width,      layout.height, slices,
                {bgra}};

        return render_command(clear, gpu_cmd::submit_3d, context);
    }

    void render_transfer(uint32_t context, uint32_t handle, tunix_render_rect rect, void* bytes,
                         size_t size, bool upload) {
        // Only the render owner uses this DMA page. Never attach client RAM.
        // Clear it before readback so a short host write cannot expose another client.
        if (upload)
            memcpy(transfer_page_, bytes, size);
        else
            memset(transfer_page_, 0, size);
        Attach attach{{}, handle, 1, transfer_iova_, 4096, 0};
        Transfer3D transfer{{}, rect.x, rect.y, 0, rect.width,     rect.height,
                            1,  0,      handle, 0, rect.width * 4, 0};
        if (!render_command(attach, gpu_cmd::attach_backing, 0) ||
            !render_command(transfer,
                            upload ? gpu_cmd::transfer_to_host_3d : gpu_cmd::transfer_from_host_3d,
                            context))
            _exit(1);
        render_resource(gpu_cmd::detach_backing, 0, handle);
        if (!upload)
            memcpy(bytes, transfer_page_, size);
    }

    /** Consecutive uploads can share an attachment and be in flight together.
     * DETACH_BACKING drains those fences and waits for the device reply before
     * resize, reassignment or client teardown can release the old pages. */
    void detach_transfer(VirglState::TransferLane& lane, uint32_t handle = 0) {
        lane.bindings.release(
            handle, [&](uint32_t id) { render_resource(gpu_cmd::detach_backing, 0, id); });
    }

    bool copy_transfers() const {
        return caps_.capability_bits & VIRGL_CAP_COPY_TRANSFER;
    }

    int resize_transfer(VirglState::TransferLane& lane, uint32_t context, int peer, uint64_t size,
                        void* reply, uint64_t upload_bytes = 0) {
        // ATTACH_BACKING describes this contiguous IOVA with one u32 length.
        if (size > UINT32_MAX || size % 4096 || upload_bytes > size || upload_bytes % 4096)
            return EINVAL;
        if (upload_bytes && !copy_transfers())
            return ENOTSUP;
        auto& extent = lane.extent;
        if (lane.identity) {
            if (lane.staging) {
                // The DMA grant remains mapped and charged through the last
                // copy, including on replacement and abrupt client exit.
                render_resource(gpu_cmd::detach_backing, 0, lane.staging);
                render_resource(gpu_cmd::detach_resource, context, lane.staging);
                render_resource(gpu_cmd::unref, 0, lane.staging);
                lane.staging = lane.upload_bytes = 0;
            }
            detach_transfer(lane);
            tunix_display_surface drop{
                1, sizeof(drop), TU_RENDER_RELEASE_TRANSFER, -1, 0, 0, lane.identity, 0};
            if (ioctl(0, TU_RENDER_WINDOW_IOCTL, &drop))
                _exit(1);
            QueueLock lock(queue_lock_);
            if (!arena_.release(extent))
                _exit(1);
            lane.identity = 0;
        }
        if (!size)
            return 0;
        {
            QueueLock lock(queue_lock_);
            if (!arena_.reserve_bytes(size, extent))
                return ENOMEM;
        }
        uint32_t staging{};
        if (upload_bytes) {
            // STAGING uses the attached guest pages as its only storage.
            // Readback still needs a backing on the source resource, even on
            // hosts advertising bidirectional copies. Keep its pages disjoint.
            const tunix_virgl_image layout{buffer,
                                           VIRGL_FORMAT_R8_UNORM,
                                           VIRGL_BIND_STAGING,
                                           uint32_t(upload_bytes),
                                           1,
                                           1,
                                           1,
                                           0,
                                           0,
                                           0};
            if (int error = render_image(layout, staging)) {
                QueueLock lock(queue_lock_);
                if (!arena_.release(extent))
                    _exit(1);
                return error;
            }
        }
        tunix_display_surface offer{
            1, sizeof(offer), TU_RENDER_WINDOW_TRANSFER, peer, extent.offset, size, 0, 0};
        if (ioctl(0, TU_RENDER_WINDOW_IOCTL, &offer)) {
            const int error = errno;
            if (staging)
                render_resource(gpu_cmd::unref, 0, staging);
            QueueLock lock(queue_lock_);
            if (!arena_.release(extent))
                _exit(1);
            return error;
        }
        if (staging) {
            render_resource(gpu_cmd::attach_resource, context, staging);
            Attach attach{{}, staging, 1, iova_ + extent.offset, uint32_t(upload_bytes), 0};
            if (!render_command(attach, gpu_cmd::attach_backing, 0))
                _exit(1);
            lane.staging = staging;
            lane.upload_bytes = upload_bytes;
        }
        lane.identity = offer.identity;
        memcpy(reply, &lane.identity, sizeof(lane.identity));
        return 0;
    }

    int virgl_transfer(uint32_t context, uint32_t handle, const tunix_virgl_box& box, void* bytes,
                       size_t size, bool upload, VirglState* stream = nullptr, bool retain = false,
                       uint64_t sequence = 0) {
        auto* direct = stream ? &stream->transfer : nullptr;
        const auto& rect = box.rect;
        void* dma;
        uint64_t iova;
        uint32_t extent;
        if (direct) {
            // The caller already validated offset + length. This mapping
            // contains only this client's data and cannot supply commands.
            dma = nullptr;
            iova = iova_ + direct->extent.offset;
            extent = direct->extent.bytes;
        } else {
            QueueLock lock(queue_lock_);
            collect_flights(true);
            if (auto error = reserve_render_stage(size))
                return error;
            dma = reinterpret_cast<void*>(render_stage_.address);
            extent = render_stage_.bytes;
            iova = iova_ + render_stage_.offset;
        }
        if (!direct) {
            if (upload && bytes)
                memcpy(dma, bytes, size);
            else
                memset(dma, 0, size);
        }
        auto attach = [&](uint32_t id, uint32_t start, uint32_t length) {
            Attach cmd{{}, id, 1, iova + start, length, 0};
            if (!render_command(cmd, gpu_cmd::attach_backing, 0))
                _exit(1);
        };
        uint32_t offset = 0;
        if (direct)
            offset = direct->bindings.bind(
                handle, upload, extent, box.offset, size, attach,
                [&](uint32_t id) { render_resource(gpu_cmd::detach_backing, 0, id); });
        else
            attach(handle, 0, tunix::virtio::align(size, 4096));
        Transfer3D transfer{{}, rect.x, rect.y, box.z,     rect.width, rect.height,
                            1,  offset, handle, box.level, box.stride, 0};
        const auto operation =
            upload ? gpu_cmd::transfer_to_host_3d : gpu_cmd::transfer_from_host_3d;
        if (sequence) {
            const int error = enqueue(stream->timeline, sequence, sizeof(transfer),
                                      [&](uint8_t* slot, auto publish) {
                                          memcpy(slot, &transfer, sizeof(transfer));
                                          return publish(operation, context);
                                      });
            if (error || !retain)
                detach_transfer(*direct, handle);
            return error;
        }
        const bool completed = render_command(transfer, operation, context);
        if (!direct)
            render_resource(gpu_cmd::detach_backing, 0, handle);
        else if (!completed || !retain)
            detach_transfer(*direct, handle);
        if (!completed)
            return EIO;
        if (!upload && !direct)
            memcpy(bytes, dma, size);
        return 0;
    }

    bool render_blit(uint32_t context, BlitSubmission& cmd) {
        return render_command(cmd, gpu_cmd::submit_3d, context);
    }

    /** Sample the private receipt under the queue lock. The registry pins
     * the texture across this call. A producer may elect to wait on its
     * own stream outside dispatch. A new consumer always acquires here. */
    SnapshotResult acquire_snapshot(SnapshotReceipt& receipt, bool block) {
        QueueLock lock(queue_lock_);
        auto& result = receipt.state;
        if (result == SnapshotResult::pending)
            collect_until([&] { return block && result == SnapshotResult::pending; });
        if (block && result == SnapshotResult::pending)
            _exit(1);
        return result;
    }

    // One renderer submit and one fence cover every translated blit in the
    // slice. The private command page sets the advertised per-submit limit.
    static constexpr size_t batch_words = (4096 - sizeof(Header) * 2 - 8) / sizeof(uint32_t);
    static constexpr size_t blit_words =
        (sizeof(BlitSubmission) - offsetof(BlitSubmission, opcode)) / 4;
    static constexpr unsigned batch_limit = batch_words / blit_words;

    template <class Translate>
    int render_batch(uint32_t context, unsigned count, Translate translate) {
        struct Batch {
            Header header;
            uint32_t bytes, padding, words[batch_words];
        } batch{};

        if (!count || count > batch_limit)
            return EINVAL;
        for (unsigned i = 0; i < count; ++i) {
            BlitSubmission cmd{};
            if (!translate(i, cmd))
                return EINVAL;
            memcpy(batch.words + i * blit_words, &cmd.opcode, blit_words * 4);
        }
        QueueLock lock(queue_lock_);
        batch.bytes = count * blit_words * 4;
        batch.header = request(gpu_cmd::submit_3d, fence());
        batch.header.context = context;
        const auto before = queue_.published();
        if (!queue_.submit_staged(render_scratch_, &batch, offsetof(Batch, words) + batch.bytes,
                                  sizeof(Header), gpu_reply::ok))
            return ENOMEM;
        kick(before);
        if (!drain(1, [](uint64_t, const uint8_t*, size_t) {}))
            _exit(1);
        return 0;
    }

    int render_listener_ = -1;

    bool start_render_listener() {
        if (!render_scratch_)
            return true;
        render_listener_ =
            tunix_service_listen(3, "render", SOCK_SEQPACKET | SOCK_NONBLOCK, UINT32_MAX);
        if (render_listener_ < 0)
            return false;
        pthread_t worker;
        const auto run = [](void* opaque) -> void* {
            auto& self = *static_cast<Driver*>(opaque);
            VirglBackend<Driver> backend{self, self.render_objects_, self.render_lock_};
            tunix::render::serve(backend, 0, self.render_listener_,
                                 self.inventory_.header.provider,
                                 first_scanout_context + self.inventory_.header.count - 1);
            _exit(1); // Uncertain hardware outcome requires whole-grant retirement.
        };
        return !pthread_create(&worker, nullptr, run, this) && !pthread_detach(worker);
    }

    bool definite_refusal() const {
        return refused_;
    }

    int command_error() const {
        return command_error_;
    }

    // A batch contains independent transfers. Fence every transfer before
    // flushing the output; a virtio backend may complete them out of order.
    template <class Command, class Encode> bool batch(size_t count, Encode encode) {
        while (count) {
            const auto before = queue_.published();
            unsigned submitted = 0;
            while (submitted < count && submitted < queue_.capacity()) {
                Command cmd;
                if (!encode(cmd, fence()) ||
                    !queue_.submit(cmd, cmd.header.fence, gpu_reply::ok, sizeof(Header))) {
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

    uint64_t fence() {
        collect_flights(true);
        return ++fence_;
    }

    template <class Command> bool execute(const Command& cmd) {
        Header reply{};
        const auto completed =
            query(cmd, gpu_reply::ok, reply) && ok(reply, sizeof(reply), command_fence(cmd));
        command_error_ = reply.type == gpu_reply::out_of_memory ? ENOMEM : EINVAL;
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
        if (!front.prepare(*this, {1, 65, 64}, initial.resource, grant.argument + initial.offset,
                           initial.pixel_bytes) ||
            !front.present(*this, output, {0, 0, 65, 64}, true))
            return false;
        pixels[65 * 64 - 1] = 0x00ff33aa;
        const tunix::display::Damage edges[]{{64, 63, 1, 1}, {0, 0, 1, 1}};
        if (!front.refresh(*this, edges, 2))
            return false;
        pixels = reinterpret_cast<uint32_t*>(grant.mapping[1] + replacement_extent_.offset);
        for (unsigned y = 0; y < 48; ++y)
            for (unsigned x = 0; x < 80; ++x)
                pixels[y * 80 + x] = (x << 16) | (y << 8) | 0xab;
        replacement_pixels_ = reinterpret_cast<uint8_t*>(pixels);
        return replacement_.prepare(*this, {2, 80, 48}, replacement_extent_.resource,
                                    grant.argument + replacement_extent_.offset,
                                    replacement_extent_.pixel_bytes) &&
               replacement_.present(*this, output, {0, 0, 80, 48}, true) && front.retire(*this) &&
               fixture_arena_.release(initial);
    }
#endif

    // GET_DISPLAY_INFO describes the viewer, whereas the v1 inventory
    // describes drawable fronts. Do not undo a text VT modeset on a
    // redundant notification, or lose the console when the viewer leaves.
    bool describe(unsigned i, const Scanout& request, tunix_display_connector& connector,
                  Viewer& viewer) {
        Edid data{};
        size_t length = 0;
        if (read_edid_) {
            if (!query(get_edid(i, ++fence_), gpu_reply::edid, data))
                return false;
            length = edid_bytes(data, sizeof(data), fence_);
        }
        if (!viewer.prepare(request.width, request.height, data.data, length, usable_bytes_ / 4,
                            texture_limit_))
            return false;
        const unsigned software =
            TUNIX_TEST_RETAIN_FRONT
                ? 0u
                : TU_DISPLAY_LINEAR_AVAILABLE | TU_DISPLAY_PITCH_AVAILABLE | TU_DISPLAY_CUSTOM_SIZE;
        connector = {1u | TU_DISPLAY_POLICY_SELECT | TU_DISPLAY_POOL_AVAILABLE | software |
                         TU_DISPLAY_HAS_METADATA,
                     request.width, request.height, static_cast<uint32_t>(length)};
        return true;
    }

    bool refresh_outputs() {
        DisplayInfo next{};
        const auto count = inventory_.header.count;
        if (!query(get_display_info(++fence_), gpu_reply::display_info, next) ||
            !valid_display_info(next, sizeof(next), count, fence_))
            return false;
        auto proposed = inventory_;
        decltype(viewers_) updated;
        bool changed = false;
        for (unsigned i = 0; i < count; ++i) {
            const auto& old = reported_.outputs[i];
            const auto& out = next.outputs[i];
            if (old.enabled == out.enabled && old.width == out.width && old.height == out.height)
                continue;
            auto& connector = proposed.connectors[i];
            if (!out.enabled) {
                if (!(connector.enabled & 1))
                    continue;
                connector.enabled |= TU_DISPLAY_DETACHED;
            } else {
                // Untrusted UI suggestions are neither a hardware maximum
                // nor permission to overrun a texture or the DMA aperture.
                if (out.width > INT32_MAX / 4 || out.height > INT32_MAX ||
                    uint64_t(out.width) * out.height > usable_bytes_ / 4 ||
                    (texture_limit_ &&
                     (out.width > texture_limit_ || out.height > texture_limit_))) {
                    dprintf(2, "virtio-gpu: ignoring unrepresentable scanout=%u size=%ux%u\n", i,
                            out.width, out.height);
                    continue;
                }
                if (!describe(i, out, connector, updated[i]))
                    return false;
                if (i == seat_output_)
                    connector.enabled |= TU_DISPLAY_SEAT_OUTPUT;
                else if (extend_seat_)
                    connector.enabled |= TU_DISPLAY_SEAT_MEMBER;
            }
            changed = true;
        }
        if (changed) {
            if (inventory_revision_ == UINT64_MAX)
                return false;
            // The header is immutable and read lock-free by render admission.
            memcpy(inventory_.connectors, proposed.connectors, sizeof(inventory_.connectors));
            for (unsigned i = 0; i < count; ++i)
                if (updated[i].prepared())
                    viewers_[i].adopt(updated[i]);
            ++inventory_revision_;
        }
        reported_ = next;
        return true;
    }

    bool start(uint64_t instance) {
        tunix_device_request grant, r;
        if (!operation(0, TUNIX_DEVICE_PREPARE, grant) || !operation(0, TUNIX_DEVICE_ACTIVATE, r) ||
            !operation(0, TUNIX_DEVICE_GPU_INFO, r))
            return false;
        tunix_device_request notify{};
        if (!operation(0, TUNIX_DEVICE_REGION_INFO, notify) || !notify.sequence ||
            !notify.mapping[0] || !(notify.flags & 1) || r.sequence > notify.bytes ||
            notify.bytes - r.sequence < sizeof(uint16_t))
            return false;
        if (r.argument > UINT16_MAX || (r.sequence & 1) || !r.bytes || r.bytes > 16 ||
            (r.flags & ~1u))
            return false;
        iova_ = grant.argument;
        irq_ = grant.descriptors[0];
        doorbell_ = reinterpret_cast<volatile uint16_t*>(notify.mapping[0] + r.sequence);
        const unsigned depth = r.argument;
        const unsigned outputs = r.bytes;
        read_edid_ = r.flags & 1;
        const auto private_bytes = tunix::virtio_gpu::private_bytes(depth, r.mapping[1] != 0);
        inventory_.header = {1, outputs, instance};
        const uint32_t capsets = r.mapping[1];
#if TUNIX_SELF_TESTS
        if (!fixture_arena_.initialize(private_bytes, grant.bytes, &arena_))
            return false;
#endif
        usable_bytes_ = r.mapping[0] - grant.bytes;
        if (!arena_.initialize(grant.bytes, r.mapping[0]) ||
            !queue_.initialize(
                reinterpret_cast<void*>(grant.mapping[1]), grant.argument, grant.bytes, depth,
                private_bytes - (r.mapping[1] ? 4096 : 0) - ControlQueue::arena_bytes(depth)) ||
            !operation(0, TUNIX_DEVICE_START_IO, r))
            return false;
        DisplayInfo info;
        if (!query(get_display_info(++fence_), gpu_reply::display_info, info,
                   Query::first_after_reset) ||
            !valid_display_info(info, sizeof(info), outputs, fence_))
            return false;
        reported_ = info;
        bool virgl = false;
        for (uint32_t i = 0; i < capsets; ++i) {
            const GetCapsetInfo cmd{request(gpu_cmd::get_capset_info, ++fence_), i, 0};
            CapsetInfo cap{};
            if (!query(cmd, gpu_reply::capset_info, cap) || !cap.id || !cap.bytes)
                return false;

            struct {
                Header header;
                uint32_t id, version;
            } get{request(gpu_cmd::get_capset, ++fence_), cap.id, cap.version};

            if (cap.bytes > UINT32_MAX - sizeof(Header))
                return false;
            // Reserve precisely the rounded request/reply extent during exclusive startup.
            // On an uncertain completion, outer grant retirement owns the mapping.
            tunix_display_surface storage{
                1,
                sizeof(storage),
                TU_RENDER_PRIVATE,
                -1,
                grant.bytes,
                tunix::virtio::align(sizeof(get) + sizeof(Header) + cap.bytes, 4096),
                0,
                0};
            if (ioctl(0, TU_RENDER_WINDOW_IOCTL, &storage) ||
                !queue_.staging_extent(reinterpret_cast<void*>(storage.address),
                                       grant.argument + storage.offset, storage.bytes))
                return false;
            auto before = queue_.published();
            if (!queue_.submit_staged(0, &get, sizeof(get), sizeof(Header) + cap.bytes,
                                      gpu_reply::capset))
                return false;
            kick(before);
            bool populated = false;
            if (!drain(1,
                       [&](uint64_t, const uint8_t* data, size_t bytes) {
                           // virgl_caps_v2 appends fields to a stable wire prefix.
                           // Require the format as both sampler and target and an
                           // actual clear implementation before exposing new storage.
                           constexpr auto required =
                               offsetof(virgl_caps_v2, max_texture_2d_size) + 4;
                           const size_t payload = bytes - sizeof(Header);
                           if (cap.id == 2 && cap.version >= 2 && payload >= required &&
                               !virgl_caps_bytes_) {
                               virgl_caps_v2 candidate{};
                               const auto known =
                                   payload < sizeof(candidate) ? payload : sizeof(candidate);
                               memcpy(&candidate, data + sizeof(Header), known);
                               if (supported(candidate.v1.sampler, VIRGL_FORMAT_B8G8R8A8_UNORM) &&
                                   supported(candidate.v1.render, VIRGL_FORMAT_B8G8R8A8_UNORM) &&
                                   (candidate.capability_bits & VIRGL_CAP_CLEAR_TEXTURE) &&
                                   candidate.max_texture_2d_size) {
                                   texture_limit_ = candidate.max_texture_2d_size;
                                   virgl_caps_bytes_ = known;
                                   caps_ = candidate;
                               }
                           }
                           for (size_t j = sizeof(Header); j < bytes; ++j)
                               populated |= data[j] != 0;
                       }) ||
                ((cap.id == 1 || cap.id == 2) && !populated))
                return false;
            tunix_display_surface release{
                1, sizeof(release), TU_RENDER_RELEASE_PRIVATE, -1, storage.offset, 0, 0, 0};
            if (!queue_.staging_extent(nullptr, 0, 0) ||
                ioctl(0, TU_RENDER_WINDOW_IOCTL, &release))
                return false;
            virgl = texture_limit_ != 0;
            dprintf(2, "virtio-gpu: capset=%u version=%u bytes=%u\n", cap.id, cap.version,
                    cap.bytes);
        }
        if (virgl) {
            tunix_display_surface window{1, sizeof(window), TU_RENDER_WINDOW_INFO, -1, 0, 0, 0, 0};
            if ((caps_.capability_bits & VIRGL_CAP_ARB_BUFFER_STORAGE) &&
                caps_.host_feature_check_version >= 4 &&
                !ioctl(0, TU_RENDER_WINDOW_IOCTL, &window)) {
                host_bytes_ = window.bytes;
                dprintf(2, "virtio-gpu: negotiated host-visible memory %llu bytes\n",
                        (unsigned long long)host_bytes_);
            }
            render_scratch_ = ControlQueue::arena_bytes(depth);
            transfer_page_ = reinterpret_cast<uint8_t*>(grant.mapping[1]) + private_bytes - 4096;
            transfer_iova_ = grant.argument + private_bytes - 4096;
        }
#if TUNIX_SELF_TESTS
        if (virgl) {
            if (!verify_render_leaf(instance) || !tunix::test::render_images(0, instance))
                return false;
            auto send = [&](const auto& cmd) {
                const auto before = queue_.published();
                if (!queue_.submit_staged(ControlQueue::arena_bytes(depth), &cmd, sizeof(cmd),
                                          sizeof(Header), gpu_reply::ok))
                    return false;
                kick(before);
                return drain(1, [](uint64_t, const uint8_t*, size_t) {});
            };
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
            if (!describe(i, info.outputs[i], inventory_.connectors[i], viewers_[i]))
                return false;
            dprintf(2, "virtio-gpu: scanout=%u size=%ux%u EDID=%u bytes\n", i,
                    info.outputs[i].width, info.outputs[i].height,
                    inventory_.connectors[i].edid_bytes);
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
            tunix_display_surface denied{
                1, sizeof(denied), TU_DISPLAY_OFFER, fd, transfer_page, 4096, 0, 0};
            if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &denied) != -1 || errno != EINVAL)
                return false;
        }
        tunix_display_surface surface{1,
                                      sizeof(surface),
                                      TU_DISPLAY_OFFER,
                                      fd,
                                      replacement_extent_.offset,
                                      replacement_extent_.bytes,
                                      0,
                                      0};
        auto forbidden = surface;
        forbidden.offset = 0;
        if (!ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &forbidden) || errno != EINVAL)
            return false;
        if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &surface))
            return false;
        auto overlap = surface;
        overlap.identity = 0;
        if (!ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &overlap) || errno != EBUSY)
            return false;
        const int object = tunix_shm_create(extent, O_CLOEXEC);
        if (object < 0)
            return false;
        auto* mapping =
            static_cast<uint8_t*>(mmap(nullptr, extent, PROT_READ, MAP_SHARED, object, 0));
        const uint64_t incarnation = inventory_.header.provider;
        const bool offered =
            mapping != MAP_FAILED &&
            !tunix_fd_rights_limit(object, TU_RIGHT_MAP_READ | TU_RIGHT_MAP_WRITE |
                                               TU_RIGHT_TRANSFER | TU_RIGHT_STAT) &&
            service::control::send(fd, &surface.identity, sizeof(surface.identity), object) ==
                sizeof(surface.identity);
        close(object);
        if (!offered) {
            if (mapping != MAP_FAILED)
                munmap(mapping, extent);
            return false;
        }
        // Qualify same-incarnation withdrawal before starting either event
        // endpoint. The old renderer must already be inert on return.
        uint64_t mapped{};
        pollfd notice{fd, POLLIN, 0};
        tunix_display_surface withdraw{
            1, sizeof(withdraw), TU_DISPLAY_WITHDRAW, -1, 0, 0, surface.identity, 0};
        if (poll(&notice, 1, 3000) != 1 ||
            recv(fd, &mapped, sizeof(mapped), MSG_TRUNC) != sizeof(mapped) ||
            mapped != surface.identity || ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &withdraw))
            return false;
        surface.identity = 0;
        if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &surface) ||
            send(fd, &surface.identity, sizeof(surface.identity), MSG_NOSIGNAL) !=
                sizeof(surface.identity))
            return false;
        const int feedback = tunix_shm_create(4096, O_CLOEXEC);
        auto* ack = feedback < 0
                        ? MAP_FAILED
                        : mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, feedback, 0);
        const bool linked = ack != MAP_FAILED &&
                            !tunix_fd_rights_limit(feedback, TU_RIGHT_MAP_READ | TU_RIGHT_TRANSFER |
                                                                 TU_RIGHT_STAT) &&
                            service::control::send(fd, &incarnation, sizeof(incarnation),
                                                   feedback) == sizeof(incarnation);
        if (feedback >= 0)
            close(feedback);
        if (!linked) {
            if (ack != MAP_FAILED)
                munmap(ack, 4096);
            munmap(mapping, extent);
            return false;
        }
        LaneEvent event;
        event.bind(static_cast<tunix::service::DirectionalState*>(ack),
                   reinterpret_cast<const tunix::service::DirectionalState*>(mapping));
        Mode mode{2, 80, 48};
        Output output;
        Lease renderer(output, render), lane(output, present);

        const auto& slot = *reinterpret_cast<const PresentationSlot*>(
            replacement_pixels_ + replacement_extent_.command_offset);
        const auto* wire = reinterpret_cast<const Damage*>(&slot + 1);
        constexpr size_t capacity = (control_bytes - sizeof(PresentationSlot)) / sizeof(Damage);
        Damage scratch[capacity];
        LinearPixels pixels{replacement_pixels_, replacement_pixels_, 320, 320,
                            pixel_bytes,         pixel_bytes};
        PresentationLane submissions(lane, renderer, mode, replacement_, pixels);
        bool success = true;
        for (uint64_t expected = 1; expected <= 33 && success; ++expected) {
            const uint64_t sequence = expected;
            uint64_t token{};
            Result admission{};
            success = event.await(sequence, fd, uint64_t(milliseconds() + 3000) * 1000000);
            if (!success)
                break;
            QueueLock lock(queue_lock_);
            success =
                submissions.present(*this, slot, wire, capacity, scratch, capacity, sequence, token,
                                    admission) == PresentationLane::Outcome::completed &&
                submissions.collected(token);
            if (success && expected < 33)
                success = !event.publish();
        }
        if (!success) {
            munmap(ack, 4096);
            munmap(mapping, extent);
            return false;
        }
        QueueLock lock(queue_lock_);
        // Publish a real request and discard its completion. Init kills the
        // owner while the command has an unknown outcome. Never reuse its slot.
        if (render_scratch_) {
            // Establish the context before publishing two fenced batches together.
            // Both slots remain leased when init retires this driver incarnation.
            Context create{request(gpu_cmd::create_context, fence()), 5, 0, "reset"};
            create.header.context = 3;
            auto before = queue_.published();
            if (!queue_.submit_staged(render_scratch_, &create, sizeof(create), sizeof(Header),
                                      gpu_reply::ok))
                return false;
            kick(before);
            if (!drain(1, [](uint64_t, const uint8_t*, size_t) {}))
                return false;
            before = queue_.published();
            for (unsigned i = 0; i < 2; ++i) {
                Submit batch{request(gpu_cmd::submit_3d, fence()), 4, 0, 0, 0};
                batch.header.context = 3;
                const auto offset = render_scratch_ + i * (sizeof(batch) + sizeof(Header));
                if (!queue_.submit_staged(offset, &batch, sizeof(batch), sizeof(Header),
                                          gpu_reply::ok))
                    return false;
            }
            kick(before);
        } else {
            const auto before = queue_.published();
            const auto abandoned = fence();
            if (!queue_.submit(get_display_info(abandoned), abandoned, gpu_reply::display_info,
                               sizeof(DisplayInfo)))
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

    struct ScanoutFront {
        uint32_t resource{};
        int reservation{-1};
        int leaf{-1};
        tunix::display::Mode mode{};
    };

    void retire_scanout(ScanoutFront& front, uint32_t context) {
        if (front.leaf >= 0) {
            close(front.leaf);
        } else if (front.resource) {
            render_resource(gpu_cmd::detach_resource, context, front.resource);
            render_resource(gpu_cmd::unref, 0, front.resource);
            close(front.reservation);
        }
        front = {};
    }

    struct ScanoutSource {
        uint32_t resource{};
        int leaf{-1};
    };

    int accelerated_frame(unsigned output, uint32_t context, int fd, tunix_render_point point,
                          ScanoutFront& back, ScanoutSource& attached,
                          const tunix_display_open* fixed_mode) {
        // Fix the source content from validation through the blit fence.
        QueueLock registry(render_lock_);
        RenderView source{};
        bool immutable = false;
        if (const auto error = render_objects_.present_source(fd, point, source, immutable))
            return error;
        if (fixed_mode &&
            (source.width != fixed_mode->width || source.height != fixed_mode->height))
            return EINVAL;
        if (immutable) {
            // An exported EGL snapshot has no writable allocation leaves.
            // Its lease can pin the renderer texture directly through scanout.
            if (back.resource != source.resource) {
                retire_scanout(back, context);
                const int leaf = render_objects_.allocate_fd([&] { return dup(fd); });
                if (leaf < 0)
                    return errno;
                back = {source.resource, -1, leaf, {1, source.width, source.height}};
            }
            return select_accelerated(output, back);
        }
        if (back.leaf >= 0 || source.width != back.mode.width ||
            source.height != back.mode.height) {
            retire_scanout(back, context);
            const uint64_t bytes = uint64_t(source.width) * source.height * 4;
            const int reservation =
                render_objects_.allocate_fd([&] { return ioctl(0, TU_RENDER_RESERVE, &bytes); });
            if (reservation < 0)
                return errno;
            uint32_t resource;
            const int error =
                render_texture({source.width, source.height, TU_RENDER_TARGET, 0}, resource);
            if (error) {
                close(reservation);
                return error;
            }
            render_resource(gpu_cmd::attach_resource, context, resource);
            back = {resource, reservation, -1, {1, source.width, source.height}};
        }
        const RenderBlit whole{{1, 0, 0, source.width, source.height},
                               {2, 0, 0, source.width, source.height}};
        BlitSubmission draw{};
        Header header{};
        header.context = context;
        auto resolve = [&](uint32_t name, RenderAccess, RenderView& view) {
            view =
                name == 1 ? source : RenderView{back.resource, back.mode.width, back.mode.height};
            return true;
        };
        if (!encode_blit(whole, header, resolve, draw))
            _exit(1);
        if (attached.resource != source.resource) {
            const int leaf = render_objects_.allocate_fd([&] { return dup(fd); });
            if (leaf < 0)
                return errno;
            if (attached.resource) {
                render_resource(gpu_cmd::detach_resource, context, attached.resource);
                close(attached.leaf);
            }
            render_resource(gpu_cmd::attach_resource, context, source.resource);
            attached = {source.resource, leaf};
        }
        if (!render_blit(context, draw))
            _exit(1);
        return select_accelerated(output, back);
    }

    int select_accelerated(unsigned output, const ScanoutFront& back) {
        QueueLock queue(queue_lock_);
        if (!execute(set_scanout(output, back.mode, back.resource, fence()))) {
            if (definite_refusal())
                return EINVAL;
            _exit(1);
        }
        if (!execute(flush(back.resource, {0, 0, back.mode.width, back.mode.height}, fence())))
            _exit(1);
        return 0;
    }

    void accelerated_session(int fd, const tunix_display_open& open, bool may_resize) {
        const unsigned output = open.connector;
        const uint32_t context = first_scanout_context + output;
        ScanoutFront fronts[2];
        ScanoutSource attached;
        unsigned next = 0;
        bool visible = false;
        uint32_t error = render_open(context);
        const bool opened = !error;
        if (::service::control::send(fd, &error, sizeof(error)) == sizeof(error) && opened) {
            pollfd ready{fd, POLLIN, 0};
            for (;;) {
                if (poll(&ready, 1, -1) < 0) {
                    if (errno == EINTR)
                        continue;
                    break;
                }
                if (ready.revents != POLLIN)
                    break;
                tunix_display_gpu_frame frame{};
                ::service::control::Received packet;
                if (::service::control::receive(fd, &frame, sizeof(frame), packet) !=
                        sizeof(frame) ||
                    packet.count != 1)
                    break;
                error = accelerated_frame(output, context, packet.descriptors[0],
                                          {frame.context, frame.sequence}, fronts[next], attached,
                                          may_resize ? nullptr : &open);
                if (!error) {
                    next ^= 1;
                    visible = true;
                    // The fenced replacement no longer reads the old leaf.
                    // Keep only driver-owned mutable fronts for reuse.
                    if (fronts[next].leaf >= 0)
                        retire_scanout(fronts[next], context);
                }
                if (::service::control::send(fd, &error, sizeof(error)) != sizeof(error))
                    break;
            }
        }
        if (visible) {
            QueueLock queue(queue_lock_);
            if (!execute(set_scanout(output, {}, 0, fence())))
                _exit(1);
        }
        if (opened) {
            if (attached.resource) {
                render_resource(gpu_cmd::detach_resource, context, attached.resource);
                close(attached.leaf);
            }
            for (auto& front : fronts)
                retire_scanout(front, context);
            if (!render_close(context))
                _exit(1);
        }
        QueueLock queue(queue_lock_);
        occupied_[output] = false;
    }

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
            {
                QueueLock lock(driver.queue_lock_);
                if (!driver.replacement_.present(driver, 0, {0, 0, 80, 48}, true))
                    _exit(1);
            }
            if (!driver.exercise_renderer(fd))
                _exit(1);
        } else
#endif
            if (open.version == TU_DISPLAY_GPU_SESSION)
            driver.accelerated_session(fd, open, may_modeset);
        else if (open.version == TU_DISPLAY_POOL_SESSION) {
            {
                SourcePool pool(driver, open, driver.arena_, driver.queue_lock_, fd, driver.iova_);
                pool.run();
            }
            QueueLock lock(driver.queue_lock_);
            driver.occupied_[open.connector] = false;
        } else
            run_session(driver, fd, open, driver.arena_, driver.queue_lock_,
                        driver.occupied_[open.connector],
                        driver.inventory_.connectors[open.connector], driver.inventory_revision_,
                        driver.iova_, may_modeset);
        close(fd);
        return nullptr;
    }

    // VirtIO accepts pixel dimensions but cannot program a refresh rate.
    // Only the qualification fixture supplies distinct clocks for one size.
#if TUNIX_TEST_DISPLAY_TIMINGS
    unsigned timing_ordinals_[sizeof(DisplayInfo::outputs) / sizeof(Scanout)]{};
    static constexpr uint64_t timing_ids[] = {117, 605};
    static constexpr unsigned simulated_refresh[] = {50000, 75000};
#else
    static constexpr uint64_t timing_ids[] = {1};
#endif
    uint64_t current_timing(unsigned connector) const {
#if TUNIX_TEST_DISPLAY_TIMINGS
        return timing_ids[timing_ordinals_[connector]];
#else
        (void)connector;
        return timing_ids[0];
#endif
    }

    // Hold queue_lock_ so a hotplug cannot replace the advertised sizes
    // between validation and reservation. Only the default timing accepts
    // arbitrary desktop geometry. A VT modeset has a separate custom path.
    bool accepts_size(unsigned index, uint64_t timing, unsigned w, unsigned h, bool desktop) const {
        const auto& c = inventory_.connectors[index];
#if !TUNIX_TEST_DISPLAY_TIMINGS
        if (timing != current_timing(index))
            return (c.enabled & TU_DISPLAY_CUSTOM_SIZE) && viewers_[index].matches(timing, w, h);
#else
        if (timing != timing_ids[0] && timing != timing_ids[1])
            return false;
#endif
        return (w == c.width && h == c.height) || (desktop && (c.enabled & TU_DISPLAY_CUSTOM_SIZE));
    }

    void committed_timing(unsigned connector, uint64_t id) {
#if TUNIX_TEST_DISPLAY_TIMINGS
        for (unsigned i = 0; i < sizeof(timing_ids) / sizeof(*timing_ids); ++i)
            if (timing_ids[i] == id)
                timing_ordinals_[connector] = i;
#else
        (void)connector;
        (void)id;
#endif
    }

    tunix_display_metadata metadata(const tunix_display_query& query) const {
        tunix_display_metadata m{};
        m.version = TU_DISPLAY_QUERY_METADATA;
        m.provider = inventory_.header.provider;
        m.revision = inventory_revision_;
        if (query.reserved || query.provider != m.provider ||
            query.connector >= inventory_.header.count)
            m.error = EINVAL;
        else if (query.revision && query.revision != m.revision)
            m.error = ESTALE;
        else {
            const auto& c = inventory_.connectors[query.connector];
            m.output = uint64_t(query.connector) + 1;
            if (c.enabled & 1) {
                m.width = c.width;
                m.height = c.height;
#if TUNIX_TEST_DISPLAY_TIMINGS
                m.modes = sizeof(timing_ids) / sizeof(*timing_ids);
                if (query.mode < m.modes) {
                    m.timing = timing_ids[query.mode];
                    m.refresh_mhz = simulated_refresh[query.mode];
                }
#else
                if (c.enabled & TU_DISPLAY_CUSTOM_SIZE)
                    m.timing =
                        viewers_[query.connector].select(query.mode, m.width, m.height, m.modes);
                else {
                    m.modes = 1;
                    m.timing = query.mode ? 0 : current_timing(query.connector);
                }
#endif
                if (!m.timing) {
                    m.error = ENOENT;
                    return m;
                }
                // All presentation paths fence SET_SCANOUT(resource=0) on
                // retirement. This says nothing about physical panel power.
                m.flags =
                    TU_DISPLAY_CONNECTED | TU_DISPLAY_RETIRE_BLANKS | TU_DISPLAY_DESKTOP_MODES;
                if (m.width == reported_.outputs[query.connector].width &&
                    m.height == reported_.outputs[query.connector].height &&
                    (!TUNIX_TEST_DISPLAY_TIMINGS || m.timing == timing_ids[0]))
                    m.flags |= TU_DISPLAY_PREFERRED_MODE;
                if (query.connector == seat_output_ && extend_seat_)
                    m.flags |= TU_DISPLAY_REPORTS_CHANGES;
                if (m.timing == current_timing(query.connector))
                    m.flags |= TU_DISPLAY_CURRENT_MODE;
                if ((c.enabled & TU_DISPLAY_CUSTOM_SIZE) && (m.flags & TU_DISPLAY_CURRENT_MODE))
                    m.flags |= TU_DISPLAY_CUSTOM_MODE;
                if (render_scratch_) {
                    m.flags |= TU_DISPLAY_RENDER_IMPORT;
                    m.render_provider = inventory_.header.provider;
                    m.import_layouts = snapshot_layouts(caps());
                }
                m.physical_width_mm = viewers_[query.connector].width_mm;
                m.physical_height_mm = viewers_[query.connector].height_mm;
            }
        }
        return m;
    }

    // GET_DISPLAY_INFO reports the viewer suggestion, not a list of monitor
    // timings. Custom dimensions change only this front. Never persist them in
    // the console inventory or interpret an EDID refresh as programmable.
    int desktop_mode(const tunix_display_checked_open& checked,
                     const tunix_service_peer& peer) const {
        const auto& open = checked.session;
        if (peer.role != TU_ROLE_NONE || peer.flags != TUNIX_SERVICE_PEER_DISPLAY ||
            seat_output_ == UINT32_MAX)
            return EACCES;
        if (checked.revision != inventory_revision_ ||
            open.provider != inventory_.header.provider ||
            open.connector >= inventory_.header.count ||
            checked.output != uint64_t(open.connector) + 1 ||
            !accepts_size(open.connector, checked.timing, open.width, open.height, true))
            return ESTALE;
        const auto& c = inventory_.connectors[open.connector];
        if (!(c.enabled & (TU_DISPLAY_SEAT_OUTPUT | TU_DISPLAY_SEAT_MEMBER)) || !(c.enabled & 1) ||
            (c.enabled & TU_DISPLAY_DETACHED))
            return ENODEV;
        const bool gpu = open.version == TU_DISPLAY_GPU_SESSION;
        if (!gpu && open.version != TU_DISPLAY_LINEAR_SESSION &&
            open.version != TU_DISPLAY_POOL_SESSION)
            return ENOTSUP;
        if (gpu && !render_scratch_)
            return ENOTSUP;
        if (!open.width || !open.height || open.width > INT32_MAX / 4 || open.height > INT32_MAX ||
            uint64_t(open.width) * open.height > usable_bytes_ / 4 ||
            (gpu && (open.width > texture_limit_ || open.height > texture_limit_)))
            return ERANGE;
        return 0;
    }

    // Only admitted modesets get a worker. An inventory reader may hold its
    // socket open without consuming a thread or the output reservation.
    bool dispatch_session(int fd) {
        tunix_display_open open{};
        uint32_t version;
        const auto length_on_wire = recv(fd, &version, sizeof(version), MSG_PEEK | MSG_TRUNC);
        if (length_on_wire < ssize_t(sizeof(version)))
            return false;
        if (version == TU_DISPLAY_QUERY_METADATA) {
            tunix_display_query query{};
            if (recv(fd, &query, sizeof(query), MSG_TRUNC) == sizeof(query)) {
                const auto reply = [&] {
                    QueueLock lock(queue_lock_);
                    return metadata(query);
                }();
                ::service::control::send(fd, &reply, sizeof(reply));
            }
            return false; // A query connection never reserves an output.
        }
        if (version == TU_DISPLAY_WATCH_OUTPUTS) {
            tunix_display_notice request{};
            tunix_service_peer peer{};
            socklen_t size = sizeof(peer);
            if (recv(fd, &request, sizeof(request), MSG_TRUNC) != sizeof(request) ||
                request.error || getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &size) ||
                size != sizeof(peer) || peer.role != TU_ROLE_NONE ||
                peer.flags != TUNIX_SERVICE_PEER_DISPLAY)
                return false;
            QueueLock lock(queue_lock_);
            return extend_seat_ && occupied_[seat_output_] &&
                   peer.incarnation == primary_owner_.incarnation &&
                   peer.image == primary_owner_.image && request.revision <= inventory_revision_ &&
                   watch_.subscribe(fd, peer, request.revision);
        }
        if (version == TU_DISPLAY_BIND_SEAT) {
            tunix_display_seat_selection seat{};
            tunix_service_peer peer{};
            socklen_t bytes = sizeof(peer);
            if (recv(fd, &seat, sizeof(seat), MSG_TRUNC) != sizeof(seat) ||
                getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &bytes) ||
                bytes != sizeof(peer))
                return false;
            uint32_t status = 0;
            {
                QueueLock lock(queue_lock_);
                if (!((peer.role == TU_ROLE_INIT && peer.flags == TUNIX_SERVICE_PEER_SUPERVISOR) ||
                      (peer.role == TU_ROLE_DISPLAY_POLICY &&
                       peer.flags == TUNIX_SERVICE_PEER_DELEGATED)))
                    status = EACCES;
                else if (seat.provider != inventory_.header.provider ||
                         seat.revision != inventory_revision_ ||
                         seat.connector >= inventory_.header.count ||
                         seat.output != uint64_t(seat.connector) + 1 ||
                         !(inventory_.connectors[seat.connector].enabled & 1))
                    status = ESTALE;
                else if (seat_output_ != UINT32_MAX && seat_output_ != seat.connector &&
                         (occupied_[seat_output_] ||
                          (inventory_.connectors[seat_output_].enabled & 1)))
                    status = EBUSY;
                else {
                    // These scanouts are independent, all on the same seat.
                    // Only signed display policy may extend its bootstrap seat.
                    // Text mode retains its single nominated connector.
                    if (inventory_revision_ == UINT64_MAX)
                        return false;
                    bool changed = false;
                    for (unsigned i = 0; i < inventory_.header.count; ++i) {
                        auto& flags = inventory_.connectors[i].enabled;
                        const auto before = flags;
                        if (i == seat.connector)
                            flags = (flags | TU_DISPLAY_SEAT_OUTPUT) & ~TU_DISPLAY_SEAT_MEMBER;
                        else {
                            flags &= ~TU_DISPLAY_SEAT_OUTPUT;
                            if (peer.role == TU_ROLE_DISPLAY_POLICY && (flags & 1))
                                flags |= TU_DISPLAY_SEAT_MEMBER;
                        }
                        changed |= flags != before;
                    }
                    seat_output_ = seat.connector;
                    if (peer.role == TU_ROLE_DISPLAY_POLICY)
                        extend_seat_ = true;
                    if (changed)
                        ++inventory_revision_;
                }
            }
            ::service::control::send(fd, &status, sizeof(status));
            return false;
        }
        tunix_display_checked_open checked{};
        if (version == TU_DISPLAY_DESKTOP_REVOKE) {
            tunix_display_revoke_request request{};
            tunix_service_peer peer{};
            socklen_t length = sizeof(peer);
            if (recv(fd, &request, sizeof(request), MSG_TRUNC) != sizeof(request) ||
                getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &length) ||
                length != sizeof(peer) || peer.role != TU_ROLE_DISPLAY_POLICY ||
                peer.flags != TUNIX_SERVICE_PEER_DELEGATED || !request.process ||
                request.reserved || request.provider != inventory_.header.provider)
                return false;
            {
                QueueLock lock(queue_lock_);
                for (unsigned i = 0; i < inventory_.header.count; ++i)
                    if (occupied_[i] && owners_[i].process == request.process)
                        shutdown(owners_[i].fd, SHUT_RDWR);
            }
            constexpr uint32_t ack = 0;
            ::service::control::send(fd, &ack, sizeof(ack));
            return false;
        }
        const bool desktop = version == TU_DISPLAY_DESKTOP_OPEN;
        if (version == TU_DISPLAY_CHECKED_OPEN || desktop || version == TU_DISPLAY_DESKTOP_TEST) {
            if (recv(fd, &checked, sizeof(checked), MSG_TRUNC) != sizeof(checked) ||
                checked.reserved || !checked.revision || !checked.output || !checked.timing)
                return false;
            open = checked.session;
        } else if (recv(fd, &open, sizeof(open), MSG_TRUNC) != sizeof(open))
            return false;
        tunix_service_peer peer{};
        socklen_t length = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &length) ||
            length != sizeof(peer))
            return false;
        if (version == TU_DISPLAY_DESKTOP_TEST) {
            tunix_display_sink sink{version, 0, 0, 0};
            {
                QueueLock lock(queue_lock_);
                sink.error = desktop_mode(checked, peer);
                if (!sink.error) {
                    sink.identity = viewers_[open.connector].identity;
                    // A scanout ID is a VirtIO connector, independent of the
                    // set or enumeration order of currently live viewers.
                    sink.connector = uint64_t(open.connector) + 1;
                }
            }
            ::service::control::send(fd, &sink, sizeof(sink));
            return false;
        }
        // Policy can inspect inventory and nominate a seat. Its connection
        // never receives a drawable surface or a producer lane.
        if (peer.role == TU_ROLE_DISPLAY_POLICY)
            return false;
        const bool may_modeset =
            peer.role == TU_ROLE_TERMINAL && peer.flags == TUNIX_SERVICE_PEER_DELEGATED;
#if TUNIX_SELF_TESTS
        const bool fixture = !open.version && peer.role == TU_ROLE_INIT &&
                             peer.flags == TUNIX_SERVICE_PEER_SUPERVISOR;
#else
        constexpr bool fixture = false;
#endif
        const bool compositor =
            peer.role == TU_ROLE_NONE && peer.flags == TUNIX_SERVICE_PEER_DISPLAY;
        const bool supervisor =
            peer.role == TU_ROLE_INIT && peer.flags == TUNIX_SERVICE_PEER_SUPERVISOR;
        const bool accelerated = open.version == TU_DISPLAY_GPU_SESSION && render_scratch_ &&
                                 (supervisor || compositor) && !open.command_pages;
        const auto reject = [&](int error) {
            if (open.version == TU_DISPLAY_GPU_SESSION) {
                const uint32_t status = error;
                ::service::control::send(fd, &status, sizeof(status));
            } else {
                refuse_open(fd, error);
            }
        };
        const bool linear = open.version == 1 || open.version == TU_DISPLAY_PITCH_SESSION ||
                            open.version == TU_DISPLAY_LINEAR_SESSION;
        const bool software = open.command_pages && (open.version == TU_DISPLAY_POOL_SESSION ||
                                                     (!TUNIX_TEST_RETAIN_FRONT && linear));
        if ((!fixture && !accelerated && !software) ||
            open.provider != inventory_.header.provider ||
            open.connector >= inventory_.header.count) {
            reject(EINVAL);
            return false;
        }
        auto* connection = static_cast<Connection*>(malloc(sizeof(Connection)));
        if (!connection) {
            reject(ENOMEM);
            return false;
        }
        *connection = {this, fd, open, may_modeset || (accelerated && supervisor)};
        // One worker per admitted output, including competing open attempts
        // which arrive before the first worker gets scheduled. Revalidate the
        // offered mode and claim the connector under the same queue lock.
        int refusal = 0;
        {
            QueueLock lock(queue_lock_);
            const auto& c = inventory_.connectors[open.connector];
            // A dry run doesn't reserve the mode. Check again under the
            // same lock as ownership, then apply the common seat rules.
            if (desktop)
                refusal = desktop_mode(checked, peer);
            else if (checked.version && (checked.revision != inventory_revision_ ||
                                         checked.output != uint64_t(open.connector) + 1 ||
                                         checked.timing != current_timing(open.connector)))
                refusal = ESTALE;
            if (!refusal && (may_modeset || compositor) && seat_output_ != UINT32_MAX &&
                open.connector != seat_output_ &&
                (!compositor || !checked.version || !(c.enabled & TU_DISPLAY_SEAT_MEMBER) ||
                 (!occupied_[seat_output_] && !watch_.owns(peer)) ||
                 primary_owner_.incarnation != peer.incarnation ||
                 primary_owner_.image != peer.image))
                refusal = EACCES;
            else if (!refusal && !desktop && !fixture &&
                     (!(c.enabled & 1) || c.width != open.width || c.height != open.height))
                refusal = EINVAL;
            else if (!refusal && occupied_[open.connector])
                refusal = EBUSY;
            if (!refusal) {
                owners_[open.connector] = {compositor ? peer.incarnation : 0, fd};
                occupied_[open.connector] = true;
                if (open.connector == seat_output_)
                    primary_owner_ = peer;
            }
        }
        if (refusal) {
            free(connection);
            reject(refusal);
            return false;
        }
        pthread_t worker{};
        const int error = pthread_create(&worker, nullptr, session_thread, connection);
        if (error) {
            QueueLock lock(queue_lock_);
            occupied_[open.connector] = false;
            free(connection);
            reject(error);
            return false;
        }
        pthread_detach(worker);
        return true;
    }

    bool send_inventory(int fd) {
        const auto snapshot = [&] {
            QueueLock lock(queue_lock_);
            return inventory_;
        }();
        const size_t bytes =
            sizeof(snapshot.header) + snapshot.header.count * sizeof(tunix_display_connector);
        return send(fd, &snapshot, bytes, MSG_NOSIGNAL | MSG_DONTWAIT) == ssize_t(bytes);
    }

    bool serve(int listener) {
        ::service::control::PollArray sockets;
        sockets.data[0] = {4, POLLIN, 0};
        sockets.data[1] = {listener, POLLIN, 0};
        if (!watch_.initialize())
            return false;
        constexpr size_t clients = 5;
        size_t count = clients;
        int64_t accept_after = 0;
        for (;;) {
            int timeout = -1;
            if (accept_after) {
                const auto now = milliseconds();
                if (now < 0)
                    return false;
                if (now >= accept_after) {
                    sockets.data[1].fd = listener;
                    accept_after = 0;
                } else {
                    timeout = int(accept_after - now);
                }
            }
            sockets.data[2] = {watch_.socket(), POLLIN, 0};
            // The operating descriptor is the idle side of the shared IRQ.
            // The queue waiter has priority. Recheck under queue_lock_ in
            // case it already handled an event that woke this poll.
            sockets.data[3] = {standby_irq() ? 0 : -1, POLLIN, 0};
            sockets.data[4] = {watch_.changes(), POLLIN, 0};
            if (poll(sockets.data, count, timeout) < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            if (sockets.data[0].revents)
                return true;
            if (sockets.data[2].revents || sockets.data[3].revents || sockets.data[4].revents) {
                QueueLock lock(queue_lock_);
                if (sockets.data[2].revents)
                    watch_.acknowledge();
                if (sockets.data[3].revents) {
                    collect_flights(false);
                    pollfd irq{irq_, POLLIN, 0};
                    if (poll(&irq, 1, 0) == 1 && (irq.revents != POLLIN || !rearm()))
                        return false;
                }
                if (watch_.changes() >= 0 && sockets.data[4].revents) {
                    if (!watch_.take() || !refresh_outputs())
                        return false;
                    watch_.notify(inventory_revision_);
                }
            }
            for (size_t i = count; i-- > clients;) {
                if (!sockets.data[i].revents)
                    continue;
                const int fd = sockets.data[i].fd;
                if (!(sockets.data[i].revents & POLLIN) || !dispatch_session(fd))
                    close(fd);
                sockets.data[i] = sockets.data[--count];
            }
            if (!sockets.data[1].revents)
                continue;
            if (sockets.data[1].revents != POLLIN)
                return false;
            const int fd = tunix_service_accept(listener, SOCK_NONBLOCK);
            if (fd < 0) {
                if (errno == EAGAIN || errno == EINTR)
                    continue;
                if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) {
                    const auto now = milliseconds();
                    if (now < 0)
                        return false;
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
                 (peer.role == TU_ROLE_DISPLAY_POLICY &&
                  peer.flags == TUNIX_SERVICE_PEER_DELEGATED) ||
                 (peer.role == TU_ROLE_TERMINAL && peer.flags == TUNIX_SERVICE_PEER_DELEGATED) ||
                 (peer.role == TU_ROLE_NONE && peer.flags == TUNIX_SERVICE_PEER_DISPLAY)) &&
                peer.provider == inventory_.header.provider && sockets.reserve(count + 1) &&
                send_inventory(fd)) {
                sockets.data[count++] = {fd, POLLIN, 0};
                continue;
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
    const int listener =
        tunix_service_listen(3, "display", SOCK_SEQPACKET | SOCK_NONBLOCK, UINT32_MAX);
    if (!driver.start_render_listener())
        return 1;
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

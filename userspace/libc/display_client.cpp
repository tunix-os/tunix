// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "display_selection.hpp"
#include "../services/control_packet.hpp"
#include "../services/display/lane_event.hpp"
#include <tunix/display_presentation.hpp>
#include <tunix/display_inventory.h>
#include <tunix/display_surface.h>
#include <tunix/display_frame.h>
#include <tunix/display_pool.h>
#include <tunix/display_layout.h>
#include <tunix/display_desktop.h>
#include <tunix/ipc.h>
#include <stdlib.h>
#include <string.h>
#include <new>
#include <sys/mman.h>

namespace {
using tunix::display::Damage;
using tunix::display::LaneEvent;
using tunix::display::PresentationSlot;
using tunix::service::DirectionalState;

constexpr size_t page_bytes = 4096; // Tunix revision 1 display command page.
constexpr int timeout_ms = 5000;

struct Lease {
    explicit Lease(int descriptor) : fd(descriptor) {}

    ~Lease() {
        if (own != MAP_FAILED)
            munmap(own, page_bytes);
        if (peer != MAP_FAILED)
            munmap(peer, page_bytes);
        if (pool)
            tunix_display_pool_end(pool);
        free(staging);
        if (fd >= 0)
            close(fd);
    }

    // Fixed-address pixel clients use staging on a pool-only provider.
    // Clients that rotate sources themselves never allocate this image.
    tunix_display_pool* pool{};
    tunix_display_source* last{};
    uint32_t* staging{};
    int fd;
    void* own = MAP_FAILED;
    void* peer = MAP_FAILED;
    unsigned width{}, height{};
    tunix_display_offer offer{};
    PresentationSlot* command{};
    size_t capacity{};
    uint64_t sequence{};
    uint64_t pending{};
    bool failed{};
    LaneEvent event;
};

int fail(int error) {
    errno = error;
    return -1;
}

bool readable(int fd) {
    pollfd state{fd, POLLIN, 0};
    int result;
    do {
        result = poll(&state, 1, timeout_ms);
    } while (result < 0 && errno == EINTR);
    if (result == 1)
        return true; // recv/recvmsg distinguish a record from orderly EOF.
    if (!result)
        errno = ETIMEDOUT;
    return false;
}

int select_connector(int fd, unsigned& connector, tunix_display_connector& chosen,
                     uint64_t& provider, bool may_nominate = false) {
    if (!readable(fd))
        return -1;
    const int error =
        tunix::display::receive_connector(fd, connector, chosen, provider, may_nominate);
    return error ? fail(error) : 0;
}

int send_open(int scope, int fd, const tunix_display_open& open,
              const tunix_display_connector& chosen, tunix_display_metadata* result,
              bool desktop = false) {
    if (desktop) {
        if (!(chosen.enabled & TU_DISPLAY_HAS_METADATA) || !result ||
            result->provider != open.provider)
            return fail(ESTALE);
        tunix_display_checked_open checked{
            TU_DISPLAY_DESKTOP_OPEN, 0, result->revision, result->output, result->timing, open};
        return service::control::send(fd, &checked, sizeof(checked)) == sizeof(checked) ? 0 : -1;
    }
    if (!(chosen.enabled & TU_DISPLAY_HAS_METADATA)) {
        if (result) {
            *result = {};
            result->provider = open.provider;
            result->width = open.width;
            result->height = open.height;
            // An unversioned GPU session explicitly predates format
            // negotiation. It accepts only local packed BGRA8 snapshots.
            if (open.version == TU_DISPLAY_GPU_SESSION) {
                result->render_provider = open.provider;
                result->import_layouts = TU_DISPLAY_IMPORT_BGRA8_V1;
            }
        }
        return service::control::send(fd, &open, sizeof(open)) == sizeof(open) ? 0 : -1;
    }
    tunix_display_query query{TU_DISPLAY_QUERY_METADATA, open.connector, 0, 0, open.provider, 0};
    tunix_display_metadata meta{};
    for (;;) {
        if (tunix_display_query_output(scope, &query, &meta))
            return -1;
        if (!(meta.flags & TU_DISPLAY_CONNECTED))
            return fail(ENODEV);
        if (meta.flags & TU_DISPLAY_CURRENT_MODE)
            break;
        if (++query.mode >= meta.modes)
            return fail(ENODATA);
        query.revision = meta.revision;
    }
    if (meta.width != open.width || meta.height != open.height)
        return fail(ESTALE);
    if (open.version == TU_DISPLAY_GPU_SESSION &&
        (!(meta.flags & TU_DISPLAY_RENDER_IMPORT) || !meta.render_provider ||
         !meta.import_layouts))
        return fail(ENOTSUP);
    if (result)
        *result = meta;
    tunix_display_checked_open checked{
        TU_DISPLAY_CHECKED_OPEN, 0, meta.revision, meta.output, meta.timing, open};
    return service::control::send(fd, &checked, sizeof(checked)) == sizeof(checked) ? 0 : -1;
}

int prepare(Lease& lease, int scope, unsigned connector, tunix_pixel_output& output,
            tunix_display_metadata* meta, bool desktop) {
    tunix_display_connector chosen;
    uint64_t provider;
    if (select_connector(lease.fd, connector, chosen, provider))
        return -1;
    if ((chosen.enabled & TU_DISPLAY_POOL_AVAILABLE) &&
        !(chosen.enabled & TU_DISPLAY_LINEAR_AVAILABLE)) {
        if (desktop)
            return fail(ENOTSUP);
        close(lease.fd);
        lease.fd = -1;
        tunix_display_metadata current{};
        if (tunix_display_pool_begin(scope, connector, &current, &lease.pool))
            return -1;
        if (current.provider != provider || current.width != chosen.width ||
            current.height != chosen.height)
            return fail(ESTALE);
        if (!current.width || !current.height || current.width > UINT32_MAX / 4 ||
            current.height > SIZE_MAX / (size_t(current.width) * 4))
            return fail(EOVERFLOW);
        lease.staging = static_cast<uint32_t*>(calloc(size_t(current.width) * current.height, 4));
        if (!lease.staging)
            return fail(ENOMEM);
        if (meta)
            *meta = current;
        output = {lease.staging, current.width, current.height, current.width * 4, &lease};
        return 0;
    }
    if (desktop) {
        chosen.width = meta->width;
        chosen.height = meta->height;
    }
    const unsigned session = tunix_display_software_session(chosen.enabled);
    const tunix_display_open open{session, connector, chosen.width, chosen.height, provider, 1};
    if (send_open(scope, lease.fd, open, chosen, meta, desktop) || !readable(lease.fd))
        return -1;
    service::control::Received writer;
    tunix_display_linear_offer layout{};
    const auto received = service::control::receive(lease.fd, &layout, sizeof(layout), writer);
    if (received < ssize_t(sizeof(layout.layout.surface)))
        return fail(EPROTO);
    auto& offer = lease.offer = layout.layout.surface;
    if (offer.error)
        return fail(offer.error);
    uint32_t stride;
    uint64_t pixel_offset;
    if (!tunix_display_decode_linear(&layout, size_t(received), session, chosen.width,
                                     chosen.height, &stride, &pixel_offset) ||
        !offer.identity || writer.count != 1 || offer.bytes - offer.command_offset < page_bytes)
        return fail(EPROTO);

    if (!readable(lease.fd))
        return -1;
    service::control::Received reader;
    uint64_t identity;
    if (service::control::receive(lease.fd, &identity, sizeof(identity), reader) !=
            sizeof(identity) ||
        identity != offer.identity || reader.count != 1)
        return fail(EPROTO);
    lease.own =
        mmap(nullptr, page_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, writer.descriptors[0], 0);
    lease.peer = mmap(nullptr, page_bytes, PROT_READ, MAP_SHARED, reader.descriptors[0], 0);
    if (lease.own == MAP_FAILED || lease.peer == MAP_FAILED)
        return -1;

    tunix_display_surface surface{1, sizeof(surface), TU_DISPLAY_ATTACH, -1, 0, 0, identity, 0};
    if (tunix_display_mapping(&surface))
        return -1;
    if (surface.bytes != offer.bytes) {
        tunix_display_surface detach{1, sizeof(detach), TU_DISPLAY_DETACH, -1, 0, 0, identity, 0};
        tunix_display_mapping(&detach);
        return fail(EPROTO);
    }

    lease.command = reinterpret_cast<PresentationSlot*>(surface.address + offer.command_offset);
    lease.capacity = (page_bytes - sizeof(PresentationSlot)) / sizeof(Damage);
    lease.event.bind(static_cast<DirectionalState*>(lease.own),
                     static_cast<const DirectionalState*>(lease.peer));
    lease.width = chosen.width;
    lease.height = chosen.height;
    output = {reinterpret_cast<uint32_t*>(surface.address + pixel_offset), chosen.width,
              chosen.height, stride, &lease};
    return 0;
}
}

extern "C" tunix_display_inventory* tunix_display_snapshot(int scope) {
    const int fd = tunix_service_connect(scope, "display", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return nullptr;
    tunix_display_inventory* packet = nullptr;
    const int error = [&]() -> int {
        if (!readable(fd))
            return errno;
        tunix_display_inventory header{};
        const auto bytes = recv(fd, &header, sizeof(header), MSG_PEEK | MSG_TRUNC);
        if (bytes < 0)
            return errno;
        if (!header.provider || header.version != 1 ||
            size_t(bytes) !=
                sizeof(header) + size_t(header.count) * sizeof(tunix_display_connector))
            return EPROTO;
        packet = static_cast<tunix_display_inventory*>(malloc(bytes));
        if (!packet)
            return ENOMEM;
        const auto read = recv(fd, packet, bytes, MSG_TRUNC);
        if (read < 0)
            return errno;
        return read == bytes && !memcmp(packet, &header, sizeof(header)) ? 0 : EPROTO;
    }();
    close(fd);
    if (error) {
        free(packet);
        errno = error;
        return nullptr;
    }
    return packet;
}

extern "C" int tunix_display_watch_outputs(int scope, uint64_t provider, uint64_t revision) {
    if (!provider || !revision)
        return fail(EINVAL);
    const int fd = tunix_service_connect(scope, "display", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return -1;
    tunix_display_inventory header{};
    const tunix_display_notice request{TU_DISPLAY_WATCH_OUTPUTS, 0, revision};
    int error = 0;
    if (!readable(fd))
        error = errno;
    else {
        const auto bytes = recv(fd, &header, sizeof(header), MSG_TRUNC);
        if (bytes < ssize_t(sizeof(header)) || header.version != 1 ||
            size_t(bytes) !=
                sizeof(header) + size_t(header.count) * sizeof(tunix_display_connector))
            error = EPROTO;
        else if (header.provider != provider)
            error = ESTALE;
        else if (service::control::send(fd, &request, sizeof(request)) != sizeof(request))
            error = errno;
    }
    if (!error)
        return fd;
    close(fd);
    return fail(error);
}

extern "C" int tunix_display_query_output(int scope, const tunix_display_query* query,
                                          tunix_display_metadata* result) {
    if (!query || !result || query->version != TU_DISPLAY_QUERY_METADATA || query->reserved)
        return fail(EINVAL);
    const int fd = tunix_service_connect(scope, "display", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return -1;
    auto exchange = [&]() -> int {
        if (!readable(fd))
            return errno;
        tunix_display_inventory header{};
        const auto bytes = recv(fd, &header, sizeof(header), MSG_TRUNC);
        if (bytes < ssize_t(sizeof(header)) || header.version != 1 || !header.provider ||
            size_t(bytes) !=
                sizeof(header) + size_t(header.count) * sizeof(tunix_display_connector))
            return EPROTO;
        if (query->provider && query->provider != header.provider)
            return ESTALE;
        if (query->connector >= header.count)
            return ENOENT;
        auto wire = *query;
        wire.provider = header.provider;
        if (service::control::send(fd, &wire, sizeof(wire)) != sizeof(wire) || !readable(fd))
            return errno;
        tunix_display_metadata reply{};
        if (recv(fd, &reply, sizeof(reply), MSG_TRUNC) != sizeof(reply) ||
            reply.version != wire.version || reply.provider != wire.provider || !reply.revision)
            return EPROTO;
        if (reply.error)
            return reply.error;
        if (wire.revision && reply.revision != wire.revision)
            return ESTALE;
        if (reply.reserved || !reply.output ||
            ((reply.flags & TU_DISPLAY_CONNECTED) &&
             (!reply.timing || !reply.width || !reply.height || wire.mode >= reply.modes)))
            return EPROTO;
        if (reply.flags & TU_DISPLAY_RENDER_IMPORT) {
            if (!reply.render_provider || !reply.import_layouts)
                return EPROTO;
        } else if (reply.render_provider || reply.import_layouts) {
            return EPROTO;
        }
        // wl_output and wlroots describe physical measurements with signed fields.
        if (reply.refresh_mhz > INT32_MAX || reply.physical_width_mm > INT32_MAX ||
            reply.physical_height_mm > INT32_MAX)
            return EOVERFLOW;
        *result = reply;
        return 0;
    };
    const int error = exchange();
    close(fd);
    return error ? fail(error) : 0;
}

static int select_seat(int scope, bool bind, uint32_t* flags) {
    const int fd = tunix_service_connect(scope, "display", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return -1;
    unsigned connector = TU_DISPLAY_CONNECTED_OUTPUT;
    tunix_display_connector chosen{};
    uint64_t provider{};
    int result = select_connector(fd, connector, chosen, provider, bind);
    if (!result && bind && (chosen.enabled & TU_DISPLAY_HAS_METADATA)) {
        tunix_display_metadata meta{};
        const tunix_display_query query{TU_DISPLAY_QUERY_METADATA, connector, 0, 0, provider, 0};
        result = tunix_display_query_output(scope, &query, &meta);
        if (!result) {
            const tunix_display_seat_selection seat{TU_DISPLAY_BIND_SEAT, connector, provider,
                                                    meta.revision, meta.output};
            uint32_t status;
            if (service::control::send(fd, &seat, sizeof(seat)) != sizeof(seat) || !readable(fd))
                result = -1;
            else if (recv(fd, &status, sizeof(status), MSG_TRUNC) != sizeof(status))
                result = fail(EPROTO);
            else if (status)
                result = fail(status);
        }
    }
    if (!result && flags)
        *flags = chosen.enabled;
    const int error = errno;
    close(fd);
    return result ? fail(error) : 0;
}

extern "C" int tunix_display_probe(int scope) {
    return select_seat(scope, false, nullptr);
}

extern "C" int tunix_display_bind_seat(int scope) {
    return select_seat(scope, true, nullptr);
}

extern "C" int tunix_display_bind_seat_features(int scope, uint32_t* flags) {
    return select_seat(scope, true, flags);
}

extern "C" int tunix_display_request_output(int scope, int fd, const tunix_display_open* open,
                                            const tunix_display_connector* chosen,
                                            tunix_display_metadata* result) {
    if (!open || !chosen)
        return fail(EINVAL);
    return send_open(scope, fd, *open, *chosen, result);
}

extern "C" int tunix_display_begin_gpu(int scope, unsigned connector, tunix_gpu_output* output) {
    return tunix_display_begin_gpu_output(scope, connector, output, nullptr);
}

static int begin_gpu(int scope, unsigned connector, tunix_gpu_output* output,
                     tunix_display_metadata* meta, bool desktop) {
    if (!output)
        return fail(EINVAL);
    *output = {-1, 0, 0, 0};
    const int fd = tunix_service_connect(scope, "display", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return -1;
    tunix_display_connector chosen{};
    uint64_t provider{};
    tunix_display_metadata local{};
    if (!meta)
        meta = &local;
    int result = select_connector(fd, connector, chosen, provider);
    if (!result) {
        if (desktop) {
            chosen.width = meta->width;
            chosen.height = meta->height;
        }
        const tunix_display_open open{TU_DISPLAY_GPU_SESSION, connector, chosen.width,
                                      chosen.height,          provider,  0};
        uint32_t error;
        if (send_open(scope, fd, open, chosen, meta, desktop) || !readable(fd))
            result = -1;
        else if (recv(fd, &error, sizeof(error), MSG_TRUNC) != sizeof(error))
            result = fail(EPROTO);
        else if (error)
            result = fail(error);
    }
    if (result) {
        const int error = errno;
        close(fd);
        return fail(error);
    }
    *output = {fd, chosen.width, chosen.height, meta->render_provider};
    return 0;
}

extern "C" int tunix_display_begin_gpu_output(int scope, unsigned connector,
                                              tunix_gpu_output* output,
                                              tunix_display_metadata* meta) {
    return begin_gpu(scope, connector, output, meta, false);
}

extern "C" int tunix_display_present_gpu(const tunix_gpu_output* output, int leaf) {
    if (!output || output->fd < 0 || leaf < 0)
        return fail(EINVAL);
    const tunix_display_gpu_frame request{};
    uint32_t error;
    if (service::control::send(output->fd, &request, sizeof(request), leaf) != sizeof(request) ||
        !readable(output->fd) ||
        recv(output->fd, &error, sizeof(error), MSG_TRUNC) != sizeof(error))
        return fail(EIO);
    return error ? fail(error) : 0;
}

extern "C" int tunix_display_end_gpu(tunix_gpu_output* output) {
    if (!output || output->fd < 0)
        return fail(EINVAL);
    // An empty control record would be indistinguishable from peer closure.
    // Send a one-byte stop packet and wait for the driver's final close after
    // it releases the scanout and retained allocation pins.
    const char stop = 0;
    char byte;
    const int fd = output->fd;
    const bool retired =
        service::control::send(fd, &stop, 1) == 1 && readable(fd) && recv(fd, &byte, 1, 0) == 0;
    close(fd);
    *output = {-1, 0, 0, 0};
    return retired ? 0 : fail(EIO);
}

extern "C" int tunix_display_begin(int scope, unsigned connector, tunix_pixel_output* output) {
    return tunix_display_begin_output(scope, connector, output, nullptr);
}

static int begin_linear(int scope, unsigned connector, tunix_pixel_output* output,
                        tunix_display_metadata* meta, bool desktop) {
    if (!output)
        return fail(EINVAL);
    *output = {};
    int fd = tunix_service_connect(scope, "display", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return -1;
    auto* storage = malloc(sizeof(Lease));
    if (!storage) {
        close(fd);
        return fail(ENOMEM);
    }
    auto* lease = new (storage) Lease(fd);
    if (prepare(*lease, scope, connector, *output, meta, desktop)) {
        const int error = errno;
        lease->~Lease();
        free(lease);
        return fail(error);
    }
    return 0;
}

extern "C" int tunix_display_begin_output(int scope, unsigned connector, tunix_pixel_output* output,
                                          tunix_display_metadata* meta) {
    return begin_linear(scope, connector, output, meta, false);
}

static int write_damage(PresentationSlot& command, uint64_t& sequence, size_t capacity,
                        unsigned width, unsigned height, const tunix_display_damage* damage,
                        size_t count) {
    if (!sequence || count > capacity)
        count = 0; // The bounded command slot always accepts a full-frame update.
    auto* rectangles = reinterpret_cast<Damage*>(&command + 1);
    for (size_t i = 0; i < count; ++i) {
        const Damage rectangle{damage[i].x, damage[i].y, damage[i].width, damage[i].height};
        if (!tunix::display::damage_inside(width, height, rectangle))
            return fail(EINVAL);
        rectangles[i] = rectangle;
    }
    ++sequence;
    command.count = count;
    command.flags = count ? 0 : PresentationSlot::full;
    command.content = sequence;
    __atomic_store_n(&command.sequence, sequence, __ATOMIC_RELEASE);
    return 0;
}

static int submit_staging(Lease&, const tunix_pixel_output&, const tunix_display_damage*, size_t);

extern "C" int tunix_display_submit(tunix_pixel_output* output, const tunix_display_damage* damage,
                                    size_t count, uint64_t* ticket) {
    if (!output || !output->lease || !ticket || (count && !damage))
        return fail(EINVAL);
    auto& lease = *static_cast<Lease*>(output->lease);
    if (lease.failed)
        return fail(EIO);
    if (lease.pending)
        return fail(EBUSY);
    if (lease.sequence == UINT64_MAX)
        return fail(EOVERFLOW);

    if (lease.pool) {
        if (submit_staging(lease, *output, damage, count))
            return -1;
        *ticket = lease.pending = ++lease.sequence;
        return 0;
    }
    if (write_damage(*lease.command, lease.sequence, lease.capacity, lease.width, lease.height,
                     damage, count))
        return -1;
    const auto sequence = lease.sequence;
    lease.pending = sequence;
    if (const int error = lease.event.publish()) {
        lease.failed = true;
        return fail(error);
    }
    *ticket = sequence;
    return 0;
}

extern "C" int tunix_display_reclaim(tunix_pixel_output* output, uint64_t sequence) {
    if (!output || !output->lease || !sequence)
        return fail(EINVAL);
    auto& lease = *static_cast<Lease*>(output->lease);
    if (lease.failed)
        return fail(EIO);
    if (sequence != lease.pending)
        return fail(ESTALE);
    if (lease.pool) {
        if (tunix_display_pool_accept(lease.pool)) {
            lease.failed = true;
            return -1;
        }
        lease.pending = 0;
        return 0;
    }
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return -1;
    const uint64_t deadline =
        uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec + timeout_ms * 1000000ull;
    if (!lease.event.await(sequence, lease.fd, deadline)) {
        lease.failed = true;
        return fail(EIO);
    }
    lease.pending = 0;
    return 0;
}

extern "C" int tunix_display_present(tunix_pixel_output* output, const tunix_display_damage* damage,
                                     size_t count) {
    uint64_t ticket{};
    if (tunix_display_submit(output, damage, count, &ticket))
        return -1;
    return tunix_display_reclaim(output, ticket);
}

extern "C" int tunix_display_end(tunix_pixel_output* output) {
    if (!output || !output->lease)
        return fail(EINVAL);
    auto* lease = static_cast<Lease*>(output->lease);
    if (lease->pool) {
        const int result = tunix_display_pool_end(lease->pool);
        const int error = errno;
        lease->pool = nullptr;
        lease->~Lease();
        free(lease);
        *output = {};
        return result ? fail(error) : 0;
    }
    tunix_display_surface detach{
        1, sizeof(detach), TU_DISPLAY_DETACH, -1, 0, 0, lease->offer.identity, 0};
    tunix_display_mapping(&detach);
    // The driver retires the scanout before closing its end of this session.
    char stop = 0;
    const bool retired = service::control::send(lease->fd, &stop, 1) == 1 && readable(lease->fd) &&
                         recv(lease->fd, &stop, 1, 0) == 0;
    lease->~Lease();
    free(lease);
    *output = {};
    return retired ? 0 : fail(EIO);
}

struct tunix_display_source {
    tunix_display_source* next{};
    tunix_display_pool* pool{};
    uint64_t index{}, sequence{}, identity{};
    uint32_t *pixels{}, stride{};
    size_t capacity{};
    PresentationSlot* command{};
    void* release_page = MAP_FAILED;
    LaneEvent release;

    ~tunix_display_source() {
        if (identity) {
            tunix_display_surface detach{1, sizeof(detach), TU_DISPLAY_DETACH, -1, 0, 0, identity,
                                         0};
            tunix_display_mapping(&detach);
        }
        if (release_page != MAP_FAILED)
            munmap(release_page, page_bytes);
    }
};

struct tunix_display_pool {
    explicit tunix_display_pool(int fd) : group(fd) {}

    Lease group;
    tunix_display_source* sources{};
    uint64_t count{};

    ~tunix_display_pool() {
        while (sources) {
            auto* source = sources;
            sources = source->next;
            source->~tunix_display_source();
            free(source);
        }
    }
};

static int pool_events(tunix_display_pool& pool, uint64_t provider) {
    auto& group = pool.group;
    void** pages[] = {&group.own, &group.peer};
    for (auto page : pages) {
        if (!readable(group.fd))
            return -1;
        service::control::Received event;

        union {
            uint64_t provider;
            tunix_display_offer refusal;
        } reply{};

        const auto n = service::control::receive(group.fd, &reply, sizeof(reply), event);
        if (n == sizeof(reply.refusal) && reply.refusal.error && !event.count)
            return fail(reply.refusal.error);
        if (n != sizeof(uint64_t) || reply.provider != provider || event.count != 1)
            return fail(EPROTO);
        *page = mmap(nullptr, page_bytes, PROT_READ | (page == &group.own ? PROT_WRITE : 0),
                     MAP_SHARED, event.descriptors[0], 0);
        if (*page == MAP_FAILED)
            return -1;
    }
    group.event.bind(static_cast<DirectionalState*>(group.own),
                     static_cast<DirectionalState*>(group.peer));
    return 0;
}

static int begin_pool(int scope, unsigned connector, tunix_display_metadata* meta,
                      tunix_display_pool** result, bool desktop) {
    if (!result || !meta)
        return fail(EINVAL);
    *result = nullptr;
    int fd = tunix_service_connect(scope, "display", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return -1;
    auto* storage = malloc(sizeof(tunix_display_pool));
    if (!storage) {
        close(fd);
        return fail(ENOMEM);
    }
    auto* pool = new (storage) tunix_display_pool(fd);
    tunix_display_connector chosen{};
    uint64_t provider{};
    int error = select_connector(fd, connector, chosen, provider);
    if (!error && !(chosen.enabled & TU_DISPLAY_POOL_AVAILABLE))
        error = fail(ENOTSUP);
    if (!error) {
        if (desktop) {
            chosen.width = meta->width;
            chosen.height = meta->height;
        }
        tunix_display_open open{TU_DISPLAY_POOL_SESSION, connector, chosen.width,
                                chosen.height,           provider,  1};
        error = send_open(scope, fd, open, chosen, meta, desktop);
        if (!error)
            error = pool_events(*pool, provider);
    }
    if (error) {
        const int saved = errno;
        pool->~tunix_display_pool();
        free(pool);
        return fail(saved);
    }
    pool->group.width = chosen.width;
    pool->group.height = chosen.height;
    *result = pool;
    return 0;
}

extern "C" int tunix_display_pool_begin(int scope, unsigned connector, tunix_display_metadata* meta,
                                        tunix_display_pool** result) {
    return begin_pool(scope, connector, meta, result, false);
}

extern "C" int tunix_display_pool_grow(tunix_display_pool* pool, tunix_display_source** result,
                                       uint32_t** pixels, uint32_t* stride) {
    if (!pool || !result || !pixels || !stride)
        return fail(EINVAL);
    auto& group = pool->group;
    if (group.failed)
        return fail(EIO);
    if (group.pending)
        return fail(EBUSY);
    void* storage = malloc(sizeof(tunix_display_source));
    if (!storage)
        return fail(ENOMEM);
    auto* source = new (storage) tunix_display_source{};
    bool synchronized = false;
    const auto enroll = [&]() -> int {
        tunix_display_pool_request request{TU_DISPLAY_POOL_SESSION, pool->count};
        if (service::control::send(group.fd, &request, sizeof(request)) != sizeof(request) ||
            !readable(group.fd))
            return -1;
        tunix_display_linear_offer layout{};
        service::control::Received event;
        const auto n = service::control::receive(group.fd, &layout, sizeof(layout), event);
        const auto& offer = layout.layout.surface;
        if (n == sizeof(offer) && offer.error && !event.count) {
            synchronized = true;
            return fail(offer.error);
        }
        uint64_t offset{};
        if (n != sizeof(layout) || event.count != 1 || !offer.identity ||
            !tunix_display_decode_linear(&layout, n, TU_DISPLAY_LINEAR_SESSION, group.width,
                                         group.height, stride, &offset) ||
            offer.bytes - offer.command_offset < page_bytes)
            return fail(EPROTO);
        source->release_page =
            mmap(nullptr, page_bytes, PROT_READ, MAP_SHARED, event.descriptors[0], 0);
        if (source->release_page == MAP_FAILED)
            return -1;
        tunix_display_surface attach{1, sizeof(attach), TU_DISPLAY_ATTACH, -1, 0, 0, offer.identity,
                                     0};
        if (tunix_display_mapping(&attach))
            return -1;
        source->identity = offer.identity;
        if (attach.bytes != offer.bytes)
            return fail(EPROTO);
        source->command =
            reinterpret_cast<PresentationSlot*>(attach.address + offer.command_offset);
        source->capacity = (offer.bytes - offer.command_offset - sizeof(DirectionalState) -
                            sizeof(PresentationSlot)) /
                           sizeof(Damage);
        source->release.bind(reinterpret_cast<DirectionalState*>(attach.address + attach.bytes -
                                                                 sizeof(DirectionalState)),
                             static_cast<const DirectionalState*>(source->release_page));
        *pixels = reinterpret_cast<uint32_t*>(attach.address + offset);
        return 0;
    };
    if (enroll()) {
        const int saved = errno;
        group.failed = !synchronized;
        source->~tunix_display_source();
        free(source);
        return fail(saved);
    }
    source->pixels = *pixels;
    source->stride = *stride;
    source->pool = pool;
    source->index = pool->count++;
    source->next = pool->sources;
    pool->sources = *result = source;
    return 0;
}

extern "C" int tunix_display_source_ready(tunix_display_source* source) {
    if (!source || source->pool->group.failed)
        return fail(EIO);
    source->release.capture();
    const auto observed = source->release.predicate().expected;
    if (observed > source->sequence)
        return fail(EPROTO);
    return observed == source->sequence;
}

extern "C" int tunix_display_source_submit(tunix_display_source* source,
                                           const tunix_display_damage* damage, size_t count) {
    if (!source || (count && !damage))
        return fail(EINVAL);
    auto& group = source->pool->group;
    const int ready = tunix_display_source_ready(source);
    if (ready < 0)
        return -1;
    if (!ready || group.pending)
        return fail(EBUSY);
    if (group.sequence == UINT64_MAX || source->sequence == UINT64_MAX)
        return fail(EOVERFLOW);
    if (write_damage(*source->command, source->sequence, source->capacity, group.width,
                     group.height, damage, count))
        return -1;
    __atomic_store_n(
        reinterpret_cast<uint64_t*>(uintptr_t(group.own) + TU_DISPLAY_POOL_INDEX_OFFSET),
        source->index, __ATOMIC_RELEASE);
    group.pending = ++group.sequence;
    if (int error = group.event.publish()) {
        group.failed = true;
        return fail(error);
    }
    return 0;
}

extern "C" int tunix_display_pool_accept(tunix_display_pool* pool) {
    if (!pool || !pool->group.pending)
        return fail(EINVAL);
    tunix_pixel_output group{};
    group.lease = &pool->group;
    return tunix_display_reclaim(&group, pool->group.pending);
}

extern "C" int tunix_display_pool_connected(tunix_display_pool* pool) {
    if (!pool || pool->group.failed)
        return 0;
    char byte;
    const auto n = recv(pool->group.fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    return n > 0 || (n < 0 && (errno == EAGAIN || errno == EINTR));
}

extern "C" int tunix_display_pool_end(tunix_display_pool* pool) {
    if (!pool)
        return fail(EINVAL);
    char stop = 0;
    const int fd = pool->group.fd;
    const bool retired =
        service::control::send(fd, &stop, 1) == 1 && readable(fd) && recv(fd, &stop, 1, 0) == 0;
    pool->~tunix_display_pool();
    free(pool);
    return retired ? 0 : fail(EIO);
}

static int submit_staging(Lease& lease, const tunix_pixel_output& out,
                          const tunix_display_damage* damage, size_t count) {
    for (size_t i = 0; i < count; ++i)
        if (!tunix::display::damage_inside(
                out.width, out.height,
                {damage[i].x, damage[i].y, damage[i].width, damage[i].height}))
            return fail(EINVAL);
    auto* source = lease.pool->sources;
    for (; source; source = source->next) {
        const int ready = tunix_display_source_ready(source);
        if (ready < 0)
            return -1;
        if (ready)
            break;
    }
    if (!source) {
        uint32_t *pixels, stride;
        if (tunix_display_pool_grow(lease.pool, &source, &pixels, &stride))
            return -1;
    }
    const tunix_display_damage whole{0, 0, out.width, out.height};
    const bool full = !count || source != lease.last;
    const auto* rectangles = full ? &whole : damage;
    for (size_t i = 0; i < (full ? 1 : count); ++i) {
        const auto& r = rectangles[i];
        for (unsigned y = r.y; y < r.y + r.height; ++y)
            memcpy(source->pixels + size_t(y) * (source->stride / 4) + r.x,
                   out.pixels + size_t(y) * (out.stride / 4) + r.x, size_t(r.width) * 4);
    }
    if (tunix_display_source_submit(source, damage, full ? 0 : count))
        return -1;
    lease.last = source;
    return 0;
}

// The control connection is used only during configuration. Normal frame
// submission continues on the original pool, linear or GPU transport.
static int desktop_control(int scope, void* message, size_t bytes, void* reply, size_t expected,
                           uint64_t& provider) {
    int fd = tunix_service_connect(scope, "display", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return -1;
    const auto exchange = [&]() -> int {
        if (!readable(fd))
            return errno;
        tunix_display_inventory header{};
        const auto n = recv(fd, &header, sizeof(header), MSG_TRUNC);
        if (header.version != 1 || !header.provider ||
            n != ssize_t(sizeof(header) + size_t(header.count) * sizeof(tunix_display_connector)))
            return EPROTO;
        if (provider && provider != header.provider)
            return ESTALE;
        provider = header.provider;
        if (service::control::send(fd, message, bytes) != ssize_t(bytes) || !readable(fd))
            return errno;
        return recv(fd, reply, expected, MSG_TRUNC) == ssize_t(expected) ? 0 : EPROTO;
    };
    int error = exchange();
    close(fd);
    return error ? fail(error) : 0;
}

extern "C" int tunix_display_test_mode(int scope, unsigned connector,
                                       const tunix_display_metadata* meta, int accelerated,
                                       tunix_display_sink* sink) {
    if (!meta || !sink || !(meta->flags & TU_DISPLAY_DESKTOP_MODES))
        return fail(EINVAL);
    tunix_display_checked_open request{
        TU_DISPLAY_DESKTOP_TEST,
        0,
        meta->revision,
        meta->output,
        meta->timing,
        {accelerated ? TU_DISPLAY_GPU_SESSION : TU_DISPLAY_LINEAR_SESSION, connector, meta->width,
         meta->height, meta->provider, 0}};
    if (desktop_control(scope, &request, sizeof(request), sink, sizeof(*sink),
                        request.session.provider))
        return -1;
    if (sink->version != request.version)
        return fail(EPROTO);
    return sink->error ? fail(sink->error) : 0;
}

extern "C" int tunix_display_begin_mode(int scope, unsigned connector,
                                        const tunix_display_metadata* mode, tunix_gpu_output* gpu,
                                        tunix_display_pool** pool, tunix_pixel_output* linear) {
    if (!mode || !(mode->flags & TU_DISPLAY_DESKTOP_MODES) || !mode->width || !mode->height ||
        (gpu ? (pool || linear) : (!pool || !linear)))
        return fail(EINVAL);
    auto selected = *mode;
    if (gpu)
        return begin_gpu(scope, connector, gpu, &selected, true);
    *linear = {};
    if (!begin_pool(scope, connector, &selected, pool, true))
        return 0;
    return errno == ENOTSUP ? begin_linear(scope, connector, linear, &selected, true) : -1;
}

extern "C" int tunix_display_withdraw_desktop(int scope, uint64_t process) {
    tunix_display_revoke_request request{TU_DISPLAY_DESKTOP_REVOKE, 0, 0, process};
    uint32_t status;
    if (desktop_control(scope, &request, sizeof(request), &status, sizeof(status),
                        request.provider))
        return -1;
    return status ? fail(status) : 0;
}

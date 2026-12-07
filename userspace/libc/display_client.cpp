#include "../services/control_packet.hpp"
#include "../services/display/lane_event.hpp"
#include "../services/display/presentation.hpp"
#include <tunix/display_inventory.h>
#include <tunix/display_surface.h>
#include <tunix/ipc.h>
#include <stdlib.h>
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
        close(fd);
    }

    int fd;
    void* own = MAP_FAILED;
    void* peer = MAP_FAILED;
    unsigned width{}, height{};
    tunix_display_offer offer{};
    PresentationSlot* command{};
    size_t capacity{};
    uint64_t sequence{};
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

int select_connector(int fd, unsigned connector, tunix_display_connector& chosen, uint64_t& provider) {
    if (!readable(fd))
        return -1;
    tunix_display_inventory header{};
    const auto bytes = recv(fd, &header, sizeof(header), MSG_PEEK | MSG_TRUNC);
    if (header.version != 1 || !header.provider || connector >= header.count ||
        bytes < 0 || size_t(bytes) != sizeof(header) + size_t(header.count) * sizeof(tunix_display_connector))
        return fail(EPROTO);
    auto* inventory = static_cast<char*>(malloc(bytes));
    if (!inventory)
        return fail(ENOMEM);
    if (recv(fd, inventory, bytes, MSG_TRUNC) != bytes) {
        free(inventory);
        return fail(EPROTO);
    }
    chosen = reinterpret_cast<const tunix_display_connector*>(inventory + sizeof(header))[connector];
    free(inventory);
    if (!chosen.enabled || !chosen.width || !chosen.height || chosen.width > UINT32_MAX / 4)
        return fail(ENODEV);

    provider = header.provider;
    return 0;
}

int prepare(Lease& lease, unsigned connector, tunix_pixel_output& output) {
    tunix_display_connector chosen;
    uint64_t provider;
    if (select_connector(lease.fd, connector, chosen, provider))
        return -1;
    const tunix_display_open open{1, connector, chosen.width, chosen.height, provider, 1};
    if (service::control::send(lease.fd, &open, sizeof(open)) != sizeof(open) ||
        !readable(lease.fd))
        return -1;
    service::control::Received writer;
    auto& offer = lease.offer;
    if (service::control::receive(lease.fd, &offer, sizeof(offer), writer) != sizeof(offer) ||
        offer.version != 1)
        return fail(EPROTO);
    if (offer.error)
        return fail(offer.error);
    if (!offer.identity || writer.count != 1 || offer.command_offset > offer.bytes ||
        offer.bytes - offer.command_offset < page_bytes ||
        (offer.command_offset & (page_bytes - 1)) ||
        uint64_t(chosen.width) * 4 * chosen.height > offer.command_offset)
        return fail(EPROTO);

    if (!readable(lease.fd))
        return -1;
    service::control::Received reader;
    uint64_t identity;
    if (service::control::receive(lease.fd, &identity, sizeof(identity), reader) != sizeof(identity) ||
        identity != offer.identity || reader.count != 1)
        return fail(EPROTO);
    lease.own = mmap(nullptr, page_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, writer.descriptors[0], 0);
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
    output = {reinterpret_cast<uint32_t*>(surface.address), chosen.width, chosen.height,
              chosen.width * 4, &lease};
    return 0;
}
}

extern "C" int tunix_display_begin_gpu(int scope, unsigned connector, tunix_gpu_output* output) {
    if (!output)
        return fail(EINVAL);
    *output = {-1, 0, 0, 0};
    const int fd = tunix_service_connect(scope, "display", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return -1;
    tunix_display_connector chosen{};
    uint64_t provider{};
    int result = select_connector(fd, connector, chosen, provider);
    if (!result) {
        const tunix_display_open open{TU_DISPLAY_GPU_SESSION, connector, chosen.width,
                                      chosen.height, provider, 0};
        uint32_t error;
        if (service::control::send(fd, &open, sizeof(open)) != sizeof(open) || !readable(fd) ||
            recv(fd, &error, sizeof(error), MSG_TRUNC) != sizeof(error))
            result = fail(EPROTO);
        else if (error)
            result = fail(error);
    }
    if (result) {
        const int error = errno;
        close(fd);
        return fail(error);
    }
    *output = {fd, chosen.width, chosen.height, provider};
    return 0;
}

extern "C" int tunix_display_present_gpu(const tunix_gpu_output* output, int leaf) {
    if (!output || output->fd < 0 || leaf < 0)
        return fail(EINVAL);
    const tunix_display_gpu_frame request{};
    uint32_t error;
    if (service::control::send(output->fd, &request, sizeof(request), leaf) != sizeof(request) ||
        !readable(output->fd) || recv(output->fd, &error, sizeof(error), MSG_TRUNC) != sizeof(error))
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
    const bool retired = service::control::send(fd, &stop, 1) == 1 && readable(fd) &&
                         recv(fd, &byte, 1, 0) == 0;
    close(fd);
    *output = {-1, 0, 0, 0};
    return retired ? 0 : fail(EIO);
}

extern "C" int tunix_display_begin(int scope, unsigned connector, tunix_pixel_output* output) {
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
    if (prepare(*lease, connector, *output)) {
        const int error = errno;
        lease->~Lease();
        free(lease);
        return fail(error);
    }
    return 0;
}

extern "C" int tunix_display_present(tunix_pixel_output* output, const tunix_display_damage* damage,
                                      size_t count) {
    if (!output || !output->lease || (count && !damage))
        return fail(EINVAL);
    auto& lease = *static_cast<Lease*>(output->lease);
    if (lease.failed)
        return fail(EIO);
    if (lease.sequence == UINT64_MAX)
        return fail(EOVERFLOW);

    auto& command = *lease.command;
    if (!lease.sequence || count > lease.capacity)
        count = 0; // The bounded command slot always accepts a full-frame update.
    auto* rectangles = reinterpret_cast<Damage*>(&command + 1);
    for (size_t i = 0; i < count; ++i) {
        const Damage rectangle{damage[i].x, damage[i].y, damage[i].width, damage[i].height};
        if (!tunix::display::inside({1, lease.width, lease.height}, rectangle))
            return fail(EINVAL);
        rectangles[i] = rectangle;
    }
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return -1;
    const auto sequence = ++lease.sequence;
    command.count = count;
    command.flags = count ? 0 : PresentationSlot::full;
    command.content = sequence;
    __atomic_store_n(&command.sequence, sequence, __ATOMIC_RELEASE);
    const uint64_t deadline = uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec + timeout_ms * 1000000ull;
    const auto error = lease.event.publish();
    if (error || !lease.event.await(sequence, lease.fd, deadline)) {
        lease.failed = true;
        return fail(error ? error : EIO);
    }
    return 0;
}

extern "C" int tunix_display_end(tunix_pixel_output* output) {
    if (!output || !output->lease)
        return fail(EINVAL);
    auto* lease = static_cast<Lease*>(output->lease);
    tunix_display_surface detach{1, sizeof(detach), TU_DISPLAY_DETACH, -1, 0, 0, lease->offer.identity, 0};
    tunix_display_mapping(&detach);
    // The driver retires the scanout before closing its end of this session.
    char stop = 0;
    const bool retired = service::control::send(lease->fd, &stop, 1) == 1 &&
                         readable(lease->fd) && recv(lease->fd, &stop, 1, 0) == 0;
    lease->~Lease();
    free(lease);
    *output = {};
    return retired ? 0 : fail(EIO);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// This translation unit represents an independent client. Keep device headers
// out of it. The binary offsets also protect older, already installed clients.
#include <kernel/render_resources.hpp>
#include <kernel/retained_display.hpp>
#include <tunix/render.h>
#include <tunix/render_image.h>
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <utility>
#include <initializer_list>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <tunix/driver/render_contract.hpp>
#include <tunix/driver/render_queue.hpp>
#include <tunix/render_selection.h>
#include <cerrno>

#if defined(TU_VIRGL_PROTOCOL) || defined(TU_LINEAR_PROTOCOL)
#error "Shared render headers must not pull in a backend's private protocol"
#endif

// Use real record sockets for the hello, rejection, cursor and packet-size
// tests. Inject interruptions independently before and after publication.
namespace {
using tunix::render::Capabilities;
constexpr Capabilities provider{0x5354414745, 7, TU_RENDER_SHARED_LANE, 0, TU_RENDER_LINEAR_V2};

struct Endpoint {
    int client, peer;
    uint64_t id;
};

Endpoint providers[2];
unsigned interrupt_send{}, interrupt_receive{}, sent{};
}

extern "C" ssize_t render_test_send(int fd, const msghdr* message, int flags) {
    if (interrupt_send) {
        --interrupt_send;
        errno = EINTR;
        return -1;
    }
    ++sent;
    return sendmsg(fd, message, flags);
}

extern "C" ssize_t render_test_bytes(int fd, const void* bytes, size_t size, int flags) {
    iovec payload{const_cast<void*>(bytes), size};
    msghdr message{};
    message.msg_iov = &payload;
    message.msg_iovlen = 1;
    return render_test_send(fd, &message, flags);
}

extern "C" ssize_t render_test_receive(int fd, msghdr* message, int flags) {
    if (interrupt_receive) {
        --interrupt_receive;
        errno = EINTR;
        return -1;
    }
    return recvmsg(fd, message, flags);
}

extern "C" int tunix_service_connect(int scope, const char* name, int flags) {
    assert(scope == TU_RENDER_SCOPE && flags == (SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (!strcmp(name, "render") || !strcmp(name, "render.23"))
        return providers[0].client;
    if (!strcmp(name, "render+23"))
        return providers[1].client;
    errno = ENODEV;
    return -1;
}

extern "C" int render_test_stamp(int fd, int level, int option, void* data, socklen_t* bytes) {
    assert(level == SOL_SOCKET && option == TUNIX_SO_RENDER_PROVIDER && *bytes == sizeof(uint64_t));
    for (auto& endpoint : providers) {
        if (endpoint.client == fd) {
            memcpy(data, &endpoint.id, sizeof(endpoint.id));
            return 0;
        }
    }
    return -1;
}

namespace {
void prepare(Endpoint& endpoint, uint64_t id, const void* record, size_t size) {
    int fds[2];
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds));
    endpoint = {fds[0], fds[1], id};
    tunix_render_opened open{id, 77};
    assert(send(endpoint.peer, &open, sizeof(open), 0) == sizeof(open));
    assert(send(endpoint.peer, record, size, 0) == ssize_t(size));
}

void verify_query(Endpoint& endpoint) {
    tunix_render_request request;
    assert(recv(endpoint.peer, &request, sizeof(request), MSG_TRUNC | MSG_DONTWAIT) ==
           sizeof(request));
    assert(request.sequence == 1 && request.operation == TU_RENDER_IDENTIFY &&
           request.arguments.identify.version == TU_RENDER_PROVIDER_VERSION &&
           request.arguments.identify.size == sizeof(tunix_render_provider));
    close(endpoint.peer);
}

static_assert(sizeof(tunix_render_single) ==
              sizeof(tunix_render_image) + sizeof(tunix_render_plane));

void layouts() {
    // The second plane has ceil(width/2) interleaved chroma samples and
    // ceil(height/2) rows. An allocator may omit padding on the last row.
    tunix_render_plane planes[]{{16, 12, 31}, {64, 10, 18}};
    tunix_render_image view{TU_RENDER_IMAGE_VERSION,
                            sizeof(view) + sizeof(planes),
                            0,
                            0,
                            0,
                            7,
                            3,
                            TU_RENDER_NV12,
                            2,
                            TU_RENDER_MOD_LINEAR,
                            82,
                            TU_RENDER_SAMPLE,
                            TU_RENDER_SNAPSHOT,
                            {129, 711}};
    assert(tunix_render_image_valid(&view, planes));
    --planes[1].bytes;
    assert(!tunix_render_image_valid(&view, planes));
    ++planes[1].bytes;
    planes[1].offset = 46;
    assert(!tunix_render_image_valid(&view, planes));
    planes[1].offset = 64;
    --view.bytes;
    assert(!tunix_render_image_valid(&view, planes));
    ++view.bytes;
    planes[0].stride = UINT64_MAX;
    assert(!tunix_render_image_valid(&view, planes));
    planes[0].stride = 12;
    view.format = TU_RENDER_P010;
    assert(!tunix_render_image_valid(&view, planes));
    // Rounding to a complete chroma pair also applies to 16-bit storage.
    tunix_render_plane wide[]{{0, 16, 46}, {48, 16, 32}};
    assert(tunix_render_image_valid(&view, wide));
    wide[1].offset++;
    assert(!tunix_render_image_valid(&view, wide));
    view.format = TU_RENDER_NV12;
    view.rights |= TU_RENDER_TARGET;
    assert(!tunix_render_image_header(&view));
    view.rights = TU_RENDER_SAMPLE;
    view.ready.sequence = UINT64_MAX;
    assert(!tunix_render_image_header(&view));
    view.flags = 0;
    assert(!tunix_render_image_header(&view));
    view.ready = {};
    assert(tunix_render_image_header(&view));
    view.modifier = 33;
    assert(!tunix_render_image_header(&view));
    view.modifier = TU_RENDER_MOD_PRIVATE;
    ++view.planes;
    assert(!tunix_render_image_header(&view));
    view.format = UINT32_MAX;
    assert(!tunix_render_image_header(&view));
}

void snapshots() {
    // A format valid for storage need not belong to any interchange profile.
    tunix_render_single view{{TU_RENDER_IMAGE_VERSION,
                              sizeof(view),
                              11,
                              23,
                              45,
                              5,
                              2,
                              TU_RENDER_RGB565,
                              1,
                              TU_RENDER_MOD_LINEAR,
                              72,
                              TU_RENDER_SAMPLE,
                              TU_RENDER_SNAPSHOT,
                              {77, 8}},
                             {4, 32, 52}};
    assert(tunix_render_image_valid(&view.image, &view.plane));
    assert(!tunix_render_snapshot_layout(&view));
    constexpr uint32_t formats[]{TU_RENDER_XRGB8888, TU_RENDER_ABGR8888, TU_RENDER_XBGR8888,
                                 TU_RENDER_ARGB8888};
    for (const auto format : formats) {
        view.image.format = format;
        view.image.modifier = TU_RENDER_MOD_LINEAR;
        assert(tunix_render_snapshot_layout(&view) == TU_RENDER_LINEAR_V2);
        view.image.modifier = TU_RENDER_MOD_PRIVATE;
        assert(!tunix_render_snapshot_layout(&view));
    }
    // Packed legacy exchange requires zero offset, a tight stride and the
    // original channel order, even for a correctly authenticated snapshot.
    view.plane.stride = 20;
    assert(!tunix_render_snapshot_layout(&view));
    view.plane.offset = 0;
    assert(tunix_render_snapshot_layout(&view) == TU_RENDER_BGRA8_V1);
    view.image.flags = TU_RENDER_QUEUED_SNAPSHOT;
    assert(tunix_render_snapshot_layout(&view) == TU_RENDER_BGRA8_ACQUIRE);
    assert(!tunix_render_slot_layout(&view));
    view.image.flags = TU_RENDER_PRESENTATION_SLOT;
    assert(!tunix_render_snapshot_layout(&view));
    assert(tunix_render_slot_layout(&view) == TU_RENDER_BGRA8_ACQUIRE);
    // Storage order and alpha interpretation are independently negotiated.
    // No additional format is projected as a completed legacy BGRA image.
    for (const auto& [format, layout] : {std::pair{TU_RENDER_XRGB8888, TU_RENDER_BGRX8_ACQUIRE},
                                         std::pair{TU_RENDER_ABGR8888, TU_RENDER_RGBA8_ACQUIRE},
                                         std::pair{TU_RENDER_XBGR8888, TU_RENDER_RGBX8_ACQUIRE}}) {
        auto packed = view;
        packed.image.format = format;
        assert(tunix_render_slot_layout(&packed) == layout);
        assert(!tunix_render_same_layout(&view, &packed));
        packed.image.flags = TU_RENDER_QUEUED_SNAPSHOT;
        assert(tunix_render_snapshot_layout(&packed) == layout);
        packed.image.flags = TU_RENDER_SNAPSHOT;
        assert(!tunix_render_snapshot_layout(&packed));
    }
    auto next = view;
    next.image.flags = TU_RENDER_QUEUED_SNAPSHOT;
    ++next.image.ready.sequence;
    ++next.image.allocation;
    assert(tunix_render_same_layout(&view, &next));
    next.plane.stride += 4;
    assert(!tunix_render_same_layout(&view, &next));
    next.plane = view.plane;
    --next.plane.bytes;
    assert(!tunix_render_same_layout(&view, &next));
    view.image.format = TU_RENDER_RGB565;
    next.plane = view.plane;
    assert(!tunix_render_same_layout(&view, &next));
    assert(!tunix_render_slot_layout(&view));
    view.image.flags = TU_RENDER_QUEUED_SNAPSHOT;
    assert(tunix_render_image_valid(&view.image, &view.plane));
    assert(!tunix_render_snapshot_layout(&view));
    view.image.format = TU_RENDER_ARGB8888;
    view.image.modifier = TU_RENDER_MOD_LINEAR;
    assert(!tunix_render_image_valid(&view.image, &view.plane));
    view.image.modifier = TU_RENDER_MOD_PRIVATE;
    view.image.rights |= TU_RENDER_TARGET;
    assert(!tunix_render_image_valid(&view.image, &view.plane));
    view.image.rights = TU_RENDER_SAMPLE;
    view.image.flags |= TU_RENDER_SNAPSHOT;
    assert(!tunix_render_image_valid(&view.image, &view.plane));
    view.image.flags = TU_RENDER_SNAPSHOT;
    view.image.format = TU_RENDER_ABGR8888;
    assert(!tunix_render_snapshot_layout(&view));
    view.image.modifier = TU_RENDER_MOD_LINEAR;
    view.image.grant = 0;
    assert(!tunix_render_snapshot_layout(&view));
    view.image.grant = 23;
    view.image.flags = 0;
    view.image.ready = {};
    assert(tunix_render_image_valid(&view.image, &view.plane));
    assert(!tunix_render_snapshot_layout(&view));
}

void grants() {
    using namespace kernel::device;
    kernel::pci::message_table::Bar bars[6]{};
    bars[3] = {0x10000, true, 0x820000000ull};
    RenderResources resources{true, false, {}};
    assert(resources.valid(bars, 4096, true, false));
    assert(!resources.valid(bars, 4096, false, true));
    resources.dma = true;
    assert(!resources.valid(bars, 4096, true, false));
    assert(resources.valid(bars, 4096, true, true));

    // Independently negotiated, cache-limited subrange of a retained BAR.
    auto& aperture = resources.aperture;
    aperture = {bars[3].base + 0x4000, 0xc000, 3, RenderAperture::write_combining};
    resources.dma = false;
    assert(resources.valid(bars, 4096, true, false));
    assert(!aperture.overlaps(bars, 3, 0, 0x4000));
    assert(aperture.overlaps(bars, 3, 0, 0x4001));
    assert(aperture.overlaps(bars, 3, 0xffff, 1));
    assert(!aperture.overlaps(bars, 2, 0xffff, 1));
    assert(aperture.permits(TU_RENDER_WINDOW_OFFER_WC));
    assert(!aperture.permits(TU_RENDER_WINDOW_OFFER_WB));
    aperture.bytes++;
    assert(!aperture.valid(bars, 4096));
    aperture.bytes = 0xd000;
    assert(!aperture.valid(bars, 4096));
    aperture.bytes = 0xc000;
    bars[3].memory = false;
    assert(!aperture.valid(bars, 4096));
    bars[3] = {UINT64_MAX, true, aperture.base};
    assert(!aperture.valid(bars, 4096));
}

// Independent retained displays may have different backend implementations.
// Catalog position and boot owner selection must not substitute for identity.
void retained_outputs() {
    using namespace kernel;
    using namespace kernel::device;
    RetainedDisplays catalog;
    DevicePolicy a{.id = 73}, b{.id = 99};
    RetainedDisplay busy, ready, duplicate;
    busy.device = {7, 39};
    ready.device = {7, 2};
    duplicate.device = busy.device;
    auto grant = [](RetainedDisplay&, user::Process&) -> long { return -TU_EPERM; };
    auto blocked = [](RetainedDisplay&) -> long { return -TU_EBUSY; };
    auto available = [](RetainedDisplay&) -> long { return 0; };
    assert(catalog.add(busy, a, "/first", blocked, grant));
    assert(catalog.add(ready, b, "/second", available, grant));
    assert(!catalog.add(duplicate, b, "/second", available, grant));

    service_policy::DeviceRule allowed[]{{&a}, {&b}};
    service_policy::Profile profile{
        .role = service_image::Role::gpu_driver, .devices = allowed, .device_count = 2};
    assert(catalog.count() == 2 && catalog.count(&profile) == 2);
    service_policy::Launch launch{};
    service_instance::DeviceIdentity id{};
    assert(catalog.select(profile, id, launch, 1) == -TU_EBUSY && id.empty());
    assert(!catalog.select(profile, id, launch, 2) && id == ready.device);
    assert(launch.device_policy == b.id && !strcmp(launch.executable, "/second"));
    id = {};
    assert(!catalog.select(profile, id, launch, 0) && id == ready.device);
    id = busy.device;
    assert(catalog.select(profile, id, launch, 0) == -TU_EBUSY && id == busy.device);
    assert(catalog.select(profile, id, launch, 2) == -TU_EINVAL && id == busy.device);
    ++id.epoch;
    assert(catalog.select(profile, id, launch, 0) == -TU_ENODEV && !catalog.find(id));
    profile.device_count = 1;
    assert(catalog.count(&profile) == 1 && !catalog.find(ready.device, &profile));
    id = {};
    assert(catalog.select(profile, id, launch, 0) == -TU_EAGAIN && id.empty());
    assert(catalog.select(profile, id, launch, 2) == -TU_ENODEV && id.empty());
    id = ready.device;
    assert(catalog.select(profile, id, launch, 0) == -TU_ENODEV && id == ready.device);
    profile.role = service_image::Role::nic_driver;
    assert(!catalog.count(&profile) && !catalog.find(busy.device, &profile));
}

void identify() {
    tunix_render_request request{1, TU_RENDER_IDENTIFY, 0, {}};
    tunix_render_provider record{};
    request.arguments.identify = {TU_RENDER_PROVIDER_VERSION, sizeof(record)};
    assert(!provider.identify(request, 99, 77, record));
    assert(record.protocol == provider.protocol && record.revision == 7);
    request.arguments.identify.size--;
    assert(provider.identify(request, 23, 77, record) == EPROTONOSUPPORT);
    request.arguments.identify.size++;
    request.arguments.identify.version++;
    assert(provider.identify(request, 23, 77, record) == EPROTONOSUPPORT);
    request.sequence++;
    assert(provider.identify(request, 23, 77, record) == EINVAL);

    tunix_render_provider selected{};
    assert(tunix_render_connect(23, 99, &selected) == -1 && errno == EINVAL);
    assert(tunix_render_connect(0, 0, nullptr) == -1 && errno == EINVAL);
    const tunix_render_completion old{1, EINVAL, 0};
    prepare(providers[0], 23, &old, sizeof(old));
    prepare(providers[1], 99, &record, sizeof(record));
    interrupt_send = interrupt_receive = 1;
    sent = 0;
    int fd = tunix_render_connect(0, 0, &selected);
    assert(!interrupt_send && !interrupt_receive && sent == 2);
    assert(fd == providers[1].client && selected.provider == 99 && selected.revision == 7);
    close(fd);
    for (auto& endpoint : providers)
        verify_query(endpoint);
    assert(tunix_render_connect(0, 99, &selected) < 0 && errno == ENODEV);

    // Neither an unversioned exact endpoint nor a well-formed reply for
    // another provider may cause automatic substitution.
    prepare(providers[0], 23, &old, sizeof(old));
    assert(tunix_render_connect(23, 0, &selected) == -1 && errno == EPROTONOSUPPORT);
    verify_query(providers[0]);
    prepare(providers[0], 23, &record, sizeof(record));
    assert(tunix_render_connect(23, 0, &selected) == -1 && errno == EPROTO);
    verify_query(providers[0]);
    record.provider = 23;
    prepare(providers[0], 23, &record, sizeof(record) - 1);
    assert(tunix_render_connect(23, 0, &selected) == -1 && errno == EPROTO);
    verify_query(providers[0]);
}

// Reply with several copies of a pipe writer. EOF on the reader proves the
// client dropped every installed FD, including one in the CMSG padding.
void completion(tunix_render_completion result, size_t size, unsigned writers, bool want_fd,
                bool valid) {
    int sockets[2], pipe_fd[2];
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sockets));
    assert(!pipe2(pipe_fd, O_NONBLOCK));

    struct {
        tunix_render_completion result;
        uint64_t extra;
    } record{result, 0};

    assert(size <= sizeof(record) && writers <= 3);
    iovec payload{&record, size};
    msghdr message{};
    message.msg_iov = &payload;
    message.msg_iovlen = 1;
    alignas(cmsghdr) unsigned char control[CMSG_SPACE(3 * sizeof(int))]{};
    if (writers) {
        message.msg_control = control;
        message.msg_controllen = CMSG_SPACE(writers * sizeof(int));
        auto* header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(writers * sizeof(int));
        for (unsigned i = 0; i < writers; ++i)
            memcpy(CMSG_DATA(header) + i * sizeof(int), &pipe_fd[1], sizeof(int));
    }
    assert(sendmsg(sockets[1], &message, 0) == ssize_t(size));
    close(pipe_fd[1]);

    const tunix_render_request request{2, TU_RENDER_NEW_TEXTURE, 0, {}};
    tunix_render_completion reply{};
    int output = -1;
    sent = 0;
    interrupt_send = interrupt_receive = 1;
    const int rc = tunix_render_exchange(sockets[0], &request, sizeof(request), -1, &reply,
                                         want_fd ? &output : nullptr);
    assert(!interrupt_send && !interrupt_receive && sent == 1);
    if (valid) {
        assert(!rc && reply.error == result.error && reply.name == result.name);
        if (want_fd && !result.error) {
            assert(output >= 0 && fcntl(output, F_GETFD) == FD_CLOEXEC);
            close(output);
        } else {
            assert(output == -1);
        }
    } else {
        assert(rc == -1 && errno == EPROTO && output == -1);
    }
    char byte;
    assert(!read(pipe_fd[0], &byte, 1));
    close(pipe_fd[0]);
    close(sockets[0]);
    close(sockets[1]);
}

void exchanges() {
    constexpr tunix_render_completion ok{2, 0, 1}, failed{2, ENOMEM, 0};
    completion(ok, sizeof(ok), 1, true, true);
    completion(ok, sizeof(ok), 0, false, true);
    completion(failed, sizeof(ok), 0, true, true);
    completion(failed, sizeof(ok), 1, true, false);
    completion(ok, sizeof(ok), 1, false, false);
    completion(ok, sizeof(ok), 0, true, false);
    completion(ok, sizeof(ok), 2, true, false);
    completion(ok, sizeof(ok), 3, true, false);
    completion(ok, sizeof(ok) + 1, 1, true, false);
    completion(ok, sizeof(ok) - 1, 1, true, false);
    completion({3, 0, 0}, sizeof(ok), 1, true, false);
}
}

static_assert(sizeof(tunix_render_opened) == 16);
static_assert(sizeof(tunix_render_request) == 72);
static_assert(offsetof(tunix_render_request, arguments) == 16);
static_assert(sizeof(tunix_render_completion) == 16);
static_assert(sizeof(tunix_render_allocation) == 40);
static_assert(TU_RENDER_FENCE == 1 && TU_RENDER_LANE == 6 && TU_RENDER_DOWNLOAD == 10);

static unsigned doorbells;

extern "C" int tunix_render_queue_kick(uint64_t identity) {
    assert(identity == 7);
    ++doorbells;
    return 0;
}

namespace {
// Model both halves of one queue at the 32-bit boundary. The SQ head
// acknowledges receipt, but the client cannot reuse a credit until it
// reads the CQ record. Notification interest is independent of both.
void queue_edges() {
    namespace ring = tunix::render::ring;
    tunix_render_cursor client{}, driver{};
    tunix::render::detail::SubmissionQueue server{};
    auto& q = server.queue;
    q.local = &driver;
    q.peer = &client;
    q.identity = 7;
    q.capacity = 4;
    const uint64_t start = UINT32_MAX - 1;
    q.sent = driver.published = driver.consumed = client.consumed = client.published = start;
    assert(server.drained());

    client.armed = 1;
    client.published += q.capacity;
    uint64_t available;
    assert(server.available(available) && available == q.capacity);
    for (unsigned i = 0; i < q.capacity; ++i) {
        assert(ring::index(q, q.sent) == (start + i) % q.capacity);
        ++q.sent;
        assert(server.publish() && doorbells == 1);
    }
    assert(!server.drained() && server.available(available) && !available);
    ++client.published;
    assert(!server.available(available)); // Unread completions still fill the ring.
    client.consumed = q.sent;
    assert(server.available(available) && available == 1);
    ++q.sent;
    assert(server.publish() && doorbells == 2);

    client.armed = 0;
    client.consumed = q.sent;
    ++client.published;
    ++q.sent;
    assert(server.publish() && doorbells == 2);
    client.consumed = q.sent + 1;
    assert(!server.available(available)); // Unissued credits cannot be returned.
    client.consumed = q.sent;
    client.published = q.sent - 1;
    assert(!server.available(available)); // The tail cannot retreat.
}

// Decode a v1 transfer as an independent wire peer would. The layout of
// backend-specific arguments must never move the generic transfer offset.
void legacy_packet() {
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
    tunix_render_request message{};
    message.sequence = 0x100000002;
    message.operation = TU_RENDER_DOWNLOAD;
    message.arguments.transfer = {{1, 2, 3, 4, 5}, 0, 0x102030405060708};
    assert(send(pair[0], &message, sizeof(message), 0) == sizeof(message));
    uint32_t words[18]{};
    assert(recv(pair[1], words, sizeof(words), MSG_TRUNC) == sizeof(words));
    const uint32_t expected[18]{2, 1, 10, 0, 1, 2, 3, 4, 5, 0, 0x05060708, 0x01020304};
    assert(!memcmp(words, expected, sizeof(words)));
    close(pair[1]);
    close(pair[0]);
}
}

int main() {
    queue_edges();
    legacy_packet();
    grants();
    retained_outputs();
    layouts();
    snapshots();
    identify();
    exchanges();
    puts("render portability passed");
}

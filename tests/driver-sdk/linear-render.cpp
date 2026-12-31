// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Render-only qualification driver built against the public SDK. No command
// queue, MMIO, scanout or private graphics API is needed to share CPU images.
#include <tunix/driver/render_server.hpp>
#include <tunix/driver/render_budget.hpp>
#include <tunix/device.h>
#include <tunix/render_linear.h>
#include <tunix/render_memory.h>
#include <sys/stat.h>
#include <stdio.h>

namespace {
using namespace tunix::render;
static_assert(sizeof(tunix_linear_request) == sizeof(tunix_render_request));

class Linear {
    struct Storage {
        uint64_t id;
        int pixels, watch;
        Storage* next;
    };

    Storage* first_{};
    RenderBudget budget_;
    static constexpr int sealed = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;

    int publish(const tunix_linear_request& a, uint64_t context, int input, Reply& reply) {
        tunix_render_single view{{TU_RENDER_IMAGE_VERSION,
                                  sizeof(view),
                                  0,
                                  0,
                                  0,
                                  a.width,
                                  a.height,
                                  a.format,
                                  1,
                                  TU_RENDER_MOD_LINEAR,
                                  a.bytes,
                                  TU_RENDER_SAMPLE,
                                  TU_RENDER_SNAPSHOT,
                                  {context, a.sequence}},
                                 a.plane};
        if (a.flags || a.padding || !tunix_render_image_valid(&view.image, &view.plane) ||
            (a.format != TU_RENDER_ARGB8888 && a.format != TU_RENDER_XRGB8888 &&
             a.format != TU_RENDER_ABGR8888 && a.format != TU_RENDER_XBGR8888))
            return EINVAL;
        // Check the seals before the size. A sealed reference keeps the exact
        // pixel storage alive without mapping it in this process.
        const int mask = fcntl(input, F_GET_SEALS);
        struct stat stat{};
        if (mask < 0 || (mask & sealed) != sealed || fstat(input, &stat) || stat.st_size < 0 ||
            uint64_t(stat.st_size) != a.bytes)
            return EINVAL;
        reply.fd = ioctl(0, TU_RENDER_CREATE_IMAGE, &view);
        if (reply.fd < 0 || ioctl(reply.fd, TU_RENDER_DESCRIBE_IMAGE, &view))
            return errno;
        if (int error = budget_.acquire(sizeof(Storage)))
            return error;
        auto* record = static_cast<Storage*>(malloc(sizeof(Storage)));
        const int pixels = record ? fcntl(input, F_DUPFD_CLOEXEC, 0) : -1;
        const int watch = pixels < 0 ? -1 : ioctl(reply.fd, TU_RENDER_WATCH, nullptr);
        if (watch < 0 ||
            tunix_fd_rights_limit(pixels, TU_RIGHT_MAP_READ | TU_RIGHT_TRANSFER | TU_RIGHT_STAT)) {
            const int error = record ? errno : ENOMEM;
            if (pixels >= 0)
                close(pixels);
            if (watch >= 0)
                close(watch);
            free(record);
            budget_.release(sizeof(Storage));
            return error;
        }
        reply.allocation = view.image.allocation;
        reply.watch = watch;
        *record = {reply.allocation, pixels, watch, first_};
        first_ = record;
        return 0;
    }

    int sample(int leaf, Reply& reply) {
        struct {
            tunix_render_image_source source;
            tunix_render_single view;
        } query{{leaf, 0}, {}};

        query.view.image.version = TU_RENDER_IMAGE_VERSION;
        query.view.image.size = sizeof(query.view);
        if (ioctl(0, TU_RENDER_IMPORT_IMAGE, &query))
            return errno;
        if (tunix_render_snapshot_layout(&query.view) != TU_RENDER_LINEAR_V2)
            return ENOTSUP;
        for (auto* record = first_; record; record = record->next) {
            if (record->id == query.view.image.allocation) {
                reply.fd = fcntl(record->pixels, F_DUPFD_CLOEXEC, 0);
                return reply.fd < 0 ? errno : 0;
            }
        }
        return ESTALE;
    }

public:
    using Client = Channel<uint64_t>;

    Capabilities capabilities() const {
        return {TU_LINEAR_PROTOCOL, TU_LINEAR_REVISION, TU_RENDER_QUEUES, TU_RENDER_LINEAR_V2,
                TU_RENDER_LINEAR_V2};
    }

    uint32_t batch_limit() const {
        return 0;
    }

    size_t context_bytes() const {
        return 0;
    }

    bool open(Client&) {
        return true;
    }

    bool disconnect(Client&, int) {
        return true;
    }

    bool queueable(const tunix_render_request& packet) const {
        return packet.operation == TU_RENDER_FENCE;
    }

    bool submit(Client& client, int, const tunix_render_request& packet, int input, bool room,
                Reply& reply) {
        const auto a = __builtin_bit_cast(tunix_linear_request, packet);
        // This CPU provider has no asynchronous hardware work. All previous
        // exports have already published immutable pixels by this point.
        if (queueable(packet) && input < 0)
            reply.done.error = 0;
        if (input < 0)
            return true;
        if (a.operation == TU_LINEAR_EXPORT)
            reply.done.error = room ? publish(a, client.context, input, reply) : ENOMEM;
        if (a.operation == TU_LINEAR_IMPORT && !a.width && !a.height && !a.format && !a.flags &&
            !a.plane.offset && !a.plane.stride && !a.plane.bytes && !a.bytes && !a.padding)
            reply.done.error = sample(input, reply);
        return true;
    }

    void retire(uint64_t id) {
        for (auto** link = &first_; *link; link = &(*link)->next) {
            auto* record = *link;
            if (record->id != id)
                continue;
            *link = record->next;
            close(record->watch);
            close(record->pixels);
            free(record);
            budget_.release(sizeof(Storage));
            return;
        }
        _exit(1);
    }
};

bool operate(unsigned op) {
    tunix_device_request req{};
    req.version = TUNIX_DEVICE_VERSION;
    req.size = sizeof(req);
    req.operation = op;
    return !ioctl(0, TUNIX_DEVICE_IOCTL, &req);
}

// The ledger is independent of the optional hardware grants. Probe through
// the active operating FD so an invalid role or lifecycle cannot mask a leak.
bool unsupported(unsigned command, unsigned op) {
    tunix_display_surface surface{1, sizeof(surface), op, -1, 0, 0, 0, 0};
    return ioctl(0, command, &surface) == -1 && errno == ENOTSUP;
}
}

extern "C" int main(int argc, char** argv) {
    if (argc != 3 || strcmp(argv[1], "--service-device") || tunix_service_role() != TU_ROLE_GPU)
        return 77;
    const uint64_t id = strtoull(argv[2], nullptr, 10);
    if (!id || !operate(TUNIX_DEVICE_PREPARE) || !operate(TUNIX_DEVICE_ACTIVATE))
        return 1;
    // No device I/O. Even an authenticated peer cannot ask for DMA, a window
    // or a primary display in this test profile.
    if (!unsupported(TU_DISPLAY_SURFACE_IOCTL, TU_DISPLAY_ALLOCATE) ||
        !unsupported(TU_DISPLAY_SURFACE_IOCTL, TU_DISPLAY_PRIVATE_ALLOCATE) ||
        !unsupported(TU_RENDER_WINDOW_IOCTL, TU_RENDER_WINDOW_INFO) ||
        !unsupported(TU_RENDER_WINDOW_IOCTL, TU_RENDER_WINDOW_TRANSFER) ||
        !unsupported(TU_RENDER_WINDOW_IOCTL, TU_RENDER_PRIVATE))
        return 1;
    const int listener =
        tunix_service_listen(3, "render", SOCK_SEQPACKET | SOCK_NONBLOCK, UINT32_MAX);
    if (listener < 0 || close(3) || tunix_cap_enter())
        return 1;
    const char ready = 1;
    if (write(5, &ready, 1) != 1)
        return 1;
    close(5);
    Linear provider;
    // Prove that common code doesn't narrow provider-local context IDs.
    tunix::render::serve(provider, 0, listener, id, UINT32_MAX);
    return 1;
}

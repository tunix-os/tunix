// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <dirent.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <tunix/display_surface.h>
#include <tunix/event.h>
#include <tunix/render_selection.h>
#include "render_queue.h"
#include <tunix/virgl.h>

/* Exercise the public transport independently of Mesa. In particular, a
 * writable copy of the retirement word must confer no rights on the GPU. */
struct RenderProbe {
    int fd;
    uint64_t sequence;
};

static int render_request(struct RenderProbe* p, struct tunix_virgl_request request,
                          unsigned expected, unsigned* value, int* descriptor) {
    request.sequence = ++p->sequence;
    struct tunix_render_completion reply;
    CHECK(!tunix_render_exchange(p->fd, &request, sizeof(request), -1, &reply, descriptor));
    CHECK(reply.error == expected);
    if (value)
        *value = reply.name;
    return 0;
}

/* Cross a page boundary partway through the first row. The texture, the
 * source and the destination have different widths. A packed transfer
 * must work at a nonzero offset and a padded one must leave gaps alone. */
static int probe_pixel_stride(struct RenderProbe* p, volatile uint32_t* pixels, size_t page) {
    struct tunix_virgl_request r = {.operation = TU_RENDER_VIRGL_IMAGE};
    // PIPE_TEXTURE_2D, R8G8B8A8_UNORM, SAMPLER_VIEW.
    r.arguments.image = (struct tunix_virgl_image){2, 67, 1u << 3, 7, 4, 1, 1, 0, 0, 0};
    unsigned name;
    CHECK(!render_request(p, r, 0, &name, NULL));

    const size_t start = page / sizeof(*pixels) - 2;
    for (unsigned pass = 0; pass < 2; ++pass) {
        unsigned src = pass ? 8 : 5, dst = pass ? 5 : 8;
        const uint32_t pattern = 0x78123400 + pass * 32;
        for (unsigned y = 0; y < 3; ++y)
            for (unsigned x = 0; x < 5; ++x)
                pixels[start + y * src + x] = pattern + y * 5 + x;
        r.operation = TU_RENDER_VIRGL_WRITE_DIRECT;
        r.arguments.box = (struct tunix_virgl_box){
            {name, 1, 1, 5, 3}, src * sizeof(*pixels), start * sizeof(*pixels), 0, 0};
        CHECK(!render_request(p, r, 0, NULL, NULL));
        for (size_t i = start - 1; i <= start + 3 * dst; ++i)
            pixels[i] = 0xdeadbeef;
        r.operation = TU_RENDER_VIRGL_READ_DIRECT;
        r.arguments.box.stride = dst * sizeof(*pixels);
        CHECK(!render_request(p, r, 0, NULL, NULL));
        CHECK(pixels[start - 1] == 0xdeadbeef && pixels[start + 3 * dst] == 0xdeadbeef);
        for (unsigned y = 0; y < 3; ++y)
            for (unsigned x = 0; x < dst; ++x)
                CHECK(pixels[start + y * dst + x] == (x < 5 ? pattern + y * 5 + x : 0xdeadbeef));
    }
    r.operation = TU_RENDER_VIRGL_RELEASE;
    r.arguments.name = name;
    CHECK(!render_request(p, r, 0, NULL, NULL));
    return 0;
}

/* Switch the pixel lane between resources, then between direct and copied
 * transfers. The last transfer stays attached across the caller's revoke. */
static int probe_transfer(struct RenderProbe* p, void* lane, volatile uint32_t* pixels, size_t page,
                          unsigned* remaining) {
    unsigned names[2];
    for (unsigned i = 0; i < 2; ++i) {
        struct tunix_virgl_request r = {.operation = TU_RENDER_VIRGL_IMAGE};
        // PIPE_BUFFER, R8_UNORM, VERTEX_BUFFER.
        r.arguments.image = (struct tunix_virgl_image){0, 64, 1u << 4, page, 1, 1, 1, 0, 0, 0};
        CHECK(!render_request(p, r, 0, &names[i], NULL));
        r.operation = i ? TU_RENDER_VIRGL_WRITE_DIRECT : TU_RENDER_VIRGL_QUEUE_UPLOAD;
        r.arguments.box = (struct tunix_virgl_box){{names[i], 0, 0, 4, 1}, 0, page, 0, 0};
        pixels[page / 4] = 0xabcdef00 + i;
        CHECK(!render_request(p, r, 0, NULL, NULL));
        if (!i) {
            struct tunix_virgl_request wait = {.operation = TU_RENDER_VIRGL_WAIT};
            wait.arguments.wait.sequence = p->sequence;
            wait.arguments.wait.block = 1;
            CHECK(!render_request(p, wait, 0, NULL, NULL));
        }
    }

    struct tunix_virgl_request r = {.operation = TU_RENDER_VIRGL_READ_DIRECT};
    r.arguments.box = (struct tunix_virgl_box){{names[0], 0, 0, 4, 1}, 0, 2 * page - 3, 0, 0};
    CHECK(!render_request(p, r, EINVAL, NULL, NULL));
    r.arguments.box.offset = page;
    CHECK(!render_request(p, r, 0, NULL, NULL) && pixels[page / 4] == 0xabcdef00);
    // Keep a queued upload below a different readback. The second transfer
    // must use its offset relative to its own attachment, even after a switch.
    pixels[0] = 0xabcdef01;
    struct tunix_virgl_request write = {.operation = TU_RENDER_VIRGL_QUEUE_UPLOAD};
    write.arguments.box = (struct tunix_virgl_box){{names[1], 0, 0, 4, 1}, 0, 0, 0, 0};
    CHECK(!render_request(p, write, 0, NULL, NULL));
    r.arguments.box.offset = page + 12;
    CHECK(!render_request(p, r, 0, NULL, NULL));
    CHECK(pixels[page / 4 + 3] == 0xabcdef00 && pixels[0] == 0xabcdef01);
    r.arguments.box = (struct tunix_virgl_box){{names[1], 0, 0, 4, 1}, 0, 4, 0, 0};
    CHECK(!render_request(p, r, 0, NULL, NULL) && pixels[1] == 0xabcdef01);

    r.operation = TU_RENDER_VIRGL_READ_BOX;
    r.arguments.box.rect.name = names[0];
    r.arguments.box.offset = 0;
    CHECK(!render_request(p, r, 0, NULL, NULL) && *(uint32_t*)lane == 0xabcdef00);
    r.operation = TU_RENDER_VIRGL_READ_DIRECT;
    r.arguments.box.offset = page;
    CHECK(!render_request(p, r, 0, NULL, NULL));
    r.operation = TU_RENDER_VIRGL_RELEASE;
    r.arguments.name = names[0];
    CHECK(!render_request(p, r, 0, NULL, NULL));
    r.operation = TU_RENDER_VIRGL_READ_DIRECT;
    r.arguments.box = (struct tunix_virgl_box){{names[1], 0, 0, 4, 1}, 0, page, 0, 0};
    CHECK(!render_request(p, r, 0, NULL, NULL) && pixels[page / 4] == 0xabcdef01);
    // Withdraw immediately after enqueue. The device may still own the tile.
    r.operation = TU_RENDER_VIRGL_QUEUE_UPLOAD;
    CHECK(!render_request(p, r, 0, NULL, NULL));
    *remaining = names[1];
    return 0;
}

static struct tunix_virgl_request coherent_buffer(unsigned bytes) {
    // VirGL PIPE_BUFFER, R8_UNORM, VERTEX_BUFFER, persistent + coherent.
    struct tunix_virgl_request r = {.operation = TU_RENDER_VIRGL_STORAGE};
    r.arguments.image = (struct tunix_virgl_image){0, 64, 1u << 4, bytes, 1, 1, 1, 0, 0, 6};
    return r;
}

/* The fixture supplies the configured BAR size. Two grants just over half
 * the window cannot coexist. Denial must leave the first mapping live and
 * its retirement must return enough space for another grant. */
static int probe_pressure(struct RenderProbe* p, void* lane, size_t aperture, int abandon) {
    CHECK(aperture >= 2 * (size_t)getpagesize() && aperture <= INT32_MAX);
    const struct tunix_virgl_request allocate = coherent_buffer(aperture / 2 + 1);
    for (unsigned i = 0; i < 2; ++i) {
        unsigned name;
        CHECK(!render_request(p, allocate, 0, &name, NULL));
        uint64_t identity;
        memcpy(&identity, lane, sizeof(identity));
        struct tunix_display_surface map = {1, sizeof(map), TU_DISPLAY_ATTACH, -1,
                                            0, 0,           identity,          0};
        CHECK(!tunix_display_mapping(&map) && map.bytes > aperture / 2);
        volatile uint8_t* pixels = (volatile uint8_t*)(uintptr_t)map.address;
        CHECK(!pixels[0] && !pixels[map.bytes - 1]);
        pixels[map.bytes - 1] = 0x5a;
        __asm__ volatile("sfence" ::: "memory");
        CHECK(!render_request(p, allocate, ENOMEM, NULL, NULL));
        CHECK(pixels[map.bytes - 1] == 0x5a);
        if (abandon)
            return 0; // Exit with both the resource and its writable mapping still live.
        struct tunix_virgl_request release = {.operation = TU_RENDER_VIRGL_RELEASE};
        release.arguments.name = name;
        CHECK(!render_request(p, release, 0, NULL, NULL));
        CHECK(pixels[map.bytes - 1] != 0x5a);
    }
    // Hold the entire aperture while a second connection creates a context.
    // A private upload can use staging, but GL must still see the right
    // attribute value. The persistent grant must stay live throughout.
    unsigned name;
    CHECK(!render_request(p, coherent_buffer(aperture), 0, &name, NULL));
    CHECK(!setenv("GALLIUM_DRIVER", "virpipe", 1));
    EGLDisplay display =
        eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    CHECK(display && eglInitialize(display, NULL, NULL));
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE};
    const EGLint ctx[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglBindAPI(EGL_OPENGL_ES_API));
    CHECK(eglChooseConfig(display, attrs, &config, 1, &count) && count);
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx);
    CHECK(context && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
    CHECK(!probe_fragment_location());
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroyContext(display, context) && eglTerminate(display));
    CHECK(!render_request(p, coherent_buffer(getpagesize()), ENOMEM, NULL, NULL));
    struct tunix_virgl_request release = {.operation = TU_RENDER_VIRGL_RELEASE};
    release.arguments.name = name;
    CHECK(!render_request(p, release, 0, NULL, NULL));
    puts("VA aperture recovery and upload fallback passed");
    return 0;
}

static int probe_mapping(struct RenderProbe* p, void* lane, int storage) {
    const size_t page = getpagesize();
    struct tunix_virgl_request r = {0};
    if (storage) {
        r = coherent_buffer(page + 1);
    } else {
        r.operation = TU_RENDER_VIRGL_TRANSFER_LANE;
        r.arguments.lane.bytes = page + 1;
        CHECK(!render_request(p, r, EINVAL, NULL, NULL));
        r.arguments.lane.bytes = 2 * page;
    }
    unsigned name;
    CHECK(!render_request(p, r, 0, &name, NULL));
    uint64_t id;
    memcpy(&id, lane, sizeof(id));
    struct tunix_display_surface map = {1, sizeof(map), TU_DISPLAY_ATTACH, -1, 0, 0, id, 0};
    struct tunix_display_surface stale = map;
    CHECK(id && !tunix_display_mapping(&map) && map.bytes == 2 * page);
    volatile uint32_t* pixels = (volatile uint32_t*)(uintptr_t)map.address;
    for (size_t i = 0; i < map.bytes / sizeof(*pixels); ++i)
        CHECK(!pixels[i]);
    *pixels = 0x12345678;
    __asm__ volatile("sfence" ::: "memory");
    // The child gets private, inert pages. Neither the connection nor a
    // copied identity allows a child to reattach its parent's allocation.
    pid_t child = fork();
    if (!child) {
        if (*pixels || !tunix_display_mapping(&stale) || errno != EPERM)
            _exit(1);
        *pixels = 77;
        _exit(0);
    }
    int status;
    CHECK(child > 0 && waitpid(child, &status, 0) == child && !status && *pixels == 0x12345678);
    if (!storage) {
        CHECK(!probe_pixel_stride(p, pixels, page));
        CHECK(!probe_transfer(p, lane, pixels, page, &name));
    }
    // Force removal with a live client mapping, then reuse the aperture. A
    // stale address must never alias a later guest or host allocation.
    r = (struct tunix_virgl_request){0};
    r.operation = storage ? TU_RENDER_VIRGL_RELEASE : TU_RENDER_VIRGL_TRANSFER_LANE;
    if (storage)
        r.arguments.name = name;
    CHECK(!render_request(p, r, 0, NULL, NULL));
    CHECK(*pixels != 0x12345678 && tunix_display_mapping(&stale) && errno == EPERM);
    if (!storage) {
        r.operation = TU_RENDER_VIRGL_READ_BOX;
        r.arguments.box = (struct tunix_virgl_box){{name, 0, 0, 4, 1}, 0, 0, 0, 0};
        CHECK(!render_request(p, r, 0, NULL, NULL) && *(uint32_t*)lane == 0xabcdef01);
        r.operation = TU_RENDER_VIRGL_RELEASE;
        r.arguments.name = name;
        CHECK(!render_request(p, r, 0, NULL, NULL));
    }
    return 0;
}

/* Publish a pair of differently colored rows in each frame. The first
 * descriptor stays live while later frames are discarded without sampling.
 * The last descriptor leaves the producer with a potentially live fence. */
enum { probe_frames = 12 };

static uint32_t probe_color(unsigned frame, unsigned row) {
    return 0xff006100u | (frame << 16) | (row + 1);
}

// Observe progress through shared memory only. Never issue a new request
// that could make an otherwise stranded completion visible to the caller.
static int probe_completion(struct tunix_render_status* shared, uint64_t point, int events) {
    const uint64_t deadline = benchmark_ns(CLOCK_MONOTONIC) + 3000000000u;
    for (;;) {
        const uint64_t done = __atomic_load_n(&shared->completed, __ATOMIC_SEQ_CST);
        if (done == point)
            break;
        CHECK(done != UINT64_MAX && benchmark_ns(CLOCK_MONOTONIC) < deadline);
        if (!events) {
            usleep(1000);
            continue;
        }
        struct tunix_event_wait wait = {.version = 1,
                                        .bytes = sizeof(wait),
                                        .event_address = (uintptr_t)&shared->completed,
                                        .expected = done,
                                        .deadline_ns = deadline};
        CHECK(tunix_wait_events(&wait) == 0 && wait.event_ready);
    }
    if (events)
        __atomic_store_n(&shared->wake_at, 0, __ATOMIC_RELEASE);
    return 0;
}

#include "render_benchmark.h"

struct SlotConsumer {
    struct RenderProbe reader;
    int token, first, middle;
    uint64_t allocation, last;
};

// Retain the first frame, sample another after several skips and leave
// the last queued. All three must survive later writes and producer exit.
static int probe_slots(struct RenderProbe* p, uint64_t provider, uint32_t* lane,
                       struct SlotConsumer* consumer, struct tunix_render_status* shared,
                       int events) {
    struct tunix_render_provider info;
    struct RenderProbe reader = {.fd = tunix_render_connect(provider, 0, &info)};
    CHECK(reader.fd >= 0 && (info.flags & TU_RENDER_PRESENT_SLOTS));
    reader.sequence = info.result.sequence;
    struct tunix_virgl_request image = {.operation = TU_RENDER_VIRGL_IMAGE};
    image.arguments.image =
        (struct tunix_virgl_image){2, 1, (1u << 1) | (1u << 3), 1, 2, 1, 1, 0, 0, 0};
    unsigned name;
    CHECK(!render_request(p, image, 0, &name, NULL));
    struct tunix_virgl_request upload = {.operation = TU_RENDER_VIRGL_WRITE_BOX};
    upload.arguments.box = (struct tunix_virgl_box){{name, 0, 0, 1, 2}, 4, 0, 0, 0};
    struct tunix_virgl_request present = {.operation = TU_RENDER_VIRGL_PRESENT};
    present.arguments.present.batch.snapshot = name;
    struct tunix_render_slot_status* status = NULL;
    int token = -1;
    for (unsigned frame = 0; frame < probe_frames; ++frame) {
        for (unsigned row = 0; row < 2; ++row)
            lane[row] = probe_color(frame, row);
        CHECK(!render_request(p, upload, 0, NULL, NULL));
        CHECK(!render_request(p, present, 0, NULL, frame ? NULL : &token));
        const uint64_t point = p->sequence;
        struct tunix_render_single view = {
            .image = {.version = TU_RENDER_IMAGE_VERSION, .size = sizeof(view)}};
        struct tunix_render_completion done;
        if (!frame) {
            CHECK(!ioctl(token, TU_RENDER_DESCRIBE_IMAGE, &view));
            CHECK(!tunix_render_snapshot_layout(&view) &&
                  tunix_render_slot_layout(&view) == TU_RENDER_BGRA8_ACQUIRE);
            present.arguments.present.allocation = view.image.allocation;
            struct tunix_render_allocation old;
            CHECK(ioctl(token, TU_RENDER_DESCRIBE, &old) < 0 && errno == ENOTSUP);
            CHECK(!render_request(p, present, EBUSY, NULL, NULL));
            struct tunix_render_request claim = {.operation = TU_RENDER_CLAIM_SLOT,
                                                 .sequence = ++reader.sequence};
            int fd;
            CHECK(!tunix_render_exchange(reader.fd, &claim, sizeof(claim), token, &done, &fd) &&
                  !done.error);
            status = mmap(NULL, getpagesize(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            CHECK(status != MAP_FAILED);
            close(fd);
            claim.sequence = ++p->sequence;
            CHECK(!tunix_render_exchange(p->fd, &claim, sizeof(claim), token, &done, &fd) &&
                  done.error == EBUSY);
        }
        CHECK(__atomic_load_n(&status->published, __ATOMIC_ACQUIRE) == point);
        CHECK(!render_request(p, present, EBUSY, NULL, NULL));
        struct tunix_render_request acquire = {
            .operation = TU_RENDER_ACQUIRE_SLOT,
            .arguments.slot = {present.arguments.present.allocation, point}};
        int fd;
        if (!frame) {
            acquire.sequence = ++p->sequence;
            CHECK(!tunix_render_exchange(p->fd, &acquire, sizeof(acquire), -1, &done, &fd) &&
                  done.error == ESTALE);
            acquire.sequence = ++reader.sequence;
            CHECK(!tunix_render_exchange(reader.fd, &acquire, sizeof(acquire), -1, &done, &fd) &&
                  !done.error);
            CHECK(!ioctl(fd, TU_RENDER_DESCRIBE_IMAGE, &view) &&
                  tunix_render_snapshot_layout(&view) == TU_RENDER_BGRA8_ACQUIRE &&
                  view.image.ready.sequence == point);
            consumer->first = fd;
        } else if (frame == probe_frames / 2) {
            // Bind before release. The provider can prepare the next
            // texture now, but must never repurpose this sampled backing.
            acquire.sequence = ++reader.sequence;
            CHECK(!tunix_render_exchange(reader.fd, &acquire, sizeof(acquire), -1, &done, &fd) &&
                  !done.error);
            struct tunix_render_request bind = {.operation = TU_RENDER_VIRGL_IMPORT,
                                                .sequence = ++reader.sequence};
            CHECK(!tunix_render_exchange(reader.fd, &bind, sizeof(bind), fd, &done, NULL) &&
                  !done.error);
            consumer->middle = fd;
        }
        __atomic_store_n(&status->released, point, __ATOMIC_RELEASE);
        acquire.sequence = ++reader.sequence;
        CHECK(!tunix_render_exchange(reader.fd, &acquire, sizeof(acquire), -1, &done, &fd) &&
              done.error == ESTALE);
    }
    // Continuous submissions can suppress completion IRQs. Stop abruptly
    // after a burst with no uploads, pins or driver requests between frames.
    for (unsigned frame = 0; frame < probe_frames; ++frame) {
        CHECK(!render_request(p, present, 0, NULL, NULL));
        CHECK(__atomic_load_n(&status->published, __ATOMIC_ACQUIRE) == p->sequence);
        if (frame + 1 != probe_frames)
            __atomic_store_n(&status->released, p->sequence, __ATOMIC_RELEASE);
    }
    if (events)
        __atomic_store_n(&shared->wake_at, p->sequence, __ATOMIC_SEQ_CST);
    CHECK(!probe_completion(shared, p->sequence, events));
    CHECK(!munmap(status, getpagesize()));
    consumer->reader = reader;
    consumer->token = token;
    consumer->allocation = present.arguments.present.allocation;
    consumer->last = p->sequence;
    struct tunix_virgl_request release = {.operation = TU_RENDER_VIRGL_RELEASE};
    release.arguments.name = name;
    CHECK(!render_request(p, release, 0, NULL, NULL));
    return 0;
}

static int probe_batches(struct RenderProbe* p, void* lane, int held[2]) {
    const size_t page = getpagesize();
    struct tunix_virgl_request r = {.operation = TU_RENDER_VIRGL_COPY_LANE};
    r.arguments.copy_lane.bytes = 3 * page;
    r.arguments.copy_lane.upload_bytes = page - 1;
    CHECK(!render_request(p, r, EINVAL, NULL, NULL));
    r.arguments.copy_lane.upload_bytes = 4 * page;
    CHECK(!render_request(p, r, EINVAL, NULL, NULL));
    r.arguments.copy_lane.upload_bytes = 2 * page;
    CHECK(!render_request(p, r, 0, NULL, NULL));
    struct tunix_display_surface map = {1, sizeof(map), TU_DISPLAY_ATTACH, -1, 0, 0, 0, 0};
    memcpy(&map.identity, lane, sizeof(map.identity));
    CHECK(!tunix_display_mapping(&map) && map.bytes == 3 * page);
    volatile uint32_t* pixels = (volatile uint32_t*)(uintptr_t)map.address;

    unsigned name;
    r.operation = TU_RENDER_VIRGL_IMAGE;
    // PIPE_TEXTURE_2D, B8G8R8A8_UNORM, RENDER_TARGET | SAMPLER_VIEW.
    r.arguments.image =
        (struct tunix_virgl_image){2, 1, (1u << 1) | (1u << 3), 1, 2, 1, 1, 0, 0, 0};
    CHECK(!render_request(p, r, 0, &name, NULL));
    struct tunix_virgl_box* boxes = lane;
    for (unsigned y = 0; y < 2; ++y)
        boxes[y] = (struct tunix_virgl_box){{name, 0, y, 1, 1}, 4, page * y, 0, 0};
    struct tunix_virgl_request submit = {.operation = TU_RENDER_VIRGL_SUBMIT};
    submit.arguments.submit = (struct tunix_virgl_submit){2, sizeof(uint32_t), 0, 0};
    uint32_t* command = (uint32_t*)(boxes + 2);
    pixels[0] = pixels[page / 4] = UINT32_MAX;
    *command = UINT32_MAX; // Truncated command after two otherwise legal uploads.
    CHECK(!render_request(p, submit, EINVAL, NULL, NULL));
    *command = 0; // VIRGL_CCMD_NOP
    boxes[1].offset = 2 * page;
    CHECK(!render_request(p, submit, EINVAL, NULL, NULL));
    r.operation = TU_RENDER_VIRGL_READ_DIRECT;
    r.arguments.box = (struct tunix_virgl_box){{name, 0, 0, 1, 2}, 4, page, 0, 0};
    CHECK(!render_request(p, r, EINVAL, NULL, NULL));
    r.arguments.box.offset = 2 * page;
    CHECK(!render_request(p, r, 0, NULL, NULL));
    CHECK(!pixels[2 * page / 4] && !pixels[2 * page / 4 + 1]);

    uint64_t first = 0;
    submit.arguments.submit.snapshot = name;
    for (unsigned frame = 0; frame < probe_frames; ++frame) {
        for (unsigned y = 0; y < 2; ++y) {
            // Each frame has its own source ranges, retained through stream close.
            const unsigned index = y * (page / 4) + frame;
            pixels[index] = probe_color(frame, y);
            boxes[y].offset = index * sizeof(*pixels);
        }
        int leaf;
        CHECK(!render_request(p, submit, 0, NULL, &leaf));
        struct tunix_render_single view = {
            .image = {.version = TU_RENDER_IMAGE_VERSION, .size = sizeof(view)}};
        CHECK(!ioctl(leaf, TU_RENDER_DESCRIBE_IMAGE, &view));
        CHECK(tunix_render_snapshot_layout(&view) == TU_RENDER_BGRA8_ACQUIRE &&
              view.image.ready.sequence == p->sequence && view.image.allocation != first);
        if (!frame) {
            first = view.image.allocation;
            held[0] = leaf;
        } else if (frame + 1 == probe_frames)
            held[1] = leaf;
        else
            close(leaf);
    }
    return 0;
}

/* Bind on an independent connection after producer disconnect. The first
 * frame must still contain its original pixels, even after backing reuse. */
static int probe_retained(uint64_t provider, int held[2], int middle) {
    struct tunix_render_provider info;
    struct RenderProbe p = {.fd = tunix_render_connect(provider, 0, &info)};
    CHECK(p.fd >= 0);
    p.sequence = info.result.sequence;
    struct tunix_virgl_request lane = {.operation = TU_RENDER_LANE};
    lane.arguments.lane.bytes = getpagesize();
    int fd;
    CHECK(!render_request(&p, lane, 0, NULL, &fd));
    uint32_t* pixels = mmap(NULL, getpagesize(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    close(fd);
    const unsigned frame[] = {0, probe_frames - 1, probe_frames / 2};
    for (unsigned i = 0; i < (middle < 0 ? 2u : 3u); ++i) {
        const int leaf = i < 2 ? held[i] : middle;
        struct tunix_render_request r = {.sequence = ++p.sequence,
                                         .operation = TU_RENDER_BIND_TEXTURE};
        struct tunix_render_completion reply;
        CHECK(!tunix_render_exchange(p.fd, &r, sizeof(r), leaf, &reply, NULL) && !reply.error);
        close(leaf);
        r.arguments.transfer.rect = (struct tunix_render_rect){reply.name, 0, 0, 1, 2};
        r.operation = TU_RENDER_UPLOAD;
        r.sequence = ++p.sequence;
        CHECK(!tunix_render_exchange(p.fd, &r, sizeof(r), -1, &reply, NULL) &&
              reply.error == EPERM);
        r.operation = TU_RENDER_DOWNLOAD;
        r.sequence = ++p.sequence;
        CHECK(!tunix_render_exchange(p.fd, &r, sizeof(r), -1, &reply, NULL) && !reply.error);
        for (unsigned y = 0; y < 2; ++y)
            CHECK(pixels[y] == probe_color(frame[i], y));
    }
    CHECK(!munmap(pixels, getpagesize()));
    close(p.fd);
    puts("VirGL ordered uploads and retained snapshots passed");
    return 0;
}

static int probe_delayed_slot(uint64_t provider, struct SlotConsumer* consumer) {
    struct tunix_render_request acquire = {
        .operation = TU_RENDER_ACQUIRE_SLOT,
        .arguments.slot = {consumer->allocation, consumer->last - 1},
        .sequence = ++consumer->reader.sequence};
    struct tunix_render_completion result;
    int fd;
    CHECK(
        !tunix_render_exchange(consumer->reader.fd, &acquire, sizeof(acquire), -1, &result, &fd) &&
        result.error == ESTALE);
    acquire.sequence = ++consumer->reader.sequence;
    acquire.arguments.slot.sequence = consumer->last;
    CHECK(
        !tunix_render_exchange(consumer->reader.fd, &acquire, sizeof(acquire), -1, &result, &fd) &&
        !result.error);
    close(consumer->token);
    close(consumer->reader.fd);
    struct tunix_render_single view = {
        .image = {.version = TU_RENDER_IMAGE_VERSION, .size = sizeof(view)}};
    CHECK(!ioctl(fd, TU_RENDER_DESCRIBE_IMAGE, &view) &&
          tunix_render_snapshot_layout(&view) == TU_RENDER_BGRA8_ACQUIRE &&
          view.image.ready.sequence == consumer->last);
    int retained[2] = {consumer->first, fd};
    return probe_retained(provider, retained, consumer->middle);
}

// A draw can depend on state in the preceding draw. Place a malformed
// command between two NOPs in a separate context. The second NOP must
// never retire past the error, even though it is already in the queue.
static int probe_command_halt(uint64_t provider) {
    struct tunix_render_provider info;
    const int fd = tunix_render_connect(provider, 0, &info);
    CHECK(fd >= 0);
    struct RenderProbe p = {.fd = fd, .sequence = info.result.sequence};
    struct tunix_virgl_request r = {.operation = TU_RENDER_LANE};
    const size_t page = getpagesize();
    r.arguments.lane.bytes = page;
    int lane_fd;
    CHECK(!render_request(&p, r, 0, NULL, &lane_fd));
    char* lane = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, lane_fd, 0);
    CHECK(lane != MAP_FAILED);
    close(lane_fd);
    r = (struct tunix_virgl_request){.operation = TU_RENDER_VIRGL_STREAM};
    CHECK(!render_request(&p, r, 0, NULL, NULL));
    struct tunix_render_status* status = (void*)(lane + page - sizeof(*status));
    struct tunix_render_queue q;
    CHECK(tunix_render_queue_open(&q, fd, &p.sequence, 3) == 1);
    struct tunix_virgl_request cmds[3] = {0};
    for (unsigned i = 0; i < 3; ++i) {
        cmds[i].sequence = ++p.sequence;
        cmds[i].operation = TU_RENDER_VIRGL_COMMAND;
        cmds[i].arguments.batch.offset = i * sizeof(uint32_t);
        cmds[i].arguments.batch.count = i == 1 ? 2 : sizeof(uint32_t);
    }
    memset(lane, 0, 3 * sizeof(uint32_t));
    CHECK(!tunix_render_queue_submit(&q, cmds, 3));
    struct pollfd peer = {fd, POLLIN, 0};
    CHECK(poll(&peer, 1, 5000) == 1 && (peer.revents & POLLHUP));
    CHECK(__atomic_load_n(&status->completed, __ATOMIC_ACQUIRE) == cmds[0].sequence);
    CHECK(!munmap(lane, page));
    close(fd);
    return 0;
}

static int probe_ownership(uint64_t provider, size_t aperture, int abandon, int benchmark) {
    struct tunix_render_provider info;
    const int fd = tunix_render_connect(provider, 0, &info);
    CHECK(fd >= 0 && info.protocol == TU_VIRGL_PROTOCOL && info.revision == TU_VIRGL_REVISION);
    struct RenderProbe p = {.fd = fd, .sequence = info.result.sequence};
    struct tunix_virgl_request r = {.operation = TU_RENDER_VIRGL_FEATURES};
    unsigned features;
    CHECK(!render_request(&p, r, 0, &features, NULL));
    const unsigned required = TU_VIRGL_ASYNC | TU_VIRGL_TRANSFER_LANE | TU_VIRGL_QUEUE_UPLOAD;
    CHECK((features & required) == required);
    r.operation = TU_RENDER_LANE;
    r.arguments.lane.bytes = getpagesize();
    int lane_fd;
    CHECK(!render_request(&p, r, 0, NULL, &lane_fd));
    void* lane = mmap(NULL, getpagesize(), PROT_READ | PROT_WRITE, MAP_SHARED, lane_fd, 0);
    CHECK(lane != MAP_FAILED);
    close(lane_fd);
    r = (struct tunix_virgl_request){.operation = TU_RENDER_VIRGL_STREAM};
    CHECK(!render_request(&p, r, 0, NULL, NULL));
    CHECK(!render_request(&p, r, EINVAL, NULL, NULL));
    struct tunix_render_status* shared = (void*)((char*)lane + getpagesize() - sizeof(*shared));
    __atomic_store_n(&shared->completed, 42, __ATOMIC_RELEASE);
    r.operation = TU_RENDER_VIRGL_WAIT;
    r.arguments.wait.sequence = 42;
    CHECK(!render_request(&p, r, EINVAL, NULL, NULL));

    // Offscreen clients may only inspect the shared word after a flush.
    // No WAIT, new submit or compositor activity should be needed to
    // retire a command that was still pending when the reply arrived.
    *(uint32_t*)lane = 0; // VIRGL_CCMD_NOP
    r = (struct tunix_virgl_request){.operation = TU_RENDER_VIRGL_COMMAND};
    r.arguments.batch.count = sizeof(uint32_t);
    for (unsigned trial = 0; trial < 8; ++trial) {
        // Alternate between arming before submit and racing a completion
        // after admission. Both cases must work with an idle dispatcher.
        const int events = (features & TU_VIRGL_TIMELINE_EVENT) != 0;
        if (events && trial % 2)
            __atomic_store_n(&shared->wake_at, p.sequence + 1, __ATOMIC_SEQ_CST);
        CHECK(!render_request(&p, r, 0, NULL, NULL));
        if (events && !(trial % 2))
            __atomic_store_n(&shared->wake_at, p.sequence, __ATOMIC_SEQ_CST);
        CHECK(!probe_completion(shared, p.sequence, events));
    }

    if (benchmark)
        CHECK(!benchmark_queue(&p, r, shared, (features & TU_VIRGL_TIMELINE_EVENT) != 0));
    CHECK(!check_render_queue(fd, &info, &p.sequence, &r));
    CHECK(!probe_command_halt(provider));
    if (features & TU_VIRGL_TIMELINE_EVENT)
        __atomic_store_n(&shared->wake_at, p.sequence + 1, __ATOMIC_SEQ_CST);
    CHECK(!render_request(&p, r, 0, NULL, NULL));
    CHECK(!probe_completion(shared, p.sequence, (features & TU_VIRGL_TIMELINE_EVENT) != 0));

    if (aperture) {
        CHECK(features & TU_VIRGL_COHERENT_STORAGE);
        CHECK(!probe_pressure(&p, lane, aperture, abandon));
        if (abandon)
            return 0;
    }
    for (int i = 0; i < 2; ++i) {
        CHECK(!probe_mapping(&p, lane, 0));
        if (features & TU_VIRGL_COHERENT_STORAGE)
            CHECK(!probe_mapping(&p, lane, 1));
    }
    int held[2];
    struct SlotConsumer consumer = {0};
    if (info.flags & TU_RENDER_PRESENT_SLOTS)
        CHECK(!probe_slots(&p, info.provider, lane, &consumer, shared,
                           features & TU_VIRGL_TIMELINE_EVENT));
    if (features & TU_VIRGL_BATCH_UPLOAD)
        CHECK(!probe_batches(&p, lane, held));
    CHECK(!munmap(lane, getpagesize()));
    close(fd);
    if (features & TU_VIRGL_BATCH_UPLOAD)
        CHECK(!probe_retained(info.provider, held, -1));
    if (info.flags & TU_RENDER_PRESENT_SLOTS) {
        CHECK(!probe_delayed_slot(info.provider, &consumer));
        puts("Presentation slots and retained points passed");
    }
    puts("VA stream ownership passed");
    return 0;
}

/* Run only in the isolated offscreen fixture. Locate the application end
 * of the render connection without teaching Mesa about fault injection.
 * Refuse to shut down any socket if there is more than one candidate. */
static int probe_context_loss(EGLDisplay display, uint64_t provider) {
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE};
    const EGLint ctx[] = {EGL_CONTEXT_MAJOR_VERSION,
                          3,
                          EGL_CONTEXT_MINOR_VERSION,
                          2,
                          EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY,
                          EGL_LOSE_CONTEXT_ON_RESET,
                          EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglBindAPI(EGL_OPENGL_ES_API));
    CHECK(eglChooseConfig(display, attrs, &config, 1, &count) && count);
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx);
    CHECK(context && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
    GLuint framebuffer, target;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glGenRenderbuffers(1, &target);
    glBindRenderbuffer(GL_RENDERBUFFER, target);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 8, 8);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, target);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glFinish();
    CHECK(!glGetGraphicsResetStatus());

    DIR* dir = opendir("/dev/fd");
    CHECK(dir);
    int socket = -1;
    struct dirent* entry;
    while ((entry = readdir(dir))) {
        char* end;
        const long fd = strtol(entry->d_name, &end, 10);
        if (*end || fd < 3 || fd > INT32_MAX)
            continue;
        uint64_t actual;
        socklen_t size = sizeof(actual);
        if (!getsockopt(fd, SOL_SOCKET, TUNIX_SO_RENDER_PROVIDER, &actual, &size) &&
            size == sizeof(actual) && actual == provider) {
            CHECK(socket < 0);
            socket = fd;
        }
    }
    closedir(dir);
    CHECK(socket >= 0 && !shutdown(socket, SHUT_RDWR));
    // A new submission observes the broken channel. A local context loss
    // must not claim that the entire device reset or implicate another app.
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    CHECK(glGetGraphicsResetStatus() == GL_UNKNOWN_CONTEXT_RESET);
    glClear(GL_COLOR_BUFFER_BIT);
    CHECK(glGetError() == GL_CONTEXT_LOST);
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroyContext(display, context));
    puts("VA lost connection reported through GLES");
    return 0;
}

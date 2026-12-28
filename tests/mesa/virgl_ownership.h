// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <dirent.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <tunix/display_surface.h>
#include <tunix/render_selection.h>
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

static int probe_ownership(uint64_t provider, size_t aperture, int abandon) {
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
        CHECK(!render_request(&p, r, 0, NULL, NULL));
        for (unsigned i = 0; i < 3000; ++i) {
            if (__atomic_load_n(&shared->completed, __ATOMIC_ACQUIRE) == p.sequence)
                break;
            usleep(1000);
        }
        CHECK(__atomic_load_n(&shared->completed, __ATOMIC_ACQUIRE) == p.sequence);
    }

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
    CHECK(!munmap(lane, getpagesize()));
    close(fd);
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

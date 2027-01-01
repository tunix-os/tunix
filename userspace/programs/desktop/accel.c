// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "accel.h"
#include "renderer.h"
#include "tunix-buffer-v1-server.h"

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <tunix/render.h>
#include <time.h>
#include <tunix/display_inventory.h>
#include <unistd.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/interface.h>
#include <wlr/types/wlr_shm.h>
#include <wlr/util/box.h>

struct Accel {
    struct wlr_renderer renderer;
    struct wlr_drm_format_set formats;
    struct tunix_render_provider renderer_info;
    int slots;
    uint64_t slot_sequence;
    uint64_t registrations, attachments, acquisitions;
    EGLDisplay display;
    EGLContext context;
    GLuint program, vertices;
    GLint origin, scale, coords, tint, solid, swizzle, opaque, opacity;
    int width, height, texture_limit;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;
    uint64_t damage_uploads, damage_bytes, whole_bytes;
    bool profile;
};

struct Imported {
    struct wlr_buffer base;
    struct wlr_addon opaque;
    struct Accel* owner;
    struct wl_resource* resource;
    struct wl_listener release;
    GLuint texture;
    uint64_t layout;
    int leaf;
    bool released;
    // Only a reusable Wayland buffer has a registration and mailbox.
    // leaf (when present) always refers to one immutable image.
    int registration;
    struct tunix_render_slot_status* status;
    struct tunix_render_single registered;
    uint64_t sequence;
};

struct Texture {
    struct wlr_texture base;
    struct Accel* owner;
    struct wlr_buffer* import;
    GLuint texture;
    bool swizzle, opaque;
};

struct Pass {
    struct wlr_render_pass base;
    struct Accel* owner;
    bool failed;
};

static const char vertex_source[] = "attribute vec2 point;\n"
                                    "uniform vec2 origin, scale;\n"
                                    "uniform mat3 coords;\n"
                                    "varying vec2 sample_point;\n"
                                    "void main() {\n"
                                    "    sample_point = (coords * vec3(point, 1.)).xy;\n"
                                    "    gl_Position = vec4(origin + scale * point, 0., 1.);\n"
                                    "}\n";
static const char fragment_source[] =
    "precision mediump float;\n"
    "uniform sampler2D image;\n"
    "uniform vec4 tint;\n"
    "uniform bool solid, swizzle, opaque;\n"
    "uniform float opacity;\n"
    "varying vec2 sample_point;\n"
    "void main() {\n"
    "    if (solid) gl_FragColor = tint;\n"
    "    else {\n"
    "        vec4 color = texture2D(image, sample_point);\n"
    "        if (opaque) color.a = 1.;\n"
    "        gl_FragColor = (swizzle ? color.bgra : color) * opacity;\n"
    "    }\n"
    "}\n";

static GLuint compile(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint compiled;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled)
        return shader;
    glDeleteShader(shader);
    return 0;
}

static bool setup_program(struct Accel* gpu) {
    GLuint vs = compile(GL_VERTEX_SHADER, vertex_source);
    GLuint fs = compile(GL_FRAGMENT_SHADER, fragment_source);
    GLint linked = GL_FALSE;
    if (vs && fs) {
        gpu->program = glCreateProgram();
        glAttachShader(gpu->program, vs);
        glAttachShader(gpu->program, fs);
        glBindAttribLocation(gpu->program, 0, "point");
        glLinkProgram(gpu->program);
        glGetProgramiv(gpu->program, GL_LINK_STATUS, &linked);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!linked)
        return false;
    glUseProgram(gpu->program);
    gpu->origin = glGetUniformLocation(gpu->program, "origin");
    gpu->scale = glGetUniformLocation(gpu->program, "scale");
    gpu->coords = glGetUniformLocation(gpu->program, "coords");
    gpu->tint = glGetUniformLocation(gpu->program, "tint");
    gpu->solid = glGetUniformLocation(gpu->program, "solid");
    gpu->swizzle = glGetUniformLocation(gpu->program, "swizzle");
    gpu->opaque = glGetUniformLocation(gpu->program, "opaque");
    gpu->opacity = glGetUniformLocation(gpu->program, "opacity");
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &gpu->texture_limit);

    const GLfloat vertices[] = {0, 0, 1, 0, 0, 1, 1, 1};
    glGenBuffers(1, &gpu->vertices);
    glBindBuffer(GL_ARRAY_BUFFER, gpu->vertices);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_DITHER);
    glEnable(GL_SCISSOR_TEST);
    return glGetError() == GL_NO_ERROR;
}

static void configure_texture(void) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

// Keep the EGL image with the wlroots swapchain buffer. Two monitors with
// equal dimensions still have distinct contents and independent lifetimes.
struct AccelTarget {
    struct wlr_addon addon;
    EGLDisplay display;
    EGLImage frame;
    GLuint texture, framebuffer;
};

static void retire_target(struct wlr_addon* addon) {
    struct AccelTarget* target = wl_container_of(addon, target, addon);
    wlr_addon_finish(addon);
    if (target->frame)
        eglDestroyImage(target->display, target->frame);
    glDeleteFramebuffers(1, &target->framebuffer);
    glDeleteTextures(1, &target->texture);
    free(target);
}

static const struct wlr_addon_interface target_impl = {
    .name = "tvvt scanout",
    .destroy = retire_target,
};

static struct AccelTarget* find_target(struct Accel* gpu, struct wlr_buffer* buffer) {
    struct wlr_addon* addon = wlr_addon_find(&buffer->addons, gpu, &target_impl);
    return addon ? wl_container_of(addon, (struct AccelTarget*)NULL, addon) : NULL;
}

static struct AccelTarget* prepare_frame(struct Accel* gpu, struct wlr_buffer* buffer) {
    const int width = buffer->width, height = buffer->height;
    struct AccelTarget* target = find_target(gpu, buffer);
    if (target)
        return target;
    if (width > gpu->texture_limit || height > gpu->texture_limit)
        return NULL;
    target = calloc(1, sizeof(*target));
    if (!target)
        return NULL;
    wlr_addon_init(&target->addon, &buffer->addons, gpu, &target_impl);
    target->display = gpu->display;
    glGenTextures(1, &target->texture);
    glBindTexture(GL_TEXTURE_2D, target->texture);
    configure_texture();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &target->framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target->texture, 0);
    if (!glGetError() && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
        target->frame = eglCreateImage(gpu->display, gpu->context, EGL_GL_TEXTURE_2D,
                                       (EGLClientBuffer)(uintptr_t)target->texture, NULL);
    if (!target->frame) {
        retire_target(&target->addon);
        return NULL;
    }
    return target;
}

static int slot_request(struct Accel* gpu, struct tunix_render_request request, int input) {
    struct tunix_render_completion reply;
    int fd;
    if (gpu->slots < 0)
        return -1;
    request.sequence = ++gpu->slot_sequence;
    if (tunix_render_exchange(gpu->slots, &request, sizeof(request), input, &reply, &fd)) {
        // An indeterminate mutation must not be replayed on a new context.
        close(gpu->slots);
        gpu->slots = -1;
        return -1;
    }
    return reply.error ? -1 : fd;
}

// Materialize only frames reaching scanout or texture sampling. Subsequent
// reads of this point use the same immutable leaf, even if the producer exits.
static int pin_image(struct Imported* buffer) {
    if (buffer->leaf >= 0)
        return buffer->leaf;
    struct tunix_render_request request = {
        .operation = TU_RENDER_ACQUIRE_SLOT,
        .arguments.slot = {buffer->registered.image.allocation, buffer->sequence},
    };
    int fd = slot_request(buffer->owner, request, -1);
    if (fd < 0)
        return -1;
    struct tunix_render_single view = {
        .image = {.version = TU_RENDER_IMAGE_VERSION, .size = sizeof(view)}};
    if (ioctl(fd, TU_RENDER_DESCRIBE_IMAGE, &view) ||
        view.image.provider != buffer->owner->renderer_info.provider ||
        view.image.ready.context != buffer->registered.image.ready.context ||
        view.image.ready.sequence != buffer->sequence ||
        !tunix_render_same_layout(&buffer->registered, &view) ||
        tunix_render_snapshot_layout(&view) != buffer->layout) {
        close(fd);
        return -1;
    }
    ++buffer->owner->acquisitions;
    buffer->leaf = fd;
    return fd;
}

static void drop_image(struct Imported* buffer) {
    if (buffer->texture) {
        glDeleteTextures(1, &buffer->texture);
        buffer->texture = 0;
    }
    if (buffer->leaf >= 0) {
        close(buffer->leaf);
        buffer->leaf = -1;
    }
}

static void notify_release(struct Imported* buffer) {
    if (buffer->resource && !buffer->released) {
        if (buffer->status) {
            // This runs only after the final wlroots buffer lock is gone.
            // GPU samplers and scanout keep their own immutable references.
            drop_image(buffer);
            __atomic_store_n(&buffer->status->released, buffer->sequence, __ATOMIC_RELEASE);
        }
        wl_buffer_send_release(buffer->resource);
        buffer->released = true;
    }
}

static void release_import(struct wl_listener* listener, void* data) {
    (void)data;
    struct Imported* buffer = wl_container_of(listener, buffer, release);
    notify_release(buffer);
}

static void free_import(struct wlr_buffer* base) {
    struct Imported* buffer = wl_container_of(base, buffer, base);
    wl_list_remove(&buffer->release.link);
    wlr_buffer_finish(base);
    drop_image(buffer);
    if (buffer->status) {
        munmap(buffer->status, getpagesize());
        close(buffer->registration);
    }
    free(buffer);
}

static const struct wlr_buffer_impl import_impl = {.destroy = free_import};

int accel_scanout_leaf(struct Accel* gpu, struct wlr_buffer* base, uint64_t layouts) {
    if (base->impl != &import_impl)
        return -1;
    struct Imported* import = wl_container_of(base, import, base);
    return import->owner == gpu && (import->layout & layouts) ? pin_image(import) : -1;
}

static void close_resource(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_buffer_interface buffer_wire = {.destroy = close_resource};

static bool is_import(struct wl_resource* resource) {
    return wl_resource_instance_of(resource, &wl_buffer_interface, &buffer_wire);
}

static struct wlr_buffer* import_resource(struct wl_resource* resource) {
    struct Imported* import = wl_resource_get_user_data(resource);
    if (import->status) {
        uint64_t next = __atomic_load_n(&import->status->published, __ATOMIC_ACQUIRE);
        if (!next || (import->released ? next <= import->sequence : next != import->sequence))
            return NULL;
        import->sequence = next;
        import->released = false;
        ++import->owner->attachments;
    }
    return &import->base;
}

static const struct wlr_buffer_resource_interface import_wire = {
    .name = "tunix_buffer_v1",
    .is_instance = is_import,
    .from_resource = import_resource,
};

static void release_resource(struct wl_resource* resource) {
    struct Imported* buffer = wl_resource_get_user_data(resource);
    buffer->resource = NULL;
    wlr_buffer_drop(&buffer->base);
}

static void register_buffer(struct wl_client* client, struct wl_resource* object, uint32_t id,
                            int fd, bool slot) {
    struct Accel* gpu = wl_resource_get_user_data(object);
    // Validate stable geometry once. A registration cannot be attached as
    // a legacy snapshot, even if the provider supports both protocols.
    struct tunix_render_single view = {
        .image = {.version = TU_RENDER_IMAGE_VERSION, .size = sizeof(view)}};
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) || ioctl(fd, TU_RENDER_DESCRIBE_IMAGE, &view) ||
        view.image.provider != gpu->renderer_info.provider ||
        view.image.width > (uint32_t)gpu->texture_limit ||
        view.image.height > (uint32_t)gpu->texture_limit) {
        close(fd);
        goto invalid;
    }
    uint64_t layout = slot ? tunix_render_slot_layout(&view) : tunix_render_snapshot_layout(&view);
    if (!(layout & renderer_imports(&gpu->renderer_info))) {
        close(fd);
        goto invalid;
    }

    struct Imported* buffer = calloc(1, sizeof(*buffer));
    if (!buffer) {
        close(fd);
        wl_client_post_no_memory(client);
        return;
    }
    buffer->owner = gpu;
    buffer->layout = layout;
    buffer->leaf = slot ? -1 : fd;
    if (slot) {
        struct tunix_render_request request = {.operation = TU_RENDER_CLAIM_SLOT};
        int control = slot_request(gpu, request, fd);
        if (control < 0) {
            free(buffer);
            close(fd);
            goto invalid;
        }
        void* page = mmap(NULL, getpagesize(), PROT_READ | PROT_WRITE, MAP_SHARED, control, 0);
        close(control);
        if (page == MAP_FAILED) {
            free(buffer);
            close(fd);
            wl_client_post_no_memory(client);
            return;
        }
        buffer->registration = fd;
        buffer->status = page;
        buffer->registered = view;
        buffer->released = true;
        ++gpu->registrations;
    }
    wlr_buffer_init(&buffer->base, &import_impl, view.image.width, view.image.height);
    // Native leaves expose neither a SHM format nor a DMA-BUF. Tell the
    // scene graph when it can cull covered content using the image's
    // validated format. Every acquisition must match this registration.
    if (view.image.format == TU_RENDER_XRGB8888 || view.image.format == TU_RENDER_XBGR8888)
        wlr_tunix_buffer_mark_opaque(&buffer->base, &buffer->opaque);
    buffer->release.notify = release_import;
    wl_signal_add(&buffer->base.events.release, &buffer->release);
    buffer->resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (!buffer->resource) {
        wlr_buffer_drop(&buffer->base);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(buffer->resource, &buffer_wire, buffer, release_resource);
    return;
invalid:
    wl_resource_post_error(object, TUNIX_BUFFER_MANAGER_V1_ERROR_INVALID_ALLOCATION,
                           "expected a sample-only image from the desktop renderer's provider");
}

static void wire_import(struct wl_client* client, struct wl_resource* object, uint32_t id, int fd) {
    register_buffer(client, object, id, fd, false);
}

static void wire_slot(struct wl_client* client, struct wl_resource* object, uint32_t id, int fd) {
    register_buffer(client, object, id, fd, true);
}

static const struct tunix_buffer_manager_v1_interface manager_wire = {
    .create_slot = wire_slot,
    .create_buffer = wire_import,
    .destroy = close_resource,
};

static void bind_manager(struct wl_client* client, void* opaque, uint32_t version, uint32_t id) {
    struct wl_resource* resource =
        wl_resource_create(client, &tunix_buffer_manager_v1_interface, version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &manager_wire, opaque, NULL);
    if (version >= 2) {
        const struct tunix_render_provider* info = &((struct Accel*)opaque)->renderer_info;
        uint32_t formats = renderer_imports(info);
        if (version >= 3 && ((struct Accel*)opaque)->slots >= 0)
            formats |= TU_RENDER_COLOR_SLOT;
        tunix_buffer_manager_v1_send_device(resource, info->provider >> 32,
                                            (uint32_t)info->provider, formats);
    }
}

static size_t rect_bytes(const pixman_box32_t* box) {
    return (size_t)(box->x2 - box->x1) * (box->y2 - box->y1) * 4;
}

static int upload_shm_damage(struct Texture* texture, struct wlr_buffer* buffer,
                             const pixman_region32_t* damage) {
    struct wlr_shm_attributes shm;
    if (!wlr_buffer_get_shm(buffer, &shm) ||
        (shm.format != DRM_FORMAT_ARGB8888 && shm.format != DRM_FORMAT_XRGB8888))
        return ENOTSUP;

    // Stage all damaged pixels first so a backing fault cannot leave the
    // visible texture with only part of the commit applied.
    void* snapshot;
    size_t bytes;
    const int error = wlr_tunix_shm_snapshot_damage(buffer, damage, &snapshot, &bytes);
    if (error || !bytes)
        return error;

    texture->swizzle = true;
    texture->opaque = shm.format == DRM_FORMAT_XRGB8888;
    glBindTexture(GL_TEXTURE_2D, texture->texture);
    const char* pixels = snapshot;
    int count;
    const pixman_box32_t* boxes = pixman_region32_rectangles(damage, &count);
    for (int i = 0; i < count; ++i) {
        const pixman_box32_t* box = &boxes[i];
        glTexSubImage2D(GL_TEXTURE_2D, 0, box->x1, box->y1, box->x2 - box->x1, box->y2 - box->y1,
                        GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        pixels += rect_bytes(box);
    }
    free(snapshot);
    if (glGetError() != GL_NO_ERROR)
        return EIO;
    if (texture->owner->profile) {
        ++texture->owner->damage_uploads;
        texture->owner->damage_bytes += bytes;
        texture->owner->whole_bytes += (uint64_t)shm.stride * buffer->height;
    }
    return 0;
}

static bool upload(struct Texture* texture, struct wlr_buffer* buffer,
                   const pixman_region32_t* damage) {
    const uint32_t width = texture->base.width, height = texture->base.height;
    if (texture->import || width != (unsigned)buffer->width || height != (unsigned)buffer->height)
        return false;
    if (damage) {
        const int error = upload_shm_damage(texture, buffer, damage);
        if (error != ENOTSUP)
            return error == 0;
    }

    void* data;
    uint32_t format;
    size_t stride;
    if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format,
                                          &stride))
        return false;
    const bool supported = (format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_XRGB8888) &&
                           stride % 4 == 0 && stride / 4 <= INT_MAX;
    if (supported) {
        texture->swizzle = true;
        texture->opaque = format == DRM_FORMAT_XRGB8888;
        glBindTexture(GL_TEXTURE_2D, texture->texture);
        glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, stride / 4);
        int count;
        const pixman_box32_t* boxes = damage ? pixman_region32_rectangles(damage, &count) : NULL;
        if (!damage) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                         data);
        } else {
            for (int i = 0; i < count; ++i) {
                const pixman_box32_t* box = boxes + i;
                if (box->x1 < 0 || box->y1 < 0 || (unsigned)box->x2 > width ||
                    (unsigned)box->y2 > height)
                    continue;
                const char* source =
                    (const char*)data + (size_t)box->y1 * stride + (size_t)box->x1 * 4;
                glTexSubImage2D(GL_TEXTURE_2D, 0, box->x1, box->y1, box->x2 - box->x1,
                                box->y2 - box->y1, GL_RGBA, GL_UNSIGNED_BYTE, source);
            }
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
    }
    wlr_buffer_end_data_ptr_access(buffer);
    return supported && glGetError() == GL_NO_ERROR;
}

static bool update_texture(struct wlr_texture* base, struct wlr_buffer* buffer,
                           const pixman_region32_t* damage) {
    struct Texture* texture = wl_container_of(base, texture, base);
    return upload(texture, buffer, damage);
}

static void texture_destroy(struct wlr_texture* base) {
    struct Texture* texture = wl_container_of(base, texture, base);
    if (texture->import)
        wlr_buffer_unlock(texture->import);
    else
        glDeleteTextures(1, &texture->texture);
    free(texture);
}

static const struct wlr_texture_impl texture_impl = {
    .update_from_buffer = update_texture,
    .destroy = texture_destroy,
};

static struct wlr_texture* create_texture(struct wlr_renderer* renderer,
                                          struct wlr_buffer* buffer) {
    struct Accel* gpu = wl_container_of(renderer, gpu, renderer);
    if (buffer->width <= 0 || buffer->height <= 0 || buffer->width > gpu->texture_limit ||
        buffer->height > gpu->texture_limit)
        return NULL;
    struct Texture* texture = calloc(1, sizeof(*texture));
    if (!texture)
        return NULL;
    texture->owner = gpu;
    wlr_texture_init(&texture->base, renderer, &texture_impl, buffer->width, buffer->height);
    // Mirroring samples the completed render target directly. The texture
    // belongs to the buffer's addon and stays live through the render pass.
    struct AccelTarget* target = find_target(gpu, buffer);
    if (target) {
        texture->import = wlr_buffer_lock(buffer);
        texture->texture = target->texture;
        texture->opaque = true;
    } else if (buffer->impl == &import_impl) {
        struct Imported* import = wl_container_of(buffer, import, base);
        if (import->owner != gpu) {
            free(texture);
            return NULL;
        }
        texture->import = wlr_buffer_lock(buffer);
        texture->opaque = wlr_buffer_is_opaque(buffer);
        // EGL export is an immutable device snapshot. Our texture pin keeps
        // it available for redraw after Mesa retires its Wayland object.
        if (!import->status)
            notify_release(import);
    } else {
        glGenTextures(1, &texture->texture);
        glBindTexture(GL_TEXTURE_2D, texture->texture);
        configure_texture();
        if (!upload(texture, buffer, NULL)) {
            texture_destroy(&texture->base);
            return NULL;
        }
    }
    return &texture->base;
}

static void draw(struct Accel* gpu, const struct wlr_box* box, const pixman_region32_t* clip,
                 enum wlr_render_blend_mode mode) {
    // The native render provider stores row zero at the top.
    glUniform2f(gpu->origin, 2.f * box->x / gpu->width - 1, 2.f * box->y / gpu->height - 1);
    glUniform2f(gpu->scale, 2.f * box->width / gpu->width, 2.f * box->height / gpu->height);
    if (mode == WLR_RENDER_BLEND_MODE_NONE)
        glDisable(GL_BLEND);
    else
        glEnable(GL_BLEND);
    if (!clip) {
        glScissor(0, 0, gpu->width, gpu->height);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        return;
    }

    int count;
    const pixman_box32_t* boxes = pixman_region32_rectangles(clip, &count);
    for (int i = 0; i < count; ++i) {
        glScissor(boxes[i].x1, boxes[i].y1, boxes[i].x2 - boxes[i].x1, boxes[i].y2 - boxes[i].y1);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

// The wlroots buffer lock pins the same leaf across Wayland release, client
// exit and repaints on multiple monitors. Only EGL can complete the acquire.
static GLuint acquire_texture(struct wlr_buffer* base) {
    struct Imported* buffer = wl_container_of(base, buffer, base);
    if (buffer->texture)
        return buffer->texture;

    struct Accel* gpu = buffer->owner;
    int fd = pin_image(buffer);
    if (fd < 0)
        return 0;
    EGLImage image = eglImportTunixSnapshotTUNIX(gpu->display, fd, NULL);
    if (image == EGL_NO_IMAGE)
        return 0;

    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    configure_texture();
    gpu->image_target(GL_TEXTURE_2D, (GLeglImageOES)image);
    eglDestroyImage(gpu->display, image);
    if (glGetError()) {
        glDeleteTextures(1, &texture);
        return 0;
    }
    buffer->texture = texture;
    return texture;
}

static void draw_texture(struct wlr_render_pass* base,
                         const struct wlr_render_texture_options* options) {
    struct Pass* pass = wl_container_of(base, pass, base);
    struct Accel* gpu = pass->owner;
    struct Texture* texture = wl_container_of(options->texture, texture, base);
    if (texture->import && !texture->texture) {
        texture->texture = acquire_texture(texture->import);
        if (!texture->texture) {
            pass->failed = true;
            return;
        }
    }
    struct wlr_box dst;
    struct wlr_fbox src;
    wlr_render_texture_options_get_dst_box(options, &dst);
    wlr_render_texture_options_get_src_box(options, &src);

    // Unit-square sampling transforms in Wayland output-transform order.
    static const float transforms[8][6] = {
        {1, 0, 0, 1, 0, 0},  {0, -1, 1, 0, 0, 1},  {-1, 0, 0, -1, 1, 1}, {0, 1, -1, 0, 1, 0},
        {-1, 0, 0, 1, 1, 0}, {0, -1, -1, 0, 1, 1}, {1, 0, 0, -1, 0, 1},  {0, 1, 1, 0, 0, 0},
    };
    const float* t = transforms[options->transform];
    const float x = src.x / texture->base.width, y = src.y / texture->base.height;
    const float w = src.width / texture->base.width, h = src.height / texture->base.height;
    const GLfloat coordinates[] = {t[0] * w,     t[1] * h,     0, t[2] * w, t[3] * h, 0,
                                   x + t[4] * w, y + t[5] * h, 1};
    glUniformMatrix3fv(gpu->coords, 1, GL_FALSE, coordinates);
    glUniform1i(gpu->solid, false);
    glUniform1i(gpu->swizzle, texture->swizzle);
    glUniform1i(gpu->opaque, texture->opaque);
    glUniform1f(gpu->opacity, wlr_render_texture_options_get_alpha(options));
    glBindTexture(GL_TEXTURE_2D, texture->texture);
    const GLint filter = options->filter_mode == WLR_SCALE_FILTER_NEAREST ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    draw(gpu, &dst, options->clip, options->blend_mode);
}

static void draw_rect(struct wlr_render_pass* base, const struct wlr_render_rect_options* options) {
    struct Pass* pass = wl_container_of(base, pass, base);
    struct Accel* gpu = pass->owner;
    glUniform1i(gpu->solid, true);
    glUniform4f(gpu->tint, options->color.r, options->color.g, options->color.b, options->color.a);
    draw(gpu, &options->box, options->clip, options->blend_mode);
}

static bool submit(struct wlr_render_pass* base) {
    struct Pass* pass = wl_container_of(base, pass, base);
    const bool ok = glGetError() == GL_NO_ERROR && !pass->failed;
    free(pass);
    return ok;
}

static const struct wlr_render_pass_impl pass_impl = {
    .submit = submit,
    .add_texture = draw_texture,
    .add_rect = draw_rect,
};

static struct wlr_render_pass* begin_pass(struct wlr_renderer* renderer, struct wlr_buffer* buffer,
                                          const struct wlr_buffer_pass_options* options) {
    struct Accel* gpu = wl_container_of(renderer, gpu, renderer);
    if (options && (options->signal_timeline || options->color_transform))
        return NULL;
    struct AccelTarget* target = prepare_frame(gpu, buffer);
    if (!target)
        return NULL;
    struct Pass* pass = calloc(1, sizeof(*pass));
    if (!pass)
        return NULL;
    wlr_render_pass_init(&pass->base, &pass_impl);
    pass->owner = gpu;
    gpu->width = buffer->width;
    gpu->height = buffer->height;
    glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
    glViewport(0, 0, gpu->width, gpu->height);
    return &pass->base;
}

static const struct wlr_drm_format_set* formats(struct wlr_renderer* renderer) {
    struct Accel* gpu = wl_container_of(renderer, gpu, renderer);
    return &gpu->formats;
}

static const struct wlr_drm_format_set* texture_formats(struct wlr_renderer* renderer,
                                                        uint32_t caps) {
    return caps & WLR_BUFFER_CAP_DATA_PTR ? formats(renderer) : NULL;
}

static void destroy_renderer(struct wlr_renderer* renderer) {
    struct Accel* gpu = wl_container_of(renderer, gpu, renderer);
    if (gpu->profile)
        fprintf(stderr, "Desktop SHM damage: uploads=%llu copied=%llu whole=%llu\n",
                (unsigned long long)gpu->damage_uploads, (unsigned long long)gpu->damage_bytes,
                (unsigned long long)gpu->whole_bytes);
    if (gpu->profile)
        fprintf(stderr, "Desktop slots: registrations=%llu attachments=%llu acquisitions=%llu\n",
                (unsigned long long)gpu->registrations, (unsigned long long)gpu->attachments,
                (unsigned long long)gpu->acquisitions);
    if (gpu->slots >= 0)
        close(gpu->slots);
    if (gpu->context) {
        glDeleteBuffers(1, &gpu->vertices);
        glDeleteProgram(gpu->program);
        eglMakeCurrent(gpu->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(gpu->display, gpu->context);
    }
    if (gpu->display)
        eglTerminate(gpu->display);
    wlr_drm_format_set_finish(&gpu->formats);
    free(gpu);
}

static const struct wlr_renderer_impl renderer_impl = {
    .destroy = destroy_renderer,
    .get_render_formats = formats,
    .get_texture_formats = texture_formats,
    .texture_from_buffer = create_texture,
    .begin_buffer_pass = begin_pass,
};

struct Accel* accel_create(uint64_t provider) {
    struct Accel* gpu = calloc(1, sizeof(*gpu));
    if (!gpu)
        return NULL;
    gpu->slots = -1;
    gpu->profile = getenv("TUNIX_DESKTOP_PROFILE") != NULL;
    if (!renderer_open(&gpu->display, provider, &gpu->renderer_info))
        goto failed;
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                            EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLConfig config;
    EGLint count;
    if (!eglChooseConfig(gpu->display, attrs, &config, 1, &count) || !count)
        goto failed;
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    gpu->context = eglCreateContext(gpu->display, config, EGL_NO_CONTEXT, version);
    if (!gpu->context ||
        !eglMakeCurrent(gpu->display, EGL_NO_SURFACE, EGL_NO_SURFACE, gpu->context))
        goto failed;
    gpu->image_target =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!gpu->image_target || !setup_program(gpu) ||
        !wlr_drm_format_set_add(&gpu->formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR) ||
        !wlr_drm_format_set_add(&gpu->formats, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR))
        goto failed;
    wlr_renderer_init(&gpu->renderer, &renderer_impl, WLR_BUFFER_CAP_DATA_PTR);
    return gpu;
failed:
    destroy_renderer(&gpu->renderer);
    return NULL;
}

bool accel_supports(const struct Accel* gpu, uint64_t provider, uint64_t layouts) {
    return gpu->renderer_info.provider == provider && (gpu->renderer_info.exports & layouts);
}

bool accel_publish(struct Accel* gpu, struct wl_display* wayland) {
    if (!renderer_imports(&gpu->renderer_info))
        return true; // SHM composition remains usable on an export-only renderer.
    if ((gpu->renderer_info.flags & TU_RENDER_PRESENT_SLOTS) &&
        (renderer_imports(&gpu->renderer_info) & TU_RENDER_PRIVATE_COLOR_ACQUIRE)) {
        struct tunix_render_provider info;
        gpu->slots = tunix_render_connect(gpu->renderer_info.provider, 0, &info);
        if (gpu->slots >= 0)
            gpu->slot_sequence = info.result.sequence;
    }
    if (!wl_global_create(wayland, &tunix_buffer_manager_v1_interface, 3, gpu, bind_manager))
        return false;
    wlr_buffer_register_resource_interface(&import_wire);
    return true;
}

struct wlr_renderer* accel_renderer(struct Accel* gpu) {
    return &gpu->renderer;
}

struct AccelTarget* accel_flush(struct Accel* gpu, struct wlr_buffer* buffer) {
    glFlush();
    return glGetError() == GL_NO_ERROR ? find_target(gpu, buffer) : NULL;
}

bool accel_read_pixels(struct Accel* gpu, struct wlr_buffer* buffer, uint32_t* pixels) {
    struct AccelTarget* target = find_target(gpu, buffer);
    if (!target)
        return false;
    // Native targets have their scene origin at texture row zero. GLES2
    // guarantees RGBA/UNSIGNED_BYTE even without BGRA readback extensions.
    glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
    glReadPixels(0, 0, buffer->width, buffer->height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    if (glGetError() != GL_NO_ERROR)
        return false;
    const size_t count = (size_t)buffer->width * buffer->height;
    for (size_t i = 0; i < count; ++i)
        pixels[i] = 0xff000000u | (__builtin_bswap32(pixels[i]) >> 8);
    return true;
}

bool accel_present(const struct AccelTarget* target, const struct tunix_gpu_output* lease,
                   uint64_t layouts, uint64_t* exported) {
    // The event-loop thread flushed this image and will not draw into or
    // destroy it until completion. Export does not require a current context.
    const int fd = eglExportTunixImageForLayoutsTUNIX(target->display, target->frame, layouts);
    if (fd < 0)
        return false;
    if (exported) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        *exported = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
    }
    const int result = tunix_display_present_gpu(lease, fd);
    close(fd);
    return result == 0;
}

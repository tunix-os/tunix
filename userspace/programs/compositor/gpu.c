// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "latency_trace.h"
#include "gpu.h"
#include "pointer.h"
#include "scene.h"
#include "tunix-buffer-v1-server.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/egltunix.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <tunix/display_inventory.h>
#include <tunix/render_allocation.h>
#include <tunix/render_selection.h>
#include <unistd.h>
#include <wayland-server.h>

struct Graphics {
    struct tunix_gpu_output scanout;
    uint64_t provider;
    EGLDisplay display;
    EGLContext context;
    EGLImage frame;
    GLuint target, framebuffer, program, geometry, cursor;
    GLint origin, size, swizzle, solid, texture_limit;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC import_image;
};

struct GraphicsBuffer {
    struct Graphics* graphics;
    GLuint texture;
    int width, height;
    size_t refs;
};

static const char vertex_shader[] = "attribute vec2 vertex;\n"
                                    "uniform vec2 origin, size;\n"
                                    "varying vec2 texcoord;\n"
                                    "void main() {\n"
                                    "   texcoord = vertex;\n"
                                    "   gl_Position = vec4(origin + vertex * size, 0.0, 1.0);\n"
                                    "}\n";
static const char fragment_shader[] = "precision mediump float;\n"
                                      "varying vec2 texcoord;\n"
                                      "uniform sampler2D pixels;\n"
                                      "uniform bool swizzle, solid;\n"
                                      "void main() {\n"
                                      "   vec4 value = texture2D(pixels, texcoord);\n"
                                      "   if (swizzle) value = value.bgra;\n"
                                      "   if (solid) value.a = 1.0;\n"
                                      "   gl_FragColor = value;\n"
                                      "}\n";

static GLuint compile(GLenum type, const char* text) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &text, NULL);
    glCompileShader(shader);
    GLint pass = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &pass);
    if (pass)
        return shader;
    char message[192];
    GLsizei bytes = 0;
    glGetShaderInfoLog(shader, sizeof(message), &bytes, message);
    fprintf(stderr, "twc: shader compile: %.*s\n", (int)bytes, message);
    glDeleteShader(shader);
    return 0;
}

static void texture_parameters(void) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static bool create_scene(struct Graphics* gpu) {
    GLuint vertex = compile(GL_VERTEX_SHADER, vertex_shader);
    GLuint fragment = compile(GL_FRAGMENT_SHADER, fragment_shader);
    GLint linked = GL_FALSE;
    if (vertex && fragment) {
        gpu->program = glCreateProgram();
        glAttachShader(gpu->program, vertex);
        glAttachShader(gpu->program, fragment);
        glBindAttribLocation(gpu->program, 0, "vertex");
        glLinkProgram(gpu->program);
        glGetProgramiv(gpu->program, GL_LINK_STATUS, &linked);
    }
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    if (!linked)
        return false;
    glUseProgram(gpu->program);
    gpu->origin = glGetUniformLocation(gpu->program, "origin");
    gpu->size = glGetUniformLocation(gpu->program, "size");
    gpu->swizzle = glGetUniformLocation(gpu->program, "swizzle");
    gpu->solid = glGetUniformLocation(gpu->program, "solid");
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &gpu->texture_limit);

    const GLfloat quad[] = {0, 0, 1, 0, 0, 1, 1, 1};
    glGenBuffers(1, &gpu->geometry);
    glBindBuffer(GL_ARRAY_BUFFER, gpu->geometry);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_DITHER);

    glGenTextures(1, &gpu->cursor);
    glBindTexture(GL_TEXTURE_2D, gpu->cursor);
    texture_parameters();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, POINTER_SIZE, POINTER_SIZE, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, pointer_pixels);

    glGenTextures(1, &gpu->target);
    glBindTexture(GL_TEXTURE_2D, gpu->target);
    texture_parameters();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, gpu->scanout.width, gpu->scanout.height, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &gpu->framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, gpu->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gpu->target, 0);
    glViewport(0, 0, gpu->scanout.width, gpu->scanout.height);
    if (glGetError() || glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    gpu->frame = eglCreateImage(gpu->display, gpu->context, EGL_GL_TEXTURE_2D,
                                (EGLClientBuffer)(uintptr_t)gpu->target, NULL);
    return gpu->frame != EGL_NO_IMAGE;
}

bool graphics_start(struct Output* output, int scope, unsigned connector) {
    struct Graphics* gpu = calloc(1, sizeof(*gpu));
    if (!gpu)
        return false;
    gpu->scanout.fd = -1;
    output->gpu = gpu;
    if (tunix_display_begin_gpu_output(scope, connector, &gpu->scanout, &output->metadata))
        goto fail;
    gpu->provider = gpu->scanout.provider;

    const uint64_t previous = tunix_render_select(gpu->provider);
    gpu->display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    const EGLBoolean initialized =
        gpu->display != EGL_NO_DISPLAY && eglInitialize(gpu->display, NULL, NULL);
    tunix_render_select(previous);
    if (!initialized || !eglBindAPI(EGL_OPENGL_ES_API))
        goto egl_error;
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                            EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLint count;
    EGLConfig config;
    if (!eglChooseConfig(gpu->display, attrs, &config, 1, &count) || !count)
        goto egl_error;
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    gpu->context = eglCreateContext(gpu->display, config, EGL_NO_CONTEXT, version);
    if (gpu->context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(gpu->display, EGL_NO_SURFACE, EGL_NO_SURFACE, gpu->context))
        goto egl_error;
    gpu->import_image =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!gpu->import_image || !create_scene(gpu))
        goto egl_error;
    output->width = gpu->scanout.width;
    output->height = gpu->scanout.height;
    output->present = graphics_present;
    return true;

egl_error:
    fprintf(stderr, "twc: GPU composition setup failed (EGL %#x, GL %#x)\n", eglGetError(),
            glGetError());
    errno = EIO;
fail: {
    const int error = errno;
    graphics_stop(output);
    errno = error;
    return false;
}
}

int graphics_stop(struct Output* output) {
    struct Graphics* gpu = output->gpu;
    output->gpu = NULL;
    if (!gpu)
        return 0;
    if (gpu->frame)
        eglDestroyImage(gpu->display, gpu->frame);
    if (gpu->context) {
        glDeleteFramebuffers(1, &gpu->framebuffer);
        glDeleteTextures(1, &gpu->target);
        glDeleteTextures(1, &gpu->cursor);
        glDeleteBuffers(1, &gpu->geometry);
        glDeleteProgram(gpu->program);
        eglMakeCurrent(gpu->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(gpu->display, gpu->context);
    }
    if (gpu->display)
        eglTerminate(gpu->display);
    const int status = gpu->scanout.fd >= 0 ? tunix_display_end_gpu(&gpu->scanout) : 0;
    free(gpu);
    return status;
}

bool graphics_park(struct Output* output) {
    return tunix_display_end_gpu(&output->gpu->scanout) == 0;
}

bool graphics_resume(struct Output* output, int scope, unsigned connector) {
    struct Graphics* gpu = output->gpu;
    if (gpu->scanout.fd >= 0 ||
        tunix_display_begin_gpu_output(scope, connector, &gpu->scanout, &output->metadata))
        return false;
    if (gpu->scanout.provider != gpu->provider || gpu->scanout.width != output->width ||
        gpu->scanout.height != output->height) {
        tunix_display_end_gpu(&gpu->scanout);
        errno = ESTALE;
        return false;
    }
    return true;
}

void graphics_buffer_put(struct GraphicsBuffer* buffer) {
    if (buffer && !--buffer->refs) {
        glDeleteTextures(1, &buffer->texture);
        free(buffer);
    }
}

static void destroy_buffer(struct wl_resource* buffer) {
    graphics_buffer_put(wl_resource_get_user_data(buffer));
}

static void destroy_resource(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_buffer_interface buffer_api = {.destroy = destroy_resource};

static void allocate_buffer(struct wl_client* client, struct wl_resource* manager, uint32_t id,
                            int fd) {
    struct Graphics* gpu = wl_resource_get_user_data(manager);
    struct tunix_render_allocation allocation;
    if (ioctl(fd, TU_RENDER_DESCRIBE, &allocation) || allocation.provider != gpu->provider ||
        allocation.layout.rights != TU_RENDER_SAMPLE || !allocation.layout.width ||
        !allocation.layout.height || allocation.layout.width > INT_MAX ||
        allocation.layout.height > INT_MAX) {
        close(fd);
        wl_resource_post_error(manager, TUNIX_BUFFER_MANAGER_V1_ERROR_INVALID_ALLOCATION,
                               "expected a sample-only allocation from this render provider");
        return;
    }
    EGLImage image = eglImportTunixImageTUNIX(gpu->display, fd);
    close(fd);
    if (image == EGL_NO_IMAGE) {
        wl_resource_post_error(manager, TUNIX_BUFFER_MANAGER_V1_ERROR_INVALID_ALLOCATION,
                               "GPU could not import an immutable allocation");
        return;
    }
    struct GraphicsBuffer* buffer = calloc(1, sizeof(*buffer));
    if (!buffer) {
        eglDestroyImage(gpu->display, image);
        wl_client_post_no_memory(client);
        return;
    }
    *buffer = (struct GraphicsBuffer){
        .graphics = gpu,
        .width = allocation.layout.width,
        .height = allocation.layout.height,
        .refs = 1,
    };
    glGenTextures(1, &buffer->texture);
    glBindTexture(GL_TEXTURE_2D, buffer->texture);
    texture_parameters();
    gpu->import_image(GL_TEXTURE_2D, (GLeglImageOES)image);
    eglDestroyImage(gpu->display, image);
    if (glGetError()) {
        graphics_buffer_put(buffer);
        wl_resource_post_error(manager, TUNIX_BUFFER_MANAGER_V1_ERROR_INVALID_ALLOCATION,
                               "allocation is not a texture for this context");
        return;
    }
    struct wl_resource* resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (!resource) {
        graphics_buffer_put(buffer);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &buffer_api, buffer, destroy_buffer);
}

struct GraphicsBuffer* graphics_buffer(struct wl_resource* buffer, struct Graphics* gpu, int* width,
                                       int* height) {
    if (!wl_resource_instance_of(buffer, &wl_buffer_interface, &buffer_api))
        return NULL;
    struct GraphicsBuffer* image = wl_resource_get_user_data(buffer);
    if (image->graphics != gpu)
        return NULL;
    ++image->refs;
    *width = image->width;
    *height = image->height;
    return image;
}

static const struct tunix_buffer_manager_v1_interface manager_api = {
    .destroy = destroy_resource,
    .create_buffer = allocate_buffer,
};

static void bind_manager(struct wl_client* client, void* gpu, uint32_t version, uint32_t id) {
    struct wl_resource* resource =
        wl_resource_create(client, &tunix_buffer_manager_v1_interface, version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &manager_api, gpu, NULL);
    if (version >= 2) {
        const uint64_t provider = ((struct Graphics*)gpu)->provider;
        tunix_buffer_manager_v1_send_device(resource, provider >> 32, (uint32_t)provider, 1);
    }
}

bool graphics_protocol(struct wl_display* display, struct Graphics* gpu) {
    return wl_global_create(display, &tunix_buffer_manager_v1_interface, 2, gpu, bind_manager);
}

bool graphics_fits_texture(const struct Graphics* gpu, int width, int height) {
    return width <= gpu->texture_limit && height <= gpu->texture_limit;
}

bool graphics_upload(struct Graphics* gpu, unsigned* texture, pixman_image_t* image,
                     const pixman_box32_t* box, bool fresh) {
    (void)gpu;
    if (!*texture) {
        glGenTextures(1, texture);
        glBindTexture(GL_TEXTURE_2D, *texture);
        texture_parameters();
    } else {
        glBindTexture(GL_TEXTURE_2D, *texture);
    }
    const GLint width = pixman_image_get_width(image), height = pixman_image_get_height(image);
    if (fresh)
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    const GLint stride = pixman_image_get_stride(image) / 4;
    const uint32_t* pixels = pixman_image_get_data(image) + (size_t)stride * box->y1 + box->x1;
    glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, stride);
    glTexSubImage2D(GL_TEXTURE_2D, 0, box->x1, box->y1, box->x2 - box->x1, box->y2 - box->y1,
                    GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
    return glGetError() == GL_NO_ERROR;
}

void graphics_free_texture(unsigned* texture) {
    if (*texture)
        glDeleteTextures(1, texture);
    *texture = 0;
}

static void scissor(const pixman_box32_t* box) {
    glScissor(box->x1, box->y1, box->x2 - box->x1, box->y2 - box->y1);
}

void graphics_begin(const pixman_box32_t* box) {
    glEnable(GL_SCISSOR_TEST);
    scissor(box);
    glClearColor(24.0f / 255, 32.0f / 255, 48.0f / 255, 1);
    glClear(GL_COLOR_BUFFER_BIT);
}

void graphics_draw(struct Graphics* gpu, const struct GraphicsBuffer* buffer, unsigned texture,
                   bool opaque, int x, int y, int width, int height) {
    const float half_width = gpu->scanout.width * 0.5f, half_height = gpu->scanout.height * 0.5f;
    /* Native scanout and DRI window exports both use row zero at the top.
     * Compose into the offscreen target in that same storage order. */
    glUniform2f(gpu->origin, x / half_width - 1, y / half_height - 1);
    glUniform2f(gpu->size, width / half_width, height / half_height);
    glUniform1i(gpu->swizzle, !buffer);
    glUniform1i(gpu->solid, opaque);
    if (opaque)
        glDisable(GL_BLEND);
    else
        glEnable(GL_BLEND);
    glBindTexture(GL_TEXTURE_2D, buffer ? buffer->texture : texture);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void graphics_cursor(struct Graphics* gpu, const pixman_box32_t* box, int x, int y) {
    if (x < box->x2 && y < box->y2 && x + POINTER_SIZE > box->x1 && y + POINTER_SIZE > box->y1)
        graphics_draw(gpu, NULL, gpu->cursor, false, x, y, POINTER_SIZE, POINTER_SIZE);
}

int graphics_present(struct Output* output, const pixman_region32_t* damage) {
    (void)damage;
    struct Graphics* gpu = output->gpu;
    glFlush();
    if (glGetError()) {
        errno = EIO;
        return -1;
    }
    const int fd = eglExportTunixImageTUNIX(gpu->display, gpu->frame);
    if (fd < 0) {
        errno = EIO;
        return -1;
    }
    PROBE_STAMP(submit);
    const int status = tunix_display_present_gpu(&gpu->scanout, fd);
    close(fd);
    return status;
}

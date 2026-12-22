// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include "latency_load.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t stop;

uint64_t latency_clock(clockid_t clock) {
    struct timespec time;
    if (clock_gettime(clock, &time))
        _exit(1);
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static void stop_worker(int signal) {
    (void)signal;
    stop = 1;
}

static bool ready(int fd) {
    return write(fd, "r", 1) == 1;
}

static bool cpu_load(int fd, struct LatencyWork* work) {
    volatile uint64_t value = 1;
    if (!ready(fd))
        return false;
    while (!stop) {
        for (unsigned i = 0; i < 8192; ++i)
            value = value * UINT64_C(6364136223846793005) + 1;
        work->units += 8192;
        ++work->batches;
    }
    return true;
}

static bool io_load(int report, struct LatencyWork* work) {
    const char* directory = getenv("LATENCY_IO_DIRECTORY");
    if (!directory)
        directory = getenv("HOME");
    char path[512];
    if (!directory ||
        snprintf(path, sizeof(path), "%s/w9-io-XXXXXX", directory) >= (int)sizeof(path))
        return false;
    const int fd = mkstemp(path);
    if (fd < 0)
        return false;

    enum { block_bytes = 64 * 1024, file_bytes = 8 * 1024 * 1024 };

    char* data = malloc(block_bytes);
    bool ok = !unlink(path) && data && !ftruncate(fd, file_bytes);
    if (ok) {
        memset(data, 0x5a, block_bytes);
        // Prepare reusable extents before admitting the measurement.
        for (off_t offset = 0; offset < file_bytes && ok; offset += block_bytes)
            ok = pwrite(fd, data, block_bytes, offset) == block_bytes;
        ok = ok && !fdatasync(fd) && ready(report);
    }
    off_t offset = 0;
    while (ok && !stop) {
        ok = pwrite(fd, data, block_bytes, offset) == block_bytes;
        offset = (offset + block_bytes) % file_bytes;
        if (ok) {
            work->units += block_bytes;
            // Flush every MiB to keep actual device I/O in the workload.
            if (!(work->units % (1024 * 1024))) {
                ok = !fdatasync(fd);
                ++work->batches;
            }
        }
    }
    free(data);
    return !close(fd) && ok;
}

static GLuint shader(GLenum type, const char* source) {
    const GLuint object = glCreateShader(type);
    glShaderSource(object, 1, &source, NULL);
    glCompileShader(object);
    GLint compiled;
    glGetShaderiv(object, GL_COMPILE_STATUS, &compiled);
    if (compiled)
        return object;
    glDeleteShader(object);
    return 0;
}

static bool gpu_load(int fd, struct LatencyWork* work) {
#ifdef __tunix__
    if (setenv("GALLIUM_DRIVER", "virpipe", 1))
        return false;
#endif
    const EGLDisplay display =
        eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    const EGLint config_attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                   EGL_OPENGL_ES2_BIT, EGL_NONE};
    const EGLint context_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

    enum { width = 1280, height = 720, draws = 4 };

    EGLConfig config;
    EGLint count;
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL) ||
        !eglBindAPI(EGL_OPENGL_ES_API) ||
        !eglChooseConfig(display, config_attrs, &config, 1, &count) || !count)
        return false;
    const EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attrs);
    if (context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
        return false;
    const char* renderer = (const char*)glGetString(GL_RENDERER);
    if (!renderer || !strstr(renderer, "virgl"))
        return false;

    const GLuint vs = shader(GL_VERTEX_SHADER, "attribute vec2 point;"
                                               "void main() { gl_Position=vec4(point,0.,1.); }");
    const GLuint fs =
        shader(GL_FRAGMENT_SHADER, "precision mediump float; uniform float phase;"
                                   "void main() { vec2 p=gl_FragCoord.xy*.01;"
                                   "float t=sin(p.x+phase)+cos(p.y-phase);"
                                   "gl_FragColor=vec4(.5+.2*t,fract(t),fract(p.x*p.y+t),1.); }");
    if (!vs || !fs)
        return false;
    const GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "point");
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked)
        return false;
    GLuint texture, framebuffer;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    glUseProgram(program);
    const GLint phase = glGetUniformLocation(program, "phase");
    const GLfloat points[] = {-1, -1, 3, -1, -1, 3};
    GLuint vertices;
    glGenBuffers(1, &vertices);
    glBindBuffer(GL_ARRAY_BUFFER, vertices);
    glBufferData(GL_ARRAY_BUFFER, sizeof(points), points, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glEnableVertexAttribArray(0);
    glViewport(0, 0, width, height);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    // Qualify the offscreen target once before timing. The measured batches
    // write the actual texture and stop at a fence without a CPU readback.
    unsigned char pixel[4] = {0};
    glReadPixels(width / 2, height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    bool ok = pixel[0] > 20 && pixel[3] == 255 && !glGetError() && ready(fd);
    while (ok && !stop) {
        for (unsigned draw = 0; draw < draws; ++draw) {
            glUniform1f(phase, (work->units + draw) % 64);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        glFinish();
        ok = !glGetError();
        work->units += draws;
        ++work->batches;
    }
    glDeleteBuffers(1, &vertices);
    glDeleteProgram(program);
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &texture);
    return eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) &&
           eglDestroyContext(display, context) && eglTerminate(display) && ok;
}

int latency_worker_start(struct LatencyWorker* worker, enum LoadKind kind) {
    int pipefd[2];
    if (pipe(pipefd))
        return -1;
    const pid_t pid = fork();
    if (!pid) {
        close(pipefd[0]);
        const struct sigaction action = {.sa_handler = stop_worker};
        if (sigaction(SIGUSR1, &action, NULL))
            _exit(1);
        struct LatencyWork work = {0};
        const uint64_t start = latency_clock(CLOCK_MONOTONIC);
        const uint64_t cpu = latency_clock(CLOCK_PROCESS_CPUTIME_ID);
        bool ok = kind == LOAD_CPU  ? cpu_load(pipefd[1], &work)
                  : kind == LOAD_IO ? io_load(pipefd[1], &work)
                                    : gpu_load(pipefd[1], &work);
        work.elapsed_ns = latency_clock(CLOCK_MONOTONIC) - start;
        work.cpu_ns = latency_clock(CLOCK_PROCESS_CPUTIME_ID) - cpu;
        _exit(!(ok && work.batches && write(pipefd[1], &work, sizeof(work)) == sizeof(work)));
    }
    close(pipefd[1]);
    char byte;
    if (pid > 0 && read(pipefd[0], &byte, 1) == 1 && byte == 'r') {
        *worker = (struct LatencyWorker){pid, pipefd[0]};
        return 0;
    }
    close(pipefd[0]);
    if (pid > 0)
        waitpid(pid, NULL, 0);
    return -1;
}

int latency_worker_stop(struct LatencyWorker* worker, struct LatencyWork* work) {
    if (!worker->pid)
        return -1;
    kill(worker->pid, SIGUSR1);
    const bool reported = read(worker->report, work, sizeof(*work)) == sizeof(*work);
    close(worker->report);
    int status;
    const bool exited = waitpid(worker->pid, &status, 0) == worker->pid && WIFEXITED(status) &&
                        !WEXITSTATUS(status);
    worker->pid = 0;
    return reported && exited ? 0 : -1;
}

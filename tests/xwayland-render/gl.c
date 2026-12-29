// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Exercise both Mesa X11 loaders through their application-facing entry
// points. The desktop fixture checks the visible pixels separately.
#define GLX_GLXEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/egltunix_render.h>
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xutil.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <tunix/render_selection.h>
#include <unistd.h>

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "X11 GL failed at %d %s EGL=%x\n", __LINE__, #condition,               \
                    eglGetError());                                                                \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static unsigned long long now_ns(void) {
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (unsigned long long)t.tv_sec * 1000000000 + t.tv_nsec;
}

// Modern applications often create a core-profile context on an offscreen
// surface before opening a window. Exercise that path independently of the
// legacy compatibility context and the window's Present subscription.
static void check_offscreen(void) {
    GLint profile = 0;
    glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile);
    CHECK(profile & GL_CONTEXT_CORE_PROFILE_BIT);
    glClearColor(1, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    // The tile cache may still have a writable transfer mapped. The
    // nested read must see this clear, even before a front-buffer flush.
    unsigned char rgb[4] = {0};
    glReadPixels(24, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgb);
    CHECK(glGetError() == GL_NO_ERROR);
    CHECK(rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 255);
    glFinish();
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgb);
    CHECK(glGetError() == GL_NO_ERROR);
    CHECK(rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 255);
}

static void glx_pbuffer(Display* dpy) {
    const int select[] = {GLX_DRAWABLE_TYPE,
                          GLX_PBUFFER_BIT,
                          GLX_RENDER_TYPE,
                          GLX_RGBA_BIT,
                          GLX_RED_SIZE,
                          8,
                          GLX_GREEN_SIZE,
                          8,
                          GLX_BLUE_SIZE,
                          8,
                          None};
    const int attrs[] = {GLX_CONTEXT_MAJOR_VERSION_ARB,
                         3,
                         GLX_CONTEXT_MINOR_VERSION_ARB,
                         2,
                         GLX_CONTEXT_PROFILE_MASK_ARB,
                         GLX_CONTEXT_CORE_PROFILE_BIT_ARB,
                         None};
    const int dims[] = {GLX_PBUFFER_WIDTH, 25, GLX_PBUFFER_HEIGHT, 17, None};
    int count;
    GLXFBConfig* configs = glXChooseFBConfig(dpy, DefaultScreen(dpy), select, &count);
    CHECK(configs && count);
    PFNGLXCREATECONTEXTATTRIBSARBPROC create =
        (PFNGLXCREATECONTEXTATTRIBSARBPROC)glXGetProcAddressARB(
            (const GLubyte*)"glXCreateContextAttribsARB");
    CHECK(create);
    GLXContext context = create(dpy, configs[0], NULL, True, attrs);
    CHECK(context && glXIsDirect(dpy, context));
    GLXPbuffer target = glXCreatePbuffer(dpy, configs[0], dims);
    CHECK(target && glXMakeContextCurrent(dpy, target, target, context));
    CHECK(glXGetCurrentReadDrawable() == target);
    check_offscreen();
    CHECK(glXMakeContextCurrent(dpy, None, None, NULL));
    glXDestroyPbuffer(dpy, target);
    glXDestroyContext(dpy, context);
    XFree(configs);
}

static void egl_pbuffer(EGLDisplay display) {
    const EGLint select[] = {EGL_SURFACE_TYPE,
                             EGL_PBUFFER_BIT,
                             EGL_RENDERABLE_TYPE,
                             EGL_OPENGL_BIT,
                             EGL_RED_SIZE,
                             8,
                             EGL_GREEN_SIZE,
                             8,
                             EGL_BLUE_SIZE,
                             8,
                             EGL_NONE};
    const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION,
                            3,
                            EGL_CONTEXT_MINOR_VERSION,
                            2,
                            EGL_CONTEXT_OPENGL_PROFILE_MASK,
                            EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
                            EGL_NONE};
    const EGLint dims[] = {EGL_WIDTH, 25, EGL_HEIGHT, 17, EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglChooseConfig(display, select, &config, 1, &count) && count);
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, attrs);
    CHECK(context);
    EGLSurface target = eglCreatePbufferSurface(display, config, dims);
    CHECK(target && eglMakeCurrent(display, target, target, context));
    check_offscreen();
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroySurface(display, target) && eglDestroyContext(display, context));
}

static Window make_window(Display* dpy, XVisualInfo* vi, Colormap* map) {
    Window root = RootWindow(dpy, vi->screen);
    *map = XCreateColormap(dpy, root, vi->visual, AllocNone);
    XSetWindowAttributes attrs = {
        .colormap = *map, .border_pixel = 0, .event_mask = StructureNotifyMask | ExposureMask};
    Window window = XCreateWindow(dpy, root, 48, 48, 320, 200, 0, vi->depth, InputOutput,
                                  vi->visual, CWBorderPixel | CWColormap | CWEventMask, &attrs);
    XMapWindow(dpy, window);
    XEvent event;
    XWindowEvent(dpy, window, ExposureMask, &event);
    return window;
}

static XVisualInfo* egl_visual(Display* dpy, EGLDisplay display, EGLConfig* config) {
    EGLint count, id;
    const EGLint attrs[] = {EGL_SURFACE_TYPE,
                            EGL_WINDOW_BIT,
                            EGL_RENDERABLE_TYPE,
                            EGL_OPENGL_BIT,
                            EGL_RED_SIZE,
                            8,
                            EGL_GREEN_SIZE,
                            8,
                            EGL_BLUE_SIZE,
                            8,
                            EGL_NONE};
    CHECK(eglChooseConfig(display, attrs, config, 1, &count) && count);
    CHECK(eglGetConfigAttrib(display, *config, EGL_NATIVE_VISUAL_ID, &id));
    int matches;
    XVisualInfo target = {.visualid = (VisualID)id};
    return XGetVisualInfo(dpy, VisualIDMask, &target, &matches);
}

int main(int argc, char** argv) {
    CHECK(argc == 3);
    const bool glx = !strcmp(argv[1], "glx");
    const bool gpu = !strcmp(argv[2], "gpu");
    const char* api = glx ? "GLX" : "EGL-X11";
    Display* dpy = XOpenDisplay(NULL);
    CHECK(dpy);
    XVisualInfo* vi;
    EGLConfig config;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    GLXContext gl_context = NULL;
    PFNGLXSWAPINTERVALMESAPROC interval = NULL;
    if (glx) {
        int major, minor;
        CHECK(glXQueryVersion(dpy, &major, &minor) && major == 1 && minor >= 3);
        glx_pbuffer(dpy);
        int attrs[] = {
            GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None};
        vi = glXChooseVisual(dpy, DefaultScreen(dpy), attrs);
    } else {
        display = eglGetPlatformDisplay(EGL_PLATFORM_X11_KHR, dpy, NULL);
        CHECK(display && display == eglGetDisplay(dpy));
        CHECK(eglInitialize(display, NULL, NULL) && eglBindAPI(EGL_OPENGL_API));
        egl_pbuffer(display);
        vi = egl_visual(dpy, display, &config);
    }
    CHECK(vi);
    Colormap map;
    Window win = make_window(dpy, vi, &map);
    if (glx) {
        gl_context = glXCreateContext(dpy, vi, NULL, True);
        CHECK(gl_context && glXIsDirect(dpy, gl_context));
        CHECK(glXMakeCurrent(dpy, win, gl_context));
        PFNGLXQUERYCURRENTRENDERERINTEGERMESAPROC query =
            (PFNGLXQUERYCURRENTRENDERERINTEGERMESAPROC)glXGetProcAddress(
                (const GLubyte*)"glXQueryCurrentRendererIntegerMESA");
        interval =
            (PFNGLXSWAPINTERVALMESAPROC)glXGetProcAddress((const GLubyte*)"glXSwapIntervalMESA");
        CHECK(query && interval);
        unsigned accelerated;
        CHECK(query(GLX_RENDERER_ACCELERATED_MESA, &accelerated));
        CHECK(!!accelerated == gpu);
    } else {
        struct tunix_render_provider renderer;
        CHECK(eglQueryTunixRendererTUNIX(display, &renderer) && !!renderer.provider == gpu);
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, NULL);
        CHECK(context);
        surface = eglCreateWindowSurface(display, config, win, NULL);
        CHECK(surface && eglMakeCurrent(display, surface, surface, context));
    }
    XFree(vi);
    fprintf(stderr, "%s %s, %s\n", api, glGetString(GL_VERSION), glGetString(GL_RENDERER));

    for (int pass = 0; pass < 2; pass++) {
        if (pass) {
            XResizeWindow(dpy, win, 412, 262);
            XSync(dpy, False);
        }
        if (glx) {
            if (gpu)
                CHECK(interval(!pass) == 0);
        } else
            CHECK(eglSwapInterval(display, !pass));

        unsigned long long start = now_ns();
        for (int frame = 0; frame < 20; frame++) {
            glClearColor(217.f / 255, 57.f / 255, (44.f + frame) / 255, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, 0, 128, 100);
            glClearColor(33.f / 255, 182.f / 255, 194.f / 255, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glDisable(GL_SCISSOR_TEST);
            if (frame == 19) {
                unsigned char pixel[4];
                glReadPixels(10, 12, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
                CHECK(pixel[0] == 33 && pixel[1] == 182 && pixel[2] == 194);
            }
            CHECK(glGetError() == GL_NO_ERROR);
            if (glx)
                glXSwapBuffers(dpy, win);
            else
                CHECK(eglSwapBuffers(display, surface));
        }
        fprintf(stderr, "%s interval=%s 20 swaps in %llu us\n", api,
                gpu ? (pass ? "0" : "1") : "unpaced", (now_ns() - start) / 1000);
    }
    // Swaps are asynchronous. Allow the external screenshot oracle to catch
    // the completed frame, then test X11's independent view of its orientation.
    usleep(950000);
    XWindowAttributes attrs;
    CHECK(XGetWindowAttributes(dpy, win, &attrs) && attrs.width == 412 && attrs.height == 262);
    XImage* image = XGetImage(dpy, win, 0, 0, attrs.width, attrs.height, AllPlanes, ZPixmap);
    CHECK(image);
    fprintf(stderr, "%s pixels=%lx/%lx\n", api, XGetPixel(image, 10, 10),
            XGetPixel(image, 10, 252));
    CHECK((XGetPixel(image, 10, 10) & 0xffffff) == 0xd9393f);
    CHECK((XGetPixel(image, 10, 252) & 0xffffff) == 0x21b6c2);
    XDestroyImage(image);
    if (glx) {
        CHECK(glXMakeCurrent(dpy, None, NULL));
        glXDestroyContext(dpy, gl_context);
    } else {
        CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
        CHECK(eglDestroySurface(display, surface));
        CHECK(eglDestroyContext(display, context));
        CHECK(eglTerminate(display));
    }
    XDestroyWindow(dpy, win);
    XFreeColormap(dpy, map);
    XCloseDisplay(dpy);
    fprintf(stderr, "%s %s passed\n", api, argv[2]);
    return 0;
}

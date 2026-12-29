// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Independent clients in one event loop. The Wayland connection uses the
// public socket and can neither bind the XWM pairing nor the shell controls.
#include "checks.h"
#include "primary.h"
#include "xdg.h"
#include <X11/Xatom.h>
#include <sys/mman.h>

static const char mime[] = "text/plain;charset=utf-8";
static const char from_wl[] = "Wayland → X11";
static const char from_x[] = "X11 → Wayland";
static const char primary_wl[] = "Wayland mark";
static const char primary_x[] = "X11 mark";

struct Bridge {
    struct wl_display* display;
    struct wl_compositor* compositor;
    struct xdg_wm_base* shell;
    struct wl_surface* surface;
    struct wl_shm* shm;
    struct wl_seat* seat;
    struct wl_data_device_manager* manager;
    struct wl_data_device* device;
    struct wl_data_offer *selection, *drop_offer;
    struct zwp_primary_selection_device_manager_v1* primary_manager;
    struct zwp_primary_selection_device_v1* primary_device;
    struct zwp_primary_selection_offer_v1* primary;
    bool primary_cancelled;
    bool dropped;
    struct wl_data_source* source;
    uint32_t serial, press;
    bool cancelled, configured, pointer, accepted, finished;
    Display* x;
    Window window;
    Atom clipboard, utf8, property, targets;
};

static void global(void* data, struct wl_registry* registry, uint32_t id, const char* interface,
                   uint32_t version) {
    struct Bridge* b = data;
    CHECK(strcmp(interface, "xwayland_shell_v1") && strcmp(interface, "tvvt_shell_v1") &&
          strcmp(interface, "zwlr_layer_shell_v1"));
    if (!strcmp(interface, "wl_compositor"))
        b->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
    if (!strcmp(interface, "wl_shm"))
        b->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    if (!strcmp(interface, "xdg_wm_base"))
        b->shell = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
    if (!strcmp(interface, "wl_seat"))
        b->seat = wl_registry_bind(registry, id, &wl_seat_interface, 1);
    if (!strcmp(interface, zwp_primary_selection_device_manager_v1_interface.name))
        b->primary_manager =
            wl_registry_bind(registry, id, &zwp_primary_selection_device_manager_v1_interface, 1);
    if (!strcmp(interface, "wl_data_device_manager")) {
        CHECK(version >= 3);
        b->manager = wl_registry_bind(registry, id, &wl_data_device_manager_interface, 3);
    }
}

static void ping(void* data, struct xdg_wm_base* shell, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(shell, serial);
}

static void configure(void* data, struct xdg_surface* surface, uint32_t serial) {
    xdg_surface_ack_configure(surface, serial);
    ((struct Bridge*)data)->configured = true;
}

static void keymap(void* data, struct wl_keyboard* keyboard, uint32_t format, int fd,
                   uint32_t size) {
    (void)data;
    (void)keyboard;
    (void)format;
    (void)size;
    close(fd);
}

static void enter(void* data, struct wl_keyboard* keyboard, uint32_t serial,
                  struct wl_surface* surface, struct wl_array* keys) {
    (void)keyboard;
    (void)surface;
    (void)keys;
    ((struct Bridge*)data)->serial = serial;
}

static void leave(void* data, struct wl_keyboard* keyboard, uint32_t serial,
                  struct wl_surface* surface) {
    (void)keyboard;
    (void)surface;
    (void)serial;
    ((struct Bridge*)data)->serial = 0;
}

static void mods(void* data, struct wl_keyboard* keyboard, uint32_t serial, uint32_t depressed,
                 uint32_t latched, uint32_t locked, uint32_t group) {
    (void)data;
    (void)keyboard;
    (void)serial;
    (void)depressed;
    (void)latched;
    (void)locked;
    (void)group;
}

static void offer(void* data, struct wl_data_device* device, struct wl_data_offer* offer) {
    (void)data;
    (void)device;
    (void)offer;
}

static void selection(void* data, struct wl_data_device* device, struct wl_data_offer* offer) {
    (void)device;
    struct Bridge* b = data;
    if (b->selection)
        wl_data_offer_destroy(b->selection);
    b->selection = offer;
}

static void drag_enter(void* data, struct wl_data_device* device, uint32_t serial,
                       struct wl_surface* surface, wl_fixed_t x, wl_fixed_t y,
                       struct wl_data_offer* offer) {
    (void)device;
    struct Bridge* b = data;
    CHECK(surface == b->surface && x >= 0 && y >= 0 && offer && !b->drop_offer);
    b->drop_offer = offer;
    wl_data_offer_set_actions(offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                              WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    wl_data_offer_accept(offer, serial, mime);
}

static void drag_motion(void* data, struct wl_data_device* device, uint32_t time, wl_fixed_t x,
                        wl_fixed_t y) {
    (void)data;
    (void)device;
    (void)time;
    (void)x;
    (void)y;
}

static void drag_leave(void* data, struct wl_data_device* device) {
    (void)device;
    struct Bridge* b = data;
    if (b->drop_offer && !b->dropped) {
        wl_data_offer_destroy(b->drop_offer);
        b->drop_offer = NULL;
    }
}

static void drag_drop(void* data, struct wl_data_device* device) {
    (void)device;
    ((struct Bridge*)data)->dropped = true;
}

static void send_text(void* data, struct wl_data_source* source, const char* type, int fd) {
    (void)data;
    (void)source;
    CHECK(!strcmp(type, mime));
    CHECK(write(fd, from_wl, sizeof(from_wl) - 1) == sizeof(from_wl) - 1);
    close(fd);
}

static void cancelled(void* data, struct wl_data_source* source) {
    (void)source;
    ((struct Bridge*)data)->cancelled = true;
}

static void primary_offer(void* data, struct zwp_primary_selection_device_v1* device,
                          struct zwp_primary_selection_offer_v1* offer) {
    (void)data;
    (void)device;
    (void)offer;
}

static void primary_changed(void* data, struct zwp_primary_selection_device_v1* device,
                            struct zwp_primary_selection_offer_v1* offer) {
    (void)device;
    struct Bridge* b = data;
    if (b->primary)
        zwp_primary_selection_offer_v1_destroy(b->primary);
    b->primary = offer;
}

static void primary_send(void* data, struct zwp_primary_selection_source_v1* source,
                         const char* type, int fd) {
    (void)data;
    (void)source;
    CHECK(!strcmp(type, mime));
    CHECK(write(fd, primary_wl, sizeof(primary_wl) - 1) == sizeof(primary_wl) - 1);
    close(fd);
}

static void primary_cancelled(void* data, struct zwp_primary_selection_source_v1* source) {
    ((struct Bridge*)data)->primary_cancelled = true;
    zwp_primary_selection_source_v1_destroy(source);
}

// Keep PRIMARY and CLIPBOARD alive together. Each must retain its owner
// independently as the keyboard moves between X11 and native windows.
static void set_primary(struct Bridge* b) {
    static const struct zwp_primary_selection_device_v1_listener events = {
        .data_offer = primary_offer, .selection = primary_changed};
    static const struct zwp_primary_selection_source_v1_listener source_events = {
        .send = primary_send, .cancelled = primary_cancelled};
    CHECK(b->primary_manager);
    b->primary_device =
        zwp_primary_selection_device_manager_v1_get_device(b->primary_manager, b->seat);
    CHECK(!zwp_primary_selection_device_v1_add_listener(b->primary_device, &events, b));
    struct zwp_primary_selection_source_v1* source =
        zwp_primary_selection_device_manager_v1_create_source(b->primary_manager);
    CHECK(!zwp_primary_selection_source_v1_add_listener(source, &source_events, b));
    zwp_primary_selection_source_v1_offer(source, mime);
    zwp_primary_selection_device_v1_set_selection(b->primary_device, source, b->serial);
}

static void sync_wl(struct Bridge* b) {
    CHECK(wl_display_roundtrip(b->display) >= 0);
}

static void native_window(struct Bridge* b) {
    b->display = wl_display_connect(NULL);
    CHECK(b->display);
    struct wl_registry* registry = wl_display_get_registry(b->display);
    static const struct wl_registry_listener registry_events = {.global = global};
    CHECK(!wl_registry_add_listener(registry, &registry_events, b));
    sync_wl(b);
    CHECK(b->seat && b->shell && b->compositor && b->shm && b->manager);
    static const struct xdg_wm_base_listener shell_events = {.ping = ping};
    static const struct xdg_surface_listener surface_events = {.configure = configure};
    static const struct wl_keyboard_listener keyboard_events = {
        .keymap = keymap,
        .enter = enter,
        .leave = leave,
        .modifiers = mods,
    };
    static const struct wl_data_device_listener device_events = {.data_offer = offer,
                                                                 .selection = selection,
                                                                 .enter = drag_enter,
                                                                 .motion = drag_motion,
                                                                 .leave = drag_leave,
                                                                 .drop = drag_drop};
    CHECK(!xdg_wm_base_add_listener(b->shell, &shell_events, b));
    CHECK(!wl_keyboard_add_listener(wl_seat_get_keyboard(b->seat), &keyboard_events, b));
    b->device = wl_data_device_manager_get_data_device(b->manager, b->seat);
    CHECK(!wl_data_device_add_listener(b->device, &device_events, b));
    b->surface = wl_compositor_create_surface(b->compositor);
    struct xdg_surface* role = xdg_wm_base_get_xdg_surface(b->shell, b->surface);
    CHECK(!xdg_surface_add_listener(role, &surface_events, b));
    struct xdg_toplevel* window = xdg_surface_get_toplevel(role);

    enum { Width = 240, Height = 160, Bytes = Width * Height * 4 };

    xdg_toplevel_set_min_size(window, Width, Height);
    xdg_toplevel_set_max_size(window, Width, Height);
    xdg_toplevel_set_title(window, "Wayland peer");
    wl_surface_commit(b->surface);
    while (!b->configured)
        sync_wl(b);
    int fd = memfd_create("exchange", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && !ftruncate(fd, Bytes) && !fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK));
    struct wl_shm_pool* pool = wl_shm_create_pool(b->shm, fd, Bytes);
    close(fd);
    struct wl_buffer* buffer =
        wl_shm_pool_create_buffer(pool, 0, Width, Height, Width * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    wl_surface_attach(b->surface, buffer, 0, 0);
    wl_surface_damage(b->surface, 0, 0, Width, Height);
    wl_surface_commit(b->surface);
    sync_wl(b);
    CHECK(b->serial);
}

static void await_x_data(struct Bridge* b, Atom selection, bool allowed) {
    Display* d = b->x;
    XConvertSelection(d, selection, b->utf8, b->property, b->window, CurrentTime);
    XFlush(d);
    XEvent e;
    for (int i = 0; i < 100; ++i) {
        sync_wl(b);
        if (!XCheckTypedEvent(d, SelectionNotify, &e)) {
            pause_tick();
            continue;
        }
        CHECK(e.xselection.selection == selection);
        if (!allowed) {
            CHECK(e.xselection.property == None);
            return;
        }
        CHECK(e.xselection.property == b->property);
        Atom actual;
        int format;
        unsigned long count, more;
        unsigned char* data;
        CHECK(XGetWindowProperty(d, b->window, b->property, 0, sizeof(from_wl), True,
                                 AnyPropertyType, &actual, &format, &count, &more,
                                 &data) == Success);
        const char* expected = selection == XA_PRIMARY ? primary_wl : from_wl;
        CHECK(format == 8 && !more && count == strlen(expected) && !memcmp(data, expected, count));
        XFree(data);
        return;
    }
    CHECK(!"no X11 SelectionNotify");
}

static void serve_request(struct Bridge* b, XSelectionRequestEvent* r) {
    XEvent response = {.xselection = {.type = SelectionNotify,
                                      .requestor = r->requestor,
                                      .selection = r->selection,
                                      .target = r->target,
                                      .time = r->time,
                                      .property = r->property}};
    CHECK(r->selection == b->clipboard || r->selection == XA_PRIMARY ||
          r->selection == XInternAtom(b->x, "XdndSelection", False));
    if (r->target == b->targets) {
        Atom types[] = {b->targets, b->utf8};
        XChangeProperty(b->x, r->requestor, r->property, XA_ATOM, 32, PropModeReplace,
                        (unsigned char*)types, 2);
    } else if (r->target == b->utf8) {
        const char* text = r->selection == XA_PRIMARY ? primary_x : from_x;
        XChangeProperty(b->x, r->requestor, r->property, b->utf8, 8, PropModeReplace,
                        (const unsigned char*)text, strlen(text));
    } else {
        response.xselection.property = None;
    }
    CHECK(XSendEvent(b->x, r->requestor, False, 0, &response));
    XFlush(b->x);
}

static void serve(struct Bridge* b) {
    XEvent e;
    while (XCheckTypedEvent(b->x, SelectionRequest, &e))
        serve_request(b, &e.xselectionrequest);
    sync_wl(b);
}

enum Transfer { Clipboard, Primary, Drop };

static void read_offer(struct Bridge* b, enum Transfer kind) {
    int pipefd[2];
    CHECK(!pipe2(pipefd, O_CLOEXEC));
    if (kind == Primary)
        zwp_primary_selection_offer_v1_receive(b->primary, mime, pipefd[1]);
    else
        wl_data_offer_receive(kind == Drop ? b->drop_offer : b->selection, mime, pipefd[1]);
    close(pipefd[1]);
    struct pollfd readfd = {pipefd[0], POLLIN, 0};
    for (int i = 0; i < 100; ++i) {
        serve(b);
        if (poll(&readfd, 1, 20) > 0)
            break;
    }
    CHECK(readfd.revents & POLLIN);
    const char* expected = kind == Primary ? primary_x : from_x;
    char buf[sizeof(from_x) + sizeof(primary_x)];
    CHECK(read(pipefd[0], buf, sizeof(buf)) == (ssize_t)strlen(expected) &&
          !memcmp(expected, buf, strlen(expected)));
    close(pipefd[0]);
}

// The X client may send the next INCR property only after the WM deletes
// the previous one. Exercise backpressure from a much smaller Wayland read,
// including a reader which abandons its end before the first X reply.
enum Paste { Cancelled, Throttled, Streaming };

static void incremental_paste(struct Bridge* b, enum Paste mode) {
    enum { Chunk = 96 * 1024 };

    const bool cancel = mode == Cancelled;
    const bool measure = mode == Streaming;
    const size_t total = measure ? 4 * 1024 * 1024 : Chunk * 3 + 37;

    // Generate and check the bytes outside the timed interval. One extra
    // byte in the receive area distinguishes an oversized reply from EOF.
    unsigned char* source = malloc(total);
    unsigned char* result = calloc(total + 1, 1);
    CHECK(source && result);
    for (size_t i = 0; i < total; ++i)
        source[i] = 'a' + i % 26;
    int p[2];
    CHECK(!pipe2(p, O_CLOEXEC | O_NONBLOCK));
    if (cancel)
        close(p[0]);
    uint64_t start = monotonic_ns();
    wl_data_offer_receive(b->selection, mime, p[1]);
    close(p[1]);
    sync_wl(b);

    XEvent e;
    for (int i = 0; !XCheckTypedEvent(b->x, SelectionRequest, &e); ++i) {
        CHECK(i < 100);
        struct pollfd event = {ConnectionNumber(b->x), POLLIN, 0};
        CHECK(poll(&event, 1, 100) >= 0);
    }
    XSelectionRequestEvent req = e.xselectionrequest;
    CHECK(req.selection == b->clipboard && req.target == b->utf8 && req.property);
    XSelectInput(b->x, req.requestor, PropertyChangeMask);
    unsigned long size = total;
    XChangeProperty(b->x, req.requestor, req.property, XInternAtom(b->x, "INCR", False), 32,
                    PropModeReplace, (unsigned char*)&size, 1);
    XEvent reply = {.xselection = {.type = SelectionNotify,
                                   .requestor = req.requestor,
                                   .selection = req.selection,
                                   .target = req.target,
                                   .time = req.time,
                                   .property = req.property}};
    CHECK(XSendEvent(b->x, req.requestor, False, 0, &reply));
    XFlush(b->x);

    size_t sent = 0, received = 0;
    bool terminated = false, eof = cancel;
    while (!terminated || !eof) {
        CHECK(monotonic_ns() - start < UINT64_C(5000000000));
        while (!terminated && XCheckWindowEvent(b->x, req.requestor, PropertyChangeMask, &e)) {
            if (e.xproperty.state != PropertyDelete || e.xproperty.atom != req.property)
                continue;
            size_t len = total - sent > Chunk ? Chunk : total - sent;
            XChangeProperty(b->x, req.requestor, req.property, b->utf8, 8, PropModeReplace,
                            source + sent, len);
            XFlush(b->x);
            sent += len;
            terminated = !len;
        }
        if (!eof) {
            size_t available = total + 1 - received;
            size_t limit = !measure && available > 8192 ? 8192 : available;
            ssize_t count = read(p[0], result + received, limit);
            CHECK(count >= 0 || errno == EAGAIN);
            if (count > 0)
                received += count;
            CHECK(received <= total);
            eof = count == 0;
        }
        if (!measure) {
            // A synchronous round trip must progress even with a full pipe.
            sync_wl(b);
            if (!terminated || !eof)
                poll(NULL, 0, 4);
        } else if (!terminated || !eof) {
            // Wait for the X requestor or the Wayland reader. Deliberate
            // stalls in the backpressure test must not enter this sample.
            struct pollfd fds[] = {{ConnectionNumber(b->x), POLLIN, 0},
                                   {eof ? -1 : p[0], POLLIN, 0}};
            CHECK(poll(fds, 2, 100) >= 0);
        }
    }
    uint64_t elapsed = monotonic_ns() - start;
    if (!cancel) {
        CHECK(received == total && !memcmp(source, result, total));
        close(p[0]);
    }
    if (measure)
        printf("Xwayland INCR paste X11 to Wayland: %zu bytes in %llu ns\n", received,
               (unsigned long long)elapsed);
    free(source);
    free(result);
}

static void receive_native(struct Bridge* b) {
    // Let the XWM discover TARGETS before returning focus to the Wayland peer.
    XSetSelectionOwner(b->x, b->clipboard, b->window, CurrentTime);
    XSync(b->x, False);
    for (int i = 0; i < 100 && !b->cancelled; ++i) {
        serve(b);
        pause_tick();
    }
    CHECK(b->cancelled && !b->primary_cancelled);
    XSetSelectionOwner(b->x, XA_PRIMARY, b->window, CurrentTime);
    XSync(b->x, False);
    for (int i = 0; i < 100 && !b->primary_cancelled; ++i) {
        serve(b);
        pause_tick();
    }
    CHECK(b->primary_cancelled);
    XUnmapWindow(b->x, b->window);
    XSync(b->x, False);
    for (int i = 0; i < 100 && !(b->serial && b->selection && b->primary); ++i) {
        serve(b);
        pause_tick();
    }
    CHECK(b->serial && b->selection && b->primary);
    read_offer(b, Primary);
    incremental_paste(b, Cancelled);
    incremental_paste(b, Throttled);
    incremental_paste(b, Streaming);
    read_offer(b, Clipboard);
    puts("Xwayland incremental clipboard, cancellation and subsequent paste passed");
}

static void pointer_enter(void* data, struct wl_pointer* pointer, uint32_t serial,
                          struct wl_surface* surface, wl_fixed_t x, wl_fixed_t y) {
    (void)pointer;
    (void)serial;
    (void)x;
    (void)y;
    struct Bridge* b = data;
    b->pointer = surface == b->surface;
}

static void pointer_leave(void* data, struct wl_pointer* pointer, uint32_t serial,
                          struct wl_surface* surface) {
    (void)pointer;
    (void)serial;
    (void)surface;
    ((struct Bridge*)data)->pointer = false;
}

static void pointer_move(void* data, struct wl_pointer* pointer, uint32_t time, wl_fixed_t x,
                         wl_fixed_t y) {
    (void)data;
    (void)pointer;
    (void)time;
    (void)x;
    (void)y;
}

static void pointer_button(void* data, struct wl_pointer* pointer, uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state) {
    (void)pointer;
    (void)time;
    if (button == 0x110 && state)
        ((struct Bridge*)data)->press = serial;
}

static void action(void* data, struct wl_data_source* source, uint32_t action) {
    (void)source;
    ((struct Bridge*)data)->accepted = action == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
}

static void finished(void* data, struct wl_data_source* source) {
    (void)source;
    ((struct Bridge*)data)->finished = true;
}

static void dropped(void* data, struct wl_data_source* source) {
    (void)data;
    (void)source;
}

static void send_xdnd(struct Bridge* b, Window source, const char* name, long flags, long a,
                      long c) {
    XEvent event = {.xclient = {.type = ClientMessage,
                                .window = source,
                                .message_type = XInternAtom(b->x, name, False),
                                .format = 32,
                                .data = {.l = {(long)b->window, flags, a, 0, c}}}};
    CHECK(XSendEvent(b->x, source, False, 0, &event));
    XFlush(b->x);
}

static void test_drag(struct Bridge* b) {
    Display* d = b->x;
    Atom enter = XInternAtom(d, "XdndEnter", False);
    Atom position = XInternAtom(d, "XdndPosition", False);
    Atom drop = XInternAtom(d, "XdndDrop", False);
    Atom copy = XInternAtom(d, "XdndActionCopy", False);
    unsigned long version = 5;
    XChangeProperty(d, b->window, XInternAtom(d, "XdndAware", False), XA_ATOM, 32, PropModeReplace,
                    (unsigned char*)&version, 1);
    XMapWindow(d, b->window);
    expect_focus(d, b->window);
    XMoveResizeWindow(d, b->window, 65, 85, 240, 160);
    expect_box(d, b->window, 65, 85, 240, 160);
    static const struct wl_pointer_listener pointer_events = {.enter = pointer_enter,
                                                              .leave = pointer_leave,
                                                              .motion = pointer_move,
                                                              .button = pointer_button};
    static const struct wl_data_source_listener source_events = {
        .send = send_text,
        .cancelled = cancelled,
        .action = action,
        .dnd_finished = finished,
        .dnd_drop_performed = dropped,
    };
    CHECK(!wl_pointer_add_listener(wl_seat_get_pointer(b->seat), &pointer_events, b));
    sync_wl(b);
    // Move from the fixed-size Wayland client in the middle of the nested
    // output into the X window at the upper left. Use a genuine button serial.
    inject(TU_SEAT_MOTION, -2000, -2000);
    inject(TU_SEAT_MOTION, 512, 320);
    for (int i = 0; i < 100 && !b->pointer; ++i) {
        sync_wl(b);
        pause_tick();
    }
    CHECK(b->pointer);
    inject(TU_SEAT_BUTTON, 0x110, 1);
    for (int i = 0; i < 100 && !b->press; ++i) {
        sync_wl(b);
        pause_tick();
    }
    CHECK(b->press);
    struct wl_data_source* drag = wl_data_device_manager_create_data_source(b->manager);
    CHECK(!wl_data_source_add_listener(drag, &source_events, b));
    wl_data_source_offer(drag, mime);
    wl_data_source_set_actions(drag, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    wl_data_device_start_drag(b->device, drag, b->surface, NULL, b->press);
    sync_wl(b);
    inject(TU_SEAT_MOTION, -321, -140);
    Window source = None;
    for (int i = 0; i < 100 && !b->accepted; ++i) {
        XEvent e;
        sync_wl(b);
        while (XCheckTypedEvent(d, ClientMessage, &e)) {
            if (e.xclient.message_type == enter)
                source = e.xclient.data.l[0];
            if (e.xclient.message_type == position) {
                CHECK(source && (Window)e.xclient.data.l[0] == source);
                send_xdnd(b, source, "XdndStatus", 1, 0, copy);
            }
        }
        pause_tick();
    }
    CHECK(source && b->accepted);
    inject(TU_SEAT_BUTTON, 0x110, 0);
    bool received = false;
    for (int i = 0; i < 100 && !received; ++i) {
        XEvent e;
        sync_wl(b);
        while (XCheckTypedEvent(d, ClientMessage, &e))
            if (e.xclient.message_type == drop)
                received = true;
        pause_tick();
    }
    CHECK(received);
    await_x_data(b, XInternAtom(d, "XdndSelection", False), true);
    send_xdnd(b, source, "XdndFinished", 1, copy, 0);
    for (int i = 0; i < 100 && !b->finished; ++i) {
        sync_wl(b);
        pause_tick();
    }
    CHECK(b->finished);
    puts("Xwayland real pointer and Wayland to XDND drop passed");
}

static void x_button(struct Bridge* b, bool press) {
    inject(TU_SEAT_BUTTON, 0x110, press);
    for (int i = 0; i < 100; ++i) {
        XEvent event;
        serve(b);
        if (XCheckTypedWindowEvent(b->x, b->window, press ? ButtonPress : ButtonRelease, &event))
            return;
        pause_tick();
    }
    fprintf(stderr, "Missing physical X11 %s\n", press ? "press" : "release");
    CHECK(false);
}

static void wait_reply(struct Bridge* b, Window proxy, const char* type) {
    Atom message = XInternAtom(b->x, type, False);
    for (int i = 0; i < 100; ++i) {
        XEvent e;
        serve(b);
        while (XCheckTypedEvent(b->x, ClientMessage, &e))
            if (e.xclient.message_type == message && (Window)e.xclient.data.l[0] == proxy &&
                (e.xclient.data.l[1] & 1))
                return;
        pause_tick();
    }
    CHECK(!"missing XDND reply");
}

static void test_x_drag(struct Bridge* b) {
    Display* d = b->x;
    Atom selection = XInternAtom(d, "XdndSelection", False);
    Atom copy = XInternAtom(d, "XdndActionCopy", False);
    XSelectInput(d, b->window, ButtonPressMask | ButtonReleaseMask | PointerMotionMask);
    XSync(d, False);
    // Return from X to the native window. Discover the proxy in the X
    // hierarchy just as a toolkit would. It is not an ordinary mapped view.
    inject(TU_SEAT_MOTION, 3, 1);
    x_button(b, true);
    XSetSelectionOwner(d, selection, b->window, CurrentTime);
    CHECK(XGetSelectionOwner(d, selection) == b->window);
    sync_wl(b);
    inject(TU_SEAT_MOTION, 321, 140);
    Window proxy = None;
    for (int i = 0; i < 100; ++i) {
        Window root;
        int x, y, wx, wy;
        unsigned mask;
        serve(b);
        CHECK(XQueryPointer(d, DefaultRootWindow(d), &root, &proxy, &x, &y, &wx, &wy, &mask));
        if (proxy && proxy != b->window)
            break;
        pause_tick();
    }
    CHECK(proxy && proxy != b->window);
    // More than three formats need the XdndTypeList property. The chosen
    // text type is deliberately last so inline-only handling cannot pass.
    Atom types[] = {XInternAtom(d, "text/html", False), XInternAtom(d, "image/png", False),
                    XInternAtom(d, "text/uri-list", False), b->utf8};
    XChangeProperty(d, b->window, XInternAtom(d, "XdndTypeList", False), XA_ATOM, 32,
                    PropModeReplace, (unsigned char*)types, 4);
    send_xdnd(b, proxy, "XdndEnter", (5L << 24) | 1, 0, 0);
    send_xdnd(b, proxy, "XdndPosition", 0, 0, copy);
    wait_reply(b, proxy, "XdndStatus");
    CHECK(b->drop_offer && !b->dropped);
    x_button(b, false);
    send_xdnd(b, proxy, "XdndDrop", 0, CurrentTime, 0);
    for (int i = 0; i < 100 && !b->dropped; ++i) {
        serve(b);
        pause_tick();
    }
    CHECK(b->dropped && b->drop_offer);
    read_offer(b, Drop);
    wl_data_offer_finish(b->drop_offer);
    wl_data_offer_destroy(b->drop_offer);
    wait_reply(b, proxy, "XdndFinished");
    XSetSelectionOwner(d, selection, None, CurrentTime);
    puts("Xwayland XDND to Wayland copy and finish passed");
}

void test_exchange(void) {
    struct Bridge state = {0}, *b = &state;
    native_window(b);
    b->x = XOpenDisplay(NULL);
    CHECK(b->x);
    b->clipboard = XInternAtom(b->x, "CLIPBOARD", False);
    b->utf8 = XInternAtom(b->x, "UTF8_STRING", False);
    b->property = XInternAtom(b->x, "_TUNIX_TEST", False);
    b->targets = XInternAtom(b->x, "TARGETS", False);
    b->window =
        XCreateSimpleWindow(b->x, DefaultRootWindow(b->x), 54, 58, 240, 160, 0, 0, 0x2579c4);
    static const struct wl_data_source_listener source_events = {.send = send_text,
                                                                 .cancelled = cancelled};
    b->source = wl_data_device_manager_create_data_source(b->manager);
    CHECK(!wl_data_source_add_listener(b->source, &source_events, b));
    wl_data_source_offer(b->source, mime);
    wl_data_device_set_selection(b->device, b->source, b->serial);
    set_primary(b);
    sync_wl(b);
    CHECK(XGetSelectionOwner(b->x, b->clipboard) != None);
    CHECK(XGetSelectionOwner(b->x, XA_PRIMARY) != None);
    await_x_data(b, b->clipboard, false);
    await_x_data(b, XA_PRIMARY, false);
    XMapWindow(b->x, b->window);
    expect_focus(b->x, b->window);
    await_x_data(b, b->clipboard, true);
    await_x_data(b, XA_PRIMARY, true);
    receive_native(b);
    puts("Xwayland public registry, focus-scoped clipboard and PRIMARY passed");
    test_drag(b);
    test_x_drag(b);
    XDestroyWindow(b->x, b->window);
    XCloseDisplay(b->x);
    wl_display_disconnect(b->display);
}

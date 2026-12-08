#include "latency_trace.h"
#ifdef TUNIX_FRAME_TRACE
struct frame_probe probe;
#endif
#include "output.h"
#include "seat.h"
#include "gpu.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <tunix/seat.h>
#include <unistd.h>

static int stop(int signal, void *display) {
    (void)signal;
    wl_display_terminate(display);
    return 0;
}

struct SessionClient {
    struct wl_display *display;
    pid_t pid;
    int status;
};

static int child_exit(int signo, void *data) {
    (void)signo;
    struct SessionClient *client = data;
    if (client->pid > 0 && waitpid(client->pid, &client->status, WNOHANG) == client->pid) {
        client->pid = 0;
        wl_display_terminate(client->display);
    }
    return 0;
}

static bool private_runtime(void) {
    const char *path = getenv("XDG_RUNTIME_DIR");
    if (!path || path[0] != '/')
        return false;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat state;
    const bool valid = !fstat(fd, &state) && state.st_uid == geteuid() &&
                       (state.st_mode & 0777) == 0700;
    close(fd);
    return valid;
}

static bool dimensions(const char *text, struct Output *output) {
    char *end;
    errno = 0;
    unsigned long width = strtoul(text, &end, 10);
    if (errno || end == text || *end != 'x')
        return false;
    text = end + 1;
    unsigned long height = strtoul(text, &end, 10);
    if (errno || end == text || *end || !width || width > INT_MAX / 4 ||
        !height || height > INT_MAX || height > SIZE_MAX / (4 * width))
        return false;
    output->width = width;
    output->height = height;
    return true;
}

static int descriptor(const char *text) {
    char *end;
    errno = 0;
    const long fd = strtol(text, &end, 10);
    return !errno && end != text && !*end && fd >= 0 && fd <= INT_MAX ? (int)fd : -1;
}

static int request_session(void) {
    struct tunix_seat_offer offer;
    if (tunix_offer_seat(&offer))
        return -1;
    int channel = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (channel < 0)
        return -1;
    const struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = TUNIX_DISPLAY_CONTROL_PATH};
    if (connect(channel, (const struct sockaddr *)&address, sizeof(address)) ||
        send(channel, &offer, sizeof(offer), MSG_NOSIGNAL) != sizeof(offer)) {
        const int saved = errno;
        close(channel);
        errno = saved;
        return -1;
    }
    return channel;
}

static int negotiate(int channel, int *seat, bool announce) {
    int descriptors[2];
    const size_t bytes = seat ? sizeof(descriptors) : sizeof(descriptors[0]);
    /* Announce our post-exec identity, then await the supervisor's grant. */
    if (announce && write(channel, "e", 1) != 1)
        return -1;
    for (size_t at = 0; at < bytes;) {
        const ssize_t count = read(channel, (char *)descriptors + at, bytes - at);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            errno = EPROTO;
            return -1;
        }
        at += count;
    }
    if (descriptors[0] < 0) {
        errno = descriptors[0] == -EBUSY ? EBUSY : EACCES;
        return -1;
    }
    if (seat)
        *seat = descriptors[1];
    return descriptors[0];
}

struct Control {
    struct Scene *scene;
    struct OutputBackend *backend;
    unsigned connector;
};

static bool resume(struct Control *control, int scope, int seat_fd) {
    struct Scene *scene = control->scene;
    struct Output *output = scene->output;
    const unsigned width = output->width, height = output->height;
    const bool opened = output->gpu ? graphics_resume(output, scope, control->connector)
                                    : output_start(output, control->backend, scope, control->connector);
    close(scope);
    if (!opened || !seat_resume(scene->seat, seat_fd)) {
        close(seat_fd);
        return false;
    }
    if (output->width != width || output->height != height)
        scene_output_changed(scene);
    return scene_present_initial(scene);
}

static int supervisor_event(int fd, uint32_t mask, void *opaque) {
    struct Control *control = opaque;
    struct Scene *scene = control->scene;
    struct Output *output = scene->output;
    struct tunix_seat_transition request;
    const ssize_t bytes = recv(fd, &request, sizeof(request), MSG_DONTWAIT | MSG_TRUNC);
    if (bytes < 0 && (errno == EINTR || (errno == EAGAIN && !(mask & WL_EVENT_HANGUP))))
        return 0;
    if (bytes == 0) {
        wl_display_terminate(scene->display);
        return 0;
    }
    if (bytes == sizeof(request) && !request.reserved) {
        if (request.operation == TU_SEAT_END_SESSION) {
            wl_display_terminate(scene->display);
            return 0;
        }
        if (request.operation == TU_SEAT_SUSPEND_OUTPUT && !scene->suspended) {
            scene_suspend(scene);
            seat_detach(scene->seat);
            const bool retired = output->gpu ? graphics_park(output) : !output_stop(output, control->backend);
            if (retired && send(fd, "p", 1, MSG_NOSIGNAL) == 1)
                return 0;
        } else if (request.operation == TU_SEAT_RESUME_OUTPUT && scene->suspended &&
                   request.display_fd >= 0 && request.seat_fd >= 0) {
            if (resume(control, request.display_fd, request.seat_fd) &&
                send(fd, "r", 1, MSG_NOSIGNAL) == 1)
                return 0;
        }
    }
    scene->failed = true;
    wl_display_terminate(scene->display);
    return 0;
}

int main(int argc, char **argv) {
    struct Output output = {.width = 1024, .height = 768, .refresh_mhz = 60000};
    const char *socket = NULL;
    struct OutputBackend backend = {0};
    bool accelerated = false, terminal = false;
    bool managed_seat = false, local_session = false;
    char **client_argv = NULL;
    int bootstrap = -1, scope = -1, seat_fd = -1, connector = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--") && i + 1 < argc) {
            client_argv = &argv[i + 1];
            break;
        }
        if (!strcmp(argv[i], "--socket") && i + 1 < argc) {
            socket = argv[++i];
            if (!socket[0] || strpbrk(socket, "/\\") || !strcmp(socket, ".") || !strcmp(socket, ".."))
                return 2;
        } else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
            if (!dimensions(argv[++i], &output))
                return 2;
        } else if (!strcmp(argv[i], "--capture") && i + 1 < argc) {
            backend.capture = argv[++i];
        } else if (!strcmp(argv[i], "--terminal")) {
            terminal = true;
        } else if (!strcmp(argv[i], "--gpu")) {
            accelerated = true;
        } else if (!strcmp(argv[i], "--local-session")) {
            local_session = true;
        } else if (!strcmp(argv[i], "--managed-seat")) {
            managed_seat = true;
        } else if (!strcmp(argv[i], "--supervisor-fd") && i + 1 < argc) {
            if ((bootstrap = descriptor(argv[++i])) < 0)
                return 2;
        } else if (!strcmp(argv[i], "--display-fd") && i + 1 < argc) {
            if ((scope = descriptor(argv[++i])) < 0)
                return 2;
        } else if (!strcmp(argv[i], "--seat-fd") && i + 1 < argc) {
            if ((seat_fd = descriptor(argv[++i])) < 0)
                return 2;
        } else if (!strcmp(argv[i], "--connector") && i + 1 < argc) {
            if ((connector = descriptor(argv[++i])) < 0)
                return 2;
        } else {
            fprintf(stderr, "usage: tunix-compositor [--socket NAME] [--size WIDTHxHEIGHT] "
                    "[--display-fd FD | --supervisor-fd FD] [--seat-fd FD | --managed-seat | --local-session] "
                    "[--connector N] [--terminal] [--gpu | --capture PATH]\n");
            return 2;
        }
    }

    if (!private_runtime()) {
        fputs("tunix-compositor: XDG_RUNTIME_DIR must be a private directory owned by this user\n", stderr);
        return 1;
    }
    if (local_session) {
        if (bootstrap >= 0 || scope >= 0 || seat_fd >= 0 || backend.capture)
            return 2;
        managed_seat = true;
        if ((bootstrap = request_session()) < 0) {
            perror("tunix-compositor: local seat");
            return 1;
        }
    }
    if (managed_seat && (seat_fd >= 0 || bootstrap < 0))
        return 2;
    if (bootstrap >= 0) {
        if (scope >= 0)
            return 2;
        if ((scope = negotiate(bootstrap, managed_seat ? &seat_fd : NULL, !local_session)) < 0 ||
            (managed_seat && seat_fd < 0)) {
            perror("tunix-compositor: scope donation");
            return 1;
        }
    }
    if (accelerated && (scope < 0 || backend.capture))
        return 2;
    /* The timer helper and signal watchers inherit this mask. */
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (client_argv)
        sigaddset(&signals, SIGCHLD);
    if (pthread_sigmask(SIG_BLOCK, &signals, NULL))
        return 1;
    struct wl_display *display = wl_display_create();
    if (!display)
        return 1;
    struct Scene scene = {.interactive = terminal};
    const bool opened = accelerated ? graphics_start(&output, scope, connector)
                                    : output_start(&output, &backend, scope, connector);
    if (!opened || !scene_start(&scene, display, &output)) {
        perror("tunix-compositor: output");
        if (output.gpu)
            graphics_stop(&output);
        else if (output.pixels)
            output_stop(&output, &backend);
        wl_display_destroy(display);
        return 1;
    }
    if (scope >= 0)
        close(scope);
    if (socket) {
        if (wl_display_add_socket(display, socket))
            socket = NULL;
    } else {
        socket = wl_display_add_socket_auto(display);
    }

    int status = 1;
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    struct wl_event_source *interrupt = wl_event_loop_add_signal(loop, SIGINT, stop, display);
    struct wl_event_source *terminate = wl_event_loop_add_signal(loop, SIGTERM, stop, display);
    struct wl_event_source *supervisor = NULL;
    struct SessionClient client = {.display = display, .pid = -1};
    struct wl_event_source *child = client_argv ? wl_event_loop_add_signal(loop, SIGCHLD, child_exit, &client) : NULL;
    struct Control control = {&scene, &backend, connector};
    if (managed_seat)
        supervisor = wl_event_loop_add_fd(loop, bootstrap, WL_EVENT_READABLE, supervisor_event, &control);
    if (seat_fd >= 0) {
        scene.seat = seat_start(&scene, seat_fd, managed_seat);
        if (!scene.seat)
            perror("tunix-compositor: seat");
    }
    if (socket && interrupt && terminate && (!client_argv || child) && (!managed_seat || supervisor) && (seat_fd < 0 || scene.seat) &&
        (bootstrap < 0 || scene_present_initial(&scene)) &&
        (bootstrap < 0 || write(bootstrap, "r", 1) == 1)) {
        if (bootstrap >= 0 && !managed_seat)
            close(bootstrap);
        printf("Tunix Wayland compositor ready on %s (%ux%u)\n", socket, output.width, output.height);
        fflush(stdout);
        if (client_argv) {
            client.pid = fork();
            if (!client.pid) {
                pthread_sigmask(SIG_UNBLOCK, &signals, NULL);
                execvp(client_argv[0], client_argv);
                _exit(127);
            }
        }
        if (!client_argv || client.pid > 0) {
            wl_display_run(display);
            status = scene.failed ? 1 : (WIFEXITED(client.status) ? WEXITSTATUS(client.status) : 1);
        }
    }
    if (client.pid > 0) {
        kill(client.pid, SIGHUP);
        // Session teardown cannot wait for a child that ignores SIGHUP.
    }
    if (child) {
        wl_event_source_remove(child);
    }
    if (interrupt)
        wl_event_source_remove(interrupt);
    if (terminate)
        wl_event_source_remove(terminate);
    if (supervisor)
        wl_event_source_remove(supervisor);
    wl_display_destroy_clients(display);
    seat_stop(scene.seat);
    scene_stop(&scene);
    wl_display_destroy(display);
    const int closed = accelerated ? graphics_stop(&output) : output_stop(&output, &backend);
    if (closed)
        perror("tunix-compositor: output retirement");
    return closed ? 1 : status;
}

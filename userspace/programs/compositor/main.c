#include "output.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

static int stop(int signal, void *display) {
    (void)signal;
    wl_display_terminate(display);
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

static int negotiate(int channel) {
    int scope;
    /* Announce our post-exec identity, then await the supervisor's grant. */
    if (write(channel, "e", 1) != 1 || read(channel, &scope, sizeof(scope)) != sizeof(scope)) {
        errno = EPROTO;
        return -1;
    }
    return scope;
}

int main(int argc, char **argv) {
    struct Output output = {.width = 1024, .height = 768, .refresh_mhz = 60000};
    const char *socket = NULL;
    struct OutputBackend backend = {0};
    int bootstrap = -1, scope = -1, connector = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--socket") && i + 1 < argc) {
            socket = argv[++i];
            if (!socket[0] || strpbrk(socket, "/\\") || !strcmp(socket, ".") || !strcmp(socket, ".."))
                return 2;
        } else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
            if (!dimensions(argv[++i], &output))
                return 2;
        } else if (!strcmp(argv[i], "--capture") && i + 1 < argc) {
            backend.capture = argv[++i];
        } else if (!strcmp(argv[i], "--supervisor-fd") && i + 1 < argc) {
            if ((bootstrap = descriptor(argv[++i])) < 0)
                return 2;
        } else if (!strcmp(argv[i], "--display-fd") && i + 1 < argc) {
            if ((scope = descriptor(argv[++i])) < 0)
                return 2;
        } else if (!strcmp(argv[i], "--connector") && i + 1 < argc) {
            if ((connector = descriptor(argv[++i])) < 0)
                return 2;
        } else {
            fprintf(stderr, "usage: tunix-compositor [--socket NAME] [--size WIDTHxHEIGHT] "
                    "[--display-fd FD | --supervisor-fd FD] [--connector N] [--capture PATH]\n");
            return 2;
        }
    }

    if (!private_runtime()) {
        fputs("tunix-compositor: XDG_RUNTIME_DIR must be a private directory owned by this user\n", stderr);
        return 1;
    }
    if (bootstrap >= 0) {
        if (scope >= 0)
            return 2;
        if ((scope = negotiate(bootstrap)) < 0) {
            perror("tunix-compositor: scope donation");
            return 1;
        }
    }
    /* The timer helper and signal watchers inherit this mask. */
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signals, NULL))
        return 1;
    struct wl_display *display = wl_display_create();
    if (!display)
        return 1;
    struct Scene scene = {0};
    if (!output_start(&output, &backend, scope, connector) || !scene_start(&scene, display, &output)) {
        perror("tunix-compositor: output");
        if (output.pixels)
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
    if (socket && interrupt && terminate && (bootstrap < 0 || write(bootstrap, "r", 1) == 1)) {
        if (bootstrap >= 0)
            close(bootstrap);
        printf("Tunix Wayland compositor ready on %s (%ux%u)\n", socket, output.width, output.height);
        fflush(stdout);
        wl_display_run(display);
        status = scene.failed ? 1 : 0;
    }
    if (interrupt)
        wl_event_source_remove(interrupt);
    if (terminate)
        wl_event_source_remove(terminate);
    wl_display_destroy_clients(display);
    scene_stop(&scene);
    wl_display_destroy(display);
    return output_stop(&output, &backend) ? 1 : status;
}

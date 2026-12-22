// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include "tvvt-shell-v1-server.h"
#include <pthread.h>
#include <tunix/device_manager.h>
#include <tunix/hardware_info.h>
#include <tunix/mount.h>
#include <tunix/storage_service.h>

// At most one trusted prompt can own the physical keyboard. The display
// thread owns this state. Workers never call Wayland or touch the resource.
// First acquire an image/seat-bound ticket, then present the precise request,
// then redeem it. Both the broker and disk can sleep independently of input.
struct Media {
    struct Desktop* desktop;
    struct wl_resource* resource;
    struct wl_event_source* source;
    uint32_t cookie;
    int scope, ticket, error, done[2];
    struct tunix_storage_service_request request;
    pthread_t worker;
    bool running, submitted, cancelled;
};

static void finish(struct Media* m, int error) {
    if (m->resource && m->desktop->running)
        tvvt_shell_v1_send_media_result(m->resource, m->cookie, error);
    if (m->source)
        wl_event_source_remove(m->source);
    if (m->ticket >= 0)
        close(m->ticket);
    close(m->done[0]);
    close(m->done[1]);
    m->desktop->media = NULL;
    free(m);
}

static int authorize(struct Media* m) {
    struct tunix_storage_service_reply reply;
    if (tunix_storage_service_call(m->scope, &m->request, &reply, -1, &m->ticket))
        return errno;
    return reply.error;
}

static int redeem(struct Media* m) {
    struct tunix_mount_request request = {
        .version = TU_MOUNT_VERSION,
        .bytes = sizeof request,
        .operation = TU_MOUNT_MEDIA,
        .handle = m->ticket,
    };
    char target[sizeof("/run/media/") + 10 + 1 + 20];
    snprintf(target, sizeof target, "/run/media/%u/%llu", getuid(),
             (unsigned long long)m->request.device);
    bool created = !m->request.first && mkdir(target, 0700) == 0;
    if (!m->request.first && !created && errno != EEXIST)
        return errno;
    // No source, destination or flags are sent to the mount API. The
    // kernel derives them independently from the consumed ticket.
    int error = tunix_mount_control(&request) ? errno : 0;
    if ((created && error) || (m->request.first && !error))
        rmdir(target);
    return error;
}

static void* work(void* data) {
    struct Media* m = data;
    m->error = m->submitted ? redeem(m) : authorize(m);
    while (write(m->done[1], "!", 1) < 0 && errno == EINTR) {
    }
    return NULL;
}

static void start(struct Media* m) {
    int error = pthread_create(&m->worker, NULL, work, m);
    if (error)
        finish(m, error);
    else
        m->running = true;
}

static void approved(void* data, bool yes) {
    struct Media* m = data;
    if (!yes) {
        finish(m, ECANCELED);
        return;
    }
    m->submitted = true;
    start(m);
}

static int completed(int fd, uint32_t events, void* data) {
    (void)events;
    struct Media* m = data;
    char byte;
    if (read(fd, &byte, 1) != 1)
        return 0;
    pthread_join(m->worker, NULL);
    m->running = false;
    if (m->cancelled || m->submitted || m->error) {
        finish(m, m->cancelled && !m->submitted ? ECANCELED : m->error);
        return 0;
    }

    struct tunix_device_record part;
    if (tunix_device_lookup(m->request.device, &part) || part.kind != TU_DEV_PARTITION ||
        part.transport != TU_DISK_USB || !(part.flags & TU_DEV_F_READY)) {
        finish(m, ENODEV);
        return 0;
    }
    // Build the complete modal label locally from trusted numeric metadata.
    // Neither external programs nor the panel can substitute paths or prose.
    const char* action = m->request.first                       ? "Unmount"
                         : m->request.access & TU_STORAGE_WRITE ? "Mount read/write"
                                                                : "Mount read-only";
    const char* format;
    switch (part.filesystem) {
    case TU_DEV_FS_EXT2:
        format = "ext2";
        break;
    case TU_DEV_FS_EXT4:
        format = "ext4";
        break;
    case TU_DEV_FS_FAT32:
        format = "FAT32";
        break;
    default:
        // Never ask the user to approve a guessed or unrecognized format.
        finish(m, ENOTSUP);
        return 0;
    }
    char label[144];
    snprintf(label, sizeof label, "%s USB disk%llup%u (%s, %llu MiB)?", action,
             (unsigned long long)(part.source - 1), part.unit, format,
             (unsigned long long)(part.sectors * part.sector_bytes >> 20));
    if (!start_prompt(m->desktop, label, approved, m))
        finish(m, EBUSY);
    return 0;
}

static bool number(const char* text, uint64_t* value) {
    if (!*text || strspn(text, "0123456789") != strlen(text))
        return false;
    errno = 0;
    *value = strtoull(text, NULL, 10);
    return !errno;
}

void request_media(struct Desktop* desktop, struct wl_resource* resource, uint32_t cookie,
                   const char* partition, const char* operation, const char* attachment) {
    uint64_t id, mount, directory;
    const char* scope = getenv("TUNIX_STORAGE_FD");
    bool unmount = !strcmp(operation, "unmount");
    bool write = !strcmp(operation, "rw");
    int error = 0;
    if (!cookie || !number(partition, &id) || !id || !number(attachment, &mount) ||
        (unmount != !!mount) || (!unmount && !write && strcmp(operation, "ro")))
        error = EINVAL;
    else if (!desktop->native || !scope || !number(scope, &directory) || directory > INT_MAX)
        error = ENOTSUP;
    else if (desktop->idle.locking || desktop->idle.parked || !desktop->running)
        error = EPERM;
    else if (desktop->media || desktop->prompt)
        error = EBUSY;
    struct Media* m = error ? NULL : calloc(1, sizeof *m);
    if (!m) {
        tvvt_shell_v1_send_media_result(resource, cookie, error ? error : ENOMEM);
        return;
    }
    if (pipe2(m->done, O_NONBLOCK | O_CLOEXEC)) {
        tvvt_shell_v1_send_media_result(resource, cookie, errno);
        free(m);
        return;
    }
    desktop->media = m;
    m->desktop = desktop;
    m->resource = resource;
    m->cookie = cookie;
    m->scope = (int)directory;
    m->ticket = -1;
    m->request.operation = TU_STORAGE_BROKER_OPEN;
    m->request.kind = TU_STORAGE_BROKER_MEDIA;
    m->request.device = id;
    m->request.access = unmount ? 0 : TU_STORAGE_READ | (write ? TU_STORAGE_WRITE : 0);
    m->request.first = mount;
    m->source = wl_event_loop_add_fd(wl_display_get_event_loop(desktop->display), m->done[0],
                                     WL_EVENT_READABLE, completed, m);
    if (!m->source) {
        finish(m, ENOMEM);
        return;
    }
    start(m);
}

void cancel_media(struct Desktop* desktop, struct wl_resource* resource, uint32_t cookie) {
    struct Media* m = desktop->media;
    if (!m || m->resource != resource || (cookie && m->cookie != cookie))
        return;
    if (!cookie)
        m->resource = NULL; // Resource destruction. Never reply on a new binding.
    m->cancelled = true;
    if (!m->running) {
        dismiss_prompt(desktop, m);
        finish(m, ECANCELED);
    }
}

void stop_media(struct Desktop* desktop) {
    struct Media* m = desktop->media;
    if (!m)
        return;
    if (m->running)
        pthread_join(m->worker, NULL);
    dismiss_prompt(desktop, m);
    finish(m, ECANCELED);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "monitor_layout.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Unique monitors follow the user between connectors. Indistinguishable
// monitors need a persistent driver connector key. Without either identifier
// we can still configure the session, but cannot safely replay preferences.
static uint64_t connector_key(const struct MonitorLayout* layout, size_t index) {
    uint64_t id = layout->heads[index].sink.identity;
    for (size_t i = 0; i < layout->count; ++i)
        if (!id || (i != index && layout->heads[i].sink.identity == id))
            return layout->heads[index].sink.connector;
    return 0;
}

static int file_path(const struct MonitorLayout* layout, bool create, char** path) {
    // An order-independent lookup hint. The complete set of keys must still
    // match bijectively on read, even on a hash collision.
    uint64_t sum = layout->count;
    for (size_t i = 0; i < layout->count; ++i) {
        uint64_t sink = layout->heads[i].sink.identity;
        uint64_t port = connector_key(layout, i);
        if (!sink && !port)
            return ENOTSUP;
        for (size_t j = 0; j < i; ++j) {
            const struct tunix_display_sink* other = &layout->heads[j].sink;
            // An absent connector is not a durable way to distinguish
            // otherwise identical displays, even if its peer has a key.
            if (other->identity == sink && (!port || !other->connector || port == other->connector))
                return ENOTSUP;
        }
        uint64_t key = (sink ^ (port * 0x9e3779b97f4a7c15ull)) * 1099511628211ull;
        sum += key ^ (key >> 31);
    }
    const char* root = getenv("XDG_CONFIG_HOME");
    const char* home = getenv("HOME");
    if ((!root || *root != '/') && (!home || *home != '/'))
        return ENOENT;
    char* dir = NULL;
    const bool xdg = root && *root == '/';
    if (asprintf(&dir, "%s%s/tvvt-wc/displays", xdg ? root : home, xdg ? "" : "/.config") < 0)
        return ENOMEM;
    int status = 0;
    if (create) {
        // The login supplies HOME, but an explicit XDG_CONFIG_HOME can be
        // a new directory tree, even outside HOME. Leave existing modes alone.
        char* part = xdg ? dir : dir + strlen(home);
        while (*part) {
            part = strchr(part + 1, '/');
            if (part)
                *part = 0;
            struct stat st;
            if (stat(dir, &st) == 0) {
                if (!S_ISDIR(st.st_mode))
                    status = ENOTDIR;
            } else if (mkdir(dir, 0700) && errno != EEXIST) {
                status = errno;
            }
            if (status || !part)
                break;
            *part = '/';
        }
    }
    if (!status && asprintf(path, "%s/%016llx.conf", dir, (unsigned long long)sum) < 0)
        status = ENOMEM;
    free(dir);
    return status;
}

int monitor_save(const struct MonitorLayout* layout) {
    char *path = NULL, *stage = NULL;
    int status = file_path(layout, true, &path);
    if (status)
        return status;
    if (asprintf(&stage, "%s.XXXXXX", path) < 0) {
        free(path);
        return ENOMEM;
    }
    int fd = mkostemp(stage, O_CLOEXEC);
    FILE* stream = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!stream) {
        status = errno;
        if (fd >= 0)
            close(fd);
    } else {
        bool ok = fprintf(stream, "TVVT-1 %u\n", (unsigned)layout->x11_native) > 0;
        for (size_t i = 0; ok && i < layout->count; ++i) {
            const struct MonitorChoice* head = &layout->heads[i];
            ok = fprintf(stream, "%llu %llu %u %u %u %u %u %u %u %u %u\n",
                         (unsigned long long)head->sink.identity,
                         (unsigned long long)connector_key(layout, i), head->mode.width,
                         head->mode.height, head->mode.refresh_mhz,
                         head->mode.flags & TU_DISPLAY_PREFERRED_MODE, head->scale120,
                         head->transform, (unsigned)head->role, (unsigned)head->x,
                         (unsigned)head->y) > 0;
        }
        if (fclose(stream) || !ok)
            status = EIO;
        else if (rename(stage, path))
            status = errno;
    }
    if (status && fd >= 0)
        unlink(stage);
    free(stage);
    free(path);
    return status;
}

static bool parse_monitor(char* line, struct MonitorLayout* layout, bool* read) {
    uint64_t fields[11];
    for (unsigned i = 0; i < 11; ++i) {
        if (*line < '0' || *line > '9')
            return false;
        errno = 0;
        fields[i] = strtoull(line, &line, 10);
        if (errno || (i >= 2 && fields[i] > INT_MAX) || *line++ != (i == 10 ? '\n' : ' '))
            return false;
    }
    if (*line || (fields[5] && fields[5] != TU_DISPLAY_PREFERRED_MODE))
        return false;
    for (size_t i = 0; i < layout->count; ++i) {
        struct MonitorChoice* head = &layout->heads[i];
        if (head->sink.identity != fields[0] || connector_key(layout, i) != fields[1])
            continue;
        if (read[i])
            return false;
        read[i] = true;
        head->mode = (struct tunix_display_metadata){
            .width = fields[2], .height = fields[3], .refresh_mhz = fields[4], .flags = fields[5]};
        head->scale120 = fields[6];
        head->transform = fields[7];
        head->role = fields[8];
        head->x = fields[9];
        head->y = fields[10];
        return true;
    }
    return false;
}

int monitor_load(struct MonitorLayout* layout) {
    char* path = NULL;
    int status = file_path(layout, false, &path);
    if (status)
        return status;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    free(path);
    if (fd < 0)
        return errno;
    struct stat st;
    FILE* stream =
        !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() ? fdopen(fd, "r") : NULL;
    if (!stream) {
        close(fd);
        return EINVAL;
    }
    struct MonitorLayout* draft = monitor_layout_copy(layout);
    bool* read = calloc(layout->count, sizeof(*read));
    // Eleven unsigned decimal fields plus separators and a trailing NUL.
    char line[11 * 21 + 1];
    status = EINVAL;
    if (!draft || !read)
        status = ENOMEM;
    else if (fgets(line, sizeof(line), stream) &&
             (!strcmp(line, "TVVT-1 0\n") || !strcmp(line, "TVVT-1 1\n"))) {
        draft->x11_native = line[7] == '1';
        size_t i = 0;
        for (; i < layout->count; ++i)
            if (!fgets(line, sizeof(line), stream) || !parse_monitor(line, draft, read))
                break;
        if (i == layout->count && fgetc(stream) == EOF && !ferror(stream) &&
            !(status = monitor_validate(draft))) {
            layout->x11_native = draft->x11_native;
            memcpy(layout->heads, draft->heads, layout->count * sizeof(*draft->heads));
        }
    }
    free(draft);
    free(read);
    fclose(stream);
    return status;
}

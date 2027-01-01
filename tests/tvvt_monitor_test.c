// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "monitor_layout.h"
#include "xunits.h"
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct MonitorChoice head(uint64_t id, unsigned width, unsigned height, int x, int y) {
    return (struct MonitorChoice){.id = id,
                                  .sink = {.identity = id},
                                  .mode = {.width = width, .height = height, .timing = 147},
                                  .role = MONITOR_EXTEND,
                                  .x = x,
                                  .y = y,
                                  .scale120 = 120};
}

static void persistence(struct MonitorLayout* layout) {
    char temp[] = "tvvt-display-XXXXXX";
    assert(mkdtemp(temp));
    char* cwd = getcwd(NULL, 0);
    assert(cwd && !chdir(temp));
    char* root = getcwd(NULL, 0);
    char* config = NULL;
    assert(root && asprintf(&config, "%s/first/session", root) > 0);
    assert(!setenv("XDG_CONFIG_HOME", config, 1));
    free(root);
    layout->x11_native = true;
    assert(!monitor_save(layout));
    assert(!chdir(config));
    free(config);
    struct MonitorLayout* other = monitor_layout_copy(layout);
    for (size_t i = 0; i < layout->count; ++i) {
        other->heads[i] = layout->heads[layout->count - 1 - i];
        other->heads[i].id += 40;
        other->heads[i].scale120 = 120;
    }
    other->x11_native = false;
    assert(!monitor_load(other) && other->x11_native);
    for (size_t i = 0; i < layout->count; ++i) {
        struct MonitorChoice* h = &other->heads[i];
        assert(h->scale120 == monitor_find(layout, h->id - 40)->scale120);
        assert(!h->mode.timing && !h->mode.provider);
    }
    // Corrupt a record. A failed restore cannot publish a partial layout.
    DIR* dir = opendir("tvvt-wc/displays");
    assert(dir);
    struct dirent* entry;
    while ((entry = readdir(dir))) {
        if (*entry->d_name == '.')
            continue;
        char* path = NULL;
        assert(asprintf(&path, "tvvt-wc/displays/%s", entry->d_name) > 0);
        FILE* f = fopen(path, "a");
        assert(f && fputs("extra\n", f) >= 0 && !fclose(f));
        other->x11_native = false;
        assert(monitor_load(other) == EINVAL && !other->x11_native);
        assert(!unlink(path));
        free(path);
    }
    closedir(dir);
    other->heads[1].sink = other->heads[0].sink;
    assert(monitor_save(other) == ENOTSUP);
    // Identical monitors require the connector when the EDID cannot
    // disambiguate them. Ordinals and process-local IDs must not matter.
    other->heads[0].sink.connector = 37;
    assert(monitor_save(other) == ENOTSUP);
    other->heads[1].sink.connector = 42;
    assert(!monitor_save(other));
    struct MonitorChoice swap = other->heads[1];
    other->heads[1] = other->heads[0];
    other->heads[0] = swap;
    other->heads[0].x += 64;
    other->heads[0].id += 10;
    assert(!monitor_load(other) && other->heads[0].x == swap.x);
    dir = opendir("tvvt-wc/displays");
    assert(dir);
    while ((entry = readdir(dir)))
        if (*entry->d_name != '.')
            assert(!unlinkat(dirfd(dir), entry->d_name, 0));
    closedir(dir);
    free(other);
    assert(!rmdir("tvvt-wc/displays") && !rmdir("tvvt-wc") && !chdir("../.."));
    assert(!rmdir("first/session") && !rmdir("first") && !chdir(cwd) && !rmdir(temp));
    free(cwd);
}

static void x11_grid(void) {
    const unsigned scales[] = {120, 150, 180, 210, 240, 300};
    for (size_t i = 0; i < sizeof(scales) / sizeof(*scales); ++i) {
        unsigned scale = scales[i];
        for (int x = INT16_MIN; x <= INT16_MAX; ++x) {
            // A popup to the left of the root and one to the right must
            // stay symmetric. Round only once at a shared logical edge.
            assert(x11_pixels(-x, scale) == -x11_pixels(x, scale));
            assert(x11_logical(x11_pixels(x, scale), scale) == x);
        }
        for (int width = 1; width <= UINT16_MAX; ++width) {
            int logical = x11_logical(width, scale);
            assert(x11_extent(logical, width, scale) == width);
        }
    }
}

int main(void) {
    x11_grid();
    struct MonitorLayout* layout = monitor_layout_create(3);
    assert(layout && !monitor_layout_create(SIZE_MAX));
    struct MonitorChoice* a = layout->heads;
    a[0] = head(3, 3840, 2160, 0, 0);
    a[0].scale120 = 180;
    a[0].role = MONITOR_PRIMARY;
    a[1] = head(2, 1920, 1080, -1080, -73);
    a[1].transform = 1;
    a[2] = head(1, 1280, 800, 2560, 300);
    assert(!monitor_validate(layout) && a[0].x == 1080 && a[0].y == 73);
    persistence(layout);
    a[2].x++;
    assert(monitor_validate(layout) == ENXIO);
    a[2].x -= 2;
    assert(monitor_validate(layout) == EEXIST);
    a[2].x = INT_MIN;
    assert(monitor_validate(layout) == EOVERFLOW);
    a[2].role = MONITOR_MIRROR;
    assert(!monitor_validate(layout));
    a[1].role = MONITOR_PRIMARY;
    assert(monitor_validate(layout) == EINVAL);
    a[1].role = a[0].role = MONITOR_OFF;
    assert(monitor_validate(layout) == EINVAL);
    a[1].role = MONITOR_PRIMARY;
    a[0].transform = 4;
    assert(monitor_validate(layout) == ERANGE);
    a[0].transform = 0;
    a[0].scale120 = 0;
    assert(monitor_validate(layout) == ERANGE);
    a[0].scale120 = UINT32_MAX;
    assert(monitor_validate(layout) == ERANGE);
    a[0].scale120 = 210;
    int w, h;
    assert(monitor_logical_size(a, &w, &h) && w == 2194 && h == 1234);
    free(layout);
    layout = monitor_layout_create(129);
    for (size_t i = 0; i < layout->count; ++i)
        layout->heads[i] = head(i + 1, 1366, 768, i * 1366, 0);
    layout->heads[128].role = MONITOR_PRIMARY;
    assert(!monitor_validate(layout));
    free(layout);
    puts("PASS: mixed scales, placement, connectivity, overflow and monitor profiles");
}

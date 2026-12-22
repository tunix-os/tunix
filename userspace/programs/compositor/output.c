// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "output.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int capture_frame(struct Output* output, const char* path) {
    char* temporary;
    if (asprintf(&temporary, "%s.XXXXXX", path) < 0)
        return -1;
    int fd = mkstemp(temporary);
    FILE* stream = fd < 0 ? NULL : fdopen(fd, "wb");
    int error = stream ? fprintf(stream, "P6\n%u %u\n255\n", output->width, output->height) < 0 : 1;
    unsigned char* rgb = stream ? malloc((size_t)output->width * 3) : NULL;
    if (!rgb)
        error = 1;
    const char* pixels = (const char*)pixman_image_get_data(output->pixels);
    const unsigned stride = pixman_image_get_stride(output->pixels);
    for (unsigned y = 0; !error && y < output->height; ++y) {
        const uint32_t* row = (const uint32_t*)(pixels + (size_t)y * stride);
        for (unsigned x = 0; x < output->width; ++x) {
            rgb[3 * x] = row[x] >> 16;
            rgb[3 * x + 1] = row[x] >> 8;
            rgb[3 * x + 2] = row[x];
        }
        error = fwrite(rgb, 3, output->width, stream) != output->width;
    }
    free(rgb);
    if (stream)
        error |= fclose(stream) != 0;
    else if (fd >= 0)
        close(fd);
    if (!error)
        error = rename(temporary, path) < 0;
    if (error && fd >= 0)
        unlink(temporary);
    free(temporary);
    return error ? -1 : 0;
}

static int present(struct Output* output, const pixman_region32_t* area) {
    struct OutputBackend* backend = output->backend;
    if (backend->lease.lease) {
        int count;
        const pixman_box32_t* boxes = pixman_region32_rectangles(area, &count);
        struct tunix_display_damage local[8];
        struct tunix_display_damage* damage = local;
        if ((size_t)count > sizeof(local) / sizeof(local[0]))
            damage = malloc((size_t)count * sizeof(*damage));
        if (damage)
            for (int i = 0; i < count; ++i)
                damage[i] = (struct tunix_display_damage){
                    boxes[i].x1, boxes[i].y1, boxes[i].x2 - boxes[i].x1, boxes[i].y2 - boxes[i].y1};
        int error = tunix_display_present(&backend->lease, damage, damage ? count : 0);
        if (damage != local)
            free(damage);
        if (error)
            goto failed;
    }
    if (backend->capture && capture_frame(output, backend->capture))
        goto failed;
    return 0;
failed:
    backend->failed = true;
    return -1;
}

bool output_start(struct Output* output, struct OutputBackend* backend, int scope,
                  unsigned connector) {
    if (scope >= 0) {
        if (tunix_display_begin_output(scope, connector, &backend->lease, &output->metadata))
            return false;
        output->width = backend->lease.width;
        output->height = backend->lease.height;
        if (output->width > INT_MAX / 4 || output->height > INT_MAX ||
            backend->lease.stride > INT_MAX) {
            tunix_display_end(&backend->lease);
            errno = EOVERFLOW;
            return false;
        }
    }
    output->pixels = pixman_image_create_bits(PIXMAN_x8r8g8b8, output->width, output->height,
                                              backend->lease.pixels, backend->lease.stride);
    if (!output->pixels) {
        if (backend->lease.lease)
            tunix_display_end(&backend->lease);
        errno = ENOMEM;
        return false;
    }
    output->present = present;
    output->backend = backend;
    return true;
}

int output_stop(struct Output* output, struct OutputBackend* backend) {
    if (output->pixels)
        pixman_image_unref(output->pixels);
    output->pixels = NULL;
    int result = backend->lease.lease ? tunix_display_end(&backend->lease) : 0;
    return result || backend->failed ? -1 : 0;
}

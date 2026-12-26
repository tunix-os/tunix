// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdio.h>

/* A frame must show both the known background and a bright label on it.
 * The output capture is written by native twc and passed read-only. */
static int frame_visible(unsigned color) {
    FILE* capture = fopen("/input/frame.ppm", "rb");
    if (!capture)
        return 0;
    unsigned w, h, painted = 0, label = 0;
    int valid = fscanf(capture, "P6\n%u %u\n255", &w, &h) == 2 && fgetc(capture) == '\n';
    unsigned char row[3 * 640];
    if (valid && w == 640 && h == 480)
        for (unsigned i = 0; i < h; i++) {
            if (fread(row, 1, sizeof(row), capture) != sizeof(row))
                break;
            for (unsigned j = 0; j < sizeof(row); j += 3) {
                unsigned c = (row[j] << 16) | (row[j + 1] << 8) | row[j + 2];
                if (c == color)
                    ++painted;
                else if (row[j] >= 192 && row[j + 1] >= 192 && row[j + 2] >= 192)
                    ++label;
            }
        }
    fclose(capture);
    return painted > 10000 && label > 32;
}

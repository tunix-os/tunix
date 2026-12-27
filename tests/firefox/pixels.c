// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The page paints a CSS background, draws a rectangle in JS and overlays DOM
// text. Sample the interiors so that font selection and edge AA cannot affect
// the result. A successfully encoded blank/error page must fail qualification.
int main(int argc, char** argv) {
    png_image image = {.version = PNG_IMAGE_VERSION};
    if (argc != 2 || !png_image_begin_read_from_file(&image, argv[1])) {
        fprintf(stderr, "PNG open failed: %s\n", image.message);
        return 1;
    }
    image.format = PNG_FORMAT_RGB;
    if (image.width != 800 || image.height != 600)
        return 1;
    unsigned char* pixels = malloc(PNG_IMAGE_SIZE(image));
    if (!pixels || !png_image_finish_read(&image, NULL, pixels, 0, NULL)) {
        fprintf(stderr, "PNG read failed: %s\n", image.message);
        return 1;
    }
    const unsigned char* css = pixels + 3 * (450 * 800 + 700);
    const unsigned char* script = pixels + 3 * (50 * 800 + 50);
    printf("Firefox CSS #%02x%02x%02x canvas #%02x%02x%02x\n", css[0], css[1], css[2], script[0],
           script[1], script[2]);
    int failed = memcmp(css, "\x25\x42\x77", 3) || memcmp(script, "\x60\xc2\x80", 3);
    png_image_free(&image);
    free(pixels);
    return failed;
}

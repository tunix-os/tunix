/* Deliberately tiny DSO. The worker must be able to open this exact image
 * after confinement, unload it and use a new mapping on the next iteration. */
#include <stdint.h>

static __thread uint32_t runs;

uint32_t platform_pixel(uint32_t x, uint32_t y, unsigned frame) {
    ++runs;
    // The host checks this stripe independently in the composited output.
    if (y >= 72 && y < 108)
        return 0xff2ebc77;
    return 0xff000000 | (((x + frame) & 255) << 16) | (((y + frame) & 255) << 8) | ((x ^ y) & 255);
}

uint32_t platform_draw_count(void) {
    return runs;
}

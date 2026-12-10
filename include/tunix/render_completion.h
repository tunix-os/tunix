#pragma once
#include <stdint.h>

struct tunix_render_completion {
    uint64_t sequence;
    uint32_t error, name;
};

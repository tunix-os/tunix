// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

struct tunix_render_completion {
    uint64_t sequence;
    uint32_t error, name;
};

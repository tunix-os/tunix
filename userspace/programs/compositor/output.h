// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "scene.h"
#include <tunix/display_inventory.h>

struct OutputBackend {
    struct tunix_pixel_output lease;
    const char* capture;
    bool failed;
};

bool output_start(struct Output*, struct OutputBackend*, int scope, unsigned connector);
int output_stop(struct Output*, struct OutputBackend*);

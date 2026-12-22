// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** Pass this scope to tunix_service_connect with SOCK_NONBLOCK. "render" selects
 * the oldest live render provider; "render.<decimal incarnation>" selects one. */
#define TU_RENDER_SCOPE (-4)
#define TUNIX_SERVICE_PEER_RENDER 16u

/** GPU allocation descriptors support SCM_RIGHTS and survive provider loss as
 * inert descriptions. Import checks the live driver grant and the exact file.
 * The first layout is a single packed BGRA8 image with one mip level. */
#define TU_RENDER_CREATE 0x54554701u
#define TU_RENDER_DESCRIBE 0x54554702u
#define TU_RENDER_DERIVE 0x54554703u
#define TU_RENDER_IMPORT 0x54554704u
/** Provider-only poll descriptor. HUP means the last allocation leaf retired. */
#define TU_RENDER_WATCH 0x54554705u
/** Operating GPU only. Reserve ledger bytes until final close or grant retirement. */
#define TU_RENDER_RESERVE 0x54554706u
/** Resize a provider-owned reservation. The argument points to a nonzero byte count. */
#define TU_RENDER_RESIZE_RESERVATION 0x54554707u

enum { TU_RENDER_SAMPLE = 1, TU_RENDER_TARGET = 2 };

struct tunix_render_layout {
    uint32_t width, height, rights, reserved;
};

struct tunix_render_allocation {
    uint64_t provider, grant, allocation;
    struct tunix_render_layout layout;
};

/** IMPORT takes a leaf descriptor on the operating GPU descriptor. */
struct tunix_render_import {
    int32_t fd;
    uint32_t reserved;
    struct tunix_render_allocation allocation;
};

/** The render endpoint opens one offscreen context. Sequences start at one. */
struct tunix_render_opened {
    uint64_t provider, context;
};

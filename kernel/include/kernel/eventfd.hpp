// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/eventfd.h>

namespace kernel::vfs {
struct Files;

/// Publish a pollable, transferable counter charged to the caller. Thread context only.
long eventfd(Files&, unsigned initial, unsigned flags);
}

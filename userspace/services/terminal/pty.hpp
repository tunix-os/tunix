// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

namespace terminal_service {
/// Fixed pool of migratable logical owners; no per-PTY thread or CPU affinity.
bool start_pty_workers();
}

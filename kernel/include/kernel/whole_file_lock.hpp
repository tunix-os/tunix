// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

namespace kernel::vfs {
struct File;
struct Files;

/// Advisory lock owned by an exact open file description.
long whole_file_lock(Files&, int descriptor, File&, unsigned operation);
/// Retire ownership and wake blocked calls after the last slot/transfer closes.
void whole_file_lock_close(File&);
}

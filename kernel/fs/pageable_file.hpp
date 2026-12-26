// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs.hpp>
#include <kernel/user_memory.hpp>

namespace kernel::vfs {
template <user::SharedObject& (*backing)(File&)>
long sequential_io(File& file, Transfer& transfer, size_t bytes, bool writing) {
    int64_t cursor;
    if (!position_begin(file, cursor))
        return -TU_EINTR;
    uint64_t offset = cursor;
    const bool append = writing && (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_APPEND);
    auto& object = backing(file);
    const auto result = user::shared_io(object, transfer, bytes, offset, writing, append);
    position_end(file, result > 0 ? int64_t(offset) : cursor);
    return result;
}

/// One data path for anonymous memfds and private temporary files. A mapping
/// and an open description always address the same pageable object, including
/// after unlink or truncate. Only the inode backend owns permission checks.
template <user::SharedObject& (*backing)(File&)>
constexpr Operations pageable_file(Operations ops = {}) {
    ops.pages = backing;
    ops.seekable = true;
    ops.read = [](File& f, Transfer& t, size_t n) {
        return sequential_io<backing>(f, t, n, false);
    };
    ops.write = [](File& f, Transfer& t, size_t n) {
        return sequential_io<backing>(f, t, n, true);
    };
    ops.read_at = [](File& f, Transfer& t, size_t n, uint64_t offset) {
        return user::shared_io(backing(f), t, n, offset, false, false);
    };
    ops.write_at = [](File& f, Transfer& t, size_t n, uint64_t offset) {
        return user::shared_io(backing(f), t, n, offset, true, false);
    };
    ops.allocate = [](File& f, uint64_t offset, uint64_t length, FileSizeLimit& limit,
                      unsigned mode) -> long {
        if (mode)
            return -TU_ENOTSUP;
        return user::allocate_memfd(backing(f), offset, length, limit);
    };
    ops.sync = [](File&, SyncIntent) { return 0L; };
    return ops;
}
}

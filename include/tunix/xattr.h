// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/** TU_XATTR(fd, path, name, buffer, bytes, flags). Path operations are
 * relative to fd. TU_XATTR_DESCRIPTOR instead requires a null path and a
 * pinned FD with STAT (query) or METADATA (mutation). Only user.* names
 * are exposed. A zero-size GET or LIST returns the required byte count. */
enum { TU_XATTR = 591 };

enum tunix_xattr_flags {
    TU_XATTR_CREATE = 1,  ///< Fail with EEXIST if the name already exists.
    TU_XATTR_REPLACE = 2, ///< Fail with ENODATA if the name is absent.
    TU_XATTR_GET = 0,
    TU_XATTR_LIST = 4, ///< Null name. Returns a sequence of NUL-terminated names.
    TU_XATTR_SET = 8,  ///< An empty value is distinct from a missing name.
    TU_XATTR_REMOVE = 12,
    TU_XATTR_OP_MASK = 12,
    TU_XATTR_NOFOLLOW = 16,
    TU_XATTR_DESCRIPTOR = 32
};

/** Linux-compatible API limits in bytes. A filesystem's usable value space
 * can be smaller, depending on its block size and existing attributes. */
enum {
    TU_XATTR_NAME_MAX = 255, ///< Full name excluding the terminating NUL.
    TU_XATTR_SIZE_MAX = 65536,
    TU_XATTR_LIST_MAX = 65536
};

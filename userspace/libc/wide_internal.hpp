// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <wchar.h>

namespace tunix::wide {
/// Decode using an explicit encoding, including a stream's frozen locale.
size_t decode(wchar_t*, const char*, size_t, mbstate_t&, bool utf8);

/// Decode one scalar from a NUL-terminated string for the formatter.
inline int format_decode(wchar_t* value, const char* text, bool utf8) {
    mbstate_t state{};
    const auto result = decode(value, text, 4, state, utf8);
    return result <= 4 ? int(result) : -1;
}

/// The output has room for four bytes, including all supported UTF-8 scalars.
size_t encode(char*, unsigned scalar, bool utf8);
}

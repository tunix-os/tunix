// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace tunix::timezone {
/** Check a candidate zone including its future rules without changing TZ or
 * any thread's active selection. For core administration, not a public ABI. */
__attribute__((visibility("hidden"))) int validate_installed_zone(const char* name);

struct LocalType {
    int32_t offset; ///< Seconds east of UTC.
    bool daylight;
    const char* name;
};

/** Validated view of an immutable TZif snapshot. The caller retains the bytes
 * through all lookups. POSIX timestamps use files without leap corrections. */
class File {
public:
    int parse(const void* data, size_t bytes);

    unsigned type_count() const {
        return types_;
    }

    LocalType type(unsigned index) const;
    unsigned type_at(int64_t seconds) const;
    bool uses_footer(int64_t seconds) const;

    const char* footer() const {
        return footer_;
    }

    size_t footer_bytes() const {
        return footer_bytes_;
    }

private:
    int64_t transition(unsigned index) const;
    const uint8_t* times_ = nullptr;
    const uint8_t* indexes_ = nullptr;
    const uint8_t* records_ = nullptr;
    const char* names_ = nullptr;
    const char* footer_ = nullptr;
    size_t footer_bytes_ = 0;
    unsigned width_ = 0, transitions_ = 0, types_ = 0;
};
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/driver_contract.hpp>

namespace kernel::service_image {
using tunix::driver::matches_contract;

inline bool contract_named(const char* name, const char* wanted) {
    if (!wanted)
        return false;
    while (*name && *name == *wanted) {
        ++name;
        ++wanted;
    }
    return *name == *wanted;
}
}

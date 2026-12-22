// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <typeinfo>

namespace gnu_probe {
struct Tag {};

inline int shared_counter;

struct Identity {
    int* counter;
    const std::type_info* type;
};
}

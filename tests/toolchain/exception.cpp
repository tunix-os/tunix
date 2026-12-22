// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdexcept>
#include <string>

extern "C" void raise_error() {
    throw std::runtime_error(std::string("tunix exception"));
}

#include "identity.hpp"

extern "C" gnu_probe::Identity probe_identity() {
    return {&gnu_probe::shared_counter, &typeid(gnu_probe::Tag)};
}

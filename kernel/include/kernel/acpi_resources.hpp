// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/acpi_namespace.hpp>
#include <uacpi/resources.h>

namespace kernel::acpi {
// Input is uACPI's validated native descriptor, not an untrusted byte buffer.
// Failure leaves the root unchanged. Empty descriptors carry no extent.
// Validates the complete set before publishing bus identity; disallows ambiguous
// same-space overlaps and duplicate/overlapping root bus ownership.
bool finish_root(NamespaceRoot& root, uint64_t segment, uint64_t base_bus,
                 const NamespaceRoots& previous);
bool append_root_resource(NamespaceRoot& root, const uacpi_resource& descriptor);
}

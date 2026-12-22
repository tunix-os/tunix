// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci_intx.hpp>
#include <uacpi/resources.h>

namespace kernel::pci {
// Decode one assigned _CRS descriptor selected by _PRT SourceIndex.
// Both producer and consumer link descriptors occur in firmware; the link's
// identity and enabled status are checked by the live resolver separately.
bool decode_intx_resource(const uacpi_resource&, IntxRoute&);
}

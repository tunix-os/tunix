// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci.hpp>
#include <kernel/virtual_memory.hpp>

namespace kernel::pci {
bool test_shared_intx(Config, const Inventory&, const Function* const[2],
                      const memory::DeviceMapping[2]);
}

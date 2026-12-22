// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi_pci_intx.hpp>

namespace kernel::pci {
bool decode_intx_resource(const uacpi_resource& r, IntxRoute& output) {
    uint8_t trigger, polarity, sharing;
    uint32_t gsi;
    if (r.type == UACPI_RESOURCE_TYPE_IRQ && r.irq.num_irqs == 1 && r.irq.irqs[0] < 16) {
        trigger = r.irq.triggering;
        polarity = r.irq.polarity;
        sharing = r.irq.sharing;
        gsi = r.irq.irqs[0];
    } else if (r.type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ && r.extended_irq.num_irqs == 1 &&
               r.extended_irq.direction <= UACPI_CONSUMER && !r.extended_irq.source.length) {
        trigger = r.extended_irq.triggering;
        polarity = r.extended_irq.polarity;
        sharing = r.extended_irq.sharing;
        gsi = r.extended_irq.irqs[0];
    } else {
        return false;
    }
    if (trigger != UACPI_TRIGGERING_LEVEL || sharing != UACPI_SHARED ||
        (polarity != UACPI_POLARITY_ACTIVE_HIGH && polarity != UACPI_POLARITY_ACTIVE_LOW)) {
        return false;
    }
    output = {gsi, polarity == UACPI_POLARITY_ACTIVE_LOW};
    return true;
}
}

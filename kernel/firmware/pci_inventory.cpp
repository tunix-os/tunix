#include <kernel/dmar_handoff.hpp>
#include "pci_inventory.hpp"

namespace kernel::platform::azw_n100 {
bool matches_inventory(const pci::Inventory& inventory) {
    if (inventory.count != sizeof(devices) / sizeof(devices[0]))
        return false;
    bool seen[20]{};
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto* d = profile(inventory.functions[i]);
        if (!d || seen[d - devices])
            return false;
        seen[d - devices] = true;
    }
    return true;
}

}

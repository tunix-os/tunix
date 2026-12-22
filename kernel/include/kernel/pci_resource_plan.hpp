// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/acpi_namespace.hpp>
#include <kernel/pci_resources.hpp>

namespace kernel::pci {
// Boot-owned control-plane tree. No hardware writes or chipset identities.
// Partial preparation retains nodes but never publishes ready().
class ResourcePlan {
public:
    ~ResourcePlan() {
        for (size_t i = 0; i < used_; ++i) {
            entries_[i]->~Entry();
            memory::deallocate(entries_[i]);
        }
    }

    bool initialize(const acpi::NamespaceRoots&, const Inventory&, Config,
                    const device::Resource* exclusions, size_t count);
    bool claim_device(size_t function, device::SpaceKind, device::Range, uint64_t owner,
                      device::ResourceToken&);
    bool enclosing(device::Space, device::Range, size_t bridge, device::ResourceToken&,
                   size_t root = SIZE_MAX) const;
    /// Verify contiguous, same-owner register claims made during controller retirement.
    bool owns_memory(uint64_t owner, device::Range) const;
    bool conflicts(device::Space, device::Range, size_t bridge) const;

    bool inspect(device::ResourceToken token, device::Resource& out) const {
        return registry_.inspect(token, out);
    }

    bool ready() const {
        return ready_;
    }

    /// Requester ID of a bridge whose firmware windows prevented publication.
    uint32_t failed_bridge() const {
        return failed_bridge_;
    }

    size_t count() const {
        return used_;
    }

private:
    struct Entry {
        device::ResourceNode node;
        device::ResourceToken token;
        device::Resource resource;
        size_t bridge, root;
    };

    device::ResourceRegistry registry_;
    OwnedArray<Entry*> entries_; // Registry tokens retain stable node addresses.
    OwnedArray<device::Resource> exclusions_;
    size_t used_ = 0, excluded_ = 0;
    const Inventory* inventory_ = nullptr;
    bool ready_ = false;
    uint32_t failed_bridge_ = UINT32_MAX;
    bool claim(device::Space, device::Range, device::ClaimKind, uint64_t, size_t,
               device::ResourceToken parent = {}, size_t root = SIZE_MAX);
    bool exclude(device::Space, device::Range);
    bool publish_exclusions();
    OwnedArray<size_t> roots_;
    bool bridge_windows(Config, const Function&, size_t, size_t root);
};

ResourcePlan& platform_resources();
bool prepare_platform_resources(Config);
enum class ResourceRefusal { none, unavailable, ownership, routing };
bool reserve_platform_resource(size_t function, device::SpaceKind, device::Range, uint64_t owner,
                               device::ResourceToken&, ResourceRefusal* = nullptr);
/// Size an exclusively owned, drained endpoint after its stop protocol. Its
/// register prefix must already be claimed. Restore decoding only after all
/// assigned BARs are reserved; return the full size of the selected memory BAR.
bool measure_stopped_bar(size_t function, Config, unsigned bar, size_t prefix_bytes, size_t& bytes);

/// Account for the assigned apertures of a contained endpoint with no runtime
/// driver. A BAR already covered by a firmware reservation stays firmware-owned.
bool claim_stopped_bars(size_t function, Config);

}

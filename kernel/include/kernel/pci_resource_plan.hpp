#pragma once
#include <kernel/acpi_namespace.hpp>
#include <kernel/pci_resources.hpp>

namespace kernel::pci {
// Boot-owned control-plane tree. No hardware writes or chipset identities.
// Partial preparation retains nodes but never publishes ready().
class ResourcePlan {
public:
    static constexpr size_t capacity = 4096, max_exclusions = 2048;
    bool initialize(const acpi::NamespaceRoots&, const Inventory&, Config,
                    const device::Resource* exclusions, size_t count);
    bool claim_device(size_t function, device::SpaceKind, device::Range, uint64_t owner,
                      device::ResourceToken&);
    bool enclosing(device::Space, device::Range, uint16_t bridge, device::ResourceToken&,
                   uint16_t root = UINT16_MAX) const;
    bool conflicts(device::Space, device::Range, uint16_t bridge) const;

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
        uint16_t bridge, root;
    };

    device::ResourceRegistry registry_;
    Entry entries_[capacity]{};
    device::Resource exclusions_[max_exclusions]{};
    size_t used_ = 0, excluded_ = 0;
    const Inventory* inventory_ = nullptr;
    bool ready_ = false;
    uint32_t failed_bridge_ = UINT32_MAX;
    bool claim(device::Space, device::Range, device::ClaimKind, uint64_t, uint16_t,
               device::ResourceToken parent = {}, uint16_t root = UINT16_MAX);
    bool exclude(device::Space, device::Range);
    bool publish_exclusions();
    uint16_t roots_[Inventory::capacity]{};
    bool bridge_windows(Config, const Function&, uint16_t, uint16_t root);
};

ResourcePlan& platform_resources();
bool prepare_platform_resources(Config);
enum class ResourceRefusal { none, unavailable, ownership, routing };
bool reserve_platform_resource(size_t function, device::SpaceKind, device::Range, uint64_t owner,
                               device::ResourceToken&, ResourceRefusal* = nullptr);
}

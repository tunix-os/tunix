#include <kernel/pci_intx.hpp>
#include <kernel/acpi_pci_intx.hpp>
#include <kernel/irq_shared.hpp>
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace kernel;

struct Source {
    unsigned calls = 0;
    bool pending = false;
};

bool handle(void* p) {
    auto& s = *static_cast<Source*>(p);
    ++s.calls;
    const auto pending = s.pending;
    s.pending = false;
    return pending;
}

int main() {
    alignas(uacpi_resource) unsigned char storage[sizeof(uacpi_resource) + 16]{};
    auto& resource = *reinterpret_cast<uacpi_resource*>(storage);
    resource.type = UACPI_RESOURCE_TYPE_EXTENDED_IRQ;
    auto& ext = resource.extended_irq;
    ext.num_irqs = 1;
    ext.triggering = UACPI_TRIGGERING_LEVEL;
    ext.sharing = UACPI_SHARED;
    ext.irqs[0] = 21;
    pci::IntxRoute route;
    for (auto direction : {UACPI_PRODUCER, UACPI_CONSUMER}) {
        ext.direction = direction;
        assert(pci::decode_intx_resource(resource, route) && route.gsi == 21 && !route.low);
    }
    ext.polarity = UACPI_POLARITY_ACTIVE_LOW;
    assert(pci::decode_intx_resource(resource, route) && route.low);
    ext.num_irqs = 2;
    assert(!pci::decode_intx_resource(resource, route));
    ext.num_irqs = 1;
    ext.sharing = UACPI_EXCLUSIVE;
    assert(!pci::decode_intx_resource(resource, route));
    ext.sharing = UACPI_SHARED;
    ext.triggering = UACPI_TRIGGERING_EDGE;
    assert(!pci::decode_intx_resource(resource, route));
    ext.triggering = UACPI_TRIGGERING_LEVEL;
    ext.source.length = 1;
    assert(!pci::decode_intx_resource(resource, route));
    size_t index = 99;
    pci::PrtEntry entries[]{{0x4ffff, 20, 0, 0}, {0x80000, 21, 1, 1}};
    assert(pci::match_prt(entries, 2, {0, 0, 4, 7}, 0, index) == pci::PrtResult::found &&
           index == 0);
    assert(pci::match_prt(entries, 2, {0, 0, 8, 1}, 1, index) == pci::PrtResult::absent);
    entries[1] = {0x40007, 20, 0, 0};
    assert(pci::match_prt(entries, 2, {0, 0, 4, 7}, 0, index) == pci::PrtResult::invalid);
    entries[1].pin = 4;
    assert(pci::match_prt(entries, 2, {0, 0, 4, 7}, 0, index) == pci::PrtResult::invalid);
    entries[1] = {0x200000, 20, 0, 0};
    assert(pci::match_prt(entries, 2, {0, 0, 4, 7}, 0, index) == pci::PrtResult::invalid);
    assert(pci::swizzle_intx(pci::swizzle_intx(0, 3), 2) == 1);
    irq::SharedHandlers handlers;
    Source sources[9];
    irq::SharedMember members[9];
    for (unsigned i = 0; i < 8; ++i)
        assert(handlers.bind(handle, &sources[i], members[i]));
    assert(!handlers.bind(handle, &sources[8], members[8]));
    assert(handlers.dispatch() == 0 && sources[0].calls == 0);
    for (unsigned i = 0; i < 8; ++i)
        assert(handlers.enable(members[i], true));
    sources[0].pending = sources[5].pending = true;
    assert(handlers.dispatch() == 2 && !sources[0].pending && !sources[5].pending);
    assert(handlers.remove(members[0]));
    assert(!handlers.enable(members[0], true));
    assert(handlers.bind(handle, &sources[8], members[8]));
    assert(members[8].generation != members[0].generation);
    assert(!handlers.remove(members[0]));
    sources[5].pending = true;
    assert(handlers.dispatch() == 1 && sources[8].calls == 0);
    assert(handlers.enable(members[8], true));
    assert(handlers.dispatch() == 0 && sources[8].calls == 1);
    assert(handlers.members() == 8 && handlers.enabled() == 8);
    puts("PCI INTx routing and shared-handler lifecycle passed");
}

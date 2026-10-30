#pragma once
#include <kernel/usb/xhci.hpp>
#include <kernel/usb/xhci_context.hpp>
#include <kernel/usb/xhci_ring.hpp>
#include <kernel/usb/xhci_start.hpp>
#include <kernel/usb/xhci_protocol.hpp>
#include <kernel/usb/transport.hpp>
#include <kernel/usb/configuration.hpp>

namespace kernel::usb::xhci::detail {
constexpr unsigned max_controllers = 2, max_scratchpads = 64, max_slots = 8;

struct Controller {
    size_t index = 0, pages = 0;
    uint64_t physical = 0;
    memory::DeviceMapping mmio{}, config{};
    memory::PageAllocation dma{};
    iommu::Engine* engine = nullptr;
    iommu::Domain domain;
    iommu::Scope source{};
    Capability capability;
    Protocols protocols;
    CommandRing commands;
    EventRing events;
    irq::Message message;
    uint64_t interrupts = 0;
    ControllerStart transition;
    unsigned device_page = 0;

    struct Device {
        TransferRing ep0, interrupt;
        uint8_t slot = 0, port = 0, speed_id = 0, interrupt_index = 0;
        bool retiring = false;
        DeviceRoute route{};
        Speed rate = Speed::unknown;
        unsigned page = 0;
        uint16_t packet = 0;
    } devices[max_slots];
};

uint32_t read(Controller&, unsigned);
void write(Controller&, unsigned, uint32_t);
device::ControllerControl io(Controller&);
void acknowledge(Controller&);
bool command(Controller&, Trb request, Trb& completion);
bool enumerate(Controller&);
bool probe_device(Controller&, DeviceRoute, Speed, unsigned depth, unsigned& count);
bool hub_probe(Controller&, Controller::Device&, const Configuration&, unsigned depth,
               unsigned& count);
bool report_probe(Controller&, Controller::Device&, const Configuration&);
bool control(Controller&, Controller::Device&, Setup, size_t& actual);

inline uint64_t iova(unsigned page) {
    return 0x1000 + uint64_t(page) * 4096;
}

inline uint8_t* page(Controller& c, unsigned number) {
    return static_cast<uint8_t*>(c.dma.base) + number * 4096;
}
}

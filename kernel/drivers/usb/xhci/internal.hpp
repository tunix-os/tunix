#pragma once
#include <kernel/usb/xhci.hpp>
#include <kernel/usb/xhci_context.hpp>
#include <kernel/usb/xhci_ring.hpp>
#include <kernel/usb/xhci_start.hpp>
#include <kernel/usb/xhci_protocol.hpp>
#include <kernel/usb/transport.hpp>
#include <kernel/usb/configuration.hpp>
#include <kernel/usb/runtime.hpp>
#include <kernel/usb/inventory.hpp>

#include <kernel/usb/mass_storage.hpp>

namespace kernel::usb::xhci::detail {
struct Disk;
constexpr unsigned max_controllers = 2, max_scratchpads = 64, max_slots = 8, max_hids = 4,
                   device_pages = 4 + max_hids * 4 + 2;
static_assert(max_controllers == inventory::Registry::controllers &&
              max_slots == inventory::Registry::slots);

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
    unsigned device_page = 0, ordinal = 0;
    bool persistent = false;
    unsigned storage_page = 0, next_disk_unit = 0, disk_cursor = 0;
    uint64_t storage_work = 0;
    thread::WaitQueue wake;

    struct Device {
        TransferRing ep0, interrupt;
        uint8_t slot = 0, port = 0, speed_id = 0, interrupt_index = 0;
        bool retiring = false;
        DeviceRoute route{};
        Speed rate = Speed::unknown;
        bool published = false, hub = false, configured = false;
        uint64_t observation = 0;
        unsigned depth = 0, hub_ports = 0;
        bool multiple_tt = false;

        struct Hid {
            TransferRing ring, output;
            runtime::Handle handle;
            uint8_t endpoint = 0, output_endpoint = 0, interface_number = 0;
            uint16_t output_bytes = 0;
            uint16_t bytes = 0;
            unsigned page = 0;
            bool active = false;
            uint64_t reports = 0;
        } hid[max_hids];

        struct Bulk {
            TransferRing ring;
            uint8_t address = 0; // USB endpoint address, not the xHCI context index.
            unsigned index() const { return (address & 15) * 2 + (address >> 7); }
        } bulk[2]; // OUT then IN.

        Disk* disk = nullptr;
        storage::BulkOnly bot;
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
bool prepare_storage(Controller&, Controller::Device&, const Configuration&);
bool service_storage(Controller&, bool& worked);
bool set_configuration(Controller&, Controller::Device&, uint8_t);
void close_storage(Controller::Device&);
bool prepare_hid(Controller&, Controller::Device&, const Configuration&);
bool runtime_event(Controller&, const Trb&);
// Mark disconnected root-port backing closed; never wait/submit another command here.
bool retire_disconnected_transfer(Controller&, Controller::Device&, const Trb&,
                                  const TransferRing&, unsigned endpoint);
bool retire(Controller&, Controller::Device&);
bool scan_hub(Controller&, Controller::Device&, unsigned& count);
bool retire_subtree(Controller&, unsigned port, uint32_t route, unsigned depth);
void worker(void*);
bool wait_interrupt(Controller&, uint64_t observed, uint64_t deadline);
void close_root(Controller&, unsigned port);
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

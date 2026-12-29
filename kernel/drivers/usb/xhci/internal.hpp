// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/usb/xhci.hpp>
#include <kernel/owned_array.hpp>
#include <new>
#include <kernel/usb/xhci_context.hpp>
#include <kernel/usb/xhci_ring.hpp>
#include <kernel/usb/xhci_start.hpp>
#include <kernel/usb/xhci_protocol.hpp>
#include <kernel/usb/transport.hpp>
#include <kernel/usb/configuration.hpp>
#include <kernel/usb/runtime.hpp>
#include <kernel/usb/inventory.hpp>
#include <kernel/device_tree.hpp>

#include <kernel/usb/mass_storage.hpp>
#include <kernel/usb/audio.hpp>

namespace kernel::usb::xhci::detail {
struct Disk;
struct Iso;
constexpr unsigned endpoint_directions = 30; // USB EP1..15, IN and OUT.

inline bool streaming(const AlternateDescription& a) {
    return a.device_class == 1 && a.subclass == 2 && (a.protocol == 0 || a.protocol == 0x20);
}

// Apply the HID report-descriptor ABI at driver binding. Other interfaces on
// the same configuration can still supply boot storage or keyboard input.
inline bool supported_hid(const AlternateDescription& alt) {
    return alt.initial && alt.device_class == 3 && alt.report_bytes &&
           alt.report_bytes <= runtime::descriptor_capacity;
}

// EP1..15 IN are the possible HID inputs per USB device. Reserve IOVA
// using wire geometry; only mapped pages consume RAM.
constexpr unsigned input_endpoints = 15, base_pages = 6;
constexpr unsigned hid_report_pages = (tunix::hid::report_bytes + 4095) / 4096;
constexpr unsigned hid_ring_pages = 2 * input_endpoints;
constexpr unsigned hid_buffer_base =
    (base_pages + hid_ring_pages + hid_report_pages - 1) / hid_report_pages * hid_report_pages;
constexpr unsigned slot_stride = hid_buffer_base + 2 * input_endpoints * hid_report_pages;

// Each HID or BOT interface consumes a distinct IN endpoint. Bulk ring pairs
// can occupy the unused HID slots at the top of this address range.
constexpr unsigned bulk_offset(unsigned pages) {
    return slot_stride - pages;
}

struct Controller {
    Controller* next = nullptr; // Boot-owned list, frozen before enrollment.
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
    unsigned iso_page{}, iso_stride{};
    unsigned device_page = 0, ordinal = 0;
    bool persistent = false;
    unsigned payload_page = 0, next_disk_unit = 0, unit_stride = 0, disk_cursor = 0;
    uint64_t service_work = 0;
    thread::WaitQueue wake;

    struct Device {
        TransferRing ep0, interrupt;
        uint8_t slot = 0, port = 0, speed_id = 0, interrupt_index = 0;
        bool retiring = false;
        DeviceRoute route{};
        Speed rate = Speed::unknown;
        bool published = false, hub = false, configured = false;
        uint64_t observation = 0;
        kernel::devtree::Entry tree;
        unsigned depth = 0, hub_ports = 0;
        bool multiple_tt = false;

        struct Hid {
            TransferRing ring, output;
            runtime::Handle handle;
            uint8_t endpoint = 0, output_endpoint = 0, interface_number = 0;
            uint16_t output_bytes = 0;
            uint16_t bytes = 0;
            unsigned input_page = 0, output_page = 0;
            memory::PageAllocation input_dma{}, output_dma{};
            bool active = false;
            uint64_t reports = 0;
        };

        OwnedArray<Hid> hid;
        memory::PageAllocation base_dma{}, hid_dma{}, extra_bulk_dma{};

        struct Bulk {
            TransferRing ring;
            uint8_t address = 0; // USB endpoint address, not the xHCI context index.

            unsigned index() const {
                return (address & 15) * 2 + (address >> 7);
            }
        };

        struct StorageInterface {
            Bulk bulk[2]; // OUT then IN.
            OwnedArray<Disk*> luns;
            unsigned next_lun = 0;
            storage::BulkOnly bot;
        };

        OwnedArray<StorageInterface> storage_interfaces;
        audio::Device* audio_device = nullptr;
        Iso* isochronous = nullptr;
        unsigned next_interface = 0;
        unsigned page = 0;
        uint16_t packet = 0;
    };

    OwnedArray<Device> devices;
};

uint32_t read(Controller&, unsigned);
void write(Controller&, unsigned, uint32_t);
device::ControllerControl io(Controller&);
void acknowledge(Controller&);
bool command(Controller&, Trb request, Trb& completion);
bool enumerate(Controller&);
bool prepare_audio(Controller&, Controller::Device&, const Configuration&, const uint8_t*, size_t,
                   uint16_t vendor, uint16_t product);
bool handle_iso(Controller&, Controller::Device&, const Trb&, bool& matched);
bool service_audio(Controller&);
void close_audio(Controller::Device&);
bool release_audio(Controller&, Controller::Device&);
bool unmap_dma(Controller&, unsigned first, unsigned pages);
bool prepare_storage(Controller&, Controller::Device&, const Configuration&);
bool service_storage(Controller&, bool& worked);
bool set_configuration(Controller&, Controller::Device&, uint8_t);
void close_storage(Controller::Device&);
bool prepare_hid(Controller&, Controller::Device&, const Configuration&);
bool runtime_event(Controller&, const Trb&);
// Mark disconnected root-port backing closed; never wait/submit another command here.
bool retire_disconnected_transfer(Controller&, Controller::Device&, const Trb&, const TransferRing&,
                                  unsigned endpoint);
bool retire(Controller&, Controller::Device&);
bool scan_hub(Controller&, Controller::Device&, unsigned& count);
bool retire_subtree(Controller&, unsigned port, uint32_t route, unsigned depth);
void worker(void*);
bool wait_interrupt(Controller&, uint64_t observed, uint64_t deadline);
void close_root(Controller&, unsigned port);
bool probe_device(Controller&, DeviceRoute, Speed, unsigned depth, unsigned& count,
                  uint64_t parent = 0, unsigned downstream_port = 0);
bool hub_probe(Controller&, Controller::Device&, const Configuration&, unsigned depth,
               unsigned& count);
bool report_probe(Controller&, Controller::Device&, const Configuration&);
bool control(Controller&, Controller::Device&, Setup, size_t& actual, bool* stalled = nullptr);

bool allocate_dma(Controller&, memory::PageAllocation&, unsigned first, unsigned pages);
bool release_slot_dma(Controller&, Controller::Device&);

inline uint64_t iova(unsigned page) {
    return 0x1000 + uint64_t(page) * 4096;
}

inline uint8_t* page(Controller& c, unsigned number) {
    if (number < c.device_page)
        return static_cast<uint8_t*>(c.dma.base) + number * 4096;
    auto& d = c.devices[(number - c.device_page) / slot_stride];
    const unsigned offset = number - d.page;
    if (offset < base_pages)
        return static_cast<uint8_t*>(d.base_dma.base) + offset * 4096;
    const unsigned bulk = bulk_offset(d.extra_bulk_dma.count);
    if (offset >= bulk)
        return static_cast<uint8_t*>(d.extra_bulk_dma.base) + (offset - bulk) * 4096;
    return static_cast<uint8_t*>(d.hid_dma.base) + (offset - base_pages) * 4096;
}
}

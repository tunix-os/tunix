// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi_runtime.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/pci.hpp>
#if TUNIX_ACPI_NAMESPACE
#include <kernel/acpi.hpp>
#include <kernel/device_contract.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/wait.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/debug.hpp>
#include <uacpi/kernel_api.h>
#include <new>

namespace {
using namespace kernel;

uacpi_status denied() {
    acpi::reject_hardware_access();
    return UACPI_STATUS_DENIED;
}

bool overlaps(device::Range range, uint64_t base, uint64_t bytes) {
    device::Range other;
    return !device::Range::from_size(base, bytes, other) || range.overlaps(other);
}

bool memory_allowed(device::Range range) {
    const auto& p = acpi::platform();
    if (overlaps(range, p.local_apic_address, 4096)) {
        return false;
    }
    for (size_t i = 0; i < p.io_apic_count; ++i) {
        if (overlaps(range, p.io_apics[i].address, 4096)) {
            return false;
        }
    }
    for (size_t i = 0; i < p.io.ecam_count; ++i) {
        uint64_t begin, end;
        if (!pci::ecam_bounds(p.io.ecam[i], begin, end) || range.overlaps({begin, end})) {
            return false; // PCI configuration must use its serialized transport.
        }
    }
    auto address = [](const uint8_t* bytes) {
        uint64_t value = 0;
        for (unsigned i = 0; i < 8; ++i) {
            value |= uint64_t(bytes[i]) << (8 * i);
        }
        return value;
    };
    for (size_t i = 0; i < p.io.dmar.count; ++i) {
        const auto& r = p.io.dmar.records[i];
        const auto* bytes = p.io.dmar.bytes + r.offset;
        if (r.type == 0 && overlaps(range, address(bytes + 8), 4096ull << bytes[5])) {
            return false;
        }
    }
    for (size_t i = 0; i < p.io.ivrs.count; ++i) {
        const auto& r = p.io.ivrs.records[i];
        if ((r.type == 0x10 || r.type == 0x11 || r.type == 0x40) &&
            overlaps(range, address(p.io.ivrs.bytes + r.offset + 8), 16384)) {
            return false;
        }
    }
    return true;
}

struct LiveMap {
    memory::DeviceMapping mapping{};
    void* pointer = nullptr;
    size_t bytes = 0;
    uint64_t physical = 0;
    bool registers = false;
    LiveMap* next = nullptr;
};

LiveMap* maps;
SpinLock access_lock;

// Allocate and retire nodes outside the IRQ lock. Readers hold it through a
// single bus transaction, so unlinking completes before its mapping is retired.
bool publish_mapping(LiveMap value) {
    auto* storage = memory::allocate(sizeof(LiveMap), alignof(LiveMap));
    if (!storage)
        return false;
    auto* node = new (storage) LiveMap(value);
    LockedIrq guard(access_lock);
    node->next = maps;
    maps = node;
    return true;
}

LiveMap* detach_mapping(void* pointer, size_t bytes, bool mapped) {
    LockedIrq guard(access_lock);
    for (LiveMap** link = &maps; *link; link = &(*link)->next) {
        auto* node = *link;
        if (node->pointer == pointer && node->bytes == bytes &&
            bool(node->mapping.base) == mapped) {
            *link = node->next;
            return node;
        }
    }
    return nullptr;
}

// Called with access_lock held. Pin metadata and mapping through one bus
// transaction; allocation and page-table retirement run outside this lock.
void check_mmio(void* pointer, unsigned width, bool write) {
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    for (auto* node = maps; node; node = node->next) {
        const auto& map = *node;
        const auto base = reinterpret_cast<uintptr_t>(map.pointer);
        if (!base || address < base || address - base >= map.bytes ||
            width > map.bytes - (address - base)) {
            continue;
        }
        const auto& timer = acpi::platform().pm_timer;
        const auto physical = map.physical + (address - base);
        // AML _STA commonly reads the HPET identity. Permit observation, but
        // the kernel clock driver retains exclusive ownership of writes.
        if (write && map.registers) {
            // The mapping may contain both writable and read-only firmware
            // pages. Reject the complete store before issuing a bus access,
            // including a native-width store straddling a page boundary.
            const auto first = physical & ~4095ull;
            const auto last = (physical + width - 1) & ~4095ull;
            for (auto page = first;; page += 4096) {
                memory::FirmwareMemory policy;
                if (!memory::boot_information().firmware_memory({page, page + 4096}, policy) ||
                    !policy.writable) {
                    debug::panic("acpi", "firmware write to read-only region");
                }
                if (page == last) {
                    break;
                }
            }
            const auto& p = acpi::platform();
            for (size_t i = 0; i < p.hpet_count; ++i) {
                if (overlaps({physical, physical + width}, p.hpets[i].registers.address, 4096)) {
                    debug::panic("acpi", "firmware write to kernel HPET register");
                }
            }
        }
        if (write && map.registers && timer.address && timer.space == 0 &&
            overlaps({physical, physical + width}, timer.address, 4)) {
            debug::panic("acpi", "firmware write to kernel clock register");
        }
        return;
    }
    debug::panic("acpi", "access outside live firmware register mapping");
}

struct IoHandle {
    uint16_t base;
    uint32_t bytes;
};

IoHandle decode_io(uacpi_handle handle) {
    const auto value = reinterpret_cast<uintptr_t>(handle);
    if (!(value & (1ull << 32)) || value >> 33) {
        return {};
    }
    return {uint16_t(value), uint32_t((value >> 16) & 0xffff) + 1};
}

bool io_allowed(device::Range range) {
    if (range.end > 65536) {
        return false;
    }
    // Architectural/kernel-owned resources, independent of chipset identity.
    constexpr device::Range protected_ports[]{
        {0, 0x10},    {0x20, 0x22}, {0x40, 0x44}, {0x60, 0x61},   {0x64, 0x65},
        {0x70, 0x72}, {0xa0, 0xa2}, {0xc0, 0xe0}, {0x3f8, 0x400}, {0xcf8, 0xd00}};
    for (auto reserved : protected_ports) {
        if (range.overlaps(reserved)) {
            return false;
        }
    }
    return true;
}

bool io_access(const IoHandle* handle, size_t offset, unsigned width, bool write) {
    if (!handle || offset >= handle->bytes || width > handle->bytes - offset) {
        return false;
    }
    // i8042 INB 0x64 samples status without consuming a queued byte. Some
    // firmware reads it between chipset routing writes in _PIC. OUTB at the
    // same port issues a command, and INB 0x60 drains the driver's input.
    if (!write && width == 1 && handle->base + offset == 0x64)
        return true;
    if (!io_allowed({handle->base + offset, handle->base + offset + width})) {
        return false;
    }
    const auto& timer = acpi::platform().pm_timer;
    return !write || timer.space != 1 || !timer.address ||
           !overlaps({handle->base + offset, handle->base + offset + width}, timer.address, 4);
}

// One firmware PCI transaction or one ownership change at a time. The
// ledger and MMIO/CF8 locks nest inside this gate and never acquire it.
SpinLock pci_access_lock;

uint16_t requester_id(pci::Address address) {
    return (uint16_t(address.bus) << 8) | (address.device << 3) | address.function;
}

struct PciHandle {
    pci::Address address;
    memory::DeviceMapping mapping;
    uint16_t bytes;
};

bool pci_access(PciHandle* handle, size_t offset, unsigned width, bool write) {
    if (!handle || offset > UINT16_MAX || (write && offset < 0x40) ||
        !pci::valid_access(handle->address, uint16_t(offset), width, handle->bytes))
        return false;
    const uint64_t requester = requester_id(handle->address);
    return device::owns_resource({device::SpaceKind::configuration, handle->address.segment},
                                 {requester, requester + 1}, 0);
}
}

namespace kernel::acpi {
bool handoff_pci_configuration(pci::Address address, uint64_t owner, bool& from_firmware) {
    from_firmware = false;
    if (!pci::valid_access(address, 0, 4, 4096))
        return false;

    return device::take_firmware_configuration(address.segment, requester_id(address), owner,
                                               from_firmware, pci_access_lock);
}

bool track_firmware_view(void* pointer, uint64_t physical, size_t bytes) {
    device::Range range;
    if (!device::Range::from_size(physical, bytes, range) ||
        !device::reserve_ownership({device::SpaceKind::memory, 0}, range, 0)) {
        return false;
    }
    return publish_mapping({{}, pointer, bytes, physical, false});
}

void untrack_firmware_view(void* pointer, size_t bytes) {
    auto* node = detach_mapping(pointer, bytes, false);
    if (!node)
        debug::panic("acpi", "unmatched live firmware view release");
    memory::deallocate(node);
}
}

extern "C" {
void* tunix_acpi_map_registers(uacpi_phys_addr address, uacpi_size bytes) {
    // Preserve the first failing admission stage in the boot transcript. AML
    // otherwise reports only "failed to map memory", hiding policy failures
    // behind subsequent missing-object and table-load errors.
    auto reject = [&](const char* reason) -> void* {
        KLOG(error, "acpi", "register map rejected address=%x bytes=%u reason=%s",
             uint64_t(address), uint64_t(bytes), reason);
        denied();
        return UACPI_MAP_FAILED;
    };
    device::Range range;
    if (!TUNIX_ACPI_HARDWARE || !bytes || bytes > SIZE_MAX - (address & 4095) - 4095 ||
        !device::Range::from_size(address, bytes, range)) {
        return reject("profile-or-range");
    }
    if (!memory_allowed(range)) {
        return reject("protected-hardware");
    }
    if (!device::reserve_ownership({device::SpaceKind::memory, 0}, range, 0)) {
        return reject("ownership");
    }
    void* pointer = UACPI_MAP_FAILED;
    const size_t offset = address & 4095;
    auto mapping = memory::map_firmware({address - offset}, (offset + bytes + 4095) / 4096,
                                        memory::FirmwareAccess::preserve_permissions);
    if (mapping.base) {
        auto* view = static_cast<uint8_t*>(mapping.base) + offset;
        if (publish_mapping({mapping, view, bytes, address, true}))
            pointer = view;
        if (pointer == UACPI_MAP_FAILED && !memory::unmap_device(mapping)) {
            debug::panic("acpi", "register mapping rollback failed");
        }
    }
    if (pointer == UACPI_MAP_FAILED) {
        // Inspect immutable boot policy after the mapper has released its VM
        // locks. Never print from inside a page-table transaction just to
        // diagnose a failed mapping.
        if (!mapping.base) {
            const size_t pages = (offset + bytes + 4095) / 4096;
            for (size_t i = 0; i < pages; ++i) {
                const uint64_t page = address - offset + i * 4096;
                memory::FirmwareMemory policy;
                const bool valid =
                    page <= UINT64_MAX - 4096 &&
                    memory::boot_information().firmware_memory({page, page + 4096}, policy);
                if (!valid) {
                    KLOG(error, "acpi", "firmware page=%x admitted=%u writable=%u WB=%u NVS=%u",
                         page, uint64_t(valid), uint64_t(policy.writable),
                         uint64_t(policy.write_back), uint64_t(policy.nvs));
                    return reject("firmware-page-policy");
                }
            }
        }
        return reject(mapping.base ? "mapping-record-allocation" : "virtual-mapping");
    }
    return pointer;
}

void tunix_acpi_unmap_registers(void* pointer, uacpi_size bytes) {
    auto* node = detach_mapping(pointer, bytes, true);
    if (!node || !memory::unmap_device(node->mapping))
        debug::panic("acpi", "unmatched or failed register mapping release");
    memory::deallocate(node);
}

uacpi_status uacpi_kernel_io_map(uacpi_io_addr address, uacpi_size bytes, uacpi_handle* out) {
    device::Range range;
    if (!TUNIX_ACPI_HARDWARE || !out || !device::Range::from_size(address, bytes, range) ||
        range.end > 65536 || !device::reserve_ownership({device::SpaceKind::io, 0}, range, 0)) {
        return denied();
    }
    // Fixed-register mappings can occur under uACPI's register spinlock.
    // x86 ports need no VA or allocation: encode the checked extent directly.
    *out = reinterpret_cast<void*>((1ull << 32) | ((bytes - 1) << 16) | address);
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle) {}

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address a, uacpi_handle* out) {
    const pci::Address address{a.segment, a.bus, a.device, a.function};
    if (!TUNIX_ACPI_HARDWARE || !out || !pci::valid_access(address, 0, 4, 4096) ||
        !pci::configuration_routes_valid()) {
        return denied();
    }
    const uint64_t requester = requester_id(address);
    if (!device::reserve_ownership({device::SpaceKind::configuration, a.segment},
                                   {requester, requester + 1}, 0)) {
        return denied();
    }
    const auto& io = acpi::platform().io;
    memory::DeviceMapping mapping;
    uint16_t bytes;
    if (const auto* e = pci::ecam_for_bus(io.ecam, io.ecam_count, a.segment, a.bus)) {
        uint64_t physical;
        if (!pci::ecam_address(*e, address, 0, 4, physical)) {
            return denied();
        }
        mapping = memory::map_device({physical}, 1);
        if (!mapping.base) {
            return UACPI_STATUS_MAPPING_FAILED;
        }
        if (!publish_mapping({mapping, mapping.base, 4096, physical, false})) {
            if (!memory::unmap_device(mapping)) {
                debug::panic("acpi", "PCI mapping publication rollback failed");
            }
            return UACPI_STATUS_OUT_OF_MEMORY;
        }
        bytes = 4096;
    } else if (!io.mcfg.length && !a.segment && pci::legacy_available()) {
        bytes = 256;
    } else {
        return denied();
    }
    auto* handle = static_cast<PciHandle*>(uacpi_kernel_alloc(sizeof(PciHandle)));
    if (!handle) {
        if (mapping.base) {
            tunix_acpi_unmap_registers(mapping.base, 4096);
        }
        return UACPI_STATUS_OUT_OF_MEMORY;
    }
    *handle = {address, mapping, bytes};
    *out = handle;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle pointer) {
    auto& handle = *static_cast<PciHandle*>(pointer);
    if (handle.mapping.base) {
        tunix_acpi_unmap_registers(handle.mapping.base, 4096);
    }
    uacpi_kernel_free(pointer);
}

// Native callbacks operate only on previously mapped, pinned registers. Each
// access is exactly one instruction, including unaligned x86 memory accesses;
// no allocation, sleeping locks, scheduler calls or split byte transactions.
#define MMIO(bits, suffix, reg)                                                                    \
    uacpi_u##bits uacpi_kernel_mmio_read##bits(void* address) {                                    \
        LockedIrq guard(access_lock);                                                              \
        check_mmio(address, bits / 8, false);                                                      \
        uacpi_u##bits value;                                                                       \
        asm volatile("mov" suffix " (%1),%" reg "0" : "=r"(value) : "r"(address) : "memory");      \
        return value;                                                                              \
    }                                                                                              \
    void uacpi_kernel_mmio_write##bits(void* address, uacpi_u##bits value) {                       \
        LockedIrq guard(access_lock);                                                              \
        check_mmio(address, bits / 8, true);                                                       \
        asm volatile("mov" suffix " %" reg "0,(%1)" : : "r"(value), "r"(address) : "memory");      \
    }
MMIO(8, "b", "b")
MMIO(16, "w", "w")
MMIO(32, "l", "k")
MMIO(64, "q", "q")
#undef MMIO

#define IO(bits, suffix)                                                                           \
    uacpi_status uacpi_kernel_io_read##bits(uacpi_handle pointer, uacpi_size offset,               \
                                            uacpi_u##bits* value) {                                \
        const auto extent = decode_io(pointer);                                                    \
        const auto* handle = &extent;                                                              \
        if (!value || !io_access(handle, offset, bits / 8, false)) {                               \
            return denied();                                                                       \
        }                                                                                          \
        const uint16_t port = handle->base + offset;                                               \
        asm volatile("in" suffix " %1,%0" : "=a"(*value) : "Nd"(port) : "memory");                 \
        return UACPI_STATUS_OK;                                                                    \
    }                                                                                              \
    uacpi_status uacpi_kernel_io_write##bits(uacpi_handle pointer, uacpi_size offset,              \
                                             uacpi_u##bits value) {                                \
        const auto extent = decode_io(pointer);                                                    \
        const auto* handle = &extent;                                                              \
        if (!io_access(handle, offset, bits / 8, true)) {                                          \
            return denied();                                                                       \
        }                                                                                          \
        const uint16_t port = handle->base + offset;                                               \
        asm volatile("out" suffix " %0,%1" : : "a"(value), "Nd"(port) : "memory");                 \
        return UACPI_STATUS_OK;                                                                    \
    }                                                                                              \
    uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle pointer, uacpi_size offset,              \
                                             uacpi_u##bits* value) {                               \
        auto* handle = static_cast<PciHandle*>(pointer);                                           \
        LockedIrq guard(pci_access_lock);                                                          \
        if (!value || !pci_access(handle, offset, bits / 8, false)) {                              \
            return denied();                                                                       \
        }                                                                                          \
        if (handle->mapping.base) {                                                                \
            *value = uacpi_kernel_mmio_read##bits(static_cast<uint8_t*>(handle->mapping.base) +    \
                                                  offset);                                         \
        } else {                                                                                   \
            uint32_t result;                                                                       \
            if (!pci::legacy_read(nullptr, handle->address, offset, bits / 8, result)) {           \
                return denied();                                                                   \
            }                                                                                      \
            *value = result;                                                                       \
        }                                                                                          \
        return UACPI_STATUS_OK;                                                                    \
    }                                                                                              \
    uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle pointer, uacpi_size offset,             \
                                              uacpi_u##bits value) {                               \
        auto* handle = static_cast<PciHandle*>(pointer);                                           \
        LockedIrq guard(pci_access_lock);                                                          \
        if (!pci_access(handle, offset, bits / 8, true)) {                                         \
            return denied();                                                                       \
        }                                                                                          \
        if (handle->mapping.base) {                                                                \
            uacpi_kernel_mmio_write##bits(static_cast<uint8_t*>(handle->mapping.base) + offset,    \
                                          value);                                                  \
        } else if (!pci::legacy_firmware_write(handle->address, offset, bits / 8, value)) {        \
            return denied();                                                                       \
        }                                                                                          \
        return UACPI_STATUS_OK;                                                                    \
    }
IO(8, "b")
IO(16, "w")
IO(32, "l")
#undef IO
}
#else
bool kernel::acpi::handoff_pci_configuration(pci::Address address, uint64_t owner,
                                             bool& from_firmware) {
    from_firmware = false;
    if (!pci::valid_access(address, 0, 4, 4096))
        return false;
    const uint64_t requester =
        (uint16_t(address.bus) << 8) | (address.device << 3) | address.function;
    return owner && device::reserve_ownership({device::SpaceKind::configuration, address.segment},
                                              {requester, requester + 1}, owner);
}
#endif

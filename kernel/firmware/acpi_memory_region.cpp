// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi.hpp>
#include <kernel/acpi_runtime.hpp>
#include <kernel/pci.hpp>
#if TUNIX_ACPI_NAMESPACE
#include <uacpi/kernel_api.h>
#include <new>

namespace {
using namespace kernel;

// uACPI pins a region context through each callback and detaches it only after
// accesses finish. Never publish a bare ECAM pointer to its SystemMemory path.
struct Region {
    uacpi_region_handler fallback;
    void* backend;
    uint64_t base, bytes;
    uint16_t offset;
    bool pci;
    uacpi_namespace_node* node;
};

uacpi_status reject() {
    acpi::reject_hardware_access();
    return UACPI_STATUS_DENIED;
}

// Open one actual hardware extent. ECAM transactions must remain inside one
// function and ordinary mappings retain the firmware/ownership checks.
uacpi_status open_extent(Region& r) {
    const auto& io = acpi::platform().io;
    pci::Address address;
    const auto kind =
        pci::decode_ecam_region(io.ecam, io.ecam_count, r.base, r.bytes, address, r.offset);
    if (kind == pci::EcamRegion::invalid)
        return reject();
    r.pci = kind == pci::EcamRegion::configuration;
    if (r.pci)
        return uacpi_kernel_pci_device_open(
            {address.segment, address.bus, address.device, address.function}, &r.backend);
    uacpi_region_attach_data data{};
    data.region_node = r.node;
    data.generic_info.base = r.base;
    data.generic_info.length = r.bytes;
    const auto status = r.fallback(UACPI_REGION_OP_ATTACH, &data);
    r.backend = data.out_region_context;
    return status;
}

uacpi_status close_extent(Region& r) {
    if (r.pci) {
        uacpi_kernel_pci_device_close(r.backend);
        return UACPI_STATUS_OK;
    }
    uacpi_region_detach_data data{};
    data.region_node = r.node;
    data.region_context = r.backend;
    return r.fallback(UACPI_REGION_OP_DETACH, &data);
}

uacpi_status transfer(Region* region, uacpi_region_op op, uacpi_region_rw_data& data) {
    if (!region->pci) {
        auto delegated = data;
        delegated.handler_context = nullptr;
        delegated.region_context = region->backend;
        const auto status = region->fallback(op, &delegated);
        if (status == UACPI_STATUS_OK && op == UACPI_REGION_OP_READ) {
            data.value = delegated.value;
        }
        return status;
    }
    const auto offset = region->offset + (data.address - region->base);
    // PCI callbacks validate alignment, function bounds, ownership and writes
    // to the protected header. Reject unsupported widths before any bus access;
    // a 64-bit AML field must not silently become two independent transactions.
#define ACCESS(bits)                                                                               \
    case bits / 8: {                                                                               \
        if (op == UACPI_REGION_OP_WRITE)                                                           \
            return uacpi_kernel_pci_write##bits(region->backend, offset, data.value);              \
        uacpi_u##bits value;                                                                       \
        const auto status = uacpi_kernel_pci_read##bits(region->backend, offset, &value);          \
        if (status == UACPI_STATUS_OK)                                                             \
            data.value = value;                                                                    \
        return status;                                                                             \
    }
    switch (data.byte_width) {
        ACCESS(8)
        ACCESS(16)
        ACCESS(32)
    default:
        return reject();
    }
#undef ACCESS
}
}

extern "C" uacpi_status tunix_acpi_memory_region(uacpi_region_op op, uacpi_handle opaque) {
    if (op == UACPI_REGION_OP_ATTACH) {
        auto& data = *static_cast<uacpi_region_attach_data*>(opaque);
        const auto base = data.generic_info.base, bytes = data.generic_info.length;
        if (!data.handler_context || !bytes || bytes > UINT64_MAX - base)
            return reject();
        const auto fallback = *static_cast<uacpi_region_handler*>(data.handler_context);
        if (!fallback)
            return reject();
        auto* mem = uacpi_kernel_alloc(sizeof(Region));
        if (!mem)
            return UACPI_STATUS_OUT_OF_MEMORY;
        auto* r = new (mem) Region{fallback, nullptr, base, bytes, 0, false, data.region_node};
        if (bytes <= 4096) {
            const auto status = open_extent(*r);
            if (status != UACPI_STATUS_OK) {
                uacpi_kernel_free(r);
                return status;
            }
        }
        data.out_region_context = r;
        return UACPI_STATUS_OK;
    }
    if (op == UACPI_REGION_OP_DETACH) {
        auto* r =
            static_cast<Region*>(static_cast<uacpi_region_detach_data*>(opaque)->region_context);
        if (!r)
            return reject();
        if (r->bytes <= 4096) {
            const auto status = close_extent(*r);
            if (status != UACPI_STATUS_OK)
                return status;
        }
        uacpi_kernel_free(r);
        return UACPI_STATUS_OK;
    }
    if (op != UACPI_REGION_OP_READ && op != UACPI_REGION_OP_WRITE)
        return UACPI_STATUS_INVALID_ARGUMENT;
    auto& data = *static_cast<uacpi_region_rw_data*>(opaque);
    auto* r = static_cast<Region*>(data.region_context);
    const auto width = data.byte_width;
    if (!r || (width != 1 && width != 2 && width != 4 && width != 8) || data.address < r->base ||
        data.address - r->base >= r->bytes || width > r->bytes - (data.address - r->base))
        return reject();
    if (r->bytes <= 4096)
        return transfer(r, op, data);

    // Large AML declarations may cover unrelated chipset registers or entire
    // ECAM buses. Borrow only the addressed field for this synchronous access.
    Region field{r->fallback, nullptr, data.address, width, 0, false, r->node};
    const auto opened = open_extent(field);
    if (opened != UACPI_STATUS_OK)
        return opened;
    const auto result = transfer(&field, op, data);
    const auto closed = close_extent(field);
    return closed == UACPI_STATUS_OK ? result : closed;
}
#endif

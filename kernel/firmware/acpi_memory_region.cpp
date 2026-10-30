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
};

uacpi_status reject() {
    acpi::reject_hardware_access();
    return UACPI_STATUS_DENIED;
}
}

extern "C" uacpi_status tunix_acpi_memory_region(uacpi_region_op op, uacpi_handle opaque) {
    if (op == UACPI_REGION_OP_ATTACH) {
        auto& data = *static_cast<uacpi_region_attach_data*>(opaque);
        if (!data.handler_context) {
            return reject();
        }
        const auto fallback = *static_cast<uacpi_region_handler*>(data.handler_context);
        const auto& io = acpi::platform().io;
        pci::Address address;
        uint16_t offset;
        const auto kind = pci::decode_ecam_region(io.ecam, io.ecam_count, data.generic_info.base,
                                                  data.generic_info.length, address, offset);
        if (!fallback || kind == pci::EcamRegion::invalid) {
            return reject();
        }
        auto* region = static_cast<Region*>(uacpi_kernel_alloc(sizeof(Region)));
        if (!region) {
            return UACPI_STATUS_OUT_OF_MEMORY;
        }
        new (region) Region{fallback,
                            nullptr,
                            data.generic_info.base,
                            data.generic_info.length,
                            offset,
                            kind == pci::EcamRegion::configuration};
        uacpi_status status;
        if (region->pci) {
            status = uacpi_kernel_pci_device_open(
                {address.segment, address.bus, address.device, address.function}, &region->backend);
        } else {
            auto delegated = data;
            delegated.handler_context = nullptr;
            delegated.out_region_context = nullptr;
            status = fallback(op, &delegated);
            region->backend = delegated.out_region_context;
        }
        if (status != UACPI_STATUS_OK) {
            uacpi_kernel_free(region);
            return status;
        }
        data.out_region_context = region;
        return UACPI_STATUS_OK;
    }
    if (op == UACPI_REGION_OP_DETACH) {
        auto& data = *static_cast<uacpi_region_detach_data*>(opaque);
        auto* region = static_cast<Region*>(data.region_context);
        if (!region) {
            return reject();
        }
        if (region->pci) {
            uacpi_kernel_pci_device_close(region->backend);
        } else {
            auto delegated = data;
            delegated.handler_context = nullptr;
            delegated.region_context = region->backend;
            const auto status = region->fallback(op, &delegated);
            if (status != UACPI_STATUS_OK) {
                return status; // Retain context if the backend did not detach.
            }
        }
        uacpi_kernel_free(region);
        return UACPI_STATUS_OK;
    }
    if (op != UACPI_REGION_OP_READ && op != UACPI_REGION_OP_WRITE) {
        return UACPI_STATUS_INVALID_ARGUMENT;
    }
    auto& data = *static_cast<uacpi_region_rw_data*>(opaque);
    auto* region = static_cast<Region*>(data.region_context);
    if (!region || data.address < region->base || data.address - region->base >= region->bytes ||
        !data.byte_width || data.byte_width > region->bytes - (data.address - region->base)) {
        return reject();
    }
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
#endif

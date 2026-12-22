// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi.hpp>
#include <kernel/pci.hpp>
#include <uacpi/kernel_api.h>
#include <cassert>
#include <cstdlib>
#include <cstdio>

extern "C" uacpi_status tunix_acpi_memory_region(uacpi_region_op, uacpi_handle);
using namespace kernel;
static acpi::Platform platform_data;
static size_t allocations, opens, closes, accesses, rejects, delegated;
static bool fail_alloc, fail_open, fail_fallback;
static pci::Address opened;
static uint16_t last_offset;
static unsigned last_width;
static uint64_t mapped_base, mapped_size;

namespace kernel::acpi {
const Platform& platform() {
    return platform_data;
}

void reject_hardware_access() {
    ++rejects;
}
}

extern "C" {
void* uacpi_kernel_alloc(uacpi_size n) {
    if (fail_alloc)
        return nullptr;
    void* p = std::malloc(n);
    if (p)
        ++allocations;
    return p;
}

void uacpi_kernel_free(void* p) {
    if (p) {
        --allocations;
        std::free(p);
    }
}

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address a, uacpi_handle* out) {
    if (fail_open)
        return UACPI_STATUS_DENIED;
    opened = {a.segment, a.bus, a.device, a.function};
    ++opens;
    *out = &opened;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle p) {
    assert(p == &opened);
    ++closes;
}

#define PCI(bits)                                                                                  \
    uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle p, uacpi_size off, uacpi_u##bits* v) {   \
        assert(p == &opened);                                                                      \
        if (!pci::valid_access(opened, off, bits / 8, 4096))                                       \
            return UACPI_STATUS_DENIED;                                                            \
        ++accesses;                                                                                \
        last_offset = off;                                                                         \
        last_width = bits / 8;                                                                     \
        *v = 0x42;                                                                                 \
        return UACPI_STATUS_OK;                                                                    \
    }                                                                                              \
    uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle p, uacpi_size off, uacpi_u##bits) {     \
        assert(p == &opened);                                                                      \
        if (off < 0x40 || !pci::valid_access(opened, off, bits / 8, 4096))                         \
            return UACPI_STATUS_DENIED;                                                            \
        ++accesses;                                                                                \
        last_offset = off;                                                                         \
        last_width = bits / 8;                                                                     \
        return UACPI_STATUS_OK;                                                                    \
    }
PCI(8)
PCI(16)
PCI(32)
#undef PCI
}

static uacpi_status fallback(uacpi_region_op op, void* opaque) {
    ++delegated;
    if (op == UACPI_REGION_OP_ATTACH) {
        auto& d = *static_cast<uacpi_region_attach_data*>(opaque);
        assert(!d.handler_context);
        mapped_base = d.generic_info.base;
        mapped_size = d.generic_info.length;
        if (fail_fallback)
            return UACPI_STATUS_MAPPING_FAILED;
        d.out_region_context = &delegated;
    } else if (op == UACPI_REGION_OP_DETACH) {
        auto& d = *static_cast<uacpi_region_detach_data*>(opaque);
        assert(!d.handler_context && d.region_context == &delegated);
    } else {
        auto& d = *static_cast<uacpi_region_rw_data*>(opaque);
        assert(!d.handler_context && d.region_context == &delegated);
        d.value = 0xabcdef;
    }
    return UACPI_STATUS_OK;
}

static uacpi_region_handler original = fallback;

static uacpi_region_attach_data attach_data(uint64_t base, uint64_t bytes) {
    uacpi_region_attach_data d{};
    d.handler_context = &original;
    d.generic_info.base = base;
    d.generic_info.length = bytes;
    return d;
}

static void detach(void* p) {
    uacpi_region_detach_data d{};
    d.region_context = p;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_DETACH, &d) == UACPI_STATUS_OK);
}

int main() {
    auto& io = platform_data.io;
    io.ecam = static_cast<acpi::Ecam*>(memory::allocate_zeroed(2, sizeof(acpi::Ecam)));
    assert(io.ecam);
    io.ecam_count = 1;
    io.ecam[0] = {0xc0000000, 0, 0, 255};
    pci::Address a;
    uint16_t off;
    using E = pci::EcamRegion;
    assert(pci::decode_ecam_region(io.ecam, 1, 0xc00e2000, 32, a, off) == E::configuration);
    assert((a == pci::Address{0, 0, 28, 2}) && off == 0);
    assert(pci::decode_ecam_region(io.ecam, 1, 0xc00a3044, 4, a, off) == E::configuration);
    assert((a == pci::Address{0, 0, 20, 3}) && off == 0x44);
    assert(pci::decode_ecam_region(io.ecam, 1, 0xc00a3fff, 2, a, off) == E::invalid);
    assert(pci::decode_ecam_region(io.ecam, 1, 0xbfffffff, 2, a, off) == E::invalid);
    assert(pci::decode_ecam_region(io.ecam, 1, UINT64_MAX, 2, a, off) == E::invalid);
    assert(pci::decode_ecam_region(io.ecam, 1, 0x70000000, 0, a, off) == E::invalid);
    io.ecam[1] = io.ecam[0];
    io.ecam[1].segment = 2;
    assert(pci::decode_ecam_region(io.ecam, 2, 0xc00a3000, 256, a, off) == E::invalid);
    io.ecam[0] = {0x100000000, 7, 32, 63};
    assert(pci::decode_ecam_region(io.ecam, 1, 0x10201b044, 4, a, off) == E::configuration);
    assert((a == pci::Address{7, 32, 3, 3}) && off == 0x44);
    assert(pci::decode_ecam_region(io.ecam, 1, 0x101ffffff, 2, a, off) == E::invalid);
    io.ecam[0] = {0xc0000000, 0, 0, 255};

    auto d = attach_data(0xc00a3000, 256);
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_ATTACH, &d) == UACPI_STATUS_OK);
    assert(opens == 1 && delegated == 0 && allocations == 1);
    uacpi_region_rw_data rw{};
    rw.region_context = d.out_region_context;
    rw.address = 0xc00a3000;
    rw.byte_width = 2;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_READ, &rw) == UACPI_STATUS_OK);
    assert(rw.value == 0x42 && last_offset == 0 && last_width == 2);
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_WRITE, &rw) == UACPI_STATUS_DENIED);
    rw.address += 0x44;
    rw.byte_width = 4;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_WRITE, &rw) == UACPI_STATUS_OK);
    const auto before = accesses;
    rw.byte_width = 8;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_READ, &rw) == UACPI_STATUS_DENIED);
    rw.byte_width = 4;
    rw.address++;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_READ, &rw) == UACPI_STATUS_DENIED);
    rw.address = 0xc00a30ff;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_READ, &rw) == UACPI_STATUS_DENIED);
    assert(accesses == before);
    detach(d.out_region_context);
    assert(closes == opens && allocations == 0);

    fail_open = true;
    d = attach_data(0xc00a3000, 256);
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_ATTACH, &d) == UACPI_STATUS_DENIED);
    fail_open = false;
    assert(!allocations && !d.out_region_context);
    fail_alloc = true;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_ATTACH, &d) == UACPI_STATUS_OUT_OF_MEMORY);
    fail_alloc = false;
    d = attach_data(0x70000000, 4096);
    fail_fallback = true;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_ATTACH, &d) == UACPI_STATUS_MAPPING_FAILED);
    fail_fallback = false;
    assert(!allocations);
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_ATTACH, &d) == UACPI_STATUS_OK);
    rw.region_context = d.out_region_context;
    rw.address = 0x70000000;
    rw.byte_width = 8;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_READ, &rw) == UACPI_STATUS_OK &&
           rw.value == 0xabcdef);
    detach(d.out_region_context);
    assert(!allocations && closes == opens);
    // Gigabyte F34 reads just SMIB inside an eight-MiB chipset aperture.
    const auto previous = delegated;
    d = attach_data(0xfed80000, 8 << 20);
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_ATTACH, &d) == UACPI_STATUS_OK);
    assert(delegated == previous);
    rw.region_context = d.out_region_context;
    rw.address = 0xfed8036a;
    rw.byte_width = 1;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_READ, &rw) == UACPI_STATUS_OK);
    assert(mapped_base == rw.address && mapped_size == 1 && delegated == previous + 3);
    fail_fallback = true;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_READ, &rw) == UACPI_STATUS_MAPPING_FAILED);
    fail_fallback = false;
    detach(d.out_region_context);
    assert(delegated == previous + 4 && !allocations);

    // A sparse configuration declaration still uses checked PCI transactions.
    d = attach_data(0xc0000000, 16 << 20);
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_ATTACH, &d) == UACPI_STATUS_OK);
    rw.region_context = d.out_region_context;
    rw.address = 0xc00a3078;
    rw.byte_width = 4;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_READ, &rw) == UACPI_STATUS_OK);
    assert((opened == pci::Address{0, 0, 20, 3}) && last_offset == 0x78 && last_width == 4);
    rw.address = 0xc00a3004;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_WRITE, &rw) == UACPI_STATUS_DENIED);
    rw.address = 0xc00a3fff;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_READ, &rw) == UACPI_STATUS_DENIED);
    rw.address = 0xc1000000;
    assert(tunix_acpi_memory_region(UACPI_REGION_OP_READ, &rw) == UACPI_STATUS_DENIED);
    detach(d.out_region_context);
    assert(!allocations && closes == opens);
    std::puts("ACPI SystemMemory delegation, ECAM routing, access refusal and lifetime passed");
}

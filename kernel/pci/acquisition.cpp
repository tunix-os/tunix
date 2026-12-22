// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_acquisition.hpp>

namespace kernel::pci {
namespace {
OwnedArray<const DeviceAcquisition*> retained;
size_t retained_count;

bool same(const Bar& a, const Bar& b) {
    return a.index == b.index && a.range.begin == b.range.begin && a.range.end == b.range.end &&
           a.io == b.io && a.wide == b.wide && a.prefetch == b.prefetch;
}

bool validate(const Function& f, const Bar* extents, size_t count) {
    if (count > 6)
        return false;
    unsigned covered = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& b = extents[i];
        const auto bytes = b.range.end - b.range.begin;
        if (b.index >= 6 || (b.wide && (b.io || b.index == 5)) || b.range.begin >= b.range.end ||
            !b.range.begin || (bytes & (bytes - 1)) || (b.range.begin & (bytes - 1)))
            return false;
        const unsigned mask = (b.wide ? 3u : 1u) << b.index;
        if (covered & mask)
            return false;
        covered |= mask;
        const uint32_t raw = f.bars[b.index];
        uint64_t base = raw & (b.io ? ~3u : ~15u);
        if (b.wide)
            base |= uint64_t(f.bars[b.index + 1]) << 32;
        if (base != b.range.begin || bool(raw & 1) != b.io ||
            (b.io && (b.prefetch || b.range.end > 65536)) ||
            (!b.io && (((raw >> 1) & 3) != (b.wide ? 2u : 0u) || bool(raw & 8) != b.prefetch ||
                       (!b.wide && b.range.end > (1ull << 32)))))
            return false;
    }
    for (size_t i = 0; i < 6; ++i)
        if (f.bars[i] && !(covered & (1u << i)))
            return false;
    return true;
}
}

bool acquire_device(const Catalog& catalog, const Inventory& inventory, uint64_t epoch,
                    uint64_t record, uint64_t owner, ConfigWriter io, AcquisitionProvider provider,
                    AcquisitionClaims claims, DeviceAcquisition& result) {
    const auto* entry = catalog.lookup(epoch, record);
    if (result.state != AcquisitionState::empty || !entry || record > inventory.count ||
        owner <= 1 || !io.config.read || !io.write || !provider.describe || !provider.quiesce ||
        !claims.configuration || !claims.resource)
        return false;
    const size_t index = record - 1;
    const auto& f = inventory.functions[index];
    if (!(entry->address == f.address) || (f.header & 0x7f) || f.ambiguous_capabilities ||
        (entry->obligations & (incomplete_inventory | unsupported_extension)))
        return false;
    result.epoch = epoch;
    result.record = record;
    result.owner = owner;
    // Reservation failure may itself have retained a partial external claim.
    result.state = AcquisitionState::retained;
    if (!claims.configuration(claims.context, index, owner))
        return false;
    result.state = AcquisitionState::claimed;
    const auto fail = [&]() {
        result.state = AcquisitionState::retained;
        return false;
    };
    uint32_t identity;
    if (!io.config.read(io.config.context, f.address, 0, 4, identity) ||
        identity != (uint32_t(f.device_id) << 16 | f.vendor) ||
        !provider.describe(provider.context, f, result.extents, result.count) ||
        !validate(f, result.extents, result.count))
        return fail();
    for (unsigned i = 0; i < 6; ++i) {
        uint32_t value;
        if (!io.config.read(io.config.context, f.address, 0x10 + i * 4, 4, value) ||
            value != f.bars[i])
            return fail();
    }
    for (size_t i = 0; i < result.count; ++i)
        if (!claims.resource(claims.context, index, result.extents[i], owner, result.claims[i]))
            return fail();
    result.state = AcquisitionState::quiescing;
    result.hardware_published = true; // Includes an uncertain provider callback.
    if (!provider.quiesce(provider.context, io, f))
        return fail();
    uint32_t command, observed;
    if (!io.config.read(io.config.context, f.address, 4, 2, command) ||
        ((command & 4) && !io.write(io.config.context, f.address, 4, 2, command & ~4u)) ||
        !io.config.read(io.config.context, f.address, 4, 2, observed) ||
        observed != (command & ~4u))
        return fail();
    result.state = AcquisitionState::probing;
    if (probe_quiescent(io, f.address, result.probe) != ProbeError::none ||
        result.probe.count != result.count)
        return fail();
    for (size_t i = 0; i < result.count; ++i) {
        bool found = false;
        for (size_t j = 0; j < result.count; ++j)
            found |= same(result.extents[i], result.probe.bars[j]);
        if (!found)
            return fail();
    }
    if (!restore_decoding(io, result.probe))
        return fail();
    result.state = AcquisitionState::acquired;
    return true;
}

bool retain_acquisition(const Catalog& catalog, const DeviceAcquisition& owned) {
    if (owned.state != AcquisitionState::acquired || !owned.owner || !owned.epoch ||
        owned.epoch != catalog.epoch || !owned.record || owned.record > catalog.count ||
        (retained_count && retained[retained_count - 1]->record >= owned.record) ||
        !retained.ensure(retained_count + 1))
        return false;
    retained[retained_count++] = &owned;
    return true;
}

const DeviceAcquisition* retained_acquisition(uint64_t epoch, uint64_t record) {
    size_t first = 0, end = retained_count;
    while (first < end) {
        const size_t mid = first + (end - first) / 2;
        const auto* entry = retained[mid];
        if (entry->record == record)
            return entry->epoch == epoch ? entry : nullptr;
        if (entry->record < record)
            first = mid + 1;
        else
            end = mid;
    }
    return nullptr;
}

}

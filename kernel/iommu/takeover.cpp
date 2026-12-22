// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/iommu_takeover.hpp>

namespace kernel::iommu {
bool TakeoverPlan::prepare(const acpi::IoFirmware& firmware, const pci::Discovery& discovery,
                           const pci::Catalog& catalog, pci::Config config) {
    return prepare_impl(firmware, discovery, catalog, config);
}

bool TakeoverPlan::prepare_physical(const acpi::IoFirmware& firmware,
                                    const pci::Discovery& discovery, const pci::Catalog& catalog,
                                    pci::Config config, PhysicalTakeoverPolicy policy) {
    if (attempted_ || !policy.review)
        return false;
    physical_ = policy;
    return prepare_impl(firmware, discovery, catalog, config);
}

bool TakeoverPlan::prepare_impl(const acpi::IoFirmware& firmware, const pci::Discovery& discovery,
                                const pci::Catalog& catalog, pci::Config config) {
    if (attempted_)
        return false;
    attempted_ = true;
    const auto& inventory = discovery.inventory;
    if (discovery.state != pci::DiscoveryState::complete || !catalog.epoch || !config.read ||
        !inventory.count || inventory.count > inventory.functions.size ||
        catalog.count > catalog.records.size || inventory.count != catalog.count ||
        !catalog.groups || catalog.groups > catalog.count)
        return false;
    // Every selected unit has a routing record and at least one PCI member.
    // One IVHD may have several firmware formats for the same remapper.
    size_t unit_records = 0, reservations = 0;
    for (size_t i = 0; i < firmware.dmar.count; ++i) {
        unit_records += firmware.dmar.records[i].type == 0;
        reservations += firmware.dmar.records[i].type == 1;
    }
    for (size_t i = 0; i < firmware.ivrs.count; ++i) {
        const auto type = firmware.ivrs.records[i].type;
        unit_records += type == 0x10 || type == 0x11 || type == 0x40;
    }
    const auto possible = unit_records < inventory.count ? unit_records : inventory.count;
    OwnedArray<ReservedMemory> ranges;
    OwnedArray<bool> blocked_groups;
    if (!units_.allocate(possible) || !preserved_.allocate(possible) ||
        !sources_.allocate(inventory.count) || !membership_.allocate(inventory.count) ||
        !retained_dma_.allocate(inventory.count) || !platform_only_.allocate(inventory.count) ||
        !blocked_groups.allocate(catalog.groups) ||
        (reservations && !ranges.allocate(reservations)))
        return false;

    discovery_ = &discovery;
    catalog_ = &catalog;
    epoch_ = catalog.epoch;
    functions_ = inventory.count;
    config_ = config;
    for (size_t i = 0; i < inventory.count; ++i) {
        failed_at_ = i;
        const auto& f = inventory.functions[i];
        const auto& record = catalog.records[i];
        if (!(record.address == f.address) || (f.header & 0x7f) > 1 || !record.group ||
            record.group > catalog.groups || (record.obligations & pci::incomplete_inventory))
            return false;
        size_t ranges_count = 0;
        error_ = physical_.review && firmware.dmar.length
                     ? inspect_intel_route(firmware, inventory, config, i, sources_[i], ranges.data,
                                           ranges.size, ranges_count)
                     : resolve(firmware, inventory, config, i, sources_[i]);
        if (error_ == ScopeError::absent && physical_.platform_function &&
            physical_.platform_function(f, sources_[i])) {
            platform_only_[i] = true;
            error_ = ScopeError::none;
        }
        if (error_ != ScopeError::none)
            return false;
        const auto& source = sources_[i];
        const uint64_t aperture = uint64_t(source.register_pages) * 4096;
        if (!source.registers || (source.registers & 4095) || !aperture ||
            source.registers > UINT64_MAX - aperture || source.requester != record.requester) {
            error_ = ScopeError::ambiguous;
            return false;
        }
        size_t unit = 0;
        for (; unit < count_; ++unit) {
            const auto& existing = units_[unit].scope;
            if (source.registers != existing.registers) {
                const uint64_t existing_end =
                    existing.registers + uint64_t(existing.register_pages) * 4096;
                if (source.registers < existing_end &&
                    existing.registers < source.registers + aperture) {
                    error_ = ScopeError::ambiguous;
                    return false;
                }
                continue;
            }
            if (source.vendor != existing.vendor || source.segment != existing.segment ||
                source.register_pages != existing.register_pages ||
                source.unit_id != existing.unit_id) {
                error_ = ScopeError::ambiguous;
                return false;
            }
            break;
        }
        if (unit == count_) {
            if (count_ == units_.size)
                return false;
            units_[count_++].scope = source;
        }
        membership_[i] = unit;
        if (physical_.block_requester && physical_.block_requester(f)) {
            if (ranges_count)
                return false;
            platform_only_[i] = true;
        }
        if (ranges_count) {
            auto& reservations = preserved_[unit];
            if (!reservations.requesters.ensure(reservations.count + 1))
                return false;
            auto& dma = reservations.requesters[reservations.count];
            if (!dma.ranges.allocate(ranges_count))
                return false;
            dma.requester = source.requester;
            dma.count = ranges_count;
            for (size_t n = 0; n < ranges_count; ++n)
                dma.ranges[n] = ranges[n];
            retained_dma_[i] = ++reservations.count;
        }
        auto& selected = units_[unit];
        ++selected.members;
        bool alias = false;
        for (size_t j = 0; j < i; ++j) {
            if (sources_[j].segment == source.segment &&
                sources_[j].requester == source.requester && membership_[j] != unit) {
                error_ = ScopeError::ambiguous;
                return false; // One actual requester cannot belong to two engines.
            }
            if (membership_[j] == unit && sources_[j].requester == source.requester) {
                if (retained_dma_[i] || retained_dma_[j])
                    return false;
                alias = true;
            }
        }
        if (!alias)
            ++selected.requesters;
        if (!inspect(i, false))
            return false;
    }
    // Complete routing and disjoint engine extents are established before any
    // policy refusal can be narrowed. Advanced capabilities may hide requester
    // aliases not modeled here, so refuse their whole segment. Do not infer
    // disabled behavior from presence alone or invoke providers on these units.
    for (size_t i = 0; i < functions_; ++i) {
        if (physical_.review || !(catalog.records[i].obligations & pci::unsupported_extension))
            continue;
        for (size_t u = 0; u < count_; ++u) {
            if (units_[u].scope.segment == inventory.functions[i].address.segment) {
                units_[u].state = TakeoverState::refused;
                units_[u].refusal = ScopeError::unsupported;
            }
        }
    }
    // A group may connect otherwise distinct units. Propagate refusal to its
    // fixed point before any quiescence/activation becomes available.
    bool changed;
    do {
        changed = false;
        for (size_t i = 0; i < functions_; ++i)
            if (units_[membership_[i]].state == TakeoverState::refused)
                blocked_groups[catalog.records[i].group - 1] = true;
        for (size_t i = 0; i < functions_; ++i) {
            auto& unit = units_[membership_[i]];
            if (blocked_groups[catalog.records[i].group - 1] &&
                unit.state != TakeoverState::refused) {
                unit.state = TakeoverState::refused;
                unit.refusal = ScopeError::unsupported;
                changed = true;
            }
        }
    } while (changed);
    ready_ = true;
    return true;
}

bool TakeoverPlan::current() const {
    return discovery_ && catalog_ && epoch_ && catalog_->epoch == epoch_ &&
           discovery_->state == pci::DiscoveryState::complete &&
           discovery_->inventory.count == functions_ && catalog_->count == functions_;
}

bool TakeoverPlan::inspect(size_t i, bool stopped) const {
    if (!current() || i >= discovery_->inventory.count)
        return false;
    const auto& f = discovery_->inventory.functions[i];
    const auto* record = catalog_->lookup(epoch_, i + 1);
    uint32_t identity, command;
    if (physical_.review) {
        const auto* dma = retained_dma_[i]
                              ? &preserved_[membership_[i]].requesters[retained_dma_[i] - 1]
                              : nullptr;
        if (!physical_.review(physical_.context, f, sources_[i], dma ? dma->ranges.data : nullptr,
                              dma ? dma->count : 0))
            return false;
    }
    return record && record->address == f.address &&
           config_.read(config_.context, f.address, 0, 4, identity) &&
           identity == (uint32_t(f.device_id) << 16 | f.vendor) &&
           (!stopped || retained_dma_[i] ||
            (physical_.fixed_bus_master && physical_.fixed_bus_master(physical_.context, f)) ||
            (config_.read(config_.context, f.address, 4, 2, command) && !(command & 4)));
}

bool TakeoverPlan::verify(size_t unit) {
    if (!current())
        return false;
    for (size_t i = 0; i < discovery_->inventory.count; ++i) {
        if (membership_[i] == unit && !inspect(i, true)) {
            failed_at_ = i;
            return false;
        }
    }
    return true;
}

const TakeoverUnit* TakeoverPlan::unit(size_t index) const {
    return ready_ && index < count_ ? &units_[index] : nullptr;
}

bool TakeoverPlan::quiesce(size_t index, TakeoverProvider provider) {
    if (!ready_ || index >= count_ || !current() || !provider.platform || !provider.function ||
        units_[index].state != TakeoverState::planned)
        return false;
    auto& unit = units_[index];
    unit.state = TakeoverState::quiescing;
    const auto fail = [&]() {
        unit.state = TakeoverState::retained;
        return false;
    };
    if (!provider.platform(provider.context, unit.scope))
        return fail();
    for (size_t i = 0; i < discovery_->inventory.count; ++i) {
        if (membership_[i] != index)
            continue;
        failed_at_ = i;
        if (!inspect(i, false) ||
            !provider.function(provider.context, i, discovery_->inventory.functions[i],
                               sources_[i]))
            return fail();
    }
    // Recheck the entire set after the final provider: no earlier source may
    // have been restarted by a later callback or left behind an alias.
    if (!verify(index))
        return fail();
    unit.state = TakeoverState::ready;
    return true;
}

bool TakeoverPlan::covers(size_t index, uint16_t requester) const {
    if (!ready_ || !current() || index >= count_ || units_[index].state != TakeoverState::consumed)
        return false;
    bool found = false;
    for (size_t i = 0; i < discovery_->inventory.count; ++i) {
        if (membership_[i] != index || sources_[i].requester != requester)
            continue;
        if (platform_only_[i])
            return false;
        found = true;
    }
    return found;
}

const PreservedDma* TakeoverPlan::preserved(size_t index, size_t ordinal) const {
    return ready_ && current() && index < count_ && ordinal < preserved_[index].count
               ? &preserved_[index].requesters[ordinal]
               : nullptr;
}

bool TakeoverPlan::consume(size_t index, Scope& output) {
    output = {};
    if (!ready_ || index >= count_ || units_[index].state != TakeoverState::ready)
        return false;
    // Physical firmware ownership is established as one transaction. No engine
    // starts while another part of the retained platform is still unquiesced.
    if (physical_.review) {
        for (size_t u = 0; u < count_; ++u)
            if (units_[u].state != TakeoverState::ready &&
                units_[u].state != TakeoverState::consumed)
                return false;
        for (size_t u = 0; u < count_; ++u) {
            if (!verify(u)) {
                units_[u].state = TakeoverState::retained;
                return false;
            }
        }
    }
    auto& unit = units_[index];
    unit.state = TakeoverState::retained;
    if (!verify(index))
        return false;
    output = unit.scope;
    unit.state = TakeoverState::consumed;
    return true;
}
}

#include <kernel/iommu_takeover.hpp>

namespace kernel::iommu {
bool TakeoverPlan::prepare(const acpi::IoFirmware& firmware, const pci::Discovery& discovery,
                           const pci::Catalog& catalog, pci::Config config) {
    if (attempted_)
        return false;
    attempted_ = true;
    const auto& inventory = discovery.inventory;
    if (discovery.state != pci::DiscoveryState::complete || !catalog.epoch || !config.read ||
        !inventory.count || inventory.count > pci::Inventory::capacity ||
        inventory.count != catalog.count || !catalog.groups || catalog.groups > catalog.count)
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
        error_ = resolve(firmware, inventory, config, i, sources_[i]);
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
            if (count_ == capacity)
                return false;
            units_[count_++].scope = source;
        }
        membership_[i] = unit;
        auto& selected = units_[unit];
        ++selected.members;
        bool alias = false;
        for (size_t j = 0; j < i; ++j) {
            if (sources_[j].segment == source.segment &&
                sources_[j].requester == source.requester && membership_[j] != unit) {
                error_ = ScopeError::ambiguous;
                return false; // One actual requester cannot belong to two engines.
            }
            alias |= membership_[j] == unit && sources_[j].requester == source.requester;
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
        if (!(catalog.records[i].obligations & pci::unsupported_extension))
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
    bool blocked_groups[pci::Inventory::capacity]{};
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
    return record && record->address == f.address &&
           config_.read(config_.context, f.address, 0, 4, identity) &&
           identity == (uint32_t(f.device_id) << 16 | f.vendor) &&
           (!stopped ||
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
    for (size_t i = 0; i < discovery_->inventory.count; ++i)
        if (membership_[i] == index && sources_[i].requester == requester)
            return true;
    return false;
}

bool TakeoverPlan::consume(size_t index, Scope& output) {
    output = {};
    if (!ready_ || index >= count_ || units_[index].state != TakeoverState::ready)
        return false;
    auto& unit = units_[index];
    unit.state = TakeoverState::retained;
    if (!verify(index))
        return false;
    output = unit.scope;
    unit.state = TakeoverState::consumed;
    return true;
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/amd_iommu_control.hpp>
#include <kernel/iommu.hpp>
#include <kernel/heap.hpp>
#include <new>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/console.hpp>
#include <kernel/smp.hpp>

namespace kernel::iommu {
namespace {
constexpr uint64_t amd_rw = 3ull << 61;

uint64_t* words(uint64_t physical) {
    return static_cast<uint64_t*>(memory::physical_pointer({physical}));
}

void publish(void* pointer, size_t bytes) {
    // Mandatory CLFLUSH is sufficient for non-coherent remapping table walkers.
    // Eight-byte steps also work independently of CPUID cache-line geometry.
    for (size_t i = 0; i < bytes; i += 8) {
        asm volatile("clflush (%0)" : : "r"(static_cast<char*>(pointer) + i) : "memory");
    }
    asm volatile("mfence" : : : "memory");
}

uint64_t allocate(size_t count = 1) {
    const auto physical = memory::pages.allocate(count, 1, 0, Engine::dma_physical_end);
    if (!physical) {
        return 0;
    }
    auto* p = words(physical);
    for (size_t i = 0; i < count * 512; ++i) {
        p[i] = 0;
    }
    publish(p, count * 4096);
    return physical;
}

void pause_poll() {
    if (thread::current()) {
        thread::sleep_until(clock::now() + 1000000);
    } else {
        asm volatile("pause");
    }
}
}

uint32_t Engine::read32(unsigned offset) const {
    return *reinterpret_cast<volatile uint32_t*>(reinterpret_cast<uintptr_t>(registers_.base) +
                                                 offset);
}

uint64_t Engine::read64(unsigned offset) const {
    return *reinterpret_cast<volatile uint64_t*>(reinterpret_cast<uintptr_t>(registers_.base) +
                                                 offset);
}

void Engine::write32(unsigned offset, uint32_t value) {
    *reinterpret_cast<volatile uint32_t*>(reinterpret_cast<uintptr_t>(registers_.base) + offset) =
        value;
}

void Engine::write64(unsigned offset, uint64_t value) {
    *reinterpret_cast<volatile uint64_t*>(reinterpret_cast<uintptr_t>(registers_.base) + offset) =
        value;
}

bool Engine::fail() {
    console::printf("iommu: engine uncertain; all backing retained\n");
    __atomic_store_n(&uncertain_, true, __ATOMIC_RELEASE);
    return false;
}

bool Engine::wait32(unsigned offset, uint32_t mask, uint32_t value) {
    const auto deadline = clock::now() + 1000000000;
    do {
        if ((read32(offset) & mask) == value) {
            return true;
        }
        pause_poll();
    } while (clock::now() < deadline);
    return fail();
}

bool Engine::command(uint64_t low, uint64_t high) {
    const bool intel = scope_.vendor == Vendor::intel;
    const auto bytes = command_bytes();
    const uint32_t next = (tail_ + descriptor_bytes) & (bytes - 1);
    const auto head = read64(intel ? 0x80 : 0x2000);
    if (head >= bytes || (head & (descriptor_bytes - 1)) || next == head ||
        __atomic_load_n(&uncertain_, __ATOMIC_ACQUIRE)) {
        return fail();
    }
    auto* entry = words(queue_) + tail_ / 8;
    entry[0] = low;
    entry[1] = high;
    publish(entry, descriptor_bytes);
    tail_ = next;
    write64(intel ? 0x88 : 0x2008, tail_);
    return true;
}

QueueSpace Engine::admission(unsigned descriptors, bool retirement) {
    if (!healthy()) {
        return QueueSpace::invalid;
    }
    const auto space =
        queue_space(command_bytes(), read64(scope_.vendor == Vendor::intel ? 0x80 : 0x2000), tail_,
                    descriptors, retirement ? 0 : retirement_reserve);
    if (space == QueueSpace::invalid) {
        fail();
    }
    return space;
}

bool Engine::complete(Completion* deferred) {
    if (sequence_ == UINT32_MAX) {
        return fail();
    }
    const uint64_t sequence = ++sequence_;
    const bool intel = scope_.vendor == Vendor::intel;
    if (deferred && deferred->owner_ && deferred->owner_ != this) {
        return fail();
    }
    if (!command(intel ? 5 | (1 << 5) | (1 << 6) | (sequence << 32)
                       : (1ull << 60) | completion_ | 5,
                 intel ? completion_ : sequence)) {
        return false;
    }
    Completion local;
    auto& token = deferred ? *deferred : local;
    token.owner_ = this;
    token.sequence_ = sequence;
    return deferred || wait(token);
}

bool Engine::wait(Completion& token) {
    if (token.owner_ != this || !token.sequence_) {
        return false;
    }
    const auto* status = words(completion_);
    const bool intel = scope_.vendor == Vendor::intel;
    const auto deadline = clock::now() + 1000000000;
    do {
        if (__atomic_load_n(&uncertain_, __ATOMIC_ACQUIRE)) {
            return false;
        }
        // VT-d SW/FN and AMD COMPLETION_WAIT s/f provide coherent stores and
        // fence subsequent commands (VT-d 4.0 6.5.2.8/11; AMD 3.10 Table 34).
        // Never reset this shared word: another caller can still own an older
        // marker. Sequence exhaustion fails rather than wrapping/aliasing it.
        if (__atomic_load_n(status, __ATOMIC_ACQUIRE) >= token.sequence_) {
            token.owner_ = nullptr;
            return true;
        }
        if ((intel && (read32(0x34) & (1 << 4))) || (!intel && !(read64(0x2020) & (1 << 4)))) {
            return fail();
        }
        pause_poll();
    } while (clock::now() < deadline);
    console::printf("iommu: queued completion timed out; publication retained\n");
    return fail();
}

bool Engine::initialize_all(Engine* engines, TakeoverPlan& plan) {
    for (size_t i = 0; i < plan.count(); ++i)
        if (!engines[i].prepare(plan, i))
            return false;
    // All DRHD invalidation queues must be running before any root switch.
    // Install every root before enabling DMA translation on the first unit.
    for (size_t i = 0; i < plan.count(); ++i)
        if (engines[i].vendor() == Vendor::intel && !engines[i].install_intel_root())
            return false;
    for (size_t i = 0; i < plan.count(); ++i)
        if (engines[i].vendor() == Vendor::intel && !engines[i].enable_intel_translation())
            return false;
    return true;
}

bool Engine::prepare(TakeoverPlan& plan, size_t unit) {
    Scope scope;
    if (registers_.base || !plan.consume(unit, scope) || !scope.registers ||
        (scope.vendor == Vendor::intel && !scope.register_pages) ||
        (scope.vendor == Vendor::amd && scope.register_pages != 4)) {
        return false;
    }
    domain_capacity_ = plan.unit(unit)->requesters;
    auto* storage = memory::allocate_zeroed(domain_capacity_, sizeof(InterruptSource),
                                            alignof(InterruptSource));
    if (!storage)
        return false;
    endpoints_ = new (storage) InterruptSource[domain_capacity_]{};
    scope_ = scope;
    takeover_ = &plan;
    unit_ = unit;
    registers_ = memory::map_device({scope.registers}, scope.register_pages);
    if (!registers_.base) {
        return false;
    }
    const bool intel = scope.vendor == Vendor::intel;
    // Never replace an enabled firmware engine or silently enable a bypass.
    const uint64_t amd_modes = intel ? 0 : read64(0x18);
    if ((intel && (read32(0x1c) & 0xff800000u)) ||
        (!intel && !amd_cold_engine(amd_modes, read64(0x2020), read64(0x30)))) {
        return fail();
    }
    if (intel) {
        capability_ = read64(8);
        // CAP.ND encodes the supported domain-ID width in two-bit steps.
        const unsigned nd = capability_ & 7;
        if (nd > 6)
            return fail();
        domain_id_limit_ = 1u << (4 + 2 * nd);
        const auto extended = read64(0x10);
        const unsigned fault_end = ((capability_ >> 24) & 1023) * 16 + fault_record_capacity() * 16;
        // Legacy 39/48-bit second-stage tables and queued invalidation with both
        // read/write drains. Reject unsupported hardware before publication.
        intel_aw_ = capability_ & (1 << 10) ? 2 : capability_ & (1 << 9) ? 1 : 0;
        if (!intel_aw_ || !(extended & 2) || (capability_ & (3ull << 54)) != (3ull << 54) ||
            fault_end > scope.register_pages * 4096u) {
            return fail();
        }
    }
    directory_ = allocate(intel ? 1 : 512);
    queue_ = allocate(command_bytes() / memory::page_size);
    completion_ = allocate();
    events_ = intel ? 0 : allocate(amd_queue_bytes / memory::page_size);
    blocked_ = intel ? 0 : allocate();
    if (!directory_ || !queue_ || !completion_ || (!intel && (!events_ || !blocked_))) {
        return fail(); // All allocations stay charged to this failed engine.
    }
    while (const auto* dma = plan.preserved(unit, firmware_count_)) {
        if (!intel || !next_domain_ || next_domain_ >= domain_id_limit_ ||
            !firmware_domains_.ensure(firmware_count_ + 1))
            return fail();
        auto& firmware = firmware_domains_[firmware_count_];
        if (!firmware.tables.build({nullptr,
                                    [](void*, TablePage& page) {
                                        const auto physical = allocate();
                                        if (!physical)
                                            return false;
                                        page = {physical, words(physical)};
                                        return true;
                                    }},
                                   dma->ranges.data, dma->count, intel_aw_ + 2))
            return fail();
        const auto bus = dma->requester >> 8;
        if (!contexts_[bus])
            contexts_[bus] = allocate();
        if (!contexts_[bus])
            return fail();
        auto* context = words(contexts_[bus]) + (dma->requester & 255) * 2;
        firmware.domain = {firmware.tables.root(), next_domain_++, dma->requester, true, 0};
        for (size_t i = 0; i < dma->count; ++i)
            if (dma->ranges[i].end > firmware.reserved_end)
                firmware.reserved_end = dma->ranges[i].end;
        context[1] = (uint64_t(firmware.domain.id) << 8) | intel_aw_;
        context[0] = firmware.tables.root() | 1;
        words(directory_)[bus * 2] = contexts_[bus] | 1;
        // Publish every leaf and intermediate page before RTADDR/SRTP/TE.
        // Other root/context entries remain absent: no broad identity domain.
        for (size_t i = 0; i < firmware.tables.count(); ++i)
            publish(firmware.tables.page(i)->words, 4096);
        publish(words(contexts_[bus]), 4096);
        publish(words(directory_), 4096);
        ++firmware_count_;
    }
    if (intel) {
        write32(0x38, 1u << 31); // Fault interrupt masked; D3 polls bounded records.
        // Linux init_dmars enables queued invalidation before installing
        // RTADDR. Preserve QIE in every subsequent GCMD write.
        constexpr uint32_t qie = 1u << 26;
        write64(0x90, queue_);
        write64(0x88, 0);
        write32(0x18, qie);
        return wait32(0x1c, qie, qie);
    } else {
        auto* dt = words(directory_);
        for (size_t i = 0; i < 65536; ++i) {
            dt[i * 4] = blocked_ | amd_rw | (3 << 9) | 3; // Empty paging root: reject all DMA.
        }
        // IVHD special-device flags belong to the interrupt source DTE.
        // Install them before enabling translation, including system-management
        // bits in word one. The blocked root already has IW (AMD erratum 63).
        const auto& platform = acpi::platform();
        for (size_t i = 0; plan.has_special_sources() && i < platform.io_apic_count; ++i) {
            uint16_t rid;
            uint8_t flags;
            const auto id = platform.io_apics[i].id;
            const auto status = inspect_ioapic(platform.io, scope, id, rid, flags);
            if (status == ScopeError::absent)
                continue;
            if (status != ScopeError::none || !plan.accepts_ioapic(scope, id, rid, flags))
                return fail();
            dt[rid * 4 + 1] |= uint64_t((flags >> 4) & 3) << 40;
            dt[rid * 4 + 2] |= uint64_t(flags & 0xc7) << 56;
        }
        publish(dt, 512 * 4096);
        // Follow Linux iommu_init_flags / early_enable_iommu: apply the
        // firmware transaction attributes, select coherent walks and a
        // one-second invalidation timeout before publishing ring addresses.
        const uint64_t flags = scope.ivhd_flags;
        const uint64_t modes = (amd_modes & ~0xfe2ull) | ((flags & 1) << 1) | ((flags & 6) << 7) |
                               ((flags & 8) << 8) | (1ull << 10) | (4ull << 5);
        write64(0x18, modes);
        write64(0x00, directory_ | 511);
        write64(0x08, queue_ | (uint64_t(amd_queue_order) << 56));
        write64(0x10, events_ | (uint64_t(amd_queue_order) << 56));
        write64(0x20, 0); // No exclusion/bypass range.
        write64(0x28, 0);
        write64(0x2000, 0);
        write64(0x2008, 0);
        write64(0x2010, 0);
        write64(0x2018, 0);
        write64(0x18, modes | (1 << 2) | (1 << 12));
        write64(0x18, modes | 1 | (1 << 2) | (1 << 12));
        if (!wait32(0x2020, (1 << 3) | (1 << 4), (1 << 3) | (1 << 4))) {
            return false;
        }
        // Populate no bypass entries. Invalidate the complete finite requester
        // space before any bus master is enabled, in bounded queue batches.
        if (read64(0x30) & (1ull << 6)) {
            if (!command(8ull << 60, 0) || !complete())
                return false;
        } else {
            // Linux amd_iommu_flush_all_caches orders three distinct sweeps.
            // Requester invalidation alone leaves interrupt and domain caches.
            // Drain each batch before the 256-descriptor command ring fills.
            const auto sweep = [this](uint64_t opcode, bool domain) {
                for (uint64_t id = 0; id < 65536; ++id) {
                    if (!command((opcode << 60) | (domain ? id << 32 : id),
                                 domain ? 0x7ffffffffffff003ull : 0) ||
                        ((id & 127) == 127 && !complete()))
                        return false;
                }
                return true;
            };
            if (!sweep(2, false) || !sweep(5, false) || !sweep(3, true))
                return false;
        }
    }
    ready_ = true;
    console::write("iommu: AMD-Vi blocked default; queued completion verified\n");
    return true;
}

bool Engine::flush_intel_write_buffer() {
    constexpr uint32_t qie = 1u << 26, wbf = 1u << 27;
    if (!(capability_ & (1u << 4)))
        return true;
    write32(0x18, qie | wbf);
    return wait32(0x1c, wbf, 0);
}

bool Engine::install_intel_root() {
    constexpr uint32_t qie = 1u << 26, srtp = 1u << 30;
    if (!flush_intel_write_buffer())
        return false;
    write64(0x20, directory_);
    write32(0x18, qie | srtp);
    if (!wait32(0x1c, srtp, srtp))
        return false;
    // Enhanced SRTP invalidates translation caches as part of the switch.
    return (capability_ & (1ull << 63)) || (command(0x11, 0) && command(0xd2, 0) && complete());
}

bool Engine::enable_intel_translation() {
    constexpr uint32_t te = 1u << 31, qie = 1u << 26;
    if (!flush_intel_write_buffer())
        return false;
    write32(0x18, te | qie);
    if (!wait32(0x1c, te, te))
        return false;
    console::printf("iommu: VT-d registers=%x GSTS=%x RTADDR=%x preserved=%u\n", scope_.registers,
                    uint64_t(read32(0x1c)), read64(0x20), uint64_t(firmware_count_));
    console::printf("iommu: VT-d second-stage address width=%u levels=%u\n",
                    intel_aw_ == 2 ? 48u : 39u, intel_aw_ + 2);
    ready_ = true;
    console::write("iommu: VT-d blocked default; queued completion verified\n");
    return true;
}

bool Engine::invalidate(const Domain& domain, Completion* completion) {
    if (scope_.vendor == Vendor::intel) {
        // Initial bounded backend uses global invalidation; no per-I/O calls.
        return command(0x11, 0) && command(0xd2, 0) && complete(completion);
    }
    return command((2ull << 60) | domain.requester, 0) &&
           command((3ull << 60) | (uint64_t(domain.id) << 32), 0x7ffffffffffff003ull) &&
           complete(completion);
}

Engine::FirmwareDomain* Engine::retained(const Scope& source) {
    if (!healthy() || scope_.vendor != Vendor::intel || !matches(source))
        return nullptr;
    for (size_t i = 0; i < firmware_count_; ++i)
        if (firmware_domains_[i].domain.requester == source.requester)
            return &firmware_domains_[i];
    return nullptr;
}

uint64_t Engine::retained_window(const Scope& source, uint64_t bytes) {
    auto* firmware = retained(source);
    const uint64_t limit = 1ull << (intel_aw_ == 2 ? 48 : 39);
    if (!firmware || firmware->window_end || !bytes || (bytes & 4095) ||
        firmware->reserved_end >= limit || bytes > limit - firmware->reserved_end)
        return 0;
    firmware->window_end = firmware->reserved_end + bytes;
    firmware->domain.leaf_pages = Domain::leaves_for_end(firmware->window_end);
    return firmware->reserved_end;
}

bool Engine::update_retained(const Scope& source, uint64_t iova, const uint64_t* frames,
                             size_t count, Completion& completion) {
    auto* firmware = retained(source);
    return firmware && iova >= firmware->reserved_end && iova < firmware->window_end &&
           count <= (firmware->window_end - iova) / 4096 &&
           update_pages(firmware->domain, iova, frames, count, completion);
}

bool Engine::attach(Domain& domain, uint16_t requester, unsigned leaf_pages) {
    if (!healthy() || interrupt_ready_ || !takeover_ || !takeover_->covers(unit_, requester) ||
        domain.id || !leaf_pages ||
        uint64_t(leaf_pages) >
            (1ull << ((scope_.vendor == Vendor::intel && intel_aw_ == 2) ? 27 : 18)) ||
        domain_count_ == domain_capacity_ || !next_domain_ || next_domain_ >= domain_id_limit_) {
        return false;
    }
    for (size_t i = 0; i < firmware_count_; ++i)
        if (firmware_domains_[i].domain.requester == requester)
            return false;
    for (size_t i = 0; i < domain_count_; ++i) {
        if (endpoints_[i].requester == requester) {
            return false; // Aliased functions cannot acquire separate domains.
        }
    }
    const bool intel = scope_.vendor == Vendor::intel;
    if (!intel &&
        check_amd_endpoint(acpi::platform().io.ivrs, scope_, requester) != ScopeError::none) {
        console::printf("iommu: cannot isolate PCI requester=%x from IVRS special source\n",
                        uint64_t(requester));
        return false;
    }
    const auto tables = allocate();
    if (!tables)
        return false;
    domain = {tables, next_domain_++, requester, false, leaf_pages};
    endpoints_[domain_count_++].requester = requester;
    if (intel) {
        const auto bus = requester >> 8;
        if (!contexts_[bus]) {
            contexts_[bus] = allocate();
            if (!contexts_[bus]) {
                return fail();
            }
            auto* entry = words(directory_) + bus * 2;
            entry[0] = contexts_[bus] | 1;
            publish(entry, 16);
        }
        auto* context = words(contexts_[bus]) + (requester & 255) * 2;
        context[1] = (uint64_t(domain.id) << 8) | intel_aw_;
        context[0] = intel_root(domain) | 1;
        publish(context, 16);
    } else {
        auto* entry = words(directory_) + requester * 4;
        if (entry[1] || entry[2])
            return fail(); // Never assign a firmware special source as an endpoint.
        entry[1] = domain.id;
        entry[0] = tables | amd_rw | (3 << 9) | 3;
        publish(entry, 32);
    }
    domain.attached = true; // Publication precedes invalidation acknowledgement.
    return invalidate(domain);
}

bool Engine::prepare(Domain& domain, Completion* completion) {
    const bool intel = scope_.vendor == Vendor::intel;
    if (!healthy() || domain.attached || !domain.id || !domain.tables ||
        (intel && !contexts_[domain.requester >> 8])) {
        return false;
    }
    clear_translations(domain.tables, intel && intel_aw_ == 2 ? 4 : 3);
    if (!invalidate(domain, completion)) {
        return false;
    }
    if (intel) {
        auto* entry = words(contexts_[domain.requester >> 8]) + (domain.requester & 255) * 2;
        entry[1] = (uint64_t(domain.id) << 8) | intel_aw_;
        entry[0] = intel_root(domain) | 1;
        publish(entry, 16);
    } else {
        auto* entry = words(directory_) + domain.requester * 4;
        entry[0] = domain.tables | amd_rw | (3 << 9) | 3;
        publish(entry, 32); // Preserve the requester's separate interrupt table.
    }
    domain.attached = true;
    return invalidate(domain, completion);
}

bool Engine::configure_fault_interrupt(uint8_t vector, uint32_t destination) {
    if (!healthy() || vector < 0x30 || vector >= 0xe0 || destination > 255) {
        return false;
    }
    if (scope_.vendor == Vendor::amd) {
        // Use the architected XT event control rather than granting access to
        // an unreviewed PCI MSI capability. Unsupported units remain gated.
        if (!(read64(0x30) & (1ull << 2))) {
            return false;
        }
        write64(0x170, (uint64_t(vector) << 32) | (uint64_t(destination) << 8));
        {
            LockedIrq guard(fault_control_);
            write64(0x18, read64(0x18) | (1ull << 51));
        }
        return unmask_fault_interrupt();
    }
    mask_fault_interrupt();
    write32(0x40, 0xfee00000u | (destination << 12));
    write32(0x44, 0);
    write32(0x3c, vector);
    return unmask_fault_interrupt();
}

uint64_t Engine::begin_fault_intake() {
    LockedIrq guard(fault_control_);
    const auto epoch = fault_intake_.begin();
    if (!epoch)
        __atomic_store_n(&uncertain_, true, __ATOMIC_RELEASE);
    return epoch;
}

bool Engine::end_fault_intake(uint64_t observed) {
    LockedIrq guard(fault_control_);
    return fault_intake_.finish(observed);
}

void Engine::mask_fault_interrupt() {
    LockedIrq guard(fault_control_);
    if (scope_.vendor == Vendor::amd) {
        write64(0x18, read64(0x18) & ~(1ull << 3));
        (void)read64(0x18);
        return;
    }
    write32(0x38, 1u << 31);
    (void)read32(0x38);
}

bool Engine::unmask_fault_interrupt() {
    // IRQ masking and a remote worker's rearm must not lose AMD control bits.
    LockedIrq guard(fault_control_);
    if (!healthy()) {
        return false;
    }
    if (scope_.vendor == Vendor::amd) {
        write64(0x18, read64(0x18) | (1ull << 3));
        (void)read64(0x18);
        return true;
    }
    write32(0x38, 0);
    (void)read32(0x38);
    return true;
}

bool Engine::fault_pending() const {
    if (scope_.vendor == Vendor::intel) {
        return read32(0x34) & 0x7f; // Pending records, overflow or command/log errors.
    }
    return (read64(0x2020) & 1) ||
           read64(0x2018) != __atomic_load_n(&event_head_, __ATOMIC_ACQUIRE);
}

// Only the owning domain's submission path edits these tables. Retain
// intermediate pages across resets; hardware may cache their addresses.
uint64_t* Engine::translation_entry(Domain& domain, uint64_t iova, bool create) {
    const bool intel = scope_.vendor == Vendor::intel;
    auto table = domain.tables;
    constexpr uint64_t address_mask = 0x000ffffffffff000ull;
    for (unsigned level = intel && intel_aw_ == 2 ? 4 : 3; level > 1; --level) {
        auto* parent = words(table) + ((iova >> (12 + 9 * (level - 1))) & 511);
        if (!*parent) {
            if (!create || !(table = allocate()))
                return nullptr;
            *parent = table | (intel ? 3 : amd_rw | ((level - 1) << 9) | 1);
            publish(parent, 8);
        } else {
            table = *parent & address_mask;
        }
    }
    return words(table) + ((iova >> 12) & 511);
}

void Engine::clear_translations(uint64_t table, unsigned level) {
    auto* entries = words(table);
    for (unsigned i = 0; i < 512; ++i) {
        if (level == 1)
            entries[i] = 0;
        else if (entries[i])
            clear_translations(entries[i] & 0x000ffffffffff000ull, level - 1);
    }
    if (level == 1)
        publish(entries, 4096);
}

bool Engine::map(Domain& domain, uint64_t iova, uint64_t physical, bool read, bool write,
                 Completion* completion) {
    if (!healthy() || !domain.attached || !domain.id || !physical ||
        physical >= (Engine::dma_physical_end) || !iova || iova >= domain.arena_bytes() ||
        ((iova | physical) & 4095) || (!read && !write)) {
        return false;
    }
    auto* entry = translation_entry(domain, iova, true);
    if (!entry || *entry) {
        return false;
    }
    const auto permissions = uint64_t(read) | (uint64_t(write) << 1);
    *entry = physical | (scope_.vendor == Vendor::intel ? permissions : (permissions << 61) | 1);
    publish(entry, 8);
    return invalidate(domain, completion);
}

#if TUNIX_SELF_TESTS
bool Engine::verify_leaf(Domain& domain, uint64_t iova, uint64_t physical, bool writable) {
    auto* entry = translation_entry(domain, iova, false);
    if (!entry || (*entry & 0x000ffffffffff000ull) != physical)
        return false;
    const auto permissions = scope_.vendor == Vendor::intel ? *entry : *entry >> 61;
    return (permissions & 3) == (writable ? 3u : 1u);
}
#endif

bool Engine::unmap(Domain& domain, uint64_t iova, Completion* completion) {
    if (!healthy() || !domain.attached || !iova || iova >= domain.arena_bytes() || (iova & 4095)) {
        return false;
    }
    auto* entry = translation_entry(domain, iova, false);
    if (!entry || !*entry) {
        return false;
    }
    *entry = 0;
    publish(entry, 8);
    return invalidate(domain, completion);
}

bool Engine::update_pages(Domain& domain, uint64_t iova, const uint64_t* frames, size_t count,
                          Completion& completion, bool writable) {
    if (!healthy() || !domain.attached || !iova || (iova & 4095) || iova >= domain.arena_bytes() ||
        !count || count > (domain.arena_bytes() - iova) / 4096)
        return false;
    for (size_t i = 0; i < count; ++i) {
        if (frames && (!frames[i] || frames[i] >= dma_physical_end || (frames[i] & 4095)))
            return false;
        auto* entry = translation_entry(domain, iova + i * 4096, frames != nullptr);
        if (!entry || bool(*entry) == bool(frames))
            return false;
    }
    const auto read = scope_.vendor == Vendor::intel ? 1ull : (1ull << 61) | 1;
    const auto write = scope_.vendor == Vendor::intel ? 2ull : (1ull << 62);
    for (size_t i = 0; i < count; ++i) {
        auto* entry = translation_entry(domain, iova + i * 4096, false);
        *entry = frames ? frames[i] | read | (writable ? write : 0) : 0;
        publish(entry, 8);
    }
    return invalidate(domain, &completion) || fail();
}

bool Engine::block(Domain& domain, Completion* completion) {
    if (!healthy() || !domain.attached) {
        return false;
    }
    if (scope_.vendor == Vendor::intel) {
        auto* entry = words(contexts_[domain.requester >> 8]) + (domain.requester & 255) * 2;
        entry[0] = 0;
        publish(entry, 16);
    } else {
        auto* entry = words(directory_) + domain.requester * 4;
        entry[0] = blocked_ | amd_rw | (3 << 9) | 3;
        publish(entry, 32);
    }
    domain.attached = false;
    return invalidate(domain, completion);
}

size_t Engine::fault_record_capacity() const {
    // One entry distinguishes a full AMD event ring from an empty one.
    return scope_.vendor == Vendor::intel ? ((capability_ >> 40) & 255) + 1
                                          : amd_queue_bytes / descriptor_bytes - 1;
}

bool Engine::faults(Fault* output, size_t capacity, size_t& count, bool* overflow) {
    count = 0;
    if (overflow) {
        *overflow = false;
    }
    if (!healthy() || !output || !capacity) {
        return false;
    }
    if (scope_.vendor == Vendor::intel) {
        const auto status = read32(0x34);
        if (status) {
            console::printf("iommu: VT-d fault-status=%x\n", uint64_t(status));
        }
        if ((status & 0x7c) || ((status & 1) && !overflow)) {
            // Queue/completion/page-request errors are not lost-log recovery.
            return fail();
        }
        if (overflow) {
            *overflow = status & 1;
        }
        const unsigned records = fault_record_capacity();
        const unsigned base = ((capability_ >> 24) & 1023) * 16;
        for (unsigned i = 0; i < records; ++i) {
            const auto high = read64(base + i * 16 + 8);
            if (!(high & (1ull << 63))) {
                continue;
            }
            if (count == capacity)
                break; // Keep the valid bit set until the owner copies the record.
            output[count++] = {read64(base + i * 16) & ~4095ull, static_cast<uint16_t>(high),
                               static_cast<uint16_t>((high >> 32) & 255), !(high & (1ull << 62))};
            write64(base + i * 16 + 8, 1ull << 63);
        }
        if (status & 1) {
            write32(0x34, 1); // Clear primary-log overflow after bounded drain.
        }
    } else {
        const auto status = read64(0x2020);
        if (status & 1) {
            console::printf("iommu: AMD-Vi event-log overflow status=%x\n", status);
            if (!overflow) {
                return fail(); // Without unit containment, attribution is lost.
            }
            *overflow = true;
        }
        const auto tail = read64(0x2018);
        if (tail >= amd_queue_bytes || (tail & (descriptor_bytes - 1))) {
            return fail();
        }
        auto head = __atomic_load_n(&event_head_, __ATOMIC_ACQUIRE);
        while (head != tail) {
            if (count == capacity) {
                break; // Bounded intake; the worker rechecks the producer tail.
            }
            auto* entry = reinterpret_cast<volatile uint64_t*>(words(events_) + head / 8);
            const auto low = entry[0], high = entry[1];
            console::printf("iommu: AMD-Vi event low=%x high=%x\n", low, high);
            if ((low >> 60) != 2) {
                return fail();
            }
            output[count++] = {high, static_cast<uint16_t>(low), 2, bool(low & (1ull << 53))};
            head = (head + descriptor_bytes) & (amd_queue_bytes - 1);
        }
        write64(0x2010, head);
        __atomic_store_n(&event_head_, head, __ATOMIC_RELEASE);
        write64(0x2020, 2);
    }
    return true;
}
}

namespace kernel::iommu {
namespace {
uint64_t interrupt_low(uint32_t destination, uint8_t vector, bool level, bool extended) {
    return (uint64_t(destination) << (extended ? 32 : 40)) | (uint64_t(vector) << 16) |
           (level ? 1 << 4 : 0) | 1;
}
}

bool Engine::supports_extended_interrupts() const {
    return healthy() && scope_.vendor == Vendor::intel && (read64(0x10) & (1u << 4));
}

bool Engine::enable_interrupts(const IoApicSource* sources, size_t count, bool extended) {
    if (extended && !supports_extended_interrupts())
        return false;
    extended_interrupts_ = extended;
    if (!healthy() || interrupts_ || ioapics_ || (count && !sources)) {
        return false;
    }
    if (count) {
        ioapics_ =
            static_cast<InterruptSource*>(memory::allocate_zeroed(count, sizeof(InterruptSource)));
        if (!ioapics_)
            return false;
    }
    if (scope_.vendor == Vendor::amd) {
        // IV=1 and IntCtl=abort for every unassigned source. DMA blocking and
        // interrupt blocking are independent fields in each device entry.
        interrupts_ = allocate();
        if (!interrupts_) {
            return fail();
        }
        auto* dt = words(directory_);
        for (unsigned i = 0; i < 65536; ++i) {
            dt[i * 4 + 2] |= 1;
        }
        for (size_t i = 0; i < domain_count_; ++i) {
            endpoints_[i].table = allocate();
            if (!endpoints_[i].table) {
                return fail();
            }
            dt[endpoints_[i].requester * 4 + 2] =
                endpoints_[i].table | (2ull << 60) | (amd_table_order << 1) | 1;
        }
        // Pins are local to a controller. Two controllers may both use pin 9
        // without sharing an IRTE. Never alias a PCI message bank either.
        for (size_t i = 0; i < count; ++i) {
            auto& dte = dt[sources[i].requester * 4 + 2];
            if ((dte & ~(0xc7ull << 56)) != 1)
                return fail();
            const auto table = i ? allocate() : interrupts_;
            if (!table)
                return fail();
            ioapics_[i] = {table, sources[i].requester, 0, 0, sources[i].pins};
            dte |= table | (2ull << 60) | (8 << 1);
        }
        ioapic_count_ = count;
        publish(dt, 512 * 4096);
        constexpr unsigned extended_features = 0x30;
        constexpr uint64_t invalidate_all_supported = 1ull << 6;
        constexpr uint64_t invalidate_all_command = 8ull << 60;
        if (read64(extended_features) & invalidate_all_supported) {
            // IASup covers both cached DTEs and interrupt mappings. Wait
            // for completion before making any remapped source visible.
            if (!command(invalidate_all_command, 0) || !complete()) {
                return false;
            }
            console::write("iommu: AMD interrupt setup used global invalidation\n");
        } else {
            for (unsigned i = 0; i < 65536; ++i) {
                if (!command((2ull << 60) | i, 0) || !command((5ull << 60) | i, 0) ||
                    ((i & 63) == 63 && !complete())) {
                    return false;
                }
            }
        }
        interrupt_ready_ = true;
        return true;
    }
    if (!(read64(0x10) & 8)) {
        return false;
    }
    // Reserve one stable handle per hardware pin. Destination and vector are
    // published only while the source is masked, before committing redirection.
    for (size_t i = 0; i < count; ++i) {
        if (!sources[i].pins || sources[i].pins > intel_table_entries - message_base_)
            return false;
        ioapics_[i] = {0, sources[i].requester, 0, message_base_, sources[i].pins};
        message_base_ += sources[i].pins;
    }
    ioapic_count_ = count;
    constexpr unsigned entries = intel_table_entries, size = 15;
    interrupts_ = allocate(entries / 256);
    if (!interrupts_) {
        return false;
    }
    auto* table = words(interrupts_);
    publish(table, entries * 16);
    write64(0xb8, interrupts_ | size | (extended ? 1u << 11 : 0));
    constexpr uint32_t active = (1u << 31) | (1u << 26);
    write32(0x18, active | (1u << 24));
    if (!wait32(0x1c, 1u << 24, 1u << 24) || !command(4, 0) || !complete()) {
        return false;
    }
    // CFIS must remain clear: compatibility-format device interrupts are blocked.
    write32(0x18, active | (1u << 25));
    if (!wait32(0x1c, (1u << 25) | (1u << 23), 1u << 25)) {
        return false;
    }
    console::printf("iommu: interrupt status GSTS=%x IRTA=%x\n", uint64_t(read32(0x1c)),
                    read64(0xb8));
    interrupt_ready_ = true;
    return true;
}

bool Engine::reserve_message_slot(uint16_t requester, unsigned& slot) {
    if (!interrupt_remapping_active() || !takeover_ || !takeover_->covers(unit_, requester))
        return false;
    if (scope_.vendor == Vendor::amd) {
        for (size_t i = 0; i < domain_count_; ++i) {
            auto& endpoint = endpoints_[i];
            if (endpoint.requester == requester && endpoint.table &&
                endpoint.next_slot < (1u << amd_table_order)) {
                slot = endpoint.next_slot++;
                return true;
            }
        }
        return false;
    }
    if (!message_address(next_message_slot_))
        return false;
    slot = next_message_slot_++;
    return true;
}

uint32_t Engine::message_address(unsigned slot) const {
    if (!healthy() || !interrupt_ready_ ||
        slot >= (scope_.vendor == Vendor::amd ? (1u << amd_table_order)
                                              : intel_table_entries - message_base_)) {
        return 0;
    }
    const auto index = message_base_ + slot;
    return scope_.vendor == Vendor::amd
               ? 0xfee00000u
               : 0xfee00018u | ((index & 0x7fff) << 5) | ((index & 0x8000) >> 13);
}

uint16_t Engine::message_data(unsigned slot) const {
    return scope_.vendor == Vendor::amd ? slot : 0;
}

bool Engine::prepare_ioapic(uint16_t source, unsigned pin, uint32_t destination, uint8_t vector,
                            bool level, irq::PreparedRoute& result) {
    result = {};
    size_t i = 0;
    while (i < ioapic_count_ && ioapics_[i].requester != source)
        ++i;
    if (i == ioapic_count_ || pin >= ioapics_[i].pins)
        return false;
    if (scope_.vendor == Vendor::intel) {
        if (!interrupt_remapping_active() || (!extended_interrupts_ && destination > 255) ||
            vector < 0x30 || vector >= 0xe0 || !submission_.lock())
            return false;
        const auto index = ioapics_[i].first_pin_entry + pin;
        auto* entry = words(interrupts_) + index * 2;
        Completion token;
        bool okay = admission(2) == QueueSpace::ready;
        if (okay) {
            entry[1] = source | (1u << 18); // Full requester-ID match.
            entry[0] = interrupt_low(destination, vector, level, extended_interrupts_);
            publish(entry, 16);
            okay = command(4, 0) && complete(&token);
        }
        submission_.unlock();
        if (!okay || !wait(token))
            return false;
        result.entry =
            (uint64_t(index & 0x7fff) << 49) | (1ull << 48) | ((index & 0x8000) >> 4) | vector;
        return true;
    }
    if (!healthy() || !interrupt_ready_ || i == ioapic_count_ || pin >= 256 || destination > 255 ||
        vector < 0x30 || vector >= 0xe0 || !submission_.lock()) {
        return false;
    }
    Completion token;
    bool okay = admission(2) == QueueSpace::ready;
    if (okay) {
        auto* entry = reinterpret_cast<uint32_t*>(words(ioapics_[i].table)) + pin;
        *entry = 1 | (level ? 1 << 5 : 0) | (destination << 8) | (uint32_t(vector) << 16);
        publish(entry, 4);
        okay = command((5ull << 60) | source, 0) && complete(&token);
    }
    submission_.unlock();
    if (!okay || !wait(token)) {
        return false;
    }
    result = {pin, true, static_cast<uint8_t>(pin)};
    return true;
}

bool Engine::interrupt(unsigned slot, uint16_t requester, uint32_t destination, uint8_t vector,
                       Completion* completion) {
    if (!message_address(slot) || !takeover_ || !takeover_->covers(unit_, requester) ||
        (!extended_interrupts_ && destination > 255) || vector < 0x30 || vector >= 0xe0) {
        return false;
    }
    if (scope_.vendor == Vendor::amd) {
        size_t i = 0;
        while (i < domain_count_ && endpoints_[i].requester != requester) {
            ++i;
        }
        if (i == domain_count_ || !endpoints_[i].table) {
            return false;
        }
        auto* entry = reinterpret_cast<uint32_t*>(words(endpoints_[i].table)) + slot;
        if (*entry & 1) {
            return false;
        }
        *entry = 1 | (destination << 8) | (uint32_t(vector) << 16);
        publish(entry, 4);
        return command((5ull << 60) | requester, 0) && complete(completion);
    }
    auto* entry = words(interrupts_) + (message_base_ + slot) * 2;
    if (entry[0] & 1) {
        return false;
    }
    entry[1] = requester | (1 << 18);
    entry[0] = interrupt_low(destination, vector, false, extended_interrupts_);
    publish(entry, 16);
    return command(4, 0) && complete(completion);
}

bool Engine::invalidate_interrupts(uint16_t requester, Completion* completion) {
    if (!healthy() || !interrupt_ready_ || !takeover_ || !takeover_->covers(unit_, requester)) {
        return false;
    }
    return command(scope_.vendor == Vendor::amd ? (5ull << 60) | requester : 4, 0) &&
           complete(completion);
}

bool Engine::remove_interrupt(unsigned slot, uint16_t requester, Completion* completion) {
    if (!message_address(slot) || !takeover_ || !takeover_->covers(unit_, requester)) {
        return false;
    }
    if (scope_.vendor == Vendor::amd) {
        for (size_t i = 0; i < domain_count_; ++i) {
            if (endpoints_[i].requester != requester || !endpoints_[i].table)
                continue;
            auto* entry = reinterpret_cast<uint32_t*>(words(endpoints_[i].table)) + slot;
            if (!(*entry & 1))
                return false;
            *entry = 0;
            publish(entry, 4);
            return command((5ull << 60) | requester, 0) && complete(completion);
        }
        return false;
    }
    auto* entry = words(interrupts_) + (message_base_ + slot) * 2;
    if (!(entry[0] & 1) || uint16_t(entry[1]) != requester)
        return false;
    entry[0] = 0;
    publish(entry, 16);
    return command(4, 0) && complete(completion);
}
}

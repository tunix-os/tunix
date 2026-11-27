#include <kernel/amd_iommu_control.hpp>
#include <kernel/iommu.hpp>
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
    const auto physical = memory::pages.allocate(count, 1, 0, 1ull << 39);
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
    const uint32_t next = (tail_ + 16) & 4095;
    const auto head = read64(intel ? 0x80 : 0x2000);
    if (head >= 4096 || (head & 15) || next == head ||
        __atomic_load_n(&uncertain_, __ATOMIC_ACQUIRE)) {
        return fail();
    }
    auto* entry = words(queue_) + tail_ / 8;
    entry[0] = low;
    entry[1] = high;
    publish(entry, 16);
    tail_ = next;
    write64(intel ? 0x88 : 0x2008, tail_);
    return true;
}

QueueSpace Engine::admission(unsigned descriptors, bool retirement) {
    if (!healthy()) {
        return QueueSpace::invalid;
    }
    const auto space = queue_space(read64(scope_.vendor == Vendor::intel ? 0x80 : 0x2000), tail_,
                                   descriptors, retirement ? 0 : 16);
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

bool Engine::initialize(TakeoverPlan& plan, size_t unit) {
    Scope scope;
    if (registers_.base || !plan.consume(unit, scope) || !scope.registers ||
        (scope.vendor == Vendor::intel && !scope.register_pages) ||
        (scope.vendor == Vendor::amd && scope.register_pages != 4)) {
        return false;
    }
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
        const auto extended = read64(0x10);
        const unsigned fault_end =
            ((capability_ >> 24) & 1023) * 16 + (((capability_ >> 40) & 255) + 1) * 16;
        // Legacy 39/48-bit second-stage tables and queued invalidation with both
        // read/write drains. Reject unsupported hardware before publication.
        intel_aw_ = capability_ & (1 << 10) ? 2 : capability_ & (1 << 9) ? 1 : 0;
        if (!intel_aw_ || !(extended & 2) ||
            (capability_ & (3ull << 54)) != (3ull << 54) ||
            fault_end > scope.register_pages * 4096u) {
            return fail();
        }
    }
    directory_ = allocate(intel ? 1 : 512);
    queue_ = allocate();
    completion_ = allocate();
    events_ = intel ? 0 : allocate();
    blocked_ = intel ? 0 : allocate();
    if (!directory_ || !queue_ || !completion_ || (!intel && (!events_ || !blocked_))) {
        return fail(); // All allocations stay charged to this failed engine.
    }
    if (const auto* dma = plan.preserved(unit)) {
        if (!intel || !preserved_tables_.build({nullptr, [](void*, TablePage& page) {
                const auto physical = allocate();
                if (!physical)
                    return false;
                page = {physical, words(physical)};
                return true;
            }}, dma->ranges, dma->count, intel_aw_ + 2))
            return fail();
        const auto bus = dma->requester >> 8;
        contexts_[bus] = allocate();
        if (!contexts_[bus])
            return fail();
        auto* context = words(contexts_[bus]) + (dma->requester & 255) * 2;
        context[1] = (uint64_t(next_domain_++) << 8) | intel_aw_;
        context[0] = preserved_tables_.root() | 1;
        words(directory_)[bus * 2] = contexts_[bus] | 1;
        // Publish every leaf and intermediate page before RTADDR/SRTP/TE.
        // Other root/context entries remain absent: no broad identity domain.
        for (size_t i = 0; i < preserved_tables_.count(); ++i)
            publish(preserved_tables_.page(i)->words, 4096);
        publish(words(contexts_[bus]), 4096);
        publish(words(directory_), 4096);
        preserved_requester_ = true;
        preserved_id_ = dma->requester;
    }
    if (intel) {
        write32(0x38, 1u << 31); // Fault interrupt masked; D3 polls bounded records.
        write64(0x20, directory_);
        write32(0x18, 1u << 30);
        if (!wait32(0x1c, 1u << 30, 1u << 30)) {
            return false;
        }
        write64(0x90, queue_); // 128-bit descriptors, 256 entries.
        write64(0x88, 0);
        write32(0x18, 1u << 26);
        if (!wait32(0x1c, 1u << 26, 1u << 26) || !command(0x11, 0) || !command(0xd2, 0) ||
            !complete()) {
            return false;
        }
        write32(0x18, (1u << 31) | (1u << 26));
        if (!wait32(0x1c, 1u << 31, 1u << 31)) {
            return false;
        }
    } else {
        auto* dt = words(directory_);
        for (size_t i = 0; i < 65536; ++i) {
            dt[i * 4] = blocked_ | amd_rw | (3 << 9) | 3; // Empty paging root: reject all DMA.
        }
        publish(dt, 512 * 4096);
        write64(0x00, directory_ | 511);
        write64(0x08, queue_ | (8ull << 56));
        write64(0x10, events_ | (8ull << 56));
        write64(0x20, 0); // No exclusion/bypass range.
        write64(0x28, 0);
        write64(0x2000, 0);
        write64(0x2008, 0);
        write64(0x2010, 0);
        write64(0x2018, 0);
        write64(0x18, amd_modes | 1 | (1 << 2) | (1 << 12));
        if (!wait32(0x2020, (1 << 3) | (1 << 4), (1 << 3) | (1 << 4))) {
            return false;
        }
        // Populate no bypass entries. Invalidate the complete finite requester
        // space before any bus master is enabled, in bounded queue batches.
        for (uint32_t requester = 0; requester < 65536; ++requester) {
            if (!command((2ull << 60) | requester, 0) ||
                ((requester & 127) == 127 && !complete())) {
                return false;
            }
        }
    }
    if (intel) {
        console::printf("iommu: VT-d registers=%x GSTS=%x RTADDR=%x preserved=%u requester=%x\n",
                        scope_.registers, uint64_t(read32(0x1c)), read64(0x20),
                        uint64_t(preserved_requester_), uint64_t(preserved_id_));
        console::printf("iommu: VT-d second-stage address width=%u levels=%u\n",
                        intel_aw_ == 2 ? 48u : 39u, intel_aw_ + 2);
    }
    ready_ = true;
    console::printf("iommu: %s blocked default; queued completion verified\n",
                    intel ? "VT-d" : "AMD-Vi");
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

bool Engine::attach(Domain& domain, uint16_t requester, unsigned leaf_pages) {
    if (!healthy() || interrupt_ready_ || !takeover_ || !takeover_->covers(unit_, requester) ||
        domain.id || !leaf_pages || leaf_pages > 8 || domain_count_ == 8 ||
        (preserved_requester_ && requester == preserved_id_)) {
        return false;
    }
    for (size_t i = 0; i < domain_count_; ++i) {
        if (requesters_[i] == requester) {
            return false; // Aliased functions cannot acquire separate domains.
        }
    }
    const bool intel = scope_.vendor == Vendor::intel;
    const unsigned pages = 2 + leaf_pages + unsigned(intel && intel_aw_ == 2);
    const auto tables = allocate(pages);
    if (!tables) {
        return false;
    }
    domain = {tables, next_domain_++, requester, false, leaf_pages};
    requesters_[domain_count_++] = requester;
    auto* root = words(tables);
    root[0] = (tables + 4096) | (intel ? 3 : amd_rw | (2 << 9) | 1);
    for (unsigned i = 0; i < leaf_pages; ++i)
        root[512 + i] = (tables + (2 + i) * 4096) | (intel ? 3 : amd_rw | (1 << 9) | 1);
    // A fourth-level Intel root follows the entire bounded leaf array; default
    // one-leaf domains preserve the original layout and 2-MiB authority ceiling.
    if (intel && intel_aw_ == 2)
        root[(2 + leaf_pages) * 512] = tables | 3;
    publish(root, pages * 4096);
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
    auto* leaves = words(domain.tables + 8192);
    for (unsigned i = 0; i < domain.leaf_pages * 512; ++i)
        leaves[i] = 0;
    publish(leaves, domain.leaf_pages * 4096);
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
    return (read64(0x2020) & 1) || read64(0x2018) != __atomic_load_n(&event_head_, __ATOMIC_ACQUIRE);
}

bool Engine::map(Domain& domain, uint64_t iova, uint64_t physical, bool read, bool write,
                 Completion* completion) {
    if (!healthy() || !domain.attached || !domain.id || !physical || physical >= (1ull << 39) ||
        !iova || iova >= domain.arena_bytes() || ((iova | physical) & 4095) || (!read && !write)) {
        return false;
    }
    auto* entry = words(domain.tables + 8192) + iova / 4096;
    if (*entry) {
        return false;
    }
    const auto permissions = uint64_t(read) | (uint64_t(write) << 1);
    *entry = physical | (scope_.vendor == Vendor::intel ? permissions : (permissions << 61) | 1);
    publish(entry, 8);
    return invalidate(domain, completion);
}

bool Engine::unmap(Domain& domain, uint64_t iova, Completion* completion) {
    if (!healthy() || !domain.attached || !iova || iova >= domain.arena_bytes() || (iova & 4095)) {
        return false;
    }
    auto* entry = words(domain.tables + 8192) + iova / 4096;
    if (!*entry) {
        return false;
    }
    *entry = 0;
    publish(entry, 8);
    return invalidate(domain, completion);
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
        const unsigned records = ((capability_ >> 40) & 255) + 1;
        const unsigned base = ((capability_ >> 24) & 1023) * 16;
        for (unsigned i = 0; i < records; ++i) {
            const auto high = read64(base + i * 16 + 8);
            if (!(high & (1ull << 63))) {
                continue;
            }
            if (count == capacity) {
                if (!overflow) {
                    return fail();
                }
                *overflow = true;
                write64(base + i * 16 + 8, 1ull << 63);
                continue;
            }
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
        if (tail >= 4096 || (tail & 15)) {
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
            head = (head + 16) & 4095;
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
constexpr unsigned vectors_per_cpu = 2 * (0xe0 - 0x30);

uint64_t interrupt_low(uint32_t destination, uint8_t vector, bool level) {
    // Compatibility destination encoding in IRTE (IRTA.EIME=0).
    return (uint64_t(destination) << 40) | (uint64_t(vector) << 16) | (level ? 1 << 4 : 0) | 1;
}
}

bool Engine::enable_interrupts(const uint16_t* sources, size_t count) {
    if (!healthy() || interrupts_ || count > acpi::Platform::max_io_apics ||
        (count && !sources) || (scope_.vendor == Vendor::intel && count > 1)) {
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
            dt[i * 4 + 2] = 1;
        }
        for (size_t i = 0; i < domain_count_; ++i) {
            amd_interrupts_[i] = allocate();
            if (!amd_interrupts_[i]) {
                return fail();
            }
            dt[requesters_[i] * 4 + 2] = amd_interrupts_[i] | (2ull << 60) | (6 << 1) | 1;
        }
        // Pins are local to a controller. Two controllers may both use pin 9
        // without sharing an IRTE. Never alias a PCI message bank either.
        for (size_t i = 0; i < count; ++i) {
            auto& dte = dt[sources[i] * 4 + 2];
            if (dte != 1)
                return fail();
            const auto table = i ? allocate() : interrupts_;
            if (!table)
                return fail();
            ioapics_[i] = {table, sources[i]};
            dte = table | (2ull << 60) | (8 << 1) | 1;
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
    const auto cpus = count ? smp::online_count() : 0;
    ioapic_count_ = count;
    if (count)
        ioapics_[0].requester = sources[0];
    message_base_ = cpus * vectors_per_cpu;
    unsigned entries = 256, size = 7;
    while (entries < message_base_ + 64) {
        entries *= 2;
        ++size;
    }
    interrupts_ = allocate(entries / 256);
    if (!interrupts_) {
        return false;
    }
    auto* table = words(interrupts_);
    for (unsigned cpu = 0; cpu < cpus; ++cpu) {
        const auto destination = x86::cpu_at({cpu}).apic_id.value;
        if (destination > 255) {
            return false;
        }
        for (unsigned level = 0; level < 2; ++level) {
            for (unsigned vector = 0x30; vector < 0xe0; ++vector) {
                const auto index = cpu * vectors_per_cpu + level * 176 + vector - 0x30;
                table[index * 2 + 1] = sources[0] | (1 << 18); // SVT=SID, SQ=all bits.
                table[index * 2] = interrupt_low(destination, vector, level);
            }
        }
    }
    publish(table, entries * 16);
    write64(0xb8, interrupts_ | size);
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

bool Engine::ioapic_entry(uint32_t destination, uint8_t vector, bool level, uint64_t& entry) const {
    if (scope_.vendor != Vendor::intel || !healthy() || !interrupt_ready_ || !ioapic_count_ ||
        vector < 0x30 || vector >= 0xe0) {
        return false;
    }
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        if (x86::cpu_at({cpu}).apic_id.value == destination) {
            const auto index = cpu * vectors_per_cpu + unsigned(level) * 176 + vector - 0x30;
            // Remappable IOAPIC RTE: format bit 48, index[14:0] at 63:49.
            entry = (uint64_t(index) << 49) | (1ull << 48);
            return true;
        }
    }
    return false;
}

uint32_t Engine::message_address(unsigned slot) const {
    if (!healthy() || !interrupt_ready_ || slot >= 64) {
        return 0;
    }
    return scope_.vendor == Vendor::amd ? 0xfee00000u : 0xfee00018u | ((message_base_ + slot) << 5);
}

uint16_t Engine::message_data(unsigned slot) const {
    return scope_.vendor == Vendor::amd ? slot : 0;
}

bool Engine::prepare_ioapic(uint16_t source, unsigned pin, uint32_t destination, uint8_t vector, bool level,
                            irq::PreparedRoute& result) {
    result = {};
    if (scope_.vendor == Vendor::intel) {
        if (!ioapic_count_ || source != ioapics_[0].requester ||
            !ioapic_entry(destination, vector, level, result.entry)) {
            return false;
        }
        result.entry |= vector;
        return true;
    }
    size_t i = 0;
    while (i < ioapic_count_ && ioapics_[i].requester != source)
        ++i;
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
        destination > 255 || vector < 0x30 || vector >= 0xe0) {
        return false;
    }
    if (scope_.vendor == Vendor::amd) {
        size_t i = 0;
        while (i < domain_count_ && requesters_[i] != requester) {
            ++i;
        }
        if (i == domain_count_ || !amd_interrupts_[i]) {
            return false;
        }
        auto* entry = reinterpret_cast<uint32_t*>(words(amd_interrupts_[i])) + slot;
        if (*entry & 1) {
            return false;
        }
        message_entries_[slot] = amd_interrupts_[i] + slot * 4;
        *entry = 1 | (destination << 8) | (uint32_t(vector) << 16);
        publish(entry, 4);
        return command((5ull << 60) | requester, 0) && complete(completion);
    }
    auto* entry = words(interrupts_) + (message_base_ + slot) * 2;
    if (entry[0] & 1) {
        return false;
    }
    entry[1] = requester | (1 << 18);
    entry[0] = interrupt_low(destination, vector, false);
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

bool Engine::remove_interrupt(unsigned slot, Completion* completion) {
    if (!message_address(slot)) {
        return false;
    }
    if (scope_.vendor == Vendor::amd) {
        if (!message_entries_[slot]) {
            return false;
        }
        auto* entry = static_cast<uint32_t*>(memory::physical_pointer({message_entries_[slot]}));
        *entry = 0;
        publish(entry, 4);
        for (size_t i = 0; i < domain_count_; ++i) {
            if ((message_entries_[slot] & ~4095ull) == amd_interrupts_[i]) {
                return command((5ull << 60) | requesters_[i], 0) && complete(completion);
            }
        }
        return fail();
    }
    auto* entry = words(interrupts_) + (message_base_ + slot) * 2;
    entry[0] = 0;
    publish(entry, 16);
    return command(4, 0) && complete(completion);
}
}

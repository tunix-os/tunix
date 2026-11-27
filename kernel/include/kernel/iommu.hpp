#pragma once
#include <kernel/iommu_scope.hpp>
#include <kernel/iommu_takeover.hpp>
#include <kernel/iommu_queue.hpp>
#include <kernel/iommu_reserved_tables.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/wait.hpp>
#include <kernel/irq.hpp>
#include <kernel/iommu_fault_intake.hpp>

namespace kernel::iommu {
// Initial laboratory control plane: externally serialized table/queue owner.
// Fault intake has separate external serialization and may run while commands
// wait; uncertainty is an atomic, irreversible latch. Published allocations
// survive failure; an uncertain engine cannot authorize reclamation.
struct Domain {
    uint64_t tables = 0;
    uint16_t id = 0, requester = 0;
    bool attached = false;
    unsigned leaf_pages = 1; ///< Immutable admitted arena, 2 MiB per leaf page.
    uint64_t arena_bytes() const { return uint64_t(leaf_pages) << 21; }
};

struct Fault {
    uint64_t address;
    uint16_t requester, reason;
    bool write;
};

class Engine {
public:
    // Kernel-owned marker in the boot-long, monotonically fenced completion
    // stream. A later marker subsumes earlier commands in the same batch.
    // Keep the grant's Pending enrollment through wait(); timeout is not reuse.
    class Completion {
    public:
        Completion() = default;
        Completion(const Completion&) = delete;
        Completion& operator=(const Completion&) = delete;

    private:
        friend class Engine;
        const Engine* owner_ = nullptr;
        uint32_t sequence_ = 0;
    };

    Engine() = default;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    bool initialize(TakeoverPlan&, size_t unit);
    // Boot enrollment must finish before enable_interrupts provisions source tables.
    bool attach(Domain&, uint16_t requester, unsigned leaf_pages = 1);

    // Firmware-resolved cross-unit callers retain segment and engine identity.
    // A numeric requester ID alone is local to its engine, not globally unique.
    bool attach(Domain& domain, const Scope& source, unsigned leaf_pages = 1) {
        return matches(source) && attach(domain, source.requester, leaf_pages);
    }

    // Caller proved the old device generation quiescent and CPU/IRQ/DMA retirement.
    bool prepare(Domain&, Completion* = nullptr);
    bool configure_fault_interrupt(uint8_t vector, uint32_t destination);
    void mask_fault_interrupt(); // Short IRQ-safe register transaction; never sleeps.
    bool unmask_fault_interrupt();
    bool fault_pending() const;

    // One unit consumer brackets log removal through ownership attribution.
    // A newer IRQ epoch prevents an older drain from clearing the active latch.
    uint64_t begin_fault_intake();
    bool end_fault_intake(uint64_t observed);
    bool fault_intake_active() const { return fault_intake_.active(); }

    bool map(Domain&, uint64_t iova, uint64_t physical, bool read, bool write,
             Completion* = nullptr);
    bool unmap(Domain&, uint64_t iova, Completion* = nullptr);
    bool block(Domain&, Completion* = nullptr);
    // Submission/table mutation remains externally serialized. Wait owns no
    // submission lock and can overlap unrelated domains and fault intake.
    bool wait(Completion&);
    // Under submission serialization, reserve capacity for a whole batch before
    // table mutation. Normal work leaves 16 slots for the two runtime grants'
    // containment batches (at most five descriptors each). Busy is retryable.
    QueueSpace admission(unsigned descriptors, bool retirement = false);
    // Optional overflow reporting requires whole-unit containment by the caller.
    bool faults(Fault*, size_t capacity, size_t& count, bool* overflow = nullptr);
    // Intel uses one immutable source bank. AMD uses one mutable table per source.
    // PCI messages use separate entries with full requester-ID validation.
    // A PCI-only unit has no IOAPIC scope and must not receive fabricated entries.
    bool enable_interrupts(const uint16_t* sources, size_t count);
    bool interrupt(unsigned slot, uint16_t requester, uint32_t destination, uint8_t vector,
                   Completion* = nullptr);

    bool interrupt(unsigned slot, const Scope& source, uint32_t destination, uint8_t vector,
                   Completion* completion = nullptr) {
        return matches(source) &&
               interrupt(slot, source.requester, destination, vector, completion);
    }

    bool remove_interrupt(unsigned slot, Completion* = nullptr);
    // Refresh cached interrupt translations without changing a live entry.
    bool invalidate_interrupts(uint16_t requester, Completion* = nullptr);
    bool ioapic_entry(uint32_t destination, uint8_t vector, bool level, uint64_t&) const;
    uint32_t message_address(unsigned slot) const;
    uint16_t message_data(unsigned slot) const;
    bool prepare_ioapic(uint16_t source, unsigned pin, uint32_t destination, uint8_t vector, bool level,
                        irq::PreparedRoute&);

    // Shared by device batches and sleepable IRQ preparation. Submit while
    // held, then release before waiting on the owned completion token.
    thread::Mutex& submission_mutex() {
        return submission_;
    }

    bool healthy() const {
        return ready_ && !__atomic_load_n(&uncertain_, __ATOMIC_ACQUIRE);
    }

    bool interrupt_remapping_active() const {
        return healthy() && interrupt_ready_;
    }

    // Caller holds engine control serialization. Covers consumed whole-unit
    // handoff and requester aliases, not merely a firmware-table match.
    bool covers(uint64_t epoch, uint16_t segment, uint16_t requester) const {
        return interrupt_remapping_active() && takeover_ && takeover_->epoch() == epoch &&
               scope_.segment == segment && takeover_->covers(unit_, requester);
    }

    Vendor vendor() const {
        return scope_.vendor;
    }

private:
    bool matches(const Scope& source) const {
        return source.segment == scope_.segment && source.vendor == scope_.vendor &&
               source.registers == scope_.registers && source.unit_id == scope_.unit_id;
    }

    Scope scope_{};
    TakeoverPlan* takeover_ = nullptr;
    size_t unit_ = 0;
    uint64_t interrupts_ = 0;
    thread::Mutex submission_;
    uint64_t amd_interrupts_[8]{}, message_entries_[64]{};
    struct InterruptSource {
        uint64_t table;
        uint16_t requester;
    };
    InterruptSource ioapics_[acpi::Platform::max_io_apics]{};
    size_t ioapic_count_ = 0;
    unsigned message_base_ = 0;
    bool interrupt_ready_ = false;

    memory::DeviceMapping registers_{};
    uint64_t directory_ = 0, queue_ = 0, completion_ = 0, events_ = 0, blocked_ = 0;
    uint64_t contexts_[256]{};
    ReservedTables preserved_tables_;
    bool preserved_requester_ = false;
    uint16_t preserved_id_ = 0;
    uint32_t tail_ = 0, sequence_ = 0, event_head_ = 0;
    uint16_t next_domain_ = 1;
    uint16_t requesters_[8]{};
    size_t domain_count_ = 0;
    uint64_t capability_ = 0;
    unsigned intel_aw_ = 0; // Legacy context AW: 1 = 39 bits, 2 = 48 bits.
    uint64_t intel_root(const Domain& domain) const {
        return domain.tables + (intel_aw_ == 2 ? (2 + domain.leaf_pages) * 4096 : 0);
    }
    bool ready_ = false, uncertain_ = false;
    SpinLock fault_control_; ///< Short mask/rearm MMIO and attribution-epoch exclusion.
    FaultIntake fault_intake_;
    uint32_t read32(unsigned) const;
    uint64_t read64(unsigned) const;
    void write32(unsigned, uint32_t);
    void write64(unsigned, uint64_t);
    bool wait32(unsigned, uint32_t mask, uint32_t value);
    bool command(uint64_t, uint64_t);
    bool complete(Completion* = nullptr);
    bool invalidate(const Domain&, Completion* = nullptr);
    bool fail();
};
}

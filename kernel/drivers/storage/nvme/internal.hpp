#pragma once
#include <kernel/scratch.hpp>
#include <kernel/storage_profile.hpp>
#include <kernel/nvme.hpp>
#include <kernel/nvme_protocol.hpp>
#include <kernel/block_device.hpp>
#include <kernel/device_admission.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/irq.hpp>
#include <kernel/wait.hpp>
#include <kernel/power.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/heap.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/drivers/handoff.hpp>
#include <kernel/nvme_write_window.hpp>

namespace kernel::nvme::detail {
constexpr uint64_t command_timeout = 5000000000ull;
constexpr unsigned io_depth = 32, slot_pages = 17;
struct Controller;
struct Namespace;

struct Pending {
    memory::ScratchAllocation staging{}; ///< CPU-only snapshot/result, owned through ticket release.
    block::Request request{};
    uint64_t generation = 0;
    uint64_t profile_queued = 0;
    unsigned profile_bank = 0;
};

/** One namespace's ordering and retained request state, shared across queues. */
struct Namespace {
    Controller* controller = nullptr;
    uint32_t id = 0;
    NamespaceIdentity identity;
    WriteWindow writes; ///< Closed until the explicit persistence probe verifies its partition.
    block::Queue* ledger = nullptr; ///< One flush barrier shared by every hardware queue.
    thread::Mutex mutex;
    thread::WaitQueue changed;
    uint64_t sequence = 0;
    Pending pending[block::Queue::capacity]{};
    memory::PageAllocation reserve[block::Queue::reserve]{};
};

struct Flight {
    Namespace* ns = nullptr; ///< Non-null until known completion; retained on containment.
    block::Ticket ticket;
    block::Request request;
    uint64_t deadline = 0;
    uint64_t profile_published = 0;
    unsigned profile_bank = 0;
    device::Pending publication; ///< Lifecycle pin distinct from the client's software ticket.
};

/** Queue-affine worker owns CQ consumption and SQ publication after startup. */
struct Queue {
    Controller* controller = nullptr;
    uint16_t id = 0;
    unsigned depth = 0;
    QueueState ring;
    memory::PageAllocation dma{}; ///< SQ/CQ, then prepaid per-CID PRP lists and data windows.
    uint64_t iova = 0;
    irq::Message irq;
    thread::WaitQueue event;
    uint64_t sequence = 0;
    uint32_t table_offset = 0;
    uint64_t interrupts = 0; ///< IRQ evidence, independent of software wakeups.
    unsigned remap_slot = 0;
    Flight flights[max_queue_depth]{};
};

/** Boot-long resources. Failure never implies permission to free or reassign them. */
struct Controller {
    size_t index = 0, ordinal = 0, bar_bytes = 0;
    uint64_t physical = 0, next_iova = 4096;
    memory::DeviceMapping mmio{}, config{};
    device::ResourceToken resource;
    power::Controller power;
    device::GroupLease group;
    device::Lifecycle lifetime{{0x4e564d45, 1}};
    device::Pending setup;
    SpinLock state;
    iommu::Scope source;
    iommu::Engine* engine = nullptr;
    iommu::Domain domain;
    Capability capability;
    ControllerIdentity identity;
    Queue admin, io[max_io_queues];
    Namespace namespaces[max_namespaces];
    memory::PageAllocation identify{};
    uint64_t identify_iova = 0;
    unsigned namespace_count = 0, queue_count = 0;
    bool failed = false, live = false, stopping = false;
    bool physical_readonly = false; ///< Exact-board authority; writes require the explicit probe window.
#if TUNIX_NVME_TEST
    bool deny_staging = false;
    bool corrupt_completion = false;
#endif
};

extern Controller* controllers[max_controllers];
extern unsigned controller_count;
uint32_t read(Controller&, uint32_t);
void write(Controller&, uint32_t, uint32_t);
bool failed(const Controller&);
bool dma(Controller&, unsigned pages, memory::PageAllocation&, uint64_t&);
bool admin(Controller&, Command&, uint32_t* result = nullptr);
bool initialize(Controller&);
bool start_io(Controller&);
bool publish_devices(Controller&);
bool stop(Controller&);
void worker(void*);
void notify(Namespace&);

struct Lock {
    thread::Mutex& mutex;

    explicit Lock(thread::Mutex& m) : mutex(m) {
        storage_profile::Scope profile(storage_profile::Phase::nvme_lock);
        if (!mutex.lock())
            debug::panic("nvme", "invalid mutex context");
    }

    ~Lock() {
        mutex.unlock();
    }
};
}

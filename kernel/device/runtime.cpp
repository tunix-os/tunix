// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_runtime.hpp>
#include <kernel/device_tree.hpp>
#include <kernel/retained_display.hpp>
#include <kernel/display_surface.hpp>
#include <kernel/render_allocation.hpp>
#include <tunix/render_image.h>
#include <tunix/render_memory.h>
#include <kernel/debug.hpp>
#include <kernel/storage_faults.hpp>
#include <kernel/device_contract.hpp>
#include <kernel/device_event.hpp>
#include <tunix/display_metadata.h>
#include <kernel/device_message.hpp>
#include <kernel/edu_policy.hpp>
#include <kernel/device_provider.hpp>
#include <tunix/audio_device.h>
#include <kernel/pci_acquisition.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/irq.hpp>
#include <kernel/apic.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/clock.hpp>
#include <kernel/console.hpp>
#include <kernel/folio.hpp>
#include <kernel/heap.hpp>
#include <kernel/poll.hpp>
#include <tunix/device_regions.h>

#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::device {
constinit RetainedDisplays retained_displays;

namespace {
static_assert(sizeof(tunix_device_request) == 120);
static_assert(sizeof(tunix_device_catalog) == 96);
struct Grant;

struct Controller {
    iommu::Engine* engine = nullptr;
    thread::Mutex faults;
    OwnedArray<iommu::Fault> fault_buffer; ///< Serialized by faults, including grant retirement.
    SpinLock hardware; // Unit-failure latch versus bus-master enable; no waits/RPCs.
    bool failed = false, work_pending = false, faults_pending = false;
    thread::WaitQueue work_queue;
    irq::Message fault_message;
#if TUNIX_IOMMU_QUEUE_TEST
    iommu::Engine::Completion pressure_completion;
    uint64_t pressure_generation = 0;
    unsigned pressure_round = 0;
    bool pressure_pending = false;
#endif
};

struct Device {
    const Provider* provider = nullptr;
    DeviceLimits limits{}; // Device geometry, narrowed from the provider policy before publication.
    QueueGeometry queues;

    ~Device() {
        memory::deallocate(queues.transport);
    }

    uint64_t record = 0;
    bool firmware_display = false;
    bool denial_reported = false; // Bounded boot-long diagnostic, controller submission held.
    iommu::Domain* domain = nullptr;
    Controller* controller = nullptr; // Immutable, boot-owned engine binding.
    memory::DeviceMapping config{}, mmio{}, message_table{};
    uint64_t physical = 0;
    volatile uint16_t* command = nullptr;
    unsigned message_slot = 0;
    MessageRegisters message_registers;
    irq::Message message;
    Grant* grant = nullptr;  // Membership owns a reference under catalog_lock.
    Grant* routed = nullptr; // Release/acquire publication; retained through message retirement.
    bool cleanup_pending = false;
    thread::WaitQueue cleanup_queue;
};

enum class GpuUse { scanout, transfer, staging };

struct GpuBacking {
    OwnedArray<uint64_t> frames;
    user::DeviceCharge charge;
    GpuBacking* next{};
    GpuUse use{};
    uint64_t identity{}, offset{}, bytes{};
    uintptr_t address{};
};

struct Grant {
    explicit Grant(uint64_t generation, unsigned index)
        : lifecycle({generation, 1}), device(index), generation(generation) {
        queue_events.waiter_counter(&queue_waiters);
    }

    unsigned references = 1;
    unsigned reason = TUNIX_DEVICE_REASON_NONE;
    thread::Mutex control;
    Lifecycle lifecycle;
    GroupLease group;
    GroupAuthority authority;
    Pending publication;
    unsigned device;
    bool revoked = false, consumed = false, prepared = false, routed = false;
    bool retired = false, io_started = false;
    user::Process* owner = nullptr;         // Owning pin, detached after CPU retirement.
    user::Process* service_owner = nullptr; // Separate pin through final grant reclamation.
    user::DeviceCharge service_charge;
    uint64_t incarnation = 0, image = 0;
    user::Space* space = nullptr;
    uint64_t physical = 0;
    OwnedArray<uint64_t> dma_frames; ///< Scatter backing for IOMMU-addressed device arenas.
    display_surface::Offer* surfaces{};
    display_surface::Offer* transfers{};
    display_surface::Offer* windows{};
    GpuBacking* gpu_backing{};
    render_allocation::Allocation* render_objects{};
    OwnedArray<uintptr_t> registers;
    uintptr_t arena = 0;
    SpinLock event_lock;
    // Published control snapshot; lifecycle/backing mutations remain under control.
    // IRQ arming, activation and revoke serialize under this short local lock.
    const uint64_t generation;
    unsigned status_phase = TUNIX_DEVICE_PREPARING;
    uint64_t status_bytes = 0;
    bool event_active = false;
    Event event;
    ipc::PollSource events;
    // On a shared display vector the queue owner waits on the IRQ fd. The
    // dispatcher polls the operating fd only as a standby when that queue
    // is idle. Both observe the very same level and rearm under one mutex.
    ipc::PollSource queue_events;
    uint32_t queue_waiters{};

    void notify_irq(bool shared_display) {
        // poll enrolls before checking readiness. After publication a new
        // waiter observes the pending level without needing this wakeup.
        if (shared_display && __atomic_load_n(&queue_waiters, __ATOMIC_ACQUIRE))
            queue_events.notify();
        else
            events.notify();
    }

    void notify_lifecycle() {
        events.notify();
        queue_events.notify();
    }
};
enum class Kind { bootstrap, manager, supervisor, ticket, operating, interrupt };

struct Handle {
    Kind kind;
    Grant* grant;
    uint64_t record = 0; // Immutable manager view: zero is the bootstrap's candidate set.
};

constinit OwnedArray<Device> devices;
const acpi::IoFirmware* runtime_io;
constinit OwnedArray<Controller> controllers;
unsigned controller_count;
thread::Mutex group_control; // One externally serialized index for the complete catalog.
SpinLock catalog_lock;
user::Process* manager;
uint64_t manager_image, generation;
uint64_t retained;
uint64_t arena_bytes, fault_records;
bool manager_consumed, manager_dead, initialized;
thread::WaitQueue cpu_retired;

class Lock {
public:
    explicit Lock(thread::Mutex& mutex) : mutex_(mutex) {
        if (!mutex_.lock()) {
            debug::panic("device", "control lock outside thread context");
        }
    }

    ~Lock() {
        mutex_.unlock();
    }

private:
    thread::Mutex& mutex_;
};

using Bsp = thread::BspControlScope;

void wake_worker(Controller& c) {
    __atomic_store_n(&c.work_pending, true, __ATOMIC_RELEASE);
    c.work_queue.wake_one();
}

void retain(Grant& g) {
    __atomic_add_fetch(&g.references, 1u, __ATOMIC_RELAXED);
}

void put(Grant* g) {
    if (!g || __atomic_sub_fetch(&g->references, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    if (g->physical || g->dma_frames.size || g->registers.size || g->space || g->owner ||
        g->publication.enrolled() || g->group.held()) {
        debug::panic("device", "premature grant reclamation");
    }
    {
        LockedIrq guard(catalog_lock);
        --retained;
    }
    auto* service_owner = g->service_owner;
    if (service_owner) {
        user::service_release_charge(g->service_charge);
    }
    g->~Grant();
    memory::deallocate(g);
    if (service_owner) {
        user::put(*service_owner);
    }
}

void revoke(Grant& g, unsigned reason = TUNIX_DEVICE_REASON_REVOKED) {
    unsigned unset = TUNIX_DEVICE_REASON_NONE;
    __atomic_compare_exchange_n(&g.reason, &unset, reason, false, __ATOMIC_RELEASE,
                                __ATOMIC_RELAXED);
    {
        LockedIrq guard(g.event_lock);
        __atomic_store_n(&g.revoked, true, __ATOMIC_RELEASE);
        // Hardware teardown owns masking. Closing event admission under the same
        // lock as ARM guarantees no later ARM can enable a retiring source.
        g.event_active = false;
    }
    g.notify_lifecycle();
    auto& d = devices[g.device];
    __atomic_store_n(&d.cleanup_pending, true, __ATOMIC_RELEASE);
    d.cleanup_queue.wake_one();
}

bool dying(const user::Process& p) {
    return __atomic_load_n(&p.dying, __ATOMIC_ACQUIRE);
}

bool manager_is(const user::Process& p) { // catalog_lock held; unit admission is separate.
    return manager == &p && !manager_dead && !dying(p) &&
           manager_image == __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE);
}

bool owner_is(const Grant& g, const user::Process& p) { // catalog_lock held
    return g.owner == &p && g.incarnation == p.incarnation &&
           g.image == __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE) && !dying(p);
}

bool admission(const Grant& g) {
    return !__atomic_load_n(&devices[g.device].controller->failed, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&g.revoked, __ATOMIC_ACQUIRE) && (g.service_owner || !manager_dead);
}

volatile uint32_t* regs(Device& d) {
    return static_cast<volatile uint32_t*>(d.mmio.base);
}

// Resolve a policy-relative register window against retained boot ownership.
// Firmware-only handoffs currently attest only their primary register BAR.
bool register_window(const Device& d, const RegisterRegion& region, uint64_t epoch,
                     uint64_t& address) {
    uint64_t base = d.physical, bytes = d.provider->register_bytes;
    if (d.provider->retained_firmware) {
        if (region.bar != d.provider->register_bar)
            return false;
    } else {
        const auto* acquired = pci::retained_acquisition(epoch, d.record);
        if (!acquired)
            return false;
        const auto& function = pci::platform_inventory().functions[d.record - 1];
        if (!pci::assigned_memory_bar(function, region.bar, base))
            return false;
        bytes = 0;
        for (size_t i = 0; i < acquired->count; ++i) {
            const auto& bar = acquired->extents[i];
            if (!bar.io && bar.index == region.bar && bar.range.begin == base)
                bytes = bar.range.end - bar.range.begin;
        }
    }
    if (region.offset > bytes || region.bytes > bytes - region.offset)
        return false;
    address = base + region.offset;
    return true;
}

bool review_member(void* context, uint64_t record, const pci::Function& f,
                   const pci::CatalogRecord& entry, const GroupAuthority& authority,
                   const DeviceLimits& requested, bool, UnitIdentity& output) {
    auto& c = *static_cast<Controller*>(context);
    Device* device = nullptr;
    for (auto& d : devices) {
        if (d.record == record) {
            device = &d;
        }
    }
    if (!device || device->controller != &c || authority.policy != device->provider->policy) {
        return false;
    }
    const auto& policy = *device->provider->policy;
    if (!matches(policy, f) || !within(requested, device->limits) ||
        !within(device->limits, requested) || __atomic_load_n(&c.failed, __ATOMIC_ACQUIRE) ||
        !c.engine->covers(authority.epoch, f.address.segment, entry.requester)) {
        return false;
    }
    if (device->domain->requester != entry.requester || device->domain->attached ||
        (*device->command & 4) || !device->message_registers.masked() ||
        !device->provider->quiescent(regs(*device)))
        return false;
    uint64_t physical_address;
    if (!device->provider->register_address(f, physical_address) ||
        physical_address != device->physical)
        return false;
    if (device->provider->retained_firmware) {
        // Firmware handoff owns every endpoint BAR and its configuration for the
        // boot lifetime. It is not a Q35 acquisition or a synthetic resource
        // token; validate that distinct retained proof explicitly.
        if (!device->provider->retained_firmware(record - 1, physical_address,
                                                 device->provider->register_bytes))
            return false;
    } else {
        const auto* acquired = pci::retained_acquisition(authority.epoch, record);
        if (!acquired || !device->provider->accepts_register_extent(*acquired, physical_address))
            return false;
        for (size_t i = 0; i < acquired->count; ++i) {
            const auto& bar = acquired->extents[i];
            Resource resource;
            if (!pci::platform_resources().inspect(acquired->claims[i], resource) ||
                resource.owner != acquired->owner || resource.kind != ClaimKind::exclusive ||
                !(resource.space == Space{bar.io ? SpaceKind::io : SpaceKind::memory, 0}) ||
                resource.range.begin != bar.range.begin || resource.range.end != bar.range.end)
                return false;
        }
    }
    const auto* config = static_cast<volatile uint32_t*>(device->config.base);
    if (config[0] != (uint32_t(f.device_id) << 16 | f.vendor) || config[2] != f.class_revision) {
        return false;
    }
    if (f.capabilities[pci::msix]) {
        const auto* words = static_cast<volatile uint16_t*>(device->config.base);
        if (words[(f.capabilities[pci::msix] + 2) / 2] & 0x8000) {
            return false;
        }
    }
    for (unsigned i = 0; i < 6; ++i) {
        if (config[4 + i] != f.bars[i]) {
            return false;
        }
    }
    for (size_t i = 0; i < policy.region_count; ++i) {
        uint64_t address;
        if (!register_window(*device, policy.regions[i], authority.epoch, address))
            return false;
    }
    pci::EcamTransport transport{runtime_io->ecam, runtime_io->ecam_count};
    const bool path = pci::verify_catalog_path(pci::platform_catalog(), pci::platform_inventory(),
                                               {&transport, pci::EcamTransport::read, 4096},
                                               authority.epoch, record);
    if (!transport.release()) {
        debug::panic("device", "admission configuration mapping retirement failed");
    }
    if (!path) {
        return false;
    }
    output = {c.engine, authority.epoch};
    return true;
}

void mask(Device& d) {
    d.provider->mask(regs(d));
    d.message_registers.mask();
    if (d.provider->driver_controls_msix) {
        // Some delegated register windows provide indirect access to PCI controls.
        // Mask the alternate PCI source too; do not assume the initial MSI mode
        // stayed immutable while a signed whole-controller driver was running.
        const auto cap = pci::platform_inventory().functions[d.record - 1].capabilities[pci::msix];
        if (cap) {
            auto* control = reinterpret_cast<volatile uint16_t*>(
                static_cast<uint8_t*>(d.config.base) + cap + 2);
            *control = (*control | (1u << 14)) & ~(1u << 15);
            const uint16_t posted = *control;
            (void)posted;
        }
    }
}

bool master(Device& d, bool enable) {
    // Serialize the failed-latch check with fault containment on any CPU.
    // No device wait or remapper RPC is allowed under this short register lock.
    // Indirect own-device writes remain bounded by mapping withdrawal
    // and completed IOMMU blocking during retirement.
    LockedIrq irq(d.controller->hardware);
    if (enable && __atomic_load_n(&d.controller->failed, __ATOMIC_ACQUIRE)) {
        return false;
    }
    *d.command = (*d.command & ~4u) | (1u << 10) | (enable ? 4 : 0);
    if (bool(*d.command & 4u) != enable) {
        debug::panic("device", "bus master control failed");
    }
    return true;
}

[[noreturn]] void uncertain(unsigned line = __builtin_LINE()) {
    block::contain();
    // No backing is released after an unacknowledged translation transaction.
    for (unsigned i = 0; i < controller_count; ++i) {
        {
            LockedIrq hardware(controllers[i].hardware);
            __atomic_store_n(&controllers[i].failed, true, __ATOMIC_RELEASE);
        }
        controllers[i].engine->mask_fault_interrupt();
    }
    for (auto& d : devices) {
        mask(d);
        master(d, false);
    }
    {
        console::Record report;
        report.printf("device: containment stop DMA bytes=%u; bus masters disabled\n",
                      __atomic_load_n(&arena_bytes, __ATOMIC_ACQUIRE));
        report.printf(
            "[panic] device: IOMMU containment uncertain; all backing retained (runtime.cpp:%u)\n",
            uint64_t(line));
    }
    // NMI is unconditionally fatal in Tunix. Stop peers even if they mask normal
    // interrupts; no RPC acknowledgement, locks, or cleanup can precede this halt.
    x86::disable_interrupts();
    (void)apic::send({0}, (3u << 18) | (4u << 8)); // All excluding self, NMI delivery.
    for (;;) {
        asm volatile("hlt");
    }
}

bool idle(Device& d) {
    return d.provider->drain(regs(d));
}

bool retire_cpu_writes(Device& d) {
    return d.provider->readback(regs(d));
}

uint64_t driver_bytes(const Device& d) {
    return d.limits.dma_bytes - uint64_t(d.provider->private_dma_pages) * memory::page_size;
}

size_t arena_pages(const Device& d) {
    return d.limits.dma_bytes / memory::page_size;
}

uint64_t dma_frame(const Grant& g, size_t page) {
    return g.dma_frames.size ? g.dma_frames[page]
           : g.physical      ? g.physical + page * memory::page_size
                             : 0;
}

// The GPU writes queue completions, but only reads the linear pixel backing.
bool device_writable(const Device& d, size_t page) {
    return (d.limits.dma_access & device_write) &&
           (!d.queues.surfaces.bootstrap_bytes ||
            page * memory::page_size < d.queues.surfaces.protected_prefix);
}

uint64_t provider_frame(const Device& d, const Grant& g) {
    // Virtio uses the first private page for its control queue. EDU uses
    // the first user-visible page for its established laboratory self-test.
    return dma_frame(g, d.provider->private_dma_pages ? driver_bytes(d) / memory::page_size : 0);
}

bool sanitize(Device& d, Grant& g) {
    return d.provider->sanitize(regs(d), provider_frame(d, g), d.queues);
}

void release_dma_frames(Grant& g, size_t count) {
    if (g.dma_frames.size) {
        for (auto frame : g.dma_frames)
            if (frame && !memory::pages.release(frame))
                debug::panic("device", "scatter DMA frame release failed");
        g.dma_frames.reset();
    }
    if (g.physical && !memory::pages.release(g.physical, count))
        debug::panic("device", "contiguous DMA arena release failed");
    g.physical = 0;
}

bool allocate_dma(Grant& g, const Device& d) {
    const auto count = arena_pages(d);
    constexpr auto ceiling = iommu::Engine::dma_physical_end;
    if (d.provider->discover_queues) {
        if (!g.dma_frames.allocate(count))
            return false;
        for (auto& frame : g.dma_frames) {
            frame = memory::pages.allocate(1, 1, 0, ceiling);
            if (!frame) {
                release_dma_frames(g, count);
                return false;
            }
            __builtin_memset(memory::physical_pointer({frame}), 0, memory::page_size);
        }
    } else {
        g.physical = memory::pages.allocate(count, 1, 0, ceiling);
        if (!g.physical)
            return false;
        __builtin_memset(memory::physical_pointer({g.physical}), 0, d.limits.dma_bytes);
    }
    __atomic_add_fetch(&arena_bytes, d.limits.dma_bytes, __ATOMIC_RELEASE);
    return true;
}

// A virtual GPU can transfer a single physical run directly. Try the
// immediate neighbors of a free span, stopping at the first hole on either
// side. No scan, compaction or cache drain. Only one shard is held at a time.
void extend_gpu_run(uint64_t& start, size_t& count, size_t room) {
    constexpr auto span = size_t{1} << memory::PageAllocator::span_order;
    constexpr auto page = memory::page_size;
    constexpr auto last = iommu::Engine::dma_physical_end - span * page;
    while (room - count >= span && start + count * page <= last &&
           memory::pages.try_span_at(start + count * page))
        count += span;
    while (room - count >= span && start >= span * page &&
           memory::pages.try_span_at(start - span * page)) {
        start -= span * page;
        count += span;
    }
}

// The IOMMU presents a contiguous range even under fragmentation. Try
// each failed folio order only once, falling back to ordinary single pages.
bool allocate_gpu_frames(OwnedArray<uint64_t>& frames) {
    constexpr auto ceiling = iommu::Engine::dma_physical_end;
    constexpr auto page = memory::page_size;
    unsigned order = memory::PageAllocator::span_order;
    for (size_t i = 0; i < frames.size;) {
        const auto room = frames.size - i;
        while ((size_t{1} << order) > room)
            --order;
        uint64_t start;
        size_t count = size_t{1} << order;
        if (order) {
            memory::Folio folio(order);
            if (!folio || folio.physical() > ceiling - count * page) {
                --order;
                continue;
            }
            start = folio.take(count);
            if (order == memory::PageAllocator::span_order)
                extend_gpu_run(start, count, room);
        } else {
            start = memory::pages.allocate(1, 1, 0, ceiling);
            if (!start)
                return false;
        }
        __builtin_memset(memory::physical_pointer({start}), 0, count * page);
        for (size_t n = 0; n < count; ++n)
            frames[i++] = start + n * page;
    }
    return true;
}

void free_gpu_backing(GpuBacking& backing) {
    // A failed preparation owns only a prefix. Return each contiguous run
    // within a single allocator shard, after device and CPU retirement.
    constexpr auto span = memory::page_size << memory::PageAllocator::span_order;
    const auto& frames = backing.frames;
    for (size_t i = 0; i < frames.size && frames[i];) {
        const auto start = frames[i];
        size_t end = i + 1;
        while (end < frames.size && frames[end] / span == start / span &&
               frames[end] == frames[end - 1] + memory::page_size)
            ++end;
        if (!memory::pages.release(start, end - i))
            debug::panic("display", "surface frame release failed");
        i = end;
    }
    user::service_release_charge(backing.charge);
    backing.~GpuBacking();
    memory::deallocate(&backing);
}

void charge_gpu(Grant& g, uint64_t bytes, bool charge) {
    LockedIrq guard(g.event_lock);
    if (charge) {
        g.status_bytes += bytes;
        __atomic_add_fetch(&arena_bytes, bytes, __ATOMIC_RELEASE);
    } else {
        g.status_bytes -= bytes;
        __atomic_sub_fetch(&arena_bytes, bytes, __ATOMIC_RELEASE);
    }
}

bool translate_gpu(Device& d, const GpuBacking& backing, bool map) {
    auto& engine = *d.controller->engine;
    iommu::Engine::Completion done;
    const auto deadline = clock::now() + 1000000000;
    for (;;) {
        {
            Lock unit(engine.submission_mutex());
            // Surface changes issue one invalidation for the whole extent.
            const auto capacity = engine.admission(3, !map);
            if (capacity == iommu::QueueSpace::invalid)
                uncertain();
            if (capacity == iommu::QueueSpace::ready) {
                if (!engine.update_pages(*d.domain, d.limits.iova.begin + backing.offset,
                                         map ? backing.frames.data : nullptr, backing.frames.size,
                                         done, backing.use != GpuUse::scanout)) {
                    if (!map || !engine.healthy())
                        uncertain();
                    return false; // No leaf changed on failed map preflight.
                }
                break;
            }
        }
        if (clock::now() >= deadline) {
            if (!map)
                uncertain();
            return false;
        }
        thread::sleep_until(clock::now() + 1000000);
    }
    if (!engine.wait(done))
        uncertain();
    return true;
}

long allocate_gpu(Grant& g, Device& d, user::Process& p, vfs::Transfer& transfer,
                      tunix_display_surface& r, GpuUse use) {
    const auto aperture = d.provider->policy->limits.dma_bytes;
    const bool driver_private = use == GpuUse::staging;
    if (r.identity || r.address || (driver_private ? r.peer != -1 : r.peer < 0) || !r.bytes ||
        ((r.offset | r.bytes) & (memory::page_size - 1)) ||
        r.offset < d.limits.dma_bytes || r.offset >= aperture ||
        r.bytes > aperture - r.offset)
        return -TU_EINVAL;
    for (auto* b = g.gpu_backing; b; b = b->next)
        if (r.offset < b->offset + b->bytes && b->offset < r.offset + r.bytes)
            return -TU_EBUSY;

    auto* storage = memory::allocate(sizeof(GpuBacking), alignof(GpuBacking));
    if (!storage)
        return -TU_ENOMEM;
    auto* backing = new (storage) GpuBacking{};
    // Scanout loans are device-read-only. Transfer and staging allocations
    // are bidirectional and can never alias even a kernel-private tail page.
    backing->use = use;
    backing->offset = r.offset;
    backing->bytes = r.bytes;
    const size_t pages = r.bytes / 4096;
    if (!user::service_display_charge(p, r.bytes, backing->charge) ||
        !backing->frames.allocate(pages) || !allocate_gpu_frames(backing->frames)) {
        free_gpu_backing(*backing);
        return -TU_ENOMEM;
    }
    backing->address = user::reserve_device_pages(*g.space, backing->frames.data, pages, backing);
    if (!backing->address || !translate_gpu(d, *backing, true)) {
        if (backing->address && !user::revoke_device(*g.space, backing->address, backing))
            debug::panic("display", "lost prepared driver mapping");
        free_gpu_backing(*backing);
        return -TU_ENOMEM;
    }
    // The offer's copyout precedes activation of the prepared driver PTEs.
    long error;
    if (driver_private) {
        r.address = backing->address;
        error = transfer.out(transfer.context, 0, &r, sizeof(r)) ? 0 : -TU_EFAULT;
    } else {
        auto& offers = use == GpuUse::transfer ? g.transfers : g.surfaces;
        error = display_surface::offer(offers, p, backing->frames.data, pages, d.limits.dma_bytes,
                                       transfer, r, r.offset, backing->address);
    }
    if (error) {
        if (!user::revoke_device(*g.space, backing->address, backing))
            debug::panic("display", "lost unpublished driver mapping");
        translate_gpu(d, *backing, false);
        free_gpu_backing(*backing);
        return error;
    }
    if (!user::activate_device(*g.space, backing->address, backing))
        debug::panic("display", "prepared driver mapping activation failed");
    backing->identity = r.identity;
    backing->next = g.gpu_backing;
    g.gpu_backing = backing;
    charge_gpu(g, r.bytes, true);
    return 0;
}

long withdraw_gpu(Grant& g, Device& d, uint64_t identity, GpuUse use) {
    const bool driver_private = use == GpuUse::staging;
    auto& offers = use == GpuUse::transfer ? g.transfers : g.surfaces;
    const auto error = driver_private ? -TU_ENOENT : display_surface::withdraw(offers, identity);
    auto** link = &g.gpu_backing;
    while (*link && ((*link)->use != use ||
                     (driver_private ? (*link)->offset : (*link)->identity) != identity))
        link = &(*link)->next;
    if (!*link)
        return error;
    // The signed driver calls this after fenced host-resource retirement.
    // Renderer exit may already have removed its alias from the registry.
    auto* backing = *link;
    if (!user::revoke_device(*g.space, backing->address, backing))
        debug::panic("display", "lost active driver mapping");
    translate_gpu(d, *backing, false);
    *link = backing->next;
    charge_gpu(g, backing->bytes, false);
    free_gpu_backing(*backing);
    return 0;
}

void release_dma(Grant& g, const Device& d) {
    render_allocation::retire(g.render_objects);
    while (auto* b = g.gpu_backing) {
        g.gpu_backing = b->next;
        charge_gpu(g, b->bytes, false);
        free_gpu_backing(*b);
    }
    if (!g.dma_frames.size && !g.physical)
        return;
    release_dma_frames(g, arena_pages(d));
    __atomic_sub_fetch(&arena_bytes, d.limits.dma_bytes, __ATOMIC_RELEASE);
}

void interrupt(void* context) {
    auto& d = *static_cast<Device*>(context);
    const bool latched = d.provider->latched_irq;
    if (!latched && !d.provider->queue_edges)
        d.provider->ack(regs(d));
    if (auto* g = __atomic_load_n(&d.routed, __ATOMIC_ACQUIRE)) {
        {
            LockedIrq guard(g->event_lock);
            // A posted MSI can arrive after REARM already claimed its W1C
            // cause. Only a fresh cause needs a new queue scan.
            if (latched && !d.provider->pending(regs(d)) && g->event_active)
                return;
            if (d.provider->queue_edges && g->event_active) {
                switch (g->event.queue_edge()) {
                case Event::Edge::wake:
                    break;
                case Event::Edge::coalesced:
                    return;
                case Event::Edge::throttle:
                    if (d.message_registers.pause_vector(true))
                        return;
                    g->event.revoke();
                    [[fallthrough]];
                case Event::Edge::stopped:
                    mask(d);
                    break;
                }
            } else {
                mask(d);
                g->event.publish();
            }
        }
        g->notify_irq(d.provider->take_display_change != nullptr);
    } else {
        mask(d);
        if (latched)
            d.provider->ack(regs(d));
    }
}

void fault_interrupt(void* context) {
    auto& c = *static_cast<Controller*>(context);
    c.engine->begin_fault_intake();
    c.engine->mask_fault_interrupt();
    __atomic_store_n(&c.faults_pending, true, __ATOMIC_RELEASE);
    wake_worker(c);
}

void withdraw_registers(Grant& g) {
    for (const auto address : g.registers)
        if (address && !user::revoke_device(*g.space, address, &g))
            debug::panic("device", "register mapping withdrawal failed");
    g.registers.reset();
}

void detach_cpu(Grant& g) { // g.control held, never catalog or unit lock
    display_surface::retire(g.windows);
    display_surface::retire(g.surfaces);
    display_surface::retire(g.transfers);
    if (g.space) {
        for (auto* b = g.gpu_backing; b; b = b->next)
            if (!user::revoke_device(*g.space, b->address, b))
                debug::panic("display", "lost driver mapping on grant retirement");
        withdraw_registers(g);
        if (g.arena && !user::revoke_device(*g.space, g.arena, &g)) {
            debug::panic("device", "CPU mapping retirement failed");
        }
        g.arena = 0;
        auto* space = g.space;
        g.space = nullptr;
        user::release_space(*space);
    }
    user::Process* owner;
    {
        LockedIrq guard(catalog_lock);
        owner = g.owner;
        g.owner = nullptr;
        if (owner) {
            __atomic_sub_fetch(&owner->device_claims, 1u, __ATOMIC_RELEASE);
        }
    }
    cpu_retired.wake_all();
    if (owner) {
        user::put(*owner);
    }
}

void drain_faults(Controller& c) { // c.faults held; membership still identifies the old generation.
    const auto intake = c.engine->begin_fault_intake();
    auto& records = c.fault_buffer;
    size_t count = 0;
    bool overflow = false;
    if (!c.engine->faults(records.data, records.size, count, &overflow)) {
        uncertain();
    }
    __atomic_add_fetch(&fault_records, uint64_t(count), __ATOMIC_RELEASE);
    bool first = false;
    {
        LockedIrq guard(catalog_lock);
        for (size_t n = 0; n < count; ++n) {
            bool found = block::fault(*c.engine, records[n].requester);
            for (auto& d : devices) {
                if (d.controller == &c && d.domain->requester == records[n].requester) {
                    found = true;
                    if (d.grant) {
                        revoke(*d.grant, TUNIX_DEVICE_REASON_FAULT);
                    }
                }
            }
            if (!found) {
                uncertain();
            }
        }
        if (overflow) {
            block::contain(c.engine);
            {
                LockedIrq hardware(c.hardware);
                first = !__atomic_exchange_n(&c.failed, true, __ATOMIC_ACQ_REL);
            }
            // Keep translation/remapping enabled: other requesters remain blocked
            // by whole-unit handoff. Lost records cannot identify innocent grants.
            for (auto& d : devices) {
                if (d.controller != &c) {
                    continue;
                }
                if (d.grant) {
                    revoke(*d.grant, TUNIX_DEVICE_REASON_UNIT_FAULT);
                }
                mask(d);
                master(d, false);
            }
            c.engine->mask_fault_interrupt();
        }
    }
    c.engine->end_fault_intake(intake);
    if (first) {
        console::printf(
            "device: fault-log overflow contained to unit; grants closed, translation retained\n");
    }
}

void cleanup(Grant& g) {
    Lock control(g.control);
    if (g.retired || g.lifecycle.phase() == Phase::quarantined) {
        return;
    }
    Stamp stamp;
    if (!g.lifecycle.revoke(stamp)) {
        debug::panic("device", "invalid revoke transition");
    }
    detach_cpu(g);
    auto& d = devices[g.device];
    auto& c = *d.controller;
    bool reusable = true, writes_retired = true;
    {
        Lock groups(group_control);
        if (g.group.held() && !platform_group_claims().close(g.group)) {
            debug::panic("device", "group revocation ownership lost");
        }
    }
    if (g.lifecycle.hardware_published()) {
        mask(d);
        if (!g.lifecycle.enroll(g.publication, Work::retirement)) {
            uncertain();
        }
        // Device waits own only this grant's transition mutex. Other devices
        // and fault intake must progress even when this one never becomes idle.
        writes_retired = retire_cpu_writes(d);
        reusable = !__atomic_load_n(&c.failed, __ATOMIC_ACQUIRE) && writes_retired && idle(d);
        if (reusable && d.domain->attached && !d.provider->drain_clears_configuration) {
            reusable = sanitize(d, g);
        }
        master(d, false);
        iommu::Engine::Completion completion;
        {
            Lock unit(c.engine->submission_mutex());
            if (c.engine->admission(5, true) != iommu::QueueSpace::ready) {
                uncertain(); // Reserved containment capacity must remain available.
            }
            if (d.domain->attached && !c.engine->block(*d.domain, &completion)) {
                uncertain();
            }
            if (!c.engine->remove_interrupt(d.message_slot, d.domain->requester, &completion)) {
                uncertain();
            }
#if TUNIX_IOMMU_QUEUE_TEST
            if (g.device == 0 && c.pressure_pending) {
                // Host verifies the real IQH/IQT delta before resuming consumption.
                console::printf("device-queue: containment submitted round=%u\n",
                                uint64_t(c.pressure_round));
            }
#endif
        }
        if (!c.engine->wait(completion)) {
            uncertain();
        }
        if (!g.lifecycle.finish(g.publication)) {
            uncertain();
        }
    }
    if (g.routed) {
        Bsp control_cpu; // Vector retirement only; DMA waits above remain migratable.
        const auto deadline = clock::now() + 1000000000;
        while (!irq::retire_message(d.message)) {
            if (clock::now() >= deadline) {
                uncertain();
            }
            thread::sleep_until(clock::now() + 1000000);
        }
        __atomic_store_n(&d.routed, static_cast<Grant*>(nullptr), __ATOMIC_RELEASE);
        g.routed = false;
    }
    if (g.lifecycle.hardware_published()) {
        d.provider->clear(regs(d));
    }
    {
        Lock faults(c.faults);
        // Do not let a queued fault from the retiring requester blame its next
        // generation. Idle + context/IEC completion precedes this final drain.
        drain_faults(c);
    }
    {
        LockedIrq guard(g.event_lock);
        g.event.revoke();
    }
    // Block + completed read/write-draining invalidation proves memory isolation.
    // A still-busy device is quarantined, and its arena/lease stays charged.
    {
        LockedIrq guard(catalog_lock);
        reusable &= !__atomic_load_n(&c.failed, __ATOMIC_ACQUIRE);
        const uint32_t evidence = hardware_retirement | (reusable ? uint32_t(device_reusable) : 0u);
        if (!g.lifecycle.record_retirement(stamp, evidence) ||
            !(reusable ? g.lifecycle.retire(stamp) : g.lifecycle.quarantine(stamp))) {
            debug::panic("device", "retirement evidence rejected");
        }
    }
    if (reusable) {
        {
            Lock groups(group_control);
            if (g.group.held() && !platform_group_claims().release(g.group)) {
                debug::panic("device", "group released without reuse proof");
            }
        }
        release_dma(g, d);
        g.retired = true;
        // Withdraw the old binding before another grant can use this record.
        kernel::devtree::unbind(d.record, false);
        {
            LockedIrq guard(catalog_lock);
            d.grant = nullptr;
        }
        {
            LockedIrq guard(g.event_lock);
            g.status_bytes = 0;
            g.status_phase = TUNIX_DEVICE_RETIRED;
        }
        g.notify_lifecycle();
        put(&g); // Membership pin; caller retains its own pin.
    } else {
        const bool unit_fault = __atomic_load_n(&c.failed, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g.reason,
                         unsigned(unit_fault       ? TUNIX_DEVICE_REASON_UNIT_FAULT
                                  : writes_retired ? TUNIX_DEVICE_REASON_BUSY
                                                   : TUNIX_DEVICE_REASON_READBACK),
                         __ATOMIC_RELEASE);
        {
            LockedIrq guard(g.event_lock);
            g.status_phase = TUNIX_DEVICE_QUARANTINED;
        }
        console::printf(unit_fault ? "device: quarantined unit grant; arena and lease retained\n"
                        : writes_retired
                            ? "device: quarantined busy EDU; arena and lease retained\n"
                            : "device: quarantined missing readback; arena and lease retained\n");
        kernel::devtree::unbind(d.record, true);
        g.notify_lifecycle();
    }
}

void worker(void* context) {
    thread::verify_migratable_worker("device-fault");
    auto& c = *static_cast<Controller*>(context);
    for (;;) {
        c.work_queue.wait(
            [](void* p) {
                return __atomic_load_n(&static_cast<Controller*>(p)->work_pending,
                                       __ATOMIC_ACQUIRE);
            },
            &c);
        __atomic_store_n(&c.work_pending, false, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&c.faults_pending, false, __ATOMIC_ACQ_REL)) {
            Lock faults(c.faults);
            drain_faults(c);
            if (!__atomic_load_n(&c.failed, __ATOMIC_ACQUIRE) &&
                !c.engine->unmask_fault_interrupt()) {
                uncertain();
            }
            // AMD event interrupts need not retrigger on unmask. Recheck the
            // producer after rearming to close the drain/unmask race.
            if (!__atomic_load_n(&c.failed, __ATOMIC_ACQUIRE) &&
                (c.engine->fault_pending() || c.engine->fault_intake_active())) {
                fault_interrupt(&c);
            }
        }
        user::Process* dead = nullptr;
        {
            LockedIrq guard(catalog_lock);
            if (manager_dead) {
                dead = manager;
                manager = nullptr;
            }
        }
        if (dead) {
            user::put(*dead);
        }
    }
}

void device_worker(void* context) {
    thread::verify_migratable_worker("device-cleanup");
    auto& d = *static_cast<Device*>(context);
    for (;;) {
        d.cleanup_queue.wait(
            [](void* pointer) {
                return __atomic_load_n(&static_cast<Device*>(pointer)->cleanup_pending,
                                       __ATOMIC_ACQUIRE);
            },
            &d);
        __atomic_store_n(&d.cleanup_pending, false, __ATOMIC_RELEASE);
        Grant* g;
        {
            LockedIrq guard(catalog_lock);
            g = d.grant;
            if (g) {
                retain(*g);
            }
        }
        if (g && __atomic_load_n(&g->revoked, __ATOMIC_ACQUIRE)) {
            cleanup(*g);
        }
        put(g);
    }
}

void close_last(vfs::File& file) {
    auto& h = *static_cast<Handle*>(file.context);
    LockedIrq guard(catalog_lock);
    if (h.grant && (h.kind == Kind::operating || (h.kind == Kind::ticket && !h.grant->consumed))) {
        revoke(*h.grant, TUNIX_DEVICE_REASON_LAST_SLOT);
    }
}

void release(vfs::File& file) {
    auto* h = static_cast<Handle*>(file.context);
    put(h->grant);
    memory::deallocate(h);
}

unsigned ready(vfs::File& file) {
    auto& h = *static_cast<Handle*>(file.context);
    if (!h.grant) {
        return 0;
    }
    auto& g = *h.grant;
    auto* task = user::current_task();
    {
        LockedIrq guard(catalog_lock);
        if (!task ||
            (h.kind == Kind::supervisor
                 ? !manager_is(*task->process)
                 : !(g.incarnation == task->process->incarnation &&
                     g.image == __atomic_load_n(&task->process->image_epoch, __ATOMIC_ACQUIRE)))) {
            return TU_POLLERR;
        }
    }
    if (__atomic_load_n(&g.revoked, __ATOMIC_ACQUIRE)) {
        return TU_POLLHUP | TU_POLLIN;
    }
    LockedIrq guard(g.event_lock);
    return g.event.readable() ? TU_POLLIN : 0;
}

ipc::PollSource* source(vfs::File& file) {
    auto& h = *static_cast<Handle*>(file.context);
    auto* g = h.grant;
    if (g && h.kind == Kind::interrupt && devices[g->device].provider->take_display_change)
        return &g->queue_events;
    return g ? &g->events : nullptr;
}

long ioctl(vfs::File&, uint64_t, vfs::Transfer&, uint64_t);
const vfs::Operations inheritable{nullptr, nullptr, ioctl, release,    ready, source,
                                  nullptr, false,   false, close_last, false};
const vfs::Operations bound{nullptr, nullptr, ioctl, release,    ready, source,
                            nullptr, false,   false, close_last, true};

vfs::File* make_file(Kind kind, Grant* g, uint64_t record = 0) {
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage) {
        return nullptr;
    }
    auto* file = new (storage) vfs::File;
    auto* h = static_cast<Handle*>(memory::allocate(sizeof(Handle), alignof(Handle)));
    if (!h) {
        file->~File();
        memory::deallocate(file);
        return nullptr;
    }
    *h = {kind, g, record};
    if (g) {
        retain(*g);
    }
    file->context = h;
    file->operations = (kind == Kind::operating || kind == Kind::interrupt) ? &bound : &inheritable;
    return file;
}

// Copy results outside catalog/table locks, then commit under catalog -> table.
// All prepared Files have private initial references until the reservation commits.
struct Publication {
    user::Process& owner;
    vfs::Reservation reservation;
    vfs::Descriptor entries[3]{};
    unsigned count = 0;

    explicit Publication(user::Process& p) : owner(p) {}

    ~Publication() {
        vfs::cancel_descriptors(*owner.files, reservation);
        for (unsigned i = 0; i < count; ++i) {
            vfs::put(entries[i].file);
        }
    }

    bool add(Kind kind, Grant* g, uint64_t record = 0) {
        auto* f = make_file(kind, g, record);
        if (!f) {
            return false;
        }
        entries[count++] = {f, TU_RIGHT_IOCTL | TU_RIGHT_POLL | TU_RIGHT_STAT};
        return true;
    }

    long copy(tunix_device_request& request, vfs::Transfer& transfer) {
        const auto error = vfs::reserve_descriptors(*owner.files, count, reservation);
        if (error) {
            return error;
        }
        for (unsigned i = 0; i < count; ++i) {
            request.descriptors[i] = reservation.slots()[i];
        }
        return transfer.out(transfer.context, 0, &request, sizeof(request)) ? 0 : -TU_EFAULT;
    }

    bool commit(vfs::File& input) {
        return vfs::commit_descriptors(*owner.files, reservation, entries, &input);
    }
};

long establish(user::Process& p, tunix_device_request& request, vfs::Transfer& transfer,
               vfs::File& input) {
    Publication pub(p);
    if (!pub.add(Kind::manager, nullptr)) {
        return -TU_ENOMEM;
    }
    const auto error = pub.copy(request, transfer);
    if (error) {
        return error;
    }
    LockedIrq guard(catalog_lock);
    if (manager_consumed || dying(p) || input.closing()) {
        return -TU_EPERM;
    }
    if (!pub.commit(input)) {
        return -TU_EBADF;
    }
    manager_consumed = true;
    manager = &p;
    manager_image = p.image_epoch;
    user::retain(p);
    return 0;
}

// The trusted bootstrap selects eligible provider bindings. A manager may only
// narrow that set; catalog identity never substitutes for a provider or ownership.
long select(user::Process& p, const tunix_device_request& request, vfs::File& input) {
    const auto& h = *static_cast<Handle*>(input.context);
    LockedIrq guard(catalog_lock);
    if (!manager_is(p) || input.closing() || (h.record && h.record != request.id)) {
        return -TU_EPERM;
    }
    if (request.epoch != pci::platform_catalog().epoch) {
        return -TU_EAGAIN;
    }
    if (request.policy != edu::policy.id) {
        return -TU_ENOTSUP;
    }
    for (unsigned i = 0; i < devices.size; ++i) {
        if (devices[i].provider->policy == &edu::policy && devices[i].record == request.id) {
            return __atomic_load_n(&devices[i].controller->failed, __ATOMIC_ACQUIRE) ? -TU_EPERM
                                                                                     : long(i);
        }
    }
    return -TU_ENODEV;
}

long scope(user::Process& p, tunix_device_request& request, vfs::Transfer& transfer,
           vfs::File& input) {
    const auto index = select(p, request, input);
    if (index < 0) {
        return index;
    }
    Publication pub(p);
    if (!pub.add(Kind::manager, nullptr, request.id)) {
        return -TU_ENOMEM;
    }
    const auto error = pub.copy(request, transfer);
    if (error) {
        return error;
    }
    LockedIrq guard(catalog_lock);
    return manager_is(p) && !input.closing() && pub.commit(input) ? 0 : -TU_EPERM;
}

long catalog(user::Process& p, vfs::File& input, vfs::Transfer& transfer) {
    tunix_device_catalog r;
    if (!transfer.in(transfer.context, 0, &r, sizeof(r))) {
        return -TU_EFAULT;
    }
    if (r.version != TUNIX_DEVICE_VERSION || r.size != sizeof(r) || r.record || r.policy ||
        r.group || r.obligations || r.vendor || r.device || r.class_revision || r.dma_bytes ||
        r.iova_begin || r.iova_end || r.dma_objects || r.irq_routes || r.dma_access || r.reserved ||
        (!r.epoch && r.after)) {
        return -TU_EINVAL;
    }
    const auto& h = *static_cast<Handle*>(input.context);
    {
        LockedIrq guard(catalog_lock);
        if (h.kind != Kind::manager || !manager_is(p) || input.closing()) {
            return -TU_EPERM;
        }
    }
    const auto& snapshot = pci::platform_catalog();
    if (r.epoch && r.epoch != snapshot.epoch) {
        return -TU_EAGAIN;
    }
    r.epoch = snapshot.epoch;
    for (const auto& d : devices) {
        if (d.provider->policy == &edu::policy && d.record > r.after &&
            (!h.record || h.record == d.record) && (!r.record || d.record < r.record)) {
            r.record = d.record;
        }
    }
    if (r.record) {
        const auto& entry = *snapshot.lookup(r.epoch, r.record);
        const auto& f = pci::platform_inventory().functions[r.record - 1];
        r.policy = edu::policy.id;
        r.group = entry.group;
        r.obligations = entry.obligations;
        r.vendor = f.vendor;
        r.device = f.device_id;
        r.class_revision = f.class_revision;
        r.dma_bytes = edu::policy.limits.dma_bytes;
        r.iova_begin = edu::policy.limits.iova.begin;
        r.iova_end = edu::policy.limits.iova.end;
        r.dma_objects = edu::policy.limits.dma_objects;
        r.irq_routes = edu::policy.limits.irq_routes;
        r.dma_access = edu::policy.limits.dma_access;
    }
    return transfer.out(transfer.context, 0, &r, sizeof(r)) ? 0 : -TU_EFAULT;
}

long lease(user::Process& p, tunix_device_request& request, vfs::Transfer& transfer,
           vfs::File& input) {
    const auto index = select(p, request, input);
    if (index < 0) {
        return index;
    }
    auto* storage = memory::allocate(sizeof(Grant), alignof(Grant));
    if (!storage) {
        return -TU_ENOMEM;
    }
    Grant* g = nullptr;
    long rejected = 0;
    {
        LockedIrq guard(catalog_lock);
        if (!manager_is(p) || input.closing()) {
            rejected = -TU_EPERM;
        } else if (devices[index].grant) {
            rejected = -TU_EBUSY;
        } else if (generation == UINT64_MAX) {
            rejected = -TU_ENOSPC;
        } else {
            g = new (storage) Grant(++generation, index);
            const auto& catalog = pci::platform_catalog();
            g->authority = {catalog.epoch, p.incarnation,
                            catalog.records[devices[index].record - 1].group, &edu::policy,
                            edu::policy.limits};
            ++retained;
            devices[index].grant = g;
            retain(*g); // Local pin, independent of catalog membership.
        }
    }
    if (!g) {
        memory::deallocate(storage);
        return rejected;
    }
    auto& c = *devices[index].controller;
    AdmissionProvider admission_provider{&c, review_member};
    long result = -TU_ENOMEM;
    {
        Lock control(g->control);
        {
            Lock groups(group_control);
            Lock unit(c.engine->submission_mutex());
            const auto error = platform_group_claims().acquire(
                g->authority, devices[index].record, edu::policy.limits, admission_provider,
                g->lifecycle, g->group);
            if (error != AdmissionError::none) {
                if (!devices[index].denial_reported) {
                    devices[index].denial_reported = true;
                    console::printf(
                        "device: group admission refused epoch=%u group=%u record=%u reason=%u\n",
                        g->authority.epoch, uint64_t(g->authority.group), devices[index].record,
                        uint64_t(error));
                }
                result = error == AdmissionError::busy ? -TU_EBUSY : -TU_ENOTSUP;
            } else {
                result = 0;
            }
        }
        Publication pub(p);
        if (!result && (!pub.add(Kind::supervisor, g) || !pub.add(Kind::ticket, g))) {
            result = -TU_ENOMEM;
        }
        if (!result) {
            request.generation = g->lifecycle.stamp().generation;
            result = pub.copy(request, transfer);
            if (!result) {
                Lock groups(group_control);
                Lock unit(c.engine->submission_mutex());
                if (platform_group_claims().revalidate(g->authority, admission_provider,
                                                       g->group) != AdmissionError::none) {
                    result = -TU_EIO;
                }
                LockedIrq guard(catalog_lock);
                if (!result) {
                    result = manager_is(p) && admission(*g) && !input.closing() && pub.commit(input)
                                 ? 0
                                 : -TU_EPERM;
                }
            }
        }
        if (result) {
            revoke(*g);
        }
    }
    put(g);
    return result;
}

long claim(Grant& g, user::Process& p, tunix_device_request& request, vfs::Transfer& transfer,
           vfs::File& input) {
    if (__atomic_load_n(&p.space->process_owners, __ATOMIC_ACQUIRE) != 1 ||
        __atomic_load_n(&p.files->process_owners, __ATOMIC_ACQUIRE) != 1) {
        return -TU_EBUSY;
    }
    Publication pub(p);
    if (!pub.add(Kind::operating, &g)) {
        return -TU_ENOMEM;
    }
    request.generation = g.lifecycle.stamp().generation;
    const auto error = pub.copy(request, transfer);
    if (error) {
        return error;
    }
    LockedIrq guard(catalog_lock);
    if (!admission(g) || !manager || dying(*manager) || g.consumed || dying(p) || input.closing()) {
        return -TU_EPERM;
    }
    if (!pub.commit(input)) {
        return -TU_EBADF;
    }
    g.consumed = true;
    g.owner = &p;
    g.incarnation = p.incarnation;
    g.image = p.image_epoch;
    user::retain(p);
    __atomic_add_fetch(&p.device_claims, 1u, __ATOMIC_RELEASE);
    g.space = p.space;
    user::retain_space(*g.space);
    return 0;
}

long prepare(Grant& g, user::Process& p, tunix_device_request& request, vfs::Transfer& transfer,
             vfs::File& input) {
    if (g.prepared || g.lifecycle.phase() != Phase::preparing) {
        return -TU_EBUSY;
    }
    if (!g.lifecycle.enroll(g.publication, Work::setup)) {
        return -TU_EBUSY;
    }

    struct SetupFinish {
        Grant& grant;

        ~SetupFinish() {
            if (!grant.lifecycle.finish(grant.publication)) {
                debug::panic("device", "setup enrollment lost");
            }
        }
    } setup{g};

    auto& d = devices[g.device];
    if (!allocate_dma(g, d))
        return -TU_ENOMEM;
    {
        LockedIrq guard(g.event_lock);
        g.status_bytes = d.limits.dma_bytes;
    }
    const auto& policy = *d.provider->policy;
    bool registers_ready = !policy.region_count || g.registers.allocate(policy.region_count);
    for (size_t i = 0; registers_ready && i < policy.region_count; ++i) {
        const auto& region = policy.regions[i];
        uint64_t address;
        if (!register_window(d, region, g.authority.epoch, address)) {
            registers_ready = false;
            break;
        }
        g.registers[i] =
            user::reserve_device(*g.space, address, region.bytes, memory::Cache::uncached, &g);
        registers_ready = g.registers[i] != 0;
    }
    const auto bytes = driver_bytes(d);
    g.arena = g.dma_frames.size ? user::reserve_device_pages(*g.space, g.dma_frames.data,
                                                             bytes / memory::page_size, &g)
                                : user::reserve_device(*g.space, g.physical, bytes,
                                                       memory::Cache::write_back, &g, true);
    // Reserve stable handler/vector storage before any device-visible setup.
    if (registers_ready && g.arena) {
        Bsp control_cpu;
        if (irq::create_message(d.message, interrupt, &d)) {
            __atomic_store_n(&d.routed, &g, __ATOMIC_RELEASE);
            g.routed = true;
        }
    }
    Publication pub(p);
    long result = -TU_ENOMEM;
    if (registers_ready && g.arena && g.routed && pub.add(Kind::interrupt, &g)) {
        request.mapping[0] = g.registers.size ? g.registers[0] : 0;
        request.mapping[1] = g.arena;
        request.bytes = driver_bytes(d);
        request.policy = d.provider->policy->id;
        request.argument = d.limits.iova.begin;
        result = pub.copy(request, transfer);
        if (!result) {
            LockedIrq guard(catalog_lock);
            result = admission(g) && owner_is(g, p) && !input.closing() && pub.commit(input)
                         ? 0
                         : -TU_EPERM;
            if (!result) {
                g.prepared = true;
            }
        }
    }
    if (result) {
        if (g.routed) {
            Bsp control_cpu;
            if (!irq::retire_message(d.message)) {
                debug::panic("device", "inactive route rollback failed");
            }
            __atomic_store_n(&d.routed, static_cast<Grant*>(nullptr), __ATOMIC_RELEASE);
            g.routed = false;
        }
        withdraw_registers(g);
        if (g.arena && !user::revoke_device(*g.space, g.arena, &g)) {
            debug::panic("device", "unpublished mapping rollback failed");
        }
        g.arena = 0;
        release_dma(g, d);
        {
            LockedIrq guard(g.event_lock);
            g.status_bytes = 0;
        }
    }
    return result;
}

long activate(Grant& g, user::Process& p, vfs::File& input) {
    if (!g.prepared || g.lifecycle.phase() != Phase::preparing) {
        return -TU_EBUSY;
    }
    Stamp stamp;
    auto& d = devices[g.device];
    auto& c = *d.controller;
    AdmissionProvider admission_provider{&c, review_member};
    iommu::Engine::Completion completion;
#if TUNIX_IOMMU_QUEUE_TEST
    // Only the explicit legacy-manager fixture injects pressure. Controlled
    // services run before it and must use normal admission; later generations
    // must also stop injecting after the three host-coordinated rounds.
    if (!g.service_owner && g.device == 1 &&
        (c.pressure_round < 3 || c.pressure_generation == g.generation)) {
        if (c.pressure_generation == g.generation) {
            bool available;
            {
                Lock unit(c.engine->submission_mutex());
                available = c.engine->admission(12) == iommu::QueueSpace::ready;
            }
            // Retry after the host resumes the actual queue. The diagnostic
            // completion storage survives the preceding EAGAIN and cleanup wait.
            // A still-full queue falls through to the ordinary admission gate.
            if (available && c.pressure_pending) {
                if (!c.engine->wait(c.pressure_completion)) {
                    uncertain();
                }
                Lock unit(c.engine->submission_mutex());
                c.pressure_pending = false;
            }
        } else {
            Lock unit(c.engine->submission_mutex());
            if (c.pressure_pending || c.pressure_round == 3 || !c.engine->healthy()) {
                uncertain();
            }
            c.pressure_generation = g.generation;
            ++c.pressure_round;
            // A real interrupt-cache invalidation plus fenced wait costs two
            // descriptors on both backends. Refresh this requester's cached
            // translations without altering any active interrupt or DMA mapping.
            const auto batches = (c.engine->command_capacity() - iommu::retirement_reserve) / 2;
            for (unsigned i = 0; i < batches; ++i) {
                if (c.engine->admission(2) != iommu::QueueSpace::ready ||
                    !c.engine->invalidate_interrupts(d.domain->requester, &c.pressure_completion)) {
                    uncertain();
                }
            }
            c.pressure_pending = true;
            if (c.engine->admission(2) != iommu::QueueSpace::busy ||
                c.engine->admission(12) != iommu::QueueSpace::busy ||
                c.engine->admission(10, true) != iommu::QueueSpace::ready ||
                c.engine->admission(18, true) != iommu::QueueSpace::busy || !c.engine->healthy() ||
                g.lifecycle.hardware_published()) {
                uncertain();
            }
        }
    }
#endif
    {
        Lock groups(group_control);
        Lock unit(c.engine->submission_mutex());
        if (platform_group_claims().revalidate(g.authority, admission_provider, g.group) !=
            AdmissionError::none) {
            revoke(g);
            return -TU_EIO;
        }
        constexpr unsigned batch_pages = TUNIX_DEVICE_DMA_BATCH_PAGES;
        const unsigned first = arena_pages(d) < batch_pages ? arena_pages(d) : batch_pages;
        const auto space = c.engine->admission(3 * (first + 2));
        if (space == iommu::QueueSpace::busy) {
            return -TU_EAGAIN; // No lifecycle/table/hardware publication yet.
        }
        if (space != iommu::QueueSpace::ready) {
            uncertain();
        }
        {
            LockedIrq guard(catalog_lock);
            if (!g.prepared || !admission(g) || !owner_is(g, p) || input.closing() ||
                !g.lifecycle.begin_activation(stamp) ||
                !g.lifecycle.enroll(g.publication, Work::activation)) {
                return -TU_EBUSY;
            }
        }
        {
            LockedIrq guard(g.event_lock);
            g.status_phase = TUNIX_DEVICE_ACTIVATING;
        }
        if (!g.lifecycle.publish_hardware(g.publication) ||
            !c.engine->prepare(*d.domain, &completion)) {
            uncertain();
        }
        for (unsigned page = 0; page < first; ++page) {
            if (!c.engine->map(*d.domain, d.limits.iova.begin + page * 4096, dma_frame(g, page),
                               true, device_writable(d, page), &completion)) {
                uncertain();
            }
        }
    }
    if (!c.engine->wait(completion)) {
        uncertain();
    }
    // Larger queue arenas must not reserve more invalidation descriptors than
    // the hardware queue can contain. Each bounded batch is fenced before the
    // next admission. BME stays disabled throughout; CPU aliases are still inert.
    for (size_t first = TUNIX_DEVICE_DMA_BATCH_PAGES; first < arena_pages(d);) {
        const auto remaining = arena_pages(d) - first;
        const unsigned count =
            remaining < TUNIX_DEVICE_DMA_BATCH_PAGES ? remaining : TUNIX_DEVICE_DMA_BATCH_PAGES;
        const auto deadline = clock::now() + 1000000000;
        bool submitted = false;
        while (!submitted) {
            if (!admission(g) || clock::now() >= deadline) {
                // All prior batches are acknowledged. Ordinary cancellation or
                // queue pressure can use normal retirement, never guessed reuse.
                if (!g.lifecycle.finish(g.publication))
                    uncertain();
                revoke(g);
                return -TU_EAGAIN;
            }
            {
                Lock unit(c.engine->submission_mutex());
                const auto space = c.engine->admission(3 * count);
                if (space == iommu::QueueSpace::invalid)
                    uncertain();
                if (space == iommu::QueueSpace::ready) {
                    for (size_t page = first; page < first + count; ++page)
                        if (!c.engine->map(*d.domain, d.limits.iova.begin + page * 4096,
                                           dma_frame(g, page), true, device_writable(d, page),
                                           &completion))
                            uncertain();
                    submitted = true;
                }
            }
            if (!submitted)
                thread::sleep_until(clock::now() + 1000000);
        }
        if (!c.engine->wait(completion))
            uncertain();
        first += count;
    }
#if TUNIX_SELF_TESTS
    if (d.queues.render.allocations && d.queues.surfaces.protected_prefix &&
        d.queues.surfaces.bootstrap_bytes > d.queues.surfaces.protected_prefix) {
        Lock unit(c.engine->submission_mutex());
        const size_t front = d.queues.surfaces.protected_prefix / 4096;
        // Read the hardware-format entries before BME. Check the writable transfer
        // page and the adjacent scanout page that must deny device writes.
        for (size_t page = front - 1; page <= front; ++page) {
            const auto iova = d.limits.iova.begin + page * 4096;
            const auto physical = dma_frame(g, page);
            if (iova == physical || !c.engine->verify_leaf(*d.domain, iova, physical, page < front))
                debug::panic("display", "render fixture DMA isolation check failed");
        }
    }
#endif
    if (d.provider->enable_upstream &&
        !d.provider->enable_upstream(d.record - 1, *c.engine, *d.domain)) {
        if (!g.lifecycle.finish(g.publication))
            uncertain();
        revoke(g);
        return -TU_EIO;
    }
    if (!master(d, true)) {
        if (!g.lifecycle.finish(g.publication)) {
            uncertain();
        }
        revoke(g, TUNIX_DEVICE_REASON_UNIT_FAULT);
        return -TU_EIO;
    }
    if (!sanitize(d, g)) {
        uncertain(); // The issued DMA may still complete; retain its enrollment.
    }
    const auto irq_deadline = clock::now() + 1000000000;
    for (;;) {
        bool submitted = false;
        {
            Lock unit(c.engine->submission_mutex());
            const auto space = c.engine->admission(2);
            if (space == iommu::QueueSpace::invalid) {
                uncertain();
            }
            if (space == iommu::QueueSpace::ready) {
                if (!c.engine->interrupt(d.message_slot, d.domain->requester,
                                         x86::cpu_at(d.message.cpu).apic_id.value, d.message.vector,
                                         &completion)) {
                    uncertain();
                }
                submitted = true;
            }
        }
        if (submitted) {
            break;
        }
        if (clock::now() >= irq_deadline) {
            // Earlier DMA setup completed; ordinary queue pressure is not an
            // uncertain engine. Cleanup owns the inactive grant and its backing.
            if (!g.lifecycle.finish(g.publication)) {
                uncertain();
            }
            revoke(g);
            return -TU_EAGAIN;
        }
        thread::sleep_until(clock::now() + 1000000);
    }
    if (!c.engine->wait(completion)) {
        uncertain();
    }
    if (!d.message_registers.program(c.engine->message_address(d.message_slot),
                                     c.engine->message_data(d.message_slot)))
        uncertain();
    // No fallible user copy after any hardware publication. A cancellation
    // transfers the admitted transaction to the preallocated cleanup record.
    if (!g.lifecycle.finish(g.publication)) {
        uncertain();
    }
    {
        LockedIrq guard(catalog_lock);
        if (!admission(g) || !owner_is(g, p) || input.closing()) {
            revoke(g);
            return -TU_EIO;
        }
        if (!g.lifecycle.activate(stamp, activation_required) ||
            !g.lifecycle.enroll(g.publication, Work::active)) {
            uncertain();
        }
    }
    // ACTIVE precedes CPU access. The admitted publication remains enrolled
    // through both aliases; cleanup serializes after it and includes either one.
    bool mapped = user::activate_device(*g.space, g.arena, &g);
    for (size_t i = 0; mapped && i < g.registers.size; ++i)
        mapped = user::activate_device(*g.space, g.registers[i], &g,
                                       d.provider->policy->regions[i].writable);
    if (!g.lifecycle.finish(g.publication)) {
        uncertain();
    }
    {
        LockedIrq guard(catalog_lock);
        if (!mapped || !admission(g) || !owner_is(g, p) || input.closing()) {
            revoke(g);
            return -TU_EIO;
        }
    }
    {
        LockedIrq guard(g.event_lock);
        if (__atomic_load_n(&g.revoked, __ATOMIC_ACQUIRE)) {
            return -TU_EIO;
        }
        g.event_active = true;
        g.status_phase = TUNIX_DEVICE_ACTIVE;
        if (!d.message_registers.arm())
            uncertain();
        d.provider->arm(regs(d));
    }
    return 0;
}

long ioctl(vfs::File& file, uint64_t command, vfs::Transfer& transfer, uint64_t) {
    const bool render = command == TU_RENDER_CREATE || command == TU_RENDER_IMPORT ||
                        command == TU_RENDER_CREATE_IMAGE || command == TU_RENDER_IMPORT_IMAGE ||
                        command == TU_RENDER_RESERVE || command == TU_RENDER_REISSUE_IMAGE;
    if (!render && command != TUNIX_DEVICE_IOCTL && command != TUNIX_DEVICE_CATALOG_IOCTL &&
        command != TU_DISPLAY_SURFACE_IOCTL && command != TU_RENDER_WINDOW_IOCTL) {
        return -TU_ENOTTY;
    }
    tunix_device_request request{};
    if (command == TUNIX_DEVICE_IOCTL) {
        if (!transfer.in(transfer.context, 0, &request, sizeof(request))) {
            return -TU_EFAULT;
        }
        const bool selector =
            request.operation == TUNIX_DEVICE_LEASE || request.operation == TUNIX_DEVICE_SCOPE;
        if (request.version != TUNIX_DEVICE_VERSION || request.size != sizeof(request) ||
            request.flags || request.mapping[0] || request.mapping[1] || request.descriptors[0] ||
            request.descriptors[1] || request.descriptors[2] || request.state ||
            request.generation || request.sequence || request.bytes || request.reserved[0] ||
            request.reserved[1] || ((request.id || request.epoch || request.policy) && !selector) ||
            (request.argument && request.operation != TUNIX_DEVICE_ARM &&
             request.operation != TUNIX_DEVICE_AUDIO_CONTROL &&
             request.operation != TUNIX_DEVICE_REGION_INFO)) {
            return -TU_EINVAL;
        }
    }
    auto& h = *static_cast<Handle*>(file.context);
    auto& p = *user::current_task()->process;
    // Matches clone/exec's image boundary. No task/descriptor spinlock is held.
    if (!vfs::lock(p.image_lock)) {
        return -TU_EINTR;
    }

    struct ImageUnlock {
        thread::Mutex& lock;

        ~ImageUnlock() {
            lock.unlock();
        }
    } image{p.image_lock};

    if (dying(p) || file.closing()) {
        return -TU_EPERM;
    }
    if (render || command == TU_DISPLAY_SURFACE_IOCTL || command == TU_RENDER_WINDOW_IOCTL) {
        if (h.kind != Kind::operating || !h.grant)
            return -TU_EPERM;
        auto& g = *h.grant;
        Lock control(g.control);
        auto& d = devices[g.device];
        {
            LockedIrq guard(catalog_lock);
            if (!admission(g) || !owner_is(g, p) || g.lifecycle.phase() != Phase::active)
                return -TU_EPERM;
        }
        if (render) {
            if (!d.queues.render.allocations)
                return -TU_ENOTSUP;
            if (command == TU_RENDER_RESERVE)
                return render_allocation::reserve(g.render_objects, p, transfer);
            if (command == TU_RENDER_REISSUE_IMAGE)
                return render_allocation::reissue(p, g.generation, transfer);
            if (command == TU_RENDER_CREATE || command == TU_RENDER_CREATE_IMAGE)
                return render_allocation::create(g.render_objects, p, g.generation, transfer,
                                                 command == TU_RENDER_CREATE_IMAGE);
            return render_allocation::import(p, g.generation, transfer,
                                             command == TU_RENDER_IMPORT_IMAGE);
        }
        tunix_display_surface surface{};
        if (!transfer.in(transfer.context, 0, &surface, sizeof(surface)))
            return -TU_EFAULT;
        if (surface.version != 1 || surface.size != sizeof(surface))
            return -TU_EINVAL;
        const bool release = surface.peer == -1 && !surface.bytes && !surface.address;
        if (command == TU_RENDER_WINDOW_IOCTL) {
            const auto& resources = d.queues.render;
            switch (surface.operation) {
            case TU_RENDER_WINDOW_TRANSFER:
            case TU_RENDER_PRIVATE:
                if (!resources.dma)
                    return -TU_ENOTSUP;
                return allocate_gpu(g, d, p, transfer, surface,
                                    surface.operation == TU_RENDER_PRIVATE ? GpuUse::staging
                                                                           : GpuUse::transfer);
            case TU_RENDER_RELEASE_TRANSFER:
                if (!resources.dma || !release || !surface.identity || surface.offset)
                    return -TU_EINVAL;
                return withdraw_gpu(g, d, surface.identity, GpuUse::transfer);
            case TU_RENDER_RELEASE_PRIVATE:
                if (!resources.dma || !release || !surface.offset || surface.identity)
                    return -TU_EINVAL;
                return withdraw_gpu(g, d, surface.offset, GpuUse::staging);
            default:
                const auto& aperture = resources.aperture;
                if (!aperture.bytes || !aperture.permits(surface.operation))
                    return -TU_ENOTSUP;
                return display_surface::window(g.windows, p, aperture.base, aperture.bytes,
                                               transfer, surface);
            }
        }
        if (!d.queues.surfaces.bootstrap_bytes)
            return -TU_ENOTSUP;
        // GPU SDK 7 used the surface ioctl for private staging. Honor that
        // encoding only when the grant also permits bidirectional render DMA.
        if ((surface.operation == TU_DISPLAY_PRIVATE_ALLOCATE ||
             surface.operation == TU_DISPLAY_PRIVATE_RELEASE) &&
            !d.queues.render.dma)
            return -TU_ENOTSUP;
        if (surface.operation == TU_DISPLAY_WITHDRAW && release && surface.identity &&
            !surface.offset)
            return withdraw_gpu(g, d, surface.identity, GpuUse::scanout);
        if (surface.operation == TU_DISPLAY_PRIVATE_RELEASE && release && surface.offset &&
            !surface.identity)
            return withdraw_gpu(g, d, surface.offset, GpuUse::staging);
        if (surface.operation == TU_DISPLAY_ALLOCATE)
            return allocate_gpu(g, d, p, transfer, surface, GpuUse::scanout);
        if (surface.operation == TU_DISPLAY_PRIVATE_ALLOCATE)
            return allocate_gpu(g, d, p, transfer, surface, GpuUse::staging);
        if (surface.operation != TU_DISPLAY_OFFER)
            return -TU_EINVAL;
        const auto queue = d.queues.surfaces.protected_prefix;
        return display_surface::offer(g.surfaces, p, g.dma_frames.data, driver_bytes(d) / 4096,
                                      queue, transfer, surface);
    }
    if (command == TUNIX_DEVICE_CATALOG_IOCTL) {
        return catalog(p, file, transfer);
    }
    if (h.kind == Kind::bootstrap && request.operation == TUNIX_DEVICE_MANAGER) {
        return establish(p, request, transfer, file);
    }
    if (h.kind == Kind::bootstrap && request.operation == TUNIX_DEVICE_STATUS) {
        LockedIrq guard(catalog_lock);
        request.argument = retained;
        request.bytes = __atomic_load_n(&arena_bytes, __ATOMIC_ACQUIRE);
        request.sequence = __atomic_load_n(&fault_records, __ATOMIC_ACQUIRE);
        // Copy after leaving the state lock below.
    } else if (h.kind == Kind::manager && request.operation == TUNIX_DEVICE_LEASE) {
        return lease(p, request, transfer, file);
    } else if (h.kind == Kind::manager && request.operation == TUNIX_DEVICE_SCOPE) {
        return scope(p, request, transfer, file);
    } else if (h.grant) {
        auto& g = *h.grant;
        if (h.kind == Kind::ticket && request.operation == TUNIX_DEVICE_CLAIM) {
            Lock control(g.control);
            return claim(g, p, request, transfer, file);
        }
        {
            LockedIrq guard(catalog_lock);
            // Detached owner identity remains usable for inert terminal status.
            const bool owner = g.incarnation == p.incarnation &&
                               g.image == __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE);
            if (h.kind == Kind::ticket || (h.kind == Kind::supervisor ? !manager_is(p) : !owner)) {
                return -TU_EPERM;
            }
        }
        if (request.operation == TUNIX_DEVICE_STATUS) {
            LockedIrq guard(g.event_lock);
            request.state = g.status_phase;
            if (__atomic_load_n(&g.revoked, __ATOMIC_ACQUIRE) &&
                request.state < TUNIX_DEVICE_REVOKING) {
                request.state = TUNIX_DEVICE_REVOKING;
            }
            request.generation = g.generation;
            request.argument = __atomic_load_n(&g.reason, __ATOMIC_ACQUIRE);
            request.bytes = g.status_bytes;
            request.sequence = g.event.sequence;
        } else if (request.operation == TUNIX_DEVICE_REVOKE &&
                   (h.kind == Kind::operating || h.kind == Kind::supervisor)) {
            revoke(g);
            return 0;
        } else {
            {
                LockedIrq guard(catalog_lock);
                if (!admission(g) || !owner_is(g, p)) {
                    return -TU_EPERM;
                }
            }
            if (h.kind == Kind::operating && request.operation == TUNIX_DEVICE_PREPARE) {
                Lock control(g.control);
                return prepare(g, p, request, transfer, file);
            }
            if (h.kind == Kind::operating && request.operation == TUNIX_DEVICE_ACTIVATE) {
                Lock control(g.control);
                return activate(g, p, file);
            }
            if (h.kind == Kind::operating && request.operation == TUNIX_DEVICE_REGION_INFO) {
                Lock control(g.control);
                if (!admission(g) || !g.prepared)
                    return -TU_EPERM;
                const auto index = request.argument;
                if (index > g.registers.size)
                    return -TU_EINVAL;
                request.sequence = g.registers.size;
                if (index < g.registers.size) {
                    const auto& region = devices[g.device].provider->policy->regions[index];
                    request.mapping[0] = g.registers[index];
                    request.bytes = region.bytes;
                    request.flags = region.writable;
                }
                return transfer.out(transfer.context, 0, &request, sizeof(request)) ? 0
                                                                                    : -TU_EFAULT;
            }
            if (h.kind == Kind::operating && (request.operation == TUNIX_DEVICE_GPU_INFO ||
                                              request.operation == TUNIX_DEVICE_AUDIO_INFO)) {
                Lock control(g.control);
                const auto& d = devices[g.device];
                auto info = request.operation == TUNIX_DEVICE_GPU_INFO ? d.provider->gpu_info
                                                                       : d.provider->audio_info;
                if (!admission(g) || g.lifecycle.phase() != Phase::active || !info)
                    return -TU_EPERM;
                info(d.queues, request);
                return transfer.out(transfer.context, 0, &request, sizeof(request)) ? 0
                                                                                    : -TU_EFAULT;
            }
            if (h.kind == Kind::operating && request.operation == TUNIX_DEVICE_AUDIO_CONTROL) {
                Lock control(g.control);
                auto& d = devices[g.device];
                if (!admission(g) || g.lifecycle.phase() != Phase::active || !g.io_started ||
                    !d.provider->audio_control)
                    return -TU_EPERM;
                const long result =
                    d.provider->audio_control(regs(d), d.queues, provider_frame(d, g), request);
                if (result == -TU_EIO)
                    revoke(g);
                if (result)
                    return result;
                return transfer.out(transfer.context, 0, &request, sizeof(request)) ? 0
                                                                                    : -TU_EFAULT;
            }
            if (h.kind == Kind::operating && request.operation == TUNIX_DEVICE_NIC_INFO) {
                Lock control(g.control);
                auto& d = devices[g.device];
                if (!admission(g) || g.lifecycle.phase() != Phase::active) {
                    return -TU_EPERM;
                }
                if (!d.provider->nic_info || !d.provider->nic_info(regs(d), d.queues, request))
                    return -TU_ENOTSUP;
                return transfer.out(transfer.context, 0, &request, sizeof(request)) ? 0
                                                                                    : -TU_EFAULT;
            }
            if (h.kind == Kind::operating && request.operation == TUNIX_DEVICE_START_IO) {
                Lock control(g.control);
                auto& d = devices[g.device];
                if (!admission(g) || g.lifecycle.phase() != Phase::active) {
                    return -TU_EPERM;
                }
                if (g.io_started)
                    return 0;
                if (!d.provider->start_io(regs(d), provider_frame(d, g), d.queues)) {
                    // A control command may have reached the device. Contain and
                    // reset the grant; another START cannot turn uncertainty into
                    // success or reuse its backing.
                    revoke(g);
                    return -TU_EIO;
                }
                g.io_started = true;
                return 0;
            }
            const bool display = request.operation == TUNIX_DEVICE_DISPLAY_REARM &&
                                 devices[g.device].provider->take_display_change;
            if (h.kind == Kind::interrupt &&
                (request.operation == TUNIX_DEVICE_ARM ||
                 request.operation == TUNIX_DEVICE_REARM_PENDING || display)) {
                auto& d = devices[g.device];
                LockedIrq guard(g.event_lock);
                if (!g.event_active || __atomic_load_n(&g.revoked, __ATOMIC_ACQUIRE)) {
                    return -TU_EPERM;
                }
                // Only claim the observed event. Each provider's recheck below
                // must include any work that raced the last userspace scan.
                const auto observed =
                    request.operation == TUNIX_DEVICE_ARM ? request.argument : g.event.sequence;
                if (g.event.terminal)
                    return -TU_EIO;
                if (!g.event.acknowledge(observed)) {
                    return -TU_EINVAL;
                }
                const bool changed = display && d.provider->take_display_change(regs(d), d.queues);
                if (d.provider->queue_edges) {
                    // Only a raced scan masked this vector. Unmasking also
                    // delivers any later edge held in the PCI pending array.
                    if (g.event.pending && !d.message_registers.pause_vector(false)) {
                        mask(d);
                        g.event.revoke();
                    }
                    if (g.event.readable())
                        g.notify_irq(d.provider->take_display_change != nullptr);
                    return g.event.terminal ? -TU_EIO : changed;
                }
                // For a controller that latches causes while masked, hand a fresh
                // burst back to the queue owner without toggling PCI MSI or
                // unmasking the MAC between two immediately runnable scans.
                if (d.provider->latched_irq && d.provider->pending(regs(d))) {
                    g.event.publish();
                    g.notify_irq(d.provider->take_display_change != nullptr);
                    return changed;
                }
                if (!d.message_registers.arm())
                    uncertain();
                d.provider->arm(regs(d));
                if (d.provider->pending(regs(d))) {
                    mask(d);
                    g.event.publish();
                    g.notify_irq(d.provider->take_display_change != nullptr);
                }
                return changed;
            }
            return -TU_EPERM;
        }
    } else {
        return -TU_EPERM;
    }
    return transfer.out(transfer.context, 0, &request, sizeof(request)) ? 0 : -TU_EFAULT;
}
} // namespace

bool initialize(iommu::Engine* const* units, iommu::Domain* domains, const acpi::IoFirmware& io,
                const pci::Function* const* functions, const memory::DeviceMapping* mmio,
                size_t count) {
    if (initialized || !count || count > UINT32_MAX) {
        return false;
    }
    if (!initialize_platform_group_claims()) {
        return false;
    }
    runtime_io = &io;
    if (!devices.allocate(count) || !controllers.allocate(count))
        return false;
    service_instance::DeviceCounts counts{};
    for (unsigned i = 0; i < devices.size; ++i) {
        auto& d = devices[i];
        if (!units[i] || !units[i]->interrupt_remapping_active()) {
            return false;
        }
        unsigned c = 0;
        while (c < controller_count && controllers[c].engine != units[i]) {
            ++c;
        }
        if (c == controller_count)
            controllers[controller_count++].engine = units[i];
        d.controller = &controllers[c];
        if (!units[i]->reserve_message_slot(domains[i].requester, d.message_slot))
            return false;
        const auto& f = *functions[i];
        for (size_t n = 0; n < pci::platform_inventory().count; ++n) {
            if (pci::platform_inventory().functions[n].address == f.address) {
                d.record = n + 1;
            }
        }
        const auto* ecam =
            pci::ecam_for_bus(io.ecam, io.ecam_count, f.address.segment, f.address.bus);
        uint64_t address;
        // Retained firmware displays and queue grants have incompatible
        // reset rules. A physical record can have exactly one owner.
        if (retained_displays.find({pci::platform_catalog().epoch, d.record}))
            return false;
        d.provider = reviewed_provider(f);
        if (const auto* acquired =
                pci::retained_acquisition(pci::platform_catalog().epoch, d.record))
            d.firmware_display = acquired->firmware_display;
        if (!d.provider)
            return false;
        if (d.provider->queue_edges &&
            (!d.provider->message_msix || d.provider->driver_controls_msix ||
             d.provider->latched_irq))
            return false;
        d.limits = d.provider->policy->limits;
        if (d.provider->driver_class == DriverClass::graphics)
            ++counts.display;
        else if (d.provider->driver_class == DriverClass::audio)
            ++counts.audio;
        else if (d.provider->driver_class == DriverClass::ethernet)
            ++counts.network;
        if (!ecam || !d.record || !valid_policy(*d.provider->policy) || !d.limits.iova.begin ||
            d.limits.iova.end > domains[i].arena_bytes() ||
            d.provider->private_dma_pages >= arena_pages(d) ||
            !pci::ecam_address(*ecam, f.address, 0, 4, address) || domains[i].attached) {
            return false;
        }
        d.domain = &domains[i];
        d.config = memory::map_device({address}, 1);
        d.mmio = mmio[i];
        if (!d.config.base || !d.provider->register_address(f, d.physical)) {
            return false;
        }
        auto* config = static_cast<uint8_t*>(d.config.base);
        d.command = reinterpret_cast<volatile uint16_t*>(config + 4);
        if (*d.command & 4)
            return false;
        const auto cap = f.capabilities[pci::msix];
        pci::message_table::Bar bars[6]{};
        uint8_t snapshot[256];
        if (d.provider->message_msix || d.provider->validate_transport) {
            const auto* acquired =
                pci::retained_acquisition(pci::platform_catalog().epoch, d.record);
            if (!acquired || f.ambiguous_capabilities)
                return false;
            for (size_t n = 0; n < acquired->count; ++n) {
                const auto& extent = acquired->extents[n];
                if (extent.index >= 6 || bars[extent.index].bytes ||
                    extent.range.end <= extent.range.begin)
                    return false;
                bars[extent.index] = {extent.range.end - extent.range.begin, !extent.io,
                                      extent.range.begin};
            }
            const auto* volatile_config = reinterpret_cast<volatile uint8_t*>(config);
            for (size_t n = 0; n < sizeof(snapshot); ++n)
                snapshot[n] = volatile_config[n];
        }
        if (const auto bytes = d.provider->transport_bytes) {
            d.queues.transport = memory::allocate(bytes, d.provider->transport_align);
            if (!d.queues.transport)
                return false;
        }
        const auto& policy = *d.provider->policy;
        if (d.provider->validate_transport &&
            !d.provider->validate_transport(snapshot, bars, cap, policy, d.queues.transport))
            return false;

        pci::message_table::Region table{}, pending{};
        if (d.provider->message_msix) {
            uint16_t vectors;
            if (!pci::message_table::decode(snapshot, cap, bars, vectors, table, pending))
                return false;
            for (size_t i = 0; i < policy.region_count; ++i) {
                const auto& window = policy.regions[i];
                const pci::message_table::Region protected_regions[]{table, pending};
                for (const auto protected_region : protected_regions)
                    if (window.bar == protected_region.bar &&
                        window.offset <
                            uint64_t(protected_region.offset) + protected_region.bytes &&
                        protected_region.offset < window.offset + window.bytes)
                        return false;
            }
            uint64_t base;
            if (!pci::assigned_memory_bar(f, table.bar, base))
                return false;
            uint64_t table_address;
            if (__builtin_add_overflow(base, uint64_t(table.offset), &table_address))
                return false;
            const auto offset = table_address % memory::page_size;
            const auto pages = (offset + table.bytes + memory::page_size - 1) / memory::page_size;
            d.message_table = memory::map_device({table_address - offset}, pages);
            if (!d.message_table.base ||
                !d.message_registers.initialize_msix(
                    reinterpret_cast<volatile uint16_t*>(config + cap + 2),
                    reinterpret_cast<volatile uint32_t*>(uintptr_t(d.message_table.base) + offset),
                    vectors, 0))
                return false;
        } else {
            const auto cap = f.capabilities[pci::msi];
            if (!cap || !d.message_registers.initialize_msi(
                            reinterpret_cast<volatile uint16_t*>(config + cap + 2),
                            reinterpret_cast<volatile uint32_t*>(config + cap + 4),
                            reinterpret_cast<volatile uint16_t*>(config + cap + 12)))
                return false;
        }
        if (d.provider->discover_queues) {
            // The capability layout is now verified and bus mastering is off.
            // Snapshot geometry before any grant, so all charges and mappings agree.
            if (!d.provider->discover_queues(regs(d), d.queues))
                return false;
            // A backend can narrow a retained resource, never invent a new
            // aperture or loan a control register or interrupt-table page.
            const auto& render = d.queues.render;
            const auto& window = render.aperture;
            if (!render.valid(bars, memory::page_size,
                              d.provider->driver_class == DriverClass::graphics,
                              d.limits.dma_access == (device_read | device_write)) ||
                window.overlaps(bars, d.provider->register_bar, 0, d.provider->register_bytes) ||
                window.overlaps(bars, table.bar, table.offset, table.bytes) ||
                window.overlaps(bars, pending.bar, pending.offset, pending.bytes))
                return false;
            for (size_t i = 0; i < policy.region_count; ++i) {
                const auto& region = policy.regions[i];
                if (window.overlaps(bars, region.bar, region.offset, region.bytes))
                    return false;
            }
            if (d.queues.surfaces.bootstrap_bytes) {
                const auto& surface = d.queues.surfaces;
                if (d.provider->driver_class != DriverClass::graphics ||
                    surface.protected_prefix > surface.bootstrap_bytes ||
                    ((surface.protected_prefix | surface.bootstrap_bytes) &
                     (memory::page_size - 1)) ||
                    d.provider->private_dma_pages)
                    return false;
                d.limits.dma_bytes = surface.bootstrap_bytes;
            } else {
                const uint64_t tail = d.provider->private_dma_pages * memory::page_size;
                if (!d.queues.queue_bytes || d.queues.queue_bytes % memory::page_size ||
                    tail > d.limits.dma_bytes || d.queues.queue_bytes > d.limits.dma_bytes - tail)
                    return false;
                d.limits.dma_bytes = d.queues.queue_bytes + tail;
            }
            d.limits.iova.end = d.limits.iova.begin + d.limits.dma_bytes;
            if (!within(d.limits, d.provider->policy->limits))
                return false;
        }
    }
    const auto& catalog = pci::platform_catalog();
    counts.display += retained_displays.count();
    if (!user::prepare_service_devices(catalog.epoch, catalog.count, counts))
        return false;
    for (unsigned i = 0; i < controller_count; ++i) {
        auto& c = controllers[i];
        if (!c.fault_buffer.allocate(c.engine->fault_record_capacity()) ||
            !irq::create_message(c.fault_message, fault_interrupt, &c) ||
            !c.engine->configure_fault_interrupt(c.fault_message.vector,
                                                 x86::current_cpu().apic_id.value) ||
            !thread::create(worker, &c)) {
            return false;
        }
    }
    for (auto& d : devices) {
        if (!thread::create(device_worker, &d)) {
            return false;
        }
    }
    for (const auto& d : devices)
        kernel::devtree::candidate(d.record, d.provider->driver_path);
    initialized = true;
    console::printf("device: catalog group gate ready epoch=%u groups=%u\n",
                    pci::platform_catalog().epoch, uint64_t(pci::platform_catalog().groups));
    console::printf("device: reviewed bindings=%u runtime fault IRQ active\n", uint64_t(count));
    if (TUNIX_IOMMU_USER_LAB) {
        console::printf("device: scoped EDU manager bootstrap ready; runtime fault IRQ active\n");
    }
    return true;
}

bool initialize_lab(iommu::Engine* const units[2], iommu::Domain* domains,
                    const acpi::IoFirmware& io, const pci::Function* const functions[2],
                    const memory::DeviceMapping* mmio) {
    return TUNIX_IOMMU_USER_LAB && initialize(units, domains, io, functions, mmio, 2);
}

bool owns_engine(const iommu::Engine& engine) {
    for (unsigned i = 0; i < controller_count; ++i) {
        if (controllers[i].engine == &engine) {
            return initialized;
        }
    }
    return false;
}

bool bootstrap(user::Process& p) {
    if (!TUNIX_IOMMU_USER_LAB) {
        return true;
    }
    if (!initialized) {
        return false;
    }
    auto* file = make_file(Kind::bootstrap, nullptr);
    if (!file) {
        return false;
    }
    const auto fd = vfs::install_reference(*p.files, *file, false);
    vfs::put(file);
    return fd == 3;
}

bool may_publish_render(const user::Process& owner) {
    // Cold listener setup. The public endpoint introduces the driver to
    // ordinary applications. A display or seat role alone cannot do so.
    LockedIrq guard(catalog_lock);
    for (const auto& device : devices) {
        const auto* grant = device.grant;
        if (device.queues.render.allocations && grant && admission(*grant) &&
            owner_is(*grant, owner) && grant->lifecycle.phase() == Phase::active)
            return true;
    }
    return false;
}

static bool eligible_for_service(const Device& device, const service_policy::Profile& profile) {
    for (size_t i = 0; i < profile.device_count; ++i)
        if (profile.devices[i].policy == device.provider->policy)
            return true;
    return false;
}

long service_device_count(const service_policy::Profile& profile) {
    size_t count = retained_displays.count(&profile);
    for (const auto& device : devices)
        count += eligible_for_service(device, profile);
    return count <= INT32_MAX ? long(count) : -TU_EOVERFLOW;
}

// Snapshot a candidate for image selection. Grant installation rechecks this
// exact identity under its owner's lock if another launch wins the race.
long select_driver(const service_policy::Profile& profile, service_instance::DeviceIdentity& exact,
                   service_policy::Launch& launch, unsigned ordinal) {
    // A retained display has its own ownership lock. Check it first, in the
    // same order for indexed and unindexed launch. Never nest that lock under
    // the queue/IRQ catalog lock or move a restart to another controller.
    long refusal = -TU_ENODEV;
    if (!exact.empty()) {
        if (ordinal)
            return -TU_EINVAL;
        if (retained_displays.find(exact, &profile))
            return retained_displays.select(profile, exact, launch, 0);
    } else if (ordinal) {
        const auto retained = retained_displays.count(&profile);
        if (ordinal <= retained)
            return retained_displays.select(profile, exact, launch, ordinal);
        ordinal -= retained;
    } else if (profile.role == service_image::Role::gpu_driver) {
        refusal = retained_displays.select(profile, exact, launch, 0);
        if (!refusal)
            return 0;
    }
    if (!initialized)
        return refusal;
    const auto epoch = pci::platform_catalog().epoch;
    LockedIrq guard(catalog_lock);
    if (!exact.empty() && exact.epoch != epoch)
        return -TU_ENODEV;
    const bool indexed = ordinal != 0;
    bool eligible = false;
    // Enumerate the verified boot display first, then the remaining matches
    // in catalog order. Exact restarts still compare the full identity.
    const bool prefer_boot = indexed && profile.role == service_image::Role::gpu_driver;
    for (unsigned pass = 0; pass <= unsigned(prefer_boot); ++pass) {
        for (const auto& d : devices) {
            if (prefer_boot && d.firmware_display != (pass == 0))
                continue;
            if (!eligible_for_service(d, profile) || (!exact.empty() && exact.record != d.record))
                continue;
            // The controlled launcher enumerates the boot inventory in the same
            // order as service_device_count. Restart instead carries an exact ID.
            if (ordinal && --ordinal)
                continue;
            eligible = true;
            if (d.grant || __atomic_load_n(&d.controller->failed, __ATOMIC_ACQUIRE)) {
                if (indexed)
                    return -TU_EBUSY;
                continue;
            }
            exact = {epoch, d.record};
            __builtin_memcpy(launch.executable, d.provider->driver_path, sizeof(launch.executable));
            launch.device_policy = d.provider->policy->id;
            return 0;
        }
    }
    return eligible ? -TU_EAGAIN : refusal;
}

long service_grant(user::Process& p, const service_policy::Profile& profile,
                   service_instance::DeviceIdentity exact, const char* executable) {
    if (!exact.empty() && !exact.valid())
        return -TU_EINVAL;
    const auto epoch = pci::platform_catalog().epoch;
    if (exact.valid() && exact.epoch != epoch)
        return -TU_ENODEV;
    if (auto* display = retained_displays.find(exact, &profile)) {
        const auto result = display->grant(p);
        if (!result)
            kernel::devtree::bind(exact.record, executable);
        return result;
    }
    if (!initialized) {
        KLOG(warning, "device", "service grant refused: runtime not initialized");
        return -TU_ENODEV; // Physical handoff remains a separate qualification gate.
    }
    // A compiled profile may cover several hardware backends. Selection still
    // charges the actual policy and exact catalog identity; restart never moves
    // to another free device. The caller supplies a trusted controlled-launch
    // profile, not a userspace device-family selector.
    bool available = false;
    for (const auto& d : devices) {
        available |=
            eligible_for_service(d, profile) && (exact.empty() || d.record == exact.record);
    }
    if (!available) {
        KLOG(warning, "device", "no eligible binding devices=%u rules=%u", uint64_t(devices.size),
             uint64_t(profile.device_count));
        for (const auto& d : devices)
            KLOG(warning, "device", "available policy=%u record=%u",
                 uint64_t(d.provider->policy->id), d.record);
        return -TU_ENODEV;
    }
    auto* storage = memory::allocate(sizeof(Grant), alignof(Grant));
    if (!storage) {
        return -TU_ENOMEM;
    }
    Grant* g = nullptr;
    {
        LockedIrq guard(catalog_lock);
        if (!dying(p) && generation != UINT64_MAX) {
            for (unsigned i = 0; i < devices.size; ++i) {
                if (eligible_for_service(devices[i], profile) && !devices[i].grant &&
                    (exact.empty() || devices[i].record == exact.record) &&
                    !__atomic_load_n(&devices[i].controller->failed, __ATOMIC_ACQUIRE)) {
                    g = new (storage) Grant(++generation, i);
                    if (!user::service_device_charge(p, devices[i].provider->policy->id,
                                                     {epoch, devices[i].record}, devices[i].limits,
                                                     g->service_charge)) {
                        g->~Grant();
                        g = nullptr;
                        continue;
                    }
                    const auto& catalog = pci::platform_catalog();
                    g->authority = {catalog.epoch, p.incarnation,
                                    catalog.records[devices[i].record - 1].group,
                                    devices[i].provider->policy, devices[i].limits};
                    g->service_owner = &p;
                    user::retain(p);
                    ++retained;
                    devices[i].grant = g;
                    retain(*g);
                    break;
                }
            }
        }
    }
    if (!g) {
        memory::deallocate(storage);
        return -TU_EAGAIN;
    }
    auto& d = devices[g->device];
    auto& c = *d.controller;
    const AdmissionProvider provider{&c, review_member};
    long result = 0;
    {
        Lock control(g->control);
        {
            Lock groups(group_control);
            Lock unit(c.engine->submission_mutex());
            const auto error = platform_group_claims().acquire(g->authority, d.record, d.limits,
                                                               provider, g->lifecycle, g->group);
            if (error != AdmissionError::none) {
                result = error == AdmissionError::busy ? -TU_EBUSY : -TU_ENOTSUP;
            }
        }
        auto* file = result ? nullptr : make_file(Kind::operating, g);
        vfs::Reservation reservation;
        if (!result) {
            result = file ? vfs::reserve_descriptors(*p.files, 1, reservation) : -TU_ENOMEM;
        }
        if (!result && reservation.slots()[0] != 0) {
            result = -TU_EINVAL; // Fixed controlled-start operating slot.
        }
        if (!result) {
            Lock groups(group_control);
            Lock unit(c.engine->submission_mutex());
            if (platform_group_claims().revalidate(g->authority, provider, g->group) !=
                AdmissionError::none) {
                result = -TU_EIO;
            } else {
                LockedIrq guard(catalog_lock);
                const vfs::Descriptor descriptor{file,
                                                 TU_RIGHT_IOCTL | TU_RIGHT_POLL | TU_RIGHT_STAT};
                if (dying(p) || !admission(*g) ||
                    !vfs::commit_descriptors(*p.files, reservation, &descriptor)) {
                    result = -TU_EPERM;
                } else {
                    // The whole immutable role bundle was reserved before this
                    // publication. CPU and resource-lifetime pins are distinct.
                    g->consumed = true;
                    g->owner = &p;
                    g->incarnation = p.incarnation;
                    g->image = p.image_epoch;
                    user::retain(p);
                    __atomic_add_fetch(&p.device_claims, 1u, __ATOMIC_RELEASE);
                    g->space = p.space;
                    user::retain_space(*g->space);
                }
            }
        }
        vfs::cancel_descriptors(*p.files, reservation);
        vfs::put(file);
        if (result)
            revoke(*g);
        else
            // The control gate excludes teardown until the binding is visible.
            kernel::devtree::bind(d.record, executable);
    }
    put(g);
    return result;
}

void owner_lost(user::Process& p) {
    if (!initialized) {
        return;
    }
    LockedIrq guard(catalog_lock);
    const bool loss = manager == &p;
    if (loss) {
        manager_dead = true;
    }
    for (auto& d : devices) {
        if (d.grant && ((loss && !d.grant->service_owner) || d.grant->owner == &p ||
                        d.grant->service_owner == &p)) {
            revoke(*d.grant, TUNIX_DEVICE_REASON_OWNER_LOST);
        }
    }
    if (loss) {
        wake_worker(controllers[0]);
    }
}

void exec_detach(user::Process& p) {
    owner_lost(p);
    cpu_retired.wait(
        [](void* pointer) {
            return !__atomic_load_n(&static_cast<user::Process*>(pointer)->device_claims,
                                    __ATOMIC_ACQUIRE);
        },
        &p);
}

bool may_fork(const user::Process& p) {
    return !__atomic_load_n(&p.device_claims, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&p.retained_display_claim, __ATOMIC_ACQUIRE);
}
} // namespace kernel::device

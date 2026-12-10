#include <kernel/intel_display.hpp>
#include <kernel/intel_display_policy.hpp>
#include <kernel/debug.hpp>
#include <kernel/dmar_handoff.hpp>
#include <kernel/drivers/intel_stolen.hpp>
#include <kernel/clock.hpp>
#include <kernel/pci_catalog.hpp>
#include <tunix/intel_display.h>
#include "../../proc/user_internal.hpp"

namespace kernel::device::intel_display {
namespace {
constexpr uint64_t page = memory::page_size;
constexpr char driver_path[] = "/usr/libexec/drivers/intel-gpu-drv";

struct Surface {
    Surface* next{};
    OwnedArray<uint64_t> frames;
    service_instance::Charge charge{};
    uint64_t identity{}, offset{}, address{};
    bool uncertain{};
};

struct Lease;

struct Adapter {
    iommu::Engine* engine{};
    iommu::Scope scope{};
    service_instance::DeviceIdentity device{};
    thread::Mutex lock;
    volatile uint64_t* ggtt{};
    uint64_t bytes{}, iova{}, first_firmware_page{}, after_firmware_page{};
    uint64_t framebuffer_bytes{};
    uint64_t generation{}, owner{};
    bool failed{};
    Lease* retained{}; ///< Uncertain bindings retain storage and quota through reboot.
};

struct Lease {
    Adapter* adapter{};
    user::Process* process{};
    user::Space* space{};
    uint64_t image{};
    Surface* surfaces{};
    service_instance::Charge charge{};
};

constinit OwnedArray<Adapter> adapters;
size_t used;
SpinLock ownership;

struct Unlock {
    thread::Mutex& mutex;
    ~Unlock() { mutex.unlock(); }
};

Adapter* lookup(service_instance::DeviceIdentity id) {
    for (size_t i = 0; i < used; ++i)
        if (adapters[i].device == id)
            return &adapters[i];
    return nullptr;
}

uint64_t find_space(const Adapter& a, size_t pages) {
    // Preserve every nonzero firmware entry, including non-present entries
    // with reserved bits. Keep the inherited framebuffer and both end pages
    // out of allocations even if a register read later reports them empty.
    size_t run = 0;
    for (size_t i = 1; i + 1 < a.bytes / page; ++i) {
        if ((i >= a.first_firmware_page && i < a.after_firmware_page) || a.ggtt[i])
            run = 0;
        else if (++run == pages)
            return (i + 1 - run) * page;
    }
    return 0;
}

enum class Mapping { complete, refused, uncertain };

Mapping translate(Adapter& a, Surface& s, bool bind) {
    iommu::Engine::Completion completion;
    const auto deadline = clock::now() + 1000000000;
    for (;;) {
        auto& mutex = a.engine->submission_mutex();
        if (!mutex.lock()) return Mapping::refused;
        const auto admission = a.engine->admission(3, !bind);
        bool submitted = false;
        if (admission == iommu::QueueSpace::ready)
            submitted = a.engine->update_retained(a.scope, a.iova + s.offset,
                                                  bind ? s.frames.data : nullptr,
                                                  s.frames.size, completion);
        mutex.unlock();
        if (submitted)
            return a.engine->wait(completion) ? Mapping::complete : Mapping::uncertain;
        if (!a.engine->healthy())
            return Mapping::uncertain;
        if (admission != iommu::QueueSpace::busy || clock::now() >= deadline)
            return Mapping::refused;
        thread::sleep_until(clock::now() + 1000000);
    }
}

// Adapt Linux i915 v6.12 intel_ggtt.c gen8_ggtt_pte_encode and
// gen8_ggtt_insert_entries. This Gen12 backend uses UC, aligned 64-bit CPU
// writes with posted readback. i915's gen8_ggtt_invalidate needs the flush
// register for WC mappings. There is no GuC submission in this profile.
bool write_ggtt(Adapter& a, const Surface& s, bool bind) {
    auto* pte = a.ggtt + s.offset / page;
    const auto base = a.iova + s.offset;
    for (size_t i = 0; i < s.frames.size; ++i)
        if (pte[i] != (bind ? 0 : (base + i * page) | 1))
            return false;
    for (size_t i = 0; i < s.frames.size; ++i)
        pte[i] = bind ? (base + i * page) | 1 : 0;
    for (size_t i = 0; i < s.frames.size; ++i)
        if (pte[i] != (bind ? (base + i * page) | 1 : 0))
            return false;
    return true;
}

void free_surface(Surface& s) {
    for (auto frame : s.frames)
        if (frame && !memory::pages.release(frame))
            debug::panic("intel-display", "surface frame release failed");
    user::service_release_charge(s.charge);
    s.~Surface();
    memory::deallocate(&s);
}

void quarantine(Lease& lease, Surface& s) {
    if (s.address && !user::revoke_device(*lease.space, s.address, &s))
        debug::panic("intel-display", "surface CPU retirement failed");
    s.address = 0;
    s.uncertain = true;
    {
        LockedIrq guard(ownership);
        lease.adapter->failed = true;
    }
    KLOG(error, "intel-display", "binding retained after uncertain retirement record=%u",
         lease.adapter->device.record);
}

bool retire(Lease& lease, Surface& s) {
    if (s.uncertain)
        return false;
    if (s.address && !user::revoke_device(*lease.space, s.address, &s))
        debug::panic("intel-display", "surface CPU retirement failed");
    s.address = 0;
    // This stage never writes a plane address or submits GPU commands.
    // Consequently all bindings are idle. A future arm operation must add
    // a hardware retirement proof here before removing a referenced PTE.
    if (!write_ggtt(*lease.adapter, s, false) ||
        translate(*lease.adapter, s, false) != Mapping::complete) {
        quarantine(lease, s);
        return false;
    }
    return true;
}

long bind(Lease& lease, tunix_intel_display& r, vfs::Transfer& transfer) {
    auto& a = *lease.adapter;
    if (!r.bytes || (r.bytes & (page - 1)) || r.bytes >= a.bytes ||
        r.identity || r.address || r.offset)
        return -TU_EINVAL;
    const auto pages = r.bytes / page;
    const auto offset = find_space(a, pages);
    if (!offset)
        return -TU_ENOSPC;
    if (a.generation == UINT64_MAX)
        return -TU_EOVERFLOW;

    auto* storage = memory::allocate(sizeof(Surface), alignof(Surface));
    if (!storage)
        return -TU_ENOMEM;
    auto* surface = new (storage) Surface;
    auto& s = *surface;
    s.offset = offset;
    if (!user::service_display_charge(*lease.process, r.bytes, s.charge) ||
        !s.frames.allocate(pages)) {
        free_surface(s);
        return -TU_ENOMEM;
    }
    for (auto& frame : s.frames) {
        frame = memory::pages.allocate(1, 1, 0, iommu::Engine::dma_physical_end);
        if (!frame) {
            free_surface(s);
            return -TU_ENOMEM;
        }
        __builtin_memset(memory::physical_pointer({frame}), 0, page);
    }
    s.address = user::reserve_device_pages(*lease.space, s.frames.data, pages, &s);
    if (!s.address) {
        free_surface(s);
        return -TU_ENOMEM;
    }
    const auto mapped = translate(a, s, true);
    if (mapped == Mapping::refused) {
        if (!user::revoke_device(*lease.space, s.address, &s))
            debug::panic("intel-display", "surface CPU rollback failed");
        free_surface(s);
        return -TU_EAGAIN;
    }
    s.next = lease.surfaces;
    lease.surfaces = &s;
    if (mapped != Mapping::complete || !write_ggtt(a, s, true)) {
        quarantine(lease, s);
        return -TU_EIO;
    }
    s.identity = ++a.generation;
    r.identity = s.identity;
    r.offset = offset;
    r.address = s.address;
    const bool copied = transfer.out(transfer.context, 0, &r, sizeof(r));
    if (copied && user::activate_device(*lease.space, s.address, &s))
        return 0;
    if (retire(lease, s)) {
        lease.surfaces = s.next;
        free_surface(s);
    }
    return copied ? -TU_EIO : -TU_EFAULT;
}

long ioctl(vfs::File& file, uint64_t command, vfs::Transfer& transfer, uint64_t) {
    auto& lease = *static_cast<Lease*>(file.context);
    auto& p = *user::current_task()->process;
    if (command != TUNIX_INTEL_DISPLAY_IOCTL)
        return -TU_ENOTTY;
    if (&p != lease.process)
        return -TU_EPERM;
    tunix_intel_display r;
    if (!transfer.in(transfer.context, 0, &r, sizeof(r)))
        return -TU_EFAULT;
    if (r.version != TUNIX_INTEL_DISPLAY_VERSION || r.size != sizeof(r) || r.reserved)
        return -TU_EINVAL;
    if (!vfs::lock(p.image_lock))
        return -TU_EINTR;
    Unlock image{p.image_lock};
    if (lease.image != p.image_epoch || file.closing() ||
        user::active_service_role(p) != service_image::Role::gpu_driver)
        return -TU_EPERM;
    auto& a = *lease.adapter;
    if (!a.lock.lock())
        return -TU_EINTR;
    Unlock control{a.lock};
    if (a.failed || !a.engine->healthy())
        return -TU_EIO;

    if (r.operation == TU_INTEL_DISPLAY_BIND)
        return bind(lease, r, transfer);
    if (r.address || r.bytes || r.offset)
        return -TU_EINVAL;
    if (r.operation == TU_INTEL_DISPLAY_INFO && !r.identity) {
        r.bytes = a.framebuffer_bytes;
        r.offset = a.bytes;
        return transfer.out(transfer.context, 0, &r, sizeof(r)) ? 0 : -TU_EFAULT;
    }
    if (r.operation != TU_INTEL_DISPLAY_RELEASE || !r.identity)
        return -TU_EINVAL;
    auto** entry = &lease.surfaces;
    while (*entry && (*entry)->identity != r.identity)
        entry = &(*entry)->next;
    if (!*entry)
        return -TU_ENOENT;
    auto* s = *entry;
    if (!retire(lease, *s))
        return -TU_EIO;
    *entry = s->next;
    free_surface(*s);
    return 0;
}

void release(vfs::File& file) {
    auto& lease = *static_cast<Lease*>(file.context);
    auto& a = *lease.adapter;
    if (!a.lock.lock())
        debug::panic("intel-display", "lease retirement outside thread context");
    // Last file reference follows the last operation. Pin an uncertain lease
    // and its charge through reboot, but remove every CPU alias.
    auto** entry = &lease.surfaces;
    while (*entry) {
        auto* s = *entry;
        if (!retire(lease, *s)) {
            entry = &s->next;
            continue;
        }
        *entry = s->next;
        free_surface(*s);
    }
    if (lease.surfaces)
        a.retained = &lease;
    a.lock.unlock();
    {
        LockedIrq guard(ownership);
        a.owner = 0;
    }
    __atomic_store_n(&lease.process->intel_display_claim, false, __ATOMIC_RELEASE);
    user::release_space(*lease.space);
    if (lease.surfaces)
        return;
    user::service_release_charge(lease.charge);
    user::put(*lease.process);
    lease.~Lease();
    memory::deallocate(&lease);
}

const vfs::Operations operations{.read = nullptr, .write = nullptr, .ioctl = ioctl, .release = release, .mandatory_cloexec = true};
}

static bool enroll_requester(iommu::Engine& engine, const iommu::Scope& scope, size_t index,
            const intel_gop::Resources& resources) {
    if (used == adapters.size)
        return false;
    const auto& catalog = pci::platform_catalog();
    if (!engine.covers(catalog.epoch, scope.segment, scope.requester))
        return false;
    const auto& frame = memory::boot_information().framebuffer();
    const auto bytes = uint64_t(resources.table_bytes / sizeof(uint64_t)) * page;
    const auto iova = engine.retained_window(scope, bytes);
    if (!iova)
        return false;
    const auto map = memory::map_device({resources.registers + resources.table_offset},
                                        resources.table_bytes / page);
    if (!map.base)
        return false;
    auto& a = adapters[used++];
    a.device = {catalog.epoch, index + 1};
    a.scope = scope;
    a.engine = &engine;
    a.ggtt = static_cast<volatile uint64_t*>(map.base);
    a.bytes = bytes;
    a.iova = iova;
    a.framebuffer_bytes = frame.bytes;
    a.first_firmware_page = (frame.address - resources.aperture) / page;
    a.after_firmware_page = (frame.address - resources.aperture + frame.bytes + page - 1) / page;
    return true;
}

void enroll(iommu::Engine* engines, const iommu::TakeoverPlan& plan,
            const pci::Inventory& inventory) {
    size_t candidates = 0;
    for (size_t i = 0; i < inventory.count; ++i)
        candidates += iommu::dmar::retained_graphics(i) != nullptr;
    if (!candidates || !adapters.allocate(candidates))
        return;
    const auto& catalog = pci::platform_catalog();
    for (size_t u = 0; u < plan.count(); ++u) {
        auto scope = plan.unit(u)->scope;
        for (size_t ordinal = 0; const auto* dma = plan.preserved(u, ordinal); ++ordinal) {
            scope.requester = dma->requester;
            for (size_t i = 0; i < catalog.count; ++i) {
                const auto& record = catalog.records[i];
                if (record.address.segment != scope.segment || record.requester != scope.requester)
                    continue;
                const auto* graphics = iommu::dmar::retained_graphics(i);
                if (graphics && !enroll_requester(engines[u], scope, i, *graphics))
                    KLOG(warning, "intel-display", "retained requester unavailable record=%u", uint64_t(i + 1));
                break;
            }
        }
    }
}

size_t count() { return used; }
bool contains(service_instance::DeviceIdentity id) { return lookup(id); }

long select(service_instance::DeviceIdentity& exact, service_policy::Launch& launch, unsigned ordinal) {
    LockedIrq guard(ownership);
    if (ordinal > used)
        return -TU_ENODEV;
    for (size_t i = 0; i < used; ++i) {
        auto& a = adapters[i];
        if ((!exact.empty() && exact != a.device) || (ordinal && ordinal != i + 1))
            continue;
        if (a.failed || !a.engine->healthy() || a.owner) {
            if (ordinal || exact.valid())
                return a.owner ? -TU_EBUSY : -TU_EIO;
            continue;
        }
        exact = a.device;
        __builtin_memset(launch.executable, 0, sizeof(launch.executable));
        __builtin_memcpy(launch.executable, driver_path, sizeof(driver_path));
        launch.device_policy = policy.id;
        return 0;
    }
    return -TU_ENODEV;
}

long grant(user::Process& p, service_instance::DeviceIdentity id) {
    auto* adapter = lookup(id);
    if (!adapter)
        return -TU_ENODEV;
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    auto* context = memory::allocate(sizeof(Lease), alignof(Lease));
    if (!storage || !context) {
        memory::deallocate(storage);
        memory::deallocate(context);
        return -TU_ENOMEM;
    }
    auto& lease = *new (context) Lease;
    long error = 0;
    {
        LockedIrq guard(ownership);
        if (adapter->failed || !adapter->engine->healthy())
            error = -TU_EIO;
        else if (adapter->owner)
            error = -TU_EBUSY;
        else {
            // Select a process/device identity using the same ledger as other
            // drivers. Charge surface bytes separately on each allocation.
            auto limits = policy.limits;
            limits.dma_bytes = adapter->bytes;
            limits.iova = {adapter->iova, adapter->iova + adapter->bytes};
            if (!user::service_device_charge(p, policy.id, id, limits, lease.charge, true))
                error = -TU_EPERM;
            else
                adapter->owner = p.incarnation;
        }
    }
    if (error) {
        lease.~Lease();
        memory::deallocate(context);
        memory::deallocate(storage);
        return error;
    }
    lease.adapter = adapter;
    lease.process = &p;
    lease.image = p.image_epoch;
    lease.space = p.space;
    __atomic_store_n(&p.intel_display_claim, true, __ATOMIC_RELEASE);
    user::retain(p);
    user::retain_space(*p.space);
    auto& file = *new (storage) vfs::File;
    file.context = &lease;
    file.operations = &operations;
    const auto fd = vfs::install_reference(*p.files, file, true);
    vfs::put(&file);
    if (fd > 0)
        vfs::close(*p.files, unsigned(fd));
    return fd == 0 ? 0 : fd < 0 ? fd : -TU_EIO;
}
}

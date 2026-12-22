// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "intel_plane.hpp"
#include "intel_ddc.hpp"
#include "intel_tmds.hpp"
#include <kernel/intel_display.hpp>
#include <kernel/device_tree.hpp>
#include <kernel/display_surface.hpp>
#include <kernel/intel_display_policy.hpp>
#include <kernel/debug.hpp>
#include <kernel/display.hpp>
#include <kernel/cpu.hpp>
#include <kernel/irq_state.hpp>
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
    user::DeviceCharge charge{};
    uint64_t identity{}, offset{}, address{};
    bool uncertain{};
    bool staging{};
    bool flushed{};
    display_surface::Offer* offers{};
};

struct Lease;

#if TUNIX_INTEL_DISPLAY_RECOVERY_TEST == 3
struct FlipMetrics {
    uint64_t count{}, writeback_bytes{}, writeback_ns{}, total_ns{}, late{}, frame_intervals{};
};
#endif

struct Adapter {
    iommu::Engine* engine{};
    iommu::Scope scope{};
    service_instance::DeviceIdentity device{};
    thread::Mutex lock, ddc_lock;
    volatile uint64_t* ggtt{};
    volatile uint32_t* registers{};
    InheritedPlane plane;
    Ddc ddc;
    ComboTmds tmds;
    Surface* front{};
    uint64_t bytes{}, iova{}, first_firmware_page{}, after_firmware_page{};
    uint64_t framebuffer_bytes{}, active_bytes{};
    uint32_t active_width{}, active_height{}, active_pitch{};
    uint32_t refresh_mhz{};
    uint64_t generation{}, owner{};
    bool failed{}, edid_seen{}, edid_present{};
    Lease* retained{}; ///< Uncertain bindings retain storage and quota through reboot.
#if TUNIX_INTEL_DISPLAY_RECOVERY_TEST == 1
    bool injected{};
#elif TUNIX_INTEL_DISPLAY_RECOVERY_TEST == 3
    FlipMetrics metrics[2];
    uint64_t flip_index{};
#endif
};

struct Lease {
    Adapter* adapter{};
    user::Process* process{};
    user::Space* space{};
    uint64_t image{};
    Surface* surfaces{};
    user::DeviceCharge charge{};
};

constinit OwnedArray<Adapter> adapters;
size_t used;
SpinLock ownership;

struct Unlock {
    thread::Mutex& mutex;

    ~Unlock() {
        mutex.unlock();
    }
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
        if (!mutex.lock())
            return Mapping::refused;
        const auto admission = a.engine->admission(3, !bind);
        bool submitted = false;
        if (admission == iommu::QueueSpace::ready)
            submitted = a.engine->update_retained(a.scope, a.iova + s.offset,
                                                  bind ? s.frames.data : nullptr, s.frames.size,
                                                  completion);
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

display::EmergencyScanout emergency_view(const Adapter& a, const Surface* surface) {
    if (!surface)
        return {};
    return {surface->frames.data, a.active_width, a.active_height, a.active_pitch};
}

bool restore(Lease& lease) {
    auto& adapter = *lease.adapter;
    auto* front = adapter.front;
    if (!front)
        return true;
    const bool restored =
        adapter.tmds.modified()
            ? adapter.tmds.restore(front->offset)
            : adapter.plane.arm(adapter.registers, front->offset, adapter.plane.surface);
    if (!restored) {
        quarantine(lease, *front);
        return false;
    }
    display::emergency_scanout({});
    adapter.front = nullptr;
    adapter.active_bytes = adapter.framebuffer_bytes;
    adapter.active_width = adapter.plane.width;
    adapter.active_height = adapter.plane.height;
    adapter.active_pitch = adapter.plane.pitch;
    KLOG(info, "intel-display", "retired scanout and restored firmware plane");
    return true;
}

uint64_t flush_surface(Surface& surface, uint64_t offset, uint64_t bytes) {
    // Display may read independently of the CPU caches. Write back the new
    // buffer before arming it, then leave the old mapping pinned until latch.
    const auto end = offset + bytes;
    uint64_t written = 0;
    while (offset < end) {
        const auto i = offset / page;
        const auto start = offset % page;
        const auto limit = end - i * page < page ? end - i * page : page;
        auto* data = static_cast<char*>(memory::physical_pointer({surface.frames[i]}));
        // A page bounds the interrupt exclusion. Keep the capability read,
        // instructions and completion fence on the same CPU.
        x86::IrqGuard irq;
        const auto& caps = x86::current_cpu().capabilities;
        const unsigned reported = caps.clflush_line_bytes;
        const unsigned line = reported && page % reported == 0 ? reported : sizeof(uint64_t);
        const auto first = start - start % line;
#if TUNIX_INTEL_DISPLAY_RECOVERY_TEST == 3
        written += ((limit - first + line - 1) / line) * line;
#endif
        if (caps.clflushopt) {
            for (auto cursor = first; cursor < limit; cursor += line)
                asm volatile("clflushopt (%0)" : : "r"(data + cursor) : "memory");
            asm volatile("sfence" ::: "memory");
        } else {
            for (auto cursor = first; cursor < limit; cursor += line)
                asm volatile("clflush (%0)" : : "r"(data + cursor) : "memory");
            asm volatile("mfence" ::: "memory");
        }
        offset = (i + 1) * page;
    }
    surface.flushed = true;
    return written;
}

long arm(Lease& lease, Surface& surface, uint64_t offset, uint64_t bytes) {
    auto& a = *lease.adapter;
    if (!a.plane.width || surface.uncertain || surface.staging || a.front == &surface ||
        surface.frames.size * page < a.active_bytes)
        return -TU_EINVAL;
    if (!surface.flushed) {
        offset = 0;
        bytes = a.active_bytes;
    }
#if TUNIX_INTEL_DISPLAY_RECOVERY_TEST == 3
    const bool measure = surface.flushed;
    const bool full = measure && (a.flip_index++ & 1);
    if (full) {
        offset = 0;
        bytes = a.active_bytes;
    }
    uint32_t frames = 0;
    auto* latch_frames = measure ? &frames : nullptr;
    const auto start = clock::now();
    const auto frame = a.plane.frame_number(a.registers);
    const auto written = flush_surface(surface, offset, bytes);
    const auto flushed = clock::now();
#else
    uint32_t* latch_frames = nullptr;
    flush_surface(surface, offset, bytes);
#endif
    auto* previous = a.front;
    const auto current = previous ? previous->offset : a.plane.surface;
    display::emergency_scanout(emergency_view(a, previous), emergency_view(a, &surface));
    a.front = &surface;
    void (*pending)(void*) = nullptr;
#if TUNIX_INTEL_DISPLAY_RECOVERY_TEST == 1
    if (previous && !a.injected)
        pending = [](void* context) {
            auto& lease = *static_cast<Lease*>(context);
            lease.adapter->injected = true;
            user::post_signal(*lease.process, TU_SIGKILL, {TU_SIGKILL, TU_SI_KERNEL, 0, 0, 0});
        };
#endif
    if (!a.plane.arm(a.registers, current, surface.offset, pending, &lease, latch_frames)) {
        // Either surface could still be referenced. Keep both even when a
        // subsequent close tries to retire another allocation.
        quarantine(lease, surface);
        if (previous)
            quarantine(lease, *previous);
        return -TU_EIO;
    }
    display::emergency_scanout(emergency_view(a, &surface));
#if TUNIX_INTEL_DISPLAY_RECOVERY_TEST == 3
    if (measure) {
        auto& stats = a.metrics[full];
        ++stats.count;
        stats.writeback_bytes += written;
        stats.writeback_ns += flushed - start;
        stats.total_ns += clock::now() - start;
        stats.late += frames > 1;
        stats.frame_intervals += uint32_t(a.plane.frame_number(a.registers) - frame);
        constexpr auto period = 64;
        if (stats.count % period == 0)
            KLOG(
                info, "intel-display",
                "fixture: %s %ux%u flips=%u flush_bytes=%u flush_ns=%u total_ns=%u late=%u frame_intervals=%u",
                full ? "full" : "dirty", uint64_t(a.active_width), uint64_t(a.active_height),
                stats.count, stats.writeback_bytes, stats.writeback_ns, stats.total_ns, stats.late,
                stats.frame_intervals);
    }
#endif
    if (!previous)
        KLOG(info, "intel-display", "latched pipe=%u surface=%x width=%u height=%u",
             uint64_t(a.plane.pipe), surface.offset, uint64_t(a.plane.width),
             uint64_t(a.plane.height));
    return 0;
}

long modeset(Lease& lease, vfs::Transfer& transfer) {
    auto& a = *lease.adapter;
    tunix_intel_mode request;
    if (!transfer.in(transfer.context, 0, &request, sizeof(request)))
        return -TU_EFAULT;
    const bool check = request.operation == TU_INTEL_MODE_CHECK;
    const bool firmware = request.operation == TU_INTEL_MODE_SET_FIRMWARE;
    const bool readout = request.operation == TU_INTEL_MODE_GET_FIRMWARE;
    if (request.version != TUNIX_INTEL_MODE_VERSION || request.size != sizeof(request) ||
        (!check && !firmware && !readout && request.operation != TU_INTEL_MODE_SET) ||
        (check || readout ? (request.identity || request.pitch) : !request.identity))
        return -TU_EINVAL;
    if (firmware || readout) {
        if (request.flags || request.clock_khz || request.pitch || request.width ||
            request.hsync_start || request.hsync_end || request.htotal || request.height ||
            request.vsync_start || request.vsync_end || request.vtotal)
            return -TU_EINVAL;
        if (readout) {
            if (!a.tmds.firmware_timing(request))
                return -TU_ENODEV;
            return transfer.out(transfer.context, 0, &request, sizeof(request)) ? 0 : -TU_EFAULT;
        }
        if (!a.tmds.modified())
            return -TU_EINVAL;
    }
    uint64_t bytes = a.framebuffer_bytes;
    if (!firmware) {
        const auto pitch = request.pitch;
        if (!a.tmds.check(request))
            return -TU_EINVAL;
        bytes = uint64_t(request.pitch) * request.height;
        if (bytes >= a.bytes)
            return -TU_ENOSPC;
        if (check)
            return transfer.out(transfer.context, 0, &request, sizeof(request)) ? 0 : -TU_EFAULT;
        if (pitch != request.pitch)
            return -TU_EINVAL;
    }
    auto* surface = lease.surfaces;
    while (surface && surface->identity != request.identity)
        surface = surface->next;
    if (!surface)
        return -TU_ENOENT;
    if (surface == a.front || surface->uncertain || surface->staging ||
        surface->frames.size * page < bytes)
        return -TU_EINVAL;

    flush_surface(*surface, 0, bytes);
    auto* previous = a.front;
    const auto old_offset = previous ? previous->offset : a.plane.surface;
    const auto width = firmware ? a.plane.width : request.width;
    const auto height = firmware ? a.plane.height : request.height;
    const auto pitch = firmware ? a.plane.pitch : request.pitch;
    display::emergency_scanout(emergency_view(a, previous),
                               {surface->frames.data, width, height, pitch});
    const auto result = firmware ? a.tmds.activate_firmware(old_offset, surface->offset)
                                 : a.tmds.activate(request, old_offset, surface->offset);
    switch (result) {
    case ComboTmds::Switch::refused:
        display::emergency_scanout(emergency_view(a, previous));
        return -TU_EINVAL;
    case ComboTmds::Switch::uncertain:
        quarantine(lease, *surface);
        if (previous)
            quarantine(lease, *previous);
        return -TU_EIO;
    case ComboTmds::Switch::confirmed:
        a.active_bytes = bytes;
        a.active_width = width;
        a.active_height = height;
        a.active_pitch = pitch;
        a.front = surface;
        display::emergency_scanout(emergency_view(a, surface));
#if TUNIX_INTEL_DISPLAY_RECOVERY_TEST == 2
        if (!firmware)
            debug::panic("intel-display", "fixture: fatal banner on native scanout");
#elif TUNIX_INTEL_DISPLAY_RECOVERY_TEST == 3
        a.metrics[0] = a.metrics[1] = {};
        a.flip_index = 0;
#endif
        if (firmware)
            a.tmds.firmware_timing(request);
        KLOG(info, "intel-display", "modeset pipe=%u %ux%u clock=%u stride=%u",
             uint64_t(a.plane.pipe), uint64_t(request.width), uint64_t(request.height),
             uint64_t(request.clock_khz), uint64_t(request.pitch));
        return 0;
    }
    return -TU_EIO;
}

bool retire(Lease& lease, Surface& s) {
    if (s.uncertain || (lease.adapter->front == &s && !restore(lease)))
        return false;
    display_surface::retire(s.offers);
    if (s.address && !user::revoke_device(*lease.space, s.address, &s))
        debug::panic("intel-display", "surface CPU retirement failed");
    s.address = 0;
    if (s.staging)
        return true;
    if (!write_ggtt(*lease.adapter, s, false) ||
        translate(*lease.adapter, s, false) != Mapping::complete) {
        quarantine(lease, s);
        return false;
    }
    return true;
}

long bind(Lease& lease, tunix_intel_display& r, vfs::Transfer& transfer) {
    auto& a = *lease.adapter;
    if (!r.bytes || (r.bytes & (page - 1)) || r.bytes >= a.bytes || r.identity || r.address ||
        r.offset)
        return -TU_EINVAL;
    const auto pages = r.bytes / page;
    const bool staging = r.operation == TU_INTEL_DISPLAY_STAGING;
    const auto offset = staging ? 0 : find_space(a, pages);
    if (!staging && !offset)
        return -TU_ENOSPC;
    if (a.generation == UINT64_MAX)
        return -TU_EOVERFLOW;

    auto* storage = memory::allocate(sizeof(Surface), alignof(Surface));
    if (!storage)
        return -TU_ENOMEM;
    auto* surface = new (storage) Surface;
    auto& s = *surface;
    s.offset = offset;
    s.staging = staging;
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
    const auto mapped = staging ? Mapping::complete : translate(a, s, true);
    if (mapped == Mapping::refused) {
        if (!user::revoke_device(*lease.space, s.address, &s))
            debug::panic("intel-display", "surface CPU rollback failed");
        free_surface(s);
        return -TU_EAGAIN;
    }
    s.next = lease.surfaces;
    lease.surfaces = &s;
    if (mapped != Mapping::complete || (!staging && !write_ggtt(a, s, true))) {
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

bool owns_image(const Lease& lease, const vfs::File& file, user::Process& process) {
    return lease.image == process.image_epoch && !file.closing() &&
           user::active_service_role(process) == service_image::Role::gpu_driver;
}

long read_edid(Lease& lease, vfs::File& file, user::Process& process, vfs::Transfer& transfer) {
    auto& a = *lease.adapter;
    tunix_intel_edid request;
    {
        if (!vfs::lock(process.image_lock))
            return -TU_EINTR;
        Unlock image{process.image_lock};
        if (!owns_image(lease, file, process))
            return -TU_EPERM;
        if (!transfer.in(transfer.context, 0, &request, sizeof(request)))
            return -TU_EFAULT;
        if (request.version != TUNIX_INTEL_EDID_VERSION || request.size != sizeof(request) ||
            request.block > UINT8_MAX || request.reserved)
            return -TU_EINVAL;
    }
    if (!a.ddc.registers)
        return -TU_ENODEV;

    bool available;
    {
        // Only the GMBUS controller is held during I²C waits. The adapter
        // retains the display power wells and the pinned VFS file retains this
        // lease through last close. Ordinary presentation can keep flipping.
        if (!a.ddc_lock.lock())
            return -TU_EINTR;
        Unlock bus{a.ddc_lock};
        available = a.ddc.read(request.block, request.data);
        if (!request.block && available != a.edid_present) {
            a.edid_present = available;
            if (available) {
                KLOG(info, "intel-display", "DDC base block %s extensions=%u",
                     a.edid_seen ? "recovered" : "verified", uint64_t(request.data[126]));
                a.edid_seen = true;
            } else {
                KLOG(info, "intel-display", "DDC base block no longer readable");
            }
        }
    }
    if (!available)
        return -TU_EIO;
    if (!vfs::lock(process.image_lock))
        return -TU_EINTR;
    Unlock image{process.image_lock};
    if (!owns_image(lease, file, process))
        return -TU_EPERM;
    return transfer.out(transfer.context, 0, &request, sizeof(request)) ? 0 : -TU_EFAULT;
}

long ioctl(vfs::File& file, uint64_t command, vfs::Transfer& transfer, uint64_t) {
    auto& lease = *static_cast<Lease*>(file.context);
    auto& p = *user::current_task()->process;
    if (command != TUNIX_INTEL_DISPLAY_IOCTL && command != TU_DISPLAY_SURFACE_IOCTL &&
        command != TUNIX_INTEL_EDID_IOCTL && command != TUNIX_INTEL_MODE_IOCTL)
        return -TU_ENOTTY;
    if (&p != lease.process)
        return -TU_EPERM;
    if (command == TUNIX_INTEL_EDID_IOCTL)
        return read_edid(lease, file, p, transfer);
    if (!vfs::lock(p.image_lock))
        return -TU_EINTR;
    Unlock image{p.image_lock};
    if (!owns_image(lease, file, p))
        return -TU_EPERM;
    auto& a = *lease.adapter;
    if (!a.lock.lock())
        return -TU_EINTR;
    Unlock control{a.lock};
    if (a.failed || !a.engine->healthy())
        return -TU_EIO;

    if (command == TUNIX_INTEL_MODE_IOCTL)
        return modeset(lease, transfer);
    if (command == TU_DISPLAY_SURFACE_IOCTL) {
        tunix_display_surface offer;
        if (!transfer.in(transfer.context, 0, &offer, sizeof(offer)))
            return -TU_EFAULT;
        if (offer.version != 1 || offer.size != sizeof(offer) ||
            offer.operation != TU_DISPLAY_OFFER)
            return -TU_EINVAL;
        for (auto* s = lease.surfaces; s; s = s->next) {
            if (s->identity != offer.offset || !s->staging)
                continue;
            offer.offset = 0;
            if (offer.bytes != s->frames.size * page)
                return -TU_EINVAL;
            return display_surface::offer(s->offers, p, s->frames.data, s->frames.size, 0, transfer,
                                          offer, 0, s->address);
        }
        return -TU_ENOENT;
    }
    tunix_intel_display r;
    if (!transfer.in(transfer.context, 0, &r, sizeof(r)))
        return -TU_EFAULT;
    if (r.version != TUNIX_INTEL_DISPLAY_VERSION || r.size != sizeof(r) || r.reserved || r.width ||
        r.height || r.pitch || r.refresh_mhz)
        return -TU_EINVAL;
    if (r.operation == TU_INTEL_DISPLAY_BIND || r.operation == TU_INTEL_DISPLAY_STAGING)
        return bind(lease, r, transfer);
    const bool dirty = r.operation == TU_INTEL_DISPLAY_ARM_DIRTY;
    if (r.address || (dirty ? (r.offset > a.active_bytes || r.bytes > a.active_bytes - r.offset ||
                               (!r.bytes && r.offset))
                            : (r.bytes || r.offset)))
        return -TU_EINVAL;
    if (r.operation == TU_INTEL_DISPLAY_INFO && !r.identity) {
        r.bytes = a.framebuffer_bytes;
        r.offset = a.bytes;
        r.width = a.plane.width;
        r.height = a.plane.height;
        r.pitch = a.plane.pitch;
        r.refresh_mhz = a.refresh_mhz;
        return transfer.out(transfer.context, 0, &r, sizeof(r)) ? 0 : -TU_EFAULT;
    }
    if (r.operation == TU_INTEL_DISPLAY_RESTORE && !r.identity)
        return restore(lease) ? 0 : -TU_EIO;
    if ((r.operation != TU_INTEL_DISPLAY_RELEASE && r.operation != TU_INTEL_DISPLAY_ARM &&
         !dirty) ||
        !r.identity)
        return -TU_EINVAL;
    auto** entry = &lease.surfaces;
    while (*entry && (*entry)->identity != r.identity)
        entry = &(*entry)->next;
    if (!*entry)
        return -TU_ENOENT;
    auto* s = *entry;
    if (r.operation == TU_INTEL_DISPLAY_ARM || dirty)
        return arm(lease, *s, r.offset, dirty ? r.bytes : a.active_bytes);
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
    restore(lease);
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
    const bool retained = a.failed || lease.surfaces;
    a.lock.unlock();
    kernel::devtree::unbind(a.device.record, retained);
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

const vfs::Operations operations{.read = nullptr,
                                 .write = nullptr,
                                 .ioctl = ioctl,
                                 .release = release,
                                 .mandatory_cloexec = true};
}

static bool enroll_requester(iommu::Engine& engine, const iommu::Scope& scope, size_t index,
                             const intel_gop::Resources& resources, pci::Config config) {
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
    a.framebuffer_bytes = a.active_bytes = frame.bytes;
    const auto display_registers =
        memory::map_device({resources.registers + InheritedPlane::register_begin},
                           (InheritedPlane::register_end - InheritedPlane::register_begin) / page);
    if (display_registers.base) {
        a.registers = static_cast<volatile uint32_t*>(display_registers.base);
        if (!a.plane.discover(a.registers, frame, resources.aperture))
            KLOG(warning, "intel-plane", "no supported inherited primary plane");
        else {
            a.active_width = a.plane.width;
            a.active_height = a.plane.height;
            a.active_pitch = a.plane.pitch;
            constexpr unsigned asls = 0xfc; // PCI OpRegion address, i915_reg.h.
            const auto ddi = a.plane.tmds_ddi(a.registers);
            uint32_t opregion;
            if (ddi != UINT32_MAX &&
                config.read(config.context, catalog.records[index].address, asls, 4, opregion))
                a.ddc.discover(opregion, resources.registers, ddi);
            if (a.ddc.route.pin) {
                a.tmds.discover(a.plane, a.registers, resources.registers,
                                a.ddc.route.max_tmds_khz);
                a.refresh_mhz = a.tmds.refresh_mhz();
            }
        }
    }
    a.first_firmware_page = (frame.address - resources.aperture) / page;
    a.after_firmware_page = (frame.address - resources.aperture + frame.bytes + page - 1) / page;
    kernel::devtree::candidate(a.device.record, driver_path);
    return true;
}

void enroll(iommu::Engine* engines, const iommu::TakeoverPlan& plan,
            const pci::Inventory& inventory, pci::Config config) {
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
                if (graphics && !enroll_requester(engines[u], scope, i, *graphics, config))
                    KLOG(warning, "intel-display", "retained requester unavailable record=%u",
                         uint64_t(i + 1));
                break;
            }
        }
    }
}

size_t count() {
    return used;
}

bool contains(service_instance::DeviceIdentity id) {
    return lookup(id);
}

long select(service_instance::DeviceIdentity& exact, service_policy::Launch& launch,
            unsigned ordinal) {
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

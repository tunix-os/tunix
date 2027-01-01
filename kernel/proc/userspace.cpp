// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/internal/doh.h>
#include "account_launch.hpp"
#include "worker.hpp"
#include "linux_signal.hpp"
#include <kernel/event_set.hpp>
#include <kernel/disk_driver.hpp>
#include <kernel/display_surface.hpp>
#include <kernel/local_socket.hpp>
#include <tunix/display_inventory.h>
#include <tunix/device_launch.h>
#include <tunix/display_selection.h>
#include <tunix/seat.h>
#include <tunix/capture.h>
#include <kernel/usb/seat.hpp>
#include <kernel/cap_profile.hpp>
#include <tunix/jit.h>
#include <kernel/random.hpp>
#include <kernel/record_locks.hpp>
#include <kernel/pager.hpp>
#include <tunix/network_socket.hpp>
#include <tunix/cpu_features.h>
#include <tunix/auxv.h>
#include <kernel/cpu_policy.hpp>
#include <kernel/xstate.hpp>
#include <kernel/compatibility.hpp>
#include <kernel/stream_service.hpp>
#include <kernel/network_socket.hpp>
#include <tunix/stream_service.h>
#include <tunix/audio_protocol.h>
#include <kernel/servicefs.hpp>
#include <tunix/loader_handoff.hpp>
#include <tunix/linux_elf.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/terminal_direct.hpp>
#include <tunix/checked_copy.h>
#include <tunix/robust_mutex.h>
#include <kernel/fat32_vfs.hpp>
#include <kernel/ext2_vfs.hpp>
#include <kernel/nvme.hpp>
#include <kernel/device_runtime.hpp>
#include <kernel/device_tree.hpp>
#include <kernel/pci_catalog.hpp>
#include <kernel/service_image.hpp>
#include "user_internal.hpp"
#include <kernel/userfs.hpp>
#include <kernel/exec_policy.hpp>
#include <kernel/file_cache.hpp>
#include <kernel/vfs_namespace.hpp>
#include <kernel/heap.hpp>
#include <kernel/ipc.hpp>
#include <kernel/console.hpp>
#include <kernel/clock.hpp>
#include <kernel/x86_io.hpp>
#include <new>
#include <kernel/terminal.hpp>
#include <kernel/pty.hpp>
#include <kernel/terminal_service.hpp>
#include <kernel/usb/service.hpp>
#include <kernel/keyboard.hpp>
#include <kernel/smp.hpp>
#include <tunix/elf_properties.hpp>
#include <tunix/exec_limits.h>
#include <tunix/tls_layout.hpp>
#include <tunix/service.h>
#include <tunix/storage_service.h>

extern "C" [[noreturn]] void x86_enter_user(kernel::x86::InterruptFrame*);

namespace kernel::user {

FsContext* create_fs_context() {
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(FsContext)) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(FsContext), alignof(FsContext));
    if (!storage)
        return nullptr;
    auto* context = new (storage) FsContext{};
    context->charge = static_cast<task_resource::Ticket&&>(charge);
    return context;
}

void retain_fs_context(FsContext& context) {
    auto old = __atomic_load_n(&context.references, __ATOMIC_RELAXED);
    do {
        if (!old || old == UINT32_MAX)
            debug::panic("vfs", "invalid filesystem context reference");
    } while (!__atomic_compare_exchange_n(&context.references, &old, old + 1, false,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

void release_fs_context(FsContext* context) {
    if (!context)
        return;
    const auto old = __atomic_fetch_sub(&context->references, 1u, __ATOMIC_ACQ_REL);
    if (!old)
        debug::panic("vfs", "filesystem context reference underflow");
    if (old == 1) {
        // Final owning paths may reclaim backend storage; callers hold no
        // context or publication spinlock here.
        auto* mounts = context->mounts;
        context->~FsContext();
        memory::deallocate(context);
        vfs::release(mounts);
    }
}

namespace {
static_assert(uint32_t(service_image::Role::none) == TU_ROLE_NONE &&
              uint32_t(service_image::Role::init) == TU_ROLE_INIT &&
              uint32_t(service_image::Role::edu_driver) == TU_ROLE_EDU &&
              uint32_t(service_image::Role::nic_driver) == TU_ROLE_NIC &&
              uint32_t(service_image::Role::terminal) == TU_ROLE_TERMINAL &&
              uint32_t(service_image::Role::input) == TU_ROLE_INPUT &&
              uint32_t(service_image::Role::compatibility) == TU_ROLE_COMPATIBILITY &&
              uint32_t(service_image::Role::stream) == TU_ROLE_STREAM &&
              uint32_t(service_image::Role::network) == TU_ROLE_NETWORK &&
              uint32_t(service_image::Role::users) == TU_ROLE_USER &&
              uint32_t(service_image::Role::storage) == TU_ROLE_STORAGE &&
              uint32_t(service_image::Role::gpu_driver) == TU_ROLE_GPU &&
              uint32_t(service_image::Role::display_policy) == TU_ROLE_DISPLAY_POLICY &&
              uint32_t(service_image::Role::device_policy) == TU_ROLE_DEVICE &&
              uint32_t(service_image::Role::audio) == TU_ROLE_AUDIO &&
              uint32_t(service_image::Role::audio_driver) == TU_ROLE_AUDIO_DRIVER &&
              uint32_t(service_image::Role::usb_audio_driver) == TU_ROLE_USB_AUDIO_DRIVER &&
              uint32_t(service_image::Role::dns_https) == TU_ROLE_DOH);

// Permanent retirement shards own creator references after off-stack publication.
// Consumer identity follows the explicit queue pointer, not its current CPU.
struct alignas(64) Reaper {
    SpinLock lock;
    Task* tasks = nullptr;
    Task* task_tail = nullptr;
    Process* processes = nullptr;
    Process* process_tail = nullptr;
    unsigned pending = 0, waiting = 0;
    thread::WaitQueue events;
};

OwnedArray<Reaper> reapers;
SpinLock service_lock;
service_instance::Ledger service_ledger;

service_image::Role service_role(Process& p) {
    if (!p.service.held()) {
        return service_image::Role::none;
    }
    LockedIrq guard(service_lock);
    return __atomic_load_n(&p.dying, __ATOMIC_ACQUIRE)
               ? service_image::Role::none
               : service_ledger.role(p.service, p.incarnation,
                                     __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE));
}

void revoke_service(Process& p) {
    // A graphical session consumer is an ordinary image, even though its
    // seat can only have been enrolled by signed policy.
    usb::seat::retire(p);
    if (!p.service.held()) {
        return;
    }
    {
        LockedIrq guard(service_lock);
        service_ledger.revoke(p.service);
    }
    devtree::retire(p);
    ipc::retire_public_scope(p);
    compatibility::retire(p);
    stream_service::retire(p);
    network_socket::retire(p);
    terminal::service::retire(p);
    usb::service::retire(p);
}

void enqueue_task(Task& task) {
    auto& queue = reapers[task.reaper_queue];
    {
        LockedIrq guard(queue.lock);
        task.retire_next = nullptr;
        if (queue.task_tail)
            queue.task_tail->retire_next = &task;
        else
            queue.tasks = &task;
        queue.task_tail = &task;
        __atomic_add_fetch(&queue.pending, 1u, __ATOMIC_RELEASE);
    }
    queue.events.wake_one();
}

void enqueue_process(Process& p, unsigned cpu) {
    auto& queue = reapers[cpu];
    {
        LockedIrq guard(queue.lock);
        p.finalize_next = nullptr;
        if (queue.process_tail)
            queue.process_tail->finalize_next = &p;
        else
            queue.processes = &p;
        queue.process_tail = &p;
        __atomic_add_fetch(&queue.pending, 1u, __ATOMIC_RELEASE);
    }
    queue.events.wake_one();
}

using Image = vfs::Image;

template <class T> T* object() {
    auto* storage = memory::allocate(sizeof(T), alignof(T));
    return storage ? new (storage) T : nullptr;
}

void destroy_task_storage(Task* task) {
    workload::drop_task(task->process->controller);
    release_signal_frames(*task);
    auto charge = static_cast<task_resource::Ticket&&>(task->charge);
    auto shadow_charge = static_cast<task_resource::Ticket&&>(task->shadow_charge);
    auto admission = static_cast<ResourceCharge&&>(task->admission);
    memory::deallocate(task);
}

void destroy_process_storage(Process* process) {
    if (process->real_timer.retained || !process->real_timer.event.quiescent())
        debug::panic("itimer", "process freed before timer quiescence");
    if (process->service.held()) {
        LockedIrq guard(service_lock);
        if (!service_ledger.reclaim(process->service)) {
            debug::panic("service", "live role at process destruction");
        }
    }
    auto charge = static_cast<task_resource::Ticket&&>(process->charge);
    auto* account = process->resource_owner;
    workload::release(*process);
    workload::release_controller(process->controller);
    if (process->domain) {
        if (!process->domain_retired)
            confinement::leave(*process->domain); // Failed preparation before first task
        confinement::put(*process->domain);
    }
    release_fs_context(process->filesystem);
    process->credentials.clear_groups();
    process->clocks.clear();
    memory::deallocate(process->seat_offer);
    memory::deallocate(process);
    release_user_process(account);
}

void release_actions(Actions* actions) {
    if (actions && !__atomic_sub_fetch(&actions->references, 1u, __ATOMIC_ACQ_REL))
        memory::deallocate(actions);
}

void release_files(Files* files) {
    if (files) {
        __atomic_sub_fetch(&files->process_owners, 1u, __ATOMIC_ACQ_REL);
    }
    vfs::release(files);
}

void release_owned_space(Space& space) {
    __atomic_sub_fetch(&space.process_owners, 1u, __ATOMIC_ACQ_REL);
    release_space(space);
}

bool lock_image(Process& p) {
    // Exec can wait for siblings to retire while owning this mutex. A sibling
    // attempting fork/exec must observe termination instead of sleeping forever
    // behind the mutex that its terminating sibling owns.
    auto& task = *current_task();
    while (!p.image_lock.try_lock()) {
        if (__atomic_load_n(&task.terminate, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&p.dying, __ATOMIC_ACQUIRE))
            return false;
        thread::yield();
    }
    return true;
}

class ImageGuard {
public:
    explicit ImageGuard(Process& p) : process_(p), held_(lock_image(p)) {}

    ~ImageGuard() {
        if (held_)
            process_.image_lock.unlock();
    }

    explicit operator bool() const {
        return held_;
    }

private:
    Process& process_;
    bool held_;
};

long string(Space& space, uintptr_t address, char* output, size_t capacity) {
    for (size_t offset = 0; offset < capacity;) {
        auto count = size_t(4096 - ((address + offset) & 4095));
        if (count > 64)
            count = 64;
        if (count > capacity - offset)
            count = capacity - offset;
        if (!copy_from(space, output + offset, address + offset, count))
            return -TU_EFAULT;
        for (size_t i = 0; i < count; ++i)
            if (!output[offset + i])
                return 0;
        offset += count;
    }
    return -TU_ENAMETOOLONG;
}

// The registry owns a process until its wait status is consumed. Preparation
// stays invisible (building), and failure drops every resource before reuse.
Process* prepare_process(Process* parent, uint64_t flags, task_resource::Error* error = nullptr,
                         const service_policy::Launch* controlled_service = nullptr,
                         confinement::Domain* worker = nullptr, Workload* application = nullptr,
                         workload::Controller* controller = nullptr) {
    if (error)
        *error = task_resource::Error::memory;
    const unsigned online = smp::online_count();
    const size_t words = online / 64 + bool(online % 64);
    task_resource::Ticket metadata;
    const auto denied =
        task_resource::reserve(metadata, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(Process) + (words - 1) * sizeof(uint64_t));
    if (denied != task_resource::Error::none) {
        if (error)
            *error = denied;
        return nullptr;
    }
    auto* p = object<Process>();
    if (!p)
        return nullptr;
    p->charge = static_cast<task_resource::Ticket&&>(metadata);
    if (!p->allowed_cpus.configure(online)) {
        destroy_process_storage(p);
        return nullptr;
    }
    for (size_t word = 0; word < words; ++word)
        p->allowed_cpus.store(word, parent ? parent->allowed_cpus[word]
                                           : x86::cpu_bits(online - word * 64));
    const char* observed = controlled_service ? controlled_service->executable
                           : parent           ? parent->observed_name
                                              : "init";
    for (const char* at = observed; *at; ++at)
        if (*at == '/')
            observed = at + 1;
    unsigned name_bytes = 0;
    while (name_bytes + 1 < sizeof(p->observed_name) && observed[name_bytes]) {
        p->observed_name[name_bytes] = observed[name_bytes];
        ++name_bytes;
    }
    p->observed_name[name_bytes] = 0;
    if (parent && !controlled_service) {
        __builtin_memcpy(p->observed_args, parent->observed_args, sizeof(p->observed_args));
        p->observed_args_flags = parent->observed_args_flags;
    }

    p->kernel_owner = process::create_kernel("userspace", error, task_resource::Origin::user);
    if (!p->kernel_owner) {
        destroy_process_storage(p);
        return nullptr;
    }
    if (error)
        *error = task_resource::Error::memory;
    p->actions = object<Actions>();
    p->files = vfs::create_files();
    p->filesystem = create_fs_context();
    if (!p->actions || !p->files || !p->filesystem) {
        put(*p);
        return nullptr;
    }
    if (parent && !controlled_service) {
        p->domain = worker ? worker : parent->domain;
        if (p->domain)
            confinement::retain(*p->domain);
        if (!worker) {
            if (!parent->clock_lock.lock()) {
                put(*p);
                return nullptr;
            }
            const bool clocks = p->clocks.clone(parent->clocks);
            parent->clock_lock.unlock();
            if (!clocks) {
                put(*p);
                return nullptr;
            }
        }
        {
            LockedIrq guard(parent->authority_lock);
            p->credentials = parent->credentials;
            p->login = parent->login;
            p->resource_limits = parent->resource_limits;
            p->fair_nice = parent->fair_nice;
            p->default_latency = parent->default_latency;
            p->capability_mode = parent->capability_mode;
            p->ceiling = parent->ceiling;
            p->no_new_privileges = parent->no_new_privileges;
            p->secure_exec = parent->secure_exec;
            p->capabilities = parent->capabilities;
        }
        {
            // One coherent snapshot, including umask. The unpublished child
            // starts empty, so acquiring these pins cannot reclaim old paths.
            LockedIrq guard(parent->filesystem->lock);
            p->filesystem->mounts = parent->filesystem->mounts;
            vfs::retain(*p->filesystem->mounts);
            p->filesystem->root = parent->filesystem->root;
            p->filesystem->cwd = parent->filesystem->cwd;
            p->filesystem->creation_mask = parent->filesystem->creation_mask;
        }
        if (worker) {
            // Keep the new table and default signal dispositions. Never copy
            // login credentials or mutable object references and then prune.
            p->login = {};
            p->capabilities = 0;
            p->no_new_privileges = true;
        } else if (flags & TU_CLONE_SIGHAND) {
            release_actions(p->actions);
            p->actions = parent->actions;
            __atomic_add_fetch(&p->actions->references, 1u, __ATOMIC_RELAXED);
        } else {
            ActionGuard guard(parent->actions->lock);
            for (unsigned i = 1; i <= 64; ++i)
                p->actions->entries[i] = parent->actions->entries[i];
        }
        if (!worker && (flags & TU_CLONE_FILES)) {
            release_files(p->files);
            p->files = parent->files;
            service_binding::FilesChange enrollment(*p->files);
            enrollment.retire_all();
            vfs::retain(*p->files);
            __atomic_add_fetch(&p->files->process_owners, 1u, __ATOMIC_ACQ_REL);
        } else if (!worker) {
            release_files(p->files);
            p->files = vfs::copy_files(*parent->files);
            if (!p->files) {
                put(*p);
                return nullptr;
            }
        }
    } else {
        p->filesystem->mounts = vfs::acquire_boot_namespace();
        p->filesystem->root = vfs::namespace_root(*p->filesystem->mounts);
        p->filesystem->cwd = p->filesystem->root;
        if (!vfs::attach_console(*p->files, p->filesystem->mounts)) {
            put(*p);
            return nullptr;
        }
        if (controlled_service) {
            // Fresh descriptors, signals, cwd and credentials; the parent is
            // only the wait/supervision relationship, never a startup manifest.
            const auto uid = controlled_service->uid, gid = controlled_service->gid;
            p->credentials.user = {uid, uid, uid};
            p->credentials.group = {gid, gid, gid};
            p->filesystem->creation_mask = controlled_service->umask;
            vfs::close(*p->files, 0);
            for (int fd = 1; fd <= 2; ++fd) {
                if (vfs::rights_limit(*p->files, fd, TU_RIGHT_WRITE | TU_RIGHT_STAT)) {
                    put(*p);
                    return nullptr;
                }
            }
        } else {
            p->capabilities = 1ull << TU_DEVICE_PIT;
        }
    }
    if (!reserve_user_process(*p) || (p->resource_limits.cpu.current != TU_RLIM_INFINITY &&
                                      set_cpu_limit(*p, p->resource_limits.cpu, true))) {
        put(*p);
        return nullptr;
    }
    auto* initial_workload = controlled_service
                                 ? workload::create(TU_WORKLOAD_SERVICE, workload::system(),
                                                    UINT32_MAX, unsigned(controlled_service->role))
                                 : nullptr;
    if (controlled_service && !initial_workload) {
        put(*p);
        return nullptr;
    }
    p->controller = controller ? controller : parent ? parent->controller : nullptr;
    workload::retain_controller(p->controller);
    const bool registered =
        register_process(*p, parent, error, application ? application : initial_workload);
    workload::put(initial_workload);
    if (!registered) {
        put(*p);
        return nullptr;
    }
    p->charge.commit();
    if (error)
        *error = task_resource::Error::none;
    return p;
}

void enter(void* context) {
    auto& task = *static_cast<Task*>(context);
    auto frame = task.initial;
    x86::disable_interrupts();
    return_to_user(frame);
    x86_enter_user(&frame);
}

Task* prepare_task(Process& p, const x86::InterruptFrame& frame, const Task* source = nullptr,
                   bool fresh_stack = false, task_resource::Error* error = nullptr) {
    if (error)
        *error = task_resource::Error::memory;
    // Thread slots include unpublished preparation and outstanding reaping.
    if (!workload::take_task(p.controller)) {
        if (error)
            *error = task_resource::Error::limit;
        return nullptr;
    }

    struct Slot {
        workload::Controller* owner;

        ~Slot() {
            workload::drop_task(owner);
        }
    } slot{p.controller};

    ResourceCharge admission;
    const size_t state_pages = (x86::xstate::bytes() + 4095) / 4096;
    const auto shadow_bytes =
        source && !fresh_stack ? source->shadow_charge.bytes() : shadow_initial_bytes;
    const size_t bytes =
        sizeof(Task) + sizeof(thread::Thread) + (24 + state_pages + 3) * 4096 + shadow_bytes;
    auto denied = reserve_user_task(p, admission, bytes);
    if (denied != task_resource::Error::none) {
        if (error)
            *error = denied;
        return nullptr;
    }
    task_resource::Ticket metadata;
    denied = task_resource::reserve(metadata, task_resource::Kind::metadata,
                                    task_resource::Origin::user, sizeof(Task));
    if (denied != task_resource::Error::none) {
        if (error)
            *error = denied;
        return nullptr;
    }
    task_resource::Ticket shadow_charge;
    denied = task_resource::reserve(shadow_charge, task_resource::Kind::backing,
                                    task_resource::Origin::user, shadow_bytes);
    if (denied != task_resource::Error::none) {
        if (error)
            *error = denied;
        return nullptr;
    }
    auto* task = object<Task>();
    if (!task)
        return nullptr;
    task->charge = static_cast<task_resource::Ticket&&>(metadata);
    task->shadow_charge = static_cast<task_resource::Ticket&&>(shadow_charge);
    task->admission = static_cast<ResourceCharge&&>(admission);
    slot.owner = nullptr; // The task now owns the slot through destroy_task_storage.
    task->process = &p;
    if (p.space->abi == ExecutionAbi::linux_x86_64) {
        // The source is the calling task. A new process made by a native
        // supervisor starts with its image basename instead.
        const auto* name = source ? source->linux_comm : p.observed_name;
        for (size_t i = 0; i + 1 < sizeof(task->linux_comm) && name[i]; ++i)
            task->linux_comm[i] = name[i];
    }
    if (source && !fresh_stack && !copy_signal_frames(*task, *source)) {
        destroy_task_storage(task);
        return nullptr;
    }
    if (!register_task(*task, error)) {
        destroy_task_storage(task);
        return nullptr;
    }
    auto* t = thread::create_suspended(*p.kernel_owner, enter, task, error);
    if (!t) {
        unregister_task(*task);
        destroy_task_storage(task);
        return nullptr;
    }
    // The suspended task is not runnable yet. Inherit placement independently
    // of the process ceiling, so pinning a creator does not narrow its children's
    // authority to choose another permitted CPU later.
    if (!thread::inherit_affinity(*t, source ? source->thread : nullptr, p.allowed_cpus)) {
        thread::cancel(*t);
        unregister_task(*task);
        destroy_task_storage(task);
        return nullptr;
    }
    task->shadow_base = source && !fresh_stack ? source->shadow_base
                        : source               ? map_shadow_stack(*p.space)
                                               : p.space->initial_shadow;
    if (!task->shadow_base) {
        if (error)
            *error = task_resource::Error::memory;
        thread::cancel(*t);
        unregister_task(*task);
        destroy_task_storage(task);
        return nullptr;
    }
    t->machine.user_ssp =
        source && !fresh_stack ? x86::rdmsr(0x6a7) : task->shadow_base + 4096 + shadow_stack_bytes;
    task->process = &p;
    task->thread = t;
    task->initial = frame;
    t->user_data = task;
    workload::bind_cpu(*t, p.controller);
    t->machine.cr3 = p.space->root;
    if (source) {
        task->mask = __atomic_load_n(&source->mask, __ATOMIC_ACQUIRE);
        // Kernel code is GPR-only; this captures exactly the calling user state.
        x86_xstate_save(source->thread->machine.image);
        __builtin_memcpy(t->machine.image, source->thread->machine.image, x86::xstate::bytes());
        t->machine.fs_base = x86::rdmsr(0xc0000100);
        t->machine.user_gs_base = x86::rdmsr(0xc0000102);
    }
    retain(p);
    if (!p.fair_controls.lock())
        debug::panic("user", "task scheduling publication outside thread context");
    if (p.fair_nice)
        thread::set_fair_weight(*t, fair_nice_weight(p.fair_nice));
    unsigned hint;
    {
        LockedIrq authority(p.authority_lock);
        hint = p.default_latency;
    }
    if (source && source->process != &p)
        hint = thread::get_latency_hint(*source->thread);
    if (hint)
        thread::set_latency_hint(*t, hint);
    {
        LockedIrq guard(p.tasks_lock);
        task->next = p.tasks;
        if (p.tasks)
            p.tasks->previous = task;
        p.tasks = task;
        ++p.live_tasks;
        __atomic_add_fetch(&p.task_count, 1u, __ATOMIC_RELEASE);
    }
    p.fair_controls.unlock();
    task->charge.commit();
    task->shadow_charge.commit();
    return task;
}

void discard_task(Task& task) {
    auto& p = *task.process;
    if (!p.fair_controls.lock())
        debug::panic("user", "task scheduling unlink outside thread context");
    {
        LockedIrq guard(p.tasks_lock);
        unregister_task(task);
        --p.live_tasks;
        if (task.previous)
            task.previous->next = task.next;
        else
            p.tasks = task.next;
        if (task.next)
            task.next->previous = task.previous;
    }
    p.fair_controls.unlock();
    publish_job_stop(p);
    if (!release_shadow_stack(*p.space, task.shadow_base))
        debug::panic("user", "discarded task shadow stack not reclaimable");
    thread::cancel(*task.thread);
    destroy_task_storage(&task);
    __atomic_sub_fetch(&p.task_count, 1u, __ATOMIC_RELEASE);
    p.events.wake_all();
    put(p);
}

using Elf = tunix::loader::Elf;
using Segment = tunix::loader::Phdr;
static_assert(sizeof(Elf) == 64 && sizeof(Segment) == 56);

struct Loaded {
    uintptr_t bias = 0, entry = 0, phdr = 0, dynamic = 0;
    size_t dynamic_bytes = 0;
    Elf header{};
    OwnedArray<Segment> segments;
    const Elf* elf = nullptr;
    const Segment* tls = nullptr;
    OwnedArray<char> interpreter;
};

bool load_object(Space& space, const Image& image, Loaded& result, bool interpreter,
                 long* load_error = nullptr) {
    const auto bytes = size_t(image.size());
    if (bytes < sizeof(Elf))
        return false;
    if (image.read(0, &result.header, sizeof(Elf)))
        return false;
    const auto& elf = result.header;
    if (elf.ident[0] != 0x7f || elf.ident[1] != 'E' || elf.ident[2] != 'L' || elf.ident[3] != 'F' ||
        elf.ident[4] != 2 || elf.ident[5] != 1 || elf.ident[6] != 1 ||
        (elf.type != 2 && elf.type != 3) || elf.machine != 62 || elf.version != 1 ||
        elf.ehsize != sizeof(Elf) || elf.phentsize != sizeof(Segment) ||
        !tunix::loader::valid_program_header_count(elf.phnum) || elf.phoff > bytes ||
        size_t(elf.phnum) * sizeof(Segment) > bytes - elf.phoff)
        return false;
    const auto read_image = [&](uint64_t at, void* out, size_t n) {
        return !image.read(at, out, n);
    };
    tunix::elf::X86Features features;
    if (!tunix::elf::x86_features(read_image, bytes, elf.phoff, elf.phnum, elf.phentsize,
                                  features) ||
        !features.shadow_stack())
        return false;
    auto allocation_failed = [&] {
        if (load_error)
            *load_error = -TU_ENOMEM;
        return false;
    };
    if (!result.segments.allocate(elf.phnum))
        return allocation_failed();
    if (image.read(elf.phoff, result.segments.data, elf.phnum * sizeof(Segment)))
        return false;
    if (space.abi == ExecutionAbi::linux_x86_64) {
        using tunix::loader::LinuxUse;
        const auto use = interpreter ? LinuxUse::interpreter : LinuxUse::program;
        if (!tunix::loader::linux_isa(features.isa_needed, x86::xstate::userspace_features()) ||
            !tunix::loader::linux_object(elf, result.segments.data, use, read_image))
            return false;
    }
    result.elf = &elf;
    if (elf.type == 3) {
        uintptr_t span = 0;
        size_t alignment = 0x200000;
        for (unsigned i = 0; i < elf.phnum; ++i) {
            const auto& p = result.segments[i];
            if (p.type != 1)
                continue;
            if (p.address > top || p.memory_bytes > top - p.address ||
                !tunix::loader::valid_load_alignment(p.address, p.offset, p.alignment))
                return false;
            if (p.address + p.memory_bytes > span)
                span = p.address + p.memory_bytes;
            if (p.alignment > alignment)
                alignment = p.alignment;
        }
        if (!span)
            return false;
        // The replacement space is unpublished: avoid main/interpreter overlap
        // without taking a second VM lock or relying on a random collision rate.
        const auto start = space.layout[interpreter ? Arena::interpreter : Arena::executable].start;
        span = (span + 4095) & ~uintptr_t(4095);
        result.bias = space.regions.find_aligned_gap(start, top, span, alignment);
        if (!result.bias)
            result.bias = space.regions.find_aligned_gap(bottom, top, span, alignment);
        if (!result.bias)
            return false;
    }
    for (unsigned i = 0; i < elf.phnum; ++i) {
        const auto& segment = result.segments[i];
        if ((segment.file_bytes &&
             (segment.offset > bytes || segment.file_bytes > bytes - segment.offset)) ||
            segment.file_bytes > segment.memory_bytes)
            return false;
        if (segment.type == 3) {
            if (interpreter || result.interpreter.data || segment.file_bytes < 2 ||
                segment.file_bytes > TU_PATH_MAX)
                return false;
            if (!result.interpreter.allocate(segment.file_bytes))
                return allocation_failed();
            if (image.read(segment.offset, result.interpreter.data, segment.file_bytes) ||
                result.interpreter[segment.file_bytes - 1])
                return false;
            if (result.interpreter[0] != '/')
                return false;
        } else if (segment.type == 7) {
            if (result.tls ||
                (segment.alignment && ((segment.alignment & (segment.alignment - 1)) ||
                                       segment.address % segment.alignment)))
                return false;
            result.tls = &segment;
        } else if (segment.type == 2) {
            if (result.dynamic || segment.address > top - result.bias ||
                !tunix::loader::valid_dynamic_table(result.segments.data, elf.phnum, segment))
                return false;
            result.dynamic = result.bias + segment.address;
            result.dynamic_bytes = segment.file_bytes;
        }
        if (segment.type != 1 || !segment.memory_bytes)
            continue;
        if (segment.address > top - result.bias)
            return false;
        const auto address = result.bias + segment.address;
        if (!valid_range(address, segment.memory_bytes) ||
            (address & 4095) != (segment.offset & 4095) || (segment.flags & 3) == 3 ||
            !(segment.flags & 4) ||
            !tunix::loader::valid_load_alignment(address, segment.offset, segment.alignment))
            return false;
        const auto base = address & ~uintptr_t(4095);
        const auto end = (address + segment.memory_bytes + 4095) & ~uintptr_t(4095);
        const char* guest = space.linux_program;
        if (interpreter && space.abi == ExecutionAbi::linux_x86_64)
            guest = tunix::loader::linux_interpreter;
        if (!map_image(space, base, end - base,
                       read | ((segment.flags & 2) ? unsigned(write) : 0u) |
                           ((segment.flags & 1) ? unsigned(execute) : 0u),
                       image, segment.file_bytes ? segment.offset : 0, segment.file_bytes,
                       address - base, guest))
            return false;
        const auto phbytes = size_t(elf.phnum) * sizeof(Segment);
        if (elf.phoff >= segment.offset && elf.phoff - segment.offset <= segment.file_bytes &&
            phbytes <= segment.file_bytes - (elf.phoff - segment.offset))
            result.phdr = address + elf.phoff - segment.offset;
    }
    if (elf.entry > top - result.bias)
        return false;
    result.entry = elf.entry + result.bias;
    return executable(space, result.entry);
}

bool seal_relro(Space& space, const Loaded& object) {
    for (unsigned i = 0; i < object.elf->phnum; ++i) {
        const auto& p = object.segments[i];
        if (p.type != 0x6474e552)
            continue;
        if (p.address > top - object.bias || !valid_range(object.bias + p.address, p.memory_bytes))
            return false;
        if (!tunix::loader::visit_relro(object.segments.data, object.elf->phnum, p, object.bias,
                                        [&](uintptr_t address, size_t bytes) {
                                            return protect(space, address, bytes, read);
                                        }))
            return false;
    }
    return true;
}

// Static PIE requires only relative relocations. Symbol resolution belongs to
// the native userspace interpreter; unsupported static relocation forms fail.
bool relocate_static(Space& space, const Loaded& object, bool allow_ifunc = false) {
    if (!object.dynamic)
        return seal_relro(space, object);

    using Dynamic = tunix::loader::Dynamic;

    uintptr_t rela = 0, plt = 0;
    size_t bytes = 0, stride = 24, plt_bytes = 0, plt_type = 7;
    bool indirect = false;
    bool terminated = false;
    for (size_t offset = 0; offset < object.dynamic_bytes; offset += sizeof(Dynamic)) {
        Dynamic d;
        if (!copy_from(space, &d, object.dynamic + offset, sizeof(d)))
            return false;
        if (!d.tag) {
            terminated = true;
            break;
        }
        if (d.tag == 1 || d.tag == 17 || d.tag == 22 || d.tag == 35)
            return false; // NEEDED, REL, TEXTREL and RELR need ld.so.
        if (d.tag == 23) {
            if (!allow_ifunc || d.value > top - object.bias)
                return false;
            plt = object.bias + d.value;
        }
        if (d.tag == 2)
            plt_bytes = d.value;
        if (d.tag == 20)
            plt_type = d.value;
        if (d.tag == 7) {
            if (d.value > top - object.bias)
                return false;
            rela = object.bias + d.value;
        }
        if (d.tag == 8)
            bytes = d.value;
        if (d.tag == 9)
            stride = d.value;
    }
    if (!terminated || stride != 24 || bytes % 24 || (bytes && !rela))
        return false;
    if (plt_type != 7 || plt_bytes % 24 || (plt_bytes && !plt))
        return false;
    for (unsigned table = 0; table < 2; ++table) {
        const auto table_bytes = table ? plt_bytes : bytes;
        const auto table_address = table ? plt : rela;
        if (!table_bytes)
            continue;
        // Each table must lie in file-initialized bytes of this object's
        // readable PT_LOAD. A large table costs work only if the file supplies it.
        bool contained = false;
        const auto relative = table_address - object.bias;
        for (unsigned i = 0; i < object.elf->phnum; ++i) {
            const auto& p = object.segments[i];
            if (p.type == 1 && (p.flags & 4) && relative >= p.address &&
                relative - p.address <= p.file_bytes &&
                table_bytes <= p.file_bytes - (relative - p.address)) {
                contained = true;
                break;
            }
        }
        if (!contained)
            return false;
        for (size_t offset = 0; offset < table_bytes; offset += 24) {
            if (offset && !(offset % (1024 * 24)))
                thread::reschedule_if_needed();

            struct Rela {
                uint64_t address, info;
                int64_t addend;
            } r;

            if (!copy_from(space, &r, table_address + offset, sizeof(r)) ||
                (r.info != 8 && !(allow_ifunc && r.info == 37)) || r.address > top - object.bias)
                return false;
            if (r.info == 37) {
                if (!object.phdr || r.addend < 0 || uint64_t(r.addend) > top - object.bias ||
                    !executable(space, object.bias + uint64_t(r.addend)))
                    return false;
                // Check the destination without running arbitrary user callbacks in
                // the kernel. The userspace bootstrap validates image ranges again.
                bool writable = false;
                for (unsigned i = 0; i < object.elf->phnum; ++i) {
                    const auto& p = object.segments[i];
                    if (p.type == 1 && (p.flags & 7) == 6 && r.address >= p.address &&
                        r.address - p.address <= p.memory_bytes &&
                        sizeof(uint64_t) <= p.memory_bytes - (r.address - p.address))
                        writable = true;
                }
                if (!writable)
                    return false;
                uint64_t zero = 0;
                if (!copy_to(space, object.bias + r.address, &zero, sizeof(zero)))
                    return false;
                indirect = true;
                continue;
            }
            const auto value = object.bias + uint64_t(r.addend);
            if (!copy_to(space, object.bias + r.address, &value, sizeof(value)))
                return false;
        }
    }
    if (indirect) {
        space.static_ifunc = object.bias + 1;
        return true;
    }
    return seal_relro(space, object);
}

struct WorkerImage {
    ExecutionAbi abi = ExecutionAbi::native;
    const char* program = nullptr; // Stable catalog identity, never argv[0].
};

Space* load(const Image& image, x86::InterruptFrame& frame, uintptr_t& tls,
            const security::Credentials* authority = nullptr,
            service_image::Role required_role = service_image::Role::none,
            long* load_error = nullptr, bool secure = false,
            vfs::MountNamespace* filesystem = nullptr,
            uint64_t stack_limit = ResourceLimits::default_stack, bool confined = false,
            cap_profile::Generation* generation = nullptr,
            const disk_driver::Candidate* driver = nullptr, bool disable_jit = false,
            const Image* loader_source = nullptr, bool restricted = false,
            workload::Controller* controller = nullptr, WorkerImage worker = {}) {
    const auto abi = worker.abi;
    if (load_error)
        *load_error = -TU_ENOEXEC;
    service_image::Role identity;
    if (!service_image::identify(image.data(), image.size(), identity) ||
        (required_role != service_image::Role::none && identity != required_role &&
         !(driver && driver->authenticates(image, required_role)))) {
        return nullptr;
    }
    if (abi == ExecutionAbi::linux_x86_64 &&
        (!confined || !restricted || !disable_jit || secure || generation || driver ||
         identity != service_image::Role::none))
        return nullptr;
    auto* space = create_space();
    if (!space) {
        if (load_error)
            *load_error = -TU_ENOMEM;
        return nullptr;
    }
    if (TUNIX_USER_ASLR && !space->layout.seeded) {
        if (load_error)
            *load_error = -TU_EAGAIN;
        release_space(*space);
        return nullptr;
    }
    // Role images, credential transitions and capability profiles all enter
    // through admitted ELF code. Dropping a profile at fork cannot lift this.
    space->assign_budget(controller);
    space->abi = abi;
    space->linux_program = worker.program;
    space->jit_disabled = disable_jit;
    space->restricted_code = restricted;
    space->image_code_only = disable_jit || secure || required_role != service_image::Role::none ||
                             identity != service_image::Role::none || generation;
    if (generation) {
        __atomic_add_fetch(&generation->references, 1u, __ATOMIC_RELAXED);
        space->cap_generation = generation;
    }
    Loaded main, interpreter;
    Image interpreter_image;
    uintptr_t entry = 0;
    if (!load_object(*space, image, main, false, load_error))
        goto fail;
    if (required_role != service_image::Role::none && main.interpreter.data) {
        goto fail; // Controlled roles require the authenticated static image alone.
    }
    space->image_entry = main.entry;
    space->image_phdr = main.phdr;
    space->image_phnum = main.elf->phnum;
    space->image_base = main.bias;
    entry = main.entry;
    if (abi == ExecutionAbi::linux_x86_64) {
        // A single catalog can mix static and dynamic programs. Only map
        // its pinned interpreter when this image requests one. A standalone
        // static launch still must not supply an unexpected second image.
        if (!main.phdr || (!main.interpreter.data && loader_source && !worker.program))
            goto fail;
        if (main.interpreter.data) {
            if (!loader_source ||
                !load_object(*space, *loader_source, interpreter, true, load_error))
                goto fail;
            entry = interpreter.entry;
            space->interpreter_base = interpreter.bias;
        }
        // The Linux CRT or its interpreter owns TLS, IFUNC and RELRO.
        // Never install native bootstrap helpers in this address space.
        space->program_break = space->layout[Arena::heap].start;
        tls = 0;
    } else if (main.interpreter.data) {
        if (confined && !loader_source) {
            if (load_error)
                *load_error = -TU_EPERM;
            goto fail;
        }
        if (!main.phdr)
            goto fail;
        long error = 0;
        if (loader_source)
            interpreter_image = *loader_source;
        else
            error =
                vfs::image(filesystem ? vfs::namespace_root(*filesystem) : vfs::root(),
                           main.interpreter.data, interpreter_image, authority, secure, filesystem);
        if (error) {
            if (load_error)
                *load_error = error;
            goto fail;
        }
        if (generation) {
            if (auto check = generation->check(interpreter_image)) {
                if (load_error)
                    *load_error = check;
                goto fail;
            }
        }
        if (!load_object(*space, interpreter_image, interpreter, true, load_error) ||
            !relocate_static(*space, interpreter))
            goto fail;
        entry = interpreter.entry;
        space->interpreter_base = interpreter.bias;
    } else if (loader_source || !relocate_static(*space, main, true)) {
        goto fail;
    }
    if (!install_clock_page(*space) || !install_copy_helper(*space)) {
        if (load_error)
            *load_error = -TU_ENOMEM;
        goto fail;
    }
    if (abi == ExecutionAbi::native) {
        // Variant-II static TLS precedes the thread pointer. The existing
        // bootstrap TCB keeps self at FS:0 and errno at FS:8.
        const size_t alignment = main.tls && main.tls->alignment ? main.tls->alignment : 1;
        size_t extent = 0;
        tunix::tls::Area bootstrap;
        if ((main.tls && !tunix::tls::aligned_size(main.tls->memory_bytes, alignment, extent)) ||
            !bootstrap.prepare(extent, 4096, alignment))
            goto fail;
        const auto tls_base = map_anonymous(*space, 0, bootstrap.bytes, read | write, Arena::tls);
        if (!tls_base)
            goto fail;
        tls = bootstrap.pointer(tls_base);
        if (!copy_to(*space, tls, &tls, sizeof(tls)))
            goto fail;
        tunix::tls::Layout layout{};
        layout.header = {tunix::tls::version, sizeof(layout), 0, 0, extent, tls_base,
                         bootstrap.bytes};
        const size_t template_bytes = main.tls ? main.tls->file_bytes : 0;
        size_t descriptor_bytes;
        if (!tunix::tls::page_storage(template_bytes, sizeof(layout), descriptor_bytes))
            goto fail;
        space->tls_layout = map_anonymous(*space, 0, descriptor_bytes, read | write, Arena::tls);
        if (!space->tls_layout)
            goto fail;
        if (main.tls) {
            layout.header.count = 1;
            layout.modules[0] = {space->tls_layout + sizeof(layout),
                                 main.tls->file_bytes,
                                 main.tls->memory_bytes - main.tls->file_bytes,
                                 alignment,
                                 extent,
                                 1,
                                 0};
            // Static PIE TLS may contain relocated pointers. Snapshot the mapped
            // image after relocation, not the original on-disk initializer bytes.
            // Dynamic startup replaces this provisional descriptor in ld.so.
            if (template_bytes && (main.tls->address > top - main.bias ||
                                   !valid_range(main.bias + main.tls->address, template_bytes)))
                goto fail;
            uint8_t buffer[256];
            for (size_t offset = 0; offset < template_bytes;) {
                const size_t chunk = template_bytes - offset < sizeof(buffer)
                                         ? template_bytes - offset
                                         : sizeof(buffer);
                if (!copy_from(*space, buffer, main.bias + main.tls->address + offset, chunk) ||
                    !copy_to(*space, layout.modules[0].initializer + offset, buffer, chunk) ||
                    !copy_to(*space, tls - extent + offset, buffer, chunk))
                    goto fail;
                offset += chunk;
            }
        }
        if (!copy_to(*space, space->tls_layout, &layout, sizeof(layout)) ||
            !protect(*space, space->tls_layout, descriptor_bytes, read))
            goto fail;
    }
    frame = {};
    frame.rip = entry;
    frame.cs = x86::user_code_selector;
    frame.ss = x86::user_data_selector;
    frame.rflags = 0x202;
    frame.rsp = space->layout.stack_ceiling;
    if (!create_main_stack(*space, frame.rsp, stack_limit)) {
        if (load_error)
            *load_error = stack_limit < 4096 ? -TU_E2BIG : -TU_ENOMEM;
        goto fail;
    }
    space->initial_shadow = map_shadow_stack(*space);
    if (!space->initial_shadow)
        goto fail;
    return space;
fail:
    release_space(*space);
    return nullptr;
}

#if TUNIX_SELF_TESTS
bool loader_self_test() {
    constexpr unsigned bytes_size = 4096, property_offset = 3072;
    OwnedArray<uint64_t> backing;
    if (!backing.allocate(bytes_size / sizeof(uint64_t)))
        return false;
    auto* bytes = reinterpret_cast<uint8_t*>(backing.data);
    auto& header = *reinterpret_cast<Elf*>(bytes);
    auto& segment = *reinterpret_cast<Segment*>(bytes + sizeof(Elf));
    header = {{0x7f, 'E', 'L', 'F', 2, 1, 1},
              2,
              62,
              1,
              0x400000,
              sizeof(Elf),
              0,
              0,
              sizeof(Elf),
              sizeof(Segment),
              2,
              0,
              0,
              0};
    segment = {1, 5, 0, 0x400000, 0, bytes_size, 4096, 4096};
    auto& property = *reinterpret_cast<Segment*>(bytes + sizeof(Elf) + sizeof(Segment));
    property = {0x6474e553, 4, property_offset, 0, 0, 32, 32, 8};
    const uint32_t note[] = {4, 16, 5, 0x00554e47, 0xc0000002, 4, 2, 0};
    for (unsigned i = 0; i < sizeof(note); ++i)
        bytes[property_offset + i] = reinterpret_cast<const uint8_t*>(note)[i];
    for (unsigned variant = 0; variant < 12; ++variant) {
        const auto saved_header = header;
        const auto saved_segment = segment;
        switch (variant) {
        case 1:
            header.phoff = UINT64_MAX;
            break;
        case 2:
            header.type = 1;
            break;
        case 3:
            header.machine = 3;
            break;
        case 4:
            header.phnum = bytes_size / sizeof(Segment) + 1;
            break;
        case 5:
            segment.file_bytes = bytes_size + 1;
            break;
        case 6:
            segment.flags = 7;
            break;
        case 7:
            segment.address = top - 4096;
            segment.memory_bytes = 8192;
            break;
        case 8:
            segment.alignment = 3;
            break;
        case 9:
            header.entry = 0x500000;
            break;
        case 10:
            segment.offset = 1;
            break;
        case 11:
            header.phnum = 40;
            break;
        }
        auto* space = create_space();
        if (!space)
            return false;
        Loaded object;
        const auto accepted = load_object(*space, {bytes, bytes + bytes_size}, object, false);
        release_space(*space);
        header = saved_header;
        segment = saved_segment;
        if (accepted != (variant == 0 || variant == 11))
            return false;
    }

    // Forty disjoint load segments and their gaps require more publication
    // records than the former library map stack array held.
    header.type = 3;
    header.phnum = 41;
    auto* segments = &segment;
    for (unsigned i = 0; i < header.phnum; ++i)
        if (i != 1) // Keep the signed-image format's GNU property note.
            segments[i] = {1, 4, 0, i * 8192u, 0, 0, 4096, 4096};
    auto* space = create_space();
    if (!space)
        return false;
    const auto mapped = map_library(*space, {bytes, bytes + bytes_size});
    release_space(*space);
    return mapped > 0;
}
#endif

uint32_t observe_arguments(char (&out)[TU_PROCESS_INFO_ARGS], const Arguments& args) {
    __builtin_memset(out, 0, sizeof(out));
    unsigned used = 0;
    const char* word = args.data;
    for (unsigned i = 0; i < args.argc; ++i) {
        if (i) {
            if (used + 1 == sizeof(out))
                return TU_PROCESS_ARGS_VALID | TU_PROCESS_ARGS_TRUNCATED;
            out[used++] = ' ';
        }
        while (*word) {
            if (used + 1 == sizeof(out))
                return TU_PROCESS_ARGS_VALID | TU_PROCESS_ARGS_TRUNCATED;
            out[used++] = *word++;
        }
        ++word;
    }
    return TU_PROCESS_ARGS_VALID;
}

long resolve_scripts(Process& p, const security::Credentials& authority, const char* name,
                     Image& image, Arguments& args, vfs::Path& resolved, AccountLaunch* launch) {
    // Account switches open scripts through read-only image descriptors.
    // Ordinary exec retains the caller's interpreter and pathname semantics.
    char script_name[256]{};
    for (unsigned depth = 0;; ++depth) {
        char line[257];
        if (image.size() < 2)
            break;
        if (auto error = image.read(0, line, 2))
            return error;
        if (line[0] != '#' || line[1] != '!')
            break;
        if (depth == 4)
            return -TU_ELOOP;
        const auto size = image.size() < sizeof(line) - 1 ? image.size() : sizeof(line) - 1;
        if (auto error = image.read(2, line + 2, size - 2))
            return error;
        size_t end = 2;
        while (end < size && line[end] != '\n' && line[end])
            ++end;
        if ((end == size && image.size() > size) || (end < size && !line[end]))
            return -TU_ENOEXEC;
        while (end > 2 && (line[end - 1] == ' ' || line[end - 1] == '\t'))
            --end;
        line[end] = 0;
        char* interpreter = line + 2;
        while (*interpreter == ' ' || *interpreter == '\t')
            ++interpreter;
        if (!*interpreter)
            return -TU_ENOEXEC;
        char* option = interpreter;
        while (*option && *option != ' ' && *option != '\t')
            ++option;
        if (*option) {
            *option++ = 0;
            while (*option == ' ' || *option == '\t')
                ++option;
        }
        const char* script = depth ? script_name : name;
        char alias[32];
        if (launch) {
            if (*interpreter != '/')
                return -TU_EACCES;
            if (auto error = launch->script(image, alias))
                return error;
            script = alias;
        }
        if (auto error = args.script(interpreter, *option ? option : nullptr, script))
            return error;
        __builtin_memcpy(script_name, interpreter, string_bytes(interpreter));
        if (launch) {
            if (auto error = vfs::resolve(launch->cwd, script_name, launch->entry, &authority,
                                          false, true, p.filesystem->mounts))
                return error;
            if (auto error = vfs::executable_image(launch->entry, image, &authority))
                return error;
            if (image.metadata().nosuid || (image.metadata().mode & 06000))
                return -TU_EPERM;
            continue;
        }
        if (auto error = vfs::image(current_directory(p), script_name, image, &authority, false,
                                    p.filesystem->mounts, &resolved))
            return error;
    }
    return 0;
}

long initial_stack(Space& space, x86::InterruptFrame& frame, const Arguments& args,
                   const security::Credentials& identity = {}, bool secure = false,
                   uint64_t limit = ResourceLimits::default_stack,
                   const char* executable = nullptr) {
    // A single exec-time draw also serves protected DSOs loaded later. Fork
    // retains the guard because the child inherits active protected frames.
    uint64_t seed[2];
    const bool seeded = random::bytes(seed, sizeof(seed));
    const bool linux_worker = space.abi == ExecutionAbi::linux_x86_64;
    if (linux_worker && !seeded)
        return -TU_EAGAIN; // A Linux CRT expects AT_RANDOM on entry.
    const auto seed_address = frame.rsp - (seeded ? sizeof(seed) : 0);
    const auto path_bytes = executable ? string_bytes(executable) : 0;
    const auto path_address = seed_address - path_bytes;
    const auto strings = path_address - args.used;

    struct Auxiliary {
        uintptr_t key, value;
    };

    const Auxiliary common[] = {
        {6, 4096},                   // AT_PAGESZ
        {9, space.image_entry},      // AT_ENTRY, including when ld.so starts first
        {3, space.image_phdr},       // AT_PHDR
        {4, sizeof(Segment)},        // AT_PHENT
        {5, space.image_phnum},      // AT_PHNUM
        {7, space.interpreter_base}, // AT_BASE
        {11, identity.user.real},
        {12, identity.user.effective},
        {13, identity.group.real},
        {14, identity.group.effective},
        {seeded ? 25u : 1u, seeded ? seed_address : 0}, // AT_RANDOM or AT_IGNORE
        {23, secure},                                   // AT_SECURE is a kernel decision.
    };
    const Auxiliary native[] = {
        {31, executable ? path_address : 0}, // AT_EXECFN comes from the pinned image path.
        {TU_AT_CHECKED_COPY_V1, space.checked_copy},
        {TU_AT_ROBUST_UNLOCK_V1, robust_unlock_helper(space)},
        {tunix::loader::auxiliary, 0}, // Filled by the native interpreter.
        {TU_AT_CPU_FEATURES_V1, x86::xstate::userspace_features()},
        {TU_AT_STATIC_IFUNC_V1, space.static_ifunc},
        {TU_AT_PHYSICAL_PAGES_V1, memory::pages.managed_pages()},
        {tunix::clock::auxiliary, space.clock_page},
        {tunix::tls::auxiliary, space.tls_layout},
        {0, 0},
    };
    const Auxiliary linux_tail[] = {
        {TU_AT_CHECKED_COPY_V1, space.checked_copy},
        {17, 100},                     // Linux x86 AT_CLKTCK
        {33, space.clock_page - 4096}, // AT_SYSINFO_EHDR, immediately before the clock page
        {executable ? 31u : 1u, executable ? path_address : 0}, // AT_EXECFN or AT_IGNORE
        {0, 0},
    };
    const auto* tail = linux_worker ? linux_tail : native;
    const auto tail_bytes = linux_worker ? sizeof(linux_tail) : sizeof(native);
    const size_t pointers = size_t(args.argc) + args.envc + 3;
    const auto high = frame.rsp;
    const auto vector_bytes = pointers * sizeof(uintptr_t);
    frame.rsp = (strings - vector_bytes - sizeof(common) - tail_bytes) & ~uintptr_t(15);
    if (linux_worker) {
        space.linux_auxv = frame.rsp + vector_bytes;
        space.linux_auxv_bytes = sizeof(common) + tail_bytes;
    }
    if (high - frame.rsp > (limit & ~uint64_t(4095)))
        return -TU_E2BIG;
    if (frame.rsp < space.main_stack_low && !grow_main_stack(space, frame.rsp, limit))
        return -TU_ENOMEM;
    if ((seeded && !copy_to(space, seed_address, seed, sizeof(seed))) ||
        (path_bytes && !copy_to(space, path_address, executable, path_bytes)) ||
        !copy_to(space, strings, args.data, args.used) ||
        !copy_to(space, frame.rsp + vector_bytes, common, sizeof(common)) ||
        !copy_to(space, frame.rsp + vector_bytes + sizeof(common), tail, tail_bytes))
        return -TU_ENOMEM;

    // Stream pointer slots in small batches. No argument-sized kernel stack
    // frame or second vector allocation is needed, even for empty strings.
    uintptr_t words[32];
    const char* word = args.data;
    for (size_t base = 0; base < pointers;) {
        size_t count = 0;
        while (base + count < pointers && count < sizeof(words) / sizeof(*words)) {
            const size_t index = base + count;
            if (!index)
                words[count++] = args.argc;
            else if (index == args.argc + 1 || index + 1 == pointers)
                words[count++] = 0;
            else {
                words[count++] = strings + (word - args.data);
                word += string_bytes(word);
            }
        }
        if (!copy_to(space, frame.rsp + base * 8, words, count * 8))
            return -TU_ENOMEM;
        base += count;
    }
    return 0;
}

// Exec requests sibling exit first. Namespace entry instead proves that
// no sibling remains linked. Both must release tasks_lock before waiting.
bool finish_sibling_retirement(Task& caller) {
    const auto result = caller.process->events.wait(
        [](void* pointer) {
            const auto& task = *static_cast<Task*>(pointer);
            return __atomic_load_n(&task.process->task_count, __ATOMIC_ACQUIRE) == 1 ||
                   __atomic_load_n(&task.terminate, __ATOMIC_ACQUIRE) ||
                   __atomic_load_n(&task.process->dying, __ATOMIC_ACQUIRE);
        },
        &caller);
    return result == thread::WaitResult::ready &&
           !__atomic_load_n(&caller.terminate, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&caller.process->dying, __ATOMIC_ACQUIRE);
}

void reap_task(Task& task) {
    auto& p = *task.process;
    const auto completion_queue = task.reaper_queue;
    {
        LockedIrq guard(p.tasks_lock);
        if (!task.retiring) {
            task.retiring = true;
            unregister_task(task);
        }
    }
    {
        LockedIrq guard(task.retirement_lock);
        if (__atomic_load_n(&task.references, __ATOMIC_ACQUIRE) != 1) {
            task.reap_waiting = true;
            __atomic_add_fetch(&reapers[task.reaper_queue].waiting, 1u, __ATOMIC_RELEASE);
            return;
        }
    }
    if (!p.fair_controls.lock())
        debug::panic("user", "task scheduling unlink outside thread context");
    {
        LockedIrq guard(p.tasks_lock);
        if (task.previous)
            task.previous->next = task.next;
        else
            p.tasks = task.next;
        if (task.next)
            task.next->previous = task.previous;
    }
    p.fair_controls.unlock();
    retire_cpu_timer_watch(thread::cpu_timer_watch(*task.thread));
    retire_priority_mutexes(task);
    if (!thread::reap(*task.thread))
        debug::panic("user", "retired task not reclaimable");
    robust_retire(task, *p.space);
    retire_signal_queues(task);
    if (!release_shadow_stack(*p.space, task.shadow_base))
        debug::panic("user", "retired task shadow stack not reclaimable");
    const auto clear_tid = task.clear_tid;
    destroy_task_storage(&task);
    if (clear_tid && store_word(*p.space, clear_tid, 0))
        futex_wake_address(*p.space, clear_tid);
    // Exec may replace the root only after every cleanup using it is complete.
    const auto remaining = __atomic_sub_fetch(&p.task_count, 1u, __ATOMIC_ACQ_REL);
    p.events.wake_all();
    if (remaining) {
        put(p);
        return;
    }
    if (p.pid == 1)
        debug::panic("init", "PID 1 exited");
    userfs::retire_process(p);
    retire_aio(p);
    retire_posix_timers(p);
    retire_cpu_limit(p);
    retire_signal_queues(p);
    retire_interval_timer(p);
    p.charge.retire();
    revoke_service(p);
    service_binding::retire_process(p);
    device::owner_lost(p);
    ipc::semaphore_exit(p);
    ipc::retire_image_transports(p);
    ipc::retire_posix_queue_notifications(p);
    retire_callbacks(p);
    auto* files = p.files;
    // A binding may retain the files past the process itself. No other
    // process can own a Linux worker's table. Unlink signalfd event watches
    // while their per-process source still exists.
    if (p.signal_observed && files->event_domain) {
        service_binding::FilesChange enrollment(*files);
        ipc::event_set_retire(*files, -1);
    }
    vfs::record_exit(*files, {p.incarnation, p.pid});
    p.files = nullptr;
    release_files(files);
    set_directory(p, {});
    if (!p.image_lock.lock())
        debug::panic("process-info", "retirement image lock");
    discard_launch(p);
    auto* retired_space = p.space;
    p.space = nullptr;
    p.image_lock.unlock();
    release_owned_space(*retired_space);
    if (p.domain) {
        confinement::leave(*p.domain);
        p.domain_retired = true;
    }
    terminal_owner_exit(p);
    reparent_children(p);
    // Transfer the final task's process pin through controller cleanup; individual
    // IRQ operations enter their own BSP scope.
    // Return to the originating shard, even if its consumer migrated.
    p.finalize_queue = completion_queue;
    enqueue_process(p, 0);
}

void finalize_process(Process& p) {
    if (!p.controller_done) {
        release_interrupts(p.pid);
        p.controller_done = true;
        enqueue_process(p, p.finalize_queue);
        return;
    }
    // All user threads have been reaped: the process owner has no writers.
    account::Usage final;
    if (!process::usage_times(*p.kernel_owner, final))
        debug::panic("account", "cannot freeze retired process usage");
    p.final_usage = final;
    if (!p.workload_gate.lock())
        debug::panic("workload", "cannot lock retiring membership");
    workload::finish(p, final);
    p.workload_gate.unlock();
    auto* parent = lookup_parent(p);
    if (parent && no_zombie(*parent))
        remove_process(p);
    if (parent)
        put(*parent);
    __atomic_store_n(&p.state, State::zombie, __ATOMIC_RELEASE);
    send_child_event(p, (p.status & 127) ? TU_CLD_KILLED : TU_CLD_EXITED,
                     (p.status & 127) ? p.status & 127 : (p.status >> 8) & 255);
    // A disposition update can race the pre-publication check and its own scan.
    auto_reap(p);
    put(p);
}

bool reap_one(Reaper& queue, bool prefer_process) {
    Task* task = nullptr;
    Process* process = nullptr;
    {
        LockedIrq guard(queue.lock);
        // Alternate work types so neither teardown phase can starve.
        if (queue.processes && (!queue.tasks || prefer_process)) {
            process = queue.processes;
            queue.processes = process->finalize_next;
            if (!queue.processes)
                queue.process_tail = nullptr;
        } else if (queue.tasks) {
            task = queue.tasks;
            queue.tasks = task->retire_next;
            if (!queue.tasks)
                queue.task_tail = nullptr;
        } else {
            return false;
        }
        __atomic_sub_fetch(&queue.pending, 1u, __ATOMIC_RELEASE);
    }
    if (task)
        reap_task(*task);
    else
        finalize_process(*process);
    return true;
}

void reaper_worker(void* context) {
    thread::verify_migratable_worker("process-reaper");
    auto& queue = *static_cast<Reaper*>(context);
    for (;;) {
        for (unsigned budget = 0; budget < 32; ++budget)
            if (!reap_one(queue, budget & 1))
                break;
        if (__atomic_load_n(&queue.pending, __ATOMIC_ACQUIRE)) {
            thread::yield();
            continue;
        }
        if (queue.events.wait(
                [](void* arg) {
                    return __atomic_load_n(&static_cast<Reaper*>(arg)->pending, __ATOMIC_ACQUIRE) !=
                           0;
                },
                &queue) != thread::WaitResult::ready)
            debug::panic("user", "invalid retirement wait");
    }
}

#if TUNIX_SELF_TESTS
// Hold a lookup-style lease across genuine kernel-thread retirement. Run before
// starting consumers, so the final lease release and backlog can be inspected.
void retirement_lease_test() {
    auto require = [](bool ok) {
        if (!ok)
            debug::panic("user", "retirement lease self-test failed");
    };
    auto* p = object<Process>();
    auto* task = object<Task>();
    require(p && task);
    p->space = create_space();
    require(p->space != nullptr);
    task->shadow_base = map_shadow_stack(*p->space);
    task->thread = thread::create([](void*) {}, nullptr, {0});
    require(task->shadow_base && task->thread);
    require(thread::join(*task->thread, clock::now() + 2000000000) == thread::WaitResult::ready);
    // A second counted task keeps this isolated test out of process finalization.
    p->references = p->task_count = 2;
    p->tasks = task;
    task->process = p;
    task->references = 2;
    task->retiring = true; // This isolated task never had a public TID.
    reap_task(*task);
    require(task->reap_waiting && p->task_count == 2 && thread::finished(*task->thread));
    put_task(*task);
    require(reapers[0].pending == 1);
    require(reap_one(reapers[0], false));
    require(!reapers[0].pending && !p->tasks && p->task_count == 1 && p->references == 1);
    release_space(*p->space);
    memory::deallocate(p);
    console::write("userspace: reference-held retirement/requeue/drain passed\n");
}
#endif

}

void retain(Process& p) {
    auto count = __atomic_load_n(&p.references, __ATOMIC_RELAXED);
    do {
        if (!count || count == UINT32_MAX)
            debug::panic("user", "invalid process retain");
    } while (!__atomic_compare_exchange_n(&p.references, &count, count + 1, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
}

void retire_task(void* pointer) {
    auto& task = *static_cast<Task*>(pointer);
    task.charge.retire();
    task.shadow_charge.retire();
    task.reaper_queue = x86::current_cpu().id.value;
    enqueue_task(task);
}

void put_task(Task& task) {
    LockedIrq guard(task.retirement_lock);
    const auto old = __atomic_fetch_sub(&task.references, 1u, __ATOMIC_ACQ_REL);
    if (old < 2)
        debug::panic("user", "invalid task lease release");
    if (old == 2 && task.reap_waiting) {
        task.reap_waiting = false;
        __atomic_sub_fetch(&reapers[task.reaper_queue].waiting, 1u, __ATOMIC_RELEASE);
        enqueue_task(task);
    }
}

void auto_reap(Process& p) {
    if (__atomic_load_n(&p.state, __ATOMIC_ACQUIRE) != State::zombie)
        return;
    if (auto* parent = lookup_parent(p)) {
        if (no_zombie(*parent))
            remove_process(p);
        parent->events.wake_all();
        put(*parent);
    }
}

void cleanup_usage(uint64_t& queued, uint64_t& waiting) {
    queued = waiting = 0;
    for (auto& reaper : reapers) {
        queued += __atomic_load_n(&reaper.pending, __ATOMIC_ACQUIRE);
        waiting += __atomic_load_n(&reaper.waiting, __ATOMIC_ACQUIRE);
    }
}

Task* current_task() {
    auto* t = thread::current();
    return t ? static_cast<Task*>(t->user_data) : nullptr;
}

vfs::Files* current_files() {
    auto* task = current_task();
    return task ? task->process->files : nullptr;
}

void prepare_thread_entry(const thread::Thread& thread) {
    if (thread.user_data)
        prepare_entry(*static_cast<Task*>(thread.user_data)->process->space);
}

void finish_thread_leave() {
    finish_leave();
}

void put(Process& process) {
    auto* p = &process;
    while (p) {
        const auto old = __atomic_fetch_sub(&p->references, 1u, __ATOMIC_ACQ_REL);
        if (!old)
            debug::panic("user", "invalid process release");
        if (old != 1)
            return;
        if (p->cpu_limit_clock)
            retire_cpu_limit(*p); // Failed admission before the first task starts.
        if (p->space)
            release_owned_space(*p->space);
        release_actions(p->actions);
        release_files(p->files);
        if (!process::destroy(*p->kernel_owner))
            debug::panic("user", "process owner still referenced");
        auto* parent = p->parent_owner;
        destroy_process_storage(p);
        p = parent; // A retained ancestry chain must not consume the kernel stack.
    }
}

long workload::enter_workload_app(Process& process, uintptr_t address) {
    ImageGuard image(process);
    if (!image)
        return -TU_EINTR;
    if (__atomic_load_n(&process.task_count, __ATOMIC_ACQUIRE) != 1)
        return -TU_EBUSY;
    if (capability_mode(process) || active_service_role(process) != service_image::Role::none)
        return -TU_EPERM;
    if (!process.workload_gate.lock())
        return -TU_EINTR;

    struct Gate {
        thread::Mutex& lock;

        ~Gate() {
            lock.unlock();
        }
    } gate{process.workload_gate};

    if (!creates_job(*process.workload_group))
        return -TU_EPERM;
    if (process.workload_app_entered)
        return -TU_EALREADY;
    if (process.controller)
        return -TU_EPERM;
    tunix_workload_limits limits{};
    if (address) {
        if (__atomic_load_n(&process.space->process_owners, __ATOMIC_ACQUIRE) != 1)
            return -TU_EBUSY;
        if (auto error = read_limits(process, address, limits))
            return error;
    }
    account::Usage used;
    if (!process::usage_times(*process.kernel_owner, used))
        return -TU_EAGAIN;
    auto* application = create_app(*process.workload_group, credentials(process).user.effective);
    if (!application)
        return -TU_ENOMEM;
    if (address) {
        auto* controller = create_controller(*application, limits);
        if (!controller || !take_task(controller)) {
            release_controller(controller);
            put(application);
            return -TU_ENOMEM;
        }
        __atomic_store_n(&process.controller, controller, __ATOMIC_RELEASE);
        process.space->assign_budget(controller);
        bind_cpu(*current_task()->thread, controller);
    }
    auto* old = replace_workload(process, *application, used);
    process.workload_app_entered = true;
    workload::put(old);
    workload::put(application);
    return 0;
}

long require_context_owner(Process& process) {
    if (__atomic_load_n(&process.task_count, __ATOMIC_ACQUIRE) == 1)
        return 0;

    auto& caller = *current_task();
    {
        LockedIrq tasks(process.tasks_lock);
        // A raw clone or another application thread can live indefinitely.
        // Never wait for one to cooperate with a process-wide switch.
        if (process.tasks != &caller || caller.next)
            return -TU_EBUSY;
    }

    // pthread_join can observe clear_tid before the reaper has finished its
    // futex wake. At this point only the caller could create another task.
    // Wait for the last use of the old context without guessing a retry count.
    return finish_sibling_retirement(caller) ? 0 : -TU_EINTR;
}

#include "worker_spawn.inc"

long confinement::control(unsigned operation, uintptr_t value) {
    auto& p = *current_task()->process;
    if (operation == TU_CONFINEMENT_SPAWN)
        return spawn_worker(p, value, 0);
    if (operation == TU_CONFINEMENT_SPAWN_LIMITED) {
        tunix_limited_worker launch{};
        if (!copy_from(*p.space, &launch, value, sizeof(launch)) || !launch.limits)
            return -TU_EFAULT;
        return spawn_worker(p, uintptr_t(launch.worker), uintptr_t(launch.limits));
    }
    if (operation == TU_CONFINEMENT_GET) {
        tunix_confinement out{};
        out.version = TU_CONFINEMENT_VERSION;
        out.size = sizeof(out);
        {
            LockedIrq guard(p.authority_lock);
            out.domain = p.domain ? p.domain->charge.identity() : 0;
            out.allowed = p.ceiling & TU_ALLOW_ALL;
            out.active = active(p);
            out.capability = p.capability_mode;
        }
        return copy_to(*p.space, value, &out, sizeof(out)) ? 0 : -TU_EFAULT;
    }
    if (operation != TU_CONFINEMENT_LIMIT || (value & ~TU_ALLOW_ALL))
        return -TU_EINVAL;

    ImageGuard image(p);
    if (!image)
        return -TU_EINTR;
    if (!allows(p, value) || service_role(p) != service_image::Role::none ||
        p.space->cap_generation || p.space->remote_session || p.account_launch || p.device_claims ||
        p.retained_display_claim || p.seat_offer)
        return -TU_EPERM;
    if (auto error = require_context_owner(p))
        return error;
    // No sibling may have already passed the dispatcher with the old ceiling.
    // Reject cross-process aliases too, even if that process is also confined.
    if (__atomic_load_n(&p.space->process_owners, __ATOMIC_ACQUIRE) != 1 ||
        __atomic_load_n(&p.files->process_owners, __ATOMIC_ACQUIRE) != 1)
        return -TU_EBUSY;
    restrict_code(*p.space, value & TU_ALLOW_JIT);
    LockedIrq guard(p.authority_lock);
    p.no_new_privileges = true;
    p.capabilities = 0;
    __atomic_store_n(&p.ceiling, value, __ATOMIC_RELEASE);
    return 0;
}

// Preparation owns the new context; the image gate excludes clone/exec and
// the actual task count includes off-stack retirement and libc helper threads.
long enter_fs_context(FsContext& replacement) {
    auto& process = *current_task()->process;
    FsContext* old = nullptr;
    {
        ImageGuard image(process);
        if (!image)
            return -TU_EINTR;
        if (capability_mode(process) || service_role(process) != service_image::Role::none)
            return -TU_EPERM;
        if (auto error = require_context_owner(process))
            return error;
        vfs::NamespaceRead topology(replacement.mounts);
        const auto& table = vfs::namespace_topology_locked(*replacement.mounts);
        if (!table.contains(replacement.root.view()) || !table.contains(replacement.cwd.view()) ||
            !table.root().same_location(replacement.root))
            return -TU_EXDEV;
        LockedIrq tasks(process.tasks_lock);
        if (process.dying || current_task()->terminate)
            return -TU_EINTR;
        replacement.creation_mask = creation_mask(process);
        retain_fs_context(replacement);
        old = process.filesystem;
        process.filesystem = &replacement;
    }
    release_fs_context(old);
    return 0;
}

long create_child(x86::InterruptFrame& frame, uint64_t flags, uintptr_t stack, uintptr_t parent_tid,
                  uintptr_t child_tid, uintptr_t tls, uintptr_t scheduling, unsigned handoff,
                  bool suspend_parent) {
    auto& caller = *current_task();
    auto& parent = *caller.process;
    if (__atomic_load_n(&parent.dying, __ATOMIC_ACQUIRE))
        return -TU_EAGAIN;
    constexpr uint64_t allowed = 255 | TU_CLONE_VM | TU_CLONE_FILES | TU_CLONE_SIGHAND |
                                 TU_CLONE_THREAD | TU_CLONE_SETTLS | TU_CLONE_PARENT_SETTID |
                                 TU_CLONE_CHILD_CLEARTID | TU_CLONE_CHILD_SETTID | TU_CLONE_NEWNS |
                                 TU_CLONE_SCHED;
    const bool same_process = flags & TU_CLONE_THREAD;
    if ((flags & ~allowed) || ((flags & TU_CLONE_NEWNS) && same_process) ||
        ((flags & TU_CLONE_SCHED) && !same_process) ||
        (same_process &&
         ((flags & (TU_CLONE_VM | TU_CLONE_SIGHAND)) != (TU_CLONE_VM | TU_CLONE_SIGHAND) ||
          (flags & 255))) ||
        (!same_process && ((flags & 255) != TU_SIGCHLD || (flags & TU_CLONE_SIGHAND))) ||
        ((flags & TU_CLONE_VM) && (!valid_range(stack - 1, 1) || (stack & 15))) ||
        ((flags & TU_CLONE_SETTLS) && !valid_range(tls, 1)))
        return -TU_EINVAL;
    thread::Scheduling schedule;
    if (flags & TU_CLONE_SCHED) {
        tunix_sched_param parameters{};
        if (!copy_from(*parent.space, &parameters, scheduling, sizeof(parameters)))
            return -TU_EFAULT;
        if (const auto error = decode_schedule(parameters, schedule))
            return error;
        if (schedule.priority && !may_administer_machine(parent))
            return -TU_EPERM;
    } else if (const auto error = thread::get_scheduling(*caller.thread, schedule))
        return error;

    if (((flags & TU_CLONE_PARENT_SETTID) && (parent_tid & 3)) ||
        ((flags & (TU_CLONE_CHILD_SETTID | TU_CLONE_CHILD_CLEARTID)) && (child_tid & 3)))
        return -TU_EINVAL;
    if (!lock_image(parent))
        return -TU_EAGAIN;
    if ((flags & TU_CLONE_NEWNS) && capability_mode(parent)) {
        parent.image_lock.unlock();
        return -TU_EPERM;
    }
    // Reject unprofiled session requests before copying a potentially large VM.
    if ((handoff && !parent.space->cap_generation) ||
        (!same_process && (parent.space->cap_generation || parent.space->remote_session) &&
         (flags & (TU_CLONE_VM | TU_CLONE_FILES)))) {
        parent.image_lock.unlock();
        return -TU_EPERM;
    }
    if (!same_process && !device::may_fork(parent)) {
        parent.image_lock.unlock();
        return -TU_EBUSY;
    }
    if (!same_process) {
        const auto* profile = service_policy::lookup(service_role(parent));
        if (profile && (profile->device_count || profile->role == service_image::Role::network ||
                        profile->role == service_image::Role::users ||
                        profile->role == service_image::Role::storage ||
                        profile->role == service_image::Role::device_policy ||
                        profile->role == service_image::Role::audio ||
                        profile->role == service_image::Role::usb_audio_driver ||
                        profile->role == service_image::Role::dns_https ||
                        (flags & (TU_CLONE_VM | TU_CLONE_FILES)))) {
            parent.image_lock.unlock();
            // Hardware and network roles use threads or authorized launches.
            // Fork must not inherit provider endpoints or delegated authority.
            return -TU_EPERM;
        }
    }
    task_resource::Error creation_error = task_resource::Error::none;
    Process* child = same_process ? &parent : prepare_process(&parent, flags, &creation_error);
    if (!child) {
        parent.image_lock.unlock();
        return creation_error == task_resource::Error::memory ? -TU_ENOMEM : -TU_EAGAIN;
    }
    if (!same_process)
        child->network_context = parent.network_context;
    if (flags & TU_CLONE_NEWNS) {
        auto* context = create_fs_context();
        const auto error =
            context
                ? vfs::clone_mount_namespace(*child->filesystem->mounts, child->filesystem->root,
                                             child->filesystem->cwd, context->mounts, context->root,
                                             context->cwd, credentials(parent).user.effective)
                : -TU_ENOMEM;
        if (error) {
            release_fs_context(context);
            remove_process(*child);
            parent.image_lock.unlock();
            return error;
        }
        context->creation_mask = child->filesystem->creation_mask;
        release_fs_context(child->filesystem);
        child->filesystem = context;
    }
    if (!same_process) {
        if (flags & TU_CLONE_VM) {
            service_binding::retire_process(parent);
            if (!share_process_space(*parent.space)) {
                remove_process(*child);
                parent.image_lock.unlock();
                return -TU_EAGAIN;
            }
            child->space = parent.space;
        } else
            child->space = fork_space(*parent.space, stack ? 0 : caller.shadow_base);
        if (!child->space) {
            remove_process(*child);
            parent.image_lock.unlock();
            return -TU_ENOMEM;
        }
        child->descriptor.root = child->space->root;
        process::set_address_space(*child->kernel_owner, child->descriptor);
    }
    if (handoff) {
        if (auto error = cap_profile::prepare_remote_fork(parent, *child, handoff)) {
            remove_process(*child);
            parent.image_lock.unlock();
            return error;
        }
        if (handoff == TU_CAP_FORK_SESSION && !child->controller) {
            // The approved identity belongs to this unpublished session
            // child. Preserve rollback until the handoff is consumed.
            auto* login = workload::login(child->login.uid);
            if (!login) {
                remove_process(*child);
                parent.image_lock.unlock();
                return -TU_ENOMEM;
            }
            workload::put(child->workload_group);
            child->workload_group = login;
        }
    }
    auto initial = frame;
    initial.rax = 0;
    if (stack)
        initial.rsp = stack;
    auto* task = prepare_task(*child, initial, &caller, stack != 0, &creation_error);
    if (!task) {
        if (!same_process)
            remove_process(*child);
        parent.image_lock.unlock();
        return creation_error == task_resource::Error::memory ? -TU_ENOMEM : -TU_EAGAIN;
    }
    if (schedule.priority) {
        if (const auto error = thread::set_scheduling(*task->thread, schedule)) {
            discard_task(*task);
            if (!same_process)
                remove_process(*child);
            parent.image_lock.unlock();
            return error;
        }
    }
    if (flags & TU_CLONE_SETTLS)
        task->thread->machine.fs_base = tls;
    if (!(flags & TU_CLONE_VM)) {
        task->alternate_stack = caller.alternate_stack;
        task->alternate_stack_size = caller.alternate_stack_size;
    }
    if (flags & TU_CLONE_CHILD_CLEARTID)
        task->clear_tid = child_tid;
    const auto tid = task->tid;
    bool ok =
        !(flags & TU_CLONE_PARENT_SETTID) || store_word(*parent.space, parent_tid, uint32_t(tid));
    if (ok && (flags & TU_CLONE_CHILD_SETTID))
        ok = store_word(*child->space, child_tid, uint32_t(tid));
    if (!ok) {
        discard_task(*task);
        if (!same_process)
            remove_process(*child);
        parent.image_lock.unlock();
        return -TU_EFAULT;
    }
    // Only a published authenticated child consumes the one-use decision. The
    // image gate excludes competing forks throughout preparation and admission.
    if (handoff == TU_CAP_FORK_SESSION) {
        if (auto error = cap_profile::consume_remote_session(*parent.space)) {
            discard_task(*task);
            remove_process(*child);
            parent.image_lock.unlock();
            return error;
        }
    }
    if (same_process) {
        __atomic_store_n(&child->state, State::live, __ATOMIC_RELEASE);
    } else {
        workload::start(*child);
        job_lifecycle(*child);
    }
    // A child may auto-reap as soon as it starts. Save its ID now, and
    // hold its exact identity (not a PID lookup) for the vfork rendezvous.
    const auto result = same_process ? tid : child->pid;
    if (suspend_parent) {
        retain(*child);
        child->waiting_exec = true;
    }
    __atomic_store_n(&task->visible, true, __ATOMIC_RELEASE);
    thread::start(*task->thread);
    parent.image_lock.unlock();
    if (suspend_parent) {
        struct Join {
            Process& child;
            Process& parent;
        } join{*child, parent};

        {
            InterruptWait wait(child->events);
            child->events.wait(
                [](void* pointer) {
                    auto& state = *static_cast<Join*>(pointer);
                    return !__atomic_load_n(&state.child.waiting_exec, __ATOMIC_ACQUIRE) ||
                           !__atomic_load_n(&state.child.task_count, __ATOMIC_ACQUIRE) ||
                           __atomic_load_n(&state.parent.dying, __ATOMIC_ACQUIRE);
                },
                &join, UINT64_MAX, false);
        }
        put(*child);
    }
    return result;
}

void terminate(Process& p, int status) {
    {
        LockedIrq guard(p.tasks_lock);
        if (!p.dying) {
            p.status = status;
            __atomic_store_n(&p.dying, true, __ATOMIC_RELEASE);
        }
        for (auto* t = p.tasks; t; t = t->next) {
            __atomic_store_n(&t->terminate, true, __ATOMIC_RELEASE);
            __atomic_store_n(&t->thread->interrupt_requested, true, __ATOMIC_RELEASE);
        }
    }
    revoke_service(p);
    service_binding::retire_process(p);
    device::owner_lost(p);
    terminal_owner_exit(p);
    job_lifecycle(p);
    wake_interruptible(p);
}

[[noreturn]] void exit_task(int status, bool group) {
    auto& task = *current_task();
    auto& p = *task.process;
    if (group)
        terminate(p, status);
    task.exit_status = status;
    {
        LockedIrq guard(p.tasks_lock);
        task.exiting = true;
        if (!--p.live_tasks) {
            if (!p.dying) {
                p.status = status;
                __atomic_store_n(&p.dying, true, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&p.state, State::exiting, __ATOMIC_RELEASE);
        }
    }
    publish_job_stop(p);
    if (__atomic_load_n(&p.dying, __ATOMIC_ACQUIRE)) {
        revoke_service(p);
        service_binding::retire_process(p);
        device::owner_lost(p);
        terminal_owner_exit(p);
        job_lifecycle(p);
    }
    thread::exit_current();
}

void send_child_event(Process& child, int code, int status) {
    refresh_waitable(child);
    auto* parent = lookup_parent(child);
    if (!parent)
        return;
    bool notify = true;
    {
        ActionGuard guard(parent->actions->lock);
        if (code == TU_CLD_STOPPED || code == TU_CLD_CONTINUED)
            notify = !(parent->actions->entries[TU_SIGCHLD].flags & TU_SA_NOCLDSTOP);
    }
    if (notify) {
        tunix_siginfo info{TU_SIGCHLD, code, child.pid, status, {0}};
        info.uid = credentials(child).user.real;
        post_signal(*parent, TU_SIGCHLD, info);
    }
    parent->events.wake_all();
    put(*parent);
}

void discard_child_statuses(Process& parent) {
    ProcessCursor cursor(0, &parent);
    while (auto* child = cursor.next()) {
        if (!child)
            continue;
        if (__atomic_load_n(&child->parent, __ATOMIC_ACQUIRE) == parent.pid &&
            __atomic_load_n(&child->state, __ATOMIC_ACQUIRE) == State::zombie)
            remove_process(*child);
        put(*child);
    }
    parent.events.wake_all();
}

static long report_child(Process& parent, ChildSelector selector, unsigned options,
                         uintptr_t result_address, bool structured, uintptr_t usage) {
    auto copy_info = [&](const tunix_siginfo_v2& info) {
        if (parent.space->abi == ExecutionAbi::linux_x86_64)
            return !result_address || linux_signal::copy_info(*parent.space, result_address, info);
        return copy_to(*parent.space, result_address, &info, sizeof(info));
    };
    for (;;) {
        ChildReport report;
        bool any;
        auto* selected = claim_child(parent, selector, options, any, report);
        if (selected) {
            const auto child_pid = selected->pid;
            bool copied;
            if (structured) {
                tunix_siginfo_v2 output{{TU_SIGCHLD, 0, child_pid, 0, {0}}, 0, 0};
                auto& info = output.base;
                output.uid = credentials(*selected).user.real;
                if (report.exited) {
                    const auto signal = report.status & 127;
                    info.code = signal ? TU_CLD_KILLED : TU_CLD_EXITED;
                    info.status = signal ? signal : (report.status >> 8) & 255;
                } else if ((report.status & 255) == 127) {
                    info.code = TU_CLD_STOPPED;
                    info.status = report.status >> 8;
                } else {
                    info.code = TU_CLD_CONTINUED;
                    info.status = TU_SIGCONT;
                }
                copied = copy_info(output);
            } else {
                copied = !result_address ||
                         copy_to(*parent.space, result_address, &report.status, sizeof(int));
            }
            // A bad second destination must not consume the first successful
            // wait. Keep the same child claim until both copyouts complete.
            const long error = !copied ? -TU_EFAULT
                               : usage ? linux_child_usage(*selected, report.exited, usage)
                                       : 0;
            const bool consume = !error && !(options & TU_WNOWAIT);
            const bool reap = consume && report.exited;
            {
                LockedIrq guard(selected->tasks_lock);
                if (!reap)
                    selected->wait_claimed = false;
                // A new job event may arrive while the caller's page faults.
                if (consume && !report.exited && selected->job_event_epoch == report.job_epoch) {
                    if ((report.status & 255) == 127)
                        selected->stop_event = false;
                    else
                        selected->continue_event = false;
                }
            }
            bool collected = true;
            if (reap)
                collected = remove_process(*selected, &parent);
            else
                refresh_waitable(*selected);
            put(*selected);
            parent.events.wake_all();
            // An automatic collector may have removed the pinned zombie while
            // copyout slept. Report no child instead of a second successful reap.
            if (error)
                return error;
            if (!collected)
                return -TU_ECHILD;
            return structured ? 0 : child_pid;
        }
        if (!any)
            return -TU_ECHILD;
        if (options & TU_WNOHANG) {
            const tunix_siginfo_v2 empty{};
            if (structured && !copy_info(empty))
                return -TU_EFAULT;
            return 0;
        }

        struct Query {
            Process* parent;
            ChildSelector selector;
            unsigned options;
        } query{&parent, selector, options};

        const auto result = parent.events.wait(
            [](void* pointer) {
                const auto& query = *static_cast<Query*>(pointer);
                return child_ready(*query.parent, query.selector, query.options);
            },
            &query, UINT64_MAX, true);
        if (result == thread::WaitResult::interrupted)
            return -TU_EINTR;
    }
}

long wait_child(int32_t pid, uintptr_t status_address, unsigned options, uintptr_t usage) {
    if (options & ~(TU_WNOHANG | TU_WUNTRACED | TU_WCONTINUED))
        return -TU_EINVAL;
    if (pid == INT32_MIN)
        return -TU_ECHILD;
    auto& parent = *current_task()->process;
    const ChildSelector selector =
        pid > 0    ? ChildSelector{TU_P_PID, pid}
        : pid < -1 ? ChildSelector{TU_P_PGID, -pid}
        : pid == 0 ? ChildSelector{TU_P_PGID, __atomic_load_n(&parent.group, __ATOMIC_ACQUIRE)}
                   : ChildSelector{TU_P_ALL, 0};
    return report_child(parent, selector, options | TU_WEXITED, status_address, false, usage);
}

long wait_child_info(int type, uint32_t id, uintptr_t result_address, unsigned options,
                     uintptr_t usage) {
    constexpr unsigned events = TU_WEXITED | TU_WUNTRACED | TU_WCONTINUED;
    if (!(options & events) || (options & ~(events | TU_WNOWAIT | TU_WNOHANG)) ||
        (type != TU_P_ALL && type != TU_P_PID && type != TU_P_PGID) || (type == TU_P_PID && !id))
        return -TU_EINVAL;
    if (!result_address && current_task()->process->space->abi != ExecutionAbi::linux_x86_64)
        return -TU_EFAULT;
    if (type != TU_P_ALL && id > INT32_MAX)
        return -TU_ECHILD;
    auto& parent = *current_task()->process;
    if (type == TU_P_PGID && !id)
        id = __atomic_load_n(&parent.group, __ATOMIC_ACQUIRE);
    return report_child(parent, {type, type == TU_P_ALL ? 0 : int32_t(id)}, options, result_address,
                        true, usage);
}

long process_group(int operation, int32_t pid, int32_t group) {
    auto& caller = *current_task()->process;
    const bool mutation = operation == TU_SETPGID || operation == TU_SETSID;
    if (capability_mode(caller) && (mutation || (pid != 0 && pid != caller.pid)))
        return -TU_EPERM;
    if (operation == TU_SETSID)
        return create_session(caller);
    if (!pid)
        pid = caller.pid;
    auto* p = lookup(pid);
    if (!p)
        return -TU_ESRCH;
    long result;
    if (operation == TU_GETPGID)
        result = __atomic_load_n(&p->group, __ATOMIC_ACQUIRE);
    else if (operation == TU_GETSID)
        result = __atomic_load_n(&p->session, __ATOMIC_ACQUIRE);
    else if (group < 0)
        result = -TU_EINVAL;
    else
        result = change_group(caller, *p, group ? group : pid);
    put(*p);
    return result;
}

long generated_code(unsigned operation, uintptr_t address, size_t bytes) {
    auto& p = *current_task()->process;
    // Ordinary compilation is independent of credentials. Serialize opt-out
    // with exec, and profile checks with changes of effective identity.
    if (operation == TU_JIT_DISABLE || p.space->cap_generation) {
        ImageGuard guard(p);
        if (!guard)
            return -TU_EAGAIN;
        return jit_control(*p.space, operation, address, bytes, credentials(p).user.effective);
    }
    return jit_control(*p.space, operation, address, bytes, 0);
}

long capability_profile_control(x86::InterruptFrame& frame, unsigned operation, uintptr_t data) {
    auto& process = *current_task()->process;
    if (operation == TU_CAP_FORK_MONITOR || operation == TU_CAP_FORK_SESSION)
        return data ? -TU_EINVAL : create_child(frame, TU_SIGCHLD, 0, 0, 0, 0, 0, operation);
    if (operation == TU_CAP_ADMIT_SESSION || operation == TU_CAP_ADMIT_SESSION_VECTOR)
        return cap_profile::admit_remote(process, data, operation == TU_CAP_ADMIT_SESSION_VECTOR);
    if (operation == TU_CAP_RUN) {
        char name[sizeof(tunix_cap_generation::name)];
        if (auto error = string(*process.space, data, name, sizeof(name)))
            return error;
        auto* generation = cap_profile::lookup(name);
        if (!generation)
            return -TU_ENOENT;
        const auto result = execute_image(frame, 0, 0, 0, ExecSource::profile, generation);
        cap_profile::release(generation);
        return result;
    }
    ImageGuard guard(process);
    if (!guard || credentials(process).user.effective || capability_mode(process) ||
        process.no_new_privileges || service_role(process) != service_image::Role::none ||
        !cap_profile::boot_view(process))
        return -TU_EPERM;
    if (operation == TU_CAP_LINUX_APPROVE || operation == TU_CAP_LINUX_WITHDRAW) {
        if (process.domain || process.space->cap_generation || process.space->remote_session ||
            process.account_launch || process.secure_exec)
            return -TU_EPERM;
        return confinement::qualification_control(process, data,
                                                  operation == TU_CAP_LINUX_WITHDRAW);
    }
    if (operation == TU_CAP_PUBLISH)
        return cap_profile::publish(process, data);
    if (operation == TU_CAP_DISABLE || operation == TU_CAP_STATUS) {
        char name[sizeof(tunix_cap_generation::name)];
        if (auto error = string(*process.space, data, name, sizeof(name)))
            return error;
        if (operation == TU_CAP_DISABLE)
            return cap_profile::disable(name);
        auto* generation = cap_profile::lookup(name);
        const long id = generation ? long(generation->spec.generation) : 0;
        cap_profile::release(generation);
        return id;
    }
    return -TU_EINVAL;
}

long execute_image(x86::InterruptFrame& frame, uintptr_t path, uintptr_t argv, uintptr_t envp,
                   ExecSource source, cap_profile::Generation* generation) {
    if ((source == ExecSource::profile) != bool(generation))
        return -TU_EINVAL;
    const bool from_fd = source == ExecSource::descriptor;
    const bool account = source == ExecSource::account;
    auto& task = *current_task();
    auto& p = *task.process;
    ImageGuard image_guard(p);
    if (!image_guard)
        return -TU_EAGAIN;
    LaunchAttempt attempt(p, account);
    auto* launch = attempt.launch;
    if (account && !launch)
        return -TU_EPERM;
    const bool confined = capability_mode(p) || !confinement::allows(p, TU_ALLOW_PATHS);
    if (confined && !from_fd)
        return -TU_EPERM;
    // The root account writer cannot shed its role while retaining its DAC identity.
    if (service_role(p) == service_image::Role::users ||
        __atomic_load_n(&p.dying, __ATOMIC_ACQUIRE))
        return -TU_EPERM;
    const auto authority = credentials(p);
    if (generation &&
        (authority.user.effective != generation->spec.launcher_uid ||
         authority.user.real != authority.user.effective || p.no_new_privileges || confined ||
         !cap_profile::boot_view(p) || service_role(p) != service_image::Role::none ||
         __atomic_load_n(&generation->revoked, __ATOMIC_ACQUIRE)))
        return -TU_EPERM;
    const bool monitor = generation && (generation->spec.service_flags & TU_CAP_SESSION_MONITOR);
    auto* handoff = p.space->remote_session;
    if (monitor && (!handoff || handoff->entered || handoff->monitor != generation ||
                    !handoff->listener->admits(authority.user.effective)))
        return -TU_EPERM;
    char name[TU_PATH_MAX] = "fd-exec";
    vfs::Path resolved;
    Image image;
    const bool linux_exec = p.space->abi == ExecutionAbi::linux_x86_64;
    const Image* linux_loader = nullptr;
    const char* linux_name = nullptr;
    bool pinned = false;
    if (linux_exec) {
        if (from_fd || launch || generation)
            return -TU_EPERM;
        if (auto error = string(*p.space, path, name, sizeof(name)))
            return error;
        if (auto error = confinement::executable(p, name, image, linux_loader, linux_name))
            return error;
    } else if (launch) {
        if (auto error = launch->prepare_exec(p))
            return error;
        __builtin_memcpy(name, launch->path, sizeof(name));
        image = launch->image;
    } else if (from_fd) {
        vfs::File* file;
        if (auto error = vfs::get(*p.files, int32_t(path), TU_RIGHT_EXEC, file))
            return error;
        pinned = vfs::launch_executable(*file);
        const auto error = vfs::executable_image(*file, image, &authority);
        vfs::put(file);
        if (error)
            return error;
    } else {
        if (generation)
            __builtin_memcpy(name, generation->spec.entry, sizeof(name));
        else if (auto error = string(*p.space, path, name, sizeof(name)))
            return error;
        if (auto error = vfs::image(current_directory(p), name, image, &authority, false,
                                    p.filesystem->mounts, &resolved))
            return error;
    }
    const auto limit = main_stack_limit(*p.space);
    Arguments input(tunix_exec_arguments_limit(limit));
    auto& args = launch ? launch->args : input;
    if (generation) {
        if (image.metadata().nosuid)
            return -TU_EPERM;
        if (auto error = generation->check(image, true))
            return error;
        if (auto error = args.append_kernel(name))
            return error;
        const char* word = generation->arguments();
        const auto* end = word + generation->spec.argument_bytes;
        while (word < end) {
            if (auto error = args.append_kernel(word))
                return error;
            word += string_bytes(word);
        }
    } else if (!launch) {
        if (auto error = arguments(*p.space, argv, envp, args))
            return error;
    }

    if (!linux_exec && !from_fd && !generation)
        if (auto error = resolve_scripts(p, launch ? launch->target : authority, name, image, args,
                                         resolved, launch))
            return error;
    if (launch && (launch->peer.flags & TU_ACCOUNT_PTY))
        if (auto error = launch->monitor(image))
            return error;
    security::ExecIdentity identity;
    if (auto error = security::exec_identity(authority, image.metadata(),
                                             p.no_new_privileges || confined, identity))
        return error;
    if (pinned)
        identity.secure = true;
    if (launch) {
        identity.credentials = launch->target;
        identity.secure = true;
    } else if (generation) {
        identity.credentials = {};
        const auto uid = generation->spec.run_uid, gid = generation->spec.run_gid;
        identity.credentials.user = {uid, uid, uid};
        identity.credentials.group = {gid, gid, gid};
        identity.secure = true;
    }
    x86::InterruptFrame replacement;
    uintptr_t tls;
    long load_error;
    auto* space =
        load(image, replacement, tls, &identity.credentials, service_image::Role::none, &load_error,
             identity.secure, p.filesystem->mounts, limit, confined || linux_exec, generation,
             nullptr, p.space->jit_disabled, linux_loader, confinement::active(p), p.controller,
             {p.space->abi, linux_name});
    if (!space)
        return load_error;
    space->thp_disabled = unsigned(thp_control(*p.space, false));
    // Save the invocation name before reusing the path buffer. Only a
    // reachable VFS path in this namespace can establish an ELF origin.
    char observed_name[sizeof(p.observed_name)]{};
    const char* command = name;
    for (const char* at = name; *at; ++at)
        if (*at == '/')
            command = at + 1;
    unsigned observed = 0;
    for (; observed + 1 < sizeof(observed_name) && command[observed]; ++observed)
        observed_name[observed] = command[observed];
    observed_name[observed] = 0;
    const char* executable = linux_name;
    if (resolved && !identity.secure && !confined && space->interpreter_base &&
        vfs::path(resolved, name, sizeof(name), p.filesystem->mounts) > 0)
        executable = name;
    resolved.reset();
    if (auto error = initial_stack(*space, replacement, args, identity.credentials, identity.secure,
                                   limit, executable)) {
        release_space(*space);
        return error;
    }
    char observed_args[TU_PROCESS_INFO_ARGS]{};
    const auto observed_flags = observe_arguments(observed_args, args);
    Files* replacement_files = nullptr;
    // An exec must unshare CLONE_FILES before close-on-exec, otherwise it
    // would close descriptors belonging to a separate process sharing the table.
    if (launch) {
        replacement_files = launch->files;
        launch->files = nullptr;
    } else if (identity.secure || __atomic_load_n(&p.files->references, __ATOMIC_ACQUIRE) > 1) {
        auto* files = vfs::copy_files(*p.files);
        if (!files) {
            release_space(*space);
            return -TU_ENOMEM;
        }
        replacement_files = files;
    }
    if (generation) {
        space->cap_network = p.network_context;
        if (generation->spec.service_flags & TU_CAP_REMOTE_AUTH)
            space->cap_accounts = ipc::account_incarnation();
        if (generation->spec.service_flags & TU_CAP_COMPAT_VIEW)
            space->cap_compatibility = compatibility::incarnation();
        vfs::close_range(*replacement_files, 3, UINT32_MAX);
    }
    if (identity.secure) {
        // Prepare a private table and fill closed standard slots before any
        // irreversible exec step. User-controlled CLOEXEC cannot leave a hole.
        vfs::close_exec(*replacement_files);
        for (int fd = 0; fd < 3; ++fd) {
            vfs::File* existing;
            const auto found = vfs::get(*replacement_files, fd, 0, existing);
            if (!found) {
                vfs::put(existing);
                continue;
            }
            const auto opened = vfs::open(*replacement_files, p.filesystem->root, "/dev/null",
                                          fd ? TU_O_WRONLY : TU_O_RDONLY, nullptr, false, 0666,
                                          0022, false, p.filesystem->mounts);
            if (found != -TU_EBADF || opened != fd) {
                release_files(replacement_files);
                release_space(*space);
                return opened < 0 ? opened : -TU_EIO;
            }
        }
    }
    {
        LockedIrq guard(p.tasks_lock);
        for (auto* other = p.tasks; other; other = other->next)
            if (other != &task) {
                __atomic_store_n(&other->terminate, true, __ATOMIC_RELEASE);
                __atomic_store_n(&other->thread->interrupt_requested, true, __ATOMIC_RELEASE);
            }
    }
    wake_interruptible(p);
    if (!finish_sibling_retirement(task)) {
        if (replacement_files)
            release_files(replacement_files);
        release_space(*space);
        return -TU_EAGAIN;
    }
    // Disk faults and sibling retirement can sleep. Recheck at launch commit
    // so a withdrawn generation cannot admit a newly prepared identity.
    if (generation && (__atomic_load_n(&generation->revoked, __ATOMIC_ACQUIRE) ||
                       (monitor && !handoff->listener->admits(authority.user.effective)))) {
        release_files(replacement_files);
        release_space(*space);
        return -TU_EPERM;
    }
    if (launch && !launch->current(p)) {
        release_files(replacement_files);
        release_space(*space);
        return -TU_ESTALE;
    }
    discard_launch(p);
    if (launch) {
        set_directory(p, launch->cwd);
        exchange_creation_mask(p, 0022);
    }
    if (monitor) {
        p.space->remote_session = nullptr;
        space->remote_session = handoff;
        handoff->entered = true;
    }
    if (generation) {
        set_directory(p, p.filesystem->root);
        exchange_creation_mask(p, 0022);
    }
    userfs::retire_process(p);
    retire_aio(p);
    device::exec_detach(p);
    revoke_service(p); // Only committed exec drops authority; preparation failures retain it.
    service_binding::retire_process(p);
    ipc::retire_image_transports(p);
    ipc::retire_posix_queue_notifications(p);
    if (p.image_epoch == UINT64_MAX) {
        debug::panic("device", "image epoch exhausted");
    }
    retire_posix_timers(p);
    __atomic_add_fetch(&p.image_epoch, uint64_t(1), __ATOMIC_RELEASE);
    retire_callbacks(p);
    __builtin_memcpy(p.observed_name, observed_name, sizeof(observed_name));
    if (linux_exec) {
        static_assert(sizeof(observed_name) >= sizeof(task.linux_comm));
        __builtin_memcpy(task.linux_comm, observed_name, sizeof(task.linux_comm) - 1);
        task.linux_comm[sizeof(task.linux_comm) - 1] = 0;
    }
    __builtin_memcpy(p.observed_args, observed_args, sizeof(observed_args));
    p.observed_args_flags = observed_flags;
    if (replacement_files) {
        auto* old_files = p.files;
        if (p.signal_observed && old_files->event_domain) {
            service_binding::FilesChange enrollment(*old_files);
            ipc::event_set_retire(*old_files, -1);
        }
        vfs::record_exec(*old_files, *replacement_files, {p.incarnation, p.pid}, identity.secure);
        p.files = replacement_files;
        release_files(old_files);
    }
    auto* old = p.space;
    retire_priority_mutexes(task);
    robust_retire(task, *old);
    if (task.clear_tid) {
        if (store_word(*old, task.clear_tid, 0))
            futex_wake_address(*old, task.clear_tid);
    }
    // Publish the root and shadow owner as one nonpreemptible transition.
    // Scheduling between p.space publication and CR3 replacement would pair
    // the new active-space mask with a saved old root/SSP.
    x86::disable_interrupts();
    {
        LockedIrq guard(p.authority_lock);
        p.credentials = identity.credentials;
        if (launch)
            p.capabilities = 0;
        p.secure_exec = identity.secure;
    }
    p.space = space;
    p.descriptor.root = space->root;
    task.thread->machine.cr3 = space->root;
    replace_current(*space);
    const auto old_shadow = task.shadow_base;
    task.shadow_base = space->initial_shadow;
    x86::wrmsr(0x6a7, task.shadow_base + 4096 + shadow_stack_bytes);
    x86::wrmsr(0xc0000100, tls);
    x86::wrmsr(0xc0000102, 0);
    x86::xstate::initialize_image(task.thread->machine.image);
    x86_xstate_restore(task.thread->machine.image); // Exec starts with the default FP environment.
    x86::enable_interrupts();
    // CLONE_VM peers can outlive exec in the old space. Retire this task's
    // reservation there before releasing its excess resident-byte charge.
    if (!release_shadow_stack(*old, old_shadow))
        debug::panic("exec", "old shadow reservation");
    if (task.shadow_charge.bytes() != shadow_initial_bytes &&
        !task.admission.resize_backing(task.shadow_charge, shadow_initial_bytes))
        debug::panic("exec", "shadow backing accounting");
    release_owned_space(*old);
    task.clear_tid = 0;
    task.cancel_entry = 0;
    __atomic_store_n(&task.cancellation, 0u, __ATOMIC_RELEASE);
    release_signal_frames(task);
    task.alternate_stack = 0;
    task.alternate_stack_size = 0;
    rekey_task(task); // Atomically retire the old directed-signal identity.
    {
        ActionGuard guard(p.actions->lock);
        LockedIrq publication(p.actions->publication);
        for (auto& action : p.actions->entries)
            if (action.handler > 1)
                action = {};
    }
    vfs::close_exec(*p.files);
    mark_executed(p);
    if (__atomic_exchange_n(&p.waiting_exec, false, __ATOMIC_RELEASE))
        p.events.wake_all();
    frame = replacement;
    return 0;
}

bool prepare_service_devices(uint64_t epoch, size_t records,
                             service_instance::DeviceCounts counts) {
    return service_ledger.prepare_devices(epoch, records, counts);
}

bool service_device_charge(Process& p, uint64_t policy, service_instance::DeviceIdentity device,
                           const device::DeviceLimits& limits, DeviceCharge& charge,
                           bool reserve_device_only) {
    if (!p.service.held()) {
        return false;
    }
    LockedIrq guard(service_lock);
    const auto image = __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE);
    const auto role = service_ledger.role(p.service, p.incarnation, image);
    const auto* profile = service_policy::lookup(role);
    if (__atomic_load_n(&p.dying, __ATOMIC_ACQUIRE) || !profile ||
        !service_policy::eligible_device(*profile, policy, limits))
        return false;
    const auto budget =
        reserve_device_only
            ? service_policy::Budget{.device_grants = 1}
            : service_policy::Budget{1, limits.dma_bytes, limits.dma_objects, limits.irq_routes, 0};
    if (budget.dma_bytes &&
        !charge.backing.acquire(p.controller, budget.dma_bytes, workload::wired))
        return false;
    if (service_ledger.charge_device(p.service, p.incarnation, image, device, budget,
                                     charge.service))
        return true;
    charge.backing.retire();
    return false;
}

service_instance::DeviceIdentity service_device_identity(Process& p) {
    LockedIrq guard(service_lock);
    return service_ledger.device(p.service);
}

bool service_display_charge(Process& p, uint64_t bytes, DeviceCharge& charge) {
    LockedIrq guard(service_lock);
    const auto image = __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE);
    if (service_ledger.role(p.service, p.incarnation, image) != service_image::Role::gpu_driver ||
        !charge.backing.acquire(p.controller, bytes, workload::wired))
        return false;
    if (service_ledger.charge(p.service, p.incarnation, image, {.dma_bytes = bytes},
                              charge.service))
        return true;
    charge.backing.retire();
    return false;
}

bool service_display_resize(Process& p, DeviceCharge& charge, uint64_t bytes) {
    LockedIrq guard(service_lock);
    const auto image = __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE);
    if (service_ledger.role(p.service, p.incarnation, image) != service_image::Role::gpu_driver)
        return false;
    const auto old = charge.backing.bytes();
    // Reserve the delta before increasing either published budget. A shrink
    // must remain charged until the provider's authority check succeeds.
    if (bytes > old && !charge.backing.resize(bytes))
        return false;
    const bool accepted =
        service_ledger.resize_dma(p.service, p.incarnation, image, charge.service, bytes);
    const auto target = accepted ? bytes : old;
    if (target < charge.backing.bytes() && !charge.backing.resize(target))
        debug::panic("service", "device charge shrink failed");
    return accepted;
}

bool may_administer_machine(Process& p) {
    LockedIrq guard(p.authority_lock);
    if (p.capability_mode || confinement::active(p) || p.credentials.user.effective != 0)
        return false;
    const auto role = service_role(p);
    return !__atomic_load_n(&p.dying, __ATOMIC_ACQUIRE) &&
           (role == service_image::Role::none || role == service_image::Role::init);
}

service_image::Role active_service_role(Process& p) {
    return service_role(p);
}

void service_release_charge(DeviceCharge& charge) {
    LockedIrq guard(service_lock);
    if (!service_ledger.release(charge.service))
        debug::panic("service", "resource charge ownership lost");
    charge.backing.retire();
}

// All outputs remain unpublished until the caller's final descriptor commit.
long service_startup_files(Process& parent, Process& child, uintptr_t output,
                           vfs::File* replacement, int scope_descriptor, const int32_t* scopes,
                           unsigned scope_count, int user_scope) {
    constexpr unsigned startup_descriptors = 3;
    const unsigned delegates = scope_count + (user_scope >= 0);
    vfs::Descriptor inline_files[startup_descriptors + 2]{};
    OwnedArray<vfs::Descriptor> overflow;
    const auto child_count = startup_descriptors + delegates;
    if (child_count > sizeof(inline_files) / sizeof(*inline_files) &&
        !overflow.allocate(child_count))
        return -TU_ENOMEM;
    auto* child_files = overflow.data ? overflow.data : inline_files;

    struct Files {
        vfs::File *publication = nullptr, *connection = nullptr;
        vfs::File* stop[2]{};
        vfs::File* ready[2]{};
        vfs::Descriptor* delegated;
        unsigned count;

        ~Files() {
            vfs::put(publication);
            vfs::put(connection);
            for (auto* file : stop)
                vfs::put(file);
            for (unsigned i = 0; i < count; ++i)
                vfs::put(delegated[i].file);
        }
    } files{.delegated = child_files + startup_descriptors, .count = delegates};

    long error = ipc::create_service_scope(child, files.publication, files.connection);
    if (!error)
        error = ipc::create_transport(0, ipc::TransportKind::pipe, files.stop);
    if (!error)
        error = ipc::create_transport(0, ipc::TransportKind::pipe, files.ready);
    const auto& catalog = pci::platform_catalog();
    OwnedArray<uint64_t> seen;
    service_instance::DeviceIdentity first{};
    if (!error && scope_count > 2 && !seen.allocate(catalog.count / 64 + (catalog.count % 64 != 0)))
        return -TU_ENOMEM;
    for (unsigned i = 0; !error && i < delegates; ++i) {
        auto& entry = files.delegated[i];
        entry.rights = TU_RIGHT_LOOKUP | TU_RIGHT_STAT;
        entry.close_on_exec = true;
        if (user_scope >= 0) {
            error = ipc::create_user_delegation(child, user_scope, entry.file);
            continue;
        }
        service_instance::DeviceIdentity identity;
        error = ipc::create_nic_delegation(child, scopes[i], entry.file, identity);
        if (error)
            break;
        if (identity.epoch != catalog.epoch || !identity.record || identity.record > catalog.count)
            return -TU_EINVAL;
        if (seen.size) {
            const size_t index = identity.record - 1;
            auto& word = seen[index / 64];
            const uint64_t bit = uint64_t(1) << (index % 64);
            if (word & bit)
                return -TU_EINVAL;
            word |= bit;
        } else {
            if (identity == first)
                return -TU_EINVAL;
            first = identity;
        }
    }
    if (error)
        return error;
    vfs::Reservation child_slots, parent_slots;
    error = vfs::reserve_descriptors(*child.files, child_count, child_slots);
    if (!error)
        error = vfs::reserve_descriptors(*parent.files, replacement ? 2 : 3, parent_slots);
    if (error) {
        vfs::cancel_descriptors(*child.files, child_slots);
        return error;
    }
    child_files[0] = {files.publication, TU_RIGHT_WRITE | TU_RIGHT_STAT, true};
    child_files[1] = {files.stop[0], TU_RIGHT_READ | TU_RIGHT_POLL | TU_RIGHT_STAT, true};
    child_files[2] = {files.ready[1], TU_RIGHT_WRITE | TU_RIGHT_POLL | TU_RIGHT_STAT, true};
    const vfs::Descriptor parent_files[]{
        {files.connection, TU_RIGHT_LOOKUP | TU_RIGHT_STAT, true},
        {files.stop[1], TU_RIGHT_WRITE | TU_RIGHT_POLL | TU_RIGHT_STAT, true},
        {files.ready[0], TU_RIGHT_READ | TU_RIGHT_POLL | TU_RIGHT_STAT, true}};
    const tunix_service_launch result{child.pid,
                                      replacement ? scope_descriptor : parent_slots.slots()[0],
                                      parent_slots.slots()[replacement ? 0 : 1],
                                      parent_slots.slots()[replacement ? 1 : 2],
                                      child.credentials.user.effective,
                                      0,
                                      child.incarnation};
    bool layout_valid = true;
    for (unsigned i = 0; i < child_count; ++i)
        layout_valid &= child_slots.slots()[i] == int(i + 3);
    if (!layout_valid) {
        error = -TU_EINVAL;
    } else if (!copy_to(*parent.space, output, &result, sizeof(result))) {
        error = -TU_EFAULT;
    } else if (__atomic_load_n(&parent.dying, __ATOMIC_ACQUIRE) ||
               !vfs::commit_descriptors(*child.files, child_slots, child_files) ||
               !vfs::commit_descriptors(*parent.files, parent_slots,
                                        parent_files + (replacement ? 1 : 0))) {
        error = -TU_EAGAIN;
    }
    if (!error && replacement) {
        ipc::replace_service_scope(*replacement, *files.connection);
    }
    vfs::cancel_descriptors(*child.files, child_slots);
    vfs::cancel_descriptors(*parent.files, parent_slots);
    return error;
}

long service_control(uint64_t operation, uint64_t target, uintptr_t output, uint64_t scope) {
    using service_image::Role;
    if (operation == TU_SERVICE_CAPTURE) {
        if (target >= vfs::max_descriptors || scope > 1)
            return -TU_EINVAL;
        auto& caller = *current_task()->process;
        ImageGuard image(caller);
        if (!image)
            return -TU_EAGAIN;
        return ipc::capture_control(caller, int(target), output, scope != 0);
    }
    if (operation == TU_SERVICE_SEAT_GUARD) {
        if (scope || target > TU_GUARD_RELEASE)
            return -TU_EINVAL;
        auto& caller = *current_task()->process;
        ImageGuard image(caller);
        if (!image)
            return -TU_EAGAIN;
        if (capability_mode(caller))
            return -TU_EPERM;
        return usb::seat::guard_control(caller, unsigned(target), output);
    }
    if (operation == TU_SERVICE_SEAT_OFFER || operation == TU_SERVICE_SEAT_REDEEM ||
        operation == TU_SERVICE_SEAT_RELEASE) {
        if (scope ||
            (operation == TU_SERVICE_SEAT_OFFER ? target != 0 : target >= vfs::max_descriptors))
            return -TU_EINVAL;
        auto& caller = *current_task()->process;
        ImageGuard image(caller);
        if (!image)
            return -TU_EAGAIN;
        if (operation == TU_SERVICE_SEAT_OFFER) {
            SeatEpoch generation;
            if (caller.image_epoch == 1 || service_role(caller) != Role::none ||
                !seat_login_generation(caller, generation))
                return -TU_EPERM;
            if (!caller.seat_offer) {
                caller.seat_offer = object<SeatOffer>();
                if (!caller.seat_offer)
                    return -TU_ENOMEM;
            }
            auto offer = *caller.seat_offer;
            if (!offer.issue(caller.image_epoch, generation))
                return -TU_EOVERFLOW;
            tunix_seat_offer wire{caller.incarnation, offer.serial, caller.pid, 0};
            if (!copy_to(*caller.space, output, &wire, sizeof(wire)))
                return -TU_EFAULT;
            *caller.seat_offer = offer;
            return 0;
        }
        if (service_role(caller) != Role::display_policy || capability_mode(caller))
            return -TU_EPERM;
        tunix_seat_offer wire{};
        if (!copy_from(*caller.space, &wire, output, sizeof(wire)))
            return -TU_EFAULT;
        if (wire.reserved || !wire.serial || wire.pid <= 0 || wire.pid == caller.pid)
            return -TU_EINVAL;
        tunix_login_peer peer{};

        struct ChannelPin {
            vfs::File* file;

            ~ChannelPin() {
                vfs::put(file);
            }
        } channel{local_socket::pin_login_connection(int(target), peer)};

        if (!channel.file || peer.process != wire.process || peer.pid != wire.pid ||
            !peer.login.identity)
            return -TU_EPERM;
        if (operation == TU_SERVICE_SEAT_RELEASE)
            usb::seat::end_login(caller, *channel.file);
        auto* recipient = lookup(wire.pid);
        if (!recipient)
            return -TU_ESRCH;
        long result = -TU_ESTALE;
        if (recipient->incarnation == wire.process) {
            ImageGuard selected(*recipient);
            SeatEpoch generation;
            if (!selected)
                result = -TU_EAGAIN;
            else if (!recipient->seat_offer)
                result = -TU_ESTALE;
            else if (operation == TU_SERVICE_SEAT_RELEASE) {
                auto& offer = *recipient->seat_offer;
                if (offer.serial == wire.serial && offer.supervisor == caller.incarnation) {
                    offer.supervisor = offer.admitted_image = 0;
                    result = 0;
                }
            } else if (seat_login_generation(*recipient, generation)) {
                auto offer = *recipient->seat_offer;
                if (offer.redeem(recipient->image_epoch, generation, wire.serial,
                                 caller.incarnation)) {
                    result = usb::seat::watch_login(caller, *recipient, *channel.file);
                    if (!result)
                        *recipient->seat_offer = offer;
                }
            }
        }
        put(*recipient);
        return result;
    }
    if (operation == TU_SERVICE_DEVICE_COUNT) {
        if (scope || output || target > UINT32_MAX)
            return -TU_EINVAL;
        auto& caller = *current_task()->process;
        ImageGuard image(caller);
        if (!image)
            return -TU_EAGAIN;
        const auto* profile = service_policy::lookup(service_role(caller));
        const auto* requested = service_policy::lookup(Role(target));
        if (!profile || !requested || !requested->device_count ||
            !service_policy::may_launch(*profile, requested->role) || capability_mode(caller))
            return -TU_EPERM;
        return device::service_device_count(*requested);
    }
    if (operation == TU_SERVICE_DELEGATE_NIC) {
        if (scope || target)
            return -TU_EINVAL;
        auto& process = *current_task()->process;
        ImageGuard image(process);
        return image ? ipc::network_delegate(output) : -TU_EAGAIN;
    }
    if (operation == TU_SERVICE_PARK_DISPLAY_TERMINAL) {
        if (scope || output || target)
            return -TU_EINVAL;
        auto& caller = *current_task()->process;
        const auto role = service_role(caller);
        if ((role != Role::init && role != Role::display_policy) || capability_mode(caller))
            return -TU_EPERM;
        ImageGuard image(caller);
        return image ? terminal::service::park_display() : -TU_EAGAIN;
    }
    if (operation == TU_SERVICE_REBIND_DISPLAY_TERMINAL) {
        if (scope >= vfs::max_descriptors || output || target != TU_ROLE_TERMINAL)
            return -TU_EINVAL;
        auto& caller = *current_task()->process;
        const auto role = service_role(caller);
        if ((role != Role::init && role != Role::display_policy) || capability_mode(caller))
            return -TU_EPERM;
        ImageGuard image(caller);
        if (!image)
            return -TU_EAGAIN;
        ipc::withdraw_stale_seat_transports();
        return terminal::service::rebind_display(int(scope));
    }
    if (operation == TU_SERVICE_DELEGATE_DISPLAY || operation == TU_SERVICE_SEAT_CONTROL) {
        const bool seat_control = operation == TU_SERVICE_SEAT_CONTROL;
        if (target > INT32_MAX || scope >= vfs::max_descriptors || output ||
            (!seat_control && !target))
            return -TU_EINVAL;
        auto& caller = *current_task()->process;
        ImageGuard image(caller);
        if (!image)
            return -TU_EAGAIN;
        const auto role = service_role(caller);
        if ((role != Role::init && role != Role::display_policy) || capability_mode(caller) ||
            target == unsigned(caller.pid))
            return -TU_EPERM;
        if (seat_control && !target && (scope == TU_SEAT_PAUSE || scope == TU_SEAT_TEXT))
            return usb::seat::set_idle(caller, scope == TU_SEAT_TEXT);
        if (seat_control &&
            (!target || (scope != TU_SEAT_PREPARE && scope != TU_SEAT_PREPARE_BOOT_VT &&
                         scope != TU_SEAT_PREPARE_UNLOCK && scope != TU_SEAT_ACTIVATE)))
            return -TU_EINVAL;

        struct Pin {
            Process* process;

            ~Pin() {
                if (process)
                    put(*process);
            }
        } child{lookup(int32_t(target))};

        if (!child.process)
            return -TU_ESRCH;
        auto& recipient = *child.process;
        Pin parent{lookup_parent(recipient)};
        ImageGuard child_image(recipient);
        if (!child_image)
            return -TU_EAGAIN;
        if (confinement::active(recipient))
            return -TU_EPERM;
        if (__atomic_load_n(&recipient.dying, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&recipient.files->process_owners, __ATOMIC_ACQUIRE) != 1 ||
            __atomic_load_n(&recipient.space->process_owners, __ATOMIC_ACQUIRE) != 1)
            return -TU_EBUSY;
        if (parent.process != &caller) {
            SeatEpoch generation;
            if (!recipient.seat_offer)
                return -TU_EPERM;
            const auto& offer = *recipient.seat_offer;
            if (role != Role::display_policy || offer.supervisor != caller.incarnation ||
                offer.admitted_image != recipient.image_epoch ||
                !seat_login_generation(recipient, generation) ||
                generation != offer.terminal_generation)
                return -TU_EPERM;
        }
        if (seat_control) {
            if (active_service_role(recipient) != Role::none)
                return -TU_EPERM;
            if (scope == TU_SEAT_ACTIVATE)
                return usb::seat::activate(caller, recipient);
            const bool prelogin = scope == TU_SEAT_PREPARE_BOOT_VT;
            const bool unlocking = scope == TU_SEAT_PREPARE_UNLOCK;
            if ((prelogin || unlocking) &&
                (parent.process != &caller || role != Role::display_policy))
                return -TU_EPERM;
            return usb::seat::prepare(caller, recipient, parent.process != &caller, prelogin,
                                      unlocking);
        }
        vfs::File* file = nullptr;
        if (auto error = ipc::create_compositor_delegation(recipient, int(scope), file))
            return error;
        const auto descriptor =
            vfs::install_reference(*recipient.files, *file, true, TU_RIGHT_LOOKUP | TU_RIGHT_STAT);
        vfs::put(file);
        return descriptor;
    }
    if (operation == TU_SERVICE_DISPLAY_ATTACH) {
        if (scope || target)
            return -TU_EINVAL;
        auto& process = *current_task()->process;
        ImageGuard image(process);
        return image ? device::display_surface::attach(process, output) : -TU_EAGAIN;
    }
    if (operation == TU_SERVICE_NIC_QUEUE) {
        if (scope || target > UINT32_MAX)
            return -TU_EINVAL;
        auto& process = *current_task()->process;
        ImageGuard image(process);
        return image ? ipc::nic_queue_control(unsigned(target), output) : -TU_EAGAIN;
    }
    if (operation == TU_SERVICE_NETWORK_SOCKET) {
        // Validate before narrowing: oversized context commands must not bypass
        // the image gate used to serialize selection against task creation.
        if (target > unsigned(::network::socket::Control::take_work_batch))
            return -TU_EINVAL;
        auto& process = *current_task()->process;
        if (target == 0 || target == 4 ||
            target == unsigned(::network::socket::Control::management_open)) {
            ImageGuard image(process);
            return image ? network_socket::control(unsigned(target), output, scope) : -TU_EAGAIN;
        }
        return network_socket::control(unsigned(target), output, scope);
    }
    if (operation == TU_SERVICE_STREAM) {
        if (target > TU_STREAM_WAKE)
            return -TU_EINVAL;
        if (target == TU_STREAM_BIND || target == TU_STREAM_OPEN) {
            auto& process = *current_task()->process;
            ImageGuard image(process);
            return image ? stream_service::control(unsigned(target), output, scope) : -TU_EAGAIN;
        }
        return stream_service::control(unsigned(target), output, scope);
    }
    if (operation == TU_SERVICE_BINDING) {
        if (target > (scope ? TU_BINDING_POLL_READ : TU_BINDING_TRANSMIT_WINDOW))
            return -TU_EINVAL;
        if (scope)
            return service_binding::notify(unsigned(target), scope, output);
        if (target == TU_BINDING_ENROLL || target == TU_BINDING_RELEASE ||
            target >= TU_BINDING_RECEIVE_WINDOW) {
            auto& process = *current_task()->process;
            ImageGuard image(process);
            return image ? service_binding::control(unsigned(target), output) : -TU_EAGAIN;
        }
        return service_binding::control(unsigned(target), output);
    }
    if (operation == TU_SERVICE_INPUT) {
        if (scope || target > UINT32_MAX)
            return -TU_EINVAL;
        auto& process = *current_task()->process;
        ImageGuard image(process);
        return image ? usb::service::control(unsigned(target), output) : -TU_EAGAIN;
    }
    if (operation == TU_SERVICE_TERMINAL) {
        if (scope)
            return -TU_EINVAL;
        if (target == TU_TERMINAL_ENROLL) {
            auto& process = *current_task()->process;
            ImageGuard image(process);
            return image ? terminal::direct::control(unsigned(target), output) : -TU_EAGAIN;
        }
        if (target == TU_TERMINAL_KICK || target == TU_TERMINAL_WAIT || target == TU_TERMINAL_WAKE)
            return terminal::direct::control(unsigned(target), output);
        return terminal::service::control(target, output);
    }
    auto& parent = *current_task()->process;
    const bool display_terminal = operation == TU_SERVICE_START_DISPLAY_TERMINAL;
    const bool display_candidates = operation == TU_SERVICE_START_DISPLAY_CANDIDATES;
    const bool display_policy = operation == TU_SERVICE_START_DISPLAY_POLICY || display_candidates;
    if (display_terminal && (target != TU_ROLE_TERMINAL || scope >= vfs::max_descriptors))
        return -TU_EINVAL;
    if (display_policy && (target != TU_ROLE_DISPLAY_POLICY ||
                           (!display_candidates && scope >= vfs::max_descriptors)))
        return -TU_EINVAL;
    const bool storage_start = operation == TU_SERVICE_START_STORAGE;
    tunix_storage_launch storage{};
    if (storage_start) {
        if (!copy_from(*parent.space, &storage, scope, sizeof(storage)))
            return -TU_EFAULT;
        if (target != TU_ROLE_STORAGE || storage.version != TUNIX_STORAGE_SERVICE_VERSION ||
            storage.size != sizeof(storage) || storage.user_scope < 0 ||
            storage.user_scope >= int(vfs::max_descriptors) || storage.replacement_scope < -1 ||
            storage.replacement_scope >= int(vfs::max_descriptors))
            return -TU_EINVAL;
    }
    const bool restart = operation == TU_SERVICE_RESTART_DEVICE ||
                         operation == TU_SERVICE_RESTART_PROVIDER ||
                         (storage_start && storage.replacement_scope >= 0);
    const bool network_start = operation == TU_SERVICE_START_NETWORK;
    const bool provider = storage_start || network_start ||
                          operation == TU_SERVICE_START_PROVIDER ||
                          operation == TU_SERVICE_RESTART_PROVIDER;
    const int restart_scope = storage_start ? storage.replacement_scope : int(scope);
    const bool indexed = operation == TU_SERVICE_START_DEVICE_AT;
    // Device eligibility comes from the compiled profile below. Indexed
    // discovery must work for every role with a reviewed hardware policy.
    if (indexed && scope >= UINT32_MAX)
        return -TU_EINVAL;
    const bool hardware =
        indexed || operation == TU_SERVICE_START_DEVICE || operation == TU_SERVICE_RESTART_DEVICE;
    const bool endpoint = hardware || provider;
    if ((!indexed && !restart && !network_start && !storage_start && !display_terminal &&
         !display_policy && scope) ||
        (restart && (restart_scope < 0 || unsigned(restart_scope) >= vfs::max_descriptors))) {
        return -TU_EINVAL;
    }
    if (operation == TU_SERVICE_QUERY) {
        return target < vfs::max_descriptors ? ipc::service_query(int(target), output) : -TU_EBADF;
    }
    if (!endpoint && !display_candidates && output) {
        return -TU_EINVAL;
    }
    if (operation == TU_SERVICE_SELF) {
        return target ? -TU_EINVAL : long(service_role(parent));
    }
    if ((operation != TU_SERVICE_START && !display_terminal && !display_policy && !endpoint) ||
        target > UINT32_MAX || (endpoint && !valid_range(output, sizeof(tunix_service_launch)))) {
        return -TU_EINVAL;
    }
    ImageGuard image_guard(parent);
    if (!image_guard) {
        return -TU_EAGAIN;
    }
    const auto* profile = service_policy::lookup(service_role(parent));
    const auto role = Role(target);
    // Capability mode permits replacing one already-delegated software
    // provider, never acquiring a new directory. prepare_service_restart()
    // below checks the original supervisor image, role and owner retirement.
    const bool replace_transport = operation == TU_SERVICE_RESTART_PROVIDER &&
                                   role == Role::dns_https && profile &&
                                   profile->role == Role::network;
    if (!profile || !service_policy::may_launch(*profile, role) ||
        (capability_mode(parent) && !replace_transport)) {
        return -TU_EPERM;
    }
    // Both start entries use a compiled image, fresh credentials and fixed
    // startup arguments. Hardware selection remains inside the kernel.
    const auto* entry = service_policy::launch(role);
    if (!entry || (hardware && !service_policy::lookup(role)->device_count) ||
        (network_start && role != Role::network) || (storage_start && role != Role::storage) ||
        (provider && !network_start && !storage_start && role != Role::compatibility &&
         role != Role::stream && role != Role::users && role != Role::device_policy &&
         role != Role::audio && role != Role::usb_audio_driver && role != Role::dns_https) ||
        ((role == Role::audio || role == Role::usb_audio_driver || role == Role::dns_https) &&
         !provider) ||
        ((role == Role::gpu_driver || role == Role::audio_driver) && !hardware) ||
        (role == Role::users && !provider) || (role == Role::storage && !storage_start) ||
        (role == Role::device_policy && !provider) ||
        (role == Role::display_policy && !display_policy)) {
        return -TU_EPERM;
    }

    OwnedArray<int32_t> display_inputs;
    if (display_candidates) {
        // The fresh child retains stdout and stderr. Each candidate consumes a
        // descriptor and is authenticated separately during installation.
        if (!output || !scope)
            return -TU_EINVAL;
        if (output > TU_OPEN_MAX - 2)
            return -TU_EMFILE;
        if (!display_inputs.allocate(output))
            return -TU_ENOMEM;
        if (!copy_from(*parent.space, display_inputs.data, scope, output * sizeof(int32_t)))
            return -TU_EFAULT;
    }
    tunix_network_launch network{};
    OwnedArray<int32_t> network_vector;
    const int32_t* network_scopes = network.scopes;
    if (network_start) {
        if (!copy_from(*parent.space, &network, scope, sizeof(network)))
            return -TU_EFAULT;
        if (network.size != sizeof(network) || network.flags || network.reserved)
            return -TU_EINVAL;
        if (network.version == TUNIX_NETWORK_LAUNCH_VERSION) {
            if (network.count > 2 ||
                (network.count ? network.scopes[0] < 0 : network.scopes[0] != -1) ||
                (network.count < 2 ? network.scopes[1] != -1 : network.scopes[1] < 0))
                return -TU_EINVAL;
        } else if (network.version == TUNIX_NETWORK_LAUNCH_VECTOR_VERSION) {
            uint64_t vector;
            __builtin_memcpy(&vector, network.scopes, sizeof(vector));
            if (bool(vector) != bool(network.count))
                return -TU_EINVAL;
            // The new service starts with the default descriptor limit and
            // reserves FDs 0 through 5 before its delegated capabilities.
            if (network.count > TU_OPEN_MAX - 6)
                return -TU_EMFILE;
            if (network.count && !network_vector.allocate(network.count))
                return -TU_ENOMEM;
            if (network.count && !copy_from(*parent.space, network_vector.data, vector,
                                            network.count * sizeof(int32_t)))
                return -TU_EFAULT;
            for (const auto fd : network_vector)
                if (fd < 0 || unsigned(fd) >= vfs::max_descriptors)
                    return -TU_EBADF;
            network_scopes = network_vector.data;
        } else {
            return -TU_EINVAL;
        }
    }

    struct Replacement {
        vfs::File* file = nullptr;

        ~Replacement() {
            vfs::put(file);
        }
    } replacement;

    service_instance::DeviceIdentity restart_device{};
    if (restart) {
        const auto error = ipc::prepare_service_restart(restart_scope, uint32_t(role),
                                                        replacement.file, restart_device);
        if (error) {
            return error;
        }
    }
    if (restart && (hardware ? !restart_device.valid() : !restart_device.empty()))
        return -TU_EPERM;
    const uint8_t* data;
    size_t bytes;
    auto selected = *entry;
    // Resolve the exact controller before policy and image selection. The grant
    // must recheck that same record, even for single-backend driver roles.
    if (hardware) {
        if (auto error = device::select_driver(*service_policy::lookup(role), restart_device,
                                               selected, indexed ? unsigned(scope + 1) : 0))
            return error;
    }
    const auto policy = selected.device_policy;
    disk_driver::Candidate candidate;
    if (hardware) {
        const auto* ceiling = service_policy::lookup(role);
        const device::DevicePolicy* device = nullptr;
        for (size_t i = 0; i < ceiling->device_count; ++i)
            if (ceiling->devices[i].policy->id == policy)
                device = ceiling->devices[i].policy;
        if (!device)
            return -TU_ENODEV;
        auto vendor = device->vendor;
        auto product = device->device;
        if (restart_device.valid()) {
            const auto& inventory = pci::platform_inventory();
            if (restart_device.record > inventory.count)
                return -TU_ENODEV;
            const auto& function = inventory.functions[restart_device.record - 1];
            vendor = function.vendor;
            product = function.device_id;
        }
        if (auto error =
                candidate.select(parent.filesystem->root, parent.filesystem->mounts, *device,
                                 selected, vendor, product, restart_device.record)) {
            if (error != -TU_ECANCELED)
                KLOG(error, "driver", "disk admission refused policy=%u errno=%u", policy,
                     uint64_t(-error));
            return error;
        }
        if (!service_policy::valid_launch(*ceiling, selected))
            return -TU_EPERM;
        entry = &selected;
    }
    if (role == Role::usb_audio_driver) {
        if (auto error = candidate.select_usb_audio(parent.filesystem->root,
                                                    parent.filesystem->mounts, selected))
            return error;
        if (!service_policy::valid_launch(*service_policy::lookup(role), selected))
            return -TU_EPERM;
        entry = &selected;
    }
    // An endorsed disk image carries its own authenticated backing. Consult
    // the recovery catalog only when selection explicitly falls back to it.
    Image embedded;
    if (!candidate.image().size()) {
        if (!service_image::backing(role, data, bytes, policy))
            return -TU_ENOEXEC;
        embedded = Image{data, data + bytes};
    }
    task_resource::Error creation_error;
    auto* child = prepare_process(&parent, 0, &creation_error, entry);
    if (!child) {
        return creation_error == task_resource::Error::memory ? -TU_ENOMEM : -TU_EAGAIN;
    }
    // The transport has exactly one possible TCP provider, its signed parent.
    // Never inherit an ambient login network or retarget an existing channel.
    if (role == Role::dns_https)
        child->network_context = parent.incarnation;
    bool reserved;
    {
        LockedIrq guard(service_lock);
        reserved =
            service_ledger.reserve(child->service, role, child->incarnation, child->image_epoch);
    }
    if (!reserved) {
        remove_process(*child);
        return -TU_EAGAIN;
    }
    Arguments args;
    char digits[21]{};
    char* number = digits + sizeof(digits) - 1;
    auto value = child->incarnation;
    if (endpoint) {
        do {
            *--number = char('0' + value % 10);
            value /= 10;
        } while (value);
    }
    const char* words[]{entry->executable,
                        endpoint             ? entry->device_entry
                        : display_terminal   ? "--service-display"
                        : display_candidates ? "--display-candidates"
                                             : entry->bootstrap,
                        endpoint ? number : nullptr};
    for (auto* word : words) {
        if (word) {
            if (auto error = args.append_kernel(word)) {
                remove_process(*child);
                return error;
            }
        }
    }
    x86::InterruptFrame frame;
    uintptr_t tls;
    child->space = load(candidate.image().size() ? candidate.image() : embedded, frame, tls,
                        &child->credentials, role, nullptr, false, nullptr,
                        child->resource_limits.stack.current, false, nullptr, &candidate);
    if (child->space && candidate.image().size())
        KLOG(info, "driver", "authenticated disk image %s policy=%u", entry->executable, policy);
    const bool loaded =
        child->space && !initial_stack(*child->space, frame, args, child->credentials);
    child->observed_args_flags = observe_arguments(child->observed_args, args);
    if (!loaded) {
        remove_process(*child);
        return -TU_ENOEXEC;
    }
    child->descriptor.root = child->space->root;
    process::set_address_space(*child->kernel_owner, child->descriptor);
    auto* task = prepare_task(*child, frame, nullptr, false, &creation_error);
    if (!task) {
        remove_process(*child);
        return creation_error == task_resource::Error::memory ? -TU_ENOMEM : -TU_EAGAIN;
    }
    bool activated;
    {
        LockedIrq guard(service_lock);
        activated = !__atomic_load_n(&parent.dying, __ATOMIC_ACQUIRE) &&
                    !__atomic_load_n(&child->dying, __ATOMIC_ACQUIRE) &&
                    service_ledger.activate(child->service, child->incarnation, child->image_epoch);
    }
    if (!activated) {
        discard_task(*task);
        remove_process(*child);
        return -TU_EAGAIN;
    }
    if (display_terminal || display_policy) {
        const int single = int(scope);
        const auto* inputs = display_candidates ? display_inputs.data : &single;
        const size_t count = display_candidates ? display_inputs.size : 1;
        long error = 0;
        unsigned installed = 0;
        for (size_t i = 0; i < count; ++i) {
            vfs::File* delegation = nullptr;
            error = display_terminal
                        ? ipc::create_gpu_delegation(*child, inputs[i], delegation)
                        : ipc::create_display_policy_delegation(*child, inputs[i], delegation);
            if (error == -TU_ECONNREFUSED && display_candidates && i) {
                error = 0; // A retired incarnation cannot hide another live GPU.
                continue;
            }
            if (error)
                break;
            const long fd = vfs::install_reference(*child->files, *delegation, true,
                                                   TU_RIGHT_LOOKUP | TU_RIGHT_STAT);
            vfs::put(delegation);
            const unsigned expected = installed ? installed + 2 : 0;
            if (fd != long(expected)) {
                error = fd < 0 ? fd : -TU_EIO;
                break;
            }
            ++installed;
        }
        if (!error && !installed)
            error = -TU_ENODEV;
        if (error) {
            revoke_service(*child);
            discard_task(*task);
            remove_process(*child);
            return error;
        }
    }
    if (endpoint) {
        auto error = hardware ? device::service_grant(*child, *service_policy::lookup(role),
                                                      restart_device, entry->executable)
                              : 0;
        if (provider) {
            // Device launches occupy slot zero with their operating handle.
            // Software providers receive an inert stdin so the common private
            // publication/stop/ready layout remains 3/4/5.
            const auto fd =
                vfs::open(*child->files, child->filesystem->root, "/dev/null", TU_O_RDONLY,
                          &child->credentials, false, 0, 0, false, child->filesystem->mounts);
            error = fd < 0 ? fd : fd == 0 ? 0 : -TU_EIO;
            if (!error)
                error = vfs::rights_limit(*child->files, 0, TU_RIGHT_READ | TU_RIGHT_STAT);
        }
        if (!error) {
            error = service_startup_files(parent, *child, output, replacement.file,
                                          storage_start   ? restart_scope
                                          : network_start ? 0
                                                          : int(scope),
                                          network_scopes, network.count,
                                          storage_start ? storage.user_scope : -1);
        }
        if (error) {
            KLOG(warning, "service-launch", "controlled role=%u device/startup errno=%u",
                 uint64_t(role), uint64_t(-error));
            revoke_service(*child);
            device::owner_lost(*child);
            discard_task(*task);
            // Grant pins can outlive an unpublished process. Break the file /
            // grant cycle explicitly; cleanup retains its independent RAM and
            // process pins until hardware reclamation is proven.
            auto* files = child->files;
            child->files = nullptr;
            release_files(files);
            auto* space = child->space;
            child->space = nullptr;
            release_owned_space(*space);
            remove_process(*child);
            return error;
        }
    }
    if (role == Role::device_policy)
        devtree::activate(*child);
    task->thread->machine.fs_base = tls;
    const auto pid = child->pid;
    workload::start(*child);
    job_lifecycle(*child);
    __atomic_store_n(&task->visible, true, __ATOMIC_RELEASE);
    thread::start(*task->thread);
    return endpoint ? 0 : pid;
}

bool start() {
#if TUNIX_PERF_TESTS
    if (!prepare_futex_statistics(smp::online_count()))
        return false;
#endif
    if (!reapers.allocate(smp::online_count()))
        return false;
    return thread::create(
               [](void*) {
                   const auto& cpu = x86::current_cpu();
                   KLOG(info, "user-vm", "KPTI=on SMEP=on SMAP=on PCID=%u INVPCID=%u",
                        uint64_t(cpu.pcid_mode), uint64_t(cpu.capabilities.invpcid));
                   if (TUNIX_SELF_TESTS && !memory_self_test())
                       debug::panic("user-vm", "COW/rollback/OOM self-test failed");
                   if (TUNIX_SELF_TESTS)
                       console::write("userspace: VM rollback/COW OOM passed\n");
                   if (!vfs::initialize())
                       debug::panic("vfs", "namespace initialization failed");
#if TUNIX_SELF_TESTS
                   vfs::namespace_self_test();
                   vfs::namespace_mutation_test();
                   servicefs::self_test();
                   cache::self_test();
                   service_binding::Pool::self_test();
#endif
                   cache::enable_demand_growth();
                   fat32::boot_test();
                   ext2::boot_test();
                   nvme::persistence_boot();
                   if (vfs::initialize_boot_namespace())
                       debug::panic("vfs", "boot mount namespace import failed");
                   if (!vm::pager::start())
                       debug::panic("pager", "pressure controller unavailable");
                   if (!cache::start_writeback())
                       debug::panic("cache", "writeback worker unavailable");
                   if (!service_image::initialize())
                       debug::panic("service-image",
                                    "build authentication failed before userspace");
                   if (TUNIX_SELF_TESTS) {
#if TUNIX_SELF_TESTS
                       if (!loader_self_test())
                           debug::panic("user", "ELF validation test failed");
#endif
                       console::write("userspace: demand paging/KPTI/ELF validation passed\n");
                   }
                   (void)keyboard::initialize();
#if TUNIX_SELF_TESTS
                   retirement_lease_test();
#endif
                   for (unsigned i = 1; i < smp::online_count(); ++i)
                       if (!thread::create(reaper_worker, &reapers[i]))
                           debug::panic("user", "retirement worker allocation failed");
                   auto* p = prepare_process(nullptr, 0);
                   if (!p)
                       debug::panic("user", "init preparation failed");
                   x86::InterruptFrame frame;
                   uintptr_t tls;
                   const uint8_t* data;
                   size_t bytes;
                   if (!service_image::backing(service_image::Role::init, data, bytes)) {
                       debug::panic("service", "init backing unavailable");
                   }
                   {
                       LockedIrq guard(service_lock);
                       if (!service_ledger.reserve(p->service, service_image::Role::init,
                                                   p->incarnation, p->image_epoch)) {
                           debug::panic("service", "init instance reservation failed");
                       }
                   }
                   p->space =
                       load({data, data + bytes}, frame, tls, nullptr, service_image::Role::init);
                   Arguments args;
                   if (args.append_kernel("/bin/init"))
                       debug::panic("user", "init argument preparation failed");
                   p->observed_args_flags = observe_arguments(p->observed_args, args);
                   if (!p->space || initial_stack(*p->space, frame, args))
                       debug::panic("user", "init ELF invalid");
                   p->descriptor.root = p->space->root;
                   process::set_address_space(*p->kernel_owner, p->descriptor);
                   if (!device::bootstrap(*p))
                       debug::panic("device", "bootstrap ticket failed");
                   auto* task = prepare_task(*p, frame);
                   if (!task)
                       debug::panic("user", "init thread preparation failed");
                   task->thread->machine.fs_base = tls;
                   {
                       LockedIrq guard(service_lock);
                       if (!service_ledger.activate(p->service, p->incarnation, p->image_epoch)) {
                           debug::panic("service", "init instance activation failed");
                       }
                   }
                   console::write("service-launch: init role active\n");
                   workload::start(*p);
                   __atomic_store_n(&task->visible, true, __ATOMIC_RELEASE);
                   // Finish BSP-only setup before releasing the init creator's
                   // CPU restriction. Its retirement worker owns an explicit queue.
                   if (!thread::set_affinity(*thread::current(), p->allowed_cpus))
                       debug::panic("user", "reaper affinity release failed");
                   thread::start(*task->thread);
                   console::printf("userspace: init PID=%u ring 3 ready\n", uint64_t(p->pid));
                   reaper_worker(&reapers[0]);
               },
               nullptr, {0}) != nullptr;
}
}

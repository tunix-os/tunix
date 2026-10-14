#include "user_internal.hpp"
#include <kernel/heap.hpp>
#include <kernel/console.hpp>
#include <kernel/clock.hpp>
#include <kernel/x86_io.hpp>
#include <new>

extern "C" [[noreturn]] void x86_enter_user(kernel::x86::InterruptFrame*);
extern "C" const uint8_t tunix_init_start[], tunix_init_end[], tunix_child_start[],
    tunix_child_end[];

namespace kernel::user {
namespace {
SpinLock registry_lock;
Process* processes[max_processes]{};
int32_t next_identity = 1;

struct Image {
    const char* name;
    const uint8_t* begin;
    const uint8_t* end;
};

const Image images[] = {{"/bin/init", tunix_init_start, tunix_init_end},
                        {"/bin/child", tunix_child_start, tunix_child_end}};

template <class T> T* object() {
    auto* storage = memory::allocate(sizeof(T), alignof(T));
    return storage ? new (storage) T : nullptr;
}

void retain(Process& p) {
    __atomic_add_fetch(&p.references, 1u, __ATOMIC_RELAXED);
}

void release_actions(Actions* actions) {
    if (actions && !__atomic_sub_fetch(&actions->references, 1u, __ATOMIC_ACQ_REL))
        memory::deallocate(actions);
}

void release_files(Files* files) {
    if (files && !__atomic_sub_fetch(&files->references, 1u, __ATOMIC_ACQ_REL))
        memory::deallocate(files);
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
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
Process* prepare_process(Process* parent, uint64_t flags) {
    auto* p = object<Process>();
    if (!p)
        return nullptr;
    p->kernel_owner = process::create_kernel("userspace");
    if (!p->kernel_owner) {
        memory::deallocate(p);
        return nullptr;
    }
    p->actions = object<Actions>();
    p->files = object<Files>();
    if (!p->actions || !p->files) {
        put(*p);
        return nullptr;
    }
    if (parent) {
        p->parent = parent->pid;
        p->group = __atomic_load_n(&parent->group, __ATOMIC_ACQUIRE);
        p->capabilities = parent->capabilities;
        if (flags & TU_CLONE_SIGHAND) {
            release_actions(p->actions);
            p->actions = parent->actions;
            __atomic_add_fetch(&p->actions->references, 1u, __ATOMIC_RELAXED);
        } else {
            ActionGuard guard(parent->actions->lock);
            for (unsigned i = 1; i <= 64; ++i)
                p->actions->entries[i] = parent->actions->entries[i];
        }
        if (flags & TU_CLONE_FILES) {
            release_files(p->files);
            p->files = parent->files;
            __atomic_add_fetch(&p->files->references, 1u, __ATOMIC_RELAXED);
        } else {
            LockedIrq guard(parent->files->lock);
            for (unsigned i = 0; i < 32; ++i)
                p->files->access[i] = parent->files->access[i];
            p->files->close_on_exec = parent->files->close_on_exec;
        }
    } else {
        p->files->access[0] = 1;
        p->files->access[1] = p->files->access[2] = 2;
        p->capabilities = 1ull << TU_DEVICE_PIT;
    }
    bool inserted = false;
    {
        LockedIrq guard(registry_lock);
        for (auto& slot : processes)
            if (!slot && next_identity < INT32_MAX) {
                p->pid = next_identity++;
                if (!parent)
                    p->group = p->pid;
                slot = p;
                inserted = true;
                break;
            }
    }
    if (!inserted) {
        put(*p);
        return nullptr;
    }
    return p;
}

void remove_process(Process& p) {
    bool removed = false;
    {
        LockedIrq guard(registry_lock);
        for (auto& slot : processes)
            if (slot == &p) {
                slot = nullptr;
                removed = true;
                break;
            }
    }
    if (removed)
        put(p); // Registry reference; observers own independent pins.
}

void enter(void* context) {
    auto& task = *static_cast<Task*>(context);
    auto frame = task.initial;
    x86::disable_interrupts();
    return_to_user(frame);
    x86_enter_user(&frame);
}

Task* prepare_task(Process& p, const x86::InterruptFrame& frame, const Task* source = nullptr) {
    auto* task = object<Task>();
    if (!task)
        return nullptr;
    auto* t = thread::create_suspended(*p.kernel_owner, enter, task);
    if (!t) {
        memory::deallocate(task);
        return nullptr;
    }
    task->process = &p;
    task->thread = t;
    task->initial = frame;
    task->tid = p.task_count ? allocate_id() : p.pid;
    if (!task->tid)
        debug::panic("user", "TID exhaustion");
    t->user_data = task;
    t->machine.cr3 = p.space->root;
    if (source) {
        task->mask = __atomic_load_n(&source->mask, __ATOMIC_ACQUIRE);
        task->signal_depth = source->signal_depth;
        for (unsigned i = 0; i < task->signal_depth; ++i)
            task->signals[i] = source->signals[i];
        // Kernel code is GPR-only; this captures exactly the calling user state.
        x86_xstate_save(source->thread->machine.image);
        auto* destination = static_cast<uint8_t*>(t->machine.image);
        auto* initial = static_cast<const uint8_t*>(source->thread->machine.image);
        for (size_t i = 0; i < x86::xstate::bytes(); ++i)
            destination[i] = initial[i];
        t->machine.fs_base = x86::rdmsr(0xc0000100);
        t->machine.user_gs_base = x86::rdmsr(0xc0000102);
    }
    retain(p);
    {
        LockedIrq guard(p.tasks_lock);
        task->next = p.tasks;
        p.tasks = task;
        __atomic_add_fetch(&p.task_count, 1u, __ATOMIC_RELEASE);
    }
    return task;
}

void discard_task(Task& task) {
    auto& p = *task.process;
    {
        LockedIrq guard(p.tasks_lock);
        auto** link = &p.tasks;
        while (*link && *link != &task)
            link = &(*link)->next;
        if (*link)
            *link = task.next;
        __atomic_sub_fetch(&p.task_count, 1u, __ATOMIC_RELEASE);
    }
    thread::cancel(*task.thread);
    memory::deallocate(&task);
    put(p);
}

struct [[gnu::packed]] Elf {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct [[gnu::packed]] Segment {
    uint32_t type, flags;
    uint64_t offset, address, physical, file_bytes, memory_bytes, alignment;
};

static_assert(sizeof(Elf) == 64 && sizeof(Segment) == 56);

// Static ET_EXEC only. Prepare the entire replacement before touching the old
// process. Every load range is bounded, page aligned, and ultimately W^X.
Space* load(const Image& image, x86::InterruptFrame& frame, uintptr_t& tls) {
    const auto bytes = size_t(image.end - image.begin);
    if (bytes < sizeof(Elf))
        return nullptr;
    const auto& elf = *reinterpret_cast<const Elf*>(image.begin);
    if (elf.ident[0] != 0x7f || elf.ident[1] != 'E' || elf.ident[2] != 'L' || elf.ident[3] != 'F' ||
        elf.ident[4] != 2 || elf.ident[5] != 1 || elf.type != 2 || elf.machine != 62 ||
        elf.version != 1 || elf.ehsize != sizeof(Elf) || elf.phentsize != sizeof(Segment) ||
        !elf.phnum || elf.phnum > 32 || elf.phoff > bytes ||
        size_t(elf.phnum) * sizeof(Segment) > bytes - elf.phoff)
        return nullptr;
    auto* space = create_space();
    if (!space)
        return nullptr;
    for (unsigned i = 0; i < elf.phnum; ++i) {
        const auto& segment =
            *reinterpret_cast<const Segment*>(image.begin + elf.phoff + i * sizeof(Segment));
        if (segment.type != 1) {
            if (segment.type == 3 || segment.type == 2 || segment.type == 7)
                goto fail;
            continue;
        }
        if (!segment.memory_bytes)
            continue;
        if (segment.file_bytes > segment.memory_bytes || segment.offset > bytes ||
            segment.file_bytes > bytes - segment.offset ||
            !valid_range(segment.address, segment.memory_bytes) ||
            (segment.address & 4095) != (segment.offset & 4095) || (segment.flags & 3) == 3 ||
            !(segment.flags & 4) ||
            (segment.alignment > 1 &&
             ((segment.alignment & (segment.alignment - 1)) ||
              (segment.address % segment.alignment != segment.offset % segment.alignment))))
            goto fail;
        const auto base = segment.address & ~uintptr_t(4095);
        const auto end = (segment.address + segment.memory_bytes + 4095) & ~uintptr_t(4095);
        if (!map(*space, base, end - base, read | write) ||
            !copy_to(*space, segment.address, image.begin + segment.offset, segment.file_bytes) ||
            !protect(*space, base, end - base,
                     read | ((segment.flags & 2) ? unsigned(write) : 0u) |
                         ((segment.flags & 1) ? unsigned(execute) : 0u)))
            goto fail;
    }
    tls = 0x60000000;
    if (!executable(*space, elf.entry) ||
        !map(*space, stack_top - 16 * 4096, 16 * 4096, read | write) ||
        !map(*space, tls, 4096, read | write) || !copy_to(*space, tls, &tls, sizeof(tls)))
        goto fail;
    frame = {};
    frame.rip = elf.entry;
    frame.cs = x86::user_code_selector;
    frame.ss = x86::user_data_selector;
    frame.rflags = 0x202;
    frame.rsp = stack_top;
    return space;
fail:
    release_space(*space);
    return nullptr;
}

// Bounded argv/envp copying is independent of the old virtual addresses. The
// replacement receives a SysV argc/argv/envp/auxv stack with 16-byte alignment.
struct Arguments {
    char data[8192]{};
    size_t used = 0;
    size_t offsets[64]{};
    unsigned argc = 0, envc = 0;
};

long arguments(Space& space, uintptr_t argv, uintptr_t envp, Arguments& result) {
    for (unsigned kind = 0; kind < 2; ++kind) {
        auto vector = kind ? envp : argv;
        if (!vector)
            continue;
        for (unsigned i = 0;; ++i) {
            uintptr_t address;
            if (!copy_from(space, &address, vector + size_t(i) * 8, 8))
                return -TU_EFAULT;
            if (!address)
                break;
            if (result.argc + result.envc == 64 || result.used == sizeof(result.data))
                return -TU_E2BIG;
            result.offsets[result.argc + result.envc] = result.used;
            const auto error = string(space, address, result.data + result.used,
                                      sizeof(result.data) - result.used);
            if (error)
                return error == -TU_ENAMETOOLONG ? -TU_E2BIG : error;
            do {
                ++result.used;
            } while (result.data[result.used - 1]);
            if (kind)
                ++result.envc;
            else
                ++result.argc;
        }
    }
    return 0;
}

bool initial_stack(Space& space, x86::InterruptFrame& frame, const Arguments& args) {
    const auto strings = stack_top - args.used;
    if (!copy_to(space, strings, args.data, args.used))
        return false;
    uint64_t words[74]{};
    unsigned n = 0;
    words[n++] = args.argc;
    for (unsigned i = 0; i < args.argc; ++i)
        words[n++] = strings + args.offsets[i];
    words[n++] = 0;
    for (unsigned i = 0; i < args.envc; ++i)
        words[n++] = strings + args.offsets[args.argc + i];
    words[n++] = 0;
    words[n++] = 6;
    words[n++] = 4096; // AT_PAGESZ.
    words[n++] = 9;
    words[n++] = frame.rip; // AT_ENTRY.
    words[n++] = 0;
    words[n++] = 0;
    frame.rsp = (strings - n * 8) & ~uintptr_t(15);
    return copy_to(space, frame.rsp, words, n * 8);
}

void reap_process(Process& p) {
    // Only the BSP maintenance thread owns creator references of user tasks.
    // Membership removal is short; heap/VM reclamation happens after unlocking.
    for (;;) {
        Task* retired = nullptr;
        {
            LockedIrq guard(p.tasks_lock);
            auto** link = &p.tasks;
            while (*link) {
                if (thread::finished(*(*link)->thread)) {
                    retired = *link;
                    *link = retired->next;
                    __atomic_sub_fetch(&p.task_count, 1u, __ATOMIC_RELEASE);
                    break;
                }
                link = &(*link)->next;
            }
        }
        if (!retired)
            break;
        const auto last_status = retired->exit_status;
        if (!thread::reap(*retired->thread))
            debug::panic("user", "retired task not reclaimable");
        memory::deallocate(retired);
        put(p);
        p.events.wake_all();
        if (!__atomic_load_n(&p.task_count, __ATOMIC_ACQUIRE)) {
            if (!__atomic_load_n(&p.dying, __ATOMIC_ACQUIRE))
                p.status = last_status;
            release_interrupts(p.pid);
            release_space(*p.space);
            p.space = nullptr;
            {
                LockedIrq guard(registry_lock);
                for (auto* child : processes)
                    if (child && child->parent == p.pid)
                        __atomic_store_n(&child->parent, int32_t(1), __ATOMIC_RELEASE);
            }
            if (auto* init = lookup(1)) {
                init->events.wake_all();
                put(*init);
            }
            auto* parent = lookup(__atomic_load_n(&p.parent, __ATOMIC_ACQUIRE));
            // Explicit SIG_IGN/SA_NOCLDWAIT must never expose a reapable status
            // to a competing waitpid before automatic reclamation occurs.
            if (parent && no_zombie(*parent))
                remove_process(p);
            __atomic_store_n(&p.state, State::zombie, __ATOMIC_RELEASE);
            send_child_event(p, (p.status & 127) ? 2 : 1,
                             (p.status & 127) ? p.status & 127 : (p.status >> 8) & 255);
            if (p.pid == 1)
                debug::panic("init", "PID 1 exited");
            if (parent) {
                put(*parent);
            }
            break;
        }
    }
}

void maintenance(void*) {
    for (;;) {
        Process* snapshot[max_processes]{};
        {
            LockedIrq guard(registry_lock);
            for (unsigned i = 0; i < max_processes; ++i)
                if (processes[i] &&
                    __atomic_load_n(&processes[i]->state, __ATOMIC_ACQUIRE) != State::building) {
                    snapshot[i] = processes[i];
                    retain(*snapshot[i]);
                }
        }
        for (auto* p : snapshot)
            if (p) {
                if (__atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == State::live ||
                    __atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == State::exiting)
                    reap_process(*p);
                else {
                    auto* parent = lookup(__atomic_load_n(&p->parent, __ATOMIC_ACQUIRE));
                    if (parent) {
                        if (no_zombie(*parent)) {
                            remove_process(*p);
                            parent->events.wake_all();
                        }
                        put(*parent);
                    }
                }
                put(*p);
            }
        thread::sleep_until(clock::now() + 1000000);
    }
}

bool matches(const Process& child, const Process& parent, int32_t pid) {
    if (__atomic_load_n(&child.parent, __ATOMIC_ACQUIRE) != parent.pid ||
        __atomic_load_n(&child.state, __ATOMIC_ACQUIRE) == State::building)
        return false;
    return pid == -1 || (pid > 0 && child.pid == pid) ||
           (pid == 0 && child.group == parent.group) ||
           (pid < -1 && int64_t(child.group) == -int64_t(pid));
}
}

Task* current_task() {
    auto* t = thread::current();
    return t ? static_cast<Task*>(t->user_data) : nullptr;
}

void prepare_thread_entry(const thread::Thread& thread) {
    if (thread.user_data)
        prepare_entry(*static_cast<Task*>(thread.user_data)->process->space);
}

void finish_thread_leave() {
    finish_leave();
}

int32_t allocate_id() {
    LockedIrq guard(registry_lock);
    return next_identity < INT32_MAX ? next_identity++ : 0;
}

Process* lookup(int32_t pid) {
    LockedIrq guard(registry_lock);
    for (auto* p : processes)
        if (p && p->pid == pid && __atomic_load_n(&p->state, __ATOMIC_ACQUIRE) != State::building) {
            retain(*p);
            return p;
        }
    return nullptr;
}

Snapshot process_snapshot() {
    Snapshot result;
    LockedIrq guard(registry_lock);
    for (unsigned i = 0; i < max_processes; ++i)
        if (processes[i] &&
            __atomic_load_n(&processes[i]->state, __ATOMIC_ACQUIRE) != State::building) {
            result.entries[i] = processes[i];
            retain(*processes[i]);
        }
    return result;
}

void put(Process& p) {
    if (__atomic_sub_fetch(&p.references, 1u, __ATOMIC_ACQ_REL))
        return;
    if (p.space)
        release_space(*p.space);
    release_actions(p.actions);
    release_files(p.files);
    if (!process::destroy(*p.kernel_owner))
        debug::panic("user", "process owner still referenced");
    memory::deallocate(&p);
}

long create_child(x86::InterruptFrame& frame, uint64_t flags, uintptr_t stack, uintptr_t parent_tid,
                  uintptr_t child_tid, uintptr_t tls) {
    auto& caller = *current_task();
    auto& parent = *caller.process;
    if (__atomic_load_n(&parent.dying, __ATOMIC_ACQUIRE))
        return -TU_EAGAIN;
    constexpr uint64_t allowed = 255 | TU_CLONE_VM | TU_CLONE_FILES | TU_CLONE_SIGHAND |
                                 TU_CLONE_THREAD | TU_CLONE_SETTLS | TU_CLONE_PARENT_SETTID |
                                 TU_CLONE_CHILD_CLEARTID | TU_CLONE_CHILD_SETTID;
    const bool same_process = flags & TU_CLONE_THREAD;
    if ((flags & ~allowed) ||
        (same_process &&
         ((flags & (TU_CLONE_VM | TU_CLONE_SIGHAND)) != (TU_CLONE_VM | TU_CLONE_SIGHAND) ||
          (flags & 255))) ||
        (!same_process && ((flags & 255) != TU_SIGCHLD || (flags & TU_CLONE_SIGHAND))) ||
        ((flags & TU_CLONE_VM) && (!valid_range(stack - 1, 1) || (stack & 15))) ||
        ((flags & TU_CLONE_SETTLS) && !valid_range(tls, 1)))
        return -TU_EINVAL;
    if (!lock_image(parent))
        return -TU_EAGAIN;
    Process* child = same_process ? &parent : prepare_process(&parent, flags);
    if (!child) {
        parent.image_lock.unlock();
        return -TU_EAGAIN;
    }
    if (!same_process) {
        if (flags & TU_CLONE_VM) {
            child->space = parent.space;
            retain_space(*child->space);
        } else
            child->space = fork_space(*parent.space);
        if (!child->space) {
            remove_process(*child);
            parent.image_lock.unlock();
            return -TU_ENOMEM;
        }
        child->descriptor.root = child->space->root;
        process::set_address_space(*child->kernel_owner, child->descriptor);
    }
    auto initial = frame;
    initial.rax = 0;
    if (stack)
        initial.rsp = stack;
    auto* task = prepare_task(*child, initial, &caller);
    if (!task) {
        if (!same_process)
            remove_process(*child);
        parent.image_lock.unlock();
        return -TU_EAGAIN;
    }
    if (flags & TU_CLONE_SETTLS)
        task->thread->machine.fs_base = tls;
    if (flags & TU_CLONE_VM)
        task->signal_depth = 0;
    if (flags & TU_CLONE_CHILD_CLEARTID)
        task->clear_tid = child_tid;
    const auto tid = task->tid;
    bool ok = !(flags & TU_CLONE_PARENT_SETTID) || copy_to(*parent.space, parent_tid, &tid, 4);
    if (ok && (flags & TU_CLONE_CHILD_SETTID))
        ok = copy_to(*child->space, child_tid, &tid, 4);
    if (!ok) {
        discard_task(*task);
        if (!same_process)
            remove_process(*child);
        parent.image_lock.unlock();
        return -TU_EFAULT;
    }
    __atomic_store_n(&child->state, State::live, __ATOMIC_RELEASE);
    thread::start(*task->thread);
    parent.image_lock.unlock();
    return same_process ? tid : child->pid;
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
    wake_interruptible(p);
}

[[noreturn]] void exit_task(int status, bool group) {
    auto& task = *current_task();
    auto& p = *task.process;
    if (group)
        terminate(p, status);
    task.exit_status = status;
    if (task.clear_tid) {
        const uint32_t zero = 0;
        copy_to(*p.space, task.clear_tid, &zero, 4);
        futex_wake_address(*p.space, task.clear_tid);
    }
    {
        LockedIrq guard(p.tasks_lock);
        task.exiting = true;
        bool last = true;
        for (auto* other = p.tasks; other; other = other->next)
            if (!other->exiting)
                last = false;
        if (last) {
            if (!p.dying) {
                p.status = status;
                __atomic_store_n(&p.dying, true, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&p.state, State::exiting, __ATOMIC_RELEASE);
        }
    }
    thread::exit_current();
}

void send_child_event(Process& child, int code, int status) {
    auto* parent = lookup(__atomic_load_n(&child.parent, __ATOMIC_ACQUIRE));
    if (!parent)
        return;
    bool notify = true;
    {
        ActionGuard guard(parent->actions->lock);
        if (code == 5 || code == 6)
            notify = !(parent->actions->entries[TU_SIGCHLD].flags & TU_SA_NOCLDSTOP);
    }
    if (notify)
        post_signal(*parent, TU_SIGCHLD, {TU_SIGCHLD, code, child.pid, status, 0});
    parent->events.wake_all();
    put(*parent);
}

void discard_child_statuses(Process& parent) {
    for (auto* child : process_snapshot()) {
        if (!child)
            continue;
        if (__atomic_load_n(&child->parent, __ATOMIC_ACQUIRE) == parent.pid &&
            __atomic_load_n(&child->state, __ATOMIC_ACQUIRE) == State::zombie)
            remove_process(*child);
        put(*child);
    }
    parent.events.wake_all();
}

long wait_child(int32_t pid, uintptr_t status_address, unsigned options) {
    if (options & ~(TU_WNOHANG | TU_WUNTRACED | TU_WCONTINUED))
        return -TU_EINVAL;
    auto& parent = *current_task()->process;
    for (;;) {
        Process* selected = nullptr;
        int status = 0;
        bool any = false, reap = false;
        {
            LockedIrq guard(registry_lock);
            for (auto* child : processes) {
                if (!child || !matches(*child, parent, pid))
                    continue;
                any = true;
                LockedIrq child_guard(child->tasks_lock);
                if (child->wait_claimed)
                    continue;
                reap = __atomic_load_n(&child->state, __ATOMIC_ACQUIRE) == State::zombie;
                if (reap || ((options & TU_WUNTRACED) && child->stop_event) ||
                    ((options & TU_WCONTINUED) && child->continue_event)) {
                    child->wait_claimed = true;
                    status = reap                ? child->status
                             : child->stop_event ? (child->stop_signal << 8) | 127
                                                 : 0xffff;
                    selected = child;
                    retain(*selected);
                    break;
                }
            }
        }
        if (selected) {
            const auto child_pid = selected->pid;
            const bool copied =
                !status_address || copy_to(*parent.space, status_address, &status, 4);
            {
                LockedIrq guard(selected->tasks_lock);
                if (!copied || !reap)
                    selected->wait_claimed = false;
                if (copied && !reap) {
                    if ((status & 255) == 127)
                        selected->stop_event = false;
                    else
                        selected->continue_event = false;
                }
            }
            if (copied && reap)
                remove_process(*selected);
            put(*selected);
            parent.events.wake_all();
            return copied ? child_pid : -TU_EFAULT;
        }
        if (!any)
            return -TU_ECHILD;
        if (options & TU_WNOHANG)
            return 0;

        struct Query {
            Process* parent;
            int32_t pid;
            unsigned options;
        } query{&parent, pid, options};

        const auto result = parent.events.wait(
            [](void* pointer) {
                const auto& query = *static_cast<Query*>(pointer);
                bool any = false;
                LockedIrq guard(registry_lock);
                for (auto* child : processes) {
                    if (!child || !matches(*child, *query.parent, query.pid))
                        continue;
                    any = true;
                    LockedIrq child_guard(child->tasks_lock);
                    if (!child->wait_claimed &&
                        (__atomic_load_n(&child->state, __ATOMIC_ACQUIRE) == State::zombie ||
                         ((query.options & TU_WUNTRACED) && child->stop_event) ||
                         ((query.options & TU_WCONTINUED) && child->continue_event)))
                        return true;
                }
                return !any;
            },
            &query, UINT64_MAX, true);
        if (result == thread::WaitResult::interrupted)
            return -TU_EINTR;
    }
}

long process_group(int operation, int32_t pid, int32_t group) {
    auto& caller = *current_task()->process;
    if (!pid)
        pid = caller.pid;
    auto* p = lookup(pid);
    if (!p)
        return -TU_ESRCH;
    long result;
    if (operation == TU_GETPGID)
        result = __atomic_load_n(&p->group, __ATOMIC_ACQUIRE);
    else if (pid != caller.pid && __atomic_load_n(&p->parent, __ATOMIC_ACQUIRE) != caller.pid)
        result = -TU_ESRCH;
    else if (pid != caller.pid && __atomic_load_n(&p->executed, __ATOMIC_ACQUIRE))
        result = -TU_EACCES;
    else if (group < 0)
        result = -TU_EINVAL;
    else {
        if (!group)
            group = pid;
        bool exists = group == pid;
        {
            LockedIrq guard(registry_lock);
            for (auto* candidate : processes)
                if (candidate && candidate->group == group)
                    exists = true;
            if (exists)
                __atomic_store_n(&p->group, group, __ATOMIC_RELEASE);
        }
        result = exists ? 0 : -TU_EPERM;
    }
    put(*p);
    return result;
}

long execute_image(x86::InterruptFrame& frame, uintptr_t path, uintptr_t argv, uintptr_t envp) {
    auto& task = *current_task();
    auto& p = *task.process;
    ImageGuard image_guard(p);
    if (!image_guard)
        return -TU_EAGAIN;
    char name[128];
    const auto path_error = string(*p.space, path, name, sizeof(name));
    if (path_error)
        return path_error;
    const Image* image = nullptr;
    for (const auto& candidate : images)
        if (equal(name, candidate.name))
            image = &candidate;
    if (!image)
        return -TU_ENOENT;
    auto* args = object<Arguments>();
    if (!args)
        return -TU_ENOMEM;
    const auto argument_error = arguments(*p.space, argv, envp, *args);
    if (argument_error) {
        memory::deallocate(args);
        return argument_error;
    }
    x86::InterruptFrame replacement;
    uintptr_t tls;
    auto* space = load(*image, replacement, tls);
    if (!space || !initial_stack(*space, replacement, *args)) {
        if (space)
            release_space(*space);
        memory::deallocate(args);
        return -TU_ENOEXEC;
    }
    memory::deallocate(args);
    Files* replacement_files = nullptr;
    // An exec must unshare CLONE_FILES before close-on-exec, otherwise it
    // would close descriptors belonging to a separate process sharing the table.
    if (__atomic_load_n(&p.files->references, __ATOMIC_ACQUIRE) > 1) {
        auto* files = object<Files>();
        if (!files) {
            release_space(*space);
            return -TU_ENOMEM;
        }
        {
            LockedIrq guard(p.files->lock);
            for (unsigned i = 0; i < 32; ++i)
                files->access[i] = p.files->access[i];
            files->close_on_exec = p.files->close_on_exec;
        }
        replacement_files = files;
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
    p.events.wait(
        [](void* pointer) {
            auto& task = *static_cast<Task*>(pointer);
            return __atomic_load_n(&task.process->task_count, __ATOMIC_ACQUIRE) == 1 ||
                   __atomic_load_n(&task.terminate, __ATOMIC_ACQUIRE) ||
                   __atomic_load_n(&task.process->dying, __ATOMIC_ACQUIRE);
        },
        &task);
    if (__atomic_load_n(&task.terminate, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&p.dying, __ATOMIC_ACQUIRE)) {
        if (replacement_files)
            release_files(replacement_files);
        release_space(*space);
        return -TU_EAGAIN;
    }
    if (replacement_files) {
        auto* old_files = p.files;
        p.files = replacement_files;
        release_files(old_files);
    }
    auto* old = p.space;
    if (task.clear_tid) {
        const uint32_t zero = 0;
        copy_to(*old, task.clear_tid, &zero, 4);
        futex_wake_address(*old, task.clear_tid);
    }
    p.space = space;
    p.descriptor.root = space->root;
    task.thread->machine.cr3 = space->root;
    x86::disable_interrupts();
    replace_current(*space);
    x86::wrmsr(0xc0000100, tls);
    x86::wrmsr(0xc0000102, 0);
    x86::xstate::initialize_image(task.thread->machine.image);
    x86_xstate_restore(task.thread->machine.image); // Exec starts with the default FP environment.
    x86::enable_interrupts();
    release_space(*old);
    task.clear_tid = 0;
    task.signal_depth = 0;
    task.tid = p.pid; // Exec from a nonleader becomes the sole group leader.
    {
        ActionGuard guard(p.actions->lock);
        for (auto& action : p.actions->entries)
            if (action.handler > 1)
                action = {};
    }
    {
        LockedIrq guard(p.files->lock);
        for (unsigned i = 0; i < 32; ++i)
            if (p.files->close_on_exec & (1u << i))
                p.files->access[i] = 0;
        p.files->close_on_exec = 0;
    }
    __atomic_store_n(&p.executed, true, __ATOMIC_RELEASE);
    frame = replacement;
    return 0;
}

bool start() {
    return thread::create(
               [](void*) {
                   if (TUNIX_SELF_TESTS && !memory_self_test())
                       debug::panic("user-vm", "COW/rollback/OOM self-test failed");
                   if (TUNIX_SELF_TESTS)
                       console::write("userspace: VM rollback/COW OOM passed\n");
                   auto* p = prepare_process(nullptr, 0);
                   if (!p)
                       debug::panic("user", "init preparation failed");
                   x86::InterruptFrame frame;
                   uintptr_t tls;
                   p->space = load(images[0], frame, tls);
                   Arguments args;
                   const char* name = "/bin/init";
                   for (unsigned i = 0; name[i]; ++i)
                       args.data[args.used++] = name[i];
                   ++args.used;
                   args.argc = 1;
                   if (!p->space || !initial_stack(*p->space, frame, args))
                       debug::panic("user", "init ELF invalid");
                   p->descriptor.root = p->space->root;
                   process::set_address_space(*p->kernel_owner, p->descriptor);
                   auto* task = prepare_task(*p, frame);
                   if (!task)
                       debug::panic("user", "init thread preparation failed");
                   task->thread->machine.fs_base = tls;
                   __atomic_store_n(&p->state, State::live, __ATOMIC_RELEASE);
                   thread::start(*task->thread);
                   console::printf("userspace: init PID=%u ring 3 ready\n", uint64_t(p->pid));
                   maintenance(nullptr);
               },
               nullptr, {0}) != nullptr;
}
}

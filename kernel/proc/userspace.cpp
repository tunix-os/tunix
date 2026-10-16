#include "user_internal.hpp"
#include <kernel/heap.hpp>
#include <kernel/ipc.hpp>
#include <kernel/console.hpp>
#include <kernel/clock.hpp>
#include <kernel/x86_io.hpp>
#include <new>
#include <kernel/terminal.hpp>
#include <kernel/keyboard.hpp>
#include <tunix/elf_properties.hpp>
#include <tunix/tls_layout.hpp>

extern "C" [[noreturn]] void x86_enter_user(kernel::x86::InterruptFrame*);

namespace kernel::user {
namespace {
SpinLock registry_lock;
Process* processes[max_processes]{};
int32_t next_identity = 1;

// One BSP consumer scans the bounded process registry. No retired pointers are
// queued: the registry/task lists retain ownership until maintenance claims it.
alignas(64) bool maintenance_pending = false;
thread::WaitQueue maintenance_events;

struct Image {
    const uint8_t* begin;
    const uint8_t* end;
};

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
    vfs::release(files);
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
    p->files = vfs::create_files();
    if (!p->actions || !p->files) {
        put(*p);
        return nullptr;
    }
    if (parent) {
        p->parent = parent->pid;
        p->group = __atomic_load_n(&parent->group, __ATOMIC_ACQUIRE);
        {
            LockedIrq guard(parent->authority_lock);
            p->credentials = parent->credentials;
            p->creation_mask = parent->creation_mask;
            p->capability_mode = parent->capability_mode;
            p->capabilities = parent->capabilities;
        }
        p->cwd = __atomic_load_n(&parent->cwd, __ATOMIC_ACQUIRE);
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
            vfs::retain(*p->files);
        } else {
            release_files(p->files);
            p->files = vfs::copy_files(*parent->files);
            if (!p->files) {
                put(*p);
                return nullptr;
            }
        }
    } else {
        p->cwd = vfs::root();
        if (!vfs::attach_console(*p->files)) {
            put(*p);
            return nullptr;
        }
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

Task* prepare_task(Process& p, const x86::InterruptFrame& frame, const Task* source = nullptr,
                   bool fresh_stack = false) {
    auto* task = object<Task>();
    if (!task)
        return nullptr;
    auto* t = thread::create_suspended(*p.kernel_owner, enter, task);
    if (!t) {
        memory::deallocate(task);
        return nullptr;
    }
    task->shadow_base = source && !fresh_stack ? source->shadow_base
                        : source               ? map_shadow_stack(*p.space)
                                               : p.space->initial_shadow;
    if (!task->shadow_base) {
        thread::cancel(*t);
        memory::deallocate(task);
        return nullptr;
    }
    t->machine.user_ssp =
        source && !fresh_stack ? x86::rdmsr(0x6a7) : task->shadow_base + 4096 + shadow_stack_bytes;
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
    }
    if (!release_shadow_stack(*p.space, task.shadow_base))
        debug::panic("user", "discarded task shadow stack not reclaimable");
    thread::cancel(*task.thread);
    memory::deallocate(&task);
    __atomic_sub_fetch(&p.task_count, 1u, __ATOMIC_RELEASE);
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

struct Loaded {
    uintptr_t bias = 0, entry = 0, phdr = 0, dynamic = 0;
    size_t dynamic_bytes = 0;
    const Elf* elf = nullptr;
    const Segment* tls = nullptr;
    char interpreter[128]{};
};

bool load_object(Space& space, const Image& image, Loaded& result, bool interpreter) {
    const auto bytes = size_t(image.end - image.begin);
    if (bytes < sizeof(Elf))
        return false;
    const auto& elf = *reinterpret_cast<const Elf*>(image.begin);
    if (elf.ident[0] != 0x7f || elf.ident[1] != 'E' || elf.ident[2] != 'L' || elf.ident[3] != 'F' ||
        elf.ident[4] != 2 || elf.ident[5] != 1 || elf.ident[6] != 1 ||
        (elf.type != 2 && elf.type != 3) || elf.machine != 62 || elf.version != 1 ||
        elf.ehsize != sizeof(Elf) || elf.phentsize != sizeof(Segment) || !elf.phnum ||
        elf.phnum > 32 || elf.phoff > bytes ||
        size_t(elf.phnum) * sizeof(Segment) > bytes - elf.phoff)
        return false;
    if (!tunix::elf::shadow_stack_property(image.begin, bytes, elf.phoff, elf.phnum, elf.phentsize))
        return false;
    result.elf = &elf;
    result.bias = elf.type == 3 ? 0x2000000000ull + ((layout_random() & 0xffff) << 21) : 0;
    if (elf.type == 3) {
        uintptr_t span = 0;
        for (unsigned i = 0; i < elf.phnum; ++i) {
            const auto& p =
                *reinterpret_cast<const Segment*>(image.begin + elf.phoff + i * sizeof(Segment));
            if (p.type != 1)
                continue;
            if (p.address > (1ull << 30) || p.memory_bytes > (1ull << 30) - p.address)
                return false;
            if (p.address + p.memory_bytes > span)
                span = p.address + p.memory_bytes;
        }
        if (!span)
            return false;
        // The replacement space is unpublished: avoid main/interpreter overlap
        // without taking a second VM lock or relying on a random collision rate.
        while (auto* overlap = space.regions.first_overlap(result.bias, result.bias + span))
            result.bias = (overlap->end + 0x1fffff) & ~uintptr_t(0x1fffff);
        if (!valid_range(result.bias, span))
            return false;
    }
    for (unsigned i = 0; i < elf.phnum; ++i) {
        const auto& segment =
            *reinterpret_cast<const Segment*>(image.begin + elf.phoff + i * sizeof(Segment));
        if (segment.offset > bytes || segment.file_bytes > bytes - segment.offset ||
            segment.file_bytes > segment.memory_bytes)
            return false;
        if (segment.type == 3) {
            if (interpreter || result.interpreter[0] || segment.file_bytes < 2 ||
                segment.file_bytes > sizeof(result.interpreter) ||
                image.begin[segment.offset + segment.file_bytes - 1])
                return false;
            for (size_t j = 0; j < segment.file_bytes; ++j)
                result.interpreter[j] = image.begin[segment.offset + j];
            if (result.interpreter[0] != '/')
                return false;
        } else if (segment.type == 7) {
            if (result.tls || segment.memory_bytes > 65536 || segment.alignment > 4096 ||
                (segment.alignment && ((segment.alignment & (segment.alignment - 1)) ||
                                       segment.address % segment.alignment)))
                return false;
            result.tls = &segment;
        } else if (segment.type == 2) {
            if (result.dynamic || segment.memory_bytes > 65536 ||
                segment.address > top - result.bias)
                return false;
            result.dynamic = result.bias + segment.address;
            result.dynamic_bytes = segment.memory_bytes;
        }
        if (segment.type != 1 || !segment.memory_bytes)
            continue;
        if (segment.address > top - result.bias)
            return false;
        const auto address = result.bias + segment.address;
        if (!valid_range(address, segment.memory_bytes) ||
            (address & 4095) != (segment.offset & 4095) || (segment.flags & 3) == 3 ||
            !(segment.flags & 4) || segment.alignment > 0x200000 ||
            (segment.alignment > 1 &&
             ((segment.alignment & (segment.alignment - 1)) ||
              address % segment.alignment != segment.offset % segment.alignment)))
            return false;
        const auto base = address & ~uintptr_t(4095);
        const auto end = (address + segment.memory_bytes + 4095) & ~uintptr_t(4095);
        if (!map_image(space, base, end - base,
                       read | ((segment.flags & 2) ? unsigned(write) : 0u) |
                           ((segment.flags & 1) ? unsigned(execute) : 0u),
                       image.begin + segment.offset, segment.file_bytes, address - base))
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
        const auto& p = *reinterpret_cast<const Segment*>(
            reinterpret_cast<const uint8_t*>(object.elf) + object.elf->phoff + i * sizeof(Segment));
        if (p.type != 0x6474e552)
            continue;
        if (p.address > top - object.bias || !valid_range(object.bias + p.address, p.memory_bytes))
            return false;
        const auto begin = (object.bias + p.address) & ~uintptr_t(4095);
        const auto end = (object.bias + p.address + p.memory_bytes) & ~uintptr_t(4095);
        if (end > begin && !protect(space, begin, end - begin, read))
            return false;
    }
    return true;
}

// Static PIE requires only relative relocations. Symbol resolution belongs to
// the native userspace interpreter; unsupported static relocation forms fail.
bool relocate_static(Space& space, const Loaded& object) {
    if (!object.dynamic)
        return seal_relro(space, object);

    struct Dynamic {
        int64_t tag;
        uint64_t value;
    };

    uintptr_t rela = 0;
    size_t bytes = 0, stride = 24;
    bool terminated = false;
    for (size_t offset = 0; offset + sizeof(Dynamic) <= object.dynamic_bytes;
         offset += sizeof(Dynamic)) {
        Dynamic d;
        if (!copy_from(space, &d, object.dynamic + offset, sizeof(d)))
            return false;
        if (!d.tag) {
            terminated = true;
            break;
        }
        if (d.tag == 1 || d.tag == 17 || d.tag == 22 || d.tag == 23 || d.tag == 35)
            return false; // NEEDED, REL, TEXTREL, JMPREL and RELR need ld.so.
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
    if (!terminated || stride != 24 || bytes % 24 || bytes > 1048576 || (bytes && !rela))
        return false;
    for (size_t offset = 0; offset < bytes; offset += 24) {
        struct Rela {
            uint64_t address, info;
            int64_t addend;
        } r;

        if (!copy_from(space, &r, rela + offset, sizeof(r)) || r.info != 8 ||
            r.address > top - object.bias)
            return false;
        const auto value = object.bias + uint64_t(r.addend);
        if (!copy_to(space, object.bias + r.address, &value, sizeof(value)))
            return false;
    }
    return seal_relro(space, object);
}

Space* load(const Image& image, x86::InterruptFrame& frame, uintptr_t& tls,
            const security::Credentials* authority = nullptr) {
    auto* space = create_space();
    if (!space)
        return nullptr;
    Loaded main, interpreter;
    uintptr_t entry = 0;
    if (!load_object(*space, image, main, false))
        goto fail;
    space->image_entry = main.entry;
    space->image_phdr = main.phdr;
    space->image_phnum = main.elf->phnum;
    space->image_base = main.bias;
    entry = main.entry;
    if (main.interpreter[0]) {
        const uint8_t* data;
        size_t bytes;
        if (!main.phdr || vfs::image(vfs::root(), main.interpreter, data, bytes, authority) ||
            !load_object(*space, {data, data + bytes}, interpreter, true) ||
            !relocate_static(*space, interpreter))
            goto fail;
        entry = interpreter.entry;
        space->interpreter_base = interpreter.bias;
    } else if (!relocate_static(*space, main)) {
        goto fail;
    }
    {
        // Variant-II static TLS precedes the thread pointer. The existing
        // bootstrap TCB keeps self at FS:0 and errno at FS:8.
        const size_t alignment = main.tls && main.tls->alignment ? main.tls->alignment : 1;
        const auto extent =
            main.tls ? (main.tls->memory_bytes + alignment - 1) & ~(alignment - 1) : 0;
        const auto tls_bytes = (extent + 4095) & ~size_t(4095);
        const auto tls_base = map_anonymous(*space, 0, tls_bytes + 4096, read | write);
        if (!tls_base)
            goto fail;
        tls = tls_base + tls_bytes;
        if (!copy_to(*space, tls, &tls, sizeof(tls)))
            goto fail;
        tunix::tls::Layout layout{};
        layout.version = tunix::tls::version;
        layout.bytes = sizeof(layout);
        layout.extent = extent;
        layout.bootstrap = tls_base;
        layout.bootstrap_bytes = tls_bytes + 4096;
        const size_t template_bytes = main.tls ? main.tls->file_bytes : 0;
        const size_t descriptor_bytes = (sizeof(layout) + template_bytes + 4095) & ~size_t(4095);
        space->tls_layout = map_anonymous(*space, 0, descriptor_bytes, read | write);
        if (!space->tls_layout)
            goto fail;
        if (main.tls) {
            layout.count = 1;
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
        frame = {};
        frame.rip = entry;
        frame.cs = x86::user_code_selector;
        frame.ss = x86::user_data_selector;
        frame.rflags = 0x202;
        frame.rsp = stack_top - ((layout_random() & 0xffff) << 12);
        if (map_anonymous(*space, frame.rsp - 16 * 4096, 16 * 4096, read | write) !=
            frame.rsp - 16 * 4096)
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
    alignas(16) uint8_t bytes[256]{};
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
    segment = {1, 5, 0, 0x400000, 0, sizeof(bytes), 4096, 4096};
    auto& property = *reinterpret_cast<Segment*>(bytes + sizeof(Elf) + sizeof(Segment));
    property = {0x6474e553, 4, 192, 0, 0, 32, 32, 8};
    const uint32_t note[] = {4, 16, 5, 0x00554e47, 0xc0000002, 4, 2, 0};
    for (unsigned i = 0; i < sizeof(note); ++i)
        bytes[192 + i] = reinterpret_cast<const uint8_t*>(note)[i];
    for (unsigned variant = 0; variant < 11; ++variant) {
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
            header.phnum = 33;
            break;
        case 5:
            segment.file_bytes = sizeof(bytes) + 1;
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
        }
        auto* space = create_space();
        if (!space)
            return false;
        Loaded object;
        const auto accepted = load_object(*space, {bytes, bytes + sizeof(bytes)}, object, false);
        release_space(*space);
        header = saved_header;
        segment = saved_segment;
        if (accepted != (variant == 0))
            return false;
    }
    return true;
}
#endif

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
    const auto strings = frame.rsp - args.used;
    if (!copy_to(space, strings, args.data, args.used))
        return false;
    uint64_t words[86]{};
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
    words[n++] = space.image_entry; // AT_ENTRY, even when starting in ld.so.
    words[n++] = 3;
    words[n++] = space.image_phdr;
    words[n++] = 4;
    words[n++] = sizeof(Segment);
    words[n++] = 5;
    words[n++] = space.image_phnum;
    words[n++] = 7;
    words[n++] = space.interpreter_base;
    words[n++] = tunix::tls::auxiliary;
    words[n++] = space.tls_layout;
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
        if (!release_shadow_stack(*p.space, retired->shadow_base))
            debug::panic("user", "retired task shadow stack not reclaimable");
        // Publish userspace reclamation only after leaving the thread's root,
        // reclaiming its kernel state and releasing its protected shadow stack.
        // No subsequent access to this task's userspace storage is permitted.
        if (retired->clear_tid) {
            if (store_word(*p.space, retired->clear_tid, 0))
                futex_wake_address(*p.space, retired->clear_tid);
        }
        memory::deallocate(retired);
        // Exec waits for sole ownership before replacing p.space. Keep this
        // task counted until all cleanup using that space has completed.
        __atomic_sub_fetch(&p.task_count, 1u, __ATOMIC_RELEASE);
        put(p);
        p.events.wake_all();
        if (!__atomic_load_n(&p.task_count, __ATOMIC_ACQUIRE)) {
            if (!__atomic_load_n(&p.dying, __ATOMIC_ACQUIRE))
                p.status = last_status;
            release_interrupts(p.pid);
            ipc::semaphore_exit(p);
            // Exit closes this process's descriptor-table reference before
            // publishing waitable status. Registry/signal snapshot references
            // may keep the Process alive, but must not retain IPC authority,
            // listener names or queued handles after waitpid reports exit.
            auto* retired_files = p.files;
            p.files = nullptr;
            release_files(retired_files);
            release_space(*p.space);
            p.space = nullptr;
            {
                LockedIrq guard(registry_lock);
                for (auto* child : processes)
                    if (child && child->parent == p.pid)
                        __atomic_store_n(&child->parent, int32_t(1), __ATOMIC_RELEASE);
            }
            // A zombie child may already have been visited in this snapshot.
            // Revisit it under its new parent's auto-reap disposition.
            notify_maintenance();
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
        // Consume before scanning: an event during the scan requests another
        // pass. Acquire pairs with every producer's release RMW, even when
        // multiple retirements coalesce into a single pending notification.
        (void)__atomic_exchange_n(&maintenance_pending, false, __ATOMIC_ACQUIRE);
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
        // Predicate inspection and waiter publication share the queue lock.
        // An event between the scan and parking cannot be lost. No timer masks
        // missing retirement/housekeeping notifications or wakes an idle BSP.
        if (maintenance_events.wait(
                [](void*) { return __atomic_load_n(&maintenance_pending, __ATOMIC_ACQUIRE); },
                nullptr) != thread::WaitResult::ready)
            debug::panic("user", "invalid maintenance wait");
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

void notify_maintenance() {
    if (!__atomic_exchange_n(&maintenance_pending, true, __ATOMIC_RELEASE))
        maintenance_events.wake_one();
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
    if (((flags & TU_CLONE_PARENT_SETTID) && (parent_tid & 3)) ||
        ((flags & (TU_CLONE_CHILD_SETTID | TU_CLONE_CHILD_CLEARTID)) && (child_tid & 3)))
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
    auto* task = prepare_task(*child, initial, &caller, stack != 0);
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
    // Close the race with maintenance publishing a zombie after this scan
    // using the parent's previous disposition. Its next scan sees the update.
    notify_maintenance();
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
    if (capability_mode(caller) && (operation == TU_SETPGID || (pid != 0 && pid != caller.pid)))
        return -TU_EPERM;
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
    if (capability_mode(p))
        return -TU_EPERM; // Descriptor-based exec is a later explicit capability API.
    const auto authority = credentials(p);
    char name[128];
    const auto path_error = string(*p.space, path, name, sizeof(name));
    if (path_error)
        return path_error;
    const uint8_t* data;
    size_t bytes;
    const auto lookup_error =
        vfs::image(__atomic_load_n(&p.cwd, __ATOMIC_ACQUIRE), name, data, bytes, &authority);
    if (lookup_error)
        return lookup_error;
    const Image image{data, data + bytes};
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
    auto* space = load(image, replacement, tls, &authority);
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
        auto* files = vfs::copy_files(*p.files);
        if (!files) {
            release_space(*space);
            return -TU_ENOMEM;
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
        if (store_word(*old, task.clear_tid, 0))
            futex_wake_address(*old, task.clear_tid);
    }
    // Publish the root and shadow owner as one nonpreemptible transition.
    // Scheduling between p.space publication and CR3 replacement would pair
    // the new active-space mask with a saved old root/SSP.
    x86::disable_interrupts();
    p.space = space;
    p.descriptor.root = space->root;
    task.thread->machine.cr3 = space->root;
    replace_current(*space);
    task.shadow_base = space->initial_shadow;
    x86::wrmsr(0x6a7, task.shadow_base + 4096 + shadow_stack_bytes);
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
        LockedIrq guard(p.authority_lock);
        p.credentials.user.saved = p.credentials.user.effective;
        p.credentials.group.saved = p.credentials.group.effective;
    }
    {
        ActionGuard guard(p.actions->lock);
        for (auto& action : p.actions->entries)
            if (action.handler > 1)
                action = {};
    }
    vfs::close_exec(*p.files);
    __atomic_store_n(&p.executed, true, __ATOMIC_RELEASE);
    frame = replacement;
    return 0;
}

bool start() {
    return thread::create(
               [](void*) {
                   const auto& cpu = x86::current_cpu();
                   KLOG(info, "user-vm", "KPTI=on SMEP=on SMAP=on PCID=%u INVPCID=%u",
                        uint64_t(cpu.pcid_mode), uint64_t(cpu.capabilities.invpcid));
                   if (TUNIX_SELF_TESTS && !memory_self_test())
                       debug::panic("user-vm", "COW/rollback/OOM self-test failed");
                   if (TUNIX_SELF_TESTS)
                       console::write("userspace: VM rollback/COW OOM passed\n");
                   terminal::initialize();
                   if (!vfs::initialize())
                       debug::panic("vfs", "namespace initialization failed");
                   if (TUNIX_SELF_TESTS) {
#if TUNIX_SELF_TESTS
                       if (!loader_self_test())
                           debug::panic("user", "ELF validation test failed");
#endif
                       console::write("userspace: demand paging/KPTI/ELF validation passed\n");
                   }
                   (void)keyboard::initialize();
                   auto* p = prepare_process(nullptr, 0);
                   if (!p)
                       debug::panic("user", "init preparation failed");
                   x86::InterruptFrame frame;
                   uintptr_t tls;
                   const uint8_t* data;
                   size_t bytes;
                   if (vfs::image(vfs::root(), "/bin/init", data, bytes))
                       debug::panic("vfs", "init lookup failed");
                   p->space = load({data, data + bytes}, frame, tls);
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

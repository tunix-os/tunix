// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "thread_internal.hpp"
#include <new>
#include <stdlib.h>
#include <sys/resource.h>
#include "wait_internal.hpp"
#include <tunix/sync.h>
#include <tunix/stack.h>
#include <tunix/vm.h>
#include <tunix/confinement.h>
#include <tunix/mount_namespace.h>
#include <tunix/service.h>
#include <tunix/affinity.h>
#include "scheduling_internal.hpp"
#include <tunix/robust_mutex.h>
extern "C" void __tunix_once_abandon();
extern "C" uintptr_t __stack_chk_guard;

extern "C" long __tunix_clone_scheduled(int (*)(void*), void*, int, void*, pid_t*, void*, pid_t*,
                                        const tunix_sched_param*);

extern "C" void __tunix_loader_startup() __attribute__((weak));
extern "C" void __tunix_loader_thread_exit(tunix::thread::Control*) __attribute__((weak));
extern "C" void __tunix_loader_thread_discard(tunix::thread::Control*) __attribute__((weak));

namespace {
using namespace tunix::thread;
constexpr unsigned slot_bits = 20, capacity = 1u << slot_bits;
constexpr unsigned slots_per_page = 256, page_count = capacity / slots_per_page;
constexpr unsigned key_capacity = PTHREAD_KEYS_MAX;
static_assert(!(key_capacity & (key_capacity - 1)));
constexpr uint64_t last_key_generation = UINT64_MAX / key_capacity;
constexpr uint64_t last_generation = UINT64_MAX >> slot_bits;
constexpr size_t page = 4096;
constexpr uint64_t attr_magic = 0x5455415454520001;

struct Attribute {
    uint64_t magic;
    size_t size, guard;
    void* stack;
    int detached;
    alignas(8) int inheritance = PTHREAD_INHERIT_SCHED; // Past the original attribute layout.
    tunix_sched_param scheduling{};
};

static_assert(sizeof(Attribute) <= sizeof(pthread_attr_t));

struct Slot {
    Control* control;
    uint64_t generation;
};

struct SlotPage {
    Slot slots[slots_per_page];
    uint64_t available[4];
};

SlotPage* slot_pages[page_count];
uint64_t available_pages[page_count / 64], available_groups;
bool slots_initialized;
Control *cleanup_head, *cleanup_tail;
#if TUNIX_SELF_TESTS
bool stop_slot_growth;
#endif

struct Key {
    uint64_t generation;
    uint64_t identity; // Atomic publication; zero means deleted.
    void (*destructor)(void*);
} keys[key_capacity];

const tunix::tls::LayoutHeader* layout;
Control* worker;
uint32_t stop_worker;
unsigned live;
uint32_t reaper_event;
bool reaper_busy; // Registry protected; includes a victim waiting for transactions.
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
size_t mapped_bytes, peak_mapped_bytes;
unsigned peak_live;
#endif
#if TUNIX_SELF_TESTS
int allocation_failure = -1;

bool fail_allocation() {
    if (allocation_failure < 0)
        return false;
    if (allocation_failure-- == 0) {
        allocation_failure = -1;
        return true;
    }
    return false;
}
#else
constexpr bool fail_allocation() {
    return false;
}
#endif

long raw(long op, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0, uintptr_t d = 0) {
    return tunix_syscall6(op, a, b, c, d, 0, 0);
}

void wake(uint32_t* word) {
    raw(TU_FUTEX, uintptr_t(word), TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, 1);
}

void wait(uint32_t* word, uint32_t expected) {
    raw(TU_FUTEX, uintptr_t(word), TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, expected);
}

// Internal sleeping locks bootstrap the lifecycle without depending on stage-4
// public mutexes. State 2 records possible waiters before parking.
struct Lock {
    uint32_t state;

    void lock() {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&state, &expected, 1, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED))
            return;
        while (__atomic_exchange_n(&state, 2, __ATOMIC_ACQUIRE))
            wait(&state, 2);
    }

    void unlock() {
        if (__atomic_exchange_n(&state, 0, __ATOMIC_RELEASE) == 2)
            wake(&state);
    }
} registry, transactions;

// transactions serializes mapping publication/reclamation with fork. Registry
// protects only metadata during ordinary operations. Fork holds both across
// its snapshot; the single-threaded child then resets all inherited ownership.
void notify_reaper() {
    // A pending bit cannot wrap while the helper is descheduled. Clear before
    // draining, then recheck atomically in futex admission before sleeping.
    __atomic_store_n(&reaper_event, 1u, __ATOMIC_RELEASE);
    wake(&reaper_event);
}

uintptr_t self_pointer() {
    uintptr_t p;
    asm volatile("mov %%fs:0,%0" : "=r"(p));
    return p;
}

Slot* slot_at(unsigned index) {
    auto* page = __atomic_load_n(&slot_pages[index / slots_per_page], __ATOMIC_ACQUIRE);
    return page ? &page->slots[index % slots_per_page] : nullptr;
}

Control* current() {
    const auto tp = self_pointer();
    // Only inspect the raw-clone prefix until the indexed TCB pointer matches.
    uint32_t hint;
    asm volatile("movl %%fs:12,%0" : "=r"(hint));
    if (!hint || hint > capacity)
        return nullptr;
    auto* slot = slot_at(hint - 1);
    auto* c = slot ? __atomic_load_n(&slot->control, __ATOMIC_ACQUIRE) : nullptr;
    return uintptr_t(c) == tp ? c : nullptr;
}

Control* lookup(pthread_t id) {
    auto* slot = slot_at(id & (capacity - 1));
    return id && slot && slot->control && slot->generation == (id >> slot_bits) ? slot->control
                                                                                : nullptr;
}

void refresh_page(unsigned index) {
    auto* page = slot_pages[index];
    const bool available = !page || page->available[0] || page->available[1] ||
                           page->available[2] || page->available[3];
    auto& group = available_pages[index / 64];
    const auto bit = 1ull << (index % 64);
    if (available)
        group |= bit;
    else
        group &= ~bit;
    if (group)
        available_groups |= 1ull << (index / 64);
    else
        available_groups &= ~(1ull << (index / 64));
}

void unpublish(Control* c) {
    const unsigned index = c->identity & (capacity - 1);
    auto& page = *slot_pages[index / slots_per_page];
    auto& slot = page.slots[index % slots_per_page];
    __atomic_store_n(&slot.control, static_cast<Control*>(nullptr), __ATOMIC_RELEASE);
    if (slot.generation < last_generation)
        page.available[(index % slots_per_page) / 64] |= 1ull << (index % 64);
    refresh_page(index / slots_per_page);
}

void queue_candidate(Control* c) {
    if (c->life != Life::exited || c->reclaimer != Reclaimer::detached || c->references ||
        c->cleanup_queued)
        return;
    c->cleanup_queued = true;
    c->cleanup_next = nullptr;
    if (cleanup_tail)
        cleanup_tail->cleanup_next = c;
    else
        cleanup_head = c;
    cleanup_tail = c;
}

bool publish(Control* c) {
    if (!available_groups)
        return false;
    const auto group = __builtin_ctzll(available_groups);
    const auto index = group * 64 + __builtin_ctzll(available_pages[group]);
    auto* page = slot_pages[index];
    if (!page)
        return false; // Creator prepares missing storage outside registry lock.
    unsigned word = 0;
    while (!page->available[word])
        ++word;
    const auto bit = __builtin_ctzll(page->available[word]);
    const auto offset = word * 64 + bit;
    auto& slot = page->slots[offset];
    page->available[word] &= ~(1ull << bit);
    refresh_page(index);
    c->identity = (++slot.generation << slot_bits) | (index * slots_per_page + offset);
    c->prefix.reserved = index * slots_per_page + offset + 1;
    __atomic_store_n(&slot.control, c, __ATOMIC_RELEASE);
    if (!c->internal)
        ++live;
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    if (live > peak_live)
        peak_live = live;
#endif
    return true;
}

void* mapping(size_t bytes, unsigned protection = PROT_READ | PROT_WRITE, unsigned arena = 0) {
    if (fail_allocation())
        return nullptr;
    const auto p = tunix_syscall6(TU_MMAP, 0, bytes, protection,
                                  MAP_PRIVATE | MAP_ANONYMOUS | arena, uintptr_t(-1), 0);
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    if (p >= 0) {
        mapped_bytes += bytes;
        if (mapped_bytes > peak_mapped_bytes)
            peak_mapped_bytes = mapped_bytes;
    }
#endif
    return p < 0 ? nullptr : reinterpret_cast<void*>(p);
}

void unmap(void* base, size_t bytes, bool tracked = true) {
    if (base && bytes) {
        const auto error = raw(TU_MUNMAP, uintptr_t(base), bytes);
        // Runtime mappings are removed at their allocation boundaries, so no
        // split metadata is needed. Failure indicates a broken ownership contract.
        if (error)
            __builtin_trap();
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
        if (tracked)
            mapped_bytes -= bytes;
#else
        (void)tracked;
#endif
    }
}

// transactions serializes creators, fork and mapping lifetime. Exits can free
// slots while storage is prepared; installing an extra empty page is harmless.
bool prepare_slot() {
    registry.lock();
    if (!slots_initialized) {
        for (auto& group : available_pages)
            group = UINT64_MAX;
        available_groups = UINT64_MAX;
        slots_initialized = true;
    }
    if (!available_groups) {
        registry.unlock();
        return false;
    }
    const auto group = __builtin_ctzll(available_groups);
    const auto index = group * 64 + __builtin_ctzll(available_pages[group]);
    const bool exists = slot_pages[index] != nullptr;
    registry.unlock();
    if (exists)
        return true;
#if TUNIX_SELF_TESTS
    if (stop_slot_growth)
        return false;
#endif
    constexpr size_t bytes = (sizeof(SlotPage) + page - 1) & ~(page - 1);
    auto* storage = static_cast<SlotPage*>(mapping(bytes));
    if (!storage)
        return false;
    for (auto& word : storage->available)
        word = UINT64_MAX;
    registry.lock();
    __atomic_store_n(&slot_pages[index], storage, __ATOMIC_RELEASE);
    registry.unlock();
    return true;
}

Control* allocate_tls() {
    const auto* modules = tunix::tls::modules(*layout);
    size_t alignment = 1;
    for (unsigned i = 0; i < layout->count; ++i)
        if (modules[i].alignment > alignment)
            alignment = modules[i].alignment;
    tunix::tls::Area area;
    if (!area.prepare(layout->extent, sizeof(Control), alignment))
        return nullptr;
    auto* storage = mapping(area.bytes, PROT_READ | PROT_WRITE, TU_MAP_TLS);
    if (!storage)
        return nullptr;
    auto* c = new (reinterpret_cast<void*>(area.pointer(uintptr_t(storage)))) Control{};
    // TLS storage is zero-filled by mmap; the complete TCB owns this mapping.
    c->prefix.self = uintptr_t(c);
    c->stack_guard = __stack_chk_guard;
    c->version = TUNIX_PTHREAD_ABI_VERSION;
    c->bytes = sizeof(Control);
    c->references = 1; // Creator pin; publication can race child retirement.
    c->tls_mapping = storage;
    c->tls_bytes = area.bytes;
    c->tls_layout = layout;
    for (unsigned i = 0; i < layout->count; ++i) {
        const auto& m = modules[i];
        memcpy(reinterpret_cast<void*>(uintptr_t(c) - m.offset),
               reinterpret_cast<const void*>(m.initializer), m.initialized);
    }
    return c;
}

void destroy(Control* c) {
    if (__tunix_loader_thread_discard)
        __tunix_loader_thread_discard(c);
    for (auto* bank : c->extra_keys)
        if (bank)
            free(bank);
    void* tls = c->tls_mapping;
    const size_t bytes = c->tls_bytes;
    unmap(c->stack_mapping, c->stack_bytes);
    unmap(tls, bytes);
}

void complete(Control* c) {
    while (const auto tid = __atomic_load_n(&c->kernel_tid, __ATOMIC_ACQUIRE))
        wait(&c->kernel_tid, tid);
}

[[noreturn]] void thread_exit() {
    raw(TU_EXIT_THREAD, 0);
    __builtin_trap();
}

// Capture before unmasking application signals or entering application code.
// A TCB pin alone cannot stop the kernel from retiring/reusing a numeric TID.
void capture_clock_identity(Control& c) {
    if (raw(TU_CLOCK_REFERENCE, TU_CLOCK_IDENTITY, uintptr_t(&c.clock_target)))
        _exit(127);
    __atomic_store_n(&c.clock_ready, 1u, __ATOMIC_RELEASE);
    wake(&c.clock_ready);
}

int child(void* argument) {
    auto* c = static_cast<Control*>(argument);
    capture_clock_identity(*c);
    raw(TU_SIGPROCMASK, SIG_SETMASK, uintptr_t(&c->signal_mask), 0, sizeof(sigset_t));
    pthread_exit(c->start(c->argument));
}

int reaper(void*) {
    for (;;) {
        __atomic_exchange_n(&reaper_event, 0u, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&stop_worker, __ATOMIC_ACQUIRE))
            thread_exit();
        Control* victim = nullptr;
        registry.lock();
        const bool finished = live == 0;
        if (cleanup_head) {
            reaper_busy = true;
            victim = cleanup_head;
            cleanup_head = victim->cleanup_next;
            if (!cleanup_head)
                cleanup_tail = nullptr;
            ++victim->references;
        }
        registry.unlock();
        if (victim) {
            complete(victim);
            transactions.lock();
            registry.lock();
            unpublish(victim);
            registry.unlock();
            destroy(victim);
            registry.lock();
            reaper_busy = false;
            registry.unlock();
            transactions.unlock();
            continue;
        }
        // A helper never owns process lifetime. Its last stack/TLS are reclaimed
        // by address-space teardown. The last application thread runs exit handlers.
        if (finished)
            thread_exit();
        wait(&reaper_event, 0);
    }
}

long launch(Control* c, void* top, int (*fn)(void*), const tunix_sched_param* scheduling) {
    constexpr int flags = TU_CLONE_VM | TU_CLONE_FILES | TU_CLONE_SIGHAND | TU_CLONE_THREAD |
                          TU_CLONE_SETTLS | TU_CLONE_PARENT_SETTID | TU_CLONE_CHILD_CLEARTID;
    if (fail_allocation())
        return -TU_EAGAIN;
    c->kernel_tid = UINT32_MAX;
    return __tunix_clone_scheduled(fn, top, flags | (scheduling ? TU_CLONE_SCHED : 0), c,
                                   reinterpret_cast<pid_t*>(&c->kernel_tid), c,
                                   reinterpret_cast<pid_t*>(&c->kernel_tid), scheduling);
}

bool allocate_stack(Control* c, const Attribute& a, void*& top) {
    if (a.stack) {
        c->stack_base = a.stack;
        c->usable_bytes = a.size;
        top = reinterpret_cast<void*>((uintptr_t(a.stack) + a.size) & ~uintptr_t(15));
        return true;
    }
    const size_t size = (a.size + page - 1) & ~(page - 1);
    const size_t guard = (a.guard + page - 1) & ~(page - 1);
    c->stack_bytes = size + guard;
    c->stack_mapping = mapping(c->stack_bytes, PROT_NONE, TU_MAP_STACK);
    if (!c->stack_mapping)
        return false;
    const auto bottom = uintptr_t(c->stack_mapping) + guard;
    if (fail_allocation() || raw(TU_MPROTECT, bottom, size, PROT_READ | PROT_WRITE))
        return false;
    c->stack_base = reinterpret_cast<void*>(bottom);
    c->usable_bytes = size;
    top = reinterpret_cast<void*>(bottom + size);
    return true;
}

// Sampled once at exec startup, matching the glibc/NPTL policy. Explicit
// pthread attributes remain independent of later RLIMIT_STACK changes.
size_t default_stack_size = 2 * 1024 * 1024;

Attribute defaults() {
    return {attr_magic, default_stack_size, page, nullptr, PTHREAD_CREATE_JOINABLE};
}

bool attribute(const pthread_attr_t* source, Attribute& a) {
    a = defaults();
    if (source)
        memcpy(&a, source, sizeof(a));
    return (a.inheritance == PTHREAD_INHERIT_SCHED || a.inheritance == PTHREAD_EXPLICIT_SCHED) &&
           a.magic == attr_magic && a.size >= PTHREAD_STACK_MIN && a.size <= SIZE_MAX / 2 &&
           a.guard <= SIZE_MAX / 2 - 2 * page &&
           (!a.stack ||
            (uintptr_t(a.stack) % 16 == 0 && a.size <= UINTPTR_MAX - uintptr_t(a.stack))) &&
           (a.detached == PTHREAD_CREATE_JOINABLE || a.detached == PTHREAD_CREATE_DETACHED);
}

bool ensure_worker() {
    if (worker)
        return true;
    auto* c = allocate_tls();
    if (!c)
        return false;
    void* top;
    if (!allocate_stack(c, defaults(), top)) {
        destroy(c);
        return false;
    }
    constexpr tunix_sched_param ordinary{};
    if (launch(c, top, reaper, &ordinary) < 0) {
        destroy(c);
        return false;
    }
    worker = c;
    return true;
}

void destructors(Control* c) {
    for (unsigned pass = 0; pass < PTHREAD_DESTRUCTOR_ITERATIONS; ++pass) {
        bool called = false;
        for (unsigned bank_index = 0; bank_index < Control::key_banks; ++bank_index) {
            auto* bank = c->key_bank(bank_index);
            if (!bank)
                continue;
            for (unsigned offset = 0; offset < Control::keys_per_bank; ++offset) {
                auto& value = bank[offset];
                const auto* argument = value.value;
                if (!argument)
                    continue;
                const auto& key = keys[bank_index * Control::keys_per_bank + offset];
                registry.lock();
                auto fn =
                    key.identity && key.generation == value.generation ? key.destructor : nullptr;
                value.value = nullptr;
                registry.unlock();
                if (fn) {
                    called = true;
                    fn(const_cast<void*>(argument));
                }
            }
        }
        if (!called)
            break;
    }
}
}

extern "C" void __tunix_environment_startup(char**) __attribute__((weak));
extern "C" void __tunix_stdio_startup() __attribute__((weak));
extern "C" void __tunix_program_startup(char**) __attribute__((weak));

extern "C" void __tunix_auxiliary_startup(const uintptr_t*);
extern "C" void __tunix_robust_startup(uintptr_t);

extern "C" void __tunix_thread_startup(uintptr_t* stack) {
    auto* aux = stack + stack[0] + 2;
    auto** environment = reinterpret_cast<char**>(aux);
    while (*aux)
        ++aux;
    __tunix_auxiliary_startup(aux + 1);
    rlimit stack_limit{};
    if (!raw(TU_GETRLIMIT, RLIMIT_STACK, uintptr_t(&stack_limit)) &&
        stack_limit.rlim_cur != RLIM_INFINITY) {
        const auto minimum = size_t(PTHREAD_STACK_MIN);
        const auto chosen = stack_limit.rlim_cur < minimum ? minimum : stack_limit.rlim_cur;
        // Preserve rounding headroom used by allocate_stack()/attribute().
        default_stack_size = chosen > SIZE_MAX / 2 ? SIZE_MAX / 2 : size_t(chosen);
    }
    for (++aux; *aux; aux += 2) {
        if (*aux == tunix::tls::auxiliary)
            layout = reinterpret_cast<const tunix::tls::LayoutHeader*>(aux[1]);
        if (*aux == TU_AT_ROBUST_UNLOCK_V1)
            __tunix_robust_startup(aux[1]);
    }
    if (!layout || !tunix::tls::valid(*layout))
        _exit(127);
    auto* c = allocate_tls();
    if (!c)
        _exit(127);
    c->references = 0;
    c->life = Life::running;
    c->kernel_tid = gettid();
    capture_clock_identity(*c);
    if (!prepare_slot() || !publish(c))
        _exit(127);
    if (raw(TU_ARCH_PRCTL, 0x1002, uintptr_t(c)) ||
        raw(TU_SET_TID_ADDRESS, uintptr_t(&c->kernel_tid)) < 0)
        _exit(127);
    unmap(reinterpret_cast<void*>(layout->bootstrap), layout->bootstrap_bytes, false);
    if (__tunix_loader_startup)
        __tunix_loader_startup();
    if (__tunix_environment_startup)
        __tunix_environment_startup(environment);
    if (__tunix_program_startup)
        __tunix_program_startup(reinterpret_cast<char**>(stack + 1));
    tunix::sync::initialize_wait();
    if (__tunix_stdio_startup)
        __tunix_stdio_startup();
}

extern "C" tunix::thread::Control* __tunix_loader_current() {
    return current();
}

extern "C" [[gnu::visibility("hidden")]] void __tunix_async_cancel_entry();

static int async_mode(bool armed) {
    return int(-raw(TU_CANCEL_MODE, armed ? uintptr_t(__tunix_async_cancel_entry) : 0));
}

static bool async_enabled(const Control& control) {
    return control.cancel_async && !control.cancel_disabled && !control.cancel_deferred;
}

static int update_cancel_policy(Control& control, bool disabled, bool asynchronous) {
    const bool armed = async_enabled(control);
    const bool was_disabled = control.cancel_disabled;
    const bool was_asynchronous = control.cancel_async;
    control.cancel_disabled = disabled;
    control.cancel_async = asynchronous;
    const bool arm = async_enabled(control);
    if (armed != arm) {
        if (const auto error = async_mode(arm)) {
            control.cancel_disabled = was_disabled;
            control.cancel_async = was_asynchronous;
            return error;
        }
    }
    return 0;
}

long tunix::thread::cancellation_point(long syscall) {
    auto* c = current();
    if (!c || c->cancel_disabled || c->cancel_deferred)
        return syscall;
    if (__atomic_load_n(&c->cancel_pending, __ATOMIC_ACQUIRE))
        return -ECANCELED;
    return syscall | TU_SYSCALL_CANCEL_POINT;
}

tunix::thread::DeferCancellation::DeferCancellation() : control(current()) {
    if (control) {
        if (async_enabled(*control) && async_mode(false))
            __builtin_trap();
        ++control->cancel_deferred;
    }
}

tunix::thread::DeferCancellation::~DeferCancellation() {
    if (control) {
        --control->cancel_deferred;
        if (async_enabled(*control) && async_mode(true))
            __builtin_trap();
    }
}

extern "C" long __tunix_cancel_begin(long syscall) {
    return tunix::thread::cancellation_point(syscall);
}

extern "C" void __tunix_cancel_complete() {
    pthread_testcancel();
}

extern "C" {
uint32_t __tunix_thread_tid() {
    auto* c = current();
    return c ? __atomic_load_n(&c->kernel_tid, __ATOMIC_RELAXED) : 0;
}

pthread_t pthread_self() {
    auto* c = current();
    return c ? c->identity : 0;
}

int pthread_equal(pthread_t a, pthread_t b) {
    return a == b;
}

static int create_thread(pthread_t* result, const pthread_attr_t* attributes, void* (*start)(void*),
                         void* argument, bool internal) {
    Attribute a;
    if (!result || !start || !attribute(attributes, a))
        return EINVAL;
    if (!pthread_self())
        return ENOSYS;
    const auto* scheduling = a.inheritance == PTHREAD_EXPLICIT_SCHED ? &a.scheduling : nullptr;
    if (scheduling &&
        !tunix::scheduling::valid_parameters(scheduling->policy, scheduling->priority))
        return EINVAL;
    // Signals cannot run application handlers on a partially published child.
    sigset_t blocked, previous = 0;
    sigfillset(&blocked);
    const auto mask_error = raw(TU_SIGPROCMASK, SIG_SETMASK, uintptr_t(&blocked),
                                uintptr_t(&previous), sizeof(sigset_t));
    if (mask_error < 0)
        return int(-mask_error);
    transactions.lock();
    const bool had_worker = worker != nullptr;
    auto* c = allocate_tls();
    int error = EAGAIN;
    void* top = nullptr;
    if (c && allocate_stack(c, a, top) && prepare_slot() && ensure_worker()) {
        c->start = start;
        c->argument = argument;
        c->signal_mask = internal ? blocked : previous;
        c->internal = internal;
        c->reclaimer = internal || a.detached ? Reclaimer::detached : Reclaimer::joinable;
        c->life = Life::running;
        registry.lock();
        const bool published = publish(c);
        registry.unlock();
        if (published) {
            const long tid = launch(c, top, child, scheduling);
            if (tid >= 0) {
                *result = c->identity;
                registry.lock();
                __atomic_sub_fetch(&c->references, 1u, __ATOMIC_RELEASE);
                queue_candidate(c);
                registry.unlock();
                wake(&c->references);
                notify_reaper();
                c = nullptr;
                error = 0;
            } else {
                if (tid == -EPERM || tid == -ENOTSUP || tid == -EINVAL)
                    error = int(-tid);
                registry.lock();
                unpublish(c);
                if (!internal)
                    --live;
                registry.unlock();
            }
        }
    }
    if (c)
        destroy(c);
    if (error && worker && !had_worker) {
        // No application clone succeeded and transactions excludes another
        // creator. This new helper has no victims; stop and retire it before
        // rolling back its storage, including a failure at the thread limit.
        __atomic_store_n(&stop_worker, 1u, __ATOMIC_RELEASE);
        notify_reaper();
        complete(worker);
        destroy(worker);
        worker = nullptr;
        __atomic_store_n(&stop_worker, 0u, __ATOMIC_RELEASE);
    }
    transactions.unlock();
    raw(TU_SIGPROCMASK, SIG_SETMASK, uintptr_t(&previous), 0, sizeof(sigset_t));
    return error;
}

int pthread_create(pthread_t* result, const pthread_attr_t* attributes, void* (*start)(void*),
                   void* argument) {
    return create_thread(result, attributes, start, argument, false);
}

[[noreturn]] void pthread_exit(void* result) {
    auto* c = current();
    if (!c)
        thread_exit();
    if (async_enabled(*c) && async_mode(false))
        __builtin_trap();
    c->cancel_disabled = true;
    registry.lock();
    c->life = Life::exiting;
    registry.unlock();
    while (auto* cleanup = c->cleanup) {
        c->cleanup = cleanup->previous;
        cleanup->routine(cleanup->argument);
    }
    __tunix_once_abandon();
    if (__tunix_loader_thread_exit)
        __tunix_loader_thread_exit(c);
    destructors(c);
    // A pthread-key destructor may have instantiated a thread-local object.
    if (__tunix_loader_thread_exit)
        __tunix_loader_thread_exit(c);
    // No thread-key callbacks after publication. Completion remains the kernel's
    // release store after both ordinary execution and shadow retirement.
    sigset_t blocked;
    sigfillset(&blocked);
    raw(TU_SIGPROCMASK, SIG_SETMASK, uintptr_t(&blocked), 0, sizeof(sigset_t));
    registry.lock();
    c->result = result;
    c->life = Life::exited;
    const bool last = !c->internal && --live == 0;
    queue_candidate(c);
    registry.unlock();
    notify_reaper();
    // POSIX last-thread termination runs process exit handlers. Raw clone
    // threads are outside libc's application-thread accounting contract.
    if (last)
        exit(0);
    thread_exit();
}

// Pin only while obtaining the identity. The syscall can run a user signal
// handler before returning. A handler that exits must not strand a libc pin.
static long thread_request(pthread_t id, long operation, uint64_t argument,
                           tunix_clock_target* requested_target = nullptr) {
    registry.lock();
    auto* c = lookup(id);
    if (!c || c->life == Life::exiting || c->life == Life::exited) {
        registry.unlock();
        return -ESRCH;
    }
    __atomic_add_fetch(&c->references, 1u, __ATOMIC_RELAXED);
    registry.unlock();
    while (!__atomic_load_n(&c->clock_ready, __ATOMIC_ACQUIRE))
        wait(&c->clock_ready, 0);
    const auto target = c->clock_target;
    registry.lock();
    const bool already_exiting = c->life == Life::exiting || c->life == Life::exited;
    if (operation == TU_THREAD_CANCEL && !already_exiting)
        __atomic_store_n(&c->cancel_pending, 1u, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&c->references, 1u, __ATOMIC_RELEASE);
    wake(&c->references);
    queue_candidate(c);
    registry.unlock();
    notify_reaper();
    if (requested_target) {
        *requested_target = target;
        return raw(operation, argument, uintptr_t(requested_target));
    }
    if (operation == TU_THREAD_CANCEL) {
        if (already_exiting)
            return -ESRCH;
        const auto result = raw(operation, uintptr_t(&target));
        // A userspace checkpoint can honor the request before the wake
        // reaches the kernel. The mirrored request already took effect.
        return result == -ESRCH ? 0 : result;
    }
    if (operation == TU_THREAD_SIGNAL)
        return raw(operation, uintptr_t(&target), argument);
    return raw(operation, argument, uintptr_t(&target));
}

int pthread_setaffinity_np(pthread_t id, size_t bytes, const cpu_set_t* set) {
    if (!bytes || bytes % sizeof(uint64_t) || !set)
        return EINVAL;
    tunix_thread_affinity_words request{{}, uintptr_t(set), bytes};
    return int(-thread_request(id, TU_THREAD_AFFINITY, TU_AFFINITY_SET_WORDS, &request.target));
}

int pthread_getaffinity_np(pthread_t id, size_t bytes, cpu_set_t* set) {
    if (!bytes || bytes % sizeof(uint64_t) || !set)
        return EINVAL;
    tunix_thread_affinity_words request{{}, uintptr_t(set), bytes};
    const auto filled =
        thread_request(id, TU_THREAD_AFFINITY, TU_AFFINITY_GET_WORDS, &request.target);
    if (filled < 0)
        return int(-filled);
    if (size_t(filled) < bytes)
        memset(reinterpret_cast<char*>(set) + filled, 0, bytes - filled);
    return 0;
}

static long schedule_request(pthread_t id, long operation, tunix_thread_schedule& request) {
    if (id && id == pthread_self())
        return raw(TU_THREAD_SCHEDULE, operation, uintptr_t(&request));
    return thread_request(id, TU_THREAD_SCHEDULE, operation, &request.target);
}

int pthread_getschedparam(pthread_t id, int* policy, sched_param* param) {
    if (!policy || !param)
        return EINVAL;
    tunix_thread_schedule request{};
    if (const auto error = schedule_request(id, TU_SCHED_GET, request))
        return int(-error);
    *policy = request.parameters.policy;
    param->sched_priority = request.parameters.priority;
    return 0;
}

int pthread_setschedprio(pthread_t id, int priority) {
    tunix_thread_schedule request{{}, {0, priority}};
    return int(-schedule_request(id, TU_SCHED_SET_PRIORITY, request));
}

int pthread_setschedparam(pthread_t id, int policy, const sched_param* param) {
    if (!param)
        return EINVAL;
    tunix_thread_schedule request{{}, {policy, param->sched_priority}};
    return int(-schedule_request(id, TU_SCHED_SET, request));
}

int pthread_getcpuclockid(pthread_t id, clockid_t* result) {
    if (!result)
        return EINVAL;
    const auto value = thread_request(id, TU_CLOCK_REFERENCE, TU_CLOCK_LOOKUP);
    if (value < 0)
        return int(-value);
    *result = int(value);
    return 0;
}

int pthread_kill(pthread_t id, int signo) {
    if (signo < 0 || signo >= NSIG)
        return EINVAL;
    return int(-thread_request(id, TU_THREAD_SIGNAL, signo));
}

int pthread_cancel(pthread_t id) {
    DeferCancellation guard;
    return int(-thread_request(id, TU_THREAD_CANCEL, 0));
}

int pthread_setcancelstate(int state, int* previous) {
    if (state != PTHREAD_CANCEL_ENABLE && state != PTHREAD_CANCEL_DISABLE)
        return EINVAL;
    auto* c = current();
    if (!c)
        return ENOTSUP;
    if (previous)
        *previous = c->cancel_disabled ? PTHREAD_CANCEL_DISABLE : PTHREAD_CANCEL_ENABLE;
    return update_cancel_policy(*c, state == PTHREAD_CANCEL_DISABLE, c->cancel_async);
}

int pthread_setcanceltype(int type, int* previous) {
    if (type != PTHREAD_CANCEL_DEFERRED && type != PTHREAD_CANCEL_ASYNCHRONOUS)
        return EINVAL;
    auto* c = current();
    if (!c)
        return ENOTSUP;
    if (previous)
        *previous = c->cancel_async ? PTHREAD_CANCEL_ASYNCHRONOUS : PTHREAD_CANCEL_DEFERRED;
    return update_cancel_policy(*c, c->cancel_disabled, type == PTHREAD_CANCEL_ASYNCHRONOUS);
}

[[noreturn, gnu::visibility("hidden")]] void __tunix_async_cancel() {
    auto* c = current();
    if (!c)
        thread_exit();
    // The kernel has already disarmed delivery. Cleanup runs with cancellation
    // disabled on the same pthread, including its ordinary and shadow stacks.
    c->cancel_disabled = true;
    pthread_exit(PTHREAD_CANCELED);
}

void pthread_testcancel() {
    if (tunix::thread::cancellation_point(0) < 0)
        pthread_exit(PTHREAD_CANCELED);
}

void __tunix_cleanup_push(__tunix_cleanup_frame* frame, void (*routine)(void*), void* argument) {
    auto* c = current();
    *frame = {routine, argument, c ? c->cleanup : nullptr};
    if (c)
        c->cleanup = frame;
}

void __tunix_cleanup_pop(__tunix_cleanup_frame* frame, int execute) {
    if (auto* c = current())
        c->cleanup = frame->previous;
    if (execute)
        frame->routine(frame->argument);
}

static int wait_join_completion(Control& c) {
    using namespace tunix::sync;
    while (const auto tid = __atomic_load_n(&c.kernel_tid, __ATOMIC_ACQUIRE)) {
        const auto error =
            park(&c.kernel_tid, tid, nullptr, false, CLOCK_MONOTONIC, Cancellation::deferred);
        if (error && error != EAGAIN && error != EINTR)
            return error;
    }
    while (const auto references = __atomic_load_n(&c.references, __ATOMIC_ACQUIRE)) {
        if (references == 1)
            break;
        const auto error = park(&c.references, references, nullptr, false, CLOCK_MONOTONIC,
                                Cancellation::deferred);
        if (error && error != EAGAIN && error != EINTR)
            return error;
    }
    return 0;
}

int pthread_join(pthread_t id, void** result) {
    pthread_testcancel();
    registry.lock();
    auto* c = lookup(id);
    int error = !c                                    ? ESRCH
                : c == current()                      ? EDEADLK
                : c->reclaimer != Reclaimer::joinable ? EINVAL
                                                      : 0;
    if (!error) {
        c->reclaimer = Reclaimer::join_claimed;
        __atomic_add_fetch(&c->references, 1u, __ATOMIC_RELAXED);
    }
    registry.unlock();
    if (error)
        return error;
    if (const auto waiting_error = wait_join_completion(*c)) {
        registry.lock();
        c->reclaimer = Reclaimer::joinable;
        __atomic_sub_fetch(&c->references, 1u, __ATOMIC_RELEASE);
        registry.unlock();
        if (waiting_error == ECANCELED)
            pthread_exit(PTHREAD_CANCELED);
        return waiting_error;
    }
    if (result)
        *result = c->result;
    transactions.lock();
    registry.lock();
    unpublish(c);
    registry.unlock();
    destroy(c);
    transactions.unlock();
    return 0;
}

int pthread_detach(pthread_t id) {
    registry.lock();
    auto* c = lookup(id);
    const int error = !c ? ESRCH : c->reclaimer != Reclaimer::joinable ? EINVAL : 0;
    if (!error) {
        c->reclaimer = Reclaimer::detached;
        queue_candidate(c);
    }
    registry.unlock();
    if (!error)
        notify_reaper();
    return error;
}

int pthread_getattr_np(pthread_t id, pthread_attr_t* out) {
    if (!out)
        return EINVAL;
    Attribute value = defaults();
    registry.lock();
    const auto* c = lookup(id);
    if (!c || c->life != Life::running) {
        registry.unlock();
        return ESRCH;
    }
    value.detached = c->reclaimer == Reclaimer::detached;
    value.stack = c->stack_base;
    value.size = c->usable_bytes;
    value.guard = c->stack_mapping ? c->stack_bytes - value.size : 0;
    registry.unlock();

    // A moving guard and RLIMIT_STACK determine growth of the initial
    // thread. Neither the startup argument pointer nor a default size does.
    if (!value.size) {
        tunix_stack_extent extent;
        if (auto result = raw(TU_ARCH_PRCTL, TU_ARCH_MAIN_STACK, uintptr_t(&extent)))
            return int(-result);
        value.stack = reinterpret_cast<void*>(extent.base);
        value.size = extent.bytes;
    }
    sched_param param{};
    if (auto error = pthread_getschedparam(id, &value.scheduling.policy, &param))
        return error;
    value.scheduling.priority = param.sched_priority;
    memset(out, 0, sizeof(*out));
    memcpy(out, &value, sizeof(value));
    return 0;
}

int pthread_attr_init(pthread_attr_t* a) {
    if (!a)
        return EINVAL;
    memset(a, 0, sizeof(*a));
    const auto value = defaults();
    memcpy(a, &value, sizeof(value));
    return 0;
}

int pthread_attr_destroy(pthread_attr_t* a) {
    Attribute value;
    if (!a || !attribute(a, value))
        return EINVAL;
    memset(a, 0, sizeof(*a));
    return 0;
}

#define ATTRIBUTE_GET(name, type, field)                                                           \
    int pthread_attr_get##name(const pthread_attr_t* a, type* out) {                               \
        Attribute v;                                                                               \
        if (!a || !out || !attribute(a, v))                                                        \
            return EINVAL;                                                                         \
        *out = v.field;                                                                            \
        return 0;                                                                                  \
    }
#define ATTRIBUTE_SET(name, type, field)                                                           \
    int pthread_attr_set##name(pthread_attr_t* a, type in) {                                       \
        Attribute v;                                                                               \
        if (!a || !attribute(a, v))                                                                \
            return EINVAL;                                                                         \
        v.field = in;                                                                              \
        pthread_attr_t candidate{};                                                                \
        memcpy(&candidate, &v, sizeof(v));                                                         \
        if (!attribute(&candidate, v))                                                             \
            return EINVAL;                                                                         \
        memcpy(a, &v, sizeof(v));                                                                  \
        return 0;                                                                                  \
    }
ATTRIBUTE_GET(inheritsched, int, inheritance)
ATTRIBUTE_SET(inheritsched, int, inheritance)
ATTRIBUTE_GET(detachstate, int, detached)
ATTRIBUTE_SET(detachstate, int, detached)
ATTRIBUTE_GET(stacksize, size_t, size)
ATTRIBUTE_SET(stacksize, size_t, size)
ATTRIBUTE_GET(guardsize, size_t, guard)
ATTRIBUTE_SET(guardsize, size_t, guard)
#undef ATTRIBUTE_GET
#undef ATTRIBUTE_SET

int pthread_attr_getschedpolicy(const pthread_attr_t* a, int* policy) {
    Attribute v;
    if (!a || !policy || !attribute(a, v))
        return EINVAL;
    *policy = v.scheduling.policy;
    return 0;
}

int pthread_attr_setschedpolicy(pthread_attr_t* a, int policy) {
    Attribute v;
    if (!a || !attribute(a, v) || !tunix::scheduling::valid_policy(policy))
        return EINVAL;
    v.scheduling.policy = policy;
    memcpy(a, &v, sizeof(v));
    return 0;
}

int pthread_attr_getschedparam(const pthread_attr_t* a, sched_param* param) {
    Attribute v;
    if (!a || !param || !attribute(a, v))
        return EINVAL;
    param->sched_priority = v.scheduling.priority;
    return 0;
}

int pthread_attr_setschedparam(pthread_attr_t* a, const sched_param* param) {
    Attribute v;
    if (!a || !param || !attribute(a, v) ||
        !tunix::scheduling::valid_parameters(v.scheduling.policy, param->sched_priority))
        return EINVAL;
    v.scheduling.priority = param->sched_priority;
    memcpy(a, &v, sizeof(v));
    return 0;
}

int pthread_attr_getscope(const pthread_attr_t* a, int* scope) {
    Attribute v;
    if (!a || !scope || !attribute(a, v))
        return EINVAL;
    *scope = PTHREAD_SCOPE_SYSTEM;
    return 0;
}

int pthread_attr_setscope(pthread_attr_t* a, int scope) {
    Attribute v;
    if (!a || !attribute(a, v))
        return EINVAL;
    return scope == PTHREAD_SCOPE_PROCESS ? ENOTSUP : scope == PTHREAD_SCOPE_SYSTEM ? 0 : EINVAL;
}

int pthread_attr_setstack(pthread_attr_t* a, void* stack, size_t size) {
    Attribute v;
    if (!a || !stack || !attribute(a, v))
        return EINVAL;
    v.stack = stack;
    v.size = size;
    pthread_attr_t candidate{};
    memcpy(&candidate, &v, sizeof(v));
    if (!attribute(&candidate, v))
        return EINVAL;
    memcpy(a, &v, sizeof(v));
    return 0;
}

int pthread_attr_getstack(const pthread_attr_t* a, void** stack, size_t* size) {
    Attribute v;
    if (!a || !stack || !size || !attribute(a, v))
        return EINVAL;
    *stack = v.stack;
    *size = v.size;
    return 0;
}

int pthread_key_create(pthread_key_t* result, void (*destructor)(void*)) {
    if (!result)
        return EINVAL;
    registry.lock();
    for (unsigned i = 0; i < key_capacity; ++i) {
        auto& k = keys[i];
        if (!k.identity && k.generation < last_key_generation) {
            k.destructor = destructor;
            *result = ++k.generation * key_capacity + i;
            __atomic_store_n(&k.identity, *result, __ATOMIC_RELEASE);
            registry.unlock();
            return 0;
        }
    }
    registry.unlock();
    return EAGAIN;
}

int pthread_key_delete(pthread_key_t id) {
    const auto i = id % key_capacity;
    registry.lock();
    const bool valid = id && keys[i].identity == id;
    if (valid)
        __atomic_store_n(&keys[i].identity, uint64_t(0), __ATOMIC_RELEASE);
    registry.unlock();
    return valid ? 0 : EINVAL;
}

int pthread_setspecific(pthread_key_t id, const void* value) {
    const auto i = id % key_capacity;
    auto* c = current();
    if (!c || !id || __atomic_load_n(&keys[i].identity, __ATOMIC_ACQUIRE) != id)
        return EINVAL;
    const auto bank_index = i / Control::keys_per_bank;
    auto* bank = c->key_bank(bank_index);
    if (!bank) {
        if (!value)
            return 0;
        const int saved_errno = errno;
        bank = static_cast<Control::Specific*>(calloc(Control::keys_per_bank, sizeof(*bank)));
        errno = saved_errno;
        if (!bank)
            return ENOMEM;
        c->extra_keys[bank_index - 1] = bank;
    }
    bank[i % Control::keys_per_bank] = {id / key_capacity, value};
    return 0;
}

void* pthread_getspecific(pthread_key_t id) {
    const auto i = id % key_capacity;
    auto* c = current();
    if (!c || !id || __atomic_load_n(&keys[i].identity, __ATOMIC_ACQUIRE) != id)
        return nullptr;
    const auto* bank = c->key_bank(i / Control::keys_per_bank);
    if (!bank)
        return nullptr;
    const auto& value = bank[i % Control::keys_per_bank];
    return value.generation == id / key_capacity ? const_cast<void*>(value.value) : nullptr;
}
}

// Called after user prepare handlers and before the syscall wrapper locks once,
// atexit and atfork state. Raw clone children are not treated as full TCBs.
extern "C" void __tunix_thread_prefork() {
    transactions.lock();
    registry.lock();
}

extern "C" void __tunix_thread_postfork(long result) {
    if (result != 0) {
        registry.unlock();
        transactions.unlock();
        return;
    }
    auto* survivor = current();
    cleanup_head = cleanup_tail = nullptr;
    for (unsigned index = 0; index < page_count; ++index) {
        auto* page = slot_pages[index];
        if (!page)
            continue;
        for (auto& word : page->available)
            word = 0;
        for (unsigned i = 0; i < slots_per_page; ++i) {
            auto& slot = page->slots[i];
            if (slot.control && slot.control != survivor)
                destroy(slot.control);
            slot.control = nullptr;
            if (slot.generation < last_generation)
                page->available[i / 64] |= 1ull << (i % 64);
        }
        refresh_page(index);
    }
    if (worker)
        destroy(worker);
    worker = nullptr;
    stop_worker = 0;
    live = 0;
    reaper_event = 0;
    reaper_busy = false;
    registry.state = transactions.state = 0;
    if (survivor) {
        survivor->references = 0;
        survivor->life = Life::running;
        if (survivor->reclaimer == Reclaimer::join_claimed)
            survivor->reclaimer = Reclaimer::joinable;
        survivor->kernel_tid = gettid();
        survivor->cancel_pending = 0;
        capture_clock_identity(*survivor);
        // POSIX preserves the calling thread's identity across fork. All other
        // slots retain their generation counters so vanished identities stay stale.
        const unsigned index = survivor->identity & (capacity - 1);
        __atomic_store_n(&slot_at(index)->control, survivor, __ATOMIC_RELEASE);
        slot_pages[index / slots_per_page]->available[(index % slots_per_page) / 64] &=
            ~(1ull << (index % 64));
        refresh_page(index / slots_per_page);
        survivor->cleanup_queued = false;
        survivor->cleanup_next = nullptr;
        live = 1;
        raw(TU_SET_TID_ADDRESS, uintptr_t(&survivor->kernel_tid));
    }
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    peak_live = live;
    peak_mapped_bytes = mapped_bytes;
#endif
}

#if TUNIX_SELF_TESTS
// Test-only observation does not reclaim anything: detached reclamation must
// progress while the application uses only nanosleep and this snapshot.
// Isolated-child test: exercise the final legal generation and permanent
// exhaustion without billions of create/delete cycles or production hooks.
extern "C" void __tunix_thread_generation_boundary() {
    transactions.lock();
    registry.lock();
    bool first = true;
    stop_slot_growth = true;
    for (unsigned index = 0; index < page_count; ++index) {
        auto* page = slot_pages[index];
        if (!page)
            continue;
        for (auto& word : page->available)
            word = 0;
        for (unsigned i = 0; i < slots_per_page; ++i) {
            auto& slot = page->slots[i];
            if (!slot.control) {
                slot.generation = last_generation - (first ? 1 : 0);
                if (first)
                    page->available[i / 64] |= 1ull << (i % 64);
                first = false;
            }
        }
        refresh_page(index);
    }
    first = true;
    for (auto& key : keys) {
        if (!key.identity) {
            key.generation = last_key_generation - (first ? 1 : 0);
            first = false;
        }
    }
    registry.unlock();
    transactions.unlock();
}

extern "C" size_t __tunix_thread_storage(int fail_after) {
    transactions.lock();
    allocation_failure = fail_after;
    const auto bytes = mapped_bytes;
    transactions.unlock();
    return bytes;
}
#endif

#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
extern "C" void tunix_thread_runtime_stats(tunix_runtime_stats* out) {
    transactions.lock();
    registry.lock();
    *out = {mapped_bytes, peak_mapped_bytes, live, peak_live};
    registry.unlock();
    transactions.unlock();
}
#endif

// The helper is a real kernel task, so it must retire before a process-wide
// context switch or ceiling reduction. Application threads are never stopped here.
static long context_enter(long operation, uintptr_t a, uintptr_t b, uintptr_t c = 0,
                          uintptr_t d = 0) {
    sigset_t blocked, previous;
    sigfillset(&blocked);
    raw(TU_SIGPROCMASK, SIG_SETMASK, uintptr_t(&blocked), uintptr_t(&previous), sizeof(sigset_t));
    for (;;) {
        transactions.lock();
        registry.lock();
        if (live > 1) {
            registry.unlock();
            transactions.unlock();
            raw(TU_SIGPROCMASK, SIG_SETMASK, uintptr_t(&previous), 0, sizeof(sigset_t));
            return -TU_EBUSY;
        }
        const bool draining = reaper_busy || cleanup_head;
        registry.unlock();
        if (!draining)
            break;
        transactions.unlock();
        raw(TU_YIELD);
    }
    if (worker) {
        __atomic_store_n(&stop_worker, 1u, __ATOMIC_RELEASE);
        notify_reaper();
        complete(worker);
        destroy(worker);
        worker = nullptr;
        __atomic_store_n(&stop_worker, 0u, __ATOMIC_RELEASE);
    }
    // The kernel can distinguish a live raw clone from an unlinked task
    // completing its final futex wake. Only the former is a real EBUSY.
    const long result = raw(operation, a, b, c, d);
    transactions.unlock();
    raw(TU_SIGPROCMASK, SIG_SETMASK, uintptr_t(&previous), 0, sizeof(sigset_t));
    return result;
}

extern "C" long __tunix_thread_namespace_enter(int fd) {
    return context_enter(TU_NAMESPACE, TU_NS_ENTER, fd);
}

extern "C" long __tunix_thread_network_enter(int fd) {
    return context_enter(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET, 4, 0, fd);
}

extern "C" long __tunix_thread_confine(uint64_t allowed) {
    return context_enter(TU_CONFINEMENT, TU_CONFINEMENT_LIMIT, allowed);
}

int tunix::thread::create_helper(void* (*start)(void*), void* argument) {
    pthread_t ignored;
    return create_thread(&ignored, nullptr, start, argument, true);
}

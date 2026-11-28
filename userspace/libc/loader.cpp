#include <tunix.h>
#include <string.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <dlfcn.h>
#include <tunix/service.h>
#include <tunix/loader_handoff.hpp>
#include "thread_internal.hpp"
#include "../ldso/load.hpp"
#include "../ldso/relocation.hpp"
#include "../ldso/protection.hpp"
#include "../ldso/callbacks.hpp"
#include "../ldso/registry.hpp"

extern "C" tunix::thread::Control* __tunix_loader_current();
extern "C" void* __tls_get_addr(const size_t*);
extern "C" void __tunix_adapters_prefork();
extern "C" void __tunix_adapters_postfork(long);

namespace {
using namespace tunix::loader;
using tunix::thread::Control;
Registry registry;
Object objects[Registry::capacity];
Callbacks initializers[Registry::capacity], finalizers[Registry::capacity];
bool global[Registry::capacity]{};
unsigned startup_count;
uint64_t published_tls[Registry::capacity]{};

uint64_t tls_identity(unsigned slot) {
    return slot < startup_count ? slot + 1 : (registry.module(slot).identity << 6) | slot;
}

uint64_t declared[Registry::capacity]{};
pid_t owner_pid;
uint32_t gate, changes;
bool initialized, finishing;
thread_local bool in_resolver;
void finish_process();

// The loader lock never covers application constructors/finalizers. Futex
// publication also lets unrelated callers wait for a constructing incarnation.
void lock() {
    while (__atomic_exchange_n(&gate, 1u, __ATOMIC_ACQUIRE))
        tunix_syscall6(TU_FUTEX, uintptr_t(&gate), TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 1, 0, 0, 0);
}

void unlock() {
    __atomic_store_n(&gate, 0u, __ATOMIC_RELEASE);
    tunix_syscall6(TU_FUTEX, uintptr_t(&gate), TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, 1, 0, 0, 0);
}

void changed() {
    __atomic_add_fetch(&changes, 1u, __ATOMIC_RELEASE);
    tunix_syscall6(TU_FUTEX, uintptr_t(&changes), TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, INT32_MAX, 0, 0,
                   0);
}

void await_change() {
    const auto expected = __atomic_load_n(&changes, __ATOMIC_ACQUIRE);
    unlock();
    tunix_syscall6(TU_FUTEX, uintptr_t(&changes), TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, expected, 0, 0,
                   0);
    lock();
}

Control* caller() {
    return __tunix_loader_current();
}

void error(const char* message) {
    if (auto* c = caller())
        c->loader_error = message;
}

uint64_t self() {
    return pthread_self();
}

uint64_t bit(unsigned i) {
    return uint64_t(1) << i;
}

int named(const char* text) {
    for (unsigned i = 1; i < Registry::capacity; ++i)
        if (registry.module(i).phase != Registry::Phase::empty && !strcmp(dependency_name(objects[i]), text))
            return int(i);
    return -1;
}

bool initialize() {
    if (initialized)
        return owner_pid == getpid();
    const auto* graph = reinterpret_cast<const HandoffHeader*>(getauxval(auxiliary));
    const auto* startup = handoff_objects(graph);
    if (!startup) {
        error("runtime loading requires the native dynamic interpreter");
        return false;
    }
    if (graph->count > Registry::capacity) {
        error("startup graph exceeds runtime loader capacity");
        return false;
    }
    // Validate all imported edges before reserving slots or registering exit
    // work. A rejected handoff must not poison a later loader call.
    uint64_t startup_edges[Registry::capacity]{};
    for (unsigned i = 0; i < graph->count; ++i) {
        const auto& object = startup[i];
        for (size_t j = 0; j < object.dynamic_count && object.dynamic[j].tag; ++j) {
            const auto& entry = object.dynamic[j];
            if (entry.tag != 1)
                continue;
            const auto* dependency = name(object, entry.value);
            int target = -1;
            if (dependency)
                for (unsigned k = 1; k < graph->count; ++k)
                    if (!strcmp(dependency_name(startup[k]), dependency)) {
                        target = int(k);
                        break;
                    }
            if (target < 0) {
                error("startup dependency handoff");
                return false;
            }
            startup_edges[i] |= bit(target);
        }
    }
    if (atexit(finish_process)) {
        error("exit callback capacity exhausted");
        return false;
    }
    __atomic_store_n(&owner_pid, getpid(), __ATOMIC_RELEASE);
    startup_count = graph->count;
    for (unsigned i = 0; i < startup_count; ++i) {
        if (registry.reserve(self(), true) != int(i))
            _exit(127);
        objects[i] = startup[i];
        declared[i] = startup_edges[i];
        registry.module(i).phase = Registry::Phase::initializing;
        if (!registry.ready(i))
            _exit(127);
        global[i] = true;
        __atomic_store_n(&published_tls[i], uint64_t(i + 1), __ATOMIC_RELEASE);
    }
    initialized = true;
    return true;
}

bool allowed() {
    if (in_resolver) {
        error("loader reentry from IFUNC resolver");
        return false;
    }
    if (!caller())
        return false;
    if (tunix_service_role() != TU_ROLE_NONE) {
        error("active service roles cannot load libraries");
        return false;
    }
    if (__atomic_load_n(&owner_pid, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&owner_pid, __ATOMIC_RELAXED) != getpid()) {
        error("shared-address-space process has no independent loader");
        return false;
    }
    return true;
}

void release_image(unsigned i) {
    auto& object = objects[i];
    __atomic_store_n(&published_tls[i], uint64_t(0), __ATOMIC_RELEASE);
    munmap(reinterpret_cast<void*>(object.base), object.mapped_bytes);
    munmap(const_cast<Phdr*>(object.phdr), header_bytes(object.count, object.extended_name_bytes));
    object = {};
    initializers[i] = finalizers[i] = {};
    global[i] = false;
    declared[i] = 0;
}

// Called with the gate held; retain the selected module and dependencies while
// invoking its finalizers without the gate. Applications quiesce exported calls.
void reclaim() {
    const auto live = registry.reachable();
    uint64_t retiring = 0;
    for (unsigned i = 0; i < Registry::capacity; ++i)
        if (registry.module(i).phase == Registry::Phase::ready && !(live & bit(i))) {
            retiring |= bit(i);
            registry.module(i).phase = Registry::Phase::finalizing;
            registry.module(i).owner = self();
        }
    auto pending = retiring;
    while (pending) {
        int selected = -1;
        for (unsigned i = 0; i < Registry::capacity; ++i)
            if ((pending & bit(i)) && (selected < 0 || registry.module(i).initialized >
                                                           registry.module(selected).initialized))
                selected = int(i);
        const auto calls = finalizers[selected];
        unlock();
        invoke(calls, true);
        lock();
        pending &= ~bit(selected);
    }
    // Keep the entire unreachable set mapped through every finalizer: symbol
    // bindings can introduce provider cycles beyond acyclic DT_NEEDED edges.
    for (unsigned i = 0; i < Registry::capacity; ++i)
        if (retiring & bit(i)) {
            const auto identity = registry.module(i).identity;
            release_image(i);
            if (!registry.retire(i, identity))
                _exit(127);
        }
    if (retiring)
        changed();
}

void finish_process() {
    lock();
    finishing = true;
    uint64_t pending = 0;
    for (unsigned i = startup_count; i < Registry::capacity; ++i)
        if (registry.module(i).phase == Registry::Phase::ready) {
            pending |= bit(i);
            registry.module(i).phase = Registry::Phase::finalizing;
            registry.module(i).owner = self();
        }
    while (pending) {
        int selected = -1;
        for (unsigned i = 0; i < Registry::capacity; ++i)
            if ((pending & bit(i)) && (selected < 0 || registry.module(i).initialized >
                                                           registry.module(selected).initialized))
                selected = int(i);
        const auto calls = finalizers[selected];
        unlock();
        invoke(calls, true);
        lock();
        pending &= ~bit(selected);
    }
    // Process exit runs finalizers even for handles still open. Keep mappings
    // until kernel teardown; another application thread may still be retiring.
    unlock();
}

uint64_t public_scope() {
    uint64_t result = 0;
    for (unsigned i = 0; i < Registry::capacity; ++i)
        if (global[i] && registry.module(i).phase != Registry::Phase::empty &&
            registry.module(i).phase != Registry::Phase::finalizing &&
            (registry.module(i).phase == Registry::Phase::ready ||
             registry.module(i).owner == self()))
            result |= bit(i);
    return result;
}

uint64_t search_closure(uint64_t roots) {
    for (;;) {
        auto next = roots;
        for (unsigned i = 0; i < Registry::capacity; ++i)
            if (roots & bit(i))
                next |= declared[i];
        if (next == roots)
            return roots;
        roots = next;
    }
}

// The loader gate pins this graph throughout resolution. Resolvers cannot
// reenter loader operations; their selected code becomes a lifetime edge.
bool invoke_indirect(unsigned source, uint64_t scope, uintptr_t resolver, uintptr_t& result,
                     const char*& reason) {
    bool executable = false;
    for (unsigned i = 0; i < Registry::capacity; ++i)
        if ((scope & bit(i)) && range(objects[i], resolver, 1, 5))
            executable = true;
    if (!executable || in_resolver) {
        reason = "IFUNC resolver bounds or recursion";
        return false;
    }
    in_resolver = true;
    result = reinterpret_cast<uintptr_t (*)()>(resolver)();
    in_resolver = false;
    for (unsigned i = 0; i < Registry::capacity; ++i)
        if ((scope & bit(i)) && range(objects[i], result, 1, 5)) {
            if (source != i)
                registry.module(source).dependencies |= bit(i);
            return true;
        }
    reason = "IFUNC implementation bounds";
    return false;
}

bool find_symbol(unsigned source, unsigned index, uint64_t scope, Definition& result,
                 const char*& reason) {
    auto& from = objects[source];
    if (index >= from.symbol_count) {
        reason = "symbol index";
        return false;
    }
    const auto& requested = from.symbols[index];
    if (requested.section && (!(requested.info >> 4) || (requested.other & 3)))
        return definition(from, requested, tls_identity(source), source < startup_count, result);
    const auto* text = name(from, requested.name);
    if (!text) {
        reason = "symbol name";
        return false;
    }
    if (!strcmp(text, "__tls_get_addr")) {
        result.value = uintptr_t(__tls_get_addr);
        return true;
    }
    for (unsigned i = 0; i < Registry::capacity; ++i)
        if (scope & bit(i)) {
            const auto& object = objects[i];
            for (size_t j = 1; j < object.symbol_count; ++j) {
                const auto& symbol = object.symbols[j];
                const auto* candidate = name(object, symbol.name);
                if (!candidate) {
                    reason = "symbol name";
                    return false;
                }
                if (symbol.section && (symbol.info >> 4) && !(symbol.other & 3) &&
                    !strcmp(text, candidate)) {
                    if (!definition(object, symbol, tls_identity(i), i < startup_count, result)) {
                        reason = "symbol definition bounds";
                        return false;
                    }
                    // Resolved addresses create a real provider lifetime edge.
                    if (source != i)
                        registry.module(source).dependencies |= bit(i);
                    return true;
                }
            }
        }
    if ((requested.info >> 4) == 2) {
        result = {};
        return true;
    }
    reason = "unresolved symbol";
    return false;
}

bool stage(const char* text, uint64_t& created, int& result, const char*& reason,
           bool explicit_path = false) {
    result = named(text);
    if (result >= 0) {
        const auto& m = registry.module(result);
        if (m.phase == Registry::Phase::finalizing ||
            (m.phase == Registry::Phase::initializing && m.owner != self())) {
            reason = "dependency is changing";
            return false;
        }
        return true;
    }
    result = registry.reserve(self());
    if (result < 0) {
        reason = "module capacity exhausted";
        return false;
    }
    created |= bit(result);
    if (registry.module(result).identity > (UINT64_MAX >> 6)) {
        reason = "TLS identity exhausted";
        return false;
    }
    // Runtime global-dynamic TLS does not change the fixed startup offsets.
    size_t extent = 0;
    if (!load(text, objects[result], extent, reason, explicit_path))
        return false;
    const auto& object = objects[result];
    for (size_t j = 0; j < object.dynamic_count && object.dynamic[j].tag; ++j) {
        if (object.dynamic[j].tag != 1)
            continue;
        const auto* dependency = name(object, object.dynamic[j].value);
        int target;
        if (!dependency) {
            reason = "dependency name";
            return false;
        }
        if (!stage(dependency, created, target, reason) || !registry.depend(result, target))
            return false;
        declared[result] |= bit(target);
    }
    return true;
}

void rollback(uint64_t created) {
    for (unsigned i = 0; i < Registry::capacity; ++i)
        if (created & bit(i)) {
            const auto identity = registry.module(i).identity;
            if (objects[i].base)
                release_image(i);
            if (!registry.retire(i, identity))
                _exit(127);
        }
}

struct ThreadData {
    struct Block {
        uint64_t identity;
        void* memory;
        size_t bytes;
        void* mapping;
    } blocks[Registry::capacity]{};

    struct Destructor {
        void (*function)(void*);
        void* argument;
        unsigned slot;
        uint64_t identity;
        Destructor* next;
    };

    Destructor* destructors{};

    Destructor pop_destructor() {
        auto* record = destructors;
        const auto call = *record;
        destructors = record->next;
        free(record);
        return call;
    }
};

constexpr size_t thread_bytes = (sizeof(ThreadData) + 4095) & ~size_t(4095);

ThreadData* data(Control* c) {
    if (!c->loader_tls) {
        auto* storage =
            mmap(nullptr, thread_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (storage == MAP_FAILED)
            return nullptr;
        c->loader_tls = storage;
    }
    return static_cast<ThreadData*>(c->loader_tls);
}

void* tls_address(unsigned i, size_t offset) {
    const auto& object = objects[i];
    auto* c = caller();
    if (!c || !object.tls || offset >= object.tls->memory_bytes)
        return nullptr;
    if (i < startup_count)
        return reinterpret_cast<void*>(uintptr_t(c) - object.tls_offset + offset);
    auto* state = data(c);
    if (!state)
        return nullptr;
    auto& block = state->blocks[i];
    const auto identity = tls_identity(i);
    if (block.identity != identity) {
        if (block.mapping)
            munmap(block.mapping, block.bytes);
        block = {};
        const auto alignment = object.tls->alignment ? object.tls->alignment : 1;
        tunix::tls::Area area;
        if (!area.prepare(0, object.tls->memory_bytes, alignment))
            return nullptr;
        auto* mapping =
            mmap(nullptr, area.bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED)
            return nullptr;
        auto* memory = reinterpret_cast<void*>(area.pointer(uintptr_t(mapping)));
        memcpy(memory, reinterpret_cast<const void*>(object.base + object.tls->address),
               object.tls->file_bytes);
        block = {identity, memory, area.bytes, mapping};
    }
    return static_cast<char*>(block.memory) + offset;
}
}

extern "C" void* dlopen(const char* path, int flags) {
    error(nullptr);
    if (!allowed())
        return nullptr;
    if (!(flags & RTLD_NOW) || (flags & ~(RTLD_NOW | RTLD_GLOBAL))) {
        error("only eager RTLD_NOW with LOCAL or GLOBAL is supported");
        return nullptr;
    }
    lock();
    if (!initialize() || (finishing && path)) {
        if (finishing)
            error("process finalization has started");
        unlock();
        return nullptr;
    }
    const char* text = path;
    if (text && !strncmp(text, "/lib/", 5) && !strchr(text + 5, '/'))
        text += 5;
    else if (text && !strncmp(text, "/usr/lib/", 9) && !strchr(text + 9, '/'))
        text += 9;
    int root = path ? named(text) : 0;
    while (root >= 0 && (registry.module(root).phase == Registry::Phase::finalizing ||
                         (registry.module(root).phase == Registry::Phase::initializing &&
                          registry.module(root).owner != self()))) {
        if (registry.module(root).owner == self()) {
            error("cannot reopen a library from its finalizer");
            unlock();
            return nullptr;
        }
        await_change();
        root = path ? named(text) : 0;
    }
    uint64_t created = 0;
    const char* reason = nullptr;
    if (root < 0 && !stage(text, created, root, reason, true)) {
        rollback(created);
        error(reason ? reason : "dependency admission");
        unlock();
        return nullptr;
    }
    uint64_t ordering = created;
    while (ordering) {
        const auto before = ordering;
        for (unsigned i = 0; i < Registry::capacity; ++i)
            if ((ordering & bit(i)) && !(registry.module(i).dependencies & ordering))
                ordering &= ~bit(i);
        if (ordering == before)
            break;
    }
    if (ordering) {
        rollback(created);
        error("cyclic dependency initialization is unsupported");
        unlock();
        return nullptr;
    }
    uint64_t dependencies[Registry::capacity]{};
    const auto scope = public_scope() | search_closure(bit(root));
    bool okay = true;
    for (unsigned i = 0; i < Registry::capacity && okay; ++i)
        if (created & bit(i)) {
            dependencies[i] = registry.module(i).dependencies;
            auto& object = objects[i];
            auto resolver = [&](unsigned index, Definition& out, const char*& why) {
                return find_symbol(i, index, scope, out, why);
            };
            okay = relocate(object, object.rela, object.rela_bytes, tls_identity(i), false,
                            resolver, reason) &&
                   relocate(object, object.plt, object.plt_bytes, tls_identity(i), false, resolver,
                            reason) &&
                   callbacks(object, false, initializers[i]) &&
                   callbacks(object, true, finalizers[i]);
        }
    for (unsigned i = 0; i < Registry::capacity && okay; ++i)
        if (created & bit(i))
            okay = protect_segments(objects[i], reason);
    for (unsigned i = 0; i < Registry::capacity && okay; ++i)
        if (created & bit(i)) {
            auto resolve = [&](unsigned index, Definition& out, const char*& why) {
                return find_symbol(i, index, scope, out, why);
            };
            auto invoke = [&](uintptr_t entry, uintptr_t& target, const char*& why) {
                return invoke_indirect(i, scope, entry, target, why);
            };
            auto& object = objects[i];
            okay = relocate(object, object.rela, object.rela_bytes, tls_identity(i), false, resolve,
                            reason, true, invoke) &&
                   relocate(object, object.plt, object.plt_bytes, tls_identity(i), false, resolve,
                            reason, true, invoke);
        }
    for (unsigned i = 0; i < Registry::capacity && okay; ++i)
        if (created & bit(i))
            okay = seal_relro(objects[i], reason);
    if (!okay) {
        rollback(created);
        error(reason ? reason : "initializer/finalizer bounds");
        unlock();
        return nullptr;
    }
    for (unsigned i = 0; i < Registry::capacity; ++i)
        if (created & bit(i)) {
            registry.module(i).phase = Registry::Phase::initializing;
            __atomic_store_n(&published_tls[i], tls_identity(i), __ATOMIC_RELEASE);
        }
    const auto handle = registry.open(root, self());
    if (!handle) {
        for (unsigned i = 0; i < Registry::capacity; ++i)
            if (created & bit(i))
                registry.module(i).phase = Registry::Phase::staging;
        rollback(created);
        error("loader handle capacity exhausted");
        unlock();
        return nullptr;
    }
    if (flags & RTLD_GLOBAL) {
        const auto promoted = search_closure(bit(root));
        for (unsigned i = 0; i < Registry::capacity; ++i)
            if (promoted & bit(i))
                global[i] = true;
    }
    auto pending = created;
    while (pending) {
        for (unsigned i = 0; i < Registry::capacity; ++i) {
            if (!(pending & bit(i)) || (dependencies[i] & pending))
                continue;
            const auto calls = initializers[i];
            unlock();
            invoke(calls, false);
            lock();
            if (!registry.ready(i))
                _exit(127);
            pending &= ~bit(i);
            changed();
        }
    }
    unlock();
    return reinterpret_cast<void*>(handle);
}

extern "C" void* dlsym(void* handle, const char* text) {
    error(nullptr);
    if (!allowed())
        return nullptr;
    if (!text || handle == RTLD_NEXT) {
        error("invalid symbol request or unsupported RTLD_NEXT");
        return nullptr;
    }
    lock();
    if (!initialize()) {
        unlock();
        return nullptr;
    }
    const int root = handle ? registry.lookup(uintptr_t(handle)) : 0;
    if (root < 0) {
        error("stale or invalid loader handle");
        unlock();
        return nullptr;
    }
    const auto scope = handle && root ? search_closure(bit(root)) : public_scope();
    unsigned order[Registry::capacity]{}, count = 0;
    uint64_t queued = 0;
    auto append = [&](unsigned slot) {
        if (!(queued & bit(slot))) {
            queued |= bit(slot);
            order[count++] = slot;
        }
    };
    if (handle && root) {
        append(unsigned(root));
        // A handle searches its root first, then DT_NEEDED in breadth-first
        // declaration order, regardless of which dependency was loaded first.
        for (unsigned n = 0; n < count; ++n) {
            const auto& object = objects[order[n]];
            for (size_t j = 0; j < object.dynamic_count && object.dynamic[j].tag; ++j)
                if (object.dynamic[j].tag == 1) {
                    const auto* dependency = name(object, object.dynamic[j].value);
                    const int target = dependency ? named(dependency) : -1;
                    if (target >= 0 && (scope & bit(target)))
                        append(unsigned(target));
                }
        }
    } else {
        // Slot reuse must not move a newly loaded global ahead of older ones.
        while (queued != scope) {
            int next = -1;
            for (unsigned i = 0; i < Registry::capacity; ++i)
                if ((scope & ~queued & bit(i)) &&
                    (next < 0 || registry.module(i).identity < registry.module(next).identity))
                    next = int(i);
            append(unsigned(next));
        }
    }
    for (unsigned n = 0; n < count; ++n) {
        const auto i = order[n];

        const auto& object = objects[i];
        const auto& module = registry.module(i);
        if (module.phase != Registry::Phase::ready &&
            !(module.phase == Registry::Phase::initializing && module.owner == self()))
            continue;
        for (size_t j = 1; j < object.symbol_count; ++j) {
            const auto& symbol = object.symbols[j];
            const auto* candidate = name(object, symbol.name);
            if (!candidate || !symbol.section || !(symbol.info >> 4) || (symbol.other & 3) ||
                strcmp(candidate, text))
                continue;
            Definition found;
            if (!definition(object, symbol, tls_identity(i), i < startup_count, found)) {
                error("invalid symbol definition");
                unlock();
                return nullptr;
            }
            const char* why = nullptr;
            if (found.indirect && !invoke_indirect(handle && root ? unsigned(root) : i, scope,
                                                   found.value, found.value, why)) {
                error(why);
                unlock();
                return nullptr;
            }
            void* result =
                found.tls ? tls_address(i, found.tls_value) : reinterpret_cast<void*>(found.value);
            if (found.tls && !result)
                error("TLS allocation failed");
            unlock();
            return result;
        }
    }
    error("symbol not found");
    unlock();
    return nullptr;
}

extern "C" bool __tunix_loader_adapter_caller() {
    return allowed();
}

// Internal independent root pin. Validate callback provenance under the same
// lock that protects module reclamation; a dlsym address alone is not a pin.
extern "C" void* __tunix_loader_pin(void* handle, const uintptr_t* callbacks, size_t count) {
    if (!allowed())
        return nullptr;
    lock();
    if (!initialize()) {
        unlock();
        return nullptr;
    }
    const auto slot = registry.lookup(uintptr_t(handle));
    bool valid = slot >= 0 && registry.module(unsigned(slot)).phase == Registry::Phase::ready;
    const auto closure = valid ? registry.closure(bit(unsigned(slot))) : 0;
    for (size_t n = 0; valid && n < count; ++n) {
        if (!callbacks[n])
            continue;
        bool executable = false;
        for (unsigned i = 0; i < Registry::capacity; ++i)
            if ((closure & bit(i)) && registry.module(i).phase == Registry::Phase::ready &&
                range(objects[i], callbacks[n], 1, 1))
                executable = true;
        valid = executable;
    }
    const auto pin = valid ? registry.open(unsigned(slot), self()) : 0;
    unlock();
    return reinterpret_cast<void*>(pin);
}

extern "C" int dlclose(void* handle) {
    error(nullptr);
    if (!allowed())
        return -1;
    lock();
    if (!initialize() || !registry.close(uintptr_t(handle))) {
        error("stale or invalid loader handle");
        unlock();
        return -1;
    }
    reclaim();
    unlock();
    return 0;
}

extern "C" char* dlerror() {
    auto* c = caller();
    if (!c)
        return const_cast<char*>("loader requires a registered libc thread");
    const auto* message = c->loader_error;
    c->loader_error = nullptr;
    return const_cast<char*>(message);
}

extern "C" void* __tls_get_addr(const size_t* index) {
    auto* c = caller();
    if (!c)
        _exit(127);
    const auto id = index[0];
    const unsigned slot = id && id <= Registry::capacity ? unsigned(id - 1) : unsigned(id & 63);
    // Cache hits touch only per-thread data and an acquire publication. Final
    // close requires application quiescence; cached storage conveys no code pin.
    if (id && __atomic_load_n(&published_tls[slot], __ATOMIC_ACQUIRE) == id) {
        const auto& object = objects[slot];
        if (!object.tls || index[1] >= object.tls->memory_bytes)
            _exit(127);
        if (slot < startup_count)
            return reinterpret_cast<void*>(uintptr_t(c) - object.tls_offset + index[1]);
        auto* state = static_cast<ThreadData*>(c->loader_tls);
        if (state && state->blocks[slot].identity == id)
            return static_cast<char*>(state->blocks[slot].memory) + index[1];
    }
    if (__atomic_load_n(&owner_pid, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&owner_pid, __ATOMIC_RELAXED) != getpid())
        _exit(127);
    lock();
    if (!initialize() || !id || __atomic_load_n(&published_tls[slot], __ATOMIC_ACQUIRE) != id)
        _exit(127);
    auto* result = tls_address(slot, index[1]);
    unlock();
    if (!result)
        _exit(127);
    return result;
}

extern "C" int __cxa_thread_atexit_impl(void (*function)(void*), void* argument, void* dso) {
    auto* c = caller();
    if (!c || !function)
        return -1;
    lock();
    if (!initialize()) {
        unlock();
        return -1;
    }
    int slot = -1;
    for (unsigned i = 0; i < Registry::capacity; ++i)
        if (registry.module(i).phase != Registry::Phase::empty &&
            range(objects[i], uintptr_t(dso), 1) && range(objects[i], uintptr_t(function), 1, 5)) {
            slot = int(i);
            break;
        }
    auto* state = slot >= 0 ? data(c) : nullptr;
    auto* record = state ? static_cast<ThreadData::Destructor*>(
                               malloc(sizeof(ThreadData::Destructor)))
                         : nullptr;
    if (!record || !registry.pin_tls(slot)) {
        free(record);
        unlock();
        return -1;
    }
    *record = {function, argument, unsigned(slot), registry.module(slot).identity,
               state->destructors};
    state->destructors = record;
    unlock();
    return 0;
}

extern "C" void __tunix_loader_thread_exit(Control* c) {
    auto* state = static_cast<ThreadData*>(c->loader_tls);
    if (!state)
        return;
    // Pop before calling: destructors may register more thread-local objects.
    while (state->destructors) {
        const auto call = state->pop_destructor();
        call.function(call.argument);
        lock();
        if (!registry.unpin_tls(call.slot, call.identity))
            _exit(127);
        reclaim();
        unlock();
    }
}

extern "C" void __tunix_loader_thread_discard(Control* c) {
    auto* state = static_cast<ThreadData*>(c->loader_tls);
    if (!state)
        return;
    // Normal retirement has no callbacks left. Fork's child owns the loader
    // gate and discards vanished siblings without invoking their callbacks.
    while (state->destructors) {
        const auto call = state->pop_destructor();
        if (!registry.unpin_tls(call.slot, call.identity))
            _exit(127);
    }
    for (auto& block : state->blocks)
        if (block.mapping)
            munmap(block.mapping, block.bytes);
    munmap(state, thread_bytes);
    c->loader_tls = nullptr;
}

// Fork must not strand constructors/finalizers owned by vanished siblings.
// Return a retryable resource error rather than waiting while user callbacks
// might themselves be waiting for this caller. The caller holds no libc locks.
extern "C" int __tunix_loader_prefork() {
    lock();
    if (__atomic_load_n(&owner_pid, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&owner_pid, __ATOMIC_RELAXED) != getpid()) {
        unlock();
        return EAGAIN;
    }
    for (unsigned i = 0; i < Registry::capacity; ++i) {
        const auto& m = registry.module(i);
        if ((m.phase == Registry::Phase::initializing || m.phase == Registry::Phase::finalizing) &&
            m.owner != self()) {
            unlock();
            return EAGAIN;
        }
    }
    __tunix_adapters_prefork();
    return 0;
}

extern "C" void __tunix_loader_postfork(long result) {
    __tunix_adapters_postfork(result);
    if (!result) {
        __atomic_store_n(&owner_pid, getpid(), __ATOMIC_RELEASE);
        changes = 0;
    }
    unlock();
}

extern "C" void __tunix_loader_exit() {
    if (auto* c = caller())
        __tunix_loader_thread_exit(c);
}

extern "C" void __tunix_loader_startup() {
    // Bind before constructors can create CLONE_VM peers. Only libc's fork
    // transaction may rekey an inherited private copy to the child's process.
    __atomic_store_n(&owner_pid, getpid(), __ATOMIC_RELEASE);
}

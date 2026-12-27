// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/vm.h>
#include <tunix.h>
#include <string.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <elf.h>
#include <dlfcn.h>
#include <pthread.h>
#include <tunix/service.h>
#include <tunix/loader_handoff.hpp>
#include "thread_internal.hpp"
#include "../ldso/load.hpp"
#include "../ldso/relocation.hpp"
#include "../ldso/relr.hpp"
#include "../ldso/protection.hpp"
#include "../ldso/callbacks.hpp"
#include "../ldso/registry.hpp"

extern "C" tunix::thread::Control* __tunix_loader_current();
extern "C" void* __tls_get_addr(const size_t*);
extern "C" void __tunix_adapters_prefork();
extern "C" void __tunix_adapters_postfork(long);
extern "C" __attribute__((visibility("hidden"))) void
__tunix_finalize_atexit(bool (*)(uintptr_t, const void*), const void*);

namespace {
using namespace tunix::loader;
using tunix::thread::Control;
Registry registry;
unsigned startup_count;
constexpr uint64_t runtime_tls_bit = uint64_t(1) << 63;
uint64_t tls_generation = 1;

Object& object_at(unsigned slot) {
    return registry.module(slot).image;
}

uint64_t tls_identity(unsigned slot) {
    return slot < startup_count ? slot + 1 : runtime_tls_bit | registry.module(slot).identity;
}

pid_t owner_pid;
uint32_t gate, changes;
bool initialized, finishing;
thread_local bool in_resolver;
void finish_process();

// The loader lock never covers application constructors/finalizers. Futex
// publication also lets unrelated callers wait for a constructing incarnation.
void lock() {
    uint32_t unlocked = 0;
    if (__atomic_compare_exchange_n(&gate, &unlocked, 1u, false, __ATOMIC_ACQUIRE,
                                    __ATOMIC_RELAXED))
        return;
    // A contended owner inherits the wake obligation. The common uncontended
    // open, symbol lookup and unwind paths need no wake syscall.
    while (__atomic_exchange_n(&gate, 2u, __ATOMIC_ACQUIRE))
        tunix_syscall6(TU_FUTEX, uintptr_t(&gate), TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 2, 0, 0, 0);
}

void unlock() {
    if (__atomic_exchange_n(&gate, 0u, __ATOMIC_RELEASE) == 2)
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

Registry::Module *first_module, *last_module;
uint64_t additions, removals;

void publish(Registry::Module& m) {
    m.link = {m.image.base, const_cast<char*>(selected_path(m.image)),
              reinterpret_cast<Elf64_Dyn*>(const_cast<Dynamic*>(m.image.dynamic)), nullptr,
              last_module ? &last_module->link : nullptr};
    m.previous = last_module;
    if (last_module) {
        last_module->next = &m;
        last_module->link.l_next = &m.link;
    } else {
        first_module = &m;
    }
    last_module = &m;
    ++additions;
}

void unpublish(Registry::Module& m) {
    if (m.previous) {
        m.previous->next = m.next;
        m.previous->link.l_next = m.next ? &m.next->link : nullptr;
    } else {
        first_module = m.next;
    }
    if (m.next) {
        m.next->previous = m.previous;
        m.next->link.l_prev = m.previous ? &m.previous->link : nullptr;
    } else {
        last_module = m.previous;
    }
    ++removals;
}

bool visible(const Registry::Module& m) {
    return m.phase == Registry::Phase::ready ||
           (m.phase == Registry::Phase::initializing && m.owner == self());
}

Registry::Module* owner(uintptr_t pc) {
    for (auto* m = first_module; m; m = m->next)
        if (visible(*m) && range(m->image, pc, 1, 0))
            return m;
    return nullptr;
}

int named(const char* text) {
    for (auto i = 1u; i < registry.size(); ++i) {
        if (registry.module(i).phase == Registry::Phase::empty)
            continue;
        const auto& image = object_at(i);
        if (*text == '/') {
            if (!strcmp(selected_path(image), text))
                return int(i);
            continue;
        }
        // Absolute requests above always select the exact path. Only a
        // published global object can provide a SONAME alias to another
        // group. A local plugin under a private directory stays private.
        const auto& module = registry.module(i);
        if (module.global && module.soname && !strcmp(text, module.soname))
            return int(i);
        const auto* key = dependency_name(image);
        if (!strncmp(key, "/lib/", 5))
            key += 5;
        else if (!strncmp(key, "/usr/lib/", 9))
            key += 9;
        if (!strcmp(text, key))
            return int(i);
    }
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
    // Startup images belong to the interpreter. Prepare the registry and all
    // owned edge storage before making these images permanent.
    unsigned admitted = 0;
    const auto rollback = [&](const char* reason) {
        while (admitted) {
            const auto& module = registry.module(--admitted);
            if (!registry.retire(admitted, module.identity))
                _exit(127);
        }
        error(reason);
        return false;
    };
    for (; admitted < graph->count; ++admitted) {
        if (registry.reserve(self()) != int(admitted))
            return rollback("startup registry allocation");
        object_at(admitted) = startup[admitted];
    }
    for (unsigned i = 0; i < admitted; ++i) {
        const auto& object = startup[i];
        if (!registry.module(i).symbols.bind(object))
            return rollback("startup symbol hash table");
        for (size_t j = 0; j < object.dynamic_count && object.dynamic[j].tag; ++j) {
            const auto& entry = object.dynamic[j];
            if (entry.tag != 1)
                continue;
            const auto* dependency = name(object, entry.value);
            const auto target = dependency ? named(dependency) : -1;
            if (target < 0 || !registry.depend(i, unsigned(target)))
                return rollback("startup dependency handoff");
        }
    }
    if (atexit(finish_process))
        return rollback("exit callback capacity exhausted");
    __atomic_store_n(&owner_pid, getpid(), __ATOMIC_RELEASE);
    startup_count = graph->count;
    for (unsigned i = 0; i < startup_count; ++i) {
        auto& module = registry.module(i);
        module.permanent = module.global = true;
        publish(module);
        module.phase = Registry::Phase::initializing;
        if (!registry.ready(i))
            _exit(127);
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
    auto& object = object_at(i);
    munmap(reinterpret_cast<void*>(object.base), object.mapped_bytes);
    munmap(const_cast<Phdr*>(object.phdr), header_bytes(object.count, object.extended_name_bytes));
    object = {};
}

bool owns_callback(uintptr_t address, const void* image) {
    return range(*static_cast<const Object*>(image), address, 1, 5);
}

bool cohort_owns_callback(uintptr_t address, const void* first) {
    for (auto* module = static_cast<const Registry::Module*>(first); module;
         module = module->retiring)
        if (owns_callback(address, &module->image))
            return true;
    return false;
}

void invoke_finalizers(Registry::Module* first, bool unloading) {
    for (auto* module = first; module; module = module->retiring) {
        const auto calls = module->finalize;
        unlock();
        if (unloading)
            __tunix_finalize_atexit(owns_callback, &module->image);
        invoke(calls, true);
        lock();
    }
}

// Called with the gate held. Keep the entire unreachable cohort mapped until
// every finalizer completes, including cycles introduced by relocation pins.
void reclaim() {
    auto* retiring = registry.begin_retirement(self());
    if (!retiring)
        return;
    invoke_finalizers(retiring, true);
    // Finalizers can register callbacks anywhere in this still-mapped cohort.
    unlock();
    __tunix_finalize_atexit(cohort_owns_callback, retiring);
    lock();
    __atomic_add_fetch(&tls_generation, uint64_t(1), __ATOMIC_RELEASE);
    while (auto* module = retiring) {
        retiring = module->retiring;
        const auto slot = module->slot;
        unpublish(*module);
        release_image(slot);
        if (!registry.retire(slot, module->identity))
            _exit(127);
    }
    changed();
}

void finish_process() {
    lock();
    finishing = true;
    invoke_finalizers(registry.begin_retirement(self(), true), false);
    // Keep exiting mappings until kernel teardown. Another application thread
    // may still be running while process finalizers are called.
    unlock();
}

void public_scope(Registry::Mark& set) {
    for (unsigned i = 0; i < registry.size(); ++i) {
        const auto& module = registry.module(i);
        if (module.global &&
            (module.phase == Registry::Phase::ready ||
             (module.phase == Registry::Phase::initializing && module.owner == self())))
            registry.mark(set, i);
    }
}

Registry::Mark search_scope(unsigned root, bool globals = true) {
    auto set = registry.new_mark();
    registry.mark(set, root);
    registry.expand(set, true);
    if (globals)
        public_scope(set);
    return set;
}

// The loader gate pins this graph throughout resolution. Resolvers cannot
// reenter loader operations; their selected code becomes a lifetime edge.
bool invoke_indirect(unsigned source, Registry::Mark scope, uintptr_t resolver, uintptr_t& result,
                     const char*& reason) {
    bool executable = false;
    for (unsigned i = 0; i < registry.size(); ++i)
        if (registry.contains(scope, i) && range(object_at(i), resolver, 1, 5))
            executable = true;
    if (!executable || in_resolver) {
        reason = "IFUNC resolver bounds or recursion";
        return false;
    }
    in_resolver = true;
    result = reinterpret_cast<uintptr_t (*)()>(resolver)();
    in_resolver = false;
    for (unsigned i = 0; i < registry.size(); ++i)
        if (registry.contains(scope, i) && range(object_at(i), result, 1, 5)) {
            if (source != i && !registry.depend(source, i, false)) {
                reason = "IFUNC lifetime edge allocation";
                return false;
            }
            return true;
        }
    reason = "IFUNC implementation bounds";
    return false;
}

bool find_symbol(unsigned source, unsigned index, Registry::Mark scope, Definition& result,
                 const char*& reason) {
    auto& from = object_at(source);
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
    const char* version;
    if (!registry.module(source).symbols.versions.version(from, index, version)) {
        reason = "symbol version index";
        return false;
    }
    const SymbolHash hash(text);
    for (unsigned i = 0; i < registry.size(); ++i) {
        if (!registry.contains(scope, i))
            continue;
        const auto& module = registry.module(i);
        const Symbol* symbol;
        if (!module.symbols.find(module.image, text, hash, symbol, version)) {
            reason = "symbol hash chain";
            return false;
        }
        if (!symbol)
            continue;
        if (!definition(module.image, *symbol, tls_identity(i), i < startup_count, result)) {
            reason = "symbol definition bounds";
            return false;
        }
        // Resolved addresses create a real provider lifetime edge.
        if (source != i && !registry.depend(source, i, false)) {
            reason = "symbol lifetime edge allocation";
            return false;
        }
        return true;
    }
    if ((requested.info >> 4) == 2) {
        result = {};
        return true;
    }
    reason = "unresolved symbol";
    return false;
}

bool stage_one(const char* text, Vector<unsigned>& created, int& result, const char*& reason,
               bool explicit_path = false, const Object* parent = nullptr) {
    result = named(text);
    if (result >= 0) {
        const auto& module = registry.module(result);
        if (module.phase == Registry::Phase::finalizing ||
            (module.phase == Registry::Phase::initializing && module.owner != self())) {
            reason = "dependency is changing";
            return false;
        }
        return true;
    }
    result = registry.reserve(self());
    if (result < 0) {
        reason = "module allocation or identity exhausted";
        return false;
    }
    if (!created.push(unsigned(result))) {
        registry.retire(result, registry.module(result).identity);
        reason = "module transaction allocation";
        return false;
    }
    // Runtime global-dynamic TLS does not change the fixed startup offsets.
    size_t extent = 0;
    const Search search{parent, reinterpret_cast<const char*>(getauxval(AT_EXECFN)),
                        getauxval(AT_SECURE) != 0};
    if (!load(text, object_at(result), extent, reason, explicit_path, LoadPhase::runtime, search))
        return false;
    auto& module = registry.module(result);
    const auto& image = module.image;
    if (explicit_path && *text == '/') {
        for (size_t i = 0; i < image.dynamic_count && image.dynamic[i].tag; ++i) {
            const auto& d = image.dynamic[i];
            if (d.tag != DT_SONAME)
                continue;
            const auto* alias = name(image, d.value);
            if (alias && *alias && !strchr(alias, '/'))
                module.soname = alias;
            break;
        }
    }
    if (!module.symbols.bind(image)) {
        reason = "symbol hash table";
        return false;
    }
    return true;
}

bool stage(const char* path, Vector<unsigned>& created, int& root, const char*& reason) {
    if (!stage_one(path, created, root, reason, true))
        return false;
    for (size_t n = 0; n < created.count; ++n) {
        const auto slot = created[n];
        const auto& object = object_at(slot); // Module backing is address stable.
        for (size_t j = 0; j < object.dynamic_count && object.dynamic[j].tag; ++j) {
            if (object.dynamic[j].tag != 1)
                continue;
            const auto* dependency = name(object, object.dynamic[j].value);
            int target;
            if (!dependency) {
                reason = "dependency name";
                return false;
            }
            if (!stage_one(dependency, created, target, reason, false, &object))
                return false;
            if (!registry.depend(slot, unsigned(target))) {
                reason = "dependency edge allocation";
                return false;
            }
        }
    }
    return true;
}

bool constructor_order(const Vector<unsigned>& created, Vector<unsigned>& order,
                       const char*& reason) {
    // Frames and marks are needed only until the first application callback.
    struct Frame {
        Registry::Module* module;
        size_t next;
    };

    Vector<Frame> stack;
    const auto push = [&](Registry::Module& module) {
        module.traversal = 1;
        return stack.push({&module, 0});
    };
    reason = "constructor ordering allocation";
    for (auto slot : created) {
        auto& root = registry.module(slot);
        if (root.traversal)
            continue;
        if (!push(root))
            return false;
        while (stack.count) {
            auto& frame = stack[stack.count - 1];
            auto& module = *frame.module;
            if (frame.next == module.dependencies.count) {
                module.traversal = 2;
                --stack.count;
                if (!order.push(module.slot))
                    return false;
                continue;
            }
            auto& child = registry.module(module.dependencies[frame.next++].slot);
            if (child.phase != Registry::Phase::staging || child.traversal == 2)
                continue;
            if (child.traversal == 1) {
                reason = "cyclic dependency initialization is unsupported";
                return false;
            }
            if (!push(child))
                return false;
        }
    }
    reason = nullptr;
    return true;
}

void rollback(const Vector<unsigned>& created) {
    for (auto slot : created) {
        const auto identity = registry.module(slot).identity;
        if (object_at(slot).base)
            release_image(slot);
        if (!registry.retire(slot, identity))
            _exit(127);
    }
}

struct ThreadData {
    struct Block {
        uint64_t identity;
        void* memory;
        size_t mapping_bytes, data_bytes;
        void* mapping;
    };

    Storage<Block> blocks;
    uint64_t generation = 0;

    size_t lower_bound(uint64_t identity) const {
        size_t low = 0, high = blocks.count;
        while (low < high) {
            const auto mid = low + (high - low) / 2;
            if (blocks[mid].identity < identity)
                low = mid + 1;
            else
                high = mid;
        }
        return low;
    }

    const Block* find(uint64_t identity) const {
        const auto index = lower_bound(identity);
        return index < blocks.count && blocks[index].identity == identity ? &blocks[index]
                                                                          : nullptr;
    }

    void refresh() {
        // Called under the loader gate. No other thread can access this DTV.
        const auto current = __atomic_load_n(&tls_generation, __ATOMIC_RELAXED);
        if (generation == current)
            return;
        size_t kept = 0;
        for (const auto& block : blocks) {
            if (registry.by_identity(block.identity & ~runtime_tls_bit))
                blocks[kept++] = block;
            else
                munmap(block.mapping, block.mapping_bytes);
        }
        blocks.count = kept;
        generation = current;
    }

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
        auto* storage = mmap(nullptr, thread_bytes, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | TU_MAP_TLS, -1, 0);
        if (storage == MAP_FAILED)
            return nullptr;
        c->loader_tls = storage;
    }
    return static_cast<ThreadData*>(c->loader_tls);
}

void* tls_address(unsigned i, size_t offset, bool allocate = true) {
    const auto& object = object_at(i);
    auto* c = caller();
    if (!c || !object.tls || offset >= object.tls->memory_bytes)
        return nullptr;
    if (i < startup_count)
        return reinterpret_cast<void*>(uintptr_t(c) - object.tls_offset + offset);
    auto* state = allocate ? data(c) : static_cast<ThreadData*>(c->loader_tls);
    if (!state)
        return nullptr;
    const auto identity = tls_identity(i);
    state->refresh();
    if (const auto* block = state->find(identity))
        return static_cast<char*>(block->memory) + offset;
    if (!allocate)
        return nullptr;
    const auto alignment = object.tls->alignment ? object.tls->alignment : 1;
    tunix::tls::Area area;
    if (!area.prepare(0, object.tls->memory_bytes, alignment))
        return nullptr;
    auto* mapping = mmap(nullptr, area.bytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | TU_MAP_TLS, -1, 0);
    if (mapping == MAP_FAILED)
        return nullptr;
    auto* address = reinterpret_cast<void*>(area.pointer(uintptr_t(mapping)));
    memcpy(address, reinterpret_cast<const void*>(object.base + object.tls->address),
           object.tls->file_bytes);
    const size_t position = state->lower_bound(identity);
    const ThreadData::Block block{identity, address, area.bytes, object.tls->memory_bytes, mapping};
    if (!state->blocks.push(block)) {
        munmap(mapping, area.bytes);
        return nullptr;
    }
    auto* insert = state->blocks.data + position;
    memmove(insert + 1, insert, (state->blocks.count - position - 1) * sizeof(block));
    *insert = block;
    return static_cast<char*>(address) + offset;
}
}

extern "C" void* dlopen(const char* path, int flags) {
    error(nullptr);
    if (!allowed())
        return nullptr;
    // RTLD_LAZY permits deferral. Native objects always bind eagerly so PLT
    // permissions can be sealed before any constructor runs.
    if (!!(flags & RTLD_LAZY) == !!(flags & RTLD_NOW) ||
        (flags & ~(RTLD_NOW | RTLD_LAZY | RTLD_GLOBAL | RTLD_NOLOAD | RTLD_NODELETE))) {
        error("invalid loader flags");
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
    if (root < 0 && (flags & RTLD_NOLOAD)) {
        error("object is not resident");
        unlock();
        return nullptr;
    }
    Vector<unsigned> created, order;
    const char* reason = nullptr;
    if ((root < 0 && !stage(text, created, root, reason)) ||
        !constructor_order(created, order, reason)) {
        rollback(created);
        error(reason ? reason : "dependency admission");
        unlock();
        return nullptr;
    }
    const auto scope = search_scope(unsigned(root));
    bool okay = true;
    for (auto i : created) {
        auto& module = registry.module(i);
        auto& object = module.image;
        auto resolver = [&](unsigned index, Definition& out, const char*& why) {
            return find_symbol(i, index, scope, out, why);
        };
        if (!module.symbols.versions.satisfied(object, [](const char* file) {
                const int j = named(file);
                return j < 0 ? nullptr : &object_at(j);
            })) {
            reason = "missing dependency version";
            okay = false;
            break;
        }
        okay = relocate_packed(object, reason) &&
               relocate(object, object.rela, object.rela_bytes, tls_identity(i), false, resolver,
                        reason) &&
               relocate(object, object.plt, object.plt_bytes, tls_identity(i), false, resolver,
                        reason) &&
               callbacks(object, false, module.initialize) &&
               callbacks(object, true, module.finalize);
        if (!okay)
            break;
    }
    for (auto i : created)
        if (okay)
            okay = protect_segments(object_at(i), reason);
    for (auto i : created) {
        if (!okay)
            break;
        auto resolve = [&](unsigned index, Definition& out, const char*& why) {
            return find_symbol(i, index, scope, out, why);
        };
        auto invoke = [&](uintptr_t entry, uintptr_t& target, const char*& why) {
            return invoke_indirect(i, scope, entry, target, why);
        };
        auto& object = object_at(i);
        okay = relocate(object, object.rela, object.rela_bytes, tls_identity(i), false, resolve,
                        reason, true, invoke) &&
               relocate(object, object.plt, object.plt_bytes, tls_identity(i), false, resolve,
                        reason, true, invoke);
    }
    for (auto i : created)
        if (okay)
            okay = seal_relro(object_at(i), reason);
    if (!okay) {
        rollback(created);
        error(reason ? reason : "initializer/finalizer bounds");
        unlock();
        return nullptr;
    }
    for (auto i : created)
        registry.module(i).phase = Registry::Phase::initializing;
    const auto handle = registry.open(root, self());
    if (!handle) {
        for (auto i : created)
            registry.module(i).phase = Registry::Phase::staging;
        rollback(created);
        error("loader handle capacity exhausted");
        unlock();
        return nullptr;
    }
    // No failure path can roll back a module after this point. Retention
    // pins its dependency graph but still permits process-exit finalization.
    for (auto i : created) {
        auto& module = registry.module(i);
        module.nodelete = nodelete(module.image);
        publish(module);
    }
    if (flags & RTLD_NODELETE)
        registry.module(root).nodelete = true;
    if (flags & RTLD_GLOBAL) {
        const auto promoted = search_scope(unsigned(root), false);
        for (unsigned i = 0; i < registry.size(); ++i)
            if (registry.contains(promoted, i))
                registry.module(i).global = true;
    }
    for (auto i : order) {
        const auto calls = registry.module(i).initialize;
        unlock();
        invoke(calls, false);
        lock();
        if (!registry.ready(i))
            _exit(127);
        changed();
    }
    unlock();
    return reinterpret_cast<void*>(handle);
}

static void* lookup_symbol(void* handle, const char* text, const char* version, uintptr_t pc) {
    error(nullptr);
    if (!allowed())
        return nullptr;
    if (!text) {
        error("invalid symbol request");
        return nullptr;
    }
    lock();
    if (!initialize()) {
        unlock();
        return nullptr;
    }
    const auto* after = handle == RTLD_NEXT ? owner(pc) : nullptr;
    if (handle == RTLD_NEXT && !after) {
        error("unknown RTLD_NEXT caller");
        unlock();
        return nullptr;
    }
    const int root = handle && !after ? registry.lookup(uintptr_t(handle)) : 0;
    if (root < 0) {
        error("stale or invalid loader handle");
        unlock();
        return nullptr;
    }
    auto scope = registry.new_mark();
    if (handle && root) {
        registry.mark(scope, unsigned(root));
        registry.expand(scope, true);
    } else {
        public_scope(scope);
        if (after && !after->global) {
            registry.mark(scope, after->slot);
            registry.expand(scope, true);
        }
    }
    Vector<unsigned> order;
    bool allocated = true;
    if (handle && root) {
        const auto append = [&](unsigned slot) {
            auto& module = registry.module(slot);
            if (module.lookup == scope.epoch)
                return true;
            module.lookup = scope.epoch;
            return order.push(slot);
        };
        allocated = append(unsigned(root));
        // A handle visits DT_NEEDED in breadth-first declaration order,
        // independently of slot reuse or prior loads of the dependencies.
        for (size_t n = 0; allocated && n < order.count; ++n)
            for (const auto& edge : registry.module(order[n]).dependencies)
                if (edge.declared && !append(edge.slot)) {
                    allocated = false;
                    break;
                }
    } else {
        for (auto* m = after ? after->next : first_module; allocated && m; m = m->next)
            if (registry.contains(scope, m->slot))
                allocated = order.push(m->slot);
    }
    if (!allocated) {
        error("symbol scope allocation");
        unlock();
        return nullptr;
    }
    const SymbolHash hash(text);
    for (auto i : order) {
        const auto& module = registry.module(i);
        if (module.phase != Registry::Phase::ready &&
            !(module.phase == Registry::Phase::initializing && module.owner == self()))
            continue;
        const Symbol* symbol;
        if (!module.symbols.find(module.image, text, hash, symbol, version)) {
            error("symbol hash chain");
            unlock();
            return nullptr;
        }
        if (!symbol)
            continue;
        Definition found;
        if (!definition(module.image, *symbol, tls_identity(i), i < startup_count, found)) {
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
    error("symbol not found");
    unlock();
    return nullptr;
}

extern "C" __attribute__((noinline)) void* dlsym(void* handle, const char* text) {
    return lookup_symbol(handle, text, nullptr, uintptr_t(__builtin_return_address(0)));
}

extern "C" __attribute__((noinline)) void* dlvsym(void* handle, const char* text,
                                                  const char* version) {
    if (!version || !*version) {
        error("missing symbol version");
        return nullptr;
    }
    return lookup_symbol(handle, text, version, uintptr_t(__builtin_return_address(0)));
}

namespace {
struct Visit {
    Registry::Module* module;
    dl_phdr_info info;
};

size_t traversals;
thread_local size_t local_traversals;

// pthread_exit/cancellation can bypass the caller's automatic destructors.
// A snapshot holds actual module references, including dependency pins.
void release_visit(void* data) {
    auto& entries = *static_cast<Storage<Visit>*>(data);
    lock();
    for (auto& item : entries)
        --item.module->references;
    --local_traversals;
    --traversals;
    entries.clear();
    reclaim();
    unlock();
}

static_assert(sizeof(Elf64_Phdr) == sizeof(Phdr) && sizeof(Elf64_Dyn) == sizeof(Dynamic));
}

extern "C" int dl_iterate_phdr(int (*callback)(dl_phdr_info*, size_t, void*), void* data) {
    if (!callback || !allowed())
        return -1;
    if (!getauxval(auxiliary)) {
        // Static PIE has no dynamic registry. Its program headers remain
        // valid for the lifetime of the process, including during unwind.
        dl_phdr_info main{};
        main.dlpi_phdr = reinterpret_cast<const Elf64_Phdr*>(getauxval(AT_PHDR));
        main.dlpi_phnum = getauxval(AT_PHNUM);
        main.dlpi_name = "";
        main.dlpi_adds = 1;
        for (unsigned i = 0; i < main.dlpi_phnum; ++i)
            if (main.dlpi_phdr[i].p_type == PT_PHDR)
                main.dlpi_addr = uintptr_t(main.dlpi_phdr) - main.dlpi_phdr[i].p_vaddr;
        return main.dlpi_phdr ? callback(&main, sizeof(main), data) : 0;
    }
    Storage<Visit> entries;
    lock();
    if (!initialize()) {
        unlock();
        return -1;
    }
    for (auto* m = first_module; m; m = m->next) {
        if (!visible(*m))
            continue;
        auto& image = m->image;
        dl_phdr_info info{image.base,
                          selected_path(image),
                          reinterpret_cast<const Elf64_Phdr*>(image.phdr),
                          Elf64_Half(image.count),
                          additions,
                          removals,
                          image.tls ? tls_identity(m->slot) : 0,
                          tls_address(m->slot, 0, false)};
        if (m->references == UINT32_MAX || !entries.push({m, info})) {
            entries.clear();
            unlock();
            errno = ENOMEM;
            return -1;
        }
    }
    for (auto& item : entries)
        ++item.module->references;
    ++traversals;
    ++local_traversals;
    unlock();

    int result = 0;
    pthread_cleanup_push(release_visit, &entries);
    for (auto& item : entries)
        if ((result = callback(&item.info, sizeof(item.info), data)))
            break;
    pthread_cleanup_pop(1);
    return result;
}

extern "C" int dlinfo(void* handle, int request, void* out) {
    error(nullptr);
    if (!allowed() || !out)
        return -1;
    lock();
    const auto slot = registry.lookup(uintptr_t(handle));
    if (slot < 0) {
        error("stale or invalid loader handle");
        unlock();
        return -1;
    }
    auto& m = registry.module(slot);
    int result = 0;
    switch (request) {
    case RTLD_DI_LMID:
        *static_cast<Lmid_t*>(out) = LM_ID_BASE;
        break;
    case RTLD_DI_LINKMAP:
        *static_cast<link_map**>(out) = &m.link;
        break;
    case RTLD_DI_TLS_MODID:
        *static_cast<size_t*>(out) = m.image.tls ? tls_identity(slot) : 0;
        break;
    case RTLD_DI_TLS_DATA:
        *static_cast<void**>(out) = tls_address(slot, 0, false);
        break;
    case RTLD_DI_PHDR:
        *static_cast<const Elf64_Phdr**>(out) = reinterpret_cast<const Elf64_Phdr*>(m.image.phdr);
        result = m.image.count;
        break;
    default:
        result = -1;
        error("unsupported dlinfo request");
    }
    unlock();
    return result;
}

extern "C" int dladdr(const void* address, Dl_info* info) {
    if (!info || !allowed())
        return 0;
    lock();
    const auto pc = uintptr_t(address);
    const auto* m = initialize() ? owner(pc) : nullptr;
    if (!m) {
        unlock();
        return 0;
    }
    const auto& image = m->image;
    *info = {selected_path(image), reinterpret_cast<void*>(image.base), nullptr, nullptr};
    for (size_t i = 1; i < image.symbol_count; ++i) {
        const auto& symbol = image.symbols[i];
        if (!symbol.section || symbol.section == 0xfff1 || !(symbol.info >> 4) ||
            (symbol.info & 15) == 6 || symbol.value > pc - image.base)
            continue;
        const auto start = image.base + symbol.value;
        if (start < uintptr_t(info->dli_saddr) ||
            (symbol.size ? pc - start >= symbol.size : pc != start))
            continue;
        if (const char* text = name(image, symbol.name)) {
            info->dli_sname = text;
            info->dli_saddr = reinterpret_cast<void*>(start);
        }
    }
    unlock();
    return 1;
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
    auto closure = registry.new_mark();
    if (valid) {
        registry.mark(closure, unsigned(slot));
        registry.expand(closure, false);
    }
    for (size_t n = 0; valid && n < count; ++n) {
        if (!callbacks[n])
            continue;
        bool executable = false;
        for (unsigned i = 0; i < registry.size(); ++i)
            if (registry.contains(closure, i) &&
                registry.module(i).phase == Registry::Phase::ready &&
                range(object_at(i), callbacks[n], 1, 1))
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
    if (!(id & runtime_tls_bit)) {
        if (const auto* module = tunix::tls::find(*c->tls_layout, id))
            if (index[1] < module->initialized + module->zero)
                return reinterpret_cast<void*>(uintptr_t(c) - module->offset + index[1]);
        _exit(127);
    }
    // A cache hit reads only this thread's DTV and the unload generation.
    // Applications quiesce code execution before releasing a library handle.
    auto* state = static_cast<ThreadData*>(c->loader_tls);
    if (state && state->generation == __atomic_load_n(&tls_generation, __ATOMIC_ACQUIRE))
        if (const auto* block = state->find(id))
            if (index[1] < block->data_bytes)
                return static_cast<char*>(block->memory) + index[1];
    if (__atomic_load_n(&owner_pid, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&owner_pid, __ATOMIC_RELAXED) != getpid())
        _exit(127);
    lock();
    auto* module = registry.by_identity(id & ~runtime_tls_bit);
    if (!module || module->phase == Registry::Phase::staging || module->permanent)
        _exit(127);
    auto* result = tls_address(module->slot, index[1]);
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
    for (unsigned i = 0; i < registry.size(); ++i)
        if (registry.module(i).phase != Registry::Phase::empty &&
            range(object_at(i), uintptr_t(dso), 1) &&
            range(object_at(i), uintptr_t(function), 1, 5)) {
            slot = int(i);
            break;
        }
    auto* state = slot >= 0 ? data(c) : nullptr;
    auto* record =
        state ? static_cast<ThreadData::Destructor*>(malloc(sizeof(ThreadData::Destructor)))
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
    for (const auto& block : state->blocks)
        munmap(block.mapping, block.mapping_bytes);
    state->blocks.clear();
    munmap(state, thread_bytes);
    c->loader_tls = nullptr;
}

// Fork must not strand constructors/finalizers owned by vanished siblings.
// Return a retryable resource error rather than waiting while user callbacks
// might themselves be waiting for this caller. The caller holds no libc locks.
extern "C" int __tunix_loader_prefork() {
    lock();
    if (traversals != local_traversals) {
        unlock();
        return EAGAIN;
    }
    if (__atomic_load_n(&owner_pid, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&owner_pid, __ATOMIC_RELAXED) != getpid()) {
        unlock();
        return EAGAIN;
    }
    for (unsigned i = 0; i < registry.size(); ++i) {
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

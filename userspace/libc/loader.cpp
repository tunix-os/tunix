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
extern "C" __attribute__((visibility("hidden")))
void __tunix_finalize_atexit(bool (*)(uintptr_t, const void*), const void*);

namespace {
using namespace tunix::loader;
using tunix::thread::Control;
Registry registry;
unsigned startup_count;
constexpr uint64_t runtime_tls_bit = uint64_t(1) << 63;
uint64_t tls_generation = 1;

Object& object_at(unsigned slot) { return registry.module(slot).image; }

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

int named(const char* text) {
    for (unsigned i = 1; i < registry.size(); ++i)
        if (registry.module(i).phase != Registry::Phase::empty &&
            !strcmp(dependency_name(object_at(i)), text))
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
        if (module.global && (module.phase == Registry::Phase::ready ||
                              (module.phase == Registry::Phase::initializing &&
                               module.owner == self())))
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
    for (unsigned i = 0; i < registry.size(); ++i)
        if (registry.contains(scope, i)) {
            const auto& object = object_at(i);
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
                    if (source != i && !registry.depend(source, i, false)) {
                        reason = "symbol lifetime edge allocation";
                        return false;
                    }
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

bool stage_one(const char* text, Vector<unsigned>& created, int& result, const char*& reason,
               bool explicit_path = false) {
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
    return load(text, object_at(result), extent, reason, explicit_path);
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
            if (!stage_one(dependency, created, target, reason))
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
    struct Frame { Registry::Module* module; size_t next; };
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
        return index < blocks.count && blocks[index].identity == identity ? &blocks[index] : nullptr;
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
        auto* storage =
            mmap(nullptr, thread_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (storage == MAP_FAILED)
            return nullptr;
        c->loader_tls = storage;
    }
    return static_cast<ThreadData*>(c->loader_tls);
}

void* tls_address(unsigned i, size_t offset) {
    const auto& object = object_at(i);
    auto* c = caller();
    if (!c || !object.tls || offset >= object.tls->memory_bytes)
        return nullptr;
    if (i < startup_count)
        return reinterpret_cast<void*>(uintptr_t(c) - object.tls_offset + offset);
    auto* state = data(c);
    if (!state)
        return nullptr;
    const auto identity = tls_identity(i);
    state->refresh();
    if (const auto* block = state->find(identity))
        return static_cast<char*>(block->memory) + offset;
    const auto alignment = object.tls->alignment ? object.tls->alignment : 1;
    tunix::tls::Area area;
    if (!area.prepare(0, object.tls->memory_bytes, alignment))
        return nullptr;
    auto* mapping =
        mmap(nullptr, area.bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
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
        okay = relocate(object, object.rela, object.rela_bytes, tls_identity(i), false,
                        resolver, reason) &&
               relocate(object, object.plt, object.plt_bytes, tls_identity(i), false, resolver,
                        reason) &&
               callbacks(object, false, module.initialize) && callbacks(object, true, module.finalize);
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
    auto scope = registry.new_mark();
    if (handle && root) {
        registry.mark(scope, unsigned(root));
        registry.expand(scope, true);
    } else {
        public_scope(scope);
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
        for (unsigned i = 0; allocated && i < registry.size(); ++i)
            if (registry.contains(scope, i))
                allocated = order.push(i);
        if (allocated && order.count > 1)
            qsort(order.data, order.count, sizeof(unsigned), [](const void* a, const void* b) {
                const auto lhs = registry.module(*static_cast<const unsigned*>(a)).identity;
                const auto rhs = registry.module(*static_cast<const unsigned*>(b)).identity;
                return lhs < rhs ? -1 : lhs != rhs;
            });
    }
    if (!allocated) {
        error("symbol scope allocation");
        unlock();
        return nullptr;
    }
    for (auto i : order) {
        const auto& object = object_at(i);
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
            if (registry.contains(closure, i) && registry.module(i).phase == Registry::Phase::ready &&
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
            range(object_at(i), uintptr_t(dso), 1) && range(object_at(i), uintptr_t(function), 1, 5)) {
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

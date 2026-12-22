// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

// Bootstrap VM transaction tests, included inside kernel::user with SELF_TESTS.
namespace {
bool compressed_page_self_test() {
    auto* scratch = static_cast<vm::compressed::Scratch*>(
        memory::allocate(sizeof(vm::compressed::Scratch), alignof(vm::compressed::Scratch)));
    auto* bytes = static_cast<uint8_t*>(memory::allocate(8192));
    auto* parent = create_space();
    Space* child = nullptr;
    Space* grandchild = nullptr;
    owned::Ref original;
    unsigned phase = 0;
    const auto cap = vm::compressed::limit();
    vm::compressed::configure(16u << 20);
    auto run = [&] {
        constexpr uintptr_t base = 0x1400000;
        if (!scratch || !bytes || !parent)
            return false;
        phase = 1;
        for (unsigned i = 0; i < 4096; ++i)
            bytes[i] = uint8_t(i % 13);
        if (map_anonymous(*parent, base, 8192, read | write) != base ||
            !copy_to(*parent, base, bytes, 4096))
            return false;
        original = owned::reference(*leaf(*parent, base) & address_mask);
        const auto identity = owned::inspect(*original).identity;
        if (memory_lock(*parent, TU_MLOCK, base + 1, 4096, 8192) || parent->locked_bytes != 8192 ||
            parent->page_count != 2 || compress_owned_page(*original, *scratch) != -TU_EBUSY ||
            memory_lock(*parent, TU_MUNLOCK, base + 4096, 4096, 8192) ||
            !unmap(*parent, base + 4096, 4096) ||
            map_anonymous(*parent, base + 4096, 4096, read | write) != base + 4096)
            return false;
        child = fork_space(*parent);
        bool redispatch = false;
        if (!child || child->locked_bytes ||
            child->regions.find(base)->memory_lock != MemoryLock::unlocked ||
            parent->locked_bytes != 4096 ||
            memory_lock(*parent, TU_MLOCKALL, TU_MCL_CURRENT, 0, 8192) ||
            parent->locked_bytes != 8192 || parent->page_count != 2 ||
            memory_lock(*parent, TU_MUNLOCKALL, 0, 0, 0) || parent->locked_bytes ||
            !unmap(*parent, base + 4096, 4096) ||
            map_anonymous(*parent, base + 4096, 4096, read | write) != base + 4096 ||
            populate_nonfile(*parent, base, true, false, redispatch) != FaultResult::retry ||
            compress_owned_page(*original, *scratch, true) != -TU_EAGAIN ||
            compress_owned_page(*original, *scratch))
            return false;
        phase = 2;
        if (owned::state(*original) != owned::State::compressed || parent->page_count ||
            parent->paged_count != 1 || child->paged_count != 1 || child->page_count ||
            owned::entry_page(*leaf(*parent, base)) != original.get() ||
            vm::compressed::stats().entries != 1)
            return false;
        grandchild = fork_space(*parent);
        if (!grandchild || grandchild->page_count || owned::inspect(*original).mappings != 3 ||
            owned::entry_page(*leaf(*grandchild, base)) != original.get())
            return false;
        phase = 3;
        if (!copy_from(*child, bytes + 4096, base, 4096) || !child->page_count ||
            child->paged_count || parent->paged_count != 1 ||
            owned::state(*original) != owned::State::resident ||
            owned::inspect(*original).identity != identity || vm::compressed::stats().entries)
            return false;
        for (unsigned i = 0; i < 4096; ++i)
            if (bytes[i] != bytes[4096 + i])
                return false;
        const uint32_t changed = 0x12345678;
        uint32_t observed = 0;
        if (!copy_to(*child, base, &changed, sizeof(changed)) ||
            !copy_from(*parent, &observed, base, sizeof(observed)))
            return false;
        uint32_t expected;
        copy(&expected, bytes, sizeof(expected));
        if (observed != expected || owned::inspect(*original).mappings != 2 ||
            !protect(*grandchild, base, 4096, 0) || resolve_fault(*grandchild, base, 4) ||
            !protect(*grandchild, base, 4096, read | write) || !unmap(*grandchild, base, 8192))
            return false;
        phase = 4;
        FutexKey key;
        uint64_t word;
        if (!acquire_futex_key(*parent, base, true, key, word))
            return false;
        const bool pinned = compress_owned_page(*original, *scratch) == -TU_EAGAIN;
        release_futex_key(key);
        if (!pinned || compress_owned_page(*original, *scratch) || !unmap(*parent, base, 8192) ||
            parent->paged_count || owned::inspect(*original).mappings)
            return false;
        return true;
    };
    const bool okay = run();
    if (grandchild)
        release_space(*grandchild);
    if (child)
        release_space(*child);
    if (parent)
        release_space(*parent);
    original = {};
    memory::deallocate(bytes);
    memory::deallocate(scratch);
    vm::compressed::configure(cap);
    if (!okay)
        console::printf("vm-compression: page transaction phase=%u failed\n", phase);
    else
        console::printf("vm-compression: private pageout, token fork, COW and refault passed\n");
    return okay && !vm::compressed::stats().entries && !vm::compressed::stats().charged_bytes;
}
}

namespace {
bool compressed_page_race_self_test() {
    constexpr uintptr_t address = 0x1600000;
    auto* space = create_space();
    auto* scratch = static_cast<vm::compressed::Scratch*>(
        memory::allocate(sizeof(vm::compressed::Scratch), alignof(vm::compressed::Scratch)));
    owned::Ref source;
    unsigned phase = 0;
    const auto cap = vm::compressed::limit();
    vm::compressed::configure(16u << 20);

    struct Control {
        thread::Completion prepared, resume;
    } control;

    struct Job {
        Space* space;
        thread::Completion* entered = nullptr;
        uint32_t word = 0;
        bool okay = false;
    };

    auto work = [](void* context) {
        auto& job = *static_cast<Job*>(context);
        if (job.entered)
            job.entered->signal();
        job.okay = copy_from(*job.space, &job.word, address, sizeof(job.word));
    };
    auto hook = [](void* context) {
        auto& state = *static_cast<Control*>(context);
        state.prepared.signal();
        state.resume.wait();
    };
    auto join = [](thread::Thread* worker) {
        if (!worker)
            return false;
        if (thread::join(*worker, clock::now() + 5000000000ull) != thread::WaitResult::ready)
            debug::panic("vm-compression", "transaction worker did not retire");
        return thread::reap(*worker);
    };
    auto run = [&] {
        uint32_t value = 42, observed = 99;
        phase = 1;
        if (!space || !scratch || map_anonymous(*space, address, 4096, read | write) != address ||
            !copy_to(*space, address, &value, sizeof(value)))
            return false;
        source = owned::reference(*leaf(*space, address) & address_mask);
        if (compress_owned_page(*source, *scratch))
            return false;
        vm::pager::test_allocations(0);
        const bool failed = !copy_from(*space, &observed, address, sizeof(observed));
        vm::pager::test_allocations(SIZE_MAX);
        if (!failed || observed != 99 || owned::state(*source) != owned::State::compressed)
            return false;
        phase = 2;
        vm::pager::test_restore_hook(hook, &control);
        Job replaced{space};
        auto* worker = thread::create(work, &replaced);
        if (!worker) {
            vm::pager::test_restore_hook(nullptr, nullptr);
            return false;
        }
        bool okay =
            control.prepared.wait(clock::now() + 2000000000ull) == thread::WaitResult::ready;
        value = 77;
        okay = okay && unmap(*space, address, 4096) &&
               map_anonymous(*space, address, 4096, read | write) == address &&
               copy_to(*space, address, &value, sizeof(value));
        control.resume.signal();
        okay = join(worker) && okay;
        vm::pager::test_restore_hook(nullptr, nullptr);
        if (!okay || !replaced.okay || replaced.word != value || space->page_count != 1)
            return false;
        source = {};
        source = owned::reference(*leaf(*space, address) & address_mask);
        if (compress_owned_page(*source, *scratch))
            return false;
        phase = 3;
        control.prepared.reset();
        control.resume.reset();
        vm::pager::test_restore_hook(hook, &control);
        Job first{space}, second{space};
        thread::Completion entered;
        second.entered = &entered;
        auto* a = thread::create(work, &first);
        if (!a) {
            vm::pager::test_restore_hook(nullptr, nullptr);
            return false;
        }
        okay = control.prepared.wait(clock::now() + 2000000000ull) == thread::WaitResult::ready;
        const auto before = vm::pager::stats();
        auto* b = okay ? thread::create(work, &second) : nullptr;
        okay = b && entered.wait(clock::now() + 2000000000ull) == thread::WaitResult::ready && okay;
        const auto deadline = clock::now() + 2000000000ull;
        while (okay && vm::pager::stats().waits == before.waits && clock::now() < deadline)
            thread::yield();
        okay = okay && vm::pager::stats().waits > before.waits;
        control.resume.signal();
        okay = join(a) && okay;
        okay = join(b) && okay;
        vm::pager::test_restore_hook(nullptr, nullptr);
        return okay && first.okay && second.okay && first.word == value && second.word == value &&
               vm::pager::stats().restores == before.restores + 1 && space->page_count == 1;
    };
    const bool okay = run();
    vm::pager::test_restore_hook(nullptr, nullptr);
    vm::pager::test_allocations(SIZE_MAX);
    if (space)
        release_space(*space);
    source = {};
    memory::deallocate(scratch);
    vm::compressed::configure(cap);
    if (okay)
        console::printf(
            "vm-compression: failed restore, unmap/remap and coalesced faults passed\n");
    else
        console::printf("vm-compression: fault race phase=%u failed\n", phase);
    return okay && !vm::compressed::stats().entries && !vm::compressed::stats().charged_bytes;
}
}

namespace {
bool compressed_alias_self_test() {
    constexpr unsigned count = 300;
    constexpr uintptr_t address = 0x1800000;

    struct Storage {
        vm::compressed::Scratch scratch;
        Space* spaces[count]{};
    };

    auto* allocation = memory::allocate(sizeof(Storage));
    auto* storage = allocation ? new (allocation) Storage : nullptr;
    auto* parent = create_space();
    owned::Ref source;
    bool isolated = false;
    unsigned phase = 0;
    const auto cap = vm::compressed::limit();
    vm::compressed::configure(16u << 20);
    auto run = [&] {
        phase = 1;
        uint32_t value = 123, observed;
        if (!storage || !parent || map_anonymous(*parent, address, 4096, read | write) != address ||
            !copy_to(*parent, address, &value, sizeof(value)))
            return false;
        source = owned::reference(*leaf(*parent, address) & address_mask);
        for (auto*& space : storage->spaces) {
            space = fork_space(*parent);
            if (!space)
                return false;
        }
        if (owned::inspect(*source).mappings != count + 1)
            return false;
        isolated = owned::isolate(*source);
        if (!isolated)
            return false;
        phase = 2;
        owned::Cursor cursor;
        owned::Alias aliases[32];
        bool stale = false;
        unsigned visited = owned::snapshot(*source, cursor, aliases, 32, stale);
        for (unsigned i = 0; i < visited; ++i)
            release_space(*aliases[i].space);
        // Remove exactly the next cursor node, and the descriptor's inline tail.
        // Deferred retirement must preserve traversal without dereferencing freed VM metadata.
        release_space(*storage->spaces[267]);
        storage->spaces[267] = nullptr;
        if (!unmap(*parent, address, 4096))
            return false;
        bool blocked = false;
        if (owned::map(*source, *parent, address, true, &blocked) || !blocked)
            return false;
        while (cursor.next) {
            const auto batch = owned::snapshot(*source, cursor, aliases, 32, stale);
            visited += batch;
            for (unsigned i = 0; i < batch; ++i)
                release_space(*aliases[i].space);
        }
        owned::abandon(*source);
        isolated = false;
        if (stale || visited != count - 1 || owned::inspect(*source).mappings != count - 1)
            return false;
        phase = 3;
        if (compress_owned_page(*source, storage->scratch))
            return false;
        for (auto* space : storage->spaces)
            if (space &&
                (space->page_count || owned::entry_page(*leaf(*space, address)) != source.get()))
                return false;
        if (!copy_from(*storage->spaces[0], &observed, address, sizeof(observed)) ||
            observed != value ||
            !copy_from(*storage->spaces[1], &observed, address, sizeof(observed)) ||
            observed != value ||
            (*leaf(*storage->spaces[0], address) & address_mask) !=
                (*leaf(*storage->spaces[1], address) & address_mask))
            return false;
        value = 456;
        if (!copy_to(*storage->spaces[0], address, &value, sizeof(value)) ||
            !copy_from(*storage->spaces[1], &observed, address, sizeof(observed)) ||
            observed != 123)
            return false;
        return true;
    };
    const bool okay = run();
    if (isolated)
        owned::abandon(*source);
    if (storage)
        for (auto* space : storage->spaces)
            if (space)
                release_space(*space);
    if (parent)
        release_space(*parent);
    source = {};
    memory::deallocate(allocation);
    vm::compressed::configure(cap);
    if (okay)
        console::printf(
            "vm-compression: 300 aliases, deferred cursor retirement and shared restore passed\n");
    else
        console::printf("vm-compression: alias transaction phase=%u failed\n", phase);
    return okay && !vm::compressed::stats().entries && !vm::compressed::stats().charged_bytes;
}
}

namespace {
bool compressed_shared_self_test() {
    long error;
    auto* object = create_shared(12288, 0, error, true);
    auto* space = create_space();
    Space* child = nullptr;
    auto* scratch = static_cast<vm::compressed::Scratch*>(
        memory::allocate(sizeof(vm::compressed::Scratch), alignof(vm::compressed::Scratch)));
    const auto cap = vm::compressed::limit();
    vm::compressed::configure(16u << 20);
    owned::Ref page;
    unsigned phase = 0;
    auto run = [&] {
        if (!object || !space || !scratch)
            return false;
        const auto address = map_shared(*space, 0, 12288, read | write, *object, 0, read | write);
        uint32_t value = 42, observed = 0;
        if (address <= 0 || !copy_to(*space, address, &value, sizeof(value)))
            return false;
        phase = 1;
        page = owned::reference(*leaf(*space, address) & address_mask);
        child = fork_space(*space);
        if (!child || compress_owned_page(*page, *scratch) ||
            !copy_from(*child, &observed, address, sizeof(observed)) || observed != value)
            return false;
        value = 77;
        if (!copy_to(*child, address, &value, sizeof(value)) ||
            !copy_from(*space, &observed, address, sizeof(observed)) || observed != value)
            return false;
        phase = 2;
        if (compress_owned_page(*page, *scratch))
            return false;
        vm::pager::test_allocations(0);
        const auto failed = resize_shared(*object, 3000);
        vm::pager::test_allocations(SIZE_MAX);
        if (failed != -TU_ENOMEM || shared_size(*object) != 12288 ||
            owned::state(*page) != owned::State::compressed)
            return false;
        if (resize_shared(*object, 3000) || resize_shared(*object, 8192) ||
            !copy_from(*space, &observed, address, sizeof(observed)) || observed != value)
            return false;
        phase = 3;
        observed = 1;
        if (!copy_from(*space, &observed, address + 3000, sizeof(observed)) || observed)
            return false;
        // With no PTEs the object still owns pageable contents, not a PFN.
        if (!unmap(*space, address, 12288) || !unmap(*child, address, 12288) ||
            compress_owned_page(*page, *scratch) || owned::inspect(*page).mappings ||
            resize_shared(*object, 0))
            return false;
        return true;
    };
    const bool okay = run();
    vm::pager::test_allocations(SIZE_MAX);
    if (child)
        release_space(*child);
    if (space)
        release_space(*space);
    if (object)
        release_shared(*object);
    page = {};
    memory::deallocate(scratch);
    vm::compressed::configure(cap);
    console::printf("vm-compression: shared fork/resize/unmapped pageout phase=%u %s\n", phase,
                    okay ? "passed" : "FAILED");
    return okay && !vm::compressed::stats().entries && !vm::compressed::stats().charged_bytes;
}
}

namespace {
bool compressed_shared_aba_self_test() {
    constexpr uintptr_t address = 0x1a00000;
    long error;
    auto* object = create_shared(4096, 0, error, true);
    auto* first = create_space();
    auto* second = create_space();
    auto* scratch = static_cast<vm::compressed::Scratch*>(
        memory::allocate(sizeof(vm::compressed::Scratch), alignof(vm::compressed::Scratch)));
    const auto cap = vm::compressed::limit();
    vm::compressed::configure(16u << 20);
    owned::Ref source;

    struct Control {
        thread::Completion prepared, resume;
    } control;

    struct Job {
        Space* space;
        uint32_t value = 99;
        bool okay = false;
    } job{second};

    auto run = [&] {
        uint32_t word = 42;
        if (!object || !first || !second || !scratch ||
            map_shared(*first, address, 4096, read | write, *object, 0, read | write) != address ||
            map_shared(*second, address, 4096, read | write, *object, 0, read | write) != address ||
            !copy_to(*first, address, &word, sizeof(word)))
            return false;
        source = owned::reference(*leaf(*first, address) & address_mask);
        if (compress_owned_page(*source, *scratch))
            return false;
        vm::pager::test_restore_hook(
            [](void* p) {
                auto& c = *static_cast<Control*>(p);
                c.prepared.signal();
                c.resume.wait();
            },
            &control);
        auto* worker = thread::create(
            [](void* p) {
                auto& job = *static_cast<Job*>(p);
                job.okay = copy_from(*job.space, &job.value, address, sizeof(job.value));
            },
            &job);
        if (!worker) {
            vm::pager::test_restore_hook(nullptr, nullptr);
            return false;
        }
        bool okay = control.prepared.wait(clock::now() + 2000000000) == thread::WaitResult::ready;
        okay = okay && !resize_shared(*object, 0) && !resize_shared(*object, 4096);
        control.resume.signal();
        if (thread::join(*worker, clock::now() + 5000000000) != thread::WaitResult::ready)
            debug::panic("vm-compression", "shared ABA worker did not retire");
        okay = thread::reap(*worker) && okay;
        vm::pager::test_restore_hook(nullptr, nullptr);
        const auto* slot = object->domain(0).find(0);
        return okay && job.okay && !job.value && slot && slot->page != source.get();
    };
    const bool okay = run();
    if (first)
        release_space(*first);
    if (second)
        release_space(*second);
    if (object)
        release_shared(*object);
    source = {};
    memory::deallocate(scratch);
    vm::compressed::configure(cap);
    console::printf("vm-compression: shared restore/resize ABA %s\n", okay ? "passed" : "FAILED");
    return okay && !vm::compressed::stats().entries && !vm::compressed::stats().charged_bytes;
}
}

namespace {
bool compressed_rollback_self_test() {
    constexpr uintptr_t address = 0x1c00000;
    auto* space = create_space();
    auto* scratch = static_cast<vm::compressed::Scratch*>(
        memory::allocate(sizeof(vm::compressed::Scratch), alignof(vm::compressed::Scratch)));
    cache::Object cache{};
    thread::Completion prepared, resume;

    struct Job {
        Space* space;
        uint32_t value = 99;
        bool okay = false;
    } job{space};

    struct Context {
        vm::compressed::Scratch* scratch;
        bool okay = false;
    } context{scratch};

    const auto cap = vm::compressed::limit();
    vm::compressed::configure(16u << 20);
    auto run = [&] {
        if (!space || !scratch || map_anonymous(*space, address, 4096, read | write) != address)
            return false;
        // Exercise cache-epoch publication on a private prepared page. Its
        // reserved alias becomes collectible before rollback drops ownership.
        space->regions.find(address)->backing->page_cache = &cache;
        fault_prepared = &prepared;
        fault_resume = &resume;
        fault_rollback_context = &context;
        fault_rollback_hook = [](owned::Page& page, void* p) {
            auto& c = *static_cast<Context*>(p);
            c.okay = !compress_owned_page(page, *c.scratch) &&
                     owned::state(page) == owned::State::compressed;
        };
        auto* worker = thread::create(
            [](void* p) {
                auto& j = *static_cast<Job*>(p);
                j.okay = copy_from(*j.space, &j.value, address, sizeof(j.value));
            },
            &job);
        if (!worker)
            return false;
        bool okay = prepared.wait(clock::now() + 2000000000) == thread::WaitResult::ready;
        {
            LockedIrq lock(cache.mappings.lock);
            ++cache.mappings.generation;
        }
        resume.signal();
        if (thread::join(*worker, clock::now() + 5000000000) != thread::WaitResult::ready)
            debug::panic("vm-compression", "rollback worker did not retire");
        okay = thread::reap(*worker) && okay;
        return okay && context.okay && job.okay && !job.value && space->page_count == 1 &&
               !space->paged_count;
    };
    const bool okay = run();
    fault_prepared = fault_resume = nullptr;
    fault_rollback_hook = nullptr;
    fault_rollback_context = nullptr;
    if (space) {
        if (auto* r = space->regions.find(address))
            r->backing->page_cache = nullptr;
        release_space(*space);
    }
    memory::deallocate(scratch);
    vm::compressed::configure(cap);
    console::printf("vm-compression: unpublished alias rollback after PFN retirement %s\n",
                    okay ? "passed" : "FAILED");
    return okay && !vm::compressed::stats().entries && !vm::compressed::stats().charged_bytes;
}
}

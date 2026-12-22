// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

namespace {
bool image_reclaim_self_test(const vfs::Image& image) {
#if TUNIX_EXT2_TEST
    // More than the former 256-region ceiling, spread over enough independent
    // roots to require several bounded reverse-map snapshot batches.
    constexpr unsigned count = 300;
    constexpr uintptr_t base = 0x10000000;

    struct Scratch {
        Space* spaces[count]{};
        Space* child = nullptr;
    };

    auto* storage = memory::allocate(sizeof(Scratch));
    if (!storage)
        return false;
    auto* scratch = new (storage) Scratch;
    auto* object = image.page_cache();
    const auto initial = object ? object->mappings.count() : 0;
    auto reclaim = [&](bool age) {
        return object && object->reclaim_page && object->reclaim_page(object->context, 0, age);
    };
    unsigned phase = 0;
    const auto run = [&] {
        phase = 1;
        uint8_t expected;
        if (!object || image.read(0, &expected, 1))
            return false;
        // Region, backing and first space-membership allocations fail cleanly.
        auto* trial = create_space();
        if (!trial)
            return false;
        bool admitted = false, balanced = true;
        for (size_t budget = 0; budget < 4; ++budget) {
            metadata_budget = budget;
            const bool mapped = map_image(*trial, base, 4096, read, image, 0, 4096, 0);
            metadata_budget = SIZE_MAX;
            if (mapped) {
                admitted = true;
                balanced = unmap(*trial, base, 4096);
                break;
            }
            balanced &= !trial->regions.count() && !trial->page_count &&
                        object->mappings.count() == initial;
        }
        release_space(*trial);
        if (!balanced || !admitted || object->mappings.count() != initial)
            return false;
        for (auto& space : scratch->spaces) {
            space = create_space();
            uint8_t byte = expected ^ 0xff;
            if (!space || !map_image(*space, base, 4096, read | write, image, 0, 4096, 0) ||
                !copy_from(*space, &byte, base, 1) || byte != expected)
                return false;
        }
        if (object->mappings.count() != initial + count)
            return false;
        tunix_sysctl_request setting{};
        auto policy = [&](uint64_t enabled) {
            setting = {};
            setting.version = TUNIX_SYSCTL_VERSION;
            setting.bytes = sizeof(setting);
            setting.operation = TU_SYSCTL_WRITE;
            setting.value = enabled;
            copy(setting.name, "vm.image_reclaim", sizeof("vm.image_reclaim"));
            return !tuning::control(setting);
        };
        if (!policy(0))
            return false;
        const bool disabled = !reclaim(false);
        const bool restored = policy(1);
        if (!disabled || !restored)
            return false;
        auto& locked = *scratch->spaces[0];
        if (memory_lock(locked, TU_MLOCK, base, 4096, 4096) || reclaim(false) ||
            !leaf_resident(locked, base) || memory_lock(locked, TU_MUNLOCKALL, 0, 0, 0))
            return false;
        phase = 2;
        const auto chances = image_metric(6);
        if (reclaim(true) || image_metric(6) < chances + count || !reclaim(true))
            return false;
        for (auto* space : scratch->spaces)
            if (space->page_count || *leaf(*space, base) != image_evicted ||
                !space->regions.find(base))
                return false;

        phase = 3;
        auto& first = *scratch->spaces[0];
        uint8_t byte;
        const auto refaults = image_metric(5);
        if (!copy_from(first, &byte, base, 1) || byte != expected ||
            image_metric(5) != refaults + 1 || !protect(first, base, 4096, 0) || !reclaim(false) ||
            first.page_count || !protect(first, base, 4096, read | write))
            return false;
        FutexKey key;
        uint64_t word;
        if (!acquire_futex_key(first, base, true, key, word))
            return false;
        const bool held =
            key.frame && key.pinned_backing && !reclaim(false) && (*leaf(first, base) & present);
        release_futex_key(key);
        if (!held || !reclaim(false))
            return false;

        // Fork an evicted mapping, then preserve private modified bytes while
        // the canonical page is evicted. A marker owns no resident frame.
        phase = 4;
        scratch->child = fork_space(first);
        if (!scratch->child || scratch->child->page_count ||
            !copy_from(*scratch->child, &byte, base, 1) || byte != expected)
            return false;
        byte ^= 0xff;
        const auto changed = byte;
        if (!copy_to(*scratch->child, base, &byte, 1) || !reclaim(false) ||
            !copy_from(*scratch->child, &byte, base, 1) || byte != changed)
            return false;
        phase = 5;
        for (auto* space : scratch->spaces)
            if (!copy_from(*space, &byte, base, 1) || byte != expected)
                return false;
        metadata_budget = 0;
        const bool without_allocation = reclaim(false);
        metadata_budget = SIZE_MAX;
        if (!without_allocation)
            return false;
        for (auto* space : scratch->spaces)
            if (space->page_count || *leaf(*space, base) != image_evicted)
                return false;

        // Stop a real shared-cache fault between fill and publication. Reclaim
        // cannot free its loaned frame, and the old epoch must not publish it.
        auto race = [&](Space& space, bool replace) {
            thread::Completion prepared, resume;
            struct Job {
                Space* space;
                uint8_t byte = 0;
                bool okay = false;
            } job{&space};
            fault_resume = &resume;
            __atomic_store_n(&fault_prepared, &prepared, __ATOMIC_RELEASE);
            auto* worker = thread::create(
                [](void* pointer) {
                    auto& job = *static_cast<Job*>(pointer);
                    job.okay = copy_from(*job.space, &job.byte, base, 1);
                },
                &job);
            if (!worker) {
                fault_prepared = fault_resume = nullptr;
                return false;
            }
            const auto retries = image_metric(8);
            bool okay = prepared.wait(clock::now() + 5000000000ull) == thread::WaitResult::ready;
            if (okay && replace) {
                const uint8_t replacement = 0x73;
                okay = unmap(space, base, 4096) &&
                       map_anonymous(space, base, 4096, read | write) == base &&
                       copy_to(space, base, &replacement, 1);
            } else if (okay) {
                okay = !reclaim(false); // The prepared fault still owns a temporary frame loan.
            }
            resume.signal();
            okay = thread::join(*worker) == thread::WaitResult::ready && okay;
            okay = thread::reap(*worker) && okay;
            fault_prepared = fault_resume = nullptr;
            return okay && job.okay && job.byte == (replace ? 0x73 : expected) &&
                   (replace || image_metric(8) > retries);
        };
        phase = 6;
        if (!race(*scratch->spaces[0], false))
            return false;
        phase = 7;
        if (!race(*scratch->spaces[1], true))
            return false;
        return true;
    };
    const bool okay = run();
    if (!okay)
        console::printf("image-reclaim-test: phase=%u failed\n", uint64_t(phase));
    if (scratch->child)
        release_space(*scratch->child);
    for (auto* space : scratch->spaces)
        if (space)
            release_space(*space);
    const bool empty = !object || object->mappings.count() == initial;
    scratch->~Scratch();
    memory::deallocate(scratch);
    return okay && empty;
#else
    (void)image;
    return true;
#endif
}
}

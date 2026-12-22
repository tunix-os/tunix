// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/file_cache.hpp>
#include <kernel/storage_profile.hpp>
#include <kernel/clock.hpp>
#include <kernel/tuning.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/heap.hpp>
#include <new>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <kernel/thread.hpp>
#include <kernel/smp.hpp>
#include <kernel/memory.hpp>

#if TUNIX_SELF_TESTS
namespace kernel::cache {
namespace {
struct Backing {
    unsigned reads = 0, writes = 0, flushes = 0;
    unsigned read_runs = 0, write_runs = 0, largest_run = 0;
    long read_error = 0, write_error = 0, flush_error = 0;
    bool hold_flush = false, hold_owner = false, refuse_release = false, hold_read = false;
    bool hold_write = false;
    long owner_error = 0;
    uint64_t generation = 0;
    uint8_t value = 7;
    thread::Completion entered, resume;
};

long read_page(void* p, uint64_t page, void* out) {
    auto& backing = *static_cast<Backing*>(p);
    __atomic_add_fetch(&backing.reads, 1u, __ATOMIC_RELAXED);
    if (backing.read_error)
        return backing.read_error;
    if (backing.hold_read) {
        backing.entered.signal();
        backing.resume.wait();
    }
    auto* data = static_cast<uint8_t*>(out);
    for (size_t i = 0; i < page_size; ++i)
        data[i] = uint8_t(backing.value + page + i);
    return 0;
}

long write_page(void* p, uint64_t page, const void* data) {
    auto& backing = *static_cast<Backing*>(p);
    ++backing.writes;
    if (backing.hold_write && page == 1) {
        backing.entered.signal();
        backing.resume.wait();
    }
    if (backing.write_error)
        return backing.write_error;
    backing.value = *static_cast<const uint8_t*>(data);
    return 0;
}

long read_run(void* p, uint64_t first, void* const* pages, unsigned count) {
    auto& b = *static_cast<Backing*>(p);
    ++b.read_runs;
    if (count > b.largest_run)
        b.largest_run = count;
    for (unsigned i = 0; i < count; ++i)
        if (auto error = read_page(p, first + i, pages[i]))
            return error;
    return 0;
}

long write_run(void* p, uint64_t first, const void* const* pages, unsigned count) {
    auto& b = *static_cast<Backing*>(p);
    ++b.write_runs;
    if (count > b.largest_run)
        b.largest_run = count;
    for (unsigned i = 0; i < count; ++i)
        if (auto error = write_page(p, first + i, pages[i]))
            return error;
    return 0;
}

long flush_pages(void* p) {
    auto& backing = *static_cast<Backing*>(p);
    ++backing.flushes;
    if (backing.hold_flush) {
        backing.entered.signal();
        backing.resume.wait();
    }
    return backing.flush_error;
}

long begin_owner(void* p, uint64_t& owner) {
    auto& backing = *static_cast<Backing*>(p);
    if (backing.hold_owner) {
        backing.entered.signal();
        backing.resume.wait();
    }
    if (backing.owner_error)
        return backing.owner_error;
    owner = ++backing.generation;
    return 0;
}

bool end_owner(void* p) {
    return !static_cast<Backing*>(p)->refuse_release;
}

void require(bool value, unsigned line = __builtin_LINE()) {
    if (!value) {
        console::printf("cache-test: failed at line %u\n", line);
        debug::panic("cache-test", "cache ownership/writeback regression");
    }
}

// Failure fixtures deliberately retain dirty backing for the rest of boot.
alignas(4096) uint8_t replacement_bytes[4 * page_size];
constinit Backing failed_backing;
constinit Object failed{Kind::data, true,        &failed_backing, read_page,
                        write_page, flush_pages, nullptr};
}

void self_test() {
    // One volume can wait indefinitely for a reader or a device while
    // another commits. Cancellation must quiesce both pressure and timers.
    {
        struct Trial {
            unsigned calls = 0;
            thread::Completion entered, resume;
        } slow, fast;

        auto test = [](void* p) {
            auto& t = *static_cast<Trial*>(p);
            ++t.calls;
            t.entered.signal();
            require(t.resume.wait() == thread::WaitResult::ready);
        };
        CommitWork a, b;
        require(a.start(&slow, test) && b.start(&fast, test));
        constexpr uint64_t second = 1000000000;
        a.schedule(clock::now() + 1000000);
        a.schedule(clock::now() + 60 * second);
        require(slow.entered.wait(clock::now() + 5 * second) == thread::WaitResult::ready);
        b.schedule(clock::now() + 60 * second);
        CommitWork::expedite();
        require(fast.entered.wait(clock::now() + 5 * second) == thread::WaitResult::ready);
        b.schedule(clock::now() + 60 * second);
        fast.resume.signal();
        b.retire();
        CommitWork::expedite();
        slow.resume.signal();
        a.retire();
        require(fast.calls == 1 && slow.calls == 1);
        console::write("vfs: independent commit timers, pressure and retirement passed\n");
    }
    // Exercise nested timing across a real park on both available CPUs. Samples
    // follow the current thread, not the CPU on which its scope was entered.
    {
        auto select = [](uint64_t value) {
            tunix_sysctl_request request{};
            request.version = TUNIX_SYSCTL_VERSION;
            request.bytes = sizeof(request);
            request.operation = TU_SYSCTL_WRITE;
            request.value = value;
            const char name[] = "vm.storage_profile";
            for (unsigned i = 0; i < sizeof(name); ++i)
                request.name[i] = name[i];
            require(!tuning::control(request));
        };
        const auto saved = tuning::get(tuning::storage_profile);
        select(8);
        auto probe = [](void*) {
            storage_profile::Scope outer(storage_profile::Phase::ext2_group);
            storage_profile::Scope inner(storage_profile::Phase::ext2_publication);
            thread::sleep_until(clock::now() + 1000000);
        };
        auto* a = thread::create(probe, nullptr, {0});
        auto* b = thread::create(probe, nullptr, {smp::online_count() > 1 ? 1u : 0u});
        require(a && b);
        require(thread::join(*a) == thread::WaitResult::ready && thread::reap(*a));
        require(thread::join(*b) == thread::WaitResult::ready && thread::reap(*b));
        select(saved);
        uint64_t outer_calls = 0, inner_calls = 0, inner_wall = 0;
        for (unsigned cpu = 0; cpu < storage_profile::data.cpu_count; ++cpu) {
            const auto& outer =
                storage_profile::data.rows[cpu][8][unsigned(storage_profile::Phase::ext2_group)];
            const auto& inner =
                storage_profile::data
                    .rows[cpu][8][unsigned(storage_profile::Phase::ext2_publication)];
            outer_calls += outer.calls;
            inner_calls += inner.calls;
            inner_wall += inner.wall_ns;
            require(outer.exclusive_wall_ns <= outer.wall_ns &&
                    outer.exclusive_cpu_ns <= outer.cpu_ns);
        }
        require(outer_calls == 2 && inner_calls == 2 && inner_wall >= 2000000 &&
                !storage_profile::data.invalid);
        console::printf("storage-profile: nested CPU/wall timing across parked threads passed\n");
    }
    require(!statistics().resident);
    const auto initial = counters();
    Backing backing;
    Object object{Kind::data, true, &backing, read_page, write_page, flush_pages, nullptr};
    Lease page;
    require(!acquire(object, 0, page) && page.data()[0] == 7);
    require(!reclaim() && statistics().pinned == 1);
    page.reset();
    require(!acquire(object, 0, page) && backing.reads == 1);
    require(counters().hits == initial.hits + 1 && counters().misses == initial.misses + 1 &&
            counters().fills == initial.fills + 1);
    page.writable()[0] = 9;
    page.reset();
    require(!flush(object) && backing.value == 9 && backing.writes == 1 && backing.flushes == 1);

    // A concurrent writer after the page write but before the device fence must
    // leave its newer dirty version present when that older fence completes.
    require(!acquire(object, 0, page));
    page.writable()[0] = 11;
    page.reset();
    object.max_io_pages = 4;
    object.write_pages = write_run;
    backing.hold_flush = true;

    struct Job {
        Object* object;
        long error = -1;
    } job{&object};

    auto* worker = thread::create(
        [](void* p) {
            auto& job = *static_cast<Job*>(p);
            job.error = flush(*job.object);
        },
        &job, {smp::online_count() > 1 ? 1u : 0u});
    require(worker);
    require(backing.entered.wait() == thread::WaitResult::ready);
    require(freeze(object) == -TU_EBUSY); // Admission never waits for writeback.
    require(!acquire(object, 0, page));
    page.writable()[0] = 13;
    page.reset();
    // A page first dirtied after the captured tail belongs to the next flush.
    require(!acquire(object, 1, page));
    page.writable()[0] = 13;
    page.reset();
    backing.resume.signal();
    require(thread::join(*worker) == thread::WaitResult::ready && !job.error);
    require(thread::reap(*worker) && statistics().dirty == 2);
    backing.hold_flush = false;
    require(!flush(object) && backing.value == 13 && !statistics().dirty);
    require(reclaim() == 2 && object.references == 1);

    backing.read_error = -TU_EIO;
    require(acquire(object, 1, page) == -TU_EIO && !page);
    backing.read_error = 0;
    require(!acquire(object, 1, page));
    page.reset();
    reclaim();

    // Dirty data cannot consume the reserve. Metadata has independent admission
    // and can still issue its writeback with all ordinary data slots occupied.
    for (unsigned i = 0; i < capacity - metadata_reserve; ++i) {
        require(!acquire(object, i, page));
        require(page.writable());
        page.reset();
    }
    require(acquire(object, capacity, page) == -TU_EAGAIN);
    Object metadata{Kind::metadata, true, &backing, read_page, write_page, flush_pages, nullptr};
    for (unsigned i = 0; i < metadata_reserve; ++i) {
        require(!acquire(metadata, i, page));
        require(page.writable());
        page.reset();
    }
    require(statistics().resident == capacity && !reclaim());
    backing.write_error = -TU_EAGAIN;
    require(flush(metadata) == -TU_EAGAIN && !metadata.failure);
    backing.write_error = 0;
    require(!flush(metadata) && reclaim() == metadata_reserve);
    require(!flush(object) && reclaim() == capacity - metadata_reserve);
    require(object.references == 1 && metadata.references == 1);

    require(!acquire(object, 0, page));
    require(freeze(object) == -TU_EBUSY);
    page.reset();
    const auto reads_before = backing.reads;
    backing.value = 29; // Simulate an external write before the stable epoch.
    require(!freeze(object) && !freeze(object));
    require(!acquire(object, 0, page) && page.data()[0] == 29 && !page.writable());
    require(backing.reads == reads_before + 1);
    page.reset();
    require(flush(object) == -TU_EROFS && !object.failure);
    thaw(object);
    require(!acquire(object, 0, page) && !page.writable());
    page.reset();
    thaw(object);
    require(!acquire(object, 0, page) && page.writable());
    page.reset();
    require(freeze(object) == -TU_EBUSY);
    require(!flush(object));
    require(reclaim() == 1 && object.references == 1);

    {
        Backing exclusive;
        Object owned{Kind::data, true, &exclusive, read_page, write_page, flush_pages, nullptr};
        owned.begin_write = begin_owner;
        owned.end_write = end_owner;
        uint64_t epoch = 0;
        require(!acquire(owned, 0, page) && claim(owned, epoch) == -TU_EBUSY && !epoch);
        page.reset();
        exclusive.owner_error = -TU_EAGAIN;
        require(claim(owned, epoch) == -TU_EAGAIN && !owned.exclusive);
        exclusive.owner_error = 0;
        exclusive.hold_owner = true;

        struct ClaimJob {
            Object* object;
            uint64_t epoch = 0;
            long error = -1;
        } claim_job{&owned};

        auto* claimant = thread::create(
            [](void* p) {
                auto& job = *static_cast<ClaimJob*>(p);
                job.error = claim(*job.object, job.epoch);
            },
            &claim_job, {smp::online_count() > 1 ? 1u : 0u});
        require(claimant && exclusive.entered.wait() == thread::WaitResult::ready);
        require(acquire(owned, 0, page) == -TU_EBUSY && freeze(owned) == -TU_EBUSY);
        exclusive.resume.signal();
        require(thread::join(*claimant) == thread::WaitResult::ready && thread::reap(*claimant));
        require(!claim_job.error && claim_job.epoch && owned.exclusive == claim_job.epoch);
        epoch = claim_job.epoch;
        require(acquire(owned, 0, page) == -TU_EBUSY && flush(owned) == -TU_EBUSY);
        require(!acquire(owned, 0, page, epoch) && unclaim(owned, epoch) == -TU_EBUSY);
        page.writable()[0] = 42;
        page.reset();
        require(unclaim(owned, epoch) == -TU_EBUSY && !flush(owned, epoch));
        exclusive.refuse_release = true;
        require(unclaim(owned, epoch) == -TU_EBUSY && owned.exclusive == epoch);
        exclusive.refuse_release = false;
        require(!unclaim(owned, epoch) && !owned.exclusive);
        exclusive.hold_owner = false;
        uint64_t next = 0;
        require(!claim(owned, next) && next != epoch);
        require(acquire(owned, 0, page, epoch) == -TU_EBUSY && unclaim(owned, epoch) == -TU_EINVAL);
        require(!acquire(owned, 0, page, next) && page.data()[0] == 42);
        page.reset();
        require(!unclaim(owned, next) && owned.references == 1);
    }
    console::write(
        "vfs: exclusive cache admission, raced acquisition, stale epochs and retained ownership passed\n");

    // Dynamic frames return to the physical allocator, including failed fills.
    // Increasing the budget does not itself allocate data pages.
    reclaim(maximum_capacity);
    fail_next_descriptor_allocation();
    require(configure(256) == -TU_ENOMEM && statistics().budget == capacity);
    require(!configure(256) && !statistics().frames);
    // A failed radix split cannot consume the metadata reserve. An
    // emergency entry stays findable alongside later regular insertions.
    require(!acquire(object, 0, page));
    page.reset();
    fail_next_branch_allocation();
    require(!acquire(object, 1, page));
    page.reset();
    require(!acquire(object, 2, page));
    page.reset();
    require(!acquire_resident(object, 1, page) && page.data()[0] == uint8_t(backing.value + 1));
    require(invalidate(object, 0, 3) == -TU_EBUSY);
    page.reset();
    require(!invalidate(object, 0, 3) && object.references == 1);
    reclaim(maximum_capacity);
    // A succession of retired names needs only one backing frame. Refill it
    // from the new key each time, including after the replacement clock wraps.
    for (unsigned i = 0; i < 2 * budget(); ++i) {
        require(!acquire(object, i, page) && page.data()[0] == uint8_t(backing.value + i));
        page.reset();
        require(!invalidate(object, i, 1) && metric(4) == 1);
    }
    reclaim(maximum_capacity);
    require(!metric(4));
    const auto frames_before = memory::pages.free_pages();
    for (unsigned i = 0; i < 200; ++i) {
        require(!acquire(object, i, page));
        page.writable()[0] = 55;
        page.reset();
    }
    require(statistics().resident == 200 && statistics().frames == 200 &&
            statistics().dirty == 200);
    const auto write_start = backing.writes, fence_start = backing.flushes;
    require(!flush(object) && backing.writes == write_start + 200 &&
            backing.flushes == fence_start + 2 && !statistics().dirty);
    require(configure(capacity) == -TU_EBUSY);
    require(reclaim(maximum_capacity) == 200 && !statistics().frames);
    const auto refault_count = metric(0), hit_count = metric(2);
    const auto reads_before_resident = backing.reads;
    require(acquire_resident(object, 0, page) == -TU_EAGAIN &&
            backing.reads == reads_before_resident);
    require(!acquire(object, 0, page) && metric(0) == refault_count + 1);
    page.reset();
    require(!acquire_resident(object, 0, page) && metric(2) > hit_count);
    page.reset();
    require(!reclaim(maximum_capacity, true)); // Clear reference, retain hot data.
    require(!reclaim(maximum_capacity, true)); // Demote hot to cold.
    require(reclaim(maximum_capacity, true) == 1 && object.references == 1);
    console::write("vfs: dynamic descriptor OOM, sharded hits and hot/cold refault aging passed\n");
    // More than one writeback window, dirtied backwards over a dense
    // range with holes. Every callback must see the matching page bytes,
    // and logical ordering must survive a batch boundary.
    {
        struct Probe {
            unsigned next = 0, calls = 0;
        } probe;

        Object vector{Kind::data, true, &probe, nullptr, nullptr, nullptr, nullptr};
        vector.read = [](void*, uint64_t, void* out) -> long {
            __builtin_memset(out, 0, page_size);
            return 0;
        };
        vector.write = [](void*, uint64_t, const void*) -> long { return -TU_EIO; };
        vector.flush = [](void*) -> long { return 0; };
        vector.max_write_pages = write_io_pages;
        vector.write_vector = [](void* p, WriteVector input) -> long {
            auto& progress = *static_cast<Probe*>(p);
            ++progress.calls;
            for (unsigned i = 0; i < input.count; ++i) {
                if (progress.next % 4 == 3)
                    ++progress.next;
                require(input.page(i) == progress.next &&
                        *static_cast<const uint8_t*>(input.data(i)) == progress.next);
                ++progress.next;
            }
            return 0;
        };
        auto dirty_reverse = [&] {
            for (unsigned i = 200; i--;) {
                if (i % 4 == 3)
                    continue;
                require(!acquire(vector, i, page));
                page.writable()[0] = i;
                page.reset();
            }
        };
        vector.managed = true;
        dirty_reverse();
        // Flights walk page keys rather than insertion order. A second
        // flight must skip pending entries while advancing past clean gaps.
        uint64_t cursor = 0;
        require(WritebackBatch::dense_window(vector, cursor) && !cursor);
        {
            WritebackBatch first, second;
            require(!first.claim(vector, 4, &cursor) && first.count() == 3 && cursor == 4);
            uint64_t overlap = 1;
            require(!second.claim(vector, 4, &overlap) && second.count() == 1 &&
                    second.page(0) == 4 && overlap == 5);
            require(!first.capture(replacement_bytes));
            for (unsigned i = 0; i < first.count(); ++i)
                require(first.page(i) == i && replacement_bytes[i * page_size] == i);
            require(!first.finish(-TU_EAGAIN) && !second.finish(-TU_EAGAIN));
            require(vector.dirty_pages == 150 && !vector.failure);
        }
        // A single distant write must prevent a linear walk over a huge hole.
        constexpr uint64_t distant = 1ull << 32;
        require(!acquire(vector, distant, page));
        page.writable()[0] = 1;
        page.reset();
        require(!WritebackBatch::dense_window(vector, cursor));
        {
            WritebackBatch tail;
            cursor = distant;
            require(!tail.claim(vector, 4, &cursor) && tail.count() == 1 &&
                    tail.page(0) == distant && !tail.capture(replacement_bytes));
            require(tail.finish(0) == 1);
        }
        require(!invalidate(vector, distant, 1));
        // Clear the conservative dirty envelope before the ordinary drain.
        require(!invalidate(vector, 0, 200, 0, true, true));
        vector.managed = false;
        dirty_reverse();
        require(!flush(vector) && probe.next == 199 && probe.calls == 2 && !vector.dirty_pages);
        require(!invalidate(vector, 0, 200));
        reclaim(maximum_capacity);
    }
    require(memory::pages.free_pages() == frames_before && !configure(capacity));
    {
        // Fill every ordinary slot with clean managed pages. A metadata
        // stream can still rotate through its progress reserve. A new data
        // miss requires its owner to return a slot, even after a clock wrap.
        Object managed{Kind::data, false, &backing, read_page, nullptr, nullptr, nullptr};
        managed.managed = true;
        for (unsigned i = 0; i < capacity - metadata_reserve; ++i) {
            require(!acquire(managed, i, page));
            page.reset();
        }
        for (unsigned i = 0; i < 3 * metadata_reserve; ++i) {
            require(!acquire(metadata, i, page));
            page.reset();
        }
        require(acquire(object, capacity, page) == -TU_EAGAIN);
        require(!invalidate(managed, 2, 1) && !acquire(object, capacity, page));
        page.reset();
        require(!invalidate(managed, 0, capacity) && managed.references == 1);
        reclaim(maximum_capacity);
        require(!statistics().frames && !statistics().resident);
        // Cross a chunk boundary without using whole chunks. Regrowing a
        // partially retired clock must neither lose nor duplicate a slot.
        for (unsigned pass = 0; pass < 2; ++pass) {
            const auto slots = capacity + 7;
            require(!configure(slots));
            for (unsigned i = 0; i < slots - metadata_reserve; ++i) {
                require(!acquire(managed, i, page));
                page.reset();
            }
            require(configure(capacity) == -TU_EBUSY);
            require(!invalidate(managed, 0, slots) && managed.references == 1);
            reclaim(maximum_capacity);
            require(!configure(capacity));
        }
    }
    console::write(
        "vfs: managed retirement, physical replacement and partial pool resize passed\n");
    {
        Backing grouped;
        Object target{Kind::data, true, &grouped, read_page, write_page, flush_pages, nullptr};
        target.managed = true;
        ReplacementPin storage[4];
        ReplacementPin* pins[]{&storage[0], &storage[1], &storage[2], &storage[3]};
        uint64_t indices[]{1, 3, 2, 0}; // Publication must order locks, not payloads.
        require(!acquire(target, 1, page));
        const auto original = page.data()[0];
        page.reset();
        const auto reads = grouped.reads;
        fail_next_frame_allocation();
        require(prepare_replacements(target, indices, pins, 4) == -TU_ENOMEM);
        require(!acquire_resident(target, 1, page) && page.data()[0] == original);
        page.reset();
        require(!invalidate(target, 0, 4) && target.references == 1);
        reclaim(maximum_capacity);
        const auto free = memory::pages.free_pages();
        // Retain the first installed frame. The failed second assignment
        // must return every unclaimed frame in the allocator batch.
        fail_next_frame_allocation(1);
        require(prepare_replacements(target, indices, pins, 4) == -TU_ENOMEM);
        require(memory::pages.free_pages() == free - 1 && statistics().frames == 1);
        require(!invalidate(target, 0, 4) && target.references == 1);
        const void* input[4];
        for (unsigned i = 0; i < 4; ++i) {
            auto* out = replacement_bytes + i * page_size;
            input[i] = out;
            for (unsigned j = 0; j < page_size; ++j)
                out[j] = uint8_t(i * 31 + j);
        }
        // A complete prefill is still invisible. Release without publishing
        // and prove the previously private frames are all reclaimable.
        require(!prepare_replacements(target, indices, pins, 4, replacement_bytes));
        require(acquire_resident(target, 3, page) == -TU_EAGAIN && !target.dirty_pages);
        release_replacements(pins, 4);
        require(!invalidate(target, 0, 4) && target.references == 1);
        require(!prepare_replacements(target, indices, pins, 4, replacement_bytes));
        require(grouped.reads == reads && acquire_resident(target, 3, page) == -TU_EAGAIN);
        require(invalidate(target, 0, 4) == -TU_EBUSY);
        ReplacementPin* duplicates[]{pins[0], pins[0]};
        require(publish_replacements(target, duplicates, input, 2) == -TU_EINVAL);
        target.writable = false;
        require(publish_replacements(target, pins, input, 4) == -TU_EROFS && !target.dirty_pages);
        target.writable = true;
        require(!publish_replacements(target, pins, input, 4) && target.dirty_pages == 4);
        release_replacements(pins, 4);
        for (unsigned i = 0; i < 4; ++i) {
            require(!acquire_resident(target, indices[i], page));
            require(page.data()[0] == uint8_t(i * 31) &&
                    page.data()[page_size - 1] == uint8_t(i * 31 + page_size - 1));
            page.reset();
        }
        require(!flush(target) && !invalidate(target, 0, 4) && target.references == 1);
        {
            ResidentBatch resident;
            require(!acquire(target, 0, page));
            page.reset();
            require(resident.acquire(target, 0, 4) == -TU_EAGAIN);
            require(!invalidate(target, 0, 1)); // Failed prefix dropped all pins.
            for (unsigned i = 0; i < 4; ++i) {
                require(!acquire(target, i, page));
                page.reset();
            }
            require(!resident.acquire(target, 0, 4));
            require(resident.store(0, replacement_bytes, page_size) == -TU_EINVAL);
            require(!target.dirty_pages);
            target.writable = false;
            require(resident.store(1, replacement_bytes, 4 * page_size - 1) == -TU_EROFS);
            target.writable = true;
            require(!resident.store(1, replacement_bytes, 4 * page_size - 1));
            require(target.dirty_pages == 4);
            uint8_t pair[2];
            require(!resident.read(page_size - 1, pair, sizeof(pair)));
            require(pair[0] == replacement_bytes[page_size - 2] &&
                    pair[1] == replacement_bytes[page_size - 1]);
        }
        require(!flush(target) && !invalidate(target, 0, 4) && target.references == 1);
        {
            // Fault-around must skip private or busy pages. A batch
            // publication transfers the pins exactly once, in page order.
            FramePin probe[4];
            FramePin::try_range(target, 0, 4, 2, probe);
            for (auto& pin : probe)
                require(!pin);
            for (unsigned i = 0; i < 3; ++i) {
                require(!acquire(target, i, page));
                page.reset();
            }
            require(!acquire(target, 1, page)); // current contents owner
            FramePin::try_range(target, 0, 4, 2, probe);
            require(probe[0] && !probe[1] && !probe[2] && !probe[3]);
            page.reset();
            probe[0].reset();
            require(!acquire(target, 3, page));
            page.reset();
            FramePin::try_range(target, 0, 4, 1, probe);
            require(probe[0] && !probe[1] && probe[2] && probe[3]);
            for (auto& pin : probe)
                pin.reset();
            FramePin owners[4];
            ResidentBatch batch;
            require(!batch.acquire(target, 0, 4));
            require(batch.writable_frames(owners, 3) == -TU_EINVAL);
            target.writable = false;
            require(batch.writable_frames(owners, 4) == -TU_EROFS);
            require(!target.dirty_pages && !owners[0] && !owners[3]);
            target.writable = true;
            require(!batch.writable_frames(owners, 4) && target.dirty_pages == 4);
            require(batch.writable_frames(owners, 4) == -TU_EINVAL);
            for (unsigned i = 0; i < 4; ++i)
                require(owners[i].physical() &&
                        (!i || owners[i].physical() != owners[i - 1].physical()));
            require(!flush(target) && invalidate(target, 0, 4) == -TU_EBUSY);
        }
        require(!invalidate(target, 0, 4) && target.references == 1);
        auto completion_limit = [](uint64_t value) {
            tunix_sysctl_request request{};
            request.version = TUNIX_SYSCTL_VERSION;
            request.bytes = sizeof(request);
            request.operation = TU_SYSCTL_WRITE;
            request.value = value;
            const char name[] = "vm.io_completion_pages";
            for (unsigned i = 0; i < sizeof(name); ++i)
                request.name[i] = name[i];
            require(!tuning::control(request));
        };
        const auto saved_limit = tuning::get(tuning::io_completion_pages);
        const unsigned limits[]{1, 3, 64};
        for (auto limit : limits) {
            completion_limit(limit);
            for (unsigned i = 0; i < 4; ++i)
                require(!store(target, i * page_size, input[i], page_size));
            WritebackBatch snapshot, duplicate;
            require(!snapshot.claim(target, 4) && snapshot.count() == 4);
            require(duplicate.claim(target, 4) == -TU_EAGAIN);
            require(snapshot.capture(nullptr) == -TU_EINVAL);
            require(!snapshot.finish(-TU_EAGAIN) && target.dirty_pages == 4);
            require(!snapshot.claim(target, 4) && !snapshot.capture(replacement_bytes));
            require(snapshot.capture(replacement_bytes) == -TU_EINVAL);
            require(invalidate(target, 0, 4) == -TU_EBUSY);
            // Completion may clean only the version copied into its private snapshot.
            const uint8_t redirty = 123;
            require(!store(target, page_size, &redirty, 1));
            snapshot.finish(0);
            require(target.dirty_pages == 1);
            require(!snapshot.claim(target, 4) && !snapshot.capture(replacement_bytes) &&
                    snapshot.count() == 1);
            snapshot.finish(-TU_EAGAIN);
            require(target.dirty_pages == 1 && !target.failure);
            require(!snapshot.claim(target, 4) && !snapshot.capture(replacement_bytes));
            target.context = &snapshot;
            target.completion_clean = true;
            target.drain_async_write = [](void* p, unsigned& completed) -> long {
                completed = static_cast<WritebackBatch*>(p)->finish(0);
                return 0;
            };
            const auto detached_progress = writeback(target, 1);
            require(!detached_progress.error && detached_progress.pages == 1 &&
                    !target.dirty_pages);
            target.drain_async_write = nullptr;
            target.context = &grouped;
            require(!flush(target) && !invalidate(target, 0, 4) && target.references == 1);
        }
        completion_limit(saved_limit);
        console::write(
            "vfs: detached write snapshots, redirty versions and refused admission passed\n");
        ReadBatch read_batch;
        require(!read_batch.prepare(target, 0, 4));
        require(acquire_resident(target, 0, page) == -TU_EAGAIN);
        require(invalidate(target, 0, 4) == -TU_EBUSY);
        // An intervening writer wins; cancelled reads cannot erase or overwrite it.
        require(!store(target, page_size, input[0], page_size));
        require(!read_batch.lock());
        read_batch.finish(false);
        require(!acquire_resident(target, 1, page) &&
                page.data()[0] == static_cast<const uint8_t*>(input[0])[0]);
        page.reset();
        require(!flush(target) && !invalidate(target, 0, 4) && target.references == 1);
        require(!read_batch.prepare(target, 0, 4) && read_batch.lock());
        for (unsigned i = 0; i < 4; ++i)
            for (unsigned j = 0; j < page_size; ++j)
                static_cast<uint8_t*>(read_batch.data(i))[j] = uint8_t(71 + i);
        read_batch.finish(true);
        for (unsigned i = 0; i < 4; ++i) {
            require(!acquire_resident(target, i, page) && page.data()[0] == 71 + i);
            page.reset();
        }
        require(!invalidate(target, 0, 4) && target.references == 1);
        console::write(
            "vfs: detached read pins, writer precedence, cancellation and publication passed\n");
        reclaim(maximum_capacity);
        require(memory::pages.free_pages() == frames_before);
        console::write(
            "vfs: batched replacement allocation rollback, ordered publication and pin release passed\n");
    }
    fail_next_frame_allocation();
    require(acquire(object, 0, page) == -TU_ENOMEM && !page);
    reclaim(maximum_capacity);
    require(object.references == 1 && memory::pages.free_pages() == frames_before);
    uint8_t crossed[19];
    require(!cache::read(object, page_size - 7, crossed, sizeof(crossed)));
    for (unsigned i = 0; i < sizeof(crossed); ++i) {
        const auto offset = page_size - 7 + i;
        require(crossed[i] == uint8_t(backing.value + offset / page_size + offset % page_size));
    }
    require(cache::read(object, UINT64_MAX - 1, crossed, 3) == -TU_EINVAL);
    reclaim(maximum_capacity);

    const auto reads_start = backing.reads;
    backing.hold_read = true;

    struct Fill {
        Object* object;
        long error = -1;
        uint8_t value = 0;
    } fills[2]{{&object}, {&object}};

    const auto fill = [](void* context) {
        auto& job = *static_cast<Fill*>(context);
        Lease lease;
        job.error = acquire(*job.object, 9, lease);
        if (!job.error)
            job.value = lease.data()[0];
    };
    auto* first = thread::create(fill, &fills[0], {0});
    require(first && backing.entered.wait() == thread::WaitResult::ready);
    auto* second = thread::create(fill, &fills[1], {smp::online_count() > 1 ? 1u : 0u});
    require(second);
    backing.resume.signal();
    require(thread::join(*first) == thread::WaitResult::ready && thread::reap(*first));
    require(thread::join(*second) == thread::WaitResult::ready && thread::reap(*second));
    backing.hold_read = false;
    require(!fills[0].error && !fills[1].error && fills[0].value == fills[1].value &&
            backing.reads == reads_start + 1);
    reclaim(maximum_capacity);
    require(object.references == 1 && !statistics().frames);
    console::write(
        "vfs: dynamic cache frames, budgets, OOM, buffered reads and concurrent fill passed\n");

    // Scoped completion must leave unrelated dirty pages indexed. Dependency
    // order is observable even when the first fence refuses without submission.
    {
        Backing data_backing, meta_backing;
        Object data{Kind::data, true, &data_backing, read_page, write_page, flush_pages, nullptr};
        Object meta{Kind::metadata, true,        &meta_backing, read_page,
                    write_page,     flush_pages, nullptr};
        for (unsigned i = 0; i < 2; ++i) {
            require(!acquire(data, i, page) && page.writable());
            page.reset();
            require(!acquire(meta, i, page) && page.writable());
            page.reset();
        }
        Dependency dependencies[]{{&data, 0, 1}, {&meta, 0, 1}};
        data_backing.flush_error = -TU_EAGAIN;
        require(complete(dependencies, 2) == -TU_EAGAIN && !meta_backing.writes &&
                data.dirty_pages == 2 && meta.dirty_pages == 2);
        data_backing.flush_error = 0;
        require(!complete(dependencies, 2) && data.dirty_pages == 1 && meta.dirty_pages == 1);
        require(data.dirty_head && meta.dirty_head);
        dependencies[1].count = 0;
        const auto writes = data_backing.writes;
        require(complete(dependencies, 2) == -TU_EINVAL && data_backing.writes == writes);
        require(!flush(data) && !flush(meta));
        reclaim(maximum_capacity);
        require(!data.dirty_head && !meta.dirty_head && data.references == 1 &&
                meta.references == 1);
    }
    // Dirty admission and background fairness belong to a device, not to each
    // inode independently. A second device progresses between sibling files.
    {
        Backing first_backing, second_backing, third_backing, parent_backing;
        Object parent{Kind::metadata, true,        &parent_backing, read_page,
                      write_page,     flush_pages, nullptr};
        Object first{Kind::data, true, &first_backing, read_page, write_page, flush_pages, nullptr};
        Object second{Kind::data, true,        &second_backing, read_page,
                      write_page, flush_pages, nullptr};
        Object third{Kind::data, true, &third_backing, read_page, write_page, flush_pages, nullptr};
        first.budget_parent = second.budget_parent = &parent;
        unsigned a, b;
        require(!begin_shared_publication(first, 40, a));
        require(parent.descendant_reserved == 40);
        require(!begin_publication(parent, 10));
        require(parent.reserved_dirty == 10 && parent.descendant_reserved == 40);
        end_publication(parent);
        require(!parent.reserved_dirty && parent.descendant_reserved == 40);
        require(begin_shared_publication(second, 40, b) == -TU_EAGAIN);
        require(!begin_shared_publication(third, 40, b));
        end_shared_publication(third, 40, b);
        end_shared_publication(first, 40, a);
        require(!parent.descendant_reserved);
        auto mark = [&](Object& o) {
            require(!acquire(o, 0, page) && page.writable());
            page.reset();
        };
        mark(first);
        mark(second);
        mark(third);
        require(parent.descendant_dirty == 2);
        require(writeback_step() && first_backing.writes == 1 && !second_backing.writes &&
                !third_backing.writes);
        require(writeback_step() && third_backing.writes == 1 && !second_backing.writes);
        require(writeback_step() && second_backing.writes == 1 && !parent.descendant_dirty);
        auto age = [](uint64_t value) {
            tunix_sysctl_request request{};
            request.version = TUNIX_SYSCTL_VERSION;
            request.bytes = sizeof(request);
            request.operation = TU_SYSCTL_WRITE;
            request.value = value;
            const char name[] = "vm.dirty_age_ms";
            for (unsigned i = 0; i < sizeof(name); ++i)
                request.name[i] = name[i];
            require(!tuning::control(request));
        };
        const auto saved_age = tuning::get(tuning::dirty_age_ms);
        age(60000);
        mark(first);
        require(!writeback_step(false) && first.dirty_pages == 1);
        require(writeback_step() && !first.dirty_pages); // Pressure ignores age.
        age(0);
        mark(first);
        require(writeback_step(false) && !first.dirty_pages);
        age(saved_age);
        first.completion_clean = true;
        const auto fences = first_backing.flushes;
        mark(first);
        require(writeback_step() && !first.dirty_pages && first_backing.flushes == fences);
        // Completed pages can disappear, but an explicit sync still fences the
        // device: dirty residency is not the record of persistence obligations.
        require(!invalidate(first, 0, UINT64_MAX / page_size));
        require(!flush(first) && first_backing.flushes == fences + 1);
        for (unsigned i = 0; i < 3; ++i) {
            require(!acquire(first, i, page) && page.writable());
            page.reset();
        }
        const auto partial = writeback(first, 1);
        require(!partial.error && partial.pages == 1 && first.dirty_pages == 2 &&
                first_backing.flushes == fences + 1);
        require(!has_dirty(first, 0, 1) && has_dirty(first, 1, 2) && !has_dirty(first, 3, 64));
        const auto range = writeback(first, 1, 0, false, 2, 1);
        require(!range.error && range.pages == 1 && first.dirty_pages == 1);
        require(!has_dirty(first, 2, 1) && has_dirty(first, 1, 1));
        require(!writeback(first, 1).error && !first.dirty_pages);
        for (unsigned i = 0; i < 2; ++i) {
            require(!acquire(first, i, page) && page.writable());
            page.reset();
        }
        first_backing.hold_write = true;
        Job completion_job{&first};
        auto* completing = thread::create(
            [](void* p) {
                auto& j = *static_cast<Job*>(p);
                j.error = writeback(*j.object, 2).error;
            },
            &completion_job, {smp::online_count() > 1 ? 1u : 0u});
        require(completing && first_backing.entered.wait() == thread::WaitResult::ready);
        // Page zero's I/O is complete while page one still owns a ticket. A new
        // version of zero must survive this completion-only batch, with no fence.
        mark(first);
        first_backing.resume.signal();
        require(thread::join(*completing) == thread::WaitResult::ready && !completion_job.error);
        require(thread::reap(*completing) && first.dirty_pages == 1 &&
                first_backing.flushes == fences + 1);
        first_backing.hold_write = false;
        require(!flush(first) && first_backing.flushes == fences + 2);
        mark(first);
        const auto before_fence_writes = first_backing.writes;
        require(!fence(first) && first_backing.flushes == fences + 3);
        require(first.dirty_pages == 1 && first_backing.writes == before_fence_writes);
        require(!writeback(first, 1).error && !first.dirty_pages);
        // A later persistence error cannot disappear because completion cleaned
        // the cache. The sticky failure prevents reuse even with zero dirties.
        first_backing.flush_error = -TU_EIO;
        require(fence(first) == -TU_EIO && first.failure == -TU_EIO);
        first_backing.flush_error = first.failure = 0; // Test-only recovery.
        reclaim(maximum_capacity);
        require(first.references == 1 && second.references == 1 && third.references == 1 &&
                parent.references == 1 && !parent.members_head);
    }
    console::write(
        "vfs: scoped dependency completion, device fairness and dirty-age admission passed\n");

    // Production range adapters merge missing runs around existing cached pages.
    // Four-page transfer limits must hold for both foreground and queued I/O.
    object.max_io_pages = 4;
    object.read_pages = read_run;
    object.write_pages = write_run;
    static uint8_t range[9 * page_size];
    backing.largest_run = backing.read_runs = backing.write_runs = 0;
    require(!acquire(object, 2, page));
    page.reset();
    require(!cache::read(object, 0, range, sizeof(range)));
    require(backing.read_runs == 3 && backing.largest_run <= 4);
    for (size_t i = 0; i < sizeof(range); ++i)
        require(range[i] == uint8_t(backing.value + i / page_size + i % page_size));
    reclaim(maximum_capacity);

    require(!freeze(object));
    require(prefetch(object, 20, 4) && !prefetch(object, 24, 4));
    require(readahead_step());
    const auto prefetched = backing.reads;
    require(!acquire(object, 23, page) && backing.reads == prefetched);
    page.reset();
    const auto retained_refs = object.references;
    require(prefetch(object, 24, 4));
    const auto generation = object.read_generation;
    cancel_readahead(object);
    require(object.read_generation == generation + 1 && object.references == retained_refs);
    require(!readahead_step());
    require(prefetch(object, 24, 4));
    drain_readahead(object);
    require(!readahead_step() && backing.reads == prefetched);
    // Force selection before cancellation. Production admission never waits;
    // this fixture pauses there to exercise the otherwise tiny generation race.
    backing.entered.reset();
    backing.resume.reset();
    object.enter_read_ahead = [](void* p, uint64_t, uint64_t, unsigned, uint64_t& token) -> long {
        auto& b = *static_cast<Backing*>(p);
        b.entered.signal();
        require(b.resume.wait() == thread::WaitResult::ready);
        token = UINT64_C(0x123456789abcdef0);
        return 0;
    };
    object.leave_read_ahead = [](void*, uint64_t token) {
        require(token == UINT64_C(0x123456789abcdef0));
    };
    require(prefetch(object, 30, 2));
    auto* selected_reader = thread::create([](void*) { require(readahead_step()); }, nullptr);
    require(selected_reader && backing.entered.wait() == thread::WaitResult::ready);
    cancel_readahead(object);
    backing.resume.signal();
    require(thread::join(*selected_reader) == thread::WaitResult::ready &&
            thread::reap(*selected_reader));
    require(backing.reads == prefetched && object.references == retained_refs);
    object.enter_read_ahead = [](void*, uint64_t, uint64_t, unsigned, uint64_t&) -> long {
        return -TU_EAGAIN;
    };
    object.leave_read_ahead = [](void*, uint64_t) { require(false); };
    require(prefetch(object, 32, 2) && readahead_step());
    require(backing.reads == prefetched && object.references == retained_refs);
    object.enter_read_ahead = nullptr;
    object.leave_read_ahead = nullptr;
    backing.read_error = -TU_EIO;
    require(prefetch(object, 40, 2) && readahead_step());
    backing.read_error = 0;
    require(!acquire(object, 40, page)); // Failed speculative fill is retryable.
    page.reset();
    thaw(object);
    reclaim(maximum_capacity);
    require(object.references == 1);

    // Independent publishers retain exact credits. Neither release may consume
    // the other's reservation, and exclusive writeback cannot slip between them.
    struct SharedPublication {
        Object& object;
        thread::Completion ready, finish;
    } shared{object, {}, {}};

    unsigned publication_token;
    require(!begin_shared_publication(object, 3, publication_token));
    auto* publisher = thread::create(
        [](void* p) {
            auto& shared = *static_cast<SharedPublication*>(p);
            unsigned token;
            require(!begin_shared_publication(shared.object, 5, token));
            shared.ready.signal();
            require(shared.finish.wait() == thread::WaitResult::ready);
            end_shared_publication(shared.object, 5, token);
        },
        &shared);
    require(publisher && shared.ready.wait() == thread::WaitResult::ready);
    require(object.reserved_dirty == 8 && !object.publication.try_lock());
    require(invalidate(object, 0, 1) == -TU_EBUSY);
    end_shared_publication(object, 3, publication_token);
    require(object.reserved_dirty == 5);
    shared.finish.signal();
    require(thread::join(*publisher) == thread::WaitResult::ready && thread::reap(*publisher));
    require(!object.reserved_dirty && object.publication.try_lock());
    object.publication.unlock();

    // An unpublished prepared edit must be invisible to the background flusher.
    require(!begin_publication(object, 9));
    require(freeze(object) == -TU_EBUSY);
    for (unsigned i = 0; i < 9; ++i) {
        require(!acquire(object, i, page));
        page.writable()[0] = uint8_t(i);
        page.reset();
    }
    const auto before_runs = backing.write_runs;
    auto* blocked = thread::create([](void*) { (void)writeback_step(); }, nullptr);
    require(blocked && thread::join(*blocked) == thread::WaitResult::ready &&
            thread::reap(*blocked));
    require(backing.write_runs == before_runs && statistics().dirty == 9);
    end_publication(object);
    require(writeback_step() && !statistics().dirty && backing.write_runs == before_runs + 3);
    reclaim(maximum_capacity);

    // Dirty admission throttles before granting another publication, not while
    // holding page leases. Oversized prepared edits refuse without changing data.
    require(begin_publication(object, capacity) == -TU_E2BIG);
    require(!begin_publication(object, capacity / 2));
    for (unsigned i = 0; i < capacity / 2; ++i) {
        require(!acquire(object, i, page));
        page.writable()[0] = 3;
        page.reset();
    }
    end_publication(object);
    const auto before_throttle = backing.flushes;
    require(!begin_publication(object, 1));
    require(!statistics().dirty && backing.flushes > before_throttle);
    end_publication(object);
    reclaim(maximum_capacity);
    require(object.references == 1 && !statistics().frames);
    Backing other_backing;
    Object other{Kind::data, true, &other_backing, read_page, write_page, flush_pages, nullptr};
    require(!begin_publication(object, capacity / 2));
    require(begin_publication(other, capacity / 2) == -TU_EAGAIN);
    end_publication(object);
    require(!begin_publication(other, capacity / 2));
    end_publication(other);

    require(!configure(256));
    for (unsigned i = 0; i < 150; ++i) {
        require(!acquire(object, i, page));
        page.writable()[0] = 4;
        page.reset();
    }
    require(writeback_step() && statistics().dirty == 150 - capacity);
    require(!flush(object) && !statistics().dirty);
    reclaim(maximum_capacity);
    require(!configure(capacity) && object.references == 1);
    console::write(
        "vfs: range I/O, readahead retirement, publication and dirty throttling passed\n");

    static uint8_t replacement[page_size];
    for (unsigned i = 0; i < page_size; ++i)
        replacement[i] = uint8_t(i ^ 0x5a);
    const auto before_store = backing.reads;
    require(!begin_publication(object, 1));
    require(!store(object, 50 * page_size, replacement, sizeof(replacement)));
    end_publication(object);
    require(backing.reads == before_store);
    require(!acquire(object, 50, page) && page.data()[0] == 0x5a);
    page.reset();
    require(!begin_publication(object, 1));
    require(!store(object, 50 * page_size + 17, replacement, 3));
    end_publication(object);
    require(!acquire(object, 50, page) && page.data()[16] == (16 ^ 0x5a) &&
            page.data()[17] == 0x5a && page.data()[20] == (20 ^ 0x5a));
    page.reset();
    require(!flush(object));
    reclaim(maximum_capacity);
    console::write(
        "vfs: full-page replacement skips reads and preserves partial-page neighbors passed\n");

    // VM pins retain frame identity after dropping the short contents lease.
    require(!acquire(object, 60, page));
    FramePin mapped;
    require(page.pin_frame(mapped) && mapped && mapped.physical() && !page);
    require(!acquire(object, 61, page));
    page.reset();
    const auto before_invalidate = backing.reads;
    require(invalidate(object, 60, 2) == -TU_EBUSY);
    require(invalidate(object, 60, 2, 0, true, false, true) == -TU_EBUSY);
    require(!acquire(object, 61, page) && backing.reads == before_invalidate);
    page.reset(); // Failed preflight did not invalidate the other clean page.
    FramePin moved(static_cast<FramePin&&>(mapped));
    require(!mapped && moved);
    reclaim(maximum_capacity);
    require(moved.physical() && statistics().pinned == 1);
    moved.reset();
    require(!invalidate(object, 60, 2) && object.references == 1);
    require(!acquire(object, 60, page) && backing.reads == before_invalidate + 1);
    require(page.writable());
    page.reset();
    require(invalidate(object, 60, 1) == -TU_EBUSY);
    require(!flush(object) && !invalidate(object, 60, 1));
    require(invalidate(object, UINT64_MAX, 2) == -TU_EINVAL);
    reclaim(maximum_capacity);
    console::write("vfs: frame pins and atomic clean-alias retirement passed\n");

    // Sleepable alias retirement waits for transient serialization, while the
    // nonblocking path above still refuses pins and an unpublished transaction.
    for (unsigned stage = 0; stage < 2; ++stage) {
        struct Retirement {
            Object& object;
            thread::Completion entered;
        } retirement{object, {}};

        if (stage)
            require(object.writeback.lock());
        else
            require(object.publication.lock());
        auto* retire = thread::create(
            [](void* p) {
                auto& r = *static_cast<Retirement*>(p);
                r.entered.signal();
                require(!invalidate(r.object, 60, 1, 0, false, false, true));
            },
            &retirement);
        require(retire && retirement.entered.wait() == thread::WaitResult::ready);
        if (stage)
            object.writeback.unlock();
        else
            object.publication.unlock();
        require(thread::join(*retire) == thread::WaitResult::ready && thread::reap(*retire));
    }
    console::write("vfs: sleepable alias retirement waits for publication and writeback passed\n");

    // A failed file fill still owns an indexed reference despite publishing no
    // extent aliases. Final inode retirement must drain that entry too.
    auto* storage = memory::allocate(sizeof(file_pages::Domain));
    require(storage != nullptr);
    auto* domain = new (storage) file_pages::Domain;
    file_pages::Source source;
    vfs::Node node{};
    domain->lock();
    source.initialize(
        *domain, node, nullptr, 4096,
        [](void*, uint64_t, file_pages::Layout&) -> long { return -TU_EIO; }, nullptr);
    require(source.retire_range(UINT64_MAX, 1) == -TU_EINVAL);
    require(!source.retire_range(0, 0));
    require(source.acquire(0, page) == -TU_EIO && source.cache.references == 2);
    domain->unlock();
    source.destroy();
    require(source.cache.references == 1 && !domain->sources && !domain->resident);
    // Failed range mapping publishes no resident prefix. Retrying the same
    // prepared cache entries must populate all canonical hole pages atomically.
    bool reject_range = true;
    file_pages::Source batched;
    domain->lock();
    batched.initialize(
        *domain, node, &reject_range, 32 * 4096,
        [](void* p, uint64_t index, file_pages::Layout& layout) -> long {
            layout = {};
            return index == 1 && *static_cast<bool*>(p) ? -TU_EIO : 0;
        },
        nullptr);
    // The one interval can contain holes. Interior protection must keep
    // both distant writable edges enrolled until the last alias is safe.
    batched.remember_writable(12, 1);
    batched.remember_writable(5, 2);
    require(batched.writable_first == 5 && batched.writable_end == 13);
    require(!batched.protect_writes(4, 2) && batched.writable_first == 6);
    require(!batched.protect_writes(9, 2) && batched.writable_first == 6 &&
            batched.writable_end == 13);
    require(!batched.protect_writes(12, UINT64_MAX) && batched.writable_end == 12);
    require(!batched.protect_writes(UINT64_MAX, 1) && batched.writable_link);
    require(!domain->revoke_writers() && !batched.writable_link && !domain->writable_sources);
    require(warm(batched.cache, 0, 3) == -TU_EIO && !domain->pages);
    reject_range = false;
    require(!warm(batched.cache, 0, 3) && domain->pages == 3);
    for (unsigned i = 0; i < 3; ++i) {
        require(!batched.acquire(i, page));
        for (unsigned byte = 0; byte < page_size; ++byte)
            require(!page.data()[byte]);
        page.reset();
    }
    auto residency = [](uint64_t value) {
        tunix_sysctl_request request{};
        request.version = TUNIX_SYSCTL_VERSION;
        request.bytes = sizeof(request);
        request.operation = TU_SYSCTL_WRITE;
        request.value = value;
        const char name[] = "vm.file_cache_pages";
        for (unsigned i = 0; i < sizeof(name); ++i)
            request.name[i] = name[i];
        require(!tuning::control(request));
    };
    const auto old_limit = tuning::get(tuning::file_pages);
    residency(32);
    require(!warm(batched.cache, 0, 16) && !warm(batched.cache, 16, 16));
    require(domain->pages == 32);
    domain->unlock();
    unsigned shared_token;
    domain->lock_shared(shared_token);

    struct ParallelRead {
        file_pages::Source* source;
        thread::Completion ready, done;
    } parallel{&batched, {}, {}};

    auto* sibling = thread::create(
        [](void* context) {
            auto& p = *static_cast<ParallelRead*>(context);
            unsigned token;
            p.source->domain->lock_shared(token);
            uint8_t value = 1;
            require(!p.source->read_resident(0, &value, 1) && !value);
            p.ready.signal();
            require(p.done.wait() == thread::WaitResult::ready);
            p.source->domain->unlock_shared(token);
        },
        &parallel);
    require(sibling && parallel.ready.wait(clock::now() + 2000000000) == thread::WaitResult::ready);
    require(domain->readers == 2 && tuning::get(tuning::domain_read_peak) >= 2);
    parallel.done.signal();
    domain->unlock_shared(shared_token);
    require(thread::join(*sibling) == thread::WaitResult::ready && thread::reap(*sibling));
    domain->lock();
    console::write("vfs: shared-domain resident reads and concurrent ownership passed\n");

    batched.cache.mappings.regions = 1; // Admission fixture: no real PTE is published.
    require(!batched.cache.prepare_read_ahead(&batched, 4) && domain->pages == 32);
    batched.cache.mappings.regions = 0;
    require(!batched.cache.readahead.observe(0, 4096, 32 * 4096, 4).pages);
    require(batched.cache.prepare_read_ahead(&batched, 4) && domain->pages == 28);
    require(batched.cache.readahead.observe(4096, 8192, 32 * 4096, 4).pages == 2);
    residency(old_limit);
    require(prefetch(batched.cache, 0, 2));
    require(!batched.retire_range(0, 32) && !domain->pages);
    require(!readahead_step());
    domain->unlock();
    batched.destroy();
    require(batched.cache.references == 1);
    console::write("vfs: logical readahead cancellation and canonical range retry passed\n");

    // A cold allocated range must use one merged preparation callback. A refused
    // range is only a hint failure: individual demand fills still preserve bytes.
    struct PreparationProbe {
        unsigned ranges = 0, singles = 0;
        bool refuse = false;
    } probe;

    file_pages::Source prepared;
    domain->lock();
    prepared.initialize(
        *domain, node, &probe, 3 * page_size,
        [](void*, uint64_t index, file_pages::Layout& layout) -> long {
            layout = {};
            layout.count = 1;
            layout.extents[0] = {index * page_size, 0, page_size};
            return 0;
        },
        nullptr);
    prepared.cache.read = [](void* p, uint64_t, void* output) -> long {
        auto& probe = *static_cast<PreparationProbe*>(static_cast<file_pages::Source*>(p)->context);
        ++probe.singles;
        for (unsigned i = 0; i < page_size; ++i)
            static_cast<uint8_t*>(output)[i] = 37;
        return 0;
    };
    prepared.cache.read_pages = [](void* p, uint64_t, void* const* output, unsigned count) -> long {
        auto& probe = *static_cast<PreparationProbe*>(static_cast<file_pages::Source*>(p)->context);
        ++probe.ranges;
        if (probe.refuse)
            return -TU_EAGAIN;
        for (unsigned j = 0; j < count; ++j)
            for (unsigned i = 0; i < page_size; ++i)
                static_cast<uint8_t*>(output[j])[i] = 37;
        return 0;
    };
    require(!prepared.prepare_write(0, 3 * page_size) && probe.ranges == 1 && !probe.singles);
    require(!invalidate(prepared.cache, 0, 3));
    probe.refuse = true;
    require(!prepared.prepare_write(0, 3 * page_size) && probe.ranges == 2 && probe.singles == 3);
    for (unsigned i = 0; i < 3; ++i) {
        require(!prepared.acquire(i, page) && page.data()[0] == 37 && page.data()[4095] == 37);
        page.reset();
    }
    require(!invalidate(prepared.cache, 0, 3));
    const auto singles = probe.singles, ranges = probe.ranges;
    require(!prepared.prepare_write(0, 3 * page_size, file_pages::WritePolicy::replace_pages));
    require(probe.singles == singles && probe.ranges == ranges);
    // Only partial boundary pages retain old bytes; the middle page stays cold.
    require(!prepared.prepare_write(1, 3 * page_size - 2, file_pages::WritePolicy::replace_pages));
    require(probe.singles == singles + 2 && probe.ranges == ranges);
    domain->unlock();
    {
        file_pages::WriteBatch append;
        const auto refs = prepared.cache.references;
        append.prefill_append(prepared, prepared.size - 1, replacement_bytes, page_size);
        require(!append.prepaid);
        append.prefill_append(prepared, prepared.size, replacement_bytes, page_size);
        require(append.prepaid == 1 && prepared.cache.references == refs + 1);
        require(acquire_resident(prepared.cache, 3, page) == -TU_EAGAIN);
        append.cancel_append();
        require(!append.prepaid && prepared.cache.references == refs);
    }
    prepared.destroy();
    require(prepared.cache.references == 1);
    console::write("vfs: cold write preparation batches reads and preserves fallback passed\n");
    console::write(
        "vfs: full-page write preparation skips fills and preserves partial boundaries passed\n");

    // A format-independent hole backend proves that retiring a middle range
    // leaves neighboring canonical pages resident and refills only the victim.
    unsigned range_fills[3]{};
    file_pages::Source holes;
    domain->lock();
    holes.initialize(
        *domain, node, range_fills, 3 * 4096,
        [](void* context, uint64_t index, file_pages::Layout& layout) -> long {
            if (index >= 3)
                return -TU_EIO;
            ++static_cast<unsigned*>(context)[index];
            layout = {};
            return 0;
        },
        nullptr);
    for (unsigned i = 0; i < 3; ++i) {
        require(!holes.acquire(i, page));
        page.reset();
    }
    require(!holes.acquire(1, page));
    require(holes.retire_range(0, 3) == -TU_EBUSY && domain->pages == 3);
    const auto layout_epoch = holes.layout_ranges.generation();
    require(holes.retire_range(1, 1) == -TU_EBUSY && domain->pages == 3);
    require(holes.layout_ranges.generation() != layout_epoch);
    page.reset();
    require(domain->pages == 3 && !holes.retire_range(1, 1) && domain->pages == 2);
    for (unsigned i = 0; i < 3; ++i) {
        require(!holes.acquire(i, page));
        page.reset();
    }
    require(range_fills[0] == 1 && range_fills[1] == 2 && range_fills[2] == 1);
    file_pages::Layout layouts[3];
    require(!holes.map_range(0, 3, layouts));
    require(!layouts[0].count && !layouts[1].count && !layouts[2].count);
    require(holes.map_range(UINT64_MAX, 1, layouts) == -TU_EINVAL);
    require(holes.map_range(0, 17, layouts) == -TU_EINVAL);
    require(holes.map_range(2, 2, layouts) == -TU_EINVAL);
    require(holes.prepare_write(INT64_MAX, 1) == -TU_EFBIG);
    require(!holes.prepare_write(0, 0) && domain->pages == 3);
    require(!holes.acquire(1, page));
    require(holes.prepare_write(4096, 1) == -TU_EBUSY && domain->pages == 3);
    page.reset();
    require(!holes.prepare_write(4096, 1) && domain->pages == 2);
    require(!holes.acquire(1, page));
    page.reset();
    // A write beyond EOF must leave all wholly earlier pages cached.
    require(!holes.prepare_write(4 * 4096, 1) && domain->pages == 3);
    // Final unlinked retirement may forget dirty file bytes, but normal range
    // retirement cannot. The lease must be released before forgetting the page.
    holes.cache.writable = true;
    require(!holes.acquire(1, page));
    require(page.writable() != nullptr);
    require(holes.cache.dirty_pages == 1);
    require(invalidate(holes.cache, 1, 1, 0, true, true) == -TU_EBUSY);
    page.reset();
    domain->unlock();
    holes.destroy(true);
    require(!holes.cache.dirty_pages);

    // Age a complete lookahead even when the first neighbor is still hot.
    // Otherwise sequential demand reclaim retires one page forever.
    auto* aging_storage = memory::allocate(sizeof(file_pages::Source));
    require(aging_storage != nullptr);
    auto* aging = new (aging_storage) file_pages::Source;
    domain->lock();
    aging->initialize(
        *domain, node, nullptr, 16 * page_size,
        [](void*, uint64_t, file_pages::Layout& layout) -> long {
            layout = {};
            return 0;
        },
        nullptr);
    for (unsigned i = 0; i < 16; ++i) {
        require(!aging->acquire(i, page));
        page.reset();
        require(!aging->acquire(i, page));
        page.reset();
    }
    require(!cold(aging->cache, 0) && !cold(aging->cache, 0));
    require(!domain->trim_one() && domain->pages == 15);
    require(!domain->trim_one() && !domain->pages);
    domain->unlock();
    aging->destroy();
    aging->~Source();
    memory::deallocate(aging);
    console::write(
        "vfs: bounded reclaim lookahead preserves aging and groups cold neighbors passed\n");

    struct RangeProbe {
        unsigned calls = 0;
        uint64_t disk = 0;
    } range_probe;

    auto* range_storage = memory::allocate(sizeof(file_pages::Source));
    require(range_storage != nullptr);
    auto* ranged = new (range_storage) file_pages::Source;
    domain->lock();
    ranged->initialize(
        *domain, node, &range_probe, 3 * 4096,
        [](void*, uint64_t, file_pages::Layout&) -> long { return -TU_EIO; }, nullptr);
    ranged->range = [](void* p, uint64_t at, uint64_t bytes, file_pages::Range& out) -> long {
        auto& range_probe = *static_cast<RangeProbe*>(p);
        ++range_probe.calls;
        out = {at, bytes, range_probe.disk ? range_probe.disk + at : 0, !range_probe.disk};
        return 0;
    };
    require(!ranged->map_range(0, 3, layouts) && range_probe.calls == 1 && !layouts[2].count);
    require(!ranged->map_range(1, 1, layouts) && range_probe.calls == 1);
    require(!ranged->retire_range(0, 3));
    range_probe.disk = 65536;
    require(!ranged->map_range(0, 3, layouts) && range_probe.calls == 2);
    require(layouts[0].extents[0].disk == 65536 && layouts[2].extents[0].disk == 73728);
    domain->unlock();
    ranged->destroy();
    ranged->~Source();
    memory::deallocate(range_storage);
    console::write("vfs: generation-scoped range mapping passed\n");
    // The complete asynchronous source lifecycle also works for sparse windows,
    // independent of device timing: pending capacity, generation cancellation,
    // idle collection and pressure retirement all use production paths.
    auto set_window = [](uint64_t value) {
        tunix_sysctl_request request{};
        request.version = TUNIX_SYSCTL_VERSION;
        request.bytes = sizeof(request);
        request.operation = TU_SYSCTL_WRITE;
        request.value = value;
        const char name[] = "vm.readahead_pages";
        for (unsigned i = 0; i < sizeof(name); ++i)
            request.name[i] = name[i];
        require(!tuning::control(request));
    };
    const auto old_window = tuning::get(tuning::readahead_pages);
    set_window(8);
    auto* flight_storage = memory::allocate(sizeof(file_pages::Source));
    require(flight_storage != nullptr);
    auto* flight = new (flight_storage) file_pages::Source;
    domain->lock();
    flight->initialize(
        *domain, node, nullptr, 128 * page_size,
        [](void*, uint64_t, file_pages::Layout& layout) -> long {
            layout = {};
            return 0;
        },
        nullptr);
    auto queue = [&] {
        require(flight->schedule_reads(0, page_size));
        require(flight->schedule_reads(page_size, 2 * page_size));
        require(domain->pending_reads == 32 && domain->pages == 32);
    };
    queue();
    require(acquire_resident(flight->cache, 2, page) == -TU_EAGAIN);
    flight->invalidate_layout();
    flight->collect_reads();
    require(!domain->pending_reads && !domain->pages && flight->cache.references == 1);
    queue();
    domain->unlock();
    require(flight->cache.collect_async_io(flight));
    domain->lock();
    require(!domain->pending_reads && domain->pages == 32);
    require(!flight->acquire(2, page) && page.data()[0] == 0);
    page.reset();
    require(!flight->discard());
    queue();
    domain->unlock();
    reclaim(maximum_capacity);
    domain->lock();
    require(!domain->pending_reads && !domain->pages && flight->cache.references == 1);
    domain->unlock();
    flight->destroy();
    flight->~Source();
    memory::deallocate(flight);
    set_window(old_window);
    console::write(
        "vfs: asynchronous read generations, idle collection and pressure cancellation passed\n");
    domain->~Domain();
    memory::deallocate(storage);
    reclaim(maximum_capacity);
    console::write("vfs: failed file-fill reference retirement passed\n");

    // Fence failure retains dirty bytes and refuses both eviction and replay.
    require(!acquire(failed, 0, page));
    page.writable()[0] = 99;
    page.reset();
    auto first_observer = failed.errors.sample();
    auto independent_observer = first_observer;
    failed_backing.flush_error = -TU_EIO;
    require(flush(failed) == -TU_EIO && statistics().dirty == 1);
    require(failed.errors.observe(first_observer) == -TU_EIO);
    require(!failed.errors.observe(first_observer));
    require(failed.errors.observe(independent_observer) == -TU_EIO);
    auto later_open = failed.errors.sample();
    require(!failed.errors.observe(later_open));
    require(!reclaim() && flush(failed) == -TU_EIO && failed_backing.writes == 1);
    require(!failed.errors.observe(first_observer)); // Sticky poison is not a new event.
    console::write("vfs: failed-fence error sequence and independent observers passed\n");
    require(acquire(failed, 0, page) == -TU_EIO);
    require(freeze(failed) == -TU_EIO);
    console::write(
        "vfs: cache identity, dirty versions, metadata reserve and failed-flush retention passed\n");
}
}
#else
namespace kernel::cache {
void self_test() {}
}
#endif

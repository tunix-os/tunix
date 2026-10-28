#include <kernel/file_cache.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <kernel/thread.hpp>
#include <kernel/smp.hpp>

#if TUNIX_SELF_TESTS
namespace kernel::cache {
namespace {
struct Backing {
    unsigned reads = 0, writes = 0, flushes = 0;
    long read_error = 0, write_error = 0, flush_error = 0;
    bool hold_flush = false, hold_owner = false, refuse_release = false;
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
    auto* data = static_cast<uint8_t*>(out);
    for (size_t i = 0; i < page_size; ++i)
        data[i] = uint8_t(backing.value + page + i);
    return 0;
}

long write_page(void* p, uint64_t, const void* data) {
    auto& backing = *static_cast<Backing*>(p);
    ++backing.writes;
    if (backing.write_error)
        return backing.write_error;
    backing.value = *static_cast<const uint8_t*>(data);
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

void require(bool value) {
    if (!value)
        debug::panic("cache-test", "cache ownership/writeback regression");
}

// Failure fixtures deliberately retain dirty backing for the rest of boot.
constinit Backing failed_backing;
constinit Object failed{Kind::data, true,        &failed_backing, read_page,
                        write_page, flush_pages, nullptr};
}

void self_test() {
    require(!statistics().resident);
    Backing backing;
    Object object{Kind::data, true, &backing, read_page, write_page, flush_pages, nullptr};
    Lease page;
    require(!acquire(object, 0, page) && page.data()[0] == 7);
    require(!reclaim() && statistics().pinned == 1);
    page.reset();
    require(!acquire(object, 0, page) && backing.reads == 1);
    page.writable()[0] = 9;
    page.reset();
    require(!flush(object) && backing.value == 9 && backing.writes == 1 && backing.flushes == 1);

    // A concurrent writer after the page write but before the device fence must
    // leave its newer dirty version present when that older fence completes.
    require(!acquire(object, 0, page));
    page.writable()[0] = 11;
    page.reset();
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
    backing.resume.signal();
    require(thread::join(*worker) == thread::WaitResult::ready && !job.error);
    require(thread::reap(*worker) && statistics().dirty == 1);
    backing.hold_flush = false;
    require(!flush(object) && backing.value == 13 && !statistics().dirty);
    require(reclaim() == 1 && object.references == 1);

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

    // Fence failure retains dirty bytes and refuses both eviction and replay.
    require(!acquire(failed, 0, page));
    page.writable()[0] = 99;
    page.reset();
    failed_backing.flush_error = -TU_EIO;
    require(flush(failed) == -TU_EIO && statistics().dirty == 1);
    require(!reclaim() && flush(failed) == -TU_EIO && failed_backing.writes == 1);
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

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <kernel/wait.hpp>

namespace kernel::cache {
constexpr size_t page_size = 4096;
constexpr unsigned capacity = 128, metadata_reserve = 8;
enum class Kind { data, metadata };

// A backend object is an immutable identity, not a raw inode pointer. Its
// context owns whatever mount/backing references I/O needs. The cache pins the
// object until its final page is evicted; no address can be reused underneath it.
// Backend callbacks run in ordinary thread context and can sleep. Read fills
// exactly one page (zeroing holes/tail itself). Write errors are terminal: the
// cache retains dirty bytes and never automatically replays an uncertain write.
// EAGAIN alone means no publication and permits an explicit retry.
struct Object {
    Kind kind;
    bool writable;
    void* context;
    long (*read)(void*, uint64_t page, void* data);
    long (*write)(void*, uint64_t page, const void* data);
    long (*flush)(void*);
    void (*destroy)(Object*);
    unsigned references = 1;
    long failure = 0;
    thread::Mutex writeback{}; // One flush transaction per backing identity.
    // Optional backend media barrier, paired on the first/last frozen owner.
    // Admission runs under writeback serialization, outside the index lock.
    long (*begin_read)(void*) = nullptr;
    void (*end_read)(void*) = nullptr;
    unsigned frozen = 0; // Atomic snapshots; writers hold writeback + index lock.
};

void retain(Object&);
void release(Object*);

// A lease serializes page contents. Drop it before flush/reclaim or acquiring
// another page; filesystem transactions must stage multi-page changes separately.
// All leases are kernel-only, single-thread owners, and cannot escape to userspace.
class Lease {
public:
    constexpr Lease() = default;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    Lease(Lease&&);
    Lease& operator=(Lease&&);
    ~Lease();
    const uint8_t* data() const;
    // Grants write access and marks dirty before returning the pointer.
    uint8_t* writable();
    void reset();

    explicit operator bool() const {
        return entry_ != nullptr;
    }

private:
    friend long acquire(Object&, uint64_t, Lease&);
    void* entry_ = nullptr;
};

// Returns EAGAIN when all eligible slots are dirty/pinned/reserved. No hidden
// writeback or allocation occurs under the index lock. Object pins must already
// be held by callers, and an output lease must be empty.
long acquire(Object&, uint64_t page, Lease&);
long flush(Object&);
// Admission returns EBUSY rather than waiting for a concurrent writeback owner.
// First admission excludes backend mutations, refuses pinned/dirty/failed pages,
// and invalidates clean cached data. Further owners share that stable epoch.
// Caller owns a reference and must balance each success before releasing it.
long freeze(Object&);
void thaw(Object&);
size_t reclaim(size_t maximum = capacity);

struct Statistics {
    unsigned resident, pinned, dirty, failed;
};

Statistics statistics();
void self_test();
}

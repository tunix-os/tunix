#include <kernel/vfs_image.hpp>
#include <kernel/fortuna.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/vfs.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/heap.hpp>
#include <kernel/thread.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::vfs {
struct ImageStorage {
    unsigned references = 1;
    thread::Mutex digest_lock;
    bool hashed = false;
    uint8_t digest[32]{};
    Path source;
    task_resource::Ticket charge;
    uint8_t* data = nullptr;
    size_t bytes = 0;
    size_t copied_bytes = 0; ///< Real snapshot allocation. Leased files charge only their owner metadata.
    uint32_t uid = 0;
    ImageStorage* next = nullptr;
    ImageStorage* active_next = nullptr;
    bool image_lease = false;
    bool nosuid = true; ///< Immutable admission policy used when sharing source charges.

    ~ImageStorage() {
        if (image_lease)
            source->node->mount->filesystem->image_end(*source->node);
    }
};

namespace {
struct Charge {
    uint32_t uid = 0;
    size_t objects = 0, bytes = 0;
} charges[64];

SpinLock image_lock;
thread::Mutex image_admission; ///< Serializes coalescing of leased sources, never VM faults.
// Same-inode reopens share a lease even in a large parallel build. Only
// demand-backed objects enter this index; copied snapshots never need a search.
ImageStorage* active_sources[256]{};

size_t objects = 0, copied_objects = 0, bytes = 0, pending = 0;
ImageStorage* head = nullptr;
ImageStorage* tail = nullptr;
thread::WaitQueue changed;
bool images_ready = false;

ImageStorage*& source_bucket(const Path& path) {
    return active_sources[(uintptr_t(path->node) >> 5) % 256];
}

bool admit(uint32_t uid, size_t size) {
    LockedIrq guard(image_lock);
    if (!size) {
        ++objects;
        return true;
    }
    if (copied_objects == 64 || size > 64 * 1024 * 1024 - bytes)
        return false;
    Charge* empty = nullptr;
    for (auto& charge : charges) {
        if (charge.objects && charge.uid == uid) {
            if (charge.objects == 16 || size > 32 * 1024 * 1024 - charge.bytes)
                return false;
            ++charge.objects;
            charge.bytes += size;
            ++objects;
            ++copied_objects;
            bytes += size;
            return true;
        }
        if (!charge.objects)
            empty = &charge;
    }
    if (!empty)
        return false;
    *empty = {uid, 1, size};
    ++objects;
    ++copied_objects;
    bytes += size;
    return true;
}

void uncharge(uint32_t uid, size_t size) {
    LockedIrq guard(image_lock);
    --objects;
    if (!size)
        return;
    --copied_objects;
    for (auto& charge : charges)
        if (charge.objects && charge.uid == uid) {
            --charge.objects;
            charge.bytes -= size;
            bytes -= size;
            return;
        }
    debug::panic("image", "missing snapshot charge");
}

void retain(ImageStorage* s) {
    if (!s)
        return;
    const auto previous = __atomic_fetch_add(&s->references, 1u, __ATOMIC_RELAXED);
    if (!previous || previous == UINT32_MAX)
        debug::panic("image", "invalid snapshot reference");
}

void release(ImageStorage* s) {
    if (!s)
        return;
    const auto previous = __atomic_fetch_sub(&s->references, 1u, __ATOMIC_ACQ_REL);
    if (!previous)
        debug::panic("image", "snapshot reference underflow");
    if (previous != 1)
        return;
    // VM release paths may hold topology/domain locks. Queue only; source-path
    // destruction and cache/media retirement happen in an ordinary thread.
    s->charge.retire();
    {
        LockedIrq guard(image_lock);
        if (!s->copied_bytes) {
            auto** link = &source_bucket(s->source);
            while (*link && *link != s)
                link = &(*link)->active_next;
            if (*link)
                *link = s->active_next;
        }
        if (tail)
            tail->next = s;
        else
            head = s;
        tail = s;
        ++pending;
    }
    changed.wake_all();
}

void reclaim(void*) {
    for (;;) {
        ImageStorage* s = nullptr;
        {
            LockedIrq guard(image_lock);
            if (head) {
                s = head;
                head = s->next;
                if (!head)
                    tail = nullptr;
            }
        }
        if (!s) {
            changed.wait(
                [](void*) {
                    LockedIrq guard(image_lock);
                    return head != nullptr;
                },
                nullptr);
            continue;
        }
        const auto uid = s->uid;
        const auto size = s->copied_bytes;
        {
            // Accounting survives both the source lease and the storage itself.
            auto charge = static_cast<task_resource::Ticket&&>(s->charge);
            memory::deallocate(s->data);
            s->~ImageStorage();
            memory::deallocate(s);
        }
        uncharge(uid, size);
        {
            LockedIrq guard(image_lock);
            --pending;
        }
        changed.wake_all();
    }
}
}

bool initialize_images() {
    if (images_ready)
        return true;
    if (!thread::create(reclaim, nullptr))
        return false;
    images_ready = true; // VFS has a single boot-time initializer.
    return true;
}

Image::Image(const Image& other)
    : data_(other.data_), bytes_(other.bytes_), storage_(other.storage_),
      metadata_(other.metadata_), permanent_(other.permanent_) {
    retain(storage_);
}

Image::Image(Image&& other) {
    swap(other);
}

Image& Image::operator=(const Image& other) {
    Image replacement(other);
    swap(replacement);
    return *this;
}

Image& Image::operator=(Image&& other) {
    Image replacement(static_cast<Image&&>(other));
    swap(replacement);
    return *this;
}

Image::~Image() {
    release(storage_);
}

void Image::reset() {
    Image old;
    swap(old);
}

void Image::swap(Image& other) {
    auto* data = data_;
    data_ = other.data_;
    other.data_ = data;
    auto size = bytes_;
    bytes_ = other.bytes_;
    other.bytes_ = size;
    auto metadata = metadata_;
    metadata_ = other.metadata_;
    other.metadata_ = metadata;
    auto permanent = permanent_;
    permanent_ = other.permanent_;
    other.permanent_ = permanent;
    auto* storage = storage_;
    storage_ = other.storage_;
    other.storage_ = storage;
}

long Image::read(uint64_t offset, void* output, size_t bytes) const {
    if (offset > bytes_ || bytes > bytes_ - offset || (!output && bytes))
        return -TU_EINVAL;
    if (!bytes)
        return 0;
    if (data_) {
        x86::copy_ram(output, data_ + offset, bytes);
        return 0;
    }
    if (!storage_ || !storage_->image_lease)
        return -TU_EIO;
    const auto& node = *storage_->source->node;
    return node.mount->filesystem->image_read(node, offset, output, bytes);
}

long Image::sha256(uint8_t (&digest)[32]) const {
    if (!bytes_)
        return -TU_ENOEXEC;
    if (storage_ && !storage_->digest_lock.lock())
        return -TU_EINTR;
    if (storage_ && storage_->hashed) {
        __builtin_memcpy(digest, storage_->digest, sizeof(digest));
        storage_->digest_lock.unlock();
        return 0;
    }

    crypto::Sha256 hash;
    hash.init();
    long error = 0;
    if (data_) {
        hash.update(data_, bytes_);
    } else {
        // Keep scratch space off the kernel task stack. Only a cold lease
        // needs it, and a failed source read must never publish a digest.
        auto* scratch = memory::allocate(memory::page_size);
        if (!scratch)
            error = -TU_ENOMEM;
        for (size_t offset = 0; !error && offset < bytes_;) {
            size_t chunk = bytes_ - offset;
            if (chunk > memory::page_size)
                chunk = memory::page_size;
            error = read(offset, scratch, chunk);
            if (!error)
                hash.update(scratch, chunk);
            offset += chunk;
        }
        memory::deallocate(scratch);
    }
    if (!error) {
        hash.finish(digest);
        if (storage_) {
            __builtin_memcpy(storage_->digest, digest, sizeof(digest));
            storage_->hashed = true;
        }
    }
    if (storage_)
        storage_->digest_lock.unlock();
    return error;
}

// Boot-long embedded spans have a bounded cache identity independent of any
// process/loader instance. Page residency still follows the ordinary clean-cache
// budget/reclaim policy. Arbitrary borrowed Image spans never enter this table.
namespace {
struct EmbeddedPages {
    const uint8_t* bytes = nullptr;
    size_t size = 0;
    cache::Object cache{cache::Kind::data,
                        false,
                        nullptr,
                        [](void* pointer, uint64_t page, void* out) -> long {
                            const auto& source = *static_cast<EmbeddedPages*>(pointer);
                            if (page >= source.size / 4096)
                                return -TU_EINVAL;
                            x86::copy_ram(out, source.bytes + page * 4096, 4096);
                            return 0;
                        },
                        nullptr,
                        nullptr,
                        nullptr};
};

SpinLock embedded_page_lock;
constinit EmbeddedPages embedded_pages[128];
}

long Image::pin_page(uint64_t offset, cache::FramePin& output) const {
    if ((offset & 4095) || offset > bytes_ || 4096 > bytes_ - offset)
        return -TU_EINVAL;
    if (storage_ && storage_->image_lease && storage_->source->node->file_source) {
        auto& source = *storage_->source->node->file_source;
        // The image lease denies mutation and holds the inode alive. A shard
        // pin excludes frame recycling. VM revalidates the mapping generation
        // before installing the PTE, including a race with image reclamation.
        cache::Lease resident;
        const auto hit = cache::acquire_resident(source.cache, offset / 4096, resident);
        if (!hit)
            return resident.pin_frame(output) ? 0 : -TU_ENOMEM;
        if (hit != -TU_EAGAIN)
            return hit;
        unsigned token = 0;
        if (source.enter)
            if (auto error = source.enter(source.context, false, token))
                return error;
        if (source.enter) {
            auto error = source.warm_demand(offset / 4096);
            if (!error)
                error = cache::acquire_resident(source.cache, offset / 4096, resident);
            if (error != -TU_EAGAIN) {
                if (!error && !resident.pin_frame(output))
                    error = -TU_ENOMEM;
                resident.reset();
                source.leave(source.context, false, token);
                return error;
            }
        }
        source.domain->lock();
        cache::Lease page;
        auto error = source.acquire(offset / 4096, page);
        if (!error && !page.pin_frame(output))
            error = -TU_ENOMEM;
        page.reset();
        source.domain->unlock();
        if (source.leave)
            source.leave(source.context, false, token);
        return error;
    }
    auto* source = page_cache();
    if (!source)
        return -TU_ENOTSUP;
    cache::Lease page;
    auto error = cache::acquire(*source, offset / 4096, page);
    if (!error && !page.pin_frame(output))
        error = -TU_ENOMEM;
    return error;
}

cache::Object* Image::page_cache() const {
    if (storage_ && storage_->image_lease && storage_->source->node->file_source)
        return &storage_->source->node->file_source->cache;
    if (!permanent_)
        return nullptr;
    LockedIrq lock(embedded_page_lock);
    for (auto& entry : embedded_pages) {
        if (!entry.bytes) {
            entry.cache.context = &entry;
            entry.cache.reclaim_page = [](void* pointer, uint64_t page, bool age) {
                return !user::reclaim_immutable_page(static_cast<EmbeddedPages*>(pointer)->cache,
                                                     page, age);
            };
            entry.bytes = data_;
            entry.size = bytes_;
        }
        if (entry.bytes == data_ && entry.size == bytes_)
            return &entry.cache;
    }
    return nullptr; // Bounded identity exhaustion retains private-copy fallback.
}

long snapshot(const Path& source, uint32_t uid, Image& output,
              const security::Credentials* authority, unsigned access, bool leased) {
    if (!images_ready || !source || !source->node->mount->filesystem->image_read)
        return -TU_EACCES;
    if ((access & 1) && (mount_restrictions(source) & mount_noexec))
        return -TU_EACCES;
    const auto& node = *source->node;
    const auto& fs = *node.mount->filesystem;
    ImageMetadata metadata;

    struct SourceLease {
        const Node& node;
        bool held = false;

        ~SourceLease() {
            if (held)
                node.mount->filesystem->image_end(node);
        }
    } lease{node};

    if (!!fs.image_begin != !!fs.image_end)
        return -TU_ENOTSUP;
    if (fs.image_begin) {
        if (auto error = fs.image_begin(node, authority, access, metadata))
            return error;
        lease.held = true;
    } else {
        tunix_stat status;
        stat(node, status);
        if (authority && !permitted(node, *authority, access))
            return -TU_EACCES;
        metadata = {uint64_t(status.st_size), status.st_mode, status.st_uid, status.st_gid,
                    bool(mount_restrictions(source) & mount_nosuid)};
    }
    metadata.nosuid |= bool(mount_restrictions(source) & mount_nosuid);
    if ((metadata.mode & TU_S_IFMT) != TU_S_IFREG || ((access & 1) && !(metadata.mode & 0111)))
        return -TU_EACCES;
    const size_t size = metadata.bytes;
    if (!size)
        return -TU_ENOEXEC;
    const bool lazy = ((access & 1) || leased) && lease.held;
    const size_t copied = lazy ? 0 : size;
    if (copied > snapshot_limit || size > INT64_MAX)
        return -TU_EFBIG;

    struct Admission {
        bool held = false;

        ~Admission() {
            if (held)
                image_admission.unlock();
        }
    } admission;

    if (lazy) {
        if (!image_admission.lock())
            return -TU_EINTR;
        admission.held = true;
        // Reauthorize every open above; sharing a source never shares pathname
        // authority. Independent processes using the same libc can share the
        // metadata charge. Namespace copies retain distinct attachment pins.
        ImageStorage* reused = nullptr;
        {
            LockedIrq lock(image_lock);
            for (auto* existing = source_bucket(source); existing; existing = existing->active_next) {
                if (existing->uid != uid || existing->source->node != source->node ||
                    existing->source.view() != source.view() || existing->nosuid != metadata.nosuid)
                    continue;
                auto references = __atomic_load_n(&existing->references, __ATOMIC_RELAXED);
                while (references && references != UINT32_MAX) {
                    if (__atomic_compare_exchange_n(&existing->references, &references,
                                                    references + 1, false, __ATOMIC_RELAXED,
                                                    __ATOMIC_RELAXED)) {
                        reused = existing;
                        break;
                    }
                }
                if (reused)
                    break;
            }
        }
        if (reused) {
            Image candidate;
            candidate.storage_ = reused;
            candidate.bytes_ = reused->bytes;
            candidate.metadata_ = metadata;
            output = static_cast<Image&&>(candidate);
            return 0;
        }
    }
    if (!admit(uid, copied))
        return -TU_EAGAIN;
    auto* memory = kernel::memory::allocate(sizeof(ImageStorage), alignof(ImageStorage));
    if (!memory) {
        uncharge(uid, copied);
        return -TU_ENOMEM;
    }
    auto* s = new (memory) ImageStorage;
    if (task_resource::reserve(s->charge, task_resource::Kind::backing, task_resource::Origin::user,
                               copied + sizeof(ImageStorage)) != task_resource::Error::none) {
        s->~ImageStorage();
        kernel::memory::deallocate(s);
        uncharge(uid, copied);
        return -TU_ENOMEM;
    }
    s->charge.commit();
    s->source = source;
    s->image_lease = lease.held;
    lease.held = false;
    s->uid = uid;
    s->bytes = size;
    s->copied_bytes = copied;
    s->nosuid = metadata.nosuid;
    // Only an executable source with an explicit immutable lease can fault from
    // disk later. Explicit source descriptors opt in; O_IMAGE keeps copied bytes.
    if (!lazy)
        s->data = static_cast<uint8_t*>(kernel::memory::allocate(size, 16));
    Image candidate;
    candidate.storage_ = s;
    candidate.data_ = s->data;
    candidate.bytes_ = size;
    candidate.metadata_ = metadata;
    if (!lazy && !s->data)
        return -TU_ENOMEM;
    for (size_t offset = 0; !lazy && offset < size;) {
        if (thread::interruption_pending())
            return -TU_EINTR;
        const auto amount = size - offset < 4096 ? size - offset : 4096;
        const auto error =
            node.mount->filesystem->image_read(node, offset, s->data + offset, amount);
        if (error)
            return error;
        offset += amount;
        thread::reschedule_if_needed();
    }
    if (lazy) {
        LockedIrq lock(image_lock);
        auto& bucket = source_bucket(source);
        s->active_next = bucket;
        bucket = s;
    }
    output = static_cast<Image&&>(candidate);
    return 0;
}

ImageStatistics image_statistics() {
    LockedIrq guard(image_lock);
    return {objects, bytes, pending};
}

void drain_images() {
    changed.wait(
        [](void*) {
            LockedIrq guard(image_lock);
            return pending == 0;
        },
        nullptr);
}
}

#include "../proc/user_internal.hpp"
#include <kernel/partition_media.hpp>
#include <kernel/storage_control.hpp>
#include <kernel/block_observation.hpp>
#include <kernel/ext2_vfs.hpp>
#include <kernel/fat32_vfs.hpp>
#include <kernel/heap.hpp>
#include <kernel/thread.hpp>
#include <tunix/mount.h>
#include <new>

namespace kernel::user {
namespace {
// This gate serializes administrative preparation/instance ownership only.
// Normal VFS IO, mount snapshots and namespace traversal never acquire it.
thread::Mutex administration;

struct Guard {
    bool held;

    Guard() : held(administration.lock()) {}

    ~Guard() {
        if (held)
            administration.unlock();
    }
};

template <class T> T* make() {
    void* p = memory::allocate(sizeof(T), alignof(T));
    return p ? new (p) T{} : nullptr;
}

template <class T> void destroy(T* p) {
    if (p) {
        p->~T();
        memory::deallocate(p);
    }
}

bool prefix(const char* a, const char* b, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

template <size_t N> bool terminated(const char (&text)[N]) {
    for (char c : text)
        if (!c)
            return true;
    return false;
}

void text(char* out, const char* in, unsigned capacity) {
    unsigned n = 0;
    while (in[n] && n + 1 < capacity) {
        out[n] = in[n];
        ++n;
    }
    out[n] = 0;
}

void decimal(char*& out, unsigned value) {
    char digits[10];
    unsigned count = 0;
    do {
        digits[count++] = char('0' + value % 10);
        value /= 10;
    } while (value);
    while (count)
        *out++ = digits[--count];
}

void volume_name(char* out, unsigned disk, unsigned part) {
    text(out, "disk", 5);
    out += 4;
    decimal(out, disk);
    *out++ = 'p';
    decimal(out, part);
    *out = 0;
}

struct Volume {
    const block::Device* device = nullptr;
    unsigned partition = 0;
    uint64_t generation = 0; ///< Captured inside media admission; slot names cannot retarget.

    bool same(const Volume& b) const {
        return device == b.device && partition == b.partition && generation == b.generation;
    }
};

// Objects retain backing lifetime independently of attachments. Namespace clones
// share these instances, not duplicate inode caches or conflicting write epochs.
struct Instance {
    Volume volume;
    bool fat = false;
    ext2::Filesystem ext2;
    fat32::Filesystem fat32;

    vfs::Path root() const {
        return fat ? fat32.root() : ext2.root();
    }
};

Instance* instances[32]{};

void collect() {
    for (auto*& instance : instances) {
        if (!instance)
            continue;
        auto root = instance->root();
        if (__atomic_load_n(&root->node->mount->retained_views, __ATOMIC_ACQUIRE))
            continue;
        // Every actual view must retire, including directories retained after
        // namespace exit. A namespace publication scan alone is insufficient:
        // those old directory FDs must keep supporting relative traversal.
        root.reset();
        destroy(instance);
        instance = nullptr;
    }
}

thread::WaitQueue retirement_events;
bool retirement_pending = false;
thread::Thread* retirement_worker = nullptr;

bool start_retirement() {
    if (retirement_worker)
        return true;
    auto* created = thread::create(
        [](void*) {
            for (;;) {
                (void)retirement_events.wait(
                    [](void*) { return __atomic_load_n(&retirement_pending, __ATOMIC_ACQUIRE); },
                    nullptr);
                __atomic_store_n(&retirement_pending, false, __ATOMIC_RELEASE);
                Guard guard;
                if (guard.held)
                    collect();
            }
        },
        nullptr);
    __atomic_store_n(&retirement_worker, created, __ATOMIC_RELEASE);
    return created;
}

void reclaim_hint() {
    // Final view release can run under unrelated VFS leases. Enqueue a hint,
    // not backend IO; the collector obtains administrative ownership later.
    if (!__atomic_load_n(&retirement_worker, __ATOMIC_ACQUIRE))
        return;
    __atomic_store_n(&retirement_pending, true, __ATOMIC_RELEASE);
    retirement_events.wake_all();
}

unsigned hex(char c) {
    return c >= '0' && c <= '9'   ? unsigned(c - '0')
           : c >= 'a' && c <= 'f' ? unsigned(c - 'a' + 10)
           : c >= 'A' && c <= 'F' ? unsigned(c - 'A' + 10)
                                  : 16;
}

void uuid(const uint8_t* bytes, bool gpt, char* out) {
    static constexpr unsigned order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    constexpr char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            *out++ = '-';
        const auto b = bytes[gpt ? order[i] : i];
        *out++ = digits[b >> 4];
        *out++ = digits[b & 15];
    }
    *out = 0;
}

bool identifier(const char* requested, const char* actual) {
    while (*requested && *actual) {
        if (*requested == '-' && *actual == '-') {
            ++requested;
            ++actual;
            continue;
        }
        if (hex(*requested++) != hex(*actual++))
            return false;
    }
    return !*requested && !*actual;
}

struct Search {
    const char* source;
    const block::Device* device;
    unsigned disk;
    Volume found;
    bool ambiguous = false;
    unsigned partition = 0;
};

long probe(void* context, const partition::Reader& reader, const partition::Catalog& catalog) {
    auto& search = *static_cast<Search*>(context);
    for (unsigned i = 0; i < catalog.count; ++i) {
        const auto& entry = catalog.entries[i];
        if (search.partition && entry.number != search.partition)
            continue;
        partition::Extent range;
        if (partition::extent(reader, entry, range) != partition::Error::none)
            return -TU_EIO;
        char name[128];
        volume_name(name, search.disk, entry.number);
        bool match = equal(name, search.source);
        if (prefix(search.source, "PARTUUID=", 9)) {
            if (catalog.format == partition::Format::gpt) {
                uuid(entry.unique_guid, true, name);
            } else {
                uint8_t signature[4];
                if (!reader.read(reader.context, 440, signature, sizeof(signature)))
                    return -TU_EIO;
                constexpr char digits[] = "0123456789abcdef";
                unsigned n = 0;
                for (unsigned j = 4; j; --j) {
                    name[n++] = digits[signature[j - 1] >> 4];
                    name[n++] = digits[signature[j - 1] & 15];
                }
                name[n++] = '-';
                name[n++] = digits[(entry.number >> 4) & 15];
                name[n++] = digits[entry.number & 15];
                name[n] = 0;
            }
            match = identifier(search.source + 9, name);
        } else if (prefix(search.source, "UUID=", 5) || prefix(search.source, "LABEL=", 6)) {
            uint8_t super[136], boot[90];
            if (range.bytes < 1160)
                continue;
            if (!reader.read(reader.context, range.offset + 1024, super, sizeof(super)) ||
                !reader.read(reader.context, range.offset, boot, sizeof(boot)))
                return -TU_EIO;
            const bool ext = super[56] == 0x53 && super[57] == 0xef;
            const bool fat = boot[82] == 'F' && boot[83] == 'A' && boot[84] == 'T' &&
                             boot[85] == '3' && boot[86] == '2';
            if (ext || fat) {
                if (search.source[0] == 'U') {
                    if (ext)
                        uuid(super + 104, false, name);
                    else {
                        constexpr char digits[] = "0123456789abcdef";
                        unsigned n = 0;
                        for (unsigned j = 4; j; --j) {
                            if (j == 2)
                                name[n++] = '-';
                            const auto b = boot[67 + j - 1];
                            name[n++] = digits[b >> 4];
                            name[n++] = digits[b & 15];
                        }
                        name[n] = 0;
                    }
                    match = identifier(search.source + 5, name);
                } else {
                    const unsigned length = ext ? 16 : 11;
                    __builtin_memcpy(name, ext ? super + 120 : boot + 71, length);
                    name[length] = 0;
                    if (fat) {
                        unsigned n = length;
                        while (n && name[n - 1] == ' ')
                            name[--n] = 0;
                    }
                    match = equal(search.source + 6, name);
                }
            }
        }
        if (match) {
            if (search.found.device)
                search.ambiguous = true;
            search.found = {search.device, entry.number, storage::revision(*search.device)};
        }
    }
    return 0;
}

long resolve_volume(const char* source, Volume& result, const Volume* scope = nullptr) {
    if (!*source)
        return -TU_EINVAL;
    const bool named = prefix(source, "disk", 4);
    Search search{source, nullptr, 0, {}, false};
    for (unsigned disk = 0; disk < block::device_count(); ++disk) {
        if (scope && scope->device && scope->device != block::device(disk))
            continue;
        search.partition = scope && scope->device ? scope->partition : 0;
        if (named) {
            const char* p = source + 4;
            unsigned number = 0;
            if (*p < '0' || *p > '9')
                return -TU_EINVAL;
            while (*p >= '0' && *p <= '9') {
                if (number > 1000)
                    return -TU_EINVAL;
                number = number * 10 + unsigned(*p++ - '0');
            }
            if (*p++ != 'p' || *p < '0' || *p > '9')
                return -TU_EINVAL;
            if (number != disk)
                continue;
        }
        search.device = block::device(disk);
        search.disk = disk;
        const auto error = partition::inspect(*search.device, probe, &search);
        if (error && error != -TU_EINVAL && error != -TU_ENOTSUP)
            return error;
    }
    if (search.ambiguous)
        return -TU_EEXIST;
    if (!search.found.device)
        return scope && scope->device ? -TU_EPERM : -TU_ENOENT;
    result = search.found;
    return 0;
}

// Observation IDs never authorize a mount. The caller first resolves and checks
// its exact Volume capability, then may reuse that volume's existing backing.
struct Published {
    uint64_t identity;
    long error;
};

Published filesystem(const Volume& volume) {
    unsigned disk = 0;
    while (disk < block::device_count() && block::device(disk) != volume.device)
        ++disk;
    auto* query = make<struct tunix_hardware_query>();
    if (!query)
        return {0, -TU_ENOMEM};
    query->version = TU_HARDWARE_VERSION;
    query->bytes = sizeof(*query);
    query->kind = TU_HARDWARE_PARTITION;
    uint64_t found = 0;
    long error = 0;
    do {
        if ((error = block::observation::query(*query)))
            break;
        for (unsigned i = 0; i < query->count; ++i) {
            const auto& row = query->records.partitions[i];
            if (row.disk == disk + 1 && row.number == volume.partition)
                found = row.mount_device;
        }
    } while (!found && query->count);
    destroy(query);
    return {found, error};
}

struct Handle {
    FsContext* context = nullptr;
    vfs::Path boundary;
    Volume source;
    unsigned rights = 0, allowed = 0;
    task_resource::Ticket charge;

    ~Handle() {
        release_fs_context(context);
    }
};

void handle_stat(vfs::File& file, tunix_stat& output) {
    auto& handle = *static_cast<Handle*>(file.context);
    output.st_mode = TU_S_IFREG | 0400;
    output.st_nlink = 1;
    output.st_ino = vfs::namespace_identity(*handle.context->mounts);
}

void release_handle(vfs::File& file) {
    destroy(static_cast<Handle*>(file.context));
}

const vfs::Operations handle_operations{.read = nullptr,
                                        .write = nullptr,
                                        .ioctl = nullptr,
                                        .release = release_handle,
                                        .stat = handle_stat,
                                        .transferable = true,
                                        .mandatory_cloexec = true};

struct Snapshot {
    task_resource::Ticket charge;
    unsigned count = 0;
    tunix_mount_record rows[vfs::MountTopology::capacity];
};

void snapshot_stat(vfs::File& file, tunix_stat& output) {
    auto& snapshot = *static_cast<Snapshot*>(file.context);
    output.st_mode = TU_S_IFREG | 0400;
    output.st_nlink = 1;
    output.st_size = snapshot.count * sizeof(tunix_mount_record);
    output.st_blksize = 4096;
}

void release_snapshot(vfs::File& file) {
    destroy(static_cast<Snapshot*>(file.context));
}

long read_snapshot(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    auto& snapshot = *static_cast<Snapshot*>(file.context);
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;
    const size_t limit = snapshot.count * sizeof(tunix_mount_record);
    const size_t amount =
        uint64_t(position) < limit ? (bytes < limit - position ? bytes : limit - position) : 0;
    const bool copied =
        !amount || transfer.out(transfer.context, 0,
                                reinterpret_cast<const char*>(snapshot.rows) + position, amount);
    vfs::position_end(file, position + (copied ? amount : 0));
    return copied ? long(amount) : -TU_EFAULT;
}

const vfs::Operations snapshot_operations{.read = read_snapshot,
                                          .write = nullptr,
                                          .ioctl = nullptr,
                                          .release = release_snapshot,
                                          .stat = snapshot_stat,
                                          .mandatory_cloexec = true};

long publish(void* context, const vfs::Operations& operations, uint64_t rights) {
    auto* file = make<vfs::File>();
    if (!file) {
        vfs::File temporary{};
        temporary.context = context;
        operations.release(temporary);
        return -TU_ENOMEM;
    }
    file->context = context;
    file->operations = &operations;
    auto& files = *current_task()->process->files;
    vfs::Reservation reservation;
    long result = vfs::reserve_descriptors(files, 1, reservation);
    if (!result) {
        result = reservation.slots[0];
        const vfs::Descriptor description{file, rights, true};
        if (!vfs::commit_descriptors(files, reservation, &description)) {
            vfs::cancel_descriptors(files, reservation);
            result = -TU_EIO;
        }
    }
    vfs::put(file);
    return result;
}

bool charge(task_resource::Ticket& ticket, size_t bytes) {
    return task_resource::reserve(ticket, task_resource::Kind::metadata,
                                  task_resource::Origin::user,
                                  bytes + sizeof(vfs::File)) == task_resource::Error::none;
}

long snapshot(FsContext& fs) {
    auto* data = make<Snapshot>();
    if (!data)
        return -TU_ENOMEM;
    if (!charge(data->charge, sizeof(*data))) {
        destroy(data);
        return -TU_ENOMEM;
    }
    auto error =
        vfs::namespace_snapshot(*fs.mounts, data->rows, vfs::MountTopology::capacity, data->count);
    if (error) {
        destroy(data);
        return error;
    }
    // Catalog observations are separately revisioned. Source labels may be
    // unavailable after concurrent retirement; filesystem identity stays exact.
    auto* query = make<struct tunix_hardware_query>();
    if (!query) {
        destroy(data);
        return -TU_ENOMEM;
    }
    query->version = TU_HARDWARE_VERSION;
    query->bytes = sizeof(*query);
    query->kind = TU_HARDWARE_PARTITION;
    do {
        if (block::observation::query(*query))
            break;
        for (unsigned p = 0; p < query->count; ++p)
            for (unsigned i = 0; i < data->count; ++i)
                if (query->records.partitions[p].mount_device == data->rows[i].filesystem)
                    volume_name(data->rows[i].source, query->records.partitions[p].disk - 1,
                                query->records.partitions[p].number);
    } while (query->count);
    destroy(query);
    for (unsigned i = 0; i < data->count; ++i)
        if (!data->rows[i].source[0])
            text(data->rows[i].source, data->rows[i].type, sizeof(data->rows[i].source));
    return publish(data, snapshot_operations, TU_RIGHT_READ | TU_RIGHT_STAT);
}
}

long mount_control(uintptr_t address) {
    auto& process = *current_task()->process;
    tunix_mount_request request;
    if (!copy_from(*process.space, &request, address, sizeof(request)))
        return -TU_EFAULT;
    if (request.version != TU_MOUNT_VERSION || request.bytes != sizeof(request) ||
        request.reserved || request.operation > TU_MOUNT_CHECK ||
        request.rights & ~TU_MOUNT_RIGHTS ||
        (request.options | request.allowed_options) & ~TU_MOUNT_OPTIONS ||
        !terminated(request.source) || !terminated(request.type) || !terminated(request.target))
        return -TU_EINVAL;
    if (request.operation == TU_MOUNT_SNAPSHOT) {
        if (request.handle != -1 || request.rights || request.allowed_options || request.options ||
            request.source[0] || request.type[0] || request.target[0])
            return -TU_EINVAL;
        return snapshot(*process.filesystem);
    }
    Guard administrative;
    if (!administrative.held)
        return -TU_EINTR;
    collect();
    vfs::File* pin = nullptr;

    struct Drop {
        vfs::File*& value;

        ~Drop() {
            vfs::put(value);
        }
    } drop{pin};

    Handle* parent = nullptr;
    uint64_t outer = TU_RIGHT_ALL;
    if (request.operation == TU_MOUNT_OPEN) {
        if (request.handle != -1 || request.type[0] || request.options)
            return -TU_EINVAL;
        LockedIrq authority(process.authority_lock);
        if (process.capability_mode || process.credentials.user.effective != 0)
            return -TU_EPERM;
        // Services cannot turn their launch identity/UID into ambient disk authority.
        const auto role = active_service_role(process);
        if (role != service_image::Role::none && role != service_image::Role::init)
            return -TU_EPERM;
    } else {
        vfs::Descriptor descriptor;
        if (auto error =
                vfs::pin_description(*process.files, request.handle, TU_RIGHT_IOCTL, descriptor))
            return error;
        pin = descriptor.file;
        outer = descriptor.rights;
        if (pin->operations != &handle_operations)
            return -TU_EINVAL;
        parent = static_cast<Handle*>(pin->context);
    }
    const unsigned required =
        request.operation == TU_MOUNT_NARROW ? TU_MOUNT_DELEGATE
        : (request.operation == TU_MOUNT_ADD || request.operation == TU_MOUNT_CHECK)
            ? TU_MOUNT_ATTACH
        : request.operation == TU_MOUNT_REMOVE ? TU_MOUNT_DETACH
                                               : 0;
    if (parent && (required & ~parent->rights))
        return -TU_EPERM;
    FsContext& context = parent ? *parent->context : *process.filesystem;
    vfs::Path target;
    if (!request.target[0])
        return -TU_EINVAL;
    security::Credentials credentials;
    {
        LockedIrq authority(process.authority_lock);
        credentials = process.credentials;
    }
    auto error = vfs::namespace_resolve(*context.mounts, context.root, request.target, target,
                                        &credentials, false);
    if (error)
        return error;
    if (!vfs::directory(*target))
        return -TU_ENOTDIR;
    if (parent && !vfs::namespace_beneath(*context.mounts, parent->boundary, target))
        return -TU_EPERM;
    if (request.operation == TU_MOUNT_OPEN || request.operation == TU_MOUNT_NARROW) {
        if (request.type[0] || request.options ||
            (parent &&
             ((request.rights & ~parent->rights) || (request.allowed_options & ~parent->allowed))))
            return -TU_EPERM;
        Volume source = parent ? parent->source : Volume{};
        if (request.source[0]) {
            Volume selected;
            if ((error = resolve_volume(request.source, selected, &source)))
                return error;
            if (source.device && !source.same(selected))
                return -TU_EPERM;
            source = selected;
        }
        auto* handle = make<Handle>();
        if (!handle)
            return -TU_ENOMEM;
        if (!charge(handle->charge, sizeof(*handle))) {
            destroy(handle);
            return -TU_ENOMEM;
        }
        // Capture the filesystem context independently of future process entry.
        auto* captured = create_fs_context();
        if (!captured) {
            destroy(handle);
            return -TU_ENOMEM;
        }
        captured->mounts = context.mounts;
        vfs::retain(*captured->mounts);
        captured->root = context.root;
        captured->cwd = target;
        handle->context = captured;
        handle->boundary = target;
        handle->source = source;
        handle->rights = request.rights;
        handle->allowed = request.allowed_options;
        return publish(handle, handle_operations, outer);
    }
    if (request.rights || (request.allowed_options && request.operation != TU_MOUNT_CHECK))
        return -TU_EINVAL;
    if (request.operation == TU_MOUNT_REMOVE) {
        if (request.type[0] || request.source[0] || request.options)
            return -TU_EINVAL;
        auto* backing = target->node->mount;
        if (parent->source.device) {
            const auto permitted = filesystem(parent->source);
            if (permitted.error)
                return permitted.error;
            if (!permitted.identity || permitted.identity != backing->device)
                return -TU_EPERM;
        }
        if (!target.view() || target.get() != target.view()->root)
            return -TU_EINVAL;
        // Synchronization may sleep. Revalidation/busy checks and atomic detach
        // follow it; no topology lease spans the device wait.
        if (backing->filesystem->sync_backing)
            if ((error = backing->filesystem->sync_backing(*target->node)))
                return error;
        error = vfs::namespace_unmount(*context.mounts, target, parent->boundary);
        target.reset();
        if (!error)
            collect();
        return error;
    }
    Volume volume;
    if ((error = resolve_volume(request.source, volume, &parent->source)))
        return error;
    if (parent->source.device && !parent->source.same(volume))
        return -TU_EPERM;
    // Close the table-probe -> retained-backing admission race with layout
    // commits. A mounted instance then supplies its own media lease.
    storage::Administration storage_admission(*volume.device);
    if (!storage_admission.held)
        return -TU_EINTR;
    if (volume.generation != storage::revision(*volume.device))
        return -TU_ESTALE;
    const auto observed = filesystem(volume);
    if (observed.error)
        return observed.error;
    if (request.operation == TU_MOUNT_CHECK) {
        if (!target.view() || target.get() != target.view()->root ||
            observed.identity != target->node->mount->device ||
            !equal(target->node->mount->filesystem->name,
                   equal(request.type, "vfat") ? "fat32" : request.type))
            return -TU_EXDEV;
        return ((vfs::mount_information_flags(vfs::mount_restrictions(target)) ^ request.options) &
                request.allowed_options)
                   ? -TU_EINVAL
                   : 0;
    }
    const unsigned options = request.options | (TU_MOUNT_OPTIONS & ~parent->allowed);
    const bool fat = equal(request.type, "fat32") || equal(request.type, "vfat");
    if (!fat && !equal(request.type, "ext2"))
        return -TU_ENODEV;
    const auto existing = observed.identity;
    auto root = existing ? vfs::namespace_backing(existing) : vfs::Path{};
    Instance** vacant = nullptr;
    for (auto*& instance : instances) {
        if (!instance && !vacant)
            vacant = &instance;
        if (instance && instance->volume.same(volume))
            root = instance->root();
    }
    Instance* prepared = nullptr;
    if (root) {
        if (!equal(root->node->mount->filesystem->name, fat ? "fat32" : "ext2"))
            return -TU_EINVAL;
        if (!(options & TU_MOUNT_RO) && root->node->mount->read_only)
            return -TU_EROFS;
    } else {
        if (!vacant)
            return -TU_ENOSPC;
        if (!start_retirement())
            return -TU_ENOMEM;
        prepared = make<Instance>();
        if (!prepared)
            return -TU_ENOMEM;
        prepared->volume = volume;
        prepared->fat = fat;
        const bool writable = !(options & TU_MOUNT_RO);
        error = fat ? (writable ? prepared->fat32.open_writable(*volume.device, volume.partition)
                                : prepared->fat32.open_readonly(*volume.device, volume.partition))
                    : (writable
                           ? prepared->ext2.open_writable(*volume.device, volume.partition, false)
                           : prepared->ext2.open_readonly(*volume.device, volume.partition, false));
        if (error) {
            destroy(prepared);
            return error;
        }
        root = prepared->root();
        root->node->mount->view_retired = reclaim_hint;
    }
    vfs::Path attached;
    error = vfs::namespace_attach(*context.mounts, target, root, attached,
                                  vfs::mount_policy_flags(options), parent->boundary);
    if (prepared) {
        if (!error)
            *vacant = prepared;
        else {
            root.reset();
            destroy(prepared);
        }
    }
    return error;
}
}

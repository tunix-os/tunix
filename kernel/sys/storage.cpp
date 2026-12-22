// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../proc/user_internal.hpp"
#include "media.hpp"
#include <kernel/usb/seat.hpp>
#include <tunix/hardware_info.h>
#include <kernel/storage_layout.hpp>
#include <kernel/volume_selector.hpp>
#include <kernel/storage_control.hpp>
#include <kernel/device_tree.hpp>
#include <kernel/ipc.hpp>
#include <kernel/partition_view.hpp>
#include <kernel/partition_media.hpp>
#include <kernel/partition_preview.hpp>
#include <kernel/boot_root.hpp>
#include <kernel/heap.hpp>
#include <tunix/crypto/sha256.hpp>
#include <new>

namespace kernel::user {
namespace {
using storage::Layout;
using storage::Scope;

struct Lock {
    thread::Mutex& gate;
    bool held;

    explicit Lock(thread::Mutex& value) : gate(value), held(gate.lock()) {}

    ~Lock() {
        if (held)
            gate.unlock();
    }
};

template <class T> T* make() {
    void* storage = memory::allocate(sizeof(T), alignof(T));
    return storage ? new (storage) T{} : nullptr;
}

template <class T> void destroy(T* object) {
    if (object) {
        object->~T();
        memory::deallocate(object);
    }
}

bool charge(task_resource::Ticket& ticket, size_t size) {
    return task_resource::reserve(ticket, task_resource::Kind::metadata,
                                  task_resource::Origin::user,
                                  size + sizeof(vfs::File)) == task_resource::Error::none;
}

long publish(void* context, const vfs::Operations& operations, uint64_t rights,
             unsigned flags = 0) {
    auto* file = make<vfs::File>();
    if (!file) {
        vfs::File temporary{};
        temporary.context = context;
        operations.release(temporary);
        return -TU_ENOMEM;
    }
    file->context = context;
    file->operations = &operations;
    file->flags = flags;
    auto& files = *current_task()->process->files;
    vfs::Reservation reservation;
    long result = vfs::reserve_descriptors(files, 1, reservation);
    if (!result) {
        result = reservation.slots()[0];
        const vfs::Descriptor descriptor{file, rights, true};
        if (!vfs::commit_descriptors(files, reservation, &descriptor)) {
            vfs::cancel_descriptors(files, reservation);
            result = -TU_EIO;
        }
    }
    vfs::put(file);
    return result;
}

struct RequesterProof {
    task_resource::Ticket charge;
    tunix_storage_requester value{};
    uint64_t seat = 0, client_image = 0; ///< Private to the scoped media path.
};

void release_proof(vfs::File& file) {
    destroy(static_cast<RequesterProof*>(file.context));
}

void proof_stat(vfs::File&, tunix_stat& stat) {
    stat.st_mode = TU_S_IFREG | 0400;
    stat.st_nlink = 1;
}

long proof_ioctl(vfs::File& file, uint64_t command, vfs::Transfer& transfer, uint64_t) {
    if (command != TUNIX_STORAGE_REQUESTER)
        return -TU_ENOTTY;
    const auto& proof = *static_cast<RequesterProof*>(file.context);
    return transfer.out(transfer.context, 0, &proof.value, sizeof(proof.value)) ? 0 : -TU_EFAULT;
}

const vfs::Operations proof_operations{.read = nullptr,
                                       .write = nullptr,
                                       .ioctl = proof_ioctl,
                                       .release = release_proof,
                                       .stat = proof_stat,
                                       .transferable = true,
                                       .mandatory_cloexec = true};

struct MediaTicket {
    task_resource::Ticket charge;
    MediaAccess access;
    bool used = false;
};

void release_media(vfs::File& file) {
    destroy(static_cast<MediaTicket*>(file.context));
}

const vfs::Operations media_operations{.read = nullptr,
                                       .write = nullptr,
                                       .ioctl = nullptr,
                                       .release = release_media,
                                       .stat = proof_stat,
                                       .transferable = true,
                                       .mandatory_cloexec = true};

// The service may narrow machine policy. It cannot invent a compositor, an
// active seat or a writable partition. The ticket never pins either process.
long issue_media(Process& broker, const tunix_storage_request& r, vfs::File& proof_fd) {
    if (r.rights || r.partition || !r.device || r.sectors || r.slots[0] || r.slots[1] ||
        (r.first ? r.flags != 0 : !(r.flags & TU_STORAGE_READ)))
        return -TU_EINVAL;
    if (proof_fd.operations != &proof_operations ||
        active_service_role(broker) != service_image::Role::storage)
        return -TU_EPERM;
    const auto& proof = *static_cast<const RequesterProof*>(proof_fd.context);
    const auto& peer = proof.value.requester;
    if (!proof.seat || !peer.login.identity || peer.uid != peer.login.uid ||
        peer.real_uid != peer.uid || proof.value.provider != broker.incarnation ||
        proof.value.image != broker.image_epoch)
        return -TU_EPERM;

    MediaAccess access{};
    access.id = r.device;
    access.flags = r.flags;
    access.attachment = r.first;
    access.broker = broker.incarnation;
    access.broker_pid = broker.pid;
    access.broker_image = broker.image_epoch;
    access.uid = peer.uid;
    access.login = peer.login.identity;
    access.process = peer.process;
    access.image = proof.client_image;
    access.seat = proof.seat;

    auto* client = lookup(peer.pid);
    if (!client)
        return -TU_ESTALE;
    {
        Lock image(client->image_lock);
        if (image.held && client->incarnation == access.process &&
            client->image_epoch == access.image &&
            !__atomic_load_n(&client->dying, __ATOMIC_ACQUIRE) &&
            usb::seat::active_login_epoch(*client) == access.seat && client->filesystem) {
            LockedIrq guard(client->filesystem->lock);
            access.space = vfs::namespace_identity(*client->filesystem->mounts);
        }
    }
    put(*client);
    if (!access.space)
        return -TU_ESTALE;
    tunix_device_record part;
    if (!devtree::lookup(access.id, part))
        return -TU_ENODEV;
    if (part.kind != TU_DEV_PARTITION || part.transport != TU_DISK_USB ||
        !(part.flags & TU_DEV_F_READY) ||
        (part.flags & (TU_DEV_F_BUSY | TU_DEV_F_FAULT | TU_DEV_F_REMOVING)))
        return -TU_EPERM;
    if ((r.flags & TU_STORAGE_WRITE) && !(part.flags & TU_DEV_F_WRITABLE))
        return -TU_EROFS;

    auto* ticket = make<MediaTicket>();
    if (!ticket)
        return -TU_ENOMEM;
    if (!charge(ticket->charge, sizeof(*ticket))) {
        destroy(ticket);
        return -TU_ENOMEM;
    }
    ticket->access = access;
    return publish(ticket, media_operations, TU_RIGHT_IOCTL | TU_RIGHT_STAT | TU_RIGHT_TRANSFER);
}

struct Handle {
    const block::Device* device = nullptr;
    unsigned index = 0, partition = 0;
    uint64_t generation = 0, source_first = 0, source_sectors = 0;
    Scope scope;
    task_resource::Ticket charge;
};

void handle_stat(vfs::File& file, tunix_stat& stat) {
    const auto& handle = *static_cast<Handle*>(file.context);
    stat.st_mode = TU_S_IFREG | 0400;
    stat.st_nlink = 1;
    stat.st_ino = handle.index + 1;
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

// The media helper shares an existing canonical epoch with mounted filesystems.
// Blank media has no partition catalog, so use a temporary frozen whole reader.
// Neither admission survives a userspace copy or an interactive planning pause.
long with_reader(const block::Device& device, long (*callback)(void*, const partition::Reader&),
                 void* context) {
    struct Call {
        long (*callback)(void*, const partition::Reader&);
        void* context;
    } call{callback, context};

    const auto result = partition::inspect(
        device,
        [](void* value, const partition::Reader& reader, const partition::Catalog&) {
            auto& call = *static_cast<Call*>(value);
            return call.callback(call.context, reader);
        },
        &call);
    if (result != -TU_EINVAL)
        return result;
    partition::ReadOnlyView view;
    if (auto error = view.open_disk(device))
        return error;
    return callback(context, view.reader());
}

// The v1 editing protocol has two 64-bit slot masks. Charge its maximum
// retained catalog/scratch footprint before admitting a client-owned edit.
constexpr size_t layout_catalog_bytes = TUNIX_STORAGE_EDIT_SLOTS * sizeof(partition::Entry);

using CatalogCall = long (*)(void*, const partition::Reader&, const partition::Catalog*);

long with_catalog(const block::Device& device, CatalogCall callback, void* context) {
    struct Call {
        CatalogCall callback;
        void* context;
        bool entered = false;
    } call{callback, context};

    const auto result = partition::inspect(
        device,
        [](void* value, const partition::Reader& reader, const partition::Catalog& catalog) {
            auto& call = *static_cast<Call*>(value);
            call.entered = true;
            return call.callback(call.context, reader, &catalog);
        },
        &call);
    if (call.entered || result != -TU_EINVAL)
        return result;
    // A disk with no table has no shareable partition lease. Discover it
    // under frozen whole-disk admission to distinguish blank from invalid.
    partition::ReadOnlyView disk;
    if (auto error = disk.open_disk(device))
        return error;
    auto* work = make<partition::Workspace>();
    if (!work)
        return -TU_ENOMEM;
    partition::Catalog catalog{};
    const auto error = disk.discover(*work, catalog);
    destroy(work);
    switch (error) {
    case partition::Error::none:
        return callback(context, disk.reader(), &catalog);
    case partition::Error::absent:
        return callback(context, disk.reader(), nullptr);
    case partition::Error::no_memory:
        return -TU_ENOMEM;
    case partition::Error::io:
        return -TU_EIO;
    case partition::Error::unsupported:
        return -TU_ENOTSUP;
    default:
        return -TU_EINVAL;
    }
}

struct Capture {
    task_resource::Ticket charge;
    Layout layout;
    partition::Workspace workspace;
};

long capture(const block::Device& device, Capture& state) {
    return with_reader(
        device,
        [](void* context, const partition::Reader& reader) {
            auto& state = *static_cast<Capture*>(context);
            return state.layout.capture(reader, state.workspace);
        },
        &state);
}

struct Snapshot {
    task_resource::Ticket charge;
    tunix_storage_info info{};
    OwnedArray<tunix_storage_partition> rows;
};

void release_snapshot(vfs::File& file) {
    destroy(static_cast<Snapshot*>(file.context));
}

void snapshot_stat(vfs::File& file, tunix_stat& stat) {
    const auto& snapshot = *static_cast<Snapshot*>(file.context);
    stat.st_mode = TU_S_IFREG | 0400;
    stat.st_nlink = 1;
    stat.st_size = sizeof(snapshot.info) + size_t(snapshot.info.count) * sizeof(snapshot.rows[0]);
    stat.st_blksize = 4096;
}

long read_snapshot(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    auto& snapshot = *static_cast<Snapshot*>(file.context);
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;
    const size_t limit =
        sizeof(snapshot.info) + size_t(snapshot.info.count) * sizeof(snapshot.rows[0]);
    const size_t count =
        uint64_t(position) < limit ? (bytes < limit - position ? bytes : limit - position) : 0;
    const size_t head =
        uint64_t(position) < sizeof(snapshot.info) ? sizeof(snapshot.info) - position : 0;
    const size_t first = count < head ? count : head;
    const bool copied =
        (!first ||
         transfer.out(transfer.context, 0,
                      reinterpret_cast<const uint8_t*>(&snapshot.info) + position, first)) &&
        (first == count || transfer.out(transfer.context, first,
                                        reinterpret_cast<const uint8_t*>(snapshot.rows.data) +
                                            (position + first - sizeof(snapshot.info)),
                                        count - first));
    vfs::position_end(file, position + (copied ? count : 0));
    return copied ? long(count) : -TU_EFAULT;
}

const vfs::Operations snapshot_operations{.read = read_snapshot,
                                          .write = nullptr,
                                          .ioctl = nullptr,
                                          .release = release_snapshot,
                                          .stat = snapshot_stat,
                                          .transferable = true,
                                          .mandatory_cloexec = true,
                                          .seekable = true};

const partition::Entry* find_partition(const partition::Catalog* catalog, unsigned number) {
    if (catalog)
        for (unsigned i = 0; i < catalog->count; ++i)
            if (catalog->entries[i].number == number)
                return &catalog->entries[i];
    return nullptr;
}

struct SnapshotCapture {
    Snapshot& snapshot;
    unsigned number;
};

long capture_snapshot(void* context, const partition::Reader& reader,
                      const partition::Catalog* catalog) {
    auto& capture = *static_cast<SnapshotCapture*>(context);
    auto& snapshot = capture.snapshot;
    const auto* selected = capture.number ? find_partition(catalog, capture.number) : nullptr;
    if (capture.number && !selected)
        return -TU_ENOENT;
    const unsigned count = selected ? 1 : catalog ? catalog->count : 0;
    if (!charge(snapshot.charge, sizeof(snapshot) + size_t(count) * sizeof(snapshot.rows[0])) ||
        (count && !snapshot.rows.allocate(count)))
        return -TU_ENOMEM;
    snapshot.info.count = count;
    snapshot.info.table_error = catalog ? 0 : TU_ENOENT;
    snapshot.info.format = catalog ? catalog->format == partition::Format::gpt ? 2 : 1 : 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto& entry = selected ? *selected : catalog->entries[i];
        auto& row = snapshot.rows[i];
        row = {entry.first, entry.sectors, entry.attributes, entry.number, entry.mbr_type, {}, {}};
        __builtin_memcpy(row.type_guid, entry.type_guid, 16);
        __builtin_memcpy(row.unique_guid, entry.unique_guid, 16);
    }
    tunix::crypto::Sha256 hash;
    hash.init();
    hash.update(&reader.sectors, sizeof(reader.sectors));
    hash.update(&reader.sector_bytes, sizeof(reader.sector_bytes));
    if (snapshot.info.format == 2) {
        hash.update(catalog->disk_guid, sizeof(catalog->disk_guid));
        hash.update(&catalog->first_data, sizeof(catalog->first_data));
        hash.update(&catalog->end_data, sizeof(catalog->end_data));
        hash.update(&catalog->gpt_checksum, sizeof(catalog->gpt_checksum));
        if (count)
            hash.update(snapshot.rows.data, size_t(count) * sizeof(snapshot.rows[0]));
    } else {
        uint8_t mbr[512];
        if (!reader.read(reader.context, 0, mbr, sizeof(mbr)))
            return -TU_EIO;
        hash.update(mbr, sizeof(mbr));
    }
    hash.finish(snapshot.info.revision);
    return 0;
}

struct Data {
    task_resource::Ticket charge;
    thread::Mutex gate;
    const block::Device* device = nullptr;
    unsigned index = 0;
    uint64_t generation = 0, source_first = 0, first = 0, sectors = 0;
    unsigned access = 0;
    bool partition_bound = false;
    bool registered_writer = false;
    uint64_t write_first = 0, write_end = 0; ///< Whole-disk data fence, in bytes.
    partition::WritableView writer;
    partition::Preview* preview = nullptr;
    unsigned candidate = 0;
    uint8_t scratch[4096]{};

    ~Data() {
        destroy(preview);
    }
};

void release_data(vfs::File& file) {
    auto* data = static_cast<Data*>(file.context);
    auto* disk = data->registered_writer ? data->device : nullptr;
    destroy(data);
    if (disk)
        devtree::raw_writer(*disk, false);
}

void data_stat(vfs::File& file, tunix_stat& stat) {
    const auto& data = *static_cast<Data*>(file.context);
    stat.st_mode = TU_S_IFBLK | 0600;
    stat.st_nlink = 1;
    stat.st_ino = stat.st_rdev = data.index + 1;
    stat.st_size = data.sectors * data.device->geometry.sector_bytes;
    stat.st_blksize = data.device->geometry.sector_bytes;
    stat.st_blocks = stat.st_size / 512;
}

long data_ioctl(vfs::File& file, uint64_t command, vfs::Transfer& transfer, uint64_t) {
    if (command != TUNIX_STORAGE_GEOMETRY)
        return -TU_ENOTTY;
    const auto& data = *static_cast<Data*>(file.context);
    const tunix_storage_geometry output{
        TUNIX_STORAGE_VERSION, sizeof(output), data.device->geometry.sector_bytes,
        data.access,           data.index + 1, data.sectors};
    return transfer.out(transfer.context, 0, &output, sizeof(output)) ? 0 : -TU_EFAULT;
}

long data_transfer(vfs::File& file, vfs::Transfer& transfer, size_t bytes, uint64_t offset,
                   bool writing) {
    auto& data = *static_cast<Data*>(file.context);
    const unsigned required = writing ? TU_STORAGE_WRITE : TU_STORAGE_READ;
    if (!(data.access & required))
        return -TU_EPERM;
    Lock gate(data.gate);
    if (!gate.held)
        return -TU_EINTR;
    const uint64_t limit = data.sectors * data.device->geometry.sector_bytes;
    if (offset > limit || (writing && bytes > limit - offset))
        return -TU_EINVAL;
    if (bytes > limit - offset)
        bytes = size_t(limit - offset);
    const uint64_t absolute =
        (data.source_first + data.first) * data.device->geometry.sector_bytes + offset;
    // Partition writers already hold a checked extent disjoint from metadata.
    if (writing && bytes && !data.partition_bound &&
        (absolute < data.write_first || absolute > data.write_end ||
         bytes > data.write_end - absolute))
        return -TU_EPERM; // Raw data authority cannot bypass layout/boot-code policy.
    size_t done = 0;
    while (done < bytes) {
        const size_t count =
            bytes - done < sizeof(data.scratch) ? bytes - done : sizeof(data.scratch);
        long error = 0;
        if (data.preview) {
            if (writing && !transfer.in(transfer.context, done, data.scratch, count))
                error = -TU_EFAULT;
            if (!error)
                error = data.preview->transfer(offset + done, data.scratch, count, writing);
            if (!error && !writing && !transfer.out(transfer.context, done, data.scratch, count))
                error = -TU_EFAULT;
        } else if (writing) {
            if (!transfer.in(transfer.context, done, data.scratch, count))
                error = -TU_EFAULT;
            else {
                // Raw formatters can dirty more pages than the physical cache
                // holds. Reserve this chunk through the same pressure/writeback
                // gate as filesystem edits, after the faultable input copy.
                const auto relative =
                    data.first * data.device->geometry.sector_bytes + offset + done;
                const unsigned pages = unsigned(((relative % 4096) + count + 4095) / 4096);
                error = data.writer.begin_edit(pages);
                if (!error) {
                    error = data.writer.write(relative, data.scratch, count);
                    data.writer.end_edit();
                }
            }
        } else if (data.access & TU_STORAGE_WRITE) {
            error =
                data.writer.read(data.first * data.device->geometry.sector_bytes + offset + done,
                                 data.scratch, count);
            if (!error && !transfer.out(transfer.context, done, data.scratch, count))
                error = -TU_EFAULT;
        } else {
            struct Read {
                Data& data;
                uint64_t offset;
                size_t bytes;
            } read{data, absolute + done, count};

            error = with_reader(
                *data.device,
                [](void* context, const partition::Reader& reader) -> long {
                    auto& read = *static_cast<Read*>(context);
                    if (read.data.partition_bound &&
                        storage::revision(*read.data.device) != read.data.generation)
                        return -TU_ESTALE;
                    return reader.read(reader.context, read.offset, read.data.scratch, read.bytes)
                               ? 0
                               : -TU_EIO;
                },
                &read);
            if (!error && !transfer.out(transfer.context, done, data.scratch, count))
                error = -TU_EFAULT;
        }
        if (error)
            return done ? long(done) : error;
        done += count;
    }
    return long(done);
}

long read_data_at(vfs::File& f, vfs::Transfer& t, size_t n, uint64_t at) {
    return data_transfer(f, t, n, at, false);
}

long write_data_at(vfs::File& f, vfs::Transfer& t, size_t n, uint64_t at) {
    return data_transfer(f, t, n, at, true);
}

long positioned(vfs::File& file, vfs::Transfer& transfer, size_t bytes, bool writing) {
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;
    const auto result = data_transfer(file, transfer, bytes, uint64_t(position), writing);
    vfs::position_end(file, position + (result > 0 ? result : 0));
    return result;
}

long read_data(vfs::File& f, vfs::Transfer& t, size_t n) {
    return positioned(f, t, n, false);
}

long write_data(vfs::File& f, vfs::Transfer& t, size_t n) {
    return positioned(f, t, n, true);
}

long sync_data(vfs::File& file, vfs::SyncIntent) {
    auto& data = *static_cast<Data*>(file.context);
    Lock lock(data.gate);
    if (!lock.held)
        return -TU_EINTR;
    return !data.preview && (data.access & TU_STORAGE_WRITE) ? data.writer.flush() : 0;
}

constexpr vfs::Operations data_operations{.read = read_data,
                                          .write = write_data,
                                          .ioctl = data_ioctl,
                                          .release = release_data,
                                          .stat = data_stat,
                                          .transferable = true,
                                          .mandatory_cloexec = true,
                                          .sync = sync_data,
                                          .read_at = read_data_at,
                                          .write_at = write_data_at,
                                          .seekable = true};

// Default CLOEXEC. Only a forked checker clears it. The preview cannot
// escape via SCM_RIGHTS or be mistaken for a raw storage-service writer.
constexpr auto checker_operations = [] {
    auto ops = data_operations;
    ops.mandatory_cloexec = false;
    ops.transferable = false;
    return ops;
}();
constexpr auto checker_rights =
    TU_RIGHT_READ | TU_RIGHT_WRITE | TU_RIGHT_SEEK | TU_RIGHT_STAT | TU_RIGHT_SYNC | TU_RIGHT_IOCTL;

struct Edit {
    task_resource::Ticket charge;
    thread::Mutex gate;
    const block::Device* device = nullptr;
    unsigned index = 0;
    uint64_t generation = 0;
    Scope scope;
    Layout layout;
    partition::Workspace workspace;
    partition::Catalog candidate;
    bool consumed = false, committed = false;
};

void release_edit(vfs::File& file) {
    destroy(static_cast<Edit*>(file.context));
}

void edit_stat(vfs::File& file, tunix_stat& stat) {
    const auto& edit = *static_cast<Edit*>(file.context);
    stat.st_mode = TU_S_IFBLK | 0600;
    stat.st_nlink = 1;
    stat.st_ino = stat.st_rdev = edit.index + 1;
    stat.st_size = edit.layout.sectors() * edit.layout.sector_bytes();
    stat.st_blksize = edit.layout.sector_bytes();
    stat.st_blocks = stat.st_size / 512;
}

long edit_ioctl(vfs::File& file, uint64_t command, vfs::Transfer& transfer, uint64_t) {
    if (command != TUNIX_STORAGE_GEOMETRY)
        return -TU_ENOTTY;
    auto& edit = *static_cast<Edit*>(file.context);
    const tunix_storage_geometry output{TUNIX_STORAGE_VERSION,
                                        sizeof(output),
                                        edit.layout.sector_bytes(),
                                        TU_STORAGE_GEOMETRY_LAYOUT |
                                            (edit.scope.rights & TU_STORAGE_LAYOUT
                                                 ? unsigned(TU_STORAGE_LAYOUT)
                                                 : unsigned(TU_STORAGE_PROBE)),
                                        edit.index + 1,
                                        edit.layout.sectors()};
    return transfer.out(transfer.context, 0, &output, sizeof(output)) ? 0 : -TU_EFAULT;
}

long edit_transfer(vfs::File& file, vfs::Transfer& transfer, size_t bytes, uint64_t offset,
                   bool writing) {
    auto& edit = *static_cast<Edit*>(file.context);
    Lock lock(edit.gate);
    if (!lock.held)
        return -TU_EINTR;
    if (edit.consumed)
        return -TU_ESTALE;
    // Preflight the entire extent before copying any payload. Layout guarantees
    // these private buffers remain resident and unchanged under this gate.
    const uint64_t limit = edit.layout.sectors() * edit.layout.sector_bytes();
    if (!writing && offset >= limit)
        return 0;
    if (offset > limit || (writing && bytes > limit - offset))
        return -TU_EINVAL;
    if (bytes > limit - offset)
        bytes = size_t(limit - offset);
    if (!edit.layout.allows(offset, bytes))
        return -TU_EACCES;
    uint8_t scratch[512];
    size_t done = 0;
    while (done < bytes) {
        const size_t n = bytes - done < sizeof(scratch) ? bytes - done : sizeof(scratch);
        long error;
        if (writing) {
            error = transfer.in(transfer.context, done, scratch, n)
                        ? edit.layout.write(offset + done, scratch, n)
                        : -TU_EFAULT;
        } else {
            error = edit.layout.read_metadata(offset + done, scratch, n);
            if (!error && !transfer.out(transfer.context, done, scratch, n))
                error = -TU_EFAULT;
        }
        if (error)
            return done ? long(done) : error;
        done += n;
    }
    return long(done);
}

long read_edit_at(vfs::File& f, vfs::Transfer& t, size_t n, uint64_t at) {
    return edit_transfer(f, t, n, at, false);
}

long write_edit_at(vfs::File& f, vfs::Transfer& t, size_t n, uint64_t at) {
    return edit_transfer(f, t, n, at, true);
}

long edit_positioned(vfs::File& file, vfs::Transfer& transfer, size_t bytes, bool writing) {
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;
    const auto result = edit_transfer(file, transfer, bytes, uint64_t(position), writing);
    vfs::position_end(file, position + (result > 0 ? result : 0));
    return result;
}

long read_edit(vfs::File& f, vfs::Transfer& t, size_t n) {
    return edit_positioned(f, t, n, false);
}

long write_edit(vfs::File& f, vfs::Transfer& t, size_t n) {
    return edit_positioned(f, t, n, true);
}

long sync_edit(vfs::File& file, vfs::SyncIntent) {
    auto& edit = *static_cast<Edit*>(file.context);
    Lock lock(edit.gate);
    if (!lock.held)
        return -TU_EINTR;
    // Staging is not persistent IO. Only explicit successful COMMIT can make a
    // durability claim; fsync must not silently pretend to commit a proposal.
    return edit.committed ? 0 : -TU_ENOTSUP;
}

const vfs::Operations edit_operations{.read = read_edit,
                                      .write = write_edit,
                                      .ioctl = edit_ioctl,
                                      .release = release_edit,
                                      .stat = edit_stat,
                                      .transferable = true,
                                      .mandatory_cloexec = true,
                                      .sync = sync_edit,
                                      .read_at = read_edit_at,
                                      .write_at = write_edit_at,
                                      .seekable = true};

long commit(Edit& edit) {
    storage::Administration serialization(*edit.device);
    if (!serialization.held)
        return -TU_EINTR;
    Lock lock(edit.gate);
    if (!lock.held)
        return -TU_EINTR;
    if (edit.consumed || storage::revision(*edit.device) != edit.generation)
        return -TU_ESTALE;
    if (storage::revision(*edit.device) == UINT64_MAX)
        return -TU_EOVERFLOW;
    if (auto error = edit.layout.validate(edit.scope, edit.workspace, edit.candidate))
        return error;
    auto* current = make<Capture>();
    if (!current)
        return -TU_ENOMEM;

    struct Drop {
        Capture* value;

        ~Drop() {
            destroy(value);
        }
    } drop{current};

    if (!charge(current->charge, sizeof(*current) + 2 * layout_catalog_bytes))
        return -TU_ENOMEM;
    partition::WritableView writer;
    if (auto error = writer.open_disk(*edit.device))
        return error; // EBUSY has no effects.
    auto error = current->layout.capture(writer.reader(), current->workspace);
    if (error)
        return error;
    if (!current->layout.same(edit.layout))
        return -TU_ESTALE;
    // All hostile state and revision checks precede any byte publication. From
    // here an error may have partial effects, so the session cannot be replayed.
    const auto head = edit.layout.head_bytes(), tail = edit.layout.tail_bytes();
    error = writer.begin_edit(unsigned((head + tail + 4095) / 4096 + 2));
    if (error)
        return error;
    edit.consumed = true;
    if (!serialization.advance()) {
        writer.end_edit();
        return -TU_EOVERFLOW;
    }
    devtree::media_changed(*edit.device);
    error = writer.write(0, edit.layout.proposed(), head);
    if (!error)
        error = writer.write(edit.layout.sectors() * edit.layout.sector_bytes() - tail,
                             edit.layout.proposed() + head, tail);
    writer.end_edit();
    if (!error)
        error = writer.flush();
    if (error) {
        writer.poison(error);
        return error;
    }
    error = writer.close();
    edit.committed = !error;
    return error;
}
}

bool current_media_access(Process& caller, const MediaAccess& access) {
    if (caller.incarnation != access.process || caller.image_epoch != access.image ||
        __atomic_load_n(&caller.dying, __ATOMIC_ACQUIRE) || !access.seat ||
        usb::seat::active_login_epoch(caller) != access.seat ||
        vfs::namespace_identity(*caller.filesystem->mounts) != access.space)
        return false;
    {
        LockedIrq authority(caller.authority_lock);
        const auto& uid = caller.credentials.user;
        if (caller.capability_mode || caller.login.identity != access.login ||
            uid.real != access.uid || uid.effective != access.uid)
            return false;
    }
    // A restarted storage provider may have a different policy. Old tickets
    // must fail even when its replacement acquires the same PID and role.
    auto* broker = lookup(access.broker_pid);
    if (!broker)
        return false;
    const bool current =
        broker->incarnation == access.broker &&
        __atomic_load_n(&broker->image_epoch, __ATOMIC_ACQUIRE) == access.broker_image &&
        !__atomic_load_n(&broker->dying, __ATOMIC_ACQUIRE) &&
        active_service_role(*broker) == service_image::Role::storage;
    put(*broker);
    return current;
}

long claim_media(Process& process, vfs::File& file, MediaAccess& result) {
    if (file.operations != &media_operations)
        return -TU_EPERM;
    auto& ticket = *static_cast<MediaTicket*>(file.context);
    if (!current_media_access(process, ticket.access) ||
        __atomic_exchange_n(&ticket.used, true, __ATOMIC_ACQ_REL))
        return -TU_ESTALE;
    result = ticket.access;
    return 0;
}

long open_boot_preview(const block::Device& device, unsigned number) {
    auto* data = make<Data>();
    if (!data)
        return -TU_ENOMEM;
    long error = -TU_ENOMEM;
    if (charge(data->charge, sizeof(*data) + sizeof(partition::Preview))) {
        data->preview = make<partition::Preview>();
        if (data->preview)
            error = data->preview->open(device, number);
    }
    if (error) {
        destroy(data);
        return error;
    }
    data->device = &device;
    data->index = device.index;
    data->candidate = number;
    data->partition_bound = true;
    data->sectors = data->preview->reader().sectors;
    data->access = TU_STORAGE_READ | TU_STORAGE_WRITE;
    return publish(data, checker_operations, checker_rights, TU_O_RDWR);
}

long read_boot_fstab(const block::Device& device, unsigned number, int preview,
                     const vfs::BootTable& output) {
    if (preview == -1) {
        partition::ReadOnlyView view;
        if (auto error = view.open_partition(device, number))
            return error;
        return vfs::boot_fstab(view.reader(), output);
    }
    vfs::Descriptor pin;
    if (auto e = vfs::pin_description(*current_task()->process->files, preview, TU_RIGHT_READ, pin))
        return e;

    struct Drop {
        vfs::File* file;

        ~Drop() {
            vfs::put(file);
        }
    } drop{pin.file};

    if (pin.file->operations != &checker_operations)
        return -TU_EINVAL;
    auto& data = *static_cast<Data*>(pin.file->context);
    if (!data.preview || data.device != &device || data.candidate != number)
        return -TU_EXDEV;
    Lock lock(data.gate);
    if (!lock.held)
        return -TU_EINTR;
    return vfs::boot_fstab(data.preview->reader(), output);
}

long open_boot_check_partition(const storage::Volume& volume) {
    const auto& device = *volume.device;
    storage::Administration admission(device);
    if (!admission.held)
        return -TU_EINTR;
    if (!volume.partition || volume.generation != storage::revision(device))
        return -TU_ESTALE;
    auto* data = make<Data>();
    if (!data)
        return -TU_ENOMEM;
    long error = -TU_ENOMEM;
    if (charge(data->charge, sizeof(*data))) {
        data->device = &device;
        data->index = volume.disk;
        data->partition_bound = true;
        data->generation = volume.generation;
        data->access = TU_STORAGE_READ | TU_STORAGE_WRITE;
        data->source_first = volume.first;
        data->sectors = volume.sectors;
        error = data->writer.open_partition(device, volume.partition);
    }
    if (error) {
        destroy(data);
        return error;
    }
    // This checker may modify a real superblock. The earlier root preview
    // above is private and cannot change the public volume identity.
    devtree::raw_writer(device, true, volume.partition);
    data->registered_writer = true;
    return publish(data, checker_operations, checker_rights, TU_O_RDWR);
}

long storage_control(uintptr_t address) {
    auto& process = *current_task()->process;
    tunix_storage_request request;
    if (!copy_from(*process.space, &request, address, sizeof(request)))
        return -TU_EFAULT;
    if (request.version != TUNIX_STORAGE_VERSION || request.size != sizeof(request) ||
        request.operation > TU_STORAGE_AUTHORIZE_MEDIA || request.reserved ||
        request.rights & ~TU_STORAGE_RIGHTS ||
        request.flags & ~(TU_STORAGE_READ | TU_STORAGE_WRITE))
        return -TU_EINVAL;
    vfs::File* pin = nullptr;

    struct Drop {
        vfs::File*& file;

        ~Drop() {
            vfs::put(file);
        }
    } drop{pin};

    if (request.operation == TU_STORAGE_AUTHORIZE_MEDIA) {
        if (auto error = vfs::get(*process.files, request.handle, TU_RIGHT_IOCTL, pin))
            return error;
        return issue_media(process, request, *pin);
    }
    if (request.operation == TU_STORAGE_REQUESTER_PROOF) {
        if (request.flags || request.rights || request.device || request.partition ||
            request.first || request.sectors || request.slots[0] || request.slots[1])
            return -TU_EINVAL;
        if (!vfs::lock(process.image_lock))
            return -TU_EINTR;

        struct Unlock {
            Process& process;

            ~Unlock() {
                process.image_lock.unlock();
            }
        } unlock{process};

        if (active_service_role(process) != service_image::Role::storage)
            return -TU_EPERM;
        if (auto error = vfs::get(*process.files, request.handle, TU_RIGHT_SOCKET_CONTROL, pin))
            return error;
        tunix_login_peer principal{};
        tunix_service_peer peer{};
        uint64_t seat;
        if (!ipc::snapshot_service_peer(*pin, principal, peer, seat) ||
            peer.provider != process.incarnation || !principal.process)
            return -TU_EPERM;
        auto* proof = make<RequesterProof>();
        if (!proof)
            return -TU_ENOMEM;
        if (!charge(proof->charge, sizeof(*proof))) {
            destroy(proof);
            return -TU_ENOMEM;
        }
        proof->seat = seat;
        proof->client_image = peer.image;
        proof->value = {TUNIX_STORAGE_VERSION, sizeof(proof->value), process.incarnation,
                        process.image_epoch, principal};
        return publish(proof, proof_operations, TU_RIGHT_IOCTL | TU_RIGHT_STAT | TU_RIGHT_TRANSFER);
    }
    Handle* parent = nullptr;
    uint64_t outer = TU_RIGHT_ALL;
    if (request.operation == TU_STORAGE_OPEN) {
        if (request.handle != -1 || request.flags)
            return -TU_EINVAL;
        if (!may_administer_machine(process))
            return -TU_EPERM;
    } else {
        vfs::Descriptor descriptor;
        if (auto error =
                vfs::pin_description(*process.files, request.handle, TU_RIGHT_IOCTL, descriptor))
            return error;
        pin = descriptor.file;
        outer = descriptor.rights;
        if (request.operation == TU_STORAGE_COMMIT) {
            // Removing WRITE from an edit FD must remove publication authority
            // too, even when bytes were staged before descriptor attenuation.
            if (!(outer & TU_RIGHT_WRITE))
                return -TU_EPERM;
            if (request.flags || request.rights || request.device || request.partition ||
                request.first || request.sectors || request.slots[0] || request.slots[1])
                return -TU_EINVAL;
            return pin->operations == &edit_operations ? commit(*static_cast<Edit*>(pin->context))
                                                       : -TU_EINVAL;
        }
        if (pin->operations != &handle_operations)
            return -TU_EINVAL;
        parent = static_cast<Handle*>(pin->context);
    }
    const auto index = parent ? parent->index : request.device ? request.device - 1 : UINT64_MAX;
    if (index >= block::device_count())
        return -TU_ENODEV;
    const auto* device = parent ? parent->device : block::device(size_t(index));
    if (!device)
        return -TU_ENODEV;
    storage::Administration serialization(*device);
    if (!serialization.held)
        return -TU_EINTR;
    if (parent && parent->partition && parent->generation != storage::revision(*device))
        return -TU_ESTALE;
    if (request.operation == TU_STORAGE_NARROW_UUID ||
        request.operation == TU_STORAGE_NARROW_LABEL ||
        request.operation == TU_STORAGE_NARROW_PARTUUID) {
        // Require a complete enrolled disk: scanning identifiers must not disclose
        // signatures outside a delegated extent. The normal NARROW checks
        // below still enforce the rights ceiling and outer descriptor rights.
        if (!parent || parent->partition || !(parent->scope.rights & TU_STORAGE_PROBE) ||
            !(parent->scope.rights & TU_STORAGE_DELEGATE) || !(outer & TU_RIGHT_READ) ||
            parent->scope.first || parent->scope.sectors != device->geometry.sectors ||
            request.rights & ~(TU_STORAGE_READ | TU_STORAGE_WRITE))
            return -TU_EPERM;
        const unsigned bytes = request.partition;
        const bool label = request.operation == TU_STORAGE_NARROW_LABEL;
        const bool part = request.operation == TU_STORAGE_NARROW_PARTUUID;
        if (!bytes || bytes > sizeof(request.slots) ||
            (!label && bytes != 16 && bytes != (part ? 5u : 4u)) || request.flags ||
            request.first || request.sectors || request.device != index + 1)
            return -TU_EINVAL;
        char selector[sizeof("PARTUUID=00000000-0000-0000-0000-000000000000")];
        const auto* prefix = label ? "LABEL=" : part ? "PARTUUID=" : "UUID=";
        char* out = selector;
        while (*prefix)
            *out++ = *prefix++;
        const auto* id = reinterpret_cast<const uint8_t*>(request.slots);
        for (unsigned i = 0; i < sizeof(request.slots); ++i) {
            if (i >= bytes) {
                if (id[i])
                    return -TU_EINVAL;
                continue;
            }
            if (label) {
                if (!id[i])
                    return -TU_EINVAL;
                *out++ = static_cast<char>(id[i]);
                continue;
            }
            if (bytes == 4 ? i == 2 : bytes == 5 ? i == 4 : i == 4 || i == 6 || i == 8 || i == 10)
                *out++ = '-';
            constexpr char hex[] = "0123456789abcdef";
            *out++ = hex[id[i] >> 4];
            *out++ = hex[id[i] & 15];
        }
        *out = 0;
        const storage::Volume scope{device};
        storage::Volume selected;
        if (auto error = storage::resolve_volume(selector, selected, &scope))
            return error == -TU_EPERM ? -TU_ENOENT : error;
        request.operation = TU_STORAGE_NARROW;
        request.partition = selected.partition;
        request.sectors = selected.sectors;
        request.slots[0] = request.slots[1] = 0;
    }
    if (request.operation == TU_STORAGE_OPEN || request.operation == TU_STORAGE_NARROW) {
        if (!request.rights || request.flags || !request.sectors ||
            (request.rights & TU_STORAGE_LAYOUT_META && !(request.rights & TU_STORAGE_LAYOUT)) ||
            (request.partition &&
             (request.rights & (TU_STORAGE_LAYOUT | TU_STORAGE_LAYOUT_META))) ||
            (parent &&
             (!(parent->scope.rights & TU_STORAGE_DELEGATE) || request.device != index + 1)))
            return -TU_EPERM;

        struct Selection {
            unsigned number;
            uint64_t first, sectors;
        } selection{request.partition, 0, device->geometry.sectors};

        if (auto error = with_catalog(
                *device,
                [](void* context, const partition::Reader&, const partition::Catalog* catalog) {
                    auto& selection = *static_cast<Selection*>(context);
                    if (!selection.number)
                        return 0l;
                    const auto* entry = find_partition(catalog, selection.number);
                    if (!entry)
                        return -long(TU_ENOENT);
                    selection.first = entry->first;
                    selection.sectors = entry->sectors;
                    return 0l;
                },
                &selection))
            return error;
        const auto first = selection.first, sectors = selection.sectors;
        Scope scope{
            request.rights, request.first, request.sectors, {request.slots[0], request.slots[1]}};
        if (request.first > sectors || request.sectors > sectors - request.first)
            return -TU_EINVAL;
        if (parent) {
            if (parent->partition && parent->partition != request.partition)
                return -TU_EPERM;
            Scope relative = scope;
            if (!parent->partition && request.partition)
                relative.first += first;
            if (!parent->scope.narrows(relative))
                return -TU_EPERM;
        }
        auto* handle = make<Handle>();
        if (!handle)
            return -TU_ENOMEM;
        if (!charge(handle->charge, sizeof(*handle))) {
            destroy(handle);
            return -TU_ENOMEM;
        }
        handle->device = device;
        handle->index = unsigned(index);
        handle->partition = request.partition;
        handle->generation = storage::revision(*device);
        handle->source_first = first;
        handle->source_sectors = sectors;
        handle->scope = scope;
        return publish(handle, handle_operations, outer);
    }
    if (request.device || request.partition || request.rights || request.first || request.sectors ||
        request.slots[0] || request.slots[1] ||
        (request.operation != TU_STORAGE_IO && request.flags))
        return -TU_EINVAL;
    const unsigned required =
        (request.operation == TU_STORAGE_INSPECT || request.operation == TU_STORAGE_LAYOUT_VIEW)
            ? unsigned(TU_STORAGE_PROBE)
        : request.operation == TU_STORAGE_EDIT ? unsigned(TU_STORAGE_LAYOUT)
                                               : request.flags;
    if (!required || (required & ~parent->scope.rights))
        return -TU_EPERM;
    const uint64_t needed =
        request.operation == TU_STORAGE_EDIT ? TU_RIGHT_READ | TU_RIGHT_WRITE
        : (request.operation == TU_STORAGE_INSPECT || request.operation == TU_STORAGE_LAYOUT_VIEW)
            ? uint64_t(TU_RIGHT_READ)
            : (request.flags & TU_STORAGE_READ ? uint64_t(TU_RIGHT_READ) : 0ull) |
                  (request.flags & TU_STORAGE_WRITE ? uint64_t(TU_RIGHT_WRITE) : 0ull);
    if (needed & ~outer)
        return -TU_EPERM;
    if (request.operation == TU_STORAGE_IO) {
        if (request.flags & ~(TU_STORAGE_READ | TU_STORAGE_WRITE))
            return -TU_EINVAL;
        auto* data = make<Data>();
        if (!data)
            return -TU_ENOMEM;
        if (!charge(data->charge, sizeof(*data))) {
            destroy(data);
            return -TU_ENOMEM;
        }
        data->device = device;
        data->index = unsigned(index);
        data->generation = storage::revision(*device);
        data->partition_bound = parent->partition != 0;
        data->source_first = parent->source_first;
        data->first = parent->scope.first;
        data->sectors = parent->scope.sectors;
        data->access = request.flags;
        if (request.flags & TU_STORAGE_WRITE) {
            const auto error = parent->partition
                                   ? data->writer.open_partition(*device, parent->partition)
                                   : data->writer.open_disk(*device);
            if (error) {
                destroy(data);
                return error;
            }
        }
        if ((request.flags & TU_STORAGE_WRITE) && !parent->partition) {
            auto* work = make<partition::Workspace>();
            if (!work) {
                destroy(data);
                return -TU_ENOMEM;
            }
            partition::Catalog catalog{};
            const auto error = data->writer.discover(*work, catalog);
            destroy(work);
            if (error != partition::Error::none && error != partition::Error::absent) {
                destroy(data);
                return error == partition::Error::no_memory     ? -TU_ENOMEM
                       : error == partition::Error::io          ? -TU_EIO
                       : error == partition::Error::unsupported ? -TU_ENOTSUP
                                                                : -TU_EINVAL;
            }
            const bool gpt =
                error == partition::Error::none && catalog.format == partition::Format::gpt;
            const auto sector = device->geometry.sector_bytes;
            data->write_first = (gpt ? catalog.first_data : 1) * sector;
            data->write_end = (gpt ? catalog.end_data : device->geometry.sectors) * sector;
        }
        uint64_t rights =
            TU_RIGHT_STAT | TU_RIGHT_SEEK | TU_RIGHT_IOCTL | TU_RIGHT_TRANSFER | TU_RIGHT_SYNC;
        if (request.flags & TU_STORAGE_READ)
            rights |= TU_RIGHT_READ;
        if (request.flags & TU_STORAGE_WRITE) {
            rights |= TU_RIGHT_WRITE;
            devtree::raw_writer(*device, true, parent->partition);
            data->registered_writer = true;
        }
        return publish(data, data_operations, rights & outer,
                       request.flags == TU_STORAGE_READ    ? TU_O_RDONLY
                       : request.flags == TU_STORAGE_WRITE ? TU_O_WRONLY
                                                           : TU_O_RDWR);
    }
    if (request.operation == TU_STORAGE_EDIT || request.operation == TU_STORAGE_LAYOUT_VIEW) {
        auto* state = make<Capture>();
        if (!state)
            return -TU_ENOMEM;

        struct Cleanup {
            Capture* p;

            ~Cleanup() {
                destroy(p);
            }
        } cleanup{state};

        if (!charge(state->charge, sizeof(*state) + 2 * layout_catalog_bytes))
            return -TU_ENOMEM;
        if (auto error = capture(*device, *state))
            return error;
        auto* edit = make<Edit>();
        if (!edit)
            return -TU_ENOMEM;
        if (!charge(edit->charge, sizeof(*edit) + 3 * layout_catalog_bytes)) {
            destroy(edit);
            return -TU_ENOMEM;
        }
        edit->device = device;
        edit->index = unsigned(index);
        edit->generation = storage::revision(*device);
        edit->scope = parent->scope;
        const bool readonly = request.operation == TU_STORAGE_LAYOUT_VIEW;
        if (readonly)
            edit->scope.rights = TU_STORAGE_PROBE;
        edit->layout = static_cast<Layout&&>(state->layout);
        const uint64_t rights = TU_RIGHT_READ | TU_RIGHT_SEEK | TU_RIGHT_STAT | TU_RIGHT_IOCTL |
                                TU_RIGHT_TRANSFER |
                                (readonly ? 0ull : uint64_t(TU_RIGHT_WRITE | TU_RIGHT_SYNC));
        return publish(edit, edit_operations, outer & rights, readonly ? TU_O_RDONLY : TU_O_RDWR);
    }
    auto* snapshot = make<Snapshot>();
    if (!snapshot)
        return -TU_ENOMEM;
    snapshot->info = {TUNIX_STORAGE_VERSION,
                      sizeof(snapshot->info),
                      index + 1,
                      device->geometry.sectors,
                      device->geometry.sector_bytes,
                      0,
                      0,
                      0,
                      {}};
    SnapshotCapture capture{*snapshot, parent->partition};
    if (auto error = with_catalog(*device, capture_snapshot, &capture)) {
        destroy(snapshot);
        return error;
    }
    return publish(snapshot, snapshot_operations,
                   outer & (TU_RIGHT_READ | TU_RIGHT_SEEK | TU_RIGHT_STAT | TU_RIGHT_TRANSFER));
}
}

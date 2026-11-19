#include "../proc/user_internal.hpp"
#include <kernel/storage_layout.hpp>
#include <kernel/volume_selector.hpp>
#include <kernel/storage_control.hpp>
#include <kernel/ipc.hpp>
#include <kernel/partition_view.hpp>
#include <kernel/partition_media.hpp>
#include <kernel/heap.hpp>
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
        result = reservation.slots[0];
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
    tunix_storage_partition rows[TUNIX_STORAGE_PARTITIONS]{};
};

void release_snapshot(vfs::File& file) {
    destroy(static_cast<Snapshot*>(file.context));
}

void snapshot_stat(vfs::File& file, tunix_stat& stat) {
    const auto& snapshot = *static_cast<Snapshot*>(file.context);
    stat.st_mode = TU_S_IFREG | 0400;
    stat.st_nlink = 1;
    stat.st_size = sizeof(snapshot.info) + snapshot.info.count * sizeof(snapshot.rows[0]);
    stat.st_blksize = 4096;
}

long read_snapshot(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    auto& snapshot = *static_cast<Snapshot*>(file.context);
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;
    const size_t limit = sizeof(snapshot.info) + snapshot.info.count * sizeof(snapshot.rows[0]);
    const size_t count =
        uint64_t(position) < limit ? (bytes < limit - position ? bytes : limit - position) : 0;
    const bool copied =
        !count || transfer.out(transfer.context, 0,
                               reinterpret_cast<const uint8_t*>(&snapshot.info) + position, count);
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

struct Data {
    task_resource::Ticket charge;
    thread::Mutex gate;
    const block::Device* device = nullptr;
    unsigned index = 0;
    uint64_t generation = 0, source_first = 0, first = 0, sectors = 0;
    unsigned access = 0;
    bool gpt = false, partition_bound = false;
    partition::WritableView writer;
    uint8_t scratch[4096]{};
};

void release_data(vfs::File& file) {
    destroy(static_cast<Data*>(file.context));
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
    const uint64_t head = data.gpt ? 16384 + 2 * data.device->geometry.sector_bytes
                                   : data.device->geometry.sector_bytes;
    const uint64_t tail = data.device->geometry.sectors * data.device->geometry.sector_bytes -
                          (data.gpt ? 16384 + data.device->geometry.sector_bytes : 0);
    if (writing && bytes && (absolute < head || absolute > tail || bytes > tail - absolute))
        return -TU_EPERM; // Raw data authority cannot bypass layout/boot-code policy.
    size_t done = 0;
    while (done < bytes) {
        const size_t count =
            bytes - done < sizeof(data.scratch) ? bytes - done : sizeof(data.scratch);
        long error = 0;
        if (writing) {
            if (!transfer.in(transfer.context, done, data.scratch, count))
                error = -TU_EFAULT;
            else {
                // Raw formatters can dirty more pages than the physical cache
                // holds. Reserve this chunk through the same pressure/writeback
                // gate as filesystem edits, after the faultable input copy.
                const auto relative = data.first * data.device->geometry.sector_bytes + offset + done;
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
    return !lock.held ? -TU_EINTR : data.access & TU_STORAGE_WRITE ? data.writer.flush() : 0;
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

    if (!charge(current->charge, sizeof(*current)))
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
        data->gpt = volume.gpt;
        error = data->writer.open_partition(device, volume.partition);
    }
    if (error) {
        destroy(data);
        return error;
    }
    // Default CLOEXEC; only the forked checker child clears it. Ordinary
    // storage broker writers retain their mandatory CLOEXEC policy.
    static constexpr auto checker_operations = [] {
        auto ops = data_operations;
        ops.mandatory_cloexec = false;
        ops.transferable = false;
        return ops;
    }();
    return publish(data, checker_operations,
                   TU_RIGHT_READ | TU_RIGHT_WRITE | TU_RIGHT_SEEK | TU_RIGHT_STAT | TU_RIGHT_SYNC |
                       TU_RIGHT_IOCTL,
                   TU_O_RDWR);
}

long storage_control(uintptr_t address) {
    auto& process = *current_task()->process;
    tunix_storage_request request;
    if (!copy_from(*process.space, &request, address, sizeof(request)))
        return -TU_EFAULT;
    if (request.version != TUNIX_STORAGE_VERSION || request.size != sizeof(request) ||
        request.operation > TU_STORAGE_NARROW_UUID || request.reserved ||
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
        if (!ipc::snapshot_service_peer(*pin, principal, peer) ||
            peer.provider != process.incarnation || !principal.process)
            return -TU_EPERM;
        auto* proof = make<RequesterProof>();
        if (!proof)
            return -TU_ENOMEM;
        if (!charge(proof->charge, sizeof(*proof))) {
            destroy(proof);
            return -TU_ENOMEM;
        }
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
    if (index >= block::max_devices)
        return -TU_ENODEV;
    const auto* device = parent ? parent->device : block::device(size_t(index));
    if (!device)
        return -TU_ENODEV;
    storage::Administration serialization(*device);
    if (!serialization.held)
        return -TU_EINTR;
    if (parent && parent->partition && parent->generation != storage::revision(*device))
        return -TU_ESTALE;
    if (request.operation == TU_STORAGE_NARROW_UUID) {
        // Require a complete enrolled disk: scanning UUIDs must not disclose
        // signatures outside a delegated extent. The normal NARROW checks
        // below still enforce the rights ceiling and outer descriptor rights.
        if (!parent || parent->partition || !(parent->scope.rights & TU_STORAGE_PROBE) ||
            !(parent->scope.rights & TU_STORAGE_DELEGATE) || !(outer & TU_RIGHT_READ) ||
            parent->scope.first || parent->scope.sectors != device->geometry.sectors ||
            request.rights & ~(TU_STORAGE_READ | TU_STORAGE_WRITE))
            return -TU_EPERM;
        const unsigned bytes = request.partition;
        if ((bytes != 4 && bytes != 16) || request.flags || request.first || request.sectors ||
            request.device != index + 1)
            return -TU_EINVAL;
        char selector[42] = "UUID=";
        char* out = selector + 5;
        const auto* id = reinterpret_cast<const uint8_t*>(request.slots);
        for (unsigned i = 0; i < sizeof(request.slots); ++i) {
            if (i >= bytes) {
                if (id[i])
                    return -TU_EINVAL;
                continue;
            }
            if (bytes == 4 ? i == 2 : i == 4 || i == 6 || i == 8 || i == 10)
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
        auto* state = make<Capture>();
        if (!state)
            return -TU_ENOMEM;

        struct Cleanup {
            Capture* p;

            ~Cleanup() {
                destroy(p);
            }
        } cleanup{state};

        if (!charge(state->charge, sizeof(*state)))
            return -TU_ENOMEM;
        if (auto error = capture(*device, *state))
            return error;
        uint64_t first = 0, sectors = device->geometry.sectors;
        if (request.partition) {
            bool found = false;
            for (unsigned i = 0; i < state->layout.catalog().count; ++i) {
                const auto& entry = state->layout.catalog().entries[i];
                if (entry.number == request.partition) {
                    first = entry.first;
                    sectors = entry.sectors;
                    found = true;
                }
            }
            if (!found)
                return -TU_ENOENT;
        }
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
        auto* state = make<Capture>();
        if (!state) {
            destroy(data);
            return -TU_ENOMEM;
        }
        if (!charge(state->charge, sizeof(*state))) {
            destroy(state);
            destroy(data);
            return -TU_ENOMEM;
        }
        // A writer already owns the canonical cache epoch; avoid attempting a
        // second, conflicting claim while determining its protected layout.
        const auto error =
            request.flags & TU_STORAGE_WRITE
                ? parent->partition ? capture(*device, *state)
                                    : state->layout.capture(data->writer.reader(), state->workspace)
                : capture(*device, *state);
        if (!error)
            data->gpt =
                !state->layout.blank() && state->layout.catalog().format == partition::Format::gpt;
        destroy(state);
        if (error) {
            destroy(data);
            return error;
        }
        uint64_t rights =
            TU_RIGHT_STAT | TU_RIGHT_SEEK | TU_RIGHT_IOCTL | TU_RIGHT_TRANSFER | TU_RIGHT_SYNC;
        if (request.flags & TU_STORAGE_READ)
            rights |= TU_RIGHT_READ;
        if (request.flags & TU_STORAGE_WRITE)
            rights |= TU_RIGHT_WRITE;
        return publish(data, data_operations, rights & outer,
                       request.flags == TU_STORAGE_READ    ? TU_O_RDONLY
                       : request.flags == TU_STORAGE_WRITE ? TU_O_WRONLY
                                                           : TU_O_RDWR);
    }
    auto* state = make<Capture>();
    if (!state)
        return -TU_ENOMEM;

    struct Cleanup {
        Capture* p;

        ~Cleanup() {
            destroy(p);
        }
    } cleanup{state};

    if (!charge(state->charge, sizeof(*state)))
        return -TU_ENOMEM;
    if (auto error = capture(*device, *state))
        return error;
    if (request.operation == TU_STORAGE_EDIT || request.operation == TU_STORAGE_LAYOUT_VIEW) {
        auto* edit = make<Edit>();
        if (!edit)
            return -TU_ENOMEM;
        if (!charge(edit->charge, sizeof(*edit))) {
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
        edit->layout = state->layout;
        const uint64_t rights = TU_RIGHT_READ | TU_RIGHT_SEEK | TU_RIGHT_STAT | TU_RIGHT_IOCTL |
                                TU_RIGHT_TRANSFER |
                                (readonly ? 0ull : uint64_t(TU_RIGHT_WRITE | TU_RIGHT_SYNC));
        return publish(edit, edit_operations, outer & rights, readonly ? TU_O_RDONLY : TU_O_RDWR);
    }
    auto* snapshot = make<Snapshot>();
    if (!snapshot)
        return -TU_ENOMEM;
    if (!charge(snapshot->charge, sizeof(*snapshot))) {
        destroy(snapshot);
        return -TU_ENOMEM;
    }
    snapshot->info = {TUNIX_STORAGE_VERSION,
                      sizeof(snapshot->info),
                      index + 1,
                      device->geometry.sectors,
                      device->geometry.sector_bytes,
                      0,
                      state->layout.blank()                                      ? 0u
                      : state->layout.catalog().format == partition::Format::gpt ? 2u
                                                                                 : 1u,
                      state->layout.blank() ? unsigned(TU_ENOENT) : 0u,
                      {}};
    state->layout.digest(snapshot->info.revision);
    for (unsigned i = 0; i < state->layout.catalog().count; ++i) {
        const auto& entry = state->layout.catalog().entries[i];
        if (parent->partition && parent->partition != entry.number)
            continue;
        auto& row = snapshot->rows[snapshot->info.count++];
        row = {entry.first, entry.sectors, entry.attributes, entry.number, entry.mbr_type, {}, {}};
        __builtin_memcpy(row.type_guid, entry.type_guid, 16);
        __builtin_memcpy(row.unique_guid, entry.unique_guid, 16);
    }
    return publish(snapshot, snapshot_operations,
                   outer & (TU_RIGHT_READ | TU_RIGHT_SEEK | TU_RIGHT_STAT | TU_RIGHT_TRANSFER));
}
}

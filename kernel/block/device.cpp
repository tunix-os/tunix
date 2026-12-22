// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_device.hpp>
#include <kernel/workload_resources.hpp>
#include <kernel/block_observation.hpp>
#include <kernel/device_tree.hpp>

namespace kernel::block::observation {
constinit Registry registry;
}

namespace kernel::block {
namespace {
struct alignas(64) Admission {
    Device disk{};
    MediaGate gate;
    devtree::DiskEntry tree;
};

constinit StableIndex<Admission> records;
size_t count;

bool registered(const Device* object) {
    return object && device(object->index) == object;
}
}

const Device* register_device(Geometry geometry, void* context, Operations operations,
                              const Metadata& metadata) {
    if (metadata.transport > Transport::usb ||
        (metadata.pci_valid && (metadata.slot > 31 || metadata.function > 7)))
        return nullptr;
    const auto index = device_count();
    if (index == UINT32_MAX || !operations.submit || !operations.cancel || !operations.wait ||
        !operations.release ||
        validate(geometry, {Operation::read, 0, 1, geometry.sector_bytes}) != Error::none)
        return nullptr;
    auto* record = records.prepare(index);
    if (!record || !observation::registry.prepare(index))
        return nullptr;
    auto& disk = record->disk;
    disk = {geometry, context, operations, metadata, unsigned(index)};
    // Strings come from devices, not trusted prose. Copy bounded fields and
    // sanitize before publication so later observers cannot emit control bytes.
    auto sanitize = [](char* text, size_t capacity) {
        text[capacity - 1] = 0;
        for (size_t i = 0; i + 1 < capacity && text[i]; ++i)
            if (uint8_t(text[i]) < 32 || uint8_t(text[i]) > 126)
                text[i] = '?';
    };
    sanitize(disk.metadata.model, sizeof(metadata.model));
    sanitize(disk.metadata.serial, sizeof(metadata.serial));
    __atomic_store_n(&count, index + 1, __ATOMIC_RELEASE);
#if !__STDC_HOSTED__
    devtree::disk_added(record->tree, disk);
#endif
    return &disk;
}

size_t device_count() {
    return __atomic_load_n(&count, __ATOMIC_ACQUIRE);
}

const Device* device(size_t index) {
    return index < device_count() ? &records.find(index)->disk : nullptr;
}

bool online(const Device& disk) {
    return !disk.operations.online || disk.operations.online(disk.context);
}

const Device* select(const Selector& selection) {
    if (selection.transport == Transport::unknown || selection.transport > Transport::usb ||
        (selection.pci && (selection.slot > 31 || selection.function > 7)))
        return nullptr;
    const Device* found = nullptr;
    for (size_t i = 0; i < device_count(); ++i) {
        auto& candidate = *device(i);
        if (!online(candidate))
            continue;
        const auto& m = candidate.metadata;
        if (m.transport != selection.transport || m.unit != selection.unit ||
            (selection.pci &&
             (!m.pci_valid || m.segment != selection.segment || m.bus != selection.bus ||
              m.slot != selection.slot || m.function != selection.function)))
            continue;
        if (found)
            return nullptr;
        found = &candidate;
    }
    return found;
}

Error submit(const Device& device, const Request& request, const void* data, Io& output,
             const WriteOwner* owner, WriteSnapshot* snapshot) {
    if (!registered(&device))
        return Error::invalid;
    const auto error = validate(device.geometry, request);
    if (error != Error::none)
        return error;
    if (snapshot && (!owner || request.operation != Operation::write ||
                     !snapshot->contains(data, request.bytes)))
        return Error::invalid;
    if (request.operation == Operation::write && !data)
        return Error::invalid;
    auto& gate = records.find(device.index)->gate;
    const bool mutation = request.operation != Operation::read;
    const auto epoch = owner ? owner->epoch_ : 0;
    if (owner && (owner->device_ != &device || !epoch))
        return Error::invalid;
    if (!(owner      ? gate.begin_owned(epoch)
          : mutation ? gate.begin_mutation()
                     : gate.begin_read_io()))
        return Error::busy;
    Ticket ticket;
    // The caller owns the image across submission. Tickets cannot be released
    // until published to the caller. Reserved progress keeps its prepaid copy.
    const bool borrow =
        snapshot && request.service == Service::ordinary && device.operations.submit_snapshot;
    const auto issue = borrow ? device.operations.submit_snapshot : device.operations.submit;
    auto funded = request;
#if !__STDC_HOSTED__
    auto* owner_group = user::workload::io_owner();
    funded.workload = user::workload::io_identity(owner_group);
    funded.weight = user::workload::io_weight(owner_group);
#endif
    const auto result = issue(device.context, funded, data, ticket);
    if (result == Error::none) {
#if !__STDC_HOSTED__
        user::workload::submit_io(owner_group, mutation, request.bytes);
#endif
        if (borrow)
            snapshot->retain();
        output.snapshot_ = borrow ? snapshot : nullptr;
        output.device = &device;
        output.ticket = ticket;
        output.mutation_ = mutation;
        output.owner_epoch_ = epoch;
    } else {
        // Failed submission never acquired a live handle.
        if (owner)
            gate.end_owned(epoch);
        else if (mutation)
            gate.end_mutation();
        else
            gate.end_read_io();
    }
    return result;
}

bool cancel(Io io) {
    return registered(io.device) && io.device->operations.cancel(io.device->context, io.ticket);
}

Error wait(Io io, void* output, size_t capacity) {
    return registered(io.device)
               ? io.device->operations.wait(io.device->context, io.ticket, output, capacity)
               : Error::invalid;
}

bool release(Io io) {
    if (!registered(io.device) || !io.device->operations.release(io.device->context, io.ticket))
        return false;
    if (io.snapshot_)
        io.snapshot_->put();
    auto& gate = records.find(io.device->index)->gate;
    return io.owner_epoch_ ? gate.end_owned(io.owner_epoch_)
           : io.mutation_  ? gate.end_mutation()
                           : gate.end_read_io();
}

bool acquire_read(const Device& device) {
    return registered(&device) && records.find(device.index)->gate.acquire_read();
}

bool release_read(const Device& device) {
    return registered(&device) && records.find(device.index)->gate.release_read();
}
}

namespace kernel::block {
bool acquire_write(const Device& device, WriteOwner& owner) {
    if (owner.epoch_ || !registered(&device) || !device.geometry.writable || !device.geometry.flush)
        return false;
    uint64_t epoch;
    if (!records.find(device.index)->gate.acquire_write(epoch))
        return false;
    owner.device_ = &device;
    owner.epoch_ = epoch;
    return true;
}

bool release_write(WriteOwner& owner) {
    if (!registered(owner.device_) || !owner.epoch_ ||
        !records.find(owner.device_->index)->gate.release_write(owner.epoch_))
        return false;
    owner.device_ = nullptr;
    owner.epoch_ = 0;
    return true;
}
}

namespace kernel::block {
BatchResult submit_batch(const Device& disk, const Submission* entries, Io* output, size_t count,
                         const WriteOwner* owner) {
    if (!registered(&disk) || count > max_batch || (count && (!entries || !output)))
        return {0, Error::invalid};
    for (size_t i = 0; i < count; ++i) {
        const auto error =
            submit(disk, entries[i].request, entries[i].write_data, output[i], owner);
        if (error != Error::none)
            return {i, error};
    }
    return {count, Error::none};
}

Error poll(Io io, Lifecycle::State& state, Error& result) {
    if (!registered(io.device))
        return Error::invalid;
    if (!io.device->operations.poll)
        return Error::unsupported;
    Lifecycle::State next_state;
    Error next_result;
    const auto error =
        io.device->operations.poll(io.device->context, io.ticket, next_state, next_result);
    if (error == Error::none) {
        state = next_state;
        result = next_result;
    }
    return error;
}

Error observe(const Device& disk, uint64_t& sequence) {
    if (!registered(&disk))
        return Error::invalid;
    if (!disk.operations.observe || !disk.operations.wait_activity || !disk.operations.poll)
        return Error::unsupported;
    sequence = disk.operations.observe(disk.context);
    return Error::none;
}

Error wait_activity(const Device& disk, uint64_t sequence, uint64_t deadline, bool& changed) {
    if (!registered(&disk))
        return Error::invalid;
    if (!disk.operations.observe || !disk.operations.wait_activity || !disk.operations.poll)
        return Error::unsupported;
    changed = disk.operations.wait_activity(disk.context, sequence, deadline);
    return Error::none;
}
}

namespace kernel::devtree {
DiskEntry* disk_entry(unsigned index) {
    return index < block::device_count() ? &block::records.find(index)->tree : nullptr;
}
}

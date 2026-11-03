#include <kernel/block_device.hpp>

namespace kernel::block {
namespace {
constinit Device devices[max_devices]{};

struct alignas(64) Admission {
    MediaGate gate;
};

constinit Admission admission[max_devices]{};
size_t count;

bool registered(const Device* object) {
    for (size_t i = 0; i < device_count(); ++i)
        if (object == devices + i)
            return true;
    return false;
}
}

const Device* register_device(Geometry geometry, void* context, Operations operations,
                              const Metadata& metadata) {
    if (metadata.transport > Transport::nvme ||
        (metadata.pci_valid && (metadata.slot > 31 || metadata.function > 7)))
        return nullptr;
    const auto index = device_count();
    if (index == max_devices || !operations.submit || !operations.cancel || !operations.wait ||
        !operations.release ||
        validate(geometry, {Operation::read, 0, 1, geometry.sector_bytes}) != Error::none)
        return nullptr;
    devices[index] = {geometry, context, operations, metadata};
    // Strings come from devices, not trusted prose. Copy bounded fields and
    // sanitize before publication so later observers cannot emit control bytes.
    auto sanitize = [](char* text, size_t capacity) {
        text[capacity - 1] = 0;
        for (size_t i = 0; i + 1 < capacity && text[i]; ++i)
            if (uint8_t(text[i]) < 32 || uint8_t(text[i]) > 126)
                text[i] = '?';
    };
    sanitize(devices[index].metadata.model, sizeof(metadata.model));
    sanitize(devices[index].metadata.serial, sizeof(metadata.serial));
    __atomic_store_n(&count, index + 1, __ATOMIC_RELEASE);
    return devices + index;
}

size_t device_count() {
    return __atomic_load_n(&count, __ATOMIC_ACQUIRE);
}

const Device* device(size_t index) {
    return index < device_count() ? devices + index : nullptr;
}

Error submit(const Device& device, const Request& request, const void* data, Io& output,
             const WriteOwner* owner) {
    if (!registered(&device))
        return Error::invalid;
    const auto error = validate(device.geometry, request);
    if (error != Error::none)
        return error;
    if (request.operation == Operation::write && !data)
        return Error::invalid;
    auto& gate = admission[&device - devices].gate;
    const bool mutation = request.operation != Operation::read;
    const auto epoch = owner ? owner->epoch_ : 0;
    if (owner && (owner->device_ != &device || !epoch))
        return Error::invalid;
    if (!(owner      ? gate.begin_owned(epoch)
          : mutation ? gate.begin_mutation()
                     : gate.begin_read_io()))
        return Error::busy;
    Ticket ticket;
    const auto result = device.operations.submit(device.context, request, data, ticket);
    if (result == Error::none) {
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
    auto& gate = admission[io.device - devices].gate;
    return io.owner_epoch_ ? gate.end_owned(io.owner_epoch_)
           : io.mutation_  ? gate.end_mutation()
                           : gate.end_read_io();
}

bool acquire_read(const Device& device) {
    return registered(&device) && admission[&device - devices].gate.acquire_read();
}

bool release_read(const Device& device) {
    return registered(&device) && admission[&device - devices].gate.release_read();
}
}

namespace kernel::block {
bool acquire_write(const Device& device, WriteOwner& owner) {
    if (owner.epoch_ || !registered(&device) || !device.geometry.writable || !device.geometry.flush)
        return false;
    uint64_t epoch;
    if (!admission[&device - devices].gate.acquire_write(epoch))
        return false;
    owner.device_ = &device;
    owner.epoch_ = epoch;
    return true;
}

bool release_write(WriteOwner& owner) {
    if (!registered(owner.device_) || !owner.epoch_ ||
        !admission[owner.device_ - devices].gate.release_write(owner.epoch_))
        return false;
    owner.device_ = nullptr;
    owner.epoch_ = 0;
    return true;
}
}

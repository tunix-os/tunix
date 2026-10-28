#include <kernel/block_device.hpp>

namespace kernel::block {
namespace {
constinit Device devices[max_devices]{};
size_t count;

bool registered(const Device* object) {
    for (size_t i = 0; i < device_count(); ++i)
        if (object == devices + i)
            return true;
    return false;
}
}

const Device* register_device(Geometry geometry, void* context, Operations operations) {
    const auto index = device_count();
    if (index == max_devices || !operations.submit || !operations.cancel || !operations.wait ||
        !operations.release ||
        validate(geometry, {Operation::read, 0, 1, geometry.sector_bytes}) != Error::none)
        return nullptr;
    devices[index] = {geometry, context, operations};
    __atomic_store_n(&count, index + 1, __ATOMIC_RELEASE);
    return devices + index;
}

size_t device_count() {
    return __atomic_load_n(&count, __ATOMIC_ACQUIRE);
}

const Device* device(size_t index) {
    return index < device_count() ? devices + index : nullptr;
}

Error submit(const Device& device, const Request& request, const void* data, Io& output) {
    if (!registered(&device))
        return Error::invalid;
    const auto error = validate(device.geometry, request);
    if (error != Error::none)
        return error;
    if (request.operation == Operation::write && !data)
        return Error::invalid;
    Ticket ticket;
    const auto result = device.operations.submit(device.context, request, data, ticket);
    if (result == Error::none)
        output = {&device, ticket};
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
    return registered(io.device) && io.device->operations.release(io.device->context, io.ticket);
}
}

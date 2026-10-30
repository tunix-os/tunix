#include <kernel/usb/runtime.hpp>
#include <kernel/debug.hpp>
#include <tunix/abi.h>

namespace kernel::usb::runtime {
namespace {
constinit SpinLock lock;
constinit thread::WaitQueue changed;
constinit Registry registry;
constinit Outputs outputs;
}

bool publish(unsigned index, const Description& description, Handle& handle) {
    {
        LockedIrq held(lock);
        if (!registry.publish(index, description, handle))
            return false;
    }
    changed.wake_all();
    return true;
}

void withdraw(Handle handle) {
    {
        LockedIrq held(lock);
        if (!registry.live(handle))
            return;
        outputs.withdraw(handle, -TU_ENODEV);
        if (!registry.withdraw(handle))
            debug::panic("usb", "report sequence exhausted");
    }
    changed.wake_all();
}

bool report(Handle handle, const uint8_t* bytes, size_t size) {
    {
        LockedIrq held(lock);
        if (!registry.report(handle, bytes, size))
            return false;
    }
    changed.wake_all();
    return true;
}

bool describe(Handle handle, Description& description) {
    LockedIrq held(lock);
    return registry.describe(handle, description);
}

bool next_interface(unsigned& cursor, Description& description) {
    LockedIrq held(lock);
    return registry.next_interface(cursor, description);
}

bool next(Event& event) {
    LockedIrq held(lock);
    return registry.next(event);
}

void discard_events() {
    LockedIrq held(lock);
    registry.discard_events();
}

thread::WaitQueue& waiters() {
    return changed;
}

bool pending(void*) {
    return registry.pending();
}

long output_submit(uint64_t owner, const Output& request, uint64_t& ticket) {
    LockedIrq held(lock);
    if (request.interface.index == 64) return -TU_ENOTSUP; // Kernel PS/2 transport has no HID output endpoint.
    if (!registry.live(request.interface))
        return -TU_ENODEV;
    return outputs.submit(owner, request, ticket) ? 0 : -TU_EAGAIN;
}

bool output_take(unsigned first, unsigned end, Output& request) {
    LockedIrq held(lock);
    return outputs.take(first, end, request);
}

void output_complete(uint64_t ticket, long result) {
    LockedIrq held(lock);
    if (!outputs.complete(ticket, result))
        debug::panic("usb", "unknown output completion");
}

bool output_collect(uint64_t owner, uint64_t ticket, long& result) {
    LockedIrq held(lock);
    return outputs.collect(owner, ticket, result);
}

void output_retire(uint64_t owner) {
    LockedIrq held(lock);
    outputs.retire(owner);
}

}

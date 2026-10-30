#include <kernel/usb/runtime.hpp>
#include <kernel/debug.hpp>

namespace kernel::usb::runtime {
namespace {
constinit SpinLock lock;
constinit thread::WaitQueue changed;
constinit Registry registry;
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

thread::WaitQueue& waiters() {
    return changed;
}

bool pending(void*) {
    return registry.pending();
}
}

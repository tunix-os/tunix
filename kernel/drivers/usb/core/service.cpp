#include <kernel/usb/service.hpp>
#include <kernel/usb/runtime.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/spinlock.hpp>
#include <tunix/input_service.h>
#include "../../../proc/user_internal.hpp"

namespace kernel::usb::service {
namespace {
constinit SpinLock lock;
user::Process* owner = nullptr;
}

void retire(user::Process& process) {
    LockedIrq held(lock);
    if (owner == &process)
        owner = nullptr;
}

long control(unsigned operation, uintptr_t pointer) {
    auto* task = user::current_task();
    if (!task || user::active_service_role(*task->process) != service_image::Role::input)
        return -TU_EPERM;
    auto& process = *task->process;
    {
        LockedIrq held(lock);
        if (operation == TU_INPUT_BIND) {
            if (pointer)
                return -TU_EINVAL;
            if (owner)
                return -TU_EBUSY;
            owner = &process;
            // A new service begins from a fresh inventory. Never replay a prior
            // service's queued keystrokes into a new terminal session.
            runtime::Event event;
            while (runtime::next(event)) {
            }
            return 0;
        }
        if (owner != &process)
            return -TU_EPERM;
    }
    if (operation == TU_INPUT_ENUMERATE || operation == TU_INPUT_DESCRIBE) {
        tunix_input_description output{};
        if (!user::copy_from(*process.space, &output, pointer, sizeof(output)))
            return -TU_EFAULT;
        if (output.reserved || output.handle.reserved)
            return -TU_EINVAL;
        runtime::Description description;
        auto cursor = output.cursor;
        const bool found =
            operation == TU_INPUT_ENUMERATE
                ? runtime::next_interface(cursor, description)
                : runtime::describe({output.handle.index, output.handle.generation}, description);
        if (!found)
            return -TU_ENOENT;
        output = {};
        output.cursor = cursor;
        output.handle = {description.handle.index, 0, description.handle.generation};
        output.number = description.number;
        output.subclass = description.subclass;
        output.protocol = description.protocol;
        output.endpoint = description.endpoint;
        output.report_bytes = description.report_bytes;
        output.packet_bytes = description.packet_bytes;
        for (unsigned i = 0; i < description.report_bytes; ++i)
            output.descriptor[i] = description.descriptor[i];
        return user::copy_to(*process.space, pointer, &output, sizeof(output)) ? 0 : -TU_EFAULT;
    }
    if (operation == TU_INPUT_NEXT) {
        runtime::Event event;
        if (!runtime::next(event))
            return -TU_EAGAIN;
        tunix_input_event output{};
        output.handle = {event.handle.index, 0, event.handle.generation};
        output.sequence = event.sequence;
        output.kind = unsigned(event.kind);
        output.bytes = event.bytes;
        for (unsigned i = 0; i < event.bytes; ++i)
            output.data[i] = event.data[i];
        if (user::copy_to(*process.space, pointer, &output, sizeof(output)))
            return 0;
        // A consumed event cannot silently disappear from a live consumer.
        // Force it to bind and reconstruct its entire device/key state.
        retire(process);
        return -TU_EFAULT;
    }
    return -TU_EINVAL;
}
}

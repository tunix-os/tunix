// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <new>
#include <kernel/heap.hpp>
#include <kernel/usb/service.hpp>
#include <kernel/interactive_profile.hpp>
#include <kernel/usb/input_link.hpp>
#include <kernel/usb/runtime.hpp>
#include <kernel/usb/seat.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/terminal_service.hpp>
#include <tunix/input_service.h>
#include <tunix/seat.h>
#include "../../../proc/user_internal.hpp"

namespace kernel::usb::service {
namespace {
constinit SpinLock lock;
user::Process* owner = nullptr;
}

void retire(user::Process& process) {
    input_link::retire(process);
    runtime::Outputs::Slot* retired;
    {
        LockedIrq held(lock);
        if (owner != &process)
            return;
        runtime::wake_source().bind(0);
        retired = runtime::output_retire(process.incarnation);
        owner = nullptr;
    }
    while (retired) {
        auto* next = retired->retired_next;
        memory::deallocate(retired);
        retired = next;
    }
    // A waiter may have bound before either side enrolled the terminal ring.
    runtime::notify_change();
}

long control(unsigned operation, uintptr_t pointer) {
    auto* task = user::current_task();
    if (task && operation == TU_INPUT_STATUS) {
        const auto role = user::active_service_role(*task->process);
        if (role != service_image::Role::init && role != service_image::Role::input &&
            role != service_image::Role::terminal)
            return -TU_EPERM;
        return pointer ? -TU_EINVAL : long(input_link::online());
    }
#if TUNIX_SCHED_WAKE_PROFILE
    if (task && operation == TU_INPUT_TRACE_CONSUME &&
        user::active_service_role(*task->process) == service_image::Role::terminal) {
        thread::interactive::event(pointer, thread::interactive::consumption);
        return 0;
    }
#endif
    if (task && operation == TU_INPUT_CONNECT)
        return input_link::enroll(*task->process, pointer);
    if (!task || user::active_service_role(*task->process) != service_image::Role::input)
        return -TU_EPERM;
    auto& process = *task->process;
    runtime::RetiredEvents discarded;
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
            discarded = runtime::discard_events();
            runtime::wake_source().bind(process.incarnation);
        } else if (owner != &process)
            return -TU_EPERM;
    }
    if (operation == TU_INPUT_BIND) {
        runtime::release_events(discarded);
        return 0;
    }
    if (operation == TU_INPUT_GRAPHICAL_SEAT)
        return seat::take(process, pointer);
    if (operation == TU_INPUT_SWITCH_GRAPHICAL)
        return pointer ? -TU_EINVAL : seat::request_switch();
#if TUNIX_SCHED_WAKE_PROFILE
    if (operation == TU_INPUT_TRACE_SEAT_SEND) {
        thread::interactive::event(pointer, thread::interactive::seat_send);
        return 0;
    }
    if (operation == TU_INPUT_TRACE_PUBLISH) {
        thread::interactive::event(pointer, thread::interactive::publication);
        return 0;
    }
#endif
    if (operation == TU_INPUT_KICK_TERMINAL) {
        if (pointer)
            return -TU_EINVAL;
        terminal::service::kick_direct_for(0);
        return 0;
    }
    if (operation == TU_INPUT_OBSERVE) {
        const tunix_input_wait observation{runtime::sequence(), UINT64_MAX};
        return user::copy_to(*process.space, pointer, &observation, sizeof(observation))
                   ? 0
                   : -TU_EFAULT;
    }
    if (operation == TU_INPUT_WAIT || operation == TU_INPUT_WAIT_LATENCY_SENSITIVE) {
        tunix_input_wait observation{};
        if (!user::copy_from(*process.space, &observation, pointer, sizeof(observation)))
            return -TU_EFAULT;
        auto changed = [](void* p) {
            return runtime::sequence() != static_cast<tunix_input_wait*>(p)->sequence;
        };
        user::InterruptWait registration(runtime::waiters());
        const auto enrollment =
            operation == TU_INPUT_WAIT_LATENCY_SENSITIVE
                ? sched::WakeEnrollment{&runtime::wake_source(), process.incarnation}
                : sched::WakeEnrollment{};
        const auto result = runtime::waiters().wait(changed, &observation, observation.deadline_ns,
                                                    true, nullptr, enrollment);
        if (result == thread::WaitResult::interrupted)
            return -TU_EINTR;
        return result == thread::WaitResult::invalid ? -TU_EINVAL : 0;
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
    if (operation == TU_INPUT_OUTPUT || operation == TU_INPUT_OUTPUT_RESULT ||
        operation == TU_INPUT_OUTPUT_BUFFERED || operation == TU_INPUT_OUTPUT_RESULT_BUFFERED) {
        const bool buffered =
            operation == TU_INPUT_OUTPUT_BUFFERED || operation == TU_INPUT_OUTPUT_RESULT_BUFFERED;
        const bool submit = operation == TU_INPUT_OUTPUT || operation == TU_INPUT_OUTPUT_BUFFERED;
        tunix_input_output legacy{};
        tunix_input_output_buffer message{};
        if (buffered) {
            if (!user::copy_from(*process.space, &message, pointer, sizeof(message)))
                return -TU_EFAULT;
        } else {
            if (!user::copy_from(*process.space, &legacy, pointer, sizeof(legacy)))
                return -TU_EFAULT;
            message = {legacy.handle,    legacy.ticket,  0, legacy.result, legacy.bytes,
                       legacy.report_id, legacy.reserved};
        }
        if (message.reserved || message.handle.reserved)
            return -TU_EINVAL;
        if (submit) {
            const size_t maximum = buffered ? tunix::hid::report_bytes : sizeof(legacy.data);
            if (message.ticket || !message.bytes || message.bytes > maximum ||
                (buffered && !message.data_address))
                return -TU_EINVAL;
            auto* storage = memory::allocate(sizeof(runtime::Outputs::Slot) + message.bytes,
                                             alignof(runtime::Outputs::Slot));
            if (!storage)
                return -TU_ENOMEM;
            auto* slot = new (storage) runtime::Outputs::Slot{};
            auto* data = reinterpret_cast<uint8_t*>(slot + 1);
            if (buffered) {
                if (!user::copy_from(*process.space, data, message.data_address, message.bytes)) {
                    memory::deallocate(slot);
                    return -TU_EFAULT;
                }
            } else {
                __builtin_memcpy(data, legacy.data, message.bytes);
            }
            auto& request = slot->output;
            request.interface = {message.handle.index, message.handle.generation};
            request.report_id = message.report_id;
            request.bytes = message.bytes;
            request.data = data;
            long error;
            {
                LockedIrq held(lock);
                error = owner == &process
                            ? runtime::output_submit(process.incarnation, *slot, message.ticket)
                            : -TU_EPERM;
            }
            if (error) {
                memory::deallocate(slot);
                return error;
            }
        } else {
            long result;
            if (!runtime::output_collect(process.incarnation, message.ticket, result))
                return -TU_EAGAIN;
            message.result = result;
        }
        legacy.ticket = message.ticket;
        legacy.result = message.result;
        if (buffered ? user::copy_to(*process.space, pointer, &message, sizeof(message))
                     : user::copy_to(*process.space, pointer, &legacy, sizeof(legacy)))
            return 0;
        // A caller losing its completion ticket must not consume queue capacity
        // indefinitely. Running hardware requests retain their own ledger slot.
        retire(process);
        return -TU_EFAULT;
    }
    if (operation == TU_INPUT_NEXT || operation == TU_INPUT_NEXT_BUFFERED) {
        const bool buffered = operation == TU_INPUT_NEXT_BUFFERED;
        tunix_input_event_buffer buffer{};
        if (buffered) {
            if (!user::copy_from(*process.space, &buffer, pointer, sizeof(buffer)))
                return -TU_EFAULT;
            if (buffer.reserved || (buffer.capacity && !buffer.data_address))
                return -TU_EINVAL;
        }
        runtime::Event event;
        const auto result =
            runtime::next(event, buffered ? buffer.capacity : sizeof(tunix_input_event::data));
        if (result == runtime::Fetch::empty)
            return -TU_EAGAIN;
        if (result == runtime::Fetch::short_buffer) {
            buffer.bytes = event.bytes;
            if (buffered && !user::copy_to(*process.space, pointer, &buffer, sizeof(buffer)))
                return -TU_EFAULT;
            return -TU_EMSGSIZE;
        }
#if TUNIX_SCHED_WAKE_PROFILE
        thread::interactive::event(event.sequence, thread::interactive::input_fetch);
#endif
        const tunix_input_handle handle{event.handle.index, 0, event.handle.generation};
        bool copied;
        if (buffered) {
            buffer.handle = handle;
            buffer.sequence = event.sequence;
            buffer.kind = unsigned(event.kind);
            buffer.bytes = event.bytes;
            copied = (!event.bytes || user::copy_to(*process.space, buffer.data_address,
                                                    event.data(), event.bytes)) &&
                     user::copy_to(*process.space, pointer, &buffer, sizeof(buffer));
        } else {
            tunix_input_event output{handle, event.sequence, unsigned(event.kind), event.bytes, {}};
            __builtin_memcpy(output.data, event.data(), event.bytes);
            copied = user::copy_to(*process.space, pointer, &output, sizeof(output));
        }
        runtime::release_event(event);
        if (copied)
            return 0;
        // A consumed event cannot silently disappear from a live consumer.
        // Force it to bind and reconstruct its entire device/key state.
        retire(process);
        return -TU_EFAULT;
    }
    return -TU_EINVAL;
}
}

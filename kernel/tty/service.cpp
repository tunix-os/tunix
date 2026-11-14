#include <kernel/terminal_direct.hpp>
#include <kernel/terminal_service.hpp>
#include <kernel/terminal.hpp>
#include <kernel/userspace.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/service_image.hpp>
#include <kernel/clock.hpp>
#include <kernel/console.hpp>
#include <kernel/display.hpp>
#include <kernel/serial.hpp>
#include <kernel/wait.hpp>
#include <kernel/spinlock.hpp>
#include "../proc/user_internal.hpp"

namespace kernel::terminal::service {
namespace {
constexpr unsigned slots = 32, input_capacity = 4096;

struct Slot {
    tunix_terminal_message message{};
    bool used = false, fetched = false, complete = false;
};

constinit Slot requests[slots];
// Short broker lock -> role ledger lookup. Revocation releases the ledger lock
// before entering here. Never hold this lock across user copy, output or signals.
SpinLock lock;
thread::WaitQueue events, completions;
ipc::PollSource poll;
user::Process* owner = nullptr;
uint64_t next_id = 1;
unsigned pending = 0, cursor = 0, used_count = 0;
uint64_t incarnation = 0, access_epoch = 1;
uint8_t input_bytes[input_capacity];
unsigned input_head = 0, input_size = 0;
bool direct_kicked = false;
bool lost = false, ready = false, connected = false, tostop = false;

bool work(void*) {
    return !__atomic_load_n(&connected, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&pending, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&input_size, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&lost, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&direct_kicked, __ATOMIC_ACQUIRE);
}

bool completed(void* context) {
    return __atomic_load_n(&static_cast<Slot*>(context)->complete, __ATOMIC_ACQUIRE);
}

void disconnect_locked() {
    direct::disconnected();
    owner = nullptr;
    __atomic_store_n(&connected, false, __ATOMIC_RELEASE);
    __atomic_store_n(&ready, false, __ATOMIC_RELEASE);
    __atomic_store_n(&pending, 0u, __ATOMIC_RELEASE);
    input_head = 0;
    __atomic_store_n(&input_size, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&lost, false, __ATOMIC_RELEASE);
    for (auto& slot : requests) {
        if (!slot.used)
            continue;
        slot.message.result = -TU_EIO;
        __atomic_store_n(&slot.complete, true, __ATOMIC_RELEASE);
    }
}
}

bool online() {
    return __atomic_load_n(&connected, __ATOMIC_ACQUIRE);
}

bool stop_output() {
    return __atomic_load_n(&tostop, __ATOMIC_ACQUIRE);
}

bool readable() {
    return __atomic_load_n(&ready, __ATOMIC_ACQUIRE);
}

bool diagnostic() {
    auto* task = user::current_task();
    if (!task)
        return true;
    const auto role = user::active_service_role(*task->process);
    return role == service_image::Role::init || role == service_image::Role::terminal;
}

uint64_t authority_epoch() {
    return __atomic_load_n(&access_epoch, __ATOMIC_ACQUIRE);
}

void authority_changed() {
    __atomic_add_fetch(&access_epoch, uint64_t(1), __ATOMIC_ACQ_REL);
    completions.wake_all();
    poll.notify();
}

void discard_input() {
    LockedIrq guard(lock);
    input_head = 0;
    __atomic_store_n(&input_size, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&lost, false, __ATOMIC_RELEASE);
}

long wait_input(uint64_t epoch) {
    user::InterruptWait registration(completions);
    const auto predicate = [](void* pointer) {
        return !online() || readable() || authority_epoch() != *static_cast<uint64_t*>(pointer);
    };
    const auto result = completions.wait(predicate, &epoch, UINT64_MAX, true);
    if (result == thread::WaitResult::interrupted)
        return -TU_EINTR;
    return online() ? 0 : -TU_EIO;
}

ipc::PollSource* poll_source() {
    return &poll;
}

void output(const uint8_t* bytes, size_t size) {
    console::Record record;
    char text[TU_TERMINAL_TRANSFER + 1];
    unsigned used = 0;
    for (size_t i = 0; i < size; ++i) {
        if (!bytes[i] || used == TU_TERMINAL_TRANSFER) {
            text[used] = 0;

            if constexpr (TUNIX_DIAGNOSTIC_BOOT)
                display::write_terminal(text);
            serial::write_raw(text);
            used = 0;
        }
        if (bytes[i])
            text[used++] = char(bytes[i]);
    }
    text[used] = 0;

    // Normal EMIT is serial-only: terminal-srv publishes screen cells itself.
    // Diagnostic PID 1 has no terminal-srv, so its bootstrap output must also
    // reach GOP and the diagnostic replay ring (physical N100 has no UART).
    if constexpr (TUNIX_DIAGNOSTIC_BOOT)
        display::write_terminal(text);
    serial::write_raw(text);
}

void input(char byte) {
    {
        LockedIrq guard(lock);
        if (input_size == input_capacity) {
            __atomic_store_n(&lost, true, __ATOMIC_RELEASE);
        } else {
            input_bytes[(input_head + input_size) % input_capacity] = uint8_t(byte);
            __atomic_add_fetch(&input_size, 1u, __ATOMIC_RELEASE);
        }
    }
    events.wake_one();
}

void lost_input() {
    __atomic_store_n(&lost, true, __ATOMIC_RELEASE);
    events.wake_one();
}

user::Space* pin_owner(uint64_t& generation) {
    LockedIrq guard(lock);
    if (!connected || !owner)
        return nullptr;
    generation = incarnation;
    user::retain_space(*owner->space);
    return owner->space;
}

bool activate_direct(uint64_t generation, uint32_t* open) {
    LockedIrq guard(lock);
    if (!connected || incarnation != generation || !owner ||
        user::active_service_role(*owner) != service_image::Role::terminal)
        return false;
    __atomic_store_n(open, 1u, __ATOMIC_RELEASE);
    return true;
}

void kick_direct() {
    __atomic_store_n(&direct_kicked, true, __ATOMIC_RELEASE);
    events.wake_one();
}

long call(tunix_terminal_message& message, uint64_t expected_incarnation) {
    Slot* slot = nullptr;
    uint64_t admitted_incarnation = 0;
    const auto deadline = clock::now() + 5000000000ull;
    for (;;) {
        {
            LockedIrq guard(lock);
            if (!connected || !next_id ||
                (expected_incarnation && expected_incarnation != incarnation) ||
                (admitted_incarnation && admitted_incarnation != incarnation))
                return -TU_EIO;
            admitted_incarnation = incarnation;
            for (auto& candidate : requests)
                if (!candidate.used) {
                    slot = &candidate;
                    break;
                }
            if (slot) {
                slot->message = message;
                slot->message.id = next_id++;
                slot->used = true;
                __atomic_add_fetch(&used_count, 1u, __ATOMIC_RELEASE);
                __atomic_add_fetch(&pending, 1u, __ATOMIC_RELEASE);
                break;
            }
        }
        const auto available = [](void*) {
            return !online() || __atomic_load_n(&used_count, __ATOMIC_ACQUIRE) < slots;
        };
        if (completions.wait(available, nullptr, deadline) != thread::WaitResult::ready)
            return -TU_EAGAIN;
    }
    events.wake_one();
    // The slot owns every byte. A timed-out caller never leaves user pointers or
    // stack storage behind. Disconnect rejects late replies before any slot can
    // be reused by another incarnation.
    const auto result = completions.wait(completed, slot, deadline);
    long status;
    {
        LockedIrq guard(lock);
        if (slot->complete) {
            message = slot->message;
            status = message.result;
            *slot = {};
            __atomic_sub_fetch(&used_count, 1u, __ATOMIC_RELEASE);
        } else {
            *slot = {};
            __atomic_sub_fetch(&used_count, 1u, __ATOMIC_RELEASE);
            status = result == thread::WaitResult::timed_out ? -TU_EIO : -TU_EINTR;
            // An unresponsive owner cannot leave the terminal apparently ready.
            disconnect_locked();
        }
    }
    completions.wake_all();
    direct::wake();
    poll.notify();
    return status;
}

void retire(user::Process& process) {
    {
        LockedIrq guard(lock);
        if (owner != &process)
            return;
        disconnect_locked();
    }
    events.wake_all();
    completions.wake_all();
    direct::wake();
    poll.notify();
}

long control(uint64_t operation, uintptr_t buffer) {
    auto* task = user::current_task();
    if (!task)
        return -TU_EPERM;
    auto& process = *task->process;
    if (operation == TU_TERMINAL_STATUS)
        return buffer ? -TU_EINVAL : long(online());
    if (user::active_service_role(process) != service_image::Role::terminal)
        return -TU_EPERM;
    if (operation == TU_TERMINAL_BIND) {
        if (buffer)
            return -TU_EINVAL;
        LockedIrq guard(lock);
        if (user::active_service_role(process) != service_image::Role::terminal)
            return -TU_EPERM;
        if (owner || connected)
            return -TU_EBUSY;
        if (incarnation == UINT64_MAX)
            return -TU_EOVERFLOW;
        ++incarnation;
        owner = &process;
        __atomic_store_n(&connected, true, __ATOMIC_RELEASE);
        return 0;
    }
    const bool next = operation == TU_TERMINAL_NEXT || operation == TU_TERMINAL_NEXT_NOWAIT ||
                      operation == TU_TERMINAL_NEXT_TIMED;
    if (!next && operation != TU_TERMINAL_REPLY && operation != TU_TERMINAL_EMIT &&
        operation != TU_TERMINAL_CELLS && operation != TU_TERMINAL_SIGNAL)
        return -TU_EINVAL;
    tunix_terminal_message message{};
    if (!next &&
        !user::copy_from(*process.space, &message, buffer, sizeof(message)))
        return -TU_EFAULT;
    if (message.size > TU_TERMINAL_TRANSFER || message.readable > 1)
        return -TU_EINVAL;
    for (;;) {
        bool found = false;
        {
            LockedIrq guard(lock);
            if (owner != &process || !connected ||
                user::active_service_role(process) != service_image::Role::terminal)
                return -TU_EIO;
            if (operation == TU_TERMINAL_EMIT || operation == TU_TERMINAL_CELLS ||
                operation == TU_TERMINAL_SIGNAL) {
                found = true;
            } else if (operation == TU_TERMINAL_REPLY) {
                for (auto& slot : requests) {
                    if (!slot.used || !slot.fetched || slot.complete ||
                        slot.message.id != message.id)
                        continue;
                    slot.message = message;
                    __atomic_store_n(&slot.complete, true, __ATOMIC_RELEASE);
                    found = true;
                    break;
                }
                // ID zero acknowledges an input batch, not a client request.
                if (!message.id)
                    found = true;
                if (!found)
                    return -TU_EINVAL;
                __atomic_store_n(&ready, bool(message.readable), __ATOMIC_RELEASE);
                __atomic_store_n(&tostop, bool(message.settings.c_lflag & TU_TOSTOP),
                                 __ATOMIC_RELEASE);
            } else {
                for (unsigned n = 0; n < slots; ++n) {
                    auto& slot = requests[(cursor + n) % slots];
                    if (!slot.used || slot.fetched || slot.complete)
                        continue;
                    message = slot.message;
                    slot.fetched = true;
                    cursor = (cursor + n + 1) % slots;
                    __atomic_sub_fetch(&pending, 1u, __ATOMIC_RELEASE);
                    found = true;
                    break;
                }
                if (!found && lost) {
                    message.operation = TU_TERMINAL_LOST;
                    __atomic_store_n(&lost, false, __ATOMIC_RELEASE);
                    found = true;
                } else if (!found && direct_kicked) {
                    message.operation = TU_TERMINAL_DIRECT_POLL;
                    __atomic_store_n(&direct_kicked, false, __ATOMIC_RELEASE);
                    found = true;
                } else if (!found && input_size) {
                    message.operation = TU_TERMINAL_INPUT;
                    message.size = input_size < TU_TERMINAL_TRANSFER
                                       ? input_size
                                       : unsigned(TU_TERMINAL_TRANSFER);
                    for (unsigned i = 0; i < message.size; ++i)
                        message.data[i] = input_bytes[(input_head + i) % input_capacity];
                    input_head = (input_head + message.size) % input_capacity;
                    __atomic_sub_fetch(&input_size, message.size, __ATOMIC_RELEASE);
                    found = true;
                }
            }
        }
        if (found) {
            if (next) {
                // A failed worker copy cannot silently lose a fetched operation.
                if (!user::copy_to(*process.space, buffer, &message, sizeof(message))) {
                    retire(process);
                    return -TU_EFAULT;
                }
            } else if (operation == TU_TERMINAL_SIGNAL) {
                if (message.argument != TU_SIGINT && message.argument != TU_SIGQUIT &&
                    message.argument != TU_SIGTSTP)
                    return -TU_EINVAL;
                signal_foreground(int(message.argument));
            } else if (operation == TU_TERMINAL_CELLS) {
                if (message.size % 2 || message.argument > 2000 ||
                    message.size / 2 > 2000 - message.argument || message.token > 2000)
                    return -TU_EINVAL;
                uint16_t cells[TU_TERMINAL_TRANSFER / 2];
                __builtin_memcpy(cells, message.data, message.size);
                console::Record record;
                return display::update_cells(message.argument, cells, message.size / 2,
                                             message.token)
                           ? 0
                           : -TU_EAGAIN;
            } else if (operation == TU_TERMINAL_EMIT) {
                output(message.data, message.size);
            } else {
                completions.wake_all();
                poll.notify();
            }
            return 0;
        }
        if (operation == TU_TERMINAL_NEXT_NOWAIT)
            return -TU_EAGAIN;
        const auto deadline = operation == TU_TERMINAL_NEXT_TIMED ? clock::now() + 1000000 : UINT64_MAX;
        user::InterruptWait registration(events);
        const auto waited = events.wait(work, nullptr, deadline, true);
        if (waited == thread::WaitResult::interrupted)
            return -TU_EINTR;
        if (waited == thread::WaitResult::timed_out)
            return -TU_EAGAIN;
    }
}
}

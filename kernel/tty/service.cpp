// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/interactive_profile.hpp>
#include <kernel/debug.hpp>
#include <kernel/object_index.hpp>
#include <kernel/preempt.hpp>
#include <kernel/terminal_direct.hpp>
#include <kernel/terminal_service.hpp>
#include <kernel/terminal.hpp>
#include <kernel/usb/seat.hpp>
#include <kernel/pty.hpp>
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
constexpr unsigned lanes = TU_TERMINAL_PTY_LANES + 1;

// The caller's kernel frame owns the request and wire envelope through reply
// or retirement. The terminal service sees only a copied message.
struct Request {
    tunix_terminal_message& message;
    vfs::File* delegation{}; // Borrowed until call returns after retirement.
    ObjectNode index{};
    thread::WaitQueue completion{};
    Request *queue_next{}, *previous{}, *next{};
    uint64_t generation{};
    bool fetched{}, done{};
};

// Short broker lock -> role ledger lookup. Revocation releases the ledger lock
// before entering here. Never hold this lock across user copy, output or signals.
SpinLock lock;
ObjectIndex requests;
Request* active_requests = nullptr;
Request *first_pending[lanes]{}, *last_pending[lanes]{};
thread::WaitQueue events[lanes], completions;
ipc::PollSource polls[TU_TERMINAL_VT_COUNT];

void notify_all() {
    for (auto& poll : polls)
        poll.notify();
}

user::Process* owner = nullptr;
uint64_t next_id = 1;
bool pending[lanes]{};
uint64_t incarnation = 0;
// The published epoch is the count of transitions plus the initial epoch.
uint64_t access_epochs[TU_TERMINAL_VT_COUNT]{};
unsigned active_vt = 0;
uint64_t selection_generation = 1;
static_assert(TU_TERMINAL_VT_COUNT <= 63); // Syscall returns a nonnegative long on success.
uint64_t visited_vts = 1;
bool direct_kicked[lanes]{};
bool lost = false, connected = false;
bool ready[TU_TERMINAL_VT_COUNT]{}, tostop[TU_TERMINAL_VT_COUNT]{};

bool work(void* pointer) {
    const auto lane = unsigned(reinterpret_cast<uintptr_t>(pointer));
    return !__atomic_load_n(&connected, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&pending[lane], __ATOMIC_ACQUIRE) ||
           (!lane && __atomic_load_n(&lost, __ATOMIC_ACQUIRE)) ||
           __atomic_load_n(&direct_kicked[lane], __ATOMIC_ACQUIRE);
}

bool completed(void* context) {
    return __atomic_load_n(&static_cast<Request*>(context)->done, __ATOMIC_ACQUIRE);
}

void enqueue(Request& request, unsigned lane) {
    if (!requests.insert(request.index, request.message.id, &request))
        debug::panic("terminal", "duplicate copied request identity");
    request.next = active_requests;
    if (active_requests)
        active_requests->previous = &request;
    active_requests = &request;
    if (last_pending[lane])
        last_pending[lane]->queue_next = &request;
    else
        first_pending[lane] = &request;
    last_pending[lane] = &request;
    __atomic_store_n(&pending[lane], true, __ATOMIC_RELEASE);
}

void finish(Request& request) {
    // The caller reacquires the broker lock before freeing its kernel frame.
    if (!requests.remove(request.index))
        debug::panic("terminal", "lost copied request identity");
    __atomic_store_n(&request.done, true, __ATOMIC_RELEASE);
    request.completion.wake_one();
}

Request* disconnect_locked() {
    direct::disconnected();
    owner = nullptr;
    __atomic_store_n(&connected, false, __ATOMIC_RELEASE);
    for (auto& value : ready)
        __atomic_store_n(&value, false, __ATOMIC_RELEASE);
    for (unsigned lane = 0; lane < lanes; ++lane) {
        first_pending[lane] = last_pending[lane] = nullptr;
        __atomic_store_n(&pending[lane], false, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&lost, false, __ATOMIC_RELEASE);
    auto* retired = active_requests;
    active_requests = nullptr;
    return retired;
}

void retire_requests(Request* retired, uint64_t generation) {
    // Detached requests can never receive another userspace reply. Retire
    // individually so a large burst does not hold interrupts off for the list.
    while (auto* request = retired) {
        retired = request->next;
        LockedIrq guard(lock);
        request->message.result = -TU_EIO;
        finish(*request);
    }
    pty::provider_lost(generation);
    for (auto& event : events)
        event.wake_all();
    completions.wake_all();
    direct::wake();
    notify_all();
}

}

bool online() {
    return __atomic_load_n(&connected, __ATOMIC_ACQUIRE);
}

bool stop_output(unsigned vt) {
    return __atomic_load_n(&tostop[vt], __ATOMIC_ACQUIRE);
}

bool readable(unsigned vt) {
    return __atomic_load_n(&ready[vt], __ATOMIC_ACQUIRE);
}

bool diagnostic() {
    auto* task = user::current_task();
    if (!task)
        return true;
    const auto role = user::active_service_role(*task->process);
    return role == service_image::Role::init || role == service_image::Role::terminal;
}

uint64_t authority_epoch(unsigned vt) {
    return __atomic_load_n(&access_epochs[vt], __ATOMIC_ACQUIRE) + 1;
}

void authority_changed(unsigned vt) {
    __atomic_add_fetch(&access_epochs[vt], uint64_t(1), __ATOMIC_ACQ_REL);
    completions.wake_all();
    polls[vt].notify();
}

bool selected(unsigned vt, uint64_t& generation) {
    LockedIrq guard(lock);
    generation = selection_generation;
    return connected && active_vt == vt;
}

void discard_input_loss(unsigned vt) {
    LockedIrq guard(lock);
    if (vt != active_vt)
        return;
    __atomic_store_n(&lost, false, __ATOMIC_RELEASE);
}

long wait_input(uint64_t epoch, unsigned vt) {
    struct Wait {
        uint64_t epoch;
        unsigned vt;
    } context{epoch, vt};

    user::InterruptWait registration(completions);
    const auto predicate = [](void* pointer) {
        const auto& wait = *static_cast<Wait*>(pointer);
        return !online() || readable(wait.vt) || authority_epoch(wait.vt) != wait.epoch;
    };
    const auto result = completions.wait(predicate, &context, UINT64_MAX, true);
    if (result == thread::WaitResult::interrupted)
        return -TU_EINTR;
    return online() ? 0 : -TU_EIO;
}

ipc::PollSource* poll_source(unsigned vt) {
    return &polls[vt];
}

void output(const uint8_t* bytes, size_t size) {
    console::Record record;
    char text[TU_TERMINAL_TRANSFER + 1];
    unsigned used = 0;
    for (size_t i = 0; i < size; ++i) {
        if (!bytes[i] || used == TU_TERMINAL_TRANSFER) {
            text[used] = 0;

            if constexpr (TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY)
                display::write_terminal(text);
            serial::write_raw(text);
            used = 0;
        }
        if (bytes[i])
            text[used++] = char(bytes[i]);
    }
    text[used] = 0;

    // Normal EMIT is serial-only: terminal-srv publishes screen cells itself.
    // Diagnostic and survey PID 1 run without terminal-srv. Mirror their
    // bootstrap console to the display even when COM1 is unavailable.
    if constexpr (TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY)
        display::write_terminal(text);
    serial::write_raw(text);
}

void lost_input() {
    __atomic_store_n(&lost, true, __ATOMIC_RELEASE);
    events[0].wake_one();
}

user::Space* pin_owner(uint64_t& generation) {
    LockedIrq guard(lock);
    if (!connected || !owner)
        return nullptr;
    generation = incarnation;
    user::retain_space(*owner->space);
    return owner->space;
}

bool active_incarnation(uint64_t generation) {
    LockedIrq guard(lock);
    return connected && incarnation == generation && owner &&
           user::active_service_role(*owner) == service_image::Role::terminal;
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
    for (unsigned i = 0; i <= TU_TERMINAL_PTY_LANES; ++i) {
        __atomic_store_n(&direct_kicked[i], true, __ATOMIC_RELEASE);
        events[i].wake_one();
    }
}

void kick_direct_for(uint64_t terminal) {
    const auto lane =
        !tunix_terminal_is_vt(terminal) ? 1 + unsigned((terminal - 2) % TU_TERMINAL_PTY_LANES) : 0;
    __atomic_store_n(&direct_kicked[lane], true, __ATOMIC_RELEASE);
    events[lane].wake_one();
}

static long call_with_file(tunix_terminal_message& message, uint64_t expected_incarnation,
                           vfs::File* delegation) {
    if (!preempt::can_block())
        return -TU_EINVAL;
    const auto lane = !tunix_terminal_is_vt(message.terminal)
                          ? 1 + unsigned((message.terminal - 2) % TU_TERMINAL_PTY_LANES)
                          : 0;
    Request request{message, delegation};
    {
        LockedIrq guard(lock);
        if (!connected || !next_id || (expected_incarnation && expected_incarnation != incarnation))
            return -TU_EIO;
        request.generation = incarnation;
        message.lane = lane;
        message.id = next_id++;
        enqueue(request, lane);
    }
    events[lane].wake_one();
    request.completion.wait(completed, &request, clock::now() + 5000000000ull);
    Request* retired = nullptr;
    {
        LockedIrq guard(lock);
        if (request.done)
            return message.result;
        if (connected && incarnation == request.generation)
            retired = disconnect_locked();
    }
    if (retired)
        retire_requests(retired, request.generation);

    // Another thread may already own retirement. The borrowed frame cannot
    // disappear until the last kernel reference has been withdrawn.
    request.completion.wait(completed, &request, UINT64_MAX);
    LockedIrq guard(lock);
    if (!request.done)
        debug::panic("terminal", "copied request escaped retirement");
    return message.result;
}

long call(tunix_terminal_message& message, uint64_t expected_incarnation) {
    return call_with_file(message, expected_incarnation, nullptr);
}

long rebind_display(int scope) {
    if (usb::seat::protected_login())
        return -TU_EACCES;
    user::Process* recipient;
    uint64_t generation;
    {
        LockedIrq guard(lock);
        if (!connected || !owner)
            return -TU_ENOTCONN;
        recipient = owner;
        user::retain(*recipient);
        generation = incarnation;
    }
    recipient->image_lock.lock();
    vfs::File* file = nullptr;
    auto error = ipc::create_gpu_delegation(*recipient, scope, file);
    recipient->image_lock.unlock();
    user::put(*recipient);
    if (!error) {
        tunix_terminal_message message{};
        message.operation = TU_TERMINAL_NEW_DISPLAY;
        error = call_with_file(message, generation, file);
    }
    vfs::put(file);
    return error;
}

long park_display() {
    tunix_terminal_message message{};
    message.operation = TU_TERMINAL_PARK_DISPLAY;
    return call(message);
}

void retire(user::Process& process) {
    uint64_t generation;
    Request* retired;
    {
        LockedIrq guard(lock);
        if (owner != &process)
            return;
        generation = incarnation;
        retired = disconnect_locked();
    }
    retire_requests(retired, generation);
}

long control(uint64_t operation, uintptr_t buffer) {
    auto* task = user::current_task();
    if (!task)
        return -TU_EPERM;
    auto& process = *task->process;
    if (operation == TU_TERMINAL_STATUS)
        return buffer ? -TU_EINVAL : long(online() && pty::provider_ready());
    if (operation == TU_TERMINAL_VT_VISITED) {
        if (buffer || user::active_service_role(process) != service_image::Role::init)
            return -TU_EPERM;
        return __atomic_load_n(&visited_vts, __ATOMIC_ACQUIRE);
    }
    if (user::active_service_role(process) != service_image::Role::terminal)
        return -TU_EPERM;
    if (operation == TU_TERMINAL_GEOMETRY) {
        {
            LockedIrq guard(lock);
            if (owner != &process || !connected)
                return -TU_EIO;
        }
        tunix_terminal_message geometry{};
        geometry.argument = display::width();
        geometry.size = display::height();
        return user::copy_to(*process.space, buffer, &geometry, sizeof(geometry)) ? 0 : -TU_EFAULT;
    }
    if (operation == TU_TERMINAL_VT_SELECT) {
        tunix_terminal_message selection{};
        if (!user::copy_from(*process.space, &selection, buffer, sizeof(selection)))
            return -TU_EFAULT;
        if (selection.argument >= TU_TERMINAL_VT_COUNT)
            return -TU_EINVAL;
        {
            LockedIrq guard(lock);
            if (owner != &process || !connected)
                return -TU_EIO;
            if (active_vt != selection.argument) {
                if (selection_generation == UINT64_MAX)
                    return -TU_EOVERFLOW;
                ++selection_generation;
                active_vt = selection.argument;
            }
            __atomic_fetch_or(&visited_vts, UINT64_C(1) << active_vt, __ATOMIC_RELEASE);
        }
        usb::seat::revalidate_login();
        return 0;
    }
    if (operation == TU_TERMINAL_PTY_REGISTER)
        return buffer ? -TU_EINVAL : pty::register_provider(process);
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
    const bool vt_block = operation == TU_TERMINAL_VT_BLOCK;
    const bool next = vt_block || operation == TU_TERMINAL_NEXT ||
                      operation == TU_TERMINAL_NEXT_NOWAIT || operation == TU_TERMINAL_NEXT_TIMED ||
                      operation == TU_TERMINAL_PTY_NEXT || operation == TU_TERMINAL_PTY_NOWAIT ||
                      operation == TU_TERMINAL_PTY_BLOCK;
    if (!next && operation != TU_TERMINAL_REPLY && operation != TU_TERMINAL_EMIT &&
        operation != TU_TERMINAL_CELLS && operation != TU_TERMINAL_SIGNAL)
        return -TU_EINVAL;
    tunix_terminal_message message{};
    const bool pty_next = operation == TU_TERMINAL_PTY_NEXT ||
                          operation == TU_TERMINAL_PTY_NOWAIT || operation == TU_TERMINAL_PTY_BLOCK;
    if ((!next || pty_next || vt_block) &&
        !user::copy_from(*process.space, &message, buffer, sizeof(message)))
        return -TU_EFAULT;
    const unsigned lane = pty_next ? message.argument : 0;
    const auto park_until = (operation == TU_TERMINAL_PTY_BLOCK || vt_block) && message.token
                                ? message.token
                                : UINT64_MAX;
    if (lane > TU_TERMINAL_PTY_LANES || (pty_next && !lane))
        return -TU_EINVAL;
    if (message.size > TU_TERMINAL_TRANSFER || message.readable > 0x55)
        return -TU_EINVAL;
    if (vt_block)
        message = {}; // Only the deadline is input. Construct synthetic events from clean fields.
    if (operation == TU_TERMINAL_REPLY && !tunix_terminal_is_vt(message.terminal)) {
        {
            LockedIrq guard(lock);
            if (owner != &process || !connected)
                return -TU_EIO;
        }
        // Readiness precedes completion publication, including direct replies.
        pty::publish(message);
    }
    for (;;) {
        bool found = false;
        vfs::File* delivery = nullptr;
        {
            LockedIrq guard(lock);
            if (owner != &process || !connected ||
                user::active_service_role(process) != service_image::Role::terminal)
                return -TU_EIO;
            if (operation == TU_TERMINAL_EMIT || operation == TU_TERMINAL_CELLS ||
                operation == TU_TERMINAL_SIGNAL) {
                found = true;
            } else if (operation == TU_TERMINAL_REPLY) {
                if (auto* node = requests.find(message.id)) {
                    auto& request = *static_cast<Request*>(node->object);
                    if (request.generation == incarnation && request.fetched &&
                        request.message.terminal == message.terminal &&
                        request.message.peer == message.peer) {
                        if (request.previous)
                            request.previous->next = request.next;
                        else
                            active_requests = request.next;
                        if (request.next)
                            request.next->previous = request.previous;
                        request.message = message;
                        finish(request);
                        found = true;
                    }
                }
                // ID zero acknowledges an input batch, not a client request.
                if (!message.id)
                    found = true;
                if (!found)
                    return -TU_EINVAL;
                if (tunix_terminal_is_vt(message.terminal) && !message.lane) {
                    const auto vt = tunix_terminal_vt_index(message.terminal);
                    __atomic_store_n(&ready[vt], bool(message.readable), __ATOMIC_RELEASE);
                    __atomic_store_n(&tostop[vt], bool(message.settings.c_lflag & TU_TOSTOP),
                                     __ATOMIC_RELEASE);
                }
            } else {
                if (auto* request = first_pending[lane]) {
                    message = request->message;
                    request->fetched = true;
                    delivery = request->delegation;
                    if (delivery)
                        __atomic_add_fetch(&delivery->references, 1u, __ATOMIC_RELAXED);
                    first_pending[lane] = request->queue_next;
                    if (!first_pending[lane]) {
                        last_pending[lane] = nullptr;
                        __atomic_store_n(&pending[lane], false, __ATOMIC_RELEASE);
                    }
                    found = true;
                }
                if (!found && !lane && lost) {
                    message.terminal = tunix_terminal_vt_wire(active_vt);
                    message.operation = TU_TERMINAL_LOST;
                    __atomic_store_n(&lost, false, __ATOMIC_RELEASE);
                    found = true;
                } else if (!found && __atomic_load_n(&direct_kicked[lane], __ATOMIC_ACQUIRE)) {
                    // A kick requests a full rescan. Publications coalesce until
                    // the owner consumes it and rearms after scanning the ring.
                    message.operation = TU_TERMINAL_DIRECT_POLL;
                    message.lane = lane;
                    __atomic_store_n(&direct_kicked[lane], false, __ATOMIC_RELEASE);
                    found = true;
                }
            }
        }
        if (found) {
            if (next) {
                // A failed worker copy cannot silently lose a fetched operation.
                bool copied;
                if (delivery) {
                    struct Output {
                        user::Space& space;
                        uintptr_t address;
                        tunix_terminal_message& message;
                    };

                    Output destination{*process.space, buffer, message};
                    const vfs::Descriptor entry{delivery, TU_RIGHT_LOOKUP | TU_RIGHT_STAT, true};
                    const auto installed = vfs::install_received(
                        *process.files, &entry, 1, true,
                        [](void* context, const int* slots, unsigned count) {
                            auto& out = *static_cast<Output*>(context);
                            if (count != 1)
                                return false;
                            out.message.argument = slots[0];
                            return user::copy_to(out.space, out.address, &out.message,
                                                 sizeof(out.message));
                        },
                        &destination);
                    copied = installed == 1;
                    if (!copied && installed != -TU_EFAULT) {
                        // Descriptor pressure rejects this reconnect only.
                        message.argument = UINT32_MAX;
                        message.result = installed < 0 ? installed : -TU_EMFILE;
                        copied = user::copy_to(*process.space, buffer, &message, sizeof(message));
                    }
                    vfs::put(delivery);
                } else
                    copied = user::copy_to(*process.space, buffer, &message, sizeof(message));
                if (!copied) {
                    retire(process);
                    return -TU_EFAULT;
                }
            } else if (operation == TU_TERMINAL_SIGNAL) {
                if (message.argument != TU_SIGINT && message.argument != TU_SIGQUIT &&
                    message.argument != TU_SIGTSTP &&
                    !(message.argument == TU_SIGWINCH && tunix_terminal_is_vt(message.terminal)))
                    return -TU_EINVAL;
                if (!tunix_terminal_is_vt(message.terminal))
                    pty::signal(message.terminal, int(message.argument));
                else
                    signal_foreground(int(message.argument),
                                      tunix_terminal_vt_index(message.terminal));
            } else if (operation == TU_TERMINAL_CELLS) {
                const unsigned total = display::width() * display::height();
                const unsigned count = message.size / sizeof(tunix_terminal_cell);
                if (message.size % sizeof(tunix_terminal_cell) || message.argument > total ||
                    count > total - message.argument || message.token > total ||
                    message.readable > TU_CURSOR_BAR)
                    return -TU_EINVAL;
                tunix_terminal_cell cells[TU_TERMINAL_TRANSFER / sizeof(tunix_terminal_cell)];
                __builtin_memcpy(cells, message.data, message.size);
                console::Record record;
                return display::update_cells(message.argument, cells, count, message.token,
                                             message.readable)
                           ? 0
                           : -TU_EAGAIN;
            } else if (operation == TU_TERMINAL_EMIT) {
                output(message.data, message.size);
#if TUNIX_SCHED_WAKE_PROFILE
                thread::interactive::event(message.id, thread::interactive::output);
#endif
            } else {
                completions.wake_all();
                if (message.id)
                    direct::wake();
                if (!message.lane && tunix_terminal_is_vt(message.terminal))
                    polls[tunix_terminal_vt_index(message.terminal)].notify();
            }
            return 0;
        }
        if (operation == TU_TERMINAL_NEXT_NOWAIT || operation == TU_TERMINAL_PTY_NOWAIT)
            return -TU_EAGAIN;
        const auto deadline =
            (operation == TU_TERMINAL_NEXT_TIMED || operation == TU_TERMINAL_PTY_NEXT)
                ? clock::now() + 1000000
                : park_until;
        user::InterruptWait registration(events[lane]);
        const auto waited =
            events[lane].wait(work, reinterpret_cast<void*>(uintptr_t(lane)), deadline, true);
        if (waited == thread::WaitResult::interrupted)
            return -TU_EINTR;
        if (waited == thread::WaitResult::timed_out)
            return -TU_EAGAIN;
    }
}
}

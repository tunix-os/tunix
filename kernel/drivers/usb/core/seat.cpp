#include <kernel/vfs.hpp>
#include <kernel/ipc.hpp>
#include <kernel/usb/runtime.hpp>
#include <kernel/usb/seat.hpp>
#include <kernel/user_memory.hpp>
#include <tunix/seat.h>
#include "../../../proc/user_internal.hpp"

namespace kernel::usb::seat {
namespace {
enum class Route { text, paused, prepared, active };

struct Seat {
    Route route = Route::text;
    uint64_t generation = 1;
    uint64_t controller = 0, consumer = 0, input = 0;
    int32_t supervisor = 0;
    vfs::File* read = nullptr;
    vfs::File* write = nullptr;
    uint64_t discard_through = 0;
    uint64_t display_grant = 0;
};
constinit Seat seat;
constinit thread::Mutex gate;
uint64_t published_generation = 1;
uint64_t published_controller, published_consumer, published_input;
uint64_t published_grant;

struct Guard {
    const bool owns = gate.lock();
    ~Guard() { if (owns) gate.unlock(); }
};

void publish() {
    seat.discard_through = runtime::last_event_sequence();
    __atomic_store_n(&published_controller, seat.controller, __ATOMIC_RELEASE);
    __atomic_store_n(&published_consumer, seat.consumer, __ATOMIC_RELEASE);
    __atomic_store_n(&published_input, seat.input, __ATOMIC_RELEASE);
    __atomic_store_n(&published_generation, seat.generation, __ATOMIC_RELEASE);
    runtime::notify_change();
}

// Revoke both ends explicitly even if fork or descriptor duplication kept
// references. A subsequent reader always receives a distinct transport.
void reset(Route next) {
    __atomic_store_n(&published_grant, uint64_t(0), __ATOMIC_RELEASE);
    if (seat.read) {
        ipc::revoke_private_transport(*seat.read);
        ipc::revoke_private_transport(*seat.write);
        vfs::put(seat.read);
        vfs::put(seat.write);
    }
    const auto controller = seat.controller;
    const auto supervisor = seat.supervisor;
    const auto generation = seat.generation + (seat.generation != UINT64_MAX);
    seat = {next, generation, controller, 0, 0, supervisor};
    publish();
}

bool controlled_by(const user::Process& controller) {
    return !seat.controller || seat.controller == controller.incarnation;
}
}

long prepare(user::Process& controller, user::Process& compositor) {
    Guard guard;
    if (!guard.owns)
        return -TU_EINTR;
    if (!controlled_by(controller) || seat.route == Route::prepared || seat.route == Route::active)
        return -TU_EBUSY;
    if (seat.generation >= UINT64_MAX - 2)
        return -TU_EOVERFLOW;
    vfs::File* endpoints[2];
    const auto error = ipc::create_transport(TU_O_NONBLOCK | TU_O_CLOEXEC,
                                              ipc::TransportKind::packet, endpoints);
    if (error)
        return error;
    for (auto* endpoint : endpoints)
        ipc::bind_service_transport(*endpoint);
    ipc::bind_display_transport(*endpoints[0], compositor, 0);
    const long descriptor = vfs::install_reference(*compositor.files, *endpoints[0], true,
                                                   TU_RIGHT_READ | TU_RIGHT_POLL | TU_RIGHT_STAT);
    if (descriptor < 0) {
        vfs::put(endpoints[0]);
        vfs::put(endpoints[1]);
        return descriptor;
    }
    seat.route = Route::prepared;
    seat.controller = controller.incarnation;
    seat.supervisor = controller.pid;
    seat.consumer = compositor.incarnation;
    seat.read = endpoints[0];
    seat.write = endpoints[1];
    ++seat.generation;
    seat.display_grant = seat.generation;
    __atomic_store_n(&published_grant, seat.display_grant, __ATOMIC_RELEASE);
    publish();
    return descriptor;
}

long activate(user::Process& controller, user::Process& compositor) {
    Guard guard;
    if (!guard.owns)
        return -TU_EINTR;
    if (seat.route != Route::prepared || seat.controller != controller.incarnation ||
        seat.consumer != compositor.incarnation)
        return -TU_ESTALE;
    seat.route = Route::active;
    ++seat.generation;
    publish();
    return 0;
}

long set_idle(user::Process& controller, bool text) {
    Guard guard;
    if (!guard.owns)
        return -TU_EINTR;
    if (!controlled_by(controller))
        return -TU_EPERM;
    const auto next = text ? Route::text : Route::paused;
    if (seat.route != next) {
        if (seat.generation == UINT64_MAX)
            return -TU_EOVERFLOW;
        seat.controller = controller.incarnation;
        seat.supervisor = controller.pid;
        reset(next);
    }
    return 0;
}

uint64_t display_grant(const user::Process& controller, const user::Process& compositor) {
    Guard guard;
    if (!guard.owns || seat.controller != controller.incarnation || seat.consumer != compositor.incarnation)
        return 0;
    return seat.display_grant;
}

bool current_display_grant(uint64_t generation) {
    return generation == __atomic_load_n(&published_grant, __ATOMIC_ACQUIRE);
}

long request_switch() {
    int32_t supervisor;
    uint64_t incarnation;
    {
        Guard guard;
        if (!guard.owns)
            return -TU_EINTR;
        if (seat.route != Route::active && seat.route != Route::text)
            return -TU_EAGAIN;
        supervisor = seat.supervisor;
        incarnation = seat.controller;
    }
    if (!supervisor)
        return -TU_ENODEV;
    auto* policy = user::lookup(supervisor);
    if (!policy)
        return -TU_ESRCH;
    const bool valid = policy->incarnation == incarnation &&
                       user::active_service_role(*policy) == service_image::Role::display_policy;
    if (valid)
        user::post_signal(*policy, TU_SIGUSR1, {TU_SIGUSR1, 0, 0, 0, {0}});
    user::put(*policy);
    return valid ? 0 : -TU_EPERM;
}

long take(user::Process& input, uintptr_t request) {
    tunix_graphical_seat observation;
    if (!user::copy_from(*input.space, &observation, request, sizeof(observation)))
        return -TU_EFAULT;
    if (observation.reserved)
        return -TU_EINVAL;
    // Snapshot the report sequence before the seat generation. A concurrent
    // handoff either appears here or changes the sequence before WAIT sleeps.
    observation.input_sequence = runtime::sequence();
    if (observation.generation == __atomic_load_n(&published_generation, __ATOMIC_ACQUIRE)) {
        observation.fd = TU_SEAT_RETAIN;
        return user::copy_to(*input.space, request, &observation, sizeof(observation)) ? 0 : -TU_EFAULT;
    }
    Guard guard;
    if (!guard.owns)
        return -TU_EINTR;
    observation.generation = seat.generation;
    observation.discard_through = seat.discard_through;
    observation.fd = seat.route == Route::text ? TU_SEAT_TERMINAL : TU_SEAT_BLOCKED;
    if (seat.route != Route::active)
        return user::copy_to(*input.space, request, &observation, sizeof(observation)) ? 0 : -TU_EFAULT;
    if (seat.input)
        return -TU_EBUSY;

    // Publish the descriptor and the observation together. A failed copy
    // cannot consume the sender, which remains claimable by the input role.
    struct Install {
        user::Process& process;
        uintptr_t request;
        tunix_graphical_seat& observation;
        vfs::File& writer;
    } install{input, request, observation, *seat.write};
    const vfs::Descriptor sender{seat.write, TU_RIGHT_WRITE | TU_RIGHT_POLL};
    const auto error = vfs::install_received(*input.files, &sender, 1, true,
        [](void* opaque, const int* descriptors, unsigned count) {
            auto& state = *static_cast<Install*>(opaque);
            if (count != 1)
                return false;
            state.observation.fd = descriptors[0];
            if (!user::copy_to(*state.process.space, state.request, &state.observation,
                               sizeof(state.observation)))
                return false;
            // Bind before publishing the slot so forked or exec'd images
            // cannot inject events through a retained descriptor.
            ipc::bind_display_transport(state.writer, state.process, 0);
            return true;
        }, &install);
    if (error < 0)
        return error;
    seat.input = input.incarnation;
    __atomic_store_n(&published_input, seat.input, __ATOMIC_RELEASE);
    return 0;
}

void retire(user::Process& process) {
    const auto identity = process.incarnation;
    if (identity != __atomic_load_n(&published_controller, __ATOMIC_ACQUIRE) &&
        identity != __atomic_load_n(&published_consumer, __ATOMIC_ACQUIRE) &&
        identity != __atomic_load_n(&published_input, __ATOMIC_ACQUIRE))
        return;
    Guard guard;
    if (!guard.owns)
        return;
    if (seat.controller == process.incarnation || seat.consumer == process.incarnation ||
        seat.input == process.incarnation) {
        // The policy supervisor can only resume input after replacing the old
        // scanout. Death alone cannot accidentally route keys to a hidden VT.
        if (seat.controller == process.incarnation) {
            seat.controller = 0;
            seat.supervisor = 0;
        }
        reset(seat.route == Route::text ? Route::text : Route::paused);
    }
}
}

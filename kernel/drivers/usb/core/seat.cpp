#include <kernel/vfs.hpp>
#include <kernel/ipc.hpp>
#include <kernel/terminal_service.hpp>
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
int32_t published_session;
uint64_t watched_controller;
bool watching_boot_vt;
uint64_t boot_vt_epoch;

struct LoginWatch {
    vfs::File* channel = nullptr;
    uint64_t consumer = 0;
    user::SeatEpoch epoch{};
};
LoginWatch login;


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
    __atomic_store_n(&watching_boot_vt, false, __ATOMIC_RELEASE);
    seat = {next, generation, controller, 0, 0, supervisor};
    publish();
}

bool controlled_by(const user::Process& controller) {
    return !seat.controller || seat.controller == controller.incarnation;
}
}

long prepare(user::Process& controller, user::Process& compositor, bool session_bound, bool prelogin) {
    Guard guard;
    if (!guard.owns)
        return -TU_EINTR;
    if (!controlled_by(controller) || seat.route == Route::prepared || seat.route == Route::active)
        return -TU_EBUSY;
    if (seat.generation >= UINT64_MAX - 2)
        return -TU_EOVERFLOW;
    if (session_bound && (!login.channel || login.consumer != compositor.incarnation ||
                          watched_controller != controller.incarnation))
        return -TU_ESTALE;
    if (prelogin && !terminal::service::selected(0, boot_vt_epoch))
        return -TU_EPERM;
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
    __atomic_store_n(&watching_boot_vt, prelogin, __ATOMIC_RELEASE);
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

// The accepted lane remains pinned independently of inherited socket FDs.
// Kernel shutdown wakes both policy and compositor, also while suspended.
static vfs::File* detach_login_locked() {
    auto* channel = login.channel;
    login = {};
    __atomic_store_n(&published_session, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&watched_controller, uint64_t(0), __ATOMIC_RELEASE);
    return channel;
}

struct RetiredLogin {
    vfs::File* channel = nullptr;
    ~RetiredLogin() {
        if (channel) {
            ipc::shutdown_socket(*channel, 2, true);
            vfs::put(channel);
        }
    }
};

long watch_login(user::Process& controller, user::Process& compositor, vfs::File& channel) {
    Guard guard;
    if (!guard.owns)
        return -TU_EINTR;
    if (login.channel)
        return -TU_EBUSY;
    // Publish interest before sampling authority. Concurrent edits either
    // precede the snapshot or revalidate after this gate is released.
    __atomic_store_n(&published_session, compositor.pid, __ATOMIC_RELEASE);
    __atomic_store_n(&watched_controller, controller.incarnation, __ATOMIC_RELEASE);
    user::SeatEpoch epoch;
    if (__atomic_load_n(&compositor.dying, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&controller.dying, __ATOMIC_ACQUIRE) ||
        !user::seat_login_generation(compositor, epoch) || epoch != compositor.seat_offer->terminal_generation) {
        __atomic_store_n(&published_session, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&watched_controller, uint64_t(0), __ATOMIC_RELEASE);
        return -TU_ESTALE;
    }
    __atomic_add_fetch(&channel.references, 1u, __ATOMIC_RELAXED);
    login = {&channel, compositor.incarnation, epoch};
    return 0;
}

void end_login(user::Process& controller, vfs::File& channel) {
    RetiredLogin retired;
    Guard guard;
    if (guard.owns && login.channel == &channel && watched_controller == controller.incarnation)
        retired.channel = detach_login_locked();
}

void revalidate_login(int32_t changed_process) {
    if (!changed_process && __atomic_load_n(&watching_boot_vt, __ATOMIC_ACQUIRE)) {
        bool withdrawn = false;
        {
            Guard guard;
            uint64_t epoch;
            if (guard.owns && watching_boot_vt &&
                (!terminal::service::selected(0, epoch) || epoch != boot_vt_epoch)) {
                reset(Route::paused);
                withdrawn = true;
            }
        }
        if (withdrawn)
            ipc::withdraw_stale_scanouts();
    }
    const auto watching = __atomic_load_n(&published_session, __ATOMIC_ACQUIRE);
    if (!watching || (changed_process && watching != changed_process))
        return;
    RetiredLogin retired;
    {
        Guard guard;
        if (!guard.owns || !login.channel)
            return;
        auto* process = user::lookup(published_session);
        user::SeatEpoch epoch;
        const bool valid = process && process->incarnation == login.consumer &&
            user::seat_login_generation(*process, epoch) && epoch == login.epoch;
        if (process)
            user::put(*process);
        if (valid)
            return;
        if (seat.route != Route::text)
            reset(Route::paused);
        retired.channel = detach_login_locked();
    }
    ipc::withdraw_stale_scanouts();
}

long activate(user::Process& controller, user::Process& compositor) {
    Guard guard;
    if (!guard.owns)
        return -TU_EINTR;
    if (seat.route != Route::prepared || seat.controller != controller.incarnation ||
        seat.consumer != compositor.incarnation)
        return -TU_ESTALE;
    uint64_t epoch;
    if (watching_boot_vt && (!terminal::service::selected(0, epoch) || epoch != boot_vt_epoch))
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
        // Init can restore the console after a policy crash without taking
        // ownership away from the next signed display policy.
        const bool recovery = text && user::active_service_role(controller) == service_image::Role::init;
        seat.controller = recovery ? 0 : controller.incarnation;
        seat.supervisor = recovery ? 0 : controller.pid;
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
        identity != __atomic_load_n(&published_input, __ATOMIC_ACQUIRE) &&
        identity != __atomic_load_n(&watched_controller, __ATOMIC_ACQUIRE) &&
        process.pid != __atomic_load_n(&published_session, __ATOMIC_ACQUIRE))
        return;
    RetiredLogin retired;
    Guard guard;
    if (!guard.owns)
        return;
    if (login.channel && (login.consumer == identity || watched_controller == identity ||
                          seat.input == identity))
        retired.channel = detach_login_locked();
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

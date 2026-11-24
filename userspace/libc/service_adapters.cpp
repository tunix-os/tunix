#include "service_dispatch.hpp"
#include "thread_internal.hpp"
#include <tunix.h>
#include <tunix/service_adapter.h>
#include <dlfcn.h>

extern "C" bool __tunix_loader_adapter_caller();
extern "C" void* __tunix_loader_pin(void*, const uintptr_t*, size_t);

namespace {
static_assert(unsigned(tunix::dispatch::State::not_submitted) == TU_ADAPTER_NOT_SUBMITTED &&
              unsigned(tunix::dispatch::State::rejected_without_effects) == TU_ADAPTER_REJECTED &&
              unsigned(tunix::dispatch::State::completed) == TU_ADAPTER_COMPLETED &&
              unsigned(tunix::dispatch::State::unknown) == TU_ADAPTER_UNKNOWN);
constexpr uint64_t active = uint64_t(1) << 31, count_mask = active - 1;
constexpr unsigned capacity = 16;
struct Slot {
    // Generation and count share a single CAS admission word. Reuse cannot let
    // a delayed reader increment the count for a replacement callback table.
    uint64_t admission = 0;
    pid_t owner = 0;
    bool occupied = false, retiring = false;
    tunix_service_adapter callbacks{};
    void* pin = nullptr;
};
Slot slots[capacity];
uint32_t gate, generation, active_slots;
__thread uint32_t invoking;

// This guard is TLS-local, including signal reentry; the slot admission word
// separately protects callback lifetime against other threads.
bool inside() {
    return __atomic_load_n(&invoking, __ATOMIC_RELAXED);
}

void enter(bool value) {
    __atomic_store_n(&invoking, unsigned(value), __ATOMIC_RELAXED);
}

void lock() {
    while (__atomic_exchange_n(&gate, 1u, __ATOMIC_ACQUIRE))
        tunix_syscall6(TU_FUTEX, uintptr_t(&gate), TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 1, 0, 0, 0);
}

void unlock() {
    __atomic_store_n(&gate, 0u, __ATOMIC_RELEASE);
    tunix_syscall6(TU_FUTEX, uintptr_t(&gate), TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, 1, 0, 0, 0);
}

// Only ordinary libc fork rekeys the loader. Raw fork/CLONE_VM peers decline
// dispatch without taking a possibly inherited lock or touching DSO storage.
pid_t registry_owner;

int register_adapter(void* module, const tunix_service_adapter* descriptor, uint64_t* identity) {
    if (!descriptor || !identity || descriptor->version != 1 ||
        descriptor->bytes != sizeof(*descriptor) || descriptor->flags || descriptor->reserved ||
        (!descriptor->read && !descriptor->write) || !descriptor->retire || inside())
        return EINVAL;
    const auto callbacks = *descriptor;
    const uintptr_t addresses[]{uintptr_t(callbacks.read), uintptr_t(callbacks.write),
                                uintptr_t(callbacks.retire)};
    // Loader lock is released before registry publication. This separate root
    // reference pins both callbacks and their relocation/DT_NEEDED providers.
    void* pin = __tunix_loader_pin(module, addresses, 3);
    if (!pin)
        return EINVAL;
    lock();
    int error = ENOSPC;
    if (generation != UINT32_MAX) {
        for (auto& slot : slots) {
            if (slot.occupied)
                continue;
            slot.occupied = true;
            slot.owner = getpid();
            slot.callbacks = callbacks;
            slot.pin = pin;
            const uint64_t id = uint64_t(++generation) << 32;
            __atomic_store_n(&slot.admission, id | active, __ATOMIC_RELEASE);
            __atomic_add_fetch(&active_slots, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&registry_owner, getpid(), __ATOMIC_RELEASE);
            *identity = id;
            error = 0;
            break;
        }
    }
    unlock();
    if (error)
        dlclose(pin);
    return error;
}
}

extern "C" int tunix_service_adapter_register(void* module, const tunix_service_adapter* descriptor,
                                              uint64_t* identity) {
    const int saved = errno;
    const int result = register_adapter(module, descriptor, identity);
    errno = saved;
    return result;
}

extern "C" int tunix_service_adapter_unregister(uint64_t identity) {
    const int saved = errno;
    const auto pid = getpid();
    if (!identity || uint32_t(identity) || inside() || !__tunix_loader_adapter_caller() ||
        __atomic_load_n(&registry_owner, __ATOMIC_ACQUIRE) != pid)
        return EINVAL;
    lock();
    Slot* found = nullptr;
    for (auto& slot : slots)
        if (slot.occupied && slot.owner == pid &&
            (__atomic_load_n(&slot.admission, __ATOMIC_RELAXED) & ~UINT64_C(0xffffffff)) == identity) {
            found = &slot;
            break;
        }
    int result = ENOENT;
    if (found) {
        const auto old = __atomic_fetch_and(&found->admission, ~active, __ATOMIC_ACQ_REL);
        if (old & active)
            __atomic_sub_fetch(&active_slots, 1u, __ATOMIC_RELEASE);
        result = EBUSY;
        if (!(old & count_mask) && !found->retiring) {
            found->retiring = true;
            const auto retire = found->callbacks.retire;
            unlock();
            // Application cleanup and loader finalizers never run under this
            // lock. Suppress recursive adapter invocation during cleanup.
            enter(true);
            result = retire();
            enter(false);
            // A callback may fork. Its child owns an inherited frame and pin,
            // not permission to complete the parent's retirement transaction.
            if (getpid() != pid) {
                errno = saved;
                return EBUSY;
            }
            if (result < 0 || result > 4095)
                result = EIO;
            lock();
            found->retiring = false;
            if (!result) {
                const auto pin = found->pin;
                found->callbacks = {};
                found->pin = nullptr;
                found->occupied = false;
                unlock();
                if (dlclose(pin))
                    result = EIO;
                errno = saved;
                return result;
            }
        }
    }
    unlock();
    errno = saved;
    return result;
}

namespace tunix::dispatch {
Result loadable(int fd, void* output, const void* input, size_t bytes, bool writing) {
    if (!__atomic_load_n(&active_slots, __ATOMIC_ACQUIRE) || inside() ||
        fd < 0 || fd >= TU_OPEN_MAX || !bytes || bytes > INT64_MAX)
        return {};
    // A callback may use libc itself. Keep the frame and its code pin live
    // until it reports whether the operation was submitted.
    thread::DeferCancellation defer;
    enter(true);
    Result result;
    for (auto& slot : slots) {
        auto word = __atomic_load_n(&slot.admission, __ATOMIC_ACQUIRE);
        bool admitted = false;
        while ((word & active) && (word & count_mask) != count_mask) {
            if (__atomic_compare_exchange_n(&slot.admission, &word, word + 1, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                admitted = true;
                break;
            }
        }
        if (!admitted)
            continue;
        tunix_adapter_result value{};
        // Check after acquiring the frame pin: a signal handler could raw-fork
        // between an earlier PID sample and admission. Fork after this point
        // inherits an already admitted frame whose pin remains retained.
        if (slot.owner == getpid()) {
            if (writing && slot.callbacks.write)
                value = slot.callbacks.write(fd, input, bytes);
            if (!writing && slot.callbacks.read)
                value = slot.callbacks.read(fd, output, bytes);
        }
        __atomic_fetch_sub(&slot.admission, uint64_t(1), __ATOMIC_RELEASE);
        if (value.reserved || value.state > TU_ADAPTER_UNKNOWN ||
            (value.state <= TU_ADAPTER_REJECTED && value.value) ||
            (value.state == TU_ADAPTER_COMPLETED &&
             (value.value < -4095 || (value.value >= 0 && uint64_t(value.value) > bytes)))) {
            result = Result::unknown();
            break;
        }
        result = {static_cast<State>(value.state), value.value};
        if (result.state == State::unknown)
            result = Result::unknown();
        if (result.state != State::not_submitted)
            break;
    }
    enter(false);
    return result;
}
}

extern "C" void __tunix_adapters_prefork() {
    lock();
}

extern "C" void __tunix_adapters_postfork(long result) {
    if (!result) {
        // Copied counts may refer to vanished siblings or this caller's still
        // active frame. Never infer quiescence or release inherited pins.
        for (auto& slot : slots)
            __atomic_fetch_and(&slot.admission, ~active, __ATOMIC_RELAXED);
        __atomic_store_n(&registry_owner, getpid(), __ATOMIC_RELEASE);
        __atomic_store_n(&active_slots, 0u, __ATOMIC_RELEASE);
        // Preserve invoking when fork occurred inside a callback.
    }
    unlock();
}

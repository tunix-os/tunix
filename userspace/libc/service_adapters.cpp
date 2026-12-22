// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "service_dispatch.hpp"
#include "thread_internal.hpp"
#include <tunix.h>
#include <tunix/service_adapter.h>
#include <tunix/internal/object_index.hpp>
#include <dlfcn.h>
#include <new>
#include <stdlib.h>

extern "C" bool __tunix_loader_adapter_caller();
extern "C" void* __tunix_loader_pin(void*, const uintptr_t*, size_t);

namespace {
static_assert(unsigned(tunix::dispatch::State::not_submitted) == TU_ADAPTER_NOT_SUBMITTED &&
              unsigned(tunix::dispatch::State::rejected_without_effects) == TU_ADAPTER_REJECTED &&
              unsigned(tunix::dispatch::State::completed) == TU_ADAPTER_COMPLETED &&
              unsigned(tunix::dispatch::State::unknown) == TU_ADAPTER_UNKNOWN);
constexpr uint64_t active = uint64_t(1) << 31, count_mask = active - 1;
constexpr unsigned slots_per_bank = 64; // One scan/allocation bitmap per bank.
struct Bank;

struct Slot {
    // Generation and count share a single CAS admission word. Reuse cannot let
    // a delayed reader increment the count for a replacement callback table.
    uint64_t admission = 0;
    pid_t owner = 0;
    bool retiring = false;
    tunix_service_adapter callbacks{};
    void* pin = nullptr;
    Bank* bank = nullptr;
    uint64_t bit = 0;
    tunix::internal::ObjectNode index;
};

struct Bank {
    Bank* next = nullptr;
    uint64_t free = UINT64_MAX; // Registry gate.
    uint64_t live = 0;          // Atomic hints for the hot path.
    Slot slots[slots_per_bank]{};
};

Bank* banks;
Bank* last_bank;
tunix::internal::ObjectIndex registrations;
uint32_t gate, generation;
size_t active_slots;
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

Slot* reserve_slot() {
    for (auto* bank = banks; bank; bank = bank->next)
        if (bank->free)
            return &bank->slots[__builtin_ctzll(bank->free)];
    auto* storage = malloc(sizeof(Bank));
    if (!storage)
        return nullptr;
    auto* bank = new (storage) Bank;
    for (unsigned i = 0; i < slots_per_bank; ++i) {
        bank->slots[i].bank = bank;
        bank->slots[i].bit = uint64_t(1) << i;
    }
    // A reader can retain a bank address through callbacks and across fork.
    // Reuse emptied slots, and keep the scan links stable until exec/exit.
    __atomic_store_n(last_bank ? &last_bank->next : &banks, bank, __ATOMIC_RELEASE);
    last_bank = bank;
    return &bank->slots[0];
}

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
    int error = EOVERFLOW;
    if (generation != UINT32_MAX) {
        if (auto* slot = reserve_slot()) {
            slot->bank->free &= ~slot->bit;
            slot->owner = getpid();
            slot->callbacks = callbacks;
            slot->pin = pin;
            const uint64_t id = uint64_t(++generation) << 32;
            registrations.insert(slot->index, id, slot);
            __atomic_store_n(&slot->admission, id | active, __ATOMIC_RELEASE);
            __atomic_fetch_or(&slot->bank->live, slot->bit, __ATOMIC_RELEASE);
            __atomic_add_fetch(&active_slots, size_t(1), __ATOMIC_RELEASE);
            __atomic_store_n(&registry_owner, slot->owner, __ATOMIC_RELEASE);
            *identity = id;
            error = 0;
        } else
            error = ENOMEM;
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
    auto* node = registrations.find(identity);
    auto* found = node ? static_cast<Slot*>(node->object) : nullptr;
    int result = ENOENT;
    if (found && found->owner == pid) {
        const auto old = __atomic_fetch_and(&found->admission, ~active, __ATOMIC_ACQ_REL);
        if (old & active) {
            __atomic_fetch_and(&found->bank->live, ~found->bit, __ATOMIC_RELEASE);
            __atomic_sub_fetch(&active_slots, size_t(1), __ATOMIC_RELEASE);
        }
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
                registrations.remove(found->index);
                found->bank->free |= found->bit;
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
    if (!__atomic_load_n(&active_slots, __ATOMIC_ACQUIRE) || inside() || fd < 0 || !bytes ||
        bytes > INT64_MAX)
        return {};
    // A callback may use libc itself. Keep the frame and its code pin live
    // until it reports whether the operation was submitted.
    thread::DeferCancellation defer;
    enter(true);
    Result result;
    for (auto* bank = __atomic_load_n(&banks, __ATOMIC_ACQUIRE); bank;
         bank = __atomic_load_n(&bank->next, __ATOMIC_ACQUIRE)) {
        for (auto live = __atomic_load_n(&bank->live, __ATOMIC_ACQUIRE); live; live &= live - 1) {
            auto& slot = bank->slots[__builtin_ctzll(live)];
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
        for (auto* bank = banks; bank; bank = bank->next) {
            auto live = __atomic_exchange_n(&bank->live, uint64_t(0), __ATOMIC_RELAXED);
            for (; live; live &= live - 1)
                __atomic_fetch_and(&bank->slots[__builtin_ctzll(live)].admission, ~active,
                                   __ATOMIC_RELAXED);
        }
        __atomic_store_n(&registry_owner, getpid(), __ATOMIC_RELEASE);
        __atomic_store_n(&active_slots, size_t(0), __ATOMIC_RELEASE);
        // Preserve invoking when fork occurred inside a callback.
    }
    unlock();
}

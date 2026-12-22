// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <tunix/abi.h>

namespace tunix::dispatch {
/**
 * Only the first two states authorize another implementation to try the call.
 * A published request with unknown completion must never be replayed.
 */
enum class State { not_submitted, rejected_without_effects, completed, unknown };

struct Result {
    State state = State::not_submitted;
    long value = 0; ///< Native result: nonnegative bytes or negative errno.

    static Result completed(long value) {
        return {State::completed, value};
    }

    static Result unknown() {
        return {State::unknown, -TU_EIO};
    }

    bool fallback() const {
        return state == State::not_submitted || state == State::rejected_without_effects;
    }
};

struct Offer {
    unsigned interface;
    void* control;
    bool retry = false; ///< A temporary duplicate (e.g. fork/exec) can leave on the next call.
};

struct Adapter {
    unsigned interface;
    void (*activate)(void*); ///< Optional per-enrollment client setup.
    bool (*live)(void*);     ///< Must tolerate inert fork and retirement pages.
    Result (*read)(void*, void*, size_t);
    Result (*write)(void*, const void*, size_t);
};

struct Binding {
    const Adapter* adapter;
    void* control;
};

/**
 * One descriptor has one built-in protocol. Probe once per cold descriptor,
 * including ordinary files, and dispatch by the kernel's answer. The TLS
 * cache is only a hint. A collision costs a lookup and cannot redirect I/O.
 */
template <const auto& Adapters, Offer (*Enroll)(unsigned)> class Dispatcher {
    static constexpr unsigned count = sizeof(Adapters) / sizeof(*Adapters);
    static constexpr unsigned descriptors = 1024;
    static constexpr unsigned tagged_slots = 64;
    // Built-in controls are at least 8-byte aligned. Keep the adapter slot
    // and its address in one atomic word across async signal entry. This
    // private index is independent of public interface and descriptor IDs.
    static constexpr uintptr_t tag = alignof(uint64_t) - 1;
    static_assert(count && count <= tag + 1);
    static constexpr uintptr_t negative = 1;

    struct Tagged {
        uintptr_t value{};
        unsigned descriptor_tag{}, busy{}, dirty{};
    };

    uintptr_t dense_[descriptors]{};
    Tagged slots_[tagged_slots]{};

    Tagged& tagged(unsigned fd) {
        return slots_[(fd ^ (fd >> 6)) & (tagged_slots - 1)];
    }

    static uintptr_t probe(unsigned fd) {
        const auto offer = Enroll(fd);
        if (offer.retry)
            return 0;
        const auto address = uintptr_t(offer.control);
        if (!address || (address & tag))
            return negative;
        for (unsigned i = 0; i < count; ++i) {
            const auto& adapter = *Adapters[i];
            if (adapter.interface == offer.interface) {
                if (adapter.activate)
                    adapter.activate(offer.control);
                return address | i;
            }
        }
        return negative; // A newer kernel may know additional interfaces.
    }

    static Binding decode(uintptr_t value) {
        if (value <= tag)
            return {};
        auto* control = reinterpret_cast<void*>(value & ~tag);
        auto* adapter = Adapters[value & tag];
        return adapter->live(control) ? Binding{adapter, control} : Binding{};
    }

    // A signal handler may use mediated I/O when it interrupts an update.
    // If it replaces the FD, dirty survives the update and forces a lookup.
    Binding sparse(unsigned fd, bool enroll) {
        auto& entry = tagged(fd);
        if (__atomic_exchange_n(&entry.busy, 1u, __ATOMIC_ACQUIRE))
            return {};
        uintptr_t value = entry.descriptor_tag == fd + 1 ? entry.value : 0;
        if (enroll && __atomic_exchange_n(&entry.dirty, 0u, __ATOMIC_RELAXED))
            value = 0;
        auto result = decode(value);
        if (enroll && !result.control && value != negative) {
            entry.descriptor_tag = fd + 1;
            entry.value = probe(fd);
            result = decode(entry.value);
        }
        __atomic_store_n(&entry.busy, 0u, __ATOMIC_RELEASE);
        return result;
    }

public:
    Binding binding(int fd) {
        if (fd < 0)
            return {};
        if (unsigned(fd) >= descriptors)
            return sparse(unsigned(fd), true);
        auto& slot = dense_[fd];
        auto value = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
        const auto current = decode(value);
        if (current.control || value == negative)
            return current;
        // Publish a negative hint before enrollment. Reentry cannot recurse
        // and an intervening reset or replacement wins over a stale result.
        if (!__atomic_compare_exchange_n(&slot, &value, negative, false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_RELAXED))
            return {};
        value = probe(unsigned(fd));
        if (value == negative)
            return {};
        auto expected = negative;
        if (!__atomic_compare_exchange_n(&slot, &expected, value, false, __ATOMIC_RELEASE,
                                         __ATOMIC_RELAXED))
            return {};
        return decode(value);
    }

    /// A readiness probe never enrolls an FD or caches a negative result.
    Binding cached(int fd) {
        if (fd < 0)
            return {};
        if (unsigned(fd) >= descriptors)
            return sparse(unsigned(fd), false);
        return decode(__atomic_load_n(&dense_[fd], __ATOMIC_ACQUIRE));
    }

    void reset(int fd) {
        if (fd < 0) {
            for (auto& slot : dense_)
                __atomic_store_n(&slot, uintptr_t(0), __ATOMIC_RELAXED);
            for (auto& entry : slots_)
                __atomic_store_n(&entry.dirty, 1u, __ATOMIC_RELAXED);
        } else if (unsigned(fd) < descriptors)
            __atomic_store_n(&dense_[fd], uintptr_t(0), __ATOMIC_RELAXED);
        else
            __atomic_store_n(&tagged(unsigned(fd)).dirty, 1u, __ATOMIC_RELAXED);
    }

    Result invoke(int fd, void* output, const void* input, size_t bytes, bool writing) {
        if (fd < 0 || !bytes || bytes > INT64_MAX)
            return {};
        const auto link = binding(fd);
        if (!link.control)
            return {};
        const auto& adapter = *link.adapter;
        const auto result = writing ? adapter.write(link.control, input, bytes)
                                    : adapter.read(link.control, output, bytes);
        // Only an explicit no-effect answer permits the native syscall.
        switch (result.state) {
        case State::not_submitted:
        case State::rejected_without_effects:
            return result.value == 0 ? result : Result::unknown();
        case State::completed:
            if (result.value >= -4095 && (result.value < 0 || uint64_t(result.value) <= bytes))
                return result;
            break;
        case State::unknown:
            break;
        }
        return Result::unknown();
    }
};

Result loadable(int, void*, const void*, size_t, bool);
extern const Adapter terminal_adapter;
extern const Adapter stream_adapter;
}

extern "C" long __tunix_native_read(int, void*, size_t);
extern "C" long __tunix_native_write(int, const void*, size_t);
extern "C" long __tunix_service_read(int, void*, size_t, long syscall);
extern "C" long __tunix_service_write(int, const void*, size_t, long syscall);
extern "C" void __tunix_service_reset(int);

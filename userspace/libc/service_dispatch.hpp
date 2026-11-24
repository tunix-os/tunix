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

struct Adapter {
    // Enrollment returns protected, permanently reserved control storage. Live
    // checks must tolerate closed fork/retirement pages. Neither is authority
    // supplied by the service; the kernel owns enrollment and revocation.
    void* (*enroll)(unsigned);
    bool (*live)(void*);
    Result (*read)(void*, void*, size_t);
    Result (*write)(void*, const void*, size_t);
};

/**
 * Per-thread cache, bounded by the current kernel descriptor limit. Each adapter
 * has its own row, avoiding a torn {adapter, pointer} pair during signal reentry.
 * Only atomic scalar operations touch cache metadata; no allocation or locks.
 */
template <size_t Count> class Dispatcher {
    static_assert(Count && Count <= 8);
    static constexpr unsigned descriptors = TU_OPEN_MAX;

    struct Cache {
        void* controls[descriptors]{};
        uint32_t attempted[descriptors / 32]{};
    } caches_[Count];

    void* connection(unsigned index, unsigned fd, const Adapter& adapter) {
        auto& cache = caches_[index];
        auto* control = __atomic_load_n(&cache.controls[fd], __ATOMIC_ACQUIRE);
        if (control && adapter.live(control))
            return control;
        const auto mask = uint32_t(1) << (fd % 32);
        if (control) {
            __atomic_store_n(&cache.controls[fd], static_cast<void*>(nullptr), __ATOMIC_RELEASE);
            __atomic_fetch_and(&cache.attempted[fd / 32], ~mask, __ATOMIC_RELAXED);
        }
        // Warm negative hits are reads, including ordinary disk descriptors.
        // The atomic claim below arbitrates the first probe with signal reentry.
        if (__atomic_load_n(&cache.attempted[fd / 32], __ATOMIC_RELAXED) & mask)
            return nullptr;
        // Mark before enrollment: an interrupting signal handler can use the
        // mediated path rather than recursively enrolling this same descriptor.
        if (__atomic_fetch_or(&cache.attempted[fd / 32], mask, __ATOMIC_RELAXED) & mask)
            return nullptr;
        control = adapter.enroll(fd);
        if (!control)
            return nullptr;
        __atomic_store_n(&cache.controls[fd], control, __ATOMIC_RELEASE);
        return adapter.live(control) ? control : nullptr;
    }

public:
    void* binding(unsigned index, int fd, const Adapter& adapter) {
        if (index >= Count || fd < 0 || unsigned(fd) >= descriptors)
            return nullptr;
        return connection(index, unsigned(fd), adapter);
    }

    void reset(int fd) {
        for (auto& cache : caches_) {
            if (fd < 0) {
                for (auto& bits : cache.attempted)
                    __atomic_store_n(&bits, 0u, __ATOMIC_RELAXED);
            } else if (unsigned(fd) < descriptors) {
                __atomic_fetch_and(&cache.attempted[unsigned(fd) / 32],
                                   ~(uint32_t(1) << (unsigned(fd) % 32)), __ATOMIC_RELAXED);
            }
        }
    }

    Result invoke(const Adapter* const (&adapters)[Count], int fd, void* output, const void* input,
                  size_t bytes, bool writing) {
        if (fd < 0 || unsigned(fd) >= descriptors || !bytes || bytes > INT64_MAX)
            return {};
        for (unsigned i = 0; i < Count; ++i) {
            const auto& adapter = *adapters[i];
            if (writing ? !adapter.write : !adapter.read)
                continue;
            auto* control = connection(i, unsigned(fd), adapter);
            if (!control)
                continue;
            const auto result = writing ? adapter.write(control, input, bytes)
                                        : adapter.read(control, output, bytes);
            ///< After selecting an enrolled backend, fallback goes to the native
            // operation, never to a second independently probed service.
            switch (result.state) {
            case State::not_submitted:
            case State::rejected_without_effects:
                return result.value == 0 ? result : Result::unknown();
            case State::completed:
                return result.value >= -4095 &&
                               (result.value < 0 || uint64_t(result.value) <= bytes)
                           ? result
                           : Result::unknown();
            case State::unknown:
                return Result::unknown();
            }
            return Result::unknown();
        }
        return {};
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

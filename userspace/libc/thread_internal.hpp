// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <pthread.h>
#include <tunix/tls.h>
#include <tunix/tls_layout.hpp>
#include <tunix/cpu_clock.h>

namespace tunix::thread {
// Runtime-owned TCB. A registry match against the bootstrap prefix is required
// before accessing this layout; raw clone may supply only the smaller prefix.
enum class Life : uint32_t { preparing, running, exiting, exited, reclaimed };
enum class Reclaimer : uint32_t { joinable, join_claimed, detached };

struct Control {
    tunix_tcb_prefix prefix;
    uint32_t version = TUNIX_PTHREAD_ABI_VERSION;
    uint32_t bytes = sizeof(Control);
    pthread_t identity = 0;
    uint32_t clock_ready = 0;
    uint32_t kernel_tid = 0;   // Kernel clears only after retirement and shadow cleanup.
    uintptr_t stack_guard = 0; // GCC x86-64 TLS guard, inherited across fork.
    tunix_clock_target clock_target{};
    Life life = Life::preparing;
    Reclaimer reclaimer = Reclaimer::joinable;
    uint32_t references = 1;
    Control* cleanup_next = nullptr;
    bool cleanup_queued = false;
    bool internal = false; ///< A libc helper never owns process lifetime.
    void* result = nullptr;
    void* stack_mapping = nullptr;
    size_t stack_bytes = 0;
    void* stack_base = nullptr; ///< Usable interval, including caller-owned pthread stacks.
    size_t usable_bytes = 0;    ///< Zero identifies the kernel-managed main stack.
    void* tls_mapping = nullptr;
    size_t tls_bytes = 0;
    const tls::LayoutHeader* tls_layout = nullptr;
    void* (*start)(void*) = nullptr;
    void* argument = nullptr;
    sigset_t signal_mask = 0;
    void* loader_tls = nullptr;
    const char* loader_error = nullptr;
    uint32_t cancel_pending = 0;  ///< Written by the requesting thread.
    bool cancel_disabled = false; ///< Accessed only by this thread.
    bool cancel_async = false;
    unsigned cancel_deferred = 0; ///< Nested libc transactions with no safe unwind point.
    __tunix_cleanup_frame* cleanup = nullptr; ///< Lexical frames on this thread's stack.

    struct Specific {
        uint64_t generation;
        const void* value;
    };

    static constexpr unsigned keys_per_bank = 32;
    static constexpr unsigned key_banks = PTHREAD_KEYS_MAX / keys_per_bank;
    Specific inline_keys[keys_per_bank]{};
    Specific* extra_keys[key_banks - 1]{};

    Specific* key_bank(unsigned index) {
        return index ? extra_keys[index - 1] : inline_keys;
    }
};

static_assert(offsetof(Control, stack_guard) == 0x28);
static_assert(offsetof(Control, prefix) == 0);
static_assert(offsetof(Control, kernel_tid) % alignof(uint32_t) == 0);
/** Mark a syscall or return a negative errno before it starts. The caller
 * owns any unwind, so a condition wait can reacquire its mutex first. */
long cancellation_point(long syscall);

/// Create a managed detached libc helper without extending process lifetime.
int create_helper(void* (*start)(void*), void* argument);

/** Defer cancellation across a libc transaction with no safe unwind point. */
class DeferCancellation {
public:
    DeferCancellation();
    ~DeferCancellation();
    DeferCancellation(const DeferCancellation&) = delete;
    DeferCancellation& operator=(const DeferCancellation&) = delete;

private:
    Control* control;
};

// Lifecycle, reclaimer and reference fields are protected by the registry lock.
// kernel_tid is atomic: neither an exited result nor a zero completion word alone
// grants ownership. Join/detach claim exactly one owner.
// The completion word must remain mapped until the kernel has published zero.
}

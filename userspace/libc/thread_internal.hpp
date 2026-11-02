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
    tunix_clock_target clock_target{};
    uint32_t clock_ready = 0;
    uint32_t kernel_tid = 0; // Kernel clears only after retirement and shadow cleanup.
    Life life = Life::preparing;
    Reclaimer reclaimer = Reclaimer::joinable;
    uint32_t references = 1;
    Control* cleanup_next = nullptr;
    bool cleanup_queued = false;
    void* result = nullptr;
    void* stack_mapping = nullptr;
    size_t stack_bytes = 0;
    void* tls_mapping = nullptr;
    size_t tls_bytes = 0;
    const tls::Layout* tls_layout = nullptr;
    void* (*start)(void*) = nullptr;
    void* argument = nullptr;
    sigset_t signal_mask = 0;
    void* loader_tls = nullptr;
    const char* loader_error = nullptr;

    struct Specific {
        uint64_t generation;
        const void* value;
    } specific[128]{};
};

static_assert(offsetof(Control, prefix) == 0);
static_assert(offsetof(Control, kernel_tid) % alignof(uint32_t) == 0);
// Lifecycle, reclaimer and reference fields are protected by the registry lock.
// kernel_tid is atomic: neither an exited result nor a zero completion word alone
// grants ownership. Join/detach claim exactly one owner.
// The completion word must remain mapped until the kernel has published zero.
}

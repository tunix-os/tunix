#pragma once
#include <pthread.h>
#include <tunix/tls.h>

namespace tunix::thread {
// Private design contract for the next runtime stage. No FS-relative access
// beyond Prefix is allowed until that stage installs and registers a full TCB.
enum class Life : uint32_t { preparing, running, exiting, exited, reclaimed };
enum class Reclaimer : uint32_t { joinable, join_claimed, detached };

struct Control {
    tunix_tcb_prefix prefix;
    uint32_t version = TUNIX_PTHREAD_ABI_VERSION;
    uint32_t bytes = sizeof(Control);
    pthread_t identity = 0;
    uint32_t kernel_tid = 0; // Kernel clears only after retirement and shadow cleanup.
    Life life = Life::preparing;
    Reclaimer reclaimer = Reclaimer::joinable;
    uint32_t references = 1;
    void* result = nullptr;
    void* stack_mapping = nullptr;
    size_t stack_bytes = 0;
    void* tls_mapping = nullptr;
    size_t tls_bytes = 0;
    const void* tls_layout = nullptr; // Versioned immutable layout; stage 3.
    void* specific = nullptr;
};

static_assert(offsetof(Control, prefix) == 0);
static_assert(offsetof(Control, kernel_tid) % alignof(uint32_t) == 0);
// Lifecycle and reclaimer fields require atomics; neither an exited result nor
// a zero kernel_tid alone grants ownership. Join/detach claim exactly one owner.
// The completion word must remain mapped until the kernel has published zero.
}

#pragma once
#include <stdint.h>

namespace kernel::irq {
using SharedHandler = bool (*)(void*); // Inspect/clear only this subscriber's source.

struct SharedMember {
    uint32_t generation = 0;
    uint8_t slot = 0;
};

// Caller serializes every operation against dispatch. Production uses a fixed
// BSP route and IRQ exclusion; tests exercise the same admission/dispatch code.
class SharedHandlers {
public:
    bool bind(SharedHandler, void*, SharedMember&);
    bool enable(SharedMember, bool);
    bool remove(SharedMember);
    unsigned dispatch();
    unsigned members() const;
    unsigned enabled() const;

private:
    struct Entry {
        SharedHandler handler = nullptr;
        void* context = nullptr;
        uint32_t generation = 0;
        bool enabled = false;
    } entries_[8]{};

    Entry* find(SharedMember);
};

struct SharedToken {
    SharedMember member;
    uint8_t line = 0;
};

// BSP-pinned ordinary thread only. Stable boot storage, GPR-only callbacks.
// Source must be quiescent before disable/remove; disabling/removing one subscriber
// never masks its peers. Last removal retires the hardware route before success.
bool subscribe(uint32_t gsi, bool low, SharedHandler, void*, SharedToken&);
bool enable_shared(SharedToken, bool);
bool unsubscribe(SharedToken);
}

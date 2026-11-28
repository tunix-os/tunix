#pragma once
#include <kernel/wait.hpp>

namespace kernel::ipc {
class PollSource;

struct PollWait {
    bool pending = false;
    thread::WaitQueue queue;

    void notify() {
        if (!__atomic_exchange_n(&pending, true, __ATOMIC_RELEASE))
            queue.wake_one();
    }
};

struct PollLink {
    PollWait* waiter = nullptr;
    PollLink* next = nullptr;
    PollLink** previous = nullptr;
    PollSource* source = nullptr;
    // Trusted wrapper links only. Their target is a leaf under this source.
    PollSource* relay = nullptr;
    /// Optional persistent observer. Called under the source lock.
    void (*callback)(void*) = nullptr;
    void* context = nullptr;
};

// Source -> wait queue -> thread -> run queue. Consumers never hold a wait
// queue lock while registering/removing links or inspecting source state.
class PollSource {
public:
    void subscribe(PollLink& link);
    void unsubscribe(PollLink& link);
    void notify();

    /// Trusted provider hook, configured before publication; backing outlives links.
    void waiter_counter(uint32_t* count) {
        shared_waiters_ = count;
    }

private:
    SpinLock lock_;
    PollLink* head_ = nullptr;
    uint32_t* shared_waiters_ = nullptr;
};

long poll(uintptr_t address, uint64_t count, int timeout);
long ppoll(uintptr_t address, uint64_t count, uintptr_t time, uintptr_t mask);
long event_wait(uintptr_t request);
long select(int count, uintptr_t reads, uintptr_t writes, uintptr_t exceptions, uintptr_t time,
            bool precise = false, uintptr_t mask = 0);
enum class TransportKind { channel, pipe, stream, packet, datagram };
long create_pair(uintptr_t address, unsigned flags, TransportKind kind);
long socket_message(int descriptor, uintptr_t address, size_t bytes, unsigned flags, bool sending);
long socket_message_header(int descriptor, uintptr_t address, unsigned flags, bool sending);
long socket_pair(int domain, int type, int protocol, uintptr_t address);
long socket_shutdown(int descriptor, int how);
long socket_option(int descriptor, int level, int option, uintptr_t value, uintptr_t length,
                   bool set);
}

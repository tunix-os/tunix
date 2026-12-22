// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <signal.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "thread_internal.hpp"
#include "wait_internal.hpp"

namespace {
using tunix::sync::load;

struct Invocation {
    void (*function)(union sigval);
    union sigval value;
    pthread_attr_t attributes;
    sigset_t mask;
};

struct Registration {
    Registration* next;
    uint64_t token;
    bool one_shot;
    Invocation call;
};

enum : uint32_t { stopped, starting, running };

tunix::sync::Lock registry;
Registration** buckets;
size_t capacity, registered;
uint64_t next_token = 1;
uint32_t receiver;
pid_t owner;

long control(unsigned op) {
    return tunix_syscall6(TU_CALLBACK_EVENT, op, 0, 0, 0, 0, 0);
}

Registration** find(uint64_t token) {
    auto** link = &buckets[token & (capacity - 1)];
    while (*link && (*link)->token != token)
        link = &(*link)->next;
    return link;
}

Registration* remove(Registration** link) {
    auto* record = *link;
    if (record) {
        *link = record->next;
        --registered;
    }
    return record;
}

bool grow() {
    if (capacity > SIZE_MAX / (2 * sizeof(*buckets)))
        return false;
    const auto next = capacity ? 2 * capacity : 8;
    auto** table = static_cast<Registration**>(calloc(next, sizeof(*buckets)));
    if (!table)
        return false;
    for (size_t i = 0; i < capacity; ++i)
        while (auto* record = buckets[i]) {
            buckets[i] = record->next;
            auto& destination = table[record->token & (next - 1)];
            record->next = destination;
            destination = record;
        }
    free(buckets);
    buckets = table;
    capacity = next;
    return true;
}

void* invoke(void* argument) {
    const auto call = *static_cast<const Invocation*>(argument);
    free(argument);
    pthread_sigmask(SIG_SETMASK, &call.mask, nullptr);
    call.function(call.value);
    return nullptr;
}

void dispatch(const Invocation& call) {
    // Leave subsequent expirations in the kernel queue during thread/resource
    // pressure so periodic timers retain their ordinary overrun accounting.
    timespec retry{0, 1000000};
    for (;;) {
        auto* payload = static_cast<Invocation*>(malloc(sizeof(Invocation)));
        if (payload) {
            *payload = call;
            pthread_t id;
            const int error = pthread_create(&id, &call.attributes, invoke, payload);
            if (!error)
                return;
            free(payload);
            if (error != EAGAIN && error != ENOMEM)
                return;
        }
        nanosleep(&retry, nullptr);
        if (retry.tv_nsec < 64000000)
            retry.tv_nsec *= 2;
    }
}

void* receive(void*) {
    for (;;) {
        registry.lock();
        if (!registered) {
            auto* retired = buckets;
            buckets = nullptr;
            capacity = 0;
            __atomic_store_n(&receiver, stopped, __ATOMIC_RELEASE);
            registry.unlock();
            free(retired);
            return nullptr;
        }
        registry.unlock();

        const auto event = control(TU_CALLBACK_WAIT);
        if (event <= 0)
            continue;
        const bool withdrawn = uint64_t(event) & TU_CALLBACK_WITHDRAWN;
        const uint64_t token = uint64_t(event) & ~TU_CALLBACK_WITHDRAWN;
        Invocation call{};
        Registration* removed = nullptr;
        registry.lock();
        auto** link = find(token);
        if (auto* record = *link) {
            if (!withdrawn)
                call = record->call;
            if (withdrawn || record->one_shot)
                removed = remove(link);
        }
        registry.unlock();
        free(removed);
        if (call.function)
            dispatch(call);
    }
}

int ensure_receiver() {
    for (;;) {
        registry.lock();
        const auto state = load(&receiver);
        if (state != stopped) {
            registry.unlock();
            if (state == running)
                return 0;
            tunix::sync::park(&receiver, starting);
            continue;
        }
        __atomic_store_n(&receiver, starting, __ATOMIC_RELEASE);
        registry.unlock();
        // pthread creation takes the lifecycle transaction lock. Fork takes
        // that lock before the callback registry, so release the registry first.
        const int error = tunix::thread::create_helper(receive, nullptr);
        __atomic_store_n(&receiver, error ? stopped : running, __ATOMIC_RELEASE);
        tunix::sync::wake(&receiver, UINT32_MAX);
        return error;
    }
}
}

extern "C" void __tunix_callback_forget(uint64_t token) {
    registry.lock();
    auto* record = capacity ? remove(find(token)) : nullptr;
    const bool empty = !registered;
    Registration** retired = nullptr;
    if (empty && load(&receiver) == stopped) {
        retired = buckets;
        buckets = nullptr;
        capacity = 0;
    }
    registry.unlock();
    if (empty && record)
        control(TU_CALLBACK_WAKE);
    free(retired);
    free(record);
}

extern "C" int __tunix_callback_register(const sigevent& event, bool one_shot, uint64_t& token) {
    if (!event.sigev_notify_function)
        return EINVAL;
    if (!pthread_self())
        return ENOTSUP;
    Invocation call{event.sigev_notify_function, event.sigev_value, {}, 0};
    if (event.sigev_notify_attributes)
        call.attributes = *event.sigev_notify_attributes;
    else
        pthread_attr_init(&call.attributes);
    if (auto error = pthread_attr_setdetachstate(&call.attributes, PTHREAD_CREATE_DETACHED))
        return error;
    if (auto error = pthread_sigmask(SIG_SETMASK, nullptr, &call.mask))
        return error;

    auto* record = static_cast<Registration*>(malloc(sizeof(Registration)));
    if (!record)
        return EAGAIN;
    const auto process = getpid();
    registry.lock();
    int error = 0;
    if (owner && owner != process) {
        error = ENOTSUP; // A distinct CLONE_VM process needs its own libc runtime.
    } else if (next_token == TU_CALLBACK_WITHDRAWN || (registered == capacity && !grow())) {
        error = EAGAIN;
    } else {
        owner = process;
        token = next_token++;
        auto*& head = buckets[token & (capacity - 1)];
        *record = {head, token, one_shot, call};
        head = record;
        ++registered;
    }
    registry.unlock();
    if (error) {
        free(record);
        return error;
    }
    if ((error = ensure_receiver()))
        __tunix_callback_forget(token);
    return error;
}

extern "C" void __tunix_callback_prefork() {
    registry.lock();
}

extern "C" void __tunix_callback_postfork(long result) {
    if (result) {
        registry.unlock();
        return;
    }
    for (size_t i = 0; i < capacity; ++i)
        while (auto* entry = buckets[i]) {
            buckets[i] = entry->next;
            free(entry);
        }
    free(buckets);
    buckets = nullptr;
    capacity = registered = 0;
    receiver = stopped;
    owner = 0;
    registry.state = 0;
}

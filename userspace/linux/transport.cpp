// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Linux-ABI side of the optional glibc hook. Use the same protocol code as
// native libc, without assuming anything about its TCB, errno or pthread ABI.
#include "../libc/socket_direct.hpp"
#include "../libc/wait_event.hpp"
#include "../libc/wait_probe.hpp"
#include <tunix/checked_copy.h>
#include <tunix/linux_loader.h>
#include <tunix/service_io.h>
#include <sys/auxv.h>
#include <sys/single_threaded.h>
#include <sys/syscall.h>
#include <ucontext.h>

extern "C" void __tunix_checked_copy_startup(uintptr_t entry);

namespace {
using namespace tunix::dispatch;
tunix::sync::WaitProbe probe;
bool ready;

void fault(int, siginfo_t*, void* frame) {
    auto& pc = static_cast<ucontext_t*>(frame)->uc_mcontext.gregs[REG_RIP];
    pc = tunix::sync::WaitProbe::recover(pc);
}

[[gnu::constructor]] void initialize() {
    // Only the startup preload can satisfy libc's weak, eagerly relocated
    // reference. A late dlopen must not touch another thread's dispositions.
    const auto saved = errno;
    if (auto entry = getauxval(TU_AT_CHECKED_COPY_V1); entry && __libc_single_threaded) {
        __tunix_checked_copy_startup(entry);
        tunix_wait_info info{};
        if (!syscall(SYS_arch_prctl, TU_LX_WAIT_INFO_V1, &info) && info.version == 1 &&
            info.bytes == sizeof(info))
            probe.qualify(info, fault);
        ready = true;
    }
    errno = saved;
}

Offer enroll(unsigned fd) {
    tunix_service_binding b{1, sizeof(b), TU_INTERFACE_FD, 0, int32_t(fd), 0, 0, 0, 0, 0};
    if (tunix_service_binding_control(TU_BINDING_ENROLL, &b))
        return {0, nullptr, errno == EAGAIN};
    return {b.interface, reinterpret_cast<void*>(b.control)};
}

constexpr const Adapter* adapters[]{&terminal_adapter, &socket_adapter, &local_adapter};
__thread Dispatcher<adapters, enroll> cache;
__thread bool observe;
__thread uint64_t completions;

Result dispatch(long nr, long a, long b, long c, long d, long e, long f) {
    const int fd = int(a);
    switch (nr) {
    case SYS_close:
        cache.reset(fd); // A hint. Kernel retirement covers raw syscalls too.
        return {};
    case SYS_read:
        return cache.invoke(fd, reinterpret_cast<void*>(b), nullptr, c, false);
    case SYS_write:
        return cache.invoke(fd, nullptr, reinterpret_cast<const void*>(b), c, true);
    case SYS_poll:
        if (b == 1)
            return local_poll(reinterpret_cast<pollfd*>(a), int(c) == 0);
        return {};
    case SYS_sendmsg:
    case SYS_recvmsg:
        return socket_message(fd, reinterpret_cast<msghdr*>(b), unsigned(c), nr == SYS_sendmsg);
    case SYS_sendto:
    case SYS_recvfrom: {
        const bool sending = nr == SYS_sendto;
        if (!sending && e && !f)
            return {};
        iovec vector{reinterpret_cast<void*>(b), size_t(c)};
        msghdr message{};
        message.msg_iov = &vector;
        message.msg_iovlen = 1;
        message.msg_name = reinterpret_cast<void*>(e);
        if (sending)
            message.msg_namelen = socklen_t(f);
        return socket_message(fd, &message, unsigned(d), sending,
                              !sending && e ? reinterpret_cast<socklen_t*>(f) : nullptr);
    }
    default:
        return {};
    }
}
} // namespace

extern "C" long tunix_service_binding_control(unsigned operation, tunix_service_binding* request) {
    return syscall(SYS_arch_prctl, TU_LX_BINDING_V1, operation, request);
}

namespace tunix::dispatch {
Binding binding(int fd) {
    return cache.binding(fd);
}

Binding cached_binding(int fd) {
    return cache.cached(fd);
}

long local_notify(unsigned operation, uint64_t identity) {
    // Empty blocking reads return to glibc's cancellable syscall after
    // the bounded userspace handoff. No cursor is held across this path.
    if (operation == TU_BINDING_WAIT)
        return -ENOTSUP;
    tunix_service_binding request{1, sizeof(request), TU_INTERFACE_UNIX, 0, -1, 0, identity, 0, 0,
                                  0};
    const long result = tunix_service_binding_control(operation, &request);
    return result < 0 ? -errno : result;
}
} // namespace tunix::dispatch

namespace tunix::sync {
static bool wait_low(const void* p, uint32_t expected) {
    if (probe.cpus < 2)
        return false;
    if (probe.usable & TU_WAIT_MWAITX)
        return __tunix_mwaitx(p, uint32_t(expected), probe.ticks);
    if (probe.usable & TU_WAIT_WAITPKG)
        return __tunix_umwait(p, uint32_t(expected), probe.ticks);
    return false;
}

bool wait_publication(const uint64_t* p, uint64_t expected) {
    return wait_low(p, uint32_t(expected));
}

void brief_wait(uint32_t* p, uint32_t expected, WaitKind) {
    if (probe.cpus < 2)
        return;
    for (unsigned i = 0; i < 4 && __atomic_load_n(p, __ATOMIC_ACQUIRE) == expected; ++i)
        if (!wait_low(p, expected))
            asm volatile("pause" ::: "memory");
}
} // namespace tunix::sync

extern "C" int __tunix_transport_v1(long nr, long a, long b, long c, long d, long e, long f,
                                    long* value) {
    if (!ready)
        return 0;
    const auto saved = errno;
    const auto result = dispatch(nr, a, b, c, d, e, f);
    errno = saved;
    if (result.fallback())
        return 0;
    *value = result.value;
    if (observe && result.state == State::completed && result.value >= 0)
        __atomic_fetch_add(&completions, 1, __ATOMIC_RELAXED);
    return 1;
}

// Diagnostic, per-thread. No provider identities or mapping addresses.
extern "C" uint64_t __tunix_transport_stats_v1(uint64_t* waits) {
    observe = true;
    *waits = probe.usable;
    return __atomic_load_n(&completions, __ATOMIC_RELAXED);
}

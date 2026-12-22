// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "service_dispatch.hpp"
#include "socket_direct.hpp"
#include <tunix/service_io.h>
#include <errno.h>

namespace {
// Built-in fallback. A provider cannot install callbacks in its client's libc.
// Kernel enrollment validates the actual description and protocol-specific policy;
// these interfaces select trusted local implementations, never authority.
constexpr const tunix::dispatch::Adapter* adapters[]{
    &tunix::dispatch::terminal_adapter, &tunix::dispatch::stream_adapter,
    &tunix::dispatch::socket_adapter, &tunix::dispatch::local_adapter};

tunix::dispatch::Offer enroll(unsigned fd) {
    tunix_service_binding b{1, sizeof(b), TU_INTERFACE_FD, 0, int32_t(fd), 0, 0, 0, 0, 0};
    if (tunix_service_binding_control(TU_BINDING_ENROLL, &b))
        return {0, nullptr, errno == EAGAIN};
    return {b.interface, reinterpret_cast<void*>(b.control)};
}

__thread tunix::dispatch::Dispatcher<adapters, enroll> cache;
}

extern "C" void __tunix_service_reset(int fd) {
    cache.reset(fd);
}

tunix::dispatch::Binding tunix::dispatch::cached_binding(int fd) {
    return cache.cached(fd);
}

tunix::dispatch::Binding tunix::dispatch::binding(int fd) {
    return cache.binding(fd);
}

extern "C" long __tunix_service_read(int fd, void* buffer, size_t bytes, long syscall) {
    const int saved = errno;
    auto result = tunix::dispatch::loadable(fd, buffer, nullptr, bytes, false);
    if (result.state == tunix::dispatch::State::not_submitted)
        result = cache.invoke(fd, buffer, nullptr, bytes, false);
    errno = saved;
    return result.fallback() ? tunix_syscall6(syscall, fd, uintptr_t(buffer), bytes, 0, 0, 0)
                             : result.value;
}

extern "C" long __tunix_service_write(int fd, const void* buffer, size_t bytes, long syscall) {
    const int saved = errno;
    auto result = tunix::dispatch::loadable(fd, nullptr, buffer, bytes, true);
    if (result.state == tunix::dispatch::State::not_submitted)
        result = cache.invoke(fd, nullptr, buffer, bytes, true);
    errno = saved;
    return result.fallback() ? tunix_syscall6(syscall, fd, uintptr_t(buffer), bytes, 0, 0, 0)
                             : result.value;
}

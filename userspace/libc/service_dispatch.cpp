#include "service_dispatch.hpp"
#include "socket_direct.hpp"
#include <errno.h>

namespace {
// Built-in fallback. A provider cannot install callbacks in its client's libc.
// Kernel enrollment validates the actual description and protocol-specific policy;
// these interfaces select trusted local implementations, never authority.
constexpr const tunix::dispatch::Adapter* adapters[]{
    &tunix::dispatch::terminal_adapter, &tunix::dispatch::stream_adapter,
    &tunix::dispatch::socket_adapter};
constexpr unsigned socket_index = 2;
static_assert(adapters[socket_index] == &tunix::dispatch::socket_adapter);
__thread tunix::dispatch::Dispatcher<sizeof(adapters) / sizeof(*adapters)> cache;
}

extern "C" void __tunix_service_reset(int fd) {
    cache.reset(fd);
}

void* tunix::dispatch::socket_binding(int fd) {
    return cache.binding(socket_index, fd, socket_adapter);
}

extern "C" long __tunix_service_read(int fd, void* buffer, size_t bytes, long syscall) {
    const int saved = errno;
    auto result = tunix::dispatch::loadable(fd, buffer, nullptr, bytes, false);
    if (result.state == tunix::dispatch::State::not_submitted)
        result = cache.invoke(adapters, fd, buffer, nullptr, bytes, false);
    errno = saved;
    return result.fallback() ? tunix_syscall6(syscall, fd, uintptr_t(buffer), bytes, 0, 0, 0)
                             : result.value;
}

extern "C" long __tunix_service_write(int fd, const void* buffer, size_t bytes, long syscall) {
    const int saved = errno;
    auto result = tunix::dispatch::loadable(fd, nullptr, buffer, bytes, true);
    if (result.state == tunix::dispatch::State::not_submitted)
        result = cache.invoke(adapters, fd, nullptr, buffer, bytes, true);
    errno = saved;
    return result.fallback() ? tunix_syscall6(syscall, fd, uintptr_t(buffer), bytes, 0, 0, 0)
                             : result.value;
}

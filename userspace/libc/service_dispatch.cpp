#include "service_dispatch.hpp"
#include <errno.h>

namespace {
// Built-in fallback. A provider cannot install callbacks in its client's libc.
// Kernel enrollment validates the actual description and protocol-specific policy;
// these interfaces select trusted local implementations, never authority.
constinit const tunix::dispatch::Adapter* const adapters[]{&tunix::dispatch::terminal_adapter, &tunix::dispatch::stream_adapter};
__thread tunix::dispatch::Dispatcher<2> cache;
}

extern "C" void __tunix_service_reset(int fd) {
    cache.reset(fd);
}

extern "C" long __tunix_service_read(int fd, void* buffer, size_t bytes) {
    const int saved = errno;
    auto result = tunix::dispatch::loadable(fd, buffer, nullptr, bytes, false);
    if (result.state == tunix::dispatch::State::not_submitted)
        result = cache.invoke(adapters, fd, buffer, nullptr, bytes, false);
    errno = saved;
    return result.fallback() ? __tunix_native_read(fd, buffer, bytes) : result.value;
}

extern "C" long __tunix_service_write(int fd, const void* buffer, size_t bytes) {
    const int saved = errno;
    auto result = tunix::dispatch::loadable(fd, nullptr, buffer, bytes, true);
    if (result.state == tunix::dispatch::State::not_submitted)
        result = cache.invoke(adapters, fd, nullptr, buffer, bytes, true);
    errno = saved;
    return result.fallback() ? __tunix_native_write(fd, buffer, bytes) : result.value;
}

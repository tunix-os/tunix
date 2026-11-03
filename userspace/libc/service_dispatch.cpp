#include "service_dispatch.hpp"
#include <errno.h>

namespace {
// Built-in code only. A provider cannot install callbacks in its client's libc.
// Stage 3 will move kernel enrollment classification behind a common interface;
// this first slice preserves the existing terminal enrollment wire contract.
constinit const tunix::dispatch::Adapter* const adapters[]{&tunix::dispatch::terminal_adapter};
__thread tunix::dispatch::Dispatcher<1> cache;
}

extern "C" void __tunix_service_reset(int fd) {
    cache.reset(fd);
}

extern "C" long __tunix_service_read(int fd, void* buffer, size_t bytes) {
    const int saved = errno;
    const auto result = cache.invoke(adapters, fd, buffer, nullptr, bytes, false);
    errno = saved;
    return result.fallback() ? __tunix_native_read(fd, buffer, bytes) : result.value;
}

extern "C" long __tunix_service_write(int fd, const void* buffer, size_t bytes) {
    const int saved = errno;
    const auto result = cache.invoke(adapters, fd, nullptr, buffer, bytes, true);
    errno = saved;
    return result.fallback() ? __tunix_native_write(fd, buffer, bytes) : result.value;
}

#include <sys/mman.h>
#include <cassert>
#include <cstdio>
#include <vector>
#include <tunix/loader_object.hpp>

namespace {
struct Change { void* address; size_t bytes; int permissions; };
std::vector<Change> changes;
int fail_at = -1;
}

extern "C" int mprotect(void* address, size_t bytes, int permissions) noexcept {
    assert((permissions & (PROT_WRITE | PROT_EXEC)) != (PROT_WRITE | PROT_EXEC));
    changes.push_back({address, bytes, permissions});
    return int(changes.size()) == fail_at ? -1 : 0;
}

#include "../userspace/ldso/protection.hpp"

int main() {
    using namespace tunix::loader;
    Phdr headers[]{
        {1, 5, 0, 0, 0, 4096, 4096, 4096},
        {1, 6, 0, 8192, 0, 8192, 8192, 4096},
        {0x6474e552, 4, 0, 8192, 0, 4096, 4096, 1}
    };
    Object object{};
    object.base = 0x100000;
    object.mapped_bytes = 16384;
    object.phdr = headers;
    object.count = 3;
    const char* error = nullptr;
    assert(protect_segments(object, error));
    assert(changes.size() == 3);
    assert(changes[0].permissions == PROT_NONE);
    assert(changes[1].permissions == (PROT_READ | PROT_EXEC));
    assert(changes[2].permissions == (PROT_READ | PROT_WRITE));
    assert(seal_relro(object, error));
    assert(changes.size() == 4 && changes[3].permissions == PROT_READ);
    assert(changes[3].address == reinterpret_cast<void*>(0x102000));
    changes.clear();
    assert(protect(object, error) && changes.size() == 4);
    changes.clear();
    fail_at = 2;
    assert(!protect(object, error) && error && changes.size() == 2);
    fail_at = -1;
    changes.clear();
    headers[2].address = 4096; // A hole is not backing for RELRO.
    assert(!seal_relro(object, error) && error && changes.empty());
    puts("PASS: loader RX staging, deferred RELRO, W^X and protection failures");
}

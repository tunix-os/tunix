#include <tunix.h>

extern "C" int shared_answer();
__attribute__((used)) int (*const linked_function)() = shared_answer;

namespace {
bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
}

extern "C" int main(int argc, char** argv, char** envp) {
    uint32_t pkru, unused;
    asm volatile("rdpkru" : "=a"(pkru), "=d"(unused) : "c"(0));
    if (pkru)
        return 5;
    uint32_t mxcsr;
    uint16_t control;
    asm volatile("stmxcsr %0; fnstcw %1" : "=m"(mxcsr), "=m"(control));
    if (mxcsr != 0x1f80 || control != 0x037f)
        return 3;
    if (argc != 2 || !equal(argv[1], "test") || !envp[0] || !equal(envp[0], "TUNIX_TEST=1") ||
        getpid() != gettid())
        return 1;
    if (fcntl(3, F_GETFD) != -1 || errno != EBADF || write(3, "x", 1) != -1 || errno != EBADF)
        return 2;
    const int zero = open("/dev/zero", O_RDONLY);
    if (zero < 0 ||
        read(zero, const_cast<void*>(static_cast<const void*>(&linked_function)),
             sizeof(linked_function)) != -1 ||
        errno != EFAULT)
        return 4;
    close(zero);
    return linked_function();
}

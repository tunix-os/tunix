#include <pthread.h>
__thread unsigned char shared_zero[33];

static void* verify_tls(void*) {
    if (shared_zero[0] || errno || !pthread_self())
        _exit(91);
    shared_zero[0] = 9;
    extern __thread int shared_tls;
    if (shared_tls != 37)
        _exit(92);
    shared_tls = 100;
    return reinterpret_cast<void*>(0xabcdef9876543210ull);
}

__thread int shared_tls = 37;

__attribute__((constructor)) static void initialize() {
    shared_tls = 38;
    pthread_t thread;
    void* result;
    if (pthread_create(&thread, nullptr, verify_tls, nullptr) || pthread_join(thread, &result) ||
        uintptr_t(result) != 0xabcdef9876543210ull || shared_tls != 38 || shared_zero[0])
        _exit(93);
}

__attribute__((destructor)) static void finish() {
    shared_tls = 0;
}

extern "C" int shared_answer() {
    return ++shared_tls + 3;
}

extern "C" int loader_scope_value() { return 31; }

extern "C" int shared_ifunc_impl() {
    return 83;
}

extern "C" auto shared_ifunc_resolve() -> int (*)() {
    return shared_ifunc_impl;
}

extern "C" int shared_ifunc() __attribute__((ifunc("shared_ifunc_resolve")));

extern "C" void loader_event(int);
extern "C" int __cxa_thread_atexit_impl(void (*)(void*), void*, void*);
extern "C" {
__thread int loader_tls = 11;

int loader_touch() {
    return ++loader_tls;
}
}

namespace {
int identity;

void retire(void*) {
    loader_event(3);
}

__attribute__((constructor)) void start() {
    loader_event(1);
}

__attribute__((destructor)) void finish() {
    loader_event(2);
}
}

extern "C" int loader_register() {
    return __cxa_thread_atexit_impl(retire, nullptr, &identity);
}

extern "C" int loader_scope_value() {
    return 42;
}

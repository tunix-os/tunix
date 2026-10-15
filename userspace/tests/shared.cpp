#include <stdint.h>
__thread int shared_tls = 37;

__attribute__((constructor)) static void initialize() {
    shared_tls = 38;
}

__attribute__((destructor)) static void finish() {
    shared_tls = 0;
}

extern "C" int shared_answer() {
    return ++shared_tls + 3;
}

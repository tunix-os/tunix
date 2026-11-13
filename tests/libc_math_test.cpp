#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <initializer_list>

extern "C" double native_pow(double, double) asm("pow");
extern "C" double native_fmod(double, double) asm("fmod");

static uint64_t bits(double value) {
    uint64_t result;
    memcpy(&result, &value, sizeof(result));
    return result;
}

int main() {
    // Explicit handle lookup keeps the host reference separate from the native
    // public symbols linked into this process. Target code never links libm.so.6.
    void* reference = dlopen("libm.so.6", RTLD_NOW | RTLD_LOCAL);
    assert(reference);
    auto power = reinterpret_cast<double (*)(double, double)>(dlsym(reference, "pow"));
    auto remainder = reinterpret_cast<double (*)(double, double)>(dlsym(reference, "fmod"));
    assert(power && remainder);
    unsigned checks = 0;
    for (double x : {-2.0, -0.0, 0.0, .5, 1.0, 2.0, double(INFINITY), -double(INFINITY), double(NAN)})
        for (double y : {-double(INFINITY), -3.0, -2.0, -.5, 0.0, .5, 2.0, 3.0, double(INFINITY), double(NAN)}) {
            double a = native_pow(x, y), b = power(x, y);
            assert((std::isnan(a) && std::isnan(b)) || bits(a) == bits(b));
            a = native_fmod(x, y); b = remainder(x, y);
            assert((std::isnan(a) && std::isnan(b)) || bits(a) == bits(b));
            checks += 2;
        }
    uint64_t seed = 123456789;
    for (unsigned i = 0; i < 10000; ++i) {
        seed = seed * 6364136223846793005ull + 1;
        const double x = double((seed >> 32) % 100000 + 1) / 1000;
        const double y = double(int(seed % 20000) - 10000) / 1000;
        const auto a = bits(native_pow(x, y)), b = bits(power(x, y));
        assert(a > b ? a - b <= 1 : b - a <= 1);
        assert(bits(native_fmod(x, y)) == bits(remainder(x, y)));
        checks += 2;
    }
    dlclose(reference);
    printf("PASS: %u native pow/fmod host differential cases\n", checks);
}

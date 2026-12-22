// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <initializer_list>

extern "C" double native_pow(double, double) asm("pow");
extern "C" double native_fmod(double, double) asm("fmod");
extern "C" double native_atan2(double, double) asm("atan2");
extern "C" double native_copysign(double, double) asm("copysign");
extern "C" double native_scalbn(double, int) asm("scalbn");
extern "C" double native_ldexp(double, int) asm("ldexp");
extern "C" double native_frexp(double, int*) asm("frexp");

// clang-format off
#define UNARY_MATH(X)                                                \
    X(acos) X(asin) X(atan) X(cos) X(cosh) X(sin) X(sinh) X(tan)      \
    X(tanh) X(exp) X(expm1) X(log) X(log10) X(log1p) X(ceil) X(floor) \
    X(round) X(trunc) X(sqrt)
// clang-format on
#define DECLARE(name) extern "C" double native_##name(double) asm(#name);
UNARY_MATH(DECLARE)
#undef DECLARE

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
    for (double x :
         {-2.0, -0.0, 0.0, .5, 1.0, 2.0, double(INFINITY), -double(INFINITY), double(NAN)})
        for (double y : {-double(INFINITY), -3.0, -2.0, -.5, 0.0, .5, 2.0, 3.0, double(INFINITY),
                         double(NAN)}) {
            double a = native_pow(x, y), b = power(x, y);
            assert((std::isnan(a) && std::isnan(b)) || bits(a) == bits(b));
            a = native_fmod(x, y);
            b = remainder(x, y);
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

    struct Unary {
        const char* name;
        double (*native)(double);
    } functions[] = {

#define ENTRY(name) {#name, native_##name},
        UNARY_MATH(ENTRY)
#undef ENTRY
    };
    const double edges[] = {-INFINITY, -1e300, -1000, -1,   -0.5,  -0.0,     0.0, 0x1p-1074,
                            0x1p-1022, 0.5,    1,     1000, 1e300, INFINITY, NAN};
    for (const auto& function : functions) {
        auto host = reinterpret_cast<double (*)(double)>(dlsym(reference, function.name));
        assert(host);
        uint64_t maximum = 0;
        auto compare = [&](double x) {
            const double a = function.native(x), b = host(x);
            if (!(std::isnan(a) && std::isnan(b))) {
                const uint64_t aa = bits(a), bb = bits(b);
                const uint64_t distance = aa > bb ? aa - bb : bb - aa;
                if (distance > 4) {
                    fprintf(stderr, "%s(%a): native=%a host=%a ulps=%llu\n", function.name, x, a, b,
                            (unsigned long long)distance);
                    assert(false);
                }
                if (distance > maximum)
                    maximum = distance;
            }
            ++checks;
        };
        for (double x : edges)
            compare(x);
        for (unsigned i = 0; i < 5000; ++i) {
            seed = seed * 6364136223846793005ull + 1;
            double x;
            memcpy(&x, &seed, sizeof(x));
            compare(x);
            compare(double(int(seed % 2000000) - 1000000) / 10000);
        }
        printf("math %s max_ulp=%llu\n", function.name, (unsigned long long)maximum);
    }
    auto angle = reinterpret_cast<double (*)(double, double)>(dlsym(reference, "atan2"));
    auto scaling = reinterpret_cast<double (*)(double, int)>(dlsym(reference, "scalbn"));
    auto split = reinterpret_cast<double (*)(double, int*)>(dlsym(reference, "frexp"));
    assert(angle && scaling && split);
    for (double x : edges) {
        for (double y : edges) {
            const double a = native_atan2(x, y), b = angle(x, y);
            const uint64_t aa = bits(a), bb = bits(b);
            assert((std::isnan(a) && std::isnan(b)) || (aa > bb ? aa - bb : bb - aa) <= 4);
            assert(bits(native_copysign(x, y)) ==
                   ((bits(x) & ~(1ull << 63)) | (bits(y) & (1ull << 63))));
            checks += 2;
        }
        for (int exponent : {-2200, -1075, -1022, -1, 0, 1, 1023, 2200}) {
            const double a = native_scalbn(x, exponent), b = scaling(x, exponent);
            assert((std::isnan(a) && std::isnan(b)) || bits(a) == bits(b));
            const double c = native_ldexp(x, exponent);
            assert((std::isnan(c) && std::isnan(b)) || bits(c) == bits(b));
            checks += 2;
        }
        if (std::isfinite(x)) {
            int exponent_a = 0, exponent_b = 0;
            const double a = native_frexp(x, &exponent_a), b = split(x, &exponent_b);
            assert(bits(a) == bits(b) && exponent_a == exponent_b);
            assert(bits(native_ldexp(a, exponent_a)) == bits(x));
            checks += 2;
        }
    }
    dlclose(reference);
    printf("PASS: %u native elementary math host differential cases\n", checks);
}

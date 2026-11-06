#include <kernel/cache_policy.hpp>
#include <cassert>
#include <cstdio>
using kernel::cache::pressure_budget;

int main() {
    assert(pressure_budget(65536, 0, 128, 8192, 4096) == 4096);
    assert(pressure_budget(1024, 8192, 8192, 8192, 4096) == 4096);
    assert(pressure_budget(0, 128, 128, 8192, 4096) == 128);
    assert(pressure_budget(1000000, 32768, 32768, 8192, 4096) == 8192);
    for (unsigned free = 0; free < 100000; free += 113)
        for (unsigned current = 128; current <= 32768; current *= 2) {
            auto value = pressure_budget(free, current, current, 32768, 4096);
            assert(value >= 128 && value <= 32768);
            if (free < 4096)
                assert(value <= current);
        }
    puts("PASS: cache pressure reserve, growth ceiling, hysteresis and bounded shrink");
}

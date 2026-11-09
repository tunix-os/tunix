#include <kernel/clock.hpp>
#include <kernel/acpi.hpp>
#include <kernel/rtc.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/debug.hpp>

namespace kernel::clock {
namespace {
uint64_t epoch, origin;
bool available;

uint8_t read(uint8_t index) {
    // Boot-only, before APs/AML/interrupt publication. Select with NMI enabled;
    // port 0x70 is not readable on all hardware, so never infer a saved mask.
    x86::out8(0x70, index);
    return x86::in8(0x71);
}

bool sample(uint8_t century, rtc::Calendar& c) {
    c.second = read(0);
    if (read(0x0a) & 0x80)
        return false;
    c.minute = read(2);
    c.hour = read(4);
    c.day = read(7);
    c.month = read(8);
    c.year = read(9);
    c.century = century ? read(century) : 0;
    c.control = read(0x0b);
    c.valid = read(0x0d);
    return !(read(0x0a) & 0x80) && c.second == read(0);
}
}

void initialize_realtime() {
    const auto& platform = acpi::platform();
    if (!platform.has_fadt || (platform.boot_architecture & (1u << 5)) ||
        (platform.fadt_flags & (1u << 20)) || platform.rtc_century >= 0x80)
        return;
    const auto deadline = reference_now() + 100000000;
    // Bound both elapsed time and iteration count if hardware is broken. Two
    // decoded matches reject torn reads even if a VM pause spans an RTC update.
    for (unsigned tries = 0; tries < 100000 && reference_now() < deadline; ++tries) {
        rtc::Calendar a{}, b{};
        uint64_t first, second;
        if (!sample(platform.rtc_century, a) || !sample(platform.rtc_century, b) ||
            !rtc::decode(a, platform.rtc_century, first) ||
            !rtc::decode(b, platform.rtc_century, second) || first != second ||
            first > UINT64_MAX / 1000000000)
            continue;
        epoch = first * 1000000000;
        origin = reference_now();
        available = true;
        break;
    }
    x86::out8(0x70, 0);
    KLOG(info, "clock", "realtime=%s unix-seconds=%u", available ? "RTC-UTC" : "unavailable",
         epoch / 1000000000);
}

bool realtime_parameters(uint64_t& nanosecond_epoch, uint64_t& monotonic_origin) {
    if (!available)
        return false;
    nanosecond_epoch = epoch;
    monotonic_origin = origin;
    return true;
}

bool realtime(uint64_t& output) {
    if (!available)
        return false;
    // Once qualified, wall time follows the same clocksource as monotonic time.
    // RTC supplies UTC origin, not a second continuously sampled clocksource.
    const auto current = common_tsc() ? now() : reference_now();
    if (current < origin)
        return false;
    const auto elapsed = current - origin;
    if (elapsed > UINT64_MAX - epoch)
        return false;
    output = epoch + elapsed;
    return true;
}
}

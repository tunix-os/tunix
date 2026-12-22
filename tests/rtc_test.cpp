// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/rtc.hpp>
#include <cassert>
#include <cstdio>
using kernel::rtc::Calendar;
using kernel::rtc::decode;

int main() {
    uint64_t seconds;
    Calendar c{0, 0, 0, 1, 1, 0x70, 0x19, 2, 0x80};
    assert(decode(c, true, seconds) && seconds == 0);
    assert(decode(c, false, seconds) && seconds == 0);
    c = {0x59, 0x59, 0x23, 0x29, 2, 0, 0x20, 2, 0x80};
    assert(decode(c, true, seconds) && seconds == 951868799);
    c.century = 0x21;
    assert(!decode(c, true, seconds)); // 2100 is not a leap year.
    c.century = 0x20;
    c.year = 1;
    assert(!decode(c, true, seconds));
    c = {0, 0, 0x12, 1, 1, 0, 0x20, 0, 0x80};
    assert(decode(c, true, seconds) && seconds == 946684800); // Midnight in 12-hour mode.
    c.hour = 0x92;
    assert(decode(c, true, seconds) && seconds == 946728000);
    c.hour = 0;
    assert(!decode(c, true, seconds));
    c = {7, 6, 5, 4, 3, 26, 20, 6, 0x80};
    assert(decode(c, true, seconds) && seconds == 1772600767);
    c.valid = 0;
    assert(!decode(c, true, seconds));
    c.valid = 0x80;
    c.control |= 0x80;
    assert(!decode(c, true, seconds));
    c.control = 6;
    c.month = 13;
    assert(!decode(c, true, seconds));
    c.month = 0;
    assert(!decode(c, true, seconds));
    c.month = 1;
    c.hour = 0x85;
    assert(!decode(c, true, seconds));
    c.hour = 5;
    c.second = 60;
    assert(!decode(c, true, seconds));
    c.second = 7;
    c.control = 2;
    c.year = 0xfa;
    assert(!decode(c, true, seconds));
    c.year = 0x69;
    assert(decode(c, false, seconds) && seconds >= 3124224000);
    puts("rtc: BCD/binary, UTC epoch, leap years, century pivot and malformed values passed");
}

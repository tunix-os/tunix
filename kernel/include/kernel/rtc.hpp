// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::rtc {
// Raw MC146818 calendar bytes. Firmware supplies the optional century index;
// without it, the explicit pivot is 1970..2069. RTC hardware is assumed UTC.
struct Calendar {
    uint8_t second, minute, hour, day, month, year, century, control, valid;
};

inline bool decode(Calendar c, bool has_century, uint64_t& seconds) {
    if (!(c.valid & 0x80) || (c.control & 0x80))
        return false;
    const bool pm = c.hour & 0x80;
    c.hour &= 0x7f;
    auto number = [&](uint8_t raw, unsigned& value) {
        if (c.control & 4) {
            value = raw;
            return true;
        }
        if ((raw & 15) > 9 || (raw >> 4) > 9)
            return false;
        value = (raw >> 4) * 10 + (raw & 15);
        return true;
    };
    unsigned s, m, h, d, month, y, century = 0;
    if (!number(c.second, s) || !number(c.minute, m) || !number(c.hour, h) || !number(c.day, d) ||
        !number(c.month, month) || !number(c.year, y) || y > 99 ||
        (has_century && !number(c.century, century)))
        return false;
    if (!(c.control & 2)) {
        if (!h || h > 12)
            return false;
        h = h % 12 + (pm ? 12 : 0);
    } else if (pm)
        return false;
    y += has_century ? century * 100 : y >= 70 ? 1900 : 2000;
    if (y < 1970 || y > 9999 || s > 59 || m > 59 || h > 23 || !month || month > 12)
        return false;
    auto leap = [](unsigned year) { return !(year % 4) && (year % 100 || !(year % 400)); };
    constexpr unsigned days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (!d || d > days[month - 1] + unsigned(month == 2 && leap(y)))
        return false;
    uint64_t total = d - 1;
    for (unsigned year = 1970; year < y; ++year)
        total += 365 + leap(year);
    for (unsigned i = 1; i < month; ++i)
        total += days[i - 1] + unsigned(i == 2 && leap(y));
    seconds = ((total * 24 + h) * 60 + m) * 60 + s;
    return true;
}
}

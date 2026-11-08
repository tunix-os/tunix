// SPDX-License-Identifier: GPL-2.0-only
// Firmware instruction semantics adapted from Linux v6.18 r8169_firmware.c.
// Copyright (c) 2002 ShuChen <shuchen@realtek.com.tw>
// Copyright (c) 2003-2007 Francois Romieu <romieu@fr.zoreil.com>
// Copyright (c) a lot of people too. Please respect their work.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace raw_nic::rtl8169 {
/** Validated immutable PHY/MAC patch program. Validate the complete bytecode
 * before the first device access. The register backend supplies bounded reads,
 * writes and millisecond delays; false abandons initialization, never retries
 * an uncertain operation. No allocation or native-code execution occurs here.
 */
class Firmware {
    const uint8_t* code_ = nullptr;
    unsigned count_ = 0;

    static uint32_t u32(const uint8_t* p) {
        return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    }

public:
    bool open(const uint8_t* bytes, size_t size) {
        code_ = nullptr;
        count_ = 0;
        if (!bytes || size < 45 || size > 65536 || u32(bytes))
            return false;
        uint8_t sum = 0;
        for (size_t i = 0; i < size; ++i)
            sum += bytes[i];
        const auto start = u32(bytes + 36), count = u32(bytes + 40);
        if (sum || start < 45 || start > size || (start & 3) || !count || count > 4096 ||
            count > (size - start) / 4)
            return false;
        for (unsigned i = 0; i < count; ++i) {
            const auto op = u32(bytes + start + i * 4), reg = (op >> 16) & 0xfff,
                       value = op & 0xffff;
            switch (op >> 28) {
            case 0:
            case 1:
            case 2:
            case 7:
            case 8:
            case 12:
                break;
            case 3:
                if (reg > i)
                    return false;
                break;
            case 4:
                if (value > 1)
                    return false;
                break;
            case 9:
                if (count - i <= 2)
                    return false;
                break;
            case 10:
            case 11:
            case 13:
                if (reg >= count - i - 1)
                    return false;
                break;
            case 14:
                if (value > 1000)
                    return false;
                break;
            default:
                return false;
            }
        }
        code_ = bytes + start;
        count_ = count;
        return true;
    }

    template <typename Backend> bool run(Backend& io) const {
        if (!code_)
            return false;
        uint16_t previous = 0;
        unsigned reads = 0, steps = 0;
        bool mac = false;
        for (unsigned i = 0; i < count_;) {
            if (++steps > 262144)
                return false;
            const auto action = u32(code_ + i * 4), reg = (action >> 16) & 0xfff;
            const auto data = uint16_t(action);
            unsigned next = i + 1;
            switch (action >> 28) {
            case 0:
                if (!io.patch_read(mac, reg, previous))
                    return false;
                ++reads;
                break;
            case 1:
                previous |= data;
                break;
            case 2:
                previous &= data;
                break;
            case 3:
                next = i - reg;
                break;
            case 4:
                mac = data;
                break;
            case 7:
                reads = 0;
                break;
            case 8:
                if (!io.patch_write(mac, reg, data))
                    return false;
                break;
            case 9:
                if (reads == data)
                    ++next;
                break;
            case 10:
                if (previous == data)
                    next += reg;
                break;
            case 11:
                if (previous != data)
                    next += reg;
                break;
            case 12:
                if (!io.patch_write(mac, reg, previous))
                    return false;
                break;
            case 13:
                next += reg;
                break;
            case 14:
                if (!io.delay_ms(data))
                    return false;
                break;
            default:
                return false;
            }
            i = next;
        }
        return true;
    }
};
}

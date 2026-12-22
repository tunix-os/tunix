// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/device_manager.h>
#include <tunix/hardware_info.h>

namespace tunix::devices {
constexpr const char* kinds[]{"", "pci", "usb", "input", "disk", "partition", "policy"};
constexpr const char* filesystems[]{"", "ext2", "ext4", "fat32"};
constexpr const char* transports[]{"unknown", "ahci", "nvme", "usb"};
static_assert(sizeof(kinds) / sizeof(*kinds) == TU_DEV_KIND_END);
static_assert(sizeof(transports) / sizeof(*transports) == TU_DISK_USB + 1);

/// Fixed devfs directories. The lists of members are sized by live devices.
enum class Directory : unsigned { root, pci, usb, input, disk, uuid, partuuid, id, alias, count };
constexpr const char* paths[]{
    "",       "pci/",    "usb/", "input/", "disk/", "disk/by-uuid/", "disk/by-partuuid/",
    "by-id/", "by-name/"};
static_assert(sizeof(paths) / sizeof(*paths) == unsigned(Directory::count));

inline char* decimal(char* out, uint64_t n) {
    char digits[20];
    unsigned length = 0;
    do {
        digits[length++] = char('0' + n % 10);
        n /= 10;
    } while (n);
    while (length)
        *out++ = digits[--length];
    *out = 0;
    return out;
}

/// Disk ordinals and partition numbers use the existing tunix:diskNpN names.
/// USB IDs are inventory identities, independent of xHCI slot recycling.
inline Directory canonical(const tunix_device_record& r, char (&name)[48]) {
    char* out = name;
    auto prefix = [&](const char* text) {
        while (*text)
            *out++ = *text++;
    };
    auto hex = [&](unsigned n, unsigned width) {
        while (width)
            *out++ = "0123456789abcdef"[(n >> (--width * 4)) & 15];
    };
    switch (r.kind) {
    case TU_DEV_PCI:
        hex(r.segment, 4);
        *out++ = ':';
        hex(r.bus, 2);
        *out++ = ':';
        hex(r.slot, 2);
        *out++ = '.';
        hex(r.function, 1);
        *out = 0;
        return Directory::pci;
    case TU_DEV_USB:
        prefix("usb");
        decimal(out, r.source);
        return Directory::usb;
    case TU_DEV_INPUT:
        if (r.flags & TU_DEV_F_PS2) {
            prefix("ps2");
            *out = 0;
        } else {
            prefix("input");
            decimal(out, r.unit);
        }
        return Directory::input;
    case TU_DEV_DISK:
    case TU_DEV_PARTITION:
        prefix("disk");
        out = decimal(out, r.source - 1);
        if (r.kind == TU_DEV_PARTITION) {
            *out++ = 'p';
            decimal(out, r.unit);
        }
        return Directory::root;
    default:
        name[0] = 0;
        return Directory::count;
    }
}

inline bool component(const char* name, size_t limit) {
    if (!*name || (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]))))
        return false;
    for (size_t i = 0; i < limit; ++i) {
        char c = name[i];
        if (!c)
            return true;
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') &&
            c != '-' && c != '_' && c != '.')
            return false;
    }
    return false;
}

inline bool driver_name(const char* name) {
    size_t i = 0;
    for (; i < sizeof(tunix_device_rule::driver) && name[i]; ++i) {
        const char c = name[i];
        if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '-')
            return false;
    }
    if ((i == 3 && !__builtin_memcmp(name, "off", 3)) ||
        (i == 8 && !__builtin_memcmp(name, "embedded", 8)))
        return true;
    return i > 4 && i + sizeof("/usr/libexec/drivers/") <= sizeof(tunix_device_rule::driver) &&
           !__builtin_memcmp(name + i - 4, "-drv", 4);
}
}

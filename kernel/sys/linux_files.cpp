// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "dispatch.hpp"
#include "../proc/user_internal.hpp"
#include "../proc/worker.hpp"
#include <kernel/pty.hpp>
#include <tunix/ioctl.h>
#include <kernel/vfs.hpp>
#include <kernel/user_memory.hpp>
#include <tunix/fs_info.h>
#include <tunix/render_image.h>

namespace kernel::user {
namespace {
// asm-generic/termbits.h. TCGETS ends before the two explicit rates,
// TCGETS2 includes them. The native service uses rate values and different
// c_cc indices even though the flag bits agree.
struct LinuxTermios {
    uint32_t input, output, control, local;
    uint8_t line, cc[19];
    uint32_t input_speed, output_speed;
};

static_assert(sizeof(LinuxTermios) == 44 && __builtin_offsetof(LinuxTermios, input_speed) == 36);
constexpr unsigned cc_index[TU_NCCS] = {4, 2, 3, 6, 5, 11, 0, 1, 10, 8, 9, 15};
constexpr unsigned speeds[] = {0,    50,   75,   110,  134,   150,   200,   300,    600,   1200,
                               1800, 2400, 4800, 9600, 19200, 38400, 57600, 115200, 230400};

uint32_t speed(unsigned rate) {
    for (unsigned i = 0; i < sizeof(speeds) / sizeof(*speeds); ++i)
        if (rate == speeds[i])
            return i < 16 ? i : 0x1000 + i - 15;
    return 0x1000; // BOTHER in termios2
}

bool encode_termios(void* out, size_t offset, const void* data, size_t bytes) {
    if (offset || bytes != sizeof(tunix_termios))
        return false;
    const auto& native = *static_cast<const tunix_termios*>(data);
    auto& wire = *static_cast<LinuxTermios*>(out);
    wire.input = native.c_iflag;
    wire.output = native.c_oflag;
    wire.local = native.c_lflag;
    wire.control = native.c_cflag | speed(native.c_ospeed);
    if (native.c_ispeed != native.c_ospeed)
        wire.control |= speed(native.c_ispeed) << 16;
    wire.input_speed = native.c_ispeed;
    wire.output_speed = native.c_ospeed;
    for (unsigned i = 0; i < TU_NCCS; ++i)
        wire.cc[cc_index[i]] = native.c_cc[i];
    return true;
}

constexpr unsigned tcgets2 = 0x802c542a, tcsets2 = 0x402c542b;
constexpr uint32_t baud = 0x100f;

// Decode Linux's compact CBAUD and CIBAUD fields. BOTHER requires the
// explicit rates carried by termios2. The terminal service validates the
// resulting speeds, mode bits and VMIN/VTIME values as for native clients.
bool rate(unsigned code, uint32_t& value, bool extended) {
    if (code == 0x1000)
        return extended;
    const auto index = code < 16 ? code : 15 + (code & 15);
    if (index >= sizeof(speeds) / sizeof(*speeds))
        return false;
    value = speeds[index];
    return true;
}

bool read_control(void* ptr, size_t offset, void* data, size_t bytes) {
    if (offset || (bytes != sizeof(tunix_termios) && bytes != sizeof(tunix_winsize)))
        return false;
    __builtin_memcpy(data, ptr, bytes);
    return true;
}

long terminal_control(Process& process, vfs::File& file, unsigned command, uintptr_t argument) {
    const auto* tty = terminal::pty::endpoint(file);
    if (!tty || terminal::pty::master(file) || !process.domain->terminal ||
        process.domain->terminal != tty->authority.device_id)
        return -TU_EPERM;
    tunix_termios settings{};
    tunix_winsize size{};
    vfs::Transfer transfer{&settings, nullptr, read_control};
    if (command == TU_TIOCSWINSZ) {
        if (!copy_from(*process.space, &size, argument, sizeof(size)))
            return -TU_EFAULT;
        transfer.context = &size;
    } else if (command != TU_TCFLSH && command != TU_TCXONC) {
        const bool extended = command >= tcsets2;
        if (extended)
            command = TU_TCSETS + (command - tcsets2);
        LinuxTermios input{};
        const auto bytes = extended ? sizeof(input) : __builtin_offsetof(LinuxTermios, input_speed);
        if (!copy_from(*process.space, &input, argument, bytes))
            return -TU_EFAULT;
        if (input.line || !rate(input.control & baud, input.output_speed, extended))
            return -TU_EINVAL;
        const auto input_code = (input.control >> 16) & baud;
        if (!input_code)
            input.input_speed = input.output_speed;
        else if (!rate(input_code, input.input_speed, extended))
            return -TU_EINVAL;
        settings.c_iflag = input.input;
        settings.c_oflag = input.output;
        settings.c_lflag = input.local;
        settings.c_cflag = input.control & ~(baud | (baud << 16));
        settings.c_ispeed = input.input_speed;
        settings.c_ospeed = input.output_speed;
        for (unsigned i = 0; i < TU_NCCS; ++i)
            settings.c_cc[i] = input.cc[cc_index[i]];
    }
    return vfs::ioctl(file, command, transfer, argument);
}
}

long linux_ioctl(Task& task, int fd, unsigned command, uintptr_t argument) {
    constexpr unsigned fioclex = 0x5451, fionclex = 0x5450;
    x86::InterruptFrame request{};
    request.rdi = fd;
    if (command == 0x5421) { // FIONBIO only affects O_NONBLOCK.
        int enabled;
        if (!copy_from(*task.process->space, &enabled, argument, sizeof(enabled)))
            return -TU_EFAULT;
        request.rax = TU_FCNTL;
        request.rsi = TU_F_SETFL;
        if (!confinement::admit(*task.process, request))
            return -TU_EPERM;
        return vfs::set_nonblocking(*task.process->files, fd, enabled);
    }
    if (command == fioclex || command == fionclex) {
        request.rax = TU_FCNTL;
        request.rsi = TU_F_SETFD;
        request.rdx = command == fioclex;
        return dispatch_native(request);
    }
    request.rax = TU_IOCTL;
    request.rsi = command == tcgets2 ? unsigned(TU_TCGETS) : command;
    request.rdx = argument;
    if (command == TU_FIONREAD || command == TU_TIOCGWINSZ || command == TU_RENDER_DESCRIBE ||
        command == TU_RENDER_DESCRIBE_IMAGE || command == TU_RENDER_DERIVE)
        return dispatch_native(request);
    const bool setting = command == TU_TIOCSWINSZ || command == TU_TCFLSH || command == TU_TCXONC ||
                         (command >= TU_TCSETS && command <= TU_TCSETSF) ||
                         (command >= tcsets2 && command <= tcsets2 + 2);
    if (!setting && request.rsi != TU_TCGETS)
        return -TU_ENOTTY;
    auto& process = *task.process;
    // Mutations have a narrower, identity-bound grant. Never forward
    // arbitrary Linux ioctl codes or relax the native confinement gate.
    if (!setting && !confinement::admit(process, request))
        return -TU_EPERM;
    vfs::File* file = nullptr;
    if (auto error = vfs::get(*process.files, fd, TU_RIGHT_IOCTL, file))
        return error;
    if (setting) {
        const auto result = terminal_control(process, *file, command, argument);
        vfs::put(file);
        return result;
    }
    LinuxTermios term{};
    vfs::Transfer transfer{&term, encode_termios, nullptr};
    const auto result = vfs::ioctl(*file, TU_TCGETS, transfer, 0);
    vfs::put(file);
    if (result < 0)
        return result;
    const auto length =
        command == tcgets2 ? sizeof(term) : __builtin_offsetof(LinuxTermios, input_speed);
    return copy_to(*process.space, argument, &term, length) ? 0 : -TU_EFAULT;
}

long copy_linux_stat(Space& space, uintptr_t address, const tunix_stat& value, bool extended) {
    if (extended) {
        // Linux UAPI struct statx. Report only STATX_BASIC_STATS. In
        // particular, an inode change time is not a creation timestamp.
        struct Timestamp {
            int64_t seconds;
            uint32_t nanos, pad;
        };

        struct Statx {
            uint32_t mask, block_size;
            uint64_t attributes;
            uint32_t links, uid, gid;
            uint16_t mode, pad;
            uint64_t inode, size, blocks, attributes_mask;
            Timestamp access, birth, change, modify;
            uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
            uint64_t reserved[14];
        } out{};

        static_assert(sizeof(out) == 256 && __builtin_offsetof(Statx, access) == 64);
        auto major = [](uint64_t dev) {
            return uint32_t((dev >> 8 & 0xfff) | (dev >> 32 & ~0xfffU));
        };
        auto minor = [](uint64_t dev) { return uint32_t((dev & 255) | (dev >> 12 & ~255U)); };
        auto timestamp = [](tunix_timespec t) {
            return Timestamp{t.tv_sec, uint32_t(t.tv_nsec), 0};
        };
        if (value.st_nlink > UINT32_MAX)
            return -TU_EOVERFLOW;
        out.mask = 0x7ff;
        out.block_size = value.st_blksize;
        out.links = value.st_nlink;
        out.uid = value.st_uid;
        out.gid = value.st_gid;
        out.mode = value.st_mode;
        out.inode = value.st_ino;
        out.size = value.st_size;
        out.blocks = value.st_blocks;
        out.access = timestamp(value.st_atim);
        out.change = timestamp(value.st_ctim);
        out.modify = timestamp(value.st_mtim);
        out.rdev_major = major(value.st_rdev);
        out.rdev_minor = minor(value.st_rdev);
        out.dev_major = major(value.st_dev);
        out.dev_minor = minor(value.st_dev);
        return copy_to(space, address, &out, sizeof(out)) ? 0 : -TU_EFAULT;
    }

    // x86-64 Linux struct stat has st_rdev after the three 32-bit
    // attributes. Reserved words must be initialized before copyout.
    struct Stat {
        uint64_t device, inode, links;
        uint32_t mode, uid, gid, padding;
        uint64_t rdev;
        int64_t size, block_size, blocks;
        tunix_timespec access, modify, change;
        uint64_t reserved[3];
    };

    static_assert(sizeof(Stat) == 144 && __builtin_offsetof(Stat, access) == 72);
    const Stat output{value.st_dev,
                      value.st_ino,
                      value.st_nlink,
                      value.st_mode,
                      value.st_uid,
                      value.st_gid,
                      0,
                      value.st_rdev,
                      value.st_size,
                      value.st_blksize,
                      value.st_blocks,
                      value.st_atim,
                      value.st_mtim,
                      value.st_ctim,
                      {}};
    return copy_to(space, address, &output, sizeof(output)) ? 0 : -TU_EFAULT;
}

long copy_linux_dirent(vfs::Transfer& transfer, size_t offset, size_t left,
                       const tunix_dirent& entry) {
    // linux_dirent64 has no padding before d_name. Linux rounds the
    // *whole* variable-size record (including NUL) to sizeof(long).
    struct Record {
        uint64_t ino;
        int64_t cookie;
        uint16_t size;
        uint8_t type;
        char name[TU_NAME_MAX + 1];
    };

    constexpr size_t prefix = __builtin_offsetof(Record, name);
    static_assert(prefix == 19);
    size_t n = 0;
    while (n < sizeof(entry.d_name) && entry.d_name[n])
        ++n;
    if (n == sizeof(entry.d_name))
        return -TU_EIO;
    const size_t bytes = (prefix + n + 1 + 7) & ~size_t(7);
    if (bytes > left)
        return -TU_EINVAL;
    Record record{};
    record.ino = entry.d_ino;
    record.cookie = entry.d_off;
    record.size = uint16_t(bytes);
    record.type = entry.d_type;
    __builtin_memcpy(record.name, entry.d_name, n);
    return transfer.out(transfer.context, offset, &record, bytes) ? long(bytes) : -TU_EFAULT;
}

long copy_linux_statfs(Space& space, uintptr_t address, const tunix_fs_info& info) {
    // statfs64 on x86-64. Unknown backends have no Linux magic number.
    struct Status {
        uint64_t type, block_bytes, blocks, free, available, inodes, free_inodes;
        uint64_t id, name_max, fragment_bytes, flags, spare[4];
    };

    static_assert(sizeof(Status) == 120);
    const auto magic =
        !__builtin_memcmp(info.type, "ext2", 5) || !__builtin_memcmp(info.type, "ext4", 5) ? 0xef53u
        : !__builtin_memcmp(info.type, "fat32", 6)                                         ? 0x4d44u
        : !__builtin_memcmp(info.type, "scratch", 8) ? 0x01021994u
                                                     : 0u;
    const Status status{magic,
                        info.block_bytes,
                        info.blocks,
                        info.blocks_free,
                        info.blocks_available,
                        info.inodes,
                        info.inodes_free,
                        info.filesystem,
                        info.name_max,
                        info.fragment_bytes,
                        info.flags | 0x20u,
                        {}}; // ST_VALID
    return copy_to(space, address, &status, sizeof(status)) ? 0 : -TU_EFAULT;
}
}

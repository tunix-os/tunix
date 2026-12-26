// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "snapshot.hpp"
#include "../proc/user_internal.hpp"
#include "../proc/worker.hpp"
#include <kernel/format.hpp>
#include <kernel/mount_namespace.hpp>
#include <kernel/vfs_nodes.hpp>

// /proc/self describes the opener. A compatibility provider never receives
// another process's VM addresses or an authority to enumerate its handles.
// Files contain immutable, charged snapshots and can outlive the opener.
namespace kernel::user::confinement {
namespace {
using vfs::Dentry;
using vfs::File;
using vfs::Node;
using vfs::snapshots::Snapshot;

enum Key : unsigned { root, link_exe, status, maps, auxiliary, tasks, descriptors };

constexpr const char* names[]{"self", "exe", "status", "maps", "auxv", "task", "fd"};
constexpr size_t count = sizeof(names) / sizeof(*names);
constinit Dentry entries[count]{};
constinit Node nodes[count]{};
constinit vfs::Mount mount{};
SpinLock setup;

long lookup(Dentry& parent, const char* name, vfs::Path& result) {
    if (&parent != entries)
        return -TU_ENOENT;
    for (size_t i = 1; i < count; ++i) {
        const auto* a = name;
        const auto* b = names[i];
        while (*a && *a == *b) {
            ++a;
            ++b;
        }
        if (!*a && !*b) {
            result = vfs::Path(&entries[i]);
            return 0;
        }
    }
    return -TU_ENOENT;
}

long readlink(const Node& node, char* dst, size_t bytes) {
    const auto* caller = current_task();
    const auto* path = caller ? caller->process->space->linux_program : nullptr;
    if (node.device != link_exe || !path)
        return -TU_ENOENT;
    size_t n = 0;
    while (path[n]) {
        if (n == bytes)
            return -TU_ENAMETOOLONG;
        dst[n] = path[n];
        ++n;
    }
    return long(n);
}

struct Text {
    Snapshot& out;
    size_t capacity;

    bool append(char c) {
        if (out.bytes >= capacity)
            return false;
        out.data[out.bytes++] = uint8_t(c);
        return true;
    }

    bool print(const char* fmt, ...) {
        va_list args;
        va_start(args, fmt);
        bool ok = format::write(fmt, args, [&](char ch) { return append(ch); });
        va_end(args);
        return ok;
    }

    bool hex(uint64_t value) {
        for (int k = 60; k >= 0; k -= 4)
            if (!append("0123456789abcdef"[(value >> k) & 15]))
                return false;
        return true;
    }
};

bool mapping(void* raw, const Region& region, bool shared, const char* guest) {
    auto& out = *static_cast<Text*>(raw);
    // Show virtual extents and access, never kernel backing offsets, PFNs,
    // host paths or supervisor-side device/inode numbers.
    if (guest)
        for (const char* c = guest; *c; ++c)
            if (*c == '\n' || *c == '\r')
                guest = nullptr;
    return out.hex(region.begin) && out.append('-') && out.hex(region.end) &&
           out.print(" %c%c%c%c 00000000 00:00 0 %s\n", region.permissions & user::read ? 'r' : '-',
                     region.permissions & user::write ? 'w' : '-',
                     region.permissions & user::execute ? 'x' : '-', shared ? 's' : 'p',
                     region.kind == RegionKind::shadow_stack ? "[shstk]"
                     : guest                                 ? guest
                                                             : "");
}

bool describe(Text& text, Process& p, const security::Credentials& credentials) {
    const auto ids = [&](const char* label, const security::Ids& value) {
        return text.print("%s:\t%u\t%u\t%u\t%u\n", label, uint64_t(value.real),
                          uint64_t(value.effective), uint64_t(value.saved),
                          uint64_t(value.effective));
    };
    uint64_t threads;
    {
        LockedIrq guard(p.tasks_lock);
        threads = p.live_tasks;
    }
    return text.print("Tgid:\t%u\nPid:\t%u\nPPid:\t%u\nThreads:\t%u\n", uint64_t(p.pid),
                      uint64_t(p.pid), uint64_t(parent_id(p)), threads) &&
           ids("Uid", credentials.user) && ids("Gid", credentials.group) &&
           text.print("NoNewPrivs:\t1\nx86_Thread_features:\tshstk\n"
                      "x86_Thread_features_locked:\tshstk\n");
}

bool list_tasks(Snapshot& snapshot, size_t capacity, Process& p) {
    LockedIrq guard(p.tasks_lock);
    for (auto* task = p.tasks; task; task = task->next) {
        if (!__atomic_load_n(&task->visible, __ATOMIC_ACQUIRE))
            continue;
        if (capacity - snapshot.bytes < sizeof(task->tid))
            return false;
        __builtin_memcpy(snapshot.data + snapshot.bytes, &task->tid, sizeof(task->tid));
        snapshot.bytes += sizeof(task->tid);
    }
    return true;
}

long prepare(File& file, unsigned, const security::Credentials& credentials) {
    auto& p = *current_task()->process;
    if (p.space->abi != ExecutionAbi::linux_x86_64)
        return -TU_EPERM;
    auto* snapshot = vfs::snapshots::begin(file);
    if (!snapshot)
        return -TU_ENOMEM;
    if (file.node->device == auxiliary) {
        const auto bytes = p.space->linux_auxv_bytes;
        if (!vfs::snapshots::allocate(*snapshot, bytes))
            return -TU_ENOMEM;
        if (!copy_from(*p.space, snapshot->data, p.space->linux_auxv, bytes))
            return -TU_EFAULT;
        snapshot->bytes = bytes;
        return 0;
    }

    // Never grow storage under a task spinlock or a VM topology lease.
    // Retry from the beginning so the published result is one snapshot.
    size_t capacity = file.node->device == maps ? 4096 : 256;
    for (;;) {
        if (!vfs::snapshots::allocate(*snapshot, capacity))
            return -TU_ENOMEM;
        Text text{*snapshot, capacity};
        if (file.node->device == maps    ? visit_regions(*p.space, &text, mapping)
            : file.node->device == tasks ? list_tasks(*snapshot, capacity, p)
                                         : describe(text, p, credentials))
            return 0;
        if (capacity > SIZE_MAX / 2)
            return -TU_EOVERFLOW;
        capacity *= 2;
    }
}

// Numeric entries enumerate a task or file slot only. No name here can
// duplicate an FD, reopen a file with more rights or target a recycled PID.
long entry(File& file, int64_t cookie, tunix_dirent& output) {
    if (cookie < 0)
        return -TU_EINVAL;
    output = {};
    output.d_reclen = sizeof(output);
    if (cookie < 2 || file.node->device == root) {
        const size_t index = cookie < 2 ? (cookie ? size_t(root) : file.node->device) : cookie - 1;
        if (index >= count)
            return 0;
        const char* name = cookie == 0 ? "." : cookie == 1 ? ".." : names[index];
        for (size_t i = 0; name[i]; ++i)
            output.d_name[i] = name[i];
        output.d_type = (nodes[index].mode & TU_S_IFMT) >> 12;
        output.d_ino = nodes[index].inode;
        output.d_off = cookie + 1;
    } else {
        unsigned value;
        if (file.node->device == tasks) {
            const auto& snapshot = *static_cast<Snapshot*>(file.context);
            if (size_t(cookie - 2) >= snapshot.bytes / sizeof(value))
                return 0;
            __builtin_memcpy(&value, snapshot.data + (cookie - 2) * sizeof(value), sizeof(value));
            output.d_type = TU_S_IFDIR >> 12;
            output.d_off = cookie + 1;
        } else {
            if (uint64_t(cookie - 2) >= vfs::max_descriptors)
                return 0;
            auto& files = *current_task()->process->files;
            LockedIrq guard(files.lock);
            value = files.find(unsigned(cookie - 2), true);
            if (value >= vfs::max_descriptors)
                return 0;
            output.d_type = TU_S_IFLNK >> 12;
            output.d_off = value + 3;
        }
        output.d_ino = (file.node->device << 32) | value;
        unsigned n = 0;
        do {
            output.d_name[n++] = char('0' + value % 10);
            value /= 10;
        } while (value);
        for (unsigned i = 0; i < n / 2; ++i) {
            const auto tmp = output.d_name[i];
            output.d_name[i] = output.d_name[n - i - 1];
            output.d_name[n - i - 1] = tmp;
        }
    }
    return 1;
}

const vfs::Filesystem filesystem{"process", lookup, entry, true, false, nullptr, nullptr, readlink};
constexpr auto files = vfs::snapshots::files(prepare);
constexpr vfs::Operations directories{};
constexpr vfs::Operations task_list{.read = nullptr,
                                    .write = nullptr,
                                    .ioctl = nullptr,
                                    .release = vfs::snapshots::close,
                                    .open_unlocked = prepare};
} // namespace

long mount_self(FsContext& context, const security::Credentials& credentials) {
    vfs::Path covered;
    if (auto error = vfs::namespace_resolve(*context.mounts, context.root, "/proc/self", covered,
                                            &credentials, false, false))
        return error;
    if (covered.view() != context.root.view())
        return -TU_EXDEV;
    {
        LockedIrq guard(setup);
        if (!mount.root) {
            mount = {entries, nullptr, 0x4c585052, &filesystem};
            for (unsigned i = 0; i < count; ++i) {
                const auto mode = i == link_exe ? TU_S_IFLNK | 0777
                                  : (i == tasks || i == root || i == descriptors)
                                      ? TU_S_IFDIR | 0555
                                      : TU_S_IFREG | 0444;
                const auto* ops = i == tasks
                                      ? &task_list
                                      : ((mode & TU_S_IFMT) == TU_S_IFREG ? &files : &directories);
                nodes[i] = {&mount, i + 1, unsigned(mode), i, nullptr, 0, ops};
                entries[i] = {names[i], entries, &nodes[i]};
            }
        }
    }
    vfs::Path publication;
    return vfs::namespace_attach(*context.mounts, covered, vfs::Path(entries), publication,
                                 vfs::mount_readonly | vfs::mount_nodev | vfs::mount_nosuid |
                                     vfs::mount_noexec,
                                 context.root);
}
} // namespace kernel::user::confinement

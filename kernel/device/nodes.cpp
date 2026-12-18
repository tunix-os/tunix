#include "policy.hpp"
#include "../proc/user_internal.hpp"
#include <kernel/device_nodes.hpp>

namespace kernel::devtree {
namespace {
size_t length(const char* value) {
    size_t n = 0;
    while (value[n])
        ++n;
    return n;
}

bool live(uint64_t id) {
    LockedIrq guard(lock);
    const auto* entry = catalog.find(id);
    return entry && !(entry->record.flags & TU_DEV_F_REMOVING);
}

long open(vfs::File& file, unsigned flags) {
    if ((flags & TU_O_ACCMODE) != TU_O_RDONLY ||
        (flags & (TU_O_TRUNC | TU_O_IMAGE | TU_O_IMAGE_SOURCE)))
        return -TU_EACCES;
    // An open is a passive reference only. The storage broker and physical
    // input service remain the only ways to acquire their respective data.
    return live(file.node->device) ? 0 : -TU_ENODEV;
}

long read(vfs::File& file, vfs::Transfer&, size_t) {
    return live(file.node->device) ? -TU_ENOTSUP : -TU_ENODEV;
}

unsigned ready(vfs::File& file) {
    return file.closing() || !live(file.node->device) ? TU_POLLHUP : 0;
}

const vfs::Operations endpoint{.read = read,
                               .write = nullptr,
                               .ioctl = nullptr,
                               .release = nullptr,
                               .ready = ready,
                               .source = [](vfs::File&) { return &events; },
                               .close_last = [](vfs::File&) { wake(); },
                               .open = open};

// The canonical name and by-id path have one inode. Symlinks have their own
// inode and a *relative*, identity-specific target. Concurrent unplug or a
// same-name replacement between readlink and lookup cannot retarget the path.
unsigned link_number(Directory dir) {
    return dir == Directory::alias      ? 1
           : dir == Directory::uuid     ? 2
           : dir == Directory::partuuid ? 3
                                        : 0;
}

uint64_t inode(const Row& row, Directory dir) {
    return uint64_t(dynamic_base) + row.rule.id * 4 + link_number(dir);
}

unsigned type(const Row& row, Directory dir) {
    return link_number(dir) ? TU_S_IFLNK : row.block ? TU_S_IFBLK : TU_S_IFCHR;
}

struct Member {
    vfs::Node node;
    vfs::Dentry entry;
    char name[TU_NAME_MAX + 1], target[sizeof("../../by-id/") + 20];
};
}

long lookup(Directory dir, vfs::Dentry& parent, const char* name, vfs::Path& result,
            const vfs::Operations& link_ops) {
    View view;
    const auto* row = view.get() ? view.get()->lookup(dir, name) : nullptr;
    if (!row || !live(row->rule.id))
        return -TU_ENOENT;
    auto* storage = memory::allocate(sizeof(Member), alignof(Member));
    if (!storage)
        return -TU_ENOMEM;
    auto& m = *new (storage) Member{};
    const auto& rule = row->rule;
    const bool link = link_number(dir);
    __builtin_memcpy(m.name, name, length(name) + 1);
    if (link) {
        const char* prefix = dir == Directory::alias ? "../by-id/" : "../../by-id/";
        auto* p = m.target;
        while (*prefix)
            *p++ = *prefix++;
        tunix::devices::decimal(p, rule.id);
    }
    m.node = {parent.node->mount,
              inode(*row, dir),
              type(*row, dir) | (link ? 0777u : rule.mode),
              link ? 0 : rule.id,
              reinterpret_cast<const uint8_t*>(m.target),
              length(m.target),
              link ? &link_ops : &endpoint,
              rule.uid,
              rule.gid};
    m.node.links = link ? 1 : 2;
    m.entry = {m.name, &parent, &m.node};
    // The dentry owns the initial node reference. The final node release,
    // possibly later than the dentry, retires the allocation and link text.
    m.entry.destroy = [](vfs::Dentry*) {};
    m.node.destroy = [](vfs::Node* n) {
        auto* member = reinterpret_cast<Member*>(n);
        member->~Member();
        memory::deallocate(member);
    };
    vfs::retain(*m.node.mount);
    vfs::retain(parent);
    result = vfs::Path::adopt(&m.entry);
    return 0;
}

long next(Directory dir, int64_t cursor, tunix_dirent& result) {
    View view;
    const auto* image = view.get();
    if (!image)
        return 0;
    const auto id = cursor < dynamic_base ? 1 : uint64_t(cursor - dynamic_base) + 1;
    for (auto i = image->start(id); i < image->rows.size; ++i) {
        const auto& row = image->rows[i];
        const auto* name = row.name(dir);
        if (!*name || !live(row.rule.id))
            continue;
        if (row.rule.id > INT64_MAX - dynamic_base)
            return -TU_EOVERFLOW;
        result = {};
        result.d_ino = inode(row, dir);
        result.d_off = dynamic_base + row.rule.id;
        result.d_reclen = sizeof(result);
        result.d_type = type(row, dir) >> 12;
        __builtin_memcpy(result.d_name, name, length(name) + 1);
        return 1;
    }
    return 0;
}

long from_fd(user::Process& p, int fd, uintptr_t output) {
    vfs::File* file;
    if (auto error = vfs::get(*p.files, fd, TU_RIGHT_READ | TU_RIGHT_STAT, file))
        return error;
    tunix_device_record record{};
    if (file->operations == &endpoint) {
        LockedIrq guard(lock);
        const auto* item = catalog.find(file->node->device);
        if (item && !(item->record.flags & TU_DEV_F_REMOVING))
            record = item->record;
    }
    vfs::put(file);
    if (!record.id)
        return -TU_ENODEV;
    return user::copy_to(*p.space, output, &record, sizeof(record)) ? 0 : -TU_EFAULT;
}
}

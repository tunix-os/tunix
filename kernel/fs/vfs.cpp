#include <kernel/vfs.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/vfs_namespace.hpp>
#include <kernel/terminal.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/preempt.hpp>
#include <new>

extern "C" const uint8_t tunix_init_start[], tunix_init_end[], tunix_child_start[],
    tunix_child_end[], tunix_keytest_start[], tunix_keytest_end[], tunix_ldso_start[],
    tunix_ldso_end[], tunix_testso_start[], tunix_testso_end[], tunix_service_demo_start[],
    tunix_service_demo_end[], tunix_edu_driver_start[], tunix_edu_driver_end[],
    tunix_nic_driver_start[], tunix_nic_driver_end[], tunix_nic_info_start[], tunix_nic_info_end[];

#if TUNIX_BASH
extern "C" const uint8_t tunix_bash_start[], tunix_bash_end[];
#endif

namespace kernel::vfs {

namespace {
// Bootstrap nodes are published once, before init starts. Their table is
// immutable; the common topology lease still protects temporary mount covers.
constinit Node nodes[19 + TUNIX_BASH]{};
constinit Dentry dentries[19 + TUNIX_BASH]{};
Mount root_mount{}, dev_mount{};
bool initialized;

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

size_t length(const char* text) {
    size_t size = 0;
    while (text[size])
        ++size;
    return size;
}

template <class T> T* make() {
    auto* storage = memory::allocate(sizeof(T), alignof(T));
    return storage ? new (storage) T : nullptr;
}

// Atomic across distinct descriptor tables sharing one open description.
bool add_slot(File& file) {
    auto state = __atomic_load_n(&file.slots, __ATOMIC_ACQUIRE);
    for (;;) {
        if (state >= (1ull << 63) - 1) {
            return false;
        }
        if (__atomic_compare_exchange_n(&file.slots, &state, state + 1, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
}

void drop_slot(File* file) {
    if (!file) {
        return;
    }
    auto state = __atomic_load_n(&file->slots, __ATOMIC_ACQUIRE);
    for (;;) {
        if (!state || (state >> 63)) {
            debug::panic("vfs", "invalid descriptor slot ownership");
        }
        const auto next = state == 1 && file->operations->close_last ? 1ull << 63 : state - 1;
        if (__atomic_compare_exchange_n(&file->slots, &state, next, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            return;
        }
    }
}

void copy_slot(File& file) {
    // Source descriptor is pinned under its table lock: its count cannot be zero.
    if (!add_slot(file)) {
        debug::panic("vfs", "copying a closed descriptor");
    }
}

void retain_file(File& file) {
    __atomic_add_fetch(&file.references, 1u, __ATOMIC_RELAXED);
}

long regular_read(File& file, Transfer& transfer, size_t bytes) {
    int64_t position;
    if (!position_begin(file, position))
        return -TU_EINTR;
    const auto offset = uint64_t(position);
    const auto available = offset < file.node->bytes ? file.node->bytes - offset : 0;
    const auto count = bytes < available ? bytes : available;
    const bool copied =
        !count || transfer.out(transfer.context, 0, file.node->data + offset, count);
    if (copied)
        position += int64_t(count);
    position_end(file, position);
    return copied ? long(count) : -TU_EFAULT;
}

long null_read(File&, Transfer&, size_t) {
    return 0;
}

long zero_read(File&, Transfer& transfer, size_t bytes) {
    const uint8_t zeros[256]{};
    size_t done = 0;
    while (done < bytes) {
        const auto count = bytes - done < sizeof(zeros) ? bytes - done : sizeof(zeros);
        if (!transfer.out(transfer.context, done, zeros, count))
            return done ? long(done) : -TU_EFAULT;
        done += count;
        if (thread::interruption_pending())
            break;
    }
    return long(done);
}

long discard(File&, Transfer&, size_t bytes) {
    return long(bytes);
}

long tty_read(File& file, Transfer& transfer, size_t bytes) {
    return terminal::read(transfer, bytes,
                          __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK);
}

long tty_write(File&, Transfer& transfer, size_t bytes) {
    return terminal::write(transfer, bytes);
}

long tty_ioctl(File&, uint64_t command, Transfer& transfer, uint64_t argument) {
    return terminal::ioctl(command, transfer, argument);
}

long image_read(File& file, Transfer& transfer, size_t bytes) {
    auto& image = *static_cast<Image*>(file.context);
    int64_t position;
    if (!position_begin(file, position))
        return -TU_EINTR;
    const auto available =
        uint64_t(position) < image.size() ? image.size() - uint64_t(position) : 0;
    const auto count = bytes < available ? bytes : available;
    const bool copied = !count || transfer.out(transfer.context, 0, image.data() + position, count);
    position_end(file, copied ? position + int64_t(count) : position);
    return copied ? long(count) : -TU_EFAULT;
}

const Operations image_ops{image_read, nullptr, nullptr, [](File& file) {
                               auto* image = static_cast<Image*>(file.context);
                               image->~Image();
                               memory::deallocate(image);
                           }};

const Operations regular_ops{regular_read, nullptr, nullptr, nullptr};
const Operations directory_ops{};
const Operations null_ops{null_read, discard, nullptr, nullptr};
const Operations zero_ops{zero_read, discard, nullptr, nullptr};

unsigned tty_ready(File& file) {
    const auto mode = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE;
    const unsigned allowed =
        (mode != TU_O_WRONLY ? TU_POLLIN : 0) | (mode != TU_O_RDONLY ? TU_POLLOUT : 0);
    return terminal::readiness() & allowed;
}

ipc::PollSource* tty_source(File&) {
    return terminal::poll_source();
}

const Operations tty_ops{tty_read, tty_write, tty_ioctl, nullptr, tty_ready, tty_source};

Dentry* follow_mount(Dentry* entry) {
    return entry->mounted ? entry->mounted->root : entry;
}

Dentry* parent_of(Dentry& entry) {
    const auto& mount = *entry.node->mount;
    return mount.root == &entry && mount.covered && mount.attached ? mount.covered->parent
                                                                   : entry.parent;
}

long immutable_lookup(Dentry& directory, const char* name, Path& result) {
    for (auto& entry : dentries)
        if (entry.name && &entry != &directory && entry.parent == &directory &&
            equal(entry.name, name)) {
            result = Path(&entry);
            return 0;
        }
    return -TU_ENOENT;
}

long immutable_entry_path(Dentry& directory, int64_t index, Path& result, const char*& name) {
    if (index < 0)
        return -TU_EINVAL;
    if (index < 2) {
        result = Path(index ? parent_of(directory) : &directory);
        name = index ? ".." : ".";
        return 1;
    }
    index -= 2;
    for (auto& entry : dentries)
        if (entry.name && &entry != &directory && entry.parent == &directory) {
            if (!index--) {
                result = Path(follow_mount(&entry));
                name = entry.name;
                return 1;
            }
        }
    return 0;
}

long immutable_entry(File& file, int64_t index, tunix_dirent& output) {
    auto& directory = *file.entry;
    Path child;
    const char* name;
    const auto result = immutable_entry_path(directory, index, child, name);
    if (result <= 0)
        return result;
    output = {};
    output.d_ino = child->node->inode;
    output.d_off = index + 1;
    output.d_reclen = sizeof(output);
    output.d_type = (child->node->mode & TU_S_IFMT) >> 12;
    for (unsigned i = 0; name[i] && i < sizeof(output.d_name) - 1; ++i)
        output.d_name[i] = name[i];
    return 1;
}

const Filesystem embedded_fs{"embedded", immutable_lookup, immutable_entry, false, true};
const Filesystem dev_fs{"devfs", immutable_lookup, immutable_entry, false, true};

struct Device {
    const char* name;
    uint32_t major, minor;
    const Operations* operations;
};

const Device devices[] = {{"console", 5, 1, &tty_ops},
                          {"tty0", 4, 0, &tty_ops},
                          {"null", 1, 3, &null_ops},
                          {"zero", 1, 5, &zero_ops}};

File* new_file(Dentry& entry, unsigned flags) {
    auto* file = make<File>();
    if (file) {
        file->entry = Path(&entry);
        file->node = entry.node;
        file->operations = entry.node->operations;
        file->flags = flags & (TU_O_ACCMODE | TU_O_NONBLOCK | TU_O_APPEND);
    }
    return file;
}

// Prepare storage outside the IRQ-masked table lock. Readers retain file pins,
// never slot pointers, so the displaced array can be freed after publication.
long reserve(Files& files, unsigned needed) {
    if (needed > max_descriptors)
        return -TU_EMFILE;
    unsigned capacity = initial_descriptors;
    while (capacity < needed)
        capacity *= 2;
    {
        LockedIrq guard(files.lock);
        if (files.capacity >= needed)
            return 0;
    }
    auto* prepared = static_cast<Descriptor*>(
        memory::allocate(sizeof(Descriptor) * capacity, alignof(Descriptor)));
    if (!prepared)
        return -TU_ENOMEM;
    for (unsigned i = 0; i < capacity; ++i)
        new (prepared + i) Descriptor{};
    Descriptor* retired = nullptr;
    {
        LockedIrq guard(files.lock);
        if (files.capacity < needed) {
            for (unsigned i = 0; i < files.capacity; ++i)
                prepared[i] = files.entries[i];
            retired = files.entries == files.initial ? nullptr : files.entries;
            files.entries = prepared;
            files.capacity = capacity;
            prepared = nullptr;
        }
    }
    // Moving slots transfers their references; neither array release drops them.
    memory::deallocate(retired);
    memory::deallocate(prepared);
    return 0;
}

long install(Files& files, File* file, bool cloexec) {
    for (;;) {
        unsigned needed;
        {
            LockedIrq guard(files.lock);
            for (unsigned i = 0; i < files.capacity; ++i) {
                if (files.entries[i].file || files.entries[i].reserved)
                    continue;
                if (!add_slot(*file)) {
                    return -TU_EBADF;
                }
                files.entries[i] = {file, TU_RIGHT_ALL,
                                    cloexec || file->operations->mandatory_cloexec};
                return i;
            }
            needed = files.capacity + 1;
        }
        const auto error = reserve(files, needed);
        if (error)
            return error;
    }
}
}

bool initialize() {
    if (initialized)
        return false;
    root_mount = {&dentries[0], nullptr, 1, &embedded_fs};
    dev_mount = {&dentries[2], &dentries[10], 2, &dev_fs};
    auto directory_node = [](unsigned index, const char* name, unsigned parent, Mount& mount,
                             uint64_t inode) {
        nodes[index] = {&mount, inode, TU_S_IFDIR | 0555, 0, nullptr, 0, &directory_ops};
        dentries[index] = {name, &dentries[parent], &nodes[index]};
    };
    directory_node(0, "", 0, root_mount, 1);
    directory_node(1, "bin", 0, root_mount, 2);
    directory_node(10, "dev", 0, root_mount, 6);
    directory_node(2, "dev", 2, dev_mount, 1);
    dentries[10].mounted = &dev_mount;

    struct Image {
        const char* name;
        const uint8_t* begin;
        const uint8_t* end;
    };

    const Image images[] = {{"init", tunix_init_start, tunix_init_end},
                            {"child", tunix_child_start, tunix_child_end},
                            {"keytest", tunix_keytest_start, tunix_keytest_end}};
    for (unsigned i = 0; i < 3; ++i) {
        nodes[3 + i] = {&root_mount, 3 + i,           TU_S_IFREG | 0555,
                        0,           images[i].begin, size_t(images[i].end - images[i].begin),
                        &regular_ops};
        dentries[3 + i] = {images[i].name, &dentries[1], &nodes[3 + i]};
    }
    for (unsigned i = 0; i < 4; ++i) {
        const auto& device = devices[i];
        nodes[6 + i] = {&dev_mount,
                        2 + i,
                        TU_S_IFCHR | (i < 2 ? 0600u : 0666u),
                        (uint64_t(device.major) << 32) | device.minor,
                        nullptr,
                        0,
                        device.operations};
        dentries[6 + i] = {device.name, &dentries[2], &nodes[6 + i]};
    }
    directory_node(11, "lib", 0, root_mount, 20);
    nodes[12] = {&root_mount,       21,
                 TU_S_IFREG | 0555, 0,
                 tunix_ldso_start,  size_t(tunix_ldso_end - tunix_ldso_start),
                 &regular_ops};
    dentries[12] = {"ld-tunix.so", &dentries[11], &nodes[12]};
    nodes[13] = {&root_mount,        22,
                 TU_S_IFREG | 0555,  0,
                 tunix_testso_start, size_t(tunix_testso_end - tunix_testso_start),
                 &regular_ops};
    dentries[13] = {"libtest.so", &dentries[11], &nodes[13]};
#if TUNIX_BASH
    nodes[14] = {&root_mount,       23,
                 TU_S_IFREG | 0555, 0,
                 tunix_bash_start,  size_t(tunix_bash_end - tunix_bash_start),
                 &regular_ops};
    dentries[14] = {"bash", &dentries[1], &nodes[14]};
#endif
    constexpr unsigned demo = 14 + TUNIX_BASH;
    nodes[demo] = {&root_mount,
                   24,
                   TU_S_IFREG | 0555,
                   0,
                   tunix_service_demo_start,
                   size_t(tunix_service_demo_end - tunix_service_demo_start),
                   &regular_ops};
    dentries[demo] = {"service-demo", &dentries[1], &nodes[demo]};
    constexpr unsigned driver = 15 + TUNIX_BASH;
    nodes[driver] = {&root_mount,
                     25,
                     TU_S_IFREG | 0555,
                     0,
                     tunix_edu_driver_start,
                     size_t(tunix_edu_driver_end - tunix_edu_driver_start),
                     &regular_ops};
    dentries[driver] = {"edu-driver", &dentries[1], &nodes[driver]};
    constexpr unsigned nic = 16 + TUNIX_BASH;
    nodes[nic] = {&root_mount,
                  26,
                  TU_S_IFREG | 0555,
                  0,
                  tunix_nic_driver_start,
                  size_t(tunix_nic_driver_end - tunix_nic_driver_start),
                  &regular_ops};
    dentries[nic] = {"nic-driver", &dentries[1], &nodes[nic]};
    constexpr unsigned info = 17 + TUNIX_BASH;
    nodes[info] = {&root_mount,          27,
                   TU_S_IFREG | 0555,    0,
                   tunix_nic_info_start, size_t(tunix_nic_info_end - tunix_nic_info_start),
                   &regular_ops};
    dentries[info] = {"nic-info", &dentries[1], &nodes[info]};
    directory_node(18 + TUNIX_BASH, "mnt", 0, root_mount, 28);
    if (!initialize_images())
        return false;
    initialized = true;
    return true;
}

Path root() {
    return Path(initialized ? &dentries[0] : nullptr);
}

bool directory(const Node& node) {
    return (node.mode & TU_S_IFMT) == TU_S_IFDIR;
}

bool directory(const Dentry& entry) {
    return directory(*entry.node);
}

bool permitted(const Node& node, const security::Credentials& credentials, unsigned access) {
    if (node.mount->filesystem->authorize)
        return node.mount->filesystem->authorize(node, credentials, access);
    tunix_stat metadata;
    stat(node, metadata);
    return credentials.allows(metadata.st_mode, metadata.st_uid, metadata.st_gid, access);
}

long resolve(const Path& base, const char* name, Path& result,
             const security::Credentials* credentials, bool confined, bool follow_final) {
    NamespaceRead topology;
    if (!name || !*name)
        return -TU_ENOENT;
    size_t total = 0;
    while (total < TU_PATH_MAX && name[total])
        ++total;
    if (total == TU_PATH_MAX)
        return -TU_ENAMETOOLONG;
    if (confined && *name == '/')
        return -TU_EPERM;

    // Allocate expansion buffers only on the first link. Alternating buffers
    // keep unread suffixes stable while composing the next bounded pathname.
    struct Expansion {
        char* buffers = nullptr;

        ~Expansion() {
            memory::deallocate(buffers);
        }
    } expansion;

    unsigned links = 0;
    auto node = *name == '/' ? root() : base;
    if (!node)
        return -TU_ENOENT;
    while (*name) {
        if (!directory(*node))
            return -TU_ENOTDIR;
        if (credentials && !permitted(*node->node, *credentials, 1))
            return -TU_EACCES;
        while (*name == '/')
            ++name;
        if (!*name)
            break;
        char component[TU_NAME_MAX + 1];
        unsigned used = 0;
        while (*name && *name != '/') {
            if (used == sizeof(component) - 1)
                return -TU_ENAMETOOLONG;
            component[used++] = *name++;
        }
        component[used] = 0;
        if (equal(component, "."))
            continue;
        if (equal(component, "..")) {
            if (confined)
                return -TU_EPERM;
            node = Path(parent_of(*node));
            continue;
        }
        Path child;
        const auto error = node->node->mount->filesystem->lookup(*node, component, child);
        if (error)
            return error;
        if (!child)
            return -TU_EIO;
        child = Path(follow_mount(child.get()));
        const auto type = child->node->mode & TU_S_IFMT;
        if (type == TU_S_IFLNK && (follow_final || *name)) {
            if (++links > 40)
                return -TU_ELOOP;
            auto readlink = child->node->mount->filesystem->readlink;
            if (!readlink)
                return -TU_EIO;
            if (!expansion.buffers) {
                expansion.buffers = static_cast<char*>(memory::allocate(2 * TU_PATH_MAX, 1));
                if (!expansion.buffers)
                    return -TU_ENOMEM;
            }
            char* expanded = expansion.buffers + ((links & 1) ? 0 : TU_PATH_MAX);
            const auto bytes = readlink(*child->node, expanded, TU_PATH_MAX - 1);
            if (bytes < 0)
                return bytes;
            if (!bytes || bytes >= TU_PATH_MAX)
                return -TU_EIO;
            for (long i = 0; i < bytes; ++i)
                if (!expanded[i])
                    return -TU_EIO;
            size_t used = size_t(bytes);
            while (*name) {
                if (used == TU_PATH_MAX - 1)
                    return -TU_ENAMETOOLONG;
                expanded[used++] = *name++;
            }
            expanded[used] = 0;
            if (expanded[0] == '/') {
                if (confined)
                    return -TU_EPERM;
                node = root();
            }
            // Relative targets start in the containing directory. The ordinary
            // component loop applies search permissions and confinement again.
            name = expanded;
            continue;
        }
        if (type != TU_S_IFREG && type != TU_S_IFDIR && type != TU_S_IFCHR && type != TU_S_IFLNK)
            return -TU_ENOTSUP;
        node = static_cast<Path&&>(child);
    }
    result = node;
    return 0;
}

long path(Dentry& node, char* output, size_t capacity) {
    NamespaceRead topology;
    if (!output || !capacity)
        return -TU_ERANGE;
    const auto limit = capacity < TU_PATH_MAX ? capacity : TU_PATH_MAX;
    size_t cursor = limit - 1;
    output[cursor] = 0;
    auto root_path = root();
    for (auto* part = &node; part != root_path.get(); part = parent_of(*part)) {
        if (!__atomic_load_n(&part->linked, __ATOMIC_ACQUIRE))
            return -TU_ENOENT;
        const auto& mount = *part->node->mount;
        const auto* visible_name = mount.root == part && mount.covered && mount.attached
                                       ? mount.covered->name
                                       : part->name;
        const auto count = length(visible_name);
        if (!parent_of(*part) || parent_of(*part) == part)
            return -TU_ENOENT; // A detached filesystem root has no global path.
        if (count + 1 > cursor)
            return capacity < TU_PATH_MAX ? -TU_ERANGE : -TU_ENAMETOOLONG;
        cursor -= count;
        for (size_t i = 0; i < count; ++i)
            output[cursor + i] = visible_name[i];
        output[--cursor] = '/';
    }
    if (cursor == limit - 1) {
        if (!cursor)
            return -TU_ERANGE;
        output[--cursor] = '/';
    }
    const auto bytes = limit - cursor;
    for (size_t i = 0; i < bytes; ++i)
        output[i] = output[cursor + i];
    return long(bytes);
}

long image(const Path& base, const char* name, Image& output,
           const security::Credentials* credentials) {
    Path entry;
    const auto error = resolve(base, name, entry, credentials);
    if (error)
        return error;
    auto* node = entry->node;
    if ((node->mode & TU_S_IFMT) != TU_S_IFREG || !(node->mode & 0111) ||
        (credentials && !permitted(*node, *credentials, 1)))
        return -TU_EACCES;
    if (node->mount->filesystem == &embedded_fs) {
        // Exact embedded addresses preserve build-authenticated role identity.
        output = Image(node->data, node->data + node->bytes);
        return 0;
    }
    return snapshot(entry, credentials ? credentials->user.effective : 0, output);
}

void stat(const Node& node, tunix_stat& output) {
    if (node.metadata_lock && !node.metadata_lock->lock())
        debug::panic("vfs", "invalid inode snapshot context");
    output = {};
    output.st_dev = node.mount->device;
    output.st_ino = node.inode;
    output.st_mode = node.mode;
    output.st_uid = node.uid;
    output.st_gid = node.gid;
    output.st_nlink = node.metadata_lock ? node.links : directory(node) ? 2 : 1;
    output.st_rdev = node.device;
    output.st_size = int64_t(node.bytes);
    output.st_blksize = 4096;
    output.st_blocks = int64_t((node.bytes + 511) / 512);
    if (node.mount->filesystem->metadata)
        node.mount->filesystem->metadata(node, output);
    if (node.metadata_lock)
        node.metadata_lock->unlock();
}

void stat(const Dentry& entry, tunix_stat& output) {
    stat(*entry.node, output);
}

Files* create_files() {
    return make<Files>();
}

Files* copy_files(Files& source) {
    auto* result = create_files();
    if (!result)
        return nullptr;
    for (;;) {
        unsigned needed;
        {
            LockedIrq guard(source.lock);
            needed = source.capacity;
            if (result->capacity >= needed) {
                for (unsigned i = 0; i < needed; ++i) {
                    result->entries[i] =
                        source.entries[i].reserved ? Descriptor{} : source.entries[i];
                    if (result->entries[i].file) {
                        copy_slot(*result->entries[i].file);
                        retain_file(*result->entries[i].file);
                    }
                }
                return result;
            }
        }
        // Source growth can race preparation; retry the snapshot under its lock.
        if (reserve(*result, needed)) {
            release(result);
            return nullptr;
        }
    }
}

void retain(Files& files) {
    __atomic_add_fetch(&files.references, 1u, __ATOMIC_RELAXED);
}

void put(File* file) {
    if (!file) {
        return;
    }
    if (file->closing() && !__atomic_exchange_n(&file->close_notified, true, __ATOMIC_ACQ_REL)) {
        file->operations->close_last(*file);
    }
    if (__atomic_sub_fetch(&file->references, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    if (file->operations->release)
        file->operations->release(*file);
    file->~File();
    memory::deallocate(file);
}

void release(Files* files) {
    if (!files || __atomic_sub_fetch(&files->references, 1u, __ATOMIC_ACQ_REL))
        return;
    for (unsigned i = 0; i < files->capacity; ++i) {
        drop_slot(files->entries[i].file);
        put(files->entries[i].file);
    }
    if (files->entries != files->initial)
        memory::deallocate(files->entries);
    memory::deallocate(files);
}

bool attach_console(Files& files) {
    return open(files, root(), "/dev/console", TU_O_RDONLY) == 0 &&
           open(files, root(), "/dev/console", TU_O_WRONLY) == 1 &&
           open(files, root(), "/dev/console", TU_O_WRONLY) == 2;
}

long install_pair(Files& files, File& first, File& second, bool cloexec, Transfer& transfer) {
    int slots[2];
    for (;;) {
        unsigned found = 0, needed;
        {
            LockedIrq guard(files.lock);
            for (unsigned i = 0; i < files.capacity && found < 2; ++i)
                if (!files.entries[i].file && !files.entries[i].reserved)
                    slots[found++] = int(i);
            if (found == 2) {
                for (auto slot : slots)
                    files.entries[slot].reserved = true;
                break;
            }
            needed = files.capacity + 1;
        }
        const auto error = reserve(files, needed);
        if (error)
            return error;
    }
    bool copied = transfer.out(transfer.context, 0, slots, sizeof(slots));
    {
        LockedIrq guard(files.lock);
        if (copied) {
            const bool first_added = add_slot(first);
            copied = first_added && add_slot(second);
            if (first_added && !copied) {
                drop_slot(&first);
            }
        }
        if (copied) {
            retain_file(first);
            retain_file(second);
            files.entries[slots[0]] = {&first, TU_RIGHT_ALL,
                                       cloexec || first.operations->mandatory_cloexec};
            files.entries[slots[1]] = {&second, TU_RIGHT_ALL,
                                       cloexec || second.operations->mandatory_cloexec};
        } else {
            for (auto slot : slots)
                files.entries[slot] = {};
        }
    }
    return copied ? 0 : -TU_EFAULT;
}

long install_reference(Files& files, File& file, bool cloexec) {
    retain_file(file);
    const auto result = install(files, &file, cloexec);
    if (result < 0)
        put(&file);
    return result;
}

long pin_description(Files& files, int fd, uint64_t rights, Descriptor& result) {
    result = {};
    LockedIrq guard(files.lock);
    if (fd < 0 || unsigned(fd) >= files.capacity || !files.entries[fd].file)
        return -TU_EBADF;
    const auto& entry = files.entries[fd];
    if (rights & ~entry.rights)
        return -TU_EPERM;
    result = entry;
    retain_file(*result.file);
    return 0;
}

long get_transfer(Files& files, int fd, Descriptor& result) {
    result = {};
    LockedIrq guard(files.lock);
    if (fd < 0 || unsigned(fd) >= files.capacity || !files.entries[fd].file)
        return -TU_EBADF;
    const auto& entry = files.entries[fd];
    if (!(entry.rights & TU_RIGHT_TRANSFER))
        return -TU_EPERM;
    // Immutable namespace files and audited leaf objects cannot form FD cycles.
    // Anonymous IPC endpoints would introduce cycles requiring a collector.
    if (!entry.file->node && !entry.file->operations->transferable)
        return -TU_ENOTSUP;
    result = entry;
    result.reserved = result.close_on_exec = false;
    retain_file(*result.file);
    return 0;
}

long install_received(Files& files, const Descriptor* descriptions, unsigned count, bool cloexec,
                      bool (*copyout)(void*, const int*, unsigned), void* context) {
    if (count > max_transfer_descriptors)
        return -TU_EINVAL;
    int slots[max_transfer_descriptors];
    unsigned found;
    for (;;) {
        unsigned needed;
        {
            LockedIrq guard(files.lock);
            found = 0;
            for (unsigned i = 0; i < files.capacity && found < count; ++i)
                if (!files.entries[i].file && !files.entries[i].reserved)
                    slots[found++] = int(i);
            if (found == count || files.capacity == max_descriptors) {
                for (unsigned i = 0; i < found; ++i)
                    files.entries[slots[i]].reserved = true;
                break;
            }
            needed = files.capacity + 1;
        }
        const auto error = reserve(files, needed);
        if (error)
            return error;
    }
    bool copied = copyout(context, slots, found);
    {
        LockedIrq guard(files.lock);
        unsigned added = 0;
        if (copied) {
            while (added < found && add_slot(*descriptions[added].file)) {
                ++added;
            }
            if (added != found) {
                while (added) {
                    drop_slot(descriptions[--added].file);
                }
                copied = false;
            }
        }
        for (unsigned i = 0; i < found; ++i) {
            if (copied) {
                retain_file(*descriptions[i].file);
                files.entries[slots[i]] = {descriptions[i].file, descriptions[i].rights,
                                           cloexec ||
                                               descriptions[i].file->operations->mandatory_cloexec};
            } else {
                files.entries[slots[i]] = {};
            }
        }
    }
    return copied ? long(found) : -TU_EFAULT;
}

long reserve_descriptors(Files& files, unsigned count, Reservation& result) {
    if (!count || count > max_transfer_descriptors || result.count) {
        return -TU_EINVAL;
    }
    for (;;) {
        unsigned needed;
        {
            LockedIrq guard(files.lock);
            unsigned found = 0;
            for (unsigned i = 0; i < files.capacity && found < count; ++i) {
                if (!files.entries[i].file && !files.entries[i].reserved) {
                    result.slots[found++] = int(i);
                }
            }
            if (found == count) {
                for (unsigned i = 0; i < count; ++i) {
                    files.entries[result.slots[i]].reserved = true;
                }
                result.count = count;
                return 0;
            }
            if (files.capacity == max_descriptors) {
                return -TU_EMFILE;
            }
            needed = files.capacity + 1;
        }
        const auto error = reserve(files, needed);
        if (error) {
            return error;
        }
    }
}

bool commit_descriptors(Files& files, Reservation& reservation, const Descriptor* entries,
                        const File* admission) {
    LockedIrq guard(files.lock);
    if (admission && admission->closing()) {
        return false;
    }
    unsigned added = 0;
    while (added < reservation.count && add_slot(*entries[added].file)) {
        ++added;
    }
    if (added != reservation.count) {
        while (added) {
            drop_slot(entries[--added].file);
        }
        return false;
    }
    for (unsigned i = 0; i < reservation.count; ++i) {
        auto& target = files.entries[reservation.slots[i]];
        if (!target.reserved || target.file) {
            debug::panic("vfs", "lost descriptor reservation");
        }
        target = entries[i];
        target.reserved = false;
        target.close_on_exec |= target.file->operations->mandatory_cloexec;
        retain_file(*target.file);
    }
    reservation.count = 0;
    return true;
}

void cancel_descriptors(Files& files, Reservation& reservation) {
    LockedIrq guard(files.lock);
    for (unsigned i = 0; i < reservation.count; ++i) {
        auto& target = files.entries[reservation.slots[i]];
        if (!target.reserved || target.file) {
            debug::panic("vfs", "lost descriptor reservation");
        }
        target = {};
    }
    reservation.count = 0;
}

unsigned ready(File& file) {
    if (file.operations->ready)
        return file.operations->ready(file);
    const auto access = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE;
    return (access != TU_O_WRONLY ? TU_POLLIN : 0) | (access != TU_O_RDONLY ? TU_POLLOUT : 0);
}

void stat(File& file, tunix_stat& output) {
    if (file.node)
        stat(*file.node, output);
    else {
        output = {};
        if (file.operations->stat)
            file.operations->stat(file, output);
    }
}

long get(Files& files, int fd, uint64_t required, File*& result) {
    result = nullptr;
    LockedIrq guard(files.lock);
    if (fd < 0 || unsigned(fd) >= files.capacity || !files.entries[fd].file)
        return -TU_EBADF;
    const auto& entry = files.entries[fd];
    if (required & ~entry.rights)
        return -TU_EPERM;
    retain_file(*entry.file);
    result = entry.file;
    return 0;
}

long rights_get(Files& files, int fd, uint64_t& result) {
    LockedIrq guard(files.lock);
    if (fd < 0 || unsigned(fd) >= files.capacity || !files.entries[fd].file)
        return -TU_EBADF;
    result = files.entries[fd].rights;
    return 0;
}

long rights_limit(Files& files, int fd, uint64_t rights) {
    if (rights & ~uint64_t(TU_RIGHT_ALL))
        return -TU_EINVAL;
    LockedIrq guard(files.lock);
    if (fd < 0 || unsigned(fd) >= files.capacity || !files.entries[fd].file)
        return -TU_EBADF;
    auto& entry = files.entries[fd];
    if (rights & ~entry.rights)
        return -TU_EPERM;
    entry.rights = rights;
    return 0;
}

long open(Files& files, const Path& base, const char* name, unsigned flags,
          const security::Credentials* credentials, bool confined) {
    constexpr unsigned allowed = TU_O_ACCMODE | TU_O_NONBLOCK | TU_O_APPEND | TU_O_DIRECTORY |
                                 TU_O_CLOEXEC | TU_O_CREAT | TU_O_EXCL | TU_O_TRUNC |
                                 TU_O_NOFOLLOW | TU_O_IMAGE;
    if (flags & ~allowed || (flags & TU_O_ACCMODE) == TU_O_ACCMODE)
        return -TU_EINVAL;
    if ((flags & TU_O_IMAGE) && (flags & (TU_O_ACCMODE | TU_O_CREAT | TU_O_EXCL | TU_O_TRUNC |
                                          TU_O_APPEND | TU_O_DIRECTORY)))
        return -TU_EINVAL;
    Path node;
    const bool exclusive = (flags & (TU_O_CREAT | TU_O_EXCL)) == (TU_O_CREAT | TU_O_EXCL);
    const auto error =
        resolve(base, name, node, credentials, confined, !exclusive && !(flags & TU_O_NOFOLLOW));
    if (error)
        return error == -TU_ENOENT && (flags & TU_O_CREAT) ? -TU_EROFS : error;
    // Existing device nodes need no namespace mutation for fopen("w").
    // Exclusive creation still fails, and immutable regular data cannot truncate.
    if (exclusive)
        return -TU_EEXIST;
    if ((node->node->mode & TU_S_IFMT) == TU_S_IFLNK)
        return -TU_ELOOP;
    if ((flags & TU_O_DIRECTORY) && !directory(*node))
        return -TU_ENOTDIR;
    if (directory(*node) &&
        ((flags & TU_O_ACCMODE) != TU_O_RDONLY || (flags & (TU_O_CREAT | TU_O_TRUNC))))
        return -TU_EISDIR;
    if ((node->node->mode & TU_S_IFMT) == TU_S_IFREG &&
        ((flags & TU_O_ACCMODE) != TU_O_RDONLY || (flags & TU_O_TRUNC)))
        return -TU_EROFS;
    const auto mode = flags & TU_O_ACCMODE;
    const unsigned access = mode == TU_O_RDONLY ? 4 : mode == TU_O_WRONLY ? 2 : 6;
    if (credentials && !permitted(*node->node, *credentials, access))
        return -TU_EACCES;
    auto* file = new_file(*node, flags);
    if (!file)
        return -TU_ENOMEM;
    if (flags & TU_O_IMAGE) {
        auto* owned = make<Image>();
        if (!owned) {
            put(file);
            return -TU_ENOMEM;
        }
        long error = 0;
        if (node->node->mount->filesystem == &embedded_fs &&
            (node->node->mode & TU_S_IFMT) == TU_S_IFREG)
            *owned = Image(node->node->data, node->node->data + node->node->bytes);
        else
            error = snapshot(node, credentials ? credentials->user.effective : 0, *owned);
        if (error) {
            owned->~Image();
            memory::deallocate(owned);
            put(file);
            return error;
        }
        file->operations = &image_ops;
        file->context = owned;
    }
    const auto fd = install(files, file, flags & TU_O_CLOEXEC);
    if (fd < 0)
        put(file);
    return fd;
}

long close(Files& files, int fd) {
    File* old;
    {
        LockedIrq guard(files.lock);
        if (fd < 0 || unsigned(fd) >= files.capacity || !files.entries[fd].file)
            return -TU_EBADF;
        old = files.entries[fd].file;
        drop_slot(old);
        files.entries[fd] = {};
    }
    put(old); // Final release may block; the descriptor table is unlocked.
    return 0;
}

void close_exec(Files& files) {
    File* retired[max_descriptors]{};
    unsigned count = 0;
    {
        LockedIrq guard(files.lock);
        for (unsigned i = 0; i < files.capacity; ++i)
            if (files.entries[i].close_on_exec) {
                retired[count++] = files.entries[i].file;
                drop_slot(files.entries[i].file);
                files.entries[i] = {};
            }
    }
    for (unsigned i = 0; i < count; ++i)
        put(retired[i]);
}

long duplicate(Files& files, int fd, int minimum, int target, bool cloexec) {
    for (;;) {
        File* retired = nullptr;
        unsigned needed = 0;
        int selected = target;
        {
            LockedIrq guard(files.lock);
            if (fd < 0 || unsigned(fd) >= files.capacity || !files.entries[fd].file)
                return -TU_EBADF;
            if (selected >= 0) {
                if (unsigned(selected) >= max_descriptors)
                    return -TU_EBADF;
                if (fd == selected)
                    return fd;
                if (unsigned(selected) < files.capacity && files.entries[selected].reserved)
                    return -TU_EBUSY;
            } else {
                if (minimum < 0 || unsigned(minimum) >= max_descriptors)
                    return -TU_EINVAL;
                selected = minimum;
                while (unsigned(selected) < files.capacity &&
                       (files.entries[selected].file || files.entries[selected].reserved))
                    ++selected;
                if (unsigned(selected) == max_descriptors)
                    return -TU_EMFILE;
            }
            if (unsigned(selected) >= files.capacity) {
                needed = unsigned(selected) + 1;
            } else {
                copy_slot(*files.entries[fd].file);
                retain_file(*files.entries[fd].file);
                retired = files.entries[selected].file;
                drop_slot(retired);
                files.entries[selected] = files.entries[fd];
                files.entries[selected].close_on_exec =
                    cloexec || files.entries[selected].file->operations->mandatory_cloexec;
            }
        }
        if (!needed) {
            put(retired);
            return selected;
        }
        const auto error = reserve(files, needed);
        if (error)
            return error;
        // Revalidate the source and select the lowest free slot after growth.
    }
}

long fcntl(Files& files, int fd, int command, uint64_t value) {
    if (command == TU_F_DUPFD || command == TU_F_DUPFD_CLOEXEC)
        return value > INT32_MAX
                   ? -TU_EINVAL
                   : duplicate(files, fd, int(value), -1, command == TU_F_DUPFD_CLOEXEC);
    if (command == TU_F_SETFL) {
        File* file;
        const auto error = get(files, fd, TU_RIGHT_SETFL, file);
        if (error)
            return error;
        long result = 0;
        if (value & ~(uint64_t(TU_O_ACCMODE) | TU_O_NONBLOCK | TU_O_APPEND))
            result = -TU_EINVAL;
        else if (!lock(file->flags_lock))
            result = -TU_EINTR;
        else {
            __atomic_store_n(&file->flags,
                             (__atomic_load_n(&file->flags, __ATOMIC_RELAXED) & TU_O_ACCMODE) |
                                 unsigned(value & (TU_O_NONBLOCK | TU_O_APPEND)),
                             __ATOMIC_RELEASE);
            file->flags_lock.unlock();
        }
        put(file);
        return result;
    }
    LockedIrq guard(files.lock);
    if (fd < 0 || unsigned(fd) >= files.capacity || !files.entries[fd].file)
        return -TU_EBADF;
    auto& entry = files.entries[fd];
    auto& file = *entry.file;
    switch (command) {
    case TU_F_GETFD:
        return entry.close_on_exec;
    case TU_F_SETFD:
        if (value & ~1ull)
            return -TU_EINVAL;
        if (!value && file.operations->mandatory_cloexec) {
            return -TU_EPERM;
        }
        entry.close_on_exec = value != 0;
        return 0;
    case TU_F_GETFL:
        return __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE);
    default:
        return -TU_EINVAL;
    }
}

bool lock(thread::Mutex& mutex) {
    if (!preempt::can_block())
        return false;
    while (!mutex.try_lock()) {
        if (thread::interruption_pending())
            return false;
        thread::yield();
    }
    return true;
}

long read(File& file, Transfer& transfer, size_t bytes) {
    if ((__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) == TU_O_WRONLY)
        return -TU_EBADF;
    if (file.node && directory(*file.node))
        return -TU_EISDIR;
    if (bytes > INT64_MAX)
        return -TU_EINVAL;
    if (!bytes)
        return 0;
    return file.operations->read ? file.operations->read(file, transfer, bytes) : -TU_EINVAL;
}

long write(File& file, Transfer& transfer, size_t bytes) {
    if ((__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) == TU_O_RDONLY)
        return -TU_EBADF;
    if (bytes > INT64_MAX)
        return -TU_EINVAL;
    if (!bytes && !file.operations->write_empty)
        return 0;
    return file.operations->write ? file.operations->write(file, transfer, bytes) : -TU_EROFS;
}

long ioctl(File& file, uint64_t command, Transfer& transfer, uint64_t value) {
    return file.operations->ioctl ? file.operations->ioctl(file, command, transfer, value)
                                  : -TU_ENOTTY;
}

bool position_begin(File& file, int64_t& position) {
    for (;;) {
        if (!lock(file.position_lock))
            return false;
        if (!__atomic_load_n(&file.position_busy, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&file.position_busy, true, __ATOMIC_RELEASE);
            position = file.position;
            file.position_lock.unlock();
            return true;
        }
        file.position_lock.unlock();
        if (file.position_changed.wait(
                [](void* p) {
                    return !__atomic_load_n(&static_cast<File*>(p)->position_busy,
                                            __ATOMIC_ACQUIRE);
                },
                &file, UINT64_MAX, true) != thread::WaitResult::ready)
            return false;
    }
}

void position_end(File& file, int64_t position) {
    if (!file.position_lock.lock())
        debug::panic("vfs", "invalid offset commit context");
    if (!__atomic_load_n(&file.position_busy, __ATOMIC_ACQUIRE))
        debug::panic("vfs", "offset reservation lost");
    file.position = position;
    __atomic_store_n(&file.position_busy, false, __ATOMIC_RELEASE);
    file.position_lock.unlock();
    file.position_changed.wake_all();
}

long seek(File& file, int64_t offset, int origin) {
    if (!file.node || (file.node->mode & TU_S_IFMT) == TU_S_IFCHR)
        return -TU_ESPIPE;
    if (directory(*file.node) && (origin != TU_SEEK_SET || offset != 0))
        return -TU_EINVAL;
    int64_t old;
    if (!position_begin(file, old))
        return -TU_EINTR;
    tunix_stat metadata;
    stat(*file.node, metadata);
    const int64_t base = origin == TU_SEEK_SET   ? 0
                         : origin == TU_SEEK_CUR ? old
                         : origin == TU_SEEK_END ? metadata.st_size
                                                 : -1;
    int64_t position;
    const bool valid =
        base >= 0 && !__builtin_add_overflow(base, offset, &position) && position >= 0;
    position_end(file, valid ? position : old);
    return valid ? position : -TU_EINVAL;
}

long entries(File& file, Transfer& transfer, size_t bytes) {
    if (!file.node || !directory(*file.node))
        return -TU_ENOTDIR;
    if (bytes < sizeof(tunix_dirent))
        return -TU_EINVAL;
    int64_t position;
    if (!position_begin(file, position))
        return -TU_EINTR;
    size_t done = 0;
    while (bytes - done >= sizeof(tunix_dirent)) {
        tunix_dirent entry{};
        long result;
        {
            NamespaceRead topology;
            result = file.node->mount->filesystem->entry(file, position, entry);
        }
        if (result <= 0) {
            position_end(file, position);
            return done ? long(done) : result;
        }
        bool terminated = false;
        for (auto c : entry.d_name)
            terminated |= c == 0;
        if (!terminated || entry.d_reclen != sizeof(entry) || entry.d_off <= position) {
            position_end(file, position);
            return done ? long(done) : -TU_EIO;
        }
        if (!transfer.out(transfer.context, done, &entry, sizeof(entry))) {
            position_end(file, position);
            return done ? long(done) : -TU_EFAULT;
        }
        position = entry.d_off;
        done += sizeof(entry);
    }
    position_end(file, position);
    return long(done);
}
}

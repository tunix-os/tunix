// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#if !__STDC_HOSTED__
#include <kernel/storage_profile.hpp>
#endif
#include <kernel/record_locks.hpp>
#include <kernel/ipc.hpp>
#include <kernel/local_socket.hpp>
#include <kernel/device_nodes.hpp>
#include <kernel/whole_file_lock.hpp>
#include <kernel/event_set.hpp>
#include <kernel/random.hpp>
#include <kernel/pty.hpp>
#include <kernel/mount_namespace.hpp>
extern "C" const unsigned char tunix_loaderso_start[], tunix_loaderso_end[];
extern "C" const unsigned char tunix_observeso_start[], tunix_observeso_end[];
#include <kernel/block_observation.hpp>
#include <kernel/service_bindings.hpp>
#include <kernel/vfs.hpp>
#include <kernel/fsnotify.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/vfs_namespace.hpp>
#include <kernel/vfs_mutation.hpp>
#include <kernel/terminal.hpp>
#include <tunix/terminal_service.h>
#include <kernel/heap.hpp>
#include <kernel/memory.hpp>
#include <kernel/debug.hpp>
#include <kernel/preempt.hpp>
#include <new>
#include <kernel/userspace.hpp>

extern "C" const uint8_t tunix_init_start[], tunix_init_end[], tunix_child_start[],
    tunix_child_end[], tunix_keytest_start[], tunix_keytest_end[], tunix_ldso_start[],
    tunix_ldso_end[], tunix_testso_start[], tunix_testso_end[], tunix_service_demo_start[],
    tunix_service_demo_end[], tunix_edu_driver_start[], tunix_edu_driver_end[],
    tunix_nic_driver_start[], tunix_nic_driver_end[], tunix_nic_info_start[], tunix_nic_info_end[],
    tunix_terminal_start[], tunix_terminal_end[], tunix_input_start[], tunix_input_end[];

#if TUNIX_ROOT_DISK
extern "C" const uint8_t tunix_boot_ext_start[], tunix_boot_ext_end[], tunix_boot_fat_start[],
    tunix_boot_fat_end[];
#endif

#if TUNIX_BASH
extern "C" const uint8_t tunix_bash_start[], tunix_bash_end[];
#endif

#if TUNIX_BUSYBOX
extern "C" const uint8_t tunix_busybox_start[], tunix_busybox_end[];
#endif

extern "C" const uint8_t tunix_power_start[], tunix_power_end[];
extern "C" const uint8_t tunix_process_start[], tunix_process_end[];
extern "C" const uint8_t tunix_pci_ids_start[], tunix_pci_ids_end[];
extern "C" const uint8_t tunix_sound_start[], tunix_sound_end[];
extern "C" const uint8_t tunix_usb_audio_start[], tunix_usb_audio_end[];
extern "C" const uint8_t tunix_hda_start[], tunix_hda_end[];
extern "C" const uint8_t tunix_audio_start[], tunix_audio_end[], tunix_audioctl_start[],
    tunix_audioctl_end[], tunix_audioso_start[], tunix_audioso_end[];
extern "C" const uint8_t tunix_stream_start[], tunix_stream_end[];
extern "C" const uint8_t tunix_network_start[], tunix_network_end[];
#if TUNIX_ROOT_DISK
extern "C" const uint8_t tunix_doh_start[], tunix_doh_end[];
#endif
extern "C" const uint8_t tunix_user_start[], tunix_user_end[];
extern "C" const uint8_t tunix_storage_start[], tunix_storage_end[];
extern "C" const uint8_t tunix_display_policy_start[], tunix_display_policy_end[];
extern "C" const uint8_t tunix_device_policy_start[], tunix_device_policy_end[],
    tunix_devctl_start[], tunix_devctl_end[], tunix_deviceso_start[], tunix_deviceso_end[],
    tunix_device_rules_start[], tunix_device_rules_end[];
extern "C" const uint8_t tunix_virtio_net_elf_start[], tunix_virtio_net_elf_end[],
    tunix_virtio_net_record_start[], tunix_virtio_net_record_end[];
extern "C" const uint8_t tunix_rtl8169_elf_start[], tunix_rtl8169_elf_end[],
    tunix_rtl8169_record_start[], tunix_rtl8169_record_end[];
extern "C" const uint8_t tunix_intel_gpu_start[], tunix_intel_gpu_end[];
extern "C" const uint8_t tunix_gpu_start[], tunix_gpu_end[];
extern "C" const uint8_t tunix_login_start[], tunix_login_end[];
extern "C" const uint8_t tunix_compat_start[], tunix_compat_end[];
extern "C" const uint8_t tunix_compat_run_start[], tunix_compat_run_end[];

namespace kernel::vfs {
void retain_file(File& file) {
    __atomic_add_fetch(&file.references, 1u, __ATOMIC_RELAXED);
}

namespace {
// Bootstrap nodes are published once, before init starts. Their table is
// immutable; the common topology lease still protects temporary mount covers.
constexpr unsigned image_slots[]{
#define DIRECTORY(slot, inode, parent, name) slot,
#define IMAGE(slot, inode, parent, name, symbol, artifact) slot,
#define DATA(slot, inode, parent, name, symbol, artifact) slot,
#define LINK(slot, inode, parent, name, target) slot,
#define TEXT(slot, inode, parent, name, text) slot,
#include <kernel/embedded_images.def>
#undef DIRECTORY
#undef IMAGE
#undef DATA
#undef LINK
#undef TEXT
};
constexpr unsigned base_nodes = [] {
    unsigned count = 35 + TUNIX_BASH; // Includes the fixed directory slots.
    for (auto slot : image_slots)
        if (slot >= count)
            count = slot + 1;
    return count;
}();
#if TUNIX_BUSYBOX
constexpr const char* busybox_names[]{
#include <busybox_applets.inc>
};
constexpr unsigned busybox_names_count = sizeof(busybox_names) / sizeof(busybox_names[0]);
#else
constexpr unsigned busybox_names_count = 0;
#endif
constexpr unsigned other_ttys = base_nodes + busybox_names_count + 4;
constexpr unsigned fd_directory = other_ttys + TU_TERMINAL_VT_COUNT - 1;

// The caller's table supplies the live identity on lookup and publication.
// Keep common aliases cheap and allocate other names only while a path owns them.
struct SlotName {
    Node node;
    Dentry entry;
    char name[12];
};

constinit SlotName fd_names[initial_descriptors]{};
constexpr unsigned device_directories = fd_directory + 4;
constexpr unsigned worker_dev = device_directories + unsigned(devtree::Directory::count) - 1;

// Only stateless software devices. This is intentionally a separate root
// and inode set, so it cannot reach the host devfs, devpts or driver nodes.
struct LogicalDevice {
    const char* name;
    uint32_t minor;
    const Operations* operations;
};

extern const Operations null_ops, zero_ops;
constexpr LogicalDevice logical_devices[]{{"null", 3, &null_ops},
                                          {"zero", 5, &zero_ops},
                                          {"random", 8, &random::operations},
                                          {"urandom", 9, &random::operations}};
constexpr unsigned worker_fd_directory =
    worker_dev + 2 + sizeof(logical_devices) / sizeof(*logical_devices);
constexpr unsigned static_count = worker_fd_directory + 4; // fd and the three stdio links
constinit Node nodes[static_count]{};
constinit Dentry dentries[static_count]{};
Mount root_mount{}, dev_mount{}, worker_dev_mount{};
bool initialized;
Dentry* runtime_root;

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
        const bool final_notification =
            state == 1 && (file->operations->close_last ||
                           __atomic_load_n(&file->flock_participating, __ATOMIC_ACQUIRE));
        const auto next = final_notification ? 1ull << 63 : state - 1;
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
    return terminal::read(terminal::instance(file), transfer, bytes,
                          __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK,
                          terminal::description_epoch(file));
}

long tty_write(File& file, Transfer& transfer, size_t bytes) {
    return terminal::write(terminal::instance(file), transfer, bytes,
                           terminal::description_epoch(file));
}

long tty_ioctl(File& file, uint64_t command, Transfer& transfer, uint64_t argument) {
    return terminal::ioctl(terminal::instance(file), command, transfer, argument, false,
                           terminal::description_epoch(file));
}

long image_read_at(File& file, Transfer& transfer, size_t bytes, uint64_t offset);

long image_read(File& file, Transfer& transfer, size_t bytes) {
    int64_t position;
    if (!position_begin(file, position))
        return -TU_EINTR;
    const auto result = image_read_at(file, transfer, bytes, uint64_t(position));
    position_end(file, result > 0 ? position + result : position);
    return result;
}

long memory_read_at(File& file, Transfer& transfer, size_t bytes, uint64_t offset) {
    const auto available = offset < file.node->bytes ? file.node->bytes - offset : 0;
    const auto count = bytes < available ? bytes : available;
    return !count || transfer.out(transfer.context, 0, file.node->data + offset, count)
               ? long(count)
               : -TU_EFAULT;
}

long image_read_at(File& file, Transfer& transfer, size_t bytes, uint64_t offset) {
    const auto& image = *file_image(file);
    const auto available = offset < image.size() ? image.size() - offset : 0;
    const auto count = bytes < available ? bytes : available;
    if (image.data())
        return !count || transfer.out(transfer.context, 0, image.data() + offset, count)
                   ? long(count)
                   : -TU_EFAULT;
    uint8_t buffer[1024];
    size_t done = 0;
    while (done < count) {
        const auto amount = count - done < sizeof(buffer) ? count - done : sizeof(buffer);
        const auto error = image.read(offset + done, buffer, amount);
        if (error || !transfer.out(transfer.context, done, buffer, amount))
            return done ? long(done) : error ? error : -TU_EFAULT;
        done += amount;
    }
    return long(done);
}

constexpr Operations image_ops{.read = image_read,
                               .write = nullptr,
                               .ioctl = nullptr,
                               .release =
                                   [](File& file) {
                                       auto* image = static_cast<Image*>(file.context);
                                       image->~Image();
                                       memory::deallocate(image);
                                   },
                               .read_at = image_read_at};

// A library can be opened repeatedly and by multiple workers. Give each
// Linux open its own file position without reopening a path. The retained
// source remains the authority key until the last view is released.
constexpr Operations image_view_ops{
    .read = image_read,
    .write = nullptr,
    .ioctl = nullptr,
    .release = [](File& file) { put(static_cast<File*>(file.context)); },
    .read_at = image_read_at};

// Only a kernel-prepared account session can create this non-transferable
// descriptor. fexecve consumes the already checked bytes, never reopens a path.
constexpr Operations launch_ops{
    .read = nullptr, .write = nullptr, .ioctl = nullptr, .release = image_ops.release};
const Operations regular_ops{.read = regular_read,
                             .write = nullptr,
                             .ioctl = nullptr,
                             .release = nullptr,
                             .read_at = memory_read_at};
const Operations directory_ops{};
const Operations null_ops{null_read, discard, nullptr, nullptr};
const Operations zero_ops{zero_read, discard, nullptr, nullptr};

unsigned tty_ready(File& file) {
    if (!terminal::description_live(file))
        return TU_POLLHUP;
    const auto mode = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE;
    const unsigned allowed =
        (mode != TU_O_WRONLY ? TU_POLLIN : 0) | (mode != TU_O_RDONLY ? TU_POLLOUT : 0);
    return terminal::readiness(terminal::instance(file)) & (allowed | TU_POLLHUP | TU_POLLERR);
}

ipc::PollSource* tty_source(File& file) {
    return terminal::poll_source(terminal::instance(file));
}

long tty_alias_open(File& file, unsigned flags, const security::Credentials& credentials) {
    auto* target = user::pin_terminal_instance();
    if (!target)
        return -TU_ENXIO;
    const auto result = terminal::physical(*target)
                            ? terminal::open_description(file, *target, flags, credentials, true)
                            : terminal::pty::open_alias(file, flags, *target);
    terminal::release(*target);
    return result;
}

void tty_opened(File& file, unsigned flags) {
    terminal::opened(terminal::instance(file), flags);
}

long tty_open(File& file, unsigned flags, const security::Credentials& credentials) {
    return terminal::open_description(
        file, terminal::console(file.node->device >> 32 == 4 ? unsigned(file.node->device) : 0),
        flags, credentials);
}

constexpr Operations tty_ops{.read = tty_read,
                             .write = tty_write,
                             .ioctl = tty_ioctl,
                             .release = terminal::close_description,
                             .ready = tty_ready,
                             .source = tty_source,
                             .open_unlocked = tty_open};

constexpr Operations make_tty_ops(bool alias) {
    auto operations = tty_ops;
    if (alias)
        operations.open_unlocked = tty_alias_open;
    else
        operations.opened = tty_opened;
    return operations;
}

constexpr Operations tty_device_ops = make_tty_ops(false);
constexpr Operations tty_alias_ops = make_tty_ops(true);

void format_fd_name(unsigned slot, char* name) {
    unsigned digits = 1;
    for (unsigned n = slot; n >= 10; n /= 10)
        ++digits;
    name[digits] = '\0';
    do {
        name[--digits] = char('0' + slot % 10);
        slot /= 10;
    } while (digits);
}

constexpr uint64_t fd_inode(unsigned slot) {
    return 12000 + uint64_t(slot);
}

bool fd_alias_directory(const Dentry* entry) {
    return entry == &dentries[fd_directory] || entry == &dentries[worker_fd_directory];
}

void initialize_fd_name(SlotName& alias, unsigned slot, Dentry& parent) {
    format_fd_name(slot, alias.name);
    alias.node = {parent.node->mount, fd_inode(slot), TU_S_IFCHR | 0666, slot, nullptr, 0,
                  &directory_ops};
    alias.node.transient_identity = true; // Slot names are process-relative and reusable.
    alias.entry = {alias.name, &parent, &alias.node};
}

long fd_alias_path(Dentry& parent, unsigned slot, Path& result) {
    if (&parent == &dentries[fd_directory] && slot < initial_descriptors) {
        result = Path(&fd_names[slot].entry);
        return 0;
    }
    auto* alias = make<SlotName>();
    if (!alias)
        return -TU_ENOMEM;
    initialize_fd_name(*alias, slot, parent);
    // The dentry's initial node reference owns the allocation. Path retirement
    // drops the node after reading its ancestry, so the dentry hook is a no-op.
    alias->entry.destroy = [](Dentry*) {};
    alias->node.destroy = [](Node* node) {
        auto* storage = reinterpret_cast<SlotName*>(node); // First member.
        storage->~SlotName();
        memory::deallocate(storage);
    };
    retain(*alias->node.mount);
    retain(*alias->entry.parent);
    result = Path::adopt(&alias->entry);
    return 0;
}

Dentry* follow_mount(Dentry* entry) {
    return entry->mounted ? entry->mounted->root : entry;
}

Dentry* parent_of(Dentry& entry) {
    const auto& mount = *entry.node->mount;
    return mount.root == &entry && mount.covered && mount.attached ? mount.covered->parent
                                                                   : entry.parent;
}

long immutable_lookup(Dentry& directory, const char* name, Path& result) {
    if (fd_alias_directory(&directory)) {
        unsigned slot = 0;
        if (!*name || (*name == '0' && name[1]))
            return -TU_ENOENT;
        while (*name) {
            if (*name < '0' || *name > '9')
                return -TU_ENOENT;
            const auto digit = unsigned(*name++ - '0');
            if (slot > (unsigned(max_descriptors) - 1 - digit) / 10)
                return -TU_ENOENT;
            slot = slot * 10 + digit;
        }
        auto* files = user::current_files();
        if (!files)
            return -TU_ENOENT;
        {
            LockedIrq guard(files->lock);
            if (!files->lookup(slot))
                return -TU_ENOENT;
        }
        // Only the name is returned. Replacing the caller's old Path may release
        // a backing mount, so do it after dropping the descriptor-table lock.
        return fd_alias_path(directory, slot, result);
    }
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
    if (fd_alias_directory(&directory) && index >= 2) {
        auto* files = user::current_files();
        if (!files)
            return 0;
        LockedIrq guard(files->lock);
        if (uint64_t(index - 2) >= max_descriptors)
            return 0;
        const auto slot = files->find(unsigned(index - 2), true);
        if (slot == max_descriptors)
            return 0;
        output = {};
        output.d_ino = fd_inode(slot);
        output.d_off = slot + 3;
        output.d_reclen = sizeof(output);
        output.d_type = TU_S_IFCHR >> 12;
        format_fd_name(slot, output.d_name);
        return 1;
    }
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

long immutable_readlink(const Node& node, char* target, size_t bytes) {
    if ((node.mode & TU_S_IFMT) != TU_S_IFLNK)
        return -TU_EINVAL;
    if (bytes < node.bytes)
        return -TU_ENAMETOOLONG;
    __builtin_memcpy(target, node.data, node.bytes);
    return long(node.bytes);
}

const Filesystem logical_devfs{"logical-devfs", immutable_lookup, immutable_entry,   true, false,
                               nullptr,         nullptr,          immutable_readlink};
const Filesystem embedded_fs{"embedded", immutable_lookup, immutable_entry, false,
                             true,       nullptr,          nullptr,         immutable_readlink};

// Static devices keep their immutable metadata. Physical terminal ownership is
// published by its retained instance, so stat/open see coherent UID/GID/mode
// without changing the immutable bootstrap node table or a global devfs lock.
void device_metadata(const Node& node, tunix_stat& result) {
    if (node.operations == &tty_device_ops || node.operations == &tty_ops)
        terminal::metadata(terminal::console(node.device >> 32 == 4 ? unsigned(node.device) : 0),
                           result);
}

bool device_authorize(const Node& node, const security::Credentials& credentials, unsigned access) {
    tunix_stat status{};
    status.st_mode = node.mode;
    status.st_uid = node.uid;
    status.st_gid = node.gid;
    device_metadata(node, status);
    return credentials.allows(status.st_mode, status.st_uid, status.st_gid, access);
}

devtree::Directory device_directory(Dentry& entry) {
    if (&entry == &dentries[2])
        return devtree::Directory::root;
    for (unsigned i = device_directories; i < worker_dev; ++i)
        if (&entry == &dentries[i])
            return devtree::Directory(i + 1 - device_directories);
    return devtree::Directory::count;
}

long dev_lookup(Dentry& parent, const char* name, Path& result) {
    const auto dir = device_directory(parent);
    // The root mixes static and dynamic members. The disk directory has
    // static subdirectories. Dynamic leaves skip the bootstrap scan.
    if (dir == devtree::Directory::count || dir == devtree::Directory::root ||
        dir == devtree::Directory::disk) {
        const auto status = immutable_lookup(parent, name, result);
        if (status != -TU_ENOENT || dir != devtree::Directory::root)
            return status;
    }
    return devtree::lookup(dir, parent, name, result, directory_ops);
}

long dev_entry(File& file, int64_t cursor, tunix_dirent& out) {
    const auto dir = device_directory(*file.entry);
    if (cursor < devtree::dynamic_base || dir == devtree::Directory::count) {
        const auto status = immutable_entry(file, cursor, out);
        if (status || dir == devtree::Directory::count)
            return status;
    }
    return devtree::next(dir, cursor, out);
}

const Filesystem dev_fs{"devfs", dev_lookup,       dev_entry,       false,
                        true,    device_authorize, device_metadata, immutable_readlink};

struct Device {
    const char* name;
    uint32_t major, minor;
    const Operations* operations;
    unsigned slot; // Explicit bootstrap slot; device growth must not overwrite /dev or images.
};

const Device devices[] = {
    {"console", 5, 1, &tty_ops, 6},
    {"tty0", 4, 0, &tty_device_ops, 7},
    {"null", 1, 3, &null_ops, 8},
    {"zero", 1, 5, &zero_ops, 9},
    {"tty", 5, 0, &tty_alias_ops, 19 + TUNIX_BASH},
    {"random", 1, 8, &random::operations, base_nodes + busybox_names_count},
    {"urandom", 1, 9, &random::operations, base_nodes + busybox_names_count + 1},
    {"ptmx", 5, 2, &terminal::pty::master_operations, base_nodes + busybox_names_count + 2}};

// Prepare only the missing path to a slot. Published branches never move.
template <class Child>
long prepare_slot(Files& files, DescriptorBranch<Child>& parent, unsigned index) {
    auto& published = parent.children[index / Child::span];
    Child* child;
    {
        LockedIrq guard(files.lock);
        child = published;
    }
    if (!child) {
        auto* candidate = make<Child>();
        {
            LockedIrq guard(files.lock);
            if (!published && candidate) {
                published = candidate;
                candidate = nullptr;
            }
            child = published;
        }
        memory::deallocate(candidate);
        if (!child)
            return -TU_ENOMEM;
    }
    if constexpr (Child::span != DescriptorLeaf::span)
        return prepare_slot(files, *child, index % Child::span);
    return 0;
}

template <class Child> void release_branches(DescriptorBranch<Child>& parent) {
    for (auto* child : parent.children) {
        if (!child)
            continue;
        if constexpr (Child::span != DescriptorLeaf::span)
            release_branches(*child);
        memory::deallocate(child);
    }
}

// Reserve the lowest requested free slots as one transaction. Copyout and
// memory allocation stay outside the table lock. Incoming SCM_RIGHTS can use
// the available prefix when the caller has reached its resource limit.
long reserve_slots(Files& files, unsigned count, Reservation& result, bool partial) {
    const auto limit = user::descriptor_limit(files);
    if (!partial && count > limit)
        return -TU_EMFILE;
    if (!result.prepare(count))
        return -TU_ENOMEM;
    auto* slots = result.slots();
    for (;;) {
        unsigned missing;
        {
            LockedIrq guard(files.lock);
            unsigned found = 0, first = 0;
            while (found < count) {
                first = files.find(first, false);
                if (first >= limit || !files.slot(first))
                    break;
                slots[found++] = int(first++);
            }
            if (found == count || first >= limit) {
                if (!partial && found != count)
                    return -TU_EMFILE;
                for (unsigned i = 0; i < found; ++i)
                    files.set(slots[i], {.reserved = true});
                result.count = found;
                return 0;
            }
            missing = first;
        }
        if (const auto error = prepare_slot(files, files.overflow, missing))
            return error;
    }
}

long install(Files& files, File* file, bool cloexec, uint64_t rights = TU_RIGHT_ALL) {
    Reservation reservation{};
    if (const auto error = reserve_slots(files, 1, reservation, false))
        return error;
    LockedIrq guard(files.lock);
    const auto fd = reservation.slots()[0];
    if (!add_slot(*file)) {
        files.set(fd, {});
        return -TU_EBADF;
    }
    files.set(fd, {file, rights, cloexec || file->operations->mandatory_cloexec});
    return fd;
}
}

static constexpr unsigned device_slot(devtree::Directory dir) {
    return dir == devtree::Directory::root ? 2 : device_directories + unsigned(dir) - 1;
}

Node& device_directory_node(devtree::Directory dir) {
    return nodes[device_slot(dir)];
}

Path worker_devices() {
    return Path(&dentries[worker_dev]);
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

    for (unsigned i = 0; i < sizeof(devices) / sizeof(devices[0]); ++i) {
        const auto& device = devices[i];
        const auto slot = device.slot;
        nodes[slot] = {&dev_mount,
                       2 + i,
                       TU_S_IFCHR | (i < 2 ? 0600u : 0666u),
                       (uint64_t(device.major) << 32) | device.minor,
                       nullptr,
                       0,
                       device.operations};
        dentries[slot] = {device.name, &dentries[2], &nodes[slot]};
    }
    worker_dev_mount = {&dentries[worker_dev], nullptr, 0x4c584445, &logical_devfs};
    directory_node(worker_dev, "dev", worker_dev, worker_dev_mount, 1);
    auto next = worker_dev + 1;
    for (const auto& device : logical_devices) {
        nodes[next] = {&worker_dev_mount,
                       next - worker_dev + 1,
                       TU_S_IFCHR | 0666u,
                       (uint64_t(1) << 32) | device.minor,
                       nullptr,
                       0,
                       device.operations};
        dentries[next] = {device.name, &dentries[worker_dev], &nodes[next]};
        ++next;
    }
    directory_node(next, "shm", worker_dev, worker_dev_mount, next - worker_dev + 1);
    directory_node(worker_fd_directory, "fd", worker_dev, worker_dev_mount, 11000);
    terminal::initialize_consoles();
    for (unsigned index = 1; index < TU_TERMINAL_VT_COUNT; ++index) {
        const auto slot = other_ttys + index - 1;
        nodes[slot] = {&dev_mount, 100 + index, TU_S_IFCHR | 0600u, (uint64_t(4) << 32) | index,
                       nullptr,    0,           &tty_device_ops};
        dentries[slot] = {terminal::console(index).authority.device_name, &dentries[2],
                          &nodes[slot]};
    }
    directory_node(fd_directory, "fd", 2, dev_mount, 11000);
    using Dir = devtree::Directory;
    auto device_dir = [&](Dir dir, const char* name, Dir parent = Dir::root) {
        directory_node(device_slot(dir), name, device_slot(parent), dev_mount,
                       11100 + unsigned(dir));
    };
    device_dir(Dir::pci, "pci");
    device_dir(Dir::usb, "usb");
    device_dir(Dir::input, "input");
    device_dir(Dir::disk, "disk");
    device_dir(Dir::uuid, "by-uuid", Dir::disk);
    device_dir(Dir::partuuid, "by-partuuid", Dir::disk);
    device_dir(Dir::id, "by-id");
    device_dir(Dir::alias, "by-name");
    for (unsigned i = 0; i < initial_descriptors; ++i)
        initialize_fd_name(fd_names[i], i, dentries[fd_directory]);
    constexpr const char* aliases[]{"stdin", "stdout", "stderr"};
    constexpr const char* targets[]{"fd/0", "fd/1", "fd/2"};
    for (unsigned i = 0; i < 3; ++i) {
        auto alias = [&](unsigned base, unsigned parent, Mount& mount) {
            const auto slot = base + 1 + i;
            nodes[slot] = {&mount,
                           11001 + i,
                           TU_S_IFLNK | 0777,
                           0,
                           reinterpret_cast<const uint8_t*>(targets[i]),
                           4,
                           &regular_ops};
            dentries[slot] = {aliases[i], &dentries[parent], &nodes[slot]};
        };
        alias(fd_directory, 2, dev_mount);
        alias(worker_fd_directory, worker_dev, worker_dev_mount);
    }
    directory_node(11, "lib", 0, root_mount, 20);
    directory_node(18 + TUNIX_BASH, "mnt", 0, root_mount, 28);
    directory_node(33 + TUNIX_BASH, "proc", 0, root_mount, 101);
    directory_node(34 + TUNIX_BASH, "sys", 0, root_mount, 102);

    // The disk builder reads this same inventory and checks the formatted
    // filesystem before publication. Adding a recovery file also installs it
    // on fresh disk roots, including native tools and signed-service images.
#define DIRECTORY(slot, inode, parent, name) directory_node(slot, name, parent, root_mount, inode);
#define IMAGE(slot, inode, parent, name, symbol, artifact)                                         \
    nodes[slot] = {&root_mount, inode,          TU_S_IFREG | 0555,                                 \
                   0,           symbol##_start, size_t(symbol##_end - symbol##_start),             \
                   &regular_ops};                                                                  \
    dentries[slot] = {name, &dentries[parent], &nodes[slot]};
#define DATA(slot, inode, parent, name, symbol, artifact)                                          \
    nodes[slot] = {&root_mount, inode,          TU_S_IFREG | 0444,                                 \
                   0,           symbol##_start, size_t(symbol##_end - symbol##_start),             \
                   &regular_ops};                                                                  \
    dentries[slot] = {name, &dentries[parent], &nodes[slot]};
#define TEXT(slot, inode, parent, name, text)                                                      \
    nodes[slot] = {&root_mount,                                                                    \
                   inode,                                                                          \
                   TU_S_IFREG | 0444,                                                              \
                   0,                                                                              \
                   reinterpret_cast<const uint8_t*>(text),                                         \
                   sizeof(text) - 1,                                                               \
                   &regular_ops};                                                                  \
    dentries[slot] = {name, &dentries[parent], &nodes[slot]};
#define LINK(slot, inode, parent, name, target)                                                    \
    nodes[slot] = {&root_mount,                                                                    \
                   inode,                                                                          \
                   TU_S_IFLNK | 0777,                                                              \
                   0,                                                                              \
                   reinterpret_cast<const uint8_t*>(target),                                       \
                   sizeof(target) - 1,                                                             \
                   &regular_ops};                                                                  \
    dentries[slot] = {name, &dentries[parent], &nodes[slot]};
#include <kernel/embedded_images.def>
#undef DIRECTORY
#undef IMAGE
#undef DATA
#undef LINK
#undef TEXT
#if TUNIX_BUSYBOX
    // Immutable hard-link aliases share one inode and one ELF backing. argv[0]
    // selects the applet; no duplicate binary payloads or runtime installation.
    nodes[base_nodes] = {&root_mount,         100,
                         TU_S_IFREG | 0555,   0,
                         tunix_busybox_start, size_t(tunix_busybox_end - tunix_busybox_start),
                         &regular_ops};
    nodes[base_nodes].links = busybox_names_count;
    for (unsigned i = 0; i < busybox_names_count; ++i)
        dentries[base_nodes + i] = {busybox_names[i], &dentries[1], &nodes[base_nodes]};
#endif
    directory_node(base_nodes + busybox_names_count + 3, "pts", 2, dev_mount, 10000);
    if (!terminal::pty::initialize(Path(&dentries[base_nodes + busybox_names_count + 3])))
        return false;
    if (!initialize_images())
        return false;
    initialized = true;
    return true;
}

Path root() {
    return Path(initialized ? (runtime_root ? runtime_root : &dentries[0]) : nullptr);
}

long boot_mount_snapshot(BootMount* output, unsigned capacity, unsigned& count) {
    if (count || !initialized)
        return -TU_EINVAL;
    NamespaceRead topology;
    const bool embedded = root()->node->mount == &root_mount;
    const unsigned base = embedded ? 2 : 3;
    if (!output) {
        count = base;
        return append_legacy_mounts_locked(nullptr, 0, count);
    }
    if (capacity < base)
        return -TU_EAGAIN;
    output[count++].root = root();
    if (!embedded) {
        output[count].root = Path(root_mount.root);
        output[count++].covered = Path(root_mount.covered);
    }
    output[count].root = Path(dev_mount.root);
    output[count++].covered = Path(dev_mount.covered);
    return append_legacy_mounts_locked(output, capacity, count);
}

long publish_boot_root(const Path& new_root) {
    if (!initialized || runtime_root || !new_root || !directory(*new_root))
        return -TU_EINVAL;
    NamespaceWrite topology;
    auto& mount = *new_root->node->mount;
    if (mount.attached || mount.root != new_root.get() || !mount.filesystem->mountpoints)
        return -TU_EBUSY;
    Path dev, recovery;
    if (auto e = mount.filesystem->lookup(*new_root, "dev", dev))
        return e;
    if (auto e = mount.filesystem->lookup(*new_root, "recovery", recovery))
        return e;
    if (!directory(*dev) || !directory(*recovery) || dev->mounted || recovery->mounted)
        return -TU_ENOTDIR;
    // All allocations and fallible lookups precede this boot-only publication.
    // The bootstrap trees and selected root have boot-long owners.
    retain(*dev);
    retain(*recovery);
    retain(*new_root);
    dentries[10].mounted = nullptr;
    dev_mount.covered = dev.get();
    dev->mounted = &dev_mount;
    root_mount.covered = recovery.get();
    recovery->mounted = &root_mount;
    mount.attached = true;
    runtime_root = new_root.get();
    block::observation::mounted(mount.storage_observation, true, true);
    return 0;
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

long Walk::fetch(const Path& path) {
    return path->node->mount->filesystem->deferred->fetch(path, *component_ ? component_ : nullptr,
                                                          *authority_, handle_);
}

long Walk::probe(const Path& path, const char* name, Path* result) {
    if (!authority_)
        return -TU_EACCES;
    const auto& ops = *path->node->mount->filesystem->deferred;
    const auto error = ops.probe(path, name, result, *authority_, epoch_);
    if (error == -TU_EAGAIN) {
        pending_ = path;
        if (name) {
            for (size_t i = 0; (component_[i] = name[i]); ++i) {
            }
        } else {
            *component_ = 0;
        }
    }
    return error;
}

long Walk::lookup(const Path& directory, const char* name, Path& child) {
    const auto& fs = *directory->node->mount->filesystem;
    return fs.deferred ? probe(directory, name, &child) : fs.lookup(*directory, name, child);
}

long Walk::refresh(const Path& path, File* file) {
    if (!path->node->mount->filesystem->deferred)
        return 0;
    handle_ = file;
    return probe(path, nullptr, nullptr);
}

long resolve(const Path& base, const char* name, Path& result,
             const security::Credentials* credentials, bool confined, bool follow_final,
             MountNamespace* space) {
    Walk walk(credentials);
    return walk.run(false, space, base, {}, [&] {
        return resolve_locked(base, name, result, credentials, confined, follow_final, nullptr,
                              nullptr, false, space, &walk);
    });
}

// The dynamic loader needs conventional SONAME links (libfoo.so.1 -> libfoo.so.1.2).
// Only its source opens may follow a final, root-owned alias within the same
// trusted directory. Interpreters, service paths and profile walks stay strict.
enum class PathTrust { ordinary, strict, library };

static long resolve_view_locked(const MountTopology* views, const Path& base, const char* name,
                                Path& result, const security::Credentials* credentials,
                                bool confined, bool follow_final, Path* missing_parent, char* leaf,
                                PathTrust trust, Walk* walk = nullptr) {
    const bool secure = trust != PathTrust::ordinary;
    // Never silently reinterpret attachment identity using global cover links.
    if (bool(base.view()) != bool(views))
        return -TU_ENOTSUP;
    if (!name || !*name)
        return -TU_ENOENT;
    size_t total = 0;
    while (total < TU_PATH_MAX && name[total])
        ++total;
    if (total == TU_PATH_MAX)
        return -TU_ENAMETOOLONG;
    if (confined && *name == '/')
        return -TU_EPERM;
    if (views && views->rooted() && *name != '/') {
        // Namespace isolation freezes attachment policy, not directory
        // ancestry on shared media. Another process may have moved cwd or
        // a saved dirfd outside our root. Recheck under this walk's lease.
        if (views->contains(base.view())) {
            if (!views->beneath(views->root(), base))
                return -TU_EXDEV;
        } else {
            // An explicitly delegated, external directory still allows
            // confined relative opens, never .. or absolute symlink jumps.
            confined = true;
        }
    }
    if (secure && *name != '/')
        return -TU_EACCES;
    auto trusted = [](const Node& node) {
        tunix_stat status;
        stat(node, status);
        // The group-class mode bits represent the ACL mask, so this also
        // excludes effective write access from named users/groups.
        return status.st_uid == 0 && !(status.st_mode & 0022);
    };

    // Follow each link as a separate pathname fragment. Unconsumed suffixes
    // stay in place, so a legal target plus a legal suffix can exceed PATH_MAX.
    struct Expansion {
        struct Fragment {
            Fragment* previous;
            const char* remainder;

            char* target() {
                return reinterpret_cast<char*>(this + 1);
            }
        };

        Fragment* current = nullptr;

        ~Expansion() {
            while (current)
                pop();
        }

        const char* pop() {
            auto* fragment = current;
            auto* remainder = fragment->remainder;
            current = fragment->previous;
            memory::deallocate(fragment);
            return remainder;
        }

        bool has_remainder() const {
            return current && current->remainder;
        }

        long follow(const Node& link, const char*& name) {
            auto readlink = link.mount->filesystem->readlink;
            if (!readlink)
                return -TU_EIO;
            tunix_stat info;
            stat(link, info);
            if (info.st_size <= 0)
                return -TU_EIO;
            if (info.st_size >= TU_PATH_MAX)
                return -TU_ENAMETOOLONG;
            const auto size = size_t(info.st_size);
            auto* fragment = static_cast<Fragment*>(
                memory::allocate(sizeof(Fragment) + size + 1, alignof(Fragment)));
            if (!fragment)
                return -TU_ENOMEM;
            new (fragment) Fragment{};
            auto* target = fragment->target();
            const auto bytes = readlink(link, target, size);
            if (bytes <= 0 || size_t(bytes) > size) {
                memory::deallocate(fragment);
                return bytes < 0 ? bytes : -TU_EIO;
            }
            for (long i = 0; i < bytes; ++i)
                if (!target[i]) {
                    memory::deallocate(fragment);
                    return -TU_EIO;
                }
            target[bytes] = 0;
            // A tail link replaces the exhausted fragment and inherits its
            // suffix. Retain a fragment only while some of it remains unread.
            const auto* remainder = *name ? name : current ? pop() : nullptr;
            fragment->remainder = remainder;
            fragment->previous = current;
            current = fragment;
            name = target;
            return 0;
        }
    } expansion;

    unsigned links = 0;
    auto node = *name == '/' ? (views ? views->root() : root()) : base;
    if (!node)
        return -TU_ENOENT;
    for (;;) {
        if (node->node->mount->filesystem->deferred) {
            // Trusted executable and profile walks must never ask a user
            // provider whether a root-owned component is trustworthy.
            // Administrative removal has to find the mountpoint even if
            // the server is gone or has not yet answered INIT.
            if (!walk && !secure && !*name && !expansion.current &&
                node.get() == node->node->mount->root)
                break;
            if (secure || !walk)
                return -TU_EACCES;
            if (auto error = walk->refresh(node))
                return error;
        }
        if (name && !*name && expansion.current)
            name = expansion.pop();
        if (!name || !*name)
            break;
        if (secure && !trusted(*node->node))
            return -TU_EACCES;
        if (!directory(*node))
            return -TU_ENOTDIR;
        if (credentials && !permitted(*node->node, *credentials, 1))
            return -TU_EACCES;
        while (*name == '/')
            ++name;
        if (!*name)
            continue;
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
            if (secure)
                return -TU_EACCES;
            if (confined)
                return -TU_EPERM;
            node = views ? parent_published(node) : Path(parent_of(*node));
            continue;
        }
        Path child;
        const auto error = walk ? walk->lookup(node, component, child)
                                : node->node->mount->filesystem->lookup(*node, component, child);
        if (error) {
            if (error == -TU_ENOENT && !*name && !expansion.has_remainder() && missing_parent &&
                leaf) {
                *missing_parent = node;
                for (unsigned i = 0; (leaf[i] = component[i]); ++i) {
                }
            }
            return error;
        }
        if (!child)
            return -TU_EIO;
        if (views) {
            if (child->node->mount != node.view()->backing)
                return -TU_EIO; // Backend lookup must return a local dentry.
            child = cross_published(node.within(child.get()));
        } else {
            child = Path(follow_mount(child.get()));
        }
        const auto type = child->node->mode & TU_S_IFMT;
        if (secure) {
            if (child->node->mount->filesystem->deferred)
                return -TU_EACCES;
            if (type == TU_S_IFLNK) {
                if (trust != PathTrust::library || !follow_final || *name ||
                    expansion.has_remainder())
                    return -TU_EACCES;
                // Symlinks have mode 0777. Their containing directory, already
                // checked above, controls replacement of the link itself.
                tunix_stat status;
                stat(*child->node, status);
                if (status.st_uid != 0)
                    return -TU_EACCES;
            } else if (!trusted(*child->node))
                return -TU_EACCES;
        }
        if (type == TU_S_IFLNK && (follow_final || *name || expansion.has_remainder())) {
            if (++links > 40)
                return -TU_ELOOP;
            if (auto error = expansion.follow(*child->node, name))
                return error;
            if (secure) {
                if (equal(name, ".") || equal(name, ".."))
                    return -TU_EACCES;
                for (auto* at = name; *at; ++at)
                    if (*at == '/')
                        return -TU_EACCES;
            }
            if (*name == '/') {
                if (confined)
                    return -TU_EPERM;
                node = views ? views->root() : root();
            }
            // Relative targets start in the containing directory. The ordinary
            // component loop applies search permissions and confinement again.
            continue;
        }
        if (type != TU_S_IFREG && type != TU_S_IFDIR && type != TU_S_IFCHR && type != TU_S_IFLNK &&
            type != TU_S_IFIFO && type != TU_S_IFSOCK &&
            !(type == TU_S_IFBLK && child->node->mount == &dev_mount))
            return -TU_ENOTSUP;
        node = static_cast<Path&&>(child);
    }
    result = node;
    return 0;
}

long resolve_locked(const Path& base, const char* name, Path& result,
                    const security::Credentials* credentials, bool confined, bool follow_final,
                    Path* missing_parent, char* leaf, bool secure, MountNamespace* space,
                    Walk* walk) {
    return resolve_view_locked(space ? &namespace_topology_locked(*space) : nullptr, base, name,
                               result, credentials, confined, follow_final, missing_parent, leaf,
                               secure ? PathTrust::strict : PathTrust::ordinary, walk);
}

long resolve_scoped_locked(const MountTopology& views, const Path& base, const char* name,
                           Path& result, const security::Credentials* credentials, bool confined,
                           bool follow_final, Path* missing_parent, char* leaf, bool secure) {
    return resolve_view_locked(&views, base, name, result, credentials, confined, follow_final,
                               missing_parent, leaf,
                               secure ? PathTrust::strict : PathTrust::ordinary);
}

long resolve_scoped(const MountTopology& views, const Path& base, const char* name, Path& result,
                    const security::Credentials* credentials, bool confined, bool follow_final) {
    NamespaceRead topology;
    return resolve_scoped_locked(views, base, name, result, credentials, confined, follow_final);
}

long path_scoped(const MountTopology& views, const Path& node, char* output, size_t capacity) {
    NamespaceRead topology;
    return path_scoped_locked(views, node, output, capacity);
}

long path_scoped_locked(const MountTopology& views, const Path& node, char* output,
                        size_t capacity) {
    if (!node || !node.view())
        return -TU_EINVAL;
    if (!output || !capacity)
        return -TU_ERANGE;
    const auto limit = capacity < TU_PATH_MAX ? capacity : TU_PATH_MAX;
    size_t cursor = limit - 1;
    output[cursor] = 0;
    const auto root_path = views.root();
    if (views.rooted() && !views.beneath(root_path, node))
        return -TU_ENOENT;
    for (auto part = node; !part.same_location(root_path);) {
        if (!__atomic_load_n(&part->linked, __ATOMIC_ACQUIRE))
            return -TU_ENOENT;
        auto visible = views.visible(part);
        auto parent = views.parent(part);
        if (!parent || parent.same_location(part) ||
            !__atomic_load_n(&visible->linked, __ATOMIC_ACQUIRE))
            return -TU_ENOENT; // Detached/foreign path is not reachable here.
        const auto count = length(visible->name);
        if (count + 1 > cursor)
            return capacity < TU_PATH_MAX ? -TU_ERANGE : -TU_ENAMETOOLONG;
        cursor -= count;
        for (size_t i = 0; i < count; ++i)
            output[cursor + i] = visible->name[i];
        output[--cursor] = '/';
        part = static_cast<Path&&>(parent);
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

long path(const Path& node, char* output, size_t capacity, MountNamespace* space) {
    NamespaceRead topology(space, node);
    if (space)
        return path_scoped_locked(namespace_topology_locked(*space), node, output, capacity);
    if (!node)
        return -TU_EINVAL;
    if (node.view())
        return -TU_ENOTSUP; // Explicit views require path_scoped, never global cover links.
    if (!output || !capacity)
        return -TU_ERANGE;
    const auto limit = capacity < TU_PATH_MAX ? capacity : TU_PATH_MAX;
    size_t cursor = limit - 1;
    output[cursor] = 0;
    auto root_path = root();
    for (auto* part = node.get(); part != root_path.get(); part = parent_of(*part)) {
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
           const security::Credentials* credentials, bool secure, MountNamespace* space,
           Path* resolved) {
    Path entry;
    {
        NamespaceRead topology(space, base);
        if (auto error = resolve_locked(base, name, entry, credentials, false, true, nullptr,
                                        nullptr, secure, space))
            return error;
        if (auto error = executable_image(entry, output, credentials))
            return error;
    }
    // An executable or interpreter lookup reads through a transient pathname
    // lease. The VM keeps an immutable image, possibly shared across execs.
    // Later faults and eviction of that image are not new file operations.
    fsnotify::location(entry, TU_IN_OPEN);
    fsnotify::location(entry, TU_IN_ACCESS);
    fsnotify::location(entry, TU_IN_CLOSE_NOWRITE);
    if (resolved)
        *resolved = static_cast<Path&&>(entry);
    return 0;
}

// Resolve every component in the supervisor's own namespace using the secure
// exec walk (root ownership, no writable group/other or symbolic links).
long trusted_snapshot(const Path& root, MountNamespace* space, const char* name, Image& result,
                      bool executable) {
    Path entry;
    {
        NamespaceRead topology(space, root);
        if (auto error = resolve_locked(root, name, entry, nullptr, false, true, nullptr, nullptr,
                                        true, space))
            return error;
    }
    if (mount_restrictions(entry) & (mount_nosuid | (executable ? unsigned(mount_noexec) : 0u)))
        return -TU_EACCES;
    return snapshot(entry, 0, result, nullptr, executable ? 1 : 4, false, true);
}

long executable_image(const Path& entry, Image& output, const security::Credentials* credentials) {
    if (!entry || (mount_restrictions(entry) & mount_noexec))
        return -TU_EACCES;
    auto* node = entry->node;
    if (node->mount->filesystem == &embedded_fs) {
        tunix_stat status;
        stat(*node, status);
        if ((status.st_mode & TU_S_IFMT) != TU_S_IFREG || !(status.st_mode & 0111) ||
            (credentials && !permitted(*node, *credentials, 1)))
            return -TU_EACCES;
        // Exact embedded addresses preserve build-authenticated role identity.
        output = Image(node->data, node->data + node->bytes,
                       {uint64_t(status.st_size), status.st_mode, status.st_uid, status.st_gid,
                        bool(mount_restrictions(entry) & mount_nosuid)},
                       true);
        return 0;
    }
    return snapshot(entry, credentials ? credentials->user.effective : 0, output, credentials, 1);
}

long executable_image(const File& file, Image& output, const security::Credentials* credentials) {
    if (launch_executable(file)) {
        output = *static_cast<const Image*>(file.context);
        return 0;
    }
    if (file_image(file))
        return -TU_ENOTSUP; // This descriptor reads a snapshot, not the current inode bytes.
    if ((__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) == TU_O_WRONLY)
        return -TU_EBADF;
    const auto error = executable_image(file.entry, output, credentials);
    if (!error)
        fsnotify::location(file.entry, TU_IN_ACCESS);
    return error;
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
    output.st_nlink = (node.metadata_lock || node.links) ? node.links : directory(node) ? 2 : 1;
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

long information(const Path& path, tunix_fs_info& out) {
    if (!path)
        return -TU_ENOTSUP;
    const auto restrictions = mount_restrictions(path);
    const auto callback = path->node->mount->filesystem->information;
    if (!callback)
        return -TU_ENOTSUP;
    out = {};
    if (auto error = callback(*path->node, out))
        return error;
    out.filesystem = path->node->mount->device;
    out.flags |= mount_information_flags(restrictions);
    return 0;
}

Files* create_files() {
    return make<Files>();
}

Files* copy_files(Files& source) {
    auto* result = create_files();
    if (!result)
        return nullptr;
    unsigned cursor = initial_descriptors;
    for (;;) {
        unsigned missing = max_descriptors;
        {
            LockedIrq guard(source.lock);
            for (auto i = source.find(cursor, true); i < max_descriptors;
                 i = source.find(i + initial_descriptors - i % initial_descriptors, true)) {
                if (!result->slot(i)) {
                    missing = i;
                    break;
                }
            }
            if (missing == max_descriptors) {
                // A new leaf can have appeared below the preparation cursor.
                // Verify backing and take all owning references in one snapshot.
                for (auto i = source.find(initial_descriptors, true); i < max_descriptors;
                     i = source.find(i + initial_descriptors - i % initial_descriptors, true)) {
                    if (!result->slot(i)) {
                        missing = i;
                        break;
                    }
                }
                if (missing == max_descriptors) {
                    for (auto i = source.find(0, true); i < max_descriptors;
                         i = source.find(i + 1, true)) {
                        const auto entry = *source.lookup(i);
                        copy_slot(*entry.file);
                        retain_file(*entry.file);
                        result->set(i, entry);
                    }
                    return result;
                }
            }
        }
        if (prepare_slot(*result, result->overflow, missing)) {
            release(result);
            return nullptr;
        }
        cursor = missing + initial_descriptors - missing % initial_descriptors;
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
        if (__atomic_load_n(&file->flock_participating, __ATOMIC_ACQUIRE))
            whole_file_lock_close(*file);
        if (file->operations->close_last)
            file->operations->close_last(*file);
    }
    if (__atomic_sub_fetch(&file->references, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    if (file->notify_close)
        fsnotify::location(file->entry, (file->flags & TU_O_ACCMODE) == TU_O_RDONLY
                                            ? TU_IN_CLOSE_NOWRITE
                                            : TU_IN_CLOSE_WRITE);
    if (file->operations->release)
        file->operations->release(*file);
    file->~File();
    memory::deallocate(file);
}

void release(Files* files) {
    if (!files || __atomic_sub_fetch(&files->references, 1u, __ATOMIC_ACQ_REL))
        return;
    ipc::event_table_release(*files);
    for (auto fd = files->find(0, true); fd < max_descriptors; fd = files->find(fd + 1, true)) {
        auto* file = files->lookup(fd)->file;
        drop_slot(file);
        put(file);
    }
    release_branches(files->overflow);
    memory::deallocate(files);
}

bool attach_console(Files& files, MountNamespace* space) {
    auto base = space ? namespace_root(*space) : root();
    const bool opened = open(files, base, "/dev/console", TU_O_RDONLY, nullptr, false, 0666, 0022,
                             false, space) == 0 &&
                        open(files, base, "/dev/console", TU_O_WRONLY, nullptr, false, 0666, 0022,
                             false, space) == 1 &&
                        open(files, base, "/dev/console", TU_O_WRONLY, nullptr, false, 0666, 0022,
                             false, space) == 2;
    if (!opened)
        return false;
    for (int fd = 0; fd < 3; ++fd) {
        File* file = nullptr;
        if (get(files, fd, 0, file))
            return false;
        terminal::bootstrap_description(*file);
        put(file);
    }
    return true;
}

long install_pair(Files& files, File& first, File& second, bool cloexec, Transfer& transfer) {
    Reservation reservation{};
    if (const auto error = reserve_slots(files, 2, reservation, false))
        return error;
    const Descriptor entries[]{{&first, TU_RIGHT_ALL, cloexec}, {&second, TU_RIGHT_ALL, cloexec}};
    if (transfer.out(transfer.context, 0, reservation.slots(), 2 * sizeof(int)) &&
        commit_descriptors(files, reservation, entries))
        return 0;
    cancel_descriptors(files, reservation);
    return -TU_EFAULT;
}

long install_reference(Files& files, File& file, bool cloexec, uint64_t rights) {
    retain_file(file);
    const auto result = install(files, &file, cloexec, rights);
    if (result < 0)
        put(&file);
    return result;
}

bool launch_executable(const File& file) {
    return file.operations == &launch_ops;
}

bool account_stdio(const File& file) {
    if (terminal_file(file))
        return !terminal::pty::master(file);
    if (file.operations == &null_ops || file.operations == &zero_ops)
        return true;
    if (!file.node || !file.entry || file.operations != file.node->operations)
        return false;
    const auto kind = file.node->mode & TU_S_IFMT;
    return kind == TU_S_IFREG || kind == TU_S_IFIFO;
}

long install_launch_image(Files& files, const Path& entry, const Image& image, bool execute) {
    auto* file = make<File>();
    if (!file)
        return -TU_ENOMEM;
    auto* owned = make<Image>();
    if (!owned) {
        file->~File();
        memory::deallocate(file);
        return -TU_ENOMEM;
    }
    *owned = image;
    file->node = entry->node;
    file->entry = entry;
    file->context = owned;
    file->operations = execute ? &launch_ops : &image_ops;
    const uint64_t rights = execute ? TU_RIGHT_EXEC : TU_RIGHT_READ | TU_RIGHT_STAT | TU_RIGHT_SEEK;
    const long fd = install(files, file, false, rights);
    if (fd < 0)
        put(file);
    return fd;
}

const File& image_origin(const File& file) {
    return file.operations == &image_view_ops ? *static_cast<File*>(file.context) : file;
}

const Image* file_image(const File& file) {
    const auto& source = image_origin(file);
    return source.operations == &image_ops ? static_cast<const Image*>(source.context) : nullptr;
}

long reopen_image(Files& files, const Descriptor& source, uint64_t rights) {
    if ((rights & ~source.rights) || source.file->operations != &image_ops)
        return -TU_EPERM;
    auto* file = make<File>();
    if (!file)
        return -TU_ENOMEM;
    retain_file(*source.file);
    file->context = source.file;
    file->node = source.file->node;
    file->entry = source.file->entry;
    file->operations = &image_view_ops;
    const long fd = install(files, file, true, rights);
    if (fd < 0)
        put(file);
    return fd;
}

long pin_description(Files& files, int fd, uint64_t rights, Descriptor& result) {
    result = {};
    LockedIrq guard(files.lock);
    const auto* opened = files.lookup(fd);
    if (!opened)
        return -TU_EBADF;
    const auto& entry = *opened;
    if (rights & ~entry.rights)
        return -TU_EPERM;
    result = entry;
    retain_file(*result.file);
    return 0;
}

long delegate_worker(Files& parent, int source, Files& child, int target, uint64_t rights) {
    if (target < 0 || unsigned(target) >= max_descriptors)
        return -TU_EBADF;
    if (!child.slot(unsigned(target))) {
        if (const auto error = prepare_slot(child, child.overflow, unsigned(target)))
            return error;
    }
    if (child.lookup(target))
        return -TU_EEXIST;

    // The target table is private. Pin both lifetime and open-slot ownership
    // under the source lock, before a concurrent close can send the last EOF.
    LockedIrq guard(parent.lock);
    const auto* entry = parent.lookup(source);
    if (!entry)
        return -TU_EBADF;
    auto& file = *entry->file;
    if (((rights | TU_RIGHT_TRANSFER) & ~entry->rights) || file.operations->mandatory_cloexec ||
        launch_executable(file))
        return -TU_EPERM;
    if (!file.node && !file.operations->transferable && !ipc::worker_transport(file) &&
        !ipc::worker_scope(file) && !local_socket::worker_client(file))
        return -TU_ENOTSUP;
    if (!add_slot(file))
        return -TU_EOVERFLOW;
    retain_file(file);
    child.set(target, {&file, rights, false});
    return 0;
}

long get_transfer(Files& files, int fd, Descriptor& result, const File* channel) {
    result = {};
    LockedIrq guard(files.lock);
    const auto* opened = files.lookup(fd);
    if (!opened)
        return -TU_EBADF;
    const auto& entry = *opened;
    if (!(entry.rights & TU_RIGHT_TRANSFER))
        return -TU_EPERM;
    // Only the socketpair path maintains an in-flight reference graph.
    // A worker launch, service or pathname socket still admits leaves only.
    if (!entry.file->node && !entry.file->operations->transferable &&
        !(channel && ipc::worker_transport(*channel) && ipc::worker_transport(*entry.file)))
        return -TU_ENOTSUP;
    if (!add_slot(*entry.file))
        return -TU_EOVERFLOW;
    result = entry;
    result.reserved = result.close_on_exec = false;
    retain_file(*result.file);
    return 0;
}

void drop_transfer(Descriptor& descriptor) {
    auto* file = descriptor.file;
    descriptor = {};
    if (!file)
        return;
    drop_slot(file);
    put(file);
}

long install_received(Files& files, const Descriptor* descriptions, unsigned count, bool cloexec,
                      bool (*copyout)(void*, const int*, unsigned), void* context) {
    Reservation reservation{};
    // Plain recvmsg and credentials-only messages change no descriptor slots.
    // Still copy out the complete payload and any truncation indicators.
    if (!count)
        return copyout(context, reservation.slots(), 0) ? 0 : -TU_EFAULT;
    if (const auto error = reserve_slots(files, count, reservation, true))
        return error;
    const auto found = reservation.count;
    const auto* slots = reservation.slots();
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
                files.set(slots[i],
                          {descriptions[i].file, descriptions[i].rights,
                           cloexec || descriptions[i].file->operations->mandatory_cloexec});
            } else {
                files.set(slots[i], {});
            }
        }
    }
    return copied ? long(found) : -TU_EFAULT;
}

long reserve_descriptors(Files& files, unsigned count, Reservation& result) {
    if (!count || result.count) {
        return -TU_EINVAL;
    }
    return reserve_slots(files, count, result, false);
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
        auto& target = *files.slot(reservation.slots()[i]);
        if (!target.reserved || target.file) {
            debug::panic("vfs", "lost descriptor reservation");
        }
        auto entry = entries[i];
        entry.reserved = false;
        entry.close_on_exec |= entry.file->operations->mandatory_cloexec;
        retain_file(*entry.file);
        files.set(reservation.slots()[i], entry);
    }
    reservation.count = 0;
    return true;
}

void cancel_descriptors(Files& files, Reservation& reservation) {
    LockedIrq guard(files.lock);
    for (unsigned i = 0; i < reservation.count; ++i) {
        auto& target = *files.slot(reservation.slots()[i]);
        if (!target.reserved || target.file) {
            debug::panic("vfs", "lost descriptor reservation");
        }
        files.set(reservation.slots()[i], {});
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
    else
        output = {};
    if (file.operations->stat)
        file.operations->stat(file, output);
}

long get(Files& files, int fd, uint64_t required, File*& result) {
    result = nullptr;
    LockedIrq guard(files.lock);
    const auto* opened = files.lookup(fd);
    if (!opened)
        return -TU_EBADF;
    const auto& entry = *opened;
    if (required & ~entry.rights)
        return -TU_EPERM;
    retain_file(*entry.file);
    result = entry.file;
    return 0;
}

bool terminal_file(const File& file) {
    return terminal::pty::matches(file) || file.operations == &tty_ops ||
           file.operations == &tty_device_ops || file.operations == &tty_alias_ops;
}

long rights_get(Files& files, int fd, uint64_t& result) {
    LockedIrq guard(files.lock);
    const auto* entry = files.lookup(fd);
    if (!entry)
        return -TU_EBADF;
    result = entry->rights;
    return 0;
}

long rights_limit(Files& files, int fd, uint64_t rights) {
    if (rights & ~uint64_t(TU_RIGHT_ALL))
        return -TU_EINVAL;
    service_binding::FilesChange enrollment(files);
    {
        LockedIrq guard(files.lock);
        const auto* entry = files.lookup(fd);
        if (!entry)
            return -TU_EBADF;
        const auto previous = entry->rights;
        if (rights & ~previous)
            return -TU_EPERM;
        if (rights == previous)
            return 0;
    }
    enrollment.retire(fd);
    if (!(rights & TU_RIGHT_POLL))
        ipc::event_set_retire(files, fd);
    LockedIrq guard(files.lock);
    files.lookup(fd)->rights = rights;
    return 0;
}

// Validate and publish under one table lock. A concurrent close, dup2 or rights
// reduction must linearize on one side of this operation.
static long publish_alias(Files& files, int alias, unsigned flags, Reservation& reservation,
                          uint64_t inherited) {
    LockedIrq guard(files.lock);
    const auto* source = files.lookup(alias);
    if (!source)
        return -TU_EBADF;
    auto copy = *source;
    copy.rights &= inherited;
    const auto mode = flags & TU_O_ACCMODE;
    const auto source_mode = __atomic_load_n(&copy.file->flags, __ATOMIC_RELAXED) & TU_O_ACCMODE;
    if (mode != TU_O_WRONLY && (source_mode == TU_O_WRONLY || !(copy.rights & TU_RIGHT_READ)))
        return -TU_EACCES;
    if (mode != TU_O_RDONLY && (source_mode == TU_O_RDONLY || !(copy.rights & TU_RIGHT_WRITE)))
        return -TU_EACCES;
    if (mode == TU_O_RDONLY)
        copy.rights &= ~(TU_RIGHT_WRITE | TU_RIGHT_MAP_WRITE);
    if (mode == TU_O_WRONLY)
        copy.rights &= ~(TU_RIGHT_READ | TU_RIGHT_MAP_READ);
    copy.close_on_exec = (flags & TU_O_CLOEXEC) || copy.file->operations->mandatory_cloexec;
    copy_slot(*copy.file);
    retain_file(*copy.file);
    const int dest = reservation.slots()[0];
    files.set(dest, copy);
    reservation.count = 0;
    return dest;
}

long open(Files& files, const Path& base, const char* name, unsigned flags,
          const security::Credentials* credentials, bool confined, unsigned creation_mode,
          unsigned mask, bool secure, MountNamespace* space, uint64_t inherited, bool sink_only) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::vfs_open);
#endif
    constexpr unsigned allowed = TU_O_ACCMODE | TU_O_NONBLOCK | TU_O_APPEND | TU_O_DIRECTORY |
                                 TU_O_CLOEXEC | TU_O_CREAT | TU_O_EXCL | TU_O_TRUNC |
                                 TU_O_NOFOLLOW | TU_O_IMAGE | TU_O_IMAGE_SOURCE | TU_O_NOCTTY |
                                 TU_O_SYNC | TU_O_EXEC;
    if (flags & ~allowed || (flags & TU_O_ACCMODE) == TU_O_ACCMODE)
        return -TU_EINVAL;
    const bool exec_only = flags & TU_O_EXEC;
    if (exec_only && (flags & ~(TU_O_EXEC | TU_O_CLOEXEC | TU_O_NOFOLLOW)))
        return -TU_EINVAL;
    if ((flags & (TU_O_IMAGE | TU_O_IMAGE_SOURCE)) &&
        (flags &
         (TU_O_ACCMODE | TU_O_CREAT | TU_O_EXCL | TU_O_TRUNC | TU_O_APPEND | TU_O_DIRECTORY)))
        return -TU_EINVAL;
    if ((flags & (TU_O_IMAGE | TU_O_IMAGE_SOURCE)) == (TU_O_IMAGE | TU_O_IMAGE_SOURCE))
        return -TU_EINVAL;
    if ((flags & TU_O_TRUNC) && (flags & TU_O_ACCMODE) == TU_O_RDONLY)
        return -TU_EINVAL;
    if ((flags & (TU_O_CREAT | TU_O_DIRECTORY)) == (TU_O_CREAT | TU_O_DIRECTORY))
        return -TU_EINVAL;
    // Directory-relative opens under an application ceiling inherit the
    // directory's maximum rights. Reject effects such as truncation before
    // lookup, even if the resulting FD would have no write authority.
    const auto access = flags & TU_O_ACCMODE;
    const uint64_t required = exec_only               ? uint64_t(TU_RIGHT_EXEC)
                              : access == TU_O_RDWR   ? uint64_t(TU_RIGHT_READ | TU_RIGHT_WRITE)
                              : access == TU_O_WRONLY ? uint64_t(TU_RIGHT_WRITE)
                                                      : uint64_t(TU_RIGHT_READ);
    if (required & ~inherited)
        return -TU_EPERM;
    // Reserve memory and the descriptor before any visible creation/truncation.
    Reservation reservation;
    if (auto error = reserve_descriptors(files, 1, reservation))
        return error;
    auto* file = make<File>();
    if (!file) {
        cancel_descriptors(files, reservation);
        return -TU_ENOMEM;
    }
    file->operations = &directory_ops;
    file->flags = flags & (TU_O_ACCMODE | TU_O_NONBLOCK | TU_O_APPEND | TU_O_SYNC | TU_O_EXEC);
    const security::Credentials trusted{};
    const auto& authority = credentials ? *credentials : trusted;
    int alias = -1;
    bool retry_creation = false, truncated = false;
    Walk walk(credentials);
    auto prepare = [&](bool allow_create) -> long {
        Path node, parent;
        char leaf[TU_NAME_MAX + 1];
        bool created = false;
        const bool exclusive = (flags & (TU_O_CREAT | TU_O_EXCL)) == (TU_O_CREAT | TU_O_EXCL);
        auto trust = PathTrust::ordinary;
        if (secure && (flags & TU_O_IMAGE_SOURCE))
            trust = PathTrust::library;
        else if (secure && (flags & TU_O_IMAGE))
            trust = PathTrust::strict;
        auto error =
            resolve_view_locked(space ? &namespace_topology_locked(*space) : nullptr, base, name,
                                node, credentials, confined, !exclusive && !(flags & TU_O_NOFOLLOW),
                                flags & TU_O_CREAT ? &parent : nullptr, leaf, trust, &walk);
        // An ambient write in a read-only worker may only discard bytes.
        // Check the resolved inode under the same topology lease as open.
        // In particular a missing O_CREAT name must never reach creation.
        if (sink_only &&
            (error || node->node->mount != &worker_dev_mount ||
             (node->node->operations != &null_ops && node->node->operations != &zero_ops)))
            return -TU_EPERM;
        if (error) {
            if (error != -TU_ENOENT || !(flags & TU_O_CREAT) || !parent)
                return error;
            if (!allow_create) {
                retry_creation = true;
                return -TU_ENOENT;
            }
            if ((flags & (TU_O_IMAGE | TU_O_IMAGE_SOURCE | TU_O_EXEC)) &&
                parent->node->mount->filesystem->deferred)
                return -TU_EACCES;
            error = create_node_locked(parent, leaf, TU_S_IFREG | (creation_mode & 07777), mask,
                                       nullptr, authority, node, walk, file, flags);
            if (error)
                return error;
            created = true;
        }
        if (exclusive && !created)
            return -TU_EEXIST;
        if ((node->node->mode & TU_S_IFMT) == TU_S_IFLNK)
            return -TU_ELOOP;
        const auto restrictions = mount_restrictions(node);
        if (((flags & (TU_O_IMAGE | TU_O_IMAGE_SOURCE | TU_O_EXEC)) &&
             (restrictions & mount_noexec)) ||
            (((node->node->mode & TU_S_IFMT) == TU_S_IFCHR ||
              (node->node->mode & TU_S_IFMT) == TU_S_IFBLK) &&
             (restrictions & mount_nodev)))
            return -TU_EACCES;
        if ((flags & TU_O_DIRECTORY) && !directory(*node))
            return -TU_ENOTDIR;
        if (exec_only && (node->node->mode & TU_S_IFMT) != TU_S_IFREG)
            return -TU_EACCES;
        // A filesystem socket node supplies a name for connect, not a file
        // description that open can use to access a live endpoint.
        if ((node->node->mode & TU_S_IFMT) == TU_S_IFSOCK)
            return -TU_ENXIO;
        if (directory(*node) &&
            ((flags & TU_O_ACCMODE) != TU_O_RDONLY || (flags & (TU_O_CREAT | TU_O_TRUNC))))
            return -TU_EISDIR;
        if ((node->node->mode & TU_S_IFMT) == TU_S_IFREG && (restrictions & mount_readonly) &&
            ((flags & TU_O_ACCMODE) != TU_O_RDONLY || (flags & TU_O_TRUNC)))
            return -TU_EROFS;
        const auto mode = flags & TU_O_ACCMODE;
        const unsigned access = exec_only             ? 1
                                : mode == TU_O_RDONLY ? 4
                                : mode == TU_O_WRONLY ? 2
                                                      : 6;
        // O_CREAT succeeds with its requested access even if the new mode removes it.
        if (!created && credentials && !permitted(*node->node, authority, access))
            return -TU_EACCES;
        if (fd_alias_directory(node->parent)) {
            if (flags & (TU_O_IMAGE | TU_O_IMAGE_SOURCE))
                return -TU_EINVAL;
            alias = int(node->node->device);
            return 0;
        }
        file->entry = node;
        file->node = node->node;
        if (exec_only)
            return 0; // Publish pathname-backed executable authority only.
        file->operations = node->node->operations;
        if (file->operations->open)
            if (auto error = file->operations->open(*file, flags))
                return error;
        if (!created && (flags & TU_O_TRUNC) && (node->node->mode & TU_S_IFMT) == TU_S_IFREG) {
            // A deferred provider receives O_TRUNC in the single OPEN request.
            if (!node->node->mount->filesystem->deferred) {
                FileSizeLimit limit;
                if (auto error = truncate(*file, 0, limit))
                    return error;
            }
            truncated = true;
        }
        if (flags & (TU_O_IMAGE | TU_O_IMAGE_SOURCE)) {
            auto* owned = make<Image>();
            if (!owned)
                return -TU_ENOMEM;
            long error = 0;
            if (node->node->mount->filesystem == &embedded_fs &&
                (node->node->mode & TU_S_IFMT) == TU_S_IFREG)
                *owned = Image(node->node->data, node->node->data + node->node->bytes, {}, true);
            else
                error = snapshot(node, authority.user.effective, *owned, credentials, 4,
                                 bool(flags & TU_O_IMAGE_SOURCE));
            if (error) {
                owned->~Image();
                memory::deallocate(owned);
                return error;
            }
            file->operations = &image_ops;
            file->context = owned;
        }
        return 0;
    };
    long error;
    if ((flags & (TU_O_CREAT | TU_O_EXCL)) == (TU_O_CREAT | TU_O_EXCL)) {
        // Only a creation can succeed. Acquire the namespace writer once,
        // avoiding a second walk of the same miss and its credentials.
        error = walk.run(true, space, base, {}, [&] { return prepare(true); });
    } else {
        error = walk.run(false, space, base, {}, [&] { return prepare(false); });
    }
    if (retry_creation) {
        // A competing creator/rename can win between leases. Rewalk and
        // recheck all credentials and flags before the sole mutating attempt.
        error = walk.run(true, space, base, {}, [&] { return prepare(true); });
    }
    if (!error && alias >= 0) {
        error = publish_alias(files, alias, flags, reservation, inherited);
        if (reservation.count)
            cancel_descriptors(files, reservation);
        put(file);
        return error;
    }
    if (!error && file->operations->open_unlocked)
        error = file->operations->open_unlocked(*file, flags, authority);
    const auto fd = reservation.slots()[0];
    const uint64_t rights =
        exec_only ? TU_RIGHT_EXEC | TU_RIGHT_STAT | TU_RIGHT_TRANSFER : TU_RIGHT_ALL;
    // This is a fresh description and an exclusively reserved slot. Publish
    // OPEN before another thread can use it, after every fallible open step.
    if (!error) {
        file->notify_close = true;
        fsnotify::location(file->entry, TU_IN_OPEN);
        if (truncated)
            fsnotify::location(file->entry, TU_IN_MODIFY);
    }
    Descriptor description{file, rights & inherited, bool(flags & TU_O_CLOEXEC)};
    if (!error && !commit_descriptors(files, reservation, &description))
        error = -TU_EIO;
    if (reservation.count)
        cancel_descriptors(files, reservation);
    if (!error && file->operations->opened)
        file->operations->opened(*file, flags);
    put(file);
    return error ? error : fd;
}

// A provider may commit a replacement in FLUSH. Wait only after removing
// the descriptor and releasing both gates. The final reference drop can
// enqueue RELEASE, which by itself supplies no completion or error status.
static long finish_close(File* file) {
    const auto error = file->operations->flush ? file->operations->flush(*file) : 0;
    put(file);
    return error;
}

long close(Files& files, int fd) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::vfs_close);
#endif
    if (fd < 0 || unsigned(fd) >= max_descriptors)
        return -TU_EBADF;
    service_binding::FilesChange enrollment(files);
    enrollment.retire(fd);
    ipc::event_set_retire(files, fd);
    File* old;
    bool notify;
    {
        LockedIrq guard(files.lock);
        const auto* entry = files.lookup(fd);
        if (!entry)
            return -TU_EBADF;
        old = entry->file;
        notify = record_close(files, old);
        drop_slot(old);
        files.set(fd, {});
    }
    enrollment.release();
    if (notify)
        record_notify();
    return finish_close(old);
}

void close_range(Files& files, unsigned first, unsigned last) {
    while (first <= last) {
        unsigned fd;
        {
            LockedIrq guard(files.lock);
            fd = files.find(first, true);
        }
        if (fd == max_descriptors || fd > last)
            break;
        close(files, int(fd));
        first = fd + 1;
    }
}

void cloexec_range(Files& files, unsigned first, unsigned last) {
    // Follow occupancy, not RLIMIT_NOFILE. An older descriptor may still
    // exist above today's soft limit. Limit IRQ-off work to one leaf's
    // worth of slots per batch, as close_exec does for retiring entries.
    while (first <= last) {
        LockedIrq guard(files.lock);
        for (unsigned scanned = 0; scanned < initial_descriptors; ++scanned) {
            const auto fd = files.find(first, true);
            if (fd == max_descriptors || fd > last)
                return;
            if (auto* entry = files.lookup(fd))
                entry->close_on_exec = true;
            first = fd + 1;
        }
    }
}

void close_exec(Files& files) {
    // Exec either prepares an unpublished table or has retired its siblings
    // and unshared CLONE_FILES. No caller can publish into a processed batch.
    if (__atomic_load_n(&files.process_owners, __ATOMIC_ACQUIRE) != 1)
        debug::panic("vfs", "close-on-exec with shared descriptor table");
    {
        service_binding::FilesChange enrollment(files);
        enrollment.retire_all();
        ipc::event_set_retire(files, -1);
    }
    unsigned next = 0;
    while (next < max_descriptors) {
        File* retired[initial_descriptors];
        unsigned count = 0;
        bool notify = false;
        {
            LockedIrq guard(files.lock);
            for (unsigned scanned = 0; scanned < initial_descriptors; ++scanned) {
                next = files.find(next, true);
                if (next == max_descriptors)
                    break;
                const auto fd = next++;
                const auto& entry = *files.lookup(fd);
                if (!entry.close_on_exec)
                    continue;
                auto* file = entry.file;
                retired[count++] = file;
                notify |= record_close(files, file);
                drop_slot(file);
                files.set(fd, {});
            }
        }
        if (notify)
            record_notify();
        for (unsigned i = 0; i < count; ++i)
            put(retired[i]);
    }
}

long duplicate(Files& files, int fd, int minimum, int target, bool cloexec, bool fcntl_minimum) {
    // POSIX self-dup validates an existing descriptor without replacing it.
    // Gnulib uses this as a validity probe when select checks socket readiness.
    if (fd < 0 || target >= int(max_descriptors))
        return -TU_EBADF;
    if (target == fd) {
        LockedIrq guard(files.lock);
        return files.lookup(fd) ? fd : -TU_EBADF;
    }
    const auto limit = user::descriptor_limit(files);
    if (target >= 0 && unsigned(target) >= limit)
        return -TU_EBADF;
    service_binding::FilesChange enrollment(files);
    if (target >= 0) {
        {
            LockedIrq guard(files.lock);
            if (!files.lookup(fd))
                return -TU_EBADF;
        }
        enrollment.retire(target);
        ipc::event_set_retire(files, target);
    }
    for (;;) {
        File* retired = nullptr;
        bool notify = false;
        int selected = target;
        bool missing;
        {
            LockedIrq guard(files.lock);
            const auto* source = files.lookup(fd);
            if (!source)
                return -TU_EBADF;
            if (selected < 0) {
                if (minimum < 0 || (fcntl_minimum && unsigned(minimum) >= limit))
                    return -TU_EINVAL;
                selected = int(files.find(unsigned(minimum), false));
                if (unsigned(selected) >= limit)
                    return -TU_EMFILE;
            }
            const auto* destination = files.slot(selected);
            missing = !destination;
            if (destination) {
                if (destination->reserved)
                    return -TU_EBUSY;
                auto entry = *source;
                entry.close_on_exec = cloexec || entry.file->operations->mandatory_cloexec;
                copy_slot(*entry.file);
                retain_file(*entry.file);
                retired = destination->file;
                notify = record_close(files, retired);
                drop_slot(retired);
                files.set(selected, entry);
            }
        }
        if (!missing) {
            enrollment.release();
            if (notify)
                record_notify();
            // dup2 already committed the new fd and suppresses close errors,
            // but the old descriptor still owes its provider a close.
            if (retired)
                (void)finish_close(retired);
            return selected;
        }
        if (const auto error = prepare_slot(files, files.overflow, unsigned(selected)))
            return error;
        // Revalidate the source and select the lowest free slot after growth.
    }
}

static long change_status(Files& files, int fd, uint64_t value, unsigned mask) {
    File* file;
    const auto error = get(files, fd, TU_RIGHT_SETFL, file);
    if (error)
        return error;
    const auto update_flags = [&]() -> long {
        if (value & ~(uint64_t(TU_O_ACCMODE) | TU_O_NONBLOCK | TU_O_APPEND | TU_O_SYNC))
            return -TU_EINVAL;
        if (file->append_only && (mask & TU_O_APPEND) && !(value & TU_O_APPEND))
            return -TU_EPERM;
        if (!lock(file->flags_lock))
            return -TU_EINTR;
        __atomic_store_n(&file->flags,
                         (__atomic_load_n(&file->flags, __ATOMIC_RELAXED) & ~mask) |
                             unsigned(value & mask),
                         __ATOMIC_RELEASE);
        file->flags_lock.unlock();
        return 0;
    };
    long result;
    {
        service_binding::DescriptionChange changing(*file);
        result = update_flags();
        if (!result)
            changing.published(__atomic_load_n(&file->flags, __ATOMIC_ACQUIRE));
    }
    put(file); // Final backend release cannot retain the authority gate.
    return result;
}

long set_nonblocking(Files& files, int fd, bool enabled) {
    return change_status(files, fd, enabled ? TU_O_NONBLOCK : 0, TU_O_NONBLOCK);
}

long fcntl(Files& files, int fd, int command, uint64_t value) {
    if (command == TU_F_DUPFD || command == TU_F_DUPFD_CLOEXEC)
        return value > INT32_MAX
                   ? -TU_EINVAL
                   : duplicate(files, fd, int(value), -1, command == TU_F_DUPFD_CLOEXEC, true);
    if (command == TU_F_SETFL)
        return change_status(files, fd, value, TU_O_NONBLOCK | TU_O_APPEND);
    LockedIrq guard(files.lock);
    auto* opened = files.lookup(fd);
    if (!opened)
        return -TU_EBADF;
    auto& entry = *opened;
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
    if (!bytes && !file.operations->read_empty)
        return 0;
    const auto result =
        file.operations->read ? file.operations->read(file, transfer, bytes) : -TU_EINVAL;
    if (result > 0)
        fsnotify::location(file.entry, TU_IN_ACCESS);
    return result;
}

long write(File& file, Transfer& transfer, size_t bytes) {
    if (file.node && (file.node->mode & TU_S_IFMT) == TU_S_IFREG &&
        (mount_restrictions(file.entry) & mount_readonly))
        return -TU_EROFS;
    if ((__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) == TU_O_RDONLY)
        return -TU_EBADF;
    if (bytes > INT64_MAX)
        return -TU_EINVAL;
    if (!bytes && !file.operations->write_empty)
        return 0;
    const auto result =
        file.operations->write ? file.operations->write(file, transfer, bytes) : -TU_EROFS;
    if (result > 0)
        fsnotify::location(file.entry, TU_IN_MODIFY);
    return result;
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

long advise(Files& files, int fd, int64_t offset, int64_t length, unsigned hint) {
    if (offset < 0 || length < 0 || hint > TU_FADV_NOREUSE)
        return -TU_EINVAL;
    File* file;
    const auto rights = TU_RIGHT_STAT | (hint == TU_FADV_WILLNEED ? TU_RIGHT_READ : 0);
    if (auto error = get(files, fd, rights, file))
        return error;
    const auto type = file->node ? file->node->mode & TU_S_IFMT : unsigned(TU_S_IFIFO);
    long result = 0;
    if (type == TU_S_IFIFO || type == TU_S_IFSOCK)
        result = -TU_ESPIPE;
    else if (type != TU_S_IFREG)
        result = -TU_EINVAL;
    else if (hint <= TU_FADV_SEQUENTIAL)
        __atomic_store_n(&file->read_advice, hint, __ATOMIC_RELAXED);
    else if (hint == TU_FADV_WILLNEED && file->operations->prefetch)
        file->operations->prefetch(*file, offset, length);
    put(file);
    return result;
}

long seek(File& file, int64_t offset, int origin) {
    if ((!file.node && !file.operations->seekable) ||
        (file.node && ((file.node->mode & TU_S_IFMT) == TU_S_IFCHR ||
                       (file.node->mode & TU_S_IFMT) == TU_S_IFBLK ||
                       (file.node->mode & TU_S_IFMT) == TU_S_IFIFO)))
        return -TU_ESPIPE;
    if (file.node && directory(*file.node) && (origin != TU_SEEK_SET || offset != 0))
        return -TU_EINVAL;
    int64_t old;
    if (!position_begin(file, old))
        return -TU_EINTR;
    if (origin == TU_SEEK_DATA || origin == TU_SEEK_HOLE) {
        long result;
        const bool data = origin == TU_SEEK_DATA;
        if (offset < 0)
            result = -TU_ENXIO;
        else if (file.operations->seek_range)
            result = file.operations->seek_range(file, offset, data);
        else {
            tunix_stat metadata;
            stat(file, metadata);
            result = offset >= metadata.st_size ? -TU_ENXIO : data ? offset : metadata.st_size;
        }
        position_end(file, result < 0 ? old : result);
        return result;
    }
    tunix_stat metadata;
    stat(file, metadata);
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

// Backends supply byte cookies and backing identities. Cross covers in the
// descriptor's original namespace, even if another process received the FD.
// Caller holds the topology lease but no backend directory lock.
static long visible_entry(File& file, tunix_dirent& entry) {
    Path visible;
    const auto& fs = *file.node->mount->filesystem;
    auto* topology = file.entry.view()->publication;
    if (equal(entry.d_name, "."))
        visible = file.entry;
    else if (equal(entry.d_name, ".."))
        visible = parent_published(file.entry);
    else if (!fs.deferred && !fd_alias_directory(file.entry.get()) &&
             (!fs.entry_identity ||
              (topology && topology->may_cover_child(file.entry, entry.d_ino)))) {
        const auto error = fs.lookup(*file.entry, entry.d_name, visible);
        if (error && error != -TU_ENOENT)
            return error;
        if (!error)
            visible = cross_published(file.entry.within(visible.get()));
    }
    if (visible) {
        entry.d_ino = visible->node->inode;
        entry.d_type = (visible->node->mode & TU_S_IFMT) >> 12;
    }
    return 0;
}

static long prepare_entries(File& file, int64_t position, tunix_dirent* records, size_t capacity,
                            MountNamespace* space) {
    const auto& fs = *file.node->mount->filesystem;
    // User providers cannot host submounts. Only dot and dot-dot need
    // topology translation, after the provider has filled the batch.
    long supplied = 0;
    if (fs.deferred) {
        __builtin_memset(records, 0, sizeof(*records) * capacity);
        supplied = fs.deferred->entries(file, position, records, capacity);
        if (supplied <= 0)
            return supplied;
    }
    NamespaceRead topology(space, file.entry);
    if (!fs.deferred) {
        if (!fs.entry_batch)
            capacity = 1;
        __builtin_memset(records, 0, sizeof(*records) * capacity);
    }
    const long count = fs.deferred      ? supplied
                       : fs.entry_batch ? fs.entry_batch(file, position, records, capacity)
                                        : fs.entry(file, position, records[0]);
    if (count <= 0)
        return count;
    if (size_t(count) > capacity)
        return -TU_EIO;
    for (long i = 0; i < count; ++i) {
        auto& entry = records[i];
        bool terminated = false;
        for (auto c : entry.d_name) {
            if (!c) {
                terminated = true;
                break;
            }
        }
        if (!terminated || entry.d_reclen != sizeof(entry) ||
            (fs.deferred ? entry.d_off <= 0 || entry.d_off == position : entry.d_off <= position))
            return i ? i : -TU_EIO;
        if (space && file.entry.view()) {
            if (auto error = visible_entry(file, entry))
                return i ? i : error;
        }
        position = entry.d_off;
    }
    return count;
}

static long read_entries(File& file, Transfer& transfer, size_t bytes, MountNamespace* space,
                         EntryWriter encode) {
    if (!file.node || !directory(*file.node))
        return -TU_ENOTDIR;
    if (!encode && bytes < sizeof(tunix_dirent))
        return -TU_EINVAL;
    int64_t position;
    if (!position_begin(file, position))
        return -TU_EINTR;

    // Stage at most one page under each read lease. A longer request takes
    // more turns. Never hold the topology lease over a potential user fault.
    constexpr size_t window = memory::page_size / sizeof(tunix_dirent);
    static_assert(window > 0);
    tunix_dirent records[window];
    size_t done = 0;
    while (encode ? done < bytes || !done : bytes - done >= sizeof(tunix_dirent)) {
        const auto room = encode ? window : (bytes - done) / sizeof(tunix_dirent);
        const auto count =
            prepare_entries(file, position, records, room < window ? room : window, space);
        if (count <= 0) {
            position_end(file, position);
            return done ? long(done) : count;
        }
        // Preserve the prefix on a fault in a later record. Neither a failed
        // copy nor speculative enumeration advances the shared description.
        for (long i = 0; i < count; ++i) {
            const auto& entry = records[i];
            const auto written = encode ? encode(transfer, done, bytes - done, entry)
                                 : transfer.out(transfer.context, done, &entry, sizeof(entry))
                                     ? long(sizeof(entry))
                                     : -TU_EFAULT;
            if (written <= 0 || size_t(written) > bytes - done) {
                position_end(file, position);
                return done ? long(done) : written < 0 ? written : -TU_EIO;
            }
            position = entry.d_off;
            done += size_t(written);
        }
    }
    position_end(file, position);
    return long(done);
}

long entries(File& file, Transfer& transfer, size_t bytes, MountNamespace* space,
             EntryWriter encode) {
    const auto result = read_entries(file, transfer, bytes, space, encode);
    if (result >= 0)
        fsnotify::location(file.entry, TU_IN_ACCESS);
    return result;
}
}

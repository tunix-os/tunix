// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "worker.hpp"
#include "exec_arguments.hpp"
#include "user_internal.hpp"
#include <kernel/heap.hpp>
#include <tunix/crypto/sha256.hpp>
#include <new>

namespace kernel::ipc {
static constinit Namespace initial;

Namespace& current_namespace() {
    auto* domain = user::current_task()->process->domain;
    return domain ? domain->names : initial;
}
}

namespace kernel::user::confinement {
namespace {
constexpr uint64_t library_rights = TU_RIGHT_READ | TU_RIGHT_STAT | TU_RIGHT_MAP_READ;

struct SocketGrant {
    task_resource::Ticket charge;
    ipc::IpcName name;
    vfs::Path target;
};

struct Source {
    task_resource::Ticket charge;
    ipc::IpcName name;
    ObjectNode by_file;
    vfs::Descriptor slot;
    vfs::Image program; // Nonempty only for an exact Linux exec grant.

    ~Source() {
        vfs::drop_transfer(slot);
    }
};

template <class T> T* allocate(size_t extra = 0) {
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(T) + extra) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(T) + extra, alignof(T));
    if (!storage)
        return nullptr;
    auto* result = new (storage) T;
    result->charge = static_cast<task_resource::Ticket&&>(charge);
    result->charge.commit();
    return result;
}

template <class T> void release(T* object) {
    object->charge.retire();
    object->~T();
    memory::deallocate(object);
}

// A qualification grants no capabilities. Its identity is a whole execution
// closure, independent of package names, file paths on the host or ELF notes.
// Only a native administrator can publish one for this boot.
struct Qualification {
    task_resource::Ticket charge;
    ipc::IpcName index;
    char digest[32];
};

SpinLock approvals_lock;
constinit ipc::IpcNames approvals;

struct Measurement {
    tunix::crypto::Sha256 hash;

    void begin() {
        // Version changes invalidate evidence from a different admission ABI.
        constexpr char label[] = "Tunix Linux DSO qualification v1";
        hash.init();
        hash.update(label, sizeof(label));
    }

    long add(const char* guest, const vfs::Image& image) {
        uint8_t digest[32];
        if (auto error = image.sha256(digest))
            return error;
        hash.update(guest, string_bytes(guest)); // Includes the NUL delimiter.
        hash.update(digest, sizeof(digest));
        return 0;
    }

    bool approved() {
        uint8_t digest[32];
        hash.finish(digest);
        const auto* bytes = reinterpret_cast<const char*>(digest);
        const auto key = ipc::IpcNames::key(bytes, sizeof(digest));
        LockedIrq guard(approvals_lock);
        return approvals.find(key, bytes, sizeof(digest));
    }
};

long path(Process& parent, uintptr_t pointer, Arguments& name) {
    if (auto error = name.append_user(*parent.space, pointer))
        return error == -TU_E2BIG ? -TU_ENAMETOOLONG : error;
    return name.used > 1 && name.data[0] == '/' ? 0 : -TU_EINVAL;
}
}

long qualification_control(Process& caller, uintptr_t address, bool withdraw) {
    char digest[32];
    if (!copy_from(*caller.space, digest, address, sizeof(digest)))
        return -TU_EFAULT;
    auto* next = withdraw ? nullptr : allocate<Qualification>();
    if (!withdraw && !next)
        return -TU_ENOMEM;
    if (next) {
        __builtin_memcpy(next->digest, digest, sizeof(digest));
        next->index.text = next->digest;
        next->index.length = sizeof(digest);
        next->index.owner = next;
    }
    const auto key = ipc::IpcNames::key(digest, sizeof(digest));
    {
        LockedIrq guard(approvals_lock);
        auto* current = static_cast<Qualification*>(approvals.find(key, digest, sizeof(digest)));
        if (withdraw && current) {
            approvals.remove(current->index, key);
            next = current;
        } else if (!withdraw && !current) {
            approvals.insert(next->index, key);
            next = nullptr;
        }
    }
    if (next)
        release(next);
    return 0;
}

// Immutable, prepared before the first task. Hold open slots as well as
// references. A rename, close or FD reuse in the broker cannot change the
// bytes available to the worker's loader. A second index makes map admission
// logarithmic even in a large dependency graph with multiple aliases.
struct Sources {
    task_resource::Ticket charge;
    ipc::IpcNames paths;
    ipc::IpcNames sockets;
    ObjectIndex files;
    vfs::Image interpreter;

    ~Sources() {
        while (auto* socket = static_cast<SocketGrant*>(sockets.take_first()))
            release(socket);
        while (auto* source = static_cast<Source*>(paths.take_first())) {
            if (source->by_file.object)
                files.remove(source->by_file);
            release(source);
        }
    }

    long connect_grant(Process& parent, const tunix_worker_socket& input) {
        Arguments source(TU_PATH_MAX + sizeof(uintptr_t));
        Arguments name(TU_UNIX_PATH_MAX + sizeof(uintptr_t));
        if (auto error = path(parent, uintptr_t(input.source), source))
            return error;
        if (auto error = path(parent, uintptr_t(input.target), name))
            return error;
        if (name.used > TU_UNIX_PATH_MAX)
            return -TU_ENAMETOOLONG;
        const auto length = name.used - 1;
        const auto key = ipc::IpcNames::key(name.data, length);
        if (sockets.find(key, name.data, length))
            return -TU_EEXIST;
        auto authority = credentials(parent);
        vfs::Path endpoint;
        if (auto error = vfs::resolve(current_directory(parent), source.data, endpoint, &authority,
                                      false, false, parent.filesystem->mounts))
            return error;
        if ((endpoint->node->mode & TU_S_IFMT) != TU_S_IFSOCK)
            return -TU_ENOTSOCK;
        if (!vfs::permitted(*endpoint->node, authority, 2))
            return -TU_EACCES;
        auto* grant = allocate<SocketGrant>(name.used);
        if (!grant)
            return -TU_ENOMEM;
        auto* text = reinterpret_cast<char*>(grant + 1);
        __builtin_memcpy(text, name.data, name.used);
        grant->name.text = text;
        grant->name.length = length;
        grant->name.owner = grant;
        grant->target.swap(endpoint);
        sockets.insert(grant->name, key);
        return 0;
    }

    Source* find(const char* name) {
        const auto length = string_bytes(name) - 1;
        return static_cast<Source*>(paths.find(ipc::IpcNames::key(name, length), name, length));
    }

    long add(Process& parent, const tunix_worker_library& input, uint64_t rights,
             const vfs::Image* initial = nullptr, const char** retained = nullptr,
             Measurement* measurement = nullptr) {
        Arguments name(TU_PATH_MAX + sizeof(uintptr_t));
        if (auto error = path(parent, uintptr_t(input.path), name))
            return error;
        const auto length = name.used - 1;
        const auto key = ipc::IpcNames::key(name.data, length);
        if (paths.find(key, name.data, length))
            return -TU_EEXIST;
        auto* entry = allocate<Source>(name.used);
        if (!entry)
            return -TU_ENOMEM;
        if (initial) {
            // Already acquired under the supervisor's image lock. Do not
            // look up the numeric launch FD a second time.
            entry->program = *initial;
        } else {
            auto error = vfs::get_transfer(*parent.files, input.source, entry->slot);
            if (!error) {
                auto& file = *entry->slot.file;
                if (input.reserved == TU_WORKER_LINUX_PROGRAM) {
                    const auto authority = credentials(parent);
                    error = !(entry->slot.rights & TU_RIGHT_EXEC) || vfs::launch_executable(file)
                                ? -TU_EPERM
                                : vfs::executable_image(file, entry->program, &authority);
                    vfs::drop_transfer(entry->slot);
                } else if (!vfs::file_image(file) || (rights & ~entry->slot.rights) ||
                           !admitted(parent, file))
                    error = -TU_EPERM;
                else if (measurement)
                    error = measurement->add(name.data, *vfs::file_image(file));
            }
            if (error) {
                release(entry);
                return error;
            }
        }
        auto* text = reinterpret_cast<char*>(entry + 1);
        __builtin_memcpy(text, name.data, name.used);
        entry->name.text = text;
        entry->name.length = length;
        entry->name.owner = entry;
        paths.insert(entry->name, key);
        if (retained)
            *retained = text;
        const auto id = uintptr_t(entry->slot.file);
        if (id && !files.find(id))
            files.insert(entry->by_file, id, entry);
        return 0;
    }
};

bool socket_target(const Process& p, const char* name, vfs::Path& result) {
    if (!p.domain || !p.domain->sources || name[0] != '/')
        return false;
    const auto length = string_bytes(name) - 1;
    auto& sockets = p.domain->sources->sockets;
    auto* grant =
        static_cast<SocketGrant*>(sockets.find(ipc::IpcNames::key(name, length), name, length));
    if (!grant)
        return false;
    result = grant->target;
    return true;
}

bool admitted(const Process& p, const vfs::File& file, const char** label) {
    // Linux EXEC means catalog selection only, even for processes allowed
    // to spawn. No ordinary FD, path or SCM_RIGHTS import authorizes code.
    if (p.space->abi != ExecutionAbi::linux_x86_64 && allows(p, TU_ALLOW_EXEC))
        return true;
    if (!p.domain || !p.domain->sources)
        return false;
    const auto* match = p.domain->sources->files.find(uintptr_t(&vfs::image_origin(file)));
    if (match && label && p.space->abi == ExecutionAbi::linux_x86_64)
        *label = static_cast<const Source*>(match->object)->name.text;
    return match;
}

// GNU $ORIGIN often contains "../" components. Resolve these only inside
// the flat, immutable name catalog, where there are no symlinks. If it
// misses, the ordinary VFS lookup must still see the original spelling.
static long alias(Sources& sources, const char* name, Source*& entry) {
    const char* cursor = name;
    while (*cursor && !(*cursor == '/' && (cursor[1] == '.' || cursor[1] == '/')))
        ++cursor;
    if (!*cursor)
        return 0;
    Arguments path(TU_PATH_MAX);
    if (auto error = path.reserve(string_bytes(name), 0))
        return error;
    size_t bytes = 0;
    cursor = name;
    while (*cursor) {
        ++cursor;
        const auto* begin = cursor;
        while (*cursor && *cursor != '/')
            ++cursor;
        const size_t count = cursor - begin;
        if (!count || (count == 1 && *begin == '.'))
            continue;
        if (count == 2 && begin[0] == '.' && begin[1] == '.') {
            if (!bytes)
                return 0;
            while (bytes && path.data[--bytes] != '/') {
            }
        } else {
            path.data[bytes++] = '/';
            __builtin_memcpy(path.data + bytes, begin, count);
            bytes += count;
        }
    }
    path.data[bytes] = 0;
    entry = sources.find(path.data);
    return 0;
}

long library(Process& p, const char* name) {
    if (!p.domain->sources)
        return -TU_ENOENT;
    auto* entry = p.domain->sources->find(name);
    if (!entry && p.space->abi == ExecutionAbi::linux_x86_64)
        if (auto error = alias(*p.domain->sources, name, entry))
            return error;
    if (!entry || !entry->slot.file)
        return -TU_ENOENT;
    if (p.space->abi == ExecutionAbi::linux_x86_64)
        return vfs::reopen_image(*p.files, entry->slot, library_rights | TU_RIGHT_SEEK);
    return vfs::install_reference(*p.files, *entry->slot.file, true, library_rights);
}

long executable(Process& p, const char* path, vfs::Image& image, const vfs::Image*& loader,
                const char*& name) {
    auto* sources = p.domain ? p.domain->sources : nullptr;
    if (!sources || !allows(p, TU_ALLOW_EXEC))
        return -TU_EPERM;
    auto* entry = sources->find(path);
    if (!entry || !entry->program.size())
        return -TU_ENOENT;
    image = entry->program;
    loader = sources->interpreter.size() ? &sources->interpreter : nullptr;
    name = entry->name.text;
    return 0;
}

long create(Process& parent, const tunix_linux_worker& extended, Domain*& domain,
            const vfs::Image& program, const vfs::Image& interpreter, const char*& name) {
    const auto& request = extended.base;
    domain = allocate<Domain>();
    if (!domain)
        return -TU_ENOMEM;
    if (request.hostname) {
        Arguments name(sizeof(domain->hostname) + sizeof(uintptr_t));
        if (auto error = name.append_user(*parent.space, uintptr_t(request.hostname)))
            return error == -TU_E2BIG ? -TU_ENAMETOOLONG : error;
        if (name.used == 1)
            return -TU_EINVAL;
        for (size_t i = 0; i + 1 < name.used; ++i)
            if (name.data[i] < '!' || name.data[i] > '~')
                return -TU_EINVAL;
        __builtin_memcpy(domain->hostname, name.data, name.used);
    } else if (parent.domain) {
        __builtin_memcpy(domain->hostname, parent.domain->hostname, sizeof(domain->hostname));
    }
    if (!request.library_count && !extended.program && !extended.socket_count)
        return 0;
    domain->sources = allocate<Sources>();
    if (!domain->sources)
        return -TU_ENOMEM;
    for (size_t i = 0; i < extended.socket_count; ++i) {
        tunix_worker_socket item;
        if (!copy_from(*parent.space, &item, uintptr_t(extended.sockets + i), sizeof(item)))
            return -TU_EFAULT;
        if (auto error = domain->sources->connect_grant(parent, item))
            return error;
    }
    if (extended.program) {
        domain->sources->interpreter = interpreter;
        if (auto error = domain->sources->add(
                parent, {extended.program, -1, TU_WORKER_LINUX_PROGRAM}, 0, &program, &name))
            return error;
    }
    // A Linux loader reopens snapshots as independently seekable files.
    // Verify the grant now, before publishing a process which would fail
    // to load even though its search names were successfully installed.
    const uint64_t rights =
        library_rights | ((request.flags & TU_WORKER_LINUX_X86_64) ? uint64_t(TU_RIGHT_SEEK) : 0);
    const bool measure = request.flags & TU_WORKER_LINUX_QUALIFIED;
    Measurement identity;
    if (measure) {
        identity.begin();
        if (auto error = identity.add(name, program))
            return error;
        if (auto error = identity.add("/lib64/ld-linux-x86-64.so.2", interpreter))
            return error;
    }
    for (size_t i = 0; i < request.library_count; ++i) {
        tunix_worker_library input{};
        if (!copy_from(*parent.space, &input, uintptr_t(request.libraries) + i * sizeof(input),
                       sizeof(input)))
            return -TU_EFAULT;
        if (input.reserved && (input.reserved != TU_WORKER_LINUX_PROGRAM || !extended.program ||
                               !(request.allowed & TU_ALLOW_EXEC)))
            return -TU_EINVAL;
        if (auto error = domain->sources->add(parent, input, rights, nullptr, nullptr,
                                              measure ? &identity : nullptr))
            return error;
    }
    // No lookup or mutable bytes between measurement and use. Withdrawal
    // affects future admissions, never retargets an already pinned source.
    if (measure && !identity.approved())
        return -TU_EPERM;
    domain->qualified = measure;
    return 0;
}

void retain(Domain& domain) {
    __atomic_fetch_add(&domain.references, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&domain.members, 1u, __ATOMIC_RELAXED);
}

void leave(Domain& domain) {
    if (__atomic_sub_fetch(&domain.members, 1u, __ATOMIC_ACQ_REL))
        return;
    // Last exit, in thread context, after SEM_UNDO and VM retirement.
    // Unlink remaining objects before any observer releases the zombie.
    ipc::retire_semaphores(domain.names);
    ipc::retire_messages(domain.names);
    ipc::retire_sysv_memory(domain.names);
    ipc::retire_posix_queues(domain.names);
    ipc::retire_named_memory(domain.names);
    if (domain.sources)
        release(domain.sources);
    domain.sources = nullptr;
}

void put(Domain& domain) {
    if (!__atomic_sub_fetch(&domain.references, 1u, __ATOMIC_ACQ_REL))
        release(&domain);
}
}

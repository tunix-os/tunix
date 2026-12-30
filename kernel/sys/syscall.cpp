// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "dispatch.hpp"
#include <tunix/vm.h>
#include <tunix/memfd.h>
#include <tunix/scheduling.h>
#include <tunix/inotify.h>
#include <tunix/userfs.h>
#include <kernel/userfs.hpp>
#include <tunix/eventfd.h>
#include <tunix/event_files.h>
#include "../proc/event_files.hpp"
#include <tunix/file_attributes.h>
#include <tunix/xattr.h>
#include <tunix_build_version.h>
#include <kernel/console.hpp>
#include <kernel/tuning.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/random.hpp>
#include <kernel/network_socket.hpp>
#include <kernel/local_socket.hpp>
#include <kernel/scheduler_stats.hpp>
#include <kernel/compatibility.hpp>
#include <kernel/log.hpp>
#include "../proc/user_internal.hpp"
#include "../proc/worker.hpp"
#include <kernel/ipc.hpp>
#include <kernel/event_set.hpp>
#include <kernel/clock.hpp>
#include <kernel/user_deadline.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/smp.hpp>
#include <kernel/power.hpp>
#include <tunix/jump.h>
#include <tunix/power.h>
#include <tunix/fs_info.h>
#include <tunix/cap_profile.h>
#include <tunix/jit.h>
#include <tunix/stack.h>
#include <tunix/ipc_stats.h>
#include <tunix/mount_namespace.h>
#include <kernel/device_tree.hpp>

namespace kernel::user {
namespace {
enum class SocketBackend { internet, pathname, anonymous };

SocketBackend socket_backend(int fd) {
    vfs::File* file;
    if (vfs::get(*current_task()->process->files, fd, 0, file))
        return SocketBackend::anonymous;
    const auto backend = network_socket::matches(*file) ? SocketBackend::internet
                         : local_socket::matches(*file) ? SocketBackend::pathname
                                                        : SocketBackend::anonymous;
    vfs::put(file);
    return backend;
}

long sleep(uintptr_t request, uintptr_t remainder, unsigned clock_id = TU_CLOCK_MONOTONIC,
           unsigned flags = 0) {
    if ((clock_id != TU_CLOCK_REALTIME && clock_id != TU_CLOCK_MONOTONIC) ||
        (flags & ~TU_TIMER_ABSTIME))
        return -TU_EINVAL;
    auto& task = *current_task();
    tunix_timespec duration;
    if (!copy_from(*task.process->space, &duration, request, sizeof(duration)))
        return -TU_EFAULT;
    const bool absolute = flags & TU_TIMER_ABSTIME;
    uint64_t deadline;
    if (!wait_deadline(duration, absolute ? 0 : clock::now(), absolute, deadline))
        return -TU_EINVAL;
    const auto never = [](void*) { return false; };
    const auto result = absolute && clock_id == TU_CLOCK_REALTIME
                            ? task.thread->sleep_queue.wait_realtime(never, nullptr, deadline, true)
                            : task.thread->sleep_queue.wait(never, nullptr, deadline, true);
    if (result == thread::WaitResult::clock_unavailable)
        return -TU_EIO;
    if (result == thread::WaitResult::interrupted) {
        const auto current = clock::now();
        const auto left = deadline > current ? deadline - current : 0;
        const tunix_timespec remaining{int64_t(left / 1000000000), int64_t(left % 1000000000)};
        if (!absolute && remainder &&
            !copy_to(*task.process->space, remainder, &remaining, sizeof(remaining)))
            return -TU_EFAULT;
        return -TU_EINTR;
    }
    return result == thread::WaitResult::timed_out ? 0 : -TU_EINVAL;
}

long map_request(Process& p, uintptr_t address, size_t length, unsigned prot, uint64_t flags,
                 uint64_t descriptor, uint64_t offset) {
    constexpr uint64_t fixed = TU_MAP_FIXED | TU_MAP_FIXED_NOREPLACE;
    const unsigned placement = flags & fixed;
    flags &= ~(fixed | TU_MAP_NORESERVE | TU_MAP_POPULATE);
    if (flags == TU_MAP_SHARED || flags == TU_MAP_PRIVATE) {
        vfs::Descriptor description;
        auto result = vfs::pin_description(*p.files, int(descriptor), 0, description);
        if (result)
            return result;
        auto& file = *description.file;
        if (const auto* image = vfs::file_image(file)) {
            // A pinned, immutable image has the same bytes for private and
            // shared metadata views. map_image_view enforces read-only for
            // both the initial mapping and every subsequent mprotect.
            constexpr auto required = TU_RIGHT_READ | TU_RIGHT_MAP_READ;
            result =
                (description.rights & required) != required
                    ? -TU_EPERM
                    : map_image_view(*p.space, address, length, prot, *image, offset, placement);
            vfs::put(description.file);
            return result;
        }
        if (file.direct_io) {
            vfs::put(description.file);
            return -TU_ENOTSUP;
        }
        auto* source = file.node ? file.node->file_source : nullptr;
        if (file.node && (source || file.operations->pages) &&
            file.operations == file.node->operations) {
            const auto mode = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE;
            const auto rights = description.rights;
            const auto restrictions = vfs::mount_restrictions(file.entry);
            unsigned allowed = 0;
            if (mode != TU_O_WRONLY && (rights & TU_RIGHT_READ) && (rights & TU_RIGHT_MAP_READ)) {
                allowed = user::read;
                // Mutable file pages can have shared writable aliases.
                // Executable mappings use the separately admitted immutable
                // image-source path; mutable file aliases cannot grant execute.
                if (flags == TU_MAP_PRIVATE ||
                    (mode == TU_O_RDWR && !file.append_only && (rights & TU_RIGHT_WRITE) &&
                     (!source || !source->pager || source->pager->dirty) &&
                     (rights & TU_RIGHT_MAP_WRITE) && !(restrictions & vfs::mount_readonly)))
                    allowed |= user::write;
            }
            if (!allowed || (prot & ~allowed))
                result = -TU_EACCES;
            else if (source)
                result = map_file(*p.space, address, length, prot, file, *source, offset,
                                  flags == TU_MAP_SHARED, allowed, placement);
            else
                result =
                    map_shared(*p.space, address, length, prot, file.operations->pages(file),
                               offset, allowed, nullptr, true, placement, flags == TU_MAP_PRIVATE);
            vfs::put(description.file);
            return result;
        }
        result = !(prot & ~3u) ? ipc::shared_map(description, address, length, prot, offset,
                                                 placement, flags == TU_MAP_PRIVATE)
                               : -TU_ENOTSUP;
        vfs::put(description.file);
        return result;
    }
    if (int64_t(descriptor) != -1 || offset)
        return -TU_EINVAL;
    if (flags == (TU_MAP_ANONYMOUS | TU_MAP_SHARED)) {
        if (!length || length > top - bottom || (prot & ~3u))
            return -TU_EINVAL;
        long result;
        auto* object =
            create_shared((length + 4095) & ~size_t(4095), credentials(p).user.real, result, true);
        if (object) {
            result = map_shared(*p.space, address, length, prot, *object, 0, read | write, nullptr,
                                false, placement);
            release_shared(*object);
        }
        return result;
    }
    Arena arena;
    switch (flags) {
    case TU_MAP_PRIVATE | TU_MAP_ANONYMOUS:
        arena = Arena::mapping;
        break;
    case TU_MAP_PRIVATE | TU_MAP_ANONYMOUS | TU_MAP_HEAP:
        arena = Arena::heap;
        break;
    case TU_MAP_PRIVATE | TU_MAP_ANONYMOUS | TU_MAP_STACK:
        arena = Arena::stack;
        break;
    case TU_MAP_PRIVATE | TU_MAP_ANONYMOUS | TU_MAP_TLS:
        arena = Arena::tls;
        break;
    default:
        return -TU_EINVAL;
    }
    return map_anonymous_checked(*p.space, address, length, prot, arena, placement);
}

}

long dispatch_native(x86::InterruptFrame& frame) {
    auto& task = *current_task();
    auto& p = *task.process;
    const auto a = frame.rdi, b = frame.rsi, c = frame.rdx, d = frame.r10, e = frame.r8;
    if (__builtin_expect(confinement::active(p), false) && !confinement::admit(p, frame))
        return -TU_EPERM;
    switch (frame.rax) {
    case TU_CONFINEMENT:
        if (a > UINT32_MAX || c || d || e || frame.r9)
            return -TU_EINVAL;
        return confinement::control(unsigned(a), b);
    case TU_UNAME: {
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        // A private label is informational. Service identity and discovery
        // always use the existing kernel-owned peer and namespace records.
        tunix_utsname identity{"Tunix", "tunix", TUNIX_BUILD_VERSION, TUNIX_BUILD_VERSION,
                               "x86_64"};
        if (p.domain && p.domain->hostname[0])
            __builtin_memcpy(identity.nodename, p.domain->hostname, sizeof(identity.nodename));
        return copy_to(*p.space, a, &identity, sizeof(identity)) ? 0 : -TU_EFAULT;
    }
    case TU_SYSCTL: {
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        tunix_sysctl_request request;
        if (!copy_from(*p.space, &request, a, sizeof(request)))
            return -TU_EFAULT;
        if (request.operation == TU_SYSCTL_WRITE ? !may_administer_machine(p) : capability_mode(p))
            return -TU_EPERM;
        if (auto error = tuning::control(request))
            return error;
        return copy_to(*p.space, a, &request, sizeof(request)) ? 0 : -TU_EFAULT;
    }
    case TU_COMPATIBILITY:
        if (a > UINT32_MAX || c || d || e || frame.r9)
            return -TU_EINVAL;
        return compatibility::control(unsigned(a), b);
    case TU_STORAGE_CONTROL:
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        return storage_control(a);
    case TU_MOUNT_CONTROL:
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        return mount_control(a);
    case TU_USERFS:
        if (a > UINT32_MAX || int64_t(b) < -1 || int64_t(b) > INT32_MAX || e || frame.r9)
            return -TU_EINVAL;
        return userfs::control(unsigned(a), int(b), c, d);
    case TU_NAMESPACE:
        if (e || frame.r9 || c > UINT32_MAX ||
            (int64_t(b) < -1 && !(a == TU_NS_COMPAT && int64_t(b) == TU_CAP_PROFILE_SCOPE)) ||
            int64_t(b) > INT32_MAX)
            return -TU_EINVAL;
        return namespace_control(a, int(b), unsigned(c), d);
    case TU_LOG_OPEN:
        if (b || c || d || e || frame.r9 || a > UINT32_MAX)
            return -TU_EINVAL;
        return logging::open(unsigned(a));
    case TU_DEVICE_MANAGER:
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        return devtree::control(a);
    case TU_HARDWARE_QUERY:
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        return hardware_query(a);
    case TU_FAIR_PRIORITY:
        if (a > UINT32_MAX || b > UINT32_MAX || c > UINT32_MAX || int64_t(d) < INT32_MIN ||
            int64_t(d) > INT32_MAX || e || frame.r9)
            return -TU_EINVAL;
        return fair_priority(unsigned(a), unsigned(b), uint32_t(c), int(d));
    case TU_THREAD_SCHEDULE:
        if (c || d || e || frame.r9)
            return -TU_EINVAL;
        return thread_schedule(a, b);
    case TU_THREAD_AFFINITY:
        if (c || d || e || frame.r9)
            return -TU_EINVAL;
        return thread_affinity(a, b);
    case TU_LOGIN_CONTROL:
        if (c || d || e || frame.r9)
            return -TU_EINVAL;
        if (a >= TU_LOGIN_USERS)
            return account_control(frame, a, b);
        return login_control(a, b);
    case TU_CLOCK_REFERENCE:
        if (c || d || e || frame.r9)
            return -TU_EINVAL;
        return clock_reference(a, b);
    case TU_USAGE_QUERY:
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        return usage_query(a);
    case TU_CLOCK_GETRES: {
        if (a > TU_CLOCK_THREAD_CPUTIME) {
            if (a > INT32_MAX)
                return -TU_EINVAL;
            if (auto error = referenced_clock(int32_t(a), nullptr))
                return error;
        }
        const auto ns = clock::resolution_ns();
        const tunix_timespec resolution{int64_t(ns / 1000000000), int64_t(ns % 1000000000)};
        return !b || copy_to(*p.space, b, &resolution, sizeof(resolution)) ? 0 : -TU_EFAULT;
    }
    case TU_SYSTEM_QUERY:
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        return system_query(a);
    case TU_PROCESS_QUERY:
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        return process_query(a);
    case TU_WORKLOAD:
        if (a > UINT32_MAX || c || d || e || frame.r9)
            return -TU_EINVAL;
        return workload::control(a, b);
    case TU_POWER_CONTROL: {
        if (b || c || d || e || frame.r9 || a > UINT32_MAX)
            return -TU_EINVAL;
        if (!may_administer_machine(p))
            return -TU_EPERM;
        if (a == TU_POWER_REBOOT || a == TU_POWER_OFF)
            return power::request(unsigned(a));
        if (a < TU_POWER_TAKE_BUTTON || a > TU_POWER_FINISH)
            return -TU_EINVAL;
        if (p.pid != 1 || active_service_role(p) != service_image::Role::init)
            return -TU_EPERM;
        if (a == TU_POWER_TAKE_BUTTON)
            return power::take_button();
        if (a == TU_POWER_TAKE_REQUEST)
            return power::take_request();
        const auto request = power::active_request();
        if (!request)
            return -TU_EINVAL;
        if (a == TU_POWER_TERM_USERS) {
            if (const auto users = drain_for_shutdown(false, TU_SIGTERM))
                return users;
            // Give TERM handlers time to finish ordinary work, including child
            // creation. After the fence, catch forks that raced the first scan.
            close_process_admission();
            return drain_for_shutdown(false, TU_SIGTERM);
        }
        close_process_admission();
        if (a == TU_POWER_KILL_USERS)
            return drain_for_shutdown(false, TU_SIGKILL);
        if (a == TU_POWER_DRAIN_SERVICES)
            return drain_for_shutdown(true, TU_SIGKILL);
        return drain_for_shutdown(true, 0) ? -TU_EBUSY : power::finish(request);
    }
    case TU_SERVICE_CONTROL:
        if (e || frame.r9)
            return -TU_EINVAL;
        return service_control(a, b, c, d);
    case TU_SHMGET:
        return ipc::sysv_memory_get(int(a), b, unsigned(c));
    case TU_SHMAT:
        return ipc::sysv_memory_attach(int(a), b, unsigned(c));
    case TU_SHMCTL:
        return ipc::sysv_memory_control(int(a), int(b), c);
    case TU_SHMDT:
        return detach_shared(*current_task()->process->space, a);
    case TU_NAMED_MEMORY_OPEN:
        if (d > 1)
            return -TU_EINVAL;
        return ipc::named_memory_open(a, unsigned(b), unsigned(c), bool(d), unsigned(e));
    case TU_NAMED_MEMORY_UNLINK:
        if (b > 1)
            return -TU_EINVAL;
        return ipc::named_memory_unlink(a, bool(b));
    case TU_UMASK: {
        auto& process = *current_task()->process;
        return exchange_creation_mask(process, unsigned(a));
    }
    case TU_MQ_OPEN:
        return ipc::posix_queue_open(a, unsigned(b), unsigned(c), d);
    case TU_MQ_UNLINK:
        return ipc::posix_queue_unlink(a);
    case TU_MQ_ATTR:
        return ipc::posix_queue_attributes(int(a), b, c);
    case TU_MQ_NOTIFY:
        return ipc::posix_queue_notify(int(a), b);
    case TU_MQ_CLOSE:
        return ipc::posix_queue_close(int(a));
    case TU_MQ_SEND:
    case TU_MQ_RECEIVE:
        if (frame.r9 > 1)
            return -TU_EINVAL;
        return ipc::posix_queue_transfer(int(a), b, c, d, e, frame.rax == TU_MQ_SEND, frame.r9);
    case TU_MSGGET:
        return ipc::message_get(int(a), unsigned(b));
    case TU_MSGCTL:
        return ipc::message_control(int(a), int(b), c);
    case TU_MSGSND:
        return ipc::message_send(int(a), b, c, unsigned(d));
    case TU_MSGRCV:
        return ipc::message_receive(int(a), b, c, int64_t(d), unsigned(e));
    case TU_SEMGET:
        return ipc::semaphore_get(int(a), int(b), unsigned(c));
    case TU_SEMCTL:
        return ipc::semaphore_control(int(a), unsigned(b), int(c), d);
    case TU_SEMOP:
        return ipc::semaphore_operate(int(a), b, c);
    case TU_MEMFD_CREATE:
        return ipc::memfd_create(a, b);
    case TU_SHM_CREATE:
        return ipc::shared_create(a, unsigned(b));
    case TU_SHM_ADD_SEALS:
    case TU_SHM_GET_SEALS:
        return ipc::shared_control(int(a), unsigned(b), frame.rax == TU_SHM_ADD_SEALS);
    case TU_SERVICE_SCOPE:
        return ipc::service_scope(unsigned(a));
    case TU_SERVICE_LISTEN:
        return ipc::service_listen(int(a), b, unsigned(c), unsigned(d));
    case TU_SERVICE_CONNECT:
        return ipc::service_connect(int(a), b, unsigned(c));
    case TU_SERVICE_ACCEPT:
        return ipc::service_accept(int(a), unsigned(b));
    case TU_SOCKET:
        return int(a) == TU_AF_UNIX ? local_socket::create(int(b), int(c))
                                    : network_socket::create(int(a), int(b), int(c));
    case TU_LISTEN:
        if (socket_backend(int(a)) == SocketBackend::pathname)
            return local_socket::listen(int(a), int(b));
        return network_socket::listen(int(a), int(b));
    case TU_ACCEPT:
    case TU_ACCEPT4:
        if (socket_backend(int(a)) == SocketBackend::pathname)
            return local_socket::accept(int(a), b, c, frame.rax == TU_ACCEPT4 ? unsigned(d) : 0);
        return network_socket::accept(int(a), b, c, frame.rax == TU_ACCEPT4 ? unsigned(d) : 0);
    case TU_BIND:
    case TU_CONNECT:
        if (socket_backend(int(a)) == SocketBackend::pathname)
            return local_socket::address(int(a), unsigned(frame.rax), b, c);
        return network_socket::address(int(a), frame.rax == TU_BIND ? 2 : 3, b, c);
    case TU_GETSOCKNAME:
    case TU_GETPEERNAME: {
        const auto backend = socket_backend(int(a));
        if (backend == SocketBackend::pathname)
            return local_socket::address(int(a), unsigned(frame.rax), b, c);
        if (backend == SocketBackend::anonymous)
            return ipc::socket_name(int(a), b, c);
        return network_socket::address(int(a), frame.rax == TU_GETSOCKNAME ? 9 : 10, b, c);
    }
    case TU_SENDMSG:
    case TU_RECVMSG: {
        const auto backend = socket_backend(int(a));
        if (backend == SocketBackend::internet)
            return network_socket::message(int(a), b, unsigned(c), frame.rax == TU_SENDMSG);
        if (backend == SocketBackend::pathname)
            return local_socket::message(int(a), b, unsigned(c), frame.rax == TU_SENDMSG);
        return ipc::socket_message_header(int(a), b, unsigned(c), frame.rax == TU_SENDMSG);
    }
    case TU_SENDTO:
    case TU_RECVFROM: {
        const auto backend = socket_backend(int(a));
        if (backend == SocketBackend::internet)
            return network_socket::buffer(int(a), b, c, unsigned(d), frame.rax == TU_SENDTO, e,
                                          frame.r9);
        if (backend == SocketBackend::pathname)
            return local_socket::buffer(int(a), b, c, unsigned(d), frame.rax == TU_SENDTO, e,
                                        frame.r9);
        if (e || frame.r9)
            return -TU_ENOTSUP;
        return ipc::socket_message(int(a), b, c, unsigned(d), frame.rax == TU_SENDTO);
    }
    case TU_SOCKETPAIR:
        return ipc::socket_pair(int(a), int(b), int(c), d);
    case TU_SHUTDOWN: {
        const auto backend = socket_backend(int(a));
        if (backend == SocketBackend::internet)
            return network_socket::shutdown(int(a), int(b));
        if (backend == SocketBackend::pathname)
            return local_socket::shutdown(int(a), int(b));
        return ipc::socket_shutdown(int(a), int(b));
    }
    case TU_GETSOCKOPT:
    case TU_SETSOCKOPT: {
        const auto backend = socket_backend(int(a));
        const bool set = frame.rax == TU_SETSOCKOPT;
        if (backend == SocketBackend::internet)
            return network_socket::option(int(a), int(b), int(c), d, e, set);
        if (backend == SocketBackend::pathname)
            return local_socket::option(int(a), int(b), int(c), d, e, set);
        return ipc::socket_option(int(a), int(b), int(c), d, e, set);
    }
    case TU_CHANNEL_PAIR:
        return ipc::create_pair(a, unsigned(b), ipc::TransportKind::channel);
    case TU_PIPE:
        return ipc::create_pair(a, 0, ipc::TransportKind::pipe);
    case TU_PIPE2:
        return ipc::create_pair(a, unsigned(b), ipc::TransportKind::pipe);
    case TU_GETRANDOM: {
        if (c & ~uint64_t(3))
            return -TU_EINVAL;

        struct Output {
            Space& space;
            uintptr_t address;
        } output{*current_task()->process->space, a};

        if (b && !valid_range(a, b))
            return -TU_EFAULT;
        vfs::Transfer transfer{&output,
                               [](void* p, size_t offset, const void* data, size_t bytes) {
                                   auto& out = *static_cast<Output*>(p);
                                   return copy_to(out.space, out.address + offset, data, bytes);
                               },
                               nullptr};
        return random::read(transfer, b, c & 1);
    }
    case TU_PPOLL:
        return ipc::ppoll(a, b, c, d);
    case TU_PSELECT:
        return ipc::select(int(a), b, c, d, e, true, frame.r9);
    case TU_SELECT:
        return ipc::select(int(a), b, c, d, e);
    case TU_POLL:
        return ipc::poll(a, b, int(c));
    case TU_EVENT_WAIT:
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        return ipc::event_wait(a);
    case TU_EVENT_SET_CREATE:
        return ipc::event_set_create(unsigned(a));
    case TU_EVENT_SET_CONTROL:
        return ipc::event_set_control(int(a), unsigned(b), int(c), d);
    case TU_EVENT_SET_WAIT:
        if (frame.r9 == TU_TIMER_ABSTIME)
            return ipc::event_set_wait_until(int(a), b, int(c), d, e);
        if (frame.r9)
            return -TU_EINVAL;
        return ipc::event_set_wait(int(a), b, int(c), int(d), e);
    case TU_GETRLIMIT:
    case TU_SETRLIMIT:
    case TU_TASK_USAGE:
        return resource_syscall(int(frame.rax), a, b);
    case TU_GETUID:
    case TU_GETGID:
    case TU_GETEUID:
    case TU_GETEGID:
    case TU_SETUID:
    case TU_SETGID:
    case TU_GETGROUPS:
    case TU_SETGROUPS:
    case TU_SETRESUID:
    case TU_GETRESUID:
    case TU_SETRESGID:
    case TU_GETRESGID:
    case TU_CAP_ENTER:
    case TU_CAP_GETMODE:
    case TU_DEVICE_RIGHTS_GET:
    case TU_DEVICE_RIGHTS_LIMIT:
        return credential_syscall(int(frame.rax), a, b, c);
    case TU_GETPID:
        return p.pid;
    case TU_GETPPID:
        return confinement::parent_id(p);
    case TU_GETTID:
        return task.tid;
    case TU_FORK:
        return create_child(frame, TU_SIGCHLD, 0, 0, 0, 0);
    case TU_CLONE:
        return create_child(frame, a, b, c, d, e, frame.r9);
    case TU_EXIT_THREAD:
        exit_task((a & 255) << 8, false);
    case TU_EXIT_GROUP:
        exit_task((a & 255) << 8, true);
    case TU_WAITPID:
        if (d && p.space->abi != ExecutionAbi::linux_x86_64)
            return -TU_EINVAL;
        return wait_child(int32_t(a), b, unsigned(c), d);
    case TU_WAITID:
        return wait_child_info(int(a), uint32_t(b), c, unsigned(d),
                               p.space->abi == ExecutionAbi::linux_x86_64 ? e : 0);
    case TU_CAP_PROFILE:
        if (a > UINT32_MAX || c || d || e || frame.r9)
            return -TU_EINVAL;
        return capability_profile_control(frame, unsigned(a), b);
    case TU_EXECVE:
        return execute_image(frame, a, b, c);
    case TU_FEXECVE:
        return execute_image(frame, a, b, c, ExecSource::descriptor);
    case TU_GETPGRP:
        return __atomic_load_n(&p.group, __ATOMIC_ACQUIRE);
    case TU_GETSID:
    case TU_SETSID:
    case TU_GETPGID:
    case TU_SETPGID:
        return process_group(int(frame.rax), int32_t(a), int32_t(b));
    case TU_SIGACTION:
        if (d != 8)
            return -TU_EINVAL;
        return signal_action(int(a), b, c);
    case TU_SIGPROCMASK:
        if (d != 8)
            return -TU_EINVAL;
        return signal_mask(int(a), b, c);
    case TU_SIGRETURN:
        return signal_return(frame);
    case TU_SIGPENDING:
        if (b != 8)
            return -TU_EINVAL;
        return signal_pending(a);
    case TU_SIGNALFD:
    case TU_SIGNALFD4:
        return event_files::signal_file(int(a), b, c, frame.rax == TU_SIGNALFD ? 0 : unsigned(d));
    case TU_TIMERFD_CREATE:
        return event_files::timer_file(int(a), unsigned(b));
    case TU_TIMERFD_SETTIME:
        return event_files::set_timer(int(a), unsigned(b), c, d);
    case TU_TIMERFD_GETTIME:
        return event_files::get_timer(int(a), b);
    case TU_SIGTIMEDWAIT:
        return signal_accept(a, b, c, d);
    case TU_SIGALTSTACK:
        return signal_altstack(frame.rsp, a, b);
    case TU_SIGSUSPEND:
        if (b != 8)
            return -TU_EINVAL;
        return signal_suspend(a, false);
    case TU_PAUSE:
        return signal_suspend(0, true);
    case TU_KILL:
        return signal_send(int32_t(a), int(b));
    case TU_SIGQUEUE:
        return signal_queue(int32_t(a), int(b), c);
    case TU_THREAD_SIGNAL:
        return thread_signal(a, int(b));
    case TU_THREAD_CANCEL:
        return thread_cancel(a);
    case TU_CANCEL_MODE:
        return cancel_mode(a);
    case TU_POSIX_TIMER:
        return posix_timer(int(a), b, c, d, e);
    case TU_AIO:
        if (e || frame.r9)
            return -TU_EINVAL;
        return aio_syscall(a, b, c, d);
    case TU_CALLBACK_EVENT:
        return callback_event(a);
    case TU_ROBUST_REGISTER:
        return robust_register(task, a);
    case TU_PRIORITY_MUTEX:
        if (frame.r9)
            return -TU_EINVAL;
        return priority_mutex(task, a, b, c, d, e);
    case TU_ROBUST_UNLOCK:
        return robust_unlock(task, a);
    case TU_TGKILL:
        if (int32_t(a) <= 0 || int32_t(b) <= 0)
            return -TU_EINVAL;
        return signal_send(int32_t(a), int(c), int32_t(b));
    case TU_FUTEX:
        return futex(a, int(b), c, d);
    case TU_SET_TID_ADDRESS:
        if (a & 3)
            return -TU_EINVAL;
        task.clear_tid = a;
        return task.tid;
    case TU_CLOCK_SETTIME: {
        if (a != TU_CLOCK_REALTIME)
            return -TU_EINVAL;
        // The current signed account provider may apply a reviewed clock
        // edit. It does not inherit the other machine administration powers.
        if (!may_administer_machine(p) &&
            (active_service_role(p) != service_image::Role::users || capability_mode(p) ||
             p.incarnation != ipc::account_incarnation()))
            return -TU_EPERM;
        tunix_timespec time{};
        if (!copy_from(*p.space, &time, b, sizeof(time)))
            return -TU_EFAULT;
        if (time.tv_sec < 0 || time.tv_nsec < 0 || time.tv_nsec >= 1000000000)
            return -TU_EINVAL;
        const uint64_t seconds = time.tv_sec, fraction = time.tv_nsec;
        if (seconds > (UINT64_MAX - fraction) / 1000000000)
            return -TU_EOVERFLOW;
        clock::set_realtime(seconds * 1000000000 + fraction);
        return 0;
    }
    case TU_CLOCK_GETTIME: {
        uint64_t now;
        if (a == TU_CLOCK_MONOTONIC)
            now = clock::now();
        else if (a == TU_CLOCK_REALTIME) {
            if (!clock::realtime(now))
                return -TU_EIO;
        } else if (a == TU_CLOCK_PROCESS_CPUTIME || a == TU_CLOCK_THREAD_CPUTIME) {
            if (auto error = cpu_clock(unsigned(a), now))
                return error;
        } else {
            if (a > INT32_MAX)
                return -TU_EINVAL;
            if (auto error = referenced_clock(int32_t(a), &now))
                return error;
        }
        const tunix_timespec time{int64_t(now / 1000000000), int64_t(now % 1000000000)};
        return copy_to(*p.space, b, &time, sizeof(time)) ? 0 : -TU_EFAULT;
    }
    case TU_GETITIMER:
        if (c || d || e || frame.r9)
            return -TU_EINVAL;
        return interval_timer(TU_GETITIMER, a, 0, b);
    case TU_SETITIMER:
        if (d || e || frame.r9)
            return -TU_EINVAL;
        return interval_timer(TU_SETITIMER, a, b, c);
    case TU_ALARM:
        if (b || c || d || e || frame.r9)
            return -TU_EINVAL;
        return interval_timer(TU_ALARM, a, 0, 0);
    case TU_NANOSLEEP:
        return sleep(a, b);
    case TU_CLOCK_NANOSLEEP:
        if (a > UINT32_MAX || b > UINT32_MAX)
            return -TU_EINVAL;
        return sleep(c, d, unsigned(a), unsigned(b));
    case TU_YIELD:
        thread::yield();
        return 0;
    case TU_FADVISE:
        return vfs::advise(*p.files, int(a), int64_t(b), int64_t(c), unsigned(d));
    case TU_MADVISE:
        if (c > UINT32_MAX)
            return -TU_EINVAL;
        return memory_advice(*p.space, a, b, unsigned(c));
    case TU_POSIX_MADVISE:
        return advise_range(*p.space, a, b, unsigned(c));
    case TU_JIT:
        if (a > UINT32_MAX || d || e || frame.r9)
            return -TU_EINVAL;
        return generated_code(unsigned(a), b, c);
    case TU_MEMORY_LOCK: {
        uint64_t limit;
        {
            LockedIrq authority(p.authority_lock);
            limit = p.resource_limits.memlock.current;
        }
        return memory_lock(*p.space, a, b, c, limit);
    }
    case TU_EVENTFD:
    case TU_EVENTFD2:
    case TU_INOTIFY_INIT:
    case TU_INOTIFY_INIT1:
    case TU_INOTIFY_ADD_WATCH:
    case TU_INOTIFY_ADD_WATCH_AT:
    case TU_INOTIFY_RM_WATCH:
    case TU_XATTR:
    case TU_ACL_GET:
    case TU_ACL_SET:
    case TU_PREAD:
    case TU_PWRITE:
    case TU_FSYNC:
    case TU_FDATASYNC:
    case TU_TRUNCATE:
    case TU_FTRUNCATE:
    case TU_FALLOCATE:
    case TU_MKFIFOAT:
    case TU_MKDIRAT:
    case TU_UNLINKAT:
    case TU_RENAMEAT:
    case TU_LINKAT:
    case TU_SYMLINKAT:
    case TU_READLINKAT:
    case TU_FCHMOD:
    case TU_FCHOWN:
    case TU_FCHMODAT:
    case TU_FCHOWNAT:
    case TU_UTIMENSAT:
    case TU_ACCESS:
    case TU_FACCESSAT:
    case TU_OPEN:
    case TU_OPENAT:
    case TU_STAT:
    case TU_STATFS:
    case TU_FSTATFS:
    case TU_FSTAT:
    case TU_FSTATAT:
    case TU_LSEEK:
    case TU_IOCTL:
    case TU_GETCWD:
    case TU_CHDIR:
    case TU_FCHDIR:
    case TU_GETDENTS:
    case TU_WRITE:
    case TU_READ:
    case TU_READV:
    case TU_WRITEV:
    case TU_PREADV:
    case TU_PWRITEV:
    case TU_CLOSE:
    case TU_CLOSE_RANGE:
    case TU_DUP:
    case TU_DUP2:
    case TU_FD_RIGHTS_GET:
    case TU_FD_RIGHTS_LIMIT:
    case TU_FCNTL:
    case TU_FLOCK:
        return file_syscall(int(frame.rax), a, b, c, d, e, frame.r9);
    case TU_MSYNC:
        // ASYNC may complete synchronously; INVALIDATE has no separately cached
        // userspace copy to refresh. Both modes share the canonical file pages.
        if ((c & ~7ull) || !(c & 5) || (c & 5) == 5 || !b || b > top - bottom - 4095)
            return -TU_EINVAL;
        return sync_file_range(*p.space, a, (b + 4095) & ~uint64_t(4095));
    case TU_IMAGE_MAP: {
        if (b || c || d || e || frame.r9 || a > INT32_MAX)
            return -TU_EINVAL;
        vfs::Descriptor description;
        if (auto error = vfs::pin_description(*p.files, int(a), TU_RIGHT_READ | TU_RIGHT_MAP_READ,
                                              description))
            return error;
        const auto* image = vfs::file_image(*description.file);
        const char* name = nullptr;
        const auto result =
            !confinement::admitted(p, *description.file, &name) ? -TU_EPERM
            : image ? map_library(*p.space, *image, p.domain && p.domain->qualified, name)
                    : -TU_ENOTSUP;
        vfs::put(description.file);
        return result;
    }
    case TU_MREMAP:
        return remap(*p.space, a, b, c, d, e);
    case TU_MINCORE:
        return mincore(*p.space, a, b, c);
    case TU_MMAP: {
        if ((c & ~7ull) || (c & 6) == 6)
            return -TU_EINVAL;
        const auto result = map_request(p, a, b, unsigned(c), d, e, frame.r9);
        // Demand paging already provides NORESERVE. Prefaulting is a best
        // effort hint and never destroys an admitted mapping on pressure.
        if (result > 0 && (d & TU_MAP_POPULATE) && (c & (user::read | user::write)))
            memory_advice(*p.space, result, b,
                          c & user::write ? TU_MADV_POPULATE_WRITE : TU_MADV_POPULATE_READ);
        return result;
    }
    case TU_MUNMAP:
        if (!b || b > top - bottom - 4095 || (a & 4095) ||
            !valid_range(a, (b + 4095) & ~uint64_t(4095)))
            return -TU_EINVAL;
        return unmap_checked(*p.space, a, (b + 4095) & ~uint64_t(4095));
    case TU_MPROTECT:
        if (!b || b > top - bottom - 4095 || (a & 4095) || (c & ~7ull) || (c & 6) == 6)
            return -TU_EINVAL;
        return protect_checked(*p.space, a, (b + 4095) & ~uint64_t(4095), unsigned(c));
    case TU_PRCTL:
        if (d || e || frame.r9)
            return -TU_EINVAL;
        if (a == TU_PR_GET_THP_DISABLE || a == TU_PR_SET_THP_DISABLE)
            return thp_control(*p.space, a == TU_PR_SET_THP_DISABLE, b, c);
        return credential_syscall(TU_PRCTL, a, b, c);
    case TU_ARCH_PRCTL:
        // Operation numbers live in several public headers including assembly
        // interfaces. Duplicate assignments must fail the build in every profile.
        switch (a) {
        case TU_ARCH_JUMP: {
            return jump_restore(frame, b, int(c));
        }
        case TU_ARCH_WAKE_STATS:
        case TU_ARCH_LAST_WAKE: {
            thread::RunStatistics sample{};
            auto* current = thread::current();
            if (!current || !thread::run_statistics(*current, sample))
                return -TU_ENOTSUP;
            if (a == TU_ARCH_LAST_WAKE) {
                const tunix_wake_interval interval{sample.last_notification_ns,
                                                   sample.last_dispatch_ns};
                return copy_to(*p.space, b, &interval, sizeof(interval)) ? 0 : -TU_EFAULT;
            }
            const tunix_wake_stats stats{1,
                                         sizeof(tunix_wake_stats),
                                         sample.wake_samples,
                                         sample.wake_ns,
                                         sample.wake_max_ns,
                                         sample.runnable_samples,
                                         sample.runnable_ns,
                                         sample.runnable_max_ns,
                                         sample.clock_regressions};
            return copy_to(*p.space, b, &stats, sizeof(stats)) ? 0 : -TU_EFAULT;
        }
        case TU_ARCH_IPC_STATS: {
#if TUNIX_SCHED_WAKE_PROFILE
            if (c > INT32_MAX || d || e || frame.r9)
                return -TU_EINVAL;
            if (c && !may_administer_machine(p))
                return -TU_EPERM;
            auto* target = c ? lookup_task(int(c), int(c)) : &task;
            if (!target)
                return -TU_ESRCH;
            const auto stats = thread::ipc_statistics(*target->thread);
            if (c)
                put_task(*target);
            return copy_to(*p.space, b, &stats, sizeof(stats)) ? 0 : -TU_EFAULT;
#else
            return -TU_ENOTSUP;
#endif
        }
        case TU_ARCH_THREAD_STATS: {
            tunix_thread_stats stats;
            if (!thread::execution_statistics(stats))
                return -TU_ENOTSUP;
            return copy_to(*p.space, b, &stats, sizeof(stats)) ? 0 : -TU_EFAULT;
        }
        case TU_ARCH_FUTEX_STATS: {
            tunix_futex_stats stats;
            if (!futex_statistics(stats))
                return -TU_ENOTSUP;
            return copy_to(*p.space, b, &stats, sizeof(stats)) ? 0 : -TU_EFAULT;
        }
        case TU_ARCH_WAIT_CAPS:
        case TU_ARCH_WAIT_INFO: {
            // CPU hotplug is unsupported. Publish the immutable common set so
            // later runtime dispatch cannot race migration onto a weaker CPU.
            uint64_t features = TU_WAIT_MWAITX | TU_WAIT_WAITPKG;
            for (unsigned i = 0; i < smp::online_count(); ++i) {
                const auto& caps = x86::cpu_at({i}).capabilities;
                if (!caps.mwaitx)
                    features &= ~uint64_t(TU_WAIT_MWAITX);
                if (!caps.waitpkg)
                    features &= ~uint64_t(TU_WAIT_WAITPKG);
            }
            if (a == TU_ARCH_WAIT_INFO) {
                const tunix_wait_info info{1,
                                           sizeof(tunix_wait_info),
                                           features,
                                           clock::common_tsc_frequency(),
                                           smp::online_count(),
                                           0};
                return copy_to(*p.space, b, &info, sizeof(info)) ? 0 : -TU_EFAULT;
            }
            return copy_to(*p.space, b, &features, sizeof(features)) ? 0 : -TU_EFAULT;
        }
        case TU_ARCH_MAIN_STACK: {
            tunix_stack_extent stack;
            if (!main_stack_extent(*p.space, stack.base, stack.bytes))
                return -TU_ENOENT;
            return copy_to(*p.space, b, &stack, sizeof(stack)) ? 0 : -TU_EFAULT;
        }
        case TU_ARCH_SHSTK_STATUS: {
            const uint64_t status = TU_SHSTK_ENABLED;
            return copy_to(*p.space, b, &status, sizeof(status)) ? 0 : -TU_EFAULT;
        }
        case 0x1001:
        case 0x1002: {
            if (b > 0x00007fffffffffff && b < 0xffff800000000000ull)
                return -TU_EINVAL;
            x86::wrmsr(a == 0x1002 ? 0xc0000100 : 0xc0000102, b);
            return 0;
        }
        case 0x1003:
        case 0x1004: {
            const auto base = x86::rdmsr(a == 0x1003 ? 0xc0000100 : 0xc0000102);
            return copy_to(*p.space, b, &base, 8) ? 0 : -TU_EFAULT;
        }
        default:
            return -TU_EINVAL;
        }
    case TU_IRQ_BIND:
    case TU_IRQ_WAIT:
    case TU_IRQ_ACK:
    case TU_IRQ_UNBIND:
    case TU_DEVICE_WRITE8:
    case TU_DEVICE_READ8:
        return irq_call(int(frame.rax), a, b, c);
    default:
        return -TU_ENOSYS;
    }
}

void syscall(x86::InterruptFrame& frame) {
    auto* task = current_task();
    if (!task)
        debug::panic("syscall", "entry without process");
    // Bit 30 selects Linux x32. Only the native ABI may consume it as a
    // cancellation annotation, including on a restarted call.
    const bool linux_worker = task->process->space->abi == ExecutionAbi::linux_x86_64;
    task->syscall_cancel_point = !linux_worker && (frame.rax & TU_SYSCALL_CANCEL_POINT);
    if (task->syscall_cancel_point)
        frame.rax &= ~uint64_t(TU_SYSCALL_CANCEL_POINT);
    task->syscall_number = frame.rax;
    task->terminal_retry = false;
    x86::enable_interrupts();
    if (__builtin_expect(linux_worker, false)) {
        frame.rax = uint64_t(dispatch_linux(*task, frame));
    } else if (task->syscall_cancel_point) {
        const auto before =
            __atomic_fetch_or(&task->cancellation, Task::cancel_active, __ATOMIC_ACQ_REL);
        auto result = (before & Task::cancel_pending) ? -TU_ECANCELED : dispatch_native(frame);
        const auto after =
            __atomic_fetch_and(&task->cancellation, ~Task::cancel_active, __ATOMIC_ACQ_REL);
        // Committed results, including partial I/O, retain their meaning.
        if (result == -TU_EINTR && (after & Task::cancel_pending)) {
            signal_cancel_wait(*task);
            result = -TU_ECANCELED;
        }
        frame.rax = uint64_t(result);
    } else {
        frame.rax = uint64_t(dispatch_native(frame));
    }
#if TUNIX_SCHED_WAKE_PROFILE
    thread::profile_syscall(*task->thread, task->syscall_number, frame.rdi, long(frame.rax));
#endif
    x86::disable_interrupts();
}
}

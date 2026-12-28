// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "dispatch.hpp"
#include "../proc/user_internal.hpp"
#include "../proc/worker.hpp"
#include "../proc/linux_signal.hpp"
#include "../proc/linux_events.hpp"
#include <kernel/clock.hpp>
#include <kernel/cpu.hpp>
#include <kernel/ipc.hpp>
#include <kernel/poll.hpp>
#include <kernel/event_set.hpp>
#include <kernel/futex_wait.hpp>
#include <tunix/event.h>
#include <tunix/eventfd.h>
#include <tunix/socket_options.h>
#include <tunix/service_peer.h>
#include <tunix/login.h>
#include <tunix_build_version.h>
#include <tunix/linux_loader.h>
#include <tunix/render_allocation.h>
#include <tunix/network_socket.hpp>
#include <tunix/service.h>
#include <tunix/file_attributes.h>
#include <tunix/xattr.h>
#include <tunix/inotify.h>
#include <tunix/memfd.h>
#include <tunix/resource.h>
#include <tunix/vm.h>

namespace kernel::user {
namespace {
// Keep shared numbers in lockstep with the native handlers. The dispatch
// below deliberately has no fallback from the Linux table to native calls.
template <unsigned number, unsigned native> consteval unsigned shared_number() {
    static_assert(number == native);
    return number;
}

enum class LinuxCall : uint64_t {
#define LX_COMMON(number, name, native) name = shared_number<number, native>(),
#define LX_ADAPTED LX_COMMON
#define LX_LOCAL(number, name) name = number,
#include "linux_calls.inc"
#undef LX_LOCAL
#undef LX_ADAPTED
#undef LX_COMMON
};

static_assert(TU_CLONE_VM == 0x100 && TU_CLONE_FILES == 0x400 && TU_CLONE_SIGHAND == 0x800 &&
              TU_CLONE_THREAD == 0x10000 && TU_CLONE_SETTLS == 0x80000 &&
              TU_CLONE_PARENT_SETTID == 0x100000 && TU_CLONE_CHILD_CLEARTID == 0x200000 &&
              TU_CLONE_CHILD_SETTID == 0x1000000);
static_assert(TU_CLOCK_REALTIME == 0 && TU_CLOCK_MONOTONIC == 1 && TU_CLOCK_PROCESS_CPUTIME == 2 &&
              TU_CLOCK_THREAD_CPUTIME == 3);
static_assert(TU_MAP_PRIVATE == 2 && TU_MAP_ANONYMOUS == 0x20 && TU_MAP_STACK == 0x20000 &&
              read == 1 && write == 2 && execute == 4);
static_assert(TU_FUTEX_PRIVATE == 128 && TU_FUTEX_WAIT == 0 && TU_FUTEX_WAKE == 1);
static_assert(TU_O_CLOEXEC == 0x80000 && TU_AT_FDCWD == -100 && TU_RLIMIT_STACK == 3);
static_assert(sizeof(tunix_timespec) == 16 && sizeof(tunix_rlimit) == 16 &&
              TU_ARCH_SHSTK_STATUS == 0x5005 && TU_SHSTK_ENABLED == 1);

enum : unsigned {
    linux_clone_fs = 0x200,
    linux_clone_sysvsem = 0x40000,
    wake_op = 5,
    wait_bitset = 9,
    wake_bitset = 10,
    clock_realtime = 256,
    set_fs = 0x1002,
    get_fs = 0x1003,
    boot_clock = 7, // Linux CLOCK_BOOTTIME. Tunix has no suspended intervals yet.
    shstk_enable = 0x5001,
    shstk_disable = 0x5002,
    shstk_lock = 0x5003,
    shstk_unlock = 0x5004,
};

// Linux brk returns the old byte boundary on failure. Its page envelope
// starts in the randomized heap arena. Never replace another VMA to grow.
// All threads share one process. Serialize break updates with clone while
// the VM arbitrates each mapping change against unrelated mmap/munmap.
long change_break(Process& process, uintptr_t requested) {
    auto& space = *process.space;
    if (requested < space.layout[Arena::heap].start || requested >= top ||
        !process.image_lock.lock())
        return __atomic_load_n(&space.program_break, __ATOMIC_ACQUIRE);

    struct Release {
        Process& process;

        ~Release() {
            process.image_lock.unlock();
        }
    } release{process};

    const auto current = __atomic_load_n(&space.program_break, __ATOMIC_RELAXED);
    const auto old_end = (current + 4095) & ~uintptr_t(4095);
    const auto new_end = (requested + 4095) & ~uintptr_t(4095);
    if (new_end > old_end &&
        map_anonymous_checked(space, old_end, new_end - old_end, read | write, Arena::heap,
                              TU_MAP_FIXED_NOREPLACE) != long(old_end))
        return current;
    if (new_end < old_end && unmap_checked(space, new_end, old_end - new_end))
        return current;
    __atomic_store_n(&space.program_break, requested, __ATOMIC_RELEASE);
    return requested;
}

// Only explicitly supplied registers may enter native operations. Some
// native handlers reject nonzero reserved arguments which Linux ignores.
long translated(unsigned call, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0,
                uint64_t e = 0, uint64_t f = 0) {
    x86::InterruptFrame request{};
    request.rax = call;
    request.rdi = a;
    request.rsi = b;
    request.rdx = c;
    request.r10 = d;
    request.r8 = e;
    request.r9 = f;
    return dispatch_native(request);
}

// Local Linux codecs sometimes need an existing primitive without its
// native argument layout. Check the same semantic operation before calling it.
bool admitted(const Process& process, unsigned operation) {
    x86::InterruptFrame request{};
    request.rax = operation;
    return confinement::admit(process, request);
}

long open_file(int fd, uintptr_t path, unsigned flags, unsigned mode) {
    // O_LARGEFILE is implicit on this ABI. In particular, never forward
    // native O_IMAGE, O_IMAGE_SOURCE or O_EXEC bits from a Linux caller.
    constexpr unsigned large = 0x8000;
    constexpr unsigned allowed = TU_O_ACCMODE | TU_O_CREAT | TU_O_EXCL | TU_O_TRUNC | TU_O_APPEND |
                                 TU_O_NONBLOCK | TU_O_NOCTTY | TU_O_CLOEXEC | TU_O_SYNC |
                                 TU_O_DIRECTORY | TU_O_NOFOLLOW | large;
    if ((flags & ~allowed) || (flags & TU_O_ACCMODE) == TU_O_ACCMODE)
        return -TU_EINVAL;
    return translated(TU_OPENAT, fd, path, flags & ~large, mode);
}

long affinity(Task& task, int tid, size_t bytes, uintptr_t output) {
    auto& p = *task.process;
    if (tid && tid != task.tid)
        return -TU_EPERM;
    const auto count = p.allowed_cpus.words();
    if (bytes % 8 || bytes / 8 < count)
        return -TU_EINVAL;
    x86::CpuBitmap mask;
    if (!mask.configure(count * 64))
        return -TU_ENOMEM;
    thread::requested_affinity(*task.thread, mask);
    if (!valid_range(output, count * 8))
        return -TU_EFAULT;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t word = mask[i] & p.allowed_cpus[i];
        if (!copy_to(*p.space, output + i * 8, &word, 8))
            return -TU_EFAULT;
    }
    return long(count * 8);
}

long linux_clone(x86::InterruptFrame& frame, uint64_t flags, uintptr_t stack, uintptr_t parent_tid,
                 uintptr_t child_tid, uintptr_t tls) {
    // glibc fork uses CHILD_SETTID and CHILD_CLEARTID as well as SIGCHLD.
    // Preserve the caller's live frame for COW children.
    constexpr uint64_t optional =
        TU_CLONE_PARENT_SETTID | TU_CLONE_CHILD_SETTID | TU_CLONE_CHILD_CLEARTID;
    const bool process = (flags & ~optional) == TU_SIGCHLD;
    if (process && stack)
        return -TU_EINVAL;
    // NPTL uses a fresh stack and TLS in the same process. Its filesystem
    // and semaphore-undo state already belong to the Tunix process. No
    // process creation, unrelated VM shares or scheduling arguments.
    constexpr uint64_t implicit = linux_clone_fs | linux_clone_sysvsem;
    constexpr uint64_t required = TU_CLONE_VM | TU_CLONE_FILES | TU_CLONE_SIGHAND |
                                  TU_CLONE_THREAD | TU_CLONE_SETTLS | implicit;
    if (!process && (flags & ~optional) != required)
        return -TU_EINVAL;
    x86::InterruptFrame request{};
    request.rax = TU_CLONE;
    request.rdi = flags & ~implicit;
    if (!confinement::admit(*current_task()->process, request))
        return -TU_EPERM;
    // glibc's clone3 trampoline keeps the start function and argument in
    // RDX and R8 across SYSCALL. Only the new RSP and RAX may change.
    return create_child(frame, request.rdi, stack, parent_tid, child_tid, tls);
}

long clone3(Task& task, x86::InterruptFrame& frame) {
    struct Args {
        uint64_t flags, pidfd, child_tid, parent_tid, signal, stack, bytes, tls;
        uint64_t tids, count, cgroup;
    } args{};

    if (frame.rsi < 64 || frame.rsi > sizeof(args))
        return frame.rsi < 64 ? -TU_EINVAL : -TU_E2BIG;
    if (!copy_from(*task.process->space, &args, frame.rdi, frame.rsi))
        return -TU_EFAULT;
    if (args.signal > 255 || (args.flags & 255) || args.count || args.tids ||
        (bool(args.stack) != bool(args.bytes)) ||
        (args.bytes && !valid_range(args.stack, args.bytes)))
        return -TU_EINVAL;
    return linux_clone(frame, args.flags | args.signal, args.stack + args.bytes, args.parent_tid,
                       args.child_tid, args.tls);
}

// Linux UAPI FUTEX_OP packs two signed 12-bit operands. The comparison
// always uses the original value, including for a shifted arithmetic operand.
FutexUpdate wake_operation(uint32_t old, uint32_t encoded) {
    auto signed_12 = [](uint32_t x) { return int32_t(((x & 4095u) ^ 2048u) - 2048u); };
    const auto rhs = signed_12(encoded);
    auto arg = uint32_t(signed_12(encoded >> 12));
    if (encoded >> 31)
        arg = 1u << (arg & 31);
    uint32_t result = 0;
    switch ((encoded >> 28) & 7) {
    case 0:
        result = arg;
        break;
    case 1:
        result = old + arg;
        break;
    case 2:
        result = old | arg;
        break;
    case 3:
        result = old & ~arg;
        break;
    case 4:
        result = old ^ arg;
        break;
    }
    const auto lhs = int32_t(old);
    const bool tests[] = {lhs == rhs, lhs != rhs, (lhs < rhs), lhs <= rhs, (lhs > rhs), lhs >= rhs};
    return {result, tests[(encoded >> 24) & 15]};
}

long futex_request(x86::InterruptFrame& frame) {
    // CLOCK_REALTIME overlaps the native extended wait opcodes. Translate
    // the Linux operation and keep the mask on the existing waiter.
    const auto operation = frame.rsi & ~uint64_t(TU_FUTEX_PRIVATE);
    if (operation == TU_FUTEX_WAIT || operation == TU_FUTEX_WAKE)
        return dispatch_native(frame);
    if (operation == wake_op) {
        if (((frame.r9 >> 28) & 7) > 4 || ((frame.r9 >> 24) & 15) > 5)
            return -TU_ENOSYS;
        if (!confinement::admit(*current_task()->process, frame))
            return -TU_EPERM;
        return futex_wake_op(frame.rdi, uint32_t(frame.rdx), frame.r8, uint32_t(frame.r10),
                             frame.rsi & TU_FUTEX_PRIVATE, wake_operation, uint32_t(frame.r9));
    }
    if (operation != wait_bitset && operation != (wait_bitset | clock_realtime) &&
        operation != wake_bitset)
        return -TU_ENOSYS;
    if (!uint32_t(frame.r9))
        return -TU_EINVAL;
    auto translated = frame;
    translated.rsi &= TU_FUTEX_PRIVATE;
    if (operation == wake_bitset)
        translated.rsi |= TU_FUTEX_WAKE;
    else if (frame.r10)
        translated.rsi |=
            (operation & clock_realtime) ? TU_FUTEX_WAIT_REALTIME : TU_FUTEX_WAIT_MONOTONIC;
    if (!confinement::admit(*current_task()->process, translated))
        return -TU_EPERM;
    return futex(frame.rdi, int(translated.rsi), frame.rdx, frame.r10, uint32_t(frame.r9));
}

long architecture(x86::InterruptFrame& frame) {
    switch (frame.rdi) {
    case set_fs:
        if (frame.rsi >= top)
            return -TU_EPERM;
        [[fallthrough]];
    case get_fs:
    case TU_ARCH_SHSTK_STATUS:
        return dispatch_native(frame);
    case TU_LX_WAIT_INFO_V1:
        return translated(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, frame.rsi);
    case TU_LX_BINDING_V1:
        // The binding registry rechecks the actual FD on enrollment and
        // requires a process-owned identity for each subsequent operation.
        return translated(TU_SERVICE_CONTROL, TU_SERVICE_BINDING, frame.rsi, frame.rdx);
    case TU_LX_RENDER_V1:
        return translated(TU_SERVICE_CONNECT, TU_RENDER_SCOPE, frame.rsi, frame.rdx);
    case TU_LX_RENDER_MAPPING_V1:
        return translated(TU_SERVICE_CONTROL, TU_SERVICE_DISPLAY_ATTACH, 0, frame.rsi);
    case TU_LX_RESOLVE_V1:
        return translated(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET,
                          unsigned(::network::socket::Control::resolver_start), frame.rsi);
    case TU_LX_MAP_IMAGE_V1: {
        // Only a source retained by this domain is executable. Native
        // image mapping rechecks the descriptor, ELF, CET and W^X.
        x86::InterruptFrame translated{};
        translated.rax = TU_IMAGE_MAP;
        translated.rdi = frame.rsi;
        return dispatch_native(translated);
    }
    case shstk_enable:
        // The CPU entered the CRT with CET already active. A CRT can ask
        // for that same protection, but never WRSS or a replacement stack.
        return frame.rsi == TU_SHSTK_ENABLED ? 0 : -TU_EINVAL;
    case shstk_lock:
        // Both states are immutable here, including WRSS permanently off.
        return 0;
    case shstk_disable:
    case shstk_unlock:
        return -TU_EPERM;
    default:
        return -TU_EINVAL;
    }
}
}

long dispatch_linux(Task& task, x86::InterruptFrame& frame) {
    const auto a = frame.rdi, b = frame.rsi, c = frame.rdx, d = frame.r10;
    // No default case: the compiler must diagnose a listed operation
    // without a handler. Preserve all 64 bits to reject x32 and high aliases.
    switch (LinuxCall(frame.rax)) {
#define LX_COMMON(number, name, native) case LinuxCall::name:
#define LX_ADAPTED(number, name, native)
#define LX_LOCAL(number, name)
#include "linux_calls.inc"
#undef LX_LOCAL
#undef LX_ADAPTED
#undef LX_COMMON
        return dispatch_native(frame);
    case LinuxCall::getsockopt:
    case LinuxCall::setsockopt:
        // Keep service identities and Tunix-specific controls out of the
        // Linux request surface. The socket owner checks supported options.
        if (int(b) == TU_SOL_SOCKET &&
            (int(c) == TUNIX_SO_LOGIN_PEER || int(c) == TUNIX_SO_SERVICE_PEER ||
             int(c) == TU_SO_STREAM_INFO || int(c) == TU_SO_DIRECT_IO))
            return -TU_ENOPROTOOPT;
        return dispatch_native(frame);
    case LinuxCall::ppoll:
        if (d && frame.r8 != sizeof(uint64_t))
            return -TU_EINVAL;
        return dispatch_native(frame);
    case LinuxCall::pselect6: {
        struct Mask {
            uintptr_t address;
            size_t bytes;
        } mask{};

        if (frame.r9 && !copy_from(*task.process->space, &mask, frame.r9, sizeof(mask)))
            return -TU_EFAULT;
        if (mask.address && mask.bytes != sizeof(uint64_t))
            return -TU_EINVAL;
        return translated(TU_PSELECT, a, b, c, d, frame.r8, mask.address);
    }
    case LinuxCall::timerfd_create:
    case LinuxCall::timerfd_settime:
    case LinuxCall::timerfd_gettime: {
        if (!admitted(*task.process, TU_POSIX_TIMER))
            return -TU_EPERM;
        if (LinuxCall(frame.rax) == LinuxCall::timerfd_gettime)
            return linux_events::get_timer(int(a), b);
        if (LinuxCall(frame.rax) == LinuxCall::timerfd_settime)
            return linux_events::set_timer(int(a), unsigned(b), c, d);
        return linux_events::timer_file(a == boot_clock ? TU_CLOCK_MONOTONIC : int(a), unsigned(b));
    }
    case LinuxCall::signalfd:
    case LinuxCall::signalfd4: {
        if (!admitted(*task.process, TU_SIGTIMEDWAIT))
            return -TU_EPERM;
        return linux_events::signal_file(
            int(a), b, c, LinuxCall(frame.rax) == LinuxCall::signalfd4 ? unsigned(d) : 0);
    }
    case LinuxCall::epoll_create:
        return int(a) <= 0 ? -TU_EINVAL : translated(TU_EVENT_SET_CREATE);
    case LinuxCall::epoll_create1:
        return translated(TU_EVENT_SET_CREATE, unsigned(a));
    case LinuxCall::epoll_ctl: {
        const unsigned op = b == 1   ? TUNIX_EVENT_ADD
                            : b == 2 ? TUNIX_EVENT_DELETE
                            : b == 3 ? TUNIX_EVENT_MODIFY
                                     : 0;
        return translated(TU_EVENT_SET_CONTROL, a, op, c, d);
    }
    case LinuxCall::epoll_wait:
        return translated(TU_EVENT_SET_WAIT, a, b, c, d);
    case LinuxCall::epoll_pwait:
    case LinuxCall::epoll_pwait2: {
        if (frame.r8 && frame.r9 != sizeof(uint64_t))
            return -TU_EINVAL;
        if (LinuxCall(frame.rax) == LinuxCall::epoll_pwait)
            return translated(TU_EVENT_SET_WAIT, a, b, c, d, frame.r8);
        if (!admitted(*task.process, TU_EVENT_SET_WAIT))
            return -TU_EPERM;
        uint64_t deadline;
        if (auto error = ipc::poll_deadline(d, deadline))
            return error;
        return ipc::event_set_wait_until(int(a), b, int(c), deadline, frame.r8);
    }
    case LinuxCall::ioctl:
        return linux_ioctl(task, int(a), unsigned(b), c);
    case LinuxCall::clone:
        return linux_clone(frame, a, b, c, d, frame.r8);
    case LinuxCall::clone3:
        return clone3(task, frame);
    case LinuxCall::vfork: {
        if (!admitted(*task.process, TU_FORK))
            return -TU_EPERM;
        // Keep the caller asleep until exec or exit, but never give a
        // different process a mutable reference to the caller's VM.
        return create_child(frame, TU_SIGCHLD, 0, 0, 0, 0, 0, 0, true);
    }
    case LinuxCall::set_robust_list:
        if (b != 24)
            return -TU_EINVAL;
        task.robust_head = a;
        return 0;
    case LinuxCall::get_robust_list: {
        if (a && int32_t(a) != task.tid)
            return -TU_EPERM;
        const size_t bytes = 24;
        auto& space = *task.process->space;
        return copy_to(space, b, &task.robust_head, sizeof(task.robust_head)) &&
                       copy_to(space, c, &bytes, sizeof(bytes))
                   ? 0
                   : -TU_EFAULT;
    }
    case LinuxCall::semtimedop: {
        // glibc implements semop itself as semtimedop with a null timeout.
        // Retain the single kernel transaction and one deadline across retries.
        if (!admitted(*task.process, TU_SEMOP))
            return -TU_EPERM;
        uint64_t deadline;
        if (auto error = ipc::poll_deadline(d, deadline))
            return error;
        return ipc::semaphore_operate(int(a), b, c, deadline);
    }
    case LinuxCall::futex:
        return futex_request(frame);
    case LinuxCall::sigaltstack: {
        auto translated = frame;
        translated.rax = TU_SIGALTSTACK;
        return dispatch_native(translated);
    }
    case LinuxCall::madvise:
        return c <= TU_MADV_COLLAPSE ? dispatch_native(frame) : -TU_EINVAL;
    case LinuxCall::open:
        return open_file(TU_AT_FDCWD, a, unsigned(b), unsigned(c));
    case LinuxCall::openat:
        return open_file(int(a), b, unsigned(c), unsigned(d));
    case LinuxCall::creat:
        return open_file(TU_AT_FDCWD, a, TU_O_CREAT | TU_O_WRONLY | TU_O_TRUNC, unsigned(b));
    case LinuxCall::newfstatat:
    case LinuxCall::statx: {
        constexpr uint32_t no_automount = 0x800, empty_path = 0x1000, sync_type = 0x6000;
        const bool extended = LinuxCall(frame.rax) == LinuxCall::statx;
        unsigned flags = unsigned(extended ? c : d);
        if (extended) {
            // STATX__RESERVED and the combination of both sync flags are
            // invalid. There is no automounter in the private worker view.
            if ((d & 0x80000000u) || (flags & sync_type) == sync_type)
                return -TU_EINVAL;
            flags &= ~sync_type;
        }
        if (flags & ~(no_automount | empty_path | TU_AT_SYMLINK_NOFOLLOW))
            return -TU_EINVAL;
        // Only this adapter chooses the result codec. Do not infer statx
        // from a spare argument register left by a four-argument syscall.
        return translated(TU_FSTATAT, a, b, extended ? frame.r8 : c, flags & ~no_automount,
                          extended);
    }
    case LinuxCall::setxattr:
    case LinuxCall::lsetxattr:
    case LinuxCall::fsetxattr:
    case LinuxCall::getxattr:
    case LinuxCall::lgetxattr:
    case LinuxCall::fgetxattr:
    case LinuxCall::listxattr:
    case LinuxCall::llistxattr:
    case LinuxCall::flistxattr:
    case LinuxCall::removexattr:
    case LinuxCall::lremovexattr:
    case LinuxCall::fremovexattr: {
        // Linux x86-64 numbers these as four adjacent triples (path,
        // nofollow, fd). Keep user flags separate from native control bits.
        static constexpr unsigned operations[]{TU_XATTR_SET, TU_XATTR_GET, TU_XATTR_LIST,
                                               TU_XATTR_REMOVE};
        static constexpr unsigned modes[]{0, TU_XATTR_NOFOLLOW, TU_XATTR_DESCRIPTOR};
        static_assert(unsigned(LinuxCall::fremovexattr) - unsigned(LinuxCall::setxattr) == 11);
        const auto offset = frame.rax - unsigned(LinuxCall::setxattr);
        const auto op = operations[offset / 3], mode = modes[offset % 3];
        const bool descriptor = mode == TU_XATTR_DESCRIPTOR;
        const auto flags = op == TU_XATTR_SET ? unsigned(frame.r8) : 0;
        if (flags & ~unsigned(TU_XATTR_CREATE | TU_XATTR_REPLACE))
            return -TU_EINVAL;
        return translated(TU_XATTR, descriptor ? a : uint64_t(TU_AT_FDCWD), descriptor ? 0 : a,
                          op == TU_XATTR_LIST ? 0 : b,
                          op == TU_XATTR_LIST     ? b
                          : op == TU_XATTR_REMOVE ? 0
                                                  : c,
                          op == TU_XATTR_LIST     ? c
                          : op == TU_XATTR_REMOVE ? 0
                                                  : d,
                          op | mode | flags);
    }
    case LinuxCall::lstat:
        return translated(TU_FSTATAT, TU_AT_FDCWD, a, b, TU_AT_SYMLINK_NOFOLLOW);
    case LinuxCall::getdents64:
        return translated(TU_GETDENTS, a, b, unsigned(c));
    case LinuxCall::mkdir:
        return translated(TU_MKDIRAT, TU_AT_FDCWD, a, b);
    case LinuxCall::rmdir:
    case LinuxCall::unlink:
        return translated(TU_UNLINKAT, TU_AT_FDCWD, a,
                          LinuxCall(frame.rax) == LinuxCall::rmdir ? TU_AT_REMOVEDIR : 0);
    case LinuxCall::link:
        return translated(TU_LINKAT, TU_AT_FDCWD, a, TU_AT_FDCWD, b);
    case LinuxCall::rename:
        return translated(TU_RENAMEAT, TU_AT_FDCWD, a, TU_AT_FDCWD, b);
    case LinuxCall::renameat2:
        return frame.r8 ? -TU_EINVAL : translated(TU_RENAMEAT, a, b, c, d);
    case LinuxCall::symlink:
        return translated(TU_SYMLINKAT, a, TU_AT_FDCWD, b);
    case LinuxCall::readlink:
        return translated(TU_READLINKAT, TU_AT_FDCWD, a, b, c);
    case LinuxCall::chmod:
        return translated(TU_FCHMODAT, TU_AT_FDCWD, a, b);
    case LinuxCall::chown:
    case LinuxCall::lchown:
        return translated(TU_FCHOWNAT, TU_AT_FDCWD, a, b, c,
                          LinuxCall(frame.rax) == LinuxCall::lchown ? TU_AT_SYMLINK_NOFOLLOW : 0);
    case LinuxCall::fchmodat:
        return translated(TU_FCHMODAT, a, b, c);
    case LinuxCall::fchmodat2:
        return translated(TU_FCHMODAT, a, b, c, unsigned(d));
    case LinuxCall::faccessat:
        return translated(TU_FACCESSAT, a, b, c);
    case LinuxCall::faccessat2:
        return translated(TU_FACCESSAT, a, b, c, d);
    case LinuxCall::fallocate:
        return translated(TU_FALLOCATE, a, c, d, b);
    case LinuxCall::fadvise64:
        return translated(TU_FADVISE, a, b, c, d);
    case LinuxCall::dup3:
        if (!admitted(*task.process, TU_DUP2))
            return -TU_EPERM;
        if (int(a) == int(b) || (unsigned(c) & ~unsigned(TU_O_CLOEXEC)))
            return -TU_EINVAL;
        if (int(b) < 0)
            return -TU_EBADF; // -1 means "choose a slot" to vfs::duplicate.
        return vfs::duplicate(*task.process->files, int(a), 0, int(b), unsigned(c) != 0);
    case LinuxCall::uname: {
        // Linux's utsname has a sixth domainname field. Identify the
        // compatibility ABI separately from the real Tunix kernel version.
        struct Uts {
            tunix_utsname host;
            char domain[65];
        } identity{{"Linux", "tunix", "6.18.0-tunix", TUNIX_BUILD_VERSION, "x86_64"}, "(none)"};

        if (task.process->domain->hostname[0])
            __builtin_memcpy(identity.host.nodename, task.process->domain->hostname, 65);
        return copy_to(*task.process->space, a, &identity, sizeof(identity)) ? 0 : -TU_EFAULT;
    }
    case LinuxCall::getcpu: {
        // A migration after the sample is possible, as with TSC_AUX.
        const uint32_t number = x86::current_cpu().id.value, node = 0;
        auto& space = *task.process->space;
        if ((a && !copy_to(space, a, &number, sizeof(number))) ||
            (b && !copy_to(space, b, &node, sizeof(node))))
            return -TU_EFAULT;
        return 0;
    }
    case LinuxCall::sched_getaffinity:
        return affinity(task, int(a), b, c);
    case LinuxCall::gettimeofday:
    case LinuxCall::time: {
        uint64_t ns;
        if (!clock::realtime(ns))
            return -TU_EIO;
        const int64_t seconds = ns / 1000000000;
        auto& space = *task.process->space;
        if (LinuxCall(frame.rax) == LinuxCall::time)
            return !a || copy_to(space, a, &seconds, sizeof(seconds)) ? seconds : -TU_EFAULT;
        const int64_t time[]{seconds, int64_t((ns % 1000000000) / 1000)};
        const uint64_t zone = 0;
        if ((a && !copy_to(space, a, time, sizeof(time))) ||
            (b && !copy_to(space, b, &zone, sizeof(zone))))
            return -TU_EFAULT;
        return 0;
    }
    case LinuxCall::times:
    case LinuxCall::getrusage: {
        if (!admitted(*task.process, TU_USAGE_QUERY))
            return -TU_EPERM;
        return LinuxCall(frame.rax) == LinuxCall::times ? linux_times(a) : linux_usage(int(a), b);
    }
    case LinuxCall::waitid:
        return translated(TU_WAITID, a, b, c, d, frame.r8);
    case LinuxCall::rt_sigtimedwait:
        if (d != sizeof(uint64_t))
            return -TU_EINVAL;
        return translated(TU_SIGTIMEDWAIT, a, b, c, sizeof(tunix_siginfo_v2));
    case LinuxCall::rt_sigqueueinfo: {
        linux_signal::Info info;
        if (!copy_from(*task.process->space, &info, c, sizeof(info)))
            return -TU_EFAULT;
        // Never import a foreign sender identity, privilege or kernel code.
        if (info.code != -1)
            return -TU_EPERM;
        return translated(TU_SIGQUEUE, a, b, info.queued.value);
    }
    case LinuxCall::getitimer:
        return translated(TU_GETITIMER, a, b);
    case LinuxCall::alarm:
        return translated(TU_ALARM, a);
    case LinuxCall::setitimer:
        return translated(TU_SETITIMER, a, b, c);
    case LinuxCall::clock_nanosleep:
        return translated(TU_CLOCK_NANOSLEEP, a == boot_clock ? uint64_t(TU_CLOCK_MONOTONIC) : a, b,
                          c, d);
    case LinuxCall::clock_getres:
    case LinuxCall::clock_gettime:
        if (a == boot_clock)
            return translated(frame.rax, TU_CLOCK_MONOTONIC, b);
        // Exclude native process-reference encodings.
        return a <= 3 ? dispatch_native(frame) : -TU_EINVAL;
    case LinuxCall::prctl: {
        constexpr unsigned set_name = 15, get_name = 16;
        auto& space = *task.process->space;
        switch (int(a)) {
        case set_name: {
            char name[sizeof(task.linux_comm)]{};
            // Linux truncates to TASK_COMM_LEN-1. Stop at the first NUL,
            // including when the next user page is not mapped.
            for (size_t i = 0; i + 1 < sizeof(name); ++i) {
                if (!copy_from(space, name + i, b + i, 1))
                    return -TU_EFAULT;
                if (!name[i])
                    break;
            }
            __builtin_memcpy(task.linux_comm, name, sizeof(name));
            return 0;
        }
        case get_name:
            return copy_to(space, b, task.linux_comm, sizeof(task.linux_comm)) ? 0 : -TU_EFAULT;
        case TU_PR_SET_NO_NEW_PRIVS:
        case TU_PR_GET_NO_NEW_PRIVS:
        case TU_PR_SET_THP_DISABLE:
        case TU_PR_GET_THP_DISABLE:
            // Linux prctl has only five arguments. r9 is unspecified.
            return translated(TU_PRCTL, unsigned(a), b, c, d, frame.r8);
        default:
            return -TU_EINVAL;
        }
    }
    case LinuxCall::arch_prctl:
        return architecture(frame);
    case LinuxCall::brk:
        return change_break(*task.process, a);
    case LinuxCall::mmap: {
        if (c & execute)
            return -TU_EACCES;
        constexpr uint64_t supported = TU_MAP_PRIVATE | TU_MAP_SHARED | TU_MAP_ANONYMOUS |
                                       TU_MAP_STACK | TU_MAP_FIXED | TU_MAP_NORESERVE |
                                       TU_MAP_POPULATE | TU_MAP_FIXED_NOREPLACE;
        if (d & ~supported)
            return -TU_EINVAL;
        // Native descriptor rights and VM replacement checks remain authoritative.
        return translated(TU_MMAP, a, b, c, d, (d & TU_MAP_ANONYMOUS) ? UINT64_MAX : frame.r8,
                          frame.r9);
    }
    case LinuxCall::mprotect:
        return (c & execute) ? -TU_EACCES : dispatch_native(frame);
    case LinuxCall::setrlimit:
    case LinuxCall::getrlimit:
        return a <= TU_RLIMIT_NICE ? dispatch_native(frame) : -TU_EINVAL;
    case LinuxCall::prlimit64: {
        if (a && a != uint32_t(task.process->pid))
            return -TU_EPERM;
        if (b > TU_RLIMIT_NICE)
            return -TU_EINVAL;
        if (c && d) {
            if (!admitted(*task.process, TU_SETRLIMIT))
                return -TU_EPERM;
            return resource_syscall(TU_SETRLIMIT, b, c, d);
        }
        if (c)
            return translated(TU_SETRLIMIT, b, c);
        return d ? translated(TU_GETRLIMIT, b, d) : 0;
    }
    }
    // Includes x32, native extensions and rseq. Never
    // report success for a registration whose semantics we don't own.
    return -TU_ENOSYS;
}
}

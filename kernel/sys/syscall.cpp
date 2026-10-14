#include "../proc/user_internal.hpp"
#include <kernel/console.hpp>
#include <kernel/clock.hpp>
#include <kernel/x86_io.hpp>

namespace kernel::user {
namespace {
long write_console(int fd, uintptr_t address, size_t bytes) {
    auto& p = *current_task()->process;
    {
        LockedIrq guard(p.files->lock);
        if (fd < 0 || fd >= 32 || !(p.files->access[fd] & 2))
            return -TU_EBADF;
    }
    if (bytes > INT64_MAX)
        return -TU_EINVAL;
    size_t done = 0;
    while (done < bytes) {
        char buffer[129];
        const auto count = bytes - done < 128 ? bytes - done : 128;
        if (!copy_from(*p.space, buffer, address + done, count))
            return done ? long(done) : -TU_EFAULT;
        buffer[count] = 0;
        // The bootstrap console treats NUL as a nonprinting terminal control.
        // Preserve subsequent spans, and emit each span without per-byte printf.
        console::Record record;
        size_t start = 0;
        for (size_t i = 0; i <= count; ++i)
            if (!buffer[i]) {
                console::write(buffer + start);
                start = i + 1;
            }
        done += count;
    }
    return long(done);
}

long file_call(int operation, int fd, int argument, uint64_t value) {
    auto& files = *current_task()->process->files;
    LockedIrq guard(files.lock);
    if (fd < 0 || fd >= 32 || !files.access[fd])
        return -TU_EBADF;
    if (operation == TU_READ)
        return (files.access[fd] & 1) ? 0 : -TU_EBADF;
    if (operation == TU_CLOSE) {
        files.access[fd] = 0;
        files.close_on_exec &= ~(1u << fd);
        return 0;
    }
    if (operation == TU_FCNTL) {
        if (argument == 1)
            return (files.close_on_exec >> fd) & 1; // F_GETFD.
        if (argument == 2) {                        // F_SETFD / FD_CLOEXEC.
            if (value & ~1ull)
                return -TU_EINVAL;
            files.close_on_exec = (files.close_on_exec & ~(1u << fd)) | (uint32_t(value) << fd);
            return 0;
        }
        return -TU_EINVAL;
    }
    if (operation == TU_DUP2) {
        if (argument < 0 || argument >= 32)
            return -TU_EBADF;
        if (fd == argument)
            return fd;
    } else {
        for (argument = 0; argument < 32 && files.access[argument]; ++argument) {
        }
        if (argument == 32)
            return -TU_EMFILE;
    }
    files.access[argument] = files.access[fd];
    files.close_on_exec &= ~(1u << argument);
    return argument;
}

long sleep(uintptr_t request, uintptr_t remainder) {
    auto& task = *current_task();
    tunix_timespec duration;
    if (!copy_from(*task.process->space, &duration, request, sizeof(duration)))
        return -TU_EFAULT;
    const auto now = clock::now();
    if (duration.tv_sec < 0 || duration.tv_nsec < 0 || duration.tv_nsec >= 1000000000 ||
        uint64_t(duration.tv_sec) > (UINT64_MAX - now - uint64_t(duration.tv_nsec)) / 1000000000)
        return -TU_EINVAL;
    const auto deadline = now + uint64_t(duration.tv_sec) * 1000000000 + duration.tv_nsec;
    const auto result =
        task.thread->sleep_queue.wait([](void*) { return false; }, nullptr, deadline, true);
    if (result == thread::WaitResult::interrupted) {
        const auto current = clock::now();
        const auto left = deadline > current ? deadline - current : 0;
        const tunix_timespec remaining{int64_t(left / 1000000000), int64_t(left % 1000000000)};
        if (remainder && !copy_to(*task.process->space, remainder, &remaining, sizeof(remaining)))
            return -TU_EFAULT;
        return -TU_EINTR;
    }
    return result == thread::WaitResult::timed_out ? 0 : -TU_EINVAL;
}

long dispatch(x86::InterruptFrame& frame) {
    auto& task = *current_task();
    auto& p = *task.process;
    const auto a = frame.rdi, b = frame.rsi, c = frame.rdx, d = frame.r10, e = frame.r8;
    switch (frame.rax) {
    case TU_GETPID:
        return p.pid;
    case TU_GETPPID:
        return __atomic_load_n(&p.parent, __ATOMIC_ACQUIRE);
    case TU_GETTID:
        return task.tid;
    case TU_FORK:
        return create_child(frame, TU_SIGCHLD, 0, 0, 0, 0);
    case TU_CLONE:
        return create_child(frame, a, b, c, d, e);
    case TU_EXIT_THREAD:
        exit_task((a & 255) << 8, false);
    case TU_EXIT_GROUP:
        exit_task((a & 255) << 8, true);
    case TU_WAITPID:
        if (d)
            return -TU_EINVAL; // rusage is not part of this initial wait ABI.
        return wait_child(int32_t(a), b, unsigned(c));
    case TU_EXECVE:
        return execute_image(frame, a, b, c);
    case TU_GETPGRP:
        return __atomic_load_n(&p.group, __ATOMIC_ACQUIRE);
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
    case TU_SIGSUSPEND:
        if (b != 8)
            return -TU_EINVAL;
        return signal_suspend(a, false);
    case TU_PAUSE:
        return signal_suspend(0, true);
    case TU_KILL:
        return signal_send(int32_t(a), int(b));
    case TU_TGKILL:
        if (int32_t(a) <= 0 || int32_t(b) <= 0)
            return -TU_EINVAL;
        return signal_send(int32_t(a), int(c), int32_t(b));
    case TU_FUTEX:
        return futex(a, int(b), uint32_t(c), d);
    case TU_SET_TID_ADDRESS:
        task.clear_tid = a;
        return task.tid;
    case TU_NANOSLEEP:
        return sleep(a, b);
    case TU_YIELD:
        thread::yield();
        return 0;
    case TU_WRITE:
        return write_console(int(a), b, c);
    case TU_READ:
    case TU_CLOSE:
    case TU_DUP:
    case TU_DUP2:
    case TU_FCNTL:
        return file_call(int(frame.rax), int(a), int(b), c);
    case TU_MMAP:
        if (d != (TU_MAP_PRIVATE | TU_MAP_ANONYMOUS) || int64_t(e) != -1 || frame.r9 ||
            (c & ~7ull) || (c & 6) == 6)
            return -TU_EINVAL;
        {
            const auto address = map_anonymous(*p.space, a, b, unsigned(c));
            return address ? long(address) : -TU_ENOMEM;
        }
    case TU_MUNMAP:
        if (!b || b > top - bottom - 4095 || (a & 4095))
            return -TU_EINVAL;
        return unmap(*p.space, a, (b + 4095) & ~uint64_t(4095)) ? 0 : -TU_EINVAL;
    case TU_MPROTECT:
        if (!b || b > top - bottom - 4095 || (a & 4095) || (c & ~7ull) || (c & 6) == 6)
            return -TU_EINVAL;
        return protect(*p.space, a, (b + 4095) & ~uint64_t(4095), unsigned(c)) ? 0 : -TU_ENOMEM;
    case TU_ARCH_PRCTL:
        if (a == 0x1001 || a == 0x1002) {
            if (b > 0x00007fffffffffff && b < 0xffff800000000000ull)
                return -TU_EINVAL;
            x86::wrmsr(a == 0x1002 ? 0xc0000100 : 0xc0000102, b);
            return 0;
        }
        if (a == 0x1003 || a == 0x1004) {
            const auto base = x86::rdmsr(a == 0x1003 ? 0xc0000100 : 0xc0000102);
            return copy_to(*p.space, b, &base, 8) ? 0 : -TU_EFAULT;
        }
        return -TU_EINVAL;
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
}

void syscall(x86::InterruptFrame& frame) {
    auto* task = current_task();
    if (!task)
        debug::panic("syscall", "entry without process");
    task->syscall_number = frame.rax;
    x86::enable_interrupts();
    frame.rax = uint64_t(dispatch(frame));
    x86::disable_interrupts();
}
}

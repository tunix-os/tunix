// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/vm.h>
#include <tunix/userfs.h>
#include <tunix/display_surface.h>
#include <tunix/display_inventory.h>
#include <tunix/device_launch.h>
#include <tunix/display_selection.h>
#include <tunix/seat.h>
#include <tunix/capture.h>
#include <tunix/scheduling.h>
#include <tunix/workload.h>
#include <unistd.h>
#include <net/if.h>
#include <signal.h>
#include <string.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <tunix/file_attributes.h>
#include <tunix/login.h>
#include <tunix/sysctl.h>
#include <tunix/nic_queue.h>
#include <tunix/network_context.h>
#include <tunix/resolver.h>
#include <tunix/network_management.h>
#include <tunix/network_socket.hpp>
#include <tunix/event.h>
#include <tunix/event_deadline.h>
#include <tunix/network_service.h>
#include <tunix/service_io.h>
#include <tunix/checked_copy.h>
#include "service_dispatch.hpp"
#include "socket_direct.hpp"
#include "thread_internal.hpp"
#include <tunix/compatibility.h>
#include <tunix/mount_namespace.h>
#include <tunix/cap_profile.h>
#include <tunix/jit.h>
#include <tunix/mount.h>
#include <tunix/storage.h>
#include <tunix/storage_service.h>
#include <tunix/hardware_info.h>
#include <tunix/kernel_log.h>
#include <sys/shm.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <tunix/fs_info.h>

static_assert(sizeof(struct statvfs) == sizeof(tunix_fs_info));
static_assert(sizeof(struct itimerval) == sizeof(tunix_itimerval));
static_assert(sizeof(siginfo_t) == sizeof(tunix_siginfo_v2));
static_assert(sizeof(stack_t) == sizeof(tunix_sigstack));
static_assert(offsetof(struct statvfs, f_fstypename) == offsetof(tunix_fs_info, type));
static_assert(sizeof(utsname) == sizeof(tunix_utsname));
#include <sys/mman.h>
#include <mqueue.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <stdarg.h>
#include <stdlib.h>
#include <tunix.h>
#include <tunix/pty.h>
#include <tunix/tls.h>
#include <tunix/capability.h>
#include <tunix/confinement.h>
#include <tunix/ipc.h>
#include <tunix/service.h>
#include <tunix/stream_service.h>
#include <tunix/power.h>
#include <tunix/process_info.h>
#include <tunix/usage.h>
#include <time.h>
#include <tunix/terminal_service.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>

extern "C" void __signal_restorer();
extern "C" int __tunix_loader_prefork() __attribute__((weak));
extern "C" void __tunix_loader_postfork(long) __attribute__((weak));
extern "C" void __tunix_loader_exit() __attribute__((weak));
extern "C" void __tunix_environment_prefork() __attribute__((weak));
extern "C" void __tunix_environment_postfork(long) __attribute__((weak));
extern "C" void __tunix_timezone_prefork() __attribute__((weak));
extern "C" void __tunix_timezone_postfork(long) __attribute__((weak));
extern "C" void __tunix_random_prefork() __attribute__((weak));
extern "C" void __tunix_random_postfork(long) __attribute__((weak));
extern "C" void __tunix_system_prefork() __attribute__((weak));
extern "C" void __tunix_system_postfork(long) __attribute__((weak));
extern "C" void __tunix_stdio_prefork() __attribute__((weak));
extern "C" void __tunix_stdio_postfork(long, bool) __attribute__((weak));
extern "C" void __tunix_stdio_exit() __attribute__((weak));
extern "C" void __tunix_malloc_prefork() __attribute__((weak));
extern "C" void __tunix_malloc_postfork(long) __attribute__((weak));
extern "C" void __tunix_thread_prefork() __attribute__((weak));
extern "C" void __tunix_callback_prefork() __attribute__((weak));
extern "C" void __tunix_callback_postfork(long) __attribute__((weak));
extern "C" int __tunix_callback_register(const sigevent&, bool, uint64_t&);
extern "C" void __tunix_callback_forget(uint64_t);
extern "C" void __tunix_thread_postfork(long) __attribute__((weak));
extern "C" void __tunix_named_prefork() __attribute__((weak));
extern "C" void __tunix_named_postfork(long) __attribute__((weak));
extern "C" void __tunix_sync_prefork() __attribute__((weak));
extern "C" void __tunix_sync_postfork(long) __attribute__((weak));
extern "C" long __clone_raw(int (*)(void*), void*, int, void*, pid_t*, void*, pid_t*);

extern "C" long tunix_syscall6(long number, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d,
                               uintptr_t e, uintptr_t f) {
    register uintptr_t r10 asm("r10") = d;
    register uintptr_t r8 asm("r8") = e;
    register uintptr_t r9 asm("r9") = f;
    long result;
    asm volatile("syscall"
                 : "=a"(result)
                 : "a"(number), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                 : "rcx", "r11", "memory", "cc");
    return result;
}

extern "C" int* __errno_location() {
    uintptr_t self;
    asm volatile("movq %%fs:0, %0" : "=r"(self));
    return &reinterpret_cast<tunix_tcb_prefix*>(self)->error;
}

namespace {
long translate(long result) {
    if (result < 0 && result >= -4095) {
        errno = int(-result);
        return -1;
    }
    return result;
}

long call(long operation, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0, uintptr_t d = 0,
          uintptr_t e = 0, uintptr_t f = 0) {
    return translate(tunix_syscall6(operation, a, b, c, d, e, f));
}

// The bootstrap loader links these wrappers without the pthread runtime.
extern "C" long __tunix_cancel_begin(long) __attribute__((weak));
extern "C" void __tunix_cancel_complete() __attribute__((weak));

long cancel_number(long operation) {
    return __tunix_cancel_begin ? __tunix_cancel_begin(operation) : operation;
}

long cancel_result(long result) {
    if (result == -TU_ECANCELED && __tunix_cancel_complete)
        __tunix_cancel_complete();
    return result;
}

long invoke_cancel_number(long number, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0,
                          uintptr_t d = 0, uintptr_t e = 0, uintptr_t f = 0) {
    return cancel_result(number < 0 ? number : tunix_syscall6(number, a, b, c, d, e, f));
}

long call_cancel(long operation, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0, uintptr_t d = 0,
                 uintptr_t e = 0, uintptr_t f = 0) {
    return translate(invoke_cancel_number(cancel_number(operation), a, b, c, d, e, f));
}

uintptr_t pointer(const void* p) {
    return reinterpret_cast<uintptr_t>(p);
}

// Atexit and Itanium ABI destructors share reverse registration order. The
// first 32 entries require no heap, even during early process startup.
struct ExitCallback {
    void (*plain)();
    void (*destruct)(void*);
    void* argument;
    void* dso;
    ExitCallback* next;
    bool allocated;
};

ExitCallback initial_exit[32];
unsigned initial_used;
ExitCallback* callbacks;
bool exit_lock;

struct ForkHandler {
    void (*prepare)();
    void (*parent)();
    void (*child)();
    ForkHandler *previous, *next;
};

ForkHandler *first_fork_handler, *last_fork_handler;
bool fork_lock;

void lock_fork() {
    while (__atomic_exchange_n(&fork_lock, true, __ATOMIC_ACQUIRE))
        sched_yield();
}

void unlock_fork() {
    __atomic_store_n(&fork_lock, false, __ATOMIC_RELEASE);
}

void lock_exit() {
    while (__atomic_exchange_n(&exit_lock, true, __ATOMIC_ACQUIRE))
        sched_yield();
}

void unlock_exit() {
    __atomic_store_n(&exit_lock, false, __ATOMIC_RELEASE);
}

int add_callback(ExitCallback value) {
    lock_exit();
    ExitCallback* entry;
    if (initial_used < 32) {
        entry = &initial_exit[initial_used++];
    } else {
        // fork acquires the allocator lock before the callback lock.
        unlock_exit();
        entry = static_cast<ExitCallback*>(malloc(sizeof(*entry)));
        if (!entry)
            return -1;
        value.allocated = true;
        lock_exit();
    }
    value.next = callbacks;
    *entry = value;
    callbacks = entry;
    unlock_exit();
    return 0;
}

template <class Match> bool run_callback(Match matches) {
    lock_exit();
    ExitCallback** link = &callbacks;
    while (*link && !matches(**link))
        link = &(*link)->next;
    ExitCallback* entry = *link;
    if (!entry) {
        unlock_exit();
        return false;
    }
    const ExitCallback value = *entry;
    *link = value.next;
    unlock_exit();
    if (value.allocated)
        free(entry);
    if (value.destruct)
        value.destruct(value.argument);
    else
        value.plain();
    return true;
}

}

long tunix::dispatch::local_notify(unsigned operation, uint64_t identity) {
    if (operation == TU_BINDING_WAIT || operation == TU_BINDING_POLL_READ)
        return invoke_cancel_number(cancel_number(TU_SERVICE_CONTROL), TU_SERVICE_BINDING,
                                    operation, identity, TU_INTERFACE_UNIX);
    return tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_BINDING, operation, identity,
                          TU_INTERFACE_UNIX, 0, 0);
}

extern "C" {
int pthread_atfork(void (*prepare)(), void (*parent)(), void (*child)()) {
    const int saved_errno = errno;
    auto* handler = static_cast<ForkHandler*>(malloc(sizeof(ForkHandler)));
    if (!handler) {
        errno = saved_errno;
        return ENOMEM;
    }
    lock_fork();
    *handler = {prepare, parent, child, last_fork_handler, nullptr};
    if (last_fork_handler)
        last_fork_handler->next = handler;
    else
        first_fork_handler = handler;
    last_fork_handler = handler;
    unlock_fork();
    errno = saved_errno;
    return 0;
}

static pid_t fork_impl(bool close_pipe_streams, unsigned handoff = 0) {
    tunix::thread::DeferCancellation cancel_guard;
    // The list is append-only. Capture the last visible handler before
    // invoking callbacks, and stop before reading that node's mutable next link.
    lock_fork();
    const auto* first = first_fork_handler;
    const auto* last = last_fork_handler;
    unlock_fork();
    for (auto* handler = last; handler; handler = handler->previous)
        if (handler->prepare)
            handler->prepare();

    sigset_t all, previous = 0;
    sigfillset(&all);
    const auto masked = pthread_sigmask(SIG_SETMASK, &all, &previous);
    long result = -masked;
    const int loader_error = !masked && __tunix_loader_prefork ? __tunix_loader_prefork() : 0;
    if (loader_error) {
        result = -loader_error;
        pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    }
    if (!masked && !loader_error) {
        // Lock order: loader -> adapter registry -> runtime transactions/registry -> callbacks -> once -> named cache ->
        // system -> environment -> timezone -> PRNG -> stdio registry/streams -> allocator -> atexit -> atfork.
        // Signals cannot run application callbacks while these are held.
        if (__tunix_thread_prefork)
            __tunix_thread_prefork();
        if (__tunix_callback_prefork)
            __tunix_callback_prefork();
        if (__tunix_sync_prefork)
            __tunix_sync_prefork();
        if (__tunix_named_prefork)
            __tunix_named_prefork();
        if (__tunix_system_prefork)
            __tunix_system_prefork();
        if (__tunix_environment_prefork)
            __tunix_environment_prefork();
        if (__tunix_timezone_prefork)
            __tunix_timezone_prefork();
        if (__tunix_random_prefork)
            __tunix_random_prefork();
        if (__tunix_stdio_prefork)
            __tunix_stdio_prefork();
        if (__tunix_malloc_prefork)
            __tunix_malloc_prefork();
        lock_exit();
        lock_fork();
        result = handoff ? tunix_syscall6(TU_CAP_PROFILE, handoff, 0, 0, 0, 0, 0)
                         : tunix_syscall6(TU_FORK, 0, 0, 0, 0, 0, 0);
        unlock_fork();
        __atomic_store_n(&exit_lock, false, __ATOMIC_RELEASE);
        if (__tunix_malloc_postfork)
            __tunix_malloc_postfork(result);
        if (__tunix_stdio_postfork)
            __tunix_stdio_postfork(result, close_pipe_streams);
        if (__tunix_random_postfork)
            __tunix_random_postfork(result);
        if (__tunix_timezone_postfork)
            __tunix_timezone_postfork(result);
        if (__tunix_environment_postfork)
            __tunix_environment_postfork(result);
        if (__tunix_system_postfork)
            __tunix_system_postfork(result);
        if (__tunix_named_postfork)
            __tunix_named_postfork(result);
        // Once frames in vanished stacks must be repaired before reclamation.
        if (__tunix_sync_postfork)
            __tunix_sync_postfork(result);
        if (__tunix_callback_postfork)
            __tunix_callback_postfork(result);
        if (__tunix_thread_postfork)
            __tunix_thread_postfork(result);
        if (__tunix_loader_postfork)
            __tunix_loader_postfork(result);
        if (!result)
            __tunix_service_reset(-1);
        pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    }
    for (auto* handler = first; handler; handler = handler->next) {
        auto callback = result == 0 ? handler->child : handler->parent;
        if (callback)
            callback();
        if (handler == last)
            break;
    }
    if (result < 0) {
        errno = int(-result);
        return -1;
    }
    return result;
}

int tunix_remote_fork(unsigned operation) {
    if (operation != TU_CAP_FORK_MONITOR && operation != TU_CAP_FORK_SESSION) {
        errno = EINVAL;
        return -1;
    }
    return fork_impl(false, operation);
}

pid_t fork() {
    return fork_impl(false);
}

// Popen needs the same fork repair, plus closure of previous pipe streams in
// the child. Passing intent explicitly avoids a new registry lock or TLS mode.
pid_t __tunix_fork_pipe() {
    return fork_impl(true);
}

uid_t getuid() {
    return call(TU_GETUID);
}

uid_t geteuid() {
    return call(TU_GETEUID);
}

gid_t getgid() {
    return call(TU_GETGID);
}

gid_t getegid() {
    return call(TU_GETEGID);
}

int setuid(uid_t id) {
    return call(TU_SETUID, id);
}

int setgid(gid_t id) {
    return call(TU_SETGID, id);
}

int seteuid(uid_t id) {
    if (id == UINT32_MAX) {
        errno = EINVAL;
        return -1;
    }
    return setresuid(UINT32_MAX, id, UINT32_MAX);
}

int setegid(gid_t id) {
    if (id == UINT32_MAX) {
        errno = EINVAL;
        return -1;
    }
    return setresgid(UINT32_MAX, id, UINT32_MAX);
}

int setresuid(uid_t real, uid_t effective, uid_t saved) {
    return call(TU_SETRESUID, real, effective, saved);
}

int getresuid(uid_t* real, uid_t* effective, uid_t* saved) {
    return call(TU_GETRESUID, pointer(real), pointer(effective), pointer(saved));
}

int setresgid(gid_t real, gid_t effective, gid_t saved) {
    return call(TU_SETRESGID, real, effective, saved);
}

int getresgid(gid_t* real, gid_t* effective, gid_t* saved) {
    return call(TU_GETRESGID, pointer(real), pointer(effective), pointer(saved));
}

int getgroups(int size, gid_t* groups) {
    return call(TU_GETGROUPS, size, pointer(groups));
}

int setgroups(size_t size, const gid_t* groups) {
    return call(TU_SETGROUPS, size, pointer(groups));
}

int tunix_confinement_get(tunix_confinement* output) {
    return call(TU_CONFINEMENT, TU_CONFINEMENT_GET, pointer(output));
}

extern "C" long __tunix_thread_confine(uint64_t);

int tunix_confine(uint64_t allowed) {
    const auto result = __tunix_thread_confine(allowed);
    if (result < 0) {
        errno = int(-result);
        return -1;
    }
    return int(result);
}

int tunix_worker_spawn(const tunix_worker* request) {
    return call(TU_CONFINEMENT, TU_CONFINEMENT_SPAWN, pointer(request));
}

int tunix_cap_enter() {
    return call(TU_CAP_ENTER);
}

int tunix_cap_getmode(uint32_t* mode) {
    return call(TU_CAP_GETMODE, pointer(mode));
}

int tunix_device_rights_get(uint64_t* rights) {
    return call(TU_DEVICE_RIGHTS_GET, pointer(rights));
}

int tunix_device_rights_limit(uint64_t rights) {
    return call(TU_DEVICE_RIGHTS_LIMIT, rights);
}

pid_t getpid() {
    return call(TU_GETPID);
}

pid_t getppid() {
    return call(TU_GETPPID);
}

pid_t gettid() {
    return call(TU_GETTID);
}

pid_t wait(int* s) {
    return waitpid(-1, s, 0);
}

pid_t waitpid(pid_t pid, int* s, int options) {
    return call_cancel(TU_WAITPID, pid, pointer(s), options);
}

int waitid(idtype_t type, id_t id, siginfo_t* info, int options) {
    return call_cancel(TU_WAITID, type, id, pointer(info), options);
}

[[noreturn]] void _exit(int s) {
    call(TU_EXIT_GROUP, s);
    for (;;)
        asm volatile("ud2");
}

[[noreturn]] void _Exit(int s) {
    _exit(s);
}

[[noreturn]] void exit(int s) {
    if (__tunix_loader_exit)
        __tunix_loader_exit();
    while (run_callback([](const ExitCallback&) { return true; })) {
    }
    if (__tunix_stdio_exit)
        __tunix_stdio_exit();
    _exit(s);
}

int atexit(void (*fn)()) {
    return fn ? add_callback({fn, nullptr, nullptr, nullptr, nullptr, false}) : -1;
}

int __cxa_atexit(void (*destruct)(void*), void* argument, void* dso) {
    return destruct ? add_callback({nullptr, destruct, argument, dso, nullptr, false}) : -1;
}

void __cxa_finalize(void* dso) {
    while (run_callback([dso](const ExitCallback& entry) {
        return entry.destruct && (!dso || entry.dso == dso);
    })) {
    }
}

// The runtime loader invokes this while the retiring image is still executable.
// Plain atexit has no DSO argument, so use the executable address of the callback.
__attribute__((visibility("hidden"))) void
__tunix_finalize_atexit(bool (*owns)(uintptr_t, const void*), const void* image) {
    while (run_callback([&](const ExitCallback& entry) {
        return entry.plain && owns(reinterpret_cast<uintptr_t>(entry.plain), image);
    })) {
    }
}

int execve(const char* p, char* const a[], char* const e[]) {
    return call(TU_EXECVE, pointer(p), pointer(a), pointer(e));
}

int fexecve(int fd, char* const a[], char* const e[]) {
    return call(TU_FEXECVE, fd, pointer(a), pointer(e));
}

// Transport/bootstrap code can explicitly bypass dispatch without recursion.
long __tunix_native_write(int fd, const void* p, size_t n) {
    return tunix_syscall6(TU_WRITE, fd, pointer(p), n, 0, 0, 0);
}

long __tunix_native_read(int fd, void* p, size_t n) {
    return tunix_syscall6(TU_READ, fd, pointer(p), n, 0, 0, 0);
}

ssize_t write(int fd, const void* p, size_t n) {
    const auto number = cancel_number(TU_WRITE);
    return translate(cancel_result(number < 0 ? number : __tunix_service_write(fd, p, n, number)));
}

ssize_t read(int fd, void* p, size_t n) {
    const auto number = cancel_number(TU_READ);
    return translate(cancel_result(number < 0 ? number : __tunix_service_read(fd, p, n, number)));
}

int pipe(int descriptors[2]) {
    return call(TU_PIPE, pointer(descriptors));
}

int pipe2(int descriptors[2], int flags) {
    return call(TU_PIPE2, pointer(descriptors), unsigned(flags));
}

int tunix_channel_pair(int descriptors[2], int flags) {
    return call(TU_CHANNEL_PAIR, pointer(descriptors), unsigned(flags));
}

key_t ftok(const char* path, int project) {
    struct stat status;
    if (stat(path, &status))
        return key_t(-1);
    return key_t((unsigned(project) & 255) << 24 | (status.st_dev & 255) << 16 |
                 (status.st_ino & 65535));
}

int shmget(key_t key, size_t bytes, int flags) {
    return call(TU_SHMGET, key, bytes, unsigned(flags));
}

void* shmat(int id, const void* address, int flags) {
    return reinterpret_cast<void*>(call(TU_SHMAT, id, pointer(address), unsigned(flags)));
}

int shmdt(const void* address) {
    return call(TU_SHMDT, pointer(address));
}

int shmctl(int id, int command, struct shmid_ds* status) {
    return call(TU_SHMCTL, id, command, pointer(status));
}

int shm_open(const char* name, int flags, mode_t mode) {
    return call(TU_NAMED_MEMORY_OPEN, pointer(name), unsigned(flags), mode, 0);
}

int shm_unlink(const char* name) {
    return call(TU_NAMED_MEMORY_UNLINK, pointer(name), 0);
}

int ftruncate(int fd, off_t size) {
    return call(TU_FTRUNCATE, fd, uintptr_t(size));
}

mode_t umask(mode_t mask) {
    return mode_t(call(TU_UMASK, mask));
}

mqd_t mq_open(const char* name, int flags, ...) {
    mode_t mode = 0;
    const mq_attr* attributes = nullptr;
    if (flags & O_CREAT) {
        va_list arguments;
        va_start(arguments, flags);
        mode = va_arg(arguments, unsigned);
        attributes = va_arg(arguments, const mq_attr*);
        va_end(arguments);
    }
    return call(TU_MQ_OPEN, pointer(name), unsigned(flags), mode, pointer(attributes));
}

int mq_close(mqd_t fd) {
    return call_cancel(TU_MQ_CLOSE, fd);
}

int mq_notify(mqd_t fd, const struct sigevent* event) {
    tunix_sigevent native{};
    if (event) {
        native.notify = event->sigev_notify;
        if (native.notify == SIGEV_THREAD) {
            if (const auto error = __tunix_callback_register(*event, true, native.value))
                return translate(-error);
        } else {
            native.signo = event->sigev_signo;
            memcpy(&native.value, &event->sigev_value, sizeof(native.value));
        }
    }
    const auto result = call(TU_MQ_NOTIFY, fd, event ? pointer(&native) : 0);
    if (result && native.notify == SIGEV_THREAD)
        __tunix_callback_forget(native.value);
    return result;
}

int mq_unlink(const char* name) {
    return call(TU_MQ_UNLINK, pointer(name));
}

int mq_getattr(mqd_t fd, mq_attr* attributes) {
    if (!attributes) {
        errno = EFAULT;
        return -1;
    }
    return call(TU_MQ_ATTR, fd, 0, pointer(attributes));
}

int mq_setattr(mqd_t fd, const mq_attr* attributes, mq_attr* previous) {
    if (!attributes) {
        errno = EFAULT;
        return -1;
    }
    return call(TU_MQ_ATTR, fd, pointer(attributes), pointer(previous));
}

int mq_send(mqd_t fd, const char* data, size_t bytes, unsigned priority) {
    return call_cancel(TU_MQ_SEND, fd, pointer(data), bytes, priority);
}

ssize_t mq_receive(mqd_t fd, char* data, size_t bytes, unsigned* priority) {
    return call_cancel(TU_MQ_RECEIVE, fd, pointer(data), bytes, pointer(priority));
}

int mq_clocksend(mqd_t fd, const char* data, size_t bytes, unsigned priority, clockid_t clock,
                 const timespec* timeout) {
    if ((clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) || !timeout) {
        errno = EINVAL;
        return -1;
    }
    return call_cancel(TU_MQ_SEND, fd, pointer(data), bytes, priority, pointer(timeout),
                       clock == CLOCK_REALTIME);
}

ssize_t mq_clockreceive(mqd_t fd, char* data, size_t bytes, unsigned* priority, clockid_t clock,
                        const timespec* timeout) {
    if ((clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) || !timeout) {
        errno = EINVAL;
        return -1;
    }
    return call_cancel(TU_MQ_RECEIVE, fd, pointer(data), bytes, pointer(priority), pointer(timeout),
                       clock == CLOCK_REALTIME);
}

int mq_timedsend(mqd_t fd, const char* data, size_t bytes, unsigned priority,
                 const timespec* timeout) {
    return mq_clocksend(fd, data, bytes, priority, CLOCK_REALTIME, timeout);
}

ssize_t mq_timedreceive(mqd_t fd, char* data, size_t bytes, unsigned* priority,
                        const timespec* timeout) {
    return mq_clockreceive(fd, data, bytes, priority, CLOCK_REALTIME, timeout);
}

int msgget(key_t key, int flags) {
    return call(TU_MSGGET, key, unsigned(flags));
}

int msgctl(int id, int command, struct msqid_ds* status) {
    return call(TU_MSGCTL, id, command, pointer(status));
}

int msgsnd(int id, const void* message, size_t bytes, int flags) {
    return call(TU_MSGSND, id, pointer(message), bytes, unsigned(flags));
}

ssize_t msgrcv(int id, void* message, size_t bytes, long type, int flags) {
    return call(TU_MSGRCV, id, pointer(message), bytes, uintptr_t(type), unsigned(flags));
}

int semget(key_t key, int count, int flags) {
    return call(TU_SEMGET, key, count, unsigned(flags));
}

int semop(int id, struct sembuf* operations, size_t count) {
    return call(TU_SEMOP, id, pointer(operations), count);
}

int semctl(int id, int number, int command, ...) {
    uintptr_t value = 0;
    if (command == IPC_SET || command == IPC_STAT || command == SETVAL || command == SETALL ||
        command == GETALL) {
        va_list arguments;
        va_start(arguments, command);
        const auto argument = va_arg(arguments, union semun);
        va_end(arguments);
        if (command == SETVAL)
            value = uintptr_t(argument.val);
        else if (command == SETALL || command == GETALL)
            value = pointer(argument.array);
        else
            value = pointer(argument.buf);
    }
    return call(TU_SEMCTL, id, number, command, value);
}

int tunix_shm_create(size_t bytes, int flags) {
    return call(TU_SHM_CREATE, bytes, unsigned(flags));
}

int tunix_shm_add_seals(int fd, unsigned seals) {
    return call(TU_SHM_ADD_SEALS, fd, seals);
}

int tunix_shm_get_seals(int fd) {
    return call(TU_SHM_GET_SEALS, fd);
}

int tunix_service_scope(int flags) {
    return call(TU_SERVICE_SCOPE, unsigned(flags));
}

int tunix_service_listen(int scope, const char* name, int type, unsigned backlog) {
    return call(TU_SERVICE_LISTEN, scope, pointer(name), unsigned(type), backlog);
}

int tunix_service_connect(int scope, const char* name, int flags) {
    return call(TU_SERVICE_CONNECT, scope, pointer(name), unsigned(flags));
}

int tunix_service_accept(int listener, int flags) {
    return call(TU_SERVICE_ACCEPT, listener, unsigned(flags));
}

static_assert(IOV_MAX == TU_IOV_MAX && sizeof(iovec) == sizeof(tunix_iovec));

ssize_t getrandom(void* output, size_t count, unsigned flags) {
    return call(TU_GETRANDOM, reinterpret_cast<uintptr_t>(output), count, flags);
}

ssize_t readv(int fd, const struct iovec* vectors, int count) {
    const auto number = cancel_number(TU_READV);
    if (number < 0)
        return translate(cancel_result(number));
    if (count >= 0) {
        msghdr message{};
        message.msg_iov = const_cast<iovec*>(vectors);
        message.msg_iovlen = count;
        const auto direct = tunix::dispatch::socket_message(fd, &message, 0, false, nullptr, true);
        if (!direct.fallback())
            return translate(direct.value);
    }
    return translate(invoke_cancel_number(number, fd, pointer(vectors), count));
}

ssize_t writev(int fd, const struct iovec* vectors, int count) {
    const auto number = cancel_number(TU_WRITEV);
    if (number < 0)
        return translate(cancel_result(number));
    if (count >= 0) {
        msghdr message{};
        message.msg_iov = const_cast<iovec*>(vectors);
        message.msg_iovlen = count;
        const auto direct = tunix::dispatch::socket_message(fd, &message, 0, true, nullptr, true);
        if (!direct.fallback())
            return translate(direct.value);
    }
    return translate(invoke_cancel_number(number, fd, pointer(vectors), count));
}

ssize_t preadv(int fd, const struct iovec* vectors, int count, off_t offset) {
    return call_cancel(TU_PREADV, fd, pointer(vectors), count, offset);
}

ssize_t pwritev(int fd, const struct iovec* vectors, int count, off_t offset) {
    return call_cancel(TU_PWRITEV, fd, pointer(vectors), count, offset);
}

int ppoll(struct pollfd* descriptors, nfds_t count, const struct timespec* time,
          const sigset_t* mask) {
    const auto number = cancel_number(TU_PPOLL);
    // Let the kernel validate timeout values and install masks atomically.
    if (number >= 0 && count == 1 && !mask && !time) {
        const auto ready = tunix::dispatch::local_poll(descriptors, false, true);
        if (!ready.fallback())
            return translate(ready.value);
    }
    return translate(
        invoke_cancel_number(number, pointer(descriptors), count, pointer(time), pointer(mask)));
}

int pselect(int count, fd_set* reads, fd_set* writes, fd_set* exceptions,
            const struct timespec* time, const sigset_t* mask) {
    return call_cancel(TU_PSELECT, count, pointer(reads), pointer(writes), pointer(exceptions),
                       pointer(time), pointer(mask));
}

int poll(struct pollfd* descriptors, nfds_t count, int timeout) {
    const auto number = cancel_number(TU_POLL);
    if (number >= 0 && count == 1) {
        const auto ready = tunix::dispatch::local_poll(descriptors, !timeout, timeout < 0);
        if (!ready.fallback())
            return translate(ready.value);
    }
    return translate(invoke_cancel_number(number, pointer(descriptors), count, timeout));
}

int select(int count, fd_set* reads, fd_set* writes, fd_set* exceptions, struct timeval* time) {
    return call_cancel(TU_SELECT, count, pointer(reads), pointer(writes), pointer(exceptions),
                       pointer(time));
}

extern "C" long __tunix_thread_network_enter(int);

int tunix_network_context(int scope) {
    const auto result = __tunix_thread_network_enter(scope);
    if (result < 0) {
        errno = int(-result);
        return -1;
    }
    return int(result);
}

int tunix_network_management_open(unsigned rights) {
    return call(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET, 9, 0, rights);
}

int tunix_network_management(int descriptor, tunix_net_message* message) {
    return call(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET, 10, pointer(message), descriptor);
}

int tunix_network_replace_vector(int descriptor, const tunix_net_vector* request) {
    return call(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET,
                unsigned(network::socket::Control::management_vector), pointer(request),
                descriptor);
}

// Inspect the caller's selected provider on each lookup. Interface IDs from
// a previous provider incarnation must never become a process-global cache.
static int interface_record(const char* name, unsigned index, tunix_net_record* result) {
    tunix_net_message query{};
    query.version = 1;
    query.size = sizeof(query);
    query.operation = TU_NET_SNAPSHOT;
    int fd = tunix_network_management_open(TUNIX_NET_INSPECT);
    if (fd < 0)
        return -1;
    int error = ENXIO;
    do {
        if (tunix_network_management(fd, &query)) {
            error = errno;
            break;
        }
        for (unsigned i = 0;
             i < query.count && i < sizeof(query.records) / sizeof(query.records[0]); ++i) {
            const auto& record = query.records[i];
            if (record.kind != TU_NET_LINK || !memchr(record.name, 0, sizeof(record.name)))
                continue;
            if (name ? strcmp(name, record.name) != 0 : record.interface_id != index)
                continue;
            if (record.interface_id > UINT32_MAX) {
                error = EOVERFLOW;
            } else {
                *result = record;
                error = 0;
            }
            query.cursor = 0;
            break;
        }
    } while (query.cursor);
    close(fd);
    if (error)
        errno = error;
    return error ? -1 : 0;
}

unsigned int if_nametoindex(const char* name) {
    tunix_net_record link{};
    if (!name || strnlen(name, IF_NAMESIZE) == IF_NAMESIZE) {
        errno = ENXIO;
        return 0;
    }
    return interface_record(name, 0, &link) ? 0 : unsigned(link.interface_id);
}

char* if_indextoname(unsigned int index, char* name) {
    tunix_net_record link{};
    static_assert(sizeof(link.name) == IF_NAMESIZE);
    if (!name || !index) {
        errno = ENXIO;
        return nullptr;
    }
    if (interface_record(nullptr, index, &link))
        return nullptr;
    memcpy(name, link.name, IF_NAMESIZE);
    return name;
}

int tunix_resolve_start(const tunix_resolve_query* query) {
    return call(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET, 11, pointer(query), 0);
}

int tunix_network_families(void) {
    return call(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET, 12, 0, 0);
}

int socket(int domain, int type, int protocol) {
    const auto result = call(TU_SOCKET, domain, type, protocol);
    if (result >= 0)
        __tunix_service_reset(int(result));
    return result;
}

int bind(int fd, const struct sockaddr* address, socklen_t size) {
    return call(TU_BIND, fd, pointer(address), size);
}

int connect(int fd, const struct sockaddr* address, socklen_t size) {
    const auto result = call_cancel(TU_CONNECT, fd, pointer(address), size);
    if (!result)
        __tunix_service_reset(fd);
    return result;
}

int listen(int fd, int backlog) {
    return call(TU_LISTEN, fd, backlog);
}

int accept4(int fd, struct sockaddr* address, socklen_t* size, int flags) {
    const auto result =
        call_cancel(TU_ACCEPT4, fd, pointer(address), pointer(size), unsigned(flags));
    if (result >= 0)
        __tunix_service_reset(int(result));
    return result;
}

int accept(int fd, struct sockaddr* address, socklen_t* size) {
    return accept4(fd, address, size, 0);
}

int getsockname(int fd, struct sockaddr* address, socklen_t* size) {
    return call(TU_GETSOCKNAME, fd, pointer(address), pointer(size));
}

int getpeername(int fd, struct sockaddr* address, socklen_t* size) {
    return call(TU_GETPEERNAME, fd, pointer(address), pointer(size));
}

int setsockopt(int fd, int level, int option, const void* value, socklen_t size) {
    return call(TU_SETSOCKOPT, fd, level, option, pointer(value), size);
}

ssize_t sendto(int fd, const void* bytes, size_t count, int flags, const struct sockaddr* address,
               socklen_t size) {
    const auto number = cancel_number(TU_SENDTO);
    if (number < 0)
        return translate(cancel_result(number));
    iovec vector{const_cast<void*>(bytes), count};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    message.msg_name = const_cast<sockaddr*>(address);
    message.msg_namelen = size;
    const auto direct = tunix::dispatch::socket_message(fd, &message, unsigned(flags), true);
    if (!direct.fallback())
        return translate(direct.value);
    return translate(
        invoke_cancel_number(number, fd, pointer(bytes), count, flags, pointer(address), size));
}

ssize_t recvfrom(int fd, void* bytes, size_t count, int flags, struct sockaddr* address,
                 socklen_t* size) {
    const auto number = cancel_number(TU_RECVFROM);
    if (number < 0)
        return translate(cancel_result(number));
    if (!address || size) {
        iovec vector{bytes, count};
        msghdr message{};
        message.msg_iov = &vector;
        message.msg_iovlen = 1;
        message.msg_name = address;
        const auto direct = tunix::dispatch::socket_message(fd, &message, unsigned(flags), false,
                                                            address ? size : nullptr);
        if (!direct.fallback())
            return translate(direct.value);
    }
    return translate(invoke_cancel_number(number, fd, pointer(bytes), count, flags,
                                          pointer(address), pointer(size)));
}

int socketpair(int domain, int type, int protocol, int descriptors[2]) {
    const auto result = call(TU_SOCKETPAIR, domain, type, protocol, pointer(descriptors));
    // Either FD may reuse a number previously cached as an ordinary file.
    // Copyout succeeded in the kernel. A concurrent unmap cannot undo it.
    int fresh[2];
    if (!result && !tunix_copy_checked(fresh, descriptors, sizeof(fresh))) {
        __tunix_service_reset(fresh[0]);
        __tunix_service_reset(fresh[1]);
    }
    return result;
}

ssize_t send(int fd, const void* data, size_t bytes, int flags) {
    return sendto(fd, data, bytes, flags, nullptr, 0);
}

ssize_t recv(int fd, void* data, size_t bytes, int flags) {
    return recvfrom(fd, data, bytes, flags, nullptr, nullptr);
}

ssize_t sendmsg(int fd, const struct msghdr* message, int flags) {
    const auto number = cancel_number(TU_SENDMSG);
    if (number < 0)
        return translate(cancel_result(number));
    const auto direct =
        tunix::dispatch::socket_message(fd, const_cast<msghdr*>(message), unsigned(flags), true);
    if (!direct.fallback())
        return translate(direct.value);
    return translate(invoke_cancel_number(number, fd, pointer(message), unsigned(flags)));
}

ssize_t recvmsg(int fd, struct msghdr* message, int flags) {
    const auto number = cancel_number(TU_RECVMSG);
    if (number < 0)
        return translate(cancel_result(number));
    const auto direct = tunix::dispatch::socket_message(fd, message, unsigned(flags), false);
    if (!direct.fallback())
        return translate(direct.value);
    return translate(invoke_cancel_number(number, fd, pointer(message), unsigned(flags)));
}

int shutdown(int fd, int how) {
    return call(TU_SHUTDOWN, fd, how);
}

int getsockopt(int fd, int level, int option, void* value, socklen_t* length) {
    return call(TU_GETSOCKOPT, fd, level, option, pointer(value), pointer(length));
}

int close(int fd) {
    return call_cancel(TU_CLOSE, fd);
}

int close_range(unsigned first, unsigned last, int flags) {
    const auto result = call(TU_CLOSE_RANGE, first, last, unsigned(flags));
    if (!result && !(flags & CLOSE_RANGE_CLOEXEC))
        __tunix_service_reset(-1);
    return int(result);
}

int dup(int fd) {
    const auto result = call(TU_DUP, fd);
    if (result >= 0)
        __tunix_service_reset(int(result));
    return result;
}

int dup2(int fd, int newfd) {
    const auto result = call(TU_DUP2, fd, newfd);
    if (result >= 0 && fd != newfd)
        __tunix_service_reset(int(result));
    return result;
}

int tunix_fd_rights_get(int fd, uint64_t* rights) {
    return call(TU_FD_RIGHTS_GET, fd, pointer(rights));
}

int tunix_fd_rights_limit(int fd, uint64_t rights) {
    return call(TU_FD_RIGHTS_LIMIT, fd, rights);
}

int flock(int fd, int operation) {
    if (operation == TU_LOCK_SH || operation == TU_LOCK_EX)
        return call_cancel(TU_FLOCK, fd, operation);
    return call(TU_FLOCK, fd, operation);
}

int memfd_create(const char* name, unsigned flags) {
    return call(TU_MEMFD_CREATE, pointer(name), flags);
}

int fcntl(int fd, int op, ...) {
    static_assert(sizeof(struct flock) == sizeof(tunix_flock));
    static_assert(__builtin_offsetof(struct flock, l_start) ==
                  __builtin_offsetof(tunix_flock, start));
    if (op == F_GETLK || op == F_SETLK || op == F_SETLKW) {
        va_list ap;
        va_start(ap, op);
        auto* lock = va_arg(ap, struct flock*);
        va_end(ap);
        return op == F_SETLKW ? call_cancel(TU_FCNTL, fd, op, pointer(lock))
                              : call(TU_FCNTL, fd, op, pointer(lock));
    }
    unsigned arg = 0;
    if (op == F_SETFD || op == F_SETFL || op == F_SETPIPE_SZ || op == F_ADD_SEALS ||
        op == F_DUPFD || op == F_DUPFD_CLOEXEC) {
        va_list ap;
        va_start(ap, op);
        arg = unsigned(va_arg(ap, int));
        va_end(ap);
    }
    return call(TU_FCNTL, fd, op, arg);
}

int open(const char* name, int flags, ...) {
    unsigned mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, unsigned);
        va_end(args);
    }
    const auto result = call_cancel(TU_OPEN, pointer(name), unsigned(flags), mode);
    if (result >= 0)
        __tunix_service_reset(int(result));
    return result;
}

int openat(int fd, const char* name, int flags, ...) {
    unsigned mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, unsigned);
        va_end(args);
    }
    const auto result = call_cancel(TU_OPENAT, fd, pointer(name), unsigned(flags), mode);
    if (result >= 0)
        __tunix_service_reset(int(result));
    return result;
}

ssize_t pread(int fd, void* buffer, size_t size, off_t offset) {
    return call_cancel(TU_PREAD, fd, pointer(buffer), size, offset);
}

ssize_t pwrite(int fd, const void* buffer, size_t size, off_t offset) {
    return call_cancel(TU_PWRITE, fd, pointer(buffer), size, offset);
}

static int sync_mount(unsigned operation, int fd) {
    tunix_mount_request request{};
    request.version = TU_MOUNT_VERSION;
    request.bytes = sizeof(request);
    request.operation = operation;
    request.handle = fd;
    return tunix_mount_control(&request);
}

int tunix_sync(void) {
    return sync_mount(TU_MOUNT_SYNC, -1);
}

void sync(void) {
    (void)tunix_sync();
}

int syncfs(int fd) {
    return sync_mount(TU_MOUNT_SYNCFS, fd);
}

int fsync(int fd) {
    return call_cancel(TU_FSYNC, fd);
}

int fdatasync(int fd) {
    return call_cancel(TU_FDATASYNC, fd);
}

int posix_fadvise(int fd, off_t offset, off_t length, int advice) {
    return -int(tunix_syscall6(TU_FADVISE, fd, offset, length, advice, 0, 0));
}

int fallocate(int fd, int mode, off_t offset, off_t length) {
    return call(TU_FALLOCATE, fd, offset, length, unsigned(mode));
}

int posix_fallocate(int fd, off_t offset, off_t length) {
    return -int(tunix_syscall6(TU_FALLOCATE, fd, offset, length, 0, 0, 0));
}

static_assert(sizeof(signalfd_siginfo) == 128 && offsetof(signalfd_siginfo, ssi_ptr) == 48);
static_assert(sizeof(itimerspec) == sizeof(tunix_itimerspec));

int signalfd(int fd, const sigset_t* mask, int flags) {
    return call(TU_SIGNALFD4, fd, pointer(mask), sizeof(*mask), unsigned(flags));
}

int timerfd_create(int clock, int flags) {
    return call(TU_TIMERFD_CREATE, clock, unsigned(flags));
}

int timerfd_settime(int fd, int flags, const itimerspec* value, itimerspec* previous) {
    return call(TU_TIMERFD_SETTIME, fd, unsigned(flags), pointer(value), pointer(previous));
}

int timerfd_gettime(int fd, itimerspec* value) {
    return call(TU_TIMERFD_GETTIME, fd, pointer(value));
}

int eventfd(unsigned int initial, int flags) {
    return call(TU_EVENTFD2, initial, unsigned(flags));
}

int eventfd_read(int fd, eventfd_t* value) {
    return read(fd, value, sizeof(*value)) == sizeof(*value) ? 0 : -1;
}

int eventfd_write(int fd, eventfd_t value) {
    return write(fd, &value, sizeof(value)) == sizeof(value) ? 0 : -1;
}

static_assert(sizeof(inotify_event) == sizeof(tunix_inotify_event));

int inotify_init(void) {
    return call(TU_INOTIFY_INIT);
}

int inotify_init1(int flags) {
    return call(TU_INOTIFY_INIT1, unsigned(flags));
}

int inotify_add_watch(int fd, const char* name, uint32_t mask) {
    return call(TU_INOTIFY_ADD_WATCH, fd, pointer(name), mask);
}

int tunix_inotify_add_watch_at(int fd, int dirfd, const char* name, uint32_t mask) {
    return call(TU_INOTIFY_ADD_WATCH_AT, fd, dirfd, pointer(name), mask);
}

int inotify_rm_watch(int fd, int wd) {
    return call(TU_INOTIFY_RM_WATCH, fd, wd);
}

int mkfifoat(int fd, const char* name, mode_t mode) {
    return call(TU_MKFIFOAT, fd, pointer(name), mode);
}

int mkfifo(const char* name, mode_t mode) {
    return mkfifoat(AT_FDCWD, name, mode);
}

int mkdirat(int fd, const char* name, mode_t mode) {
    return call(TU_MKDIRAT, fd, pointer(name), mode);
}

int mkdir(const char* name, mode_t mode) {
    return mkdirat(AT_FDCWD, name, mode);
}

int unlinkat(int fd, const char* name, int flags) {
    return call(TU_UNLINKAT, fd, pointer(name), unsigned(flags));
}

int unlink(const char* name) {
    return unlinkat(AT_FDCWD, name, 0);
}

int rmdir(const char* name) {
    return unlinkat(AT_FDCWD, name, AT_REMOVEDIR);
}

int renameat(int fd, const char* name, int other, const char* target) {
    return call(TU_RENAMEAT, fd, pointer(name), other, pointer(target));
}

int rename(const char* name, const char* target) {
    return renameat(AT_FDCWD, name, AT_FDCWD, target);
}

int linkat(int fd, const char* name, int other, const char* target, int flags) {
    return call(TU_LINKAT, fd, pointer(name), other, pointer(target), unsigned(flags));
}

int link(const char* name, const char* target) {
    return linkat(AT_FDCWD, name, AT_FDCWD, target, 0);
}

int symlinkat(const char* target, int fd, const char* name) {
    return call(TU_SYMLINKAT, pointer(target), fd, pointer(name));
}

int symlink(const char* target, const char* name) {
    return symlinkat(target, AT_FDCWD, name);
}

ssize_t readlinkat(int fd, const char* name, char* buffer, size_t size) {
    return call(TU_READLINKAT, fd, pointer(name), pointer(buffer), size);
}

ssize_t readlink(const char* name, char* buffer, size_t size) {
    return readlinkat(AT_FDCWD, name, buffer, size);
}

int fchmod(int fd, mode_t mode) {
    return call(TU_FCHMOD, fd, mode);
}

int fchmodat(int fd, const char* name, mode_t mode, int flags) {
    return call(TU_FCHMODAT, fd, pointer(name), mode, unsigned(flags));
}

int chmod(const char* name, mode_t mode) {
    return fchmodat(AT_FDCWD, name, mode, 0);
}

int fchown(int fd, uid_t uid, gid_t gid) {
    return call(TU_FCHOWN, fd, uid, gid);
}

int fchownat(int fd, const char* name, uid_t uid, gid_t gid, int flags) {
    return call(TU_FCHOWNAT, fd, pointer(name), uid, gid, unsigned(flags));
}

int chown(const char* name, uid_t uid, gid_t gid) {
    return fchownat(AT_FDCWD, name, uid, gid, 0);
}

int lchown(const char* name, uid_t uid, gid_t gid) {
    return fchownat(AT_FDCWD, name, uid, gid, AT_SYMLINK_NOFOLLOW);
}

int futimens(int fd, const timespec times[2]) {
    return call(TU_UTIMENSAT, fd, 0, pointer(times), 0);
}

int utimensat(int fd, const char* name, const timespec times[2], int flags) {
    return call(TU_UTIMENSAT, fd, pointer(name), pointer(times), unsigned(flags));
}

int creat(const char* name, mode_t mode) {
    return open(name, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int truncate(const char* name, off_t size) {
    return call(TU_TRUNCATE, pointer(name), size);
}

int remove(const char* name) {
    if (!unlink(name))
        return 0;
    return errno == EISDIR ? rmdir(name) : -1;
}

int stat(const char* name, struct stat* result) {
    static_assert(sizeof(struct stat) == sizeof(tunix_stat));
    return call(TU_STAT, pointer(name), pointer(result));
}

int fstat(int fd, struct stat* result) {
    return call(TU_FSTAT, fd, pointer(result));
}

int fstatat(int fd, const char* name, struct stat* result, int flags) {
    return call(TU_FSTATAT, fd, pointer(name), pointer(result), unsigned(flags));
}

off_t lseek(int fd, off_t offset, int origin) {
    return call(TU_LSEEK, fd, offset, origin);
}

char* getcwd(char* buffer, size_t bytes) {
    if (buffer) {
        if (!bytes) {
            errno = EINVAL;
            return nullptr;
        }
        return call(TU_GETCWD, pointer(buffer), bytes) < 0 ? nullptr : buffer;
    }
    size_t capacity = bytes ? bytes : 128;
    for (;;) {
        auto* result = static_cast<char*>(malloc(capacity));
        if (!result) {
            return nullptr;
        }
        if (call(TU_GETCWD, pointer(result), capacity) >= 0) {
            return result;
        }
        const int error = errno;
        free(result);
        if (error != ERANGE || bytes || capacity > SIZE_MAX / 2) {
            errno = error;
            return nullptr;
        }
        capacity *= 2;
    }
}

int chdir(const char* name) {
    return call(TU_CHDIR, pointer(name));
}

int fchdir(int fd) {
    return call(TU_FCHDIR, fd);
}

int ioctl(int fd, unsigned long command, ...) {
    va_list ap;
    va_start(ap, command);
    const uintptr_t argument =
        (command == TU_TCFLSH || command == TU_TIOCSCTTY || command == TU_PTY_GRANT ||
         command == TU_PTY_OPEN_PEER || command == TU_INOTIFY_IOC_SETNEXTWD)
            ? uintptr_t(va_arg(ap, int))
            : pointer(va_arg(ap, void*));
    va_end(ap);
    const auto result = call(TU_IOCTL, fd, command, argument);
    if (!result && (command == TU_TIOCSCTTY || command == TU_TIOCSPGRP || command == TU_TCGETS))
        __tunix_service_reset(-1);
    return result;
}

pid_t tcgetpgrp(int fd) {
    pid_t result;
    return call(TU_IOCTL, fd, TU_TIOCGPGRP, pointer(&result)) < 0 ? -1 : result;
}

pid_t tcgetsid(int fd) {
    pid_t result;
    return call(TU_IOCTL, fd, TU_TIOCGSID, pointer(&result)) < 0 ? -1 : result;
}

int tcsetpgrp(int fd, pid_t group) {
    const auto result = call(TU_IOCTL, fd, TU_TIOCSPGRP, pointer(&group));
    if (!result)
        __tunix_service_reset(-1);
    return result;
}

int tcgetattr(int fd, struct termios* result) {
    static_assert(sizeof(struct termios) == sizeof(tunix_termios));
    return call(TU_IOCTL, fd, TU_TCGETS, pointer(result));
}

int tcsetattr(int fd, int action, const struct termios* value) {
    if (action < TCSANOW || action > TCSAFLUSH) {
        errno = EINVAL;
        return -1;
    }
    return call(TU_IOCTL, fd, TU_TCSETS + unsigned(action), pointer(value));
}

int tcflush(int fd, int queue) {
    return call(TU_IOCTL, fd, TU_TCFLSH, queue);
}

int tcsendbreak(int fd, int duration) {
    if (duration < 0) {
        errno = EINVAL;
        return -1;
    }
    // The console and pseudoterminals have no asynchronous serial line.
    // Validate the descriptor through its ordinary terminal attribute path.
    struct termios attributes;
    return tcgetattr(fd, &attributes);
}

int tcdrain(int fd) {
    return call(TU_IOCTL, fd, TU_TCDRAIN, 0);
}

int tcflow(int fd, int action) {
    if (unsigned(action) > 3) {
        errno = EINVAL;
        return -1;
    }
    return call(TU_IOCTL, fd, TU_TCXONC, action);
}

int access(const char* path, int mode) {
    return call(TU_ACCESS, pointer(path), mode);
}

int faccessat(int fd, const char* path, int mode, int flags) {
    return call(TU_FACCESSAT, fd, pointer(path), mode, flags);
}

int isatty(int fd) {
    struct termios value;
    return tcgetattr(fd, &value) == 0;
}

int nanosleep(const timespec* p, timespec* r) {
    return call_cancel(TU_NANOSLEEP, pointer(p), pointer(r));
}

int getpriority(int which, id_t who) {
    const auto result = call(TU_FAIR_PRIORITY, TU_PRIO_GET, uintptr_t(which), who);
    return result < 0 ? -1 : 20 - int(result);
}

int setpriority(int which, id_t who, int priority) {
    return int(call(TU_FAIR_PRIORITY, TU_PRIO_SET, uintptr_t(which), who, uintptr_t(priority)));
}

int nice(int increment) {
    const auto result =
        call(TU_FAIR_PRIORITY, TU_PRIO_ADJUST, TU_PRIO_PROCESS, 0, uintptr_t(increment));
    return result < 0 ? -1 : 20 - int(result);
}

int tunix_sched_set_latency(tunix_latency_hint hint, int process_default) {
    tunix_thread_schedule request{};
    request.parameters.policy = hint;
    const auto op = TU_SCHED_SET_LATENCY | (process_default ? TU_SCHED_PROCESS : 0);
    return int(call(TU_THREAD_SCHEDULE, op, pointer(&request)));
}

int tunix_sched_get_latency(int process_default) {
    tunix_thread_schedule request{};
    const auto op = TU_SCHED_GET_LATENCY | (process_default ? TU_SCHED_PROCESS : 0);
    return call(TU_THREAD_SCHEDULE, op, pointer(&request)) < 0 ? -1 : request.parameters.policy;
}

extern "C" int sched_get_priority_min(int policy) {
    return int(call(TU_THREAD_SCHEDULE, TU_SCHED_MIN, uintptr_t(policy)));
}

extern "C" int sched_get_priority_max(int policy) {
    return int(call(TU_THREAD_SCHEDULE, TU_SCHED_MAX, uintptr_t(policy)));
}

namespace {
long schedule_process(pid_t pid, unsigned operation, tunix_thread_schedule& request) {
    request.target.pid = pid;
    return call(TU_THREAD_SCHEDULE, TU_SCHED_PROCESS | operation, pointer(&request));
}
}

extern "C" int sched_getscheduler(pid_t pid) {
    tunix_thread_schedule request{};
    return schedule_process(pid, TU_SCHED_GET, request) ? -1 : request.parameters.policy;
}

extern "C" int sched_getparam(pid_t pid, sched_param* parameters) {
    if (!parameters) {
        errno = EINVAL;
        return -1;
    }
    tunix_thread_schedule request{};
    if (schedule_process(pid, TU_SCHED_GET, request))
        return -1;
    parameters->sched_priority = request.parameters.priority;
    return 0;
}

extern "C" int sched_setscheduler(pid_t pid, int policy, const sched_param* parameters) {
    if (!parameters) {
        errno = EINVAL;
        return -1;
    }
    tunix_thread_schedule request{{}, {policy, parameters->sched_priority}};
    return int(schedule_process(pid, TU_SCHED_SET, request));
}

extern "C" int sched_setparam(pid_t pid, const sched_param* parameters) {
    if (!parameters) {
        errno = EINVAL;
        return -1;
    }
    tunix_thread_schedule request{{}, {0, parameters->sched_priority}};
    return int(schedule_process(pid, TU_SCHED_SET_PRIORITY, request));
}

extern "C" int sched_rr_get_interval(pid_t pid, timespec* interval) {
    if (!interval) {
        errno = EFAULT;
        return -1;
    }
    tunix_thread_schedule request{};
    const auto nanoseconds = schedule_process(pid, TU_SCHED_INTERVAL, request);
    if (nanoseconds < 0)
        return -1;
    *interval = {nanoseconds / 1000000000, nanoseconds % 1000000000};
    return 0;
}

int sched_yield() {
    return call(TU_YIELD);
}

pid_t setsid() {
    return call(TU_SETSID);
}

pid_t getsid(pid_t pid) {
    return call(TU_GETSID, pid);
}

pid_t getpgrp() {
    return call(TU_GETPGRP);
}

pid_t getpgid(pid_t pid) {
    return call(TU_GETPGID, pid);
}

int setpgid(pid_t pid, pid_t group) {
    return call(TU_SETPGID, pid, group);
}

int killpg(pid_t group, int sig) {
    if (group < 0) {
        errno = EINVAL;
        return -1;
    }
    return kill(-group, sig);
}

int kill(pid_t pid, int sig) {
    return call(TU_KILL, pid, sig);
}

int sigqueue(pid_t pid, int sig, const union sigval value) {
    uintptr_t payload;
    static_assert(sizeof(payload) == sizeof(value));
    memcpy(&payload, &value, sizeof(payload));
    return call(TU_SIGQUEUE, pid, sig, payload);
}

int tgkill(pid_t pid, pid_t tid, int sig) {
    return call(TU_TGKILL, pid, tid, sig);
}

int sigaction(int sig, const struct sigaction* a, struct sigaction* previous) {
    tunix_sigaction raw{}, old{};
    if (a) {
        const auto handler = (a->sa_flags & SA_SIGINFO)
                                 ? reinterpret_cast<uintptr_t>(a->sa_sigaction)
                                 : reinterpret_cast<uintptr_t>(a->sa_handler);
        const unsigned flags =
            unsigned(a->sa_flags) | (a->sa_flags & SA_SIGINFO ? TU_SA_INFO_V2 : 0);
        raw = {handler, flags, reinterpret_cast<uintptr_t>(__signal_restorer), a->sa_mask};
    }
    const auto result =
        call(TU_SIGACTION, sig, a ? pointer(&raw) : 0, previous ? pointer(&old) : 0, 8);
    if (!result && previous) {
        if (old.flags & SA_SIGINFO)
            previous->sa_sigaction =
                reinterpret_cast<void (*)(int, siginfo_t*, void*)>(old.handler);
        else
            previous->sa_handler = reinterpret_cast<void (*)(int)>(old.handler);
        previous->sa_mask = old.mask;
        previous->sa_flags = int(old.flags & ~uint64_t(TU_SA_INFO_V2));
    }
    return result;
}

int sigprocmask(int how, const sigset_t* a, sigset_t* old) {
    return call(TU_SIGPROCMASK, how, pointer(a), pointer(old), 8);
}

int pthread_sigmask(int how, const sigset_t* mask, sigset_t* previous) {
    const auto result =
        tunix_syscall6(TU_SIGPROCMASK, how, pointer(mask), pointer(previous), 8, 0, 0);
    return result < 0 ? int(-result) : 0;
}

int sigpending(sigset_t* mask) {
    return call(TU_SIGPENDING, pointer(mask), 8);
}

int sigtimedwait(const sigset_t* mask, siginfo_t* info, const timespec* timeout) {
    return call_cancel(TU_SIGTIMEDWAIT, pointer(mask), pointer(info), pointer(timeout),
                       sizeof(siginfo_t));
}

int sigwaitinfo(const sigset_t* mask, siginfo_t* info) {
    return sigtimedwait(mask, info, nullptr);
}

int sigaltstack(const stack_t* replacement, stack_t* previous) {
    return call(TU_SIGALTSTACK, pointer(replacement), pointer(previous));
}

int sigwait(const sigset_t* mask, int* signo) {
    long result;
    do {
        result = invoke_cancel_number(cancel_number(TU_SIGTIMEDWAIT), pointer(mask));
    } while (result == -TU_EINTR);
    if (result < 0)
        return int(-result);
    *signo = int(result);
    return 0;
}

int sigsuspend(const sigset_t* mask) {
    return call_cancel(TU_SIGSUSPEND, pointer(mask), 8);
}

int pause() {
    return call_cancel(TU_PAUSE);
}

int raise(int signo) {
    return tgkill(getpid(), gettid(), signo);
}

void (*signal(int signo, void (*handler)(int)))(int) {
    struct sigaction replacement{}, previous{};

    replacement.sa_handler = handler;
    replacement.sa_flags = SA_RESTART;
    return sigaction(signo, &replacement, &previous) ? SIG_ERR : previous.sa_handler;
}

int sigemptyset(sigset_t* s) {
    *s = 0;
    return 0;
}

int sigfillset(sigset_t* s) {
    *s = UINT64_MAX;
    return 0;
}

int sigaddset(sigset_t* s, int sig) {
    if (sig < 1 || sig > SIGRTMAX) {
        errno = EINVAL;
        return -1;
    }
    *s |= 1ull << (sig - 1);
    return 0;
}

int sigdelset(sigset_t* s, int sig) {
    if (sig < 1 || sig > SIGRTMAX) {
        errno = EINVAL;
        return -1;
    }
    *s &= ~(1ull << (sig - 1));
    return 0;
}

int sigismember(const sigset_t* s, int sig) {
    if (sig < 1 || sig > SIGRTMAX) {
        errno = EINVAL;
        return -1;
    }
    return (*s >> (sig - 1)) & 1;
}

void* mmap(void* a, size_t n, int prot, int flags, int fd, off_t offset) {
    return reinterpret_cast<void*>(
        call(TU_MMAP, pointer(a), n, prot, flags, uintptr_t(int64_t(fd)), offset));
}

int tunix_jit_available() {
    return tunix_syscall6(TU_JIT, TU_JIT_QUERY, 0, 0, 0, 0, 0) == 1;
}

void* tunix_jit_allocate(size_t bytes) {
    return reinterpret_cast<void*>(call(TU_JIT, TU_JIT_ALLOCATE, 0, bytes));
}

void* tunix_jit_reserve(size_t bytes) {
    return reinterpret_cast<void*>(call(TU_JIT, TU_JIT_RESERVE, 0, bytes));
}

int tunix_jit_commit(void* address, size_t bytes) {
    return call(TU_JIT, TU_JIT_COMMIT, pointer(address), bytes);
}

int tunix_jit_publish(void* address, size_t bytes) {
    return call(TU_JIT, TU_JIT_PUBLISH, pointer(address), bytes);
}

int tunix_jit_discard(void* address, size_t bytes) {
    return call(TU_JIT, TU_JIT_DISCARD, pointer(address), bytes);
}

int tunix_jit_disable() {
    return call(TU_JIT, TU_JIT_DISABLE);
}

int msync(void* a, size_t n, int flags) {
    return call(TU_MSYNC, pointer(a), n, flags);
}

int munmap(void* a, size_t n) {
    return call(TU_MUNMAP, pointer(a), n);
}

int mprotect(void* a, size_t n, int prot) {
    return call(TU_MPROTECT, pointer(a), n, prot);
}

void* mremap(void* address, size_t old_size, size_t new_size, int flags, ...) {
    uintptr_t destination = 0;
    if (flags & TU_MREMAP_FIXED) {
        va_list args;
        va_start(args, flags);
        destination = pointer(va_arg(args, void*));
        va_end(args);
    }
    return reinterpret_cast<void*>(
        call(TU_MREMAP, pointer(address), old_size, new_size, flags, destination));
}

int mincore(void* address, size_t length, unsigned char* vector) {
    return call(TU_MINCORE, pointer(address), length, pointer(vector));
}

int madvise(void* address, size_t length, int advice) {
    return call(TU_MADVISE, pointer(address), length, advice);
}

int posix_madvise(void* address, size_t length, int advice) {
    return -int(tunix_syscall6(TU_POSIX_MADVISE, pointer(address), length, advice, 0, 0, 0));
}

int mlock(const void* address, size_t bytes) {
    return call(TU_MEMORY_LOCK, TU_MLOCK, pointer(address), bytes);
}

int munlock(const void* address, size_t bytes) {
    return call(TU_MEMORY_LOCK, TU_MUNLOCK, pointer(address), bytes);
}

int mlockall(int flags) {
    return call(TU_MEMORY_LOCK, TU_MLOCKALL, unsigned(flags));
}

int munlockall() {
    return call(TU_MEMORY_LOCK, TU_MUNLOCKALL);
}

int clone(int (*fn)(void*), void* stack, int flags, void* arg, pid_t* ptid, void* tls,
          pid_t* ctid) {
    const auto result = __clone_raw(fn, stack, flags, arg, ptid, tls, ctid);
    if (result < 0) {
        errno = int(-result);
        return -1;
    }
    return int(result);
}

extern "C" int tunix_wait_events(struct tunix_event_wait* request) {
    return call(TU_EVENT_WAIT, pointer(request));
}

extern "C" int tunix_wait_events_many(struct tunix_event_wait_many* request) {
    return call(TU_EVENT_WAIT, pointer(request));
}

extern "C" int tunix_wait_events_vector(struct tunix_event_wait_vector* request) {
    return call(TU_EVENT_WAIT, pointer(request));
}

extern "C" int tunix_event_set_create(unsigned flags) {
    return call(TU_EVENT_SET_CREATE, flags);
}

extern "C" int tunix_event_set_control(int set, unsigned operation, int fd,
                                       const tunix_ready_event* event) {
    return call(TU_EVENT_SET_CONTROL, set, operation, fd, pointer(event));
}

extern "C" int tunix_event_set_wait(int set, tunix_ready_event* events, int maxevents, int timeout,
                                    const uint64_t* mask) {
    return call_cancel(TU_EVENT_SET_WAIT, set, pointer(events), maxevents, timeout, pointer(mask));
}

extern "C" int tunix_event_set_wait_until(int set, tunix_ready_event* events, int maxevents,
                                          uint64_t deadline, const uint64_t* mask) {
    return call_cancel(TU_EVENT_SET_WAIT, set, pointer(events), maxevents, deadline, pointer(mask),
                       TU_TIMER_ABSTIME);
}

int futex(uint32_t* a, int op, uint32_t value, const timespec* timeout) {
    return call(TU_FUTEX, pointer(a), op, value, pointer(timeout));
}

long irq_bind(unsigned cap, unsigned source) {
    return call(TU_IRQ_BIND, cap, source);
}

int irq_wait(uint64_t h, tunix_irq_event* e) {
    return call(TU_IRQ_WAIT, h, pointer(e));
}

int irq_ack(uint64_t h, uint64_t seq) {
    return call(TU_IRQ_ACK, h, seq);
}

int irq_unbind(uint64_t h) {
    return call(TU_IRQ_UNBIND, h);
}

int device_write8(unsigned cap, unsigned port, unsigned value) {
    return call(TU_DEVICE_WRITE8, cap, port, value);
}

int device_read8(unsigned cap, unsigned port) {
    return call(TU_DEVICE_READ8, cap, port);
}
}

extern "C" int shadow_stack_status(uint64_t* status) {
    return int(call(TU_ARCH_PRCTL, TU_ARCH_SHSTK_STATUS, pointer(status)));
}

extern "C" int tunix_usage_query(struct tunix_usage* value) {
    return call(TU_USAGE_QUERY, pointer(value));
}

int clock_settime(clockid_t clock, const timespec* value) {
    return call(TU_CLOCK_SETTIME, clock, pointer(value));
}

int clock_nanosleep(clockid_t clock, int flags, const timespec* value, timespec* remainder) {
    return -int(invoke_cancel_number(cancel_number(TU_CLOCK_NANOSLEEP), clock, flags,
                                     pointer(value), pointer(remainder)));
}

int clock_getres(clockid_t clock, timespec* value) {
    return call(TU_CLOCK_GETRES, clock, pointer(value));
}

int timer_create(clockid_t clock, struct sigevent* event, timer_t* result) {
    tunix_sigevent native{};
    if (event) {
        native.notify = event->sigev_notify;
        if (native.notify == SIGEV_THREAD) {
            if (const auto error = __tunix_callback_register(*event, false, native.value))
                return translate(-error);
        } else {
            native.signo = event->sigev_signo;
            memcpy(&native.value, &event->sigev_value, sizeof(native.value));
        }
    }
    const auto status = call(TU_POSIX_TIMER, TU_TIMER_CREATE, clock, 0,
                             event ? pointer(&native) : 0, pointer(result));
    if (status && native.notify == SIGEV_THREAD)
        __tunix_callback_forget(native.value);
    return status;
}

int timer_delete(timer_t timer) {
    return call(TU_POSIX_TIMER, TU_TIMER_DELETE, timer);
}

int timer_gettime(timer_t timer, struct itimerspec* value) {
    return call(TU_POSIX_TIMER, TU_TIMER_GET, timer, 0, 0, pointer(value));
}

int timer_settime(timer_t timer, int flags, const struct itimerspec* next,
                  struct itimerspec* previous) {
    return call(TU_POSIX_TIMER, TU_TIMER_SET, timer, flags, pointer(next), pointer(previous));
}

int timer_getoverrun(timer_t timer) {
    return call(TU_POSIX_TIMER, TU_TIMER_OVERRUN, timer);
}

extern "C" int __tunix_fast_clock(clockid_t, timespec*) __attribute__((weak));

int clock_gettime(clockid_t clock, timespec* value) {
    // ld-tunix.so can use the syscall before libc/auxv startup is available.
    if (__tunix_fast_clock) {
        const auto result = __tunix_fast_clock(clock, value);
        if (result > 0)
            return 0;
        if (result < 0) {
            errno = -result;
            return -1;
        }
    }
    return call(TU_CLOCK_GETTIME, clock, pointer(value));
}

int tunix_wait_capabilities(uint64_t* value) {
    return call(TU_ARCH_PRCTL, TU_ARCH_WAIT_CAPS, pointer(value));
}

extern "C" int getrlimit(int resource, struct rlimit* value) {
    return call(TU_GETRLIMIT, resource, uintptr_t(value));
}

extern "C" int setrlimit(int resource, const struct rlimit* value) {
    return call(TU_SETRLIMIT, resource, uintptr_t(value));
}

extern "C" int tunix_get_task_usage(struct tunix_task_usage* value) {
    return call(TU_TASK_USAGE, sizeof(*value), uintptr_t(value));
}

extern "C" int tunix_service_role() {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_SELF));
}

extern "C" int tunix_service_start(uint32_t role) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_START, role));
}

extern "C" int tunix_rebind_display_terminal(int scope) {
    return int(
        call(TU_SERVICE_CONTROL, TU_SERVICE_REBIND_DISPLAY_TERMINAL, TU_ROLE_TERMINAL, 0, scope));
}

extern "C" int tunix_delegate_display(int scope, int32_t child) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_DELEGATE_DISPLAY, child, 0, scope));
}

extern "C" int tunix_seat_control(unsigned operation, int32_t child) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_SEAT_CONTROL, child, 0, operation));
}

extern "C" int tunix_capture_grant(int socket, const tunix_capture_source* source) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_CAPTURE, socket, uintptr_t(source), 0));
}

extern "C" int tunix_capture_deliver(int grant, const tunix_capture_source* source) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_CAPTURE, grant, uintptr_t(source), 1));
}

extern "C" int tunix_seat_guard_control(unsigned operation, tunix_seat_guard* state) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_SEAT_GUARD, operation, uintptr_t(state)));
}

extern "C" int tunix_offer_seat(tunix_seat_offer* ticket) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_SEAT_OFFER, 0, uintptr_t(ticket)));
}

extern "C" int tunix_redeem_seat(int socket, const tunix_seat_offer* ticket) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_SEAT_REDEEM, socket, uintptr_t(ticket)));
}

extern "C" int tunix_release_seat(int socket, const tunix_seat_offer* ticket) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_SEAT_RELEASE, socket, uintptr_t(ticket)));
}

extern "C" int tunix_park_display_terminal(void) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_PARK_DISPLAY_TERMINAL));
}

extern "C" int tunix_start_display_candidates(const int32_t* scopes, uint32_t count) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_START_DISPLAY_CANDIDATES, TU_ROLE_DISPLAY_POLICY,
                    count, uintptr_t(scopes)));
}

extern "C" int tunix_start_display_policy(int gpu_scope) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_START_DISPLAY_POLICY, TU_ROLE_DISPLAY_POLICY, 0,
                    gpu_scope));
}

extern "C" int tunix_start_display_terminal(int scope) {
    return int(
        call(TU_SERVICE_CONTROL, TU_SERVICE_START_DISPLAY_TERMINAL, TU_ROLE_TERMINAL, 0, scope));
}

extern "C" int tunix_service_device_count(uint32_t role) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_DEVICE_COUNT, role, 0, 0));
}

extern "C" int tunix_service_start_device_at(uint32_t role, unsigned index,
                                             tunix_service_launch* result) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_START_DEVICE_AT, role, pointer(result), index));
}

extern "C" int tunix_service_start_device(uint32_t role, struct tunix_service_launch* result) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_START_DEVICE, role, pointer(result)));
}

extern "C" int tunix_service_restart_device(uint32_t role, int scope,
                                            struct tunix_service_launch* result) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_RESTART_DEVICE, role, pointer(result), scope));
}

extern "C" int tunix_service_query(int scope, struct tunix_service_endpoint* result) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_QUERY, scope, pointer(result)));
}

extern "C" int tunix_render_queue_kick(uint64_t identity) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_BINDING, TU_BINDING_KICK, identity,
                    TU_INTERFACE_RENDER_QUEUE));
}

extern "C" long tunix_service_binding_control(unsigned operation, tunix_service_binding* message) {
    return call(TU_SERVICE_CONTROL, TU_SERVICE_BINDING, operation, pointer(message));
}

extern "C" long tunix_terminal_service(unsigned operation, tunix_terminal_message* message) {
    return call(TU_SERVICE_CONTROL, TU_SERVICE_TERMINAL, operation, pointer(message));
}

extern "C" long tunix_input_service(unsigned operation, void* message) {
    return call(TU_SERVICE_CONTROL, TU_SERVICE_INPUT, operation, pointer(message));
}

extern "C" int tunix_power(uint32_t operation) {
    return call(TU_POWER_CONTROL, operation);
}

extern "C" int tunix_process_query(struct tunix_process_query* query) {
    return call(TU_PROCESS_QUERY, (long)query);
}

extern "C" int tunix_workload_sample(struct tunix_workload_sample* query) {
    return call(TU_WORKLOAD, TU_WORKLOAD_SAMPLE, pointer(query));
}

extern "C" int tunix_workload_enter_app() {
    return call(TU_WORKLOAD, TU_WORKLOAD_ENTER_APP, 0);
}

extern "C" int tunix_workload_enter_limited(const tunix_workload_limits* limits) {
    return call(TU_WORKLOAD, TU_WORKLOAD_ENTER_LIMITED, pointer(limits));
}

extern "C" int tunix_workload_resources(struct tunix_workload_resources* query) {
    return call(TU_WORKLOAD, TU_WORKLOAD_RESOURCES, pointer(query));
}

extern "C" int tunix_worker_spawn_limited(const tunix_worker* worker,
                                          const tunix_workload_limits* limits) {
    tunix_limited_worker launch{worker, limits};
    return call(TU_CONFINEMENT, TU_CONFINEMENT_SPAWN_LIMITED, pointer(&launch));
}

extern "C" int tunix_system_query(struct tunix_system_info* info) {
    return call(TU_SYSTEM_QUERY, (long)info);
}

extern "C" int tunix_process_query_v2(struct tunix_process_query_v2* query) {
    return call(TU_PROCESS_QUERY, reinterpret_cast<long>(query));
}

extern "C" int tunix_process_query_v3(struct tunix_process_query_v3* query) {
    return call(TU_PROCESS_QUERY, reinterpret_cast<long>(query));
}

extern "C" int tunix_process_query_v4(struct tunix_process_query_v4* query) {
    return call(TU_PROCESS_QUERY, reinterpret_cast<long>(query));
}

extern "C" int tunix_system_query_v2(struct tunix_system_info_v2* query) {
    return call(TU_SYSTEM_QUERY, reinterpret_cast<long>(query));
}

extern "C" int tunix_system_query_v3(struct tunix_system_info_v3* query) {
    return call(TU_SYSTEM_QUERY, reinterpret_cast<long>(query));
}

extern "C" int tunix_system_query_v4(struct tunix_system_info_v4* query) {
    return call(TU_SYSTEM_QUERY, reinterpret_cast<long>(query));
}

extern "C" int tunix_log_open(unsigned flags) {
    return call(TU_LOG_OPEN, flags);
}

extern "C" int tunix_hardware_query(struct tunix_hardware_query* query) {
    return call(TU_HARDWARE_QUERY, reinterpret_cast<long>(query));
}

extern "C" long __tunix_thread_namespace_enter(int);

extern "C" int tunix_namespace_open(unsigned rights) {
    return int(call(TU_NAMESPACE, TU_NS_OPEN, uintptr_t(-1), rights));
}

extern "C" int tunix_namespace_clone(int source, unsigned flags) {
    return int(call(TU_NAMESPACE, TU_NS_CLONE, uintptr_t(intptr_t(source)), flags));
}

extern "C" int tunix_namespace_enter(int descriptor) {
    const auto result = __tunix_thread_namespace_enter(descriptor);
    if (result < 0) {
        errno = int(-result);
        return -1;
    }
    return int(result);
}

extern "C" int tunix_namespace_query(int descriptor, struct tunix_namespace_info* info) {
    return int(call(TU_NAMESPACE, TU_NS_QUERY, uintptr_t(intptr_t(descriptor)), 0, pointer(info)));
}

extern "C" int tunix_namespace_narrow(int descriptor, unsigned rights) {
    return int(call(TU_NAMESPACE, TU_NS_NARROW, uintptr_t(intptr_t(descriptor)), rights));
}

extern "C" int setns(int descriptor, int type) {
    if (type && type != TU_CLONE_NEWNS) {
        errno = EINVAL;
        return -1;
    }
    return tunix_namespace_enter(descriptor);
}

extern "C" int unshare(int flags) {
    if (flags != TU_CLONE_NEWNS) {
        errno = EINVAL;
        return -1;
    }
    const int descriptor = tunix_namespace_clone(-1, 0);
    if (descriptor < 0)
        return -1;
    const int result = tunix_namespace_enter(descriptor), error = errno;
    close(descriptor);
    errno = error;
    return result;
}

extern "C" int tunix_service_start_provider(uint32_t role, struct tunix_service_launch* output) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_START_PROVIDER, role, pointer(output)));
}

extern "C" int tunix_service_restart_provider(uint32_t role, int scope,
                                              struct tunix_service_launch* output) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_RESTART_PROVIDER, role, pointer(output), scope));
}

extern "C" int tunix_namespace_compat(int scope) {
    return int(call(TU_NAMESPACE, TU_NS_COMPAT, scope));
}

extern "C" int tunix_compat_control(unsigned operation, void* request) {
    return int(call(TU_COMPATIBILITY, operation, pointer(request)));
}

extern "C" int tunix_stream_open(int scope, unsigned flags) {
    const auto result = call(TU_SERVICE_CONTROL, TU_SERVICE_STREAM, TU_STREAM_OPEN, flags, scope);
    if (result >= 0)
        __tunix_service_reset(int(result));
    return int(result);
}

extern "C" long tunix_stream_service(unsigned operation, struct tunix_stream_message* message) {
    return call(TU_SERVICE_CONTROL, TU_SERVICE_STREAM, operation, pointer(message));
}

extern "C" int tunix_service_delegate_nic(struct tunix_network_delegate* request) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_DELEGATE_NIC, 0, pointer(request)));
}

extern "C" int tunix_nic_queue_control(unsigned operation, struct tunix_nic_queue* request) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_NIC_QUEUE, operation, pointer(request)));
}

int tunix_service_start_network(const struct tunix_network_launch* input,
                                struct tunix_service_launch* output) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_START_NETWORK, TU_ROLE_NETWORK, pointer(output),
                    pointer(input)));
}

int tunix_service_start_network_vector(const struct tunix_network_launch_vector* input,
                                       struct tunix_service_launch* output) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_START_NETWORK, TU_ROLE_NETWORK, pointer(output),
                    pointer(input)));
}

extern "C" int tunix_sysctl(tunix_sysctl_request* request) {
    return call(TU_SYSCTL, pointer(request));
}

extern "C" int uname(struct utsname* out) {
    return call(TU_UNAME, uintptr_t(out));
}

extern "C" int statvfs(const char* path, struct statvfs* out) {
    return call(TU_STATFS, uintptr_t(path), uintptr_t(out));
}

extern "C" int fstatvfs(int fd, struct statvfs* out) {
    return call(TU_FSTATFS, fd, uintptr_t(out));
}

extern "C" int getitimer(int which, struct itimerval* value) {
    return call(TU_GETITIMER, which, pointer(value));
}

extern "C" int setitimer(int which, const struct itimerval* value, struct itimerval* previous) {
    return call(TU_SETITIMER, which, pointer(value), pointer(previous));
}

extern "C" unsigned alarm(unsigned seconds) {
    return unsigned(call(TU_ALARM, seconds));
}

extern "C" int tunix_service_start_storage(const tunix_storage_launch* request,
                                           tunix_service_launch* output) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_START_STORAGE, TU_ROLE_STORAGE, pointer(output),
                    pointer(request)));
}

extern "C" int tunix_storage_control(const tunix_storage_request* request) {
    return int(call(TU_STORAGE_CONTROL, pointer(request)));
}

extern "C" int tunix_mount_control(const tunix_mount_request* request) {
    return int(call(TU_MOUNT_CONTROL, pointer(request)));
}

extern "C" int tunix_login_control(unsigned operation, tunix_login_identity* identity) {
    return call(TU_LOGIN_CONTROL, operation, pointer(identity));
}

extern "C" int tunix_login_inspect(tunix_login_query* query) {
    return call(TU_LOGIN_CONTROL, TU_LOGIN_INSPECT, pointer(query));
}

extern "C" int tunix_display_mapping(tunix_display_surface* request) {
    return int(call(TU_SERVICE_CONTROL, TU_SERVICE_DISPLAY_ATTACH, 0, pointer(request)));
}

extern "C" long tunix_userfs(unsigned op, int fd, uintptr_t argument, uint64_t size) {
    return call(TU_USERFS, op, uintptr_t(intptr_t(fd)), argument, size);
}

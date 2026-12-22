// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "scheduling_internal.hpp"
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>
#include <sys/wait.h>
#include "wait_internal.hpp"
#include "thread_internal.hpp"

extern "C" int __tunix_environment_path(char*, size_t);

namespace {
tunix::sync::Lock system_lock;
unsigned system_users;
struct sigaction system_int, system_quit;
constexpr short supported = POSIX_SPAWN_RESETIDS | POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF |
                            POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSCHEDPARAM |
                            POSIX_SPAWN_SETSCHEDULER;

struct SavedErrno {
    int value = errno;

    ~SavedErrno() {
        errno = value;
    }
};

bool valid_fd(int fd) {
    return fd >= 0;
}

constexpr unsigned inline_actions = 32;

enum Action { close_fd = 1, duplicate_fd, open_path, change_directory, change_directory_fd };

template <class List> auto* items(List* list) {
    return list->count <= inline_actions ? list->actions : list->overflow.items;
}

int add(posix_spawn_file_actions_t* actions, int kind, int fd, int target, const char* path,
        int flags, mode_t mode) {
    SavedErrno saved;
    if (!actions)
        return EINVAL;
    if ((kind != change_directory && !valid_fd(fd)) || (kind == duplicate_fd && !valid_fd(target)))
        return EBADF;
    if (actions->count >= UINT_MAX / 2)
        return ENOMEM;
    char* copy = nullptr;
    if (kind == open_path || kind == change_directory) {
        if (!path)
            return EINVAL;
        if (strnlen(path, PATH_MAX) == PATH_MAX)
            return ENAMETOOLONG;
        copy = strdup(path);
        if (!copy)
            return ENOMEM;
    }
    auto* entries = items(actions);
    const auto capacity =
        actions->count <= inline_actions ? inline_actions : actions->overflow.capacity;
    if (actions->count == capacity) {
        void* heap = actions->count == inline_actions ? nullptr : entries;
        auto* grown = static_cast<tunix_spawn_action*>(
            realloc(heap, 2 * size_t(capacity) * sizeof(*entries)));
        if (!grown) {
            free(copy);
            return ENOMEM;
        }
        if (actions->count == inline_actions)
            memcpy(grown, entries, capacity * sizeof(*entries));
        actions->overflow = {grown, 2 * capacity};
        entries = grown;
    }
    entries[actions->count++] = {kind, fd, target, flags, mode, copy};
    return 0;
}

// Keep the failure channel outside every action's source and destination set.
// This also handles actions which refer to descriptors that were initially shut.
bool mentioned(const posix_spawn_file_actions_t* actions, int fd) {
    if (actions)
        for (unsigned i = 0; i < actions->count; ++i) {
            const auto& a = items(actions)[i];
            if ((a.kind != change_directory && a.fd == fd) ||
                (a.kind == duplicate_fd && a.target == fd))
                return true;
        }
    return false;
}

int private_fd(int fd, const posix_spawn_file_actions_t* actions) {
    const auto limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0)
        return -1;
    for (int minimum = 3; minimum < limit;) {
        const int next = fcntl(fd, F_DUPFD_CLOEXEC, minimum);
        if (next < 0)
            return -1;
        if (!mentioned(actions, next))
            return next;
        close(next);
        if (next == INT_MAX)
            break;
        minimum = next + 1;
    }
    errno = EMFILE;
    return -1;
}

int spawn(bool search, pid_t* output, const char* file, const posix_spawn_file_actions_t* actions,
          const posix_spawnattr_t* attributes, char* const argv[], char* const envp[]) {
    SavedErrno saved;
    tunix::thread::DeferCancellation defer;
    if (!file || !argv || !envp)
        return EINVAL;
    const posix_spawnattr_t attr = attributes ? *attributes : posix_spawnattr_t{};
    if (attr.flags & ~supported)
        return ENOTSUP;
    if ((attr.flags & POSIX_SPAWN_SETSCHEDULER) &&
        !tunix::scheduling::valid_parameters(attr.sched_policy, attr.sched_priority))
        return EINVAL;
    if (!*file)
        return ENOENT;
    if (strnlen(file, PATH_MAX) == PATH_MAX)
        return ENAMETOOLONG;
    // Snapshot PATH before fork. The child performs only syscall-backed actions;
    // no allocator, environment or stdio lock is acquired before exec.
    char path[PATH_MAX];
    if (search) {
        if (const auto error = __tunix_environment_path(path, sizeof(path)))
            return error;
    }
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC))
        return errno;
    const int report = private_fd(pipefd[1], actions);
    close(pipefd[1]);
    if (report < 0) {
        const int error = errno;
        close(pipefd[0]);
        return error;
    }
    sigset_t all, previous;
    sigfillset(&all);
    if (sigprocmask(SIG_SETMASK, &all, &previous)) {
        const int error = errno;
        close(report);
        close(pipefd[0]);
        return error;
    }
    const auto child = fork();
    const int fork_error = errno;
    if (child == 0) {
        close(pipefd[0]);
        int error = 0;
        if (attr.flags & (POSIX_SPAWN_SETSCHEDULER | POSIX_SPAWN_SETSCHEDPARAM)) {
            const bool set_policy = attr.flags & POSIX_SPAWN_SETSCHEDULER;
            tunix_thread_schedule request{
                {}, {set_policy ? attr.sched_policy : 0, attr.sched_priority}};
            const auto operation =
                TU_SCHED_PROCESS | (set_policy ? TU_SCHED_SET : TU_SCHED_SET_PRIORITY);
            const auto result =
                tunix_syscall6(TU_THREAD_SCHEDULE, operation, uintptr_t(&request), 0, 0, 0, 0);
            error = int(-result);
        }
        if (!error && (attr.flags & POSIX_SPAWN_RESETIDS) &&
            (setegid(getgid()) || seteuid(getuid())))
            error = errno;
        if (!error && (attr.flags & POSIX_SPAWN_SETPGROUP) && setpgid(0, attr.pgroup))
            error = errno;
        if (!error && (attr.flags & POSIX_SPAWN_SETSIGDEF)) {
            struct sigaction disposition{};
            disposition.sa_handler = SIG_DFL;
            for (int sig = 1; sig < NSIG; ++sig)
                if (attr.defaults & (uint64_t(1) << (sig - 1))) {
                    if (sig == SIGKILL || sig == SIGSTOP)
                        continue;
                    if (sigaction(sig, &disposition, nullptr)) {
                        error = errno;
                        break;
                    }
                }
        }
        if (actions)
            for (unsigned i = 0; !error && i < actions->count; ++i) {
                const auto& a = items(actions)[i];
                if (a.kind == close_fd) {
                    if (close(a.fd) && errno != EBADF)
                        error = errno;
                } else if (a.kind == duplicate_fd) {
                    if (a.fd == a.target) {
                        const int flags = fcntl(a.fd, F_GETFD);
                        if (flags < 0 || fcntl(a.fd, F_SETFD, flags & ~FD_CLOEXEC))
                            error = errno;
                    } else if (dup2(a.fd, a.target) < 0)
                        error = errno;
                } else if (a.kind == open_path) {
                    close(a.fd);
                    const int fd = open(a.path, a.flags, a.mode);
                    if (fd < 0)
                        error = errno;
                    else if (fd != a.fd) {
                        if (dup2(fd, a.fd) < 0)
                            error = errno;
                        close(fd);
                    }
                } else if (a.kind == change_directory || a.kind == change_directory_fd) {
                    if (a.kind == change_directory ? chdir(a.path) : fchdir(a.fd))
                        error = errno;
                } else
                    error = EINVAL;
            }
        // Caught handlers must not run in the post-fork child during the final
        // mask/exec window. Ignored dispositions survive unless explicitly reset.
        for (int sig = 1; !error && sig < NSIG; ++sig) {
            if (sig == SIGKILL || sig == SIGSTOP)
                continue;
            struct sigaction disposition{};
            if (sigaction(sig, nullptr, &disposition))
                continue; // Unsupported signals.
            if (disposition.sa_handler != SIG_IGN && disposition.sa_handler != SIG_DFL) {
                disposition = {};
                disposition.sa_handler = SIG_DFL;
                if (sigaction(sig, &disposition, nullptr))
                    error = errno;
            }
        }
        const auto mask = (attr.flags & POSIX_SPAWN_SETSIGMASK) ? attr.mask : previous;
        if (!error && sigprocmask(SIG_SETMASK, &mask, nullptr))
            error = errno;
        if (!error && (!search || strchr(file, '/'))) {
            execve(file, argv, envp);
            error = errno;
        } else if (!error) {
            const char* cursor = path;
            bool denied = false;
            for (;;) {
                const char* end = strchr(cursor, ':');
                const auto prefix = end ? size_t(end - cursor) : strlen(cursor);
                const auto length = strlen(file);
                if (prefix + length + 2 > PATH_MAX) {
                    error = ENAMETOOLONG;
                    break;
                }
                char candidate[PATH_MAX];
                memcpy(candidate, cursor, prefix);
                size_t used = prefix;
                if (prefix)
                    candidate[used++] = '/';
                memcpy(candidate + used, file, length + 1);
                execve(candidate, argv, envp);
                error = errno;
                if (error == EACCES)
                    denied = true;
                else if (error != ENOENT && error != ENOTDIR)
                    break;
                if (!end) {
                    error = denied ? int(EACCES) : int(ENOENT);
                    break;
                }
                cursor = end + 1;
            }
        }
        // One PIPE_BUF-sized write, retrying EINTR, followed by no libc cleanup.
        while (write(report, &error, sizeof(error)) < 0 && errno == EINTR) {
        }
        _exit(127);
    }
    sigprocmask(SIG_SETMASK, &previous, nullptr);
    close(report);
    if (child < 0) {
        close(pipefd[0]);
        return fork_error;
    }
    int error = 0;
    size_t received = 0;
    while (received < sizeof(error)) {
        const auto n =
            read(pipefd[0], reinterpret_cast<char*>(&error) + received, sizeof(error) - received);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            error = errno;
            break;
        }
        if (!n)
            break;
        received += size_t(n);
    }
    close(pipefd[0]);
    if (received && received != sizeof(error))
        error = EIO;
    if (error) {
        while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
        }
        return error;
    }
    if (output)
        *output = child;
    return 0;
}
}

extern "C" {
void __tunix_system_prefork() {
    system_lock.lock();
}

void __tunix_system_postfork(long result) {
    if (!result) {
        // Inherit the actual dispositions, but no vanished callers' leases.
        system_users = 0;
        __atomic_store_n(&system_lock.state, 0, __ATOMIC_RELEASE);
    } else
        system_lock.unlock();
}

struct SystemWait {
    sigset_t previous;
    pid_t child;
};

static void finish_system(void* argument) {
    const auto& wait = *static_cast<const SystemWait*>(argument);
    if (wait.child > 0) {
        kill(wait.child, SIGKILL);
        while (waitpid(wait.child, nullptr, 0) < 0 && errno == EINTR) {
        }
    }
    system_lock.lock();
    if (!--system_users) {
        sigaction(SIGINT, &system_int, nullptr);
        sigaction(SIGQUIT, &system_quit, nullptr);
    }
    system_lock.unlock();
    pthread_sigmask(SIG_SETMASK, &wait.previous, nullptr);
}

int system(const char* command) {
    pthread_testcancel();
    if (!command)
        return !access("/bin/sh", X_OK);
    sigset_t block = 0, previous = 0, defaults = 0;
    sigaddset(&block, SIGCHLD);
    int error = pthread_sigmask(SIG_BLOCK, &block, &previous);
    if (error) {
        errno = error;
        return -1;
    }
    // Only the process-wide ignore/restoration lease is shared. Independent
    // shells and waits run concurrently, with no lock held over spawn or wait.
    system_lock.lock();
    if (!system_users) {
        struct sigaction ignore{};
        ignore.sa_handler = SIG_IGN;
        if (sigaction(SIGINT, &ignore, &system_int))
            error = errno;
        else if (sigaction(SIGQUIT, &ignore, &system_quit)) {
            error = errno;
            sigaction(SIGINT, &system_int, nullptr);
        }
    }
    if (!error) {
        ++system_users;
        if (system_int.sa_handler != SIG_IGN)
            sigaddset(&defaults, SIGINT);
        if (system_quit.sa_handler != SIG_IGN)
            sigaddset(&defaults, SIGQUIT);
    }
    system_lock.unlock();
    if (error) {
        pthread_sigmask(SIG_SETMASK, &previous, nullptr);
        errno = error;
        return -1;
    }
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setsigmask(&attributes, &previous);
    posix_spawnattr_setsigdefault(&attributes, &defaults);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    char shell[] = "sh", option[] = "-c";
    char* arguments[] = {shell, option, const_cast<char*>(command), nullptr};
    pid_t child;
    extern char** environ;
    error = posix_spawn(&child, "/bin/sh", nullptr, &attributes, arguments, environ);
    posix_spawnattr_destroy(&attributes);
    int status = -1;
    SystemWait wait{previous, error ? 0 : child};
    pthread_cleanup_push(finish_system, &wait);
    if (!error) {
        pid_t result;
        do
            result = waitpid(child, &status, 0);
        while (result < 0 && errno == EINTR);
        if (result < 0) {
            error = errno;
            status = -1;
        }
        wait.child = 0;
    } else if (error == ENOENT || error == ENOEXEC || error == EACCES)
        status = 127 << 8;
    pthread_cleanup_pop(1);
    if (error)
        errno = error;
    return status;
}

int posix_spawn(pid_t* p, const char* f, const posix_spawn_file_actions_t* a,
                const posix_spawnattr_t* t, char* const v[], char* const e[]) {
    return spawn(false, p, f, a, t, v, e);
}

int posix_spawnp(pid_t* p, const char* f, const posix_spawn_file_actions_t* a,
                 const posix_spawnattr_t* t, char* const v[], char* const e[]) {
    return spawn(true, p, f, a, t, v, e);
}

int posix_spawnattr_init(posix_spawnattr_t* a) {
    if (!a)
        return EINVAL;
    *a = {};
    return 0;
}

int posix_spawnattr_destroy(posix_spawnattr_t* a) {
    return posix_spawnattr_init(a);
}

int posix_spawnattr_setflags(posix_spawnattr_t* a, short f) {
    if (!a)
        return EINVAL;
    if (f & ~supported)
        return ENOTSUP;
    a->flags = f;
    return 0;
}

int posix_spawnattr_getflags(const posix_spawnattr_t* a, short* f) {
    if (!a || !f)
        return EINVAL;
    *f = a->flags;
    return 0;
}

int posix_spawnattr_setschedpolicy(posix_spawnattr_t* a, int policy) {
    if (!a || !tunix::scheduling::valid_policy(policy))
        return EINVAL;
    a->sched_policy = uint8_t(policy);
    return 0;
}

int posix_spawnattr_getschedpolicy(const posix_spawnattr_t* a, int* policy) {
    if (!a || !policy)
        return EINVAL;
    *policy = a->sched_policy;
    return 0;
}

int posix_spawnattr_setschedparam(posix_spawnattr_t* a, const sched_param* param) {
    // SETSCHEDPARAM alone changes priority within the parent's policy.
    if (!a || !param || param->sched_priority < 0 || param->sched_priority > TU_SCHED_RT_MAX)
        return EINVAL;
    a->sched_priority = uint8_t(param->sched_priority);
    return 0;
}

int posix_spawnattr_getschedparam(const posix_spawnattr_t* a, sched_param* param) {
    if (!a || !param)
        return EINVAL;
    param->sched_priority = a->sched_priority;
    return 0;
}

int posix_spawnattr_setpgroup(posix_spawnattr_t* a, pid_t p) {
    if (!a || p < 0)
        return EINVAL;
    a->pgroup = p;
    return 0;
}

int posix_spawnattr_getpgroup(const posix_spawnattr_t* a, pid_t* p) {
    if (!a || !p)
        return EINVAL;
    *p = a->pgroup;
    return 0;
}

int posix_spawnattr_setsigmask(posix_spawnattr_t* a, const sigset_t* s) {
    if (!a || !s)
        return EINVAL;
    a->mask = *s;
    return 0;
}

int posix_spawnattr_getsigmask(const posix_spawnattr_t* a, sigset_t* s) {
    if (!a || !s)
        return EINVAL;
    *s = a->mask;
    return 0;
}

int posix_spawnattr_setsigdefault(posix_spawnattr_t* a, const sigset_t* s) {
    if (!a || !s)
        return EINVAL;
    a->defaults = *s;
    return 0;
}

int posix_spawnattr_getsigdefault(const posix_spawnattr_t* a, sigset_t* s) {
    if (!a || !s)
        return EINVAL;
    *s = a->defaults;
    return 0;
}

int posix_spawn_file_actions_init(posix_spawn_file_actions_t* a) {
    if (!a)
        return EINVAL;
    *a = {};
    return 0;
}

int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t* a) {
    SavedErrno saved;
    if (!a)
        return EINVAL;
    for (unsigned i = 0; i < a->count; ++i)
        free(items(a)[i].path);
    if (a->count > inline_actions)
        free(a->overflow.items);
    *a = {};
    return 0;
}

int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t* a, int fd) {
    return add(a, close_fd, fd, 0, nullptr, 0, 0);
}

int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t* a, int fd, int target) {
    return add(a, duplicate_fd, fd, target, nullptr, 0, 0);
}

int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t* a, int fd, const char* path,
                                     int flags, mode_t mode) {
    return add(a, open_path, fd, 0, path, flags, mode);
}

int posix_spawn_file_actions_addchdir(posix_spawn_file_actions_t* actions, const char* path) {
    return add(actions, change_directory, -1, 0, path, 0, 0);
}

int posix_spawn_file_actions_addfchdir(posix_spawn_file_actions_t* actions, int fd) {
    return add(actions, change_directory_fd, fd, 0, nullptr, 0, 0);
}

int posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t* actions, const char* path) {
    return posix_spawn_file_actions_addchdir(actions, path);
}

int posix_spawn_file_actions_addfchdir_np(posix_spawn_file_actions_t* actions, int fd) {
    return posix_spawn_file_actions_addfchdir(actions, fd);
}
}

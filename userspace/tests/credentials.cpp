// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pthread.h>
#include <stdio.h>
#include <poll.h>
#include <stdlib.h>
#include <unistd.h>
#include <tunix/capability.h>
#include <tunix/confinement.h>
#include <tunix/workload.h>
#include <tunix/jit.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <tunix/credential_limits.h>
#if TUNIX_SELF_TESTS
#include "worker.hpp"

namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        write(2, "credentials: FAILED ", 20);
        write(2, message, strlen(message));
        write(2, "\n", 1);
        _exit(90);
    }
}

void collect(pid_t child, int expected = 0) {
    int status = 0;
    if (child <= 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != expected) {
        fprintf(stderr, "credentials: child %d status=%x expected=%d\n", child, status, expected);
        check(false, "child completion");
    }
}

struct tunix_workload_resources budget_snapshot(int pid) {
    struct tunix_workload_resources row{};
    row.version = TUNIX_WORKLOAD_VERSION;
    row.size = sizeof(row);
    row.pid = pid;
    check(!tunix_workload_resources(&row), "subtree budget snapshot");
    return row;
}

void budget_job(tunix_worker request) {
    // Vary which level is restrictive. In either case the supervisor sees
    // the child's usage in its aggregate, with no second charge for aliases.
    char program[] = "child", mode[] = "--budget-worker";
    char* argv[]{program, mode, nullptr};
    request.argv = argv;
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        const auto supervisor = fork();
        check(supervisor >= 0, "budget supervisor fork");
        if (supervisor) {
            collect(supervisor);
            continue;
        }
        // A one-byte IPC limit must also reject queued socket payloads.
        // Signal progress using counters that require no payload allocations.
        const int ready = eventfd(0, EFD_CLOEXEC);
        const int resume = eventfd(0, EFD_CLOEXEC);
        check(ready >= 0 && resume >= 0, "create budgeted job control");
        tunix_worker_fd controls[]{
            {2, 2, TU_RIGHT_WRITE}, {ready, 130, TU_RIGHT_WRITE}, {resume, 131, TU_RIGHT_READ}};
        request.descriptors = controls;
        request.descriptor_count = 3;
        tunix_workload_limits app{};
        app.version = TUNIX_WORKLOAD_VERSION;
        app.size = sizeof(app);
        app.memory_max = scenario == 3 ? 1 : 64 * 1024 * 1024;
        app.tasks_max = scenario == 2 ? 1 : 8;
        app.ipc_max = scenario == 0 ? 1 : 1024 * 1024;
        app.io_weight = 67;
        app.cpu_period_us = 20000;
        app.cpu_quota_us = scenario == 0 ? 4000 : 19000;
        check(!tunix_workload_enter_limited(&app), "controller admission");
        auto job = app;
        job.cpu_period_us = 10000;
        job.cpu_quota_us = scenario == 0 ? 9000 : 2000;
        job.memory_max = 32 * 1024 * 1024;
        job.tasks_max = 4;
        job.ipc_max = scenario == 0 ? 1024 * 1024 : 1;
        job.io_weight = 100;
        check(tunix_worker_spawn_limited(&request, &job) < 0 && errno == EINVAL,
              "job cannot multiply block queue share");
        job.io_weight = 0;
        const auto pid = tunix_worker_spawn_limited(&request, &job);
        if (scenario >= 2) {
            check(pid < 0, "parent limits apply at worker admission");
            const auto outer = budget_snapshot(0);
            check((scenario == 2 ? outer.tasks_denied : outer.memory_denied) && outer.tasks == 1,
                  "failed worker reservation rollback");
            _exit(0);
        }
        check(pid > 0, "launch job");
        pollfd watcher{ready, POLLIN, 0};
        eventfd_t value;
        if (poll(&watcher, 1, 3000) != 1) {
            int status = 0;
            const auto ended = waitpid(pid, &status, WNOHANG);
            fprintf(stderr, "credentials: job %u wait=%d status=%x\n", scenario, ended, status);
            check(false, "budgeted worker ready");
        }
        check(!eventfd_read(ready, &value) && value == 1, "budgeted worker handshake");
        const auto inner = budget_snapshot(pid);
        const auto outer = budget_snapshot(0);
        check(inner.identity != outer.identity && inner.limits.io_weight == app.io_weight &&
                  inner.limits.memory_max == job.memory_max && inner.memory >= 2 * 1024 * 1024 &&
                  outer.memory >= inner.memory && outer.tasks == inner.tasks + 1,
              "job and application aggregates");
        check(inner.cpu_ns >= 12000000 && inner.throttles && outer.cpu_ns >= inner.cpu_ns &&
                  outer.throttles >= inner.throttles &&
                  (scenario == 0 ? outer.ipc_denied : inner.ipc_denied) && !inner.ipc,
              "nested bandwidth and rollback");
        check(!eventfd_write(resume, 1), "job release");
        collect(pid);
        check(budget_snapshot(0).tasks == 1, "job retirement");
        _exit(0);
    }
}

void directory_worker(tunix_worker request, int directory) {
    char program[] = "child", option[] = "--root-worker";
    char* arguments[]{program, option, nullptr};
    request.argv = arguments;
    request.flags = TU_WORKER_ROOT_FD;
    request.mounts = directory;
    check(tunix_worker_spawn(&request) < 0 && errno == EINVAL, "directory root requires paths");
    request.allowed = TU_ALLOW_PATHS;
    request.mounts = TU_NS_CURRENT;
    check(tunix_worker_spawn(&request) < 0 && errno == EINVAL, "root flag requires a directory FD");
    request.mounts = open("/dev/null", O_RDONLY);
    check(request.mounts >= 0 && tunix_worker_spawn(&request) < 0 && errno == ENOTDIR,
          "refuse non-directory root");
    close(request.mounts);
    request.mounts = dup(directory);
    check(request.mounts >= 0 && !tunix_fd_rights_limit(request.mounts, TU_RIGHT_LOOKUP) &&
              tunix_worker_spawn(&request) < 0 && errno == EPERM,
          "never amplify a directory grant");
    close(request.mounts);
    constexpr auto exec = TU_RIGHT_EXEC | TU_RIGHT_TRANSFER;
    tunix_worker_fd grants[]{
        {directory, 7, TU_RIGHT_READ | TU_RIGHT_LOOKUP | TU_RIGHT_CHDIR},
        {request.executable, 8, exec},
        {request.interpreter, 9, exec},
        {request.libraries[0].source, 10,
         TU_RIGHT_READ | TU_RIGHT_STAT | TU_RIGHT_MAP_READ | TU_RIGHT_TRANSFER}};
    request.allowed |= TU_ALLOW_EXEC | TU_ALLOW_CHILDREN | TU_ALLOW_SIGNAL_CHILDREN;
    request.descriptors = grants;
    request.descriptor_count = sizeof(grants) / sizeof(grants[0]);
    request.mounts = directory;
    collect(tunix_worker_spawn(&request));
}

void isolated_spawn() {
    using namespace worker_test;
    const int image = open("/bin/child", O_EXEC | O_CLOEXEC);
    const int ld = open("/lib/ld-tunix.so", O_EXEC | O_CLOEXEC);
    const int lib = open("/lib/libtest.so", O_TUNIX_IMAGE_SOURCE | O_RDONLY | O_CLOEXEC);
    check(image >= 0 && ld >= 0 && lib >= 0, "open executable, interpreter and library");
    const int ns = tunix_namespace_open(TU_NS_COPY | TU_NS_JOIN);
    const int limited = tunix_namespace_narrow(ns, TU_NS_COPY);
    check(ns >= 0 && limited >= 0, "namespace handles");
    int pair[2];
    check(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), "private worker channel");
    const auto directory = open("/dev", O_DIRECTORY | O_RDONLY);
    check(directory >= 0, "worker directory");
    tunix_worker_fd grants[]{{2, 2, TU_RIGHT_WRITE},
                             {pair[1], 130, channel},
                             {directory, 7, TU_RIGHT_READ | TU_RIGHT_LOOKUP | TU_RIGHT_STAT}};
    tunix_worker_library sources[]{{"/lib/libtest.so", lib, 0}, {"/lib/libtest.so", lib, 0}};
    char program[] = "child", option[] = "--isolated-worker";
    char* argv[]{program, option, nullptr};
    tunix_worker request{TU_CONFINEMENT_VERSION,
                         sizeof(tunix_worker),
                         worker_test::access,
                         image,
                         ld,
                         ns,
                         0,
                         argv,
                         nullptr,
                         grants,
                         3,
                         sources,
                         2,
                         "worker.local"};
    check(tunix_worker_spawn(&request) < 0 && errno == EEXIST, "reject conflicting source grants");
    request.library_count = 1;
    request.mounts = limited;
    check(tunix_worker_spawn(&request) < 0 && errno == EPERM, "require namespace join and copy");
    request.mounts = ns;
    request.hostname = "invalid label";
    check(tunix_worker_spawn(&request) < 0 && errno == EINVAL, "reject ambiguous worker name");
    request.hostname = "worker.local";
    grants[1].target = 2;
    check(tunix_worker_spawn(&request) < 0 && errno == EEXIST, "rollback duplicate slot");
    grants[1].target = 130;
    grants[1].rights = UINT64_MAX;
    check(tunix_worker_spawn(&request) < 0 && errno == EPERM, "reject rights expansion");
    grants[1].rights = channel;
    directory_worker(request, directory);
    budget_job(request);
    const int semaphore = semget(key, 1, IPC_CREAT | IPC_EXCL | 0600);
    check(semaphore >= 0, "parent IPC fixture");
    tunix_workload_limits policy{};
    policy.version = TUNIX_WORKLOAD_VERSION;
    policy.size = sizeof(policy);
    policy.memory_max = 1;
    check(tunix_worker_spawn_limited(&request, &policy) < 0, "launch memory refusal");
    policy.memory_max = 32 * 1024 * 1024;
    const auto first = tunix_worker_spawn_limited(&request, &policy);
    if (first < 0)
        fprintf(stderr, "worker spawn error %d\n", errno);
    check(first > 0, "atomic launch");
    request.mounts = TU_NS_CURRENT;
    const auto second = tunix_worker_spawn(&request);
    check(second > 0, "independent launch");
    char hostname[65];
    check(!gethostname(hostname, sizeof(hostname)) && !strcmp(hostname, "tunix"),
          "supervisor hostname remains unchanged");
    close(pair[1]);
    close(image);
    close(ld);
    close(lib);
    close(directory);
    close(ns);
    close(limited);
    collect(first);
    collect(second);
    uint64_t ids[2];
    check(read(pair[0], ids, sizeof(ids)) == sizeof(ids) && ids[0] && ids[1] && ids[0] != ids[1] &&
              !read(pair[0], ids, sizeof(ids)),
          "disjoint IPC and EOF");
    close(pair[0]);
    check(shm_open(worker_test::name, O_RDONLY, 0) < 0 && errno == ENOENT &&
              semget(key, 1, 0) == semaphore && !semctl(semaphore, 0, IPC_RMID),
          "private names and keys leave parent intact");
    int status;
    check(waitpid(-1, &status, WNOHANG) < 0 && errno == ECHILD, "no child on failed launches");
    puts("userspace: isolated launch, descriptor ceilings and IPC domains passed");
}

void* check_thread_ceiling(void*) {
    tunix_confinement state{};
    check(!tunix_confinement_get(&state) && state.active && state.allowed == TU_ALLOW_CHILDREN,
          "thread shares ceiling");
    check(tunix_confine(0) < 0 && errno == EBUSY, "sibling prevents live policy replacement");
    return nullptr;
}

void confinement_tests() {
    const pid_t child = fork();
    check(child >= 0, "application ceiling fork");
    if (!child) {
        isolated_spawn();
        const int directory = open("/dev", O_DIRECTORY | O_RDONLY);
        // A fork of init retains its restricted code policy. Exercise JIT
        // publication in a fresh, ordinary dynamic image below.
        void* page =
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        check(page != MAP_FAILED && directory >= 0, "policy fixtures");
        check(tunix_confine(UINT64_MAX) < 0 && errno == EINVAL, "reject unknown permissions");
        check(!tunix_confine(TU_ALLOW_ALL) && prctl(PR_GET_NO_NEW_PRIVS) == 1 &&
                  !tunix_jit_available(),
              "no new privileges even with all client bits");
        check(setuid(1) == -1 && errno == EPERM, "root cannot change credentials");
        check(!tunix_confine(TU_ALLOW_CHILDREN | TU_ALLOW_PATHS), "read-only ambient lookup");
        const int readable = open("/dev/null", O_RDONLY);
        const int derived = open("/dev", O_DIRECTORY | O_RDONLY);
        check(readable >= 0 && derived >= 0 && open("/dev/null", O_WRONLY) == -1 &&
                  errno == EPERM && open("/tmp/ceiling", O_RDONLY | O_CREAT, 0600) == -1 &&
                  errno == EPERM && unlink("/tmp/ceiling") == -1 && errno == EPERM,
              "ambient opens and mutations checked before lookup");
        check(openat(derived, "null", O_WRONLY) == -1 && errno == EPERM &&
                  fchmod(readable, 0600) == -1 && errno == EPERM &&
                  openat(directory, "../dev/null", O_WRONLY) == -1 && errno == EPERM &&
                  !close(readable) && !close(derived),
              "derived descriptors cannot restore write or metadata rights");
        const int retained = openat(directory, "null", O_WRONLY);
        check(retained >= 0 && !close(retained), "explicit grant retains write rights");
        check(!tunix_confine(TU_ALLOW_CHILDREN), "retain only children");
        check(tunix_confine(TU_ALLOW_ALL) == -1 && errno == EPERM, "monotone policy");
        check(mprotect(page, 4096, PROT_READ | PROT_EXEC) == -1 && errno == EACCES,
              "regular mapping cannot substitute for a draft");
        check(open("/dev/null", O_RDONLY) == -1 && errno == EPERM &&
                  openat(directory, "../bin/child", O_RDONLY) == -1 && errno == EPERM,
              "no ambient lookup");
        const int delegated = openat(directory, "null", O_WRONLY);
        check(delegated >= 0 && write(delegated, "x", 1) == 1 && !close(delegated),
              "explicit directory lookup");
        check(socket(AF_INET, SOCK_STREAM, 0) < 0 && errno == EPERM &&
                  shm_open("/confined-test", O_RDWR | O_CREAT, 0600) < 0 && errno == EPERM,
              "no network or ambient IPC");
        check(kill(getppid(), 0) == -1 && errno == EPERM && !kill(getpid(), 0),
              "cannot signal parent");
        rlimit limit{32, 32};
        check(!setrlimit(RLIMIT_NOFILE, &limit), "reduce descriptor budget");
        limit.rlim_max++;
        check(setrlimit(RLIMIT_NOFILE, &limit) < 0 && errno == EPERM, "cannot raise hard limit");
        pthread_t t;
        check(!pthread_create(&t, nullptr, check_thread_ceiling, nullptr) &&
                  !pthread_join(t, nullptr),
              "thread works with ceiling");
        const auto nested = fork();
        check(nested >= 0, "retained children permission");
        if (!nested) {
            tunix_confinement state{};
            check(!tunix_confinement_get(&state) && state.active &&
                      state.allowed == TU_ALLOW_CHILDREN && !state.capability,
                  "child inherits independent ceiling");
            check(!tunix_confine(0) && fork() == -1 && errno == EPERM,
                  "child drops remaining permission");
            check(execve("/bin/child", nullptr, nullptr) < 0 && errno == EPERM,
                  "exec denied independently");
            _exit(0);
        }
        check(kill(nested, 0) == -1 && errno == EPERM, "child creation does not imply control");
        collect(nested);
        _exit(0);
    }
    collect(child);
    puts("userspace: ceiling inheritance and descriptor-relative lookup passed");
    auto jit = fork();
    check(jit >= 0, "JIT ceiling fork");
    if (!jit) {
        char image[] = "/bin/child", option[] = "--jit-ceiling";
        char* args[]{image, option, nullptr};
        execve(image, args, nullptr);
        _exit(91);
    }
    collect(jit);
    const auto wrapper = fork();
    check(wrapper >= 0, "command-line ceiling fork");
    if (!wrapper) {
        const int source = open("/dev", O_DIRECTORY | O_RDONLY);
        check(source >= 0 && dup2(source, 55) == 55, "unwanted inherited directory");
        char tool[] = "/bin/confine", network[] = "--no-network", separator[] = "--";
        char paths[] = "--read-only-paths", image[] = "/bin/child", option[] = "--confine";
        char signals[] = "--no-child-signals", info[] = "--no-domain-info";
        char* args[]{tool, network,   signals, separator, tool,   paths,
                     info, separator, image,   option,    nullptr};
        execve(tool, args, nullptr);
        _exit(92);
    }
    collect(wrapper);
    tunix_confinement state{};
    check(!tunix_confinement_get(&state) && !state.active && state.allowed == TU_ALLOW_ALL,
          "ceiling local to child");
}

void* change_identity(void*) {
    check(!seteuid(1001), "thread changes process credentials");
    return nullptr;
}

void* read_identity(void*) {
    check(getuid() == 1000 && geteuid() == 1000 && getgid() == 2000 && getegid() == 2000,
          "thread observes process credentials");
    return nullptr;
}
}

extern "C" void credential_tests() {
    check(!getuid() && !geteuid() && !getgid() && !getegid(), "bootstrap root identity");
    confinement_tests();
    auto child = fork();
    check(child >= 0, "credential fork");
    if (!child) {
        gid_t groups[2] = {10, 11}, copied[2];
        check(!setgroups(2, groups) && getgroups(0, nullptr) == 2 && getgroups(2, copied) == 2 &&
                  copied[0] == 10 && copied[1] == 11,
              "supplementary groups");
        check(getgroups(1, copied) == -1 && errno == EINVAL, "small group array");
        check(sysconf(_SC_NGROUPS_MAX) == TU_NGROUPS_MAX &&
                  setgroups(TU_NGROUPS_MAX + 1, groups) == -1 && errno == EINVAL,
              "group limit");
        check(setgroups(1, reinterpret_cast<gid_t*>(1)) == -1 && errno == EFAULT,
              "group input copy");
        auto* large = static_cast<gid_t*>(malloc(sizeof(gid_t) * TU_NGROUPS_MAX));
        check(large, "large group fixture memory");
        for (unsigned i = 0; i < TU_NGROUPS_MAX; ++i)
            large[i] = 10000 + TU_NGROUPS_MAX - 1 - i;
        check(!setgroups(TU_NGROUPS_MAX, large) &&
                  getgroups(TU_NGROUPS_MAX, large) == TU_NGROUPS_MAX,
              "large group list");
        for (unsigned i = 0; i < TU_NGROUPS_MAX; ++i)
            check(large[i] == 10000 + i, "sorted group snapshot");
        check(setgroups(TU_NGROUPS_MAX, reinterpret_cast<gid_t*>(1)) == -1 && errno == EFAULT &&
                  getgroups(0, nullptr) == TU_NGROUPS_MAX,
              "faulted large replacement leaves old credentials");
        const auto inherited = fork();
        check(inherited >= 0, "fork with large credential set");
        if (!inherited) {
            check(getgroups(TU_NGROUPS_MAX, large) == TU_NGROUPS_MAX &&
                      large[TU_NGROUPS_MAX - 1] == 10000 + TU_NGROUPS_MAX - 1,
                  "fork retains large groups while parent replaces them");
            _exit(0);
        }
        check(!setgroups(2, groups), "replace large group set");
        collect(inherited);
        free(large);
        check(!setgid(2000), "privileged gid change");
        pthread_t thread;
        check(!pthread_create(&thread, nullptr, change_identity, nullptr) &&
                  !pthread_join(thread, nullptr) && geteuid() == 1001 && getuid() == 0,
              "process-wide credential change");
        check(!seteuid(0), "saved uid restore");
        check(!setresuid(1000, 1001, 0), "setresuid");
        uid_t real, effective, saved;
        check(!getresuid(&real, &effective, &saved) && real == 1000 && effective == 1001 &&
                  saved == 0,
              "credential snapshot");
        check(kill(getppid(), 0) == -1 && errno == EPERM, "foreign process permission");
        check(tgkill(getppid(), getppid(), 0) == -1 && errno == EPERM, "foreign thread permission");
        check(!kill(getpid(), 0), "self signal probe");
        check(!seteuid(0) && !setuid(1000), "permanent uid drop");
        check(setuid(0) == -1 && errno == EPERM, "cannot restore dropped root");
        check(setresuid(UINT32_MAX, 0, UINT32_MAX) == -1 && errno == EPERM,
              "setres cannot recover root");
        check(setgid(0) == -1 && errno == EPERM, "cannot recover root group");
        check(setgroups(0, nullptr) == -1 && errno == EPERM, "group administration permission");
        check(open("/dev/console", O_WRONLY) == -1 && errno == EACCES,
              "console ownership enforced");
        const auto zero = open("/dev/zero", O_RDONLY);
        check(zero >= 0 && !close(zero), "public device access");
        check(!pthread_create(&thread, nullptr, read_identity, nullptr) &&
                  !pthread_join(thread, nullptr),
              "new thread credentials");
        auto grandchild = fork();
        check(grandchild >= 0, "credential inheritance fork");
        if (!grandchild) {
            read_identity(nullptr);
            check(getgroups(2, copied) == 2 && copied[0] == 10, "fork groups");
            _exit(0);
        }
        collect(grandchild);
        char name[] = "/bin/child", argument[] = "credentials";
        char* arguments[] = {name, argument, nullptr};
        execve(name, arguments, nullptr);
        _exit(89);
    }
    collect(child, 44);
    check(!getuid() && !geteuid() && !getgroups(0, nullptr), "parent credentials independent");

    child = fork();
    check(child >= 0, "capability fork");
    if (!child) {
        const auto directory = open("/dev", O_RDONLY | O_DIRECTORY);
        check(directory >= 0, "delegated directory");
        uint32_t mode = 9;
        check(!tunix_cap_getmode(&mode) && !mode && !tunix_cap_enter() && !tunix_cap_enter() &&
                  !tunix_cap_getmode(&mode) && mode == 1,
              "irreversible capability mode");
        check(open("/dev/null", O_RDONLY) == -1 && errno == EPERM, "global open denied");
        check(openat(directory, "/dev/null", O_RDONLY) == -1 && errno == EPERM,
              "absolute openat denied");
        check(openat(directory, "../bin/init", O_RDONLY) == -1 && errno == EPERM,
              "parent traversal denied");
        check(openat(AT_FDCWD, "dev/null", O_RDONLY) == -1 && errno == EPERM, "ambient cwd denied");
        const auto fd = openat(directory, "./null", O_WRONLY);
        check(fd >= 0 && write(fd, "x", 1) == 1 && !close(fd), "delegated relative access");
        check(chdir("/") == -1 && errno == EPERM && fchdir(directory) == -1 && errno == EPERM,
              "cwd mutation denied");
        char path[16];
        check(!getcwd(path, sizeof(path)) && errno == EPERM, "global cwd disclosure denied");
        check(kill(getppid(), 0) == -1 && errno == EPERM && !kill(getpid(), 0),
              "capability signal boundary");
        check(getpgid(getppid()) == -1 && errno == EPERM, "group lookup boundary");
        check(execve("/bin/child", nullptr, nullptr) == -1 && errno == EPERM,
              "ambient exec denied");
        uint64_t devices;
        check(!tunix_device_rights_get(&devices) && devices && !tunix_device_rights_limit(0),
              "device authority drop");
        check(tunix_device_rights_limit(devices) == -1 && errno == EPERM,
              "device authority monotonic");
        check(device_read8(TU_DEVICE_PIT, 0x40) == -1 && errno == EPERM,
              "dropped device permission");
        const auto grandchild = fork();
        check(grandchild >= 0, "confined fork");
        if (!grandchild) {
            check(!tunix_cap_getmode(&mode) && mode == 1 && !tunix_device_rights_get(&devices) &&
                      !devices,
                  "confinement inherited");
            _exit(0);
        }
        collect(grandchild);
        _exit(0);
    }
    collect(child);
    uint32_t mode;
    check(!tunix_cap_getmode(&mode) && !mode, "parent mode unchanged");
    const char message[] = "userspace: credentials/capability mode passed\n";
    write(1, message, sizeof(message) - 1);
}
#endif

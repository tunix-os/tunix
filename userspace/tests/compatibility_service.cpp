// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/cap_profile.h>
#include <tunix/mount_namespace.h>
#include <tunix/compatibility.h>
#include <tunix/service.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../services/supervisor.hpp"

namespace {
void check(bool okay, const char* what) {
    if (!okay) {
        dprintf(2, "compat-srv: FAILED %s errno=%d\n", what, errno);
        _exit(110);
    }
}

void send(int fd) {
    const char byte = 1;
    check(write(fd, &byte, 1) == 1, "notify peer");
}

void receive(int fd) {
    char byte;
    check(read(fd, &byte, 1) == 1, "wait peer");
}

void content(const char* path, const char* expected) {
    int fd = open(path, O_RDONLY);
    check(fd >= 0, path);
    char bytes[256]{};
    const auto count = read(fd, bytes, sizeof(bytes) - 1);
    check(count > 0 && strstr(bytes, expected), "snapshot contents");
    close(fd);
}

void collect(pid_t child) {
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "child completion");
}
}

extern "C" void compatibility_service_tests() {
    service::Supervisor provider(TU_ROLE_COMPATIBILITY);
    check(!provider.start(5000), "controlled software-provider startup");
    check(open("/proc/cpuinfo", O_RDONLY) == -1 && errno == ENOENT, "no global publication");
    int to_child[2], to_parent[2];
    check(!pipe(to_child) && !pipe(to_parent), "coordination pipes");
    auto child = fork();
    check(child >= 0, "opt-in child");
    if (!child) {
        const int scope = provider.scope();
        for (int fd = 3; fd < TU_OPEN_MAX; ++fd)
            if (fd != scope && fd != to_child[0] && fd != to_parent[1])
                close(fd);
        check(tunix_compat_control(TU_COMPAT_ENROLL, nullptr) == -1 && errno == EPERM,
              "unsigned application cannot become provider");
        int ordinary = open("/dev/null", O_RDONLY);
        check(tunix_namespace_compat(ordinary) == -1, "ordinary FD grants no publication");
        close(ordinary);
        const auto unprivileged = fork();
        check(unprivileged >= 0, "unprivileged factory fork");
        if (!unprivileged) {
            check(!setuid(1001), "drop factory test credentials");
            check(tunix_namespace_compat(scope) == -1 && errno == EPERM,
                  "inherited directory cannot authorize non-root publication");
            check(tunix_namespace_compat(TU_CAP_PROFILE_SCOPE) == -1 && errno == EPERM,
                  "ordinary image has no compatibility grant");
            _exit(0);
        }
        collect(unprivileged);
        const int view = tunix_namespace_compat(scope);
        check(view >= 0 && !tunix_namespace_enter(view), "scoped compatibility view");
        close(view);
        int retained[12];
        for (auto& fd : retained) {
            fd = tunix_namespace_compat(scope);
            check(fd >= 0, "demand-funded compatibility publications");
        }
        check(!tunix_namespace_enter(retained[11]), "enter independently published view");
        content("/proc/sys/kernel/ostype", "Tunix\n");
        for (auto fd : retained)
            close(fd);
        const int reusable = tunix_namespace_compat(scope);
        check(reusable >= 0, "quiescent views retire independently");
        close(reusable);
        // Exercise the installed launcher and the real upstream applet through exec.
        const auto launcher = fork();
        check(launcher >= 0, "compat-run fork");
        if (!launcher) {
            check(!fcntl(scope, F_SETFD, 0), "delegate provider across launcher exec");
            char environment[48];
            snprintf(environment, sizeof(environment), "TUNIX_COMPAT_FD=%d", scope);
            char* env[]{environment, nullptr};
            char* args[]{const_cast<char*>("compat-run"), const_cast<char*>("/bin/sysctl"),
                         const_cast<char*>("-n"), const_cast<char*>("kernel.ostype"), nullptr};
            execve("/bin/compat-run", args, env);
            _exit(112);
        }
        collect(launcher);
#if TUNIX_ROOT_DISK
        int shared = open("/var/namespace-shared", O_CREAT | O_TRUNC | O_WRONLY, 0600);
        check(shared >= 0 && write(shared, "shared backing\n", 15) == 15 && !fsync(shared),
              "private view shares ext2 backing");
        close(shared);
#endif
        content("/proc/cpuinfo", "processor");
        content("/proc/sys/kernel/ostype", "Tunix\n");
        content("/sys/devices/system/cpu/online", "0");
        check(open("/proc/sys/kernel/ostype", O_WRONLY) == -1 && errno == EROFS,
              "readonly compatibility tree");
        const int snapshot = open("/proc/cpuinfo", O_RDONLY);
        const int directory = open("/proc", O_RDONLY | O_DIRECTORY);
        check(snapshot >= 0 && directory >= 0, "retain old backing");
        const int copied = tunix_namespace_clone(TU_NS_CURRENT, TU_NS_ISOLATE);
        check(copied >= 0 && !tunix_namespace_enter(copied), "private clone of published view");
        close(copied);
        const auto port = fork();
        check(port >= 0, "upstream sysctl fork");
        if (!port) {
            char name[] = "/bin/sysctl", option[] = "-n", key[] = "kernel.ostype";
            char* args[]{name, option, key, nullptr};
            execv(name, args);
            _exit(111);
        }
        collect(port);
        send(to_parent[1]);
        receive(to_child[0]);
        check(open("/proc/cpuinfo", O_RDONLY) == -1 && errno == ENOENT, "private clone retired");
        check(openat(directory, "cpuinfo", O_RDONLY) == -1 && errno == EIO, "old directory closed");
        char bytes[256]{};
        check(read(snapshot, bytes, sizeof(bytes) - 1) > 0 && strstr(bytes, "processor"),
              "completed snapshot survives provider death");
        send(to_parent[1]);
        receive(to_child[0]);
        const int replacement = tunix_namespace_compat(scope);
        check(replacement >= 0 && !tunix_namespace_enter(replacement),
              "explicit restart creates fresh view");
        close(replacement);
        content("/proc/sys/kernel/ostype", "Tunix\n");
        check(openat(directory, "cpuinfo", O_RDONLY) == -1 && errno == EIO, "no stale retargeting");
        close(snapshot);
        close(directory);
        // Privilege confinement cannot turn a delegated directory into pathname authority.
        check(!tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0), "confine client");
        check(tunix_namespace_compat(scope) == -1 && errno == EPERM, "confined factory rejection");
        _exit(0);
    }
    close(to_child[0]);
    close(to_parent[1]);
    receive(to_parent[0]);
#if TUNIX_ROOT_DISK
    content("/var/namespace-shared", "shared backing\n");
    check(!unlink("/var/namespace-shared"), "shared ext2 cleanup");
#endif
    check(!kill(provider.pid(), SIGKILL), "crash provider");
    check(!provider.stop(5000), "collect crashed provider");
    send(to_child[1]);
    receive(to_parent[0]);
    check(!provider.start(5000), "restart with old retained snapshots");
    send(to_child[1]);
    collect(child);
    close(to_child[1]);
    close(to_parent[0]);
    check(!provider.stop(5000), "replacement provider stop");
    check(open("/proc/cpuinfo", O_RDONLY) == -1 && errno == ENOENT, "parent view unchanged");
    puts("userspace: signed compatibility views, scoped authority, sysctl and restart passed");
}

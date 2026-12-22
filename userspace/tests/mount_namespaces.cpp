// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/mount_namespace.h>
#include <sched.h>
#include <sys/socket.h>
#include <tunix/capability.h>
#include <tunix/sysctl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
void check(bool okay, const char* what) {
    if (!okay) {
        dprintf(2, "namespace: FAILED %s errno=%d\n", what, errno);
        _exit(110);
    }
}

uint64_t identity(int fd = TU_NS_CURRENT) {
    tunix_namespace_info info{};
    check(!tunix_namespace_query(fd, &info) && info.version == 1 && info.bytes == sizeof(info) &&
              !info.reserved,
          "query namespace");
    return info.identity;
}

void collect(pid_t pid) {
    int status;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status),
          "child exit");
}

uint64_t namespace_limit(const uint64_t* value = nullptr) {
    tunix_sysctl_request request{};
    request.version = TUNIX_SYSCTL_VERSION;
    request.bytes = sizeof(request);
    request.operation = value ? TU_SYSCTL_WRITE : TU_SYSCTL_READ;
    request.value = value ? *value : 0;
    strcpy(request.name, "user.max_mnt_namespaces");
    check(!tunix_sysctl(&request), "namespace limit sysctl");
    return request.value;
}

void uid_accounting(int home) {
    const auto prior = namespace_limit();
    const uint64_t one = 1;
    check(namespace_limit(&one) == 1, "lower per-UID namespace limit");
    const auto child = fork();
    check(child >= 0, "UID accounting test child");
    if (!child) {
        check(!seteuid(412), "first creator identity");
        const int first = tunix_namespace_clone(home, 0);
        check(first >= 0 && tunix_namespace_clone(home, 0) == -1 && errno == ENOSPC,
              "creator's namespace charge reaches the limit");
        check(!seteuid(0) && !seteuid(413), "second creator identity");
        const int second = tunix_namespace_clone(home, 0);
        check(second >= 0 && !close(first), "different UID has independent credit");
        check(!seteuid(0) && !seteuid(412), "return to first creator");
        const int recovered = tunix_namespace_clone(home, 0);
        check(recovered >= 0 && !close(recovered) && !close(second),
              "final close returns credit to the original UID");
        _exit(0);
    }
    collect(child);
    check(namespace_limit(&prior) == prior, "restore per-UID namespace limit");
    puts("userspace: mount namespace effective-UID quotas passed");
}

unsigned ready, stop;

void* sibling(void*) {
    __atomic_store_n(&ready, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE))
        sched_yield();
    return nullptr;
}

int clone_child(void* original) {
    check(identity() != *static_cast<uint64_t*>(original), "CLONE_NEWNS selects new tree");
    return 0;
}
}

extern "C" void mount_namespace_tests() {
    const auto original = identity();
    const int home = tunix_namespace_open(TU_NS_RIGHTS);
    check(home >= 0 && identity(home) == original, "current handle");
    check(fcntl(home, F_SETFD, 0) == -1 && errno == EPERM, "mandatory CLOEXEC");
    const int inspect = tunix_namespace_narrow(home, TU_NS_INSPECT);
    check(inspect >= 0 && identity(inspect) == original, "attenuation");
    check(tunix_namespace_clone(inspect, 0) == -1 && errno == EPERM, "copy right required");
    check(tunix_namespace_enter(inspect) == -1 && errno == EPERM, "join right required");
    check(tunix_namespace_narrow(inspect, TU_NS_RIGHTS) == -1 && errno == EPERM,
          "no amplification");
    check(tunix_namespace_query(home, reinterpret_cast<tunix_namespace_info*>(1)) == -1 &&
              errno == EFAULT && identity() == original,
          "failed copyout preserves context");
    int sockets[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sockets), "namespace transfer transport");
    char byte = 0;
    iovec vector{&byte, 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(sizeof(int));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(header), &inspect, sizeof(inspect));
    check(sendmsg(sockets[0], &message, 0) == 1 && recvmsg(sockets[1], &message, 0) == 1,
          "transfer attenuated namespace handle");
    int received;
    memcpy(&received, CMSG_DATA(CMSG_FIRSTHDR(&message)), sizeof(received));
    check(identity(received) == original && tunix_namespace_enter(received) == -1 && errno == EPERM,
          "transfer retains inspect-only authority");
    check(fcntl(received, F_GETFD) == FD_CLOEXEC, "transfer cannot strip CLOEXEC");
    check(!tunix_fd_rights_limit(received, TU_RIGHT_IOCTL), "attenuate outer FD rights");
    const int derived = tunix_namespace_narrow(received, TU_NS_INSPECT);
    uint64_t rights = 0;
    check(derived >= 0 && !tunix_fd_rights_get(derived, &rights) && rights == TU_RIGHT_IOCTL,
          "derived handle preserves outer FD restrictions");
    close(derived);
    close(received);
    close(sockets[0]);
    close(sockets[1]);
    check(!chdir("/dev"), "prepare cwd");
    const int old_directory = open(".", O_RDONLY | O_DIRECTORY);
    const auto mask = umask(0037);
    const int isolated = tunix_namespace_clone(TU_NS_CURRENT, TU_NS_ISOLATE);
    check(isolated >= 0 && identity(isolated) != original, "isolated topology clone");
    check(!tunix_namespace_enter(isolated), "enter prepared context");
    const auto selected = identity();
    char path[64];
    check(getcwd(path, sizeof(path)) && !strcmp(path, "/dev") && umask(0037) == 0037,
          "identity remapped cwd and preserved umask");
    check(!fchdir(old_directory), "old directory descriptor remains admitted");
    check(!getcwd(path, sizeof(path)) && errno == ENOENT, "foreign cwd has no invented name");
    check(!chdir("..") && !getcwd(path, sizeof(path)) && errno == ENOENT,
          "relative parent follows original tree");
    check(!chdir("/") && getcwd(path, sizeof(path)), "absolute lookup selects new tree");
    auto child = fork();
    check(child >= 0, "namespace fork");
    if (!child) {
        check(identity() == selected, "fork shares membership");
        char number[32];
        snprintf(number, sizeof(number), "%llu", (unsigned long long)selected);
        char program[] = "/bin/child", mode[] = "mount-namespace";
        char* argv[] = {program, mode, number, nullptr};
        char* env[] = {nullptr};
        execve(program, argv, env);
        _exit(111);
    }
    collect(child);
    pthread_t thread;
    check(!pthread_create(&thread, nullptr, sibling, nullptr), "create application sibling");
    while (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
        sched_yield();
    check(tunix_syscall6(TU_NAMESPACE, TU_NS_ENTER, home, 0, 0, 0, 0) == -TU_EBUSY,
          "kernel independently rejects active siblings");
    check(setns(home, CLONE_NEWNS) == -1 && errno == EBUSY && identity() == selected,
          "no process switch with application sibling");
    __atomic_store_n(&stop, 1u, __ATOMIC_RELEASE);
    check(!pthread_join(thread, nullptr), "join sibling");
    check(!setns(home, 0) && identity() == original, "retire hidden reaper and enter");
    // Cross the join boundary repeatedly. A parent may observe the cleared
    // TID before the other CPU returns from waking it.
    for (unsigned round = 0; round < 32; ++round) {
        ready = stop = 0;
        check(!pthread_create(&thread, nullptr, sibling, nullptr), "restart helper lazily");
        __atomic_store_n(&stop, 1u, __ATOMIC_RELEASE);
        check(!pthread_join(thread, nullptr), "restarted helper join");
        check(!unshare(CLONE_NEWNS) && identity() != original, "unshare wrapper");
        check(!setns(home, CLONE_NEWNS) && identity() == original, "restore after join");
    }
    check(unshare(CLONE_FS) == -1 && errno == EINVAL, "no silent thread-local emulation");
    child = fork();
    check(child >= 0, "confined child");
    if (!child) {
        check(!tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0), "confine");
        check(tunix_namespace_clone(home, 0) == -1 && errno == EPERM && setns(home, 0) == -1 &&
                  errno == EPERM,
              "no restored pathname authority");
        check(identity(inspect) == original, "explicit inspect survives confinement");
        _exit(0);
    }
    collect(child);
    void* stack = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(stack != MAP_FAILED, "clone stack");
    auto base = original;
    child = clone(clone_child, static_cast<char*>(stack) + 65536, TU_CLONE_NEWNS | SIGCHLD, &base,
                  nullptr, nullptr, nullptr);
    check(child >= 0, "clone new namespace");
    collect(child);
    munmap(stack, 65536);
    int handles[96];
    auto last = uint64_t(0);
    for (auto& fd : handles) {
        fd = tunix_namespace_clone(home, 0);
        check(fd >= 0, "retain more namespaces than the former system limit");
        const auto current = identity(fd);
        check(current > last, "distinct nonrecycled namespace identities");
        last = current;
    }
    check(identity() == original, "cloning does not switch membership");
    for (auto fd : handles)
        close(fd);
    const int recovered = tunix_namespace_clone(home, 0);
    check(recovered >= 0 && identity(recovered) > last, "reopen after final handle close");
    close(recovered);
    uid_accounting(home);
    close(isolated);
    close(inspect);
    close(home);
    close(old_directory);
    umask(mask);
    puts("userspace: mount namespace handles, switching, inheritance and helper retirement passed");
}

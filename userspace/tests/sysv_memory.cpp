// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/shm.h>
#include <tunix/sysctl.h>
#include <string.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* reason) {
    if (!ok) {
        write(2, "sysv-shm: FAILED ", 17);
        write(2, reason, strlen(reason));
        write(2, "\n", 1);
        _exit(98);
    }
}

void reap(pid_t child) {
    int status;
    check(waitpid(child, &status, 0) == child && !status, "child completion");
}

uint64_t change_limit(const char* name, uint64_t value) {
    tunix_sysctl_request request{};
    request.version = TUNIX_SYSCTL_VERSION;
    request.bytes = sizeof(request);
    request.operation = TU_SYSCTL_READ;
    strcpy(request.name, name);
    check(!tunix_sysctl(&request), "read System V quota");
    const auto previous = request.value;
    request.flags = 0;
    request.operation = TU_SYSCTL_WRITE;
    request.value = value;
    check(!tunix_sysctl(&request), "write System V quota");
    return previous;
}

void segment_quotas() {
    const auto count = change_limit("kern.sysv.shmmni", 1);
    const auto pages = change_limit("kern.sysv.shmall", 2);
    const auto size = change_limit("kern.sysv.shmmax", 8192);
    check(shmget(IPC_PRIVATE, 8193, 0600) == -1 && errno == EINVAL, "segment byte ceiling");
    const int first = shmget(IPC_PRIVATE, 4096, 0600);
    check(first >= 0 && shmget(IPC_PRIVATE, 4096, 0600) == -1 && errno == ENOSPC,
          "System V segment count ceiling");
    change_limit("kern.sysv.shmmni", 2);
    check(shmget(IPC_PRIVATE, 4097, 0600) == -1 && errno == ENOSPC,
          "System V page accounting rounds up");
    const int second = shmget(IPC_PRIVATE, 4096, 0600);
    void* attachment = shmat(first, nullptr, 0);
    check(second >= 0 && attachment != reinterpret_cast<void*>(-1) &&
              !shmctl(first, IPC_RMID, nullptr),
          "retain removed segment while attached");
    check(shmget(IPC_PRIVATE, 4096, 0600) == -1 && errno == ENOSPC,
          "removed attached segment still consumes credit");
    check(!shmdt(attachment), "return segment credit on final detach");
    const int third = shmget(IPC_PRIVATE, 4096, 0600);
    check(third >= 0 && !shmctl(second, IPC_RMID, nullptr) && !shmctl(third, IPC_RMID, nullptr),
          "released System V credits reusable");
    change_limit("kern.sysv.shmmax", size);
    change_limit("kern.sysv.shmall", pages);
    change_limit("kern.sysv.shmmni", count);

    constexpr size_t extent = 64 * 1024 * 1024;
    const int sparse = shmget(IPC_PRIVATE, extent, 0600);
    check(sparse >= 0, "System V extent exceeds former per-UID byte cap");
    auto* view = static_cast<unsigned char*>(shmat(sparse, nullptr, 0));
    check(view != reinterpret_cast<void*>(-1) && !view[0] && !view[extent - 1],
          "fault first and last pages of large segment");
    view[extent - 1] = 42;
    check(view[extent - 1] == 42 && !shmctl(sparse, IPC_RMID, nullptr) && !shmdt(view),
          "retire large System V segment");
}

void segment_registry_growth() {
    constexpr unsigned owners = 5, per_owner = 20;
    constexpr int key_base = -0x123400;
    int ready[2], release[2];
    check(!pipe(ready) && !pipe(release), "registry fixture pipes");
    pid_t children[owners]{};
    for (unsigned owner = 0; owner < owners; ++owner) {
        const auto child = fork();
        check(child >= 0, "registry account fork");
        if (child) {
            children[owner] = child;
            continue;
        }
        close(ready[0]);
        close(release[1]);
        check(!setuid(20000 + owner), "registry account identity");
        int ids[per_owner]{};
        for (unsigned i = 0; i < per_owner; ++i) {
            const int key = key_base + int(owner * per_owner + i);
            ids[i] = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
            check(ids[i] >= 0, "grow segment registry");
        }
        check(write(ready[1], "x", 1) == 1, "registry account ready");
        close(ready[1]);
        char signal;
        check(read(release[0], &signal, 1) == 0, "registry release barrier");
        for (int id : ids)
            check(!shmctl(id, IPC_RMID, nullptr), "remove indexed segment");
        _exit(0);
    }
    close(ready[1]);
    close(release[0]);
    for (unsigned i = 0; i < owners; ++i) {
        char signal;
        check(read(ready[0], &signal, 1) == 1, "all segment owners ready");
    }
    for (unsigned i = 0; i < owners * per_owner; ++i)
        check(shmget(key_base + int(i), 0, 0) >= 0, "lookup above former global limit");
    close(ready[0]);
    close(release[1]);
    for (pid_t child : children)
        reap(child);
    for (unsigned i = 0; i < owners * per_owner; ++i)
        check(shmget(key_base + int(i), 0, 0) == -1 && errno == ENOENT,
              "retired key no longer indexed");
}

}

extern "C" void sysv_memory_tests() {
    const int segment = shmget(0x123456, 5000, IPC_CREAT | IPC_EXCL | 0600);
    check(segment >= 0 && shmget(0x123456, 0, 0600) == segment, "create and lookup");
    shmid_ds status{};
    check(!shmctl(segment, IPC_STAT, &status) && status.shm_segsz == 5000 && !status.shm_nattch &&
              status.shm_cpid == getpid(),
          "initial segment status");
    auto* memory = static_cast<uint32_t*>(shmat(segment, nullptr, 0));
    check(memory != reinterpret_cast<void*>(-1) && !memory[0], "attach zero memory");
    memory[0] = 100;
    check(!shmctl(segment, IPC_STAT, &status) && status.shm_nattch == 1, "attachment count");
    check(munmap(memory, 4096) == -1 && errno == EINVAL, "partial detach rejected");
    check(shmat(segment, memory, 0) == reinterpret_cast<void*>(-1) && errno == EINVAL,
          "fixed attachment cannot replace mapping");
    const pid_t child = fork();
    check(child >= 0, "attachment fork");
    if (!child) {
        check(!shmctl(segment, IPC_STAT, &status) && status.shm_nattch == 2 && memory[0] == 100,
              "fork inherits attachment");
        memory[0] = 200;
        check(!shmdt(memory), "child detach");
        auto* readonly = static_cast<uint32_t*>(
            shmat(segment, reinterpret_cast<void*>(0x6500000000ull), SHM_RDONLY));
        check(readonly == reinterpret_cast<void*>(0x6500000000ull) && readonly[0] == 200,
              "read-only explicit address");
        check(mprotect(readonly, 8192, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
              "read-only attach maximum");
        check(!setgid(1001) && !setuid(1001), "drop credentials");
        check(shmat(segment, nullptr, SHM_RDONLY) == reinterpret_cast<void*>(-1) && errno == EACCES,
              "attachment permission");
        check(shmctl(segment, IPC_RMID, nullptr) == -1 && errno == EPERM, "removal permission");
        _exit(0); // Space retirement detaches the read-only view.
    }
    reap(child);
    check(memory[0] == 200 && !shmctl(segment, IPC_STAT, &status) && status.shm_nattch == 1,
          "exit detaches before wait completion");
    check(!shmctl(segment, IPC_RMID, nullptr), "mark removal while attached");
    check(shmget(0x123456, 0, 0) == -1 && errno == ENOENT, "removed key hidden");
    check(!shmctl(segment, IPC_STAT, &status) && (status.shm_perm.mode & SHM_DEST) &&
              status.shm_nattch == 1,
          "marked segment remains observable");
    check(shmat(segment, nullptr, 0) == reinterpret_cast<void*>(-1) && errno == EIDRM,
          "new attach to removed segment rejected");
    const int replacement = shmget(0x123456, 4096, IPC_CREAT | IPC_EXCL | 0600);
    check(replacement >= 0 && replacement != segment, "key reuse generation");
    check(memory[0] == 200 && !shmdt(memory), "last detach retires marked segment");
    check(shmctl(segment, IPC_STAT, &status) == -1 && errno == EINVAL, "retired ID rejected");
    check(!shmctl(replacement, IPC_RMID, nullptr), "replacement cleanup");
    const int whole = shmget(IPC_PRIVATE, 4096, 0600);
    void* view = shmat(whole, nullptr, 0);
    check(whole >= 0 && view != reinterpret_cast<void*>(-1) && !munmap(view, 4096) &&
              !shmctl(whole, IPC_STAT, &status) && !status.shm_nattch,
          "whole unmap detaches");
    check(!shmctl(whole, IPC_RMID, nullptr), "whole cleanup");
    const int many = shmget(IPC_PRIVATE, 5000, 0600);
    check(many >= 0, "create segment for many attachments");
    void* aliases[80]{};
    for (auto& alias : aliases) {
        alias = shmat(many, nullptr, 0);
        check(alias != reinterpret_cast<void*>(-1), "attach beyond former address-space limit");
    }
    constexpr auto count = sizeof(aliases) / sizeof(aliases[0]);
    check(!shmctl(many, IPC_STAT, &status) && status.shm_nattch == count,
          "all attachments counted");
    check(munmap(static_cast<char*>(aliases[count - 1]) + 4096, 4096) == -1 && errno == EINVAL,
          "partial unmap of a late attachment refused");
    const pid_t inheritor = fork();
    check(inheritor >= 0, "fork with many attached extents");
    if (!inheritor) {
        check(!shmctl(many, IPC_STAT, &status) && status.shm_nattch == 2 * count,
              "fork clones every attachment");
        check(!shmdt(aliases[0]) && !shmdt(aliases[count - 1]), "child detaches edge aliases");
        _exit(0);
    }
    reap(inheritor);
    check(!shmctl(many, IPC_STAT, &status) && status.shm_nattch == count,
          "child exit releases remaining attachment references");
    check(!shmctl(many, IPC_RMID, nullptr), "mark heavily attached segment for removal");
    for (auto* alias : aliases)
        check(!shmdt(alias), "detach indexed alias");
    check(shmctl(many, IPC_STAT, &status) == -1 && errno == EINVAL,
          "last indexed detach retires segment");
    segment_registry_growth();
    segment_quotas();
    const char done[] = "userspace: SysV shared attachments passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif

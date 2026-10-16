#include <sys/shm.h>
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
    const char done[] = "userspace: SysV shared attachments passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif

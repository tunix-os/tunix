#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <tunix/capability.h>
#include <tunix/confinement.h>
#include <tunix/jit.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <tunix/credential_limits.h>
#if TUNIX_SELF_TESTS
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
                  getgroups(TU_NGROUPS_MAX, large) == TU_NGROUPS_MAX, "large group list");
        for (unsigned i = 0; i < TU_NGROUPS_MAX; ++i)
            check(large[i] == 10000 + i, "sorted group snapshot");
        check(setgroups(TU_NGROUPS_MAX, reinterpret_cast<gid_t*>(1)) == -1 &&
                  errno == EFAULT && getgroups(0, nullptr) == TU_NGROUPS_MAX,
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

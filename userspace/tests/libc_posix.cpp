#include <stdlib.h>
#include <unistd.h>
#include <pwd.h>
#include <pthread.h>
#include <string.h>
#include <signal.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool okay, const char* label) {
    if (!okay) {
        constexpr char prefix[] = "libc POSIX: FAILED ";
        write(2, prefix, sizeof(prefix) - 1);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(104);
    }
}

void handler(int) {}

pid_t sleeper;
uint32_t finished;

void* interrupt_sleep(void*) {
    while (!__atomic_load_n(&finished, __ATOMIC_ACQUIRE)) {
        usleep(5000);
        tgkill(getpid(), sleeper, SIGUSR1);
    }
    return nullptr;
}

void* account_worker(void* other) {
    auto* account = getpwuid(0);
    check(account && account != other && !strcmp(account->pw_name, "root"), "thread-local account");
    account->pw_name[0] = 'X';
    check(getpwnam("root")->pw_name[0] == 'r', "fresh account contents");
    return nullptr;
}
}

extern "C" void libc_posix_tests() {
    static_assert(SIGINT == TU_SIGINT && SIGCHLD == TU_SIGCHLD && SIGABRT == TU_SIGABRT);
    auto* account = getpwuid(0);
    check(account && !strcmp(account->pw_name, "root") && !strcmp(account->pw_passwd, "!") &&
              !strcmp(account->pw_dir, "/") && !strcmp(account->pw_shell, "/bin/bash"),
          "bootstrap account");
    passwd entry, *result = nullptr;
    char buffer[64];
    memset(buffer, 0x5a, sizeof(buffer));
    check(getpwuid_r(0, &entry, buffer, 1, &result) == ERANGE && !result && buffer[0] == 0x5a,
          "short account buffer");
    check(!getpwnam_r("root", &entry, buffer, sizeof(buffer), &result) && result == &entry &&
              entry.pw_name == buffer && entry.pw_uid == 0 && entry.pw_gid == 0,
          "reentrant account");
    check(!getpwuid_r(17, &entry, buffer, sizeof(buffer), &result) && !result &&
              !getpwnam("missing") && !getpwuid(17),
          "unknown account");
    pthread_t thread;
    check(!pthread_create(&thread, nullptr, account_worker, account) &&
              !pthread_join(thread, nullptr),
          "account worker");
    check(account->pw_name[0] == 'r', "independent account storage");

    char name[261];
    check(!ttyname_r(0, name, sizeof(name)) && !strcmp(name, "/dev/console") &&
              !strcmp(ttyname(1), name),
          "terminal name");
    check(ttyname_r(0, name, 1) == ERANGE && ttyname_r(-1, name, sizeof(name)) == EBADF,
          "terminal name errors");
    const int fd = open("/dev/null", O_RDONLY);
    check(fd >= 0 && ttyname_r(fd, name, sizeof(name)) == ENOTTY && !close(fd), "nonterminal");
    check(getpagesize() == 4096 && !sleep(0) && !usleep(0), "sleep and page size");

    struct sigaction action {};

    action.sa_handler = handler;
    check(!sigaction(SIGUSR1, &action, nullptr), "sleep handler");
    sleeper = gettid();
    check(!pthread_create(&thread, nullptr, interrupt_sleep, nullptr), "sleep interrupter");
    const auto remaining = sleep(1);
    __atomic_store_n(&finished, 1u, __ATOMIC_RELEASE);
    check(!pthread_join(thread, nullptr) && remaining == 1, "interrupted rounded sleep");
    action.sa_handler = SIG_DFL;
    check(!sigaction(SIGUSR1, &action, nullptr), "restore handler");
    for (unsigned mode = 0; mode < 2; ++mode) {
        const auto child = fork();
        check(child >= 0, "abort child");
        if (!child) {
            sigset_t mask;
            sigemptyset(&mask);
            sigaddset(&mask, SIGABRT);
            sigprocmask(SIG_BLOCK, &mask, nullptr);
            signal(SIGABRT, mode ? handler : SIG_IGN);
            abort();
        }
        int status;
        check(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
                  WTERMSIG(status) == SIGABRT,
              "abort overrides blocked/ignored/returning handler");
    }
    constexpr char marker[] = "userspace: libc account/sleep/terminal/abort passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif

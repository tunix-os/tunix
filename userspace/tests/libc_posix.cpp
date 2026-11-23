#include <stdlib.h>
#include <unistd.h>
#include <pwd.h>
#include <pthread.h>
#include <string.h>
#include <signal.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <poll.h>
#include <stdio.h>
#include <tunix/capability.h>
#include <wchar.h>
#include <math.h>
#include <grp.h>
#include <sys/utsname.h>
#include <sys/statvfs.h>
#include <wctype.h>
#include <ctype.h>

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

struct EventWaitTest {
    int set;
    int result = 0;
    int error = 0;
    epoll_event event{};
};

void* wait_event(void* pointer) {
    auto& state = *static_cast<EventWaitTest*>(pointer);
    state.result = epoll_wait(state.set, &state.event, 1, 1000);
    state.error = errno;
    return nullptr;
}

void event_set_checks() {
    const int set = epoll_create1(EPOLL_CLOEXEC);
    check(set >= 0 && fcntl(set, F_GETFD) == FD_CLOEXEC, "event set creation");
    int pipes[384][2];
    epoll_event event{}, events[8];
    event.events = EPOLLIN;
    for (unsigned i = 0; i < sizeof(pipes) / sizeof(*pipes); ++i) {
        event.data.u64 = i;
        check(!pipe2(pipes[i], O_NONBLOCK | O_CLOEXEC) &&
              !epoll_ctl(set, EPOLL_CTL_ADD, pipes[i][0], &event), "grow persistent event set");
    }
    check(epoll_wait(set, events, 8, 0) == 0, "quiet event set");
    const unsigned selected = 251;
    auto& pipe = pipes[selected];
    EventWaitTest waiting{set};
    pthread_t worker;
    const timespec brief{0, 5000000};
    check(!pthread_create(&worker, nullptr, wait_event, &waiting) &&
          !nanosleep(&brief, nullptr) && write(pipe[1], "x", 1) == 1 &&
          !pthread_join(worker, nullptr) && waiting.result == 1 &&
          waiting.event.data.u64 == selected, "source wakes sleeping event waiter");
    check(epoll_wait(set, reinterpret_cast<epoll_event*>(1), 1, 0) == -1 && errno == EFAULT,
          "failed event copyout");
    check(epoll_wait(set, events, 8, 0) == 1 && events[0].data.u64 == selected &&
          events[0].events == EPOLLIN, "sparse readiness and copyout retry");
    event.data.u64 = 0xabc;
    check(!epoll_ctl(set, EPOLL_CTL_MOD, pipe[0], &event) &&
          epoll_wait(set, events, 8, 0) == 1 && events[0].data.u64 == 0xabc,
          "level readiness and update");
    const auto child = fork();
    check(child >= 0, "event-set fork");
    if (!child) {
        check(epoll_wait(set, events, 8, 0) == -1 && errno == EPERM,
              "child cannot observe parent's event set");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status, "event-set child status");

    // Measure the sparse-ready case with the same live pipe in both APIs.
    pollfd scan[sizeof(pipes) / sizeof(*pipes)];
    for (unsigned i = 0; i < sizeof(scan) / sizeof(*scan); ++i)
        scan[i] = {pipes[i][0], POLLIN, 0};
    auto now = []() {
        timespec t;
        check(!clock_gettime(CLOCK_MONOTONIC, &t), "event benchmark clock");
        return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    };
    constexpr unsigned iterations = 256;
    const auto begin = now();
    for (unsigned i = 0; i < iterations; ++i)
        check(epoll_wait(set, events, 8, 0) == 1, "persistent sparse wait");
    const auto persistent = (now() - begin) / iterations;
    const auto start = now();
    for (unsigned i = 0; i < iterations; ++i)
        check(poll(scan, sizeof(scan) / sizeof(*scan), 0) == 1, "poll sparse wait");
    const auto scanned = (now() - start) / iterations;
    printf("userspace: persistent readiness sparse wait ns/op=%llu poll=%llu\n",
           static_cast<unsigned long long>(persistent), static_cast<unsigned long long>(scanned));

    event.events |= EPOLLONESHOT;
    check(!epoll_ctl(set, EPOLL_CTL_MOD, pipe[0], &event) &&
          epoll_wait(set, reinterpret_cast<epoll_event*>(1), 8, 0) == -1 && errno == EFAULT &&
          epoll_wait(set, events, 8, 0) == 1 &&
          epoll_wait(set, events, 8, 0) == 0, "one-shot copyout and retirement");
    check(!epoll_ctl(set, EPOLL_CTL_MOD, pipe[0], &event) &&
          epoll_wait(set, events, 8, 0) == 1, "one-shot rearm");
    event.events = EPOLLIN | EPOLLET;
    check(!epoll_ctl(set, EPOLL_CTL_MOD, pipe[0], &event) &&
          epoll_wait(set, events, 8, 0) == 1 &&
          epoll_wait(set, events, 8, 0) == 0, "edge registration and no level replay");
    check(write(pipe[1], "z", 1) == 1 && epoll_wait(set, events, 8, 0) == 1,
          "edge readiness after new data");
    event.events = EPOLLIN;
    check(!epoll_ctl(set, EPOLL_CTL_MOD, pipe[0], &event), "restore level-triggered readiness");
    check(!tunix_fd_rights_limit(pipe[0], TU_RIGHT_READ) &&
          epoll_wait(set, events, 8, 0) == 0, "revocation withdraws queued readiness");
    check(epoll_ctl(set, EPOLL_CTL_ADD, pipe[0], &event) == -1 && errno == EPERM,
          "POLL authority required");
    check(dup2(pipes[0][0], pipe[0]) == pipe[0] && write(pipes[0][1], "y", 1) == 1 &&
          epoll_wait(set, events, 8, 0) == 1 && events[0].data.u64 == 0,
          "slot replacement cannot retarget a watch");
    check(!epoll_ctl(set, EPOLL_CTL_DEL, pipes[0][0], nullptr) &&
          epoll_wait(set, events, 8, 0) == 0, "event set deletion");
    for (auto& pair : pipes)
        check(!close(pair[0]) && !close(pair[1]), "retire watched pipes");
    waiting = {set};
    check(!pthread_create(&worker, nullptr, wait_event, &waiting) &&
          !nanosleep(&brief, nullptr) && !close(set) && !pthread_join(worker, nullptr) &&
          waiting.result == -1 && waiting.error == EBADF, "set close wakes waiter");
}

void path_checks() {
    check(!access("/bin/init", F_OK | R_OK | X_OK), "executable access");
    check(access("/bin/init", W_OK) == -1 && errno == EROFS, "readonly access");
    check(!access("/dev/null", W_OK) && access("/dev/null", X_OK) == -1 && errno == EACCES,
          "device access and root execute rule");
    check(access("/absent", F_OK) == -1 && errno == ENOENT, "missing access path");
    check(access("/", 8) == -1 && errno == EINVAL &&
              access(reinterpret_cast<const char*>(uintptr_t(-1)), F_OK) == -1 && errno == EFAULT,
          "access validation");
    const int directory = open("/dev", O_RDONLY | O_DIRECTORY);
    check(directory >= 0 && !faccessat(directory, "null", R_OK | W_OK, AT_SYMLINK_NOFOLLOW),
          "relative access");
    check(faccessat(directory, "null", R_OK, 1) == -1 && errno == EINVAL, "access unknown flags");
    auto child = fork();
    check(child >= 0, "access credential fork");
    if (!child) {
        check(!setresuid(1000, 0, 0), "distinct real/effective IDs");
        check(access("/dev/console", R_OK) == -1 && errno == EACCES &&
                  !faccessat(directory, "console", R_OK, AT_EACCESS),
              "real denied/effective allowed");
        check(!setresuid(0, 1000, 0), "invert credentials");
        check(!access("/dev/console", R_OK) &&
                  faccessat(directory, "console", R_OK, AT_EACCESS) == -1 && errno == EACCES,
              "real allowed/effective denied");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status, "credential access child");
    child = fork();
    check(child >= 0, "access confinement fork");
    if (!child) {
        check(!tunix_cap_enter(), "enter capability mode");
        check(access("/dev/null", F_OK) == -1 && errno == EPERM &&
                  !faccessat(directory, "null", W_OK, 0),
              "ambient access blocked/delegated access allowed");
        check(faccessat(directory, "../bin/init", R_OK, 0) == -1 && errno == EPERM,
              "access parent escape rejected");
        check(!tunix_fd_rights_limit(directory, 0) && faccessat(directory, "null", F_OK, 0) == -1 &&
                  errno == EPERM,
              "access requires lookup authority");
        _exit(0);
    }
    check(waitpid(child, &status, 0) == child && !status && !close(directory),
          "confined access child");
    constexpr char marker[] = "userspace: libc path access/real IDs/confinement passed\n";
    write(1, marker, sizeof(marker) - 1);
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
    event_set_checks();
    utsname identity;
    check(!uname(&identity) && !strcmp(identity.sysname, "Tunix") &&
              !strcmp(identity.machine, "x86_64"),
          "authoritative kernel identity");
    check(uname(nullptr) == -1 && errno == EFAULT, "identity checked copyout");
    struct statvfs filesystem;
    check(fstatvfs(-1, &filesystem) == -1 && errno == EBADF,
          "filesystem observation descriptor admission");
    check(statvfs("/bin/init", &filesystem) == -1 && errno == ENOTSUP,
          "unimplemented backend observation is explicit");
    check(sysconf(_SC_NPROCESSORS_ONLN) > 0 &&
              sysconf(_SC_NPROCESSORS_CONF) == sysconf(_SC_NPROCESSORS_ONLN),
          "admitted CPU count independent of clock qualification");
    mbstate_t conversion{};
    wchar_t wide[8];
    char narrow[8];
    check(mbsinit(&conversion) && mbrtowc(wide, "A", 0, &conversion) == size_t(-2) &&
              mbrtowc(wide, "A", 1, &conversion) == 1 && wide[0] == L'A',
          "restartable C-locale conversion");
    check(mbrtowc(wide, "\200", 1, &conversion) == size_t(-1) && errno == EILSEQ &&
              wcrtomb(narrow, wchar_t(0x100), &conversion) == size_t(-1) && errno == EILSEQ,
          "C-locale invalid sequences rejected");
    const char* text = "abc";
    check(mbsrtowcs(nullptr, &text, 0, &conversion) == 3 && !strcmp(text, "abc"),
          "wide sizing leaves source cursor");
    check(mbsrtowcs(wide, &text, 2, &conversion) == 2 && !strcmp(text, "c"),
          "bounded wide conversion cursor");
    check(mbsrtowcs(wide + 2, &text, 6, &conversion) == 1 && !text && !wcscmp(wide, L"abc"),
          "wide terminator closes cursor");
    check(wcstombs(narrow, wide, sizeof(narrow)) == 3 && !strcmp(narrow, "abc") &&
              wcswidth(wide, 8) == 3 && wcwidth(L'\n') == -1 && wcwidth(0) == 0,
          "wide roundtrip and C-locale width");
    check(isnan(NAN) && isinf(INFINITY) && signbit(-0.0) && fpclassify(0.0) == FP_ZERO &&
              !isunordered(1.0, 2.0) && isunordered(NAN, 1.0),
          "floating classification");
    check(isascii(127) && !isascii(-1) && !isascii(128) && toascii(0xff) == 127,
          "legacy ASCII range helpers");
    double integer;
    double (*split)(double, double*) = modf;
    check(split(-1.75, &integer) == -0.75 && integer == -1 &&
              signbit(split(-2.0, &integer)) && integer == -2 &&
              signbit(split(-0.25, &integer)) && signbit(integer) && integer == 0 &&
              !split(INFINITY, &integer) && isinf(integer) &&
              isnan(split(NAN, &integer)) && isnan(integer), "fractional decomposition");
    check(iswalpha(L'A') && iswspace(L'\n') && !iswalpha(WEOF) && !iswprint(0x100) &&
              iswctype(L'7', wctype("digit")) && !wctype("unknown") &&
              towctrans(L'a', wctrans("toupper")) == L'A' && towlower(WEOF) == WEOF,
          "C-locale wide classification and named transforms");
    const long physical = sysconf(_SC_PHYS_PAGES), available = sysconf(_SC_AVPHYS_PAGES);
    check(physical > 0 && available >= 0 && available <= physical,
          "managed/free physical page observations");
    timeval wall;
    timespec before, after;
    check(!clock_gettime(CLOCK_REALTIME, &before) && !gettimeofday(&wall, nullptr) &&
              !clock_gettime(CLOCK_REALTIME, &after) && wall.tv_sec >= before.tv_sec &&
              wall.tv_sec <= after.tv_sec && wall.tv_usec >= 0 && wall.tv_usec < 1000000,
          "gettimeofday samples native wall clock");
    check(getdtablesize() == sysconf(_SC_OPEN_MAX) && abs(-7) == 7 && labs(-11) == 11 &&
              llabs(-13) == 13,
          "portable scalar interfaces");
    setpwent();
    check(getpwent() && !getpwent(), "bootstrap passwd enumeration");
    endpwent();
    check(!getpwent(), "passwd enumeration closure");
    setgrent();
    check(getgrent() && !getgrent(), "bootstrap group enumeration");
    endgrent();
    check(!getgrent(), "group enumeration closure");
    char tokenize[] = "a,,b";
    check(!strcmp(strtok(tokenize, ","), "a") && !strcmp(strtok(nullptr, ","), "b") &&
              !strtok(nullptr, ","),
          "thread-private legacy token cursor");
    check(getprogname() && *getprogname(), "program basename startup");
    static_assert(sizeof(timeval) == 16 && sizeof(time_t) == 8);
    path_checks();
    char* cwd = getcwd(nullptr, 0);
    check(cwd && !strcmp(cwd, "/"), "allocated cwd");
    free(cwd);
    check(!getcwd(nullptr, 1) && errno == ERANGE, "allocated cwd short buffer");

    char overlap[] = "abcdef";
    bcopy(overlap, overlap + 1, 5);
    check(!memcmp(overlap, "aabcde", 6), "bcopy overlap");
    bzero(overlap + 1, 4);
    check(overlap[0] == 'a' && overlap[1] == 0 && overlap[4] == 0 && overlap[5] == 'e',
          "bzero bounds");
    static_assert(SIGINT == TU_SIGINT && SIGCHLD == TU_SIGCHLD && SIGABRT == TU_SIGABRT);
    auto* account = getpwuid(0);
    const char* expected_shell = TUNIX_BASH ? "/bin/bash" : "/bin/sh";
    check(account && !strcmp(account->pw_name, "root") && !strcmp(account->pw_passwd, "!") &&
              !strcmp(account->pw_dir, "/") && !strcmp(account->pw_shell, expected_shell),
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

    struct sigaction action{};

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

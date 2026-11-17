#include "login.hpp"
#include "storage.hpp"
#include "../services/user/client.hpp"
#include <tunix/login.h>
#include <tunix/terminal_service.h>
#include <tunix/process_info.h>
#include <tunix.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/wait.h>

namespace login {
namespace {
uint64_t now() {
    timespec value{};
    clock_gettime(CLOCK_MONOTONIC, &value);
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

int policy(bool& autologin) {
    int fd = open("/etc/login.conf", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
        struct stat info{};
        const bool legacy = stat("/etc/passwd", &info) && errno == ENOENT &&
                            stat("/etc/group", &info) && errno == ENOENT &&
                            stat("/etc/shadow", &info) && errno == ENOENT;
        if (!legacy) {
            autologin = false;
            return 0; // Missing policy never unlocks an existing account installation.
        }
        fd = open("/etc/login.conf", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        constexpr char text[] = "mode=autologin\n";
        if (fd < 0)
            return errno;
        int error = write(fd, text, sizeof(text) - 1) == sizeof(text) - 1 && !fsync(fd) ? 0 : errno;
        close(fd);
        if (error)
            return error;
        autologin = true; // Preserve the old root-console policy once, explicitly.
        return 0;
    }
    if (fd < 0)
        return errno;
    struct stat info{};
    char text[128]{};
    const auto bytes = read(fd, text, sizeof(text) - 1);
    int error = fstat(fd, &info) ? errno : 0;
    close(fd);
    if (error)
        return error;
    if (!S_ISREG(info.st_mode) || info.st_uid || (info.st_mode & 0022) || bytes <= 0 ||
        bytes == sizeof(text) - 1)
        return EINVAL;
    if (!strcmp(text, "mode=autologin\n")) {
        autologin = true;
        return 0;
    }
    if (!strcmp(text, "mode=firstboot\n") || !strcmp(text, "mode=login\n")) {
        autologin = false;
        return 0;
    }
    return EINVAL;
}

[[noreturn]] void worker(int scope, int nic, int compatibility, bool autologin, unsigned index, int storage) {
    // Duplicate all inputs before closing or renumbering: source numbers may
    // overlap the destination layout. Only connect-only directories survive.
    const int sources[]{nic, compatibility, scope, storage};
    int saved[4]{-1, -1, -1, -1};
    for (unsigned i = 0; i < 4; ++i)
        if (sources[i] >= 0 && (saved[i] = fcntl(sources[i], F_DUPFD_CLOEXEC, 32)) < 0)
            _exit(1);
    char device[] = "/dev/tty0";
    device[8] += index;
    const int terminal = open(device, O_RDWR | O_NOCTTY);
    if (terminal < 0 || setsid() != getpid() || ioctl(terminal, TU_TIOCSCTTY, 0))
        _exit(1);
    for (int fd = 0; fd < 3; ++fd)
        if (dup2(terminal, fd) != fd)
            _exit(1);
    for (int fd = 3; fd < TU_OPEN_MAX; ++fd)
        if (fd != saved[0] && fd != saved[1] && fd != saved[2] && fd != saved[3])
            close(fd);
    for (unsigned i = 0; i < 4; ++i)
        if (saved[i] >= 0 &&
            (dup2(saved[i], int(i + 3)) != int(i + 3) || fcntl(int(i + 3), F_SETFD, 0)))
            _exit(1);
    for (int fd : saved)
        if (fd >= 0)
            close(fd);
    char path[] = "PATH=/usr/bin:/bin:/usr/sbin:/sbin:/recovery/bin", term[] = "TERM=tunix";
    char users[] = "TUNIX_USER_FD=5", ethernet[] = "TUNIX_ETHERNET_FD=3",
         compat[] = "TUNIX_COMPAT_FD=4", disk[] = "TUNIX_STORAGE_FD=6";
    char* environment[7]{path, term, users, nullptr, nullptr, nullptr, nullptr};
    unsigned count = 3;
    if (nic >= 0)
        environment[count++] = ethernet;
    if (compatibility >= 0)
        environment[count++] = compat;
    if (storage >= 0)
        environment[count++] = disk;
    char name[] = "login", option[] = "--autologin=root";
    char* arguments[]{name, autologin ? option : nullptr, nullptr};
    execve("/usr/bin/login", arguments, environment);
    if (errno == ENOENT)
        execve("/recovery/usr/bin/login", arguments, environment);
    perror("init login exec");
    _exit(1);
}
}

bool Manager::start(int nic, int compatibility) {
    managed_ = true;
    nic_ = nic;
    compatibility_ = compatibility;
    const int error = policy(autologin_);
    if (error) {
        printf("init: invalid login policy error=%d; authenticated console waiting\n", error);
        return true;
    }
    configured_ = true;
    tick();
    return true;
}

void Manager::spawn(unsigned index) {
    auto& console = consoles_[index];
    if (!running_ || console.child >= 0 || now() < console.retry)
        return;
    console.child = fork();
    if (!console.child)
        worker(users_.scope(), nic_, compatibility_, autologin_, index, storage_running_ ? storage_.scope() : -1);
    if (console.child < 0) {
        console.retry = now() + 1000000000;
        perror("init login fork");
        return;
    }
    struct tunix_process_query query{};
    query.version = TU_PROCESS_INFO_VERSION;
    query.bytes = sizeof(query);
    query.pid = console.child;
    if (!tunix_process_query(&query) && query.count == 1)
        console.incarnation = query.records[0].incarnation;
    else {
        // Never supervise/restore a reused PID without its exact identity.
        console.incarnation = 0;
        kill(console.child, SIGKILL);
    }
}

void Manager::retire(uint64_t identity) {
    if (!running_ || !identity)
        return;
    service::users::Client client;
    if (client.connect(users_.scope()))
        return;
    tunix_user_request request{};
    request.operation = TU_USER_SESSION_CLOSE;
    request.session_record.identity = identity;
    tunix_user_reply reply{};
    if (client.call(request, reply) || (reply.error && reply.error != ENOENT))
        printf("init: login roster retirement deferred\n");
}

void Manager::restore(unsigned index) {
    auto& console = consoles_[index];
    if (console.child < 0 || !console.incarnation)
        return;
    tunix_login_query query{};
    query.version = TUNIX_LOGIN_VERSION;
    query.size = sizeof(query);
    query.pid = console.child;
    query.process = console.incarnation;
    if (tunix_login_inspect(&query) || !query.login.identity)
        return;
    service::users::Client client;
    if (client.connect(users_.scope()))
        return;
    tunix_user_request request{};
    request.operation = TU_USER_SESSION_RESTORE;
    request.session_record = {query.login.identity,
                              query.login.terminal,
                              query.login.generation,
                              0,
                              console.child,
                              query.login.uid,
                              {},
                              {},
                              {}};
    strcpy(request.session_record.name, query.login.name);
    strcpy(request.session_record.terminal_name, "tty0");
    request.session_record.terminal_name[3] += index;
    tunix_user_reply reply{};
    if (client.call(request, reply) || reply.error)
        printf("init: live login roster restoration failed\n");
}

void Manager::collected(int pid, int status) {
    if (!managed_)
        return;
    if (storage_.collected(pid, status)) {
        storage_running_ = false;
        storage_retry_ = now() + 1000000000;
        printf("init: storage broker exited; issued descriptors remain scoped\n");
    }
    if (users_.collected(pid, status)) {
        if (storage_running_) storage_.stop();
        storage_running_ = false;
        storage_attempts_ = 0;
        running_ = false;
        retry_ = now() + 1000000000;
        printf("init: account service exited; existing sessions remain active\n");
    }
    for (auto& console : consoles_) {
        if (pid != console.child)
            continue;
        retire(console.incarnation);
        console.child = -1;
        console.incarnation = 0;
        console.retry = now() + 1000000000;
        printf(WIFEXITED(status) && !WEXITSTATUS(status)
                   ? "init: interactive shell exited cleanly\n"
                   : "init: login worker exited; starting a fresh prompt\n");
    }
}

void Manager::tick() {
    if (!managed_ || !configured_ || now() < retry_)
        return;
    if (!running_) {
        if (attempts_ == 3)
            return;
        ++attempts_;
        if (users_.start(10000)) {
            printf("init: account service startup failed error=%d attempt=%u\n", errno, attempts_);
            retry_ = now() + 5000000000;
            return;
        }
        running_ = true;
        for (unsigned i = 0; i < TU_TERMINAL_VT_COUNT; ++i)
            restore(i);
        printf("init: signed account service ready; %s\n",
               autologin_ ? "explicit root autologin" : "authenticated login");
    }
    if (!storage_running_ && storage_attempts_ < 3 && now() >= storage_retry_) {
        ++storage_attempts_;
        int error = storage_.start(10000, users_.scope()) ? errno : storage_boot::enroll(storage_.scope());
        if (error) {
            storage_.stop();
            storage_retry_ = now() + 5000000000;
            printf("init: storage broker startup failed error=%d attempt=%u\n", error, storage_attempts_);
        } else {
            storage_running_ = true;
            printf("init: signed storage broker ready; scoped kernel IO\n");
        }
    }
    // Control-plane discovery shares init's existing maintenance cadence. No
    // per-byte RPC, new polling thread or permanent per-VT worker is introduced.
    const long visited = tunix_terminal_service(TU_TERMINAL_VT_VISITED, nullptr);
    if (visited > 0)
        for (unsigned i = 0; i < TU_TERMINAL_VT_COUNT; ++i)
            if (visited & (1u << i))
                spawn(i);
}
}

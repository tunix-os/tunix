// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "login.hpp"
#include "storage.hpp"
#include "shutdown.hpp"
#include "../services/user/client.hpp"
#include <tunix/login.h>
#include <tunix/greeter.h>
#include <tunix/seat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <tunix/terminal_service.h>
#include <tunix/process_info.h>
#include <tunix.h>
#include <fcntl.h>
#include <new>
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

int policy(bool& autologin, bool& graphical) {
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
    graphical = !strcmp(text, "mode=graphical\n");
    if (graphical || !strcmp(text, "mode=firstboot\n") || !strcmp(text, "mode=login\n")) {
        autologin = false;
        return 0;
    }
    return EINVAL;
}

[[noreturn]] void worker(int scope, int nic, int compatibility, bool autologin, unsigned index,
                         int storage, int admission, int greeter, int dialog) {
    // Duplicate all inputs before closing or renumbering: source numbers may
    // overlap the destination layout. Only connect-only directories survive.
    const int sources[]{nic, compatibility, scope, storage, admission, greeter, dialog};
    int saved[7]{-1, -1, -1, -1, -1, -1, -1};
    for (unsigned i = 0; i < 7; ++i)
        if (sources[i] >= 0 && (saved[i] = fcntl(sources[i], F_DUPFD_CLOEXEC, 32)) < 0)
            _exit(1);
    char device[sizeof("/dev/tty62")] = "/dev/";
    tunix_terminal_vt_name(index, device + sizeof("/dev/") - 1);
    const int terminal = open(device, O_RDWR | O_NOCTTY);
    if (terminal < 0 || setsid() != getpid() || ioctl(terminal, TU_TIOCSCTTY, 0))
        _exit(1);
    for (int fd = 0; fd < 3; ++fd)
        if (dup2(terminal, fd) != fd)
            _exit(1);
    // F_DUPFD allocated saved handles in ascending order.
    unsigned first = 3;
    for (int fd : saved) {
        if (fd < 0)
            continue;
        if (first < unsigned(fd) && close_range(first, unsigned(fd - 1), 0))
            _exit(1);
        first = unsigned(fd) + 1;
    }
    if (close_range(first, UINT32_MAX, 0))
        _exit(1);
    for (unsigned i = 0; i < 7; ++i)
        if (saved[i] >= 0 &&
            (dup2(saved[i], int(i + 3)) != int(i + 3) || fcntl(int(i + 3), F_SETFD, 0)))
            _exit(1);
    for (int fd : saved)
        if (fd >= 0)
            close(fd);
    char path[] = "PATH=/usr/bin:/bin:/usr/sbin:/sbin:/recovery/bin", term[] = "TERM=tunix";
    char users[] = "TUNIX_USER_FD=5", ethernet[] = "TUNIX_ETHERNET_FD=3",
         compat[] = "TUNIX_COMPAT_FD=4", disk[] = "TUNIX_STORAGE_FD=6";
    char admitted[] = "TUNIX_LOGIN_NOTIFY_FD=7";
    char graphics[] = "TUNIX_GREETER_FD=8";
    char* environment[9]{path, term, users, admitted};
    unsigned count = 4;
    if (greeter >= 0)
        environment[count++] = graphics;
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
    const int error = policy(autologin_, graphical_);
    if (error) {
        printf("init: invalid login policy error=%d; authenticated console waiting\n", error);
        return true;
    }
    configured_ = true;
    tick();
    return true;
}

void Manager::stop() {
    storage_.request_stop();
    powerdown::child(storage_.pid(), false);
    users_.request_stop();
    powerdown::child(users_.pid(), false);
}

void Manager::spawn(unsigned index) {
    auto& console = *consoles_[index];
    if (!running_ || console.child >= 0 || console.closing || now() < console.retry)
        return;
    int endpoints[2];
    if (pipe2(endpoints, O_NONBLOCK | O_CLOEXEC)) {
        console.retry = now() + 1000000000;
        return;
    }
    // Connect before fork so display policy sees PID 1 as the immutable peer.
    // Each fresh login gets a new endpoint. Other VTs remain text consoles.
    static uint64_t serial;
    int greeter = -1, dialog = -1;
    if (graphical_ && index == 0 && !console.text_once && serial != UINT64_MAX) {
        ++serial;
        auto connect_endpoint = [](uint64_t tag) {
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            strcpy(address.sun_path, TUNIX_DISPLAY_CONTROL_PATH);
            const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
            if (fd < 0)
                return -1;
            const tunix_greeter_endpoint hello{serial, tag};
            if (!connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) &&
                send(fd, &hello, sizeof(hello), MSG_NOSIGNAL) == sizeof(hello))
                return fd;
            close(fd);
            return -1;
        };
        greeter = connect_endpoint(TU_GREETER_POLICY);
        if (greeter >= 0 && (dialog = connect_endpoint(TU_GREETER_DIALOG)) < 0) {
            close(greeter);
            greeter = -1;
        }
    }
    console.greeter_attempt = greeter >= 0;
    console.text_once = false;
    console.child = fork();
    if (!console.child)
        worker(users_.scope(), nic_, compatibility_, autologin_, index,
               storage_running_ ? storage_.scope() : -1, endpoints[1], greeter, dialog);
    if (dialog >= 0)
        close(dialog);
    if (greeter >= 0)
        close(greeter);
    close(endpoints[1]);
    if (console.child < 0) {
        close(endpoints[0]);
        console.retry = now() + 1000000000;
        perror("init login fork");
        return;
    }
    console.admission = endpoints[0];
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

void Manager::reconcile(Console& console) {
    if (!running_ || now() < console.reconcile_after)
        return;
    tunix_user_request request{};
    if (console.closing) {
        request.operation = TU_USER_SESSION_CLOSE;
        request.session_record.identity = console.closing;
    } else if (console.restore_pending && console.child >= 0) {
        // The worker writes a single record after admission, then closes the
        // pipe before handing control to the shell. This also covers a provider
        // dying between SESSION_OPEN and the worker's next instruction.
        if (!console.admitted.identity) {
            if (console.admission < 0)
                return;
            tunix_user_session record{};
            const auto bytes = read(console.admission, &record, sizeof(record));
            if (bytes < 0 && (errno == EINTR || errno == EAGAIN)) {
                console.reconcile_after = now() + 1000000000;
                return;
            }
            close(console.admission);
            console.admission = -1;
            if (bytes != sizeof(record) || record.identity != console.incarnation ||
                record.pid != console.child) {
                console.restore_pending = false;
                return;
            }
            console.admitted = record;
        }
        request.operation = TU_USER_SESSION_RESTORE;
        request.session_record = console.admitted;
    } else {
        return;
    }
    service::users::Client client;
    tunix_user_reply reply{};
    if (client.connect(users_.scope(), 100) || client.call(request, reply, 100) ||
        (reply.error && !(console.closing && reply.error == ENOENT))) {
        console.reconcile_after = now() + 1000000000;
        return;
    }
    console.closing = 0;
    console.restore_pending = false;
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
        if (storage_running_)
            storage_.stop();
        storage_running_ = false;
        storage_attempts_ = 0;
        running_ = false;
        retry_ = now() + 1000000000;
        printf("init: account service exited; existing sessions remain active\n");
    }
    for (auto* entry : consoles_) {
        if (!entry || pid != entry->child)
            continue;
        auto& console = *entry;
        // A failed or dismissed greeter yields one full text login. A
        // successful graphical logout starts a fresh greeter on this VT.
        console.text_once = console.greeter_attempt && (!WIFEXITED(status) || WEXITSTATUS(status));
        console.closing = console.incarnation;
        console.reconcile_after = 0;
        console.admitted = {};
        console.restore_pending = false;
        if (console.admission >= 0)
            close(console.admission);
        console.admission = -1;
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
    constexpr uint64_t healthy_interval = 60000000000ull;
    if (running_ && now() - started_ >= healthy_interval)
        attempts_ = 0;
    if (storage_running_ && now() - storage_started_ >= healthy_interval)
        storage_attempts_ = 0;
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
        started_ = now();
        for (auto* console : consoles_)
            if (console)
                console->restore_pending = console->child >= 0;
        printf("init: signed account service ready; %s\n",
               autologin_ ? "explicit root autologin" : "authenticated login");
    }
    if (!storage_running_ && storage_attempts_ < 3 && now() >= storage_retry_) {
        ++storage_attempts_;
        int error =
            storage_.start(10000, users_.scope()) ? errno : storage_boot::enroll(storage_.scope());
        if (error) {
            storage_.stop();
            storage_retry_ = now() + 5000000000;
            printf("init: storage broker startup failed error=%d attempt=%u\n", error,
                   storage_attempts_);
        } else {
            storage_started_ = now();
            storage_running_ = true;
            printf("init: signed storage broker ready; scoped kernel IO\n");
        }
    }
    // Control-plane discovery shares init's existing maintenance cadence. No
    // per-byte RPC, new polling thread or permanent per-VT worker is introduced.
    const long visited = tunix_terminal_service(TU_TERMINAL_VT_VISITED, nullptr);
    if (visited > 0) {
        for (auto pending = uint64_t(visited); pending; pending &= pending - 1) {
            const unsigned index = __builtin_ctzll(pending);
            auto*& console = consoles_[index];
            if (!console) {
                auto* storage = malloc(sizeof(Console));
                if (!storage)
                    continue;
                console = new (storage) Console{};
            }
            reconcile(*console);
            spawn(index);
        }
    }
}
}

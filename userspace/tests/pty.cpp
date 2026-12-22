// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pty.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <tunix/pty.h>
#include <tunix/terminal_direct.h>
#include <tunix/capability.h>
#include <tunix/mount_namespace.h>
#include <tunix/sysctl.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool value, const char* text) {
    if (value)
        return;
    dprintf(2, "pty: FAILED %s errno=%d\n", text, errno);
    _exit(94);
}

void raw(int fd) {
    termios t{};
    check(!tcgetattr(fd, &t), "get settings");
    cfmakeraw(&t);
    check(!tcsetattr(fd, TCSANOW, &t), "raw settings");
}

uint64_t pair_setting(const char* name, const uint64_t* setting = nullptr) {
    tunix_sysctl_request query{};
    query.version = TUNIX_SYSCTL_VERSION;
    query.bytes = sizeof(query);
    query.operation = setting ? TU_SYSCTL_WRITE : TU_SYSCTL_READ;
    query.value = setting ? *setting : 0;
    strcpy(query.name, name);
    check(!tunix_sysctl(&query), "PTY admission sysctl");
    return query.value;
}

void pair_capacity() {
    constexpr size_t count = 320;
    int masters[count], slaves[count];
    // Previous endpoint tests may still be handing their pairs to the worker.
    for (unsigned attempt = 0; pair_setting("kernel.pty.nr"); ++attempt) {
        check(attempt < 500, "previous PTYs retired");
        const timespec delay{0, 10000000};
        nanosleep(&delay, nullptr);
    }
    const auto prior_limit = pair_setting("kernel.pty.max");
    check(prior_limit >= count, "default supports large PTY population");
    for (size_t i = 0; i < count; ++i)
        check(!openpty(&masters[i], &slaves[i], nullptr, nullptr, nullptr),
              "allocate more than the former system and creator limits");
    check(pair_setting("kernel.pty.nr") == count, "all PTY pairs retained simultaneously");

    // Inspect the end of one status page and the start of the next, with old
    // and newest slabs still active. Distinct markers catch status aliasing.
    constexpr size_t samples[]{0, 63, 64, 255, 256, count - 1};
    for (auto i : samples) {
        raw(slaves[i]);
        const char sent = char('a' + i % 26);
        check(write(slaves[i], &sent, 1) == 1, "PTY across status pages");
    }
    for (auto i : samples) {
        pollfd event{masters[i], POLLIN, 0};
        char received;
        check(poll(&event, 1, 2000) == 1 && (event.revents & POLLIN) &&
                  read(masters[i], &received, 1) == 1 && received == char('a' + i % 26),
              "isolated readiness and output across status pages");
    }

    const uint64_t lowered = count - 1;
    check(pair_setting("kernel.pty.max", &lowered) == lowered &&
              posix_openpt(O_RDWR | O_NOCTTY) == -1 && errno == ENOSPC &&
              pair_setting("kernel.pty.nr") == count,
          "lowering the live limit refuses new pairs without invalidating existing ones");
    check(pair_setting("kernel.pty.max", &prior_limit) == prior_limit, "restore PTY policy");
    for (size_t i = 0; i < count; ++i) {
        close(slaves[i]);
        close(masters[i]);
    }
    for (unsigned attempt = 0; pair_setting("kernel.pty.nr"); ++attempt) {
        check(attempt < 500, "all scaled PTYs retired");
        const timespec delay{0, 10000000};
        nanosleep(&delay, nullptr);
    }
    int recycled_master, recycled_slave;
    check(!openpty(&recycled_master, &recycled_slave, nullptr, nullptr, nullptr),
          "retired status record reusable");
    close(recycled_slave);
    close(recycled_master);
    constexpr char passed[] =
        "pty: 320 live pairs, status page growth, tunable admission and retirement passed\n";
    write(1, passed, sizeof(passed) - 1);
}

volatile sig_atomic_t interrupted = 0, seen_signals = 0;

void interrupt(int) {
    interrupted = 1;
}

void observe(int signo) {
    seen_signals = seen_signals | (signo == SIGWINCH ? 1 : signo == SIGHUP ? 2 : 4);
}

void marker(int fd, const char* expected) {
    char byte, transcript[256]{};
    unsigned used = 0;
    const char* next = expected;
    while (*next) {
        pollfd event{fd, POLLIN, 0};
        const auto result = poll(&event, 1, 3000);
        if (result != 1 || !(event.revents & POLLIN))
            dprintf(2, "pty: waiting for %s revents=%x got=[%s]\n", expected,
                    unsigned(event.revents), transcript);
        check(result == 1 && (event.revents & POLLIN), "marker readiness");
        check(read(fd, &byte, 1) == 1, "marker read");
        if (used < sizeof(transcript) - 1)
            transcript[used++] = byte;
        next = byte == *next ? next + 1 : expected;
    }
}

void reap(pid_t child) {
    int status;
    pid_t result;
    do {
        result = waitpid(child, &status, 0);
    } while (result < 0 && errno == EINTR);
    check(result == child && WIFEXITED(status) && !WEXITSTATUS(status), "child status");
}

void transfer() {
    int master, slave, sockets[2];
    check(!openpty(&master, &slave, nullptr, nullptr, nullptr) &&
              !socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sockets),
          "transfer setup");
    raw(slave);
    uint64_t rights;
    check(!tunix_fd_rights_get(master, &rights) &&
              !tunix_fd_rights_limit(master, rights & ~uint64_t(TU_RIGHT_PTY_PEER)),
          "transfer attenuation");
    char byte = 'q';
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
    memcpy(CMSG_DATA(header), &master, sizeof(master));
    check(sendmsg(sockets[0], &message, 0) == 1, "queue PTY owner");
    close(master);
    check(write(slave, "t", 1) == 1, "queued master keeps peer alive");
    check(recvmsg(sockets[1], &message, MSG_PEEK) == 1, "peek owner");
    memcpy(&master, CMSG_DATA(CMSG_FIRSTHDR(&message)), sizeof(master));
    check(read(master, &byte, 1) == 1 && byte == 't', "peeked master data");
    close(master);
    check(write(slave, "u", 1) == 1, "peek close preserves queued owner");
    auto faulty = message;
    faulty.msg_control = reinterpret_cast<void*>(1);
    check(recvmsg(sockets[1], &faulty, 0) == -1 && errno == EFAULT,
          "failed receive keeps queued owner");
    check(recvmsg(sockets[1], &message, 0) == 1, "receive owner after sender close");
    memcpy(&master, CMSG_DATA(CMSG_FIRSTHDR(&message)), sizeof(master));
    check(read(master, &byte, 1) == 1 && byte == 'u', "received master data");
    check(ioctl(master, TU_PTY_OPEN_PEER, O_RDWR | O_NOCTTY) == -1 && errno == EPERM,
          "transfer preserves peer attenuation");
    close(master);
    check(read(slave, &byte, 1) == 0, "received owner final close");
    close(slave);
    close(sockets[0]);
    close(sockets[1]);

    check(!openpty(&master, &slave, nullptr, nullptr, nullptr) &&
              !socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sockets),
          "discard setup");
    memcpy(CMSG_DATA(CMSG_FIRSTHDR(&message)), &master, sizeof(master));
    check(sendmsg(sockets[0], &message, 0) == 1, "queue discard owner");
    close(master);
    close(sockets[1]); // Unread ancillary disposal is the final owner.
    check(read(slave, &byte, 1) == 0, "discarded queued owner hangs up peer");
    close(slave);
    close(sockets[0]);
}

void drain_tail() {
    int master, slave;
    check(!openpty(&master, &slave, nullptr, nullptr, nullptr), "tail pair");
    raw(slave);
    tunix_terminal_message enrollment{};
    enrollment.argument = master;
    check(!tunix_terminal_service(TU_TERMINAL_ENROLL, &enrollment), "tail master binding");
    auto* control = reinterpret_cast<const tunix_terminal_control_page*>(enrollment.token);
    const auto writer = fork();
    check(writer >= 0, "tail writer");
    if (!writer) {
        close(master);
        unsigned char bytes[256];
        for (unsigned i = 0; i < sizeof(bytes); ++i)
            bytes[i] = uint8_t(i);
        for (unsigned i = 0; i < 256; ++i)
            check(write(slave, bytes, sizeof(bytes)) == sizeof(bytes), "tail write");
        close(slave);
        _exit(0);
    }
    close(slave);
    unsigned total = 0;
    unsigned char bytes[256];
    for (;;) {
        const auto count = read(master, bytes, sizeof(bytes));
        if (count < 0) {
            check(errno == EIO, "tail final EIO");
            break;
        }
        check(count > 0, "tail progress");
        for (unsigned i = 0; i < unsigned(count); ++i)
            check(bytes[i] == uint8_t(total + i), "tail byte order");
        total += unsigned(count);
    }
    check(total == 65536 && control->open,
          "last slave preserves master and drains all accepted output");
    reap(writer);
    close(master);
    check(!control->open, "master final close retires tail binding");
}

void close_waits() {
    for (unsigned side = 0; side < 2; ++side) {
        int master, slave, ready[2];
        check(!openpty(&master, &slave, nullptr, nullptr, nullptr) && !pipe(ready),
              "close-wait setup");
        const auto child = fork();
        check(child >= 0, "close-wait fork");
        if (!child) {
            close(ready[0]);
            close(side ? master : slave);
            check(write(ready[1], "r", 1) == 1, "close-wait ready");
            char byte;
            const auto result = read(side ? slave : master, &byte, 1);
            check(side ? result == 0 : result == -1 && errno == EIO, "blocked peer close result");
            _exit(0);
        }
        close(ready[1]);
        char byte;
        check(read(ready[0], &byte, 1) == 1, "close-wait admission");
        close(master);
        close(slave);
        close(ready[0]);
        reap(child);
    }
}

void shared_roundtrips() {
    const auto child = fork();
    check(child >= 0, "roundtrip fork");
    if (!child) {
        int master, slave;
        signal(SIGHUP, SIG_IGN);
        check(setsid() == getpid() && !openpty(&master, &slave, nullptr, nullptr, nullptr) &&
                  !ioctl(slave, TIOCSCTTY, 0),
              "roundtrip controlling pair");
        raw(slave);
        char input[256], output[256];
        memset(input, 'r', sizeof(input));
        check(write(master, input, sizeof(input)) == sizeof(input) &&
                  read(slave, output, sizeof(output)) == sizeof(output),
              "warm shared endpoints");
        tunix_service_binding binding{
            1, sizeof(binding), TU_INTERFACE_TERMINAL, 0, master, 0, 0, 0, 0, 0};
        check(!tunix_service_binding_control(TU_BINDING_ENROLL, &binding), "inspect parked PTY");
        auto* control = reinterpret_cast<const tunix_terminal_control_page*>(binding.control);
        auto* response =
            reinterpret_cast<const tunix_terminal_response_page*>(control->response_address);
        for (unsigned i = 0; i < 500 && !__atomic_load_n(&response->owner_armed, __ATOMIC_ACQUIRE);
             ++i)
            usleep(1000);
        check(__atomic_load_n(&response->owner_armed, __ATOMIC_ACQUIRE), "idle direct owner armed");
        usleep(25000);
        check(write(master, "a", 1) == 1 && read(slave, output, 1) == 1 && output[0] == 'a',
              "first byte wakes an idle PTY");
        tunix_terminal_direct_stats before{}, after{};
        timespec start{}, finish{};
        tunix_terminal_direct_statistics(&before);
        check(!clock_gettime(CLOCK_MONOTONIC, &start), "roundtrip clock start");
        for (unsigned i = 0; i < 1000; ++i)
            check(write(master, input, sizeof(input)) == sizeof(input) &&
                      read(slave, output, sizeof(output)) == sizeof(output) &&
                      !memcmp(input, output, sizeof(input)),
                  "shared roundtrip data");
        check(!clock_gettime(CLOCK_MONOTONIC, &finish), "roundtrip clock finish");
        tunix_terminal_direct_statistics(&after);
        check(after.completed >= before.completed + 2000, "both directions stay shared");
        const auto elapsed =
            (finish.tv_sec - start.tv_sec) * 1000000000 + finish.tv_nsec - start.tv_nsec;
        dprintf(2, "pty: 1000 shared 256-byte roundtrips ns=%lld parks=%llu\n",
                static_cast<long long>(elapsed),
                static_cast<unsigned long long>(after.waits - before.waits));
        // Leave an exposed read unacknowledged. No client kicks after the
        // offer: the owner's lease deadline must restore readiness for byte 2.
        binding = {1, sizeof(binding), TU_INTERFACE_TERMINAL, 0, slave, 0, 0, 0, 0, 0};
        check(!tunix_service_binding_control(TU_BINDING_ENROLL, &binding), "borrow slave binding");
        control = reinterpret_cast<const tunix_terminal_control_page*>(binding.control);
        auto* request = reinterpret_cast<tunix_terminal_request_page*>(control->request_address);
        response = reinterpret_cast<const tunix_terminal_response_page*>(control->response_address);
        check(write(master, "xy", 2) == 2, "queue bytes for lease expiry");
        const auto sequence = __atomic_load_n(&request->sequence, __ATOMIC_RELAXED) + 1;
        request->operation = TU_TERMINAL_READ;
        request->size = 1;
        __atomic_store_n(&request->sequence, sequence, __ATOMIC_RELEASE);
        tunix_service_binding wait{
            1, sizeof(wait), TU_INTERFACE_TERMINAL, 0, -1, 0, control->identity, 0, sequence, 0};
        check(!tunix_service_binding_control(TU_BINDING_WAIT, &wait) &&
                  response->sequence == sequence && response->result == 1 &&
                  response->data[0] == 'x',
              "expose read without acknowledgement");
        pollfd readable{slave, POLLIN, 0};
        check(!poll(&readable, 1, 0) && poll(&readable, 1, 8000) == 1 &&
                  (readable.revents & POLLIN) && read(slave, output, 1) == 1 && output[0] == 'y',
              "idle PTY read lease expires and republishes remaining input");
        close(slave);
        close(master);
        _exit(0);
    }
    reap(child);
}

void jobs() {
    struct Hangup {
        ssize_t input, output;
        int read_error, write_error;
    } hangup{};

    int reports[2];
    check(!pipe(reports), "hangup reports");
    int master;
    const auto child = forkpty(&master, nullptr, nullptr, nullptr);
    check(child >= 0, "job-control forkpty");
    if (!child) {
        close(reports[0]);
        // Block before fork starts libc's helper: process-directed terminal
        // signals must remain pending for this thread's atomic sigsuspend,
        // rather than run on a helper between the flag test and suspension.
        sigset_t terminal_signals;
        sigemptyset(&terminal_signals);
        sigaddset(&terminal_signals, SIGINT);
        sigaddset(&terminal_signals, SIGWINCH);
        sigaddset(&terminal_signals, SIGHUP);
        sigaddset(&terminal_signals, SIGCONT);
        check(!sigprocmask(SIG_BLOCK, &terminal_signals, nullptr),
              "block terminal signals before helpers");
        signal(SIGTTOU, SIG_IGN);
        const auto background = fork();
        check(background >= 0, "background child");
        if (!background) {
            check(!setpgid(0, 0), "background group");
            char text[8];
            check(read(0, text, sizeof(text)) == 2 && !memcmp(text, "j\n", 2),
                  "foreground resumed read");
            _exit(0);
        }
        int status;
        check(waitpid(background, &status, WUNTRACED) == background && WIFSTOPPED(status) &&
                  WSTOPSIG(status) == SIGTTIN,
              "background read stops");
        check(!tcsetpgrp(0, background) && !kill(background, SIGCONT), "foreground handoff");
        check(write(1, "job-ready\n", 10) == 10, "job marker");
        reap(background);
        check(!tcsetpgrp(0, getpgrp()), "foreground restore");
        struct sigaction action{};
        action.sa_handler = interrupt;
        check(!sigaction(SIGINT, &action, nullptr), "interrupt handler");
        sigset_t blocked_interrupt, unblocked;
        sigemptyset(&blocked_interrupt);
        sigaddset(&blocked_interrupt, SIGINT);
        sigemptyset(&unblocked);
        check(!sigprocmask(SIG_BLOCK, &blocked_interrupt, nullptr),
              "block interrupt before marker");
        check(write(1, "int-ready\n", 10) == 10, "interrupt marker");
        alarm(3);
        while (!interrupted)
            sigsuspend(&unblocked);
        alarm(0);
        check(!sigprocmask(SIG_UNBLOCK, &blocked_interrupt, nullptr), "restore interrupt mask");
        char byte;
        action.sa_handler = observe;
        sigfillset(&action.sa_mask);
        check(!sigaction(SIGWINCH, &action, nullptr) && !sigaction(SIGHUP, &action, nullptr) &&
                  !sigaction(SIGCONT, &action, nullptr),
              "observation handlers");
        sigset_t wait, empty;
        sigemptyset(&empty);
        sigemptyset(&wait);
        sigaddset(&wait, SIGWINCH);
        check(!sigprocmask(SIG_BLOCK, &wait, nullptr), "block window signal");
        check(write(1, "size-ready\n", 11) == 11, "size marker");
        alarm(3);
        while (!(seen_signals & 1))
            sigsuspend(&empty);
        alarm(0);
        winsize size{};
        check(!ioctl(0, TIOCGWINSZ, &size) && size.ws_row == 41 && size.ws_col == 120,
              "window signal metadata");
        sigemptyset(&wait);
        sigaddset(&wait, SIGHUP);
        sigaddset(&wait, SIGCONT);
        check(!sigprocmask(SIG_BLOCK, &wait, nullptr), "block hangup signals");
        // The master may revoke a PTY write after its bytes reach the peer.
        // Synchronize the close on the report pipe to test completed hangup.
        check(write(reports[1], "r", 1) == 1, "hangup ready report");
        alarm(3);
        while ((seen_signals & 6) != 6)
            sigsuspend(&empty);
        alarm(0);
        hangup.input = read(0, &byte, 1);
        hangup.read_error = hangup.input < 0 ? errno : 0;
        hangup.output = write(1, "x", 1);
        hangup.write_error = hangup.output < 0 ? errno : 0;
        check(write(reports[1], &hangup, sizeof(hangup)) == sizeof(hangup), "hangup report");
        _exit(0);
    }
    close(reports[1]);
    tunix_terminal_message enrollment{};
    enrollment.argument = master;
    check(!tunix_terminal_service(TU_TERMINAL_ENROLL, &enrollment), "foreground master enrollment");
    auto* master_control = reinterpret_cast<const tunix_terminal_control_page*>(enrollment.token);
    marker(master, "job-ready\r\n");
    check(tcgetpgrp(master) > 0 && tcgetsid(master) == child, "master observes peer job identity");
    check(write(master, "j\n", 2) == 2, "resume foreground job input");
    marker(master, "int-ready\r\n");
    check(master_control->open, "slave foreground changes preserve master admission");
    check(write(master, "\3", 1) == 1, "deliver VINTR");
    marker(master, "size-ready\r\n");
    winsize size{41, 120, 0, 0};
    check(!ioctl(master, TIOCSWINSZ, &size), "resize peer");
    char ready;
    ssize_t report;
    do {
        report = read(reports[0], &ready, 1);
    } while (report < 0 && errno == EINTR);
    check(report == 1 && ready == 'r', "hangup ready report");
    close(master);
    do {
        report = read(reports[0], &hangup, sizeof(hangup));
    } while (report < 0 && errno == EINTR);
    if (report != sizeof(hangup)) {
        int status = 0;
        waitpid(child, &status, 0);
        dprintf(2, "pty: hangup child status=%x report=%ld\n", unsigned(status), long(report));
    }
    check(report == sizeof(hangup), "read hangup report");
    const bool clean = hangup.input == 0 && hangup.output == -1 && hangup.write_error == EIO;
    if (!clean)
        dprintf(2, "pty: hangup read=%ld errno=%d write=%ld errno=%d\n", long(hangup.input),
                hangup.read_error, long(hangup.output), hangup.write_error);
    check(clean, "clean peer hangup");
    close(reports[0]);
    reap(child);
}

}

static void run() {
    const auto unprivileged = fork();
    check(unprivileged >= 0, "unprivileged allocation fork");
    if (!unprivileged) {
        check(!setgroups(0, nullptr) && !setgid(1000) && !setuid(1000), "PTY user credentials");
        int master, slave;
        check(!openpty(&master, &slave, nullptr, nullptr, nullptr), "unprivileged openpty");
        struct stat metadata{};
        check(!fstat(slave, &metadata) && metadata.st_uid == 1000 && metadata.st_gid == 1000 &&
                  (metadata.st_mode & 0777) == 0600 && !fchmod(slave, 0640),
              "real UID/GID grant and owner mode");
        close(slave);
        close(master);
        _exit(0);
    }
    reap(unprivileged);
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    check(master >= 0, "allocate locked master");
    char name[32];
    check(!ptsname_r(master, name, sizeof(name)), "slave name");
    char tiny = 'x';
    check(ptsname_r(master, &tiny, 1) == ERANGE && tiny == 'x', "name failure preserves output");
    check(open(name, O_RDWR | O_NOCTTY) == -1 && errno == EIO, "locked slave refuses open");
    check(!grantpt(master) && !unlockpt(master), "grant unlock");
    int slave = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
    check(slave >= 0, "pathname slave open");
    struct stat st{};
    check(!fstat(slave, &st) && st.st_uid == getuid() && (st.st_mode & 0777) == 0600,
          "slave ownership");
    check(!fchmod(slave, 0620) && !fstat(slave, &st) && (st.st_mode & 0777) == 0620 &&
              !fchmod(slave, 0600),
          "slave metadata through VFS");
    const int namespace_copy = tunix_namespace_clone(TU_NS_CURRENT, TU_NS_ISOLATE);
    check(namespace_copy >= 0, "devpts namespace clone");
    const int namespace_child = fork();
    check(namespace_child >= 0, "devpts namespace child");
    if (!namespace_child) {
        check(!tunix_namespace_enter(namespace_copy), "enter cloned devpts view");
        const int peer = open(name, O_RDWR | O_NOCTTY);
        check(peer >= 0, "shared devpts backing in cloned namespace");
        struct stat other{};
        check(!fstat(peer, &other) && other.st_dev == st.st_dev && other.st_ino == st.st_ino,
              "devpts clone preserves pair identity");
        close(peer);
        _exit(0);
    }
    reap(namespace_child);
    close(namespace_copy);
    char buffer[64];
    check(write(master, "hello\n", 6) == 6, "canonical master input");
    check(read(slave, buffer, sizeof(buffer)) == 6 && !memcmp(buffer, "hello\n", 6),
          "canonical slave read");
    check(read(master, buffer, sizeof(buffer)) == 7 && !memcmp(buffer, "hello\r\n", 7),
          "echo returns to master");
    raw(slave);
    constexpr char binary[]{'a', 0, '\3', '\32', '\r', '\n', char(255)};
    check(write(master, binary, sizeof(binary)) == sizeof(binary), "binary master write");
    check(read(slave, buffer, sizeof(buffer)) == sizeof(binary) &&
              !memcmp(buffer, binary, sizeof(binary)),
          "binary slave read");
    check(write(slave, binary, sizeof(binary)) == sizeof(binary), "binary slave write");
    check(read(master, buffer, sizeof(buffer)) == sizeof(binary) &&
              !memcmp(buffer, binary, sizeof(binary)),
          "binary master read");
    termios immediate{};
    check(!tcgetattr(slave, &immediate), "immediate settings");
    immediate.c_cc[VMIN] = 0;
    check(!tcsetattr(slave, TCSANOW, &immediate) && read(slave, buffer, 1) == -1 && errno == EAGAIN,
          "nonblocking immediate read");
    check(!fcntl(slave, F_SETFL, 0) && read(slave, buffer, 1) == 0, "blocking immediate read");
    immediate.c_cc[VMIN] = 1;
    check(!tcsetattr(slave, TCSANOW, &immediate) && !fcntl(slave, F_SETFL, O_NONBLOCK),
          "restore raw input");
    check(write(master, "safe", 4) == 4, "copy fault input setup");
    check(tunix_syscall6(TU_READ, slave, 1, 4, 0, 0, 0) == -EFAULT, "mediated failed copyout");
    check(read(slave, buffer, 4) == 4 && !memcmp(buffer, "safe", 4),
          "failed copyout preserves input");
    check(write(slave, "safe", 4) == 4, "direct copy fault setup");
    check(read(master, reinterpret_cast<void*>(1), 4) == -1 && errno == EFAULT,
          "direct failed copyout");
    check(read(master, buffer, 4) == 4 && !memcmp(buffer, "safe", 4),
          "direct cancelled offer preserves bytes");
    unsigned queued = 0, drained = 0;
    memset(buffer, 'q', sizeof(buffer));
    while (queued < 32768) {
        const auto n = write(master, buffer, sizeof(buffer));
        if (n < 0) {
            check(errno == EAGAIN, "input backpressure error");
            break;
        }
        check(n > 0, "input backpressure progress");
        queued += unsigned(n);
    }
    check(queued && queued < 32768, "bounded input backpressure");
    while (drained < queued) {
        const auto n = read(slave, buffer, sizeof(buffer));
        check(n > 0, "drain backpressured input");
        drained += unsigned(n);
    }
    check(drained == queued, "backpressure preserves bytes");
    for (unsigned side = 0; side < 2; ++side) {
        const int flushes[]{TCIFLUSH, TCOFLUSH, TCIOFLUSH};
        for (int operation : flushes) {
            check(!tcflush(slave, TCIOFLUSH) && write(master, "in", 2) == 2 &&
                      write(slave, "out", 3) == 3 && !tcflush(side ? master : slave, operation),
                  "flush direction setup");
            const bool discard_input = operation != (side ? TCIFLUSH : TCOFLUSH);
            const bool discard_output = operation != (side ? TCOFLUSH : TCIFLUSH);
            const auto slave_result = read(slave, buffer, sizeof(buffer));
            check(discard_input ? slave_result == -1 && errno == EAGAIN
                                : slave_result == 2 && !memcmp(buffer, "in", 2),
                  "slave flush direction");
            const auto master_result = read(master, buffer, sizeof(buffer));
            check(discard_output ? master_result == -1 && errno == EAGAIN
                                 : master_result == 3 && !memcmp(buffer, "out", 3),
                  "master flush direction");
        }
    }
    for (unsigned keep = 0; keep < 2; ++keep) {
        termios signals{};
        check(!tcgetattr(slave, &signals), "signal flush settings");
        signals.c_lflag = ISIG | (keep ? NOFLSH : 0);
        check(!tcsetattr(slave, TCSANOW, &signals) && write(master, "in", 2) == 2 &&
                  write(slave, "out", 3) == 3 && write(master, "\3", 1) == 1,
              "signal flush setup");
        const auto input = read(slave, buffer, sizeof(buffer));
        check(keep ? input == 2 && !memcmp(buffer, "in", 2) : input == -1 && errno == EAGAIN,
              "NOFLSH input policy");
        const auto output = read(master, buffer, sizeof(buffer));
        check(keep ? output == 3 && !memcmp(buffer, "out", 3) : output == -1 && errno == EAGAIN,
              "NOFLSH output policy");
    }
    raw(slave);
    winsize size{43, 132, 0, 0}, got{};
    check(!ioctl(master, TIOCSWINSZ, &size) && !ioctl(slave, TIOCGWINSZ, &got) &&
              !memcmp(&size, &got, sizeof(size)),
          "window metadata");
    int second_master, second_slave;
    check(!openpty(&second_master, &second_slave, nullptr, nullptr, nullptr),
          "second independent pair");
    termios other{};
    check(!tcgetattr(second_slave, &other) && (other.c_lflag & ICANON), "independent termios");
    close(second_slave);
    close(second_master);
    check(write(slave, "tail", 4) == 4, "queued output before slave close");
    close(slave);
    check(read(master, buffer, sizeof(buffer)) == 4 && !memcmp(buffer, "tail", 4),
          "drain after last slave");
    check(read(master, buffer, sizeof(buffer)) == -1 && errno == EIO, "last slave EIO");
    slave = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
    check(slave >= 0 && read(master, buffer, 1) == -1 && errno == EAGAIN, "slave reopen");
    int duplicate = dup(master);
    close(master);
    check(write(slave, "d", 1) == 1 && read(duplicate, buffer, 1) == 1, "dup preserves master");
    close(duplicate);
    check(read(slave, buffer, 1) == 0 && write(slave, "x", 1) == -1 && errno == EIO,
          "master hangup");
    close(slave);
    check(!openpty(&master, &slave, nullptr, nullptr, nullptr), "peer derivation pair");
    uint64_t rights;
    check(!tunix_fd_rights_get(master, &rights) &&
              !tunix_fd_rights_limit(master, rights & ~uint64_t(TU_RIGHT_PTY_PEER)),
          "attenuate peer right");
    check(ioctl(master, TU_PTY_OPEN_PEER, O_RDWR | O_NOCTTY) == -1 && errno == EPERM &&
              grantpt(master) == -1 && errno == EPERM,
          "peer right enforced");
    close(slave);
    close(master);
    const auto confined = fork();
    check(confined >= 0, "confined peer fork");
    if (!confined) {
        int held, peer;
        check(!openpty(&held, &peer, nullptr, nullptr, nullptr), "delegated peer setup");
        close(peer);
        check(!tunix_cap_enter(), "capability entry");
        check(posix_openpt(O_RDWR | O_NOCTTY) == -1 && errno == EPERM, "no ambient PTY recovery");
        peer = ioctl(held, TU_PTY_OPEN_PEER, O_RDWR | O_NOCTTY);
        check(peer >= 0, "descriptor-relative peer survives confinement");
        close(peer);
        close(held);
        _exit(0);
    }
    reap(confined);
    int unrelated_master, unrelated_slave;
    check(!openpty(&unrelated_master, &unrelated_slave, nullptr, nullptr, nullptr),
          "unrelated pair");
    tunix_terminal_message unrelated{};
    unrelated.argument = unrelated_master;
    check(!tunix_terminal_service(TU_TERMINAL_ENROLL, &unrelated), "unrelated binding");
    auto* untouched = reinterpret_cast<const tunix_terminal_control_page*>(unrelated.token);
    transfer();
    close_waits();
    drain_tail();
    jobs();
    check(untouched->open, "foreground changes withdraw only their own terminal");
    close(unrelated_slave);
    close(unrelated_master);
    const auto child = forkpty(&master, nullptr, nullptr, nullptr);
    check(child >= 0, "forkpty");
    if (!child) {
        check(tcgetsid(0) == getsid(0) && tcgetpgrp(0) == getpgrp(), "controlling PTY");
        int alias = open("/dev/tty", O_RDWR | O_NOCTTY);
        check(alias >= 0, "controlling alias");
        tunix_terminal_direct_stats before{}, after{};
        tunix_terminal_direct_statistics(&before);
        check(write(alias, "child\n", 6) == 6, "child alias write");
        tunix_terminal_direct_statistics(&after);
        check(after.completed > before.completed, "slave shared fast path");
        char actual[32];
        check(!ttyname_r(alias, actual, sizeof(actual)) && !strncmp(actual, "/dev/pts/", 9),
              "controlling alias names actual slave");
        close(alias);
        _exit(0);
    }
    pollfd ready{master, POLLIN, 0};
    check(poll(&ready, 1, 3000) == 1 && (ready.revents & POLLIN), "forkpty poll");
    check(read(master, buffer, sizeof(buffer)) == 7 && !memcmp(buffer, "child\r\n", 7),
          "forkpty output");
    reap(child);
    close(master);
    // Keep more than 32 mappings active at once and exceed the former 128-region
    // VM budget in both the emulator and terminal provider. No fallback counts.
    int masters[48], slaves[48];
    const tunix_terminal_control_page* controls[48];
    tunix_terminal_direct_stats before{}, after{};
    tunix_terminal_direct_statistics(&before);
    for (unsigned i = 0; i < 48; ++i) {
        check(!openpty(&masters[i], &slaves[i], nullptr, nullptr, nullptr),
              "scale pair allocation");
        tunix_terminal_message enrollment{};
        enrollment.argument = masters[i];
        check(!tunix_terminal_service(TU_TERMINAL_ENROLL, &enrollment), "scale shared enrollment");
        controls[i] = reinterpret_cast<const tunix_terminal_control_page*>(enrollment.token);
        check(controls[i]->open && write(masters[i], "s", 1) == 1, "scale shared master write");
    }
    tunix_terminal_direct_statistics(&after);
    check(after.completed >= before.completed + 48, "all scaled writes use shared path");
    for (unsigned i = 0; i < 48; ++i) {
        check(controls[i]->open, "scaled bindings simultaneously live");
        close(slaves[i]);
        close(masters[i]);
        check(!controls[i]->open, "scaled controls close before FD release returns");
    }
    shared_roundtrips();
    pair_capacity();
    constexpr char passed[] =
        "pty: allocation, line discipline, raw I/O, rights and forkpty passed\n";
    write(1, passed, sizeof(passed) - 1);
}

extern "C" void pty_tests() {
    const auto child = fork();
    check(child >= 0, "test process");
    if (!child) {
        run();
        _exit(0);
    }
    reap(child);
}
#endif

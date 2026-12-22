// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdio.h>
#include <tunix.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <pthread.h>
#include <tunix/capability.h>
#if TUNIX_SELF_TESTS
namespace {
int hangup_report;
volatile int caught_terminal;

void catch_terminal(int) {
    caught_terminal = 1;
}

void hangup(int) {
    const char byte = 'h';
    write(hangup_report, &byte, 1);
}

void check(bool okay, const char* message) {
    if (okay)
        return;
    write(2, "terminal-control: FAILED ", 25);
    write(2, message, strlen(message));
    write(2, "\n", 1);
    _exit(95);
}

void reap(pid_t child) {
    int status;
    const auto result = waitpid(child, &status, 0);
    if (result != child || !WIFEXITED(status) || WEXITSTATUS(status))
        dprintf(2, "terminal-control: child=%d result=%d status=%x errno=%d\n", child, result,
                unsigned(status), errno);
    check(result == child && WIFEXITED(status) && !WEXITSTATUS(status), "reap");
}

void data_access_tests(int fd) {
    check(killpg(-1, 0) == -1 && errno == EINVAL, "negative killpg rejected");
    check(!killpg(0, 0) && !killpg(getpgrp(), 0), "killpg group selectors");
    winsize viewport{};
    check(!ioctl(fd, TIOCGWINSZ, &viewport) && viewport.ws_row >= 25 && viewport.ws_col >= 80 &&
              !viewport.ws_xpixel && !viewport.ws_ypixel,
          "service viewport");
    check(ioctl(fd, TIOCGWINSZ, nullptr) == -1 && errno == EFAULT, "viewport copyout validation");
    int nonterminal = open("/dev/null", O_RDONLY);
    check(nonterminal >= 0 && ioctl(nonterminal, TIOCGWINSZ, &viewport) == -1 && errno == ENOTTY,
          "viewport requires terminal");
    close(nonterminal);
    termios original{};
    check(!tcgetattr(fd, &original), "data settings snapshot");
    auto raw = original;
    raw.c_lflag = 0;
    raw.c_cc[VMIN] = 0;
    check(!tcsetattr(fd, TCSANOW, &raw), "data immediate input");
    auto job = fork();
    check(job >= 0, "background read fork");
    if (!job) {
        check(!setpgid(0, 0), "background read group");
        check(!ioctl(fd, TIOCGWINSZ, &viewport), "background viewport query");
        char byte;
        // Even an empty immediate-mode read must perform foreground admission.
        check(read(fd, &byte, 1) == 0, "foreground resumed read");
        _exit(0);
    }
    int status;
    check(waitpid(job, &status, WUNTRACED) == job && WIFSTOPPED(status) &&
              WSTOPSIG(status) == SIGTTIN,
          "background read stops");
    check(!tcsetpgrp(fd, job) && !kill(job, SIGCONT), "foreground read resume");
    reap(job);
    auto previous = signal(SIGTTOU, SIG_IGN);
    check(!tcsetpgrp(fd, getpgrp()), "foreground read reclaim");
    signal(SIGTTOU, previous);

    job = fork();
    check(job >= 0, "ignored TTIN fork");
    if (!job) {
        check(!setpgid(0, 0), "ignored TTIN group");
        signal(SIGTTIN, SIG_IGN);
        char byte;
        check(read(fd, &byte, 1) == -1 && errno == EIO, "ignored TTIN returns EIO");
        _exit(0);
    }
    reap(job);
    raw.c_lflag = TOSTOP;
    check(!tcsetattr(fd, TCSANOW, &raw), "enable TOSTOP");
    job = fork();
    check(job >= 0, "background write fork");
    if (!job) {
        check(!setpgid(0, 0), "background write group");
        check(write(fd, "", 1) == 1, "foreground resumed write");
        _exit(0);
    }
    check(waitpid(job, &status, WUNTRACED) == job && WIFSTOPPED(status) &&
              WSTOPSIG(status) == SIGTTOU,
          "TOSTOP background write stops");
    check(!tcsetpgrp(fd, job) && !kill(job, SIGCONT), "foreground write resume");
    reap(job);
    previous = signal(SIGTTOU, SIG_IGN);
    check(!tcsetpgrp(fd, getpgrp()), "foreground write reclaim");
    signal(SIGTTOU, previous);
    check(!tcsetattr(fd, TCSANOW, &original), "restore data settings");
}

void stopped_threads_test() {
    int stream[2];
    check(!pipe(stream), "thread stop pipe");
    check(!fcntl(stream[0], F_SETFL, O_NONBLOCK) && !fcntl(stream[1], F_SETFL, O_NONBLOCK),
          "thread stop nonblocking pipe");
    const auto child = fork();
    check(child >= 0, "thread stop fork");
    if (!child) {
        struct Worker {
            int fd;
            bool done = false;
        } state{stream[1]};

        pthread_t worker;
        check(!pthread_create(
                  &worker, nullptr,
                  [](void* pointer) -> void* {
                      auto& state = *static_cast<Worker*>(pointer);
                      char byte = 'w';
                      while (!__atomic_load_n(&state.done, __ATOMIC_ACQUIRE))
                          write(state.fd, &byte, 1);
                      return nullptr;
                  },
                  &state),
              "thread stop worker");
        check(!raise(SIGSTOP), "thread stop self");
        __atomic_store_n(&state.done, true, __ATOMIC_RELEASE);
        check(!pthread_join(worker, nullptr), "thread stop join");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status), "all threads stopped");
    char bytes[256];
    while (read(stream[0], bytes, sizeof(bytes)) > 0) {
    }
    timespec pause{0, 20000000};
    nanosleep(&pause, nullptr);
    check(read(stream[0], bytes, sizeof(bytes)) == -1 && errno == EAGAIN,
          "stopped worker cannot produce after waitpid");
    check(!kill(child, SIGCONT), "thread stop continue");
    reap(child);
    close(stream[0]);
    close(stream[1]);
}

void orphan_transition_test() {
    int identity[2], report[2];
    check(!pipe(identity) && !pipe(report), "orphan pipes");
    const auto parent = fork();
    check(parent >= 0, "orphan parent fork");
    if (!parent) {
        check(setsid() == getpid(), "orphan session without terminal");
        const auto child = fork();
        check(child >= 0, "orphan child fork");
        if (!child) {
            check(!setpgid(0, 0), "orphan child group");
            hangup_report = report[1];
            signal(SIGHUP, hangup);
            raise(SIGSTOP);
            _exit(0);
        }
        int status;
        check(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status),
              "orphan job stopped");
        check(write(identity[1], &child, sizeof(child)) == sizeof(child), "orphan identity");
        _exit(0); // No controlling tty: only the orphan-group transition can resume the job.
    }
    pid_t job;
    check(read(identity[0], &job, sizeof(job)) == sizeof(job), "orphan identity read");
    reap(parent);
    char byte;
    check(read(report[0], &byte, 1) == 1 && byte == 'h', "orphan HUP then CONT");
    reap(job);
    close(identity[0]);
    close(identity[1]);
    close(report[0]);
    close(report[1]);
}

void test_session() {
    check(setsid() == getpid(), "session creation");
    check(open("/dev/tty", O_RDWR) == -1 && errno == ENXIO, "no controlling alias");
    const int fd = open("/dev/tty0", O_RDWR | O_NOCTTY);
    check(fd >= 0 && tcgetsid(fd) == -1 && errno == ENOTTY, "O_NOCTTY");
    check(ioctl(fd, TIOCSCTTY, 1) == -1 && errno == EINVAL, "steal argument refused");
    int occupied[TU_OPEN_MAX], count = 0;
    while (count < TU_OPEN_MAX) {
        int item = open("/dev/null", O_RDONLY);
        if (item < 0)
            break;
        occupied[count++] = item;
    }
    check(open("/dev/tty0", O_RDWR) == -1 && errno == EMFILE, "failed tty open");
    check(tcgetsid(fd) == -1 && errno == ENOTTY, "failed open cannot acquire tty");
    while (count)
        close(occupied[--count]);
    check(!ioctl(fd, TIOCSCTTY, 0), "explicit acquisition");
    check(tcgetsid(fd) == getpid() && tcgetpgrp(fd) == getpgrp(), "terminal identity");
    data_access_tests(fd);
    check(ioctl(fd, TIOCGPGRP, reinterpret_cast<void*>(1)) == -1 && errno == EFAULT,
          "query copyout rejection");
    check(ioctl(fd, TIOCSPGRP, reinterpret_cast<void*>(1)) == -1 && errno == EFAULT &&
              tcgetpgrp(fd) == getpgrp(),
          "failed copyin preserves foreground");
    int alias = open("/dev/tty", O_RDWR);
    check(alias >= 0 && tcgetsid(alias) == getpid(), "controlling alias");
    close(alias);
    check(tcsetpgrp(fd, -1) == -1 && errno == EINVAL, "invalid foreground");
    check(tcsetpgrp(fd, 1) == -1 && errno == EPERM, "foreign session group");
    const auto contender = fork();
    check(contender >= 0, "contender fork");
    if (!contender) {
        check(setsid() == getpid(), "separate contender session");
        check(ioctl(fd, TIOCSCTTY, 0) == -1 && errno == EPERM, "owned terminal cannot be stolen");
        check(tcgetsid(fd) == -1 && errno == ENOTTY, "inherited fd is not controlling authority");
        check(open("/dev/tty", O_RDWR) == -1 && errno == ENXIO, "alias follows calling session");
        _exit(0);
    }
    reap(contender);
    const auto confined = fork();
    check(confined >= 0, "confined fork");
    if (!confined) {
        check(!tunix_cap_enter(), "enter confinement");
        check(tcsetpgrp(fd, getpgrp()) == -1 && errno == EPERM, "confined foreground refusal");
        _exit(0);
    }
    reap(confined);

    // The child is in a background group. Its first handoff attempt must stop
    // with SIGTTOU; continuation after foreground assignment retries the syscall.
    const auto job = fork();
    check(job >= 0, "background job fork");
    if (!job) {
        check(ioctl(fd, TIOCSCTTY, 0) == -1 && errno == EPERM, "nonleader cannot acquire");
        check(!setpgid(0, 0), "background group");
        struct sigaction action{};
        action.sa_handler = catch_terminal;
        sigemptyset(&action.sa_mask);
        check(!sigaction(SIGTTOU, &action, nullptr), "caught control signal");
        check(tcsetpgrp(fd, getpgrp()) == -1 && errno == EINTR && caught_terminal,
              "caught control signal returns EINTR");
        signal(SIGTTOU, SIG_DFL);
        check(!tcsetpgrp(fd, getpgrp()), "foreground retry after stop");
        check(tcgetsid(fd) == getppid(), "inherited controlling session");
        _exit(0);
    }
    int status;
    check(waitpid(job, &status, WUNTRACED) == job && WIFSTOPPED(status) &&
              WSTOPSIG(status) == SIGTTOU,
          "background control stops group");
    check(!tcsetpgrp(fd, job) && !kill(job, SIGCONT), "foreground handoff and resume");
    reap(job);
    check(tcgetpgrp(fd) == job, "empty foreground retains identity");
    const auto churn = fork();
    check(churn >= 0, "foreground identity churn");
    if (!churn)
        _exit(0);
    check(churn != job, "foreground ID cannot alias another process");
    reap(churn);
    // A session leader's group is orphaned; an unmasked background control
    // operation returns EIO. Shells block or ignore SIGTTOU to reclaim the tty.
    check(tcsetpgrp(fd, getpgrp()) == -1 && errno == EIO, "orphaned background refusal");
    signal(SIGTTOU, SIG_IGN);
    check(!tcsetpgrp(fd, getpgrp()), "ignored SIGTTOU permits reclaim");
    signal(SIGTTOU, SIG_DFL);
    close(fd);
    // Session ownership outlives the final descriptor close.
    alias = open("/dev/tty", O_RDWR);
    check(alias >= 0 && tcgetsid(alias) == getpid(), "close preserves controlling terminal");
    close(alias);
}
}

extern "C" void terminal_control_tests() {
    stopped_threads_test();
    orphan_transition_test();
    check(tcgetsid(0) == -1 && errno == ENOTTY, "init has no controlling terminal");
    const auto child = fork();
    check(child >= 0, "terminal session fork");
    if (!child) {
        test_session();
        _exit(0);
    }
    reap(child);
    // A fresh session can acquire the same physical terminal after leader exit.
    const auto next = fork();
    check(next >= 0, "terminal reacquisition fork");
    if (!next) {
        check(setsid() == getpid(), "new session");
        const int fd = open("/dev/tty0", O_RDWR);
        check(fd >= 0 && tcgetsid(fd) == getpid(), "automatic acquisition after exit");
        _exit(0);
    }
    reap(next);
    // Leader exit must wake a stopped foreground job with HUP followed by CONT.
    int identity[2], report[2];
    check(!pipe(identity) && !pipe(report), "hangup pipes");
    const auto leader = fork();
    check(leader >= 0, "hangup session fork");
    if (!leader) {
        check(setsid() == getpid(), "hangup session");
        const int fd = open("/dev/tty0", O_RDWR);
        check(fd >= 0 && tcgetsid(fd) == getpid(), "hangup terminal");
        const auto job = fork();
        check(job >= 0, "hangup job fork");
        if (!job) {
            check(!setpgid(0, 0), "hangup job group");
            hangup_report = report[1];
            signal(SIGHUP, hangup);
            raise(SIGSTOP);
            check(tcgetsid(fd) == -1 && errno == EIO, "hangup retires terminal description");
            char byte;
            check(read(fd, &byte, 1) == 0, "hangup closes input with EOF");
            check(write(fd, "x", 1) == -1 && errno == EIO, "hangup closes output");
            _exit(0);
        }
        int status;
        check(waitpid(job, &status, WUNTRACED) == job && WIFSTOPPED(status), "hangup job stopped");
        check(!tcsetpgrp(fd, job), "hangup foreground group");
        check(write(identity[1], &job, sizeof(job)) == sizeof(job), "publish hangup job");
        _exit(0);
    }
    pid_t job;
    check(read(identity[0], &job, sizeof(job)) == sizeof(job), "read hangup job");
    reap(leader);
    char byte;
    check(read(report[0], &byte, 1) == 1 && byte == 'h', "foreground HUP delivery");
    reap(job); // Reparented to this test's PID 1 after session-leader exit.
    close(identity[0]);
    close(identity[1]);
    close(report[0]);
    close(report[1]);
    const char message[] = "userspace: controlling terminal/foreground authority/lifetime passed\n";
    write(1, message, sizeof(message) - 1);
}
#endif

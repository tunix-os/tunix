#include <tunix.h>
#include <termios.h>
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
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "reap");
}

void test_session() {
    check(setsid() == getpid(), "session creation");
    check(open("/dev/tty", O_RDWR) == -1 && errno == ENXIO, "no controlling alias");
    const int fd = open("/dev/tty0", O_RDWR | O_NOCTTY);
    check(fd >= 0 && tcgetsid(fd) == -1 && errno == ENOTTY, "O_NOCTTY");
    check(ioctl(fd, TIOCSCTTY, 1) == -1 && errno == EINVAL, "steal argument refused");
    int occupied[256], count = 0;
    while (count < 256) {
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
            check(tcgetsid(fd) == -1 && errno == ENOTTY, "hangup removes controlling ownership");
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

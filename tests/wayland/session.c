/* Exercise admission in actual processes. A fork child shares the login and
 * foreground group. After setsid and exec it still has the same login UID. */
#include <errno.h>
#include <poll.h>
#include <pty.h>
#include <sys/ioctl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <tunix/seat.h>
#include <unistd.h>

static int refused(void) {
    struct tunix_seat_offer offer;
    return tunix_offer_seat(&offer) < 0 && errno == EPERM;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "detached")) {
        int master, slave;
        if (!refused() || openpty(&master, &slave, NULL, NULL, NULL) ||
            ioctl(slave, TIOCSCTTY, 0) || tcgetpgrp(slave) != getpgrp())
            return 1;
        // The account now owns its PTY foreground, as in an SSH session.
        _exit(refused() ? 0 : 1); // Process retirement closes the controlling PTY.
    }
    if (argc == 2 && !strcmp(argv[1], "cede")) {
        int lifetime[2];
        if (pipe(lifetime))
            return 1;
        pid_t job = fork();
        if (!job) {
            char byte;
            close(lifetime[1]);
            while (read(lifetime[0], &byte, 1) < 0 && errno == EINTR) {}
            _exit(0);
        }
        close(lifetime[0]);
        if (job < 0 || setpgid(job, job) || tcsetpgrp(0, job)) {
            perror("cede foreground");
            return 77;
        }
        // Only authority withdrawal can wake the compositor. Its teardown
        // sends us HUP, which closes the pipe and releases the other job.
        for (;;)
            poll(NULL, 0, -1);
    }
    pid_t child = fork();
    if (!child) {
        if (!refused() || setsid() < 0)
            _exit(1);
        execl(argv[0], argv[0], "detached", NULL);
        _exit(1);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status))
        return 1;
    return WEXITSTATUS(status);
}

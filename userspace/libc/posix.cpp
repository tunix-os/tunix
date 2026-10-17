#include <unistd.h>
#include <stdlib.h>
#include <dirent.h>
#include <string.h>
#include <signal.h>

extern "C" {
void bcopy(const void* source, void* destination, size_t bytes) {
    memmove(destination, source, bytes);
}

void bzero(void* destination, size_t bytes) {
    memset(destination, 0, bytes);
}

unsigned sleep(unsigned seconds) {
    const timespec request{seconds, 0};
    timespec remaining{};
    if (!nanosleep(&request, &remaining)) {
        return 0;
    }
    if (errno != EINTR) {
        return seconds;
    }
    return unsigned(remaining.tv_sec) + (remaining.tv_nsec != 0);
}

int usleep(unsigned microseconds) {
    const timespec request{microseconds / 1000000, (microseconds % 1000000) * 1000};
    return nanosleep(&request, nullptr);
}

void abort() {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGABRT);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    raise(SIGABRT);
    // A returning or ignored handler must not make abort return.
    signal(SIGABRT, SIG_DFL);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    raise(SIGABRT);
    _exit(128 + SIGABRT);
}

int ttyname_r(int fd, char* output, size_t bytes) {
    const int saved = errno;
    int error = 0;
    DIR* directory = nullptr;

    struct stat descriptor {};

    if (fstat(fd, &descriptor) || !isatty(fd)) {
        error = errno;
    } else if (!(directory = opendir("/dev"))) {
        error = errno;
    } else {
        error = ENOENT;
        for (;;) {
            errno = 0;
            auto* entry = readdir(directory);
            if (!entry) {
                if (errno) {
                    error = errno;
                }
                break;
            }
            char path[sizeof(entry->d_name) + 5];
            memcpy(path, "/dev/", 5);
            const size_t length = strlen(entry->d_name) + 1;
            memcpy(path + 5, entry->d_name, length);

            struct stat node {};

            if (!stat(path, &node) && node.st_dev == descriptor.st_dev &&
                node.st_ino == descriptor.st_ino && node.st_rdev == descriptor.st_rdev) {
                error = bytes < length + 5 ? ERANGE : 0;
                if (!error) {
                    memcpy(output, path, length + 5);
                }
                break;
            }
        }
        closedir(directory);
    }
    errno = saved;
    return error;
}

char* ttyname(int fd) {
    static thread_local char name[261];
    const int error = ttyname_r(fd, name, sizeof(name));
    if (error) {
        errno = error;
        return nullptr;
    }
    return name;
}

int getpagesize() {
    return 4096;
}
}

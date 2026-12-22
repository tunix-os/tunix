// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Run the same observable trace on Linux and Tunix. The guest adds tests for
// delegated paths, mount lifetime, resource accounting and recoverable faults.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __tunix__
#include <inotifytools/inotifytools.h>
#include <tunix/capability.h>
#include <tunix/mount.h>
#include <tunix/sysctl.h>
#endif

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            dprintf(2, "inotify failure at %d: %s (errno %d)\n", __LINE__, #expr, errno);          \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)
#define ERROR(expr, code)                                                                          \
    do {                                                                                           \
        errno = 0;                                                                                 \
        CHECK((expr) == -1 && errno == (code));                                                    \
    } while (0)
#define WATCH(path, mask) inotify_add_watch(queue, path, mask)
static int queue;
static size_t offset, available;
static _Alignas(struct inotify_event) unsigned char buffer[8192];
static const char* program;

static void create(const char* name) {
    int fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && close(fd) == 0);
}

static void join_child(pid_t child) {
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
}

static void start(void) {
    queue = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(queue >= 0);
}

static void empty(void) {
    CHECK(offset == available);
    ERROR(read(queue, buffer, sizeof(buffer)), EAGAIN);
    int bytes = -1;
    CHECK(!ioctl(queue, FIONREAD, &bytes) && !bytes);
}

static void finish(void) {
    empty();
    CHECK(!close(queue));
}

static uint32_t expect_at(int wd, uint32_t mask, const char* name, int line) {
    if (offset == available) {
        ssize_t count = read(queue, buffer, sizeof(buffer));
        if (count <= 0)
            dprintf(2, "missing wd=%d mask=0x%x at line %d\n", wd, mask, line);
        CHECK(count > 0);
        available = count;
        offset = 0;
    }
    struct inotify_event* event = (void*)(buffer + offset);
    CHECK(available - offset >= sizeof(*event));
    offset += sizeof(*event);
    CHECK(event->len <= available - offset && !(event->len % sizeof(*event)));
    offset += event->len;
    if (event->wd != wd || event->mask != mask || (name != NULL) != (event->len != 0))
        dprintf(2, "line %d expected wd=%d mask=0x%x, got wd=%d mask=0x%x\n", line, wd, mask,
                event->wd, event->mask);
    CHECK(event->wd == wd && event->mask == mask);
    if (name) {
        size_t length = strlen(name);
        CHECK(length < event->len && !memcmp(event->name, name, length));
        for (size_t i = length; i < event->len; i++)
            CHECK(!event->name[i]);
    } else {
        CHECK(!event->len);
    }
    CHECK((event->cookie != 0) == ((mask & IN_MOVE) != 0));
    return event->cookie;
}

#define expect(wd, mask, name) expect_at(wd, mask, name, __LINE__)

static void both(int parent, int file, unsigned mask, const char* name) {
    expect(parent, mask, name);
    expect(file, mask, NULL);
}

static void trace(void) {
    start();
    int dir = WATCH(".", IN_ALL_EVENTS);
    CHECK(dir > 0);
    int fd = open("old", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    expect(dir, IN_CREATE, "old");
    expect(dir, IN_OPEN, "old");
    int file = WATCH("old", IN_ALL_EVENTS);
    CHECK(file > 0 && file != dir);
    int copy = dup(fd);
    CHECK(copy >= 0 && !close(fd));
    empty();
    CHECK(!close(copy));
    both(dir, file, IN_CLOSE_WRITE, "old");
    fd = open("old", O_RDWR | O_TRUNC);
    CHECK(fd >= 0);
    both(dir, file, IN_OPEN, "old");
    both(dir, file, IN_MODIFY, "old");
    char b;
    CHECK(write(fd, "abc", 3) == 3 && pread(fd, &b, 1, 0) == 1 && b == 'a');
    both(dir, file, IN_MODIFY, "old");
    both(dir, file, IN_ACCESS, "old");
    CHECK(read(fd, &b, 1) == 0 && write(fd, "", 0) == 0);
    empty();
    CHECK(!ftruncate(fd, 2));
    both(dir, file, IN_MODIFY, "old");
    CHECK(!truncate("old", 1));
    both(dir, file, IN_MODIFY, "old");
    ERROR(truncate("old", -1), EINVAL);
    ERROR(truncate(".", 0), EISDIR);
    empty();
    CHECK(!fchmod(fd, 0644));
    both(dir, file, IN_ATTRIB, "old");
    CHECK(!link("old", "alias"));
    expect(file, IN_ATTRIB, NULL);
    expect(dir, IN_CREATE, "alias");
    CHECK(WATCH("alias", IN_ALL_EVENTS) == file);
    CHECK(!rename("alias", "old"));
    empty();
    CHECK(!unlink("alias"));
    expect(file, IN_ATTRIB, NULL);
    expect(dir, IN_DELETE, "alias");
    CHECK(!rename("old", "new"));
    uint32_t cookie = expect(dir, IN_MOVED_FROM, "old");
    CHECK(cookie == expect(dir, IN_MOVED_TO, "new"));
    expect(file, IN_MOVE_SELF, NULL);
    CHECK(!unlink("new"));
    expect(file, IN_ATTRIB, NULL);
    expect(dir, IN_DELETE, "new");
    // The last open reference keeps the object and its old alias observable.
    CHECK(pwrite(fd, "X", 1, 0) == 1);
    both(dir, file, IN_MODIFY, "new");
    CHECK(!close(fd));
    both(dir, file, IN_CLOSE_WRITE, "new");
    expect(file, IN_DELETE_SELF, NULL);
    expect(file, IN_IGNORED, NULL);
    ERROR(inotify_rm_watch(queue, file), EINVAL);
    CHECK(!mkdir("sub", 0700));
    expect(dir, IN_CREATE | IN_ISDIR, "sub");
    int child = WATCH("sub", IN_ALL_EVENTS | IN_ONLYDIR);
    CHECK(child > 0);
    DIR* stream = opendir("sub");
    CHECK(stream != NULL);
    both(dir, child, IN_OPEN | IN_ISDIR, "sub");
    CHECK(readdir(stream) != NULL);
    both(dir, child, IN_ACCESS | IN_ISDIR, "sub");
    CHECK(!closedir(stream));
    both(dir, child, IN_CLOSE_NOWRITE | IN_ISDIR, "sub");
    CHECK(!rmdir("sub"));
    expect(child, IN_DELETE_SELF, NULL);
    expect(child, IN_IGNORED, NULL);
    expect(dir, IN_DELETE | IN_ISDIR, "sub");
    CHECK(!symlink("absent", "symlink"));
    expect(dir, IN_CREATE, "symlink");
    ERROR(WATCH("symlink", IN_ACCESS), ENOENT);
    int sym = WATCH("symlink", IN_ALL_EVENTS | IN_DONT_FOLLOW);
    CHECK(sym > 0 && !unlink("symlink"));
    expect(sym, IN_ATTRIB, NULL);
    expect(sym, IN_DELETE_SELF, NULL);
    expect(sym, IN_IGNORED, NULL);
    expect(dir, IN_DELETE, "symlink");
    // Implementing truncate as open + ftruncate would block on this FIFO
    // and manufacture open/close events even for regular files.
    CHECK(!mkfifo("fifo", 0600));
    expect(dir, IN_CREATE, "fifo");
    ERROR(truncate("fifo", 0), EINVAL);
    empty();
    CHECK(!unlink("fifo"));
    expect(dir, IN_DELETE, "fifo");
    finish();
}

static void masks(void) {
    create("test");
    ERROR(inotify_init1(O_WRONLY), EINVAL);
    start();
    CHECK(fcntl(queue, F_GETFL) & O_NONBLOCK);
    CHECK(fcntl(queue, F_GETFD) & FD_CLOEXEC);
    ERROR(inotify_add_watch(-1, ".", IN_OPEN), EBADF);
    ERROR(WATCH(".", 0), EINVAL);
    ERROR(WATCH(".", 0x1000 | IN_CREATE), EINVAL);
    ERROR(WATCH(".", IN_CREATE | IN_MASK_ADD | IN_MASK_CREATE), EINVAL);
    ERROR(WATCH("test", IN_CREATE | IN_ONLYDIR), ENOTDIR);
    int file = WATCH("test", IN_MODIFY);
    CHECK(file > 0);
    ERROR(WATCH("test", IN_OPEN | IN_MASK_CREATE), EEXIST);
    CHECK(WATCH("test", IN_ACCESS) == file);
    CHECK(WATCH("test", IN_ATTRIB | IN_MASK_ADD) == file);
    int fd = open("test", O_RDWR);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1);
    empty();
    char b;
    for (int i = 0; i < 100; ++i)
        CHECK(pread(fd, &b, 1, 0) == 1);
    CHECK(!fchmod(fd, 0640));
    expect(file, IN_ACCESS, NULL);
    expect(file, IN_ATTRIB, NULL);
    CHECK(!inotify_rm_watch(queue, file));
    expect(file, IN_IGNORED, NULL);
    ERROR(inotify_rm_watch(queue, file), EINVAL);
    int dir = WATCH(".", IN_DELETE | IN_MODIFY | IN_CLOSE | IN_EXCL_UNLINK);
    CHECK(dir > 0 && !unlink("test"));
    CHECK(write(fd, "x", 1) == 1 && !close(fd));
    expect(dir, IN_DELETE, "test");
    empty();
    CHECK(WATCH(".", IN_CREATE | IN_ONESHOT) == dir);
    create("é");
    create("two");
    expect(dir, IN_CREATE, "é");
    expect(dir, IN_IGNORED, NULL);
    CHECK(!unlink("é") && !unlink("two"));
    finish();
}

static void readiness(void) {
    start();
    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event ev = {.events = EPOLLIN | EPOLLET, .data.fd = queue};
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, queue, &ev));
    CHECK(!epoll_wait(ep, &ev, 1, 0));
    int dir = WATCH(".", IN_CREATE | IN_DELETE);
    CHECK(dir > 0);
    for (int i = 0; i < 2; ++i) {
        create("ready");
        CHECK(!unlink("ready"));
        int bytes = 0;
        CHECK(!ioctl(queue, FIONREAD, &bytes) && bytes == 64);
        CHECK(epoll_wait(ep, &ev, 1, 100) == 1 && ev.data.fd == queue && (ev.events & EPOLLIN));
        struct pollfd p = {.fd = queue, .events = POLLIN};
        CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN));
        fd_set set;
        FD_ZERO(&set);
        FD_SET(queue, &set);
        struct timeval zero = {0};
        CHECK(select(queue + 1, &set, NULL, NULL, &zero) == 1 && FD_ISSET(queue, &set));
        ERROR(read(queue, buffer, 31), EINVAL);
#ifdef __tunix__
        // Faults must release the reservation, without consuming unread records.
        void* bad = (void*)(uintptr_t)strtoul("1", NULL, 10);
        ERROR(read(queue, bad, 64), EFAULT);
#endif
        // One complete event and one spare byte. Linux also requires
        // sufficient space in the first iovec for the complete header.
        struct iovec parts[] = {{buffer, 32}, {buffer + 32, 1}};
        CHECK(readv(queue, parts, 2) == 32);
        offset = 0;
        available = 32;
        expect(dir, IN_CREATE, "ready");
        CHECK(!ioctl(queue, FIONREAD, &bytes) && bytes == 32);
        expect(dir, IN_DELETE, "ready");
        empty();
        CHECK(!epoll_wait(ep, &ev, 1, 0));
    }
    close(ep);
    finish();
}

static void moves(void) {
    CHECK(!mkdir("a", 0700) && !mkdir("b", 0700));
    create("a/source");
    create("b/target");
    start();
    int a = WATCH("a", IN_MOVE);
    int b = WATCH("b", IN_MOVE);
    int src = WATCH("a/source", IN_ALL_EVENTS);
    int dst = WATCH("b/target", IN_ALL_EVENTS);
    CHECK(a > 0 && b > 0 && src > 0 && dst > 0);
    CHECK(!rename("a/source", "b/target"));
    uint32_t cookie = expect(a, IN_MOVED_FROM, "source");
    CHECK(cookie == expect(b, IN_MOVED_TO, "target"));
    expect(dst, IN_ATTRIB, NULL);
    expect(src, IN_MOVE_SELF, NULL);
    expect(dst, IN_DELETE_SELF, NULL);
    expect(dst, IN_IGNORED, NULL);
    ERROR(rename("a/source", "b/target"), ENOENT);
    empty();
    CHECK(!rename("b/target", "a/source"));
    uint32_t back = expect(b, IN_MOVED_FROM, "target");
    CHECK(back != cookie && back == expect(a, IN_MOVED_TO, "source"));
    expect(src, IN_MOVE_SELF, NULL);
    finish();
    CHECK(!unlink("a/source") && !rmdir("a") && !rmdir("b"));

    CHECK(!mkdir("before", 0700) && !mkdir("after", 0700));
    start();
    int parent = WATCH(".", IN_MOVE);
    src = WATCH("before", IN_ALL_EVENTS);
    dst = WATCH("after", IN_ALL_EVENTS);
    CHECK(parent > 0 && src > 0 && dst > 0);
    CHECK(!rename("before", "after"));
    cookie = expect(parent, IN_MOVED_FROM | IN_ISDIR, "before");
    CHECK(cookie == expect(parent, IN_MOVED_TO | IN_ISDIR, "after"));
    expect(dst, IN_ATTRIB | IN_ISDIR, NULL);
    expect(src, IN_MOVE_SELF, NULL);
    expect(dst, IN_DELETE_SELF, NULL);
    expect(dst, IN_IGNORED, NULL);
    finish();
    CHECK(!rmdir("after"));
}

// A descriptor remains usable across rename. An ACCESS may race either
// half of a move, but its name and parent must describe the same alias.
enum { moves_each_way = 64 };

static void* move_files(void* ready) {
    int rc = pthread_barrier_wait(ready);
    CHECK(!rc || rc == PTHREAD_BARRIER_SERIAL_THREAD);
    for (int i = 0; i < moves_each_way; ++i) {
        CHECK(!rename("a/left", "b/right"));
        CHECK(!rename("b/right", "a/left"));
    }
    return NULL;
}

static void concurrent_moves(void) {
    CHECK(!mkdir("a", 0700) && !mkdir("b", 0700));
    int fd = open("a/left", O_RDWR | O_CREAT, 0600);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1);
    start();
    int a = WATCH("a", IN_ACCESS | IN_MOVE), b = WATCH("b", IN_ACCESS | IN_MOVE);
    CHECK(a > 0 && b > 0 && a != b);
    pthread_barrier_t ready;
    pthread_t mover;
    CHECK(!pthread_barrier_init(&ready, NULL, 2));
    CHECK(!pthread_create(&mover, NULL, move_files, &ready));
    int rc = pthread_barrier_wait(&ready);
    CHECK(!rc || rc == PTHREAD_BARRIER_SERIAL_THREAD);
    for (int i = 0; i < 4096; ++i) {
        char c;
        CHECK(pread(fd, &c, 1, 0) == 1 && c == 'x');
    }
    CHECK(!pthread_join(mover, NULL) && !pthread_barrier_destroy(&ready));

    unsigned accesses = 0, pairs = 0;
    uint32_t pending = 0;
    for (;;) {
        // One named record per read, forcing partners into separate buffers.
        ssize_t n = read(queue, buffer, 32);
        if (n < 0 && errno == EAGAIN)
            break;
        const struct inotify_event* ev = (void*)buffer;
        CHECK(n == 32 && ev->len == 16);
        CHECK((ev->wd == a && !strcmp(ev->name, "left")) ||
              (ev->wd == b && !strcmp(ev->name, "right")));
        if (ev->mask == IN_ACCESS) {
            CHECK(!ev->cookie);
            ++accesses;
        } else if (ev->mask == IN_MOVED_FROM) {
            CHECK(!pending && ev->cookie && ev->wd == (pairs % 2 ? b : a));
            pending = ev->cookie;
        } else {
            CHECK(ev->mask == IN_MOVED_TO && pending && ev->cookie == pending);
            CHECK(ev->wd == (pairs % 2 ? a : b));
            pending = 0;
            ++pairs;
        }
    }
    CHECK(accesses && !pending && pairs == 2 * moves_each_way);
    finish();
    CHECK(!close(fd) && !unlink("a/left") && !rmdir("a") && !rmdir("b"));
}

static volatile sig_atomic_t caught;

static void interrupted(int sig) {
    caught = sig;
}

static void* producer(void* unused) {
    (void)unused;
    usleep(10000);
    create("wake");
    return NULL;
}

static void blocking(void) {
    queue = inotify_init();
    CHECK(queue >= 0 && !(fcntl(queue, F_GETFL) & O_NONBLOCK));
    int wd = WATCH(".", IN_CREATE);
    CHECK(wd > 0);
    struct sigaction act = {.sa_handler = interrupted};
    sigemptyset(&act.sa_mask);
    CHECK(!sigaction(SIGALRM, &act, NULL));
    struct itimerval timer = {.it_value.tv_usec = 20000};
    CHECK(!setitimer(ITIMER_REAL, &timer, NULL));
    ERROR(read(queue, buffer, sizeof(buffer)), EINTR);
    CHECK(caught == SIGALRM);
    pthread_t writer;
    CHECK(!pthread_create(&writer, NULL, producer, NULL));
    expect(wd, IN_CREATE, "wake");
    CHECK(!pthread_join(writer, NULL) && !unlink("wake"));
    CHECK(!fcntl(queue, F_SETFL, O_NONBLOCK));
    finish();
}

static void inheritance(void) {
    start();
    int copy = dup(queue);
    CHECK(copy >= 0);
    int wd = WATCH(".", IN_CREATE);
    CHECK(wd > 0);
    // Executable backing can outlive the child's other files. Check the
    // image stream independently, after the child has exited.
    int images = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(images >= 0);
    int image = inotify_add_watch(images, program, IN_OPEN | IN_ACCESS | IN_CLOSE_NOWRITE);
    CHECK(image > 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(inotify_add_watch(copy, ".", IN_DELETE | IN_MASK_ADD) == wd);
        char closed[32], inherited[32];
        snprintf(closed, sizeof(closed), "%d", queue);
        snprintf(inherited, sizeof(inherited), "%d", copy);
        char* args[] = {(char*)program, closed, inherited, NULL};
        execv(program, args);
        CHECK(0);
    }
    join_child(child);
    CHECK(!close(queue));
    queue = copy;
    expect(wd, IN_CREATE, "inherited");
    expect(wd, IN_DELETE, "inherited");
    finish();
    queue = images;
    expect(image, IN_OPEN, NULL);
    expect(image, IN_ACCESS, NULL);
    expect(image, IN_CLOSE_NOWRITE, NULL);
    finish();
}

static void* partial_reader(void* arg) {
    int wd = *(int*)arg;
    unsigned opened = 0;
    for (unsigned i = 0; i < 512; ++i) {
        struct inotify_event event;
        CHECK(read(queue, &event, sizeof(event)) == sizeof(event));
        CHECK(event.wd == wd && !event.len && !event.cookie);
        CHECK(event.mask == IN_OPEN || event.mask == IN_CLOSE_NOWRITE);
        opened += event.mask == IN_OPEN;
    }
    return (void*)(uintptr_t)opened;
}

// Concurrent readers must not duplicate, tear or strand a reserved prefix.
static void readers(void) {
    create("shared");
    queue = inotify_init();
    CHECK(queue >= 0);
    int wd = WATCH("shared", IN_OPEN | IN_CLOSE);
    CHECK(wd > 0);
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i)
        CHECK(!pthread_create(&threads[i], NULL, partial_reader, &wd));
    for (int i = 0; i < 1024; ++i) {
        int fd = open("shared", O_RDONLY);
        CHECK(fd >= 0 && !close(fd));
    }
    unsigned opened = 0;
    for (int i = 0; i < 4; ++i) {
        void* result;
        CHECK(!pthread_join(threads[i], &result));
        opened += (uintptr_t)result;
    }
    CHECK(opened == 1024 && !fcntl(queue, F_SETFL, O_NONBLOCK));
    finish();
    CHECK(!unlink("shared"));
}

static void mapped(void) {
    int fd = open("mapping", O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 4096));
    start();
    int wd = WATCH("mapping", IN_ACCESS | IN_MODIFY | IN_CLOSE);
    CHECK(wd > 0);
    char* p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED);
    p[0] = 'X';
    CHECK(!msync(p, 4096, MS_SYNC) && !close(fd));
    // Neither shared dirtying nor writeback stands in for a VFS write.
    // The mapping still owns the open description after the fd closes.
    empty();
    CHECK(!munmap(p, 4096));
    // Tunix retires the last backing reference on the VM file reaper.
    // Wait for its actual close, independent of which CPU runs it first.
    struct pollfd ready = {.fd = queue, .events = POLLIN};
    CHECK(poll(&ready, 1, 3000) == 1 && (ready.revents & POLLIN));
    expect(wd, IN_CLOSE_WRITE, NULL);
    finish();
    CHECK(!unlink("mapping"));
}

static void* churn(void* unused) {
    (void)unused;
    for (unsigned i = 0; i < 500; ++i) {
        int fd = inotify_init1(IN_NONBLOCK);
        CHECK(fd >= 0);
        int wd = inotify_add_watch(fd, "race", IN_ACCESS | (i % 2 ? IN_ONESHOT : 0));
        CHECK(wd > 0);
        if (i % 2 == 0)
            CHECK(!inotify_rm_watch(fd, wd));
        CHECK(!close(fd));
    }
    return NULL;
}

static void stress(void) {
    int fd = open("race", O_RDWR | O_CREAT, 0600);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1);
    start();
    int wd = WATCH("race", IN_ACCESS);
    pthread_t workers[3];
    for (unsigned i = 0; i < 3; ++i)
        CHECK(!pthread_create(&workers[i], NULL, churn, NULL));
    char b;
    for (unsigned i = 0; i < 4000; ++i)
        CHECK(pread(fd, &b, 1, 0) == 1);
    for (unsigned i = 0; i < 3; ++i)
        CHECK(!pthread_join(workers[i], NULL));
    expect(wd, IN_ACCESS, NULL);
    finish();
    CHECK(!close(fd) && !unlink("race"));

    // Multiple chunks, padding boundaries, and name lengths up to NAME_MAX.
    start();
    wd = WATCH(".", IN_CREATE | IN_DELETE);
    char name[256];
    for (int pass = 0; pass < 2; pass++) {
        for (unsigned i = 1; i < sizeof(name); i++) {
            memset(name, 'p', i);
            name[i] = 0;
            if (!pass) {
                create(name);
                CHECK(!unlink(name));
            } else {
                expect(wd, IN_CREATE, name);
                expect(wd, IN_DELETE, name);
            }
        }
    }
    finish();
}

static void transfer(void) {
    int sockets[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
    start();
    int wd = WATCH(".", IN_CREATE);
    CHECK(wd > 0);
    char byte = 'x';
    struct iovec payload = {.iov_base = &byte, .iov_len = 1};

    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(int))];
    } ancillary = {0};
    struct msghdr msg = {.msg_iov = &payload,
                         .msg_iovlen = 1,
                         .msg_control = ancillary.bytes,
                         .msg_controllen = sizeof(ancillary)};
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &queue, sizeof(queue));
    CHECK(sendmsg(sockets[0], &msg, 0) == 1);
    CHECK(!close(queue));
    // The transport is the only owner when the event arrives.
    create("passed");
    memset(&ancillary, 0, sizeof(ancillary));
    CHECK(recvmsg(sockets[1], &msg, MSG_CMSG_CLOEXEC) == 1);
    c = CMSG_FIRSTHDR(&msg);
    CHECK(c && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int)));
    memcpy(&queue, CMSG_DATA(c), sizeof(queue));
    CHECK(fcntl(queue, F_GETFD) & FD_CLOEXEC);
    expect(wd, IN_CREATE, "passed");
    finish();
    CHECK(!unlink("passed") && !close(sockets[0]) && !close(sockets[1]));
}

static void metadata(void) {
    create("attributes");
    start();
    int node = WATCH("attributes", IN_ACCESS | IN_ATTRIB | IN_MODIFY);
    CHECK(node > 0);
    struct timespec times[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
    CHECK(!utimensat(AT_FDCWD, "attributes", times, 0));
    empty();
    times[0].tv_nsec = UTIME_NOW;
    CHECK(!utimensat(AT_FDCWD, "attributes", times, 0));
    expect(node, IN_ACCESS, NULL);
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_nsec = UTIME_NOW;
    CHECK(!utimensat(AT_FDCWD, "attributes", times, 0));
    expect(node, IN_MODIFY, NULL);
    CHECK(!utimensat(AT_FDCWD, "attributes", NULL, 0));
    expect(node, IN_ATTRIB, NULL);
    CHECK(!setxattr("attributes", "user.test", "1", 1, XATTR_CREATE));
    expect(node, IN_ATTRIB, NULL);
    ERROR(setxattr("attributes", "user.test", "2", 1, XATTR_CREATE), EEXIST);
    empty();
    CHECK(!removexattr("attributes", "user.test"));
    expect(node, IN_ATTRIB, NULL);
    finish();
    CHECK(!unlink("attributes"));
}

#ifdef __tunix__
static uint64_t setting(const char* name, uint64_t value) {
    struct tunix_sysctl_request req = {.version = TUNIX_SYSCTL_VERSION,
                                       .bytes = sizeof(req),
                                       .operation =
                                           value == UINT64_MAX ? TU_SYSCTL_READ : TU_SYSCTL_WRITE,
                                       .value = value == UINT64_MAX ? 0 : value};
    snprintf(req.name, sizeof(req.name), "%s%s", !strncmp(name, "vm.", 3) ? "" : "fs.inotify.",
             name);
    CHECK(tunix_sysctl(&req) == 0);
    return req.value;
}

#define stat_key(name) setting(name, UINT64_MAX)

// Synchronize on upstream's actual registration acknowledgement. A fixed
// sleep before creation would race recursive enrollment on a busy guest.
static void tool(int watch) {
    int pipes[2];
    CHECK(pipe(pipes) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!close(pipes[0]));
        CHECK(dup2(pipes[1], 1) == 1 && dup2(pipes[1], 2) == 2 && !close(pipes[1]));
        if (watch)
            execl("/usr/bin/inotifywatch", "inotifywatch", "-t", "1", "-e", "create",
                  "commands/sub", (char*)NULL);
        else
            execl("/usr/bin/inotifywait", "inotifywait", "-r", "-t", "5", "-e", "create",
                  "--format", "%w%f %e", "commands", (char*)NULL);
        _exit(127);
    }
    CHECK(!close(pipes[1]));
    char transcript[2048] = {0};
    int made = 0;
    size_t bytes = 0;
    for (;;) {
        struct pollfd p = {.fd = pipes[0], .events = POLLIN};
        CHECK(poll(&p, 1, 7000) == 1 && bytes < sizeof(transcript) - 1);
        ssize_t n = read(pipes[0], transcript + bytes, sizeof(transcript) - bytes - 1);
        CHECK(n >= 0);
        if (!n)
            break;
        bytes += n;
        if (!made && strstr(transcript, watch ? "Finished establishing" : "Watches established")) {
            create("commands/sub/test");
            made = 1;
        }
    }
    CHECK(!close(pipes[0]));
    dprintf(1, "%s", transcript);
    join_child(child);
    CHECK(made);
    if (watch)
        CHECK(strstr(transcript, "total") && strstr(transcript, "commands/sub/"));
    else
        CHECK(strstr(transcript, "commands/sub/test CREATE"));
    CHECK(!unlink("commands/sub/test"));
}

static void tools(void) {
    CHECK(inotifytools_get_max_user_watches() == (int)stat_key("max_user_watches"));
    CHECK(inotifytools_get_max_user_instances() == (int)stat_key("max_user_instances"));
    CHECK(inotifytools_get_max_queued_events() == (int)stat_key("max_queued_events"));
    CHECK(!mkdir("commands", 0700) && !mkdir("commands/sub", 0700));
    tool(0);
    tool(1);
    CHECK(!rmdir("commands/sub") && !rmdir("commands"));
}

static void pressure(void) {
    uint64_t instances = stat_key("max_user_instances");
    uint64_t watches = stat_key("max_user_watches");
    uint64_t events = stat_key("max_queued_events");
    uint64_t losses = stat_key("overflows");
    setting("max_user_instances", 1);
    setting("max_user_watches", 1);
    setting("max_queued_events", 2);
    start();
    setting("max_queued_events", events);
    ERROR(inotify_init(), EMFILE);
    int wd = WATCH(".", IN_CREATE | IN_DELETE);
    CHECK(wd > 0);
    CHECK(WATCH(".", IN_CREATE | IN_DELETE) == wd);
    create("full");
    ERROR(WATCH("full", IN_ALL_EVENTS), ENOSPC);
    CHECK(!unlink("full"));
    for (int i = 0; i < 40; ++i) {
        create("drop");
        CHECK(!unlink("drop"));
    }
    expect(wd, IN_CREATE, "full");
    expect(wd, IN_DELETE, "full");
    expect(-1, IN_Q_OVERFLOW, NULL);
    empty();
    CHECK(stat_key("overflows") == losses + 1);
    create("again");
    expect(wd, IN_CREATE, "again");
    CHECK(!inotify_rm_watch(queue, wd));
    expect(wd, IN_IGNORED, NULL);
    CHECK(!ioctl(queue, INOTIFY_IOC_SETNEXTWD, INT_MAX));
    CHECK(WATCH("again", IN_ALL_EVENTS) == INT_MAX);
    CHECK(!inotify_rm_watch(queue, INT_MAX));
    expect(INT_MAX, IN_IGNORED, NULL);
    CHECK(WATCH("again", IN_DELETE_SELF) == 1 && !unlink("again"));
    expect(1, IN_DELETE_SELF, NULL);
    expect(1, IN_IGNORED, NULL);
    finish();
    setting("max_user_instances", instances);
    setting("max_user_watches", watches);
}

static void delegated(void) {
    create("allowed");
    CHECK(!symlink("/tmp", "escape"));
    int dir = open(".", O_DIRECTORY | O_RDONLY);
    CHECK(dir >= 0);
    start();
    char alias[64];
    snprintf(alias, sizeof(alias), "/dev/fd/%d", dir);
    ERROR(WATCH(alias, IN_OPEN), ENOTSUP);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!tunix_cap_enter());
        ERROR(WATCH("allowed", IN_OPEN), EPERM);
        ERROR(truncate("allowed", 0), EPERM);
        ERROR(tunix_inotify_add_watch_at(queue, dir, "../", IN_OPEN), EPERM);
        ERROR(tunix_inotify_add_watch_at(queue, dir, "/tmp", IN_OPEN), EPERM);
        ERROR(tunix_inotify_add_watch_at(queue, dir, "escape", IN_OPEN), EPERM);
        CHECK(tunix_inotify_add_watch_at(queue, dir, "allowed", IN_OPEN) > 0);
        CHECK(!tunix_fd_rights_limit(dir, TU_RIGHT_LOOKUP));
        ERROR(tunix_inotify_add_watch_at(queue, dir, ".", IN_OPEN), EPERM);
        CHECK(!tunix_fd_rights_limit(queue, TU_RIGHT_READ));
        ERROR(inotify_rm_watch(queue, 1), EPERM);
        _exit(0);
    }
    join_child(child);
    int fd = open("allowed", O_RDONLY);
    CHECK(fd >= 0 && !close(fd) && !close(dir));
    expect(1, IN_OPEN, NULL);
    finish();
    CHECK(!unlink("allowed") && !unlink("escape"));
}

static void authorization(void) {
    start();
    create("private");
    create("public");
    CHECK(!chmod(".", 0711) && !chmod("private", 0000) && !chmod("public", 0444));
    uint64_t instances = stat_key("max_user_instances");
    uint64_t watches = stat_key("max_user_watches");
    setting("max_user_instances", 1);
    setting("max_user_watches", 1);
    int parent = WATCH("private", IN_OPEN);
    CHECK(parent > 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setgid(1001) && !setuid(1001));
        // Possessing the inherited FD cannot bypass read admission or
        // move new charges for that instance onto the calling user.
        ERROR(WATCH("private", IN_MODIFY), EACCES);
        ERROR(truncate("private", 0), EACCES);
        ERROR(WATCH(".", IN_OPEN), EACCES);
        ERROR(WATCH("public", IN_OPEN), ENOSPC);
        CHECK(!close(queue));
        start();
        ERROR(WATCH("private", IN_OPEN), EACCES);
        CHECK(WATCH("public", IN_OPEN) > 0);
        finish();
        _exit(0);
    }
    join_child(child);
    setting("max_user_instances", instances);
    setting("max_user_watches", watches);
    int fd = open("private", O_RDONLY);
    CHECK(fd >= 0 && !close(fd));
    expect(parent, IN_OPEN, NULL);
    finish();
    CHECK(!chmod(".", 0700) && !unlink("private") && !unlink("public"));
}

static void cache_pressure(void) {
    uint64_t inodes = stat_key("vm.inode_cache_entries");
    uint64_t names = stat_key("vm.dentry_cache_entries");
    uint64_t before = stat_key("vm.metadata_reclaimed");
    setting("vm.inode_cache_entries", 8);
    setting("vm.dentry_cache_entries", 8);

    enum { count = 192 };

    char name[48];
    int marks[count];
    start();
    for (int i = 0; i < count; i++) {
        snprintf(name, sizeof(name), "cached-%d", i);
        create(name);
        marks[i] = WATCH(name, IN_OPEN | IN_DELETE_SELF);
        CHECK(marks[i] > 0);
    }
    CHECK(stat_key("vm.metadata_reclaimed") > before);
    for (int i = 0; i < count; i++) {
        snprintf(name, sizeof(name), "cached-%d", i);
        CHECK(WATCH(name, IN_OPEN | IN_DELETE_SELF) == marks[i]);
        int fd = open(name, O_RDONLY);
        CHECK(fd >= 0 && !close(fd) && !unlink(name));
        expect(marks[i], IN_OPEN, NULL);
        expect(marks[i], IN_DELETE_SELF, NULL);
        expect(marks[i], IN_IGNORED, NULL);
    }
    finish();
    setting("vm.inode_cache_entries", inodes);
    setting("vm.dentry_cache_entries", names);
}

static void pty_events(void) {
    start();
    int wd = WATCH("/dev/pts", IN_CREATE | IN_DELETE);
    CHECK(wd > 0);
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(master >= 0);
    char path[64];
    CHECK(!ptsname_r(master, path, sizeof(path)) && !strncmp(path, "/dev/pts/", 9));
    expect(wd, IN_CREATE, path + 9);
    CHECK(!close(master));
    // The terminal retirement worker unlinks the slave asynchronously.
    struct pollfd p = {.fd = queue, .events = POLLIN};
    CHECK(poll(&p, 1, 3000) == 1 && (p.revents & POLLIN));
    expect(wd, IN_DELETE, path + 9);
    finish();
}

static void unmount_test(void) {
    const char* path = "/tmp/watch-volume";
    const char* alias = "/tmp/watch-alias";
    CHECK(!mkdir(path, 0700) && !mkdir(alias, 0700));
    struct tunix_mount_request req = {.version = TU_MOUNT_VERSION,
                                      .bytes = sizeof(req),
                                      .operation = TU_MOUNT_OPEN,
                                      .handle = -1,
                                      .rights = TU_MOUNT_RIGHTS,
                                      .allowed_options = TU_MOUNT_OPTIONS};
    strcpy(req.target, "/");
    int mount = tunix_mount_control(&req);
    CHECK(mount >= 0);
    req = (struct tunix_mount_request){.version = TU_MOUNT_VERSION,
                                       .bytes = sizeof(req),
                                       .operation = TU_MOUNT_ADD,
                                       .handle = mount};
    strcpy(req.target, path);
    strcpy(req.source, "disk1p1");
    strcpy(req.type, "fat32");
    CHECK(!tunix_mount_control(&req));
    strcpy(req.target, alias);
    req.options = TU_MOUNT_RO;
    CHECK(!tunix_mount_control(&req));
    start();
    int wd = WATCH(path, IN_OPEN);
    CHECK(wd > 0 && WATCH(alias, IN_OPEN) == wd);
    int object = WATCH("/tmp/watch-alias/hello.txt", IN_OPEN);
    CHECK(object > 0);
    int file = open("/tmp/watch-volume/hello.txt", O_RDONLY);
    CHECK(file >= 0);
    expect(wd, IN_OPEN, "HELLO.TXT");
    expect(object, IN_OPEN, NULL);
    req = (struct tunix_mount_request){.version = TU_MOUNT_VERSION,
                                       .bytes = sizeof(req),
                                       .operation = TU_MOUNT_REMOVE,
                                       .handle = mount};
    strcpy(req.target, path);
    ERROR(tunix_mount_control(&req), EBUSY);
    empty();
    CHECK(!close(file));
    strcpy(req.target, alias);
    CHECK(!tunix_mount_control(&req));
    empty();
    // A read-only alias can disappear without retiring either inode.
    CHECK(WATCH(path, IN_CREATE | IN_DELETE | IN_MOVE | IN_MODIFY) == wd);
    CHECK(WATCH("/tmp/watch-volume/hello.txt", IN_OPEN) == object);
    file = open("/tmp/watch-volume/Watch file.txt", O_CREAT | O_WRONLY, 0600);
    CHECK(file >= 0 && write(file, "test", 4) == 4 && !close(file));
    expect(wd, IN_CREATE, "Watch file.txt");
    expect(wd, IN_MODIFY, "Watch file.txt");
    int file_wd = WATCH("/tmp/watch-volume/watch file.txt", IN_MOVE_SELF | IN_DELETE_SELF);
    CHECK(file_wd > 0);
    CHECK(!rename("/tmp/watch-volume/WATCH FILE.TXT", "/tmp/watch-volume/New file.txt"));
    uint32_t move = expect(wd, IN_MOVED_FROM, "Watch file.txt");
    CHECK(move == expect(wd, IN_MOVED_TO, "New file.txt"));
    expect(file_wd, IN_MOVE_SELF, NULL);
    CHECK(WATCH("/tmp/watch-volume/new FILE.TXT", IN_DELETE_SELF) == file_wd);
    CHECK(!unlink("/tmp/watch-volume/new file.txt"));
    expect(file_wd, IN_DELETE_SELF, NULL);
    expect(file_wd, IN_IGNORED, NULL);
    expect(wd, IN_DELETE, "New file.txt");
    strcpy(req.target, path);
    CHECK(!tunix_mount_control(&req));
    // Ordering across different inodes is deliberately unspecified.
    int first = 0;
    struct inotify_event event;
    CHECK(read(queue, &event, sizeof(event)) == sizeof(event));
    CHECK(event.mask == IN_UNMOUNT && (event.wd == wd || event.wd == object));
    first = event.wd;
    int other = first == wd ? object : wd;
    expect(first, IN_IGNORED, NULL);
    expect(other, IN_UNMOUNT, NULL);
    expect(other, IN_IGNORED, NULL);
    // Remount before closing this instance. A new inode with the same volume
    // and name must never revive a watch from the retired publication.
    empty();
    req.operation = TU_MOUNT_ADD;
    strcpy(req.source, "disk1p1");
    strcpy(req.type, "fat32");
    CHECK(!tunix_mount_control(&req));
    file = open("/tmp/watch-volume/hello.txt", O_RDONLY);
    CHECK(file >= 0 && !close(file));
    empty();
    int fresh = WATCH("/tmp/watch-volume/hello.txt", IN_OPEN);
    CHECK(fresh > 0 && fresh != wd && fresh != object);
    file = open("/tmp/watch-volume/hello.txt", O_RDONLY);
    CHECK(file >= 0 && !close(file));
    expect(fresh, IN_OPEN, NULL);
    req.operation = TU_MOUNT_REMOVE;
    req.source[0] = req.type[0] = 0;
    CHECK(!tunix_mount_control(&req));
    expect(fresh, IN_UNMOUNT, NULL);
    expect(fresh, IN_IGNORED, NULL);
    finish();
    CHECK(!close(mount) && !rmdir(alias) && !rmdir(path));
}
#endif

int main(int argc, char** argv) {
    if (argc == 3) {
        ERROR(fcntl(atoi(argv[1]), F_GETFD), EBADF);
        CHECK(fcntl(atoi(argv[2]), F_GETFD) == 0);
        create("inherited");
        CHECK(!unlink("inherited"));
        return 0;
    }
    char exe[4096];
    CHECK(realpath(argv[0], exe));
    program = exe;
    int original = open(".", O_RDONLY | O_DIRECTORY);
#ifdef __tunix__
    char path[] = "/tmp/inotify-XXXXXX";
    uint64_t watches = stat_key("watches"), instances = stat_key("instances");
    uint64_t bytes = stat_key("queue_bytes");
#else
    char path[] = "inotify-XXXXXX";
#endif
    CHECK(original >= 0 && mkdtemp(path) && !chdir(path));
    trace();
    masks();
    moves();
    concurrent_moves();
    readiness();
    metadata();
    transfer();
    dprintf(1, "inotify trace, masks, rename and readiness passed\n");
    inheritance();
    blocking();
    readers();
    mapped();
    stress();
    dprintf(1, "inotify fork, exec, waits, concurrent retirement and queue packing passed\n");
#ifdef __tunix__
    tools();
    pressure();
    delegated();
    authorization();
    cache_pressure();
    pty_events();
    unmount_test();
    dprintf(1, "inotify quota, overflow, capability and unmount passed\n");
#endif
#ifdef __tunix__
    CHECK(stat_key("watches") == watches && stat_key("instances") == instances &&
          stat_key("queue_bytes") == bytes);
#endif
    CHECK(!fchdir(original) && !close(original) && !rmdir(path));
    dprintf(1, "inotify VFS qualification passed\n");
    return 0;
}

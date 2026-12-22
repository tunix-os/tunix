// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Deliberately drive the native endpoint below libfuse. Each phase runs on
// a private, disposable mount. The provider never observes a host path.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __tunix__
#include <fuse3/fuse_kernel.h>
#include <tunix/mount_namespace.h>
#include <tunix/userfs.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            dprintf(2, "userfs transport %d: %s (errno %d)\n", __LINE__, #expr, errno);            \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)
#define ERROR(expr, code)                                                                          \
    do {                                                                                           \
        errno = 0;                                                                                 \
        CHECK((expr) == -1 && errno == (code));                                                    \
    } while (0)

static char path[] = "/tmp/endpoint.XXXXXXXX";
static int fd;
static struct tunix_userfs_slot slot;
static int held[2];

static int mount_provider(int dir, unsigned flags) {
    const struct tunix_userfs_options options = {
        .version = TU_UF_VERSION, .flags = flags, .max_pages = 8};
    return tunix_userfs(TU_UF_MOUNT, dir, (uintptr_t)&options, sizeof(options));
}

static long send_packet(uint64_t id, int status, const void* payload, size_t size) {
    struct fuse_out_header* h = (void*)slot.address;
    *h = (struct fuse_out_header){sizeof(*h) + size, status, id};
    if (size)
        memcpy(h + 1, payload, size);
    return tunix_userfs(TU_UF_REPLY, fd, slot.address, h->len);
}

static struct fuse_in_header receive_packet(void) {
    long rc = tunix_userfs(TU_UF_RECEIVE, fd, slot.address, slot.capacity);
    if (rc < 0 && errno == ENODEV)
        _exit(0);
    CHECK(rc >= (long)sizeof(struct fuse_in_header) && (size_t)rc <= slot.capacity);
    struct fuse_in_header h = *(struct fuse_in_header*)slot.address;
    CHECK(h.len == rc && h.unique);
    return h;
}

static void ordinary_user(void) {
    CHECK(!setgid(1000) && !setuid(1000));
}

static void provider(int ready, int crash) {
    ordinary_user();
    int dir = open(path, O_DIRECTORY | O_RDONLY);
    CHECK(dir >= 0);
    ERROR(mount_provider(dir, TU_UF_ALLOW_OTHER), EPERM);
    CHECK(!fchmod(dir, 0777));
    ERROR(mount_provider(dir, 0), EACCES);
    CHECK(!fchmod(dir, 0700));
    fd = mount_provider(dir, crash ? TU_UF_AUTO_UNMOUNT : 0);
    CHECK(fd >= 0 && !close(dir));
    CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC);
    ERROR(tunix_userfs(TU_UF_MAP, fd, 0, sizeof(slot)), EFAULT);
    CHECK(!tunix_userfs(TU_UF_MAP, fd, (uintptr_t)&slot, sizeof(slot)));
    struct tunix_userfs_stats stats;
    CHECK(!tunix_userfs(TU_UF_QUERY, fd, (uintptr_t)&stats, sizeof(stats)));
    CHECK(stats.slots == 1 && !stats.outstanding);
    struct tunix_userfs_slot spare;
    CHECK(!tunix_userfs(TU_UF_MAP, fd, (uintptr_t)&spare, sizeof(spare)));
    CHECK(spare.address != slot.address && spare.capacity == slot.capacity);
    ERROR(tunix_userfs(TU_UF_UNMAP, fd, spare.address, 1), EINVAL);
    CHECK(!tunix_userfs(TU_UF_UNMAP, fd, spare.address, 0));
    ERROR(tunix_userfs(TU_UF_UNMAP, fd, spare.address, 0), EINVAL);
    ERROR(tunix_userfs(TU_UF_RECEIVE, fd, spare.address, spare.capacity), EINVAL);
    CHECK(!tunix_userfs(TU_UF_QUERY, fd, (uintptr_t)&stats, sizeof(stats)));
    CHECK(stats.slots == 1);
    ERROR(tunix_userfs(TU_UF_RECEIVE, fd, slot.address + 1, slot.capacity), EINVAL);
    struct fuse_in_header init = receive_packet();
    CHECK(init.opcode == FUSE_INIT && init.nodeid == 0);
    struct fuse_init_out out = {.major = 7, .minor = 38, .max_write = 8192};
    CHECK(send_packet(init.unique, 0, &out, sizeof(out)) > 0);
    ERROR(send_packet(init.unique, 0, &out, sizeof(out)), ENOENT);
    struct stat s;
    ERROR(stat(path, &s), EDEADLK);

    // Inherited descriptors and copied addresses convey no provider role.
    pid_t copy = fork();
    CHECK(copy >= 0);
    if (!copy) {
        CHECK(*(volatile uint32_t*)slot.address == 0);
        *(volatile uint32_t*)slot.address = 0xaabbccdd;
        ERROR(tunix_userfs(TU_UF_STOP, fd, 0, 0), EPERM);
        ERROR(tunix_userfs(TU_UF_REPLY, fd, slot.address, 16), EPERM);
        _exit(0);
    }
    int rc;
    CHECK(waitpid(copy, &rc, 0) == copy && rc == 0);
    CHECK(*(volatile uint32_t*)slot.address == sizeof(out) + sizeof(struct fuse_out_header));
    CHECK(write(ready, "Y", 1) == 1);
    close(ready);
    unsigned char value = crash ? 'C' : 'A';
    struct fuse_attr attrs = {
        .ino = 2, .mode = S_IFREG | 0600, .nlink = 1, .size = 4096, .uid = 1000, .gid = 1000};
    unsigned mutations = 0, expiries = 0;
    int notified = 0, require_handle = 0;
    for (;;) {
        struct fuse_in_header h = receive_packet();
        const char* name = (char*)(slot.address + sizeof(h));
        switch (h.opcode) {
        case FUSE_GETATTR: {
            if (h.nodeid == 2 && require_handle) {
                struct fuse_getattr_in input;
                memcpy(&input, name, sizeof(input));
                CHECK(input.getattr_flags == FUSE_GETATTR_FH && input.fh == 19);
                require_handle = 0;
            }
            struct fuse_attr_out a = {.attr_valid = 3600, .attr = attrs};
            if (h.nodeid == 1) {
                a.attr.ino = 1;
                a.attr.mode = S_IFDIR | 01777;
                a.attr.uid = 0;
            } else if (h.nodeid == 7) {
                a.attr.ino = 7;
                a.attr.uid = 0;
            }
            CHECK(send_packet(h.unique, 0, &a, sizeof(a)) > 0);
            break;
        }
        case FUSE_LOOKUP: {
            if (!strcmp(name, "short")) {
                ERROR(send_packet(h.unique, 0, &value, 1), EINVAL);
                break;
            }
            if (!strcmp(name, "invalid")) {
                ERROR(send_packet(h.unique, 1, NULL, 0), EINVAL);
                ERROR(send_packet(h.unique, -ENOENT, NULL, 0), ENOENT);
                break;
            }
            if (!strcmp(name, "wait")) {
                CHECK(crash);
                if (crash == 2) {
                    // A child holds an inherited endpoint across provider
                    // exec. The waiting caller must wake before that child
                    // closes the descriptor or the pipe handshake deadlocks.
                    pid_t holder = fork();
                    CHECK(holder >= 0);
                    if (!holder) {
                        char ack;
                        close(held[1]);
                        alarm(8);
                        CHECK(read(held[0], &ack, 1) == 1);
                        _exit(0);
                    }
                    execl("/bin/sh", "sh", "-c", "exit 0", (char*)NULL);
                    _exit(2);
                }
                _exit(0);
            }
            struct fuse_entry_out e = {.nodeid = 2,
                                       .generation = 1,
                                       .entry_valid = 3600,
                                       .attr_valid = 3600,
                                       .attr = attrs};
            if (!strcmp(name, "bad"))
                e.attr.mode = S_IFCHR | 0666;
            if (!strcmp(name, "again"))
                e.nodeid = 6;
            if (!strcmp(name, "sticky")) {
                e.nodeid = e.attr.ino = 7;
                e.attr_valid = 0;
            }
            if (!strcmp(name, "zero")) {
                e.entry_valid = 0;
                e.nodeid = 3 + expiries++;
            }
            if ((!strcmp(name, "negative") && !notified) || (!strcmp(name, "gone") && notified))
                e.nodeid = 0;
            CHECK(send_packet(h.unique, 0, &e, sizeof(e)) > 0);
            break;
        }
        case FUSE_OPENDIR:
        case FUSE_OPEN: {
            struct fuse_open_out o = {.fh = 19, .open_flags = FOPEN_KEEP_CACHE};
            CHECK(send_packet(h.unique, 0, &o, sizeof(o)) > 0);
            break;
        }
        case FUSE_READ:
            if (h.nodeid == 6) {
                CHECK(send_packet(h.unique, -EAGAIN, NULL, 0) > 0);
                break;
            }
            CHECK(send_packet(h.unique, 0, &value, 1) > 0);
            ERROR(send_packet(h.unique, 0, &value, 1), ENOENT);
            break;
        case FUSE_STATFS: {
            struct fuse_notify_inval_inode_out ino = {.ino = 2, .off = 0, .len = 4096};

            struct {
                struct fuse_notify_inval_entry_out entry;
                char name[9];
            } lost = {{.parent = 1, .namelen = 8}, "negative"};

            struct {
                struct fuse_notify_delete_out entry;
                char name[5];
            } removed = {{.parent = 1, .child = 2, .namelen = 4}, "gone"};

            notified = 1;
            CHECK(send_packet(0, FUSE_NOTIFY_INVAL_ENTRY, &lost, sizeof(lost.entry) + 9) > 0);
            CHECK(send_packet(0, FUSE_NOTIFY_DELETE, &removed, sizeof(removed.entry) + 5) > 0);
            value = 'B';
            CHECK(send_packet(0, FUSE_NOTIFY_INVAL_INODE, &ino, sizeof(ino)) > 0);
            struct fuse_statfs_out data = {.st = {.bsize = 4096, .blocks = 1234}};
            CHECK(send_packet(h.unique, 0, &data, sizeof(data)) > 0);
            break;
        }
        case FUSE_WRITE: {
            // The provider could have committed by the time the client is
            // interrupted. Never allow the operation to be issued twice.
            value = 'X';
            require_handle = 1;
            CHECK(++mutations == 1 && kill(h.pid, SIGUSR1) == 0);
            struct fuse_in_header follow = receive_packet();
            CHECK(follow.opcode == FUSE_INTERRUPT);
            CHECK(!follow.pid && follow.uid == getuid() && follow.gid == getgid());
            struct fuse_write_out written = {.size = 1};
            ERROR(send_packet(h.unique, 0, &written, sizeof(written)), ENOENT);
            break;
        }
        case FUSE_FORGET:
            CHECK(!h.pid && h.uid == getuid() && h.gid == getgid());
            break;
        default:
            CHECK(send_packet(h.unique, -ENOSYS, NULL, 0) > 0);
            break;
        }
    }
}

static pid_t launch(int crash) {
    int ready[2];
    CHECK(!pipe(ready));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(ready[0]);
        provider(ready[1], crash);
        _exit(1);
    }
    close(ready[1]);
    char ack;
    CHECK(read(ready[0], &ack, 1) == 1 && ack == 'Y');
    close(ready[0]);
    return pid;
}

static void signal_handler(int number) {
    (void)number;
}

static void private_view(void) {
    // A copied mount is visible but is not authority over the original
    // connection. An ordinary local detach cannot disturb other views.
    int original = tunix_namespace_open(TU_NS_RIGHTS);
    int copy = tunix_namespace_clone(TU_NS_CURRENT, TU_NS_ISOLATE);
    CHECK(original >= 0 && copy >= 0 && !tunix_namespace_enter(copy));
    struct stat mounted, local;
    CHECK(!stat(path, &mounted));
    ERROR(tunix_userfs(TU_UF_ABORT, -1, (uintptr_t)path, strlen(path) + 1), EPERM);
    CHECK(!tunix_userfs(TU_UF_UNMOUNT, -1, (uintptr_t)path, strlen(path) + 1));
    CHECK(!stat(path, &local) && local.st_dev != mounted.st_dev);
    CHECK(!tunix_namespace_enter(original) && !close(copy) && !close(original));
    CHECK(!stat(path, &local) && local.st_dev == mounted.st_dev);
}

int main(void) {
    alarm(15);
    CHECK(mkdtemp(path) && !chown(path, 1000, 1000));
    pid_t pid = launch(0);
    // Even a privileged, unrelated observer does not implicitly consult a
    // private provider. The owner can use its own mounted path.
    struct stat s;
    ERROR(stat(path, &s), EACCES);
    ordinary_user();
    private_view();
    int dir = open(path, O_DIRECTORY | O_RDONLY);
    CHECK(dir >= 0);
    // The name stays valid after the file has changed owners. Sticky
    // directory checks must consult GETATTR before dispatching a mutation.
    CHECK(!fstatat(dir, "sticky", &s, 0) && s.st_uid == getuid());
    ERROR(unlinkat(dir, "sticky", 0), EPERM);
    ERROR(renameat(dir, "sticky", dir, "new"), EPERM);
    CHECK(!fstatat(dir, "sticky", &s, 0) && s.st_uid == 0);
    ERROR(openat(dir, "short", O_RDONLY), EIO);
    ERROR(openat(dir, "bad", O_RDONLY), EIO);
    ERROR(openat(dir, "invalid", O_RDONLY), EIO);
    CHECK(!fstatat(dir, "zero", &s, 0) && s.st_ino == 3);
    CHECK(!fstatat(dir, "zero", &s, 0) && s.st_ino == 4);
    CHECK(!fstatat(dir, "gone", &s, 0));
    ERROR(fstatat(dir, "negative", &s, 0), ENOENT);
    int first = openat(dir, "data", O_RDWR);
    CHECK(first >= 0);
    char c;
    int refused = openat(dir, "again", O_NONBLOCK | O_RDONLY);
    CHECK(refused >= 0);
    ERROR(read(refused, &c, 1), EAGAIN);
    CHECK(!close(refused));
    CHECK(pread(first, &c, 1, 0) == 1 && c == 'A');
    struct statvfs fs;
    CHECK(!fstatvfs(first, &fs) && fs.f_blocks == 1234);
    CHECK(pread(first, &c, 1, 0) == 1 && c == 'B');
    CHECK(!fstatat(dir, "negative", &s, 0));
    ERROR(fstatat(dir, "gone", &s, 0), ENOENT);
    struct sigaction act = {.sa_handler = signal_handler};
    CHECK(!sigaction(SIGUSR1, &act, NULL));
    ERROR(pwrite(first, "X", 1, 0), EIO);
    CHECK(!fstat(first, &s));
    CHECK(pread(first, &c, 1, 0) == 1 && c == 'X');
    ERROR(tunix_userfs(TU_UF_UNMOUNT, -1, (uintptr_t)path, strlen(path) + 1), EBUSY);
    CHECK(!tunix_userfs(TU_UF_ABORT, -1, (uintptr_t)path, strlen(path) + 1));
    int rc = -1;
    CHECK(waitpid(pid, &rc, 0) == pid && !rc);
    CHECK(!close(dir));
    pid = launch(1);
    ERROR(pread(first, &c, 1, 0), ENOTCONN);
    ERROR(close(first), ENOTCONN);
    dir = open(path, O_DIRECTORY | O_RDONLY);
    CHECK(dir >= 0);
    int second = openat(dir, "data", O_RDONLY);
    CHECK(second >= 0 && read(second, &c, 1) == 1 && c == 'C');
    ERROR(openat(dir, "wait", O_RDONLY), ENOTCONN);
    CHECK(waitpid(pid, &rc, 0) == pid && !rc);
    ERROR(pread(second, &c, 1, 0), ENOTCONN);
    ERROR(close(second), ENOTCONN);
    CHECK(!close(dir));
    CHECK(!pipe(held));
    pid = launch(2);
    close(held[0]);
    dir = open(path, O_DIRECTORY | O_RDONLY);
    CHECK(dir >= 0);
    ERROR(openat(dir, "wait", O_RDONLY), ENOTCONN);
    CHECK(waitpid(pid, &rc, 0) == pid && !rc);
    CHECK(write(held[1], "Y", 1) == 1);
    close(held[1]);
    CHECK(!close(dir));
    CHECK(!rmdir(path));
    puts("Userfs endpoint isolation, notification, interruption and restart passed");
    return 0;
}
#endif

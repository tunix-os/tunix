// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// External libfuse event loop. A single worker deliberately completes the
// second pread before the first, after freeing the first request buffer.
#define FUSE_USE_VERSION 31
#include <fuse_lowlevel.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            dprintf(2, "async FUSE %d: %s (errno %d)\n", __LINE__, #expr, errno);                  \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)
static fuse_req_t pending;
static off_t pending_offset;
static int client_fd;

static struct stat metadata(fuse_ino_t ino) {
    return (struct stat){.st_ino = ino,
                         .st_uid = getuid(),
                         .st_gid = getgid(),
                         .st_nlink = 1,
                         .st_mode = ino == FUSE_ROOT_ID ? S_IFDIR | 0500 : S_IFREG | 0400,
                         .st_size = 2};
}

static void lookup(fuse_req_t request, fuse_ino_t parent, const char* name) {
    if (parent != FUSE_ROOT_ID || strcmp(name, "file")) {
        fuse_reply_err(request, ENOENT);
        return;
    }
    struct fuse_entry_param e = {.ino = 2, .attr = metadata(2)};
    CHECK(!fuse_reply_entry(request, &e));
}

static void attributes(fuse_req_t request, fuse_ino_t ino, struct fuse_file_info* file) {
    (void)file;
    struct stat st = metadata(ino);
    CHECK(!fuse_reply_attr(request, &st, 1));
}

static void opened(fuse_req_t request, fuse_ino_t ino, struct fuse_file_info* file) {
    CHECK(ino == 2);
    file->direct_io = 1;
    CHECK(!fuse_reply_open(request, file));
}

static void read_byte(fuse_req_t request, fuse_ino_t ino, size_t bytes, off_t offset,
                      struct fuse_file_info* file) {
    (void)file;
    CHECK(ino == 2 && bytes == 1 && (offset == 0 || offset == 1));
    if (!pending) {
        pending = request;
        pending_offset = offset;
        return;
    }
    CHECK(pending_offset != offset);
    CHECK(!fuse_reply_buf(request, "AB" + offset, 1));
    CHECK(!fuse_reply_buf(pending, "AB" + pending_offset, 1));
    pending = NULL;
}

static void* second(void* unused) {
    (void)unused;
    char c;
    CHECK(pread(client_fd, &c, 1, 1) == 1 && c == 'B');
    return NULL;
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    const struct fuse_lowlevel_ops operations = {
        .lookup = lookup, .getattr = attributes, .open = opened, .read = read_byte};
    struct fuse_args args = FUSE_ARGS_INIT(1, argv);
    struct fuse_session* session = fuse_session_new(&args, &operations, sizeof(operations), NULL);
    CHECK(session && !fuse_session_mount(session, argv[1]));
    int fd = fuse_session_fd(session);
    pid_t client = fork();
    CHECK(client >= 0);
    if (!client) {
        close(fd);
        int dir = open(argv[1], O_DIRECTORY | O_RDONLY);
        CHECK(dir >= 0);
        client_fd = openat(dir, "file", O_RDONLY);
        CHECK(client_fd >= 0 && !close(dir));
        pthread_t other;
        CHECK(!pthread_create(&other, NULL, second, NULL));
        char c;
        CHECK(pread(client_fd, &c, 1, 0) == 1 && c == 'A');
        CHECK(!pthread_join(other, NULL) && !close(client_fd));
        execlp("fusermount3", "fusermount3", "-u", argv[1], (char*)NULL);
        _exit(2);
    }
    for (;;) {
        struct pollfd p = {fd, POLLIN, 0};
        CHECK(poll(&p, 1, 5000) == 1);
        struct fuse_buf b = {0};
        int n = fuse_session_receive_buf(session, &b);
        CHECK(n >= 0);
        if (n)
            fuse_session_process_buf(session, &b);
        free(b.mem);
        if (!n)
            break;
    }
    int status;
    CHECK(!pending && waitpid(client, &status, 0) == client && !status);
    fuse_session_unmount(session);
    fuse_session_destroy(session);
    fuse_opt_free_args(&args);
    puts("Userfs external event loop and asynchronous replies passed");
    return 0;
}

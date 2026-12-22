// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Test-only loopback. Start in a fresh private backing directory with -f.
// All path components come from the VFS and links are resolved by the client.
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

typedef struct fuse_file_info File;
static int backing;

static const char* local(const char* path) {
    return path[1] ? path + 1 : ".";
}

static int result(ssize_t n) {
    return n < 0 ? -errno : (int)n;
}

static int attributes(const char* path, struct stat* s, File* fi) {
    return result(fi ? fstat(fi->fh, s) : lstat(local(path), s));
}

static int open_file(const char* path, mode_t mode, File* fi) {
    int fd = open(local(path), fi->flags | O_NOFOLLOW, mode);
    if (fd < 0)
        return -errno;
    fi->fh = fd;
    return 0;
}

static int existing(const char* path, File* fi) {
    return open_file(path, 0, fi);
}

static int release(const char* path, File* fi) {
    (void)path;
    return result(close(fi->fh));
}

static int flush(const char* path, File* fi) {
    if (path && !strcmp(path, "/flush-check")) {
        // Leave observable evidence before reporting a close error. The
        // client looks at the backing directory, bypassing the FUSE cache.
        if (pwrite(fi->fh, "F", 1, 0) != 1)
            return -EIO;
        return -ENOSPC;
    }
    return result(close(dup(fi->fh)));
}

static int sync_file(const char* path, int data, File* fi) {
    (void)path;
    return result(data ? fdatasync(fi->fh) : fsync(fi->fh));
}

static int read_file(const char* path, char* b, size_t n, off_t pos, File* fi) {
    (void)path;
    return result(pread(fi->fh, b, n, pos));
}

static int write_file(const char* path, const char* b, size_t n, off_t pos, File* fi) {
    if (path && !strcmp(path, "/refuse"))
        return -ENOSPC;
    if (path && !strcmp(path, "/short"))
        return n / 2;
    if (path && !strcmp(path, "/redirty") && !pos && n && b[0] == 'A') {
        // The snapshot must remain immutable while a client re-dirties the
        // corresponding shared mapping. Handshake outside the served tree.
        char ack;
        int start = open("captured", O_WRONLY);
        if (start < 0 || write(start, b, 1) != 1 || close(start))
            return -EIO;
        int resume = open("resume", O_RDONLY);
        if (resume < 0 || read(resume, &ack, 1) != 1 || close(resume) || b[0] != 'A')
            return -EIO;
    }
    return result(pwrite(fi->fh, b, n, pos));
}

static int resize(const char* p, off_t size, File* f) {
    return result(f ? ftruncate(f->fh, size) : truncate(local(p), size));
}

static int perms(const char* p, mode_t mode, File* f) {
    return result(f ? fchmod(f->fh, mode) : chmod(local(p), mode));
}

static int times(const char* p, const struct timespec stamp[2], File* f) {
    return result(f ? futimens(f->fh, stamp)
                    : utimensat(AT_FDCWD, local(p), stamp, AT_SYMLINK_NOFOLLOW));
}

static int newdir(const char* p, mode_t m) {
    return result(mkdir(local(p), m));
}

static int deldir(const char* p) {
    return result(rmdir(local(p)));
}

static int del(const char* p) {
    return result(unlink(local(p)));
}

static int move(const char* p, const char* q, unsigned flags) {
    return flags ? -EINVAL : result(rename(local(p), local(q)));
}

static int hard(const char* p, const char* q) {
    return result(link(local(p), local(q)));
}

static int soft(const char* p, const char* q) {
    return result(symlink(p, local(q)));
}

static int target(const char* path, char* out, size_t n) {
    ssize_t rc = readlink(local(path), out, n - 1);
    if (rc < 0)
        return -errno;
    out[rc] = 0;
    return 0;
}

static int list(const char* path, void* b, fuse_fill_dir_t emit, off_t start, File* f,
                enum fuse_readdir_flags flags) {
    (void)f;
    (void)flags;
    DIR* d = opendir(local(path));
    if (!d)
        return -errno;
    off_t next = 0;
    for (struct dirent* e; (e = readdir(d));)
        if (++next > start && emit(b, e->d_name, NULL, next, 0))
            break;
    return result(closedir(d));
}

static int get(const char* p, const char* key, char* value, size_t n) {
    return result(lgetxattr(local(p), key, value, n));
}

static int set(const char* p, const char* key, const char* value, size_t n, int flags) {
    return result(lsetxattr(local(p), key, value, n, flags));
}

static int keys(const char* p, char* value, size_t n) {
    return result(llistxattr(local(p), value, n));
}

static int remove_key(const char* p, const char* key) {
    return result(lremovexattr(local(p), key));
}

static void* init(struct fuse_conn_info* conn, struct fuse_config* cfg) {
    // libfuse changes cwd to / even in foreground mode. Never serve that root.
    if (fchdir(backing) || access("ready", F_OK))
        abort();
    cfg->entry_timeout = 1;
    cfg->attr_timeout = 1;
    cfg->negative_timeout = 1;
    if (getenv("UF_WB")) {
        if (!(conn->capable & FUSE_CAP_WRITEBACK_CACHE))
            abort();
        conn->want |= FUSE_CAP_WRITEBACK_CACHE;
    }
    return NULL;
}

int main(int argc, char** argv) {
    const struct fuse_operations ops = {.init = init,
                                        .getattr = attributes,
                                        .create = open_file,
                                        .open = existing,
                                        .release = release,
                                        .flush = flush,
                                        .fsync = sync_file,
                                        .read = read_file,
                                        .write = write_file,
                                        .truncate = resize,
                                        .chmod = perms,
                                        .utimens = times,
                                        .mkdir = newdir,
                                        .rmdir = deldir,
                                        .unlink = del,
                                        .rename = move,
                                        .link = hard,
                                        .symlink = soft,
                                        .readlink = target,
                                        .readdir = list,
                                        .getxattr = get,
                                        .setxattr = set,
                                        .listxattr = keys,
                                        .removexattr = remove_key};
    backing = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (backing < 0 || access("ready", F_OK))
        return 1;
    umask(0);
    int status = fuse_main(argc, argv, &ops, NULL);
    close(backing);
    return status;
}

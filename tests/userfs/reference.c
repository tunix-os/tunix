// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A portable, deterministic filesystem. No backing files, remote I/O or
// privileged mount options influence the comparison between the two kernels.
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const off_t length = 64 * 1024 * 1024 + 37;
static unsigned long rows = 10000, reads, lookups;
static int direct, stall;

static int attributes(const char* path, struct stat* s, struct fuse_file_info* fi) {
    (void)fi;
    __atomic_fetch_add(&lookups, 1, __ATOMIC_RELAXED);
    memset(s, 0, sizeof(*s));
    s->st_uid = getuid();
    s->st_gid = getgid();
    s->st_nlink = 1;
    if (!strcmp(path, "/")) {
        s->st_mode = S_IFDIR | 0555;
        s->st_nlink = 2;
    } else if (!strcmp(path, "/bytes")) {
        s->st_mode = S_IFREG | 0444;
        s->st_size = length;
    } else if (!strcmp(path, "/alias")) {
        s->st_mode = S_IFLNK | 0777;
        s->st_size = 5;
    } else {
        if (stall && !strcmp(path, "/stall")) {
            const char* marker = getenv("UF_ENTERED");
            if (marker) {
                FILE* file = fopen(marker, "w");
                if (!file || fclose(file))
                    return -EIO;
            }
            sleep(stall);
        }
        char* end = NULL;
        if (strncmp(path, "/item-", 6) || !path[6] || strtoul(path + 6, &end, 10) >= rows || *end)
            return -ENOENT;
        s->st_mode = S_IFREG | 0444;
    }
    return 0;
}

static int entries(const char* path, void* buf, fuse_fill_dir_t fill, off_t start,
                   struct fuse_file_info* fi, enum fuse_readdir_flags flags) {
    (void)fi;
    if (strcmp(path, "/") || start < 0)
        return -EINVAL;
    static const char* first[] = {".", "..", "bytes", "alias"};
    for (unsigned long i = start; i < rows + 4; ++i) {
        char name[64];
        if (i < 4)
            snprintf(name, sizeof(name), "/%s", first[i]);
        else
            snprintf(name, sizeof(name), "/item-%lu", i - 4);
        struct stat s;
        int plus = (flags & FUSE_READDIR_PLUS) && i >= 2 && !attributes(name, &s, NULL);
        if (fill(buf, name + 1, plus ? &s : NULL, i + 1, plus ? FUSE_FILL_DIR_PLUS : 0))
            break;
    }
    return 0;
}

static int target(const char* path, char* buf, size_t size) {
    if (strcmp(path, "/alias") || size < 6)
        return -EINVAL;
    memcpy(buf, "bytes", 6);
    return 0;
}

static int opened(const char* path, struct fuse_file_info* fi) {
    fi->fh = !strcmp(path, "/bytes");
    fi->direct_io = direct;
    fi->keep_cache = !direct;
    return 0;
}

static int content(const char* path, char* buf, size_t n, off_t at, struct fuse_file_info* fi) {
    (void)path;
    __atomic_fetch_add(&reads, 1, __ATOMIC_RELAXED);
    if (!fi->fh || at < 0 || at >= length)
        return 0;
    if (n > (size_t)(length - at))
        n = length - at;
    size_t done = 0;
    while (done < n) {
        size_t run = 4096 - ((at + done) % 4096);
        if (run > n - done)
            run = n - done;
        memset(buf + done, 1 + ((at + done) / 4096) % 251, run);
        done += run;
    }
    return n;
}

static void stopped(void* unused) {
    (void)unused;
    printf("userfs provider reads=%lu attributes=%lu\n", reads, lookups);
}

int main(int argc, char** argv) {
    direct = getenv("UF_DIRECT") != NULL;
    if (getenv("UF_STALL"))
        stall = atoi(getenv("UF_STALL"));
    if (getenv("UF_ROWS"))
        rows = strtoul(getenv("UF_ROWS"), NULL, 10);
    const struct fuse_operations ops = {.getattr = attributes,
                                        .readdir = entries,
                                        .readlink = target,
                                        .open = opened,
                                        .read = content,
                                        .destroy = stopped};
    return fuse_main(argc, argv, &ops, NULL);
}

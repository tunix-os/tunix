// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Model atomic-save editors and package upgrades. Independent workers share
// the two directories, so they contend on HTree leaves and inode table blocks.
// Every old descriptor must continue to select the original, unlinked inode.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static unsigned worker, revision;

static void fail(unsigned line, const char* check) {
    fprintf(stderr, "namespace-stress:%u worker=%u revision=%u: %s (%s)\n", line, worker, revision,
            check, strerror(errno));
    exit(1);
}

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr))                                                                               \
            fail(__LINE__, #expr);                                                                 \
    } while (0)

// The payload crosses both an inode and a filesystem block boundary.
// The user attribute needs an external block on the test image.
struct document {
    unsigned char contents[4159];
    unsigned char tag[357];
};

static void stamp(struct document* doc, unsigned slot, unsigned version) {
    unsigned state = (worker << 24) ^ (slot << 16) ^ version ^ 0x12345678u;
    unsigned char* bytes = (unsigned char*)doc;
    for (size_t i = 0; i < sizeof(*doc); i++) {
        state = state * 1664525u + 1013904223u;
        bytes[i] = state >> 24;
    }
}

static void verify(int fd, unsigned slot, unsigned version, int links) {
    struct document expected, found;
    struct stat st;
    stamp(&expected, slot, version);
    CHECK(fd >= 0);
    CHECK(fstat(fd, &st) == 0 && (unsigned long)st.st_nlink == (unsigned)links);
    CHECK(st.st_size == (off_t)sizeof(found.contents));
    CHECK(pread(fd, found.contents, sizeof(found.contents), 0) == sizeof(found.contents));
    CHECK(fgetxattr(fd, "user.revision", found.tag, sizeof(found.tag)) == sizeof(found.tag));
    CHECK(!memcmp(&found, &expected, sizeof(found)));
    CHECK(close(fd) == 0);
}

static void save(unsigned slot, unsigned version, const char* dest, const char* alias) {
    char temp[128], hard[128];
    snprintf(temp, sizeof(temp), "staging/new-%u-%u", worker, slot);
    snprintf(hard, sizeof(hard), "staging/hard-%u-%u", worker, slot);
    int old = version ? open(alias, O_RDONLY) : -1;
    CHECK(!version || old >= 0);
    struct document doc;
    stamp(&doc, slot, version);
    int fd = open(temp, O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, doc.contents, sizeof(doc.contents)) == sizeof(doc.contents));
    CHECK(fsetxattr(fd, "user.revision", doc.tag, sizeof(doc.tag), XATTR_CREATE) == 0);
    CHECK(link(temp, hard) == 0);
    CHECK(fsync(fd) == 0);
    CHECK(rename(temp, dest) == 0);
    CHECK(unlink(hard) == 0);
    verify(fd, slot, version, 1);
    if (version)
        verify(old, slot, version - 1, 0);
    else
        CHECK(symlink(dest, alias) == 0);
}

static void run(int check) {
    // Insert enough distinct long names to split previously indexed leaves.
    // The symlinks are deliberately too long for the inline i_block field.
    enum { slots = 32, versions = 3 };

    for (revision = check ? versions : 0; revision <= versions; revision++) {
        for (unsigned slot = 0; slot < slots; slot++) {
            char dest[192], alias[64];
            snprintf(dest, sizeof(dest), "index/save-%u-%u-%0128u", worker, slot, worker + slot);
            snprintf(alias, sizeof(alias), "alias-%u-%u", worker, slot);
            if (revision < versions)
                save(slot, revision, dest, alias);
            else {
                verify(open(alias, O_RDONLY), slot, versions - 1, 1);
                if (check) {
                    CHECK(unlink(dest) == 0);
                    CHECK(unlink(alias) == 0);
                }
            }
        }
    }
}

int main(int argc, char** argv) {
    CHECK(argc == 3 && chdir(argv[1]) == 0);
    int check = !strcmp(argv[2], "check");
    CHECK(check || !strcmp(argv[2], "save"));
    if (!check)
        CHECK(mkdir("staging", 0700) == 0);

    enum { writers = 4 };

    for (worker = 0; worker < writers; worker++) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            run(check);
            _exit(0);
        }
    }
    for (unsigned i = 0; i < writers; i++) {
        int status;
        CHECK(wait(&status) > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    if (check)
        CHECK(rmdir("staging") == 0);
    else {
        int directory = open("index", O_RDONLY | O_DIRECTORY);
        CHECK(directory >= 0 && !fsync(directory) && !close(directory));
    }
    printf("namespace-stress: %s passed\n", argv[2]);
    return 0;
}

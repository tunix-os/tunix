// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "transaction.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void fail(const char* message) {
    fprintf(stderr, "tpkg: %s\n", message);
    exit(1);
}

void io_check(int success, const char* operation) {
    if (!success) {
        fprintf(stderr, "tpkg: %s: %s\n", operation, strerror(errno));
        exit(1);
    }
}

void query(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, NULL, NULL, NULL) != SQLITE_OK)
        fail(sqlite3_errmsg(db));
}

sqlite3_stmt* statement(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
        fail(sqlite3_errmsg(db));
    return stmt;
}

int row(sqlite3_stmt* stmt) {
    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
        fail(sqlite3_errmsg(sqlite3_db_handle(stmt)));
    return rc == SQLITE_ROW;
}

void bind_text(sqlite3_stmt* stmt, int index, const char* value) {
    if (sqlite3_bind_text(stmt, index, value, -1, SQLITE_TRANSIENT) != SQLITE_OK)
        fail(sqlite3_errmsg(sqlite3_db_handle(stmt)));
}

const char* column(sqlite3_stmt* stmt, int index) {
    const unsigned char* text = sqlite3_column_text(stmt, index);
    if (!text || strlen((const char*)text) != (size_t)sqlite3_column_bytes(stmt, index))
        fail("missing or malformed metadata string");
    return (const char*)text;
}

void finish(sqlite3_stmt* stmt) {
    if (sqlite3_finalize(stmt) != SQLITE_OK)
        fail("database statement failed");
}

int valid_name(const char* name) {
    const char* initial = "abcdefghijklmnopqrstuvwxyz0123456789";
    if (!*name || !strchr(initial, *name) || strlen(name) > 128)
        return 0;
    return strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789+_.-") == strlen(name);
}

int valid_path(const char* path) {
    if (!*path || strlen(path) >= 4096)
        return 0;
    while (1) {
        size_t size = strcspn(path, "/");
        if (!size || size > 255 || (size == 1 && !strncmp(path, ".", size)) ||
            (size == 2 && !strncmp(path, "..", size)) || !strncmp(path, ".tpkg-", 6))
            return 0;
        if (!path[size])
            return 1;
        path += size + 1;
    }
}

int path_parent(int root, const char* path, char* leaf) {
    if (!valid_path(path))
        fail("unsafe payload path");
    char copy[4096];
    strcpy(copy, path);
    int dir = dup(root);
    io_check(dir >= 0, "duplicate root");
    char* part = copy;
    for (char* slash; (slash = strchr(part, '/')); part = slash + 1) {
        *slash = 0;
        int child = openat(dir, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int saved = errno;
        close(dir);
        if (child < 0) {
            errno = saved;
            return -1;
        }
        struct stat status;
        io_check(!fstat(child, &status), "inspect payload directory");
        if (status.st_uid != 0 || (status.st_mode & 0022)) {
            fprintf(stderr, "tpkg: untrusted ancestor %s in /%s\n", part, path);
            exit(1);
        }
        dir = child;
    }
    strcpy(leaf, part);
    return dir;
}

int path_stat(int root, const char* path, struct stat* status) {
    char leaf[256];
    int dir = path_parent(root, path, leaf);
    int found = dir < 0 ? -1 : fstatat(dir, leaf, status, AT_SYMLINK_NOFOLLOW);
    int saved = errno;
    if (dir >= 0)
        close(dir);
    if (found < 0 && saved != ENOENT)
        fail("cannot inspect package destination");
    return found == 0;
}

void hash_fd(int fd, char out[65]) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1)
        fail("initialize SHA-256");
    io_check(lseek(fd, 0, SEEK_SET) == 0, "rewind payload");
    char data[32768];
    ssize_t count;
    while ((count = read(fd, data, sizeof(data))) > 0)
        if (EVP_DigestUpdate(ctx, data, (size_t)count) != 1)
            fail("hash payload");
    io_check(count == 0, "read payload");
    unsigned char digest[32];
    unsigned size;
    if (EVP_DigestFinal_ex(ctx, digest, &size) != 1 || size != sizeof(digest))
        fail("finish SHA-256");
    EVP_MD_CTX_free(ctx);
    for (unsigned i = 0; i < sizeof(digest); ++i)
        snprintf(out + 2 * i, 3, "%02x", digest[i]);
    io_check(lseek(fd, 0, SEEK_SET) == 0, "rewind payload");
}

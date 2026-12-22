// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "transaction.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "schema.h"

void transaction_lock(struct transaction* tx, int acquire) {
    struct flock exclusive = {.l_type = acquire ? F_WRLCK : F_UNLCK, .l_whence = SEEK_SET};
    io_check(!fcntl(tx->lock, F_SETLKW, &exclusive), "change package transaction lock");
}

void transaction_open(struct transaction* tx, sqlite3* db) {
    if (geteuid() != 0)
        fail("package database mutation requires root");
    tx->db = db;
    tx->root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    tx->state = open(TPKG_STATE, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    io_check(tx->root >= 0 && tx->state >= 0, "open package root and state");
    struct stat state;
    io_check(!fstat(tx->state, &state), "inspect package state directory");
    if (state.st_uid || (state.st_mode & 0022))
        fail("unsafe package state directory");
    tx->lock = openat(tx->state, "lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    io_check(tx->lock >= 0, "open package transaction lock");
    transaction_lock(tx, 1);
    int result = tpkg_database_configure(db);
    if (result != SQLITE_OK)
        fail(sqlite3_errcode(db) != SQLITE_OK ? sqlite3_errmsg(db) : sqlite3_errstr(result));
    query(db, tpkg_schema);
    if (mkdirat(tx->state, "stage", 0700) && errno != EEXIST)
        io_check(0, "create package staging directory");
    tx->stage = openat(tx->state, "stage", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    io_check(tx->stage >= 0 && !fsync(tx->state), "open and sync staging directory");
    transaction_recover(tx);
}

void transaction_clear(struct transaction* tx) {
    int fd = openat(tx->stage, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    io_check(fd >= 0, "open staging directory contents");
    DIR* files = fdopendir(fd);
    io_check(files != NULL, "enumerate staging directory");
    for (struct dirent* item; (item = readdir(files));) {
        if (strcmp(item->d_name, ".") && strcmp(item->d_name, ".."))
            io_check(!unlinkat(tx->stage, item->d_name, 0), "retire staged file");
    }
    io_check(!closedir(files), "close staging directory");
}

void transaction_begin(struct transaction* tx) {
    transaction_clear(tx);
    query(tx->db, "BEGIN IMMEDIATE");
}

void transaction_remove(struct transaction* tx, const char* name, int purge) {
    sqlite3_stmt* find =
        statement(tx->db, "SELECT 1 FROM packages WHERE name=? AND NOT held"
                          " UNION ALL SELECT 1 FROM owned WHERE name=?2 AND config AND ?3"
                          " AND NOT EXISTS(SELECT 1 FROM packages WHERE name=?1) LIMIT 1");
    bind_text(find, 1, name);
    bind_text(find, 2, name);
    sqlite3_bind_int(find, 3, purge);
    if (!row(find))
        fail("package is not installed or is held");
    finish(find);
    sqlite3_stmt* add = statement(tx->db, "INSERT INTO outgoing VALUES(?,?)");
    bind_text(add, 1, name);
    sqlite3_bind_int(add, 2, purge);
    row(add);
    finish(add);
}

static int changed_config(int root, const char* path, const char* hash, int present) {
    if (!present)
        return 1;
    char leaf[256];
    int dir = path_parent(root, path, leaf);
    if (dir < 0)
        return 1;
    int fd = openat(dir, leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    close(dir);
    if (fd < 0)
        return 1;
    struct stat status;
    char actual[65];
    if (fstat(fd, &status) || !S_ISREG(status.st_mode)) {
        close(fd);
        return 1;
    }
    hash_fd(fd, actual);
    close(fd);
    return strcmp(actual, hash) != 0;
}

static void plan_files(struct transaction* tx) {
    sqlite3* db = tx->db;
    transaction_prepare_transfers(db);
    sqlite3_stmt* files = statement(
        db, "SELECT p.path,p.name,p.kind,p.hash,p.target,p.slot,p.mode,p.config,"
            " o.name,o.hash,o.config,EXISTS(SELECT 1 FROM outgoing WHERE name=o.name),"
            " EXISTS(SELECT 1 FROM incoming WHERE name=o.name),"
            " EXISTS(SELECT 1 FROM file_transfers WHERE recipient=p.name AND donor=o.name)"
            " FROM planned p LEFT JOIN owned o USING(path)"
            " ORDER BY p.path");
    sqlite3_stmt* action = statement(db, "INSERT OR REPLACE INTO actions VALUES(?,?,?,?,?,?,?,?)");
    sqlite3_stmt* prior = statement(db, "SELECT name,kind FROM actions WHERE path=?");
    sqlite3_stmt* existing = statement(db, "SELECT name,hash FROM owned WHERE path=?");
    struct stat stage;
    io_check(!fstat(tx->stage, &stage), "check staging device");
    while (row(files)) {
        const char *name = column(files, 1), *path = column(files, 0);
        const char *kind = column(files, 2), *hash = column(files, 3);
        int directory = !strcmp(kind, "directory");
        int owned = sqlite3_column_type(files, 8) != SQLITE_NULL;
        int config = sqlite3_column_int(files, 7);
        struct stat status;
        int present = path_stat(tx->root, path, &status);
        if (present && status.st_dev != stage.st_dev)
            fail("package payload destination crosses a filesystem boundary");
        if (directory) {
            if (owned ||
                (present && (!S_ISDIR(status.st_mode) || status.st_uid || (status.st_mode & 0022))))
                fail("package directory conflicts with existing path");
        } else if (owned && strcmp(name, column(files, 8))) {
            // The donor must leave this version of the transaction. If it
            // stays installed, its successor must drop the file and the
            // recipient must explicitly cover the old version.
            if (!sqlite3_column_int(files, 11) || sqlite3_column_int(files, 10) ||
                (sqlite3_column_int(files, 12) && !sqlite3_column_int(files, 13)))
                fail("package path is owned by another package");
        }
        char review[4096];
        if (config &&
            ((!owned && present) || (owned && sqlite3_column_int(files, 10) &&
                                     changed_config(tx->root, path, column(files, 9), present)))) {
            if (owned && !strcmp(hash, column(files, 9)))
                continue;
            if (snprintf(review, sizeof(review), "%s.tpkg-new", path) >= (int)sizeof(review) ||
                !valid_path(review))
                fail("configuration review file exceeds the path limit");
            if (path_stat(tx->root, review, &status)) {
                bind_text(existing, 1, review);
                if (!row(existing) || strcmp(name, column(existing, 0)) ||
                    changed_config(tx->root, review, column(existing, 1), 1))
                    fail("configuration review file has local changes");
                sqlite3_reset(existing);
            }
            if (!owned) {
                bind_text(action, 1, path);
                bind_text(action, 2, name);
                bind_text(action, 3, "keep-config");
                bind_text(action, 4, hash);
                bind_text(action, 5, "");
                bind_text(action, 6, "");
                sqlite3_bind_int(action, 7, sqlite3_column_int(files, 6));
                sqlite3_bind_int(action, 8, 1);
                row(action);
                sqlite3_reset(action);
            }
            path = review;
            config = 0;
        } else if (!directory && !owned && present) {
            fail("package payload would overwrite an unmanaged file");
        } else if (!directory && present && S_ISDIR(status.st_mode)) {
            fail("package payload would overwrite a directory");
        }

        bind_text(prior, 1, path);
        if (row(prior) && strcmp(column(prior, 0), name) &&
            (!directory || strcmp(column(prior, 1), "directory")))
            fail("package payload paths collide");
        sqlite3_reset(prior);
        bind_text(action, 1, path);
        for (int i = 1; i <= 5; ++i)
            bind_text(action, i + 1, column(files, i));
        sqlite3_bind_int(action, 7, sqlite3_column_int(files, 6));
        sqlite3_bind_int(action, 8, config);
        row(action);
        sqlite3_reset(action);
    }
    finish(existing);
    finish(prior);
    finish(action);
    finish(files);
    query(db, "DROP TABLE file_transfers");

    // Keep explicit configuration ownership after a normal remove. The
    // retained vendor hash is also the comparison base for a future add.
    query(db, "INSERT INTO actions SELECT o.path,o.name,'delete','','','',0,0"
              " FROM owned o JOIN outgoing x ON x.name=o.name"
              " WHERE (NOT o.config OR x.purge) AND o.path NOT IN (SELECT path FROM actions)");
}

static int same_inode(const struct stat* a, const struct stat* b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

/* Keep the actual parent inodes alive through the fence. A repeated pathname
 * lookup could reach a different directory after a rename. A full batch is
 * safe to flush early because the WAL intent and staging links are still live. */
struct directory_batch {
    struct {
        dev_t dev;
        ino_t ino;
        int fd;
    } parents[8];

    unsigned count;
};

static void flush_directories(struct directory_batch* batch) {
    for (unsigned i = 0; i < batch->count; ++i) {
        io_check(!fsync(batch->parents[i].fd), "sync package destination directory");
        io_check(!close(batch->parents[i].fd), "close synced package directory");
    }
    batch->count = 0;
}

static void retain_directory(struct directory_batch* batch, int fd) {
    struct stat status;
    io_check(!fstat(fd, &status), "identify package destination parent");
    for (unsigned i = 0; i < batch->count; ++i) {
        if (batch->parents[i].dev == status.st_dev && batch->parents[i].ino == status.st_ino) {
            io_check(!close(fd), "close duplicate package directory");
            return;
        }
    }
    if (batch->count == sizeof(batch->parents) / sizeof(batch->parents[0]))
        flush_directories(batch);
    unsigned slot = batch->count++;
    batch->parents[slot].dev = status.st_dev;
    batch->parents[slot].ino = status.st_ino;
    batch->parents[slot].fd = fd;
}

static void publish_file(struct transaction* tx, int dir, const char* leaf, const char* slot) {
    struct stat source, destination, temp;
    io_check(!fstatat(tx->stage, slot, &source, AT_SYMLINK_NOFOLLOW), "inspect staged file");
    if (!fstatat(dir, leaf, &destination, AT_SYMLINK_NOFOLLOW) && same_inode(&source, &destination))
        return;
    char temporary[48];
    snprintf(temporary, sizeof(temporary), ".tpkg-%s", slot);
    if (linkat(tx->stage, slot, dir, temporary, 0)) {
        if (errno != EEXIST || fstatat(dir, temporary, &temp, AT_SYMLINK_NOFOLLOW) ||
            !same_inode(&source, &temp))
            io_check(0, "publish staged inode link");
    }
    io_check(!renameat(dir, temporary, dir, leaf), "publish replacement inode");
}

void transaction_recover(struct transaction* tx) {
    sqlite3* db = tx->db;
    sqlite3_stmt* pending = statement(db, "SELECT 1 FROM pending");
    int active = row(pending);
    finish(pending);
    if (!active) {
        cap_finish_updates(db);
        return;
    }
    cap_prepare_updates(db);
    sqlite3_stmt* work = statement(db, "SELECT path,kind,slot,mode FROM actions ORDER BY path");
    struct directory_batch batch = {0};
    while (row(work)) {
        const char *path = column(work, 0), *kind = column(work, 1);
        if (!strcmp(kind, "keep-config"))
            continue;
        char leaf[256];
        int dir = path_parent(tx->root, path, leaf);
        if (dir < 0 && errno == ENOENT && !strcmp(kind, "delete"))
            continue;
        io_check(dir >= 0, "open package destination parent");
        if (!strcmp(kind, "directory")) {
            mode_t mode = (mode_t)sqlite3_column_int(work, 3);
            mode_t previous_mask = umask(0);
            int created = !mkdirat(dir, leaf, mode);
            int saved = errno;
            umask(previous_mask);
            errno = saved;
            if (!created && errno != EEXIST)
                io_check(0, "create package directory");
            struct stat status;
            io_check(!fstatat(dir, leaf, &status, AT_SYMLINK_NOFOLLOW) && S_ISDIR(status.st_mode) &&
                         !status.st_uid && !(status.st_mode & 0022),
                     "validate package directory");
        } else if (!strcmp(kind, "delete")) {
            if (unlinkat(dir, leaf, 0) && errno != ENOENT)
                io_check(0, "remove installed file");
        } else {
            publish_file(tx, dir, leaf, column(work, 2));
        }
        retain_directory(&batch, dir);
    }
    flush_directories(&batch);
    finish(work);
    query(
        db,
        "BEGIN IMMEDIATE;"
        "DELETE FROM owned WHERE path IN (SELECT path FROM actions);"
        "INSERT INTO owned SELECT path,name,CASE kind WHEN 'keep-config' THEN 'file' ELSE kind END,hash,target,mode,config"
        " FROM actions WHERE kind NOT IN ('directory','delete');"
        "DELETE FROM packages WHERE name IN (SELECT name FROM outgoing)"
        " AND name NOT IN (SELECT name FROM incoming);"
        "INSERT INTO packages(name,manifest,manual) SELECT name,manifest,manual"
        " FROM incoming WHERE true ON CONFLICT(name) DO UPDATE SET"
        " manifest=excluded.manifest,manual=excluded.manual;"
        // A local replacement (even at the same version) loses the previous
        // publisher. Recovery commits provenance together with file ownership.
        "DELETE FROM package_origin WHERE name IN (SELECT name FROM outgoing UNION SELECT name FROM incoming);"
        "INSERT INTO package_origin SELECT * FROM incoming_origin;"
        "DELETE FROM incoming_origin;"
        "DELETE FROM actions;DELETE FROM planned;DELETE FROM incoming;"
        "DELETE FROM outgoing;DELETE FROM pending;COMMIT;");
    cap_finish_updates(db);
    transaction_clear(tx);
}

void transaction_commit(struct transaction* tx) {
    transaction_dependencies(tx);
    plan_files(tx);
    io_check(!fsync(tx->stage), "sync prepared package inode names");
    query(tx->db, "INSERT INTO pending VALUES(1); COMMIT;");
    puts("tpkg: transaction prepared");
    fflush(stdout);
    transaction_recover(tx);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "transaction.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char* read_seed(const char* path) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat status;
    io_check(fd >= 0 && !fstat(fd, &status) && S_ISREG(status.st_mode),
             "open image registration seed");
    if (status.st_size <= 0 || status.st_size > TPKG_MAX_JSON)
        fail("image registration seed has an invalid size");
    size_t size = status.st_size;
    char* seed = malloc(size + 1);
    if (!seed)
        fail("allocate image registration seed");
    for (size_t done = 0; done < size;) {
        ssize_t got = read(fd, seed + done, size - done);
        io_check(got > 0, "read image registration seed");
        done += (size_t)got;
    }
    if (memchr(seed, 0, size))
        fail("NUL in image registration seed");
    seed[size] = 0;
    close(fd);
    return seed;
}

static int verify_path(struct transaction* tx, const char* path, const char* kind, const char* hash,
                       const char* target, int mode) {
    struct stat status;
    if (!path_stat(tx->root, path, &status) || (status.st_mode & 07777) != (mode_t)mode)
        return 0;
    char leaf[256];
    int dir = path_parent(tx->root, path, leaf);
    io_check(dir >= 0, "open registration parent");
    int match = 0;
    if (!strcmp(kind, "file") && S_ISREG(status.st_mode)) {
        int fd = openat(dir, leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        io_check(fd >= 0, "open registered payload");
        char actual[65];
        hash_fd(fd, actual);
        match = !strcmp(hash, actual);
        close(fd);
    } else if (!strcmp(kind, "link") && S_ISLNK(status.st_mode)) {
        char actual[4096];
        ssize_t size = readlinkat(dir, leaf, actual, sizeof(actual));
        match = size >= 0 && strlen(target) == (size_t)size && !memcmp(target, actual, size);
    }
    close(dir);
    return match;
}

int image_managed_package(const char* name) {
    return !strcmp(name, "tunix-core");
}

static void check_seed(sqlite3* db, const char* seed) {
    sqlite3_stmt* format = statement(
        db, "SELECT json_valid(?1) AND json_extract(?1,'$.version')=1"
            " AND json_type(?1,'$.packages')='array' AND json_type(?1,'$.owned')='array'");
    bind_text(format, 1, seed);
    if (!row(format) || !sqlite3_column_int(format, 0))
        fail("unsupported image registration seed");
    finish(format);
}

void register_image(struct transaction* tx, const char* path) {
    char* seed = read_seed(path);
    sqlite3* db = tx->db;
    check_seed(db, seed);

    // Re-registration of an already managed image could overwrite ownership
    // or reset the installed reasons/holds. Start from an empty database.
    query(db, "BEGIN IMMEDIATE;");
    sqlite3_stmt* empty =
        statement(db, "SELECT 1 FROM packages UNION ALL SELECT 1 FROM owned LIMIT 1");
    if (row(empty))
        fail("image registration requires an empty installed database");
    finish(empty);
    sqlite3_stmt* select = statement(
        db,
        "SELECT json_extract(value,'$.manifest'),"
        " json_extract(value,'$.manual'),json_extract(value,'$.manifest.name'),"
        " json_array_length(value,'$.manifest.runtime_dependencies') FROM json_each(?,'$.packages')");
    bind_text(select, 1, seed);
    sqlite3_stmt* insert = statement(db, "INSERT INTO packages VALUES(?1,?2,?3,?4)");
    while (row(select)) {
        const char* manifest = column(select, 0);
        check_manifest(db, manifest);
        const char* name = column(select, 2);
        bind_text(insert, 1, name);
        bind_text(insert, 2, manifest);
        sqlite3_bind_int(insert, 3, sqlite3_column_int(select, 1) != 0);
        sqlite3_bind_int(insert, 4,
                         image_managed_package(name) ||
                             (!strcmp(name, "tunix-base") && sqlite3_column_int(select, 3) == 0));
        row(insert);
        sqlite3_reset(insert);
    }
    finish(select);
    finish(insert);

    select = statement(
        db,
        "SELECT json_extract(value,'$.path'),json_extract(value,'$.name'),"
        "json_extract(value,'$.kind'),json_extract(value,'$.hash'),json_extract(value,'$.target'),"
        "json_extract(value,'$.mode'),json_extract(value,'$.config') FROM json_each(?,'$.owned')");
    bind_text(select, 1, seed);
    insert = statement(db, "INSERT INTO owned SELECT ?,?,?,?,?,?,? WHERE EXISTS"
                           " (SELECT 1 FROM packages WHERE name=?8)");
    while (row(select)) {
        const char *relative = column(select, 0), *kind = column(select, 2);
        int mode = sqlite3_column_int(select, 5);
        int config = sqlite3_column_int(select, 6) != 0;
        if (!valid_path(relative) || !strcmp(relative, "var/lib/tpkg") ||
            !strncmp(relative, "var/lib/tpkg/", 13) ||
            (strcmp(kind, "file") && strcmp(kind, "link")) || mode < 0 || mode > 07777)
            fail("invalid image file ownership entry");
        if (!config &&
            !verify_path(tx, relative, kind, column(select, 3), column(select, 4), mode)) {
            fprintf(stderr, "tpkg: registration file differs from image seed: /%s\n", relative);
            exit(1);
        }
        for (int i = 0; i < 5; ++i)
            bind_text(insert, i + 1, column(select, i));
        sqlite3_bind_int(insert, 6, mode);
        sqlite3_bind_int(insert, 7, config);
        bind_text(insert, 8, column(select, 1));
        row(insert);
        if (!sqlite3_changes(db))
            fail("image ownership refers to an unknown package");
        sqlite3_reset(insert);
    }
    finish(select);
    finish(insert);
    transaction_dependencies(tx);
    query(db, "COMMIT;");
    free(seed);
}

void migrate_image_base(struct transaction* tx, const char* path) {
    char* seed = read_seed(path);
    sqlite3* db = tx->db;
    check_seed(db, seed);
    query(db, "BEGIN IMMEDIATE");
    sqlite3_stmt* legacy = statement(
        db,
        "SELECT manual FROM packages WHERE name='tunix-base' AND held"
        " AND json_array_length(manifest,'$.runtime_dependencies')=0"
        " AND NOT EXISTS(SELECT 1 FROM packages WHERE name IN ('tunix-core','tunix-drivers-base','tunix-tools'))");
    if (!row(legacy))
        fail("base migration requires a registered legacy image");
    int base_manual = sqlite3_column_int(legacy, 0);
    finish(legacy);

    // A migration changes inventory only. Match the recorded vendor bytes
    // and the actual executable before moving ownership to a new package.
    sqlite3_stmt* files = statement(
        db,
        "SELECT json_extract(r.value,'$.path'),"
        " json_extract(r.value,'$.name'),o.kind,o.hash,o.target,o.mode,o.name,"
        " o.kind=json_extract(r.value,'$.kind') AND o.hash=json_extract(r.value,'$.hash')"
        " AND o.target=json_extract(r.value,'$.target') AND o.mode=json_extract(r.value,'$.mode')"
        " AND NOT o.config"
        " FROM json_each(?,'$.owned') r LEFT JOIN owned o ON o.path=json_extract(r.value,'$.path')"
        " WHERE json_extract(r.value,'$.name') IN ('tunix-core','tunix-tools','tunix-drivers-base')"
        " AND NOT json_extract(r.value,'$.config')");
    bind_text(files, 1, seed);
    sqlite3_stmt* move =
        statement(db, "UPDATE owned SET name=? WHERE path=? AND name='tunix-base'");
    while (row(files)) {
        const char* relative = column(files, 0);
        if (!valid_path(relative) || strcmp(column(files, 6), "tunix-base") ||
            !sqlite3_column_int(files, 7) ||
            !verify_path(tx, relative, column(files, 2), column(files, 3), column(files, 4),
                         sqlite3_column_int(files, 5)))
            fail("system file differs from the matching migration image");
        if (!strcmp(column(files, 1), "tunix-core"))
            continue;
        bind_text(move, 1, column(files, 1));
        bind_text(move, 2, relative);
        row(move);
        sqlite3_reset(move);
    }
    finish(move);
    finish(files);

    query(
        db,
        "DELETE FROM packages WHERE name='tunix-base';"
        " UPDATE owned SET name='tunix-core' WHERE name='tunix-base';"
        // This changes recorded ownership of the same locally trusted
        // bytes. Repository-backed authorizations keep their publisher.
        " UPDATE cap_member SET package=(SELECT o.name FROM owned o WHERE o.path=substr(cap_member.path,2))"
        " WHERE package='tunix-base' AND publisher IS NULL"
        " AND EXISTS(SELECT 1 FROM owned o WHERE o.path=substr(cap_member.path,2)"
        " AND o.name IN ('tunix-core','tunix-drivers-base','tunix-tools')"
        " AND o.kind='file' AND NOT o.config AND o.hash=cap_member.digest)");
    sqlite3_stmt* packages = statement(
        db, "SELECT json_extract(value,'$.manifest'),json_extract(value,'$.manifest.name')"
            " FROM json_each(?,'$.packages') WHERE json_extract(value,'$.manifest.name')"
            " IN ('tunix-base','tunix-core','tunix-drivers-base','tunix-tools')");
    bind_text(packages, 1, seed);
    sqlite3_stmt* add = statement(db, "INSERT INTO packages VALUES(?,?,?,?)");
    unsigned count = 0;
    while (row(packages)) {
        const char *manifest = column(packages, 0), *name = column(packages, 1);
        check_manifest(db, manifest);
        bind_text(add, 1, name);
        bind_text(add, 2, manifest);
        sqlite3_bind_int(add, 3, !strcmp(name, "tunix-base") && base_manual);
        sqlite3_bind_int(add, 4, image_managed_package(name));
        row(add);
        sqlite3_reset(add);
        ++count;
    }
    finish(add);
    finish(packages);
    if (count != 4)
        fail("incomplete system package migration seed");
    transaction_dependencies(tx);
    query(db, "COMMIT");
    free(seed);
}

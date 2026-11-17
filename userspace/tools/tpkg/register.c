#include "transaction.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char *read_seed(const char *path)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat status;
    io_check(fd >= 0 && !fstat(fd, &status) && S_ISREG(status.st_mode),
             "open image registration seed");
    if (status.st_size <= 0 || status.st_size > TPKG_MAX_JSON)
        fail("image registration seed has an invalid size");
    size_t size = status.st_size;
    char *seed = malloc(size + 1);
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

static int verify_path(struct transaction *tx, const char *path, const char *kind,
                       const char *hash, const char *target, int mode)
{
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

void register_image(struct transaction *tx, const char *path)
{
    char *seed = read_seed(path);
    sqlite3 *db = tx->db;
    sqlite3_stmt *format = statement(db,
        "SELECT json_valid(?1) AND json_extract(?1,'$.version')=1"
        " AND json_type(?1,'$.packages')='array' AND json_type(?1,'$.owned')='array'");
    bind_text(format, 1, seed);
    if (!row(format) || !sqlite3_column_int(format, 0))
        fail("unsupported image registration seed");
    finish(format);

    // Re-registration of an already managed image could overwrite ownership
    // or reset the installed reasons/holds. Start from an empty database.
    query(db, "BEGIN IMMEDIATE;");
    sqlite3_stmt *empty = statement(db, "SELECT 1 FROM packages UNION ALL SELECT 1 FROM owned LIMIT 1");
    if (row(empty))
        fail("image registration requires an empty installed database");
    finish(empty);
    sqlite3_stmt *select = statement(db, "SELECT json_extract(value,'$.manifest'),"
                                     " json_extract(value,'$.manual') FROM json_each(?,'$.packages')");
    bind_text(select, 1, seed);
    sqlite3_stmt *insert = statement(db, "INSERT INTO packages VALUES(json_extract(?1,'$.name'),"
                                        " ?1,?2,json_extract(?1,'$.name')='tunix-base')");
    while (row(select)) {
        const char *manifest = column(select, 0);
        check_manifest(db, manifest);
        bind_text(insert, 1, manifest);
        sqlite3_bind_int(insert, 2, sqlite3_column_int(select, 1) != 0);
        row(insert);
        sqlite3_reset(insert);
    }
    finish(select);
    finish(insert);

    select = statement(db, "SELECT json_extract(value,'$.path'),json_extract(value,'$.name'),"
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
        if (!config && !verify_path(tx, relative, kind, column(select, 3), column(select, 4), mode)) {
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

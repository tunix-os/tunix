// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "planner.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int display(sqlite3* db, const char* operation, const char* arg) {
    int files = !strcmp(operation, "files");
    int owner = !strcmp(operation, "owner");
    if (owner && *arg == '/')
        ++arg;
    sqlite3_stmt* results = statement(
        db, files ? "SELECT '/'||path FROM owned WHERE name=? ORDER BY path"
            : owner
                ? "SELECT name FROM owned WHERE path=?"
                : "SELECT name||' '||json_extract(manifest,'$.package_version')||"
                  "'-'||json_extract(manifest,'$.package_revision')||"
                  " CASE WHEN held THEN ' [held]' WHEN NOT manual THEN ' [automatic]' ELSE '' END"
                  " FROM packages WHERE ?1 IS NULL OR name=?1 ORDER BY name");
    if (arg)
        bind_text(results, 1, arg);
    int any = 0;
    while (row(results)) {
        puts(column(results, 0));
        any = 1;
    }
    finish(results);
    return arg && !any;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(
            stderr,
            "Usage: tpkg init-db | add [--replace] ARCHIVE... | remove NAME | purge NAME\n"
            "       tpkg info [NAME] | files NAME | owner PATH | repair | register SEED | migrate-base SEED\n"
            "       tpkg install [--dry-run] REPOSITORY PUBKEY NAME...\n"
            "       tpkg upgrade [--dry-run] REPOSITORY PUBKEY\n"
            "       tpkg hold NAME | unhold NAME | autoremove [--dry-run]\n");
        return 2;
    }
    const char* operation = argv[1];
    int preview = argc > 2 && !strcmp(argv[2], "--dry-run") &&
                  (!strcmp(operation, "install") || !strcmp(operation, "upgrade") ||
                   !strcmp(operation, "autoremove"));
    int mutate = !preview && strcmp(operation, "info") && strcmp(operation, "files") &&
                 strcmp(operation, "owner");
    if (mutate && geteuid())
        fail("package database mutation requires root");
    umask(0077);
    sqlite3* db = NULL;
    int result =
        sqlite3_open_v2(TPKG_DATABASE_PATH, &db,
                        SQLITE_OPEN_NOFOLLOW | (mutate ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE
                                                       : SQLITE_OPEN_READONLY),
                        NULL);
    if (result != SQLITE_OK)
        fail(db ? sqlite3_errmsg(db) : sqlite3_errstr(result));
    if (!mutate && !preview && (argc == 3 || (!strcmp(operation, "info") && argc == 2))) {
        result = display(db, operation, argc == 3 ? argv[2] : NULL);
    } else if (mutate || preview) {
        struct transaction tx = {.db = db};
        if (mutate)
            transaction_open(&tx, db);
        if (!strcmp(operation, "init-db") && argc == 2) {
            printf("tpkg: WAL database ready at %s\n", TPKG_DATABASE_PATH);
        } else if (!strcmp(operation, "register") && argc == 3) {
            register_image(&tx, argv[2]);
        } else if (!strcmp(operation, "migrate-base") && argc == 3) {
            migrate_image_base(&tx, argv[2]);
        } else if (!strcmp(operation, "repair") && argc == 2) {
            transaction_clear(&tx);
        } else if (!strcmp(operation, "add") && argc > 2) {
            int replace = !strcmp(argv[2], "--replace");
            if (argc == 2 + replace)
                fail("add requires at least one archive");
            transaction_begin(&tx);
            for (int i = 2 + replace; i < argc; ++i) {
                int fd = open(argv[i], O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
                struct stat status;
                io_check(fd >= 0 && !fstat(fd, &status) && S_ISREG(status.st_mode),
                         "open local archive");
                transaction_add(&tx, fd, 1, replace, NULL, NULL);
                close(fd);
            }
            transaction_commit(&tx);
        } else if (!strcmp(operation, "install") || !strcmp(operation, "upgrade")) {
            int upgrading = !strcmp(operation, "upgrade");
            int dry_run = argc > 2 && !strcmp(argv[2], "--dry-run");
            int index = 2 + dry_run;
            if (argc < index + 2 + !upgrading || (upgrading && argc != index + 2))
                fail("expected repository location, Ed25519 public key and install names");
            install_repository(&tx, argv[index], argv[index + 1], upgrading, dry_run,
                               argc - index - 2, argv + index + 2);
        } else if (!strcmp(operation, "autoremove") &&
                   (argc == 2 || (argc == 3 && !strcmp(argv[2], "--dry-run")))) {
            autoremove(&tx, argc == 3);
        } else if ((!strcmp(operation, "remove") || !strcmp(operation, "purge")) && argc == 3) {
            transaction_begin(&tx);
            transaction_remove(&tx, argv[2], !strcmp(operation, "purge"));
            transaction_commit(&tx);
        } else if ((!strcmp(operation, "hold") || !strcmp(operation, "unhold")) && argc == 3) {
            if (image_managed_package(argv[2]))
                fail("the package is managed by the boot image");
            sqlite3_stmt* hold = statement(
                db,
                "UPDATE packages SET held=? WHERE name=?"
                " AND (name!='tunix-base' OR json_array_length(manifest,'$.runtime_dependencies')>0)");
            sqlite3_bind_int(hold, 1, !strcmp(operation, "hold"));
            bind_text(hold, 2, argv[2]);
            row(hold);
            finish(hold);
            if (!sqlite3_changes(db))
                fail("package is not installed");
        } else {
            fail("unknown command or invalid arguments");
        }
    } else {
        fail("invalid query arguments");
    }
    if (sqlite3_close(db) != SQLITE_OK)
        fail("cannot close package database");
    return result;
}

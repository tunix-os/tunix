// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <archive.h>
#include <archive_entry.h>
#include <dlfcn.h>
#include <errno.h>
#include <solv/pool.h>
#include <solv/repo.h>
#include <solv/solver.h>
#include "fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zstd.h>

#define DATABASE "/home/tpkg-test.db"
void record_locks(void);

void require(int condition, const char* context) {
    if (!condition) {
        fprintf(stderr, "tpkg fixture failure: %s (errno %d)\n", context, errno);
        exit(1);
    }
}

void sql(sqlite3* db, const char* statement) {
    int result = sqlite3_exec(db, statement, NULL, NULL, NULL);
    if (result != SQLITE_OK) {
        fprintf(stderr, "SQLite: %s: %s\n", statement, sqlite3_errmsg(db));
        exit(1);
    }
}

int scalar(sqlite3* db, const char* statement) {
    sqlite3_stmt* query;
    require(sqlite3_prepare_v2(db, statement, -1, &query, NULL) == SQLITE_OK, statement);
    require(sqlite3_step(query) == SQLITE_ROW, statement);
    int value = sqlite3_column_int(query, 0);
    require(sqlite3_finalize(query) == SQLITE_OK, statement);
    return value;
}

sqlite3* connect_db(const char* path) {
    sqlite3* db = NULL;
    require(sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) ==
                SQLITE_OK,
            "open SQLite database");
    return db;
}

static void run_child(const char* action) {
    pid_t child = fork();
    require(child >= 0, "fork");
    if (!child) {
        execl(EXECUTABLE, EXECUTABLE, action, (char*)NULL);
        _exit(127);
    }
    int status;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            action);
}

static void sqlite_test(void) {
    sqlite3* db = connect_db(DATABASE);
    sql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE IF NOT EXISTS installed (version INTEGER, "
            "payload BLOB); DELETE FROM installed;"
            "WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<24)"
            " INSERT INTO installed SELECT 1, zeroblob(4096) FROM n;");
    sql(db, "BEGIN IMMEDIATE; UPDATE installed SET version=2;");
    run_child("busy");
    sql(db, "COMMIT;");
    require(sqlite3_close(db) == SQLITE_OK, "close committed database");

    run_child("abandon");
    struct stat journal;
    require(!stat(DATABASE "-journal", &journal) && journal.st_size > 512, "hot journal");
    db = connect_db(DATABASE);
    require(scalar(db, "SELECT SUM(version) FROM installed;") == 48, "hot journal rollback");
    require(scalar(db, "SELECT integrity_check='ok' FROM pragma_integrity_check;") == 1,
            "recovered database integrity");
    require(sqlite3_close(db) == SQLITE_OK, "close recovered database");
    require(access(DATABASE "-journal", F_OK) < 0 && errno == ENOENT, "journal retired");
}

static void archive_test(void) {
    static const char value[] = "Tunix package";
    char compressed[128], restored[sizeof(value)];
    size_t size = ZSTD_compress(compressed, sizeof(compressed), value, sizeof(value), 3);
    require(!ZSTD_isError(size) &&
                ZSTD_decompress(restored, sizeof(restored), compressed, size) == sizeof(value) &&
                !memcmp(value, restored, sizeof(value)),
            "native zstd bytes");
    require(ZSTD_isError(ZSTD_decompress(restored, sizeof(restored), compressed, size - 1)),
            "zstd rejects truncated frame");

    struct archive* reader = archive_read_new();
    struct archive_entry* entry;
    require(reader && archive_read_support_filter_zstd(reader) == ARCHIVE_OK &&
                archive_read_support_format_tar(reader) == ARCHIVE_OK &&
                archive_read_open_filename(reader, "/usr/share/tpkg-test/fixture.tpkg", 8192) ==
                    ARCHIVE_OK,
            "open real host package");
    require(archive_read_next_header(reader, &entry) == ARCHIVE_OK &&
                !strcmp(archive_entry_pathname(entry), "+MANIFEST.json"),
            "manifest member first");
    require(archive_filter_code(reader, 0) == ARCHIVE_FILTER_ZSTD &&
                archive_read_data_skip(reader) == ARCHIVE_OK,
            "native libarchive zstd filter");
    require(archive_read_next_header(reader, &entry) == ARCHIVE_OK &&
                !strcmp(archive_entry_pathname(entry), "root/payload"),
            "package payload member");
    require(archive_read_data(reader, restored, sizeof(restored)) == sizeof(value) &&
                !memcmp(restored, value, sizeof(value)),
            "decoded package contents");
    require(archive_read_next_header(reader, &entry) == ARCHIVE_EOF, "exact archive end");
    require(archive_read_free(reader) == ARCHIVE_OK, "close archive");
}

static Id package(Repo* repo, const char* name, const char* version) {
    Pool* pool = repo->pool;
    Id id = repo_add_solvable(repo);
    Solvable* item = pool_id2solvable(pool, id);
    item->name = pool_str2id(pool, name, 1);
    item->evr = pool_str2id(pool, version, 1);
    item->arch = ARCH_NOARCH;
    item->provides = repo_addid_dep(repo, item->provides,
                                    pool_rel2id(pool, item->name, item->evr, REL_EQ, 1), 0);
    return id;
}

static void solver_test(void) {
    Pool* pool = pool_create();
    Repo* repo = repo_create(pool, "tpkg-test");
    Id v1 = package(repo, "libexample", "1");
    Id v2 = package(repo, "libexample", "2");
    Id app = package(repo, "application", "1");
    Solvable* library = pool_id2solvable(pool, v2);
    Solvable* application = pool_id2solvable(pool, app);
    Id required = pool_rel2id(pool, library->name, library->evr, REL_GT | REL_EQ, 1);
    application->requires = repo_addid_dep(repo, application->requires, required, 0);
    pool_createwhatprovides(pool);
    Queue goals;
    queue_init(&goals);
    queue_push2(&goals, SOLVER_INSTALL | SOLVER_SOLVABLE, app);
    Solver* solve = solver_create(pool);
    require(solver_solve(solve, &goals) == 0, "solve versioned dependency");
    require(solver_get_decisionlevel(solve, v2) > 0 && solver_get_decisionlevel(solve, v1) <= 0,
            "select compatible version");
    queue_push2(&goals, SOLVER_ERASE | SOLVER_SOLVABLE, v2);
    require(solver_solve(solve, &goals) > 0, "report unsatisfiable dependency");
    solver_free(solve);
    queue_free(&goals);
    pool_free(pool);
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "call-consumer")) {
        void* module = dlopen("/usr/lib/libtpkgconsumer.so.1", RTLD_NOW | RTLD_LOCAL);
        require(module != NULL, "load installed ABI consumer");
        int (*invoke)(void) = dlsym(module, "invoke");
        require(invoke != NULL, "resolve consumer entry");
        printf("%d\n", invoke());
        return dlclose(module) != 0;
    }
    if (argc == 2 && !strcmp(argv[1], "forget-image-inventory")) {
        // The disposable fixture models an older root with identical files.
        sqlite3* db = connect_db("/var/lib/tpkg/installed.db");
        sql(db, "BEGIN; DELETE FROM owned; DELETE FROM packages; COMMIT");
        return sqlite3_close(db) != SQLITE_OK;
    }
    if (argc > 1 && !strncmp(argv[1], "wal-", 4))
        return wal_child(argc, argv);
    if (argc == 2) {
        sqlite3* db = connect_db(DATABASE);
        if (!strcmp(argv[1], "busy")) {
            require(scalar(db, "SELECT SUM(version) FROM installed;") == 24, "committed snapshot");
            require(sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) == SQLITE_BUSY,
                    "second writer conflict");
            return sqlite3_close(db) != SQLITE_OK;
        }
        require(!strcmp(argv[1], "abandon"), "child mode");
        sql(db, "PRAGMA cache_size=4; BEGIN EXCLUSIVE; "
                "UPDATE installed SET version=3,payload=randomblob(4096);");
        _exit(0); // Leave the hot rollback journal as a terminated process would.
    }
    record_locks();
    sqlite_test();
    wal_test();
    archive_test();
    solver_test();
    puts("tpkg native prerequisites passed");
    return 0;
}

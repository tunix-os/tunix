// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Link this translation unit against each candidate archive. The independent
// command-line test exercises the copy of the amalgamation built into sqlite3.
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static long long now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        abort();
    return (long long)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void check(sqlite3* db, int rc) {
    if (rc != SQLITE_OK) {
        fprintf(stderr, "SQLite holdout failed (%d) %s\n", rc, sqlite3_errmsg(db));
        exit(1);
    }
}

int main(int argc, char** argv) {
    if (argc != 2)
        return 2;
    sqlite3* db = NULL;
    check(NULL, sqlite3_open(":memory:", &db));
    long long start = now();
    check(db, sqlite3_exec(db,
                           "CREATE TABLE hits(url TEXT PRIMARY KEY,n INTEGER) WITHOUT ROWID;"
                           "BEGIN;",
                           NULL, NULL, NULL));
    sqlite3_stmt* update;
    check(db, sqlite3_prepare_v2(db,
                                 "INSERT INTO hits VALUES(printf('doc/%x',?1),1)"
                                 " ON CONFLICT(url) DO UPDATE SET n=n+1",
                                 -1, &update, NULL));
    for (int i = 0; i < 200000; ++i) {
        check(db, sqlite3_bind_int(update, 1, (i * 1039) % 16001));
        if (sqlite3_step(update) != SQLITE_DONE)
            return 1;
        check(db, sqlite3_reset(update));
    }
    check(db, sqlite3_finalize(update));
    check(db, sqlite3_exec(db, "COMMIT;CREATE INDEX by_count ON hits(n DESC);", NULL, NULL, NULL));
    long long populated = now();

    sqlite3_stmt* query;
    check(db, sqlite3_prepare_v2(db, "SELECT sum(n) FROM hits WHERE n>=?1", -1, &query, NULL));
    for (int i = 0; i < 250; ++i) {
        check(db, sqlite3_bind_int(query, 1, i % 13));
        if (sqlite3_step(query) != SQLITE_ROW || sqlite3_column_int(query, 0) != 200000)
            return 1;
        check(db, sqlite3_reset(query));
    }
    check(db, sqlite3_finalize(query));
    long long ended = now();
    check(db, sqlite3_close(db));
    printf("holdout %s upsert %lld\nholdout %s sum %lld\n", argv[1], populated - start, argv[1],
           ended - populated);
    return 0;
}

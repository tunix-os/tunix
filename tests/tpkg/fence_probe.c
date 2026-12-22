// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Run transaction_recover against a disposable directory and real SQLite DB.
 * The linker intercepts only the tool's destination fences, not SQLite's WAL. */
#include "transaction.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* Profile replay has its own guest tests. This storage fixture has no profiles. */
void cap_prepare_updates(sqlite3* db) {
    (void)db;
}

void cap_finish_updates(sqlite3* db) {
    (void)db;
}

static unsigned fences, interrupt_at;
static int after;
int __real_fsync(int fd);

int __wrap_fsync(int fd) {
    ++fences;
    if (!after && fences == interrupt_at)
        _exit(77);
    int result = __real_fsync(fd);
    if (!result && after && fences == interrupt_at)
        _exit(77);
    return result;
}

int main(int argc, char** argv) {
    assert(argc == 3);
    interrupt_at = strtoul(argv[1], NULL, 10);
    after = atoi(argv[2]);
    struct transaction tx = {0};
    assert(sqlite3_open("db", &tx.db) == SQLITE_OK);
    tx.root = open("root", O_RDONLY | O_DIRECTORY);
    tx.stage = open("stage", O_RDONLY | O_DIRECTORY);
    assert(tx.root >= 0 && tx.stage >= 0);
    transaction_recover(&tx);
    assert(sqlite3_close(tx.db) == SQLITE_OK);
    printf("%u\n", fences);
}

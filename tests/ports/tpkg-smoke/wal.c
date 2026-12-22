// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "fixture.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define WAL_DIR "/var/lib/tpkg"
#define WAL_DB WAL_DIR "/installed.db"
#define WAL_LOG WAL_DB "-wal"
#define VERSION_SUM "SELECT SUM(version) FROM installed"
#define WAL_INTEGRITY "SELECT integrity_check='ok' FROM pragma_integrity_check"

static sqlite3* connect_wal(void) {
    sqlite3* db = NULL;
    require(sqlite3_open_v2(WAL_DB, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK,
            "open database initialized by tpkg");
    require(scalar(db, "SELECT journal_mode='wal' FROM pragma_journal_mode") == 1,
            "persisted WAL mode");
    require(scalar(db, "PRAGMA synchronous") == 2, "FULL WAL synchronization");
    return db;
}

static void checkpoint(sqlite3* db) {
    struct stat status;
    require(sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL) ==
                SQLITE_OK,
            "truncate checkpoint");
    require(!stat(WAL_LOG, &status) && status.st_size == 0, "checkpoint drained WAL");
}

static pid_t spawn(const char* operation, int read_fd, int write_fd) {
    pid_t child = fork();
    require(child >= 0, "fork independent WAL connection");
    if (!child) {
        char input[16], output[16];
        snprintf(input, sizeof(input), "%d", read_fd);
        snprintf(output, sizeof(output), "%d", write_fd);
        execl(EXECUTABLE, EXECUTABLE, operation, input, output, (char*)NULL);
        _exit(127);
    }
    return child;
}

static void await_child(pid_t child, int expected_signal) {
    int status;
    require(waitpid(child, &status, 0) == child, "reap WAL test process");
    if (expected_signal)
        require(WIFSIGNALED(status) && WTERMSIG(status) == expected_signal, "WAL writer killed");
    else
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "WAL child completed");
}

static void send_marker(int fd) {
    require(write(fd, "W", 1) == 1, "send WAL snapshot marker");
}

static void await_marker(int fd) {
    char marker;
    require(read(fd, &marker, 1) == 1 && marker == 'W', "receive WAL snapshot marker");
}

static void snapshot_test(sqlite3* writer) {
    int command[2], reply[2];
    require(!pipe(command) && !pipe(reply), "WAL fixture pipes");
    require(!fcntl(command[1], F_SETFD, FD_CLOEXEC) && !fcntl(reply[0], F_SETFD, FD_CLOEXEC),
            "close unused pipe ends on exec");
    pid_t reader = spawn("wal-reader", command[0], reply[1]);
    close(command[0]);
    close(reply[1]);
    await_marker(reply[0]);

    sql(writer, "COMMIT");
    require(scalar(writer, VERSION_SUM) == 48, "committed WAL view");
    await_child(spawn("wal-latest", -1, -1), 0);

    int frames = -1, backfilled = -1;
    require(sqlite3_wal_checkpoint_v2(writer, "main", SQLITE_CHECKPOINT_PASSIVE, &frames,
                                      &backfilled) == SQLITE_OK &&
                frames > backfilled && backfilled >= 0,
            "reader holds back checkpoint");
    send_marker(command[1]);
    await_child(reader, 0);
    close(command[1]);
    close(reply[0]);
    checkpoint(writer);
}

void wal_test(void) {
    sqlite3* db = connect_wal();
    sql(db, "CREATE TABLE installed (version INTEGER, payload BLOB);"
            "WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<24)"
            " INSERT INTO installed SELECT 1, zeroblob(4096) FROM n;");
    checkpoint(db);
    sql(db, "BEGIN IMMEDIATE; UPDATE installed SET version=2");
    await_child(spawn("wal-busy", -1, -1), 0);
    snapshot_test(db);
    require(sqlite3_close(db) == SQLITE_OK, "close WAL writer");

    await_child(spawn("wal-abandon", -1, -1), SIGKILL);
    db = connect_wal();
    require(scalar(db, VERSION_SUM) == 72, "WAL recovery after killed writer");
    require(scalar(db, WAL_INTEGRITY) == 1, "WAL database integrity");
    checkpoint(db);
    require(sqlite3_close(db) == SQLITE_OK, "close recovered WAL database");
    puts("tpkg: WAL readers, checkpoint and process recovery passed");
}

// The fixture deliberately persists spilled uncommitted frames as well as the
// prior commit. Recovery must use WAL commit markers to tell them apart.
static void spill_uncommitted(sqlite3* db) {
    struct stat committed, spilled;
    require(!stat(WAL_LOG, &committed) && committed.st_size > 32, "committed WAL frames");
    // Limit the page cache to spill into WAL. Keep SQLite's separate statement
    // journal in memory so the VM cutoff has no open, unlinked ext2 temp inode.
    sql(db, "PRAGMA temp_store=MEMORY; PRAGMA cache_size=4; BEGIN IMMEDIATE;"
            " UPDATE installed SET version=5,payload=randomblob(4096)");
    require(!stat(WAL_LOG, &spilled) && spilled.st_size > committed.st_size,
            "uncommitted WAL frames spilled");
}

static void pause_for_vm_stop(sqlite3* db) {
    sql(db, "UPDATE installed SET version=4");
    spill_uncommitted(db);
    int fd = open(WAL_LOG, O_RDONLY);
    require(fd >= 0 && !fsync(fd) && !close(fd), "persist WAL fixture frames");
    fd = open(WAL_DIR, O_RDONLY | O_DIRECTORY);
    require(fd >= 0 && !fsync(fd) && !close(fd), "persist WAL fixture names");
    puts("tpkg: WAL ready for abrupt VM stop");
    fflush(stdout);
    for (;;)
        sleep(60);
}

int wal_child(int argc, char** argv) {
    const char* mode = argv[1];
    sqlite3* db = connect_wal();
    if (!strcmp(mode, "wal-reader")) {
        require(argc == 4, "WAL reader arguments");
        int receive = atoi(argv[2]), send = atoi(argv[3]);
        sql(db, "BEGIN");
        require(scalar(db, VERSION_SUM) == 24, "reader while WAL writer is active");
        send_marker(send);
        await_marker(receive);
        require(scalar(db, VERSION_SUM) == 24, "reader retains WAL snapshot");
        sql(db, "COMMIT");
    } else if (!strcmp(mode, "wal-busy")) {
        require(sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_BUSY,
                "second WAL writer receives SQLITE_BUSY");
    } else if (!strcmp(mode, "wal-latest")) {
        require(scalar(db, VERSION_SUM) == 48, "new process sees WAL commit");
    } else if (!strcmp(mode, "wal-abandon")) {
        sql(db, "UPDATE installed SET version=3");
        spill_uncommitted(db);
        kill(getpid(), SIGKILL);
        return 1;
    } else if (!strcmp(mode, "wal-recover")) {
        require(scalar(db, VERSION_SUM) == 96, "post-reboot WAL committed rows");
        require(scalar(db, WAL_INTEGRITY) == 1, "post-reboot WAL integrity");
        checkpoint(db);
        puts("tpkg: recovered WAL after abrupt VM stop");
    } else {
        require(!strcmp(mode, "wal-crash"), "WAL child mode");
        pause_for_vm_stop(db);
    }
    return sqlite3_close(db) != SQLITE_OK;
}

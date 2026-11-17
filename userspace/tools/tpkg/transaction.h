#ifndef TPKG_TRANSACTION_H
#define TPKG_TRANSACTION_H

#include "database.h"
#include <sys/stat.h>

#define TPKG_STATE "/var/lib/tpkg"
#define TPKG_STAGE TPKG_STATE "/stage"
#define TPKG_MAX_JSON (64 * 1024 * 1024)

struct transaction {
    sqlite3 *db;
    int root, state, stage, lock;
};

void fail(const char *message);
void io_check(int success, const char *operation);
void query(sqlite3 *db, const char *sql);
sqlite3_stmt *statement(sqlite3 *db, const char *sql);
int row(sqlite3_stmt *stmt);
void bind_text(sqlite3_stmt *stmt, int index, const char *value);
const char *column(sqlite3_stmt *stmt, int index);
void finish(sqlite3_stmt *stmt);

void transaction_open(struct transaction *tx, sqlite3 *db);
void transaction_lock(struct transaction *tx, int acquire);
void transaction_begin(struct transaction *tx);
void transaction_commit(struct transaction *tx);
void transaction_recover(struct transaction *tx);
void transaction_add(struct transaction *tx, int fd, int manual, int upgrade, const char *expected);
void register_image(struct transaction *tx, const char *path);
void transaction_remove(struct transaction *tx, const char *name, int purge);
void transaction_clear(struct transaction *tx);
void transaction_dependencies(struct transaction *tx);

int valid_name(const char *name);
int valid_path(const char *path);
int path_parent(int root, const char *path, char *leaf);
int path_stat(int root, const char *path, struct stat *status);
void hash_fd(int fd, char out[65]);
void check_manifest(sqlite3 *db, const char *json);
#endif

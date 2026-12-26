// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#ifndef TPKG_TRANSACTION_H
#define TPKG_TRANSACTION_H

#include "database.h"
#include <sys/stat.h>

#define TPKG_STATE "/var/lib/tpkg"
#define TPKG_STAGE TPKG_STATE "/stage"
#define TPKG_MAX_JSON (64 * 1024 * 1024)

struct transaction {
    sqlite3* db;
    int root, state, stage, lock;
};

void fail(const char* message);
void io_check(int success, const char* operation);
void query(sqlite3* db, const char* sql);
sqlite3_stmt* statement(sqlite3* db, const char* sql);
int row(sqlite3_stmt* stmt);
void bind_text(sqlite3_stmt* stmt, int index, const char* value);
const char* column(sqlite3_stmt* stmt, int index);
void finish(sqlite3_stmt* stmt);

/* ELF admission shared by package import and capability manifest resolution. */
int tpkg_inspect_image(int fd, const char* path, mode_t mode,
                       void (*dependency)(void*, const char*), void* context);
int tpkg_elf_compatible(int fd, const char* path, mode_t mode);
int tpkg_linux_image(sqlite3* db, int fd, const char* path, mode_t mode, const char* metadata);
void cap_copy_policy(sqlite3* db, sqlite3_int64 prior, sqlite3_int64 next);
void cap_copy_rows(sqlite3* db, const char* sql, sqlite3_int64 prior, sqlite3_int64 next);
int cap_valid_closure(sqlite3* db, sqlite3_int64 id);
long cap_control(unsigned op, const void* data);
void cap_publish(sqlite3* db, const char* name);
void cap_prepare_updates(sqlite3* db);
void cap_finish_updates(sqlite3* db);
void transaction_open(struct transaction* tx, sqlite3* db);
void transaction_lock(struct transaction* tx, int acquire);
void transaction_begin(struct transaction* tx);
void transaction_commit(struct transaction* tx);
void transaction_recover(struct transaction* tx);
void transaction_add(struct transaction* tx, int fd, int manual, int upgrade, const char* expected,
                     const char* supplement);
void register_image(struct transaction* tx, const char* path);
void migrate_image_base(struct transaction* tx, const char* path);
int image_managed_package(const char* name);
void transaction_remove(struct transaction* tx, const char* name, int purge);
void transaction_clear(struct transaction* tx);
void transaction_dependencies(struct transaction* tx);
void transaction_prepare_transfers(sqlite3* db);

int valid_name(const char* name);
int valid_path(const char* path);
int path_parent(int root, const char* path, char* leaf);
int path_stat(int root, const char* path, struct stat* status);
void hash_fd(int fd, char out[65]);
void check_manifest(sqlite3* db, const char* json);
#endif

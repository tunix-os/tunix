// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "transaction.h"
#include <tunix/linux_runtime.h>

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void archive_check(struct archive* reader, int good) {
    if (!good)
        fail(archive_error_string(reader) ? archive_error_string(reader)
                                          : "invalid package archive");
}

void check_manifest(sqlite3* db, const char* json) {
    sqlite3_stmt* test =
        statement(db, "SELECT json_extract(?1,'$.name'),"
                      " json_extract(?1,'$.package_version'), json_valid(?1)"
                      " AND json_type(?1)='object' AND json_extract(?1,'$.version')=1"
                      " AND json_extract(?1,'$.format')='tpkg' AND json_type(?1,'$.files')='object'"
                      " AND json_type(?1,'$.runtime_dependencies')='array'"
                      " AND json_extract(?1,'$.target.version')=1"
                      " AND json_extract(?1,'$.target.target')='x86_64-unknown-tunix'"
                      " AND json_extract(?1,'$.target.kernel_abi')=1"
                      " AND json_extract(?1,'$.target.runtime_abi')=1"
                      " AND json_extract(?1,'$.target.package_policy')=1"
                      " AND json_extract(?1,'$.target.cpu_profile')='zen3-tigerlake-cet-v1'"
                      " AND json_type(?1,'$.package_epoch')='integer'"
                      " AND json_type(?1,'$.package_revision')='integer'"
                      " AND json_extract(?1,'$.package_epoch') BETWEEN 0 AND 2147483647"
                      " AND json_extract(?1,'$.package_revision') BETWEEN 0 AND 2147483647");
    bind_text(test, 1, json);
    if (!row(test) || !sqlite3_column_int(test, 2) || !valid_name(column(test, 0)))
        fail("unsupported package manifest or target");
    const char* version = column(test, 1);
    if (*version < '0' || *version > '9' || strlen(version) > 255 ||
        strspn(version, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz.+_~-") !=
            strlen(version))
        fail("invalid package version");
    finish(test);
    sqlite3_stmt* abi = statement(
        db, "SELECT json_type(?1,'$.linux_abi') IS NULL OR ("
            "json_extract(?1,'$.linux_abi.version')=?2 AND "
            "json_extract(?1,'$.linux_abi.architecture')='x86_64' AND "
            "json_type(?1,'$.linux_abi.images')='object' AND "
            "json_type(?1,'$.provides') IS NULL AND json_type(?1,'$.config_files') IS NULL AND "
            "json_extract(?1,'$.name') GLOB 'linux-*' AND "
            "json_type(?1,'$.capability_profiles') IS NULL AND "
            "json_type(?1,'$.interfaces') IS NULL)");
    bind_text(abi, 1, json);
    sqlite3_bind_int(abi, 2, TU_LINUX_RUNTIME_ABI);
    if (!row(abi) || !sqlite3_column_int(abi, 0))
        fail("unsupported Linux runtime or mixed native package");
    finish(abi);
    sqlite3_stmt* transfers = statement(
        db, "SELECT (json_type(?1,'$.replaces_files') IS NULL OR"
            " json_type(?1,'$.replaces_files')='array') AND NOT EXISTS("
            " SELECT 1 FROM json_each(?1,'$.replaces_files')"
            " WHERE type!='text' OR instr(value,'<')<=1 OR instr(value,'<')=length(value))"
            " AND (json_type(?1,'$.breaks') IS NULL OR json_type(?1,'$.breaks')='array')");
    bind_text(transfers, 1, json);
    if (!row(transfers) || !sqlite3_column_int(transfers, 0))
        fail("invalid package transition metadata");
    finish(transfers);
}

static int entry_name(const char* actual, const char* path, int directory) {
    size_t prefix = 5, len = strlen(path);
    return actual && !strncmp(actual, "root/", prefix) && !strncmp(actual + prefix, path, len) &&
           (!actual[prefix + len] || (directory && !strcmp(actual + prefix + len, "/")));
}

#define LINUX_CATALOG TU_LINUX_RUNTIME "/etc/linux-run.d/"

// Only the runtime and the conventional per-package copyright file may
// create host directories. Match complete components, including the
// runtime root itself. Executable sources are checked separately below.
static int foreign_directory(const char* path, const char* notice) {
    const char* runtime = TU_LINUX_RUNTIME "/";
    const size_t n = strlen(path);
    return (!strncmp(runtime, path, n) && runtime[n] == '/') ||
           (!strncmp(notice, path, n) && notice[n] == '/');
}

// A .list is an index, not a second source of launch policy. Verify its
// complete content against this package's checked image records. One row
// of scratch is sufficient regardless of the size of the catalog.
static void check_catalog(sqlite3* db, int fd) {
    sqlite3_stmt* images =
        statement(db, "SELECT CASE json_extract(record,'$.role') WHEN 'program' THEN 'exec '"
                      " ELSE 'dso ' END || substr(path,?) || char(10) FROM linux_images"
                      " WHERE json_extract(record,'$.role')!='interpreter' ORDER BY path");
    sqlite3_bind_int(images, 1, sizeof(TU_LINUX_RUNTIME));
    off_t offset = 0;
    char line[4096 + sizeof("exec \n")];
    while (row(images)) {
        const char* expected = column(images, 0);
        size_t bytes = strlen(expected);
        if (bytes > sizeof(line) || pread(fd, line, bytes, offset) != (ssize_t)bytes ||
            memcmp(line, expected, bytes))
            fail("Linux catalog and package images disagree");
        offset += bytes;
    }
    finish(images);
    if (!offset || pread(fd, line, 1, offset) != 0)
        fail("empty or overlong Linux catalog");
}

static int compatible(sqlite3* db, int fd, const char* path, mode_t mode, const char* metadata) {
    if (metadata && !strncmp(path, LINUX_CATALOG, sizeof(LINUX_CATALOG) - 1))
        check_catalog(db, fd);
    return metadata ? tpkg_linux_image(db, fd, path, mode, metadata)
                    : tpkg_elf_compatible(fd, path, mode);
}

static void write_payload(struct transaction* tx, struct archive* reader, const char* slot,
                          mode_t mode, const char* expected, const char* path,
                          const char* linux_metadata) {
    int fd = openat(tx->stage, slot, O_RDWR | O_EXCL | O_CREAT | O_NOFOLLOW, 0600);
    io_check(fd >= 0, "create staged payload");
    // Keep each write within the native filesystem's bounded I/O window.
    // libarchive's fd helper can pass its entire decompression block to write().
    const size_t capacity = 64 * 1024;
    char* buffer = malloc(capacity);
    if (!buffer)
        fail("allocate archive payload buffer");
    for (;;) {
        la_ssize_t count = archive_read_data(reader, buffer, capacity);
        archive_check(reader, count >= 0);
        if (!count)
            break;
        for (size_t offset = 0; offset < (size_t)count;) {
            ssize_t done = write(fd, buffer + offset, (size_t)count - offset);
            if (done < 0 && errno == EINTR)
                continue;
            io_check(done > 0, "write staged package payload");
            offset += (size_t)done;
        }
    }
    free(buffer);
    char digest[65];
    hash_fd(fd, digest);
    if (strcmp(digest, expected))
        fail("payload SHA-256 mismatch");
    if (!compatible(tx->db, fd, path, mode, linux_metadata)) {
        fprintf(stderr, "tpkg: rejected /%s (%s)\n", path,
                linux_metadata ? (*linux_metadata ? "Linux image" : "Linux data") : "native");
        fail("payload ELF is incompatible with the Tunix runtime");
    }
    io_check(!fchmod(fd, mode) && !fsync(fd) && !close(fd), "sync staged payload");
}

void transaction_add(struct transaction* tx, int fd, int manual, int upgrade, const char* expected,
                     const char* supplement) {
    struct archive* reader = archive_read_new();
    struct archive_entry* header;
    archive_check(reader, archive_read_support_filter_zstd(reader) == ARCHIVE_OK &&
                              archive_read_support_format_tar(reader) == ARCHIVE_OK &&
                              archive_read_open_fd(reader, fd, 65536) == ARCHIVE_OK &&
                              archive_read_next_header(reader, &header) == ARCHIVE_OK);
    la_int64_t length = archive_entry_size(header);
    if (!archive_entry_pathname(header) || archive_filter_code(reader, 0) != ARCHIVE_FILTER_ZSTD ||
        strcmp(archive_entry_pathname(header), "+MANIFEST.json") ||
        archive_entry_filetype(header) != AE_IFREG || archive_entry_hardlink(header) ||
        length <= 0 || length > TPKG_MAX_JSON)
        fail("invalid package manifest entry");
    char* manifest = malloc((size_t)length + 1);
    if (!manifest)
        fail("allocate package manifest");
    for (size_t done = 0; done < (size_t)length;) {
        la_ssize_t count = archive_read_data(reader, manifest + done, (size_t)length - done);
        archive_check(reader, count > 0);
        done += (size_t)count;
    }
    if (memchr(manifest, 0, (size_t)length))
        fail("NUL in package manifest");
    manifest[length] = 0;
    sqlite3* db = tx->db;
    check_manifest(db, manifest);
    if (expected && strcmp(expected, manifest))
        fail("archive manifest differs from signed catalog");
    sqlite3_stmt* meta = statement(db, "SELECT json_extract(?1,'$.name'),"
                                       "json_type(?1,'$.linux_abi') IS NOT NULL");
    bind_text(meta, 1, manifest);
    row(meta);
    const char* name = column(meta, 0);
    const int foreign = sqlite3_column_int(meta, 1);
    char notice[256];
    snprintf(notice, sizeof(notice), "usr/share/doc/%s/copyright", name);
    if (image_managed_package(name))
        fail("the package is managed by the boot image");

    sqlite3_stmt* previous = statement(db, "SELECT manual FROM packages WHERE name=?");
    bind_text(previous, 1, name);
    if (row(previous)) {
        if (!upgrade)
            fail("package already installed");
        manual |= sqlite3_column_int(previous, 0);
        transaction_remove(tx, name, 0);
    }
    finish(previous);
    // Verify the untouched archive against the signed catalog above. Only
    // its separate legacy interface supplement enters the installed record.
    sqlite3_stmt* pkg = statement(db, "INSERT INTO incoming VALUES(?1,CASE WHEN ?4 IS NULL THEN ?2"
                                      " ELSE json_insert(?2,'$.interfaces',json(?4)) END,?3)");
    if (supplement)
        bind_text(pkg, 4, supplement);
    bind_text(pkg, 1, name);
    bind_text(pkg, 2, manifest);
    sqlite3_bind_int(pkg, 3, manual);
    row(pkg);
    finish(pkg);

    // Index the signed image records once. A scan per data file makes
    // packages containing entire language runtimes needlessly quadratic.
    sqlite3_stmt* lookup = NULL;
    int remaining = 0, catalog = 0;
    if (foreign) {
        if (supplement)
            fail("Linux package cannot provide native interfaces");
        query(db, "CREATE TEMP TABLE IF NOT EXISTS linux_images("
                  "path TEXT PRIMARY KEY,record TEXT NOT NULL) WITHOUT ROWID;"
                  "DELETE FROM linux_images");
        sqlite3_stmt* index =
            statement(db, "INSERT INTO linux_images "
                          "SELECT key,value FROM json_each(?,'$.linux_abi.images')");
        bind_text(index, 1, manifest);
        row(index);
        remaining = sqlite3_changes(db);
        finish(index);
        lookup = statement(db, "SELECT record,json_extract(record,'$.sha256') FROM linux_images "
                               "WHERE path=?");
    }
    sqlite3_stmt* entries = statement(
        db,
        "SELECT key,json_extract(value,'$.kind'),json_extract(value,'$.mode'),"
        " coalesce(json_extract(value,'$.sha256'),''),coalesce(json_extract(value,'$.target'),''),"
        " coalesce(json_extract(value,'$.hardlink'),''),"
        " EXISTS(SELECT 1 FROM json_each(?1,'$.config_files') WHERE value=f.key)"
        " FROM json_each(?1,'$.files') f ORDER BY key");
    bind_text(entries, 1, manifest);
    sqlite3_stmt* insert = statement(db, "INSERT INTO planned VALUES(?,?,?,?,?,?,?,?)");
    while (row(entries)) {
        if (!strcmp(name, "tunix-base"))
            fail("the base metapackage cannot install files");
        const char *path = column(entries, 0), *kind = column(entries, 1);
        const char *hash = column(entries, 3), *target = column(entries, 4);
        const char* hardlink = column(entries, 5);
        int mode = sqlite3_column_int(entries, 2), directory = !strcmp(kind, "directory");
        const int in_runtime = !strncmp(path, TU_LINUX_RUNTIME "/", sizeof(TU_LINUX_RUNTIME));
        const char* record = "";
        if (lookup) {
            sqlite3_reset(lookup);
            bind_text(lookup, 1, path);
            if (row(lookup)) {
                record = column(lookup, 0);
                if (!*record || strcmp(column(lookup, 1), hash))
                    fail("Linux image record does not match payload inventory");
                --remaining;
            }
        }
        if ((!foreign && in_runtime) ||
            (foreign && directory && !in_runtime && !foreign_directory(path, notice)) ||
            (foreign && !directory && !in_runtime &&
             (strcmp(path, notice) || strcmp(kind, "file") || (mode & 0111))) ||
            (*record && (!in_runtime || strcmp(kind, "file"))) ||
            (!strcmp(path, TU_LINUX_RUNTIME) && !directory))
            fail("Linux payload outside its private runtime");
        if (foreign && !strncmp(path, LINUX_CATALOG, sizeof(LINUX_CATALOG) - 1)) {
            char owned_list[sizeof(LINUX_CATALOG) + 128 + sizeof(".list")];
            snprintf(owned_list, sizeof(owned_list), LINUX_CATALOG "%s.list", name);
            if (strcmp(owned_list, path) || strcmp(kind, "file") || *record)
                fail("unowned Linux catalog");
            catalog = 1;
        }
        if (*record && strpbrk(path, "\n\r"))
            fail("invalid Linux image name");
        const char* linux_metadata = in_runtime ? record : NULL;
        const char* reserved[] = {"etc/tunix/driver-keys", "etc/tunix/drivers",
                                  "usr/share/tunix/driver-abi"};
        for (unsigned i = 0; i < sizeof(reserved) / sizeof(*reserved); ++i) {
            size_t n = strlen(reserved[i]);
            if ((!strncmp(path, reserved[i], n) && (!path[n] || path[n] == '/')) ||
                (!directory && strlen(path) < n && !strncmp(path, reserved[i], strlen(path)) &&
                 reserved[i][strlen(path)] == '/'))
                fail("driver trust and selection are administrator-managed");
        }
        if (!valid_path(path) || !strncmp(path, "var/lib/tpkg/", 13) ||
            (!directory && !strcmp(path, "var/lib/tpkg")) || !strcmp(path, "usr/share/info/dir") ||
            sqlite3_column_type(entries, 2) != SQLITE_INTEGER || mode < 0 || mode > 0777)
            fail("unsafe or reserved package payload");
        if (strchr(path, '/')) {
            sqlite3_stmt* parent =
                statement(db, "SELECT 1 FROM planned WHERE name=? AND path=? AND kind='directory'");
            char prefix[4096];
            strcpy(prefix, path);
            *strrchr(prefix, '/') = 0;
            bind_text(parent, 1, name);
            bind_text(parent, 2, prefix);
            if (!row(parent))
                fail("package parent is not a declared directory");
            finish(parent);
        }
        archive_check(reader, archive_read_next_header(reader, &header) == ARCHIVE_OK);
        if (!entry_name(archive_entry_pathname(header), path, directory) ||
            archive_entry_uid(header) || archive_entry_gid(header) ||
            archive_entry_perm(header) != (mode_t)mode)
            fail("package payload metadata mismatch");

        char slot[32] = "";
        if (!directory) {
            sqlite3_stmt* next = statement(db, "SELECT COUNT(*)+1 FROM planned");
            row(next);
            snprintf(slot, sizeof(slot), "%lld", (long long)sqlite3_column_int64(next, 0));
            finish(next);
        }
        if (directory) {
            if (archive_entry_filetype(header) != AE_IFDIR || archive_entry_size(header) ||
                archive_entry_hardlink(header) || (mode & 0022))
                fail("unsafe directory payload");
        } else if (!strcmp(kind, "link")) {
            const char* link = archive_entry_symlink(header);
            if (archive_entry_filetype(header) != AE_IFLNK || !*target || !link ||
                strcmp(link, target) || archive_entry_size(header) ||
                archive_entry_hardlink(header))
                fail("package symlink mismatch");
            io_check(!symlinkat(target, tx->stage, slot), "stage symlink");
        } else if (!strcmp(kind, "file")) {
            if (strlen(hash) != 64 || strspn(hash, "0123456789abcdef") != 64)
                fail("invalid package payload hash");
            if (*hardlink) {
                if (!entry_name(archive_entry_hardlink(header), hardlink, 0) ||
                    archive_entry_size(header))
                    fail("package hardlink mismatch");
                sqlite3_stmt* source =
                    statement(db, "SELECT slot FROM planned WHERE name=?"
                                  " AND path=? AND kind='file' AND hash=? AND mode=?");
                bind_text(source, 1, name);
                bind_text(source, 2, hardlink);
                bind_text(source, 3, hash);
                sqlite3_bind_int(source, 4, mode);
                if (!row(source))
                    fail("unknown package hardlink target");
                int linked = openat(tx->stage, column(source, 0), O_RDONLY | O_NOFOLLOW);
                io_check(linked >= 0, "inspect staged hardlink");
                if (!compatible(db, linked, path, mode, linux_metadata))
                    fail("incompatible package hardlink destination");
                io_check(!close(linked), "close staged hardlink");
                io_check(!linkat(tx->stage, column(source, 0), tx->stage, slot, 0),
                         "stage hardlink");
                finish(source);
            } else {
                if (archive_entry_filetype(header) != AE_IFREG || archive_entry_hardlink(header))
                    fail("package regular-file mismatch");
                write_payload(tx, reader, slot, (mode_t)mode, hash, path, linux_metadata);
            }
        } else {
            fail("unsupported package payload type");
        }
        bind_text(insert, 1, path);
        bind_text(insert, 2, name);
        bind_text(insert, 3, kind);
        bind_text(insert, 4, hash);
        bind_text(insert, 5, target);
        bind_text(insert, 6, slot);
        sqlite3_bind_int(insert, 7, mode);
        int config = sqlite3_column_int(entries, 6);
        if (config && strcmp(kind, "file"))
            fail("configuration declaration must name a regular file");
        sqlite3_bind_int(insert, 8, config || (!strncmp(path, "etc/", 4) && !strcmp(kind, "file")));
        row(insert);
        sqlite3_reset(insert);
    }
    if (lookup) {
        finish(lookup);
        if (remaining)
            fail("unused Linux image record");
        sqlite3_stmt* required =
            statement(db, "SELECT 1 FROM linux_images "
                          "WHERE json_extract(record,'$.role')!='interpreter' LIMIT 1");
        if (row(required) != catalog)
            fail("missing Linux image catalog");
        finish(required);
    }
    archive_check(reader, archive_read_next_header(reader, &header) == ARCHIVE_EOF);
    archive_check(reader, archive_read_free(reader) == ARCHIVE_OK);
    finish(insert);
    finish(entries);
    sqlite3_stmt* unsigned_driver = statement(
        db, "SELECT 1 FROM planned p WHERE p.name=? AND p.path GLOB 'usr/libexec/drivers/*-drv'"
            " AND (p.kind!='file' OR NOT EXISTS (SELECT 1 FROM planned s WHERE s.name=p.name"
            " AND s.path=p.path||'.record' AND s.kind='file')) LIMIT 1");
    bind_text(unsigned_driver, 1, name);
    if (row(unsigned_driver))
        fail("driver package requires a regular executable and signed record");
    finish(unsigned_driver);
    finish(meta);
    free(manifest);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Runtime publication shared by explicit administration and package recovery. */
#include "transaction.h"
#include <tunix.h>
#include <tunix/exec_limits.h>
#include <tunix/cap_profile.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

long cap_control(unsigned op, const void* data) {
    long result = tunix_syscall6(TU_CAP_PROFILE, op, (uintptr_t)data, 0, 0, 0, 0);
    if (result < 0) {
        errno = (int)-result;
        io_check(0, "kernel capability policy");
    }
    return result;
}

static unsigned nibble(char c) {
    if (c >= '0' && c <= '9')
        return (unsigned)(c - '0');
    if (c >= 'a' && c <= 'f')
        return (unsigned)(c - 'a' + 10);
    fail("invalid stored SHA-256");
    return 0;
}

static int compare_digest(const void* left, const void* right) {
    return memcmp(left, right, 32);
}

void cap_publish(sqlite3* db, const char* name) {
    sqlite3_stmt* spec = statement(
        db, "SELECT g.id,g.entry,g.launcher_uid,g.run_uid,g.run_gid,"
            "(SELECT count(*) FROM cap_member WHERE generation=g.id)"
            " FROM cap_profile p JOIN cap_generation g ON g.id=p.active AND g.profile=p.name"
            " WHERE p.name=?");
    bind_text(spec, 1, name);
    if (!row(spec)) {
        finish(spec);
        cap_control(TU_CAP_DISABLE, name);
        return;
    }
    struct tunix_cap_generation request = {.version = 1, .size = sizeof(request)};
    const char* entry = column(spec, 1);
    if (strlen(entry) >= sizeof(request.entry) || strlen(name) >= sizeof(request.name))
        fail("invalid profile name or entry");
    strcpy(request.entry, entry);
    strcpy(request.name, name);
    request.generation = sqlite3_column_int64(spec, 0);
    request.launcher_uid = sqlite3_column_int64(spec, 2);
    request.run_uid = sqlite3_column_int64(spec, 3);
    request.run_gid = sqlite3_column_int64(spec, 4);
    request.member_count = sqlite3_column_int64(spec, 5);
    finish(spec);
    sqlite3_stmt* grants = statement(db, "SELECT family,port FROM cap_bind WHERE generation=?");
    sqlite3_bind_int64(grants, 1, request.generation);
    while (row(grants)) {
        unsigned family = sqlite3_column_int(grants, 0), port = sqlite3_column_int(grants, 1);
        if ((family != 4 && family != 6) || !port || port >= 1024)
            fail("invalid network bind grant");
        request.tcp_bind[family == 6][port / 64] |= UINT64_C(1) << (port % 64);
    }
    finish(grants);
    if (!request.member_count || request.member_count > SIZE_MAX / 32)
        fail("invalid member count");
    unsigned char* hashes = calloc(request.member_count, 32);
    if (!hashes)
        fail("allocate kernel manifest");
    sqlite3_stmt* members = statement(db, "SELECT path,digest FROM cap_member WHERE generation=?"
                                          " ORDER BY (path=?2) DESC,path");
    sqlite3_bind_int64(members, 1, request.generation);
    bind_text(members, 2, request.entry);
    size_t count = 0;
    while (row(members)) {
        const char* digest = column(members, 1);
        if (strlen(digest) != 64 || count >= request.member_count ||
            (!count && strcmp(column(members, 0), request.entry)))
            fail("invalid membership");
        for (unsigned i = 0; i < 32; ++i)
            hashes[count * 32 + i] = (nibble(digest[2 * i]) << 4) | nibble(digest[2 * i + 1]);
        ++count;
    }
    finish(members);
    if (count != request.member_count)
        fail("incomplete membership");
    sqlite3_stmt* manifest = statement(
        db,
        "SELECT coalesce((SELECT sum(CASE operation WHEN 'compat-view' THEN 1 WHEN 'remote-auth' THEN 2 END) FROM cap_service WHERE generation=?1),0)"
        "+coalesce((SELECT sum(CASE operation WHEN 'session-listener' THEN 4 WHEN 'session-monitor' THEN 8 END) FROM cap_session_grant WHERE generation=?1),0)"
        "+16*EXISTS(SELECT 1 FROM cap_jit_grant WHERE generation=?1),"
        "(SELECT coalesce(sum(length(CAST(value AS BLOB))+1),0) FROM cap_argument WHERE generation=?1)");
    sqlite3_bind_int64(manifest, 1, request.generation);
    if (!row(manifest))
        fail("cannot read launch manifest");
    request.service_flags = sqlite3_column_int(manifest, 0);
    request.argument_bytes = sqlite3_column_int64(manifest, 1);
    finish(manifest);
    if (request.argument_bytes > TU_ARG_MAX)
        fail("profile arguments exceed exec limit");
    char* arguments = request.argument_bytes ? malloc(request.argument_bytes) : NULL;
    if (request.argument_bytes && !arguments)
        fail("allocate argument manifest");
    manifest = statement(db, "SELECT value FROM cap_argument WHERE generation=? ORDER BY position");
    sqlite3_bind_int64(manifest, 1, request.generation);
    size_t used = 0;
    while (row(manifest)) {
        const char* word = column(manifest, 0);
        size_t bytes = strlen(word) + 1;
        if (bytes > request.argument_bytes - used)
            fail("invalid stored argument");
        memcpy(arguments + used, word, bytes);
        used += bytes;
    }
    finish(manifest);
    if (used != request.argument_bytes)
        fail("incomplete argument manifest");
    request.arguments = (uintptr_t)arguments;
    /* The entry keeps slot zero. The kernel searches the remaining set on
     * every new ELF mapping, so pay the sorting cost once at publication. */
    qsort(hashes + 32, count - 1, 32, compare_digest);
    request.digests = (uintptr_t)hashes;
    cap_control(TU_CAP_PUBLISH, &request);
    free(arguments);
    free(hashes);
}

/* File replacement and signer changes both invalidate trust. Remember the
 * last approved generation before touching any pathname. Subsequent crash
 * replay can repeat the withdrawal and finish without trusting partial files. */
void cap_prepare_updates(sqlite3* db) {
    query(db,
          "UPDATE cap_profile SET candidate=NULL WHERE candidate IN ("
          "SELECT m.generation FROM cap_member m WHERE m.path IN (SELECT '/'||path FROM actions)"
          " OR m.package IN (SELECT name FROM outgoing UNION SELECT name FROM incoming));"
          "INSERT OR IGNORE INTO cap_refresh"
          " SELECT DISTINCT p.name,p.active FROM cap_profile p"
          " JOIN cap_member m ON m.generation=p.active WHERE"
          " m.path IN (SELECT '/'||path FROM actions) OR"
          " m.package IN (SELECT name FROM outgoing UNION SELECT name FROM incoming)");
    sqlite3_stmt* pending = statement(db, "SELECT name FROM cap_refresh ORDER BY name");
    while (row(pending))
        cap_control(TU_CAP_DISABLE, column(pending, 0));
    finish(pending);
}

struct closure {
    sqlite3_stmt* member;
    int valid;
};

static void check_edge(void* context, const char* name) {
    struct closure* closure = context;
    char path[sizeof("/usr/lib/") + 255];
    if (*name != '/') {
        if (strlen(name) > 255 || strchr(name, '/')) {
            closure->valid = 0;
            return;
        }
        snprintf(path, sizeof(path), "/lib/%s", name);
        struct stat status;
        if (stat(path, &status) < 0) {
            if (errno != ENOENT)
                closure->valid = 0;
            snprintf(path, sizeof(path), "/usr/lib/%s", name);
        }
        name = path;
    }
    bind_text(closure->member, 2, name);
    if (!row(closure->member))
        closure->valid = 0;
    sqlite3_reset(closure->member);
}

/* Signed updates may replace a previously reviewed member in place. New
 * dependency paths and new publishers require fresh administrator review. */
int cap_valid_closure(sqlite3* db, sqlite3_int64 id) {
    sqlite3_stmt* files = statement(db, "SELECT path,digest FROM cap_member WHERE generation=?");
    sqlite3_bind_int64(files, 1, id);
    struct closure closure = {
        .member = statement(db, "SELECT 1 FROM cap_member WHERE generation=?1 AND path=?2"),
        .valid = 1,
    };
    sqlite3_bind_int64(closure.member, 1, id);
    int any = 0;
    while (closure.valid && row(files)) {
        any = 1;
        const char* path = column(files, 0);
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_TUNIX_IMAGE_SOURCE);
        struct stat status;
        closure.valid = fd >= 0 && fstat(fd, &status) == 0 && S_ISREG(status.st_mode);
        if (closure.valid) {
            char digest[65];
            hash_fd(fd, digest);
            closure.valid =
                !strcmp(digest, column(files, 1)) &&
                tpkg_inspect_image(fd, path + 1, status.st_mode, check_edge, &closure) &&
                closure.valid;
        }
        if (fd >= 0)
            close(fd);
    }
    finish(files);
    finish(closure.member);
    return any && closure.valid;
}

void cap_copy_rows(sqlite3* db, const char* sql, sqlite3_int64 prior, sqlite3_int64 next) {
    sqlite3_stmt* s = statement(db, sql);
    sqlite3_bind_int64(s, 1, prior);
    if (sqlite3_bind_parameter_count(s) == 2)
        sqlite3_bind_int64(s, 2, next);
    row(s);
    finish(s);
}

void cap_copy_policy(sqlite3* db, sqlite3_int64 prior, sqlite3_int64 next) {
    cap_copy_rows(db,
                  "INSERT INTO cap_bind SELECT ?2,family,port FROM cap_bind WHERE generation=?1",
                  prior, next);
    cap_copy_rows(
        db,
        "INSERT INTO cap_local_key SELECT ?2,path,publisher FROM cap_local_key WHERE generation=?1",
        prior, next);
    cap_copy_rows(
        db,
        "INSERT INTO cap_declaration SELECT ?2,package,spec FROM cap_declaration WHERE generation=?1",
        prior, next);
    cap_copy_rows(
        db,
        "INSERT INTO cap_argument SELECT ?2,position,value FROM cap_argument WHERE generation=?1",
        prior, next);
    cap_copy_rows(db, "INSERT INTO cap_jit_grant SELECT ?2 FROM cap_jit_grant WHERE generation=?1",
                  prior, next);
    cap_copy_rows(
        db,
        "INSERT INTO cap_session_grant SELECT ?2,operation FROM cap_session_grant WHERE generation=?1",
        prior, next);
    cap_copy_rows(
        db, "INSERT INTO cap_service SELECT ?2,operation FROM cap_service WHERE generation=?1",
        prior, next);
}

static void refresh(sqlite3* db, sqlite3_int64 prior) {
    sqlite3_stmt* trust = statement(
        db,
        "SELECT 1 FROM cap_member m LEFT JOIN owned o"
        " ON o.path=substr(m.path,2) LEFT JOIN package_origin p ON p.name=o.name"
        " WHERE m.generation=? AND m.package IS NOT NULL AND"
        " (o.name IS NOT m.package OR o.kind IS NOT 'file' OR o.config OR"
        " p.publisher IS NOT m.publisher OR (o.hash<>m.digest AND m.publisher IS NULL)) LIMIT 1");
    sqlite3_bind_int64(trust, 1, prior);
    int eligible = !row(trust);
    finish(trust);
    trust = statement(
        db, "SELECT 1 FROM cap_declaration d WHERE d.generation=? AND"
            " NOT EXISTS(SELECT 1 FROM packages p,json_each(p.manifest,'$.capability_profiles') j"
            " WHERE p.name=d.package AND j.value=d.spec)");
    sqlite3_bind_int64(trust, 1, prior);
    eligible = eligible && !row(trust);
    finish(trust);
    sqlite3_int64 next = 0;
    if (eligible) {
        cap_copy_rows(
            db,
            "INSERT INTO cap_generation(profile,entry,launcher_uid,run_uid,run_gid)"
            " SELECT profile,entry,launcher_uid,run_uid,run_gid FROM cap_generation WHERE id=?1",
            prior, 0);
        next = sqlite3_last_insert_rowid(db);
        cap_copy_rows(db,
                      "INSERT INTO cap_member SELECT ?2,m.path,CASE WHEN m.publisher IS NULL"
                      " THEN m.digest ELSE o.hash END,m.package,m.publisher FROM cap_member m"
                      " LEFT JOIN owned o ON o.path=substr(m.path,2) WHERE generation=?1",
                      prior, next);
        cap_copy_policy(db, prior, next);
        eligible = cap_valid_closure(db, next);
    }
    cap_copy_rows(db, "UPDATE cap_profile SET active=nullif(?2,0),candidate=NULL WHERE active=?1",
                  prior, eligible ? next : 0);
    if (!eligible)
        cap_copy_rows(db,
                      "INSERT OR REPLACE INTO cap_review SELECT profile,id,"
                      "'installed member, publisher, declaration or dependency closure changed'"
                      " FROM cap_generation WHERE id=?1",
                      prior, 0);
    if (!eligible)
        fprintf(stderr,
                "capctl: generation %lld requires administrator review after package change\n",
                (long long)prior);
}

void cap_finish_updates(sqlite3* db) {
    sqlite3_stmt* work = statement(db, "SELECT EXISTS(SELECT 1 FROM cap_refresh)");
    int pending = row(work) && sqlite3_column_int(work, 0);
    finish(work);
    if (pending) {
        query(db, "BEGIN IMMEDIATE");
        work = statement(db, "SELECT prior FROM cap_refresh ORDER BY name");
        while (row(work))
            refresh(db, sqlite3_column_int64(work, 0));
        finish(work);
        query(db, "INSERT OR IGNORE INTO cap_publish_pending SELECT name FROM cap_refresh;"
                  "DELETE FROM cap_refresh;COMMIT");
    }
    work = statement(db, "SELECT name FROM cap_publish_pending ORDER BY name");
    int published = 0;
    while (row(work)) {
        cap_publish(db, column(work, 0));
        published = 1;
    }
    finish(work);
    if (published)
        query(db, "DELETE FROM cap_publish_pending");
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Local capability-profile enrollment. A candidate captures evidence for review.
// Activation can refer only to an exact immutable generation belonging to its profile.
#include "transaction.h"
#include <tunix/cap_profile.h>
#include <tunix.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/pem.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(void) {
    fprintf(
        stderr,
        "Usage: capctl create|edit NAME /ENTRY\n"
        "       capctl stage NAME LAUNCH_UID RUN_UID RUN_GID FAMILY PORT [GRANT | /MODULE ...] [-- ARG ...]\n"
        "       capctl stage-package NAME PACKAGE\n"
        "       capctl show NAME | approve NAME GENERATION | disable NAME\n"
        "       capctl verify|explain NAME | status | sync\n"
        "       capctl trust-member NAME /MEMBER PUBKEY | import-release NAME /MEMBER SIGNATURE\n");
    exit(2);
}

static sqlite3_int64 number(const char* arg, sqlite3_int64 maximum) {
    if (!*arg || strspn(arg, "0123456789") != strlen(arg))
        usage();
    errno = 0;
    char* end;
    long long value = strtoll(arg, &end, 10);
    if (errno || *end || value < 0 || value > maximum)
        usage();
    return value;
}

static void path_check(const char* path) {
    if (*path != '/' || !valid_path(path + 1))
        fail("expected an absolute normalized path");
}

static void change(sqlite3* db, sqlite3_stmt* stmt) {
    row(stmt);
    finish(stmt);
    if (sqlite3_changes(db) != 1)
        fail("unknown profile or stale candidate");
}

static void enqueue(sqlite3* db, const char* path) {
    path_check(path);
    sqlite3_stmt* stmt = statement(db, "INSERT OR IGNORE INTO cap_queue(path) VALUES(?)");
    bind_text(stmt, 1, path);
    row(stmt);
    finish(stmt);
}

static void dependency(void* context, const char* name) {
    sqlite3* db = context;
    if (*name == '/') {
        enqueue(db, name);
        return;
    }
    char path[sizeof("/usr/lib/") + 255];
    if (strlen(name) > 255 || !strcmp(name, ".") || !strcmp(name, ".."))
        fail("invalid dependency basename");
    snprintf(path, sizeof(path), "/lib/%s", name);
    struct stat status;
    if (stat(path, &status)) {
        if (errno != ENOENT)
            fail("cannot resolve library");
        snprintf(path, sizeof(path), "/usr/lib/%s", name);
    }
    enqueue(db, path);
}

static void member(struct transaction* tx, sqlite3_int64 generation, const char* path) {
    path_check(path);
    // Record an exact local pin. Only declare managed provenance when the
    // observed digest equals a non-config file in the authenticated inventory.
    // Native image-source descriptors keep metadata and content immutable
    // while hashing and reading DT_NEEDED, including across pathname replacement.
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_TUNIX_IMAGE_SOURCE);
    struct stat status;
    io_check(fd >= 0 && !fstat(fd, &status) && S_ISREG(status.st_mode), "open profile member");
    char digest[65];
    hash_fd(fd, digest);
    if (!tpkg_inspect_image(fd, path + 1, status.st_mode, dependency, tx->db))
        fail("invalid native executable or library");
    close(fd);
    sqlite3_stmt* stmt = statement(
        tx->db,
        "INSERT INTO cap_member SELECT ?1,?2,?3,o.name,p.publisher FROM (SELECT 1)"
        " LEFT JOIN owned o ON o.path=substr(?2,2) AND o.hash=?3 AND o.kind='file' AND NOT o.config"
        " LEFT JOIN package_origin p ON p.name=o.name");
    sqlite3_bind_int64(stmt, 1, generation);
    bind_text(stmt, 2, path);
    bind_text(stmt, 3, digest);
    change(tx->db, stmt);
}

static void stage(struct transaction* tx, const char* name, int argc, char** argv) {
    sqlite3* db = tx->db;
    sqlite3_stmt* gen =
        statement(db, "INSERT INTO cap_generation(profile,entry,launcher_uid,run_uid,run_gid)"
                      " SELECT name,entry,?2,?3,?4 FROM cap_profile WHERE name=?1");
    bind_text(gen, 1, name);
    for (int i = 0; i < 3; ++i)
        sqlite3_bind_int64(gen, i + 2, number(argv[i], UINT32_MAX - 1));
    change(db, gen);
    sqlite3_int64 id = sqlite3_last_insert_rowid(db);
    if (strcmp(argv[3], "none") || strcmp(argv[4], "0")) {
        sqlite3_stmt* grant = statement(db, "INSERT INTO cap_bind VALUES(?,?,?)");
        sqlite3_bind_int64(grant, 1, id);
        sqlite3_bind_int64(grant, 2, number(argv[3], 6));
        sqlite3_bind_int64(grant, 3, number(argv[4], 1023));
        change(db, grant);
    }
    sqlite3_stmt* entry = statement(db, "SELECT entry FROM cap_generation WHERE id=?");
    sqlite3_bind_int64(entry, 1, id);
    if (!row(entry))
        fail("candidate unavailable");
    query(db, "CREATE TEMP TABLE cap_queue(path TEXT PRIMARY KEY,done INTEGER DEFAULT 0)");
    enqueue(db, column(entry, 0));
    finish(entry);
    int fixed = 0;
    for (int i = 5; i < argc; ++i) {
        if (fixed) {
            sqlite3_stmt* arg = statement(db, "INSERT INTO cap_argument VALUES(?,?,?)");
            sqlite3_bind_int64(arg, 1, id);
            sqlite3_bind_int(arg, 2, i);
            bind_text(arg, 3, argv[i]);
            change(db, arg);
            continue;
        }
        if (!strcmp(argv[i], "--")) {
            fixed = 1;
            continue;
        }
        if (!strcmp(argv[i], "jit-code")) {
            sqlite3_stmt* grant = statement(db, "INSERT INTO cap_jit_grant VALUES(?)");
            sqlite3_bind_int64(grant, 1, id);
            change(db, grant);
            continue;
        }
        if (!strcmp(argv[i], "session-listener") || !strcmp(argv[i], "session-monitor")) {
            sqlite3_stmt* grant = statement(db, "INSERT INTO cap_session_grant VALUES(?,?)");
            sqlite3_bind_int64(grant, 1, id);
            bind_text(grant, 2, argv[i]);
            change(db, grant);
            continue;
        }
        if (!strcmp(argv[i], "compat-view") || !strcmp(argv[i], "remote-auth")) {
            sqlite3_stmt* service = statement(db, "INSERT INTO cap_service VALUES(?,?)");
            sqlite3_bind_int64(service, 1, id);
            bind_text(service, 2, argv[i]);
            change(db, service);
            continue;
        }
        if (strncmp(argv[i], "tcp4/", 5) && strncmp(argv[i], "tcp6/", 5)) {
            enqueue(db, argv[i]);
            continue;
        }
        sqlite3_stmt* extra = statement(db, "INSERT INTO cap_bind VALUES(?,?,?)");
        sqlite3_bind_int64(extra, 1, id);
        sqlite3_bind_int(extra, 2, argv[i][3] - '0');
        sqlite3_bind_int(extra, 3, number(argv[i] + 5, 1023));
        change(db, extra);
    }
    for (;;) {
        sqlite3_stmt* next = statement(db, "SELECT path FROM cap_queue WHERE done=0 LIMIT 1");
        if (!row(next)) {
            finish(next);
            break;
        }
        char* path = strdup(column(next, 0));
        if (!path)
            fail("allocate image pathname");
        finish(next);
        member(tx, id, path);
        sqlite3_stmt* done = statement(db, "UPDATE cap_queue SET done=1 WHERE path=?");
        bind_text(done, 1, path);
        change(db, done);
        free(path);
    }
    sqlite3_stmt* select = statement(db, "UPDATE cap_profile SET candidate=? WHERE name=?");
    sqlite3_bind_int64(select, 1, id);
    bind_text(select, 2, name);
    change(db, select);
}

/* A package may propose authority. Only an administrator can stage it;
 * publishing still requires review and approval of the resulting generation. */
static void stage_package(struct transaction* tx, const char* name, const char* package) {
    if (!valid_name(package))
        usage();
    sqlite3* db = tx->db;
    sqlite3_stmt* decl = statement(
        db,
        "SELECT j.value,json_extract(j.value,'$.entry'),"
        " json_extract(j.value,'$.launcher_uid'),json_extract(j.value,'$.uid'),"
        " json_extract(j.value,'$.gid'),json_extract(j.value,'$.family'),json_extract(j.value,'$.port')"
        " FROM packages p,json_each(p.manifest,'$.capability_profiles') j"
        " WHERE p.name=?1 AND j.type='object' AND json_extract(j.value,'$.name')=?2");
    bind_text(decl, 1, package);
    bind_text(decl, 2, name);
    if (!row(decl))
        fail("no matching package declaration");
    const char* entry = column(decl, 1);
    path_check(entry);
    sqlite3_stmt* draft = statement(
        db,
        "INSERT INTO cap_profile(name,entry)"
        " SELECT ?1,'/'||path FROM owned WHERE name=?3 AND path=substr(?2,2) AND kind='file' AND NOT config"
        " ON CONFLICT(name) DO UPDATE SET entry=excluded.entry,candidate=NULL");
    bind_text(draft, 1, name);
    bind_text(draft, 2, entry);
    bind_text(draft, 3, package);
    change(db, draft);
    char* spec = strdup(column(decl, 0));
    if (!spec)
        fail("copy package declaration");
    sqlite3_stmt* shape = statement(
        db,
        "SELECT 1 FROM json_each(?1) WHERE key NOT IN"
        " ('name','entry','launcher_uid','uid','gid','family','port','modules','grants','arguments')"
        " OR (key IN ('modules','grants','arguments') AND type<>'array') LIMIT 1");
    bind_text(shape, 1, spec);
    if (row(shape))
        fail("unrecognized package profile field or array");
    finish(shape);
    sqlite3_stmt* size = statement(
        db,
        "SELECT 6 + coalesce(json_array_length(?1,'$.modules'),0)"
        " + coalesce(json_array_length(?1,'$.grants'),0) + coalesce(json_array_length(?1,'$.arguments'),0)");
    bind_text(size, 1, spec);
    if (!row(size))
        fail("cannot size declaration");
    sqlite3_int64 count = sqlite3_column_int64(size, 0);
    if (count < 6 || count > INT_MAX)
        fail("invalid package declaration size");
    finish(size);
    char** args = calloc((size_t)count, sizeof(*args));
    if (!args)
        fail("allocate package grant");
    for (int i = 0; i < 5; ++i) {
        if (sqlite3_column_type(decl, i + 2) != SQLITE_INTEGER)
            fail("expected integer package grant");
        args[i] = strdup(column(decl, i + 2));
        if (!args[i])
            fail("copy package grant");
    }
    if (row(decl))
        fail("ambiguous package declaration");
    finish(decl);
    if (!strcmp(args[3], "0") && !strcmp(args[4], "0")) {
        free(args[3]);
        args[3] = strdup("none");
        if (!args[3])
            fail("allocate package grant");
    }
    int used = 5;
    const char* fields[] = {"$.modules", "$.grants", "$.arguments"};
    for (unsigned field = 0; field < 3; ++field) {
        if (field == 2) {
            args[used++] = strdup("--");
            if (!args[used - 1])
                fail("allocate argument separator");
        }
        sqlite3_stmt* items = statement(db, "SELECT type,value FROM json_each(?1,?2) ORDER BY key");
        bind_text(items, 1, spec);
        bind_text(items, 2, fields[field]);
        while (row(items)) {
            if (strcmp(column(items, 0), "text") || used >= count)
                fail("invalid declaration item");
            const char* value = column(items, 1);
            if (!field)
                path_check(value);
            if (field == 1 && strcmp(value, "session-listener") &&
                strcmp(value, "session-monitor") && strcmp(value, "remote-auth") &&
                strcmp(value, "compat-view") && strcmp(value, "jit-code") &&
                strncmp(value, "tcp4/", 5) && strncmp(value, "tcp6/", 5))
                fail("unknown service grant");
            args[used++] = strdup(value);
            if (!args[used - 1])
                fail("allocate declaration item");
        }
        finish(items);
    }
    stage(tx, name, used, args);
    for (int i = 0; i < used; ++i)
        free(args[i]);
    free(args);
    draft = statement(
        db, "INSERT INTO cap_declaration SELECT candidate,?2,?3 FROM cap_profile WHERE name=?1");
    bind_text(draft, 1, name);
    bind_text(draft, 2, package);
    bind_text(draft, 3, spec);
    change(db, draft);
    free(spec);
}

static void show(sqlite3* db, const char* name) {
    sqlite3_stmt* stmt = statement(
        db,
        "SELECT p.entry,p.active,p.candidate,g.id,g.launcher_uid,g.run_uid,g.run_gid,"
        " coalesce((SELECT group_concat('tcp'||family||'/'||port) FROM cap_bind WHERE generation=g.id),''),"
        " m.path,m.digest,coalesce(m.package,''),hex(m.publisher) FROM cap_profile p"
        " LEFT JOIN cap_generation g ON g.profile=p.name AND g.id IN (p.active,p.candidate)"
        " LEFT JOIN cap_member m ON m.generation=g.id"
        " WHERE p.name=? ORDER BY g.id,m.path");
    bind_text(stmt, 1, name);
    int found = 0;
    sqlite3_int64 last = 0;
    while (row(stmt)) {
        if (!found++)
            printf("%s entry=%s active=%lld candidate=%lld\n", name, column(stmt, 0),
                   (long long)sqlite3_column_int64(stmt, 1),
                   (long long)sqlite3_column_int64(stmt, 2));
        sqlite3_int64 gen = sqlite3_column_int64(stmt, 3);
        if (!gen)
            continue;
        if (gen != last)
            printf("generation=%lld launcher=%lld uid=%lld gid=%lld bind=%s\n", (long long)gen,
                   (long long)sqlite3_column_int64(stmt, 4),
                   (long long)sqlite3_column_int64(stmt, 5),
                   (long long)sqlite3_column_int64(stmt, 6), column(stmt, 7));
        if (gen != last) {
            sqlite3_stmt* policy = statement(
                db,
                "SELECT 'service',operation FROM cap_service WHERE generation=?1"
                " UNION ALL SELECT 'service',operation FROM cap_session_grant WHERE generation=?1"
                " UNION ALL SELECT 'vm','jit-code' FROM cap_jit_grant WHERE generation=?1"
                " UNION ALL SELECT 'argument',value FROM (SELECT value FROM cap_argument WHERE generation=?1 ORDER BY position)"
                " UNION ALL SELECT 'local-key',path||' '||hex(publisher) FROM cap_local_key WHERE generation=?1");
            sqlite3_bind_int64(policy, 1, gen);
            while (row(policy))
                printf("  %s %s\n", column(policy, 0), column(policy, 1));
            finish(policy);
        }
        last = gen;
        printf("  %s %s package=%s publisher=%s\n", column(stmt, 8), column(stmt, 9),
               column(stmt, 10), column(stmt, 11));
    }
    finish(stmt);
    if (!found)
        fail("unknown profile");
    stmt = statement(db, "SELECT prior,reason FROM cap_review WHERE profile=?");
    bind_text(stmt, 1, name);
    if (row(stmt))
        printf("review required after generation %lld: %s\n",
               (long long)sqlite3_column_int64(stmt, 0), column(stmt, 1));
    finish(stmt);
}

/* Verify disk contents through the same immutable descriptor used by staging.
 * This report is observational. Exec and image mapping always repeat admission
 * against the object they actually load. */
static void verify(sqlite3* db, const char* name) {
    sqlite3_stmt* stmt =
        statement(db, "SELECT coalesce(candidate,active) FROM cap_profile WHERE name=?");
    bind_text(stmt, 1, name);
    sqlite3_int64 id = row(stmt) ? sqlite3_column_int64(stmt, 0) : 0;
    finish(stmt);
    if (!id || !cap_valid_closure(db, id))
        fail("no matching verified generation");
}

/* Key enrollment applies only to a single local member in an already
 * approved generation. Keys never authorize a new path, grant or launcher. */
static void trust_member(sqlite3* db, const char* name, const char* path, const char* key) {
    path_check(path);
    FILE* file = fopen(key, "r");
    io_check(file != NULL, "open local public key");
    EVP_PKEY* pub = PEM_read_PUBKEY(file, NULL, NULL, NULL);
    fclose(file);
    unsigned char bytes[32];
    size_t size = sizeof(bytes);
    if (!pub || !EVP_PKEY_is_a(pub, "ED25519") ||
        EVP_PKEY_get_raw_public_key(pub, bytes, &size) != 1 || size != sizeof(bytes))
        fail("expected an Ed25519 public key");
    EVP_PKEY_free(pub);
    sqlite3_stmt* stmt = statement(
        db,
        "INSERT OR REPLACE INTO cap_local_key"
        " SELECT p.active,m.path,?3 FROM cap_profile p JOIN cap_member m ON m.generation=p.active"
        " WHERE p.name=?1 AND m.path=?2 AND m.package IS NULL");
    bind_text(stmt, 1, name);
    bind_text(stmt, 2, path);
    if (sqlite3_bind_blob(stmt, 3, bytes, sizeof(bytes), SQLITE_TRANSIENT) != SQLITE_OK)
        fail("record member publisher");
    change(db, stmt);
}

static void import_release(sqlite3* db, const char* name, const char* path, const char* signature) {
    path_check(path);
    sqlite3_stmt* stmt =
        statement(db, "SELECT k.generation,k.publisher FROM cap_profile p"
                      " JOIN cap_local_key k ON k.generation=p.active WHERE p.name=? AND k.path=?");
    bind_text(stmt, 1, name);
    bind_text(stmt, 2, path);
    if (!row(stmt) || sqlite3_column_bytes(stmt, 1) != 32)
        fail("member has no approved release key");
    sqlite3_int64 prior = sqlite3_column_int64(stmt, 0);
    EVP_PKEY* key =
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, sqlite3_column_blob(stmt, 1), 32);
    finish(stmt);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_TUNIX_IMAGE_SOURCE);
    io_check(fd >= 0, "open immutable local release");
    char digest[65];
    hash_fd(fd, digest);
    close(fd);
    unsigned char sig[64];
    FILE* f = fopen(signature, "rb");
    if (!f || fread(sig, 1, sizeof(sig), f) != sizeof(sig) || fgetc(f) != EOF || ferror(f))
        fail("expected a 64-byte detached release signature");
    fclose(f);
    char* message = NULL;
    int length = asprintf(&message, "tunix-cap-release-v1\n%s\n%lld\n%s\n%s\n", name,
                          (long long)prior, path, digest);
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (length < 0 || !key || !ctx || EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, key) != 1 ||
        EVP_DigestVerify(ctx, sig, sizeof(sig), (unsigned char*)message, length) != 1)
        fail("invalid local release signature");
    free(message);
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    cap_copy_rows(
        db,
        "INSERT INTO cap_generation(profile,entry,launcher_uid,run_uid,run_gid)"
        " SELECT profile,entry,launcher_uid,run_uid,run_gid FROM cap_generation WHERE id=?1",
        prior, 0);
    sqlite3_int64 next = sqlite3_last_insert_rowid(db);
    cap_copy_rows(db,
                  "INSERT INTO cap_member SELECT ?2,path,digest,package,publisher FROM cap_member"
                  " WHERE generation=?1",
                  prior, next);
    cap_copy_policy(db, prior, next);
    stmt = statement(db, "UPDATE cap_member SET digest=? WHERE generation=? AND path=?");
    bind_text(stmt, 1, digest);
    sqlite3_bind_int64(stmt, 2, next);
    bind_text(stmt, 3, path);
    change(db, stmt);
    if (!cap_valid_closure(db, next))
        fail("release changes unapproved dependencies or another pinned member");
    cap_copy_rows(db, "UPDATE cap_profile SET active=?2,candidate=NULL WHERE active=?1", prior,
                  next);
}

int main(int argc, char** argv) {
    int sync = argc == 2 && !strcmp(argv[1], "sync");
    int status = argc == 2 && !strcmp(argv[1], "status");
    if (!status && !sync && (argc < 3 || !valid_name(argv[2])))
        usage();
    const char *op = argv[1], *name = argv[2];
    if (geteuid())
        fail("profile administration requires root");
    umask(0077);
    sqlite3* db = NULL;
    if (sqlite3_open_v2(TPKG_DATABASE_PATH, &db,
                        SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        NULL) != SQLITE_OK)
        fail("open capability profile database");
    struct transaction tx = {.db = db};
    transaction_open(&tx, db);
    query(db, "BEGIN IMMEDIATE");
    if (status) {
        sqlite3_stmt* all = statement(db, "SELECT name,coalesce(active,0),coalesce(candidate,0)"
                                          " FROM cap_profile ORDER BY name");
        while (row(all)) {
            const char* item = column(all, 0);
            printf("%s approved=%lld live=%ld candidate=%lld\n", item,
                   (long long)sqlite3_column_int64(all, 1), cap_control(TU_CAP_STATUS, item),
                   (long long)sqlite3_column_int64(all, 2));
        }
        finish(all);
    } else if (sync) {
        sqlite3_stmt* all = statement(db, "SELECT name FROM cap_profile ORDER BY name");
        while (row(all))
            cap_publish(db, column(all, 0));
        finish(all);
        query(db, "COMMIT");
        return sqlite3_close(db) != SQLITE_OK;
    } else if ((!strcmp(op, "create") || !strcmp(op, "edit")) && argc == 4) {
        path_check(argv[3]);
        sqlite3_stmt* stmt =
            statement(db, !strcmp(op, "create")
                              ? "INSERT INTO cap_profile(name,entry) VALUES(?1,?2)"
                              : "UPDATE cap_profile SET entry=?2,candidate=NULL WHERE name=?1");
        bind_text(stmt, 1, name);
        bind_text(stmt, 2, argv[3]);
        change(db, stmt);
    } else if (!strcmp(op, "stage-package") && argc == 4) {
        stage_package(&tx, name, argv[3]);
    } else if (!strcmp(op, "stage") && argc >= 8) {
        stage(&tx, name, argc - 3, argv + 3);
    } else if (!strcmp(op, "approve") && argc == 4) {
        sqlite3_stmt* stmt = statement(db, "UPDATE cap_profile SET active=candidate,candidate=NULL"
                                           " WHERE name=? AND candidate=?");
        bind_text(stmt, 1, name);
        sqlite3_int64 id = number(argv[3], LLONG_MAX);
        sqlite3_bind_int64(stmt, 2, id);
        change(db, stmt);
        if (!cap_valid_closure(db, id))
            fail("candidate files or dependency resolution changed since staging");
    } else if (!strcmp(op, "disable") && argc == 3) {
        sqlite3_stmt* stmt =
            statement(db, "UPDATE cap_profile SET active=NULL,candidate=NULL WHERE name=?");
        bind_text(stmt, 1, name);
        change(db, stmt);
    } else if (!strcmp(op, "trust-member") && argc == 5) {
        trust_member(db, name, argv[3], argv[4]);
    } else if (!strcmp(op, "import-release") && argc == 5) {
        import_release(db, name, argv[3], argv[4]);
    } else if (!strcmp(op, "verify") && argc == 3) {
        verify(db, name);
    } else if ((strcmp(op, "show") && strcmp(op, "explain")) || argc != 3) {
        usage();
    }
    // Withdraw before committing a replacement. An interrupted publisher
    // leaves the live policy disabled until reconciliation with durable state.
    int updating =
        !strcmp(op, "approve") || !strcmp(op, "disable") || !strcmp(op, "import-release");
    if (updating) {
        sqlite3_stmt* review = statement(db, "DELETE FROM cap_review WHERE profile=?");
        bind_text(review, 1, name);
        row(review);
        finish(review);
        sqlite3_stmt* pending =
            statement(db, "INSERT OR IGNORE INTO cap_publish_pending VALUES(?)");
        bind_text(pending, 1, name);
        row(pending);
        finish(pending);
        cap_control(TU_CAP_DISABLE, name);
    }
    query(db, "COMMIT");
    if (updating)
        cap_finish_updates(db);
    if (!status)
        show(db, name);
    return sqlite3_close(db) != SQLITE_OK;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "planner.h"
#include "interfaces.h"
#include "catalog.h"

#include <solv/evr.h>
#include <solv/pool.h>
#include <solv/repo.h>
#include <solv/solver.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct candidate {
    char *manifest, *digest, *supplement;
    sqlite3_int64 size;
    FILE* download;
    int manual, held, installed;
};

struct universe {
    Pool* pool;
    Repo *installed, *available;
    struct candidate* entries;
    size_t capacity;
    Queue jobs;
};

static void universe_init(struct universe* u) {
    memset(u, 0, sizeof(*u));
    u->pool = pool_create();
    if (pool_setdisttype(u->pool, DISTTYPE_RPM) < 0)
        fail("libsolv lacks the tpkg version comparison profile");
    u->installed = repo_create(u->pool, "installed");
    u->available = repo_create(u->pool, "repository");
    pool_set_installed(u->pool, u->installed);
    queue_init(&u->jobs);
}

static char* copy(const char* text) {
    char* result = strdup(text);
    if (!result)
        fail("allocate solver metadata");
    return result;
}

// An alternative is one candidate name with zero or more bounds. REL_WITH
// intersects provider IDs so the same package must satisfy every bound.
// REL_AND would allow different packages to supply opposite ends of a range.
enum relation_kind { SIMPLE, REQUIREMENT, OFFER, CONFLICT };

static Id unversioned(Pool* pool, const char* name) {
    // RPM comparison normally lets bare Provides satisfy versioned requests.
    // Keep bare virtual offers separate, reachable only by bare requests.
    return pool_str2id(pool, pool_tmpjoin(pool, "@bare/", name, NULL), 1);
}

static Id relation(Pool* pool, const char* text, enum relation_kind kind) {
    Id previous = 0;
    for (;;) {
        char name[129], version[300];
        text += strspn(text, " \t");
        size_t length = strcspn(text, "<=>|, \t");
        if (!length || length >= sizeof(name))
            fail("invalid dependency name length");
        memcpy(name, text, length);
        name[length] = 0;
        if (!valid_name(name))
            fail("invalid dependency name");
        text += length;
        text += strspn(text, " \t");
        Id key = pool_str2id(pool, name, 1);
        Id current = 0;
        if (!*text || *text == '|') {
            current = key;
            if (kind == OFFER)
                current = unversioned(pool, name);
            else if (kind == REQUIREMENT || kind == CONFLICT)
                current = pool_rel2id(pool, key, unversioned(pool, name), REL_OR, 1);
        }
        while (!current || *text == ',') {
            if (current) {
                if (kind != REQUIREMENT && kind != CONFLICT)
                    fail("range not permitted in this relation");
                ++text;
                text += strspn(text, " \t");
            }
            int flags = 0;
            if (*text == '<' || *text == '>')
                flags = *text++ == '<' ? REL_LT : REL_GT;
            if (*text == '=') {
                ++text;
                flags |= REL_EQ;
            }
            if (!flags || (kind == OFFER && flags != REL_EQ))
                fail("invalid dependency operator");
            text += strspn(text, " \t");
            length = strcspn(text, "|, \t");
            const char* digits = text + strspn(text, "0123456789");
            const char* upstream = *digits == ':' ? digits + 1 : text;
            if (digits == text || *upstream < '0' || *upstream > '9' || length >= sizeof(version) ||
                upstream +
                        strspn(
                            upstream,
                            "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz.+_~-") !=
                    text + length)
                fail("invalid dependency version");
            memcpy(version, text, length);
            version[length] = 0;
            text += length;
            text += strspn(text, " \t");
            Id bound = pool_rel2id(pool, key, pool_str2id(pool, version, 1), flags, 1);
            current = current ? pool_rel2id(pool, current, bound, REL_WITH, 1) : bound;
        }
        previous = previous ? pool_rel2id(pool, previous, current, REL_OR, 1) : current;
        if (!*text)
            return previous;
        if (kind != REQUIREMENT || *text++ != '|')
            fail("invalid dependency relation");
    }
}

static Offset metadata_relations(sqlite3* db, Repo* repo, const char* manifest, const char* field,
                                 Offset offset, enum relation_kind kind) {
    sqlite3_stmt* rows = statement(db, "SELECT value,type FROM json_each(?,?)");
    bind_text(rows, 1, manifest);
    bind_text(rows, 2, field);
    while (row(rows)) {
        if (strcmp(column(rows, 1), "text"))
            fail("invalid dependency metadata");
        Id id = relation(repo->pool, column(rows, 0), kind);
        // REL_WITH intersects package IDs. Two different versions of the
        // same capability on a single ID would defeat that intersection.
        if (kind == OFFER && ISRELDEP(id) && offset) {
            for (Id* old = repo->idarraydata + offset; *old; ++old)
                if (ISRELDEP(*old) && *old != id &&
                    GETRELDEP(repo->pool, *old)->name == GETRELDEP(repo->pool, id)->name)
                    fail("ambiguous capability version");
        }
        offset = repo_addid_dep(repo, offset, id, 0);
    }
    finish(rows);
    return offset;
}

static Id package_evr(Pool* pool, sqlite3_stmt* metadata, int first) {
    char evr[310];
    snprintf(evr, sizeof(evr), "%d:%s-%d", sqlite3_column_int(metadata, first + 1),
             column(metadata, first), sqlite3_column_int(metadata, first + 2));
    return pool_str2id(pool, evr, 1);
}

void transaction_prepare_transfers(sqlite3* db) {
    query(db, "CREATE TEMP TABLE file_transfers(recipient TEXT,donor TEXT,"
              " PRIMARY KEY(recipient,donor)) WITHOUT ROWID");
    sqlite3_stmt* rules = statement(
        db,
        "SELECT r.value,"
        " json_extract(p.manifest,'$.package_version'),json_extract(p.manifest,'$.package_epoch'),"
        " json_extract(p.manifest,'$.package_revision'),i.name,p.name"
        " FROM incoming i,json_each(i.manifest,'$.replaces_files') r"
        " JOIN packages p ON p.name=substr(r.value,1,instr(r.value,'<')-1)"
        " JOIN outgoing x ON x.name=p.name");
    sqlite3_stmt* allow = statement(db, "INSERT OR IGNORE INTO file_transfers VALUES(?,?)");
    Pool* pool = pool_create();
    if (pool_setdisttype(pool, DISTTYPE_RPM) < 0)
        fail("libsolv lacks the tpkg version comparison profile");
    while (row(rules)) {
        Solvable old = {.name = pool_str2id(pool, column(rules, 5), 1),
                        .evr = package_evr(pool, rules, 1)};
        if (!pool_match_nevr(pool, &old, relation(pool, column(rules, 0), SIMPLE)))
            continue;
        bind_text(allow, 1, column(rules, 4));
        bind_text(allow, 2, column(rules, 5));
        row(allow);
        sqlite3_reset(allow);
    }
    finish(allow);
    finish(rules);
    pool_free(pool);
}

static Id add_candidate(sqlite3* db, struct universe* u, const char* manifest, int installed,
                        int manual, int held, const char* digest, sqlite3_int64 size,
                        const char* supplement) {
    check_manifest(db, manifest);
    sqlite3_stmt* metadata =
        statement(db, "SELECT json_extract(?1,'$.name'),"
                      "json_extract(?1,'$.package_version'),json_extract(?1,'$.package_epoch'),"
                      "json_extract(?1,'$.package_revision')");
    bind_text(metadata, 1, manifest);
    row(metadata);
    Repo* repo = installed ? u->installed : u->available;
    Id id = repo_add_solvable(repo);
    Solvable* item = pool_id2solvable(u->pool, id);
    item->name = pool_str2id(u->pool, column(metadata, 0), 1);
    item->evr = package_evr(u->pool, metadata, 1);
    item->arch = ARCH_NOARCH; // Every archive already passed the native target check.
    finish(metadata);
    item->provides =
        repo_addid_dep(repo, 0, pool_rel2id(u->pool, item->name, item->evr, REL_EQ, 1), 0);
    item->provides = metadata_relations(db, repo, manifest, "$.provides", item->provides, OFFER);
    item->requires =
        metadata_relations(db, repo, manifest, "$.runtime_dependencies", 0, REQUIREMENT);
    item->conflicts = metadata_relations(db, repo, manifest, "$.conflicts", 0, CONFLICT);
    item->conflicts = metadata_relations(db, repo, manifest, "$.breaks", item->conflicts, CONFLICT);
    item->obsoletes = metadata_relations(db, repo, manifest, "$.replaces", 0, SIMPLE);
    solver_interfaces(db, repo, item, manifest, supplement);
    if ((size_t)id >= u->capacity) {
        size_t next = u->capacity ? u->capacity * 2 : 64;
        struct candidate* entries = realloc(u->entries, next * sizeof(*entries));
        if (!entries)
            fail("allocate solver candidates");
        memset(entries + u->capacity, 0, (next - u->capacity) * sizeof(*entries));
        u->entries = entries;
        u->capacity = next;
    }
    u->entries[id] = (struct candidate){copy(manifest),
                                        digest ? copy(digest) : NULL,
                                        supplement ? copy(supplement) : NULL,
                                        size,
                                        NULL,
                                        manual,
                                        held,
                                        installed};
    return id;
}

static void installed_candidates(sqlite3* db, struct universe* u, int projected) {
    sqlite3_stmt* list = statement(
        db,
        projected
            ? "SELECT manifest,manual,held FROM packages WHERE name NOT IN (SELECT name FROM outgoing)"
              " UNION ALL SELECT manifest,manual,0 FROM incoming"
            : "SELECT manifest,manual,held FROM packages");
    while (row(list)) {
        int manual = sqlite3_column_int(list, 1), held = sqlite3_column_int(list, 2);
        Id id = add_candidate(db, u, column(list, 0), 1, manual, held, NULL, 0, NULL);
        if (held || projected)
            queue_push2(&u->jobs, SOLVER_LOCK | SOLVER_SOLVABLE, id);
        if (manual || held)
            queue_push2(&u->jobs, SOLVER_USERINSTALLED | SOLVER_SOLVABLE, id);
    }
    finish(list);
}

static Solver* solve(struct universe* u) {
    pool_createwhatprovides(u->pool);
    Solver* solver = solver_create(u->pool);
    if (solver_solve(solver, &u->jobs))
        fail(solver_problem2str(solver, 1));
    return solver;
}

static void universe_free(struct universe* u, Solver* solver) {
    solver_free(solver);
    queue_free(&u->jobs);
    for (size_t i = 0; i < u->capacity; ++i) {
        free(u->entries[i].manifest);
        free(u->entries[i].digest);
        free(u->entries[i].supplement);
    }
    free(u->entries);
    pool_free(u->pool);
}

void transaction_dependencies(struct transaction* tx) {
    struct universe u;
    universe_init(&u);
    installed_candidates(tx->db, &u, 1);
    queue_push2(&u.jobs, SOLVER_VERIFY | SOLVER_SOLVABLE_ALL, 0);
    Solver* solver = solve(&u);
    universe_free(&u, solver);
}

static int obsoletes(Pool* pool, Solvable* replacement, Solvable* old) {
    if (!replacement->obsoletes)
        return 0;
    for (const Id* rule = replacement->repo->idarraydata + replacement->obsoletes; *rule; ++rule)
        if (pool_match_nevr(pool, old, *rule))
            return 1;
    return 0;
}

static int select_replacement(struct universe* u, Solver* solver, Id old_id) {
    Solvable* old = pool_id2solvable(u->pool, old_id);
    Id renamed = 0;
    for (Id id = u->available->start; id < u->available->end; ++id) {
        Solvable* item = pool_id2solvable(u->pool, id);
        if (item->repo != u->available || solver_get_decisionlevel(solver, id) <= 0)
            continue;
        if (item->name == old->name)
            return 1;
        if (!renamed && obsoletes(u->pool, item, old))
            renamed = id;
    }
    if (renamed) {
        u->entries[renamed].manual |= u->entries[old_id].manual;
        return 0;
    }
    fail("package plan would remove an installed package without a replacement");
    return 0;
}

static sqlite3_int64 database_generation(sqlite3* db) {
    sqlite3_stmt* revision = statement(db, "PRAGMA data_version");
    row(revision);
    sqlite3_int64 value = sqlite3_column_int64(revision, 0);
    finish(revision);
    return value;
}

static void mark_requests(struct universe* u, Solver* solver, int count, char** names) {
    for (int i = 0; i < count; ++i) {
        Id dependency = relation(u->pool, names[i], REQUIREMENT);
        for (Id* provider = pool_whatprovides_ptr(u->pool, dependency); *provider; ++provider) {
            if (solver_get_decisionlevel(solver, *provider) > 0) {
                u->entries[*provider].manual = 1;
                break;
            }
        }
    }
}

void install_repository(struct transaction* tx, const char* source, const char* key, int upgrading,
                        int dry_run, int count, char** names) {
    // Network and verification work has no mutable filesystem state.
    sqlite3_int64 generation = 0;
    if (!dry_run) {
        generation = database_generation(tx->db);
        transaction_lock(tx, 0);
    }
    unsigned char publisher[32];
    char* catalog = catalog_read(source, key, publisher);
    sqlite3_stmt* format =
        statement(tx->db, "SELECT json_valid(?1) AND"
                          " json_extract(?1,'$.version')=1 AND json_type(?1,'$.packages')='array'");
    bind_text(format, 1, catalog);
    if (!row(format) || !sqlite3_column_int(format, 0))
        fail("unsupported repository catalog");
    finish(format);
    struct universe u;
    universe_init(&u);
    installed_candidates(tx->db, &u, 0);
    sqlite3_stmt* packages =
        statement(tx->db, "SELECT json_extract(value,'$.manifest'),"
                          "json_extract(value,'$.sha256'),json_extract(value,'$.size'),"
                          "json_extract(value,'$.interfaces'),json_type(value,'$.interfaces')"
                          " FROM json_each(?,'$.packages')");
    bind_text(packages, 1, catalog);
    while (row(packages)) {
        if (sqlite3_column_type(packages, 2) != SQLITE_INTEGER)
            fail("invalid archive length in catalog");
        const char* supplement = NULL;
        if (sqlite3_column_type(packages, 4) != SQLITE_NULL) {
            if (strcmp(column(packages, 4), "object"))
                fail("invalid catalog interface");
            supplement = column(packages, 3);
        }
        add_candidate(tx->db, &u, column(packages, 0), 0, 0, 0, column(packages, 1),
                      sqlite3_column_int64(packages, 2), supplement);
    }
    finish(packages);
    free(catalog);
    if (upgrading)
        queue_push2(&u.jobs, SOLVER_UPDATE | SOLVER_SOLVABLE_ALL, 0);
    for (int i = 0; i < count; ++i)
        queue_push2(&u.jobs, SOLVER_INSTALL | SOLVER_SOLVABLE_PROVIDES,
                    relation(u.pool, names[i], REQUIREMENT));
    Solver* solver = solve(&u);

    mark_requests(&u, solver, count, names);
    Queue removed;
    queue_init(&removed);
    for (Id id = 2; id < u.pool->nsolvables; ++id) {
        if (u.entries[id].installed && solver_get_decisionlevel(solver, id) <= 0 &&
            !select_replacement(&u, solver, id))
            queue_push(&removed, id);
    }
    unsigned downloads = 0;
    for (Id id = 2; id < u.pool->nsolvables; ++id) {
        struct candidate* entry = u.entries + id;
        if (entry->installed || solver_get_decisionlevel(solver, id) <= 0)
            continue;
        Solvable* item = pool_id2solvable(u.pool, id);
        printf("Add %s %s\n", pool_id2str(u.pool, item->name), pool_id2str(u.pool, item->evr));
        if (!dry_run) {
            if (++downloads > 128)
                fail("repository transaction exceeds the 128-archive limit");
            entry->download = catalog_archive(source, entry->digest, (uint64_t)entry->size);
        }
    }

    if (!dry_run) {
        transaction_lock(tx, 1);
        if (generation != database_generation(tx->db))
            fail("installed package state changed during download, run the command again");
        transaction_recover(tx);
        transaction_begin(tx);
        for (Id id = 2; id < u.pool->nsolvables; ++id) {
            struct candidate* entry = u.entries + id;
            if (entry->download) {
                transaction_add(tx, fileno(entry->download), entry->manual, 1, entry->manifest,
                                entry->supplement);
                sqlite3_stmt* origin =
                    statement(tx->db, "INSERT INTO incoming_origin VALUES(?,?,?)");
                bind_text(origin, 1, pool_id2str(u.pool, pool_id2solvable(u.pool, id)->name));
                if (sqlite3_bind_blob(origin, 2, publisher, sizeof(publisher), SQLITE_TRANSIENT) !=
                    SQLITE_OK)
                    fail("cannot record repository signer");
                bind_text(origin, 3, entry->digest);
                row(origin);
                finish(origin);
                fclose(entry->download);
            } else if (entry->installed && entry->manual &&
                       solver_get_decisionlevel(solver, id) > 0) {
                sqlite3_stmt* mark = statement(tx->db, "UPDATE packages SET manual=1 WHERE name=?");
                bind_text(mark, 1, pool_id2str(u.pool, pool_id2solvable(u.pool, id)->name));
                row(mark);
                finish(mark);
            }
        }
    }
    // An upgrade already scheduled its old version. Additional removals can
    // only come from an explicit obsoletes relation accepted by the solver.
    for (int i = 0; i < removed.count; ++i) {
        Solvable* item = pool_id2solvable(u.pool, removed.elements[i]);
        const char* name = pool_id2str(u.pool, item->name);
        printf("Remove %s\n", name);
        if (!dry_run)
            transaction_remove(tx, name, 0);
    }
    queue_free(&removed);
    if (!dry_run)
        transaction_commit(tx);
    universe_free(&u, solver);
}

void autoremove(struct transaction* tx, int dry_run) {
    struct universe u;
    universe_init(&u);
    installed_candidates(tx->db, &u, 0);
    Solver* solver = solve(&u);
    Queue unused;
    queue_init(&unused);
    solver_get_unneeded(solver, &unused, 0);
    if (!dry_run)
        transaction_begin(tx);
    for (int i = 0; i < unused.count; ++i) {
        Id id = unused.elements[i];
        if (u.entries[id].manual || u.entries[id].held)
            continue;
        const char* name = pool_id2str(u.pool, pool_id2solvable(u.pool, id)->name);
        printf("Remove %s\n", name);
        if (!dry_run)
            transaction_remove(tx, name, 0);
    }
    if (!dry_run)
        transaction_commit(tx);
    queue_free(&unused);
    universe_free(&u, solver);
}

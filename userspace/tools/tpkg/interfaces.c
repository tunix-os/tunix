// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "interfaces.h"
#include "transaction.h"

#include <string.h>

// JSON tuples are unambiguous even for C++ symbols and version suffixes.
// Their opening '[' is outside the user-facing package/capability grammar.
// Intern exact matches directly. The producer has already grouped unique
// names, so do not linearly search thousands of prior exports per symbol.
static Offset library_relations(sqlite3* db, Repo* repo, Offset offset, const char* contract,
                                const char* field, const char* links) {
    sqlite3_stmt* rows = statement(
        db, "SELECT json_array('soname',key),type='object' AND length(key)>0 AND instr(key,'/')=0"
            " AND key NOT IN ('.','..')"
            " FROM json_each(?1,?2)"
            " UNION ALL SELECT json_array('symbol',lib.key,s.key,s.value),"
            " s.type='text' AND length(s.key)>0 AND length(s.value)>0"
            " FROM json_each(?1,?2) lib, json_each(lib.value) s"
            // A transitive import needs its loader edge as well as the symbol.
            " UNION ALL SELECT json_array('needed',lib.key,d.value),"
            " lib.type='array' AND d.type='text' AND length(d.value)>0 AND instr(d.value,'/')=0"
            " FROM json_each(?1,?3) lib, json_each(lib.value) d");
    bind_text(rows, 1, contract);
    bind_text(rows, 2, field);
    bind_text(rows, 3, links);
    while (row(rows)) {
        if (!sqlite3_column_int(rows, 1))
            fail("invalid shared library interface");
        offset = repo_addid(repo, offset, pool_str2id(repo->pool, column(rows, 0), 1));
    }
    finish(rows);
    return offset;
}

// No native library, conventional virtual package or another worker's
// runtime can satisfy these identities. Bind a version to its SONAME so
// e.g. a GLIBCXX version on the wrong library cannot satisfy a requirement.
static void linux_relations(sqlite3* db, Repo* repo, Solvable* item, const char* images) {
    sqlite3_stmt* edges = statement(
        db, "WITH edges(op,lib,ver) AS ("
            " SELECT json_extract(e.value,'$[0]'),json_extract(e.value,'$[1]'),"
            " json_extract(e.value,'$[2]') FROM json_each(?1) i,json_each(i.value,'$.links') e"
            " UNION ALL SELECT 'need','ld-linux-x86-64.so.2','' FROM json_each(?1)"
            " WHERE json_extract(value,'$.interpreter')!='')"
            " SELECT DISTINCT op,json_array('linux-x86_64',lib,ver) FROM edges"
            " UNION SELECT 'unique',json_array('linux-x86_64',lib,'') FROM edges"
            " WHERE op='provide' AND ver='' ORDER BY 1");
    bind_text(edges, 1, images);
    while (row(edges)) {
        const char* op = column(edges, 0);
        Id id = pool_str2id(repo->pool, column(edges, 1), 1);
        if (!strcmp(op, "provide"))
            item->provides = repo_addid(repo, item->provides, id);
        else if (!strcmp(op, "unique"))
            item->conflicts = repo_addid(repo, item->conflicts, id);
        else if (!strcmp(op, "need"))
            item->requires = repo_addid(repo, item->requires, id);
        else
            fail("unknown Linux dependency");
    }
    finish(edges);
}

void solver_interfaces(sqlite3* db, Repo* repo, Solvable* item, const char* manifest,
                       const char* supplement) {
    sqlite3_stmt* source =
        statement(db, "SELECT json_type(?1,'$.interfaces'),json_extract(?1,'$.interfaces'),"
                      "json_extract(?1,'$.linux_abi.images')");
    bind_text(source, 1, manifest);
    row(source);
    if (sqlite3_column_type(source, 2) != SQLITE_NULL) {
        if (supplement)
            fail("Linux package cannot provide native interfaces");
        linux_relations(db, repo, item, column(source, 2));
        finish(source);
        return;
    }
    const char* contract = supplement;
    if (sqlite3_column_type(source, 0) != SQLITE_NULL) {
        if (supplement || strcmp(column(source, 0), "object"))
            fail("invalid or duplicate package interface");
        contract = column(source, 1);
    }

    // Legacy, unindexed packages can satisfy revision zero. They cannot
    // claim any library or symbol without a verified archive or catalog rule.
    sqlite3_stmt* revision = statement(
        db,
        "SELECT json_array('abi',?1,coalesce(json_extract(?2,'$.revision'),0)),"
        " ?2 IS NULL OR (json_type(?2,'$.version')='integer' AND json_extract(?2,'$.version')=1"
        " AND json_type(?2,'$.revision')='integer' AND typeof(json_extract(?2,'$.revision'))='integer'"
        " AND json_extract(?2,'$.revision')>=0"
        " AND json_type(?2,'$.dependencies')='object' AND json_type(?2,'$.provides')='object'"
        " AND json_type(?2,'$.requires')='object' AND json_type(?2,'$.links')='object'"
        " AND coalesce(json_type(?2,'$.via'),'object')='object')");
    bind_text(revision, 1, pool_id2str(repo->pool, item->name));
    if (contract)
        bind_text(revision, 2, contract);
    if (!row(revision) || !sqlite3_column_int(revision, 1))
        fail("unsupported package interface");
    item->provides =
        repo_addid(repo, item->provides, pool_str2id(repo->pool, column(revision, 0), 1));
    finish(revision);
    if (contract) {
        item->provides =
            library_relations(db, repo, item->provides, contract, "$.provides", "$.links");
        // Only one actual file may satisfy a loader name. In particular,
        // /lib and /usr/lib can collide without a package path collision.
        // libsolv's RPM policy excludes the declaring item from this rule.
        sqlite3_stmt* unique =
            statement(db, "SELECT json_array('soname',key) FROM json_each(?,'$.provides')");
        bind_text(unique, 1, contract);
        while (row(unique))
            item->conflicts =
                repo_addid(repo, item->conflicts, pool_str2id(repo->pool, column(unique, 0), 1));
        finish(unique);
        sqlite3_stmt* deps = statement(
            db,
            "SELECT key,json_array('abi',key,value),type='integer' AND typeof(value)='integer' AND value>=0"
            " FROM json_each(?,'$.dependencies')");
        bind_text(deps, 1, contract);
        while (row(deps)) {
            if (!valid_name(column(deps, 0)) || !sqlite3_column_int(deps, 2))
                fail("invalid dependency ABI revision");
            item->requires =
                repo_addid(repo, item->requires, pool_str2id(repo->pool, column(deps, 1), 1));
        }
        finish(deps);
        item->requires =
            library_relations(db, repo, item->requires, contract, "$.requires", "$.via");
    }
    finish(source);
}

#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
# Exercise both catalog-like indexed reads and transactional updates.
sqlite3 -batch -bail catalog.db <<'SQL'
PRAGMA journal_mode=WAL;
BEGIN;
CREATE TABLE packages (id INTEGER PRIMARY KEY, name TEXT UNIQUE, revision INTEGER);
WITH RECURSIVE nums(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM nums WHERE x<15000)
INSERT INTO packages SELECT x, printf('package-%06d', x), x%12 FROM nums;
CREATE TABLE files (id INTEGER, path TEXT PRIMARY KEY);
INSERT INTO files SELECT id, '/usr/bin/' || name FROM packages;
CREATE INDEX owner ON files(id);
COMMIT;
ANALYZE;
SELECT count(*), sum(revision) FROM packages JOIN files USING(id) WHERE path LIKE '/usr/bin/package%';
SELECT revision, count(*) FROM packages GROUP BY revision ORDER BY count(*);
SELECT path FROM files JOIN packages USING(id) WHERE name='package-008076';
BEGIN;
UPDATE packages SET revision=revision+1 WHERE id % 4 = 0;
DELETE FROM files WHERE id IN (SELECT id FROM packages WHERE revision>10);
COMMIT;
PRAGMA wal_checkpoint(TRUNCATE);
PRAGMA integrity_check;
SQL
test "$(sqlite3 catalog.db 'SELECT count(*) FROM packages')" = 15000
/usr/bin/training-client

-- SPDX-License-Identifier: GPL-2.0-or-later
-- Copyright (c) 2026 Tunix contributors

CREATE TABLE IF NOT EXISTS packages(name TEXT PRIMARY KEY,manifest TEXT NOT NULL, manual INTEGER NOT NULL,held INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS owned(path TEXT PRIMARY KEY,name TEXT NOT NULL, kind TEXT NOT NULL,hash TEXT NOT NULL,target TEXT NOT NULL, mode INTEGER NOT NULL,config INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS owner_name ON owned(name);
CREATE TABLE IF NOT EXISTS incoming(name TEXT PRIMARY KEY,manifest TEXT,manual INTEGER);
CREATE TABLE IF NOT EXISTS outgoing(name TEXT PRIMARY KEY,purge INTEGER);
CREATE TABLE IF NOT EXISTS planned(path TEXT,name TEXT,kind TEXT,hash TEXT,target TEXT, slot TEXT,mode INTEGER,config INTEGER,PRIMARY KEY(name,path));
CREATE TABLE IF NOT EXISTS actions(path TEXT PRIMARY KEY,name TEXT,kind TEXT,hash TEXT, target TEXT,slot TEXT,mode INTEGER,config INTEGER);
CREATE TABLE IF NOT EXISTS pending(singleton INTEGER PRIMARY KEY CHECK(singleton=1));
CREATE TABLE IF NOT EXISTS package_origin(name TEXT PRIMARY KEY,publisher BLOB NOT NULL CHECK(length(publisher)=32),archive TEXT NOT NULL CHECK(length(archive)=64));
CREATE TABLE IF NOT EXISTS incoming_origin(name TEXT PRIMARY KEY,publisher BLOB NOT NULL CHECK(length(publisher)=32),archive TEXT NOT NULL CHECK(length(archive)=64));
CREATE TABLE IF NOT EXISTS cap_profile(name TEXT PRIMARY KEY,entry TEXT NOT NULL,active INTEGER,candidate INTEGER);
CREATE TABLE IF NOT EXISTS cap_generation(id INTEGER PRIMARY KEY AUTOINCREMENT,profile TEXT NOT NULL,entry TEXT NOT NULL,launcher_uid INTEGER NOT NULL,run_uid INTEGER NOT NULL,run_gid INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS cap_generation_profile ON cap_generation(profile,id);
CREATE TABLE IF NOT EXISTS cap_member(generation INTEGER NOT NULL,path TEXT NOT NULL,digest TEXT NOT NULL CHECK(length(digest)=64),package TEXT,publisher BLOB,PRIMARY KEY(generation,path));
CREATE INDEX IF NOT EXISTS cap_member_dependency ON cap_member(path,generation);
CREATE TABLE IF NOT EXISTS cap_bind(generation INTEGER NOT NULL,family INTEGER NOT NULL CHECK(family IN (4,6)),port INTEGER NOT NULL CHECK(port BETWEEN 1 AND 1023),PRIMARY KEY(generation,family,port));
CREATE TABLE IF NOT EXISTS cap_refresh(name TEXT PRIMARY KEY,prior INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS cap_publish_pending(name TEXT PRIMARY KEY);
CREATE TABLE IF NOT EXISTS cap_local_key(generation INTEGER NOT NULL,path TEXT NOT NULL,publisher BLOB NOT NULL CHECK(length(publisher)=32),PRIMARY KEY(generation,path));
CREATE TABLE IF NOT EXISTS cap_declaration(generation INTEGER PRIMARY KEY,package TEXT NOT NULL,spec TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS cap_argument(generation INTEGER NOT NULL,position INTEGER NOT NULL,value TEXT NOT NULL,PRIMARY KEY(generation,position));
CREATE TABLE IF NOT EXISTS cap_service(generation INTEGER NOT NULL,operation TEXT NOT NULL CHECK(operation IN ('compat-view','remote-auth')),PRIMARY KEY(generation,operation));
CREATE TABLE IF NOT EXISTS cap_review(profile TEXT PRIMARY KEY,prior INTEGER NOT NULL,reason TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS cap_session_grant(generation INTEGER NOT NULL,operation TEXT NOT NULL CHECK(operation IN ('session-listener','session-monitor')),PRIMARY KEY(generation,operation));
CREATE TABLE IF NOT EXISTS cap_jit_grant(generation INTEGER PRIMARY KEY);

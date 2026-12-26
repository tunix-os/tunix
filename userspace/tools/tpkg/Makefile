# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

PREFIX ?= /usr

.PHONY: all install
all: tpkg capctl profile-run

SOURCES = main.c database.c transaction.c profiles.c package.c support.c planner.c interfaces.c catalog.c register.c

elf.o linux.o: %.o: %.cpp transaction.h database.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 -g -fno-exceptions -fno-rtti -c -o $@ $<

schema.h: schema.sql
	printf '%s\n' 'static const char tpkg_schema[] =' > $@.tmp
	sed 's/.*/"& "/' $< >> $@.tmp
	printf '%s\n' ';' >> $@.tmp
	mv $@.tmp $@

tpkg: schema.h elf.o linux.o $(SOURCES) database.h transaction.h planner.h interfaces.h catalog.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 -g -Wall -Wextra -Werror $(LDFLAGS) \
	  -o $@ $(SOURCES) elf.o linux.o -lsqlite3 -larchive -lzstd -lcrypto -lsolv -lz -lcurl -pthread

capctl: elf.o schema.h capctl.c profiles.c database.c support.c transaction.c database.h transaction.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 -g -Wall -Wextra -Werror -ffunction-sections $(LDFLAGS) -Wl,--gc-sections -o $@ capctl.c profiles.c database.c support.c transaction.c elf.o -lsqlite3 -lcrypto -pthread

profile-run: profile-run.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 -g -Wall -Wextra -Werror $(LDFLAGS) -o $@ $<

install: all
	install -Dm755 tpkg $(DESTDIR)$(PREFIX)/bin/tpkg
	install -Dm755 capctl $(DESTDIR)$(PREFIX)/bin/capctl
	install -Dm755 profile-run $(DESTDIR)$(PREFIX)/bin/profile-run
	install -dm755 $(DESTDIR)/var/lib/tpkg

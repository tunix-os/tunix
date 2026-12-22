# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

PREFIX ?= /usr
all: tpkg-smoke tpkg-interrupt cap-bind libcap-fixture.so
tpkg-smoke: main.c record-locks.c wal.c fixture.h
	$(CC) $(CFLAGS) -O2 -g -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(filter %.c,$^) \
	  -lsqlite3 -larchive -lzstd -lcrypto -lsolv -lz -pthread
tpkg-interrupt: interrupt.c
	$(CC) $(CFLAGS) -O2 -Wall -Wextra -Werror -static-pie $(LDFLAGS) -o $@ $<
cap-bind: cap-bind.c
	$(CC) $(CFLAGS) -O2 -Wall -Wextra -Werror $(LDFLAGS) -o $@ $<

libcap-fixture.so: cap-module.c
	$(CC) $(CFLAGS) -O2 -fPIC -shared -nostdlib $(LDFLAGS) -Wl,-soname,libcap-fixture.so -o $@ $<

install: all
	install -Dm755 $(TUNIX_SYSROOT)/usr/bin/runsv $(DESTDIR)$(PREFIX)/libexec/tpkg-test/runsv
	install -Dm755 $(TUNIX_SYSROOT)/usr/bin/sv $(DESTDIR)$(PREFIX)/libexec/tpkg-test/sv
	install -Dm755 libcap-fixture.so $(DESTDIR)$(PREFIX)/lib/libcap-fixture.so
	install -Dm755 cap-bind $(DESTDIR)$(PREFIX)/bin/cap-bind
	install -Dm755 tpkg-interrupt $(DESTDIR)$(PREFIX)/bin/tpkg-interrupt
	install -Dm755 tpkg-smoke $(DESTDIR)$(PREFIX)/bin/tpkg-smoke

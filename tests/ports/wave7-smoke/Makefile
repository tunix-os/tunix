# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

PREFIX ?= /usr
all: wave7-smoke

# Keep the fixture's strict warning policy local. The link may also compile
# GCC IR from the upstream libuuid archive under its own warning policy.
main.o: main.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 -g -Wall -Wextra -Werror -c -o $@ $<

wave7-smoke: main.o
	$(CC) $(CFLAGS) -O2 -g $(LDFLAGS) -o $@ $< -luuid

install: all
	install -Dm755 wave7-smoke $(DESTDIR)$(PREFIX)/bin/wave7-smoke

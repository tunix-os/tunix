# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

all: coreutils-smoke
coreutils-smoke: main.c commands.h
	$(CC) $(CFLAGS) -o $@ main.c -pthread
install: all
	install -d $(DESTDIR)/usr/bin
	install -m755 coreutils-smoke $(DESTDIR)/usr/bin/

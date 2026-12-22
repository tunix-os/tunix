# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

all: wave3-smoke wave3-bench wave3-static
wave3-smoke: main.c
	$(CC) $(CFLAGS) -o $@ $< -lz -lbz2 -llzma -pthread
wave3-bench: bench.c
	$(CC) $(CFLAGS) -o $@ $< -lz -lbz2 -llzma -pthread
wave3-static: static.c
	$(CC) $(CFLAGS) -o $@ $< -Wl,-Bstatic -lz -lbz2 -llzma -Wl,-Bdynamic -pthread
install: all
	install -d $(DESTDIR)/usr/bin
	install -m755 wave3-smoke wave3-bench wave3-static $(DESTDIR)/usr/bin/

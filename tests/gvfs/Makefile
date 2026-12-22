# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

all: gvfs-probe gvfs-events gvfs-bench

CPPFLAGS += $(shell $(PKG_CONFIG) --cflags gio-unix-2.0)
LDLIBS += $(shell $(PKG_CONFIG) --libs gio-unix-2.0) -pthread -larchive

gvfs-bench: bench.c
gvfs-probe: probe.c archives.c
gvfs-probe gvfs-bench:
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu17 -Wall -Wextra -Werror $(LDFLAGS) -o $@ $^ $(LDLIBS)

gvfs-events: events.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu17 -Wall -Wextra -Werror $(LDFLAGS) -o $@ $< -pthread

install: all
	install -Dm755 gvfs-bench "$(DESTDIR)/usr/bin/gvfs-bench"
	install -Dm755 gvfs-events "$(DESTDIR)/usr/bin/gvfs-events"
	install -Dm755 gvfs-probe "$(DESTDIR)/usr/bin/gvfs-probe"
	install -Dm755 run.sh "$(DESTDIR)/usr/bin/gvfs-tests"

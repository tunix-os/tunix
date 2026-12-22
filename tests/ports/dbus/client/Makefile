# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

CPPFLAGS += $(shell $(PKG_CONFIG) --cflags dbus-1)
LDLIBS += $(shell $(PKG_CONFIG) --libs dbus-1)
all: dbus-probe dbus-bench
dbus-probe: probe.c
dbus-bench: bench.c
dbus-probe dbus-bench:
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $< $(LDLIBS)

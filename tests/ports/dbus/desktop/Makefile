# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

CPPFLAGS += $(shell $(PKG_CONFIG) --cflags gio-unix-2.0)
LDLIBS += $(shell $(PKG_CONFIG) --libs gio-2.0)
all: dbus-desktop-probe dbus-media-probe
dbus-media-probe: media.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $< $(LDLIBS) -ludev
dbus-desktop-probe: desktop.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Wno-unused-parameter -Werror $(LDFLAGS) -o $@ $< $(LDLIBS)

# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

PACKAGES = egl glesv2 xcb xcb-present xcb-dri3 xcb-sync xshmfence
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(PACKAGES) glx wayland-client)
CFLAGS += -Wall -Wextra -Werror
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES))

all: x11-present x11-gl x11-roundtrip wayland-roundtrip
x11-present: present.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

x11-gl: gl.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(shell $(PKG_CONFIG) --libs glx egl)

x11-roundtrip: latency.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(shell $(PKG_CONFIG) --libs xcb)

wayland-roundtrip: roundtrip.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(shell $(PKG_CONFIG) --libs wayland-client)

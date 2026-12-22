# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

CPPFLAGS += -DWLR_USE_UNSTABLE
CFLAGS += $(shell $(PKG_CONFIG) --cflags wlroots-0.20 wayland-server wayland-client libdrm pixman-1)
LDLIBS += $(shell $(PKG_CONFIG) --libs wlroots-0.20 wayland-server wayland-client pixman-1)

wlroots-smoke: wlroots-smoke.c nested.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -Wall -Wextra -Werror -o $@ $< $(LDLIBS)

# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

XDG := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
WARN = -Wall -Wextra -Werror

all: platform-probe platform-draw.so platform-tvvt.so
platform-probe: app.c presentation.h
	$(CC) $(CFLAGS) $(WARN) -fPIC -pthread -pie app.c $(LDFLAGS) -o $@

platform-draw.so: module.c presentation.h
	$(CC) $(CFLAGS) $(WARN) -fPIC -shared -Wl,-soname,$@ module.c $(LDFLAGS) -o $@

platform-tvvt.so: desktop.c presentation.h xdg-shell-client.h xdg-shell-protocol.c
	$(CC) $(CFLAGS) $(WARN) -fPIC -shared -Wl,-soname,$@ desktop.c xdg-shell-protocol.c \
	  $(LDFLAGS) -lwayland-client -o $@

xdg-shell-client.h: $(XDG)
	wayland-scanner client-header $< $@

xdg-shell-protocol.c: $(XDG)
	wayland-scanner private-code $< $@

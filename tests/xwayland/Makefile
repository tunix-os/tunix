# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

PACKAGES = wayland-client xrandr x11 xau xext xcb xcb-shm xkbcommon-x11
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES))
xwayland-smoke: probe.c outputs.c shell.h shell.c programs.c windows.c shm.c bridge.c xdg.c xdg.h primary.c primary.h checks.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

PROTOCOLS := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
XDG := $(PROTOCOLS)/stable/xdg-shell/xdg-shell.xml
xdg.h: $(XDG)
	wayland-scanner client-header $< $@
xdg.c: $(XDG)
	wayland-scanner private-code $< $@
PRIMARY := $(PROTOCOLS)/unstable/primary-selection/primary-selection-unstable-v1.xml
primary.h: $(PRIMARY)
	wayland-scanner client-header $< $@
primary.c: $(PRIMARY)
	wayland-scanner private-code $< $@
SHELL_XML := $(shell $(PKG_CONFIG) --variable=pcfiledir wayland-server)/../../share/tunix-wayland/tvvt-shell-v1.xml
shell.h: $(SHELL_XML)
	wayland-scanner client-header $< $@
shell.c: $(SHELL_XML)
	wayland-scanner private-code $< $@

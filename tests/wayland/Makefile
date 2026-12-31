# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

wayland-smoke: wire.c
	$(CC) $(CFLAGS) $(LDFLAGS) -Wall -Wextra -Werror -o $@ wire.c -lwayland-client -lwayland-server

XDG = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
MICROUI = $(shell $(PKG_CONFIG) --variable=pc_sysrootdir wayland-client)/usr/share/microui

wayland-scene-test: windows.c window.h seat_events.h toolkit.h xdg-shell-client.h xdg-shell-protocol.c microui.o
	$(CC) $(CFLAGS) $(LDFLAGS) -I$(MICROUI) -Wall -Wextra -Werror -o $@ windows.c xdg-shell-protocol.c microui.o -lwayland-client -lxkbcommon -lwayland-egl -lEGL -lGLESv2

microui.o: $(MICROUI)/microui.c
	$(CC) $(CFLAGS) -c -o $@ $<

xdg-shell-client.h: $(XDG)
	wayland-scanner client-header $< $@

xdg-shell-protocol.c: $(XDG)
	wayland-scanner private-code $< $@

SWAP_INPUTS = swaps.c latency_load.h renderer.h window.h seat_events.h xdg-shell-client.h xdg-shell-protocol.c
SWAP_LIBS = -lwayland-client -lxkbcommon -lwayland-egl -lEGL -lGLESv2

wayland-latency: latency.c latency_load.c $(SWAP_INPUTS)
	$(CC) $(CFLAGS) $(LDFLAGS) -Wall -Wextra -o $@ latency.c latency_load.c swaps.c xdg-shell-protocol.c $(SWAP_LIBS)

wayland-swaps: swaps_main.c $(SWAP_INPUTS)
	$(CC) $(CFLAGS) $(LDFLAGS) -Wall -Wextra -Werror -o $@ swaps_main.c swaps.c xdg-shell-protocol.c $(SWAP_LIBS)

wayland-session-test: session.c
	$(CC) $(CFLAGS) $(LDFLAGS) -Wall -Wextra -Werror -o $@ $<

glfw-interop: glfw-interop.c renderer.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(shell $(PKG_CONFIG) --cflags glfw3 glesv2 egl) -o $@ $< $(LDFLAGS) $(shell $(PKG_CONFIG) --libs glfw3 glesv2 egl)

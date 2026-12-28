# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

XDG = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
TUNIX_BUFFER = $(shell $(PKG_CONFIG) --variable=pkgdatadir tunix-wayland-protocols)/tunix-buffer-v1.xml
TUNIX_APPEARANCE = $(shell $(PKG_CONFIG) --variable=pkgdatadir tunix-wayland-protocols)/tunix-appearance-v1.xml
PACKAGES = wayland-server pixman-1 xkbcommon egl glesv2
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES))

.PHONY: all
all: twc tunix-greeter tvvtt

tunix-greeter: greeter.c tvvt_config.h appearance_config.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $< $(shell $(PKG_CONFIG) --libs xkbcommon)

SOURCES = main.c output.c scene.c seat.c gpu.c xdg-shell-protocol.c tunix-buffer-v1-protocol.c
HEADERS = renderer.h latency_trace.h scene.h output.h seat.h gpu.h pointer.h xdg-shell-server.h tunix-buffer-v1-server.h

twc: $(SOURCES) $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(SOURCES) $(LDLIBS)

xdg-shell-server.h: $(XDG)
	wayland-scanner server-header $< $@

xdg-shell-protocol.c: $(XDG)
	wayland-scanner private-code $< $@

tunix-buffer-v1-server.h: $(TUNIX_BUFFER)
	wayland-scanner server-header $< $@

tunix-buffer-v1-protocol.c: $(TUNIX_BUFFER)
	wayland-scanner private-code $< $@

twc-trace: $(SOURCES) $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DTUNIX_FRAME_TRACE -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(SOURCES) $(LDLIBS)

xdg-shell-client.h: $(XDG)
	wayland-scanner client-header $< $@

xdg-shell-protocol.o: xdg-shell-protocol.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

tunix-appearance-v1-client.h: $(TUNIX_APPEARANCE)
	wayland-scanner client-header $< $@

tunix-appearance-v1-protocol.c: $(TUNIX_APPEARANCE)
	wayland-scanner private-code $< $@

tunix-appearance-v1-protocol.o: tunix-appearance-v1-protocol.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

DECORATION = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml

decoration-client.h: $(DECORATION)
	wayland-scanner client-header $< $@

decoration.c: $(DECORATION)
	wayland-scanner private-code $< $@

decoration.o: decoration.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

WAYLAND_PROTOCOLS = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
VIEWPORT = $(WAYLAND_PROTOCOLS)/stable/viewporter/viewporter.xml
SCALE = $(WAYLAND_PROTOCOLS)/staging/fractional-scale/fractional-scale-v1.xml
viewport-client.h: $(VIEWPORT)
	wayland-scanner client-header $< $@
viewport.c: $(VIEWPORT)
	wayland-scanner private-code $< $@
scale-client.h: $(SCALE)
	wayland-scanner client-header $< $@
scale.c: $(SCALE)
	wayland-scanner private-code $< $@
primary-client.h: $(WAYLAND_PROTOCOLS)/unstable/primary-selection/primary-selection-unstable-v1.xml
	wayland-scanner client-header $< $@
primary.c: $(WAYLAND_PROTOCOLS)/unstable/primary-selection/primary-selection-unstable-v1.xml
	wayland-scanner private-code $< $@
viewport.o scale.o primary.o: %.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

tvvtt: tvvt.cpp terminal_keys.hpp tvvt_clipboard.hpp primary-client.h primary.o viewport-client.h scale-client.h viewport.o scale.o decoration-client.h decoration.o appearance_config.h tunix-appearance-v1-client.h tunix-appearance-v1-protocol.o tvvt_font.hpp tvvt_emoji_presentation.inc tvvt_compose.hpp tvvt_latin_composition.inc tvvt_history.hpp tvvt_config.h xdg-shell-client.h xdg-shell-protocol.o \
      shared/services/terminal/cursor.hpp shared/services/terminal/screen.hpp \
      shared/libc/unicode_properties.hpp shared/libc/unicode_ctype_data.inc
	$(CC) $(CPPFLAGS) $(CFLAGS) $(shell $(PKG_CONFIG) --cflags freetype2) -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra \
	    -x c++ $< -x none primary.o viewport.o scale.o decoration.o xdg-shell-protocol.o tunix-appearance-v1-protocol.o $(LDFLAGS) -o $@ -lwayland-client -lxkbcommon -lfreetype

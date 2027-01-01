# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

.DEFAULT_GOAL := tvvt-wc
PACKAGES = xcb xau libpng wlroots-0.20 wayland-server wayland-client pixman-1 xkbcommon freetype2 egl glesv2
CPPFLAGS += -DWLR_USE_UNSTABLE $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES)) -ltunix-device
BUFFER_XML := $(shell $(PKG_CONFIG) --variable=pcfiledir wayland-server)/../../share/tunix-wayland/tunix-buffer-v1.xml

APPEARANCE_XML := $(dir $(BUFFER_XML))tunix-appearance-v1.xml

SOURCES := monitors.c monitor_inventory.c monitor_layout.c monitor_store.c mirror.c desktop.c xwayland.c xwindow.c native.c native_monitor.c native_frame.c frame_stats.c accel.c trace.c output.c workspace.c placement.c tiling.c view.c decorations.c taskbar.c \
           layer.c overview.c effects.c capture.c screenshot.c idle.c input.c pointer.c shortcuts.c prompt.c launcher.c appearance.c session.c shell.c media.c microphone.c
HEADERS := xunits.h monitor_inventory.h monitor_layout.h renderer.h default_bindings.h desktop.h native.h native_internal.h native_topology.h \
           native_pacing.h frame_stats.h accel.h graphics_session.h appearance_config.h
SHELL_XML ?= $(dir $(BUFFER_XML))tvvt-shell-v1.xml
STAGING := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/staging
DISPLAY_XML := $(dir $(BUFFER_XML))tvvt-display-v1.xml
PROTOCOLS := tvvt-display-v1 tunix-appearance-v1 tunix-buffer-v1 tvvt-shell-v1 ext-image-capture-source-v1 ext-foreign-toplevel-list-v1

ext-image-capture-source-v1-protocol.c ext-image-capture-source-v1-server.h: $(STAGING)/ext-image-capture-source/ext-image-capture-source-v1.xml
ext-foreign-toplevel-list-v1-protocol.c ext-foreign-toplevel-list-v1-server.h: $(STAGING)/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml
ext-%-v1-protocol.c:
	wayland-scanner private-code $< $@
ext-%-v1-server.h:
	wayland-scanner server-header $< $@

tvvt-wc: $(SOURCES) $(HEADERS) $(addsuffix -protocol.c,$(PROTOCOLS)) $(addsuffix -server.h,$(PROTOCOLS))
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

tunix-buffer-v1-protocol.c: $(BUFFER_XML)
	wayland-scanner private-code $< $@

tunix-buffer-v1-server.h: $(BUFFER_XML)
	wayland-scanner server-header $< $@

tunix-appearance-v1-protocol.c: $(APPEARANCE_XML)
	wayland-scanner private-code $< $@

tunix-appearance-v1-server.h: $(APPEARANCE_XML)
	wayland-scanner server-header $< $@

tvvt-shell-v1-protocol.c: $(SHELL_XML)
	wayland-scanner private-code $< $@
tvvt-shell-v1-server.h: $(SHELL_XML)
	wayland-scanner server-header $< $@

tvvt-display-v1-protocol.c: $(DISPLAY_XML)
	wayland-scanner private-code $< $@
tvvt-display-v1-server.h: $(DISPLAY_XML)
	wayland-scanner server-header $< $@

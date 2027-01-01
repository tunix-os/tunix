# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

XDG := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
XDG_UNSTABLE := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/unstable
DECORATION := $(XDG_UNSTABLE)/xdg-decoration/xdg-decoration-unstable-v1.xml
OUTPUT := $(XDG_UNSTABLE)/xdg-output/xdg-output-unstable-v1.xml
WLR_PROTOCOLS := $(shell $(PKG_CONFIG) --variable=pcfiledir wlroots-0.20)/../../share/wlroots-0.20
LAYER := $(WLR_PROTOCOLS)/wlr-layer-shell-unstable-v1.xml
TASKS := $(WLR_PROTOCOLS)/wlr-foreign-toplevel-management-unstable-v1.xml
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
LDLIBS += $(shell $(PKG_CONFIG) --libs wayland-client)

tvvt-desktop-probe: probe.c terminal.h scaling.h scale.c scale.h presentation.c presentation.h viewport.c viewport.h pointer.h constraints.c constraints.h relative.c relative.h shortcuts.h inhibit.h inhibit.c virtual.h spaces.h workspace.c workspace.h xdg.c layer.c decoration.c output.c tasks.c shell.c shell.h xdg.h layer.h decoration.h output.h tasks.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

xdg.h: $(XDG)
	wayland-scanner client-header $< $@
xdg.c: $(XDG)
	wayland-scanner private-code $< $@
layer.h: $(LAYER)
	wayland-scanner client-header $< $@
layer.c: $(LAYER)
	wayland-scanner private-code $< $@
decoration.h: $(DECORATION)
	wayland-scanner client-header $< $@
decoration.c: $(DECORATION)
	wayland-scanner private-code $< $@
output.h: $(OUTPUT)
	wayland-scanner client-header $< $@
output.c: $(OUTPUT)
	wayland-scanner private-code $< $@
tasks.h: $(TASKS)
	wayland-scanner client-header $< $@
tasks.c: $(TASKS)
	wayland-scanner private-code $< $@

SHELL_XML := $(shell $(PKG_CONFIG) --variable=pcfiledir wayland-server)/../../share/tunix-wayland/tvvt-shell-v1.xml
DISPLAY_XML := $(dir $(SHELL_XML))tvvt-display-v1.xml
tvvt-desktop-probe: display_contract.h display_control.h display_control.c
display_control.h: $(DISPLAY_XML)
	wayland-scanner client-header $< $@
display_control.c: $(DISPLAY_XML)
	wayland-scanner private-code $< $@

shell.h: $(SHELL_XML)
	wayland-scanner client-header $< $@
shell.c: $(SHELL_XML)
	wayland-scanner private-code $< $@

WORKSPACE := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/staging/ext-workspace/ext-workspace-v1.xml
workspace.h: $(WORKSPACE)
	wayland-scanner client-header $< $@
workspace.c: $(WORKSPACE)
	wayland-scanner private-code $< $@

inhibit.h: $(XDG_UNSTABLE)/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml
	wayland-scanner client-header $< $@
inhibit.c: $(XDG_UNSTABLE)/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml
	wayland-scanner private-code $< $@

constraints.h: $(XDG_UNSTABLE)/pointer-constraints/pointer-constraints-unstable-v1.xml
	wayland-scanner client-header $< $@

constraints.c: $(XDG_UNSTABLE)/pointer-constraints/pointer-constraints-unstable-v1.xml
	wayland-scanner private-code $< $@

relative.h: $(XDG_UNSTABLE)/relative-pointer/relative-pointer-unstable-v1.xml
	wayland-scanner client-header $< $@

relative.c: $(XDG_UNSTABLE)/relative-pointer/relative-pointer-unstable-v1.xml
	wayland-scanner private-code $< $@

scale.h: $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/staging/fractional-scale/fractional-scale-v1.xml
	wayland-scanner client-header $< $@

scale.c: $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/staging/fractional-scale/fractional-scale-v1.xml
	wayland-scanner private-code $< $@

presentation.h: $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/presentation-time/presentation-time.xml
	wayland-scanner client-header $< $@

presentation.c: $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/presentation-time/presentation-time.xml
	wayland-scanner private-code $< $@

viewport.h: $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/viewporter/viewporter.xml
	wayland-scanner client-header $< $@

viewport.c: $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/viewporter/viewporter.xml
	wayland-scanner private-code $< $@

STAGING := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/staging
CAPTURE := ext-image-capture-source-v1 ext-image-copy-capture-v1 ext-foreign-toplevel-list-v1
tvvt-desktop-probe: capture.h $(addsuffix .h,$(CAPTURE)) $(addsuffix .c,$(CAPTURE))
ext-image-capture-source-v1.h ext-image-capture-source-v1.c: $(STAGING)/ext-image-capture-source/ext-image-capture-source-v1.xml
ext-image-copy-capture-v1.h ext-image-copy-capture-v1.c: $(STAGING)/ext-image-copy-capture/ext-image-copy-capture-v1.xml
ext-foreign-toplevel-list-v1.h ext-foreign-toplevel-list-v1.c: $(STAGING)/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml
ext-%-v1.c:
	wayland-scanner private-code $< $@
ext-%-v1.h:
	wayland-scanner client-header $< $@

AUTHORITY := ext-session-lock-v1 ext-idle-notify-v1
tvvt-desktop-probe: authority.h activation.h activation.c idle.h idle.c $(addsuffix .h,$(AUTHORITY)) $(addsuffix .c,$(AUTHORITY))
ext-session-lock-v1.h ext-session-lock-v1.c: $(STAGING)/ext-session-lock/ext-session-lock-v1.xml
ext-idle-notify-v1.h ext-idle-notify-v1.c: $(STAGING)/ext-idle-notify/ext-idle-notify-v1.xml
activation.h: $(STAGING)/xdg-activation/xdg-activation-v1.xml
	wayland-scanner client-header $< $@
activation.c: $(STAGING)/xdg-activation/xdg-activation-v1.xml
	wayland-scanner private-code $< $@
idle.h: $(XDG_UNSTABLE)/idle-inhibit/idle-inhibit-unstable-v1.xml
	wayland-scanner client-header $< $@
idle.c: $(XDG_UNSTABLE)/idle-inhibit/idle-inhibit-unstable-v1.xml
	wayland-scanner private-code $< $@

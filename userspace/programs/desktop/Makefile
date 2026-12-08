PACKAGES = wlroots-0.20 wayland-server wayland-client pixman-1 xkbcommon freetype2 egl glesv2
CPPFLAGS += -DWLR_USE_UNSTABLE $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES))
BUFFER_XML := $(shell $(PKG_CONFIG) --variable=pcfiledir wayland-server)/../../share/tunix-wayland/tunix-buffer-v1.xml

APPEARANCE_XML := $(dir $(BUFFER_XML))tunix-appearance-v1.xml

tunix-desktop: desktop.c tunix-appearance-v1-protocol.c tunix-appearance-v1-server.h appearance_config.h native.c accel.c tunix-buffer-v1-protocol.c tunix-buffer-v1-server.h \
               native.h accel.h graphics_session.h input.h decorations.h taskbar.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

tunix-buffer-v1-protocol.c: $(BUFFER_XML)
	wayland-scanner private-code $< $@

tunix-buffer-v1-server.h: $(BUFFER_XML)
	wayland-scanner server-header $< $@

tunix-appearance-v1-protocol.c: $(APPEARANCE_XML)
	wayland-scanner private-code $< $@

tunix-appearance-v1-server.h: $(APPEARANCE_XML)
	wayland-scanner server-header $< $@

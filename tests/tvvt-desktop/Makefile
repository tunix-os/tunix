XDG := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
LAYER := $(shell $(PKG_CONFIG) --variable=pcfiledir wlroots-0.20)/../../share/wlroots-0.20/wlr-layer-shell-unstable-v1.xml
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
LDLIBS += $(shell $(PKG_CONFIG) --libs wayland-client)

tvvt-desktop-probe: probe.c xdg.c layer.c xdg.h layer.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ probe.c xdg.c layer.c $(LDLIBS)

xdg.h: $(XDG)
	wayland-scanner client-header $< $@
xdg.c: $(XDG)
	wayland-scanner private-code $< $@
layer.h: $(LAYER)
	wayland-scanner client-header $< $@
layer.c: $(LAYER)
	wayland-scanner private-code $< $@

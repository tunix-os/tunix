XDG := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
XDG_UNSTABLE := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/unstable
DECORATION := $(XDG_UNSTABLE)/xdg-decoration/xdg-decoration-unstable-v1.xml
OUTPUT := $(XDG_UNSTABLE)/xdg-output/xdg-output-unstable-v1.xml
WLR_PROTOCOLS := $(shell $(PKG_CONFIG) --variable=pcfiledir wlroots-0.20)/../../share/wlroots-0.20
LAYER := $(WLR_PROTOCOLS)/wlr-layer-shell-unstable-v1.xml
TASKS := $(WLR_PROTOCOLS)/wlr-foreign-toplevel-management-unstable-v1.xml
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
LDLIBS += $(shell $(PKG_CONFIG) --libs wayland-client)

tvvt-desktop-probe: probe.c xdg.c layer.c decoration.c output.c tasks.c xdg.h layer.h decoration.h output.h tasks.h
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

XDG = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
PACKAGES = wayland-server pixman-1
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES))

.PHONY: all
all: tunix-compositor

tunix-compositor: main.c output.c scene.c scene.h output.h xdg-shell-protocol.c xdg-shell-server.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ main.c output.c scene.c xdg-shell-protocol.c $(LDLIBS)

xdg-shell-server.h: $(XDG)
	wayland-scanner server-header $< $@

xdg-shell-protocol.c: $(XDG)
	wayland-scanner private-code $< $@

wayland-smoke: wire.c
	$(CC) $(CFLAGS) $(LDFLAGS) -Wall -Wextra -Werror -o $@ wire.c -lwayland-client -lwayland-server

XDG = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml

wayland-scene-test: windows.c xdg-shell-client.h xdg-shell-protocol.c
	$(CC) $(CFLAGS) $(LDFLAGS) -Wall -Wextra -Werror -o $@ windows.c xdg-shell-protocol.c -lwayland-client

xdg-shell-client.h: $(XDG)
	wayland-scanner client-header $< $@

xdg-shell-protocol.c: $(XDG)
	wayland-scanner private-code $< $@

XDG = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
TUNIX_BUFFER = $(shell $(PKG_CONFIG) --variable=pkgdatadir tunix-wayland-protocols)/tunix-buffer-v1.xml
PACKAGES = wayland-server pixman-1 xkbcommon egl glesv2
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES))

.PHONY: all
all: tunix-compositor tunix-greeter

tunix-greeter: greeter.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $< $(shell $(PKG_CONFIG) --libs xkbcommon)

SOURCES = main.c output.c scene.c seat.c gpu.c xdg-shell-protocol.c tunix-buffer-v1-protocol.c
HEADERS = latency_trace.h scene.h output.h seat.h gpu.h xdg-shell-server.h tunix-buffer-v1-server.h

tunix-compositor: $(SOURCES) $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(SOURCES) $(LDLIBS)

xdg-shell-server.h: $(XDG)
	wayland-scanner server-header $< $@

xdg-shell-protocol.c: $(XDG)
	wayland-scanner private-code $< $@

tunix-buffer-v1-server.h: $(TUNIX_BUFFER)
	wayland-scanner server-header $< $@

tunix-buffer-v1-protocol.c: $(TUNIX_BUFFER)
	wayland-scanner private-code $< $@

tunix-compositor-trace: $(SOURCES) $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DTUNIX_FRAME_TRACE -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(SOURCES) $(LDLIBS)

# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

CPPFLAGS += $(shell $(PKG_CONFIG) --cflags gio-unix-2.0)
LDLIBS += $(shell $(PKG_CONFIG) --libs gio-unix-2.0) -ltunix-device
MODULE = libgiotunixvolumes.so

$(MODULE): monitor.c objects.c media.c volumes.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu17 -Wall -Wextra -Werror -fPIC -fvisibility=hidden \
	  $(LDFLAGS) -shared -Wl,-soname,$@ -o $@ monitor.c objects.c media.c $(LDLIBS)

install: $(MODULE)
	install -Dm755 $(MODULE) "$(DESTDIR)/usr/lib/gio/modules/$(MODULE)"
	install -Dm644 $(MODULE).gio "$(DESTDIR)/usr/lib/gio/modules/$(MODULE).gio"

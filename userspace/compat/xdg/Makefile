# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

CPPFLAGS += $(shell $(PKG_CONFIG) --cflags gio-unix-2.0)
LDLIBS += $(shell $(PKG_CONFIG) --libs gio-unix-2.0)

xdg-open: xdg.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu17 -Wall -Wextra -Werror $(LDFLAGS) -o $@ $< $(LDLIBS)

install: xdg-open
	install -Dm755 xdg-open "$(DESTDIR)/usr/bin/xdg-open"
	ln -s xdg-open "$(DESTDIR)/usr/bin/xdg-mime"
	install -d "$(DESTDIR)/usr/libexec"
	ln -s ../bin/xdg-open "$(DESTDIR)/usr/libexec/tvvt-launch"

# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

CPPFLAGS += $(shell $(PKG_CONFIG) --cflags gio-2.0)
LDLIBS += $(shell $(PKG_CONFIG) --libs gio-2.0) -ltunix-device

udisksd: bridge.c media.c bridge.h interfaces.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu17 -Wall -Wextra -Werror $(LDFLAGS) -o $@ bridge.c media.c interfaces.c $(LDLIBS)

interfaces.c: interfaces.xml
	gdbus-codegen --glib-min-required 2.64 --interface-prefix org.freedesktop.UDisks2. \
		--c-namespace Tu --c-generate-object-manager --generate-c-code interfaces $<

install: udisksd
	install -Dm755 udisksd "$(DESTDIR)/usr/libexec/udisks2/udisksd"
	install -Dm755 run "$(DESTDIR)/etc/sv/udisks2/run"
	install -Dm644 system.conf "$(DESTDIR)/usr/share/dbus-1/system.d/org.freedesktop.UDisks2.conf"
	install -Dm644 interfaces.xml "$(DESTDIR)/usr/share/dbus-1/interfaces/org.freedesktop.UDisks2.xml"
	install -d "$(DESTDIR)/etc/service"
	ln -s ../sv/udisks2 "$(DESTDIR)/etc/service/udisks2"

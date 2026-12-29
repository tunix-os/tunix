# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

.PHONY: all install
all:

install:
	install -d "$(DESTDIR)/usr/lib" "$(DESTDIR)/usr/include"
	cp -R "$(TUNIX_SYSROOT)/usr/include/." "$(DESTDIR)/usr/include/"
	install -m644 "$(TUNIX_SYSROOT)/usr/lib/crt1.o" "$(TUNIX_SYSROOT)/usr/lib/libc.a" "$(DESTDIR)/usr/lib/"
	install -m644 "$(TUNIX_SYSROOT)/usr/lib/libtunix-audio.a" "$(TUNIX_SYSROOT)/usr/lib/libtunix-device.a" "$(DESTDIR)/usr/lib/"
	ln -s ../../lib/libc.so.1 "$(DESTDIR)/usr/lib/libc.so"
	ln -s ../../lib/libtunix-audio.so.1 "$(DESTDIR)/usr/lib/libtunix-audio.so"
	ln -s ../../lib/libtunix-device.so.1 "$(DESTDIR)/usr/lib/libtunix-device.so"

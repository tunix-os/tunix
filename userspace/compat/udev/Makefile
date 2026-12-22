# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# No C++ runtime dependency in a discovery library used by C applications.
libudev.so.1: udev.cpp libudev.h symbols.map
	$(CXX) $(CPPFLAGS) $(CFLAGS) -std=c++20 -fno-exceptions -fno-rtti -fPIC \
	    -Wall -Wextra -Werror -c -o udev.o $<
	$(CC) -shared $(LDFLAGS) -Wl,--version-script=symbols.map,-soname,$@ -o $@ udev.o -ltunix-device

install: libudev.so.1
	install -Dm755 libudev.so.1 "$(DESTDIR)/usr/lib/libudev.so.1"
	ln -s libudev.so.1 "$(DESTDIR)/usr/lib/libudev.so"
	install -Dm644 libudev.h "$(DESTDIR)/usr/include/libudev.h"
	install -Dm644 libudev.pc "$(DESTDIR)/usr/lib/pkgconfig/libudev.pc"

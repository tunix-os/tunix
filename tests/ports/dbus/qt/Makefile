# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

CPPFLAGS += $(shell $(PKG_CONFIG) --cflags Qt6DBus dbus-1)
LDLIBS += $(shell $(PKG_CONFIG) --libs Qt6DBus dbus-1)
dbus-qt-probe: client.cpp
	$(CXX) $(CPPFLAGS) $(CFLAGS) -std=c++20 -D_GNU_SOURCE -D_GLIBCXX_USE_C99_STDIO=1 \
	    -Wextra -Wall -Werror -shared-libgcc $(LDFLAGS) -o $@ $< $(LDLIBS)

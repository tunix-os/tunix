# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

PKG_CONFIG ?= pkg-config
all: userfs-async userfs-reference userfs-bench userfs-mirror userfs-mutate

userfs-reference userfs-mirror userfs-async: userfs-%: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(shell $(PKG_CONFIG) --cflags fuse3) $< $(LDFLAGS) $(shell $(PKG_CONFIG) --libs fuse3) -o $@
userfs-bench userfs-mutate: userfs-%: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $< $(LDFLAGS) -o $@

userfs-faults: faults.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $< $(LDFLAGS) -o $@

install: all userfs-faults
	install -Dm755 userfs-faults "$(DESTDIR)/usr/bin/userfs-faults"
	install -Dm755 userfs-async "$(DESTDIR)/usr/bin/userfs-async"
	install -Dm755 userfs-mutate "$(DESTDIR)/usr/bin/userfs-mutate"
	install -Dm755 userfs-mirror "$(DESTDIR)/usr/bin/userfs-mirror"
	install -Dm755 userfs-reference "$(DESTDIR)/usr/bin/userfs-reference"
	install -Dm755 userfs-bench "$(DESTDIR)/usr/bin/userfs-bench"
	install -Dm755 run.sh "$(DESTDIR)/usr/bin/userfs-tests"

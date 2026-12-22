# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

all: vim-smoke vim-test.so
vim-smoke: main.c
	$(CC) $(CFLAGS) -o $@ $< -ltinfo
vim-test.so: module.c
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $<
install: all
	install -d $(DESTDIR)/usr/bin $(DESTDIR)/usr/lib $(DESTDIR)/usr/share/vim-tests
	install -m755 vim-smoke $(DESTDIR)/usr/bin/
	install -m755 vim-test.so $(DESTDIR)/usr/lib/
	install -m644 *.vim $(DESTDIR)/usr/share/vim-tests/

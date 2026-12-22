# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

all: wave4-smoke
wave4-smoke: main.c
	$(CC) $(CFLAGS) -o $@ $< -lreadline -lpanel -lform -lmenu -lncurses -ltinfo -pthread
install: all
	install -d $(DESTDIR)/usr/bin
	install -m755 wave4-smoke $(DESTDIR)/usr/bin/

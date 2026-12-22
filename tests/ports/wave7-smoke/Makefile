# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

PREFIX ?= /usr
all: wave7-smoke
wave7-smoke: main.c
	$(CC) $(CFLAGS) -O2 -g -Wall -Wextra -Werror -o $@ $< -luuid
install: all
	install -Dm755 wave7-smoke $(DESTDIR)$(PREFIX)/bin/wave7-smoke

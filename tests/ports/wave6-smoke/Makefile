# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

all: wave6-smoke
wave6-smoke: main.c
	$(CC) $(CFLAGS) -o $@ $< -lssl -lcrypto -lcurl -pthread
install: all
	install -Dm755 wave6-smoke $(DESTDIR)/usr/bin/wave6-smoke

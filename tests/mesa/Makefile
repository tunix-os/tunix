# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

TUNIX_BUFFER = $(shell $(PKG_CONFIG) --variable=pkgdatadir tunix-wayland-protocols)/tunix-buffer-v1.xml
.PHONY: all
all: mesa-smoke mesa-exchange

buffer-server.h: $(TUNIX_BUFFER)
	wayland-scanner server-header $< $@

buffer-protocol.c: $(TUNIX_BUFFER)
	wayland-scanner private-code $< $@

mesa-exchange: render_queue.h exchange.c window.h buffer-server.h buffer-protocol.c
	$(CC) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ exchange.c buffer-protocol.c \
	    -lEGL -lGLESv2 -lwayland-client -lwayland-egl -lwayland-server

mesa-smoke: render_queue.h render_benchmark.h tunix_draw.c desktop.c draw.h profile.h features.h throughput.h virgl_ownership.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tunix_draw.c desktop.c -lEGL -lGLESv2 -lOpenGL

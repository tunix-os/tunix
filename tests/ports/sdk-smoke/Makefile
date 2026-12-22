# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# This fixture deliberately uses the same conventional interfaces as a port.
PREFIX ?= /usr
CFLAGS += -fPIC
all: sdk-exec sdk-relocations sdk-smoke sdk-static sdk-leaf sdk-launch sdk-reclaim sdk-compression sdk-pressure libsdktest.so plugin.so

libsdktest.so: library.c
	$(CC) $(CFLAGS) -shared -Wl,-soname,libsdktest.so -o $@ $<
plugin.so: plugin.c
	$(CC) $(CFLAGS) -shared -o $@ $<
libsdkprivate.so: private.c private.map
	$(CC) $(CFLAGS) -shared -Wl,--hash-style=gnu,-z,pack-relative-relocs,--version-script=private.map,-soname,$@ -o $@ $<
sdk-smoke: main.c libsdktest.so libsdkprivate.so
	$(CC) $(CFLAGS) -Wl,--export-dynamic,--hash-style=gnu,-z,pack-relative-relocs,-rpath,'$$ORIGIN/../lib/sdk-test' -o $@ $< -L. -lsdktest -lsdkprivate -pthread -ldl
sdk-exec: exec.c
	$(CC) $(CFLAGS) -o $@ $< -ldl
sdk-pressure: pressure.c
	$(CC) $(CFLAGS) -o $@ $<
sdk-compression: compression.c
	$(CC) $(CFLAGS) -o $@ $< -pthread
sdk-reclaim: reclaim.c
	$(CC) $(CFLAGS) -o $@ $< -pthread -ldl
sdk-launch: launch.c
	$(CC) $(CFLAGS) -o $@ $< -ldl
sdk-leaf: leaf.c
	$(CC) $(CFLAGS) -o $@ $< -ldl
sdk-relocations: relocations.c
	$(CC) -static-pie -o $@ $<
sdk-static: static.c
	$(CC) -static-pie -o $@ $<
install: all
	install -Dm755 libsdkprivate.so $(DESTDIR)$(PREFIX)/lib/sdk-test/libsdkprivate.so
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/lib/sdk-test $(DESTDIR)$(PREFIX)/lib/pkgconfig
	install -m755 sdk-exec sdk-relocations sdk-smoke sdk-static sdk-leaf sdk-launch sdk-reclaim sdk-compression sdk-pressure $(DESTDIR)$(PREFIX)/bin/
	install -m755 libsdktest.so $(DESTDIR)$(PREFIX)/lib/
	install -m755 plugin.so $(DESTDIR)$(PREFIX)/lib/sdk-test/
	install -m644 sdktest.pc $(DESTDIR)$(PREFIX)/lib/pkgconfig/

.PHONY: all install
all:

install:
	install -d "$(DESTDIR)/usr/lib" "$(DESTDIR)/usr/include"
	cp -R "$(TUNIX_SYSROOT)/usr/include/." "$(DESTDIR)/usr/include/"
	install -m644 "$(TUNIX_SYSROOT)/usr/lib/crt1.o" "$(TUNIX_SYSROOT)/usr/lib/libc.a" "$(DESTDIR)/usr/lib/"
	ln -s ../../lib/libc.so.1 "$(DESTDIR)/usr/lib/libc.so"

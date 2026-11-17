PREFIX ?= /usr
all: tpkg-smoke tpkg-interrupt
tpkg-smoke: main.c record-locks.c wal.c fixture.h
	$(CC) $(CFLAGS) -O2 -g -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(filter %.c,$^) \
	  -lsqlite3 -larchive -lzstd -lcrypto -lsolv -lz -pthread
tpkg-interrupt: interrupt.c
	$(CC) $(CFLAGS) -O2 -Wall -Wextra -Werror -static-pie $(LDFLAGS) -o $@ $<
install: all
	install -Dm755 tpkg-interrupt $(DESTDIR)$(PREFIX)/bin/tpkg-interrupt
	install -Dm755 tpkg-smoke $(DESTDIR)$(PREFIX)/bin/tpkg-smoke

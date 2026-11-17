PREFIX ?= /usr

.PHONY: all install
all: tpkg

SOURCES = main.c database.c transaction.c package.c support.c planner.c catalog.c

elf.o: elf.cpp
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 -g -fno-exceptions -fno-rtti -c -o $@ $<

tpkg: elf.o $(SOURCES) database.h transaction.h planner.h catalog.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 -g -Wall -Wextra -Werror $(LDFLAGS) \
	  -o $@ $(SOURCES) elf.o -lsqlite3 -larchive -lzstd -lcrypto -lsolv -lz -lcurl -pthread

install: all
	install -Dm755 tpkg $(DESTDIR)$(PREFIX)/bin/tpkg
	install -dm755 $(DESTDIR)/var/lib/tpkg

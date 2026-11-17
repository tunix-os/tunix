PREFIX ?= /usr

.PHONY: all install
all: tpkg

SOURCES = main.c database.c transaction.c package.c support.c planner.c catalog.c register.c

elf.o: elf.cpp
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 -g -fno-exceptions -fno-rtti -c -o $@ $<

schema.h: schema.sql
	printf '%s\n' 'static const char tpkg_schema[] =' > $@.tmp
	sed 's/.*/"& "/' $< >> $@.tmp
	printf '%s\n' ';' >> $@.tmp
	mv $@.tmp $@

tpkg: schema.h elf.o $(SOURCES) database.h transaction.h planner.h catalog.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 -g -Wall -Wextra -Werror $(LDFLAGS) \
	  -o $@ $(SOURCES) elf.o -lsqlite3 -larchive -lzstd -lcrypto -lsolv -lz -lcurl -pthread

install: all
	install -Dm755 tpkg $(DESTDIR)$(PREFIX)/bin/tpkg
	install -dm755 $(DESTDIR)/var/lib/tpkg

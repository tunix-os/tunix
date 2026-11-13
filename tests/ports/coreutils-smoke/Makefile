all: coreutils-smoke
coreutils-smoke: main.c commands.h
	$(CC) $(CFLAGS) -o $@ main.c -pthread
install: all
	install -d $(DESTDIR)/usr/bin
	install -m755 coreutils-smoke $(DESTDIR)/usr/bin/

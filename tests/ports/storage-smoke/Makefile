PREFIX ?= /usr
all: storage-smoke
storage-smoke: main.c
	$(CC) $(CFLAGS) -O2 -g -Wall -Wextra -Werror -o $@ $<
install: all
	install -Dm755 storage-smoke $(DESTDIR)$(PREFIX)/bin/storage-smoke

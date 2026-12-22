#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
export PATH=/usr/bin:/bin

cat >answer.c <<'C'
int answer(void) { return 42; }
C
cat >main.cpp <<'CPP'
#include <vector>
extern "C" int answer();
int main() { std::vector<int> values{answer()}; return values.at(0) != 42; }
CPP
cat >Makefile <<'MAKE'
.PHONY: all sub token
all: example sub
example: main.o libanswer.a
	$(CXX) -flto -o $@ $^
main.o: main.cpp
	$(CXX) -std=c++20 -O2 -c $<
libanswer.a: answer.o
	gcc-ar rcs $@ $<
	gcc-ranlib $@
	gcc-nm $@
answer.o: answer.c
	$(CC) -flto -fno-fat-lto-objects -O2 -c $<
sub:
	+$(MAKE) --no-print-directory token
token:
	@case "$(MAKEFLAGS)" in *--jobserver-auth=*) ;; *) exit 1;; esac
MAKE

# A terminated recursive make must return its borrowed token while the
# *same* parent jobserver is live. A fresh top-level make would hide leaks.
cat >interrupt.mk <<'MAKE'
.PHONY: all stop a b recover check-a check-b
all:
	+./interrupt.sh "$(MAKE)"
stop: a b
a b:
	@touch ready-$@ && exec sleep 30
recover: check-a check-b
check-a check-b:
	@touch $@; i=0; while test ! -f check-a || test ! -f check-b; do \
	  i=$$((i+1)); test $$i -le 5 || exit 1; sleep 1; done
MAKE
cat >interrupt.sh <<'SH'
#!/bin/sh
set -eu
"$1" -f interrupt.mk stop &
pid=$!
i=0
while test ! -f ready-a || test ! -f ready-b; do
    i=$((i+1))
    if test "$i" -gt 5; then kill -TERM "$pid" || :; wait "$pid" || :; exit 1; fi
    sleep 1
done
kill -TERM "$pid"
if wait "$pid"; then exit 1; fi
"$1" -f interrupt.mk recover
SH
chmod +x interrupt.sh

for style in fifo pipe; do
    make -j"${TUNIX_BUILD_JOBS:-2}" --jobserver-style="$style"
    ./example
    make -j2 --jobserver-style="$style" -f interrupt.mk
    rm -f ready-a ready-b check-a check-b
    rm -f main.o answer.o libanswer.a example
done
echo 'GNU native compiler and LTO archive passed'

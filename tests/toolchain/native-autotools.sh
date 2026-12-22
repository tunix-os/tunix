#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
export PATH=/usr/bin:/bin CONFIG_SHELL=/usr/bin/bash LC_ALL=C HOME="$PWD"
perl -MFcntl -MFile::Spec -MFile::Temp -MData::Dumper -MGetopt::Long -e 'exit(Fcntl::O_RDONLY() != 0)'
printf 'changequote([,])define([T],[ok])T\n' | m4 | grep -qx ok
printf '1 2\n' | gawk '{ print $1+$2 }' | grep -qx 3
cat >configure.ac <<'EOF'
AC_INIT([wave-eight],[1.0])
AM_INIT_AUTOMAKE([foreign])
AC_PROG_CC
LT_INIT
AC_CONFIG_FILES([Makefile])
AC_OUTPUT
EOF
cat >Makefile.am <<'EOF'
bin_PROGRAMS = wave
lib_LTLIBRARIES = libwave.la
libwave_la_SOURCES = answer.c
libwave_la_LDFLAGS = -avoid-version
check-local:
	./wave "$(abs_builddir)/.libs/libwave.so"
EOF
cat >wave.c <<'EOF'
#include <dlfcn.h>
#include <stdio.h>
int main(int argc, char **argv) {
    if (argc != 2) return 1;
    void *h = dlopen(argv[1], RTLD_NOW);
    if (!h) { puts(dlerror()); return 1; }
    int (*answer)(void) = (int (*)(void)) dlsym(h, "answer");
    return !answer || answer() != 42 || dlclose(h);
}
EOF
printf 'int answer(void) { return 42; }\n' >answer.c
autoreconf -fi
"$CONFIG_SHELL" ./configure --prefix=/usr
make -j"${TUNIX_BUILD_JOBS:-2}"
make check
make DESTDIR="$PWD/stage" install
stage/usr/bin/wave "$PWD/stage/usr/lib/libwave.so"
mkdir pc
cat >pc/wave.pc <<'EOF'
Name: wave
Description: Native maintainer test library
Version: 1.0
Libs: -lwave
EOF
PKG_CONFIG_PATH="$PWD/pc" pkgconf --libs 'wave >= 1.0' | grep -qw -- -lwave
printf 'old\n' >before
patch --batch --fuzz=0 before <<'EOF'
--- before
+++ after
@@ -1 +1 @@
-old
+new
EOF
grep -qx new before
cat >calc.y <<'EOF'
%{
int yylex(void);
void yyerror(const char *s) { (void)s; }
%}
%%
start: 'x';
%%
int main(void) { return yyparse(); }
EOF
cat >calc.l <<'EOF'
%option noyywrap
%%
x { return 'x'; }
\n { return 0; }
. { return -1; }
%%
EOF
bison calc.y
flex calc.l
gcc calc.tab.c lex.yy.c -o calculator
printf 'x\n' | ./calculator
cat >manual.texi <<'EOF'
\input texinfo
@setfilename wave.info
@node Top
@top Wave Eight
Native documentation.
@bye
EOF
makeinfo manual.texi
grep -q 'Native documentation' wave.info
printf 'GNU native Autotools suite passed\n'

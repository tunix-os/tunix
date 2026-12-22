#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
export PATH=/usr/bin:/bin HOME="$PWD" TMPDIR=/tmp LC_ALL=C
# Exercise the seed before doing the expensive rebuild. Native try_run must
# actually execute the generated binary and return its exit status to CMake.
mkdir probe
cat >probe/CMakeLists.txt <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(tunix_probe LANGUAGES C CXX)
if(CMAKE_CROSSCOMPILING)
  message(FATAL_ERROR "Native configuration identified a cross compiler")
endif()
include("/usr/share/cmake-process-test.cmake")
try_run(result compiled SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/answer.c")
if(NOT compiled OR NOT result STREQUAL "42")
  message(FATAL_ERROR "native try_run failed: ${compiled} / ${result}")
endif()
add_library(answer SHARED answer.c)
add_executable(probe check.cpp)
add_dependencies(probe answer)
enable_testing()
add_test(NAME mixed COMMAND probe $<TARGET_FILE:answer>)
install(TARGETS answer probe)
CMAKE
printf 'int answer(void){return 42;} int main(void){return answer();}\n' >probe/answer.c
cat >probe/check.cpp <<'CPP'
#include <dlfcn.h>
int main(int argc, char** argv) {
    if (argc != 2) return 1;
    void* library = dlopen(argv[1], RTLD_NOW);
    if (!library) return 2;
    auto answer = reinterpret_cast<int (*)()>(dlsym(library, "answer"));
    bool passed = answer && answer() == 42;
    return dlclose(library) || !passed;
}
CPP
# Exercise simultaneous first executable faults before CMake warms cc1 and
# cc1plus. Queue pressure must never turn a valid program page into SIGBUS.
mkdir cold-compilers
cat >cold-compilers/Makefile <<'MAKE'
.PHONY: all
all: $(addsuffix .o,$(JOBS))
%.o:
	@if test $$(( $* % 2 )) = 0; then $(CC) -O2 -c ../probe/answer.c -o $@; \
	else $(CXX) -O2 -c ../probe/check.cpp -o $@; fi
MAKE
make -C cold-compilers -j "$TUNIX_BUILD_JOBS" JOBS="$(seq -s ' ' 1 "$TUNIX_BUILD_JOBS")"
echo 'Cold concurrent native compiler faults passed'
cmake -S probe -B probe-build -G 'Unix Makefiles' -DCMAKE_INSTALL_PREFIX=/usr
cmake --build probe-build -j "$TUNIX_BUILD_JOBS"
(cd probe-build && ctest --output-on-failure)
DESTDIR="$HOME/probe-stage" cmake --install probe-build
"$HOME/probe-stage/usr/bin/probe" "$HOME/probe-stage/usr/lib/libanswer.so"
stamp=$(stat -c '%Y:%i' probe-build/probe)
sleep 1
cmake --build probe-build
test "$stamp" = "$(stat -c '%Y:%i' probe-build/probe)"
echo 'Native CMake mixed project passed'
tar -xf /usr/share/toolchain-cmake.tar.xz
cd cmake-4.5.0
while read -r delta; do patch -p1 --batch --fuzz=0 <"/usr/share/$delta"; done </usr/share/toolchain-cmake-series
config_start=$(date +%s%N)
cmake -S . -B "$HOME/obj" -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF -DBUILD_CursesDialog=OFF -DCMAKE_USE_SYSTEM_CURL=ON \
    -DCMAKE_USE_SYSTEM_LIBARCHIVE=ON -DCMAKE_USE_SYSTEM_ZLIB=ON \
    -DCMAKE_CXX_FLAGS=-D_GLIBCXX_USE_C99_STDIO=1 -DCMAKE_HAVE_LIBC_PTHREAD=1
build_start=$(date +%s%N)
echo "native-cmake configure_ms=$(((build_start-config_start)/1000000))"
if test -f /usr/share/compile-matrix.sh; then
    sh /usr/share/compile-matrix.sh "$HOME/obj"
    echo 'GNU native CMake matrix build passed'
    exit 0
fi
cmake --build "$HOME/obj" -j "$TUNIX_BUILD_JOBS"
build_end=$(date +%s%N)
echo "native-cmake jobs=$TUNIX_BUILD_JOBS build_ms=$(((build_end-build_start)/1000000))"
DESTDIR="$HOME/stage" cmake --install "$HOME/obj"
cd "$HOME"
"$HOME/stage/usr/bin/cmake" -S probe -B rebuilt-probe
"$HOME/stage/usr/bin/cmake" --build rebuilt-probe
(cd rebuilt-probe && "$HOME/stage/usr/bin/ctest" --output-on-failure)
echo 'GNU native CMake build passed'

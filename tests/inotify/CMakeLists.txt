# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

cmake_minimum_required(VERSION 3.22)
project(tunix_inotify_probe LANGUAGES C CXX)
find_package(Qt6 6.11 REQUIRED COMPONENTS Core)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GIO REQUIRED gio-2.0)
add_executable(inotify-probe probe.c)
add_executable(inotify-bench bench.c)
target_link_libraries(inotify-probe PRIVATE inotifytools)
add_executable(inotify-toolkit toolkit.cpp)
target_compile_features(inotify-toolkit PRIVATE cxx_std_20)
# Tunix supplies pthreads in libc. The GNU target driver does not accept -pthread.
target_include_directories(inotify-toolkit PRIVATE ${GIO_INCLUDE_DIRS})
target_link_libraries(inotify-toolkit PRIVATE Qt6::Core ${GIO_LINK_LIBRARIES})

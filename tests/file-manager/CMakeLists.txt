# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

cmake_minimum_required(VERSION 3.22)
project(tunix_files_probe LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(Qt6 6.11 REQUIRED COMPONENTS Widgets DBus)
find_package(fm-qt6 2.5 REQUIRED)
add_executable(files-probe probe.cpp)
target_link_libraries(files-probe PRIVATE Qt6::Widgets Qt6::DBus fm-qt6)
install(TARGETS files-probe RUNTIME DESTINATION bin)

if(CMAKE_CROSSCOMPILING)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GTK REQUIRED gtk+-3.0)
    add_executable(gtk-icons-probe icons.cpp)
    target_include_directories(gtk-icons-probe PRIVATE ${GTK_INCLUDE_DIRS})
    target_link_libraries(gtk-icons-probe PRIVATE ${GTK_LIBRARIES})
    install(TARGETS gtk-icons-probe RUNTIME DESTINATION bin)
endif()

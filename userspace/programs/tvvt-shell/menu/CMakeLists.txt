# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

cmake_minimum_required(VERSION 3.22)
project(tvvt_menu LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(Qt6 6.11 REQUIRED COMPONENTS Widgets Concurrent)
add_executable(tvvt-menu menu.cpp match.hpp)
target_link_libraries(tvvt-menu PRIVATE Qt6::Widgets Qt6::Concurrent)
install(TARGETS tvvt-menu RUNTIME DESTINATION bin)

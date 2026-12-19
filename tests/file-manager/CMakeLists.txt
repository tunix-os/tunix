# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.22)
project(tunix_files_probe LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(Qt6 6.11 REQUIRED COMPONENTS Widgets DBus)
find_package(fm-qt6 2.5 REQUIRED)
add_executable(files-probe probe.cpp)
target_link_libraries(files-probe PRIVATE Qt6::Widgets Qt6::DBus fm-qt6)
install(TARGETS files-probe RUNTIME DESTINATION bin)

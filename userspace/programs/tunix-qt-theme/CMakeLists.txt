# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

cmake_minimum_required(VERSION 3.22)
project(tunix_qt_theme LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(Qt6 6.11.3 EXACT REQUIRED COMPONENTS Gui GuiPrivate)
set(CMAKE_AUTOMOC ON)
add_library(qtunixtheme MODULE theme.cpp)
target_compile_definitions(qtunixtheme PRIVATE QT_PLUGIN)
target_link_libraries(qtunixtheme PRIVATE Qt6::GuiPrivate)
install(TARGETS qtunixtheme LIBRARY DESTINATION plugins/platformthemes)

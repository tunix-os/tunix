# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

cmake_minimum_required(VERSION 3.22)
project(tunix_qt_probe LANGUAGES CXX)
find_package(Qt6 6.11 REQUIRED COMPONENTS Widgets Concurrent Network)
set(CMAKE_CXX_STANDARD 20)
add_executable(qt-core core.cpp)
target_link_libraries(qt-core PRIVATE Qt6::Concurrent Qt6::Network)
add_executable(qt-gui gui.cpp)
target_link_libraries(qt-gui PRIVATE Qt6::Widgets)

set(QT_NO_PRIVATE_MODULE_WARNING ON)
find_package(Qt6 6.11 REQUIRED COMPONENTS Quick QuickControls2 QmlPrivate)
qt_standard_project_setup(REQUIRES 6.6)
add_executable(qt-javascript javascript.cpp)
target_link_libraries(qt-javascript PRIVATE Qt6::QmlPrivate)
qt_add_executable(qt-quick quick.cpp)
qt_add_qml_module(qt-quick URI Tunix.Probe QML_FILES Panel.qml)
target_link_libraries(qt-quick PRIVATE Qt6::Quick Qt6::QuickControls2 Qt6::QmlPrivate)

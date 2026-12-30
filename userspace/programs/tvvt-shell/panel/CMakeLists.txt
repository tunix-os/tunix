# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

cmake_minimum_required(VERSION 3.22)
project(tvvt_shell LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(Qt6 6.11 REQUIRED COMPONENTS Quick)
qt_standard_project_setup(REQUIRES 6.6)

# Keep the user-replaceable entry point small. The build-host qmlcachegen
# compiles the shipped components for the target. QuickShell supplies its
# own QML imports at run time, without loading any host plugin in the guest.
set_source_files_properties(Style.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
qt_add_qml_module(TunixShell
    SHARED URI Tunix.Shell VERSION 1.0
    PLUGIN_TARGET TunixShell
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/Tunix/Shell"
    IMPORT_PATH "${CMAKE_SYSROOT}/usr/qml"
    QML_FILES Panel.qml Style.qml Bar.qml Workspaces.qml Tasks.qml
              Icon.qml Label.qml Button.qml Dashboard.qml Meter.qml
              Monitor.qml CalendarView.qml NetworkView.qml VolumeView.qml
              Session.qml Tray.qml Applets.qml Launcher.qml LauncherRow.qml)
target_link_libraries(TunixShell PRIVATE Qt6::Quick)
install(TARGETS TunixShell LIBRARY DESTINATION qml/Tunix/Shell)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/Tunix/Shell/qmldir"
              "${CMAKE_CURRENT_BINARY_DIR}/Tunix/Shell/TunixShell.qmltypes"
        DESTINATION qml/Tunix/Shell)
install(FILES shell.qml DESTINATION share/tvvt-shell)
install(PROGRAMS tvvt-shell DESTINATION bin)

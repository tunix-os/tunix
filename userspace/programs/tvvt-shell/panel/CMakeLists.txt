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
set_source_files_properties(Style.qml Widgets.qml Studio.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# These are private, explicitly imported helpers. Avoid evaluating them
# implicitly in every QML component that imports the module.
set_source_files_properties(Layout.js Geometry.js PROPERTIES QT_QML_SKIP_QMLDIR_ENTRY TRUE)
qt_add_qml_module(TunixShell
    SHARED URI Tunix.Shell VERSION 1.0
    PLUGIN_TARGET TunixShell
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/Tunix/Shell"
    IMPORT_PATH "${CMAKE_SYSROOT}/usr/qml"
    SOURCES layout_schema.cpp layout_store.hpp layout_store.cpp shell_content.cpp shell_content.hpp
            widget_catalog.hpp widget_catalog.cpp widget_view.hpp widget_view.cpp
    QML_FILES ActionWidget.qml CardReading.qml Divider.qml Spacer.qml Panel.qml Style.qml ScreenHost.qml Bar.qml Workspaces.qml Tasks.qml
              Widgets.qml WidgetSlot.qml Ribbon.qml Geometry.js Layout.js Studio.qml
              Editor.qml SourceEditor.qml EditorStrip.qml StudioPanel.qml WidgetPicker.qml Inspector.qml LiveWidget.qml
              Option.qml Range.qml EditText.qml DesktopCard.qml CardFace.qml Wallpaper.qml
              Icon.qml Label.qml Button.qml Dashboard.qml Meter.qml
              Monitor.qml CalendarView.qml NetworkView.qml VolumeView.qml
              Session.qml Tray.qml Applets.qml Launcher.qml LauncherRow.qml)
qt_add_resources(TunixShell presets PREFIX "/tvvt"
    FILES ActionWidget.qml CardReading.qml Divider.qml Spacer.qml Tasks.qml Workspaces.qml Tray.qml
          layouts/vector.json layouts/orbit.json layouts/bloom.json)
install(DIRECTORY layouts DESTINATION share/tvvt-shell)
target_include_directories(TunixShell PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(TunixShell PRIVATE Qt6::Quick)
qt_add_executable(tvvt-widget-host widget_host.cpp)
# The helper loads the selected package at runtime. Scanning this source
# directory would instead try to import the privileged panel's QML plugins.
set_target_properties(tvvt-widget-host PROPERTIES QT_QML_MODULE_NO_IMPORT_SCAN TRUE)
target_link_libraries(tvvt-widget-host PRIVATE Qt6::Quick)
install(TARGETS tvvt-widget-host RUNTIME DESTINATION libexec)
install(TARGETS TunixShell LIBRARY DESTINATION qml/Tunix/Shell)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/Tunix/Shell/qmldir"
              "${CMAKE_CURRENT_BINARY_DIR}/Tunix/Shell/TunixShell.qmltypes"
        DESTINATION qml/Tunix/Shell)
install(FILES shell.qml DESTINATION share/tvvt-shell)
install(PROGRAMS tvvt-shell DESTINATION bin)

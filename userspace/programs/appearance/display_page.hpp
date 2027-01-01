// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors
#pragma once

#include <QWidget>

/// Create the independent display settings page. Inventory is requested on
/// first show, through Qt's existing Wayland connection.
QWidget* displayPage();

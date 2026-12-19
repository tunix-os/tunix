// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <QString>

namespace tunix::search {

/// Evaluate a decimal arithmetic expression. An invalid, incomplete or
/// non-finite expression returns an empty string. No script engine is used.
QString calculate(QStringView input);

} // namespace tunix::search

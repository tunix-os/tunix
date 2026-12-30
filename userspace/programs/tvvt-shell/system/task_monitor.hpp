// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QtCore/QObject>
#include <QtCore/QVariant>
#include <QtQml/qqmlregistration.h>
#include <memory>

namespace tunix::shell {

/// Lives only while the system popup is visible. CPU percentages count one
/// fully occupied logical processor as 100%. A missing baseline yields -1.
class TaskMonitor : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QVariantList rows READ rows NOTIFY changed)
    Q_PROPERTY(bool failed READ failed NOTIFY changed)

public:
    explicit TaskMonitor(QObject* parent = nullptr);
    ~TaskMonitor() override;

    QVariantList rows() const {
        return rows_;
    }

    bool failed() const {
        return failed_;
    }

signals:
    void changed();

private:
    struct Reader;
    std::unique_ptr<Reader> reader_;
    QVariantList rows_;
    bool failed_ = false;
};

} // namespace tunix::shell

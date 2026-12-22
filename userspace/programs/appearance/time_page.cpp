// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "time_page.hpp"
#include "time_config.hpp"
#include <QCompleter>
#include <QDir>
#include <QFormLayout>

namespace {
// Read the installed IANA location index, not a compiled subset of cities.
// Include UTC and the fixed-offset zones which have no country in zone.tab.
void populateZones(QComboBox& box) {
    const QDir database(QString::fromUtf8(tunix::time_config::database));
    QFile file(database.filePath("zone.tab"));
    QStringList zones;
    if (file.open(QIODevice::ReadOnly)) {
        while (!file.atEnd()) {
            const auto line = file.readLine();
            if (!line.startsWith('#')) {
                const auto name = line.split('\t').value(2).trimmed();
                if (tunix::time_config::zone_name(name.constData()))
                    zones.append(QString::fromUtf8(name));
            }
        }
    }
    for (const auto& name : QDir(database.filePath("Etc")).entryList(QDir::Files))
        zones.append("Etc/" + name);
    zones.sort(Qt::CaseInsensitive);
    zones.prepend("UTC");
    box.addItems(zones);
    box.setEditable(true);
    box.setInsertPolicy(QComboBox::NoInsert);
    box.setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    box.setMinimumContentsLength(20);
    box.completer()->setCompletionMode(QCompleter::PopupCompletion);
    box.completer()->setFilterMode(Qt::MatchContains);
}

bool copyText(char* field, size_t bytes, const QString& value) {
    const auto text = value.toUtf8();
    if (size_t(text.size()) >= bytes || text.contains('\0'))
        return false;
    memcpy(field, text.constData(), text.size());
    return true;
}
} // namespace

TimePage::TimePage(std::function<void()> changed) {
    auto* form = new QFormLayout(this);
    form->setContentsMargins(0, 0, 0, 0);
    form->setVerticalSpacing(14);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->addRow(&grant_);
    preview_.setStyleSheet("font-size: 22px; font-weight: 600; padding: 10px 0;");
    preview_.setTextFormat(Qt::PlainText);
    form->addRow(&preview_);
    populateZones(zone_);
    form->addRow("Time &zone", &zone_);
    format_.addItem("24-hour (17:30)", 24);
    format_.addItem("12-hour (5:30 PM)", 12);
    form->addRow("Clock &format", &format_);
    form->addRow(&automatic_);
    server_.setPlaceholderText(TUNIX_DEFAULT_NTP);
    server_.setClearButtonEnabled(true);
    form->addRow("NTP &server", &server_);
    supervision_.setWordWrap(true);
    form->addRow(&supervision_);
    form->addRow(&manual_);
    // Keep the input fields independent of the host zone. Reject gaps and
    // ambiguous local times only when resolving the chosen zone at Apply.
    civil_.setTimeZone(QTimeZone::utc());
    const auto last = QDateTime::fromSecsSinceEpoch(UINT64_MAX / 1000000000, QTimeZone::utc());
    civil_.setDateRange(QDate(1969, 12, 31), last.date().addDays(1));
    civil_.setCalendarPopup(true);
    form->addRow("Local &date and time", &civil_);
    error_.setWordWrap(true);
    form->addRow(&error_);
    auto* actions = new QHBoxLayout;
    actions->addStretch();
    apply_.setDefault(true);
    apply_.setMinimumWidth(100);
    actions->addWidget(&apply_);
    form->addRow(actions);

    connect(&grant_, &AdminGrant::editable, this, [this](bool unlocked) {
        unlocked_ = unlocked;
        controls();
    });
    connect(&grant_, &AdminGrant::snapshot, this, [this, changed](const auto& reply, bool applied) {
        const auto& time = reply.time;
        supervised_ = reply.status & TU_SETTINGS_SUPERVISED;
        managed_ = reply.status & TU_SETTINGS_MANAGED;
        manual_.setChecked(false);
        automatic_.setChecked(time.automatic);
        format_.setCurrentIndex(format_.findData(int(time.hours)));
        server_.setText(QString::fromUtf8(time.server));
        const QString zone = QString::fromUtf8(time.zone);
        if (zone_.findText(zone) < 0)
            zone_.addItem(zone); // Preserve an installed alias selected outside the UI.
        zone_.setCurrentText(zone);
        selectZone();
        controls();
        supervision_.setText(!managed_      ? "Install the runit SNTP service for network time."
                             : !supervised_ ? "Clock changes require a running SNTP supervisor."
                             : reply.status & TU_SETTINGS_RUNNING ? "SNTP client running."
                                                                  : "SNTP client stopped.");
        error_.clear();
        if (applied)
            changed();
    });
    connect(&zone_, &QComboBox::currentTextChanged, this, &TimePage::selectZone);
    connect(&format_, &QComboBox::currentIndexChanged, this, &TimePage::controls);
    connect(&automatic_, &QCheckBox::toggled, this, &TimePage::controls);
    connect(&manual_, &QCheckBox::toggled, this, [this](bool enabled) {
        if (enabled && selected_.isValid()) {
            const auto local = QDateTime::currentDateTimeUtc().toTimeZone(selected_);
            civil_.setDateTime(QDateTime(local.date(), local.time(), QTimeZone::utc()));
        }
        controls();
    });
    connect(&apply_, &QPushButton::clicked, this, &TimePage::apply);
    connect(&tick_, &QTimer::timeout, this, &TimePage::refresh);
    controls();
}

void TimePage::showEvent(QShowEvent*) {
    grant_.read();
    tick_.start(1000);
}

void TimePage::hideEvent(QHideEvent*) {
    tick_.stop();
    grant_.retire();
}

void TimePage::selectZone() {
    const auto name = zone_.currentText().trimmed();
    const int index = zone_.findText(name, Qt::MatchFixedString);
    selected_ = index < 0 ? QTimeZone() : QTimeZone(zone_.itemText(index).toUtf8());
    controls();
}

void TimePage::refresh() {
    if (!selected_.isValid()) {
        preview_.setText("Choose an installed time zone.");
        return;
    }
    const auto now = QDateTime::currentDateTimeUtc().toTimeZone(selected_);
    const bool twelve = format_.currentData().toInt() == 12;
    preview_.setText(
        now.toString(twelve ? "ddd, d MMM yyyy   h:mm:ss AP t" : "ddd, d MMM yyyy   HH:mm:ss t"));
    if (!manual_.isChecked())
        civil_.setDateTime(QDateTime(now.date(), now.time(), QTimeZone::utc()));
}

void TimePage::controls() {
    if (automatic_.isChecked() && manual_.isChecked())
        manual_.setChecked(false);
    zone_.setEnabled(unlocked_);
    format_.setEnabled(unlocked_);
    automatic_.setEnabled(unlocked_ && supervised_);
    server_.setEnabled(unlocked_ && (!automatic_.isChecked() || supervised_));
    manual_.setEnabled(unlocked_ && (!managed_ || supervised_) && !automatic_.isChecked() &&
                       selected_.isValid());
    civil_.setEnabled(manual_.isEnabled() && manual_.isChecked());
    civil_.setDisplayFormat(format_.currentData().toInt() == 12 ? "yyyy-MM-dd hh:mm:ss AP"
                                                                : "yyyy-MM-dd HH:mm:ss");
    apply_.setEnabled(unlocked_ && selected_.isValid());
    refresh();
}

void TimePage::apply() {
    if (!apply_.isEnabled())
        return;
    tunix_settings_request request{};
    auto& time = request.time;
    if (!copyText(time.server, sizeof(time.server), server_.text().trimmed()) ||
        !tunix::time_config::server_name(time.server)) {
        server_.setFocus();
        error_.setText("Enter a host name or IP address without a port.");
        return;
    }
    const auto zone =
        zone_.itemText(zone_.findText(zone_.currentText().trimmed(), Qt::MatchFixedString));
    if (!copyText(time.zone, sizeof(time.zone), zone) ||
        !tunix::time_config::zone_name(time.zone)) {
        error_.setText("Choose an installed time zone.");
        return;
    }
    time.automatic = automatic_.isChecked();
    time.hours = format_.currentData().toUInt();
    if (manual_.isChecked()) {
        const QDateTime instant(civil_.date(), civil_.time(), selected_,
                                QDateTime::TransitionResolution::Reject);
        if (!instant.isValid()) {
            error_.setText(
                "That local time is skipped or repeated. Choose another time or use UTC.");
            return;
        }
        request.set_clock = 1;
        request.utc_seconds = instant.toSecsSinceEpoch();
        if (request.utc_seconds < 0 || uint64_t(request.utc_seconds) > UINT64_MAX / 1000000000) {
            error_.setText("That date is outside the system clock range.");
            return;
        }
    }
    error_.clear();
    grant_.apply(request);
}

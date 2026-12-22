// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// An ordinary public Wayland client. Standard input supplies values, never
// instructions for the panel, the command provider or the compositor.
#include "match.hpp"
#include <QtConcurrent/QtConcurrentRun>
#include <QApplication>
#include <QDialog>
#include <QFutureWatcher>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QScreen>
#include <QTextStream>
#include <QVBoxLayout>
#include <atomic>
#include <climits>
#include <memory>

namespace {
struct Hit {
    int row, rank;
};

class Choices final : public QAbstractListModel {
public:
    QStringList lines;
    QStringList keys;
    QList<Hit> visible;

    int rowCount(const QModelIndex& parent = {}) const override {
        return parent.isValid() ? 0 : static_cast<int>(visible.size());
    }

    QVariant data(const QModelIndex& index, int role) const override {
        if (index.isValid() && role == Qt::DisplayRole)
            return lines.at(visible.at(index.row()).row);
        return {};
    }

    void publish(QList<Hit> hits) {
        beginResetModel();
        visible = std::move(hits);
        endResetModel();
    }
};

class Menu final : public QDialog {
    QLineEdit input;
    QListView list;
    Choices& choices;
    const bool insensitive;
    QFutureWatcher<QList<Hit>> worker;
    std::shared_ptr<std::atomic_bool> cancel;
    bool submit = false;

    void filter() {
        if (cancel) {
            cancel->store(true, std::memory_order_relaxed);
            return;
        }
        QString needle = input.text();
        if (insensitive)
            needle = needle.toCaseFolded();
        cancel = std::make_shared<std::atomic_bool>(false);
        worker.setFuture(QtConcurrent::run([keys = choices.keys, needle, stop = cancel] {
            QList<Hit> hits;
            for (int i = 0; i < keys.size(); ++i) {
                if (stop->load(std::memory_order_relaxed))
                    return QList<Hit>();
                int rank = tunix::search::score(needle, keys[i]);
                if (rank >= 0)
                    hits.append({i, rank});
            }
            if (!needle.isEmpty())
                std::stable_sort(hits.begin(), hits.end(),
                                 [](Hit a, Hit b) { return a.rank > b.rank; });
            return hits;
        }));
    }

    void select(int delta) {
        if (cancel || !choices.rowCount())
            return;
        const qint64 row = qint64(list.currentIndex().row()) + delta;
        const int n = choices.rowCount();
        list.setCurrentIndex(choices.index((row + n) % n));
    }

    void choose() {
        if (cancel) {
            submit = true;
            return;
        }
        if (list.currentIndex().isValid()) {
            selected = choices.visible.at(list.currentIndex().row()).row;
            accept();
        }
    }

    bool eventFilter(QObject* watched, QEvent* event) override {
        if (watched != &input || event->type() != QEvent::KeyPress)
            return false;
        switch (static_cast<QKeyEvent*>(event)->key()) {
        case Qt::Key_Tab:
        case Qt::Key_Down:
            select(1);
            return true;
        case Qt::Key_Backtab:
        case Qt::Key_Up:
            select(-1);
            return true;
        case Qt::Key_Return:
        case Qt::Key_Enter:
            choose();
            return true;
        default:
            return false;
        }
    }

public:
    int selected = -1;

    Menu(Choices& choices, const QString& prompt, int lines, bool insensitive)
        : choices(choices), insensitive(insensitive) {
        setWindowTitle(prompt);
        auto* layout = new QVBoxLayout(this);
        input.setPlaceholderText(prompt);
        input.setAccessibleName(prompt);
        input.setClearButtonEnabled(true);
        input.setMinimumHeight(38);
        input.installEventFilter(this);
        layout->addWidget(&input);
        list.setFocusPolicy(Qt::NoFocus);
        list.setUniformItemSizes(true);
        list.setModel(&choices);
        list.setEditTriggers(QAbstractItemView::NoEditTriggers);
        list.setCurrentIndex(choices.index(0));
        list.setStyleSheet("QListView::item { padding: 6px; }");
        layout->addWidget(&list);
        const auto available = screen()->availableSize();
        const auto height =
            qMin<qint64>(available.height(), 72LL + lines * qint64(list.sizeHintForRow(0)));
        resize(qMin(560, available.width()), height);
        connect(&input, &QLineEdit::textChanged, this, [this] {
            submit = false;
            filter();
        });
        connect(&list, &QListView::clicked, this, [this] {
            if (!cancel)
                choose();
        });
        connect(&worker, &QFutureWatcher<QList<Hit>>::finished, this, [this] {
            const bool stale = cancel->load(std::memory_order_relaxed);
            cancel.reset();
            auto hits = worker.future().takeResult();
            if (stale) {
                filter();
                return;
            }
            this->choices.publish(std::move(hits));
            list.setCurrentIndex(this->choices.index(0));
            if (submit)
                choose();
        });
    }

    ~Menu() override {
        if (cancel)
            cancel->store(true, std::memory_order_relaxed);
    }
};

int usage(FILE* out) {
    fputs("usage: tvvt-menu [-i] [-p prompt] [-l rows] [--index]\n"
          "Read lines from stdin. Print one selection, or its zero-based index.\n",
          out);
    return out == stdout ? 0 : 2;
}
} // namespace

int main(int argc, char** argv) {
    QString prompt = "Choose an item";
    int rows = 9;
    bool fold = false, number = false;
    for (int i = 1; i < argc; ++i) {
        QString opt = QString::fromLocal8Bit(argv[i]);
        if (opt == "--help")
            return usage(stdout);
        if (opt == "-i")
            fold = true;
        else if (opt == "--index")
            number = true;
        else if (i + 1 < argc && opt == "-p")
            prompt = QString::fromLocal8Bit(argv[++i]);
        else if (i + 1 < argc && opt == "-l") {
            rows = QString::fromLocal8Bit(argv[++i]).toInt();
            if (rows < 1)
                return usage(stderr);
        } else
            return usage(stderr);
    }

    Choices choices;
    QTextStream stream(stdin, QIODevice::ReadOnly);
    stream.setEncoding(QStringConverter::Utf8);
    QString line;
    while (stream.readLineInto(&line)) {
        // QModelIndex identifies a row with a signed int. Reject
        // unrepresentable input rather than wrapping a selection.
        if (choices.lines.size() == INT_MAX) {
            fputs("tvvt-menu: too many rows for a Qt view\n", stderr);
            return 2;
        }
        choices.visible.append({choices.rowCount(), 0});
        choices.lines.append(line);
        if (fold)
            choices.keys.append(line.toCaseFolded());
    }
    if (ferror(stdin))
        return 2;
    if (!choices.rowCount())
        return 1;
    if (!fold)
        choices.keys = choices.lines;

    // None of the prompt text is an application or QPA command-line option.
    int count = 1;
    QApplication app(count, argv);
    Menu menu(choices, prompt, qMin(rows, choices.rowCount()), fold);
    if (menu.exec() != QDialog::Accepted || menu.selected < 0)
        return 1;
    auto result =
        number ? QByteArray::number(menu.selected) : choices.lines.at(menu.selected).toUtf8();
    result.append('\n');
    return fwrite(result.constData(), 1, result.size(), stdout) == size_t(result.size()) &&
                   !fflush(stdout)
               ? 0
               : 2;
}

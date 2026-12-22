// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Run the real folder model and jobs in a logged-in Qt Wayland process.
#include <cerrno>
#include <dirent.h>
#include <QtDBus/QtDBus>
#include <QtWidgets/QtWidgets>
#include <libfm-qt6/libfmqt.h>
#include <libfm-qt6/folderview.h>
#include <libfm-qt6/foldermodel.h>
#include <libfm-qt6/proxyfoldermodel.h>
#include <libfm-qt6/core/filetransferjob.h>
#include <libfm-qt6/core/thumbnailjob.h>
#include <libfm-qt6/core/trashjob.h>
#include <libfm-qt6/core/untrashjob.h>
#if __has_include(<tunix/process_info.h>)
#include <tunix/process_info.h>
#include <unistd.h>
#endif

namespace {
// The host reference uses the same Qt models and data, with an offscreen
// platform, private HOME and no session bus. It never touches host Trash.
#if __has_include(<tunix/process_info.h>)
constexpr bool tunixSession = true;
#else
constexpr bool tunixSession = false;
#endif

void check(bool ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "FILES FAIL %s errno=%d\n", what, errno);
        exit(1);
    }
}

// The same workload can be built against the host libraries. Only the
// guest records its native process snapshot, outside the timed intervals.
void memory(const char* stage) {
#if __has_include(<tunix/process_info.h>)
    struct tunix_process_query_v2 query{};
    query.version = TU_PROCESS_INFO_VERSION_2;
    query.bytes = sizeof(query);
    query.pid = getpid();
    check(!tunix_process_query_v2(&query) && query.count == 1 &&
              (query.records[0].base.valid & TU_PROCESS_RSS_VALID),
          "probe memory");
    printf("FILES memory %s bytes=%llu\n", stage,
           static_cast<unsigned long long>(query.records[0].resident_bytes));
#else
    (void)stage;
#endif
}

Fm::FilePath local(const QString& path) {
    return Fm::FilePath::fromLocalPath(QFile::encodeName(path).constData());
}

void put(const QString& path, QByteArrayView data = "hello") {
    QFile file(path);
    check(file.open(QIODevice::NewOnly | QIODevice::WriteOnly) &&
              file.write(data.data(), data.size()) == data.size() && file.flush(),
          "create file");
}

// Keep dispatching Qt events while GLib observes files and async loads complete.
template <class Condition> void until(Condition done, const char* what, int timeout = 30000) {
    QDeadlineTimer deadline(timeout);
    QTimer watchdog;
    watchdog.setSingleShot(true);
    watchdog.start(timeout);
    while (!done()) {
        check(!deadline.hasExpired(), what);
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents);
    }
}

// Test both halves of the cross build. The desktop catalogs are produced by
// host lrelease, while the tools shipped to the user must run on Tunix too.
void translations(const QString& scratch) {
    QTranslator catalog;
    for (const auto* path : {"/usr/share/pcmanfm-qt/translations/pcmanfm-qt_de.qm",
                             "/usr/share/libfm-qt6/translations/libfm-qt_de.qm"})
        check(catalog.load(QString::fromLatin1(path)) && !catalog.isEmpty(),
              "installed translations");

    QTemporaryDir dir(scratch + "/linguist-XXXXXX");
    check(dir.isValid(), "translation scratch directory");
    const auto source = dir.filePath("files.ts");
    const auto compiled = dir.filePath("files.qm");
    const auto restored = dir.filePath("result.ts");
    put(source,
        R"(<TS version="2.1" language="de"><context><name>Files</name><message>)"
        R"(<source>Folder</source><translation>Ordner</translation></message></context></TS>)");
    check(!QProcess::execute("/usr/bin/lrelease-qt6", {source, "-qm", compiled}) &&
              catalog.load(compiled) && catalog.translate("Files", "Folder") == "Ordner",
          "compile translation on Tunix");
    check(!QProcess::execute("/usr/bin/lconvert-qt6", {"-i", compiled, "-o", restored}),
          "convert translation on Tunix");
    QFile result(restored);
    check(result.open(QIODevice::ReadOnly) &&
              result.readAll().contains("<translation>Ordner</translation>"),
          "translation round trip");
    puts("FILES PASS installed and native translations");
}

void inspectTheme() {
    auto icon = QIcon::fromTheme("folder");
    auto image = icon.pixmap(48, 48);
    check(QIcon::themeName() == "Papirus-Dark" && image.size() == QSize(48, 48), "folder icon");
    check(qApp->font().pixelSize() == 14, "platform theme");
}

void live(const QString& path) {
    auto folder = Fm::Folder::fromPath(local(path));
    Fm::FolderModel model;
    model.setFolder(folder);
    until([&] { return folder->isLoaded(); }, "initial load");
    check(folder->hasFileMonitor(), "directory subscription");
    const auto src = path + "/source";
    const auto dst = path + "/moved";
    put(src);
    until([&] { return !!folder->fileByName("source") && model.rowCount() == 1; }, "create");
    // The path stays the same through a replace while the underlying
    // FileInfo changes. The model has to expose the replacement object.
    QSaveFile replace(src);
    check(replace.open(QIODevice::WriteOnly) && replace.write("replaced") == 8 && replace.commit(),
          "replace");
    until(
        [&] {
            const auto info = folder->fileByName("source");
            return info && info->size() == 8 && model.rowCount() == 1;
        },
        "replacement metadata");
    check(model.fileInfoFromIndex(model.index(0, 0)) == folder->fileByName("source"),
          "replacement row identity");
    check(QFile::rename(src, dst), "rename");
    until([&] { return !folder->fileByName("source") && !!folder->fileByName("moved"); }, "move");
    check(QFile::remove(dst), "delete");
    until([&] { return model.rowCount() == 0; }, "remove");
    QImage test(300, 150, QImage::Format_RGB32);
    test.fill(QColor("#ea4644"));
    for (auto suffix : {"jpg", "png"}) {
        QString name = QString("test.%1").arg(suffix);
        check(test.save(path + "/" + name), "write image");
        until([&] { return !!folder->fileByName(name.toUtf8()); }, "observe image");
        Fm::FileInfoList images;
        images.push_back(folder->fileByName(name.toUtf8()));
        Fm::ThumbnailJob job(std::move(images), 128);
        job.run();
        check(job.results().size() == 1 && job.results()[0].width() == 128 &&
                  job.results()[0].pixelColor(12, 12).red() > 210,
              "thumbnail");
    }
    puts("FILES PASS live create move delete jpeg png");
}

void trash(const QString& path) {
    const auto file = path + "/return-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    put(file, "undo");
    Fm::TrashJob remove({local(file)});
    remove.run();
    check(!QFile::exists(file) && remove.unsupportedFiles().empty(), "trash file");
    auto folder = Fm::Folder::fromPath(Fm::FilePath::fromUri("trash:///"));
    until([&] { return folder->isLoaded(); }, "trash listing");
    for (auto& found : folder->files()) {
        if (found->displayName() != QFileInfo(file).fileName())
            continue;
        Fm::UntrashJob restore({found->path()});
        restore.run();
        QFile original(file);
        check(original.open(QIODevice::ReadOnly) && original.readAll() == "undo", "restore file");
        puts("FILES PASS trash restore");
        return;
    }
    check(false, "trashed item");
}

void copy(const QString& from, const QString& destination, bool cancel = false) {
    Fm::FileTransferJob job({local(from)}, local(destination));
    job.setAutoDelete(false);
    std::unique_ptr<QThread> worker(QThread::create([&] { job.run(); }));
    QObject::connect(
        &job, &Fm::Job::error, &job,
        [&](const Fm::GErrorPtr& error, auto, Fm::Job::ErrorAction& action) {
            if (!cancel)
                fprintf(stderr, "copy failed: %s\n", qPrintable(error.message()));
            action = Fm::Job::ErrorAction::ABORT;
        },
        Qt::DirectConnection);
    QTimer progress;
    uint64_t peak = 0;
    bool sent = false;
    QObject::connect(&progress, &QTimer::timeout, &job, [&] {
        Fm::FilePath file;
        uint64_t total, done;
        if (job.currentFileProgress(file, total, done) && done && done < total) {
            peak = qMax(peak, done);
            if (cancel && !sent) {
                sent = true;
                job.cancel();
            }
        }
    });
    progress.start(5);
    QElapsedTimer elapsed;
    elapsed.start();
    worker->start();
    until([&] { return worker->isFinished(); }, "copy worker", 180000);
    check(worker->wait() && sent == cancel && job.isCancelled() == cancel, "copy outcome");
    printf("FILES %s %s ms=%lld progress=%llu\n", cancel ? "cancel" : "copy",
           qPrintable(QFileInfo(from).fileName()), static_cast<long long>(elapsed.elapsed()),
           static_cast<unsigned long long>(peak));
}

constexpr int batchFiles = 4000;

void transfers(const QString& path, bool large) {
    QDir dir(path);
    check(dir.mkdir("batch") && dir.mkdir("to"), "copy directories");
    const int count = large ? batchFiles : 40;
    for (int i = 0; i < count; i++)
        put(path + "/batch/" + QString::number(i), QByteArray::number(i));
    copy(path + "/batch", path + "/to");
    for (int i = 0; i < count; i++) {
        QFile f(path + "/to/batch/" + QString::number(i));
        check(f.open(QIODevice::ReadOnly) && f.readAll() == QByteArray::number(i),
              "batch contents");
    }
    puts("FILES PASS copy batch");
    if (!large)
        return;

    // Cross the signed 32-bit boundary. Seed several known offsets and check
    // data and holes, not just the final length returned by stat.
    constexpr qint64 size = (2LL << 30) + 71;
    const qint64 offsets[] = {0, 1056801, size / 2, size - 7};
    const auto source = path + "/large";
    const auto dest = path + "/to/large";
    QFile file(source);
    check(file.open(QIODevice::NewOnly | QIODevice::WriteOnly), "copy source");
    for (auto pos : offsets)
        check(file.seek(pos) && file.write("payload") == 7, "seed copy");
    file.close();
    // A host filesystem can reflink a sparse file without reporting any
    // intermediate progress. Exercise in-flight cancellation on Tunix.
    if (tunixSession) {
        copy(source, path + "/to", true);
        check(file.size() == size && QFileInfo(dest).size() < size, "cancel stopped transfer");
        if (QFile::exists(dest))
            check(QFile::remove(dest), "remove partial copy");
    }
    copy(source, path + "/to");
    QFile result(dest);
    check(result.size() == size && result.open(QIODevice::ReadOnly), "copy length");
    for (auto pos : offsets)
        check(result.seek(pos) && result.read(7) == "payload", "verify markers");
    check(result.seek(size / 3) && result.read(8192) == QByteArray(8192, '\0'), "verify holes");
    puts(tunixSession ? "FILES PASS cancel and copy over 2 GiB" : "FILES PASS copy over 2 GiB");
}

class Listing : public Fm::ProxyFolderModel {
public:
    // Keep the postcondition independent of the locale and sort-key policy.
    void checkOrder() const {
        auto previous = mapToSource(index(0, 0));
        for (int row = 1; row < rowCount(); ++row) {
            const auto current = mapToSource(index(row, 0));
            check(current.isValid() && !lessThan(current, previous), "sorted projection");
            previous = current;
        }
    }
};

constexpr int catalogSize = 100000;

// Include the same Qt item view and delegate as an ordinary icon tab.
// Paint notifications measure GUI dispatch. They do not mean scanout.
class PaintProbe : public QObject {
public:
    QElapsedTimer timer;
    QAbstractItemView* view = nullptr;
    qint64 first = -1;
    int paints = 0;

    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::Paint && view->model()->rowCount()) {
            if (first < 0)
                first = timer.elapsed();
            ++paints;
        }
        return false;
    }
};

void browse(const QString& path) {
    Fm::FolderModel model;
    Fm::ProxyFolderModel proxy;
    proxy.setSourceModel(&model);
    proxy.sort(0);
    Fm::FolderView tab;
    tab.setModel(&proxy);
    tab.resize(800, 600);
    PaintProbe probe;
    probe.view = tab.childView();
    probe.view->viewport()->installEventFilter(&probe);
    QTimer heartbeat;
    qint64 previous = 0, gap = 0;
    auto tick = [&] {
        const auto now = probe.timer.elapsed();
        gap = qMax(gap, now - previous);
        previous = now;
    };
    QObject::connect(&heartbeat, &QTimer::timeout, &tab, tick);
    heartbeat.start(10);
    probe.timer.start();
    auto folder = Fm::Folder::fromPath(local(path + "/renamed"));
    model.setFolder(folder);
    tab.show();
    until([&] { return folder->isLoaded() && proxy.rowCount() == catalogSize; },
          "icon view enumeration", 120000);
    const auto ready = probe.timer.elapsed();
    const auto paints = probe.paints;
    const auto last = proxy.index(catalogSize - 1, 0);
    probe.view->scrollTo(last);
    probe.view->viewport()->update();
    until(
        [&] {
            return probe.paints > paints &&
                   probe.view->visualRect(last).intersects(probe.view->viewport()->rect());
        },
        "scroll to last item");
    tick();
    heartbeat.stop();
    printf(
        "FILES icons count=%d first_ms=%lld ready_ms=%lld end_ms=%lld gui_gap_ms=%lld paints=%d\n",
        catalogSize, (long long)probe.first, (long long)ready, (long long)probe.timer.elapsed(),
        (long long)gap, probe.paints);
    memory("icons");

    // Relayout must update both the painted cell and mouse hit testing,
    // even at the far end of the folder with an existing selection.
    probe.view->setCurrentIndex(last);
    const auto cell = probe.view->visualRect(last);
    tab.setIconSize(Fm::FolderView::IconMode, QSize(96, 96));
    probe.view->doItemsLayout();
    probe.view->scrollTo(last);
    const auto zoomed = probe.view->visualRect(last);
    const auto target = zoomed.intersected(probe.view->viewport()->rect());
    check(zoomed.height() > cell.height() && !target.isEmpty() &&
              probe.view->currentIndex() == last && probe.view->indexAt(target.center()) == last,
          "zoomed cell, hit target and selection");
}

// Time a warm name-only pass separately from GIO metadata and Qt collation.
void enumerateNames(const QString& base) {
    const auto path = QFile::encodeName(base + "/renamed");
    QElapsedTimer timer;
    timer.start();
    DIR* dir = opendir(path.constData());
    check(dir, "open benchmark directory");
    int count = 0;
    for (;;) {
        errno = 0;
        const auto* item = readdir(dir);
        if (!item) {
            check(!errno, "read benchmark directory");
            break;
        }
        if (item->d_name[0] != '.')
            ++count;
    }
    check(!closedir(dir) && count == catalogSize, "enumerate all names");
    printf("FILES names count=%d ms=%lld\n", count, (long long)timer.elapsed());
}

void catalog(const QString& path) {
    constexpr int entries = catalogSize;
    const QString before = path + "/catalog";
    const QString after = path + "/renamed";
    check(QDir().mkdir(before), "directory");
    QElapsedTimer elapsed;
    elapsed.start();
    // A permutation (coprime stride) keeps insertion-ordered filesystems
    // from accidentally feeding already clustered keys to the sorted view.
    for (int i = 0; i < entries; i++)
        put(before + "/" + QString::number((i * 61803LL) % entries) + ".txt", {});
    const auto create = elapsed.restart();
    check(QDir().rename(before, after), "directory rename");
    const auto rename = elapsed.nsecsElapsed() / 1000;
    elapsed.restart();
    qint64 last = 0, longest = 0, first = -1;
    QTimer heartbeat;
    auto tick = [&] {
        auto now = elapsed.elapsed();
        longest = qMax(longest, now - last);
        last = now;
    };
    QObject::connect(&heartbeat, &QTimer::timeout, qApp, tick);
    heartbeat.start(10);
    auto folder = Fm::Folder::fromPath(local(after));
    Fm::FolderModel model;
    model.setFolder(folder);
    // Observe the direct source signal both before and after the proxy.
    // This separates synchronous sort/merge time from delays waiting for
    // the worker, growing the source model or dispatching other events.
    qint64 inserted = 0, merged = 0, mergePeak = 0, insertStart = 0, insertPeak = 0;
    int batches = 0;
    QObject::connect(&model, &QAbstractItemModel::rowsAboutToBeInserted, &model,
                     [&] { insertStart = elapsed.nsecsElapsed(); });
    QPersistentModelIndex early;
    QString earlyName;
    QObject::connect(&model, &QAbstractItemModel::rowsInserted, &model, [&] {
        inserted = elapsed.nsecsElapsed();
        insertPeak = qMax(insertPeak, inserted - insertStart);
        ++batches;
        if (first < 0) {
            first = elapsed.elapsed();
            early = model.index(0, 0);
            earlyName = early.data().toString();
        }
    });
    Listing proxy;
    proxy.sort(0);
    proxy.setSourceModel(&model);
    proxy.rowCount();
    int ranges = 0;
    QPersistentModelIndex selected;
    QObject::connect(&proxy, &QAbstractItemModel::rowsInserted, &model, [&] {
        if (!ranges++)
            selected = proxy.mapFromSource(early);
    });
    QObject::connect(&model, &QAbstractItemModel::rowsInserted, &model, [&] {
        const auto duration = elapsed.nsecsElapsed() - inserted;
        merged += duration;
        mergePeak = qMax(mergePeak, duration);
    });
    until([&] { return folder->isLoaded() && proxy.rowCount() == entries; }, "directory load",
          120000);
    check(proxy.index(0, 0).data().toString() == "0.txt", "directory sort");
    check(first >= 0 && early.isValid() && !earlyName.isEmpty() &&
              early.data().toString() == earlyName,
          "persistent index across batches");
    tick();
    heartbeat.stop();
    printf(
        "FILES enumerate count=%d create_ms=%lld rename_us=%lld sorted_ms=%lld first_ms=%lld gui_gap_ms=%lld\n",
        entries, (long long)create, (long long)rename, (long long)elapsed.elapsed(),
        (long long)first, (long long)longest);
    printf(
        "FILES publish batches=%d proxy_ranges=%d insert_peak_us=%lld merge_total_us=%lld merge_peak_us=%lld\n",
        batches, ranges, (long long)(insertPeak / 1000), (long long)(merged / 1000),
        (long long)(mergePeak / 1000));
    memory("catalog");
    proxy.checkOrder();
    check(proxy.dynamicSortFilter() && selected == proxy.mapFromSource(early) &&
              selected.data().toString() == earlyName,
          "retain selection when ordering completes");
    check(QDir().mkdir(after + "/Added"), "directory after publication");
    until([&] { return proxy.rowCount() == entries + 1; }, "post-load update");
    check(proxy.index(0, 0).data().toString() == "Added" && selected.data().toString() == earlyName,
          "live changes stay sorted");
    check(QDir().rmdir(after + "/Added"), "remove added directory");
    until([&] { return proxy.rowCount() == entries; }, "post-load deletion");
}

// Switch away from a busy folder and back while batches are in flight.
// Joining and detaching a second view must not replay a published prefix.
// Run separately so cancellation does not distort the sorted listing time.
void navigate(const QString& path) {
    auto scanning = Fm::Folder::fromPath(local(path + "/renamed"));
    Fm::FolderModel first, second;
    first.setFolder(scanning);
    until([&] { return first.rowCount() > 0; }, "scan started");
    check(!scanning->isLoaded(), "streamed view");
    second.setFolder(scanning);
    Fm::ProxyFolderModel view;
    view.setSourceModel(&second);
    view.sort(0);
    check(first.rowCount() == second.rowCount(), "join published prefix");

    QPersistentModelIndex old = second.index(0, 0);
    QPersistentModelIndex choice = view.index(0, 0);
    check(choice.isValid(), "select while listing");
    scanning->reload();
    check(!old.isValid() && !choice.isValid() && !first.rowCount() && !second.rowCount(),
          "withdraw old rows");
    until([&] { return second.rowCount() > 0; }, "replacement started");
    check(first.rowCount() == second.rowCount(), "views agree after reload");

    QPointer<Fm::Folder> released = scanning.get();
    first.setFolder({});
    scanning.reset();
    auto small = Fm::Folder::fromPath(local(path + "/batch"));
    second.setFolder(small);
    until([&] { return small->isLoaded() && released.isNull(); }, "release in-flight model");
    check(second.rowCount() == batchFiles && !first.rowCount() && view.rowCount() == batchFiles &&
              view.dynamicSortFilter(),
          "no stale rows");
    puts("FILES PASS streamed navigation reload retire");
}

// Compare the same directory mutations with and without an open view.
// The producer's time separates filesystem cost from model catch-up.
constexpr int mutations = 1500;

void mutate(const QString& path) {
    for (int i = 0; i < mutations; ++i) {
        const auto src = path + "/" + QString::number(i);
        put(src);
        if (i % 2 == 0)
            check(QFile::remove(src), "churn delete");
    }
}

void churn(const QString& path) {
    auto folder = Fm::Folder::fromPath(local(path));
    Fm::FolderModel model;
    model.setFolder(folder);
    until([&] { return folder->isLoaded(); }, "initial churn");
    const int initial = model.rowCount();
    constexpr int count = mutations;
    int batches = 0;
    qint64 first = -1, producer = 0;
    QElapsedTimer elapsed;
    elapsed.start();
    QObject::connect(&model, &QAbstractItemModel::rowsInserted, &model, [&] {
        if (!batches++)
            first = elapsed.elapsed();
    });
    std::unique_ptr<QThread> writer(QThread::create([&] {
        mutate(path);
        producer = elapsed.elapsed();
    }));
    writer->start();
    // The number of visible rows can temporarily match the final count
    // with some creates and deletes still in flight. Check actual names.
    until(
        [&] {
            if (!writer->isFinished() || model.rowCount() != initial + count / 2)
                return false;
            for (int i = 0; i < count; i++)
                if (bool(folder->fileByName(QByteArray::number(i))) != (i % 2 != 0))
                    return false;
            return true;
        },
        "churn state");
    check(writer->wait(), "churn worker");
    printf("FILES PASS churn writes=%d ms=%lld producer_ms=%lld first_ms=%lld batches=%d\n", count,
           (long long)elapsed.elapsed(), (long long)producer, (long long)first, batches);
}

} // namespace

int main(int argc, char** argv) {
    setbuf(stdout, nullptr);
    QApplication app(argc, argv);
    Fm::LibFmQt fm;
    QTemporaryDir scratch(QDir::homePath() + "/files-probe-XXXXXX");
    check(scratch.isValid(), "scratch");
    app.processEvents();
    const bool large = app.arguments().contains("--benchmark");
    if (tunixSession) {
        inspectTheme();
        if (!large)
            translations(scratch.path());
        memory("initial");
        live(scratch.path());
        memory("thumbnails");
        trash(scratch.path());
    } else {
        check(large, "pass --benchmark for the Linux model reference");
    }
    if (large) {
        QTemporaryDir control(scratch.path() + "/unwatched-XXXXXX");
        check(control.isValid(), "unwatched directory");
        QElapsedTimer elapsed;
        elapsed.start();
        mutate(control.path());
        printf("FILES unwatched writes=%d ms=%lld\n", mutations, (long long)elapsed.elapsed());
    }
    check(QDir(scratch.path()).mkdir("churn"), "churn dir");
    churn(scratch.path() + "/churn");
    transfers(scratch.path(), large);
    if (large) {
        memory("before_catalog");
        catalog(scratch.path());
        memory("after_catalog");
        enumerateNames(scratch.path());
        browse(scratch.path());
        memory("after_icons");
        navigate(scratch.path());
    }
    puts("FILES PASS complete");
    return 0;
}

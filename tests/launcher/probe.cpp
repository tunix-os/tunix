// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Runs as an ordinary user in the disposable desktop fixture.
#include "calculate.hpp"
#include "results.hpp"
#include "match.hpp"
#include "process.hpp"
#include <fcntl.h>
#include <QtWidgets/QtWidgets>
#include <wayland-client.h>
#include <tunix/process_info.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace tunix::search;

void check(bool ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "LAUNCH FAIL %s errno=%d\n", what, errno);
        exit(1);
    }
}

void create(const QString& file, const QByteArray& contents) {
    QFile out(file);
    check(out.open(QFile::NewOnly | QFile::WriteOnly) && out.write(contents) == contents.size() &&
              out.flush(),
          "write fixture");
}

QString applicationsPath() {
    return QStandardPaths::writableLocation(QStandardPaths::ApplicationsLocation);
}

void checkSearch() {
    check(calculate(u"1920/16") == "120" && calculate(u"-2^2") == "-4" &&
              calculate(u"2^3^2") == "512" && calculate(u"(1--3) * 5 % 7") == "6" &&
              calculate(u"1e2 / 2") == "50" && calculate(u"1/0").isEmpty() &&
              calculate(u"1 2").isEmpty() && calculate(u"2**3").isEmpty() &&
              calculate(u"(1+2").isEmpty() && calculate(u"1/0)").isEmpty() &&
              calculate(u"9^9999999").isEmpty(),
          "calculator");
    check(calculate(QString(20000, '(') + "7" + QString(20000, ')')) == "7", "deep expression");
    check(!highlight("<img>&", "i", "green").contains("<img>") &&
              highlight("A&B", "", "").contains("&amp;"),
          "escaped titles");

    auto sample = std::make_shared<Catalog>();
    sample->entries = {{Kind::App, "Files", "File browser", "", "one", "explorer"},
                       {Kind::App, "Files 2", "", "", "two"},
                       {Kind::App, "Pinned", "", "", "three"},
                       {Kind::App, "Recent", "", "", "four"}};
    sample->order();
    Query q{{}, sample, {}, {}, {}, std::make_shared<std::atomic_bool>(false)};
    q.preferences.pins = {"three"};
    q.preferences.recent.insert("four", {42, 1});
    q.preferences.recent.insert("two", {21, 4000});
    auto query = [&](const QString& text) {
        q.text = text;
        return tunix::search::search(q);
    };
    auto first = [&](const QString& text, const QString& id) {
        auto result = query(text);
        check(!result.hits.isEmpty() && result.at(0).target == id, qPrintable("rank " + text));
    };
    auto home = query("");
    check(home.hits.size() == 4 && home.at(0).target == "three" && home.at(1).target == "four" &&
              home.at(2).target == "two",
          "empty ranking");
    first("files", "one");
    first("FiL", "two");
    first("Fls", "two");
    first("explorer", "one");
    first("reboot", "reboot");
    first("theme", "desktop");
    first(">  echo hello", "echo hello");
    q.preferences.disabled = {"commands", "calculator", "applications", "power", "settings"};
    for (const auto* input : {">echo x", "=4", "files", "reboot", "theme"})
        check(query(input).hits.empty(), "disabled provider");
    check(parentPath("~/work/a") == QDir::homePath() + "/work/" &&
              parentPath("/usr/../etc/") == "/usr/../etc/" && parentPath("hello").isEmpty(),
          "path resolution");
    q.preferences.disabled.clear();
    q.cancelled->store(true);
    check(query("files").hits.empty(), "obsolete query");
    puts("LAUNCH PASS matching arithmetic escaping preferences cancellation");
}

void setup() {
    checkSearch();
    // Deliberately create an inheritable descriptor, well beyond stdio.
    // Both catalog reads and actual activation use this preparation path.
    QProcess child;
    tunix::shell::prepareChild(child);
    const int fd = fcntl(STDOUT_FILENO, F_DUPFD, 512);
    check(fd >= 512, "create inherited descriptor");
    child.start("/usr/bin/launcher-probe", {"--check-fd", QString::number(fd)});
    check(child.waitForFinished() && child.exitStatus() == QProcess::NormalExit &&
              child.exitCode() == 0 && fcntl(fd, F_GETFD) >= 0,
          "child descriptor isolation");
    close(fd);
    puts("LAUNCH PASS child descriptor isolation");
    const auto base = applicationsPath();
    check(QDir().mkpath(base), "user desktop directory");
    create(base + "/scope.desktop",
           "[Desktop Entry]\nType=Application\nName=Scope Test\n"
           "Exec=/usr/bin/launcher-probe --client %c %%\nOnlyShowIn=TVVT;\n"
           "Actions=new-window;\nKeywords=fish;bubble;\n"
           "[Desktop Action new-window]\nName=Another instance\n"
           "Exec=/usr/bin/launcher-probe --new\n");
    const QByteArray privateApp("[Desktop Entry]\nType=Application\nName=Excluded\n"
                                "Exec=/usr/bin/launcher-probe --forbidden\n");
    create(base + "/no.desktop", privateApp + "NoDisplay=true\n");
    create(base + "/hide.desktop", privateApp + "Hidden=true\n");
    create(base + "/other.desktop", privateApp + "NotShowIn=TVVT;\n");
    create(base + "/missing.desktop", privateApp + "TryExec=/no/such/program\n");
    check(mkfifo(QFile::encodeName(base + "/pipe.desktop"), 0600) == 0, "desktop FIFO");
    auto apps = applications(std::make_shared<std::atomic_bool>(false));
    check(apps && apps->error.isEmpty(), "catalog");
    QSet<QString> names;
    for (const auto& app : apps->entries)
        names.insert(app.title);
    check(names.contains("Scope Test") && names.contains("Files") &&
              names.contains("TVVT Settings") && !names.contains("Excluded"),
          "XDG precedence and visibility");
    check(QFile::remove(base + "/pipe.desktop"), "retire desktop FIFO");
    puts("LAUNCH PASS desktop metadata visibility nonblocking");
}

// Publish all at once. A directory rename must invalidate an existing
// application index and install new watches before this scan is published.
void populate(int count) {
    auto base = applicationsPath();
    check(count > 0 && QDir().mkpath(base), "application directory");
    QTemporaryDir dir(QFileInfo(base).path() + "/list.XXXXXX");
    check(dir.isValid(), "temporary catalog directory");
    for (int i = 0; i < count; ++i) {
        const auto key = QByteArray::number(i).rightJustified(5, '0');
        create(dir.filePath("entry-" + key + ".desktop"),
               "[Desktop Entry]\nType=Application\nName=Specimen " + key +
                   "\nGenericName=Virtual application\nComment=Entry in a generated catalog\n"
                   "Icon=applications-utilities\nExec=/usr/bin/launcher-probe --bench " +
                   key + "\nKeywords=scale;fixture;benchmark;\n");
    }
    check(QDir().rename(dir.path(), base + "/batch"), "publish catalog");
    dir.setAutoRemove(false);
    printf("LAUNCH PASS populated %d\n", count);
}

void sample(int pid) {
    struct tunix_process_query_v2 query{};
    query.version = TU_PROCESS_INFO_VERSION_2;
    query.bytes = sizeof(query);
    query.pid = pid;
    check(pid > 0 && !tunix_process_query_v2(&query) && query.count == 1, "sample panel");
    const auto& row = query.records[0];
    check((row.base.valid & TU_PROCESS_RSS_VALID) != 0, "panel memory unavailable");
    printf("LAUNCH RSS pid=%d bytes=%llu threads=%u\n", pid, (unsigned long long)row.resident_bytes,
           row.base.threads);
}

int client(int argc, char** argv) {
    check(!getenv("WAYLAND_SOCKET"), "private socket escaped");
    QApplication application(argc, argv);
    auto* api = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
    check(api && api->display(), "no public display");
    auto* registry = wl_display_get_registry(api->display());
    bool forbidden = false;
    static const wl_registry_listener events = {
        [](void* data, wl_registry*, uint32_t, const char* name, uint32_t) {
            if (!strcmp(name, "tvvt_shell_v1") || !strcmp(name, "zwlr_layer_shell_v1"))
                *static_cast<bool*>(data) = true;
        },
        [](void*, wl_registry*, uint32_t) {}};
    check(registry && wl_registry_add_listener(registry, &events, &forbidden) == 0 &&
              wl_display_roundtrip(api->display()) >= 0 && !forbidden,
          "private global escaped");
    wl_registry_destroy(registry);
    if (!strcmp(argv[1], "--client"))
        check(argc == 4 && !strcmp(argv[2], "Scope Test") && !strcmp(argv[3], "%"),
              "desktop Exec field codes");
    QString mode = application.arguments().mid(1).join(' ');
    QFile log(QDir::homePath() + "/.launch-actions");
    check(log.open(QIODevice::WriteOnly | QIODevice::Append), "audit log");
    log.write("LAUNCH CLIENT " + mode.toUtf8() + "\n");
    log.close();
    QWidget window;
    window.setWindowTitle("Scope Test");
    window.setStyleSheet("background-color: #8449b8;");
    window.resize(420, 240);
    window.show();
    return application.exec();
}
}

int main(int argc, char** argv) {
    check(argc >= 2, "missing argument");
    if (!strcmp(argv[1], "--client") || !strcmp(argv[1], "--new") || !strcmp(argv[1], "--bench"))
        return client(argc, argv);
    if (argc == 3 && !strcmp(argv[1], "--check-fd")) {
        int fd = QString::fromLatin1(argv[2]).toInt();
        return fd >= 512 && fcntl(fd, F_GETFD) < 0 && errno == EBADF ? 0 : 1;
    }
    QCoreApplication app(argc, argv);
    if (!strcmp(argv[1], "--setup"))
        setup();
    else if (argc == 3 && !strcmp(argv[1], "--populate"))
        populate(QString::fromLocal8Bit(argv[2]).toInt());
    else if (argc == 3 && !strcmp(argv[1], "--rss"))
        sample(QString::fromLocal8Bit(argv[2]).toInt());
    else
        return 2;
    return 0;
}

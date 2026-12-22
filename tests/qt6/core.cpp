// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Exercise the same APIs a QML service model uses, without a display server.
#include <QtCore/QCoreApplication>
#include <QtCore/QDeadlineTimer>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QMutex>
#include <QtCore/QProcess>
#include <QtCore/QSemaphore>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>
#include <QtConcurrent/QtConcurrentRun>
#include <QtNetwork/QHostInfo>
#include <QtNetwork/QLocalServer>
#include <QtNetwork/QLocalSocket>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkInterface>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QSslConfiguration>
#include <QtNetwork/QSslKey>
#include <QtNetwork/QSslServer>
#include <QtNetwork/QSslSocket>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtNetwork/QUdpSocket>
#include <tunix/sync.h>
#include <chrono>
#include <cstdio>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr))                                                                               \
            qFatal("%s:%d: %s (errno %d)", __FILE__, __LINE__, #expr, errno);                      \
    } while (0)

// Pump actual socket notifiers and posted events. A blocking waitForReadyRead
// would only exercise the synchronous poll path.
template <class Predicate> static void await(Predicate done) {
    QTimer timeout;
    timeout.setSingleShot(true);
    timeout.start(4000);
    while (!done() && timeout.isActive())
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents);
    CHECK(done());
}

static void clocks() {
    // Qt deadlines and libc's private waits must agree on epoch as well as units.
    using namespace std::chrono;
    auto nativeNow = [] {
        timespec now;
        CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
        return seconds(now.tv_sec) + nanoseconds(now.tv_nsec);
    };
    const auto before = nativeNow();
    const auto value = steady_clock::now().time_since_epoch();
    CHECK(before <= value && value <= nativeNow());

    // Switching between an adaptive wait and the kernel must preserve the
    // predicate and absolute deadline, even for an already expired timer.
    uint32_t word = 1;
    const timespec past{-1, 0}, invalid{0, 1000000000};
    CHECK(tunix_wait32(&word, 0, nullptr, TUNIX_WAIT_LOCK) == EAGAIN);
    CHECK(tunix_wait32(&word, 0, &past, TUNIX_WAIT_EVENT) == EAGAIN);
    CHECK(tunix_wait32(&word, 1, &past, TUNIX_WAIT_EVENT) == ETIMEDOUT);
    CHECK(tunix_wait32(&word, 1, &invalid, TUNIX_WAIT_LOCK) == EINVAL);
    CHECK(tunix_wake32(&word, 1) == 0);
}

static void threads() {
    QSemaphore arrived, release;
    QMutex mutex;
    int count = 0;
    QThreadPool pool;
    pool.setMaxThreadCount(2);
    auto task = [&] {
        arrived.release();
        release.acquire();
        for (unsigned i = 0; i != 10000; ++i) {
            QMutexLocker lock(&mutex);
            ++count;
        }
        return QThread::currentThreadId();
    };
    auto one = QtConcurrent::run(&pool, task);
    auto two = QtConcurrent::run(&pool, task);
    CHECK(arrived.tryAcquire(2, 3000));
    QDeadlineTimer timeout(5, Qt::PreciseTimer);
    CHECK(!arrived.tryAcquire(1, timeout));
    CHECK(timeout.hasExpired());
    QElapsedTimer timer;
    timer.start();
    release.release(2);
    CHECK(one.result() != two.result());
    CHECK(count == 20000);
    printf("Qt workers count=%d ideal=%d native_waits=%llu mutex_us=%lld\n", count,
           QThread::idealThreadCount(), (unsigned long long)tunix_sync_usable_waits(),
           (long long)(timer.nsecsElapsed() / 1000));
    CHECK(tunix_sync_usable_waits() && QThread::idealThreadCount() > 0);
    CHECK(pool.waitForDone(3000));
}

static void processes() {
    QProcess child;
    child.start("/bin/sh", {"-c", "read line; echo got-$line; exit 17"});
    CHECK(child.write("tunix\n") == 6);
    child.closeWriteChannel();
    await([&] { return child.state() == QProcess::NotRunning; });
    CHECK(child.exitStatus() == QProcess::NormalExit && child.exitCode() == 17);
    CHECK(child.readAllStandardOutput() == "got-tunix\n");
    QTemporaryDir dir;
    CHECK(dir.isValid());
    QLocalServer server;
    const QString path = dir.filePath("channel");
    CHECK(server.listen(path));
    QLocalSocket client;
    client.connectToServer(path);
    await([&] {
        return server.hasPendingConnections() && client.state() == QLocalSocket::ConnectedState;
    });
    auto* peer = server.nextPendingConnection();
    CHECK(peer && client.write("unix") == 4);
    await([&] { return peer->bytesAvailable() >= 4; });
    CHECK(peer->readAll() == "unix");
    puts("Qt child channels and local IPC passed");
}

static void loopback(QHostAddress local) {
    QTcpServer server;
    CHECK(server.listen(local, 0));
    QTcpSocket client;
    client.connectToHost(local, server.serverPort());
    await([&] {
        return server.hasPendingConnections() && client.state() == QAbstractSocket::ConnectedState;
    });
    auto* peer = server.nextPendingConnection();
    QByteArray bytes(131072, 'x');
    CHECK(peer && client.write(bytes) == bytes.size());
    await([&] { return peer->bytesAvailable() == bytes.size(); });
    CHECK(peer->readAll() == bytes);
    QUdpSocket rx, tx;
    CHECK(rx.bind(local, 0));
    CHECK(tx.writeDatagram(bytes.first(257), local, rx.localPort()) == 257);
    await([&] { return rx.hasPendingDatagrams(); });
    CHECK(rx.pendingDatagramSize() == 257);
    QByteArray packet(512, ' ');
    CHECK(rx.readDatagram(packet.data(), packet.size()) == 257 &&
          packet.first(257) == bytes.first(257));
    printf("Qt %s stream and datagram passed\n", qPrintable(local.toString()));
}

// Use the same asynchronous client as QML. No host port, external network,
// checked-in private key, global trust-store modification or ignored errors.
static void https() {
    QTemporaryDir dir;
    CHECK(dir.isValid());
    QFile key(dir.filePath("key.pem"));
    QFile cert(dir.filePath("cert.pem"));
    CHECK(QProcess::execute("/usr/bin/openssl",
                            {"req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                             "-noenc", "-days", "1", "-subj", "/CN=localhost", "-addext",
                             "subjectAltName=DNS:localhost", "-keyout", key.fileName(), "-out",
                             cert.fileName()}) == 0);
    CHECK(key.open(QIODevice::ReadOnly) && cert.open(QIODevice::ReadOnly));
    QSslConfiguration service = QSslConfiguration::defaultConfiguration();
    service.setLocalCertificate(QSslCertificate(&cert));
    service.setPrivateKey(QSslKey(&key, QSsl::Ec));
    CHECK(!service.localCertificate().isNull() && !service.privateKey().isNull());
    QSslServer server;
    server.setSslConfiguration(service);
    CHECK(server.listen(QHostAddress::LocalHost, 0));

    QNetworkAccessManager client;
    QNetworkRequest request(QUrl(QString("https://127.0.0.1:%1/qt").arg(server.serverPort())));
    request.setPeerVerifyName("localhost");
    auto trust = QSslConfiguration::defaultConfiguration();
    trust.setCaCertificates({service.localCertificate()});
    request.setSslConfiguration(trust);
    auto* reply = client.get(request);
    await([&] { return server.hasPendingConnections() || reply->isFinished(); });
    if (reply->isFinished())
        qFatal("Qt TLS handshake failed: %s", qPrintable(reply->errorString()));
    auto* peer = qobject_cast<QSslSocket*>(server.nextPendingConnection());
    CHECK(peer && peer->isEncrypted());
    await([&] { return peer->peek(8192).contains("\r\n\r\n"); });
    CHECK(peer->readAll().startsWith("GET /qt HTTP/1."));
    const QByteArray response(
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\ntunix");
    CHECK(peer->write(response) == response.size());
    await([&] { return reply->isFinished(); });
    CHECK(reply->error() == QNetworkReply::NoError && reply->readAll() == "tunix");
    CHECK(reply->sslConfiguration().peerCertificate() == service.localCertificate());
    puts("Qt verified HTTPS loopback passed");
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    puts("Qt initializing");
    QCoreApplication application(argc, argv);
    printf("Qt release %s\n", qVersion());
    clocks();
    threads();
    processes();
    const auto interfaces = QNetworkInterface::allInterfaces();
    CHECK(!interfaces.isEmpty());
    for (const auto& link : interfaces)
        printf("Qt network link %d %s addresses=%lld\n", link.index(), qPrintable(link.name()),
               (long long)link.addressEntries().size());
    loopback(QHostAddress::LocalHost);
    loopback(QHostAddress::LocalHostIPv6);
    CHECK(QSslSocket::supportsSsl());
    printf("Qt TLS %s\n", qPrintable(QSslSocket::sslLibraryVersionString()));
    https();
    bool resolved = false;
    QHostInfo::lookupHost("localhost", &application, [&](const QHostInfo& info) {
        CHECK(info.error() == QHostInfo::NoError && !info.addresses().empty());
        resolved = true;
    });
    await([&] { return resolved; });
    QTimer::singleShot(10, &application, &QCoreApplication::quit);
    CHECK(application.exec() == 0);
    puts("Qt native runtime passed");
}

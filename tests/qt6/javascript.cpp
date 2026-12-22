// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Keep the private QV4 check in the fixture. Applications only use QJSEngine.
#include <QtCore/QCoreApplication>
#include <QtCore/QElapsedTimer>
#include <QtCore/QThread>
#include <QtQml/QJSEngine>
#include <QtQml/private/qjsvalue_p.h>
#include <QtQml/private/qv4function_p.h>
#include <QtQml/private/qv4functionobject_p.h>
#include <tunix/jit.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <cerrno>
#include <cstdio>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr))                                                                               \
            qFatal("%s:%d: %s (errno %d)", __FILE__, __LINE__, #expr, errno);                      \
    } while (0)

static bool shadowStack() {
    uint64_t status = 0;
    return !tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_SHSTK_STATUS, uintptr_t(&status), 0, 0, 0, 0) &&
           status == TU_SHSTK_ENABLED;
}

static void stackBounds() {
    pthread_attr_t attr;
    void* base;
    size_t bytes;
    CHECK(!pthread_getattr_np(pthread_self(), &attr));
    CHECK(!pthread_attr_getstack(&attr, &base, &bytes));
    CHECK(uintptr_t(&attr) >= uintptr_t(base) && uintptr_t(&attr) - uintptr_t(base) < bytes);
    CHECK(!pthread_attr_destroy(&attr));
    CHECK(shadowStack());
}

static void publication(const char* self) {
    CHECK(tunix_jit_available());
    CHECK(tunix_jit_allocate(0) == MAP_FAILED && errno == EINVAL);
    const size_t page = sysconf(_SC_PAGESIZE);
    auto* draft = static_cast<char*>(tunix_jit_allocate(2 * page));
    CHECK(draft != MAP_FAILED);
    draft[0] = 'a';
    CHECK(!mlock(draft, page));
    CHECK(tunix_jit_publish(draft, page) == -1 && errno == EINVAL);
    CHECK(mprotect(draft, page, PROT_EXEC | PROT_READ) == -1 && errno == EACCES);
    auto pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(tunix_jit_publish(draft, 2 * page) == -1 && errno == EINVAL);
        draft[0] = 'b';
        CHECK(tunix_jit_available() && !tunix_jit_disable());
        execl(self, self, "denied", nullptr);
        _exit(99);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        qFatal("child status %d", status);
    CHECK(draft[0] == 'a' && !tunix_jit_publish(draft, 2 * page));
    CHECK(!munlock(draft, page));
    CHECK(tunix_jit_publish(draft, 2 * page) == -1 && errno == EINVAL);
    CHECK(mprotect(draft, page, PROT_WRITE | PROT_READ) == -1 && errno == EACCES);
    CHECK(!munmap(draft, 2 * page));

    auto* split = static_cast<char*>(tunix_jit_allocate(2 * page));
    CHECK(split != MAP_FAILED && !munmap(split + page, page));
    CHECK(tunix_jit_publish(split, page) == -1 && errno == EINVAL);
    CHECK(!munmap(split, page));
    auto* ordinary =
        mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    CHECK(ordinary != MAP_FAILED && tunix_jit_publish(ordinary, page) == -1 && errno == EINVAL);
    CHECK(!munmap(ordinary, page));

    quint64 publish = 0;
    constexpr int rounds = 256;
    for (int i = 0; i < rounds; ++i) {
        void* p = tunix_jit_allocate(page);
        CHECK(p != MAP_FAILED);
        QElapsedTimer timer;
        timer.start();
        CHECK(!tunix_jit_publish(p, page));
        publish += timer.nsecsElapsed();
        CHECK(!munmap(p, page));
    }
    std::printf("Qt immutable publication %llu ns per page (%d batches)\n",
                static_cast<unsigned long long>(publish / rounds), rounds);
}

static const QV4::Function* compiled(const QJSValue& value) {
    auto* object = QJSValuePrivate::asManagedType<QV4::JavaScriptFunctionObject>(&value);
    CHECK(object && object->function());
    return object->function();
}

static volatile sig_atomic_t caught;

static void handler(int) {
    caught = 1;
}

static void engine(bool jit, bool measure, bool decline = false) {
    stackBounds();
    QJSEngine js;
    if (decline)
        CHECK(!tunix_jit_disable()); // Engine already chose JIT, allocation must now fail softly.
    auto f = js.evaluate(QStringLiteral(
        "(function compute(n) { let v = 0; for (let i=0; i<n; ++i) v=(v+i)|0; return v; })"));
    CHECK(f.isCallable());
    for (int i = 0; i < 12; ++i)
        CHECK(f.call({100}).toInt() == 4950);
    CHECK(bool(compiled(f)->jittedCode) == jit);
    if (decline)
        CHECK(compiled(f)->codeRef);
    if (!measure)
        return;
    QElapsedTimer timer;
    timer.start();
    qint64 check = 0;
    for (int i = 0; i < 128; ++i)
        check += f.call({10000}).toInt();
    CHECK(check == 128LL * 49995000);
    std::printf("Qt QV4 %s hot loop %lld ns\n", jit ? "JIT" : "interpreter",
                static_cast<long long>(timer.nsecsElapsed()));

    // Deliver a real signal during a nested call from generated code to Qt.
    QObject target;
    QJSEngine::setObjectOwnership(&target, QJSEngine::CppOwnership);
    js.globalObject().setProperty(QStringLiteral("native"), js.newQObject(&target));
    QObject::connect(&target, &QObject::objectNameChanged,
                     [&] { CHECK(shadowStack() && !raise(SIGUSR1)); });
    auto invoke =
        js.evaluate(QStringLiteral("(function invoke(n) { native.objectName = 'item' + n;"
                                   " if (!/^item[0-9]+$/.test(native.objectName)) return -1;"
                                   " if (n === 11) throw new Error('expected'); return n; })"));
    for (int i = 0; i < 16; ++i) {
        caught = 0;
        auto result = invoke.call({i});
        CHECK(caught && (i == 11 ? result.isError() : result.toInt() == i));
    }
    CHECK(bool(compiled(invoke)->jittedCode) == jit && shadowStack());
    js.collectGarbage();
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    QCoreApplication app(argc, argv);
    struct sigaction action{};
    action.sa_handler = handler;
    CHECK(!sigaction(SIGUSR1, &action, nullptr));
    if (argc == 2 && !strcmp(argv[1], "denied")) {
        CHECK(!tunix_jit_available());
        CHECK(tunix_jit_allocate(4096) == MAP_FAILED && errno == EACCES);
        engine(false, true);
        return 0;
    }
    if (qEnvironmentVariableIsSet("QV4_FORCE_INTERPRETER")) {
        engine(false, true);
        return 0;
    }
    publication(argv[0]);
    engine(true, true);
    QThread* compilers[4];
    for (auto& compiler : compilers) {
        compiler = QThread::create([] {
            for (int i = 0; i < 16; ++i)
                engine(true, false);
        });
        compiler->start();
    }
    for (auto* compiler : compilers) {
        CHECK(compiler->wait(20000));
        delete compiler;
    }
    engine(false, false, true);
    std::puts("Qt QV4 CET callbacks, signals, fallback and concurrent retirement passed");
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Packaged tools and shared codecs, executed in Tunix on a disposable ext2 root. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <sys/acl.h>
#include <pthread.h>
#include <time.h>
#include <zlib.h>
#include <bzlib.h>
#include <lzma.h>

static unsigned checks, executions;
static char output[32768];
#define CHECK(condition)                                                                           \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(condition)) {                                                                        \
            printf("Wave3 failure line=%u errno=%d: %s\n", __LINE__, errno, #condition);           \
            fflush(stdout);                                                                        \
            exit(73);                                                                              \
        }                                                                                          \
    } while (0)

/* Drain both diagnostics even when stdout is redirected to binary output. */
static int execute(const char* const args[], const char* input, const char* destination) {
    int channel[2];
    CHECK(!pipe2(channel, O_CLOEXEC));
    int out = destination ? open(destination, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
    CHECK(!destination || out >= 0);
    fflush(stdout);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(channel[0]);
        int in = open(input ? input : "/dev/null", O_RDONLY);
        if (in < 0 || dup2(in, 0) < 0 || dup2(out >= 0 ? out : channel[1], 1) < 0 ||
            dup2(channel[1], 2) < 0)
            _exit(125);
        close(in);
        close(channel[1]);
        if (out >= 0)
            close(out);
        execvp(args[0], (char* const*)args);
        dprintf(2, "exec %s failed errno=%d\n", args[0], errno);
        _exit(126);
    }
    close(channel[1]);
    if (out >= 0)
        close(out);
    size_t bytes = 0;
    char chunk[4096];
    for (;;) {
        ssize_t n = read(channel[0], chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR)
            continue;
        CHECK(n >= 0);
        if (!n)
            break;
        size_t keep =
            (size_t)n < sizeof(output) - 1 - bytes ? (size_t)n : sizeof(output) - 1 - bytes;
        memcpy(output + bytes, chunk, keep);
        bytes += keep;
    }
    close(channel[0]);
    output[bytes] = 0;
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status));
    ++executions;
    return WEXITSTATUS(status);
}

static void expect(const char* const args[], int status, const char* text) {
    int actual = execute(args, NULL, NULL);
    if (actual != status || (text && strcmp(text, output))) {
        printf("Wave3 unexpected: %s status=%d expected=%d output=[%s]\n", args[0], actual, status,
               output);
        fflush(stdout);
        exit(74);
    }
    ++checks;
}

#define RUN(name, status, text, ...)                                                               \
    do {                                                                                           \
        const char* const args[] = {"/usr/bin/" name, __VA_ARGS__, NULL};                          \
        expect(args, status, text);                                                                \
    } while (0)

static void save(const char* name, const void* data, size_t bytes) {
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && write(fd, data, bytes) == (ssize_t)bytes && !close(fd));
}

static void contents(const char* name, const char* data) {
    int fd = open(name, O_RDONLY);
    char buffer[256];
    CHECK(fd >= 0);
    ssize_t n = read(fd, buffer, sizeof(buffer));
    CHECK(n == (ssize_t)strlen(data) && !memcmp(buffer, data, n) && !close(fd));
}

static void compare_files(const char* a, const char* b) {
    int left = open(a, O_RDONLY), right = open(b, O_RDONLY);
    unsigned char x[16384], y[16384];
    CHECK(left >= 0 && right >= 0);
    for (;;) {
        ssize_t n = read(left, x, sizeof(x)), m = read(right, y, sizeof(y));
        CHECK(n >= 0 && n == m && !memcmp(x, y, n));
        if (!n)
            break;
    }
    CHECK(!close(left) && !close(right));
}

static void codecs(void) {
    enum { size = 65536, capacity = 131072 };

    unsigned char *source = malloc(size), *encoded = malloc(capacity), *decoded = malloc(size);
    CHECK(source && encoded && decoded);
    for (unsigned i = 0; i < size; ++i)
        source[i] = (i * 31u + i / 257u) % 251u;
    CHECK(!strcmp(zlibVersion(), ZLIB_VERSION));
    CHECK(!strcmp(lzma_version_string(), LZMA_VERSION_STRING));
    CHECK(strstr(BZ2_bzlibVersion(), "1.0.8"));
    uLongf compressed = capacity, plain = size;
    CHECK(compress2(encoded, &compressed, source, size, 1) == Z_OK);
    CHECK(uncompress(decoded, &plain, encoded, compressed) == Z_OK && plain == size &&
          !memcmp(source, decoded, size));
    encoded[compressed / 2] ^= 0x80;
    plain = size;
    CHECK(uncompress(decoded, &plain, encoded, compressed) != Z_OK);
    unsigned bz_bytes = capacity, bz_plain = size;
    CHECK(BZ2_bzBuffToBuffCompress((char*)encoded, &bz_bytes, (char*)source, size, 1, 0, 30) ==
          BZ_OK);
    CHECK(BZ2_bzBuffToBuffDecompress((char*)decoded, &bz_plain, (char*)encoded, bz_bytes, 0, 0) ==
              BZ_OK &&
          bz_plain == size && !memcmp(source, decoded, size));
    size_t encoded_bytes = 0, in = 0, out = 0;
    CHECK(lzma_easy_buffer_encode(1, LZMA_CHECK_CRC64, NULL, source, size, encoded, &encoded_bytes,
                                  capacity) == LZMA_OK);
    uint64_t limit = 64u << 20;
    CHECK(lzma_stream_buffer_decode(&limit, 0, NULL, encoded, &in, encoded_bytes, decoded, &out,
                                    size) == LZMA_OK &&
          in == encoded_bytes && out == size && !memcmp(source, decoded, size));
    encoded[encoded_bytes / 2] ^= 0x80;
    limit = 64u << 20;
    in = out = 0;
    CHECK(lzma_stream_buffer_decode(&limit, 0, NULL, encoded, &in, encoded_bytes, decoded, &out,
                                    size) != LZMA_OK);
    free(source);
    free(encoded);
    free(decoded);
    puts("Wave3 shared zlib/libbz2/liblzma round trips and corruption checks passed");
}

static int close_status;
static unsigned close_done;

static void* close_writer(void* file) {
    close_status = pclose(file);
    __atomic_store_n(&close_done, 1u, __ATOMIC_RELEASE);
    return NULL;
}

static void* pipeline_worker(void* unused) {
    (void)unused;
    for (unsigned i = 0; i < 8; ++i) {
        FILE* file = popen("printf worker", "re");
        char value[16];
        if (!file || fread(value, 1, sizeof(value), file) != 6 || memcmp(value, "worker", 6) ||
            pclose(file))
            return (void*)1;
    }
    return NULL;
}

static void pipelines(void) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            if (!mode)
                execlp("sh", "sh", "-c", "exit 19", (char*)NULL);
            else {
                char* environment[] = {"WAVE3_EXEC=present", NULL};
                execle("/bin/sh", "sh", "-c", "test \"$WAVE3_EXEC\" = present", (char*)NULL,
                       environment);
            }
            _exit(99);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
              WEXITSTATUS(status) == (mode ? 0 : 19));
    }
    FILE* file = popen("printf 'native pipe'", "r");
    char text[32];
    CHECK(file && !(fcntl(fileno(file), F_GETFD) & FD_CLOEXEC));
    CHECK(fread(text, 1, sizeof(text), file) == 11 && !memcmp(text, "native pipe", 11));
    CHECK(!pclose(file));
    file = popen("cat > pipeline-output", "we");
    CHECK(file && (fcntl(fileno(file), F_GETFD) & FD_CLOEXEC) &&
          fputs("pipeline bytes", file) >= 0 && !pclose(file));
    contents("pipeline-output", "pipeline bytes");
    CHECK(!unlink("pipeline-output"));
    file = popen("exit 17", "r");
    CHECK(file);
    int status = pclose(file);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 17);

    FILE* writer = popen("cat > /dev/null", "w");
    FILE* reader = popen("while [ ! -f release ]; do sleep 0.01; done; printf released", "r");
    CHECK(writer && reader);
    pthread_t closer;
    CHECK(!pthread_create(&closer, NULL, close_writer, writer));
    for (unsigned i = 0; i < 1000 && !__atomic_load_n(&close_done, __ATOMIC_ACQUIRE); ++i)
        usleep(1000);
    unsigned independent = __atomic_load_n(&close_done, __ATOMIC_ACQUIRE);
    save("release", "", 0);
    CHECK(!pthread_join(closer, NULL) && !close_status && independent);
    CHECK(fread(text, 1, sizeof(text), reader) == 8 && !memcmp(text, "released", 8) &&
          !pclose(reader));
    CHECK(!unlink("release"));

    file = popen("printf inherited", "r");
    CHECK(file);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child)
        _exit(pclose(file) == -1 && errno == ECHILD ? 0 : 85);
    CHECK(waitpid(child, &status, 0) == child && !status);
    CHECK(fread(text, 1, sizeof(text), file) == 9 && !memcmp(text, "inherited", 9) &&
          !pclose(file));

    pthread_t workers[4];
    for (unsigned i = 0; i < 4; ++i)
        CHECK(!pthread_create(&workers[i], NULL, pipeline_worker, NULL));
    for (unsigned i = 0; i < 4; ++i) {
        void* result;
        CHECK(!pthread_join(workers[i], &result) && !result);
    }
    // Exercise pipe FDs colliding with the destination standard descriptor.
    for (unsigned writing = 0; writing < 2; ++writing) {
        child = fork();
        CHECK(child >= 0);
        if (!child) {
            close(writing ? 0 : 1);
            file = popen(writing ? "cat > /dev/null" : "printf collide", writing ? "w" : "r");
            if (!file)
                _exit(86);
            int okay = writing
                           ? fputs("collide", file) >= 0
                           : fread(text, 1, sizeof(text), file) == 7 && !memcmp(text, "collide", 7);
            _exit(okay && !pclose(file) ? 0 : 87);
        }
        CHECK(waitpid(child, &status, 0) == child && !status);
    }
    puts("Wave3 popen ownership, prior-stream closure, concurrent fork and FD collisions passed");
}

static void text_tools(void) {
    save("text", "alpha\nbeta\nAlpha\n", 17);
    RUN("grep", 0, "alpha\nAlpha\n", "-i", "^alpha$", "text");
    RUN("grep", 0, "alpha\nAlpha\n", "-E", "^(alpha|Alpha)$", "text");
    RUN("grep", 1, "", "-F", "absent", "text");
    RUN("grep", 2, NULL, "[", "text");
    RUN("sed", 0, "ALPHA\nbeta\nAlpha\n", "s/^alpha$/ALPHA/", "text");
    RUN("sed", 0, "beta\n", "-n", "2p", "text");
    RUN("sed", 0, "", "-i.bak", "s/beta/BETA/", "text");
    contents("text", "alpha\nBETA\nAlpha\n");
    contents("text.bak", "alpha\nbeta\nAlpha\n");
    RUN("cmp", 0, "", "text", "text");
    RUN("cmp", 1, NULL, "text", "text.bak");
    RUN("diff", 0, "", "text", "text");
    RUN("diff", 1, "2c2\n< BETA\n---\n> beta\n", "text", "text.bak");
    RUN("diff3", 0, "", "text", "text", "text");
    RUN("sdiff", 0, "", "-s", "text", "text");
    RUN("which", 0, "/usr/bin/tar\n", "tar");
    RUN("which", 1, NULL, "wave3-nonexistent-command");
    RUN("find", 0, NULL, ".", "-maxdepth", "1", "-name", "text*", "-printf", "%f\n");
    CHECK(!strcmp(output, "text\ntext.bak\n") || !strcmp(output, "text.bak\ntext\n"));
    const char* const xargs[] = {"/usr/bin/xargs", "-n", "1", "/usr/bin/printf", "[%s]", NULL};
    save("arguments", "one\ntwo words\n", 14);
    CHECK(!execute(xargs, "arguments", NULL) && !strcmp(output, "[one][two][words]"));
    RUN("find", 0, "text\n", "text", "-mmin", "-1.5", "-print");
    RUN("find", 0, "<text>", "text", "-exec", "/usr/bin/printf", "<%s>", "{}", ";");
    const char nul_arguments[] = "one\0two words\0";
    save("arguments", nul_arguments, sizeof(nul_arguments) - 1);
    const char* const nul_args[] = {"/usr/bin/xargs", "-0", "/usr/bin/printf", "[%s]", NULL};
    CHECK(!execute(nul_args, "arguments", NULL) && !strcmp(output, "[one][two words]"));
    RUN("rm", 0, "", "text", "text.bak", "arguments");
    puts("Wave3 GNU regex, editing, comparisons, search and argument batching passed");
}

static void compression(void) {
    unsigned char* block = malloc(65536);
    CHECK(block);
    for (unsigned i = 0; i < 65536; ++i)
        block[i] = (i * 31u + i / 257u) % 251u;
    int fd = open("binary", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    for (unsigned i = 0; i < 128; ++i)
        CHECK(write(fd, block, 65536) == 65536);
    CHECK(!close(fd));
    free(block);
    const char* names[] = {"gzip", "bzip2", "xz"};
    const char* extensions[] = {"gz", "bz2", "xz"};
    for (unsigned i = 0; i < 3; ++i) {
        char program[128], compressed[128];
        snprintf(program, sizeof(program), "/usr/bin/%s", names[i]);
        snprintf(compressed, sizeof(compressed), "binary.%s", extensions[i]);
        const char* const encode[] = {program, "-1", "-c", "binary", NULL};
        const char* const decode[] = {program, "-d", "-c", compressed, NULL};
        CHECK(!execute(encode, NULL, compressed));
        CHECK(!execute(decode, NULL, "decoded"));
        compare_files("binary", "decoded");
        const char* const integrity[] = {program, "-t", compressed, NULL};
        CHECK(!execute(integrity, NULL, NULL));
        fd = open(compressed, O_WRONLY);
        CHECK(fd >= 0 && pwrite(fd, "corrupt", 7, 0) == 7 && !close(fd));
        CHECK(execute(integrity, NULL, NULL) != 0);
        CHECK(!unlink(compressed) && !unlink("decoded"));
    }
    const char* const threaded[] = {"/usr/bin/xz", "-1",     "-T2", "--block-size=1MiB",
                                    "-c",          "binary", NULL};
    const char* const decode[] = {"/usr/bin/xz", "-d", "-T2", "-c", "threaded.xz", NULL};
    CHECK(!execute(threaded, NULL, "threaded.xz") && !execute(decode, NULL, "decoded"));
    compare_files("binary", "decoded");
    CHECK(!unlink("threaded.xz") && !unlink("decoded"));
    save("wrapper-text", "wrapper text\n", 13);
    const char* cats[] = {"zcat", "bzcat", "xzcat"};
    for (unsigned i = 0; i < 3; ++i) {
        char program[128], stream[64], alias[128];
        snprintf(program, sizeof(program), "/usr/bin/%s", names[i]);
        snprintf(alias, sizeof(alias), "/usr/bin/%s", cats[i]);
        snprintf(stream, sizeof(stream), "wrapper.%s", extensions[i]);
        const char* const encode[] = {program, "-c", "wrapper-text", NULL};
        CHECK(!execute(encode, NULL, stream));
        const char* const cat[] = {alias, stream, NULL};
        expect(cat, 0, "wrapper text\n");
        if (i != 1) {
            if (!i)
                RUN("zgrep", 0, "wrapper text\n", "wrapper", "wrapper.gz");
            snprintf(alias, sizeof(alias), "/usr/bin/%scmp", i ? "xz" : "z");
            const char* const compare[] = {alias, stream, stream, NULL};
            expect(compare, 0, "");
        }
    }
    RUN("xzgrep", 0, "wrapper text\n", "wrapper", "wrapper.xz");
    RUN("zdiff", 0, "", "wrapper.gz", "wrapper.gz");
    RUN("xzdiff", 0, "", "wrapper.xz", "wrapper.xz");
    RUN("rm", 0, "", "wrapper-text", "wrapper.gz", "wrapper.bz2", "wrapper.xz");
    puts("Wave3 binary 8-MiB codecs, threaded xz, aliases and search/comparison scripts passed");
}

static void checkpoint_signal(void) {
    int channel[2];
    CHECK(!pipe2(channel, O_CLOEXEC));
    save("checkpoint-input", "checkpoint\n", 11);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(channel[0]);
        if (dup2(channel[1], STDERR_FILENO) < 0)
            _exit(125);
        close(channel[1]);
        execl("/usr/bin/tar", "tar", "--checkpoint=1", "--checkpoint-action=echo=tunix-ready",
              "--checkpoint-action=wait=USR1", "-cf", "checkpoint.tar", "checkpoint-input",
              (char*)NULL);
        _exit(126);
    }
    CHECK(!close(channel[1]));
    char record[64];
    size_t used = 0;
    unsigned seen = 0;
    for (;;) {
        struct pollfd pending = {channel[0], POLLIN, 0};
        CHECK(poll(&pending, 1, 3000) == 1);
        char byte;
        const ssize_t n = read(channel[0], &byte, 1);
        CHECK(n >= 0);
        if (!n)
            break;
        CHECK(used + 1 < sizeof(record));
        record[used++] = byte;
        if (byte == '\n') {
            record[used] = '\0';
            CHECK(strstr(record, "tunix-ready") && !kill(child, SIGUSR1));
            used = 0;
            ++seen;
        }
    }
    int status;
    CHECK(!close(channel[0]) && waitpid(child, &status, 0) == child && !status && seen);
    RUN("tar", 0, "checkpoint-input\n", "-tf", "checkpoint.tar");
    CHECK(!unlink("checkpoint.tar") && !unlink("checkpoint-input"));
}

static void archives(void) {
    checkpoint_signal();
    CHECK(!mkdir("source", 0750) && !mkdir("source/sub", 0700));
    save("source/sub/space file", "archive payload\n", 16);
    CHECK(!chmod("source/sub/space file", 0640));
    const struct timespec times[] = {{1577934245, 0}, {1577934245, 0}};
    CHECK(!utimensat(AT_FDCWD, "source/sub/space file", times, 0));
    CHECK(!link("source/sub/space file", "source/hard") &&
          !symlink("sub/space file", "source/soft"));
    CHECK(!link("binary", "source/binary"));
    const char* flags[] = {"-cf", "-czf", "-cjf", "-cJf"};
    const char* names[] = {"archive.tar", "archive.tar.gz", "archive.tar.bz2", "archive.tar.xz"};
    for (unsigned i = 0; i < 4; ++i) {
        char destination[32], file[128], hard[128], soft[128];
        snprintf(destination, sizeof(destination), "unpack-%u", i);
        CHECK(!mkdir(destination, 0700));
        RUN("tar", 0, "", "--format=pax", "--sort=name", flags[i], names[i], "source");
        RUN("tar", 0, "", "-xf", names[i], "-C", destination);
        snprintf(file, sizeof(file), "%s/source/sub/space file", destination);
        snprintf(hard, sizeof(hard), "%s/source/hard", destination);
        snprintf(soft, sizeof(soft), "%s/source/soft", destination);
        contents(file, "archive payload\n");
        struct stat a, b;
        CHECK(!stat(file, &a) && !stat(hard, &b) && a.st_ino == b.st_ino &&
              (a.st_mode & 0777) == 0640 && a.st_mtim.tv_sec == times[0].tv_sec);
        char link[64];
        CHECK(readlink(soft, link, sizeof(link)) == 14 && !memcmp(link, "sub/space file", 14));
        snprintf(file, sizeof(file), "%s/source/binary", destination);
        compare_files("binary", file);
        RUN("rm", 0, "", "-r", destination);
    }
    acl_t acl = acl_from_text("user::rw-,user:1000:r--,group::r--,mask::r--,other::---");
    CHECK(acl && !acl_set_file("source/sub/space file", ACL_TYPE_ACCESS, acl) && !acl_free(acl));
    RUN("tar", 0, "", "--acls", "--format=pax", "-cf", "acl.tar", "source");
    CHECK(!mkdir("acl-unpack", 0700));
    RUN("tar", 0, "", "--acls", "-xf", "acl.tar", "-C", "acl-unpack");
    acl_t expected_acl = acl_get_file("source/sub/space file", ACL_TYPE_ACCESS);
    acl_t copied_acl = acl_get_file("acl-unpack/source/sub/space file", ACL_TYPE_ACCESS);
    CHECK(expected_acl && copied_acl);
    char* expected_text = acl_to_text(expected_acl, NULL);
    char* copied_text = acl_to_text(copied_acl, NULL);
    CHECK(expected_text && copied_text && !strcmp(expected_text, copied_text));
    CHECK(!acl_free(expected_text) && !acl_free(copied_text) && !acl_free(expected_acl) &&
          !acl_free(copied_acl));
    RUN("rm", 0, "", "-r", "acl-unpack", "acl.tar");
    RUN("tar", 0, NULL, "-tf", "archive.tar");
    RUN("tar", 0, "", "-df", "archive.tar");
    save("truncated.tar", "not an archive", 14);
    RUN("tar", 2, NULL, "-tf", "truncated.tar");
    RUN("rm", 0, "", "-r", "source", "binary", "truncated.tar");
    puts("Wave3 pax archives, metadata, hard/symbolic links and external codec pipelines passed");
}

static void imported_archives(void) {
    const char* names[] = {"host.tar", "host.tar.gz", "host.tar.bz2", "host.tar.xz"};
    for (unsigned i = 0; i < 4; ++i) {
        char path[128];
        snprintf(path, sizeof(path), "/usr/share/wave3-tests/%s", names[i]);
        CHECK(!mkdir("import", 0700));
        RUN("tar", 0, "", "-xf", path, "-C", "import");
        compare_files("/usr/share/wave3-tests/reference", "import/host source/sub/space file");
        struct stat a, b;
        CHECK(!stat("import/host source/sub/space file", &a) &&
              !stat("import/host source/hard", &b) && a.st_ino == b.st_ino &&
              (a.st_mode & 0777) == 0640 && a.st_mtim.tv_sec == 1577934245);
        RUN("rm", 0, "", "-r", "import");
    }
    puts("Wave3 Linux-created plain/gzip/bzip2/xz archive interoperability passed");
}

int main(void) {
    CHECK(UTIME_NOW == TU_UTIME_NOW && UTIME_OMIT == TU_UTIME_OMIT);
    CHECK(!setenv("PATH", "/usr/bin:/bin", 1) && !setenv("LC_ALL", "C", 1) &&
          !setenv("TZ", "UTC0", 1));
    CHECK(!mkdir("/home/wave3-test", 0700) && !chdir("/home/wave3-test"));
    const char* programs[] = {"gzip",  "tar",   "grep", "sed",   "cmp",   "diff",
                              "diff3", "sdiff", "find", "xargs", "which", "xz"};
    for (unsigned i = 0; i < sizeof(programs) / sizeof(*programs); ++i) {
        char path[128];
        snprintf(path, sizeof(path), "/usr/bin/%s", programs[i]);
        const char* const version[] = {path, "--version", NULL};
        CHECK(!execute(version, NULL, NULL) && *output);
    }
    codecs();
    pipelines();
    text_tools();
    compression();
    archives();
    imported_archives();
    // The verifier reads persistent bytes after an abrupt VM stop. Make that
    // an explicit test synchronization point, not a production per-edit policy.
    const char* saved[] = {"archive.tar", "archive.tar.gz", "archive.tar.bz2", "archive.tar.xz",
                           "."};
    for (unsigned i = 0; i < 5; ++i) {
        int fd = open(saved[i], O_RDONLY | (i == 4 ? O_DIRECTORY : 0));
        CHECK(fd >= 0 && !fsync(fd) && !close(fd));
    }
    // Keep only the four archives for independent Linux-host decoding.
    printf("Wave3 native utility suite passed: checks=%u executions=%u\n", checks, executions);
    return 0;
}

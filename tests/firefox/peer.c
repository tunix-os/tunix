// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// The isolated guest never contacts a real site. OpenSSL acts as an
// independent peer and only whitelisted resources can be served.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void reply(SSL* stream) {
    char request[4096];
    size_t used = 0;
    while (used + 1 < sizeof(request)) {
        int count = SSL_read(stream, request + used, sizeof(request) - 1 - used);
        if (count <= 0)
            return;
        used += count;
        request[used] = 0;
        if (strstr(request, "\r\n\r\n"))
            break;
    }
    const char* path = NULL;
    if (!strncmp(request, "GET /proof.html ", 16))
        path = "proof.html";
    else if (!strncmp(request, "GET /allowed.js ", 16))
        path = "allowed.js";
    else if (!strncmp(request, "GET /adserver.js ", 17))
        path = "adserver.js";
    if (!path) {
        const char missing[] =
            "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        SSL_write(stream, missing, sizeof(missing) - 1);
        return;
    }
    printf("Firefox peer %s %s\n", SSL_get_version(stream), path);
    fflush(stdout);
    FILE* file = fopen(path, "r");
    if (file && !fseek(file, 0, SEEK_END)) {
        char body[2048];
        long size = ftell(file);
        if (size < 0 || fseek(file, 0, SEEK_SET)) {
            fclose(file);
            return;
        }
        int length =
            snprintf(request, sizeof(request),
                     "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
                     "Cache-Control: no-store\r\nContent-Length: %ld\r\nConnection: close\r\n\r\n",
                     strstr(path, ".js") ? "application/javascript" : "text/html", size);
        if (SSL_write(stream, request, length) == length) {
            int count;
            while ((count = fread(body, 1, sizeof(body), file)) > 0)
                if (SSL_write(stream, body, count) != count)
                    break;
        }
    }
    if (file)
        fclose(file);
}

static void* serve(void* arg) {
    SSL* stream = arg;

    int client = SSL_get_fd(stream);
    if (SSL_accept(stream) == 1) {
        reply(stream);
        SSL_shutdown(stream);
    } else if (ERR_GET_REASON(ERR_peek_last_error()) == SSL_R_TLSV1_ALERT_UNKNOWN_CA) {
        puts("Firefox peer received unknown CA alert");
        FILE* result = fopen("rejected", "w");
        if (!result || fclose(result))
            _exit(1);
        ERR_clear_error();
    } else {
        ERR_print_errors_fp(stderr);
    }
    SSL_free(stream);
    close(client);
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(8443)};
    int server = socket(AF_INET, SOCK_STREAM, 0);
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx || !SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) ||
        !SSL_CTX_use_certificate_file(ctx, "/usr/share/firefox-test/site.crt", SSL_FILETYPE_PEM) ||
        !SSL_CTX_use_PrivateKey_file(ctx, "/usr/share/firefox-test/site.key", SSL_FILETYPE_PEM) ||
        server < 0 || bind(server, (struct sockaddr*)&addr, sizeof(addr)) ||
        listen(server, SOMAXCONN)) {
        ERR_print_errors_fp(stderr);
        perror("TLS peer");
        return 1;
    }
    alarm(180);
    for (;;) {
        int client = accept(server, NULL, NULL);
        if (client < 0)
            return 1;
        // A speculative browser connection cannot hold up another request.
        SSL* stream = SSL_new(ctx);
        pthread_t thread;
        if (!stream || !SSL_set_fd(stream, client) ||
            pthread_create(&thread, NULL, serve, stream) || pthread_detach(thread))
            return 1;
    }
}

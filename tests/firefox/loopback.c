// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Exercise the browser's network worker on an isolated guest. Use a stable
// origin for a single run, and require both an HTTP cookie and DOM storage
// from the previous browser process. A stale PNG cannot satisfy this test.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0 || bind(server, (struct sockaddr*)&addr, len) || listen(server, SOMAXCONN) ||
        getsockname(server, (struct sockaddr*)&addr, &len)) {
        perror("loopback server");
        return 1;
    }
    // Stdout is the fixture's readiness/completion pipe. Publish the port
    // only once the listener is ready and keep diagnostics on stderr.
    if (printf("%d\n", ntohs(addr.sin_port)) < 0 || fflush(stdout)) {
        perror("readiness pipe");
        return 1;
    }
    alarm(90);
    int visits = 0;
    while (visits < 2) {
        int client = accept(server, NULL, NULL);
        if (client < 0) {
            perror("accept");
            return 1;
        }
        FILE* input = fdopen(dup(client), "r");
        char* line = NULL;
        size_t capacity = 0;
        if (!input || getline(&line, &capacity, input) < 0) {
            if (input)
                fclose(input);
            free(line);
            close(client);
            continue;
        }
        int page = !strncmp(line, "GET /probe ", 11), cookie = 0;
        while (getline(&line, &capacity, input) > 0 && strcmp(line, "\r\n")) {
            if (strstr(line, "tunix=first"))
                cookie = 1;
        }
        free(line);
        fclose(input);
        if (page) {
            fprintf(stderr, "Firefox loopback visit=%d cookie=%d\n", visits, cookie);
            if (cookie != visits)
                return 1;
            dprintf(client,
                    "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nCache-Control: no-store\r\n"
                    "Set-Cookie: tunix=first; Max-Age=300; SameSite=Strict\r\n"
                    "Connection: close\r\n\r\n"
                    "<!doctype html><body style='margin:0;background:#254277'><canvas></canvas>"
                    "<script>const c=document.querySelector('canvas').getContext('2d');"
                    "if (+(localStorage.runs||0)===%d) {c.fillStyle='#60c280';"
                    "c.fillRect(0,0,100,100);} localStorage.runs=1;</script>",
                    visits++);
        } else {
            dprintf(client,
                    "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        }
        close(client);
    }
    puts("complete");
    return 0;
}

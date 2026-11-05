/* Small native peer application for TCP interoperability, not protocol code.
 * The tested OS supplies its own sockets, TCP, IP and Ethernet implementation. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* FreeBSD getty revokes descriptors opened before login startup. Reopen the
 * serial device for each evidence record rather than retaining /dev/console. */
static void report(const char *message) {
#ifdef __FreeBSD__
    int fd = open("/dev/ttyu0", O_WRONLY | O_NOCTTY);
#else
    int fd = dup(STDOUT_FILENO);
#endif
    if (fd < 0) exit(1);
    size_t length = strlen(message);
    if (write(fd, message, length) != (ssize_t)length) exit(1);
    close(fd);
}

static void fail(const char *operation) {
    perror(operation);
    exit(1);
}

static void serve(unsigned link, unsigned count) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) fail("socket");
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
#ifdef __FreeBSD__
    address.sin_len = sizeof(address);
#endif
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(0x0a000b02 + link * 256);
    address.sin_port = htons(9001);
    int reuse = 1;
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) ||
        bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 8))
        fail("listen");
    char record[128];
    snprintf(record, sizeof(record), "tcp-os-peer: ready link=%u\n", link);
    report(record);
    for (unsigned round = 0; round < count; ++round) {
        int connection = accept(listener, NULL, NULL);
        if (connection < 0) fail("accept");
        unsigned char data[6001];
        size_t used = 0;
        for (;;) {
            ssize_t size = read(connection, data + used, sizeof(data) - used);
            if (size < 0) fail("read");
            if (!size) break;
            used += (size_t)size;
            if (used > 6000) fail("stream bound");
        }
        if (used != 6000) fail("stream length");
        for (size_t i = 0; i < used; ++i)
            if (data[i] != i % 251) fail("stream data");
        size_t sent = 0;
        while (sent < used) {
            ssize_t size = write(connection, data + sent, used - sent);
            if (size <= 0) fail("write");
            sent += (size_t)size;
        }
        if (shutdown(connection, SHUT_WR) || close(connection)) fail("close");
        snprintf(record, sizeof(record), "tcp-os-peer: complete link=%u stream=%u bytes=%zu\n", link, round + 1, used);
        report(record);
    }
    close(listener);
}

int main(void) {
    pid_t child = fork();
    if (child < 0) fail("fork");
    if (!child) {
        serve(1, 1);
        return 0;
    }
    serve(0, 2);
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return 1;
    report("tcp-os-peer: all streams passed\n");
    return 0;
}

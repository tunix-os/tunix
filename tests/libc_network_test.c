// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <arpa/inet.h>
#include <netdb.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("network libc: failure at line %d\n", __LINE__);                                \
            return __LINE__;                                                                       \
        }                                                                                          \
    } while (0)

int main(void) {
    struct in_addr v4;
    struct in6_addr v6, back;
    char text[INET6_ADDRSTRLEN], tiny[8] = "keep";
    CHECK(sizeof(struct sockaddr_in) == 16 && sizeof(struct sockaddr_in6) == 28 &&
          sizeof(struct sockaddr_storage) == 128);
    CHECK(htons(0x1234) == 0x3412 && ntohl(0x01020304) == 0x04030201 && ntohs(htons(123)) == 123);
    CHECK(inet_pton(AF_INET, "192.0.2.9", &v4) == 1 && ntohl(v4.s_addr) == 0xc0000209);
    CHECK(inet_ntop(AF_INET, &v4, text, sizeof(text)) == text && !strcmp(text, "192.0.2.9"));
    CHECK(inet_ntop(AF_INET, &v4, tiny, 4) == NULL && errno == ENOSPC && !strcmp(tiny, "keep"));
    const char* bad4[] = {"",         "1.2.3",    "01.2.3.4",   "256.0.0.1", "1..2.3",
                          "1.2.3.4 ", "+1.2.3.4", "0x7f.0.0.1", "1.2.3.4.5"};
    for (unsigned i = 0; i < sizeof(bad4) / sizeof(bad4[0]); ++i) {
        v4.s_addr = 0x12345678;
        errno = EIO;
        CHECK(inet_pton(AF_INET, bad4[i], &v4) == 0 && v4.s_addr == 0x12345678 && errno == EIO);
    }
    const char* valid6[] = {"::",
                            "::1",
                            "2001:db8::1",
                            "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff",
                            "::ffff:192.0.2.1",
                            "1:2:3:4:5:6:192.0.2.1",
                            "1:0:0:2:0:0:3:4",
                            "fe80::abcd"};
    for (unsigned i = 0; i < sizeof(valid6) / sizeof(valid6[0]); ++i) {
        CHECK(inet_pton(AF_INET6, valid6[i], &v6) == 1);
        CHECK(inet_ntop(AF_INET6, &v6, text, sizeof(text)) &&
              inet_pton(AF_INET6, text, &back) == 1 && !memcmp(&v6, &back, 16));
    }
    CHECK(inet_pton(AF_INET6, "1:0:0:2:0:0:3:4", &v6) == 1 &&
          inet_ntop(AF_INET6, &v6, text, sizeof(text)) && !strcmp(text, "1::2:0:0:3:4"));
    CHECK(inet_pton(AF_INET6, "::ffff:192.0.2.1", &v6) == 1 && IN6_IS_ADDR_V4MAPPED(&v6));
    CHECK(IN6_IS_ADDR_UNSPECIFIED(&in6addr_any) && IN6_IS_ADDR_LOOPBACK(&in6addr_loopback));
    const char* bad6[] = {"",
                          ":",
                          ":::1",
                          "1::2::3",
                          "1:2:3:4:5:6:7",
                          "1:2:3:4:5:6:7:8:9",
                          "1:2:3:4:5:6:7:8::",
                          "12345::1",
                          "::ffff:1.2.3",
                          "::ffff:01.2.3.4",
                          "[::1]",
                          "fe80::1%2",
                          "1:2:3:4:5:6:7:"};
    for (unsigned i = 0; i < sizeof(bad6) / sizeof(bad6[0]); ++i) {
        memset(&v6, 0xa5, 16);
        back = v6;
        CHECK(!inet_pton(AF_INET6, bad6[i], &v6) && !memcmp(&v6, &back, 16));
    }
    CHECK(inet_pton(999, "1.2.3.4", &v4) == -1 && errno == EAFNOSUPPORT);
    CHECK(inet_aton("0x7f.1", &v4) && ntohl(v4.s_addr) == 0x7f000001);
    CHECK(inet_aton("0177.0.0.1", &v4) && !strcmp(inet_ntoa(v4), "127.0.0.1"));
    CHECK(!inet_aton("1.2.3.4 garbage", &v4) && !inet_aton("4294967296", &v4));
    CHECK(inet_addr("invalid") == INADDR_NONE);
    struct addrinfo hints = {0}, *list = (void*)1;
    hints.ai_family = AF_UNSPEC;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV | AI_CANONNAME;
    CHECK(!getaddrinfo("2001:db8::5", "65535", &hints, &list));
    CHECK(list && list->ai_next && !list->ai_next->ai_next && list->ai_family == AF_INET6);
    CHECK(list->ai_socktype == SOCK_STREAM && list->ai_protocol == IPPROTO_TCP &&
          list->ai_next->ai_socktype == SOCK_DGRAM);
    CHECK(!strcmp(list->ai_canonname, "2001:db8::5") && !list->ai_next->ai_canonname);
    CHECK(!getnameinfo(list->ai_addr, list->ai_addrlen, text, sizeof(text), NULL, 0,
                       NI_NUMERICHOST | NI_NAMEREQD) &&
          !strcmp(text, "2001:db8::5"));
    CHECK(getnameinfo(list->ai_addr, list->ai_addrlen, text, sizeof(text), NULL, 0, NI_NAMEREQD) ==
              EAI_SYSTEM &&
          errno == ENETUNREACH);
    char host[NI_MAXHOST], service[NI_MAXSERV];
    CHECK(!getnameinfo(list->ai_addr, list->ai_addrlen, host, sizeof(host), service,
                       sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV));
    CHECK(!strcmp(host, "2001:db8::5") && !strcmp(service, "65535"));
    strcpy(host, "unchanged");
    strcpy(service, "unchanged");
    CHECK(getnameinfo(list->ai_addr, list->ai_addrlen, host, 2, service, sizeof(service), 0) ==
              EAI_OVERFLOW &&
          !strcmp(host, "unchanged") && !strcmp(service, "unchanged"));
    CHECK(getnameinfo(list->ai_addr, 2, host, sizeof(host), NULL, 0, 0) == EAI_FAMILY);
    freeaddrinfo(list);
    freeaddrinfo(NULL);
    hints.ai_family = AF_INET6;
    hints.ai_flags = AI_V4MAPPED | AI_NUMERICHOST;
    hints.ai_socktype = SOCK_DGRAM;
    CHECK(!getaddrinfo("192.0.2.7", "53", &hints, &list) && !list->ai_next);
    CHECK(IN6_IS_ADDR_V4MAPPED(&((struct sockaddr_in6*)list->ai_addr)->sin6_addr));
    freeaddrinfo(list);
    CHECK(!getaddrinfo("fe80::1%4294967295", "0", &hints, &list));
    CHECK(!getnameinfo(list->ai_addr, list->ai_addrlen, host, sizeof(host), NULL, 0,
                       NI_NUMERICHOST) &&
          !strcmp(host, "fe80::1%4294967295"));
    freeaddrinfo(list);
    CHECK(getaddrinfo("fe80::1%4294967296", "0", &hints, &list) == EAI_NONAME && !list);
    hints.ai_flags = AI_PASSIVE;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = 0;
    CHECK(!getaddrinfo(NULL, "80", &hints, &list));
    unsigned count = 0;
    for (struct addrinfo* p = list; p; p = p->ai_next)
        ++count;
    CHECK(count == 4 && IN6_IS_ADDR_UNSPECIFIED(&((struct sockaddr_in6*)list->ai_addr)->sin6_addr));
    freeaddrinfo(list);
    hints.ai_flags = 0;
    CHECK(!getaddrinfo(NULL, "0", &hints, &list) &&
          IN6_IS_ADDR_LOOPBACK(&((struct sockaddr_in6*)list->ai_addr)->sin6_addr));
    freeaddrinfo(list);
    CHECK(getaddrinfo(NULL, NULL, &hints, &list) == EAI_NONAME && !list);
    hints.ai_flags = AI_NUMERICHOST;
    CHECK(getaddrinfo("example.invalid", "80", &hints, &list) == EAI_NONAME && !list);
    hints.ai_flags = 0;
    CHECK(getaddrinfo("example.invalid", "80", &hints, &list) == EAI_SYSTEM &&
          errno == ENETUNREACH && !list);
    hints.ai_flags = AI_ADDRCONFIG;
    CHECK(getaddrinfo("127.0.0.1", "80", &hints, &list) == EAI_NONAME && !list);
    hints.ai_flags = 0;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_UDP;
    CHECK(getaddrinfo("127.0.0.1", "80", &hints, &list) == EAI_SERVICE && !list);
    hints.ai_protocol = 0;
    hints.ai_flags = AI_NUMERICSERV;
    CHECK(getaddrinfo("127.0.0.1", "http", &hints, &list) == EAI_NONAME && !list);
    CHECK(getaddrinfo("127.0.0.1", "65536", &hints, &list) == EAI_NONAME && !list);
    CHECK(getaddrinfo("127.0.0.1", "99999999999999999999999999", &hints, &list) == EAI_NONAME);
    CHECK(strlen(gai_strerror(EAI_MEMORY)) && strlen(gai_strerror(12345)));
    puts("libc: Internet address conversion and numeric resolver tests passed");
    return 0;
}

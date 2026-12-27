// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <nspr.h>
#include <nss.h>
#include <pk11pub.h>
#include <ssl.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <netdb.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "Firefox runtime failure at %u: %s (PR %d, OS %d)\n", __LINE__,        \
                    #condition, PR_GetError(), PR_GetOSError());                                   \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static uintptr_t ssp(void) {
    uintptr_t value = 0;
    __asm__ volatile("rdsspq %0" : "+r"(value));
    return value;
}

static void PR_CALLBACK worker(void* result) {
    struct hostent* entry = gethostbyname2("::1", AF_INET6);
    struct protoent* udp = getprotobynumber(IPPROTO_UDP);
    *(int*)result = ssp() && entry && entry->h_length == 16 &&
                    !memcmp(entry->h_addr, &in6addr_loopback, 16) && !entry->h_addr_list[1] &&
                    udp && !strcmp(udp->p_name, "udp");
}

int main(void) {
    CHECK(getuid() != 0 && ssp());
    void* p = memalign(128, 147);
    CHECK(p && !((uintptr_t)p % 128));
    free(p);
    // The loader can reuse an explicitly published private SONAME. A local
    // plugin cannot redirect a bare name, or a different absolute request.
    const char* sqlite = "/usr/lib/firefox-esr/libmozsqlite3.so";
    const int resident = RTLD_NOLOAD | RTLD_NOW;
    void* local = dlopen(sqlite, RTLD_LOCAL | RTLD_NOW);
    CHECK(local && !dlopen("libmozsqlite3.so", resident));
    void* promoted = dlopen(sqlite, resident | RTLD_GLOBAL);
    void* alias = dlopen("libmozsqlite3.so", resident);
    CHECK(promoted && alias && !dlopen("/usr/lib/libmozsqlite3.so", resident));
    void* version = dlsym(local, "sqlite3_libversion");
    CHECK(version && version == dlsym(alias, "sqlite3_libversion"));
    CHECK(!dlclose(alias) && !dlclose(promoted) && !dlclose(local));
    CHECK(!dlopen("libmozsqlite3.so", resident));
    PR_Init(PR_USER_THREAD, PR_PRIORITY_NORMAL, 0);
    printf("NSPR %s initialized\n", PR_GetVersion());
    const long pages = sysconf(_SC_PHYS_PAGES);
    CHECK(pages > 0 && PR_GetPhysicalMemorySize() == (PRUint64)pages * sysconf(_SC_PAGESIZE));
    CHECK(PR_GetNumberOfProcessors() == sysconf(_SC_NPROCESSORS_CONF));
    struct hostent* own = gethostbyname("127.0.0.1");
    CHECK(own && own->h_length == 4);
    struct protoent* tcp = getprotobyname("tcp");
    int result = 0;
    PRThread* thread = PR_CreateThread(PR_USER_THREAD, worker, &result, PR_PRIORITY_NORMAL,
                                       PR_GLOBAL_THREAD, PR_JOINABLE_THREAD, 0);
    CHECK(thread && PR_JoinThread(thread) == PR_SUCCESS && result);
    CHECK(tcp && tcp->p_proto == IPPROTO_TCP && own->h_addrtype == AF_INET);
    CHECK(gethostbyaddr(own->h_addr, own->h_length, AF_INET));
    PRHostEnt host;
    char data[PR_NETDB_BUF_SIZE];
    CHECK(PR_GetHostByName("localhost", data, sizeof(data), &host) == PR_SUCCESS);
    PRFileDesc *rd = NULL, *wr = NULL;
    CHECK(PR_CreatePipe(&rd, &wr) == PR_SUCCESS);
    PRPollDesc desc = {rd, PR_POLL_READ, 0};
    CHECK(PR_Write(wr, "a", 1) == 1 && PR_Poll(&desc, 1, PR_SecondsToInterval(2)) == 1);
    CHECK((desc.out_flags & PR_POLL_READ) && PR_Read(rd, data, 1) == 1 && data[0] == 'a');
    CHECK(PR_Close(wr) == PR_SUCCESS && PR_Close(rd) == PR_SUCCESS);
    printf("NSPR threads, shadow stacks, resolver and poll passed\n");
    CHECK(NSS_NoDB_Init(NULL) == SECSuccess);
    unsigned char bytes[32];
    CHECK(PK11_GenerateRandom(bytes, sizeof(bytes)) == SECSuccess);
    SSLVersionRange versions;
    CHECK(SSL_VersionRangeGetSupported(ssl_variant_stream, &versions) == SECSuccess);
    CHECK(versions.max >= 0x0304);
    printf("NSS %s random and TLS 1.3 initialization passed\n", NSS_GetVersion());
    CHECK(NSS_Shutdown() == SECSuccess && PR_Cleanup() == PR_SUCCESS);
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <netinet/in.h>

struct hostent {
    char* h_name;
    char** h_aliases;
    int h_addrtype, h_length;
    char** h_addr_list;
};
#define h_addr h_addr_list[0]

struct protoent {
    char* p_name;
    char** p_aliases;
    int p_proto;
};

#define HOST_NOT_FOUND 1
#define TRY_AGAIN 2
#define NO_RECOVERY 3
#define NO_DATA 4
#define NO_ADDRESS NO_DATA

struct addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    socklen_t ai_addrlen;
    struct sockaddr* ai_addr;
    char* ai_canonname;
    struct addrinfo* ai_next;
};

#define AI_PASSIVE 1
#define AI_CANONNAME 2
#define AI_NUMERICHOST 4
#define AI_V4MAPPED 8
#define AI_ALL 16
#define AI_ADDRCONFIG 32
#define AI_NUMERICSERV 1024
#define NI_NUMERICHOST 1
#define NI_NUMERICSERV 2
#define NI_NOFQDN 4
#define NI_NAMEREQD 8
#define NI_DGRAM 16
#define NI_MAXHOST 1025
#define NI_MAXSERV 32
#define EAI_BADFLAGS (-1)
#define EAI_NONAME (-2)
#define EAI_AGAIN (-3)
#define EAI_FAIL (-4)
#define EAI_FAMILY (-6)
#define EAI_SOCKTYPE (-7)
#define EAI_SERVICE (-8)
#define EAI_MEMORY (-10)
#define EAI_SYSTEM (-11)
#define EAI_OVERFLOW (-12)
#ifdef __cplusplus
extern "C" {
#endif
/** Per-thread legacy resolver status. Prefer getaddrinfo for new code. */
int* __h_errno_location(void);
#define h_errno (*__h_errno_location())

/** Results last until this thread's next host lookup or thread exit. */
struct hostent* gethostbyname(const char*);
struct hostent* gethostbyname2(const char*, int);
struct hostent* gethostbyaddr(const void*, socklen_t, int);

/** Look up a built-in IP protocol. Storage is local to the calling thread. */
struct protoent* getprotobyname(const char*);
struct protoent* getprotobynumber(int);

/** Caller-namespace hosts/services, builtin localhost and selected-context DNS.
 * Lists are independently owned; freeaddrinfo releases all results. Numeric
 * flags bypass the corresponding lookup. AI_ADDRCONFIG and interface-name
 * zone IDs remain unsupported; see network-addresses.md and network-dns.md.
 */
int getaddrinfo(const char*, const char*, const struct addrinfo*, struct addrinfo**);
void freeaddrinfo(struct addrinfo*);
const char* gai_strerror(int);
/** Hosts/PTR reverse lookup with numeric fallback, or NI_NAMEREQD errors.
 * Both output capacities are checked before either result is copied.
 */
int getnameinfo(const struct sockaddr*, socklen_t, char*, socklen_t, char*, socklen_t, int);
#ifdef __cplusplus
}
#endif

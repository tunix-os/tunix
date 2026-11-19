#pragma once
#include <sys/socket.h>

/* AF_UNIX socketpair is implemented; pathname bind/connect require a provider. */
struct sockaddr_un {
    sa_family_t sun_family;
    char sun_path[108];
};

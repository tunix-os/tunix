#pragma once

#define IF_NAMESIZE 16
#define IFNAMSIZ IF_NAMESIZE

#ifdef __cplusplus
extern "C" {
#endif
unsigned int if_nametoindex(const char*);
char* if_indextoname(unsigned int, char*);
#ifdef __cplusplus
}
#endif

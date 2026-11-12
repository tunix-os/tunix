#include <errno.h>
#include <stdlib.h>

static __thread int counter = 17;
static int initialized;

__attribute__((constructor)) static void initialize(void) { initialized = 1; }

int plugin_value(void) { return initialized ? counter++ : -1; }
int *plugin_errno(void) { return &errno; }

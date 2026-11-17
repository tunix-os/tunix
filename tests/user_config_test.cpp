#include "../userspace/services/user/config.hpp"
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>

int main() {
    using service::users::Config;
    Config config;
    assert(config.workers == 2 && config.password_cost == 5);
    const char* valid =
        "# bounded startup policy\nworkers=4\npassword_cost=7\n"
        "attempts=1\ndenied_delay_ms=100\nconversation_timeout_ms=300000\nrate_window_ms=1000\n";
    assert(!config.parse(valid, strlen(valid)));
    assert(config.workers == 4 && config.password_cost == 7 && config.attempts == 1 &&
           config.denied_delay == 100000000 && config.conversation_timeout == 300000000000 &&
           config.rate_window == 1000000000);
    const char* invalid[]{"workers=0\n",
                          "workers=5\n",
                          "password_cost=8\n",
                          "password_cost=2\n",
                          "workers=3\nworkers=4\n",
                          "workers=3\nunknown=1\n",
                          "workers=-1\n",
                          "workers=3x\n",
                          "workers=\n",
                          "denied_delay_ms=0\n",
                          "rate_window_ms=999\n",
                          "workers=9999999999999999999999999\n"};
    for (const char* text : invalid) {
        assert(config.parse(text, strlen(text)) == EINVAL);
        assert(config.workers == 4 && config.password_cost == 7); // No partial publication.
    }
    const char nul[]{'w', 'o', 'r', 'k', 'e', 'r', 's', '=', '2', 0, '\n'};
    assert(config.parse(nul, sizeof(nul)) == EINVAL);
    assert(!config.parse("workers=1\r\n", 11) && config.workers == 1);
    puts("user-config: immutable bounded startup policy passed");
}

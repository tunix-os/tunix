#include "../services/nic/protocol.hpp"
#include <tunix.h>
#include <tunix/service.h>
#include <tunix/ipc.h>
#include <sys/socket.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>

int main() {
    // This inherited directory conveys connection rights only. No global name,
    // driver role, device grant or raw register access is acquired by this tool.
    const char* value = getenv("TUNIX_ETHERNET_FD");
    if (!value || !*value) {
        puts("nic-info: no inherited ethernet directory");
        return 1;
    }
    char* end;
    const auto scope = strtol(value, &end, 10);
    if (*end || scope < 0 || scope > 255) {
        return 1;
    }
    tunix_service_endpoint endpoint{};
    if (tunix_service_query(scope, &endpoint)) {
        perror("nic-info: query");
        return 1;
    }
    const int fd = tunix_service_connect(scope, "ethernet", 0);
    if (fd < 0) {
        perror("nic-info: connect");
        return 1;
    }
    ucred peer{};
    socklen_t size = sizeof(peer);
    uint8_t message[raw_nic::header_size + 8];
    raw_nic::Header header{raw_nic::info, endpoint.instance, 1, 0, 0};
    raw_nic::encode(message, header);
    pollfd event{fd, POLLIN, 0};
    const bool sent = !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) &&
                      peer.pid == endpoint.pid && peer.uid == 2 &&
                      send(fd, message, raw_nic::header_size, MSG_NOSIGNAL) == raw_nic::header_size;
    const bool ready = sent && poll(&event, 1, 3000) == 1;
    const auto bytes = ready ? recv(fd, message, sizeof(message), 0) : -1;
    close(fd);
    if (bytes != sizeof(message) || !raw_nic::decode(message, bytes, header) ||
        header.operation != (raw_nic::info | raw_nic::reply) || header.error ||
        header.instance != endpoint.instance || header.sequence != 1 || header.bytes != 8) {
        puts("nic-info: unavailable or invalid service reply");
        return 1;
    }
    const auto* mac = message + raw_nic::header_size;
    printf("ethernet: %02x:%02x:%02x:%02x:%02x:%02x max-frame=%u\n", mac[0], mac[1], mac[2], mac[3],
           mac[4], mac[5], unsigned(raw_nic::get(mac + 6, 2)));
    return 0;
}

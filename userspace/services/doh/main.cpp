// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2027 Tunix contributors

#include "protocol.hpp"
#include "../build_version.hpp"
#include "../network/configuration/buffer.hpp"
#include "../network/resolver/https.hpp"
#include <tunix/capability.h>
#include <tunix/internal/doh.h>
#include <tunix/ipc.h>
#include <tunix/service.h>
#include <tunix/service_peer.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <curl/curl.h>
#include <openssl/crypto.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>

namespace {
using namespace tunix::doh;
using network::configuration::Buffer;
using Bytes = Buffer<uint8_t>;

// Capture a stable copy before closing the filesystem. Certificate rotation
// and trust-store updates take effect when this provider is restarted.
bool trust_store(Bytes& bundle) {
    const int fd = open("/etc/ssl/certs/ca-certificates.crt", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    struct stat st{};
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_uid && !(st.st_mode & 022) &&
        st.st_size > 0 && bundle.reserve(size_t(st.st_size))) {
        while (bundle.count < size_t(st.st_size)) {
            const auto n =
                read(fd, bundle.entries + bundle.count, size_t(st.st_size) - bundle.count);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            bundle.count += size_t(n);
        }
    }
    close(fd);
    return bundle.count && bundle.count == size_t(st.st_size);
}

struct Peer;

// A request retains its POST body, connection override and easy handle through
// completion. The multi handle multiplexes concurrent DNS questions over TLS.
struct Transfer {
    Transfer* next{};
    Peer* peer{};
    Request request{};
    Bytes input, answer;
    CURL* easy{};
    curl_slist* destination{};
    uint32_t age{};
    bool active{};

    ~Transfer() {
        if (easy)
            curl_easy_cleanup(easy);
        curl_slist_free_all(destination);
    }

    static size_t write_body(char* ptr, size_t size, size_t count, void* arg) {
        auto& bytes = static_cast<Transfer*>(arg)->answer;
        if (!size || count > (UINT16_MAX - bytes.count) / size ||
            !bytes.reserve(bytes.count + size * count))
            return 0;
        memcpy(bytes.entries + bytes.count, ptr, size * count);
        bytes.count += size * count;
        return size * count;
    }

    // Cache freshness includes time already spent at an HTTP intermediary.
    static size_t header(char* ptr, size_t size, size_t count, void* arg) {
        auto& t = *static_cast<Transfer*>(arg);
        const size_t n = size * count;
        if (n >= 4 && !strncasecmp(ptr, "age:", 4)) {
            size_t i = 4;
            while (i < n && (ptr[i] == ' ' || ptr[i] == '\t'))
                ++i;
            const auto first = i;
            uint64_t age = 0;
            while (i < n && ptr[i] >= '0' && ptr[i] <= '9') {
                age = age * 10 + unsigned(ptr[i++] - '0');
                if (age > UINT32_MAX)
                    age = UINT32_MAX;
            }
            if (i == first)
                return 0;
            while (i < n && (ptr[i] == ' ' || ptr[i] == '\t' || ptr[i] == '\r' || ptr[i] == '\n'))
                ++i;
            if (i != n)
                return 0;
            if (age > t.age)
                t.age = uint32_t(age);
        }
        return n;
    }

    bool prepare(CURLM* multi, curl_slist* headers, curl_blob& ca) {
        const auto& r = request;
        auto* url = input.entries + sizeof(r);
        if (!ca.len || !r.port || (r.family != AF_INET && r.family != AF_INET6) ||
            !network::resolver::https_host_length(url, r.url_bytes))
            return false;
        char text[INET6_ADDRSTRLEN];
        if (!inet_ntop(r.family, r.address, text, sizeof(text)))
            return false;
        // CURLOPT_CONNECT_TO pins the numeric route in the connection pool
        // while keeping the original URL host for SNI and verification. No
        // hostname lookup, redirects, proxies or ambient credentials.
        char route[INET6_ADDRSTRLEN + 16];
        snprintf(route, sizeof(route), r.family == AF_INET ? "::%s:%u" : "::[%s]:%u", text, r.port);
        destination = curl_slist_append(nullptr, route);
        easy = curl_easy_init();
        if (!easy || !destination)
            return false;
        const bool ok = !curl_easy_setopt(easy, CURLOPT_PRIVATE, this) &&
                        !curl_easy_setopt(easy, CURLOPT_URL, reinterpret_cast<const char*>(url)) &&
                        !curl_easy_setopt(easy, CURLOPT_PORT, long(r.port)) &&
                        !curl_easy_setopt(easy, CURLOPT_CONNECT_TO, destination) &&
                        !curl_easy_setopt(easy, CURLOPT_PROXY, "") &&
                        !curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "https") &&
                        !curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L) &&
                        !curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L) &&
                        !curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L) &&
                        !curl_easy_setopt(easy, CURLOPT_CAINFO_BLOB, &ca) &&
                        !curl_easy_setopt(easy, CURLOPT_HTTP_VERSION,
                                          long(CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE)) &&
                        !curl_easy_setopt(easy, CURLOPT_PIPEWAIT, 1L) &&
                        !curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L) &&
                        !curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 60000L) &&
                        !curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers) &&
                        !curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, long(r.wire_bytes)) &&
                        !curl_easy_setopt(easy, CURLOPT_POSTFIELDS, url + r.url_bytes) &&
                        !curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_body) &&
                        !curl_easy_setopt(easy, CURLOPT_WRITEDATA, this) &&
                        !curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, header) &&
                        !curl_easy_setopt(easy, CURLOPT_HEADERDATA, this);
        active = ok && curl_multi_add_handle(multi, easy) == CURLM_OK;
        return active;
    }

    bool success(CURLcode result) const {
        long status = 0, protocol = 0;
        char* type = nullptr;
        return result == CURLE_OK && answer.count >= 12 &&
               !curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status) && status == 200 &&
               !curl_easy_getinfo(easy, CURLINFO_HTTP_VERSION, &protocol) &&
               protocol == CURL_HTTP_VERSION_2_0 &&
               !curl_easy_getinfo(easy, CURLINFO_CONTENT_TYPE, &type) && type &&
               !strcasecmp(type, "application/dns-message");
    }
};

struct Peer {
    int fd;
    Peer* next;
    Transfer* live{};
    Transfer* completed{};

    void remove(Transfer& t, CURLM* multi) {
        if (t.active)
            curl_multi_remove_handle(multi, t.easy);
        t.~Transfer();
        free(&t);
    }

    void finish(Transfer& t, CURLM* multi, bool ok) {
        if (t.active)
            curl_multi_remove_handle(multi, t.easy);
        t.active = false;
        if (!ok)
            t.answer.clear();
        auto** p = &live;
        while (*p != &t)
            p = &(*p)->next;
        *p = t.next;
        t.next = completed;
        completed = &t;
    }

    void retire(CURLM* multi) {
        Transfer* const lists[] = {live, completed};
        for (auto* t : lists)
            while (t) {
                auto* next = t->next;
                remove(*t, multi);
                t = next;
            }
        close(fd);
    }

    bool flush(CURLM* multi) {
        while (auto* t = completed) {
            Reply reply{version, uint32_t(t->answer.count), t->age, 0, t->request.token};
            iovec parts[]{{&reply, sizeof(reply)}, {t->answer.entries, t->answer.count}};
            msghdr msg{};
            msg.msg_iov = parts;
            msg.msg_iovlen = t->answer.count ? 2 : 1;
            auto n = sendmsg(fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n < 0 && (errno == EAGAIN || errno == EINTR))
                return true;
            if (n != ssize_t(sizeof(reply) + reply.wire_bytes))
                return false;
            completed = t->next;
            remove(*t, multi);
        }
        return true;
    }

    bool input(CURLM* multi, curl_slist* headers, curl_blob& ca) {
        // At most one record per ready peer per turn. Stop pulling work
        // from a peer until its completed responses can drain.
        Request request{};
        auto n = recv(fd, &request, sizeof(request), MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return true;
        if (n < ssize_t(sizeof(request)) || request.abi != version || !request.token ||
            request.reserved || !request.policy || !request.route ||
            n != ssize_t(sizeof(request) + request.url_bytes + request.wire_bytes))
            return false;
        if (!request.wire_bytes) {
            if (request.url_bytes || recv(fd, &request, sizeof(request), MSG_DONTWAIT) != n)
                return false;
            for (auto** p = &live; *p; p = &(*p)->next)
                if ((*p)->request.token == request.token) {
                    auto* t = *p;
                    *p = t->next;
                    remove(*t, multi);
                    break;
                }
            return true;
        }
        if (request.wire_bytes < 12)
            return false;
        auto* memory = malloc(sizeof(Transfer));
        if (!memory)
            return false;
        auto* t = new (memory) Transfer;
        t->peer = this;
        t->request = request;
        t->next = live;
        live = t;
        if (!t->input.reserve(size_t(n)) || recv(fd, t->input.entries, n, MSG_DONTWAIT) != n)
            return false;
        if (!t->prepare(multi, headers, ca))
            finish(*t, multi, false);
        return true;
    }
};

class Transport {
    Bytes roots;
    curl_blob ca{};
    CURLM* multi{};
    curl_slist* headers{};
    Peer* peers{};
    Buffer<curl_waitfd> wait;
    uint64_t instance{};

    bool accept_peer(int listener) {
        const int fd = tunix_service_accept(listener, SOCK_NONBLOCK);
        if (fd < 0)
            return errno == EAGAIN || errno == EINTR;
        tunix_service_peer peer{};
        socklen_t size = sizeof(peer);
        if (!getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &size) &&
            size == sizeof(peer) && peer.role == TU_ROLE_NETWORK && peer.incarnation &&
            peer.image && peer.flags == TUNIX_SERVICE_PEER_SUPERVISOR &&
            peer.provider == instance) {
            if (auto* memory = malloc(sizeof(Peer))) {
                peers = new (memory) Peer{fd, peers};
                return true;
            }
        }
        close(fd);
        return true;
    }

    bool progress() {
        int running = 0;
        if (curl_multi_perform(multi, &running) != CURLM_OK)
            return false;
        int available = 0;
        while (auto* result = curl_multi_info_read(multi, &available)) {
            Transfer* t = nullptr;
            if (result->msg != CURLMSG_DONE ||
                curl_easy_getinfo(result->easy_handle, CURLINFO_PRIVATE, &t) || !t)
                return false;
            t->peer->finish(*t, multi, t->success(result->data.result));
        }
        return true;
    }

public:
    ~Transport() {
        while (peers) {
            auto* p = peers;
            peers = p->next;
            p->retire(multi);
            free(p);
        }
        if (multi)
            curl_multi_cleanup(multi);
        curl_slist_free_all(headers);
        curl_global_cleanup();
    }

    int run(uint64_t identity) {
        instance = identity;
        if (trust_store(roots))
            ca = {roots.entries, roots.count, CURL_BLOB_NOCOPY};
        if (!OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr) ||
            curl_global_init(CURL_GLOBAL_DEFAULT) || !(multi = curl_multi_init()))
            return 1;
        headers = curl_slist_append(nullptr, "Accept: application/dns-message");
        auto* list =
            headers ? curl_slist_append(headers, "Content-Type: application/dns-message") : nullptr;
        if (!list)
            return 1;
        headers = list;
        const int listener =
            tunix_service_listen(3, name, SOCK_SEQPACKET | SOCK_NONBLOCK, SOMAXCONN);
        close(3);
        if (listener < 0 || tunix_cap_enter() || write(5, "\1", 1) != 1)
            return 1;
        close(5);
        for (;;) {
            if (!progress())
                return 1;
            wait.count = 0;
            if (!wait.append({4, CURL_WAIT_POLLIN, 0}) ||
                !wait.append({listener, CURL_WAIT_POLLIN, 0}))
                return 1;
            for (auto* p = peers; p; p = p->next)
                if (!wait.append(
                        {p->fd, short(p->completed ? CURL_WAIT_POLLOUT : CURL_WAIT_POLLIN), 0}))
                    return 1;
            int ready = 0;
            if (curl_multi_poll(multi, wait.entries, wait.count, INT_MAX, &ready) != CURLM_OK)
                return 1;
            if (wait[0].revents)
                return 0;
            size_t index = 2;
            for (auto** p = &peers; *p;) {
                auto* peer = *p;
                if (wait[index++].revents &&
                    !(peer->completed ? peer->flush(multi) : peer->input(multi, headers, ca))) {
                    *p = peer->next;
                    peer->retire(multi);
                    free(peer);
                } else
                    p = &peer->next;
            }
            if (wait[1].revents && !accept_peer(listener))
                return 1;
        }
    }
};
} // namespace

extern "C" int main(int argc, char** argv, char**) {
    if (tunix::service::report_version(argc, argv, "doh-srv"))
        return 0;
    if (tunix_service_role() != TU_ROLE_DOH || argc != 3 || strcmp(argv[1], "--service-provider"))
        return 77;
    signal(SIGPIPE, SIG_IGN);
    Transport transport;
    return transport.run(strtoull(argv[2], nullptr, 10));
}

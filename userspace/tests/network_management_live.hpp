// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <ifaddrs.h>
#include <tunix/nic_queue.h>

// Exercise the portable view with a real non-loopback address, its aliases
// and both loopback families. The list owns the strings and addresses.
static void interface_addresses_live(uint32_t first, unsigned expected_aliases) {
    ifaddrs* list = nullptr;
    check(!getifaddrs(&list), "enumerate interface addresses");
    unsigned aliases = 0;
    bool lo4 = false, lo6 = false;
    for (auto* row = list; row; row = row->ifa_next) {
        check(row->ifa_name && row->ifa_addr && row->ifa_netmask &&
                  row->ifa_addr->sa_family == row->ifa_netmask->sa_family,
              "owned interface snapshot");
        const bool loop = row->ifa_flags & IFF_LOOPBACK;
        if (loop)
            check(!strcmp(row->ifa_name, "lo") && (row->ifa_flags & IFF_UP) &&
                      !row->ifa_broadaddr,
                  "loopback attributes");
        if (row->ifa_addr->sa_family == AF_INET6) {
            const auto* address = reinterpret_cast<sockaddr_in6*>(row->ifa_addr);
            const auto* mask = reinterpret_cast<sockaddr_in6*>(row->ifa_netmask);
            if (loop) {
                check(IN6_IS_ADDR_LOOPBACK(&address->sin6_addr), "IPv6 loopback address");
                for (auto byte : mask->sin6_addr.s6_addr)
                    check(byte == 0xff, "IPv6 loopback mask");
                lo6 = true;
            } else if (IN6_IS_ADDR_LINKLOCAL(&address->sin6_addr)) {
                check(address->sin6_scope_id &&
                          address->sin6_scope_id == if_nametoindex(row->ifa_name),
                      "IPv6 link-local scope");
            }
            continue;
        }
        check(row->ifa_addr->sa_family == AF_INET, "IPv4 interface family");
        const auto ip = [](const sockaddr* a) {
            return ntohl(reinterpret_cast<const sockaddr_in*>(a)->sin_addr.s_addr);
        };
        if (loop) {
            check(ip(row->ifa_addr) == INADDR_LOOPBACK && ip(row->ifa_netmask) == 0xff000000,
                  "IPv4 loopback address and mask");
            lo4 = true;
        } else if (ip(row->ifa_addr) >= first && ip(row->ifa_addr) <= 0x0a000bfe) {
            check((row->ifa_flags & IFF_BROADCAST) && row->ifa_broadaddr &&
                      ip(row->ifa_broadaddr) == 0x0a000bff &&
                      ip(row->ifa_netmask) == 0xffffff00,
                  "IPv4 alias broadcast and mask");
            ++aliases;
        }
    }
    freeifaddrs(list);
    freeifaddrs(nullptr);
    check(lo4 && lo6 && aliases == expected_aliases, "complete dual-stack interface list");
}

static void network_management_live(int scope) {
    check(!tunix_network_context(scope), "management context");
    const int reader = tunix_network_management_open(TUNIX_NET_INSPECT);
    const int writer = tunix_network_management_open(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE);
    check(reader >= 0 && writer >= 0, "management descriptor admission");
    // Tuning uses the same retained provider and attenuated management rights.
    tunix_net_message tune{};
    auto prepare_tune = [&](unsigned operation, uint64_t value = 0) {
        const auto generation = tune.generation;
        tune = {};
        tune.version = TUNIX_NET_VERSION;
        tune.size = sizeof(tune);
        tune.operation = TU_NET_TUNING;
        tune.generation = generation;
        tune.tuning.version = TUNIX_SYSCTL_VERSION;
        tune.tuning.bytes = sizeof(tune.tuning);
        tune.tuning.operation = operation;
        tune.tuning.value = value;
        strcpy(tune.tuning.name, "net.worker_batch");
    };
    prepare_tune(TU_SYSCTL_READ);
    check(!tunix_network_management(reader, &tune) && tune.tuning.maximum == 64,
          "service tuning metadata");
    const auto initial_batch = tune.tuning.value;
    prepare_tune(TU_SYSCTL_WRITE, 8);
    check(tunix_network_management(reader, &tune) == -1 && errno == EPERM,
          "inspection cannot tune service");
    check(!tunix_network_management(writer, &tune) && tune.tuning.value == 8,
          "service owner budget publication");
    prepare_tune(TU_SYSCTL_WRITE, 65);
    check(tunix_network_management(writer, &tune) == -1 && errno == ERANGE, "service tuning range");
    prepare_tune(TU_SYSCTL_WRITE, initial_batch);
    tune.tuning.generation = tune.generation - 1;
    check(tunix_network_management(writer, &tune) == -1 && errno == EAGAIN,
          "stale service tuning generation");
    tune.tuning.generation = 0;
    check(!tunix_network_management(writer, &tune), "restore service owner budget");
    const char handoff[] = "net.service.packet_handoff_bytes";
    prepare_tune(TU_SYSCTL_READ);
    strcpy(tune.tuning.name, handoff);
    check(!tunix_network_management(reader, &tune) && tune.tuning.value &&
              tune.tuning.value == tune.tuning.initial && !tune.tuning.minimum,
          "packet handoff budget metadata");
    const auto handoff_initial = tune.tuning.value;
    prepare_tune(TU_SYSCTL_WRITE);
    strcpy(tune.tuning.name, handoff);
    check(tunix_network_management(reader, &tune) == -1 && errno == EPERM,
          "inspection cannot tune packet handoffs");
    check(!tunix_network_management(writer, &tune) && !tune.tuning.value,
          "disable packet handoff overflow funding");
    prepare_tune(TU_SYSCTL_WRITE, handoff_initial);
    strcpy(tune.tuning.name, handoff);
    check(!tunix_network_management(writer, &tune), "restore packet handoff budget");
    // Profiling shares ordinary provider authority; counters stay read-only.
    prepare_tune(TU_SYSCTL_READ);
    strcpy(tune.tuning.name, "net.profile");
    check(!tunix_network_management(reader, &tune) && !tune.tuning.value,
          "network profiling defaults off");
    prepare_tune(TU_SYSCTL_WRITE, 1);
    strcpy(tune.tuning.name, "net.profile");
    check(tunix_network_management(reader, &tune) == -1 && errno == EPERM,
          "inspection cannot enable profiling");
    check(!tunix_network_management(writer, &tune), "enable owner profiling");
    prepare_tune(TU_SYSCTL_WRITE, 1);
    strcpy(tune.tuning.name, "net.profile_clocks");
    check(tunix_network_management(writer, &tune) == -1 && errno == EROFS,
          "profiling counters are read only");
    prepare_tune(TU_SYSCTL_WRITE);
    strcpy(tune.tuning.name, "net.profile");
    check(!tunix_network_management(writer, &tune), "disable owner profiling");
    prepare_tune(TU_SYSCTL_READ);
    strcpy(tune.tuning.name, "net.tcp.delack_us");
    check(!tunix_network_management(reader, &tune) && tune.tuning.value == 20000 &&
              tune.tuning.maximum == 200000,
          "delayed ACK metadata");
    prepare_tune(TU_SYSCTL_WRITE, 0);
    strcpy(tune.tuning.name, "net.tcp.delack_us");
    check(tunix_network_management(reader, &tune) == -1 && errno == EPERM,
          "inspection cannot change ACK policy");
    check(!tunix_network_management(writer, &tune), "immediate ACK selection");
    prepare_tune(TU_SYSCTL_WRITE, 200001);
    strcpy(tune.tuning.name, "net.tcp.delack_us");
    check(tunix_network_management(writer, &tune) == -1 && errno == ERANGE, "delayed ACK bound");
    prepare_tune(TU_SYSCTL_WRITE, 20000);
    strcpy(tune.tuning.name, "net.tcp.delack_us");
    check(!tunix_network_management(writer, &tune), "restore delayed ACK policy");
    for (unsigned enabled = 0; enabled < 2; ++enabled) {
        prepare_tune(TU_SYSCTL_WRITE, enabled);
        strcpy(tune.tuning.name, "net.tcp.window_updates");
        check(!tunix_network_management(writer, &tune) && tune.tuning.value == enabled,
              "window update policy checkpoint");
    }
    const char* credit_names[]{"net.nic.rx_credits", "net.nic.tx_credits"};
    const unsigned credit_values[]{
        0, 17, 64, TU_NIC_QUEUE_MAX_ENTRIES, TU_NIC_QUEUE_MAX_ENTRIES + 1, 1};
    for (const auto* name : credit_names) {
        for (unsigned value : credit_values) {
            prepare_tune(TU_SYSCTL_WRITE, value);
            strcpy(tune.tuning.name, name);
            if (value > TU_NIC_QUEUE_MAX_ENTRIES)
                check(tunix_network_management(writer, &tune) == -1 && errno == ERANGE,
                      "NIC posting credit bounds");
            else {
                check(tunix_network_management(reader, &tune) == -1 && errno == EPERM,
                      "NIC credits require configuration authority");
                check(!tunix_network_management(writer, &tune) && tune.tuning.value == value,
                      "NIC credit checkpoint");
            }
        }
        prepare_tune(TU_SYSCTL_WRITE, 0);
        strcpy(tune.tuning.name, name);
        check(!tunix_network_management(writer, &tune), "restore NIC posting credits");
    }
    // Real provider controls: range rejection leaves generation/state intact;
    // the one-item profile also runs under continuing application traffic.
    const char* work_names[]{"net.work.cross_items", "net.work.cross_us", "net.work.timer_items",
                             "net.work.direct_batch", "net.work.hint_batch"};
    for (const auto* name : work_names) {
        prepare_tune(TU_SYSCTL_READ, 0);
        strcpy(tune.tuning.name, name);
        check(!tunix_network_management(writer, &tune), "owner budget inspect");
        const auto initial = tune.tuning.initial;
        const auto maximum = tune.tuning.maximum;
        prepare_tune(TU_SYSCTL_WRITE, 0);
        strcpy(tune.tuning.name, name);
        check(tunix_network_management(writer, &tune) == -1 && errno == ERANGE,
              "owner budget zero refused");
        prepare_tune(TU_SYSCTL_WRITE, maximum + 1);
        strcpy(tune.tuning.name, name);
        check(tunix_network_management(writer, &tune) == -1 && errno == ERANGE,
              "owner budget overflow refused");
        const uint64_t values[]{1, initial};
        for (auto value : values) {
            prepare_tune(TU_SYSCTL_WRITE, value);
            strcpy(tune.tuning.name, name);
            check(!tunix_network_management(writer, &tune) && tune.tuning.value == value,
                  "owner budget live update and restore");
        }
    }
    prepare_tune(TU_SYSCTL_READ);
    strcpy(tune.tuning.name, "net.tcp.recv_window_max");
    check(!tunix_network_management(reader, &tune) && tune.tuning.value == (32u << 20) &&
              tune.tuning.maximum == (65535u << 14),
          "TCP receive autotune limits");
    const auto maximum = unsigned(tune.tuning.value);
    const unsigned receive_values[]{32767, maximum + 1, 32768, maximum, 65535};
    for (auto value : receive_values) {
        prepare_tune(TU_SYSCTL_WRITE, value);
        strcpy(tune.tuning.name, "net.tcp.recv_window");
        if (value < 32768 || value > maximum)
            check(tunix_network_management(writer, &tune) == -1 && errno == ERANGE,
                  "TCP receive credit range");
        else
            check(!tunix_network_management(writer, &tune) && tune.tuning.value == value,
                  "TCP receive credit checkpoint");
    }
    prepare_tune(TU_SYSCTL_READ);
    strcpy(tune.tuning.name, "net.tcp.recv_autotune");
    check(!tunix_network_management(reader, &tune) && tune.tuning.maximum == 1,
          "TCP autosizing metadata");
    const auto original_auto = tune.tuning.value;
    const uint64_t auto_values[]{1 - original_auto, original_auto};
    for (auto value : auto_values) {
        prepare_tune(TU_SYSCTL_WRITE, value);
        strcpy(tune.tuning.name, "net.tcp.recv_autotune");
        check(!tunix_network_management(writer, &tune), "TCP autosizing publication");
    }
    const char* pool_stats[]{"net.tcp.rx_pool_charged",    "net.tcp.rx_pool_cached",
                             "net.tcp.rx_pool_borrowed",   "net.tcp.recv_growth",
                             "net.tcp.recv_growth_denied", "net.tcp.rx_budget_denied",
                             "net.tcp.recv_queued",        "net.tcp.zero_windows",
                             "net.tcp.rx_refill_work_ns",  "net.tcp.rx_refill_max_delay_ns",
                             "net.tcp.rx_pool_reclaimed"};
    for (const auto* name : pool_stats) {
        prepare_tune(TU_SYSCTL_READ);
        strcpy(tune.tuning.name, name);
        check(!tunix_network_management(reader, &tune) && !(tune.tuning.flags & TU_SYSCTL_WRITABLE),
              "TCP pool accounting observation");
        prepare_tune(TU_SYSCTL_WRITE, 1);
        strcpy(tune.tuning.name, name);
        check(tunix_network_management(writer, &tune) == -1 && errno == EROFS,
              "TCP pool accounting immutable");
    }
    prepare_tune(TU_SYSCTL_READ);
    strcpy(tune.tuning.name, "net.tcp.rx_pool_bytes");
    const auto pages = sysconf(_SC_PHYS_PAGES);
    const auto page_bytes = sysconf(_SC_PAGESIZE);
    check(pages > 0 && page_bytes > 0, "TCP service pool RAM basis");
    const auto pressure_pages = uint64_t(pages) / 16;
    const auto high_pages = (pressure_pages < 128 ? 128 : pressure_pages) / 4 * 6;
    const auto high_bytes = high_pages * uint64_t(page_bytes);
    check(!tunix_network_management(reader, &tune) && tune.tuning.value == tune.tuning.initial &&
              tune.tuning.value ==
                  (high_bytes < tune.tuning.minimum ? tune.tuning.minimum : high_bytes),
          "TCP service pool scales with RAM");
    const auto original_budget = tune.tuning.value;
    prepare_tune(TU_SYSCTL_WRITE, 1);
    strcpy(tune.tuning.name, "net.tcp.rx_pool_bytes");
    check(tunix_network_management(writer, &tune) == -1 && errno == ERANGE,
          "TCP service pool budget minimum");
    const uint64_t pool_values[]{2ull * 1024 * 1024 * 1024, original_budget};
    for (const auto value : pool_values) {
        prepare_tune(TU_SYSCTL_WRITE, value);
        strcpy(tune.tuning.name, "net.tcp.rx_pool_bytes");
        check(!tunix_network_management(writer, &tune) && tune.tuning.value == value,
              "TCP service pool budget override and restoration");
    }
    tunix_net_message snapshot{};
    snapshot.version = TUNIX_NET_VERSION;
    snapshot.size = sizeof(snapshot);
    snapshot.operation = TU_NET_SNAPSHOT;
    check(!tunix_network_management(reader, &snapshot) && snapshot.generation &&
              snapshot.count >= 5,
          "typed configuration snapshot");
    const auto original = snapshot;
    snapshot.operation = TU_NET_REPLACE;
    check(tunix_network_management(reader, &snapshot) == -1 && errno == EPERM,
          "inspection cannot configure");
    auto& alias = snapshot.records[snapshot.count++];
    alias = {};
    alias.kind = TU_NET_ADDRESS;
    alias.interface_id = 2;
    for (unsigned i = 0; i < snapshot.count; ++i)
        if (snapshot.records[i].kind == TU_NET_LINK && snapshot.records[i].interface_id == 2)
            alias.attachment = snapshot.records[i].attachment;
    alias.address = 0x0a000b09;
    alias.prefix = 24;
    constexpr uint32_t last_alias = 0x0a000b18;
    for (uint32_t address = alias.address + 1; address <= last_alias; ++address) {
        auto& extra = snapshot.records[snapshot.count++];
        extra = alias;
        extra.address = address;
    }
    check(!tunix_network_management(writer, &snapshot) &&
              snapshot.generation == original.generation + 1,
          "generation-checked commit of sixteen IPv4 aliases");
    interface_addresses_live(0x0a000b09, 16);
    auto continuation = snapshot;
    continuation.operation = TU_NET_SNAPSHOT;
    continuation.cursor = original.count;
    continuation.count = 0;
    check(!tunix_network_management(reader, &continuation) && continuation.count == 16 &&
              !continuation.cursor && continuation.records[15].address == last_alias,
          "IPv4 snapshot resumes at the exact record");
    continuation.cursor = original.count;
    continuation.generation = original.generation;
    check(tunix_network_management(reader, &continuation) == -1 && errno == EAGAIN,
          "IPv4 continuation refuses a changed generation");
    auto stale = original;
    stale.operation = TU_NET_REPLACE;
    check(tunix_network_management(writer, &stale) == -1 && errno == EAGAIN,
          "stale replacement refused");
    int socket_fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(35731);
    address.sin_addr.s_addr = htonl(last_alias);
    check(socket_fd >= 0 &&
              !bind(socket_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)),
          "bind secondary address");
    auto removal = original;
    removal.operation = TU_NET_REPLACE;
    removal.generation = snapshot.generation;
    check(tunix_network_management(writer, &removal) == -1 && errno == EBUSY,
          "bound address removal requires closing socket");
    tunix_net_message move{};
    move.version = TUNIX_NET_VERSION;
    move.size = sizeof(move);
    move.operation = TU_NET_SNAPSHOT;
    check(!tunix_network_management(reader, &move), "snapshot before address move");
    move.operation = TU_NET_REPLACE;
    for (unsigned i = 0; i < move.count; ++i) {
        const auto& link = move.records[i];
        if (link.kind != TU_NET_LINK || link.interface_id != 3)
            continue;
        bool moved = false;
        for (unsigned n = 0; n < move.count; ++n) {
            auto& record = move.records[n];
            if (record.kind == TU_NET_ADDRESS && record.address == last_alias) {
                record.interface_id = link.interface_id;
                record.attachment = link.attachment;
                moved = true;
                break;
            }
        }
        check(moved && tunix_network_management(writer, &move) == -1 && errno == EBUSY,
              "bound address cannot move to another attachment");
        break;
    }
    close(socket_fd);
    // Prepaid socket release is serviced fairly alongside administrative calls.
    int result = -1;
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        result = tunix_network_management(writer, &removal);
        if (!result || errno != EBUSY)
            break;
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    check(!result, "address removal after endpoint retirement");
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        snapshot = {};
        snapshot.version = 1;
        snapshot.size = sizeof(snapshot);
        snapshot.operation = TU_NET_SNAPSHOT;
        check(!tunix_network_management(reader, &snapshot) && snapshot.count == original.count,
              "successive owner barriers have distinct epochs");
    }
    const int narrowed = dup(writer);
    check(narrowed >= 0 && !tunix_fd_rights_limit(narrowed, TU_RIGHT_READ),
          "management attenuation");
    snapshot.operation = TU_NET_REPLACE;
    check(tunix_network_management(narrowed, &snapshot) == -1,
          "attenuated management cannot mutate");
    close(narrowed);
    const auto child = fork();
    check(child >= 0, "management delegation fork");
    if (!child) {
        check(!tunix_cap_enter(), "management child confinement");
        check(tunix_network_management_open(TUNIX_NET_INSPECT) == -1 && errno == EPERM,
              "confined ambient management denied");
        ifaddrs* denied = nullptr;
        check(getifaddrs(&denied) == -1 && errno == EPERM && !denied,
              "interface inspection respects confinement");
        snapshot.operation = TU_NET_SNAPSHOT;
        check(!tunix_network_management(reader, &snapshot),
              "delegated inspection works in confinement");
        _exit(0);
    }
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "management delegation child");
    const auto unprivileged = fork();
    check(unprivileged >= 0, "management nonroot fork");
    if (!unprivileged) {
        check(!setuid(1000), "management nonroot identity");
        interface_addresses_live(0x0a000b09, 0);
        check(tunix_network_management_open(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE) == -1 &&
                  errno == EPERM,
              "nonroot ambient configuration denied");
        _exit(0);
    }
    check(waitpid(unprivileged, &status, 0) == unprivileged && WIFEXITED(status) &&
              !WEXITSTATUS(status),
          "management nonroot admission child");
    // Run the installed utility through exec, retaining only socket-use context;
    // it must obtain its own administrative descriptor and generation.
    char device[16]{};
    for (unsigned i = 0; i < snapshot.count; ++i)
        if (snapshot.records[i].kind == TU_NET_LINK && snapshot.records[i].interface_id == 2)
            memcpy(device, snapshot.records[i].name, sizeof(device));
    const char* actions[]{"add", "del"};
    for (const char* action : actions) {
        const auto utility = fork();
        check(utility >= 0, "ip utility fork");
        if (!utility) {
            char* arguments[]{const_cast<char*>("ip"),
                              const_cast<char*>("addr"),
                              const_cast<char*>(action),
                              const_cast<char*>("10.0.11.19/24"),
                              const_cast<char*>("dev"),
                              device,
                              nullptr};
            char* environment[]{nullptr};
            execve("/bin/ip", arguments, environment);
            _exit(127);
        }
        check(waitpid(utility, &status, 0) == utility && WIFEXITED(status) && !WEXITSTATUS(status),
              "installed ip address mutation");
    }
    tunix_net_message dump{};
    dump.version = TUNIX_NET_VERSION;
    dump.size = sizeof(dump);
    dump.operation = TU_NET_CONFIG_DUMP;
    network_admin::Records saved;
    check(network_admin::inventory(reader, dump, saved), "IPv4 static policy dump");
    const auto* link = network_admin::link(saved, device);
    check(link, "IPv4 bulk fixture link");
    network_admin::Records expanded;
    for (const auto& record : saved)
        check(expanded.append(record), "copy IPv4 static policy");
    tunix_net_record extra{};
    extra.interface_id = link->interface_id;
    extra.attachment = link->attachment;
    extra.kind = TU_NET_ADDRESS;
    extra.prefix = 24;
    constexpr unsigned aliases = 128;
    for (unsigned i = 0; i < aliases; ++i) {
        extra.address = 0x0a000b40 + i;
        check(expanded.append(extra), "allocate IPv4 alias fixture");
    }
    tunix_net_vector vector{TUNIX_NET_VERSION,
                            sizeof(vector),
                            TU_NET_VECTOR_IPV4,
                            0,
                            dump.provider,
                            dump.generation,
                            0,
                            0,
                            0,
                            -1,
                            0};
    check(!network_admin::replace(reader, vector, expanded) && errno == EPERM,
          "IPv4 vector requires configure rights");
    const int object = tunix_shm_create(4096, 0);
    check(object >= 0, "IPv4 unsealed vector fixture");
    vector.records_fd = object;
    vector.count = 1;
    check(tunix_network_replace_vector(writer, &vector) == -1 && errno == EINVAL,
          "IPv4 vector requires a write seal");
    close(object);
    auto& tail = expanded[expanded.count - 1];
    tail.mtu = 1;
    check(!network_admin::replace(writer, vector, expanded) && errno == EINVAL,
          "IPv4 vector validates records beyond the first page before publication");
    tail.mtu = 0;
    check(network_admin::replace(writer, vector, expanded), "oversized IPv4 atomic replacement");
    check(!network_admin::replace(writer, vector, saved) && errno == EAGAIN,
          "stale IPv4 vector cannot overwrite a new generation");

    dump.cursor = dump.generation = dump.count = 0;
    network_admin::Records observed;
    check(network_admin::inventory(reader, dump, observed) && observed.count == expanded.count &&
              observed[observed.count - 1].address == extra.address,
          "IPv4 paged static dump includes all records");
    interface_addresses_live(0x0a000b40, aliases);
    vector.generation = dump.generation;
    check(network_admin::replace(writer, vector, saved), "restore original IPv4 policy");
    puts("network IPv4 capacity: 128 atomic aliases, paged policy and restore passed");
    close(reader);
    close(writer);
    puts(
        "network management: authority, generations, aliases, owner barriers and busy removal passed");
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/service_policy.hpp>
#include <kernel/edu_policy.hpp>
#include <kernel/virtio_gpu_policy.hpp>
#include <kernel/rtl8169_policy.hpp>
#include <tunix/internal/account_ids.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace kernel;
using namespace kernel::service_policy;

int main() {
    assert(validate_compiled());
    namespace id = tunix::accounts::core;
    const auto& supervisor = *lookup(Role::init);
    for (size_t i = 0; i < supervisor.launch_count; ++i) {
        const auto& entry = *launch(supervisor.launches[i]);
        assert(entry.uid == entry.gid && entry.uid < tunix::accounts::system_min);
        assert(entry.uid != 9 && entry.uid != 10 && entry.uid != id::greeter);
    }
    assert(launch(Role::device_policy)->uid == id::device);
    assert(launch(Role::gpu_driver)->uid == id::gpu);
#if TUNIX_N100_NIC
    assert(launch(Role::nic_driver)->device_policy == device::nic::rtl8169_policy.id);
    assert(!strcmp(launch(Role::nic_driver)->executable, "/usr/libexec/drivers/rtl8169-drv"));
#endif
    const auto* rtl = eligible_device(*lookup(Role::nic_driver), device::nic::rtl8169_policy.id,
                                      device::nic::rtl8169_policy.limits);
    assert(rtl && rtl->policy == &device::nic::rtl8169_policy);
    assert(lookup(Role::nic_driver)->per_instance.dma_bytes >= rtl->limits.dma_bytes);
    assert(!lookup(Role::none) && !lookup(Role(0xffffffff)));
    const auto& gpu = *lookup(Role::gpu_driver);
    const auto& gpu_policy = device::gpu::virtio_policy;
    auto display = *launch(Role::gpu_driver);
    assert(!display.executable[0] && !display.device_policy && !valid_launch(gpu, display));
    strcpy(display.executable, "/usr/libexec/drivers/test-display-drv");
    display.device_policy = gpu_policy.id;
    assert(valid_launch(gpu, display));
    assert(may_launch(*lookup(Role::init), gpu.role));
    assert(eligible_device(gpu, gpu_policy.id, gpu_policy.limits));
    assert(!eligible_device(*lookup(Role::nic_driver), gpu_policy.id, gpu_policy.limits));
    assert(!eligible_device(gpu, device::edu::policy.id, device::edu::policy.limits));
    assert(!eligible_device(gpu, rtl->policy->id, rtl->limits));
    assert(!may_launch(gpu, gpu.role) && !gpu.endpoint_count);
    const auto& manager = *lookup(Role::device_policy);
    const auto& manager_launch = *launch(Role::device_policy);
    assert(valid_launch(manager, manager_launch) && may_launch(*lookup(Role::init), manager.role));
    assert(manager.instances == 1 && !manager.device_count && !manager.launch_count &&
           !manager.endpoint_count && !manager.total.device_grants && !manager.total.dma_bytes &&
           !manager.total.publications && !manager.total.irq_routes);
    assert(!strcmp(manager_launch.executable, "/sbin/device-srv"));
    assert(!may_launch(manager, Role::nic_driver) && !may_launch(manager, Role::gpu_driver));
    const auto& storage = *lookup(Role::storage);
    const auto& storage_launch = *launch(Role::storage);
    assert(storage.instances == 1 && !storage.device_count && !storage.launch_count &&
           !storage.endpoint_count && !storage.total.device_grants && !storage.total.dma_bytes &&
           valid_launch(storage, storage_launch));
    assert(storage_launch.uid == 8 && storage_launch.gid == 8 &&
           !strcmp(storage_launch.executable, "/sbin/storage-srv"));
    assert(!may_launch(storage, Role::users) && !may_launch(storage, Role::storage));
    const auto& users = *lookup(Role::users);
    auto user_entry = *launch(Role::users);
    assert(valid_launch(users, user_entry) && users.instances == 1 && !users.device_count &&
           !users.launch_count && !users.endpoint_count && !users.total.device_grants);
    assert(!user_entry.uid && !user_entry.gid);
    user_entry.uid = 1;
    assert(!valid_launch(users, user_entry));
    auto nonroot_entry = *launch(Role::terminal);
    nonroot_entry.uid = 0;
    assert(!valid_launch(*lookup(Role::terminal), nonroot_entry));
    auto init = *lookup(Role::init);
    assert(may_launch(init, Role::users) && may_launch(init, Role::storage) &&
           !may_launch(users, Role::users));
    assert(may_launch(init, Role::nic_driver));
    assert(valid_launch(*lookup(Role::nic_driver), *launch(Role::nic_driver)));
    assert(may_launch(init, Role::terminal));
    const auto& terminal = *lookup(Role::terminal);
    auto software_entry = *launch(Role::terminal);
    assert(valid_launch(terminal, software_entry));
    assert(!terminal.device_count && !terminal.launch_count && terminal.instances == 1);
    assert(!instance_fits(1, terminal));
    software_entry.device_policy = device::edu::policy.id;
    assert(!valid_launch(terminal, software_entry));
    const auto& input = *lookup(Role::input);
    assert(may_launch(init, Role::input) && valid_launch(input, *launch(Role::input)));
    assert(!input.device_count && !input.launch_count && input.instances == 1);
    assert(!instance_fits(1, input) && !may_launch(input, Role::terminal));
    auto input_entry = *launch(Role::input);
    input_entry.device_policy = device::edu::policy.id;
    assert(!valid_launch(input, input_entry));
    const auto& stream = *lookup(Role::stream);
    assert(may_launch(init, Role::stream) && valid_launch(stream, *launch(Role::stream)));
    assert(stream.instances == 2 && !stream.device_count && !stream.launch_count &&
           !stream.endpoint_count && !stream.per_instance.publications);
    assert(!may_launch(stream, Role::init) && !may_launch(stream, Role::terminal));
    const auto& network = *lookup(Role::network);
    assert(may_launch(init, Role::network) && valid_launch(network, *launch(Role::network)));
    assert(network.instances == 2 && !network.device_count && !network.launch_count &&
           !network.endpoint_count && !network.total.device_grants && !network.total.dma_bytes);
    assert(!may_launch(network, Role::nic_driver) && !may_launch(network, Role::network));
    const Role test_launches[]{Role::edu_driver};
    init.launches = test_launches;
    init.launch_count = 1;
    const auto& edu = *lookup(Role::edu_driver);
    assert(!launch(Role::init) && !launch(Role::none));
    const auto& entry = *launch(Role::edu_driver);
    assert(valid_launch(edu, entry) && !valid_launch(init, entry));
    const auto bad_launch = [&](auto mutate) {
        auto value = entry;
        mutate(value);
        assert(!valid_launch(edu, value));
    };
    bad_launch([](auto& e) { e.uid = 0; });
    bad_launch([](auto& e) { e.gid = UINT32_MAX; });
    bad_launch([](auto& e) { e.uid = tunix::accounts::system_min; });
    bad_launch([](auto& e) { e.gid = tunix::accounts::login_min; });
    bad_launch([](auto& e) { e.umask = 01000; });
    bad_launch([](auto& e) { e.device_policy++; });
    bad_launch([](auto& e) { e.executable[0] = 'x'; });
    bad_launch([](auto& e) { memset(e.bootstrap, 'x', sizeof(e.bootstrap)); });
    bad_launch([](auto& e) { e.device_entry[0] = 0; });
    bad_launch([](auto& e) { e.endpoint[0] = '*'; });
    assert(may_launch(init, Role::edu_driver));
    assert(!may_launch(init, Role::init) && !may_launch(init, Role::none));
    assert(!may_launch(edu, Role::init) && !may_launch(edu, Role::edu_driver));
    assert(instance_fits(0, init) && !instance_fits(1, init));
    assert(instance_fits(1, edu) && !instance_fits(2, edu));
    assert(!instance_fits(UINT32_MAX, edu));

    auto limits = device::edu::policy.limits;
    const auto* rule = eligible_device(edu, device::edu::policy.id, limits);
    assert(rule && rule->policy == &device::edu::policy);
    assert(!eligible_device(init, device::edu::policy.id, limits));
    assert(!eligible_device(edu, 0, limits) && !eligible_device(edu, UINT64_MAX, limits));
    limits.dma_bytes = 4096;
    limits.iova.end = limits.iova.begin + 4096;
    limits.dma_access = device::device_write;
    assert(eligible_device(edu, device::edu::policy.id, limits));
    const auto denied_limits = [&](auto change) {
        auto value = device::edu::policy.limits;
        change(value);
        assert(!eligible_device(edu, device::edu::policy.id, value));
    };
    denied_limits([](auto& v) { v.dma_bytes += 4096; });
    denied_limits([](auto& v) { ++v.dma_objects; });
    denied_limits([](auto& v) { ++v.irq_routes; });
    denied_limits([](auto& v) { v.dma_access |= 4; });
    denied_limits([](auto& v) { v.iova.begin = 0; });
    denied_limits([](auto& v) { v.iova.end += 4096; });
    denied_limits([](auto& v) { v.dma_bytes = 0; });

    // An eligibility match cannot bypass either budget. A quarantined first
    // grant still exhausts its instance; two retained grants exhaust the role.
    assert(fits({}, edu.per_instance, edu.per_instance));
    assert(!fits(edu.per_instance, edu.per_instance, edu.per_instance));
    assert(fits(edu.per_instance, edu.per_instance, edu.total));
    assert(!fits(edu.total, edu.per_instance, edu.total));
    assert(!fits({}, edu.per_instance, init.total));
    constexpr uint64_t Budget::* fields[]{&Budget::device_grants, &Budget::dma_bytes,
                                          &Budget::dma_objects, &Budget::irq_routes,
                                          &Budget::publications};
    for (auto field : fields) {
        Budget used{}, extra{}, ceiling{};
        used.*field = UINT64_MAX;
        ceiling.*field = UINT64_MAX;
        assert(fits(used, extra, ceiling));
        extra.*field = 1;
        assert(!fits(used, extra, ceiling));
        used.*field = UINT64_MAX - 1;
        assert(fits(used, extra, ceiling));
        ceiling.*field = 0;
        assert(!fits(used, {}, ceiling));
        assert(!fits({}, extra, ceiling));
    }

    Profile entries[]{init, edu};
    const auto valid = [&] { return valid_registry(entries, 2); };
    assert(valid());
    assert(!valid_registry(nullptr, 2) && !valid_registry(entries, 0));
    assert(!valid_registry(entries, kernel::service_image::role_count + 1));
    assert(!valid_registry(entries, 1)); // Init's target must exist.
    const auto bad_profile = [&](auto change) {
        entries[1] = edu;
        change(entries[1]);
        assert(!valid());
        entries[1] = edu;
    };
    bad_profile([](auto& p) { p.role = Role::none; });
    bad_profile([](auto& p) { p.role = Role(kernel::service_image::role_count + 1); });
    bad_profile([](auto& p) { p.role = Role::init; });
    bad_profile([](auto& p) { ++p.abi; });
    bad_profile([](auto& p) { p.instances = 0; });
    bad_profile([](auto& p) { p.devices = nullptr; });
    bad_profile([](auto& p) { p.device_count = 0; });
    bad_profile([](auto& p) {
        --p.total.dma_bytes;
        p.total.dma_bytes /= 2;
    });
    bad_profile([](auto& p) { p.per_instance.dma_bytes = 4096; });
    bad_profile([](auto& p) { p.per_instance.publications = p.total.publications = 1; });
    bad_profile([](auto& p) { p.launch_count = 1; });
    bad_profile([](auto& p) { p.endpoint_count = 1; });
    Role targets[]{Role::edu_driver, Role::edu_driver};
    entries[0].launches = targets;
    entries[0].launch_count = 2;
    assert(!valid());
    entries[0].launch_count = 1;
    targets[0] = Role::init;
    assert(!valid());
    targets[0] = Role::none;
    assert(!valid());
    entries[0] = init;

    DeviceRule devices[]{*rule, *rule};
    entries[1].devices = devices;
    entries[1].device_count = 2;
    assert(!valid());
    entries[1].device_count = 1;
    devices[0].limits.dma_access = 4;
    assert(!valid());
    devices[0] = *rule;
    devices[0].policy = nullptr;
    assert(!valid());
    entries[1] = edu;
    // An ID cannot alias a different reviewed hardware policy across roles.
    auto policy_copy = device::edu::policy;
    DeviceRule alias{&policy_copy, policy_copy.limits};
    entries[0].devices = &alias;
    entries[0].device_count = 1;
    entries[0].per_instance = entries[0].total = edu.per_instance;
    assert(!valid());
    alias.policy = &device::edu::policy;
    assert(valid());
    entries[0] = init;

    // Synthetic protected endpoint: tests the production checker without
    // inventing a real OS endpoint for the current private-scope EDU demo.
    EndpointRule publisher{"test.endpoint", 1, publish};
    EndpointRule client{"test.endpoint", 1, connect};
    assert(!may_use_endpoint(init, publisher) && !may_use_endpoint(edu, client));
    entries[0].endpoints = &client;
    entries[0].endpoint_count = 1;
    entries[1].instances = 1;
    entries[1].endpoints = &publisher;
    entries[1].endpoint_count = 1;
    entries[1].per_instance.publications = entries[1].total.publications = 1;
    assert(valid());
    assert(may_use_endpoint(entries[0], client));
    assert(!may_use_endpoint(entries[0], publisher));
    assert(may_use_endpoint(entries[1], publisher));
    assert(!may_use_endpoint(entries[1], client));
    auto request = client;
    request.rights |= publish;
    assert(!may_use_endpoint(entries[0], request));
    request = client;
    ++request.protocol_version;
    assert(!may_use_endpoint(entries[0], request));
    request = client;
    request.name[0] = 'x';
    assert(!may_use_endpoint(entries[0], request));
    const auto bad_endpoint = [&](auto change) {
        auto original = publisher;
        change(publisher);
        assert(!valid());
        publisher = original;
    };
    bad_endpoint([](auto& e) { e.rights = 4; });
    bad_endpoint([](auto& e) { e.rights = 0; });
    bad_endpoint([](auto& e) { e.protocol_version = 0; });
    bad_endpoint([](auto& e) { ++e.protocol_version; });
    bad_endpoint([](auto& e) { e.name[0] = '/'; });
    bad_endpoint([](auto& e) { e.name[63] = 'x'; });
    bad_endpoint([](auto& e) { memset(e.name, 'x', sizeof(e.name)); });
    bad_endpoint([](auto& e) { memset(e.name, 0, sizeof(e.name)); });
    bad_endpoint([](auto& e) { e.rights = connect; }); // No publisher.
    client.rights = publish;
    entries[0].per_instance.publications = entries[0].total.publications = 1;
    assert(!valid()); // Conflicting publishers.
    entries[0] = init;
    EndpointRule services[24]{};
    for (unsigned i = 0; i < sizeof(services) / sizeof(services[0]); ++i) {
        services[i] = publisher;
        services[i].name[0] = char('a' + i);
    }
    entries[1].endpoints = services;
    entries[1].endpoint_count = sizeof(services) / sizeof(services[0]);
    entries[1].per_instance.publications = entries[1].total.publications =
        entries[1].endpoint_count;
    assert(valid());
    assert(may_use_endpoint(entries[1], services[23]));
    services[23] = services[0];
    assert(!valid());
    entries[1].per_instance.publications = entries[1].total.publications = 1;
    EndpointRule duplicate[]{publisher, publisher};
    entries[1].endpoints = duplicate;
    entries[1].endpoint_count = 2;
    assert(!valid());
    entries[1].endpoints = &publisher;
    entries[1].endpoint_count = 1;
    entries[1].instances = 2;
    assert(!valid());
    puts("service-policy: compiled ceilings, narrowing, overflow and registry denial passed");
}

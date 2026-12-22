# Services, capabilities and IPC {#guide_services}

Authority, transport protocols and lifecycle rules for isolated services. For a first implementation, start with [writing a native service](../native-services.md).

## Authority and launch

- @subpage md_docs_2service-identity "Service identity and initial kernel authority"
- @subpage capability_profiles "Administrator-approved capability profiles"
- @subpage md_docs_2service-execution "Service execution contract and implementation scope"
- @subpage md_docs_2service-authority-audit "Service dispatch authority audit"
- @subpage core_integration_audit "Service ownership across fork, exec and restart"

## IPC, dispatch and dependent services

- @subpage md_docs_2ipc "IPC architecture and contracts"
- @subpage unix_direct "Direct Unix stream I/O"
- @subpage desktop_bus "D-Bus and desktop services"
- @subpage md_docs_2ipc-sizing "POSIX and System V IPC resource limits"
- @subpage md_docs_2service-dispatch "Service-backed libc I/O"
- @subpage md_docs_2checked-copy "Recoverable userspace copies"
- @subpage md_docs_2service-events "Shared events and descriptor waiting"
- @subpage md_docs_2service-dependencies "Bounded asynchronous service dependencies"
- @subpage md_docs_2service-benchmark "Benchmarking service calls"

## Network workers and NIC transport

- @subpage md_docs_2network-runtime "Network owner-runtime foundations"
- @subpage md_userspace_2services_2network_2nic-contract "NIC SQ/CQ v1 private contract"
- @subpage md_docs_2nic-notifications "NIC directional shared notifications"
- @subpage md_docs_2network-benchmark "Benchmarking network scaling"

## Socket calls and data transfer

- @subpage md_userspace_2services_2network_2socket-contract "Socket broker v1 contract"
- @subpage md_docs_2network-direct "Direct socket I/O"
- @subpage md_docs_2network-udp "UDP sockets and network contexts"
- @subpage md_docs_2network-tcp "TCP adaptation"
- @subpage md_docs_2tcp-ack "TCP ACK and receive-window policy"

## Addressing, routing and name resolution

- @subpage md_docs_2network-internet "Internet layer"
- @subpage md_docs_2network-ipv6 "IPv6, Neighbor Discovery and DHCPv6"
- @subpage md_docs_2network-dns "DNS resolver and native requests"
- @subpage md_docs_2network-configuration "Network configuration and administration"
- @subpage md_docs_2httpget "Plain HTTP downloads"

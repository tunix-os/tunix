# Network stack evaluation and proposed integration

Source comparison retained from the initial evaluation. The user subsequently
selected a larger, scalable native-port direction; the earlier lwIP recommendation
is superseded by [the FreeBSD-derived service proposal](network-service-plan.md).
Initial scope now explicitly includes ARP, IPv4, TCP, UDP and ICMP.

## Evaluated sources

| Candidate | Useful properties | Tunix integration cost |
| --- | --- | --- |
| FreeBSD TCP/IP | Mature protocol behavior and BSD socket semantics; useful reference for lifecycle and errors | TCP input depends on mbufs, UMA, VNET, routing, socket buffers and kernel synchronization. A userspace import needs a substantial compatibility environment. |
| Linux TCP/IP | Extensive protocol and congestion-control work; useful behavioral reference | TCP input depends on Linux memory, socket, routing, RCU and other infrastructure. Importing it is a kernel-environment port, not linking a standalone library. |
| F-Stack | Demonstrates a FreeBSD-derived stack in userspace | Its DPDK and host integration are not Tunix's isolated NIC driver transport. Replacing those assumptions is a separate port. |
| lwIP | Standalone protocol core; raw callback API separates packet I/O from socket wrappers | Small platform adapter, explicit resource limits and timer integration. Raw API requires serialized ownership; it does not provide Tunix FD semantics or multicore flow scaling. |

Source inspection used [FreeBSD tcp_input.c](https://github.com/freebsd/freebsd-src/blob/main/sys/netinet/tcp_input.c),
[Linux tcp_input.c](https://github.com/torvalds/linux/blob/master/net/ipv4/tcp_input.c),
[F-Stack's architecture and setup](https://github.com/F-Stack/f-stack), and
[lwIP 2.2.1 TCP input](https://github.com/lwip-tcpip/lwip/blob/STABLE-2_2_1_RELEASE/src/core/tcp_in.c).
The [lwIP API description](https://github.com/lwip-tcpip/lwip/blob/STABLE-2_2_1_RELEASE/doc/doxygen/main_page.h)
explicitly describes callback ownership and distinguishes its raw API from raw
packet sockets. These are integration assessments, not performance measurements
or comprehensive security audits of the stacks.

## Revised direction

Port selected FreeBSD protocol code to native Tunix interfaces, preserving
recognizable algorithms and explicit provenance. A small internal adaptation
layer is useful; a broad FreeBSD kernel emulation layer is not the goal. Linux
remains a behavioral and interoperability reference. No stack is imported yet.
The [new plan](network-service-plan.md) covers ownership, multiple protocol workers,
NIC transport changes, socket semantics and staged validation.

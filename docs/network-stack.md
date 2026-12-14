# Network stack (IPv4, UDP, TCP, DHCP, sockets)

Roadmap track E1 (tickets NET-1 to NET-5 in [backlog.md](backlog.md)). Drivers and the interface layer are in
[drivers/network.md](drivers/network.md); the socket syscalls are listed in [linux-abi.md](linux-abi.md#sockets).

## Layers
```
kernel/linux/socket_syscalls.c   socket(), bind(), sendmsg(), ... generic dispatch to a socket family
kernel/linux/inet_socket.c       AF_INET datagram family (UDP, raw), shared SOL_SOCKET/SOL_IP options
kernel/linux/tcp_socket.c        AF_INET stream family (TCP options, poll, blocking rules)
kernel/linux/network_ioctl.c     SIOCGIF* / SIOCSIF* interface ioctls
kernel/linux/netlink_socket.c    AF_NETLINK: rtnetlink requests, dumps and notifications, uevent and generic sockets
kernel/linux/generic_netlink.c   NETLINK_GENERIC family registry and the nlctrl controller
kernel/net/tcp/tcp.c             TCP (RFC 9293) state machine, timers, congestion control
kernel/net/udp/udp.c             UDP port table, datagram queues
kernel/net/core/raw.c            raw IPv4 sockets (ping)
kernel/net/core/icmp.c           echo, errors, error demultiplexing to UDP/TCP
kernel/net/core/ipv4.c           validation, routing, fragmentation and reassembly
kernel/net/core/route.c          routing table, path MTU cache
kernel/net/core/neighbour.c      ARP and the neighbour cache
kernel/net/core/dhcp.c           DHCP client per interface, resolv.conf
kernel/net/core/net.c            Ethernet input, network thread, link changes
kernel/net/core/network_interface.c  interfaces (lo + drivers), ifindexes, deferred frame queue
```
Every syscall and the network thread hold the kernel lock, so the stack needs no locks of its own. Interrupt handlers
only call `network_request_service()`.

## Network thread and timers
The thread polls interfaces, processes deferred frames, refreshes links and runs expired timers. Then it sleeps until
the next interrupt or the earliest timer deadline. A socket whose readiness changes is woken at once through the wait
queue its UDP, raw or TCP object points to (`network_socket_wakeup`); no other socket is disturbed.
Timers (`network_timer.c`) live in an AVL tree ordered by millisecond deadline; arming a timer that becomes the
earliest wakes the thread. With nothing pending the stack costs no wakeups (rule 5).

Frames sent to `lo` and frames from the Linux driver shim go through a deferred queue, so a send never recurses into
the receive path. Socket syscalls drain that queue before they return (`deliver_looped_back_frames`), so a datagram
sent to 127.0.0.1 is readable as soon as `sendto` returns, as on Linux.

## IPv4, ARP and ICMP
- Input checks length, version, header checksum and source address, accepts unicast to any local address, the subnet
  and limited broadcast, and drops everything else. Malformed frames are counted, never crash (boot self-test sends
  10 crafted frames: `[net] self-test malformed frames dropped (10 of 10)`).
- Reassembly follows RFC 815: at most 64 queues, 256 KiB in total, 30 s timeout; overlapping fragments drop the datagram.
  Output fragments to the route MTU; with DF set the send fails with `EMSGSIZE`.
- The neighbour cache has Linux's INCOMPLETE, REACHABLE, STALE and PROBE states. Unresolved destinations queue up to 3
  packets; retries run on timers, so a send never blocks on ARP. An address change sends a gratuitous ARP.
- ICMP answers echo requests (not to broadcasts), sends unreachable and time-exceeded errors under the RFC 1122 rules,
  and passes received errors to UDP and TCP with Linux's `icmp_err_convert` errno table. Fragmentation-needed updates
  the path MTU cache (RFC 1191).
- Raw sockets (`SOCK_RAW`) receive whole datagrams with the IP header, support `IP_HDRINCL` and `ICMP_FILTER`.
  `SOCK_DGRAM`/`IPPROTO_ICMP` returns `EACCES`, as Linux does with the default `ping_group_range`.

## Routing
`route.c` holds the main table with longest-prefix match. Interface addresses add a subnet route (`RTPROT_KERNEL`),
DHCP adds the default route and option-121 routes (`RTPROT_DHCP`, metric 100). Destinations that are local addresses
route through `lo`. `SO_BINDTODEVICE` forces the interface and uses the gateway when a route through it exists.
`/proc/net/route` lists the table in Linux's format (busybox `route`, `netstat -r`). Removing an interface address
removes the routes through that interface, as Linux's `fib_del_ifaddr` does.

## UDP
Ports hash into 64 buckets; ephemeral ports are random in 32768-60999. Delivery picks the best-matching socket for
unicast and every matching socket for broadcast; no match sends a port-unreachable. Each queued datagram costs its
length plus 256 bytes against `SO_RCVBUF`. ICMP errors set the pending error of connected sockets, and of unconnected
ones with `IP_RECVERR` (glibc's resolver sets it). There is no error queue: `MSG_ERRQUEUE` finds it empty.

## TCP
`tcp.c` is a full RFC 9293 implementation:
- RTO per RFC 6298 (Karn's rule, 200 ms minimum as Linux, 120 s maximum), slow start, congestion avoidance and fast
  retransmit/recovery (RFC 5681, NewReno partial acks per RFC 6582), initial window 10 segments (RFC 6928).
- RFC 5961 challenge ACKs for in-window RST and SYN, RFC 6528 initial sequence numbers (SipHash of the 4-tuple plus a
  4 µs clock), MSS option only (window scaling, SACK and timestamps are ticket NET-6).
- Persist timer, keepalive (`SO_KEEPALIVE`, `TCP_KEEPIDLE/INTVL/CNT`), delayed ACKs, Nagle with `TCP_NODELAY` and
  `TCP_CORK`, TIME_WAIT of 60 s, orphaned FIN_WAIT_2 timeout of 60 s, `SO_LINGER {1, 0}` abort.
- Closing with unread data sends RST (RFC 9293 3.10.4), as Linux does.
- Send and receive buffers are byte rings that grow on demand and are freed when empty; out-of-order segments wait in
  a sorted list. Connections come from a slab cache and live in a 256-bucket 4-tuple hash keyed with the boot secret.
- `/proc/sys/net/ipv4/tcp_ocarina_debug_drop_percent` (0-100) drops that share of received segments, for loss tests.

## DHCP and name resolution
`dhcp.c` runs the RFC 2131 client per Ethernet interface: INIT, SELECTING, REQUESTING, BOUND, RENEWING (unicast to the
server at T1), REBINDING (broadcast at T2), INIT-REBOOT after a link bounce. A lost link pauses the lease; an expired
lease removes the address and routes. Options 1, 3, 6, 15, 26, 42, 51, 54, 58, 59 and 121 are parsed with bounds
checks. The lease writes `/etc/resolv.conf` (`search` + `nameserver` lines) atomically through a temporary file and
`rename`, and option 42 goes to `/run/systemd/timesyncd.conf.d/ocarina-dhcp.conf` for an NTP client.
Boot log: `[DHCP] eth0 (e1000): IP=10.0.2.15/24 gateway 10.0.2.2 lease 86400 s`; after a link bounce
`INIT-REBOOT, requesting 10.0.2.15` and `confirmed, IP=...`.

`network_shutdown()` (`net.c`) sends a DHCPRELEASE for every bound lease (RFC 2131 table 5: unicast to the server,
`ciaddr` set, options 53, 61 and 54 only) and flushes the transmit queues. The only reboot path today,
`reboot_to_firmware_setup` in `kernel/boot/boot_flow.c`, calls it after `vfs_sync_all`. Left for PWR-2: a `reboot(2)`
syscall and the ACPI poweroff and reboot sequence must call `network_shutdown()` too, and should wait for the driver
ring to drain; a server whose MAC is not in the ARP cache gets no release, since the reset does not wait for ARP.

The boot self-test runs the client against a scripted server on a private interface (4 s lease, T1 2 s, T2 3 s),
then leases again and releases. It prints `[DHCP] self-test: unicast renewal at T1, renewed, lease expired, released`.

## Interfaces
`network_interface.c` keeps the interfaces in an array of pointers sorted by ifindex, so a lookup by index is a binary
search. `lo` is always index 1; every later interface, native or a Linux shim netdev, takes the next index from one
counter that never goes back, as Linux hands out ifindexes. Shim netdevs that are not Ethernet interfaces (the hwsim
radiotap monitor) take an index from the same counter (`network_interface_allocate_index`). There are at most 32
interfaces. `network_interface_unregister` removes a device interface: it goes administratively down, its address,
routes, DHCP client and queued frames go, `RTM_DELLINK` is announced and the memory is freed.

`network_interface_set_up` sets `IFF_UP`. A driver with a `set_up` operation (the shim's netdevs) opens or closes the
device itself, which may sleep, and reports the result through `network_interface_set_administrative_up`; the caller
must not use the interface pointer afterwards, since it may have been removed meanwhile.

## Netlink
`netlink_socket.c` answers `NETLINK_ROUTE` requests straight from the interface list and the routing table, so
glibc `getifaddrs`, `if_nameindex` and `ip` see the same data as the `SIOCGIF*` ioctls. The first netlink socket
registers a change observer (`network_interface_set_change_observer`); every link or address change then becomes an
`RTM_NEWLINK`, `RTM_DELLINK`, `RTM_NEWADDR` or `RTM_DELADDR` message for the sockets in that group. With no listener
the observer returns at once. Each socket keeps a datagram queue limited by `SO_RCVBUF`; ABI details are in
[linux-abi.md](linux-abi.md#sockets).

Change requests (`RTM_NEWADDR`/`RTM_DELADDR`, `RTM_NEWROUTE`/`RTM_DELROUTE`, `RTM_NEWLINK` for `IFF_UP` and the MTU)
need `CAP_NET_ADMIN` (uid 0) and act through the same interface and route calls as DHCP. An interface holds one IPv4
address.

`NETLINK_GENERIC` requests go to `generic_netlink.c`. It answers the `nlctrl` controller itself and hands every other
family's requests to the family's receive callback; the Linux driver shim registers `nl80211` and `MAC80211_HWSIM`
there ([drivers/linux-driver-compatibility.md](drivers/linux-driver-compatibility.md#networking-and-wi-fi)).

## Randomness
`network_random.c` keys SipHash-2-4 with a secret from RDRAND (TSC when absent). It hashes the TCP and UDP tables and
makes ISNs, ephemeral ports, IP identifiers and DHCP transaction ids.

# Network stack (IPv4, IPv6, UDP, TCP, DHCP, sockets)

Roadmap track E1 (tickets NET-1 to NET-5 and NET-7 in [backlog.md](../backlog.md)). Drivers and the interface layer are in
[drivers/network.md](../drivers/network.md); the socket syscalls are listed in [linux-abi.md](linux-abi.md#sockets).

## Layers
```
kernel/compatibility/linux/network/socket_syscalls.c   socket(), bind(), sendmsg(), ... generic dispatch to a socket family
kernel/compatibility/linux/network/socket_family.c     calls into a family, under the network lock for the stack's families
kernel/compatibility/linux/network/inet/inet_socket.c       AF_INET and AF_INET6 datagram families (UDP, raw), shared SOL_SOCKET/SOL_IP/SOL_IPV6 options
kernel/compatibility/linux/network/inet/tcp_socket.c        AF_INET and AF_INET6 stream families (TCP options, poll, blocking rules)
kernel/compatibility/linux/network/network_ioctl.c     SIOCGIF* / SIOCSIF* interface ioctls
kernel/compatibility/linux/network/netlink/netlink_socket.c    AF_NETLINK: rtnetlink requests, dumps and notifications, uevent and generic sockets
kernel/compatibility/linux/network/netlink/rtnetlink_ipv6.c    rtnetlink IPv6 address and route messages and requests
kernel/compatibility/linux/network/netlink/generic_netlink.c   NETLINK_GENERIC family registry and the nlctrl controller
kernel/net/tcp/tcp.c             TCP (RFC 9293) state machine, timers, options, SACK recovery
kernel/net/tcp/congestion/tcp_cubic.c       CUBIC congestion avoidance (RFC 9438)
kernel/net/tcp/tcp_ranges.c      sequence range sets: out-of-order data and the SACK scoreboard
kernel/net/tcp/recovery/tcp_rack.c   RACK-TLP time-based loss detection and tail loss probes (RFC 8985)
kernel/net/filter/firewall.c       packet filter chains at ingress, local in, forward and local out
kernel/net/filter/conntrack/conntrack.c      connection tracking (5-tuple hash, TCP progress, Linux timeouts)
kernel/compatibility/linux/network/netlink/firewall_netlink.c  ocarina_fw generic netlink family: rules and policies
kernel/net/udp/udp.c             UDP port table, datagram queues
kernel/net/ip/ip.c             the IP layer as transports see it: either version, IPv4 addresses mapped
kernel/net/ip/raw.c            raw IPv4 and IPv6 sockets (ping, ping6)
kernel/net/ipv4/icmp/icmp.c           echo, errors, error demultiplexing to UDP/TCP
kernel/net/ipv6/icmpv6/icmpv6.c         ICMPv6 (RFC 4443): echo, rate-limited errors, Packet Too Big
kernel/net/ipv4/ipv4.c           validation, routing, fragmentation
kernel/net/ipv6/ipv6.c           extension-header walk, fragmentation, source selection hook
kernel/net/ip/reassembly.c     fragment queues shared by IPv4 and IPv6
kernel/net/ip/route.c          IPv4 routing table, path MTU cache of both versions
kernel/net/ipv6/ipv6_route.c     IPv6 routing table
kernel/net/core/neighbour/neighbour.c      ARP, NDP resolution and the neighbour cache of both versions
kernel/net/ipv6/icmpv6/ndp.c            neighbour discovery (RFC 4861) and the MLDv2 minimum
kernel/net/ipv6/addrconf/addrconf.c       IPv6 addresses: SLAAC, RFC 7217 and RFC 8981 identifiers, DAD, RFC 6724 source selection
kernel/net/ipv4/dhcp/dhcp.c           DHCP client per interface
kernel/net/ipv6/dhcpv6/dhcpv6.c         DHCPv6 client per interface (RFC 8415)
kernel/net/dns/resolver.c       /etc/resolv.conf from DHCP, DHCPv6 and router advertisements
kernel/net/core/network_procfs.c /proc/net/if_inet6, /proc/net/ipv6_route, IPv6 sysctls
kernel/net/core/net.c            Ethernet input, network thread, link changes
kernel/net/core/network_lock.c   the stack's own recursive sleeping lock
kernel/net/core/network_interface.c  interfaces (lo + drivers), ifindexes, deferred frame queue
```

## Locking
The stack has its own lock instead of the kernel lock (KLOCK-1 stage 5, [scheduler.md](scheduler.md#removing-the-kernel-lock-klock-1)):
- `network_lock` (`kernel/net/core/network_lock.c`) is a recursive sleeping mutex with FIFO hand-off. It guards every
  interface, route, neighbour, timer, socket table, UDP and raw queue and TCP connection. The network thread holds it
  for one service pass; socket calls hold it for the whole family call (`socket_family.c`), poll and `FIONREAD` for the
  readiness check, release for the teardown; the interface ioctls, rtnetlink requests, the firewall netlink family and
  the `/proc/net` files take it around their stack calls.
- A socket that waits drops it (`socket_wait` releases every level and takes them back), so a blocked `recv` never
  stalls the stack. Wake-ups go through the socket's wait queue, whose spinlock the waker takes under the network lock.
- Interrupt handlers never take it: they only call `network_request_service()`. Frames from the Linux driver shim and
  frames sent to `lo` go into the deferred queue, which has its own irqsave spinlock.
- Lock order: the network lock before wait-queue spinlocks. Code under the network lock may still take the kernel lock
  for what has not moved off it yet (the VFS when DHCP writes `/etc/resolv.conf`, netlink broadcasts, `SIGPIPE`). The
  kernel lock is dropped whenever its holder sleeps, so a thread that holds it and waits for the network lock cannot
  deadlock with one that holds the network lock and waits for it.
- A driver's `set_up` runs without the network lock, because the Linux shim reports the result from another thread.
- `network_lock_assert_held()` in the receive, transmit and timer entry points logs `network lock not held in <function>`;
  the smoke test counts that line as a crash.
- One lock for the whole stack is the first step: AF_INET traffic no longer serializes with files, futexes or other
  system calls, but two sockets still serialize with each other. Per-socket locks and hashed lookup locks, as Linux
  has, are the next step (backlog NET-LOCK).

## Network thread and timers
The thread polls interfaces, processes deferred frames, refreshes links and runs expired timers. Then it sleeps until
the next interrupt or the earliest timer deadline. A socket whose readiness changes is woken at once through the wait
queue its UDP, raw or TCP object points to (`network_socket_wakeup`); no other socket is disturbed.
Timers (`network_timer.c`) live in an AVL tree ordered by millisecond deadline; arming a timer that becomes the
earliest wakes the thread. With nothing pending the stack costs no wakeups (rule 5).

Frames sent to `lo` and frames from the Linux driver shim go through a deferred queue, so a send never recurses into
the receive path. Socket calls drain that queue before they drop the network lock (`socket_family.c`), so a datagram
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
- RTO per RFC 6298 (Karn's rule, 200 ms minimum as Linux, 120 s maximum), slow start (RFC 5681), initial window
  10 segments (RFC 6928). On a timeout cwnd drops to one segment and SND.NXT walks back over unSACKed data.
- Options negotiated on the SYN as Linux sends them: MSS, SACK permitted, timestamps and window scale. Window scaling
  (RFC 7323 2) uses the shift that offers `tcp_rmem[2]` (6 MiB, shift 7) unless `SO_RCVBUF` fixed the buffer; the right
  window edge never moves left. Timestamps (RFC 7323 3-5) use a millisecond clock with a random per-connection offset:
  RTT samples come from TSecr, PAWS drops old segments (with the 24-day idle rule), and a segment without timestamps on
  a timestamped connection is dropped (RFC 7323 3.2).
- SACK (RFC 2018): out-of-order data is written straight into the receive ring at its offset, and a binary-searched set
  of up to 64 sequence ranges (`tcp_ranges.c`, allocated only while there is a hole) records what arrived. ACKs carry
  the block of the latest segment first, then the others from the highest down (3 blocks with timestamps, else 4).
- Loss recovery is RFC 6675 with the same range set as the scoreboard: IsLost, SetPipe and NextSeg rules 1 to 3.
  Fast recovery waits until everything sent before a timeout is acknowledged (RFC 6675 5.1), and a timeout drops the
  scoreboard (RFC 2018 8). Peers without SACK get NewReno (RFC 6582).
- Loss detection with SACK is also RACK-TLP (RFC 8985, `recovery/tcp_rack.c`), as Linux has it by default. Duplicate
  ACK counting cannot see a loss when fewer than three segments follow it: a small window, the end of a burst, or
  loopback's 64 KiB segments. Before RACK-TLP, 1% loss cost about one 200 ms RTO per lost segment there.
  - RACK keeps one record per segment in flight, in a ring in sequence order (binary searched when a SACK arrives) that
    is also linked in send-time order, like Linux's `tsorted_sent_queue`. The ring is allocated lazily and freed when
    nothing is in flight.
  - A segment counts as lost once a segment sent after it was delivered and RACK.rtt plus the reordering window
    (min RTT / 4, 0 in recovery without seen reordering) has passed. A reordering timer covers the wait.
  - Lost first transmissions raise the IsLost boundary. A retransmission found lost again is resent first, which plain
    RFC 6675 cannot do (it needs an RTO).
  - TLP: about two smoothed RTTs after the last send, with no ACK, a probe goes out: new data if the peer's window
    takes it, else the highest segment again. Its SACK lets RACK find the lost tail. An ACK past a resent probe
    lowers ssthresh, like Linux `tcp_process_tlp_ack`.
  - RFC 6675's speculative rescue retransmission (rule 4) is gone, as in Linux: TLP covers its case.
  - The receiver does not send DSACK (RFC 2883), so the reordering window does not adapt.
  - Step 6 checks that a 256 MiB loopback transfer with 1% loss needs at most 4 RTOs and runs at least half the
    clean speed. It measured 0 RTOs and about the clean speed; before RACK-TLP it took 32 to 39 RTOs.
- Congestion avoidance is CUBIC (RFC 9438, `tcp_cubic.c`): C = 0.4, beta = 0.7, fast convergence, the Reno-friendly
  W_est region, and K = 0 after a timeout. It uses integer bytes and milliseconds (the kernel has no FPU) and an integer
  cube root. cwnd only grows while at least half of it is in use (RFC 7661).
- Buffer auto-tuning as Linux: the receive buffer grows once per receiver RTT to about twice what the reader took,
  up to 6 MiB (`tcp_rcv_space_adjust`; the receiver RTT is the time to receive one whole window as the last ACK announced it, Linux's `rcv_wnd`, in microseconds, so a nearly full buffer cannot shrink a sample to nothing; it grows when the reader took more than the last measure, which starts at half the first window as Linux's `tcp_adv_win_scale` 1 does, so a reader keeping up with a full window grows it from the first RTT). The send buffer follows
  2 cwnd up to 4 MiB (`tcp_sndbuf_expand`). `SO_RCVBUF`/`SO_SNDBUF` lock a buffer, and getsockopt reports the tuned size.
- `TCP_INFO` returns the Linux 6.18 `struct tcp_info`: state, CA state, options, window scales, RTO, RTT and variance,
  MSS values, cwnd, ssthresh, windows, SACKed segments, retransmission and byte or segment counters.
- RFC 5961 challenge ACKs for in-window RST and SYN, RFC 6528 initial sequence numbers (SipHash of the 4-tuple plus a
  4 µs clock).
- Persist timer, keepalive (`SO_KEEPALIVE`, `TCP_KEEPIDLE/INTVL/CNT`), an ACK for every data segment, Nagle with
  `TCP_NODELAY` and `TCP_CORK`, TIME_WAIT of 60 s, orphaned FIN_WAIT_2 timeout of 60 s, `SO_LINGER {1, 0}` abort.
- Closing with unread data sends RST (RFC 9293 3.10.4), as Linux does.
- Send and receive buffers are byte rings that grow on demand and are freed when empty. Connections come from a slab
  cache and live in a 256-bucket 4-tuple hash keyed with the boot secret.
- `/proc/sys/net/ipv4/tcp_ocarina_debug_drop_percent` (0-100) drops that share of received segments, for loss tests.

## DHCP and name resolution
`dhcp.c` runs the RFC 2131 client per Ethernet interface: INIT, SELECTING, REQUESTING, BOUND, RENEWING (unicast to the
server at T1), REBINDING (broadcast at T2), INIT-REBOOT after a link bounce. A lost link pauses the lease; an expired
lease removes the address and routes. Options 1, 3, 6, 15, 26, 42, 51, 54, 58, 59 and 121 are parsed with bounds
checks. The lease's name servers and domain go to the resolver, and option 42 goes to `/run/systemd/timesyncd.conf.d/ocarina-dhcp.conf` for an NTP client.
Boot log: `[DHCP] eth0 (e1000): IP=10.0.2.15/24 gateway 10.0.2.2 lease 86400 s`; after a link bounce
`INIT-REBOOT, requesting 10.0.2.15` and `confirmed, IP=...`.

`network_shutdown()` (`net.c`) sends a DHCPRELEASE for every bound lease (RFC 2131 table 5: unicast to the server,
`ciaddr` set, options 53, 61 and 54 only) and flushes the transmit queues. `system_power_down`
(`kernel/power/system_power.c`), which `reboot(2)` and the ACPI power button reach, calls it before `vfs_sync_all`. It
does not wait for the driver ring to drain; a server whose MAC is not in the ARP cache gets no release, since the reset does not wait for ARP.

The boot self-test runs the client against a scripted server on a private interface (4 s lease, T1 2 s, T2 3 s),
then leases again and releases. It prints `[DHCP] self-test: unicast renewal at T1, renewed, lease expired, released`.

`resolver.c` merges the name servers of every source and interface (DHCP, DHCPv6, RDNSS from router advertisements;
at most 3 per source and interface, glibc's `MAXNS`) and the search domains into `/etc/resolv.conf`, written atomically
through a temporary file and `rename`, and only when the text changes. RDNSS lifetimes expire on one timer.

## IPv6
IPv6 shares the transports with IPv4: UDP, TCP and raw sockets store `ip6_t` addresses and an IPv4 address is the
mapped `::ffff:a.b.c.d` (RFC 4291 2.5.5.2), so one port table and one connection hash serve both versions. `ip.c`
sends by the destination's version, decides which versions a socket receives (an `AF_INET6` socket on `::` takes IPv4
too unless `IPV6_V6ONLY`) and checks bind conflicts with Linux's `inet_bind_conflict` rules.
- **Input** (`ipv6.c`) walks the extension headers (RFC 8200 4): hop-by-hop options only first, unknown options by
  their two high type bits, a routing header with segments left gets a parameter problem, fragments go to the
  reassembly queues shared with IPv4 (an atomic fragment is delivered at once, RFC 6946). Output fragments to the path
  MTU with a random identification (RFC 7739) and hashes the flow label from the address pair (RFC 6437).
- **ICMPv6** (`icmpv6.c`) answers echo requests, sends errors under the RFC 4443 2.4(e) rules with a token bucket
  (10 tokens, one per 100 ms), maps received errors to errno as Linux's `icmpv6_err_convert` and feeds Packet Too Big
  to the path MTU cache (RFC 8201, floor 1280).
- **NDP** (`ndp.c`, RFC 4861) resolves next hops through the shared neighbour cache (solicited-node multicast, hop
  limit 255, SLLAO/TLLAO, the 7.2.5 update rules), answers solicitations and handles router advertisements: hop limit,
  MTU, retransmit timer, prefix information and RDNSS (RFC 8106; lifetime 0 withdraws). MLDv2 (RFC 3810) is the
  minimum: unsolicited reports to `ff02::16` with a router-alert hop-by-hop option when an address appears, and
  reports after a random delay when a query arrives. Every Ethernet driver accepts all multicast frames.
- **Addresses** (`addrconf.c`): `::1` on `lo`; on every Ethernet link a link-local and, per advertised prefix, an
  RFC 7217 stable address (BLAKE2s of the secret, prefix, MAC and DAD counter; reserved identifiers skipped, three
  retries after a duplicate) plus an RFC 8981 temporary address (random identifier, valid 2 days, preferred 1 day minus
  DESYNC_FACTOR, a successor 5 s before it deprecates; `use_tempaddr` 2 prefers it as Linux does). DAD (RFC 4862 5.4)
  sends one probe after a random delay of up to 1 s and waits 1 s; the two-hour rule guards valid lifetimes. Source
  selection follows RFC 6724 rules 1, 2, 3, 6, 7 and 8 with the default policy table. One timer per interface covers
  DAD, lifetimes, regeneration, router solicitations and MLD reports, so an idle stack costs no wakeups.
- **Routes** (`ipv6_route.c`): at most 32, longest prefix then lowest metric. Connected prefixes get metric 256,
  default routers and user routes 1024 as on Linux; router routes expire with the router lifetime (removed lazily
  when the table is read). Local addresses route through `lo`; link-local destinations need the interface
  (`sin6_scope_id` or `SO_BINDTODEVICE`).
- **DHCPv6** (`dhcpv6.c`, RFC 8415) starts when an advertisement sets M (Solicit, Advertise, Request, Reply for one
  IA_NA address, Renew at T1, Rebind at T2, Release at shutdown) or only O (Information-request, refreshed after
  option 32). The DUID is DUID-LL from the MAC; retransmissions follow section 15. DNS servers (option 23) and the
  domain list (option 24) go to the resolver. The boot self-test leases from a scripted server on a private interface,
  renews at T1 and releases: `[DHCPv6] self-test: leased with a name server, renewed at T1, released`. QEMU's slirp sends neither flag,
  so the boot test is the only DHCPv6 coverage.
- **/proc**: `/proc/net/if_inet6` and `/proc/net/ipv6_route` in Linux's format;
  `/proc/sys/net/ipv6/conf/default/stable_secret` (an IPv6 address; reads fail with `EIO` until one is written, and
  until then a boot-random secret is used) and `use_tempaddr` (0, 1 or 2).
- Under QEMU `-netdev user,ipv4=on,ipv6=on` (both flags: naming only `ipv6=on` turns IPv4 off) slirp advertises
  `fec0::/64` from router `fec0::2` with neither M nor O and no RDNSS option, so its IPv6 name server `fec0::3` is
  never learned (Linux behaves the same). DHCPv6 name servers are covered by the self-test; RDNSS parsing has no
  automated test yet.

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
address. The family byte picks the handler: `AF_INET6` requests go to `rtnetlink_ipv6.c` (`inet6_rtm_newaddr`,
`inet6_rtm_newroute` semantics), `AF_UNSPEC` dumps list both families, and IPv6 address changes reach
`RTNLGRP_IPV6_IFADDR` through the addrconf observer.

`NETLINK_GENERIC` requests go to `generic_netlink.c`. It answers the `nlctrl` controller itself and hands every other
family's requests to the family's receive callback; the Linux driver shim registers `nl80211` and `MAC80211_HWSIM`
there ([drivers/linux-driver-compatibility.md](../drivers/linux-driver-compatibility.md#networking-and-wi-fi)).

## Packet filter
`firewall.c` keeps one chain per hook. Each chain is a list of rules in order, with a policy for packets no rule takes:
- **ingress:** every IPv4 or IPv6 datagram an interface receives. It runs before the "is it for us" check; an IPv4
  fragment after the first has no ports.
- **local in:** a datagram for this host, after reassembly and before the transports and raw sockets.
- **forward:** a datagram for another host. The stack is a host, not a router, so this chain only counts such packets
  before they are dropped.
- **local out:** every datagram `ipv4_send`/`ipv6_send` sends, once the route and source address are known. A drop
  fails the send with `EPERM`, as Linux `NF_DROP` on output does.

A rule matches on family, protocol, interface, source and destination prefixes, source and destination port ranges (for
ICMP and ICMPv6 the destination range is the message type), and nftables `ct state` bits. The verdict is accept or drop,
and the first matching rule wins. Each rule counts its packets and bytes, and so does each policy. A chain holds at most
256 rules and is compiled after every change: rules for one protocol and one destination port go into an array sorted
by (protocol, port) and found by binary search, and the other rules form a general list. A packet walks the general list
merged in rule order with the exact rules for its own port, so a long list of per-port rules costs `O(log n)`.

Connection tracking (`conntrack.c`) runs at local in and local out. It keys the 5-tuple (addresses, ports, protocol; an
ICMP echo uses its identifier as both ports) with the boot-secret SipHash into 512 buckets. Each entry has one node per
direction, so a reply finds the same entry. Up to 8192 entries come from a slab cache; a packet is tracked only after a
chain accepted it, so dropped inbound traffic cannot fill the table. States as nftables reports them:
- **new:** the first direction only.
- **established:** a reply has been seen.
- **related:** an ICMP or ICMPv6 error that quotes a tracked datagram.
- **invalid:** an unmatched echo reply or error.
- **untracked:** neighbour discovery, MLD and other ICMP information messages.

TCP progress is a set of seen events (SYN, SYN-ACK, the ACK, FIN each way, RST), so a loopback packet checked at both
hooks counts once. Timeouts are Linux's: TCP SYN-SENT 120 s, SYN-RECEIVED 60 s, established 5 days, closing 120 s, after
RST 10 s; UDP 30 s, or 120 s once answered; ICMP 30 s; other protocols 600 s. Each entry has one timer, armed only when
its deadline moves earlier: traffic just moves the expiry, and an expired timer sleeps again until the real expiry.

The default rules make the host deny inbound traffic and allow replies. Input, with policy drop:
1. ct state established or related: accept.
2. ct state invalid: drop.
3. Interface `lo`: accept.
4. ICMPv6 types 130-137 (MLD and neighbour discovery, RFC 4890 4.4.1): accept.
5. DHCP answers (UDP 67 to 68): accept.
6. DHCPv6 answers (UDP 547 to 546): accept.
7. DHCP requests (UDP 68 to 67) and DHCPv6 requests (UDP 546 to 547): accept, so a DHCP server on the host (busybox `udhcpd` on a Wi-Fi access point, step 14) hears its clients. Nothing is exposed unless a socket is bound to the server port.
8. ICMPv4 echo requests: accept, as the ufw defaults do (the Wi-Fi test pings from `wlan1` to the address of `wlan0` over the air).

Forward has policy drop. Ingress and output have policy accept.

The rule API is the `ocarina_fw` generic netlink family (`kernel/compatibility/linux/network/netlink/firewall_netlink.c`, registered when the first
`NETLINK_GENERIC` socket opens). Its commands:
- `GET`: a dump, flow-controlled like every netlink dump. Each chain sends one `SET_POLICY` message, then a `NEW_RULE`
  message per rule with its handle and counters.
- `NEW_RULE`: takes an optional `POSITION`.
- `DELETE_RULE`: by handle.
- `SET_POLICY`.

Changes need `CAP_NET_ADMIN` (uid 0); the attribute numbers are in the source. nftables compatibility was weighed and
left out. The `nft` tool and libnftnl expect the nf_tables netlink ABI in full: batched transactions with generation ids,
the expression virtual machine (payload, meta, cmp, bitwise, ct, immediate, counter, lookup), sets, maps and objects,
and dumps libnftnl can parse back. That is far beyond this rule model, and a partial copy would break `nft` in
confusing ways. A future nf_tables layer can compile into the same chains.

"No network" process tag: `prctl(PR_OCARINA_SET_NO_NETWORK = 0x4F430001, 1)` marks the process for good. Like
`PR_SET_NO_NEW_PRIVS`, it is inherited by children, kept across `execve`, and cannot be cleared.
`PR_OCARINA_GET_NO_NETWORK` (0x4F430002) reads it. A tagged process gets `EACCES` from `connect` and from
`sendto`/`sendmsg` with an address on any `AF_INET`/`AF_INET6` socket, loopback included (Landlock's error). This is the
hook for per-application permission prompts (U7).

## Randomness
`network_random.c` keys SipHash-2-4 with a secret from RDRAND (TSC when absent). It hashes the TCP and UDP tables and
makes ISNs, ephemeral ports, IP identifiers, IPv6 flow labels and DHCP and DHCPv6 transaction ids. RFC 7217 secrets
and RFC 8981 identifiers come from the kernel generator (`kernel/lib/crypto/random.c`).

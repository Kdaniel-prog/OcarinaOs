/* kernel/net/ipv6/dhcpv6/dhcpv6.h — DHCPv6 client per interface (RFC 8415): stateful IA_NA leases and stateless information (see docs/kernel/network-stack.md, "DHCPv6"). */
#pragma once
#include "net/core/network_interface.h"

/* A router advertisement's M flag asks for a stateful lease, its O flag for information only; neither stops the client. */
void dhcpv6_configure(network_interface_t *interface, int managed, int other_configuration);
/* The link went down or the interface goes away: the lease is forgotten and the client freed. */
void dhcpv6_interface_stopped(network_interface_t *interface);
/* Shutdown: a bound lease is handed back with a Release (RFC 8415 18.2.7). */
void dhcpv6_interface_release(network_interface_t *interface);
/* Boot self-test on a private interface: a scripted server leases an address, renews it at T1, gets it released. */
void dhcpv6_self_test_start(void);

/* kernel/net/ipv4/dhcp/dhcp.h — DHCP client per interface (RFC 2131, RFC 2132, RFC 3442) (see docs/drivers/network.md, "DHCP"). */
#pragma once
#include "net/core/network_interface.h"

/* Starts, restarts (INIT-REBOOT) or pauses the interface's client after a link or administrative state change. */
void dhcp_interface_changed(network_interface_t *interface);
/* The interface is being removed: the client stops and is freed, without a DHCPRELEASE. */
void dhcp_interface_removed(network_interface_t *interface);
/* Shutdown: a bound lease is handed back with a unicast DHCPRELEASE and the address is dropped. */
void dhcp_interface_release(network_interface_t *interface);
/* Boot self-test on a private interface: a scripted 4 s lease must renew at T1, expire, then be leased again and released. */
void dhcp_self_test_start(void);

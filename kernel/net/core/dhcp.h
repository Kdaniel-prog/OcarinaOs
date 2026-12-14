/* kernel/net/core/dhcp.h — DHCP client per interface (RFC 2131, RFC 2132, RFC 3442) (see docs/drivers/network.md, "DHCP"). */
#pragma once
#include "network_interface.h"

/* Starts, restarts (INIT-REBOOT) or pauses the interface's client after a link or administrative state change. */
void dhcp_interface_changed(network_interface_t *interface);
/* Boot self-test on a private interface: a scripted OFFER/ACK with a 4 s lease must renew at T1 and then expire. */
void dhcp_self_test_start(void);

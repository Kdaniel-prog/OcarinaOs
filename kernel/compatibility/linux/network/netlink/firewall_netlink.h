/* kernel/compatibility/linux/network/netlink/firewall_netlink.h — the "ocarina_fw" generic netlink family for the packet filter (see docs/kernel/network-stack.md, "Packet filter"). */
#pragma once

/* Registers the family once; called when a NETLINK_GENERIC socket opens. */
void firewall_netlink_register(void);

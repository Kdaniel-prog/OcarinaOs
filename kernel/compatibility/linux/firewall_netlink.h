/* kernel/compatibility/linux/firewall_netlink.h — the "ocarina_fw" generic netlink family for the packet filter (see docs/network-stack.md, "Packet filter"). */
#pragma once

/* Registers the family once; called when a NETLINK_GENERIC socket opens. */
void firewall_netlink_register(void);
